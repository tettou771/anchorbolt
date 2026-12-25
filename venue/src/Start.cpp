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
#include "StartInternal.h"
#include "StartRemoteDesktop.h"
#include "AppMcp.h"
#include "VenueStore.h"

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

// The store `start` runs with; set once in cmdStart, never destroyed
// (a detached sender thread may still log at exit).
VenueStore* g_store = nullptr;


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
