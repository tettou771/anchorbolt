// =============================================================================
// anchorbolt-server serve — HTTP routes (mountRoutes) and their helpers
// =============================================================================

#include "ServeInternal.h"
#include "HttpTaskQueue.h"
#include "ServeListener.h"
#include "ServeZipWriter.h"

#include "Serve.h"
#include "DashboardFiles.h"
#include "HostCheck.h"
#include "HttpAuth.h"
#include "LogThrottle.h"
#include "StoreLimits.h"
#include "MessageLimit.h"
#include "OAuth.h"
#include "Oidc.h"
#include "PastDays.h"
#include "ScheduledHours.h"
#include "Token.h"
#include "common/Control.h"
#include "common/MessageText.h"

#include <TrussC.h>
#include <impl/httplib.h>

#include <functional>
#include <future>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <limits>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>

#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/stat.h>
#endif

#include "common/DataDir.h"
#include "common/Sink.h"
#include "common/JsonSafe.h"
#include "common/FileUtil.h"
#include "common/Secret.h"
#include "Lz4File.h"
#include "common/Records.h"
#include "common/Proto.h"
#include "common/Frames.h"
#include "common/Version.h"
#include "common/RemoteDesktopIds.h"
#include <tcxCurl.h>    // sink test button: one direct delivery, outcome reported

using namespace std;
using namespace tc;
namespace fs = std::filesystem;

namespace serveimpl {

static optional<token::Operator> verifyRequestOperator(const string& dataDir, const string& tok,
                                                        httplib::Response& res) {
    if (res.status == 500) return nullopt;
    bool unreadable = false;
    auto op = token::verifyOperator(dataDir, tok, &unreadable);
    if (unreadable) {
        res.status = 500;
        res.set_content("the operator registry cannot be read", "text/plain");
    }
    return op;
}

// A held poll retains the body and headers until it replies.
constexpr size_t kMaxHeldRequestBytes = 64 * 1024;
static bool smallHeldRequest(const httplib::Request& req) {
    size_t bytes = req.body.size();
    if (bytes > kMaxHeldRequestBytes) return false;
    for (const auto& [name, value] : req.headers) {
        for (size_t n : {name.size(), value.size()}) {
            if (n > kMaxHeldRequestBytes - bytes) return false;
            bytes += n;
        }
    }
    return true;
}
// The reply has something for the venue now: commands, or live is wanted.
bool handsOver(const Json& reply) {
    return !jsafe::array(reply, "cmds").empty() ||
           (reply.is_object() && reply.contains("live") && reply["live"].is_object());
}

constexpr int kLiveWantedSec = 5;
constexpr size_t kMaxLiveViewers = 64;   // per app; more than this share the cap
// A browser's mouse position lasts this long after its last poll that said
// it: a few of its polls (~0.1 s apart plus the download, which it keeps
// under ~0.2 s), so one slow fetch does not drop it, while a browser that
// went away without saying so stops the venue's crops within a second. A
// mouse that leaves the frame ends it at once (the next poll has no fx).
// A browser on the stream says it through /view, and its open stream keeps
// the position fresh (a closed stream lets it lapse the same way).
constexpr int kLiveFocusMs = 1000;
// Live streams (GET /api/live/<id>/stream): each holds an HTTP worker for as
// long as it is open, so the server takes at most kMaxLiveStreams at once (the
// worker pool grows by as many, see new_task_queue); more get 503 and the
// dashboard polls instead. A stream ends after kLiveStreamIdleSec without a
// new frame and after kLiveStreamMaxSec in any case (the dashboard reopens
// it), and as soon as its browser may no longer watch (kLiveStreamCheckSec).
constexpr int kLiveStreamIdleSec = 15;
constexpr int kLiveStreamMaxSec = 600;
// The least role that may watch live (viewer=1 operator=2 admin=3): live comes
// with control, so it is for operators and up, not viewers or share links.
constexpr int kLiveMinRank = 2;
constexpr int kLiveStreamCheckSec = 2;   // an open stream re-checks who may watch
constexpr int  kCodeFailLimit  = 10;
constexpr auto kCodeFailWindow = chrono::minutes(10);

bool codeGuardBlocked() {
    lock_guard<mutex> lock(g_codeGuardMutex);
    if (g_codeFails >= kCodeFailLimit) {
        if (chrono::steady_clock::now() - g_codeWindowStart < kCodeFailWindow) return true;
        g_codeFails = 0;  // window cooled off
    }
    return false;
}

void codeGuardFail() {
    lock_guard<mutex> lock(g_codeGuardMutex);
    auto now = chrono::steady_clock::now();
    if (g_codeFails == 0 || now - g_codeWindowStart >= kCodeFailWindow) {
        g_codeWindowStart = now;
        g_codeFails = 0;
    }
    if (++g_codeFails == kCodeFailLimit) {
        logWarning("anchorbolt") << "code brute-force guard tripped: " << kCodeFailLimit
                                 << " failed redemptions - locking all codes for 10 min";
    }
}

string cookieFlags(const httplib::Request& req) {
    return httpauth::cookieAttributes(g_cookieNames, g_publicUrlSet, oauth::requestScheme(req) == "https");
}

// End sessions left by a version that used plain names on HTTPS. The plain
// name is read only for revocation, never to authenticate in this mode.
Stored endCookieSession(const string& dataDir, const string& session) {
    Stored how = Stored::NotFound;
    if (session.rfind("os-", 0) == 0) token::revokeSession(dataDir, session, token::NoChange::CheckOwed, &how);
    return how;
}

bool sessionEnded(Stored how) { return how == Stored::Ok || how == Stored::NotFound; }

void logSessionEndFailure(const string& dataDir, const char* context, Stored how) {
    if (auto count = registryLogThrottle().record(dataDir + ":" + context))
        logWarning("anchorbolt") << context << ": "
            << (how == Stored::Busy ? "busy, try again" : token::lastRegistryProblem())
            << LogThrottle::countNote(count);
}

void clearPlainCookies(const httplib::Request& req, httplib::Response& res) {
    if (!g_cookieNames.secure) return;
    for (const char* name : {"abtoken", "abshare"})
        res.set_header("Set-Cookie", string(name) + "=" + cookieFlags(req) + "; Max-Age=0");
}

void expirePlainCookies(const httplib::Request& req, httplib::Response& res, const fs::path& dataDir) {
    if (!g_cookieNames.secure) return;
    Stored how = endCookieSession(dataDir.string(), httpauth::cookieValue(req, "abtoken"));
    if (!sessionEnded(how)) { logSessionEndFailure(dataDir.string(), "old session could not be ended", how); return; }
    clearPlainCookies(req, res);
}

// State-changing endpoints that take a JSON body want it declared as such.
bool requireJson(const httplib::Request& req, httplib::Response& res) {
    string ct = req.get_header_value("Content-Type");
    for (char& c : ct) c = (char)tolower((unsigned char)c);
    if (ct.rfind("application/json", 0) == 0) return true;
    res.status = 415;
    res.set_content("Content-Type: application/json required", "text/plain");
    return false;
}
constexpr const char* kOidcCookieFlags = "; HttpOnly; Secure; SameSite=Lax; Path=/";

void oidcHeaders(httplib::Response& res, bool callback) {
    res.set_header("Cache-Control", "no-store");
    res.set_header("Referrer-Policy", "no-referrer");
    if (callback)
        res.set_header("Set-Cookie", string("__Host-aboidc=") + kOidcCookieFlags + "; Max-Age=0");
}

void oidcPage(httplib::Response& res, int status, const string& text) {
    string escaped;
    for (char ch : text) {
        switch (ch) {
        case '&': escaped += "&amp;"; break;
        case '<': escaped += "&lt;"; break;
        case '>': escaped += "&gt;"; break;
        case '"': escaped += "&quot;"; break;
        case '\'': escaped += "&#39;"; break;
        default: escaped += ch;
        }
    }
    res.status = status;
    res.set_header("Content-Security-Policy", "default-src 'none'; img-src 'self'; style-src 'unsafe-inline'; frame-ancestors 'none'");
    res.set_content("<!doctype html><meta charset=\"utf-8\"><title>Sign in</title>" + dashboard::iconLink() +
                    "<pre style=\"white-space:pre-wrap\">" + escaped + "</pre>", "text/html; charset=utf-8");
}

string oidcShellArg(const string& value) {
    string out = "'";
    for (char ch : value) out += ch == '\'' ? "'\\''" : string(1, ch);
    return out + "'";
}

bool oidcPrefetch(const httplib::Request& req) {
    for (const char* name : {"Sec-Purpose", "Purpose"})
        for (size_t i = 0; i < req.get_header_value_count(name); ++i)
            if (oidc::isPrefetch(req.get_header_value(name, "", i))) return true;
    return false;
}

bool oidcDocument(const httplib::Request& req, httplib::Response& res) {
    if (oidcPrefetch(req)) {
        logWarning("oidc") << "login refused: prefetch request";
        oidcPage(res, 403, "Sign-in needs a document request");
        return false;
    }
    if (!req.has_header("Sec-Fetch-Dest") || req.get_header_value("Sec-Fetch-Dest") == "document") return true;
    logWarning("oidc") << "login refused: not a document request";
    oidcPage(res, 403, "Sign-in needs a document request");
    return false;
}


// --- venue endpoint replies (/api/v/, Proto.h, docs/PROTOCOL.md) ----------------
// All venue replies carry the server's range and the number chosen for this
// request. Early errors use protoMax because no request range was read.
Json venueFields(const httplib::Response& res, Json body) {
    auto number = res.user_data.get<proto::Number>("proto");
    body.update(proto::fields(g_protoRange, number ? *number : g_protoRange.max));
    return body;
}

// Errors also carry the server's AnchorBolt version and any fields in extra.
void venueError(httplib::Response& res, int status, const string& code, const string& message,
                const Json& extra = Json()) {
    Json j = {{"ok", false}, {"error", code}, {"message", message},
              {"version", kAnchorboltVersion}};
    if (extra.is_object())
        for (auto& [k, v] : extra.items()) j[k] = v;
    res.status = status;
    res.set_content(dumpSafeS(venueFields(res, std::move(j))), "application/json");
}

// The error code for a status that came without our JSON (httplib's own 413
// or 415, an exception's 500, an unknown /api/v/ path).
const char* venueErrorCode(int status) {
    switch (status) {
    case 401: return proto::kErrUnauthorized;
    case 404: return proto::kErrNotFound;
    case 413: return proto::kErrTooLarge;
    case 415: return proto::kErrMediaType;
    case 429: return proto::kErrRateLimited;
    case 507: return proto::kErrStorageFull;
    default:  return status >= 500 ? proto::kErrServerError : proto::kErrBadRequest;
    }
}

// The request's Content-Type is `want` (parameters allowed); else a 415.
bool venueContentType(const httplib::Request& req, httplib::Response& res, const char* want) {
    string ct = req.get_header_value("Content-Type");
    for (char& c : ct) c = (char)tolower((unsigned char)c);
    size_t n = strlen(want);
    if (ct.compare(0, n, want) == 0 && (ct.size() == n || ct[n] == ';' || ct[n] == ' ')) return true;
    venueError(res, 415, proto::kErrMediaType, string("Content-Type: ") + want + " required");
    return false;
}

// X-Live-Window's value: "<width>,<height>,<dpiScale>" (points; px per point).
string liveWindowText(double w, double h, double dpi) {
    char buf[96];
    snprintf(buf, sizeof buf, "%g,%g,%g", w, h, dpi);
    return buf;
}

// What a browser says about its live view (GET /api/live, the stream's
// query, POST /api/live/<id>/view): the widest frame it wants, who it is,
// and where its mouse is over the frame.
struct LiveView {
    int w = 0;                  // px; 0 = no limit from this browser
    string viewer;              // tells browsers apart
    double fx = -1, fy = -1;    // the mouse over the frame, 0-1 (-1 = not over it)
    int fw = 0;                 // with fx/fy: the frame's shown width, device px (0 = not said)
    double idle = -1;           // seconds since this browser's last input (-1 = not said: an older dashboard)
    string mode;                // a live mode this browser picks ("" = none; /view only)
    bool hover() const { return fx >= 0; }
};

// get(name): that parameter's value, nullopt when absent. Garbage is taken
// as absent (w, fw) or as "not over the frame" (fx, fy).
LiveView parseLiveView(const function<optional<string>(const char*)>& get, const string& remoteAddr) {
    LiveView v;
    if (auto s = get("w")) {
        try { v.w = stoi(*s); } catch (...) {}
        v.w = v.w > 0 ? std::clamp(v.w, control::kLiveMinWidth, control::kLiveMaxWidthLimit) : 0;
    }
    v.viewer = get("v").value_or("");
    if (v.viewer.size() > 32) v.viewer.resize(32);
    if (v.viewer.empty()) v.viewer = "addr " + remoteAddr;   // an older dashboard or a script
    auto fx = get("fx"), fy = get("fy");
    if (fx && fy) {
        try {
            v.fx = stod(*fx);
            v.fy = stod(*fy);
        } catch (...) { v.fx = v.fy = -1; }
        if (!isfinite(v.fx) || !isfinite(v.fy) || v.fx < 0 || v.fx > 1 || v.fy < 0 || v.fy > 1) v.fx = v.fy = -1;
    }
    // idle: seconds since the browser's last input (mouse, key, scroll, touch).
    if (auto s = get("idle")) {
        try { v.idle = stod(*s); } catch (...) {}
        if (!isfinite(v.idle) || v.idle < 0) v.idle = -1;
        v.idle = min(v.idle, 1e7);
    }
    // fw: a venue frame at least this wide needs no crop.
    if (v.hover()) {
        auto f = get("fw");
        if (f && !f->empty() && f->size() <= 9 && all_of(f->begin(), f->end(), [](char c) { return c >= '0' && c <= '9'; }))
            v.fw = std::clamp(stoi(*f), 0, 16384);
    }
    return v;
}

// A header-safe form of free text (an operator name): RFC 3986 unreserved
// characters as is, every other byte as %XX (the dashboard decodes it).
string pctEncode(const string& in) {
    static const char* hex = "0123456789ABCDEF";
    string out;
    for (unsigned char c : in) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

// Is this browser idle (g_appsMutex held): its last input, as it said last,
// is older than the idle limit. A browser that never said is not.
bool liveViewerIdle(const AppState& st, const string& viewer, chrono::steady_clock::time_point now) {
    auto it = st.liveInput.find(viewer);
    return it != st.liveInput.end() && now - it->second > chrono::seconds(g_liveIdleSec);
}

// The app's live mode now (g_appsMutex held): back to balanced once live was
// last wanted (and the mode picked) kLiveModeResetSec ago.
const string& liveModeNow(AppState& st, chrono::steady_clock::time_point now) {
    if (st.liveMode != "balanced" &&
        now - max(st.liveWantedUntil, st.liveModeAt) > chrono::seconds(g_liveModeResetSec)) {
        st.liveMode = "balanced";
        st.liveModeBy.clear();
        st.liveModeAtMs = 0;
    }
    return st.liveMode;
}

// A browser's word about its live view (g_appsMutex held): the venue's live
// stays wanted kLiveWantedSec, its w joins the venue's width cap, and its
// mouse (or none) becomes its focus. A browser idle past the limit (its
// `idle`) is not watching: it keeps nothing wanted and drops out of the
// width cap and the focus. Returns whether it counts as watching.
bool touchLiveView(const string& id, AppState& st, const LiveView& v, chrono::steady_clock::time_point now) {
    bool wake = moveAhead(st.watchedUntil, now, kWatchedSec);
    if (v.idle >= 0) {
        auto& in = st.liveInput;
        for (auto it = in.begin(); it != in.end();) {   // long gone (or long idle) browsers
            if (now - it->second > chrono::seconds(g_liveIdleSec + 60)) it = in.erase(it);
            else ++it;
        }
        auto at = now - chrono::duration_cast<chrono::steady_clock::duration>(chrono::duration<double>(v.idle));
        if (in.count(v.viewer) || in.size() < kMaxLiveViewers) in[v.viewer] = at;
    }
    if (liveViewerIdle(st, v.viewer, now)) {
        if (wake) g_agents.wake(id);
        st.liveViewers.erase(v.viewer);
        st.liveFocus.erase(v.viewer);
        return false;
    }
    wake |= moveAhead(st.liveWantedUntil, now, kLiveWantedSec);
    if (wake) g_agents.wake(id);
    auto& vs = st.liveViewers;
    for (auto it = vs.begin(); it != vs.end();) {
        if (now >= it->second.until) it = vs.erase(it);
        else ++it;
    }
    if (v.w == 0) vs.erase(v.viewer);
    else if (vs.count(v.viewer) || vs.size() < kMaxLiveViewers)
        vs[v.viewer] = AppState::LiveViewer{v.w, now + chrono::seconds(kLiveWantedSec)};
    auto& fs = st.liveFocus;
    for (auto f = fs.begin(); f != fs.end();) {
        if (now - f->second.seen > chrono::milliseconds(kLiveFocusMs)) f = fs.erase(f);
        else ++f;
    }
    if (!v.hover()) {
        fs.erase(v.viewer);
    } else if (auto f = fs.find(v.viewer); f != fs.end()) {
        if (f->second.x != v.fx || f->second.y != v.fy) f->second.moved = now;
        f->second.x = v.fx;
        f->second.y = v.fy;
        f->second.w = v.fw;
        f->second.seen = now;
    } else if (fs.size() < kMaxLiveViewers) {
        fs[v.viewer] = AppState::LiveFocus{v.fx, v.fy, v.fw, now, now};
    }
    return true;
}

// An open stream (g_appsMutex held): like a poll that repeats what the
// browser said last, so the stream alone keeps it watching. Its width entry
// and its mouse position (from /view) stay fresh; one that lapsed meanwhile
// comes back with the width the stream opened with. Returns false once the
// browser is idle past the limit (the stream then ends).
bool keepLiveStream(const string& id, AppState& st, const string& viewer, int openW, chrono::steady_clock::time_point now) {
    if (liveViewerIdle(st, viewer, now)) {
        st.liveViewers.erase(viewer);
        st.liveFocus.erase(viewer);
        return false;
    }
    bool wake = moveAhead(st.liveWantedUntil, now, kLiveWantedSec);
    wake |= moveAhead(st.watchedUntil, now, kWatchedSec);
    if (wake) g_agents.wake(id);
    auto until = now + chrono::seconds(kLiveWantedSec);
    if (auto it = st.liveViewers.find(viewer); it != st.liveViewers.end()) it->second.until = until;
    else if (openW > 0 && st.liveViewers.size() < kMaxLiveViewers) st.liveViewers[viewer] = AppState::LiveViewer{openW, until};
    if (auto f = st.liveFocus.find(viewer); f != st.liveFocus.end() &&
        now - f->second.seen <= chrono::milliseconds(kLiveFocusMs))
        f->second.seen = now;
    return true;
}

httplib::SocketOptions serveSocketOptions() {
    // Live streams: a slow browser should get fewer frames, not older ones.
    // The kernel would otherwise take megabytes of records (seconds of
    // frames) for it before a write blocks; with this a write waits until
    // less than 64 KB is still unsent, and the stream then picks the newest
    // frame. Set on the listener; accepted connections inherit it. Data in
    // flight is not limited, so downloads keep their speed.
    // (ANCHORBOLT_TEST_NO_NOTSENT_LOWAT=1 leaves it off: a test stand-in for
    // a platform without it, e.g. Windows; see scripts/dev/command-http-smoke.sh.)
    // (ANCHORBOLT_TEST_SNDBUF=<bytes> sets a small send buffer: a test stand-in
    // for a client on a slow link, where the kernel holds little of a reply;
    // see scripts/dev/request-limits-smoke.sh.)
    const char* testSndbuf = getenv("ANCHORBOLT_TEST_SNDBUF");
    return [lowat = !getenv("ANCHORBOLT_TEST_NO_NOTSENT_LOWAT"),
            sndbuf = testSndbuf ? atoi(testSndbuf) : 0](auto sock) {
        httplib::default_socket_options(sock);
#ifdef TCP_NOTSENT_LOWAT
        if (lowat) httplib::set_socket_opt(sock, IPPROTO_TCP, TCP_NOTSENT_LOWAT, 64 * 1024);
#endif
        if (sndbuf > 0) httplib::set_socket_opt(sock, SOL_SOCKET, SO_SNDBUF, sndbuf);
    };
}

void mountRoutes(httplib::Server& svr, httpauth::RouteRecorder& routes,
                        const ServeOptions& opt, const fs::path& dataDir,
                        shared_ptr<oidc::Client> oidcClient, const atomic<bool>* precheck,
                        shared_ptr<e2estate::Store> e2eState) {
    if (!e2eState) e2eState = make_shared<e2estate::Store>(dataDir, opt.e2ePreview, opt.e2eTenantId);
    g_protoRange = opt.protoRange;
    auto bodyRefusal = [](const httplib::Request& req, httplib::Response& res,
                          int status, const string& message) {
        if (req.path.rfind(proto::kPrefix, 0) == 0)
            venueError(res, status, status == 413 ? proto::kErrTooLarge : proto::kErrBadRequest, message);
        else if (req.path.rfind("/api/e2e", 0) == 0) e2estate::error(res, status, "bad_request", message);
        else if (req.path.rfind("/oauth/", 0) == 0) oauth::bodyError(res, status, message);
        else { res.status = status; res.set_content(message, "text/plain"); }
    };
    routes.setRefusal(bodyRefusal);
    // Agent authentication: every ingest and command-channel request must present a
    // valid token for its app id. Secure by default — an app reaches the fleet
    // only with a token minted here (via `token agent new` or a pairing code);
    // there is no open mode, so knowing the URL alone gets you nothing.
    auto authOk = [dataDir](const httplib::Request& req, const string& appId, bool* unreadable) {
        *unreadable = false;
        string d = dataDir.string();
        string h = req.get_header_value("Authorization");
        const string prefix = "Bearer ";
        if (h.rfind(prefix, 0) != 0) return false;
        return token::verify(d, appId, h.substr(prefix.size()), unreadable);
    };

    // Dashboard authentication: every read and command endpoint wants a login
    // cookie unless --open is set and no operator is registered. It carries a
    // session token (HttpOnly — set by /api/login, sent automatically by <img> tags
    // too, which Authorization headers can't do); verification re-hashes per
    // request, so revoking an operator locks them out on their next poll.
    // Two cookies: abtoken is the real login (persistent), abshare is a share
    // session (browser-session cookie) that OVERLAYS it while present — so
    // opening a share link shows the shared view without forgetting who you
    // are; exiting the share (or closing the browser) restores the login.
    // A share cookie that no longer verifies (revoked, expired), or that came
    // twice (read as empty), is refused like any other bad credential, never replaced by the login underneath: the page
    // that sends it still shows the share. GET /api/me, which a page asks before
    // anything else, drops that cookie; then the browser is its login again.
    auto cookieToken = [](const httplib::Request& req) -> string {
        bool twice = false;
        string sh = httpauth::cookieValue(req, g_cookieNames.share, &twice);
        return sh.empty() && !twice ? httpauth::cookieValue(req, g_cookieNames.session) : sh;
    };
    // Minimum-role gate: viewer=1 operator=2 admin=3. Open mode admits all.
    auto requireRole = [dataDir, cookieToken](const httplib::Request& req,
                                              httplib::Response& res, int minRank) {
        string d = dataDir.string();
        if (!token::signInRequired(d)) return true;
        auto op = verifyRequestOperator(d, cookieToken(req), res);
        if (res.status == 500) return false;
        if (op && token::roleRank(op->role) >= minRank) return true;
        // 401 = not signed in (UI shows the login overlay); 403 = signed in
        // but this role can't do that (UI hides those controls anyway).
        res.status = op ? 403 : 401;
        res.set_content(op ? "forbidden" : "unauthorized", "text/plain");
        return false;
    };

    // Commands and approvals come from a signed-in dashboard session ("os-...",
    // minted by /api/login or a login code), not from an operator token that
    // was placed in the cookie by hand. Open mode (--open and no operators) is unaffected.
    auto requireSession = [dataDir, cookieToken, requireRole](const httplib::Request& req,
                                                              httplib::Response& res, int minRank) {
        if (!requireRole(req, res, minRank)) return false;
        if (!token::signInRequired(dataDir.string())) return true;
        string credential = cookieToken(req);
        if (credential.rfind("os-", 0) != 0) {
            res.status = 401;
            res.set_content("sign in again (dashboard session required)", "text/plain");
            return false;
        }
        return true;
    };

    // The operator behind this request (nullopt in open mode). Used for scope
    // filtering; role gating stays with requireRole above.
    auto currentOp = [dataDir, cookieToken](const httplib::Request& req, httplib::Response& res)
        -> optional<token::Operator> {
        if (!token::signInRequired(dataDir.string())) return nullopt;  // open mode
        auto op = verifyRequestOperator(dataDir.string(), cookieToken(req), res);
        if (!op && res.status != 500) {
            res.status = 401;
            res.set_content("unauthorized", "text/plain");
        }
        return op;
    };
    auto appInScope = [dataDir](const optional<token::Operator>& op, httplib::Response& res, const string& appId) {
        bool unreadable = false;
        if (opSeesApp(op, dataDir.string(), appId, &unreadable)) return true;
        if (unreadable) {
            res.status = 500;
            res.set_content("the app registry cannot be read", "text/plain");
        }
        return false;
    };
    // Per-app visibility: every per-app endpoint 404s an out-of-scope app so
    // its existence never leaks to a narrowly-scoped operator. Open mode and
    // unscoped/admin operators see everything.
    auto appVisible = [dataDir, currentOp, appInScope](const httplib::Request& req, httplib::Response& res, const string& appId) {
        auto op = currentOp(req, res);
        if (res.status >= 400) return false;
        if (appInScope(op, res, appId)) return true;
        if (res.status != 500) res.status = 404;
        return false;
    };

    svr.set_payload_max_length(kMaxPayloadBytes);
    // Keep-alive: httplib serves a connection on one worker thread until it
    // has been idle this long, waking every 10 ms meanwhile. Venues and
    // browsers keep their connections (tcxCurl, fetch), so traffic that comes
    // every few seconds (a venue's 3 s lanes, the dashboard's 3 s refresh and
    // its thumbnails) would hold workers without reusing the connection; the
    // pool then runs out at a few dozen venues or wall screens. So only the
    // fast traffic keeps its connection (post-routing handler below). 1 s is
    // above its gaps: live frames and the dashboard's live poll (~0.1 s),
    // fast control polls (0.5 s).
    svr.set_keep_alive_timeout(1);
    // Replies go out at once: without this, a reply written in two parts
    // (headers, then a body such as a thumbnail) waits for the client's
    // delayed ACK, ~40 ms on Linux.
    svr.set_tcp_nodelay(true);
    svr.set_socket_options(serveSocketOptions());
    svr.new_task_queue = [n = opt.threads, queued = opt.httpQueueSize, held = opt.maxHeldPolls]() -> httplib::TaskQueue* {
        return new HttpTaskQueue(n, queued, held);
    };
    // Which connections stay open: live frames, the dashboard's live poll and
    // its live-view input, and control polls in a fast phase that were not held
    // (that handler decides). Every other reply says Connection: close. httplib already
    // closes after an error reply. Also the headers every reply carries, and
    // Cache-Control: no-store on /api/ and /mcp.
    svr.set_post_routing_handler([](const httplib::Request& req, httplib::Response& res) {
        if (!res.has_header("Connection")) {
            bool keep = false;
            for (const char* p : {"/api/live/", "/api/input/"})
                keep = keep || req.path.rfind(p, 0) == 0;
            // /api/v/<app>/live and /api/v/<app>/control
            if (req.path.rfind(proto::kPrefix, 0) == 0) {
                auto ends = [&](const char* sfx) {
                    size_t n = strlen(sfx);
                    return req.path.size() > n && req.path.compare(req.path.size() - n, n, sfx) == 0;
                };
                keep = keep || ends("/live") || ends("/control");
            }
            if (!keep) res.set_header("Connection", "close");
        }
        if (res.get_header_value("Connection") == "close") res.headers.erase("Keep-Alive");
        // Every reply, errors included: the browser takes its Content-Type
        // as given, and a reply that is not a page (JSON, images, the live
        // stream, CSS and JS, errors) gets a CSP that allows nothing, so even
        // opened on its own it cannot run or load anything. A page sets its
        // own first: the dashboard (kDashboardCsp), OAuth's (with a nonce).
        // An image gets a little more: opened in a tab of its own, the
        // browser shows it in a page of its own making that loads the image
        // and styles itself inline. A JPEG cannot carry script or style of
        // its own, so this lets only that viewer work. Only image/jpeg:
        // another type gets the policy that allows nothing until it is
        // named here (SVG must never be: it is a document with styles of
        // its own). The dashboard's SVG icon is served, and on purpose
        // gets the policy that allows nothing.
        if (!res.has_header("X-Content-Type-Options")) res.set_header("X-Content-Type-Options", "nosniff");
        // API and MCP replies carry call arguments and results, logs,
        // screenshots and tokens: no browser or proxy keeps a copy. A route
        // that sets its own Cache-Control keeps it.
        if ((req.path.rfind("/api/", 0) == 0 || req.path == "/mcp") && !res.has_header("Cache-Control"))
            res.set_header("Cache-Control", "no-store");
        if (!res.has_header("Content-Security-Policy")) {
            bool image = res.get_header_value("Content-Type") == "image/jpeg";
            res.set_header("Content-Security-Policy",
                           image ? "default-src 'none'; img-src 'self'; style-src 'unsafe-inline'; frame-ancestors 'none'"
                                 : "default-src 'none'; frame-ancestors 'none'");
        }
    });
    // Every reply on a venue endpoint is JSON (Proto.h): a status that comes
    // without our JSON body (httplib's own 413 for a body over the payload
    // cap, 415, 400 for a request it cannot parse, a 404 for an unknown
    // /api/v/ path, a 500 from an exception) gets the error shape here.
    svr.set_error_handler([](const httplib::Request& req, httplib::Response& res) {
        // One common exit counts wrapper, precheck and httplib refusals exactly once.
        httpauth::logBodyRefusal(req, res);
        if (req.path == "/api/e2e" || req.path.rfind("/api/e2e/", 0) == 0) {
            if (res.get_header_value("Content-Type") != "application/json" || res.body.empty()) {
                string detail = res.body;
                if (res.status == 413 && detail.empty())
                    detail = "request body over the " + to_string(kMaxPayloadBytes) + " byte limit";
                e2estate::error(res, res.status, res.status >= 500 ? "server_error" : "bad_request", detail);
            }
            return httplib::Server::HandlerResponse::Handled;
        }
        if (req.path.rfind(proto::kPrefix, 0) != 0) {
            if (res.status == 413 && res.body.empty())
                res.set_content("request body over the " + to_string(kMaxPayloadBytes) + " byte limit", "text/plain");
            return httplib::Server::HandlerResponse::Unhandled;
        }
        if (res.get_header_value("Content-Type") == "application/json" && !res.body.empty())
            return httplib::Server::HandlerResponse::Unhandled;
        string msg = res.status == 413 ? "request body over the " + to_string(kMaxPayloadBytes) + " byte limit"
                   : res.status == 404 ? "no such venue endpoint: " + req.path
                   : "HTTP " + to_string(res.status) + (res.body.empty() ? string() : ": " + res.body.substr(0, 200));
        venueError(res, res.status, venueErrorCode(res.status), msg);
        return httplib::Server::HandlerResponse::Handled;
    });

    // In open mode (--open and no operator) dashboard routes answer
    // anyone, so the request must name this server by an IP address,
    // localhost, this machine's own name or the host of --public-url
    // (HostCheck.h); anything else gets a 421. Decided per request, so
    // registering the first operator turns it off. Venue endpoints (/api/v/)
    // authenticate with their own tokens and may use any name for the server.
    // Each refused name is logged once, for the first kMaxRefusedHosts names.
    svr.set_pre_routing_handler([dataDir, names = hostcheck::ownNames(hostcheck::machineName(), opt.publicUrl)](
                                    const httplib::Request& req, httplib::Response& res) {
        // Even early Host refusals stay private; speculative loads keep state.
        if (req.path == "/auth/oidc/callback") oidcHeaders(res, !oidcPrefetch(req));
        else if (req.path == "/auth/oidc/login") oidcHeaders(res, false);
        if (req.path.rfind(proto::kPrefix, 0) == 0) return httplib::Server::HandlerResponse::Unhandled;
        string host = req.get_header_value("Host");
        if (hostcheck::allowed(host, names) || token::signInRequired(dataDir.string()))
            return httplib::Server::HandlerResponse::Unhandled;
        constexpr size_t kMaxRefusedHosts = 32;
        static mutex m;
        static set<string> logged;
        {
            lock_guard<mutex> lk(m);
            string shown = host.substr(0, 100);
            for (char& c : shown) if ((unsigned char)c < 0x20 || (unsigned char)c >= 0x7f) c = '?';
            if (logged.size() < kMaxRefusedHosts && logged.insert(shown).second)
                logNotice("anchorbolt") << "no login: refused requests for Host '" << shown
                                        << "' (only IP addresses, localhost and this machine's name are answered;"
                                           " --public-url adds a name)"
                                        << (logged.size() == kMaxRefusedHosts ? "; further names are not logged" : "");
        }
        res.status = 421;
        res.set_content("This server has no login, so it answers only by IP address, localhost or this machine's name.\n"
                        "Add a name with --public-url <url>, or register an operator.\n",
                        "text/plain");
        return httplib::Server::HandlerResponse::Handled;
    });

    // The login overlay keeps token/code login alongside optional OIDC.
    routes.Get("/api/login/options", [oidcClient, dataDir, open = opt.open](const httplib::Request&, httplib::Response& res) {
        Json options = {{"oidc", bool(oidcClient)}};
        auto operators = token::operatorsState(dataDir.string());
        if (!open && operators == token::Operators::None)
            options["operators"] = false;
        res.set_content(options.dump(), "application/json");
    });
    routes.Get("/auth/oidc/login", [oidcClient](const httplib::Request& req, httplib::Response& res) {
        if (!oidcClient) { oidcPage(res, 404, "Not found"); return; }
        if (!oidcDocument(req, res)) return;
        string path = req.has_param("return") ? req.get_param_value("return") : "/";
        auto result = oidcClient->beginLogin(path);
        if (!result.cookie.empty())
            res.set_header("Set-Cookie", "__Host-aboidc=" + result.cookie + kOidcCookieFlags + "; Max-Age=600");
        if (result.status != 302) {
            logWarning("oidc") << result.logReason;
            oidcPage(res, result.status, result.page);
            return;
        }
        res.set_redirect(result.location, 302);
    });
    routes.Get("/auth/oidc/callback", [oidcClient, dataDir](const httplib::Request& req, httplib::Response& res) {
        if (!oidcClient) { oidcPage(res, 404, "Not found"); return; }
        if (!oidcDocument(req, res)) return;
        auto params = oidc::callbackParameters(req.target);
        auto result = oidcClient->finishLogin(httpauth::cookieValue(req, "__Host-aboidc"), params);
        if (result.status != 302) {
            logWarning("oidc") << result.logReason;
            oidcPage(res, result.status, result.page);
            return;
        }
        token::OidcSession origin{result.claims.iss, result.claims.sub, result.claims.authTime};
        token::Operator op;
        Stored how;
        string session;
        try { session = token::mintOidcSession(dataDir.string(), origin, &op, &how); }
        catch (const osrandom::Unavailable&) {
            logWarning("oidc") << "login refused: random source unavailable";
            oidcPage(res, 500, "Could not mint session");
            return;
        }
        if (how == Stored::NotFound) {
            logWarning("oidc") << "not a member: iss=" << token::exactText(result.claims.iss)
                               << " sub=" << token::exactText(result.claims.sub);
            oidcPage(res, 403, "This account is not a member of this server\n\nIssuer: " + result.claims.iss +
                     "\nSubject: " + result.claims.sub +
                     "\n\nanchorbolt-server token operator bind-oidc NAME --issuer " +
                     oidcShellArg(result.claims.iss) + " --subject " + oidcShellArg(result.claims.sub) +
                     "\n\nAn administrator should take the issuer and subject from the server log line "
                     "([oidc] not a member: ...), rather than from a screenshot someone sends.");
            return;
        }
        if (session.empty()) {
            if (auto count = registryLogThrottle().record("oidc:operator-registry-unavailable"))
                logWarning("oidc") << "login refused: operator registry unavailable" << LogThrottle::countNote(count);
            oidcPage(res, 503, "Sign-in failed, start again");
            return;
        }
        string oldSession = httpauth::cookieValue(req, g_cookieNames.session);
        if (oldSession.rfind("os-", 0) == 0) token::revokeSession(dataDir.string(), oldSession, token::NoChange::CheckOwed);
        res.set_header("Set-Cookie", g_cookieNames.session + "=" + session + cookieFlags(req) + "; Max-Age=2592000");
        expirePlainCookies(req, res, dataDir);
        res.set_redirect(oidc::safeReturnPath(result.returnPath) ? result.returnPath : "/", 302);
        logNotice("oidc") << "signed in '" << token::plainText(op.name) << "'";
    });

    // Login: token in, HttpOnly cookie out.
    routes.Post("/api/login", [dataDir](const httplib::Request& req, httplib::Response& res) {
        if (!requireJson(req, res)) return;
        Json body;
        try {
            body = jsafe::parseOrThrow(req.body);
        } catch (...) {
            res.status = 400;
            return;
        }
        string tok = jsafe::str(body, "token");
        auto op = verifyRequestOperator(dataDir.string(), tok, res);
        if (res.status == 500) return;
        if (!op) {
            res.status = 401;
            res.set_content("invalid token", "text/plain");
            return;
        }
        // Share tokens land in their own SESSION cookie so a share link never
        // overwrites the real login (see cookieToken). An operator token is
        // exchanged for a dashboard session ("os-..."): the cookie never
        // carries the operator token itself, and a session can be ended
        // server-side (logout, expiry).
        if (tok.rfind("sh-", 0) == 0) {
            res.set_header("Set-Cookie", g_cookieNames.share + "=" + tok + cookieFlags(req));
        } else {
            string cookieTok = tok;
            if (tok.rfind("op-", 0) == 0) {
                Stored how;
                try { cookieTok = token::sessionForCredential(dataDir.string(), tok, &*op, &how); }
                catch (const osrandom::Unavailable&) {
                    res.status = 500;
                    res.set_content("random source unavailable", "text/plain");
                    return;
                }
                if (cookieTok.empty()) {
                    res.status = how == Stored::NotFound ? 401 : how == Stored::Busy ? 503 : 500;
                    res.set_content(how == Stored::NotFound ? "invalid token" :
                                    how == Stored::Busy ? "busy, try again" : "could not mint session", "text/plain");
                    return;
                }
            }
            res.set_header("Set-Cookie", g_cookieNames.session + "=" + cookieTok + cookieFlags(req) +
                           "; Max-Age=2592000");
        }
        expirePlainCookies(req, res, dataDir);
        res.set_content(Json({{"name", op->name}, {"role", op->role}}).dump(),
                        "application/json");
    });

    // Self-service device add: a logged-in operator mints a login code for
    // THEMSELVES (another session, same identity — no admin needed, no op-
    // token ever travels through a chat). Share overlays can't: "share" is a
    // pseudo-identity with no operator record to log into.
    auto loginCodeRefused = [dataDir, cookieToken](const httplib::Request& req, httplib::Response& res,
                                                  optional<token::Operator>& op) {
        op = verifyRequestOperator(dataDir.string(), cookieToken(req), res);
        if (res.status == 500) return true;
        if (!op) { res.status = 401; res.set_content("unauthorized", "text/plain"); return true; }
        if (op->name == "share") { res.status = 403; res.set_content("forbidden", "text/plain"); return true; }
        return false;
    };
    routes.gate("POST", "/api/my/login-code", [loginCodeRefused](auto& req, auto& res) {
        optional<token::Operator> op;
        return loginCodeRefused(req, res, op);
    });
    routes.Post("/api/my/login-code", [dataDir, cookieToken, loginCodeRefused](const httplib::Request& req, httplib::Response& res) {
        string d = dataDir.string();
        string credential = cookieToken(req);
        optional<token::Operator> op;
        if (loginCodeRefused(req, res, op)) return;
        string code;
        Stored how;
        try { code = token::mintOwnLoginCode(d, op->name, 600, credential, &how); }
        catch (const osrandom::Unavailable&) {
            res.status = 500;
            res.set_content("random source unavailable", "text/plain");
            return;
        }
        if (code.empty()) {
            res.status = how == Stored::NotFound ? 401 : how == Stored::Busy ? 503 : 500;
            res.set_content(how == Stored::NotFound ? "unauthorized" :
                            how == Stored::Busy ? "busy, try again" : "could not mint code", "text/plain");
            return;
        }
        res.set_content(Json({{"code", code}, {"expiresSec", 600}}).dump(), "application/json");
    });

    // Drop only the share overlay: back to whoever was logged in underneath.
    routes.Post("/api/share/exit", [](const httplib::Request& req, httplib::Response& res) {
        res.set_header("Set-Cookie", g_cookieNames.share + "=" + cookieFlags(req) + "; Max-Age=0");
        res.set_content("ok", "text/plain");
    });


    // OAuth for /mcp: discovery, registration, consent, tokens.
    oauth::mount(routes, {dataDir.string(), opt.publicUrl, opt.autoApprove,
                       [](const httplib::Request& req) { return httpauth::cookieValue(req, g_cookieNames.session); }});

    // The fleet server is itself an MCP server. Auth: Bearer operator token
    // or an OAuth access token (Authorization header; the dashboard cookie
    // also works, for an access token it does not). Open mode admits everyone
    // at admin rank.
    auto mcpRefused = [dataDir, cookieToken](const httplib::Request& req, httplib::Response& res,
                                            int& rank, optional<token::Operator>& op) {
        rank = 3;
        string d = dataDir.string();
        op.reset();  // nullopt = open mode / full visibility
        if (token::signInRequired(d)) {
            string tok;
            string h = req.get_header_value("Authorization");
            if (h.rfind("Bearer ", 0) == 0) tok = h.substr(7);
            // An access token counts in this header only, never from a cookie.
            if (tok.rfind("oa-", 0) == 0) {
                bool unreadable = false;
                op = oauth::verifyAccess(d, tok, &unreadable);
                if (unreadable) {
                    res.status = 500;
                    res.set_content("the registry of operators or AI clients cannot be read", "text/plain");
                    return true;
                }
            } else {
                op = verifyRequestOperator(d, tok.empty() ? cookieToken(req) : tok, res);
                if (res.status == 500) return true;
            }
            if (!op) {
                oauth::challenge(req, res, !tok.empty());
                res.status = 401;
                res.set_content("unauthorized (Bearer operator token required)", "text/plain");
                return true;
            }
            rank = token::roleRank(op->role);
        }
        return false;
    };
    routes.gate("POST", "/mcp", [mcpRefused](auto& req, auto& res) {
        int rank;
        optional<token::Operator> op;
        return mcpRefused(req, res, rank, op);
    });
    routes.Post("/mcp", [dataDir, mcpRefused](const httplib::Request& req, httplib::Response& res) {
        int rank;
        optional<token::Operator> op;
        if (mcpRefused(req, res, rank, op)) return;
        if (!requireJson(req, res)) return;
        Json rpc = jsafe::parse(req.body);
        if (!rpc.is_object()) {
            res.status = 400;
            res.set_content("invalid JSON-RPC", "text/plain");
            return;
        }
        string method = jsafe::str(rpc, "method");
        if (method.rfind("notifications/", 0) == 0) {
            res.status = 202;   // fire-and-forget per MCP-over-HTTP
            return;
        }
        if (rpc.contains("id") && !rpc["id"].is_string() && !rpc["id"].is_number() && !rpc["id"].is_null()) {
            res.status = 400;
            res.set_content("invalid JSON-RPC", "text/plain");
            return;
        }
        const Json& params = jsafe::object(rpc, "params");
        Json reply = {{"jsonrpc", "2.0"}};
        if (rpc.contains("id")) reply["id"] = rpc["id"];
        if (method == "initialize") {
            reply["result"] = {{"protocolVersion", jsafe::str(params, "protocolVersion", "2024-11-05")},
                               {"capabilities", {{"tools", Json::object()}}},
                               {"serverInfo", {{"name", "anchorbolt"}, {"version", kAnchorboltVersion}}},
                               {"instructions", fleetInstructions()}};
        } else if (method == "tools/list") {
            reply["result"] = fleetToolsList();
        } else if (method == "tools/call") {
            string name = jsafe::str(params, "name");
            const Json& args = jsafe::object(params, "arguments");
            // An unknown tool is a protocol error (MCP: -32602), said before
            // any argument check so it is not reported as a bad 'app'.
            if (!fleetToolKnown(name))
                reply["error"] = {{"code", -32602}, {"message", "unknown tool '" + name + "' (see tools/list)"}};
            else {
                try { reply["result"] = fleetToolCall(dataDir, name, args, rank, op); }
                catch (const osrandom::Unavailable&) {
                    res.status = 500;
                    reply["result"] = mcpError("random source unavailable");
                }
            }
        } else if (method == "ping") {
            reply["result"] = Json::object();
        } else {
            reply["error"] = {{"code", -32601}, {"message", "method not found: " + method}};
        }
        res.set_content(dumpSafeS(reply), "application/json");
    });

    routes.Post("/api/logout", [dataDir](const httplib::Request& req, httplib::Response& res) {
        Stored ended = endCookieSession(dataDir.string(), httpauth::cookieValue(req, g_cookieNames.session));
        bool syncFailed = token::lastRegistrySyncFailed();
        if (g_cookieNames.secure) {
            Stored plain = endCookieSession(dataDir.string(), httpauth::cookieValue(req, "abtoken"));
            if (!sessionEnded(plain) && (sessionEnded(ended) || plain == Stored::Busy ||
                                        (syncFailed && !token::lastRegistrySyncFailed()))) {
                ended = plain;
                syncFailed = token::lastRegistrySyncFailed();
            }
        }
        if (!sessionEnded(ended)) {
            res.status = ended == Stored::Busy ? 503 : 500;
            res.set_content(ended == Stored::Busy ? "busy, try again" :
                            syncFailed
                                ? "signed out, but the disk did not confirm it: try again"
                                : "could not end the session, try again", "text/plain");
            return;
        }
        res.set_header("Set-Cookie", g_cookieNames.session + "=" + cookieFlags(req) + "; Max-Age=0");
        res.set_header("Set-Cookie", g_cookieNames.share + "=" + cookieFlags(req) + "; Max-Age=0");
        clearPlainCookies(req, res);
        res.set_content("ok", "text/plain");
    });

    // Who am I? Drives the login overlay and role-based UI hiding.
    routes.Get("/api/me", [dataDir, cookieToken](const httplib::Request& req, httplib::Response& res) {
        string d = dataDir.string();
        // commands: the command groups this server sends (--allow-commands);
        // the dashboard hides the controls of the others.
        if (!token::signInRequired(d)) {
            res.set_content(Json({{"open", true}, {"commands", allowedGroupsJson()},
                                  {"liveIdleSec", g_liveIdleSec}}).dump(),
                            "application/json");
            return;
        }
        auto op = verifyRequestOperator(d, cookieToken(req), res);
        if (res.status == 500) return;
        if (!op) {
            // See cookieToken. Only here: any other answer that dropped the cookie
            // would let the page that got it go on as the login underneath.
            bool twice = false;
            if (!httpauth::cookieValue(req, g_cookieNames.share, &twice).empty() || twice)
                res.set_header("Set-Cookie", g_cookieNames.share + "=" + cookieFlags(req) + "; Max-Age=0");
            res.status = 401;
            res.set_content("unauthorized", "text/plain");
            return;
        }
        Json me = {{"open", false}, {"name", op->name}, {"role", op->role},
                   {"commands", allowedGroupsJson()}, {"liveIdleSec", g_liveIdleSec}};
        // Viewing through a share overlay? Say so, and whether a real login is
        // waiting underneath (drives the "shared view — exit" capsule).
        string sh = httpauth::cookieValue(req, g_cookieNames.share);
        if (!sh.empty() && verifyRequestOperator(d, sh, res)) {
            me["share"] = true;
            me["hasLogin"] = verifyRequestOperator(d, httpauth::cookieValue(req, g_cookieNames.session), res).has_value();
        }
        if (res.status == 500) return;
        res.set_content(me.dump(), "application/json");
    });

    // ---- admin (rank 3): groups, operators, agents, codes -------------------
    // Every admin endpoint reuses the Token.cpp registries so the CLI and the
    // dashboard settings page mint/revoke through exactly the same code path.

    // Scope arrives from the settings UI as free text (comma-separated) or as a
    // JSON array; accept either and normalize to a string vector.
    auto parseScope = [](const Json& v) -> vector<string> {
        vector<string> out;
        if (v.is_array()) {
            for (auto& s : v) if (s.is_string() && !s.get<string>().empty()) out.push_back(s.get<string>());
        } else if (v.is_string()) {
            string cur;
            for (char c : v.get<string>()) {
                if (c == ',') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
                else if (c != ' ') cur.push_back(c);
            }
            if (!cur.empty()) out.push_back(cur);
        }
        return out;
    };
    auto parseBody = [](const httplib::Request& req, httplib::Response& res, Json& body) {
        if (!requireJson(req, res)) return false;
        try { body = jsafe::parseOrThrow(req.body); return true; }
        catch (...) { res.status = 400; res.set_content("invalid JSON", "text/plain"); return false; }
    };

    // Assign an app to a group (empty group removes it).
    routes.gate("POST", "/api/admin/group", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Post("/api/admin/group", [dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string app = body.value("app", "");
        if (!validAppId(app)) { res.status = 400; res.set_content("invalid app id", "text/plain"); return; }
        if (!token::setGroup(dataDir.string(), app, body.value("group", ""))) {
            res.status = 500; res.set_content("could not save", "text/plain"); return;
        }
        res.set_content("ok", "text/plain");
    });

    // Hide an app from the wall (restorable — not a delete). Kept in the app
    // registry, so it stays hidden across restarts; flushed immediately.
    routes.gate("POST", "/api/admin/app/hide", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Post("/api/admin/app/hide", [dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string app = body.value("app", "");
        if (!validAppId(app)) { res.status = 400; res.set_content("invalid app id", "text/plain"); return; }
        bool hidden = body.value("hidden", true);
        // hidden is admin-set -> persisted in the config roster, mirrored here.
        if (!token::setHidden(dataDir.string(), app, hidden)) {
            res.status = 500; res.set_content("could not save", "text/plain"); return;
        }
        { lock_guard<mutex> lock(g_appsMutex); g_apps[app].hidden = hidden; }
        res.set_content("ok", "text/plain");
    });

    // Descriptions. Any role reads them (they ride /api/apps and /api/tenant);
    // operator and up write them from a dashboard session. Every change is
    // an event: the app's event list, or for the serve-wide one the serve
    // log and state/tenant-events.jsonl.
    routes.gate("POST", "/api/app/description", [requireSession](auto& req, auto& res) {
        return !requireSession(req, res, 2);
    });
    routes.Post("/api/app/description", [dataDir, requireSession, appVisible, currentOp, parseBody](
                                          const httplib::Request& req, httplib::Response& res) {
        if (!requireSession(req, res, 2)) return;
        auto op = currentOp(req, res);
        if (res.status >= 400) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string app = jsafe::str(body, "app");
        if (!validAppId(app)) { res.status = 400; res.set_content("invalid app id", "text/plain"); return; }
        if (!appVisible(req, res, app)) return;
        string text, err = cleanDescription(jsafe::str(body, "text"), text);
        if (!err.empty()) { res.status = 400; res.set_content(err, "text/plain"); return; }
        // Only an app this serve knows (it reported, or holds a token).
        bool known = false;
        {
            lock_guard<mutex> lock(g_appsMutex);
            known = g_apps.count(app) > 0;
        }
        Json descs = token::descriptions(dataDir.string());
        if (!known && !descs.contains(app)) { res.status = 404; return; }
        string before = jsafe::str(descs, app.c_str());
        if (before == text) { res.set_content("ok", "text/plain"); return; }
        if (!token::setDescription(dataDir.string(), app, text)) {
            res.status = 500;
            res.set_content("could not save the description", "text/plain");
            return;
        }
        string by = op ? op->name : string("open dashboard");
        serveEvent(dataDir, app, "description",
                   text.empty() ? "description cleared by " + by
                                : "description changed by " + by);
        res.set_content("ok", "text/plain");
    });

    // Scheduled hours (ScheduledHours.h): written like a description
    // (operator and up, dashboard session, app in scope), read by every role
    // on /api/apps. {"app", "scheduledHours": {tz, week} | null}; null clears
    // them (back to unset). Every change is an app event.
    routes.gate("POST", "/api/app/scheduled-hours", [requireSession](auto& req, auto& res) {
        return !requireSession(req, res, 2);
    });
    routes.Post("/api/app/scheduled-hours", [dataDir, requireSession, appVisible, currentOp, parseBody](
                                              const httplib::Request& req, httplib::Response& res) {
        if (!requireSession(req, res, 2)) return;
        auto op = currentOp(req, res);
        if (res.status >= 400) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string app = jsafe::str(body, "app");
        if (!validAppId(app)) { res.status = 400; res.set_content("invalid app id", "text/plain"); return; }
        if (!appVisible(req, res, app)) return;
        if (!body.contains("scheduledHours")) {
            res.status = 400;
            res.set_content("scheduledHours is required (null clears it)", "text/plain");
            return;
        }
        Json norm;   // null = unset
        if (!body["scheduledHours"].is_null()) {
            string err = hours::validate(body["scheduledHours"], norm);
            if (!err.empty()) { res.status = 400; res.set_content(err, "text/plain"); return; }
        }
        // Only an app this serve knows (it reported, or holds a token).
        bool known = false;
        {
            lock_guard<mutex> lock(g_appsMutex);
            known = g_apps.count(app) > 0;
        }
        Json all = token::scheduledHours(dataDir.string());
        if (!known && !all.contains(app)) { res.status = 404; return; }
        Json before = all.contains(app) ? all[app] : Json();
        if (before == norm) { res.set_content("ok", "text/plain"); return; }
        if (!token::setScheduledHours(dataDir.string(), app, norm)) {
            res.status = 500;
            res.set_content("could not save the scheduled hours", "text/plain");
            return;
        }
        {
            // A new value gets its own "does not load" notice, if any.
            lock_guard<mutex> lock(g_hoursProblemMutex);
            g_hoursProblemLogged.erase(app);
        }
        string by = op ? op->name : string("open dashboard");
        serveEvent(dataDir, app, "hours",
                   norm.is_null() ? "scheduled hours cleared by " + by
                                  : "scheduled hours changed by " + by);
        res.set_content("ok", "text/plain");
    });

    auto e2eAllowed = [dataDir, cookieToken](const httplib::Request& req, httplib::Response& res, bool write, bool* admin = nullptr) {
        return e2estate::authorize(dataDir.string(), cookieToken(req), write, res, admin);
    };
    routes.gate("GET", "/api/e2e", [e2eAllowed](auto& req, auto& res) { return !e2eAllowed(req, res, false); });
    routes.Get("/api/e2e", [e2eState, e2eAllowed](auto& req, auto& res) {
        bool admin = false;
        if (!e2eAllowed(req, res, false, &admin)) return;
        res.set_content(e2eState->get(admin).dump(), "application/json");
    });
    for (bool enable : {true, false}) {
        string path = enable ? "/api/e2e/enable" : "/api/e2e/statements";
        routes.gate("POST", path, [e2eAllowed](auto& req, auto& res) { return !e2eAllowed(req, res, true); });
        routes.Post(path, [dataDir, e2eState, e2eAllowed, cookieToken, enable](const httplib::Request& req, httplib::Response& res) {
            if (!e2eAllowed(req, res, true)) return;
            string credential = cookieToken(req);
            auto op = token::verifyOperator(dataDir.string(), credential);
            if (!op) { e2estate::error(res, 401, "sign_in_required"); return; }
            if (!requireJson(req, res)) { e2estate::error(res, 415, "bad_request", res.body); return; }
            Json body = jsafe::parse(req.body);
            Json result = e2eState->post(enable, body, op->name, nowUnixMs(), res.status);
            res.set_content(result.dump(), "application/json");
        });
    }

    routes.gate("GET", "/api/tenant", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 1);
    });
    routes.Get("/api/tenant", [dataDir, requireRole](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        lock_guard<mutex> lock(g_tenantMutex);
        res.set_content(dumpSafeS(loadTenant(dataDir)), "application/json");
    });

    // The serve-wide description belongs to everyone in this serve, so an
    // operator whose scope is narrowed to some apps cannot change it.
    routes.gate("POST", "/api/tenant/description", [requireSession](auto& req, auto& res) {
        return !requireSession(req, res, 2);
    });
    routes.Post("/api/tenant/description", [dataDir, requireSession, currentOp, parseBody](
                                             const httplib::Request& req, httplib::Response& res) {
        if (!requireSession(req, res, 2)) return;
        auto op = currentOp(req, res);
        if (res.status >= 400) return;
        if (op && (op->scopeInvalid || !op->scope.empty())) {
            res.status = 403;
            res.set_content("only an operator who sees every app can change this", "text/plain");
            return;
        }
        Json body;
        if (!parseBody(req, res, body)) return;
        string text, err = cleanDescription(jsafe::str(body, "text"), text);
        if (!err.empty()) { res.status = 400; res.set_content(err, "text/plain"); return; }
        string by = op ? op->name : string("open dashboard");
        int64_t now = nowUnixMs();
        string at = localStampMs(now, "%Y-%m-%dT%H:%M:%S");
        {
            lock_guard<mutex> lock(g_tenantMutex);
            if (jsafe::str(loadTenant(dataDir), "description") == text) {
                res.set_content("ok", "text/plain");
                return;
            }
            Json t = {{"description", text}, {"editedBy", by}, {"editedAt", at}};
            error_code ec;
            if (!token::createRegistryDir(tenantPath(dataDir).parent_path()) ||
                !fileutil::writeAtomic(tenantPath(dataDir), t.dump(2) + "\n")) {
                res.status = 500;
                res.set_content("could not save the description", "text/plain");
                return;
            }
            string ev = text.empty() ? "serve description cleared by " + by
                                     : "serve description changed by " + by;
            fs::create_directories(dataDir / "state", ec);
            fileutil::appendDurable(dataDir / "state" / "tenant-events.jsonl",
                                    dumpSafeRow(Json{{"at", at}, {"event", "description"}, {"text", ev}}));
            logNotice("anchorbolt") << ev;
        }
        res.set_content("ok", "text/plain");
    });

    // Approvals: pending + recently decided mutating calls. Any logged-in role
    // may look (the dashboard badge), scope-filtered like everything else.
    // A call's arguments only for whom /api/approvals/decide admits: an
    // operator+ dashboard session (the list is in their scope already), or
    // anyone in open mode. Viewers and share links get the entry without them.
    routes.gate("GET", "/api/approvals", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 1);
    });
    routes.Get("/api/approvals", [dataDir, requireRole, currentOp, cookieToken](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        auto op = currentOp(req, res);
        if (res.status >= 400) return;
        string d = dataDir.string();
        bool decider = !token::signInRequired(d) ||
                       (op && token::roleRank(op->role) >= 2 && cookieToken(req).rfind("os-", 0) == 0);
        int64_t now = time(nullptr);
        Json list = Json::array();
        lock_guard<mutex> lock(g_approvalsMutex);
        for (auto& [id, a] : g_approvals) {
            bool unreadable = false;
            if (op && !opSeesApp(op, d, a.app, &unreadable)) {
                if (!unreadable) continue;
                res.status = 500;
                res.set_content("the app registry cannot be read", "text/plain");
                return;
            }
            // decided entries linger 10 min for context, then drop off the list
            if (a.status != "pending" && now - a.created > 600) continue;
            list.push_back(decider ? approvalJsonForDecider(id, a) : approvalJson(id, a));
        }
        res.set_content(dumpSafeS(list), "application/json");
    });

    // Human decision from the dashboard: operator+ whose scope covers the app.
    routes.gate("POST", "/api/approvals/decide", [requireSession](auto& req, auto& res) {
        return !requireSession(req, res, 2);
    });
    routes.Post("/api/approvals/decide", [dataDir, requireSession, currentOp, appInScope, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireSession(req, res, 2)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string id = jsafe::str(body, "id");
        bool approve = jsafe::boolean(body, "approve", false);
        auto op = currentOp(req, res);
        if (res.status >= 400) return;
        {
            lock_guard<mutex> lock(g_approvalsMutex);
            auto it = g_approvals.find(id);
            if (it == g_approvals.end()) { res.status = 404; res.set_content("unknown approval id", "text/plain"); return; }
            if (op && !appInScope(op, res, it->second.app)) {
                if (res.status == 500) return;
                res.status = 404; res.set_content("unknown approval id", "text/plain"); return;
            }
        }
        string err;
        if (!decideApproval(dataDir, id, approve, op ? op->name : "operator", &err)) {
            res.status = 409;
            res.set_content(err, "text/plain");
            return;
        }
        Json out = {{"ok", true}};
        {
            lock_guard<mutex> lock(g_approvalsMutex);
            auto it = g_approvals.find(id);
            if (it != g_approvals.end()) out["approval"] = approvalJsonForDecider(id, it->second);
        }
        res.set_content(dumpSafeS(out), "application/json");
    });

    // Notify sinks (settings "Notify" tab): the raw config/notify.json array. Admin
    // only — webhook URLs are secrets, and admins are the ones who manage them.
    routes.gate("GET", "/api/admin/sinks", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Get("/api/admin/sinks", [dataDir, requireRole](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json arr = Json::array();
        ifstream in(sinksPath(dataDir));
        if (in) {
            try {
                Json j = jsafe::parseOrThrow(in);
                if (j.is_array()) arr = j;
                else if (j.is_object() && j["sinks"].is_array()) arr = j["sinks"];
            } catch (...) {}
        }
        res.set_content(arr.dump(), "application/json");
    });

    // Replace the whole sink list and re-arm the notifier immediately.
    routes.gate("POST", "/api/admin/sinks", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Post("/api/admin/sinks", [dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        if (!body.is_array()) { res.status = 400; res.set_content("expected a JSON array", "text/plain"); return; }
        // Entries unchanged from the saved list pass as they are; new or edited
        // ones must satisfy the API rules (see validateApiSink).
        Json existing = Json::array();
        {
            ifstream in(sinksPath(dataDir));
            if (in) {
                Json j = jsafe::parse(in);
                if (j.is_array()) existing = j;
                else if (j.is_object() && j.contains("sinks") && j["sinks"].is_array()) existing = j["sinks"];
            }
        }
        for (const auto& e : body) {
            string why = validateApiSink(e, &existing);
            if (!why.empty()) { res.status = 400; res.set_content("invalid sink: " + why, "text/plain"); return; }
        }
        {
            if (!token::createRegistryDir(sinksPath(dataDir).parent_path()) ||
                !fileutil::writeAtomic(sinksPath(dataDir), body.dump(2) + "\n")) {
                res.status = 500; res.set_content("could not save", "text/plain"); return;
            }
        }
        int n = loadServeSinks(dataDir);
        res.set_content(Json{{"ok", true}, {"armed", n}}.dump(), "application/json");
    });

    // Fire a "test" event through ONE sink config (as posted, not as saved) so
    // a URL can be verified before committing it. Synchronous: waits for the
    // delivery attempt and reports whether it went out.
    routes.gate("POST", "/api/admin/sinks/test", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Post("/api/admin/sinks/test", [dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string why = validateApiSink(body);
        if (!why.empty()) { res.status = 400; res.set_content("invalid sink: " + why, "text/plain"); return; }
        auto cfgs = parseSinks(Json::array({body}), dataDir);
        if (cfgs.empty()) { res.status = 400; res.set_content("invalid sink (missing url?)", "text/plain"); return; }
        const SinkConfig& c = cfgs[0];
        // One direct, synchronous delivery so the outcome can be REPORTED —
        // the whole point of a test button. Heartbeat (kuma) sinks get one
        // ?status=up ping; event sinks get a rendered "test" event.
        tcx::curl::HttpClient cli;
        cli.setBaseUrl(c.url);
        cli.setTimeout(5);
        cli.setFollowRedirects(true);
        tcx::curl::HttpResponse r;
        if (c.heartbeat) {
            string sep = c.url.find('?') == string::npos ? "?" : "&";
            r = cli.request(c.method, sep + "status=up&msg=test", "", c.contentType);
        } else {
            string tmplBody = c.bodyTemplate;
            bool js = c.contentType.find("json") != string::npos;
            auto sub = [&](const char* key, const string& v) {
                string esc = v;
                if (js) {
                    string o;
                    for (char ch : esc) {
                        if (ch == '"' || ch == '\\') { o += '\\'; o += ch; }
                        else if (ch == '\n') o += "\\n";
                        else o += ch;
                    }
                    esc = o;
                }
                for (size_t pos = 0; (pos = tmplBody.find(key, pos)) != string::npos;
                     pos += esc.size())
                    tmplBody.replace(pos, strlen(key), esc);
            };
            sub("{{app}}", "test");
            sub("{{event}}", "test");
            sub("{{msg}}", "test notification from AnchorBolt");
            sub("{{time}}", getTimestampString("%Y-%m-%dT%H:%M:%S"));
            r = cli.request(c.method, "", tmplBody, c.contentType);
        }
        res.set_content(Json{{"ok", r.ok()},
                            {"status", r.statusCode},
                            {"error", r.ok() ? "" : (r.statusCode ? "HTTP " + to_string(r.statusCode) : r.error)}}.dump(),
                        "application/json");
    });

    // Answers for a change of operators.json that was not made; true = it was.
    auto operatorStored = [](httplib::Response& res, Stored how) {
        if (how == Stored::Ok) return true;
        res.status = how == Stored::NotFound ? 404 : how == Stored::Busy ? 503 : 500;
        string problem = token::lastRegistryProblem();
        res.set_content(how == Stored::NotFound ? "no such operator"
                        : how == Stored::Busy   ? "nothing was changed: the registry is busy, try again"
                        : problem.empty()       ? "could not write the operator registry"
                                                : problem, "text/plain");
        return false;
    };

    routes.gate("GET", "/api/admin/operators", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Get("/api/admin/operators", [dataDir, requireRole](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        bool unreadable = false;
        Json ops = token::listOperators(dataDir.string(), &unreadable);
        if (unreadable) {
            res.status = 500;
            res.set_content("the operator registry cannot be read", "text/plain");
            return;
        }
        res.set_content(dumpSafeS(ops), "application/json");
    });

    routes.gate("POST", "/api/admin/operator/new", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Post("/api/admin/operator/new", [operatorStored, dataDir, requireRole, parseBody, parseScope, cookieToken](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string name = body.value("name", "");
        string role = body.value("role", "");
        if (name.empty()) { res.status = 400; res.set_content("name required", "text/plain"); return; }
        size_t clients = oauth::grantsOf(dataDir.string(), name);   // replaced with the operator
        Stored how = Stored::Ok;
        string tok, session;
        bool denied = false;
        string requester = cookieToken(req);
        try { tok = token::mintOperator(dataDir.string(), name, role, parseScope(body.value("scope", Json())),
                                        &how, requester, &session, &denied); }
        catch (const osrandom::Unavailable&) {
            res.status = 500;
            res.set_content("random source unavailable", "text/plain");
            return;
        }
        bool syncFailed = token::lastRegistrySyncFailed();
        if (denied) { res.status = 401; res.set_content("unauthorized", "text/plain"); return; }
        if (how == Stored::NotFound) { res.status = 400; res.set_content("invalid role (viewer|operator|admin)", "text/plain"); return; }
        if (!operatorStored(res, how)) return;
        // The plaintext token is returned ONCE — the UI shows it and nowhere else.
        Json reply = {{"name", name}, {"token", tok}, {"disconnected", clients}};
        if (syncFailed) reply["warning"] = token::newTokenWarning;
        if (!session.empty()) {
            res.set_header("Set-Cookie", g_cookieNames.session + "=" + session + cookieFlags(req) + "; Max-Age=2592000");
            expirePlainCookies(req, res, dataDir);
            reply["signedIn"] = true;
        }
        res.set_content(dumpSafeS(reply), "application/json");
    });

    // Share links: a viewer-scoped token delivered as a URL (?share=...). Admin
    // mints one with a scope + optional expiry; recipients get read-only access
    // to just those apps, no login. The token is shown once (it's in the URL).
    routes.gate("GET", "/api/admin/shares", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Get("/api/admin/shares", [dataDir, requireRole](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Stored how;
        Json shares = token::listShares(dataDir.string(), &how);
        if (how != Stored::Ok) {
            res.status = how == Stored::Busy ? 503 : 500;
            res.set_content(how == Stored::Busy ? "the share registry is busy, try again"
                                               : "the share registry cannot be read", "text/plain");
            return;
        }
        res.set_content(dumpSafeS(shares), "application/json");
    });
    routes.gate("POST", "/api/admin/share/new", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Post("/api/admin/share/new", [dataDir, requireRole, parseBody, parseScope](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        int days = body.value("days", 0);   // 0 = never expires
        string tok;
        try {
            tok = token::mintShare(dataDir.string(), parseScope(body.value("scope", Json())),
                                   days > 0 ? days * 86400 : 0);
        } catch (const osrandom::Unavailable&) {
            res.status = 500;
            res.set_content("random source unavailable", "text/plain");
            return;
        }
        if (tok.empty()) { res.status = 500; res.set_content("could not mint share", "text/plain"); return; }
        res.set_content(dumpSafeS(Json({{"token", tok}})), "application/json");
    });
    routes.gate("POST", "/api/admin/share/revoke", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Post("/api/admin/share/revoke", [operatorStored, dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        Stored how;
        size_t uniqueLength = 0;
        if (!token::revokeShare(dataDir.string(), body.value("id", ""), &how, &uniqueLength)) {
            if (uniqueLength) {
                res.status = 409;
                res.set_content("the id matches more than one share link: give at least " +
                                to_string(uniqueLength) + " characters", "text/plain");
            } else if (how == Stored::NotFound) { res.status = 404; res.set_content("not found", "text/plain"); }
            else operatorStored(res, how);
            return;
        }
        res.set_content("ok", "text/plain");
    });

    routes.gate("POST", "/api/admin/operator/revoke", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Post("/api/admin/operator/revoke", [operatorStored, dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        if (!operatorStored(res, token::revokeOperator(dataDir.string(), body.value("name", "")))) return;
        res.set_content("ok", "text/plain");
    });

    routes.gate("POST", "/api/admin/operator/scope", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Post("/api/admin/operator/scope", [operatorStored, dataDir, requireRole, parseBody, parseScope](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        if (!operatorStored(res, token::setOperatorScope(dataDir.string(), body.value("name", ""),
                                                         parseScope(body.value("scope", Json()))))) return;
        res.set_content("ok", "text/plain");
    });

    routes.gate("GET", "/api/admin/agents", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Get("/api/admin/agents", [dataDir, requireRole](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        bool unreadable = false;
        Json agents = token::listAgents(dataDir.string(), &unreadable);
        if (unreadable && agents.empty()) {
            res.status = 500;
            res.set_content("the app registry cannot be read", "text/plain");
            return;
        }
        res.set_content(dumpSafeS(agents), "application/json");
    });

    routes.gate("POST", "/api/admin/agent/revoke", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Post("/api/admin/agent/revoke", [operatorStored, dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string id = body.value("id", "");
        Stored how;
        bool revoked = token::revokeAgent(dataDir.string(), id, &how);
        if (!revoked) {
            if (how == Stored::NotFound) {
                g_agents.wake(id);   // the token may have been revoked by a command
                res.status = 404;
                res.set_content("no such agent", "text/plain");
            }
            else operatorStored(res, how);
            if (!token::lastRegistrySyncFailed()) return;
        }
        g_agents.wake(id);
        // Revoke = decommission: drop it from the wall now (it can't report
        // again) unless it was deliberately hidden. Persist the removal.
        {
            lock_guard<mutex> lock(g_appsMutex);
            auto it = g_apps.find(id);
            if (it != g_apps.end() && !it->second.hidden) g_apps.erase(it);
        }
        flushAppRegistry(dataDir);
        if (revoked) res.set_content("ok", "text/plain");
    });

    // Mint a single-use pairing code for an app. Its supervisor redeems it
    // with `anchorbolt start --pair <code>` — no token ever gets copied by hand.
    routes.gate("POST", "/api/admin/pair-code", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 3);
    });
    routes.Post("/api/admin/pair-code", [dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string app = body.value("app", "");
        if (!validAppId(app)) { res.status = 400; res.set_content("invalid app id", "text/plain"); return; }
        string code;
        Stored how;
        try { code = token::mintPairCode(dataDir.string(), app, 600, &how); }
        catch (const osrandom::Unavailable&) {
            res.status = 500;
            res.set_content("random source unavailable", "text/plain");
            return;
        }
        if (code.empty()) {
            res.status = how == Stored::Busy ? 503 : 500;
            res.set_content(how == Stored::Busy ? "busy, try again" : "could not mint code", "text/plain");
            return;
        }
        res.set_content(dumpSafeS(Json({{"code", code}, {"app", app}, {"expiresSec", 600}})), "application/json");
    });

    // Mint a single-use login code for an operator (dashboard sign-in without
    // pasting the op-... token).
    auto adminLoginCodeRefused = [dataDir, requireRole, cookieToken](auto& req, auto& res) {
        if (!requireRole(req, res, 3)) return true;
        // Minting a login code needs an admin identity even in open mode.
        auto op = verifyRequestOperator(dataDir.string(), cookieToken(req), res);
        if (res.status == 500) return true;
        if (op && token::roleRank(op->role) >= 3) return false;
        res.status = 401; res.set_content("unauthorized", "text/plain"); return true;
    };
    routes.gate("POST", "/api/admin/login-code", adminLoginCodeRefused);
    routes.Post("/api/admin/login-code", [dataDir, adminLoginCodeRefused, parseBody, cookieToken](const httplib::Request& req, httplib::Response& res) {
        if (adminLoginCodeRefused(req, res)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string name = body.value("name", "");
        string code;
        Stored how;
        bool denied = false;
        // The admin is checked again with the mint. A code is only for an
        // existing operator, so there is no open mode here: no credential, no code.
        string admin = cookieToken(req);
        if (admin.empty()) {
            res.status = 401; res.set_content("unauthorized", "text/plain"); return;
        }
        try { code = token::mintLoginCodeAsAdmin(dataDir.string(), name, 600, admin, &how, &denied); }
        catch (const osrandom::Unavailable&) {
            res.status = 500;
            res.set_content("random source unavailable", "text/plain");
            return;
        }
        if (denied) { res.status = 401; res.set_content("unauthorized", "text/plain"); return; }
        if (code.empty()) {
            res.status = how == Stored::NotFound ? 404 : how == Stored::Busy ? 503 : 500;
            res.set_content(how == Stored::NotFound ? "no such operator" :
                            how == Stored::Busy ? "busy, try again" : "could not mint code", "text/plain");
            return;
        }
        res.set_content(dumpSafeS(Json({{"code", code}, {"name", name}, {"expiresSec", 600}})), "application/json");
    });

    // ---- code redemption (NO auth — the code itself is the credential) -------

    // Operator login by code: redeem, mint a SESSION token (os-...), set the
    // same abtoken cookie. The session resolves back to the operator on every
    // request, so revoking the operator kills the session automatically.
    routes.Post("/api/login/code", [dataDir, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (codeGuardBlocked()) { res.status = 429; res.set_content("too many attempts, try later", "text/plain"); return; }
        Json body;
        if (!parseBody(req, res, body)) return;
        if (!token::codeMayBeLive(dataDir.string(), jsafe::str(body, "code"))) {
            codeGuardFail();
            res.status = 401;
            res.set_content("invalid or expired code", "text/plain");
            return;
        }
        string credential;
        try { credential = "os-" + secret::mint(); }
        catch (const osrandom::Unavailable&) {
            res.status = 500;
            res.set_content("random source unavailable", "text/plain");
            return;
        }
        Stored how;
        string name;
        string sess = token::loginWithCode(dataDir.string(), jsafe::str(body, "code"), credential, name, &how);
        if (sess.empty()) {
            if (how == Stored::NotFound) codeGuardFail();
            res.status = how == Stored::NotFound ? 401 : how == Stored::Busy ? 503 : 500;
            res.set_content(how == Stored::NotFound ? "invalid or expired code" :
                            how == Stored::Busy ? "busy, try again" : "could not mint session", "text/plain");
            return;
        }
        auto op = verifyRequestOperator(dataDir.string(), sess, res);  // resolve role for the reply
        if (res.status == 500) return;
        res.set_header("Set-Cookie", g_cookieNames.session + "=" + sess + cookieFlags(req) +
                       "; Max-Age=2592000");
        expirePlainCookies(req, res, dataDir);
        res.set_content(dumpSafeS(Json({{"name", name}, {"role", op ? op->role : "viewer"}})), "application/json");
    });


    // Dashboard -> agent command bridge. Blocks until the agent replies (or
    // 15s). Restart is handled by the supervisor itself; 'call' relays an MCP
    // tool call to the app (agent-side allowlist applies).
    routes.gate("POST", R"(/api/command/([^/]+))", [requireSession](auto& req, auto& res) {
        return !requireSession(req, res, 2);
    });
    routes.Post(R"(/api/command/([^/]+))", [requireSession, appVisible, currentOp](const httplib::Request& req, httplib::Response& res) {
        if (!requireSession(req, res, 2)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, res, id)) return;
        if (!requireJson(req, res)) return;
        Json body = jsafe::parse(req.body);
        if (!body.is_object()) {
            res.status = 400;
            res.set_content("invalid JSON", "text/plain");
            return;
        }
        string action = jsafe::str(body, "action");
        if (action != "restart" && action != "call" && action != "list_tools" &&
            action != "update" && action != "rollback" && action != "reboot") {
            res.status = 400;
            res.set_content("unknown action", "text/plain");
            return;
        }
        if (action == "reboot") {
            // The venue names the requester in its event: ours, not the client's.
            auto op = currentOp(req, res);
            if (res.status >= 400) return;
            body["by"] = (op ? op->name : string("open")) + " (dashboard)";
        }
        markWatched(id, false);   // the command releases a held poll itself
        Json reply = dashboardCommandReply(g_agents.command(id, body));
        res.set_content(dumpSafeS(reply), "application/json");
    });

    // The dashboard, its CSS and JS: served without auth (the page shows its
    // own login overlay on a 401 from the API; the files hold no data).
    routes.Get("/", [](const httplib::Request&, httplib::Response& res) {
        if (auto f = dashboardPage("index.html")) replyDashboardFile(res, *f);
        else res.status = 404;
    });
    routes.Get(R"(/assets/[^/]+)", [](const httplib::Request& req, httplib::Response& res) {
        if (auto f = dashboardAsset(req.path)) replyDashboardFile(res, *f);
        else res.status = 404;
    });

    // Webhook setup guide, linked from the settings Notify tab (opens in a new
    // tab). Static documentation, no secrets — served without auth.
    routes.Get("/help/notify", [](const httplib::Request&, httplib::Response& res) {
        if (auto f = dashboardPage("notify-help.html")) replyDashboardFile(res, *f);
        else res.status = 404;
    });

    // ---- venue endpoints (/api/v/, docs/PROTOCOL.md) ----------------------------
    // Requests name their wire number and supported range, in the JSON body
    // or the first framed header. The request number must be in both ranges;
    // accepted replies choose the upper overlap. Refusals get 400 version_mismatch,
    // logged once per app and what it said. The version is only for the dashboard.
    auto protoRefused = [](const httplib::Request& req, httplib::Response& res, const string& id,
                           const Json& said, bool preAuth = false) {
        auto decision = proto::checkRequest(said, g_protoRange, proto::processRange());
        res.user_data.set("proto", decision.replyProto);
        if (decision.number) return false;
        static mutex warnedMu;
        struct Reports { set<string> seen; bool full = false; };
        static Reports apps, bootstrap;   // app + version + protocol fields
        auto& warned = preAuth ? bootstrap : apps;
        const size_t limit = preAuth ? 256 : 4096;
        bool first = false, nowFull = false;
        auto version = said.find("version");
        string versionKey = version != said.end() && version->is_string()
                                ? proto::versionField(said) : proto::fieldText(said, "version");
        string key = Json::array({id, versionKey, proto::fieldText(said, "proto"),
                                  proto::fieldText(said, "protoMin"), proto::fieldText(said, "protoMax")}).dump(
                                      -1, ' ', false, Json::error_handler_t::replace);
        {
            lock_guard<mutex> lock(warnedMu);
            if (warned.seen.size() < limit) first = warned.seen.insert(key).second;
            else if (!warned.full && !warned.seen.count(key)) nowFull = warned.full = true;
        }
        const string& text = decision.message;
        if (first)
            logWarning("anchorbolt") << "'" << id << "' sent " << req.path << ": " << text;
        if (nowFull)
            logWarning("anchorbolt") << "version mismatches from " << limit
                                     << (preAuth ? " pairing / whoami" : " app")
                                     << " / protocol reports logged; further ones are answered 400 "
                                        "but not logged until serve restarts";
        venueError(res, 400, proto::kErrVersionMismatch, text);
        return true;
    };

    // The checks every per-app venue endpoint starts with: the app id, the
    // agent token, the content type. True = refused (the reply is set).
    auto venueRefused = [authOk](const httplib::Request& req, httplib::Response& res,
                                 const string& id, const char* contentType) {
        if (!validAppId(id)) {
            venueError(res, 400, proto::kErrBadRequest, "invalid app id");
            return true;
        }
        bool unreadable = false;
        if (!authOk(req, id, &unreadable)) {
            if (unreadable) venueError(res, 500, proto::kErrServerError, "the app registry cannot be read");
            else venueError(res, 401, proto::kErrUnauthorized,
                            "unauthorized: the agent token is not valid for app '" + id + "'");
            return true;
        }
        return !venueContentType(req, res, contentType);
    };

    // A JSON body: an object, else 400 bad_request. True = refused.
    auto jsonRefused = [](const httplib::Request& req, httplib::Response& res, Json& body,
                          int limit = jsafe::kMaxNesting) {
        body = jsafe::parse(req.body, limit);
        if (body.is_object()) return false;
        venueError(res, 400, proto::kErrBadRequest, "invalid JSON (an object expected)");
        return true;
    };

    // Venue pairing: redeem the code, mint an agent token for its app, hand
    // both back. `anchorbolt start --pair` calls this before it does anything.
    // An incompatible protocol is refused before the code is looked at,
    // so the code is not used up.
    routes.Post("/api/v/pair", [dataDir, protoRefused, jsonRefused](const httplib::Request& req, httplib::Response& res) {
        if (codeGuardBlocked()) {
            venueError(res, 429, proto::kErrRateLimited, "too many attempts, try later");
            return;
        }
        if (!venueContentType(req, res, "application/json")) return;
        Json body;
        if (jsonRefused(req, res, body)) return;
        if (protoRefused(req, res, "(pairing)", body, true)) return;
        string credential;
        try { credential = "tc-" + secret::mint(); }
        catch (const osrandom::Unavailable&) {
            venueError(res, 500, proto::kErrServerError, "random source unavailable");
            return;
        }
        Stored how;
        auto redeemed = token::redeemCode(dataDir.string(), jsafe::str(body, "code"), &how);
        if (how == Stored::Busy || how == Stored::Failed) {
            venueError(res, 500, proto::kErrServerError,
                       how == Stored::Busy ? "busy, try again" : "could not redeem code");
            return;
        }
        if (!redeemed || redeemed->first != "pair") {
            codeGuardFail();
            venueError(res, 401, proto::kErrUnauthorized, "invalid or expired code");
            return;
        }
        string app = redeemed->second;
        string tok = token::mintAgent(dataDir.string(), app, credential);
        if (tok.empty()) { venueError(res, 500, proto::kErrServerError, "could not mint token"); return; }
        g_agents.wake(app);
        logNotice("anchorbolt") << "paired app '" << app << "' via code";
        res.set_content(dumpSafeS(venueFields(res, {{"ok", true}, {"app", app}, {"token", tok}})),
                        "application/json");
    });

    // Token -> id: an app started with only its agent token (no client-side
    // id) resolves its server-assigned id here once, then caches it. The token
    // is the credential; a bad one gets 401 unauthorized.
    routes.Post("/api/v/whoami", [dataDir, protoRefused, jsonRefused](const httplib::Request& req, httplib::Response& res) {
        if (!venueContentType(req, res, "application/json")) return;
        Json body;
        if (jsonRefused(req, res, body)) return;
        if (protoRefused(req, res, "(whoami)", body, true)) return;
        string h = req.get_header_value("Authorization");
        const string prefix = "Bearer ";
        bool unreadable = false;
        auto id = (h.rfind(prefix, 0) == 0)
                      ? token::resolveAgent(dataDir.string(), h.substr(prefix.size()), &unreadable)
                      : nullopt;
        if (!id) {
            if (unreadable) venueError(res, 500, proto::kErrServerError, "the app registry cannot be read");
            else venueError(res, 401, proto::kErrUnauthorized, "invalid token");
            return;
        }
        res.set_content(dumpSafeS(venueFields(res, {{"ok", true}, {"app", *id}})),
                        "application/json");
    });

    // Venue push: records (Records.h), framed (Frames.h). Item 0 is the batch
    // header; every later item is one record, JSON or JPEG or opaque bytes by
    // its kind. JSON records and images share one request.
    routes.gate("POST", R"(/api/v/([^/]+)/records)", [venueRefused](auto& req, auto& res) {
        return venueRefused(req, res, req.matches[1], frames::kContentType);
    });
    routes.Post(R"(/api/v/([^/]+)/records)", [dataDir, venueRefused, protoRefused](const httplib::Request& req, httplib::Response& res) {
        string id = req.matches[1];
        if (venueRefused(req, res, id, frames::kContentType)) return;
        vector<frames::Item> items;
        string err;
        // At most the batch header and kMaxBatchRecords records: parsing
        // stops at the first item past that (no huge item list in memory).
        bool tooMany = false;
        if (!frames::parse(req.body, items, err, 1 + records::kMaxBatchRecords, &tooMany)) {
            if (tooMany)
                venueError(res, 413, proto::kErrTooLarge,
                           "more than " + to_string(records::kMaxBatchRecords) + " records in one request");
            else
                venueError(res, 400, proto::kErrBadRequest, "malformed frames: " + err);
            return;
        }
        if (protoRefused(req, res, id, items[0].header)) return;
        const Json& bh = items[0].header;
        string spool = jsafe::str(bh, "spool");
        int64_t sentAt = jsafe::i64(bh, "sentAt");
        if (items[0].size != 0 || spool.empty() || spool.size() > 64 || sentAt <= 0) {
            venueError(res, 400, proto::kErrBadRequest,
                       "the batch header needs spool (1-64 chars) and sentAt, and no body");
            return;
        }
        vector<uint64_t> seqs;
        uint64_t highestSeq = 0;
        vector<InRecord> recs;
        recs.reserve(items.size() - 1);
        for (size_t i = 1; i < items.size(); ++i) {
            const frames::Item& it = items[i];
            InRecord in;
            in.seq = jsafe::u64(it.header, "seq");
            if (in.seq > 0) seqs.push_back(in.seq);
            in.atMs = jsafe::i64(it.header, "at");
            in.kind = jsafe::str(it.header, "kind");
            if (in.seq == 0 || in.atMs <= 0) continue;   // malformed: nothing to settle
            highestSeq = max(highestSeq, in.seq);
            auto bodyJson = [&] { return jsafe::parse(string_view(it.body, it.size), jsafe::kMaxAppNesting); };
            if (in.kind == "heartbeat") {
                in.data = bodyJson();
                in.responding = jsafe::boolean(it.header, "responding", true);
                in.screenshots = jsafe::boolean(it.header, "screenshots", true);
                in.refuses = parseRefusedGroups(jsafe::array(it.header, "refuses"));
            } else if (in.kind == "event") {
                Json b = bodyJson();
                in.data = {{"event", jsafe::str(it.header, "event", "alert")}, {"text", jsafe::str(b, "text")}};
                string origin = jsafe::str(it.header, "origin");
                if (!origin.empty() && origin.size() <= 32 && validAppId(origin)) in.data["origin"] = origin;
            } else if (in.kind == "remote-desktop") {
                in.data = bodyJson();
            } else {   // thumb, image and kinds this server does not know: bytes
                in.name = jsafe::str(it.header, "name");
                in.bytes = it.body;
                in.size = it.size;
                if ((in.kind == "thumb" || in.kind == "image") && in.size == 0 &&
                    jsafe::str(it.header, "omitted") == "too_large") {
                    in.omitted = "too_large";
                    in.omittedSize = min(jsafe::u64(it.header, "size"), uint64_t(1) << 53);
                }
            }
            recs.push_back(std::move(in));
        }
        uint64_t from = jsafe::u64(bh, "from");
        recgaps::Ranges gone;
        if (!recgaps::parseGone(bh, from, seqs, gone, err)) {
            venueError(res, 400, proto::kErrBadRequest, err);
            return;
        }
        IngestReply r = ingestRecords(dataDir, id, spool, from, sentAt, recs, gone, highestSeq);
        if (r.status == 400) {
            venueError(res, 400, proto::kErrBadRequest, jsafe::str(r.body, "message"));
            return;
        }
        // Server event texts are recorded after ingestRecords releases its lock.
        if (r.missingNote) serveEvent(dataDir, id, "note", *r.missingNote, "server");
        for (auto& t : r.rdEvents) serveEvent(dataDir, id, "remote-desktop", t);
        if (r.messageSummary) serveMessageSummary(dataDir, id, *r.messageSummary);
        res.status = r.status;
        res.set_content(dumpSafeS(venueFields(res, std::move(r.body))), "application/json");
    });

    routes.gate("GET", R"(/api/image/([^/]+)/([^/]+))", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 1);
    });
    routes.Get(R"(/api/image/([^/]+)/([^/]+))", [requireRole, appVisible](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        string name = req.matches[2];
        if (!validAppId(id) || !validAppId(name)) { res.status = 400; return; }
        if (!appVisible(req, res, id)) return;
        lock_guard<mutex> lock(g_appsMutex);
        auto it = g_apps.find(id);
        if (it == g_apps.end()) { res.status = 404; return; }
        auto img = it->second.images.find(name);
        if (img == it->second.images.end() || img->second.jpeg.empty()) { res.status = 404; return; }
        res.set_content((const char*)img->second.jpeg.data(), img->second.jpeg.size(), "image/jpeg");
    });

    // Venue push: forwarded log lines (app log + supervisor events). Arrives
    // even while the app itself is down — the supervisor keeps reporting.
    // A batch claims a byte range of one local daily file, ending at "end":
    // {proto, protoMin, protoMax, version, src, file, end, lines, prev, reset?}. The venue
    // freezes an unconfirmed batch and resends it verbatim (at-least-once).
    //
    // Batches are chained: "prev" is the position the agent
    // believes we hold — (file, end) of the last batch we accepted, null if it
    // never shipped. A batch is appended only if we hold no position for that
    // source, prev matches ours, or "reset":true; otherwise 409 with our "pos",
    // and the agent resumes from there (rewinding when we lost data, e.g. a
    // data dir restored from an older copy). A batch ending exactly at our
    // position is the resend of one whose reply got lost: confirmed, not
    // appended. Replies are JSON {ok, proto, protoMin, protoMax, pos}; a different position is
    // the error log_moved (409) with our "pos". A failed append is answered
    // 507 storage_full and nothing advances, so it is retried instead of
    // being acknowledged and lost.
    routes.gate("POST", R"(/api/v/([^/]+)/log)", [venueRefused](auto& req, auto& res) {
        return venueRefused(req, res, req.matches[1], "application/json");
    });
    routes.Post(R"(/api/v/([^/]+)/log)", [dataDir, venueRefused, protoRefused, jsonRefused](const httplib::Request& req, httplib::Response& res) {
        string id = req.matches[1];
        if (venueRefused(req, res, id, "application/json")) return;
        Json body;
        if (jsonRefused(req, res, body)) return;
        if (protoRefused(req, res, id, body)) return;
        string src = jsafe::str(body, "src", "app");
        if (src != "app" && src != "sup") {
            venueError(res, 400, proto::kErrUnknownLogSrc, "unknown log source (app or sup)");
            return;
        }
        string bfile = jsafe::str(body, "file");
        int64_t bend = jsafe::i64(body, "end");
        const bool reset = jsafe::boolean(body, "reset");
        optional<pair<string, int64_t>> prev;
        if (const Json& pj = jsafe::object(body, "prev"); !jsafe::str(pj, "file").empty())
            prev = pair<string, int64_t>{jsafe::str(pj, "file"), jsafe::i64(pj, "end")};
        fs::path dir = appContentDir(dataDir, id);

        auto posJson = [](const pair<string, int64_t>* p) -> Json {
            return p ? Json{{"file", p->first}, {"end", p->second}} : Json();
        };
        auto reply = [&](const pair<string, int64_t>* p) {
            res.set_content(dumpSafeS(venueFields(res, {{"ok", true}, {"pos", posJson(p)}})),
                            "application/json");
        };

        // One app's batches are serialized here; the disk work below holds
        // only this per-app lock, never g_appsMutex.
        auto ing = logIngestFor(id);
        unique_lock<mutex> ingLock(ing->m);
        loadLogPos(dir, id, *ing);
        auto stIt = ing->pos.find(src);
        const pair<string, int64_t>* stored = stIt != ing->pos.end() ? &stIt->second : nullptr;
        if (stored && !reset && !(prev && *prev == *stored)) {
            if (!bfile.empty() && bfile == stored->first && bend == stored->second) {
                reply(stored);   // resend of the last accepted batch
                return;
            }
            venueError(res, 409, proto::kErrLogMoved,
                       "the server holds this log source at another position; continue from pos",
                       Json{{"pos", posJson(stored)}});
            return;
        }

        // Seed history before appending new lines, so old lines keep lower
        // seqs and the preload does not read back the rows appended below.
        {
            lock_guard<mutex> lock(g_appsMutex);
            preloadAppLogs(dataDir, id, g_apps[id]);
        }
        int64_t arrival = nowUnixMs();
        string now = localStampMs(arrival, "%H:%M:%S");
        string date = localStampMs(arrival, "%Y-%m-%d");
        finishLogDay(dir, id, *ing, date);
        vector<string> texts;
        for (auto& l : jsafe::array(body, "lines")) {
            if (l.is_string()) texts.push_back(l.get<string>());
        }
        string name = "log-" + date + ".jsonl";
        vector<Json> ordinary;
        vector<string> dumped;
        vector<uint64_t> sizes;
        for (const auto& text : texts) {
            ordinary.push_back({{"at", now}, {"src", src}, {"text", text}});
            dumped.push_back(dumpSafeRow(ordinary.back()));
            sizes.push_back(dumped.back().size());
        }
        Json pos = {{"file", bfile}, {"end", bend}, {"lines", texts.size()}, {"n", ing->files.gen + 1}};
        // Adding pos costs its JSON plus the comma, quoted key and colon.
        uint64_t posSize = !ordinary.empty() && !bfile.empty() ? dumpSafeS(pos).size() + 7 : 0;
        auto size = ing->files.sizes.find(name);
        auto plan = logcap::plan(ing->cap, src, now, arrival / 1000, sizes, posSize,
                                 size == ing->files.sizes.end() ? 0 : size->second, g_maxLogBytesPerDay);
        vector<Json> kept;
        string rows;
        if (plan.reopened) {
            auto reopened = ing->cap.day;
            reopened.limit = g_maxLogBytesPerDay;
            kept.push_back(logcap::again(reopened, now));
            rows += dumpSafeRow(kept.back());
        }
        // The batch's last stored row carries its position and stored line
        // count, so a crash before the position file is written loses no
        // stored lines (see "ingest positions").
        for (size_t i = 0; i < plan.stored; ++i) {
            if (i + 1 == plan.stored && !bfile.empty()) {
                pos["lines"] = plan.stored;
                ordinary[i]["pos"] = pos;
                dumped[i] = dumpSafeRow(ordinary[i]);
            }
            rows += dumped[i];
            kept.push_back(std::move(ordinary[i]));
        }
        if (plan.closes) {
            kept.push_back(logcap::reached(plan, src, now));
            rows += dumpSafeRow(kept.back());
        }
        if (!rows.empty()) {
            error_code ec;
            fs::create_directories(dir, ec);
            fs::path logPath = dir / name;
            uintmax_t end = 0;
            if (!fileutil::appendDurable(logPath, rows, &end)) {
                if (!ing->writeFailing) {
                    ing->writeFailing = true;
                    logError("anchorbolt") << "log from '" << id << "' NOT stored: cannot append to "
                                           << logPath.string() << " (disk full or not writable);"
                                           << " the agent keeps it and retries";
                }
                venueError(res, 507, proto::kErrStorageFull,
                           "log append failed on the server (disk full or not writable)");
                return;
            }
            ing->files.sizes[name] = end;
            ing->files.sinceCheckpoint += rows.size();
            if (ing->writeFailing) {
                ing->writeFailing = false;
                logNotice("anchorbolt") << "log from '" << id << "' is being stored again";
            }
        }
        ing->cap = std::move(plan.next);
        ing->files.sinceCheckpoint += plan.bytes;
        if (plan.reopened)
            logNotice("anchorbolt") << "'" << id << "': " << jsafe::str(kept.front(), "text");
        if (plan.closes)
            logWarning("anchorbolt") << "'" << id << "': " << jsafe::str(kept.back(), "text");
        const bool firstPos = !stored;
        if (!bfile.empty()) {
            ing->pos[src] = {bfile, bend};
            stored = &ing->pos[src];
        }
        // The lines are on disk, so the batch is acknowledged even if the
        // position file cannot be written: a stale position only makes
        // the agent resend. An empty batch with a position, a first copy,
        // and closing a source need a checkpoint. Later dropped lines do
        // not force one: resends are dropped again under the closed cap;
        // their bytes still count toward the checkpoint interval.
        if (!bfile.empty() || plan.lines || plan.reopened) {
            error_code ec;
            fs::create_directories(dir, ec);
            PosSync sync = (!bfile.empty() && firstPos) || !ing->files.any ? PosSync::Dir
                         : texts.empty() || plan.closes || ing->files.sinceCheckpoint >= kCheckpointBytes ? PosSync::File
                                                                                                        : PosSync::None;
            if (!saveLogPos(dir, *ing, sync))
                logWarning("anchorbolt") << "could not write " << (dir / "logpos.json").string();
        }
        {
            lock_guard<mutex> lock(g_appsMutex);
            auto& st = g_apps[id];
            appendLogRing(st, kept);
            copyLogCap(st, *ing, date);
        }
        reply(stored);
        ingLock.unlock();
        if (plan.alert)
            serveEvent(dataDir, id, "alert", "daily log limit reached (" + logcap::limitText(g_maxLogBytesPerDay) +
                       "): new log lines are not stored until " + logDayEndText(arrival), "server");
    });

    // Reads of one stored day (?date=) wait here for their turn, so many at once
    // do not add up in memory and disk. The live views, which poll without a
    // date, do not pass it.
    // A reader is an operator, however many sessions and browsers they use, or a
    // share link, whoever opened it. In open mode nobody can be told apart.
    auto enterGate = [currentOp, cookieToken](pastday::Gate& gate, const httplib::Request& req, httplib::Response& res) {
        auto op = currentOp(req, res);
        string reader = op ? readerOf(*op) : "";
        if (op && reader.empty()) reader = cookieToken(req);   // a share link
        if (res.status >= 400) return shared_ptr<void>();
        auto place = gate.enter(reader);
        if (!place) {
            res.status = 503;
            res.set_header("Retry-After", "5");
            res.set_content("other stored days are being read, try again", "text/plain");
        }
        return place;
    };
    auto enterDayRead = [enterGate, gate = make_shared<pastday::Gate>(pastday::kDayReads)](const httplib::Request& req,
                                                                                            httplib::Response& res) {
        return enterGate(*gate, req, res);
    };
    auto dayLines = [dataDir](const string& id, const string& prefix, const string& date) -> pastday::EachLine {
        return [file = appContentDir(dataDir, id) / (prefix + date + ".jsonl")](const function<void(string_view)>& line) {
            lz4file::eachLine(file, line);
        };
    };

    // Log lines newer than ?after=<seq> (0 = everything buffered).
    // Which days of stored logs exist for this app (newest first) — feeds the
    // detail panel's date picker so an operator can read past days, not just the
    // in-memory ring (which is only today's recent tail).
    routes.gate("GET", R"(/api/logdays/([^/]+))", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 1);
    });
    routes.Get(R"(/api/logdays/([^/]+))", [requireRole, appVisible, dataDir](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, res, id)) return;
        Json dates = Json::array();
        for (auto& f : dailyFiles(dataDir, id, "log-")) {
            string n = f.filename().string();          // log-YYYY-MM-DD.jsonl
            if (n.size() >= 20) dates.push_back(n.substr(4, 10));
        }
        res.set_content(Json({{"dates", dates}, {"today", getTimestampString("%Y-%m-%d")}}).dump(), "application/json");
    });

    // Which days of each kind are stored for this app (newest first), and how
    // long each kind is kept, so a page can tell a day past its retention from
    // a day without records. File names only; no day is read.
    routes.gate("GET", R"(/api/days/([^/]+))", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 1);
    });
    routes.Get(R"(/api/days/([^/]+))", [requireRole, appVisible, dataDir, keep = opt.retention](
                                           const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, res, id)) return;
        string today = getTimestampString("%Y-%m-%d");
        auto days = pastday::list(appContentDir(dataDir, id));
        Json out = {{"today", today}, {"zone", dayZoneText(today)},
                    {"keepDays", {{"heartbeat", keep.heartbeatDays}, {"event", keep.eventDays},
                                  {"log", keep.logDays}, {"image", keep.imageDays}}},
                    {"heartbeat", days.heartbeat}, {"event", days.event},
                    {"log", days.log}, {"image", days.image}};
        if (days.truncated) out["truncated"] = true;
        res.set_content(out.dump(), "application/json");
    });

    // Bulk export as a ZIP: logs.txt (concatenated daily files, oldest first) +
    // every thumbnail and statusImage JPEG in the range. range = today|month|all.
    // Made while it is sent, a line and an image at a time.
    routes.gate("GET", R"(/api/logdownload/([^/]+))", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 1);
    });
    routes.Get(R"(/api/logdownload/([^/]+))", [requireRole, appVisible, dataDir, enterGate,
                                               gate = make_shared<pastday::Gate>(pastday::kDownloads)](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, res, id)) return;
        string range = req.has_param("range") ? req.get_param_value("range") : "all";
        int maxDays = range == "today" ? 1 : range == "month" ? 31 : 1000000;
        auto now = chrono::system_clock::now();
        // JPEGs are named YYYYMMDD-HHMMSS.jpg; keep those on/after this cutoff.
        string cutoff = range == "all" ? ""
                      : range == "today" ? fmtTimePoint(now, "%Y%m%d")
                      : fmtTimePoint(now - chrono::hours(24) * 30, "%Y%m%d");
        auto files = dailyFiles(dataDir, id, "log-");   // newest first
        if ((int)files.size() > maxDays) files.resize(maxDays);
        reverse(files.begin(), files.end());
        auto place = enterGate(*gate, req, res);   // until the download ends
        if (!place) return;

        res.set_header("Content-Disposition",
                       "attachment; filename=\"" + id + "-export-" + range + ".zip\"");
        res.set_chunked_content_provider("application/zip", [place, files, cutoff, dir = appContentDir(dataDir, id)](
                                                                size_t, httplib::DataSink& sink) {
            struct Stopped {};   // the client is gone, serve ends, or the log changed: a broken download
            string out;
            auto flush = [&] {
                if (g_stop || (!out.empty() && !sink.write(out.data(), out.size()))) throw Stopped{};
                out.clear();
            };
            auto eachLog = [&](const function<void(const string&)>& text) {
                for (auto& f : files) {
                    string date = f.filename().string().substr(4, 10);
                    lz4file::eachLine(f, [&](string_view ln) {
                        if (g_stop) throw Stopped{};
                        string t;
                        try {
                            Json j = jsafe::parseOrThrow(ln, jsafe::kMaxStoredNesting);
                            t = date + " " + j.value("at", "") + " " + logRowText(j) + "\n";
                        } catch (...) { return; }
                        text(t);
                    });
                }
            };
            try {
                ZipWriter z([&](string_view b) {
                    out += b;
                    if (out.size() >= 64 * 1024) flush();
                    return true;
                });
                // Read once for the size and CRC, and once to send. Lines added
                // to the last day meanwhile are left out.
                uint64_t size = 0;
                uint32_t crc = 0;
                eachLog([&](const string& t) { size += t.size(); crc = ZipWriter::crc32(t, crc); });
                z.begin("logs.txt", crc, size);
                uint64_t left = size;
                uint32_t sent = 0;
                eachLog([&](const string& t) {
                    if (t.size() > left) { left = 0; return; }
                    left -= t.size();
                    sent = ZipWriter::crc32(t, sent);
                    z.data(t);
                });
                if (left || sent != crc) throw Stopped{};   // cleared or pruned meanwhile
                error_code ec;
                auto addJpegs = [&](const fs::path& from, const string& zprefix) {
                    for (fs::directory_iterator it(from, ec), end; !ec && it != end; it.increment(ec)) {
                        string n = it->path().filename().string();
                        if (n.size() < 12 || n.compare(n.size() - 4, 4, ".jpg") != 0) continue;
                        if (!cutoff.empty() && n.substr(0, 8) < cutoff) continue;
                        ifstream in(it->path(), ios::binary);
                        string data((istreambuf_iterator<char>(in)), istreambuf_iterator<char>());
                        if (!data.empty()) z.add(zprefix + n, data);
                    }
                };
                addJpegs(dir / "thumbs", "thumbs/");
                error_code ie;
                for (fs::directory_iterator it(dir / "images", ie), end; !ie && it != end; it.increment(ie)) {
                    error_code de;
                    if (it->is_directory(de)) addJpegs(it->path(), "images/" + it->path().filename().string() + "/");
                }
                z.finish();
                flush();
            } catch (...) { return false; }   // Stopped, or no memory
            sink.done();
            return true;
        });
    });

    // Clear: delete what is stored of today's log for one app, so that an app at
    // its daily cap has room again. GET says what would go; POST {"day"} repeats
    // the day from it, so a confirmation that crossed midnight deletes nothing.
    routes.gate("GET", R"(/api/log/([^/]+)/clear)", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 2);
    });
    routes.Get(R"(/api/log/([^/]+)/clear)", [requireRole, appVisible, dataDir](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 2)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; res.set_content("invalid app id", "text/plain"); return; }
        if (!appVisible(req, res, id)) return;
        auto result = todaysLog(dataDir, id);
        if (result.status != 200) {
            res.status = result.status; res.set_content(result.error, "text/plain"); return;
        }
        bool download = lz4file::dayExists(appContentDir(dataDir, id) / ("log-" + result.day + ".jsonl"));
        res.set_content(dumpSafeS(Json{{"day", result.day}, {"bytes", result.bytes}, {"lines", result.lines},
                                      {"download", download}}), "application/json");
    });
    routes.gate("POST", R"(/api/log/([^/]+)/clear)", [requireSession](auto& req, auto& res) {
        return !requireSession(req, res, 2);
    });
    routes.Post(R"(/api/log/([^/]+)/clear)", [dataDir, requireSession, appVisible, currentOp, parseBody](
                                               const httplib::Request& req, httplib::Response& res) {
        if (!requireSession(req, res, 2)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; res.set_content("invalid app id", "text/plain"); return; }
        if (!appVisible(req, res, id)) return;
        auto op = currentOp(req, res);
        if (res.status >= 400) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        if (!body.contains("day") || !body["day"].is_string()) {
            res.status = 400;
            res.set_content("day is required (YYYY-MM-DD, from GET)", "text/plain");
            return;
        }
        string by = op ? op->name : string("open dashboard");
        auto result = clearTodaysLog(dataDir, id, body["day"].get<string>(), by);
        res.status = result.status;
        if (result.status == 409) {
            res.set_content(dumpSafeS(Json{{"ok", false}, {"error", "day_changed"}, {"day", result.day}}), "application/json");
        } else if (result.status != 200) {
            res.set_content(result.error, "text/plain");
        } else {
            res.set_content(dumpSafeS(Json{{"ok", true}, {"day", result.day}, {"cleared", result.cleared},
                                          {"bytes", result.bytes}, {"lines", result.lines}}), "application/json");
        }
    });

    routes.gate("GET", R"(/api/log/([^/]+))", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 1);
    });
    routes.Get(R"(/api/log/([^/]+))", [requireRole, appVisible, enterDayRead, dayLines](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, res, id)) return;
        markWatched(id);   // the detail view polls this: its venue polls fast meanwhile
        // ?date=YYYY-MM-DD reads a whole day straight from disk (a static view);
        // no date = the live in-memory ring via the ?after= cursor.
        if (req.has_param("date")) {
            string date = req.get_param_value("date");
            if (!pastday::validDay(date)) { res.status = 400; res.set_content("bad date", "text/plain"); return; }
            auto place = enterDayRead(req, res);
            if (!place) return;
            LogCapView view;
            {
                lock_guard<mutex> lock(g_appsMutex);
                auto app = g_apps.find(id);
                view = app == g_apps.end() ? LogCapView{} : app->second.logCap;
            }
            // Copy before reading: a concurrently appended total replaces
            // the matching pending day in this snapshot.
            vector<logcap::Day> pending;
            for (const auto* day : {&view.state.day, view.state.ended ? &*view.state.ended : nullptr})
                if (day && day->date == date && logcap::totals(*day).lines) pending.push_back(*day);
            logcap::Dropped dropped;
            uint64_t limit = 0;
            pastday::LogTail tail;   // the day's latest
            dayLines(id, "log-", date)([&](string_view ln) {
                try {
                    Json j = jsafe::parseOrThrow(ln, jsafe::kMaxStoredNesting);
                    Json row = {{"at", j.value("at", "")}, {"src", j.value("src", "app")},
                                {"text", j.value("text", "")}};
                    if (j.contains("cap")) {
                        row["cap"] = j["cap"];
                        const auto& cap = j["cap"];
                        if (jsafe::str(cap, "kind") == "total") {
                            logcap::Dropped total{false,
                                (uint64_t)max<int64_t>(0, jsafe::i64(cap, "lines")),
                                (uint64_t)max<int64_t>(0, jsafe::i64(cap, "bytes")),
                                jsafe::str(cap, "from"), jsafe::str(cap, "to")};
                            logcap::add(dropped, total);
                            pending.erase(remove_if(pending.begin(), pending.end(), [&](const logcap::Day& day) {
                                auto t = logcap::totals(day);
                                return t.lines == total.lines && t.bytes == total.bytes &&
                                       t.from == total.from && t.to == total.to;
                            }), pending.end());
                            limit = (uint64_t)max<int64_t>(0, jsafe::i64(cap, "limit"));
                        }
                    }
                    tail.add(dumpSafeS(row));
                } catch (...) {}
            });
            for (const auto& day : pending) {
                logcap::add(dropped, logcap::totals(day));
                limit = day.limit;
            }
            Json out = {{"next", 0}, {"truncated", tail.truncated}};
            if (dropped.lines)
                out["notStored"] = {{"lines", dropped.lines}, {"bytes", dropped.bytes},
                                    {"from", dropped.from}, {"to", dropped.to}, {"limitBytes", limit}};
            res.set_content("{\"lines\":" + pastday::jsonArray(tail.rows) + "," + out.dump().substr(1), "application/json");
            return;
        }
        uint64_t after = 0;
        if (req.has_param("after")) {
            try { after = stoull(req.get_param_value("after")); } catch (...) {}
        }
        Json lines = Json::array();
        uint64_t next = after;
        lock_guard<mutex> lock(g_appsMutex);
        auto it = g_apps.find(id);
        if (it != g_apps.end()) {
            for (const auto& l : it->second.logs) {
                if (l.seq <= after) continue;
                lines.push_back({{"seq", l.seq}, {"at", l.at}, {"src", l.src}, {"text", l.text}});
                if (!l.cap.is_null()) lines.back()["cap"] = l.cap;
                next = l.seq;
            }
        }
        res.set_content(Json({{"next", next}, {"lines", lines}}).dump(), "application/json");
    });

    // Alerts newer than ?after=<seq> (0 = everything buffered). ?date=YYYY-MM-DD
    // reads that whole day from disk instead, today included: also what a
    // restart or a Clear took out of the buffer.
    routes.gate("GET", R"(/api/alert/([^/]+))", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 1);
    });
    routes.Get(R"(/api/alert/([^/]+))", [requireRole, appVisible, enterDayRead, dayLines](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, res, id)) return;
        if (req.has_param("date")) {
            string date = req.get_param_value("date");
            if (!pastday::validDay(date)) { res.status = 400; res.set_content("bad date", "text/plain"); return; }
            auto place = enterDayRead(req, res);
            if (!place) return;
            auto day = pastday::events(dayLines(id, "alert-", date));
            Json out = {{"date", date}, {"zone", dayZoneText(date)}, {"total", day.total},
                        {"truncated", day.rows.size() < day.total}};
            res.set_content("{\"alerts\":" + pastday::jsonArray(day.rows) + "," + out.dump().substr(1), "application/json");
            return;
        }
        uint64_t after = 0;
        if (req.has_param("after")) {
            try { after = stoull(req.get_param_value("after")); } catch (...) {}
        }
        Json lines = Json::array();
        uint64_t next = after;
        lock_guard<mutex> lock(g_appsMutex);
        auto it = g_apps.find(id);
        if (it != g_apps.end()) {
            for (const auto& a : it->second.alerts) {
                if (a.seq <= after) continue;
                lines.push_back({{"seq", a.seq}, {"at", a.at},
                                 {"event", a.src}, {"text", a.text}});
                if (!a.origin.empty()) lines.back()["origin"] = a.origin;
                next = a.seq;
            }
        }
        res.set_content(Json({{"next", next}, {"alerts", lines}}).dump(), "application/json");
    });

    // Operator pressed Clear: acknowledged — the wall badge goes quiet and the
    // in-memory event list is dismissed (so it stays empty on reopen too). The
    // durable JSONL on disk is untouched — that's the audit trail.
    routes.gate("POST", R"(/api/alert/([^/]+)/clear)", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 2);
    });
    routes.Post(R"(/api/alert/([^/]+)/clear)", [requireRole, appVisible](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 2)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, res, id)) return;
        lock_guard<mutex> lock(g_appsMutex);
        auto it = g_apps.find(id);
        if (it != g_apps.end()) {
            it->second.unackedAlerts = 0;
            it->second.alerts.clear();
        }
        res.set_content("ok", "text/plain");
    });

    // Recent heartbeat history for the detail-view graphs: the newest ~1200
    // rows of today's JSONL (1h at the default 3s poll) as a JSON array, in
    // time order. Rows are appended in arrival order, and a resent backlog
    // arrives after the newest records, so the file tail is sorted by "at".
    // ?date=YYYY-MM-DD reads that whole day instead (compressed or not),
    // spread evenly over at most 1200 rows and 8 MiB.
    routes.gate("GET", R"(/api/history/([^/]+))", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 1);
    });
    routes.Get(R"(/api/history/([^/]+))", [requireRole, appVisible, enterDayRead, dayLines](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, res, id)) return;
        if (req.has_param("date")) {
            string date = req.get_param_value("date");
            if (!pastday::validDay(date)) { res.status = 400; res.set_content("bad date", "text/plain"); return; }
            auto place = enterDayRead(req, res);
            if (!place) return;
            res.set_content(pastday::history(dayLines(id, "heartbeat-", date)), "application/json");
            return;
        }
        string date = getTimestampString("%Y-%m-%d");
        deque<string> lines;
        dayLines(id, "heartbeat-", date)([&](string_view line) {
            lines.emplace_back(line);
            if (lines.size() > 2400) lines.pop_front();
        });
        // Sort key: the "at" string (ISO local time sorts as text).
        vector<pair<string, size_t>> order;
        for (size_t i = 0; i < lines.size(); ++i) {
            size_t p = lines[i].find("\"at\":\"");
            order.push_back({p == string::npos ? "" : lines[i].substr(p + 6, 19), i});
        }
        stable_sort(order.begin(), order.end());
        if (order.size() > 1200) order.erase(order.begin(), order.end() - 1200);
        string body = "[";
        for (size_t i = 0; i < order.size(); ++i) {
            if (i) body += ",";
            body += lines[order[i].second];
        }
        body += "]";
        res.set_content(body, "application/json");
    });

    routes.gate("GET", "/api/apps", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 1);
    });
    routes.Get("/api/apps", [requireRole, currentOp, dataDir](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        // Resolve the operator once, then hand each app its group and filter to
        // the in-scope set (open mode / unscoped operators see everything).
        auto op = currentOp(req, res);
        if (res.status >= 400) return;
        string d = dataDir.string();
        bool byGroup = op && any_of(op->scope.begin(), op->scope.end(),
                                    [](const string& s) { return s.rfind("app:", 0) != 0; });
        if (byGroup && !token::groupsUsable(d)) {
            res.status = 500;
            res.set_content("the app registry cannot be read", "text/plain");
            return;
        }
        Json groups = token::loadGroups(d);
        Json descs = token::descriptions(d);
        Json schedules = token::scheduledHours(d);
        // Remote desktop IDs are for operators and up (and open mode); below
        // that, only which tools are installed.
        bool rdDetails = !op || token::roleRank(op->role) >= 2;
        auto wallNow = chrono::system_clock::now();
        Json list = Json::array();
        auto now = chrono::steady_clock::now();
        int64_t nowMs = nowUnixMs();
        lock_guard<mutex> lock(g_appsMutex);
        for (auto& [id, st] : g_apps) {
            string group = (groups.contains(id) && groups[id].is_string())
                               ? groups[id].get<string>() : "";
            if (op && !token::inScope(*op, id, group)) continue;
            // A provisioned app (agent token / command poll) can be in the map
            // before its first heartbeat; lastSeen is still zero then, so report
            // it as unreported rather than "last seen <uptime> ago".
            bool reported = st.lastSeen != chrono::steady_clock::time_point{};
            double age = reported ? chrono::duration<double>(now - st.lastSeen).count() : 0.0;
            bool offline = reported && st.watchOffline;
            Json images = Json::object();
            for (auto& [name, slot] : st.images) images[name] = slot.seq;
            auto contact = g_agents.contact(id);
            list.push_back({{"id", id},
                            {"group", group},
                            {"reported", reported},
                            {"ageSec", age},
                            {"thumbSeq", st.thumbSeq},
                            {"images", images},
                            {"live", contact != AgentChannel::Contact::Gone},
                            {"control", contact == AgentChannel::Contact::Held ? "held" :
                                        contact == AgentChannel::Contact::Polling ? "polling" : "gone"},
                            {"agent", g_agents.agentVersion(id)},
                            // the watcher's state: not offline in the restart grace
                            {"offline", offline},
                            {"hidden", st.hidden},
                            {"alerts", st.unackedAlerts},
                            {"health", st.health},
                            // venue clock minus ours, only when it is off by 30 s or more
                            {"clockSkewSec", abs(st.clockSkewSec) >= 30 ? st.clockSkewSec : 0}});
            list.back()["log"] = logCapJson(st, wallNow);
            if (!st.refuses.empty()) list.back()["refuses"] = st.refuses;
            // Thumbnail timing, for telling a late frame from a slow interval:
            // age of the newest thumbnail (record times are on our clock,
            // ingest corrects the venue's; a duplicate frame counts), and the
            // median of the last gaps between thumbnails this session.
            if (st.thumbMs > 0)
                list.back()["thumbAgeSec"] = max<int64_t>(0, nowMs - st.thumbMs) / 1000.0;
            if (!st.thumbGaps.empty()) {
                vector<int64_t> g(st.thumbGaps.begin(), st.thumbGaps.end());
                sort(g.begin(), g.end());
                size_t n = g.size();
                list.back()["thumbEverySec"] = (n % 2 ? g[n / 2] : (g[n / 2 - 1] + g[n / 2]) / 2) / 1000.0;
            }
            {
                // Scheduled hours and, while offline, since when and why: the
                // dashboard alerts on an offline unless the hours are "out".
                Json& e = list.back();
                hours::State hs = appHours(id, schedules, wallNow);
                if (schedules.contains(id)) e["scheduledHours"] = schedules[id];
                e["hours"] = hours::kindName(hs.kind);
                if (hs.until) e["hoursUntil"] = hours::momentJson(*hs.until);
                if (hs.next) e["nextFrom"] = hours::momentJson(*hs.next);
                if (offline) {
                    e["offlineSince"] = st.lastSeenUnix;
                    // the watcher's test for a clean stop before the silence
                    e["offlineCause"] = st.lastStopUnix >= st.lastSeenUnix - 15 ? "stop" : "noStop";
                }
            }
            if (descs.contains(id)) list.back()["description"] = descs[id];
            if (g_rdLinks) {
                Json& rd = list.back()["remoteDesktop"];
                rd = rdDetails ? st.remoteDesktop : Json::array();
                if (!rdDetails)
                    for (auto& t : st.remoteDesktop) rd.push_back(Json({{"tool", t["tool"]}}));
            }
            // Settled seq counts since start and the current spool's range count.
            if (st.settledFrom.count || st.settledGone.count || st.settledOmitted || st.settledRanges > 1)
                list.back()["settled"] = {{"from", st.settledFrom.count}, {"gone", st.settledGone.count},
                                          {"omitted", st.settledOmitted}, {"ranges", st.settledRanges}};
            // Records of kinds this server does not know (the dashboard
            // ignores them): kind -> {atMs, count}.
            if (!st.otherKinds.empty()) {
                Json u = Json::object();
                for (auto& [k, v] : st.otherKinds) u[k] = {{"atMs", v.first}, {"count", v.second}};
                list.back()["unknown"] = u;
            }
        }
        res.set_content(list.dump(), "application/json");
    });

    // Timestamps (YYYYMMDD-HHMMSS) of the stored thumbnails for a day, ascending
    // — feeds the detail view's screenshot scrubber. Default date = today.
    routes.gate("GET", R"(/api/thumbtimes/([^/]+))", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 1);
    });
    routes.Get(R"(/api/thumbtimes/([^/]+))", [requireRole, appVisible, dataDir](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, res, id)) return;
        string date = req.has_param("date") ? req.get_param_value("date")
                                            : fmtTimePoint(chrono::system_clock::now(), "%Y-%m-%d");
        if (!pastday::validDay(date)) { res.status = 400; res.set_content("bad date", "text/plain"); return; }
        string ymd;                                    // YYYYMMDD
        for (char c : date) if (c != '-') ymd += c;
        error_code ec;
        vector<string> times;
        for (auto& e : fs::directory_iterator(appContentDir(dataDir, id) / "thumbs", ec)) {
            string n = e.path().filename().string();   // YYYYMMDD-HHMMSS.jpg
            if (n.size() == 19 && n.compare(n.size() - 4, 4, ".jpg") == 0 &&
                n.compare(0, 8, ymd) == 0)
                times.push_back(n.substr(0, 15));
        }
        sort(times.begin(), times.end());
        res.set_content(Json({{"times", times}}).dump(), "application/json");
    });

    routes.gate("GET", R"(/api/thumb/([^/]+))", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, 1);
    });
    routes.Get(R"(/api/thumb/([^/]+))", [requireRole, appVisible, dataDir](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, res, id)) return;
        // ?ts=YYYYMMDD-HHMMSS serves a stored historical frame straight from disk
        // (validated to that exact shape so it can't escape the thumbs dir).
        if (req.has_param("ts")) {
            string ts = req.get_param_value("ts");
            bool ok = ts.size() == 15 && ts[8] == '-';
            for (size_t i = 0; i < ts.size(); ++i)
                if (i != 8 && !isdigit((unsigned char)ts[i])) ok = false;
            if (!ok) { res.status = 400; res.set_content("bad ts", "text/plain"); return; }
            ifstream in(appContentDir(dataDir, id) / "thumbs" / (ts + ".jpg"), ios::binary);
            if (!in) { res.status = 404; res.set_content("no such frame", "text/plain"); return; }
            string data((istreambuf_iterator<char>(in)), istreambuf_iterator<char>());
            res.set_content(data, "image/jpeg");
            return;
        }
        lock_guard<mutex> lock(g_appsMutex);
        auto it = g_apps.find(id);
        if (it == g_apps.end() || it->second.thumb.empty()) {
            res.status = 404;
            res.set_content("no thumbnail", "text/plain");
            return;
        }
        res.set_content((const char*)it->second.thumb.data(), it->second.thumb.size(), "image/jpeg");
    });

    // Live view: latest frame as image/jpeg, and — with zero explicit
    // lifecycle — the driver for the stream itself. Each poll keeps the app's
    // liveWantedUntil 5 s ahead; the venue's control and frame replies say
    // "live" while it is, and null once the browser stopped polling, which
    // stops the stream. 404 when no fresh frame yet (the very first polls
    // after arming are expected to 404). The dashboard streams instead
    // (GET /api/live/<id>/stream below) and polls when it cannot.
    //
    // ?w=<px> is the widest frame this browser wants (its download keeps up,
    // and no wider than it shows); ?v=<id> tells browsers apart. The venue is
    // told the smallest w of the browsers watching (see venueReply).
    //
    // ?fx=&fy= (0-1 on the frame) say this browser's mouse is over it; the
    // venue is told the position of the one that moved last (live.focus) and
    // sends a full-resolution crop around it with each frame. &fw= (with
    // fx/fy) is that browser's shown frame width in device px (focus.w); the
    // venue skips the crop when its frame is at least that wide. A request with
    // fx/fy gets that crop in the same response, after the frame's JPEG:
    // X-Live-Crop "<crop bytes>,<x>,<y>,<w>,<h>,<sourceWidth>,<sourceHeight>"
    // (px), so the overlay always matches the frame under it.
    //
    // X-Live-Window "<width>,<height>,<dpiScale>": the app's window for this
    // frame in points (what clicks are mapped to) and px per point (0 = not
    // known), as the venue said it; absent when it did not (neither the
    // capture nor health said yet).
    //
    // Who may watch (all three live routes): the operator role or higher
    // (live comes with control, so viewers and share links get none), the app
    // in the operator's scope, live commands allowed, an app that sends images.
    auto liveRefused = [requireRole, appVisible](const httplib::Request& req, httplib::Response& res,
                                                 const string& id) {
        if (!requireRole(req, res, kLiveMinRank)) return true;
        if (!validAppId(id)) { res.status = 400; return true; }
        if (!appVisible(req, res, id)) return true;
        if (!commandAllowed("live_start")) {
            res.status = 403;
            res.set_content(commandRefusal("live"), "text/plain");
            return true;
        }
        // The venue would refuse to stream anyway; don't ask.
        if (appSendsNoImages(id)) {
            res.status = 403;
            res.set_content(kNoScreenshotsMsg, "text/plain");
            return true;
        }
        return false;
    };
    auto queryParam = [](const httplib::Request& req) {
        return [&req](const char* k) -> optional<string> {
            if (!req.has_param(k)) return nullopt;
            return req.get_param_value(k);
        };
    };
    routes.gate("GET", R"(/api/live/([^/]+))", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, kLiveMinRank);
    });
    routes.Get(R"(/api/live/([^/]+))", [liveRefused, queryParam](const httplib::Request& req, httplib::Response& res) {
        string id = req.matches[1];
        if (liveRefused(req, res, id)) return;
        LiveView v = parseLiveView(queryParam(req), req.remote_addr);
        auto now = chrono::steady_clock::now();
        shared_ptr<const vector<unsigned char>> frame, crop;
        string cropRect, mode, modeBy;
        uint64_t seq = 0;
        int step = -1;
        int winW = 0, winH = 0;
        double winDpi = 0;
        bool idle = false;
        {
            lock_guard<mutex> lock(g_appsMutex);
            auto it = g_apps.find(id);
            if (it != g_apps.end()) {
                auto& st = it->second;
                mode = liveModeNow(st, now);   // before this poll makes live wanted again
                modeBy = st.liveModeBy;
                idle = !touchLiveView(id, st, v, now);
                if (!idle && st.liveFrame && now - st.liveAt <= chrono::seconds(5)) {
                    frame = st.liveFrame;   // a reference; the send copies outside the lock
                    seq = st.liveSeq;
                    step = st.liveStep;
                    winW = st.liveWinW;
                    winH = st.liveWinH;
                    winDpi = st.liveWinDpi;
                    // The crop goes only to a browser whose mouse is over the
                    // frame (only such a dashboard knows to split it off).
                    if (v.hover() && st.liveCrop) {
                        crop = st.liveCrop;
                        cropRect = st.liveCropRect;
                    }
                }
            }
        }
        if (idle) {
            res.status = 409;
            res.set_content("this browser has had no input for the idle limit (--live-idle-minutes)", "text/plain");
            return;
        }
        if (!mode.empty()) {
            res.set_header("X-Live-Mode", mode);
            if (!modeBy.empty()) res.set_header("X-Live-Mode-By", pctEncode(modeBy));
        }
        if (!frame) {
            res.status = 404;
            res.set_content("no live frame", "text/plain");
            return;
        }
        res.set_header("X-Live-Seq", to_string(seq));
        if (step >= 0) res.set_header("X-Live-Step", to_string(step));
        if (winW > 0 && winH > 0) res.set_header("X-Live-Window", liveWindowText(winW, winH, winDpi));
        string body((const char*)frame->data(), frame->size());
        if (crop) {
            // Same frame, one response: the crop's JPEG follows the frame's.
            res.set_header("X-Live-Crop", to_string(crop->size()) + "," + cropRect);
            body.append((const char*)crop->data(), crop->size());
        }
        res.set_content(std::move(body), "image/jpeg");
    });

    // Live view as a stream: one response kept open (chunked), one record per
    // frame as it arrives:
    //
    //   [u32 big-endian header length][header JSON][frame JPEG][crop JPEG]
    //
    // header {"seq", "step" (absent when the venue did not say), "frame":
    // its JPEG's bytes, "t": unix ms the frame reached the server, "window":
    // {"width", "height", "dpiScale"} (the app's window in points, as
    // X-Live-Window; absent when not known), and with a crop "crop":
    // {"bytes", "x", "y", "w", "h", "sourceWidth", "sourceHeight"} (px, as
    // X-Live-Crop)}. The crop goes to a browser whose
    // mouse is over the frame (said through /view), as with the poll.
    //
    // A record is written only once the one before has gone out, and then
    // the newest frame: a slow browser skips frames (each is a whole JPEG)
    // instead of queueing them. ?w= and ?v= as the poll's; the open stream
    // keeps the browser watching like its polls would (keepLiveStream), and
    // POST /api/live/<id>/view changes w and the mouse.
    //
    // Each stream holds an HTTP worker; past kMaxLiveStreams the answer is
    // 503 (the dashboard polls instead). It ends when the browser goes away,
    // live is no longer allowed for the app, the browser's token or session
    // no longer lets it watch (checked every kLiveStreamCheckSec), no frame came for
    // kLiveStreamIdleSec, after kLiveStreamMaxSec, or at shutdown; it looks
    // at least every 250 ms.
    routes.gate("GET", R"(/api/live/([^/]+)/stream)", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, kLiveMinRank);
    });
    routes.Get(R"(/api/live/([^/]+)/stream)", [liveRefused, queryParam, cookieToken, dataDir](const httplib::Request& req,
                                                                                         httplib::Response& res) {
        string id = req.matches[1];
        if (liveRefused(req, res, id)) return;
        string credential = cookieToken(req);
        LiveView v = parseLiveView(queryParam(req), req.remote_addr);
        if (g_liveStreams.fetch_add(1) >= kMaxLiveStreams) {
            --g_liveStreams;
            res.status = 503;
            res.set_header("Retry-After", "30");
            res.set_content("too many live streams on this server; poll GET /api/live/" + id, "text/plain");
            return;
        }
        {
            lock_guard<mutex> lock(g_appsMutex);
            auto it = g_apps.find(id);
            if (it == g_apps.end()) {
                --g_liveStreams;
                res.status = 404;
                res.set_content("unknown app", "text/plain");
                return;
            }
            liveModeNow(it->second, chrono::steady_clock::now());   // a lapsed pick goes first
            if (!touchLiveView(id, it->second, v, chrono::steady_clock::now())) {
                --g_liveStreams;
                res.status = 409;
                res.set_content("this browser has had no input for the idle limit (--live-idle-minutes)",
                                "text/plain");
                return;
            }
        }
        res.set_header("Cache-Control", "no-store");
        res.set_header("X-Accel-Buffering", "no");    // proxies: pass each record on at once
        res.set_header("Connection", "close");        // the worker is free once the stream ends
        struct Stream {
            uint64_t sent = 0;   // liveSeq of the last record written
            chrono::steady_clock::time_point opened, lastFrame, checked;
        };
        auto ss = make_shared<Stream>();
        ss->opened = ss->lastFrame = ss->checked = chrono::steady_clock::now();
        // Who opened it may lose the right to watch while it is open (token
        // or session revoked, role lowered, the app out of its scope): the
        // same checks as at the open, every kLiveStreamCheckSec, outside the
        // lock (they read the token registry from disk).
        auto stillAllowed = [d = dataDir.string(), tok = std::move(credential), id]() {
            if (!token::signInRequired(d)) return true;
            auto op = token::verifyOperator(d, tok);
            return op && token::roleRank(op->role) >= kLiveMinRank && opSeesApp(op, d, id);
        };
        res.set_chunked_content_provider(
            "application/octet-stream",
            [id, viewer = v.viewer, openW = v.w, ss, stillAllowed](size_t, httplib::DataSink& sink) {
                shared_ptr<const vector<unsigned char>> frame, crop;
                string cropRect;
                uint64_t seq = 0;
                int step = -1;
                int64_t atMs = 0;
                int winW = 0, winH = 0;
                double winDpi = 0;
                if (chrono::steady_clock::now() - ss->checked >= chrono::seconds(kLiveStreamCheckSec)) {
                    ss->checked = chrono::steady_clock::now();
                    if (!stillAllowed()) {
                        sink.done();
                        return true;
                    }
                }
                {
                    unique_lock<mutex> lock(g_appsMutex);
                    auto deadline = chrono::steady_clock::now() + chrono::milliseconds(250);
                    for (;;) {
                        auto now = chrono::steady_clock::now();
                        auto it = g_apps.find(id);
                        if (g_stop || it == g_apps.end() || !commandAllowed("live_start") ||
                            sendsNoImages(it->second) || now - ss->lastFrame > chrono::seconds(kLiveStreamIdleSec) ||
                            now - ss->opened > chrono::seconds(kLiveStreamMaxSec)) {
                            sink.done();
                            return true;
                        }
                        auto& st = it->second;
                        if (!keepLiveStream(id, st, viewer, openW, now)) {   // its browser went idle
                            sink.done();
                            return true;
                        }
                        if (st.liveSeq != ss->sent && st.liveFrame && now - st.liveAt <= chrono::seconds(5)) {
                            frame = st.liveFrame;   // a reference; written outside the lock
                            seq = st.liveSeq;
                            step = st.liveStep;
                            atMs = st.liveAtMs;
                            winW = st.liveWinW;
                            winH = st.liveWinH;
                            winDpi = st.liveWinDpi;
                            // The crop for a browser whose mouse is over the
                            // frame now (a lapsed position, as in venueReply, is not).
                            auto f = st.liveFocus.find(viewer);
                            if (f != st.liveFocus.end() && now - f->second.seen <= chrono::milliseconds(kLiveFocusMs) &&
                                st.liveCrop) {
                                crop = st.liveCrop;
                                cropRect = st.liveCropRect;
                            }
                            break;
                        }
                        // Back to httplib now and then: it checks the browser
                        // is still there and the server is not stopping.
                        if (now >= deadline) return true;
                        g_liveCv.wait_until(lock, deadline);
                    }
                }
                ss->sent = seq;
                ss->lastFrame = chrono::steady_clock::now();
                Json hdr = {{"seq", seq}, {"frame", frame->size()}, {"t", atMs}};
                if (step >= 0) hdr["step"] = step;
                if (winW > 0 && winH > 0) hdr["window"] = {{"width", winW}, {"height", winH}, {"dpiScale", winDpi}};
                if (crop) {
                    int r[6] = {0, 0, 0, 0, 0, 0};
                    stringstream rs(cropRect);
                    string tok;
                    for (int i = 0; i < 6 && getline(rs, tok, ','); ++i) r[i] = atoi(tok.c_str());
                    hdr["crop"] = {{"bytes", crop->size()}, {"x", r[0]}, {"y", r[1]}, {"w", r[2]}, {"h", r[3]},
                                   {"sourceWidth", r[4]}, {"sourceHeight", r[5]}};
                }
                string h = hdr.dump();
                string rec;
                rec.reserve(4 + h.size() + frame->size() + (crop ? crop->size() : 0));
                uint32_t n = (uint32_t)h.size();
                for (int sh = 24; sh >= 0; sh -= 8) rec += (char)((n >> sh) & 0xff);
                rec += h;
                rec.append((const char*)frame->data(), frame->size());
                if (crop) rec.append((const char*)crop->data(), crop->size());
                return sink.write(rec.data(), rec.size());   // blocks while the browser is slow
            },
            [](bool) { --g_liveStreams; });
    });

    // A streaming browser's word about its view (the stream's request cannot
    // change once open): JSON {w, v, fx, fy, fw, idle, mode}, read like the
    // poll's query (fx/fy absent = the mouse is not over the frame). The
    // dashboard sends it when they change (at most 20 a second) and at least
    // once a second. idle: seconds since its last input. mode (speed |
    // balanced | detail) picks the app's live mode for everyone watching:
    // the last pick wins. The reply says the mode now:
    //   {"mode", "by" (operator, "" = the default), "atMs" (0 = the default),
    //    "watching" (false = this browser is idle past the limit), "idleSec"}
    routes.gate("POST", R"(/api/live/([^/]+)/view)", [requireRole](auto& req, auto& res) {
        return !requireRole(req, res, kLiveMinRank);
    });
    routes.Post(R"(/api/live/([^/]+)/view)", [liveRefused, currentOp](const httplib::Request& req,
                                                                   httplib::Response& res) {
        string id = req.matches[1];
        if (liveRefused(req, res, id)) return;
        if (!requireJson(req, res)) return;
        Json body = jsafe::parse(req.body);
        if (!body.is_object()) { res.status = 400; res.set_content("invalid JSON", "text/plain"); return; }
        LiveView v = parseLiveView([&body](const char* k) -> optional<string> {
            if (!body.contains(k) || body[k].is_null()) return nullopt;
            const Json& x = body[k];
            return x.is_string() ? x.get<string>() : jsafe::shown(x);
        }, req.remote_addr);
        string mode = jsafe::str(body, "mode");
        if (body.contains("mode") && mode != "speed" && mode != "balanced" && mode != "detail") {
            res.status = 400;
            res.set_content("mode must be speed, balanced or detail", "text/plain");
            return;
        }
        string by;
        if (!mode.empty()) {
            auto op = currentOp(req, res);
            if (res.status >= 400) return;
            by = op ? op->name : string("open");
        }
        Json reply;
        {
            lock_guard<mutex> lock(g_appsMutex);
            auto it = g_apps.find(id);
            if (it == g_apps.end()) {
                res.status = 404;
                res.set_content("unknown app", "text/plain");
                return;
            }
            auto& st = it->second;
            auto now = chrono::steady_clock::now();
            liveModeNow(st, now);   // a lapsed pick goes before this /view makes live wanted again
            bool watching = touchLiveView(id, st, v, now);
            if (!mode.empty()) {
                st.liveMode = mode;
                st.liveModeBy = by;
                st.liveModeAt = now;
                st.liveModeAtMs = nowUnixMs();
            }
            reply = {{"mode", liveModeNow(st, now)}, {"by", st.liveModeBy}, {"atMs", st.liveModeAtMs},
                     {"watching", watching}, {"idleSec", g_liveIdleSec}};
        }
        if (!mode.empty())
            logNotice("anchorbolt") << "live view of " << id << ": mode " << mode << " (by " << by << ")";
        res.set_content(dumpSafeS(reply), "application/json");
    });

    // What every venue request (control poll, live frame) gets back: the
    // commands for its run, whether to stream live (and how), how soon to
    // poll again (fast while an operator has the app's detail view open), and
    // what else the server wants from the venue.
    //
    // live.maxWidth caps the frame width: --live-max-width, or the smallest
    // width a watching browser asked for. Within it the venue picks its own
    // step by its uplink, at most control::kLiveMaxFps frames a second. mode
    // is the app's live mode (liveModeNow); maxWidthSet (--live-max-width
    // given) and serverMaxWidth (its value, without the browsers' w) are for
    // detail, which is held to neither serve's default cap nor the browsers'
    // w. want.remoteDesktop: send the remote desktop report (only while the
    // dashboard shows the links).
    auto venueReply = [](const httplib::Response& res, const string& id, Json cmds) {
        bool live = false, watched = false;
        int maxWidth = g_liveMaxWidth;
        string mode = "balanced";
        const AppState::LiveFocus* focus = nullptr;
        double fx = 0, fy = 0;
        int fw = 0;
        bool liveAllowed = commandAllowed("live_start") && !appSendsNoImages(id);
        {
            lock_guard<mutex> lock(g_appsMutex);
            auto it = g_apps.find(id);
            if (it != g_apps.end()) {
                auto now = chrono::steady_clock::now();
                live = liveAllowed && now < it->second.liveWantedUntil;
                watched = now < it->second.watchedUntil;
                for (auto& [key, v] : it->second.liveViewers)
                    if (now < v.until) maxWidth = min(maxWidth, v.w);
                mode = liveModeNow(it->second, now);
                for (auto& [key, f] : it->second.liveFocus)
                    if (now - f.seen <= chrono::milliseconds(kLiveFocusMs) && (!focus || f.moved > focus->moved))
                        focus = &f;
                if (focus) { fx = focus->x; fy = focus->y; fw = focus->w; }
            }
        }
        Json want = Json::object();
        if (g_rdLinks) want["remoteDesktop"] = true;
        Json r = {{"cmds", std::move(cmds)}, {"live", nullptr},
                  {"pollMs", watched ? control::kFastPollMs : control::kIdlePollMs}, {"want", want}};
        if (live) {
            r["live"] = {{"maxWidth", maxWidth}, {"mode", mode}, {"maxWidthSet", g_liveMaxWidthSet},
                         {"serverMaxWidth", g_liveMaxWidth}};
            // A browser's mouse over the frame: the venue adds a crop there.
            // w: that browser's shown width (device px), when it said one.
            if (focus) {
                r["live"]["focus"] = {{"x", fx}, {"y", fy}};
                if (fw > 0) r["live"]["focus"]["w"] = fw;
            }
        }
        return venueFields(res, std::move(r));
    };

    // Live frames arrived from this app within the last 2 s (the control
    // poll keeps its connection then).
    auto liveFramesRecent = [](const string& id) {
        lock_guard<mutex> lock(g_appsMutex);
        auto it = g_apps.find(id);
        return it != g_apps.end() && it->second.liveAt != chrono::steady_clock::time_point{} &&
               chrono::steady_clock::now() - it->second.liveAt < chrono::seconds(2);
    };

    // Venue -> server: the command channel poll (Control.h). Carries the
    // acknowledgements and results of earlier commands; the reply carries the
    // commands for this run.
    routes.gate("POST", R"(/api/v/([^/]+)/control)", [venueRefused](auto& req, auto& res) {
        return venueRefused(req, res, req.matches[1], "application/json");
    });
    routes.Post(R"(/api/v/([^/]+)/control)", [venueReply, venueRefused, protoRefused, jsonRefused,
                                           liveFramesRecent](const httplib::Request& req, httplib::Response& res) {
        string id = req.matches[1];
        if (venueRefused(req, res, id, "application/json")) return;
        AgentChannel::Ticket ticket;
        int asked = 0;
        bool requestedWait = false, closing = false, fast = false;
        int64_t uptime = -1;
        Json reply;
        {
            Json body;
            if (jsonRefused(req, res, body, jsafe::kMaxAppNesting)) return;
            if (protoRefused(req, res, id, body)) return;
            string run = jsafe::str(body, "run");
            if (run.empty() || run.size() > 64) {
                venueError(res, 400, proto::kErrBadRequest, "control requests need a run id (1-64 chars)");
                return;
            }
            uint64_t wait = jsafe::u64(body, "waitSec");
            requestedWait = wait > 0;
            asked = (int)clamp<uint64_t>(wait, 0, g_maxWaitSec);
            vector<string> acks;
            for (auto& v : jsafe::array(body, "ack")) {
                if (v.is_string() && acks.size() < 256) acks.push_back(v.get<string>());
            }
            Json results = Json::array();
            for (auto& v : jsafe::array(body, "results")) {
                if (v.is_object() && results.size() < 64) results.push_back(v);
            }
            uptime = jsafe::i64(body, "uptime", -1);
            closing = jsafe::boolean(body, "closing");
            // The reported AnchorBolt version is kept for the dashboard.
            Json cmds = g_agents.poll(id, run, uptime, proto::versionField(body), acks, results,
                                      closing, &ticket);
            reply = venueReply(res, id, std::move(cmds));
            // Keep the connection only while the venue polls fast (Control.h:
            // after a command, while live, when the reply asks); an idle 3 s poll
            // would hold a worker for the whole keep-alive timeout for nothing.
            fast = handsOver(reply) ||
                   jsafe::i64(reply, "pollMs", control::kIdlePollMs) < control::kIdlePollMs ||
                   liveFramesRecent(id) || !acks.empty() || !results.empty() || g_agents.pollsFast(id);
        }   // what the request parsed to is freed before the wait
        // Nothing to hand over: hold the reply, then answer with what is there.
        AgentChannel::HoldResult held;
        if (asked > 0 && !handsOver(reply) && !closing && smallHeldRequest(req)) {
            held = g_agents.hold(id, ticket, asked, [&req] { return req.is_connection_closed(); },
                                 [id] { return HttpTaskQueue::takeCredit([id] { g_agents.connectionEnded(id); }); });
            // The token may have been revoked or replaced during the wait.
            if (venueRefused(req, res, id, "application/json")) return;
            Json cmds = Json::array();
            if (held.end == AgentChannel::End::Woken || held.end == AgentChannel::End::Expired) {
                auto taken = g_agents.take(id, ticket, uptime, &held.superseded);
                if (!taken) held.end = AgentChannel::End::Superseded;   // by a request that came just now
                else if (!taken->empty()) {
                    // Once more for what was queued since the check above.
                    if (venueRefused(req, res, id, "application/json")) {
                        g_agents.giveBack(id, ticket);
                        return;
                    }
                    cmds = std::move(*taken);
                }
            }
            if (held.end != AgentChannel::End::NotHeld) {
                reply = venueReply(res, id, std::move(cmds));
                fast = false;   // the worker was added for this poll only (HttpTaskQueue)
            }
        }
        if (requestedWait) reply["waitSec"] = held.waitSec;
        if (!held.superseded.empty()) reply["superseded"] = held.superseded;
        if (!fast) res.set_header("Connection", "close");
        res.set_content(dumpSafeS(reply), "application/json");
    });

    // Venue -> server: one live frame, framed (Frames.h): the batch header
    // {proto, protoMin, protoMax, version, run, uptime, ack}, the frame {frame, at, step,
    // window?} with its JPEG, and while a browser's mouse is over the frame
    // the full-resolution crop {crop:{x,y,w,h,sourceWidth,sourceHeight}}
    // with its JPEG (kept with that frame only). Items past the crop are
    // ignored. The reply is the same as a control poll's, so input lands
    // with the next frame.
    routes.gate("POST", R"(/api/v/([^/]+)/live)", [venueRefused](auto& req, auto& res) {
        return venueRefused(req, res, req.matches[1], frames::kContentType);
    });
    routes.Post(R"(/api/v/([^/]+)/live)", [venueReply, venueRefused, protoRefused](const httplib::Request& req, httplib::Response& res) {
        string id = req.matches[1];
        if (venueRefused(req, res, id, frames::kContentType)) return;
        vector<frames::Item> items;
        string err;
        bool tooMany = false;
        if (!frames::parse(req.body, items, err, 3, &tooMany) && !tooMany) {
            venueError(res, 400, proto::kErrBadRequest, "malformed frames: " + err);
            return;
        }
        const Json& bh = items[0].header;
        if (protoRefused(req, res, id, bh)) return;
        string run = jsafe::str(bh, "run");
        if (run.empty() || run.size() > 64 || items[0].size != 0) {
            venueError(res, 400, proto::kErrBadRequest,
                       "the batch header needs a run id (1-64 chars), and no body");
            return;
        }
        vector<string> acks;
        for (auto& v : jsafe::array(bh, "ack"))
            if (v.is_string() && acks.size() < 256) acks.push_back(v.get<string>());
        int64_t uptime = bh.contains("uptime") ? jsafe::i64(bh, "uptime", -1) : -1;
        const frames::Item* frame = items.size() > 1 ? &items[1] : nullptr;
        const frames::Item* crop = items.size() > 2 ? &items[2] : nullptr;
        if (frame && frame->size > kMaxImageBytes) {
            venueError(res, 413, proto::kErrTooLarge, "frame over " + to_string(kMaxImageBytes) + " bytes");
            return;
        }
        if (crop && crop->size > kMaxImageBytes) {
            venueError(res, 413, proto::kErrTooLarge, "crop over " + to_string(kMaxImageBytes) + " bytes");
            return;
        }
        uint64_t no = 0;
        int step = -1;   // -1 = not said
        int64_t venueAt = 0;
        int winW = 0, winH = 0;
        double winDpi = 0;
        if (frame) {
            const Json& fh = frame->header;
            no = jsafe::u64(fh, "frame");
            if (fh.contains("step") && fh["step"].is_number_integer())
                step = (int)std::clamp<int64_t>(jsafe::i64(fh, "step", 0), 0, 99);
            venueAt = jsafe::i64(fh, "at");
            // The app's window for this frame: points and dpiScale.
            const Json& w = jsafe::object(fh, "window");
            double ww = jsafe::num(w, "width"), wh = jsafe::num(w, "height"), wd = jsafe::num(w, "dpiScale");
            if (ww >= 1 && ww <= 100000 && wh >= 1 && wh <= 100000 && wd >= 0 && wd <= 16) {
                winW = (int)lround(ww);
                winH = (int)lround(wh);
                winDpi = wd;
            }
        }
        // The crop's rect and the window's size, px; a crop that says
        // nothing sensible is dropped (the frame stays).
        string cropRect;
        if (crop && crop->size > 0) {
            const Json& c = jsafe::object(crop->header, "crop");
            const char* keys[] = {"x", "y", "w", "h", "sourceWidth", "sourceHeight"};
            vector<long long> v;
            bool ok = true;
            for (const char* k : keys) {
                if (!c.contains(k) || !c[k].is_number_integer()) { ok = false; break; }
                long long x = c[k].get<long long>();
                ok = ok && x >= 0 && x <= 100000;
                v.push_back(x);
            }
            ok = ok && v[2] > 0 && v[3] > 0 && v[4] > 0 && v[5] > 0;
            if (ok)
                for (size_t i = 0; i < v.size(); ++i) cropRect += (i ? "," : "") + to_string(v[i]);
        }
        if (frame && frame->size > 0) {
            lock_guard<mutex> lock(g_appsMutex);
            auto it = g_apps.find(id);
            // Two frames can be in flight: keep only the newest of a run.
            if (it != g_apps.end() && (it->second.liveRun != run || no > it->second.liveFrameNo)) {
                auto& st = it->second;
                const unsigned char* fb = (const unsigned char*)frame->body;
                st.liveFrame = make_shared<const vector<unsigned char>>(fb, fb + frame->size);
                if (!cropRect.empty()) {
                    const unsigned char* cb = (const unsigned char*)crop->body;
                    st.liveCrop = make_shared<const vector<unsigned char>>(cb, cb + crop->size);
                } else {
                    st.liveCrop = nullptr;
                }
                st.liveCropRect = cropRect;
                st.liveSeq++;
                st.liveAt = chrono::steady_clock::now();
                st.liveAtMs = nowUnixMs();
                st.liveVenueAtMs = venueAt;
                st.liveRun = run;
                st.liveFrameNo = no;
                st.liveStep = step;
                st.liveWinW = winW;
                st.liveWinH = winH;
                st.liveWinDpi = winDpi;
                g_liveCv.notify_all();   // the streams
            }
        }
        Json cmds = g_agents.poll(id, run, uptime, "", acks, Json::array(), false);
        res.set_content(dumpSafeS(venueReply(res, id, std::move(cmds))), "application/json");
    });

    // Dashboard -> venue: live-view input (mouse / key tool calls), queued and
    // answered at once — a drag sends ~20 of these a second, and waiting on
    // each would hold a server thread per event. Body {tool, args} or an array.
    routes.gate("POST", R"(/api/input/([^/]+))", [requireSession](auto& req, auto& res) {
        return !requireSession(req, res, 2);
    });
    routes.Post(R"(/api/input/([^/]+))", [requireSession, appVisible](const httplib::Request& req, httplib::Response& res) {
        if (!requireSession(req, res, 2)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, res, id)) return;
        if (!requireJson(req, res)) return;
        Json body = jsafe::parse(req.body);
        if (body.is_object()) body = Json::array({body});
        if (!body.is_array() || body.empty() || body.size() > 64) {
            res.status = 400;
            res.set_content("expected {tool, args} or an array of them", "text/plain");
            return;
        }
        vector<pair<string, Json>> calls;
        for (auto& c : body) {
            string tool = jsafe::str(c, "tool");
            // Input tools only; anything else goes through /api/command.
            if (tool.rfind("tc_mouse_", 0) != 0 && tool.rfind("tc_key_", 0) != 0) {
                res.status = 400;
                res.set_content("only tc_mouse_* and tc_key_* tools are input", "text/plain");
                return;
            }
            calls.emplace_back(tool, jsafe::object(c, "args"));
        }
        markWatched(id, false);   // the input releases a held poll itself
        Json r = g_agents.input(id, calls);
        res.status = jsafe::boolean(r, "ok") ? 202 : 409;
        res.set_content(r.dump(), "application/json");
    });

    svr.set_pre_request_handler([gates = routes.gates(), bodyRefusal, precheck](const httplib::Request& req,
                                                                    httplib::Response& res) {
        using Reply = httplib::Server::HandlerResponse;
        const auto* route = httpauth::findRoute(req.method, req.matched_route);
        if (!route) {
            res.status = 500;
            res.set_content("route not in table", "text/plain");
            return Reply::Handled;
        }
        if (precheck && !precheck->load()) return Reply::Unhandled;
        if (route->caller == httpauth::Caller::Dashboard || route->caller == httpauth::Caller::Venue ||
            route->caller == httpauth::Caller::Mcp) {
            auto gate = gates.find({route->method, route->pattern});
            if (gate == gates.end()) {
                res.status = 500;
                res.set_content("route has no gate", "text/plain");
                return Reply::Handled;
            }
            if (gate->second(req, res)) return Reply::Handled;
        }
        uint64_t length = req.get_header_value_u64("Content-Length");
        bool chunked = false;
        auto headers = req.headers.equal_range("Transfer-Encoding");
        for (auto it = headers.first; it != headers.second; ++it) {
            istringstream tokens(it->second);
            string value;
            while (getline(tokens, value, ',')) {
                for (char& c : value) c = (char)tolower((unsigned char)c);
                auto first = value.find_first_not_of(" \t"), last = value.find_last_not_of(" \t");
                if (first != string::npos && value.substr(first, last - first + 1) == "chunked") chunked = true;
            }
        }
        if (route->bodySec > 0 && chunked) {
            bodyRefusal(req, res, 411, "this endpoint needs a Content-Length body");
            return Reply::Handled;
        }
        // Some proxies forward a POST without a body as an empty chunked one. On
        // the POST routes that take none, no chunk is read here or in the wrapper
        // (httplib bounds a chunked body only per receive): the reply goes out at
        // once and closes the connection with whatever was sent.
        if (!route->maxBody && (length || (chunked && req.method != "POST"))) {
            bodyRefusal(req, res, 400, "this endpoint takes no request body");
            return Reply::Handled;
        }
        if (length > route->maxBody) {
            bodyRefusal(req, res, 413, "request body over the " + to_string(route->maxBody) + " byte limit");
            return Reply::Handled;
        }
        return Reply::Unhandled;
    });
}

} // namespace serveimpl

using namespace serveimpl;

vector<pair<string, string>> serveRoutesForSelftest() {
    httplib::Server svr;
    httpauth::RouteRecorder routes(svr);
    mountRoutes(svr, routes, ServeOptions{}, fs::path("auth-selftest-unused"));
    vector<pair<string, string>> seen;
    for (const auto& route : routes.seen()) seen.emplace_back(route.first, route.second);
    return seen;
}
