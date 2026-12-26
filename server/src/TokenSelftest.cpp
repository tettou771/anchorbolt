#include "Token.h"
#include "OAuth.h"
#include "LogThrottle.h"
#include "Sha.h"
#include "ServeInternal.h"
#include "common/JsonSafe.h"
#include "common/FileUtil.h"
#include "common/Secret.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace std;
using namespace tc;
namespace fs = filesystem;

namespace {
constexpr auto kStressTime = chrono::seconds(3);

struct TempDir {
    fs::path path;
    explicit TempDir(bool layout = false) {
        auto stamp = chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            auto dir = fs::temp_directory_path() / ("token-selftest-" + to_string(stamp) + '-' + to_string(attempt));
            if (fs::create_directory(dir)) { path = std::move(dir); break; }
        }
        if (path.empty()) throw runtime_error("temp directory");
        if (layout) { fs::create_directory(path / "config"); fs::create_directory(path / "state"); }
    }
    ~TempDir() { error_code ec; fs::remove_all(path, ec); }
    string data() const { return path.string(); }
    fs::path file(const string& name) const {
        if (!fs::exists(path / "config")) return path / (name + ".json");
        return path / (name == "sessions" || name == "codes" || name == "oauth" ? "state" : "config") / (name + ".json");
    }
    Json read(const string& name) const {
        if (!fs::exists(file(name))) return Json::object();
        ifstream in(file(name));
        return jsafe::parse(in);
    }
    string raw(const string& name) const {
        ifstream in(file(name));
        return string(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
    }
    void write(const string& name, const string& text) const { ofstream(file(name)) << text; }
};

// Fail one atomic write without relying on directory permissions (also under root).
struct FailWrite {
    int calls = 0;
    explicit FailWrite(int nth) {
        fileutil::detail::tempNameForTest = [this, nth]() -> uint32_t {
            if (++calls == nth) throw runtime_error("test write failure");
            return (uint32_t)calls;
        };
    }
    ~FailWrite() { fileutil::detail::tempNameForTest = {}; }
};

struct RosterClock {
    chrono::steady_clock::time_point now{};
    RosterClock() { token::setRosterClockForTest([this] { return now; }); }
    ~RosterClock() { token::setRosterClockForTest({}); }
    void advance(int seconds) { now += chrono::seconds(seconds); }
};

struct CaptureError {
    ostringstream text;
    streambuf* old = cerr.rdbuf(text.rdbuf());
    ~CaptureError() { cerr.rdbuf(old); }
};

#ifndef _WIN32
struct ReadOnlyDir {
    fs::path path;
    mode_t mode;
    explicit ReadOnlyDir(const fs::path& p) : path(p) {
        struct stat st;
        if (::stat(path.c_str(), &st) != 0) throw runtime_error("directory mode");
        mode = st.st_mode & 07777;
        if (::chmod(path.c_str(), 0555) != 0) throw runtime_error("read-only directory");
    }
    ~ReadOnlyDir() { ::chmod(path.c_str(), mode); }
};
#endif

// A one-shot C++17 start barrier.
class Start {
public:
    explicit Start(int n) : left(n) {}
    void wait() {
        unique_lock<mutex> lock(gate);
        if (--left == 0) ready.notify_all();
        else ready.wait(lock, [&] { return left == 0; });
    }
private:
    mutex gate;
    condition_variable ready;
    int left;
};

bool readCredentials(const TempDir& dir, const string& file, Json& out, string* why) {
    for (int attempt = 0; attempt < 50; ++attempt) {
        error_code ec;
        if (!fs::exists(dir.file(file), ec) && !ec) { out = Json::object(); return true; }
        // Read whole and closed before parsing, so the reader never holds the
        // file while a writer replaces it.
        string data;
        if (fileutil::readSecretFile(dir.file(file), 64 * 1024 * 1024, data) == fileutil::ReadResult::Ok) {
            out = Json::parse(data, nullptr, false);
            if (out.is_object()) return true;
            if (why) *why = file + ".json is not an object";
            return false;
        }
        if (attempt < 49) this_thread::sleep_for(chrono::milliseconds(10));
    }
    if (why) *why = file + ".json could not be opened after 50 tries";
    return false;
}

bool noCredentials(const TempDir& dir, const string& name, string* why = nullptr) {
    if (why) why->clear();
    Json sessions, codes;
    if (!readCredentials(dir, "sessions", sessions, why)) return false;
    for (auto& e : sessions) if (jsafe::str(e, "name") == name) {
        if (why) *why = "session of " + name + " remains";
        return false;
    }
    if (!readCredentials(dir, "codes", codes, why)) return false;
    for (auto& e : codes)
        if (jsafe::str(e, "kind") == "login" && jsafe::str(e, "subject") == name) {
            if (why) *why = "login code of " + name + " remains";
            return false;
        }
    return true;
}

struct RequireAuth {
    RequireAuth() { token::setRequireAuth(true); }
    ~RequireAuth() { token::setRequireAuth(false); }
};
} // namespace

namespace token {
int cmdSelftest(const vector<string>& args) {
    (void)args;
    int checks = 0, fails = 0, skips = 0;
    auto check = [&](const string& what, bool ok) {
        ++checks;
        if (!ok) ++fails;
        (ok ? cout : cerr) << (ok ? "PASS " : "FAIL ") << what << endl;
    };
    const OidcSession origin{"https://issuer.example", "alice-sub", 123};
    try {
        {
            struct Row { const char* value; int want; };
            const Row rows[] = {
                {nullptr, 120}, {"", 120}, {"8", 8}, {"119", 119}, {"120", 120},
                {"121", 120}, {"999999", 120}, {"99999999999999999999", 120},
                {"0", 120}, {"-5", 120}, {"8s", 120}, {" 8", 120}, {"abc", 120},
            };
            for (const auto& row : rows)
                check("roster limit " + (row.value ? "'" + string(row.value) + "'" : "null"),
                      parseRosterLimitSec(row.value) == row.want);
        }
        {
            auto now = chrono::steady_clock::time_point{};
            LogThrottle throttle([&] { return now; });
            check("registry log first failure logs", throttle.record("operators.json") == 1);
            now += chrono::seconds(59);
            check("registry log within minute counts", throttle.record("operators.json") == 0 &&
                  throttle.record("operators.json") == 0);
            check("registry log other file independent", throttle.record("oauth.json") == 1);
            now += chrono::seconds(1);
            check("registry log at minute includes pending count", throttle.record("operators.json") == 3);
            check("registry log resets pending count", throttle.record("operators.json") == 0);
            check("registry log count text", LogThrottle::countNote(1).empty() &&
                  LogThrottle::countNote(3) == " (3 times since the last such line)");
            LogThrottle bounded([&] { return now; });
            bool first = true;
            for (int i = 0; i < 64; ++i) {
                first = bounded.record(to_string(i)) == 1 && first;
                now += chrono::milliseconds(1);
            }
            check("registry log keeps 64 keys", first && bounded.record("0") == 0);
            check("registry log drops oldest at bound", bounded.record("64") == 1 &&
                  bounded.record("63") == 0 && bounded.record("0") == 1);
        }
        {
            TempDir dir(true);
            bool unknown = false, unreadable = false;
            dir.write("operators", "[]");
            check("non-object named operator reports unknown and unreadable",
                  !operatorNamed(dir.data(), "alice", &unknown, &unreadable) && unknown && unreadable);
            fs::remove(dir.file("operators"));
            unknown = false;
            check("missing named operator reports only unknown",
                  !operatorNamed(dir.data(), "alice", &unknown, &unreadable) && unknown && !unreadable);
        }
        {
            TempDir dir(true);
            bool unreadable = false;
            dir.write("apps", "[]");
            check("unreadable roster without cache refuses verify", !verify(dir.data(), "app", "tc-test", &unreadable) && unreadable);
            check("unreadable roster without cache refuses lookup", !resolveAgent(dir.data(), "tc-test", &unreadable) && unreadable);
            check("unreadable roster without cache reports unknown group", groupOf(dir.data(), "app", &unreadable).empty() && unreadable);
            check("unreadable agent list without cache reports failure", listAgents(dir.data(), &unreadable).empty() && unreadable);
            unreadable = false;
            check("unreadable roster without cache reports unreadable list", listAgents(dir.data(), &unreadable).empty() && unreadable);
            fs::remove(dir.file("apps"));
            check("missing agent list has no read error", listAgents(dir.data(), &unreadable).empty() && !unreadable);
            check("missing roster has no group or read error", groupOf(dir.data(), "app", &unreadable).empty() && !unreadable);
            unreadable = true;
            check("missing roster has no agents or read error", listAgents(dir.data(), &unreadable).empty() && !unreadable);
        }
        {
            TempDir dir(true);
            string d = dir.data(), first = mintAgent(d, "first"), other = mintAgent(d, "other");
            string saved = dir.raw("apps");
            dir.write("apps", "garbage");   // no intervening read after mint
            check("mint keeps the saved roster on read failure", !first.empty() && !other.empty() &&
                  verify(d, "first", first) && verify(d, "other", other));
            bool unreadable = false;
            check("unreadable agent list returns cache and reports failure",
                  listAgents(d, &unreadable).size() == 2 && unreadable);
            dir.write("apps", saved);
            check("revoke saves the roster", revokeAgent(d, "first"));
            saved = dir.raw("apps");
            dir.write("apps", "garbage");   // no intervening read after revoke
            check("revoke never falls back to the old token", !verify(d, "first", first) &&
                  !resolveAgent(d, first) && verify(d, "other", other));
            Json agents = listAgents(d, &unreadable);
            check("cached agent list reflects revoke and reports failure",
                  unreadable && agents.size() == 1 && agents[0].value("id", "") == "other");
            dir.write("apps", saved);
            {
                FailWrite fail(1);
                check("failed revoke reports failure", !revokeAgent(d, "other"));
            }
            dir.write("apps", "garbage");
            check("failed save leaves no roster to fall back to", !verify(d, "other", other, &unreadable) && unreadable &&
                  !verify(d, "first", first));
            dir.write("apps", saved);
            check("repaired agent list clears read error", listAgents(d, &unreadable).size() == 1 && !unreadable);
        }
        {
            RosterClock clock;
            TempDir dir(true);
            string d = dir.data(), first = mintAgent(d, "first"), other = mintAgent(d, "other");
            Json apps = dir.read("apps");
            apps["first"]["group"] = "east";
            apps["first"]["description"] = "first app";
            apps["first"]["hidden"] = true;
            apps["first"]["scheduledHours"] = {{"zone", "Asia/Tokyo"}};
            string saved = apps.dump();
            dir.write("apps", saved);
            bool unreadable = false;
            check("roster clock starts with a readable cache", verify(d, "first", first, &unreadable) && !unreadable);
            clock.advance(500);   // time with a readable roster does not count
            dir.write("apps", "garbage");
            check("first read failure starts the roster clock", verify(d, "first", first, &unreadable) && !unreadable);
            clock.advance(119);
            check("cached token verifies just under the limit", verify(d, "first", first, &unreadable) && !unreadable);
            const optional<Operator> east = Operator{"east", "viewer", {"east"}, "", ""},
                                     byApp = Operator{"byApp", "viewer", {"app:first"}, "", ""};
            check("cached group admits its operator just under the limit",
                  serveimpl::opSeesApp(east, d, "first") && groupsUsable(d));
            clock.advance(1);
            check("at the limit cached token refuses with unreadable", !verify(d, "first", first, &unreadable) && unreadable &&
                  !verify(d, "first", first));
            check("expired reverse lookup refuses with unreadable", !resolveAgent(d, first, &unreadable) && unreadable &&
                  !resolveAgent(d, first));
            check("expired agent list refuses with unreadable", listAgents(d, &unreadable).empty() && unreadable && listAgents(d).empty());
            check("expired scoped group refuses with unreadable", groupOf(d, "first", &unreadable).empty() && unreadable);
            check("expired group admits nobody, with or without the flag", !serveimpl::opSeesApp(east, d, "first") &&
                  !serveimpl::opSeesApp(east, d, "first", &unreadable) && unreadable && !groupsUsable(d) &&
                  serveimpl::opSeesApp(byApp, d, "first", &unreadable) && !unreadable);
            clock.advance(1);
            check("past the limit access still refuses", !verify(d, "first", first, &unreadable) && unreadable);
            check("expired roster still describes apps", groupOf(d, "first") == "east" &&
                  jsafe::str(descriptions(d), "first") == "first app" &&
                  scheduledHours(d) == Json{{"first", apps["first"]["scheduledHours"]}} &&
                  jsafe::str(loadGroups(d), "first") == "east" && hiddenApps(d) == Json::array({"first"}));
            apps["first"].erase("token");
            dir.write("apps", apps.dump());
            check("repaired roster refuses the revoked token without read error", !verify(d, "first", first, &unreadable) && !unreadable &&
                  !resolveAgent(d, first, &unreadable) && !unreadable);
            check("repaired roster accepts another token", verify(d, "other", other, &unreadable) && !unreadable);
            dir.write("apps", "garbage");
            check("failure after expiry and repair starts a new run", verify(d, "other", other));
            clock.advance(119);
            check("new failure run has its own full grace", verify(d, "other", other));
            dir.write("apps", saved);
            check("brief repair is read", verify(d, "first", first));
            dir.write("apps", "garbage");
            check("failure after brief repair starts again", verify(d, "first", first));
            clock.advance(119);
            check("brief repair resets the failure clock", verify(d, "first", first));
            clock.advance(1);
            check("new run also expires at the limit", !verify(d, "first", first, &unreadable) && unreadable);
            dir.write("apps", saved);
            check("save repairs an expired roster", setGroup(d, "first", "west"));
            saved = dir.raw("apps");
            clock.advance(500);   // the next failure, not the save, starts the clock
            dir.write("apps", "garbage");
            check("first failure after save starts a fresh clock", verify(d, "first", first) && groupOf(d, "first") == "west");
            clock.advance(119);
            check("saved roster keeps its full grace", verify(d, "first", first));
            dir.write("apps", saved);
            check("save resets a short failure run too", setGroup(d, "first", "north"));
            dir.write("apps", "garbage");
            check("failure immediately after save starts again", verify(d, "first", first));
            clock.advance(119);
            check("second saved roster has its full grace", verify(d, "first", first));
            clock.advance(1);
            check("saved roster eventually expires", !verify(d, "first", first, &unreadable) && unreadable);
        }
        {
            auto bytes = [](const fs::path& path) {
                ifstream in(path, ios::binary);
                return string(istreambuf_iterator<char>(in), {});
            };
            auto tree = [&](const TempDir& dir) {
                map<string, string> out;
                for (auto& e : fs::recursive_directory_iterator(dir.path)) {
                    string name = e.path().lexically_relative(dir.path).generic_string();
                    if (e.is_symlink()) out[name + "@"] = fs::read_symlink(e.path()).generic_string();
                    else if (e.is_directory()) out[name + "/"] = "";
                    else out[name] = bytes(e.path());
                }
                return out;
            };
            const vector<string> names = {"tokens.json", "groups.json", "apps.json", "operators.json",
                                          "shares.json", "sinks.json", "sessions.json", "codes.json", "approvals.json"};
            const map<string, string> copies = {
                {"operators.json", "config/operators.json"}, {"shares.json", "config/shares.json"},
                {"sinks.json", "config/notify.json"}, {"sessions.json", "state/sessions.json"},
                {"codes.json", "state/codes.json"}, {"approvals.json", "state/approvals.json"}
            };
            for (auto& name : names) {
                TempDir dir(true);
                ofstream(dir.path / name, ios::binary) << "{}\n";
                auto before = tree(dir);
                string problem = mixedLayoutProblem(dir.data());
                check("mixed layout names " + name, !problem.empty() && problem.find(name) != string::npos);
                check("migration returns the same mixed layout problem for " + name,
                      serveimpl::migrateDataDir(dir.path) == problem);
                check("mixed layout leaves the tree unchanged for " + name, tree(dir) == before);
            }
#ifndef _WIN32
            for (const string name : {"config", "config/migrating", "tokens.json", "config/operators.json"}) {
                TempDir dir;
                if (name != "config") fs::create_directory(dir.path / "config");
                ofstream(dir.path / "operators.json", ios::binary) << "{}\n";
                fs::path path = dir.path / name;
                fs::create_symlink(path.filename(), path);   // a lookup error, also under root
                auto before = tree(dir);
                string problem = "cannot read " + path.string();
                check("layout lookup error names " + name, mixedLayoutProblem(dir.data()) == problem &&
                      serveimpl::migrateDataDir(dir.path) == problem && tree(dir) == before);
            }
            {
                TempDir dir;
                fs::create_symlink("tokens.json", dir.path / "tokens.json");
                check("old layout check does not look at flat files", mixedLayoutProblem(dir.data()).empty());
                fs::create_directory(dir.path / "config");
                ofstream(dir.path / "config" / "migrating", ios::binary);
                auto before = tree(dir);
                check("migration marker check does not look at flat files", mixedLayoutProblem(dir.data()).empty() && tree(dir) == before);
            }
#endif
            {
                TempDir dir(true);
                ofstream(dir.path / "config" / "apps.json", ios::binary) << "{}\n";
                for (auto& name : names) ofstream(dir.path / name, ios::binary) << "{}\n";
                string problem = mixedLayoutProblem(dir.data());
                string first = problem.substr(0, problem.find('\n'));
                for (auto& name : names)
                    check("mixed layout lists " + name, first.find(name) != string::npos);
                const string redo = "app folders are still at the top level): move config/ out of the directory"
                                    " and start serve; it migrates everything";
                check("half migration with tokens.json starts over", problem.size() > redo.size() &&
                      problem.compare(problem.size() - redo.size(), redo.size(), redo) == 0);
                fs::remove(dir.path / "tokens.json");
                auto before = tree(dir);
                problem = mixedLayoutProblem(dir.data());
                for (auto& [name, to] : copies) {
                    string hint = "\n    " + name + " -> " + to;
                    size_t at = problem.find(hint);
                    check("half migration lists one destination for " + name,
                          at != string::npos && problem.find(hint, at + 1) == string::npos);
                }
                for (const string name : {"groups.json", "apps.json"})
                    check("half migration moves merged file out: " + name,
                          problem.find("\n    " + name + ": move it out of the directory") != string::npos);
                size_t current = problem.find("\n  - config/ holds your current registries:");
                size_t app = problem.find("\n  - config/ is the folder of an app named \"config\"");
                size_t halfway = problem.find("\n  - an older release stopped halfway through its migration");
                check("mixed layout choices are ordered", current < app && app < halfway && halfway != string::npos);
                check("current registries choice only moves files out", current != string::npos &&
                      problem.substr(current, app - current) ==
                      "\n  - config/ holds your current registries: move the files above out of the directory");
                check("absent approval decisions have no instruction", problem.find("approval-decisions/") == string::npos);
                for (auto args : vector<vector<string>>{{"list"}, {"agent", "new", "other"},
                         {"operator", "revoke", "alice"}, {"oauth", "list"}}) {
                    string verb = args[0];
                    args.insert(args.end(), {"--data", dir.data()});
                    int rc;
                    string message;
                    {
                        CaptureError err;
                        rc = cmdToken(args);
                        message = err.text.str();
                    }
                    check("token " + verb + " refuses the mixed layout", rc == 1 && message.find(problem) != string::npos);
                    check("token " + verb + " leaves the tree unchanged", tree(dir) == before);
                }
                for (auto& [name, to] : copies) ofstream(dir.path / to, ios::binary) << "{}\n";
                ofstream(dir.path / "approval-decisions", ios::binary) << "not a directory\n";
                before = tree(dir);
                problem = mixedLayoutProblem(dir.data());
                for (auto& [name, to] : copies)
                    check("half migration moves file with existing destination out: " + name,
                          problem.find("\n    " + name + ": move it out of the directory") != string::npos &&
                          problem.find(name + " -> " + to) == string::npos);
                check("approval decisions file has no instruction", problem.find("approval-decisions/") == string::npos);
                check("mixed layout with a copy is unchanged", serveimpl::migrateDataDir(dir.path) == problem && tree(dir) == before);
            }
            {
                TempDir dir(true);
                for (auto& name : names) ofstream(dir.path / name, ios::binary) << "{}\n";
                ofstream(dir.path / "tokens.json", ios::binary) << "{\"app\":\"hash\"}\n";
                ofstream(dir.path / "groups.json", ios::binary) << "{\"app\":\"wall\"}\n";
                ofstream(dir.path / "apps.json", ios::binary) << "{\"app\":{\"hidden\":true,\"lastSeen\":123,\"health\":{\"fps\":60}}}\n";
                fs::create_directory(dir.path / "app");
                ofstream(dir.path / "app" / "log-2026-01-01.jsonl", ios::binary) << "app log\n";
                fs::create_directory(dir.path / "approval-decisions");
                ofstream(dir.path / "approval-decisions" / "decision.json", ios::binary) << "{\"approved\":true}\n";
                auto before = tree(dir);
                string problem = mixedLayoutProblem(dir.data());
                size_t newline = problem.find('\n');
                check("empty config only instructs removal and restart", newline != string::npos &&
                      problem.substr(newline) ==
                      "\nNothing was changed. Stop serve, keep a copy of the whole directory, then:"
                      "\n  - remove config/ and start serve; it migrates everything");
                check("empty config refusal leaves the tree unchanged",
                      serveimpl::migrateDataDir(dir.path) == problem && tree(dir) == before);
                fs::remove(dir.path / "config");
                check("removing empty config allows migration", mixedLayoutProblem(dir.data()).empty() &&
                      serveimpl::migrateDataDir(dir.path).empty() && mixedLayoutProblem(dir.data()).empty());
                for (auto& name : names)
                    check("empty config recovery removes flat " + name, !fs::exists(dir.path / name));
                for (auto& [name, to] : copies)
                    check("empty config recovery keeps " + to, bytes(dir.path / to) == before.at(name));
                check("empty config recovery merges the roster", dir.read("apps") ==
                      Json({{"app", {{"token", "hash"}, {"group", "wall"}, {"hidden", true}}}}));
                check("empty config recovery keeps health", jsafe::parse(bytes(dir.path / "state" / "apps-health.json")) ==
                      Json({{"app", {{"lastSeen", 123}, {"health", {{"fps", 60}}}}}}));
                check("empty config recovery moves app content and approval decisions",
                      bytes(dir.path / "apps" / "app" / "log-2026-01-01.jsonl") == before.at("app/log-2026-01-01.jsonl") &&
                      bytes(dir.path / "state" / "approval-decisions" / "decision.json") == before.at("approval-decisions/decision.json") &&
                      !fs::exists(dir.path / "app") && !fs::exists(dir.path / "approval-decisions"));
            }
            {
                // Stopped before the first removal: config/ is made again from the originals.
                TempDir dir(true);
                fs::create_directory(dir.path / "apps");
                ofstream(dir.path / "config" / "apps.json", ios::binary);
                ofstream(dir.path / "tokens.json", ios::binary) << "{\"app\":\"hash\"}\n";
                ofstream(dir.path / "operators.json", ios::binary) << "{\"alice\":{\"role\":\"admin\"}}\n";
                check("an unfinished roster beside its originals is refused", !mixedLayoutProblem(dir.data()).empty());
                TempDir out;
                fs::rename(dir.path / "config", out.path / "config");
                check("moving config/ out migrates the originals", serveimpl::migrateDataDir(dir.path).empty() &&
                      dir.read("apps") == Json({{"app", {{"token", "hash"}}}}) &&
                      dir.raw("operators") == "{\"alice\":{\"role\":\"admin\"}}\n" && mixedLayoutProblem(dir.data()).empty());
            }
            {
                TempDir dir(true);
                fs::create_directory(dir.path / "apps");
                ofstream(dir.path / "config" / "apps.json", ios::binary) << "{\"app\":{\"token\":\"hash\",\"group\":\"wall\"}}\n";
                ofstream(dir.path / "operators.json", ios::binary) << "{\"alice\":{\"role\":\"admin\"}}\n";
                ofstream(dir.path / "shares.json", ios::binary) << "{\"share\":{\"scope\":\"app:app\"}}\n";
                fs::create_directory(dir.path / "app");
                ofstream(dir.path / "app" / "heartbeat-2026-01-01.jsonl", ios::binary) << "app heartbeat\n";
                fs::create_directory(dir.path / "approval-decisions");
                ofstream(dir.path / "approval-decisions" / "decision.json", ios::binary) << "{\"approved\":true}\n";
                auto before = tree(dir);
                string problem = mixedLayoutProblem(dir.data());
                size_t halfway = problem.find("\n  - an older release");
                check("half migration lists the remaining moves", halfway != string::npos && problem.substr(halfway) ==
                      "\n  - an older release stopped halfway through its migration (config/apps.json is there,"
                      " app folders are still at the top level): move the app folders to apps/; then the files:"
                      "\n    operators.json -> config/operators.json"
                      "\n    shares.json -> config/shares.json"
                      "\n    approval-decisions/ -> state/approval-decisions/");
                check("half migration refusal leaves the tree unchanged",
                      serveimpl::migrateDataDir(dir.path) == problem && tree(dir) == before);
                fs::rename(dir.path / "app", dir.path / "apps" / "app");
                fs::rename(dir.path / "operators.json", dir.path / "config" / "operators.json");
                fs::rename(dir.path / "shares.json", dir.path / "config" / "shares.json");
                fs::rename(dir.path / "approval-decisions", dir.path / "state" / "approval-decisions");
                map<string, string> expected = {
                    {"config/", ""}, {"config/apps.json", before.at("config/apps.json")},
                    {"config/operators.json", before.at("operators.json")}, {"config/shares.json", before.at("shares.json")},
                    {"apps/", ""}, {"apps/app/", ""},
                    {"apps/app/heartbeat-2026-01-01.jsonl", before.at("app/heartbeat-2026-01-01.jsonl")},
                    {"state/", ""}, {"state/approval-decisions/", ""},
                    {"state/approval-decisions/decision.json", before.at("approval-decisions/decision.json")}
                };
                check("following half migration instructions leaves all content at its new place",
                      mixedLayoutProblem(dir.data()).empty() && serveimpl::migrateDataDir(dir.path).empty() && tree(dir) == expected);
            }
            {
                TempDir dir;
                ofstream(dir.path / "tokens.json", ios::binary) << "{\"config\":\"hash\"}";
                ofstream(dir.path / "operators.json", ios::binary) << "{\"alice\":{\"role\":\"admin\"}}";
                string operators = dir.raw("operators");
                fs::create_directory(dir.path / "config");
                ofstream(dir.path / "config" / "log-2026-01-01.jsonl", ios::binary) << "app log\n";
                auto before = tree(dir);
                string problem = mixedLayoutProblem(dir.data());
                check("an app named config with flat registries is refused", !problem.empty() &&
                      serveimpl::migrateDataDir(dir.path) == problem && tree(dir) == before);
                fs::create_directory(dir.path / "apps");
                fs::rename(dir.path / "config", dir.path / "apps" / "config");
                check("moving the config app allows migration", mixedLayoutProblem(dir.data()).empty() &&
                      serveimpl::migrateDataDir(dir.path).empty() && mixedLayoutProblem(dir.data()).empty());
                check("migration keeps the config app and its registries",
                      bytes(dir.path / "apps" / "config" / "log-2026-01-01.jsonl") == "app log\n" &&
                      dir.raw("operators") == operators && dir.read("apps")["config"]["token"] == "hash" &&
                      !fs::exists(dir.path / "tokens.json") && !fs::exists(dir.path / "operators.json"));
            }
            {
                TempDir dir;
                auto before = tree(dir);
                check("empty layout has no problem and stays empty", mixedLayoutProblem(dir.data()).empty() && tree(dir) == before);
                ofstream(dir.path / "tokens.json", ios::binary) << "{\"app\":\"hash\"}";
                before = tree(dir);
                check("old layout has no problem and is unchanged by the check", mixedLayoutProblem(dir.data()).empty() && tree(dir) == before);
                check("old layout migrates", serveimpl::migrateDataDir(dir.path).empty() &&
                      dir.read("apps")["app"]["token"] == "hash" && !fs::exists(dir.path / "tokens.json"));
                ofstream(dir.path / "operators.lock", ios::binary) << "lock\n";
                ofstream(dir.path / "notes.json", ios::binary) << "notes\n";
                // A directory with a registry name is not a flat registry file.
                for (auto& name : names) fs::create_directory(dir.path / name);
                before = tree(dir);
                check("new layout ignores other files and registry-named directories",
                      mixedLayoutProblem(dir.data()).empty() && serveimpl::migrateDataDir(dir.path).empty() && tree(dir) == before);
            }
            {
                TempDir dir(true);
                fs::create_directory(dir.path / "apps");
                for (auto& name : names) ofstream(dir.path / name, ios::binary) << "{}\n";
                for (auto& [name, to] : copies) ofstream(dir.path / to, ios::binary) << "{}\n";
                ofstream(dir.path / "config" / "apps.json", ios::binary) << "{}\n";
                ofstream(dir.path / "config" / "migrating", ios::binary);
                auto before = tree(dir);
                check("migration marker allows flat files without changing them", mixedLayoutProblem(dir.data()).empty() && tree(dir) == before);
                check("migration marker finishes migration", serveimpl::migrateDataDir(dir.path).empty() &&
                      !fs::exists(dir.path / "config" / "migrating") && mixedLayoutProblem(dir.data()).empty());
                for (auto& name : names) check("finished migration removes " + name, !fs::exists(dir.path / name));
                for (auto& [name, to] : copies) check("finished migration keeps " + to, bytes(dir.path / to) == "{}\n");
            }
        }
        for (const string name : {"tokens", "groups", "apps"}) {
            for (const string bad : {"garbage", "[]", "directory"}) {
                TempDir dir;
                dir.write("tokens", "{\"app\":\"hash\"}");
                dir.write("groups", "{\"app\":\"east\"}");
                dir.write("apps", "{\"app\":{\"hidden\":true}}");
                if (bad == "directory") {
                    fs::remove(dir.file(name));
                    fs::create_directory(dir.file(name));
                } else dir.write(name, bad);
                map<string, string> before;
                for (const string file : {"tokens", "groups", "apps"})
                    if (file != name || bad != "directory") before[file] = dir.raw(file);
                check("migration reports " + name + " " + bad,
                      serveimpl::migrateDataDir(dir.path) == "cannot read " + dir.file(name).string());
                bool unchanged = !fs::exists(dir.path / "config") && !fs::exists(dir.path / "state") &&
                                 !fs::exists(dir.path / "apps");
                for (auto& [file, bytes] : before) unchanged = unchanged && dir.raw(file) == bytes;
                if (bad == "directory") unchanged = unchanged && fs::is_directory(dir.file(name));
                check("failed migration leaves files untouched", unchanged);
            }
        }
        {
            const map<string, string> flat = {
                {"tokens", "{\"app\":\"hash\"}"},
                {"groups", "{\"app\":\"east\"}"},
                {"apps", "{\"app\":{\"hidden\":true,\"lastSeen\":123,\"health\":{\"fps\":60}}}"},
                {"operators", " {\"alice\":{\"role\":\"admin\"}}\r\n"},
                {"shares", "{\"share\":{}}\n\n"},
                {"sinks", " [1, 2]\n"},
                {"sessions", "{\"session\":{}}\r\n"},
                {"codes", " {\"code\":{}} "},
                {"approvals", "garbage preserved without parsing\n"}
            };
            const map<string, string> destinations = {
                {"operators", "config/operators.json"}, {"shares", "config/shares.json"},
                {"sinks", "config/notify.json"}, {"sessions", "state/sessions.json"},
                {"codes", "state/codes.json"}, {"approvals", "state/approvals.json"}
            };
            auto bytes = [](const fs::path& path) {
                ifstream in(path, ios::binary);
                return string(istreambuf_iterator<char>(in), {});
            };
            auto seed = [&](const TempDir& dir) {
                for (auto& [name, data] : flat)
                    ofstream(dir.path / (name + ".json"), ios::binary) << data;
                fs::create_directory(dir.path / "app");
                ofstream(dir.path / "app" / "log.txt", ios::binary) << "app log\n";
                fs::create_directory(dir.path / "approval-decisions");
                ofstream(dir.path / "approval-decisions" / "decision.txt", ios::binary) << "decision\n";
                fs::create_directory(dir.path / "config~new");
                ofstream(dir.path / "config~new" / "stale") << "interrupted attempt";
            };
            auto migrated = [&](const TempDir& dir) {
                check("migration merges roster", dir.read("apps") == Json({{"app", {{"token", "hash"}, {"group", "east"}, {"hidden", true}}}}));
                Json health = jsafe::parse(bytes(dir.path / "state" / "apps-health.json"));
                check("migration keeps health", health == Json({{"app", {{"lastSeen", 123}, {"health", {{"fps", 60}}}}}}));
                bool exact = true, gone = true;
                for (auto& [name, to] : destinations)
                    exact = exact && bytes(dir.path / to) == flat.at(name);
                for (auto& [name, data] : flat)
                    gone = gone && !fs::exists(dir.path / (name + ".json"));
                check("migration copies every small file byte-identically", exact);
                check("migration removes flat originals", gone);
                check("migration moves per-app content", !fs::exists(dir.path / "app") &&
                      bytes(dir.path / "apps" / "app" / "log.txt") == "app log\n");
                check("migration moves approval decisions", !fs::exists(dir.path / "approval-decisions") &&
                      bytes(dir.path / "state" / "approval-decisions" / "decision.txt") == "decision\n");
                check("migration replaces leftover config~new", !fs::exists(dir.path / "config~new") &&
                      !fs::exists(dir.path / "config" / "stale") && !fs::exists(dir.path / "apps" / "config~new"));
            };
            bool succeeded = false;
            for (int failAt = 1; failAt <= 16; ++failAt) {
                TempDir dir;
                seed(dir);
                string problem;
                {
                    FailWrite fail(failAt);
                    problem = serveimpl::migrateDataDir(dir.path);
                }
                if (problem.empty()) {
                    succeeded = true;
                    check("migration exercised every write failure", failAt == 10);
                    migrated(dir);
                    break;
                }
                check("migration reports write failure " + to_string(failAt),
                      problem.find("cannot write " + dir.data()) == 0);
                bool unchanged = !fs::exists(dir.path / "config") && !fs::exists(dir.path / "config~new") &&
                                 !fs::exists(dir.path / "state") && !fs::exists(dir.path / "apps");
                for (auto& [name, data] : flat)
                    unchanged = unchanged && bytes(dir.path / (name + ".json")) == data;
                check("failed write leaves every original byte-identical", unchanged &&
                      bytes(dir.path / "app" / "log.txt") == "app log\n" &&
                      bytes(dir.path / "approval-decisions" / "decision.txt") == "decision\n");
                check("migration retries after a failed write", serveimpl::migrateDataDir(dir.path).empty());
                migrated(dir);
            }
            check("migration succeeds after all injected failures", succeeded);
            {
                // A stop after config/ was published: the next start finishes the rest.
                TempDir dir;
                seed(dir);
                fs::create_directory(dir.path / "config.new");   // a valid app id
                ofstream(dir.path / "config.new" / "log.txt") << "an app";
                fs::create_directories(dir.path / "apps" / "app");
                ofstream(dir.path / "apps" / "app" / "in-the-way") << "x";
                check("migration stops at an app dir it cannot move", serveimpl::migrateDataDir(dir.path) ==
                      "cannot write " + (dir.path / "apps" / "app").string());
                check("stopped migration keeps the app dir and its marker", bytes(dir.path / "app" / "log.txt") == "app log\n" &&
                      fs::exists(dir.path / "config" / "migrating") &&
                      bytes(dir.path / "config" / "operators.json") == flat.at("operators"));
                fs::remove_all(dir.path / "apps" / "app");
                check("the next start finishes the migration", serveimpl::migrateDataDir(dir.path).empty() &&
                      !fs::exists(dir.path / "config" / "migrating"));
                migrated(dir);
                check("an app named config.new is moved like any other",
                      bytes(dir.path / "apps" / "config.new" / "log.txt") == "an app");
            }
            TempDir dir;
            seed(dir);
            fs::remove(dir.file("operators"));
            fs::create_directory(dir.file("operators"));
            check("migration reports unreadable operators",
                  serveimpl::migrateDataDir(dir.path) == "cannot read " + dir.file("operators").string());
            bool unchanged = !fs::exists(dir.path / "config") && !fs::exists(dir.path / "state") &&
                             !fs::exists(dir.path / "apps") && fs::is_directory(dir.file("operators"));
            for (auto& [name, data] : flat)
                if (name != "operators") unchanged = unchanged && bytes(dir.path / (name + ".json")) == data;
            check("unreadable operators leaves everything untouched", unchanged &&
                  bytes(dir.path / "config~new" / "stale") == "interrupted attempt" &&
                  bytes(dir.path / "app" / "log.txt") == "app log\n" &&
                  bytes(dir.path / "approval-decisions" / "decision.txt") == "decision\n");
        }
        {
            TempDir dir;
            check("empty data dir migrates", serveimpl::migrateDataDir(dir.path).empty());
            bool unreadable = true;
            check("empty migrated roster is readable", listAgents(dir.data(), &unreadable).empty() && !unreadable);
        }
        for (const string bad : {"garbage\n", "[]\n"}) {
            TempDir dir(true);
            fs::path health = dir.path / "state" / "apps-health.json";
            fs::path aside = health.string() + ".unreadable";
            serveimpl::loadAppRegistry(dir.path, 30);
            check("missing health stays missing", !fs::exists(health) && !fs::exists(aside));
            { ofstream out(health); out << bad; }
            { ofstream out(aside); out << "older unreadable health"; }
            serveimpl::loadAppRegistry(dir.path, 30);
            ifstream in(aside);
            string bytes(istreambuf_iterator<char>(in), {});
            check("bad health replaces the unreadable copy with its exact bytes",
                  !fs::exists(health) && bytes == bad);
        }
        for (const string bad : {"garbage\n", "[]\n", "directory"}) {
            TempDir dir(true);
            fs::path approvals = dir.path / "state" / "approvals.json";
            fs::path aside = approvals.string() + ".unreadable";
            serveimpl::loadApprovals(dir.path);
            check("missing approvals stay missing", !fs::exists(approvals) && !fs::exists(aside));
            if (bad == "directory") fs::create_directory(approvals);
            else { ofstream out(approvals); out << bad; }
            { ofstream out(aside); out << "older unreadable approvals"; }
            serveimpl::loadApprovals(dir.path);
            if (bad == "directory") {
                check("unreadable approvals directory moves aside",
                      !fs::exists(approvals) && fs::is_directory(aside));
            } else {
                ifstream in(aside);
                string bytes(istreambuf_iterator<char>(in), {});
                check("bad approvals replace the unreadable copy with exact bytes",
                      !fs::exists(approvals) && bytes == bad);
            }
        }
        {
            TempDir dir(true);
            fs::path approvals = dir.path / "state" / "approvals.json";
            Json all = {{"approved", {{"app", "app"}, {"action", "reboot"},
                                     {"status", "approved"}, {"outcome", "ok"}}}};
            { ofstream out(approvals); out << all.dump(); }
            serveimpl::loadApprovals(dir.path);
            auto it = serveimpl::g_approvals.find("approved");
            check("valid approvals still load", it != serveimpl::g_approvals.end() &&
                  it->second.app == "app" && it->second.action == "reboot" &&
                  it->second.status == "approved" && it->second.outcome == "ok" &&
                  fs::exists(approvals) && !fs::exists(approvals.string() + ".unreadable"));
            serveimpl::g_approvals.clear();
        }
        {
            TempDir dir(true);
            string d = dir.data(), tok = mintAgent(d, "app");
            check("set group for lookup", setGroup(d, "grouped", "east"));
            bool unreadable = true;
            check("readable roster has group", groupOf(d, "grouped", &unreadable) == "east" && !unreadable);
            check("readable roster absent app has no read error", groupOf(d, "other", &unreadable).empty() && !unreadable);
            check("readable roster accepts verify", !tok.empty() && verify(d, "app", tok, &unreadable) && !unreadable);
            auto app = resolveAgent(d, tok, &unreadable);
            check("readable roster accepts lookup", app && *app == "app" && !unreadable);
            unreadable = true;
            Json agents = listAgents(d, &unreadable);
            check("readable roster lists agents without read error", agents.size() == 1 &&
                  agents[0].value("id", "") == "app" && !unreadable);
            dir.write("apps", "[]");
            check("unreadable roster accepts cached verify", verify(d, "app", tok, &unreadable) && !unreadable);
            app = resolveAgent(d, tok, &unreadable);
            check("unreadable roster accepts cached lookup", app && *app == "app" && !unreadable);
            check("unreadable roster reports unknown verify", !verify(d, "app", "wrong", &unreadable) && unreadable);
            check("unreadable roster reports unknown lookup", !resolveAgent(d, "wrong", &unreadable) && unreadable);
            check("unreadable roster reports unknown app", !verify(d, "other", tok, &unreadable) && unreadable);
            check("unreadable roster accepts cached group", groupOf(d, "grouped", &unreadable) == "east" && !unreadable);
            unreadable = true;
            check("unreadable roster accepts cached ungrouped app", groupOf(d, "app", &unreadable).empty() && !unreadable);
            check("unreadable roster reports absent group", groupOf(d, "other", &unreadable).empty() && unreadable);
            unreadable = false;
            check("unreadable roster reports unreadable list with cache", listAgents(d, &unreadable) == agents && unreadable);
        }
        {
            ostringstream output, error;
            auto command = [&](const vector<string>& args) {
                output.str("");
                error.str("");
                auto* oldOut = cout.rdbuf(output.rdbuf());
                auto* oldErr = cerr.rdbuf(error.rdbuf());
                int rc;
                try { rc = cmdToken(args); }
                catch (...) {
                    cout.rdbuf(oldOut);
                    cerr.rdbuf(oldErr);
                    throw;
                }
                cout.rdbuf(oldOut);
                cerr.rdbuf(oldErr);
                return rc;
            };
            for (bool registered : {false, true}) {
                TempDir dir(true);
                string d = dir.data();
                if (registered) check("register operator for token list", !mintOperator(d, "alice", "admin", {}).empty());
                dir.write("apps", "not json");
                int rc = command({"list", "--data", d});
                check(registered ? "token list refuses unreadable apps with an operator" :
                      "token list refuses unreadable apps without operators", rc == 1 && output.str().empty() &&
                      error.str().find("the app registry cannot be read") != string::npos);
                dir.write("apps", "{}");
                check("register agent for token list", !mintAgent(d, "app").empty());
                rc = command({"list", "--data", d});
                check("token list shows readable registries", rc == 0 && error.str().empty() &&
                      output.str().find("agents (publish-only):\n  app  sha256:") != string::npos &&
                      (!registered || output.str().find("  alice  admin") != string::npos));
                dir.write("apps", "not json");
                rc = command({"list", "--data", d});
                check("token list refuses unreadable apps even with cache", rc == 1 && output.str().empty() &&
                      error.str().find("the app registry cannot be read") != string::npos);
                dir.write("operators", "not json");
                rc = command({"list", "--data", d});
                check("token list names both unreadable registries", rc == 1 && output.str().empty() &&
                      error.str().find("the app registry cannot be read") != string::npos &&
                      error.str().find("the operator registry cannot be read") != string::npos);
            }
            {
                TempDir dir(true);
                string d = dir.data();
                check("register agent and operator for AI client list", !mintAgent(d, "app").empty() &&
                      !mintOperator(d, "alice", "admin", {}).empty());
                fs::create_directories(dir.path / "state");
                { ofstream out(dir.path / "state" / "oauth.json"); out << "not json"; }
                int rc = command({"list", "--data", d});
                check("token list refuses an unreadable AI client registry", rc == 1 && output.str().empty() &&
                      error.str().find("the registry of AI clients cannot be read") != string::npos);
                fs::remove(dir.path / "state" / "oauth.json");
                rc = command({"list", "--data", d});
                check("token list accepts a missing AI client registry", rc == 0 && error.str().empty() &&
                      output.str().find("  alice  admin") != string::npos);
            }
            TempDir dir(true);
            string d = dir.data();
            int rc = command({"list", "--data", d});
            check("token list without tokens explains require-auth", rc == 0 && error.str().empty() &&
                  output.str() == "no tokens registered (venues cannot connect without one; the\n"
                                  "dashboard opens without authentication unless serve runs with\n"
                                  "--require-auth)\n");
            check("register agent for empty operator list", !mintAgent(d, "app").empty());
            rc = command({"list", "--data", d});
            check("token list without operators explains require-auth", rc == 0 && error.str().empty() &&
                  output.str().find("operators: none (the dashboard opens without authentication unless serve runs with --require-auth)\n") != string::npos);
            check("register last operator for revoke", !mintOperator(d, "alice", "admin", {}).empty());
            rc = command({"operator", "revoke", "alice", "--data", d});
            check("last operator revoke explains require-auth", rc == 0 && error.str().empty() &&
                  output.str().find("no operators left: the dashboard opens without authentication unless serve runs with --require-auth\n") != string::npos);
            rc = command({"agent", "revoke", "app", "--data", d});
            check("last agent revoke reports no tokens left with readable roster", rc == 0 && error.str().empty() &&
                  output.str() == "revoked agent 'app' - no agent tokens left, venues need a new one to connect\n");
        }
        {
            TempDir dir(true);
            string d = dir.data(), tok = mintAgent(d, "app");
            bool unreadable = true;
            check("readable roster wrong token is not unreadable", !tok.empty() && !verify(d, "app", "wrong", &unreadable) && !unreadable);
            unreadable = true;
            check("readable roster wrong lookup is not unreadable", !resolveAgent(d, "wrong", &unreadable) && !unreadable);
        }
        for (bool failLock : {false, true}) {
            TempDir dir(true);
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            string session = mintSession(d, "alice");
            Json sessions = dir.read("sessions");
            sessions[sha::sha256Hex(session)]["expires"] = 0;
            dir.write("sessions", sessions.dump());
            string before = dir.raw("sessions");
            bool unreadable = false;
            if (failLock) {
                fs::remove(dir.path / "sessions.lock");
                fs::create_directory(dir.path / "sessions.lock");
                check("legacy session lock failure is a server error", !verifyOperator(d, session, &unreadable) && unreadable);
                fs::remove(dir.path / "sessions.lock");
            } else {
                FailWrite fail(1);
                check("legacy session save failure is a server error", !verifyOperator(d, session, &unreadable) && unreadable);
            }
            check("legacy session kept after update failure", dir.raw("sessions") == before &&
                  verifyOperator(d, session, &unreadable).has_value() && !unreadable);
        }
        {
            TempDir dir;
            RegistryLock::Gate a, b;
            auto path = dir.path / "test.lock";
            {
                RegistryLock held(a, path);
                check("file lock held through gate A", held.state() == Stored::Ok);
                RegistryLock contended(b, path, false);
                check("file lock refuses independent gate B", contended.state() == Stored::Busy);
            }
            RegistryLock released(b, path);
            check("file lock available after gate A releases", released.state() == Stored::Ok);
        }
        for (bool replace : {false, true}) {
            TempDir dir(true);
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            string id = jsafe::str(dir.read("operators")["alice"], "id");
            check("first OIDC binding keeps operator id", bindOperatorOidc(d, "alice", origin.iss, origin.sub) == Stored::Ok &&
                  jsafe::str(dir.read("operators")["alice"], "id") == id);
            string tok = "oa-" + secret::mint(), client = secret::mint().substr(0, 32);
            int64_t now = (int64_t)time(nullptr);
            Json registry = {{"clients", Json::object()}, {"grants", Json::object()}};
            registry["clients"][client] = {{"name", "alice"},
                {"redirect_uris", Json::array({"https://example.com/cb"})}, {"created", now}};
            registry["grants"][client] = {{"client", client}, {"clientName", "alice"}, {"redirectHost", "example.com"},
                {"operator", "alice"}, {"operatorId", id}, {"access", "read"},
                {"created", now}, {"lastUsed", now}, {"refreshKey", secret::mint()},
                {"accessTokens", {{sha::sha256Hex(tok), {{"expires", now + 600}, {"n", 1}}}}},
                {"refreshTokens", {{"refresh-hash", {{"expires", now + 600}}}}}};
            dir.write("oauth", registry.dump());
            check("OAuth grant authenticates while bound", oauth::verifyAccess(d, tok).has_value());
            if (!replace) {
                string good = dir.raw("operators");
                bool unreadable = false;
                dir.write("operators", "[]");
                check("OAuth grant with unreadable operators reports unreadable",
                      !oauth::verifyAccess(d, tok, &unreadable) && unreadable);
                dir.write("operators", good);
                check("OAuth grant works again with readable operators",
                      oauth::verifyAccess(d, tok, &unreadable).has_value() && !unreadable);
                fs::remove(dir.file("operators"));
                unreadable = true;
                check("OAuth grant with missing operators is not unreadable",
                      !oauth::verifyAccess(d, tok, &unreadable) && !unreadable);
                dir.write("operators", good);
                dir.write("oauth", "[]");
                check("OAuth grant with unreadable clients reports unreadable",
                      !oauth::verifyAccess(d, tok, &unreadable) && unreadable);
                dir.write("oauth", registry.dump());
                check("OAuth grant works again with readable clients",
                      oauth::verifyAccess(d, tok, &unreadable).has_value() && !unreadable);
#ifndef _WIN32
                atomic<bool> stop{false};
                atomic<int> errors{0};
                thread writer([&] {
                    bool valid = false;
                    try {
                        while (!stop) {
                            fs::path temp = dir.file("operators").string() + ".swap";
                            { ofstream out(temp); out << (valid ? good : "[]"); }
                            fs::rename(temp, dir.file("operators"));
                            valid = !valid;
                            this_thread::sleep_for(chrono::microseconds(100));
                        }
                    } catch (...) { ++errors; }
                });
                int accepted = 0, refused = 0;
                auto until = chrono::steady_clock::now() + chrono::seconds(2);
                try {
                    for (int i = 0; i < 4000 && chrono::steady_clock::now() < until; ++i) {
                        auto op = oauth::verifyAccess(d, tok, &unreadable);
                        if (op) { ++accepted; if (unreadable) ++errors; }
                        else { ++refused; if (!unreadable) ++errors; }
                    }
                } catch (...) { ++errors; }
                stop = true;
                writer.join();
                dir.write("operators", good);
                check("OAuth concurrent bad operator reads always report unreadable",
                      errors == 0 && accepted > 0 && refused > 0);
#endif
            }
            check("identical OIDC binding keeps id and OAuth grant",
                  bindOperatorOidc(d, "alice", origin.iss, origin.sub, true) == Stored::Ok &&
                  jsafe::str(dir.read("operators")["alice"], "id") == id && oauth::verifyAccess(d, tok).has_value());
            bool tokenWorks = false;
            Stored how = replace ? bindOperatorOidc(d, "alice", origin.iss, "other-sub", true) : unbindOperatorOidc(d, "alice", &tokenWorks);
            string after = jsafe::str(dir.read("operators")["alice"], "id");
            check(replace ? "OIDC replacement changes id and ends OAuth grant" : "OIDC unbind changes id and ends OAuth grant",
                  how == Stored::Ok && after != id && after.size() == 16 &&
                  after.find_first_not_of('0') != string::npos && !oauth::verifyAccess(d, tok));
            if (!replace) {
                check("unbind reports the operator token still works", tokenWorks);
                tokenWorks = false;
                check("unbound operator keeps id and reports its token on another unbind",
                      unbindOperatorOidc(d, "alice", &tokenWorks) == Stored::Ok && tokenWorks &&
                      jsafe::str(dir.read("operators")["alice"], "id") == after);
                Json ops = dir.read("operators");
                ops["alice"].erase("hash");
                dir.write("operators", ops.dump());
                check("unbind reports no operator token when there is no hash",
                      unbindOperatorOidc(d, "alice", &tokenWorks) == Stored::Ok && !tokenWorks);
            }
        }
#ifndef _WIN32
        if (::geteuid() == 0) {
            ++skips;
            cout << "SKIP directory permission failures (root ignores permissions)" << endl;
        } else {
            TempDir dir(true);
            string d = dir.data(), t = mintOperator(d, "alice", "admin", {});
            bindOperatorOidc(d, "alice", origin.iss, origin.sub);
            string s = sessionForCredential(d, t), code = mintLoginCodeUnchecked(d, "alice", 600);
            {
                ReadOnlyDir readOnly(dir.path / "config");
                Stored how = unbindOperatorOidc(d, "alice");
                check("read-only config fails unbind after ending credentials", how == Stored::Failed &&
                      lastRegistryProblem() == dir.file("operators").string() + " cannot be written" &&
                      !s.empty() && !code.empty() && noCredentials(dir, "alice") &&
                      !verifyOperator(d, s) && operatorByOidc(d, origin.iss, origin.sub).has_value());
            }
            s = sessionForCredential(d, t);
            {
                ReadOnlyDir readOnly(dir.path / "state");
                check("read-only state still permits operator removal", revokeOperator(d, "alice") == Stored::Ok &&
                      !operatorNamed(d, "alice") && !s.empty() && dir.read("sessions").contains(sha::sha256Hex(s)));
                Stored how;
                check("read-only cleanup refuses name reuse", mintOperator(d, "alice", "admin", {}, &how).empty() &&
                      how == Stored::Failed && lastRegistryProblem() == dir.file("sessions").string() + " cannot be written" &&
                      !operatorNamed(d, "alice"));
            }
            Stored how;
            check("writable cleanup permits name reuse without reviving session", !mintOperator(d, "alice", "admin", {}, &how).empty() &&
                  how == Stored::Ok && !verifyOperator(d, s) && !dir.read("sessions").contains(sha::sha256Hex(s)));
        }
#else
        ++skips;
        cout << "SKIP directory permission failures (POSIX only)" << endl;
#endif
        for (bool layout : {false, true}) {
            TempDir dir(layout);
            string d = dir.data(), session = "old output";
            Stored how;
            string t = mintOperator(d, "alice", "admin", {}, &how, "", &session);
            auto op = verifyOperator(d, session);
            check("first operator gets a dashboard session", !t.empty() && how == Stored::Ok &&
                  session.rfind("os-", 0) == 0 && op && op->name == "alice");
            string first = session, second = sessionForCredential(d, t);
            string code = mintLoginCodeUnchecked(d, "alice", 600);
            string replacement = mintOperator(d, "alice", "admin", {}, &how, first, &session);
            op = verifyOperator(d, session);
            Json sessions = dir.read("sessions");
            check("own replacement keeps only a fresh session", !replacement.empty() && how == Stored::Ok &&
                  op && op->name == "alice" && session != first && sessions.size() == 1 &&
                  !verifyOperator(d, first) && !verifyOperator(d, second) && !verifyOperator(d, t) &&
                  !dir.read("codes").contains(code));
            const Json& e = sessions[sha::sha256Hex(session)];
            int64_t ttl = jsafe::i64(e, "expires") - (int64_t)time(nullptr);
            check("replacement session has normal fields and lifetime", !jsafe::str(e, "created").empty() &&
                  ttl > 2591990 && ttl <= 2592000 && e.size() == 3);
            string alice = session, other = "old output";
            mintOperator(d, "bob", "admin", {}, &how, alice, &other);
            check("creating another operator leaves requester's session alone", how == Stored::Ok &&
                  other.empty() && verifyOperator(d, alice).has_value());
            mintOperator(d, "alice", "admin", {}, &how, replacement, &session);
            check("operator token cannot preserve a session", how == Stored::Ok && session.empty() &&
                  !verifyOperator(d, alice));
            session = mintSession(d, "alice");
            sessions = dir.read("sessions");
            sessions[sha::sha256Hex(session)]["expires"] = 1;
            dir.write("sessions", sessions.dump());
            string expired = session;
            mintOperator(d, "alice", "admin", {}, &how, expired, &session);
            check("expired requester cannot preserve a session", how == Stored::Ok && session.empty() &&
                  noCredentials(dir, "alice"));
        }
        for (bool layout : {false, true}) {
            TempDir dir(layout);
            string d = dir.data(), session;
            Stored how;
            bool denied = true;
            string t = mintOperator(d, "alice", "admin", {}, &how, "os-stale", &session, &denied);
            auto op = verifyOperator(d, session);
            check("first operator with stale cookie gets a dashboard session", !t.empty() && how == Stored::Ok &&
                  !denied && session.rfind("os-", 0) == 0 && op && op->name == "alice");
            for (const string requester : {"", "os-stale"}) {
                t = mintOperator(d, "bob", "viewer", {}, &how, requester, &session);
                check("non-first operator gets no anonymous session", !t.empty() && how == Stored::Ok && session.empty());
            }
            TempDir required(layout);
            RequireAuth requireAuth;
            t = mintOperator(required.data(), "alice", "admin", {}, &how, "", &session);
            check("require-auth first operator gets no anonymous session", !t.empty() && how == Stored::Ok && session.empty());
        }
        for (bool revoke : {false, true}) {
            TempDir dir(true);
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            mintOperator(d, "bob", "viewer", {});
            string adminSession = mintSession(d, "alice"), session;
            if (revoke) revokeOperator(d, "alice");
            else {
                Json ops = dir.read("operators");
                ops["alice"]["role"] = "viewer";
                dir.write("operators", ops.dump());
            }
            string before = dir.raw("operators");
            bool denied = false;
            Stored how;
            string t = mintOperator(d, "dave", "viewer", {}, &how, adminSession, &session, &denied);
            check(revoke ? "revoked admin cannot mint an operator" : "demoted admin cannot mint an operator",
                  t.empty() && denied && how == Stored::NotFound && session.empty() && dir.raw("operators") == before);
        }
        {
            TempDir dir(true);
            string d = dir.data(), session;
            string admin = mintOperator(d, "alice", "admin", {});
            mintOperator(d, "bob", "viewer", {});
            string s1 = mintSession(d, "alice"), viewer = mintSession(d, "bob");
            Stored how;
            bool denied = true;
            string t = mintOperator(d, "dave", "viewer", {}, &how, s1, &session, &denied);
            check("live admin session can mint an operator", !t.empty() && !denied && how == Stored::Ok);
            denied = true;
            t = mintOperator(d, "erin", "viewer", {}, &how, admin, &session, &denied);
            check("live admin operator token can mint an operator", !t.empty() && !denied && how == Stored::Ok);
            string before = dir.raw("operators");
            t = mintOperator(d, "frank", "viewer", {}, &how, viewer, &session, &denied);
            check("viewer session cannot mint an operator", t.empty() && denied && how == Stored::NotFound &&
                  dir.raw("operators") == before);
            t = mintOperator(d, "alice", "admin", {}, &how, s1, &session, &denied);
            string s2 = session;
            auto op = verifyOperator(d, s2);
            check("admin self-replacement returns a fresh session", !t.empty() && !denied && how == Stored::Ok &&
                  s2 != s1 && op && op->name == "alice");
            before = dir.raw("operators");
            t = mintOperator(d, "alice", "admin", {}, &how, s1, &session, &denied);
            op = verifyOperator(d, s2);
            check("repeated self-replacement with old session is denied", t.empty() && denied && how == Stored::NotFound &&
                  session.empty() && op && op->name == "alice" && dir.raw("operators") == before);
        }
        for (int failAt : {1, 2, 3, 4}) {
            TempDir dir(true);
            string d = dir.data(), t = mintOperator(d, "alice", "admin", {});
            string requester = sessionForCredential(d, t), session = "old output";
            mintLoginCodeUnchecked(d, "alice", 600);
            string before = dir.raw("operators"), replacement;
            Stored how;
            {
                FailWrite fail(failAt);   // end sessions, end codes, store session, save operator
                replacement = mintOperator(d, "alice", "admin", {}, &how, requester, &session);
            }
            string file = failAt == 2 ? "codes" : failAt == 4 ? "operators" : "sessions";
            check("failed replacement write " + to_string(failAt) + " refuses mint and names file",
                  replacement.empty() && session.empty() && how == Stored::Failed &&
                  dir.raw("operators") == before && lastRegistryProblem() == dir.file(file).string() + " cannot be written");
            renewOperator(d, "missing", &how);
            check("next refused call clears registry problem", how == Stored::NotFound && lastRegistryProblem().empty());
        }
        for (const string verb : {"unbind-oidc", "bind-oidc", "new", "revoke"}) {
            TempDir dir(true);
            string d = dir.data(), t = mintOperator(d, "alice", "admin", {});
            bindOperatorOidc(d, "alice", origin.iss, origin.sub);
            sessionForCredential(d, t);
            sessionForCredential(d, t);
            mintLoginCodeUnchecked(d, "alice", 600);
            string before = dir.raw("operators"), message;
            vector<string> args = {"operator", verb, "alice", "--data", d};
            if (verb == "new") args.insert(args.end(), {"--role", "admin"});
            if (verb == "bind-oidc") args.insert(args.end(), {"--issuer", origin.iss, "--subject", "other", "--replace"});
            int rc;
            {
                CaptureError capture;
                FailWrite fail(3);
                rc = cmdToken(args);
                message = capture.text.str();
            }
            check(verb + " reports credentials ended before failed operator save", rc == 1 &&
                  dir.raw("operators") == before && noCredentials(dir, "alice") &&
                  message.find(dir.file("operators").string() + " cannot be written") != string::npos &&
                  message.find("2 sessions and 1 login code of 'alice' had already been ended") != string::npos &&
                  message.find("nothing was changed") == string::npos);
        }
        for (const string file : {"sessions", "codes"}) {
            TempDir dir(true);
            string d = dir.data(), t = mintOperator(d, "alice", "admin", {});
            bindOperatorOidc(d, "alice", origin.iss, origin.sub);
            sessionForCredential(d, t);
            sessionForCredential(d, t);
            mintLoginCodeUnchecked(d, "alice", 600);
            string message;
            int rc;
            {
                CaptureError capture;
                FailWrite fail(file == "sessions" ? 1 : 2);
                rc = cmdToken({"operator", "unbind-oidc", "alice", "--data", d});
                message = capture.text.str();
            }
            check(file + " write refusal reports the actual partial step", rc == 1 &&
                  message.find(dir.file(file).string() + " cannot be written") != string::npos &&
                  message.find(file == "sessions" ? "nothing was changed" :
                      "2 sessions and 0 login codes of 'alice' had already been ended") != string::npos);
            dir.write(file, "not json");
            {
                CaptureError capture;
                rc = cmdToken({"operator", "unbind-oidc", "alice", "--data", d});
                message = capture.text.str();
            }
            check(file + " read refusal names the state file and explains removal", rc == 1 &&
                  lastRegistryProblem() == dir.file(file).string() + " cannot be read" &&
                  message.find(lastRegistryProblem() + " - nothing was changed") != string::npos &&
                  message.find(dir.file(file).string() + " holds only ") != string::npos &&
                  message.find(file == "sessions" ? "signs people out" : "cancels codes") != string::npos);
        }
        for (bool layout : {false, true}) {
            TempDir dir(layout);
            string d = dir.data(), r = mintOperator(d, "root", "admin", {});
            mintOperator(d, "alice", "operator", {});
            Stored how;
            bool emptyDenied = false;
            check("empty own credential cannot mint", mintOwnLoginCode(d, "alice", 600, "", &how).empty() &&
                  how == Stored::NotFound && dir.read("codes").empty());
            check("empty admin credential cannot mint", mintLoginCodeAsAdmin(d, "alice", 600, "", &how, &emptyDenied).empty() &&
                  emptyDenied && how == Stored::NotFound && dir.read("codes").empty());
            string code = mintLoginCodeAsAdmin(d, "alice", 600, r, &how);
            check("admin credential can mint another operator's code", !r.empty() && !code.empty() &&
                  how == Stored::Ok && dir.read("codes").contains(code));
            check("consume admin-minted code and remove admin", redeemCode(d, code).has_value() &&
                  revokeOperator(d, "root") == Stored::Ok && dir.read("codes").empty());
            string before = dir.raw("codes");
            bool denied = false;
            check("removed admin cannot mint a code", mintLoginCodeAsAdmin(d, "alice", 600, r, &how, &denied).empty() &&
                  denied && how == Stored::NotFound && dir.raw("codes") == before);
            string viewer = mintOperator(d, "viewer", "viewer", {});
            denied = false;
            check("viewer cannot mint an admin login code", !viewer.empty() &&
                  mintLoginCodeAsAdmin(d, "alice", 600, viewer, &how, &denied).empty() &&
                  denied && how == Stored::NotFound && dir.raw("codes") == before);
            r = mintOperator(d, "root", "admin", {});
            string s = sessionForCredential(d, r);
            code = mintLoginCodeAsAdmin(d, "alice", 600, s, &how, &denied);
            check("live admin session can mint another operator's code", !s.empty() && !code.empty() &&
                  !denied && how == Stored::Ok && dir.read("codes").contains(code));
            Json sessions = dir.read("sessions");
            sessions[sha::sha256Hex(s)]["expires"] = 1;
            dir.write("sessions", sessions.dump());
            before = dir.raw("codes");
            check("expired admin session cannot mint a code", mintLoginCodeAsAdmin(d, "alice", 600, s, &how, &denied).empty() &&
                  denied && how == Stored::NotFound && dir.raw("codes") == before);
            code = mintPairCode(d, "app", 600, &how);
            check("pair code needs no credential", !code.empty() && how == Stored::Ok);
        }
        for (bool layout : {false, true}) {
            TempDir dir(layout);
            string d = dir.data(), tok = "os-" + secret::mint(), code = "123456";
            int64_t expires = (int64_t)time(nullptr) + 600;
            Json sessions = {{sha::sha256Hex(tok), {{"name", "ghost"},
                {"created", getTimestampString("%Y-%m-%dT%H:%M:%S")}, {"expires", expires}}}};
            Json codes = {{code, {{"kind", "login"}, {"subject", "ghost"}, {"expires", expires}}}};
            dir.write("sessions", sessions.dump());
            dir.write("codes", codes.dump());
            Stored how;
            check("leftover credentials have no operator", !operatorNamed(d, "ghost") &&
                  dir.read("sessions").contains(sha::sha256Hex(tok)) && dir.read("codes").contains(code));
            dir.write("codes", "not json");
            check("bad leftover codes refuse name reuse", mintOperator(d, "ghost", "viewer", {}, &how).empty() &&
                  how == Stored::Failed && !operatorNamed(d, "ghost") &&
                  dir.raw("sessions") == sessions.dump() && dir.raw("codes") == "not json");
            dir.write("codes", codes.dump());
            dir.write("sessions", "not json");
            check("bad leftover sessions refuse name reuse", mintOperator(d, "ghost", "viewer", {}, &how).empty() &&
                  how == Stored::Failed && !operatorNamed(d, "ghost") &&
                  dir.raw("sessions") == "not json" && dir.raw("codes") == codes.dump());
            dir.write("sessions", sessions.dump());
            check("name reuse ends leftover sessions and login codes", !mintOperator(d, "ghost", "viewer", {}, &how).empty() &&
                  how == Stored::Ok && !verifyOperator(d, tok) && !dir.read("codes").contains(code) &&
                  noCredentials(dir, "ghost"));
        }
        {
            TempDir dir;
            string d = dir.data();
            check("create bound alice", !mintOperator(d, "alice", "admin", {}).empty() &&
                  bindOperatorOidc(d, "alice", origin.iss, origin.sub) == Stored::Ok);
            Stored how;
            string s = mintOidcSession(d, origin, nullptr, &how);
            check("request authenticated before unbind", how == Stored::Ok && verifyOperator(d, s).has_value());
            check("unbind alice", unbindOperatorOidc(d, "alice") == Stored::Ok);
            check("pending code mint refused after unbind", mintOwnLoginCode(d, "alice", 600, s, &how).empty() &&
                  how == Stored::NotFound);
            check("session is not an operator credential", sessionForCredential(d, s, nullptr, &how).empty() &&
                  how == Stored::NotFound);
            check("old OIDC binding cannot mint", mintOidcSession(d, origin, nullptr, &how).empty() &&
                  how == Stored::NotFound && noCredentials(dir, "alice"));
        }
        {
            TempDir dir(true);
            string d = dir.data(), t = mintOperator(d, "alice", "admin", {});
            string s = sessionForCredential(d, t), code = mintLoginCodeUnchecked(d, "alice", 600);
            check("remove alice with credentials", !s.empty() && !code.empty() && revokeOperator(d, "alice") == Stored::Ok);
            Stored how;
            check("pending code mint refused after removal", mintOwnLoginCode(d, "alice", 600, t, &how).empty() &&
                  how == Stored::NotFound);
            check("removed token cannot mint a session", sessionForCredential(d, t, nullptr, &how).empty() &&
                  how == Stored::NotFound && noCredentials(dir, "alice"));
            check("recreated name cannot revive old session", !mintOperator(d, "alice", "admin", {}).empty() &&
                  !verifyOperator(d, s));
        }
        {
            TempDir dir;
            string d = dir.data(), t = mintOperator(d, "alice", "admin", {});
            bindOperatorOidc(d, "alice", origin.iss, origin.sub);
            string s = sessionForCredential(d, t), code = mintLoginCodeUnchecked(d, "alice", 600);
            check("new name preserves another operator's credentials", !mintOperator(d, "bob", "viewer", {}).empty() &&
                  verifyOperator(d, s).has_value() && dir.read("codes").contains(code));
            string replacement = mintOperator(d, "alice", "admin", {});
            check("replacement ends sessions and login codes", !replacement.empty() && replacement != t &&
                  noCredentials(dir, "alice") && !verifyOperator(d, s) && !verifyOperator(d, t) &&
                  !operatorByOidc(d, origin.iss, origin.sub));
        }
        {
            TempDir dir;
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            string code = mintLoginCodeUnchecked(d, "alice", 600);
            check("remove code owner", !code.empty() && revokeOperator(d, "alice") == Stored::Ok);
            Stored how;
            string name;
            check("removed operator's code cannot log in", loginWithCode(d, code, "os-" + secret::mint(), name, &how).empty() &&
                  how == Stored::NotFound && name.empty() && dir.read("sessions").empty());
        }
        for (int n : {2, 8}) {
            TempDir dir(n == 8);
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            mintOperator(d, "bob", "viewer", {});
            for (bool same : {true, false}) {
                Start start(n);
                vector<vector<string>> minted(n);
                vector<thread> threads;
                atomic<int> errors{0};
                for (int i = 0; i < n; ++i) threads.emplace_back([&, i] {
                    start.wait();
                    try {
                        for (int j = 0; j < 20; ++j) {
                            Stored how;
                            string c = mintLoginCodeUnchecked(d, same || i % 2 == 0 ? "alice" : "bob", 600, &how);
                            if (c.empty() || how != Stored::Ok) ++errors;
                            minted[i].push_back(c);
                        }
                    } catch (...) { ++errors; }
                });
                for (auto& t : threads) t.join();
                set<string> unique;
                Json codes = dir.read("codes");
                bool present = codes.is_object();
                for (auto& batch : minted) for (auto& c : batch) {
                    unique.insert(c);
                    present = present && codes.contains(c);
                }
                string label = to_string(n) + " threads, " + (same ? "same subject" : "different subjects");
                check(label + ": unique codes, no lost updates", errors == 0 && unique.size() == size_t(n * 20) &&
                      present && codes.size() == unique.size());
                bool once = true;
                for (auto& c : unique) {
                    Stored how;
                    bool first = redeemCode(d, c, &how).has_value() && how == Stored::Ok;
                    bool second = !redeemCode(d, c, &how) && how == Stored::NotFound;
                    once = once && first && second;
                }
                check(label + ": each redeems once", once && dir.read("codes").empty());
            }
        }
        {
            TempDir dir(true);
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            bindOperatorOidc(d, "alice", origin.iss, origin.sub);
            string s = mintOidcSession(d, origin);
            dir.write("codes", "not json");
            Stored how;
            check("bad codes refuse pair mint", mintPairCode(d, "app", 600, &how).empty() && how == Stored::Failed);
            check("bad codes refuse login mint", mintLoginCodeUnchecked(d, "alice", 600, &how).empty() && how == Stored::Failed);
            check("bad codes refuse redeem", !redeemCode(d, "000000", &how) && how == Stored::Failed);
            string name;
            check("bad codes refuse login", loginWithCode(d, "000000", "os-" + secret::mint(), name, &how).empty() &&
                  how == Stored::Failed);
            check("bad codes refuse unbind without ending sessions", unbindOperatorOidc(d, "alice") == Stored::Failed &&
                  verifyOperator(d, s).has_value() && operatorByOidc(d, origin.iss, origin.sub).has_value());
            check("bad codes refuse replacement", mintOperator(d, "alice", "admin", {}, &how).empty() &&
                  how == Stored::Failed && verifyOperator(d, s).has_value());
            check("bad codes do not block removal", revokeOperator(d, "alice") == Stored::Ok && !operatorNamed(d, "alice") &&
                  !verifyOperator(d, s));
            check("bad codes left untouched", dir.raw("codes") == "not json");
        }
        {
            TempDir dir(true);
            string d = dir.data(), t = mintOperator(d, "alice", "admin", {});
            mintOperator(d, "bob", "viewer", {});
            string s = sessionForCredential(d, t), hash = sha::sha256Hex(s);
            Json sessions = dir.read("sessions");
            sessions[hash]["expires"] = 0;
            dir.write("sessions", sessions.dump());
            Stored how;
            check("legacy session with zero expiry can mint", !mintOwnLoginCode(d, "alice", 600, s, &how).empty() &&
                  how == Stored::Ok);
            check("session cannot mint for another name", mintOwnLoginCode(d, "bob", 600, s, &how).empty() &&
                  how == Stored::NotFound);
            sessions[hash]["expires"] = 1;
            dir.write("sessions", sessions.dump());
            check("expired session cannot mint", mintOwnLoginCode(d, "alice", 600, s, &how).empty() &&
                  how == Stored::NotFound);
            string share = mintShare(d, {}, 600);
            bool refused = true;
            for (const string& credential : {share, string("oa-test"), string("or-test"), string("other")}) {
                bool denied = mintOwnLoginCode(d, "alice", 600, credential, &how).empty() && how == Stored::NotFound;
                refused = refused && denied;
            }
            check("share and OAuth tokens are not mint credentials", refused);
            string code = mintPairCode(d, "app", 600), name;
            check("login consumes a pair code without a session", loginWithCode(d, code, "os-" + secret::mint(), name, &how).empty() &&
                  how == Stored::NotFound && !redeemCode(d, code));
            code = mintLoginCodeUnchecked(d, "alice", -1);
            check("expired code is consumed without a session", loginWithCode(d, code, "os-" + secret::mint(), name, &how).empty() &&
                  how == Stored::NotFound && !dir.read("codes").contains(code));
            OidcSession wrong{origin.iss, "wrong-sub", {}};
            check("named session mint rechecks binding", mintSession(d, "alice", &wrong, &how).empty() && how == Stored::NotFound);
            string before = dir.raw("codes");
            dir.write("sessions", "not json");
            check("bad sessions refuse replacement", mintOperator(d, "alice", "admin", {}, &how).empty() &&
                  how == Stored::Failed && dir.raw("codes") == before);
            check("bad sessions do not block removal", revokeOperator(d, "alice") == Stored::Ok &&
                  !operatorNamed(d, "alice") && dir.raw("sessions") == "not json");
        }
        {
            TempDir dir;
            string d = dir.data(), t = mintOperator(d, "alice", "admin", {});
            string s = sessionForCredential(d, t), code = mintLoginCodeUnchecked(d, "alice", 600);
            string ops = dir.raw("operators"), sessions = dir.raw("sessions"), codes = dir.raw("codes");
            fs::remove(dir.path / "codes.lock");
            fs::create_directory(dir.path / "codes.lock");
            Stored how;
            check("failed codes lock prevents removal", revokeOperator(d, "alice") == Stored::Failed);
            check("failed codes lock prevents replacement", mintOperator(d, "alice", "admin", {}, &how).empty() && how == Stored::Failed);
            check("failed codes lock consumes nothing", !redeemCode(d, code, &how) && how == Stored::Failed &&
                  dir.raw("operators") == ops && dir.raw("sessions") == sessions && dir.raw("codes") == codes &&
                  verifyOperator(d, s).has_value());
            fs::create_directory(dir.path / "apps.lock");
            check("failed roster lock refuses writes", mintAgent(d, "app").empty() && !setGroup(d, "app", "wall") &&
                  !fs::exists(dir.path / "tokens.json"));
        }
        for (bool login : {false, true}) {
            TempDir dir(login);
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            string code = login ? mintLoginCodeUnchecked(d, "alice", 600) : mintPairCode(d, "app", 600);
            Start start(16);
            atomic<int> wins{0}, errors{0};
            vector<thread> threads;
            for (int i = 0; i < 16; ++i) threads.emplace_back([&] {
                // Draw before the barrier so an unavailable source cannot strand peers.
                string tok;
                try { if (login) tok = "os-" + secret::mint(); } catch (...) { ++errors; }
                start.wait();
                try {
                    Stored how;
                    string name;
                    bool got = login ? !loginWithCode(d, code, tok, name, &how).empty() : redeemCode(d, code, &how).has_value();
                    if (got) ++wins;
                    if (how != (got ? Stored::Ok : Stored::NotFound)) ++errors;
                } catch (...) { ++errors; }
            });
            for (auto& t : threads) t.join();
            check(login ? "16 simultaneous logins store exactly one session" : "16 simultaneous redeems have one winner",
                  !code.empty() && wins == 1 && errors == 0 && dir.read("codes").empty() &&
                  dir.read("sessions").size() == size_t(login ? 1 : 0));
        }
        for (bool share : {false, true}) {
            TempDir dir(true);
            string d = dir.data(), registry = share ? "shares" : "apps", id = "app";
            auto revoke = [&](Stored* how) { return share ? revokeShare(d, id, how) : revokeAgent(d, id, how); };
            Stored how = Stored::Ok;
            check(registry + " missing revoke is NotFound", !revoke(&how) && how == Stored::NotFound);
            fs::create_directory(dir.file(registry));
            check(registry + " unreadable revoke is Failed", !revoke(&how) && how == Stored::Failed &&
                  lastRegistryProblem().find("cannot be read") != string::npos);
            fs::remove(dir.file(registry));
            dir.write(registry, "[]");
            check(registry + " invalid revoke is Failed", !revoke(&how) && how == Stored::Failed && dir.raw(registry) == "[]");
            dir.write(registry, "{}");
            check(registry + " absent revoke is NotFound", !revoke(&how) && how == Stored::NotFound && lastRegistryProblem().empty());
            string tok = share ? mintShare(d, {}, 600) : mintAgent(d, id);
            if (share) id = sha::sha256Hex(tok).substr(0, 12);
            string before = dir.raw(registry);
            {
                FailWrite fail(1);
                check(registry + " unsaved revoke is Failed", !revoke(&how) && how == Stored::Failed &&
                      lastRegistryProblem().find("cannot be written") != string::npos && dir.raw(registry) == before);
            }
            check(registry + " successful revoke is Ok", !tok.empty() && revoke(&how) && how == Stored::Ok &&
                  lastRegistryProblem().empty() && dir.read(registry).empty());
            check(registry + " repeated revoke is NotFound", !revoke(&how) && how == Stored::NotFound);
        }
        {
            TempDir dir;
            string d = dir.data();
            dir.write("shares", "not json");
            check("bad shares refuse mint", mintShare(d, {}, 600).empty());
            check("bad shares refuse revoke and list", !revokeShare(d, "abcdef") && listShares(d).empty());
            check("bad shares left untouched", dir.raw("shares") == "not json");
        }
        {
            TempDir dir(true);
            string d = dir.data(), old = mintShare(d, {}, 600), hash = sha::sha256Hex(old);
            Start start(5);
            vector<vector<string>> minted(4);
            atomic<int> errors{0};
            vector<thread> threads;
            for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] {
                start.wait();
                try {
                    for (int j = 0; j < 20; ++j) {
                        string t = mintShare(d, {}, 600);
                        if (t.empty()) ++errors;
                        minted[i].push_back(sha::sha256Hex(t));
                    }
                } catch (...) { ++errors; }
            });
            threads.emplace_back([&] {
                start.wait();
                try { for (int j = 0; j < 80; ++j) revokeShare(d, hash); }
                catch (...) { ++errors; }
            });
            for (auto& t : threads) t.join();
            Json shares = dir.read("shares");
            bool present = shares.is_object() && !shares.contains(hash);
            for (auto& batch : minted) for (auto& h : batch) present = present && shares.contains(h);
            check("share mint and revoke cannot resurrect or lose shares", !old.empty() && errors == 0 && present && shares.size() == 80);
        }
        {
            TempDir dir(true);
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            string s = mintSession(d, "alice"), ops = dir.raw("operators");
            error_code ec;
            fs::remove(dir.file("operators"), ec);
            bool kept = !verifyOperator(d, s) && dir.read("sessions").contains(sha::sha256Hex(s));
            dir.write("operators", ops);
            auto op = verifyOperator(d, s);
            check("a missing operators.json prunes no live session", kept && op && op->name == "alice");
        }
        // Registry reads during concurrent saves.
        {
            TempDir dir(true);
            string d = dir.data(), alice = mintOperator(d, "alice", "admin", {});
            string session = mintSession(d, "alice");
            mintOperator(d, "bob", "viewer", {});
            mintOperator(d, "carol", "viewer", {});
            atomic<bool> stop{false};
            atomic<int> reads{0}, writes{0}, refusals{0};
            Start start(5);
            vector<thread> workers;
            workers.emplace_back([&] {
                start.wait();
                bool scoped = false;
                try {
                    while (!stop) {
                        if (renewOperator(d, "carol").empty()) ++refusals;
                        else ++writes;
                        vector<string> scope = scoped ? vector<string>{"app:one"} : vector<string>{};
                        scoped = !scoped;
                        if (setOperatorScope(d, "bob", scope) != Stored::Ok) ++refusals;
                        else ++writes;
                    }
                } catch (...) { ++refusals; }
            });
            workers.emplace_back([&] {
                start.wait();
                try {
                    while (!stop) {
                        string s = mintSession(d, "bob");
                        if (s.empty()) ++refusals;
                        else {
                            ++writes;
                            if (!revokeSession(d, s)) ++refusals;
                            else ++writes;
                        }
                    }
                } catch (...) { ++refusals; }
            });
            for (int i = 0; i < 2; ++i) workers.emplace_back([&] {
                start.wait();
                try {
                    while (!stop) {
                        bool unreadable = false, unknown = false;
                        auto op = verifyOperator(d, alice, &unreadable);
                        ++reads;
                        if (unreadable || !op || op->name != "alice") ++refusals;
                        op = verifyOperator(d, session, &unreadable);
                        ++reads;
                        if (unreadable || !op || op->name != "alice") ++refusals;
                        op = operatorNamed(d, "alice", &unknown);
                        ++reads;
                        if (unknown || !op || op->name != "alice") ++refusals;
                        Json ops = listOperators(d, &unreadable);
                        ++reads;
                        bool found = false;
                        for (auto& e : ops) if (jsafe::str(e, "name") == "alice") found = true;
                        if (unreadable || !found) ++refusals;
                        bool enabled = operatorsEnabled(d);
                        ++reads;
                        if (!enabled) ++refusals;
                    }
                } catch (...) { ++refusals; }
            });
            start.wait();
            this_thread::sleep_for(chrono::seconds(2));
            stop = true;
            for (auto& worker : workers) worker.join();
            check("concurrent reads refuse nothing", refusals == 0 && reads > 0 && writes > 0);
            cout << "concurrent reads: " << reads << " reads, " << writes << " writes, " << refusals << " refusals" << endl;
            bool unreadable = false;
            dir.write("sessions", "[]");
            auto op = verifyOperator(d, session, &unreadable);
            check("non-object sessions are unreadable, never empty", !op && unreadable);
            dir.write("operators", "[]");
            unreadable = false;
            op = verifyOperator(d, alice, &unreadable);
            check("non-object operators are unreadable, never empty", !op && unreadable);
            unreadable = false;
            Json ops = listOperators(d, &unreadable);
            check("non-object operator list reports unreadable", ops.empty() && unreadable && operatorsEnabled(d));
            unreadable = false;
            op = operatorByOidc(d, origin.iss, origin.sub, &unreadable);
            check("non-object OIDC operator registry reports unreadable", !op && unreadable);
        }
        {
            TempDir dir(true);
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            bindOperatorOidc(d, "alice", origin.iss, origin.sub);
            string bob = mintOperator(d, "bob", "viewer", {});
            string carol = mintOperator(d, "carol", "viewer", {});
            vector<string> legacy;
            Json oldSessions = dir.read("sessions");
            for (int i = 0; i < 20; ++i) {
                string s = "os-" + secret::mint();
                legacy.push_back(s);
                oldSessions[sha::sha256Hex(s)] = {{"name", "bob"},
                    {"created", getTimestampString("%Y-%m-%dT%H:%M:%S")}, {"expires", 0}};
            }
            dir.write("sessions", oldSessions.dump());
            atomic<bool> stop{false};
            atomic<int> busy{0}, errors{0}, minted{0};
            vector<string> bobSessions, bobCodes;
            auto status = [&](Stored how) {
                if (how == Stored::Busy) ++busy;
                else if (how == Stored::Failed) ++errors;
            };
            vector<thread> workers;
            Start start(8);
            for (int i = 0; i < 4; ++i) workers.emplace_back([&] {
                start.wait();
                string older;
                int iteration = 0;
                try {
                    while (!stop) {
                        Stored how;
                        string s = mintOidcSession(d, origin, nullptr, &how);
                        status(how);
                        if (!s.empty()) {
                            ++minted;
                            string c = mintOwnLoginCode(d, "alice", 600, s, &how);
                            status(how);
                            if (!c.empty()) {
                                string name;
                                loginWithCode(d, c, "os-" + secret::mint(), name, &how);
                                status(how);
                            }
                            if (++iteration % 3 == 0) verifyOperator(d, older);
                            older = s;
                        }
                        this_thread::sleep_for(chrono::milliseconds(1));
                    }
                } catch (...) { ++errors; }
            });
            workers.emplace_back([&] {
                start.wait();
                try {
                    while (!stop) {
                        Stored how;
                        string s = sessionForCredential(d, bob, nullptr, &how);
                        status(how);
                        if (how == Stored::NotFound) ++errors;
                        if (!s.empty()) bobSessions.push_back(s);
                        string c = mintOwnLoginCode(d, "bob", 600, bob, &how);
                        status(how);
                        if (how == Stored::NotFound) ++errors;
                        if (!c.empty()) bobCodes.push_back(c);
                        this_thread::sleep_for(chrono::milliseconds(3));
                    }
                } catch (...) { ++errors; }
            });
            workers.emplace_back([&] {
                start.wait();
                try {
                    while (!stop) {
                        Stored how;
                        string s = sessionForCredential(d, bob, nullptr, &how);
                        status(how);
                        if (s.empty() || !revokeSession(d, s)) ++errors;
                        s = sessionForCredential(d, carol, nullptr, &how);
                        status(how);
                        string c = mintOwnLoginCode(d, "carol", 600, carol, &how);
                        status(how);
                        if (s.empty() || c.empty()) ++errors;
                        if (revokeSessionsOf(d, "carol") != 1) ++errors;
                        if (revokeLoginCodesOf(d, "carol") != 1) ++errors;
                        c = mintPairCode(d, "app", 600, &how);
                        status(how);
                        auto pair = redeemCode(d, c, &how);
                        status(how);
                        if (c.empty() || !pair || pair->first != "pair" || pair->second != "app") ++errors;
                        this_thread::sleep_for(chrono::milliseconds(3));
                    }
                } catch (...) { ++errors; }
            });
            workers.emplace_back([&] {
                start.wait();
                try {
                    for (auto& s : legacy) {
                        auto op = verifyOperator(d, s);
                        if (!op || op->name != "bob") ++errors;
                        this_thread::sleep_for(chrono::milliseconds(3));
                    }
                } catch (...) { ++errors; }
            });
            int cycles = 0;
            bool absent = true;
            string firstFailure;
            auto credentialsGone = [&] {
                string why;
                if (!noCredentials(dir, "alice", &why)) {
                    absent = false;
                    if (firstFailure.empty()) firstFailure = std::move(why);
                }
            };
            start.wait();
            auto until = chrono::steady_clock::now() + kStressTime;
            while (chrono::steady_clock::now() < until) {
                Stored how = unbindOperatorOidc(d, "alice");
                status(how);
                if (how == Stored::Ok) {
                    ++cycles;
                    credentialsGone();
                    this_thread::sleep_for(chrono::milliseconds(3));
                    credentialsGone();
                    status(bindOperatorOidc(d, "alice", origin.iss, origin.sub));
                } else if (how == Stored::NotFound) ++errors;
                this_thread::sleep_for(chrono::milliseconds(3));
            }
            stop = true;
            for (auto& t : workers) t.join();
            check("stress unbind leaves no old credentials", absent && errors == 0 && cycles > 0 && minted > 0);
            check("stress has no Busy results", busy == 0);
            Json sessions = dir.read("sessions"), codes = dir.read("codes");
            bool extended = true;
            for (auto& s : legacy) {
                auto op = verifyOperator(d, s);
                extended = extended && jsafe::i64(sessions[sha::sha256Hex(s)], "expires") > 0 && op && op->name == "bob";
            }
            check("stress extends every legacy bob session", extended);
            bool bobKept = !bobSessions.empty() && !bobCodes.empty() && sessions.is_object() && codes.is_object();
            for (auto& s : bobSessions) bobKept = bobKept && sessions.contains(sha::sha256Hex(s)) && verifyOperator(d, s).has_value();
            for (auto& c : bobCodes) bobKept = bobKept && codes.contains(c);
            check("stress preserves every bob session and code", bobKept);
            auto last = bobCodes.empty() ? nullopt : redeemCode(d, bobCodes.back());
            check("stress last bob code redeems", last && last->first == "login" && last->second == "bob");
            check("stress registries parse as objects", dir.read("operators").is_object() &&
                  dir.read("sessions").is_object() && dir.read("codes").is_object());
            cout << "stress: " << cycles << " unbind cycles, " << minted << " worker mints, " << busy
                 << " busy, " << errors << " errors, " << bobSessions.size() << " bob sessions, " << bobCodes.size() << " bob codes";
            if (!firstFailure.empty()) cout << "; first failure: " << firstFailure;
            cout << endl;
        }
    } catch (const exception&) { check("selftest completed without exception", false); }
    cout << "token-selftest: " << checks - fails << " passed, " << fails << " failed";
    if (skips) cout << ", " << skips << " skipped";
    cout << endl;
    return fails ? 1 : 0;
}
} // namespace token
