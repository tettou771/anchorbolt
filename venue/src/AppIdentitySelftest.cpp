#include "AppIdentity.h"
#include "CommandChannel.h"
#include "FleetPush.h"

using namespace std;
using namespace tc;

namespace startimpl {
namespace {
struct TestEnvironment {
    string name = "ANCHORBOLT_TEST_WHOAMI_SEC";
    optional<string> previous;
    TestEnvironment() { if (auto p = getenv(name.c_str())) previous = p; }
    void set(const char* value) {
#ifdef _WIN32
        _putenv_s(name.c_str(), value ? value : "");
#else
        if (value) setenv(name.c_str(), value, 1);
        else unsetenv(name.c_str());
#endif
    }
    ~TestEnvironment() { set(previous ? previous->c_str() : nullptr); }
};
struct Scratch {
    fs::path path = fs::temp_directory_path() / ("anchorbolt-app-id-selftest-" + randomId());
    Scratch() { fs::create_directories(path); }
    ~Scratch() { error_code ec; fs::remove_all(path, ec); }
};
struct RestoreStore {
    VenueStore* previous;
    explicit RestoreStore(VenueStore* store) : previous(exchange(g_store, store)) {}
    ~RestoreStore() { g_store = previous; }
};
bool until(const function<bool()>& ready, int ms = 4000) {
    auto end = chrono::steady_clock::now() + chrono::milliseconds(ms);
    while (!ready() && chrono::steady_clock::now() < end)
        this_thread::sleep_for(chrono::milliseconds(10));
    return ready();
}
string read(const fs::path& file) {
    ifstream in(file, ios::binary);
    return string(istreambuf_iterator<char>(in), {});
}

// Only a loopback listener, with real framed record and log acknowledgements.
struct Fleet {
    httplib::Server server;
    thread worker;
    atomic<int> whoami{0}, other{0};
    atomic<int> status{503};
    atomic<int> identity{1};
    atomic<bool> refuseOld{false};
    atomic<int> refusalStatus{401};
    mutex mu;
    map<string, uint64_t> seq;
    map<string, string> logs;
    map<string, int> controls, records, logRequests;
    vector<chrono::steady_clock::time_point> asked;
    string url;

    Fleet() {
        server.Post("/api/v/whoami", [&](const httplib::Request&, httplib::Response& res) {
            {
                lock_guard<mutex> lock(mu);
                asked.push_back(chrono::steady_clock::now());
            }
            res.status = status;
            ++whoami;
            Json body = venueRequest({{"app", identity == 1 ? "first-app" : "second-app"}});
            res.set_content(body.dump(), "application/json");
        });
        server.Post(R"(/api/v/([^/]+)/(records|log|control))",
            [&](const httplib::Request& req, httplib::Response& res) {
                ++other;
                string id = req.matches[1], kind = req.matches[2];
                lock_guard<mutex> lock(mu);
                if (kind == "records") ++records[id];
                if (kind == "log") ++logRequests[id];
                if (kind == "control") ++controls[id];
                if (refuseOld && id == "first-app") { res.status = refusalStatus; return; }
                Json reply = venueRequest({{"ok", true}});
                if (kind == "records") {
                    vector<frames::Item> items;
                    string error;
                    if (!frames::parse(req.body, items, error, 10000)) { res.status = 400; return; }
                    for (size_t i = 1; i < items.size(); ++i)
                        seq[id] = max(seq[id], jsafe::u64(items[i].header, "seq"));
                    reply["spool"] = jsafe::str(items[0].header, "spool");
                    reply["seq"] = seq[id];
                } else if (kind == "log") {
                    auto body = jsafe::parse(req.body);
                    string src = jsafe::str(body, "src");
                    for (const auto& line : jsafe::array(body, "lines"))
                        if (line.is_string()) logs[id + "/" + src] += line.get<string>() + "\n";
                    reply["pos"] = {{"file", body["file"]}, {"end", body["end"]}};
                } else reply["pollMs"] = 500;
                res.set_content(reply.dump(), "application/json");
            });
        int port = server.bind_to_any_port("127.0.0.1");
        if (port < 0) throw runtime_error("cannot bind loopback selftest server");
        url = "http://127.0.0.1:" + to_string(port);
        worker = thread([&] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~Fleet() { server.stop(); if (worker.joinable()) worker.join(); }
    bool received(const string& id, uint64_t last, const string& appLine, const string& supLine) {
        lock_guard<mutex> lock(mu);
        return seq[id] >= last && logs[id + "/app"].find(appLine) != string::npos &&
            logs[id + "/sup"].find(supLine) != string::npos;
    }
};
}

int cmdAppIdSelftest(const vector<string>& args) {
    if (!args.empty()) { cerr << "usage: app-id-selftest\n"; return 1; }
    int checks = 0, failed = 0;
    auto check = [&](const string& name, bool value) {
        ++checks;
        if (!value) { ++failed; cerr << "FAIL app-id: " << name << endl; }
    };
    try {
        TestEnvironment env;
        env.set(nullptr);
        using K = WhoamiKind;
        struct Case { int status; string body; K kind; string text; };
        for (const auto& c : vector<Case>{
            {200, R"({"app":"a-b_2.3"})", K::Id, ""},
            {200, R"({"app":"x","proto":"bad"})", K::Id, ""},
            {0, "", K::NoAnswer, "server unreachable"},
            {500, "busy", K::Busy, "whoami failed (HTTP 500)"},
            {599, "busy", K::Busy, "busy"}, {429, "slow", K::Busy, "slow"},
            {408, "timeout", K::Busy, "timeout"},
            {404, "", K::Mismatch, proto::kNoVenueApi},
            {400, R"({"error":"version_mismatch"})", K::Mismatch, ""},
            {401, "no", K::Refused, "the server does not know this token: it was revoked, or --server is another server"},
            {403, "no", K::Refused, "the server does not know this token"},
            {200, "{}", K::NotFleet, "whoami reply without an app id"},
            {200, R"({"error":"version_mismatch"})", K::NotFleet, "is --server a fleet server?"},
            {200, R"({"app":".."})", K::NotFleet, "invalid app id"},
            {200, R"({"app":"a/b"})", K::NotFleet, "invalid app id"},
            {200, Json{{"app", string(65, 'a')}}.dump(), K::NotFleet, "invalid app id"},
            {200, "<html>", K::NotFleet, "is --server a fleet server?"},
            {302, "redirect", K::NotFleet, "is --server a fleet server?"},
            {400, "bad", K::NotFleet, "is --server a fleet server?"},
            {204, "", K::NotFleet, "is --server a fleet server?"}}) {
            auto a = whoamiAnswer(c.status, c.body);
            check("answer " + to_string(c.status) + " " + c.body,
                  a.kind == c.kind && a.text.find(c.text) != string::npos &&
                  (c.kind == K::Id ? proto::validId(a.id) : a.id.empty()));
        }
        for (auto kind : {K::Id, K::NoAnswer, K::Busy, K::Mismatch, K::Refused, K::NotFleet}) {
            vector<int> schedule = kind == K::NoAnswer || kind == K::Busy ?
                vector<int>{5, 10, 20, 40, 60, 60} : vector<int>(6, 60);
            for (int n = 0; n < 6; ++n) check("wait table", whoamiWait(kind, n).count() == schedule[n]);
            env.set("1");
            for (int n = 0; n < 6; ++n) check("test cap", whoamiWait(kind, n).count() == 1);
            env.set(nullptr);
        }
        for (const char* invalid : {"", "0", "61", "x", "2x"}) {
            env.set(invalid);
            check("invalid test cap ignored", whoamiWait(K::Busy, 0).count() == 5);
        }
        env.set("7");
        check("cap does not lengthen", whoamiWait(K::Busy, 0).count() == 5 && whoamiWait(K::Busy, 1).count() == 7);
        env.set("60");
        check("maximum cap", whoamiWait(K::Refused, 100).count() == 60);
        env.set(nullptr);
        for (auto first : {K::NoAnswer, K::Busy}) {
            WhoamiWaiting waiting;
            check("not yet waited", !waiting.everWaited());
            auto other = first == K::NoAnswer ? K::Busy : K::NoAnswer;
            const auto start = chrono::steady_clock::time_point{};
            auto now = start;
            vector<int> schedule{5, 10, 20, 40, 60, 60};
            for (int n = 0; n < 6; ++n) {
                auto step = waiting.next(n % 2 ? other : first, now);
                check("alternating temporary backoff", step.wait == chrono::seconds(schedule[n]));
                check("alternating temporary says once", step.say == (n == 0));
                now += step.wait;
            }
            check("has waited", waiting.everWaited());
            check("held change just before ten minutes",
                  !waiting.next(other, start + chrono::milliseconds(599999)).say);
            check("held change at ten minutes",
                  waiting.next(other, start + chrono::minutes(10)).say);
            check("unchanged kind after ten minutes",
                  !waiting.next(other, start + chrono::minutes(20)).say);
            check("next change measures from last line",
                  waiting.next(first, start + chrono::minutes(20)).say);
            now = start + chrono::minutes(20) + chrono::seconds(1);
            auto refused = waiting.next(K::Refused, now);
            check("refused after temporary says immediately and waits a minute",
                  refused.say && refused.wait == chrono::seconds(60));
            auto temporary = waiting.next(first, now + chrono::seconds(60));
            check("temporary after refused says immediately and restarts backoff",
                  temporary.say && temporary.wait == chrono::seconds(5));
        }
        env.set("1");

        StartOptions opt, copy = opt;
        check("initial identity", opt.identity->id().empty() && opt.identity->generation() == 0 && !opt.identity->inDoubt());
        opt.identity->set("old");
        check("copies share identity", copy.identity->id() == "old" && copy.identity->generation() == 1);
        opt.identity->refused("other");
        check("unrelated refusal ignored", !opt.identity->inDoubt());
        opt.identity->refused("old");
        check("refusal keeps id and generation", opt.identity->inDoubt() && opt.identity->id() == "old" && opt.identity->generation() == 1);
        opt.identity->trust();
        opt.identity->set("old");
        check("trust and same id keep generation", !opt.identity->inDoubt() && opt.identity->generation() == 1);
        opt.identity->set("new");
        opt.identity->refused("old");
        check("stale refusal ignored after change", !opt.identity->inDoubt() && opt.identity->generation() == 2);
        opt.identity->set("");
        opt.identity->refused("");
        check("unknown never in doubt", !opt.identity->inDoubt() && opt.identity->generation() == 3);
        SavedIdentity saved{"saved", "token", "server", true};
        check("matching saved identity", savedIdentityGivesId(saved, "token", "server"));
        check("token alone differs", !savedIdentityGivesId(saved, "replacement", "server"));
        check("server alone differs", !savedIdentityGivesId(saved, "token", "other"));
        saved.appId = "../invalid";
        check("id alone invalid", !savedIdentityGivesId(saved, "token", "server"));
        saved.appId = "saved"; saved.serverUrl.clear();
        check("legacy server absent", savedIdentityGivesId(saved, "token", "server"));

        Scratch scratch;
        Fleet fleet;
        auto file = scratch.path / "anchorbolt.token.json";
        savePairTokenFile(file, "saved", "old-token", fleet.url, scratch.path / "binary");
        string original = read(file);
        auto originalTime = fs::last_write_time(file);
        auto store = unique_ptr<VenueStore>(newDiskStore(scratch.path / "logs", 3, 1048576, "identity-test"));
        RestoreStore restore(store.get());
        StartOptions options;
        options.serverUrl = fleet.url;
        options.token = "new-token";
        options.appId = "display-only";
        options.noScreenshots = true;
        auto callback = identityCallback(file, scratch.path / "binary", options.token, options.serverUrl, {});
        const auto ancient = scratch.path / "logs" / "app-2000-01-01.log";
        fileutil::writeAtomic(ancient, "ancient-app-line\n");
        auto waitingLines = [&] {
            int64_t at = 0;
            auto lines = store->readLog(store->activeLog("anchorbolt-"), at, 65536);
            const string phrase = "no app id from the fleet server yet:";
            size_t pos = 0, count = 0;
            while ((pos = lines.find(phrase, pos)) != string::npos) { ++count; pos += phrase.size(); }
            return count;
        };
        {
            PushSender sender(options, *store, callback);
            CommandChannel channel(options, "identity-test");
            sender.alert("note", "kept-record");
            ofstream(store->appLogTarget(), ios::app) << "kept-app-line\n";
            store->eventLine("kept-sup-line", false);
            sender.shipLogs();
            sender.prune(1);
            check("whoami asked immediately", until([&] { return fleet.whoami > 0; }));
            auto deadline = chrono::steady_clock::now() + chrono::milliseconds(650);
            while (chrono::steady_clock::now() < deadline) {
                sender.heartbeat({{"test", true}});
                sender.shipLogs();
                this_thread::sleep_for(chrono::milliseconds(20));
            }
            check("new records cannot shorten whoami wait", fleet.whoami == 1);
            check("no records logs or control requests without id", fleet.other == 0);
            check("file bytes and timestamp untouched while unknown", read(file) == original && fs::last_write_time(file) == originalTime);
            check("records retained", !store->records().backlog({}, 100).empty());
            check("pruning protects old unsent logs", fs::exists(ancient));
            fleet.status = 502;
            check("busy answer retries", until([&] { return fleet.whoami >= 2; }));
            check("same kind does not repeat waiting line", waitingLines() == 1);
            fleet.status = 403;
            check("changed kind repeats waiting line", until([&] { return waitingLines() == 2; }));
            check("still no uploads or polls while refused", fleet.other == 0);
            int64_t at = 0;
            check("logs retained", store->readLog(store->activeLog("app-"), at, 65536).find("kept-app-line") != string::npos);
            auto started = chrono::steady_clock::now();
            sender.deliverNow(3);
            check("reboot delivery does not wait for identity", chrono::steady_clock::now() - started < chrono::milliseconds(500));
            started = chrono::steady_clock::now();
            channel.stop();
            check("unknown channel stops", channel.shutdown());
            check("unknown sender stops", sender.shutdown());
            check("unknown shutdown is prompt", chrono::steady_clock::now() - started < chrono::seconds(1));
        }
        check("unknown stop preserves identity file", read(file) == original);
        {
            int callsBefore = fleet.whoami;
            PushSender sender(options, *store, callback);
            CommandChannel channel(options, "identity-test-continued");
            check("restarted sender asks immediately", until([&] { return fleet.whoami > callsBefore; }));
            fleet.status = 200;
            uint64_t last = store->records().lastSeq();
            check("identity releases retained records and both logs", until([&] {
                return fleet.received("first-app", last, "kept-app-line", "kept-sup-line");
            }));
            {
                lock_guard<mutex> lock(fleet.mu);
                check("old protected log also delivered", fleet.logs["first-app/app"].find("ancient-app-line") != string::npos);
            }
            auto persisted = loadPairTokenFile(file);
            check("whole identity written together", persisted.appId == "first-app" && persisted.token == "new-token" && persisted.serverUrl == fleet.url);
            check("control notices new identity", until([&] { lock_guard<mutex> lock(fleet.mu); return fleet.controls["first-app"] > 0; }, 1500));
            // Refuse all old paths. Pending records and log batches must resume under the new id.
            fleet.identity = 2;
            fleet.refuseOld = true;
            sender.alert("note", "changed-record");
            ofstream(store->appLogTarget(), ios::app) << "changed-app-line\n";
            store->eventLine("changed-sup-line", false);
            sender.shipLogs();
            last = store->records().lastSeq();
            check("doubt resolves another id and retries immediately", until([&] {
                return fleet.received("second-app", last, "changed-app-line", "changed-sup-line");
            }));
            check("generation changed and trusted", options.identity->generation() == 2 && !options.identity->inDoubt());
            check("replacement identity persisted", loadPairTokenFile(file).appId == "second-app");
            check("refused control notices generation", until([&] { lock_guard<mutex> lock(fleet.mu); return fleet.controls["second-app"] > 0; }, 1500));
            int calls = fleet.whoami;
            fleet.status = 403;
            options.identity->refused("second-app");
            check("persistent doubt is rechecked", until([&] { return fleet.whoami >= calls + 2; }));
            check("failed recheck leaves id in doubt", options.identity->id() == "second-app" && options.identity->inDoubt());
            {
                lock_guard<mutex> lock(fleet.mu);
                auto n = fleet.asked.size();
                check("doubt checks respect capped minute", n >= 2 && fleet.asked[n - 1] - fleet.asked[n - 2] >= chrono::milliseconds(950));
            }
            calls = fleet.whoami;
            fleet.status = 200;
            check("same id is trusted again", until([&] { return fleet.whoami > calls && !options.identity->inDoubt(); }));
            check("same id leaves generation alone", options.identity->generation() == 2);
            // Observe a sender cycle with the trusted id before another refusal.
            sender.heartbeat({{"test", true}});
            last = store->records().lastSeq();
            check("trusted id sends before next refusal", until([&] {
                lock_guard<mutex> lock(fleet.mu);
                return fleet.seq["second-app"] >= last;
            }));
            calls = fleet.whoami;
            options.identity->refused("second-app");
            auto deadline = chrono::steady_clock::now() + chrono::milliseconds(650);
            while (chrono::steady_clock::now() < deadline) {
                sender.heartbeat({{"test", true}});
                sender.shipLogs();
                this_thread::sleep_for(chrono::milliseconds(20));
            }
            check("refusal after same id cannot shorten whoami wait", fleet.whoami == calls);
            check("refusal after same id is checked after wait", until([&] {
                return fleet.whoami > calls && !options.identity->inDoubt();
            }));
            {
                lock_guard<mutex> lock(fleet.mu);
                auto n = fleet.asked.size();
                check("same id checks respect capped minute", n >= 2 &&
                    fleet.asked[n - 1] - fleet.asked[n - 2] >= chrono::seconds(1));
            }
            channel.stop();
            check("known channel stops", channel.shutdown());
            check("known sender stops", sender.shutdown());
        }
        string events;
        for (auto& name : store->logNames("anchorbolt-")) {
            int64_t at = 0;
            events += store->readLog(name, at, 65536);
        }
        check("waiting recorded", events.find("no app id from the fleet server yet:") != string::npos);
        check("arrival recorded", events.find("sending what was kept") != string::npos);
        check("replacement recorded", events.find("the fleet server knows this token as 'second-app', not 'first-app'") != string::npos);
        {
            lock_guard<mutex> lock(fleet.mu);
            check("display name never used as request id", fleet.records["display-only"] == 0 &&
                fleet.logRequests["display-only"] == 0 && fleet.controls["display-only"] == 0);
        }
        store->records().closeClean();
        // Isolate each refusal source: neither test has a record that could trigger recovery.
        for (const string source : {"log", "control"}) {
            auto isolated = unique_ptr<VenueStore>(newMemoryStore(1048576, 3, true, "isolated-" + source));
            RestoreStore restoreIsolated(isolated.get());
            StartOptions isolatedOptions;
            isolatedOptions.serverUrl = fleet.url;
            isolatedOptions.token = "new-token";
            isolatedOptions.noScreenshots = true;
            isolatedOptions.identity->set("first-app");
            fleet.refusalStatus = source == "log" ? 403 : 401;
            int before, newControls;
            {
                lock_guard<mutex> lock(fleet.mu);
                before = source == "log" ? fleet.logRequests["first-app"] : fleet.controls["first-app"];
                newControls = fleet.controls["second-app"];
            }
            PushSender sender(isolatedOptions, *isolated);
            optional<CommandChannel> channel;
            if (source == "log") {
                isolated->eventLine("isolated-log-refusal", false);
                sender.shipLogs();
            } else channel.emplace(isolatedOptions, "isolated-control");
            check(source + " refusal alone discovers new id", until([&] {
                return isolatedOptions.identity->id() == "second-app";
            }));
            check(source + " retried under new id", until([&] {
                lock_guard<mutex> lock(fleet.mu);
                return source == "log" ?
                    fleet.logRequests["first-app"] > before &&
                    fleet.logs["second-app/sup"].find("isolated-log-refusal") != string::npos :
                    fleet.controls["first-app"] > before && fleet.controls["second-app"] > newControls;
            }));
            if (channel) { channel->stop(); check("isolated channel stops", channel->shutdown()); }
            check("isolated sender stops", sender.shutdown());
        }
        {
            mutex mu;
            vector<string> bodies;
            SinkConfig sink;
            sink.name = "identity-test";
            sink.bodyTemplate = "{{app}}";
            sink.contentType = "text/plain";
            auto notifier = make_shared<Notifier>(vector<SinkConfig>{sink}, "binary-name",
                [&](const SinkConfig&, const string& body, long) {
                    lock_guard<mutex> lock(mu);
                    bodies.push_back(body);
                    return 200;
                });
            notifier->notify("note", "before");
            check("webhook uses initial display name", until([&] {
                lock_guard<mutex> lock(mu);
                return !bodies.empty() && bodies[0] == "binary-name";
            }));
            // Temporaries are gone before the callback runs, as with a detached sender.
            auto savedCallback = identityCallback(scratch.path / "later.json", scratch.path / "binary",
                string("later-token"), string("later-server"), notifier);
            savedCallback("");
            check("unknown callback leaves missing file absent", !fs::exists(scratch.path / "later.json"));
            savedCallback("later-app");
            notifier->notify("note", "after");
            check("webhook uses discovered id", until([&] {
                lock_guard<mutex> lock(mu);
                return bodies.size() >= 2 && bodies[1] == "later-app";
            }));
            auto later = loadPairTokenFile(scratch.path / "later.json");
            check("callback owns persistence values", later.appId == "later-app" && later.token == "later-token" && later.serverUrl == "later-server");
            notifier->flushAndStop();
        }
    } catch (const exception& e) { check(string("exception: ") + e.what(), false); }
    cout << "app-id-selftest: " << checks << " checks, " << failed << " failed\n";
    return failed ? 1 : 0;
}
}
