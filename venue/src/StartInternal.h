// Declarations shared by the files of `anchorbolt start`: Start.cpp and the
// Start*.cpp next to it. Everything is in namespace startimpl.
#pragma once

#include "Start.h"
#include "UpdateMarker.h"
#include "AppIdentity.h"
#include "ConfigKeys.h"
#include "RemoteRefusal.h"
#include "RefusalRecord.h"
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

namespace fs = std::filesystem;

namespace startimpl {

using namespace std;
using namespace tc;

struct StartOptions {
    map<string, OptionSource> refusalSources;
    string runPath;              // app binary (positional, required)
    bool   runPathSet = false;   // -p given
    string configApp;            // the config's "app" as written (empty = none)
    vector<string> appArgs;      // passed to the app verbatim (after --)
    string cwd;                  // working dir (default: the binary's directory)
    string projectDir;           // derived: TrussC project root (git/trusscli home)
    string logDir;               // empty = logs below the install's state folder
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
    int    updateTimeoutSec = 0;  // whole remote update; 0 or less means no limit
    int    graceSec    = 120;    // boot grace for endpoint notice and update audition;
                                 // a crash/exit still restarts immediately.
    string serverUrl;            // fleet server base URL (empty = no push; may be
                                 // filled from the saved identity if neither
                                 // --server nor --no-server is passed)
    bool   noServer = false;     // --no-server: force local-only supervision
                                 // regardless of what the token file remembers.
    string appId;                // display name (known id, else safe binary name)
    shared_ptr<AppIdentity> identity = make_shared<AppIdentity>();
    string token;                // agent token (--token > ANCHORBOLT_TOKEN > tokenFile > pair file)
    string pairCode;             // --pair <code>: redeem for id+token, then persist
    bool   pairCodeSet = false;
    vector<string> configWarnings;
    vector<ConfigMistake> configMistakes; // only the config loaded by this start
    string configPath;           // config file that was loaded (empty = none)
    string configExpected;       // where one would have been read from, without --config
    int    thumbIntervalSec = 30;    // 0 = never push on a timer (a look on
                                     // request still works; see noScreenshots)
    int    thumbWidth = 512;
    int    thumbQuality = 75;
    bool   denyUpdate = false;   // opt out of remote update/rollback for this app
    bool   denyReboot = false;   // opt out of the remote machine reboot
    bool   denyCall = false;     // refuse fleet calls of the app's tools
    bool   denyRestart = false;  // refuse fleet restarts of the app
    bool   monitorOnly = false;  // refuse all four command groups
    bool   mcpToken = false;     // --mcp-token: a random TRUSSC_MCP_TOKEN per app
                                 // launch unless start was given one. Restored
                                 // only for the app; requests use the same Bearer.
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
// Why the supervisor stops: a suffix on the stop event's text. The first
// reason given wins (a shutdown that also closes the terminal stays a
// shutdown). Set from signal handlers too, so a lock-free int.
enum StopReason : int { kStopUnknown = 0, kStopShutdown, kStopSessionEnded,
                        kStopSessionEnding, kStopTerminalClosed, kStopConsoleClosed,
                        kStopAsked };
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
// What a waiter gives the stop path: under the ~5 s Windows allows a console
// handler or a session-end message before ending the process.
constexpr chrono::milliseconds kStopWaitConsole{4500};
constexpr chrono::milliseconds kStopWaitEndSession{4000};
// At a session end, how long the app gets to close on WM_CLOSE before it is
// left to Windows: short enough that it is released well before the 4 s
// above run out (a process ended with the app still in its job would take
// the app with it).
constexpr int kSessionEndCloseMs = 2000;

// Defined in Start.cpp (in this order there).
extern atomic<bool> g_stop;
extern atomic<int64_t> g_appFrameNs;
extern atomic<bool> g_restartRequested;
extern atomic<bool> g_updateRunning;
extern atomic<bool> g_updateHold, g_updateAppDown;
extern atomic<bool> g_updateEnd;
extern atomic<bool> g_rebootRequested;
extern atomic<bool> g_rebootPending;
extern mutex g_rebootMutex;
extern string g_rebootCmdId;
extern string g_rebootBy;
// Lock order: BackupResult, binary, state, reboot, marker (leaf). Health checks use only state.
// Wait for the supervision loop without holding any of these locks.
extern mutex g_updateBinaryMutex;
extern mutex g_updateMutex;
extern atomic<bool> g_updateVerify;
extern uint64_t g_updateGeneration;
extern bool g_updateBackupMade;
extern bool g_updateCheckOpen, g_updateWaiting, g_updateRestoreFailed;
extern bool g_updateCanEnd;
extern atomic<bool> g_updateRestart;
extern unsigned g_updateWaitRestarts;
extern bool g_updateWaitCancelled;
extern bool g_updateRolledBack;
extern atomic<uint64_t> g_appLaunch;
extern atomic<int> g_appWinW, g_appWinH;
extern atomic<int> g_appFps;
extern atomic<uint64_t> g_appUp;
extern atomic<int> g_stopReason;
extern atomic<bool> g_sessionEnd;
extern atomic<bool> g_sessionEndCancelled;
extern atomic<int64_t> g_stopAskedNs;
extern StopGate& g_stopGate;
extern atomic<bool> g_rdWanted;
// Effective app token saved outside the process environment; only the app gets it.
extern mutex g_appMcpTokenMutex;
extern string g_appMcpToken;
extern atomic<bool> g_appMcp401Logged;
extern atomic<bool> g_mismatchSaid;
extern atomic<bool> g_updateFailed;
extern atomic<int> g_outputReaders;
#ifdef _WIN32
extern atomic<bool> g_sessionWindowQuitting;
#else
extern mode_t g_inheritedUmask;
#endif

// Start.cpp: functions the other files call back into.
void requestStop(StopReason why);
void noteStopAsked();

// StartUtil.cpp
const array<signed char, 256>& b64Table();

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
vector<unsigned char> b64decode(const string& s);
string dumpSafe(const Json& j);

// Machine-wide memory, the OS's view. Rides every heartbeat and gets
// snapshotted into the event log on failures — so an operator can tell
// "our app leaked" from "something else ate the machine" (OOM exoneration).
struct MachineMem {
    int64_t totalBytes = 0;
    int64_t availBytes = 0;
};
MachineMem machineMem();
string localStamp(const char* fmt);

// Supervisor event log: one line per lifecycle event. This is what you read
// the morning after — when/why restarts happened, with the machine's memory
// state at each failure. Where the line goes is the venue store's business
// (VenueStore below): a daily file next to the app logs, or memory with
// --no-disk. Called from the loop, sender, command channel and update threads.
// echo=false stores an event whose console message was already printed.
void storeEventLine(const string& msg, bool echo = true);   // defined with the stores
void eventLog(const string& msg, bool echo = true);
Json venueRequest(Json body = Json::object());
bool noteProtocol(const Json& reply);
string venueRefusal(int status, const Json& reply);
string urlForDisplay(const string& url);
string replyError(const Json& reply, const string& body);
void noteVersionMismatch(const string& channel, int status, const string& why);
void noteServerTakesUs();
string machineMemNote();
int64_t unixMs();
string randomId();
string stampMs(int64_t ms);
int64_t machineUptimeSec();

// One record as the spool holds it (Records.h).
struct SpoolRec {
    uint64_t seq = 0;
    int64_t  at = 0;
    string   kind;   // heartbeat | event | thumb | image | remote-desktop
    string   name;   // image name
    string   line;   // the record as spooled (one JSON object)
    int64_t  bytes = 0;   // thumb / image: the JPEG's size (0 = gone)
};

fs::path resolveApp(fs::path input, vector<string>& tried);

// ---- remote reboot ------------------------------------------------------------
constexpr int kRebootDeliverSec = 3;    // for the reboot event to reach the server
constexpr int kRebootWaitSec = 120;     // reboot accepted but we are still running:
                                        // after this, it did not happen

// StartUpdate.cpp
string commitName(string out);
string gitHash(const string& projectDir);
string deriveProjectDir(const fs::path& runPath, const string& cwd);
struct UpdateStart { bool ok; string text; };
UpdateStart startUpdateJob(const StartOptions& opt);
constexpr unsigned kUpdateWaitRestarts = 3;
constexpr int kUpdateWaitMinSec = 600;
int64_t updateWaitSec(int graceSec);
// Events of other threads, sent by the supervision loop.
struct SuperviseEvent { string kind, text; };
void queueSuperviseEvent(const string& kind, const string& text);
vector<SuperviseEvent> takeSuperviseEvents();
enum class BackupStatus { Kept, NothingToKeep, Failed };
struct BinaryBackup { BackupStatus status; string reason; };
BinaryBackup stageCurrentBinary(const fs::path& binary);
BinaryBackup commitCurrentBinary(const fs::path& binary);
void dropCurrentBinary(const fs::path& binary);
enum class FirstRunEnd { Exited, Signaled, CannotStart, Restarted, RebootFailed };
enum class FirstRunDecision { Nothing, Pending, Rollback, NoBackup };
FirstRunDecision firstRunDecision(bool pending, bool healthy, FirstRunEnd end, bool backupMade);
// Manual rollback while the app may still be running. Empty reason on success.
// Without `from` the backup at <binary>.prev is used.
bool restorePreviousBinary(const fs::path& binary, string& reason, const fs::path& from = {});
// Windows rename sequence, also exercised on POSIX with injected failures.
using RollbackRename = function<void(const fs::path&, const fs::path&, error_code&)>;
bool replaceRunningBinary(const fs::path& tmp, const fs::path& target, string& reason,
                          const RollbackRename& rename);

// StartConfig.cpp
const map<string, bool>& startFlags();
bool configArgument(const vector<string>& args, fs::path& path);
bool pathArgument(const vector<string>& args, fs::path& path);
bool parseArgs(const vector<string>& args, StartOptions& opt);
bool loadConfig(const fs::path& path, StartOptions& opt);
bool loadStartConfig(const vector<string>& args, StartOptions& opt);
fs::path configAppInFolder(const StartOptions& opt);
bool isCurrentFolder(const fs::path& path);
// The app of `start` and of the commands that find it as start does: the path as spelled (the
// spelling names the state folder), then without the separator at its end, then the config's
// "app" for a -p folder without an app of its own.
fs::path findApp(const fs::path& given, const StartOptions& opt,
                 const function<fs::path(const fs::path&)>& resolve, bool* fromConfig = nullptr);
string installFolderName(const fs::path& runPath);
fs::path pairTokenFile(const fs::path& runPath);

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
SavedIdentity loadPairTokenFile(const fs::path& file);
bool savePairTokenFile(const fs::path& file, const string& appId,
                       const string& token, const string& serverUrl,
                       const fs::path& runPath);
bool redeemPairCode(const string& serverUrl, const string& code,
                    StartOptions& opt, string& err);
bool isPairCode(const string& code);
bool promptOnboard(StartOptions& opt, const string& intro = "");
void printConfigTemplate();

// StartPorts.cpp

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
extern std::vector<PortLock> g_portLocks;  // defined in Start.cpp
int choosePort(const StartOptions& opt);
bool lockSupervisor(const fs::path& lockFile, string& holder, bool noDisk);

} // namespace startimpl
