#include "Token.h"
#include "Serve.h"
#include "OAuth.h"
#include "LogThrottle.h"
#include "Sha.h"
#include "ServeInternal.h"
#include "common/JsonSafe.h"
#include "common/Proto.h"
#include "common/FileUtil.h"
#include "common/Secret.h"

#include <atomic>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <ctime>
#include <fstream>
#include <iostream>
#include <memory>
#include <limits>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>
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
    explicit TempDir(bool layout = true) {
        auto stamp = chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            auto dir = fs::temp_directory_path() / ("token-selftest-" + to_string(stamp) + '-' + to_string(attempt));
            if (fs::create_directory(dir)) { path = std::move(dir); break; }
        }
        if (path.empty()) throw runtime_error("temp directory");
        if (layout) { fs::create_directory(path / "config"); fs::create_directory(path / "state"); }
    }
    ~TempDir() { error_code ec; fs::remove_all(path, ec); token::forgetDirectorySyncsForTest(); }
    string data() const { return path.string(); }
    fs::path file(const string& name) const {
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

struct DirectorySync {
    int error = EIO, calls = 0;
    function<bool(const fs::path&)> previous = std::move(fileutil::detail::directorySyncForTest);
    explicit DirectorySync(const fs::path& directory = {}) {
        fileutil::detail::directorySyncForTest = [this, directory](const fs::path& p) {
            if (!directory.empty() && p != directory) return true;
            ++calls;
            errno = error;
            return error == 0;
        };
    }
    ~DirectorySync() { fileutil::detail::directorySyncForTest = std::move(previous); }
};

struct SecretReads {
    int calls = 0;
    function<void()> previous = std::move(fileutil::detail::readSecretFileForTest);
    SecretReads() { fileutil::detail::readSecretFileForTest = [this] { ++calls; }; }
    ~SecretReads() { fileutil::detail::readSecretFileForTest = std::move(previous); }
};

struct RosterClock {
    chrono::steady_clock::time_point now{};
    RosterClock() { token::setRosterClockForTest([this] { return now; }); }
    ~RosterClock() { token::setRosterClockForTest({}); }
    void advance(int seconds) { now += chrono::seconds(seconds); }
};

struct SaveSpy {
    using Save = pair<string, token::Durability>;
    vector<Save> saves;
    vector<string> bytes;
    SaveSpy() {
        token::setRegistrySaveForTest([this](const fs::path& path, token::Durability durability) {
            saves.emplace_back(path.parent_path().filename().string() + "/" + path.filename().string(), durability);
            string data;
            if (fileutil::readSecretFile(path, 64 * 1024 * 1024, data) != fileutil::ReadResult::Ok)
                throw runtime_error("cannot read saved registry");
            bytes.push_back(std::move(data));
        });
    }
    ~SaveSpy() { token::setRegistrySaveForTest({}); }
};

// Exercise the mounted route without a listener or a socket.
struct CodeRoute : httplib::Server {
    httpauth::CookieNames oldNames = serveimpl::g_cookieNames;
    bool oldPublic = serveimpl::g_publicUrlSet;
    explicit CodeRoute(const fs::path& dataDir, bool secure = false, bool open = false) {
        serveimpl::g_cookieNames = httpauth::cookieNamesFor(secure ? "https://localhost" : "");
        serveimpl::g_publicUrlSet = secure;
        httpauth::RouteRecorder routes(*this);
        serveimpl::ServeOptions opt;
        opt.open = open;
        if (secure) opt.publicUrl = "https://localhost";
        serveimpl::mountRoutes(*this, routes, opt, dataDir);
    }
    ~CodeRoute() {
        serveimpl::g_cookieNames = oldNames;
        serveimpl::g_publicUrlSet = oldPublic;
    }
    string request(const string& path, const string& cookie = "", const string& body = "{}",
                   const string& type = "application/json", const string& method = "POST", const string& bearer = "",
                   const string& host = "localhost") {
        string request = method + " " + path + " HTTP/1.1\r\nHost: " + host + "\r\nOrigin: http://localhost\r\n"
                         + (bearer.empty() ? "" : "Authorization: Bearer " + bearer + "\r\n") +
                         "Cookie: " + cookie + "\r\nContent-Type: " + type + "\r\nContent-Length: " + to_string(body.size()) +
                         "\r\nConnection: close\r\n\r\n" + body;
        httplib::detail::BufferStream stream;
        stream.write(request.data(), request.size());
        bool closed = false;
        if (!process_request(stream, "127.0.0.1", 12345, "127.0.0.1", 80, true, closed, {}))
            throw runtime_error("registry route request");
        return stream.get_buffer().substr(request.size());
    }
    string login(const string& code) {
        string body = Json({{"code", code}}).dump();
        string request = "POST /api/login/code HTTP/1.1\r\nHost: localhost\r\n"
                         "Content-Type: application/json\r\nContent-Length: " + to_string(body.size()) +
                         "\r\nConnection: close\r\n\r\n" + body;
        httplib::detail::BufferStream stream;
        stream.write(request.data(), request.size());
        bool closed = false;
        if (!process_request(stream, "127.0.0.1", 12345, "127.0.0.1", 80, true, closed, {}))
            throw runtime_error("code route request");
        return stream.get_buffer().substr(request.size());
    }
};

struct CaptureOutput {
    ostringstream text;
    streambuf* old = cout.rdbuf(text.rdbuf());
    ~CaptureOutput() { cout.rdbuf(old); }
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

struct OpenAllowed {
    inline static bool current = false;
    bool previous = current;
    explicit OpenAllowed(bool on = true) { current = on; token::setOpenAllowed(on); }
    ~OpenAllowed() { current = previous; token::setOpenAllowed(previous); }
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
    {
        TempDir dir;
        string session;
        bool denied = false;
        check("process starts with sign-in required", signInRequired(dir.data()));
        string op = mintOperator(dir.data(), "anonymous", "admin", {}, nullptr, "", &session, &denied);
        check("anonymous creator denied by default", op.empty() && session.empty() && denied &&
              !fs::exists(dir.file("operators")));
        {
            OpenAllowed open;
            op = mintOperator(dir.data(), "anonymous", "admin", {}, nullptr, "", &session, &denied);
            check("anonymous creator allowed in open mode", !op.empty() && !session.empty() && !denied);
            check("last revoke reopens only in open mode", revokeOperator(dir.data(), "anonymous") == Stored::Ok &&
                  !signInRequired(dir.data()));
        }
        check("last revoked operator stays closed by default", signInRequired(dir.data()));
    }
    try {
        auto statusIs = [](const string& reply, int status) {
            return reply.rfind("HTTP/1.1 " + to_string(status) + " ", 0) == 0;
        };
        auto noCookie = [](const string& reply) { return reply.find("Set-Cookie:") == string::npos; };
        auto replyBody = [](const string& reply) { return jsafe::parse(reply.substr(reply.find("\r\n\r\n") + 4)); };
        for (bool open : {false, true}) {
            OpenAllowed allowed(open);
            TempDir dir;
            CodeRoute route(dir.path, false, open);
            bool previous = !open;
            auto state = [&](const string& name, Operators expected, int reads, const string& transition) {
                string label = string(open ? "open " : "closed ") + name;
                {
                    SecretReads count;
                    check(label + " operators state", operatorsState(dir.data()) == expected);
                    check(label + " state reads", count.calls == reads);
                }
                for (const string host : {"localhost", "unrecognised.invalid"}) {
                    SecretReads count;
                    string reply = route.request("/api/login/options", "", "", "application/json", "GET", "", host);
                    int expectedReads = reads;
                    if (open && host != "localhost" && expected != Operators::None) expectedReads += reads;
                    check(label + " login options reads " + host, count.calls == expectedReads);
                    if (open && expected == Operators::None && host != "localhost") {
                        check(label + " login options refuse unknown Host", statusIs(reply, 421));
                        continue;
                    }
                    string body = reply.substr(reply.find("\r\n\r\n") + 4);
                    check(label + " exact login options " + host, statusIs(reply, 200) && body ==
                          (expected == Operators::None && !open ? R"({"oidc":false,"operators":false})"
                                                               : R"({"oidc":false})"));
                }
                Operators operators;
                bool required = signInRequired(dir.data(), &operators);
                check(label + " sign-in required", required == (!open || expected != Operators::None));
                check(label + " sign-in reason", operators == (open ? expected : Operators::None));
                check(label + " transition", serveimpl::signInTransitionText(previous, required, operators == Operators::Unreadable) ==
                      (open ? transition : ""));
                previous = required;
            };
            const string created = "the first operator was created: a sign-in is required from now on";
            const string unreadable = "the operator registry cannot be read: a sign-in is required from now on";
            const string reopened = "no operator is registered and serve runs with --open: no sign-in from now on, anyone who can reach this port is admin";
            state("never existed", Operators::None, 0, "");
            dir.write("operators", "{}");
            state("empty", Operators::None, 1, "");
            dir.write("operators", R"({"alice":{}})");
            state("registered", Operators::Some, 1, created);
            state("still registered", Operators::Some, 1, "");
            fs::remove(dir.file("operators"));
            state("gone after seen", Operators::Unreadable, 0, "");
            dir.write("operators", "{}");
            state("empty after seen", Operators::None, 1, reopened);
            fs::remove(dir.file("operators"));
            state("gone after empty", Operators::Unreadable, 0, unreadable);
            dir.write("operators", "{}");
            state("empty again", Operators::None, 1, reopened);
            dir.write("operators", "{unreadable");
            state("unreadable", Operators::Unreadable, 1, unreadable);
            state("still unreadable", Operators::Unreadable, 1, "");
        }
        {
            OpenAllowed open;
            TempDir dir;
            CodeRoute route(dir.path, false, true);
            dir.write("operators", R"({"alice":{"role":"admin"}})");
            {
                SecretReads count;
                string reply = route.request("/api/login/options", "", "", "application/json", "GET");
                check("open login options without other requests", statusIs(reply, 200) &&
                      replyBody(reply) == Json({{"oidc", false}}));
                check("open login options reads once", count.calls == 1);
            }
            fs::remove(dir.file("operators"));
            check("login options remembers operators after removal", signInRequired(dir.data()));
        }
        // Each stored shape is read through every credential, without a listener.
        for (const auto& [stored, invalid, grouped, bare, other] : vector<tuple<string, bool, bool, bool, bool>>{
                {"", false, true, true, true}, {"[]", false, true, true, true},
                {R"(["east"])", false, true, false, false},
                {R"(["app:scope-bare"])", false, false, true, false},
                {R"(["east","app:scope-bare"])", false, true, true, false},
                {R"([null,42,"east",{},true,"app:scope-bare"])", false, true, true, false},
                {R"([""])", false, false, false, false},
                {R"(["all"])", false, true, true, true}, {R"(["*"])", false, true, true, true},
                {R"("east")", true, false, false, false}, {"42", true, false, false, false},
                {"{}", true, false, false, false}, {"null", true, false, false, false},
                {"true", true, false, false, false}, {"false", true, false, false, false},
                {"[null]", true, false, false, false}, {"[42]", true, false, false, false},
                {"[{}]", true, false, false, false}, {"[true]", true, false, false, false},
                {"[[]]", true, false, false, false}, {"[null,42,{},true,[]]", true, false, false, false}}) {
            TempDir dir;
            string d = dir.data(), label = "stored scope " + (stored.empty() ? "missing" : stored);
            string tok = mintOperator(d, "scope-alice", "admin", {});
            string session = mintSession(d, "scope-alice"), share = mintShare(d, {}, 600);
            string hash = sha::sha256Hex(share), access = "oa-" + secret::mint();
            Json ops = dir.read("operators"), shares = dir.read("shares");
            if (!stored.empty()) {
                ops["scope-alice"]["scope"] = Json::parse(stored);
                shares[hash]["scope"] = Json::parse(stored);
            }
            dir.write("operators", ops.dump());
            dir.write("shares", shares.dump());
            int64_t now = (int64_t)time(nullptr);
            Json grant = {{"operator", "scope-alice"}, {"operatorId", ops["scope-alice"]["id"]},
                          {"client", "client"}, {"clientName", "scope-test"}, {"access", "read"},
                          {"created", now}, {"lastUsed", now},
                          {"accessTokens", {{sha::sha256Hex(access), {{"expires", now + 600}}}}},
                          {"refreshTokens", Json::object()}};
            dir.write("oauth", Json({{"clients", {{"client", {{"created", now}}}}},
                                     {"grants", {{"grant", grant}}}}).dump());
            vector<optional<Operator>> callers;
            Json listed, links;
            string log;
            {
                CaptureError err;
                CaptureOutput out;
                for (int repeat = 0; repeat < 2; ++repeat) {
                    callers = {verifyOperator(d, tok), verifyOperator(d, session),
                               oauth::verifyAccess(d, access), verifyOperator(d, share)};
                    listed = listOperators(d);
                    links = listShares(d);
                }
                log = err.text.str() + out.text.str();
            }
            for (size_t i = 0; i < callers.size(); ++i) {
                const auto& op = callers[i];
                check(label + " credential " + to_string(i), op && op->scopeInvalid == invalid &&
                      inScope(*op, "scope-grouped", "east") == grouped &&
                      inScope(*op, "scope-bare", "") == bare &&
                      inScope(*op, "scope-other", "west") == other &&
                      inScope(*op, "scope-other", "") == other &&
                      op->role == (i < 2 ? "admin" : "viewer"));
            }
            for (const auto& list : {listed, links})
                check(label + " list flag", list.size() == 1 && list[0].contains("scopeInvalid") == invalid &&
                      (!invalid || list[0]["scopeInvalid"] == true));
            for (const auto& [who, advice] : vector<pair<string, string>>{
                    {"operator 'scope-alice'", "set it again in the settings"},
                    {"share link '" + hash.substr(0, 12) + "'", "revoke the link and make a new one"}}) {
                string line = who + ": the stored scope is not valid, no app is shown to them; " + advice;
                check(label + " diagnostic " + who, invalid
                      ? log.find(line) != string::npos && log.find(line) == log.rfind(line)
                      : log.find("the stored scope is not valid") == string::npos);
            }
            if (invalid) {
                int rc;
                string text;
                {
                    CaptureOutput out;
                    rc = cmdToken({"list", "--data", d});
                    text = out.text.str();
                }
                check(label + " command list", rc == 0 &&
                      text.find("scope-alice  admin  scope=invalid - no apps") != string::npos);
            }
            setGroup(d, "scope-grouped", "east");
            setGroup(d, "scope-other", "west");
            struct Apps {
                Apps() {
                    lock_guard<mutex> lock(serveimpl::g_appsMutex);
                    for (const string id : {"scope-grouped", "scope-bare", "scope-other"}) serveimpl::g_apps[id];
                }
                ~Apps() {
                    lock_guard<mutex> lock(serveimpl::g_appsMutex);
                    for (const string id : {"scope-grouped", "scope-bare", "scope-other"}) serveimpl::g_apps.erase(id);
                }
            } apps;
            CodeRoute route(dir.path);
            set<string> expected;
            if (grouped) expected.insert("scope-grouped");
            if (bare) expected.insert("scope-bare");
            if (other) expected.insert("scope-other");
            auto ids = [](const Json& list) {
                set<string> out;
                if (list.is_array()) for (const auto& app : list) out.insert(jsafe::str(app, "id"));
                return out;
            };
            for (const string cookie : {"abtoken=" + tok, "abtoken=" + session, "abshare=" + share}) {
                string reply = route.request("/api/apps", cookie, "", "application/json", "GET");
                check(label + " /api/apps " + cookie.substr(0, 7), statusIs(reply, 200) &&
                      replyBody(reply).is_array() && ids(replyBody(reply)) == expected);
            }
            check(label + " AI token stays off dashboard", statusIs(route.request("/api/apps", "", "",
                  "application/json", "GET", access), 401));
            string call = Json({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                                {"params", {{"name", "list_apps"}, {"arguments", Json::object()}}}}).dump();
            string reply = route.request("/mcp", "", call, "application/json", "POST", access);
            Json result = replyBody(reply);
            Json mcpApps = result.contains("result")
                ? jsafe::parse(result["result"]["content"][0].value("text", "")) : Json();
            check(label + " AI /mcp list_apps", statusIs(reply, 200) && mcpApps.is_array() && ids(mcpApps) == expected);
            check(label + " admin settings stay reachable", statusIs(route.request("/api/admin/operators",
                  "abtoken=" + session, "", "application/json", "GET"), 200));
            if (invalid) {
                check(label + " tenant edit denied", statusIs(route.request("/api/tenant/description",
                      "abtoken=" + session, R"({"text":"changed"})"), 403));
                fs::rename(dir.file("apps"), dir.path / "saved-apps");
                bool unreadable = false;
                check(label + " no group lookup for invalid scope", !serveimpl::opSeesApp(callers[0], d,
                      "scope-grouped", &unreadable) && !unreadable);
                fs::rename(dir.path / "saved-apps", dir.file("apps"));
                check(label + " repair live operator scope", setOperatorScope(d, "scope-alice", {"east"}) == Stored::Ok);
                for (const auto& fixed : {verifyOperator(d, tok), verifyOperator(d, session), oauth::verifyAccess(d, access)})
                    check(label + " existing credential sees repair", fixed && !fixed->scopeInvalid &&
                          inScope(*fixed, "scope-grouped", "east") && !inScope(*fixed, "scope-bare", ""));
                // Restore the bad value before replacing this operator from their own session.
                dir.write("operators", ops.dump());
                shares[hash]["scope"] = Json::array({"app:scope-bare"});
                dir.write("shares", shares.dump());
                auto fixedShare = verifyOperator(d, share);
                string visible = route.request("/api/apps", "abshare=" + share, "", "application/json", "GET");
                check(label + " corrected share scope", fixedShare && !fixedShare->scopeInvalid &&
                      inScope(*fixedShare, "scope-bare", "") && !inScope(*fixedShare, "scope-grouped", "east") &&
                      !listShares(d)[0].contains("scopeInvalid") && statusIs(visible, 200) &&
                      ids(replyBody(visible)) == set<string>{"scope-bare"});
            }
            string nextSession;
            bool denied = false;
            tok = mintOperator(d, "scope-alice", "admin", {}, nullptr, session, &nextSession, &denied);
            Json replaced = dir.read("operators")["scope-alice"];
            auto op = verifyOperator(d, nextSession);
            check(label + " own replacement preserves stored scope", !tok.empty() && !denied && op &&
                  op->scopeInvalid == invalid && replaced.contains("scope") == !stored.empty() &&
                  (stored.empty() || replaced["scope"] == Json::parse(stored)));
            if (invalid) {
                for (const string scope : {"app:scope-bare", ""}) {
                    string repair = route.request("/api/admin/operator/scope", "abtoken=" + nextSession,
                                                  Json({{"name", "scope-alice"}, {"scope", scope}}).dump());
                    auto fixed = verifyOperator(d, tok), fixedSession = verifyOperator(d, nextSession);
                    string visible = route.request("/api/apps", "abtoken=" + nextSession, "", "application/json", "GET");
                    set<string> want = scope.empty() ? set<string>{"scope-grouped", "scope-bare", "scope-other"}
                                                    : set<string>{"scope-bare"};
                    check(label + " settings repairs to " + scope, statusIs(repair, 200) && fixed && fixedSession &&
                          !fixed->scopeInvalid && !fixedSession->scopeInvalid && inScope(*fixed, "scope-bare", "") &&
                          !listOperators(d)[0].contains("scopeInvalid") && statusIs(visible, 200) && ids(replyBody(visible)) == want);
                }
            }
        }
#ifndef _WIN32
        for (const string kind : {"share", "agent", "operator", "disconnect", "agent command", "operator command",
                                  "oauth command", "unbind command", "session", "sessions", "codes"}) {
            TempDir dir;
            string d = dir.data();
            mintOperator(d, "admin", "admin", {});
            string admin = mintSession(d, "admin");
            mintOperator(d, "target", "viewer", {});
            bindOperatorOidc(d, "target", origin.iss, origin.sub);
            string session = mintSession(d, "target"), share = mintShare(d, {}, 600);
            mintLoginCodeUnchecked(d, "target", 600);
            mintAgent(d, "app");
            auto owner = operatorNamed(d, "target");
            int64_t now = (int64_t)time(nullptr);
            Json grant = {{"operator", "target"}, {"operatorId", owner->id}, {"client", "client"},
                          {"created", now}, {"lastUsed", now}, {"accessTokens", Json::object()},
                          {"refreshTokens", {{"test", {{"expires", now + 600}}}}}};
            dir.write("oauth", Json({{"clients", {{"client", {{"created", now}}}}},
                                     {"grants", {{"grant", grant}}}}).dump());
            CodeRoute route(dir.path);
            bool state = kind == "disconnect" || kind == "oauth command" || kind == "session" ||
                         kind == "sessions" || kind == "codes";
            DirectorySync sync(dir.path / (state ? "state" : "config"));
            auto end = [&]() {
                if (kind == "session") {
                    Stored how;
                    revokeSession(d, session, NoChange::Flush, &how);
                    return how == Stored::Failed ? 500 : how == Stored::NotFound ? 404 : 200;
                }
                if (kind == "sessions" || kind == "codes") {
                    int n = kind == "sessions" ? revokeSessionsOf(d, "target") : revokeLoginCodesOf(d, "target");
                    return n < 0 ? 500 : n == 0 ? 404 : 200;
                }
                if (kind.find("command") != string::npos) {
                    vector<string> args = kind == "agent command" ? vector<string>{"agent", "revoke", "app"} :
                        kind == "oauth command" ? vector<string>{"oauth", "revoke", "grant"} :
                        vector<string>{"operator", kind == "unbind command" ? "unbind-oidc" : "revoke", "target"};
                    args.insert(args.end(), {"--data", d});
                    CaptureError err;
                    CaptureOutput out;
                    int code = cmdToken(args);
                    if (err.text.str().find("disk did not confirm") != string::npos) return code == 1 ? 500 : 0;
                    return (code == 1 && (err.text.str().find("no ") != string::npos)) ||
                           (kind == "unbind command" && code == 0) ? 404 : 200;
                }
                string path = kind == "disconnect" ? "/api/ai-clients/revoke" : "/api/admin/" + kind + "/revoke";
                string body = Json({{kind == "operator" ? "name" : "id", kind == "operator" ? "target" :
                    kind == "agent" ? "app" : kind == "share" ? sha::sha256Hex(share) : "grant"}}).dump();
                string reply = route.request(path, "abtoken=" + admin, body);
                istringstream response(reply);
                string protocol;
                int status = 0;
                response >> protocol >> status;
                return status;
            };
            check(kind + " removal has an unconfirmed flush", end() == 500);
            forgetDirectorySyncsForTest();
            DirectorySync retry;
            check(kind + " absent after restart flushes once and fails", end() == 500 && retry.calls == 1);
            retry.error = 0;
            retry.calls = 0;
            check(kind + " absent after confirmation flushes its directories", end() == 404 &&
                  retry.calls == (kind == "oauth command" ? 2 : 1));
        }
        {
            TempDir dir;
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            bindOperatorOidc(d, "alice", origin.iss, origin.sub);
            mintSession(d, "alice");
            mintSession(d, "alice");
            string before = dir.raw("operators"), message;
            check("unbind retry starts with a binding, two sessions and no codes", dir.read("operators")["alice"].contains("oidc") &&
                  dir.read("sessions").size() == 2 && dir.read("codes").empty());
            auto unbind = [&] {
                CaptureError err;
                CaptureOutput out;
                int rc = cmdToken({"operator", "unbind-oidc", "alice", "--data", d});
                message = err.text.str();
                return rc;
            };
            DirectorySync sync(dir.path / "state");
            check("unbind removes sessions but keeps the binding after a failed flush", unbind() == 1 &&
                  sync.calls == 1 && dir.read("sessions").empty() && dir.raw("operators") == before &&
                  registryDirectorySyncOwed(dir.file("sessions")) && message.find("disk did not confirm") != string::npos);
            forgetDirectorySyncsForTest();
            check("unbind retry without marks still refuses a failed state flush", unbind() == 1 &&
                  sync.calls == 2 && dir.raw("operators") == before && message.find("disk did not confirm") != string::npos);
            sync.error = 0;
            check("unbind retry succeeds after the state flush is confirmed", unbind() == 0 &&
                  sync.calls == 3 && !dir.read("operators")["alice"].contains("oidc") &&
                  !registryDirectorySyncOwed(dir.file("sessions")));
        }
        for (const string owner : {"removed", "replaced"}) {
            for (const string directory : {"config", "state"}) {
                TempDir dir;
                string d = dir.data();
                mintOperator(d, "alice", "admin", {});
                auto op = operatorNamed(d, "alice");
                int64_t now = (int64_t)time(nullptr);
                Json grant = {{"operator", "alice"}, {"operatorId", op->id}, {"client", "client"},
                              {"created", now}, {"lastUsed", now}, {"accessTokens", Json::object()},
                              {"refreshTokens", {{"test", {{"expires", now + 600}}}}}};
                dir.write("oauth", Json({{"clients", {{"client", {{"created", now}}}}},
                                         {"grants", {{"grant", grant}}}}).dump());
                Json grants;
                check("OAuth grant is listed before its owner is " + owner, oauth::listGrants(d, grants) && grants.size() == 1);
                Json ops = dir.read("operators");
                if (owner == "removed") ops.erase("alice");
                else ops["alice"]["id"] = "replacement";
                dir.write("operators", ops.dump());
                forgetDirectorySyncsForTest();
                check("OAuth grant is omitted after its owner is " + owner, oauth::listGrants(d, grants) && grants.empty());
                DirectorySync sync(dir.path / directory);
                string message;
                auto revoke = [&] {
                    CaptureError err;
                    CaptureOutput out;
                    int rc = cmdToken({"oauth", "revoke", "grant", "--data", d});
                    message = err.text.str();
                    return rc;
                };
                check("OAuth no match with " + owner + " owner reports a failed " + directory + " flush",
                      revoke() == 1 && sync.calls == 1 &&
                      message.find("the disk did not confirm the last change, try again") != string::npos &&
                      message.find("no AI client") == string::npos);
                sync.error = 0;
                check("OAuth no match with " + owner + " owner answers after confirming " + directory,
                      revoke() == 1 && sync.calls == 2 && message.find("no AI client with id 'grant'") != string::npos &&
                      message.find("disk did not confirm") == string::npos);
            }
        }
        for (bool marked : {false, true}) {
            TempDir dir;
            string d = dir.data();
            mintOperator(d, "admin", "admin", {});
            CodeRoute route(dir.path, true);
            DirectorySync sync(dir.path / "state");
            if (marked) syncRegistryDirectoriesAtStartup(d);
            DirectorySync requests;
            for (const string cookie : {"__Host-abtoken=os-unknown", "abtoken=os-unknown"}) {
                string reply = route.request("/api/logout", cookie, "");
                check("unknown logout only checks the mark: " + cookie, statusIs(reply, marked ? 500 : 200) &&
                      (marked ? noCookie(reply) : !noCookie(reply)) && requests.calls == 0);
            }
            string reply = route.request("/oauth/revoke", "", "token=unknown", "application/x-www-form-urlencoded");
            check("unknown OAuth revoke only checks the mark", statusIs(reply, marked ? 503 : 200) && requests.calls == 0);
            check("cookie-free logout never flushes", statusIs(route.request("/api/logout", "", ""), 200) && requests.calls == 0);
            RegistryLock::Gate gate;
            RegistryLock held(gate, dir.path / "sessions.lock");
            check("cookie-free logout needs no session lock", held.state() == Stored::Ok &&
                  statusIs(route.request("/api/logout", "", ""), 200) && requests.calls == 0);
        }
        {
            TempDir dir;
            DirectorySync sync;
            syncRegistryDirectoriesAtStartup(dir.data());
            check("startup flushes both directories and marks failures", sync.calls == 2 &&
                  registryDirectorySyncOwed(dir.file("operators")) && registryDirectorySyncOwed(dir.file("sessions")));
            atomic<bool> stop{true};
            retryOwedDirectoryFlushes(stop);
            check("stopped watcher does not flush", sync.calls == 2);
            stop = false;
            vector<unique_ptr<RegistryLock::Gate>> gates;
            vector<unique_ptr<RegistryLock>> locks;
            for (const string file : {"operators.lock", "sessions.lock", "codes.lock", "apps.lock", "shares.lock", "state/oauth.lock"}) {
                gates.push_back(make_unique<RegistryLock::Gate>());
                locks.push_back(make_unique<RegistryLock>(*gates.back(), dir.path / file));
                check("watcher test holds " + file, locks.back()->state() == Stored::Ok);
            }
            retryOwedDirectoryFlushes(stop);
            check("failed watcher keeps both marks without registry locks", sync.calls == 4 &&
                  registryDirectorySyncOwed(dir.file("operators")) && registryDirectorySyncOwed(dir.file("sessions")));
            sync.error = 0;
            string log;
            {
                CaptureError err;
                CaptureOutput out;
                retryOwedDirectoryFlushes(stop);
                retryOwedDirectoryFlushes(stop);
                log = err.text.str() + out.text.str();
            }
            bool once = true;
            for (const string name : {"config", "state"}) {
                string line = (dir.path / name).string() + ": the disk confirmed the earlier change";
                once = once && log.find(line) != string::npos && log.find(line) == log.rfind(line);
            }
            check("successful watcher clears marks and logs each once", sync.calls == 6 && once &&
                  !registryDirectorySyncOwed(dir.file("operators")) && !registryDirectorySyncOwed(dir.file("sessions")));
            sync.error = EIO;
            syncRegistryDirectoriesAtStartup(dir.data());
            int before = sync.calls;
            fileutil::detail::directorySyncForTest = [&](const fs::path&) {
                ++sync.calls;
                stop = true;
                return true;
            };
            retryOwedDirectoryFlushes(stop);
            check("watcher observes stop between directories", sync.calls == before + 1 &&
                  !registryDirectorySyncOwed(dir.file("operators")) && registryDirectorySyncOwed(dir.file("sessions")));
        }
        {
            TempDir dir(false);
            DirectorySync sync;
            syncRegistryDirectoriesAtStartup(dir.data());
            check("startup does not create or mark missing directories", sync.calls == 0 &&
                  !fs::exists(dir.path / "config") && !fs::exists(dir.path / "state") &&
                  !registryDirectorySyncOwed(dir.file("operators")) && !registryDirectorySyncOwed(dir.file("sessions")));
        }
        {
            TempDir dir;
            DirectorySync sync;
            Stored how;
            check("missing operator registry still confirms revoke and unbind", revokeOperator(dir.data(), "absent") == Stored::Failed &&
                  unbindOperatorOidc(dir.data(), "absent") == Stored::Failed && sync.calls == 2);
            forgetDirectorySyncsForTest();
            dir.write("codes", R"({"expired":{"kind":"login","subject":"other","expires":1}})");
            sync.calls = 0;
            check("ending absent codes also confirms incidental pruning", revokeLoginCodesOf(dir.data(), "absent") == -1 &&
                  sync.calls == 1 && !dir.read("codes").contains("expired"));
            sync.error = 0;
            string log;
            {
                CaptureError err;
                CaptureOutput out;
                revokeSession(dir.data(), "os-absent", NoChange::Flush, &how);
                syncRegistryDirectory(dir.file("sessions"));
                log = err.text.str() + out.text.str();
            }
            string line = (dir.path / "state").string() + ": the disk confirmed the earlier change";
            check("an ending operation logs the confirmation only once", how == Stored::NotFound &&
                  log.find(line) != string::npos && log.find(line) == log.rfind(line));
        }
        {
            TempDir dir;
            DirectorySync sync;
            mintShare(dir.data(), {}, 600);
            auto before = registryDirectorySyncOwed(dir.file("shares"));
            bool nested = false;
            sync.calls = 0;
            fileutil::detail::directorySyncForTest = [&](const fs::path&) {
                ++sync.calls;
                if (nested) { errno = EIO; return false; }
                nested = true;
                mintShare(dir.data(), {}, 600);
                nested = false;
                return true;
            };
            retryOwedDirectoryFlushes(atomic<bool>{false});
            check("watcher cannot clear a failed save made during its flush", sync.calls == 2 &&
                  registryDirectorySyncOwed(dir.file("shares")) > before);
        }
#else
        skips += 22;
        cout << "SKIP restart, anonymous endings, startup and watcher directory flushes (POSIX only)" << endl;
#endif
        for (int error : {0, EIO}) {
            TempDir dir;
            string d = dir.data();
            mintOperator(d, "admin", "admin", {});
            string admin = mintSession(d, "admin");
            CodeRoute route(dir.path, true);
            DirectorySync sync(dir.path / "config");
            sync.error = error;
            string reply = route.request("/api/admin/operator/new", "__Host-abtoken=" + admin + "; abtoken=os-unknown",
                                         R"({"name":"admin","role":"admin"})");
            Json body = replyBody(reply);
#ifdef _WIN32
            if (error) { ++skips; cout << "SKIP new token directory flush warning (POSIX only)" << endl; }
            bool warning = false;
#else
            bool warning = error != 0;
#endif
            check("new operator warning matches its save and token works", statusIs(reply, 200) &&
                  (warning ? jsafe::str(body, "warning") == newTokenWarning : !body.contains("warning")) &&
                  verifyOperator(d, jsafe::str(body, "token")).has_value());
            for (const vector<string> command : {vector<string>{"operator", "new", "target", "--role", "viewer"},
                                                vector<string>{"agent", "new", "app"}, vector<string>{"renew", "target"}}) {
                vector<string> args = command;
                args.insert(args.end(), {"--data", d});
                string out, err;
                int code;
                {
                    CaptureError errors;
                    CaptureOutput output;
                    code = cmdToken(args);
                    err = errors.text.str(); out = output.text.str();
                }
                string line = string("warning: ") + newTokenWarning + '\n';
                auto at = out.find("\n\n  ");
                string tok = at == string::npos ? "" : out.substr(at + 4, out.find('\n', at + 4) - at - 4);
                check(command[0] + " command warning and usable stdout token", code == 0 && !tok.empty() &&
                      (warning ? err.find(line) != string::npos && err.find(line) == err.rfind(line)
                               : err.find(line) == string::npos) && out.find(newTokenWarning) == string::npos &&
                      (command[0] == "agent" ? verify(d, "app", tok) : verifyOperator(d, tok).has_value()));
            }
#ifdef _WIN32
            check("Windows warning hook is never called", sync.calls == 0);
#endif
        }
        for (const string kind : {"logout", "share", "agent", "operator", "oauth", "disconnect"}) {
            for (const string fault : {"lock", "write", "unreadable", "read-only", "directory sync"}) {
#ifdef _WIN32
                if (fault == "read-only" || fault == "directory sync") {
                    ++skips;
                    cout << "SKIP " << kind << " " << fault << " (POSIX only)" << endl;
                    continue;
                }
#else
                if (fault == "read-only" && ::geteuid() == 0) {
                    ++skips;
                    cout << "SKIP " << kind << " read-only (root ignores permissions)" << endl;
                    continue;
                }
#endif
                TempDir dir;
                string d = dir.data();
                mintOperator(d, "admin", "admin", {});
                mintOperator(d, "target", "viewer", {});
                string admin = mintSession(d, "admin"), session = mintSession(d, "target");
                string share = mintShare(d, {}, 600), agent = mintAgent(d, "app");
                auto owner = operatorNamed(d, "target");
                string access = "oa-" + secret::mint(), grant = secret::mint();
                int64_t now = (int64_t)time(nullptr);
                Json g = {{"operator", "target"}, {"operatorId", owner->id}, {"client", "client"},
                          {"clientName", "test"}, {"access", "read"}, {"created", now}, {"lastUsed", now},
                          {"accessTokens", {{sha::sha256Hex(access), {{"expires", now + 600}}}}},
                          {"refreshTokens", {{"test", {{"expires", now + 600}}}}}};
                dir.write("oauth", Json({{"clients", {{"client", {{"created", now}}}}},
                                         {"grants", {{grant, g}}}}).dump());
                CodeRoute route(dir.path);
                string path = kind == "logout" ? "/api/logout" : kind == "oauth" ? "/oauth/revoke" :
                              kind == "disconnect" ? "/api/ai-clients/revoke" : "/api/admin/" + kind + "/revoke";
                string cookie = "abtoken=" + (kind == "logout" ? session : admin);
                if (kind == "logout") cookie += "; abshare=" + share;
                string body = kind == "logout" ? "" : kind == "oauth" ? "token=" + access :
                              Json({{kind == "operator" ? "name" : "id", kind == "operator" ? "target" :
                                    kind == "agent" ? "app" : kind == "share" ? sha::sha256Hex(share).substr(0, 12) : grant}}).dump();
                string file = kind == "logout" ? "sessions" : kind == "share" ? "shares" :
                              kind == "agent" ? "apps" : kind == "operator" ? "operators" : "oauth";
                fs::path lockFile = kind == "oauth" || kind == "disconnect" ? dir.path / "state" / "oauth.lock" :
                                    dir.path / (file + ".lock");
                auto revoke = [&] { return route.request(path, cookie, body,
                    kind == "oauth" ? "application/x-www-form-urlencoded" : "application/json"); };
                auto works = [&] {
                    if (kind == "logout" || kind == "operator")
                        return statusIs(route.request("/api/me", "abtoken=" + session, "", "application/json", "GET"), 200);
                    if (kind == "share")
                        return statusIs(route.request("/api/me", "abshare=" + share, "", "application/json", "GET"), 200);
                    if (kind == "agent") return verify(d, "app", agent);
                    return oauth::verifyAccess(d, access).has_value();
                };
                {
                    RegistryLock::Gate gate;
                    RegistryLock ready(gate, lockFile);
                    check(kind + " lock file exists before fault", ready.state() == Stored::Ok);
                }
                string label = kind + " " + fault;
                check(label + " starts live", works());
                string reply;
                if (fault == "lock") {
                    RegistryLock::Gate gate;
                    RegistryLock held(gate, lockFile);
                    check(label + " held with independent gate", held.state() == Stored::Ok);
                    reply = revoke();
                    check(label + " remains live", works());
                } else if (fault == "write") {
                    FailWrite fail(kind == "operator" ? 2 : 1);
                    reply = revoke();
                    if (kind == "agent") check("agent write failure keeps the registry reason", !lastRegistrySyncFailed() &&
                        lastRegistryProblem() == "the app registry cannot be written" &&
                        reply.find("the app registry cannot be written") != string::npos && reply.find(dir.path.string()) == string::npos);
                    check(label + " registry unchanged", kind == "operator" ? operatorNamed(d, "target").has_value() : works());
                } else if (fault == "unreadable") {
                    fs::path saved = dir.file(file).string() + ".saved";
                    fs::rename(dir.file(file), saved);
                    fs::create_directory(dir.file(file));
                    reply = revoke();
                    check(label + " does not replace unreadable file", fs::is_directory(dir.file(file)));
                    fs::remove(dir.file(file));
                    fs::rename(saved, dir.file(file));
                    check(label + " remains live after restoring file", works());
#ifndef _WIN32
                } else if (fault == "read-only") {
                    ReadOnlyDir readOnly(dir.file(file).parent_path());
                    reply = revoke();
                    check(label + " registry unchanged", kind == "operator" ? operatorNamed(d, "target").has_value() : works());
                } else if (fault == "directory sync") {
                    DirectorySync sync(dir.file(file).parent_path());
                    CaptureError log;
                    reply = revoke();
                    string reason = kind == "logout" ? "signed out, but the disk did not confirm it: try again" :
                                    kind == "oauth" || kind == "disconnect"
                                        ? "the connection was ended but the disk did not confirm it, try again"
                                        : "the change was made but the disk did not confirm it, try again";
                    check(label + " reports visible change without confirmation", statusIs(reply, kind == "oauth" ? 503 : 500) &&
                          reply.find(reason) != string::npos && noCookie(reply) && !works());
                    if (kind == "oauth") check(label + " describes the error", jsafe::str(jsafe::parse(
                        reply.substr(reply.find("\r\n\r\n") + 4)), "error_description") == reason);
                    string again = revoke();
                    check(label + " absent entry cannot bypass sync", statusIs(again, kind == "oauth" ? 503 : 500) && noCookie(again));
                    check(label + " logs filename once", log.text.str().find(dir.file(file).string()) != string::npos &&
                          log.text.str().find(dir.file(file).string()) == log.text.str().rfind(dir.file(file).string()));
#endif
                }
                check(label + " failure leaves cookies", statusIs(reply, fault == "lock" || kind == "oauth" ? 503 : 500) && noCookie(reply));
                if (kind == "oauth") check(label + " retry header", reply.find("Retry-After: 5") != string::npos);
                if (kind == "logout" || kind == "oauth" || kind == "disconnect")
                    check(label + " response has no path", reply.find(dir.path.string()) == string::npos);
                if (fault == "directory sync") retryOwedDirectoryFlushes(atomic<bool>{false});
                string retried = revoke();
                check(label + " retry has usual result", statusIs(retried,
                    fault == "directory sync" && kind != "logout" && kind != "oauth" ? 404 : 200));
                if (kind == "logout") check(label + " retry clears both cookies",
                    retried.find("Set-Cookie: abtoken=;") != string::npos && retried.find("Set-Cookie: abshare=;") != string::npos);
                check(label + " retry ends access", !works());
#ifndef _WIN32
                if (kind == "oauth" && fault == "directory sync") {
                    dir.write("oauth", Json({{"clients", {{"client", {{"created", now}}}}},
                                             {"grants", {{grant, g}}}}).dump());
                    CaptureError message;
                    DirectorySync sync;
                    check("OAuth command reports unconfirmed connection end", oauth::cmdOauth(d, {"revoke", grant}) == 1 &&
                          message.text.str().find("the connection was ended but the disk did not confirm it, try again") != string::npos &&
                          message.text.str().find("cannot write") == string::npos);
                    RegistryLock::Gate gate;
                    RegistryLock held(gate, lockFile);
                    check("OAuth update clears the previous sync failure before taking its lock", held.state() == Stored::Ok &&
                          oauth::revokeGrant(d, grant, "test") == Stored::Busy && !lastRegistrySyncFailed());
                }
#endif
            }
        }
        {
            TempDir dir;
            string d = dir.data();
            mintOperator(d, "alice", "viewer", {});
            mintOperator(d, "bob", "viewer", {});
            auto owner = operatorNamed(d, "alice"), other = operatorNamed(d, "bob");
            int64_t now = (int64_t)time(nullptr);
            Json grant = {{"operator", "alice"}, {"operatorId", owner->id}, {"client", "client"},
                          {"created", now}, {"lastUsed", now}, {"accessTokens", Json::object()},
                          {"refreshTokens", {{"test", {{"expires", now + 600}}}}}};
            dir.write("oauth", Json({{"clients", {{"client", {{"created", now}}}}},
                                     {"grants", {{"grant", grant}}}}).dump());
            string before = dir.raw("oauth");
            check("another operator's grant is not found", oauth::revokeGrant(d, "grant", "bob", &*other) == Stored::NotFound &&
                  dir.raw("oauth") == before);
#ifndef _WIN32
            string session = mintSession(d, "alice");
            DirectorySync sync(dir.path / "state");
            Stored how;
            check("session removal leaves an OAuth directory flush owed", !revokeSession(d, session, NoChange::CheckOwed, &how) &&
                  how == Stored::Failed && lastRegistrySyncFailed() && registryDirectorySyncOwed(dir.file("oauth")));
            check("another operator's grant stays not found when the owed flush fails",
                  oauth::revokeGrant(d, "grant", "bob", &*other) == Stored::NotFound && sync.calls == 2 &&
                  lastRegistrySyncFailed() && dir.raw("oauth") == before);
            CodeRoute route(dir.path);
            string reply = route.request("/api/ai-clients/revoke", "abtoken=" + mintSession(d, "bob"), "{\"id\":\"grant\"}");
            check("another operator's grant does not report an ended connection", statusIs(reply, 404) &&
                  reply.find("the connection was ended") == string::npos && sync.calls == 3 && dir.raw("oauth") == before);
            sync.error = 0;
            check("another operator's grant stays unchanged after the owed flush succeeds",
                  oauth::revokeGrant(d, "grant", "bob", &*other) == Stored::NotFound &&
                  !registryDirectorySyncOwed(dir.file("oauth")) && dir.raw("oauth") == before);
#else
            ++skips;
            cout << "SKIP another operator's grant with an owed directory flush (POSIX only)" << endl;
#endif
        }
        {
            TempDir dir;
            string admin = mintOperator(dir.data(), "admin", "admin", {});
            mintShare(dir.data(), {}, 600);
            CodeRoute route(dir.path);
            auto list = [&] { return route.request("/api/admin/shares", "abtoken=" + admin, "", "application/json", "GET"); };
            {
                RegistryLock::Gate gate;
                RegistryLock held(gate, dir.path / "shares.lock");
                string reply = list();
                check("share list reports a held lock", held.state() == Stored::Ok && statusIs(reply, 503) &&
                      reply.find("the share registry is busy, try again") != string::npos);
            }
            fs::rename(dir.file("shares"), dir.path / "shares.saved");
            fs::create_directory(dir.file("shares"));
            string reply = list();
            check("share list reports an unreadable registry", statusIs(reply, 500) &&
                  reply.find("the share registry cannot be read") != string::npos);
            fs::remove(dir.file("shares"));
            fs::rename(dir.path / "shares.saved", dir.file("shares"));
            check("share list recovers", statusIs(list(), 200));
        }
        for (const string fault : {"busy", "unreadable", "write", "directory sync"}) {
            TempDir dir;
            string d = dir.data(), admin = mintOperator(d, "admin", "admin", {});
            mintOperator(d, "target", "viewer", {});
            mintSession(d, "target");
            CodeRoute route(dir.path);
            auto revoke = [&] { return route.request("/api/admin/operator/revoke", "abtoken=" + admin,
                                                      R"({"name":"target"})"); };
            string reply;
            if (fault == "busy") {
                RegistryLock::Gate gate;
                RegistryLock held(gate, dir.path / "sessions.lock");
                check("operator sessions lock held", held.state() == Stored::Ok);
                reply = revoke();
            } else if (fault == "unreadable") {
                dir.write("sessions", "not json");
                reply = revoke();
            } else if (fault == "write") {
                FailWrite fail(1);
                reply = revoke();
            } else {
                DirectorySync sync(dir.path / "state");
                reply = revoke();
            }
            check("operator removal with " + fault + " sessions", statusIs(reply, fault == "busy" ? 503 : 200) &&
                  operatorNamed(d, "target").has_value() == (fault == "busy"));
        }
#ifndef _WIN32
        {
            TempDir dir;
            string d = dir.data(), old = mintOperator(d, "alice", "admin", {});
            string agent = mintAgent(d, "app"), session = mintSession(d, "alice");
            mintLoginCodeUnchecked(d, "alice", 600);
            DirectorySync sync(dir.path / "config");
            Stored how;
            string next = mintAgent(d, "app");
            check("agent replacement returns the visible token after failed sync", !next.empty() &&
                  verify(d, "app", next) && !verify(d, "app", agent));
            next = mintOperator(d, "alice", "admin", {}, &how);
            check("operator replacement returns the visible token after failed sync", !next.empty() && how == Stored::Ok &&
                  verifyOperator(d, next).has_value() && !verifyOperator(d, old) && !verifyOperator(d, session) && noCredentials(dir, "alice"));
            old = next;
            next = renewOperator(d, "alice", &how);
            check("operator renewal returns the visible token after failed sync", !next.empty() && how == Stored::Ok &&
                  verifyOperator(d, next).has_value() && !verifyOperator(d, old));
            Json ops = dir.read("operators");
            ops["alice"].erase("id");
            dir.write("operators", ops.dump());
            string id;
            check("operator id addition survives failed sync", ensureOperatorId(d, "alice", id) == Stored::Ok &&
                  !id.empty() && dir.read("operators")["alice"]["id"] == id);
        }
        for (const string kind : {"scope", "unbind"}) {
            TempDir dir;
            mintOperator(dir.data(), "alice", "admin", {});
            bindOperatorOidc(dir.data(), "alice", origin.iss, origin.sub);
            auto change = [&] { return kind == "scope" ? setOperatorScope(dir.data(), "alice", {"app:test"})
                                                       : unbindOperatorOidc(dir.data(), "alice"); };
            DirectorySync sync(dir.path / "config");
            check(kind + " reports a visible change with failed sync", change() == Stored::Failed);
            string before = dir.raw("operators");
            check(kind + " unchanged retry still confirms sync", change() == Stored::Failed &&
                  dir.raw("operators") == before && lastRegistrySyncFailed());
            sync.error = 0;
            check(kind + " unchanged retry succeeds after sync", change() == Stored::Ok &&
                  !registryDirectorySyncOwed(dir.file("operators")));
        }
        for (int failAt : {2, 3}) {
            TempDir dir;
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            mintSession(d, "alice");
            mintSession(d, "alice");
            if (failAt == 3) mintLoginCodeUnchecked(d, "alice", 600);
            CaptureError message;
            DirectorySync sync(dir.path / "state");
            FailWrite fail(failAt);
            check("command counts visible removals before a later failed write " + to_string(failAt),
                  cmdToken({"operator", "revoke", "alice", "--data", d}) == 1 &&
                  message.text.str().find(string("2 sessions and ") + (failAt == 3 ? "1 login code" : "0 login codes") +
                      " of 'alice' had already been ended") != string::npos &&
                  message.text.str().find("nothing was changed") == string::npos);
        }
        {
            TempDir dir;
            string d = dir.data(), admin = mintOperator(d, "admin", "admin", {});
            mintAgent(d, "sync-test");
            {
                lock_guard<mutex> lock(serveimpl::g_appsMutex);
                serveimpl::g_apps["sync-test"].lastSeenUnix = (int64_t)time(nullptr);
            }
            serveimpl::flushAppRegistry(dir.path);
            CodeRoute route(dir.path);
            DirectorySync sync(dir.path / "config");
            string reply = route.request("/api/admin/agent/revoke", "abtoken=" + admin, R"({"id":"sync-test"})");
            {
                lock_guard<mutex> lock(serveimpl::g_appsMutex);
                check("agent removal finishes memory cleanup before reporting failed sync", statusIs(reply, 500) &&
                      serveimpl::g_apps.count("sync-test") == 0);
                serveimpl::g_apps.erase("sync-test");
            }
            ifstream in(serveimpl::appsRegistryPath(dir.path));
            Json apps = jsafe::parse(in);
            check("agent removal persists cleanup after failed sync", apps.is_object() && !apps.contains("sync-test"));
            sync.error = 0;
            check("agent removal retry is already gone", statusIs(route.request("/api/admin/agent/revoke",
                  "abtoken=" + admin, R"({"id":"sync-test"})"), 404));
        }
        {
            TempDir dir;
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            string session = mintSession(d, "alice"), code = mintLoginCodeUnchecked(d, "alice", 600);
            string before = dir.raw("operators");
            DirectorySync sync(dir.path / "state");
            Stored how;
            check("replacement refuses unconfirmed session removal before changing the operator",
                  mintOperator(d, "alice", "admin", {}, &how).empty() && how == Stored::Failed &&
                  dir.raw("operators") == before && !verifyOperator(d, session));
            check("replacement refuses unconfirmed code removal before changing the operator",
                  mintOperator(d, "alice", "admin", {}, &how).empty() && how == Stored::Failed &&
                  dir.raw("operators") == before && !codeMayBeLive(d, code));
            sync.error = 0;
            check("replacement retries the owed credential flush", !mintOperator(d, "alice", "admin", {}, &how).empty() && how == Stored::Ok);
        }
        {
            TempDir dir;
            string code = mintPairCode(dir.data(), "app", 600);
            DirectorySync sync;
            Stored how;
            auto result = redeemCode(dir.data(), code, &how);
            check("pairing code use survives failed directory sync", result && result->first == "pair" &&
                  result->second == "app" && how == Stored::Ok && !codeMayBeLive(dir.data(), code));
            check("used pairing code needs no owed flush", !redeemCode(dir.data(), code, &how) &&
                  how == Stored::NotFound && sync.calls == 1);
        }
        for (bool alreadyOwed : {false, true}) {
            TempDir dir;
            CaptureError log;
            DirectorySync sync;
            if (alreadyOwed) mintShare(dir.data(), {}, 600);
            auto before = registryDirectorySyncOwed(dir.file("apps"));
            bool nested = false;
            fileutil::detail::directorySyncForTest = [&](const fs::path&) {
                if (nested) { errno = EIO; return false; }
                nested = true;
                check("nested rename succeeds with a failed flush", !mintShare(dir.data(), {}, 600).empty());
                nested = false;
                check("nested flush records a newer generation", registryDirectorySyncOwed(dir.file("apps")) > before &&
                      lastRegistrySyncFailed());
                return true;
            };
            check("earlier successful flush leaves newer failure owed", !mintAgent(dir.data(), "app").empty() &&
                  registryDirectorySyncOwed(dir.file("shares")) > before);
            {
                DirectorySync retry;
                retry.error = 0;
                Stored how;
                check("later flush clears the owed generation and failure flag", !revokeShare(dir.data(), "absent", &how) &&
                      how == Stored::NotFound && !registryDirectorySyncOwed(dir.file("shares")) && !lastRegistrySyncFailed());
            }
        }
        for (int error : {EINVAL, ENOTSUP, EOPNOTSUPP}) {
            TempDir dir;
            mintOperator(dir.data(), "alice", "admin", {});
            string session = mintSession(dir.data(), "alice");
            CodeRoute route(dir.path);
            DirectorySync sync;
            sync.error = error;
            Stored how;
            check("unsupported directory sync ends session", revokeSession(dir.data(), session, NoChange::CheckOwed, &how) && how == Stored::Ok &&
                  !registryDirectorySyncOwed(dir.file("sessions")));
            check("unsupported directory sync registers client", statusIs(route.request("/oauth/register", "",
                  R"({"client_name":"test","redirect_uris":["http://localhost/callback"]})"), 201) &&
                  !registryDirectorySyncOwed(dir.file("oauth")));
            sync.error = EIO;
            check("real directory failure is owed", !mintShare(dir.data(), {}, 600).empty() && registryDirectorySyncOwed(dir.file("shares")));
            sync.error = error;
            check("unsupported retry owes nothing", !revokeShare(dir.data(), "absent", &how) && how == Stored::NotFound &&
                  !registryDirectorySyncOwed(dir.file("shares")));
        }
        {
            TempDir dir;
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            string code = mintLoginCodeUnchecked(d, "alice", 600);
            int previousFailures = serveimpl::g_codeFails;
            auto previousWindow = serveimpl::g_codeWindowStart;
            CodeRoute route(dir.path);
            DirectorySync sync;
            string first = route.login(code), again = route.login(code);
            check("login code use survives failed directory sync", statusIs(first, 200) && !noCookie(first) &&
                  statusIs(again, 401) && noCookie(again) && !codeMayBeLive(d, code) && sync.calls == 1);
            sync.error = 0;
            check("consumed code retry is unauthorized", statusIs(route.login(code), 401) && !dir.read("codes").contains(code));
            serveimpl::g_codeFails = previousFailures;
            serveimpl::g_codeWindowStart = previousWindow;
        }
#else
        skips += 14;
        cout << "SKIP directory sync failures, unsupported sync and consumed code retries (POSIX only)" << endl;
#endif
        {
            TempDir dir;
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            string session = mintSession(d, "alice");
            CodeRoute route(dir.path);
            auto body = [](const string& reply) { return jsafe::parse(reply.substr(reply.find("\r\n\r\n") + 4)); };
            DirectorySync sync;
            string registered = route.request("/oauth/register", "",
                R"({"client_name":"test","redirect_uris":["http://localhost/callback"]})");
            string client = jsafe::str(body(registered), "client_id");
            string consent = route.request("/oauth/consent", "abtoken=" + session, Json({
                {"client_id", client}, {"redirect_uri", "http://localhost/callback"}, {"response_type", "code"},
                {"code_challenge_method", "S256"}, {"code_challenge", "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM"},
                {"scope", "fleet:read"}, {"as", "alice"}, {"decision", "allow"}, {"access", "read"}}).dump());
            string redirect = jsafe::str(body(consent), "redirect"), code;
            auto at = redirect.find("code=");
            if (at != string::npos) code = redirect.substr(at + 5, redirect.find('&', at) - at - 5);
            string form = "grant_type=authorization_code&client_id=" + client + "&redirect_uri=http://localhost/callback&code=" + code +
                          "&code_verifier=dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk";
            auto exchange = [&](const string& data) { return route.request("/oauth/token", "", data, "application/x-www-form-urlencoded"); };
            string first = exchange(form), refresh = jsafe::str(body(first), "refresh_token");
            string next = exchange("grant_type=refresh_token&client_id=" + client + "&refresh_token=" + refresh);
            check("code and refresh exchanges survive current and owed flush failure", statusIs(registered, 201) &&
                  statusIs(consent, 200) && statusIs(first, 200) && statusIs(next, 200) &&
                  !refresh.empty() && !jsafe::str(body(next), "access_token").empty());
#ifndef _WIN32
            for (int attempt = 0; attempt < 2; ++attempt) {
                int before = sync.calls;
                string reply = exchange(form);
                check("used OAuth code must confirm connection end", statusIs(reply, 500) &&
                      jsafe::str(body(reply), "error_description") ==
                          "the connection was ended but the disk did not confirm it, try again" &&
                      reply.find(dir.path.string()) == string::npos && sync.calls - before == (attempt == 0 ? 1 : 0));
            }
#else
            ++skips;
            cout << "SKIP used OAuth code with an owed flush (POSIX only)" << endl;
#endif
            sync.error = 0;
            retryOwedDirectoryFlushes(atomic<bool>{false});
            int before = sync.calls;
            check("used OAuth code retry is invalid grant without a flush", statusIs(exchange(form), 400) && sync.calls == before);
            RegistryLock::Gate gate;
            RegistryLock held(gate, dir.path / "state" / "oauth.lock");
            check("unknown OAuth revoke needs no lock when nothing owed", held.state() == Stored::Ok &&
                  statusIs(route.request("/oauth/revoke", "", "token=unknown", "application/x-www-form-urlencoded"), 200));
        }
        for (bool expired : {false, true}) {
            TempDir dir;
            mintOperator(dir.data(), "alice", "admin", {});
            string session = mintSession(dir.data(), "alice");
            if (expired) {
                Json sessions = dir.read("sessions");
                sessions[sha::sha256Hex(session)]["expires"] = 1;
                dir.write("sessions", sessions.dump());
            } else revokeSession(dir.data(), session, NoChange::CheckOwed);
            CodeRoute route(dir.path, true);
            string reply = route.request("/api/logout", "__Host-abtoken=" + session, "");
            check(expired ? "expired logout succeeds and clears cookies" : "already removed logout succeeds and clears cookies",
                  statusIs(reply, 200) && reply.find("__Host-abtoken=;") != string::npos &&
                  reply.find("__Host-abshare=;") != string::npos && reply.find("abtoken=;") != string::npos);
        }
        for (int failAt : {1, 2}) {
            TempDir dir;
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            string current = mintSession(d, "alice"), plain = mintSession(d, "alice");
            CodeRoute route(dir.path, true);
            string cookie = "__Host-abtoken=" + current + "; abtoken=" + plain;
            {
                FailWrite fail(failAt);
                string reply = route.request("/api/logout", cookie, "");
                check("logout fails if either cookie session save fails " + to_string(failAt), statusIs(reply, 500) && noCookie(reply));
            }
            check("logout attempted both cookie sessions " + to_string(failAt),
                  verifyOperator(d, current).has_value() == (failAt == 1) && verifyOperator(d, plain).has_value() == (failAt == 2));
            string reply = route.request("/api/logout", cookie, "");
            check("both cookie sessions retry succeeds " + to_string(failAt), statusIs(reply, 200) && !noCookie(reply) &&
                  !verifyOperator(d, current) && !verifyOperator(d, plain));
        }
#ifndef _WIN32
        for (int failAt : {1, 2}) {
            TempDir dir;
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            string current = mintSession(d, "alice"), plain = mintSession(d, "alice");
            CodeRoute route(dir.path, true);
            string cookie = "__Host-abtoken=" + current + "; abtoken=" + plain;
            {
                DirectorySync sync(dir.path / "state");
                FailWrite fail(failAt);
                string reply = route.request("/api/logout", cookie, "");
                check("logout write failure takes precedence over a failed flush " + to_string(failAt),
                      statusIs(reply, 500) && noCookie(reply) && fail.calls == 2 && sync.calls == 1 &&
                      reply.find("could not end the session, try again") != string::npos && reply.find("signed out") == string::npos);
            }
            check("mixed logout failures leave only the unwritten session " + to_string(failAt),
                  verifyOperator(d, current).has_value() == (failAt == 1) && verifyOperator(d, plain).has_value() == (failAt == 2));
            retryOwedDirectoryFlushes(atomic<bool>{false});
            string reply = route.request("/api/logout", cookie, "");
            check("mixed logout failures retry succeeds " + to_string(failAt), statusIs(reply, 200) && !noCookie(reply) &&
                  !verifyOperator(d, current) && !verifyOperator(d, plain));
        }
#else
        ++skips;
        cout << "SKIP two-cookie logout with write and directory sync failures (POSIX only)" << endl;
#endif
        {
            TempDir dir;
            string d = dir.data(), op = mintOperator(d, "alice", "admin", {}), plain = mintSession(d, "alice");
            CodeRoute route(dir.path, true);
            {
                RegistryLock::Gate gate;
                RegistryLock held(gate, dir.path / "sessions.lock");
                string reply = route.request("/api/logout", "abtoken=" + plain, "");
                check("plain session lock fails logout without cookies", held.state() == Stored::Ok && statusIs(reply, 503) && noCookie(reply));
            }
            {
                CaptureError log;
                FailWrite fail(2); // store new sign-in, then remove the legacy session
                string reply = route.request("/api/login", "abtoken=" + plain, Json({{"token", op}}).dump());
                check("sign-in survives legacy session cleanup failure", statusIs(reply, 200) &&
                      reply.find("__Host-abtoken=os-") != string::npos && reply.find("Set-Cookie: abtoken=;") == string::npos &&
                      verifyOperator(d, plain).has_value() && log.text.str().find("old session could not be ended") != string::npos);
            }
            check("legacy session cleanup retries", statusIs(route.request("/api/login", "abtoken=" + plain,
                  Json({{"token", op}}).dump()), 200) && !verifyOperator(d, plain));
        }
        for (const string registry : {"operators", "apps", "shares", "oauth", "sessions", "codes"}) {
            TempDir dir;
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            CodeRoute route(dir.path);
            CaptureError log;
            DirectorySync sync(dir.file(registry).parent_path());
            int n = 0;
            auto add = [&] {
                string id = "new-" + to_string(++n);
                if (registry == "sessions" || registry == "codes") {
                    Json entries = dir.read(registry);
                    entries["expired"] = {{"expires", 1}};
                    dir.write(registry, entries.dump());
                    return registry == "sessions" ? !mintSession(d, "alice").empty() : !mintPairCode(d, id, 600).empty();
                }
                return registry == "operators" ? !mintOperator(d, id, "viewer", {}).empty() :
                       registry == "apps" ? !mintAgent(d, id).empty() :
                       registry == "shares" ? !mintShare(d, {}, 600).empty() :
                       statusIs(route.request("/oauth/register", "", Json({{"client_name", id},
                           {"redirect_uris", Json::array({"http://localhost/callback"})}}).dump()), 201);
            };
            check(registry + " additions survive current and owed flush failure", add() && add());
#ifndef _WIN32
            check(registry + " one flush per save, logged", sync.calls == 2 &&
                  log.text.str().find(dir.file(registry).string()) != string::npos);
#else
            check(registry + " Windows directory sync remains a no-op", sync.calls == 0);
#endif
            sync.error = 0;
            check(registry + " later save clears owed flush", add() && !registryDirectorySyncOwed(dir.file(registry)));
        }
        {
            constexpr auto durable = Durability::Durable, added = Durability::NotDurable;
            const SaveSpy::Save sessionsAdded{"state/sessions.json", added}, sessionsEnded{"state/sessions.json", durable},
                                codesAdded{"state/codes.json", added}, codesEnded{"state/codes.json", durable},
                                operatorsSaved{"config/operators.json", Durability::DurableEnd},
                                operatorsMinted{"config/operators.json", durable},
                                sessionsRevoked{"state/sessions.json", Durability::DurableEnd},
                                codesRevoked{"state/codes.json", Durability::DurableEnd};
            struct Case {
                string name;
                function<bool(const TempDir&, const string&, const string&, const string&)> run;
                vector<SaveSpy::Save> saves;
                vector<SaveSpy::Save> savesWithExpired;
            };
            const vector<Case> cases = {
                {"operator token sign-in", [](auto& dir, auto& op, auto&, auto&) {
                    return !sessionForCredential(dir.data(), op).empty();
                }, {sessionsAdded}, {sessionsEnded}},
                {"named session", [](auto& dir, auto&, auto&, auto&) {
                    return !mintSession(dir.data(), "alice").empty();
                }, {sessionsAdded}, {sessionsEnded}},
                {"login code sign-in", [](auto& dir, auto&, auto&, auto& code) {
                    string name;
                    return !loginWithCode(dir.data(), code, "os-new-session", name).empty() && name == "alice";
                }, {codesEnded, sessionsAdded}, {codesEnded, sessionsEnded}},
                {"OIDC sign-in", [&](auto& dir, auto&, auto&, auto&) {
                    return !mintOidcSession(dir.data(), origin).empty();
                }, {sessionsAdded}, {sessionsEnded}},
                {"own login code", [](auto& dir, auto&, auto& session, auto&) {
                    return !mintOwnLoginCode(dir.data(), "alice", 600, session).empty();
                }, {codesAdded}, {codesEnded}},
                {"admin login code", [](auto& dir, auto& op, auto&, auto&) {
                    return !mintLoginCodeAsAdmin(dir.data(), "bob", 600, op).empty();
                }, {codesAdded}, {codesEnded}},
                {"unchecked login code", [](auto& dir, auto&, auto&, auto&) {
                    return !mintLoginCodeUnchecked(dir.data(), "alice", 600).empty();
                }, {codesAdded}, {codesEnded}},
                {"pairing code", [](auto& dir, auto&, auto&, auto&) {
                    return !mintPairCode(dir.data(), "app", 600).empty();
                }, {codesAdded}, {codesEnded}},
                {"redeem pairing code", [](auto& dir, auto&, auto&, auto&) {
                    auto result = redeemCode(dir.data(), "pair");
                    return result && result->first == "pair";
                }, {codesEnded}, {codesEnded}},
                {"unknown redeem", [](auto& dir, auto&, auto&, auto&) {
                    Stored how;
                    return !redeemCode(dir.data(), "unknown", &how) && how == Stored::NotFound;
                }, {}, {codesEnded}},
                {"unknown login", [](auto& dir, auto&, auto&, auto&) {
                    Stored how;
                    string name;
                    return loginWithCode(dir.data(), "unknown", "os-unused", name, &how).empty() && how == Stored::NotFound;
                }, {}, {codesEnded}},
                {"logout", [](auto& dir, auto&, auto& session, auto&) {
                    return revokeSession(dir.data(), session, NoChange::CheckOwed);
                }, {sessionsRevoked}, {sessionsRevoked}},
                {"end operator sessions", [](auto& dir, auto&, auto&, auto&) {
                    return revokeSessionsOf(dir.data(), "alice") > 0;
                }, {sessionsRevoked}, {sessionsRevoked}},
                {"end operator login codes", [](auto& dir, auto&, auto&, auto&) {
                    return revokeLoginCodesOf(dir.data(), "alice") > 0;
                }, {codesRevoked}, {codesRevoked}},
                {"operator replaced", [](auto& dir, auto&, auto&, auto&) {
                    return !mintOperator(dir.data(), "alice", "admin", {}).empty();
                }, {sessionsRevoked, codesRevoked, operatorsMinted}, {sessionsRevoked, codesRevoked, operatorsMinted}},
                {"operator replaced keeping own session", [](auto& dir, auto&, auto& session, auto&) {
                    string next;
                    return !mintOperator(dir.data(), "alice", "admin", {}, nullptr, session, &next).empty() &&
                           !next.empty() && !verifyOperator(dir.data(), session) && verifyOperator(dir.data(), next).has_value();
                }, {sessionsRevoked, codesRevoked, sessionsAdded, operatorsMinted},
                   {sessionsRevoked, codesRevoked, sessionsAdded, operatorsMinted}},
                {"operator renewed", [](auto& dir, auto&, auto&, auto&) {
                    return !renewOperator(dir.data(), "alice").empty();
                }, {operatorsMinted}, {operatorsMinted}},
                {"operator revoked", [](auto& dir, auto&, auto&, auto&) {
                    return revokeOperator(dir.data(), "alice") == Stored::Ok;
                }, {sessionsRevoked, codesRevoked, operatorsSaved}, {sessionsRevoked, codesRevoked, operatorsSaved}},
                {"operator first bound", [&](auto& dir, auto&, auto&, auto&) {
                    return bindOperatorOidc(dir.data(), "bob", origin.iss, "bob-sub") == Stored::Ok;
                }, {operatorsSaved}, {operatorsSaved}},
                {"operator binding replaced", [&](auto& dir, auto&, auto&, auto&) {
                    return bindOperatorOidc(dir.data(), "alice", origin.iss, "replacement", true) == Stored::Ok;
                }, {sessionsRevoked, codesRevoked, operatorsSaved}, {sessionsRevoked, codesRevoked, operatorsSaved}},
                {"operator unbound", [](auto& dir, auto&, auto&, auto&) {
                    return unbindOperatorOidc(dir.data(), "alice") == Stored::Ok;
                }, {sessionsRevoked, codesRevoked, operatorsSaved}, {sessionsRevoked, codesRevoked, operatorsSaved}},
                {"expired session lookup", [](auto& dir, auto&, auto&, auto&) {
                    return !verifyOperator(dir.data(), "os-expired");
                }, {}, {sessionsEnded}},
                {"missing operator session lookup", [](auto& dir, auto&, auto&, auto&) {
                    return !verifyOperator(dir.data(), "os-orphan");
                }, {sessionsEnded}, {sessionsEnded}},
                {"expired missing operator session lookup", [](auto& dir, auto&, auto&, auto&) {
                    return !verifyOperator(dir.data(), "os-expired-orphan");
                }, {}, {sessionsEnded}},
                {"legacy session gets expiry", [](auto& dir, auto&, auto&, auto&) {
                    return verifyOperator(dir.data(), "os-legacy").has_value();
                }, {sessionsEnded}, {sessionsEnded}},
                {"caller token replaces live session", [](auto& dir, auto&, auto&, auto& code) {
                    string name;
                    return !loginWithCode(dir.data(), code, "os-bob", name).empty() && name == "alice";
                }, {codesEnded, sessionsEnded}, {codesEnded, sessionsEnded}},
                {"caller token replaces expired session", [](auto& dir, auto&, auto&, auto& code) {
                    string name;
                    return !loginWithCode(dir.data(), code, "os-expired", name).empty() && name == "alice";
                }, {codesEnded, sessionsAdded}, {codesEnded, sessionsEnded}},
            };
            for (const auto& test : cases) {
                for (bool expired : {false, true}) {
                    TempDir dir;
                    string d = dir.data(), op = mintOperator(d, "alice", "admin", {});
                    mintOperator(d, "bob", "viewer", {});
                    bindOperatorOidc(d, "alice", origin.iss, origin.sub);
                    string session = mintSession(d, "alice"), code = mintLoginCodeUnchecked(d, "alice", 600);
                    Json sessions = dir.read("sessions"), codes = dir.read("codes");
                    int64_t future = (int64_t)time(nullptr) + 600;
                    for (const auto& [tok, name, expires] : vector<tuple<string, string, int64_t>>{
                             {"os-orphan", "gone", future},
                             {"os-legacy", "alice", 0}, {"os-bob", "bob", future}})
                        sessions[sha::sha256Hex(tok)] = {{"name", name}, {"expires", expires}};
                    // Written before sessions had an expiry: no such key.
                    sessions[sha::sha256Hex("os-legacy")].erase("expires");
                    if (expired) {
                        bool orphan = test.name == "expired missing operator session lookup";
                        sessions[sha::sha256Hex(orphan ? "os-expired-orphan" : "os-expired")] =
                            {{"name", orphan ? "gone" : "alice"}, {"expires", 1}};
                        codes["expired"] = {{"kind", "login"}, {"subject", "alice"}, {"expires", 1}};
                    }
                    codes["pair"] = {{"kind", "pair"}, {"subject", "app"}, {"expires", future}};
                    codes["bob"] = {{"kind", "login"}, {"subject", "bob"}, {"expires", future}};
                    dir.write("sessions", sessions.dump());
                    dir.write("codes", codes.dump());
                    SaveSpy spy;
                    bool ok = test.run(dir, op, session, code);
                    string label = test.name + (expired ? " with expired entries" : " without expired entries");
                    check("save order: " + label, ok && spy.saves == (expired ? test.savesWithExpired : test.saves));
                    for (size_t i = 0; i < spy.saves.size(); ++i) {
                        const auto& [path, durability] = spy.saves[i];
                        if (path != "state/sessions.json" && path != "state/codes.json") {
                            check("other registry save is durable: " + label, durability != added);
                            continue;
                        }
                        Json& before = path == "state/sessions.json" ? sessions : codes;
                        Json after = jsafe::parse(spy.bytes[i]);
                        if (durability == added) {
                            bool kept = true;
                            for (auto& [key, value] : before.items())
                                kept = kept && after.contains(key) && after[key] == value;
                            check("non-durable save keeps all entries: " + label, kept);
                        }
                        before = std::move(after);
                    }
                }
            }
            {
                OpenAllowed open;
                TempDir dir;
                SaveSpy spy;
                string session;
                bool denied = false;
                string op = mintOperator(dir.data(), "first", "admin", {}, nullptr, "", &session, &denied);
                check("save order: open-mode operator with own session", !op.empty() && !session.empty() && !denied &&
                      spy.saves == vector<SaveSpy::Save>{sessionsAdded, {"config/operators.json", durable}});
            }
            {
                TempDir dir;
                SaveSpy spy;
                string op = mintOperator(dir.data(), "alice", "admin", {});
                string agent = mintAgent(dir.data(), "app"), share = mintShare(dir.data(), {}, 600);
                bool ok = !op.empty() && !agent.empty() && !share.empty() &&
                          setGroup(dir.data(), "app", "wall") && revokeAgent(dir.data(), "app") &&
                          revokeShare(dir.data(), sha::sha256Hex(share));
                for (const auto& save : spy.saves) ok = ok && save.second != added;
                check("other registries only save durably", ok && spy.saves.size() == 6);
            }
        }
        {
            TempDir dir;
            string d = dir.data(), expired = sha::sha256Hex("os-expired");
            mintOperator(d, "alice", "admin", {});
            mintOperator(d, "bob", "viewer", {});
            dir.write("sessions", Json({{expired, {{"name", "alice"}, {"expires", 1}}}}).dump());
            vector<string> possible{dir.raw("sessions")};
            {
                SaveSpy spy;
                check("another sign-in prunes expired session", !mintSession(d, "bob").empty() &&
                      !dir.read("sessions").contains(expired));
                string before = dir.raw("sessions");
                check("replacement after pruning has no session to end", !mintOperator(d, "alice", "admin", {}).empty() &&
                      dir.raw("sessions") == before && spy.saves == vector<SaveSpy::Save>{
                          {"state/sessions.json", Durability::Durable}, {"config/operators.json", Durability::Durable}});
                check("another sign-in after replacement", !mintSession(d, "bob").empty());
                for (size_t i = 0; i < spy.saves.size(); ++i) {
                    if (spy.saves[i].first != "state/sessions.json") continue;
                    if (spy.saves[i].second != Durability::NotDurable) possible.clear();
                    possible.push_back(spy.bytes[i]);
                }
            }
            check("pruning cut snapshots include durable removal and later addition", possible.size() == 2);
            for (const auto& bytes : possible) {
                dir.write("sessions", bytes);
                recoverCredentialsAtStartup(d);
                check("power cut after pruning and replacement never restores expired session",
                      !dir.read("sessions").contains(expired));
            }
        }
        for (bool codes : {false, true}) {
            for (bool endLast : {false, true}) {
                TempDir dir;
                string d = dir.data(), file = codes ? "codes" : "sessions";
                mintOperator(d, "alice", "admin", {});
                mintOperator(d, "bob", "viewer", {});
                string ended;
                vector<string> possible;
                size_t laterAdds = 0;
                {
                    SaveSpy spy;
                    ended = codes ? mintLoginCodeUnchecked(d, "alice", 600) : mintSession(d, "alice");
                    auto add = [&] {
                        string next;
                        do {
                            next = codes ? mintLoginCodeUnchecked(d, "bob", 600) : mintSession(d, "bob");
                            if (next.empty()) return false;
                            if (codes && next == ended) {
                                // End the reused number before trying another code.
                                if (!redeemCode(d, next)) return false;
                                laterAdds = 0;
                            }
                        } while (codes && next == ended);
                        ++laterAdds;
                        return true;
                    };
                    if (endLast) check("add before durable end", add());
                    if (codes) {
                        string name;
                        check("code used before cut", !loginWithCode(d, ended, "os-from-code", name).empty());
                    } else check("logout before cut", revokeSession(d, ended, NoChange::CheckOwed));
                    if (!endLast) check("two additions after durable end", add() && add());
                    for (size_t i = 0; i < spy.saves.size(); ++i) {
                        if (spy.saves[i].first != "state/" + file + ".json") continue;
                        if (spy.saves[i].second != Durability::NotDurable) possible.clear();
                        possible.push_back(spy.bytes[i]);
                    }
                }
                check("power-cut snapshots include last durable state and later saves",
                      possible.size() == (endLast ? 1u : 1 + laterAdds));
                vector<string> damaged = possible;
                for (const auto& bytes : possible) {
                    damaged.push_back("");
                    damaged.push_back(bytes.substr(0, bytes.size() / 2));
                }
                for (const auto& bytes : damaged) {
                    dir.write(file, bytes);
                    recoverCredentialsAtStartup(d);
                    bool refused;
                    if (codes) {
                        string name;
                        Stored how;
                        refused = loginWithCode(d, ended, "os-after-cut", name, &how).empty() && how == Stored::NotFound;
                    } else {
                        bool unreadable = false;
                        refused = !verifyOperator(d, ended, &unreadable) && !unreadable;
                    }
                    check(file + " power cut " + (endLast ? "after end" : "after later adds") + " does not restore ended credential", refused);
                }
            }
        }
        for (const string bytes : {"garbage", "", "[]", "{\"cut\":"}) {
            TempDir dir;
            string d = dir.data(), op = mintOperator(d, "alice", "admin", {});
            string session = mintSession(d, "alice"), other = mintSession(d, "alice");
            for (const string file : {"sessions", "codes"}) {
                dir.write(file, bytes);
                ofstream(dir.file(file).string() + ".unreadable") << "older damaged file";
            }
            bool unreadable = false;
            check("damaged sessions stay an error while running", !verifyOperator(d, session, &unreadable) && unreadable &&
                  fs::exists(dir.file("sessions")));
            string message;
            {
                CaptureError log;
                recoverCredentialsAtStartup(d);
                message = log.text.str();
            }
            for (const string file : {"sessions", "codes"}) {
                string aside = dir.file(file).string() + ".unreadable", saved;
                check(file + " invalid JSON moved over old unreadable file",
                      !fs::exists(dir.file(file)) &&
                      fileutil::readSecretFile(aside, 1024, saved) == fileutil::ReadResult::Ok && saved == bytes);
                check(file + " recovery warning names both paths and consequence",
                      message.find(dir.file(file).string()) != string::npos && message.find(aside) != string::npos &&
                      message.find(file == "sessions" ? "everyone signs in again" : "codes have to be made again") != string::npos);
            }
            check("recovered sessions require sign-in and operator tokens work", verifyOperator(d, op).has_value() &&
                  !verifyOperator(d, session, &unreadable) && !unreadable && !verifyOperator(d, other) && !verifyOperator(d, ""));
            check("sign-in works after startup recovery", !sessionForCredential(d, op).empty());
        }
        {
            TempDir dir(false);
            recoverCredentialsAtStartup(dir.data());
            check("startup recovery tolerates absent config and state", !fs::exists(dir.path / "config") &&
                  !fs::exists(dir.path / "state"));
        }
        {
            TempDir dir;
            string d = dir.data();
            recoverCredentialsAtStartup(d);
            check("startup recovery leaves missing files missing", !fs::exists(dir.file("sessions")) &&
                  !fs::exists(dir.file("codes")));
            const string good = "{ \"kept\": {} }\n";
            for (const string file : {"sessions", "codes"}) dir.write(file, good);
            auto sessionsTime = fs::last_write_time(dir.file("sessions")), codesTime = fs::last_write_time(dir.file("codes"));
            recoverCredentialsAtStartup(d);
            check("startup recovery leaves good files untouched", dir.raw("sessions") == good && dir.raw("codes") == good &&
                  fs::last_write_time(dir.file("sessions")) == sessionsTime && fs::last_write_time(dir.file("codes")) == codesTime &&
                  !fs::exists(dir.file("sessions").string() + ".unreadable") && !fs::exists(dir.file("codes").string() + ".unreadable"));
            for (const string file : {"operators", "apps", "shares", "oauth"}) dir.write(file, "garbage");
            recoverCredentialsAtStartup(d);
            for (const string file : {"operators", "apps", "shares", "oauth"})
                check("startup recovery never touches " + file, dir.raw(file) == "garbage" &&
                      !fs::exists(dir.file(file).string() + ".unreadable"));
        }
        for (const string file : {"sessions", "codes"}) {
            TempDir dir;
            string d = dir.data();
            auto path = dir.file(file);
            fs::create_directory(path);
            recoverCredentialsAtStartup(d);
            check(file + " directory is not moved", fs::is_directory(path) && !fs::exists(path.string() + ".unreadable"));
            fs::remove(path);
            dir.write(file, "garbage");
            fs::resize_file(path, 64 * 1024 * 1024 + 1);
            recoverCredentialsAtStartup(d);
            check(file + " oversized file is not moved", fs::file_size(path) == 64 * 1024 * 1024 + 1 &&
                  !fs::exists(path.string() + ".unreadable"));
            fs::remove(path);
#ifndef _WIN32
            if (::geteuid() == 0) {
                ++skips;
                cout << "SKIP " << file << " unreadable permissions as root" << endl;
            } else {
                dir.write(file, "garbage");
                if (::chmod(path.c_str(), 0000) != 0) throw runtime_error("unreadable registry mode");
                recoverCredentialsAtStartup(d);
                bool left = fs::is_regular_file(path) && !fs::exists(path.string() + ".unreadable");
                if (::chmod(path.c_str(), 0600) != 0) throw runtime_error("restore registry mode");
                check(file + " unreadable file is not moved", left && dir.raw(file) == "garbage");
                fs::remove(path);
            }
            if (::mkfifo(path.c_str(), 0600) != 0) throw runtime_error("registry FIFO");
            recoverCredentialsAtStartup(d);
            check(file + " FIFO is not opened or moved", fs::is_fifo(path) &&
                  !fs::exists(path.string() + ".unreadable"));
            fs::remove(path);
            fs::create_symlink(dir.path / "missing-target", path);
            recoverCredentialsAtStartup(d);
            check(file + " broken link is not moved", fs::is_symlink(path) && !fs::exists(path.string() + ".unreadable"));
            fs::remove(path);
            fs::path target = dir.path / "damaged-target";
            ofstream(target) << "garbage";
            fs::create_symlink(target, path);
            recoverCredentialsAtStartup(d);
            check(file + " link to readable damaged file is moved", !fs::exists(fs::symlink_status(path)) &&
                  fs::is_symlink(path.string() + ".unreadable") && fs::is_regular_file(target));
#endif
        }
        for (const string lockFile : {"sessions.lock", "codes.lock"}) {
            TempDir dir;
            dir.write("sessions", "garbage");
            dir.write("codes", "garbage");
            RegistryLock::Gate gate;
            string message;
            {
                RegistryLock held(gate, dir.path / lockFile);
                check("hold startup " + lockFile, held.state() == Stored::Ok);
                CaptureError log;
                recoverCredentialsAtStartup(dir.data());
                message = log.text.str();
            }
            check("startup leaves files and logs unavailable " + lockFile,
                  dir.raw("sessions") == "garbage" && dir.raw("codes") == "garbage" &&
                  message.find(lockFile) != string::npos);
            recoverCredentialsAtStartup(dir.data());
            check("startup recovery works once lock is released", !fs::exists(dir.file("sessions")) && !fs::exists(dir.file("codes")));
        }
        {
            TempDir dir;
            string d = dir.data();
            CodeRoute route(dir.path);
            auto noLocks = [&] {
                return !fs::exists(dir.path / "operators.lock") && !fs::exists(dir.path / "sessions.lock") &&
                       !fs::exists(dir.path / "codes.lock");
            };
            int failures = serveimpl::g_codeFails;
            int previousFailures = failures;
            auto previousWindow = serveimpl::g_codeWindowStart;
            auto refused = [&](const string& code) {
                return route.login(code).rfind("HTTP/1.1 401 ", 0) == 0;
            };
#ifndef _WIN32
            check("missing codes reject without lock files", refused("unknown") && noLocks());
            check("missing codes count as failed attempt", serveimpl::g_codeFails == ++failures);
#else
            check("missing codes on Windows need locked check", codeMayBeLive(d, "unknown") && noLocks());
#endif
            dir.write("codes", "{\"expired\": {\"kind\": \"login\", \"expires\": 1}}");
            string before = dir.raw("codes");
            check("unknown code rejects without lock files", refused("unknown") && noLocks() && dir.raw("codes") == before);
            check("unknown code counts as failed attempt", serveimpl::g_codeFails == ++failures);
            RegistryLock::Gate gate;
            {
                RegistryLock held(gate, dir.path / "sessions.lock");
                check("hold sessions lock for code route", held.state() == Stored::Ok);
                check("unknown code does not wait for sessions lock", refused("unknown") &&
                      !fs::exists(dir.path / "operators.lock") && !fs::exists(dir.path / "codes.lock"));
                check("expired code does not wait for sessions lock", refused("expired") && dir.raw("codes") == before);
            }
            mintOperator(d, "alice", "admin", {});
            string code = mintLoginCodeUnchecked(d, "alice", 600);
            check("valid code still signs in through route", route.login(code).rfind("HTTP/1.1 200 ", 0) == 0 &&
                  !dir.read("sessions").empty() && !dir.read("codes").contains(code));
            dir.write("codes", "garbage");
            check("unreadable codes still take normal error path", codeMayBeLive(d, "unknown") &&
                  route.login("unknown").rfind("HTTP/1.1 500 ", 0) == 0 && dir.raw("codes") == "garbage");
            serveimpl::g_codeFails = previousFailures;
            serveimpl::g_codeWindowStart = previousWindow;
        }
        {
            TempDir dir(false);
            check("unseen missing operators revoke creates nothing",
                  revokeOperator(dir.data(), "alice") == Stored::NotFound && fs::is_empty(dir.path));
            check("unseen missing data directory revoke creates nothing",
                  revokeOperator((dir.path / "absent").string(), "alice") == Stored::NotFound && fs::is_empty(dir.path));
        }
        {
            OpenAllowed open;
            TempDir dir, away(false), other;
            string d = dir.data();
            check("never had operators: open mode", !signInRequired(d));
            string op = mintOperator(d, "alice", "admin", {});
            string session = mintSession(d, "alice");
            string share = mintShare(d, {}, 600);
            check("operators present before removal", !op.empty() && !session.empty() && !share.empty() && signInRequired(d));
            string bytes = dir.raw("operators");
            auto missing = [&] {
                bool unreadable = false;
                check("missing operators keep sign-in required", signInRequired(d));
                check("missing operators refuse token as unreadable", !verifyOperator(d, op, &unreadable) && unreadable);
                check("missing operators refuse session as unreadable", !verifyOperator(d, session, &unreadable) && unreadable);
                check("missing operators refuse share as unreadable", !verifyOperator(d, share, &unreadable) && unreadable);
                check("missing operators refuse anonymous as unreadable", !verifyOperator(d, "", &unreadable) && unreadable);
                check("second data directory stays open", !signInRequired(other.data()));
                Stored how;
                check("cannot mint over missing operators in the same process",
                      mintOperator(d, "bob", "admin", {}, &how).empty() && how == Stored::Failed);
                string id;
                vector<OperatorIdChange> changed;
                check("identifier repair leaves missing operators alone",
                      ensureOperatorId(d, "alice", id) == Stored::Failed &&
                      repairOperatorIds(d, changed) == Stored::Ok && changed.empty());
                check("creating registry directories does not reopen access",
                      createRegistryDir(dir.path / "config") && !fs::exists(dir.file("operators")) && signInRequired(d));
            };
            auto restored = [&] {
                check("restored operator and old session verify",
                      verifyOperator(d, op).has_value() && verifyOperator(d, session).has_value());
            };
            fs::remove(dir.file("operators"));
            missing();
            dir.write("operators", bytes);
            restored();
            for (const string kind : {"config", "data", "empty replacement"}) {
                fs::path path = kind == "config" ? dir.path / "config" : dir.path;
                fs::rename(path, away.path / "saved");
                if (kind == "empty replacement") fs::create_directory(path);
                missing();
                fs::remove_all(path);
                fs::rename(away.path / "saved", path);
                restored();
            }
            check("last operator revoked with the tool function", revokeOperator(d, "alice") == Stored::Ok);
            check("readable empty operators reopen access", !signInRequired(d));
            fs::remove(dir.file("operators"));
            check("missing after last revoke requires sign-in", signInRequired(d));
            dir.write("operators", "{}");
            check("fresh empty operators reopen access", !signInRequired(d));
            {
                OpenAllowed closed(false);
                check("default still closes a fresh data directory", signInRequired(other.data()));
            }
            check("closed mode does not mark a fresh directory seen", !signInRequired(other.data()));
        }
        for (const string file : {"sessions", "codes", "operators", "shares", "apps", "oauth"}) {
            TempDir dir;
            fs::create_directory(dir.file(file));
            SecretReads reads;
            bool unreadable = false, refused = false;
            Stored how = Stored::Ok;
            if (file == "sessions") refused = !verifyOperator(dir.data(), "session-test", &unreadable) && unreadable;
            else if (file == "codes") refused = codeMayBeLive(dir.data(), "123456");
            else if (file == "operators") refused = listOperators(dir.data(), &unreadable).empty() && unreadable;
            else if (file == "shares") refused = listShares(dir.data(), &how).empty() && how == Stored::Failed;
            else if (file == "apps") refused = listAgents(dir.data(), &unreadable).empty() && unreadable;
            else refused = !oauth::verifyAccess(dir.data(), "oa-test", &unreadable) && unreadable;
            check(file + " unreadable registry: one read is one wait", refused && reads.calls == 1);
        }
        for (const string kind : {"unreadable", "invalid", "non-object"}) {
            OpenAllowed open;
            TempDir dir;
#ifdef _WIN32
            if (kind == "unreadable") continue;   // a directory costs the reader's whole wait for a busy file
#endif
            if (kind == "unreadable") fs::create_directory(dir.file("operators"));
            else dir.write("operators", kind == "invalid" ? "{broken" : "[]");
            check(kind + " operators from the start require sign-in", signInRequired(dir.data()));
            fs::remove(dir.file("operators"));
            bool unreadable = false;
            check(kind + " then missing still requires sign-in", signInRequired(dir.data()) &&
                  !verifyOperator(dir.data(), "", &unreadable) && unreadable);
        }
        {
            OpenAllowed open;
            TempDir dir;
            check("first operator minted", !mintOperator(dir.data(), "alice", "admin", {}).empty());
            fs::remove(dir.file("operators"));
            check("mint remembers operators before the first access check", signInRequired(dir.data()));
        }
        {
            OpenAllowed open;
            TempDir dir;
            check("watcher starts with no operators", !signInRequired(dir.data()));
            dir.write("operators", R"({"alice":{"role":"admin"}})");
            check("watcher notices operators from another process", signInRequired(dir.data()));
            fs::remove(dir.file("operators"));
            check("watcher remembers operators without a request", signInRequired(dir.data()));
        }
        for (bool missing : {false, true}) {
            OpenAllowed open;
            TempDir dir;
            if (!missing) dir.write("operators", "{}");
            {
                FailWrite fail(1);
                Stored how;
                check("first operator save fails", mintOperator(dir.data(), "alice", "admin", {}, &how).empty() &&
                      how == Stored::Failed);
            }
            fs::remove(dir.file("operators"));
            check("failed first save leaves missing registry unseen", !signInRequired(dir.data()));
        }
        {
            OpenAllowed open;
            TempDir dir;
            dir.write("operators", R"({"alice":{"role":"admin"}})");
            check("a change reads existing operators", setOperatorScope(dir.data(), "alice", {"app:one"}) == Stored::Ok);
            fs::remove(dir.file("operators"));
            check("change reader remembers operators without an access check", signInRequired(dir.data()));
        }
        {
            OpenAllowed open;
            TempDir dir;
            mintOperator(dir.data(), "alice", "admin", {});
            {
                FailWrite fail(1);
                check("last revoke cannot be saved", revokeOperator(dir.data(), "alice") == Stored::Failed);
            }
            fs::remove(dir.file("operators"));
            check("failed last revoke keeps sign-in required", signInRequired(dir.data()));
        }
        // The registry goes and comes back while others read it: the file alone,
        // config/ and the whole data directory.
        for (const string moved : {"registry", "config", "data"}) {
            OpenAllowed open;
#ifdef _WIN32
            if (moved != "registry") {
                ++skips;
                cout << "SKIP " << moved << " directory moved beside readers (Windows keeps a directory with open files in place)" << endl;
                continue;
            }
#endif
            TempDir dir, away(false);
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            check("operators seen before the " + moved + " moves", signInRequired(d));
            Start start(4);
            atomic<bool> stop{false};
            atomic<int> reads{0}, opened{0};
            vector<thread> readers;
            for (int i = 0; i < 3; ++i) readers.emplace_back([&] {
                start.wait();
                while (!stop) {
                    if (!signInRequired(d)) ++opened;
                    ++reads;
                }
            });
            start.wait();
            fs::path path = moved == "registry" ? dir.file("operators") : moved == "config" ? dir.path / "config" : dir.path;
            error_code ec;
            auto move = [&](const fs::path& from, const fs::path& to) {
                fs::rename(from, to, ec);
#ifdef _WIN32
                // A scanner may hold a file for a moment.
                for (int i = 0; i < 200 && ec; ++i) {
                    this_thread::sleep_for(chrono::milliseconds(10));
                    fs::rename(from, to, ec);
                }
#endif
                return !ec;
            };
            for (int i = 0; i < 300; ++i) {
                if (!move(path, away.path / "saved")) break;
                int before = reads;
                while (reads == before) this_thread::yield();
                if (!move(away.path / "saved", path)) break;
            }
            stop = true;
            for (auto& reader : readers) reader.join();
            check(moved + " moved beside readers never opens access",
                  !ec && opened == 0 && reads > 0 && operatorNamed(d, "alice").has_value());
        }
#ifndef _WIN32
        {
            OpenAllowed open;
            struct Watchdog {
                Watchdog() { alarm(60); }
                ~Watchdog() { alarm(0); }
            };
            TempDir dir;
            string op = mintOperator(dir.data(), "alice", "admin", {});
            check("operator verifies before FIFO replacement", verifyOperator(dir.data(), op).has_value());
            dir.write("oauth", R"({"clients":{},"grants":{}})");
            bool unreadable = false;
            check("OAuth reads before FIFO replacement", !oauth::verifyAccess(dir.data(), "oa-test", &unreadable) && !unreadable);
            for (const string name : {"operators", "oauth"}) {
                fs::remove(dir.file(name));
                if (::mkfifo(dir.file(name).c_str(), 0600) != 0) throw runtime_error("cannot create test FIFO");
                Watchdog watchdog;
                bool refused = name == "operators"
                    ? signInRequired(dir.data()) && !verifyOperator(dir.data(), op, &unreadable)
                    : !oauth::verifyAccess(dir.data(), "oa-test", &unreadable);
                check(name + " FIFO is unreadable", refused && unreadable);
            }
        }
#endif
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
            unreadable = false;
            check("missing named operator after seen reports unknown and unreadable",
                  !operatorNamed(dir.data(), "alice", &unknown, &unreadable) && unknown && unreadable);
            TempDir fresh;
            unknown = false;
            check("missing named operator reports only unknown",
                  !operatorNamed(fresh.data(), "alice", &unknown, &unreadable) && unknown && !unreadable);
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
            TempDir dir;
            string d = dir.data(), good = mintAgent(d, "good"), bad = "tc-malformed";
            Json malformed = {{"bad-null", nullptr}, {"bad-string", "entry"}, {"bad-number", 7},
                              {"bad-list", Json::array({1})}, {"bad-token-number", {{"token", 7}}},
                              {"bad-token-object", {{"token", Json::object()}}},
                              {"bad-token-null", {{"token", nullptr}}}, {"bad\nlog", nullptr},
                              {"bad-fields", {{"token", sha::sha256Hex(bad)}, {"group", 7}, {"hidden", "yes"}}}};
            Json wrongFields = {{"bad-token-number", "token"}, {"bad-token-object", "token"},
                                {"bad-token-null", "token"}, {"bad-fields", "group, hidden"}};
            for (const char* field : {"group", "hidden", "description", "scheduledHours"}) {
                malformed[string("bad-") + field] = {{"token", sha::sha256Hex(bad)}, {field, 7}};
                wrongFields[string("bad-") + field] = field;
            }
            Json apps = malformed;
            apps["good"] = {{"token", sha::sha256Hex(good)}, {"group", "east"}, {"hidden", true},
                            {"description", "good app"}, {"scheduledHours", Json::object()}};
            dir.write("apps", apps.dump());
            CodeRoute route(dir.path);
            string body = proto::fields(proto::processRange(), proto::processRange().max).dump(), log;
            {
                CaptureError err;
                CaptureOutput out;
                for (int repeat = 0; repeat < 2; ++repeat) {
                    bool unreadable = true;
                    check("malformed neighbors leave verify working", verify(d, "good", good, &unreadable) && !unreadable);
                    check("malformed neighbors leave lookup working", resolveAgent(d, good) == "good");
                    check("malformed neighbors leave venue route working", statusIs(route.request(
                          "/api/v/whoami", "", body, "application/json", "POST", good), 200));
                    check("malformed tokens are absent from list", listAgents(d).size() == 6);
                    check("two wrong fields leave app token working", verify(d, "bad-fields", bad, &unreadable) && !unreadable);
                    check("wrong app fields count as missing", loadGroups(d) == Json{{"good", "east"}} &&
                          hiddenApps(d) == Json::array({"good"}) && descriptions(d) == Json{{"good", "good app"}} &&
                          scheduledHours(d) == Json{{"good", Json::object()}});
                    for (auto& [id, entry] : malformed.items()) {
                        bool hasToken = !jsafe::str(entry, "token").empty();
                        check("malformed app token " + plainText(id), verify(d, id, bad) == hasToken && groupOf(d, id).empty());
                    }
                    check("unknown token cannot resolve", !resolveAgent(d, "tc-unknown"));
                    check("unrelated app save succeeds", setDescription(d, "good", "good app"));
                }
                log = err.text.str() + out.text.str();
            }
            for (auto& [id, entry] : malformed.items()) {
                string label = plainText(id);
                string prefix = dir.file("apps").string() + ": the entry '" + label + "'";
                string line = prefix + (entry.is_object() ? " has fields of the wrong type, which are ignored: " +
                    wrongFields[id].get<string>() : " is not valid and is ignored");
                check("one malformed app diagnostic " + label, log.find(line) != string::npos && log.find(prefix) == log.rfind(prefix));
                check("unrelated save preserves malformed app value " + label, dir.read("apps")[id].dump() == entry.dump());
                dir.write("apps", apps.dump());
                Stored how;
                check("revoke malformed app " + label, revokeAgent(d, id, &how) && how == Stored::Ok &&
                      !dir.read("apps")[id].contains("token") && !verify(d, id, bad));
                if (!entry.is_object()) check("revoke removes non-object " + label, !dir.read("apps").contains(id));
                dir.write("apps", apps.dump());
                string replacement = mintAgent(d, id);
                check("mint repairs malformed app " + label, !replacement.empty() && verify(d, id, replacement) &&
                      resolveAgent(d, replacement) == id && verify(d, "good", good));
                for (const string field : {"group", "hidden", "description", "scheduledHours"}) {
                    dir.write("apps", apps.dump());
                    bool saved = field == "group" ? setGroup(d, id, "west") : field == "hidden" ? setHidden(d, id, true) :
                                 field == "description" ? setDescription(d, id, "fixed") : setScheduledHours(d, id, Json::object());
                    check("set " + field + " on " + label, saved && dir.read("apps")[id].is_object());
                    bool cleared = field == "group" ? setGroup(d, id, "") : field == "hidden" ? setHidden(d, id, false) :
                                   field == "description" ? setDescription(d, id, "") : setScheduledHours(d, id, nullptr);
                    check("clear " + field + " on " + label, cleared && !dir.read("apps")[id].contains(field));
                }
            }
        }
        {
            TempDir dir;
            string d = dir.data(), good = mintShare(d, {}, 0);
            Json shares = dir.read("shares"), malformed = Json::object();
            vector<string> tokens;
            for (const string text : {"null", "\"entry\"", "7", "[1]", "{}", "{\"expires\":\"0\"}",
                                      "{\"expires\":{}}", "{\"expires\":null}", "{\"expires\":true}", "{\"expires\":1.5}",
                                      "{\"expires\":9223372036854775808}", "{\"expires\":18446744073709551615}"}) {
                string tok = "sh-malformed-" + to_string(tokens.size());
                tokens.push_back(tok);
                malformed[sha::sha256Hex(tok)] = jsafe::parse(text);
            }
            for (auto& [hash, entry] : malformed.items()) shares[hash] = entry;
            shares[sha::sha256Hex("sh-expired")] = {{"expires", -1}};
            shares[sha::sha256Hex("sh-list-expired")] = {{"expires", -1}};
            shares[sha::sha256Hex(good)]["created"] = 7;
            dir.write("shares", shares.dump());
            CodeRoute route(dir.path);
            string log;
            {
                CaptureError err;
                CaptureOutput out;
                for (int repeat = 0; repeat < 2; ++repeat) {
                    check("valid share survives malformed neighbors", verifyOperator(d, good).has_value() && statusIs(
                          route.request("/api/me", "abshare=" + good, "", "application/json", "GET"), 200));
                    for (const string& tok : tokens)
                        check("malformed share refused (sh- length " + to_string(tok.size()) + ")", !verifyOperator(d, tok) && statusIs(
                              route.request("/api/me", "abshare=" + tok, "", "application/json", "GET"), 401));
                    check("negative share expiry stays expired", !verifyOperator(d, "sh-expired") && statusIs(
                          route.request("/api/me", "abshare=sh-expired", "", "application/json", "GET"), 401));
                    Json listed = listShares(d);
                    check("share list skips malformed and expired entries", listed.size() == 1 &&
                          jsafe::str(listed[0], "id") == sha::sha256Hex(good).substr(0, 12) &&
                          jsafe::str(listed[0], "created", "missing").empty() &&
                          !dir.read("shares").contains(sha::sha256Hex("sh-list-expired")));
                }
                log = err.text.str() + out.text.str();
            }
            string minted = mintShare(d, {}, 600);
            check("mint with malformed shares succeeds", !minted.empty() && verifyOperator(d, minted).has_value());
            for (const string& tok : tokens) {
                string hash = sha::sha256Hex(tok), prefix = hash.substr(0, 12);
                string line = dir.file("shares").string() + ": the entry '" + prefix + "' is not valid and is ignored";
                check("one malformed share diagnostic " + prefix, log.find(line) != string::npos && log.find(line) == log.rfind(line));
                check("share writes preserve malformed value " + prefix, dir.read("shares")[hash].dump() == malformed[hash].dump());
                Stored how;
                check("revoke malformed share by prefix " + prefix, revokeShare(d, prefix, &how) && how == Stored::Ok &&
                      !dir.read("shares").contains(hash) && !verifyOperator(d, tok) && verifyOperator(d, good).has_value());
            }
            for (auto& [hash, entry] : malformed.items()) {
                shares = Json{{hash, {{"expires", -1}}}};
                dir.write("shares", shares.dump());
                SecretReads reads;
                fileutil::detail::readSecretFileForTest = [&] {
                    if (++reads.calls == 2) { shares[hash] = entry; dir.write("shares", shares.dump()); }
                };
                string tok;
                for (auto& candidate : tokens) if (sha::sha256Hex(candidate) == hash) tok = candidate;
                check("locked share reread preserves malformed entry " + hash.substr(0, 12), !verifyOperator(d, tok) &&
                      reads.calls == 2 && dir.read("shares")[hash].dump() == entry.dump());
            }
            shares = {{sha::sha256Hex(good), {{"expires", numeric_limits<int64_t>::max()}}}};
            dir.write("shares", shares.dump());
            Json listed = listShares(d);
            check("share expiry at int64 limit is valid", verifyOperator(d, good).has_value() &&
                  listed.size() == 1 && jsafe::i64(listed[0], "expires") == numeric_limits<int64_t>::max());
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
            OpenAllowed open;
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
                    else if (e.is_regular_file()) out[name] = bytes(e.path());
                    else out[name + "#"] = to_string((int)e.symlink_status().type());
                }
                return out;
            };
            const vector<string> names = {"tokens.json", "groups.json", "apps.json", "operators.json",
                                          "shares.json", "sinks.json", "sessions.json", "codes.json", "approvals.json"};
            auto refuses = [&](TempDir& dir) {
                string problem = dataDirProblem(dir.data());
                auto before = tree(dir);
                vector<pair<string, vector<string>>> commands = {
                    {"serve", {}}, {"token", {"list"}}, {"token", {"agent", "new", "other"}},
                    {"approvals", {"list"}}, {"approvals", {"deny", "ap-test"}}
                };
                for (auto [command, args] : commands) {
                    args.insert(args.end(), {"--data", dir.data()});
                    int rc;
                    string message;
                    {
                        CaptureError err;
                        CaptureOutput out;
                        rc = command == "serve" ? serveimpl::checkServeDataDir(dir.path) :
                             command == "token" ? cmdToken(args) : cmdApprovals(args);
                        message = err.text.str();
                    }
                    check(command + " refuses before any write", rc == 1 && tree(dir) == before &&
                          message.find(problem.substr(0, problem.find('\n'))) != string::npos);
                    if (command == "serve") check("serve reports not starting", message.find("; not starting") != string::npos);
                }
            };
            auto link = [&](const fs::path& target, const fs::path& path) {
                error_code ec;
                fs::create_symlink(target, path, ec);
                if (!ec) return true;
                ++skips;
                cout << "SKIP symbolic link " << path.filename().string() << ": " << ec.message() << endl;
                return false;
            };
            for (const string kind : {"file", "directory", "broken link", "loop"}) {
                for (bool flat : {false, true}) {
                    TempDir dir;
                    auto marker = dir.path / "config" / "migrating";
                    if (kind == "file") ofstream(marker) << "";
                    else if (kind == "directory") fs::create_directory(marker);
                    else if (!link(kind == "loop" ? "migrating" : "missing", marker)) continue;
                    ofstream(dir.path / "config" / "log-2026-12-27.jsonl") << "app data";
                    fs::create_directory(dir.file("operators"));
                    if (flat) ofstream(dir.path / "operators.json") << "{}";
                    string expected = dir.data() + (flat ?
                        " has registry files of the layout before AnchorBolt 0.8.1 at its top level: operators.json" :
                        " has a migration of the layout before AnchorBolt 0.8.1 that did not finish: config/migrating");
                    expected += "\nThis layout was last migrated by AnchorBolt 0.15.0: start anchorbolt-server 0.15.0 once on this directory"
                                " (it migrates it or says what to do first), then use this version. Nothing was changed.";
                    check("migration marker " + kind + (flat ? " with flat registry" : " without flat registry"),
                          dataDirProblem(dir.data()) == expected);
                    refuses(dir);
                }
            }
            for (const string name : {"apps", "operators", "shares", "notify", "tenant"}) {
                for (const string kind : {"broken link", "directory", "FIFO", "loop", "good link", "absent"}) {
                    TempDir dir;
                    auto path = dir.file(name);
                    if (kind == "directory") fs::create_directory(path);
                    else if (kind == "FIFO") {
#ifndef _WIN32
                        check("create registry FIFO", ::mkfifo(path.c_str(), 0600) == 0);
#else
                        ++skips;
                        cout << "SKIP registry FIFO (POSIX only)" << endl;
                        continue;
#endif
                    } else if (kind != "absent") {
                        string target = kind == "loop" ? path.filename().string() : "target";
                        if (kind == "good link") ofstream(path.parent_path() / target) << "{}";
                        if (!link(target, path)) continue;
                    }
                    bool accepted = kind == "absent" || kind == "good link";
                    string shown = dir.data() + "/config/" + path.filename().string();
                    check(name + " " + kind, dataDirProblem(dir.data()) ==
                          (accepted ? "" : "cannot read " + shown));
                    if (accepted) {
                        auto before = tree(dir);
                        check("serve accepts " + name + " " + kind,
                              serveimpl::checkServeDataDir(dir.path) == 0 && tree(dir) == before);
                    } else {
                        ofstream(dir.path / "config" / "log-2026-12-27.jsonl") << "app data";
                        check("invalid registry precedes app content", dataDirProblem(dir.data()) == "cannot read " + shown);
                        refuses(dir);
                    }
                }
            }
            for (const string kind : {"file", "broken link", "loop"}) {
                TempDir dir(false);
                if (kind == "file") ofstream(dir.path / "config") << "not a directory";
                else if (!link(kind == "loop" ? "config" : "missing", dir.path / "config")) continue;
                check("config " + kind, dataDirProblem(dir.data()) == "cannot read " + dir.data() + "/config");
                refuses(dir);
            }
            {
                TempDir dir;
                string op = mintOperator(dir.data(), "alice", "admin", {});
                check("operator registry reads before replacement", !op.empty() && signInRequired(dir.data()) &&
                      verifyOperator(dir.data(), op).has_value());
                fs::remove(dir.file("operators"));
                if (link("missing", dir.file("operators"))) {
                    bool unreadable = false;
                    check("broken operator registry keeps login required", signInRequired(dir.data()));
                    check("broken operator registry refuses the operator as unreadable",
                          !verifyOperator(dir.data(), op, &unreadable) && unreadable);
                    fs::remove(operatorsLockPath(dir.data()));
                    auto before = tree(dir);
                    check("operator change does not mistake a broken link for absence",
                          revokeOperator(dir.data(), "alice") == Stored::Failed &&
                          lastRegistryProblem().find("cannot be read") != string::npos);
                    fs::remove(operatorsLockPath(dir.data()));
                    check("failed operator change preserves the registry", tree(dir) == before);
                }
            }
            {
                TempDir dir, target;
                string op = mintOperator(target.data(), "alice", "admin", {});
                fs::remove_all(dir.path / "config");
                if (link((target.path / "config").string(), dir.path / "config")) {
                    check("operators are read through a linked config", verifyOperator(dir.data(), op).has_value());
                    fs::rename(target.path / "config", target.path / "away");
                    check("a config link that leads nowhere keeps login required", signInRequired(dir.data()) &&
                          !verifyOperator(dir.data(), op));
                }
            }
            {
                TempDir dir;
                bool unreadable = true;
                check("missing OAuth registry has no read error",
                      !oauth::verifyAccess(dir.data(), "oa-test", &unreadable) && !unreadable);
                if (link("missing", dir.file("oauth"))) {
                    check("broken OAuth registry after a missing read is unreadable",
                          !oauth::verifyAccess(dir.data(), "oa-test", &unreadable) && unreadable);
                    Json grants;
                    check("broken OAuth registry cannot be listed", !oauth::listGrants(dir.data(), grants));
                }
            }
            for (bool config : {false, true}) {
                for (auto& name : names) {
                    TempDir dir(config);
                    ofstream(dir.path / name, ios::binary) << "{}\n";
                    auto before = tree(dir);
                    string expected = dir.data() + " has registry files of the layout before AnchorBolt 0.8.1 at its top level: " + name +
                        "\nThis layout was last migrated by AnchorBolt 0.15.0: start anchorbolt-server 0.15.0 once on this directory"
                        " (it migrates it or says what to do first), then use this version. Nothing was changed.";
                    check("flat registry refused: " + name, dataDirProblem(dir.data()) == expected && tree(dir) == before);
                    refuses(dir);
                    fs::remove(dir.path / name);
                    fs::create_directory(dir.path / name);
                    check("registry-named directory is fine: " + name, dataDirProblem(dir.data()).empty());
                }
            }
            {
                TempDir dir;
                string listed;
                for (auto& name : names) {
                    ofstream(dir.path / name) << "{}";
                    if (!listed.empty()) listed += ", ";
                    listed += name;
                }
                check("flat registry message lists every name", dataDirProblem(dir.data()).find("at its top level: " + listed + "\n") != string::npos);
            }
            {
                TempDir probe(false);
                error_code ec;
                fs::create_symlink("missing", probe.path / "link", ec);
                if (ec) { ++skips; cout << "SKIP layout symbolic links: " << ec.message() << endl; }
                else {
                    for (bool config : {false, true}) {
                        for (auto& name : names) {
                            TempDir dir(config);
                            fs::create_symlink("missing", dir.path / name);
                            check("broken registry link refused: " + name, dataDirProblem(dir.data()).find(name) != string::npos);
                            refuses(dir);
                        }
                    }
                    TempDir dir;
                    fs::create_directory_symlink("config", dir.path / "tokens.json", ec);
                    if (ec) { ++skips; cout << "SKIP layout directory symbolic link: " << ec.message() << endl; }
                    else check("registry link to a directory counts", dataDirProblem(dir.data()).find("at its top level: tokens.json") != string::npos);
                }
            }
            vector<string> appFiles = {"recpos.json", "logpos.json", "recpos.checkpoint.json", "logpos.checkpoint.json"};
            for (const string prefix : {"log-", "heartbeat-", "alert-"})
                for (const string suffix : {".jsonl", ".jsonl.lz4"})
                    appFiles.push_back(prefix + "2026-12-27" + suffix);
            for (auto& name : appFiles) {
                TempDir dir;
                ofstream(dir.path / "config" / name) << "app data\n";
                string expected = dir.data() + "/config holds files of an app's folder: " + name +
                    "\nconfig/ is for the registry files (apps.json, operators.json, ...); an app's files belong in apps/<id>/."
                    " Move these to the folder of their app. Nothing was changed.";
                check("app file in config refused: " + name, dataDirProblem(dir.data()) == expected);
                refuses(dir);
            }
            for (const string name : {"thumbs", "images", "other"}) {
                TempDir dir;
                fs::create_directory(dir.path / "config" / name);
                check("app directory in config refused: " + name, dataDirProblem(dir.data()).find(name) != string::npos);
                refuses(dir);
            }
            {
                TempDir dir;
                for (auto& name : appFiles) ofstream(dir.path / "config" / name) << "app data";
                fs::create_directory(dir.path / "config" / "thumbs");
                fs::create_directory(dir.path / "config" / "images");
                check("app names limited to ten", dataDirProblem(dir.data()).find(", and 2 more\n") != string::npos);
                ofstream(dir.path / "tokens.json") << "{}";
                check("flat registry takes precedence over app files", dataDirProblem(dir.data()).find("at its top level: tokens.json") != string::npos);
            }
            {
                TempDir dir;
                for (const string name : {"log-notes.txt", "webhook-url", "log-2026-1-01.jsonl", "log-YYYY-MM-DD.jsonl",
                                          "heartbeat-2026-12-27.jsonl.tmp", "alert-2026-12-27.jsonl.lz4.tmp"})
                    ofstream(dir.path / "config" / name) << "kept";
                for (const string name : {"apps", "operators", "shares", "notify"}) dir.write(name, "{}");
                auto before = tree(dir);
                check("clean current layout and similar names are fine", dataDirProblem(dir.data()).empty() &&
                      serveimpl::checkServeDataDir(dir.path) == 0 && tree(dir) == before);
            }
            {
                TempDir dir(false);
                check("empty directory is fine", dataDirProblem(dir.data()).empty() &&
                      serveimpl::checkServeDataDir(dir.path) == 0 && tree(dir).empty());
                check("missing directory is fine", dataDirProblem((dir.path / "missing").string()).empty() &&
                      serveimpl::checkServeDataDir(dir.path / "missing") == 0 && tree(dir).empty());
                ofstream(dir.path / "config") << "not a directory";
                check("unlistable config reports its path", dataDirProblem(dir.data()) == "cannot read " + dir.data() + "/config");
                string file = (dir.path / "config").string();
                check("a data directory that is a file is refused", dataDirProblem(file) == "cannot read " + file &&
                      serveimpl::checkServeDataDir(file) == 1);
                if (link("missing", dir.path / "nowhere")) {
                    file = (dir.path / "nowhere").string();
                    check("a data directory link that leads nowhere is refused", dataDirProblem(file) == "cannot read " + file);
                }
            }
            {
                TempDir dir(false);
                string op = mintOperator(dir.data(), "alice", "admin", {});
                check("session save creates state", !op.empty() && !sessionForCredential(dir.data(), op).empty() &&
                      fs::is_regular_file(dir.file("sessions")) && dataDirProblem(dir.data()).empty());
                check("code save uses state", !mintLoginCodeUnchecked(dir.data(), "alice", 600).empty() &&
                      fs::is_regular_file(dir.file("codes")) && !fs::exists(dir.path / "codes.json"));
#ifndef _WIN32
                struct stat st;
                check("state is owner-only", ::stat((dir.path / "state").c_str(), &st) == 0 && (st.st_mode & 0777) == 0700);
#endif
            }
            for (const string type : {"agent", "operator"}) {
                for (bool missing : {false, true}) {
                    TempDir dir(false);
                    if (missing) fs::remove(dir.path);
                    vector<string> args = {type, "new", "first", "--data", dir.data()};
                    if (type == "operator") args.insert(args.end(), {"--role", "admin"});
                    int rc;
                    string output;
                    {
                        CaptureOutput out;
                        CaptureError err;
                        rc = cmdToken(args);
                        output = out.text.str();
                    }
                    auto at = output.find("\n\n  ");
                    string tok = at == string::npos ? "" : output.substr(at + 4, output.find('\n', at + 4) - at - 4);
                    check(type + " new returns a usable token", !tok.empty() &&
                          (type == "agent" ? verify(dir.data(), "first", tok) : verifyOperator(dir.data(), tok).has_value()));
                    check(type + " new writes current layout", rc == 0 &&
                          fs::is_regular_file(dir.file(type == "agent" ? "apps" : "operators")) && dataDirProblem(dir.data()).empty());
                    bool flat = false;
                    for (auto& name : names) flat = flat || fs::exists(dir.path / name);
                    check(type + " new leaves no flat registries", !flat);
                    check(type + " lock stays at the top level", fs::is_regular_file(dir.path / (type == "agent" ? "apps.lock" : "operators.lock")));
#ifndef _WIN32
                    struct stat st;
                    check(type + " config is owner-only", ::stat((dir.path / "config").c_str(), &st) == 0 && (st.st_mode & 0777) == 0700);
#endif
                }
            }
        }
        {
            auto began = chrono::steady_clock::now();
            auto together = [](auto first, auto second, int order = 0) {
                Start start(2);
                mutex gate;
                condition_variable done;
                bool finished = false;
                auto run = [&](auto call, bool wait) {
                    start.wait();
                    if (wait) {
                        unique_lock<mutex> lock(gate);
                        done.wait(lock, [&] { return finished; });
                    }
                    call();
                    {
                        lock_guard<mutex> lock(gate);
                        finished = true;
                    }
                    done.notify_one();
                };
                thread a([&] { run(first, order < 0); });
                thread b([&] { run(second, order > 0); });
                a.join();
                b.join();
            };
            auto directories = [](const TempDir& dir) {
                return fs::is_directory(dir.path / "config") && fs::is_directory(dir.path / "state") &&
                       fs::is_directory(dir.path / "apps");
            };
            // A slow disk can keep the lock longer than a caller waits: again then.
            auto prepare = [](const TempDir& dir) {
                int rc = 1;
                for (int i = 0; i < 20 && rc && dataDirProblem(dir.data()).empty(); ++i)
                    rc = serveimpl::prepareServeDataDir(dir.path);
                return rc;
            };
            {
                TempDir dir(false);
                CaptureError err;
                RegistryLock lock(operatorsGate(), operatorsLockPath(dir.data()));
                int result = serveimpl::prepareServeDataDir(dir.path);
                check("a held operators.lock stops the start before anything is created", lock.state() == Stored::Ok &&
                      result == 1 && !fs::exists(dir.path / "config") &&
                      err.text.str().find("timed out waiting for") != string::npos);
            }
            constexpr int rounds = 24;
            for (int i = 0; i < rounds; ++i) {
                TempDir dir(false);
                int a = -1, b = -1;
                {
                    CaptureError err;
                    together([&] { a = prepare(dir); }, [&] { b = prepare(dir); });
                }
                check("two directory preparations " + to_string(i), a == 0 && b == 0 &&
                      directories(dir) && dataDirProblem(dir.data()).empty());
            }
            for (int i = 0; i < rounds; ++i) {
                TempDir dir(false);
                int result = -1;
                string op;
                {
                    CaptureError err;
                    together([&] { result = prepare(dir); }, [&] {
                        for (int j = 0; j < 20 && op.empty(); ++j) op = mintOperator(dir.data(), "alice", "admin", {});
                    });
                }
                check("directory preparation beside operator creation " + to_string(i), result == 0 &&
                      !op.empty() && directories(dir) && dir.read("operators").contains("alice") &&
                      verifyOperator(dir.data(), op).has_value() && dataDirProblem(dir.data()).empty() &&
                      !fs::exists(dir.path / "operators.json"));
            }
            int refused = 0, prepared = 0;
            const Json ops = {{"alice", {{"role", "admin"}, {"hash", "kept"}}}};
            for (int i = 0; i < rounds + 2; ++i) {
                TempDir dir(false);
                int result = -1;
                bool written = false;
                // The last two rounds force each order after the same start barrier.
                int order = i == rounds ? -1 : i == rounds + 1 ? 1 : 0;
                {
                    CaptureError err;
                    together([&] { result = prepare(dir); }, [&] {
                        for (int j = 0; j < 20 && !written; ++j) {
                            RegistryLock lock(operatorsGate(), operatorsLockPath(dir.data()));
                            if (lock.state() != Stored::Ok) continue;
                            auto path = fs::exists(dir.path / "config") ? dir.file("operators") : dir.path / "operators.json";
                            ofstream out(path);
                            out << ops.dump() << '\n';
                            out.close();
                            written = !out.fail();
                        }
                    }, order);
                }
                bool flat = fs::is_regular_file(dir.path / "operators.json");
                if (result == 1) ++refused;
                if (result == 0) ++prepared;
                bool valid = result == 1 ? flat &&
                    dataDirProblem(dir.data()).find("at its top level: operators.json") != string::npos &&
                    !fs::exists(dir.file("operators")) : result == 0 && !flat &&
                    directories(dir) && dir.read("operators") == ops && dataDirProblem(dir.data()).empty();
                check("directory preparation beside 0.15.0 writer " + to_string(i), written && valid);
                if (order) check("ordered 0.15.0 writer outcome", result == (order < 0 ? 1 : 0));
            }
            check("both 0.15.0 writer outcomes covered", refused > 0 && prepared > 0 && refused + prepared == rounds + 2);
            cout << "directory preparation: " << refused << " refused, " << prepared << " prepared; "
                 << chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now() - began).count()
                 << " ms for all rounds" << endl;
        }
        {
            struct Apps {
                map<string, serveimpl::AppState> saved;
                Apps() { lock_guard<mutex> lock(serveimpl::g_appsMutex); saved.swap(serveimpl::g_apps); }
                ~Apps() { lock_guard<mutex> lock(serveimpl::g_appsMutex); saved.swap(serveimpl::g_apps); }
                void clear() { lock_guard<mutex> lock(serveimpl::g_appsMutex); serveimpl::g_apps.clear(); }
                Json state(const string& id) {
                    lock_guard<mutex> lock(serveimpl::g_appsMutex);
                    const auto& st = serveimpl::g_apps.at(id);
                    return Json{{"lastSeen", st.lastSeenUnix}, {"lastStop", st.lastStopUnix}, {"aliveMs", st.aliveMs},
                        {"reported", st.lastSeen != chrono::steady_clock::time_point{}}, {"health", st.health},
                        {"healthMs", st.healthMs}, {"responding", st.responding}, {"screenshots", st.screenshots},
                        {"refuses", st.refuses}, {"offline", st.watchOffline}, {"announced", st.offlineAnnounced},
                        {"outside", st.offlineOutside}, {"grace", st.graceFromStart}, {"untilReport", st.offlineUntilReport},
                        {"remoteDesktop", st.remoteDesktop}, {"at", st.remoteDesktopMs}, {"lastIds", st.rdLastIds}};
                }
            } apps;
            int64_t seen = (int64_t)time(nullptr) - 120;
            Json healthy = {{"lastSeen", seen}, {"lastStop", seen}, {"health", {{"app", {{"fps", 60}}}}},
                {"responding", false}, {"screenshots", false}, {"refuses", Json::array({"reboot"})},
                {"offline", true}, {"announced", true}, {"outside", true},
                {"remoteDesktop", {{"at", seen * 1000}, {"tools", Json::array({{{"tool", "rustdesk"},
                    {"id", "123456789"}, {"version", "1"}, {"config", true}, {"server", "local"}, {"apiServer", "local"}}})},
                    {"lastIds", {{"rustdesk", "123456789"}}}}}};
            healthy["remoteDesktop"]["tools"].push_back({{"tool", "anydesk"}, {"alias", "desk@example"}});
            vector<tuple<string, Json, Json, string>> cases;
            for (const string field : {"lastSeen", "lastStop"}) {
                Json missing = healthy;
                missing.erase(field);
                cases.emplace_back(field + " missing", missing, missing, "");
                for (const Json& value : vector<Json>{nullptr, "wrong", true, 1.5, Json::object(), Json::array(),
                        -1, numeric_limits<int64_t>::min(), 253402300800LL, numeric_limits<int64_t>::max(),
                        numeric_limits<uint64_t>::max()}) {
                    Json bad = healthy;
                    bad[field] = value;
                    cases.emplace_back(field + " invalid " + value.dump(), bad, missing, field);
                }
                for (const Json& value : vector<Json>{0, 1, 253402300799LL, uint64_t(253402300799)}) {
                    Json valid = healthy;
                    valid[field] = value;
                    cases.emplace_back(field + " valid " + value.dump(), valid, valid, "");
                }
            }
            {
                Json bad = healthy, missing = healthy;
                bad["lastSeen"] = nullptr; bad["lastStop"] = 253402300800LL;
                missing.erase("lastSeen"); missing.erase("lastStop");
                cases.emplace_back("both invalid", bad, missing, "lastSeen, lastStop");
            }
            cases.emplace_back("valid", healthy, healthy, "");
            Json noHeartbeat = healthy;
            noHeartbeat["health"] = nullptr;
            cases.emplace_back("no heartbeat yet", noHeartbeat, noHeartbeat, "");
            for (const auto& [label, bad, missing, fields] : cases) {
                TempDir dir;
                string d = dir.data(), admin = mintOperator(d, "alice", "admin", {});
                mintAgent(d, "health-bad"); mintAgent(d, "health-good");
                auto path = serveimpl::appsRegistryPath(dir.path);
                auto load = [&](const Json& entry) {
                    apps.clear();
                    { ofstream out(path); out << Json{{"health-bad", entry}, {"health-good", healthy}}.dump(); }
                    serveimpl::loadAppRegistry(dir.path, 30);
                    serveimpl::loadKnownAgents(dir.path);
                };
                load(missing);
                Json expected = apps.state("health-bad"), good = apps.state("health-good");
                string log;
                bool loaded = false, restored = false;
                {
                    CaptureError err;
                    CaptureOutput out;
                    try {
                        load(bad);
                        load(bad);
                        loaded = apps.state("health-bad") == expected;
                        restored = apps.state("health-good") == good;
                    } catch (...) {}
                    log = err.text.str() + out.text.str();
                }
                check("health loader reads valid times and treats invalid times as missing " + label, loaded && restored &&
                      expected["lastSeen"] == missing.value("lastSeen", int64_t(0)) &&
                      expected["lastStop"] == missing.value("lastStop", int64_t(0)));
                string line = path.string() + ": the entry 'health-bad' has invalid timestamps, which are ignored: " + fields;
                check("health diagnostic names fields once " + label, fields.empty() ? log.empty() :
                      log.find(line) != string::npos && log.find(line) == log.rfind(line) &&
                      log.find("the entry 'health-good'") == string::npos);
                CodeRoute route(dir.path);
                string response = route.request("/api/apps", "abtoken=" + admin, "", "application/json", "GET");
                Json listed = replyBody(response), item;
                if (listed.is_array()) for (const auto& app : listed)
                    if (jsafe::str(app, "id") == "health-bad") item = app;
                bool reported = jsafe::boolean(expected, "reported");
                check("health cache API remains available " + label, statusIs(response, 200) && listed.size() == 2 &&
                      jsafe::boolean(item, "reported") == reported && item["health"] == expected["health"] &&
                      (reported ? jsafe::num(item, "ageSec") >= 120 : jsafe::num(item, "ageSec", -1) == 0 &&
                          !item.contains("offlineSince") && !item.contains("offlineCause")) &&
                      jsafe::boolean(item, "offline") == (reported && jsafe::boolean(expected, "offline")) &&
                      (!jsafe::boolean(item, "offline") || jsafe::str(item, "offlineCause") ==
                          (jsafe::i64(expected, "lastStop") >= jsafe::i64(expected, "lastSeen") - 15 ? "stop" : "noStop")));
                if (!bad.contains("lastSeen") || fields.find("lastSeen") != string::npos) {
                    auto thumbs = serveimpl::appContentDir(dir.path, "health-bad") / "thumbs";
                    fs::create_directories(thumbs);
                    tm date{};
                    date.tm_year = 120; date.tm_mon = 0; date.tm_mday = 1; date.tm_isdst = -1;
                    int64_t stamp = (int64_t)mktime(&date);
                    { ofstream out(thumbs / "20200101-000000.jpg"); out << "thumbnail"; }
                    load(bad);
                    response = route.request("/api/apps", "abtoken=" + admin, "", "application/json", "GET");
                    listed = replyBody(response);
                    if (listed.is_array()) for (const auto& app : listed)
                        if (jsafe::str(app, "id") == "health-bad") item = app;
                    check("missing lastSeen recovers from thumbnail " + label, statusIs(response, 200) &&
                          jsafe::boolean(item, "reported") && jsafe::boolean(item, "offline") &&
                          jsafe::num(item, "ageSec") > 120 && jsafe::u64(item, "thumbSeq") == 1 &&
                          jsafe::i64(item, "offlineSince") == stamp &&
                          jsafe::str(item, "offlineCause") == (jsafe::i64(expected, "lastStop") > 0 ? "stop" : "noStop") &&
                          item["health"] == healthy["health"]);
                }
            }
        }
        for (const string bad : {"garbage\n", "[]\n", "null\n", "true\n", "1\n", "1.5\n", "\"text\"\n"}) {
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
            check("token list without tokens explains --open", rc == 0 && error.str().empty() &&
                  output.str() == "no tokens registered (venues cannot connect without one; the\n"
                                  "dashboard answers nobody until an operator is created, unless serve\n"
                                  "runs with --open)\n");
            check("register agent for empty operator list", !mintAgent(d, "app").empty());
            rc = command({"list", "--data", d});
            check("token list without operators explains --open", rc == 0 && error.str().empty() &&
                  output.str().find("operators: none (serve lets nobody into the dashboard until one is created, unless it runs with --open)\n") != string::npos);
            check("register last operator for revoke", !mintOperator(d, "alice", "admin", {}).empty());
            rc = command({"operator", "revoke", "alice", "--data", d});
            check("last operator revoke explains --open", rc == 0 && error.str().empty() &&
                  output.str().find("no operators left: serve lets nobody into the dashboard until one is created, unless it runs with --open\n") != string::npos);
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
        {
            int64_t now = (int64_t)time(nullptr);
            vector<pair<string, Json>> entries = {
                {"absent", {{"name", "alice"}}},
                {"valid", {{"name", "alice"}, {"expires", now + 3600}}},
                {"maximum", {{"name", "alice"}, {"expires", numeric_limits<int64_t>::max()}}},
                {"overflow", {{"name", "alice"}, {"expires", (uint64_t)numeric_limits<int64_t>::max() + 1}}},
                {"expired", {{"name", "alice"}, {"expires", now - 60}}},
                {"zero", {{"name", "alice"}, {"expires", 0}}},
                {"negative", {{"name", "alice"}, {"expires", -1}}},
                {"string", {{"name", "alice"}, {"expires", "0"}}},
                {"null", {{"name", "alice"}, {"expires", nullptr}}},
                {"boolean", {{"name", "alice"}, {"expires", true}}},
                {"fraction", {{"name", "alice"}, {"expires", 1.5}}},
                {"object", {{"name", "alice"}, {"expires", Json::object()}}},
                {"list", {{"name", "alice"}, {"expires", Json::array()}}},
                {"entry", "not an object"},
                {"name type", {{"name", true}, {"expires", "0"}}},
                {"name control", {{"name", "alice\n"}, {"expires", "0"}}},
                {"unsigned", {{"name", "alice"}, {"expires", numeric_limits<uint64_t>::max()}}}
            };
            for (const auto& [label, entry] : entries) {
                TempDir dir;
                string d = dir.data(), op = mintOperator(d, "alice", "admin", {});
                mintOperator(d, "bob", "viewer", {});
                string tok = mintSession(d, "alice"), keep = mintSession(d, "bob");
                string hash = sha::sha256Hex(tok), keepHash = sha::sha256Hex(keep);
                Json sessions = dir.read("sessions");
                sessions[hash] = entry;
                Json unrelated = {{sha::sha256Hex("os-invalid"), {{"name", "bob"}, {"expires", nullptr}}},
                                  {sha::sha256Hex("os-expired"), {{"name", "bob"}, {"expires", 1}}}};
                sessions.update(unrelated);
                auto unchanged = [&](const Json& saved) {
                    for (const auto& [key, value] : unrelated.items())
                        if (!saved.contains(key) || saved[key] != value) return false;
                    return saved[keepHash] == sessions[keepHash];
                };
                bool live = label == "absent" || label == "valid" || label == "maximum";
                bool invalid = !entry.is_object() || (entry.contains("expires") && !entry["expires"].is_number_integer()) ||
                               label == "overflow" || label == "unsigned";
                CodeRoute route(dir.path);
                string log;
                bool verified, routed, preserved, replaced, durable, legacy, reread, revoked, failed = true;
                {
                    CaptureError err;
                    CaptureOutput out;
                    dir.write("sessions", sessions.dump());
                    {
                        SaveSpy spy;
                        verified = verifyOperator(d, tok).has_value() == live;
                        durable = spy.saves == (label == "valid" || label == "maximum" ? vector<SaveSpy::Save>{} :
                            vector<SaveSpy::Save>{{"state/sessions.json", Durability::Durable}});
                    }
                    Json saved = dir.read("sessions");
                    legacy = label != "absent" || jsafe::i64(saved[hash], "expires") > now;
                    preserved = saved.contains(hash) == live && unchanged(saved);
                    dir.write("sessions", sessions.dump());
                    routed = statusIs(route.request("/api/me", "abtoken=" + tok, "", "application/json", "GET"), live ? 200 : 401);
                    saved = dir.read("sessions");
                    preserved = preserved && saved.contains(hash) == live && unchanged(saved);
                    dir.write("sessions", sessions.dump());
                    if (!live) {
                        FailWrite fail(1);
                        failed = !verifyOperator(d, tok) && dir.read("sessions") == sessions;
                    }
                    Json initial = sessions;
                    initial[hash] = {{"name", "alice"}, {"expires", 1}};
                    dir.write("sessions", initial.dump());
                    {
                        SecretReads reads;
                        fileutil::detail::readSecretFileForTest = [&] {
                            if (++reads.calls == 3) dir.write("sessions", sessions.dump());
                        };
                        reread = verifyOperator(d, tok).has_value() == live && reads.calls >= 3;
                    }
                    saved = dir.read("sessions");
                    reread = reread && saved.contains(hash) == live && unchanged(saved);
                    dir.write("sessions", sessions.dump());
                    revoked = revokeSession(d, tok, NoChange::CheckOwed) && unchanged(dir.read("sessions"));
                    dir.write("sessions", sessions.dump());
                    string replacement;
                    replaced = !mintOperator(d, "alice", "admin", {}, nullptr, tok, &replacement).empty() &&
                               !replacement.empty() == live && dir.read("sessions")[keepHash] == sessions[keepHash];
                    log = err.text.str() + out.text.str();
                }
                string line = dir.file("sessions").string() + ": a session of '" + plainText(jsafe::str(entry, "name")) +
                              "' has an expiry that is not valid and is removed";
                check("session expiry verify and route " + label, verified && routed && preserved && legacy && durable);
                check("session expiry is checked again under lock " + label, reread && failed);
                check("session revocation preserves unrelated invalid and expired entries " + label, revoked);
                check("replacement checks the session expiry " + label, replaced);
                check("session expiry diagnostic once " + label, invalid ? log.find(line) != string::npos &&
                      log.find(line) == log.rfind(line) : log.find(line) == string::npos);
                bool privateLog = log.find(op) == string::npos;
                for (const auto& secret : {tok, hash, keep, sha::sha256Hex(keep)})
                    for (size_t i = 0; i + 12 <= secret.size(); ++i)
                        privateLog = privateLog && log.find(secret.substr(i, 12)) == string::npos;
                check("session diagnostics contain no credentials " + label, privateLog);
            }
            TempDir dir;
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            Json sessions = Json::object(), kept = Json::object();
            for (const auto& [label, entry] : entries) {
                string hash = sha::sha256Hex("os-" + secret::mint());
                sessions[hash] = entry;
                if (label == "absent" || label == "valid" || label == "maximum") kept[hash] = entry;
            }
            dir.write("sessions", sessions.dump());
            string log, added;
            bool failed, durable;
            {
                CaptureError err;
                CaptureOutput out;
                { FailWrite fail(1); failed = mintSession(d, "alice").empty() && dir.read("sessions") == sessions; }
                SaveSpy spy;
                added = mintSession(d, "alice");
                durable = spy.saves == vector<SaveSpy::Save>{{"state/sessions.json", Durability::Durable}};
                log = err.text.str() + out.text.str();
            }
            Json saved = dir.read("sessions");
            saved.erase(sha::sha256Hex(added));
            check("session pruning removes only invalid and expired entries with a durable save", failed && durable &&
                  !added.empty() && saved == kept);
        }
        for (size_t common : {size_t(12), size_t(20), size_t(63)}) {
            TempDir dir;
            string d = dir.data(), admin = mintOperator(d, "alice", "admin", {});
            string a(64, 'a'), b = a, c = a;
            b[common] = 'b';
            c[11] = 'c';
            Json shares = {{a, {{"expires", 0}}}, {b, {{"expires", 0}}}, {c, {{"expires", 0}}}};
            dir.write("shares", shares.dump());
            CodeRoute route(dir.path);
            string cookie = "abtoken=" + admin, before = dir.raw("shares");
            Stored how;
            size_t needed = 0;
            check("ambiguous share prefix changes nothing " + to_string(common),
                  !revokeShare(d, a.substr(0, 12), &how, &needed) && how == Stored::Failed &&
                  needed == common + 1 && dir.raw("shares") == before);
            string response = route.request("/api/admin/share/revoke", cookie, Json{{"id", a.substr(0, 12)}}.dump());
            check("ambiguous share route gives exact 409 " + to_string(common), statusIs(response, 409) &&
                  response.substr(response.find("\r\n\r\n") + 4) ==
                  "the id matches more than one share link: give at least " + to_string(common + 1) + " characters" &&
                  dir.raw("shares") == before);
            response = route.request("/api/admin/shares", cookie, "", "application/json", "GET");
            Json listed = replyBody(response);
            set<string> ids;
            for (const auto& item : listed) ids.insert(jsafe::str(item, "id"));
            check("share list supplies distinguishing ids " + to_string(common), statusIs(response, 200) &&
                  ids == set<string>{a.substr(0, common + 1), b.substr(0, common + 1), c.substr(0, 12)});
            for (const auto& item : listed)
                check("dashboard can revoke listed share (id length " + to_string(jsafe::str(item, "id").size()) + ")",
                      statusIs(route.request("/api/admin/share/revoke", cookie, Json{{"id", item["id"]}}.dump()), 200));
            check("all listed shares were removed", dir.read("shares").empty());
        }
        {
            TempDir dir;
            string d = dir.data(), admin = mintOperator(d, "alice", "admin", {});
            string tok = mintShare(d, {}, 0), hash = sha::sha256Hex(tok), prefix = hash.substr(0, 12);
            Json shares = dir.read("shares");
            shares[prefix] = nullptr;
            string control = "bad\n\t'entry-key";
            shares[control] = nullptr;
            string badLong = hash;
            badLong[20] = hash[20] == 'a' ? 'b' : 'a';
            shares[badLong] = nullptr;
            dir.write("shares", shares.dump());
            CodeRoute route(dir.path);
            string cookie = "abtoken=" + admin, log;
            bool refused, listed, revoked;
            {
                CaptureError err;
                CaptureOutput out;
                Stored how;
                size_t needed = 0;
                refused = !revokeShare(d, prefix.substr(0, 11), &how, &needed) &&
                          how == Stored::Failed && needed == 21 && dir.read("shares") == shares;
                auto response = route.request("/api/admin/share/revoke", cookie, Json{{"id", prefix.substr(0, 11)}}.dump());
                refused = refused && statusIs(response, 409) && dir.read("shares") == shares &&
                          response.substr(response.find("\r\n\r\n") + 4) ==
                          "the id matches more than one share link: give at least 21 characters";
                Json links = listShares(d);
                listed = links.size() == 1 && jsafe::str(links[0], "id") == hash.substr(0, 21) &&
                         verifyOperator(d, tok).has_value();
                revoked = revokeShare(d, prefix, &how, &needed) && how == Stored::Ok && needed == 0 &&
                          !dir.read("shares").contains(prefix) && dir.read("shares")[hash] == shares[hash];
                dir.write("shares", shares.dump());
                revoked = revoked && statusIs(route.request("/api/admin/share/revoke", cookie,
                    Json{{"id", prefix}}.dump()), 200) && !dir.read("shares").contains(prefix) &&
                    dir.read("shares")[hash] == shares[hash];
                revoked = revoked && statusIs(route.request("/api/admin/share/revoke", cookie,
                    Json{{"id", jsafe::str(links.at(0), "id")}}.dump()), 200) && !dir.read("shares").contains(hash);
                revoked = revoked && revokeShare(d, badLong.substr(0, 21), &how);
                listShares(d);
                log = err.text.str() + out.text.str();
            }
            check("malformed keys participate in share ambiguity and list ids", refused && listed && revoked);
            for (const auto& id : {prefix, badLong.substr(0, 21), control.substr(0, 12)}) {
                string line = dir.file("shares").string() + ": the entry '" + plainText(id) + "' is not valid and is ignored";
                check("malformed share diagnostic uses safe distinguishing id (length " + to_string(id.size()) + ")",
                      log.find(line) != string::npos && log.find(line) == log.rfind(line));
            }
            check("share diagnostics contain no control-key injection or token", log.find(control.substr(0, 12)) == string::npos &&
                  log.find(tok) == string::npos);
            shares = {{prefix, {{"expires", 0}}}, {hash, {{"expires", 0}}}};
            for (bool throughRoute : {false, true}) {
                dir.write("shares", shares.dump());
                Json links = throughRoute ? replyBody(route.request("/api/admin/shares", cookie, "", "application/json", "GET"))
                                          : listShares(d);
                set<string> ids;
                for (const auto& link : links) ids.insert(jsafe::str(link, "id"));
                check("short stored key and longer key have their own list ids", ids == set<string>{prefix, hash.substr(0, 13)});
                Stored how;
                size_t needed = 0;
                bool removed = throughRoute ? statusIs(route.request("/api/admin/share/revoke", cookie,
                                               Json{{"id", prefix}}.dump()), 200)
                                            : revokeShare(d, prefix, &how, &needed) && how == Stored::Ok && needed == 0;
                check("exact short share key wins " + string(throughRoute ? "through route" : "through function"),
                      removed && dir.read("shares") == Json{{hash, shares[hash]}});
                removed = throughRoute ? statusIs(route.request("/api/admin/share/revoke", cookie,
                                         Json{{"id", hash.substr(0, 13)}}.dump()), 200)
                                       : revokeShare(d, hash.substr(0, 13), &how);
                check("longer share's listed id still revokes it", removed && dir.read("shares").empty());
            }
        }
        for (bool failLock : {false, true}) {
            TempDir dir(true);
            string d = dir.data();
            mintOperator(d, "alice", "admin", {});
            string session = mintSession(d, "alice");
            Json sessions = dir.read("sessions");
            sessions[sha::sha256Hex(session)].erase("expires");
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
                string oauthBefore = dir.raw("oauth");
                unreadable = false;
                check("OAuth grant with missing operators after seen reports unreadable",
                      !oauth::verifyAccess(d, tok, &unreadable) && unreadable);
                oauth::tidy(d);
                check("missing operators after seen keeps the entire OAuth registry", dir.raw("oauth") == oauthBefore);
                TempDir fresh;
                fresh.write("oauth", oauthBefore);
                unreadable = true;
                check("OAuth grant with missing operators is not unreadable",
                      !oauth::verifyAccess(fresh.data(), tok, &unreadable) && !unreadable);
                dir.write("operators", good);
                check("OAuth grant survives missing operators and restoration",
                      oauth::verifyAccess(d, tok, &unreadable).has_value() && !unreadable);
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
        {
            OpenAllowed open;
            TempDir dir;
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
        {
            OpenAllowed open;
            TempDir dir;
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
            TempDir required;
            OpenAllowed closed(false);
            t = mintOperator(required.data(), "alice", "admin", {}, &how, "", &session);
            check("default first operator gets no anonymous session", !t.empty() && how == Stored::Ok && session.empty());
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
                CaptureOutput out;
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
        {
            TempDir dir;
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
        {
            TempDir dir;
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
            TempDir dir;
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
            sessions[hash].erase("expires");
            dir.write("sessions", sessions.dump());
            Stored how;
            check("legacy session with absent expiry can mint", !mintOwnLoginCode(d, "alice", 600, s, &how).empty() &&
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
                  !fs::exists(dir.file("apps")));
        }
        for (bool login : {false, true}) {
            TempDir dir;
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
            OpenAllowed open;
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
                            if (!revokeSession(d, s, NoChange::CheckOwed)) ++refusals;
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
                        bool enabled = signInRequired(d);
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
            check("non-object operator list reports unreadable", ops.empty() && unreadable && signInRequired(d));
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
                    {"created", getTimestampString("%Y-%m-%dT%H:%M:%S")}};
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
                        if (s.empty() || !revokeSession(d, s, NoChange::CheckOwed)) ++errors;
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
