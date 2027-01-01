// =============================================================================
// anchorbolt start — venue-side supervisor setup and teardown
//
// StartSupervise.cpp spawns the app with the ops environment injected
// (TRUSSC_MCP / TRUSSC_MCP_PORT / TRUSSC_LOG_FILE), then watches it two ways:
//   - process exit  (waitpid)            -> restart
//   - hang          (tc_get_health silence) -> SIGTERM/SIGKILL -> restart
// The app needs zero code changes; everything rides the standard MCP tools.
// =============================================================================

#include "ConfigKeys.h"
#include "LogFolder.h"
#include "Start.h"
#include "StartEnvironment.h"
#include "SysUtil.h"
#include "common/Cli.h"
#include "common/Sink.h"
#include "common/DataDir.h"
#include "common/JsonSafe.h"
#include "RemoteRefusal.h"
#include "common/FileUtil.h"
#include "common/Records.h"
#include "common/Proto.h"
#include "common/Frames.h"
#include "Autostart.h"
#include "common/Control.h"
#include "common/Version.h"
#include "common/Secret.h"
#include "RemoteDesktop.h"
#include "common/MessageText.h"
#include "SendMessage.h"
#include "StartInternal.h"
#include "StartRemoteDesktop.h"
#include "AppMcp.h"
#include "VenueStore.h"
#include "StartProcess.h"
#include "StartSupervise.h"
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
atomic<bool> g_updateHold{false};        // the update wants the app down
atomic<bool> g_updateAppDown{false};     // the loop is waiting with the app down
atomic<bool> g_updateEnd{false};         // start is ending
// Remote reboot: the command channel accepts it and hands it to the
// supervision loop, which stops the app, reboots and answers the command
// (cmd id + requester). g_rebootPending stays set until that is over.
atomic<bool> g_rebootRequested{false};
atomic<bool> g_rebootPending{false};
mutex g_rebootMutex;
string g_rebootCmdId;
string g_rebootBy;
mutex g_updateBinaryMutex;
mutex g_updateMutex;
uint64_t g_updateGeneration = 0;
bool g_updateBackupMade = false;
bool g_updateCheckOpen = false;
bool g_updateWaiting = false;
bool g_updateCanEnd = false;             // a remote restart ends the running update
atomic<bool> g_updateRestart{false};     // one asked for that
bool g_updateWaitCancelled = false;
bool g_updateRestoreFailed = false;
unsigned g_updateWaitRestarts = 0;
bool g_updateRolledBack = false;         // the binary is older than what the project builds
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

// Remote desktop tools on this machine (RemoteDesktop.h). Only when the
// server asks for them: its control replies say want.remoteDesktop: true when
// it shows them (serve --remote-desktop-links on). A server with links off
// never asks, so it never receives IDs, and nothing is run here.
atomic<bool> g_rdWanted{false};

// The Bearer token every request to the app's MCP server carries ("" = none):
// the per-launch --mcp-token, or a TRUSSC_MCP_TOKEN start itself inherited
// (saved before removing it from start's environment). Set before each launch;
// passed explicitly to the child and read by every caller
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

// The last pipeline failed: the binary is not what the project builds now, so
// a retry must not be short-circuited by the "already up to date" skip, or a
// transient build failure (disk full etc.) could never be retried. Whichever
// commit it was: a lookup of it could fail as well.
// Set again at the next start from the update marker.
atomic<bool> g_updateFailed{false};

// The store `start` runs with; set once in cmdStart, never destroyed
// (a detached sender thread may still log at exit).
VenueStore* g_store = nullptr;

std::vector<PortLock> g_portLocks;  // held for the process lifetime

// --- child process control (platform layer) -----------------------------------
// Proc + spawnApp / appExited / pollExit / terminateApp / closeProc.
// OS-specific process control lives in StartProcess.cpp.
//
// An empty log file disables app file logging (TRUSSC_LOG_FILE="" on POSIX,
// absent on Windows). mcpToken is this launch's effective TRUSSC_MCP_TOKEN,
// restored only in the app's environment; other children get neither token. If the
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

// End the process without the static destructors and without waiting for a
// stream another thread reads: only our own output is flushed.
[[noreturn]] static void exitNow(int rc) {
    cout.flush();
    cerr.flush();
    fflush(stdout);
    fflush(stderr);
    _Exit(rc);
}

static int runStart(const vector<string>& args) {
    // Consume secrets before any thread or child exists. Only spawnApp restores
    // the app's MCP token, in that child's environment.
    optional<string> envToken;
    string inheritedMcpToken;
    try {
        envToken = takeEnvironment("ANCHORBOLT_TOKEN");
        inheritedMcpToken = takeEnvironment("TRUSSC_MCP_TOKEN").value_or("");
    } catch (const exception& e) {
        cerr << "anchorbolt start: " << e.what() << endl;
        return 1;
    }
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
    askToBeToldOfShutdown(kShutdownToldFirst);
#endif
    StartOptions opt;
    // Pre-pass: config file loads first so flags override it.
    if (!loadStartConfig(args, opt)) return 1;
    // Env token sits between config (tokenFile) and the --token flag. An empty
    // one counts as not set.
    if (envToken && !envToken->empty()) opt.token = *envToken;
    if (!parseArgs(args, opt)) return 1;
    string unreadInCurrent;
    for (const auto& warning : unreadConfigWarning(opt.runPath, opt.configPath, &unreadInCurrent))
        configWarning(opt, warning);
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
    auto resolve = [&](const fs::path& given) -> fs::path {
        fs::path found = resolveApp(given, tried);
        if (!found.empty() || opt.noDisk) return found;
        // An update that was cut off can have removed the binary. recoverUpdate puts
        // it back once this start holds the supervisor lock.
        for (const auto& path : tried) {
            UpdateMarker marker;
            if (readUpdateMarker(pairTokenFile(path).parent_path() / "update.json", path, marker) == MarkerRead::Ok &&
                marker.phase != UpdatePhase::Failed && !updateBackup(marker, path).empty())
                return path;
        }
        return {};
    };
    // As spelled first: the spelling names the state folder.
    fs::path runPath = resolve(opt.runPath);
    if (runPath.empty()) {
        fs::path trimmed = withoutTrailingSeparator(opt.runPath);
        if (trimmed.string() != opt.runPath) runPath = resolve(trimmed);
    }
    if (runPath.empty()) {
        const fs::path app = configAppInFolder(opt);
        if (!app.empty()) runPath = resolve(app);
        // "-p .": what start does here without -p, where the config's app comes first.
        else if (isCurrentFolder(opt.runPath)) runPath = resolve({});
        if (!runPath.empty() && !isCurrentFolder(opt.runPath))
            logNotice("anchorbolt") << "app: " << runPath.string() << " (\"app\" in the config; "
                                    << fs::path(opt.configPath).parent_path().string()
                                    << " has no app of its own name)";
    }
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
                 << "'anchorbolt setup-autostart status' shows how)." << endl;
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
    else {
        error_code ec;
        fs::path cwd = fs::absolute(opt.cwd, ec);
        if (!ec && !fs::exists(cwd, ec) && !ec)
            configWarning(opt, "the app's working directory " + cwd.string() + " does not exist");
    }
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
                << "--server " << urlForDisplay(opt.serverUrl)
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
        if (opt.token.empty() && !saved.token.empty()) opt.token = saved.token;
    }

    if (serverMismatch) {
        string savedDisplay = urlForDisplay(saved.serverUrl), serverDisplay = urlForDisplay(opt.serverUrl);
        string mismatchMsg =
            "anchorbolt start: this app was paired with " + savedDisplay +
            "\n  but --server is " + serverDisplay +
            (savedDisplay == serverDisplay ? " (the URLs differ in hidden details)" : "") +
            ".\n  The saved token won't authenticate against a different fleet.\n";
        if (!opt.token.empty()) {
            // --token / env supplied: explicit intent, use it and overwrite.
            cerr << mismatchMsg;
        } else if (sysutil::stdinIsTty()) {
            if (!promptOnboard(opt, mismatchMsg)) {
                cerr << "  cancelled - the identity for " << urlForDisplay(saved.serverUrl)
                     << " was kept." << endl;
                return 1;
            }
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
            } else {
                cerr << "anchorbolt start: --server needs a token (no open mode).\n"
                        "  pair with a 6-digit code from the dashboard:  --pair <code>\n"
                        "  or pass a token from `anchorbolt-server token agent new <id>`:  --token tc-..."
                     << endl;
                return 1;
            }
        }
    }
    if (opt.identity->id().empty() && savedIdentityGivesId(saved, opt.token, opt.serverUrl))
        opt.identity->set(saved.appId);
    opt.appId = opt.identity->id();
    if (opt.appId.empty()) {
        opt.appId = runPath.stem().string();
        for (char& c : opt.appId) {
            if (!isalnum((unsigned char)c) && c != '-' && c != '_' && c != '.') c = '-';
        }
        if (opt.appId.empty() || opt.appId.find_first_not_of('.') == string::npos)
            for (char& c : opt.appId) c = '-';
        if (opt.appId.empty()) opt.appId = "app";
        if (opt.appId.size() > 64) opt.appId.resize(64);
    }
    // Where logs, the push cursor and the record spool live. Never destroyed:
    // a detached sender thread may still log at exit.
    const auto stateFolder = pairTokenFile(opt.runPath).parent_path();
    string logFallback, logFallbackNote;
    OlderFoldersOptions olderFolders;
    if (opt.noDisk) {
        g_store = newMemoryStore((int64_t)opt.spoolMaxMB * 1048576, opt.spoolKeepDays,
                                  /*retain=*/!opt.serverUrl.empty(), initialSpoolId);
    } else {
        static PortLock logLock; // Held until process exit, including after finish.
        auto mark = logFolderMark(opt.serverUrl, opt.token);
        LogFolderResult opened;
        string reason;
        fs::path usedLogDir;
        if (!opt.logDir.empty()) {
            error_code ec;
            auto base = fs::absolute(opt.logDir, ec);
            if (!ec) fs::create_directories(base, ec); // The chosen base keeps its own access policy.
            if (ec) opened.error = ec.message();
            else opened = openLogFolder(base / installFolderName(opt.runPath), mark, logLock, true);
            if (opened.folder.empty()) reason = "cannot use --log-dir: " + opened.error;
            else usedLogDir = base;
        }
        if (opened.folder.empty()) {
            opened = openLogFolder(stateFolder, mark, logLock);
            if (opened.folder.empty()) {
                if (!reason.empty()) reason += "; ";
                reason += "cannot use the state log folder: " + opened.error;
            }
        }
        if (!opened.folder.empty()) {
            olderFolders = {opened.folder, stateFolder, usedLogDir, datadir::stateBase()};
            g_store = newDiskStore(opened.folder, opt.spoolKeepDays,
                (int64_t)opt.spoolMaxMB * 1048576, initialSpoolId, lastLogFolderPath(datadir::stateBase(), mark));
        } else {
            g_store = newMemoryStore((int64_t)kNoDiskDefaultMB * 1048576, opt.spoolKeepDays,
                                    !opt.serverUrl.empty(), initialSpoolId);
        }
        if (!opened.notice.empty()) {
            logNotice("anchorbolt") << opened.notice;
            eventLog(opened.notice, false);
        }
        if (!reason.empty()) {
            logFallbackNote = "Logs and records are kept " + string(opened.folder.empty() ?
                "in memory for this run" : "in the state log folder for this run") + ": " + reason;
            logFallback = logFallbackNote;
            if (!opened.folder.empty()) logFallback += " (" + opened.folder.string() + ")";
            logWarning("anchorbolt") << logFallback;
            eventLog(logFallback, false);
        }
    }

    // Save only a confirmed identity; a replacement token keeps the old file until whoami answers.
    if (!opt.serverUrl.empty() && !opt.token.empty() && !opt.identity->id().empty() &&
        (opt.identity->id() != saved.appId || opt.token != saved.token ||
         opt.serverUrl != saved.serverUrl)) {
        fs::path pf = pairTokenFile(runPath);
        if (savePairTokenFile(pf, opt.identity->id(), opt.token, opt.serverUrl, runPath)) {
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
    // the sender thread; the supervision loop never waits on the network.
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
        g_updateEnd = true;
        noteStopAsked();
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
        while (g_updateRunning && msSinceStopAsked() < 3500)
            this_thread::sleep_for(chrono::milliseconds(10));
        if (g_updateRunning) {
            logNotice("anchorbolt") << "the update did not end in time";
            eventLog("the update did not end in time");
        }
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
            exitNow(rc);
        }
        return rc;
    };
    if (!opt.serverUrl.empty()) {
        // Log forwarding: app log + supervisor events. Shipped every poll cycle
        // INDEPENDENT of app health — while the app hangs, the supervisor's
        // "unresponsive / restarting" lines still reach the server, which is what
        // distinguishes "app down, being handled" from "machine gone" remotely.
        // Each source keeps a delivery cursor (see LogShipper): what the server
        // hasn't confirmed stays pending in the local files and ships later.
        if (opt.identity->id().empty()) {
            logNotice("anchorbolt") << "fleet server " << urlForDisplay(opt.serverUrl)
                << ": asking which app this token belongs to; the app runs meanwhile";
        } else {
            logNotice("anchorbolt") << "pushing to fleet server " << urlForDisplay(opt.serverUrl)
                << " as '" << opt.identity->id() << "'"
                << (opt.denyUpdate ? " (remote update DENIED)" : "")
                << (opt.denyReboot ? " (remote reboot DENIED)" : "");
        }
        push = make_unique<PushSender>(opt, *g_store,
            identityCallback(pairTokenFile(runPath), runPath, opt.token, opt.serverUrl, notifier), olderFolders);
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
    for (const auto& warning : opt.configWarnings) eventLog(warning, false);
    string note = refusalNote(opt);
    logNotice("anchorbolt") << note;
    eventLog(note, false);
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
                                << " app's MCP server (the app gets it)";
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

    try {
        string text = configMistakeNote(opt.configMistakes);
        if (!text.empty()) {
            eventLog(text);
            if (push) push->alert("note", text);
        }
    } catch (...) {
        try {
            logNotice("anchorbolt") << "cannot report config mistakes; continuing start";
            eventLog("cannot report config mistakes; continuing start");
        } catch (...) {} // Even a logging failure must not stop startup.
    }
    if (push && !logFallbackNote.empty()) push->alert("note", logFallbackNote);
    // With -p, settings of the current folder may have been meant: on the dashboard, too.
    if (push && opt.runPathSet && !unreadInCurrent.empty()) push->alert("note", unreadInCurrent);
    try {
        beginRefusalRecord(opt, push.get());
    } catch (...) {
        logNotice("anchorbolt") << "cannot check the refusal record; continuing start";
        eventLog("cannot check the refusal record; continuing start");
    }
    try {
        reportAutostartOptions(opt);
    } catch (...) {
        logNotice("anchorbolt") << "cannot check autostart information; continuing start";
        eventLog("cannot check autostart information; continuing start");
    }
    FirstLaunch firstLaunch = recoverUpdate(opt, stateFolder);
    if (push) channel.emplace(opt, runId);
    const bool canReboot = rebootSupported();
    // Remote desktop report: scanned only when there is a server to tell,
    // and not with --no-disk (the tools write logs of their own, e.g.
    // RustDesk on every --get-id).
    unique_ptr<RdScanner> rdScanner;
    if (push && !opt.noDisk) {
        // The tools run in <state>/<binary>-<hash>/tmp/rd-scan-<pid> (a tool may write
        // logs into its cwd), never in start's own cwd.
#ifdef _WIN32
        const string pid = to_string(GetCurrentProcessId());
#else
        const string pid = to_string(getpid());
#endif
        rdScanner = make_unique<RdScanner>(stateFolder / "tmp" / ("rd-scan-" + pid));
    }
    SuperviseInputs superviseInputs{opt, inbox, inheritedMcpToken, mcpTokenFile,
        mcpTokenWritten, notifier.get(), push.get(), channel ? &*channel : nullptr,
        rdScanner.get(), canReboot, pruneDay, firstLaunch};
    SuperviseResult result = superviseApp(superviseInputs);
    if (result.gaveUp) return finish(1);
    if (channel) channel->stop();   // its last results go out while the records drain
    if (notifier) {
        notifier->flushAndStop();
        g_notifier.reset();
    }
    // Final flush so the shutdown events reach the server too (bounded: an
    // unreachable server must not hold up exit), then persist the cursor
    // unconditionally — the lazy 60s cadence doesn't apply to exit.
    return finish(result.exitCode);
}

int cmdStart(const vector<string>& args) {
    int rc = runStart(args);
#ifndef _WIN32
    // An update thread may still run; the static destructors must not meet it.
    if (g_updateRunning) exitNow(rc);
#endif
    return rc;
}
