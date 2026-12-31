#include "OlderFolders.h"
#include "FleetPush.h"

namespace startimpl {
namespace {
struct Scratch {
    fs::path path = fs::temp_directory_path() / ("anchorbolt-older-folders-selftest-" + randomId());
    Scratch() { fs::create_directories(path); }
    ~Scratch() {
        detail::takeForTest = {};
        detail::logFolderForTest = {};
        detail::senderPassForTest = {};
        detail::olderTurnForTest = chrono::milliseconds(0);
        error_code ec; fs::remove_all(path, ec);
    }
};
struct Capture {
    unique_ptr<VenueStore> store{newMemoryStore(1048576, 3, true, "capture")};
    VenueStore* previous = exchange(g_store, store.get());
    ~Capture() { g_store = previous; }
    string lines() {
        int64_t off = 0;
        return store->readLog(store->activeLog("anchorbolt-"), off, 1048576);
    }
};
struct UnreadableLog {
    fs::path path;
#ifdef _WIN32
    HANDLE handle;
    explicit UnreadableLog(fs::path p) : path(std::move(p)), handle(CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr)) {}
    ~UnreadableLog() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
#else
    fs::perms mode;
    explicit UnreadableLog(fs::path p) : path(std::move(p)), mode(fs::status(path).permissions()) { fs::permissions(path, fs::perms::none); }
    ~UnreadableLog() { error_code ec; fs::permissions(path, mode, ec); }
#endif
};
size_t occurrences(const string& text, const string& phrase) {
    size_t count = 0, at = 0;
    while ((at = text.find(phrase, at)) != string::npos) { ++count; at += phrase.size(); }
    return count;
}
struct Lock {
    PortLock value;
    ~Lock() { releaseLogFolder(value); }
};
struct Env {
    string key;
    optional<string> previous;
    Env(string key, const string& value) : key(std::move(key)) {
        if (auto p = getenv(this->key.c_str())) previous = p;
        set(value.c_str());
    }
    void set(const char* value) {
#ifdef _WIN32
        _putenv_s(key.c_str(), value ? value : "");
#else
        if (value) setenv(key.c_str(), value, 1); else unsetenv(key.c_str());
#endif
    }
    ~Env() { set(previous ? previous->c_str() : nullptr); }
};
bool until(const function<bool()>& f, int ms = 5000) {
    auto end = chrono::steady_clock::now() + chrono::milliseconds(ms);
    while (!f() && chrono::steady_clock::now() < end) this_thread::sleep_for(chrono::milliseconds(10));
    return f();
}
void write(const fs::path& path, const string& data) {
    fs::create_directories(path.parent_path());
    if (!fileutil::writeAtomic(path, data)) throw runtime_error("fixture write: " + path.string());
}
Json event(uint64_t seq, const string& text, int64_t at = 0) {
    return {{"seq", seq}, {"at", at ? at : unixMs()}, {"kind", "event"}, {"data", {{"event", "note"}, {"text", text}}}};
}
Json image(uint64_t seq, const string& name) {
    return {{"seq", seq}, {"at", unixMs()}, {"kind", "image"}, {"name", name}, {"bytes", 4}};
}
void segment(const fs::path& folder, const vector<Json>& rows, int days = 0) {
    string data;
    for (auto& r : rows) {
        data += r.dump() + "\n";
        if (jsafe::str(r, "kind") == "image" || jsafe::str(r, "kind") == "thumb")
            write(folder / "spool" / ("img-" + to_string(jsafe::u64(r, "seq")) + ".jpg"), "JPEG");
    }
    auto file = folder / "spool" / olderSegmentName(jsafe::u64(rows.front(), "seq"));
    write(file, data);
    if (days) fs::last_write_time(file, fs::file_time_type::clock::now() - chrono::hours(24 * days));
}
void folder(const fs::path& path, Json mark, const string& spool, uint64_t reserved = 1, uint64_t acked = 0) {
    write(path / "mark.json", mark.dump() + "\n");
    write(path / "spool" / "spool.json", Json{{"id", spool}, {"acked", acked}, {"reserved", reserved}, {"clean", true}}.dump());
}
void logs(const fs::path& path, const string& app, const string& sup, bool cursor = true) {
    write(path / "app-2026-12-01.log", app);
    write(path / "anchorbolt-2026-12-01.log", sup);
    if (cursor) write(path / "push-cursor.json", Json{
        {"app", {{"file", "app-2026-12-01.log"}, {"offset", 0}, {"acked", {{"file", "app-2026-12-01.log"}, {"end", 0}}}}},
        {"sup", {{"file", "anchorbolt-2026-12-01.log"}, {"offset", 0}, {"acked", {{"file", "anchorbolt-2026-12-01.log"}, {"end", 0}}}}}}.dump());
}

// Like ingestRecords, there is exactly one followed spool per app. Log batches
// have prev/reset and dedup by file/end, including the same names in other folders.
struct Fleet {
    httplib::Server server;
    thread worker;
    string url;
    mutex mu;
    atomic<int> whoamiStatus{200}, identity{1}, asks{0}, queryStatus{200}, recordsStatus{200}, logStatus{200}, logDelay{0};
    atomic<bool> refuseFirst{false};
    struct App { string spool; records::RangeSet have; map<string, Json> pos; };
    map<string, App> apps;
    vector<Json> requests, received;
    vector<string> lines;
    bool provenance = false;
    function<void(const string&)> afterLog;
    function<void()> afterRecords;
    Fleet() {
        server.Post("/api/v/whoami", [&](const httplib::Request&, httplib::Response& res) {
            ++asks;
            res.status = whoamiStatus;
            res.set_content(venueRequest({{"app", identity == 1 ? "app-one" : "app-two"}}).dump(), "application/json");
        });
        server.Post(R"(/api/v/([^/]+)/(records|log))", [&](const httplib::Request& req, httplib::Response& res) {
            lock_guard<mutex> lock(mu);
            string id = req.matches[1], kind = req.matches[2];
            Json reply = venueRequest({{"ok", true}});
            auto& app = apps[id];
            if (refuseFirst && id == "app-one") { res.status = 401; return; }
            if (kind == "records") {
                vector<frames::Item> items;
                string error;
                if (!frames::parse(req.body, items, error, 10000) || items.empty()) { res.status = 400; return; }
                auto head = items[0].header;
                head["count"] = items.size() - 1;
                requests.push_back(head);
                if (items.size() == 1 && queryStatus != 200) { res.status = queryStatus; return; }
                if (recordsStatus != 200) { res.status = recordsStatus; return; }
                string spool = jsafe::str(head, "spool");
                if (app.spool != spool) { app.spool = spool; app.have.clear(); }
                auto from = jsafe::u64(head, "from");
                if (from > 1) app.have.add(1, from - 1);
                for (auto [a, b] : records::RangeSet::fromJson(head.contains("gone") ? head["gone"] : Json()).r) app.have.add(a, b);
                for (size_t i = 1; i < items.size(); ++i) {
                    auto row = items[i].header;
                    provenance |= row.contains("takenFrom") || items[i].bodyString().find("takenFrom") != string::npos;
                    uint64_t seq = jsafe::u64(row, "seq");
                    if (app.have.contains(seq)) continue;
                    app.have.add(seq);
                    row["body"] = items[i].bodyString();
                    row["spool"] = spool;
                    row["app"] = id;
                    received.push_back(std::move(row));
                }
                reply["spool"] = app.spool;
                reply["seq"] = app.have.contiguous();
                reply["ahead"] = app.have.aheadJson();
                if (items.size() > 1 && afterRecords) afterRecords();
            } else {
                if (logStatus != 200) { res.status = logStatus; return; }
                if (logDelay) this_thread::sleep_for(chrono::milliseconds(logDelay));
                auto j = jsafe::parse(req.body);
                string src = jsafe::str(j, "src"), file = jsafe::str(j, "file");
                int64_t end = jsafe::i64(j, "end");
                Json& pos = app.pos[src];
                bool reset = jsafe::boolean(j, "reset");
                if (!reset && pos.is_object() && j["prev"] != pos) {
                    if (file != jsafe::str(pos, "file") || end != jsafe::i64(pos, "end")) {
                        res.status = 409; reply["error"] = proto::kErrLogMoved; reply["pos"] = pos;
                        res.set_content(reply.dump(), "application/json"); return;
                    }
                    reply["pos"] = pos;
                    res.set_content(reply.dump(), "application/json"); return;
                }
                for (auto& line : jsafe::array(j, "lines")) if (line.is_string()) lines.push_back(src + ":" + line.get<string>());
                if (afterLog) afterLog(src);
                if (!file.empty()) pos = {{"file", file}, {"end", end}};
                reply["pos"] = pos;
            }
            res.set_content(reply.dump(), "application/json");
        });
        int port = server.bind_to_any_port("127.0.0.1");
        if (port < 0) throw runtime_error("cannot bind older-folders selftest server");
        url = "http://127.0.0.1:" + to_string(port);
        worker = thread([&] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~Fleet() { server.stop(); if (worker.joinable()) worker.join(); }
    size_t count(const string& text) {
        lock_guard<mutex> lock(mu);
        return count_if(received.begin(), received.end(), [&](const Json& r) {
            return jsafe::str(jsafe::parse(jsafe::str(r, "body")), "text") == text || jsafe::str(r, "name") == text;
        });
    }
    int line(const string& text) {
        lock_guard<mutex> lock(mu);
        auto it = find(lines.begin(), lines.end(), text);
        return it == lines.end() ? -1 : int(it - lines.begin());
    }
};
StartOptions options(Fleet& fleet, const string& token = "new-token") {
    StartOptions opt;
    opt.serverUrl = fleet.url; opt.token = token;
    opt.identity = make_shared<AppIdentity>(); opt.identity->set("app-one");
    opt.spoolKeepDays = 3;
    return opt;
}
}

int cmdOlderFoldersSelftest(const vector<string>& args) {
    if (!args.empty()) { cerr << "usage: older-folders-selftest\n"; return 1; }
    int checks = 0, failed = 0;
    auto check = [&](const string& name, bool ok) {
        ++checks;
        if (!ok) { ++failed; cerr << "FAIL older-folders: " << name << endl; }
    };
    try {
        Scratch scratch;
        Env whoami("ANCHORBOLT_TEST_WHOAMI_SEC", "1");
        const auto root = scratch.path;
        auto mark = logFolderMark("http://fleet", "new"); mark["id"] = "app-one";
        for (bool server : {false, true}) for (bool token : {false, true})
            for (const string id : {"app-one", "app-two", ""}) for (bool joined : {false, true}) {
                auto m = logFolderMark(server ? "http://fleet" : "http://else", token ? "new" : "old");
                if (!id.empty()) m["id"] = id;
                if (joined) m["joined"] = true;
                check("maySend table", maySend(m, mark) == ((server && token) || ((server || token) && id == "app-one")));
            }
        for (auto bad : vector<Json>{Json(), Json::array(), Json{{"local", true}}, Json{{"server", "x"}},
                Json{{"server", mark["server"]}, {"token", mark["token"]}, {"joined", false}},
                Json{{"server", mark["server"]}, {"token", mark["token"]}, {"joined", 1}},
                Json{{"server", mark["server"]}, {"token", mark["token"]}, {"id", "../bad"}}}) {
            check("invalid older mark", !maySend(bad, mark));
            check("invalid current mark", !maySend(mark, bad));
        }
        auto noId = mark; noId.erase("id");
        check("confirmed id required", !maySend(mark, noId));
        {
            auto base = root / "joined";
            Lock a, b, c;
            auto one = openLogFolder(base, mark, a.value).folder;
            auto two = openLogFolder(base, mark, b.value).folder;
            check("two holders", one.filename() == "logs" && two.filename() == "logs-2");
            check("joined written", setLogFolderJoined(one) && setLogFolderJoined(two));
            releaseLogFolder(a.value); releaseLogFolder(b.value);
            auto three = openLogFolder(base, mark, c.value).folder;
            check("joined creates third", three.filename() == "logs-3");
            auto expected = mark; expected["joined"] = true;
            check("mark kept whole", readLogFolderMark(one) == expected);
            check("id keeps joined", setLogFolderId(one, "app-two") && jsafe::boolean(readLogFolderMark(one), "joined"));
            releaseLogFolder(c.value);
            Lock holder;
            lockLogFolder(three, holder.value);
            thread release([&] {
                this_thread::sleep_for(chrono::milliseconds(50));
                setLogFolderJoined(three); releaseLogFolder(holder.value);
            });
            auto four = openLogFolder(base, mark, c.value).folder;
            release.join();
            check("mark rechecked after holder joins", four.filename() == "logs-4");
        }
        // Two state directories share one binary's log directory. Alternate the
        // first opener each round, leaving either no work or only a last log line.
        for (bool tail : {false, true}) {
            auto base = root / (tail ? "shared-tail" : "shared-sent"), logDir = base / "output", parent = logDir / "binary-hash";
            set<fs::path> used;
            auto finishLogs = [&](const fs::path& path) {
                auto cursor = readOlderJson(path / "push-cursor.json");
                for (const string src : {"app", "sup"}) {
                    auto& c = cursor[src];
                    auto file = jsafe::str(c, "file");
                    auto end = fs::file_size(path / file);
                    c["offset"] = end; c["acked"] = {{"file", file}, {"end", end}};
                }
                write(path / "push-cursor.json", cursor.dump());
            };
            auto prepare = [&](const fs::path& path) {
                auto spool = path.filename().string() + "-shared";
                folder(path, mark, spool, 3, 2);
                segment(path, {event(1, "sent"), image(2, "sent-image")});
                logs(path, "sent-app\n", "sent-sup\n");
                finishLogs(path);
                if (tail) fileutil::appendAll(path / "app-2026-12-01.log", "last line\n", true);
            };
            auto scan = [&](const fs::path& current, const fs::path& state) {
                unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "shared"));
                OlderFolders group({current, state / "binary-hash", logDir, state});
                group.scan("app-one", store->records(), false);
                check("shared unconfirmed scan holds no folders", group.folders.empty());
                group.scan("app-one", store->records());
                check("shared acknowledged records never taken", !group.takeOne(store->records(), 3));
                for (auto& f : group.folders) {
                    check("shared candidate has logs only", tail && f->unsentLogs && !f->unsentRecords);
                    finishLogs(f->path); f->unsentLogs = false;
                }
                group.releaseFinished();
                check("shared sent folders released without joining", !group.available());
                store->records().closeClean();
            };
            for (int round = 0; round < 3; ++round) {
                Lock first, second, choose;
                if (round) lockLogFolder(parent / (round % 2 ? "logs" : "logs-2"), choose.value);
                auto a = openLogFolder(parent, mark, first.value, true).folder;
                releaseLogFolder(choose.value);
                check("shared first open succeeds", !a.empty());
                if (a.empty()) break;
                check("shared first folder alternates", a.filename() == (round % 2 ? "logs-2" : "logs"));
                prepare(a); used.insert(a);
                scan(a, base / "state-a");
                auto b = openLogFolder(parent, mark, second.value, true).folder;
                check("shared second open succeeds", !b.empty());
                if (b.empty()) break;
                prepare(b); used.insert(b);
                scan(b, base / "state-b");
                for (const auto& path : used) {
                    check("shared spool and mark remain reusable", readLogFolderMark(path) == mark &&
                        fs::exists(path / "spool" / olderSegmentName(1)) && fs::exists(path / "spool" / "img-2.jpg") &&
                        !readOlderJson(path / "spool" / "spool.json").contains("taken"));
                }
                size_t count = 0;
                for (const auto& entry : fs::directory_iterator(parent)) if (logFolderNumber(entry.path().filename().string(), false)) ++count;
                check("shared three rounds keep exactly two folders", a != b && used.size() == 2 && count == 2);
            }
        }
        {
            auto dir = root / "accepted-id";
            folder(dir, noId, "id-spool");
            unique_ptr<VenueStore> store(newDiskStore(dir, 3, 0, "id-spool"));
            store->acceptedId("app-one", PushKind::Records);
            store->acceptedId("app-two", PushKind::Logs);
            check("last accepted id saved", jsafe::str(readLogFolderMark(dir), "id") == "app-two");
        }
        // Interrupt every durable boundary and reopen the current store. No row
        // is visible until both images and removal have finished.
        for (auto stop : {detail::TakeStep::Journal, detail::TakeStep::Written, detail::TakeStep::ImageMoved, detail::TakeStep::Removed, detail::TakeStep::BeforeJoined}) {
            auto base = root / ("crash-" + to_string((int)stop)), old = base / "logs", current = base / "logs-2";
            auto oldMark = logFolderMark("http://fleet", "old"); oldMark["id"] = "app-one";
            folder(old, oldMark, "old-crash", 4);
            folder(current, mark, "new-crash");
            segment(old, {image(1, "first-image"), image(2, "second-image"), event(3, "crash-event")}, 1);
            OlderFolders group({current, base, {}, root});
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "new-crash"));
            group.scan("app-one", store->records());
            int calls = 0;
            detail::takeForTest = [&](auto step, const auto&) { if (step == stop && ++calls == 1) return false; return true; };
            bool took = group.takeOne(store->records(), 3);
            check("stop hook hit", calls == 1);
            check("pending hidden", stop == detail::TakeStep::BeforeJoined ? took : !took && store->records().backlog({}, 10).empty());
            detail::takeForTest = {};
            group.clear(); store.reset();
            store.reset(newDiskStore(current, 3, 0, "ignored"));
            check("reopen pending hidden", stop == detail::TakeStep::BeforeJoined || store->records().backlog({}, 10).empty());
            if (stop == detail::TakeStep::Journal) {
                check("journal without segment removed at open", !fs::exists(current / "spool" / ("take-" + olderSegmentName(1) + ".json")));
                group.scan("app-one", store->records());
                check("journal-only stop leaves source for next take", group.takeOne(store->records(), 3));
                group.clear();
            }
            check("resume import", store->records().recoverTaken(old, "old-crash"));
            auto rows = store->records().backlog({}, 10);
            check("three rows once", rows.size() == 3);
            bool images = true;
            for (auto& row : rows) {
                auto j = jsafe::parse(row.line);
                images &= j.contains("takenFrom") && j["takenFrom"][0] == "old-crash";
                if (BatchPacker::isImage(row)) { string bytes; images &= store->records().blob(row.seq, bytes) && bytes == "JPEG"; }
            }
            check("images and provenance recovered", images);
            check("old segment removed", !fs::exists(old / "spool" / olderSegmentName(1)));
            group.scan("app-one", store->records());
            group.takeOne(store->records(), 3);
            check("joined after recovery", jsafe::boolean(readLogFolderMark(old), "joined"));
            Fleet fleet;
            auto opt = options(fleet);
            PushSender sender(opt, *store);
            sender.alert("note", "after-recovery");
            check("recovered rows delivered", until([&] { return fleet.count("crash-event") == 1 && fleet.count("first-image") == 1 && fleet.count("second-image") == 1; }));
            sender.shutdown();
            { lock_guard<mutex> lock(fleet.mu); check("recovery provenance stays on disk", !fleet.provenance); }
            store->records().closeClean();
        }
        for (const string missing : {"folder", "spool", "segment", "jpeg"}) {
            auto base = root / ("missing-" + missing), old = base / "logs", current = base / "logs-2";
            folder(old, mark, "missing-old", 3); folder(current, mark, "missing-new");
            segment(old, {image(1, "missing-image"), event(2, "surviving-row")});
            OlderSegment s; s.file = old / "spool" / olderSegmentName(1); s.spool = "missing-old"; s.first = 1; s.last = 2;
            readOlderSegment(s, {}, 0);
            unique_ptr<VenueStore> store(newDiskStore(current, 0, 0, "missing-new"));
            detail::takeForTest = [](auto step, const auto&) { return step != detail::TakeStep::Written; };
            check("missing source fixture pending", !store->records().takeSegment(s));
            detail::takeForTest = {};
            store.reset();
            if (missing == "folder") fs::remove_all(old);
            else if (missing == "spool") fs::remove_all(old / "spool");
            else fs::remove(missing == "segment" ? s.file : old / "spool" / "img-1.jpg");
            store.reset(newDiskStore(current, 0, 0, "missing-new"));
            check("open leaves missing source pending", store->records().takingFrom("missing-old"));
            {
                OlderFolders group({current, base, {}, root});
                group.scan("app-one", store->records(), false);
                check("unconfirmed scan never recovers missing source", store->records().takingFrom("missing-old"));
                group.scan("app-one", store->records());
                group.takeOne(store->records(), 3);
                check("missing part finishes under folder lock", !store->records().takingFrom("missing-old"));
            }
            auto rows = store->records().backlog({}, 10);
            check("missing source never strands rows", rows.size() == 2 && !store->records().takingFrom("missing-old"));
            check("finished journal removed", !fs::exists(current / "spool" / ("take-" + olderSegmentName(1) + ".json")));
            string bytes;
            check("missing JPEG follows ordinary missing body path", rows.size() == 2 &&
                (missing == "segment" ? store->records().blob(rows[0].seq, bytes) : !store->records().blob(rows[0].seq, bytes)));
        }
        for (bool busyNeighbor : {false, true}) {
            auto base = root / (busyNeighbor ? "gone-next-to-busy" : "gone-next-to-unusable"), old = base / "logs", busy = base / "logs-3", current = base / "logs-2";
            folder(old, mark, "gone-old", 2); folder(busy, mark, "busy-neighbor"); folder(current, mark, "gone-new");
            segment(old, {event(1, "gone-row")});
            OlderSegment s; s.file = old / "spool" / olderSegmentName(1); s.spool = "gone-old"; s.first = s.last = 1;
            readOlderSegment(s, {}, 0);
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "gone-new"));
            detail::takeForTest = [](auto step, const auto&) { return step != detail::TakeStep::Written; };
            check("gone neighbor fixture pending", !store->records().takeSegment(s));
            detail::takeForTest = {};
            store.reset(); fs::remove_all(old);
            store.reset(newDiskStore(current, 3, 0, "gone-new"));
            Lock lock;
            if (busyNeighbor) lockLogFolder(busy, lock.value);
            else write(busy / "spool" / "spool.json", "{");
            OlderFolders group({current, base, {}, root}); group.scan("app-one", store->records());
            check("busy or unusable neighbor prevents missing-source completion", store->records().takingFrom("gone-old"));
            releaseLogFolder(lock.value);
            group.scan("app-one", store->records());
            check("passed-over neighbor stays pending this run", store->records().takingFrom("gone-old") && store->records().backlog({}, 10).empty());
            group.clear();
            if (!busyNeighbor) folder(busy, mark, "busy-neighbor");
            OlderFolders next({current, base, {}, root}); next.scan("app-one", store->records());
            check("complete next scan finishes gone source", !store->records().takingFrom("gone-old") && store->records().backlog({}, 10).size() == 1);
        }
#ifdef __linux__
        {
            auto base = root / string("non-utf8-\xff"), old = base / "logs", current = base / "logs-2";
            error_code ec; fs::create_directories(base, ec);
            if (ec) cout << "SKIP older-folders: filesystem refuses non-UTF-8 directory names\n";
            else {
                folder(old, mark, "byte-old", 2); folder(current, mark, "byte-new");
                segment(old, {image(1, "byte-image"), event(2, "byte-event")});
                unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "byte-new"));
                OlderFolders group({current, base, {}, root}); group.scan("app-one", store->records());
                detail::takeForTest = [](auto step, const auto&) { return step != detail::TakeStep::Written; };
                check("non-UTF-8 takeover stops safely", !group.takeOne(store->records(), 3));
                detail::takeForTest = {};
                auto journal = readOlderJson(current / "spool" / ("take-" + olderSegmentName(1) + ".json"));
                check("journal identifies only spool and segment", !journal.contains("folder") && jsafe::str(journal, "spool") == "byte-old" &&
                    jsafe::str(journal, "file") == olderSegmentName(1));
                group.clear(); store.reset();
                auto moved = base / "logs-3"; fs::rename(old, moved);
                store.reset(newDiskStore(current, 3, 0, "byte-new"));
                group.scan("app-one", store->records()); group.takeOne(store->records(), 3);
                auto rows = store->records().backlog({}, 10);
                string bytes;
                check("spool id recovers renamed non-UTF-8 source", rows.size() == 2 && store->records().blob(rows[0].seq, bytes) && bytes == "JPEG" &&
                    jsafe::boolean(readLogFolderMark(moved), "joined") && !fs::exists(moved / "spool" / olderSegmentName(1)));
            }
        }
#endif
        for (const string failure : {"none", "save", "remove"}) {
            auto base = root / ("pending-cap-" + failure), old = base / "logs", current = base / "logs-2";
            folder(old, mark, "cap-old", 2); folder(current, mark, "cap-new");
            segment(old, {image(1, "pending-front")});
            OlderSegment s; s.file = old / "spool" / olderSegmentName(1); s.spool = "cap-old"; s.first = s.last = 1;
            readOlderSegment(s, {}, 0);
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 2000, "cap-new"));
            detail::takeForTest = [](auto step, const auto&) { return step != detail::TakeStep::Written; };
            check("cap fixture pending", !store->records().takeSegment(s));
            detail::takeForTest = {};
            store->records().add("event", {{"text", string(1100000, 'x')}});
            store->records().add("event", {{"text", "latest"}});
            auto meta = current / "spool" / "spool.json";
            if (failure == "save") { fs::remove(meta); fs::create_directory(meta); }
            check("metadata failure fixture", failure != "save" || !store->records().save(0));
            if (failure == "remove") {
                auto file = current / "spool" / olderSegmentName(1);
                fs::remove(file); write(file / "blocker", "cannot remove nonempty directory");
            }
            store->records().enforceCap({});
            auto rows = store->records().backlog({}, 10);
            check("cap passes pending front and drops local segment", rows.size() == 1 && rows[0].seq == 3 &&
                (failure == "remove" || !fs::exists(current / "spool" / olderSegmentName(1))) && !fs::exists(current / "spool" / olderSegmentName(2)));
            check("cap removes pending journal", !fs::exists(current / "spool" / ("take-" + olderSegmentName(1) + ".json")));
        }
        for (bool oldPending : {false, true}) {
            auto base = root / (oldPending ? "pending-age" : "pending-front-age"), old = base / "logs", current = base / "logs-2";
            folder(old, mark, "age-pending-old", 2); folder(current, mark, "age-pending-new");
            segment(old, {event(1, "pending")}, oldPending ? 5 : 0);
            OlderSegment s; s.file = old / "spool" / olderSegmentName(1); s.spool = "age-pending-old"; s.first = s.last = 1;
            readOlderSegment(s, {}, 0);
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "age-pending-new"));
            detail::takeForTest = [](auto step, const auto&) { return step != detail::TakeStep::Written; };
            store->records().takeSegment(s); detail::takeForTest = {};
            store->records().add("event", {{"text", string(1100000, 'x')}});
            store->records().add("event", {{"text", "latest"}});
            fs::last_write_time(current / "spool" / olderSegmentName(2), fs::file_time_type::clock::now() - chrono::hours(120));
            store->records().closeClean(); store.reset(newDiskStore(current, 3, 0, "age-pending-new"));
            store->records().enforceCap({});
            check("pending front never blocks local age cap", !fs::exists(current / "spool" / olderSegmentName(2)));
            check("pending age uses original segment time", fs::exists(current / "spool" / olderSegmentName(1)) != oldPending &&
                fs::exists(current / "spool" / ("take-" + olderSegmentName(1) + ".json")) != oldPending);
        }
        {
            auto base = root / "busy-pending", old = base / "logs", current = base / "logs-2";
            folder(old, mark, "busy-old", 2); folder(current, mark, "busy-new"); segment(old, {event(1, "busy")});
            OlderSegment s; s.file = old / "spool" / olderSegmentName(1); s.spool = "busy-old"; s.first = s.last = 1;
            readOlderSegment(s, {}, 0);
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "busy-new"));
            detail::takeForTest = [](auto step, const auto&) { return step != detail::TakeStep::Written; };
            store->records().takeSegment(s); detail::takeForTest = {};
            store.reset(newDiskStore(current, 3, 0, "busy-new"));
            Lock lock; lockLogFolder(old, lock.value);
            OlderFolders group({current, base, {}, root}); group.scan("app-one", store->records());
            releaseLogFolder(lock.value);
            group.scan("app-one", store->records());
            check("busy pending stays invisible for the run", !group.available() && store->records().backlog({}, 10).empty());
            store->records().add("event", {{"text", "local-after-busy"}});
            check("busy pending permits local backlog", store->records().backlog({}, 10).size() == 1);
        }
        {
            auto base = root / "rows", old = base / "logs", current = base / "logs-2";
            folder(old, mark, "rows-old", 8);
            segment(old, {event(1, "held"), event(2, "expired", unixMs() - 4LL * 86400000), image(3, "missing"), event(4, "keep")});
            fs::remove(old / "spool" / "img-3.jpg");
            auto file = old / "spool" / olderSegmentName(1);
            fileutil::appendAll(file, event(100, "outside").dump() + "\n" + event(5, "torn").dump(), true);
            OlderSegment s; s.file = file; s.spool = "rows-old"; s.first = 1; s.last = 7;
            records::RangeSet held; held.add(1);
            check("read complete rows", readOlderSegment(s, held, 3));
            check("held expired missing outside torn excluded", s.rows.size() == 1 && jsafe::u64(s.rows[0], "seq") == 4 && s.expired == 1);
            folder(current, mark, "rows-new");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "rows-new"));
            check("take filtered segment", store->records().takeSegment(s));
            check("old at preserved", jsafe::i64(jsafe::parse(store->records().backlog({}, 10).front().line), "at") == jsafe::i64(s.rows[0], "at"));
        }
        {
            auto base = root / "limits", old = base / "logs", current = base / "logs-2";
            folder(old, mark, "limits-old", 4);
            segment(old, {event(1, "oldest-small")}, 2);
            segment(old, {event(2, "middle" + string(1000, 'x'))}, 1);
            segment(old, {event(3, "newest" + string(1000, 'x'))});
            folder(current, mark, "limits-new");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 2800, "limits-new"));
            store->records().add("event", {{"text", string(1000, 'c')}});
            OlderFolders group({current, base, {}, root}); group.scan("app-one", store->records());
            check("one newest segment fits", group.takeOne(store->records(), 3));
            auto rows = store->records().backlog({}, 10);
            check("first nonfitting segment stops selection", group.folders.size() == 1 && group.folders[0]->selected.empty() &&
                !group.takeOne(store->records(), 3) && fs::exists(old / "spool" / olderSegmentName(1)));
            check("newest chosen", rows.size() == 2 && jsafe::parse(rows.back().line)["takenFrom"][1] == 3);
            store->records().add("event", {{"text", string(1000, 'd')}});
            store->records().enforceCap({});
            rows = store->records().backlog({}, 10);
            check("cap drops taken before current", rows.size() == 2 && rows[0].seq == 1 && rows[1].seq == 3);
            check("middle hole declared", store->records().skipped(3).contains(2));
            store->records().closeClean(); store.reset();
            store.reset(newDiskStore(current, 3, 2800, "limits-new"));
            check("middle hole survives reopen", store->records().skipped(3).contains(2));
            records::RangeSet done; done.add(1, 3);
            store->records().settleSkipped(done, {}, true);
            store->records().settle(3);
            for (auto& f : group.folders) f->nextTake = {};
            check("room reconsidered", group.takeOne(store->records(), 3));
        }
        {
            auto base = root / "selection-memory", old = base / "logs", current = base / "logs-2";
            folder(old, mark, "selection-old", 4); folder(current, mark, "selection-new");
            for (uint64_t i = 1; i <= 3; ++i) segment(old, {event(i, "selected")});
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 2000, "selection-new"));
            OlderFolders group({current, base, {}, root}); group.scan("app-one", store->records());
            check("selection starts with oldest of fitting suffix", group.takeOne(store->records(), 3));
            auto& f = *group.folders[0];
            check("selection retains no parsed rows or images", f.selected.size() == 2 && all_of(f.selected.begin(), f.selected.end(), [](const auto& s) { return s.rows.empty() && s.images.empty(); }));
            store->records().addImage("image", "new-local", vector<unsigned char>(1900, 'x'));
            check("real room is checked when segment turn arrives", !group.takeOne(store->records(), 3) && f.selected.empty() &&
                f.nextTake > chrono::steady_clock::now() && fs::exists(old / "spool" / olderSegmentName(2)));
            check("real size failure waits for next look", !group.takeOne(store->records(), 3));
        }
        {
            auto base = root / "inspect-stop", old = base / "logs", current = base / "logs-2";
            folder(old, mark, "inspect-old", 4); folder(current, mark, "inspect-new");
            segment(old, {event(1, "first"), event(2, "later")});
            fs::create_directory(old / "spool" / olderSegmentName(3));
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "inspect-new", lastLogFolderPath(base, mark)));
            OlderFolders group({current, base, {}, base}); group.scan("app-one", store->records());
            check("inspect stops before later unreadable segment", group.folders.size() == 1 && group.folders[0]->readable);
            OlderSegment s; s.file = old / "spool" / olderSegmentName(1); s.first = 1; s.last = 2;
            check("inspect stops at first unheld row", readOlderSegment(s, {}, 0, true) && s.unsentRows == 1 && s.rows.empty());
            auto& logs = *group.folders[0]->logs;
            logs.acceptedId("app-one", PushKind::Logs);
            auto last = lastLogFolderPath(base, mark);
            auto time = fs::file_time_type::clock::now() - chrono::hours(1);
            fs::last_write_time(last, time);
            logs.acceptedId("app-one", PushKind::Logs);
            check("older acceptance avoids unchanged last-folder write", fs::last_write_time(last) == time);
        }
        for (bool reopen : {false, true}) {
            auto base = root / (reopen ? "age-reopen" : "age"), old = base / "logs", current = base / "logs-2";
            folder(old, mark, "age-old", 2); segment(old, {event(1, "recent-row-old-segment")}, 5);
            write(old / "spool" / "undelivered" / "kept.jpg", "kept");
            folder(current, mark, "age-new");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "age-new"));
            store->records().add("event", {{"text", "before"}});
            OlderSegment s; s.file = old / "spool" / olderSegmentName(1); s.spool = "age-old"; s.first = s.last = 1;
            readOlderSegment(s, {}, 3);
            check("young at admitted from old segment", s.rows.size() == 1 && store->records().takeSegment(s));
            check("mtime preserved", fs::last_write_time(current / "spool" / olderSegmentName(2)) == s.modified);
            store->records().add("event", {{"text", "after"}});
            if (reopen) { store->records().closeClean(); store.reset(newDiskStore(current, 3, 0, "age-new")); }
            store->records().enforceCap({});
            auto rows = store->records().backlog({}, 10);
            check("age removes taken middle segment", rows.size() == 2 && rows[0].seq == 1 && rows[1].seq == 3 && store->records().skipped(3).contains(2));
            check("undelivered stays older", fs::exists(old / "spool" / "undelivered" / "kept.jpg"));
        }
        {
            auto base = root / "empty-held", old = base / "logs", current = base / "logs-2";
            folder(old, mark, "held-old", 3, 2); segment(old, {event(1, "held"), image(2, "held-image")});
            folder(current, mark, "held-new");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "held-new"));
            OlderFolders group({current, base, {}, root}); group.scan("app-one", store->records());
            check("held-only folder needs no gate", !group.available());
            check("held-only spool untouched", readLogFolderMark(old) == mark && fs::exists(old / "spool" / olderSegmentName(1)) && fs::exists(old / "spool" / "img-2.jpg") && !readOlderJson(old / "spool" / "spool.json").contains("taken"));
        }
        {
            auto base = root / "unreadable", old = base / "logs", current = base / "logs-2";
            folder(old, mark, "unreadable-old", 2); folder(current, mark, "unreadable-new");
            fs::create_directory(old / "spool" / olderSegmentName(1));
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "unreadable-new"));
            OlderFolders group({current, base, {}, root}); group.scan("app-one", store->records());
            check("unreadable segment is retained", !group.takeOne(store->records(), 3) && !jsafe::boolean(readLogFolderMark(old), "joined"));
        }
        {
            auto base = root / "paths", logDir = base / "external", state = base / "state" / "binary", parent = logDir / "binary";
            auto current = parent / "logs-2";
            folder(parent / "logs", mark, "external-old", 2); segment(parent / "logs", {event(1, "external")});
            folder(state / "logs", mark, "state-old", 2); segment(state / "logs", {event(1, "state")});
            folder(current, mark, "external-new");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "external-new"));
            OlderFolders group({current, state, logDir, base}); group.scan("app-one", store->records());
            check("external plus state fallback scanned", group.folders.size() == 2);
            group.clear();
            folder(state / "logs-2", mark, "state-new");
            unique_ptr<VenueStore> fallback(newDiskStore(state / "logs-2", 3, 0, "state-new"));
            OlderFolders onlyState({state / "logs-2", state, {}, base}); onlyState.scan("app-one", fallback->records());
            check("failed log-dir scans state only", onlyState.folders.size() == 1 && onlyState.folders[0]->path == state / "logs");
        }
        {
            Capture capture;
            auto base = root / "marks", current = base / "logs-5";
            fs::create_directories(base / "logs");
            write(base / "logs-2" / "mark.json", "{");
            write(base / "logs-3" / "mark.json", Json{{"unknown", true}}.dump());
            folder(base / "logs-4", {{"local", true}}, "local");
            folder(current, mark, "marks-current");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "marks-current"));
            OlderFolders group({current, base, {}, root}); group.scan("app-one", store->records());
            check("absent invalid unknown and local marks silently passed over", !group.available() && capture.lines().empty());
            check("older folder without mark gets no lock file", !fs::exists(base / "logs" / "in-use.lock"));
            Lock lock;
            auto opened = openLogFolder(base, mark, lock.value);
            check("normal open also leaves unmarked folder alone", opened.folder == current && !fs::exists(base / "logs" / "in-use.lock"));
        }
        {
            auto base = root / "discovery", current = base / "logs-4";
            folder(current, mark, "discovery-current");
            for (int i = 1; i <= 3; ++i) {
                auto path = base / (i == 1 ? "logs" : "logs-" + to_string(i));
                folder(path, mark, "discovery-" + to_string(i));
                segment(path, {event(1, "old")});
                logs(path, "old\n", "old\n");
            }
            folder(base / "logs-local", {{"local", true}}, "local");
            segment(base / "logs-local", {event(1, "local")});
            Lock busy; lockLogFolder(base / "logs-2", busy.value);
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "discovery-current"));
            OlderFolders group({current, base, {}, root}); group.scan("app-one", store->records());
            check("busy and local excluded", group.folders.size() == 2);
            releaseLogFolder(busy.value);
            group.scan("app-one", store->records());
            check("busy stays excluded for run", group.folders.size() == 2);
            unique_ptr<VenueStore> memory(newMemoryStore(1048576, 3, true, "mem"));
            OlderFolders none({root / "must-not-exist" / "logs", root / "must-not-exist", {}, root});
            none.scan("app-one", memory->records());
            check("memory has no older operations", !none.available() && !memory->records().supportsTakeover() && !fs::exists(root / "must-not-exist"));
#ifndef _WIN32
            auto link = base / "logs-5";
            fs::create_directory_symlink(base / "logs", link);
            Lock l;
            check("older link not followed", !openOlderLogFolder(link, root, l.value));
            // A lock file that is a link stands for a disk where locking does not work.
            auto noLock = base / "logs-6";
            folder(noLock, mark, "no-lock", 2);
            fs::remove(noLock / "in-use.lock");
            fs::create_symlink(base / "nowhere", noLock / "in-use.lock");
            check("a folder that cannot be locked is still opened", lockLogFolder(noLock, l.value) == FolderLock::Unknown &&
                  openOlderLogFolder(noLock, root, l.value) && !fs::exists(base / "nowhere"));
#endif
        }
        {
            auto base = root / "unconfirmed-locks", old = base / "logs", busy = base / "logs-2", current = base / "logs-3";
            folder(old, mark, "free-old", 2); segment(old, {event(1, "free")});
            folder(busy, mark, "busy-old", 2); segment(busy, {event(1, "busy")});
            folder(current, mark, "lock-current");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "lock-current"));
            Lock held, probe;
            lockLogFolder(busy, held.value);
            OlderFolders group({current, base, {}, root});
            group.scan("app-one", store->records(), false);
            check("saved-id candidate keeps no lock", group.available() && group.folders.empty() && lockLogFolder(old, probe.value) == FolderLock::Held);
            releaseLogFolder(probe.value); releaseLogFolder(held.value);
            group.scan("app-one", store->records());
            check("confirmed scan revisits previously busy folder", group.folders.size() == 2);
            check("confirmed scan holds sending lock", lockLogFolder(old, probe.value) == FolderLock::Busy);
        }
        for (bool held : {false, true}) {
            auto base = root / (held ? "held-on-way" : "expired-on-way"), old = base / "logs", current = base / "logs-2";
            folder(old, mark, "drop-old", 2); folder(current, mark, "drop-new");
            segment(old, {event(1, "drop", unixMs() - 4LL * 86400000)});
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "drop-new"));
            {
                OlderFolders group({current, base, {}, root}); group.scan("app-one", store->records());
                if (held) group.folders[0]->held.add(1);
                detail::takeForTest = [](auto step, const auto&) { return step != detail::TakeStep::BeforeJoined; };
                check("unsent rows dropped on takeover", group.takeOne(store->records(), 3) && store->records().backlog({}, 10).empty());
                detail::takeForTest = {};
                check("drop remembers takeover before joined", !jsafe::boolean(readLogFolderMark(old), "joined") &&
                    jsafe::boolean(readOlderJson(old / "spool" / "spool.json"), "taken"));
            }
            OlderFolders next({current, base, {}, root}); next.scan("app-one", store->records());
            next.takeOne(store->records(), 3);
            check("prior drop finishes joined on next run", jsafe::boolean(readLogFolderMark(old), "joined"));
        }
        for (bool sameId : {false, true}) {
            Capture capture;
            Fleet fleet; fleet.whoamiStatus = 503; fleet.recordsStatus = 503;
            auto opt = options(fleet);
            auto base = root / (sameId ? "confirm-saved" : "replace-saved"), first = base / "logs", second = base / "logs-2", current = base / "logs-3";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-one";
            folder(first, m, "first-old", 2); segment(first, {event(1, "first-old")});
            m["id"] = "app-two";
            folder(second, m, "second-old", 2); segment(second, {event(1, "second-old")});
            folder(current, logFolderMark(fleet.url, opt.token), "confirm-current");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "confirm-current"));
            PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "confirmed-live");
            check("saved id tries current records", until([&] { lock_guard<mutex> lock(fleet.mu); return !fleet.requests.empty(); }));
            auto waiting = capture.lines();
            check("saved id never asks or announces waiting", fleet.asks == 0 && waiting.find("app id") == string::npos);
            check("unconfirmed scan makes no other-id claim", waiting.find(", not sent") == string::npos);
            {
                Lock a, b;
                check("server wait leaves all older locks free", lockLogFolder(first, a.value) == FolderLock::Held &&
                    lockLogFolder(second, b.value) == FolderLock::Held);
            }
            if (!sameId) opt.identity->refused("app-one");
            fleet.recordsStatus = 200;
            fleet.identity = sameId ? 1 : 2; fleet.whoamiStatus = 200;
            if (sameId) sender.alert("note", "retry-confirmation");
            check("confirmed selection delivers correct older records", until([&] { sender.shipLogs(); return fleet.count(sameId ? "first-old" : "second-old") == 1; }));
            check("current proceeds after confirmation", until([&] { return fleet.count("confirmed-live") == 1; }));
            auto rejected = sameId ? second : first;
            check("different-id notice after confirmation once", until([&] { return occurrences(capture.lines(), "stay in " + rejected.string() + ", not sent") == 1; }));
            auto finished = sameId ? first : second;
            check("records-only folder joined", until([&] { return jsafe::boolean(readLogFolderMark(finished), "joined"); }));
            Lock released;
            check("finished record folder released during run", lockLogFolder(finished, released.value) == FolderLock::Held);
            sender.shutdown();
            check("rejected notice stays once", occurrences(capture.lines(), "stay in " + rejected.string() + ", not sent") == 1);
        }
        {
            Capture capture;
            Fleet fleet; auto opt = options(fleet);
            auto base = root / "unreadable-log", old = base / "logs", current = base / "logs-2";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-one";
            folder(old, m, "unreadable-log-old"); folder(current, logFolderMark(fleet.url, opt.token), "unreadable-log-current");
            logs(old, "unreadable-app\n", "readable-sup\n"); logs(current, "current-app\n", "current-sup\n");
            UnreadableLog blocked(old / "app-2026-12-01.log");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "unreadable-log-current"));
            PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "confirm-logs"); sender.shipLogs();
            check("unreadable older log permits current logs", until([&] { return fleet.line("sup:current-sup") >= 0 && fleet.line("app:current-app") >= 0; }));
            check("unreadable older log says it stayed", occurrences(capture.lines(), "[log] some older log lines in " + old.string() + " cannot be read; they stay there") == 1 &&
                capture.lines().find("[log] the older log lines in " + old.string() + " are sent") == string::npos);
            auto cursor = readOlderJson(old / "push-cursor.json");
            check("unreadable log cursor not advanced", jsafe::i64(jsafe::object(cursor, "app"), "offset") == 0 && fs::file_size(old / "app-2026-12-01.log") > 0);
            Lock released;
            check("finished log folder released during run", lockLogFolder(old, released.value) == FolderLock::Held);
            sender.shutdown();
        }
        // Refusals after confirmation must exhaust both older log budgets.
        {
            Fleet fleet; auto opt = options(fleet);
            auto base = root / "refused-logs", old = base / "logs", current = base / "logs-2";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-one";
            folder(old, m, "refused-old", 2); folder(current, logFolderMark(fleet.url, opt.token), "refused-new");
            segment(old, {event(1, "refused-record")});
            logs(old, "older-refused-app\n", "older-refused-sup\n");
            logs(current, "current-refused-app\n", "current-refused-sup\n");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "refused-new"));
            atomic<int> passes{0};
            detail::senderPassForTest = [&] { ++passes; };
            fleet.afterRecords = [&] { fleet.refuseFirst = true; fleet.whoamiStatus = 401; };
            PushSender sender(opt, *store, {}, {current, base, {}, base});
            detail::senderPassForTest = {};
            sender.alert("note", "refusal-trigger"); sender.shipLogs();
            check("older logs refused after confirmation", until([&] { return opt.identity->inDoubt() && fleet.asks >= 2; }));
            int before = passes;
            this_thread::sleep_for(chrono::seconds(1));
            check("401 sender passes stay small for one second", passes - before < 30);
            check("older lines still wait during refusal", fleet.line("app:older-refused-app") < 0);
            { lock_guard<mutex> lock(fleet.mu); fleet.afterRecords = {}; }
            fleet.refuseFirst = false; fleet.whoamiStatus = 200;
            check("acceptance resumes older then current logs", until([&] { sender.shipLogs(); return fleet.line("sup:current-refused-sup") >= 0; }, 7000));
            sender.shutdown();
            for (const string src : {"app", "sup"}) {
                string a = src + ":older-refused-" + src, b = src + ":current-refused-" + src;
                check("older refused source arrives before current", fleet.line(a) >= 0 && fleet.line(a) < fleet.line(b));
                lock_guard<mutex> lock(fleet.mu);
                check("refused source lines once", count(fleet.lines.begin(), fleet.lines.end(), a) == 1 && count(fleet.lines.begin(), fleet.lines.end(), b) == 1);
            }
        }
        for (int work = 0; work < 4; ++work) {
            Fleet fleet; auto opt = options(fleet);
            auto base = root / ("scan-count-" + to_string(work)), old = base / "logs", current = base / "logs-2";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = work == 1 ? "app-two" : "app-one";
            folder(old, m, "count-old", 2, work == 0 ? 1 : 0); segment(old, {event(1, "count-old")});
            if (work == 3) {
                fs::remove(old / "spool" / olderSegmentName(1));
                auto meta = readOlderJson(old / "spool" / "spool.json"); meta["taken"] = true;
                write(old / "spool" / "spool.json", meta.dump());
                setLogFolderJoined(old);
            }
            folder(current, logFolderMark(fleet.url, opt.token), "count-new");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "count-new"));
            atomic<int> reads{0}, passes{0};
            detail::senderPassForTest = [&] {
                ++passes;
                detail::logFolderForTest = [&](auto step, const auto& path) {
                    if (step == detail::LogFolderStep::BeforeRead && path == old) ++reads;
                    return true;
                };
            };
            PushSender sender(opt, *store, {}, {current, base, {}, base});
            detail::senderPassForTest = {};
            for (int i = 0; i < 3; ++i) {
                string text = "count-live-" + to_string(i);
                sender.alert("note", text);
                check("scan count current accepted", until([&] { return fleet.count(text) == 1; }));
            }
            if (work == 2) check("scan count older accepted", until([&] { return fleet.count("count-old") == 1; }));
            sender.shutdown();
            check("folder read only in two scans across passes and acceptances", reads == 2 && passes > 2);
            check("no extra identity request without eligible work", fleet.asks == 0);
        }
        // The local server also checks record ordering and log positions.
        for (bool acceptedCurrent : {false, true}) {
            Fleet fleet;
            auto opt = options(fleet);
            auto base = root / (acceptedCurrent ? "accepted" : "query"), old = base / "logs", current = base / "logs-2";
            auto oldMark = logFolderMark(fleet.url, "old-token"); oldMark["id"] = "app-one";
            auto currentMark = logFolderMark(fleet.url, opt.token);
            folder(old, oldMark, "old-wire", 6, 1);
            segment(old, {event(1, "saved-held"), event(2, "server-next"), image(3, "wire-image"), event(4, "server-ahead"), event(5, "wire-event")});
            folder(current, currentMark, "new-wire");
            logs(old, "older-app\npartial", "older-sup\n");
            logs(current, "current-app\n", "current-sup\n");
            write(lastLogFolderPath(base, oldMark), Json{{"records", "old-wire"}, {"logs", "old-wire"}}.dump());
            if (acceptedCurrent) write(lastLogFolderPath(base, currentMark), Json{{"records", "new-wire"}}.dump());
            {
                lock_guard<mutex> lock(fleet.mu);
                auto& app = fleet.apps["app-one"]; app.spool = acceptedCurrent ? "new-wire" : "old-wire";
                if (!acceptedCurrent) { app.have.add(1, 2); app.have.add(4); }
            }
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "new-wire", lastLogFolderPath(base, currentMark)));
            PushSender sender(opt, *store, {}, {current, base, {}, base});
            sender.alert("note", "live"); sender.shipLogs();
            check("wire takeover delivered", until([&] { return fleet.count("wire-event") == 1 && fleet.count("wire-image") == 1 && fleet.line("sup:current-sup") >= 0; }));
            check("sender stopped", sender.shutdown());
            check("accepted request confirms token without whoami", fleet.asks == 0);
            check("held rows not copied", fleet.count("saved-held") == 0 && fleet.count("server-next") == (acceptedCurrent ? 1 : 0) &&
                  fleet.count("server-ahead") == (acceptedCurrent ? 1 : 0));
            {
                lock_guard<mutex> lock(fleet.mu);
                bool query = !fleet.requests.empty() && jsafe::str(fleet.requests[0], "spool") == "old-wire" &&
                    jsafe::u64(fleet.requests[0], "from") == 1 && jsafe::u64(fleet.requests[0], "count") == 0 && !fleet.requests[0].contains("gone");
                check("question first or omitted for accepted current", query == !acceptedCurrent);
                check("takenFrom never on wire", !fleet.provenance);
                check("lines once", count(fleet.lines.begin(), fleet.lines.end(), "app:older-app") == 1 && count(fleet.lines.begin(), fleet.lines.end(), "app:partial") == 1);
            }
            check("older app before current", fleet.line("app:older-app") < fleet.line("app:current-app"));
            check("older sup before current", fleet.line("sup:older-sup") < fleet.line("sup:current-sup"));
            auto expected = oldMark; expected["joined"] = true;
            check("only joined changed", readLogFolderMark(old) == expected);
        }
        for (int size : {1, 6, 20}) {
            Fleet fleet;
            auto opt = options(fleet);
            auto base = root / ("logs-" + to_string(size)), old = base / "logs", second = base / "logs-2", current = base / "logs-3";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-one";
            auto cm = logFolderMark(fleet.url, opt.token);
            folder(old, m, "log-old"); folder(second, m, "log-second"); folder(current, cm, "log-current");
            string a(size, 'a'), b(6, 'b'), c(6, 'c');
            logs(old, a + "\n", a + "\n"); logs(second, b + "\n", b + "\n"); logs(current, c + "\n", c + "\n");
            for (const string prefix : {"app-", "anchorbolt-"}) {
                fs::last_write_time(old / (prefix + "2026-12-01.log"), fs::file_time_type::clock::now() - chrono::hours(2));
                fs::last_write_time(second / (prefix + "2026-12-01.log"), fs::file_time_type::clock::now() - chrono::hours(1));
            }
            write(lastLogFolderPath(base, cm), Json{{"logs", "log-old"}}.dump());
            {
                lock_guard<mutex> lock(fleet.mu);
                for (const string src : {"app", "sup"}) fleet.apps["app-one"].pos[src] = {{"file", "app-2099-12-01.log"}, {"end", 9000}};
            }
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "log-current", lastLogFolderPath(base, cm)));
            PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "confirm-logs"); sender.shipLogs();
            check("all log lengths delivered", until([&] { return fleet.line("sup:" + c) >= 0; }));
            sender.shutdown();
            for (const string src : {"app:", "sup:"}) {
                check("two older folders before current", fleet.line(src + a) >= 0 && fleet.line(src + a) < fleet.line(src + b) && fleet.line(src + b) < fleet.line(src + c));
                lock_guard<mutex> lock(fleet.mu);
                check("equal names and lengths once", count(fleet.lines.begin(), fleet.lines.end(), src + a) == 1 && count(fleet.lines.begin(), fleet.lines.end(), src + b) == 1 && count(fleet.lines.begin(), fleet.lines.end(), src + c) == 1);
            }
        }
        {
            Fleet fleet;
            auto opt = options(fleet);
            auto base = root / "log-restart", old = base / "logs", current = base / "logs-2";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-one";
            auto cm = logFolderMark(fleet.url, opt.token);
            folder(old, m, "restart-old"); folder(current, cm, "restart-new");
            folder(old, m, "restart-old", 3, 2); segment(old, {event(1, "already-sent"), image(2, "sent-image")});
            auto meta = readOlderJson(old / "spool" / "spool.json");
            auto before = fs::last_write_time(old / "spool" / olderSegmentName(1));
            logs(old, "old-a\n", "old-s\n"); logs(current, "new-a\n", "new-s\n");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "restart-new", lastLogFolderPath(base, cm)));
            fleet.afterLog = [&](const string& src) {
                if (src == "sup") { opt.identity->refused("app-one"); fleet.whoamiStatus = 503; }
            };
            {
                PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "confirm-logs"); sender.shipLogs();
                check("older batch before stop", until([&] { return fleet.line("sup:old-s") >= 0; }));
                check("stop between folders", sender.shutdown());
            }
            check("current waited", fleet.line("app:new-a") < 0 && fleet.line("sup:new-s") < 0);
            auto saved = store->loadCursor();
            check("current resets persisted", jsafe::boolean(jsafe::object(saved, "app"), "reset") && jsafe::boolean(jsafe::object(saved, "sup"), "reset"));
            { lock_guard<mutex> lock(fleet.mu); fleet.afterLog = {}; }
            fleet.whoamiStatus = 200;
            store.reset(newDiskStore(current, 3, 0, "restart-new", lastLogFolderPath(base, cm)));
            {
                PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "confirm-logs"); sender.shipLogs();
                check("current resumes after restart", until([&] { return fleet.line("sup:new-s") >= 0; }));
                sender.shutdown();
            }
            { lock_guard<mutex> lock(fleet.mu); check("restart does not repeat older logs", count(fleet.lines.begin(), fleet.lines.end(), "app:old-a") == 1 && count(fleet.lines.begin(), fleet.lines.end(), "sup:old-s") == 1); }
            check("log-only folder keeps segments images metadata and mark", readLogFolderMark(old) == m &&
                readOlderJson(old / "spool" / "spool.json") == meta && fs::exists(old / "spool" / "img-2.jpg") &&
                fs::last_write_time(old / "spool" / olderSegmentName(1)) == before);
            check("current acceptance replaces older log id", jsafe::str(readOlderJson(lastLogFolderPath(base, cm)), "logs") == "restart-new");
        }
        for (bool restart : {false, true}) {
            Fleet fleet;
            auto opt = options(fleet);
            auto base = root / (restart ? "hole-reopen" : "hole"), old = base / "logs", current = base / "logs-2";
            folder(old, mark, "hole-old", 2); segment(old, {event(1, string(1000, 't'))}, 1);
            folder(current, mark, "hole-new");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 2400, "hole-new"));
            auto& spool = store->records();
            spool.add("event", {{"text", string(1000, 'a')}});
            OlderSegment s; s.file = old / "spool" / olderSegmentName(1); s.first = s.last = 1; s.spool = "hole-old";
            readOlderSegment(s, {}, 3); check("hole fixture import", spool.takeSegment(s));
            spool.add("event", {{"text", string(1000, 'b')}}); spool.enforceCap({});
            if (restart) { spool.closeClean(); store.reset(newDiskStore(current, 3, 2400, "hole-new")); }
            PushSender sender(opt, *store); sender.alert("note", "past-hole");
            check("server moves beyond middle hole", until([&] { lock_guard<mutex> lock(fleet.mu); return fleet.apps["app-one"].have.contiguous() >= 4; }));
            sender.shutdown();
            check("taken segment not sent after cap", fleet.count(string(1000, 't')) == 0);
        }
        {
            Capture capture;
            Fleet fleet; fleet.queryStatus = 503;
            auto opt = options(fleet);
            auto base = root / "query-failed", old = base / "logs", current = base / "logs-2";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-one";
            auto cm = logFolderMark(fleet.url, opt.token);
            folder(old, m, "retry-old", 2); segment(old, {event(1, "retry-old")});
            folder(current, cm, "retry-new");
            write(lastLogFolderPath(base, m), Json{{"records", "retry-old"}}.dump());
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "retry-new"));
            PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "retry-live");
            check("failed question never delays current record", until([&] { return fleet.count("retry-live") == 1; }, 1000));
            check("older records follow failed question", until([&] { return fleet.count("retry-old") == 1; }));
            sender.shutdown();
            check("possible duplicates said once", occurrences(capture.lines(), "a few of them can be stored twice") == 1);
            { lock_guard<mutex> lock(fleet.mu);
                check("question never repeats after current accepted", count_if(fleet.requests.begin(), fleet.requests.end(), [](const auto& r) { return jsafe::str(r, "spool") == "retry-old"; }) == 1);
                check("current directly follows failed question", fleet.requests.size() >= 2 && jsafe::str(fleet.requests[0], "spool") == "retry-old" && jsafe::str(fleet.requests[1], "spool") == "retry-new");
            }
        }
        {
            Fleet fleet; auto opt = options(fleet);
            auto base = root / "spool-without-id", old = base / "logs", current = base / "logs-2";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-one";
            folder(old, m, "no-id-old", 2); segment(old, {event(1, "no-id-old")}); write(old / "spool" / "spool.json", "{");
            folder(current, logFolderMark(fleet.url, opt.token), "no-id-new");
            logs(old, "no-id-app\n", "no-id-sup\n"); logs(current, "no-id-live\n", "no-id-live\n");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "no-id-new"));
            PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "no-id"); sender.shipLogs();
            check("log lines beside an unreadable spool are sent", until([&] { return fleet.line("sup:no-id-live") >= 0; }) && fleet.line("app:no-id-app") >= 0);
            sender.shutdown();
            check("records of an unreadable spool stay", fleet.count("no-id-old") == 0 && fs::exists(old / "spool" / olderSegmentName(1)));
        }
        for (bool fresh : {false, true}) {
            Fleet fleet;
            auto opt = options(fleet);
            auto base = root / (fresh ? "fresh-log" : "missing-cursor"), old = base / "logs", current = base / "logs-2";
            auto cm = logFolderMark(fleet.url, opt.token), m = cm;
            if (!fresh) m["id"] = "app-one";
            folder(old, m, "cursor-old"); folder(current, cm, "cursor-new");
            logs(old, "untold\n", "untold-sup", false); logs(current, "current\n", "current-sup\n");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "cursor-new"));
            PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "confirm-logs"); sender.shipLogs();
            check("cursor decision permits current progress", until([&] { return fleet.line("sup:current-sup") >= 0; }));
            sender.shutdown();
            check("no cursor only fresh marks send", (fleet.line("app:untold") >= 0) == fresh && (fleet.line("sup:untold-sup") >= 0) == fresh);
            check("missing cursor leaves old files", fs::exists(old / "app-2026-12-01.log"));
        }
        {
            Fleet fleet; fleet.whoamiStatus = 503;
            auto opt = options(fleet);
            auto base = root / "away", old = base / "logs", current = base / "logs-2";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-one";
            folder(old, m, "away-old", 2); segment(old, {event(1, "away-old")});
            folder(current, logFolderMark(fleet.url, opt.token), "away-new");
            logs(old, "away-old-app\n", "away-old-sup\n"); logs(current, "away-live-app\n", "away-live-sup\n");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "away-new"));
            PushSender sender(opt, *store, {}, {current, base, {}, base});
            sender.alert("note", "away-live"); sender.shipLogs();
            check("saved id current arrives without whoami", until([&] { return fleet.count("away-live") == 1; }, 1000));
            check("acceptance sends older records and all logs", until([&] { return fleet.count("away-old") == 1 && fleet.line("sup:away-live-sup") >= 0; }));
            sender.shutdown();
            check("whoami never requested for older folder", fleet.asks == 0);
            lock_guard<mutex> lock(fleet.mu);
            check("current event before takeover", fleet.received.size() == 2 && jsafe::str(fleet.received.front(), "body").find("away-live") != string::npos);
            for (const string line : {"app:away-old-app", "sup:away-old-sup", "app:away-live-app", "sup:away-live-sup"})
                check("away logs exactly once", count(fleet.lines.begin(), fleet.lines.end(), line) == 1);
        }
        {
            Fleet fleet; fleet.queryStatus = fleet.recordsStatus = fleet.logStatus = 503;
            auto opt = options(fleet);
            auto base = root / "all-away", old = base / "logs", current = base / "logs-2";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-one";
            folder(old, m, "all-old", 3); segment(old, {event(1, "held-away"), event(2, "unsent-away")});
            folder(current, logFolderMark(fleet.url, opt.token), "all-new");
            logs(old, "all-old-app\n", "all-old-sup\n"); logs(current, "all-new-app\n", "all-new-sup\n");
            write(lastLogFolderPath(base, m), Json{{"records", "all-old"}}.dump());
            { lock_guard<mutex> lock(fleet.mu); fleet.apps["app-one"].spool = "all-old"; fleet.apps["app-one"].have.add(1); }
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "all-new"));
            PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "all-live");
            check("outage still tries question and current", until([&] { lock_guard<mutex> lock(fleet.mu); return fleet.requests.size() >= 2; }));
            { Lock probe; check("outage retains no older lock", lockLogFolder(old, probe.value) == FolderLock::Held); }
            fleet.queryStatus = fleet.recordsStatus = fleet.logStatus = 200;
            sender.alert("note", "all-back"); sender.shipLogs();
            check("recovery sends older and current", until([&] { return fleet.count("unsent-away") == 1 && fleet.count("all-live") == 1 && fleet.line("sup:all-new-sup") >= 0; }));
            sender.shutdown();
            check("question answer prevents held row repetition", fleet.count("held-away") == 0 && fleet.asks == 0);
            lock_guard<mutex> lock(fleet.mu);
            check("retried question immediately precedes accepted current", fleet.requests.size() >= 4 && jsafe::str(fleet.requests[2], "spool") == "all-old" && jsafe::str(fleet.requests[3], "spool") == "all-new");
        }
        {
            Fleet fleet; fleet.recordsStatus = 503;
            auto opt = options(fleet);
            auto base = root / "records-away", old = base / "logs", current = base / "logs-2";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-one";
            folder(old, m, "logs-wait-old", 2); folder(current, logFolderMark(fleet.url, opt.token), "logs-wait-new");
            segment(old, {event(1, "wait-old-record")});
            write(lastLogFolderPath(base, m), Json{{"records", "logs-wait-old"}}.dump());
            logs(old, "wait-old-app\n", "wait-old-sup\n"); logs(current, "wait-new-app\n", "wait-new-sup\n");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "logs-wait-new"));
            detail::olderTurnForTest = chrono::milliseconds(300);
            PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "wait-live"); sender.shipLogs();
            detail::olderTurnForTest = chrono::milliseconds(0);
            check("records failure starts log clock", until([&] { lock_guard<mutex> lock(fleet.mu); return !fleet.requests.empty(); }));
            this_thread::sleep_for(chrono::milliseconds(100));
            check("current logs wait before deadline", fleet.line("app:wait-new-app") < 0 && fleet.line("sup:wait-new-sup") < 0);
            check("current logs released after deadline", until([&] { sender.shipLogs(); return fleet.line("app:wait-new-app") >= 0 && fleet.line("sup:wait-new-sup") >= 0; }, 2000));
            check("log acceptance confirms and opens older", until([&] { sender.shipLogs(); return fleet.line("sup:wait-old-sup") >= 0; }));
            check("takeover waits while no records request is accepted", fs::exists(old / "spool" / olderSegmentName(1)));
            fleet.recordsStatus = 200; sender.alert("note", "wait-back");
            check("older record follows the first accepted request", until([&] { return fleet.count("wait-old-record") == 1; }));
            sender.shutdown();
            check("log confirmation never needs whoami", fleet.asks == 0);
        }
        for (bool restart : {false, true}) {
            Capture capture;
            Fleet fleet; fleet.logDelay = 25;
            auto opt = options(fleet);
            auto base = root / (restart ? "turn-restart" : "turns"), old = base / "logs", current = base / "logs-2";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-one";
            auto cm = logFolderMark(fleet.url, opt.token);
            folder(old, m, "turn-old"); folder(current, cm, "turn-new");
            string lines;
            const int total = 6000;
            for (int i = 0; i < total; ++i) lines += "old-" + to_string(i) + "\n";
            logs(old, lines, lines); logs(current, "turn-live-app\n", "turn-live-sup\n");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "turn-new", lastLogFolderPath(base, cm)));
            detail::olderTurnForTest = chrono::milliseconds(100);
            {
                PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "turn-live"); sender.shipLogs();
                check("current log gets a turn before older finishes", until([&] { sender.shipLogs(); return fleet.line("sup:turn-live-sup") >= 0; }));
                check("older tail remains when current arrives", fleet.line("app:old-5999") < 0 && fleet.line("sup:old-5999") < 0);
                if (restart) fleet.logStatus = 503;
                else check("later turns finish older logs", until([&] { sender.shipLogs(); return fleet.line("sup:old-5999") >= 0 && fleet.line("app:old-5999") >= 0; }, 10000));
                sender.shutdown();
            }
            check("time limit announcement once", occurrences(capture.lines(), "older log lines have been going first for 10 minutes") == 1);
            check("older folder named once over all turns", occurrences(capture.lines(), "[log] sending the older log lines in ") == 1);
            if (restart) {
                store.reset(newDiskStore(current, 3, 0, "turn-new", lastLogFolderPath(base, cm)));
                fleet.logStatus = 200;
                PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "turn-restarted"); sender.shipLogs();
                check("restart finishes remaining turns", until([&] { sender.shipLogs(); return fleet.line("sup:old-5999") >= 0 && fleet.line("app:old-5999") >= 0; }, 10000));
                sender.shutdown();
            }
            detail::olderTurnForTest = chrono::milliseconds(0);
            lock_guard<mutex> lock(fleet.mu);
            map<string, int> counts;
            for (auto& line : fleet.lines) ++counts[line];
            bool once = counts["app:turn-live-app"] == 1 && counts["sup:turn-live-sup"] == 1;
            for (int i = 0; i < total; ++i) for (const string src : {"app:", "sup:"}) once &= counts[src + "old-" + to_string(i)] == 1;
            check("every older and current line exactly once across turns", once);
        }
#ifndef _WIN32
        if (geteuid() == 0) cout << "SKIP older-folders: unwritable folders as root\n";
        else for (bool spoolOnly : {false, true}) {
            Fleet fleet; auto opt = options(fleet);
            auto base = root / (spoolOnly ? "unwritable-spool" : "unwritable-folder"), old = base / "logs", good = base / "logs-2", current = base / "logs-3";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-one";
            auto cm = logFolderMark(fleet.url, opt.token);
            folder(old, m, "unwritable-old", 2); segment(old, {event(1, "unwritable-old")}); logs(old, "blocked-app\n", "blocked-sup\n");
            folder(good, m, "writable-old", 2); segment(good, {event(1, "writable-old")}); logs(good, "good-app\n", "good-sup\n");
            folder(current, cm, "writable-new"); logs(current, "live-app\n", "live-sup\n");
            Lock createLock; lockLogFolder(old, createLock.value); releaseLogFolder(createLock.value);
            auto blocked = spoolOnly ? old / "spool" : old;
            auto mode = fs::status(blocked).permissions();
            fs::permissions(blocked, fs::perms::owner_read | fs::perms::owner_exec);
            auto snapshot = [&] {
                map<string, string> files;
                for (auto& e : fs::recursive_directory_iterator(old)) if (e.is_regular_file()) {
                    ifstream in(e.path(), ios::binary); files[e.path().string()] = string(istreambuf_iterator<char>(in), {});
                }
                return files;
            };
            map<string, string> before;
            for (int run = 0; run < 2; ++run) {
                Capture capture;
                unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "writable-new"));
                PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "writable-live-" + to_string(run)); sender.shipLogs();
                string phrase = "logs and records in " + old.string() + " stay there, not sent: cannot write there (";
                check("unwritable folder says why once", until([&] { return occurrences(capture.lines(), phrase) == 1; }));
                check("current records and logs pass unwritable folder", until([&] { return fleet.count("writable-live-" + to_string(run)) == 1 && fleet.line("sup:live-sup") >= 0; }));
                check("writable neighbor still sent", until([&] { return fleet.count("writable-old") == 1 && fleet.line("sup:good-sup") >= 0; }));
                sender.shutdown();
                { lock_guard<mutex> lock(fleet.mu);
                    check("unwritable note event once per run", count_if(fleet.received.begin(), fleet.received.end(), [&](const auto& r) {
                        return jsafe::str(r, "event") == "note" && jsafe::str(r, "body").find(phrase) != string::npos;
                    }) == run + 1);
                }
                check("unwritable folder sends no content", fleet.count("unwritable-old") == 0 && fleet.line("app:blocked-app") < 0 && fleet.line("sup:blocked-sup") < 0);
                check("failed write leaves no pending current takeover", !store->records().takingFrom("unwritable-old"));
                Lock probe; check("unwritable folder releases lock", lockLogFolder(old, probe.value) == FolderLock::Held);
                if (run) check("second start changes no older content", before == snapshot());
                before = snapshot();
                store->records().closeClean();
            }
            fs::permissions(blocked, mode);
        }
#endif
        for (bool disk : {false, true}) {
            Capture capture;
            Fleet fleet; fleet.whoamiStatus = 401;
            auto opt = options(fleet); opt.identity = make_shared<AppIdentity>();
            auto base = root / "empty-id", current = base / "logs";
            unique_ptr<VenueStore> store;
            if (disk) { folder(current, logFolderMark(fleet.url, opt.token), "empty-id"); store.reset(newDiskStore(current, 3, 0, "empty-id")); }
            else store.reset(newMemoryStore(1048576, 3, true, "empty-id"));
            PushSender sender(opt, *store, {}, disk ? OlderFoldersOptions{current, base, {}, base} : OlderFoldersOptions{});
            check("401 empty-id wording", until([&] {
                return occurrences(capture.lines(), string("; the app runs; records and logs are kept ") +
                    (disk ? "in this token's log folder" : "in memory") + " and go out when the server accepts this token") == 1;
            }));
            sender.shutdown();
        }
        {
            Fleet fleet; auto opt = options(fleet);
            auto base = root / "imported-doubt", old = base / "logs", current = base / "logs-2";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-one";
            folder(old, m, "doubt-old", 3); folder(current, logFolderMark(fleet.url, opt.token), "doubt-new");
            segment(old, {event(1, "taken-before-doubt")}); segment(old, {event(2, "left-after-doubt")});
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "doubt-new"));
            fleet.afterRecords = [&] {
                if (any_of(fleet.received.begin(), fleet.received.end(), [](const auto& r) { return jsafe::str(r, "body").find("taken-before-doubt") != string::npos; })) {
                    opt.identity->refused("app-one"); fleet.whoamiStatus = 503;
                }
            };
            PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "first-current");
            check("renewed doubt still sends already taken rows", until([&] { return opt.identity->inDoubt() && fleet.count("taken-before-doubt") >= 1; }));
            sender.alert("note", "during-doubt");
            check("renewed doubt still sends current rows", until([&] { return fleet.count("during-doubt") >= 1; }));
            sender.shutdown();
            check("renewed doubt stops further takes", fleet.count("left-after-doubt") == 0 && fs::exists(old / "spool" / olderSegmentName(2)));
        }
        {
            Fleet fleet;
            auto opt = options(fleet);
            auto base = root / "imported-identity-change", old = base / "logs", current = base / "logs-2";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-one";
            folder(old, m, "change-old", 2); segment(old, {image(1, "imported-before-change")});
            folder(current, logFolderMark(fleet.url, opt.token), "change-new");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "change-new"));
            detail::senderPassForTest = [&] {
                detail::takeForTest = [&](auto step, const auto&) {
                    if (step == detail::TakeStep::BeforeJoined) {
                        fleet.identity = 2; fleet.refuseFirst = true; opt.identity->refused("app-one");
                    }
                    return true;
                };
            };
            PushSender sender(opt, *store, {}, {current, base, {}, base}); sender.alert("note", "first-current"); sender.shipLogs();
            detail::senderPassForTest = {};
            check("identity changes with imported backlog", until([&] { return opt.identity->id() == "app-two"; }));
            sender.alert("note", "second-current");
            check("current continues under changed id", until([&] { return fleet.count("second-current") == 1; }));
            check("imported rows continue with identity change", until([&] {
                lock_guard<mutex> lock(fleet.mu);
                return any_of(fleet.received.begin(), fleet.received.end(), [](const auto& row) {
                    return jsafe::str(row, "name") == "imported-before-change" && jsafe::str(row, "app") == "app-two";
                });
            }));
            sender.shutdown();
        }
        {
            Capture capture;
            Fleet fleet;
            auto opt = options(fleet);
            auto base = root / "identity-change", old = base / "logs", current = base / "logs-2";
            auto m = logFolderMark(fleet.url, "old-token"); m["id"] = "app-two";
            folder(old, m, "second-old", 2); segment(old, {event(1, "second-old")});
            folder(current, logFolderMark(fleet.url, opt.token), "change-current");
            unique_ptr<VenueStore> store(newDiskStore(current, 3, 0, "change-current"));
            PushSender sender(opt, *store, {}, {current, base, {}, base});
            sender.alert("note", "first-live");
            check("first id accepted", until([&] { return fleet.count("first-live") == 1; }));
            check("ineligible old folder adds no request", fleet.asks == 0);
            check("acceptance alone releases deferred warning", until([&] {
                return occurrences(capture.lines(), "stay in " + old.string() + ", not sent") == 1;
            }));
            fleet.identity = 2; fleet.refuseFirst = true; opt.identity->refused("app-one");
            sender.alert("note", "second-live");
            check("new id confirmed", until([&] { return opt.identity->id() == "app-two"; }));
            sender.shutdown();
            check("second identity old folder not reopened", !fs::exists(old / "in-use.lock") || (fleet.count("second-old") == 0 && fs::exists(old / "spool" / olderSegmentName(1))));
        }
    } catch (const exception& e) { check(string("exception: ") + e.what(), false); }
    cout << "older-folders-selftest: " << checks << " checks, " << failed << " failed\n";
    return failed ? 1 : 0;
}
} // namespace startimpl
