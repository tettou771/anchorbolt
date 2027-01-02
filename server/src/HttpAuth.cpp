#include "common/JsonSafe.h"
#include "HttpAuth.h"
#include "OAuth.h"
#include "Serve.h"
#include "ServeInternal.h"
#include "common/Frames.h"
#include "common/Proto.h"
#include "common/Version.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <thread>

using namespace std;

namespace httpauth {

namespace {

struct OpenAllowed {
    explicit OpenAllowed(bool on = true) { token::setOpenAllowed(on); }
    ~OpenAllowed() { token::setOpenAllowed(false); }
};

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

namespace {
// Timed routes require Content-Length: httplib reads chunk framing and trailers
// without calling the receiver, so a chunked body cannot enforce this deadline.
constexpr size_t kSmallBody = 16 * 1024;      // Credentials, OAuth forms and live view preferences.
constexpr int kBodySeconds = 10;             // Bound pre-sign-in, dashboard and OAuth form body reads.
constexpr size_t kDashboardBody = 64 * 1024;  // Settings, descriptions, schedules and identity scopes.
constexpr size_t kToolBody = 1024 * 1024;     // MCP and dashboard tool arguments may be large.
constexpr size_t kInputBody = 256 * 1024;     // Up to 64 input calls in one request.
constexpr size_t kLiveBody = 10 * 1024 * 1024; // Two 4 MiB images plus frame headers.
constexpr size_t kVenueBody = serveimpl::kMaxPayloadBytes; // Records plus framing and multiple large results.
constexpr size_t kLogBody = 2 * 1024 * 1024;  // Hard 256 KiB log slabs, up to 6x JSON escaping plus metadata.
constexpr size_t kSinkBody = serveimpl::kMaxPayloadBytes;  // Whole saved sink lists and unbounded templates.
} // namespace

const vector<Route>& routeTable() {
    static const vector<Route> table = {
        {"GET", "/", Caller::Public, 0, false, "dashboard shell", 0, 0},
        {"GET", R"(/assets/[^/]+)", Caller::Public, 0, false, "static assets", 0, 0},
        {"GET", "/help/notify", Caller::Public, 0, false, "static guide", 0, 0},
        {"GET", R"(/\.well-known/oauth-protected-resource)", Caller::Public, 0, false, "discovery", 0, 0},
        {"GET", R"(/\.well-known/oauth-protected-resource/mcp)", Caller::Public, 0, false, "discovery", 0, 0},
        {"GET", R"(/\.well-known/oauth-authorization-server)", Caller::Public, 0, false, "discovery", 0, 0},
        {"GET", "/api/login/options", Caller::Public, 0, false, "available dashboard sign-in methods", 0, 0},
        {"GET", "/auth/oidc/login", Caller::PreAuth, 0, false, "sets state cookie, redirects to issuer", 0, 0},
        {"GET", "/auth/oidc/callback", Caller::PreAuth, 0, false, "state-changing GET: checks state, exchanges code, signs in", 0, 0},
        {"POST", "/api/login", Caller::PreAuth, 0, false, "takes a token, sets cookies", kSmallBody, kBodySeconds},
        {"POST", "/api/login/code", Caller::PreAuth, 0, false, "redeems a code, sets cookies", kSmallBody, kBodySeconds},
        {"POST", "/api/logout", Caller::PreAuth, 0, false, "ends session, clears cookies", 0, 0},
        {"GET", "/api/me", Caller::PreAuth, 0, false, "open-mode or caller-specific identity", 0, 0},
        {"POST", "/api/share/exit", Caller::PreAuth, 0, false, "clears share cookie", 0, 0},
        {"POST", "/api/v/pair", Caller::PreAuth, 0, false, "redeems a pairing code", kSmallBody, kBodySeconds},
        {"POST", "/api/v/whoami", Caller::PreAuth, 0, false, "parses JSON before venue token check", kSmallBody, kBodySeconds},
        {"POST", "/oauth/register", Caller::PreAuth, 0, false, "registers a client", kSmallBody, kBodySeconds},
        {"GET", "/oauth/authorize", Caller::PreAuth, 0, false, "validates input before session check", 0, 0},
        {"POST", "/oauth/token", Caller::PreAuth, 0, false, "takes a code or refresh token", kSmallBody, kBodySeconds},
        {"POST", "/oauth/revoke", Caller::PreAuth, 0, false, "takes a token to revoke", kSmallBody, kBodySeconds},
        {"POST", "/oauth/consent", Caller::Dashboard, 1, true, "session checked before reading body", kSmallBody, kBodySeconds},
        {"GET", "/api/ai-clients", Caller::Dashboard, 1, true, "own clients; open mode returns offered=false", 0, 0},
        {"POST", "/api/ai-clients/revoke", Caller::Dashboard, 1, true, "own grant, or any grant for admin", kSmallBody, kBodySeconds},
        {"POST", "/api/my/login-code", Caller::Dashboard, 1, false, "requires an operator identity; no shares or open mode", 0, 0},
        {"POST", "/api/admin/group", Caller::Dashboard, 3, false, "", kDashboardBody, kBodySeconds},
        {"POST", "/api/admin/app/hide", Caller::Dashboard, 3, false, "", kDashboardBody, kBodySeconds},
        {"POST", "/api/app/description", Caller::Dashboard, 2, true, "", kDashboardBody, kBodySeconds},
        {"POST", "/api/app/scheduled-hours", Caller::Dashboard, 2, true, "", kDashboardBody, kBodySeconds},
        {"GET", "/api/e2e", Caller::Dashboard, 1, true, "signed-in dashboard only", 0, 0},
        {"POST", "/api/e2e/enable", Caller::Dashboard, 3, true, "all apps", kDashboardBody, kBodySeconds},
        {"POST", "/api/e2e/statements", Caller::Dashboard, 3, true, "all apps", kDashboardBody, kBodySeconds},
        {"GET", "/api/tenant", Caller::Dashboard, 1, false, "", 0, 0},
        {"POST", "/api/tenant/description", Caller::Dashboard, 2, true, "", kDashboardBody, kBodySeconds},
        {"GET", "/api/approvals", Caller::Dashboard, 1, false, "listing; deciding has a separate session gate", 0, 0},
        {"POST", "/api/approvals/decide", Caller::Dashboard, 2, true, "", kDashboardBody, kBodySeconds},
        {"GET", "/api/admin/sinks", Caller::Dashboard, 3, false, "", 0, 0},
        {"POST", "/api/admin/sinks", Caller::Dashboard, 3, false, "", kSinkBody, kBodySeconds},
        {"POST", "/api/admin/sinks/test", Caller::Dashboard, 3, false, "", kSinkBody, kBodySeconds},
        {"GET", "/api/admin/operators", Caller::Dashboard, 3, false, "", 0, 0},
        {"POST", "/api/admin/operator/new", Caller::Dashboard, 3, false, "", kDashboardBody, kBodySeconds},
        {"GET", "/api/admin/shares", Caller::Dashboard, 3, false, "", 0, 0},
        {"POST", "/api/admin/share/new", Caller::Dashboard, 3, false, "", kDashboardBody, kBodySeconds},
        {"POST", "/api/admin/share/revoke", Caller::Dashboard, 3, false, "", kDashboardBody, kBodySeconds},
        {"POST", "/api/admin/operator/revoke", Caller::Dashboard, 3, false, "", kDashboardBody, kBodySeconds},
        {"POST", "/api/admin/operator/scope", Caller::Dashboard, 3, false, "", kDashboardBody, kBodySeconds},
        {"GET", "/api/admin/agents", Caller::Dashboard, 3, false, "", 0, 0},
        {"POST", "/api/admin/agent/revoke", Caller::Dashboard, 3, false, "", kDashboardBody, kBodySeconds},
        {"POST", "/api/admin/pair-code", Caller::Dashboard, 3, false, "", kDashboardBody, kBodySeconds},
        {"POST", "/api/admin/login-code", Caller::Dashboard, 3, false, "", kDashboardBody, kBodySeconds},
        {"POST", R"(/api/command/([^/]+))", Caller::Dashboard, 2, true, "", kToolBody, kBodySeconds},
        {"GET", R"(/api/image/([^/]+)/([^/]+))", Caller::Dashboard, 1, false, "", 0, 0},
        {"GET", R"(/api/logdays/([^/]+))", Caller::Dashboard, 1, false, "", 0, 0},
        {"GET", R"(/api/days/([^/]+))", Caller::Dashboard, 1, false, "", 0, 0},
        {"GET", R"(/api/logdownload/([^/]+))", Caller::Dashboard, 1, false, "", 0, 0},
        {"GET", R"(/api/log/([^/]+)/clear)", Caller::Dashboard, 2, false, "", 0, 0},
        {"POST", R"(/api/log/([^/]+)/clear)", Caller::Dashboard, 2, true, "", kSmallBody, kBodySeconds},
        {"GET", R"(/api/log/([^/]+))", Caller::Dashboard, 1, false, "", 0, 0},
        {"GET", R"(/api/alert/([^/]+))", Caller::Dashboard, 1, false, "", 0, 0},
        {"POST", R"(/api/alert/([^/]+)/clear)", Caller::Dashboard, 2, false, "", 0, 0},
        {"GET", R"(/api/history/([^/]+))", Caller::Dashboard, 1, false, "", 0, 0},
        {"GET", "/api/apps", Caller::Dashboard, 1, false, "", 0, 0},
        {"GET", R"(/api/thumbtimes/([^/]+))", Caller::Dashboard, 1, false, "", 0, 0},
        {"GET", R"(/api/thumb/([^/]+))", Caller::Dashboard, 1, false, "", 0, 0},
        {"GET", R"(/api/live/([^/]+))", Caller::Dashboard, 2, false, "liveRefused checks kLiveMinRank", 0, 0},
        {"GET", R"(/api/live/([^/]+)/stream)", Caller::Dashboard, 2, false, "liveRefused checks kLiveMinRank", 0, 0},
        {"POST", R"(/api/live/([^/]+)/view)", Caller::Dashboard, 2, false, "liveRefused checks kLiveMinRank", kSmallBody, kBodySeconds},
        {"POST", R"(/api/input/([^/]+))", Caller::Dashboard, 2, true, "", kInputBody, kBodySeconds},
        {"POST", R"(/api/v/([^/]+)/records)", Caller::Venue, 0, false, "", kVenueBody, 0},
        {"POST", R"(/api/v/([^/]+)/log)", Caller::Venue, 0, false, "", kLogBody, 0},
        {"POST", R"(/api/v/([^/]+)/control)", Caller::Venue, 0, false, "", kVenueBody, 0},
        {"POST", R"(/api/v/([^/]+)/live)", Caller::Venue, 0, false, "", kLiveBody, 0},
        {"POST", "/mcp", Caller::Mcp, 0, false, "open mode admits everyone", kToolBody, 0},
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

const Route* findRoute(const string& method, const string& pattern) {
    for (const auto& r : routeTable())
        if ((method == "HEAD" ? "GET" : method) == r.method && pattern == r.pattern) return &r;
    return nullptr;
}

BodyRefusalThrottle::BodyRefusalThrottle(Clock now) : now_(std::move(now)) {}

size_t BodyRefusalThrottle::record(int status) {
    lock_guard<mutex> lock(mutex_);
    auto now = now_();
    auto& w = windows_[status];
    ++w.count;
    if (w.logged && now - w.last < chrono::minutes(1)) return 0;
    size_t count = w.count;
    w.count = 0;
    w.last = now;
    w.logged = true;
    return count;
}

void logBodyRefusal(const httplib::Request& req, const httplib::Response& res) {
    const char* reason = nullptr;
    switch (res.status) {
    case 400:
        if (res.body.find("this endpoint takes no request body") != string::npos)
            reason = "endpoint takes no request body";
        break;
    case 408: reason = "request body timeout"; break;
    case 411: reason = "body without Content-Length"; break;
    case 413: reason = "request body too large"; break;
    }
    if (!reason) return;
    static BodyRefusalThrottle throttle;
    size_t count = throttle.record(res.status);
    if (!count) return;
    const auto* route = findRoute(req.method, req.matched_route);
    // Only table patterns enter logs, never a path, query or credential from the client.
    string last = route ? string(route->method) + " " + route->pattern : "an unmatched route";
    tc::logWarning("anchorbolt") << "refused " << count << " request(s) in the last minute with "
        << res.status << " (" << reason << "), last on " << last;
}

namespace {
using BodyClock = function<chrono::steady_clock::time_point()>;

// Both POST forms use this reader. Its clock starts on the first read, not
// while the handler checks headers. A stalled recv has httplib's 5 s timeout,
// so a timed body takes at most bodySec + that per-read timeout.
class BoundedBody {
public:
    BoundedBody(const Route& route, const httplib::ContentReader& reader,
                BodyClock now = [] { return chrono::steady_clock::now(); })
        : route_(route), reader_(reader), now_(std::move(now)) {}

    httplib::ContentReader reader() {
        return httplib::ContentReader(
            [this](httplib::ContentReceiver receive) {
                start();
                return finish(reader_(receiver(std::move(receive))));
            },
            [this](httplib::FormDataHeader header, httplib::ContentReceiver receive) {
                start();
                return finish(reader_(std::move(header), receiver(std::move(receive))));
            });
    }
    int status = 0;

private:
    void start() {
        if (!started_) { started_ = true; start_ = now_(); }
    }
    bool withinTime() {
        if (!status && route_.bodySec > 0 && now_() - start_ >= chrono::seconds(route_.bodySec))
            status = 408;
        return !status;
    }
    httplib::ContentReceiver receiver(httplib::ContentReceiver receive) {
        return [this, receive](const char* data, size_t n) {
            if (!withinTime()) return false;
            if (n > route_.maxBody - bytes_) { status = 413; return false; }
            bytes_ += n;
            return receive(data, n);
        };
    }
    bool finish(bool ok) {
        if (!withinTime()) return false;
        if (!ok) status = route_.bodySec > 0 ? 408 : 400;
        return ok;
    }
    const Route& route_;
    const httplib::ContentReader& reader_;
    BodyClock now_;
    chrono::steady_clock::time_point start_{};
    bool started_ = false;
    size_t bytes_ = 0;
};

void plainRefusal(const httplib::Request&, httplib::Response& res, int status, const string& message) {
    res.status = status;
    res.set_content(message, "text/plain");
}

void bodyRefusal(const Refusal& refusal, const Route& route, const httplib::Request& req,
                 httplib::Response& res, int status) {
    string message = status == 413 ? "request body over the " + to_string(route.maxBody) + " byte limit"
                   : status == 408 ? "request body not received within " + to_string(route.bodySec) + " s"
                   : "could not read the request body (" + to_string(route.maxBody) + " byte limit)";
    // Replace any body, provider or content headers the handler set before
    // noticing that the read failed; retain unrelated response headers.
    res.set_content_provider(0, "text/plain", httplib::ContentProvider{});
    res.headers.erase("Content-Length");
    res.headers.erase("Content-Encoding");
    res.headers.erase("Transfer-Encoding");
    refusal(req, res, status, message);
}

// A raw ContentReader otherwise silently switches to multipart parsing on
// Content-Type, bypassing the raw receiver. Count the entire wire body here;
// restore the original headers before the handler checks its content type.
class RawBodyHeaders {
public:
    explicit RawBodyHeaders(const httplib::Request& req) {
        if (!req.is_multipart_form_data()) return;
        // httplib owns a mutable Request; only its handler view is const.
        auto& headers = const_cast<httplib::Request&>(req).headers;
        auto range = headers.equal_range("Content-Type");
        for (auto it = range.first; it != range.second; ++it) saved_.emplace_back(&it->second, it->second);
        for (auto& item : saved_) *item.first = "application/octet-stream";
    }
    ~RawBodyHeaders() {
        for (auto& item : saved_) item.first->swap(item.second);
    }
private:
    vector<pair<string*, string>> saved_;
};

httplib::Server::HandlerWithContentReader bufferedPost(const Route& route, httplib::Server::Handler h,
                                                       Refusal refusal, BodyClock now = [] {
                                                           return chrono::steady_clock::now();
                                                       }) {
    return [route, h, refusal, now](const httplib::Request& req, httplib::Response& res,
                                   const httplib::ContentReader& reader) {
        // httplib owns a mutable Request; its handler API exposes it as const.
        string& body = const_cast<httplib::Request&>(req).body;
        body.clear();
        if (route.maxBody) {
            BoundedBody bounded(route, reader, now);
            bool ok;
            {
                RawBodyHeaders raw(req);
                ok = bounded.reader()([&body](const char* data, size_t n) {
                    body.append(data, n);
                    return true;
                });
            }
            if (!ok) { bodyRefusal(refusal, route, req, res, bounded.status); return; }
        }
        h(req, res);
    };
}

httplib::Server::HandlerWithContentReader streamingPost(const Route& route,
        httplib::Server::HandlerWithContentReader h, Refusal refusal,
        BodyClock now = [] { return chrono::steady_clock::now(); }) {
    return [route, h, refusal, now](const httplib::Request& req, httplib::Response& res,
                                   const httplib::ContentReader& reader) {
        httplib::ContentReader rawReader([&](httplib::ContentReceiver receive) {
            RawBodyHeaders raw(req);
            return reader(std::move(receive));
        }, [&](httplib::FormDataHeader, httplib::ContentReceiver) {
            // No route accepts decoded multipart forms; their callbacks omit
            // framing bytes, so they cannot enforce this wire-body policy.
            return false;
        });
        BoundedBody bounded(route, rawReader, now);
        h(req, res, bounded.reader());
        if (bounded.status) bodyRefusal(refusal, route, req, res, bounded.status);
    };
}
} // namespace

RouteRecorder::RouteRecorder(httplib::Server& svr) : svr_(svr), refusal_(plainRefusal) {}

void RouteRecorder::setRefusal(Refusal refusal) { refusal_ = std::move(refusal); }

void RouteRecorder::gate(const string& method, const string& pattern, Gate check) {
    if (!gates_.emplace(make_pair(method, pattern), std::move(check)).second)
        throw logic_error("duplicate route gate: " + method + " " + pattern);
    for (auto& r : seen_) if (r.first == method && r.second == pattern) r.hasGate = true;
}

const map<pair<string, string>, Gate>& RouteRecorder::gates() const { return gates_; }

httplib::Server& RouteRecorder::Get(const string& pattern, httplib::Server::Handler h) {
    seen_.push_back({"GET", pattern, HandlerKind::Get, gates_.count({"GET", pattern}) != 0});
    return svr_.Get(pattern, std::move(h));
}

httplib::Server& RouteRecorder::Post(const string& pattern, httplib::Server::Handler h) {
    const auto* route = findRoute("POST", pattern);
    if (!route) throw logic_error("route not in table: POST " + pattern);
    seen_.push_back({"POST", pattern, HandlerKind::WrappedPost, gates_.count({"POST", pattern}) != 0});
    return svr_.Post(pattern, bufferedPost(*route, std::move(h), refusal_));
}

httplib::Server& RouteRecorder::Post(const string& pattern, httplib::Server::HandlerWithContentReader h) {
    const auto* route = findRoute("POST", pattern);
    if (!route) throw logic_error("route not in table: POST " + pattern);
    seen_.push_back({"POST", pattern, HandlerKind::ContentReaderPost, gates_.count({"POST", pattern}) != 0});
    return svr_.Post(pattern, streamingPost(*route, std::move(h), refusal_));
}

const vector<Registration>& RouteRecorder::seen() const { return seen_; }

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

vector<string> routeProblems(const vector<Registration>& seen) {
    vector<pair<string, string>> names;
    for (const auto& r : seen) names.emplace_back(r.first, r.second);
    auto problems = routeProblems(names);
    for (const auto& r : seen) {
        const auto* route = findRoute(r.first, r.second);
        if (!route) continue;
        bool needsGate = route->caller == Caller::Dashboard || route->caller == Caller::Venue ||
                         route->caller == Caller::Mcp;
        if (r.hasGate != needsGate) problems.push_back("wrong gate policy: " + r.first + " " + r.second);
        if ((r.first == "GET") != (r.kind == HandlerKind::Get))
            problems.push_back("wrong handler kind: " + r.first + " " + r.second);
    }
    return problems;
}

namespace {
// Raw HTTP probes send headers without the promised body, so an early reply
// proves that neither a read nor 100 Continue was needed. No httplib internals.
string rawRequest(int port, const string& request, int seconds = 5, bool* eof = nullptr) {
    if (eof) *eof = false;
    struct Socket {
        socket_t fd = socket(AF_INET, SOCK_STREAM, 0);
        ~Socket() {
            if (fd == INVALID_SOCKET) return;
#ifdef _WIN32
            closesocket(fd);
#else
            close(fd);
#endif
        }
    } sock;
    if (sock.fd == INVALID_SOCKET) return "";
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons((uint16_t)port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(sock.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) return "";
    auto deadline = chrono::steady_clock::now() + chrono::seconds(seconds);
    auto ready = [&](bool writing) {
        auto left = chrono::duration_cast<chrono::microseconds>(deadline - chrono::steady_clock::now()).count();
        if (left <= 0) return false;
        timeval wait{};
        wait.tv_sec = static_cast<decltype(wait.tv_sec)>(left / 1000000);
        wait.tv_usec = static_cast<decltype(wait.tv_usec)>(left % 1000000);
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(sock.fd, &fds);
        return select((int)sock.fd + 1, writing ? nullptr : &fds, writing ? &fds : nullptr, nullptr, &wait) > 0;
    };
    size_t sent = 0;
    while (sent < request.size() && ready(true)) {
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif
        auto n = send(sock.fd, request.data() + sent, (int)(request.size() - sent), flags);
        if (n <= 0) return "";
        sent += (size_t)n;
    }
    if (sent != request.size()) return "";
    string reply;
    char data[4096];
    while (ready(false)) {
        auto n = recv(sock.fd, data, sizeof(data), 0);
        if (n == 0 && eof) *eof = true;
        if (n <= 0) break;
        reply.append(data, (size_t)n);
        if (reply.size() > 64 * 1024) break;
    }
    return reply;
}

optional<httplib::Response> rawResponse(const string& raw) {
    auto end = raw.find("\r\n\r\n");
    if (end == string::npos) return nullopt;
    istringstream headers(raw.substr(0, end + 2));
    httplib::Response res;
    string line, version;
    getline(headers, line);
    istringstream status(line);
    if (!(status >> version >> res.status) || version != "HTTP/1.1") return nullopt;
    while (getline(headers, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto colon = line.find(':');
        if (colon == string::npos) return nullopt;
        res.set_header(line.substr(0, colon), trim(line.substr(colon + 1)));
    }
    res.body = raw.substr(end + 4);
    if (!res.has_header("Content-Length") || res.get_header_value_u64("Content-Length") != res.body.size())
        return nullopt;
    return res;
}
} // namespace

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
    // The argument matrix uses the mounted gates without opening a listener.
    try {
        struct TempDir {
            fs::path path;
            ~TempDir() { if (!path.empty()) { error_code ec; fs::remove_all(path, ec); } }
        } temp;
        auto stamp = chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            auto path = fs::temp_directory_path() / ("auth-default-" + to_string(stamp) + '-' + to_string(attempt));
            if (fs::create_directory(path)) { temp.path = path; break; }
        }
        if (temp.path.empty()) throw runtime_error("cannot create auth matrix directory");
        struct MatrixServer : httplib::Server {
            string loginOptions() {
                string request = "GET /api/login/options HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
                httplib::detail::BufferStream stream;
                stream.write(request.data(), request.size());
                bool closed = false;
                if (!process_request(stream, "127.0.0.1", 12345, "127.0.0.1", 80, true, closed, {}))
                    throw runtime_error("login options request");
                return stream.get_buffer().substr(request.size());
            }
        };
        const vector<vector<string>> flags = {{}, {"--open"}, {"--require-auth"},
                                             {"--open", "--require-auth"}, {"--require-auth", "--open"}};
        for (int operators : {0, 1}) for (size_t f = 0; f < flags.size(); ++f) {
            fs::path dir = temp.path / (to_string(operators) + '-' + to_string(f));
            string label = "operators=" + to_string(operators) + (flags[f].empty() ? " no flag" : "");
            for (const auto& flag : flags[f]) label += " " + flag;
            string before;
            if (operators) {
                fs::create_directories(dir / "config");
                fs::create_directory(dir / "state");
                if (token::mintOperator(dir.string(), "admin", "admin", {}).empty())
                    throw runtime_error("cannot mint matrix operator");
                ifstream in(dir / "config/operators.json");
                before.assign(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
            }
            serveimpl::ServeOptions opt;
            auto args = flags[f];
            args.insert(args.end(), {"--data", dir.string()});
            ostringstream error;
            struct Capture {
                streambuf* previous;
                explicit Capture(ostringstream& out) : previous(cerr.rdbuf(out.rdbuf())) {}
                ~Capture() { cerr.rdbuf(previous); }
            };
            bool parsed;
            {
                Capture capture(error);
                parsed = serveimpl::parseArgs(args, opt);
            }
            check(label + " parse", parsed == (f < 3));
            if (operators) {
                ifstream in(dir / "config/operators.json");
                string after{istreambuf_iterator<char>(in), istreambuf_iterator<char>()};
                check(label + " parsing preserves registry", after == before);
            } else check(label + " parsing writes no data", !fs::exists(dir));
            check(label + " diagnostic", error.str() == (f < 3 ? "" :
                  "anchorbolt-server serve: --open and --require-auth contradict each other\n"));
            if (!parsed) continue;  // contradictory options never reach the gate
            OpenAllowed open(opt.open);
            fs::create_directories(dir / "config");
            fs::create_directory(dir / "state");
            string agent = token::mintAgent(dir.string(), "matrix");
            if (agent.empty()) throw runtime_error("cannot mint matrix agent");
            MatrixServer svr;
            RouteRecorder routes(svr);
            serveimpl::mountRoutes(svr, routes, opt, dir);
            auto answers = [&](const string& state, int status, bool setup) {
                for (const auto& route : vector<pair<string, string>>{
                        {"GET", "/api/apps"}, {"GET", "/api/admin/operators"},
                        {"POST", "/api/admin/operator/new"}, {"POST", "/api/admin/share/new"}, {"POST", "/mcp"}}) {
                    httplib::Request req;
                    req.method = route.first;
                    req.path = route.second;
                    httplib::Response res;
                    res.status = 200;
                    bool refused = routes.gates().at(route)(req, res);
                    check(label + " " + state + " " + route.second,
                          refused == (status != 200) && res.status == status);
                }
                string options = svr.loginOptions();
                auto end = options.find("\r\n\r\n");
                auto json = jsafe::parse(end == string::npos ? "" : options.substr(end + 4));
                check(label + " " + state + " public login options", options.rfind("HTTP/1.1 200 ", 0) == 0 &&
                      !routes.gates().count({"GET", "/api/login/options"}) &&
                      json.is_object() && json.contains("operators") == setup &&
                      (!setup || json["operators"] == false));
                httplib::Request req;
                req.method = "POST";
                req.path = "/api/v/matrix/control";
                regex pattern(R"(/api/v/([^/]+)/control)");
                regex_match(req.path, req.matches, pattern);
                req.set_header("Authorization", "Bearer " + agent);
                req.set_header("Content-Type", "application/json");
                httplib::Response res;
                check(label + " " + state + " venue token admitted",
                      !routes.gates().at({"POST", R"(/api/v/([^/]+)/control)"})(req, res));
            };
            answers("initial", opt.open && !operators ? 200 : 401, !opt.open && !operators);
            if (operators) {
                fs::rename(dir / "config/operators.json", dir / "saved-operators");
                answers("seen then missing", 500, false);
                fs::rename(dir / "saved-operators", dir / "config/operators.json");
                check(label + " revoke last", token::revokeOperator(dir.string(), "admin") == Stored::Ok);
                answers("last revoked", opt.open ? 200 : 401, !opt.open);
            }
            if (!operators && f < 2) {
                for (const string entry : {"null", "[]", "\"invalid\"", "42", "true", "{}",
                        R"({"role":null,"created":42,"scope":"app:one","hash":[],"id":false,"oidc":[]})",
                        R"({"role":[],"created":false,"scope":{},"hash":42,"id":{},"oidc":{"iss":42,"sub":[]}})",
                        R"({"role":42,"created":{},"scope":false,"hash":null,"id":[],"oidc":{"iss":[],"sub":false}})"}) {
                    { ofstream out(dir / "config/operators.json"); out << "{\"alice\":" << entry << "}"; }
                    vector<token::OperatorIdChange> changed;
                    check(label + " malformed entry startup repair " + entry,
                          token::repairOperatorIds(dir.string(), changed) == Stored::Ok && changed.empty());
                    bool unreadable = false;
                    tc::Json listed = token::listOperators(dir.string(), &unreadable);
                    tc::Json expected = tc::Json::array({{{"name", "alice"}, {"role", "viewer"},
                                                  {"created", ""}, {"scope", tc::Json::array()}}});
                    if (jsafe::parse(entry).contains("scope")) expected[0]["scopeInvalid"] = true;
                    check(label + " malformed entry list " + entry, !unreadable && listed == expected);
                    check(label + " malformed entry startup " + entry,
                          serveimpl::signInStartupText(dir, opt.open, !listed.empty(), unreadable) ==
                          (opt.open ? "--open: operators are registered, so a sign-in is required now. If the last operator is revoked, anyone who can reach this port becomes admin; remove --open to stay closed" : ""));
                    check(label + " malformed entry requires sign-in " + entry, token::signInRequired(dir.string()));
                    answers("malformed entry " + entry, 401, false);
                    check(label + " malformed entry refuses credential " + entry,
                          !token::verifyOperator(dir.string(), "op-invalid", &unreadable) && !unreadable);
                    check(label + " malformed entry refuses session " + entry,
                          token::sessionForCredential(dir.string(), "op-invalid").empty());
                    string bob = token::mintOperator(dir.string(), "bob", "admin", {});
                    check(label + " valid credential beside malformed entry " + entry,
                          !bob.empty() && token::verifyOperator(dir.string(), bob).has_value() &&
                          !token::sessionForCredential(dir.string(), bob).empty());
                }
            }
            { ofstream out(dir / "config/operators.json"); out << "{unreadable"; }
            answers("unreadable", 500, false);
        }
        fs::path root = fs::absolute(".").root_path();
        for (const string name : {"anchorbolt-data", "anchorbolt data"}) {
            fs::path dir = root / name;
            string path = dir.string();
            string command = "\nanchorbolt-server token operator new <name> --role admin --data " +
                             (name == "anchorbolt data" ? "\"" + path + "\"" : path) + "\n";
            string text = serveimpl::signInStartupText(dir, false, false, false);
            check("closed startup command " + name, text.find(command) != string::npos &&
                  text.find("no operators yet: the dashboard and its API answer nobody until one is created. Create the first one with:") == 0 &&
                  text.find("--open runs without a sign-in") != string::npos &&
                  text.find("venues are unaffected") != string::npos && text.find("No restart is needed") != string::npos);
            check("startup command strips trailing separator " + name,
                  serveimpl::signInStartupText(dir / "", false, false, false) == text);
        }
        check("startup command preserves root separator",
              serveimpl::signInStartupText(root, false, false, false).find("--data " + root.string() + "\n") != string::npos);
        string relative = serveimpl::signInStartupText("anchorbolt data", false, false, false);
        check("startup command makes relative data path absolute",
              relative.find(fs::absolute("anchorbolt data").string()) != string::npos);
#ifndef _WIN32
        check("startup command quotes shell metacharacters",
              serveimpl::signInStartupText(root / "anchorbolt-$data;test", false, false, false).find(
                  "--data \"/anchorbolt-\\$data;test\"\n") != string::npos);
#endif
        check("open startup warning", serveimpl::signInStartupText(temp.path, true, false, false) ==
              "--open: no sign-in, anyone who can reach this port is admin (see --bind)");
        check("open with operators startup warning", serveimpl::signInStartupText(temp.path, true, true, false) ==
              "--open: operators are registered, so a sign-in is required now. If the last operator is revoked, anyone who can reach this port becomes admin; remove --open to stay closed");
        check("closed with operators startup quiet", serveimpl::signInStartupText(temp.path, false, true, false).empty());
        check("unreadable startup error", serveimpl::signInStartupText(temp.path, true, false, true) ==
              "the operator registry cannot be read: dashboard access is refused");
        check("required to open warning", serveimpl::signInTransitionText(true, false, false) ==
              "no operator is registered and serve runs with --open: no sign-in from now on, anyone who can reach this port is admin");
        check("open to required notice", serveimpl::signInTransitionText(false, true, false) ==
              "the first operator was created: a sign-in is required from now on");
        check("open to unreadable notice", serveimpl::signInTransitionText(false, true, true) ==
              "the operator registry cannot be read: a sign-in is required from now on");
        for (bool required : {false, true}) for (bool unreadable : {false, true})
            check("unchanged sign-in state is quiet " + to_string(required) + " " + to_string(unreadable),
                  serveimpl::signInTransitionText(required, required, unreadable).empty());
    } catch (const exception& e) {
        check(string("sign-in default matrix: ") + e.what(), false);
    }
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

    for (const string method : {"GET", "POST"}) {
        const auto* route = findRoute(method, R"(/api/log/([^/]+)/clear)");
        check(method + " clear log needs operator; POST needs session and small body",
              route && route->caller == Caller::Dashboard && route->minRole == 2 &&
              route->sessionOnly == (method == "POST") &&
              route->maxBody == (method == "POST" ? kSmallBody : 0) &&
              route->bodySec == (method == "POST" ? kBodySeconds : 0));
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

    {
        httplib::Server svr;
        RouteRecorder routes(svr);
        serveimpl::mountRoutes(svr, routes, serveimpl::ServeOptions{}, fs::path("auth-selftest-unused"));
        check("mounted handler kinds and gates match table", routeProblems(routes.seen()).empty());
        size_t noBody = 0, sized = 0, timed = 0;
        for (const auto& r : routeTable()) {
            check(string("body policy ") + r.method + " " + r.pattern,
                  (string(r.method) != "GET" || r.maxBody == 0) &&
                  r.maxBody <= serveimpl::kMaxPayloadBytes && r.bodySec >= 0 &&
                  (!(r.caller == Caller::PreAuth || r.caller == Caller::Public ||
                     (r.caller == Caller::Dashboard && string(r.method) == "POST")) || !r.maxBody || r.bodySec > 0));
            if (!r.maxBody) ++noBody;
            else if (r.bodySec) ++timed;
            else ++sized;
        }
        cout << "Body policies: " << noBody << " no body, " << sized << " sized, " << timed << " sized+timed" << endl;
        for (const auto& r : routes.seen()) {
            const auto* entry = findRoute(r.first, r.second);
            bool needsGate = entry && (entry->caller == Caller::Dashboard || entry->caller == Caller::Venue ||
                                       entry->caller == Caller::Mcp);
            check("gate and handler " + r.first + " " + r.second,
                  r.hasGate == needsGate && (r.first == "GET" ? r.kind == HandlerKind::Get :
                      r.kind == HandlerKind::WrappedPost || r.kind == HandlerKind::ContentReaderPost));
        }
    }

    {
        chrono::steady_clock::time_point now{};
        BodyRefusalThrottle throttle([&] { return now; });
        check("body refusal first logs", throttle.record(411) == 1);
        now += chrono::seconds(30);
        check("body refusal within minute counts", throttle.record(411) == 0);
        check("body refusal statuses independent", throttle.record(413) == 1);
        now += chrono::seconds(30);
        check("body refusal next minute logs pending count", throttle.record(411) == 2);
        check("body refusal resets pending count", throttle.record(411) == 0);
        now += chrono::minutes(1);
        check("body refusal next window count", throttle.record(411) == 2);
    }
    {
        using namespace serveimpl;
        const uint64_t workers = baseWorkerCount(2);
        const size_t queued = kQueuedPerWorker * workers;
        const int held = 32;
        const uint64_t base = workers + queued + kFileMargin;
        const uint64_t need = base + held;
        auto enough = fileLimitPlan(2, held, need, need);
        check("file limit enough already", enough.soft == need && enough.queued == queued &&
              enough.held == held && !enough.shrunk && !enough.insufficient);
        auto raised = fileLimitPlan(2, held, 64, need);
        check("file limit raise fixes it", raised.soft == need && raised.queued == queued &&
              raised.held == held && !raised.shrunk && !raised.insufficient);
        auto heldShrunk = fileLimitPlan(2, held, 64, need - 20);
        check("file limit shrinks held alone", heldShrunk.soft == need - 20 && heldShrunk.queued == queued &&
              heldShrunk.held == held - 20 && !heldShrunk.shrunk && !heldShrunk.insufficient);
        auto shrunk = fileLimitPlan(2, held, 64, base - 20);
        check("file limit held zero then queue shrinks", shrunk.soft == base - 20 &&
              shrunk.held == 0 && shrunk.queued == queued - 20 && shrunk.shrunk && !shrunk.insufficient);
        auto floor = fileLimitPlan(2, held, 16, 32);
        check("file limit workers do not fit: floor and warning", floor.soft == 32 && floor.held == 0 &&
              floor.queued == kMinQueued && floor.shrunk && floor.insufficient);
        auto unlimited = fileLimitPlan(2, held, UINT64_MAX, UINT64_MAX);
        check("file limit RLIM_INFINITY", unlimited.soft == UINT64_MAX && unlimited.queued == queued &&
              unlimited.held == held && !unlimited.shrunk && !unlimited.insufficient);
        auto unlimitedHard = fileLimitPlan(2, held, 64, UINT64_MAX);
        check("file limit unlimited hard raises only to need", unlimitedHard.soft == need &&
              unlimitedHard.held == held && unlimitedHard.queued == queued &&
              !unlimitedHard.shrunk && !unlimitedHard.insufficient);
        auto failedRaise = fileLimitPlan(2, held, base - 20, base - 20);
        check("file limit failed raise uses actual soft", failedRaise.soft == base - 20 &&
              failedRaise.held == 0 && failedRaise.queued == queued - 20 &&
              failedRaise.shrunk && !failedRaise.insufficient);
        auto noHeld = fileLimitPlan(2, 0, base, base);
        check("file limit holding disabled", noHeld.held == 0 && noHeld.queued == queued &&
              noHeld.soft == base && !noHeld.shrunk && !noHeld.insufficient);
        cout << "File limits: 9 arithmetic cases (auth-selftest)" << endl;
    }
    {
        using namespace serveimpl;
        struct BacklogCase { int threads; size_t queued; int held, expected; };
        for (const auto& c : vector<BacklogCase>{{1, 0, 0, 128}, {2, 0, 0, 128}, {8, 0, 0, 192}, {256, 0, 0, 3168},
                                               {8, 80, 0, 144}, {8, 16, 0, 128}, {8, 0, 256, 448}, {4, 0, 32, 176},
                                               {1, 16, 8, 128}}) {
            check("listen backlog pool, held polls and queue", listenBacklog(c.threads, c.queued, c.held) == c.expected);
        }
        struct TextCase { optional<int> cap; const char* name; const char* expected; };
        for (const auto& c : vector<TextCase>{
                {nullopt, "", "listen backlog 192"},
                {4096, "net.core.somaxconn", "listen backlog 192"},
                {192, "net.core.somaxconn", "listen backlog 192"},
                {128, "net.core.somaxconn", "listen backlog 192 (net.core.somaxconn allows 128)"},
                {128, "kern.ipc.somaxconn", "listen backlog 192 (kern.ipc.somaxconn allows 128)"}}) {
            check("listen backlog cap text", listenBacklogText(192, c.cap, c.name) == c.expected);
        }
        cout << "Listen backlog: 9 arithmetic and 5 text cases (auth-selftest)" << endl;
    }
    serveimpl::serveListenerSelftest(check);
    {
        using namespace serveimpl;
        check("task limit shrinks held polls", heldForTasks(4, 256, 92) == 32);
        check("task limit exactly fits", heldForTasks(4, 32, 92) == 32);
        check("task limit below base", heldForTasks(4, 256, 48) == 0);
        check("task limit enough", heldForTasks(4, 256, 500) == 256);
        check("task limit at base", heldForTasks(4, 256, 60) == 0);
        check("task limit zero", heldForTasks(4, 256, 0) == 0);
        check("task limit unlimited", heldForTasks(4, 256, UINT64_MAX) == 256);
        check("task limit holding disabled", heldForTasks(4, 0, 92) == 0);
        cout << "Task limits: 8 arithmetic cases (auth-selftest)" << endl;
    }
#ifdef __linux__
    try {
        using namespace serveimpl;
        struct TempDir {
            fs::path path;
            ~TempDir() { if (!path.empty()) { error_code ec; fs::remove_all(path, ec); } }
        } temp;
        auto stamp = chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            auto path = fs::temp_directory_path() / ("auth-cgroup-" + to_string(stamp) + '-' + to_string(attempt));
            if (fs::create_directory(path)) { temp.path = path; break; }
        }
        if (temp.path.empty()) throw runtime_error("cannot create cgroup test directory");
        auto parent = temp.path / "parent";
        auto child = parent / "child";
        fs::create_directories(child);
        auto write = [](const fs::path& dir, const string& value, const string& name = "pids.max") {
            ofstream out(dir / name);
            out << value << '\n';
            out.close();
            if (!out) throw runtime_error("cannot write cgroup test limit");
        };
        const string group = "0::/parent/child\n";
        write(temp.path, "200");
        write(parent, "96");
        write(child, "160");
        check("cgroup parent is smallest", cgroupTasksLeft(group, temp.path) == 96);
        write(parent, "80", "pids.current");
        check("cgroup parent tasks left is smallest", cgroupTasksLeft(group, temp.path) == 16);
        write(child, "150", "pids.current");
        check("cgroup child tasks left is smallest", cgroupTasksLeft(group, temp.path) == 10);
        write(temp.path, "195", "pids.current");
        check("cgroup root tasks left is smallest", cgroupTasksLeft(group, temp.path) == 5);
        fs::remove(temp.path / "pids.current");
        fs::remove(child / "pids.current");
        for (const string value : {"96", "100"}) {
            write(parent, value, "pids.current");
            check("cgroup parent exhausted " + value, cgroupTasksLeft(group, temp.path) == 0);
        }
        for (const string value : {"garbage", "80 extra", "-1", "18446744073709551616", ""}) {
            write(parent, value, "pids.current");
            check("cgroup invalid current " + value, cgroupTasksLeft(group, temp.path) == 96);
        }
        fs::remove(parent / "pids.current");
        fs::create_directory(parent / "pids.current");
        check("cgroup unreadable current", cgroupTasksLeft(group, temp.path) == 96);
        fs::remove(parent / "pids.current");
        write(child, "64");
        check("cgroup child is smallest", cgroupTasksLeft(group, temp.path) == 64);
        write(temp.path, "32");
        check("cgroup root is smallest", cgroupTasksLeft(group, temp.path) == 32);
        check("cgroup process at root", cgroupTasksLeft("0::/\n", temp.path) == 32);
        check("cgroup no unified line", cgroupTasksLeft("1:pids:/parent/child\n", temp.path) == UINT64_MAX);
        check("cgroup empty membership", cgroupTasksLeft("", temp.path) == UINT64_MAX);
        check("cgroup parent traversal ignored",
              cgroupTasksLeft("0::/parent/../parent/child\n", temp.path) == UINT64_MAX);
        check("cgroup leading parent traversal ignored",
              cgroupTasksLeft("0::/../parent/child\n", temp.path) == UINT64_MAX);
        for (const auto& dir : {temp.path, parent, child}) write(dir, "max");
        check("cgroup unlimited everywhere", cgroupTasksLeft(group, temp.path) == UINT64_MAX);
        for (const string value : {"garbage", "96junk", "96 extra", "-1", "+96", "18446744073709551616", ""}) {
            write(child, value);
            check("cgroup invalid limit " + value, cgroupTasksLeft(group, temp.path) == UINT64_MAX);
        }
        write(parent, "96");
        write(child, "garbage");
        check("cgroup invalid child keeps parent limit", cgroupTasksLeft(group, temp.path) == 96);
        for (const auto& dir : {temp.path, parent, child}) fs::remove(dir / "pids.max");
        check("cgroup missing limits", cgroupTasksLeft(group, temp.path) == UINT64_MAX);
        write(parent, "96");
        check("cgroup missing child keeps parent limit", cgroupTasksLeft(group, temp.path) == 96);
        check("cgroup skips legacy line",
              cgroupTasksLeft("1:pids:/elsewhere\n" + group, temp.path) == 96);
    } catch (const exception& e) {
        check(string("cgroup limits: ") + e.what(), false);
    }
#else
    cout << "SKIP cgroup task limits: 31 checks (Linux only)" << endl;
#endif

    // Fake chunks and a clock advanced by the reader exercise both POST
    // adapters, including a handler that overwrites an aborted read's reply.
    struct BodyCase {
        const char* name;
        vector<string> chunks;
        vector<int> seconds;
        bool readOk;
        int status;
        int bodySec = 10;
    };
    for (const auto& c : vector<BodyCase>{
            {"exact limit", {"1234"}, {0}, true, 200},
            {"limit plus one in one chunk", {"12345"}, {0}, true, 413},
            {"limit plus one in many chunks", {"12", "34", "5"}, {0, 1, 2}, true, 413},
            {"deadline between chunks", {"12", "34"}, {0, 11}, true, 408},
            {"deadline at boundary", {"12", "34"}, {0, 10}, true, 408},
            {"timed mid-body read error", {"12"}, {0}, false, 408},
            {"timed first-byte read error", {}, {}, false, 408},
            {"untimed mid-body read error", {"12"}, {0}, false, 400, 0},
            {"untimed first-byte read error", {}, {}, false, 400, 0},
            {"empty body", {}, {}, true, 200}}) {
        for (bool streaming : {false, true}) {
            Route route{"POST", "/api/login", Caller::PreAuth, 0, false, "test", 4, c.bodySec};
            chrono::steady_clock::time_point now{};
            httplib::ContentReader fake([&](httplib::ContentReceiver receive) {
                for (size_t i = 0; i < c.chunks.size(); ++i) {
                    now = chrono::steady_clock::time_point{} + chrono::seconds(c.seconds[i]);
                    if (!receive(c.chunks[i].data(), c.chunks[i].size())) return false;
                }
                if (!c.readOk) now += chrono::seconds(5);
                return c.readOk;
            }, {});
            httplib::Request request;
            httplib::Response response;
            bool called = false;
            string received;
            if (streaming) {
                auto handler = streamingPost(route, [&](auto&, auto& res, const auto& reader) {
                    bool ok = reader([&](const char* data, size_t n) { received.append(data, n); return true; });
                    called = ok;
                    res.status = ok ? 200 : 400;  // Like OAuth readBody's read-error branch.
                    res.set_content("handler content", "application/json");
                }, plainRefusal, [&] { return now; });
                handler(request, response, fake);
            } else {
                auto handler = bufferedPost(route, [&](auto& req, auto& res) {
                    called = true;
                    received = req.body;
                    res.status = 200;
                }, plainRefusal, [&] { return now; });
                handler(request, response, fake);
            }
            check(string(streaming ? "content reader " : "buffered reader ") + c.name,
                  response.status == c.status && called == (c.status == 200) &&
                  (c.status != 200 || received == (c.chunks.empty() ? "" : "1234")) &&
                  (c.status == 200 || response.get_header_value("Content-Type") == "text/plain") &&
                  (c.status != 413 || response.body == "request body over the 4 byte limit") &&
                  (c.status != 408 || response.body == "request body not received within 10 s"));
        }
    }

    {
        Route route{"POST", "/api/logout", Caller::PreAuth, 0, false, "test", 0, 0};
        bool read = false, called = false;
        httplib::ContentReader fake([&](auto) { read = true; return false; }, {});
        httplib::Request request;
        request.body = "old body";
        httplib::Response response;
        bufferedPost(route, [&](auto& req, auto&) { called = req.body.empty(); }, plainRefusal)(request, response, fake);
        check("bodyless POST calls handler with empty body without reading", called && !read);
    }

    // Exercise the mounted routes on loopback in both registry modes, with
    // viewer, admin, share and agent credentials against the real gates.
    for (bool openMode : {false, true}) {
        OpenAllowed open(openMode);
        try {
            struct TempDir {
                fs::path path;
                ~TempDir() { if (!path.empty()) { error_code ec; fs::remove_all(path, ec); } }
            } temp;
            auto stamp = chrono::steady_clock::now().time_since_epoch().count();
            for (int attempt = 0; attempt < 100; ++attempt) {
                auto path = fs::temp_directory_path() / ("auth-gates-" + to_string(stamp) + '-' + to_string(attempt));
                if (fs::create_directory(path)) { temp.path = path; break; }
            }
            if (temp.path.empty()) throw runtime_error("cannot create gate test directory");
            fs::create_directory(temp.path / "config");
            fs::create_directory(temp.path / "state");
            fs::create_directory(temp.path / "apps");
            string dir = temp.path.string();
            string viewer, adminSession;
            if (!openMode) {
                if (token::mintOperator(dir, "admin", "admin", {}).empty() ||
                    token::mintOperator(dir, "viewer", "viewer", {}).empty())
                    throw runtime_error("cannot mint test operators");
                adminSession = token::mintSession(dir, "admin");
                viewer = token::mintSession(dir, "viewer");
                if (adminSession.rfind("os-", 0) != 0 || viewer.rfind("os-", 0) != 0)
                    throw runtime_error("cannot mint test sessions");
            } else viewer = "os-expired-viewer";
            string share = token::mintShare(dir, {"app:gate-a"}, 600);
            string agent = token::mintAgent(dir, "gate-a");
            if (share.empty() || agent.empty()) throw runtime_error("cannot mint test share or agent");

            httplib::Server svr;
            atomic<int> probeCalls{0};
            // Instrument a public GET before mounting; the real pre-request
            // hook still runs against this route's table entry.
            svr.Get("/api/login/options", [&](auto&, auto& res) { ++probeCalls; res.set_content("probe", "text/plain"); });
            RouteRecorder routes(svr);
            serveimpl::ServeOptions opt;
            opt.threads = 2;
            atomic<bool> precheck{true};
            serveimpl::mountRoutes(svr, routes, opt, temp.path, {}, &precheck);
            int port = svr.bind_to_any_port("127.0.0.1");
            if (port < 0) throw runtime_error("cannot listen on 127.0.0.1");
            struct Running {
                httplib::Server& server;
                thread worker;
                ~Running() {
                    server.stop();
                    if (worker.joinable()) worker.join();
                }
            } running{svr, thread([&] { svr.listen_after_bind(); })};
            svr.wait_until_ready();
            if (!svr.is_running()) throw runtime_error("cannot listen on 127.0.0.1");
            httplib::Client client("127.0.0.1", port);
            client.set_connection_timeout(5);
            client.set_read_timeout(5);
            client.set_write_timeout(5);
            client.set_max_timeout(chrono::seconds(5));
            string label = openMode ? "open" : "closed";
            struct CredentialCase { const char* name; string cookie, bearer, app; bool wrongType = false; };
            vector<CredentialCase> credentials = {
                {"none", "", "", "gate-a"},
                {"garbage cookie", "abtoken=garbage", "", "gate-a"},
                {"garbage bearer", "", "garbage", "gate-a"},
                {"viewer session", "abtoken=" + viewer, "", "gate-a"},
                {"share", "abshare=" + share, "", "gate-a"},
                {"share over viewer", "abshare=" + share + "; abtoken=" + viewer, "", "gate-a"},
                {"agent wrong app", "", agent, "gate-b"},
                {"agent wrong content type", "", agent, "gate-a", true},
            };
            for (const auto& route : routeTable()) {
                if (route.caller != Caller::Dashboard && route.caller != Caller::Venue && route.caller != Caller::Mcp)
                    continue;
                for (const auto& cred : credentials) {
                    httplib::Request request;
                    request.method = route.method;
                    request.path = route.pattern;
                    for (size_t at; (at = request.path.find("([^/]+)")) != string::npos;)
                        request.path.replace(at, 7, cred.app);
                    request.set_header("Connection", "close");
                    if (!cred.cookie.empty()) request.set_header("Cookie", cred.cookie);
                    if (!cred.bearer.empty()) request.set_header("Authorization", "Bearer " + cred.bearer);
                    string type = "application/json";
                    bool framed = route.caller == Caller::Venue &&
                                  (request.path.find("/records") != string::npos || request.path.find("/live") != string::npos);
                    if (framed) type = frames::kContentType;
                    if (cred.wrongType) type = "text/plain";
                    request.set_header("Content-Type", type);
                    if (framed) {
                        tc::Json batch = proto::fields(proto::processRange(), proto::processRange().min);
                        batch["version"] = kAnchorboltVersion;
                        string header = batch.dump();
                        header.resize(4096 - 8, ' ');
                        frames::append(request.body, header);
                    } else request.body = "{}";
                    // In open mode these otherwise valid defaults would
                    // create a share or clear a tenant description. Fail
                    // input validation after the gate, before any write.
                    if (openMode && request.path == "/api/admin/share/new") request.body = R"({"days":"invalid"})";
                    if (openMode && request.path == "/api/tenant/description") request.body = R"({"text":"\u0001"})";
                    request.body.resize(4096, ' ');
                    precheck = false;
                    auto after = client.send(request);
                    bool credentialRefusal = after && (after->status == 401 || after->status == 403);
                    // Credential refusals must arrive without the promised 4096
                    // bytes in 3 s. An admitting gate would wait for the body (or
                    // hit the no-body policy), so cannot pass by handler agreement.
                    // Other cases send full bodies in both runs; bodyless routes
                    // use an empty body once their credential check has admitted it.
                    if (!credentialRefusal && !route.maxBody) {
                        request.body.clear();
                        after = client.send(request);
                    }
                    precheck = true;
                    optional<httplib::Response> before;
                    if (credentialRefusal) {
                        string headers = request.method + " " + request.path + " HTTP/1.1\r\nHost: 127.0.0.1:" +
                                         to_string(port) + "\r\nContent-Length: 4096\r\n";
                        for (const auto& h : request.headers) headers += h.first + ": " + h.second + "\r\n";
                        auto start = chrono::steady_clock::now();
                        before = rawResponse(rawRequest(port, headers + "\r\n", 3));
                        if (chrono::steady_clock::now() - start > chrono::seconds(3)) before.reset();
                    } else {
                        auto response = client.send(request);
                        if (response) before = *response;
                    }
                    bool same = before && after && before->status == after->status &&
                                before->get_header_value("WWW-Authenticate") == after->get_header_value("WWW-Authenticate") &&
                                (before->status < 400 || before->status >= 500 || before->body == after->body);
                    check("gate agreement " + label + " " + route.method + " " + route.pattern + " / " + cred.name, same);
                    if (!same) cerr << "  precheck=" << (before ? to_string(before->status) + " " + before->body : "no reply")
                                    << "; handler=" << (after ? to_string(after->status) + " " + after->body : "no reply") << endl;
                }
            }
            const dashboard::File* script = nullptr;
            for (size_t i = 0; i < dashboard::kFileCount; ++i)
                if (string(dashboard::kFiles[i].name) == "dashboard.js") script = &dashboard::kFiles[i];
            check("dashboard script embedded " + label, script != nullptr);
            if (script) {
                string content(reinterpret_cast<const char*>(script->data), script->size);
                auto full = client.Get(script->path);
                auto head = client.Head(script->path);
                auto headRange = client.Head(script->path, httplib::Headers{{"Range", "bytes=11-42"}});
                auto range = client.Get(script->path, httplib::Headers{{"Range", "bytes=11-42"}});
                auto multi = client.Get(script->path, httplib::Headers{{"Range", "bytes=11-42,51-82"}});
                check("dashboard provider full body " + label, full && full->status == 200 &&
                      full->body == content && full->get_header_value_u64("Content-Length") == script->size);
                check("dashboard provider HEAD " + label, head && head->status == 200 &&
                      head->body.empty() && head->get_header_value_u64("Content-Length") == script->size &&
                      head->get_header_value("Accept-Ranges") == "none");
                check("dashboard provider HEAD with Range " + label, headRange && headRange->status == 200 &&
                      headRange->body.empty() && headRange->get_header_value_u64("Content-Length") == script->size &&
                      headRange->get_header_value("Accept-Ranges") == "none" && !headRange->has_header("Content-Range"));
                check("dashboard provider Range " + label, range && range->status == 200 &&
                      range->body == content && range->get_header_value_u64("Content-Length") == script->size &&
                      !range->has_header("Content-Range"));
                check("dashboard provider multiple ranges " + label, multi && multi->status == 200 &&
                      multi->body == content && multi->get_header_value_u64("Content-Length") == script->size &&
                      !multi->has_header("Content-Range"));
            }
            string host = "Host: 127.0.0.1:" + to_string(port) + "\r\nConnection: close\r\n";
            auto get = client.Get("/api/login/options");
            int calls = probeCalls;
            check("GET probe handler runs " + label, get && get->status == 200 && calls == 1);
            auto reply = rawRequest(port, "GET /api/login/options HTTP/1.1\r\n" + host +
                                   "Content-Length: 5\r\n\r\nhello");
            check("GET body refused before handler " + label,
                  reply.rfind("HTTP/1.1 400 ", 0) == 0 && probeCalls == calls &&
                  reply.find("this endpoint takes no request body") != string::npos);
            reply = rawRequest(port, "HEAD /api/login/options HTTP/1.1\r\n" + host +
                               "Content-Length: 5\r\n\r\n");
            check("HEAD body refused before handler " + label,
                  reply.rfind("HTTP/1.1 400 ", 0) == 0 && probeCalls == calls);
            reply = rawRequest(port, "POST /api/login HTTP/1.1\r\n" + host +
                               "Transfer-Encoding: chunked\r\nContent-Type: application/json\r\n\r\n2\r\n{}\r\n0\r\n\r\n");
            check("chunked timed body refused " + label, reply.rfind("HTTP/1.1 411 ", 0) == 0 &&
                  reply.find("this endpoint needs a Content-Length body") != string::npos);
            string liveView = "POST /api/live/gate-a/view HTTP/1.1\r\n" + host +
                              "Cookie: abtoken=" + adminSession + "\r\n";
            reply = rawRequest(port, liveView +
                               "Transfer-Encoding: chunked\r\nContent-Type: application/json\r\n\r\n4001\r\n" +
                               string(kSmallBody + 1, 'x') + "\r\n0\r\n\r\n");
            check("chunked signed-in dashboard body refused " + label, reply.rfind("HTTP/1.1 411 ", 0) == 0 &&
                  reply.find("this endpoint needs a Content-Length body") != string::npos);
            reply = rawRequest(port, "POST /api/login HTTP/1.1\r\n" + host +
                               "Content-Type: application/json\r\nContent-Length: 20000\r\n\r\n");
            check("login length refused without reading " + label, reply.rfind("HTTP/1.1 413 ", 0) == 0 &&
                  reply.find("request body over the 16384 byte limit") != string::npos);
            reply = rawRequest(port, liveView +
                               "Transfer-Encoding: chunked\r\nContent-Type: multipart/form-data; boundary=test\r\n\r\n4001\r\n" +
                               string(kSmallBody + 1, 'x') + "\r\n0\r\n\r\n");
            check("multipart cannot bypass timed body policy " + label, reply.rfind("HTTP/1.1 411 ", 0) == 0 &&
                  reply.find("this endpoint needs a Content-Length body") != string::npos);
            reply = rawRequest(port, "POST /api/login HTTP/1.1\r\n" + host +
                               "Content-Type: multipart/form-data; boundary=test\r\nContent-Length: 10\r\n\r\n--test--\r\n");
            check("raw read restores handler content type " + label, reply.rfind("HTTP/1.1 415 ", 0) == 0 &&
                  reply.find("Content-Type: application/json required") != string::npos);
            reply = rawRequest(port, "POST /api/v/gate-a/live HTTP/1.1\r\n" + host +
                               "Authorization: Bearer " + agent + "\r\nContent-Type: " + frames::kContentType +
                               "\r\nContent-Length: " + to_string(kLiveBody + 1) + "\r\n\r\n");
            check("venue route limit keeps JSON error " + label, reply.rfind("HTTP/1.1 413 ", 0) == 0 &&
                  reply.find("request body over the " + to_string(kLiveBody) + " byte limit") != string::npos &&
                  reply.find("\"error\":\"too_large\"") != string::npos);
            auto oauthError = [&](const string& wire, int status, const string& message) {
                auto response = rawResponse(rawRequest(port, wire, 7));
                auto body = response ? jsafe::parse(response->body) : tc::Json();
                return response && response->status == status &&
                       response->get_header_value("Content-Type") == "application/json" &&
                       response->get_header_value("Cache-Control") == "no-store" &&
                       response->get_header_value("Pragma") == "no-cache" &&
                       body == tc::Json{{"error", "invalid_request"}, {"error_description", message}};
            };
            check("OAuth bodyless refusal shape " + label,
                  oauthError("GET /oauth/authorize HTTP/1.1\r\n" + host + "Content-Length: 5\r\n\r\n", 400,
                             "this endpoint takes no request body"));
            string oauthPost = "POST /oauth/token HTTP/1.1\r\n" + host +
                               "Content-Type: application/x-www-form-urlencoded\r\n";
            check("OAuth chunked refusal shape " + label,
                  oauthError(oauthPost + "Transfer-Encoding: chunked\r\n\r\n", 411,
                             "this endpoint needs a Content-Length body"));
            check("OAuth oversized refusal shape " + label,
                  oauthError(oauthPost + "Content-Length: 20000\r\n\r\n", 413,
                             "request body over the 16384 byte limit"));
            if (!openMode) {
                auto e2eError = [&](const string& wire, int status, const string& message) {
                    auto response = rawResponse(rawRequest(port, wire, 7));
                    auto body = response ? jsafe::parse(response->body) : tc::Json();
                    return response && response->status == status &&
                           response->get_header_value("Content-Type") == "application/json" &&
                           body == tc::Json{{"error", "bad_request"}, {"message", message}};
                };
                string e2eCookie = "Cookie: abtoken=" + adminSession + "\r\n";
                string e2ePost = "POST /api/e2e/enable HTTP/1.1\r\n" + host + e2eCookie;
                check("E2E bodyless refusal message", e2eError("GET /api/e2e HTTP/1.1\r\n" + host +
                      e2eCookie + "Content-Length: 5\r\n\r\n", 400, "this endpoint takes no request body"));
                check("E2E chunked refusal message", e2eError(e2ePost +
                      "Transfer-Encoding: chunked\r\n\r\n", 411, "this endpoint needs a Content-Length body"));
                check("E2E oversized refusal message", e2eError(e2ePost + "Content-Length: " +
                      to_string(kDashboardBody + 1) + "\r\n\r\n", 413,
                      "request body over the " + to_string(kDashboardBody) + " byte limit"));
                check("E2E content type refusal message", e2eError(e2ePost +
                      "Content-Type: text/plain\r\nContent-Length: 2\r\n\r\n{}", 415,
                      "Content-Type: application/json required"));
                check("E2E timeout refusal message", e2eError(e2ePost +
                      "Content-Type: application/json\r\nContent-Length: 100\r\n\r\n", 408,
                      "request body not received within 10 s"));
                check("OAuth reader timeout shape",
                      oauthError(oauthPost + "Content-Length: 100\r\n\r\n", 408,
                                 "request body not received within 10 s"));
                reply = rawRequest(port, "POST /api/ai-clients/revoke HTTP/1.1\r\n" + host +
                                   "Cookie: abtoken=" + adminSession + "\r\nContent-Type: application/json\r\n"
                                   "Content-Length: 20000\r\n\r\n");
                auto response = rawResponse(reply);
                check("AI client revoke body refusal stays plain text", response && response->status == 413 &&
                      response->get_header_value("Content-Type") == "text/plain" &&
                      response->body == "request body over the 16384 byte limit");
            }
            // Venue authentication remains required in open dashboard mode.
            string path = openMode ? "/api/v/gate-a/control" : "/api/command/gate-a";
            reply = rawRequest(port, "POST " + path + " HTTP/1.1\r\n" + host +
                               "Content-Type: application/json\r\nExpect: 100-continue\r\nContent-Length: 1000000\r\n\r\n");
            check("unauthorized body refused without 100 Continue " + label,
                  reply.rfind("HTTP/1.1 401 ", 0) == 0 && reply.find("100 Continue") == string::npos);

            for (const auto& route : routeTable()) {
                if (string(route.method) != "POST" || route.maxBody) continue;
                string path = route.pattern;
                for (size_t at; (at = path.find("([^/]+)")) != string::npos;)
                    path.replace(at, 7, "gate-a");
                string name = "bodyless POST " + label + " " + path;
                auto headers = [&](bool credential = true) {
                    string h = "POST " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + to_string(port) + "\r\n";
                    if (!openMode && credential) {
                        // Logout must not invalidate the next probe's credential.
                        string session = path == "/api/logout" ? token::mintSession(dir, "admin") : adminSession;
                        if (session.rfind("os-", 0) != 0) throw runtime_error("cannot mint bodyless test session");
                        h += "Cookie: abtoken=" + session + "\r\n";
                    }
                    return h;
                };
                auto hasCode = [&](const httplib::Response& res) {
                    if (path != "/api/my/login-code" || openMode) return true;
                    auto body = jsafe::parse(res.body);
                    return body.is_object() && body.contains("code") && body["code"].is_string() &&
                           !body["code"].get<string>().empty();
                };
                auto reference = rawResponse(rawRequest(port, headers() + "Connection: close\r\nContent-Length: 0\r\n\r\n"));
                check(name + " reference", reference && reference->status != 400 && reference->status != 408 &&
                      reference->status != 411 && reference->status != 500 && hasCode(*reference));
                struct ChunkCase { const char* name; string bytes; };
                for (const auto& c : vector<ChunkCase>{{"empty", "0\r\n\r\n"},
                        {"hello", "5\r\nhello\r\n0\r\n\r\n"}, {"silence", ""},
                        {"unfinished extension", "0;ext"}, {"unfinished trailer", "0\r\nX-T: a"},
                        {"pipelined GET", "0\r\n\r\nGET /api/login/options HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"}}) {
                    bool eof = false;
                    string wire = headers() + "Transfer-Encoding: chunked\r\n\r\n" + c.bytes;
                    int before = probeCalls;
                    auto start = chrono::steady_clock::now();
                    auto raw = rawRequest(port, wire, 2, &eof);
                    auto elapsed = chrono::steady_clock::now() - start;
                    auto response = rawResponse(raw);
                    check(name + " " + c.name, reference && response && response->status == reference->status &&
                          hasCode(*response) && response->get_header_value("Connection") == "close" &&
                          eof && elapsed < chrono::seconds(2) && raw.find("HTTP/1.1", 1) == string::npos &&
                          probeCalls == before);
                }
                auto length = rawResponse(rawRequest(port, headers() + "Connection: close\r\nContent-Length: 5\r\n\r\nhello"));
                // The gate answers first: a login code is refused (401) in open mode.
                check(name + " Content-Length refused", reference && length &&
                      length->status == (reference->status == 401 ? 401 : 400));
                if (!openMode && route.caller == Caller::Dashboard) {
                    auto anonymous = rawResponse(rawRequest(port, headers(false) + "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n", 2));
                    check(name + " anonymous refused", anonymous && anonymous->status == 401);
                }
            }
        } catch (const exception& e) {
            check(string("gate agreement: ") + e.what(), false);
        }
    }

    // Startup repair uses the real registry shapes and both registry writers.
    try {
        OpenAllowed open;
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
        Json after = jsafe::parseOrThrow(operatorsBytes), grants = jsafe::parseOrThrow(oauthBytes);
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

        // Exercise the mounted gates directly, without a listener.
        httplib::Server svr;
        RouteRecorder routes(svr);
        serveimpl::mountRoutes(svr, routes, serveimpl::ServeOptions{}, temp.path);
        string session = token::mintSession(temp.path.string(), "alice");
        check("session before registry removal", !session.empty() && token::signInRequired(temp.path.string()));
        for (bool directory : {false, true}) {
            fs::path path = directory ? temp.path / "config" : operatorsPath;
            fs::path saved = temp.path / "registry-away";
            fs::rename(path, saved);
            for (bool signedIn : {false, true}) {
                for (const auto& route : vector<pair<string, string>>{
                        {"GET", "/api/apps"}, {"POST", "/api/tenant/description"}, {"POST", "/mcp"}}) {
                    httplib::Request request;
                    request.method = route.first;
                    request.path = route.second;
                    if (signedIn) request.set_header("Cookie", "abtoken=" + session);
                    httplib::Response response;
                    check("missing registry gate " + route.second + (signedIn ? " signed in" : " anonymous"),
                          routes.gates().at(route)(request, response) && response.status == 500 &&
                          response.body == "the operator registry cannot be read");
                }
            }
            fs::rename(saved, path);
            check("old session recovers after registry restoration",
                  token::verifyOperator(temp.path.string(), session).has_value());
        }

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
