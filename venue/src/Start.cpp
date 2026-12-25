// =============================================================================
// anchorbolt start — the venue-side supervisor
//
// Spawns the app as a child process with the ops environment injected
// (TRUSSC_MCP / TRUSSC_MCP_PORT / TRUSSC_LOG_FILE), then watches it two ways:
//   - process exit  (waitpid)            -> restart
//   - hang          (tc_get_health silence) -> SIGTERM/SIGKILL -> restart
// The app needs zero code changes; everything rides the standard MCP tools.
// =============================================================================

#include "Start.h"
#include "SysUtil.h"
#include "common/Sink.h"
#include "common/DataDir.h"
#include "common/JsonSafe.h"
#include "common/FileUtil.h"
#include "common/Records.h"
#include "common/Proto.h"
#include "common/Frames.h"
#include "Autostart.h"
#include "common/Control.h"
#include "common/Version.h"
#include "common/Secret.h"
#include "RemoteDesktop.h"
#include "CpuUsage.h"
#include "common/MessageText.h"
#include "SendMessage.h"
#include "AppReply.h"

#include <TrussC.h>
#include <impl/httplib.h>   // localhost MCP calls only (plain http)

// The app's MCP server binds 127.0.0.1 (TrussC's default). "localhost" can
// resolve to ::1 first on Windows and then never reaches it.
static const char* const kAppMcpHost = "127.0.0.1";
#include <tcxCurl.h>        // fleet-server push (needs https over the tunnel)

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <sddl.h>
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")   // session window, SM_SHUTTINGDOWN
#else
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <sys/file.h>
#include <fcntl.h>
#endif
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#endif

using namespace std;
using namespace tc;
namespace fs = std::filesystem;

namespace startimpl {

// --no-disk: the memory budget for logs and records when --spool-max-mb is not given.
constexpr int kNoDiskDefaultMB = 32;

struct StartOptions {
    string runPath;              // app binary (positional, required)
    vector<string> appArgs;      // passed to the app verbatim (after --)
    string cwd;                  // working dir (default: the binary's directory)
    string projectDir;           // derived: TrussC project root (git/trusscli home)
    string logDir;               // empty = platform default (~/Library/Logs/anchorbolt/<id> etc.)
    int    logKeepDays = 30;     // prune logs older than this (0 = keep forever)
    bool   logKeepSet = false;   // --log-keep / config log.keepDays given
    int    spoolKeepDays = 3;    // record spool cap: drop unsent records older than this...
    int    spoolMaxMB = 500;     // ...or the oldest beyond this size (0 = no limit each)
    bool   spoolMaxSet = false;  // --spool-max-mb / config spool.maxMB given
    bool   noDisk = false;       // --no-disk: write nothing to disk; logs and records
                                 // are kept in memory (spoolMaxMB, default
                                 // kNoDiskDefaultMB) and lost on power-off
    int    port        = 47777;  // TRUSSC_MCP_PORT
    bool   portExplicit = false; // --port / config given -> exact, no scanning
    int    watchdogTimeoutSec = 10;  // unresponsive this long -> restart (0 = process-exit only)
    int    graceSec    = 120;    // boot grace for endpoint notice and update audition;
                                 // a crash/exit still restarts immediately.
    string serverUrl;            // fleet server base URL (empty = no push; may be
                                 // filled from the saved identity if neither
                                 // --server nor --no-server is passed)
    bool   noServer = false;     // --no-server: force local-only supervision
                                 // regardless of what the token file remembers.
    string appId;                // id on the fleet server (default: binary name)
    string token;                // agent token (--token > ANCHORBOLT_TOKEN > tokenFile > pair file)
    string pairCode;             // --pair <code>: redeem for id+token, then persist
    bool   pairCodeSet = false;
    string configPath;           // config file that was loaded (empty = none)
    int    thumbIntervalSec = 30;    // 0 = never push on a timer (a look on
                                     // request still works; see noScreenshots)
    int    thumbWidth = 512;
    int    thumbQuality = 75;
    bool   denyUpdate = false;   // opt out of remote update/rollback for this app
                                 // (default: allowed for operators). Control needs
                                 // no flag — a tool exists only if the app
                                 // registered it (setToolLevel(Control)).
    bool   denyReboot = false;   // opt out of the remote machine reboot
    bool   mcpToken = false;     // --mcp-token: a random TRUSSC_MCP_TOKEN per app
                                 // launch; every request to the app's MCP
                                 // server carries it as a Bearer token
    bool   noScreenshots = false; // --no-screenshots: this venue sends no images
                                  // at all — no thumbnails / status images, live
                                  // view and relayed image tool calls refused.
                                  // Enforced here; the server only mirrors it.
    bool   updateCustom = false; // config overrode the pipeline (no smart skip)
    vector<SinkConfig> sinks;    // outbound notifications (config "sinks" array)
    vector<string> updateCmds = {// remote-update pipeline, run in projectDir;
        "git pull --ff-only",    // override with the config "update" array
        "trusscli update",       // (e.g. prepend "trusscli upgrade" to also
        "trusscli build --release --yes"};  // --release: production build (profiler compiled
                                    // out); --yes: never wait on a prompt (e.g. "download
                                    // missing addons?") — nobody is at the keyboard

    // Derived: health poll cadence — a third of the watchdog window, clamped.
    // The watchdog itself is wall-clock (time since the last healthy reply),
    // so HTTP timeouts don't stretch the effective window.
    int pollSec() const {
        if (watchdogTimeoutSec <= 0) return 3;  // logs/channel still need a heartbeat
        return std::clamp(watchdogTimeoutSec / 3, 1, 5);
    }
};

atomic<bool> g_stop{false};
// When a live capture last brought a frame (steady clock, ns): the app
// renders. A health poll skipped because start's own connections were busy
// is no news, not silence: the watchdog then counts from this.
atomic<int64_t> g_appFrameNs{0};
atomic<bool> g_restartRequested{false};  // set by the remote restart command
atomic<bool> g_updateRunning{false};     // one update pipeline at a time
// Remote reboot: the command channel accepts it and hands it to the
// supervision loop, which stops the app, reboots and answers the command
// (cmd id + requester). g_rebootPending stays set until that is over.
atomic<bool> g_rebootRequested{false};
atomic<bool> g_rebootPending{false};
mutex g_rebootMutex;
string g_rebootCmdId;
string g_rebootBy;
atomic<bool> g_updateVerify{false};      // next app run must prove the update
// The app as the supervision loop sees it, for the live view's crop: a
// counter bumped per launch, and the window size (points) from health.
// The app's frame rate from health too: the speed mode's fps target.
atomic<uint64_t> g_appLaunch{0};
atomic<int> g_appWinW{0}, g_appWinH{0};
atomic<int> g_appFps{0};   // 0 = not known
atomic<uint64_t> g_appUp{0};   // bumped each time a launch turns healthy

// Why the supervisor stops: a suffix on the stop event's text. The first
// reason given wins (a shutdown that also closes the terminal stays a
// shutdown). Set from signal handlers too, so a lock-free int.
enum StopReason : int { kStopUnknown = 0, kStopShutdown, kStopSessionEnded,
                        kStopSessionEnding, kStopTerminalClosed, kStopConsoleClosed,
                        kStopAsked };
atomic<int> g_stopReason{kStopUnknown};
static_assert(atomic<int>::is_always_lock_free, "set from signal handlers");
// Windows: the stop comes from the end of the session (WM_ENDSESSION, or a
// logoff/shutdown console event). The app is then closed but, if it is still
// running when the time is up, left for Windows to end instead of killed.
atomic<bool> g_sessionEnd{false};
// Windows: a session end was queried and then cancelled (WM_ENDSESSION with
// FALSE). Until the next query, SM_SHUTTINGDOWN alone does not count.
atomic<bool> g_sessionEndCancelled{false};

// When the stop was asked for (steady clock, ns; 0 = not yet): where
// "stop path finished in N ms" counts from. The first call wins.
atomic<int64_t> g_stopAskedNs{0};

void noteStopAsked() {
    int64_t none = 0;
    int64_t now = chrono::duration_cast<chrono::nanoseconds>(
        chrono::steady_clock::now().time_since_epoch()).count();
    g_stopAskedNs.compare_exchange_strong(none, now);
}

int64_t msSinceStopAsked() {
    noteStopAsked();   // not recorded yet: counts from now
    int64_t now = chrono::duration_cast<chrono::nanoseconds>(
        chrono::steady_clock::now().time_since_epoch()).count();
    return (now - g_stopAskedNs.load()) / 1000000;
}

// Async-signal-safe: the reason and the flag only (onSignal).
void markStop(StopReason why) {
    int none = kStopUnknown;
    if (why != kStopUnknown) g_stopReason.compare_exchange_strong(none, why);
    g_stop = true;
}

// From threads (the console handler, the session window, the loop): the
// time of the request is recorded too.
void requestStop(StopReason why) {
    noteStopAsked();
    markStop(why);
}

const char* stopReasonText(int why) {
    switch (why) {
        case kStopShutdown:       return "system shutdown";
        case kStopSessionEnded:   return "session ended";
        case kStopSessionEnding:  return "session ending";
        case kStopTerminalClosed: return "terminal closed";
        case kStopConsoleClosed:  return "console closed";
        case kStopAsked:          return "asked to close";
        default:                  return "";
    }
}

// The clock is not read here (not async-signal-safe everywhere): for a
// signal, the stop counts from when start first noticed it (the loop, or
// the stop watcher, which looks every 100 ms).
void onSignal(int sig) {
#ifndef _WIN32
    if (sig == SIGHUP) { markStop(kStopTerminalClosed); return; }
#endif
    (void)sig;
    markStop(kStopUnknown);
}

// The end of the stop path (records out, cursor saved), for OS notifications
// that must not return before it: on Windows the process is ended as soon as
// a console close/logoff/shutdown handler or WM_ENDSESSION returns. Each
// waiter has its own bound, so a stop path that hangs can never hold up the
// system longer than that.
class StopGate {
public:
    void done() {
        {
            lock_guard<mutex> lock(mu_);
            done_ = true;
        }
        cv_.notify_all();
    }
    bool isDone() {
        lock_guard<mutex> lock(mu_);
        return done_;
    }
    // True when the stop path finished within `bound`.
    bool wait(chrono::milliseconds bound) {
        unique_lock<mutex> lock(mu_);
        return cv_.wait_for(lock, bound, [&] { return done_; });
    }
private:
    mutex mu_;
    condition_variable cv_;
    bool done_ = false;
};
// Never destroyed (like g_store): a console handler thread Windows started
// may still wait on it while the process exits.
StopGate& g_stopGate = *new StopGate;
// What a waiter gives the stop path: under the ~5 s Windows allows a console
// handler or a session-end message before ending the process.
constexpr chrono::milliseconds kStopWaitConsole{4500};
constexpr chrono::milliseconds kStopWaitEndSession{4000};
// When the stop watcher says the stop path is still running: before either
// bound above, so the line is written while the process is still alive.
constexpr chrono::milliseconds kStopWarnAfter{3500};
static_assert(kStopWarnAfter < kStopWaitEndSession && kStopWarnAfter < kStopWaitConsole);
// At a session end, how long the app gets to close on WM_CLOSE before it is
// left to Windows: short enough that it is released well before the 4 s
// above run out (a process ended with the app still in its job would take
// the app with it).
constexpr int kSessionEndCloseMs = 2000;

// Is the operating system going down right now? The reason to stop with, or
// kStopUnknown when it is not. Asked when the app has exited, before respawn,
// and when a stop came without a reason, never per poll.
//   Windows: GetSystemMetrics(SM_SHUTTINGDOWN), which is set for this session
//            at sign-out as well as at shutdown: "session ending". Not after
//            a session end we saw cancelled (until the next query).
//   Linux:   the system manager's own state, `systemctl is-system-running`
//            = "stopping" (set from the moment the shutdown job is queued).
//            No file says so for an immediate shutdown (/run/nologin and
//            /run/systemd/shutdown/scheduled appear only for a scheduled
//            one, and /run/nologin also by hand), and asking over D-Bus
//            would need a D-Bus client; systemctl answers in milliseconds.
//            Found on PATH, bounded by `timeout`; only where systemd runs.
//   macOS:   not detected ("" reason; launchd's SIGTERM still stops cleanly).
StopReason systemGoingDown() {
#ifdef _WIN32
    if (g_sessionEndCancelled) return kStopUnknown;
    return GetSystemMetrics(SM_SHUTTINGDOWN) != 0 ? kStopSessionEnding : kStopUnknown;
#elif defined(__linux__)
    error_code ec;
    if (!fs::exists("/run/systemd/system", ec)) return kStopUnknown;
    string out;
    sysutil::runCapture("timeout 2 systemctl is-system-running", out);   // non-zero unless "running"
    return sysutil::trimWs(out) == "stopping" ? kStopShutdown : kStopUnknown;
#else
    return kStopUnknown;
#endif
}

// Sleep in small slices so SIGINT stays responsive.
void sleepChecked(double sec) {
    auto until = chrono::steady_clock::now() + chrono::duration<double>(sec);
    while (!g_stop && chrono::steady_clock::now() < until) {
        this_thread::sleep_for(chrono::milliseconds(100));
    }
}

// Remote desktop tools on this machine (RemoteDesktop.h). Only when the
// server asks for them: its control replies say want.remoteDesktop: true when
// it shows them (serve --remote-desktop-links on). A server with links off
// never asks, so it never receives IDs, and nothing is run here.
atomic<bool> g_rdWanted{false};

// A thread of its own scans while the server wants it, at once and then
// every 10 minutes, off the supervision loop and the live view; a
// remote-desktop record carries the report when it changed, when the server
// starts wanting it, and again once an hour (a server that lost it gets it
// back).
// Joined when start ends: a running tool is killed at once.
class RdScanner {
public:
    // ANCHORBOLT_TEST_RD_INTERVAL_SEC replaces the 10 minutes: a TEST HOOK ONLY.
    // The environment is copied here, on the main thread (see rdesk::Env).
    // workDir: the tools' private cwd (each scan creates and removes it).
    explicit RdScanner(const fs::path& workDir) : env_(rdesk::snapshotEnv()) {
        const char* v = getenv("ANCHORBOLT_TEST_RD_INTERVAL_SEC");
        int n = v && *v ? atoi(v) : 0;
        intervalSec_ = n > 0 ? n : 600;
        env_.stop = &stop_;
        env_.workDir = workDir;
        thread_ = thread([this] { run(); });
    }
    ~RdScanner() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        // A scan ended early may have left its dir; the parent goes too
        // when nothing else is in it.
        error_code ec;
        if (!env_.workDir.empty()) {
            fs::remove_all(env_.workDir, ec);
            fs::remove(env_.workDir.parent_path(), ec);
        }
    }
    // The report to send now, if any (called per heartbeat).
    optional<Json> due() {
        bool wanted = g_rdWanted;
        lock_guard<mutex> lock(m_);
        auto now = chrono::steady_clock::now();
        bool fresh = wanted && !wasWanted_;
        wasWanted_ = wanted;
        if (!wanted || gen_ == 0) return nullopt;
        if (gen_ == sentGen_ && !fresh && now - sentAt_ < chrono::hours(1)) return nullopt;
        sentGen_ = gen_;
        sentAt_ = now;
        return report_;
    }

private:
    void run() {
        auto next = chrono::steady_clock::time_point{};
        bool wasWanted = false;
        while (!g_stop && !stop_) {
            bool wanted = g_rdWanted;
            // Scan when asked for the first time (or again after a pause) and
            // then on the interval.
            if (wanted && (!wasWanted || chrono::steady_clock::now() >= next)) {
                Json r = rdesk::scan(env_);
                if (stop_) break;
                lock_guard<mutex> lock(m_);
                if (gen_ == 0 || r != report_) {
                    report_ = std::move(r);
                    ++gen_;
                }
                next = chrono::steady_clock::now() + chrono::seconds(intervalSec_);
            }
            wasWanted = wanted;
            this_thread::sleep_for(chrono::milliseconds(200));
        }
    }

    rdesk::Env env_;
    int intervalSec_ = 600;
    atomic<bool> stop_{false};
    mutex m_;
    Json report_;
    uint64_t gen_ = 0, sentGen_ = 0;    // gen_ bumped when the report changes
    chrono::steady_clock::time_point sentAt_{};
    bool wasWanted_ = false;
    thread thread_;
};

// The Bearer token every request to the app's MCP server carries ("" = none):
// the per-launch --mcp-token, or a TRUSSC_MCP_TOKEN start itself inherited
// (the app inherits it too). Set before each launch; read by every caller
// (supervision loop, live view, command channel).
mutex g_appMcpTokenMutex;
string g_appMcpToken;
atomic<bool> g_appMcp401Logged{false};   // one 401 line per app launch

void setAppMcpToken(const string& tok) {
    lock_guard<mutex> lock(g_appMcpTokenMutex);
    g_appMcpToken = tok;
    g_appMcp401Logged = false;
}

string appMcpToken() {
    lock_guard<mutex> lock(g_appMcpTokenMutex);
    return g_appMcpToken;
}

// POST /mcp with the app MCP token, if any. A 401 means the app wants a
// token start does not have (or not this one); say so once per launch,
// since the caller only sees a failed request (a missed health poll).
httplib::Result postMcp(httplib::Client& cli, const string& body) {
    string tok = appMcpToken();
    httplib::Headers headers;
    if (!tok.empty()) headers.emplace("Authorization", "Bearer " + tok);
    auto res = cli.Post("/mcp", headers, body, "application/json");
    if (res && res->status == 401 && !g_appMcp401Logged.exchange(true)) {
        if (tok.empty()) {
            logError("anchorbolt") << "the app's MCP server answered 401: it requires a token"
                                      " start does not have. Set TRUSSC_MCP_TOKEN in start's"
                                      " environment to the app's token, or use --mcp-token";
        } else {
            logError("anchorbolt") << "the app's MCP server answered 401: it does not accept"
                                      " start's token (does the app set its own token in code?)";
        }
    }
    return res;
}

// At most this many connections from start to the app's MCP server at once.
// TrussC serves MCP on 4 worker threads (tcMcpLimits.h `workers`), and
// cpp-httplib keeps each keep-alive connection on its worker, idle ones too
// (up to its 5 s keep-alive timeout): with all 4 taken, every new connection
// waits (TrussC #2019). 3 leaves one worker for everyone else: an AI's tool
// call, a person's MCP client.
constexpr int kMaxAppConnections = 3;

// Live captures keep their connection between calls only when this is true.
// TrussC's MCP server (cpp-httplib without TCP_NODELAY) sends a reply over
// 16 KB as two sends, headers then body. On a kept connection Nagle holds a
// body shorter than one TCP segment (a 960 px frame, ~50 KB of base64 on
// loopback) until start ACKs the headers, and start's delayed ACK waits for
// it: 40 ms a frame on Linux (measured: 30 -> 13 fps), up to 200 ms on
// Windows. A new connection ACKs at once (quick ACK at its start), so each
// capture opens its own until TrussC's MCP server sets TCP_NODELAY. The
// command runner's replies (input) are small: one send, no such wait.
constexpr bool kCaptureKeepAlive = false;

// Cancels a wait for a slot (stop, live stopped). Must not take a lock
// that is held while calling into the budget (Core::mu): atomics only.
using AppConnCancel = function<bool()>;

// The slots of kMaxAppConnections. The health poll and the command runner
// take one and wait for it; live captures take what is left and give theirs
// back (claimYield) as soon as one of the others waits. Waits look at their
// cancel every 50 ms, so stop and relaunch never wait out a full timeout.
class AppConnBudget {
public:
    // Health poll, command runner: a slot, waiting up to `wait` for one.
    bool acquire(chrono::milliseconds wait, const AppConnCancel& cancel) {
        unique_lock<mutex> lock(m_);
        ++waiting_;
        bool ok = waitFor(lock, wait, cancel, [&] { return used_ < kMaxAppConnections; });
        --waiting_;
        if (ok) ++used_;
        cv_.notify_all();   // a capture held back by this waiter may go now
        return ok;
    }
    // A live capture: a slot only while nobody else waits for one.
    bool acquireCapture(chrono::milliseconds wait, const AppConnCancel& cancel) {
        unique_lock<mutex> lock(m_);
        bool ok = waitFor(lock, wait, cancel,
                          [&] { return used_ < kMaxAppConnections && waiting_ == 0; });
        if (ok) {
            ++used_;
            ++captures_;
        }
        return ok;
    }
    void release(bool capture, bool yielded = false) {
        lock_guard<mutex> lock(m_);
        --used_;
        if (capture) --captures_;
        if (yielded) --yielding_;
        cv_.notify_all();
    }
    // True when the health poll or the runner waits for a slot and none is
    // free or on its way: the capture that asked closes its connection now
    // and releases with yielded = true. One capture per waiter: the others
    // keep theirs.
    bool claimYield() {
        lock_guard<mutex> lock(m_);
        if (waiting_ <= yielding_ || used_ - yielding_ < kMaxAppConnections) return false;
        ++yielding_;
        return true;
    }
    // Slots neither held (by anyone: captures of an earlier live run too)
    // nor waited for. A live run may have this many captures waiting for a
    // slot on top of the ones it holds.
    int freeSlots() {
        lock_guard<mutex> lock(m_);
        return kMaxAppConnections - used_ - waiting_;
    }

private:
    template <class Pred>
    bool waitFor(unique_lock<mutex>& lock, chrono::milliseconds wait, const AppConnCancel& cancel, Pred pred) {
        auto until = chrono::steady_clock::now() + wait;
        while (!pred()) {
            if (cancel && cancel()) return false;
            auto now = chrono::steady_clock::now();
            if (now >= until) return false;
            cv_.wait_for(lock, min<chrono::steady_clock::duration>(until - now, chrono::milliseconds(50)));
        }
        return true;
    }

    mutex m_;
    condition_variable cv_;
    int used_ = 0, waiting_ = 0, captures_ = 0;
    int yielding_ = 0;   // captures closing for a waiter, slot not released yet
};
AppConnBudget g_appConns;

// How long a health poll waits for a slot before it is skipped. A capture
// gives one back within its call (at most a 7 s read), and the poll falls
// in step with the captures' ends, so in practice it never waits this long.
// ANCHORBOLT_TEST_HEALTH_SLOT_WAIT_MS replaces it: a TEST HOOK ONLY (the
// smoke makes slow captures outlast it).
chrono::milliseconds healthSlotWait() {
    static const chrono::milliseconds w = [] {
        const char* v = getenv("ANCHORBOLT_TEST_HEALTH_SLOT_WAIT_MS");
        int n = v && *v ? atoi(v) : 0;
        return chrono::milliseconds(n > 0 ? n : 5000);
    }();
    return w;
}

// One keep-alive connection to the app's MCP server and its slot in
// g_appConns. Requests on it reuse the connection until close() (or the
// app's keep-alive timeout, after which the next request reconnects). The
// client object outlives close(): a reference from cli() stays valid, and
// after open() again its next request connects anew.
class AppLink {
public:
    AppLink(int port, bool capture) : port_(port), capture_(capture) {}
    ~AppLink() { close(); }
    AppLink(const AppLink&) = delete;
    AppLink& operator=(const AppLink&) = delete;

    // Take a slot (no-op when holding one). false = none came free in time,
    // or cancel said stop.
    bool open(chrono::milliseconds wait, const AppConnCancel& cancel = {}) {
        if (held_) return true;
        if (!(capture_ ? g_appConns.acquireCapture(wait, cancel) : g_appConns.acquire(wait, cancel)))
            return false;
        held_ = true;
        if (!cli_) {
            cli_ = make_unique<httplib::Client>(kAppMcpHost, port_);
            cli_->set_keep_alive(true);   // httplib's default sends Connection: close per request
            // httplib writes a request's headers and body in two sends. On a
            // reused connection Nagle holds the body until the app ACKs the
            // headers, which its delayed ACK puts off (40 ms on Linux, up to
            // 200 ms on Windows) per call. A new connection hid that.
            cli_->set_tcp_nodelay(true);
            cli_->set_connection_timeout(2, 0);
        }
        return true;
    }
    // Close the connection and free the slot (yielded: for a waiter, after
    // g_appConns.claimYield()).
    void close(bool yielded = false) {
        if (!held_) return;
        cli_->stop();   // no request in flight here: closes the socket
        held_ = false;
        g_appConns.release(capture_, yielded);
    }
    bool isOpen() const { return held_; }
    // Only while open. The read timeout is per caller: set it before a call.
    httplib::Client& cli(int readSec) {
        cli_->set_read_timeout(readSec, 0);
        return *cli_;
    }

private:
    int port_;
    bool capture_;
    bool held_ = false;
    unique_ptr<httplib::Client> cli_;
};

// Standard base64 alphabet: value 0-63, -1 for anything else.
const array<signed char, 256>& b64Table() {
    static const array<signed char, 256> t = [] {
        array<signed char, 256> v{};
        v.fill(-1);
        const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) v[(unsigned char)a[i]] = (signed char)i;
        return v;
    }();
    return t;
}

// Json::parse for an MCP reply, without running nlohmann's lexer over big
// base64 strings. A 1920 px screenshot is ~270 KB of base64, and the lexer
// copies a string one character at a time: about half of start's CPU per
// live frame. Long strings that are plain base64 (alphabet and '=' only, so
// no escapes, no control characters, valid UTF-8) are cut out of the text,
// replaced by a short marker, and put back into the tree after the parse.
// Depth is capped by appreply::parse, including the fast path. Keys are
// never cut; a reply with "\u0000" anywhere goes to that parser as is.
Json parseMcpReply(const string& body) {
    static constexpr size_t kMinCut = 1024;   // shorter strings: not worth it
    // "\u0000ab:<n>": a NUL first, so no real reply value looks like it.
    static const string kMark = "\\u0000ab:";
    const auto& tab = b64Table();
    const char* p = body.data();
    const size_t n = body.size();
    // A reply that has a NUL in some string could hold a marker itself.
    if (body.find("\\u0000") != string::npos) return appreply::parse(body);
    vector<pair<size_t, size_t>> cuts;   // offset, length in body
    string rest;
    size_t from = 0, i = 0;
    while (i < n) {
        const char* q = (const char*)memchr(p + i, '"', n - i);
        if (!q) break;
        size_t a = q - p + 1;   // the string's first character
        const char* e = (const char*)memchr(p + a, '"', n - a);
        if (!e) break;          // malformed: Json::parse says so
        size_t end = e - p;
        if (memchr(p + a, '\\', end - a)) {
            // Escapes: the quote found may be one. Walk to the real end.
            size_t k = a;
            while (k < n && p[k] != '"') k += p[k] == '\\' ? 2 : 1;
            i = k + 1;
            continue;
        }
        size_t after = end + 1;   // a key (':' next) stays: only values go back
        while (after < n && (p[after] == ' ' || p[after] == '\t' || p[after] == '\n' || p[after] == '\r'))
            ++after;
        if (end - a >= kMinCut && (after >= n || p[after] != ':')) {
            bool plain = true;
            for (size_t k = a; k < end && plain; ++k)
                plain = tab[(unsigned char)p[k]] >= 0 || p[k] == '=';
            if (plain) {
                if (rest.empty()) rest.reserve(n < 65536 ? n : 65536);
                rest.append(p + from, a - from);
                rest += kMark;
                rest += to_string(cuts.size());
                cuts.push_back({a, end - a});
                from = end;
            }
        }
        i = end + 1;
    }
    if (cuts.empty()) return appreply::parse(body);
    rest.append(p + from, n - from);
    Json doc = appreply::parse(rest);
    // Put the cut strings back. The marker parses to "\0ab:<n>".
    auto restore = [&](auto& self, Json& j) -> void {
        if (j.is_structured()) {
            for (auto& v : j) self(self, v);
        } else if (j.is_string()) {
            const string& s = j.get_ref<const string&>();
            if (s.size() > 4 && s[0] == '\0' && s.compare(1, 3, "ab:") == 0) {
                size_t k = strtoul(s.c_str() + 4, nullptr, 10);
                if (k < cuts.size()) j = string(p + cuts[k].first, cuts[k].second);
            }
        }
    };
    restore(restore, doc);
    return doc;
}

// Raw JSON-RPC call, returns the "result" object (used for tools/list).
optional<Json> callRpc(httplib::Client& cli, const string& method) {
    Json req = {{"jsonrpc", "2.0"},
                {"id", 1},
                {"method", method},
                {"params", Json::object()}};
    auto res = postMcp(cli, req.dump());
    if (!res || res->status != 200) return nullopt;
    try {
        Json doc = appreply::parse(res->body);
        if (!doc.is_object() || !doc.contains("result")) return nullopt;
        return std::move(doc["result"]);
    } catch (...) {
        return nullopt;
    }
}

// One JSON-RPC tools/call round trip.
// out = nullopt on transport failure or malformed reply (both count as a miss).
// Content blocks are folded back into one object: image tools return an MCP
// image block + a text metadata block; those merge into the familiar
// {data, mimeType, width, height} shape, so consumers don't care.
// isError / text carry the MCP error flag and the raw first text block, so
// callTool can recognize the multi-window error.
struct ToolReply {
    optional<Json> out;
    bool isError = false;
    bool answered = false;   // HTTP 200 and a parsed JSON-RPC envelope
    bool hasResult = false;
    string text;
};

ToolReply callToolOnce(httplib::Client& cli, const string& name, const Json& arguments) {
    ToolReply reply;
    Json req = {{"jsonrpc", "2.0"},
                {"id", 1},
                {"method", "tools/call"},
                {"params", {{"name", name}, {"arguments", arguments}}}};
    auto res = postMcp(cli, req.dump());
    if (!res || res->status != 200) return reply;
    try {
        // Taken apart in place: the image data moves into `out`, never copied.
        Json doc = parseMcpReply(res->body);
        reply.answered = !doc.is_discarded();
        if (!doc.is_object() || !doc.contains("result")) return reply;
        reply.hasResult = true;
        Json& result = doc["result"];
        reply.isError = jsafe::boolean(result, "isError");
        if (!result.is_object() || !result.contains("content") || !result["content"].is_array()) return reply;
        Json& content = result["content"];
        Json out = Json::object();
        bool haveImage = false, haveText = false;
        int images = 0;
        for (auto& block : content) {
            if (!block.is_object()) continue;
            string type = jsafe::str(block, "type");
            if (type == "image" && (!block.contains("data") || !block["data"].is_string())) continue;
            if (type == "text" && (!block.contains("text") || !block["text"].is_string())) continue;
            if (type == "image" && images == 1) {
                // A second image (tc_get_screenshot with `crop`): it and the
                // text after it go to out["crop"].
                Json crop = Json::object();
                crop["data"] = std::move(block.at("data"));
                crop["mimeType"] = jsafe::str(block, "mimeType", "image/jpeg");
                out["crop"] = std::move(crop);
                ++images;
            } else if (type == "image" && images == 0) {
                out["data"] = std::move(block.at("data"));
                out["mimeType"] = jsafe::str(block, "mimeType", "image/jpeg");
                haveImage = true;
                ++images;
            } else if (type == "text" && images == 2) {
                Json t = appreply::parse(jsafe::str(block, "text"));
                if (t.is_object() && out["crop"].size() == 2) out["crop"].update(t);
            } else if (type == "text" && !haveText) {
                haveText = true;
                reply.text = jsafe::str(block, "text");
                Json t = appreply::parse(reply.text);
                if (t.is_discarded()) {
                    if (!haveImage) return reply;
                } else if (t.is_object()) out.update(t);
                else if (!haveImage) { reply.out = std::move(t); return reply; }
            }
        }
        if (!haveImage && !haveText) return reply;
        reply.out = std::move(out);
        return reply;
    } catch (...) {
        reply.out = nullopt;
        return reply;
    }
}

// Compatibility fallback when tc_list_windows is unavailable: older apps
// list the open window IDs in their missing-window MCP error, either
// as {"status":"error","windows":[...]} or as text ending in
// "available IDs: [1, 2]". Collect those IDs (empty = some other error).
vector<int64_t> windowIdsFromError(const ToolReply& r) {
    vector<int64_t> ids;
    if (r.out && r.out->is_object() && r.out->contains("windows") && (*r.out)["windows"].is_array()) {
        for (auto& v : (*r.out)["windows"]) {
            if (!v.is_number_integer()) continue;
            if (v.is_number_unsigned() && v.get<uint64_t>() > (uint64_t)numeric_limits<int64_t>::max()) continue;
            ids.push_back(v.get<int64_t>());
        }
        return ids;
    }
    size_t at = r.text.find("IDs: [");
    if (at == string::npos) return ids;
    for (size_t i = at + 6; i < r.text.size() && r.text[i] != ']'; ++i) {
        if (!isdigit((unsigned char)r.text[i])) continue;
        int64_t v = 0;
        bool overflow = false;
        while (i < r.text.size() && isdigit((unsigned char)r.text[i])) {
            int digit = r.text[i++] - '0';
            if (v > (numeric_limits<int64_t>::max() - digit) / 10) overflow = true;
            else if (!overflow) v = v * 10 + digit;
        }
        if (!overflow) ids.push_back(v);
        --i;
    }
    return ids;
}

// App discovery is shared by the poll, live view and command threads.
struct AppTools {
    mutex mtx;
    uint64_t launch = 0;
    optional<appreply::ToolSet> tools;
    int listWindows = -1;
    vector<int64_t> windows;
    chrono::steady_clock::time_point windowsAt{};

    void syncLaunch() {   // mtx held
        uint64_t now = g_appLaunch;
        if (launch == now) return;
        launch = now;
        tools.reset();
        listWindows = -1;
        windows.clear();
        windowsAt = {};
    }
};
AppTools& appTools() {
    static AppTools c;
    return c;
}

void logReplyProblems(const appreply::Problems& problems) {
    static mutex mtx;
    static uint64_t launch = 0;
    static set<string> seen;
    lock_guard<mutex> lock(mtx);
    uint64_t now = g_appLaunch;
    if (launch != now) { launch = now; seen.clear(); }
    for (const auto& problem : problems) {
        if (seen.insert(problem).second)
            logWarning("anchorbolt") << "the app's reply is malformed, ignoring it: " << problem;
    }
}

// The window we talk to in a multi-window app, shared by every MCP caller
// (supervision loop, live view, command channel). 0 = none picked yet, i.e.
// single-window behavior: no `window` argument is ever added.
struct WindowChoice {
    mutex mtx;
    uint64_t launch = 0;
    int64_t id = 0;
    set<string> tools;       // tools that needed `window` and worked with it
    set<string> noWindow;    // tools that keep listing windows even with one (no `window` arg)
    map<string, chrono::steady_clock::time_point> lastWarn;

    void syncLaunch() {   // mtx held
        uint64_t now = g_appLaunch;
        if (launch == now) return;
        launch = now;
        id = 0;
        tools.clear();
        noWindow.clear();
        lastWarn.clear();
    }
};
WindowChoice& windowChoice() {
    static WindowChoice c;
    return c;
}

// True at most once per 10 s per tool: a failing call can run at live-view rate.
bool windowWarnDue(WindowChoice& wc, const string& name) {
    lock_guard<mutex> lock(wc.mtx);
    wc.syncLaunch();
    auto now = chrono::steady_clock::now();
    auto it = wc.lastWarn.find(name);
    if (it != wc.lastWarn.end() && now - it->second < chrono::seconds(10)) return false;
    wc.lastWarn[name] = now;
    return true;
}

// JSON-RPC tools/call against the app's local MCP endpoint.
// nullopt = transport failure or malformed reply (both count as a miss).
// Retry window-related errors using tc_list_windows (cached for 1 s), or
// the error's IDs when unavailable. A missing remembered window is cleared;
// with one window left, retry without `window`. Otherwise remember successful
// choices and warn only on a change. A caller's own `window` always wins.
// beforeRetry runs before every call after the first; false returns the first
// reply (live capture must take a fresh slot).
optional<Json> callTool(httplib::Client& cli, const string& name,
                        const Json& arguments = Json::object(),
                        const function<bool()>& beforeRetry = {},
                        bool* toolError = nullptr, string* errorText = nullptr) {
    auto finish = [&](ToolReply& reply) {
        if (toolError) *toolError = reply.isError;
        if (errorText) *errorText = reply.text;
        return std::move(reply.out);
    };
    auto& wc = windowChoice();
    Json args = arguments;
    bool injected = false, known = false;
    uint64_t launch;
    int64_t remembered = 0;
    {
        lock_guard<mutex> lock(wc.mtx);
        wc.syncLaunch();
        launch = wc.launch;
        remembered = wc.id;
        known = wc.noWindow.count(name) > 0;
        if (wc.id != 0 && wc.tools.count(name) && args.is_object() && !args.contains("window")) {
            args["window"] = wc.id;
            injected = true;
        }
    }
    ToolReply r = callToolOnce(cli, name, args);
    if (g_appLaunch != launch) return finish(r);
    if (!r.isError) {
        if (known) {
            lock_guard<mutex> lock(wc.mtx);
            wc.syncLaunch();
            if (wc.launch == launch) wc.noWindow.erase(name);  // works again
        }
        return finish(r);
    }
    if (args.is_object() && args.contains("window") && !injected) return finish(r);
    if (!args.is_object()) return finish(r);
    auto errIds = windowIdsFromError(r);
    const char window[] = "window";
    bool aboutWindow = !errIds.empty() ||
        search(r.text.begin(), r.text.end(), window, window + 6, [](unsigned char c, char lower) {
            return (c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c) == lower;
        }) != r.text.end();
    if (!aboutWindow && !injected) return finish(r);
    vector<int64_t> ids;
    bool fromList = false, usable = false, cached = false;
    auto& at = appTools();
    {
        lock_guard<mutex> lock(at.mtx);
        at.syncLaunch();
        if (at.launch != launch) return finish(r);
        usable = at.listWindows != 0 && (!at.tools || at.tools->listWindows);
        if (usable && at.tools && !at.tools->windowTools.count(name)) return finish(r);
        cached = usable && at.windowsAt != chrono::steady_clock::time_point{} &&
                 chrono::steady_clock::now() - at.windowsAt < chrono::seconds(1);
        if (cached) ids = at.windows;
    }
    if (usable) {
        if (cached) fromList = true;
        else {
            if (beforeRetry && !beforeRetry()) return finish(r);
            ToolReply windows = callToolOnce(cli, "tc_list_windows", Json::object());
            if (windows.answered) {
                bool normal = windows.hasResult && !windows.isError;
                if (normal) {
                    if (windows.out) ids = appreply::readWindowList(*windows.out);
                    fromList = true;
                }
                lock_guard<mutex> lock(at.mtx);
                at.syncLaunch();
                if (at.launch == launch) {
                    at.listWindows = normal ? 1 : 0;
                    if (normal) {
                        at.windows = ids;
                        at.windowsAt = chrono::steady_clock::now();
                    }
                }
            }
        }
    }
    if (g_appLaunch != launch) return finish(r);
    if (!fromList) ids = std::move(errIds);
    if (injected) {
        if (find(ids.begin(), ids.end(), remembered) != ids.end()) return finish(r);
        if (fromList || !ids.empty()) {
            {
                lock_guard<mutex> lock(wc.mtx);
                if (wc.launch == launch && wc.id == remembered) {
                    wc.id = 0;
                    wc.tools.clear();
                    logWarning("anchorbolt") << "multi-window app: window " << remembered
                                             << " is gone; choosing again";
                }
            }
            remembered = 0;
            args.erase("window");
        }
    }
    if (ids.empty()) return finish(r);

    string list;
    for (int64_t v : ids) list += (list.empty() ? "" : ", ") + to_string(v);
    if (!fromList && known) {
        if (windowWarnDue(wc, name)) {
            logWarning("anchorbolt") << "multi-window app (windows " << list << "): " << name
                                     << " takes no window argument and cannot be used";
        }
        return finish(r);
    }

    if (ids.size() == 1) {
        if (!injected) return finish(r);
        if (beforeRetry && !beforeRetry()) return finish(r);
        ToolReply retry = callToolOnce(cli, name, args);
        return finish(retry);
    }
    int64_t pick = ids.front();
    if (remembered != 0 && find(ids.begin(), ids.end(), remembered) != ids.end()) pick = remembered;
    args["window"] = pick;
    if (beforeRetry && !beforeRetry()) return finish(r);
    ToolReply retry = callToolOnce(cli, name, args);
    if (retry.isError || !retry.hasResult) {
        // Only the compatibility fallback interprets another window-list
        // error as a tool that takes no `window` argument.
        bool noArg = !fromList && !windowIdsFromError(retry).empty();
        {
            lock_guard<mutex> lock(wc.mtx);
            wc.syncLaunch();
            if (wc.launch != launch) return finish(retry);
            wc.tools.erase(name);
            if (noArg) wc.noWindow.insert(name);
        }
        if (windowWarnDue(wc, name)) {
            logWarning("anchorbolt") << "multi-window app (windows " << list << "): " << name
                                     << (noArg ? " takes no window argument and cannot be used"
                                               : " failed with window " + to_string(pick));
        }
        return finish(retry);
    }
    bool changed;
    {
        lock_guard<mutex> lock(wc.mtx);
        wc.syncLaunch();
        if (wc.launch != launch) return finish(retry);
        changed = wc.id != pick;
        wc.id = pick;
        wc.tools.insert(name);
    }
    if (changed) {
        logWarning("anchorbolt") << "multi-window app (windows " << list << "): " << name
                                 << " needs a window; using window " << pick
                                 << (pick == ids.front() ? " (first listed)" : " (as before)");
    }
    return finish(retry);
}

// App tools that read pixels (screen, Fbos, status images) or write captures
// to disk. With --no-screenshots the command channel refuses these by name
// BEFORE calling the app, so the app never reads its screen for us. Metadata
// tools (tc_list_images, tc_list_fbos, tc_get_status) stay allowed, and so
// does tc_stop_recording (stopping is always fine).
bool isImageTool(const string& name) {
    static const set<string> kImageTools = {
        "tc_get_screenshot",    // screen as PNG/JPEG
        "tc_save_screenshot",   // screen to a file
        "tc_get_status_image",  // app-registered status images
        "tc_get_stencil",       // Fbo stencil as PNG
        "tc_analyze_image",     // pixel values (pixel/grid/line ops), optional capture file
        "tc_start_recording",   // screen to a video file
    };
    return kImageTools.count(name) > 0;
}

const char* const kNoScreenshotsError =
    "this app does not send screenshots (--no-screenshots at the venue)";

// Decode standard base64 (tc_get_screenshot ships its images this way; core has
// toBase64 but no decoder yet). Skips padding and whitespace. Four characters
// at a time through a table while they are all in the alphabet (the whole
// image, in practice), then one at a time for the rest. Out: string or
// vector<unsigned char>.
template <class Out>
Out b64decodeAs(const string& s) {
    const auto& tab = b64Table();
    const unsigned char* p = (const unsigned char*)s.data();
    const size_t n = s.size();
    Out out(n / 4 * 3 + 3, 0);
    unsigned char* o = (unsigned char*)out.data();
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        int a = tab[p[i]], b = tab[p[i + 1]], c = tab[p[i + 2]], d = tab[p[i + 3]];
        if ((a | b | c | d) < 0) break;
        unsigned v = (unsigned)a << 18 | (unsigned)b << 12 | (unsigned)c << 6 | (unsigned)d;
        o[0] = (unsigned char)(v >> 16);
        o[1] = (unsigned char)(v >> 8);
        o[2] = (unsigned char)v;
        o += 3;
    }
    unsigned buf = 0;
    int bits = 0;
    for (; i < n; ++i) {
        int v = tab[p[i]];
        if (v < 0) continue;
        buf = (buf << 6 | (unsigned)v) & 0xFFFFFF;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            *o++ = (unsigned char)(buf >> bits);
        }
    }
    out.resize(o - (unsigned char*)out.data());
    return out;
}
vector<unsigned char> b64decode(const string& s) { return b64decodeAs<vector<unsigned char>>(s); }

// nlohmann::json::dump() THROWS on invalid UTF-8 (type_error.316), and log
// lines are not under our control: a localized MSVC streams CP932 build
// output into the supervisor log during a remote update, which crashed the
// whole supervisor (uncaught -> std::terminate, 0xC0000409) when LogShipper
// shipped those lines — and kept crashing on every rerun until the
// "poisoned" file aged out. Every OUTBOUND dump goes through this: invalid
// sequences become U+FFFD instead of a crash. (Found on a JP-locale Windows
// box; clang emits UTF-8 so mac/linux never hit it.)
string dumpSafe(const Json& j) {
    return j.dump(-1, ' ', false, Json::error_handler_t::replace);
}

// Machine-wide memory, the OS's view. Rides every heartbeat and gets
// snapshotted into the event log on failures — so an operator can tell
// "our app leaked" from "something else ate the machine" (OOM exoneration).
struct MachineMem {
    int64_t totalBytes = 0;
    int64_t availBytes = 0;
};

MachineMem machineMem() {
    MachineMem m;
#if defined(_WIN32)
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        m.totalBytes = (int64_t)ms.ullTotalPhys;
        m.availBytes = (int64_t)ms.ullAvailPhys;
    }
#elif defined(__APPLE__)
    int64_t total = 0;
    size_t len = sizeof(total);
    if (sysctlbyname("hw.memsize", &total, &len, nullptr, 0) == 0) m.totalBytes = total;
    vm_size_t pageSize = 0;
    host_page_size(mach_host_self(), &pageSize);
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64,
                          (host_info64_t)&vm, &count) == KERN_SUCCESS) {
        m.availBytes = (int64_t)(vm.free_count + vm.inactive_count) * (int64_t)pageSize;
    }
#elif !defined(_WIN32)
    ifstream in("/proc/meminfo");
    string line;
    while (getline(in, line)) {
        long kb = 0;
        if (sscanf(line.c_str(), "MemTotal: %ld", &kb) == 1) m.totalBytes = (int64_t)kb * 1024;
        else if (sscanf(line.c_str(), "MemAvailable: %ld", &kb) == 1) m.availBytes = (int64_t)kb * 1024;
    }
#endif
    return m;
}

string fmtMB(int64_t bytes) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%.0fMB", bytes / 1048576.0);
    return buf;
}

// Local time formatted with strftime. Used instead of getTimestampString,
// which goes through std::localtime (one static buffer shared by every
// thread) on POSIX: the loop, sender, command channel and update threads all
// stamp log lines and pick daily file names.
string localStamp(const char* fmt) {
    time_t t = time(nullptr);
    tm lt{};
#ifdef _WIN32
    localtime_s(&lt, &t);
#else
    localtime_r(&t, &lt);
#endif
    char buf[64];
    size_t n = strftime(buf, sizeof(buf), fmt, &lt);
    return string(buf, n);
}

// Supervisor event log: one line per lifecycle event. This is what you read
// the morning after — when/why restarts happened, with the machine's memory
// state at each failure. Where the line goes is the venue store's business
// (VenueStore below): a daily file next to the app logs, or memory with
// --no-disk. Called from the loop, sender, command channel and update threads.
void storeEventLine(const string& msg);   // defined with the stores
void eventLog(const string& msg) { storeEventLine(msg); }

// Why the fleet server does not take this venue at all, from a reply on a
// venue endpoint (Proto.h): a version mismatch (only by its error code), or
// a 404, which means the server has no /api/v (an older AnchorBolt, or not a
// fleet server). "" = neither.
string venueRefusal(int status, const Json& reply) {
    if (jsafe::str(reply, "error") == proto::kErrVersionMismatch) {
        string m = jsafe::str(reply, "message");
        return m.empty() ? string("AnchorBolt version mismatch") : m;
    }
    if (status == 404) return proto::kNoVenueApi;
    return "";
}

// A reply's error code and message for the log ("" when it has none).
string replyError(const Json& reply, const string& body) {
    string code = jsafe::str(reply, "error"), msg = jsafe::str(reply, "message");
    if (code.empty() && msg.empty()) {
        string t = body.substr(0, min<size_t>(body.size(), 200));
        while (!t.empty() && isspace((unsigned char)t.back())) t.pop_back();
        return t;
    }
    return code + (msg.empty() ? "" : ": " + msg);
}

// The fleet server refuses this venue (venueRefusal): said once, in the log
// and the event log, whichever channel hits it first (records, logs,
// control, live frames). Supervision goes on; records and logs stay queued
// here and are retried slowly. A request that goes through again clears it
// (noteServerTakesUs).
atomic<bool> g_mismatchSaid{false};

void noteVersionMismatch(const string& channel, int status, const string& why) {
    if (g_mismatchSaid.exchange(true)) return;
    // A version_mismatch message names both versions already.
    string own = why == proto::kNoVenueApi
                     ? " (this venue runs AnchorBolt " + proto::venueVersion() + ", protocol " +
                           to_string(proto::kProto) + ")."
                     : (!why.empty() && why.back() == '.' ? "" : ".");
    string msg = "[server] the fleet server does not take this venue (" + channel + ", HTTP " +
                 to_string(status) + "): " + why + own + " Records and logs stay queued here and are "
                 "retried every 60 s; the app is supervised as usual";
    logError("anchorbolt") << msg;
    eventLog(msg);
}

void noteServerTakesUs() {
    if (!g_mismatchSaid.exchange(false)) return;
    string msg = "[server] the fleet server takes this venue's version now";
    logNotice("anchorbolt") << msg;
    eventLog(msg);
}

string machineMemNote() {
    MachineMem m = machineMem();
    return "machine mem avail " + fmtMB(m.availBytes) + " / " + fmtMB(m.totalBytes);
}

// --- remote update -------------------------------------------------------------
// Dashboard-triggered deploy: run a pipeline (default git pull -> trusscli
// update -> trusscli build --release --yes) in the project directory WHILE the old binary
// keeps running, and restart onto the new binary only if every step succeeds
// — a failed build never takes the installation down. The previous binary is
// kept as <binary>.prev; if the new one doesn't prove itself on its first
// run, the supervision loop rolls back automatically.

#ifdef _WIN32
#define popen _popen
#define pclose _pclose
#endif

// Quote a path for the shell popen() runs commands in: cmd.exe wants double
// quotes, /bin/sh gets the bulletproof single-quote form.
string quotePath(const string& s) {
#ifdef _WIN32
    return "\"" + s + "\"";
#else
    string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
#endif
}

// Current commit of the project (short hash), for the fleet dashboard —
// "which app runs which version" at a glance. Empty if not a git checkout.
string gitHash(const string& projectDir) {
    if (projectDir.empty()) return "";
#ifdef _WIN32
    string cmd = "git -C " + quotePath(projectDir) + " rev-parse --short HEAD 2>nul";
#else
    string cmd = "git -C " + quotePath(projectDir) + " rev-parse --short HEAD 2>/dev/null";
#endif
    FILE* f = popen(cmd.c_str(), "r");
    if (!f) return "";
    char buf[64] = {};
    string out;
    if (fgets(buf, sizeof(buf), f)) out = buf;
    pclose(f);
    while (!out.empty() && isspace((unsigned char)out.back())) out.pop_back();
    return out;
}

// The directory git/trusscli operate in: the ancestor above bin/ (trusscli
// project layout), falling back to the app's working directory.
string deriveProjectDir(const fs::path& runPath, const string& cwd) {
    for (fs::path p = runPath.parent_path(); !p.empty() && p != p.root_path();
         p = p.parent_path()) {
        if (p.filename() == "bin") return p.parent_path().string();
    }
    return cwd;
}

// A pipeline that failed remembers the commit it failed AT: a retry on the
// same commit must not be short-circuited by the "already up to date" skip,
// or a transient build failure (disk full etc.) could never be retried.
// Single writer: only one update thread runs at a time (g_updateRunning).
string g_updateFailedAt;

// Runs detached: pipeline output streams into the supervisor event log line
// by line (prefixed "[update]"), which the log push forwards live — the
// dashboard's log panel doubles as the build console.
void startUpdateJob(const StartOptions& opt) {
    if (g_updateRunning.exchange(true)) return;
    thread([opt]() {
#ifdef _WIN32
        _putenv_s("GIT_TERMINAL_PROMPT", "0");  // never hang on a credential prompt
#else
        setenv("GIT_TERMINAL_PROMPT", "0", 1);  // never hang on a credential prompt
#endif
        eventLog("[update] started (" + to_string(opt.updateCmds.size()) +
                         " steps in " + opt.projectDir + ")");
        string gitBefore = gitHash(opt.projectDir);
        // Keep the running binary for rollback BEFORE the build replaces it.
        fs::path prev = opt.runPath + ".prev";
        error_code ec;
#ifdef _WIN32
        // Windows write-locks a running exe but allows RENAME: moving the
        // live binary aside both frees the path for the linker and doubles
        // as the rollback backup. The running process keeps its image.
        fs::remove(prev, ec);
        ec.clear();
        fs::rename(opt.runPath, prev, ec);
        // Any exit below that leaves no new binary at runPath must put the
        // live one back, or the next (re)spawn finds nothing to launch.
        auto restoreIfMissing = [&]() {
            error_code e2;
            if (!fs::exists(opt.runPath, e2)) fs::rename(prev, opt.runPath, e2);
        };
#else
        fs::copy_file(opt.runPath, prev, fs::copy_options::overwrite_existing, ec);
        auto restoreIfMissing = []() {};
#endif
        if (ec) eventLog("[update] warning: binary backup failed: " + ec.message());

        bool ok = true;
        for (size_t i = 0; i < opt.updateCmds.size(); ++i) {
            const string& cmd = opt.updateCmds[i];
            eventLog("[update] $ " + cmd);
#ifdef _WIN32
            string full = "cd /d " + quotePath(opt.projectDir) + " && (" + cmd + ") 2>&1";
#else
            string full = "cd " + quotePath(opt.projectDir) + " && (" + cmd + ") 2>&1";
#endif
            FILE* f = popen(full.c_str(), "r");
            if (!f) {
                eventLog("[update] FAILED to launch: " + cmd);
                ok = false;
                break;
            }
            char buf[4096];
            while (fgets(buf, sizeof(buf), f)) {
                string line(buf);
                while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
                    line.pop_back();
                if (!line.empty()) eventLog("[update] " + line);
            }
            int st = pclose(f);
#ifdef _WIN32
            int code = st;
#else
            int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
#endif
            if (code != 0) {
                string fmsg = "update FAILED (exit " + to_string(code) + "): " + cmd +
                              " - app keeps running on the old binary";
                eventLog("[update] " + fmsg);
                if (auto n = g_notifier) n->notify("update", fmsg);
                ok = false;
                break;
            }
            // Smart skip, DEFAULT pipeline only (there step 1 IS the pull; a
            // custom pipeline makes no such promise, so it always runs fully
            // and restarts): if the pull brought nothing new, stop here —
            // no regeneration, no rebuild, no restart. Pressing Update "just
            // in case" costs seconds and touches nothing.
            if (i == 0 && !opt.updateCustom) {
                string gitAfter = gitHash(opt.projectDir);
                if (!gitAfter.empty() && gitAfter == gitBefore && gitAfter != g_updateFailedAt) {
                    eventLog("[update] already up to date (" + gitAfter +
                                     "); nothing to do, app keeps running");
                    restoreIfMissing();
                    g_updateRunning = false;
                    return;
                }
            }
        }
        if (ok) {
            error_code e2;
            if (!fs::exists(opt.runPath, e2)) {
                // A "successful" pipeline that produced no binary (custom
                // pipeline oddity): nothing to restart onto.
                eventLog("[update] pipeline produced no binary at " + opt.runPath +
                                 "; app keeps running");
                restoreIfMissing();
                ok = false;
            }
        }
        if (ok) {
            g_updateFailedAt.clear();
            eventLog("[update] pipeline succeeded; restarting onto the new binary");
            g_updateVerify = true;
            g_restartRequested = true;
        } else {
            g_updateFailedAt = gitHash(opt.projectDir);
            restoreIfMissing();
        }
        g_updateRunning = false;
    }).detach();
}

// --- log shipping (delivery cursor) ------------------------------------------
// The local daily log files ARE the offline spool (with --no-disk: in-memory
// log files, see MemoryStore). A persisted cursor marks
// how far the server has CONFIRMED receipt; it advances only on a 200, so
// lines produced while the server was unreachable ship on reconnect — even
// across anchorbolt or machine restarts. Semantics: at-least-once. The batch
// in flight is frozen (a retry resends it byte-identical) and the server
// dedups by (file, end offset), so a lost ack costs a duplicate, never a gap.
//
// Each batch also names the position it continues from ("prev" = the
// server's position as we last saw it). A server that holds a different
// position answers 409 with its own, and the cursor moves there — back after
// the server lost data (restored from an older copy), forward after our
// cursor lagged (it is saved lazily) or was lost.

struct LogBatch {
    string file;                 // daily file name, e.g. "app-2026-07-16.log"
    int64_t start = 0, end = 0;  // byte range covered: [start, end)
    vector<string> lines;
};

using LogPos = pair<string, int64_t>;  // (daily file name, end offset)

// What a log POST came back with, reduced to what the shipper acts on.
struct LogReply {
    enum Kind {
        Accepted,   // 200: the batch is stored (or was already)
        Moved,      // 409 + pos: the server holds a different position
        Mismatch,   // version_mismatch, or 404 (no /api/v): keep the batch
        Refused,    // 401/403: credentials; keep the batch, retry slowly
        Rejected,   // 400 (not a mismatch) / 415 / an unexpected 200: keep the batch, retry slowly
        TooLarge,   // 413: too big as sent; split it and retry
        Retry,      // network error, 5xx (507 = server could not store), 429, other
    } kind = Retry;
    int status = 0;
    optional<LogPos> pos;   // the server's position
    string code;            // the reply's error code ("" = none)
    string text;            // why (Mismatch), or the error for the log (Rejected, TooLarge)
    size_t sent = 0;        // bytes of the request body
};

// Venue wall clock in unix milliseconds (record times, send times).
int64_t unixMs() {
    return chrono::duration_cast<chrono::milliseconds>(
        chrono::system_clock::now().time_since_epoch()).count();
}

// What a record request came back with (Records.h).
struct RecReply {
    enum Kind {
        Stored,     // 200: the server holds the request's records
        Partial,    // 507: it could not store all of them; the rest go again
        Mismatch,   // version_mismatch, or 404 (no /api/v)
        Refused,    // 401/403: credentials; keep everything, retry slowly
        Rejected,   // 400/415, an unexpected 200: the server will not take this request as sent
        TooLarge,   // 413: too big as sent; fewer records next time
        Retry,      // network error, 5xx, 429, other
    } kind = Retry;
    int status = 0;
    optional<string> spool;       // the server's view (Stored / Partial)
    uint64_t seq = 0;
    records::RangeSet ahead;
    vector<uint64_t> refused;
    string text;                  // why (Mismatch), or the error for the log
    size_t sent = 0;              // bytes of the request body
};

// One record as the spool holds it (Records.h).
struct SpoolRec {
    uint64_t seq = 0;
    int64_t  at = 0;
    string   kind;   // heartbeat | event | thumb | image | remote-desktop
    string   name;   // image name
    string   line;   // the record as spooled (one JSON object)
    int64_t  bytes = 0;   // thumb / image: the JPEG's size (0 = gone)
};

// One record as it goes in a records request (Frames.h): its header JSON
// and its body.
struct OutRec {
    string header;
    string body;
};

// Best-effort push to the fleet server. Failures never affect supervision;
// reachability changes are logged once, not per attempt. Lives on the
// PushSender thread only (no locking of its own).
class ServerPush {
public:
    ServerPush(const string& url, const string& appId, const string& token)
        : appId_(appId) {
        // tcxCurl (libcurl + native TLS) so the push works over an https tunnel;
        // httplib here is built without OpenSSL and rejects https:// outright.
        cli_.setBaseUrl(url);
        // 10s (was 2s): a Cloudflare tunnel / TLS handshake occasionally spikes
        // past 2s and the heartbeat timed out; enough consecutive timeouts
        // starved the server past its offline threshold (serve --offline-after,
        // 60s by default) and it fired a false 'offline' notification. 10s
        // stays well under that, so a genuinely dead endpoint is still
        // detected quickly.
        cli_.setTimeout(kTimeoutSec);
        if (!token.empty()) cli_.setBearerToken(token);
    }

    static constexpr long kTimeoutSec = 10;

    // Per-request timeout for the following requests (the exit drain shortens it).
    void setTimeout(long sec) { cli_.setTimeout(sec); }

    // Records as one framed request (Records.h): the batch header, then one
    // item per record. JSON records and images go together.
    RecReply records(const string& spool, uint64_t from, const vector<OutRec>& recs) {
        string body;
        frames::append(body, dumpSafe(Json{{"proto", proto::kProto}, {"version", proto::venueVersion()},
                                           {"spool", spool}, {"from", from}, {"sentAt", unixMs()}}));
        for (auto& r : recs) frames::append(body, r.header, r.body);
        RecReply rr = reply(cli_.request("POST", string(proto::kPrefix) + appId_ + "/records", body,
                                         frames::kContentType),
                            "records");
        rr.sent = body.size();
        return rr;
    }

    // src is "app" (the app's TRUSSC_LOG_FILE) or "sup" (supervisor events).
    // prev: the server position this batch continues from (nullopt = none
    // known); reset: ask the server to accept it regardless (see LogShipper).
    LogReply logs(const string& src, const LogBatch& b, const optional<LogPos>& prev, bool reset) {
        Json body = {{"proto", proto::kProto}, {"version", proto::venueVersion()},
                     {"src", src}, {"file", b.file}, {"end", b.end}, {"lines", b.lines},
                     {"prev", prev ? Json{{"file", prev->first}, {"end", prev->second}} : Json()}};
        if (reset) body["reset"] = true;
        const string data = dumpSafe(body);
        auto res = cli_.request("POST", string(proto::kPrefix) + appId_ + "/log", data, "application/json");
        LogReply r;
        r.status = res.statusCode;
        r.sent = data.size();
        // Any answer from the server itself means it is reachable; 5xx may
        // come from a proxy in front of a dead server.
        report(r.status >= 200 && r.status < 500,
               r.status >= 500 ? "log: HTTP " + to_string(r.status) : string("log"));
        // The reply is JSON (Proto.h): {ok, proto, pos} or an error.
        Json j = Json::parse(res.body, nullptr, false);
        const Json& pj = jsafe::object(j, "pos");
        if (!jsafe::str(pj, "file").empty())
            r.pos = LogPos{jsafe::str(pj, "file"), jsafe::i64(pj, "end")};
        r.code = jsafe::str(j, "error");
        string why = venueRefusal(r.status, j);
        if (r.status == 200 && jsafe::boolean(j, "ok") && j.contains("proto") &&
            jsafe::i64(j, "proto", -1) == proto::kProto)  r.kind = LogReply::Accepted;
        else if (!why.empty())                           r.kind = LogReply::Mismatch;
        else if (r.code == proto::kErrLogMoved && r.pos) r.kind = LogReply::Moved;
        else if (r.status == 401 || r.status == 403)     r.kind = LogReply::Refused;
        else if (r.status == 413)                        r.kind = LogReply::TooLarge;
        else if (r.status == 400 || r.status == 415 || r.status == 200)
                                                         r.kind = LogReply::Rejected;
        else                                             r.kind = LogReply::Retry;
        if (r.kind == LogReply::Mismatch) r.text = why;
        if (r.kind == LogReply::Rejected || r.kind == LogReply::TooLarge) r.text = replyError(j, res.body);
        return r;
    }

private:
    RecReply reply(const tcx::curl::HttpResponse& res, const char* what) {
        RecReply r;
        r.status = res.statusCode;
        report(r.status >= 200 && r.status < 500,
               r.status >= 500 ? string(what) + ": HTTP " + to_string(r.status) : string(what));
        Json j = Json::parse(res.body, nullptr, false);
        if ((r.status == 200 || r.status == 507) && j.contains("proto") &&
            jsafe::i64(j, "proto", -1) == proto::kProto &&
            !jsafe::str(j, "spool").empty()) {
            r.spool = jsafe::str(j, "spool");
            r.seq = jsafe::u64(j, "seq");
            r.ahead = records::RangeSet::fromJson(j.contains("ahead") ? j["ahead"] : Json());
            for (auto& v : jsafe::array(j, "refused"))
                if (v.is_number_unsigned()) r.refused.push_back(v.get<uint64_t>());
        }
        string why = venueRefusal(r.status, j);
        if (r.status == 200 && r.spool)                r.kind = RecReply::Stored;
        else if (r.status == 507 && r.spool)           r.kind = RecReply::Partial;
        else if (!why.empty())                         r.kind = RecReply::Mismatch;
        else if (r.status == 401 || r.status == 403)   r.kind = RecReply::Refused;
        else if (r.status == 413)                      r.kind = RecReply::TooLarge;
        else if (r.status == 400 || r.status == 415 || r.status == 200)
                                                       r.kind = RecReply::Rejected;
        else                                           r.kind = RecReply::Retry;
        if (r.kind == RecReply::Mismatch) r.text = why;
        if (r.kind == RecReply::Rejected || r.kind == RecReply::TooLarge) r.text = replyError(j, res.body);
        return r;
    }

    void report(bool success, const string& what) {
        if (success && !reachable_) {
            reachable_ = true;
            logNotice("anchorbolt") << "fleet server reachable again";
        } else if (!success && reachable_) {
            reachable_ = false;
            logWarning("anchorbolt") << "fleet server unreachable (" << what << " failed)";
        }
    }

    tcx::curl::HttpClient cli_;
    string appId_;
    bool reachable_ = true;  // assume up so the first failure logs
};

// A random spool identity (16 hex digits).
string randomId() {
    return osrandom::hex(8);
}

// Venue unix ms as local "YYYY-MM-DD HH:MM", for log lines.
string stampMs(int64_t ms) {
    time_t t = (time_t)(ms / 1000);
    tm lt{};
#ifdef _WIN32
    localtime_s(&lt, &t);
#else
    localtime_r(&t, &lt);
#endif
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &lt);
    return buf;
}

// --- venue store ---------------------------------------------------------------
// Where `start` keeps what it has not delivered yet: the supervisor event log,
// the app's log, the log push cursor and the record spool. Two backends:
//   DiskStore   (default)    daily log files, push-cursor.json and spool/ in
//                            the log dir; survives restarts and power cuts
//   MemoryStore (--no-disk)  everything in memory under one byte budget,
//                            oldest dropped first; nothing written to disk,
//                            lost on power-off
// The log shippers and the record sender only see these interfaces.

// Packs spooled records into one records request (Records.h): at most
// maxRecs records, records::kMaxJsonBytes of JSON records and
// records::kMaxRequestBytes in all. The first record always goes, so one
// image of any size the spool takes fits on its own.
struct BatchPacker {
    explicit BatchPacker(size_t max) : maxRecs(max) {}
    static bool isImage(const SpoolRec& r) { return r.kind == "thumb" || r.kind == "image"; }
    // False = full (r was not taken).
    bool take(const SpoolRec& r) {
        const bool img = isImage(r);
        const size_t n = r.line.size() + (img ? (size_t)max<int64_t>(0, r.bytes) : 0);
        if (!out.empty()) {
            if (out.size() >= maxRecs) return false;
            if (!img && json + r.line.size() > records::kMaxJsonBytes) return false;
            if (total + n > records::kMaxRequestBytes) return false;
        }
        if (!img) json += r.line.size();
        total += n;
        out.push_back(r);
        return true;
    }
    size_t maxRecs;
    size_t json = 0, total = 0;
    vector<SpoolRec> out;
};

// The record spool as the sender uses it. Thread-safe.
class RecordStore {
public:
    virtual ~RecordStore() = default;
    // Any thread: a new record (JSON data, or a JPEG for thumb/image).
    // atMs preserves an event's original time; 0 uses the current time.
    virtual void add(const string& kind, Json data, int64_t atMs = 0) = 0;
    virtual void addImage(const string& kind, const string& name,
                          const vector<unsigned char>& jpg) = 0;
    virtual string id() const = 0;
    virtual uint64_t lastSeq() const = 0;
    // The oldest record still here (the server settles everything below it).
    virtual uint64_t from() const = 0;
    // The position the server confirmed, as saved last time (0 = none).
    virtual uint64_t savedAcked() const = 0;
    // The newest records the server does not hold yet (live first), at most
    // maxRecs of them (BatchPacker).
    virtual vector<SpoolRec> live(const records::RangeSet& done, size_t maxRecs) = 0;
    // The oldest records the server does not hold yet (BatchPacker).
    virtual vector<SpoolRec> backlog(const records::RangeSet& done, size_t maxRecs) = 0;
    // The JPEG of a thumb/image record (false = gone).
    virtual bool blob(uint64_t seq, string& out) = 0;
    // The server holds every record up to `acked`.
    virtual void settle(uint64_t acked) = 0;
    // Apply the caps (age, size) and report what was dropped unsent; `done`
    // is what the server holds (its seq ranges), so those are not counted.
    virtual void enforceCap(const records::RangeSet& done) = 0;
    // A new identity: the server starts a fresh sequence for it.
    virtual void newId() = 0;
    // Persist the server's confirmed position (lazily).
    virtual bool save(uint64_t acked) = 0;
    // Before a reboot: make everything recorded so far durable.
    virtual void syncAll() = 0;
    // After all producers and the sender stop: persist the exact next seq.
    virtual void closeClean() = 0;
};

// Byte range [base, end) of one log "file" that is still here.
struct LogSpan {
    int64_t base = 0, end = 0;
};

class VenueStore {
public:
    virtual ~VenueStore() = default;

    // For the startup line: where logs are kept.
    virtual string describe() const = 0;

    // One supervisor event line (no timestamp; the store adds it). Any thread.
    virtual void eventLine(const string& msg) = 0;

    // Called at each app spawn: the TRUSSC_LOG_FILE for this run. "" = the
    // app writes no log file; its console output is captured instead (see
    // capturesAppOutput) or simply inherited.
    virtual string appLogTarget() = 0;
    virtual bool capturesAppOutput() const { return false; }
    // A new app run starts (capturesAppOutput only): its output carries the
    // returned token, so a reader left over from an earlier run is told apart.
    virtual uint64_t beginAppRun() { return 0; }
    // Captured console output of the app (capturesAppOutput only). eof: the
    // run ended; a last line without a newline is completed.
    virtual void appOutput(const char*, size_t, bool /*eof*/, uint64_t /*run*/) {}

    // Log files as the shippers see them, by name ("app-..." / "anchorbolt-...").
    // activeLog: the file being written now for that prefix.
    virtual string activeLog(const string& prefix) = 0;
    virtual vector<string> logNames(const string& prefix) = 0;
    virtual optional<LogSpan> logSpan(const string& name) = 0;
    // Up to `max` bytes of `name` starting at `off`. When the bytes at `off`
    // are gone (dropped since the caller looked), the read starts at the
    // oldest byte still there and `off` is moved to it: span and bytes are
    // taken together, so the returned bytes always start at `off`.
    virtual string readLog(const string& name, int64_t& off, int64_t max) = 0;
    // The server holds `name` up to `end` (the memory store frees it).
    virtual void logDelivered(const string&, int64_t) {}
    // True when the logs begin with this process (nothing kept from before):
    // the shippers then send from the start and ask the server for a reset.
    virtual bool logsStartFresh() const = 0;
    // Delete log files older than keepDays; `protect` maps a prefix to the
    // shipper's cursor file (not yet delivered, kept regardless of age).
    virtual void pruneLogs(int keepDays, const map<string, string>& protect) = 0;

    // The log push cursor (an empty object = none saved).
    virtual Json loadCursor() = 0;
    virtual bool saveCursor(const Json& cursor) = 0;
    virtual string cursorLocation() const = 0;

    // The record spool (created on first use: only a venue with a server has one).
    virtual RecordStore& records() = 0;
};

// The store `start` runs with; set once in cmdStart, never destroyed
// (a detached sender thread may still log at exit).
VenueStore* g_store = nullptr;

void storeEventLine(const string& msg) {
    if (g_store) g_store->eventLine(msg);
}

// One log source (prefix "app-" or "anchorbolt-"): reads complete lines from
// the store's log files in cursor order, rolling across days, and ships them
// via ServerPush. Cursor persistence is the caller's job (lazily, so SD cards
// aren't worn down by a write every cycle). Lives on the PushSender thread.
class LogShipper {
public:
    LogShipper(string src, string prefix) : src_(std::move(src)), prefix_(std::move(prefix)) {}

    // No saved cursor: anchor at the current end of the active file — history
    // from before anchorbolt ever pushed is not uploaded (a server that
    // already holds a position moves us back to it). A saved cursor
    // resumes exactly, including a previous session's unsent tail. A store
    // whose logs begin with this process (--no-disk) sends from the start,
    // and the first batch asks the server for a reset: it continues nothing.
    void init(const Json& saved, VenueStore& store) {
        const string active = store.activeLog(prefix_);
        if (store.logsStartFresh()) {
            file_ = active;
            auto span = store.logSpan(active);
            offset_ = span ? span->base : 0;
            resetNext_ = true;
            dirty_ = true;
        } else if (!jsafe::str(saved, "file").empty()) {
            file_ = jsafe::str(saved, "file");
            offset_ = jsafe::i64(saved, "offset");
            const Json& a = jsafe::object(saved, "acked");
            if (!jsafe::str(a, "file").empty())
                acked_ = LogPos{jsafe::str(a, "file"), jsafe::i64(a, "end")};
            else if (!saved.contains("acked"))   // cursor from an older build
                acked_ = LogPos{file_, offset_};
        } else {
            file_ = active;
            auto span = store.logSpan(active);
            offset_ = span ? span->end : 0;
            dirty_ = true;
        }
    }

    // A new cycle: allow up to kMaxBatchesPerCycle more batches (the pace a
    // big backlog drains at, as before the sender thread).
    void nudge() { budget_ = kMaxBatchesPerCycle; }
    bool pending() const { return budget_ > 0; }

    // Ship ONE pending batch (the sender checks for a heartbeat between
    // batches). Transport failure or a refusal ends this cycle's budget and
    // keeps the batch for the next one.
    void shipOne(ServerPush& push, VenueStore& store) {
        if (budget_ <= 0) return;
        if (chrono::steady_clock::now() < retryAt_) { budget_ = 0; return; }  // refused: slow pace
        const string active = store.activeLog(prefix_);
        if (!inflight_) inflight_ = nextBatch(store, active);
        if (!inflight_) { budget_ = 0; return; }   // drained
        --budget_;
        LogReply r = push.logs(src_, *inflight_, acked_, resetNext_);
        if (r.kind != LogReply::Refused && r.status > 0 && refused_) {
            refused_ = false;
            eventLog("[log] server accepts " + src_ + " log uploads again");
        }
        if (r.kind == LogReply::Accepted && !rejectedSaid_.empty()) {
            rejectedSaid_.clear();
            eventLog("[log] server takes " + src_ + " log batches again");
        }
        switch (r.kind) {
        case LogReply::Accepted:                   // confirmed — advance the cursor
            noteServerTakesUs();
            maxAccepted_ = max(maxAccepted_, r.sent);
            maxLines_ = min(kMaxBatchLines, maxLines_ * 2);   // back up after a 413
            offset_ = inflight_->end;
            acked_ = LogPos{inflight_->file, inflight_->end};
            resetNext_ = false;
            dirty_ = true;
            store.logDelivered(inflight_->file, inflight_->end);
            inflight_.reset();
            break;
        case LogReply::Moved:
            moveTo(store, active, *r.pos);
            break;
        case LogReply::Mismatch:                   // keep the batch; said once (noteVersionMismatch)
            noteVersionMismatch("logs", r.status, r.text);
            retryAt_ = chrono::steady_clock::now() + chrono::seconds(kRefusedRetrySec);
            budget_ = 0;
            break;
        case LogReply::Refused:
            if (!refused_) {
                refused_ = true;
                string msg = "[log] server refused " + src_ + " log upload (HTTP " +
                             to_string(r.status) + "): check the agent token; "
                             "lines stay queued here, retrying every " +
                             to_string(kRefusedRetrySec) + "s";
                logWarning("anchorbolt") << msg;
                eventLog(msg);
            }
            retryAt_ = chrono::steady_clock::now() + chrono::seconds(kRefusedRetrySec);
            budget_ = 0;
            break;
        case LogReply::Rejected:
            reject(r);
            break;
        case LogReply::TooLarge: {
            // 413: the batch cannot go as it is. Halve its line count and
            // build it again from the same offset (nothing of it was stored);
            // the count doubles back with each accepted batch.
            const size_t n = inflight_->lines.size();
            const int64_t bytes = inflight_->end - inflight_->start;
            if (n > 1) {
                maxLines_ = max<size_t>(1, n / 2);
                logNotice("anchorbolt") << "[log] server refused " << src_ << " log batch "
                                        << inflight_->file << " bytes " << inflight_->start << "-"
                                        << inflight_->end << " as too large (HTTP 413, " << n
                                        << " lines, " << bytes << " bytes); sending it as batches of "
                                        << maxLines_ << " lines";
                inflight_.reset();
                break;
            }
            // One line refused on its own. It is dropped only when the server
            // has taken a body from us before and every body it took was
            // smaller than this one: then this line really is too big.
            // Otherwise (nothing taken yet, or it took bodies at least this
            // big) the server or a proxy refuses even small bodies, and
            // dropping would eat every line: keep it, retry slowly.
            if (maxAccepted_ == 0 || r.sent <= maxAccepted_) {
                reject(r);
                break;
            }
            string msg = "[log] server refused a single " + src_ + " log line of " +
                         to_string(bytes) + " bytes as too large (HTTP 413; it took " +
                         to_string(maxAccepted_) + "-byte requests before): " + inflight_->file +
                         " bytes " + to_string(inflight_->start) + "-" + to_string(inflight_->end) +
                         " dropped";
            logWarning("anchorbolt") << msg;
            // Not into the supervisor log when that log is the one dropping
            // lines: each note would be a new line to ship and drop.
            if (src_ != "sup") eventLog(msg);
            offset_ = inflight_->end;
            resetNext_ = true;
            dirty_ = true;
            store.logDelivered(inflight_->file, inflight_->end);
            inflight_.reset();
            retryAt_ = chrono::steady_clock::now() + chrono::seconds(kRefusedRetrySec);
            budget_ = 0;
            break;
        }
        case LogReply::Retry:
            budget_ = 0;                           // retry as-is next cycle
            break;
        }
    }

    Json cursorJson() const {
        return {{"file", file_}, {"offset", offset_},
                {"acked", acked_ ? Json{{"file", acked_->first}, {"end", acked_->second}} : Json()}};
    }
    const string& file() const { return file_; }
    bool dirty() const { return dirty_; }
    void clearDirty() { dirty_ = false; }

private:
    static constexpr int     kMaxBatchesPerCycle = 20;
    static constexpr int64_t kMaxBatchBytes      = 256 * 1024;
    static constexpr size_t  kMaxBatchLines      = 500;
    static constexpr int     kRefusedRetrySec    = 60;

    // The server will not take the batch in flight as sent (400 that is not
    // a mismatch, 415, an unexpected 200, or a 413 on one line it cannot be
    // judged too big): keep it and retry slowly, like records. A 400 can come
    // from a proxy in front of the server; skipping would lose the lines.
    // Said once per distinct reply.
    void reject(const LogReply& r) {
        string said = to_string(r.status) + " " + r.text;
        if (said != rejectedSaid_) {
            rejectedSaid_ = said;
            string why = r.text;
            while (!why.empty() && isspace((unsigned char)why.back())) why.pop_back();
            string hint;
            if (r.status == 415)
                hint = "; the server or a proxy refused the content type application/json";
            else if (r.status == 413)
                hint = "; the server or a proxy refuses even this " + to_string(r.sent) +
                       "-byte request, though it has taken none or ones at least this big from "
                       "us, so the line is not dropped";
            else if (r.code == proto::kErrUnknownLogSrc)
                hint = "; this server does not know log source '" + src_ +
                       "' and will not take these lines until it does (it is a different "
                       "AnchorBolt build?)";
            else if (r.code.empty())
                hint = "; the reply is not the fleet server's (a proxy in front of it?)";
            string msg = "[log] server rejected " + src_ + " log batch " + inflight_->file +
                         " bytes " + to_string(inflight_->start) + "-" + to_string(inflight_->end) +
                         " (HTTP " + to_string(r.status) +
                         (why.empty() ? string(", empty body") : ": " + why) + ")" + hint +
                         "; the lines stay queued here, retrying every " +
                         to_string(kRefusedRetrySec) + "s";
            logWarning("anchorbolt") << msg;
            eventLog(msg);
        }
        retryAt_ = chrono::steady_clock::now() + chrono::seconds(kRefusedRetrySec);
        budget_ = 0;
    }

    // One of our log file names: the prefix, ".log", no path separators.
    bool ours(const string& n) const {
        return n.rfind(prefix_, 0) == 0 && n.size() > 4 &&
               n.compare(n.size() - 4, 4, ".log") == 0 &&
               n.find_first_of("/\\") == string::npos;
    }

    // The server holds `pos` for this source, not what we sent as prev:
    // continue from there. If that spot no longer exists here (file pruned,
    // or shorter than pos), resend from the oldest file we still have that
    // is not older than pos.file — or the start of the active file — and ask
    // the server to accept it as a reset. The cursor's file is what
    // pruneLogs protects, so files to be re-sent stay on disk.
    void moveTo(VenueStore& store, const string& active, const LogPos& pos) {
        string was = file_ + ":" + to_string(offset_);
        inflight_.reset();
        maxLines_ = kMaxBatchLines;
        const string& pf = pos.first;
        bool mine = ours(pf);
        optional<LogSpan> span = mine ? store.logSpan(pf) : nullopt;
        dirty_ = true;
        if (span && pos.second >= span->base && span->end >= pos.second) {
            file_ = pf;
            offset_ = pos.second;
            acked_ = pos;
            resetNext_ = false;
            eventLog("[log] server holds the " + src_ + " log up to " + pf + ":" +
                     to_string(pos.second) + " (cursor was " + was + "); resuming from there");
            return;
        }
        string best;
        if (mine) {
            for (const string& n : store.logNames(prefix_)) {
                if (n < pf) continue;
                if (best.empty() || n < best) best = n;
            }
        }
        if (best.empty()) best = active;
        auto bspan = store.logSpan(best);
        file_ = best;
        offset_ = bspan ? bspan->base : 0;
        acked_.reset();
        resetNext_ = true;
        eventLog("[log] server holds the " + src_ + " log up to " + pf + ":" +
                 to_string(pos.second) + ", which this machine no longer has (cursor was " +
                 was + "); resending from the start of " + best + " as a reset");
    }

    // Move the cursor to the oldest of our log files newer than it (the
    // date-stamped names sort chronologically). Pure bookkeeping: called only
    // once every byte of the current file has been confirmed.
    bool advanceFile(VenueStore& store, const string& active) {
        string best;
        for (const string& n : store.logNames(prefix_)) {
            if (n <= file_) continue;
            if (best.empty() || n < best) best = n;
        }
        if (best.empty()) {
            if (active <= file_) return false;  // nothing newer yet
            best = active;                      // active not on disk yet — jump
        }
        auto span = store.logSpan(best);
        file_ = best;
        offset_ = span ? span->base : 0;
        dirty_ = true;
        return true;
    }

    optional<LogBatch> nextBatch(VenueStore& store, const string& active) {
        for (int hop = 0; hop < 64; ++hop) {  // bounded day-file rolls per call
            if (file_.empty()) return nullopt;
            bool isActive = (file_ == active);
            optional<LogSpan> span = store.logSpan(file_);
            if (!span) {                       // pruned or deleted underneath us
                if (isActive || !advanceFile(store, active)) return nullopt;
                continue;
            }
            int64_t size = span->end;
            if (offset_ > size) { offset_ = span->base; dirty_ = true; }  // truncated/replaced
            // Dropped before it was sent (the memory store's budget; the
            // store reports it): continue with what is still here.
            if (offset_ < span->base) { offset_ = span->base; dirty_ = true; }
            if (offset_ == size) {
                if (isActive || !advanceFile(store, active)) return nullopt;
                continue;
            }
            int64_t at = offset_;
            string chunk = store.readLog(file_, at, min(size - offset_, kMaxBatchBytes));
            if (at != offset_) { offset_ = at; dirty_ = true; }   // dropped meanwhile
            if (chunk.empty()) return nullopt;

            LogBatch b;
            b.file = file_;
            b.start = offset_;
            size_t consumed = 0, pos = 0;
            while (b.lines.size() < maxLines_) {
                size_t nl = chunk.find('\n', pos);
                if (nl == string::npos) break;
                if (nl > pos) b.lines.emplace_back(chunk, pos, nl - pos);
                pos = nl + 1;
                consumed = pos;
            }
            bool sawEof = offset_ + (int64_t)chunk.size() == size;
            if (!isActive && sawEof && consumed < chunk.size() &&
                b.lines.size() < maxLines_) {
                // A finished file's trailing partial line will never gain its
                // newline — ship it as-is instead of stranding it.
                b.lines.emplace_back(chunk, consumed, chunk.size() - consumed);
                consumed = chunk.size();
            }
            if (b.lines.empty() && consumed == 0 &&
                (int64_t)chunk.size() == kMaxBatchBytes) {
                // A single line larger than a whole batch: ship the raw slab
                // rather than stall the cursor forever.
                b.lines.emplace_back(chunk);
                consumed = chunk.size();
            }
            if (b.lines.empty()) {
                if (consumed > 0) {  // blank lines only — nothing to claim, skip
                    offset_ += (int64_t)consumed;
                    dirty_ = true;
                    continue;
                }
                return nullopt;      // partial line on the active file; wait
            }
            b.end = b.start + (int64_t)consumed;
            return b;
        }
        return nullopt;
    }

    string src_, prefix_;
    string file_;          // cursor: log file name...
    int64_t offset_ = 0;   // ...and confirmed-delivered bytes within it
    bool dirty_ = false;   // cursor changed since the last save
    optional<LogBatch> inflight_;  // frozen until confirmed (exact resend)
    optional<LogPos> acked_;       // the server's position as last confirmed (prev)
    bool resetNext_ = false;       // next batch does not continue acked_
    bool refused_ = false;         // 401/403 state (logged once per change)
    string rejectedSaid_;          // 400/415: the reply last logged ("" = none)
    size_t maxLines_ = kMaxBatchLines;  // lines per batch (smaller after a 413)
    size_t maxAccepted_ = 0;       // largest request body the server took (this process)
    chrono::steady_clock::time_point retryAt_{};  // no attempt before this
    int budget_ = 0;               // batches left in this cycle (see nudge)
};

// --- record spool --------------------------------------------------------------
// Every heartbeat, event, thumbnail and status image becomes a record
// (Records.h): a sequence number, the venue time it was made, a
// kind and its content. It is written here BEFORE it is sent, and deleted
// once the fleet server holds it — so nothing is lost while the server or the
// network is away, and the server can tell when each record really happened.
//
// On disk, in <log dir>/spool/:
//   spool.json            {"id": <random hex>, "acked": <seq>, "reserved": <seq>}: the spool's
//                         identity (the server dedups by id + seq) and the
//                         last position the server confirmed (saved lazily),
//                         plus the durably reserved sequence bound
//   rec-<first seq>.jsonl one record per line, {"seq","at","kind","data"};
//                         a new segment every 1 MiB or hour
//   img-<seq>.jpg         the JPEG of a thumb/image record (the line holds
//                         {"seq","at","kind","name","bytes"})
// A segment goes once the server holds every record in it. Over the cap
// (--spool-keep days or --spool-max-mb, whichever is hit first) the oldest
// segments go even unsent. The newest segment always stays; spool.json's
// reserved bound carries the sequence across restarts. Within an identity it
// only goes down on a clean stop, to the next seq after every row is synced.
// A crash or power loss still skips the rest of the reserved block.
//
// On Linux/macOS events are fsynced; other rows at most a minute later.
// On Windows appends go to the OS at once but are not forced to disk.
class RecordSpool final : public RecordStore {
public:
    using Rec = SpoolRec;

    RecordSpool(const fs::path& logDir, int keepDays, int64_t maxBytes, const string& initialId)
        : dir_(logDir / "spool"), keepDays_(keepDays), maxBytes_(maxBytes) {
        open(initialId);
    }

    // --- any thread ---------------------------------------------------------

    void add(const string& kind, Json data, int64_t atMs = 0) override {
        lock_guard<mutex> lock(mu_);
        if (!reserveLocked()) return;
        Rec r;
        r.seq = nextSeq_++;
        r.at = atMs == 0 ? unixMs() : atMs;
        r.kind = kind;
        r.line = dumpSafe(Json{{"seq", r.seq}, {"at", r.at}, {"kind", kind}, {"data", std::move(data)}});
        appendLocked(r, kind == "event", 0);
    }

    void addImage(const string& kind, const string& name, const vector<unsigned char>& jpg) override {
        lock_guard<mutex> lock(mu_);
        if (!reserveLocked()) return;
        Rec r;
        r.seq = nextSeq_++;
        r.at = unixMs();
        r.kind = kind;
        r.name = name;
        r.bytes = (int64_t)jpg.size();
        Json meta = {{"seq", r.seq}, {"at", r.at}, {"kind", kind}, {"bytes", jpg.size()}};
        if (!name.empty()) meta["name"] = name;
        r.line = dumpSafe(meta);
        // The JPEG first, so a spooled line never points at a missing file.
        int64_t blob = 0;
        if (fileutil::writeAtomic(blobPath(r.seq), string((const char*)jpg.data(), jpg.size())))
            blob = (int64_t)jpg.size();
        else
            writeFailed("image " + blobPath(r.seq).string());
        appendLocked(r, false, blob);
    }

    // --- sender thread ------------------------------------------------------

    string id() const override { lock_guard<mutex> lock(mu_); return id_; }
    uint64_t lastSeq() const override { lock_guard<mutex> lock(mu_); return nextSeq_ - 1; }
    // Flush every segment to disk before a reboot.
    void syncAll() override {
        lock_guard<mutex> lock(mu_);
        syncSegmentsLocked();
    }
    void closeClean() override {
        lock_guard<mutex> lock(mu_);
        if (nextSeq_ > kMaxSeq || !syncSegmentsLocked() || !fileutil::syncPath(dir_, true)) return;
        string data = Json{{"id", id_}, {"acked", savedAcked_.load()}, {"reserved", nextSeq_}}.dump() + "\n";
        if (!fileutil::writeDurable(dir_ / "spool.json", data)) {
            // The rename may have succeeded before directory fsync failed:
            // disk may already hold nextSeq_. Make the next add reserve again;
            // keep the higher attempted bound so a lazy save cannot lower it.
            reserved_ = nextSeq_;
            written_ = max(written_, nextSeq_);
            reserveAttemptAt_ = {};
            return;
        }
        reserved_ = written_ = nextSeq_;
        reservationWritten();
    }
    // The oldest record still here (the server settles everything below it).
    uint64_t from() const override {
        lock_guard<mutex> lock(mu_);
        return segs_.empty() ? nextSeq_ : segs_.front().first;
    }
    uint64_t savedAcked() const override { return savedAcked_; }

    bool blob(uint64_t seq, string& out) override {
        ifstream in(blobPath(seq), ios::binary);
        if (!in) return false;
        out.assign(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
        return !out.empty();
    }

    // The newest records not yet held by the server (made in the last
    // kLiveWindowMs, this session), as many as one request takes: the JSON
    // records first (heartbeats and events keep flowing however big the
    // images are), then the images, each oldest first. Empty when there is
    // nothing live to send.
    vector<Rec> live(const records::RangeSet& done, size_t maxRecs) override {
        lock_guard<mutex> lock(mu_);
        int64_t cutoff = unixMs() - kLiveWindowMs;
        // A queued CLI event can be older than records before it.
        recent_.erase(remove_if(recent_.begin(), recent_.end(),
                                [&](const Rec& r) { return r.at < cutoff; }), recent_.end());
        BatchPacker pack(maxRecs);
        for (int images = 0; images < 2; ++images)
            for (auto& r : recent_) {
                if (done.contains(r.seq) || BatchPacker::isImage(r) != (images == 1)) continue;
                if (!pack.take(r)) break;
            }
        return std::move(pack.out);
    }

    // The oldest records the server does not hold yet, read from the
    // segments, as many as one request takes. An image whose JPEG is gone
    // goes with an empty body: the server refuses it, which settles it.
    vector<Rec> backlog(const records::RangeSet& done, size_t maxRecs) override {
        vector<pair<uint64_t, fs::path>> segs;
        {
            lock_guard<mutex> lock(mu_);
            for (auto& g : segs_) segs.push_back({g.first, dir_ / g.name});
        }
        BatchPacker pack(maxRecs);
        if (segs.empty()) return std::move(pack.out);
        uint64_t want = done.contiguous() + 1;
        // Resume where the last scan stopped: everything before that spot was
        // held then, and still is unless the server moved back below it.
        size_t si = 0;
        int64_t off = 0;
        bool resumed = false;
        if (cursorSeq_ != 0 && cursorSeq_ <= want) {
            for (size_t i = 0; i < segs.size(); ++i)
                if (segs[i].first == cursorFirst_) { si = i; off = cursorOff_; resumed = true; }
        }
        if (!resumed)
            for (size_t i = 0; i < segs.size(); ++i)
                if (segs[i].first <= want) si = i;
        bool cursorSet = false;
        for (; si < segs.size(); ++si, off = 0) {
            ifstream in(segs[si].second, ios::binary);
            if (!in) continue;
            in.seekg(off);
            string chunk(kReadChunk, '\0');
            string carry;
            int64_t pos = off;   // file offset of carry's start
            for (;;) {
                in.read(chunk.data(), (streamsize)chunk.size());
                streamsize got = in.gcount();
                if (got <= 0) break;
                carry.append(chunk.data(), (size_t)got);
                size_t start = 0;
                for (size_t nl; (nl = carry.find('\n', start)) != string::npos; start = nl + 1) {
                    int64_t lineOff = pos + (int64_t)start;
                    Json j = Json::parse(carry.begin() + (ptrdiff_t)start,
                                         carry.begin() + (ptrdiff_t)nl, nullptr, false);
                    uint64_t seq = jsafe::u64(j, "seq");
                    if (seq == 0 || seq > kPlausibleSeq || done.contains(seq)) continue;
                    if (!cursorSet) {   // first record still owed: next scan starts here
                        cursorSet = true;
                        cursorFirst_ = segs[si].first;
                        cursorOff_ = lineOff;
                        cursorSeq_ = seq;
                    }
                    Rec r;
                    r.seq = seq;
                    r.at = jsafe::i64(j, "at");
                    r.kind = jsafe::str(j, "kind");
                    r.name = jsafe::str(j, "name");
                    r.line = carry.substr(start, nl - start);
                    if (BatchPacker::isImage(r)) {
                        error_code ec;
                        auto sz = fs::file_size(blobPath(seq), ec);
                        r.bytes = ec ? 0 : (int64_t)sz;
                    }
                    if (!pack.take(r)) return std::move(pack.out);
                }
                pos += (int64_t)start;
                carry.erase(0, start);
            }
        }
        if (!cursorSet) {   // everything here is held: start at the end next time
            cursorFirst_ = segs.back().first;
            error_code ec;
            cursorOff_ = (int64_t)fs::file_size(segs.back().second, ec);
            cursorSeq_ = want;
        }
        return std::move(pack.out);
    }

    // The server holds every record up to `acked`: drop the segments (and
    // their images) that lie wholly below it.
    void settle(uint64_t acked) override {
        lock_guard<mutex> lock(mu_);
        while (segs_.size() > 1 && lastOf(0) <= acked) dropFrontLocked();
    }

    // The cap: drop the oldest segments while over --spool-max-mb or older
    // than --spool-keep, even if the server has not taken them yet (logged).
    void enforceCap(const records::RangeSet& done) override {
        const uint64_t acked = done.contiguous();
        string msg;
        vector<string> unreadable;
        {
            lock_guard<mutex> lock(mu_);
            int64_t total = 0;
            const int64_t now = unixMs();
            // The sender calls this about once a minute. A recovered segment
            // may sit behind the backlog cursor: scan again from contiguous+1.
            for (size_t i = 0; i < segs_.size(); ++i) {
                Seg& g = segs_[i];
                if (g.unreadable) {
                    if (auto row = lastRowSeq(g, false)) {
                        if (g.bytes < 0) { error_code ec; auto bytes = fs::file_size(dir_ / g.name, ec); if (!ec) g.bytes = (int64_t)bytes; }
                        g.unreadable = false;
                        uint64_t end = *row > 0 ? *row : g.first - 1;
                        if (i + 1 == segs_.size() || end != segs_[i + 1].first - 1) g.last = end;
                        cursorSeq_ = cursorFirst_ = 0;
                    }
                }
                total += g.bytes + g.blobBytes;
                // Rebase future intake times after a backward clock jump.
                g.firstAt = msgtime::clampStoredAt(g.firstAt, now);
                g.lastAt = msgtime::clampStoredAt(g.lastAt, now);
            }
            int64_t cutoff = keepDays_ > 0 ? now - (int64_t)keepDays_ * 86400000 : INT64_MIN;
            uint64_t lostFirst = 0, lostLast = 0, lost = 0;
            int64_t lostFromAt = 0, lostToAt = 0;
            while (segs_.size() > 1 &&
                   ((maxBytes_ > 0 && total > maxBytes_) || segs_.front().lastAt < cutoff)) {
                const Seg& g = segs_.front();
                uint64_t last = lastOf(0);
                uint64_t a = max(g.first, acked + 1);
                if (g.unreadable) unreadable.push_back(g.name);
                else if (last >= a) {
                    // The ones the server holds out of order are not lost.
                    uint64_t n = last - a + 1 - done.countIn(a, last);
                    if (n > 0) {
                        if (!lost) { lostFirst = a; lostFromAt = g.firstAt; }
                        lost += n;
                        lostLast = last;
                        lostToAt = g.lastAt;
                    }
                }
                total -= g.bytes + g.blobBytes;
                dropFrontLocked();
            }
            if (lost) {
                msg = "[records] spool over its cap (" + to_string(keepDays_) + " days / " +
                      to_string(maxBytes_ / 1048576) + " MB): dropped " + to_string(lost) +
                      " records the fleet server has not taken (seq " + to_string(lostFirst) + ".." +
                      to_string(lostLast) + ", " + stampMs(lostFromAt) + " to " + stampMs(lostToAt) + ")";
            }
        }
        for (const string& name : unreadable) {
            string note = "[records] spool over its cap: dropped an unreadable segment " + name + " (rows unknown)";
            logWarning("anchorbolt") << note;
            eventLog(note);
        }
        if (!msg.empty()) {
            logWarning("anchorbolt") << msg;
            eventLog(msg);
        }
    }

    // A new identity: the server starts a fresh sequence for it (used when
    // the server holds seqs we have not made yet, e.g. this spool was
    // restored from an older copy).
    void newId() override {
        lock_guard<mutex> lock(mu_);
        id_ = randomId();
        saveLocked(savedAcked_);
    }

    // Persist the server's confirmed position (lazily, with the log cursor).
    bool save(uint64_t acked) override {
        lock_guard<mutex> lock(mu_);
        return saveLocked(acked);
    }

private:
    static constexpr int64_t kLiveWindowMs    = 10 * 60 * 1000;
    static constexpr int64_t kSegmentBytes    = 1024 * 1024;
    static constexpr int64_t kSegmentMs       = 3600 * 1000;
    static constexpr size_t  kReadChunk       = 256 * 1024;
    friend int ::cmdSpoolSelftest(const vector<string>&);
    static constexpr uint64_t kSeqBlock       = 1000;
    // The hard limit for numbers this process hands out (2^61). A value read
    // from disk above kDiskSeq (2^59) is damage, so nothing on disk can bring
    // numbering near kPlausibleSeq (2^60, above which the backlog never sends
    // a row) or the limit: that takes over 5.7e17 more records.
    static constexpr uint64_t kMaxSeq         = uint64_t(1) << 61;
    static constexpr uint64_t kPlausibleSeq   = uint64_t(1) << 60;
    static constexpr uint64_t kDiskSeq        = uint64_t(1) << 59;

    struct Seg {
        uint64_t first = 0;
        optional<uint64_t> last;   // known end before a restart's skipped seqs
        bool unreadable = false;
        bool syncDir = false;     // first successful append must sync the new entry
        string   name;
        int64_t  bytes = 0, blobBytes = 0;
        int64_t  firstAt = 0, lastAt = 0;   // spool intake time, not the event's original time
        vector<uint64_t> blobs;
    };

    static string segName(uint64_t first) {
        char buf[48];
        snprintf(buf, sizeof(buf), "rec-%016llu.jsonl", (unsigned long long)first);
        return buf;
    }

    fs::path blobPath(uint64_t seq) const { return dir_ / ("img-" + to_string(seq) + ".jpg"); }

    uint64_t lastOf(size_t i) const {
        return segs_[i].last.value_or(i + 1 < segs_.size() ? segs_[i + 1].first - 1 : nextSeq_ - 1);
    }

    void writeFailed(const string& what) {
        if (writeFailing_) return;
        writeFailing_ = true;
        string msg = "[records] cannot write the spool (" + what + "); new records are only"
                     " sent while they are recent, nothing is kept for later";
        logWarning("anchorbolt") << msg;
        eventLog(msg);
    }

    // Start a new segment for a record made at `at` if the current one is
    // full or old. Caller holds mu_.
    void roll(uint64_t seq, int64_t at) {
        // Clamped even when the segment is closed or unreadable: these are
        // in-memory intake times only (enforceCap clamps every segment too).
        if (!segs_.empty()) {
            segs_.back().firstAt = msgtime::clampStoredAt(segs_.back().firstAt, at);
            segs_.back().lastAt = msgtime::clampStoredAt(segs_.back().lastAt, at);
        }
        if (!segs_.empty() && !segs_.back().last && !segs_.back().unreadable && segs_.back().bytes < kSegmentBytes &&
            at - segs_.back().firstAt < kSegmentMs)
            return;
        Seg g;
        g.first = seq;
        g.syncDir = true;
        g.name = segName(g.first);
        g.firstAt = g.lastAt = at;
        segs_.push_back(std::move(g));
    }

    // Caller holds mu_. blob = bytes of the record's JPEG (0 = none).
    void appendLocked(const Rec& r, bool sync, int64_t blob) {
        // Retention and rotation start at intake: an old queued event must
        // not age out a segment of current records or force an early roll.
        const int64_t storedAt = unixMs();
        roll(r.seq, storedAt);
        Seg& g = segs_.back();
        auto now = chrono::steady_clock::now();
        if (now - lastSync_ >= chrono::seconds(60)) sync = true;
        if (fileutil::appendAll(dir_ / g.name, r.line + "\n", sync)) {
            if (sync) lastSync_ = now;
            g.bytes += (int64_t)r.line.size() + 1;
            g.lastAt = max(g.lastAt, storedAt);
            if (blob > 0) { g.blobBytes += blob; g.blobs.push_back(r.seq); }
            if (writeFailing_ && reserved_ > r.seq) {
                writeFailing_ = false;
                eventLog("[records] the spool is being written again");
            }
            if (g.syncDir) {
                if (fileutil::syncPath(dir_, true)) {
                    g.syncDir = false;
                    if (dirSyncFailing_) {
                        dirSyncFailing_ = false;
                        string msg = "[records] the spool directory is synced again";
                        logNotice("anchorbolt") << msg;
                        eventLog(msg);
                    }
                } else if (!dirSyncFailing_) {
                    dirSyncFailing_ = true;
                    string msg = "[records] cannot sync the spool directory after a new segment (" + g.name +
                                 "); rows are written but may not survive a power loss until this works";
                    logWarning("anchorbolt") << msg;
                    eventLog(msg);
                }
            }
        } else {
            writeFailed(g.name);
            if (blob > 0) { g.blobBytes += blob; g.blobs.push_back(r.seq); }
        }
        // Sent live from memory either way (see live()).
        recent_.push_back(r);
    }

    void dropFrontLocked() {
        const Seg& g = segs_.front();
        error_code ec;
        fs::remove(dir_ / g.name, ec);
        for (uint64_t b : g.blobs) fs::remove(blobPath(b), ec);
        segs_.erase(segs_.begin());
    }

    bool syncSegmentsLocked() {
        bool ok = true;
        for (const Seg& g : segs_) {
#ifdef _WIN32
            HANDLE h = CreateFileW((dir_ / g.name).c_str(), GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) { ok = false; continue; }
            if (!FlushFileBuffers(h)) ok = false;
            if (!CloseHandle(h)) ok = false;
#else
            if (!fileutil::syncPath(dir_ / g.name)) ok = false;
#endif
        }
        return ok;
    }

    bool saveLocked(uint64_t acked, optional<uint64_t> reserve = nullopt) {
        uint64_t bound = max(reserve.value_or(reserved_), written_);
        string data = Json{{"id", id_}, {"acked", acked}, {"reserved", bound}}.dump() + "\n";
        // A failed durable write may have renamed successfully. Never let a
        // later lazy save lower that possible on-disk bound.
        written_ = bound;
#ifdef _WIN32
        bool ok = fileutil::writeDurable(dir_ / "spool.json", data);
#else
        bool ok = reserve ? fileutil::writeDurable(dir_ / "spool.json", data)
                          : fileutil::writeAtomic(dir_ / "spool.json", data, true);
#endif
        if (!ok) return false;
        if (reserve) reserved_ = bound;
        savedAcked_ = acked;
        return true;
    }

    void reservationWritten() {
        if (!reserveFailing_) return;
        reserveFailing_ = false;
        string msg = "[records] spool sequence reservation written again; crash protection is back";
        logNotice("anchorbolt") << msg;
        eventLog(msg);
    }

    // Keep sending past the bound on failure, but do not fsync on every add.
    bool reserveLocked() {
        if (nextSeq_ > kMaxSeq - kSeqBlock) {
            if (!limitReached_) {
                limitReached_ = true;
                string msg = "[records] the spool's sequence numbers are exhausted (limit " + to_string(kMaxSeq) +
                             "); new records are dropped, nothing stored is deleted; start a fresh log directory to reset";
                logWarning("anchorbolt") << msg;
                eventLog(msg);
            }
            return false;
        }
        if (nextSeq_ < reserved_) return true;
        auto now = chrono::steady_clock::now();
        if (reserveFailing_ && now - reserveAttemptAt_ < reserveRetry_) return true;
        reserveAttemptAt_ = now;
        ++reserveAttempts_;
        uint64_t bound = nextSeq_ + kSeqBlock;
        if (saveLocked(savedAcked_, bound)) {
            reservationWritten();
        } else if (!reserveFailing_) {
            reserveFailing_ = true;
            string msg = "[records] cannot write the spool's sequence reservation (spool.json): until the disk is writable again, a crash or power loss may make the venue reuse record numbers the fleet server already holds; records are still sent";
            logWarning("anchorbolt") << msg;
            eventLog(msg);
        }
        return true;
    }

    // Read backwards in chunks, stopping at the last complete row with a seq.
    // Zero means no valid row; nullopt means unreadable (never an empty file).
    // Only the newest segment has its torn tail cut; older files stay untouched.
    optional<uint64_t> lastRowSeq(Seg& g, bool trim) {
        ifstream in(dir_ / g.name, ios::binary | ios::ate);
        if (!in) return nullopt;
        int64_t pos = (int64_t)in.tellg();
        if (pos < 0) return nullopt;
        int64_t keep = 0;
        bool complete = false;
        string chunk(kReadChunk, '\0'), line;
        auto seq = [&]() {
            reverse(line.begin(), line.end());
            uint64_t s = jsafe::u64(Json::parse(line, nullptr, false), "seq");
            line.clear();
            return s <= kDiskSeq ? s : 0;
        };
        auto finish = [&](uint64_t s) -> optional<uint64_t> {
            if (s > 0 && s < g.first) return nullopt;
            in.close();
            if (trim && keep < g.bytes) {
                error_code ec;
                fs::resize_file(dir_ / g.name, (uintmax_t)keep, ec);
                if (!ec) g.bytes = keep;
            }
            return s;
        };
        while (pos > 0) {
            size_t n = (size_t)min<int64_t>(pos, (int64_t)chunk.size());
            pos -= (int64_t)n;
            in.seekg(pos);
            in.read(chunk.data(), (streamsize)n);
            if (!in) return nullopt;
            for (size_t i = n; i-- > 0;) {
                if (chunk[i] == '\n') {
                    if (complete) {
                        if (uint64_t s = seq()) return finish(s);
                    } else {
                        keep = pos + (int64_t)i + 1;
                        complete = true;
                    }
                } else if (complete) {
                    line.push_back(chunk[i]);
                }
            }
        }
        return finish(complete ? seq() : 0);
    }

    // Load the spool: identity, segments, the next sequence number. A torn
    // last line (killed mid-append) is cut off; images without a line are
    // removed.
    void open(const string& initialId) {
        error_code ec;
        fs::create_directories(dir_, ec);
        uint64_t acked = 0;
        bool upgrade = false;
        if (ifstream in(dir_ / "spool.json"); in) {
            Json j = Json::parse(in, nullptr, false);
            id_ = jsafe::str(j, "id");
            acked = j.contains("acked") && j["acked"].is_number_unsigned() ? jsafe::u64(j, "acked") : 0;
            if (acked > kDiskSeq) acked = 0;
            upgrade = !j.contains("reserved") || !j["reserved"].is_number_unsigned() ||
                      jsafe::u64(j, "reserved") > kDiskSeq;
            reserved_ = upgrade ? 0 : j["reserved"].get<uint64_t>();
            written_ = reserved_;
        }
        if (id_.empty()) {
            id_ = initialId;
            acked = reserved_ = written_ = 0;
            upgrade = false;   // a new identity can continue directly from its rows
        }
        savedAcked_ = acked;

        map<uint64_t, string> names;
        for (auto& e : fs::directory_iterator(dir_, ec)) {
            string n = e.path().filename().string();
            if (n.size() >= 26 && n.size() <= 30 && n.rfind("rec-", 0) == 0 &&
                n.compare(n.size() - 6, 6, ".jsonl") == 0) {
                try {
                    if (n.find_first_not_of("0123456789", 4) != n.size() - 6) continue;
                    uint64_t first = stoull(n.substr(4, n.size() - 10));
                    // Only the writer's own form (segName), so two names
                    // can never stand for the same first seq.
                    if (first > 0 && first <= kDiskSeq && n == segName(first)) names[first] = n;
                } catch (...) {}
            }
        }
        for (auto& [first, n] : names) {
            Seg g;
            g.first = first;
            g.name = n;
            g.bytes = (int64_t)fs::file_size(dir_ / n, ec);
            if (ec) g.bytes = -1;
            auto ft = fs::last_write_time(dir_ / n, ec);
            g.lastAt = chrono::duration_cast<chrono::milliseconds>(
                (ft - fs::file_time_type::clock::now() + chrono::system_clock::now())
                    .time_since_epoch()).count();
            g.firstAt = g.lastAt;
            segs_.push_back(std::move(g));
        }
        uint64_t lastRow = 0, unreadableLast = 0;
        for (size_t i = 0; i < segs_.size(); ++i) {
            Seg& g = segs_[i];
            bool newest = i + 1 == segs_.size();
            auto row = lastRowSeq(g, newest);
            if (!row) {
                g.unreadable = true;
                // Size bounds row count, not seq range if appends failed for
                // a long time while numbering went on. If size is unknown,
                // allow four full segments of headroom for numbering only.
                uint64_t bytes = g.bytes >= 0 ? (uint64_t)g.bytes : kSegmentBytes * 4;
                // Capped at kDiskSeq (more is damage): numbering still
                // starts past the segment's first seq, far below kMaxSeq.
                unreadableLast = max(unreadableLast, min(g.first + bytes, kDiskSeq));
                continue;
            }
            uint64_t last = *row;
            if (last > 0) lastRow = max(lastRow, last);
            uint64_t end = last > 0 ? last : g.first - 1;
            if (newest || end != segs_[i + 1].first - 1) g.last = end;
            // File mtime is the last intake time. A record's `at` can be
            // much older; after reopening, allow up to one more hour here.
        }
        // The newest readable segment's first seq was handed out (names past
        // kDiskSeq were ignored). An unreadable one counts through
        // unreadableLast above.
        uint64_t newestFirst = segs_.empty() || segs_.back().unreadable ? 1 : segs_.back().first;
        uint64_t lower = max<uint64_t>(acked + 1, newestFirst);
        uint64_t strayFrom = lastRow == 0 ? lower : lastRow + 1;
        if (upgrade) reserved_ = min(kMaxSeq, max(lastRow + 1 + kSeqBlock, acked + 1));
        nextSeq_ = max({lastRow + 1, unreadableLast + 1, reserved_, lower});
        if (!segs_.empty() && segs_.back().last == nextSeq_ - 1) segs_.back().last.reset();
        if (nextSeq_ > lastRow + 1) {
            logNotice("anchorbolt") << "[records] spool continues at seq " << nextSeq_
                << "; seqs " << lastRow + 1 << ".." << nextSeq_ - 1
                << " were reserved before the restart and are skipped";
        }
        if (nextSeq_ <= kMaxSeq - kSeqBlock) reserveLocked();
        // Images: count them toward their segment; drop strays.
        for (auto& e : fs::directory_iterator(dir_, ec)) {
            string n = e.path().filename().string();
            if (n.rfind("img-", 0) != 0 || n.size() < 9 || n.compare(n.size() - 4, 4, ".jpg") != 0)
                continue;
            uint64_t seq = 0;
            try { seq = stoull(n.substr(4, n.size() - 8)); } catch (...) { continue; }
            Seg* owner = nullptr;
            for (auto& g : segs_) if (g.first <= seq) owner = &g;
            error_code e2;
            if (!owner || (!owner->unreadable && seq >= strayFrom)) { fs::remove(e.path(), e2); continue; }
            owner->blobBytes += (int64_t)fs::file_size(e.path(), e2);
            owner->blobs.push_back(seq);
        }
    }

    const fs::path dir_;
    const int keepDays_;
    const int64_t maxBytes_;

    // --- guarded by mu_ ---
    mutable mutex mu_;
    string id_;
    uint64_t nextSeq_ = 1;
    uint64_t reserved_ = 0;     // durable bound; adds may pass it while writes fail
    uint64_t written_ = 0;      // highest bound attempted since open or clean stop
    vector<Seg> segs_;
    deque<Rec> recent_;        // this session's records of the last kLiveWindowMs
    bool writeFailing_ = false;
    bool dirSyncFailing_ = false;
    bool reserveFailing_ = false;
    bool limitReached_ = false;
    size_t reserveAttempts_ = 0;   // inspected by spool-selftest
    chrono::milliseconds reserveRetry_{10000};
    chrono::steady_clock::time_point reserveAttemptAt_{};
    chrono::steady_clock::time_point lastSync_{};
    atomic<uint64_t> savedAcked_{0};

    // --- sender thread only (backlog scan position) ---
    uint64_t cursorFirst_ = 0, cursorSeq_ = 0;
    int64_t cursorOff_ = 0;
};

// The default store: everything on disk in the log dir.
//   app-<day>.log / anchorbolt-<day>.log   the app's log (TRUSSC_LOG_FILE) and
//                                         the supervisor event log, daily
//   push-cursor.json                      how far the server holds the logs
//   spool/                                the record spool (RecordSpool)
// The log files are the offline spool of the log channel.
class DiskStore final : public VenueStore {
public:
    DiskStore(const fs::path& logDir, int spoolKeepDays, int64_t spoolMaxBytes, const string& initialId)
        : dir_(logDir), cursorPath_(logDir / "push-cursor.json"),
          spoolKeepDays_(spoolKeepDays), spoolMaxBytes_(spoolMaxBytes), initialId_(initialId) {
        fs::create_directories(dir_);
        appActive_ = dayFile("app-");
    }

    string describe() const override { return "logs " + dir_.string(); }

    // The mutex keeps each line whole and in one file.
    void eventLine(const string& msg) override {
        lock_guard<mutex> lock(eventMu_);
        ofstream out(dir_ / dayFile("anchorbolt-"), ios::app);
        out << "[" << localStamp("%H:%M:%S") << "] " << msg << "\n";
    }

    // One file per day; TRUSSC_LOG_FILE appends, so restarts on the same day
    // continue the same file. The running app keeps writing to the file it
    // was given, past midnight, until its next start.
    string appLogTarget() override {
        string n = dayFile("app-");
        lock_guard<mutex> lock(mu_);
        appActive_ = n;
        return (dir_ / n).string();
    }

    string activeLog(const string& prefix) override {
        if (prefix == "app-") {
            lock_guard<mutex> lock(mu_);
            return appActive_;
        }
        return dayFile(prefix);
    }

    vector<string> logNames(const string& prefix) override {
        vector<string> out;
        error_code ec;
        for (auto& e : fs::directory_iterator(dir_, ec)) {
            string n = e.path().filename().string();
            if (n.rfind(prefix, 0) == 0 && n.size() >= 4 &&
                n.compare(n.size() - 4, 4, ".log") == 0)
                out.push_back(n);
        }
        return out;
    }

    optional<LogSpan> logSpan(const string& name) override {
        error_code ec;
        int64_t size = (int64_t)fs::file_size(dir_ / name, ec);
        if (ec) return nullopt;
        return LogSpan{0, size};
    }

    string readLog(const string& name, int64_t& off, int64_t max) override {
        ifstream in(dir_ / name, ios::binary);
        if (!in || max <= 0) return "";
        string chunk((size_t)max, '\0');
        in.seekg(off);
        in.read(chunk.data(), (streamsize)chunk.size());
        chunk.resize((size_t)std::max<streamsize>(in.gcount(), 0));
        return chunk;
    }

    bool logsStartFresh() const override { return false; }

    // Delete our own daily files older than keepDays. Only touches names we
    // create (app-*.log / anchorbolt-*.log) — never anything else in the dir.
    // Files not yet fully delivered to the fleet server (`protect`) outlive
    // keepDays until they ship (the local files are the offline spool —
    // pruning an unsent file would be a hard gap).
    void pruneLogs(int keepDays, const map<string, string>& protect) override {
        if (keepDays <= 0) return;
        auto cutoff = chrono::system_clock::now() - chrono::hours(24 * keepDays);
        error_code ec;
        int removed = 0;
        for (auto& e : fs::directory_iterator(dir_, ec)) {
            if (!e.is_regular_file(ec)) continue;
            string name = e.path().filename().string();
            bool ours = (name.rfind("app-", 0) == 0 || name.rfind("anchorbolt-", 0) == 0) &&
                        name.find(".log") != string::npos;
            if (!ours) continue;
            string prefix = name.rfind("app-", 0) == 0 ? "app-" : "anchorbolt-";
            if (auto p = protect.find(prefix); p != protect.end() && name >= p->second) continue;
            auto ft = fs::last_write_time(e.path(), ec);
            if (ec) continue;
            auto sys = chrono::time_point_cast<chrono::system_clock::duration>(
                ft - fs::file_time_type::clock::now() + chrono::system_clock::now());
            if (sys < cutoff) {
                if (fs::remove(e.path(), ec)) ++removed;
            }
        }
        if (removed > 0) {
            logNotice("anchorbolt") << "pruned " << removed << " log file(s) older than "
                                    << keepDays << " days";
        }
    }

    Json loadCursor() override {
        ifstream in(cursorPath_);
        if (!in) return Json::object();
        Json saved = Json::parse(in, nullptr, false);
        if (!saved.is_object()) {
            // Starts at the end of today's files; the server moves the
            // cursor back to what it holds on the first batch.
            string msg = "push cursor " + cursorPath_.string() +
                         " is unreadable; starting at the end of the current log files"
                         " (the server's position will correct it if it has one)";
            logWarning("anchorbolt") << msg;
            eventLog(msg);
            return Json::object();
        }
        return saved;
    }

    // Atomic (never a half-written cursor).
    bool saveCursor(const Json& cursor) override {
        return fileutil::writeAtomic(cursorPath_, cursor.dump() + "\n");
    }
    string cursorLocation() const override { return cursorPath_.string(); }

    RecordStore& records() override {
        lock_guard<mutex> lock(mu_);
        if (!spool_) spool_ = make_unique<RecordSpool>(dir_, spoolKeepDays_, spoolMaxBytes_, initialId_);
        return *spool_;
    }

private:
    static string dayFile(const string& prefix) {
        return prefix + localStamp("%Y-%m-%d") + ".log";
    }

    const fs::path dir_, cursorPath_;
    const int spoolKeepDays_;
    const int64_t spoolMaxBytes_;
    const string initialId_;
    mutex eventMu_;
    mutex mu_;                       // appActive_, spool_
    string appActive_;
    unique_ptr<RecordSpool> spool_;
};

// stdout is shared by the captured app output and the event lines of the
// memory store (whole writes, never interleaved mid-line by us).
mutex& stdoutMutex() {
    static mutex m;
    return m;
}

// --no-disk: nothing is written to disk. The supervisor event log and the
// app's console output (captured from its stdout/stderr; the app gets no
// TRUSSC_LOG_FILE) are kept as two in-memory log files per process,
// "app-mem-<boot>.log" and "anchorbolt-mem-<boot>.log", whose byte offsets
// feed the log channel's (file, offset) chain unchanged. Records live in a
// queue under a spool identity that is new for each process. One byte budget
// covers all three; past it the oldest piece (a record, or a 64 KiB block of
// one log) goes first, delivered or not, and what was dropped unsent is
// reported like the disk spool's cap. Delivered pieces are freed at once.
// Without a fleet server nothing would ever be sent, so nothing is kept:
// event lines go to stdout and the app keeps its own console.
class MemoryStore final : public VenueStore, public RecordStore {
public:
    MemoryStore(int64_t budgetBytes, int keepDays, bool retain, const string& boot)
        : budget_(budgetBytes), keepDays_(keepDays), retain_(retain), boot_(boot) {
        id_ = boot_;
        app_.name = "app-mem-" + boot_ + ".log";
        sup_.name = "anchorbolt-mem-" + boot_ + ".log";
        app_.what = "app";
        sup_.what = "supervisor";
        // Remember the last line this thread logged, so an event that was
        // just logged with the same text is not printed a second time.
        logL_ = getLogger().onLog.listen([](LogEventArgs& e) { lastLogged() = e.message; });
    }

    string describe() const override {
        return retain_ ? "logs in memory, up to " + to_string(budget_ / 1048576) + " MB"
                       : "logs to stdout only";
    }

    // Event lines also go to stdout: with nothing on disk, that is the only
    // local trace.
    void eventLine(const string& msg) override {
        string stamp = "[" + localStamp("%H:%M:%S") + "] ";
        if (lastLogged() != "[anchorbolt] " + msg) {
            lock_guard<mutex> plock(stdoutMutex());
            cout << stamp << "[event] " << msg << endl;
        }
        lastLogged().clear();
        if (!retain_) return;
        string line = stamp + msg + "\n";
        string report;
        {
            lock_guard<mutex> lock(mu_);
            appendLocked(sup_, line);
            report = reportLocked(false);
        }
        emit(report);
    }

    string appLogTarget() override { return ""; }
    bool capturesAppOutput() const override { return retain_; }

    // A new run starts on a line of its own (a reader of an earlier run may
    // have left a line open).
    uint64_t beginAppRun() override {
        lock_guard<mutex> lock(mu_);
        endLineLocked(app_);
        return ++appRun_;
    }

    // The app's console output, echoed to our stdout as it was and kept
    // without carriage returns (lines end at '\n'). Output of an earlier run
    // (something it started still holds the pipe) is kept as it comes, but
    // only the current run's end closes an open line.
    void appOutput(const char* data, size_t n, bool eof, uint64_t run) override {
        if (n) {
            lock_guard<mutex> plock(stdoutMutex());
            fwrite(data, 1, n, stdout);
            fflush(stdout);
        }
        string clean;
        clean.reserve(n);
        for (size_t i = 0; i < n; ++i)
            if (data[i] != '\r') clean += data[i];
        string report;
        {
            lock_guard<mutex> lock(mu_);
            if (!clean.empty()) appendLocked(app_, clean);
            if (eof && run == appRun_) endLineLocked(app_);
            report = reportLocked(false);
        }
        emit(report);
    }

    string activeLog(const string& prefix) override {
        return prefix == "app-" ? app_.name : sup_.name;
    }
    vector<string> logNames(const string& prefix) override {
        return {activeLog(prefix)};
    }
    optional<LogSpan> logSpan(const string& name) override {
        lock_guard<mutex> lock(mu_);
        const VFile* f = find(name);
        if (!f) return nullopt;
        return LogSpan{f->base, f->end};
    }
    string readLog(const string& name, int64_t& off, int64_t max) override {
        lock_guard<mutex> lock(mu_);
        const VFile* f = find(name);
        string out;
        if (!f || max <= 0) return out;
        if (off < f->base) off = f->base;
        int64_t stop = off + max;
        for (const auto& c : f->chunks) {
            int64_t cs = c.start, ce = c.start + (int64_t)c.bytes.size();
            if (ce <= off) continue;
            if (cs >= stop) break;
            int64_t a = std::max(cs, off), b = std::min(ce, stop);
            out.append(c.bytes, (size_t)(a - cs), (size_t)(b - a));
        }
        return out;
    }
    void logDelivered(const string& name, int64_t end) override {
        lock_guard<mutex> lock(mu_);
        VFile* f = find(name);
        if (!f) return;
        f->delivered = std::max(f->delivered, end);
        // Whole blocks the server holds are freed; the block being written
        // stays until it is complete (or dropped by the budget).
        while (f->chunks.size() > 1 &&
               f->chunks.front().start + (int64_t)f->chunks.front().bytes.size() <= f->delivered)
            dropChunkLocked(*f, false);
    }
    bool logsStartFresh() const override { return true; }
    void pruneLogs(int, const map<string, string>&) override {}
    Json loadCursor() override { return Json::object(); }
    bool saveCursor(const Json&) override { return true; }
    string cursorLocation() const override { return "memory"; }
    RecordStore& records() override { return *this; }

    // --- RecordStore ----------------------------------------------------------

    void add(const string& kind, Json data, int64_t atMs = 0) override {
        string report;
        {
            lock_guard<mutex> lock(mu_);
            MRec m;
            m.r.seq = nextSeq_++;
            m.r.at = atMs == 0 ? unixMs() : atMs;
            m.r.kind = kind;
            m.r.line = dumpSafe(Json{{"seq", m.r.seq}, {"at", m.r.at}, {"kind", kind},
                                     {"data", std::move(data)}});
            pushLocked(std::move(m));
            report = reportLocked(false);
        }
        emit(report);
    }

    void addImage(const string& kind, const string& name,
                  const vector<unsigned char>& jpg) override {
        string report;
        {
            lock_guard<mutex> lock(mu_);
            MRec m;
            m.r.seq = nextSeq_++;
            m.r.at = unixMs();
            m.r.kind = kind;
            m.r.name = name;
            m.r.bytes = (int64_t)jpg.size();
            Json meta = {{"seq", m.r.seq}, {"at", m.r.at}, {"kind", kind}, {"bytes", jpg.size()}};
            if (!name.empty()) meta["name"] = name;
            m.r.line = dumpSafe(meta);
            m.jpg.assign((const char*)jpg.data(), jpg.size());
            pushLocked(std::move(m));
            report = reportLocked(false);
        }
        emit(report);
    }

    string id() const override { lock_guard<mutex> lock(mu_); return id_; }
    uint64_t lastSeq() const override { lock_guard<mutex> lock(mu_); return nextSeq_ - 1; }
    uint64_t from() const override {
        lock_guard<mutex> lock(mu_);
        return recs_.empty() ? nextSeq_ : recs_.front().r.seq;
    }
    uint64_t savedAcked() const override { return 0; }

    // Same choice as the disk spool: the records of the last kLiveWindowMs
    // the server lacks, JSON records first, as many as one request takes.
    vector<SpoolRec> live(const records::RangeSet& done, size_t maxRecs) override {
        lock_guard<mutex> lock(mu_);
        int64_t cutoff = unixMs() - kLiveWindowMs;
        BatchPacker pack(maxRecs);
        for (int images = 0; images < 2; ++images)
            for (const auto& m : recs_) {
                const SpoolRec& r = m.r;
                if (r.at < cutoff || done.contains(r.seq) || BatchPacker::isImage(r) != (images == 1)) continue;
                if (!pack.take(r)) break;
            }
        return std::move(pack.out);
    }

    vector<SpoolRec> backlog(const records::RangeSet& done, size_t maxRecs) override {
        lock_guard<mutex> lock(mu_);
        BatchPacker pack(maxRecs);
        for (size_t i = indexOf(done.contiguous() + 1); i < recs_.size(); ++i) {
            const SpoolRec& r = recs_[i].r;
            if (done.contains(r.seq)) continue;
            if (!pack.take(r)) break;
        }
        return std::move(pack.out);
    }

    bool blob(uint64_t seq, string& out) override {
        lock_guard<mutex> lock(mu_);
        size_t i = indexOf(seq);
        if (i >= recs_.size() || recs_[i].r.seq != seq) return false;
        out = recs_[i].jpg;
        return !out.empty();
    }

    void settle(uint64_t acked) override {
        lock_guard<mutex> lock(mu_);
        acked_ = acked;   // the server's position as it last said (may move back)
        while (!recs_.empty() && recs_.front().r.seq <= acked) {
            used_ -= recs_.front().cost;
            recs_.pop_front();
        }
    }

    // The age cap (--spool-keep), and the report of what the budget dropped
    // since the last one.
    void enforceCap(const records::RangeSet& done) override {
        string report;
        {
            lock_guard<mutex> lock(mu_);
            acked_ = done.contiguous();
            done_ = done;
            const int64_t now = unixMs();
            for (auto& m : recs_) m.storedAt = msgtime::clampStoredAt(m.storedAt, now);
            if (keepDays_ > 0) {
                int64_t cutoff = now - (int64_t)keepDays_ * 86400000;
                while (!recs_.empty() && recs_.front().storedAt < cutoff) dropRecLocked();
            }
            report = reportLocked(true);
        }
        emit(report);
    }

    void newId() override {
        lock_guard<mutex> lock(mu_);
        id_ = randomId();
        acked_ = 0;       // the new identity: the server holds none of it
        done_.clear();
    }
    bool save(uint64_t) override { return true; }
    void syncAll() override {}
    void closeClean() override {}

private:
    static constexpr int64_t kLiveWindowMs    = 10 * 60 * 1000;
    static constexpr size_t  kChunkBytes      = 64 * 1024;
    static constexpr int64_t kRecOverhead     = 160;   // bookkeeping per record
    static constexpr int     kReportEverySec  = 60;

    struct MRec {
        SpoolRec r;
        string jpg;
        int64_t storedAt = 0; // retention/budget order is intake order, independent of r.at
        int64_t cost = 0;    // bytes it holds (capacities) + bookkeeping
    };
    // A block of one log: filled up to kChunkBytes (reserved up front, so
    // what it holds does not grow past that), then the next one starts.
    struct Chunk {
        int64_t at = 0;      // venue unix ms of its first byte
        int64_t start = 0;   // its offset in the file
        int64_t held = 0;    // bytes accounted for it (its capacity)
        string bytes;
    };
    struct VFile {
        string name, what;
        deque<Chunk> chunks;
        int64_t base = 0, end = 0;   // what is still here: [base, end)
        int64_t delivered = 0;       // the server holds up to here
        bool endsWithNewline = true;
        bool skipLine = false;       // the budget cut a line: drop the rest of it
        int64_t lostBytes = 0, lostLines = 0;   // dropped unsent, since the last report
    };

    // The tc logger's last line on this thread (see eventLine).
    static string& lastLogged() {
        static thread_local string s;
        return s;
    }

    VFile* find(const string& name) {
        return name == app_.name ? &app_ : name == sup_.name ? &sup_ : nullptr;
    }

    // Index of the first record with seq >= `seq` (records are in seq order).
    size_t indexOf(uint64_t seq) const {
        size_t lo = 0, hi = recs_.size();
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (recs_[mid].r.seq < seq) lo = mid + 1;
            else hi = mid;
        }
        return lo;
    }

    void pushLocked(MRec m) {
        // A future tail from a clock jump must not date new records in the future.
        const int64_t now = unixMs();
        m.storedAt = recs_.empty() ? now : max(now, msgtime::clampStoredAt(recs_.back().storedAt, now));
        m.cost = (int64_t)(m.r.line.capacity() + m.jpg.capacity()) + kRecOverhead;
        used_ += m.cost;
        recs_.push_back(std::move(m));
        enforceLocked();
    }

    void appendLocked(VFile& f, const string& s) {
        size_t pos = 0;
        if (f.skipLine) {
            // The rest of a line whose start the budget dropped: never
            // stored, so the next stored byte starts a line.
            size_t nl = s.find('\n');
            pos = nl == string::npos ? s.size() : nl + 1;
            f.lostBytes += (int64_t)pos;
            if (nl != string::npos) { ++f.lostLines; f.skipLine = false; }
        }
        if (pos >= s.size()) return;
        while (pos < s.size()) {
            if (f.chunks.empty() || f.chunks.back().bytes.size() >= kChunkBytes) {
                Chunk c;
                c.at = unixMs();
                c.start = f.end;
                c.bytes.reserve(kChunkBytes);
                c.held = (int64_t)c.bytes.capacity();
                used_ += c.held;
                if (f.chunks.empty()) f.base = f.end;
                f.chunks.push_back(std::move(c));
            }
            Chunk& c = f.chunks.back();
            size_t k = std::min(kChunkBytes - c.bytes.size(), s.size() - pos);
            c.bytes.append(s, pos, k);
            pos += k;
            f.end += (int64_t)k;
        }
        f.endsWithNewline = s.back() == '\n';
        enforceLocked();
    }

    // Close an open last line (end of an app run).
    void endLineLocked(VFile& f) {
        if (f.skipLine) {             // the cut line ends here
            f.skipLine = false;
            ++f.lostLines;
            f.endsWithNewline = true;
        } else if (f.end > 0 && !f.endsWithNewline) {
            appendLocked(f, "\n");
        }
    }

    // Over the budget: drop the oldest piece of the three until under it.
    void enforceLocked() {
        while (budget_ > 0 && used_ > budget_) {
            int64_t recAt = recs_.empty() ? INT64_MAX : recs_.front().storedAt;
            int64_t appAt = app_.chunks.empty() ? INT64_MAX : app_.chunks.front().at;
            int64_t supAt = sup_.chunks.empty() ? INT64_MAX : sup_.chunks.front().at;
            if (recAt == INT64_MAX && appAt == INT64_MAX && supAt == INT64_MAX) break;
            if (recAt <= appAt && recAt <= supAt) dropRecLocked();
            else if (appAt <= supAt) dropChunkLocked(app_, true);
            else dropChunkLocked(sup_, true);
        }
    }

    // A record the server holds out of order (sent live past a gap, i.e.
    // above acked_ but in its "ahead" ranges, as of the last enforceCap) is
    // not counted as lost.
    void dropRecLocked() {
        const MRec& m = recs_.front();
        if (m.r.seq > acked_ && !done_.contains(m.r.seq)) {
            if (!lostRecs_) { lostFirst_ = m.r.seq; lostFromAt_ = m.r.at; }
            ++lostRecs_;
            lostLast_ = m.r.seq;
            lostToAt_ = m.r.at;
        }
        used_ -= m.cost;
        recs_.pop_front();
    }

    // Drop the oldest block of `f`. byBudget: it may hold unsent bytes; if
    // it ends inside a line, the rest of that line goes too (from the next
    // blocks, or as it arrives), so what is shipped next starts a line.
    void dropChunkLocked(VFile& f, bool byBudget) {
        bool cut = false;
        {
            const Chunk& c = f.chunks.front();
            int64_t ce = c.start + (int64_t)c.bytes.size();
            int64_t from = std::max(c.start, f.delivered);
            if (from < ce) {
                f.lostBytes += ce - from;
                f.lostLines += (int64_t)count(c.bytes.begin() + (ptrdiff_t)(from - c.start),
                                              c.bytes.end(), '\n');
                cut = byBudget && c.bytes.back() != '\n';
            }
            used_ -= c.held;
            f.base = ce;
            f.chunks.pop_front();
        }
        while (cut && !f.chunks.empty()) {
            Chunk& n = f.chunks.front();
            size_t nl = n.bytes.find('\n');
            if (nl == string::npos) {   // a line longer than a block: all of it
                f.lostBytes += (int64_t)n.bytes.size();
                f.base = n.start + (int64_t)n.bytes.size();
                used_ -= n.held;
                f.chunks.pop_front();
                continue;
            }
            f.lostBytes += (int64_t)nl + 1;
            ++f.lostLines;
            n.bytes.erase(0, nl + 1);
            n.start += (int64_t)nl + 1;
            f.base = n.start;
            cut = false;
        }
        if (cut) f.skipLine = !f.endsWithNewline;   // the line is still being written
    }

    // What the budget dropped unsent since the last report, as one message
    // per kind (empty = nothing to say, or not yet: at most one report per
    // kReportEverySec unless `force`). Never from inside emit() (which logs
    // into this store again).
    string reportLocked(bool force) {
        if (emitting()) return "";
        if (!lostRecs_ && !app_.lostBytes && !sup_.lostBytes) return "";
        auto now = chrono::steady_clock::now();
        if (!force && reportedOnce_ && now - lastReport_ < chrono::seconds(kReportEverySec))
            return "";
        reportedOnce_ = true;
        lastReport_ = now;
        string cap = to_string(budget_ / 1048576) + " MB";
        string msg;
        if (lostRecs_) {
            msg += "[records] memory buffer over its cap (" + to_string(keepDays_) + " days / " +
                   cap + "): dropped " + to_string(lostRecs_) +
                   " records the fleet server has not taken (seq " + to_string(lostFirst_) + ".." +
                   to_string(lostLast_) + ", " + stampMs(lostFromAt_) + " to " +
                   stampMs(lostToAt_) + ")";
            lostRecs_ = 0;
        }
        for (VFile* f : {&app_, &sup_}) {
            if (!f->lostBytes) continue;
            if (!msg.empty()) msg += "\n";
            msg += "[log] memory buffer over its cap (" + cap + "): dropped " +
                   to_string(f->lostLines) + " lines (" + to_string(f->lostBytes) + " bytes) of the " +
                   f->what + " log the fleet server has not taken";
            f->lostBytes = f->lostLines = 0;
        }
        return msg;
    }

    static bool& emitting() {
        static thread_local bool busy = false;
        return busy;
    }

    // Outside mu_: the report goes to the console and the event log.
    void emit(const string& report) {
        if (report.empty()) return;
        emitting() = true;
        size_t pos = 0;
        while (pos <= report.size()) {
            size_t nl = report.find('\n', pos);
            string one = report.substr(pos, nl == string::npos ? string::npos : nl - pos);
            logWarning("anchorbolt") << one;
            eventLog(one);
            if (nl == string::npos) break;
            pos = nl + 1;
        }
        emitting() = false;
    }

    const int64_t budget_;
    const int keepDays_;
    const bool retain_;
    const string boot_;

    // --- guarded by mu_ ---
    mutable mutex mu_;
    string id_;
    uint64_t nextSeq_ = 1;
    deque<MRec> recs_;
    VFile app_, sup_;
    int64_t used_ = 0;          // bytes held: records (with images) and both logs
    uint64_t acked_ = 0;        // the server holds every record up to this
    records::RangeSet done_;    // ...and these (its ranges, as of the last enforceCap)
    uint64_t lostRecs_ = 0, lostFirst_ = 0, lostLast_ = 0;
    int64_t lostFromAt_ = 0, lostToAt_ = 0;
    bool reportedOnce_ = false;
    chrono::steady_clock::time_point lastReport_{};
    uint64_t appRun_ = 0;       // the current app run (beginAppRun)
    EventListener logL_;
};

// --- push sender ---------------------------------------------------------------
// Every request to the fleet server runs on this one thread, so a slow or hung
// server (each request may take its full 10s timeout) never delays the
// supervision loop's health poll and watchdog. The loop only hands work over
// and returns at once:
//   - heartbeats, events, thumbnails, status images: records, put into the
//     store's spool on the caller's thread (RecordStore) before anything is sent
//   - logs: a nudge per poll cycle; the shippers, their cursor and the log
//     pruning (which must see the cursors) live on this thread
// Live first: before each request the sender looks for records of the last
// ten minutes the server does not hold yet and sends those first (oldest
// first), so the dashboard's current state and fresh events never wait
// behind a backlog. The backlog (older records, in order) and log batches
// take turns in the time left over. The server dedups by sequence number,
// so a record that goes both ways is stored once.
//
// Everything sits in a Core the thread co-owns: when the exit drain overruns
// (a request already in flight cannot be aborted), the thread is detached
// rather than making exit wait out its timeout.
class PushSender {
public:
    PushSender(const StartOptions& opt, VenueStore& store)
        : core_(make_shared<Core>(opt, store)) {
        thread_ = thread([c = core_]() { c->run(); });
    }
    ~PushSender() { shutdown(); }
    PushSender(const PushSender&) = delete;
    PushSender& operator=(const PushSender&) = delete;

    void heartbeat(Json hb) {
        core_->spool.add("heartbeat", std::move(hb));
        core_->post([](Core& c) { c.recordsDue = true; });
    }
    void thumbnail(const vector<unsigned char>& jpg) { image("", jpg); }
    void image(const string& name, const vector<unsigned char>& jpg) {
        if (jpg.size() > kMaxImageBytes) {   // the server would refuse it
            logWarning("anchorbolt") << (name.empty() ? string("thumbnail") : "image '" + name + "'")
                                     << " not sent: " << jpg.size() << " bytes is over the "
                                     << kMaxImageBytes << " byte limit";
            return;
        }
        core_->spool.addImage(name.empty() ? "thumb" : "image", name, jpg);
        core_->post([](Core& c) { c.recordsDue = true; });
    }
    void alert(const string& event, const string& text, const string& origin = "", int64_t atMs = 0) {
        Json data = {{"event", event}, {"text", text}};
        if (!origin.empty()) data["origin"] = origin;
        core_->spool.add("event", std::move(data), atMs);
        core_->post([](Core& c) { c.recordsDue = true; });
    }
    // The remote desktop report (RemoteDesktop.h), a record of its own.
    void remoteDesktop(Json report) {
        core_->spool.add("remote-desktop", std::move(report));
        core_->post([](Core& c) { c.recordsDue = true; });
    }
    // Once per poll cycle: ship what the logs gained.
    void shipLogs() {
        core_->post([](Core& c) { c.logsDue = true; });
    }
    void prune(int keepDays) {
        core_->post([&](Core& c) { c.pruneDays = keepDays; });
    }
    // Before a reboot: the spool on disk, then up to `sec` for the server to
    // confirm everything recorded so far. The sender keeps running (the
    // reboot may fail and supervision go on).
    void deliverNow(int sec) {
        Core& c = *core_;
        c.spool.syncAll();
        uint64_t last = c.spool.lastSeq();
        c.post([](Core& k) { k.recordsDue = true; k.logsDue = true; });
        auto until = chrono::steady_clock::now() + chrono::seconds(sec);
        // Held records (too large for the server path) do not count: they
        // would only make the reboot wait the whole time.
        while (c.coveredSnap.load() < last && chrono::steady_clock::now() < until)
            this_thread::sleep_for(chrono::milliseconds(100));
        c.spool.save(c.ackedSnap.load());
    }
    // Final events and logs get kDrainSec in total, then the cursor is saved
    // and the thread joined. False when the drain overran and the thread was
    // left running (a request in flight cannot be aborted). Idempotent.
    bool shutdown() {
        if (!thread_.joinable()) return clean_;
        Core& c = *core_;
        auto deadline = chrono::steady_clock::now() + chrono::seconds(kDrainSec);
        bool done;
        {
            unique_lock<mutex> lock(c.mu);
            c.stopping = true;
            c.deadline = deadline;
            c.cv.notify_all();
            // +1s: the drain rounds request timeouts up to whole seconds.
            done = c.cv.wait_until(lock, deadline + chrono::seconds(1),
                                   [&] { return c.finished; });
        }
        if (done) {
            thread_.join();
            return true;
        }
        logWarning("anchorbolt") << "fleet server did not answer within " << kDrainSec
                                 << "s; exiting without waiting for it";
        c.saveCursor(true);  // last confirmed position; the thread may not save after this
        thread_.detach();
        clean_ = false;
        return false;
    }

private:
    static constexpr int kDrainSec = 3;
    static constexpr size_t kMaxImageBytes = 4 * 1024 * 1024;   // serve's limit

    struct Core {
        Core(const StartOptions& opt, VenueStore& st)
            : store(st), noScreenshots(opt.noScreenshots), spool(st.records()),
              push(opt.serverUrl, opt.appId, opt.token),
              appShip("app", "app-"), supShip("sup", "anchorbolt-") {
            // Resume from the persisted cursor; first contact anchors both tails
            // at the current end, BEFORE this session writes anything — the app's
            // own startup lines (written between spawn and the first poll) must flow.
            Json saved = store.loadCursor();
            appShip.init(jsafe::object(saved, "app"), store);
            supShip.init(jsafe::object(saved, "sup"), store);
            cursorSnap = cursorJson();
            lastCursorSave = chrono::steady_clock::now();
            // Until the server says otherwise, it holds what it last confirmed.
            acked = spool.savedAcked();
            if (acked > 0) done.add(1, acked);
            ackedSnap = acked;
            coveredSnap = acked;
            spool.enforceCap(done);
            lastCapCheck = chrono::steady_clock::now();
        }

        // Loop side: change the shared state under the lock and wake the thread.
        template <class F> void post(F&& f) {
            {
                lock_guard<mutex> lock(mu);
                if (stopping) return;
                f(*this);
            }
            cv.notify_all();
        }

        Json cursorJson() const {
            return {{"app", appShip.cursorJson()}, {"sup", supShip.cursorJson()}};
        }

        void run() {
            unique_lock<mutex> lock(mu);
            for (;;) {
                cv.wait(lock, [&] { return stopping || hasWork(); });
                if (stopping) break;
                step(lock);
            }
            drain(lock);
            lock.unlock();
            saveCursor(false);
            lock.lock();
            finished = true;
            cv.notify_all();
        }

        bool hasWork() const {
            return recordsDue || recActive || pruneDays > 0 ||
                   logsDue || appShip.pending() || supShip.pending();
        }

        // One unit of work, highest priority first. Called and returns with
        // `lock` held; requests run unlocked.
        void step(unique_lock<mutex>& lock) {
            if (pruneDays > 0) {
                int days = pruneDays;
                pruneDays = 0;
                lock.unlock();
                // Files the server hasn't confirmed yet outlive keepDays.
                store.pruneLogs(days, {{"app-", appShip.file()}, {"anchorbolt-", supShip.file()}});
                lock.lock();
                return;
            }
            if (recordsDue) {
                recordsDue = false;
                recActive = true;
                backlogBudget = kMaxBacklogPerCycle;
            }
            if (logsDue) {
                logsDue = false;
                appShip.nudge();
                supShip.nudge();
            }
            lock.unlock();
            if (!recordStep(false)) {
                recActive = false;
                if (appShip.pending() || supShip.pending()) shipLogStep();
            }
            maybeSave();
            lock.lock();
        }

        // One record request: live records first, then (every other turn,
        // sharing with the logs) one backlog request. False = nothing sent
        // (nothing to send, waiting, or the request failed).
        bool recordStep(bool liveOnly) {
            if (!recActive) return false;
            auto now = chrono::steady_clock::now();
            if (now < retryAt) return false;
            if (now - lastCapCheck >= chrono::seconds(60)) {
                lastCapCheck = now;
                spool.enforceCap(done);
            }
            // Records refused alone as too large wait out their own retry
            // time (held); the others go on.
            records::RangeSet skip = done;
            for (auto it = held.begin(); it != held.end();) {
                if (done.contains(it->first)) { it = held.erase(it); continue; }
                if (now < it->second.until) skip.add(it->first);
                ++it;
            }
            // Suspects (the big record of a request refused as too large)
            // stay out of the batches and go alone, once the server has
            // taken a request from us (so the 413 rule below can judge
            // them), or when nothing else is left to send.
            for (auto it = suspects.begin(); it != suspects.end();) {
                if (done.contains(it->first)) { it = suspects.erase(it); continue; }
                skip.add(it->first);
                ++it;
            }
            if (!suspects.empty() && maxAccepted > 0) {
                SpoolRec s = suspects.begin()->second;
                suspects.erase(suspects.begin());
                return sendBatch({s}, liveCap);
            }
            vector<SpoolRec> batch = spool.live(skip, liveCap);
            bool isLive = !batch.empty();
            if (!isLive) {
                if (liveOnly || backlogBudget <= 0) return false;
                // Logs get every other turn while both have a backlog.
                if (logTurn && (appShip.pending() || supShip.pending())) {
                    logTurn = false;
                    shipLogStep();
                    return true;
                }
                logTurn = true;
                batch = spool.backlog(skip, backlogCap);
                if (batch.empty() && !suspects.empty()) {
                    SpoolRec s = suspects.begin()->second;
                    suspects.erase(suspects.begin());
                    return sendBatch({s}, backlogCap);
                }
                if (batch.empty()) return false;
                --backlogBudget;
            }
            // Each lane has its own cap, so a live batch that goes through
            // does not undo the halving a big record at the backlog's head
            // needs to go alone (and be held).
            return sendBatch(batch, isLive ? liveCap : backlogCap);
        }

        // A spooled record as it goes on the wire (Records.h): the header
        // fields the server reads in plaintext, and the body by kind.
        OutRec outRec(const SpoolRec& rec) {
            Json line = Json::parse(rec.line, nullptr, false);
            Json h = {{"seq", rec.seq}, {"at", rec.at}, {"kind", rec.kind}};
            OutRec o;
            const Json data = line.is_object() && line.contains("data") ? line["data"] : Json();
            if (BatchPacker::isImage(rec)) {
                if (rec.kind == "image") h["name"] = rec.name;
                // A JPEG that is gone goes empty: the server refuses it,
                // which settles it.
                if (!spool.blob(rec.seq, o.body)) o.body.clear();
            } else if (rec.kind == "heartbeat") {
                const Json& venue = jsafe::object(data, "venue");
                h["responding"] = jsafe::boolean(venue, "responding", true);
                h["screenshots"] = jsafe::boolean(jsafe::object(venue, "caps"), "screenshots", !noScreenshots);
                o.body = dumpSafe(data);
            } else if (rec.kind == "event") {
                h["event"] = jsafe::str(data, "event", "alert");
                string origin = jsafe::str(data, "origin");
                if (!origin.empty()) h["origin"] = origin;
                o.body = dumpSafe(Json{{"text", jsafe::str(data, "text")}});
            } else {   // remote-desktop
                o.body = dumpSafe(data);
            }
            o.header = dumpSafe(h);
            return o;
        }

        bool sendBatch(const vector<SpoolRec>& batch, size_t& batchCap) {
            string id = spool.id();
            uint64_t from = spool.from();
            vector<OutRec> out;
            out.reserve(batch.size());
            for (auto& rec : batch) out.push_back(outRec(rec));
            RecReply r = push.records(id, from, out);
            if (r.kind != RecReply::Refused && r.kind != RecReply::Mismatch && r.status > 0) {
                if (refusedWarned) {
                    refusedWarned = false;
                    eventLog("[records] the fleet server accepts records again");
                }
            }
            if ((r.kind == RecReply::Stored || r.kind == RecReply::Partial) && !rejectedSaid.empty()) {
                rejectedSaid.clear();
                eventLog("[records] the fleet server takes record requests again");
            }
            switch (r.kind) {
            case RecReply::Stored:
            case RecReply::Partial:
                noteServerTakesUs();
                batchCap = min(records::kMaxBatchRecords, batchCap * 2);   // back up after a 413
                maxAccepted = max(maxAccepted, r.sent);
                applyServerView(r, id);
                updateCovered();
                return r.kind == RecReply::Stored;   // 507: the rest goes next cycle
            case RecReply::Mismatch:   // records stay in the spool; said once
                noteVersionMismatch("records", r.status, r.text);
                retryAt = chrono::steady_clock::now() + chrono::seconds(kSlowRetrySec);
                return false;
            case RecReply::Refused:
                if (!refusedWarned) {
                    refusedWarned = true;
                    string msg = "[records] server refused records (HTTP " + to_string(r.status) +
                                 "): check the agent token; records stay in the spool here, "
                                 "retrying every " + to_string(kSlowRetrySec) + "s";
                    logWarning("anchorbolt") << msg;
                    eventLog(msg);
                }
                retryAt = chrono::steady_clock::now() + chrono::seconds(kSlowRetrySec);
                return false;
            case RecReply::TooLarge:
                // 413: fewer records per request (down to one) until one
                // goes through; one record alone refused is kept and tried
                // again slowly, like a rejection: nothing is dropped.
                if (batch.size() > 1) {
                    // One record that makes up over half the request (a big
                    // image among heartbeats) goes alone next, the others go
                    // on without it; else fewer records per request.
                    auto big = max_element(batch.begin(), batch.end(), [](const SpoolRec& a, const SpoolRec& b) {
                        return max<int64_t>(a.bytes, (int64_t)a.line.size()) < max<int64_t>(b.bytes, (int64_t)b.line.size());
                    });
                    if ((size_t)max<int64_t>(big->bytes, (int64_t)big->line.size()) * 2 > r.sent &&
                        suspects.size() < kMaxHeld) {
                        suspects[big->seq] = *big;
                        return true;
                    }
                    batchCap = max<size_t>(1, batch.size() / 2);
                    logNotice("anchorbolt") << "[records] server refused a request of " << batch.size()
                                            << " records as too large (HTTP 413): sending at most "
                                            << batchCap << " per request";
                    return false;
                }
                {
                    // One record alone is too large for the server or a proxy
                    // in front of it: it stays in the spool and waits on its
                    // own (60 s, doubling up to an hour); the rest go on. Only
                    // when the server has taken a request from us and every
                    // one it took was smaller (the logs' rule): otherwise it
                    // refuses even small bodies (a proxy, or for a while), and
                    // holding would only hold every record one by one, so the
                    // whole channel waits instead. At most kMaxHeld are held.
                    const SpoolRec& rec = batch.front();
                    auto h = held.find(rec.seq);
                    if (maxAccepted == 0 || r.sent <= maxAccepted || (h == held.end() && held.size() >= kMaxHeld)) {
                        string said = "413 " + r.text;
                        if (said != rejectedSaid) {
                            rejectedSaid = said;
                            string msg = "[records] server refused a request of one record (" + to_string(r.sent) +
                                         " bytes) as too large (HTTP 413: " + r.text + ") though it took none or "
                                         "ones at least this big from us" +
                                         (held.size() >= kMaxHeld ? " (or " + to_string(kMaxHeld) + " records are held already)" : string()) +
                                         "; records stay in the spool here, retrying every " + to_string(kSlowRetrySec) + "s";
                            logWarning("anchorbolt") << msg;
                            eventLog(msg);
                        }
                        retryAt = chrono::steady_clock::now() + chrono::seconds(kSlowRetrySec);
                        batchCap = records::kMaxBatchRecords;
                        // The path may have shrunk (a proxy's limit lowered):
                        // what it took before says nothing now. The next
                        // request that goes through sets the measure again, so
                        // this record is held next time if it is still too big.
                        maxAccepted = 0;
                        return false;
                    }
                    int sec = h == held.end() ? kHeldRetrySec : min(h->second.sec * 2, kHeldMaxSec);
                    if (h == held.end()) {
                        string msg = "[records] server refused record " + to_string(rec.seq) + " (" + rec.kind +
                                     (rec.name.empty() ? string() : " '" + rec.name + "'") + ", " +
                                     to_string(rec.bytes > 0 ? rec.bytes : (int64_t)rec.line.size()) +
                                     " bytes) on its own as too large (HTTP 413: " + r.text +
                                     "); it stays in the spool and is tried again later, the other records go on";
                        logWarning("anchorbolt") << msg;
                        eventLog(msg);
                    }
                    held[rec.seq] = Held{chrono::steady_clock::now() + chrono::seconds(sec), sec};
                    batchCap = records::kMaxBatchRecords;
                    updateCovered();
                    return true;
                }
            case RecReply::Rejected: {
                // Said once per distinct reply; the records stay in the spool.
                string said = to_string(r.status) + " " + r.text;
                if (said != rejectedSaid) {
                    rejectedSaid = said;
                    string msg = "[records] server rejected a request (HTTP " + to_string(r.status) +
                                 "): " + r.text + "; records stay in the spool here, retrying every " +
                                 to_string(kSlowRetrySec) + "s";
                    logWarning("anchorbolt") << msg;
                    eventLog(msg);
                }
                retryAt = chrono::steady_clock::now() + chrono::seconds(kSlowRetrySec);
                return false;
            }
            case RecReply::Retry:
                return false;   // next poll cycle
            }
            return false;
        }

        // Take the server's position as the truth: it may be ahead of what we
        // saved (our position is saved lazily) or behind it (its data folder
        // was restored from an older copy: what we still have goes again).
        void applyServerView(const RecReply& r, const string& id) {
            if (*r.spool != id) return;   // answer for an identity we no longer use
            uint64_t last = spool.lastSeq();
            if (r.seq > last) {
                string msg = "[records] the fleet server holds records up to " + to_string(r.seq) +
                             " of this spool, more than were made here (" + to_string(last) +
                             "; the spool was restored or reset?): starting a new spool identity";
                logWarning("anchorbolt") << msg;
                eventLog(msg);
                try { spool.newId(); }
                catch (const osrandom::Unavailable& e) {
                    logError("anchorbolt") << "spool identity unchanged: cannot read the operating system's random source: "
                                          << e.what();
                    return;
                }
                done.clear();
                acked = 0;
                ackedSnap = 0;
                held.clear();   // seqs of the old identity
                suspects.clear();
                updateCovered();
                return;
            }
            if (r.seq < acked) {
                uint64_t from = spool.from();
                string msg = "[records] the fleet server holds records only up to " + to_string(r.seq) +
                             " (it had confirmed " + to_string(acked) + "); " +
                             (from <= r.seq + 1
                                  ? "sending again from " + to_string(r.seq + 1)
                                  : "this machine still has them from " + to_string(from) +
                                        " (" + to_string(from - r.seq - 1) + " are gone)");
                logWarning("anchorbolt") << msg;
                eventLog(msg);
            }
            if (!r.refused.empty()) {
                eventLog("[records] the fleet server refused " + to_string(r.refused.size()) +
                                 " record(s) (see its log); not sent again");
            }
            done = r.ahead;
            if (r.seq > 0) done.add(1, r.seq);
            acked = r.seq;
            ackedSnap = acked;
            spool.settle(acked);
            updateCovered();
        }

        // One log batch, alternating the two sources while both have work,
        // then the lazy cursor save.
        void shipLogStep() {
            bool appFirst = nextApp || !supShip.pending();
            if (appFirst && appShip.pending()) appShip.shipOne(push, store);
            else if (supShip.pending())        supShip.shipOne(push, store);
            nextApp = !appFirst;
            // Cursor persistence is lazy (SD-card-friendly): after a crash the
            // cursor can lag by ~60s. The server answers the first batch with
            // its own position and the cursor jumps there (no duplicates, no
            // gaps).
            Json snap = cursorJson();
            {
                lock_guard<mutex> lock(mu);
                cursorSnap = std::move(snap);
            }
            maybeSave();
        }

        // The lazy save of the log cursor and the spool's confirmed position.
        void maybeSave() {
            auto now = chrono::steady_clock::now();
            if ((appShip.dirty() || supShip.dirty() || ackedSnap != spool.savedAcked()) &&
                now - lastCursorSave >= chrono::seconds(60)) {
                lastCursorSave = now;
                saveCursor(false);
            }
        }

        // Exit: the live records (the final events) first, then one last
        // round of logs (the shutdown lines), each request bounded by what is
        // left of the budget. The backlog stays in the spool for next time.
        void drain(unique_lock<mutex>& lock) {
            pruneDays = 0;
            logsDue = true;
            recordsDue = false;
            recActive = true;
            appShip.nudge();
            supShip.nudge();
            logsDue = false;
            auto left = [&]() -> long {
                auto ms = chrono::duration_cast<chrono::milliseconds>(
                    deadline - chrono::steady_clock::now()).count();
                return ms <= 0 ? 0 : (long)min<int64_t>((ms + 999) / 1000, ServerPush::kTimeoutSec);
            };
            lock.unlock();
            for (long sec; (sec = left()) > 0;) {
                push.setTimeout(sec);
                if (recordStep(true)) continue;
                recActive = false;
                if (!(appShip.pending() || supShip.pending())) break;
                shipLogStep();
            }
            lock.lock();
        }

        // Write the latest cursor snapshot and the spool's confirmed position.
        // `final` (the exiting loop thread, after an overrun drain) closes the
        // files to this thread for good.
        void saveCursor(bool final) {
            lock_guard<mutex> slock(saveMu);
            if (cursorClosed) return;
            if (final) cursorClosed = true;
            Json snap;
            {
                lock_guard<mutex> lock(mu);
                snap = cursorSnap;
            }
            spool.save(ackedSnap);
            // Atomic (never a half-written cursor). On failure the cursor stays
            // dirty and the next save retries it.
            if (!store.saveCursor(snap)) {
                if (!cursorSaveFailing) {
                    cursorSaveFailing = true;
                    logWarning("anchorbolt") << "could not save the push cursor to "
                                             << store.cursorLocation() << "; retrying later";
                }
                return;
            }
            if (cursorSaveFailing) {
                cursorSaveFailing = false;
                logNotice("anchorbolt") << "push cursor saved again";
            }
            if (!final) {   // on this thread: the shippers are ours to touch
                appShip.clearDirty();
                supShip.clearDirty();
            }
        }

        static constexpr int kMaxBacklogPerCycle = 50;
        static constexpr int kSlowRetrySec = 60;

        VenueStore& store;
        const bool noScreenshots;      // --no-screenshots (a heartbeat without caps says so)

        // --- guarded by mu (loop <-> sender) ---
        mutex mu;
        condition_variable cv;
        bool recordsDue = false;       // a record was added: send
        bool logsDue = false;
        int pruneDays = 0;             // > 0: prune requested
        Json cursorSnap;               // last cursor state (what saveCursor writes)
        bool stopping = false;
        chrono::steady_clock::time_point deadline;
        bool finished = false;

        // --- guarded by saveMu (cursor file writes) ---
        mutex saveMu;
        bool cursorClosed = false;
        bool cursorSaveFailing = false;

        // --- thread-safe on its own ---
        RecordStore& spool;
        atomic<uint64_t> ackedSnap{0}; // acked, for the saver
        atomic<uint64_t> coveredSnap{0};   // every seq up to this is held by the server or held back here

        // --- sender thread only ---
        ServerPush push;
        LogShipper appShip, supShip;
        bool nextApp = true;
        chrono::steady_clock::time_point lastCursorSave, lastCapCheck;
        bool recActive = false;        // records may have work this cycle
        int backlogBudget = 0;         // backlog requests left this cycle
        bool logTurn = false;          // logs' turn against the backlog
        chrono::steady_clock::time_point retryAt{};   // no record request before this
        records::RangeSet done;        // seqs the server holds (its last reply)
        uint64_t acked = 0;            // ...every seq up to this one
        bool refusedWarned = false;
        string rejectedSaid;           // 400/413/415: the reply last logged ("" = none)
        size_t liveCap = records::kMaxBatchRecords;      // records per request, live lane (smaller after a 413)
        size_t backlogCap = records::kMaxBatchRecords;   // ...backlog lane
        size_t maxAccepted = 0;        // largest records request body the server took (this process)
        // Records refused on their own as too large (413): not sent before
        // `until`; the wait doubles each time.
        struct Held { chrono::steady_clock::time_point until; int sec; };
        map<uint64_t, Held> held;
        map<uint64_t, SpoolRec> suspects;   // to go alone next (see recordStep)
        static constexpr int kHeldRetrySec = 60;
        static constexpr int kHeldMaxSec = 3600;
        static constexpr size_t kMaxHeld = 64;

        // coveredSnap for deliverNow: every seq up to it is on the server or
        // held back here.
        void updateCovered() {
            records::RangeSet c = done;
            for (auto& [s, h] : held) { (void)h; c.add(s); }
            coveredSnap = c.contiguous();
        }
    };

    shared_ptr<Core> core_;
    thread thread_;
    bool clean_ = true;
};

// Match the fleet server's default --notify-within: older alerts are recorded only.
constexpr int64_t kMessageNotifyWithinMs = 600 * 1000;

// The inbox is independent of app health and never uses the supervisor lock.
void drainMessages(const fs::path& inbox, Notifier* notifier, PushSender* push, int keepDays) {
    error_code ec;
    if (!fs::is_directory(inbox, ec)) return;
    const int64_t now = unixMs();
#ifdef _WIN32
    const auto pid = GetCurrentProcessId();
#else
    const auto pid = getpid();
#endif
    fileutil::writeAtomic(inbox / ".supervisor",
                         Json{{"pid", pid}, {"at", now}, {"server", push != nullptr}}.dump() + "\n", false);
    auto files = msginbox::take(inbox, now, eventLog);
    for (const auto& file : files) {
        string name = "<unreadable name>";
        try {
            name = msginbox::pathText(file.filename());
            string why, raw;
            msginbox::read(file, raw, why);
            // Close before deleting (also on Windows); never deliver a file we
            // could not remove, or it would be delivered on every subsequent poll.
            if (!fs::remove(file, ec)) {
                if (ec) eventLog("[send-message] cannot remove inbox file " + name + ": " + ec.message());
                continue;
            }
            Json j;
            string level, text;
            if (why.empty()) {
                j = Json::parse(raw, nullptr, false);
                if (!j.is_object()) why = "not a JSON object";
                else if (!j.contains("v") || !j["v"].is_number() || j["v"] != 1) why = "unsupported version";
                else {
                    level = jsafe::str(j, "level");
                    if (level != "note" && level != "alert") why = "invalid level";
                    else if (!j.contains("text") || !j["text"].is_string()) why = "text is not a string";
                    else {
                        text = msgtext::clean(j["text"].get<string>());
                        if (text.empty()) why = "text is empty after cleaning";
                        else if (!msgtext::withinLimit(text)) why = "text exceeds 1000 bytes after cleaning";
                    }
                }
            }
            if (!why.empty()) {
                eventLog("[send-message] dropped inbox file " + name + ": " + why);
                continue;
            }
            double suppliedAt = jsafe::num(j, "at");
            const int64_t drainedAt = unixMs();
            bool replaced = suppliedAt < 1 || suppliedAt > drainedAt + 300000.0 ||
                            (keepDays > 0 && suppliedAt < drainedAt - (int64_t)keepDays * 86400000);
            int64_t at = replaced ? drainedAt : (int64_t)suppliedAt;
            string timeNote;
            if (replaced) {
                string was = j.contains("at") && j["at"].is_number() ?
                             j["at"].dump() + " ms since epoch" : "missing or invalid";
                timeNote = " (time replaced: was " + was + ")";
            }
            eventLog("[send-message] " + level + ": " + text + timeNote);
            if (push) push->alert(level, text, "cli", at);
            if (level == "alert" && notifier && at >= drainedAt - kMessageNotifyWithinMs)
                notifier->notify("alert", "send-message: " + text);
        } catch (const exception& e) {
            eventLog("[send-message] failed inbox file " + name + ": " + e.what());
        } catch (...) {
            eventLog("[send-message] failed inbox file " + name + ": unknown exception");
        }
    }
}

fs::path resolveApp(fs::path input, vector<string>& tried);

// ---- remote reboot ------------------------------------------------------------
constexpr int kRebootDeliverSec = 3;    // for the reboot event to reach the server
constexpr int kRebootWaitSec = 120;     // reboot accepted but we are still running:
                                        // after this, it did not happen
// The machine reboot command of this platform ("" = none). ANCHORBOLT_REBOOT_CMD
// replaces it: a TEST HOOK ONLY, so the smoke test can run the whole reboot
// path with a script that leaves a marker file instead of rebooting the host.
string rebootCommand() {
    if (const char* c = getenv("ANCHORBOLT_REBOOT_CMD"); c && *c) return c;
#if defined(_WIN32)
    return "shutdown /r /t 0";
#elif defined(__APPLE__)
    return "";   // needs administrator rights: no clean way for a user process
#else
    return "systemctl reboot";
#endif
}

// True when one of this user's autostart entries starts the app we supervise
// (its -p path, a binary or a project dir, resolves to our binary).
bool autostartCoversApp(const string& runPath) {
    error_code ec;
    fs::path self = fs::weakly_canonical(runPath, ec);
    for (const string& a : autostartApps()) {
        vector<string> tried;
        fs::path p = resolveApp(a, tried);
        error_code e2;
        if (!p.empty() && fs::weakly_canonical(p, e2) == self) return true;
    }
    return false;
}

// Why a remote reboot is refused here ("" = it may go ahead). The app has to
// come back on its own after the reboot, so autostart must be set up for it.
string rebootRefusal(const StartOptions& opt) {
    if (opt.denyReboot) return "blocked by supervisor: this app was started with --deny-reboot";
    if (rebootCommand().empty()) return "reboot is not supported on this platform (macOS)";
    if (!autostartSupported())
        return "refused: autostart is not available on this platform, so nothing would start"
               " the app again after the reboot";
    if (!autostartCoversApp(opt.runPath))
        return "refused: autostart is not set up for this app, so it would not come back after"
               " the reboot (on the venue machine: anchorbolt autostart on -p " + opt.runPath + ")";
    if (g_updateRunning) return "an update is running; wait for it to finish";
    if (g_rebootPending) return "a reboot is already in progress";
    return "";
}

// Run the reboot command. "" when it was accepted, else what it said.
string runReboot() {
    string cmd = rebootCommand();
    string out;
    if (sysutil::runCapture(cmd, out)) return "";
    out = sysutil::trimWs(out);
    return "'" + cmd + "' failed" + (out.empty() ? string() : ": " + out);
}

// Seconds since this machine booted (-1 = unknown), from a clock that a
// wall-clock step (NTP on a board without an RTC) does not move. Every control
// request carries it, so serve can tell a reboot from a restart of `start`
// alone by comparing it with its own time since the hand-over.
int64_t machineUptimeSec() {
    // ANCHORBOLT_UPTIME_SEC: a TEST HOOK ONLY, the uptime when this process
    // started, so the smoke test can simulate a reboot.
    static const auto t0 = chrono::steady_clock::now();
    if (const char* u = getenv("ANCHORBOLT_UPTIME_SEC"); u && *u)
        return atoll(u) + chrono::duration_cast<chrono::seconds>(chrono::steady_clock::now() - t0).count();
#if defined(_WIN32)
    return (int64_t)(GetTickCount64() / 1000);   // includes sleep
#elif defined(__APPLE__)
    static mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t t{};
        mach_timebase_info(&t);
        return t;
    }();
    if (tb.denom == 0) return -1;
    return (int64_t)(mach_continuous_time() * tb.numer / tb.denom / 1000000000ULL);   // includes sleep
#else
    timespec ts{};
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) return -1;
    return (int64_t)ts.tv_sec;
#endif
}

// The live view's mode (the server's live.mode; who picks it is the server's
// business): what to give up first when the link is short.
//   speed     fps first: the target is 30, or the app's own fps from health
//             when lower; width (at most 1280) and quality step down to hold
//             it, and only at the bottom step does the frame rate fall
//   balanced  the default: 30 fps at the full width (at most 1920), down to
//             20, 15 and 10 fps before the width steps down; 10 fps is held
//             down to the bottom step
//   detail    the frame is never scaled down below the cap (the window's own
//             px; the cap ignores serve's default --live-max-width but keeps
//             one set explicitly), quality 80, and the frame rate is what the
//             link carries: a frame is captured only when an upload slot is
//             free for it
enum class LiveMode { Speed, Balanced, Detail };

inline const char* liveModeName(LiveMode m) {
    switch (m) {
        case LiveMode::Speed: return "speed";
        case LiveMode::Detail: return "detail";
        default: return "balanced";
    }
}
// The server's live.mode; anything but speed or detail = balanced, the
// server's default.
inline LiveMode parseLiveMode(const Json& live) {
    string m = jsafe::str(live, "mode");
    if (m == "speed") return LiveMode::Speed;
    if (m == "detail") return LiveMode::Detail;
    return LiveMode::Balanced;
}

// A frame width as the log says it: what the app sends for `want` (it never
// scales up, so the window's px width, nativePx, at most; "native" then),
// or "<= want" while the window's size is not known (nativePx 0).
string liveWidthText(int want, int nativePx) {
    if (nativePx <= 0) return "<= " + to_string(want) + " px";
    int w = min(want, nativePx);
    return to_string(w) + (w == nativePx ? " px native" : " px");
}

// The live view's step ladder: frame width, JPEG quality and frame rate cap,
// picked from the venue's own upload measurements (a browser's limit arrives
// separately, as the server's live.maxWidth, and caps every step's width).
// Each mode has its own steps (width 0 = the cap):
//
//   speed   0 cap 70 · 1 960 60 (start) · 2 640 55 · 3 480 50 · 4 320 45, all at 30 fps
//           (cap = min(1280, maxWidth)); crop quality (livecrop) 80 down to
//           640 px, 65 at 480, 55 at 320 (the same in balanced)
//   balanced  0-3: the cap (min(1920, maxWidth)) at quality 75 and 30, 20,
//           15 (start), 10 fps; 4 1280 70 · 5 960 60 · 6 640 55 · 7 480 50 ·
//           8 320 45, all at 10 fps
//   detail  one step: the cap, quality 80, crop quality 80, 30 fps at most
//
// `native` below is the window's px width (0 = not known), for the log
// lines only (liveWidthText).
//
// The frame rate is the target (the server's live.fps; in speed also the
// app's fps when lower) or the step's cap, whichever is lower. "The target
// fps" below is that rate at the current step, so 10 fps at balanced step 3
// is not "too few".
//
// Once a second, from that second's frames:
//   - down one step when for 2 s in a row the frames' transfer took longer
//     on average than the frame interval (the link carries less than the
//     target fps; one second alone may be a round trip that just changed), or when for 3 s
//     in a row fewer than 80 % of the target fps reached the server while
//     captured frames found every upload slot busy
//   - up one step after 10 s in a row with room to spare: no frame found all
//     slots busy, the target fps reached the server, and the transfer,
//     scaled by the step above's frame area and quality (a wider, finer
//     frame takes longer; qualityBytes), took less than 3/4 of the step
//     above's frame interval
//   - nothing moves for 5 s after a change or a (re)start
// "Transfer" is the POST time minus the round trip, taken as the quickest
// request of the last 5 s (control polls included, every 0.5 s while live),
// so a far server alone does not push the step down. The window is short so
// a round trip that grows (a route change) costs at most one step. A slow app (few frames captured, slots idle)
// does not either: it would not get faster from a smaller frame.
//
// Each mode keeps its own step for this run: switching back resumes there.
//
// Not thread-safe: the command channel calls it with its mutex held.
class LiveLadder {
public:
    using Clock = chrono::steady_clock;

    LiveMode mode() const { return mode_; }
    int step() const { return step_; }
    int steps() const { return table().count; }
    int width(int cap) const { return width(step_, cap); }
    int quality() const { return table().steps[step_].quality; }
    int cropQuality() const { return table().steps[step_].cropQuality; }
    // The frame rate at this step for the target fps.
    int fps(int target) const { return fps(step_, target); }
    // The round trip floor of the last 5 s, ms (0 = none measured yet).
    double roundTripMs() const { return floorMs_; }

    // Another mode: back to the step it had in this run. Returns a log line
    // when the mode changed, else "".
    string setMode(LiveMode m, Clock::time_point now, int target, int cap, int native) {
        if (m == mode_) return "";
        saved_[(int)mode_] = step_;
        LiveMode from = mode_;
        mode_ = m;
        step_ = saved_[(int)m];
        restart(now);
        return "live view: mode " + string(liveModeName(from)) + " -> " + liveModeName(m) + ", step " +
               to_string(step_) + " (" + liveWidthText(width(cap), native) + ", quality " + to_string(quality()) +
               ", " + to_string(fps(target)) + " fps)";
    }

    // A (re)start of the stream, or a capture backoff: measure afresh.
    void restart(Clock::time_point now) {
        hold_ = now + kHold;
        slow_ = low_ = spare_ = 0;
        resetWindow(now);
    }
    // A captured frame; allBusy = it had to wait for an upload slot.
    void captured(bool allBusy) {
        ++captured_;
        if (allBusy) busy_ = true;
    }
    // An upload slot finished a frame (ok = the server took it).
    void posted(double ms, bool ok) {
        if (!ok) return;
        ++sent_;
        postMs_ += ms;
        roundTrip(ms);
    }
    // Any request that reached the server (round trip floor).
    void roundTrip(double ms) { winMin_ = min(winMin_, ms); }

    // Called often; decides once a second. target = the target fps (above).
    // Returns a log line when the step changed, else "".
    string tick(Clock::time_point now, int target, int cap, int native) {
        double secs = chrono::duration<double>(now - winStart_).count();
        if (secs < 1.0) return "";
        while (!mins_.empty() && now - mins_.front().first > kFloorWindow) mins_.pop_front();
        if (winMin_ < kNone) mins_.emplace_back(now, winMin_);
        double floorMs = 0;
        if (!mins_.empty()) {
            floorMs = kNone;
            for (auto& m : mins_) floorMs = min(floorMs, m.second);
        }
        floorMs_ = floorMs;
        const int count = steps();
        const int rate = fps(target);
        double intervalMs = 1000.0 / max(1, rate);
        double upIntervalMs = step_ > 0 ? 1000.0 / max(1, fps(step_ - 1, target)) : intervalMs;
        double sentFps = sent_ / secs;
        double xferMs = sent_ ? max(0.0, postMs_ / sent_ - floorMs) : 0;
        bool slow = sent_ > 0 && xferMs > intervalMs;
        bool starved = sentFps < 0.8 * rate && busy_;
        // Room for the step above: the transfer scaled by the step above's
        // frame area first (step 0 has none above; it never steps up).
        bool fits;
        if (step_ == 0) {
            fits = xferMs < upIntervalMs / 2;
        } else {
            // A frame's bytes go with its area and its quality: 960 q60 ->
            // 1280 q70 is ~1.78 x 1.25.
            double k = (double)width(step_ - 1, cap) / max(1, width(step_, cap));
            double q = qualityBytes(table().steps[step_ - 1].quality) / qualityBytes(table().steps[step_].quality);
            fits = xferMs * k * k * q < upIntervalMs * 0.75;
        }
        bool roomy = captured_ > 0 && sent_ > 0 && !busy_ && sentFps >= 0.8 * rate && fits;
        resetWindow(now);
        if (now < hold_) return "";
        slow_ = slow ? slow_ + 1 : 0;
        low_ = starved ? low_ + 1 : 0;
        spare_ = roomy ? spare_ + 1 : 0;

        char why[160];
        int to = step_;
        if (slow_ >= kSlowSec && step_ < count - 1) {
            to = step_ + 1;
            snprintf(why, sizeof why, "transfer %.0f ms > frame interval %.0f ms", xferMs, intervalMs);
        } else if (low_ >= kLowSec && step_ < count - 1) {
            to = step_ + 1;
            snprintf(why, sizeof why, "%.1f fps of %d for %d s, every upload slot busy",
                     sentFps, rate, kLowSec);
        } else if (spare_ >= kSpareSec && step_ > 0) {
            to = step_ - 1;
            snprintf(why, sizeof why, "room to spare for %d s (%.1f fps, transfer %.0f ms)",
                     kSpareSec, sentFps, xferMs);
        }
        if (to == step_) return "";
        string line = "live view: step " + to_string(step_) + " -> " + to_string(to) + " (" +
                      liveModeName(mode_) + ", " +
                      liveWidthText(width(to, cap), native) + ", quality " + to_string(table().steps[to].quality) +
                      ", " + to_string(fps(to, target)) + " fps): " + why;
        step_ = to;
        restart(now);
        return line;
    }

private:
    struct Step { int width; int quality; int cropQuality; int fps; };   // width 0 = the cap
    struct Table { const Step* steps; int count; int start; };
    static constexpr Step kSpeed[] = {{0, 70, 80, 30},   {960, 60, 80, 30}, {640, 55, 80, 30},
                                      {480, 50, 65, 30}, {320, 45, 55, 30}};
    static constexpr Step kBalanced[] = {{0, 75, 80, 30},    {0, 75, 80, 20},   {0, 75, 80, 15},
                                         {0, 75, 80, 10},    {1280, 70, 80, 10}, {960, 60, 80, 10},
                                         {640, 55, 80, 10},  {480, 50, 65, 10}, {320, 45, 55, 10}};
    static constexpr Step kDetail[] = {{0, 80, 80, 30}};
    static constexpr Table kTables[3] = {{kSpeed, 5, 1}, {kBalanced, 9, 2}, {kDetail, 1, 0}};
    static constexpr auto kHold = chrono::seconds(5);
    static constexpr auto kFloorWindow = chrono::seconds(5);
    static constexpr int kSlowSec = 2, kLowSec = 3, kSpareSec = 10;
    static constexpr double kNone = 1e18;

    const Table& table() const { return kTables[(int)mode_]; }
    // A JPEG's bytes per pixel at quality q, relative: about 1 / (110 - q)
    // over the qualities used here (q60 -> q70 ~1.25x, q70 -> q75 ~1.14x).
    static double qualityBytes(int q) { return 1.0 / max(10, 110 - q); }
    int width(int step, int cap) const {
        int w = table().steps[step].width;
        return w == 0 ? cap : min(w, cap);
    }
    int fps(int step, int target) const { return std::clamp(target, 1, table().steps[step].fps); }
    void resetWindow(Clock::time_point now) {
        winStart_ = now;
        captured_ = sent_ = 0;
        postMs_ = 0;
        busy_ = false;
        winMin_ = kNone;
    }

    LiveMode mode_ = LiveMode::Balanced;
    int step_ = kTables[(int)LiveMode::Balanced].start;
    int saved_[3] = {kTables[0].start, kTables[1].start, kTables[2].start};
    Clock::time_point hold_{}, winStart_{};
    int slow_ = 0, low_ = 0, spare_ = 0;   // seconds in a row
    // this second
    int captured_ = 0, sent_ = 0;
    double postMs_ = 0, winMin_ = kNone;
    double floorMs_ = 0;   // the round trip floor at the last decision
    bool busy_ = false;
    deque<pair<Clock::time_point, double>> mins_;   // per-second quickest request
};

// The live view's full-resolution crop: while a browser has its mouse over
// the frame (the server's live.focus, 0-1 on the image) and the frame is
// scaled down, each capture also asks tc_get_screenshot for `crop` (TrussC
// #2002): a square of kSidePx image px around the focus, at native
// resolution, taken from the same frame. The reply then carries the full
// image + its metadata, then the crop image + its metadata.
namespace livecrop {

constexpr int kSidePx = 256;    // the crop's side in image px; its JPEG
                                // quality follows the step (LiveLadder)

// One tc_get_screenshot reply, as callToolOnce folded it (the second image
// and its text under "crop"). The metadata key names are TrussC's; this is
// the one place that reads them.
struct Shot {
    string jpg;                          // the full frame
    int sourceWidth = 0, sourceHeight = 0;   // the window in px; 0 = not said
    double dpiScale = 0;                 // px per point; 0 = not said
    bool hasCrop = false;                // a second image came back
    string cropJpg;                      // ...decoded (empty = unusable)
    int x = 0, y = 0, w = 0, h = 0;      // its rect after clipping, px
    int cropSourceWidth = 0, cropSourceHeight = 0;   // 0 = not said
};

Shot parse(const Json& out) {
    Shot s;
    auto bytes = [](const Json& j) {
        if (!j.contains("data") || !j["data"].is_string()) return string();
        return b64decodeAs<string>(j["data"].get_ref<const string&>());
    };
    auto px = [](const Json& j, const char* key) {
        return (int)std::clamp(jsafe::num(j, key, 0), 0.0, 100000.0);
    };
    s.jpg = bytes(out);
    s.sourceWidth = px(out, "sourceWidth");
    s.sourceHeight = px(out, "sourceHeight");
    s.dpiScale = std::clamp(jsafe::num(out, "dpiScale", 0), 0.0, 16.0);
    const Json& c = jsafe::object(out, "crop");
    if (c.empty()) return s;
    s.hasCrop = true;
    s.x = px(c, "x");
    s.y = px(c, "y");
    s.w = px(c, "width");
    s.h = px(c, "height");
    s.cropSourceWidth = px(c, "sourceWidth");
    s.cropSourceHeight = px(c, "sourceHeight");
    if (s.cropSourceWidth == 0) s.cropSourceWidth = s.sourceWidth;
    if (s.cropSourceHeight == 0) s.cropSourceHeight = s.sourceHeight;
    if (s.dpiScale == 0) s.dpiScale = std::clamp(jsafe::num(c, "dpiScale", 0), 0.0, 16.0);
    if (s.w > 0 && s.h > 0) s.cropJpg = bytes(c);
    return s;
}

// The crop to ask for, in window points [x, y, w, h]: a square of kSidePx
// image px (kSidePx / dpi points) centred on the focus (fx, fy: 0-1 of the
// window) and shifted to stay inside the window. A window smaller than the
// square starts it at 0; the app clips the rest.
//
// The app turns points into px as floor(x * dpi) .. ceil((x + w) * dpi)
// (fractional edges round outward), so the origin goes on a whole px: else
// the crop comes back kSidePx + 1 wide. Where p / dpi * dpi is not exactly p
// again (dpi 1.25, 1.5, ...), the rect is inset a quarter px on each side so
// the same rounding still lands on p .. p + kSidePx.
array<double, 4> rect(double fx, double fy, double winW, double winH, double dpi) {
    const double d = dpi > 0 ? dpi : 1.0;
    auto place = [d](double f, double size) {   // the origin in whole px
        double sizePx = std::round(size * d);
        double v = std::round(std::clamp(f, 0.0, 1.0) * sizePx - kSidePx / 2.0);
        return std::clamp(v, 0.0, max(0.0, sizePx - kSidePx));
    };
    const double px = place(fx, winW), py = place(fy, winH);
    auto exact = [d](double p, double pt, double len) {
        return std::floor(pt * d) == p && std::ceil((pt + len) * d) == p + kSidePx;
    };
    const double side = kSidePx / d;
    if (exact(px, px / d, side) && exact(py, py / d, side)) return {px / d, py / d, side, side};
    const double in = (kSidePx - 0.5) / d;
    return {(px + 0.25) / d, (py + 0.25) / d, in, in};
}

}  // namespace livecrop

// The venue's end of the command channel (Control.h): plain HTTP to the fleet
// server, so it goes wherever the records go (proxies included).
//
// Threads, each with its own connection so none waits on another:
//   - control: polls POST /api/v/<id>/control every 3 s (0.5 s for 30 s after a
//     command, while live, or when the server asks), carrying the ids of
//     received commands (ack) and finished results; the reply carries commands
//   - runners: one runs the commands that ask the app (tool calls, live
//     input), one at a time in arrival order; the other runs the rest
//     (restart, reboot, update, rollback) at once, so a hung app never holds
//     them up. A tool call may wait 10 s on the app, live input 2 s; input
//     older than a few seconds, or queued while input fails, is dropped
//   - live: captures screenshots at the requested fps (30 at most; the
//     mode's step may cap it lower) while the server says a browser is watching; a call
//     takes longer than a frame interval, so up to kMaxCaptures run at once
//     (each on its own capture thread and connection). Upload slots, 2 to
//     kMaxUploadSlots by the round trip, POST them (framed, Frames.h) to
//     /api/v/<id>/live, so a slow round trip does not cut the frame rate.
//     Width, quality and the fps cap follow the uplink and the server's
//     live.mode (LiveLadder), capped by the server's live.maxWidth (liveCap). While the reply's live.focus says a browser's
//     mouse is over the frame, each capture also takes a full-resolution
//     crop there (livecrop; its quality follows the step too) and the crop
//     rides in the same POST.
//     Their replies carry commands too: live input lands with the next frame.
// Restart and reboot are handed to the supervision loop (g_restartRequested,
// g_rebootRequested); the loop answers reboot through reply().
//
// Everything lives in a Core the threads co-own. At exit the last control
// request (marked closing, so the server hands it nothing new) waits for the
// command in progress and carries its result; shutdown() says whether every
// thread finished within the drain, and the caller ends the process at once
// if not (a request in flight cannot be aborted).
class CommandChannel {
public:
    CommandChannel(const StartOptions& opt, const string& run) : core_(make_shared<Core>(opt, run)) {
        Core::launch(core_);
    }
    ~CommandChannel() { shutdown(); }
    CommandChannel(const CommandChannel&) = delete;
    CommandChannel& operator=(const CommandChannel&) = delete;

    // Answer a command that the supervision loop finished (reboot).
    void reply(const string& id, bool ok, const string& text) {
        Json r = {{"id", id}, {"ok", ok}};
        if (ok) r["result"] = {{"message", text}};
        else r["error"] = text;
        core_->addResult(std::move(r));
    }

    // Exit, in two steps so the record sender's drain runs meanwhile: stop()
    // tells the threads, shutdown() waits for the last results to go out (at
    // most kDrainSec from stop()).
    void stop() { core_->stop(); }
    bool shutdown() {
        core_->stop();
        return core_->waitDone();
    }

private:
    static constexpr int kDrainSec = 2;
    static constexpr chrono::seconds kRemoteRestartInterval{60};
    // The most a command result may take in a control poll (its JSON); a
    // bigger one is answered as an error. Well under serve's 16 MiB.
    static constexpr size_t kMaxResultBytes = 8 * 1024 * 1024;
    static Json resultTooLarge(const Json& r, size_t n) {
        return Json{{"id", jsafe::str(r, "id")}, {"ok", false},
                    {"error", "result too large (" + to_string(n) + " bytes)"}};
    }

    struct Core {
        Core(const StartOptions& o, const string& runId) : opt(o), run(runId) { machineUptimeSec(); }

        static void launch(const shared_ptr<Core>& c) {
            c->self = c;
            c->alive = 3;
            thread([c]() { c->controlLoop(); c->exitThread(); }).detach();
            thread([c]() { c->runnerLoop(false); c->exitThread(); }).detach();
            thread([c]() { c->runnerLoop(true); c->exitThread(); }).detach();
            if (!c->opt.noScreenshots) {
                c->alive += kMaxUploadSlots;
                for (int i = 0; i < kMaxUploadSlots; ++i)
                    thread([c, i]() { c->uploadLoop(i); c->exitThread(); }).detach();
            }
        }

        void exitThread() {
            lock_guard<mutex> lock(mu);
            --alive;
            cv.notify_all();
        }

        void stop() {
            lock_guard<mutex> lock(mu);
            if (stopping) return;
            stopping = true;
            stopFlag = true;
            deadline = chrono::steady_clock::now() + chrono::seconds(kDrainSec);
            liveRunning = false;
            cv.notify_all();
        }

        // True when every thread finished within the drain.
        bool waitDone() {
            unique_lock<mutex> lock(mu);
            return cv.wait_until(lock, deadline, [&] { return alive == 0; });
        }

        void addResult(Json r) {
            lock_guard<mutex> lock(mu);
            results.push_back(std::move(r));
            cv.notify_all();
        }

        static int64_t nowNs() {
            return chrono::duration_cast<chrono::nanoseconds>(
                       chrono::steady_clock::now().time_since_epoch()).count();
        }

        // --- control lane ---------------------------------------------------

        // Poll interval right now (mu held).
        chrono::milliseconds interval() const {
            int ms = control::kIdlePollMs;
            if (chrono::steady_clock::now() < fastUntil || liveRunning)
                ms = control::kFastPollMs;
            if (hintMs > 0) ms = min(ms, std::clamp(hintMs, control::kFastPollMs, control::kIdlePollMs));
            return chrono::milliseconds(ms);
        }

        void controlLoop() {
            tcx::curl::HttpClient cli;
            cli.setBaseUrl(opt.serverUrl);
            if (!opt.token.empty()) cli.setBearerToken(opt.token);
            const string path = string(proto::kPrefix) + opt.appId + "/control";
            bool reachable = true, refusedWarned = false;
            string rejectedSaid;   // 400/415: the reply last logged ("" = none)
            auto nextAt = chrono::steady_clock::now();   // first poll at once
            unique_lock<mutex> lock(mu);
            for (;;) {
                cv.wait_until(lock, nextAt, [&] {
                    return stopping || (!results.empty() && chrono::steady_clock::now() >= notBefore);
                });
                bool last = stopping;
                if (last) {
                    // The command in progress gets the drain to finish; queued
                    // ones will not run, and their callers are told so.
                    cv.wait_until(lock, deadline - chrono::milliseconds(700),
                                  [&] { return running == 0; });
                    for (auto* q : {&quickJobs, &appJobs}) {
                        for (auto& j : *q)
                            if (jsafe::boolean(j.cmd, "reply", true))
                                results.push_back(Json{{"id", jsafe::str(j.cmd, "id")}, {"ok", false},
                                                       {"error", "not run: anchorbolt start is stopping"}});
                        q->clear();
                    }
                    if (results.empty() && ackPending.empty()) break;
                }
                // One request: acks and results. The last one says closing,
                // so the server hands it no new commands.
                vector<string> acks(ackPending.begin(), ackPending.end());
                vector<Json> sent;
                // A result over kMaxResultBytes (a huge screenshot, say)
                // would make every poll too large: it goes as an error
                // instead. After a 413 the results go one per poll, and
                // one that is refused alone is replaced the same way.
                for (auto& r : results) {
                    size_t n = dumpSafe(r).size();
                    if (n > kMaxResultBytes) r = resultTooLarge(r, n);
                }
                if (bareNext && !last) {
                    // A poll without results, to measure what the path takes
                    // now (see the 413 below); the results stay queued.
                } else if (soloResults && results.size() > 1) {
                    sent.push_back(std::move(results.front()));
                    results.erase(results.begin());
                } else {
                    sent.swap(results);
                }
                bareNext = false;
                Json body = {{"proto", proto::kProto}, {"version", proto::venueVersion()},
                             {"run", run}, {"uptime", machineUptimeSec()},
                             {"ack", acks}, {"results", sent}};
                if (last) body["closing"] = true;
                long timeout = last ? max<long>(1, (long)chrono::duration_cast<chrono::seconds>(
                                                   deadline - chrono::steady_clock::now()).count())
                                    : (sent.empty() ? 10 : 30);
                lock.unlock();
                cli.setTimeout(timeout);
                auto sentAt = chrono::steady_clock::now();
                const string data = dumpSafe(body);
                auto res = cli.request("POST", path, data, "application/json");
                Json j = Json::parse(res.body, nullptr, false);
                lock.lock();
                int st = res.statusCode;
                bool ok = st == 200 && j.is_object() && j.contains("proto") &&
                          jsafe::i64(j, "proto", -1) == proto::kProto;
                auto now = chrono::steady_clock::now();
                // A small request: the live ladder's round trip floor.
                if (ok) ladder.roundTrip(chrono::duration<double, milli>(now - sentAt).count());
                auto wait = chrono::milliseconds(control::kIdlePollMs);
                if (ok) maxAcceptedPoll = max(maxAcceptedPoll, data.size());
                if (ok && results.empty()) soloResults = false;
                if (ok) {
                    for (auto& id : acks) ackPending.erase(id);
                    if (!reachable) logNotice("anchorbolt") << "command channel: fleet server reachable again";
                    noteServerTakesUs();
                    reachable = true;
                    refusedWarned = false;
                    if (!rejectedSaid.empty()) {
                        rejectedSaid.clear();
                        logNotice("anchorbolt") << "command channel: the fleet server takes polls again";
                    }
                    hintMs = (int)jsafe::i64(j, "pollMs", 0);
                    takeReply(j);
                    wait = interval();
                } else {
                    // Not delivered: the results go again (they are also the acks).
                    // One result refused alone goes as an error only when the
                    // server has taken a poll from us and every one it took
                    // was smaller (the logs' rule); otherwise it refuses even
                    // small polls (a proxy, or for a while): kept, tried in 60 s.
                    if (st == 413 && sent.size() == 1 && maxAcceptedPoll > 0 && data.size() > maxAcceptedPoll) {
                        logWarning("anchorbolt") << "command channel: the result of " << jsafe::str(sent[0], "id")
                                                 << " was refused as too large (HTTP 413, a " << data.size()
                                                 << "-byte poll; it took " << maxAcceptedPoll
                                                 << "-byte ones before); it goes as an error";
                        sent[0] = resultTooLarge(sent[0], dumpSafe(sent[0]).size());
                    } else if (st == 413 && sent.size() > 1) {
                        soloResults = true;
                    } else if (st == 413 && sent.size() == 1) {
                        // The path may have shrunk (a proxy's limit lowered):
                        // measure it again with a poll without results, so the
                        // next 413 of this result alone turns it into the error.
                        maxAcceptedPoll = 0;
                        bareNext = true;
                    }
                    results.insert(results.begin(), sent.begin(), sent.end());
                    string why = venueRefusal(st, j);
                    if (!why.empty()) {
                        noteVersionMismatch("control", st, why);   // said once
                        wait = chrono::seconds(60);
                    } else if (st == 401 || st == 403) {
                        if (!refusedWarned) {
                            refusedWarned = true;
                            logWarning("anchorbolt") << "command channel: the fleet server refused us (HTTP "
                                                     << st << "): check the agent token; retrying every 60 s";
                        }
                        wait = chrono::seconds(60);
                    } else if (st == 400 || st == 413 || st == 415 || st == 200) {
                        // Said once per distinct reply (415: a proxy or the
                        // server refused the content type; 200: a reply that
                        // is not the fleet server's).
                        string said = to_string(st) + " " + replyError(j, res.body);
                        if (said != rejectedSaid) {
                            rejectedSaid = said;
                            logWarning("anchorbolt") << "command channel: the fleet server rejected a poll (HTTP "
                                                     << st << "): " << replyError(j, res.body)
                                                     << "; retrying every 60 s";
                        }
                        wait = chrono::seconds(60);
                    } else if (reachable) {
                        reachable = false;
                        logWarning("anchorbolt") << "command channel: fleet server unreachable ("
                                                 << (st ? "HTTP " + to_string(st) : res.error) << ")";
                    }
                }
                if (last) break;
                nextAt = now + wait;
                notBefore = ok ? now : nextAt;
            }
        }

        // A reply from the server (control poll or live frame), mu held: new
        // commands go to the runner, repeats are acknowledged again, and the
        // live state follows the server's.
        void takeReply(const Json& j) {
            auto now = chrono::steady_clock::now();
            for (auto& c : jsafe::array(j, "cmds")) {
                string id = jsafe::str(c, "id");
                if (id.empty()) continue;
                ackPending.insert(id);
                if (!seen.insert(id).second) continue;   // a resend: run once only
                seenOrder.push_back(id);
                if (seenOrder.size() > 1024) {
                    seen.erase(seenOrder.front());
                    seenOrder.pop_front();
                }
                string action = jsafe::str(c, "action");
                bool app = action == "call" || action == "list_tools";
                if (!jsafe::boolean(c, "reply", true)) liveInputAt = now;   // live input (speed's target)
                (app ? appJobs : quickJobs).push_back(Job{c, now});
                fastUntil = now + chrono::seconds(control::kFastForSec);
            }
            if (!quickJobs.empty() || !appJobs.empty()) cv.notify_all();
            // What else the server wants from this venue.
            g_rdWanted = jsafe::boolean(jsafe::object(j, "want"), "remoteDesktop", false);
            if (!j.is_object() || !j.contains("live")) return;
            const Json& l = j["live"];
            if (l.is_object()) {
                if (opt.noScreenshots) return;   // never stream (no images leave this machine)
                // The width cap: maxWidth. The step picks the quality and the
                // frame rate (at most control::kLiveMaxFps).
                int64_t cap = jsafe::i64(l, "maxWidth", control::kLiveDefaultMaxWidth);
                liveMaxWidth = (int)std::clamp<int64_t>(cap, control::kLiveMinWidth, control::kLiveMaxWidthLimit);
                // The mode, and for detail
                // serve's own cap when it was set explicitly (maxWidth also
                // holds the browsers' w, which detail does not follow).
                liveModeWant = parseLiveMode(l);
                liveMaxWidthSet = jsafe::boolean(l, "maxWidthSet");
                liveServerMaxW = (int)std::clamp<int64_t>(jsafe::i64(l, "serverMaxWidth", liveMaxWidth),
                                                          control::kLiveMinWidth, control::kLiveMaxWidthLimit);
                {
                    string m = ladder.setMode(liveModeWant, now, liveTarget(), liveCap(), liveNativePx());
                    if (!m.empty()) logNotice("anchorbolt") << m;
                }
                liveWantNs = nowNs();
                // A browser's mouse over the frame.
                const Json& f = jsafe::object(l, "focus");
                liveFocus = f.contains("x") && f.contains("y") && f["x"].is_number() && f["y"].is_number();
                if (liveFocus) {
                    liveFocusX = std::clamp(jsafe::num(f, "x", 0.5), 0.0, 1.0);
                    liveFocusY = std::clamp(jsafe::num(f, "y", 0.5), 0.0, 1.0);
                    // The browser's shown width in device px (0 = the
                    // dashboard did not say).
                    liveFocusW = (int)std::clamp<int64_t>(jsafe::i64(f, "w", 0), 0, 16384);
                }
                if (!liveRunning && !stopping) startLive();
            } else if (l.is_null()) {
                liveFocus = false;
                if (liveRunning) {
                    liveRunning = false;   // the capture thread logs the stop
                    liveStopReason = "nobody watching";
                }
            }
        }

        // --- runner ----------------------------------------------------------

        // app = the runner for commands that ask the app; the other one runs
        // restart / reboot / update / rollback, which never wait on it.
        void runnerLoop(bool app) {
            auto& q = app ? appJobs : quickJobs;
            unique_lock<mutex> lock(mu);
            for (;;) {
                auto ready = [&] { return stopping || !q.empty(); };
                // The app runner's connection goes after kRunnerIdle without
                // a call: kept between live inputs, never left idle on one of
                // the app's workers. (Only this thread touches runnerLink.)
                while (app && runnerLink.isOpen() && !ready()) {
                    if (cv.wait_until(lock, runnerUsedAt + kRunnerIdle, ready)) break;
                    if (chrono::steady_clock::now() >= runnerUsedAt + kRunnerIdle) {
                        lock.unlock();
                        runnerLink.close();
                        lock.lock();
                    }
                }
                cv.wait(lock, ready);
                if (stopping) break;
                Job job = std::move(q.front());
                q.pop_front();
                bool input = !jsafe::boolean(job.cmd, "reply", true);
                // Stale input (the app hung or the queue backed up) is no use:
                // a click seconds late lands somewhere else.
                auto now = chrono::steady_clock::now();
                if (input && now - job.at > chrono::seconds(kInputStaleSec)) {
                    ++inputDropped;
                    continue;
                }
                // Failing input: one probe per kInputRetry, the rest dropped. A
                // relaunch that turned healthy since lets the next one through.
                if (input && inputFailing) {
                    if (g_appUp != inputFailUp) inputRetryAt = {};
                    if (now < inputRetryAt) { ++inputDropped; continue; }
                }
                ++running;
                lock.unlock();
                Json r;
                try {
                    r = execute(job.cmd);
                } catch (const exception& e) {
                    r = Json{{"id", jsafe::str(job.cmd, "id")}, {"ok", false}, {"error", string("failed: ") + e.what()}};
                }
                lock.lock();
                --running;
                if (!r.is_null()) results.push_back(std::move(r));
                if (input && inputFailing) {
                    // Failing input: drop what is queued behind it too.
                    for (auto it = appJobs.begin(); it != appJobs.end();) {
                        if (!jsafe::boolean(it->cmd, "reply", true)) { ++inputDropped; it = appJobs.erase(it); }
                        else ++it;
                    }
                }
                cv.notify_all();
            }
            lock.unlock();
            if (app) runnerLink.close();
        }

        // Run one command. The reply to post ({id, ok, result|error}), or null
        // when none goes out from here (reboot: the loop answers; input).
        Json execute(const Json& m) {
            string id = jsafe::str(m, "id");
            string action = jsafe::str(m, "action");
            bool wantsReply = jsafe::boolean(m, "reply", true);
            Json reply = {{"id", id}};

            if (action == "restart") {
                // At most one remote restart per kRemoteRestartInterval: a double
                // click or a repeated request restarts the app once. The
                // supervisor's own restarts (exit, hang) are not counted.
                auto now = chrono::steady_clock::now();
                if (lastRemoteRestart && now - *lastRemoteRestart < kRemoteRestartInterval) {
                    auto ago = chrono::duration_cast<chrono::seconds>(now - *lastRemoteRestart).count();
                    reply["ok"] = false;
                    reply["error"] = "restart refused: the last remote restart was requested " +
                                     to_string(ago) + " s ago (at most one per " +
                                     to_string(kRemoteRestartInterval.count()) + " s)";
                } else {
                    lastRemoteRestart = now;
                    g_restartRequested = true;
                    reply["ok"] = true;
                    reply["result"] = {{"message", "restart initiated"}};
                }
            } else if (action == "reboot") {
                string why = rebootRefusal(opt);
                if (!why.empty()) {
                    reply["ok"] = false;
                    reply["error"] = why;
                } else {
                    // Who asked, as the server names it; it goes into the event text.
                    string by = jsafe::str(m, "by");
                    for (char& c : by) if ((unsigned char)c < 0x20) c = ' ';
                    if (by.size() > 120) by.resize(120);
                    {
                        lock_guard<mutex> lock(g_rebootMutex);
                        g_rebootCmdId = id;
                        g_rebootBy = by.empty() ? "an operator" : by;
                    }
                    g_rebootPending = true;
                    g_rebootRequested = true;
                    // Answered by the supervision loop once the reboot command ran.
                    return Json();
                }
            } else if (action == "update") {
                // Allowed by default (server-side operator role is the gate); an app
                // that must never be remotely updated opts out with --deny-update.
                if (opt.denyUpdate) {
                    reply["ok"] = false;
                    reply["error"] = "blocked by supervisor: this app was started with --deny-update";
                } else if (g_updateRunning) {
                    reply["ok"] = false;
                    reply["error"] = "an update is already running";
                } else {
                    startUpdateJob(opt);
                    reply["ok"] = true;
                    reply["result"] = {{"message",
                        "update started - progress streams into the log; the app restarts only if the build succeeds"}};
                }
            } else if (action == "rollback") {
                fs::path prev = opt.runPath + ".prev";
                error_code ec;
                if (opt.denyUpdate) {
                    reply["ok"] = false;
                    reply["error"] = "blocked by supervisor: this app was started with --deny-update";
                } else if (g_updateRunning) {
                    reply["ok"] = false;
                    reply["error"] = "an update is running; wait for it to finish";
                } else if (!fs::exists(prev, ec)) {
                    reply["ok"] = false;
                    reply["error"] = "no previous binary kept (no update has run here)";
                } else {
#ifdef _WIN32
                    // The running exe is write-locked but renameable: swap by
                    // moving it aside instead of copying over it.
                    error_code e2;
                    fs::remove(opt.runPath + ".old", e2);
                    fs::rename(opt.runPath, opt.runPath + ".old", ec);
                    if (!ec) fs::rename(prev, opt.runPath, ec);
#else
                    fs::copy_file(prev, opt.runPath, fs::copy_options::overwrite_existing, ec);
#endif
                    if (ec) {
                        reply["ok"] = false;
                        reply["error"] = "restoring previous binary failed: " + ec.message();
                    } else {
                        eventLog("[update] manual rollback: previous binary restored; restarting");
                        g_restartRequested = true;
                        reply["ok"] = true;
                        reply["result"] = {{"message", "previous binary restored; restarting"}};
                    }
                }
            } else if (action == "list_tools" || action == "call") {
                // The runner's own connection (never the supervision loop's):
                // kept while live input flows (runnerLoop closes it after
                // kRunnerIdle without a call), closed after a lone tool call.
                // Live input gets a short timeout: nobody waits for it, and a
                // hung app must not hold the queue for long.
                if (!runnerLink.open(wantsReply ? chrono::milliseconds(10000)
                                                : chrono::milliseconds(kInputTimeoutSec * 1000),
                                     [this] { return g_stop.load() || stopFlag.load(); })) {
                    reply["ok"] = false;
                    reply["error"] = "no free connection to the app (start's " +
                                     to_string(kMaxAppConnections) + " are busy)";
                } else {
                    httplib::Client& cli = runnerLink.cli(wantsReply ? 10 : kInputTimeoutSec);
                    if (action == "list_tools") {
                        if (auto r = callRpc(cli, "tools/list")) {
                            reply["ok"] = true;
                            reply["result"] = *r;
                        } else {
                            reply["ok"] = false;
                            reply["error"] = "app did not answer tools/list";
                        }
                    } else {
                        string tool = jsafe::str(m, "tool");
                        // No supervisor gate on the tool surface: a mutating tool exists
                        // only if the app registered it (input injection comes from
                        // setToolLevel(Control)), so the app's own MCP surface IS the
                        // control opt-in. The server side already restricts this to the
                        // operator role.
                        bool toolError = false;
                        string errorText;
                        if (opt.noScreenshots && isImageTool(tool)) {
                            // Refused by name before the app is asked: no pixels read.
                            reply["ok"] = false;
                            reply["error"] = kNoScreenshotsError;
                        } else if (auto r = callTool(cli, tool, jsafe::object(m, "args"), {}, &toolError, &errorText)) {
                            // Catch-all for tools not on the list (e.g. an app's own
                            // tool that returns an image block): withhold the image.
                            if (opt.noScreenshots && r->is_object() && r->contains("mimeType") &&
                                r->contains("data")) {
                                reply["ok"] = false;
                                reply["error"] = kNoScreenshotsError;
                            } else {
                                reply["ok"] = true;
                                reply["result"] = *r;
                                if (toolError) reply["isError"] = true;
                            }
                        } else {
                            reply["ok"] = false;
                            reply["error"] = toolError && !errorText.empty() ? errorText.substr(0, 2000)
                                                                         : "tool call failed or app unresponsive";
                            if (toolError) reply["isError"] = true;
                        }
                    }
                }
                auto now = chrono::steady_clock::now();
                runnerUsedAt = now;
                if (!wantsReply) runnerInputAt = now;
                // A tool call with no live input around (the tool console, an
                // app_call): its connection would only sit idle on a worker.
                if (wantsReply && now - runnerInputAt > kRunnerIdle) runnerLink.close();
            } else {
                reply["ok"] = false;
                reply["error"] = "unknown action";
            }

            if (wantsReply) return reply;
            // Live input: nobody waits for it. Failures are logged once per
            // streak; while they last, queued input is dropped.
            bool ok = reply.value("ok", false);
            lock_guard<mutex> lock(mu);
            if (!ok && !inputFailing) {
                logWarning("anchorbolt") << "live input " << jsafe::str(m, "tool") << " failed: "
                                         << jsafe::str(reply, "error") << "; dropping queued input";
            } else if (ok && inputFailing) {
                logNotice("anchorbolt") << "live input works again (" << inputDropped << " dropped)";
                inputDropped = 0;
            }
            inputFailing = !ok;
            if (!ok) {
                inputRetryAt = chrono::steady_clock::now() + kInputRetry;
                inputFailUp = g_appUp;
            }
            return Json();
        }

        // --- live ------------------------------------------------------------

        // Start the capture thread (mu held, not running). A stopped thread may
        // still be finishing its last screenshot call; the generation tells it
        // to exit without touching the new run.
        void startLive() {
            liveRunning = true;
            uint64_t gen = ++liveGen;
            liveStopReason = "nobody watching";
            ladder.restart(chrono::steady_clock::now());
            eventLog(string("live stream started (") +
                     liveModeName(ladder.mode()) + ", " +
                     "fps " + to_string(ladder.fps(liveTarget())) +
                     ", step " + to_string(ladder.step()) +
                     ": width " + liveWidthText(ladder.width(liveCap()), liveNativePx()) +
                     ", quality " + to_string(ladder.quality()) +
                     "; max width " + to_string(liveCap()) + ")");
            logNotice("anchorbolt") << "live stream started";
            ++alive;
            thread([c = self.lock(), gen]() { c->liveLoop(gen); c->exitThread(); }).detach();
        }

        // Ask the app's screenshot tool for a frame every 1/fps and hand each
        // JPEG to the upload slots. A call takes 2-5 of the app's frames
        // (capture, fence, encode on a worker), longer than a 30 fps interval,
        // and the app takes several at once at the same latency each, so the
        // calls overlap: up to ceil(latency x fps) of them (latency: the
        // slowest of the last kLatencyWindow), at most kMaxCaptures, each on
        // its own capture thread and connection (never the supervision
        // loop's; kept for the whole stream with kCaptureKeepAlive). The
        // calls also stay within the app connections the health poll and the
        // runner leave (kMaxAppConnections): when one of them needs a slot, a
        // capture gives its connection back after its call. A reply that comes back
        // after a later call's already went up is dropped: frames go out in
        // call order.
        //
        // Failures back off. A hidden/occluded window fails at once, and a window
        // that renders no frame fails only after ~5 s while holding one of the
        // app's few MCP worker threads. Asking at the requested fps through that
        // would just keep the app's workers busy for nothing, so after
        // kLiveFailsBeforeBackoff misses in a row we ask once per kLiveBackoff
        // (counted from the END of the failed call), one call at a time, until a
        // frame succeeds; the state change is logged once each way. The read
        // timeout is longer than the app's own 5 s capture timeout so we never
        // give up on a call the app is still working on and stack another behind it.
        static constexpr int kLiveFailsBeforeBackoff = 3;
        static constexpr chrono::seconds kLiveBackoff{5};
        static constexpr int kMaxCaptures = 3;      // tc_get_screenshot calls at once
        static constexpr int kMaxUploadSlots = 4;   // live frame POSTs at once (each holds a serve worker)
        static constexpr size_t kLatencyWindow = 30;   // captures the latency is taken over

        bool liveCurrent(uint64_t gen) const { return liveRunning && liveGen == gen && !g_stop; }

        // The frame width cap for the current mode (mu held): the server's
        // maxWidth (its --live-max-width or less for a browser), within
        // 1280 for speed and 1920 for balanced. Detail sends the window at its
        // own size however slow the link: held only to this venue's limit and
        // to a --live-max-width set explicitly, not to serve's default cap nor
        // to the browsers' w (a browser scales the frame down to show it).
        int liveCap() const {
            int cap = liveMaxWidth;
            switch (liveModeWant) {
                case LiveMode::Speed: return min(cap, 1280);
                case LiveMode::Detail:
                    return liveMaxWidthSet ? liveServerMaxW : control::kLiveMaxWidthLimit;
                default: return min(cap, 1920);   // balanced
            }
        }
        // The target fps (mu held): control::kLiveMaxFps; in speed no more
        // than the app's own frame rate (health), which it could not show,
        // but at least kSpeedMinFps: an event-driven or idle app reports 1-2
        // fps and would leave speed below balanced. While live input came in
        // the last kSpeedInputSec (someone is driving it), the full rate.
        static constexpr int kSpeedMinFps = 10;
        static constexpr int kSpeedInputSec = 2;
        int liveTarget() const {
            int t = control::kLiveMaxFps;
            int app = g_appFps;
            if (liveModeWant == LiveMode::Speed && app > 0 &&
                chrono::steady_clock::now() - liveInputAt > chrono::seconds(kSpeedInputSec))
                t = min(t, max(app, kSpeedMinFps));
            return t;
        }

        // Add `crop` (livecrop) to this capture's arguments when the server
        // says a browser's mouse is over the frame, the app takes `crop` (its
        // tools/list schema, checked once per app launch, by one capture
        // thread) and the frame will be scaled down. True when added. Called
        // without mu.
        // checked (optional): set when this call asked tools/list.
        bool addCrop(httplib::Client& cli, Json& args, int width, int cropQuality, bool* checked = nullptr) {
            uint64_t launch = g_appLaunch;
            bool check = false;
            {
                lock_guard<mutex> lock(mu);
                syncLaunch();
                if (!liveFocus) return false;
                check = cropAble < 0 && !cropChecking && chrono::steady_clock::now() >= cropCheckAt;
                if (check) cropChecking = true;
            }
            if (checked) *checked = check;
            if (check) {
                int able = -1;
                if (auto r = callRpc(cli, "tools/list")) {
                    able = 0;
                    for (auto& t : jsafe::array(*r, "tools"))
                        if (jsafe::str(t, "name") == "tc_get_screenshot" &&
                            jsafe::object(jsafe::object(t, "inputSchema"), "properties").contains("crop"))
                            able = 1;
                }
                lock_guard<mutex> lock(mu);
                if (cropLaunch != launch) return false;
                cropChecking = false;
                cropAble = able;
                if (able < 0) cropCheckAt = chrono::steady_clock::now() + chrono::seconds(5);
                else if (able == 0) logNotice("anchorbolt") << "live view: the app's tc_get_screenshot has no crop"
                                                               " (TrussC before #2002): no full-resolution crops";
                else logNotice("anchorbolt") << "live view: the app's tc_get_screenshot takes crop";
            }
            lock_guard<mutex> lock(mu);
            if (!liveFocus || cropAble != 1 || shotSrcW <= 0 || width >= shotSrcW) return false;
            // The browser shows the frame no wider than it is: a crop would
            // be scaled down to the same detail.
            if (liveFocusW > 0 && width >= liveFocusW) return false;
            // dpiScale of the last reply; before one says, the window's px
            // over its points, else 1.
            int winW = g_appWinW, winH = g_appWinH;
            double dpi = shotDpi > 0 ? shotDpi : winW > 0 ? (double)shotSrcW / winW : 1.0;
            double ptW = winW > 0 ? winW : shotSrcW / dpi;
            double ptH = winH > 0 ? winH : shotSrcH / dpi;
            auto r = livecrop::rect(liveFocusX, liveFocusY, ptW, ptH, dpi);
            args["crop"] = {r[0], r[1], r[2], r[3]};
            args["cropQuality"] = cropQuality;
            return true;
        }

        // A new app launch (mu held): what the last one's captures said
        // about its window and crops is forgotten.
        void syncLaunch() {
            uint64_t launch = g_appLaunch;
            if (cropLaunch == launch) return;
            cropLaunch = launch;
            cropAble = -1;
            cropCheckAt = {};
            cropChecking = false;
            shotSrcW = shotSrcH = 0;
            shotDpi = 0;
        }
        // The window's px width for this launch (mu held; 0 = no capture
        // has said yet), for the log lines.
        int liveNativePx() const { return cropLaunch == g_appLaunch ? shotSrcW : 0; }

        // What a capture's reply tells about the window (mu held). An app
        // that answered a `crop` with one image ignores it (TrussC before
        // #2002 does not check arguments): no crops until it restarts.
        void tookShot(const livecrop::Shot& shot, bool cropAsked) {
            if (shot.dpiScale > 0) shotDpi = shot.dpiScale;
            if (shot.sourceWidth > 0) {
                shotSrcW = shot.sourceWidth;
                shotSrcH = shot.sourceHeight;
            } else if (shotDpi > 0 && g_appWinW > 0) {
                // Not said: the window's points (health) times dpiScale.
                shotSrcW = (int)lround(g_appWinW * shotDpi);
                shotSrcH = (int)lround(g_appWinH * shotDpi);
            }
            if (cropAsked && !shot.hasCrop && cropAble == 1) {
                cropAble = 0;
                logNotice("anchorbolt") << "live view: the app returned one image for a crop (it ignores"
                                           " crop): no full-resolution crops until it restarts";
            }
        }

        // A frame's "window" (mu held, after tookShot): the window in points
        // and its dpiScale. The capture's own px size over its dpiScale first
        // (it is this very frame's window), else the app's health (points;
        // dpiScale from an earlier capture, 0 = not known). null when
        // neither says: the dashboard then waits for health.
        Json windowJson(const livecrop::Shot& shot) const {
            double dpi = shot.dpiScale > 0 ? shot.dpiScale : shotDpi;
            long w = 0, h = 0;
            if (shot.sourceWidth > 0 && shot.sourceHeight > 0 && dpi > 0) {
                w = lround(shot.sourceWidth / dpi);
                h = lround(shot.sourceHeight / dpi);
            } else if (g_appWinW > 0 && g_appWinH > 0) {
                w = g_appWinW;
                h = g_appWinH;
            }
            if (w <= 0 || h <= 0) return Json();
            return Json{{"width", w}, {"height", h}, {"dpiScale", dpi}};
        }

        // One capture to make: its number (call order) and the step's settings.
        struct Ticket { uint64_t no; int step, width, quality, cropQuality; };
        // One live run's captures (mu): the issuer hands tickets to the
        // capture threads and they report back.
        struct Captures {
            condition_variable cv;
            deque<Ticket> tickets;
            int inflight = 0;                 // handed out, reply not in yet
            uint64_t issued = 0, delivered = 0;   // ticket numbers
            int fails = 0;                    // failed replies in a row
            bool backoff = false;
            chrono::steady_clock::time_point retryAt{};   // backoff: next call
            array<bool, kMaxCaptures> busy{};     // capture thread i has a ticket
            array<bool, kMaxCaptures> linked{};   // ...holds an open connection
            atomic<int> held{0};              // this run's threads holding a slot
            bool done = false;
        };

        void liveLoop(uint64_t gen) {
            Captures caps;
            vector<thread> workers;
            for (int i = 0; i < kMaxCaptures; ++i)
                workers.emplace_back([this, &caps, gen, i]() { captureLoop(caps, gen, i); });
            auto next = chrono::steady_clock::now();
            while (liveCurrent(gen)) {
                // Safety stop: the server's replies keep saying "live" while a
                // browser watches; 10 s without that (server gone) ends it.
                if (nowNs() - liveWantNs.load() > 10LL * 1000 * 1000 * 1000) {
                    lock_guard<mutex> lock(mu);
                    if (liveGen == gen) {
                        liveRunning = false;
                        liveStopReason = "idle timeout";
                    }
                    break;
                }
                string change;
                int fps;
                bool backoff;
                {
                    lock_guard<mutex> lock(mu);
                    auto now = chrono::steady_clock::now();
                    fps = ladder.fps(liveTarget());
                    backoff = caps.backoff;
                    const bool detail = ladder.mode() == LiveMode::Detail;
                    auto issue = [&]() {
                        caps.tickets.push_back(Ticket{++caps.issued, ladder.step(), ladder.width(liveCap()),
                                                      ladder.quality(), ladder.cropQuality()});
                        ++caps.inflight;
                        caps.cv.notify_all();   // the first idle thread takes it
                    };
                    if (backoff) {
                        if (caps.inflight == 0 && now >= caps.retryAt) issue();
                        ladder.restart(now);
                    } else {
                        // As many calls at once as one takes frame intervals;
                        // a tick with all of them out is skipped.
                        int limit = std::clamp((int)ceil(captureMs * fps / 1000.0), 1, kMaxCaptures);
                        // ...and no more than the slots this run holds plus the
                        // free ones (an earlier run's captures may still hold some).
                        limit = min(limit, g_appConns.freeSlots() + caps.held.load());
                        // Detail: the frame rate is what the link carries. A
                        // capture only when its frame will find a slot free
                        // (none waiting, captures and uploads under the slots),
                        // so a slow link does not make the app capture
                        // full-size frames that are then dropped.
                        bool room = !detail || (pendingFrame.empty() && caps.inflight + uploading < uploadSlots);
                        if (caps.inflight < limit && room) issue();
                        change = ladder.tick(now, liveTarget(), liveCap(), liveNativePx());
                        fps = ladder.fps(liveTarget());
                        // Enough upload slots to keep a frame per interval
                        // going over the round trip, plus one. Detail's large
                        // frames take two: more would only split the link.
                        int slots = std::clamp((int)ceil(ladder.roundTripMs() * fps / 1000.0) + 1, 2,
                                               detail ? 2 : kMaxUploadSlots);
                        if (slots != uploadSlots) {
                            uploadSlots = slots;
                            cv.notify_all();
                        }
                    }
                }
                if (!change.empty()) logNotice("anchorbolt") << change;
                // Pace to the target fps (a backoff checks for its retry time),
                // sleeping in slices so stop stays snappy. A late tick does not
                // bunch up the next ones.
                auto now = chrono::steady_clock::now();
                auto interval = chrono::duration_cast<chrono::steady_clock::duration>(
                    chrono::duration<double>(1.0 / fps));
                next = backoff ? now + chrono::milliseconds(50) : max(next + interval, now);
                while (liveCurrent(gen) && chrono::steady_clock::now() < next) {
                    this_thread::sleep_for(min<chrono::steady_clock::duration>(
                        chrono::milliseconds(10), next - chrono::steady_clock::now()));
                }
            }
            {
                lock_guard<mutex> lock(mu);
                caps.done = true;
            }
            caps.cv.notify_all();
            for (auto& t : workers) t.join();   // a call in flight ends within its timeout
            string reason;
            {
                lock_guard<mutex> lock(mu);
                if (liveGen != gen) return;   // a newer run took over: it logs its own stop
                pendingFrame.clear();
                pendingCrop.clear();
                pendingCropRect = Json();
                pendingWindow = Json();
                reason = stopping ? "shutdown" : liveStopReason;
            }
            eventLog("live stream stopped (" + reason + ")");
            logNotice("anchorbolt") << "live stream stopped (" << reason << ")";
        }

        // One capture thread (index i) of a live run: takes a ticket, asks
        // the app, and hands the frame to the upload slots unless a later one
        // went first. With kCaptureKeepAlive, a ticket goes to an idle thread
        // with an open connection first (the lowest such), so the calls two
        // at a time use the same two connections the whole stream (without
        // it, each call opens and closes its own). A
        // connection is given back (closed) when the health poll or the
        // runner waits for one, or after kCaptureIdle without a ticket (live
        // slowed down); the next ticket opens it again.
        static constexpr chrono::seconds kCaptureIdle{1};
        void captureLoop(Captures& caps, uint64_t gen, int i) {
            AppLink link(opt.port, true);
            auto usedAt = chrono::steady_clock::now();
            // A wait for a slot ends with this run (live stopped, or stop).
            AppConnCancel cancel = [this, gen] { return !liveCurrent(gen); };
            // Slots are taken and given back here only, so caps.held stays
            // this run's count (called without mu).
            auto openSlot = [&](chrono::milliseconds wait) {
                if (link.isOpen()) return true;
                if (!link.open(wait, cancel)) return false;
                ++caps.held;
                return true;
            };
            auto closeSlot = [&](bool yielded) {
                if (!link.isOpen()) return;
                link.close(yielded);
                --caps.held;
            };
            // Between two calls of one capture (tools/list, then the shot; a
            // multi-window retry): the slot goes back and is taken again, so
            // none is held past one call and its read timeout.
            auto reslot = [&] {
                closeSlot(false);
                return openSlot(chrono::seconds(2));
            };
            unique_lock<mutex> lock(mu);
            auto mine = [&] {
                if (caps.done) return true;
                if (caps.tickets.empty()) return false;
                const bool me = caps.linked[i];
                for (int j = 0; j < kMaxCaptures; ++j) {
                    if (j == i || caps.busy[j]) continue;
                    // An idle thread with a connection goes first, then the lowest.
                    if (caps.linked[j] && !me) return false;
                    if (caps.linked[j] == me && j < i) return false;
                }
                return true;
            };
            auto giveBack = [&](bool yielded) {
                lock.unlock();
                closeSlot(yielded);
                lock.lock();
                caps.linked[i] = false;
                caps.cv.notify_all();   // a ticket may now be another thread's
            };
            for (;;) {
                while (!mine()) {
                    if (!link.isOpen()) {
                        caps.cv.wait(lock);
                        continue;
                    }
                    caps.cv.wait_for(lock, chrono::milliseconds(20));
                    if (mine()) break;
                    if (g_appConns.claimYield()) giveBack(true);
                    else if (chrono::steady_clock::now() - usedAt > kCaptureIdle) giveBack(false);
                }
                if (caps.done) break;
                Ticket t = caps.tickets.front();
                caps.tickets.pop_front();
                caps.busy[i] = true;
                if (!caps.tickets.empty()) caps.cv.notify_all();   // the next thread up takes it
                lock.unlock();
                // The issuer counted the room; a waiter that came since goes first.
                bool linked = openSlot(chrono::seconds(2));
                optional<livecrop::Shot> shot;
                bool cropAsked = false, checked = false;
                auto sentAt = chrono::steady_clock::now();
                Json args = {{"format", "jpg"}, {"width", t.width}, {"quality", t.quality}};
                if (linked) {
                    httplib::Client& cli = link.cli(7);
                    cropAsked = addCrop(cli, args, t.width, t.cropQuality, &checked);
                    if (checked) linked = reslot();
                }
                if (linked) {
                    httplib::Client& cli = link.cli(7);
                    sentAt = chrono::steady_clock::now();
                    if (auto r = callTool(cli, "tc_get_screenshot", args, reslot)) {
                        shot = livecrop::parse(*r);
                        if (shot->jpg.empty()) shot.reset();
                    }
                }
                auto now = chrono::steady_clock::now();
                const int64_t capturedAt = unixMs();   // the frame's "at"
                usedAt = now;
                lock.lock();
                --caps.inflight;
                caps.busy[i] = false;
                caps.linked[i] = link.isOpen();
                caps.cv.notify_all();   // a ticket waiting for this thread
                if (link.isOpen()) {
                    bool yielded = g_appConns.claimYield();
                    if (yielded || !kCaptureKeepAlive) giveBack(yielded);
                }
                // No slot in time: the ticket is skipped, not a failed capture
                // (in a backoff, the next one still waits for retryAt).
                if (!linked) {
                    if (caps.backoff) caps.retryAt = now + kLiveBackoff;
                    continue;
                }
                if (shot) {
                    g_appFrameNs = now.time_since_epoch() / chrono::nanoseconds(1);
                    // The app's latency: how many calls overlap. The slowest of
                    // the last ~second, so a call a little over the interval
                    // now and then does not cost a frame.
                    captureLat.push_back(chrono::duration<double, milli>(now - sentAt).count());
                    if (captureLat.size() > kLatencyWindow) captureLat.pop_front();
                    captureMs = *max_element(captureLat.begin(), captureLat.end());
                    tookShot(*shot, cropAsked);
                    if (shot->cropSourceWidth == 0) {
                        shot->cropSourceWidth = shotSrcW;
                        shot->cropSourceHeight = shotSrcH;
                    }
                    if (t.no > caps.delivered && liveGen == gen && liveRunning) {
                        caps.delivered = t.no;
                        // Every slot busy: the newer frame replaces the waiting one.
                        ladder.captured(uploading >= uploadSlots || !pendingFrame.empty());
                        pendingFrame = std::move(shot->jpg);
                        pendingCrop.clear();
                        pendingCropRect = Json();
                        if (cropAsked && !shot->cropJpg.empty() && shot->cropSourceWidth > 0 &&
                            shot->cropSourceHeight > 0) {
                            pendingCrop = std::move(shot->cropJpg);
                            pendingCropRect = {{"x", shot->x}, {"y", shot->y}, {"w", shot->w}, {"h", shot->h},
                                               {"sourceWidth", shot->cropSourceWidth},
                                               {"sourceHeight", shot->cropSourceHeight}};
                        }
                        pendingWindow = windowJson(*shot);
                        pendingNo = ++frameNo;
                        pendingStep = t.step;
                        pendingAt = capturedAt;
                        cv.notify_all();
                    }
                    caps.fails = 0;
                    if (caps.backoff) {
                        caps.backoff = false;
                        logNotice("anchorbolt") << "live view: screenshots work again; back to "
                                                << ladder.fps(liveTarget()) << " fps";
                    }
                } else {
                    if (++caps.fails >= kLiveFailsBeforeBackoff && !caps.backoff) {
                        caps.backoff = true;
                        logWarning("anchorbolt") << "live view: " << caps.fails
                                                 << " screenshot failures in a row (window hidden or not rendering?);"
                                                 << " retrying every " << kLiveBackoff.count() << "s";
                    }
                    if (caps.backoff) caps.retryAt = now + kLiveBackoff;
                }
            }
        }

        // One upload slot (index i; slots from uploadSlots on wait): sends the
        // newest captured frame and takes the reply like a control poll's. A
        // frame with a crop goes as one body (Frames.h): the batch header,
        // the frame, then the crop, so the two stay paired and the ladder
        // times both.
        void uploadLoop(int i) {
            tcx::curl::HttpClient cli;
            cli.setBaseUrl(opt.serverUrl);
            cli.setTimeout(5);
            if (!opt.token.empty()) cli.setBearerToken(opt.token);
            const string path = string(proto::kPrefix) + opt.appId + "/live";
            unique_lock<mutex> lock(mu);
            for (;;) {
                cv.wait(lock, [&] { return stopping || (!pendingFrame.empty() && i < uploadSlots); });
                if (stopping) break;
                string jpg, crop;
                jpg.swap(pendingFrame);
                crop.swap(pendingCrop);
                Json cropRect, window;
                cropRect.swap(pendingCropRect);
                window.swap(pendingWindow);
                uint64_t no = pendingNo;
                int step = pendingStep;
                int64_t at = pendingAt;
                // A detail frame is the window's own size: give it time on a
                // slow link (the others are small enough for 5 s).
                const int timeoutSec = ladder.mode() == LiveMode::Detail ? 30 : 5;
                vector<string> acks(ackPending.begin(), ackPending.end());
                ++uploading;
                lock.unlock();
                string body;
                frames::append(body, dumpSafe(Json{{"proto", proto::kProto}, {"version", proto::venueVersion()},
                                                   {"run", run}, {"uptime", machineUptimeSec()},
                                                   {"ack", acks}}));
                Json fh = {{"frame", no}, {"at", at}, {"step", step}};
                if (!window.is_null()) fh["window"] = window;
                frames::append(body, dumpSafe(fh), jpg);
                if (!crop.empty() && !cropRect.is_null())
                    frames::append(body, dumpSafe(Json{{"crop", cropRect}}), crop);
                cli.setTimeout(timeoutSec);
                auto sentAt = chrono::steady_clock::now();
                auto res = cli.request("POST", path, body, frames::kContentType);
                double ms = chrono::duration<double, milli>(chrono::steady_clock::now() - sentAt).count();
                Json j = Json::parse(res.body, nullptr, false);
                lock.lock();
                --uploading;
                bool ok = res.statusCode == 200 && j.is_object() && j.contains("proto") &&
                          jsafe::i64(j, "proto", -1) == proto::kProto;
                if (!ok) {
                    string why = venueRefusal(res.statusCode, j);
                    if (!why.empty()) noteVersionMismatch("live frames", res.statusCode, why);
                }
                if (!ok && (res.statusCode == 401 || res.statusCode == 403)) {
                    if (!liveRefusedWarned) {   // said once, like the command channel
                        liveRefusedWarned = true;
                        logWarning("anchorbolt") << "live frames: the fleet server refused us (HTTP "
                                                 << res.statusCode << "): check the agent token";
                    }
                } else if (ok) {
                    liveRefusedWarned = false;
                }
                ladder.posted(ms, ok);
                if (ok) {
                    for (auto& id : acks) ackPending.erase(id);
                    takeReply(j);
                }
            }
        }

        static constexpr int kInputTimeoutSec = 2;   // live input: app read timeout
        static constexpr int kInputStaleSec = 3;     // live input older than this is dropped
        static constexpr chrono::seconds kInputRetry{1};   // failing input: probe interval
        static constexpr chrono::seconds kRunnerIdle{1};   // the runner's connection: closed after this idle

        struct Job {
            Json cmd;
            chrono::steady_clock::time_point at;   // when it arrived
        };

        const StartOptions opt;
        const string run;          // this process: serve never hands a command to two runs
        weak_ptr<Core> self;

        mutable mutex mu;          // guards everything below that is not atomic
        bool liveRefusedWarned = false;   // live frames got 401/403 (said once)
        condition_variable cv;
        bool stopping = false;
        chrono::steady_clock::time_point deadline;
        int alive = 0;             // threads still running

        set<string> seen;          // command ids received in this run
        deque<string> seenOrder;   // ...oldest first, bounded
        set<string> ackPending;    // received; the server has not seen the ack yet
        vector<Json> results;      // finished; not delivered yet
        deque<Job> quickJobs;      // received, not run yet: restart, reboot, update, ...
        deque<Job> appJobs;        // ...tool calls and live input (they wait on the app)
        int running = 0;           // commands being run right now
        chrono::steady_clock::time_point fastUntil{}, notBefore{};
        int hintMs = 0;            // the server's pollMs
        bool soloResults = false;  // after a 413: one result per poll until they are out
        size_t maxAcceptedPoll = 0;   // largest control poll body the server took (this process)
        bool bareNext = false;     // the next poll goes without results (re-measure after a 413)

        atomic<bool> liveRunning{false};
        atomic<uint64_t> liveGen{0};
        string liveStopReason;
        atomic<int> liveMaxWidth{control::kLiveDefaultMaxWidth};   // the server's cap
        LiveMode liveModeWant = LiveMode::Balanced;   // the server's live.mode
        bool liveMaxWidthSet = false;   // live.maxWidthSet: serve's cap was set explicitly
        int liveServerMaxW = control::kLiveDefaultMaxWidth;   // live.serverMaxWidth: serve's --live-max-width
        atomic<int64_t> liveWantNs{0};   // last reply that asked for live
        LiveLadder ladder;         // width and quality; kept across streams of this run
        string pendingFrame;       // newest captured frame waiting for a slot
        string pendingCrop;        // ...its crop ("" = none)
        Json pendingCropRect;      // ...the crop's rect and the window in px (null = no crop)
        Json pendingWindow;        // ...the frame's window (null = not known)
        uint64_t pendingNo = 0, frameNo = 0;
        int pendingStep = 0;       // ...and the step it was taken at
        int64_t pendingAt = 0;     // ...and when it was captured (venue unix ms)
        int uploading = 0;         // upload slots with a frame in flight
        int uploadSlots = 2;       // ...slots in use now (2 to kMaxUploadSlots, by the round trip)
        double captureMs = 0;      // a capture's latency: the slowest of captureLat (0 = none yet)
        deque<double> captureLat;  // ...the last kLatencyWindow captures, ms
        // The crop (livecrop): the server's focus, and per app launch whether
        // the app takes `crop` and what its last capture said about the window.
        bool liveFocus = false;
        double liveFocusX = 0, liveFocusY = 0;
        int liveFocusW = 0;   // focus.w: the browser's shown width, device px
        uint64_t cropLaunch = 0;
        int cropAble = -1;         // -1 = not known yet, 0 = no, 1 = yes
        bool cropChecking = false; // a capture thread is asking tools/list
        chrono::steady_clock::time_point cropCheckAt{};   // tools/list retry
        int shotSrcW = 0, shotSrcH = 0;   // the window in px (sourceWidth/Height)
        double shotDpi = 0;

        bool inputFailing = false; // the last live input failed
        chrono::steady_clock::time_point inputRetryAt{};  // failing: next probe
        uint64_t inputFailUp = 0;  // g_appUp when the last input failed
        chrono::steady_clock::time_point liveInputAt{};   // the last live input came in
        uint64_t inputDropped = 0;

        // quick runner only
        optional<chrono::steady_clock::time_point> lastRemoteRestart;
        // app runner only (no lock): its connection to the app, when it was
        // last used and when it last carried live input
        AppLink runnerLink{opt.port, false};
        atomic<bool> stopFlag{false};   // stopping, readable without mu (a slot wait's cancel)
        chrono::steady_clock::time_point runnerUsedAt{}, runnerInputAt{};
    };

    shared_ptr<Core> core_;
};

bool parseArgs(const vector<string>& args, StartOptions& opt) {
    for (size_t i = 0; i < args.size(); ++i) {
        const string& a = args[i];
        auto next = [&](const char* flag) -> optional<string> {
            if (i + 1 >= args.size()) {
                cerr << "anchorbolt agent: " << flag << " needs a value" << endl;
                return nullopt;
            }
            return args[++i];
        };
        if      (a == "--cwd")      { auto v = next("--cwd");      if (!v) return false; opt.cwd = *v; }
        else if (a == "--log-dir")  { auto v = next("--log-dir");  if (!v) return false; opt.logDir = *v; }
        else if (a == "--port")     { auto v = next("--port");     if (!v) return false; opt.port = stoi(*v); opt.portExplicit = true; }
        else if (a == "--grace")    { auto v = next("--grace");    if (!v) return false; opt.graceSec = stoi(*v); }
        else if (a == "--watchdog-timeout") { auto v = next("--watchdog-timeout"); if (!v) return false; opt.watchdogTimeoutSec = stoi(*v); }
        else if (a == "--log-keep") { auto v = next("--log-keep"); if (!v) return false; opt.logKeepDays = stoi(*v); opt.logKeepSet = true; }
        else if (a == "--spool-keep") { auto v = next("--spool-keep"); if (!v) return false; opt.spoolKeepDays = stoi(*v); }
        else if (a == "--spool-max-mb") { auto v = next("--spool-max-mb"); if (!v) return false; opt.spoolMaxMB = stoi(*v); opt.spoolMaxSet = true; }
        else if (a == "--no-disk") { opt.noDisk = true; }
        else if (a == "--server")   { auto v = next("--server");   if (!v) return false; opt.serverUrl = *v; }
        else if (a == "--no-server") { opt.noServer = true; }
        else if (a == "--token")    { auto v = next("--token");    if (!v) return false; opt.token = *v; }
        else if (a == "--token-file") {
            auto v = next("--token-file");
            if (!v) return false;
            ifstream tin(*v);
            string tok;
            if (!tin || !getline(tin, tok)) {
                cerr << "anchorbolt start: cannot read token file " << *v << endl;
                return false;
            }
            while (!tok.empty() && (tok.back() == '\r' || tok.back() == ' ')) tok.pop_back();
            opt.token = tok;
        }
        else if (a == "--pair")     { auto v = next("--pair");     if (!v) return false; opt.pairCode = *v; opt.pairCodeSet = true; }
        else if (a == "--ws-port" || a == "--ws-url") {
            // 0.9.x: the WebSocket command channel. Gone in 0.10.0 (commands
            // ride HTTP to --server); accepted and ignored so an autostart
            // entry that still passes it keeps supervising.
            auto v = next(a.c_str()); if (!v) return false;
            cerr << "anchorbolt start: " << a << " is ignored (0.10.0 has no WebSocket;"
                    " commands go over HTTP to the --server URL)" << endl;
        }
        else if (a == "--deny-update")   { opt.denyUpdate = true; }
        else if (a == "--deny-reboot")   { opt.denyReboot = true; }
        else if (a == "--no-screenshots") { opt.noScreenshots = true; }
        else if (a == "--mcp-token")     { opt.mcpToken = true; }
        else if (a == "--thumb-interval") { auto v = next("--thumb-interval"); if (!v) return false; opt.thumbIntervalSec = stoi(*v); }
        else if (a == "--thumb-width")    { auto v = next("--thumb-width");    if (!v) return false; opt.thumbWidth = stoi(*v); }
        else if (a == "--thumb-quality")  { auto v = next("--thumb-quality");  if (!v) return false; opt.thumbQuality = stoi(*v); }
        else if (a == "--config") { ++i; /* consumed in the pre-pass */ }
        else if (a == "-p" || a == "--path") { auto v = next("-p"); if (!v) return false; opt.runPath = *v; }
        else if (a == "--") {
            // Everything after -- goes to the app verbatim.
            opt.appArgs.assign(args.begin() + i + 1, args.end());
            break;
        }
        else {
            cerr << "anchorbolt start: unexpected argument '" << a
                 << "' (use -p <path> for the app, app arguments go after --)" << endl;
            return false;
        }
    }
    return true;
}

// Resolve what the user pointed at — a binary, a .app bundle, or a TrussC
// project directory (mirrors trusscli's layout: bin/<name>.app on macOS,
// bin/<name> elsewhere). Empty input means the current directory, so a bare
// `anchorbolt start` inside a project just works. `tried` collects the
// locations probed, for the error message.
fs::path resolveApp(fs::path input, vector<string>& tried) {
    error_code ec;
    if (input.empty()) input = fs::current_path(ec);
    input = fs::absolute(input, ec);

    if (fs::is_regular_file(input, ec)) return input;

    auto bundleBinary = [&](const fs::path& app) -> fs::path {
        fs::path inner = app / "Contents" / "MacOS" / app.stem();
        tried.push_back(inner.string());
        error_code e2;
        return fs::is_regular_file(inner, e2) ? inner : fs::path{};
    };

    if (input.extension() == ".app" && fs::is_directory(input, ec)) {
        return bundleBinary(input);
    }
    if (fs::is_directory(input, ec)) {
        // Candidate file names: the name trussc_app() recorded in the build
        // cache (local.cmake's TC_OUTPUT_NAME renames the executable), then
        // the folder name for projects that never recorded one.
        vector<string> names;
        for (const char* bd : {"build-linux", "build-windows", "build-macos"}) {
            ifstream cache(input / bd / "CMakeCache.txt");
            string line;
            while (getline(cache, line)) {
                if (line.rfind("TC_APP_OUTPUT_NAME:", 0) != 0) continue;
                size_t eq = line.find('=');
                if (eq != string::npos && eq + 1 < line.size()) {
                    string n = line.substr(eq + 1);
                    while (!n.empty() && isspace((unsigned char)n.back())) n.pop_back();
                    if (!n.empty() && find(names.begin(), names.end(), n) == names.end())
                        names.push_back(n);
                }
                break;
            }
        }
        string folder = input.filename().string();
        if (find(names.begin(), names.end(), folder) == names.end()) names.push_back(folder);

        for (const string& name : names) {
            if (fs::path p = bundleBinary(input / "bin" / (name + ".app")); !p.empty()) return p;
#ifdef _WIN32
            fs::path exe = input / "bin" / (name + ".exe");
            tried.push_back(exe.string());
            if (fs::is_regular_file(exe, ec)) return exe;
#endif
            fs::path flat = input / "bin" / name;
            tried.push_back(flat.string());
            if (fs::is_regular_file(flat, ec)) return flat;
        }
        // Last resort: exactly one .app in bin/ (project dir renamed etc.)
        fs::path onlyApp;
        for (auto& e : fs::directory_iterator(input / "bin", ec)) {
            if (e.path().extension() == ".app" && fs::is_directory(e.path(), ec)) {
                if (!onlyApp.empty()) { onlyApp.clear(); break; }  // ambiguous
                onlyApp = e.path();
            }
        }
        if (!onlyApp.empty()) {
            if (fs::path p = bundleBinary(onlyApp); !p.empty()) return p;
        }
    } else {
        tried.push_back(input.string());
    }
    return {};
}

// Config file: JSON with comments allowed. Loaded BEFORE flags, so flags win.
// The token itself is deliberately NOT a config key — configs get committed
// to git; secrets live in `tokenFile` (a path) or the ANCHORBOLT_TOKEN env.
bool loadConfig(const fs::path& path, StartOptions& opt) {
    ifstream in(path);
    if (!in) {
        cerr << "anchorbolt start: cannot read config " << path.string() << endl;
        return false;
    }
    Json c;
    try {
        c = Json::parse(in, nullptr, /*allow_exceptions=*/true, /*ignore_comments=*/true);
    } catch (const std::exception& e) {
        cerr << "anchorbolt start: config parse error in " << path.string()
             << ": " << e.what() << endl;
        return false;
    }
    if (c.contains("token")) {
        cerr << "anchorbolt start: config contains a 'token' key - refusing to read it.\n"
             << "Configs end up in git; put the token in a separate file and point\n"
             << "'tokenFile' at it (or use the ANCHORBOLT_TOKEN env var)." << endl;
    }
    if (c.contains("app")) {
        // Relative app paths resolve next to the config file, not our cwd.
        fs::path a = c["app"].get<string>();
        opt.runPath = (a.is_absolute() ? a : path.parent_path() / a).string();
    }
    if (c.contains("args") && c["args"].is_array()) {
        opt.appArgs.clear();
        for (auto& a : c["args"]) opt.appArgs.push_back(a.get<string>());
    }
    opt.cwd       = c.value("cwd", opt.cwd);
    // No "id" or "server" key: id is server-assigned (from the token); the
    // fleet URL is persisted in the private token file so it belongs to the
    // installation, not the repo — like a git remote, not part of the commit.
    // Use --server (once) or --no-server to opt out of joining a fleet.
    if (c.contains("server")) {
        cerr << "anchorbolt start: config's 'server' key is no longer read.\n"
             << "The fleet URL is remembered per-install in the token file;\n"
             << "pass --server <url> once (or --no-server) instead." << endl;
    }
    if (c.contains("port")) { opt.port = c["port"].get<int>(); opt.portExplicit = true; }
    for (const char* k : {"wsPort", "wsUrl"}) {
        if (c.contains(k))
            cerr << "anchorbolt start: config key '" << k << "' is ignored (0.10.0 has no"
                    " WebSocket; commands go over HTTP to the fleet server URL)" << endl;
    }
    opt.denyUpdate   = c.value("denyUpdate", opt.denyUpdate);
    opt.denyReboot   = c.value("denyReboot", opt.denyReboot);
    opt.noScreenshots = c.value("noScreenshots", opt.noScreenshots);
    opt.noDisk    = c.value("noDisk", opt.noDisk);
    opt.mcpToken  = c.value("mcpToken", opt.mcpToken);
    if (c.contains("update") && c["update"].is_array()) {
        opt.updateCmds.clear();
        for (auto& u : c["update"]) opt.updateCmds.push_back(u.get<string>());
        opt.updateCustom = true;
    }
    opt.graceSec  = c.value("grace", opt.graceSec);
    opt.watchdogTimeoutSec = c.value("watchdogTimeout", opt.watchdogTimeoutSec);
    if (c.contains("log") && c["log"].is_object()) {
        auto& l = c["log"];
        opt.logDir      = l.value("dir", opt.logDir);
        opt.logKeepDays = l.value("keepDays", opt.logKeepDays);
        if (l.contains("keepDays")) opt.logKeepSet = true;
    }
    if (c.contains("spool") && c["spool"].is_object()) {
        auto& sp = c["spool"];
        opt.spoolKeepDays = sp.value("keepDays", opt.spoolKeepDays);
        opt.spoolMaxMB    = sp.value("maxMB", opt.spoolMaxMB);
        if (sp.contains("maxMB")) opt.spoolMaxSet = true;
    }
    if (c.contains("thumb") && c["thumb"].is_object()) {
        auto& t = c["thumb"];
        opt.thumbIntervalSec = t.value("interval", opt.thumbIntervalSec);
        opt.thumbWidth       = t.value("width", opt.thumbWidth);
        opt.thumbQuality     = t.value("quality", opt.thumbQuality);
    }
    // "notify" is the user-facing key (matches the dashboard's Notify tab and
    // the server's notify.json); "sinks" — the engine's internal name — keeps
    // working so existing configs don't break.
    if (c.contains("notify")) {
        opt.sinks = parseSinks(c["notify"], path.parent_path());
    } else if (c.contains("sinks")) {
        opt.sinks = parseSinks(c["sinks"], path.parent_path());
    }
    if (c.contains("tokenFile")) {
        // Relative paths resolve next to the config file, not our cwd.
        fs::path tf = path.parent_path() / fs::path(c["tokenFile"].get<string>());
        ifstream tin(tf);
        string tok;
        if (tin && getline(tin, tok)) {
            while (!tok.empty() && (tok.back() == '\r' || tok.back() == ' ')) tok.pop_back();
            opt.token = tok;
        } else {
            cerr << "anchorbolt start: cannot read tokenFile " << tf.string() << endl;
            return false;
        }
    }
    opt.configPath = fs::absolute(path).string();
    logNotice("anchorbolt") << "config loaded: " << path.string();
    return true;
}

// Where the paired identity persists: ALWAYS the platform-private state dir
// (~/Library/Logs/anchorbolt/<key>, %LOCALAPPDATA%\anchorbolt\<key>, etc.),
// never next to the config or the --log-dir — those can live inside a git
// repo, and this file holds a token (the exact leak the config 'token' ban
// guards against). The location is keyed by the BINARY NAME (stable across
// the pairing run and later restarts); the server-assigned id lives INSIDE
// the file. Read back on later (non-pair) runs as the lowest-priority token
// source, so an app keeps its token across restarts.
fs::path platformLogDir(const string& appId);  // defined below

fs::path pairTokenFile(const fs::path& runPath) {
    // Key by binary name + a hash of the absolute path, so two same-named apps
    // installed at different paths get distinct token files (no cross-adoption
    // of one app's id/token by another). The name stays in the dir for
    // readability; the full path is also written into the JSON so a human can
    // tell which install a file belongs to. FNV-1a (not std::hash) so the key
    // is stable across builds and platforms — a moved install re-pairs, which
    // is the intended behavior.
    string key = runPath.stem().string();
    for (char& c : key)
        if (!isalnum((unsigned char)c) && c != '-' && c != '_' && c != '.') c = '-';
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : runPath.string()) { h ^= c; h *= 1099511628211ull; }
    char hex[17];
    snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)h);
    return platformLogDir(key + "-" + hex) / "anchorbolt.token.json";
}

// A persisted identity for one app install: {id, token, server, path}. Empty
// fields mean "not saved". `server` is the last fleet this install was paired
// with — used to (a) auto-fill --server on plain restarts and (b) refuse to
// reuse a token against a *different* --server without an explicit re-pair.
struct SavedIdentity {
    string appId;
    string token;
    string serverUrl;
    bool   loaded = false;   // false = file didn't exist / didn't parse
};

SavedIdentity loadPairTokenFile(const fs::path& file) {
    SavedIdentity s;
    ifstream in(file);
    if (!in) return s;
    Json j;
    try { j = Json::parse(in); } catch (...) { return s; }
    s.loaded = true;
    if (j.contains("id")     && j["id"].is_string())     s.appId     = j["id"].get<string>();
    if (j.contains("token")  && j["token"].is_string())  s.token     = j["token"].get<string>();
    if (j.contains("server") && j["server"].is_string()) s.serverUrl = j["server"].get<string>();
    return s;
}

// Write {id, token, server, path} atomically (0600). Server is stored so a
// plain `anchorbolt start` can reconnect to the same fleet on its own, and
// so a later --server that disagrees can prompt for a re-pair.
bool savePairTokenFile(const fs::path& file, const string& appId,
                       const string& token, const string& serverUrl,
                       const fs::path& runPath) {
    error_code ec;
    fs::create_directories(file.parent_path(), ec);
    Json j = {{"id", appId}, {"token", token}, {"path", runPath.string()}};
    if (!serverUrl.empty()) j["server"] = serverUrl;
    // Created owner-only from the start (no window where it is world-readable).
    if (!fileutil::writeAtomic(file, j.dump(2) + "\n")) return false;
    return fs::exists(file, ec);
}

// Why a bootstrap request (pair, whoami) failed, for the person at the
// terminal: the server's message, or what a 404 or no answer means.
string bootstrapError(const string& what, const string& serverUrl, const tcx::curl::HttpResponse& res) {
    if (res.statusCode == 0) return "server " + serverUrl + " unreachable";
    Json j = Json::parse(res.body, nullptr, false);
    string why = venueRefusal(res.statusCode, j);
    if (why.empty()) why = replyError(j, res.body);
    return what + " failed (HTTP " + to_string(res.statusCode) + "): " + why;
}

// Ask the fleet server which id this agent token authenticates (POST
// /api/v/whoami). Lets an app run with just its token and no client-side id.
// On failure, err says why (a bad token, another version, no /api/v).
optional<string> resolveIdFromServer(const string& serverUrl, const string& token, string& err) {
    tcx::curl::HttpClient cli;
    cli.setBaseUrl(serverUrl);
    cli.setTimeout(5);
    cli.setBearerToken(token);
    auto res = cli.request("POST", string(proto::kPrefix) + "whoami",
                           dumpSafe(Json{{"proto", proto::kProto}, {"version", proto::venueVersion()}}),
                           "application/json");
    if (res.statusCode != 200) {
        err = bootstrapError("whoami", serverUrl, res);
        if (res.statusCode == 401) err += " (the token is revoked, or --server is another fleet server)";
        return nullopt;
    }
    Json j = Json::parse(res.body, nullptr, false);
    string id = jsafe::str(j, "app");
    if (id.empty()) { err = "whoami reply without an app id"; return nullopt; }
    // The id names this venue's state dir: only what serve itself accepts.
    if (!proto::validId(id)) {
        err = "whoami reply has an invalid app id ([A-Za-z0-9._-]{1,64} expected): is --server a fleet server?";
        return nullopt;
    }
    return id;
}

// Redeem a 6-digit pairing code at the fleet server for this app's
// server-assigned id + agent token. Fills opt on success; sets err otherwise.
bool redeemPairCode(const string& serverUrl, const string& code,
                    StartOptions& opt, string& err) {
    tcx::curl::HttpClient cli;
    cli.setBaseUrl(serverUrl);
    cli.setTimeout(5);
    auto res = cli.request("POST", string(proto::kPrefix) + "pair",
                           dumpSafe(Json{{"proto", proto::kProto}, {"version", proto::venueVersion()},
                                         {"code", code}}),
                           "application/json");
    if (res.statusCode != 200) {
        err = bootstrapError("pairing", serverUrl, res);
        return false;
    }
    Json pr = Json::parse(res.body, nullptr, false);
    if (!pr.is_object()) { err = "pairing response was not JSON"; return false; }
    opt.appId = jsafe::str(pr, "app");
    opt.token = jsafe::str(pr, "token");
    if (opt.appId.empty() || opt.token.empty()) {
        err = "pairing response missing app/token";
        return false;
    }
    // The id names this venue's state dir: only what serve itself accepts.
    if (!proto::validId(opt.appId)) {
        err = "pairing reply has an invalid app id (" + to_string(opt.appId.size()) +
              " chars; [A-Za-z0-9._-]{1,64} expected): is --server a fleet server?";
        opt.appId.clear();
        opt.token.clear();
        return false;
    }
    return true;
}

} // namespace startimpl

// Declared in SysUtil.h; deploy, autostart and kiosk use it too.
bool sysutil::stdinIsTty() {
#ifdef _WIN32
    // Only a real Win32 console (cmd.exe / PowerShell) counts as interactive.
    // git-bash/mintty pipes stdin to native programs over an MSYS pty, where a
    // blocking getline can't consume typed lines (the classic "needs winpty"
    // case) — treating it as a TTY only produces a hang, so we deliberately
    // report non-interactive there and the caller prints the --pair hint.
    // _isatty() is not enough: it is true for any character device, NUL
    // included, so `< NUL` would look interactive and then hit EOF.
    // GetConsoleMode succeeds only on a console input handle.
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    return h != nullptr && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode) != 0;
#else
    return isatty(STDIN_FILENO) != 0;
#endif
}

namespace startimpl {

bool isPairCode(const string& code) {
    return code.size() == 6 &&
           all_of(code.begin(), code.end(), [](char c){ return c >= '0' && c <= '9'; });
}

// Interactive onboarding: with a terminal attached, ask for a 6-digit pairing
// code (redeemed immediately) or an agent token (validated later by whoami).
// Fills opt.token (+ opt.appId for the pairing path). Never called without a
// TTY, so systemd/launchd runs stay non-interactive.
//
// `intro` prints once above the prompt (empty = default onboarding message).
// An empty FIRST line is treated as cancel — the caller keeps any existing
// saved identity untouched. Later empty lines just re-prompt.
bool promptOnboard(StartOptions& opt, const string& intro = "") {
    if (!intro.empty()) cout << intro << flush;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (intro.empty()) {
            cout << "This app has no token yet. Enter a 6-digit pairing code from the\n"
                    "dashboard, or paste an agent token (tc-...): " << flush;
        } else {
            cout << (attempt == 0 ? "Code or token (empty to cancel): "
                                  : "Try again (empty to cancel): ") << flush;
        }
        string line;
        if (!getline(cin, line)) return false;  // EOF / closed stdin
        // Trim surrounding whitespace.
        size_t a = line.find_first_not_of(" \t\r\n");
        size_t b = line.find_last_not_of(" \t\r\n");
        line = (a == string::npos) ? "" : line.substr(a, b - a + 1);
        if (line.empty()) {
            if (attempt == 0) return false;  // cancel: leave any saved identity intact
            continue;
        }

        if (isPairCode(line)) {
            string err;
            if (redeemPairCode(opt.serverUrl, line, opt, err)) {
                logNotice("anchorbolt") << "paired as '" << opt.appId << "'";
                return true;
            }
            cerr << "  " << err << " - try again" << endl;
        } else {
            opt.token = line;   // whoami validates it and resolves the id next
            return true;
        }
    }
    cerr << "anchorbolt start: no valid code or token entered" << endl;
    return false;
}

// Platform-conventional log home (CWD-relative defaults break under
// launchd/systemd, whose cwd is /). --log-dir / config log.dir override.
fs::path platformLogDir(const string& appId) {
    return datadir::stateBase() / appId;   // one platform-dir definition (DataDir.h)
}

// Can we bind this port right now? Checks BOTH loopback stacks: older TrussC
// apps bound "localhost", which resolves to ::1 on some systems and
// 127.0.0.1 on others — two apps once coexisted on one port by taking one
// stack each, and health polls then reached a random one of them.
// (POSIX: SO_REUSEADDR matches how the app's own HTTP server binds, so
// TIME_WAIT leftovers don't read as "busy". Windows: SO_REUSEADDR would let
// the probe bind OVER a live listener, so it stays off there.)
#ifdef _WIN32

bool portFree(int port) {
    auto probe = [port](int family) -> bool {
        SOCKET s = ::socket(family, SOCK_STREAM, 0);
        if (s == INVALID_SOCKET) return true;  // stack unavailable -> not our problem
        bool ok;
        if (family == AF_INET) {
            sockaddr_in a4{};
            a4.sin_family = AF_INET;
            a4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a4.sin_port = htons((u_short)port);
            ok = ::bind(s, (sockaddr*)&a4, sizeof(a4)) == 0;
        } else {
            int yes = 1;
            setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&yes, sizeof(yes));
            sockaddr_in6 a6{};
            a6.sin6_family = AF_INET6;
            a6.sin6_addr = in6addr_loopback;
            a6.sin6_port = htons((u_short)port);
            ok = ::bind(s, (sockaddr*)&a6, sizeof(a6)) == 0;
        }
        closesocket(s);
        return ok;
    };
    return probe(AF_INET) && probe(AF_INET6);
}

#else

bool portFree(int port) {
    int yes = 1;

    int s4 = socket(AF_INET, SOCK_STREAM, 0);
    if (s4 >= 0) {
        setsockopt(s4, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        sockaddr_in a4{};
        a4.sin_family = AF_INET;
        a4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a4.sin_port = htons((uint16_t)port);
        bool ok = ::bind(s4, (sockaddr*)&a4, sizeof(a4)) == 0;
        close(s4);
        if (!ok) return false;
    }

    int s6 = socket(AF_INET6, SOCK_STREAM, 0);
    if (s6 >= 0) {
        setsockopt(s6, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, &yes, sizeof(yes));
        sockaddr_in6 a6{};
        a6.sin6_family = AF_INET6;
        a6.sin6_addr = in6addr_loopback;
        a6.sin6_port = htons((uint16_t)port);
        bool ok = ::bind(s6, (sockaddr*)&a6, sizeof(a6)) == 0;
        close(s6);
        if (!ok) return false;
    }
    return true;
}

#endif

// Port reservation across concurrent supervisors on ONE machine. A bind-probe
// alone races: several `anchorbolt start` launched together each probe 47777,
// all see it free (no app has bound yet), all inject the same MCP port, and
// health polls then hit the wrong app (pid mismatch -> restart storm). An OS
// advisory lock on a per-port lockfile serializes the choice: the first
// supervisor to lock a port owns it for its whole lifetime (the lock releases
// on process exit / fd close), so the next one deterministically moves on.
struct PortLock {
#ifdef _WIN32
    HANDLE h = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
#endif
};
std::vector<PortLock> g_portLocks;  // held for the process lifetime

bool reservePort(int port) {
    fs::path lf = fs::temp_directory_path() /
                  ("anchorbolt-port-" + std::to_string(port) + ".lock");
#ifdef _WIN32
    HANDLE h = CreateFileA(lf.string().c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) return true;  // can't lock -> don't block use
    OVERLAPPED ov{};
    if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                    0, 1, 0, &ov)) {
        CloseHandle(h);
        return false;  // another supervisor holds this port
    }
    g_portLocks.push_back({h});
    return true;
#else
    // CLOEXEC: the app must not inherit the lock, or a port would stay
    // reserved after its supervisor is gone. (On Windows the handle is not
    // inheritable: CreateFileA without SECURITY_ATTRIBUTES.)
    int fd = ::open(lf.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return true;  // can't lock -> don't block use
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return false;  // EWOULDBLOCK: another supervisor holds this port
    }
    g_portLocks.push_back({fd});
    return true;
#endif
}

void releaseLastPortLock() {
    if (g_portLocks.empty()) return;
#ifdef _WIN32
    if (g_portLocks.back().h != INVALID_HANDLE_VALUE) CloseHandle(g_portLocks.back().h);
#else
    if (g_portLocks.back().fd >= 0) ::close(g_portLocks.back().fd);
#endif
    g_portLocks.pop_back();
}

// Default port taken (another anchorbolt on this machine) -> scan upward so
// a second bare `anchorbolt start` just works. An EXPLICIT --port is a
// contract: fail loudly instead of silently moving. reservePort() serializes
// concurrent supervisors; portFree() then rules out a non-anchorbolt process.
int choosePort(const StartOptions& opt) {
    if (opt.portExplicit) {
        if (!reservePort(opt.port)) return -1;      // another supervisor owns it
        if (portFree(opt.port)) return opt.port;
        releaseLastPortLock();                      // a foreign process has it
        return -1;
    }
    for (int p = opt.port; p < opt.port + 100; ++p) {
        if (!reservePort(p)) continue;              // owned by another supervisor
        if (portFree(p)) return p;
        releaseLastPortLock();                      // foreign process; give it back
    }
    return -1;
}

// One supervisor per app install. Two `anchorbolt start` for the same binary
// (one from autostart, one typed by hand) would each launch the app, fight
// over its window and push as the same fleet identity. An OS lock on a file
// next to the identity settles it: the lock goes away with the process, so a
// crashed supervisor never leaves a stale lock behind. Returns false only when
// another live supervisor holds it; any other failure lets start go ahead.
// `holder` gets the pid recorded by the supervisor that holds it (POSIX).
bool lockSupervisor(const fs::path& lockFile, string& holder, bool noDisk) {
    error_code ec;
    fs::create_directories(lockFile.parent_path(), ec);
    if (!noDisk && !ec && !msginbox::create(lockFile.parent_path() / "inbox", ec))
        logWarning("anchorbolt") << "could not create send-message inbox: " << ec.message();
#ifdef _WIN32
    // Not inheritable (no SECURITY_ATTRIBUTES), so the app never holds it.
    HANDLE h = CreateFileW(lockFile.wstring().c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return true;
    OVERLAPPED ov{};
    if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov)) {
        CloseHandle(h);
        return false;
    }
    (void)holder;
    return true;   // handle kept open for the process lifetime
#else
    // CLOEXEC: the app must not inherit the lock, or it would outlive us.
    int fd = ::open(lockFile.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return true;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        char buf[32] = {};
        ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
        if (n > 0) holder = string(buf, (size_t)n);
        while (!holder.empty() && isspace((unsigned char)holder.back())) holder.pop_back();
        ::close(fd);
        return false;
    }
    string pid = to_string(getpid()) + "\n";
    if (::ftruncate(fd, 0) == 0) (void)!::write(fd, pid.data(), pid.size());
    return true;   // fd kept open for the process lifetime
#endif
}

// --- child process control (platform layer) -----------------------------------
// Proc + spawnApp / appExited / pollExit / terminateApp / closeProc.
// Everything OS-specific lives here.
//
// With an empty log file the app gets TRUSSC_LOG_FILE="" (no log file). A
// non-empty mcpToken is set as TRUSSC_MCP_TOKEN (--mcp-token). If the
// store captures app output (--no-disk with a server), the app's stdout and
// stderr go into a pipe that a detached reader thread hands to the store
// until the app (and anything it started) has closed it.

atomic<int> g_outputReaders{0};   // reader threads still running

// Wait briefly for the readers to take the last output of an app that has
// just exited (before the final log push).
void waitOutputReaders(int ms) {
    auto until = chrono::steady_clock::now() + chrono::milliseconds(ms);
    while (g_outputReaders.load() > 0 && chrono::steady_clock::now() < until)
        this_thread::sleep_for(chrono::milliseconds(20));
}

#ifdef _WIN32

struct Proc {
    HANDLE process = nullptr;
    HANDLE job = nullptr;
    DWORD  pid = 0;
    bool valid() const { return process != nullptr; }
};

// CreateProcess with the ops env injected (children inherit our environment).
// The child goes into a job object with KILL_ON_JOB_CLOSE, so the whole app
// process tree dies with the supervisor — no orphaned fullscreen window left
// on the venue machine if anchorbolt itself is killed.
// Output capture: the pipe's write end is the only handle the child inherits
// (PROC_THREAD_ATTRIBUTE_HANDLE_LIST), so no socket or lock of ours leaks in.
Proc spawnApp(const StartOptions& opt, const string& logFile, VenueStore* capture,
              const string& mcpToken) {
    Proc p;
    _putenv_s("TRUSSC_MCP", "1");
    _putenv_s("TRUSSC_MCP_PORT", to_string(opt.port).c_str());
    _putenv_s("TRUSSC_LOG_FILE", logFile.c_str());   // "" removes it: no log file
    // --mcp-token: this launch's token. Otherwise the variable is left as is
    // (an inherited one reaches the app unchanged).
    if (!mcpToken.empty()) _putenv_s("TRUSSC_MCP_TOKEN", mcpToken.c_str());
    string cmdLine = "\"" + opt.runPath + "\"";
    for (const auto& a : opt.appArgs) cmdLine += " \"" + a + "\"";
    vector<char> cl(cmdLine.begin(), cmdLine.end());
    cl.push_back('\0');

    HANDLE rd = nullptr, wr = nullptr;
    if (capture && capture->capturesAppOutput()) {
        SECURITY_ATTRIBUTES sa{(DWORD)sizeof(sa), nullptr, TRUE};
        if (!CreatePipe(&rd, &wr, &sa, 0)) {
            logWarning("anchorbolt") << "cannot capture the app's output (CreatePipe failed);"
                                        " its log is not kept this run";
            rd = wr = nullptr;
        } else {
            SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        }
    }
    STARTUPINFOEXA si{};
    si.StartupInfo.cb = sizeof(STARTUPINFOA);
    vector<char> attrBuf;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = nullptr;
    DWORD flags = CREATE_SUSPENDED;   // join the job BEFORE it runs
    if (wr) {
        si.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = nullptr;
        si.StartupInfo.hStdOutput = wr;
        si.StartupInfo.hStdError = wr;
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        attrBuf.resize(size);
        attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attrBuf.data();
        bool listInit = InitializeProcThreadAttributeList(attrs, 1, 0, &size) != FALSE;
        if (listInit &&
            UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                      &wr, sizeof(HANDLE), nullptr, nullptr)) {
            si.lpAttributeList = attrs;
            si.StartupInfo.cb = sizeof(STARTUPINFOEXA);
            flags |= EXTENDED_STARTUPINFO_PRESENT;
        } else {
            // No handle list: do not hand the child handles it cannot inherit.
            if (listInit) DeleteProcThreadAttributeList(attrs);
            attrs = nullptr;
            si.StartupInfo.dwFlags &= ~STARTF_USESTDHANDLES;
            si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = nullptr;
            logWarning("anchorbolt") << "cannot capture the app's output (handle list failed);"
                                        " its log is not kept this run";
        }
    }
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessA(opt.runPath.c_str(), cl.data(), nullptr, nullptr,
                             (wr && attrs) ? TRUE : FALSE, flags, nullptr,
                             opt.cwd.empty() ? nullptr : opt.cwd.c_str(),
                             &si.StartupInfo, &pi);
    if (attrs) DeleteProcThreadAttributeList(attrs);
    if (wr) CloseHandle(wr);   // the child holds its own copy
    if (!ok) {
        if (rd) CloseHandle(rd);
        return p;  // invalid -> caller gives up (bad path is the usual cause)
    }
    p.job = CreateJobObjectA(nullptr, nullptr);
    if (p.job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(p.job, JobObjectExtendedLimitInformation, &li, sizeof(li));
        AssignProcessToJobObject(p.job, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    p.process = pi.hProcess;
    p.pid = pi.dwProcessId;
    if (rd && !attrs) {
        CloseHandle(rd);   // no handle list: the child was not given the pipe
    } else if (rd) {
        ++g_outputReaders;
        uint64_t run = capture->beginAppRun();
        thread([rd, capture, run]() {
            char buf[8192];
            DWORD n = 0;
            // A zero-byte write reads as success with n == 0: keep reading;
            // only a failure (the write end closed) ends it.
            while (ReadFile(rd, buf, sizeof(buf), &n, nullptr))
                if (n > 0) capture->appOutput(buf, n, false, run);
            capture->appOutput(nullptr, 0, true, run);
            CloseHandle(rd);
            --g_outputReaders;
        }).detach();
    }
    return p;
}

// Observe only: pollExit owns the exit status and reporting.
bool appExited(const Proc& p) {
    return WaitForSingleObject(p.process, 0) == WAIT_OBJECT_0;
}

// Exited? Fills `how` for the event log; giveUp = unrecoverable, stop retrying.
bool pollExit(Proc& p, string& how, bool& giveUp) {
    if (WaitForSingleObject(p.process, 0) != WAIT_OBJECT_0) return false;
    DWORD code = 0;
    GetExitCodeProcess(p.process, &code);
    how = "app exited (code " + to_string((unsigned long)code) + ")";
    giveUp = false;
    return true;
}

// WM_CLOSE to the app's top-level windows first (a clean quit request — the
// sokol window handles it), then TerminateProcess. Windows has no SIGTERM.
//
// At the end of the session (g_sessionEnd) the app gets kSessionEndCloseMs
// instead, and if it is still running then it is released, not killed: out
// of the job's kill-on-close, so it outlives us and Windows ends it with its
// own session-end messages and timeouts, as it would without a supervisor.
void terminateApp(Proc& p) {
    struct Ctx { DWORD pid; };
    Ctx ctx{p.pid};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        DWORD wpid = 0;
        GetWindowThreadProcessId(h, &wpid);
        if (wpid == ((Ctx*)lp)->pid) PostMessageA(h, WM_CLOSE, 0, 0);
        return TRUE;
    }, (LPARAM)&ctx);
    if (g_sessionEnd) {
        if (WaitForSingleObject(p.process, kSessionEndCloseMs) == WAIT_OBJECT_0) return;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};   // no KILL_ON_JOB_CLOSE
        bool released = !p.job || SetInformationJobObject(p.job, JobObjectExtendedLimitInformation,
                                                          &li, sizeof(li));
        string msg = released
            ? "app still running " + to_string(kSessionEndCloseMs) +
              " ms into the session end: left for Windows to end, not killed"
            : "app still running at the session end and could not be released from its job"
              " (error " + to_string(GetLastError()) + "): it ends with us";
        logNotice("anchorbolt") << msg;
        eventLog(msg);
        return;
    }
    if (WaitForSingleObject(p.process, 5000) != WAIT_OBJECT_0) {
        logWarning("anchorbolt") << "app ignored WM_CLOSE for 5s; terminating";
        TerminateProcess(p.process, 1);
        WaitForSingleObject(p.process, 2000);
    }
}

// Closing the job handle fires KILL_ON_JOB_CLOSE for any leftover children.
void closeProc(Proc& p) {
    if (p.process) CloseHandle(p.process);
    if (p.job) CloseHandle(p.job);
    p = Proc{};
}

// --- Windows: stopping with the session ---------------------------------------
// start is a console program that loads user32, so Windows treats it as a GUI
// program at logoff and shutdown: its console handler gets CTRL_CLOSE_EVENT
// (console window closed) but never CTRL_LOGOFF_EVENT / CTRL_SHUTDOWN_EVENT.
// Those arrive as WM_QUERYENDSESSION / WM_ENDSESSION, and only at a top-level
// window (a message-only window gets no broadcasts), so a hidden one on a
// thread of its own receives them. Both paths return only when the stop path
// has finished or their bound has passed: the process is ended as soon as
// they return.

// Ctrl+C / Ctrl+Break: the loop stops as before and the process lives on.
// Close / logoff / shutdown: wait for the stop path, then let it end.
BOOL WINAPI consoleCtrl(DWORD type) {
    switch (type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
            requestStop(kStopUnknown);
            return TRUE;
        case CTRL_CLOSE_EVENT:    requestStop(kStopConsoleClosed); break;
        case CTRL_LOGOFF_EVENT:   g_sessionEnd = true; requestStop(kStopSessionEnded); break;
        case CTRL_SHUTDOWN_EVENT: g_sessionEnd = true; requestStop(kStopShutdown); break;
        default: return FALSE;
    }
    g_stopGate.wait(kStopWaitConsole);
    return TRUE;
}

const wchar_t kSessionWindowClass[] = L"AnchorBoltVenueSession";
constexpr UINT kSessionWindowQuit = WM_APP + 1;   // our own "end the thread"...
atomic<bool> g_sessionWindowQuitting{false};      // ...honoured only once we post it

// ENDSESSION_CLOSEAPP is the Restart Manager (an installer or update wants
// files we hold): the system keeps running, so that is a request to close,
// not the end of the session.
LRESULT CALLBACK sessionWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_QUERYENDSESSION:
            // Agree at once; the stop starts when the session really ends
            // (another program may still cancel it). The reason is what
            // Windows shows if it lists programs holding up the shutdown.
            if (!(lp & ENDSESSION_CLOSEAPP)) {
                g_sessionEndCancelled = false;
                ShutdownBlockReasonCreate(h, L"AnchorBolt is recording that the app stopped");
            }
            return TRUE;
        case WM_ENDSESSION:
            if (!wp) {
                // Cancelled: SM_SHUTTINGDOWN no longer says anything.
                if (!(lp & ENDSESSION_CLOSEAPP)) g_sessionEndCancelled = true;
            } else if (lp & ENDSESSION_CLOSEAPP) {
                requestStop(kStopAsked);
                g_stopGate.wait(kStopWaitEndSession);
            } else {
                g_sessionEnd = true;
                requestStop((lp & ENDSESSION_LOGOFF) ? kStopSessionEnded : kStopShutdown);
                g_stopGate.wait(kStopWaitEndSession);
            }
            ShutdownBlockReasonDestroy(h);
            return 0;
        case WM_CLOSE:
            // From outside (taskkill without /f): a polite request to stop.
            requestStop(kStopAsked);
            return 0;
        case kSessionWindowQuit:
            if (g_sessionWindowQuitting) DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// The hidden window's thread. Its message loop only ever sees this thread's
// own messages; the supervised app's windows live in another process.
class SessionWatch {
public:
    void start() {
        thread_ = thread([this] { run(); });
        unique_lock<mutex> lock(mu_);
        cv_.wait_for(lock, chrono::seconds(2), [&] { return ready_; });
    }
    // Normal stop: end the thread (after the stop gate opened, so a
    // WM_ENDSESSION in progress returns first).
    void stop() {
        if (!thread_.joinable()) return;
        HWND h;
        {
            lock_guard<mutex> lock(mu_);
            h = hwnd_;
        }
        g_sessionWindowQuitting = true;
        if (h && PostMessageW(h, kSessionWindowQuit, 0, 0)) thread_.join();
        else thread_.detach();   // never came up: nothing to wait for
    }
private:
    void run() {
        HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSW wc{};
        wc.lpfnWndProc = sessionWndProc;
        wc.hInstance = inst;
        wc.lpszClassName = kSessionWindowClass;
        RegisterClassW(&wc);
        // Top-level and never shown: WS_OVERLAPPED without WS_VISIBLE.
        HWND h = CreateWindowExW(0, kSessionWindowClass, L"AnchorBolt venue", WS_OVERLAPPED,
                                 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
        {
            lock_guard<mutex> lock(mu_);
            hwnd_ = h;
            ready_ = true;
        }
        cv_.notify_all();
        if (!h) {
            logWarning("anchorbolt") << "no session window (error " << GetLastError()
                                     << "): a logoff or shutdown will not be reported as a stop";
            return;
        }
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    thread thread_;
    mutex mu_;
    condition_variable cv_;
    bool ready_ = false;
    HWND hwnd_ = nullptr;
};

#else  // POSIX

struct Proc {
    pid_t pid = -1;
    bool valid() const { return pid > 0; }
};

// The supervisor's own umask is tightened at startup (cmdStart); the app it
// launches gets back the one it was started under.
mode_t g_inheritedUmask = 022;

Proc spawnApp(const StartOptions& opt, const string& logFile, VenueStore* capture,
              const string& mcpToken) {
    int pfd[2] = {-1, -1};
    if (capture && capture->capturesAppOutput()) {
        // CLOEXEC on both ends: only the child's dup2'd stdout/stderr keep the
        // write end, not processes our other threads start (popen).
#if defined(__linux__)
        bool ok = ::pipe2(pfd, O_CLOEXEC) == 0;
#else
        bool ok = ::pipe(pfd) == 0;
        if (ok) {
            fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
            fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
        }
#endif
        if (!ok) {
            logWarning("anchorbolt") << "cannot capture the app's output (pipe failed);"
                                        " its log is not kept this run";
            pfd[0] = pfd[1] = -1;
        }
    }
    pid_t pid = fork();
    if (pid == 0) {
        umask(g_inheritedUmask);
        if (!opt.cwd.empty() && chdir(opt.cwd.c_str()) != 0) _exit(126);
        if (pfd[1] >= 0) {
            // dup2 clears CLOEXEC on the copy, but dup2(x, x) does nothing:
            // when the write end already is fd 1 or 2 (start was launched
            // with them closed), clear CLOEXEC by hand.
            for (int target : {STDOUT_FILENO, STDERR_FILENO}) {
                if (pfd[1] == target) fcntl(target, F_SETFD, 0);
                else dup2(pfd[1], target);
            }
            // Captured output: if start dies, the pipe has no reader and a
            // write would kill the app with SIGPIPE. Ignored, the write
            // fails with EPIPE instead and the app keeps running, as it does
            // when it writes to a log file. (An ignored signal stays ignored
            // across exec.)
            signal(SIGPIPE, SIG_IGN);
        }
        setenv("TRUSSC_MCP", "1", 1);
        setenv("TRUSSC_MCP_PORT", to_string(opt.port).c_str(), 1);
        setenv("TRUSSC_LOG_FILE", logFile.c_str(), 1);   // "" = no log file
        // --mcp-token: this launch's token (else an inherited one passes through)
        if (!mcpToken.empty()) setenv("TRUSSC_MCP_TOKEN", mcpToken.c_str(), 1);
        vector<char*> argv;
        argv.push_back(const_cast<char*>(opt.runPath.c_str()));
        for (const auto& a : opt.appArgs) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execv(opt.runPath.c_str(), argv.data());
        _exit(127);  // exec failed
    }
    if (pfd[1] >= 0) ::close(pfd[1]);
    if (pfd[0] >= 0) {
        if (pid < 0) {
            ::close(pfd[0]);
        } else {
            int rd = pfd[0];
            ++g_outputReaders;
            uint64_t run = capture->beginAppRun();
            thread([rd, capture, run]() {
                char buf[8192];
                for (;;) {
                    ssize_t n = ::read(rd, buf, sizeof(buf));
                    if (n > 0) { capture->appOutput(buf, (size_t)n, false, run); continue; }
                    if (n < 0 && errno == EINTR) continue;
                    break;
                }
                capture->appOutput(nullptr, 0, true, run);
                ::close(rd);
                --g_outputReaders;
            }).detach();
        }
    }
    return Proc{pid};
}

// Leave the child waitable for pollExit.
bool appExited(const Proc& p) {
    siginfo_t info{};
    return waitid(P_PID, p.pid, &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid == p.pid;
}

// Exited? Fills `how` for the event log; giveUp = exec failure (bad path) —
// retrying would fail forever.
bool pollExit(Proc& p, string& how, bool& giveUp) {
    int st = 0;
    if (waitpid(p.pid, &st, WNOHANG) != p.pid) return false;
    giveUp = false;
    if (WIFEXITED(st)) {
        int code = WEXITSTATUS(st);
        if (code == 127) {
            how = "app failed to exec (bad path?)";
            giveUp = true;
        } else {
            how = "app exited (code " + to_string(code) + ")";
        }
    } else if (WIFSIGNALED(st)) {
        how = "app killed by signal " + to_string(WTERMSIG(st));
    } else {
        how = "app stopped unexpectedly";
    }
    return true;
}

// SIGTERM with a 5s window for a clean shutdown, then SIGKILL. Reaps the child.
void terminateApp(Proc& p) {
    kill(p.pid, SIGTERM);
    for (int i = 0; i < 50; ++i) {
        int st = 0;
        if (waitpid(p.pid, &st, WNOHANG) == p.pid) return;
        this_thread::sleep_for(chrono::milliseconds(100));
    }
    logWarning("anchorbolt") << "app ignored SIGTERM for 5s; sending SIGKILL";
    kill(p.pid, SIGKILL);
    int st = 0;
    waitpid(p.pid, &st, 0);
}

void closeProc(Proc&) {}

#endif // platform layer

} // namespace startimpl

using namespace startimpl;

// A commented anchorbolt.json to start from: write it out, tweak the app path,
// and run. The config parser allows // comments, so this round-trips as-is.
// No "server"/"token"/"id" keys — those are per-install state (like a git
// remote), not project spec: pass --server (once) or --no-server on the CLI.
static void printConfigTemplate() {
    cout <<
        "{\n"
        "  // The app to supervise: a TrussC project dir, a .app bundle, or a binary.\n"
        "  \"app\": \"./bin/myApp.app/Contents/MacOS/myApp\",\n"
        "  // Extra arguments handed to the app on launch.\n"
        "  \"args\": [\"--fullscreen\"],\n"
        "\n"
        "  // --- fleet ---\n"
        "  // The fleet URL and agent token are NOT stored here (URL is per-install,\n"
        "  // like a git remote; token is a secret). Pair the machine once with\n"
        "  //   anchorbolt start --server https://ops.example.com --pair <6-digit-code>\n"
        "  // and later `anchorbolt start` alone reuses both (id/token/server persist\n"
        "  // privately, 0600, outside the repo). Add --no-server to force local-only.\n"
        "  // Or point at a gitignored file that holds a pre-minted token:\n"
        "  // \"tokenFile\": \"anchorbolt.token\",\n"
        "\n"
        "  // Remote control (input injection) needs no flag: it works only if the app\n"
        "  // registered control tools (mcp::setToolLevel(mcp::ToolLevel::Control)). Remote update\n"
        "  // (git pull + rebuild) is allowed by default for operators; set denyUpdate\n"
        "  // true to refuse it for this app.\n"
        "  // \"denyUpdate\": false,\n"
        "  // Remote reboot of this machine (operators; only with autostart set up for\n"
        "  // the app, so it comes back): set denyReboot true to refuse it.\n"
        "  // \"denyReboot\": false,\n"
        "\n"
        "  // Screen images. thumb.interval is the automatic push (seconds; 0 = never,\n"
        "  // but the dashboard can still ask for a look). Reading the screen can cost\n"
        "  // the app a frame, so hitch-sensitive installations can use e.g. 3600.\n"
        "  // noScreenshots true = this machine sends no images at all: no thumbnails,\n"
        "  // no status images, live view and screenshot tool calls refused.\n"
        "  // \"thumb\": { \"interval\": 30 },\n"
        "  // \"noScreenshots\": false,\n"
        "\n"
        "  // While the fleet server is unreachable, heartbeats, events and images wait\n"
        "  // in a spool and are sent later: at most keepDays old and maxMB in total.\n"
        "  // \"spool\": { \"keepDays\": 3, \"maxMB\": 500 },\n"
        "\n"
        "  // noDisk true = write nothing to disk (read-only system images whose writes\n"
        "  // go to RAM): logs and records are kept in memory only, at most spool.maxMB\n"
        "  // (default 32 in this mode), and are lost on power-off; only what reached\n"
        "  // the fleet server is kept. log.dir / log.keepDays are refused with it.\n"
        "  // \"noDisk\": false,\n"
        "\n"
        "  // mcpToken true = a random TRUSSC_MCP_TOKEN for each app launch; start sends\n"
        "  // it on every request to the app's MCP server. It keeps out processes of\n"
        "  // OTHER OS users on this machine (worth it on a PC shared by several users);\n"
        "  // processes of the same user can read it anyway. Needs TrussC with\n"
        "  // TRUSSC_MCP_TOKEN support; older apps ignore it. For connecting by hand the\n"
        "  // token is in the owner-only file mcp-token next to the supervisor lock.\n"
        "  // \"mcpToken\": false,\n"
        "\n"
        "  // Restart the app if it stops answering the health check for this long, in\n"
        "  // seconds (0 = only restart when the process actually exits).\n"
        "  \"watchdogTimeout\": 10,\n"
        "\n"
        "  // Webhook notifications. Keep secret URLs in urlFile/urlEnv, never inline.\n"
        "  \"notify\": [\n"
        "    // { \"preset\": \"slack\", \"urlFile\": \"slack.url\" },\n"
        "    // { \"preset\": \"ntfy\",  \"url\": \"https://ntfy.sh/my-app-alerts\" }\n"
        "  ]\n"
        "}\n";
}

int cmdStart(const vector<string>& args) {
    for (auto& a : args) {
        if (a == "--generate-config") { printConfigTemplate(); return 0; }
        if (a == "--") break;   // everything after -- is the app's own args
    }
    // Draw startup identities on the main thread, before files or workers exist.
    string initialSpoolId, runId;
    try {
        initialSpoolId = randomId();
        runId = randomId();
    } catch (const osrandom::Unavailable& e) {
        cerr << "anchorbolt start: cannot read the operating system's random source: "
             << e.what() << "; not starting" << endl;
        return 1;
    }
#ifndef _WIN32
    // Files this supervisor creates (logs, state, tokens) are owner-only; the
    // supervised app keeps the umask it was started under (see spawnApp).
    g_inheritedUmask = umask(077);
#endif
#ifdef _WIN32
    // Raw port probes may run before any library socket use.
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    // Console close / logoff / shutdown all funnel into the same clean stop
    // (consoleCtrl, SessionWatch).
    SetConsoleCtrlHandler(consoleCtrl, TRUE);
    // At shutdown Windows notifies processes from the highest level down
    // (applications: 0x100-0x3FF, default 0x280): at the top of that range we
    // hear of it before the app we supervise does, so the stop is recorded
    // and the app is closed by us, not ended under us first. NORETRY: if we
    // overrun, Windows ends us without a dialog instead of waiting.
    SetProcessShutdownParameters(0x3FF, SHUTDOWN_NORETRY);
#endif
    StartOptions opt;
    // Read before anything sets it (the Windows spawn path sets it in our own
    // environment): a TRUSSC_MCP_TOKEN start was given reaches the app too,
    // so start must send it. Empty = none (TrussC treats it the same).
    string inheritedMcpToken;
    if (const char* t = getenv("TRUSSC_MCP_TOKEN")) inheritedMcpToken = t;

    // Pre-pass: config file loads first so flags override it. Explicit
    // --config <path>, or ./anchorbolt.json when present.
    {
        fs::path cfg;
        for (size_t i = 0; i + 1 < args.size(); ++i) {
            if (args[i] == "--config") cfg = args[i + 1];
            if (args[i] == "--") break;
        }
        if (cfg.empty() && fs::exists("anchorbolt.json")) cfg = "anchorbolt.json";
        if (!cfg.empty() && !loadConfig(cfg, opt)) return 1;
    }
    // Env token sits between config (tokenFile) and the --token flag.
    if (const char* envTok = getenv("ANCHORBOLT_TOKEN")) opt.token = envTok;
    if (!parseArgs(args, opt)) return 1;
    const bool pairArg = opt.pairCodeSet;  // now that flags are parsed
    if (opt.noDisk) {
        if (!opt.logDir.empty() || opt.logKeepSet) {
            cerr << "anchorbolt start: --no-disk writes no log files, so --log-dir and --log-keep\n"
                    "  (config \"log\": {\"dir\", \"keepDays\"}) do not apply. Remove them, or drop\n"
                    "  --no-disk (config \"noDisk\") to keep the logs on disk." << endl;
            return 1;
        }
        if (!opt.spoolMaxSet) opt.spoolMaxMB = kNoDiskDefaultMB;
        if (opt.spoolMaxMB <= 0) {
            cerr << "anchorbolt start: --no-disk keeps logs and records in memory and needs a limit:\n"
                    "  --spool-max-mb (config \"spool\": {\"maxMB\"}) must be 1 or more (default "
                 << kNoDiskDefaultMB << ")." << endl;
            return 1;
        }
    }
    if (pairArg && opt.serverUrl.empty()) {
        cerr << "anchorbolt start: --pair needs --server <fleet url>" << endl;
        return 1;
    }
    if (pairArg && !isPairCode(opt.pairCode)) {
        cerr << "anchorbolt start: --pair expects the 6-digit pairing code shown on the fleet dashboard (got "
             << opt.pairCode.size() << " characters)" << endl;
        return 1;
    }

    // Resolve what -p / config / the current directory points at: a binary,
    // a .app bundle, or a TrussC project. Absolute up front so restarts
    // don't depend on our cwd.
    vector<string> tried;
    fs::path runPath = resolveApp(opt.runPath, tried);
    if (runPath.empty()) {
        cerr << "anchorbolt start: no app found. Looked for:" << endl;
        for (auto& t : tried) cerr << "  " << t << endl;
        cerr << "point -p at a binary, a .app bundle, or a TrussC project directory" << endl;
        return 1;
    }

    const fs::path inbox = pairTokenFile(runPath).parent_path() / "inbox";
    // Before pairing: a second supervisor must stop here, not after it has
    // used up a one-time pairing code.
    {
        string holder;
        fs::path lockFile = pairTokenFile(runPath).parent_path() / "supervisor.lock";
        if (!lockSupervisor(lockFile, holder, opt.noDisk)) {
            cerr << "anchorbolt start: another anchorbolt start is already supervising "
                 << runPath.string() << (holder.empty() ? "" : " (pid " + holder + ")") << ".\n"
                 << "Stop that one first (Ctrl+C in its terminal; if autostart started it,\n"
                 << "'anchorbolt autostart status' shows how)." << endl;
            return kStartExitAlreadyRunning;
        }
    }

    // --pair <code>: redeem the code at the fleet server for this app's id +
    // agent token. No tc-... string ever gets copied by hand — the operator
    // pastes a 6-digit code they read off the dashboard.
    if (pairArg) {
        string err;
        if (!redeemPairCode(opt.serverUrl, opt.pairCode, opt, err)) {
            cerr << "anchorbolt start: " << err << endl;
            return 1;
        }
        logNotice("anchorbolt") << "paired as '" << opt.appId << "' via code";
    }
    opt.runPath = runPath.string();
    if (opt.cwd.empty()) opt.cwd = runPath.parent_path().string();
    opt.projectDir = deriveProjectDir(runPath, opt.cwd);

    // Load the previously-paired identity (id + token + server URL) if any.
    // Skipped on the pairing run itself, where we just minted a fresh identity
    // that will overwrite the file at the end.
    SavedIdentity saved;
    if (!pairArg) saved = loadPairTokenFile(pairTokenFile(runPath));

    // Effective server URL:
    //   --no-server > --server (or config) > saved > empty (local only).
    // --no-server keeps the token file intact but forces this run local; a
    // conflicting --server is a warn, not an error (so the more restrictive
    // choice wins even if both are passed by accident).
    if (opt.noServer) {
        if (!opt.serverUrl.empty()) {
            logWarning("anchorbolt")
                << "--server " << opt.serverUrl
                << " ignored: --no-server forces local-only supervision";
        }
        opt.serverUrl.clear();
    } else if (opt.serverUrl.empty()) {
        opt.serverUrl = saved.serverUrl;
    }

    // A saved token authenticates against exactly the server it was paired
    // with. If --server pins us to a different fleet, we must NOT reuse the
    // saved token silently (it'd 401 forever); ask for a fresh code/token
    // instead. Skipped when --pair already minted a new identity.
    const bool serverMismatch =
        !pairArg && !opt.serverUrl.empty()
        && !saved.serverUrl.empty() && saved.serverUrl != opt.serverUrl;

    if (!pairArg && !serverMismatch) {
        if (opt.appId.empty() && !saved.appId.empty()) opt.appId = saved.appId;
        if (opt.token.empty() && !saved.token.empty()) opt.token = saved.token;
    }

    // Fleet identity. Joining a fleet (--server) is secure by default: it needs
    // an agent token (from `token agent new` or a pairing code), and the id is
    // derived from that token server-side — never supplied by the app. A
    // token with no cached id resolves once via /api/v/whoami, then persists.
    bool resolvedId = false;

    if (serverMismatch) {
        string mismatchMsg =
            "anchorbolt start: this app was paired with " + saved.serverUrl +
            "\n  but --server is " + opt.serverUrl +
            ".\n  The saved token won't authenticate against a different fleet.\n";
        if (!opt.token.empty()) {
            // --token / env supplied: explicit intent, use it and overwrite.
            cerr << mismatchMsg;
            resolvedId = true;
        } else if (sysutil::stdinIsTty()) {
            if (!promptOnboard(opt, mismatchMsg)) {
                cerr << "  cancelled - the identity for " << saved.serverUrl
                     << " was kept." << endl;
                return 1;
            }
            resolvedId = true;
        } else {
            cerr << mismatchMsg
                 << "  non-interactive: pass --pair <code> or --token tc-... to re-pair,\n"
                    "  or --no-server to run local-only." << endl;
            return 1;
        }
    }

    if (!opt.serverUrl.empty()) {
        if (opt.token.empty()) {
            // Terminal attached: ask for a code/token instead of failing, and
            // persist it so the next run connects on its own. No TTY (systemd/
            // launchd) stays a hard error — an interactive prompt would hang.
            if (sysutil::stdinIsTty()) {
                if (!promptOnboard(opt)) return 1;
                resolvedId = true;   // persist whatever we just obtained
            } else {
                cerr << "anchorbolt start: --server needs a token (no open mode).\n"
                        "  pair with a 6-digit code from the dashboard:  --pair <code>\n"
                        "  or pass a token from `anchorbolt-server token agent new <id>`:  --token tc-..."
                     << endl;
                return 1;
            }
        }
        if (opt.appId.empty()) {
            string err;
            auto id = resolveIdFromServer(opt.serverUrl, opt.token, err);
            if (!id) {
                cerr << "anchorbolt start: could not resolve the app id for this token: " << err << endl;
                return 1;
            }
            opt.appId = *id;
            resolvedId = true;
        }
    } else if (opt.appId.empty()) {
        // Local-only supervision (no fleet): the id just names the local log
        // dir, so the binary name is a fine default.
        opt.appId = runPath.stem().string();
    }
    for (char& c : opt.appId) {
        if (!isalnum((unsigned char)c) && c != '-' && c != '_' && c != '.') c = '-';
    }
    // The id names directories (logs, state): "." and ".." must not pass as is.
    if (opt.appId.empty() || opt.appId.find_first_not_of('.') == string::npos)
        for (char& c : opt.appId) c = '-';
    if (opt.appId.empty()) opt.appId = "app";
    if (opt.appId.size() > 64) opt.appId.resize(64);
    // Where logs, the push cursor and the record spool live. Never destroyed:
    // a detached sender thread may still log at exit.
    if (opt.noDisk) {
        g_store = new MemoryStore((int64_t)opt.spoolMaxMB * 1048576, opt.spoolKeepDays,
                                  /*retain=*/!opt.serverUrl.empty(), initialSpoolId);
    } else {
        fs::path logDir = opt.logDir.empty() ? platformLogDir(opt.appId)
                                             : fs::absolute(opt.logDir);
        g_store = new DiskStore(logDir, opt.spoolKeepDays, (int64_t)opt.spoolMaxMB * 1048576, initialSpoolId);
    }

    // Persist id + token + server URL when we have a fleet identity to save
    // and it differs from what's on disk. Covers three cases:
    //   - fresh pair or bare-token onboarding (pairArg || resolvedId)
    //   - migration: an old file lacks the server field, but we now have it
    //   - server change: user re-paired against a new fleet (overwrite intent)
    // Local-only runs (empty serverUrl) never touch the file — a --no-server
    // detour must not delete a paired identity from earlier.
    if (!opt.serverUrl.empty() && !opt.token.empty() &&
        (opt.appId != saved.appId || opt.token != saved.token ||
         opt.serverUrl != saved.serverUrl)) {
        fs::path pf = pairTokenFile(runPath);
        if (savePairTokenFile(pf, opt.appId, opt.token, opt.serverUrl, runPath)) {
            logNotice("anchorbolt") << "paired identity saved to " << pf.string();
        } else {
            logWarning("anchorbolt") << "could not write paired identity to " << pf.string();
        }
    }
    string pruneDay = localStamp("%Y-%m-%d");

    // MCP port: scan up from the default so several supervisors coexist on
    // one machine; an explicit --port that's busy is a hard error.
    int chosen = choosePort(opt);
    if (chosen < 0) {
        cerr << "anchorbolt start: mcp port " << opt.port
             << (opt.portExplicit ? " is busy (explicit --port is used as-is; pick another)"
                                  : "..+99 all busy") << endl;
        return 1;
    }
    if (chosen != opt.port) {
        logNotice("anchorbolt") << "mcp port " << chosen << " (" << opt.port << " busy)";
    }
    opt.port = chosen;
    shared_ptr<Notifier> notifier;
    if (!opt.sinks.empty()) {
        notifier = make_shared<Notifier>(opt.sinks, opt.appId);
        g_notifier = notifier;
        logNotice("anchorbolt") << opt.sinks.size() << " notification sink(s) armed";
    }
    // All fleet-server traffic (heartbeat, images, events, logs) goes through
    // the sender thread; the loop below never waits on the network.
    unique_ptr<PushSender> push;
    optional<CommandChannel> channel;
    // App MCP token. The file is for connecting to the app by hand; it sits
    // next to the supervisor lock (one supervisor per install), owner-only.
    const fs::path mcpTokenFile = pairTokenFile(runPath).parent_path() / "mcp-token";
    bool mcpTokenWritten = false;
    if (!opt.noDisk) {
        error_code ec;
        fs::remove(mcpTokenFile, ec);   // a leftover of a run that was killed
    }
    // Says, while the process is still alive, when the stop path overruns
    // (an OS notification lets the process end at its own bound). The
    // stop path itself says when it finished (finish below).
    thread stopWatch;
#ifdef _WIN32
    SessionWatch sessionWatch;
#endif
    // Exit with the fleet-server threads done. When one overran its drain it is
    // still inside a request (curl, the logger) and must not meet the static
    // destructors: everything durable is written by then (event lines and the
    // cursor are saved synchronously), so the process ends at once instead.
    // The stop gate opens last: whoever waits on it may let the OS end us.
    auto finish = [&](int rc) -> int {
        if (mcpTokenWritten) {
            error_code ec;
            fs::remove(mcpTokenFile, ec);
            mcpTokenWritten = false;
        }
        if (channel) channel->stop();
        bool clean = true;
        if (push) clean = push->shutdown() && clean;
        if (channel) clean = channel->shutdown() && clean;
        // The stop record is already spooled and both fleet threads joined.
        // A detached sender must keep its crash reservation instead.
        if (clean && push) g_store->records().closeClean();
        // Before the gate opens: a console handler or WM_ENDSESSION waiting
        // on it lets Windows end the process the moment it returns. Both
        // writes are flushed when they return (the console with endl, the
        // event line through a file closed per line).
        if (g_stop) {
            string msg = "stop path finished in " + to_string(msSinceStopAsked()) + " ms";
            logNotice("anchorbolt") << msg;
            eventLog(msg);
        }
        g_stopGate.done();
        if (stopWatch.joinable()) stopWatch.join();
#ifdef _WIN32
        sessionWatch.stop();
#endif
        if (!clean) {
            logNotice("anchorbolt") << "exiting with a fleet-server request still in flight";
            cout.flush();
            cerr.flush();
            fflush(nullptr);
            _Exit(rc);
        }
        return rc;
    };
    // ONE event stream, two audiences: the notification sinks (Slack etc.)
    // and the fleet dashboard (wall badge + event list) get the same events.
    auto fireEvent = [&](const string& ev, const string& msg) {
        if (notifier) notifier->notify(ev, msg);
        if (push) push->alert(ev, msg);
    };
    if (!opt.serverUrl.empty()) {
        // Log forwarding: app log + supervisor events. Shipped every poll cycle
        // INDEPENDENT of app health — while the app hangs, the supervisor's
        // "unresponsive / restarting" lines still reach the server, which is what
        // distinguishes "app down, being handled" from "machine gone" remotely.
        // Each source keeps a delivery cursor (see LogShipper): what the server
        // hasn't confirmed stays pending in the local files and ships later.
        push = make_unique<PushSender>(opt, *g_store);
        channel.emplace(opt, runId);
        logNotice("anchorbolt") << "pushing to fleet server " << opt.serverUrl
                                << " as '" << opt.appId << "'"
                                << (opt.denyUpdate ? " (remote update DENIED)" : "")
                                << (opt.denyReboot ? " (remote reboot DENIED)" : "");
    } else if (opt.noServer) {
        logNotice("anchorbolt") << "local-only (--no-server): no fleet server; nothing is sent off this machine";
    } else {
        logNotice("anchorbolt") << "local-only: not paired with a fleet server (no identity in "
                                << pairTokenFile(runPath).string()
                                << "); nothing is sent off this machine. To pair: --server <url> --pair <code>";
    }
    // Prune AFTER the cursor is restored: files the server hasn't confirmed
    // yet are protected from deletion regardless of age (so with a server the
    // sender thread, which owns the cursors, does it).
    auto pruneOldLogs = [&]() {
        if (push) push->prune(opt.logKeepDays);
        else g_store->pruneLogs(opt.logKeepDays, {});
    };
    pruneOldLogs();

    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);
#ifndef _WIN32
    // The terminal it runs in was closed: a stop like any other, unless we
    // were started to survive that (nohup leaves SIGHUP ignored).
    if (signal(SIGHUP, onSignal) == SIG_IGN) signal(SIGHUP, SIG_IGN);
#else
    sessionWatch.start();
#endif
    stopWatch = thread([] {
        while (!g_stop && !g_stopGate.isDone()) this_thread::sleep_for(chrono::milliseconds(100));
        if (!g_stop) return;   // ended without a stop request (gave up)
        // Counted from the request, like the "finished" line.
        auto left = kStopWarnAfter - chrono::milliseconds(msSinceStopAsked());
        if (left < chrono::milliseconds(0)) left = chrono::milliseconds(0);
        // Into the supervisor log too: after a shutdown it is the one place
        // that says whether the stop path had the time it needed.
        if (!g_stopGate.wait(left)) {
            string msg = "stop path still running after " + to_string(kStopWarnAfter.count()) + " ms";
            logWarning("anchorbolt") << msg;
            eventLog(msg);
        }
    });

    logNotice("anchorbolt") << "supervising " << opt.runPath
                       << " (mcp port " << opt.port << ", " << g_store->describe() << ")";
    eventLog("supervisor started: " + opt.runPath + " (" + machineMemNote() + ")");
    if (opt.noDisk && push) {
        logNotice("anchorbolt") << "no-disk mode: logs and records are kept in memory only (up to "
                                << opt.spoolMaxMB << " MB) and are lost on power-off;"
                                << " what the fleet server has not received by then is gone";
    } else if (opt.noDisk) {
        logNotice("anchorbolt") << "no-disk mode: nothing is written to disk and, without a fleet"
                                << " server, nothing is kept: logs go to stdout only";
    }
    if (opt.noScreenshots) {
        logNotice("anchorbolt") << "no-screenshots mode: no thumbnails or status images are sent;"
                                << " live view and screenshot tool calls are refused";
    }
    // The token value itself is never logged.
    if (!inheritedMcpToken.empty()) {
        logNotice("anchorbolt") << "using the TRUSSC_MCP_TOKEN from start's environment for the"
                                << " app's MCP server (the app inherits it)";
    }
    if (opt.mcpToken && opt.noDisk) {
        logNotice("anchorbolt") << "mcp-token: the app's MCP server requires a token; no-disk mode"
                                << " writes no token file, so to connect by hand set your own"
                                << " TRUSSC_MCP_TOKEN in start's environment (start then uses it)";
    } else if (opt.mcpToken) {
        logNotice("anchorbolt") << "mcp-token: the app's MCP server requires a token; to connect by"
                                << " hand, read it from " << mcpTokenFile.string()
                                << " (owner-only, rewritten on each launch)";
    }

    const bool canReboot = !opt.denyReboot && !rebootCommand().empty() && autostartSupported();
    // Remote desktop report: scanned only when there is a server to tell,
    // and not with --no-disk (the tools write logs of their own, e.g.
    // RustDesk on every --get-id).
    unique_ptr<RdScanner> rdScanner;
    if (push && !opt.noDisk) {
        // The tools run in <state>/<id>/tmp/rd-scan-<pid> (a tool may write
        // logs into its cwd), never in start's own cwd.
#ifdef _WIN32
        const string pid = to_string(GetCurrentProcessId());
#else
        const string pid = to_string(getpid());
#endif
        rdScanner = make_unique<RdScanner>(datadir::stateBase() / opt.appId / "tmp" / ("rd-scan-" + pid));
    }
    int restarts = 0;
    // The stop event, once. Recorded (spooled with fsync) and on its way to
    // the server BEFORE the app is stopped and the sinks are flushed: an OS
    // that ends the process part-way through the stop path still finds it.
    bool stopRecorded = false;
    auto recordStop = [&]() {
        if (stopRecorded) return;
        stopRecorded = true;
        noteStopAsked();   // a signal records no time of its own
        if (g_stopReason.load() == kStopUnknown)   // e.g. SIGTERM from a system going down
            if (StopReason r = systemGoingDown(); r != kStopUnknown) g_stopReason = r;
        string why = stopReasonText(g_stopReason.load());
        string text = "anchorbolt stopped (restarts: " + to_string(restarts) +
                      (why.empty() ? "" : "; " + why) + ")";
        logNotice("anchorbolt") << text;
        eventLog(text);
        fireEvent("stop", text);
    };
    int exitCode = 0;
    auto lastInboxPoll = chrono::steady_clock::time_point{};
    auto pollInbox = [&]() {
        if (opt.noDisk) return; // Leave even an existing inbox entirely untouched.
        auto now = chrono::steady_clock::now();
        if (now - lastInboxPoll < chrono::seconds(opt.pollSec())) return;
        lastInboxPoll = now;
        try {
            drainMessages(inbox, notifier.get(), push.get(), opt.spoolKeepDays);
        } catch (const exception& e) {
            eventLog(string("[send-message] inbox drain failed: ") + e.what());
        } catch (...) {
            eventLog("[send-message] inbox drain failed: unknown exception");
        }
    };
    // Keep draining during restart/fork/reboot waits too. The same cadence
    // gate serves these waits and the app's main poll loop. A given `wake`
    // is checked each step and ends the wait early: true when it did.
    auto waitWithInbox = [&](double sec, const function<bool()>& wake = {}) {
        auto until = chrono::steady_clock::now() + chrono::duration<double>(sec);
        while (!g_stop && chrono::steady_clock::now() < until) {
            pollInbox();
            if (wake && wake()) return true;
            sleepChecked(min(0.1, chrono::duration<double>(until - chrono::steady_clock::now()).count()));
        }
        if (!g_stop) pollInbox();
        return !g_stop && wake && wake();
    };
    while (!g_stop) {
        pollInbox();
        // The app's log for this run (a daily file, or none with --no-disk).
        string logFile = g_store->appLogTarget();
        // Once per app run (it only changes through updates): the commit the
        // dashboard shows next to this app.
        string appGit = gitHash(opt.projectDir);
        // Claimed at spawn, not at loop exit: the flag is raised BEFORE the
        // update-restart, and it's the run AFTER that restart being audited.
        bool audit = g_updateVerify.exchange(false);

        // App MCP token for this launch: --mcp-token makes a new one unless
        // start was given one; without the flag only a given one is used.
        // launchToken ("" = leave the environment alone) goes to the child.
        string launchToken;
        try {
            if (opt.mcpToken && inheritedMcpToken.empty()) launchToken = secret::mint();
        } catch (const osrandom::Unavailable& e) {
            cerr << "anchorbolt start: cannot read the operating system's random source: "
                 << e.what() << "; app not launched" << endl;
            exitCode = 1;
            break;
        }
        setAppMcpToken(launchToken.empty() ? inheritedMcpToken : launchToken);
        if (opt.mcpToken && !opt.noDisk) {
            if (fileutil::writeOwnerOnly(mcpTokenFile, appMcpToken() + "\n")) {
                mcpTokenWritten = true;
            } else {
                logWarning("anchorbolt") << "could not write the app MCP token to "
                                         << mcpTokenFile.string();
            }
        }

        Proc proc = spawnApp(opt, logFile, g_store, launchToken);
        if (!proc.valid()) {
#ifdef _WIN32
            // No new processes while Windows shuts down: that is the stop.
            if (StopReason r = systemGoingDown(); r != kStopUnknown) {
                logNotice("anchorbolt") << "app not started again: the session is ending";
                eventLog("app not started again: the session is ending");
                requestStop(r);
                break;
            }
            // CreateProcess fails synchronously — almost always a bad path.
            logError("anchorbolt") << "app failed to launch (bad path?); giving up";
            eventLog("app failed to launch; giving up");
            fireEvent("down", "app failed to launch; giving up");
            if (notifier) notifier->flushAndStop();
            return finish(1);
#else
            logError("anchorbolt") << "fork failed; retrying in 5s";
            eventLog("fork failed; retrying in 5s");
            waitWithInbox(5);
            continue;
#endif
        }
        logNotice("anchorbolt") << "app launched (pid " << proc.pid << ")";
        eventLog("app launched (pid " + to_string(proc.pid) + ")");
        g_appWinW = g_appWinH = 0;
        g_appFps = 0;
        ++g_appLaunch;

        auto bootAt = chrono::steady_clock::now();
        auto lastOkAt = bootAt;  // last healthy reply (watchdog reference point)
        bool healthy = false;    // first successful poll seen: arms the hang watchdog
        bool noHealthNoticed = false;
        chrono::steady_clock::time_point lastSkipNotice{};   // "health poll skipped", once a minute
        string mcpState = "closed";  // reset for each child run
        bool childAlive = true;
        bool pidWarned = false;  // one-shot port-collision warning
        chrono::steady_clock::time_point lastThumb{};  // epoch -> push right away
        bool toolsKnown = false;     // optional conventions, once discovery succeeds
        int toolsFailures = 0;
        chrono::steady_clock::time_point toolsNextAt{};
        bool hasStatus = false;
        bool hasAlerts = false;
        bool hasControlTools = false; // app exposes input injection (=> control ok)
        // Why this run ended. The "restart" event fires at the actual respawn
        // (not at detection): when an OS shutdown kills the app before us,
        // g_stop arrives during the pre-respawn pause and no phantom incident
        // is recorded — a normal power-off leaves only a quiet "stop".
        string restartReason;
        bool rebooting = false;       // this run ended for a remote reboot
        vector<string> imageNames;    // statusImage names from the last status
        cpuusage::Reading cpuLast;    // CPU counters of the last health reply
        auto sendHeartbeat = [&](Json hb) {
            if (!push) return;
            Json& venue = hb["venue"];
            MachineMem mm = machineMem();
            venue["machine"] = {{"memTotalBytes", mm.totalBytes},
                                {"memAvailBytes", mm.availBytes}};
            // Capabilities the dashboard uses to show only live controls:
            // control iff the app exposes input tools, update iff not denied.
            // screenshots=false: --no-screenshots (the dashboard hides live view
            // and thumbnails; the refusal itself is enforced on this side).
            // reboot: not denied and possible on this platform (autostart for
            // the app is checked when the command arrives).
            venue["caps"] = {{"control", hasControlTools}, {"update", !opt.denyUpdate},
                             {"reboot", canReboot},
                             {"screenshots", !opt.noScreenshots}, {"mcp", mcpState}};
            if (!appGit.empty()) venue["git"] = appGit;
            if (rdScanner)
                if (auto rd = rdScanner->due()) push->remoteDesktop(rdesk::sanitize(*rd));
            push->heartbeat(std::move(hb));
        };

        while (!g_stop) {
            pollInbox();
            // Process exit?
            string how;
            bool giveUp = false;
            if (pollExit(proc, how, giveUp)) {
                childAlive = false;
                if (giveUp) {
                    logError("anchorbolt") << how << "; giving up";
                    eventLog(how + "; giving up");
                    fireEvent("down", how + "; giving up");
                    if (notifier) notifier->flushAndStop();
                    closeProc(proc);
                    return finish(1);
                }
                logWarning("anchorbolt") << how;
                eventLog(how + " (" + machineMemNote() + ")");
                restartReason = how + " (" + machineMemNote() + ")";
                break;
            }

            // An exit goes straight to the exit handling above, unless a remote
            // reboot or restart is pending: those run as before, so an app that
            // keeps exiting within the interval cannot hold them off. Observe
            // only while the child is owned: pollExit reaps it.
            if (waitWithInbox(opt.pollSec(), [&] { return appExited(proc); }) &&
                !g_rebootRequested && !g_restartRequested)
                continue;
            if (g_stop) break;

            // Day changed? Prune old logs once per day.
            string today = localStamp("%Y-%m-%d");
            if (today != pruneDay) {
                pruneDay = today;
                pruneOldLogs();
            }

            if (push) push->shipLogs();

            // Remote reboot: stop the app here; the reboot itself follows
            // below, once the app is down.
            if (g_rebootRequested.exchange(false)) {
                string by;
                {
                    lock_guard<mutex> lock(g_rebootMutex);
                    by = g_rebootBy;
                }
                logNotice("anchorbolt") << "remote reboot requested by " << by;
                eventLog("remote reboot requested by " + by + "; terminating app");
                terminateApp(proc);
                childAlive = false;
                rebooting = true;
                break;
            }

            // Remote restart (dashboard button relayed over the command
            // channel): same path as hang recovery, but by request.
            if (g_restartRequested.exchange(false)) {
                logNotice("anchorbolt") << "remote restart requested";
                eventLog("remote restart requested; terminating app");
                restartReason = "remote restart requested";
                terminateApp(proc);
                childAlive = false;
                break;
            }

            // Hang detection via tc_get_health. One connection per poll:
            // what follows health (tools/list, alerts, status, thumbnail)
            // reuses it, and it closes when the poll is done; between polls
            // it would only sit idle on one of the app's workers.
            AppLink pollLink(opt.port, false);
            optional<Json> h;
            const bool skipped = !pollLink.open(healthSlotWait(), [] { return g_stop.load(); });
            // threads: per-thread CPU times for cpuThreadMaxPercent (TrussC
            // builds before it ignore the argument). Not on Windows: the app
            // lists its threads from a system-wide snapshot on its main
            // thread, tens of milliseconds per poll (40-60 ms measured), so
            // there only the process total is asked for.
#ifdef _WIN32
            const Json healthArgs = Json::object();
#else
            const Json healthArgs = {{"threads", true}};
#endif
            if (!skipped) h = callTool(pollLink.cli(2), "tc_get_health", healthArgs);
            appreply::Health health;
            if (h) {
                appreply::Problems problems;
                health = appreply::readHealth(*h, problems);
                logReplyProblems(problems);
                // Confirm the reply is from OUR child — on a shared port a
                // stale or foreign app could answer and mask a dead child.
                int64_t hpid = health.pid;
                if (hpid != 0 && hpid != (int64_t)proc.pid) {
                    if (!pidWarned) {
                        pidWarned = true;
                        logError("anchorbolt") << "health answered by pid " << hpid
                                               << ", expected " << proc.pid << " (port collision?)";
                        eventLog("health answered by pid " + to_string(hpid) +
                                         ", expected " + to_string(proc.pid) + " (port collision?)");
                    }
                    h.reset();  // our app is unobservable -> counts as a miss
                }
            }
            if (skipped) {
                // No slot in time: start's own connections were busy (live
                // captures, input). That says nothing about the app: no miss,
                // no "not responding", and the watchdog counts from the last
                // frame a capture brought if that is newer.
                auto frameAt = chrono::steady_clock::time_point(
                    chrono::duration_cast<chrono::steady_clock::duration>(chrono::nanoseconds(g_appFrameNs.load())));
                if (frameAt > lastOkAt) lastOkAt = frameAt;
                auto now = chrono::steady_clock::now();
                if (!g_stop && now - lastSkipNotice >= chrono::minutes(1)) {
                    lastSkipNotice = now;
                    logNotice("anchorbolt") << "health poll skipped: start's connections to the app are busy";
                }
            } else if (h) {
                lastOkAt = chrono::steady_clock::now();
                // CPU % against the previous reply; the raw thread list stays here.
                Json venue = Json::object();
                cpuusage::apply(*h, venue, cpuLast, (int64_t)proc.pid,
                                chrono::duration<double>(lastOkAt.time_since_epoch()).count());
                g_appWinW = (int)std::clamp(jsafe::num(*h, "width", 0), 0.0, 100000.0);
                g_appWinH = (int)std::clamp(jsafe::num(*h, "height", 0), 0.0, 100000.0);
                g_appFps = (int)lround(std::clamp(jsafe::num(*h, "fps", 0), 0.0, 1000.0));
                if (notifier) notifier->healthyTick();
                if (!healthy) {
                    healthy = true;
                    ++g_appUp;
                    logNotice("anchorbolt") << "app healthy (fps "
                                       << (float)jsafe::num(*h, "fps", 0) << ", "
                                       << g_appWinW.load() << "x" << g_appWinH.load() << ")";
                    eventLog("app healthy");
                    if (restarts > 0) {
                        fireEvent("up", "app healthy again (pid " +
                                        to_string(proc.pid) + ", restart #" +
                                        to_string(restarts) + ")");
                    }
                    if (audit) {
                        audit = false;
                        string vmsg = "update verified: app healthy on the new binary" +
                                      (appGit.empty() ? "" : " (" + appGit + ")");
                        eventLog("[update] " + vmsg);
                        fireEvent("update", vmsg);
                    }
                }
                // Discover optional conventions; retry failures with back-off.
                // Once known, there is no more discovery load during this run.
                auto toolsNow = chrono::steady_clock::now();
                if ((push || notifier) && !toolsKnown && toolsNow >= toolsNextAt) {
                    optional<appreply::ToolSet> tools;
                    appreply::Problems problems;
                    if (auto r = callRpc(pollLink.cli(2), "tools/list"))
                        tools = appreply::readToolsList(*r, problems);
                    logReplyProblems(problems);
                    if (tools) {
                        toolsKnown = true;
                        hasStatus = tools->status;
                        hasAlerts = tools->alerts;
                        hasControlTools = tools->control;
                        auto& at = appTools();
                        {
                            lock_guard<mutex> lock(at.mtx);
                            at.syncLaunch();
                            at.tools = *tools;
                            if (!tools->listWindows) at.listWindows = 0;
                            else if (at.listWindows < 0) at.listWindows = 1;
                        }
                        if (toolsFailures)
                            logNotice("anchorbolt") << "tools/list answered after " << toolsFailures + 1 << " attempts";
                    } else {
                        ++toolsFailures;
                        toolsNextAt = toolsNow + chrono::seconds(appreply::toolsListRetrySec(toolsFailures));
                        if (toolsFailures == 1)
                            logWarning("anchorbolt") << "tools/list did not answer; status, alerts and remote control stay off until it does (retrying with back-off)";
                    }
                }
                // New TrussC reports its grant directly; older apps expose tools.
                mcpState = health.toolLevel.empty() ? (hasControlTools ? "Control" : "ReadOnly") : health.toolLevel;
                // App-raised operator alerts (mcp::alert) -> sinks. Drain on
                // the health cadence; the tool clears what it returns.
                if ((notifier || push) && hasAlerts) {
                    if (auto a = callTool(pollLink.cli(2), "tc_get_alerts")) {
                        appreply::Problems problems;
                        for (const auto& text : appreply::readAlerts(*a, problems)) fireEvent("alert", text);
                        logReplyProblems(problems);
                    }
                }
                if (push) {
                    // The reply goes under app only when it is a JSON object
                    // (readHealth logged the problem otherwise).
                    Json hb = {{"venue", std::move(venue)}};
                    if (h->is_object()) hb["app"] = *h;
                    if (hasStatus) {
                        if (auto s = callTool(pollLink.cli(2), "tc_get_status")) {
                            appreply::Problems problems;
                            auto status = appreply::readStatus(*s, problems);
                            logReplyProblems(problems);
                            imageNames = std::move(status.images);
                            if (status.hasContent) hb["venue"]["custom"] = *s;
                        }
                    }
                    sendHeartbeat(hb);

                    auto now = chrono::steady_clock::now();
                    if (!opt.noScreenshots && opt.thumbIntervalSec > 0 &&
                        now - lastThumb >= chrono::seconds(opt.thumbIntervalSec)) {
                        lastThumb = now;
                        if (auto t = callTool(pollLink.cli(2), "tc_get_screenshot",
                                              {{"format", "jpg"},
                                               {"width", opt.thumbWidth},
                                               {"quality", opt.thumbQuality}})) {
                            if (t->contains("data") && (*t)["data"].is_string()) {
                                auto jpg = b64decode((*t)["data"].get<string>());
                                if (!jpg.empty()) push->thumbnail(jpg);
                            }
                        }
                        for (const auto& n : imageNames) {
                            if (auto t = callTool(pollLink.cli(2), "tc_get_status_image", {{"name", n}})) {
                                if (t->contains("data") && (*t)["data"].is_string()) {
                                    auto jpg = b64decode((*t)["data"].get<string>());
                                    if (!jpg.empty()) push->image(n, jpg);
                                }
                            }
                        }
                    }
                }
                pollLink.close();
            } else {
                pollLink.close();
                if (appExited(proc)) continue;
                auto now = chrono::steady_clock::now();
                if (healthy && opt.watchdogTimeoutSec > 0) {
                    int silentSec = (int)chrono::duration_cast<chrono::seconds>(now - lastOkAt).count();
                    logWarning("anchorbolt") << "health poll miss (silent " << silentSec
                                             << "s / " << opt.watchdogTimeoutSec << "s)";
                    if (silentSec >= opt.watchdogTimeoutSec) {
                        logError("anchorbolt") << "app unresponsive; restarting";
                        eventLog("app unresponsive for " + to_string(silentSec) +
                                         "s; terminating (" + machineMemNote() + ")");
                        restartReason = "app unresponsive for " + to_string(silentSec) +
                                        "s (" + machineMemNote() + ")";
                        terminateApp(proc);
                        childAlive = false;
                        break;
                    }
                }
                // A heartbeat every cycle no matter what: the server's "venue
                // connected" is that something arrives, and "app healthy" is
                // what the heartbeat says. Before the first healthy reply (or
                // with no health endpoint at all) venue carries the pid, without
                // app; after an answer, a miss reports it as not responding.
                if (!healthy) {
                    sendHeartbeat({{"venue", {{"pid", proc.pid}}}});
                } else {
                    int silentSec = (int)chrono::duration_cast<chrono::seconds>(now - lastOkAt).count();
                    sendHeartbeat({{"venue", {{"pid", proc.pid}, {"responding", false}, {"silentSec", silentSec}}}});
                }
            }

            // Recheck exit after polling: a child that died during the grace must
            // not pass its audition just because a blocking request took us past it.
            if (!healthy && !noHealthNoticed &&
                chrono::steady_clock::now() - bootAt >= chrono::seconds(opt.graceSec)) {
                if (pollExit(proc, how, giveUp)) {
                    childAlive = false;
                    if (giveUp) {
                        logError("anchorbolt") << how << "; giving up";
                        eventLog(how + "; giving up");
                        fireEvent("down", how + "; giving up");
                        if (notifier) notifier->flushAndStop();
                        closeProc(proc);
                        return finish(1);
                    }
                    logWarning("anchorbolt") << how;
                    eventLog(how + " (" + machineMemNote() + ")");
                    restartReason = how;
                    break;
                }
                noHealthNoticed = true;
                string msg = "no health endpoint: supervising by process exit only";
                logNotice("anchorbolt") << msg;
                eventLog(msg);
                if (audit) {
                    audit = false;
                    string vmsg = "update verified: app survived the boot grace without a health endpoint" +
                                  (appGit.empty() ? "" : " (" + appGit + ")");
                    eventLog("[update] " + vmsg);
                    fireEvent("update", vmsg);
                }
            }
        }

        if (g_stop) {
            recordStop();
            if (childAlive) terminateApp(proc);
            closeProc(proc);
            waitOutputReaders(1000);   // its last lines, before the final push
            break;
        }
        closeProc(proc);

        // The app ended because the session or the system is going down
        // (Windows may end it before we hear of the session end; a Linux
        // session takes its display away): that is the stop, not an
        // incident. No restart event, no respawn, no update rollback.
        if (StopReason r = rebooting ? kStopUnknown : systemGoingDown(); r != kStopUnknown) {
            string msg = "app ended (" + restartReason + "), " + stopReasonText(r) + ": stopping";
            logNotice("anchorbolt") << msg;
            eventLog(msg);
            requestStop(r);
            recordStop();
            waitOutputReaders(1000);
            break;
        }

        if (rebooting) {
            // The app is down. Records to disk and the event out (briefly),
            // then the reboot command; the command is answered from here.
            string cmdId;
            string by;
            {
                lock_guard<mutex> lock(g_rebootMutex);
                cmdId = g_rebootCmdId;
                by = g_rebootBy;
            }
            fireEvent("stop", "reboot requested by " + by + ": app stopped, rebooting the machine");
            if (push) push->deliverNow(kRebootDeliverSec);
            string fail = runReboot();
            if (fail.empty()) {
                logNotice("anchorbolt") << "reboot command accepted; waiting for the system to stop us";
                eventLog("reboot command accepted; waiting for the system to stop us");
                if (channel) channel->reply(cmdId, true, "reboot initiated: the app is stopped and the machine is going down");
                // The system stops us (SIGTERM). If it never does, the reboot
                // did not happen: bring the app back.
                waitWithInbox(kRebootWaitSec);
                if (g_stop) break;
                fail = "the machine did not go down within " + to_string(kRebootWaitSec) + " s";
            } else if (channel) {
                channel->reply(cmdId, false, "reboot failed: " + fail + "; restarting the app");
            }
            logError("anchorbolt") << "reboot failed: " << fail << "; restarting the app";
            eventLog("reboot failed: " + fail + "; restarting the app");
            fireEvent("alert", "reboot failed: " + fail);
            restartReason = "reboot failed";
            g_rebootPending = false;
        }

        // An update passes on health or surviving the boot grace. An audition
        // still pending when the run ends restores the previous binary.
        if (audit) {
            if (!healthy) {
                fs::path prev = opt.runPath + ".prev";
                error_code ec;
                if (fs::exists(prev, ec)) {
                    fs::copy_file(prev, opt.runPath, fs::copy_options::overwrite_existing, ec);
                    string rmsg = ec
                        ? "rollback FAILED: " + ec.message()
                        : "rolling back: the new binary exited before passing the boot grace; previous binary restored";
                    eventLog("[update] " + rmsg);
                    fireEvent("update", rmsg);
                } else {
                    eventLog("[update] rollback impossible: no previous binary kept");
                    fireEvent("update", "rollback impossible: no previous binary kept");
                }
            }
        }

        ++restarts;
        logNotice("anchorbolt") << "restarting app (#" << restarts << ") in 2s";
        eventLog("restarting app (#" + to_string(restarts) + ")");
        waitWithInbox(2);
        if (!g_stop)
            if (StopReason r = systemGoingDown(); r != kStopUnknown) requestStop(r);
        // Fire only if we are actually going to respawn — if g_stop arrived
        // during the pause (OS shutdown killed the app first), this was never
        // an incident and only the "stop" event goes out.
        if (!g_stop) {
            fireEvent("restart", restartReason.empty()
                ? "restarting (#" + to_string(restarts) + ")"
                : restartReason + " - restarting (#" + to_string(restarts) + ")");
        }
    }

    recordStop();
    if (channel) channel->stop();   // its last results go out while the records drain
    if (notifier) {
        notifier->flushAndStop();
        g_notifier.reset();
    }
    // Final flush so the shutdown events reach the server too (bounded: an
    // unreachable server must not hold up exit), then persist the cursor
    // unconditionally — the lazy 60s cadence doesn't apply to exit.
    return finish(exitCode);
}

int cmdSpoolSelftest(const vector<string>&) {
    int checks = 0, fails = 0, skips = 0;
    auto expect = [&](const string& name, bool ok) {
        ++checks;
        if (!ok) ++fails;
        cout << (ok ? "ok " : "FAIL ") << name << endl;
    };
    fs::path root;
    try {
        root = fs::temp_directory_path() / ("anchorbolt-spool-selftest-" + randomId());
        if (!fs::create_directory(root)) throw runtime_error("cannot create temp directory");
        auto meta = [](const fs::path& dir) {
            ifstream in(dir / "spool" / "spool.json");
            return Json::parse(in);
        };
        auto reserved = [&](const fs::path& dir) { return jsafe::u64(meta(dir), "reserved"); };
        auto segments = [](const fs::path& dir) {
            vector<fs::path> paths;
            for (const auto& e : fs::directory_iterator(dir / "spool"))
                if (e.path().filename().string().rfind("rec-", 0) == 0) paths.push_back(e.path());
            sort(paths.begin(), paths.end());
            return paths;
        };
        auto lines = [](const fs::path& path) {
            vector<string> out;
            ifstream in(path);
            for (string line; getline(in, line);) out.push_back(line);
            return out;
        };
        auto keepLines = [&](const fs::path& path, size_t count) {
            auto rows = lines(path);
            string data;
            for (size_t i = 0; i < min(count, rows.size()); ++i) data += rows[i] + "\n";
            if (!fileutil::writeAtomic(path, data)) throw runtime_error("cannot truncate test segment");
        };
        auto add = [](RecordStore& spool) { spool.add("heartbeat", Json{{"now", 123}}); };
        vector<unsigned char> jpg{0xff, 0xd8, 0xff, 0xd9};
        vector<string> reports, skipsLogged, recoveries, dirFailures, dirRecoveries, limitReports;
        auto listener = getLogger().onLog.listen([&](LogEventArgs& e) {
            if (e.message.find("[records] spool over its cap") != string::npos ||
                e.message.find("[records] cannot write the spool") != string::npos)
                reports.push_back(e.message);
            if (e.message.find("[records] spool continues at seq") != string::npos)
                skipsLogged.push_back(e.message);
            if (e.message.find("[records] spool sequence reservation written again; crash protection is back") != string::npos)
                recoveries.push_back(e.message);
            if (e.message.find("[records] cannot sync the spool directory after a new segment") != string::npos)
                dirFailures.push_back(e.message);
            if (e.message.find("[records] the spool directory is synced again") != string::npos)
                dirRecoveries.push_back(e.message);
            if (e.message.find("[records] the spool's sequence numbers are exhausted") != string::npos)
                limitReports.push_back(e.message);
        });

        fs::path fresh = root / "fresh";
        {
            RecordSpool spool(fresh, 0, 0, randomId());
            add(spool);
            expect("a. fresh spool starts at seq 1", spool.lastSeq() == 1);
            spool.addImage("thumb", "", jpg);
            expect("a. disk reservation covers JSON and image records",
                   spool.lastSeq() == 2 && reserved(fresh) > spool.lastSeq());
            uint64_t r = reserved(fresh);
            string id = spool.id();
            bool saved = spool.save(1);
            spool.newId();
            expect("a. save and newId retain the reservation",
                   saved && reserved(fresh) == r && jsafe::u64(meta(fresh), "acked") == 1 && spool.id() != id);
        }

        for (int lost : {1, 5, 8}) {
            fs::path dir = root / ("loss-" + to_string(lost));
            uint64_t handed, bound;
            {
                RecordSpool spool(dir, 0, 0, randomId());
                for (int i = 0; i < 7; ++i) add(spool);
                spool.addImage("thumb", "", jpg);
                handed = spool.lastSeq();
                bound = reserved(dir);
            }
            keepLines(segments(dir).back(), 8 - lost);
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            expect("b. restart after losing " + to_string(lost) + " rows never reuses a seq",
                   spool.lastSeq() > handed && spool.lastSeq() >= bound && reserved(dir) > spool.lastSeq());
            expect("b. lost row's image removed (" + to_string(lost) + " rows)",
                   !fs::exists(dir / "spool" / "img-8.jpg"));
        }

        fs::path crossing = root / "crossing";
        uint64_t raised = 0;
        size_t beforeRaise = 0;
        {
            RecordSpool spool(crossing, 0, 0, randomId());
            uint64_t bound = reserved(crossing);
            bool covered = true;
            for (uint64_t i = 1; i <= bound; ++i) {
                if (i == bound) spool.addImage("thumb", "", jpg);
                else add(spool);
                covered = covered && reserved(crossing) > spool.lastSeq();
            }
            raised = reserved(crossing);
            beforeRaise = (size_t)bound - 1;
            expect("c. every add is covered on disk, including the block crossing",
                   covered && spool.lastSeq() == bound && raised == bound + 1000);
            bool saved = spool.save(bound);
            expect("c. save retains the raised reservation", saved && reserved(crossing) == raised);
            spool.newId();
            expect("c. newId retains the raised reservation", reserved(crossing) == raised);
        }
        keepLines(segments(crossing).back(), beforeRaise);
        {
            RecordSpool spool(crossing, 0, 0, randomId());
            add(spool);
            expect("d. restart after reservation but before its row skips the raised bound",
                   spool.lastSeq() >= raised);
        }

        for (const string& value : {string("missing"), string("null"), string("\"x\""), string("-1"),
                                    string("true"), string("1.5"), to_string(RecordSpool::kMaxSeq + 500)}) {
            fs::path dir = root / ("upgrade-" + to_string(checks));
            string id;
            {
                RecordSpool spool(dir, 0, 0, randomId());
                id = spool.id();
                for (int i = 0; i < 9; ++i) add(spool);
            }
            Json j = {{"id", id}, {"acked", 0}};
            if (value != "missing") j["reserved"] = Json::parse(value);
            if (!fileutil::writeAtomic(dir / "spool" / "spool.json", j.dump()))
                throw runtime_error("cannot write upgrade metadata");
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            expect("e. reserved " + value + " skips a block and persists reserved",
                   spool.id() == id && spool.lastSeq() == 9 + 1 + 1000 && reserved(dir) > spool.lastSeq());
        }

        for (const string& test : {string("settle"), string("cap"), string("empty-cap")}) {
            fs::path dir = root / test;
            {
                RecordSpool spool(dir, 0, 0, randomId());
                for (int i = 0; i < 6; ++i) add(spool);
            }
            bool empty = test == "empty-cap";
            if (empty) {
                RecordSpool spool(dir, 0, 0, randomId());
                add(spool);
                spool.settle(6);
            }
            fs::path old = segments(dir).back();
            keepLines(old, empty ? 0 : 5);
            RecordSpool spool(dir, 0, 1, randomId());
            add(spool);
            uint64_t first = spool.lastSeq();
            auto paths = segments(dir);
            expect("f. " + test + ": restart opens a new segment",
                   paths.size() == 2 && paths.back() != old &&
                   jsafe::u64(Json::parse(lines(paths.back()).at(0)), "seq") == first);
            if (test == "settle") {
                spool.settle(5);
                expect("f. settling the old rows advances from past the skip",
                       !fs::exists(old) && spool.from() == first);
                spool.settle(first);
                expect("f. the newest segment always stays", segments(dir).size() == 1);
            } else {
                records::RangeSet done;
                if (!empty) done.add(1, 5);
                done.add(first);
                size_t count = reports.size();
                spool.enforceCap(done);
                expect("f. " + test + ": skipped seqs are not reported as dropped",
                       reports.size() == count && !fs::exists(old) && spool.from() == first);
            }
        }

        for (const string& test : {string("settle"), string("cap"), string("cap-lost")}) {
            fs::path dir = root / ("twice-" + test);
            for (int restart = 0; restart < 2; ++restart) {
                RecordSpool spool(dir, 0, 0, randomId());
                for (int i = 0; i < 5; ++i) add(spool);
            }
            auto paths = segments(dir);
            fs::path oldest = paths.front();
            uint64_t second = jsafe::u64(Json::parse(lines(paths.back()).at(0)), "seq");
            RecordSpool spool(dir, 0, 1, randomId());
            for (int i = 0; i < 5; ++i) add(spool);
            uint64_t third = spool.lastSeq() - 4;
            expect("h. " + test + ": two restarts retain all three segments",
                   segments(dir).size() == 3 && spool.from() == 1 && second == 1001 && third == 2001);
            if (test == "settle") {
                spool.settle(5);
                expect("h. settling the oldest rows after two restarts advances to the second segment",
                       !fs::exists(oldest) && spool.from() == second && segments(dir).size() == 2);
            } else {
                records::RangeSet done;
                if (test == "cap") done.add(1, 5);
                done.add(second, second + 4);
                done.add(third, third + 4);
                size_t count = reports.size();
                spool.enforceCap(done);
                bool counted = test == "cap" ? reports.size() == count :
                    reports.size() == count + 1 && reports.back().find("dropped 5 records") != string::npos;
                expect("h. " + test + ": the cap counts only actual rows after two restarts",
                       counted && !fs::exists(oldest) && spool.from() == third);
            }
        }

        for (bool large : {false, true}) {
            fs::path dir = root / (large ? "corrupt-chunks" : "corrupt-line");
            {
                RecordSpool spool(dir, 0, 0, randomId());
                add(spool);
                spool.addImage("thumb", "", jpg);
            }
            fs::path old = segments(dir).back();
            string corrupt = large ? string(300000, 'x') : "corrupt";
            corrupt += "\n{}\n{\"seq\":0}\n{\"seq\":-1}\n";
            if (!fileutil::appendAll(old, corrupt, false)) throw runtime_error("cannot append corrupt tail");
            auto size = fs::file_size(old);
            if (large && !fileutil::appendAll(old, "{\"seq\":3", false))
                throw runtime_error("cannot append torn tail");
            Json j = meta(dir);
            j["reserved"] = 0;
            if (!fileutil::writeAtomic(dir / "spool" / "spool.json", j.dump()))
                throw runtime_error("cannot write test metadata");
            {
                RecordSpool spool(dir, 0, 0, randomId());
                expect("i. corrupt tail: lastRow is the last valid row and its image survives",
                       spool.lastSeq() == 2 && fs::exists(dir / "spool" / "img-2.jpg") &&
                       fs::file_size(old) == size);
            }
            {
                RecordSpool spool(dir, 0, 0, randomId());
                add(spool);
            }
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            spool.settle(1);
            expect("i. corrupt older tail: settling before the image retains its segment",
                   fs::exists(old) && fs::exists(dir / "spool" / "img-2.jpg") && spool.from() == 1);
            spool.settle(2);
            expect("i. corrupt older tail: settling the image drops its segment", !fs::exists(old));
        }

        for (const string& test : {string("reserved"), string("row"), string("older-row")}) {
            fs::path dir = root / ("huge-" + test);
            string id;
            {
                RecordSpool spool(dir, 0, 0, randomId());
                id = spool.id();
                add(spool);
            }
            fs::path old = segments(dir).front();
            if (test == "older-row") {
                RecordSpool spool(dir, 0, 0, randomId());
                add(spool);
            }
            if (test == "reserved") {
                Json j = meta(dir);
                j["reserved"] = UINT64_MAX;
                if (!fileutil::writeAtomic(dir / "spool" / "spool.json", j.dump()))
                    throw runtime_error("cannot write huge reservation");
            } else if (!fileutil::appendAll(old, Json{{"seq", UINT64_MAX}}.dump() + "\n", false)) {
                throw runtime_error("cannot append huge seq");
            }
            {
                RecordSpool spool(dir, 0, 0, randomId());
                add(spool);
                uint64_t expected = test == "reserved" ? 1002 : test == "row" ? 1001 : 2001;
                expect("j. huge " + test + " retains identity and rows",
                       spool.id() == id && spool.lastSeq() == expected && spool.from() == 1 &&
                       reserved(dir) == expected + 1000 && fs::exists(old));
                records::RangeSet done;
                auto rows = spool.backlog(done, 10);
                expect("j. huge " + test + " is never sent as a row seq",
                       !rows.empty() && all_of(rows.begin(), rows.end(), [](const auto& r) {
                           return r.seq <= RecordSpool::kMaxSeq;
                       }));
            }
            uint64_t bound = reserved(dir);
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            expect("j. damaged value reopens with the same identity and reservation",
                   spool.id() == id && spool.lastSeq() == bound && fs::exists(old));
        }

        for (uint64_t first : {uint64_t(0), RecordSpool::kMaxSeq + 1, uint64_t(UINT64_MAX)}) {
            fs::path dir = root / ("invalid-first-" + to_string(first));
            fs::create_directories(dir / "spool");
            fs::path ignored = dir / "spool" / RecordSpool::segName(first);
            if (!fileutil::writeAtomic(ignored, Json{{"seq", UINT64_MAX}}.dump() + "\n"))
                throw runtime_error("cannot write invalid first seq segment");
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            expect("j. segment starting at " + to_string(first) + " is ignored",
                   spool.from() == 1 && spool.lastSeq() == 1 && fs::exists(ignored));
        }

        {
            // Only the writer's own name form counts: a 17-digit name with a
            // leading zero cannot stand in for (or shadow) rec-<16 digits>.
            fs::path dir = root / "noncanonical";
            {
                RecordSpool spool(dir, 0, 0, randomId());
                add(spool);
            }
            fs::path odd = dir / "spool" / ("rec-0" + RecordSpool::segName(1).substr(4));
            fileutil::writeAtomic(odd, Json{{"seq", 999}}.dump() + "\n");
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            expect("j. a non-canonical segment name is ignored and stays",
                   spool.lastSeq() == 1001 && spool.from() == 1 && fs::exists(odd));
        }

        for (const string& value : {string("-1"), string("null"), string("1.5"),
                                    string("true"), to_string(RecordSpool::kMaxSeq + 500)}) {
            fs::path dir = root / ("acked-" + to_string(checks));
            {
                RecordSpool spool(dir, 0, 0, randomId());
                add(spool);
            }
            Json j = meta(dir);
            j["acked"] = Json::parse(value);
            j["reserved"] = 2;
            if (!fileutil::writeAtomic(dir / "spool" / "spool.json", j.dump()))
                throw runtime_error("cannot write invalid acked");
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            expect("j. acked " + value + " is zero",
                   spool.savedAcked() == 0 && spool.lastSeq() == 2 && spool.id() == jsafe::str(j, "id"));
        }
        for (bool parseable : {false, true}) {
            fs::path dir = root / (parseable ? "no-id" : "bad-json");
            string id;
            {
                RecordSpool spool(dir, 0, 0, randomId());
                id = spool.id();
                add(spool);
            }
            if (!fileutil::writeAtomic(dir / "spool" / "spool.json",
                                       parseable ? "{\"acked\":4000,\"reserved\":5000}" : "broken"))
                throw runtime_error("cannot damage metadata");
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            records::RangeSet done;
            expect("j. invalid metadata gets a new identity and continues its rows",
                   spool.id() != id && spool.lastSeq() == 2 && spool.backlog(done, 10).size() == 2);
        }
        {
            fs::path dir = root / "unknown-acked";
            fs::create_directories(dir / "spool");
            fileutil::writeAtomic(dir / "spool" / "spool.json", "{\"id\":\"kept\",\"acked\":5000}");
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            expect("j. unknown reservation never starts below valid acked + 1",
                   spool.id() == "kept" && spool.lastSeq() == 5001);
        }
        for (int digits = 16; digits <= 18; ++digits) {   // 2^59 has 18 digits
            fs::path dir = root / ("digits-" + to_string(digits));
            fs::create_directories(dir / "spool");
            uint64_t first = 1;
            for (int i = 1; i < min(digits, 19); ++i) first *= 10;
            string number = to_string(first);
            fs::path path = dir / "spool" / ("rec-" + string(digits - number.size(), '0') + number + ".jsonl");
            fileutil::writeAtomic(path, Json{{"seq", first}, {"kind", "heartbeat"}}.dump() + "\n");
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            expect("j. discovers " + to_string(digits) + " digit segment name",
                   spool.from() == first && spool.lastSeq() == first + 1 && segments(dir).size() == 1);
        }
#ifdef _WIN32
        bool canChmod = false;
#else
        bool canChmod = geteuid() != 0;
#endif
        const uint64_t P = RecordSpool::kDiskSeq, M = RecordSpool::kMaxSeq;
        for (const string& test : {"reserved", "acked", "row", "filename", "upgrade", "unreadable", "runtime"})
        for (uint64_t v : {P + 1, M - 500, M}) {
            if (test == "runtime" && v != M) continue;
            if (test == "unreadable" && !canChmod) {
                ++skips;
                cout << "SKIP j. unreadable segment near limit (requires POSIX non-root)" << endl;
                continue;
            }
            fs::path dir = root / ("limit-" + test + "-" + to_string(v));
            {
                RecordSpool spool(dir, 0, 0, randomId());
                for (int i = 0; i < 4; ++i) add(spool);
                spool.addImage("thumb", "", jpg);
            }
            fs::path old = segments(dir).front(), image = dir / "spool" / "img-5.jpg";
            Json j = {{"id", "A"}, {"acked", 0}, {"reserved", 6}};
            if (test == "reserved" || test == "acked") j[test] = v;
            if (test == "upgrade") j.erase("reserved");
            if (test == "row" || test == "upgrade")
                fileutil::appendAll(old, Json{{"seq", v}}.dump() + "\n", false);
            fs::path unreadable;
            if (test == "filename")
                fileutil::writeAtomic(dir / "spool" / RecordSpool::segName(v), "");
            if (test == "unreadable") {
                // A plausible name with a bound past P: numbering goes past
                // its first, stays far from M, and segment order holds.
                unreadable = dir / "spool" / RecordSpool::segName(P - 1000);
                fileutil::writeAtomic(unreadable, string(1500, 'x'));
                fs::permissions(unreadable, fs::perms::none);
            }
            fileutil::writeAtomic(dir / "spool" / "spool.json", j.dump());
            auto before = segments(dir);
            auto oldSize = fs::file_size(old);
            size_t count = limitReports.size();
            RecordSpool spool(dir, 0, 0, randomId());
            if (test == "runtime") {
                spool.nextSeq_ = spool.reserved_ = RecordSpool::kMaxSeq - 10;
                // Exhaustion must also take precedence over reservation backoff.
                spool.reserveFailing_ = true;
                spool.reserveAttemptAt_ = chrono::steady_clock::now();
                for (int i = 0; i < 3; ++i) {
                    add(spool);
                    spool.addImage("thumb", "", jpg);
                }
                expect("j. runtime limit reports once and drops JSON and images before numbering or sending",
                       spool.nextSeq_ == RecordSpool::kMaxSeq - 10 && spool.reserved_ == spool.nextSeq_ &&
                       spool.live(records::RangeSet{}, 10).empty() && spool.backlog(records::RangeSet{}, 10).size() == 5 &&
                       segments(dir) == before && fs::file_size(old) == oldSize && reserved(dir) == 1006 &&
                       !fs::exists(spool.blobPath(spool.nextSeq_)) && limitReports.size() == count + 1 &&
                       limitReports.back().find("[records] the spool's sequence numbers are exhausted (limit " +
                           to_string(RecordSpool::kMaxSeq) + "); new records are dropped, nothing stored is deleted; start a fresh log directory to reset") != string::npos);
            } else {
                add(spool);
                uint64_t expected = test == "unreadable" ? P + 1 : test == "reserved" || test == "upgrade" ? 1006 : 6;
                auto rows = spool.backlog(records::RangeSet{}, 10);
                bool ordered = true;
                for (size_t i = 1; i < spool.segs_.size(); ++i) ordered = ordered && spool.segs_[i - 1].first < spool.segs_[i].first;
                expect("j. damaged " + test + " at " + to_string(v) + " continues real rows, is not exhausted, never sends damaged seqs",
                       spool.lastSeq() == expected && reserved(dir) == expected + 1000 && spool.savedAcked() == 0 &&
                       // A damaged row at or below kPlausibleSeq may still go out (no
                       // number from disk reaches it); none above it ever does.
                       rows.size() == (v <= RecordSpool::kPlausibleSeq && (test == "row" || test == "upgrade") ? 7u : 6u) &&
                       rows.front().seq == 1 &&
                       all_of(rows.begin(), rows.end(), [](const auto& r) { return r.seq <= RecordSpool::kPlausibleSeq; }) &&
                       spool.lastSeq() == expected &&
                       limitReports.size() == count && !spool.limitReached_ && ordered);
            }
            expect("j. " + test + " at " + to_string(v) + " keeps identity, every existing segment and its image",
                   spool.id() == "A" && all_of(before.begin(), before.end(), [](const auto& p) { return fs::exists(p); }) &&
                   fs::exists(image) && fs::file_size(image) == jpg.size());
            if (!unreadable.empty()) fs::permissions(unreadable, fs::perms::owner_all);
        }

        // Write + search permission permits appends but prevents syncPath's
        // read-only directory open, exercising sync failures without hooks.
        if (canChmod) {
            fs::path dir = root / "directory-sync";
            RecordSpool spool(dir, 0, 0, randomId());
            fs::path path = dir / "spool";
            auto perms = fs::status(path).permissions();
            fs::permissions(path, fs::perms::owner_write | fs::perms::owner_exec);
            size_t failures = dirFailures.size(), recovered = dirRecoveries.size(), count = reports.size();
            for (int i = 0; i < 5; ++i) add(spool);
            expect("k. repeated directory sync failures report once while rows are written",
                   dirFailures.size() == failures + 1 && reports.size() == count &&
                   spool.dirSyncFailing_ && !spool.writeFailing_ &&
                   lines(path / RecordSpool::segName(1)).size() == 5);
            fs::permissions(path, perms);
            add(spool);
            add(spool);
            expect("k. directory sync recovery reports once",
                   dirRecoveries.size() == recovered + 1 && !spool.dirSyncFailing_ && !spool.segs_.back().syncDir);
        } else {
            ++skips;
            cout << "SKIP k. directory sync failure notices (requires POSIX non-root)" << endl;
        }

        for (bool recover : {true, false}) {
            if (!canChmod) {
                ++skips;
                cout << "SKIP k. unreadable segment " << (recover ? "recovery" : "cap") << " (requires POSIX non-root)" << endl;
                continue;
            }
            fs::path dir = root / (recover ? "unreadable-recovery" : "unreadable-cap");
            {
                RecordSpool spool(dir, 0, 0, randomId());
                for (int i = 0; i < 3; ++i) add(spool);
            }
            fs::path old = segments(dir).front();
            auto perms = fs::status(old).permissions();
            fs::permissions(old, fs::perms::none);
            RecordSpool spool(dir, 0, recover ? 0 : 1, randomId());
            add(spool);
            uint64_t next = spool.lastSeq();
            records::RangeSet done;
            done.add(next);
            spool.backlog(done, 10);   // skips the unreadable file, caching the end
            if (recover) { fs::permissions(old, perms); spool.segs_.front().bytes = -1; }
            size_t count = reports.size();
            spool.enforceCap(done);
            if (recover) {
                auto rows = spool.backlog(done, 10);
                expect("k. minute retry finds all recovered rows behind the backlog cursor",
                       rows.size() == 3 && rows.front().seq == 1 && rows.back().seq == 3 && !spool.segs_.front().unreadable &&
                       spool.segs_.front().bytes == (int64_t)fs::file_size(old));
                spool.settle(3);
                expect("k. settling recovered rows drops the segment and advances from",
                       !fs::exists(old) && spool.from() == next);
            } else {
                expect("k. cap reports unreadable rows as unknown without inventing a lost count",
                       !fs::exists(old) && spool.from() == next && reports.size() == count + 1 &&
                       reports.back().find("dropped an unreadable segment " + old.filename().string() + " (rows unknown)") != string::npos);
            }
        }
        for (const string& value : {string("missing"), to_string(UINT64_MAX)}) {
            if (!canChmod) {
                ++skips;
                cout << "SKIP k. unreadable segment with reserved " << value << " (requires POSIX non-root)" << endl;
                continue;
            }
            fs::path dir = root / ("unreadable-reserved-" + value);
            {
                RecordSpool spool(dir, 0, 0, randomId());
                for (int i = 0; i < 1500; ++i) add(spool);
            }
            fs::path old = segments(dir).front();
            Json j = meta(dir);
            if (value == "missing") j.erase("reserved");
            else j["reserved"] = UINT64_MAX;
            if (!fileutil::writeAtomic(dir / "spool" / "spool.json", j.dump()))
                throw runtime_error("cannot damage unreadable segment reservation");
            fs::permissions(old, fs::perms::none);
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            expect("k. unreadable segment with reserved " + value + " resumes above all 1500 rows",
                   spool.lastSeq() > 1500 && segments(dir).size() == 2);
            spool.settle(1001);
            expect("k. unreadable segment with reserved " + value + " survives settle(1001)",
                   fs::exists(old) && spool.from() == 1 && !spool.segs_.front().last);
        }

        for (bool unreadable : {false, true}) {
            if (unreadable && !canChmod) {
                ++skips;
                cout << "SKIP k. unreadable older segment (requires POSIX non-root)" << endl;
                continue;
            }
            fs::path dir = root / (unreadable ? "unreadable" : "below-first");
            fs::path old;
            uint64_t first;
            {
                RecordSpool spool(dir, 0, 0, randomId());
                add(spool);
            }
            {
                RecordSpool spool(dir, 0, 0, randomId());
                spool.addImage("thumb", "", jpg);
                first = spool.lastSeq();
                old = segments(dir).back();
                spool.settle(1);
            }
            // The damaged file is already an older segment at the restart.
            {
                RecordSpool spool(dir, 0, 0, randomId());
                add(spool);
            }
            if (unreadable) fs::permissions(old, fs::perms::none);
            else if (!fileutil::writeAtomic(old, Json{{"seq", first - 1}}.dump() + "\n"))
                throw runtime_error("cannot write below-first row");
            {
                RecordSpool spool(dir, 0, 0, randomId());
                add(spool);
                spool.settle(0);
                expect(string("k. ") + (unreadable ? "unreadable" : "below-first") + " older segment and its image survive settle(0)",
                       fs::exists(old) && spool.from() == first &&
                       fs::exists(dir / "spool" / ("img-" + to_string(first) + ".jpg")));
                spool.settle(spool.lastSeq() - 1);
                expect("k. unknown end retains the next.first - 1 settle rule", !fs::exists(old));
            }
        }

        fs::path failing = root / "write-failure";
        size_t count = reports.size();
        {
            RecordSpool spool(failing, 0, 0, randomId());
            uint64_t bound = reserved(failing);
            for (uint64_t i = 1; i < bound; ++i) add(spool);
            fs::remove(failing / "spool" / "spool.json");
            fs::create_directory(failing / "spool" / "spool.json");
            size_t attempts = spool.reserveAttempts_;
            spool.reserveRetry_ = chrono::hours(1);
            for (int i = 0; i < 100; ++i) add(spool);
            records::RangeSet done;
            done.add(1, bound - 1);
            expect("l. reservation failures are reported once and records remain live",
                   reports.size() == count + 1 && spool.live(done, 100).size() == 100 &&
                   reports.back().find("[records] cannot write the spool's sequence reservation (spool.json): until the disk is writable again, a crash or power loss may make the venue reuse record numbers the fleet server already holds; records are still sent") != string::npos);
            expect("l. many adds make only one reservation attempt during backoff",
                   spool.reserveAttempts_ == attempts + 1);
            fs::remove(failing / "spool" / "spool.json");
            add(spool);
            expect("l. making the disk writable does not bypass the backoff",
                   spool.reserveAttempts_ == attempts + 1);
            spool.reserveRetry_ = chrono::milliseconds(0);
            size_t recovered = recoveries.size();
            add(spool);
            expect("l. the next add after backoff writes the reservation and reports recovery",
                   reserved(failing) > spool.lastSeq() && spool.reserveAttempts_ == attempts + 2 &&
                   recoveries.size() == recovered + 1);
            fs::remove(failing / "spool" / "spool.json");
            fs::create_directory(failing / "spool" / "spool.json");
            spool.nextSeq_ = spool.reserved_;
            add(spool);
            expect("l. a new failure episode reports again", reports.size() == count + 2);
            fs::remove(failing / "spool" / "spool.json");
            spool.closeClean();
            attempts = spool.reserveAttempts_;
            add(spool);
            expect("l. an add after clean close immediately re-reserves after failure",
                   spool.reserveAttempts_ == attempts + 1 && reserved(failing) > spool.lastSeq());
        }

        fs::path clean = root / "clean-stop";
        uint64_t last;
        vector<fs::path> cleanSegments;
        {
            RecordSpool spool(clean, 0, 0, randomId());
            for (int i = 0; i < 5; ++i) add(spool);
            spool.add("event", Json{{"event", "stop"}});
            last = spool.lastSeq();
            cleanSegments = segments(clean);
            spool.closeClean();
            expect("m. clean stop lowers the reservation to exactly the next seq",
                   reserved(clean) == last + 1 && spool.reserved_ == last + 1 && spool.written_ == last + 1);
        }
        size_t skipCount = skipsLogged.size();
        {
            RecordSpool spool(clean, 0, 0, randomId());
            add(spool);
            expect("m. clean restart skips no seq, keeps the segment, and logs no skip",
                   spool.lastSeq() == last + 1 && segments(clean) == cleanSegments && skipsLogged.size() == skipCount);
            spool.closeClean();
            add(spool);
            expect("m. an add after clean close reserves again", reserved(clean) > spool.lastSeq());
        }
        {
            uint64_t bound = reserved(clean);
            RecordSpool spool(clean, 0, 0, randomId());
            add(spool);
            expect("m. restart without clean close still skips and rolls",
                   spool.lastSeq() == bound && segments(clean).size() == 2 && skipsLogged.size() == skipCount + 1);
            uint64_t r = spool.reserved_, w = spool.written_;
            // Failing only the second directory sync (after the rename)
            // needs a fault hook; exercise the common failure path instead.
            fs::remove(clean / "spool" / "spool.json");
            fs::create_directory(clean / "spool" / "spool.json");
            spool.closeClean();
            expect("m. failed clean-stop write invalidates the reservation but keeps the lazy-save bound",
                   spool.reserved_ == spool.nextSeq_ && spool.written_ == w);
            fs::remove(clean / "spool" / "spool.json");
            spool.save(0);
            expect("m. lazy save after a failed clean stop retains the higher bound", reserved(clean) == w);
            size_t attempts = spool.reserveAttempts_;
            add(spool);
            expect("m. add after a failed clean stop reserves before handing out a seq",
                   spool.reserveAttempts_ == attempts + 1 && reserved(clean) > spool.lastSeq());
            r = reserved(clean);
            auto path = segments(clean).back();
            fs::rename(path, path.string() + ".held");
            spool.closeClean();
            expect("m. failed clean-stop sync leaves the disk reservation unchanged", reserved(clean) == r);
        }

        // A record that carries an old original time (a queued event) must not
        // make its segment look old after a restart: ages count from intake.
        fs::path oldAt = root / "old-at";
        {
            RecordSpool spool(oldAt, 3, 0, randomId());
            spool.add("event", Json{{"event", "note"}}, unixMs() - 5LL * 86400000);
            spool.closeClean();
        }
        {
            vector<fs::path> before = segments(oldAt);
            RecordSpool spool(oldAt, 3, 0, randomId());
            add(spool);
            expect("n. an old-at first row does not roll the segment after a restart",
                   segments(oldAt) == before && before.size() == 1);
            spool.closeClean();
        }
        {
            RecordSpool spool(oldAt, 3, 0, randomId());
            add(spool);   // a skip-free restart, then force a second segment
            spool.nextSeq_ = spool.reserved_ = spool.lastSeq() + 1;
            spool.segs_.back().last = spool.lastSeq();
            add(spool);
            size_t count = reports.size();
            spool.enforceCap(records::RangeSet{});
            expect("n. an old-at row does not age its segment out under --spool-keep",
                   reports.size() == count && segments(oldAt).size() == 2);
        }

        fs::path memory = root / "memory";
        fs::create_directory(memory);
        fs::path cwd = fs::current_path();
        struct RestoreCwd {
            fs::path path;
            ~RestoreCwd() { error_code ec; fs::current_path(path, ec); }
        } restore{cwd};
        fs::current_path(memory);
        string id;
        {
            MemoryStore spool(1024 * 1024, 0, true, randomId());
            id = spool.id();
            add(spool);
            spool.addImage("thumb", "", jpg);
            spool.save(1);
            spool.syncAll();
            spool.closeClean();
        }
        {
            MemoryStore spool(1024 * 1024, 0, true, randomId());
            add(spool);
            expect("g. memory stores start with different ids and seq 1",
                   spool.id() != id && spool.lastSeq() == 1);
        }
        expect("g. memory stores create no files", fs::is_empty(memory));
    } catch (const exception& e) {
        expect(string("selftest exception: ") + e.what(), false);
    }
    error_code ec;
    if (!root.empty()) fs::remove_all(root, ec);
    expect("temporary directory removed", !ec && !root.empty() && !fs::exists(root));
    cout << "spool-selftest: " << checks - fails << "/" << checks << " checks passed; " << skips << " skipped" << endl;
    return fails ? 1 : 0;
}

fs::path startResolveApp(const fs::path& input, vector<string>& tried) {
    return resolveApp(input, tried);
}

fs::path startIdentityFile(const fs::path& runPath) {
    return pairTokenFile(runPath);
}
