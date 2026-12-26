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
#include "common/Cli.h"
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
#include "StartInternal.h"
#include "StartRemoteDesktop.h"
#include "AppMcp.h"
#include "VenueStore.h"
#include "StartProcess.h"
#include "FleetPush.h"
#include "CommandChannel.h"

#include <TrussC.h>
#include <impl/httplib.h>   // localhost MCP calls only (plain http)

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

// Never destroyed (like g_store): a console handler thread Windows started
// may still wait on it while the process exits.
StopGate& g_stopGate = *new StopGate;
// When the stop watcher says the stop path is still running: before either
// bound above, so the line is written while the process is still alive.
constexpr chrono::milliseconds kStopWarnAfter{3500};
static_assert(kStopWarnAfter < kStopWaitEndSession && kStopWarnAfter < kStopWaitConsole);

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

// The Bearer token every request to the app's MCP server carries ("" = none):
// the per-launch --mcp-token, or a TRUSSC_MCP_TOKEN start itself inherited
// (the app inherits it too). Set before each launch; read by every caller
// (supervision loop, live view, command channel).
mutex g_appMcpTokenMutex;
string g_appMcpToken;
atomic<bool> g_appMcp401Logged{false};   // one 401 line per app launch

AppConnBudget g_appConns;

// The fleet server refuses this venue (venueRefusal): said once, in the log
// and the event log, whichever channel hits it first (records, logs,
// control, live frames). Supervision goes on; records and logs stay queued
// here and are retried slowly. A request that goes through again clears it
// (noteServerTakesUs).
atomic<bool> g_mismatchSaid{false};

// A pipeline that failed remembers the commit it failed AT: a retry on the
// same commit must not be short-circuited by the "already up to date" skip,
// or a transient build failure (disk full etc.) could never be retried.
// Single writer: only one update thread runs at a time (g_updateRunning).
string g_updateFailedAt;

// The store `start` runs with; set once in cmdStart, never destroyed
// (a detached sender thread may still log at exit).
VenueStore* g_store = nullptr;

std::vector<PortLock> g_portLocks;  // held for the process lifetime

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
#ifdef _WIN32
atomic<bool> g_sessionWindowQuitting{false};      // ...honoured only once we post it

#else  // POSIX

// The supervisor's own umask is tightened at startup (cmdStart); the app it
// launches gets back the one it was started under.
mode_t g_inheritedUmask = 022;

#endif // platform layer

} // namespace startimpl

using namespace startimpl;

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
    if (string err = proto::testRangeError(); !err.empty()) {
        cerr << "anchorbolt start: " << err << endl;
        return 1;
    }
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
        g_store = newMemoryStore((int64_t)opt.spoolMaxMB * 1048576, opt.spoolKeepDays,
                                  /*retain=*/!opt.serverUrl.empty(), initialSpoolId);
    } else {
        fs::path logDir = opt.logDir.empty() ? platformLogDir(opt.appId)
                                             : fs::absolute(opt.logDir);
        g_store = newDiskStore(logDir, opt.spoolKeepDays, (int64_t)opt.spoolMaxMB * 1048576, initialSpoolId);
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

    auto switches = cli::testSwitches();
    if (!switches.empty()) logWarning("anchorbolt") << cli::testSwitchWarning(switches);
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
