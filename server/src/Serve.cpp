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
//   GET  /                     thumbnail-wall dashboard (polls /api/apps)
//   GET  /api/apps             all known apps + latest health + freshness
//   GET  /api/thumb/<id>       latest JPEG
// Storage is DB-free: JSONL per day for heartbeats, timestamp-named JPEGs.
// =============================================================================

#include "Serve.h"
#include "OAuth.h"
#include "Token.h"
#include "common/Control.h"

#include <TrussC.h>
#include <impl/httplib.h>

#include <functional>
#include <future>

#include <algorithm>
#include <atomic>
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
#include <set>
#include <sstream>
#include <mutex>
#include <optional>
#include <random>
#include <thread>
#include <type_traits>

#ifndef _WIN32
#include <arpa/inet.h>
#include <sys/stat.h>
#endif

#include "common/DataDir.h"
#include "common/Sink.h"
#include "common/JsonSafe.h"
#include "common/FileUtil.h"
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

namespace {

// HTTP worker threads: a fixed default sized for a small box instead of
// httplib's hardware_concurrency()-based one. Under load the pool grows to
// kThreadGrowth times this (a dashboard command waits up to 20 s on a worker,
// a keep-alive connection holds one for up to 2 s idle), plus one per live
// stream (kMaxLiveStreams, each holds a worker while open), so streams never
// take the workers other requests had; the extra threads exit once idle.
constexpr int kDefaultThreads = 8;
constexpr int kThreadGrowth = 4;
constexpr int kMaxThreads = 256;

struct ServeOptions {
    int    port     = 54722;  // "truss" typed on the QWERTY number row
    string dataDir  = "anchorbolt-data";
    int    keepDays = 90;     // server-side retention (0 = keep forever);
                              // independent of any app's local --log-keep
    bool   autoApprove = false;  // execute mutating /mcp calls directly (no queue)
    int    approvalTtlSec = 900; // pending approvals expire after this
    int    offlineAfterSec = 60;  // venue silence before offline (event + red dot)
    int    notifyWithinSec = 600; // events older than this when they arrive are
                                  // stored only (one summary per resend burst)
    string bindAddr;          // IPv4 address to listen on; empty = all interfaces
    bool   requireAuth = false; // never fall back to the open dashboard
    string publicUrl;         // --public-url: our own address (OAuth); empty = per request
    optional<string> allowCommands;  // --allow-commands: command groups sent to
                                     // venues (unset = all of them)
    int    threads = kDefaultThreads;  // HTTP worker threads kept running
    int    liveMaxWidth = control::kLiveDefaultMaxWidth;  // live view frame width cap (px)
    bool   liveMaxWidthSet = false;  // ...given with --live-max-width (detail keeps it)
    int    liveIdleMinutes = 5;      // --live-idle-minutes: a viewer without input stops counting
    bool   remoteDesktopLinks = true;  // --remote-desktop-links on|off
};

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
};

struct AppState {
    Json     health;                                // newest heartbeat payload (by record time)
    int64_t  healthMs = 0;                          // its record time (unix ms)
    // The newest heartbeat's plaintext header fields (the server reads these,
    // never the health body): the app answers its health check, and the
    // venue sends images (false = --no-screenshots). Persisted with health.
    bool     responding = true;
    bool     screenshots = true;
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
    bool     notifiedOffline = false;               // offline state (red dot; may be quiet)
    bool     offlineQuiet = false;                  // this offline followed a clean stop
    int64_t  lastStopUnix = 0;                      // last clean 'stop' event; persisted
    vector<unsigned char> thumb;                    // newest JPEG (by record time)
    int64_t  thumbMs = 0;                           // its record time (unix ms)
    uint64_t thumbSeq = 0;                          // bumped per change (cache busting)
    map<string, ImageSlot> images;                  // custom statusImage uploads
    deque<LogLine> logs;                            // ring buffer, newest last
    uint64_t nextLogSeq = 1;
    bool preloaded = false;                         // disk log tail loaded this session
    deque<LogLine> alerts;                          // app-raised operator alerts
    uint64_t nextAlertSeq = 1;
    int unackedAlerts = 0;                          // wall badge; Clear resets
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
// long as it is open, so the server takes at most this many at once (the
// worker pool grows by as many, see new_task_queue); more get 503 and the
// dashboard polls instead. A stream ends after kLiveStreamIdleSec without a
// new frame and after kLiveStreamMaxSec in any case (the dashboard reopens
// it), and as soon as its browser may no longer watch (kLiveStreamCheckSec).
constexpr int kMaxLiveStreams = 32;
constexpr int kLiveStreamIdleSec = 15;
constexpr int kLiveStreamMaxSec = 600;
// The least role that may watch live (viewer=1 operator=2 admin=3): live comes
// with control, so it is for operators and up, not viewers or share links.
constexpr int kLiveMinRank = 2;
constexpr int kLiveStreamCheckSec = 2;   // an open stream re-checks who may watch
atomic<int> g_liveStreams{0};
// Notified (with g_appsMutex) when a live frame arrives; streams wait on it.
condition_variable g_liveCv;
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


constexpr size_t kLogRingSize = 500;

// Ingest limits per app (network input from venues). Thumbnails and status
// images are small JPEGs; the HTTP payload cap leaves room for the largest
// log batch an agent sends (256 KB of file text, JSON-escaped).
constexpr size_t kMaxImageBytes = 4 * 1024 * 1024;
constexpr size_t kMaxImagesPerApp = 32;
constexpr size_t kMaxPayloadBytes = 16 * 1024 * 1024;

map<string, AppState> g_apps;
mutex g_appsMutex;

void markWatched(const string& id) {
    lock_guard<mutex> lock(g_appsMutex);
    auto it = g_apps.find(id);
    if (it != g_apps.end())
        it->second.watchedUntil = chrono::steady_clock::now() + chrono::seconds(kWatchedSec);
}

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
};
map<string, shared_ptr<LogIngest>> g_logIngest;
mutex g_logIngestMutex;

shared_ptr<LogIngest> logIngestFor(const string& id) {
    lock_guard<mutex> lock(g_logIngestMutex);
    auto& p = g_logIngest[id];
    if (!p) p = make_shared<LogIngest>();
    return p;
}

// ---- approval queue -------------------------------------------------------
// Mutating fleet-/mcp/ calls (restart_app, mutating app_call) do not execute
// directly: they enqueue here and run only once a human approves — on the
// dashboard or via `anchorbolt-server approvals` on the server machine. The /mcp
// surface deliberately has NO approve tool, so an AI cannot approve its own
// request. `serve --auto-approve` restores the old direct-execution behavior.
struct Approval {
    string  app;
    string  action;          // "restart" | "reboot" | "call"
    string  tool;            // for "call"
    Json    args;            // for "call"
    string  requestedBy;     // operator name ("open" when no operators exist)
    int64_t created = 0;     // unix seconds
    int64_t expires = 0;     // unix seconds; past this a pending entry expires
    string  status = "pending";  // pending | approved | denied | expired
    string  decidedBy;
    Json    result;          // MCP-shaped execution result (set on approval)
    string  requestedVia;    // the AI client asking for them (OAuth), else empty
    string requester() const { return token::displayName(requestedBy, requestedVia); }
};
map<string, Approval> g_approvals;   // id ("ap-xxxxxx") -> entry
mutex g_approvalsMutex;
bool g_autoApprove = false;
int  g_approvalTtlSec = 900;

// ---- data-dir layout (v0.8.1) ---------------------------------------------
// config/ = human-set (kept on cleanup), state/ = machine-made (safe to wipe),
// apps/<id>/ = per-app content (logs/screenshots; delete per client). A dir
// without config/ is the legacy flat layout: serve migrates it at startup
// (migrateDataDir); these helpers keep addressing the legacy spots until then
// so the `approvals` CLI works against an un-migrated dir too.
bool newLayout(const fs::path& dataDir) { return fs::exists(dataDir / "config"); }

fs::path appContentDir(const fs::path& dataDir, const string& id) {
    return newLayout(dataDir) ? dataDir / "apps" / id : dataDir / id;
}

// Newest-first list of an app's daily JSONL days with the given prefix, as
// `<prefix>YYYY-MM-DD.jsonl` paths. A day stored compressed
// (`.jsonl.lz4`, see retention) is listed under its plain name too; read a
// day with lz4file::readDay(), never by opening the path directly.
vector<fs::path> dailyFiles(const fs::path& dataDir, const string& app, const string& prefix) {
    set<fs::path> days;
    error_code ec;
    for (auto& e : fs::directory_iterator(appContentDir(dataDir, app), ec)) {
        string n = e.path().filename().string();
        if (n.rfind(prefix, 0) != 0) continue;
        if (n.size() > 10 && n.compare(n.size() - 10, 10, ".jsonl.lz4") == 0) n.resize(n.size() - 4);
        else if (n.size() <= 6 || n.compare(n.size() - 6, 6, ".jsonl") != 0) continue;
        days.insert(e.path().parent_path() / n);
    }
    return vector<fs::path>(days.rbegin(), days.rend());
}

fs::path approvalsPath(const fs::path& dataDir) {
    return newLayout(dataDir) ? dataDir / "state" / "approvals.json"
                              : dataDir / "approvals.json";
}

fs::path decisionsDir(const fs::path& dataDir) {
    return newLayout(dataDir) ? dataDir / "state" / "approval-decisions"
                              : dataDir / "approval-decisions";
}

// ---- serve-side notify (sinks) --------------------------------------------
// Same engine as the app-side `sinks` config, configured fleet-wide in ONE
// place: <dataDir>/sinks.json (settings "Notify" tab edits it). Each sink can
// scope to groups / "app:<id>" — an app:<id>-only sink behaves like the same
// sink configured on that app. Events: everything apps push (restart/up/
// down/update/stop/alert) plus serve-only approval / offline / online.
shared_ptr<Notifier> g_serveNotifier;
mutex g_serveNotifierMutex;

fs::path sinksPath(const fs::path& dataDir) {
    return newLayout(dataDir) ? dataDir / "config" / "notify.json"
                              : dataDir / "sinks.json";
}

// (Re)build the notifier from sinks.json. Returns how many sinks are armed.
int loadServeSinks(const fs::path& dataDir) {
    Json arr = Json::array();
    {
        ifstream in(sinksPath(dataDir));
        if (in) {
            try {
                Json j = Json::parse(in);
                if (j.is_array()) arr = j;
                else if (j.is_object() && j["sinks"].is_array()) arr = j["sinks"];
            } catch (...) {
                logWarning("anchorbolt") << "sinks.json is not valid JSON; notify disabled";
            }
        }
    }
    auto cfgs = parseSinks(arr, dataDir);
    // uptime-kuma needs one monitor per app: allow it only when scoped to
    // exactly one app (then it beats while THAT app's heartbeats are fresh —
    // parity with an app-side sink). Broader scopes have no sound "healthy" semantics here.
    for (auto it = cfgs.begin(); it != cfgs.end();) {
        if (it->heartbeat &&
            !(it->scope.size() == 1 && it->scope[0].rfind("app:", 0) == 0)) {
            logWarning("anchorbolt") << "sink '" << it->name
                << "' skipped: uptime-kuma on the server needs scope [\"app:<id>\"]";
            it = cfgs.erase(it);
        } else {
            ++it;
        }
    }
    int armed = (int)cfgs.size();
    shared_ptr<Notifier> fresh =
        cfgs.empty() ? nullptr : make_shared<Notifier>(std::move(cfgs), "fleet");
    shared_ptr<Notifier> old;
    {
        lock_guard<mutex> lock(g_serveNotifierMutex);
        old = std::exchange(g_serveNotifier, fresh);
    }
    if (old) old->flushAndStop();
    return armed;
}

// Fire a fleet-level event into the sinks (no-op when none configured).
void serveNotify(const fs::path& dataDir, const string& app,
                 const string& event, const string& msg) {
    shared_ptr<Notifier> n;
    {
        lock_guard<mutex> lock(g_serveNotifierMutex);
        n = g_serveNotifier;
    }
    if (n) n->notify(event, msg, app, token::groupOf(dataDir.string(), app));
}

// Persist the queue (caller holds g_approvalsMutex). Decided entries are kept
// so `get_approval` / the CLI can report the outcome; pruneData ages the file's
// entries out with everything else by created date.
void flushApprovals(const fs::path& dataDir) {
    Json all = Json::object();
    for (auto& [id, a] : g_approvals) {
        Json e = {{"app", a.app},       {"action", a.action},
                  {"requestedBy", a.requestedBy},
                  {"created", a.created}, {"expires", a.expires},
                  {"status", a.status}};
        if (!a.requestedVia.empty()) e["requestedVia"] = a.requestedVia;
        if (!a.tool.empty()) e["tool"] = a.tool;
        if (!a.args.is_null() && !a.args.empty()) e["args"] = a.args;
        if (!a.decidedBy.empty()) e["decidedBy"] = a.decidedBy;
        if (!a.result.is_null()) e["result"] = a.result;
        all[id] = e;
    }
    ofstream out(approvalsPath(dataDir));
    out << all.dump(2) << "\n";
}

void loadApprovals(const fs::path& dataDir) {
    ifstream in(approvalsPath(dataDir));
    if (!in) return;
    Json all;
    try { all = Json::parse(in); } catch (...) { return; }
    if (!all.is_object()) return;
    lock_guard<mutex> lock(g_approvalsMutex);
    for (auto& [id, e] : all.items()) {
        if (!e.is_object()) continue;
        Approval a;
        a.app         = e.value("app", "");
        a.action      = e.value("action", "");
        a.tool        = e.value("tool", "");
        a.args        = e.value("args", Json::object());
        a.requestedBy = e.value("requestedBy", "");
        a.requestedVia = e.value("requestedVia", "");
        a.created     = e.value("created", (int64_t)0);
        a.expires     = e.value("expires", (int64_t)0);
        a.status      = e.value("status", "pending");
        a.decidedBy   = e.value("decidedBy", "");
        if (e.contains("result")) a.result = e["result"];
        g_approvals[id] = std::move(a);
    }
}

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
// generation ("pos"). On first use of an app after a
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
//   a log batch without lines. A new spool is checkpointed, with the folder
//   fsynced, before its first row is written, so rows read back always belong
//   to the spool of the copy they are read against.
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
const vector<string> kRecDayPrefixes = {"heartbeat-", "alert-"};
const vector<string> kLogDayPrefixes = {"log-"};

size_t dailyPrefixLen(const string& n);

enum class PosSync { None, File, Dir };   // Dir: also fsync the app folder

bool saveLogPos(const fs::path& appDir, LogIngest& ing, PosSync sync);

// The plain daily files (YYYY-MM-DD.jsonl) starting with one of `prefixes`,
// name -> size. `ok` is cleared when the folder or a file size cannot be read
// (the map then misses those files).
map<string, uint64_t> plainDaySizes(const fs::path& appDir, const vector<string>& prefixes, bool& ok) {
    map<string, uint64_t> out;
    error_code ec;
    fs::directory_iterator it(appDir, ec), end;
    if (ec) {
        if (ec != errc::no_such_file_or_directory) ok = false;
        return out;
    }
    for (; it != end; it.increment(ec)) {
        if (ec) break;
        string n = it->path().filename().string();
        size_t ps = dailyPrefixLen(n);
        if (ps == 0 || n.size() != ps + 16) continue;   // plain only
        if (find(prefixes.begin(), prefixes.end(), n.substr(0, ps)) == prefixes.end()) continue;
        error_code e2;
        uint64_t sz = it->file_size(e2);
        if (e2) ok = false;
        else out[n] = sz;
    }
    if (ec) ok = false;
    return out;
}

Json sizesJson(const map<string, uint64_t>& sizes) {
    Json j = Json::object();
    for (auto& [n, sz] : sizes) j[n] = sz;
    return j;
}

// The copy to recover from: one without a generation (from an older serve,
// see above) if there is one, else the readable copy with the higher
// generation; null if neither is readable. `found` tells whether either file
// exists.
Json loadPosCopies(const fs::path& appDir, const string& name, bool& found) {
    Json best, legacy;
    int64_t bestGen = -1;
    for (const string& f : {name + ".checkpoint.json", name + ".json"}) {
        ifstream in(appDir / f);
        if (!in) continue;
        found = true;
        Json j = Json::parse(in, nullptr, false);
        if (!j.is_object()) continue;
        if (!j.contains("gen")) { legacy = std::move(j); continue; }
        int64_t g = jsafe::i64(j, "gen");
        if (g > bestGen) { best = std::move(j); bestGen = g; }
    }
    return legacy.is_object() ? legacy : best;
}

// Write both copies (the checkpoint only with sync, or when one is owed). `j`
// holds the positions; the generation and the sizes are added here. Caller
// holds the ingest lock.
bool savePosCopies(const fs::path& appDir, const string& name, Json j, PosFiles& pf, PosSync sync) {
    if (pf.owed) sync = PosSync::Dir;
    j["gen"] = ++pf.gen;
    j["sizes"] = sizesJson(pf.sizes);
    // The record spool id is venue-controlled (an image record's header can
    // carry invalid UTF-8): replace, never throw.
    string data = j.dump(-1, ' ', false, Json::error_handler_t::replace) + "\n";
    bool ok = true;
    if (sync != PosSync::None) {
        ok = fileutil::writeAtomic(appDir / (name + ".checkpoint.json"), data);
        if (ok && sync == PosSync::Dir) ok = fileutil::syncPath(appDir, true);
        if (ok) pf.sinceCheckpoint = 0;
        pf.owed = !ok;
    }
    if (!fileutil::writeAtomic(appDir / (name + ".json"), data, false)) ok = false;
    pf.any = true;
    return ok;
}

// Read back the rows appended to the plain daily files past the sizes in
// `known` (a copy's "sizes"; a file it does not list, or lists bigger than it
// is now, was created after it and is read whole). Each line goes to `row`
// in order: the parsed row, or nullptr for a line that does not parse; a
// nullptr also starts each file. A torn last line (a power loss mid-append,
// never acknowledged) is cut off; files read back are fsynced. Returns the
// sizes covered now. A file that cannot be read in full keeps the size it
// had in `known` (it is read again next time) and clears `complete`, as does
// a folder that cannot be listed. `known` not an object (a copy from an older
// serve): nothing is read.
map<string, uint64_t> readBackRows(const fs::path& appDir, const vector<string>& prefixes,
                                   const Json& known, const function<void(const Json*)>& row,
                                   bool& complete) {
    bool listed = true;
    map<string, uint64_t> cur = plainDaySizes(appDir, prefixes, listed);
    if (!listed) {
        complete = false;
        logWarning("anchorbolt") << "cannot list the day files in " << appDir.string();
        if (known.is_object())   // keep what the copy covers for the files missed
            for (auto& [n, v] : known.items())
                if (v.is_number_unsigned() && !cur.count(n)) cur[n] = v.get<uint64_t>();
    }
    if (!known.is_object()) return cur;
    for (auto& [name, size] : cur) {
        uint64_t from = 0;
        auto k = known.find(name);
        if (k != known.end() && k->is_number_unsigned()) from = k->get<uint64_t>();
        if (from > size) from = 0;
        if (from == size) continue;
        fs::path p = appDir / name;
        string buf;
        bool readOk = false;
        {
            ifstream in(p, ios::binary);
            if (in) {
                in.seekg((streamoff)from);
                buf.resize((size_t)(size - from));
                in.read(buf.data(), (streamsize)buf.size());
                readOk = in.gcount() == (streamsize)buf.size();
            }
        }
        if (!readOk) {
            logWarning("anchorbolt") << "cannot read " << p.string()
                                     << " back; its rows are read again on the next start";
            complete = false;
            size = from;
            continue;
        }
        size_t nl = buf.rfind('\n');
        size_t keep = nl == string::npos ? 0 : nl + 1;
        if (keep < buf.size()) {
            error_code ec;
            fs::resize_file(p, from + keep, ec);
            logWarning("anchorbolt") << "cut " << buf.size() - keep << " byte(s) of a torn last line off "
                                     << p.string();
            if (ec) complete = false;
            size = from + keep;
        }
        row(nullptr);
        size_t a = 0;
        while (a < keep) {
            size_t b = buf.find('\n', a);
            Json j = Json::parse(buf.begin() + (ptrdiff_t)a, buf.begin() + (ptrdiff_t)b, nullptr, false);
            row(j.is_object() ? &j : nullptr);
            a = b + 1;
        }
        if (!fileutil::syncPath(p)) {
            logWarning("anchorbolt") << "could not fsync " << p.string();
            complete = false;
        }
    }
    return cur;
}

// The stored log chain position (see LogIngest). Caller holds ing.m.
void loadLogPos(const fs::path& appDir, const string& id, LogIngest& ing) {
    if (ing.loaded) return;
    bool found = false;
    Json j = loadPosCopies(appDir, "logpos", found);
    PosFiles files;
    files.any = found;
    map<string, pair<string, int64_t>> pos;
    if (!j.is_object()) {
        if (found)
            logWarning("anchorbolt") << "log position file " << (appDir / "logpos.json").string()
                                     << " is unreadable; the next batch from '" << id
                                     << "' restarts the chain";
        bool ok = true;
        files.sizes = plainDaySizes(appDir, kLogDayPrefixes, ok);
        ing.files = std::move(files);
        ing.loaded = true;
        return;
    }
    files.gen = (uint64_t)max<int64_t>(0, jsafe::i64(j, "gen"));
    for (const char* src : {"app", "sup"}) {
        const Json& s = jsafe::object(j, src);
        string f = jsafe::str(s, "file");
        if (!f.empty()) pos[src] = {f, jsafe::i64(s, "end")};
    }
    // The newest batch marker per source past the copy, taken only when all
    // the batch's lines are there before it (consecutive parseable rows of
    // that source). The later of two rows with the same generation wins (a
    // leftover of an append whose cut-back failed, then the real one).
    const Json known = j.contains("sizes") ? j["sizes"] : Json();
    map<string, pair<uint64_t, pair<string, int64_t>>> newer;   // src -> (gen, pos)
    uint64_t top = files.gen;
    string runSrc;
    int64_t run = 0;
    bool complete = true;
    files.sizes = readBackRows(appDir, kLogDayPrefixes, known, [&](const Json* r) {
        if (!r) { run = 0; runSrc.clear(); return; }
        string src = jsafe::str(*r, "src", "app");
        if (src != runSrc) { run = 0; runSrc = src; }
        ++run;
        const Json& p = jsafe::object(*r, "pos");
        string f = jsafe::str(p, "file");
        uint64_t n = (uint64_t)max<int64_t>(0, jsafe::i64(p, "n"));
        int64_t lines = jsafe::i64(p, "lines");
        if (f.empty() || n <= files.gen || (src != "app" && src != "sup")) return;
        if (lines < 1 || run < lines) {
            logWarning("anchorbolt") << "'" << id << "': a stored log batch ending at " << f << " @ "
                                     << jsafe::i64(p, "end") << " misses lines; its position is not used";
            return;
        }
        auto it = newer.find(src);
        if (it == newer.end() || n >= it->second.first) newer[src] = {n, {f, jsafe::i64(p, "end")}};
        top = max(top, n);
    }, complete);
    for (auto& [src, np] : newer) {
        logNotice("anchorbolt") << "'" << id << "': " << src << " log position recovered from the stored lines ("
                                << np.second.first << " @ " << np.second.second << ")";
        pos[src] = np.second;
    }
    files.gen = top;
    bool changed = !known.is_object() || known != sizesJson(files.sizes);
    ing.pos = std::move(pos);
    ing.files = std::move(files);
    ing.loaded = true;
    if (complete && changed && !saveLogPos(appDir, ing, PosSync::File))
        logWarning("anchorbolt") << "could not write " << (appDir / "logpos.checkpoint.json").string();
}

bool saveLogPos(const fs::path& appDir, LogIngest& ing, PosSync sync) {
    Json j = Json::object();
    for (auto& [src, p] : ing.pos) j[src] = {{"file", p.first}, {"end", p.second}};
    return savePosCopies(appDir, "logpos", j, ing.files, sync);
}

// After a serve restart the in-memory log ring is empty, but the agent keeps its
// own cursor and won't re-ship history — so the detail panel would show nothing
// until fresh lines arrive. On an app's first contact this session, seed the ring
// from the tail of its most recent on-disk log-YYYY-MM-DD.jsonl. Done per-app on
// contact (not for every dir at boot) so long-gone apps aren't resurrected.
// Caller holds g_appsMutex.
void preloadAppLogs(const fs::path& dataDir, const string& id, AppState& st) {
    if (st.preloaded) return;
    st.preloaded = true;
    auto days = dailyFiles(dataDir, id, "log-");
    if (days.empty()) return;
    istringstream in(lz4file::readDay(days[0]));
    deque<string> tail;
    string ln;
    while (getline(in, ln)) {
        if (ln.empty()) continue;
        tail.push_back(std::move(ln));
        if (tail.size() > kLogRingSize) tail.pop_front();
    }
    for (auto& line : tail) {
        try {
            Json j = Json::parse(line);
            st.logs.push_back(LogLine{st.nextLogSeq++, j.value("at", ""),
                                      j.value("src", "app"), j.value("text", "")});
        } catch (...) {}
    }
}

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

struct RecIngest {
    mutex m;
    bool loaded = false;               // recpos.json read this session
    bool writeFailing = false;         // last write failed (logged once)
    string spool;                      // the venue spool these seqs belong to
    records::RangeSet have;            // seqs stored (or refused for good)
    PosFiles files;
};
map<string, shared_ptr<RecIngest>> g_recIngest;
mutex g_recIngestMutex;

shared_ptr<RecIngest> recIngestFor(const string& id) {
    lock_guard<mutex> lock(g_recIngestMutex);
    auto& p = g_recIngest[id];
    if (!p) p = make_shared<RecIngest>();
    return p;
}

// The spool a record row belongs to, as stored on the row ("sp"): 8 hex
// digits of FNV-1a. Read-back counts a row only for the spool of the copy.
string spoolTag(const string& spool) {
    uint32_t h = 2166136261u;
    for (unsigned char c : spool) { h ^= c; h *= 16777619u; }
    char buf[9];
    snprintf(buf, sizeof(buf), "%08x", h);
    return buf;
}

bool saveRecPos(const fs::path& appDir, RecIngest& ing, PosSync sync);

// Caller holds ing.m.
void loadRecPos(const fs::path& appDir, const string& id, RecIngest& ing) {
    if (ing.loaded) return;
    bool found = false;
    Json j = loadPosCopies(appDir, "recpos", found);
    PosFiles files;
    files.any = found;
    if (!j.is_object()) {
        if (found)
            logWarning("anchorbolt") << "record position file " << (appDir / "recpos.json").string()
                                     << " is unreadable; records from '" << id
                                     << "' are taken as new (resends may be stored twice)";
        bool ok = true;
        files.sizes = plainDaySizes(appDir, kRecDayPrefixes, ok);
        ing.files = std::move(files);
        ing.loaded = true;
        return;
    }
    string spool = jsafe::str(j, "spool");
    records::RangeSet have = records::RangeSet::fromJson(j.contains("have") ? j["have"] : Json());
    files.gen = (uint64_t)max<int64_t>(0, jsafe::i64(j, "gen"));
    const Json known = j.contains("sizes") ? j["sizes"] : Json();
    const string tag = spoolTag(spool);
    uint64_t back = 0;
    bool complete = true;
    files.sizes = readBackRows(appDir, kRecDayPrefixes, known, [&](const Json* r) {
        if (!r) return;
        auto it = r->find("seq");
        if (it == r->end() || !it->is_number_unsigned()) return;
        if (jsafe::str(*r, "sp") != tag) return;   // another spool's row
        uint64_t seq = it->get<uint64_t>();
        if (seq == 0 || have.contains(seq)) return;
        have.add(seq);
        ++back;
    }, complete);
    if (back > 0)
        logNotice("anchorbolt") << "'" << id << "': " << back
                                << " stored record(s) recovered from the data files";
    bool changed = !known.is_object() || known != sizesJson(files.sizes);
    ing.spool = std::move(spool);
    ing.have = std::move(have);
    ing.files = std::move(files);
    ing.loaded = true;
    if (complete && changed && !saveRecPos(appDir, ing, PosSync::File))
        logWarning("anchorbolt") << "could not write " << (appDir / "recpos.checkpoint.json").string();
}

bool saveRecPos(const fs::path& appDir, RecIngest& ing, PosSync sync) {
    Json j = {{"spool", ing.spool}, {"have", ing.have.toJson()}};
    return savePosCopies(appDir, "recpos", j, ing.files, sync);
}

int64_t nowUnixMs() {
    return chrono::duration_cast<chrono::milliseconds>(
        chrono::system_clock::now().time_since_epoch()).count();
}

// Server-local time of a unix-ms instant (file names and stored "at").
string localStampMs(int64_t ms, const char* fmt) {
    time_t t = (time_t)(ms / 1000);
    tm local{};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    char buf[40];
    size_t n = strftime(buf, sizeof(buf), fmt, &local);
    return string(buf, n);
}

// A stored server-local "YYYY-MM-DD?HH:MM:SS" with its UTC offset added
// ("...+09:00"), for readers that cannot know this server's timezone.
// Anything else comes back as it is.
string withUtcOffset(const string& stamp) {
    tm t{};
    if (stamp.size() != 19 ||
        sscanf(stamp.c_str(), "%4d-%2d-%2d%*c%2d:%2d:%2d", &t.tm_year, &t.tm_mon, &t.tm_mday,
               &t.tm_hour, &t.tm_min, &t.tm_sec) != 6) return stamp;
    t.tm_year -= 1900;
    t.tm_mon -= 1;
    t.tm_isdst = -1;
    time_t at = mktime(&t);
    if (at == (time_t)-1) return stamp;
    string z = localStampMs((int64_t)at * 1000, "%z");   // "+0900"
    if (z.size() != 5) return stamp;
    return stamp + z.substr(0, 3) + ":" + z.substr(3);
}

// One JSONL row; venue text can carry invalid UTF-8 (U+FFFD, never a throw).
string dumpSafeRow(const Json& j) {
    return j.dump(-1, ' ', false, Json::error_handler_t::replace) + "\n";
}

// One record of a records request (Records.h), its body still in the
// request: JSON kinds are parsed into `data`, the others keep their bytes.
struct InRecord {
    uint64_t seq = 0;
    int64_t  atMs = 0;               // when the venue made it (venue clock)
    string   kind;                   // heartbeat | event | thumb | image | remote-desktop | other
    Json     data;                   // heartbeat: health; event: {event, text};
                                     // remote-desktop: the report (sanitized here)
    string   name;                   // image: status image name
    const char* bytes = nullptr;     // thumb / image / other kinds: the body
    size_t   size = 0;
    bool     responding = true;      // heartbeat header: the app answers its health check
    bool     screenshots = true;     // heartbeat header: images leave the venue
};

// Record kinds this server knows; any other kind is kept as opaque files
// (other/<kind>/) under these caps, never notified.
constexpr size_t kMaxOtherKindsPerApp = 16;
constexpr size_t kMaxOtherFilesPerKind = 1000;   // the newest are kept (pruneData)

bool validAppId(const string& id);   // also the rule for image names and record kinds

// Most serious first; picks the event type a late-events summary goes out as.
int eventRank(const string& ev) {
    static const char* const order[] = {"down", "restart", "alert", "update", "up", "stop"};
    for (int i = 0; i < 6; ++i) if (ev == order[i]) return i;
    return 6;
}

struct IngestReply {
    int  status = 200;
    Json body;
    // Remote desktop IDs that changed: event texts for the caller to record
    // (serveEvent takes the ingest lock this function holds).
    vector<string> rdEvents;
};

// Tool name as people know it.
string rdToolName(const string& tool) {
    if (tool == rdesk::kRustDesk) return "RustDesk";
    if (tool == rdesk::kAnyDesk) return "AnyDesk";
    if (tool == rdesk::kTeamViewer) return "TeamViewer";
    if (tool == rdesk::kChromeRd) return "Chrome Remote Desktop";
    return tool;
}

// Event texts for IDs that differ from the last valid ID seen for the same
// tool (a report in between without an ID does not reset it); `lastIds` is
// updated. A tool seen with an ID for the first time is not a change. The
// text names no ID: events reach the event log, the fleet MCP and
// notification sinks, the IDs only the remote desktop panel.
vector<string> rdIdChanges(map<string, string>& lastIds, const Json& report) {
    vector<string> out;
    for (auto& a : report) {
        string tool = jsafe::str(a, "tool"), id = jsafe::str(a, "id");
        if (id.empty()) continue;
        string& last = lastIds[tool];
        if (!last.empty() && last != id)
            out.push_back(rdToolName(tool) + " ID changed; see the app's remote desktop panel"
                          " (a machine made from the same disk image gets a new RustDesk ID;"
                          " if nobody expected this, check the machine before connecting)");
        last = id;
    }
    return out;
}

IngestReply ingestRecords(const fs::path& dataDir, const string& id, const string& spool,
                          uint64_t from, int64_t sentAtMs, vector<InRecord>& recs) {
    const int64_t arrival = nowUnixMs();
    const auto steadyNow = chrono::steady_clock::now();
    const fs::path dir = appContentDir(dataDir, id);

    // One app's records are serialized here; g_appsMutex is taken only for
    // the in-memory state, never across the disk work.
    auto ing = recIngestFor(id);
    lock_guard<mutex> ingLock(ing->m);
    error_code ec;
    fs::create_directories(dir, ec);
    loadRecPos(dir, id, *ing);
    bool posDirty = false;
    bool noRow = false;   // a seq settled that no data row tells (see "ingest positions")
    if (ing->spool != spool) {
        if (!ing->spool.empty())
            logNotice("anchorbolt") << "'" << id << "' sends records from a new spool (" << spool
                                    << ", was " << ing->spool << "); its sequence starts over";
        ing->spool = spool;
        ing->have.clear();
        // Durable before the new spool's first row: rows read back after a
        // crash must never be counted against the old spool.
        if (!saveRecPos(dir, *ing, PosSync::Dir))
            logWarning("anchorbolt") << "could not write " << (dir / "recpos.checkpoint.json").string();
    }
    // Seqs below `from` are gone from the venue: nothing more will come for
    // them, so count them as settled (keeps the set one range).
    if (from > 1 && ing->have.contiguous() + 1 < from) {
        uint64_t c = ing->have.contiguous();
        if (c > 0)
            logWarning("anchorbolt") << "'" << id << "': records " << c + 1 << ".." << from - 1
                                     << " are not stored here and no longer on the venue";
        ing->have.add(1, from - 1);
        posDirty = noRow = true;
    }

    struct Todo { InRecord* r; int64_t t; };
    vector<Todo> todo;
    vector<uint64_t> refused;
    records::RangeSet batch;   // seqs taken from this request (a seq twice = once)
    // The per-app caps count what this request adds too (new image names,
    // new unknown kinds), not only what is stored already.
    set<string> newNames, newKinds;
    {
        // Unknown kinds stored before this serve started count toward the
        // cap: read once per app from other/<kind>/ (count = files there,
        // atMs 0 = not known).
        lock_guard<mutex> lock(g_appsMutex);
        auto& st = g_apps[id];
        if (!st.otherSeeded) {
            st.otherSeeded = true;
            for (auto& k : fs::directory_iterator(dir / "other", ec)) {
                string kind = k.path().filename().string();
                if (!k.is_directory(ec) || !validAppId(kind)) continue;
                uint64_t n = 0;
                for (auto& f : fs::directory_iterator(k.path(), ec)) { (void)f; ++n; }
                if (n == 0) continue;
                auto& o = st.otherKinds[kind];
                o.second += n;
            }
        }
    }
    for (auto& r : recs) {
        if (r.seq == 0 || ing->have.contains(r.seq) || batch.contains(r.seq)) continue;
        batch.add(r.seq);
        int64_t t = arrival - max<int64_t>(0, sentAtMs - r.atMs);
        string why;
        if (r.kind == "heartbeat") {
            if (!r.data.is_object()) why = "heartbeat without a health object";
            // The remote desktop report is a record of its own
            // (kind remote-desktop); it never reaches the heartbeat history.
            else r.data.erase("remoteDesktop");
        } else if (r.kind == "event") {
            if (jsafe::str(r.data, "text").empty()) why = "event without text";
        } else if (r.kind == "remote-desktop") {
            if (!r.data.is_array()) why = "remote desktop report is not a JSON array";
            // Kept (checked) only while links are shown; never written to
            // history.
            else r.data = rdesk::sanitize(r.data);
        } else if (r.kind == "thumb" || r.kind == "image") {
            if (r.size == 0) why = "empty image";
            else if (r.size > kMaxImageBytes)
                why = to_string(r.size) + " bytes exceeds the " + to_string(kMaxImageBytes) + " byte limit";
            else if (r.kind == "image" && !validAppId(r.name))
                why = "invalid image name";
            else if (r.kind == "image") {
                lock_guard<mutex> lock(g_appsMutex);
                auto& st = g_apps[id];
                if (!st.images.count(r.name) && !newNames.count(r.name)) {
                    if (st.images.size() + newNames.size() >= kMaxImagesPerApp)
                        why = "the app already has " + to_string(kMaxImagesPerApp) + " named images";
                    else
                        newNames.insert(r.name);
                }
            }
        } else {
            // A kind this server does not know: kept as an opaque file.
            if (!validAppId(r.kind)) why = "invalid kind name";
            else if (r.size > kMaxImageBytes)
                why = to_string(r.size) + " bytes exceeds the " + to_string(kMaxImageBytes) + " byte limit";
            else {
                lock_guard<mutex> lock(g_appsMutex);
                auto& st = g_apps[id];
                if (!st.otherKinds.count(r.kind) && !newKinds.count(r.kind)) {
                    if (st.otherKinds.size() + newKinds.size() >= kMaxOtherKindsPerApp)
                        why = "the app already has " + to_string(kMaxOtherKindsPerApp) + " unknown kinds";
                    else
                        newKinds.insert(r.kind);
                }
            }
        }
        if (!why.empty()) {
            // Never acceptable: settled as refused so the venue moves on.
            // kind and name come from the venue: printable ASCII only in the log.
            auto clean = [](const string& v) {
                string o;
                for (unsigned char c : v.substr(0, 64)) o += (c >= 0x20 && c < 0x7f) ? (char)c : '?';
                return o;
            };
            logWarning("anchorbolt") << "record " << r.seq << " (" << clean(r.kind)
                                     << (r.name.empty() ? string() : " '" + clean(r.name) + "'")
                                     << ") from '" << id << "' refused: " << why;
            refused.push_back(r.seq);
            continue;
        }
        todo.push_back({&r, t});
    }

    // Rows per daily file (named by the corrected time), then the images.
    records::RangeSet stored;
    map<fs::path, pair<string, vector<uint64_t>>> rows;
    const string tag = spoolTag(ing->spool);
    vector<Todo> images;
    for (auto& d : todo) {
        const InRecord& r = *d.r;
        string at = localStampMs(d.t, "%Y-%m-%dT%H:%M:%S");
        string day = localStampMs(d.t, "%Y-%m-%d");
        if (r.kind == "heartbeat") {
            auto& g = rows[dir / ("heartbeat-" + day + ".jsonl")];
            g.first += dumpSafeRow(Json{{"at", at}, {"seq", r.seq}, {"sp", tag}, {"health", r.data}});
            g.second.push_back(r.seq);
        } else if (r.kind == "event") {
            auto& g = rows[dir / ("alert-" + day + ".jsonl")];
            g.first += dumpSafeRow(Json{{"at", at}, {"seq", r.seq}, {"sp", tag},
                                        {"event", jsafe::str(r.data, "event", "alert")},
                                        {"text", jsafe::str(r.data, "text")}});
            g.second.push_back(r.seq);
        } else if (r.kind == "remote-desktop") {
            stored.add(r.seq);   // in memory only (persisted with the registry)
            noRow = true;
        } else {
            images.push_back(d);   // thumb / image / other kinds: one file each
        }
    }
    bool failed = false;
    auto writeFailed = [&](const fs::path& p) {
        failed = true;
        if (!ing->writeFailing) {
            ing->writeFailing = true;
            logError("anchorbolt") << "records from '" << id << "' NOT stored: cannot write "
                                   << p.string() << " (disk full or not writable);"
                                   << " the venue keeps them and sends them again";
        }
    };
    for (auto& [path, g] : rows) {
        uintmax_t end = 0;
        if (!fileutil::appendDurable(path, g.first, &end)) { writeFailed(path); break; }
        ing->files.sizes[path.filename().string()] = end;
        ing->files.sinceCheckpoint += g.first.size();
        for (uint64_t s : g.second) stored.add(s);
    }
    // Images: a frame byte-identical to the newest one we hold and newer than
    // it is a static screen; it is acknowledged without a new file (the
    // scrubber holds the previous frame across the gap). Older frames (a
    // backlog) are always written.
    for (auto& d : images) {
        if (failed) break;
        const InRecord& r = *d.r;
        if (r.kind != "thumb" && r.kind != "image") {
            // Another kind: other/<kind>/<stamp>-<seq>.bin, opaque.
            fs::path odir = dir / "other" / r.kind;
            fs::create_directories(odir, ec);
            fs::path p = odir / (localStampMs(d.t, "%Y%m%d-%H%M%S") + "-" + to_string(r.seq) + ".bin");
            if (!fileutil::writeAtomic(p, string(r.bytes ? r.bytes : "", r.size))) { writeFailed(p); break; }
            stored.add(r.seq);
            noRow = true;
            continue;
        }
        bool dup = false;
        {
            lock_guard<mutex> lock(g_appsMutex);
            auto& st = g_apps[id];
            const vector<unsigned char>* last = &st.thumb;
            int64_t lastMs = st.thumbMs;
            if (r.kind == "image") {
                auto it = st.images.find(r.name);
                last = it != st.images.end() ? &it->second.jpeg : nullptr;
                lastMs = it != st.images.end() ? it->second.atMs : 0;
            }
            dup = last && d.t >= lastMs && last->size() == r.size &&
                  memcmp(last->data(), r.bytes, r.size) == 0;
        }
        if (!dup) {
            fs::path idir = r.kind == "thumb" ? dir / "thumbs" : dir / "images" / r.name;
            fs::create_directories(idir, ec);
            fs::path p = idir / (localStampMs(d.t, "%Y%m%d-%H%M%S") + ".jpg");
            if (!fileutil::writeAtomic(p, string(r.bytes, r.size))) { writeFailed(p); break; }
        }
        stored.add(r.seq);
        noRow = true;
    }
    if (!failed && ing->writeFailing) {
        ing->writeFailing = false;
        logNotice("anchorbolt") << "records from '" << id << "' are being stored again";
    }
    for (auto& x : stored.r) ing->have.add(x.first, x.second);
    for (uint64_t s : refused) ing->have.add(s);
    if (!refused.empty()) noRow = true;
    if (!stored.r.empty() || !refused.empty()) posDirty = true;
    // The records are on disk, so they are acknowledged even if the position
    // file cannot be written: a stale position costs duplicates, never loss.
    // Rows are read back after a crash, so only what has none needs the
    // fsynced checkpoint.
    PosSync sync = noRow || ing->files.sinceCheckpoint >= kCheckpointBytes ? PosSync::File
                                                                          : PosSync::None;
    if (posDirty && !saveRecPos(dir, *ing, sync))
        logWarning("anchorbolt") << "could not write " << (dir / "recpos.json").string();

    // In-memory state and notifications for what was stored.
    vector<pair<string, string>> notifyNow;   // (event, text)
    vector<string> rdEvents;
    {
        lock_guard<mutex> lock(g_appsMutex);
        auto& st = g_apps[id];
        preloadAppLogs(dataDir, id, st);   // seed the log ring on first contact
        if (sentAtMs > 0) st.clockSkewSec = (int)((sentAtMs - arrival) / 1000);
        for (auto& d : todo) {
            const InRecord& r = *d.r;
            if (!stored.contains(r.seq)) continue;
            if (d.t > st.aliveMs) {
                st.aliveMs = d.t;
                st.lastSeenUnix = d.t / 1000;
                st.lastSeen = steadyNow - chrono::milliseconds(arrival - d.t);
            }
            const unsigned char* b = (const unsigned char*)r.bytes;
            if (r.kind == "heartbeat") {
                if (d.t >= st.healthMs) {
                    st.health = r.data;
                    st.healthMs = d.t;
                    st.responding = r.responding;
                    st.screenshots = r.screenshots;
                }
            } else if (r.kind == "remote-desktop") {
                if (g_rdLinks && d.t >= st.remoteDesktopMs) {
                    for (auto& t : rdIdChanges(st.rdLastIds, r.data)) rdEvents.push_back(t);
                    st.remoteDesktop = r.data;
                    st.remoteDesktopMs = d.t;
                }
            } else if (r.kind == "thumb") {
                if (d.t >= st.thumbMs) {
                    if (st.thumb.size() != r.size || memcmp(st.thumb.data(), b, r.size) != 0) {
                        st.thumb.assign(b, b + r.size);
                        ++st.thumbSeq;
                    }
                    st.thumbMs = d.t;
                }
            } else if (r.kind == "image") {
                auto& slot = st.images[r.name];
                if (d.t >= slot.atMs) {
                    if (slot.jpeg.size() != r.size || memcmp(slot.jpeg.data(), b, r.size) != 0) {
                        slot.jpeg.assign(b, b + r.size);
                        ++slot.seq;
                    }
                    slot.atMs = d.t;
                }
            } else if (r.kind != "event") {   // another kind: counted, never notified
                auto& o = st.otherKinds[r.kind];
                o.first = max(o.first, d.t);
                ++o.second;
            } else {   // event
                // LogLine.src carries the event type (restart/up/down/update/
                // stop/alert). Only incidents bump the wall badge — recoveries
                // and clean stops are list-only, or a normal day would glow red.
                string ev = jsafe::str(r.data, "event", "alert");
                string text = jsafe::str(r.data, "text");
                st.alerts.push_back(LogLine{st.nextAlertSeq++,
                                            localStampMs(d.t, "%Y-%m-%dT%H:%M:%S"), ev, text});
                if (st.alerts.size() > 100) st.alerts.pop_front();
                // A restart someone asked for is not an incident.
                bool asked = ev == "restart" && text.rfind("remote restart requested", 0) == 0;
                if ((ev == "restart" && !asked) || ev == "down" || ev == "alert") ++st.unackedAlerts;
                // A clean 'stop' announces the silence that follows: remember
                // it so the offline watcher can tell a planned shutdown from
                // a power cut.
                if (ev == "stop") st.lastStopUnix = max(st.lastStopUnix, d.t / 1000);
                if (arrival - d.t <= (int64_t)g_notifyWithinSec * 1000) {
                    notifyNow.push_back({ev, text});
                } else {
                    // Too old to page about: counted into one summary per burst.
                    if (st.lateEvents.empty() || d.t < st.lateFirstMs) st.lateFirstMs = d.t;
                    if (st.lateEvents.empty() || d.t > st.lateLastMs) st.lateLastMs = d.t;
                    ++st.lateEvents[ev];
                    st.lateArrived = steadyNow;
                }
            }
        }
    }
    // Fan out to serve-side sinks too (fleet-wide notify config); the app's
    // own sinks fire independently — both configured = both deliver.
    for (auto& [ev, text] : notifyNow) serveNotify(dataDir, id, ev, text);

    IngestReply out;
    out.status = failed ? 507 : 200;
    out.body = {{"ok", !failed}, {"proto", proto::kProto}, {"spool", ing->spool},
                {"seq", ing->have.contiguous()}, {"ahead", ing->have.aheadJson()}};
    if (!refused.empty()) out.body["refused"] = refused;
    if (failed) {   // the error shape (Proto.h) plus what did get stored
        out.body["error"] = proto::kErrStorageFull;
        out.body["message"] = "the server could not store every record (disk full or not writable)";
        out.body["version"] = kAnchorboltVersion;
    }
    out.rdEvents = std::move(rdEvents);
    return out;
}

// Late events of one app as a single notification, once its burst is over
// (nothing late for kLateQuietSec). Caller holds g_appsMutex; returns
// (event, text) or an empty event when there is nothing to send yet.
constexpr int kLateQuietSec = 10;

pair<string, string> takeLateSummary(AppState& st, chrono::steady_clock::time_point now) {
    if (st.lateEvents.empty() || now - st.lateArrived < chrono::seconds(kLateQuietSec))
        return {};
    int total = 0;
    string worst, parts;
    for (auto& [ev, n] : st.lateEvents) {
        total += n;
        if (worst.empty() || eventRank(ev) < eventRank(worst)) worst = ev;
        parts += (parts.empty() ? "" : ", ") + to_string(n) + " " + ev;
    }
    string text = to_string(total) + (total == 1 ? " event" : " events") + " from " +
                  localStampMs(st.lateFirstMs, "%Y-%m-%d %H:%M") + " to " +
                  localStampMs(st.lateLastMs, "%Y-%m-%d %H:%M") +
                  " arrived late (sent again after a connection gap) and were stored"
                  " without notifying: " + parts;
    st.lateEvents.clear();
    return {worst, text};
}

// The health cache: id -> {lastSeen (unix), health}. Persisting it lets the
// wall survive a serve restart — apps come back as offline cards (with their
// last screenshot + last-seen) so history stays browsable. Pure machine state
// (state/apps-health.json); the admin-set hidden flag lives in the config
// roster instead. Written on a timer / at shutdown, never per heartbeat.
fs::path appsRegistryPath(const fs::path& dataDir) {
    return newLayout(dataDir) ? dataDir / "state" / "apps-health.json"
                              : dataDir / "apps.json";
}

void flushAppRegistry(const fs::path& dataDir) {
    Json reg = Json::object();
    {
        lock_guard<mutex> lock(g_appsMutex);
        for (auto& [id, st] : g_apps) {
            if (st.lastSeenUnix == 0) continue;  // never reported
            reg[id] = {{"lastSeen", st.lastSeenUnix}, {"health", st.health},
                       {"responding", st.responding}, {"screenshots", st.screenshots},
                       {"lastStop", st.lastStopUnix}};
            if (!st.remoteDesktop.empty() || !st.rdLastIds.empty())
                reg[id]["remoteDesktop"] = {{"at", st.remoteDesktopMs}, {"tools", st.remoteDesktop},
                                            {"lastIds", st.rdLastIds}};
        }
    }
    error_code ec;
    fs::create_directories(appsRegistryPath(dataDir).parent_path(), ec);
    ofstream out(appsRegistryPath(dataDir));
    if (out) out << reg.dump() << "\n";
}

// Load the registry at startup: recreate each app as an offline entry with its
// last-seen reconstructed (so ageSec shows the real staleness) and its newest
// stored thumbnail loaded for the card. Live reports then update them in place.
int64_t parseStampName(const string& n);  // below

void loadAppRegistry(const fs::path& dataDir) {
    ifstream in(appsRegistryPath(dataDir));
    if (!in) return;
    Json reg;
    try { reg = Json::parse(in); } catch (...) { return; }
    if (!reg.is_object()) return;
    auto nowSteady = chrono::steady_clock::now();
    int64_t nowUnix = (int64_t)time(nullptr);
    error_code ec;
    // An app whose token was revoked can never report again — don't resurrect
    // it as an un-fulfillable card. Keep it only if it still holds a token, or
    // it was explicitly hidden (a kept-but-off-wall app; hidden is config now).
    set<string> agentIds, hiddenIds;
    for (auto& a : token::listAgents(dataDir.string()))
        agentIds.insert(a.value("id", ""));
    for (auto& h : token::hiddenApps(dataDir.string()))
        hiddenIds.insert(h.get<string>());
    lock_guard<mutex> lock(g_appsMutex);
    for (auto& [id, e] : reg.items()) {
        if (!e.is_object()) continue;
        bool hidden = hiddenIds.count(id) > 0;
        if (!hidden && !agentIds.count(id)) continue;   // revoked & not hidden -> drop
        auto& st = g_apps[id];
        st.lastSeenUnix = e.value("lastSeen", (int64_t)0);
        st.aliveMs = st.lastSeenUnix * 1000;
        st.lastStopUnix = e.value("lastStop", (int64_t)0);
        st.hidden = hidden;
        st.health = e.value("health", Json::object());
        st.healthMs = st.aliveMs;
        // The heartbeat header fields; a registry from before they were kept
        // has them only inside health.
        st.responding = jsafe::boolean(e, "responding", jsafe::boolean(st.health, "responding", true));
        st.screenshots = jsafe::boolean(e, "screenshots",
                                        jsafe::boolean(jsafe::object(st.health, "caps"), "screenshots", true));
        if (auto rd = e.find("remoteDesktop"); rd != e.end() && rd->is_object()) {
            // Tolerant like the rest: a wrong type reads as nothing.
            st.remoteDesktop = rdesk::sanitize(rd->contains("tools") ? (*rd)["tools"] : Json());
            st.remoteDesktopMs = jsafe::i64(*rd, "at");
            // Only IDs that still pass the check (the file may be edited by hand).
            const Json& last = jsafe::object(*rd, "lastIds");
            for (auto& [tool, v] : last.items()) {
                Json one = rdesk::sanitize(Json::array({{{"tool", tool}, {"id", v}}}));
                if (!one.empty() && one[0].contains("id")) st.rdLastIds[tool] = one[0]["id"];
            }
        }
        int64_t age = nowUnix - st.lastSeenUnix;
        if (st.lastSeenUnix > 0 && age >= 0)
            st.lastSeen = nowSteady - chrono::seconds(age);   // real offline duration
        // Newest stored thumbnail (YYYYMMDD-HHMMSS.jpg) for the offline card.
        fs::path latest; string latestName;
        for (auto& f : fs::directory_iterator(appContentDir(dataDir, id) / "thumbs", ec)) {
            string n = f.path().filename().string();
            if (n.size() == 19 && n.compare(15, 4, ".jpg") == 0 && n > latestName) {
                latestName = n; latest = f.path();
            }
        }
        if (!latest.empty()) {
            ifstream tin(latest, ios::binary);
            string data((istreambuf_iterator<char>(tin)), istreambuf_iterator<char>());
            st.thumb.assign(data.begin(), data.end());
            st.thumbMs = parseStampName(latestName) * 1000;
            st.thumbSeq = 1;
        }
    }
}

// Parse a thumbnail name "YYYYMMDD-HHMMSS..." to a unix time (local), 0 on fail.
int64_t parseStampName(const string& n) {
    if (n.size() < 15 || n[8] != '-') return 0;
    try {
        struct tm t{};
        t.tm_year = stoi(n.substr(0, 4)) - 1900;
        t.tm_mon  = stoi(n.substr(4, 2)) - 1;
        t.tm_mday = stoi(n.substr(6, 2));
        t.tm_hour = stoi(n.substr(9, 2));
        t.tm_min  = stoi(n.substr(11, 2));
        t.tm_sec  = stoi(n.substr(13, 2));
        t.tm_isdst = -1;
        return (int64_t)mktime(&t);
    } catch (...) { return 0; }
}

// Every provisioned app (an agent token in the roster) is a known app, even
// if it hasn't reported to this build yet — so the wall matches the settings
// Apps list. Seed a g_apps entry for each; ones the registry already filled keep
// their state. For the rest, recover last-seen + the last screenshot from the
// app's own stored thumbnails (a known app, not a directory scan) so it shows
// as an offline card; an app with no history stays "waiting for first report".
void loadKnownAgents(const fs::path& dataDir) {
    Json agents = token::listAgents(dataDir.string());
    auto nowSteady = chrono::steady_clock::now();
    int64_t nowUnix = (int64_t)time(nullptr);
    error_code ec;
    lock_guard<mutex> lock(g_appsMutex);
    for (auto& a : agents) {
        string id = a.value("id", "");
        if (id.empty()) continue;
        auto& st = g_apps[id];
        if (st.lastSeenUnix != 0) continue;   // registry already gave it real state
        fs::path latest; string latestName;
        for (auto& f : fs::directory_iterator(appContentDir(dataDir, id) / "thumbs", ec)) {
            string n = f.path().filename().string();
            if (n.size() == 19 && n.compare(15, 4, ".jpg") == 0 && n > latestName) {
                latestName = n; latest = f.path();
            }
        }
        if (latest.empty()) continue;         // no history -> waiting for first report
        int64_t ts = parseStampName(latestName);
        if (ts > 0 && ts <= nowUnix) {
            st.lastSeenUnix = ts;
            st.aliveMs = ts * 1000;
            st.lastSeen = nowSteady - chrono::seconds(nowUnix - ts);
        }
        ifstream tin(latest, ios::binary);
        string data((istreambuf_iterator<char>(tin)), istreambuf_iterator<char>());
        st.thumb.assign(data.begin(), data.end());
        st.thumbMs = ts * 1000;
        st.thumbSeq = 1;
    }
    // Hidden is admin-set config: stamp it onto (or create) the entries.
    for (auto& h : token::hiddenApps(dataDir.string()))
        g_apps[h.get<string>()].hidden = true;
}

// One-shot layout migration to config/ + state/ + apps/ (v0.8.1). Idempotent:
// keyed on the config/ dir existing. Runs ONLY here in serve — the CLI reads
// whichever layout is present but never migrates, so it can't race an old
// serve still writing the flat files.
void migrateDataDir(const fs::path& dataDir) {
    if (newLayout(dataDir)) return;
    error_code ec;
    if (!fs::exists(dataDir)) return;   // fresh dir: created lazily in new layout
    // An operator command run in this moment writes before the move or after it.
    RegistryLock lock(token::operatorsGate(), token::operatorsLockPath(dataDir.string()));
    if (lock.state() != Stored::Ok)
        logWarning("anchorbolt") << "cannot lock operators.lock; the data dir is migrated without it";
    fs::create_directories(dataDir / "state", ec);
    fs::create_directories(dataDir / "apps", ec);

    // Merge tokens.json + groups.json + apps.json(hidden) -> config/apps.json,
    // and strip hidden out of the health cache on its way to state/.
    Json apps = Json::object();
    auto load = [&](const char* name) -> Json {
        ifstream in(dataDir / name);
        if (!in) return Json::object();
        try { Json j = Json::parse(in); return j.is_object() ? j : Json::object(); }
        catch (...) { return Json::object(); }
    };
    Json tokens = load("tokens.json");
    for (auto& [id, h] : tokens.items()) if (h.is_string()) apps[id]["token"] = h;
    Json groups = load("groups.json");
    for (auto& [id, g] : groups.items())
        if (g.is_string() && !g.get<string>().empty()) apps[id]["group"] = g;
    Json reg = load("apps.json");
    Json health = Json::object();
    for (auto& [id, e] : reg.items()) {
        if (!e.is_object()) continue;
        if (e.value("hidden", false)) apps[id]["hidden"] = true;
        if (e.value("lastSeen", (int64_t)0) != 0)
            health[id] = {{"lastSeen", e["lastSeen"]}, {"health", e.value("health", Json::object())}};
    }
    // Everything below config/ marks the layout as migrated — write it LAST-ish
    // but before moves that depend on the gate; order here: create config now.
    fs::create_directories(dataDir / "config", ec);
    { ofstream out(dataDir / "config" / "apps.json"); out << apps.dump(2) << "\n"; }
    { ofstream out(dataDir / "state" / "apps-health.json"); out << health.dump() << "\n"; }
    fs::remove(dataDir / "tokens.json", ec);
    fs::remove(dataDir / "groups.json", ec);
    fs::remove(dataDir / "apps.json", ec);

    auto mv = [&](const char* from, const fs::path& to) {
        if (fs::exists(dataDir / from)) fs::rename(dataDir / from, to, ec);
    };
    mv("operators.json", dataDir / "config" / "operators.json");
    mv("shares.json",    dataDir / "config" / "shares.json");
    mv("sinks.json",     dataDir / "config" / "notify.json");
    mv("sessions.json",  dataDir / "state" / "sessions.json");
    mv("codes.json",     dataDir / "state" / "codes.json");
    mv("approvals.json", dataDir / "state" / "approvals.json");
    mv("approval-decisions", dataDir / "state" / "approval-decisions");

    // Every remaining root directory is per-app content -> apps/<id>/.
    int moved = 0;
    for (auto& e : fs::directory_iterator(dataDir, ec)) {
        if (!e.is_directory()) continue;
        string n = e.path().filename().string();
        if (n == "config" || n == "state" || n == "apps") continue;
        fs::rename(e.path(), dataDir / "apps" / n, ec);
        if (!ec) ++moved;
    }
    logNotice("anchorbolt") << "data dir migrated to config/ + state/ + apps/ ("
                            << moved << " app dir(s) moved)";
}

atomic<bool> g_stop{false};
void onSignal(int) { g_stop = true; }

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
// list_tools belongs to call: it only serves picking a tool to call.
const vector<CommandGroup> kCommandGroups = {
    {"restart", {"restart"}},
    {"live",    {"live_start", "live_stop"}},
    {"update",  {"update", "rollback"}},
    {"call",    {"call", "list_tools"}},
    {"reboot",  {"reboot"}},
};
set<string> g_allowedGroups = {"restart", "live", "update", "call", "reboot"};

// Parse "restart,live" into g_allowedGroups ("none" = no commands at all).
// False (with the reason) on an unknown group name.
bool setAllowedCommands(const string& list, string& err) {
    set<string> out;
    string cur;
    auto take = [&]() {
        if (cur.empty() || cur == "none") { cur.clear(); return true; }
        bool known = any_of(kCommandGroups.begin(), kCommandGroups.end(),
                            [&](const CommandGroup& g) { return cur == g.name; });
        if (!known) { err = "unknown command group '" + cur + "'"; return false; }
        out.insert(cur);
        cur.clear();
        return true;
    };
    for (char c : list) {
        if (c == ',') { if (!take()) return false; }
        else if (c != ' ') cur.push_back((char)tolower((unsigned char)c));
    }
    if (!take()) return false;
    g_allowedGroups = std::move(out);
    return true;
}

string commandGroupOf(const string& action) {
    for (const auto& g : kCommandGroups)
        if (find(g.actions.begin(), g.actions.end(), action) != g.actions.end()) return g.name;
    return "";
}

bool groupAllowed(const string& group) { return g_allowedGroups.count(group) > 0; }
bool commandAllowed(const string& action) { return groupAllowed(commandGroupOf(action)); }

// Allowed groups in their fixed order, as JSON (for /api/me).
Json allowedGroupsJson() {
    Json a = Json::array();
    for (const auto& g : kCommandGroups)
        if (groupAllowed(g.name)) a.push_back(g.name);
    return a;
}

string allowedGroupsText() {
    string t;
    for (const auto& g : kCommandGroups)
        if (groupAllowed(g.name)) t += (t.empty() ? "" : ",") + string(g.name);
    return t.empty() ? "none" : t;
}

// The refusal text, the same everywhere (HTTP API, dashboard, fleet MCP).
string commandRefusal(const string& group) {
    return "'" + group + "' commands are not available on this server (it sends only: " +
           allowedGroupsText() + "; see serve " + kAllowCommandsFlag + ")";
}

// --- descriptions (plain text, per app and for the whole serve) ----------------
// Written by operators, shown to everyone who can see the app (viewers too)
// as text (textContent), never handed to the fleet MCP. No secrets belong
// there; the dashboard says so under the field.

constexpr size_t kDescriptionMaxChars = 2000;

// Check and normalize a description: valid UTF-8, CR LF -> LF, no control
// characters but tab and newline, at most kDescriptionMaxChars code points.
// Returns the error text ("" = ok).
string cleanDescription(const string& in, string& out) {
    out.clear();
    if (in.size() > kDescriptionMaxChars * 4) return "description is too long";
    size_t chars = 0;
    for (size_t i = 0; i < in.size();) {
        unsigned char c = (unsigned char)in[i];
        size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (n == 0 || i + n > in.size()) return "description is not valid UTF-8";
        for (size_t k = 1; k < n; ++k)
            if (((unsigned char)in[i + k] >> 6) != 0x2) return "description is not valid UTF-8";
        if (n == 1) {
            if (c == '\r') { i += 1; continue; }            // CR LF -> LF; a lone CR is dropped
            if ((c < 0x20 && c != '\n' && c != '\t') || c == 0x7f)
                return "description must be plain text (no control characters)";
        }
        out.append(in, i, n);
        i += n;
        ++chars;
    }
    if (chars > kDescriptionMaxChars)
        return "description is longer than " + to_string(kDescriptionMaxChars) + " characters";
    return "";
}

// The serve-wide description: config/tenant.json {description, editedBy, editedAt}.
mutex g_tenantMutex;

fs::path tenantPath(const fs::path& dataDir) { return dataDir / "config" / "tenant.json"; }

Json loadTenant(const fs::path& dataDir) {
    ifstream in(tenantPath(dataDir));
    Json j = Json::parse(in, nullptr, false);
    if (!j.is_object()) j = Json::object();
    Json out = Json::object();
    out["description"] = jsafe::str(j, "description");
    out["editedBy"] = jsafe::str(j, "editedBy");
    out["editedAt"] = jsafe::str(j, "editedAt");
    return out;
}

// --- agent command channel (HTTP, Control.h) -----------------------------------
// Venues poll POST /api/v/<id>/control; a command waits here in the app's outbox
// until a poll picks it up, and the dashboard's / fleet MCP's request blocks on
// the venue's result. Delivery rules (see Control.h): resent to the same run
// until acknowledged, never handed to another run.

Json mcpJson(const Json& j);
Json mcpError(const string& msg);

// An event the server records for an app itself (not sent by its venue): into
// the app's event list and daily event file, and out to the serve-side sinks,
// like one from the venue. "alert" counts on the wall badge.
void serveEvent(const fs::path& dataDir, const string& id, const string& ev, const string& text) {
    int64_t now = nowUnixMs();
    string at = localStampMs(now, "%Y-%m-%dT%H:%M:%S");
    fs::path dir = appContentDir(dataDir, id);
    {
        // Same file as the venue's events: append under the record lock,
        // after recovery has cut a torn last line (see "ingest positions").
        auto ing = recIngestFor(id);
        lock_guard<mutex> ingLock(ing->m);
        error_code ec;
        fs::create_directories(dir, ec);
        loadRecPos(dir, id, *ing);
        fs::path file = dir / ("alert-" + localStampMs(now, "%Y-%m-%d") + ".jsonl");
        string row = dumpSafeRow(Json{{"at", at}, {"event", ev}, {"text", text}});
        uintmax_t end = 0;
        if (fileutil::appendDurable(file, row, &end)) {
            ing->files.sizes[file.filename().string()] = end;
            ing->files.sinceCheckpoint += row.size();
        } else {
            logWarning("anchorbolt") << "could not write " << file.string();
        }
    }
    {
        lock_guard<mutex> lock(g_appsMutex);
        auto& st = g_apps[id];
        st.alerts.push_back(LogLine{st.nextAlertSeq++, at, ev, text});
        if (st.alerts.size() > 100) st.alerts.pop_front();
        if (ev == "alert") ++st.unackedAlerts;
    }
    serveNotify(dataDir, id, ev, text);
}

// How long a reboot caller waits for the venue's answer. ANCHORBOLT_REBOOT_WAIT_SEC
// replaces the 45 s: a TEST HOOK ONLY, so the smoke test can let the wait run
// out and see the outcome reported afterwards.
int rebootWaitSec() {
    static const int sec = [] {
        const char* v = getenv("ANCHORBOLT_REBOOT_WAIT_SEC");
        int n = v && *v ? atoi(v) : 0;
        return n > 0 ? n : 45;
    }();
    return sec;
}

struct AgentChannel {
    struct Entry {
        string id;
        Json cmd;                              // what goes on the wire (has "id")
        string action;
        string run;                            // the run it was handed to ("" = not yet)
        chrono::steady_clock::time_point handedAt{};   // when (our clock)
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
    map<string, AppCtl> apps;
    fs::path dataDir;
    string epoch;                              // per serve process: ids never repeat
    uint64_t nextSeq = 1;
    mutex mutex_;

    static constexpr int kInputExpireSec = 5;
    static constexpr size_t kMaxInputs = 64;
    static constexpr int kOrphanKeepSec = 600;

    AgentChannel() {
        static const char* hex = "0123456789abcdef";
        mt19937_64 rng(random_device{}());
        uint64_t v = rng();
        for (int i = 0; i < 8; ++i) epoch += hex[(v >> (i * 4)) & 0xF];
    }

    // Reachable: the venue polled recently (the dashboard's "live" field).
    bool live(const string& appId) {
        lock_guard<mutex> lock(mutex_);
        auto it = apps.find(appId);
        return it != apps.end() && it->second.lastPoll != chrono::steady_clock::time_point{} &&
               chrono::steady_clock::now() - it->second.lastPoll <
                   chrono::seconds(control::kReachableSec);
    }

    // The venue polls fast now: a command was handed over to it within its
    // fast window (Control.h kFastForSec).
    bool pollsFast(const string& appId) {
        lock_guard<mutex> lock(mutex_);
        auto it = apps.find(appId);
        return it != apps.end() && chrono::steady_clock::now() < it->second.fastUntil;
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
            e.expires = chrono::steady_clock::now() + chrono::seconds(timeoutSec);
            e.prom = prom;
            e.approval = approval;
            apps[appId].outbox.push_back(std::move(e));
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
                    it->expires = chrono::steady_clock::now() + chrono::seconds(kOrphanKeepSec);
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
        auto& box = apps[appId].outbox;
        auto now = chrono::steady_clock::now();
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
    // exits (nothing is handed to it).
    Json poll(const string& appId, const string& run, int64_t uptimeSec, const string& agent,
              const vector<string>& acks, const Json& results, bool closing) {
        vector<pair<shared_ptr<promise<Json>>, Json>> answers;   // set outside the lock
        vector<Late> late;
        Json cmds = Json::array();
        {
            lock_guard<mutex> lock(mutex_);
            auto& a = apps[appId];
            auto now = chrono::steady_clock::now();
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
                }
                cmds.push_back(e.cmd);
            }
            if (!cmds.empty()) a.fastUntil = now + chrono::seconds(control::kFastForSec);
        }
        for (auto& [p, r] : answers) {
            try { p->set_value(r); } catch (...) {}
        }
        for (auto& l : late) recordLate(l);
        return cmds;
    }

    // A reboot's outcome after its caller stopped waiting: server log, an
    // event for the app, and the approval's result when it came through one.
    void recordLate(const Late& l) {
        bool ok = l.reply.value("ok", false);
        string text = ok ? "reboot: " + jsafe::str(jsafe::object(l.reply, "result"), "message")
                         : "reboot: " + jsafe::str(l.reply, "error");
        logNotice("anchorbolt") << "'" << l.app << "' " << text;
        if (!dataDir.empty()) serveEvent(dataDir, l.app, ok ? "up" : "alert", text);
        if (l.approval.empty()) return;
        lock_guard<mutex> lock(g_approvalsMutex);
        auto it = g_approvals.find(l.approval);
        if (it == g_approvals.end()) return;
        it->second.result = ok ? mcpJson(l.reply["result"]) : mcpError(jsafe::str(l.reply, "error"));
        if (!dataDir.empty()) flushApprovals(dataDir);
    }
};

AgentChannel g_agents;

// --- 6-digit code brute-force guard -------------------------------------------
// Codes are only a million-wide space, so redemption endpoints (/api/v/pair,
// /api/login/code) throttle globally: >=10 failures inside a 10-minute window
// locks ALL redemption with 429 until the window cools. In-memory only — a
// restart clears it, which is fine (an attacker gains nothing from a bounce).
mutex g_codeGuardMutex;
int g_codeFails = 0;
chrono::steady_clock::time_point g_codeWindowStart;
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

// Scope gate for a resolved operator (nullopt = open mode / full access).
bool opSeesApp(const optional<token::Operator>& op, const string& dataDir,
               const string& appId) {
    if (!op) return true;
    return token::inScope(*op, appId, token::groupOf(dataDir, appId));
}

// --- server-side retention ----------------------------------------------------
// Independent policy from any app's local --log-keep (deletions never
// propagate in either direction; the server typically keeps LONGER than the
// venue machine). All timestamps live in filenames, so pruning is pure string math —
// no mtime, no parsing.
//
// Daily JSONL files lying wholly more than kPlainHistoryHours in the past are
// stored compressed as <name>.jsonl.lz4 (standard LZ4 frames, `lz4cat` reads
// them; see Lz4File.h). Today and yesterday stay plain. A row that arrives
// later for a compressed day (a venue resending a backlog) is appended to a
// new plain <name>.jsonl as usual; the next pass folds it into the .lz4.
// Readers go through lz4file::readDay(), which reads both.

// Format a past time with strftime (getTimestampString only does "now").
string fmtTimePoint(chrono::system_clock::time_point t, const char* fmt) {
    time_t tt = chrono::system_clock::to_time_t(t);
    tm local{};
#ifdef _WIN32
    localtime_s(&local, &tt);
#else
    localtime_r(&tt, &local);
#endif
    char buf[40];
    strftime(buf, sizeof(buf), fmt, &local);
    return buf;
}

// Thumbnail/statusImage thinning in one JPEG directory (names are
// YYYYMMDD-HHMMSS.jpg): the last 24h stays complete, older shots thin to the
// first per hour, and past keepDays they go entirely.
int thinJpegs(const fs::path& dir, const string& hourlyBefore, const string& dropBefore) {
    error_code ec;
    vector<string> names;
    for (auto& e : fs::directory_iterator(dir, ec)) {
        string n = e.path().filename().string();
        if (n.size() == 19 && n.compare(15, 4, ".jpg") == 0) names.push_back(n);
    }
    sort(names.begin(), names.end());
    int removed = 0;
    string keptHour;
    for (const auto& n : names) {
        bool drop = false;
        if (!dropBefore.empty() && n < dropBefore) {
            drop = true;
        } else if (n < hourlyBefore) {
            string hour = n.substr(0, 11);  // YYYYMMDD-HH
            if (hour == keptHour) drop = true;
            else keptHour = hour;
        }
        if (drop && fs::remove(dir / n, ec)) ++removed;
    }
    return removed;
}

constexpr int kPlainHistoryHours = 24;

// "heartbeat-YYYY-MM-DD.jsonl" / "log-..." / "alert-..." (or the same +
// ".lz4") -> the length of its prefix; 0 for any other name.
size_t dailyPrefixLen(const string& n) {
    size_t ps = 0;
    if (n.rfind("heartbeat-", 0) == 0) ps = 10;
    else if (n.rfind("log-", 0) == 0) ps = 4;
    else if (n.rfind("alert-", 0) == 0) ps = 6;
    else return 0;
    if (n.size() == ps + 10 + 6 && n.compare(ps + 10, 6, ".jsonl") == 0) return ps;
    if (n.size() == ps + 10 + 10 && n.compare(ps + 10, 10, ".jsonl.lz4") == 0) return ps;
    return 0;
}

bool validAppId(const string& id);

// Pack or drop (`op`) plain day files of one app. Each runs under the lock its
// appender holds (records for heartbeat/alert days, the log ingest lock for
// log days), so a resent row written at the same moment either lands in the
// plain file before `op` or in a fresh plain file after it. The positions are
// checkpointed before (covering every row in those files) and after (no longer
// listing them); see "ingest positions".
void retirePlainDays(const fs::path& appDir, const vector<fs::path>& files,
                     const function<void(const fs::path&)>& op) {
    string id = appDir.filename().string();
    vector<fs::path> recDays, logDays;
    for (auto& p : files)
        (p.filename().string().rfind("log-", 0) == 0 ? logDays : recDays).push_back(p);
    // Without the checkpoint before, rows covered only by the unsynced copy
    // could end up only in a .lz4 after a power loss: skip this app this
    // pass. A failed checkpoint after is owed (the next save writes it); the
    // plain copy written with it already leaves the retired files out.
    auto retire = [&](const vector<fs::path>& days, PosFiles& pf, const function<bool(PosSync)>& save) {
        if (pf.any && !save(PosSync::File)) {
            logWarning("anchorbolt") << "retention: could not checkpoint the positions of '" << id
                                     << "'; its old day files are left for the next pass";
            return;
        }
        for (auto& p : days) {
            op(p);
            error_code ec;
            if (!fs::exists(p, ec)) pf.sizes.erase(p.filename().string());
        }
        if (pf.any && !save(PosSync::Dir))
            logWarning("anchorbolt") << "retention: could not checkpoint the positions of '" << id
                                     << "'; retried on the next save";
    };
    if (!recDays.empty()) {
        auto ing = recIngestFor(id);
        lock_guard<mutex> lock(ing->m);
        loadRecPos(appDir, id, *ing);
        retire(recDays, ing->files, [&](PosSync s) { return saveRecPos(appDir, *ing, s); });
    }
    if (!logDays.empty()) {
        auto ing = logIngestFor(id);
        lock_guard<mutex> lock(ing->m);
        loadLogPos(appDir, id, *ing);
        retire(logDays, ing->files, [&](PosSync s) { return saveLogPos(appDir, *ing, s); });
    }
}

// Compress an app's plain day files dated before `packBefore` (YYYY-MM-DD).
// Each day is packed through retirePlainDays (under its appender's lock).
void packDailyFiles(const fs::path& appDir, const string& packBefore, lz4file::PackStats& st) {
    string id = appDir.filename().string();
    if (!validAppId(id)) return;
    error_code ec;
    vector<fs::path> plain, stale;
    for (auto& e : fs::directory_iterator(appDir, ec)) {
        string n = e.path().filename().string();
        size_t tmp = n.find(".jsonl.lz4.tmp");
        if (tmp != string::npos) {
            // Temp file of a pack that was interrupted: never renamed, so
            // its rows are still in the plain file. Only this thread packs.
            if (dailyPrefixLen(n.substr(0, tmp + 10)) > 0) stale.push_back(e.path());
            continue;
        }
        size_t ps = dailyPrefixLen(n);
        if (ps == 0 || n.size() != ps + 10 + 6) continue;   // plain only
        if (n.compare(ps, 10, packBefore) < 0) plain.push_back(e.path());
    }
    for (auto& p : stale) fs::remove(p, ec);
    sort(plain.begin(), plain.end());
    retirePlainDays(appDir, plain, [&](const fs::path& p) { lz4file::packDay(p, st); });
}

void pruneData(const fs::path& dataDir, int keepDays) {
    auto now = chrono::system_clock::now();
    string dropDate  = keepDays > 0
        ? fmtTimePoint(now - chrono::hours(24) * keepDays, "%Y-%m-%d") : "";
    string dropStamp = keepDays > 0
        ? fmtTimePoint(now - chrono::hours(24) * keepDays, "%Y%m%d-%H%M%S") : "";
    string hourlyBefore = fmtTimePoint(now - chrono::hours(24), "%Y%m%d-%H%M%S");
    // A day file is compressed once all of it is past the plain window.
    string packBefore = fmtTimePoint(now - chrono::hours(kPlainHistoryHours), "%Y-%m-%d");

    error_code ec;
    int removed = 0;
    lz4file::PackStats packed;
    fs::path contentRoot = newLayout(dataDir) ? dataDir / "apps" : dataDir;
    for (auto& appDir : fs::directory_iterator(contentRoot, ec)) {
        error_code e2;
        if (!appDir.is_directory(e2)) continue;  // legacy layout: skips *.json
        if (!dropDate.empty()) {
            // Daily JSONL (heartbeat-YYYY-MM-DD.jsonl / log-... / alert-...,
            // plain or .lz4): compare the date embedded in the name against
            // the cutoff.
            vector<fs::path> plainDrops;
            for (auto& e : fs::directory_iterator(appDir.path(), e2)) {
                string n = e.path().filename().string();
                size_t ps = dailyPrefixLen(n);
                if (ps == 0) continue;
                if (n.compare(ps, 10, dropDate) < 0) {
                    if (n.size() == ps + 16 && validAppId(appDir.path().filename().string())) {
                        plainDrops.push_back(e.path());   // plain: under the appender's lock
                        continue;
                    }
                    error_code e3;
                    if (fs::remove(e.path(), e3)) ++removed;
                }
            }
            retirePlainDays(appDir.path(), plainDrops, [&](const fs::path& p) {
                error_code e3;
                if (fs::remove(p, e3)) ++removed;
            });
        }
        packDailyFiles(appDir.path(), packBefore, packed);
        removed += thinJpegs(appDir.path() / "thumbs", hourlyBefore, dropStamp);
        // Records of kinds this server does not know (other/<kind>/
        // <stamp>-<seq>.bin): past keepDays they go, and only the newest
        // kMaxOtherFilesPerKind of a kind stay.
        for (auto& k : fs::directory_iterator(appDir.path() / "other", e2)) {
            if (!k.is_directory(e2)) continue;
            vector<string> names;
            for (auto& f : fs::directory_iterator(k.path(), e2)) {
                string n = f.path().filename().string();
                if (n.size() > 20 && n.compare(n.size() - 4, 4, ".bin") == 0) names.push_back(n);
            }
            sort(names.begin(), names.end());
            for (size_t i = 0; i < names.size(); ++i) {
                bool tooMany = names.size() - i > kMaxOtherFilesPerKind;
                if (!tooMany && (dropStamp.empty() || names[i].substr(0, 15) >= dropStamp)) continue;
                error_code e3;
                if (fs::remove(k.path() / names[i], e3)) ++removed;
            }
            // A kind with nothing left: its dir goes, and so does its slot
            // (kMaxOtherKindsPerApp). Under g_appsMutex, which the ingest's
            // cap check takes too. A write racing this (the ingest made the
            // dir just before it went) fails and is answered 507, and the
            // venue sends the record again, so nothing is lost.
            lock_guard<mutex> lock(g_appsMutex);
            error_code e3;
            if (fs::is_empty(k.path(), e3) && !e3 && fs::remove(k.path(), e3)) {
                auto it = g_apps.find(appDir.path().filename().string());
                if (it != g_apps.end()) it->second.otherKinds.erase(k.path().filename().string());
            }
        }
        for (auto& e : fs::directory_iterator(appDir.path() / "images", e2)) {
            if (e.is_directory(e2)) removed += thinJpegs(e.path(), hourlyBefore, dropStamp);
        }
    }
    if (removed > 0) {
        logNotice("anchorbolt") << "retention: removed " << removed << " stored file(s)"
                                << (keepDays > 0 ? " (keep " + to_string(keepDays) + " days)" : "");
    }
    if (packed.files > 0) {
        logNotice("anchorbolt") << "retention: compressed " << packed.files
                                << " day file(s) older than " << kPlainHistoryHours << "h to .lz4 ("
                                << packed.before / 1024 << " KB -> " << packed.after / 1024 << " KB)";
    }
}

// App ids become directory names — restrict to a safe charset.
bool validAppId(const string& id) { return proto::validId(id); }

// Cookie attributes. Secure is added when the request reached us over HTTPS
// (a reverse proxy says so with X-Forwarded-Proto); plain-http LAN use keeps
// working without it.
string cookieFlags(const httplib::Request& req) {
    return string("; HttpOnly; SameSite=Lax; Path=/") +
           (oauth::requestScheme(req) == "https" ? "; Secure" : "");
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

bool parseArgs(const vector<string>& args, ServeOptions& opt) {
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
        else if (a == "--keep-days")         { auto v = next("--keep-days"); if (!v) return false; opt.keepDays = stoi(*v); }
        else if (a == "--auto-approve")      { opt.autoApprove = true; }
        else if (a == "--approval-ttl")      { auto v = next("--approval-ttl"); if (!v) return false; opt.approvalTtlSec = stoi(*v); }
        else if (a == "--offline-after")     { auto v = next("--offline-after"); if (!v) return false; opt.offlineAfterSec = stoi(*v); }
        else if (a == "--notify-within")     { auto v = next("--notify-within"); if (!v) return false; opt.notifyWithinSec = stoi(*v); }
        else if (a == "--require-auth")      { opt.requireAuth = true; }
        else if (a == "--public-url") {
            auto v = next("--public-url"); if (!v) return false;
            string err;
            opt.publicUrl = *v;
            if (!oauth::normalizePublicUrl(opt.publicUrl, &err)) {
                cerr << "anchorbolt-server serve: --public-url " << err << ", got '" << *v << "'" << endl;
                return false;
            }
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
    return true;
}



// Same U+FFFD-replacing dump as the agent side: stored log text can carry
// invalid UTF-8 (localized toolchains), and a search result must not crash
// the fleet server.
string dumpSafeS(const Json& j) {
    return j.dump(-1, ' ', false, Json::error_handler_t::replace);
}

// --- venue endpoint replies (/api/v/, Proto.h, docs/PROTOCOL.md) ----------------
// Every reply there is JSON with "proto"; an error is {ok:false, error,
// message, proto, version}, plus any fields in `extra`.
void venueError(httplib::Response& res, int status, const string& code, const string& message,
                const Json& extra = Json()) {
    Json j = {{"ok", false}, {"error", code}, {"message", message},
              {"proto", proto::kProto}, {"version", kAnchorboltVersion}};
    if (extra.is_object())
        for (auto& [k, v] : extra.items()) j[k] = v;
    res.status = status;
    res.set_content(dumpSafeS(j), "application/json");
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
// --- fleet MCP server ---------------------------------------------------------
// POST /mcp: the fleet server is itself an MCP server (same JSON-RPC-over-
// HTTP transport as TrussC apps), so an AI assistant can investigate "the
// Osaka piece crashed last night" end-to-end: search logs, pull screenshot
// history, check health series, and — with the operator role — restart the
// app or call its own MCP tools through the command channel. Auth: Bearer
// operator token (viewer = read-only tools, operator+ = restart/app_call);
// open mode when no operators are registered.

Json mcpText(const string& s) {
    return Json{{"content", Json::array({Json{{"type", "text"}, {"text", s}}})}};
}

Json mcpJson(const Json& j) {
    return mcpText(j.dump(2));
}

Json mcpError(const string& msg) {
    Json r = mcpText(msg);
    r["isError"] = true;
    return r;
}

Json mcpImage(const vector<unsigned char>& jpg, const Json& meta) {
    return Json{{"content", Json::array({
        Json{{"type", "image"}, {"data", toBase64(jpg)}, {"mimeType", "image/jpeg"}},
        Json{{"type", "text"}, {"text", meta.dump()}}})}};
}

// A venue started with --no-screenshots says screenshots=false in its
// heartbeat records' header (no heartbeat yet = images allowed). The venue
// enforces the refusal itself; the server only uses this to answer clearly
// instead of relaying a request that will be refused, and to skip stored images.
const char* const kNoScreenshotsMsg =
    "this app does not send screenshots (--no-screenshots at the venue)";

bool sendsNoImages(const AppState& st) {
    return !st.screenshots;
}

bool appSendsNoImages(const string& id) {
    lock_guard<mutex> lock(g_appsMutex);
    auto it = g_apps.find(id);
    if (it == g_apps.end()) return false;
    return sendsNoImages(it->second);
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
bool touchLiveView(AppState& st, const LiveView& v, chrono::steady_clock::time_point now) {
    st.watchedUntil = now + chrono::seconds(kWatchedSec);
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
        st.liveViewers.erase(v.viewer);
        st.liveFocus.erase(v.viewer);
        return false;
    }
    st.liveWantedUntil = now + chrono::seconds(kLiveWantedSec);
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
bool keepLiveStream(AppState& st, const string& viewer, int openW, chrono::steady_clock::time_point now) {
    if (liveViewerIdle(st, viewer, now)) {
        st.liveViewers.erase(viewer);
        st.liveFocus.erase(viewer);
        return false;
    }
    st.liveWantedUntil = now + chrono::seconds(kLiveWantedSec);
    st.watchedUntil = now + chrono::seconds(kWatchedSec);
    auto until = now + chrono::seconds(kLiveWantedSec);
    if (auto it = st.liveViewers.find(viewer); it != st.liveViewers.end()) it->second.until = until;
    else if (openW > 0 && st.liveViewers.size() < kMaxLiveViewers) st.liveViewers[viewer] = AppState::LiveViewer{openW, until};
    if (auto f = st.liveFocus.find(viewer); f != st.liveFocus.end() &&
        now - f->second.seen <= chrono::milliseconds(kLiveFocusMs))
        f->second.seen = now;
    return true;
}

// Format an agent-relay reply as an MCP result. The agent folds app image
// blocks into {data, mimeType, ...}; unfold back into a real image block so
// the AI sees the picture. (Shared by app_call and approved-call execution.)
Json mcpFromRelay(const Json& r, const string& failMsg) {
    if (!r.value("ok", false)) return mcpError(r.value("error", failMsg));
    Json result = r["result"];
    if (result.is_object() && result.contains("data") && result.contains("mimeType") &&
        result["data"].is_string()) {
        Json meta = Json::object();
        for (auto key : {"width", "height"}) {
            if (result.contains(key)) meta[key] = result[key];
        }
        return Json{{"content", Json::array({
            Json{{"type", "image"}, {"data", result["data"]}, {"mimeType", result["mimeType"]}},
            Json{{"type", "text"}, {"text", meta.dump()}}})}};
    }
    return mcpJson(result);
}

// ---- approval queue mechanics ---------------------------------------------

string newApprovalId() {
    static mt19937_64 rng(random_device{}());
    static const char* hex = "0123456789abcdef";
    uniform_int_distribution<int> d(0, 15);
    string id = "ap-";
    for (int i = 0; i < 6; i++) id += hex[d(rng)];
    return id;
}

// Run an approved entry's action over the agent relay. MCP-shaped result.
Json execApproval(const string& id, const Approval& a) {
    if (a.action == "reboot") {
        Json r = g_agents.command(a.app, Json{{"action", "reboot"},
                                              {"by", a.requester() + " (approved by " + a.decidedBy + ")"}},
                                  0, id);
        return r.value("ok", false) ? mcpJson(r["result"])
                                    : mcpError(r.value("error", "reboot failed"));
    }
    if (a.action == "restart") {
        Json r = g_agents.command(a.app, Json{{"action", "restart"}});
        return r.value("ok", false) ? mcpJson(r["result"])
                                    : mcpError(r.value("error", "restart failed"));
    }
    Json r = g_agents.command(a.app, Json{{"action", "call"},
                                          {"tool", a.tool},
                                          {"args", a.args}});
    return mcpFromRelay(r, "tool call failed");
}

// Apply a human decision (dashboard or CLI). On approve, executes the action
// and stores its result on the entry; the execution runs outside the lock —
// the agent relay can take seconds — with status already "approved", so
// concurrent deciders are rejected by the status check.
bool decideApproval(const fs::path& dataDir, const string& id, bool approve,
                    const string& by, string* err) {
    Approval copy;
    {
        lock_guard<mutex> lock(g_approvalsMutex);
        auto it = g_approvals.find(id);
        if (it == g_approvals.end()) { *err = "unknown approval id"; return false; }
        auto& a = it->second;
        if (a.status != "pending") { *err = "already " + a.status; return false; }
        // An operator token can also sign in to the dashboard, so its requests
        // need someone else. An AI client's token (OAuth, requestedVia) works
        // on /mcp only and can never decide, so the operator who connected it may.
        if (by == a.requestedBy && a.requestedVia.empty()) {
            *err = "this was requested with your own operator token, so another operator has to decide it "
                   "(an AI client connected by signing in, without a token, can be approved by you)";
            return false;
        }
        if (time(nullptr) > a.expires) {
            a.status = "expired";
            flushApprovals(dataDir);
            *err = "expired";
            return false;
        }
        a.status = approve ? "approved" : "denied";
        a.decidedBy = by;
        if (!approve) { flushApprovals(dataDir); return true; }
        copy = a;
    }
    logNotice("anchorbolt") << "approval " << id << " approved by " << by
                            << " -> executing " << copy.action << " on " << copy.app;
    Json result = execApproval(id, copy);
    {
        lock_guard<mutex> lock(g_approvalsMutex);
        auto it = g_approvals.find(id);
        if (it != g_approvals.end()) it->second.result = result;
        flushApprovals(dataDir);
    }
    return true;
}

// Public view of one entry (no args echo — they can be large).
Json approvalJson(const string& id, const Approval& a) {
    int64_t now = time(nullptr);
    Json e = {{"id", id}, {"app", a.app}, {"action", a.action},
              {"requestedBy", a.requestedBy}, {"status", a.status},
              {"ageSec", now - a.created},
              {"expiresInSec", a.status == "pending" ? a.expires - now : 0}};
    if (!a.requestedVia.empty()) e["requestedVia"] = a.requestedVia;
    if (!a.tool.empty()) e["tool"] = a.tool;
    if (!a.decidedBy.empty()) e["decidedBy"] = a.decidedBy;
    return e;
}

// Queue a mutating call and give a human a short window to decide before the
// MCP call returns: many approvals happen within seconds of the request when
// someone is at the dashboard. Undecided after ~20s -> a pending ticket the
// caller polls with get_approval.
Json enqueueApproval(const fs::path& dataDir, Approval a) {
    a.created = time(nullptr);
    a.expires = a.created + g_approvalTtlSec;
    string id;
    {
        lock_guard<mutex> lock(g_approvalsMutex);
        do { id = newApprovalId(); } while (g_approvals.count(id));
        g_approvals[id] = a;
        flushApprovals(dataDir);
    }
    logNotice("anchorbolt") << "approval " << id << " queued: " << a.action
                            << " on " << a.app << " (by " << a.requester() << ")";
    serveNotify(dataDir, a.app, "approval",
                (a.action == "call" ? "call " + token::plainName(a.tool) : a.action) +
                " requested by " + a.requester() + " (" + id +
                ") - approve on the dashboard or `anchorbolt-server approvals`");
    for (int i = 0; i < 40 && !g_stop; i++) {
        this_thread::sleep_for(chrono::milliseconds(500));
        lock_guard<mutex> lock(g_approvalsMutex);
        auto it = g_approvals.find(id);
        if (it == g_approvals.end()) break;
        const Approval& e = it->second;
        if (e.status == "denied")
            return mcpError("denied by " + e.decidedBy);
        if (e.status == "expired") break;
        // approved: the result lands right after execution finishes.
        if (e.status == "approved" && !e.result.is_null()) return e.result;
    }
    lock_guard<mutex> lock(g_approvalsMutex);
    auto it = g_approvals.find(id);
    Json ticket = (it != g_approvals.end()) ? approvalJson(id, it->second)
                                            : Json{{"id", id}, {"status", "pending"}};
    ticket["note"] = "awaiting human approval (dashboard or `anchorbolt-server approvals`); "
                     "poll get_approval with this id";
    return mcpJson(ticket);
}

// Minimal in-memory ZIP writer (STORE / no compression). The payload is logs +
// already-compressed JPEGs, so deflate would buy almost nothing and a real zip
// library would be a heavy dependency — a stored archive opens on every OS.
struct ZipWriter {
    string buf;
    struct Ent { string name; uint32_t crc, size, offset; };
    vector<Ent> ents;
    static uint32_t crc32(const string& s) {
        static uint32_t T[256];
        static bool init = false;
        if (!init) {
            for (uint32_t i = 0; i < 256; i++) {
                uint32_t c = i;
                for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
                T[i] = c;
            }
            init = true;
        }
        uint32_t c = 0xFFFFFFFFu;
        for (unsigned char ch : s) c = T[(c ^ ch) & 0xFF] ^ (c >> 8);
        return c ^ 0xFFFFFFFFu;
    }
    static void put16(string& b, uint16_t v) { b += char(v & 0xFF); b += char((v >> 8) & 0xFF); }
    static void put32(string& b, uint32_t v) {
        b += char(v & 0xFF); b += char((v >> 8) & 0xFF);
        b += char((v >> 16) & 0xFF); b += char((v >> 24) & 0xFF);
    }
    void add(const string& name, const string& data) {
        Ent e{name, crc32(data), (uint32_t)data.size(), (uint32_t)buf.size()};
        put32(buf, 0x04034b50); put16(buf, 20); put16(buf, 0); put16(buf, 0);  // ver, flags, store
        put16(buf, 0); put16(buf, 0x21);                                       // dummy time/date (1980-01-01)
        put32(buf, e.crc); put32(buf, e.size); put32(buf, e.size);
        put16(buf, (uint16_t)name.size()); put16(buf, 0);
        buf += name; buf += data;
        ents.push_back(std::move(e));
    }
    string finish() {
        uint32_t cdStart = (uint32_t)buf.size();
        for (auto& e : ents) {
            put32(buf, 0x02014b50); put16(buf, 20); put16(buf, 20); put16(buf, 0); put16(buf, 0);
            put16(buf, 0); put16(buf, 0x21); put32(buf, e.crc); put32(buf, e.size); put32(buf, e.size);
            put16(buf, (uint16_t)e.name.size()); put16(buf, 0); put16(buf, 0);  // name, extra, comment len
            put16(buf, 0); put16(buf, 0); put32(buf, 0);                        // disk, internal, external attrs
            put32(buf, e.offset); buf += e.name;
        }
        uint32_t cdSize = (uint32_t)buf.size() - cdStart;
        put32(buf, 0x06054b50); put16(buf, 0); put16(buf, 0);
        put16(buf, (uint16_t)ents.size()); put16(buf, (uint16_t)ents.size());
        put32(buf, cdSize); put32(buf, cdStart); put16(buf, 0);
        return buf;
    }
};

// Which command group a fleet MCP tool needs ("" = none: stored data only).
string toolCommandGroup(const string& name) {
    if (name == "restart_app") return "restart";
    if (name == "reboot_machine") return "reboot";
    if (name == "app_list_tools" || name == "app_call") return "call";
    return "";
}

Json fleetToolsList() {
    auto tool = [](const char* name, const char* desc, Json props, Json required) {
        string d = desc;
        string group = toolCommandGroup(name);
        if (!group.empty() && !groupAllowed(group))
            d = "NOT AVAILABLE on this server: " + commandRefusal(group) + ". " + d;
        return Json{{"name", name}, {"description", d},
                    {"inputSchema", Json{{"type", "object"},
                                         {"properties", props},
                                         {"required", required}}}};
    };
    Json appArg = Json{{"app", {{"type", "string"}, {"description", "App id as shown by list_apps"}}}};
    Json tools = Json::array();
    tools.push_back(tool("list_apps",
        "All apps this fleet server knows: id, live (venue reachable for commands), seconds since the venue last reported, unacked incident count, and, for those the app reports, the latest fps, uptime, memory and git commit (left out when it does not).",
        Json::object(), Json::array()));
    tools.push_back(tool("search_logs",
        "Case-insensitive substring search over an app's stored log lines (app log + supervisor events), newest day first. Great for 'what happened last night': try queries like ERROR, unresponsive, restarting, [update]. Lines start with the time this server got them; a time inside the text is the venue's own clock.",
        Json{{"app", appArg["app"]},
             {"query", {{"type", "string"}, {"description", "Substring to match (case-insensitive). Empty matches everything."}}},
             {"days", {{"type", "integer"}, {"description", "How many recent days of files to scan (default 7)"}}},
             {"limit", {{"type", "integer"}, {"description", "Max matching lines returned (default 100)"}}}},
        Json::array({"app"})));
    tools.push_back(tool("tail_logs",
        "The last N stored log lines for an app (app log + supervisor events interleaved as received). Lines start with the time this server got them; a time inside the text is the venue's own clock.",
        Json{{"app", appArg["app"]},
             {"lines", {{"type", "integer"}, {"description", "Line count (default 50)"}}}},
        Json::array({"app"})));
    tools.push_back(tool("get_events",
        "Recent supervisor/app events for an app (restart/up/down/update/stop/alert) from the event store, newest first - the same list the dashboard shows.",
        Json{{"app", appArg["app"]},
             {"limit", {{"type", "integer"}, {"description", "Max events (default 50)"}}}},
        Json::array({"app"})));
    tools.push_back(tool("get_health_history",
        "Recent heartbeat entries for an app (timestamped health snapshots: machine memory and, when the app reports them, fps, uptimeSec, rssBytes and custom status values). Thinned to at most `entries` evenly spaced samples from today's records.",
        Json{{"app", appArg["app"]},
             {"entries", {{"type", "integer"}, {"description", "Max samples returned (default 60)"}}}},
        Json::array({"app"})));
    tools.push_back(tool("list_screenshots",
        "Stored thumbnail timestamps for an app (names are YYYYMMDD-HHMMSS). Recent 24h is complete; older thins to one per hour.",
        Json{{"app", appArg["app"]},
             {"day", {{"type", "string"}, {"description", "Filter to one day, YYYYMMDD (default: all)"}}}},
        Json::array({"app"})));
    tools.push_back(tool("get_screenshot",
        "A stored thumbnail as an image. Omit `at` for the latest; pass a name from list_screenshots (or a prefix like 20260716-03) to see what the installation looked like at that moment. Apps started with --no-screenshots send no images; for them this returns an error.",
        Json{{"app", appArg["app"]},
             {"at", {{"type", "string"}, {"description", "Timestamp name or prefix (default: latest)"}}}},
        Json::array({"app"})));
    tools.push_back(tool("restart_app",
        "Restart the app via its supervisor (operator role). The venue takes at most one remote restart "
        "per 60 s. Mutating: queues for human approval - "
        "the call waits ~20s for a decision, then returns a pending ticket to poll with get_approval.",
        Json{{"app", appArg["app"]}}, Json::array({"app"})));
    tools.push_back(tool("reboot_machine",
        "Reboot the venue machine the app runs on (operator role). The venue refuses unless autostart "
        "is set up for the app (so it comes back) and it was not started with --deny-reboot. Mutating: "
        "queues for human approval - the call waits ~20s for a decision, then returns a pending ticket "
        "to poll with get_approval.",
        Json{{"app", appArg["app"]}}, Json::array({"app"})));
    tools.push_back(tool("get_approval",
        "Status of a queued mutating call by ticket id. Returns the execution result once approved, "
        "an error if denied/expired, or the pending ticket while a human is deciding.",
        Json{{"id", {{"type", "string"}, {"description", "Ticket id (ap-xxxxxx) from the pending response"}}}},
        Json::array({"id"})));
    tools.push_back(tool("app_list_tools",
        "List the app's OWN MCP tools via the live agent passthrough (tc_* standard tools plus any custom ones the app registered).",
        Json{{"app", appArg["app"]}}, Json::array({"app"})));
    tools.push_back(tool("app_call",
        "Call one of the app's own MCP tools through the agent passthrough. Read-only tc_get_* tools relay instantly; anything else needs the operator role AND queues for human approval (waits ~20s, then returns a ticket for get_approval). Image results come back as images.",
        Json{{"app", appArg["app"]},
             {"tool", {{"type", "string"}, {"description", "Tool name from app_list_tools"}}},
             {"args", {{"type", "object"}, {"description", "Tool arguments (optional)"}}}},
        Json::array({"app", "tool"})));
    return Json{{"tools", tools}};
}

// The `instructions` of the initialize result: what this server is, how to
// use the tools, and where tool calls and their results go. Keep the notice
// true to the code: direct calls live only in AgentChannel's outbox and the
// waiting promise; a queued approval is kept in state/approvals.json.
string fleetInstructions() {
    string s =
        "AnchorBolt fleet server: monitors and supervises TrussC apps running on venue machines.\n"
        "Start with list_apps for app ids and their state.\n"
        "Stored data: search_logs, tail_logs, get_events, get_health_history, list_screenshots, "
        "get_screenshot.\n"
        "Times are this server's local time, with its UTC offset.\n";
    if (groupAllowed("call"))
        s += "Live, through the venue (the app must be live): app_list_tools lists the app's own MCP "
             "tools; app_call calls one of them (tc_get_* tools are read-only).\n";
    // Name only the tools this server sends commands for (the others say
    // NOT AVAILABLE in their description).
    string mutating, off;
    auto add = [](string& list, const char* what) { list += (list.empty() ? "" : ", ") + string(what); };
    add(groupAllowed("restart") ? mutating : off, "restart_app");
    add(groupAllowed("reboot") ? mutating : off, "reboot_machine");
    if (groupAllowed("call")) add(mutating, "app_call to tools other than tc_get_*");
    else add(off, "app_list_tools, app_call");
    if (!off.empty()) s += "Not available on this server: " + off + ".\n";
    if (!mutating.empty() && g_autoApprove)
        s += "Need the operator role and run directly on this server (--auto-approve): " + mutating + ".\n";
    else if (!mutating.empty())
        s += "Need the operator role and queue for human approval: " + mutating +
             ". The call waits ~20 s, then returns a ticket (ap-xxxxxx) to poll with get_approval. "
             "You cannot approve your own request.\n";
    s += "\nNotice: tool calls and their results (including screenshots and app status) pass "
         "through this AnchorBolt server in plaintext, protected in transit only by the connection's "
         "TLS (when it is reached over HTTPS), are held in memory only until delivered, and are not written to the server's disk.";
    if (!g_autoApprove)
        s += " Exception: a call queued for approval is kept on the server's disk "
             "(state/approvals.json) with its arguments and, once approved, its result.";
    s += " Use only with a server you trust.";
    return s;
}

// rank: caller's role rank (3 in open mode). op: resolved operator for scope
// filtering (nullopt = open mode / full visibility). Returns an MCP result.
Json fleetToolCall(const fs::path& dataDir, const string& name, const Json& args,
                   int rank, const optional<token::Operator>& op) {
    auto appArg = [&]() { return args.value("app", ""); };

    if (name == "list_apps") {
        Json list = Json::array();
        auto now = chrono::steady_clock::now();
        string d = dataDir.string();
        lock_guard<mutex> lock(g_appsMutex);
        for (auto& [id, st] : g_apps) {
            if (!opSeesApp(op, d, id)) continue;  // out-of-scope apps stay hidden
            Json h = st.health;
            Json e = {{"id", id},
                      {"group", token::groupOf(d, id)},
                      {"live", g_agents.live(id)},
                      {"lastSeenSec", (int)chrono::duration<double>(now - st.lastSeen).count()},
                      {"unackedAlerts", st.unackedAlerts}};
            for (auto key : {"fps", "uptimeSec", "rssBytes", "privateBytes", "git", "version"}) {
                if (h.contains(key)) e[key] = h[key];
            }
            list.push_back(e);
        }
        return mcpJson(list);
    }

    // Poll a queued mutating call by ticket id (no app arg — the id names it).
    if (name == "get_approval") {
        string id = jsafe::str(args, "id");
        if (rank < 1) return mcpError("forbidden");
        lock_guard<mutex> lock(g_approvalsMutex);
        auto it = g_approvals.find(id);
        if (it == g_approvals.end()) return mcpError("unknown approval id '" + id + "'");
        const Approval& a = it->second;
        // Same visibility as the approvals list: out-of-scope apps look unknown.
        if (!opSeesApp(op, dataDir.string(), a.app))
            return mcpError("unknown approval id '" + id + "'");
        if (a.status == "approved" && !a.result.is_null()) return a.result;
        if (a.status == "denied") return mcpError("denied by " + a.decidedBy);
        if (a.status == "expired") return mcpError("approval expired undecided");
        return mcpJson(approvalJson(id, a));
    }

    string app = appArg();
    if (!validAppId(app)) return mcpError("missing or invalid 'app' (see list_apps)");
    // Out-of-scope apps 404-equivalent: don't leak that the app exists.
    if (!opSeesApp(op, dataDir.string(), app))
        return mcpError("unknown app '" + app + "' (see list_apps)");
    // Said before any approval is queued; command() refuses it regardless.
    if (string g = toolCommandGroup(name); !g.empty() && !groupAllowed(g))
        return mcpError(commandRefusal(g));

    if (name == "search_logs" || name == "tail_logs") {
        bool tailMode = (name == "tail_logs");
        string query = args.value("query", "");
        transform(query.begin(), query.end(), query.begin(), ::tolower);
        int days  = tailMode ? 1 : max(1, args.value("days", 7));
        int limit = tailMode ? max(1, args.value("lines", 50)) : max(1, args.value("limit", 100));
        vector<string> hits;
        auto files = dailyFiles(dataDir, app, "log-");
        for (size_t fi = 0; fi < files.size() && (int)fi < days && (int)hits.size() < limit; ++fi) {
            // Collect per file (oldest line first), then take from the END so
            // "newest first across days" works without loading everything.
            string date = files[fi].filename().string().substr(4, 10);
            vector<string> lines;
            istringstream in(lz4file::readDay(files[fi]));
            string line;
            while (getline(in, line)) {
                Json j;
                try { j = Json::parse(line); } catch (...) { continue; }
                string text = j.value("text", "");
                if (!query.empty()) {
                    string lower = text;
                    transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
                    if (lower.find(query) == string::npos) continue;
                }
                lines.push_back(withUtcOffset(date + " " + j.value("at", "")) + " [" + j.value("src", "app") + "] " + text);
            }
            for (auto it = lines.rbegin(); it != lines.rend() && (int)hits.size() < limit; ++it) {
                hits.push_back(*it);
            }
        }
        if (hits.empty()) return mcpText(tailMode ? "no stored log lines" : "no matches");
        string out;
        for (auto& h : hits) out += h + "\n";
        return mcpText(out);
    }

    if (name == "get_events") {
        int limit = max(1, args.value("limit", 50));
        vector<string> out;
        auto files = dailyFiles(dataDir, app, "alert-");
        for (size_t fi = 0; fi < files.size() && (int)out.size() < limit; ++fi) {
            vector<string> lines;
            istringstream in(lz4file::readDay(files[fi]));
            string line;
            while (getline(in, line)) {
                Json j;
                try { j = Json::parse(line); } catch (...) { continue; }
                lines.push_back(withUtcOffset(j.value("at", "")) + " [" + j.value("event", "alert") + "] " + j.value("text", ""));
            }
            for (auto it = lines.rbegin(); it != lines.rend() && (int)out.size() < limit; ++it) {
                out.push_back(*it);
            }
        }
        if (out.empty()) return mcpText("no events recorded");
        string text;
        for (auto& l : out) text += l + "\n";
        return mcpText(text);
    }

    if (name == "get_health_history") {
        int entries = max(1, args.value("entries", 60));
        auto files = dailyFiles(dataDir, app, "heartbeat-");
        if (files.empty()) return mcpText("no heartbeats recorded");
        vector<Json> all;
        istringstream in(lz4file::readDay(files[0]));
        string line;
        while (getline(in, line)) {
            try { all.push_back(Json::parse(line)); } catch (...) {}
        }
        if (all.empty()) return mcpText("no heartbeats recorded");
        Json out = Json::array();
        // Evenly spaced, ending with the newest.
        size_t n = min(all.size(), (size_t)entries);
        for (size_t i = 0; i < n; ++i) {
            Json& e = all[n == 1 ? all.size() - 1 : i * (all.size() - 1) / (n - 1)];
            if (string at = jsafe::str(e, "at"); !at.empty()) e["at"] = withUtcOffset(at);
            out.push_back(e);
        }
        return mcpJson(out);
    }

    if ((name == "list_screenshots" || name == "get_screenshot") && appSendsNoImages(app))
        return mcpError(kNoScreenshotsMsg);

    if (name == "list_screenshots") {
        string day = args.value("day", "");
        vector<string> names;
        error_code ec;
        for (auto& e : fs::directory_iterator(appContentDir(dataDir, app) / "thumbs", ec)) {
            string n = e.path().filename().string();
            if (n.size() == 19 && n.compare(15, 4, ".jpg") == 0) {
                string stamp = n.substr(0, 15);
                if (day.empty() || stamp.rfind(day, 0) == 0) names.push_back(stamp);
            }
        }
        sort(names.begin(), names.end());
        if (names.empty()) return mcpText("no screenshots stored");
        string out;
        for (auto& n : names) out += n + "\n";
        return mcpText(out);
    }

    if (name == "get_screenshot") {
        string at = args.value("at", "");
        vector<string> names;
        error_code ec;
        for (auto& e : fs::directory_iterator(appContentDir(dataDir, app) / "thumbs", ec)) {
            string n = e.path().filename().string();
            if (n.size() == 19 && n.compare(15, 4, ".jpg") == 0) names.push_back(n);
        }
        sort(names.begin(), names.end());
        if (names.empty()) return mcpError("no screenshots stored for '" + app + "'");
        string pick;
        if (at.empty()) {
            pick = names.back();
        } else {
            // newest name at or before/matching the prefix; else the closest after
            for (auto& n : names) {
                if (n.substr(0, at.size()) <= at) pick = n;
            }
            if (pick.empty()) pick = names.front();
        }
        ifstream in(appContentDir(dataDir, app) / "thumbs" / pick, ios::binary);
        vector<unsigned char> jpg((istreambuf_iterator<char>(in)), istreambuf_iterator<char>());
        if (jpg.empty()) return mcpError("could not read " + pick);
        return mcpImage(jpg, Json{{"app", app}, {"at", pick.substr(0, 15)}});
    }

    auto queue = [&](const char* action, const string& toolName, const Json& callArgs) {
        Approval a{app, action, toolName, callArgs, op ? op->name : "open"};
        if (op) a.requestedVia = op->via;
        return enqueueApproval(dataDir, a);
    };
    string by = op ? token::displayName(op->name, op->via) : "open";
    // What runs without an approval leaves its trace here.
    auto logDirect = [&](const string& what) {
        logNotice("anchorbolt") << what << " on " << app << " without approval (by " << by << ")";
    };

    if (name == "restart_app") {
        if (rank < 2) return mcpError("restart_app needs the operator role");
        if (!g_autoApprove) return queue("restart", "", Json::object());
        logDirect("restart");
        Json r = g_agents.command(app, Json{{"action", "restart"}});
        return r.value("ok", false) ? mcpJson(r["result"])
                                    : mcpError(r.value("error", "restart failed"));
    }

    if (name == "reboot_machine") {
        if (rank < 2) return mcpError("reboot_machine needs the operator role");
        if (!g_autoApprove) return queue("reboot", "", Json::object());
        logDirect("reboot");
        Json r = g_agents.command(app, Json{{"action", "reboot"}, {"by", by + " (fleet MCP)"}});
        return r.value("ok", false) ? mcpJson(r["result"])
                                    : mcpError(r.value("error", "reboot failed"));
    }

    if (name == "app_list_tools") {
        Json r = g_agents.command(app, Json{{"action", "list_tools"}});
        return r.value("ok", false) ? mcpJson(r["result"])
                                    : mcpError(r.value("error", "agent not reachable"));
    }

    if (name == "app_call") {
        string toolName = args.value("tool", "");
        if (toolName.empty()) return mcpError("'tool' is required (see app_list_tools)");
        // Read-only passthrough for viewers; anything else needs operator here.
        // App-side, a mutating tool exists only if the app registered it.
        if (toolName.rfind("tc_get_", 0) != 0 && rank < 2) {
            return mcpError("'" + toolName + "' is not read-only; it needs the operator role");
        }
        Json callArgs = args.value("args", Json::object());
        if (toolName.rfind("tc_get_", 0) != 0) {
            if (!g_autoApprove) return queue("call", toolName, callArgs);
            logDirect("call " + token::plainName(toolName));
        }
        Json r = g_agents.command(app, Json{{"action", "call"},
                                            {"tool", toolName},
                                            {"args", callArgs}});
        return mcpFromRelay(r, "tool call failed");
    }

    return mcpError("unknown tool '" + name + "'");
}

// Dashboard: one self-contained page, no external assets. Polls /api/apps and
// refreshes each card's thumbnail whenever its upload sequence changes.
// Clicking a card opens a detail view: live thumbnail, app-published status
// values, time-series graphs (fps / memory / mode=graph customs, fed by
// /api/history), and custom statusImage streams.
const char* kDashboardHtml = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>AnchorBolt</title>
<style>
  :root { color-scheme: dark; }
  * { box-sizing: border-box; }
  body { margin: 0; background: #16181d; color: #d4d7dd;
         font: 14px/1.5 -apple-system, "Segoe UI", Roboto, sans-serif; }
  header { display: flex; align-items: baseline; gap: 12px;
           padding: 14px 20px; border-bottom: 1px solid #2a2e36; }
  header h1 { margin: 0; font-size: 17px; font-weight: 600; letter-spacing: .03em; }
  header .sub { color: #7d838e; font-size: 12px; }
  #grid { display: grid; gap: 16px; padding: 20px;
          grid-template-columns: repeat(auto-fill, minmax(320px, 1fr)); }
  .card { background: #1e2128; border: 1px solid #2a2e36; border-radius: 10px;
          overflow: hidden; cursor: pointer; }
  .card:hover { border-color: #3d4450; }
  .card.stale { border-color: #7a3030; }
  .card.stale .thumbWrap img { filter: blur(3px) brightness(.4) grayscale(.4); }
  .offlay { position: absolute; inset: 0; display: flex; flex-direction: column;
            align-items: center; justify-content: center; gap: 3px; text-align: center;
            padding: 8px; text-shadow: 0 1px 4px #000; }
  .offlay[hidden] { display: none; }
  .offlay .who { font-weight: 600; font-size: 15px; color: #eceff3; }
  .offlay .ago { font-size: 12px; color: #ff9a8a; }
  .thumbWrap { position: relative; aspect-ratio: 16 / 10; background: #0e0f12; }
  .thumbWrap img { position: absolute; inset: 0; width: 100%; height: 100%;
                   object-fit: contain; }
  .thumbWrap .none { position: absolute; inset: 0; display: flex;
                     align-items: center; justify-content: center;
                     color: #4a4f59; font-size: 12px; }
  .meta { padding: 10px 14px; display: flex; flex-direction: column; gap: 3px; }
  .meta .name { font-weight: 600; overflow: hidden; text-overflow: ellipsis;
                white-space: nowrap; min-width: 0; }
  .meta .name .label { overflow: hidden; text-overflow: ellipsis; }
  .meta .stats { color: #7d838e; font-size: 12px; white-space: nowrap;
                 overflow: hidden; text-overflow: ellipsis; }
  .abadge { background: #4a1d1d; color: #ff8a80; border: 1px solid #7a3030;
            border-radius: 10px; font-size: 11px; padding: 0 8px; flex: none;
            margin-left: 6px; }
  /* Group tag: plain muted text ("[test] Name") reading as part of the name —
     same font and size as the name (inherited), only the color dims. A boxed
     capsule read as a clickable button, which it is not. */
  .gbadge { color: #7d838e; flex: none; margin-right: 6px; }
  #dGroup { font-size: 16px; font-weight: bold; }  /* match the h2 beside it */
  #dEvWrap { background: #101216; border: 1px solid #262b34; border-radius: 8px; }
  #dEvHead { display: flex; align-items: center; gap: 10px; padding: 8px 12px;
             border-bottom: 1px solid #21252d; }
  #dEvHead .glabel { font-size: 12px; color: #9aa3b2; flex: 1; }
  #dAckBtn { background: #191c22; color: #9aa3b2; border: 1px solid #2a2e36;
             border-radius: 5px; font-size: 12px; padding: 2px 12px; cursor: pointer; }
  #dAckBtn:hover { color: #d4d7dd; }
  #dEvents { max-height: 180px; overflow-y: auto; padding: 6px 0;
             font: 12px/1.6 ui-monospace, "SF Mono", Menlo, monospace; }
  #dEvents .ev { padding: 0 12px; white-space: pre-wrap; word-break: break-all; }
  #dEvents .ev .lt { color: #565c66; margin-right: 8px; }
  #dEvents .ev .tag { display: inline-block; min-width: 52px; margin-right: 8px;
                      font-weight: 600; }
  .ev-restart .tag, .ev-down .tag, .ev-alert .tag { color: #ff8a80; }
  .ev-restart.asked .tag { color: #79b8ff; }
  .ev-up .tag     { color: #4ecb71; }
  .ev-update .tag { color: #79b8ff; }
  .ev-stop .tag   { color: #8d939e; }
  .dot { display: inline-block; width: 8px; height: 8px; border-radius: 50%;
         margin-right: 6px; background: #3fb950; vertical-align: baseline;
         flex: none; }
  .stale .dot, .dot.bad { background: #f85149; }
  #empty { color: #4a4f59; text-align: center; padding: 80px 20px; }
  /* Header capsules share one box so their heights line up exactly. */
  #addDevice, #shareBadge, #apprBtn, #gearBtn, #logoutBtn { background: none; border: 1px solid #2a2e36;
      color: #7d838e; border-radius: 5px; font-size: 11px; height: 24px;
      padding: 0 10px; box-sizing: border-box; display: inline-flex;
      align-items: center; gap: 5px; cursor: pointer; }
  #addDevice:hover, #shareBadge:hover, #apprBtn:hover, #gearBtn:hover, #logoutBtn:hover { color: #d4d7dd; }
  #addDevice[hidden], #shareBadge[hidden], #apprBtn[hidden], #gearBtn[hidden], #logoutBtn[hidden] { display: none; }
  #shareBadge { color: #8fd0ff; border-color: #2c495f; }
  #apprBtn { color: #e3b341; border-color: #55482a; }
  #apprPanel { position: fixed; top: 52px; right: 16px; width: 440px;
      max-height: 60vh; overflow-y: auto; background: #16181d;
      border: 1px solid #2a2e36; border-radius: 10px; padding: 4px 0;
      box-shadow: 0 10px 40px rgba(0,0,0,.5); z-index: 60; }
  #apprPanel[hidden] { display: none; }
  .apRow { display: flex; flex-wrap: wrap; align-items: center; gap: 8px; padding: 8px 14px;
           font-size: 12px; }
  .apRow + .apRow { border-top: 1px solid #21252d; }
  .apRow .what { flex: 1; min-width: 0; overflow: hidden;
                 text-overflow: ellipsis; white-space: nowrap; }
  .apRow .who, .apRow .st { color: #7d838e; flex: none; }
  .apRow button { border-radius: 5px; font-size: 11px; padding: 3px 10px;
                  cursor: pointer; flex: none; }
  .apRow .ok { background: #1a2f22; color: #4ecb71; border: 1px solid #2b4a35; }
  .apRow .no { background: #33251a; color: #e0a06a; border: 1px solid #55402c; }
  .apRow .err { flex-basis: 100%; color: #e0a06a; }
  .apRow.done { opacity: .55; }
  #login { position: fixed; inset: 0; background: #16181d; z-index: 100;
           display: flex; align-items: center; justify-content: center; }
  #login[hidden] { display: none; }
  #loginBox { display: flex; flex-direction: column; gap: 12px; width: 320px; }
  #loginBox h2 { margin: 0 0 4px; font-size: 18px; text-align: center;
                 letter-spacing: .04em; }
  #loginTok { background: #1e2128; border: 1px solid #2a2e36; border-radius: 6px;
              color: #d4d7dd; padding: 9px 12px; font-size: 14px; outline: none; }
  #loginTok:focus { border-color: #3d4450; }
  #loginBtn { background: #1c2a3a; color: #79b8ff; border: 1px solid #2c405a;
              border-radius: 6px; font-size: 14px; padding: 8px; cursor: pointer; }
  #loginBtn:hover { background: #223449; }
  #loginErr { color: #ff8a80; font-size: 12px; text-align: center; min-height: 16px; }

  /* ---- detail view ---- */
  #detail { position: fixed; inset: 0; background: rgba(10,11,14,.75);
            display: flex; align-items: flex-start; justify-content: center;
            padding: 4vh 16px; overflow-y: auto; z-index: 10; }
  #detail[hidden] { display: none; }
  #dPanel { background: #1b1e24; border: 1px solid #323844; border-radius: 12px;
            width: min(860px, 100%); margin-bottom: 4vh; }
  .dhead { display: flex; flex-direction: column; gap: 8px; padding: 14px 18px;
           border-bottom: 1px solid #2a2e36; }
  .dTitleRow { display: flex; align-items: center; gap: 8px; }
  .dTitleRow h2 { margin: 0; font-size: 16px; flex: 1; min-width: 0;
                  overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .dBtnRow { display: flex; gap: 8px; }
  .dBtnRow[hidden] { display: none; }
  .dStatusRow .stats { color: #7d838e; font-size: 12px;
                       overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  #dClose { background: none; border: none; color: #7d838e; font-size: 22px;
            cursor: pointer; padding: 0 4px; line-height: 1; }
  #dClose:hover { color: #d4d7dd; }
  .dbody { padding: 18px; display: flex; flex-direction: column; gap: 18px; }
  #dThumbWrap { aspect-ratio: 16 / 10; background: #0e0f12; border-radius: 8px;
                position: relative; overflow: hidden; max-height: 380px; }
  #dThumbWrap img { position: absolute; inset: 0; width: 100%; height: 100%;
                    object-fit: contain; }
  #dScrubWrap { display: flex; align-items: center; gap: 8px; margin-top: 6px; }
  #dScrubWrap[hidden] { display: none; }
  /* --no-screenshots venue: no thumbnail area at all (the status row says why) */
  #dPanel.noimg #dThumbWrap, #dPanel.noimg #dScrubWrap { display: none; }
  #dScrub { flex: 1; accent-color: #58a6ff; cursor: pointer; }
  #dScrubPlay { background: #191c22; color: #9aa3b2; border: 1px solid #2a2e36;
                border-radius: 5px; font-size: 11px; padding: 2px 9px; cursor: pointer; flex: none; }
  #dScrubPlay:hover { color: #d4d7dd; }
  #dScrubTime { font: 11px ui-monospace, Menlo, monospace; color: #9aa3b2;
                flex: none; min-width: 108px; text-align: right;
                background: #191c22; border: 1px solid #2a2e36; border-radius: 5px;
                padding: 2px 7px; }
  #dScrubTime.live { color: #3fb950; border-color: #2b4a35; }
  #dValues { display: flex; flex-wrap: wrap; gap: 8px; }
  #dValues:empty { display: none; }
)HTML"
R"HTML(  .chip { background: #242832; border: 1px solid #323844; border-radius: 6px;
          padding: 4px 10px; font-size: 13px; }
  .chip b { color: #9aa3b2; font-weight: 500; margin-right: 6px; }
  .graph { background: #14161b; border: 1px solid #262b34; border-radius: 8px;
           padding: 10px 12px 6px; }
  .graph .glabel { display: flex; justify-content: space-between;
                   font-size: 12px; color: #9aa3b2; margin-bottom: 4px; }
  .graph .gval { color: #d4d7dd; font-weight: 600; }
  .graph canvas { width: 100%; height: 88px; display: block; }
  #dGraphs { display: flex; flex-direction: column; gap: 10px; }
  #dImages { display: grid; gap: 12px;
             grid-template-columns: repeat(auto-fill, minmax(240px, 1fr)); }
  #dImages:empty { display: none; }
  #dImages figure { margin: 0; background: #14161b; border: 1px solid #262b34;
                    border-radius: 8px; overflow: hidden; }
  #dImages img { width: 100%; display: block; }
  #dImages figcaption { padding: 6px 10px; font-size: 12px; color: #9aa3b2; }
  .sectionTitle { font-size: 12px; color: #6b727e; text-transform: uppercase;
                  letter-spacing: .08em; margin: 0 0 -8px; }
  #dLogWrap { background: #101216; border: 1px solid #262b34; border-radius: 8px; }
  #dLogHead { display: flex; align-items: center; gap: 10px; padding: 8px 12px;
              border-bottom: 1px solid #21252d; }
  #dLogHead .glabel { font-size: 12px; color: #9aa3b2; flex: none; }
  #dLogFilter { flex: 1; background: #191c22; border: 1px solid #2a2e36;
                border-radius: 5px; color: #d4d7dd; font-size: 12px;
                padding: 3px 8px; outline: none; min-width: 60px; }
  #dLogFilter:focus { border-color: #3d4450; }
  #dLogErr { background: #191c22; color: #7d838e; border: 1px solid #2a2e36;
             border-radius: 5px; font-size: 12px; padding: 3px 10px;
             cursor: pointer; flex: none; }
  #dLogErr.on { background: #4a1d1d; color: #ff8a80; border-color: #7a3030; }
  #dLogHead select { background: #191c22; color: #9aa3b2; border: 1px solid #2a2e36;
                     border-radius: 5px; font-size: 12px; padding: 3px 6px;
                     cursor: pointer; flex: none; max-width: 130px; }
  #dLogHead select:hover { color: #d4d7dd; }
  #dLog { height: 260px; overflow-y: auto; padding: 6px 0;
          font: 11px/1.55 ui-monospace, "SF Mono", Menlo, monospace; }
  #dLog .ll { padding: 0 12px; white-space: pre-wrap; word-break: break-all;
              color: #aeb4bf; }
  #dLog .ll.err  { color: #ff8a80; }
  #dLog .ll.warn { color: #e3b341; }
  #dLog .ll.sup  { color: #7ea6d9; }
  #dLog .ll .lt  { color: #565c66; margin-right: 8px; }
  #dLog .empty   { color: #4a4f59; padding: 12px; }
  /* View actions (safe): Screenshot, Live — blue (see #dLiveBtn below). */
  #dShot { background: #1c2a3a; color: #79b8ff; border: 1px solid #2c405a;
           border-radius: 6px; font-size: 12px; padding: 4px 12px;
           cursor: pointer; flex: none; }
  #dShot:hover { background: #223449; }
  #dShot:disabled { opacity: .45; cursor: default; }
  #dShot[hidden] { display: none; }
  /* Mutating actions (all risky): Update, Roll back, Restart — orange. */
  #dUpdate, #dRollback, #dRestart, #dReboot, #dRebootGo {
              background: #33251a; color: #e0a06a; border: 1px solid #55402c;
              border-radius: 6px; font-size: 12px; padding: 4px 12px;
              cursor: pointer; flex: none; }
  #dUpdate:hover, #dRollback:hover, #dRestart:hover, #dReboot:hover, #dRebootGo:hover { background: #40301f; }
  #dUpdate:disabled, #dRollback:disabled, #dRestart:disabled, #dReboot:disabled,
  #dRebootGo:disabled { opacity: .45; cursor: default; }
  /* In-page confirmation for the machine reboot. */
  #dRebootAsk { display: flex; align-items: center; gap: 8px; flex-wrap: wrap;
                background: #261c14; border: 1px solid #55402c; border-radius: 6px;
                padding: 6px 10px; font-size: 12px; color: #e0c0a0; }
  #dRebootAsk[hidden] { display: none; }
  #dRebootAsk span { flex: 1; min-width: 200px; }
  #dRebootNo { background: none; color: #7d838e; border: 1px solid #323844;
               border-radius: 6px; font-size: 12px; padding: 4px 12px; cursor: pointer; }
  #dConsole { background: #101216; border: 1px solid #262b34; border-radius: 8px;
              padding: 10px 12px; display: flex; flex-direction: column; gap: 8px; }
  #dConsole .row { display: flex; gap: 8px; }
  #dTool { background: #191c22; border: 1px solid #2a2e36; border-radius: 5px;
           color: #d4d7dd; font-size: 12px; padding: 4px 8px; flex: 1; min-width: 0; }
  #dArgs { background: #191c22; border: 1px solid #2a2e36; border-radius: 5px;
           color: #d4d7dd; padding: 4px 8px; flex: 2; min-width: 0;
           font: 11px ui-monospace, Menlo, monospace; }
  #dRun { background: #1c2a3a; color: #79b8ff; border: 1px solid #2c405a;
          border-radius: 5px; font-size: 12px; padding: 4px 14px; cursor: pointer; }
  #dRun:hover { background: #223449; }
  #dResult { margin: 0; max-height: 180px; overflow: auto; color: #aeb4bf;
             font: 11px/1.5 ui-monospace, Menlo, monospace; white-space: pre-wrap;
             word-break: break-all; }
  #dResult:empty { display: none; }
  #dResult.err { color: #ff8a80; }
  #dLiveBtn { background: #1c2a3a; color: #79b8ff; border: 1px solid #2c405a;
              border-radius: 6px; font-size: 12px; padding: 4px 12px;
              cursor: pointer; flex: none; }
  #dLiveBtn:hover { background: #223449; }
  #dLiveBtn.on { background: #2c405a; color: #cfe6ff; }
  #dLiveWrap[hidden] { display: none; }
  #dLiveBar { display: flex; align-items: center; gap: 10px; margin-bottom: 8px;
              font-size: 12px; color: #9aa3b2; }
  #dLiveStatus { flex: 1; color: #7d838e; }
  #dCtlToggle { display: inline-flex; align-items: center; gap: 5px;
                color: #e0a06a; cursor: pointer; user-select: none; }
  #dCtlToggle[hidden] { display: none; }
  #dLiveClose, #dLiveExpand, #dLiveFull {
                background: none; color: #7d838e; border: 1px solid #323844;
                border-radius: 5px; font-size: 12px; padding: 3px 10px; cursor: pointer; }
  #dLiveClose:hover, #dLiveExpand:hover, #dLiveFull:hover { color: #d4d7dd; }
  #dLiveFull[hidden] { display: none; }
  /* width:100% keeps the panel's width when max-height caps the height
     (aspect-ratio alone would narrow the box to match). */
  #dLiveStage { position: relative; width: 100%; aspect-ratio: 16 / 10; background: #0e0f12;
                border-radius: 8px; overflow: hidden; max-height: 460px;
                display: flex; align-items: center; justify-content: center; }
  #dLiveImg { max-width: 100%; max-height: 100%; object-fit: contain;
              outline: none; display: block; }
  /* touch-action:none on the img blocks the browser's gesture handling
     (scroll/pinch) so a touchscreen drag reaches the remote-control JS
     instead of panning the page. Only in ctl mode so passive viewing on
     mobile keeps its native scroll. */
  #dLiveStage.ctl #dLiveImg { cursor: crosshair; touch-action: none; }
  /* The full-resolution crop around the mouse, over the frame; clicks go
     through it to the frame. */
  #dLiveCrop { position: absolute; left: 0; top: 0; pointer-events: none; display: block; }
  #dLiveCrop[hidden] { display: none; }
  /* Expanded: the live view covers the browser window (and the screen in
     fullscreen). The bar floats over the top of the frame so the frame can
     use the whole window; only its controls take the pointer. */
  #dLiveWrap.expanded { position: fixed; inset: 0; z-index: 30; background: #050608; }
  #dLiveWrap.expanded #dLiveBar { position: absolute; left: 0; right: 0; top: 0; z-index: 2;
                                  margin: 0; padding: 8px 14px; pointer-events: none;
                                  background: linear-gradient(rgba(5,6,8,.85), rgba(5,6,8,0)); }
  #dLiveWrap.expanded #dLiveBar > * { pointer-events: auto; }
  #dLiveWrap.expanded #dLiveBar > #dLiveStatus, #dLiveWrap.expanded #dLiveBar > .glabel { pointer-events: none; }
  #dLiveWrap.expanded #dLiveStage { height: 100%; aspect-ratio: auto; max-height: none; border-radius: 0; }
  #dLiveStage.ctl { outline: 2px solid #55402c; outline-offset: -2px; }
  /* The live mode switch (Speed / Balanced / Detail) and who picked it. */
  #dLiveModes { display: inline-flex; border: 1px solid #323844; border-radius: 5px; overflow: hidden; flex: none; }
  #dLiveModes[hidden], #dLiveModeBy[hidden] { display: none; }
  #dLiveModes button { background: none; color: #7d838e; border: 0; font-size: 12px;
                       padding: 3px 9px; cursor: pointer; }
  #dLiveModes button + button { border-left: 1px solid #323844; }
  #dLiveModes button:hover { color: #d4d7dd; }
  #dLiveModes button.on { background: #2c405a; color: #cfe6ff; }
  #dLiveModeBy { color: #5d636e; font-size: 11px; white-space: nowrap; }
  /* Paused after the idle limit: over the frame, a click resumes. */
  #dLivePaused { position: absolute; inset: 0; z-index: 3; display: flex; align-items: center;
                 justify-content: center; text-align: center; padding: 16px;
                 background: rgba(8,9,12,.78); color: #d4d7dd; font-size: 14px; cursor: pointer; }
  #dLivePaused[hidden] { display: none; }
  /* A click before the app's window size is known: not sent, says so. */
  #dLiveWait { position: absolute; top: 10px; left: 50%; transform: translateX(-50%); z-index: 2;
               pointer-events: none; background: rgba(8,9,12,.85); color: #d4d7dd; font-size: 12px;
               padding: 4px 10px; border-radius: 5px; white-space: nowrap; }
  #dLiveWait[hidden] { display: none; }
)HTML"
R"HTML(
  /* ---- wall tabs (per-group filtering) ---- */
  #tabs { display: flex; flex-wrap: wrap; gap: 6px; padding: 12px 20px 0; }
  #tabs[hidden] { display: none; }
  #tabs .tab { background: #1e2128; border: 1px solid #2a2e36; color: #9aa3b2;
               border-radius: 14px; font-size: 12px; padding: 3px 14px; cursor: pointer; }
  #tabs .tab:hover { color: #d4d7dd; }
  #tabs .tab.active { background: #1c2a3a; color: #79b8ff; border-color: #2c405a; }

  /* ---- header gear (admin only): shared capsule box above, bigger glyph ---- */
  #gearBtn { font-size: 14px; }

  /* ---- settings overlay (admin) ---- */
  #settings { position: fixed; inset: 0; background: rgba(10,11,14,.75);
              display: flex; align-items: flex-start; justify-content: center;
              padding: 4vh 16px; overflow-y: auto; z-index: 20; }
  #settings[hidden] { display: none; }
  #sPanel { background: #1b1e24; border: 1px solid #323844; border-radius: 12px;
            width: min(960px, 100%); margin-bottom: 4vh; }
  .sHead { display: flex; align-items: center; gap: 16px; padding: 14px 18px;
           border-bottom: 1px solid #2a2e36; }
  .sHead h2 { margin: 0; font-size: 18px; }
  .sHead #sClose { margin-left: auto; }
  .sTabs { display: flex; gap: 4px; }
  .sTab { background: none; border: 1px solid #2a2e36; color: #9aa3b2;
          border-radius: 6px; font-size: 12px; padding: 3px 14px; cursor: pointer; }
  .sTab:hover { color: #d4d7dd; }
  .sTab.active { background: #1c2a3a; color: #79b8ff; border-color: #2c405a; }
  .sPane { padding: 16px 18px; }
  .sPane[hidden] { display: none; }
  /* Fixed layout + colgroup widths keep header and body columns aligned
     regardless of what an editable cell (a scope input + Set button) holds. */
  .sTable { width: 100%; border-collapse: collapse; font-size: 13px; table-layout: fixed; }
  .sTable th { text-align: left; color: #6b727e; font-weight: 500; font-size: 11px;
               text-transform: uppercase; letter-spacing: .05em; padding: 4px 8px; }
  .sTable td { padding: 4px 8px; border-top: 1px solid #23262d; vertical-align: middle;
               overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .sTable td.acts { overflow: visible; white-space: nowrap; text-align: right; }
  .sTable input, .sTable select, .sRow input, .sRow select {
      background: #191c22; border: 1px solid #2a2e36; border-radius: 5px;
      color: #d4d7dd; font-size: 12px; padding: 3px 8px; }
  /* Round delete: a filled bright-orange disc with a geometric cross drawn by
     the two pseudo-element bars (rotated ±45°) — pixel-centered and truly
     orthogonal, unlike a font's ×. */
  .sXBtn { width: 17px; height: 17px; border-radius: 50%; background: #c9524a;
           border: none; cursor: pointer; padding: 0; flex: none;
           position: relative; vertical-align: middle; }
  .sXBtn::before, .sXBtn::after { content: ''; position: absolute;
           top: 50%; left: 50%; width: 9px; height: 2px; border-radius: 1px;
           background: #1a1c22; }
  .sXBtn::before { transform: translate(-50%, -50%) rotate(45deg); }
  .sXBtn::after  { transform: translate(-50%, -50%) rotate(-45deg); }
  .sXBtn:hover { background: #de6157; }
  .sTable td.acts button + button { margin-left: 6px; }
  /* Footer row = the "create new" entry, aligned to the same columns. */
  .sTable tfoot td { padding: 10px 8px 4px; border-top: 1px solid #2a2e36; }
  /* Phone width: the tabs take a line of their own, and each AI client becomes
     a short block instead of a seven-column row. */
  @media (max-width: 640px) {
    .sHead { flex-wrap: wrap; gap: 10px; }
    .sTabs { order: 1; width: 100%; }
    .sTab { padding: 3px 10px; white-space: nowrap; }
    #pAi thead { display: none; }
    #pAi .sTable, #pAi tbody { display: block; }
    #pAi colgroup { display: none; }
    #sAi tr { display: flex; flex-wrap: wrap; gap: 2px 14px; position: relative;
              padding: 8px 32px 8px 0; border-top: 1px solid #23262d; }
    #sAi td { border: none; padding: 0; color: #9aa3b2; white-space: normal;
              overflow-wrap: anywhere; }
    #sAi td:first-child { width: 100%; color: #d4d7dd; }
    #sAi td[data-label]::before { content: attr(data-label) ' '; color: #6b727e; }
    #sAi td.acts { position: absolute; right: 4px; top: 8px; }
  }
  .sBtn { background: #1c2a3a; color: #79b8ff; border: 1px solid #2c405a;
          border-radius: 5px; font-size: 12px; padding: 3px 10px; cursor: pointer; }
  .sBtn:hover { background: #223449; }
  .sBtn.danger { background: #2a1c1c; color: #ff8a80; border-color: #5a2c2c; }
  .sBtn.danger:hover { background: #3a2222; }
  .sRow { display: flex; flex-wrap: wrap; gap: 6px; align-items: center; margin-top: 10px; }
  .sNote { color: #7d838e; font-size: 12px; margin-top: 6px; }
  .sHelpLink { color: #79b8ff; font-size: 12px; text-decoration: none; }
  .sHelpLink:hover { text-decoration: underline; }
  .sReveal { background: #101216; border: 1px solid #2b4a35; border-radius: 6px;
             color: #4ecb71; font: 12px ui-monospace, Menlo, monospace;
             padding: 8px 10px; margin-top: 8px; word-break: break-all; }
  .sReveal[hidden] { display: none; }
  .sSub { margin: 20px 0 8px; font-size: 13px; color: #9aa3b2; font-weight: 600;
          border-top: 1px solid #21252d; padding-top: 16px; }
)HTML"
R"HTML(
  /* ---- remote desktop links + descriptions ---- */
  .boxWrap { background: #101216; border: 1px solid #262b34; border-radius: 8px;
             padding: 8px 12px; font-size: 13px; }
  .boxWrap[hidden] { display: none; }
  .boxHead { display: flex; align-items: center; gap: 10px; margin-bottom: 4px; }
  .boxHead .glabel { font-size: 12px; color: #9aa3b2; flex: 1; }
  .miniBtn { background: #191c22; color: #9aa3b2; border: 1px solid #2a2e36;
             border-radius: 5px; font-size: 12px; padding: 2px 10px; cursor: pointer;
             text-decoration: none; display: inline-block; line-height: 18px; }
  .miniBtn:hover { color: #d4d7dd; }
  .miniBtn[hidden] { display: none; }
  .rdRow { display: flex; flex-wrap: wrap; align-items: center; gap: 6px 8px; padding: 4px 0;
           border-top: 1px solid #1d2027; }
  .rdRow:first-child { border-top: none; }
  .rdRow .rdName { min-width: 150px; color: #d4d7dd; font-weight: 600; }
  .rdRow code { font: 13px ui-monospace, "SF Mono", Menlo, monospace; color: #e6e9ee;
                background: #191c22; border-radius: 4px; padding: 1px 6px; }
  .rdNote { color: #7d838e; font-size: 12px; }
  .rdWarn { color: #e3b341; font-size: 12px; flex-basis: 100%; }
  .rdTip { color: #7d838e; font-size: 12px; margin-top: 6px; }
  .descText { white-space: pre-wrap; word-break: break-word; color: #c9ced6; line-height: 1.5; }
  .descText.empty { color: #6b727e; font-style: italic; }
  .descForm[hidden] { display: none; }
  .descForm textarea { width: 100%; box-sizing: border-box; min-height: 90px; resize: vertical;
                       background: #191c22; border: 1px solid #2a2e36; border-radius: 6px;
                       color: #d4d7dd; font: 13px/1.5 -apple-system, "Segoe UI", sans-serif;
                       padding: 6px 8px; }
  .descNote { color: #e3b341; font-size: 12px; margin: 4px 0 6px; }
  .descRow { display: flex; align-items: center; gap: 8px; }
  .descErr { color: #ff8a80; font-size: 12px; }
  .descMeta { color: #6b727e; font-size: 11px; margin-top: 4px; }
  #tenantWrap { margin: 12px 20px 0; }
</style>
</head>
<body>
<header>
  <h1>AnchorBolt</h1>
  <span class="sub" id="summary"></span>
  <span style="flex:1"></span>
  <span class="sub" id="who"></span>
  <button id="addDevice" hidden title="get a 6-digit code to sign in as yourself on another device (valid 10 min, single use)">Login code</button>
  <button id="shareBadge" hidden title="you opened a share link — your own login is untouched; click to return to it">shared view &times;</button>
  <button id="apprBtn" hidden title="queued AI calls awaiting approval">approvals <b id="apprN"></b></button>
  <button id="gearBtn" hidden title="settings">&#9881;</button>
  <button id="logoutBtn" hidden>logout</button>
</header>
<div id="apprPanel" hidden></div>
<div id="tenantWrap" class="boxWrap" hidden>
  <div class="boxHead"><span class="glabel">about this server</span>
    <button class="miniBtn" id="tenantEdit" hidden>Edit</button></div>
  <div id="tenantText" class="descText"></div>
  <div id="tenantMeta" class="descMeta"></div>
  <div id="tenantForm" class="descForm" hidden>
    <textarea id="tenantInput" maxlength="2000"></textarea>
    <div class="descNote">Viewers can read this too. No passwords.</div>
    <div class="descRow"><button class="miniBtn" id="tenantSave">Save</button>
      <button class="miniBtn" id="tenantCancel">Cancel</button>
      <span class="rdNote" id="tenantCount"></span><span class="descErr" id="tenantErr"></span></div>
  </div>
</div>
<div id="tabs" hidden></div>
<div id="grid"></div>
<div id="empty" hidden>no apps have reported yet &mdash; run
  <code>anchorbolt start &lt;app&gt; --server &lt;this url&gt;</code></div>

<div id="login" hidden>
  <div id="loginBox">
    <h2>AnchorBolt</h2>
    <input id="loginTok" type="password" placeholder="operator token or 6-digit code" autocomplete="off">
    <button id="loginBtn">Sign in</button>
    <div id="loginErr"></div>
  </div>
</div>

<div id="settings" hidden>
  <div id="sPanel">
    <div class="sHead">
      <h2>Settings</h2>
      <div class="sTabs">
        <button class="sTab active" data-pane="pApps">Apps</button>
        <button class="sTab" data-pane="pOps">Operators</button>
        <button class="sTab" data-pane="pNotify">Notify</button>
        <button class="sTab" data-pane="pAi">AI clients</button>
      </div>
      <span style="flex:1"></span>
      <button id="sClose" title="close" style="background:none;border:none;color:#7d838e;font-size:22px;cursor:pointer;line-height:1">&times;</button>
    </div>

    <div id="pApps" class="sPane">
      <table class="sTable">
        <colgroup><col style="width:40%"><col style="width:18%"><col style="width:12%"><col></colgroup>
        <thead><tr><th>app</th><th>group</th><th>token</th><th></th></tr></thead>
        <tbody id="sApps"></tbody>
        <tfoot><tr>
          <td><input id="sPairApp" placeholder="app-id for a new pairing code" style="width:70%"><button
            class="sBtn" id="sPairBtn" style="margin-left:6px">Create</button></td>
          <td></td><td></td><td></td>
        </tr></tfoot>
      </table>
      <div class="sNote">A pairing code lets an app's machine run
        <code>anchorbolt start --pair &lt;code&gt;</code> to fetch its token — no
        <code>tc-...</code> string is copied by hand.</div>
      <div class="sReveal" id="sPairOut" hidden></div>
    </div>

    <div id="pOps" class="sPane" hidden>
      <table class="sTable">
        <colgroup><col style="width:20%"><col style="width:13%"><col style="width:31%"><col style="width:14%"><col></colgroup>
        <thead><tr><th>name</th><th>role</th><th>scope</th><th>created</th><th></th></tr></thead>
        <tbody id="sOps"></tbody>
        <tfoot><tr>
          <td><input id="sOpName" placeholder="new operator name" style="width:92%"></td>
          <td><select id="sOpRole" style="width:96%"><option value="viewer">viewer</option><option value="operator">operator</option><option value="admin">admin</option></select></td>
          <td><input id="sOpScope" placeholder="scope — blank = all" style="width:62%"><button
            class="sBtn" id="sOpAdd" style="margin-left:6px">Create</button></td>
          <td></td><td></td>
        </tr></tfoot>
      </table>
      <div class="sNote">Creating an operator under a name that exists replaces them: the old token
        stops working and the AI clients they connected are disconnected.</div>
      <div class="sReveal" id="sOpToken" hidden></div>

      <h4 class="sSub">Share links &mdash; read-only, no login</h4>
      <table class="sTable">
        <colgroup><col style="width:46%"><col style="width:22%"><col style="width:16%"><col></colgroup>
        <thead><tr><th>scope</th><th>expires</th><th>created</th><th></th></tr></thead>
        <tbody id="sShares"></tbody>
        <tfoot><tr>
          <td><input id="sShareScope" placeholder="scope — blank = all" style="width:92%"></td>
          <td><input id="sShareDays" type="number" min="0" placeholder="days (0 = never)" style="width:55%"><button
            class="sBtn" id="sShareAdd" style="margin-left:6px">Create</button></td>
          <td></td><td></td>
        </tr></tfoot>
      </table>
      <div class="sReveal" id="sShareOut" hidden></div>
    </div>

    <div id="pNotify" class="sPane" hidden>
      <table class="sTable">
        <colgroup><col style="width:13%"><col style="width:41%"><col style="width:15%"><col style="width:15%"><col></colgroup>
        <thead><tr><th>preset</th><th>webhook url</th><th>events</th><th>scope</th><th></th></tr></thead>
        <tbody id="sSinks"></tbody>
      </table>
      <div class="sRow">
        <button class="sBtn" id="sSinkAdd">Add</button>
        <button class="sBtn" id="sSinkSave" hidden>Save all</button>
        <span style="flex:1"></span>
        <a class="sHelpLink" href="/help/notify" target="_blank" rel="noopener">How to get a webhook URL &nearr;</a>
      </div>
      <div class="sNote">Fleet-wide notifications, one place for every app.
        <b>events</b>: comma list of restart, up, down, update, stop, alert,
        approval, offline, online, remote-desktop (an ID changed), description — blank = all. <b>scope</b>: groups /
        <code>app:&lt;id&gt;</code> like operator scope — blank = every app.
        An app's own <code>sinks</code> config keeps working independently.</div>
      <div class="sReveal" id="sSinkOut" hidden></div>
    </div>

    <div id="pAi" class="sPane" hidden>
      <table class="sTable">
        <colgroup><col style="width:28%"><col style="width:22%"><col style="width:14%"><col style="width:12%"><col style="width:9%"><col style="width:9%"><col></colgroup>
        <thead><tr><th>client</th><th>goes to</th><th>operator</th><th>access</th><th>added</th><th>used</th><th></th></tr></thead>
        <tbody id="sAi"></tbody>
      </table>
      <div class="sNote">AI clients that signed in to this server's MCP endpoint from a browser.
        A client chose its own name. Revoke stops its tokens at once.</div>
      <div class="sNote" id="sAiHow" hidden>To connect one, give it this URL and sign in when the browser opens, e.g.
        <code id="sAiCmd"></code></div>
      <div class="sNote" id="sAiOpen" hidden>This server is in open mode: no operator exists, so its
        MCP endpoint asks nobody to sign in, and there is nothing to connect from a browser. Create an
        operator (Operators tab) to have one.</div>
      <div class="sNote" id="sAiNo" hidden>Connecting from a browser needs https on this server
        (or http on localhost). Until then an AI client uses an operator token in its
        <code>Authorization</code> header.</div>
    </div>
  </div>
</div>

<div id="detail" hidden>
  <div id="dPanel">
    <div class="dhead">
      <div class="dTitleRow">
        <span class="dot" id="dDot"></span>
        <span id="dGroup" class="gbadge" hidden></span>
        <h2 id="dTitle"></h2>
        <button id="dClose" title="close">&times;</button>
      </div>
      <div class="dBtnRow" id="dBtns" hidden>
        <button id="dShot" title="grab a screenshot now and download it">Screenshot</button>
        <button id="dLiveBtn" title="live view + remote control">Live</button>
        <button id="dUpdate" title="git pull + build + restart on the venue machine">Update</button>
        <button id="dRollback" title="restore the previous binary">Roll back</button>
        <button id="dRestart">Restart</button>
        <button id="dReboot" title="reboot the venue machine; the app comes back through autostart">Reboot machine</button>
      </div>
      <div id="dRebootAsk" hidden>
        <span id="dRebootText"></span>
        <button id="dRebootGo">Reboot now</button>
        <button id="dRebootNo">Cancel</button>
      </div>
      <div class="dStatusRow"><span class="stats" id="dStats"></span></div>
      <div class="dStatusRow"><span class="stats" id="dMcp"></span></div>
      <div class="dStatusRow" id="dMcpHint" hidden><span class="stats">no health reply; logs and restart only. A TrussC ≥ 0.8 app answers health when <code>TRUSSC_MCP_PORT</code> is set; for screenshots and status add <code>mcp::setToolLevel(ReadOnly)</code> in setup()</span></div>
    </div>
    <div class="dbody">
      <div id="dLiveWrap" hidden>
        <div id="dLiveBar">
          <span class="glabel">live view</span>
          <span id="dLiveModes" hidden title="one live mode per app, for everyone watching: the last pick wins">
            <button data-mode="speed" title="Speed: smooth motion. Up to 30 fps (the app's own fps if lower), at most 1280 px; width and quality go down first on a slow link">Speed</button><button data-mode="balanced" title="Balanced (default): up to 1920 px; on a slow link the frame rate goes down to 10 fps before the width does">Balanced</button><button data-mode="detail" title="Detail: the app's window at its own size, quality 80; the frame rate is what the link carries">Detail</button>
          </span>
          <span id="dLiveModeBy" hidden></span>
          <label id="dCtlToggle" hidden><input type="checkbox" id="dCtl"> control</label>
          <span id="dLiveStatus">waiting for stream...</span>
          <button id="dLiveExpand" title="show the live view over the whole window (Esc returns)">expand</button>
          <button id="dLiveFull" title="fill the screen (wall monitor, projector)" hidden>fullscreen</button>
          <button id="dLiveClose">close</button>
        </div>
        <div id="dLiveStage"><img id="dLiveImg" alt="" draggable="false" tabindex="0"><img id="dLiveCrop" alt="" hidden><div id="dLivePaused" hidden></div><div id="dLiveWait" hidden>waiting for the app - click again in a moment</div></div>
      </div>
      <div id="dThumbWrap"><img hidden></div>
      <div id="dScrubWrap" hidden>
        <button id="dScrubPlay" title="play a timelapse of the day">&#9654;</button>
        <input id="dScrub" type="range" min="0" max="0" value="0">
        <span id="dScrubTime">live</span>
      </div>
      <div id="dDescWrap" class="boxWrap" hidden>
        <div class="boxHead"><span class="glabel">description</span>
          <button class="miniBtn" id="dDescEdit" hidden>Edit</button></div>
        <div id="dDescText" class="descText"></div>
        <div id="dDescForm" class="descForm" hidden>
          <textarea id="dDescInput" maxlength="2000"></textarea>
          <div class="descNote">Viewers can read this too. No passwords.</div>
          <div class="descRow"><button class="miniBtn" id="dDescSave">Save</button>
            <button class="miniBtn" id="dDescCancel">Cancel</button>
            <span class="rdNote" id="dDescCount"></span><span class="descErr" id="dDescErr"></span></div>
        </div>
      </div>
      <div id="dRdWrap" class="boxWrap" hidden>
        <div class="boxHead"><span class="glabel">remote desktop</span></div>
        <div id="dRd"></div>
        <div class="rdTip">If the tool asks for a password when it normally does not, don't connect: check the ID with someone at the venue first.</div>
      </div>
      <div id="dValues"></div>
      <div id="dEvWrap" hidden>
        <div id="dEvHead">
          <span class="glabel">events</span>
          <button id="dAckBtn" title="clear the event list and the wall badge (the on-disk log is kept)">Clear</button>
        </div>
        <div id="dEvents"></div>
      </div>
      <div id="dGraphs"></div>
      <div id="dImages"></div>
      <div id="dLogWrap">
        <div id="dLogHead">
          <span class="glabel">log</span>
          <select id="dLogDate" title="view a past day"><option value="">live</option></select>
          <input id="dLogFilter" type="text" placeholder="filter...">
          <button id="dLogErr" title="show only ERROR / FATAL lines">errors</button>
          <select id="dLogDl" title="download logs as a text file">
            <option value="">⬇ download…</option>
            <option value="today">today</option>
            <option value="month">last 30 days</option>
            <option value="all">everything</option>
          </select>
        </div>
        <div id="dLog"><div class="empty">no log lines yet</div></div>
      </div>
      <div id="dConsole">
        <div class="row">
          <select id="dTool"><option value="">loading tools...</option></select>
          <input id="dArgs" type="text" placeholder='args JSON, e.g. {"width": 256}'>
          <button id="dRun">Run</button>
        </div>
        <pre id="dResult"></pre>
      </div>
    </div>
  </div>
</div>

)HTML"
R"HTML(<script>
// Red == offline: the wall shows the SERVER's offline verdict — the very
// flag that fires the offline notification (--offline-after) — so the dot
// and the page are one state, never two thresholds drifting apart. Real
// crashes surface earlier anyway, via the restart/down incident badges.
let myRole = null;   // null = open mode (everything allowed)
// Command groups this server sends (serve --allow-commands); null = all.
let allowedCmds = null;
function cmdOk(group) { return !allowedCmds || allowedCmds.includes(group); }

function showLogin() {
  document.getElementById('login').hidden = false;
  document.getElementById('loginTok').focus();
}

async function doLogin() {
  // One field, two credentials: exactly 6 digits posts to the login-code
  // path (mints a session), anything else is treated as an op-... token.
  const val = document.getElementById('loginTok').value.trim();
  if (!val) return;
  const r = /^\d{6}$/.test(val)
    ? await fetch('/api/login/code', { method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({ code: val }) })
    : await fetch('/api/login', { method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({ token: val }) });
  if (r.ok) location.reload();
  else document.getElementById('loginErr').textContent = 'invalid token or code';
}
document.getElementById('loginBtn').addEventListener('click', doLogin);
document.getElementById('loginTok').addEventListener('keydown', e => {
  if (e.key === 'Enter') doLogin();
});
document.getElementById('addDevice').addEventListener('click', async () => {
  const btn = document.getElementById('addDevice');
  try {
    const j = await (await fetch('/api/my/login-code', { method: 'POST' })).json();
    btn.textContent = 'code ' + j.code + ' · 10 min';
    setTimeout(() => { btn.textContent = 'Login code'; }, 60000);
  } catch {
    btn.textContent = 'failed';
    setTimeout(() => { btn.textContent = 'Login code'; }, 3000);
  }
});

document.getElementById('shareBadge').addEventListener('click', async () => {
  await fetch('/api/share/exit', { method: 'POST' });
  location.reload();   // back to the login that was underneath
});

document.getElementById('logoutBtn').addEventListener('click', async () => {
  await fetch('/api/logout', { method: 'POST' });
  location.reload();
});

// The server enforces roles regardless; this only hides what a viewer
// cannot use anyway.
let settingsAdmin = false;
function applyRole(me) {
  if (Array.isArray(me.commands)) allowedCmds = me.commands;
  if (me.liveIdleSec > 0) liveIdleSec = me.liveIdleSec;   // serve --live-idle-minutes
  // Open mode: admin already true, gear stays visible (server still enforces
  // rank 3 on every admin endpoint regardless of what the UI shows).
  if (!me.open) {
    myRole = me.role;
    document.getElementById('who').textContent = me.name + ' (' + me.role + ')';
    document.getElementById('logoutBtn').hidden = false;
    if (me.role === 'viewer') {
      for (const id of ['dRestart', 'dUpdate', 'dRollback', 'dReboot', 'dAckBtn', 'dConsole']) {
        const el = document.getElementById(id);
        if (el) el.style.display = 'none';
      }
    }
  }
  // The gear opens the settings page. Everyone with a login has the AI clients
  // they connected there; the other tabs are for an admin (or open mode).
  if (me.open || !me.share) document.getElementById('gearBtn').hidden = false;
  settingsAdmin = !!(me.open || me.role === 'admin');
  for (const t of document.querySelectorAll('.sTab'))
    t.hidden = !settingsAdmin && t.dataset.pane !== 'pAi';
  // Share overlay with a real login underneath: offer the way back.
  if (me.share && me.hasLogin) document.getElementById('shareBadge').hidden = false;
  // Self-service device add: any real login, but not through a share overlay.
  if (!me.open && !me.share) document.getElementById('addDevice').hidden = false;
}

)HTML"
R"HTML(// ---- approvals: queued AI mutating calls (fleet /mcp) --------------------
// The badge appears when anything is pending; the panel lists pending entries
// with Approve/Deny (operator+; the server enforces role + scope regardless)
// and recently decided ones for context.
let apprOpen = false;
const apprErr = {};   // approval id -> why the last decision was refused
async function pollApprovals() {
  if (myRole === 'viewer') return;
  let list = [];
  try {
    const r = await fetch('/api/approvals');
    if (!r.ok) return;
    list = await r.json();
  } catch { return; }
  const pend = list.filter(a => a.status === 'pending');
  document.getElementById('apprN').textContent = pend.length;
  // Keep the capsule while the panel is open even if the queue just drained.
  document.getElementById('apprBtn').hidden = pend.length === 0 && !apprOpen;
  if (apprOpen) renderApprovals(list);
}

function renderApprovals(list) {
  const box = document.getElementById('apprPanel');
  box.replaceChildren();
  if (!list.length) {
    box.appendChild(Object.assign(document.createElement('div'),
                                  {className: 'apRow', textContent: 'no approvals'}));
    return;
  }
  list.sort((a, b) => (a.status === 'pending' ? 0 : 1) - (b.status === 'pending' ? 0 : 1)
                      || a.ageSec - b.ageSec);
  for (const a of list) {
    const row = document.createElement('div');
    row.className = 'apRow' + (a.status === 'pending' ? '' : ' done');
    const act = a.action === 'call' ? 'call ' + (a.tool || '?') : a.action;
    row.innerHTML = '<span class="what"></span><span class="who"></span>';
    row.querySelector('.what').textContent = a.app + ' · ' + act;
    row.querySelector('.who').textContent = a.requestedBy
      + (a.requestedVia ? ' (' + a.requestedVia + ')' : '') + ' · ' + fmtAgo(a.ageSec) + ' ago';
    if (a.status === 'pending') {
      const ok = Object.assign(document.createElement('button'), {className: 'ok', textContent: 'Approve'});
      const no = Object.assign(document.createElement('button'), {className: 'no', textContent: 'Deny'});
      ok.addEventListener('click', () => decideApprovalUi(a.id, true));
      no.addEventListener('click', () => decideApprovalUi(a.id, false));
      row.append(ok, no);
      if (apprErr[a.id]) row.appendChild(Object.assign(document.createElement('div'),
        {className: 'err', textContent: apprErr[a.id]}));
    } else {
      row.appendChild(Object.assign(document.createElement('span'), {className: 'st',
        textContent: a.status + (a.decidedBy ? ' by ' + a.decidedBy : '')}));
    }
    box.appendChild(row);
  }
}

async function decideApprovalUi(id, approve) {
  delete apprErr[id];
  try {
    const r = await fetch('/api/approvals/decide', {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({id, approve})});
    if (!r.ok) apprErr[id] = 'Not done: ' + (await r.text() || r.status);
  } catch { apprErr[id] = 'Not done: no answer from the server'; }
  pollApprovals();
}

document.getElementById('apprBtn').addEventListener('click', () => {
  apprOpen = !apprOpen;
  document.getElementById('apprPanel').hidden = !apprOpen;
  if (apprOpen) pollApprovals();
});
setInterval(pollApprovals, 3000);
// Browsers slow the timers of a hidden tab: ask at once when it is shown again.
document.addEventListener('visibilitychange', () => { if (!document.hidden) pollApprovals(); });
pollApprovals();
)HTML"
R"HTML(

(async () => {
  // Share link: ?share=<token> logs in read-only, then we strip it from the URL
  // so the token isn't left sitting in the address bar / history.
  const share = new URLSearchParams(location.search).get('share');
  if (share) {
    try { await fetch('/api/login', {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify({token: share})}); } catch {}
    history.replaceState(null, '', location.pathname);
  }
  try {
    const r = await fetch('/api/me');
    if (r.status === 401) { showLogin(); return; }
    if (r.ok) applyRole(await r.json());
  } catch {}
})();
const seq = {};        // app id -> last rendered thumbSeq (wall)
let lastApps = [];
let detailId = null;
let dThumbSeq = -1;

// ---- screenshot scrubber ----
// The slider is spaced by TIME, not by frame count, so a gap with no screenshots
// reads as a gap (the image just doesn't change through it) instead of looking
// like a normal interval where nothing happened.
let thumbLive = true;    // false while a past frame is pinned by the slider
let thumbTimes = [];     // YYYYMMDD-HHMMSS ascending
let thumbEpochs = [];    // ms, parallel to thumbTimes
let scrubDate = '';      // '' = today (slider's max = live); else a past day (static)
let scrubPlay = null;

function tsEpoch(ts) {
  return new Date(+ts.slice(0, 4), +ts.slice(4, 6) - 1, +ts.slice(6, 8),
                  +ts.slice(9, 11), +ts.slice(11, 13), +ts.slice(13, 15)).getTime();
}
function frameAt(t) {                       // newest frame at or before time t; -1 if none
  let idx = -1;
  for (let i = 0; i < thumbEpochs.length && thumbEpochs[i] <= t; i++) idx = i;
  return idx;
}
function showFrame(i) {
  if (i < 0 || i >= thumbTimes.length) return;
  const img = document.querySelector('#dThumbWrap img');
  img.src = '/api/thumb/' + encodeURIComponent(detailId) + '?ts=' + thumbTimes[i];
  img.hidden = false;
}

// date '' = today (newest = live); a YYYY-MM-DD past day is all historical.
async function loadThumbTimes(id, date = '') {
  scrubDate = date;
  thumbTimes = [];
  const q = date ? '?date=' + encodeURIComponent(date) : '';
  try { thumbTimes = (await (await fetch('/api/thumbtimes/' + encodeURIComponent(id) + q)).json()).times || []; } catch {}
  thumbEpochs = thumbTimes.map(tsEpoch);
  const sc = document.getElementById('dScrub');
  const has = thumbTimes.length > 0;
  document.getElementById('dScrubWrap').hidden = !has;
  if (has) {
    sc.min = thumbEpochs[0];
    sc.max = thumbEpochs[thumbEpochs.length - 1];
    sc.step = Math.max(1000, Math.floor((sc.max - sc.min) / 800));
    sc.value = sc.max;                      // newest
  }
  if (date) { thumbLive = false; if (has) showFrame(thumbTimes.length - 1); }
  else { thumbLive = true; }
  updateScrubLabel();
}

function updateScrubLabel() {
  const sc = document.getElementById('dScrub');
  const badge = document.getElementById('dScrubTime');
  if (!scrubDate && +sc.value >= +sc.max) { badge.textContent = 'live'; badge.classList.add('live'); return; }
  badge.classList.remove('live');
  const ts = thumbTimes[frameAt(+sc.value)] || thumbTimes[0];
  const day = scrubDate || 'today';
  badge.textContent = ts ? day + ' ' + ts.slice(9, 11) + ':' + ts.slice(11, 13) : day;
}

function stopScrubPlay() {
  if (scrubPlay) { clearInterval(scrubPlay); scrubPlay = null; }
  const b = document.getElementById('dScrubPlay');
  if (b) b.innerHTML = '&#9654;';
}

document.getElementById('dScrub').addEventListener('input', () => {
  const sc = document.getElementById('dScrub');
  const t = +sc.value;
  if (!scrubDate && t >= +sc.max) {         // today's newest = live
    thumbLive = true;
    dThumbSeq = -1;                          // force a live refresh next poll
  } else {
    thumbLive = false;
    showFrame(frameAt(t));
  }
  updateScrubLabel();
});

document.getElementById('dScrubPlay').addEventListener('click', () => {
  if (scrubPlay) { stopScrubPlay(); return; }
  if (thumbTimes.length < 2) return;
  document.getElementById('dScrubPlay').innerHTML = '&#10073;&#10073;';   // pause glyph
  const sc = document.getElementById('dScrub');
  // Timelapse steps frame-by-frame (skipping gaps), moving the time slider to
  // each frame's timestamp; loops back to the first at the end.
  let i = Math.max(0, frameAt(+sc.value));
  scrubPlay = setInterval(() => {
    i = (i + 1) % thumbTimes.length;
    sc.value = thumbEpochs[i];
    sc.dispatchEvent(new Event('input'));
  }, 200);                                             // ~5 fps timelapse
});

function fmtUptime(s) {
  s = Math.floor(s);
  const h = Math.floor(s / 3600), m = Math.floor(s % 3600 / 60);
  return h > 0 ? `${h}h${m}m` : m > 0 ? `${m}m${s % 60}s` : `${s}s`;
}

// Coarse "how long ago" — sec/min/hours/days/weeks/months/years, one unit.
function fmtAgo(s) {
  s = Math.floor(s);
  if (s < 60) return s + ' sec';
  const m = Math.floor(s / 60);        if (m < 60) return m + (m === 1 ? ' min' : ' mins');
  const h = Math.floor(m / 60);        if (h < 24) return h + (h === 1 ? ' hour' : ' hours');
  const d = Math.floor(h / 24);        if (d < 7)  return d + (d === 1 ? ' day' : ' days');
  if (d < 30) { const w = Math.floor(d / 7);   return w + (w === 1 ? ' week' : ' weeks'); }
  if (d < 365) { const mo = Math.floor(d / 30); return mo + (mo === 1 ? ' month' : ' months'); }
  const y = Math.floor(d / 365);       return y + (y === 1 ? ' year' : ' years');
}

// Absolute wall-clock of the last report (from ageSec), e.g. 2026-07-18 11:00:00.
function lastSeenStamp(ageSec) {
  const d = new Date(Date.now() - ageSec * 1000);
  const p = n => String(n).padStart(2, '0');
  return d.getFullYear() + '-' + p(d.getMonth() + 1) + '-' + p(d.getDate()) + ' '
       + p(d.getHours()) + ':' + p(d.getMinutes());
}

// Detail view: the absolute last-seen matters (until when was it visible), so
// show the timestamp with the relative age in parens.
// "clock is N min ahead/behind": the venue's clock against the server's, as
// seen on its last request (only reported from 30 s on). Stored times do not
// depend on it; it is shown so someone fixes the machine's time sync.
function skewNote(app) {
  const s = app.clockSkewSec || 0;
  if (!s) return '';
  const a = Math.abs(s);
  const amount = a < 120 ? a + ' s' : Math.round(a / 60) + ' min';
  return 'clock ' + amount + (s > 0 ? ' ahead' : ' behind');
}

// A hung app: the venue still reports (every poll), with responding=false.
function hangNote(app) {
  const h = app.health || {};
  return h.responding === false
    ? 'app not responding' + (h.silentSec ? ' (' + h.silentSec + ' s)' : '') : '';
}

function statsLine(app) {
  if (!app.reported) return 'waiting for first report';
  const h = app.health || {};
  const parts = [];
  if (hangNote(app)) parts.push(hangNote(app));
  if (skewNote(app)) parts.push(skewNote(app));
  if (h.fps !== undefined) parts.push(h.fps.toFixed(0) + ' fps');
  if (h.width) parts.push(h.width + 'x' + h.height);
  if (h.uptimeSec !== undefined) parts.push('up ' + fmtUptime(h.uptimeSec));
  if (app.offline)
    parts.push('last seen ' + lastSeenStamp(app.ageSec) + ' (' + fmtAgo(app.ageSec) + ' ago)');
  return parts.join(' · ');
}

// Wall cards show only uptime + freshness; fps/size live in the detail view.
function wallStats(app) {
  if (!app.reported) return 'waiting for first report';
  const h = app.health || {};
  const parts = [];
  if (h.uptimeSec !== undefined) parts.push('up ' + fmtUptime(h.uptimeSec));
  if (app.offline) parts.push('last seen ' + fmtAgo(app.ageSec) + ' ago');
  if (hangNote(app)) parts.push(hangNote(app));
  if (skewNote(app)) parts.push(skewNote(app));
  return parts.join(' · ');
}

function card(app) {
  const el = document.createElement('div');
  el.className = 'card';
  el.id = 'app-' + app.id;
  el.innerHTML = `
    <div class="thumbWrap"><span class="none">no thumbnail</span><img hidden>
      <div class="offlay" hidden><span class="who"></span></div></div>
    <div class="meta">
      <span class="name"><span class="dot"></span><span class="gbadge" hidden></span><span class="label"></span><span class="abadge" hidden></span></span>
      <span class="stats"></span>
    </div>`;
  el.addEventListener('click', () => openDetail(app.id));
  return el;
}

// ---- detail view ----

function openDetail(id) {
  detailId = id;
  dThumbSeq = -1;
  logCursor = 0;
  evCursor = 0;
  logErrOnly = false;
  logLiveMode = true;
  document.getElementById('dLogDate').value = '';
  loadLogDays(id);
  thumbLive = true;
  stopScrubPlay();
  document.getElementById('dScrubWrap').hidden = true;
  loadThumbTimes(id);
  document.getElementById('dLogErr').classList.remove('on');
  document.getElementById('dEvWrap').hidden = true;
  document.getElementById('dEvents').replaceChildren();
  document.getElementById('dImages').replaceChildren();
  document.getElementById('dLog').replaceChildren(
    Object.assign(document.createElement('div'), {className: 'empty', textContent: 'no log lines yet'}));
  document.getElementById('dResult').textContent = '';
  document.getElementById('dRebootAsk').hidden = true;
  descClose('dDesc');                 // an edit in progress belongs to the previous app
  stopLiveView();                     // a fresh app starts with live view closed
  document.getElementById('detail').hidden = false;
  loadTools(id);
  renderDetail();
}

function closeDetail() {
  stopLiveView();
  stopScrubPlay();
  detailId = null;
  document.getElementById('detail').hidden = true;
}
document.getElementById('dClose').addEventListener('click', closeDetail);
document.getElementById('detail').addEventListener('click', e => {
  if (e.target === document.getElementById('detail')) closeDetail();
});
document.addEventListener('keydown', e => { if (e.key === 'Escape') closeDetail(); });
)HTML"
// MSVC の文字列リテラル上限(16380バイト)対策でここで一旦分割。隣接リテラルは連結される
R"HTML(
function fmtVal(v) {
  if (Math.abs(v - Math.round(v)) < 1e-9) return String(Math.round(v));
  const a = Math.abs(v);
  return a >= 100 ? v.toFixed(0) : a >= 1 ? v.toFixed(1) : v.toFixed(2);
}

// Nice round step covering range/target (Heckbert-style: 1, 2, 2.5, 5 x 10^n)
function niceStep(range, target) {
  const raw = range / target;
  const mag = Math.pow(10, Math.floor(Math.log10(raw)));
  for (const m of [1, 2, 2.5, 5]) if (raw <= m * mag) return m * mag;
  return 10 * mag;
}

function niceTimeStepSec(spanSec, target) {
  for (const s of [5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600, 7200])
    if (spanSec / target <= s) return s;
  return 14400;
}

// Line graph with nice-number bounds, subtle grid (values + time), and a
// hover crosshair showing the value/time under the cursor.
function makeGraph(canvas, pts, times, color) {
  const dpr = window.devicePixelRatio || 1;
  const w = canvas.clientWidth, h = canvas.clientHeight;
  canvas.width = w * dpr; canvas.height = h * dpr;
  const ctx = canvas.getContext('2d');
  ctx.scale(dpr, dpr);
  const valid = pts.filter(p => p != null && isFinite(p));
  if (!valid.length) return;

  let lo = Math.min(...valid), hi = Math.max(...valid);
  if (hi - lo < 1e-9) { const pad = Math.max(Math.abs(hi) * 0.1, 1); lo -= pad; hi += pad; }
  const step = niceStep(hi - lo, 3);
  const min = Math.floor(lo / step) * step;
  const max = Math.ceil(hi / step) * step;

  const PADB = 13;                  // room for time labels
  const PADT = 12;                  // room for the topmost value label
  const plotH = h - PADB;
  const n = Math.max(pts.length - 1, 1);
  const X = i => i / n * w;
  const Y = v => plotH - 3 - (v - min) / (max - min) * (plotH - 3 - PADT);

  const hasTime = times.length > 1 && isFinite(times[0]) && times[times.length - 1] > times[0];
  const t0 = hasTime ? times[0] : 0, t1 = hasTime ? times[times.length - 1] : 1;

  function render(hoverI) {
    ctx.clearRect(0, 0, w, h);
    ctx.font = '9px -apple-system, "Segoe UI", sans-serif';

    // horizontal grid + value labels (on nice-number ticks)
    for (let v = min; v <= max + step * 1e-6; v += step) {
      const y = Y(v);
      ctx.strokeStyle = 'rgba(255,255,255,0.06)';
      ctx.lineWidth = 1;
      ctx.beginPath(); ctx.moveTo(0, y); ctx.lineTo(w, y); ctx.stroke();
      ctx.fillStyle = '#565c66';
      ctx.fillText(fmtVal(v), 4, y - 3);
    }

    // vertical grid + time labels (on nice time steps)
    if (hasTime) {
      const ts = niceTimeStepSec((t1 - t0) / 1000, 4) * 1000;
      for (let t = Math.ceil(t0 / ts) * ts; t <= t1; t += ts) {
        const x = (t - t0) / (t1 - t0) * w;
        ctx.strokeStyle = 'rgba(255,255,255,0.05)';
        ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, plotH); ctx.stroke();
        const d = new Date(t);
        const hh = String(d.getHours()).padStart(2, '0');
        const mm = String(d.getMinutes()).padStart(2, '0');
        const lbl = ts < 60000 ? hh + ':' + mm + ':' + String(d.getSeconds()).padStart(2, '0')
                               : hh + ':' + mm;
        ctx.fillStyle = '#565c66';
        ctx.fillText(lbl, Math.min(x + 3, w - 40), h - 3);
      }
    }

    // the series
    ctx.strokeStyle = color; ctx.lineWidth = 1.5;
    ctx.beginPath();
    let started = false;
    pts.forEach((p, i) => {
      if (p == null || !isFinite(p)) { started = false; return; }
      started ? ctx.lineTo(X(i), Y(p)) : ctx.moveTo(X(i), Y(p));
      started = true;
    });
    ctx.stroke();

    // hover crosshair + readout
    if (hoverI >= 0 && hoverI < pts.length && pts[hoverI] != null && isFinite(pts[hoverI])) {
      const x = X(hoverI), y = Y(pts[hoverI]);
      ctx.strokeStyle = 'rgba(255,255,255,0.25)';
      ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, plotH); ctx.stroke();
      ctx.fillStyle = color;
      ctx.beginPath(); ctx.arc(x, y, 3, 0, 2 * Math.PI); ctx.fill();

      let lbl = fmtVal(pts[hoverI]);
      if (hasTime && isFinite(times[hoverI])) {
        const d = new Date(times[hoverI]);
        lbl += '  ' + String(d.getHours()).padStart(2, '0') + ':'
             + String(d.getMinutes()).padStart(2, '0') + ':'
             + String(d.getSeconds()).padStart(2, '0');
      }
      ctx.font = '11px -apple-system, "Segoe UI", sans-serif';
      const tw = ctx.measureText(lbl).width;
      const lx = (x + 10 + tw + 6 > w) ? x - tw - 14 : x + 10;
      ctx.fillStyle = 'rgba(14,16,20,0.92)';
      ctx.fillRect(lx - 5, 4, tw + 10, 17);
      ctx.strokeStyle = 'rgba(255,255,255,0.18)';
      ctx.strokeRect(lx - 5, 4, tw + 10, 17);
      ctx.fillStyle = '#e6e9ee';
      ctx.fillText(lbl, lx, 16);
    }
  }

  render(-1);
  canvas.onmousemove = e => {
    const r = canvas.getBoundingClientRect();
    render(Math.round((e.clientX - r.left) / r.width * n));
  };
  canvas.onmouseleave = () => render(-1);
}

async function renderDetail() {
  if (!detailId) return;
  const app = lastApps.find(a => a.id === detailId);
  if (!app) return;

  const stale = !!app.offline;
  document.getElementById('dDot').classList.toggle('bad', stale);
  document.getElementById('dTitle').textContent = app.id;
  const dg = document.getElementById('dGroup');
  dg.hidden = !app.group;
  if (app.group) dg.textContent = '[' + app.group + ']';
  // The action buttons ride the command channel, so they only make sense when
  // the venue polls it and the operator can act. Update/Rollback show
  // only if the app allows update (it advertises this), Reboot only if the
  // venue allows it; Restart is there for an operator. All of them only if
  // this server sends that command. Viewers get no action row.
  const caps = (app.health && app.health.caps) || {};
  // caps.screenshots === false: the venue runs --no-screenshots and refuses
  // every image request, so offer none (missing = not said yet = allowed).
  const noImg = caps.screenshots === false;
  document.getElementById('dMcp').textContent = (caps.mcp
    ? 'MCP: ' + caps.mcp + ' · control: ' + (caps.control ? 'yes' : 'no') : '')
    + (noImg ? (caps.mcp ? ' · ' : '') + 'images: off (--no-screenshots at the venue)' : '');
  document.getElementById('dPanel').classList.toggle('noimg', noImg);
  document.getElementById('dShot').hidden = noImg;
  // Live comes with control: operators and up only (the server refuses
  // viewers and share links too). myRole null = open mode.
  const liveOk = !noImg && cmdOk('live') && myRole !== 'viewer';
  document.getElementById('dLiveBtn').hidden = !liveOk;
  if (!liveOk && liveOn) stopLiveView();
  document.getElementById('dMcpHint').hidden = !(app.live && caps.mcp === 'closed');
  const canOperate = myRole !== 'viewer';   // null (open mode) / operator / admin
  document.getElementById('dBtns').hidden = !app.live || !canOperate;
  // Commands this server does not send (--allow-commands) get no control.
  document.getElementById('dRestart').hidden = !cmdOk('restart');
  document.getElementById('dUpdate').hidden = !caps.update || !cmdOk('update');
  document.getElementById('dRollback').hidden = !caps.update || !cmdOk('update');
  // caps.reboot: the venue allows it and can reboot (missing = not said).
  const canReboot = !!caps.reboot && cmdOk('reboot');
  document.getElementById('dReboot').hidden = !canReboot;
  if (!canReboot) document.getElementById('dRebootAsk').hidden = true;
  document.getElementById('dConsole').style.display =
    (myRole === 'viewer' || !cmdOk('call')) ? 'none' : '';
  const h = app.health || {};
  const extra = [];
  if (h.git) extra.push('@' + h.git);
  if (h.version) extra.push(h.version);
  const mem = h.rssBytes ?? h.memoryBytes;
  if (mem) extra.push((mem / 1048576).toFixed(0) + ' MB');
  document.getElementById('dStats').textContent =
    [statsLine(app), ...extra].filter(Boolean).join(' · ');
  renderRd(app);
  renderDesc(app);

  // Live thumbnail (same seq mechanism as the wall) — paused while scrubbing.
  if (!noImg && thumbLive && app.thumbSeq > 0 && dThumbSeq !== app.thumbSeq) {
    dThumbSeq = app.thumbSeq;
    const img = document.querySelector('#dThumbWrap img');
    img.src = '/api/thumb/' + encodeURIComponent(app.id) + '?s=' + app.thumbSeq;
    img.hidden = false;
  }

  // Status chips (mode=status custom values)
  const custom = (h.custom && h.custom.values) || [];
  const chips = custom.filter(v => v.mode === 'status').map(v => {
    const el = document.createElement('span');
    el.className = 'chip';
    const b = document.createElement('b');
    b.textContent = v.name;
    el.appendChild(b);
    el.appendChild(document.createTextNode(String(v.value)));
    return el;
  });
  document.getElementById('dValues').replaceChildren(...chips);

  // Custom images (statusImage streams)
  syncImages(app);

  await pollLog(app.id);
  await pollEvents(app.id);

  // Graphs: fps + memory + every mode=graph custom value
  let hist = [];
  try {
    hist = await (await fetch('/api/history/' + encodeURIComponent(app.id))).json();
  } catch { return; }
  if (detailId !== app.id) return;   // closed/switched while fetching

  // Memory graphs: process RSS, optional private memory, and machine-wide
  // available memory. Sokol-tracked bytes stay in the JSONL for deep dives
  // but aren't graphed.
  const graphs = [
    { label: 'fps',        color: '#58a6ff', get: e => e.health && e.health.fps },
    { label: 'process MB', color: '#d29922',
      get: e => e.health ? (e.health.rssBytes ?? e.health.memoryBytes) / 1048576 : null },
  ];
  if (h.privateBytes != null) {
    graphs.push({ label: 'private MB', color: '#a371f7',
      get: e => e.health && e.health.privateBytes != null ? e.health.privateBytes / 1048576 : null });
  }
  if (h.machine && h.machine.memAvailBytes) {
    graphs.push({ label: 'machine free MB', color: '#8b949e',
      get: e => e.health && e.health.machine ? e.health.machine.memAvailBytes / 1048576 : null });
  }
  const palette = ['#3fb950', '#f778ba', '#a371f7', '#ff7b72', '#79c0ff'];
  custom.filter(v => v.mode === 'graph').forEach((v, i) => {
    graphs.push({
      label: v.name,
      color: palette[i % palette.length],
      get: e => {
        const vs = e.health && e.health.custom && e.health.custom.values;
        if (!vs) return null;
        const found = vs.find(x => x.name === v.name);
        return found && typeof found.value === 'number' ? found.value : null;
      },
    });
  });

  const times = hist.map(e => Date.parse(e.at));
  const cont = document.getElementById('dGraphs');
  // Don't rebuild while the pointer is inspecting a graph — a rebuild would
  // wipe the hover crosshair mid-read. Data resumes once the mouse leaves.
  if (cont.matches(':hover')) return;
  cont.replaceChildren(...graphs.map(g => {
    const el = document.createElement('div');
    el.className = 'graph';
    el.innerHTML = `<div class="glabel"><span></span><span class="gval"></span></div><canvas></canvas>`;
    el.querySelector('.glabel span').textContent = g.label;
    return el;
  }));
  graphs.forEach((g, i) => {
    const el = cont.children[i];
    const pts = hist.map(g.get);
    makeGraph(el.querySelector('canvas'), pts, times, g.color);
    const last = [...pts].reverse().find(p => p != null && isFinite(p));
    el.querySelector('.gval').textContent = last != null ? fmtVal(+last) : '-';
  });
}

)HTML"
R"HTML(// ---- remote control (restart + tool console) ----

async function sendCommand(id, body) {
  try {
    return await (await fetch('/api/command/' + encodeURIComponent(id), {
      method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body),
    })).json();
  } catch {
    return { ok: false, error: 'server unreachable' };
  }
}

// Live-view input: queued on the server and not waited on (fire and forget;
// it lands with the venue's next live frame).
function sendInput(id, body) {
  fetch('/api/input/' + encodeURIComponent(id), {
    method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body),
  }).catch(() => {});
}

document.getElementById('dRestart').addEventListener('click', async () => {
  if (!detailId || !confirm('Restart "' + detailId + '"?')) return;
  const btn = document.getElementById('dRestart');
  btn.disabled = true;
  const r = await sendCommand(detailId, { action: 'restart' });
  showResult(r);
  setTimeout(() => { btn.disabled = false; }, 3000);
});

document.getElementById('dUpdate').addEventListener('click', async () => {
  if (!detailId || !confirm('Update "' + detailId + '"?\n\nRuns the update pipeline on the venue machine ' +
      '(default: git pull → trusscli update → trusscli build --release --yes) while the app keeps running, ' +
      'then restarts only if the build succeeds. Progress streams into the log below.')) return;
  const btn = document.getElementById('dUpdate');
  btn.disabled = true;
  showResult(await sendCommand(detailId, { action: 'update' }));
  setTimeout(() => { btn.disabled = false; }, 3000);
});

document.getElementById('dRollback').addEventListener('click', async () => {
  if (!detailId || !confirm('Roll back "' + detailId + '" to the previous binary and restart?')) return;
  const btn = document.getElementById('dRollback');
  btn.disabled = true;
  showResult(await sendCommand(detailId, { action: 'rollback' }));
  setTimeout(() => { btn.disabled = false; }, 3000);
});

// Reboot: confirmed in the page (the venue checks autostart and refuses if
// the app would not come back).
document.getElementById('dReboot').addEventListener('click', () => {
  if (!detailId) return;
  document.getElementById('dRebootText').textContent = 'Reboot the machine running "' + detailId +
    '"? The app stops, the machine restarts, and the app comes back through autostart. ' +
    'Every other app on that machine goes down too.';
  document.getElementById('dRebootAsk').hidden = false;
});
document.getElementById('dRebootNo').addEventListener('click', () => {
  document.getElementById('dRebootAsk').hidden = true;
});
document.getElementById('dRebootGo').addEventListener('click', async () => {
  if (!detailId) return;
  const btn = document.getElementById('dRebootGo');
  btn.disabled = true;
  showResult({ ok: true, result: 'reboot requested; waiting for the venue...' });
  showResult(await sendCommand(detailId, { action: 'reboot' }));
  document.getElementById('dRebootAsk').hidden = true;
  btn.disabled = false;
});

function triggerDownload(href, filename) {
  const a = document.createElement('a');
  a.href = href; a.download = filename;
  document.body.appendChild(a); a.click(); a.remove();
}

// Compact timestamp for filenames, e.g. 20260718-110000.
function fileStamp() {
  const d = new Date(), p = n => String(n).padStart(2, '0');
  return d.getFullYear() + p(d.getMonth() + 1) + p(d.getDate()) + '-'
       + p(d.getHours()) + p(d.getMinutes()) + p(d.getSeconds());
}

// Instant screenshot -> download. The button lives in the live-gated row, so it
// relays tc_get_screenshot for a fresh full-res PNG; on any relay failure it
// falls back to the last thumbnail on the server, so a click always yields a file.
document.getElementById('dShot').addEventListener('click', async () => {
  if (!detailId) return;
  const id = detailId;
  const btn = document.getElementById('dShot');
  const app = lastApps.find(a => a.id === id);
  btn.disabled = true;
  btn.textContent = 'Grabbing...';
  try {
    if (app && app.live && cmdOk('call')) {
      const r = await sendCommand(id, { action: 'call', tool: 'tc_get_screenshot', args: { format: 'png' } });
      if (r.ok && r.result && r.result.data && r.result.mimeType) {
        const ext = r.result.mimeType.indexOf('jpeg') >= 0 ? 'jpg' : 'png';
        triggerDownload('data:' + r.result.mimeType + ';base64,' + r.result.data,
                        id + '-' + fileStamp() + '.' + ext);
        return;
      }
    }
    // fallback: latest stored thumbnail (JPEG); cache-bust so it's the newest
    triggerDownload('/api/thumb/' + encodeURIComponent(id) + '?dl=' + Date.now(),
                    id + '-' + fileStamp() + '-thumb.jpg');
  } finally {
    if (detailId === id) { btn.disabled = false; btn.textContent = 'Screenshot'; }
  }
});

async function loadTools(id) {
  const sel = document.getElementById('dTool');
  if (!cmdOk('call')) {
    sel.replaceChildren(new Option('tool calls are not available on this server', ''));
    return;
  }
  sel.replaceChildren(new Option('loading tools...', ''));
  const r = await sendCommand(id, { action: 'list_tools' });
  if (detailId !== id) return;
  const tools = (r.ok && r.result && r.result.tools) ? r.result.tools : [];
  sel.replaceChildren(...(tools.length
    ? tools.map(t => {
        const o = new Option(t.name, t.name);
        o.title = t.description || '';
        return o;
      })
    : [new Option(r.error || 'no tools (agent offline?)', '')]));
}

function showResult(r) {
  const pre = document.getElementById('dResult');
  pre.classList.toggle('err', !r.ok);
  let payload = r.ok ? (r.result ?? {}) : (r.error || 'failed');
  // Images come back as base64 — show them, don't dump the string.
  if (r.ok && payload && typeof payload === 'object' && payload.data && payload.mimeType) {
    pre.classList.remove('err');
    pre.replaceChildren(Object.assign(new Image(), {
      src: 'data:' + payload.mimeType + ';base64,' + payload.data,
      style: 'max-width:100%;',
    }));
    return;
  }
  pre.textContent = typeof payload === 'string' ? payload : JSON.stringify(payload, null, 2);
}

document.getElementById('dRun').addEventListener('click', async () => {
  if (!detailId) return;
  const tool = document.getElementById('dTool').value;
  if (!tool) return;
  let args = {};
  const raw = document.getElementById('dArgs').value.trim();
  if (raw) {
    try {
      args = JSON.parse(raw);
    } catch {
      showResult({ ok: false, error: 'args is not valid JSON' });
      return;
    }
  }
  showResult({ ok: true, result: '...' });
  showResult(await sendCommand(detailId, { action: 'call', tool, args }));
});

)HTML"
R"HTML(// ---- live view + remote control ----

let liveOn = false;
let liveTimer = null;

document.getElementById('dLiveBtn').addEventListener('click', () => {
  if (liveOn) stopLiveView(); else startLiveView();
});
document.getElementById('dLiveClose').addEventListener('click', stopLiveView);

function startLiveView() {
  if (!detailId || myRole === 'viewer') return;
  liveOn = true;
  document.getElementById('dLiveBtn').classList.add('on');
  document.getElementById('dLiveWrap').hidden = false;
  document.getElementById('dLiveStatus').textContent = 'waiting for stream...';
  liveShownWin = null;
  // Control needs the operator role AND an app that exposes input tools (the
  // app advertises caps.control). myRole===null is open mode (allowed).
  const ctlApp = lastApps.find(a => a.id === detailId);
  const canControl = myRole !== 'viewer' && cmdOk('call') &&
                     !!(ctlApp && (ctlApp.health || {}).caps && ctlApp.health.caps.control);
  document.getElementById('dCtlToggle').hidden = !canControl;
  document.getElementById('dCtl').checked = false;
  document.getElementById('dLiveStage').classList.remove('ctl');
  liveSlow = liveFast = 0;
  liveChangedAt = Date.now();   // the first frames were sized before we asked
  liveShown = [];
  liveStreamRetryAt = 0;
  liveLastInput = Date.now();
  setLivePaused(false);
  if (liveWatch) clearInterval(liveWatch);
  liveWatch = setInterval(liveTick, 50);
  openLiveStream();
}

function stopLiveView() {
  liveOn = false;
  if (liveTimer) { clearTimeout(liveTimer); liveTimer = null; }
  if (liveWatch) { clearInterval(liveWatch); liveWatch = null; }
  if (liveAbort) { liveAbort.abort(); liveAbort = null; }
  livePollGen++;
  closeLiveStream();
  liveMode = '';
  setLivePaused(false);
  showLiveViewMode(null);
  document.getElementById('dLiveBtn').classList.remove('on');
  document.getElementById('dLiveWrap').hidden = true;
  liveDown = null;
  liveHover = null;
  setLiveCrop(null);
  setLiveExpanded(false);
  const img = document.getElementById('dLiveImg');
  img.onload = img.onerror = null;
  img.removeAttribute('src');
  img.style.width = img.style.height = '';
  if (liveUrl) { URL.revokeObjectURL(liveUrl); liveUrl = null; }
  if (liveLoadingUrl) { URL.revokeObjectURL(liveLoadingUrl); liveLoadingUrl = null; }
  liveNext = null;
}

// Frame width this browser asks for (?w=): the venue streams at most the
// smallest w of the browsers watching. Never wider than the frame can be
// shown here (device pixels), never under 320; stepped down while the
// download cannot keep up. On the stream (liveStreamAdapt): once a second,
// from the frames that arrived; when polling (liveAdapt): per fetch, a frame
// whose download (headers to last byte, so the round trip does not count)
// takes over 200 ms twice in a row steps w down; 20 fetches in a row whose
// download would stay under 100 ms one step wider step it up.
const kLiveLadder = [1920, 1280, 960, 640, 480, 320];
const liveViewer = Math.random().toString(36).slice(2, 10);
let liveCap = Infinity;      // stepped-down limit (Infinity = as wide as shown)
let liveSlow = 0, liveFast = 0, liveChangedAt = 0;
let liveAbort = null, liveUrl = null;

// Widest frame the stage can show, in device pixels.
function liveShowPx() {
  const st = document.getElementById('dLiveStage').getBoundingClientRect();
  const img = document.getElementById('dLiveImg');
  const app = lastApps.find(a => a.id === detailId);
  const h = (app && app.health) || {};
  const aspect = img.naturalWidth && img.naturalHeight ? img.naturalWidth / img.naturalHeight
               : h.width && h.height ? h.width / h.height : 16 / 10;
  const css = Math.min(st.width, st.height * aspect) || st.width || 960;
  return Math.max(320, Math.round(css * (window.devicePixelRatio || 1)));
}
function liveWant() { return Math.max(320, Math.min(liveCap, liveShowPx())); }

// One fetch measured: step liveCap down or up.
function liveAdapt(dlMs, frameW) {
  if (liveDetail()) { liveCap = Infinity; liveSlow = liveFast = 0; return; }   // the width is not given up
  const w = liveWant(), now = Date.now();
  if (now - liveChangedAt < 3000) { liveSlow = liveFast = 0; return; }   // frames sized before the change
  liveSlow = dlMs > 200 ? liveSlow + 1 : 0;
  if (liveSlow >= 2) {
    const down = kLiveLadder.find(x => x < w);
    if (down) { liveCap = down; liveChangedAt = now; }
    liveSlow = liveFast = 0;
    return;
  }
  if (liveCap === Infinity) { liveFast = 0; return; }
  const up = kLiveLadder.slice().reverse().find(x => x > w) || Infinity;
  const next = Math.min(up, liveShowPx());
  const scale = next / Math.max(1, frameW || w);
  liveFast = dlMs * scale * scale < 100 ? liveFast + 1 : 0;
  if (liveFast >= 20 && now - liveChangedAt >= 5000) {
    liveCap = next >= liveShowPx() ? Infinity : up;
    liveChangedAt = now;
    liveFast = 0;
  }
}

// One second of the stream measured: frames that arrived, the server's
// frames in between that it skipped because this browser was still reading
// the one before (the seq gaps), and how long the records took to come in
// (first to last byte; one that came in one piece counts 0). The link time
// over the second is how busy the download was.
//   - down one step after 2 s in a row with over a quarter of the server's
//     frames skipped: the download does not keep up
//   - up one step after 10 s in a row with none skipped and the link busy
//     under half the time even with one step wider frames (busy × scale²)
//   - nothing moves for 3 s after a change (5 s before the next step up)
function liveStreamAdapt(win, frameW) {
  if (liveDetail()) { liveCap = Infinity; liveSlow = liveFast = 0; return; }
  const w = liveWant(), now = Date.now();
  if (now - liveChangedAt < 3000) { liveSlow = liveFast = 0; return; }
  const made = win.frames + win.skipped;
  liveSlow = made >= 4 && win.skipped * 4 > made ? liveSlow + 1 : 0;
  if (liveSlow >= 2) {
    const down = kLiveLadder.find(x => x < w);
    if (down) { liveCap = down; liveChangedAt = now; }
    liveSlow = liveFast = 0;
    return;
  }
  if (liveCap === Infinity) { liveFast = 0; return; }
  const up = kLiveLadder.slice().reverse().find(x => x > w) || Infinity;
  const next = Math.min(up, liveShowPx());
  const scale = next / Math.max(1, frameW || w);
  liveFast = win.frames > 0 && win.skipped === 0 && win.linkMs / 1000 * scale * scale < 0.5 ? liveFast + 1 : 0;
  if (liveFast >= 10 && now - liveChangedAt >= 5000) {
    liveCap = next >= liveShowPx() ? Infinity : up;
    liveChangedAt = now;
    liveFast = 0;
  }
}

// Size the img to fit the stage (a small frame is scaled up too). The img
// box keeps the frame's aspect, so liveToApp's mapping stays exact.
function fitLiveImg(img) {
  const st = document.getElementById('dLiveStage').getBoundingClientRect();
  if (!img.naturalWidth || !img.naturalHeight || !st.width || !st.height) return;
  const k = Math.min(st.width / img.naturalWidth, st.height / img.naturalHeight);
  img.style.width = Math.floor(img.naturalWidth * k) + 'px';
  img.style.height = Math.floor(img.naturalHeight * k) + 'px';
}

// Show a frame (stream or poll): f = { blob, crop, step, seq, t, info, win,
// done(img, ok) }; win = the app's window for it, { w, h, dpi } in points
// (null = the server did not say). One decodes at a time; a newer frame arriving meanwhile
// replaces the one waiting (liveNext), so a slow decode skips frames instead
// of queueing them.
let liveLoadingUrl = null, liveNext = null;
let liveShown = [];          // when frames were shown, the last second (fps)
function showLiveFrame(f) {
  if (liveLoadingUrl) { liveNext = f; return; }
  const img = document.getElementById('dLiveImg');
  const url = URL.createObjectURL(f.blob);
  liveLoadingUrl = url;
  img.dataset.seq = f.seq;
  img.dataset.t = f.t || '';
  const next = () => {
    liveLoadingUrl = null;
    const n = liveNext;
    liveNext = null;
    if (n && liveOn) showLiveFrame(n);
  };
  img.onload = () => {
    if (liveUrl && liveUrl !== url) URL.revokeObjectURL(liveUrl);
    liveUrl = url;
    liveShownWin = f.win || null;
    fitLiveImg(img);
    setLiveCrop(f.crop);
    const now = performance.now();
    liveShown.push(now);
    while (liveShown.length && now - liveShown[0] > 1000) liveShown.shift();
    if (f.done) f.done(img, true);
    if (livePaused) { next(); return; }
    const st = document.getElementById('dLiveStatus');
    st.textContent = (liveMode === 'stream' ? 'streaming' : 'polling') + ' · ' + img.naturalWidth + ' px · ' +
                     liveShown.length + ' fps';
    st.dataset.mode = liveMode;
    st.dataset.fps = liveShown.length;
    st.title = 'frame ' + img.naturalWidth + '×' + img.naturalHeight + ' px' +
               (f.step !== null && f.step !== undefined ? ', venue step ' + f.step : '') +
               (liveViewModeCur ? ', mode ' + liveViewModeCur.mode : '') +
               '; this browser asks for ≤ ' + liveWant() + ' px (' + f.info + ')' +
               (liveMode === 'poll' && liveFallbackWhy ? '; polling: ' + liveFallbackWhy : '') +
               (f.crop ? '; full-resolution crop ' + f.crop.w + '×' + f.crop.h + ' px at the mouse' : '');
    next();
  };
  img.onerror = () => {
    URL.revokeObjectURL(url);
    if (f.done) f.done(img, false);
    next();
  };
  img.src = url;
}

// Fetch a frame, then show it; the next fetch is scheduled only once this
// one is done, so a slow frame can't pile up requests. The stream stops ~5s
// after these polls cease, so leaving the view IS the stop signal. Polling
// is the fallback when the stream does not work (see openLiveStream).
let livePollGen = 0;         // a new chain of polls (fallback, close) ends the old one
async function pollLiveFrame() {
  liveTimer = null;
  if (!liveOn || !detailId || liveMode !== 'poll') return;
  const id = detailId, w = liveWant(), gen = livePollGen;
  const ctl = new AbortController();
  liveAbort = ctl;
  let blob = null, step = null, dl = 0, crop = null, win = null;
  // fw: the frame's drawn width in device px; a venue frame this wide needs no crop.
  const fw = Math.round(document.getElementById('dLiveImg').getBoundingClientRect().width * (window.devicePixelRatio || 1));
  const hover = liveHover ? '&fx=' + liveHover.fx.toFixed(4) + '&fy=' + liveHover.fy.toFixed(4) +
                            (fw > 0 ? '&fw=' + fw : '') : '';
  try {
    const r = await fetch('/api/live/' + encodeURIComponent(id) + '?w=' + w + '&v=' + liveViewer + hover +
                          '&idle=' + Math.round(liveIdleNow()) + '&s=' + Date.now(),
                          { signal: ctl.signal, cache: 'no-store' });
    const t1 = performance.now();
    if (r.status === 409) { if (gen === livePollGen) pauseLive(); return; }   // the server: idle
    const m = r.headers.get('X-Live-Mode');
    if (m) showLiveViewMode({ mode: m, by: liveDecode(r.headers.get('X-Live-Mode-By') || '') });
    if (r.ok) {   // 404 until the first frame lands
      step = r.headers.get('X-Live-Step');
      win = liveWin(r.headers.get('X-Live-Window'));
      blob = await r.blob();
      dl = performance.now() - t1;
      // The frame's crop follows its JPEG: "<bytes>,<x>,<y>,<w>,<h>,<srcW>,<srcH>" (px).
      const c = (r.headers.get('X-Live-Crop') || '').split(',').map(Number);
      if (c.length === 7 && c.every(Number.isFinite) && c[0] > 0 && c[0] < blob.size && c[5] > 0 && c[6] > 0) {
        crop = { blob: blob.slice(blob.size - c[0], blob.size, 'image/jpeg'),
                 x: c[1], y: c[2], w: c[3], h: c[4], sw: c[5], sh: c[6] };
        blob = blob.slice(0, blob.size - c[0], 'image/jpeg');
      }
    }
  } catch (e) {}
  if (liveAbort === ctl) liveAbort = null;
  if (!liveOn || detailId !== id || liveMode !== 'poll' || gen !== livePollGen) return;
  if (!blob) { scheduleLive(); return; }
  showLiveFrame({ blob, crop, step, seq: '', t: '', win,
                  info: 'last download ' + Math.round(dl) + ' ms, ' + Math.round(blob.size / 1024) + ' KB',
                  done: (img, ok) => {
                    if (gen !== livePollGen) return;
                    if (ok) liveAdapt(dl, img.naturalWidth);
                    scheduleLive();
                  } });
}
function scheduleLive() {
  if (!liveOn || liveMode !== 'poll' || liveTimer) return;
  // Time to try the stream again.
  if (Date.now() >= liveStreamRetryAt) { openLiveStream(); return; }
  liveTimer = setTimeout(pollLiveFrame, 110);   // ~9 fps
}

)HTML"
R"HTML(// The stream (GET /api/live/<id>/stream): one response, one record per
// frame, [u32 header length][header JSON][frame JPEG][crop JPEG]. The server
// writes the newest frame once the one before is read, so a slow link gets
// fewer frames, not older ones. What the stream request cannot carry (w and
// the mouse) goes by POST /api/live/<id>/view when it changes (at most every
// 50 ms) and once a second anyway. Polling takes over when the stream is
// refused (an older server, too many streams), breaks, or brings no frame
// for 3 s (5 s before the first); the stream is tried again 30 s later.
let liveMode = '';           // 'stream' | 'poll' ('' = closed)
let liveStream = null;       // { ctl, opened, frames, lastAt, win }
let liveStreamRetryAt = 0, liveFallbackWhy = '';
let liveWatch = null;        // the 50 ms timer: /view, the watchdog, the window
let liveViewSent = { key: '', at: 0, busy: false };

function openLiveStream() {
  if (!liveOn || !detailId || livePaused) return;
  closeLiveStream();
  livePollGen++;
  liveMode = 'stream';
  const id = detailId;
  const s = { ctl: new AbortController(), opened: Date.now(), frames: 0, lastAt: 0, lastSeq: 0,
              win: { start: performance.now(), frames: 0, skipped: 0, bytes: 0, linkMs: 0, frameW: 0 } };
  liveStream = s;
  liveViewSent = { key: '', at: 0, busy: false };
  readLiveStream(s, id);
}
function closeLiveStream() {
  if (!liveStream) return;
  const s = liveStream;
  liveStream = null;
  s.ctl.abort();
}
// A tab in the background shows nothing: it gives up its stream (a
// connection of the browser's few per host) or stops polling, and picks the
// stream up again when shown. The venue stops streaming meanwhile if no one
// else watches.
document.addEventListener('visibilitychange', () => {
  if (!liveOn || livePaused) return;
  if (document.hidden) {
    closeLiveStream();
    if (liveTimer) { clearTimeout(liveTimer); liveTimer = null; }
    if (liveAbort) { liveAbort.abort(); liveAbort = null; }
    livePollGen++;
    liveMode = 'hidden';
  } else if (liveMode === 'hidden') {
    liveStreamRetryAt = 0;
    openLiveStream();
  }
});
function liveFallback(why) {
  if (livePaused) return;
  closeLiveStream();
  if (liveTimer) { clearTimeout(liveTimer); liveTimer = null; }
  if (liveAbort) { liveAbort.abort(); liveAbort = null; }
  livePollGen++;
  liveMode = 'poll';
  liveFallbackWhy = why;
  liveStreamRetryAt = Date.now() + 30000;
  pollLiveFrame();
}

async function readLiveStream(s, id) {
  let r = null;
  try {
    r = await fetch('/api/live/' + encodeURIComponent(id) + '/stream?w=' + liveWant() + '&v=' + liveViewer +
                    '&idle=' + Math.round(liveIdleNow()), { signal: s.ctl.signal, cache: 'no-store' });
  } catch (e) {}
  if (liveStream !== s) return;
  if (r && r.status === 409) { pauseLive(); return; }   // the server: this browser is idle
  if (!r || !r.ok || !r.body) {
    if (r && r.status === 401) { liveFallback('sign in'); return; }
    liveFallback(r ? (r.status === 503 ? 'the server has no stream free' : 'stream HTTP ' + r.status) : 'stream failed');
    return;
  }
  const reader = r.body.getReader();
  // The bytes read, as the pieces they came in: a record's parts are taken
  // off the front without gluing the pieces together (only the 4-byte
  // length and the small header are copied into one).
  const q = { parts: [], size: 0 };
  const take = n => {
    const out = [];
    while (n > 0) {
      const p = q.parts[0];
      if (p.length <= n) { out.push(p); q.parts.shift(); n -= p.length; q.size -= p.length; }
      else { out.push(p.subarray(0, n)); q.parts[0] = p.subarray(n); q.size -= n; n = 0; }
    }
    return out;
  };
  const glue = ps => {
    if (ps.length === 1) return ps[0];
    const b = new Uint8Array(ps.reduce((a, p) => a + p.length, 0));
    let o = 0;
    for (const p of ps) { b.set(p, o); o += p.length; }
    return b;
  };
  let hl = -1, hdr = null;   // the record being read: its header length, then its header
  let recStart = 0;          // when its first byte came
  const dec = new TextDecoder();
  try {
    for (;;) {
      const { value, done } = await reader.read();
      if (done || liveStream !== s) break;
      const now = performance.now();
      if (!q.size && hl < 0) recStart = now;
      q.parts.push(value);
      q.size += value.length;
      while (liveStream === s) {
        if (hl < 0) {
          if (q.size < 4) break;
          const b = glue(take(4));
          hl = ((b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3]) >>> 0;
          if (hl > 65536) throw new Error('bad record');
        }
        if (!hdr) {
          if (q.size < hl) break;
          hdr = JSON.parse(dec.decode(glue(take(hl))));
        }
        const fb = hdr.frame >>> 0, c = hdr.crop || null, cb = c ? c.bytes >>> 0 : 0;
        if (q.size < fb + cb) break;
        const blob = new Blob(take(fb), { type: 'image/jpeg' });
        const cparts = take(cb);
        let crop = null;
        if (c && cb > 0 && c.sourceWidth > 0 && c.sourceHeight > 0)
          crop = { blob: new Blob(cparts, { type: 'image/jpeg' }),
                   x: c.x, y: c.y, w: c.w, h: c.h, sw: c.sourceWidth, sh: c.sourceHeight };
        const h = hdr, bytes = 4 + hl + fb + cb;
        hl = -1;
        hdr = null;
        liveStreamFrame(s, h, blob, crop, bytes, now - recStart);
        recStart = now;
      }
    }
  } catch (e) {}
  reader.cancel().catch(() => {});
  if (liveStream !== s) return;   // closed or replaced
  liveStream = null;
  if (!liveOn || detailId !== id) return;
  // The server ends a stream now and then (it was open long, or no frames
  // came): open the next one at once if frames were coming, else poll.
  if (livePaused) return;
  if (s.frames > 0 && Date.now() - s.lastAt < liveStallMs()) openLiveStream();
  else liveFallback('the stream ended');
}

// Records queueing up (where serve has no TCP_NOTSENT_LOWAT, the kernel can
// hold seconds of them for a slow link): a record's age when its first byte
// came (now - its time on the wire, linkMs - t, so a large frame's own
// download does not count) beyond the smallest seen on this stream (the
// clocks' skew cancels out) by over kLiveBacklogMs. Reopening the stream
// drops the queue (the record that came whole is shown first); w goes a step
// down (not in detail).
const kLiveBacklogMs = 1000;
let liveReopens = 0;
function liveStreamFrame(s, hdr, blob, crop, bytes, linkMs) {
  const w = s.win;
  const kbs = Math.round(w.lastKBs || 0);
  const hw = hdr.window || {};
  const frame = { blob, crop, step: hdr.step, seq: hdr.seq, t: hdr.t,
                  win: liveWin([hw.width, hw.height, hw.dpiScale].join(',')),
                  info: 'stream ' + kbs + ' KB/s, ' + Math.round(blob.size / 1024) + ' KB a frame',
                  done: (img, ok) => { if (ok) w.frameW = img.naturalWidth; } };
  if (hdr.t > 0) {
    const age = Date.now() - linkMs - hdr.t;
    s.minAge = Math.min(s.minAge ?? age, age);
    if (age - s.minAge > kLiveBacklogMs) {
      showLiveFrame(frame);
      const down = liveDetail() ? null : kLiveLadder.find(x => x < liveWant());
      if (down) liveCap = down;
      liveChangedAt = Date.now();
      liveReopens++;
      openLiveStream();
      return;
    }
  }
  if (s.lastSeq && hdr.seq > s.lastSeq + 1) w.skipped += Math.min(hdr.seq - s.lastSeq - 1, 1000);
  s.lastSeq = hdr.seq;
  s.frames++;
  s.lastAt = Date.now();
  w.frames++;
  w.bytes += bytes;
  w.linkMs += linkMs;
  showLiveFrame(frame);
}

// Every 50 ms while the live view is open: on the stream, tell the server
// about w and the mouse (/view), watch for a stalled stream, and once a
// second adapt w from the frames that came.
function liveTick() {
  if (!liveOn || livePaused) return;
  // No input for the idle limit: stop (expanded and fullscreen too).
  if (liveIdleNow() > liveIdleSec) { pauseLive(); return; }
  const s = liveStream;
  if (liveMode !== 'stream' || !s) return;
  const now = Date.now();
  if (now - (s.frames ? s.lastAt : s.opened) > (s.frames ? liveStallMs() : Math.max(5000, liveStallMs()))) {
    liveFallback(s.frames ? 'no frame for ' + liveStallMs() / 1000 + ' s' : 'no frame on the stream');
    return;
  }
  const w = s.win, t = performance.now();
  if (t - w.start >= 1000) {
    w.lastKBs = w.bytes / 1024 / ((t - w.start) / 1000);
    liveStreamAdapt(w, w.frameW);
    s.win = { start: t, frames: 0, skipped: 0, bytes: 0, linkMs: 0, frameW: w.frameW, lastKBs: w.lastKBs };
  }
  sendLiveView();
}

function sendLiveView() {
  const id = detailId;
  const fw = Math.round(document.getElementById('dLiveImg').getBoundingClientRect().width * (window.devicePixelRatio || 1));
  const v = { w: liveWant(), v: liveViewer };
  if (liveHover) {
    v.fx = +liveHover.fx.toFixed(4);
    v.fy = +liveHover.fy.toFixed(4);
    if (fw > 0) v.fw = fw;
  }
  const key = JSON.stringify(v), now = Date.now();
  if (liveViewSent.busy || (key === liveViewSent.key && now - liveViewSent.at < 1000)) return;
  liveViewSent = { key, at: now, busy: true };
  const sent = liveViewSent;
  // idle (seconds since the last input) rides along but is not part of the
  // key: it changes every second by itself.
  v.idle = Math.round(liveIdleNow());
  postLiveView(id, v).finally(() => { sent.busy = false; });
}

function ctlOn() { return document.getElementById('dCtl').checked; }

document.getElementById('dCtl').addEventListener('change', e => {
  document.getElementById('dLiveStage').classList.toggle('ctl', e.target.checked);
  if (e.target.checked) document.getElementById('dLiveImg').focus();
});

// The app's window for the frame shown (points, what tc_mouse_* takes;
// frames are in px, scaled down for bandwidth and by the display's scale,
// e.g. 1924 px for 1539 pt at 125 %).
let liveShownWin = null;   // { w, h, dpi } from the frame's own record (null = not said)
// "<w>,<h>,<dpiScale>" (X-Live-Window, or the stream header's window) -> { w, h, dpi }.
function liveWin(s) {
  const v = (s || '').split(',').map(Number);
  return v.length === 3 && v[0] > 0 && v[1] > 0 && v.every(Number.isFinite) ? { w: v[0], h: v[1], dpi: v[2] } : null;
}
// The window size clicks map to: the frame's own record first, then the
// app's health. null when neither says (right after an app restart, before
// health and with a venue that does not say): the frame's px are no guide.
function liveAppSize() {
  if (liveShownWin) return liveShownWin;
  const app = lastApps.find(a => a.id === detailId);
  const h = (app && app.health) || {};
  return h.width > 0 && h.height > 0 ? { w: h.width, h: h.height } : null;
}
// Map a pointer event on the frame to the app's window coords (points);
// null = the window's size is not known yet (send nothing).
function liveToApp(e) {
  const size = liveAppSize();
  if (!size) return null;
  const img = document.getElementById('dLiveImg');
  const aw = size.w, ah = size.h;
  const r = img.getBoundingClientRect();
  if (!r.width || !r.height) return null;
  const x = Math.max(0, Math.min(aw - 1, Math.round((e.clientX - r.left) / r.width * aw)));
  const y = Math.max(0, Math.min(ah - 1, Math.round((e.clientY - r.top) / r.height * ah)));
  return { x, y };
}
let liveWaitTimer = null;
function liveWaitHint() {
  const el = document.getElementById('dLiveWait');
  el.hidden = false;
  clearTimeout(liveWaitTimer);
  liveWaitTimer = setTimeout(() => { el.hidden = true; }, 2500);
}

)HTML"
R"HTML(// ---- live modes and the idle pause ----
// One live mode per app (serve keeps it; the last pick wins, for everyone
// watching): speed, balanced (default) or detail. The switch picks it through
// POST /view {mode}; every /view reply (and a poll's X-Live-Mode headers)
// says the mode now and who picked it. A server before the modes replies 204
// and sends no headers: the switch stays hidden.
//
// No input (mouse, click, key, scroll, touch) on this page for serve's idle
// limit (--live-idle-minutes, /api/me liveIdleSec) pauses the live view, in
// the expanded view and fullscreen too: the stream or the polls stop and the
// frame says so until a click. /view, the stream and the poll carry the
// seconds since the last input (idle), so serve stops counting this browser
// as watching by then too (and answers 409 when it already does).
let liveIdleSec = 300;
let liveLastInput = Date.now();
let livePaused = false;
let liveViewModeCur = null;   // { mode, by } as serve said last (null = not said)
for (const ev of ['mousemove', 'mousedown', 'click', 'keydown', 'wheel', 'scroll', 'touchstart', 'pointerdown'])
  window.addEventListener(ev, () => { liveLastInput = Date.now(); }, { capture: true, passive: true });
function liveIdleNow() { return Math.max(0, (Date.now() - liveLastInput) / 1000); }
function liveDetail() { return !!liveViewModeCur && liveViewModeCur.mode === 'detail'; }
// Detail frames are large and come as fast as the link carries them: wait
// longer before taking a quiet stream for a broken one.
function liveStallMs() { return liveDetail() ? 15000 : 3000; }
function liveDecode(x) { try { return decodeURIComponent(x); } catch (e) { return x; } }
function liveIdleText(sec) { return sec % 60 === 0 ? sec / 60 + ' min' : sec + ' s'; }

function setLivePaused(on) {
  livePaused = on;
  const p = document.getElementById('dLivePaused');
  p.hidden = !on;
  if (on) p.textContent = 'Paused after ' + liveIdleText(liveIdleSec) + ' without input. Click to resume.';
}
function pauseLive() {
  if (!liveOn || livePaused) return;
  setLivePaused(true);
  closeLiveStream();
  if (liveTimer) { clearTimeout(liveTimer); liveTimer = null; }
  if (liveAbort) { liveAbort.abort(); liveAbort = null; }
  livePollGen++;
  liveMode = 'paused';
  liveHover = null;
  setLiveCrop(null);
  const st = document.getElementById('dLiveStatus');
  st.textContent = 'paused (no input)';
  st.dataset.mode = 'paused';
}
function resumeLive() {
  if (!liveOn || !livePaused) return;
  liveLastInput = Date.now();
  setLivePaused(false);
  liveStreamRetryAt = 0;
  liveChangedAt = Date.now();
  document.getElementById('dLiveStatus').textContent = 'waiting for stream...';
  if (document.hidden) liveMode = 'hidden';   // opened again when the tab is shown
  else openLiveStream();
}
document.getElementById('dLivePaused').addEventListener('click', e => {
  e.stopPropagation();
  resumeLive();
});

// POST /view; a reply with the mode updates the switch.
function postLiveView(id, v) {
  return fetch('/api/live/' + encodeURIComponent(id) + '/view', {
    method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(v), cache: 'no-store'
  }).then(r => r.status === 200 ? r.json() : null).then(j => {
    if (j && j.mode && id === detailId && liveOn) showLiveViewMode(j);
    return j;
  }).catch(() => null);
}
function showLiveViewMode(m) {
  const was = liveViewModeCur ? liveViewModeCur.mode : '';
  liveViewModeCur = m ? { mode: m.mode, by: m.by || '' } : null;
  const box = document.getElementById('dLiveModes'), by = document.getElementById('dLiveModeBy');
  box.hidden = by.hidden = !m;
  if (!m) return;
  for (const b of box.querySelectorAll('button')) b.classList.toggle('on', b.dataset.mode === m.mode);
  by.textContent = m.by ? 'by ' + m.by : 'default';
  by.title = m.by ? m.mode + ' picked by ' + m.by + (m.atMs ? ' at ' + new Date(m.atMs).toLocaleTimeString() : '')
                  : 'nobody picked a mode: balanced';
  // Into detail: no link step-down of w (the venue sends the window at its own size anyway).
  if (m.mode === 'detail' && was !== 'detail') { liveCap = Infinity; liveSlow = liveFast = 0; }
}
for (const b of document.querySelectorAll('#dLiveModes button')) {
  b.addEventListener('click', () => {
    if (!liveOn || !detailId) return;
    // A click: input. While paused it resumes the view too (a click is what
    // resumes), so the idle 0 below is true and the stream comes back.
    liveLastInput = Date.now();
    if (livePaused) resumeLive();
    const v = { w: liveWant(), v: liveViewer, idle: 0, mode: b.dataset.mode };
    if (liveHover) { v.fx = +liveHover.fx.toFixed(4); v.fy = +liveHover.fy.toFixed(4); }
    postLiveView(detailId, v);
  });
}

)HTML"
R"HTML(// DOM MouseEvent.button (0:L, 1:M, 2:R) → sokol/tc convention (0:L, 1:R, 2:M).
function tcButton(domBtn) { return [0, 2, 1][domBtn] ?? 0; }

let liveDown = null;   // in-progress press: { start, sx, sy, pressSent, button }
const liveImg = document.getElementById('dLiveImg');

// Full-resolution crop around the mouse. While the mouse is over the frame
// (watching or in control), each poll sends its place on the frame (fx, fy:
// 0-1); the venue then adds a crop there at the app's native resolution to
// frames it has to scale down and narrower than this browser shows them (fw:
// the frame's drawn width in device px), and the poll's reply carries the
// crop of the very frame it returns. The crop is laid over that spot of the frame; it
// takes no pointer events, so clicks map as before (liveToApp).
let liveHover = null;   // { fx, fy } while the mouse is over the frame
let liveCrop = null;    // the crop shown: { x, y, w, h, sw, sh } (px)
let liveCropUrl = null, liveCropLoading = null;
liveImg.addEventListener('pointermove', e => {
  if (e.pointerType === 'touch') return;
  const r = liveImg.getBoundingClientRect();
  if (!r.width || !r.height) return;
  liveHover = { fx: Math.max(0, Math.min(1, (e.clientX - r.left) / r.width)),
                fy: Math.max(0, Math.min(1, (e.clientY - r.top) / r.height)) };
});
liveImg.addEventListener('pointerleave', () => { liveHover = null; setLiveCrop(null); });

// Show the crop that came with the frame on screen (null = none: hide).
function setLiveCrop(c) {
  const el = document.getElementById('dLiveCrop');
  const loading = liveCropLoading;   // a crop still loading is dropped (revoked after the switch)
  liveCropLoading = null;
  if (!c || !liveHover || !liveOn) {
    liveCrop = null;
    el.hidden = true;
    el.onload = el.onerror = null;
    el.removeAttribute('src');
    if (liveCropUrl) { URL.revokeObjectURL(liveCropUrl); liveCropUrl = null; }
    if (loading) URL.revokeObjectURL(loading);
    return;
  }
  const url = URL.createObjectURL(c.blob);
  liveCropLoading = url;
  el.onload = () => {
    if (liveCropLoading === url) liveCropLoading = null;
    if (liveCropUrl && liveCropUrl !== url) URL.revokeObjectURL(liveCropUrl);
    liveCropUrl = url;
    liveCrop = c;
    placeLiveCrop();
  };
  el.onerror = () => { if (liveCropLoading === url) liveCropLoading = null; URL.revokeObjectURL(url); };
  el.src = url;
  if (loading) URL.revokeObjectURL(loading);
}
// Lay the crop over its rect of the frame as displayed: px × (shown / source).
function placeLiveCrop() {
  const el = document.getElementById('dLiveCrop');
  if (!liveCrop || !liveHover || !liveOn) { el.hidden = true; return; }
  const st = document.getElementById('dLiveStage').getBoundingClientRect();
  const r = liveImg.getBoundingClientRect();
  const kx = r.width / liveCrop.sw, ky = r.height / liveCrop.sh;
  el.style.left = (r.left - st.left + liveCrop.x * kx) + 'px';
  el.style.top = (r.top - st.top + liveCrop.y * ky) + 'px';
  el.style.width = (liveCrop.w * kx) + 'px';
  el.style.height = (liveCrop.h * ky) + 'px';
  el.hidden = false;
}

// Expanded: the live view over the whole browser window, and from there the
// whole screen (browser fullscreen of the expanded view). Everything sized
// from the stage follows: the frame's fit and the crop overlay at once, the
// width asked for (liveShowPx) and click mapping (liveToApp) on their next use.
function liveRefit() {
  const img = document.getElementById('dLiveImg');
  if (liveOn && img.naturalWidth) fitLiveImg(img);
  placeLiveCrop();
}
function setLiveExpanded(on) {
  const wrap = document.getElementById('dLiveWrap');
  if (!on && document.fullscreenElement === wrap) document.exitFullscreen().catch(() => {});
  wrap.classList.toggle('expanded', on);
  const b = document.getElementById('dLiveExpand');
  b.textContent = on ? 'collapse' : 'expand';
  b.title = on ? 'back to the detail view (Esc)' : 'show the live view over the whole window (Esc returns)';
  document.getElementById('dLiveFull').hidden = !on;
  liveFullLabel();
  liveRefit();
}
function liveFullLabel() {
  const full = document.fullscreenElement === document.getElementById('dLiveWrap');
  document.getElementById('dLiveFull').textContent = full ? 'exit fullscreen' : 'fullscreen';
}
document.getElementById('dLiveExpand').addEventListener('click', () => {
  setLiveExpanded(!document.getElementById('dLiveWrap').classList.contains('expanded'));
});
document.getElementById('dLiveFull').addEventListener('click', () => {
  const wrap = document.getElementById('dLiveWrap');
  if (document.fullscreenElement) { document.exitFullscreen().catch(() => {}); return; }
  // Refused (no user gesture, not allowed, not supported): stay expanded.
  try { const p = wrap.requestFullscreen && wrap.requestFullscreen(); if (p) p.catch(() => {}); } catch (e) {}
});
// Leaving browser fullscreen (Esc there is the browser's) returns to expanded.
document.addEventListener('fullscreenchange', () => { liveFullLabel(); liveRefit(); });
window.addEventListener('resize', liveRefit);
// Esc collapses an expanded view before anything else sees it (the detail
// view would close). In control with the frame focused, Esc goes to the app.
window.addEventListener('keydown', e => {
  if (e.key !== 'Escape' || !document.getElementById('dLiveWrap').classList.contains('expanded')) return;
  if (ctlOn() && document.activeElement === liveImg) return;
  e.preventDefault();
  e.stopImmediatePropagation();
  setLiveExpanded(false);
}, true);

// Pointer events (not mouse events) so a touchscreen drag also becomes a drag.
// setPointerCapture on the img keeps pointermove flowing even when the finger
// leaves the frame — so window-level listeners aren't needed for completion.
liveImg.addEventListener('pointerdown', e => {
  if (!ctlOn()) return;
  e.preventDefault();
  const start = liveToApp(e);
  // The app's window size not known yet: a guess would land elsewhere.
  if (!start) { liveWaitHint(); return; }
  liveImg.setPointerCapture(e.pointerId);
  liveDown = { start, last: start, sx: e.clientX, sy: e.clientY,
               pressSent: false, button: tcButton(e.button),
               pointerId: e.pointerId };
});
// Throttled to 50ms. Unthrottled, a fast drag floods the server with one
// HTTP POST per event and stalls the live-view IMG refresh.
let lastDragSent = 0;
liveImg.addEventListener('pointermove', e => {
  if (!liveDown || e.pointerId !== liveDown.pointerId) return;
  if (!liveDown.pressSent) {
    // Click vs drag: only once the pointer travels a few px is it a drag
    // (press at the origin, then move); a still press+release stays a click.
    if (Math.abs(e.clientX - liveDown.sx) < 3 && Math.abs(e.clientY - liveDown.sy) < 3) return;
    liveDown.pressSent = true;
    sendInput(detailId, { tool: 'tc_mouse_press',
                            args: { x: liveDown.start.x, y: liveDown.start.y, button: liveDown.button } });
  }
  const now = Date.now();
  if (now - lastDragSent < 50) return;
  lastDragSent = now;
  const p = liveToApp(e);
  if (!p) return;
  liveDown.last = p;
  // button on tc_mouse_move promotes it to a drag on the app side; without it,
  // the app's mouseDragged handler never fires (only mouseMoved does).
  sendInput(detailId, { tool: 'tc_mouse_move',
                          args: { x: p.x, y: p.y, button: liveDown.button } });
});
// Hover passthrough: mouse/pen movement without a button. Throttled to ~20/s
// — each event is one HTTP POST, so unthrottled hover would flood the server. Touch has no true hover; drags are handled above and
// non-drag touch movement doesn't fire pointermove.
let lastHoverSent = 0;
liveImg.addEventListener('pointermove', e => {
  if (!ctlOn() || liveDown || e.pointerType === 'touch') return;
  const now = Date.now();
  if (now - lastHoverSent < 50) return;
  lastHoverSent = now;
  const p = liveToApp(e);
  if (!p) return;
  sendInput(detailId, { tool: 'tc_mouse_move', args: { x: p.x, y: p.y } });
});

function endPointer(e) {
  if (!liveDown || e.pointerId !== liveDown.pointerId) return;
  const down = liveDown;
  liveDown = null;
  if (down.pressSent) {
    const p = liveToApp(e) || down.last;   // the release always goes (no stuck button)
    sendInput(detailId, { tool: 'tc_mouse_release',
                            args: { x: p.x, y: p.y, button: down.button } });
  } else {
    sendInput(detailId, { tool: 'tc_mouse_click',
                            args: { x: down.start.x, y: down.start.y, button: down.button } });
  }
}
liveImg.addEventListener('pointerup', endPointer);
liveImg.addEventListener('pointercancel', endPointer);

// Keyboard passthrough as sokol keycodes — only while control is on and the
// frame has focus. stopPropagation keeps Escape etc. from leaking to the
// dashboard's own shortcuts.
const SOKOL_KEY = { 'ArrowRight': 262, 'ArrowLeft': 263, 'ArrowDown': 264, 'ArrowUp': 265,
                    ' ': 32, 'Spacebar': 32, 'Enter': 257, 'Escape': 256 };
function sokolKey(e) {
  if (e.key in SOKOL_KEY) return SOKOL_KEY[e.key];
  if (e.key.length === 1) {
    const c = e.key.toUpperCase().charCodeAt(0);
    if ((c >= 65 && c <= 90) || (c >= 48 && c <= 57)) return c;   // A-Z, 0-9
  }
  return null;
}
liveImg.addEventListener('keydown', e => {
  if (!ctlOn()) return;
  const code = sokolKey(e);
  if (code == null) return;
  e.preventDefault();
  e.stopPropagation();
  sendInput(detailId, { tool: 'tc_key_press', args: { key: code } });
});
liveImg.addEventListener('keyup', e => {
  if (!ctlOn()) return;
  const code = sokolKey(e);
  if (code == null) return;
  e.preventDefault();
  e.stopPropagation();
  sendInput(detailId, { tool: 'tc_key_release', args: { key: code } });
});

)HTML"
R"HTML(// ---- event list (supervisor + app alerts) ----

let evCursor = 0;

async function pollEvents(id) {
  let r;
  try {
    r = await (await fetch('/api/alert/' + encodeURIComponent(id) + '?after=' + evCursor)).json();
  } catch { return; }
  if (detailId !== id) return;
  evCursor = r.next;
  if (!r.alerts.length) return;
  document.getElementById('dEvWrap').hidden = false;
  const box = document.getElementById('dEvents');
  for (const a of r.alerts) {
    const el = document.createElement('div');
    el.className = 'ev ev-' + a.event;
    // Asked for by a person, not a crash: not in red.
    if (a.event === 'restart' && a.text.startsWith('remote restart requested')) el.classList.add('asked');
    const t = document.createElement('span');
    t.className = 'lt';
    t.textContent = (a.at || '').replace('T', ' ');
    const tag = document.createElement('span');
    tag.className = 'tag';
    tag.textContent = a.event;
    el.appendChild(t);
    el.appendChild(tag);
    el.appendChild(document.createTextNode(a.text));
    box.prepend(el);            // newest on top
  }
  while (box.children.length > 100) box.lastChild.remove();
}

document.getElementById('dAckBtn').addEventListener('click', async () => {
  if (!detailId) return;
  try {
    await fetch('/api/alert/' + encodeURIComponent(detailId) + '/clear', { method: 'POST' });
  } catch {}
  // Empty the visible list too — the server dropped it, so it won't stream back.
  document.getElementById('dEvents').replaceChildren();
  document.getElementById('dEvWrap').hidden = true;
});

// ---- log panel ----

let logCursor = 0;

function lineClass(l) {
  if (/\[ERROR\]|\[FATAL\]/.test(l.text)) return 'll err';
  if (/\[WARNING\]/.test(l.text)) return 'll warn';
  if (l.src === 'sup') return 'll sup';
  return 'll';
}

let logErrOnly = false;

function logLineVisible(el) {
  if (logErrOnly && !el.classList.contains('err')) return false;
  const filter = document.getElementById('dLogFilter').value.toLowerCase();
  return !filter || el.dataset.text.includes(filter);
}

function applyLogFilter() {
  for (const el of document.querySelectorAll('#dLog .ll')) {
    el.style.display = logLineVisible(el) ? '' : 'none';
  }
}

function appendLogLines(lines) {
  const box = document.getElementById('dLog');
  const empty = box.querySelector('.empty');
  if (empty && lines.length) empty.remove();
  const follow = box.scrollTop + box.clientHeight >= box.scrollHeight - 8;
  for (const l of lines) {
    const el = document.createElement('div');
    el.className = lineClass(l);
    const t = document.createElement('span');
    t.className = 'lt';
    t.textContent = l.src === 'sup' ? l.at + ' ⚑' : l.at;
    el.appendChild(t);
    el.appendChild(document.createTextNode(l.text));
    el.dataset.text = (l.at + ' ' + l.text).toLowerCase();
    if (!logLineVisible(el)) el.style.display = 'none';
    box.appendChild(el);
  }
  while (box.children.length > 600) box.firstChild.remove();
  if (follow && lines.length) box.scrollTop = box.scrollHeight;
}

document.getElementById('dLogErr').addEventListener('click', () => {
  logErrOnly = !logErrOnly;
  document.getElementById('dLogErr').classList.toggle('on', logErrOnly);
  applyLogFilter();
});

let logLiveMode = true;   // false while viewing a past day (no live streaming)

async function pollLog(id) {
  if (!logLiveMode) return;   // a historical day is pinned; don't append live lines
  let r;
  try {
    r = await (await fetch('/api/log/' + encodeURIComponent(id) + '?after=' + logCursor)).json();
  } catch { return; }
  if (detailId !== id || !logLiveMode) return;
  logCursor = r.next;
  appendLogLines(r.lines);
}

// Populate the date picker with the days that have stored logs.
async function loadLogDays(id) {
  const sel = document.getElementById('dLogDate');
  sel.replaceChildren(Object.assign(document.createElement('option'), {value: '', textContent: 'live'}));
  let dates = [];
  try { dates = (await (await fetch('/api/logdays/' + encodeURIComponent(id))).json()).dates || []; } catch {}
  const today = new Date().toISOString().slice(0, 10);
  for (const d of dates) {
    if (d === today) continue;   // today is the live view
    sel.appendChild(Object.assign(document.createElement('option'), {value: d, textContent: d}));
  }
}

// Switch between the live ring and a static past day.
document.getElementById('dLogDate').addEventListener('change', async e => {
  const date = e.target.value;
  const box = document.getElementById('dLog');
  box.replaceChildren();
  // The date drives the screenshot scrubber too: pick a past day and both the
  // log and the day's screenshots follow it; 'live' returns to today.
  stopScrubPlay();
  loadThumbTimes(detailId, date);
  if (!date) {                    // back to live
    logLiveMode = true;
    logCursor = 0;
    return;                       // the poll cycle refills from the ring
  }
  logLiveMode = false;
  try {
    const r = await (await fetch('/api/log/' + encodeURIComponent(detailId) +
                                 '?date=' + encodeURIComponent(date))).json();
    appendLogLines(r.lines);
    if (r.truncated) appendLogLines([{at: '', src: 'sup', text: '(older lines truncated)'}]);
  } catch {}
});

// Download logs + images for a range as a zip.
document.getElementById('dLogDl').addEventListener('change', e => {
  const range = e.target.value;
  e.target.value = '';
  if (!range || !detailId) return;
  const a = document.createElement('a');
  a.href = '/api/logdownload/' + encodeURIComponent(detailId) + '?range=' + range;
  a.download = '';
  document.body.appendChild(a);
  a.click();
  a.remove();
});

document.getElementById('dLogFilter').addEventListener('input', applyLogFilter);

function syncImages(app) {
  const cont = document.getElementById('dImages');
  const names = Object.keys(app.images || {});
  for (const el of [...cont.children]) {
    if (!names.includes(el.dataset.name)) el.remove();
  }
  for (const n of names) {
    let fig = [...cont.children].find(el => el.dataset.name === n);
    if (!fig) {
      fig = document.createElement('figure');
      fig.dataset.name = n;
      fig.innerHTML = '<img><figcaption></figcaption>';
      fig.querySelector('figcaption').textContent = n;
      cont.appendChild(fig);
    }
    const s = app.images[n];
    const img = fig.querySelector('img');
    if (img.dataset.seq != s) {
      img.dataset.seq = s;
      img.src = '/api/image/' + encodeURIComponent(app.id) + '/' + encodeURIComponent(n) + '?s=' + s;
    }
  }
}

// ---- wall ----

async function refresh() {
  let apps;
  try {
    const r = await fetch('/api/apps');
    if (r.status === 401) { showLogin(); return; }
    apps = await r.json();
  } catch { return; }
  lastApps = apps;

  const grid = document.getElementById('grid');
  document.getElementById('empty').hidden = apps.length > 0;
  const alive = new Set();

  for (const app of apps) {
    if (app.hidden) continue;             // hidden from the wall (still in settings)
    alive.add('app-' + app.id);
    let el = document.getElementById('app-' + app.id);
    if (!el) { el = card(app); grid.appendChild(el); }

    const offline = app.reported && app.offline;
    el.classList.toggle('stale', !!app.offline);
    el.dataset.group = app.group || '';
    el.querySelector('.label').textContent = app.id;
    const gb = el.querySelector('.gbadge');
    gb.hidden = !app.group;
    if (app.group) gb.textContent = '[' + app.group + ']';
    el.querySelector('.stats').textContent = wallStats(app);
    // Offline: the last screenshot is blurred (CSS) with a text overlay on top.
    const off = el.querySelector('.offlay');
    off.hidden = !offline;
    if (offline) off.querySelector('.who').textContent = app.id;   // name only; last-seen is in the meta below
    const badge = el.querySelector('.abadge');
    badge.hidden = !(app.alerts > 0);
    if (app.alerts > 0) badge.textContent = '\u26a0 ' + app.alerts;

    // A --no-screenshots venue: say so instead of a stale or blank thumbnail.
    const none = el.querySelector('.none');
    const noImg = ((app.health || {}).caps || {}).screenshots === false;
    none.textContent = noImg ? 'sends no images' : 'no thumbnail';
    if (noImg) {
      el.querySelector('img').hidden = true;
      none.hidden = false;
      delete seq[app.id];                 // reload the thumbnail if the mode is lifted
    } else if (app.thumbSeq > 0 && seq[app.id] !== app.thumbSeq) {
      seq[app.id] = app.thumbSeq;
      const img = el.querySelector('img');
      img.src = '/api/thumb/' + encodeURIComponent(app.id) + '?s=' + app.thumbSeq;
      img.hidden = false;
      el.querySelector('.none').hidden = true;
    }
  }
  for (const el of [...grid.children]) {
    if (!alive.has(el.id)) el.remove();
  }
  // Hidden apps are off the wall, so they don't count toward the summary either.
  const counted = apps.filter(a => !a.hidden);
  const ok = counted.filter(a => a.reported && !a.offline).length;
  document.getElementById('summary').textContent =
    counted.length === 0 ? '' : `${ok}/${counted.length} healthy`;

  renderTabs(apps);
  applyTabFilter();
  renderDetail();
  loadTenant(false);
}

)HTML"
R"HTML(// ---- remote desktop links + descriptions ----
// IDs come checked from the server; they are checked again here before a
// link is made, against the same strict patterns (RemoteDesktop.h). A link
// carries the ID only: no host, key or password.
const RD_NUM = /^[0-9]{6,12}$/;
const RD_RUSTDESK_CUSTOM = /^[A-Za-z][A-Za-z0-9_-]{5,15}$/;
const RD_ANYDESK_ALIAS = /^[A-Za-z0-9][A-Za-z0-9._-]{0,47}@[A-Za-z0-9][A-Za-z0-9-]{0,31}$/;
const RD_NAMES = { 'rustdesk': 'RustDesk', 'anydesk': 'AnyDesk', 'teamviewer': 'TeamViewer',
                   'chrome-remote-desktop': 'Chrome Remote Desktop' };

function rdIdOk(tool, id) {
  if (typeof id !== 'string') return false;
  if (tool === 'rustdesk') return RD_NUM.test(id) || RD_RUSTDESK_CUSTOM.test(id);
  if (tool === 'anydesk' || tool === 'teamviewer') return RD_NUM.test(id);
  return false;
}

// Clipboard: the async API needs https or localhost; a plain-http dashboard
// falls back to a hidden textarea + execCommand.
async function copyText(text, btn) {
  let ok = false;
  try { await navigator.clipboard.writeText(text); ok = true; } catch {}
  if (!ok) {
    const ta = document.createElement('textarea');
    ta.value = text; ta.style.position = 'fixed'; ta.style.opacity = '0';
    document.body.appendChild(ta); ta.select();
    try { ok = document.execCommand('copy'); } catch {}
    ta.remove();
  }
  const label = btn.dataset.label || btn.textContent;
  btn.dataset.label = label;
  btn.textContent = ok ? 'copied' : 'copy failed';
  setTimeout(() => { btn.textContent = label; }, 1500);
}

function rdButton(label, text) {
  const b = document.createElement('button');
  b.className = 'miniBtn'; b.textContent = label;
  b.addEventListener('click', () => copyText(text, b));
  return b;
}

function rdLink(label, href, newTab) {
  const a = document.createElement('a');
  a.className = 'miniBtn rdOpen'; a.textContent = label; a.href = href;
  if (newTab) { a.target = '_blank'; a.rel = 'noopener noreferrer'; }
  return a;
}

function rdSpan(cls, text) {
  const s = document.createElement('span');
  s.className = cls; s.textContent = text;
  return s;
}

function rdRow(t) {
  const row = document.createElement('div');
  row.className = 'rdRow'; row.dataset.tool = t.tool;
  row.append(rdSpan('rdName', RD_NAMES[t.tool] || t.tool));
  const id = rdIdOk(t.tool, t.id) ? t.id : '';
  const alias = t.tool === 'anydesk' && RD_ANYDESK_ALIAS.test(t.alias || '') ? t.alias : '';
  if (t.tool === 'chrome-remote-desktop') {
    row.append(rdSpan('rdNote', 'installed (no ID: the host belongs to a Google account)'),
               rdLink('Open Chrome Remote Desktop', 'https://remotedesktop.google.com/access', true));
  } else if (!id && !alias) {
    row.append(rdSpan('rdNote', 'installed, ID unknown'));
  } else {
    if (id) row.append(Object.assign(document.createElement('code'), {className: 'rdId', textContent: id}),
                       rdButton('Copy ID', id));
    if (alias) row.append(Object.assign(document.createElement('code'), {className: 'rdAlias', textContent: alias}),
                          rdButton('Copy alias', alias));
    if (t.tool === 'rustdesk') row.append(rdLink('Open in RustDesk', 'rustdesk://' + id));
    if (t.tool === 'anydesk') row.append(rdLink('Open in AnyDesk', 'anydesk:' + (id || alias)));
    // TeamViewer has no documented link; its command line takes -i <ID>.
    if (t.tool === 'teamviewer') row.append(rdButton('Copy command', 'TeamViewer -i ' + id));
  }
  if (t.version) row.append(rdSpan('rdNote', 'version ' + t.version));
  if (t.tool === 'rustdesk' && t.config) {
    const server = t.server || '';
    if (!server || /(^|\.)rustdesk\.com(:\d+)?$/i.test(server)) {
      row.append(rdSpan('rdNote', 'public server (RustDesk describes it as for testing)'));
    } else {
      row.append(rdSpan('rdNote', 'server ' + server));
      const api = t.apiServer || '';
      if (!api) row.append(rdSpan('rdWarn', 'api-server is not set: RustDesk then talks plain http to port 21114 of the server host. Set api-server explicitly at the venue.'));
      else if (/^http:\/\//i.test(api)) row.append(rdSpan('rdWarn', 'api-server uses plain http:// (' + api + ')'));
    }
  }
  return row;
}

let rdShown = null;   // JSON of what the box shows (no rebuild while unchanged)
function renderRd(app) {
  const list = Array.isArray(app.remoteDesktop) ? app.remoteDesktop : [];
  document.getElementById('dRdWrap').hidden = list.length === 0;
  const key = app.id + ' ' + JSON.stringify(list);
  if (key === rdShown) return;
  rdShown = key;
  document.getElementById('dRd').replaceChildren(...list.map(rdRow));
}

// One editor for both descriptions: p = element id prefix ('dDesc' / 'tenant').
const descEditing = {};
function descShow(p, text, canEdit) {
  const t = document.getElementById(p === 'dDesc' ? 'dDescText' : 'tenantText');
  t.textContent = text || (canEdit ? 'No description yet.' : '');
  t.classList.toggle('empty', !text);
  document.getElementById(p === 'dDesc' ? 'dDescEdit' : 'tenantEdit').hidden = !canEdit || !!descEditing[p];
}
function descOpen(p, text) {
  descEditing[p] = true;
  const inp = document.getElementById(p + 'Input');
  inp.value = text || '';
  document.getElementById(p + 'Form').hidden = false;
  document.getElementById(p === 'dDesc' ? 'dDescText' : 'tenantText').hidden = true;
  document.getElementById(p + 'Err').textContent = '';
  document.getElementById(p === 'dDesc' ? 'dDescEdit' : 'tenantEdit').hidden = true;
  descCount(p);
  inp.focus();
}
function descClose(p) {
  descEditing[p] = false;
  document.getElementById(p + 'Form').hidden = true;
  document.getElementById(p === 'dDesc' ? 'dDescText' : 'tenantText').hidden = false;
}
function descCount(p) {
  const n = [...document.getElementById(p + 'Input').value].length;
  document.getElementById(p + 'Count').textContent = n + ' / 2000';
}
const DESC_PLACEHOLDER = 'Where it is installed, who to call at the venue, which remote desktop tool it uses...';
for (const p of ['dDesc', 'tenant']) {
  const inp = document.getElementById(p + 'Input');
  inp.placeholder = DESC_PLACEHOLDER;
  inp.addEventListener('input', () => descCount(p));
  document.getElementById(p + 'Cancel').addEventListener('click', () => {
    descClose(p);
    if (p === 'dDesc') renderDetail(); else renderTenant();
  });
}

const canEditDesc = () => myRole !== 'viewer';
function renderDesc(app) {
  const canEdit = canEditDesc();
  document.getElementById('dDescWrap').hidden = !app.description && !canEdit;
  if (!descEditing.dDesc) descShow('dDesc', app.description || '', canEdit);
}
document.getElementById('dDescEdit').addEventListener('click', () => {
  const app = lastApps.find(a => a.id === detailId);
  if (app) descOpen('dDesc', app.description);
});
document.getElementById('dDescSave').addEventListener('click', async () => {
  const id = detailId, text = document.getElementById('dDescInput').value;
  const r = await fetch('/api/app/description', { method: 'POST',
    headers: {'Content-Type': 'application/json'}, body: JSON.stringify({ app: id, text }) });
  if (!r.ok) { document.getElementById('dDescErr').textContent = await r.text() || ('HTTP ' + r.status); return; }
  const app = lastApps.find(a => a.id === id);
  if (app) app.description = text.replace(/\r/g, '');
  descClose('dDesc');
  renderDetail();
});

let tenant = { description: '' }, tenantAt = 0;
function renderTenant() {
  const canEdit = canEditDesc();
  document.getElementById('tenantWrap').hidden = !tenant.description && !canEdit;
  if (!descEditing.tenant) descShow('tenant', tenant.description, canEdit);
  document.getElementById('tenantMeta').textContent = tenant.editedBy
    ? 'edited by ' + tenant.editedBy + ' at ' + (tenant.editedAt || '').replace('T', ' ') : '';
}
async function loadTenant(force) {
  if (!force && Date.now() - tenantAt < 30000) return;
  tenantAt = Date.now();
  try {
    const r = await fetch('/api/tenant');
    if (!r.ok) return;
    tenant = await r.json();
  } catch { return; }
  renderTenant();
}
document.getElementById('tenantEdit').addEventListener('click', () => descOpen('tenant', tenant.description));
document.getElementById('tenantSave').addEventListener('click', async () => {
  const text = document.getElementById('tenantInput').value;
  const r = await fetch('/api/tenant/description', { method: 'POST',
    headers: {'Content-Type': 'application/json'}, body: JSON.stringify({ text }) });
  if (!r.ok) { document.getElementById('tenantErr').textContent = await r.text() || ('HTTP ' + r.status); return; }
  descClose('tenant');
  loadTenant(true);
});

)HTML"
R"HTML(// ---- wall tabs (client-side group filter, selection persisted) ----

let activeTab = localStorage.getItem('abTab') || 'all';

function groupsPresent(apps) {
  const set = new Set();
  let ungrouped = false;
  for (const a of apps) { if (a.group) set.add(a.group); else ungrouped = true; }
  return { groups: [...set].sort(), ungrouped };
}

// Tabs appear only when at least one group exists; "ungrouped" only when the
// visible set actually mixes grouped and ungrouped apps.
function renderTabs(apps) {
  const bar = document.getElementById('tabs');
  const { groups, ungrouped } = groupsPresent(apps);
  if (groups.length === 0) { bar.hidden = true; bar.replaceChildren(); return; }
  const names = ['all', ...groups];
  if (ungrouped) names.push('ungrouped');
  if (!names.includes(activeTab)) activeTab = 'all';
  bar.hidden = false;
  bar.replaceChildren(...names.map(name => {
    const el = document.createElement('div');
    el.className = 'tab' + (name === activeTab ? ' active' : '');
    el.textContent = name;
    el.addEventListener('click', () => {
      activeTab = name;
      localStorage.setItem('abTab', name);
      renderTabs(lastApps);
      applyTabFilter();
    });
    return el;
  }));
}

function applyTabFilter() {
  for (const el of document.querySelectorAll('#grid .card')) {
    const g = el.dataset.group || '';
    const show = activeTab === 'all'
      || (activeTab === 'ungrouped' ? g === '' : g === activeTab);
    el.style.display = show ? '' : 'none';
  }
}

// ---- settings page (admin only except AI clients; the server enforces rank 3
// regardless) ----

function byId(id) { return document.getElementById(id); }
function stCell(text) { const e = document.createElement('td'); e.textContent = text; return e; }
function stMsg(cols, msg) {
  const tr = document.createElement('tr');
  const c = document.createElement('td');
  c.colSpan = cols; c.textContent = msg; c.style.color = '#6b727e';
  tr.appendChild(c);
  return tr;
}
function stReveal(id, text) { const el = byId(id); el.textContent = text; el.hidden = false; }
async function stPost(path, body) {
  return fetch(path, { method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body) });
}

byId('gearBtn').addEventListener('click', openSettings);
byId('sClose').addEventListener('click', () => byId('settings').hidden = true);
byId('settings').addEventListener('click', e => {
  if (e.target === byId('settings')) byId('settings').hidden = true;
});
document.addEventListener('keydown', e => {
  if (e.key === 'Escape') byId('settings').hidden = true;
});

function showSettingsPane(pane) {
  for (const t of document.querySelectorAll('.sTab'))
    t.classList.toggle('active', t.dataset.pane === pane);
  for (const id of ['pApps', 'pOps', 'pNotify', 'pAi']) byId(id).hidden = (id !== pane);
}
for (const t of document.querySelectorAll('.sTab'))
  t.addEventListener('click', () => showSettingsPane(t.dataset.pane));

async function openSettings() {
  byId('settings').hidden = false;
  byId('sOpToken').hidden = true;
  byId('sPairOut').hidden = true;
  byId('sShareOut').hidden = true;
  byId('sSinkOut').hidden = true;
  loadSettingsAi();
  showSettingsPane(settingsAdmin ? 'pApps' : 'pAi');
  if (!settingsAdmin) return;
  loadSettingsApps();
  loadSettingsOps();
  loadSettingsShares();
  loadSettingsSinks();
}

)HTML"
R"HTML(// ---- Notify tab: fleet-wide webhook sinks (sinks.json) --------------------
// Rows are edited in place; Save all posts the whole array and re-arms the
// notifier. Test fires the ROW AS EDITED (not as saved) so a URL can be
// verified before committing.
let sinkRows = [];   // plain config objects backing the table

// The working copy is saved per row: any edit marks the row dirty and reveals
// a Save button beside Test; deletes confirm and persist immediately. "Save
// all" only appears while something is dirty.
function markSinkDirty(cfg) { cfg._dirty = true; renderSinkButtons(); }

function cleanSinkRows() {
  return sinkRows.map(c => { const o = { ...c }; delete o._dirty; return o; });
}

async function saveSinks(note) {
  const out = byId('sSinkOut');
  out.hidden = false;
  try {
    const r = await (await stPost('/api/admin/sinks', cleanSinkRows())).json();
    sinkRows.forEach(c => delete c._dirty);
    out.textContent = (note || 'saved') + ' — ' + r.armed + ' sink(s) armed';
    renderSinkRows();
  } catch {
    out.textContent = 'save failed';
  }
}

function sinkRowEl(cfg, idx) {
  const tr = document.createElement('tr');
  const presets = ['slack', 'discord', 'ntfy', 'uptime-kuma', ''];
  const sel = document.createElement('select');
  sel.style.width = '100%';   // fit the cell: an overflowing select makes the
                              // td paint its text-overflow ellipsis as a stray dot
  sel.replaceChildren(...presets.map(p =>
    new Option(p === '' ? 'generic' : p, p, false, (cfg.preset || '') === p)));
  sel.addEventListener('change', () => {
    cfg.preset = sel.value;
    if (cfg.preset) delete cfg.body;   // a stale body would override the preset
    cfg._dirty = true;
    renderSinkRows();
  });
  const url = Object.assign(document.createElement('input'),
                            {value: cfg.url || '', placeholder: 'https://hooks...'});
  url.style.width = '95%';
  url.addEventListener('input', () => { cfg.url = url.value.trim(); markSinkDirty(cfg); });
  const ev = Object.assign(document.createElement('input'),
                           {value: (cfg.events || []).join(','), placeholder: 'all'});
  ev.style.width = '90%';
  ev.addEventListener('input', () => {
    cfg.events = ev.value.split(',').map(s => s.trim()).filter(Boolean);
    if (!cfg.events.length) delete cfg.events;
    markSinkDirty(cfg);
  });
  const sc = Object.assign(document.createElement('input'),
                           {value: (cfg.scope || []).join(','), placeholder: 'all apps'});
  sc.style.width = '90%';
  sc.addEventListener('input', () => {
    cfg.scope = sc.value.split(',').map(s => s.trim()).filter(Boolean);
    if (!cfg.scope.length) delete cfg.scope;
    markSinkDirty(cfg);
  });
  const save = Object.assign(document.createElement('button'),
                             {className: 'sBtn sinkSave', textContent: 'Save'});
  save.hidden = !cfg._dirty;
  save.addEventListener('click', () => saveSinks());
  const test = Object.assign(document.createElement('button'),
                             {className: 'sBtn', textContent: 'Test'});
  test.addEventListener('click', async () => {
    test.disabled = true; test.textContent = '...';
    let r;
    try { r = await (await stPost('/api/admin/sinks/test', cfg)).json(); }
    catch { r = { ok: false, error: 'request failed' }; }
    test.disabled = false; test.textContent = 'Test';
    const out = byId('sSinkOut');
    out.hidden = false;
    out.textContent = r.ok ? 'test delivered (' + (r.status || '?') + ')'
                           : 'test FAILED: ' + (r.error || 'unknown');
  });
  const del = Object.assign(document.createElement('button'),
                            {className: 'sXBtn', title: 'remove this notification'});
  del.addEventListener('click', () => {
    const what = (cfg.preset || 'generic') + (cfg.url ? ' → ' + cfg.url : '');
    if (!confirm('Remove this notification?\n' + what)) return;
    sinkRows.splice(idx, 1);
    saveSinks('removed');   // deletes persist immediately
  });
  for (const el of [sel, url, ev, sc]) {
    const td = document.createElement('td');
    td.appendChild(el);
    tr.appendChild(td);
  }
  const acts = document.createElement('td');
  acts.className = 'acts';
  acts.append(save, test, del);
  tr.appendChild(acts);
  return tr;
}

// Re-sync only the per-row Save buttons + "Save all" visibility (cheap; the
// full renderSinkRows would drop input focus mid-typing).
function renderSinkButtons() {
  const rows = byId('sSinks').querySelectorAll('tr');
  let i = 0;
  for (const cfg of sinkRows) {
    const btn = rows[i] && rows[i].querySelector('.sinkSave');
    if (btn) btn.hidden = !cfg._dirty;
    i += cfg.preset ? 1 : 2;   // generic rows have a body sub-row
  }
  byId('sSinkSave').hidden = !sinkRows.some(c => c._dirty);
}

// A generic sink gets a second row: the JSON body template with the four
// placeholders. Presets keep their body to themselves (that's the point).
function sinkBodyRowEl(cfg) {
  const tr = document.createElement('tr');
  const td = document.createElement('td');
  td.colSpan = 5;
  const body = Object.assign(document.createElement('input'), {
    value: cfg.body || '',
    placeholder: '{"app":"{{app}}","event":"{{event}}","msg":"{{msg}}","time":"{{time}}"}  (blank = this default)',
  });
  body.style.width = '97%';
  body.style.font = '11px ui-monospace, Menlo, monospace';
  body.addEventListener('input', () => {
    cfg.body = body.value.trim();
    if (!cfg.body) delete cfg.body;
    markSinkDirty(cfg);
  });
  td.appendChild(body);
  tr.appendChild(td);
  return tr;
}

function renderSinkRows() {
  const tb = byId('sSinks');
  if (!sinkRows.length) {
    tb.replaceChildren(stMsg(5, 'no notifications yet — Add one and Test it'));
    byId('sSinkSave').hidden = true;
    return;
  }
  tb.replaceChildren(...sinkRows.flatMap((cfg, i) => {
    const rows = [sinkRowEl(cfg, i)];
    if (!cfg.preset) rows.push(sinkBodyRowEl(cfg));
    return rows;
  }));
  byId('sSinkSave').hidden = !sinkRows.some(c => c._dirty);
}

async function loadSettingsSinks() {
  try { sinkRows = await (await fetch('/api/admin/sinks')).json(); } catch { sinkRows = []; }
  if (!Array.isArray(sinkRows)) sinkRows = [];
  renderSinkRows();
}

byId('sSinkAdd').addEventListener('click', () => {
  sinkRows.push({ preset: 'slack', url: '', _dirty: true });
  renderSinkRows();
});

byId('sSinkSave').addEventListener('click', () => saveSinks());
)HTML"
R"HTML(

// One "Apps" table over every app-id this server knows: the union of apps
// that have reported and app-ids that hold an agent token (an app can be
// provisioned before it first connects). Each row carries its group and its
// token status — "app" and "agent token" are the same identity, so they live
// together instead of in two mismatched sections.
async function loadSettingsApps() {
  const tb = byId('sApps');
  let apps = [], agents = [];
  try { apps = await (await fetch('/api/apps')).json(); } catch {}
  try { agents = await (await fetch('/api/admin/agents')).json(); } catch {}
  const byIdMap = new Map();
  for (const a of apps) byIdMap.set(a.id, { id: a.id, group: a.group || '', hash: null, hidden: !!a.hidden });
  for (const g of agents) {
    const e = byIdMap.get(g.id) || { id: g.id, group: '', hash: null };
    e.hash = g.hashPrefix || '';
    byIdMap.set(g.id, e);
  }
  const rows = [...byIdMap.values()].sort((x, y) => x.id < y.id ? -1 : 1);
  if (!rows.length) { tb.replaceChildren(stMsg(4, 'no apps yet — mint a pairing code below')); return; }
  tb.replaceChildren(...rows.map(a => {
    const tr = document.createElement('tr');
    // group cell: input + Save
    const inp = document.createElement('input');
    inp.value = a.group; inp.placeholder = 'ungrouped'; inp.style.width = '60%';
    const save = document.createElement('button');
    save.className = 'sBtn'; save.textContent = 'Save'; save.style.marginLeft = '4px';
    save.addEventListener('click', async () => {
      await stPost('/api/admin/group', { app: a.id, group: inp.value.trim() });
      save.textContent = 'Saved'; setTimeout(() => save.textContent = 'Save', 1200);
    });
    const tdG = document.createElement('td'); tdG.append(inp, save);
    // token cell
    const tdT = stCell(a.hash === null ? 'none' : a.hash + '...');
    if (a.hash === null) tdT.style.color = '#6b727e';
    // actions
    const pc = document.createElement('button');
    pc.className = 'sBtn'; pc.textContent = 'Pairing code';
    pc.addEventListener('click', () => mintPairCode(a.id));
    const tdX = document.createElement('td'); tdX.className = 'acts'; tdX.append(pc);
    // Hide/Show on the wall (restorable, not a delete).
    const hb = document.createElement('button');
    hb.className = 'sBtn'; hb.textContent = a.hidden ? 'Show' : 'Hide';
    hb.addEventListener('click', async () => {
      await stPost('/api/admin/app/hide', { app: a.id, hidden: !a.hidden });
      loadSettingsApps();
    });
    tdX.append(hb);
    if (a.hash !== null) {
      const rv = document.createElement('button');
      rv.className = 'sXBtn'; rv.title = 'Revoke this token';
      rv.addEventListener('click', async () => {
        if (!confirm('Revoke the token for "' + a.id + '"? It stops authenticating on its next push.')) return;
        await stPost('/api/admin/agent/revoke', { id: a.id });
        loadSettingsApps();
      });
      tdX.append(rv);
    }
    if (a.hidden) tr.style.opacity = '.5';   // hidden from the wall
    tr.append(stCell(a.id), tdG, tdT, tdX);
    return tr;
  }));
}

async function loadSettingsOps() {
  const tb = byId('sOps');
  let ops = [];
  try { ops = await (await fetch('/api/admin/operators')).json(); } catch {}
  if (!ops.length) { tb.replaceChildren(stMsg(5, 'open mode — no operators registered')); return; }
  tb.replaceChildren(...ops.map(o => {
    const tr = document.createElement('tr');
    const si = document.createElement('input');
    si.value = (o.scope || []).join(','); si.placeholder = 'all'; si.style.width = '62%';
    const sset = document.createElement('button');
    sset.className = 'sBtn'; sset.textContent = 'Set'; sset.style.marginLeft = '6px';
    sset.addEventListener('click', async () => {
      const r = await stPost('/api/admin/operator/scope', { name: o.name, scope: si.value.trim() });
      if (!r.ok) { alert('error: ' + (await r.text())); return; }
      sset.textContent = 'Set!'; setTimeout(() => sset.textContent = 'Set', 1200);
    });
    // Plain cell (not .acts): the input starts at the column's left edge, in
    // line with the SCOPE header and the tfoot's new-entry field.
    const tdS = document.createElement('td'); tdS.append(si, sset);
    const lc = document.createElement('button');
    lc.className = 'sBtn'; lc.textContent = 'Login code';
    lc.addEventListener('click', async () => {
      const r = await stPost('/api/admin/login-code', { name: o.name });
      if (r.ok) { const j = await r.json();
        stReveal('sOpToken', 'login code for ' + o.name + ': ' + j.code + '  (valid 10 min)'); }
    });
    const rv = document.createElement('button');
    rv.className = 'sXBtn'; rv.title = 'Revoke this operator';
    rv.addEventListener('click', async () => {
      if (!confirm('Revoke operator "' + o.name + '"? Their sessions die immediately.')) return;
      const r = await stPost('/api/admin/operator/revoke', { name: o.name });
      if (!r.ok) alert('error: ' + (await r.text()));
      loadSettingsOps();
    });
    const tdX = document.createElement('td'); tdX.className = 'acts'; tdX.append(lc, rv);
    tr.append(stCell(o.name), stCell(o.role), tdS, stCell(o.created || ''), tdX);
    return tr;
  }));
}

byId('sOpAdd').addEventListener('click', async () => {
  const name = byId('sOpName').value.trim();
  if (!name) return;
  const r = await stPost('/api/admin/operator/new',
    { name, role: byId('sOpRole').value, scope: byId('sOpScope').value.trim() });
  if (r.ok) {
    const j = await r.json();
    stReveal('sOpToken', 'token for ' + j.name + ' (shown ONCE — copy it now):\n' + j.token +
      (j.disconnected ? '\nAI clients disconnected: ' + j.disconnected : ''));
    byId('sOpName').value = ''; byId('sOpScope').value = '';
    loadSettingsOps();
  } else {
    stReveal('sOpToken', 'error: ' + (await r.text()));
  }
});

function fmtShareExpiry(exp) {
  return exp ? new Date(exp * 1000).toISOString().slice(0, 10) : 'never';
}
async function loadSettingsShares() {
  const tb = byId('sShares');
  let shares = [];
  try { shares = await (await fetch('/api/admin/shares')).json(); } catch {}
  if (!shares.length) { tb.replaceChildren(stMsg(4, 'no share links yet')); return; }
  tb.replaceChildren(...shares.map(s => {
    const tr = document.createElement('tr');
    const rv = document.createElement('button');
    rv.className = 'sXBtn'; rv.title = 'Revoke this share link';
    rv.addEventListener('click', async () => {
      if (!confirm('Revoke this share link? It stops working immediately.')) return;
      await stPost('/api/admin/share/revoke', { id: s.id });
      loadSettingsShares();
    });
    const tdX = document.createElement('td'); tdX.className = 'acts'; tdX.append(rv);
    tr.append(stCell((s.scope || []).join(', ') || 'all'),
              stCell(fmtShareExpiry(s.expires)), stCell(s.created || ''), tdX);
    return tr;
  }));
}

async function loadSettingsAi() {
  const tb = byId('sAi');
  let j = null;
  try { const r = await fetch('/api/ai-clients'); if (r.ok) j = await r.json(); } catch {}
  if (!j) { tb.replaceChildren(stMsg(7, 'could not read the list')); return; }
  byId('sAiHow').hidden = !j.offered;
  byId('sAiOpen').hidden = j.offered || j.reason !== 'open';
  byId('sAiNo').hidden = j.offered || j.reason === 'open';
  if (j.offered) byId('sAiCmd').textContent = 'claude mcp add --transport http anchorbolt ' + j.mcpUrl;
  if (!j.clients.length) { tb.replaceChildren(stMsg(7, 'no AI clients connected')); return; }
  const ago = t => fmtAgo(Math.max(0, Math.floor(Date.now() / 1000) - t)) + ' ago';
  const cell = (text, label) => {
    const td = stCell(text); td.title = text;
    if (label) td.dataset.label = label;   // shown at phone width only
    return td;
  };
  tb.replaceChildren(...j.clients.map(c => {
    const tr = document.createElement('tr');
    const rv = document.createElement('button');
    rv.className = 'sXBtn'; rv.title = 'Revoke this AI client';
    rv.addEventListener('click', async () => {
      if (!confirm('Revoke "' + c.client + '" of ' + c.operator + '? It stops working immediately.')) return;
      const r = await stPost('/api/ai-clients/revoke', { id: c.id });
      if (!r.ok) alert('error: ' + (await r.text()));
      loadSettingsAi();
    });
    const tdX = document.createElement('td'); tdX.className = 'acts'; tdX.append(rv);
    tr.append(cell(c.client), cell(c.redirectHost, 'goes to'), cell(c.operator, 'operator'),
              cell(c.access === 'operate' ? 'read, operate' : 'read only', 'access'),
              cell(ago(c.created), 'added'), cell(ago(c.lastUsed), 'used'), tdX);
    return tr;
  }));
}

byId('sShareAdd').addEventListener('click', async () => {
  const r = await stPost('/api/admin/share/new',
    { scope: byId('sShareScope').value.trim(), days: parseInt(byId('sShareDays').value, 10) || 0 });
  if (r.ok) {
    const j = await r.json();
    stReveal('sShareOut', 'share link (copy & send — grants read-only access to the scope):\n'
             + location.origin + '/?share=' + j.token);
    byId('sShareScope').value = ''; byId('sShareDays').value = '';
    loadSettingsShares();
  } else {
    stReveal('sShareOut', 'error: ' + (await r.text()));
  }
});

async function mintPairCode(app) {
  const r = await stPost('/api/admin/pair-code', { app });
  if (r.ok) {
    const j = await r.json();
    stReveal('sPairOut', 'pairing code for ' + app + ': ' + j.code + '  (valid 10 min)\n'
      + 'on the app machine: anchorbolt start --pair ' + j.code + ' --server <this server url>');
    loadSettingsApps();   // a code provisions the app-id — show it in the table
  } else {
    stReveal('sPairOut', 'error: ' + (await r.text()));
  }
}

byId('sPairBtn').addEventListener('click', () => {
  const app = byId('sPairApp').value.trim();
  if (app) { mintPairCode(app); byId('sPairApp').value = ''; }
});

refresh();
setInterval(refresh, 3000);
</script>
</body>
</html>
)HTML";

// Webhook setup guide behind /help/notify — kept deliberately short: each
// service is three steps ending in "paste the URL". A Slack-specific connect
// button was considered and rejected: webhook creation happens inside Slack's
// own admin UI either way, so a button can't shorten anything.
const char* kNotifyHelpHtml = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>AnchorBolt — webhook setup</title>
<style>
  body { background: #16181d; color: #d4d7dd; margin: 0 auto; max-width: 720px;
         padding: 32px 20px 64px;
         font: 14px/1.7 -apple-system, "Segoe UI", Roboto, sans-serif; }
  h1 { font-size: 20px; letter-spacing: .03em; }
  h2 { font-size: 16px; margin-top: 32px; border-bottom: 1px solid #2a2e36;
       padding-bottom: 6px; }
  ol { padding-left: 22px; }
  li { margin: 6px 0; }
  code { background: #23262d; border-radius: 4px; padding: 1px 6px;
         font: 12px ui-monospace, "SF Mono", Menlo, monospace; }
  a { color: #79b8ff; }
  .muted { color: #7d838e; font-size: 13px; }
</style>
</head>
<body>
<h1>Getting a webhook URL</h1>
<p>Every notify sink boils down to one thing: a URL AnchorBolt can POST to.
Create it in the service below, paste it into the <b>webhook url</b> field on
the Notify tab, hit <b>Test</b>, then <b>Save all</b>.</p>

<h2>Slack</h2>
<ol>
  <li>Open <a href="https://api.slack.com/apps" target="_blank" rel="noopener">api.slack.com/apps</a>
      &rarr; <b>Create New App</b> &rarr; From scratch, pick your workspace.</li>
  <li>In the app: <b>Incoming Webhooks</b> &rarr; toggle <b>On</b> &rarr;
      <b>Add New Webhook to Workspace</b> &rarr; choose the channel.</li>
  <li>Copy the generated <code>https://hooks.slack.com/services/...</code> URL.</li>
</ol>

<h2>Discord</h2>
<ol>
  <li>Server settings of the target channel &rarr; <b>Integrations</b> &rarr;
      <b>Webhooks</b> &rarr; <b>New Webhook</b>.</li>
  <li>Pick the channel, then <b>Copy Webhook URL</b>
      (<code>https://discord.com/api/webhooks/...</code>).</li>
</ol>

<h2>ntfy (no account needed)</h2>
<ol>
  <li>Pick a topic name nobody would guess, e.g. <code>myfleet-x7k2q9</code>.</li>
  <li>The URL is just <code>https://ntfy.sh/&lt;topic&gt;</code>.</li>
  <li>Subscribe to the same topic in the ntfy phone app / web app.</li>
</ol>

<h2>Uptime Kuma</h2>
<ol>
  <li>Add a monitor of type <b>Push</b>; Kuma shows a push URL
      (<code>.../api/push/&lt;token&gt;</code>). Paste that.</li>
  <li>Scope the sink to exactly one app (<code>app:&lt;id&gt;</code>) — Kuma
      gets pinged while that app's heartbeats stay fresh and alerts when
      they stop.</li>
</ol>

<p class="muted">The webhook URL is a secret: anyone holding it can post to
your channel. It is stored on the server (sinks.json in the data directory)
and shown only on the admin Notify tab.</p>
</body>
</html>
)HTML";

} // namespace

int cmdServe(const vector<string>& args) {
    ServeOptions opt;
    if (!parseArgs(args, opt)) return 1;
    if (opt.allowCommands) {
        string err;
        if (!setAllowedCommands(*opt.allowCommands, err)) {
            cerr << "anchorbolt-server serve: " << kAllowCommandsFlag << ": " << err
                 << " (groups: restart, live, update, call, reboot; or none)" << endl;
            return 1;
        }
    }
#ifndef _WIN32
    umask(077);   // new data files (registries, logs, images) are owner-only
#endif
    token::setRequireAuth(opt.requireAuth);

    fs::path dataDir = fs::absolute(opt.dataDir);
    error_code ec;
    fs::create_directories(dataDir, ec);
    if (ec) {
        cerr << "anchorbolt-server serve: cannot create data dir " << dataDir.string() << endl;
        return 1;
    }
    g_agents.dataDir = dataDir;

    // Agent authentication: every ingest and command-channel request must present a
    // valid token for its app id. Secure by default — an app reaches the fleet
    // only with a token minted here (via `token agent new` or a pairing code);
    // there is no open mode, so knowing the URL alone gets you nothing.
    auto authOk = [dataDir](const httplib::Request& req, const string& appId) {
        string d = dataDir.string();
        string h = req.get_header_value("Authorization");
        const string prefix = "Bearer ";
        if (h.rfind(prefix, 0) != 0) return false;
        return token::verify(d, appId, h.substr(prefix.size()));
    };

    // Dashboard authentication: with any operator registered, every read and
    // command endpoint wants the login cookie. The cookie carries the token
    // itself (HttpOnly — set by /api/login, sent automatically by <img> tags
    // too, which Authorization headers can't do); verification re-hashes per
    // request, so revoking an operator locks them out on their next poll.
    auto cookieNamed = [](const httplib::Request& req, const char* name) -> string {
        string c = req.get_header_value("Cookie");
        string key = string(name) + "=";
        size_t pos = c.find(key);
        if (pos == string::npos) return "";
        pos += key.size();
        size_t end = c.find(';', pos);
        return c.substr(pos, end == string::npos ? string::npos : end - pos);
    };
    // Two cookies: abtoken is the real login (persistent), abshare is a share
    // session (browser-session cookie) that OVERLAYS it while present — so
    // opening a share link shows the shared view without forgetting who you
    // are; exiting the share (or closing the browser) restores the login.
    auto cookieToken = [cookieNamed, dataDir](const httplib::Request& req) -> string {
        string sh = cookieNamed(req, "abshare");
        if (!sh.empty() && token::verifyOperator(dataDir.string(), sh)) return sh;
        return cookieNamed(req, "abtoken");
    };
    // Minimum-role gate: viewer=1 operator=2 admin=3. Open mode admits all.
    auto requireRole = [dataDir, cookieToken](const httplib::Request& req,
                                              httplib::Response& res, int minRank) {
        string d = dataDir.string();
        if (!token::operatorsEnabled(d)) return true;
        auto op = token::verifyOperator(d, cookieToken(req));
        if (op && token::roleRank(op->role) >= minRank) return true;
        // 401 = not signed in (UI shows the login overlay); 403 = signed in
        // but this role can't do that (UI hides those controls anyway).
        res.status = op ? 403 : 401;
        res.set_content(op ? "forbidden" : "unauthorized", "text/plain");
        return false;
    };

    // Commands and approvals come from a signed-in dashboard session ("os-...",
    // minted by /api/login or a login code), not from an operator token that
    // was placed in the cookie by hand. Open mode (no operators) is unaffected.
    auto requireSession = [dataDir, cookieToken, requireRole](const httplib::Request& req,
                                                              httplib::Response& res, int minRank) {
        if (!requireRole(req, res, minRank)) return false;
        if (!token::operatorsEnabled(dataDir.string())) return true;
        if (cookieToken(req).rfind("os-", 0) != 0) {
            res.status = 401;
            res.set_content("sign in again (dashboard session required)", "text/plain");
            return false;
        }
        return true;
    };

    // The operator behind this request (nullopt in open mode). Used for scope
    // filtering; role gating stays with requireRole above.
    auto currentOp = [dataDir, cookieToken](const httplib::Request& req)
        -> optional<token::Operator> {
        if (!token::operatorsEnabled(dataDir.string())) return nullopt;  // open mode
        return token::verifyOperator(dataDir.string(), cookieToken(req));
    };
    // Per-app visibility: every per-app endpoint 404s an out-of-scope app so
    // its existence never leaks to a narrowly-scoped operator. Open mode and
    // unscoped/admin operators see everything.
    auto appVisible = [dataDir, currentOp](const httplib::Request& req, const string& appId) {
        return opSeesApp(currentOp(req), dataDir.string(), appId);
    };

    httplib::Server svr;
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
    // Live streams: a slow browser should get fewer frames, not older ones.
    // The kernel would otherwise take megabytes of records (seconds of
    // frames) for it before a write blocks; with this a write waits until
    // less than 64 KB is still unsent, and the stream then picks the newest
    // frame. Set on the listener; accepted connections inherit it. Data in
    // flight is not limited, so downloads keep their speed.
    // (ANCHORBOLT_TEST_NO_NOTSENT_LOWAT=1 leaves it off: a test stand-in for
    // a platform without it, e.g. Windows; see scripts/dev/command-http-smoke.sh.)
    svr.set_socket_options([lowat = !getenv("ANCHORBOLT_TEST_NO_NOTSENT_LOWAT")](auto sock) {
        httplib::default_socket_options(sock);
#ifdef TCP_NOTSENT_LOWAT
        if (lowat) httplib::set_socket_opt(sock, IPPROTO_TCP, TCP_NOTSENT_LOWAT, 64 * 1024);
#endif
    });
    svr.new_task_queue = [n = (size_t)opt.threads]() -> httplib::TaskQueue* {
        // ThreadPool(base, max, ...) in the httplib bundled with TrussC; an
        // older httplib's ThreadPool(n, max_queued) would take the second
        // argument as a queue limit, so it gets a fixed pool instead.
        if constexpr (is_constructible_v<httplib::ThreadPool, size_t, size_t, size_t, time_t>)
            return new httplib::ThreadPool(n, n * kThreadGrowth + kMaxLiveStreams);
        else
            return new httplib::ThreadPool(n + kMaxLiveStreams);
    };
    // Which connections stay open: live frames, the dashboard's live poll and
    // its live-view input, and control polls in a fast phase (that handler
    // decides). Every other reply says Connection: close. httplib already
    // closes after an error reply.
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
    });
    // Every reply on a venue endpoint is JSON (Proto.h): a status that comes
    // without our JSON body (httplib's own 413 for a body over the payload
    // cap, 415, 400 for a request it cannot parse, a 404 for an unknown
    // /api/v/ path, a 500 from an exception) gets the error shape here.
    svr.set_error_handler([](const httplib::Request& req, httplib::Response& res) {
        if (req.path.rfind(proto::kPrefix, 0) != 0) return httplib::Server::HandlerResponse::Unhandled;
        if (res.get_header_value("Content-Type") == "application/json" && !res.body.empty())
            return httplib::Server::HandlerResponse::Unhandled;
        string msg = res.status == 413 ? "request body over the " + to_string(kMaxPayloadBytes) + " byte limit"
                   : res.status == 404 ? "no such venue endpoint: " + req.path
                   : "HTTP " + to_string(res.status) + (res.body.empty() ? string() : ": " + res.body.substr(0, 200));
        venueError(res, res.status, venueErrorCode(res.status), msg);
        return httplib::Server::HandlerResponse::Handled;
    });

    // Login: token in, HttpOnly cookie out. The dashboard shows an overlay
    // on any 401 and posts here.
    svr.Post("/api/login", [dataDir](const httplib::Request& req, httplib::Response& res) {
        if (!requireJson(req, res)) return;
        Json body;
        try {
            body = Json::parse(req.body);
        } catch (...) {
            res.status = 400;
            return;
        }
        string tok = jsafe::str(body, "token");
        auto op = token::verifyOperator(dataDir.string(), tok);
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
            res.set_header("Set-Cookie", "abshare=" + tok + cookieFlags(req));
        } else {
            string cookieTok = tok;
            if (tok.rfind("op-", 0) == 0) {
                cookieTok = token::mintSession(dataDir.string(), op->name);
                if (cookieTok.empty()) {
                    res.status = 500;
                    res.set_content("could not mint session", "text/plain");
                    return;
                }
            }
            res.set_header("Set-Cookie", "abtoken=" + cookieTok + cookieFlags(req) +
                           "; Max-Age=2592000");
        }
        res.set_content(Json({{"name", op->name}, {"role", op->role}}).dump(),
                        "application/json");
    });

    // Self-service device add: a logged-in operator mints a login code for
    // THEMSELVES (another session, same identity — no admin needed, no op-
    // token ever travels through a chat). Share overlays can't: "share" is a
    // pseudo-identity with no operator record to log into.
    svr.Post("/api/my/login-code", [dataDir, cookieToken](const httplib::Request& req, httplib::Response& res) {
        string d = dataDir.string();
        auto op = token::verifyOperator(d, cookieToken(req));
        if (!op) { res.status = 401; res.set_content("unauthorized", "text/plain"); return; }
        if (op->name == "share") { res.status = 403; res.set_content("forbidden", "text/plain"); return; }
        string code = token::mintCode(d, "login", op->name, 600);
        res.set_content(Json({{"code", code}, {"expiresSec", 600}}).dump(), "application/json");
    });

    // Drop only the share overlay: back to whoever was logged in underneath.
    svr.Post("/api/share/exit", [](const httplib::Request& req, httplib::Response& res) {
        res.set_header("Set-Cookie", "abshare=" + cookieFlags(req) + "; Max-Age=0");
        res.set_content("ok", "text/plain");
    });


    // OAuth for /mcp: discovery, registration, consent, tokens.
    oauth::mount(svr, {dataDir.string(), opt.publicUrl, opt.autoApprove,
                       [cookieNamed](const httplib::Request& req) { return cookieNamed(req, "abtoken"); }});

    // The fleet server is itself an MCP server. Auth: Bearer operator token
    // or an OAuth access token (Authorization header; the dashboard cookie
    // also works, for an access token it does not). Open mode admits everyone
    // at admin rank.
    svr.Post("/mcp", [dataDir, cookieToken](const httplib::Request& req, httplib::Response& res) {
        int rank = 3;
        string d = dataDir.string();
        optional<token::Operator> op;  // nullopt = open mode / full visibility
        if (token::operatorsEnabled(d)) {
            string tok;
            string h = req.get_header_value("Authorization");
            if (h.rfind("Bearer ", 0) == 0) tok = h.substr(7);
            // An access token counts in this header only, never from a cookie.
            if (tok.rfind("oa-", 0) == 0) {
                op = oauth::verifyAccess(d, tok);
            } else {
                op = token::verifyOperator(d, tok.empty() ? cookieToken(req) : tok);
            }
            if (!op) {
                oauth::challenge(req, res, !tok.empty());
                res.status = 401;
                res.set_content("unauthorized (Bearer operator token required)", "text/plain");
                return;
            }
            rank = token::roleRank(op->role);
        }
        if (!requireJson(req, res)) return;
        Json rpc = Json::parse(req.body, nullptr, false);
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
        Json params = jsafe::object(rpc, "params");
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
            Json args = jsafe::object(params, "arguments");
            reply["result"] = fleetToolCall(dataDir, name, args, rank, op);
        } else if (method == "ping") {
            reply["result"] = Json::object();
        } else {
            reply["error"] = {{"code", -32601}, {"message", "method not found: " + method}};
        }
        res.set_content(dumpSafeS(reply), "application/json");
    });

    svr.Post("/api/logout", [dataDir, cookieNamed](const httplib::Request& req, httplib::Response& res) {
        // End the session on the server too, not just in the browser.
        string cur = cookieNamed(req, "abtoken");
        if (cur.rfind("os-", 0) == 0) token::revokeSession(dataDir.string(), cur);
        res.set_header("Set-Cookie", "abtoken=" + cookieFlags(req) + "; Max-Age=0");
        res.set_header("Set-Cookie", "abshare=" + cookieFlags(req) + "; Max-Age=0");
        res.set_content("ok", "text/plain");
    });

    // Who am I? Drives the login overlay and role-based UI hiding.
    svr.Get("/api/me", [dataDir, cookieToken, cookieNamed](const httplib::Request& req, httplib::Response& res) {
        string d = dataDir.string();
        // commands: the command groups this server sends (--allow-commands);
        // the dashboard hides the controls of the others.
        if (!token::operatorsEnabled(d)) {
            res.set_content(Json({{"open", true}, {"commands", allowedGroupsJson()},
                                  {"liveIdleSec", g_liveIdleSec}}).dump(),
                            "application/json");
            return;
        }
        auto op = token::verifyOperator(d, cookieToken(req));
        if (!op) {
            res.status = 401;
            res.set_content("unauthorized", "text/plain");
            return;
        }
        Json me = {{"open", false}, {"name", op->name}, {"role", op->role},
                   {"commands", allowedGroupsJson()}, {"liveIdleSec", g_liveIdleSec}};
        // Viewing through a share overlay? Say so, and whether a real login is
        // waiting underneath (drives the "shared view — exit" capsule).
        string sh = cookieNamed(req, "abshare");
        if (!sh.empty() && token::verifyOperator(d, sh)) {
            me["share"] = true;
            me["hasLogin"] = token::verifyOperator(d, cookieNamed(req, "abtoken")).has_value();
        }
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
        try { body = Json::parse(req.body); return true; }
        catch (...) { res.status = 400; res.set_content("invalid JSON", "text/plain"); return false; }
    };

    // Assign an app to a group (empty group removes it).
    svr.Post("/api/admin/group", [dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string app = body.value("app", "");
        if (!validAppId(app)) { res.status = 400; res.set_content("invalid app id", "text/plain"); return; }
        token::setGroup(dataDir.string(), app, body.value("group", ""));
        res.set_content("ok", "text/plain");
    });

    // Hide an app from the wall (restorable — not a delete). Kept in the app
    // registry, so it stays hidden across restarts; flushed immediately.
    svr.Post("/api/admin/app/hide", [dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string app = body.value("app", "");
        if (!validAppId(app)) { res.status = 400; res.set_content("invalid app id", "text/plain"); return; }
        bool hidden = body.value("hidden", true);
        // hidden is admin-set -> persisted in the config roster, mirrored here.
        token::setHidden(dataDir.string(), app, hidden);
        { lock_guard<mutex> lock(g_appsMutex); g_apps[app].hidden = hidden; }
        res.set_content("ok", "text/plain");
    });

    // Descriptions. Any role reads them (they ride /api/apps and /api/tenant);
    // operator and up write them from a dashboard session. Every change is
    // an event: the app's event list, or for the serve-wide one the serve
    // log and state/tenant-events.jsonl.
    svr.Post("/api/app/description", [dataDir, requireSession, appVisible, currentOp, parseBody](
                                          const httplib::Request& req, httplib::Response& res) {
        if (!requireSession(req, res, 2)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string app = jsafe::str(body, "app");
        if (!validAppId(app)) { res.status = 400; res.set_content("invalid app id", "text/plain"); return; }
        if (!appVisible(req, app)) { res.status = 404; return; }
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
        auto op = currentOp(req);
        string by = op ? op->name : string("open dashboard");
        serveEvent(dataDir, app, "description",
                   text.empty() ? "description cleared by " + by
                                : "description changed by " + by);
        res.set_content("ok", "text/plain");
    });

    svr.Get("/api/tenant", [dataDir, requireRole](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        lock_guard<mutex> lock(g_tenantMutex);
        res.set_content(dumpSafeS(loadTenant(dataDir)), "application/json");
    });

    // The serve-wide description belongs to everyone in this serve, so an
    // operator whose scope is narrowed to some apps cannot change it.
    svr.Post("/api/tenant/description", [dataDir, requireSession, currentOp, parseBody](
                                             const httplib::Request& req, httplib::Response& res) {
        if (!requireSession(req, res, 2)) return;
        auto op = currentOp(req);
        if (op && !op->scope.empty()) {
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
            fs::create_directories(tenantPath(dataDir).parent_path(), ec);
            if (!fileutil::writeAtomic(tenantPath(dataDir), t.dump(2) + "\n")) {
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
    svr.Get("/api/approvals", [dataDir, requireRole, currentOp](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        auto op = currentOp(req);
        string d = dataDir.string();
        int64_t now = time(nullptr);
        Json list = Json::array();
        lock_guard<mutex> lock(g_approvalsMutex);
        for (auto& [id, a] : g_approvals) {
            if (op && !token::inScope(*op, a.app, token::groupOf(d, a.app))) continue;
            // decided entries linger 10 min for context, then drop off the list
            if (a.status != "pending" && now - a.created > 600) continue;
            list.push_back(approvalJson(id, a));
        }
        res.set_content(list.dump(), "application/json");
    });

    // Human decision from the dashboard: operator+ whose scope covers the app.
    svr.Post("/api/approvals/decide", [dataDir, requireSession, currentOp, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireSession(req, res, 2)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string id = jsafe::str(body, "id");
        bool approve = jsafe::boolean(body, "approve", false);
        auto op = currentOp(req);
        {
            lock_guard<mutex> lock(g_approvalsMutex);
            auto it = g_approvals.find(id);
            if (it == g_approvals.end()) { res.status = 404; res.set_content("unknown approval id", "text/plain"); return; }
            if (op && !token::inScope(*op, it->second.app,
                                      token::groupOf(dataDir.string(), it->second.app))) {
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
            if (it != g_approvals.end()) out["approval"] = approvalJson(id, it->second);
        }
        res.set_content(out.dump(), "application/json");
    });

    // Notify sinks (settings "Notify" tab): the raw sinks.json array. Admin
    // only — webhook URLs are secrets, and admins are the ones who manage them.
    svr.Get("/api/admin/sinks", [dataDir, requireRole](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json arr = Json::array();
        ifstream in(sinksPath(dataDir));
        if (in) {
            try {
                Json j = Json::parse(in);
                if (j.is_array()) arr = j;
                else if (j.is_object() && j["sinks"].is_array()) arr = j["sinks"];
            } catch (...) {}
        }
        res.set_content(arr.dump(), "application/json");
    });

    // Replace the whole sink list and re-arm the notifier immediately.
    svr.Post("/api/admin/sinks", [dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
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
                Json j = Json::parse(in, nullptr, false);
                if (j.is_array()) existing = j;
                else if (j.is_object() && j.contains("sinks") && j["sinks"].is_array()) existing = j["sinks"];
            }
        }
        for (const auto& e : body) {
            string why = validateApiSink(e, &existing);
            if (!why.empty()) { res.status = 400; res.set_content("invalid sink: " + why, "text/plain"); return; }
        }
        {
            error_code ec;
            fs::create_directories(sinksPath(dataDir).parent_path(), ec);
            if (!fileutil::writeAtomic(sinksPath(dataDir), body.dump(2) + "\n")) {
                res.status = 500; res.set_content("could not save", "text/plain"); return;
            }
        }
        int n = loadServeSinks(dataDir);
        res.set_content(Json{{"ok", true}, {"armed", n}}.dump(), "application/json");
    });

    // Fire a "test" event through ONE sink config (as posted, not as saved) so
    // a URL can be verified before committing it. Synchronous: waits for the
    // delivery attempt and reports whether it went out.
    svr.Post("/api/admin/sinks/test", [dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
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
        res.set_content(how == Stored::NotFound ? "no such operator"
                        : how == Stored::Busy   ? "nothing was changed: the registry is busy, try again"
                                                : "nothing was changed: could not write the operator registry", "text/plain");
        return false;
    };

    svr.Get("/api/admin/operators", [dataDir, requireRole](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        res.set_content(dumpSafeS(token::listOperators(dataDir.string())), "application/json");
    });

    svr.Post("/api/admin/operator/new", [operatorStored, dataDir, requireRole, parseBody, parseScope](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string name = body.value("name", "");
        string role = body.value("role", "");
        if (name.empty()) { res.status = 400; res.set_content("name required", "text/plain"); return; }
        size_t clients = oauth::grantsOf(dataDir.string(), name);   // replaced with the operator
        Stored how = Stored::Ok;
        string tok = token::mintOperator(dataDir.string(), name, role, parseScope(body.value("scope", Json())), &how);
        if (how == Stored::NotFound) { res.status = 400; res.set_content("invalid role (viewer|operator|admin)", "text/plain"); return; }
        if (!operatorStored(res, how)) return;
        // The plaintext token is returned ONCE — the UI shows it and nowhere else.
        res.set_content(dumpSafeS(Json({{"name", name}, {"token", tok}, {"disconnected", clients}})), "application/json");
    });

    // Share links: a viewer-scoped token delivered as a URL (?share=...). Admin
    // mints one with a scope + optional expiry; recipients get read-only access
    // to just those apps, no login. The token is shown once (it's in the URL).
    svr.Get("/api/admin/shares", [dataDir, requireRole](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        res.set_content(dumpSafeS(token::listShares(dataDir.string())), "application/json");
    });
    svr.Post("/api/admin/share/new", [dataDir, requireRole, parseBody, parseScope](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        int days = body.value("days", 0);   // 0 = never expires
        string tok = token::mintShare(dataDir.string(), parseScope(body.value("scope", Json())),
                                      days > 0 ? days * 86400 : 0);
        if (tok.empty()) { res.status = 500; res.set_content("could not mint share", "text/plain"); return; }
        res.set_content(dumpSafeS(Json({{"token", tok}})), "application/json");
    });
    svr.Post("/api/admin/share/revoke", [dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        if (!token::revokeShare(dataDir.string(), body.value("id", ""))) {
            res.status = 404; res.set_content("not found", "text/plain"); return;
        }
        res.set_content("ok", "text/plain");
    });

    svr.Post("/api/admin/operator/revoke", [operatorStored, dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        if (!operatorStored(res, token::revokeOperator(dataDir.string(), body.value("name", "")))) return;
        res.set_content("ok", "text/plain");
    });

    svr.Post("/api/admin/operator/scope", [operatorStored, dataDir, requireRole, parseBody, parseScope](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        if (!operatorStored(res, token::setOperatorScope(dataDir.string(), body.value("name", ""),
                                                         parseScope(body.value("scope", Json()))))) return;
        res.set_content("ok", "text/plain");
    });

    svr.Get("/api/admin/agents", [dataDir, requireRole](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        res.set_content(dumpSafeS(token::listAgents(dataDir.string())), "application/json");
    });

    svr.Post("/api/admin/agent/revoke", [dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string id = body.value("id", "");
        bool ok = token::revokeAgent(dataDir.string(), id);
        if (!ok) { res.status = 404; res.set_content("no such agent", "text/plain"); return; }
        // Revoke = decommission: drop it from the wall now (it can't report
        // again) unless it was deliberately hidden. Persist the removal.
        {
            lock_guard<mutex> lock(g_appsMutex);
            auto it = g_apps.find(id);
            if (it != g_apps.end() && !it->second.hidden) g_apps.erase(it);
        }
        flushAppRegistry(dataDir);
        res.set_content("ok", "text/plain");
    });

    // Mint a single-use pairing code for an app. Its supervisor redeems it
    // with `anchorbolt start --pair <code>` — no token ever gets copied by hand.
    svr.Post("/api/admin/pair-code", [dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string app = body.value("app", "");
        if (!validAppId(app)) { res.status = 400; res.set_content("invalid app id", "text/plain"); return; }
        string code = token::mintCode(dataDir.string(), "pair", app, 600);
        res.set_content(dumpSafeS(Json({{"code", code}, {"app", app}, {"expiresSec", 600}})), "application/json");
    });

    // Mint a single-use login code for an operator (dashboard sign-in without
    // pasting the op-... token).
    svr.Post("/api/admin/login-code", [dataDir, requireRole, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 3)) return;
        Json body;
        if (!parseBody(req, res, body)) return;
        string name = body.value("name", "");
        // Only mint for an operator that actually exists.
        bool exists = false;
        for (auto& e : token::listOperators(dataDir.string())) if (e.value("name", "") == name) exists = true;
        if (!exists) { res.status = 404; res.set_content("no such operator", "text/plain"); return; }
        string code = token::mintCode(dataDir.string(), "login", name, 600);
        res.set_content(dumpSafeS(Json({{"code", code}, {"name", name}, {"expiresSec", 600}})), "application/json");
    });

    // ---- code redemption (NO auth — the code itself is the credential) -------

    // Operator login by code: redeem, mint a SESSION token (os-...), set the
    // same abtoken cookie. The session resolves back to the operator on every
    // request, so revoking the operator kills the session automatically.
    svr.Post("/api/login/code", [dataDir, parseBody](const httplib::Request& req, httplib::Response& res) {
        if (codeGuardBlocked()) { res.status = 429; res.set_content("too many attempts, try later", "text/plain"); return; }
        Json body;
        if (!parseBody(req, res, body)) return;
        auto redeemed = token::redeemCode(dataDir.string(), jsafe::str(body, "code"));
        if (!redeemed || redeemed->first != "login") {
            codeGuardFail();
            res.status = 401;
            res.set_content("invalid or expired code", "text/plain");
            return;
        }
        string name = redeemed->second;
        string sess = token::mintSession(dataDir.string(), name);
        if (sess.empty()) { res.status = 500; res.set_content("could not mint session", "text/plain"); return; }
        auto op = token::verifyOperator(dataDir.string(), sess);  // resolve role for the reply
        res.set_header("Set-Cookie", "abtoken=" + sess + cookieFlags(req) +
                       "; Max-Age=2592000");
        res.set_content(dumpSafeS(Json({{"name", name}, {"role", op ? op->role : "viewer"}})), "application/json");
    });


    // Dashboard -> agent command bridge. Blocks until the agent replies (or
    // 15s). Restart is handled by the supervisor itself; 'call' relays an MCP
    // tool call to the app (agent-side allowlist applies).
    svr.Post(R"(/api/command/([^/]+))", [requireSession, appVisible, currentOp](const httplib::Request& req, httplib::Response& res) {
        if (!requireSession(req, res, 2)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, id)) { res.status = 404; return; }
        if (!requireJson(req, res)) return;
        Json body = Json::parse(req.body, nullptr, false);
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
            auto op = currentOp(req);
            body["by"] = (op ? op->name : string("open")) + " (dashboard)";
        }
        markWatched(id);
        Json reply = g_agents.command(id, body);
        res.set_content(dumpSafeS(reply), "application/json");
    });

    svr.Get("/", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(kDashboardHtml, "text/html");
    });

    // Webhook setup guide, linked from the settings Notify tab (opens in a new
    // tab). Static documentation, no secrets — served without auth.
    svr.Get("/help/notify", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(kNotifyHelpHtml, "text/html");
    });

    // ---- venue endpoints (/api/v/, docs/PROTOCOL.md) ----------------------------
    // Every venue request says proto 0 and its AnchorBolt version (Proto.h):
    // a JSON body in "proto" / "version", a framed body (Frames.h) in its
    // first item's header. Anything else (another version, another protocol,
    // or a request that says neither) is refused with 400 version_mismatch
    // and a message that names both versions; the server log says it once
    // per app and venue version. True = refused (the reply is set).
    auto protoRefused = [](const httplib::Request& req, httplib::Response& res, const string& id,
                           const Json& said) {
        string p, v;
        if (said.is_object() && said.contains("proto")) p = said["proto"].dump();
        v = jsafe::str(said, "version");
        if (p == to_string(proto::kProto) && v == kAnchorboltVersion) return false;
        if (p.size() > 32) p = p.substr(0, 32);
        if (v.size() > 32) v = v.substr(0, 32);
        static mutex warnedMu;
        static set<string> warned;   // "<app> <version> <proto>"
        static bool full = false;    // the cap was reached: said once, then silent
        constexpr size_t kMaxWarned = 4096;
        bool first = false, nowFull = false;
        {
            lock_guard<mutex> lock(warnedMu);
            string key = id + " " + v + " " + p;
            if (warned.size() < kMaxWarned) first = warned.insert(key).second;
            else if (!full && !warned.count(key)) nowFull = full = true;
        }
        string text = proto::mismatchText(p, v);
        if (first)
            logWarning("anchorbolt") << "'" << id << "' sent " << req.path << ": " << text;
        if (nowFull)
            logWarning("anchorbolt") << "version mismatches from " << kMaxWarned
                                     << " app / version pairs logged; further ones are answered 400 "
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
        if (!authOk(req, id)) {
            venueError(res, 401, proto::kErrUnauthorized,
                       "unauthorized: the agent token is not valid for app '" + id + "'");
            return true;
        }
        return !venueContentType(req, res, contentType);
    };

    // A JSON body: an object, else 400 bad_request. True = refused.
    auto jsonRefused = [](const httplib::Request& req, httplib::Response& res, Json& body) {
        body = Json::parse(req.body, nullptr, false);
        if (body.is_object()) return false;
        venueError(res, 400, proto::kErrBadRequest, "invalid JSON (an object expected)");
        return true;
    };

    // Venue pairing: redeem the code, mint an agent token for its app, hand
    // both back. `anchorbolt start --pair` calls this before it does anything.
    // A request of another version is refused before the code is looked at,
    // so the code is not used up.
    svr.Post("/api/v/pair", [dataDir, protoRefused, jsonRefused](const httplib::Request& req, httplib::Response& res) {
        if (codeGuardBlocked()) {
            venueError(res, 429, proto::kErrRateLimited, "too many attempts, try later");
            return;
        }
        if (!venueContentType(req, res, "application/json")) return;
        Json body;
        if (jsonRefused(req, res, body)) return;
        if (protoRefused(req, res, "(pairing)", body)) return;
        auto redeemed = token::redeemCode(dataDir.string(), jsafe::str(body, "code"));
        if (!redeemed || redeemed->first != "pair") {
            codeGuardFail();
            venueError(res, 401, proto::kErrUnauthorized, "invalid or expired code");
            return;
        }
        string app = redeemed->second;
        string tok = token::mintAgent(dataDir.string(), app);
        if (tok.empty()) { venueError(res, 500, proto::kErrServerError, "could not mint token"); return; }
        logNotice("anchorbolt") << "paired app '" << app << "' via code";
        res.set_content(dumpSafeS(Json({{"ok", true}, {"proto", proto::kProto}, {"app", app}, {"token", tok}})),
                        "application/json");
    });

    // Token -> id: an app started with only its agent token (no client-side
    // id) resolves its server-assigned id here once, then caches it. The token
    // is the credential; a bad one gets 401 unauthorized.
    svr.Post("/api/v/whoami", [dataDir, protoRefused, jsonRefused](const httplib::Request& req, httplib::Response& res) {
        if (!venueContentType(req, res, "application/json")) return;
        Json body;
        if (jsonRefused(req, res, body)) return;
        if (protoRefused(req, res, "(whoami)", body)) return;
        string h = req.get_header_value("Authorization");
        const string prefix = "Bearer ";
        auto id = (h.rfind(prefix, 0) == 0)
                      ? token::resolveAgent(dataDir.string(), h.substr(prefix.size()))
                      : nullopt;
        if (!id) { venueError(res, 401, proto::kErrUnauthorized, "invalid token"); return; }
        res.set_content(dumpSafeS(Json({{"ok", true}, {"proto", proto::kProto}, {"app", *id}})),
                        "application/json");
    });

    // Venue push: records (Records.h), framed (Frames.h). Item 0 is the batch
    // header; every later item is one record, JSON or JPEG or opaque bytes by
    // its kind. JSON records and images share one request.
    svr.Post(R"(/api/v/([^/]+)/records)", [dataDir, venueRefused, protoRefused](const httplib::Request& req, httplib::Response& res) {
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
        vector<InRecord> recs;
        recs.reserve(items.size() - 1);
        for (size_t i = 1; i < items.size(); ++i) {
            const frames::Item& it = items[i];
            InRecord in;
            in.seq = jsafe::u64(it.header, "seq");
            in.atMs = jsafe::i64(it.header, "at");
            in.kind = jsafe::str(it.header, "kind");
            if (in.seq == 0 || in.atMs <= 0) continue;   // malformed: nothing to settle
            auto bodyJson = [&] { return Json::parse(it.body, it.body + it.size, nullptr, false); };
            if (in.kind == "heartbeat") {
                in.data = bodyJson();
                in.responding = jsafe::boolean(it.header, "responding", true);
                in.screenshots = jsafe::boolean(it.header, "screenshots", true);
            } else if (in.kind == "event") {
                Json b = bodyJson();
                in.data = {{"event", jsafe::str(it.header, "event", "alert")}, {"text", jsafe::str(b, "text")}};
            } else if (in.kind == "remote-desktop") {
                in.data = bodyJson();
            } else {   // thumb, image and kinds this server does not know: bytes
                in.name = jsafe::str(it.header, "name");
                in.bytes = it.body;
                in.size = it.size;
            }
            recs.push_back(std::move(in));
        }
        IngestReply r = ingestRecords(dataDir, id, spool, jsafe::u64(bh, "from"), sentAt, recs);
        for (auto& t : r.rdEvents) serveEvent(dataDir, id, "remote-desktop", t);
        res.status = r.status;
        res.set_content(dumpSafeS(r.body), "application/json");
    });

    svr.Get(R"(/api/image/([^/]+)/([^/]+))", [requireRole, appVisible](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        string name = req.matches[2];
        if (!validAppId(id) || !validAppId(name)) { res.status = 400; return; }
        if (!appVisible(req, id)) { res.status = 404; return; }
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
    // {proto, version, src, file, end, lines, prev, reset?}. The venue
    // freezes an unconfirmed batch and resends it verbatim (at-least-once).
    //
    // Batches are chained: "prev" is the position the agent
    // believes we hold — (file, end) of the last batch we accepted, null if it
    // never shipped. A batch is appended only if we hold no position for that
    // source, prev matches ours, or "reset":true; otherwise 409 with our "pos",
    // and the agent resumes from there (rewinding when we lost data, e.g. a
    // data dir restored from an older copy). A batch ending exactly at our
    // position is the resend of one whose reply got lost: confirmed, not
    // appended. Replies are JSON {ok, proto, pos}; a different position is
    // the error log_moved (409) with our "pos". A failed append is answered
    // 507 storage_full and nothing advances, so it is retried instead of
    // being acknowledged and lost.
    svr.Post(R"(/api/v/([^/]+)/log)", [dataDir, venueRefused, protoRefused, jsonRefused](const httplib::Request& req, httplib::Response& res) {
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
        string now = getTimestampString("%H:%M:%S");
        fs::path dir = appContentDir(dataDir, id);

        auto posJson = [](const pair<string, int64_t>* p) -> Json {
            return p ? Json{{"file", p->first}, {"end", p->second}} : Json();
        };
        auto reply = [&](const pair<string, int64_t>* p) {
            res.set_content(dumpSafeS(Json{{"ok", true}, {"proto", proto::kProto}, {"pos", posJson(p)}}),
                            "application/json");
        };

        // One app's batches are serialized here; the disk work below holds
        // only this per-app lock, never g_appsMutex.
        auto ing = logIngestFor(id);
        lock_guard<mutex> ingLock(ing->m);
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
        vector<string> texts;
        for (auto& l : jsafe::array(body, "lines")) {
            if (l.is_string()) texts.push_back(l.get<string>());
        }
        // The batch's last row carries its position, so a crash before the
        // position file is written loses nothing (see "ingest positions").
        string rows;
        for (size_t i = 0; i < texts.size(); ++i) {
            Json row = {{"at", now}, {"src", src}, {"text", texts[i]}};
            if (i + 1 == texts.size() && !bfile.empty())
                row["pos"] = {{"file", bfile}, {"end", bend}, {"lines", texts.size()},
                              {"n", ing->files.gen + 1}};
            rows += dumpSafeRow(row);
        }
        if (!rows.empty()) {
            error_code ec;
            fs::create_directories(dir, ec);
            fs::path logPath = dir / ("log-" + getTimestampString("%Y-%m-%d") + ".jsonl");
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
            ing->files.sizes[logPath.filename().string()] = end;
            ing->files.sinceCheckpoint += rows.size();
            if (ing->writeFailing) {
                ing->writeFailing = false;
                logNotice("anchorbolt") << "log from '" << id << "' is being stored again";
            }
        }
        if (!bfile.empty()) {
            const bool firstPos = !stored;
            ing->pos[src] = {bfile, bend};
            stored = &ing->pos[src];
            // The lines are on disk, so the batch is acknowledged even if the
            // position file cannot be written: a stale position only makes
            // the agent resend (duplicates), never lose lines. A batch
            // without lines has no row to carry its position, and a first
            // position needs a copy that rows can be read back against:
            // checkpoint.
            error_code ec;
            fs::create_directories(dir, ec);
            PosSync sync = firstPos || !ing->files.any ? PosSync::Dir
                         : rows.empty() || ing->files.sinceCheckpoint >= kCheckpointBytes ? PosSync::File
                                                                                           : PosSync::None;
            if (!saveLogPos(dir, *ing, sync)) {
                logWarning("anchorbolt") << "could not write " << (dir / "logpos.json").string();
            }
        }
        if (!texts.empty()) {
            lock_guard<mutex> lock(g_appsMutex);
            auto& st = g_apps[id];
            for (auto& t : texts) {
                st.logs.push_back(LogLine{st.nextLogSeq++, now, src, std::move(t)});
                if (st.logs.size() > kLogRingSize) st.logs.pop_front();
            }
        }
        reply(stored);
    });

    // Log lines newer than ?after=<seq> (0 = everything buffered).
    // Which days of stored logs exist for this app (newest first) — feeds the
    // detail panel's date picker so an operator can read past days, not just the
    // in-memory ring (which is only today's recent tail).
    svr.Get(R"(/api/logdays/([^/]+))", [requireRole, appVisible, dataDir](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, id)) { res.status = 404; return; }
        Json dates = Json::array();
        for (auto& f : dailyFiles(dataDir, id, "log-")) {
            string n = f.filename().string();          // log-YYYY-MM-DD.jsonl
            if (n.size() >= 20) dates.push_back(n.substr(4, 10));
        }
        res.set_content(Json({{"dates", dates}}).dump(), "application/json");
    });

    // Bulk export as a ZIP: logs.txt (concatenated daily files, oldest first) +
    // every thumbnail and statusImage JPEG in the range. range = today|month|all.
    svr.Get(R"(/api/logdownload/([^/]+))", [requireRole, appVisible, dataDir](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, id)) { res.status = 404; return; }
        string range = req.has_param("range") ? req.get_param_value("range") : "all";
        int maxDays = range == "today" ? 1 : range == "month" ? 31 : 1000000;
        auto now = chrono::system_clock::now();
        // JPEGs are named YYYYMMDD-HHMMSS.jpg; keep those on/after this cutoff.
        string cutoff = range == "all" ? ""
                      : range == "today" ? fmtTimePoint(now, "%Y%m%d")
                      : fmtTimePoint(now - chrono::hours(24) * 30, "%Y%m%d");
        error_code ec;
        ZipWriter z;

        auto files = dailyFiles(dataDir, id, "log-");   // newest first
        if ((int)files.size() > maxDays) files.resize(maxDays);
        string logtxt;
        for (auto it = files.rbegin(); it != files.rend(); ++it) {  // oldest first
            string date = it->filename().string().substr(4, 10);
            istringstream in(lz4file::readDay(*it));
            string ln;
            while (getline(in, ln)) {
                if (ln.empty()) continue;
                try {
                    Json j = Json::parse(ln);
                    logtxt += date + " " + j.value("at", "") + " [" + j.value("src", "app") +
                              "] " + j.value("text", "") + "\n";
                } catch (...) {}
            }
        }
        z.add("logs.txt", logtxt);

        auto addJpegs = [&](const fs::path& dir, const string& zprefix) {
            for (auto& e : fs::directory_iterator(dir, ec)) {
                string n = e.path().filename().string();
                if (n.size() < 12 || n.compare(n.size() - 4, 4, ".jpg") != 0) continue;
                if (!cutoff.empty() && n.substr(0, 8) < cutoff) continue;
                ifstream in(e.path(), ios::binary);
                string data((istreambuf_iterator<char>(in)), istreambuf_iterator<char>());
                if (!data.empty()) z.add(zprefix + n, data);
            }
        };
        addJpegs(appContentDir(dataDir, id) / "thumbs", "thumbs/");
        for (auto& nd : fs::directory_iterator(appContentDir(dataDir, id) / "images", ec)) {
            if (nd.is_directory(ec))
                addJpegs(nd.path(), "images/" + nd.path().filename().string() + "/");
        }

        res.set_header("Content-Disposition",
                       "attachment; filename=\"" + id + "-export-" + range + ".zip\"");
        res.set_content(z.finish(), "application/zip");
    });

    svr.Get(R"(/api/log/([^/]+))", [requireRole, appVisible, dataDir](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, id)) { res.status = 404; return; }
        markWatched(id);   // the detail view polls this: its venue polls fast meanwhile
        // ?date=YYYY-MM-DD reads a whole day straight from disk (a static view);
        // no date = the live in-memory ring via the ?after= cursor.
        if (req.has_param("date")) {
            string date = req.get_param_value("date");
            bool ok = date.size() == 10 && date[4] == '-' && date[7] == '-';
            for (char c : date) if (c != '-' && !isdigit((unsigned char)c)) ok = false;
            if (!ok) { res.status = 400; res.set_content("bad date", "text/plain"); return; }
            istringstream in(lz4file::readDay(appContentDir(dataDir, id) / ("log-" + date + ".jsonl")));
            deque<Json> tail;
            string ln;
            while (getline(in, ln)) {
                if (ln.empty()) continue;
                try {
                    Json j = Json::parse(ln);
                    tail.push_back({{"at", j.value("at", "")}, {"src", j.value("src", "app")},
                                    {"text", j.value("text", "")}});
                    if (tail.size() > 8000) tail.pop_front();  // cap: keep the day's latest
                } catch (...) {}
            }
            Json lines = Json::array();
            for (auto& l : tail) lines.push_back(std::move(l));
            res.set_content(Json({{"next", 0}, {"lines", lines},
                                  {"truncated", tail.size() >= 8000}}).dump(), "application/json");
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
                next = l.seq;
            }
        }
        res.set_content(Json({{"next", next}, {"lines", lines}}).dump(), "application/json");
    });

    // Alerts newer than ?after=<seq> (0 = everything buffered).
    svr.Get(R"(/api/alert/([^/]+))", [requireRole, appVisible](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, id)) { res.status = 404; return; }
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
                next = a.seq;
            }
        }
        res.set_content(Json({{"next", next}, {"alerts", lines}}).dump(), "application/json");
    });

    // Operator pressed Clear: acknowledged — the wall badge goes quiet and the
    // in-memory event list is dismissed (so it stays empty on reopen too). The
    // durable JSONL on disk is untouched — that's the audit trail.
    svr.Post(R"(/api/alert/([^/]+)/clear)", [requireRole, appVisible](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 2)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, id)) { res.status = 404; return; }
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
    // spread evenly over at most 1200 rows.
    svr.Get(R"(/api/history/([^/]+))", [dataDir, requireRole, appVisible](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, id)) { res.status = 404; return; }
        string date = getTimestampString("%Y-%m-%d");
        bool wholeDay = req.has_param("date");
        if (wholeDay) {
            date = req.get_param_value("date");
            bool ok = date.size() == 10 && date[4] == '-' && date[7] == '-';
            for (char c : date) if (c != '-' && !isdigit((unsigned char)c)) ok = false;
            if (!ok) { res.status = 400; res.set_content("bad date", "text/plain"); return; }
        }
        istringstream in(lz4file::readDay(appContentDir(dataDir, id) / ("heartbeat-" + date + ".jsonl")));
        deque<string> lines;
        string line;
        while (getline(in, line)) {
            if (line.empty()) continue;
            lines.push_back(line);
            if (!wholeDay && lines.size() > 2400) lines.pop_front();
        }
        // Sort key: the "at" string (ISO local time sorts as text).
        vector<pair<string, size_t>> order;
        for (size_t i = 0; i < lines.size(); ++i) {
            size_t p = lines[i].find("\"at\":\"");
            order.push_back({p == string::npos ? "" : lines[i].substr(p + 6, 19), i});
        }
        stable_sort(order.begin(), order.end());
        if (wholeDay && order.size() > 1200) {
            vector<pair<string, size_t>> spread;
            size_t step = (order.size() + 1198) / 1199;   // room for the last row
            for (size_t i = 0; i < order.size(); i += step) spread.push_back(order[i]);
            if (spread.back() != order.back()) spread.push_back(order.back());
            order.swap(spread);
        }
        if (order.size() > 1200) order.erase(order.begin(), order.end() - 1200);
        string body = "[";
        for (size_t i = 0; i < order.size(); ++i) {
            if (i) body += ",";
            body += lines[order[i].second];
        }
        body += "]";
        res.set_content(body, "application/json");
    });

    svr.Get("/api/apps", [requireRole, currentOp, dataDir](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        // Resolve the operator once, then hand each app its group and filter to
        // the in-scope set (open mode / unscoped operators see everything).
        auto op = currentOp(req);
        string d = dataDir.string();
        Json groups = token::loadGroups(d);
        Json descs = token::descriptions(d);
        Json list = Json::array();
        auto now = chrono::steady_clock::now();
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
            Json images = Json::object();
            for (auto& [name, slot] : st.images) images[name] = slot.seq;
            list.push_back({{"id", id},
                            {"group", group},
                            {"reported", reported},
                            {"ageSec", age},
                            {"thumbSeq", st.thumbSeq},
                            {"images", images},
                            {"live", g_agents.live(id)},
                            {"agent", g_agents.agentVersion(id)},
                            {"offline", st.notifiedOffline},
                            {"hidden", st.hidden},
                            {"alerts", st.unackedAlerts},
                            {"health", st.health},
                            // venue clock minus ours, only when it is off by 30 s or more
                            {"clockSkewSec", abs(st.clockSkewSec) >= 30 ? st.clockSkewSec : 0}});
            if (descs.contains(id)) list.back()["description"] = descs[id];
            if (g_rdLinks) list.back()["remoteDesktop"] = st.remoteDesktop;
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
    svr.Get(R"(/api/thumbtimes/([^/]+))", [requireRole, appVisible, dataDir](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, id)) { res.status = 404; return; }
        string date = req.has_param("date") ? req.get_param_value("date")
                                            : fmtTimePoint(chrono::system_clock::now(), "%Y-%m-%d");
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

    svr.Get(R"(/api/thumb/([^/]+))", [requireRole, appVisible, dataDir](const httplib::Request& req, httplib::Response& res) {
        if (!requireRole(req, res, 1)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, id)) { res.status = 404; return; }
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
        if (!appVisible(req, id)) { res.status = 404; return true; }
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
    svr.Get(R"(/api/live/([^/]+))", [liveRefused, queryParam](const httplib::Request& req, httplib::Response& res) {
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
                idle = !touchLiveView(st, v, now);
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
    svr.Get(R"(/api/live/([^/]+)/stream)", [liveRefused, queryParam, cookieToken, dataDir](const httplib::Request& req,
                                                                                         httplib::Response& res) {
        string id = req.matches[1];
        if (liveRefused(req, res, id)) return;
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
            if (!touchLiveView(it->second, v, chrono::steady_clock::now())) {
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
        auto stillAllowed = [d = dataDir.string(), tok = cookieToken(req), id]() {
            if (!token::operatorsEnabled(d)) return true;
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
                        if (!keepLiveStream(st, viewer, openW, now)) {   // its browser went idle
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
    svr.Post(R"(/api/live/([^/]+)/view)", [liveRefused, currentOp](const httplib::Request& req,
                                                                   httplib::Response& res) {
        string id = req.matches[1];
        if (liveRefused(req, res, id)) return;
        if (!requireJson(req, res)) return;
        Json body = Json::parse(req.body, nullptr, false);
        if (!body.is_object()) { res.status = 400; res.set_content("invalid JSON", "text/plain"); return; }
        LiveView v = parseLiveView([&body](const char* k) -> optional<string> {
            if (!body.contains(k) || body[k].is_null()) return nullopt;
            const Json& x = body[k];
            return x.is_string() ? x.get<string>() : x.dump();
        }, req.remote_addr);
        string mode = jsafe::str(body, "mode");
        if (body.contains("mode") && mode != "speed" && mode != "balanced" && mode != "detail") {
            res.status = 400;
            res.set_content("mode must be speed, balanced or detail", "text/plain");
            return;
        }
        string by;
        if (!mode.empty()) {
            auto op = currentOp(req);   // read before the lock (the token registry is on disk)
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
            bool watching = touchLiveView(st, v, now);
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
    auto venueReply = [](const string& id, Json cmds) {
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
        Json r = {{"proto", proto::kProto}, {"cmds", std::move(cmds)}, {"live", nullptr},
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
        return r;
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
    svr.Post(R"(/api/v/([^/]+)/control)", [venueReply, venueRefused, protoRefused, jsonRefused,
                                           liveFramesRecent](const httplib::Request& req, httplib::Response& res) {
        string id = req.matches[1];
        if (venueRefused(req, res, id, "application/json")) return;
        Json body;
        if (jsonRefused(req, res, body)) return;
        if (protoRefused(req, res, id, body)) return;
        string run = jsafe::str(body, "run");
        if (run.empty() || run.size() > 64) {
            venueError(res, 400, proto::kErrBadRequest, "control requests need a run id (1-64 chars)");
            return;
        }
        vector<string> acks;
        for (auto& v : jsafe::array(body, "ack")) {
            if (v.is_string() && acks.size() < 256) acks.push_back(v.get<string>());
        }
        Json results = Json::array();
        for (auto& v : jsafe::array(body, "results")) {
            if (v.is_object() && results.size() < 64) results.push_back(v);
        }
        int64_t uptime = body.contains("uptime") ? jsafe::i64(body, "uptime", -1) : -1;
        // The version passed the check above; kept for the dashboard.
        Json cmds = g_agents.poll(id, run, uptime, jsafe::str(body, "version"), acks, results,
                                  jsafe::boolean(body, "closing"));
        Json reply = venueReply(id, std::move(cmds));
        // Keep the connection only while the venue polls fast (Control.h:
        // after a command, while live, when the reply asks); an idle 3 s poll
        // would hold a worker for the whole keep-alive timeout for nothing.
        bool fast = !jsafe::object(reply, "live").empty() || !jsafe::array(reply, "cmds").empty() ||
                    jsafe::i64(reply, "pollMs", control::kIdlePollMs) < control::kIdlePollMs ||
                    liveFramesRecent(id) || !acks.empty() || !results.empty() || g_agents.pollsFast(id);
        if (!fast) res.set_header("Connection", "close");
        res.set_content(dumpSafeS(reply), "application/json");
    });

    // Venue -> server: one live frame, framed (Frames.h): the batch header
    // {proto, version, run, uptime, ack}, the frame {frame, at, step,
    // window?} with its JPEG, and while a browser's mouse is over the frame
    // the full-resolution crop {crop:{x,y,w,h,sourceWidth,sourceHeight}}
    // with its JPEG (kept with that frame only). The reply is the same as a
    // control poll's, so input lands with the next frame.
    svr.Post(R"(/api/v/([^/]+)/live)", [venueReply, venueRefused, protoRefused](const httplib::Request& req, httplib::Response& res) {
        string id = req.matches[1];
        if (venueRefused(req, res, id, frames::kContentType)) return;
        vector<frames::Item> items;
        string err;
        if (!frames::parse(req.body, items, err, 3)) {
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
            if (fh.contains("step")) step = (int)std::clamp<int64_t>(jsafe::i64(fh, "step", 0), 0, 99);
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
        res.set_content(dumpSafeS(venueReply(id, std::move(cmds))), "application/json");
    });

    // Dashboard -> venue: live-view input (mouse / key tool calls), queued and
    // answered at once — a drag sends ~20 of these a second, and waiting on
    // each would hold a server thread per event. Body {tool, args} or an array.
    svr.Post(R"(/api/input/([^/]+))", [requireSession, appVisible](const httplib::Request& req, httplib::Response& res) {
        if (!requireSession(req, res, 2)) return;
        string id = req.matches[1];
        if (!validAppId(id)) { res.status = 400; return; }
        if (!appVisible(req, id)) { res.status = 404; return; }
        if (!requireJson(req, res)) return;
        Json body = Json::parse(req.body, nullptr, false);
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
        markWatched(id);
        Json r = g_agents.input(id, calls);
        res.status = r.value("ok", false) ? 202 : 409;
        res.set_content(r.dump(), "application/json");
    });

    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);

    // Bring known apps back so the wall survives a restart: registry first
    // (last-seen + health + thumbnail), then every token-holding app (so a
    // provisioned-but-quiet app still shows, matching the settings Apps list).
    migrateDataDir(dataDir);            // legacy flat layout -> config/state/apps
    {
        error_code ec;                  // fresh dir: start in the new layout
        fs::create_directories(dataDir / "config", ec);
        fs::create_directories(dataDir / "state", ec);
        fs::create_directories(dataDir / "apps", ec);
    }
    loadAppRegistry(dataDir);
    loadKnownAgents(dataDir);
    loadApprovals(dataDir);
    g_autoApprove = opt.autoApprove;
    g_notifyWithinSec = opt.notifyWithinSec;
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
        logNotice("anchorbolt") << "notify: " << n << " sink(s) armed (sinks.json)";

    // svr.listen() blocks; a watcher thread turns the signal flag into stop().
    thread stopWatcher([&svr]() {
        while (!g_stop) this_thread::sleep_for(chrono::milliseconds(100));
        svr.stop();
    });

    // Retention: prune stored data at startup and hourly after that
    // (sliced sleep so shutdown stays snappy).
    thread pruner([keepDays = opt.keepDays, dataDir]() {
        while (!g_stop) {
            pruneData(dataDir, keepDays);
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
    // a resend burst is over. First pass only baselines (a serve restart must not re-announce
    // every long-gone app); transitions after that fire offline / online.
    // Fresh apps also feed per-app uptime-kuma sinks.
    thread offlineWatcher([dataDir, opt]() {
        bool baseline = true;
        while (!g_stop) {
            // kinds: 0 = offline (announced by a clean stop -> quiet),
            //        1 = offline unexpected, 2 = online, 3 = kuma tick
            vector<pair<string, int>> events;
            vector<pair<string, pair<string, string>>> late;   // id -> (event, text)
            {
                lock_guard<mutex> lock(g_appsMutex);
                auto now = chrono::steady_clock::now();
                for (auto& [id, st] : g_apps) {
                    if (auto sum = takeLateSummary(st, now); !sum.first.empty())
                        late.push_back({id, sum});
                    bool reported = st.lastSeen != chrono::steady_clock::time_point{};
                    if (!reported) continue;
                    bool offline =
                        now - st.lastSeen > chrono::seconds(opt.offlineAfterSec);
                    if (baseline) {
                        st.notifiedOffline = offline;
                        st.offlineQuiet = offline;   // never re-announce across a serve restart
                    } else if (offline != st.notifiedOffline) {
                        st.notifiedOffline = offline;
                        if (offline) {
                            // A clean 'stop' at/after the last heartbeat announced
                            // this silence (UPS / OS shutdown): red dot, no page.
                            // No stop -> power cut / crash / vanished network.
                            st.offlineQuiet = st.lastStopUnix >= st.lastSeenUnix - 15;
                            events.push_back({id, st.offlineQuiet ? 0 : 1});
                        } else {
                            // online: only worth a page if the offline paged.
                            events.push_back({id, st.offlineQuiet ? 0 : 2});
                            st.offlineQuiet = false;
                        }
                    }
                    // uptime-kuma beats while the venue reports AND the app
                    // answers its health check (a hung app still sends records).
                    if (!offline && st.responding)
                        events.push_back({id, 3});
                }
            }
            baseline = false;
            for (auto& [id, sum] : late) serveNotify(dataDir, id, sum.first, sum.second);
            for (auto& [id, kind] : events) {
                if (kind == 0) {
                    // quiet transition — the record lives in the log, not a webhook
                    logNotice("anchorbolt") << id << " offline/online after a clean stop; not notifying";
                } else if (kind == 1) {
                    serveNotify(dataDir, id, "offline",
                                "nothing heard from the venue for " + to_string(opt.offlineAfterSec) +
                                "s (no stop received - unexpected)");
                } else if (kind == 2) {
                    serveNotify(dataDir, id, "online", "the venue is reporting again");
                } else {
                    shared_ptr<Notifier> n;
                    {
                        lock_guard<mutex> lk(g_serveNotifierMutex);
                        n = g_serveNotifier;
                    }
                    if (n) n->healthyTick(id);
                }
            }
            for (int i = 0; i < 100 && !g_stop; ++i)
                this_thread::sleep_for(chrono::milliseconds(100));
        }
    });

    // Approval sweeper: expire overdue pending entries, and pick up decisions
    // the `anchorbolt-server approvals` CLI drops as one file per decision under
    // approval-decisions/ (single writer per file — no shared-file races with
    // our own approvals.json rewrites).
    thread approvalSweeper([dataDir]() {
        fs::path decDir = decisionsDir(dataDir);
        while (!g_stop) {
            for (int i = 0; i < 20 && !g_stop; ++i)
                this_thread::sleep_for(chrono::milliseconds(100));
            error_code ec;
            for (auto& e : fs::directory_iterator(decDir, ec)) {
                if (e.path().extension() != ".json") continue;
                string id = e.path().stem().string();
                Json d;
                { ifstream in(e.path()); d = Json::parse(in, nullptr, false); }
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
        }
    });

    logNotice("anchorbolt") << "fleet server on http://"
                            << (opt.bindAddr.empty() ? "localhost" : opt.bindAddr) << ":" << opt.port
                            << " (data " << dataDir.string() << ", " << opt.threads
                            << " HTTP worker threads" << (opt.requireAuth ? ", auth required" : "") << ")";
    if (g_allowedGroups.size() < kCommandGroups.size())
        logNotice("anchorbolt") << "commands sent to venues: " << allowedGroupsText()
                                << " only (" << kAllowCommandsFlag << ")";
    if (opt.liveMaxWidth != control::kLiveDefaultMaxWidth)
        logNotice("anchorbolt") << "live view frames at most " << opt.liveMaxWidth
                                << " px wide (--live-max-width)";
    if (g_liveIdleSec != 5 * 60)
        logNotice("anchorbolt") << "live view stops for a browser after " << g_liveIdleSec
                                << " s without input (--live-idle-minutes)";
    if (!opt.remoteDesktopLinks)
        logNotice("anchorbolt") << "remote desktop IDs and links are not shown on the dashboard"
                                   " (--remote-desktop-links off)";
    if (token::listOperators(dataDir.string()).empty()) {
        if (opt.requireAuth)
            logNotice("anchorbolt") << "require-auth: no operators yet - the dashboard refuses "
                                       "everyone until one is created (anchorbolt-server token operator new)";
        else
            logNotice("anchorbolt") << "no operators registered: the dashboard is open to anyone "
                                       "who can reach this port (see --require-auth, --bind)";
    }
    // Dual-stack listen: Windows resolves `localhost` to ::1 first, so an
    // IPv4-only listener made agent POSTs fail silently there. "::" with the httplib
    // default v6only=false accepts both stacks; fall back to plain IPv4 on
    // systems without IPv6.
    bool ok;
    if (!opt.bindAddr.empty()) {
        ok = svr.listen(opt.bindAddr, opt.port);
    } else {
        ok = svr.listen("::", opt.port);
        if (!ok && !g_stop) {
            logNotice("anchorbolt") << "IPv6 listen unavailable; falling back to IPv4";
            ok = svr.listen("0.0.0.0", opt.port);
        }
    }
    bool stoppedBySignal = g_stop.load();
    g_stop = true;
    stopWatcher.join();
    pruner.join();
    registrar.join();
    approvalSweeper.join();
    offlineWatcher.join();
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

// ---------------------------------------------------------------------------
// `anchorbolt-server approvals` — server-machine CLI over the same data directory.
// list reads approvals.json; approve/deny drop a one-file-per-decision intent
// under approval-decisions/ that the running serve's sweeper applies (so the
// execution — which needs the command channel — always happens inside serve), then
// poll for the outcome. Ids accept unique prefixes ("ap-3f" or just "3f");
// with exactly one pending entry the id can be omitted entirely.
int cmdApprovals(const std::vector<std::string>& args) {
    for (auto& a : args) {
        if (a == "-h" || a == "--help") {
            cout << "usage: anchorbolt-server approvals [list | approve [id] | deny [id]] [--data <dir>]" << endl;
            return 0;
        }
    }
    string dataDir;
    vector<string> rest;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--data" && i + 1 < args.size()) dataDir = args[++i];
        else rest.push_back(args[i]);
    }
    // One resolver for every CLI verb (see DataDir.h): --data >
    // ./anchorbolt-data > the running serve's runtime pointer.
    {
        string err;
        dataDir = datadir::resolveDataDir(dataDir, &err);
        if (dataDir.empty()) { cerr << err << endl; return 1; }
    }
    if (!fs::exists(dataDir)) {
        // A missing dir would silently read as "no pending approvals"; say so.
        cerr << "data directory not found: " << dataDir << endl;
        return 1;
    }
    auto load = [&]() -> Json {
        ifstream in(approvalsPath(fs::path(dataDir)));
        if (!in) return Json::object();
        try { return Json::parse(in); } catch (...) { return Json::object(); }
    };
    auto fmtAge = [](int64_t s) -> string {
        if (s < 0) s = 0;
        if (s < 60) return to_string(s) + "s";
        if (s < 3600) return to_string(s / 60) + "m";
        return to_string(s / 3600) + "h";
    };
    // The tool's name exactly: "_reset" is not "reset" to whoever approves it.
    auto actionOf = [](const Json& e) {
        string a = e.value("action", "");
        return a == "call" ? "call " + token::exactText(e.value("tool", "?")) : token::plainText(a);
    };
    auto resultText = [](const Json& e) -> string {
        if (!e.contains("result") || !e["result"].is_object()) return "";
        const Json& r = e["result"];
        for (auto& c : r.value("content", Json::array()))
            if (c.value("type", "") == "text") return token::plainText(c.value("text", ""));
        return "";
    };
    // Names that came over the network never move the cursor or start a line.
    auto textOf = [](const Json& e, const char* key) { return token::plainText(e.value(key, "")); };
    auto requesterOf = [&](const Json& e) {
        return token::displayName(textOf(e, "requestedBy"), e.value("requestedVia", ""));
    };

    Json all = load();
    string verb = rest.empty() ? "list" : rest[0];

    if (verb == "list") {
        int64_t now = time(nullptr);
        vector<pair<string, Json>> rows;
        for (auto& [id, e] : all.items()) {
            string st = e.value("status", "");
            // pending always; decided entries only for 10 min of context
            if (st != "pending" && now - e.value("created", (int64_t)0) > 600) continue;
            rows.push_back({id, e});
        }
        sort(rows.begin(), rows.end(), [](auto& a, auto& b) {
            return a.second.value("created", (int64_t)0) < b.second.value("created", (int64_t)0);
        });
        if (rows.empty()) { cout << "no pending approvals" << endl; return 0; }
        printf("%-11s %-5s %-24s %-28s %-10s %s\n",
               "ID", "AGE", "APP", "ACTION", "BY", "STATUS");
        for (auto& [id, e] : rows) {
            string st = e.value("status", "");
            string tail = st == "pending"
                ? "expires " + fmtAge(e.value("expires", (int64_t)0) - now)
                : st + (e.contains("decidedBy") ? " by " + textOf(e, "decidedBy") : "");
            printf("%-11s %-5s %-24s %-28s %-10s %s\n", id.c_str(),
                   fmtAge(now - e.value("created", (int64_t)0)).c_str(),
                   textOf(e, "app").c_str(), actionOf(e).c_str(), requesterOf(e).c_str(),
                   tail.c_str());
        }
        return 0;
    }

    if (verb == "approve" || verb == "deny") {
        // Resolve the target among pending entries: unique prefix, or the only one.
        string want = rest.size() > 1 ? rest[1] : "";
        vector<string> hits;
        for (auto& [id, e] : all.items()) {
            if (e.value("status", "") != "pending") continue;
            if (want.empty() || id.rfind(want, 0) == 0 ||
                id.rfind("ap-" + want, 0) == 0) hits.push_back(id);
        }
        if (hits.empty()) {
            cerr << (want.empty() ? "no pending approvals" : "no pending approval matches '" + want + "'") << endl;
            return 1;
        }
        if (hits.size() > 1) {
            cerr << "ambiguous: " << hits.size() << " pending approvals match";
            if (!want.empty()) cerr << " '" << want << "'";
            cerr << " - run 'anchorbolt-server approvals list'" << endl;
            return 1;
        }
        string id = hits[0];
        Json entry = all[id];
        fs::path decDir = decisionsDir(fs::path(dataDir));
        error_code ec;
        fs::create_directories(decDir, ec);
        {
            ofstream out(decDir / (id + ".json"));
            if (!out) { cerr << "cannot write to " << decDir.string() << endl; return 1; }
            out << Json{{"decision", verb == "approve" ? "approve" : "deny"},
                        {"by", "cli"}}.dump() << "\n";
        }
        cout << (verb == "approve" ? "approving " : "denying ") << id << ": "
             << actionOf(entry) << " on " << textOf(entry, "app")
             << " (requested by " << requesterOf(entry) << ")" << endl;
        // Wait for the running serve to pick the decision up and (on approve)
        // execute; the sweeper polls every 2s.
        for (int i = 0; i < 15; i++) {
            this_thread::sleep_for(chrono::seconds(1));
            Json cur = load();
            if (!cur.contains(id)) continue;
            string st = cur[id].value("status", "");
            if (st == "pending") continue;
            cout << st;
            if (st == "approved") {
                string txt = resultText(cur[id]);
                if (!txt.empty()) cout << " - " << txt;
            }
            cout << endl;
            return 0;
        }
        cerr << "decision written but serve did not pick it up (is `anchorbolt-server serve` running with --data "
             << dataDir << "?)" << endl;
        return 1;
    }

    cerr << "usage: anchorbolt-server approvals [list | approve [id] | deny [id]] [--data <dir>]" << endl;
    return 1;
}
