#pragma once

#include "ServeE2E.h"

// Types, constants and shared state of `anchorbolt-server serve`, for the
// files that make up serve. The globals are defined in Serve.cpp.

#include "DashboardFiles.h"
#include "HttpAuth.h"
#include "MessageLimit.h"
#include "LogDayCap.h"
#include "Oidc.h"
#include "RecordGaps.h"
#include "ScheduledHours.h"
#include "StoreLimits.h"
#include "Token.h"
#include "common/Control.h"
#include "common/JsonSafe.h"
#include "common/Records.h"
#include "common/Proto.h"
#include "common/Sink.h"

#include <TrussC.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <future>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace serveimpl {

using namespace std;
using namespace tc;

// HTTP worker threads: a fixed default sized for a small box instead of
// httplib's hardware_concurrency()-based one. Under load the pool grows to
// kThreadGrowth times this (a dashboard command waits up to 20 s on a worker,
// a keep-alive connection holds one for up to 1 s idle), plus one per live
// stream (kMaxLiveStreams, each holds a worker while open), so streams never
// take the workers other requests had. A held control poll adds one more
// until its connection closes with the reply (HttpTaskQueue.h); the queue
// does not grow with these. The extra threads exit once idle.
constexpr int kDefaultThreads = 8;
constexpr int kThreadGrowth = 4;
constexpr int kMaxLiveStreams = 32;
constexpr int kDefaultMaxHeldPolls = 256;
constexpr int kMaxHeldPollsLimit = 2048;
constexpr int kOtherThreads = 12;  // Listener, watchers, registrar, notifier and the like.
inline size_t baseWorkerCount(int threads) { return (size_t)threads * kThreadGrowth + kMaxLiveStreams; }
int maxControlWaitSec(int offlineAfterSec);
extern int g_maxWaitSec;
constexpr size_t kFileMargin = 128;  // Listener, logs, registries and concurrent record/file writes.
constexpr size_t kMinQueued = 16;
constexpr int kQueuedPerWorker = 2;  // Absorb short bursts without an unbounded socket backlog.
constexpr size_t kMaxPayloadBytes = 16 * 1024 * 1024;
constexpr int kMaxThreads = 256;
constexpr int kDefaultMessagesPerMin = 1000;

struct FileLimitPlan {
    uint64_t soft;
    size_t queued;
    int held;
    bool shrunk, insufficient;
};
// UINT64_MAX represents an unlimited soft/hard descriptor limit.
FileLimitPlan fileLimitPlan(int threads, int held, uint64_t soft, uint64_t hard);
int listenBacklog(int threads, size_t queued, int held);
string listenBacklogText(int requested, optional<int> cap, const string& name);
void serveListenerSelftest(const function<void(const string&, bool)>& check);
int heldForTasks(int threads, int held, uint64_t tasksLeft);
uint64_t cgroupTasksLeft(const string& procSelfCgroup, const fs::path& root);

extern proto::Range g_protoRange;  // Set before HTTP workers start.

struct ServeOptions {
    proto::Range protoRange = proto::processRange();
    int    port     = 54722;  // "truss" typed on the QWERTY number row
    string dataDir  = "anchorbolt-data";
    limits::Retention retention;  // server-side; independent of app-side --log-keep
    bool   autoApprove = false;  // execute mutating /mcp calls directly (no queue)
    int    approvalTtlSec = 900; // pending approvals expire after this
    int    offlineAfterSec = 60;  // venue silence before offline (event + red dot)
    int    notifyWithinSec = 600; // events older than this when they arrive are
                                  // stored only (one summary per resend burst)
    int    messagesPerMin = kDefaultMessagesPerMin;  // venue alert/note storage cap; 0 = no limit
    int    maxLogMbPerDay = 0;  // stored log MB per app per local day; 0 = no limit
    string bindAddr;          // IPv4 address to listen on; empty = all interfaces
    bool e2ePreview = false;
    string e2eTenantId;
    bool   open = false;       // anonymous dashboard access while no operators exist
    string publicUrl;         // --public-url: our own address (OAuth); empty = per request
    oidc::Config oidcConfig;
    optional<string> oidcSecretFile;
    bool oidcOption = false, oidcEnabled = false;
    bool publicUrlOption = false;
    optional<string> allowCommands;  // --allow-commands: command groups sent to
                                     // venues (unset = all of them)
    size_t httpQueueSize = 0;  // Resolved at startup from RLIMIT_NOFILE; zero uses the default.
    int    maxHeldPolls = kDefaultMaxHeldPolls;  // --max-held-polls; lowered at startup for file and task limits
    int    threads = kDefaultThreads;  // HTTP worker threads kept running
    int    liveMaxWidth = control::kLiveDefaultMaxWidth;  // live view frame width cap (px)
    bool   liveMaxWidthSet = false;  // ...given with --live-max-width (detail keeps it)
    int    liveIdleMinutes = 5;      // --live-idle-minutes: a viewer without input stops counting
    bool   remoteDesktopLinks = true;  // --remote-desktop-links on|off
};

bool parseArgs(const vector<string>& args, ServeOptions& opt);
string signInStartupText(const fs::path& dataDir, bool open, bool operators, bool unreadable);
string signInTransitionText(bool previous, bool now, bool unreadable);

struct ImageSlot {
    vector<unsigned char> jpeg;
    uint64_t seq = 0;
    int64_t  atMs = 0;     // record time of jpeg (the newest one wins)
};

// Recent log lines held in memory for the UI (full history lives on disk).
// seq is a per-app cursor so the browser can fetch only what's new.
struct LogLine {
    uint64_t seq;
    string   at;    // server receive time HH:MM:SS
    string   src;   // "app" | "sup"
    string   text;
    string   origin = "";   // event source, when supplied (empty for log lines)
    Json     cap;           // daily log cap marker rows only (else null)
};

constexpr size_t kThumbGapsKept = 5;   // AppState::thumbGaps

// Read-only cap snapshot for app listings and log history.
struct LogCapView {
    string   date;
    uint64_t bytes = 0;            // size of that date's log file
    logcap::State state;
    optional<bool> venueKeeps;     // the venue has log files (not --no-disk); unset = not known
};

struct AppState {
    LogCapView logCap;                              // today's stored log and its cap
    Json     health;                                // newest heartbeat payload (by record time)
    int64_t  healthMs = 0;                          // its record time (unix ms)
    // The newest heartbeat's plaintext header fields (the server reads these,
    // never the health body): whether the app answers its health check, whether
    // the venue sends images (false = --no-screenshots), and refused command groups.
    // Persisted with health.
    bool     responding = true;
    bool     screenshots = true;
    vector<string> refuses;                         // command groups refused at the venue
    // Records of kinds this server does not know: kind -> (newest record
    // time in unix ms, count this session). Shown to the dashboard as
    // "unknown" (it ignores them).
    map<string, pair<int64_t, uint64_t>> otherKinds;
    bool     otherSeeded = false;                   // otherKinds read from other/ once
    // "Alive time": the newest record time from this venue, of any kind. Only
    // a newer record moves it, so a resent backlog never makes an app look
    // online. lastSeen is the same instant on the steady clock (offline check).
    chrono::steady_clock::time_point lastSeen{};
    int64_t  lastSeenUnix = 0;                      // alive time, unix s (0 = never); persisted
    int64_t  aliveMs = 0;                           // alive time, unix ms
    int      clockSkewSec = 0;                      // venue clock minus ours, last request
    bool     hidden = false;                        // hidden from the wall (restorable)
    bool     offlineAnnounced = false;              // this offline was sent to the sinks; persisted
    // The offline watcher's offline state (hours::watchSilence, so with the
    // grace after a serve restart), persisted. It drives hours::decide() and
    // is the "offline" /api/apps shows (red dot; may be quiet). The
    // uptime-kuma beat uses plain silence instead (offline watcher).
    bool     watchOffline = false;
    bool     offlineOutside = false;                // this offline began outside the hours; persisted
    // Restored as online after a restart: its silence counts from serve
    // start (g_serveStart) until it reports (hours::Restored::grace).
    bool     graceFromStart = false;
    // Restored offline; cleared by the first record that advances the alive time.
    bool     offlineUntilReport = false;
    hours::Kind hoursSeen = hours::Kind::Unset;     // scheduled hours at the watcher's last pass
    int64_t  lastStopUnix = 0;                      // last clean 'stop' event; persisted
    vector<unsigned char> thumb;                    // newest JPEG (by record time)
    int64_t  thumbMs = 0;                           // its record time (unix ms)
    uint64_t thumbSeq = 0;                          // bumped per change (cache busting)
    // The venue's thumbnail interval as seen here: the gaps (ms) between the
    // newest thumbnails received this session, newest last, at most
    // kThumbGapsKept; thumbSessMs is the time of the last one (0 = none yet).
    deque<int64_t> thumbGaps;
    int64_t  thumbSessMs = 0;
    map<string, ImageSlot> images;                  // custom statusImage uploads
    deque<LogLine> logs;                            // ring buffer, newest last
    uint64_t nextLogSeq = 1;
    bool preloaded = false;                         // disk log tail loaded this session
    deque<LogLine> alerts;                          // app-raised operator alerts
    uint64_t nextAlertSeq = 1;
    int unackedAlerts = 0;                          // wall badge; Clear resets
    recgaps::Missing missing;                       // pending missing-record note
    // Seqs settled without a record since this serve started: below the
    // venue's `from`, in its `gone`, and omitted images (/api/apps "settled").
    recgaps::Gap settledFrom, settledGone;
    uint64_t settledOmitted = 0;
    size_t settledRanges = 0;                      // current spool's received or settled ranges
    msglimit::State messages;                       // venue alert/note window and pending summary
    // Events that arrived too old to notify one by one (a resend after a
    // connection gap): counted per event, one summary once the burst ends.
    map<string, int> lateEvents;
    int64_t lateFirstMs = 0, lateLastMs = 0;        // record time range of the burst
    chrono::steady_clock::time_point lateArrived{}; // last late event's arrival
    // Remote desktop tools the venue reported (RemoteDesktop.h), checked
    // again here. Heartbeats carry it only when it changes, so it is kept
    // apart from `health` (and out of it); persisted with the registry.
    Json     remoteDesktop = Json::array();
    int64_t  remoteDesktopMs = 0;                   // its record time (unix ms)
    map<string, string> rdLastIds;                  // tool -> last valid ID seen (ID change events)

    // Live view: latest frame pushed by the agent, plus lifecycle bookkeeping.
    // The stream is driven implicitly by the browsers watching (an open GET
    // /api/live/<id>/stream, its /view heartbeats, or GET /api/live polling) —
    // no explicit start/stop: each keeps liveWantedUntil ahead, and the
    // venue's replies say whether to stream.
    // Frames are shared, never changed once stored: the poll and the streams
    // take a reference under g_appsMutex and copy nothing there.
    shared_ptr<const vector<unsigned char>> liveFrame;   // latest JPEG (null = none)
    uint64_t liveSeq = 0;                           // bumped per frame (X-Live-Seq)
    chrono::steady_clock::time_point liveAt{};      // when it arrived (staleness)
    int64_t  liveAtMs = 0;                          // ...as unix ms (the stream's "t")
    int64_t  liveVenueAtMs = 0;                     // when the venue captured it (venue unix ms, 0 = not said)
    chrono::steady_clock::time_point liveWantedUntil{};  // a browser is watching
    string liveRun;                                 // run and frame number of the
    uint64_t liveFrameNo = 0;                       // newest frame (two may overtake)
    int      liveStep = -1;                         // the venue's step for it (-1 = not said)
    // The width each watching browser asks for (?w=), by viewer; an entry
    // lasts as long as that browser's stream, /view or polls keep it wanted.
    struct LiveViewer { int w; chrono::steady_clock::time_point until; };
    map<string, LiveViewer> liveViewers;
    // The full-resolution crop that came with liveFrame (empty = none) and
    // its "<x>,<y>,<w>,<h>,<sourceWidth>,<sourceHeight>" in px.
    shared_ptr<const vector<unsigned char>> liveCrop;   // null = none
    string liveCropRect;
    // The app's window for liveFrame, as the venue said it (the frame's "window"):
    // size in points and dpiScale (0 = not said). The dashboard maps clicks
    // with it, so a frame right after an app restart (no health size yet)
    // maps right too.
    int      liveWinW = 0, liveWinH = 0;                // points (0 = not said)
    double   liveWinDpi = 0;
    // Where each browser's mouse is over the frame (?fx=&fy=), by viewer;
    // the one that moved last is the venue's live.focus. w: that
    // browser's shown frame width in device px (&fw=, 0 = not said).
    struct LiveFocus { double x, y; int w; chrono::steady_clock::time_point moved, seen; };
    map<string, LiveFocus> liveFocus;
    // The live mode (speed | balanced | detail): one per app, since everyone
    // watching sees the one stream. The last browser to pick one wins; who
    // and when are shown in the live bar. Back to balanced kLiveModeResetSec
    // after live was last wanted (liveModeNow).
    string   liveMode = "balanced";
    string   liveModeBy;                            // operator name ("" = the default)
    int64_t  liveModeAtMs = 0;                      // when it was picked (unix ms)
    chrono::steady_clock::time_point liveModeAt{};
    // A browser's last input (from the idle seconds its /view, stream or
    // poll says), by viewer. One whose input is older than the idle limit
    // (--live-idle-minutes) is not watching: it keeps nothing wanted and its
    // stream is closed. A browser that never says (an older dashboard) has
    // no entry and counts as before.
    map<string, chrono::steady_clock::time_point> liveInput;
    // An operator has this app's detail view open: the venue polls fast.
    chrono::steady_clock::time_point watchedUntil{};
};

// The detail view polls the app's log every few seconds; any per-app dashboard
// request marks the app watched for this long.
constexpr int kWatchedSec = 15;


constexpr size_t kLogRingSize = 500;

// Ingest limits per app (network input from venues). Thumbnails and status
// images are small JPEGs; the HTTP payload cap leaves room for the largest
// log batch an agent sends (256 KB of file text, JSON-escaped).
constexpr size_t kMaxImageBytes = 4 * 1024 * 1024;

// What a position copy covers (see "ingest positions" below).
struct PosFiles {
    bool any = false;                 // a copy exists (read or written)
    uint64_t gen = 0;                 // bumped by every save
    map<string, uint64_t> sizes;      // plain daily file name -> bytes covered
    uint64_t sinceCheckpoint = 0;     // row bytes appended since the checkpoint
    bool owed = false;                // a checkpoint failed: the next save writes one
};

// Log ingest per app: where each source's chain stands — (venue file, end
// offset) of the last batch appended — and the lock that serializes one app's
// appends. Kept apart from g_apps so the disk work (append, fsync, position
// file) runs without holding g_appsMutex. The position is persisted next to
// the logs (logpos.json in the app's content dir), so it survives a serve
// restart and travels with a backup of that folder.
struct LogIngest {
    mutex m;
    bool loaded = false;                       // logpos.json read this session
    bool writeFailing = false;                 // last append failed (log once)
    map<string, pair<string, int64_t>> pos;    // src -> (file, end)
    PosFiles files;
    logcap::State cap;                         // daily log cap (LogDayCap.h)
    bool totalFailing = false;                 // last totals row failed (log once)
};

// ---- approval queue -------------------------------------------------------
// Mutating fleet-/mcp/ calls (restart/reboot/clear log, mutating app_call) do not execute
// directly: they enqueue here and run only once a human approves — on the
// dashboard or via `anchorbolt-server approvals` on the server machine. The /mcp
// surface deliberately has NO approve tool, so an AI cannot approve its own
// request. `serve --auto-approve` restores the old direct-execution behavior.
struct Approval {
    string  app;
    string  action;          // "restart" | "reboot" | "clear-log" | "call"
    string  tool;            // for "call"
    Json    args;            // for "call" or "clear-log"
    string  requestedBy;     // operator name ("open" in open mode)
    int64_t created = 0;     // unix seconds
    int64_t expires = 0;     // unix seconds; past this a pending entry expires
    string  status = "pending";  // pending | approved | denied | expired
    string  decidedBy;
    Json    result;          // MCP-shaped execution result (set on approval)
    string  outcome;         // once an approved call finished: "ok" | "failed";
                             // "unknown" = serve restarted while it ran
    string  requestedVia;    // the AI client asking for them (OAuth), else empty
    string requester() const { return token::displayName(requestedBy, requestedVia); }
};

// ---- ingest positions and crash recovery ----------------------------------
// What the server holds of a venue's records (recpos) and logs (logpos) is
// kept in two copies in the app's folder:
//   <name>.json             rewritten after every request, never fsynced
//   <name>.checkpoint.json  fsynced; written only for what the data rows
//                           cannot tell (below), and every kCheckpointBytes
// Each copy has a generation number and the size of every plain daily file
// it covers (heartbeat-/alert- for records, log- for logs). An acknowledged
// request costs one fsync per data file it appended to: the rows themselves
// carry the position — a record row its seq and a tag of its spool ("sp"),
// the last row of a log batch the batch's (file, end), line count and
// generation ("pos"). Logpos's "day" holds daily cap state and an owed total;
// cap marker rows restore it past the copy. On first use of an app after a
// start, serve takes the newer readable copy and reads back the rows appended
// past the sizes it lists (readBackRows), so the positions it reports always
// match what the files hold:
// - serve killed: the page cache survives, the plain copy is at most one
//   request behind, and that request's rows are read back.
// - power loss: the rows of every acknowledged request were fsynced. The
//   plain copy may be old, empty or gone; then the checkpoint is used and
//   more rows are read back. Rows written but not fsynced may survive or not;
//   those that did count as stored (the venue resends the others), a torn
//   last line is cut off, and files read back are fsynced before any of it
//   is reported. A log position counts only if all its batch's lines are
//   there before it (a power loss can leave zeroed ranges on some
//   filesystems), and a record row only if its spool tag matches.
// - A file that cannot be listed or read in full is neither cut nor counted
//   as covered, and no checkpoint is written from that recovery.
// - What has no row goes to the checkpoint before the reply: seqs settled
//   without a row (images, refused records, records gone from the venue) and
//   an empty log batch with a position. Dropped log bytes count toward the
//   checkpoint interval; closing a source also checkpoints its cap state.
//   Later drops need no checkpoint of their own: a resend is dropped again.
//   Cap marker rows end a consecutive log batch run. A new spool is
//   checkpointed, with the folder fsynced, before its first row is written,
//   so rows read back always belong to the spool of the copy they are read
//   against.
// - Retention packs or drops plain days under the appender's lock, with a
//   checkpoint before (it covers their rows) and after (it no longer lists
//   them): recovery never reads a .lz4, and never takes a late-row file
//   recreated after packing for the one a copy lists.
// - A copy from an older serve (no generation) was fsynced on every request
//   and is taken as complete, and as the newest one: this serve writes a
//   generation into both copies, so a copy without one was written later, by
//   an older serve that ran after it (a downgrade and back).
// - A failed checkpoint is owed: the next save writes one, with the folder
//   fsynced.
constexpr uint64_t kCheckpointBytes = 4 * 1024 * 1024;

size_t dailyPrefixLen(const string& n);

enum class PosSync { None, File, Dir };   // Dir: also fsync the app folder

bool saveLogPos(const fs::path& appDir, LogIngest& ing, PosSync sync);

struct RecIngest {
    mutex m;
    bool loaded = false;               // recpos.json read this session
    bool writeFailing = false;         // last write failed (logged once)
    string spool;                      // the venue spool these seqs belong to
    records::RangeSet have;            // seqs stored (or refused for good)
    recgaps::GoneLog goneLog;
    recgaps::OmittedLog omittedLog;
    optional<int64_t> rangesLogMs, rangeLimitLogMs;
    PosFiles files;
};

// One record of a records request (Records.h), its body still in the
// request: JSON kinds are parsed into `data`, the others keep their bytes.
struct InRecord {
    uint64_t seq = 0;
    int64_t  atMs = 0;               // when the venue made it (venue clock)
    string   kind;                   // heartbeat | event | thumb | image | remote-desktop | other
    Json     data;                   // heartbeat: health; event: {event, origin?, text};
                                     // remote-desktop: the report (sanitized here)
    string   name;                   // image: status image name
    const char* bytes = nullptr;     // thumb / image / other kinds: the body
    size_t   size = 0;
    string   omitted;
    uint64_t omittedSize = 0;
    bool     responding = true;      // heartbeat header: the app answers its health check
    bool     screenshots = true;     // heartbeat header: images leave the venue
    vector<string> refuses;          // heartbeat header: refused command groups
};

bool validAppId(const string& id);   // also the rule for image names and record kinds

struct IngestReply {
    int  status = 200;
    Json body;
    // Remote desktop IDs that changed: event texts for the caller to record
    // (serveEvent takes the ingest lock this function holds).
    vector<string> rdEvents;
    optional<string> missingNote;                // also emitted after releasing the ingest lock
    optional<msglimit::Summary> messageSummary;   // also emitted after releasing the ingest lock
};

// --- which commands this server sends -------------------------------------------
// `serve --allow-commands <groups>` limits the commands this server sends to
// venues, e.g. "restart" for shared hosting or a server that mostly
// monitors. Every command passes AgentChannel::command, which refuses an
// action outside the allowed groups before anything reaches the venue; the
// dashboard (via /api/me) and the fleet MCP tools only mirror it.
constexpr const char* kAllowCommandsFlag = "--allow-commands";

struct CommandGroup {
    const char* name;
    vector<string> actions;   // command channel actions in this group
};

// Defined in Serve.cpp, in this order (g_agents: after AgentChannel).
extern atomic<int> g_liveStreams;
extern condition_variable g_liveCv;
extern int g_thumbFullHours;
extern int g_imageDays;
extern int g_liveMaxWidth;
extern bool g_liveMaxWidthSet;
extern int g_liveIdleSec;
extern int g_liveModeResetSec;
extern bool g_rdLinks;
extern httpauth::CookieNames g_cookieNames;
extern bool g_publicUrlSet;
extern map<string, AppState> g_apps;
extern mutex g_appsMutex;
extern map<string, shared_ptr<LogIngest>> g_logIngest;
extern mutex g_logIngestMutex;
extern map<string, Approval> g_approvals;
extern mutex g_approvalsMutex;
extern bool g_autoApprove;
extern int g_approvalTtlSec;
extern shared_ptr<Notifier> g_serveNotifier;
extern mutex g_serveNotifierMutex;
extern int g_notifyWithinSec;
extern int g_messagesPerMin;
extern uint64_t g_maxLogBytesPerDay;
extern int64_t g_messageWindowMs;
extern map<string, shared_ptr<RecIngest>> g_recIngest;
extern mutex g_recIngestMutex;
extern atomic<bool> g_stop;
extern set<string> g_allowedGroups;
extern mutex g_hoursProblemMutex;
extern atomic<int64_t> g_serveStart;
extern set<string> g_hoursProblemLogged;
extern mutex g_tenantMutex;
extern mutex g_codeGuardMutex;
extern int g_codeFails;
extern chrono::steady_clock::time_point g_codeWindowStart;

// Called by AgentChannel; defined in Serve.cpp and its parts.
void setApprovalResult(Approval& a, Json result);
void flushApprovals(const fs::path& dataDir);
string commandGroupOf(const string& action);
bool commandAllowed(const string& action);
string commandRefusal(const string& group);
Json mcpFromCommand(const Json& r, const string& failMsg);
pair<bool, string> lateCommandSummary(const Json& r);
void serveEvent(const fs::path& dataDir, const string& id, const string& ev, const string& text,
                const string& origin = "");
int rebootWaitSec();

struct AgentChannel {
    struct Entry {
        string id;
        Json cmd;                              // what goes on the wire (has "id")
        string action;
        string run;                            // the run it was handed to ("" = not yet)
        chrono::steady_clock::time_point handedAt{};   // when (our clock)
        uint64_t takenBy = 0;                  // the held request take() marked it for (its arrival)
        bool acked = false;
        chrono::steady_clock::time_point expires;
        shared_ptr<promise<Json>> prom;        // null: fire-and-forget input, or nobody waits any more
        // A reboot whose caller stopped waiting: kept for a while, and its
        // outcome (the venue's late answer, or its comeback) is recorded as an
        // event for the app instead.
        bool orphan = false;
        string approval;                       // the approval it executes ("" = none)
    };
    struct AppCtl {
        AppCtl() = default;
        AppCtl(const AppCtl&) = delete;
        AppCtl& operator=(const AppCtl&) = delete;
        condition_variable cv;                 // a held poll waits on it
        uint64_t arrival = 0;                  // control requests so far; the newest one owns the slot
        string arrivalRun;                     // the newest one's run
        uint64_t wakeGen = 0;                  // bumped when there is something for the venue
        bool held = false;                     // the newest one is being held
        int slots = 0;                         // held, or answered with its connection still closing
        deque<Entry> outbox;
        string run;                            // the run that polled last
        string agent;                          // its anchorbolt version
        chrono::steady_clock::time_point lastPoll{};
        chrono::steady_clock::time_point fastUntil{};     // venue polls fast after a hand-over
    };
    // An outcome to record for a reboot nobody waits for (set outside the lock).
    struct Late {
        string app, approval;
        Json reply;
    };
    // Nodes are stable and never erased: waiters keep a reference to their app.
    map<string, AppCtl> apps;
    fs::path dataDir;
    string epoch;                              // per serve process: ids never repeat
    uint64_t nextSeq = 1;
    // May be taken while g_appsMutex is held, never the other way round.
    mutex mutex_;
    int heldPolls = 0;                         // slots in use, all apps (AppCtl::slots)
    int maxHeld = 0;                           // --max-held-polls, as the file limit allows
    bool stopping = false;
    function<chrono::steady_clock::time_point()> clock = chrono::steady_clock::now;
    chrono::milliseconds heldCheck{control::kHeldCheckMs};

    struct Ticket { uint64_t arrival = 0, wakeGen = 0; string run; };
    enum class End { NotHeld, Woken, Superseded, Expired, Closed, Stopped };
    struct HoldResult { int waitSec = 0; End end = End::NotHeld; string superseded; };
    HoldResult hold(const string& appId, const Ticket& ticket, int seconds, function<bool()> closed,
                    function<bool()> onHeld = {});
    // onHeld is called once when the poll is held, without the lock. True: the
    // slot stays in use after hold() until the caller reports connectionEnded().
    void connectionEnded(const string& appId);
    optional<Json> take(const string& appId, const Ticket& ticket, int64_t uptimeSec,
                        string* superseded = nullptr);
    void giveBack(const string& appId, const Ticket& ticket);
    void wake(const string& appId);
    void stopHolding();

    static constexpr int kMaxSlotsPerApp = 2;  // one poll held and one connection closing
    static constexpr int kInputExpireSec = 5;
    static constexpr size_t kMaxInputs = 64;
    static constexpr int kOrphanKeepSec = 600;

    // Reaching the venue with a command. Whether it is alive (offline) is
    // judged from records only, never from a held poll.
    enum class Contact { Held, Polling, Gone };
    Contact contact(const string& appId) {
        lock_guard<mutex> lock(mutex_);
        auto it = apps.find(appId);
        if (it == apps.end()) return Contact::Gone;
        if (it->second.held) return Contact::Held;
        return it->second.lastPoll != chrono::steady_clock::time_point{} &&
               clock() - it->second.lastPoll < chrono::seconds(control::kReachableSec)
                   ? Contact::Polling : Contact::Gone;
    }
    bool live(const string& appId) { return contact(appId) != Contact::Gone; }

    // The venue polls fast now: a command was handed over to it within its
    // fast window (Control.h kFastForSec).
    bool pollsFast(const string& appId) {
        lock_guard<mutex> lock(mutex_);
        auto it = apps.find(appId);
        return it != apps.end() && clock() < it->second.fastUntil;
    }

    string agentVersion(const string& appId) {
        lock_guard<mutex> lock(mutex_);
        auto it = apps.find(appId);
        return it == apps.end() ? string() : it->second.agent;
    }

    string newId() { return epoch + "-" + to_string(nextSeq++); }

    // The command as it goes on the wire (docs/PROTOCOL.md): only the fields
    // its action takes, never the caller's body as it came (a dashboard or
    // MCP request may carry anything). "id" is added when it is queued.
    //   restart, update, rollback, list_tools: {action}
    //   reboot: {action, by}     call: {action, tool, args, reply?}
    static Json wireCommand(const string& action, const Json& in) {
        Json w = {{"action", action}};
        if (action == "reboot") {
            w["by"] = jsafe::str(in, "by");
        } else if (action == "call") {
            w["tool"] = jsafe::str(in, "tool");
            w["args"] = jsafe::object(in, "args");
            if (in.is_object() && in.contains("reply") && in["reply"].is_boolean()) w["reply"] = in["reply"];
        }
        return w;
    }

    // Send a command to the app's venue and wait for its result. The one path
    // every command takes: actions outside --allow-commands stop here. Reboot
    // answers only after the venue stopped the app and ran the reboot command,
    // so it waits longer; if even that runs out, its outcome is recorded as an
    // event for the app later (and on the approval it executes, if any).
    Json command(const string& appId, Json cmd, int timeoutSec = 0, const string& approval = "") {
        string action = cmd.is_object() ? jsafe::str(cmd, "action") : "";
        if (!commandAllowed(action)) {
            string group = commandGroupOf(action);
            return Json{{"ok", false},
                        {"error", group.empty() ? "unknown action '" + action + "'"
                                                : commandRefusal(group)}};
        }
        if (timeoutSec <= 0) timeoutSec = action == "reboot" ? rebootWaitSec() : 20;
        if (!live(appId)) return Json{{"ok", false}, {"error", "agent not connected"}};
        auto prom = make_shared<promise<Json>>();
        string id;
        {
            lock_guard<mutex> lock(mutex_);
            Entry e;
            e.id = id = newId();
            e.cmd = wireCommand(action, cmd);
            e.cmd["id"] = id;
            e.action = action;
            e.expires = clock() + chrono::seconds(timeoutSec);
            e.prom = prom;
            e.approval = approval;
            auto& a = apps[appId];
            a.outbox.push_back(std::move(e));
            ++a.wakeGen;
            a.cv.notify_all();
        }
        auto fut = prom->get_future();
        if (fut.wait_for(chrono::seconds(timeoutSec)) == future_status::ready) return fut.get();
        bool kept = false, found = false;
        {
            lock_guard<mutex> lock(mutex_);
            auto& box = apps[appId].outbox;
            for (auto it = box.begin(); it != box.end(); ++it) {
                if (it->id != id) continue;
                found = true;
                if (action == "reboot" && !it->run.empty()) {   // handed over: it may be running
                    it->prom.reset();
                    it->orphan = true;
                    it->expires = clock() + chrono::seconds(kOrphanKeepSec);
                    kept = true;
                } else {
                    box.erase(it);
                }
                break;
            }
        }
        // Answered just as the wait ran out: the value is on its way.
        if (!found && fut.wait_for(chrono::seconds(2)) == future_status::ready) return fut.get();
        if (kept)
            return Json{{"ok", false}, {"error", "agent reply timed out; the outcome of the reboot "
                                                 "is recorded as an event for this app once the "
                                                 "venue answers or comes back"}};
        return Json{{"ok", false}, {"error", "agent reply timed out"}};
    }

    // Live-view input (mouse / key tool calls): queued for the venue, not
    // waited on. A move that follows a not-yet-delivered move of the same
    // kind replaces it, so a fast drag cannot build a backlog.
    Json input(const string& appId, const vector<pair<string, Json>>& calls) {
        if (!commandAllowed("call")) return Json{{"ok", false}, {"error", commandRefusal("call")}};
        if (!live(appId)) return Json{{"ok", false}, {"error", "agent not connected"}};
        lock_guard<mutex> lock(mutex_);
        auto& a = apps[appId];
        auto& box = a.outbox;
        auto now = clock();
        auto isInput = [](const Entry& e) { return !e.prom && !e.orphan; };
        for (auto& [tool, args] : calls) {
            if (tool == "tc_mouse_move" && !box.empty()) {
                Entry& last = box.back();
                if (isInput(last) && last.run.empty() &&
                    jsafe::str(last.cmd, "tool") == "tc_mouse_move" &&
                    jsafe::object(last.cmd, "args").value("button", Json()) ==
                        (args.is_object() ? args.value("button", Json()) : Json())) {
                    last.cmd["args"] = args.is_object() ? args : Json::object();
                    last.expires = now + chrono::seconds(kInputExpireSec);
                    ++a.wakeGen;
                    a.cv.notify_all();
                    continue;
                }
            }
            size_t inputs = count_if(box.begin(), box.end(), isInput);
            if (inputs >= kMaxInputs) {
                // Full: drop the oldest undelivered move, else refuse this one.
                auto it = find_if(box.begin(), box.end(), [&](const Entry& e) {
                    return isInput(e) && e.run.empty() && jsafe::str(e.cmd, "tool") == "tc_mouse_move";
                });
                if (it == box.end()) return Json{{"ok", false}, {"error", "input queue full"}};
                box.erase(it);
            }
            Entry e;
            e.id = newId();
            e.action = "call";
            // The same whitelist as every command (wireCommand).
            e.cmd = wireCommand("call", Json{{"tool", tool}, {"args", args}, {"reply", false}});
            e.cmd["id"] = e.id;
            e.expires = now + chrono::seconds(kInputExpireSec);
            box.push_back(std::move(e));
            ++a.wakeGen;
            a.cv.notify_all();
        }
        return Json{{"ok", true}};
    }

    // What a reboot handed to an earlier run came to, judged when a new run
    // shows up: the machine rebooted if it has been up for less time than has
    // passed since the hand-over. Both are monotonic clocks (the venue's uptime,
    // our steady clock), so a wall-clock step on either side cannot flip it.
    static Json rebootVerdict(const Entry& e, int64_t uptimeSec, chrono::steady_clock::time_point now) {
        if (uptimeSec < 0)
            return Json{{"ok", false}, {"error",
                "the venue's anchorbolt restarted before answering; whether the machine rebooted "
                "is unknown"}};
        auto since = chrono::duration_cast<chrono::seconds>(now - e.handedAt).count();
        if (uptimeSec + 2 < since)
            return Json{{"ok", true}, {"result", {{"message",
                "the machine rebooted (up " + to_string(uptimeSec) + " s; its own answer did not arrive)"}}}};
        return Json{{"ok", false}, {"error",
            "the venue's anchorbolt restarted, but the machine did not reboot (up " +
            to_string(uptimeSec) + " s)"}};
    }

    // One venue request (control poll or live frame): settle its acks and
    // results, answer commands handed to an earlier run, and return the
    // commands for this run. uptimeSec = the venue machine's uptime (-1 = not
    // sent); agent = its AnchorBolt version (the control request's
    // "version"; "" = not sent); closing = the venue's last request before it
    // exits (nothing is handed to it). ticket: set for a control request, which
    // ends the app's held poll and may be held itself (hold). A live frame
    // from another run also supersedes the newest ticket.
    Json poll(const string& appId, const string& run, int64_t uptimeSec, const string& agent,
              const vector<string>& acks, const Json& results, bool closing, Ticket* ticket = nullptr) {
        Answers answers;
        vector<Late> late;
        Json cmds;
        {
            lock_guard<mutex> lock(mutex_);
            auto& a = apps[appId];
            if (ticket || (!run.empty() && a.arrival > 0 && run != a.arrivalRun)) {
                ++a.arrival;
                a.arrivalRun = run;
                if (a.held) {   // its slot is free once its connection has ended
                    a.held = false;
                    a.cv.notify_all();
                }
            }
            if (ticket) *ticket = {a.arrival, a.wakeGen, run};
            cmds = collect(appId, a, run, uptimeSec, agent, acks, results, closing, answers, late);
        }
        finish(answers, late);
        return cmds;
    }

private:
    optional<chrono::steady_clock::time_point> limitWarnedAt_;   // once an hour at most
    using Answers = vector<pair<shared_ptr<promise<Json>>, Json>>;
    void releaseSlot(AppCtl& a) {
        --a.slots;
        --heldPolls;
    }
    Json collect(const string& appId, AppCtl& a, const string& run, int64_t uptimeSec,
                 const string& agent, const vector<string>& acks, const Json& results,
                 bool closing, Answers& answers, vector<Late>& late, uint64_t takenBy = 0) {
        Json cmds = Json::array();
        auto now = clock();
        a.lastPoll = now;
        if (!agent.empty()) a.agent = agent;
        if (!run.empty()) a.run = run;
        auto& box = a.outbox;
        for (auto it = box.begin(); it != box.end();) {
            Entry& e = *it;
            bool drop = false;
            if (now > e.expires && !e.prom) {
                if (e.orphan)
                    logWarning("anchorbolt") << "'" << appId << "': no outcome of the reboot "
                                             << e.id << " within " << kOrphanKeepSec / 60 << " min";
                drop = true;
            }
            // Handed to another run and still unanswered: never resent.
            else if (!run.empty() && !e.run.empty() && e.run != run) {
                Json r = e.action == "reboot"
                    ? rebootVerdict(e, uptimeSec, now)
                    : Json{{"ok", false}, {"error", "the venue's anchorbolt restarted before "
                                                    "answering; the command was not sent again"}};
                if (e.prom) answers.emplace_back(e.prom, r);
                else if (e.orphan) late.push_back({appId, e.approval, r});
                drop = true;
            }
            if (drop) it = box.erase(it);
            else ++it;
        }
        if (results.is_array()) {
            for (auto& r : results) {
                if (!r.is_object()) continue;
                string id = jsafe::str(r, "id");
                for (auto it = box.begin(); it != box.end(); ++it) {
                    if (it->id != id) continue;
                    Json m = r;
                    m.erase("id");
                    if (it->prom) answers.emplace_back(it->prom, m);
                    else if (it->orphan) late.push_back({appId, it->approval, m});
                    box.erase(it);
                    break;
                }
            }
        }
        for (auto& id : acks) {
            for (auto it = box.begin(); it != box.end(); ++it) {
                if (it->id != id) continue;
                if (it->prom || it->orphan) it->acked = true;
                else box.erase(it);   // input: nothing more to wait for
                break;
            }
        }
        for (auto& e : box) {
            if ((int)cmds.size() >= control::kMaxCmdsPerReply) break;
            if (e.acked || run.empty() || closing) continue;
            if (!e.run.empty() && e.run != run) continue;
            if (e.run.empty()) {
                e.run = run;
                e.handedAt = now;
                e.takenBy = takenBy;
            } else {
                e.takenBy = 0;   // a resend: this run has it, or gets it now
            }
            cmds.push_back(e.cmd);
        }
        if (!cmds.empty()) a.fastUntil = now + chrono::seconds(control::kFastForSec);
        return cmds;
    }
    void finish(Answers& answers, vector<Late>& late) {
        for (auto& [p, r] : answers) {
            try { p->set_value(r); } catch (...) {}
        }
        for (auto& l : late) recordLate(l);
    }

public:
    // A reboot's outcome after its caller stopped waiting: server log, an
    // event for the app, and the approval's result when it came through one.
    void recordLate(const Late& l) {
        auto [ok, text] = lateCommandSummary(l.reply);
        logNotice("anchorbolt") << "'" << l.app << "' " << text;
        if (!dataDir.empty()) serveEvent(dataDir, l.app, ok ? "up" : "alert", text);
        if (l.approval.empty()) return;
        lock_guard<mutex> lock(g_approvalsMutex);
        auto it = g_approvals.find(l.approval);
        if (it == g_approvals.end()) return;
        setApprovalResult(it->second, mcpFromCommand(l.reply, "reboot failed"));
        if (!dataDir.empty()) flushApprovals(dataDir);
    }
};

extern AgentChannel g_agents;

// Used by the routes; defined in Serve.cpp and its parts.
bool moveAhead(chrono::steady_clock::time_point& until, chrono::steady_clock::time_point now, int seconds);
void markWatched(const string& id, bool wake = true);
shared_ptr<LogIngest> logIngestFor(const string& id);
fs::path appContentDir(const fs::path& dataDir, const string& id);
vector<fs::path> dailyFiles(const fs::path& dataDir, const string& app, const string& prefix);
fs::path sinksPath(const fs::path& dataDir);
int loadServeSinks(const fs::path& dataDir);
void loadLogPos(const fs::path& appDir, const string& id, LogIngest& ing);
void copyLogCap(AppState& st, const LogIngest& ing, const string& date);
void seedLogCaps(const fs::path& dataDir);
Json logCapJson(const AppState& st, chrono::system_clock::time_point now);
string logDayEndText(int64_t now);
void finishLogDay(const fs::path& appDir, const string& id, LogIngest& ing, const string& date);
void pruneLogCap(const fs::path& appDir);
void appendLogRing(AppState& st, const vector<Json>& rows);
string logRowText(const Json& row);
// Deleting today's stored log of one app: the answer, also of the preview.
struct LogClear {
    int status = 200;      // 200 | 404 (unknown app) | 409 (day is not today) | 500
    string error;
    string day;            // this server's date
    bool cleared = false;  // false: no stored lines today, nothing changed
    uint64_t bytes = 0, lines = 0;
};
LogClear todaysLog(const fs::path& dataDir, const string& id);
LogClear clearTodaysLog(const fs::path& dataDir, const string& id, const string& day, const string& by);
Json logClearResult(const LogClear& result);
void preloadAppLogs(const fs::path& dataDir, const string& id, AppState& st);
int64_t nowUnixMs();
string localStampMs(int64_t ms, const char* fmt);
string dayZoneText(const string& day);
string dumpSafeRow(const Json& j);
IngestReply ingestRecords(const fs::path& dataDir, const string& id, const string& spool,
                          uint64_t from, int64_t sentAtMs, vector<InRecord>& recs,
                          const recgaps::Ranges& gone, uint64_t highestSeq);
void flushAppRegistry(const fs::path& dataDir);
Json allowedGroupsJson();
string cleanDescription(const string& in, string& out);
hours::State appHours(const string& id, const Json& all, chrono::system_clock::time_point now);
fs::path tenantPath(const fs::path& dataDir);
Json loadTenant(const fs::path& dataDir);
Json dashboardCommandReply(const Json& r);
void serveMessageSummary(const fs::path& dataDir, const string& id, const msglimit::Summary& sum);
// Who shares one reader's places (PastDays.h): an operator; "" for a share link.
string readerOf(const token::Operator& op);
bool opSeesApp(const optional<token::Operator>& op, const string& dataDir,
               const string& appId, bool* unreadable = nullptr);
string fmtTimePoint(chrono::system_clock::time_point t, const char* fmt);
string dumpSafeS(const Json& j);
Json mcpError(const string& msg);
extern const char* const kNoScreenshotsMsg;
bool sendsNoImages(const AppState& st);
bool appSendsNoImages(const string& id);
bool decideApproval(const fs::path& dataDir, const string& id, bool approve,
                    const string& by, string* err);
Json approvalJson(const string& id, const Approval& a);
Json approvalJsonForDecider(const string& id, const Approval& a);
Json fleetToolsList();
bool fleetToolKnown(const string& name);
string fleetInstructions();
Json fleetToolCall(const fs::path& dataDir, const string& name, const Json& args,
                   int rank, const optional<token::Operator>& op);
const dashboard::File* dashboardPage(const string& name);
// CSS, JS and icon assets by their hashed URL path.
const dashboard::File* dashboardAsset(const string& path);
void replyDashboardFile(httplib::Response& res, const dashboard::File& f);

// The routes (ServeRoutes.cpp).
void mountRoutes(httplib::Server& svr, httpauth::RouteRecorder& routes,
                 const ServeOptions& opt, const fs::path& dataDir,
                 shared_ptr<oidc::Client> oidcClient = {},
                 const atomic<bool>* precheck = nullptr,
                 shared_ptr<e2estate::Store> e2eState = {});


// Defined in ServeNotify.cpp.
void serveNotify(const fs::path& dataDir, const string& app,
                 const string& event, const string& msg);

// Startup registry checks and their CLI error, without listening or writing.
int checkServeDataDir(const fs::path& dataDir);
// Create config/, state/ and apps/ under operators.lock, then check again.
int prepareServeDataDir(const fs::path& dataDir);

// Defined in ServeStorage.cpp.
fs::path approvalsPath(const fs::path& dataDir);
fs::path decisionsDir(const fs::path& dataDir);
shared_ptr<RecIngest> recIngestFor(const string& id);
string spoolTag(const string& spool);
void loadRecPos(const fs::path& appDir, const string& id, RecIngest& ing);
bool saveRecPos(const fs::path& appDir, RecIngest& ing, PosSync sync);
string withUtcOffset(const string& stamp);

// Defined in ServeRecordIngest.cpp.
int64_t messageSteadyMs(chrono::steady_clock::time_point now);
void logGoneSeqs(const string& id, RecIngest& ing, int64_t steadyMs, bool flush = false);
pair<string, string> takeLateSummary(AppState& st, chrono::steady_clock::time_point now);

// Defined in ServeRegistry.cpp.
Json loadStoredObject(const fs::path& path, int nesting, const string& warning);
fs::path appsRegistryPath(const fs::path& dataDir);
void loadAppRegistry(const fs::path& dataDir, int offlineAfterSec);
void loadKnownAgents(const fs::path& dataDir);

// Defined in ServeRetention.cpp.
bool retentionDaysDiffer(const limits::Retention& r);
string retentionDaysText(const limits::Retention& r);
void pruneData(const fs::path& dataDir, const limits::Retention& retention);

// Defined in ServeResults.cpp.
Json mcpJson(const Json& j);
Json mcpFromRelay(const Json& r, const string& failMsg);

// Defined in ServeApprovals.cpp.
void loadApprovals(const fs::path& dataDir);
void refuseApprovals(const fs::path& dataDir);
void pruneApprovals(const fs::path& dataDir, int keepDays);
Json enqueueApproval(const fs::path& dataDir, Approval a);

// Defined in ServeRegistry.cpp.
vector<string> parseRefusedGroups(const Json& value);
string venueRefuses(const string& appId, const string& group);

// Defined in ServeAgentChannel.cpp.
extern const vector<CommandGroup> kCommandGroups;
bool setAllowedCommands(const string& list, string& err);
bool groupAllowed(const string& group);
string allowedGroupsText();

// Defined in ServeResults.cpp.
Json mcpText(const string& s);
Json mcpImage(const vector<unsigned char>& jpg, const Json& meta);

// Defined in ServeMetadata.cpp.
int64_t steadySec(chrono::steady_clock::time_point t);
} // namespace serveimpl
