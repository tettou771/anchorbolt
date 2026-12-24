#include "HttpAuth.h"
#include "Serve.h"

#include <algorithm>
#include <iostream>
#include <set>

using namespace std;

namespace httpauth {

namespace {

string trim(const string& s) {
    size_t first = s.find_first_not_of(" \t");
    if (first == string::npos) return "";
    return s.substr(first, s.find_last_not_of(" \t") - first + 1);
}

} // namespace

string cookieValue(const vector<string>& headerLines, const string& name, bool* duplicated) {
    if (duplicated) *duplicated = false;
    bool found = false;
    string value;
    for (const auto& line : headerLines) {
        size_t pos = 0;
        while (pos < line.size()) {
            size_t end = min(line.find(';', pos), line.size());
            string piece = trim(line.substr(pos, end - pos));
            pos = end + 1;
            size_t eq = piece.find('=');
            if (eq == string::npos || trim(piece.substr(0, eq)) != name) continue;
            if (found) {
                if (duplicated) *duplicated = true;
                return "";
            }
            found = true;
            value = trim(piece.substr(eq + 1));
        }
    }
    return value;
}

string cookieValue(const httplib::Request& req, const string& name, bool* duplicated) {
    vector<string> lines;
    size_t count = req.get_header_value_count("Cookie");
    for (size_t i = 0; i < count; ++i) lines.push_back(req.get_header_value("Cookie", "", i));
    return cookieValue(lines, name, duplicated);
}

CookieNames cookieNamesFor(const string& publicUrl) {
    if (publicUrl.rfind("https://", 0) == 0) return {"__Host-abtoken", "__Host-abshare", true};
    return {"abtoken", "abshare", false};
}

string cookieAttributes(const CookieNames& names) {
    return string("; HttpOnly; SameSite=Lax; Path=/") + (names.secure ? "; Secure" : "");
}

const vector<Route>& routeTable() {
    static const vector<Route> table = {
        {"GET", "/", Caller::Public, 0, false, "dashboard shell"},
        {"GET", R"(/assets/[^/]+)", Caller::Public, 0, false, "static assets"},
        {"GET", "/help/notify", Caller::Public, 0, false, "static guide"},
        {"GET", R"(/\.well-known/oauth-protected-resource)", Caller::Public, 0, false, "discovery"},
        {"GET", R"(/\.well-known/oauth-protected-resource/mcp)", Caller::Public, 0, false, "discovery"},
        {"GET", R"(/\.well-known/oauth-authorization-server)", Caller::Public, 0, false, "discovery"},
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
    return svr_.Get(pattern, move(h));
}

httplib::Server& RouteRecorder::Post(const string& pattern, httplib::Server::Handler h) {
    seen_.emplace_back("POST", pattern);
    return svr_.Post(pattern, move(h));
}

httplib::Server& RouteRecorder::Post(const string& pattern, httplib::Server::HandlerWithContentReader h) {
    seen_.emplace_back("POST", pattern);
    return svr_.Post(pattern, move(h));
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

int cmdSelftest(const vector<string>&) {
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
    httplib::Request req;
    req.headers.emplace("Cookie", "a=1");
    req.headers.emplace("Cookie", "abtoken=V");
    check("request reads all cookie headers", cookieValue(req, "abtoken") == "V");
    req.headers.emplace("Cookie", "abtoken=V");
    bool duplicated = false;
    check("request rejects duplicate across headers", cookieValue(req, "abtoken", &duplicated).empty() && duplicated);

    auto secure = cookieNamesFor("https://ops.example.com");
    check("https names and attributes", secure.session == "__Host-abtoken" && secure.share == "__Host-abshare" &&
          secure.secure && cookieAttributes(secure) == "; HttpOnly; SameSite=Lax; Path=/; Secure");
    for (const char* url : {"", "http://localhost:8080"}) {
        auto plain = cookieNamesFor(url);
        check(string("plain names and attributes '") + url + "'", plain.session == "abtoken" && plain.share == "abshare" &&
              !plain.secure && cookieAttributes(plain) == "; HttpOnly; SameSite=Lax; Path=/");
    }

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
    cout << "auth-selftest: " << checks - fails << " passed, " << fails << " failed" << endl;
    return fails ? 1 : 0;
}

} // namespace httpauth
