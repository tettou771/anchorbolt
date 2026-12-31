#include "OlderFolders.h"

namespace startimpl {
namespace {
bool regular(const fs::path& path) {
    error_code ec;
    return fs::is_regular_file(fs::symlink_status(path, ec)) && !ec;
}
bool readableCursor(const Json& cursor) {
    if (!cursor.is_object()) return false;
    for (const char* source : {"app", "sup"}) {
        const auto& c = jsafe::object(cursor, source);
        if (!c.contains("file") || !c["file"].is_string() || !c.contains("offset") || !c["offset"].is_number_integer() ||
            jsafe::i64(c, "offset") < 0) return false;
    }
    return true;
}
void say(const string& line) {
    logNotice("anchorbolt") << line;
    eventLog(line, false);
}
class OlderLogView final : public VenueStore {
public:
    OlderLogView(const fs::path& folder, const Json& mark, string spool, const fs::path& last)
        : folder_(folder), mark_(mark), spool_(std::move(spool)), last_(last) {}
    string describe() const override { return folder_.string(); }
    void eventLine(const string&, bool) override {}
    string appLogTarget() override { return {}; }
    string activeLog(const string&) override { return {}; }
    vector<string> logNames(const string& prefix) override {
        vector<string> names;
        error_code ec;
        fs::directory_iterator it(folder_, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            auto n = it->path().filename().string();
            if (n.rfind(prefix, 0) == 0 && n.size() > prefix.size() + 4 &&
                n.compare(n.size() - 4, 4, ".log") == 0 && regular(it->path())) names.push_back(n);
        }
        sort(names.begin(), names.end());
        return names;
    }
    optional<LogSpan> logSpan(const string& name) override {
        if (name.empty() || fs::path(name).filename() != name || !regular(folder_ / name)) return nullopt;
        error_code ec;
        auto bytes = fs::file_size(folder_ / name, ec);
        if (ec || bytes > INT64_MAX) return nullopt;
        return LogSpan{0, (int64_t)bytes};
    }
    string readLog(const string& name, int64_t& off, int64_t limit) override {
        if (!logSpan(name) || off < 0 || limit <= 0) return {};
        ifstream in(folder_ / name, ios::binary);
        if (!in) return {};
        in.seekg(off);
        string data((size_t)limit, '\0');
        in.read(data.data(), (streamsize)data.size());
        data.resize((size_t)max<streamsize>(0, in.gcount()));
        return data;
    }
    bool logsStartFresh() const override {
        return !mark_.contains("id") && !readableCursor(readOlderJson(folder_ / "push-cursor.json"));
    }
    bool olderLogs() const override { return true; }
    void pruneLogs(int, const map<string, string>&) override {}
    Json loadCursor() override { return readOlderJson(folder_ / "push-cursor.json"); }
    bool saveCursor(const Json& cursor) override {
        return fileutil::writeAtomic(folder_ / "push-cursor.json", dumpSafe(cursor) + "\n");
    }
    string cursorLocation() const override { return (folder_ / "push-cursor.json").string(); }
    void acceptedId(const string&, PushKind kind) override {
        if (kind != PushKind::Logs || last_.empty()) return;
        auto j = readOlderJson(last_);
        if (jsafe::str(j, "logs") == spool_) return;
        if (!j.is_object()) j = Json::object();
        j["logs"] = spool_;
        fileutil::writeAtomic(last_, dumpSafe(j) + "\n");
    }
    RecordStore& records() override { throw logic_error("older log view has no record store"); }
private:
    fs::path folder_;
    Json mark_;
    string spool_;
    fs::path last_;
};
}

Json readOlderJson(const fs::path& file) {
    if (!regular(file)) return {};
    ifstream in(file, ios::binary);
    return in ? jsafe::parse(in, jsafe::kMaxStoredNesting) : Json();
}
bool detail::takeStep(TakeStep step, const fs::path& file) {
    return !takeForTest || takeForTest(step, file);
}
string olderSegmentName(uint64_t first) {
    char name[48];
    snprintf(name, sizeof(name), "rec-%016llu.jsonl", (unsigned long long)first);
    return name;
}
uint64_t olderSegmentNumber(const string& name) {
    if (name.size() < 26 || name.size() > 30 || name.rfind("rec-", 0) != 0 ||
        name.compare(name.size() - 6, 6, ".jsonl") != 0 ||
        name.find_first_not_of("0123456789", 4) != name.size() - 6) return 0;
    try {
        uint64_t n = stoull(name.substr(4, name.size() - 10));
        if (n > 0 && n <= (uint64_t(1) << 59) && name == olderSegmentName(n)) return n;
    } catch (...) {}
    return 0;
}
string takenSegmentData(const OlderSegment& segment, uint64_t first) {
    string data;
    for (auto row : segment.rows) {
        row["takenFrom"] = Json::array({segment.spool, jsafe::u64(row, "seq")});
        row["seq"] = first++;
        data += dumpSafe(row) + "\n";
    }
    return data;
}
int64_t takenSegmentBytes(const OlderSegment& segment, uint64_t first) {
    return segment.imageBytes + (int64_t)takenSegmentData(segment, first).size();
}
bool readOlderSegment(OlderSegment& s, const records::RangeSet& held, int keepDays, bool inspect) {
    s.rows.clear(); s.images.clear(); s.expired = s.unsentRows = 0; s.imageBytes = 0;
    if (!regular(s.file)) return false;
    ifstream in(s.file, ios::binary);
    if (!in) return false;
    error_code ec;
    s.modified = fs::last_write_time(s.file, ec);
    if (ec) return false;
    int64_t cutoff = keepDays > 0 ? unixMs() - int64_t(keepDays) * 86400000 : INT64_MIN;
    set<uint64_t> seen;
    for (string line; getline(in, line);) {
        if (in.eof()) break; // A torn tail is not a record.
        auto row = jsafe::parse(line, jsafe::kMaxStoredNesting);
        uint64_t seq = jsafe::u64(row, "seq");
        if (!seq || seq < s.first || seq > s.last || seq > (uint64_t(1) << 60) || !seen.insert(seq).second) continue;
        string kind = jsafe::str(row, "kind");
        bool image = kind == "thumb" || kind == "image";
        if (image) s.images.push_back(seq);
        if (held.contains(seq)) continue;
        ++s.unsentRows;
        if (inspect) return true;
        if (jsafe::i64(row, "at") < cutoff) { ++s.expired; continue; }
        if (image) {
            auto file = s.file.parent_path() / ("img-" + to_string(seq) + ".jpg");
            if (!regular(file)) continue;
            auto bytes = fs::file_size(file, ec);
            if (ec || bytes > INT64_MAX) continue;
            s.imageBytes += (int64_t)bytes;
        }
        s.rows.push_back(std::move(row));
    }
    return in.eof() && !in.bad();
}
bool removeOlderSegment(const OlderSegment& s) {
    error_code ec;
    for (uint64_t seq : s.images) {
        fs::remove(s.file.parent_path() / ("img-" + to_string(seq) + ".jpg"), ec);
        if (ec) return false;
    }
    fs::remove(s.file, ec);
    if (ec) return false;
    bool exists = fs::exists(s.file.parent_path(), ec);
    return !ec && (!exists || fileutil::syncPath(s.file.parent_path(), true));
}
OlderFolder::~OlderFolder() { releaseLogFolder(lock); }
vector<OlderSegment> OlderFolder::segments() {
    vector<OlderSegment> out;
    error_code ec;
    auto dir = path / "spool";
    if (!fs::exists(dir, ec) && !ec) return out;
    if (!fs::is_directory(fs::symlink_status(dir, ec)) || ec) { readable = false; return out; }
    map<uint64_t, int64_t> images;
    fs::directory_iterator it(dir, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        if (auto first = olderSegmentNumber(it->path().filename().string())) {
            OlderSegment s;
            s.file = it->path(); s.spool = spool; s.first = first;
            error_code sizeError;
            auto bytes = it->file_size(sizeError);
            // Allow 80 bytes for provenance per 200 source bytes, rounded up.
            s.estimate = sizeError || bytes > INT64_MAX / 2 ? INT64_MAX : (int64_t)(bytes + (bytes + 199) / 200 * 80);
            out.push_back(std::move(s));
        } else {
            auto name = it->path().filename().string();
            if (name.rfind("img-", 0) != 0 || name.size() < 9 || name.compare(name.size() - 4, 4, ".jpg") != 0) continue;
            try {
                uint64_t seq = stoull(name.substr(4, name.size() - 8));
                if (name != "img-" + to_string(seq) + ".jpg") continue;
                error_code sizeError;
                auto bytes = it->file_size(sizeError);
                if (!sizeError && bytes <= INT64_MAX) images[seq] = (int64_t)bytes;
            } catch (...) {}
        }
    }
    if (ec) readable = false;
    sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (size_t i = 0; i < out.size(); ++i) {
        auto& s = out[i];
        s.last = i + 1 < out.size() ? out[i + 1].first - 1 : (uint64_t(1) << 59);
        for (auto img = images.lower_bound(s.first); img != images.end() && img->first <= s.last; ++img)
            s.estimate += min(img->second, INT64_MAX - s.estimate);
    }
    return out;
}
bool OlderFolder::readableLogCursor() { return readableCursor(logs->loadCursor()); }
void OlderFolder::inspect(const Json& meta) {
    spool = jsafe::str(meta, "id");
    taking = jsafe::boolean(meta, "taken") && !jsafe::boolean(mark, "joined");
    uint64_t acked = jsafe::u64(meta, "acked");
    if (acked && acked <= (uint64_t(1) << 59)) held.add(1, acked);
    for (auto& segment : segments()) {
        if (!readOlderSegment(segment, held, 0, true)) { readable = false; unsentRecords = true; }
        else if (segment.unsentRows) unsentRecords = true;
        if (unsentRecords) break;
    }
    auto cursor = logs->loadCursor();
    for (const auto& [src, prefix] : vector<pair<string, string>>{{"app", "app-"}, {"sup", "anchorbolt-"}}) {
        const auto& c = jsafe::object(cursor, src.c_str());
        auto ack = jsafe::object(c, "acked");
        string file = jsafe::str(ack, "file");
        int64_t off = jsafe::i64(ack, "end");
        if (!c.contains("acked")) { file = jsafe::str(c, "file"); off = jsafe::i64(c, "offset"); }
        for (const auto& name : logs->logNames(prefix)) {
            error_code ec;
            auto modified = fs::last_write_time(path / name, ec);
            if (!ec) newestLog = max(newestLog, modified);
            auto span = logs->logSpan(name);
            if (span && (name > file || (name == file && span->end > off)) && span->end > 0) unsentLogs = true;
        }
    }
}
void OlderFolder::report(int keepDays) {
    if (takenCount && !exchange(tookSaid, true)) say("[records] took over " + to_string(takenCount) + " unsent records from " + path.string());
    if (expiredCount && !exchange(expiredSaid, true)) say("[records] " + to_string(expiredCount) + " records in " + path.string() +
        " are older than --spool-keep (" + to_string(keepDays) + " days): dropped");
}
void OlderFolder::cannotWrite(RecordStore& current) {
#ifdef _WIN32
    auto code = GetLastError();
    string reason = code ? error_code(code, system_category()).message() : "write failed";
#else
    string reason = errno ? strerror(errno) : "write failed";
#endif
    if (exchange(writeFailed, true)) return;
    string line = "logs and records in " + path.string() + " stay there, not sent: cannot write there (" + reason + ")";
    say(line);
    current.add("event", {{"event", "note"}, {"text", line}});
    unsentLogs = unsentRecords = taking = false;
    releaseLogFolder(lock);
}
bool OlderFolder::prepareRecords(RecordStore& current) {
    if (writeFailed) return false;
    if (writeReady || spool.empty() || (!unsentRecords && !taking) || jsafe::boolean(mark, "joined")) return true;
    auto metaFile = path / "spool" / "spool.json";
    auto meta = readOlderJson(metaFile);
    // Persist takeover before copying anything, even after an interrupted take.
    if (!meta.is_object()) return false;
    meta["taken"] = true;
    errno = 0;
    if (!fileutil::writeDurable(metaFile, dumpSafe(meta) + "\n")) { cannotWrite(current); return false; }
    return writeReady = true;
}
bool OlderFolder::takeOne(RecordStore& current, int keepDays) {
    if ((!unsentRecords && !taking) || jsafe::boolean(mark, "joined") || spool.empty()) return false;
    auto now = chrono::steady_clock::now();
    if (selected.empty() && now < nextTake) return false;
    if (!prepareRecords(current)) return false;
    if (!current.recoverTaken(path, spool, &takenCount)) { nextTake = now + chrono::minutes(1); return false; }
    if (selected.empty()) {
        nextTake = now + chrono::minutes(1);
        readable = true;
        auto all = segments();
        int64_t room = current.takeRoom();
        // Keep only file ranges until their turn. Stop at the first segment
        // that does not fit, so selection is always a suffix of the old spool.
        for (size_t i = all.size(); i > 0; --i) {
            auto& s = all[i - 1];
            if (s.estimate > room) {
                if (!exchange(fullSaid, true)) {
                    size_t full = 0;
                    for (size_t j = 0; j < i; ++j) {
                        auto remaining = all[j];
                        if (readOlderSegment(remaining, held, keepDays)) full += remaining.rows.size();
                    }
                    if (full) {
                        say("[records] " + to_string(full) + " records in " + path.string() +
                            " do not fit beside what waits here (--spool-max-mb); they stay there until there is room");
                    }
                }
                break;
            }
            room -= s.estimate;
            selected.push_front(std::move(s));
        }
        if (all.empty() && readable && detail::takeStep(detail::TakeStep::BeforeJoined, path) && setLogFolderJoined(path)) {
            mark["joined"] = true;
            report(keepDays);
            return false;
        }
    }
    if (selected.empty()) return false;
    auto s = std::move(selected.front());
    selected.pop_front();
    if (!readOlderSegment(s, held, keepDays)) {
        if (!exchange(readSaid, true)) say("[records] cannot read " + s.file.string() + "; leaving it in place");
        selected.clear();
        nextTake = now + chrono::minutes(1);
        return false;
    }
    if (takenSegmentBytes(s, current.lastSeq() + 1) > current.takeRoom()) {
        selected.clear();
        nextTake = now + chrono::minutes(1);
        return false;
    }
    size_t count = s.rows.size(), expired = s.expired;
    if (!(count ? current.takeSegment(s) : removeOlderSegment(s))) {
        selected.clear();
        nextTake = now + chrono::minutes(1);
        report(keepDays);
        return false;
    }
    takenCount += count;
    expiredCount += expired;
    if (selected.empty()) {
        report(keepDays);
        readable = true;
        if (segments().empty() && readable && detail::takeStep(detail::TakeStep::BeforeJoined, path) && setLogFolderJoined(path))
            mark["joined"] = true;
    }
    return true;
}
void OlderFolders::warn(const fs::path& path, const Json& mark) {
    if (!warned_.insert(path).second) return;
    auto id = jsafe::str(mark, "id");
    if (proto::validId(id)) say("logs and records made for another app or server (" + id + ") stay in " + path.string() + ", not sent");
    else say("logs and records made with another token, for which the server never confirmed an app id, stay in " + path.string() + ", not sent");
}
void OlderFolders::scan(const string& id, RecordStore& current, bool confirmed) {
    if (options.current.empty() || !current.supportsTakeover() || !proto::validId(id)) return;
    clear();
    set<string> found;
    bool passedOver = false;
    vector<pair<fs::path, fs::path>> parents{{options.current.parent_path(), options.logDir}};
    if (!options.logDir.empty() && options.stateFolder != options.current.parent_path()) parents.push_back({options.stateFolder, {}});
    const auto now = [&] { auto j = readLogFolderMark(options.current); if (j.is_object()) j["id"] = id; return j; }();
    for (const auto& [parent, logDir] : parents) {
        error_code ec;
        fs::directory_iterator it(parent, ec), end;
        if (ec) {
            if (ec != errc::no_such_file_or_directory) passedOver = true;
            continue;
        }
        for (; !ec && it != end; it.increment(ec)) {
            auto path = it->path();
            if (path == options.current || !logFolderNumber(path.filename().string(), false)) continue;
            if (unavailable_.count(path)) { passedOver = true; continue; }
            auto f = make_unique<OlderFolder>();
            f->path = path;
            auto mark = openOlderLogFolder(path, logDir, f->lock);
            if (!mark) { if (confirmed) unavailable_.insert(path); passedOver = true; continue; }
            f->mark = *mark;
            auto meta = readOlderJson(path / "spool" / "spool.json");
            f->spool = jsafe::str(meta, "id");
            if (!f->spool.empty()) found.insert(f->spool);
            else {
                // An existing spool with no readable id may be the pending source.
                error_code missing;
                if (fs::exists(path / "spool", missing) || missing) passedOver = true;
            }
            f->logs = make_unique<OlderLogView>(path, f->mark, f->spool, lastLogFolderPath(options.stateBase, now));
            f->inspect(meta);
            if (!f->readable) passedOver = true;
            f->taking |= current.takingFrom(f->spool);
            if (!f->unsentRecords && !f->unsentLogs && !f->taking) continue;
            if (!maySend(f->mark, now)) {
                if (confirmed) warn(path, f->mark);
                continue;
            }
            waitingLogs |= f->unsentLogs && (!f->mark.contains("id") || f->readableLogCursor());
            if (!confirmed) {
                candidate_ = true;
                releaseLogFolder(f->lock); // Release before inspecting the next folder.
            }
            folders.push_back(std::move(f));
        }
        if (ec) passedOver = true;
    }
    // Only a complete scan can establish that a pending source has gone.
    if (confirmed && !passedOver) current.recoverAbsentTaken(found);
    stable_sort(folders.begin(), folders.end(), [&](const auto& a, const auto& b) {
        auto x = a->newestLog, y = b->newestLog;
        if (x != y) return x < y;
        int an = logFolderNumber(a->path.filename().string(), false), bn = logFolderNumber(b->path.filename().string(), false);
        return an != bn ? an < bn : a->path.string() < b->path.string();
    });
    if (auto f = followed("records", current.id()); f && (f->unsentRecords || f->taking)) recordsSpool = f->spool;
    if (!confirmed) folders.clear(); // Only the spool id and presence of logs outlive the looking scan.
}
OlderFolder* OlderFolders::followed(const char* kind, const string& currentSpool) const {
    auto currentMark = readLogFolderMark(options.current);
    string last = jsafe::str(readOlderJson(lastLogFolderPath(options.stateBase, currentMark)), kind);
    if (!last.empty()) {
        if (last == currentSpool) return nullptr;
        for (auto& f : folders) if (f->spool == last) return f.get();
        return nullptr;
    }
    OlderFolder* found = nullptr;
    for (auto& f : folders) if (!f->spool.empty() &&
        jsafe::str(readOlderJson(lastLogFolderPath(options.stateBase, f->mark)), kind) == f->spool) found = f.get();
    return found;
}
void OlderFolders::releaseFinished() {
    for (auto& f : folders) if (f->writeFailed) unavailable_.insert(f->path);
    folders.erase(remove_if(folders.begin(), folders.end(), [](const auto& f) {
        return ((!f->unsentRecords && !f->taking) || jsafe::boolean(f->mark, "joined")) && !f->unsentLogs;
    }), folders.end());
}
bool OlderFolders::takeOne(RecordStore& current, int keepDays) {
    for (auto& f : folders) if (f->takeOne(current, keepDays)) return true;
    return false;
}
} // namespace startimpl
