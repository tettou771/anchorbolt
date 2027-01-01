// =============================================================================
// anchorbolt-server serve — fleet server
//
// The observation surface. Venues (`anchorbolt start --server`) talk to it
// under /api/v/ (docs/PROTOCOL.md; Proto.h, Frames.h, Records.h, Control.h):
//   POST /api/v/pair, /api/v/whoami     bootstrap (code -> token, token -> id)
//   POST /api/v/<id>/records            records, framed: heartbeats, events,
//                                       thumbnails, status images (raw JPEG)
//   POST /api/v/<id>/log                log batches, JSON
//   POST /api/v/<id>/control            command poll, acks, results
//   POST /api/v/<id>/live               live frames, framed
// and the browser reads
//   GET  /                     thumbnail-wall dashboard (polls /api/apps),
//   GET  /assets/<file>        its CSS, JS and icon (server/dashboard/, embedded)
//   GET  /api/apps             all known apps + latest health + freshness
//   GET  /api/thumb/<id>       latest JPEG
// Storage is DB-free: JSONL per day for heartbeats, timestamp-named JPEGs.
// =============================================================================

#include "Serve.h"
#include "ServeInternal.h"
#include "ServeListener.h"
#include "DashboardFiles.h"
#include "HostCheck.h"
#include "HttpAuth.h"
#include "StoreLimits.h"
#include "MessageLimit.h"
#include "OAuth.h"
#include "Oidc.h"
#include "ScheduledHours.h"
#include "Token.h"
#include "common/Cli.h"
#include "common/Control.h"
#include "common/MessageText.h"

#include <TrussC.h>
#include <impl/httplib.h>

#include <functional>
#include <future>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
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
#include <sys/resource.h>
#include <limits.h>
#include <sys/stat.h>
#endif
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#ifdef __GLIBC__
#include <malloc.h>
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
proto::Range g_protoRange = proto::processRange();
int listenBacklog(int threads, size_t queued, int held) {
    size_t workers = baseWorkerCount(threads);
    size_t queue = queued ? queued : kQueuedPerWorker * workers;
    // Connections wait in the kernel until accepted; fit what the pool can
    // take in one burst. Pending connections use none of serve's descriptors.
    return (int)max<size_t>(128, workers + held + queue);
}

string listenBacklogText(int requested, optional<int> cap, const string& name) {
    string text = "listen backlog " + to_string(requested);
    if (cap && *cap < requested)
        text += " (" + name + " allows " + to_string(*cap) + ")";
    return text;
}

static string configuredBacklogText(int requested) {
    optional<int> cap;
    string name;
#ifdef __linux__
    name = "net.core.somaxconn";
    ifstream file("/proc/sys/net/core/somaxconn");
    int value;
    if (file >> value && value >= 0) cap = value;
#elif defined(__APPLE__)
    name = "kern.ipc.somaxconn";
    int value;
    size_t size = sizeof(value);
    if (sysctlbyname(name.c_str(), &value, &size, nullptr, 0) == 0 && value >= 0) cap = value;
#endif
    return listenBacklogText(requested, cap, name);
}

// At least two requests of a venue whose polls are held arrive within
// --offline-after, with 5 s to spare.
int maxControlWaitSec(int offlineAfterSec) {
    if (offlineAfterSec <= 5) return 0;
    return min(control::kMaxWaitSec, (offlineAfterSec - 5) / 2);
}
int g_maxWaitSec = control::kMaxWaitSec;

int heldForTasks(int threads, int held, uint64_t tasksLeft) {
    if (tasksLeft == UINT64_MAX) return held;
    uint64_t base = baseWorkerCount(threads) + kOtherThreads;
    return tasksLeft > base ? (int)min<uint64_t>(held, tasksLeft - base) : 0;
}

uint64_t cgroupTasksLeft(const string& procSelfCgroup, const fs::path& root) {
#ifdef __linux__
    istringstream groups(procSelfCgroup);
    string line;
    while (getline(groups, line)) {
        if (line.rfind("0::", 0) != 0) continue;
        fs::path group(line.substr(3)), relative;
        if (!group.is_absolute()) return UINT64_MAX;
        for (const auto& part : group.relative_path()) {
            if (part == "..") return UINT64_MAX;
            if (part != "." && !part.empty()) relative /= part;
        }
        uint64_t left = UINT64_MAX;
        for (;;) {
            auto readCount = [&](const char* name) -> optional<uint64_t> {
                ifstream in(root / relative / name);
                string value, extra;
                if (!(in >> value) || (in >> extra) || !in.eof() || in.bad()) return nullopt;
                uint64_t n = 0;
                auto parsed = from_chars(value.data(), value.data() + value.size(), n);
                if (parsed.ec != errc{} || parsed.ptr != value.data() + value.size()) return nullopt;
                return n;
            };
            if (auto maximum = readCount("pids.max")) {
                uint64_t current = readCount("pids.current").value_or(0);
                left = min(left, current < *maximum ? *maximum - current : 0);
            }
            if (relative.empty()) break;
            relative = relative.parent_path();
        }
        return left;
    }
#else
    (void)procSelfCgroup;
    (void)root;
#endif
    return UINT64_MAX;
}

static uint64_t processTasksLeft() {
#ifdef __linux__
    ifstream in("/proc/self/cgroup");
    if (!in) return UINT64_MAX;
    ostringstream contents;
    contents << in.rdbuf();
    return cgroupTasksLeft(contents.str(), "/sys/fs/cgroup");
#else
    return UINT64_MAX;
#endif
}

FileLimitPlan fileLimitPlan(int threads, int held, uint64_t soft, uint64_t hard) {
    size_t workers = baseWorkerCount(threads);
    size_t queued = kQueuedPerWorker * workers;
    uint64_t base = workers + queued + kFileMargin;
    uint64_t need = base + held;
    uint64_t ceiling = hard;
#ifdef __APPLE__
    // macOS rejects a soft limit above OPEN_MAX, even with an unlimited hard limit.
    ceiling = min(ceiling, (uint64_t)OPEN_MAX);
#endif
    uint64_t next = max(soft, min(need, ceiling));
    int keepHeld = next > base ? (int)min<uint64_t>(held, next - base) : 0;
    size_t available = next > workers + kFileMargin + keepHeld
                     ? (size_t)min<uint64_t>(queued, next - workers - kFileMargin - keepHeld) : 0;
    size_t used = max(kMinQueued, available);
    return {next, used, keepHeld, used < queued, next < workers + used + kFileMargin + keepHeld};
}

static FileLimitPlan configureFileLimit(int threads, int held) {
#ifdef _WIN32
    // Windows sockets do not count against the CRT descriptor limit.
    (void)threads;
    return {0, 0, held, false, false};
#else
    rlimit limit{};
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0) {
        logWarning("anchorbolt") << "cannot read RLIMIT_NOFILE: " << strerror(errno)
            << "; using the default HTTP queue; raise with ulimit -n / systemd LimitNOFILE=";
        return {0, 0, held, false, false};
    }
    auto value = [](rlim_t n) { return n == RLIM_INFINITY ? UINT64_MAX : (uint64_t)n; };
    uint64_t old = value(limit.rlim_cur);
    auto plan = fileLimitPlan(threads, held, old, value(limit.rlim_max));
    string failure;
    if (plan.soft > old) {
        limit.rlim_cur = (rlim_t)plan.soft;
        if (setrlimit(RLIMIT_NOFILE, &limit) != 0) {
            failure = string("; setrlimit failed: ") + strerror(errno);
            plan = fileLimitPlan(threads, held, old, old);
        }
    }
    auto shown = [](uint64_t n) { return n == UINT64_MAX ? string("unlimited") : to_string(n); };
    string message = "RLIMIT_NOFILE soft " + shown(old) + " -> " + shown(plan.soft) +
        ", HTTP queue " + to_string(plan.queued) + (plan.shrunk ? " (shrunk)" : "") +
        ", held control polls " + to_string(plan.held) + (plan.held < held ? " (shrunk)" : "") +
        (plan.insufficient ? "; workers, minimum queue and file margin do not fit" : "") + failure +
        "; raise with ulimit -n / systemd LimitNOFILE=";
    if (plan.shrunk || plan.held < held || plan.insufficient || !failure.empty()) logWarning("anchorbolt") << message;
    else if (plan.soft > old) logNotice("anchorbolt") << message;  // quiet when nothing changed
    return plan;
#endif
}

atomic<int> g_liveStreams{0};
// Notified (with g_appsMutex) when a live frame arrives; streams wait on it.
condition_variable g_liveCv;
int g_thumbFullHours = 24;                          // --thumb-full-hours
int g_imageDays = 90;                               // resolved --keep-image-days
int g_liveMaxWidth = control::kLiveDefaultMaxWidth;   // --live-max-width
bool g_liveMaxWidthSet = false;                       // ...given explicitly
// --live-idle-minutes in seconds (ANCHORBOLT_TEST_LIVE_IDLE_SEC replaces it:
// a TEST HOOK ONLY), and how long after live was last wanted the mode goes
// back to balanced (ANCHORBOLT_TEST_LIVE_MODE_RESET_SEC, a TEST HOOK ONLY).
int g_liveIdleSec = 5 * 60;
int g_liveModeResetSec = 10 * 60;
// --remote-desktop-links off: the dashboard gets no remote desktop IDs or
// links (the venues' reports are still kept).
bool g_rdLinks = true;
// Login cookie names and public URL presence (set in cmdServe).
httpauth::CookieNames g_cookieNames = httpauth::cookieNamesFor("");
bool g_publicUrlSet = false;

map<string, AppState> g_apps;
mutex g_appsMutex;
map<string, shared_ptr<LogIngest>> g_logIngest;
mutex g_logIngestMutex;
map<string, Approval> g_approvals;   // id ("ap-xxxxxx") -> entry
mutex g_approvalsMutex;
bool g_autoApprove = false;
int  g_approvalTtlSec = 900;

// ---- serve-side notify (sinks) --------------------------------------------
// Same engine as the app-side `sinks` config, configured fleet-wide in ONE
// place: <dataDir>/config/notify.json (settings "Notify" tab edits it). Each sink can
// scope to groups / "app:<id>" — an app:<id>-only sink behaves like the same
// sink configured on that app. Events: everything apps push (restart/up/
// down/update/stop/alert) plus serve-only approval / offline / online.
shared_ptr<Notifier> g_serveNotifier;
mutex g_serveNotifierMutex;

// ---- record ingest (see Records.h) ----------------------------------------
// Heartbeats, events, thumbnails and status images all come in as records
// and go through ingestRecords: correct the time, write, acknowledge,
// advance the alive time, decide on notifications.
//
// Time: the venue stamps each record when it is made (`at`) and each request
// when it is sent (`sentAt`), both on its own clock. Only the difference is
// used: a record happened (sentAt - at) before the request left, so its time
// here is arrival - (sentAt - at), never later than the arrival. A venue clock
// that is off therefore does not move stored times; the difference between
// sentAt and arrival is shown on the dashboard instead.
//
// Dedup is by (spool, seq), persisted per app in recpos.json next to the data
// (it survives a restart and travels with a backup of the app's folder; see
// "ingest positions" above for how it is kept crash-safe). A
// record is acknowledged only once it is on disk; a write failure answers 507
// with what was stored, and the venue sends the rest again.

int g_notifyWithinSec = 600;
int g_messagesPerMin = kDefaultMessagesPerMin;
uint64_t g_maxLogBytesPerDay = 0;   // --max-log-mb-per-day; 0 = no cap
// ANCHORBOLT_TEST_MSG_WINDOW_SEC replaces the minute: a TEST HOOK ONLY.
int64_t g_messageWindowMs = 60000;
map<string, shared_ptr<RecIngest>> g_recIngest;
mutex g_recIngestMutex;

atomic<bool> g_stop{false};
void onSignal(int) { g_stop = true; }
set<string> g_allowedGroups = {"restart", "live", "update", "call", "reboot"};

// --- scheduled hours (ScheduledHours.h) ---------------------------------------
// Per app, the hours in which it is supposed to run; only used to decide how
// loud an offline is (the offline watcher, /api/apps, list_apps). A stored
// object this machine cannot use (its zone does not load here) counts as
// unset, with one notice per app.

mutex g_hoursProblemMutex;

// When this serve started listening, in seconds on the steady clock (the
// grace for apps restored as online counts from it). Until then no app in
// its grace counts as offline.
atomic<int64_t> g_serveStart{numeric_limits<int64_t>::max()};
set<string> g_hoursProblemLogged;

// The serve-wide description: config/tenant.json {description, editedBy, editedAt}.
mutex g_tenantMutex;

AgentChannel g_agents;

// --- 6-digit code brute-force guard -------------------------------------------
// Codes are only a million-wide space, so redemption endpoints (/api/v/pair,
// /api/login/code) throttle globally: >=10 failures inside a 10-minute window
// locks ALL redemption with 429 until the window cools. In-memory only — a
// restart clears it, which is fine (an attacker gains nothing from a bounce).
mutex g_codeGuardMutex;
int g_codeFails = 0;
chrono::steady_clock::time_point g_codeWindowStart;

string signInStartupText(const fs::path& dataDir, bool open, bool operators, bool unreadable) {
    if (unreadable) return "the operator registry cannot be read: dashboard access is refused";
    if (open) return operators
        ? "--open: operators are registered, so a sign-in is required now. If the last operator is revoked, anyone who can reach this port becomes admin; remove --open to stay closed"
        : "--open: no sign-in, anyone who can reach this port is admin (see --bind)";
    if (operators) return "";
    fs::path absolute = fs::absolute(dataDir);
    while (absolute != absolute.root_path() && absolute.filename().empty())
        absolute = absolute.parent_path();
    string path = absolute.string();
    string safe = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./:-";
#ifdef _WIN32
    safe += '\\';
#endif
    if (path.find_first_not_of(safe) != string::npos) {
        string quoted = "\"";
        for (char c : path) {
#ifndef _WIN32
            if (c == '\\' || c == '"' || c == '$' || c == '`') quoted += '\\';
#endif
            quoted += c;
        }
        path = quoted + "\"";
    }
    return "no operators yet: the dashboard and its API answer nobody until one is created. Create the first one with:\n"
           "anchorbolt-server token operator new <name> --role admin --data " + path +
           "\n--open runs without a sign-in while no operator is registered; venues are unaffected. "
           "No restart is needed: paste the token into the page.";
}

string signInTransitionText(bool previous, bool now, bool unreadable) {
    if (previous == now) return "";
    if (!now) return "no operator is registered and serve runs with --open: no sign-in from now on, anyone who can reach this port is admin";
    return unreadable
        ? "the operator registry cannot be read: a sign-in is required from now on"
        : "the first operator was created: a sign-in is required from now on";
}

bool parseArgs(const vector<string>& args, ServeOptions& opt) {
    bool requireAuth = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const string& a = args[i];
        auto next = [&](const char* flag) -> optional<string> {
            if (i + 1 >= args.size()) {
                cerr << "anchorbolt-server serve: " << flag << " needs a value" << endl;
                return nullopt;
            }
            return args[++i];
        };
        if      (a == "--port")              { auto v = next("--port"); if (!v) return false; opt.port = stoi(*v); }
        else if (a == "--ws-port")           {
            // 0.9.x: the WebSocket hub's port. Gone in 0.10.0 (commands ride
            // HTTP); accepted and ignored so an old service file still starts.
            auto v = next("--ws-port"); if (!v) return false;
            cerr << "anchorbolt-server serve: --ws-port is ignored (0.10.0 has no WebSocket hub;"
                    " venues reach commands over the HTTP port)" << endl;
        }
        else if (a == "--data")              { auto v = next("--data"); if (!v) return false; opt.dataDir = *v; }
        else if (a == "--keep-days" || a == "--keep-log-days" || a == "--keep-heartbeat-days" ||
                 a == "--keep-event-days" || a == "--keep-image-days" || a == "--thumb-full-hours") {
            auto v = next(a.c_str()); if (!v) return false;
            bool hours = a == "--thumb-full-hours";
            int n = 0;
            if (!limits::parseCount(*v, 0, hours ? 8760 : 36500, n)) {
                cerr << "anchorbolt-server serve: " << a << " needs a number of "
                     << (hours ? "hours from 0 to 8760" : "days from 0 to 36500 (0 = keep forever)")
                     << ", got '" << *v << "'" << endl;
                return false;
            }
            auto& r = opt.retention;
            if (a == "--keep-days") r.keepDays = n;
            else if (a == "--keep-log-days") r.logDays = n;
            else if (a == "--keep-heartbeat-days") r.heartbeatDays = n;
            else if (a == "--keep-event-days") r.eventDays = n;
            else if (a == "--keep-image-days") r.imageDays = n;
            else r.thumbFullHours = n;
        }
        else if (a == "--auto-approve")      { opt.autoApprove = true; }
        else if (a == "--approval-ttl")      { auto v = next("--approval-ttl"); if (!v) return false; opt.approvalTtlSec = stoi(*v); }
        else if (a == "--offline-after")     { auto v = next("--offline-after"); if (!v) return false; opt.offlineAfterSec = stoi(*v); }
        else if (a == "--notify-within")     { auto v = next("--notify-within"); if (!v) return false; opt.notifyWithinSec = stoi(*v); }
        else if (a == "--messages-per-min") {
            auto v = next(a.c_str()); if (!v) return false;
            if (!limits::parseCount(*v, 0, 10000, opt.messagesPerMin)) {
                cerr << "anchorbolt-server serve: " << a << " needs a number from 0 to 10000 (0 = no limit)"
                     << ", got '" << *v << "'" << endl;
                return false;
            }
        }
        else if (a == "--max-log-mb-per-day") {
            auto v = next(a.c_str()); if (!v) return false;
            if (!limits::parseCount(*v, 0, 100000, opt.maxLogMbPerDay)) {
                cerr << "anchorbolt-server serve: " << a << " needs a number from 0 to 100000 (0 = no limit)"
                     << ", got '" << *v << "'" << endl;
                return false;
            }
        }
        else if (a == "--e2e-preview") { opt.e2ePreview = true; }
        else if (a == "--e2e-tenant-id") {
            auto v = next("--e2e-tenant-id"); if (!v) return false;
            if (!e2estate::validTenantId(*v)) {
                cerr << "anchorbolt-server serve: --e2e-tenant-id needs 1 to 64 characters of a-z, 0-9 or -" << endl;
                return false;
            }
            opt.e2eTenantId = *v;
        }
        else if (a == "--open")              { opt.open = true; }
        else if (a == "--require-auth")      { requireAuth = true; }
        else if (a == "--public-url") {
            auto v = next("--public-url"); if (!v) return false;
            opt.publicUrl = *v;
            opt.publicUrlOption = true;
        }
        else if (a == "--oidc-issuer" || a == "--oidc-client-id" ||
                 a == "--oidc-client-secret-file" || a == "--oidc-ca-file") {
            auto v = next(a.c_str()); if (!v) return false;
            opt.oidcOption = true;
            if (a == "--oidc-issuer") opt.oidcConfig.issuer = *v;
            else if (a == "--oidc-client-id") opt.oidcConfig.clientId = *v;
            else if (a == "--oidc-client-secret-file") opt.oidcSecretFile = *v;
            else {
                if (v->empty()) {
                    cerr << "anchorbolt-server serve: cannot read --oidc-ca-file" << endl;
                    return false;
                }
                opt.oidcConfig.caFile = *v;
            }
        }
        else if (a == "--oidc-same-origin") {
            opt.oidcOption = true;
            opt.oidcConfig.sameOrigin = true;
        }
        else if (a == "--proto-min") {
            auto v = next("--proto-min"); if (!v) return false;
            auto range = proto::withMin(proto::processRange(), *v);
            if (!range) {
                cerr << "anchorbolt-server serve: --proto-min needs a protocol in this server's range "
                     << proto::to_string(proto::processRange()) << ", got '" << *v << "'" << endl;
                return false;
            }
            opt.protoRange = *range;
        }
        else if (a == "--threads") {
            auto v = next("--threads"); if (!v) return false;
            int n = 0;
            size_t used = 0;
            try { n = stoi(*v, &used); } catch (...) {}
            if (used != v->size() || n < 1 || n > kMaxThreads) {
                cerr << "anchorbolt-server serve: --threads needs a number from 1 to " << kMaxThreads
                     << ", got '" << *v << "'" << endl;
                return false;
            }
            opt.threads = n;
        }
        else if (a == "--max-held-polls") {
            auto v = next("--max-held-polls"); if (!v) return false;
            int n = -1;
            size_t used = 0;
            try { n = stoi(*v, &used); } catch (...) {}
            if (used != v->size() || n < 0 || n > kMaxHeldPollsLimit) {
                cerr << "anchorbolt-server serve: --max-held-polls needs a number from 0 to " << kMaxHeldPollsLimit
                     << ", got '" << *v << "'" << endl;
                return false;
            }
            opt.maxHeldPolls = n;
        }
        else if (a == kAllowCommandsFlag)    { auto v = next(kAllowCommandsFlag); if (!v) return false; opt.allowCommands = *v; }
        else if (a == "--live-max-width") {
            auto v = next("--live-max-width"); if (!v) return false;
            int n = 0;
            size_t used = 0;
            try { n = stoi(*v, &used); } catch (...) {}
            if (used != v->size() || n < control::kLiveMinWidth || n > control::kLiveMaxWidthLimit) {
                cerr << "anchorbolt-server serve: --live-max-width needs a width in pixels from "
                     << control::kLiveMinWidth << " to " << control::kLiveMaxWidthLimit
                     << ", got '" << *v << "'" << endl;
                return false;
            }
            opt.liveMaxWidth = n;
            opt.liveMaxWidthSet = true;
        }
        else if (a == "--live-idle-minutes") {
            auto v = next("--live-idle-minutes"); if (!v) return false;
            int n = 0;
            size_t used = 0;
            try { n = stoi(*v, &used); } catch (...) {}
            if (used != v->size() || n < 1 || n > 60) {
                cerr << "anchorbolt-server serve: --live-idle-minutes needs a number of minutes from 1 to 60"
                     << ", got '" << *v << "'" << endl;
                return false;
            }
            opt.liveIdleMinutes = n;
        }
        else if (a == "--remote-desktop-links") {
            auto v = next("--remote-desktop-links"); if (!v) return false;
            if (*v != "on" && *v != "off") {
                cerr << "anchorbolt-server serve: --remote-desktop-links needs on or off, got '" << *v
                     << "'" << endl;
                return false;
            }
            opt.remoteDesktopLinks = *v == "on";
        }
        else if (a == "--bind") {
            auto v = next("--bind"); if (!v) return false;
            in_addr probe{};
            if (inet_pton(AF_INET, v->c_str(), &probe) != 1) {
                cerr << "anchorbolt-server serve: --bind needs an IPv4 address (e.g. 127.0.0.1), got '"
                     << *v << "'" << endl;
                return false;
            }
            opt.bindAddr = *v;
        }
        else {
            cerr << "anchorbolt-server serve: unknown option '" << a << "'" << endl;
            return false;
        }
    }
    if (opt.open && requireAuth) {
        cerr << "anchorbolt-server serve: --open and --require-auth contradict each other" << endl;
        return false;
    }
    string reason, warning;
    opt.oidcConfig.publicUrl = opt.publicUrl;
    if (!oidc::validateOptions(opt.oidcConfig, opt.oidcSecretFile, opt.oidcOption,
                               getenv("ANCHORBOLT_OIDC_CLIENT_SECRET"), opt.oidcEnabled, reason, warning)) {
        cerr << "anchorbolt-server serve: " << reason << endl;
        return false;
    }
    istringstream warnings(warning);
    for (string line; getline(warnings, line);) logWarning("oidc") << line;
    if (opt.publicUrlOption && !oauth::normalizePublicUrl(opt.publicUrl, &reason)) {
        cerr << "anchorbolt-server serve: --public-url " << reason << ", got '" << opt.publicUrl << "'" << endl;
        return false;
    }
    opt.oidcConfig.publicUrl = opt.publicUrl;
    if (opt.oidcEnabled)
        logNotice("oidc") << "enabled: issuer=" << opt.oidcConfig.issuer
                          << " same-origin=" << (opt.oidcConfig.sameOrigin ? "on" : "off")
                          << " ca=" << (opt.oidcConfig.caFile.empty() ? "system" : token::exactText(opt.oidcConfig.caFile));
    opt.retention = limits::resolve(opt.retention);
    return true;
}




// Does something accept connections on host:port (an IP literal)? A
// non-blocking connect with a short deadline answers it; sockets left in
// TIME_WAIT by a stopped serve accept nothing, so they do not count. Run
// before listening, it catches a double start, not a simultaneous one.
bool acceptsConnections(const string& host, int port) {
    sockaddr_storage addr{};
    socklen_t len;
    auto* a4 = reinterpret_cast<sockaddr_in*>(&addr);
    auto* a6 = reinterpret_cast<sockaddr_in6*>(&addr);
    if (inet_pton(AF_INET, host.c_str(), &a4->sin_addr) == 1) {
        a4->sin_family = AF_INET;
        a4->sin_port = htons(static_cast<uint16_t>(port));
        len = sizeof(*a4);
    } else if (inet_pton(AF_INET6, host.c_str(), &a6->sin6_addr) == 1) {
        a6->sin6_family = AF_INET6;
        a6->sin6_port = htons(static_cast<uint16_t>(port));
        len = sizeof(*a6);
    } else {
        return false;
    }
    socket_t s = ::socket(addr.ss_family, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return false;   // no such stack here
#ifdef _WIN32
    u_long nonblocking = 1;
    ioctlsocket(s, FIONBIO, &nonblocking);
    bool up = ::connect(s, reinterpret_cast<sockaddr*>(&addr), len) == 0;
    bool pending = !up && WSAGetLastError() == WSAEWOULDBLOCK;
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    bool up = ::connect(s, reinterpret_cast<sockaddr*>(&addr), len) == 0;
    bool pending = !up && errno == EINPROGRESS;
#endif
    if (pending) {
        fd_set w;
        FD_ZERO(&w);
        FD_SET(s, &w);
        timeval tv{0, 300 * 1000};   // loopback answers in microseconds
        int err = 0;
        socklen_t errLen = sizeof(err);
        up = select(static_cast<int>(s) + 1, nullptr, &w, nullptr, &tv) == 1
             && getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &errLen) == 0
             && err == 0;
    }
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
    return up;
}

int checkServeDataDir(const fs::path& dataDir) {
    string problem = token::dataDirProblem(dataDir.string());
    if (problem.empty()) {
        bool unreadable = false;
        token::listAgents(dataDir.string(), &unreadable);   // also seed the roster cache
        if (unreadable) problem = "cannot read " + (dataDir / "config" / "apps.json").string();
    }
    if (!problem.empty()) {
        size_t newline = problem.find('\n');
        cerr << "anchorbolt-server serve: " << problem.substr(0, newline) << "; not starting";
        if (newline != string::npos) cerr << problem.substr(newline);
        cerr << endl;
        return 1;
    }
    return 0;
}

int prepareServeDataDir(const fs::path& dataDir) {
    // Look again once config/ is there: a 0.15.0 operator command that ran
    // since the first look wrote the flat layout. It holds this lock.
    RegistryLock lock(token::operatorsGate(), token::operatorsLockPath(dataDir.string()));
    if (lock.state() == Stored::Busy) {   // that command may still write
        cerr << "anchorbolt-server serve: " << lock.problem() << "; not starting" << endl;
        return 1;
    }
    for (const char* name : {"config", "state", "apps"}) {
        if (!token::createRegistryDir(dataDir / name)) {
            cerr << "anchorbolt-server serve: cannot create " << (dataDir / name).string() << "; not starting" << endl;
            return 1;
        }
    }
    return checkServeDataDir(dataDir);
}

} // namespace serveimpl

using namespace serveimpl;

int cmdServe(const vector<string>& args) {
    ServeOptions opt;
    if (!parseArgs(args, opt)) return 1;
#ifdef __GLIBC__
    // glibc otherwise gives each of up to 8 x cores threads a heap of its own,
    // and each keeps what the largest reply built there needed.
    mallopt(M_ARENA_MAX, 8);
#endif
    if (string err = proto::testRangeError(); !err.empty()) {
        cerr << "anchorbolt-server serve: " << err << endl;
        return 1;
    }
    try { g_agents.epoch = osrandom::hex(4); }
    catch (const osrandom::Unavailable& e) {
        cerr << "anchorbolt-server serve: cannot read the operating system's random source: "
             << e.what() << "; not starting" << endl;
        return 1;
    }
    if (opt.allowCommands) {
        string err;
        if (!setAllowedCommands(*opt.allowCommands, err)) {
            cerr << "anchorbolt-server serve: " << kAllowCommandsFlag << ": " << err
                 << " (groups: restart, live, update, call, reboot; or none)" << endl;
            return 1;
        }
    }
    fs::path dataDir = fs::absolute(opt.dataDir);
    if (checkServeDataDir(dataDir) != 0) return 1;

    // A serve already on this port (a double start) would otherwise listen
    // beside it on some systems and take half its requests unnoticed: stop
    // here, before anything is bound or written. The default bind serves both
    // stacks, so both loopbacks are tried.
    {
        vector<string> probes;
        if (opt.bindAddr.empty()) probes = {"::1", "127.0.0.1"};
        else if (opt.bindAddr == "0.0.0.0") probes = {"127.0.0.1"};
        else probes = {opt.bindAddr};
        for (auto& host : probes) {
            if (!acceptsConnections(host, opt.port)) continue;
            cerr << "anchorbolt-server serve: something is already listening on "
                 << (host.find(':') != string::npos ? "[" + host + "]" : host) << ":" << opt.port
                 << " (another serve?); not starting" << endl;
            return 1;
        }
    }
#ifndef _WIN32
    umask(077);   // new data files (registries, logs, images) are owner-only
#endif
    token::setOpenAllowed(opt.open);

    error_code ec;
    fs::create_directories(dataDir, ec);
    if (ec) {
        cerr << "anchorbolt-server serve: cannot create data dir " << dataDir.string() << endl;
        return 1;
    }
    g_agents.dataDir = dataDir;
    token::recoverCredentialsAtStartup(dataDir.string());
    token::syncRegistryDirectoriesAtStartup(dataDir.string());
    if (oauth::repairIdentifiers(dataDir.string()).status != Stored::Ok) {
        cerr << "anchorbolt-server serve: cannot save identifier repairs; not starting" << endl;
        return 1;
    }
    if (prepareServeDataDir(dataDir) != 0) return 1;

    g_cookieNames = httpauth::cookieNamesFor(opt.publicUrl);
    g_publicUrlSet = !opt.publicUrl.empty();
    ServeListener svr;
    httpauth::RouteRecorder routes(svr);
    shared_ptr<oidc::Client> oidcClient;
    if (opt.oidcEnabled) oidcClient = make_shared<oidc::Client>(opt.oidcConfig);
    auto filePlan = configureFileLimit(opt.threads, opt.maxHeldPolls);
    opt.httpQueueSize = filePlan.queued;
    opt.maxHeldPolls = filePlan.held;
    uint64_t tasksLeft = processTasksLeft();
    int held = heldForTasks(opt.threads, opt.maxHeldPolls, tasksLeft);
    if (held < opt.maxHeldPolls) {
        logWarning("anchorbolt") << "this process may start " << tasksLeft << " more tasks: held control polls "
            << held << " (asked for " << opt.maxHeldPolls << "); raise systemd TasksMax= to hold more";
        opt.maxHeldPolls = held;
    }
    g_agents.maxHeld = opt.maxHeldPolls;
    g_maxWaitSec = maxControlWaitSec(opt.offlineAfterSec);
    if (opt.maxHeldPolls > 0 && g_maxWaitSec < control::kMaxWaitSec) {
        logNotice("anchorbolt") << "control polls are "
            << (g_maxWaitSec ? "held at most " + to_string(g_maxWaitSec) + " s" : "not held")
            << " (--offline-after " << opt.offlineAfterSec << ")";
    }
    int backlog = listenBacklog(opt.threads, opt.httpQueueSize, opt.maxHeldPolls);
    auto e2eState = make_shared<e2estate::Store>(dataDir, opt.e2ePreview, opt.e2eTenantId);
    e2eState->announce();
    mountRoutes(svr, routes, opt, dataDir, oidcClient, nullptr, e2eState);
    auto problems = httpauth::routeProblems(routes.seen());
    if (!problems.empty()) {
        for (const auto& problem : problems) cerr << problem << endl;
        return 1;
    }

    if (oidcClient) oidcClient->startupProbe();

    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);

    // Bring known apps back so the wall survives a restart: registry first
    // (last-seen + health + thumbnail), then every token-holding app (so a
    // provisioned-but-quiet app still shows, matching the settings Apps list).
    hours::preload();   // the zone database, before any lookup under a lock
    // What a crash in the middle of a registry flush left behind.
    fileutil::removeStaleTemps(appsRegistryPath(dataDir));
    loadAppRegistry(dataDir, opt.offlineAfterSec);
    loadKnownAgents(dataDir);
    loadApprovals(dataDir);
    g_autoApprove = opt.autoApprove;
    g_notifyWithinSec = opt.notifyWithinSec;
    g_messagesPerMin = opt.messagesPerMin;
    g_maxLogBytesPerDay = (uint64_t)opt.maxLogMbPerDay * logcap::kMiB;
    // The cap in bytes: a TEST HOOK ONLY.
    if (const char* v = getenv("ANCHORBOLT_TEST_MAX_LOG_BYTES_PER_DAY")) {
        int bytes = 0;
        if (limits::parseCount(v, 1, 100000000, bytes)) g_maxLogBytesPerDay = (uint64_t)bytes;
    }
    seedLogCaps(dataDir);
    g_messageWindowMs = 60000;
    if (const char* v = getenv("ANCHORBOLT_TEST_MSG_WINDOW_SEC")) {
        int seconds = 0;
        if (limits::parseCount(v, 1, 3600, seconds)) g_messageWindowMs = (int64_t)seconds * 1000;
    }
    g_thumbFullHours = opt.retention.thumbFullHours;
    g_imageDays = opt.retention.imageDays;
    g_liveMaxWidth = opt.liveMaxWidth;
    g_liveMaxWidthSet = opt.liveMaxWidthSet;
    g_liveIdleSec = opt.liveIdleMinutes * 60;
    if (const char* v = getenv("ANCHORBOLT_TEST_LIVE_IDLE_SEC"); v && atoi(v) > 0)
        g_liveIdleSec = min(atoi(v), 3600);
    if (const char* v = getenv("ANCHORBOLT_TEST_LIVE_MODE_RESET_SEC"); v && atoi(v) > 0)
        g_liveModeResetSec = min(atoi(v), 86400);
    g_rdLinks = opt.remoteDesktopLinks;
    g_approvalTtlSec = opt.approvalTtlSec;
    // Runtime pointer for CLI verbs (token, approvals): where the live serve
    // keeps its data. Best-effort; left behind on unclean exit, which is fine —
    // consumers only trust it if the directory still exists.
    datadir::writeServePointer(dataDir, opt.port);
    if (int n = loadServeSinks(dataDir))
        logNotice("anchorbolt") << "notify: " << n << " sink(s) armed (config/notify.json)";

    // svr.listen() blocks; a watcher thread turns the signal flag into stop().
    thread stopWatcher([&svr]() {
        while (!g_stop) this_thread::sleep_for(chrono::milliseconds(100));
        g_agents.stopHolding();
        svr.stop();
    });

    // Retention: prune stored data at startup and hourly after that
    // (sliced sleep so shutdown stays snappy).
    thread pruner([retention = opt.retention, dataDir]() {
        while (!g_stop) {
            pruneData(dataDir, retention);
            for (int i = 0; i < 36000 && !g_stop; ++i) {
                this_thread::sleep_for(chrono::milliseconds(100));
            }
        }
    });

    // Persist the app registry every ~30s (and once at shutdown, below) so
    // offline cards + hidden flags survive a restart without per-heartbeat I/O.
    // The OAuth registry is tidied with it, and at startup.
    thread registrar([dataDir]() {
        while (!g_stop) {
            oauth::tidy(dataDir.string());
            for (int i = 0; i < 300 && !g_stop; ++i)
                this_thread::sleep_for(chrono::milliseconds(100));
            flushAppRegistry(dataDir);
        }
    });

    // Offline/online watcher for the notify sinks: a venue that goes silent
    // can't report its own death — only serve can see the silence (the alive
    // time stops moving). It also sends each app's late-events summary once
    // a resend burst is over. What to send is hours::decide() (ScheduledHours.h):
    // how loud an offline is depends on the app's scheduled hours, and
    // "online" goes out only after an announced offline. Whether an offline
    // was announced is kept in the app registry, so a serve restart neither
    // re-announces long-gone apps nor forgets one it still owes.
    // Fresh apps also feed per-app uptime-kuma sinks.
    atomic<bool> initialSignInRequired{true};
    thread offlineWatcher([dataDir, opt, &initialSignInRequired]() {
        // "for 45s", "for 12 min", "for 3 h 5 min"
        auto silence = [](int64_t sec) {
            if (sec < 120) return to_string(max<int64_t>(sec, 0)) + "s";
            int64_t m = sec / 60;
            if (m < 120) return to_string(m) + " min";
            return to_string(m / 60) + " h " + to_string(m % 60) + " min";
        };
        bool firstPass = true;
        // Wait for serve start before running the first watcher pass.
        while (!g_stop && g_serveStart.load() == numeric_limits<int64_t>::max())
            this_thread::sleep_for(chrono::milliseconds(50));
        bool previousSignInRequired = initialSignInRequired.load();
        while (!g_stop) {
            // Notice operators created by the CLI even when no requests arrive.
            token::Operators operators;
            bool required = token::signInRequired(dataDir.string(), &operators);
            string text = signInTransitionText(previousSignInRequired, required, operators == token::Operators::Unreadable);
            if (!text.empty()) {
                if (required) logNotice("anchorbolt") << text;
                else logWarning("anchorbolt") << text;
            }
            previousSignInRequired = required;
            enum Kind { Quiet, Offline, Online, Kuma };
            struct Ev { string id; Kind kind; string text; };   // Quiet: a log line
            vector<Ev> events;
            vector<pair<string, pair<string, string>>> late;   // id -> (event, text)
            vector<pair<string, msglimit::Summary>> messages;
            vector<pair<string, string>> missing;
            bool flagsChanged = false;
            Json schedules = token::scheduledHours(dataDir.string());
            auto wallNow = chrono::system_clock::now();
            int64_t nowUnix = chrono::duration_cast<chrono::seconds>(wallNow.time_since_epoch()).count();
            {
                lock_guard<mutex> lock(g_appsMutex);
                auto now = chrono::steady_clock::now();
                for (auto& [id, st] : g_apps) {
                    if (auto sum = takeLateSummary(st, now); !sum.first.empty())
                        late.push_back({id, sum});
                    if (auto sum = msglimit::take(st.messages, g_messageWindowMs, messageSteadyMs(now)))
                        messages.push_back({id, *sum});
                    if (auto text = st.missing.take(messageSteadyMs(now)))
                        missing.push_back({id, *text});
                    bool reported = st.lastSeen != chrono::steady_clock::time_point{};
                    if (!reported) continue;
                    // Two offline tests per pass:
                    // - the watcher's (sil): after a restart, an app that was
                    //   online then gets --offline-after from serve start to
                    //   report. It drives decide() and is what /api/apps shows
                    //   (st.watchOffline), so the wall does not flash every app
                    //   as offline after a restart.
                    // - plain silence since the last record (silent): only for
                    //   the uptime-kuma beat, so no healthy beat goes out for an
                    //   app that has not been heard, grace or not.
                    hours::Silence sil = hours::watchSilence(steadySec(now), steadySec(st.lastSeen),
                                                             g_serveStart.load(), st.graceFromStart,
                                                             opt.offlineAfterSec, st.offlineUntilReport);
                    bool silent = hours::watchSilence(steadySec(now), steadySec(st.lastSeen),
                                                      g_serveStart.load(), false, opt.offlineAfterSec)
                                      .offline;
                    hours::PassIn in;
                    in.offline = sil.offline;
                    in.wasOffline = st.watchOffline;
                    in.outside = st.offlineOutside;
                    in.announced = st.offlineAnnounced;
                    in.hoursNow = appHours(id, schedules, wallNow).kind;
                    in.hoursBefore = st.hoursSeen;
                    // A clean 'stop' at/after the last heartbeat came before
                    // this silence (UPS / OS shutdown). No stop -> power cut /
                    // crash / vanished network.
                    in.afterStop = st.lastStopUnix >= st.lastSeenUnix - 15;
                    hours::PassOut out = hours::decide(in);
                    if (out.announced != st.offlineAnnounced || in.offline != st.watchOffline ||
                        out.outside != st.offlineOutside)
                        flagsChanged = true;
                    st.watchOffline = in.offline;
                    st.offlineOutside = out.outside;
                    st.hoursSeen = in.hoursNow;
                    st.offlineAnnounced = out.announced;
                    string waited = "nothing heard from the venue for " +
                                    (out.late || sil.real ? silence(nowUnix - st.lastSeenUnix)
                                              : to_string(opt.offlineAfterSec) + "s");
                    switch (out.text) {
                        case hours::Text::Unexpected:
                            events.push_back({id, Offline, waited + " (no stop received - unexpected)"}); break;
                        case hours::Text::DuringAfterStop:
                            events.push_back({id, Offline, "offline during scheduled hours (after a stop): " + waited}); break;
                        case hours::Text::DuringNoStop:
                            events.push_back({id, Offline, "offline during scheduled hours (no stop received): " + waited}); break;
                        case hours::Text::AtStart:
                            events.push_back({id, Offline, "offline at the start of scheduled hours: " + waited}); break;
                        case hours::Text::During:
                            events.push_back({id, Offline, "offline during scheduled hours: " + waited}); break;
                        case hours::Text::QuietAfterStop:
                            events.push_back({id, Quiet, "offline after a clean stop; not notifying"}); break;
                        case hours::Text::QuietOutside:
                            events.push_back({id, Quiet, "offline outside scheduled hours; not notifying"}); break;
                        case hours::Text::QuietOnline:
                            events.push_back({id, Quiet, "online again after an offline that was not announced; not notifying"}); break;
                        case hours::Text::Online:
                            events.push_back({id, Online, "the venue is reporting again"}); break;
                        case hours::Text::None: break;
                    }
                    // uptime-kuma beats while the venue reports AND the app
                    // answers its health check (a hung app still sends records).
                    if (!silent && st.responding)
                        events.push_back({id, Kuma, ""});
                }
            }
            // The watcher's flags survive a restart (the registry), so a
            // change is written now rather than at the next timed flush.
            if (flagsChanged) flushAppRegistry(dataDir);
            for (auto& [id, sum] : late) serveNotify(dataDir, id, sum.first, sum.second);
            for (auto& [id, sum] : messages) serveMessageSummary(dataDir, id, sum);
            for (auto& [id, text] : missing) serveEvent(dataDir, id, "note", text, "server");
            for (auto& ev : events) {
                if (ev.kind == Quiet) {
                    // the record lives in the log, not a webhook
                    logNotice("anchorbolt") << ev.id << " " << ev.text;
                } else if (ev.kind == Offline) {
                    serveNotify(dataDir, ev.id, "offline", ev.text);
                } else if (ev.kind == Online) {
                    serveNotify(dataDir, ev.id, "online", ev.text);
                } else {
                    shared_ptr<Notifier> n;
                    {
                        lock_guard<mutex> lk(g_serveNotifierMutex);
                        n = g_serveNotifier;
                    }
                    if (n) n->healthyTick(ev.id);
                }
            }
            token::retryOwedDirectoryFlushes(g_stop);
            if (firstPass) {
                // /api/apps shows the restored state before this too, so the
                // log is the only sign that the watcher has run (tests wait for it).
                logNotice("anchorbolt") << "offline watcher: first pass done (every 10 s, --offline-after "
                                        << opt.offlineAfterSec << " s)";
                firstPass = false;
            }
            for (int i = 0; i < 100 && !g_stop; ++i)
                this_thread::sleep_for(chrono::milliseconds(100));
        }
    });

    // Approval sweeper: deny commands refused at the venue, expire pending entries,
    // age decided ones out (pruneApprovals; also before the first request), and pick up decisions
    // the `anchorbolt-server approvals` CLI drops as one file per decision under
    // approval-decisions/ (single writer per file — no shared-file races with
    // our own approvals.json rewrites).
    pruneApprovals(dataDir, opt.retention.keepDays);
    thread approvalSweeper([dataDir, keepDays = opt.retention.keepDays]() {
        fs::path decDir = decisionsDir(dataDir);
        while (!g_stop) {
            for (int i = 0; i < 20 && !g_stop; ++i)
                this_thread::sleep_for(chrono::milliseconds(100));
            refuseApprovals(dataDir);
            error_code ec;
            for (auto& e : fs::directory_iterator(decDir, ec)) {
                if (e.path().extension() != ".json") continue;
                string id = e.path().stem().string();
                Json d;
                { ifstream in(e.path()); d = jsafe::parse(in); }
                fs::remove(e.path(), ec);
                if (!d.is_object()) continue;
                string err;
                decideApproval(dataDir, id, jsafe::str(d, "decision") == "approve",
                               jsafe::str(d, "by", "cli"), &err);
            }
            bool dirty = false;
            {
                lock_guard<mutex> lock(g_approvalsMutex);
                int64_t now = time(nullptr);
                for (auto& [id, a] : g_approvals) {
                    if (a.status == "pending" && now > a.expires) {
                        a.status = "expired";
                        dirty = true;
                    }
                }
                if (dirty) flushApprovals(dataDir);
            }
            pruneApprovals(dataDir, keepDays);
        }
    });

    auto switches = cli::testSwitches();
    if (!switches.empty()) logWarning("anchorbolt") << cli::testSwitchWarning(switches);
    logNotice("anchorbolt") << "fleet server on http://"
                            << (opt.bindAddr.empty() ? "localhost" : opt.bindAddr) << ":" << opt.port
                            << " (data " << dataDir.string() << ", " << opt.threads
                            << " HTTP worker threads"
                            << (opt.maxHeldPolls > 0 ? ", up to " + to_string(opt.maxHeldPolls) + " held control polls" : "")
                            << ", " << configuredBacklogText(backlog)
                            << ")";
    if (proto::processRange().min < opt.protoRange.min)
        logNotice("anchorbolt") << "venues older than protocol " << proto::to_string(opt.protoRange.min)
                                << " are refused (--proto-min)";
    if (!hours::zonesAvailable())
        logNotice("anchorbolt") << "scheduled hours: unavailable in this build (no time-zone database; named time zones cannot be used)";
    if (g_allowedGroups.size() < kCommandGroups.size())
        logNotice("anchorbolt") << "commands sent to venues: " << allowedGroupsText()
                                << " only (" << kAllowCommandsFlag << ")";
    if (opt.liveMaxWidth != control::kLiveDefaultMaxWidth)
        logNotice("anchorbolt") << "live view frames at most " << opt.liveMaxWidth
                                << " px wide (--live-max-width)";
    if (retentionDaysDiffer(opt.retention) || opt.retention.thumbFullHours != 24)
        logNotice("anchorbolt") << "retention: " << retentionDaysText(opt.retention)
                                << ", thumbnails complete for " << opt.retention.thumbFullHours
                                << " h (--keep-*-days, --thumb-full-hours)";
    if (g_liveIdleSec != 5 * 60)
        logNotice("anchorbolt") << "live view stops for a browser after " << g_liveIdleSec
                                << " s without input (--live-idle-minutes)";
    if (!opt.remoteDesktopLinks)
        logNotice("anchorbolt") << "remote desktop IDs and links are not shown on the dashboard"
                                   " (--remote-desktop-links off)";
    auto operators = token::operatorsState(dataDir.string());
    bool operatorsUnreadable = operators == token::Operators::Unreadable;
    initialSignInRequired = !opt.open || operators != token::Operators::None;
    string signInText = signInStartupText(dataDir, opt.open, operators == token::Operators::Some, operatorsUnreadable);
    if (operatorsUnreadable) logError("anchorbolt") << signInText;
    else if (opt.open) logWarning("anchorbolt") << signInText;
    else if (!signInText.empty()) logNotice("anchorbolt") << signInText;
    // Dual-stack listen: Windows resolves `localhost` to ::1 first, so an
    // IPv4-only listener made agent POSTs fail silently there. "::" with the httplib
    // default v6only=false accepts both stacks; fall back to plain IPv4 on
    // systems without IPv6.
    // Venues can reach serve from here on: the restart grace starts now.
    g_serveStart = steadySec(chrono::steady_clock::now());
    vector<ListenAddress> addresses = opt.bindAddr.empty()
        ? vector<ListenAddress>{{"::", AF_UNSPEC}, {"0.0.0.0", AF_UNSPEC}}
        : vector<ListenAddress>{{opt.bindAddr, AF_UNSPEC}};
    bool ok = svr.listenInOrder(addresses, opt.port, backlog, g_stop, [] {
        logNotice("anchorbolt") << "IPv6 listen unavailable; falling back to IPv4";
    });
    bool stoppedBySignal = g_stop.load();
    g_stop = true;
    stopWatcher.join();
    pruner.join();
    registrar.join();
    approvalSweeper.join();
    offlineWatcher.join();
    // HTTP workers and the watcher have finished. Store the final message
    // counts while the notifier can still drain their notifications.
    vector<pair<string, msglimit::Summary>> messages;
    vector<pair<string, string>> missing;
    {
        lock_guard<mutex> lock(g_appsMutex);
        int64_t now = messageSteadyMs(chrono::steady_clock::now());
        for (auto& [id, st] : g_apps) {
            if (auto sum = msglimit::take(st.messages, g_messageWindowMs, now, true))
                messages.push_back({id, *sum});
            if (auto text = st.missing.take(now, true)) missing.push_back({id, *text});
        }
    }
    for (auto& [id, sum] : messages) serveMessageSummary(dataDir, id, sum);
    for (auto& [id, text] : missing) serveEvent(dataDir, id, "note", text, "server");
    {
        lock_guard<mutex> lock(g_recIngestMutex);
        for (auto& [id, ing] : g_recIngest) {
            lock_guard<mutex> ingLock(ing->m);
            logGoneSeqs(id, *ing, messageSteadyMs(chrono::steady_clock::now()), true);
        }
    }
    {
        shared_ptr<Notifier> n;
        {
            lock_guard<mutex> lock(g_serveNotifierMutex);
            n = std::exchange(g_serveNotifier, nullptr);
        }
        if (n) n->flushAndStop();   // queued events still get out on shutdown
    }
    flushAppRegistry(dataDir);   // final snapshot so nothing since the last flush is lost

    if (!ok && !stoppedBySignal) {
        cerr << "anchorbolt-server serve: failed to listen on port " << opt.port << "\n"
             << "If the port looks free, on Windows it may sit inside a reserved\n"
             << "range (Hyper-V/WSL2 exclusions). Check with:\n"
             << "  netsh interface ipv4 show excludedportrange protocol=tcp\n"
             << "and pick a port outside those ranges with --port." << endl;
        return 1;
    }
    logNotice("anchorbolt") << "fleet server stopped";
    return 0;
}
