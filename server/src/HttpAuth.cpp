#include "HttpAuth.h"
#include "OAuth.h"
#include "Serve.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>

using namespace std;

namespace httpauth {

namespace {

// Bound cookie parsing work; exceeding either limit discards ALL cookies.
constexpr size_t kMaxCookieBytes = 64 * 1024;
constexpr size_t kMaxCookiePieces = 300;

struct Cookie {
    string value;
    bool duplicated = false;
};
using Cookies = map<string, Cookie>;

string trim(const string& s) {
    size_t first = s.find_first_not_of(" \t");
    if (first == string::npos) return "";
    return s.substr(first, s.find_last_not_of(" \t") - first + 1);
}

Cookies parseCookies(const vector<string>& headerLines) {
    size_t bytes = 0, pieces = 0;
    for (const auto& line : headerLines) {
        if (line.size() > kMaxCookieBytes - bytes) return {};
        bytes += line.size();
    }
    Cookies cookies;
    for (const auto& line : headerLines) {
        size_t pos = 0;
        while (pos < line.size()) {
            if (++pieces > kMaxCookiePieces) return {};
            size_t end = min(line.find(';', pos), line.size());
            string piece = trim(line.substr(pos, end - pos));
            pos = end + 1;
            size_t eq = piece.find('=');
            if (eq == string::npos) continue;
            auto inserted = cookies.emplace(trim(piece.substr(0, eq)), Cookie{trim(piece.substr(eq + 1))});
            if (!inserted.second) {
                inserted.first->second.value.clear();
                inserted.first->second.duplicated = true;
            }
        }
    }
    return cookies;
}

string lookupCookie(const Cookies& cookies, const string& name, bool* duplicated) {
    auto it = cookies.find(name);
    if (duplicated) *duplicated = it != cookies.end() && it->second.duplicated;
    return it == cookies.end() ? "" : it->second.value;
}

} // namespace

string cookieValue(const vector<string>& headerLines, const string& name, bool* duplicated) {
    return lookupCookie(parseCookies(headerLines), name, duplicated);
}

string cookieValue(const httplib::Request& req, const string& name, bool* duplicated) {
    // httplib handles one request at a time per worker. Cache the parsed map,
    // checking every header's full contents before reuse, without copying or
    // parsing them again. Address/length/first-line checks alone would miss a
    // later header changed by a new request at the same address. Identical
    // headers may safely reuse the map: it holds no authentication decisions.
    struct Cache {
        const httplib::Request* request = nullptr;
        vector<string> lines;
        Cookies cookies;
    };
    thread_local Cache cache;
    auto range = req.headers.equal_range("Cookie");
    size_t bytes = 0, count = 0;
    bool same = cache.request == &req;
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second.size() > kMaxCookieBytes - bytes) {
            cache = {};
            if (duplicated) *duplicated = false;
            return "";
        }
        bytes += it->second.size();
        if (count >= cache.lines.size() || cache.lines[count] != it->second) same = false;
        ++count;
    }
    if (!same || count != cache.lines.size()) {
        cache.request = &req;
        cache.lines.clear();
        for (auto it = range.first; it != range.second; ++it) cache.lines.push_back(it->second);
        cache.cookies = parseCookies(cache.lines);
    }
    return lookupCookie(cache.cookies, name, duplicated);
}

CookieNames cookieNamesFor(const string& publicUrl) {
    if (publicUrl.rfind("https://", 0) == 0) return {"__Host-abtoken", "__Host-abshare", true};
    return {"abtoken", "abshare", false};
}

bool cookieSecure(const CookieNames& names, bool publicUrlSet, bool requestSaysHttps) {
    return names.secure || (!publicUrlSet && requestSaysHttps);
}

string cookieAttributes(const CookieNames& names, bool publicUrlSet, bool requestSaysHttps) {
    return string("; HttpOnly; SameSite=Lax; Path=/") +
           (cookieSecure(names, publicUrlSet, requestSaysHttps) ? "; Secure" : "");
}

const vector<Route>& routeTable() {
    static const vector<Route> table = {
        {"GET", "/", Caller::Public, 0, false, "dashboard shell"},
        {"GET", R"(/assets/[^/]+)", Caller::Public, 0, false, "static assets"},
        {"GET", "/help/notify", Caller::Public, 0, false, "static guide"},
        {"GET", R"(/\.well-known/oauth-protected-resource)", Caller::Public, 0, false, "discovery"},
        {"GET", R"(/\.well-known/oauth-protected-resource/mcp)", Caller::Public, 0, false, "discovery"},
        {"GET", R"(/\.well-known/oauth-authorization-server)", Caller::Public, 0, false, "discovery"},
        {"GET", "/api/login/options", Caller::Public, 0, false, "available dashboard sign-in methods"},
        {"GET", "/auth/oidc/login", Caller::PreAuth, 0, false, "sets state cookie, redirects to issuer"},
        {"GET", "/auth/oidc/callback", Caller::PreAuth, 0, false, "state-changing GET: checks state, exchanges code, signs in"},
        {"POST", "/api/login", Caller::PreAuth, 0, false, "takes a token, sets cookies"},
        {"POST", "/api/login/code", Caller::PreAuth, 0, false, "redeems a code, sets cookies"},
        {"POST", "/api/logout", Caller::PreAuth, 0, false, "ends session, clears cookies"},
        {"GET", "/api/me", Caller::PreAuth, 0, false, "open-mode or caller-specific identity"},
        {"POST", "/api/share/exit", Caller::PreAuth, 0, false, "clears share cookie"},
        {"POST", "/api/v/pair", Caller::PreAuth, 0, false, "redeems a pairing code"},
        {"POST", "/api/v/whoami", Caller::PreAuth, 0, false, "parses JSON before venue token check"},
        {"POST", "/oauth/register", Caller::PreAuth, 0, false, "registers a client"},
        {"GET", "/oauth/authorize", Caller::PreAuth, 0, false, "validates input before session check"},
        {"POST", "/oauth/token", Caller::PreAuth, 0, false, "takes a code or refresh token"},
        {"POST", "/oauth/revoke", Caller::PreAuth, 0, false, "takes a token to revoke"},
        {"POST", "/oauth/consent", Caller::Dashboard, 1, true, "session checked before reading body"},
        {"GET", "/api/ai-clients", Caller::Dashboard, 1, true, "own clients; open mode returns offered=false"},
        {"POST", "/api/ai-clients/revoke", Caller::Dashboard, 1, true, "own grant, or any grant for admin"},
        {"POST", "/api/my/login-code", Caller::Dashboard, 1, false, "requires an operator identity; no shares or open mode"},
        {"POST", "/api/admin/group", Caller::Dashboard, 3, false, ""},
        {"POST", "/api/admin/app/hide", Caller::Dashboard, 3, false, ""},
        {"POST", "/api/app/description", Caller::Dashboard, 2, true, ""},
        {"POST", "/api/app/scheduled-hours", Caller::Dashboard, 2, true, ""},
        {"GET", "/api/tenant", Caller::Dashboard, 1, false, ""},
        {"POST", "/api/tenant/description", Caller::Dashboard, 2, true, ""},
        {"GET", "/api/approvals", Caller::Dashboard, 1, false, "listing; deciding has a separate session gate"},
        {"POST", "/api/approvals/decide", Caller::Dashboard, 2, true, ""},
        {"GET", "/api/admin/sinks", Caller::Dashboard, 3, false, ""},
        {"POST", "/api/admin/sinks", Caller::Dashboard, 3, false, ""},
        {"POST", "/api/admin/sinks/test", Caller::Dashboard, 3, false, ""},
        {"GET", "/api/admin/operators", Caller::Dashboard, 3, false, ""},
        {"POST", "/api/admin/operator/new", Caller::Dashboard, 3, false, ""},
        {"GET", "/api/admin/shares", Caller::Dashboard, 3, false, ""},
        {"POST", "/api/admin/share/new", Caller::Dashboard, 3, false, ""},
        {"POST", "/api/admin/share/revoke", Caller::Dashboard, 3, false, ""},
        {"POST", "/api/admin/operator/revoke", Caller::Dashboard, 3, false, ""},
        {"POST", "/api/admin/operator/scope", Caller::Dashboard, 3, false, ""},
        {"GET", "/api/admin/agents", Caller::Dashboard, 3, false, ""},
        {"POST", "/api/admin/agent/revoke", Caller::Dashboard, 3, false, ""},
        {"POST", "/api/admin/pair-code", Caller::Dashboard, 3, false, ""},
        {"POST", "/api/admin/login-code", Caller::Dashboard, 3, false, ""},
        {"POST", R"(/api/command/([^/]+))", Caller::Dashboard, 2, true, ""},
        {"GET", R"(/api/image/([^/]+)/([^/]+))", Caller::Dashboard, 1, false, ""},
        {"GET", R"(/api/logdays/([^/]+))", Caller::Dashboard, 1, false, ""},
        {"GET", R"(/api/logdownload/([^/]+))", Caller::Dashboard, 1, false, ""},
        {"GET", R"(/api/log/([^/]+))", Caller::Dashboard, 1, false, ""},
        {"GET", R"(/api/alert/([^/]+))", Caller::Dashboard, 1, false, ""},
        {"POST", R"(/api/alert/([^/]+)/clear)", Caller::Dashboard, 2, false, ""},
        {"GET", R"(/api/history/([^/]+))", Caller::Dashboard, 1, false, ""},
        {"GET", "/api/apps", Caller::Dashboard, 1, false, ""},
        {"GET", R"(/api/thumbtimes/([^/]+))", Caller::Dashboard, 1, false, ""},
        {"GET", R"(/api/thumb/([^/]+))", Caller::Dashboard, 1, false, ""},
        {"GET", R"(/api/live/([^/]+))", Caller::Dashboard, 2, false, "liveRefused checks kLiveMinRank"},
        {"GET", R"(/api/live/([^/]+)/stream)", Caller::Dashboard, 2, false, "liveRefused checks kLiveMinRank"},
        {"POST", R"(/api/live/([^/]+)/view)", Caller::Dashboard, 2, false, "liveRefused checks kLiveMinRank"},
        {"POST", R"(/api/input/([^/]+))", Caller::Dashboard, 2, true, ""},
        {"POST", R"(/api/v/([^/]+)/records)", Caller::Venue, 0, false, ""},
        {"POST", R"(/api/v/([^/]+)/log)", Caller::Venue, 0, false, ""},
        {"POST", R"(/api/v/([^/]+)/control)", Caller::Venue, 0, false, ""},
        {"POST", R"(/api/v/([^/]+)/live)", Caller::Venue, 0, false, ""},
        {"POST", "/mcp", Caller::Mcp, 0, false, "open mode admits everyone"},
    };
    return table;
}

const char* callerName(Caller caller) {
    switch (caller) {
    case Caller::Public: return "Public";
    case Caller::PreAuth: return "PreAuth";
    case Caller::Dashboard: return "Dashboard";
    case Caller::Venue: return "Venue";
    case Caller::Mcp: return "Mcp";
    }
    return "unknown";
}

RouteRecorder::RouteRecorder(httplib::Server& svr) : svr_(svr) {}

httplib::Server& RouteRecorder::Get(const string& pattern, httplib::Server::Handler h) {
    seen_.emplace_back("GET", pattern);
    return svr_.Get(pattern, std::move(h));
}

httplib::Server& RouteRecorder::Post(const string& pattern, httplib::Server::Handler h) {
    seen_.emplace_back("POST", pattern);
    return svr_.Post(pattern, std::move(h));
}

httplib::Server& RouteRecorder::Post(const string& pattern, httplib::Server::HandlerWithContentReader h) {
    seen_.emplace_back("POST", pattern);
    return svr_.Post(pattern, std::move(h));
}

const vector<pair<string, string>>& RouteRecorder::seen() const { return seen_; }

vector<string> routeProblems(const vector<pair<string, string>>& seen) {
    set<pair<string, string>> tagged, registered;
    vector<string> problems;
    for (const auto& r : routeTable()) tagged.emplace(r.method, r.pattern);
    for (const auto& r : seen) {
        string name = r.first + " " + r.second;
        if (!tagged.count(r)) problems.push_back("untagged route: " + name);
        if (!registered.insert(r).second) problems.push_back("duplicate route: " + name);
    }
    for (const auto& r : routeTable())
        if (!registered.count({r.method, r.pattern}))
            problems.push_back(string("table entry not registered: ") + r.method + " " + r.pattern);
    return problems;
}

int cmdSelftest(const vector<string>& args) {
    if (args == vector<string>{"--routes"}) {
        for (const auto& r : routeTable())
            cout << r.method << '\t' << r.pattern << '\t' << callerName(r.caller) << '\t'
                 << r.minRole << '\t' << (r.sessionOnly ? 1 : 0) << '\n';
        return 0;
    }
    int checks = 0, fails = 0;
    auto check = [&](const string& what, bool ok) {
        ++checks;
        if (!ok) ++fails;
        (ok ? cout : cerr) << (ok ? "PASS " : "FAIL ") << what << endl;
    };
    struct CookieCase {
        const char* what;
        vector<string> lines;
        const char* name;
        const char* want;
        bool duplicated = false;
    };
    const CookieCase cases[] = {
        {"exact name", {"a=1; abtoken=XYZ; b=2"}, "abtoken", "XYZ"},
        {"suffix only", {"xabtoken=EVIL"}, "abtoken", ""},
        {"suffix before exact", {"xabtoken=EVIL; abtoken=OK"}, "abtoken", "OK"},
        {"suffix after exact", {"abtoken=OK; xabtoken=EVIL"}, "abtoken", "OK"},
        {"prefix only", {"abtokenx=EVIL"}, "abtoken", ""},
        {"contained name", {"xabtokenx=EVIL"}, "abtoken", ""},
        {"host prefix only", {"__Host-abtokenx=EVIL"}, "__Host-abtoken", ""},
        {"host is not plain", {"__Host-abtoken=V"}, "abtoken", ""},
        {"plain is not host", {"abtoken=V"}, "__Host-abtoken", ""},
        {"host exact name", {"abtoken=OLD; __Host-abtoken=V"}, "__Host-abtoken", "V"},
        {"duplicate values differ", {"abtoken=A; abtoken=B"}, "abtoken", "", true},
        {"duplicate values agree", {"abtoken=A; abtoken=A"}, "abtoken", "", true},
        {"duplicate across lines", {"abtoken=A", "abtoken=B"}, "abtoken", "", true},
        {"duplicate empty value", {"abtoken=; abtoken=V"}, "abtoken", "", true},
        {"spaces", {"  abtoken = V ;"}, "abtoken", "V"},
        {"tabs", {"\t abtoken\t=\tV\t;\t"}, "abtoken", "V"},
        {"case sensitive", {"ABTOKEN=V"}, "abtoken", ""},
        {"empty value", {"abtoken="}, "abtoken", ""},
        {"no equals or empty pieces", {";; abtoken ; ;"}, "abtoken", ""},
        {"equals in value", {"abtoken=a=b"}, "abtoken", "a=b"},
        {"no unquote or decode", {"abtoken=\"a%3Db\""}, "abtoken", "\"a%3Db\""},
        {"second header", {"a=1", "abtoken=V"}, "abtoken", "V"},
        {"no headers", {}, "abtoken", ""},
        {"share exact name", {"xabshare=EVIL; abshare=V"}, "abshare", "V"},
        {"host share duplicate", {"__Host-abshare=A", "__Host-abshare=A"}, "__Host-abshare", "", true},
    };
    for (const auto& c : cases) {
        bool duplicated = !c.duplicated;
        string got = cookieValue(c.lines, c.name, &duplicated);
        check(string("cookie ") + c.what, got == c.want && duplicated == c.duplicated);
    }
    for (size_t bytes : {kMaxCookieBytes - 1, kMaxCookieBytes, kMaxCookieBytes + 1}) {
        vector<string> lines = {"abtoken=V", "padding="};
        lines.back() += string(bytes - lines.front().size() - lines.back().size(), 'x');
        bool duplicated = true;
        check("cookie byte limit " + to_string(bytes),
              cookieValue(lines, "abtoken", &duplicated) == (bytes <= kMaxCookieBytes ? "V" : "") && !duplicated);
    }
    for (size_t pieces : {kMaxCookiePieces - 1, kMaxCookiePieces, kMaxCookiePieces + 1}) {
        vector<string> lines = {"abtoken=V", ""};
        for (size_t i = 1; i < pieces; ++i) lines.back() += "x=" + to_string(i) + ";";
        bool duplicated = true;
        check("cookie piece limit " + to_string(pieces),
              cookieValue(lines, "abtoken", &duplicated) == (pieces <= kMaxCookiePieces ? "V" : "") && !duplicated);
    }
    httplib::Request req;
    req.headers.emplace("Cookie", "a=1");
    req.headers.emplace("Cookie", "abtoken=V");
    check("request reads all cookie headers", cookieValue(req, "abtoken") == "V");
    req.headers.emplace("Cookie", "abtoken=V");
    bool duplicated = false;
    check("request rejects duplicate across headers", cookieValue(req, "abtoken", &duplicated).empty() && duplicated);
    req = httplib::Request{};
    req.headers.emplace("Cookie", "a=1");
    req.headers.emplace("Cookie", "abtoken=A; abshare=S");
    check("request cache reads multiple names", cookieValue(req, "abtoken") == "A" && cookieValue(req, "abshare") == "S");
    req = httplib::Request{};
    req.headers.emplace("Cookie", "a=1");
    req.headers.emplace("Cookie", "abtoken=B; abshare=T");
    check("request cache checks later headers with same address and lengths",
          cookieValue(req, "abtoken") == "B" && cookieValue(req, "abshare") == "T");
    req.headers.clear();
    check("request cache forgets removed headers", cookieValue(req, "abtoken").empty());
    req.headers.emplace("Cookie", "abtoken=V");
    req.headers.emplace("Cookie", string(kMaxCookieBytes, 'x'));
    check("request rejects oversized headers", cookieValue(req, "abtoken").empty());
    req.headers.clear();
    string pieces = "abtoken=V;";
    for (size_t i = 0; i < kMaxCookiePieces; ++i) pieces += "x=1;";
    req.headers.emplace("Cookie", pieces);
    check("request rejects too many pieces", cookieValue(req, "abtoken").empty());
    req.headers.clear();
    req.headers.emplace("Cookie", "abtoken=C");
    check("request cache recovers after limits", cookieValue(req, "abtoken") == "C");

    auto secure = cookieNamesFor("https://ops.example.com");
    check("https names and attributes", secure.session == "__Host-abtoken" && secure.share == "__Host-abshare" &&
          secure.secure && cookieAttributes(secure, true, false) == "; HttpOnly; SameSite=Lax; Path=/; Secure");
    for (const char* url : {"", "http://localhost:8080"}) {
        auto plain = cookieNamesFor(url);
        check(string("plain names and attributes '") + url + "'", plain.session == "abtoken" && plain.share == "abshare" &&
              !plain.secure && cookieAttributes(plain, *url != '\0', false) == "; HttpOnly; SameSite=Lax; Path=/");
    }
    for (bool requestSaysHttps : {false, true}) {
        check(string("https public URL Secure with header ") + (requestSaysHttps ? "https" : "absent"),
              cookieSecure(secure, true, requestSaysHttps));
        auto plain = cookieNamesFor("");
        check(string("no public URL Secure with header ") + (requestSaysHttps ? "https" : "absent"),
              cookieSecure(plain, false, requestSaysHttps) == requestSaysHttps &&
              cookieAttributes(plain, false, requestSaysHttps) ==
                  string("; HttpOnly; SameSite=Lax; Path=/") + (requestSaysHttps ? "; Secure" : ""));
    }
    check("http localhost public URL ignores https header",
          !cookieSecure(cookieNamesFor("http://localhost:8080"), true, true));

    auto seen = serveRoutesForSelftest();
    auto problems = routeProblems(seen);
    check("mounted routes match table", problems.empty());
    for (const auto& problem : problems) cerr << problem << endl;
    for (Caller caller : {Caller::Public, Caller::PreAuth, Caller::Dashboard, Caller::Venue, Caller::Mcp}) {
        auto count = count_if(routeTable().begin(), routeTable().end(),
                              [caller](const Route& r) { return r.caller == caller; });
        cout << callerName(caller) << ": " << count << " routes" << endl;
        if (caller == Caller::Public || caller == Caller::PreAuth)
            for (const auto& r : routeTable())
                if (r.caller == caller) cout << "  " << r.method << " " << r.pattern << " — " << r.note << endl;
    }
    auto extra = seen;
    extra.emplace_back("GET", "/api/not-in-table");
    check("untagged route reported", routeProblems(extra) == vector<string>{"untagged route: GET /api/not-in-table"});
    auto missing = seen;
    auto first = missing.front();
    missing.erase(missing.begin());
    check("missing table entry reported", routeProblems(missing) ==
          vector<string>{"table entry not registered: " + first.first + " " + first.second});
    auto twice = seen;
    twice.push_back(first);
    check("duplicate registration reported", routeProblems(twice) ==
          vector<string>{"duplicate route: " + first.first + " " + first.second});
    set<pair<string, string>> unique;
    for (const auto& r : routeTable()) {
        bool valid = r.caller == Caller::Dashboard ? r.minRole >= 1 && r.minRole <= 3
                                                  : r.minRole == 0 && !r.sessionOnly;
        check(string("route tags ") + r.method + " " + r.pattern, valid);
        unique.emplace(r.method, r.pattern);
    }
    check("table entries are unique", unique.size() == routeTable().size());

    // Startup repair uses the real registry shapes and both registry writers.
    try {
        namespace fs = std::filesystem;
        using tc::Json;
        struct TempDir {
            fs::path path;
            ~TempDir() { if (!path.empty()) { error_code ec; fs::remove_all(path, ec); } }
        } temp;
        auto stamp = chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            auto path = fs::temp_directory_path() / ("auth-selftest-" + to_string(stamp) + '-' + to_string(attempt));
            if (fs::create_directory(path)) { temp.path = path; break; }
        }
        if (temp.path.empty()) throw runtime_error("cannot create selftest directory");
        fs::create_directory(temp.path / "config");
        fs::create_directory(temp.path / "state");
        const auto operatorsPath = temp.path / "config" / "operators.json";
        const auto oauthPath = temp.path / "state" / "oauth.json";
        auto write = [](const fs::path& path, const string& text) {
            ofstream out(path, ios::binary);
            out << text;
            out.close();
            if (!out) throw runtime_error("cannot write selftest registry");
        };
        auto read = [](const fs::path& path) {
            ifstream in(path, ios::binary);
            if (!in) throw runtime_error("cannot read selftest registry");
            return string(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
        };
        const string aliceId = "1234567890abcdef", sharedId = "abcdef1234567890";
        const string zeros(16, '0');
        Json operators = Json::object();
        for (const string name : {"alice", "bob", "carol", "dave", "erin"})
            operators[name] = {{"role", "operator"}, {"hash", "stored-hash"}, {"created", 1}};
        operators["alice"]["id"] = aliceId;
        operators["bob"]["id"] = zeros;
        operators["carol"]["id"] = operators["dave"]["id"] = sharedId;
        Json registry = {{"clients", Json::object()}, {"grants", Json::object()}};
        auto grant = [&](const string& id, const string& name, const string& owner, const string& key) {
            registry["clients"][id] = {{"name", name}, {"redirect_uris", Json::array({"https://example.com/cb"})},
                                       {"created", 1}};
            registry["grants"][id] = {{"client", id}, {"clientName", name}, {"redirectHost", "example.com"},
                {"operator", name}, {"operatorId", owner}, {"access", "read"},
                {"created", 1}, {"lastUsed", 1}, {"refreshKey", key},
                {"accessTokens", {{"access-hash", {{"expires", 2}, {"n", 1}}}}},
                {"refreshTokens", {{"refresh-hash", {{"expires", 2}}}}}};
        };
        const string aliceGrant(32, 'a'), bobGrant(32, 'b'), carolGrant(32, 'c');
        grant(aliceGrant, "alice", aliceId, string(64, '1'));
        grant(bobGrant, "bob", zeros, string(64, '2'));
        grant(carolGrant, "carol", sharedId, string(64, '3'));
        grant(string(32, '0'), "alice", aliceId, string(64, '4'));
        grant(string(32, 'd'), "alice", aliceId, string(64, '0'));
        write(operatorsPath, operators.dump(2) + "\n");
        write(oauthPath, registry.dump(2) + "\n");
        auto repaired = oauth::repairIdentifiers(temp.path.string());
        check("identifier repair counts", repaired.status == Stored::Ok &&
              repaired.operatorsRegenerated == 3 && repaired.grantsRemoved == 4);
        string operatorsBytes = read(operatorsPath), oauthBytes = read(oauthPath);
        Json after = Json::parse(operatorsBytes), grants = Json::parse(oauthBytes);
        check("normal operator unchanged", after["alice"] == operators["alice"]);
        set<string> ids{aliceId, sharedId, zeros};
        check("operator without an id is left for later", after["erin"] == operators["erin"]);
        for (const string name : {"bob", "carol", "dave"}) {
            string id = after[name].value("id", "");
            check("fresh identifier for " + name, id.size() == 16 &&
                  id.find_first_not_of("0123456789abcdef") == string::npos && ids.insert(id).second);
            Json expected = operators[name];
            expected["id"] = id;
            check("operator fields preserved for " + name, after[name] == expected);
        }
        check("only normal grant remains, unchanged", grants["grants"].size() == 1 &&
              grants["grants"][aliceGrant] == registry["grants"][aliceGrant]);
        check("grant removal updates client idle time", grants["clients"][bobGrant].contains("idleSince") &&
              grants["clients"][carolGrant].contains("idleSince"));
        auto again = oauth::repairIdentifiers(temp.path.string());
        check("identifier repair is idempotent", again.status == Stored::Ok &&
              again.operatorsRegenerated == 0 && again.grantsRemoved == 0 &&
              read(operatorsPath) == operatorsBytes && read(oauthPath) == oauthBytes);

        write(operatorsPath, "{broken operators\n");
        write(oauthPath, "{broken oauth\n");
        auto corrupt = oauth::repairIdentifiers(temp.path.string());
        check("unreadable registries left intact", corrupt.status == Stored::Ok &&
              corrupt.operatorsRegenerated == 0 && corrupt.grantsRemoved == 0 &&
              read(operatorsPath) == "{broken operators\n" && read(oauthPath) == "{broken oauth\n");
        fs::remove(operatorsPath);
        fs::remove(oauthPath);
        auto missingRegistries = oauth::repairIdentifiers(temp.path.string());
        check("missing registries stay missing", missingRegistries.status == Stored::Ok &&
              missingRegistries.operatorsRegenerated == 0 && missingRegistries.grantsRemoved == 0 &&
              !fs::exists(operatorsPath) && !fs::exists(oauthPath));
    } catch (const exception& e) {
        check(string("identifier repair: ") + e.what(), false);
    }
    cout << "auth-selftest: " << checks - fails << " passed, " << fails << " failed" << endl;
    return fails ? 1 : 0;
}

} // namespace httpauth
