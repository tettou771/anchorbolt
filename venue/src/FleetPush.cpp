// anchorbolt start: the push sender (records and logs to the fleet server).
#include "common/JsonSafe.h"
#include "RemoteRefusal.h"
#include "FleetPush.h"
#include "LogFolder.h"
#include "OversizeImages.h"

using namespace std;
using namespace tc;

namespace startimpl {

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
    string usedId;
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
    string usedId;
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

// Signs that another start sends for this app (the server has forgotten our
// spool, or holds a log position that is not ours). Two starts replace each
// other with every report, a few seconds apart; a server that is restored or
// emptied twice is so minutes or more apart. Two signs within the window
// switch record keep mode on for half of it and log reset mode for all of it:
// the next record sign falls into the window and nothing is sent again.
constexpr auto kSignWindow = chrono::minutes(2);
constexpr auto kSignMode = kSignWindow / 2;
// Ordinary correction moves the system clock by milliseconds in two minutes.
// More than this is sleep or a clock step: follow the server, at worst sending again.
constexpr auto kSignClockTolerance = chrono::seconds(5);
constexpr size_t kMaxKeptRanges = 1000;   // Bound confirmations retained across competing server views.

struct SignTime {
    chrono::steady_clock::time_point steady;
    chrono::system_clock::time_point system;
};

namespace detail {
thread_local function<SignTime()> signNowForTest;
}

static SignTime signNow() {
    return detail::signNowForTest ? detail::signNowForTest() :
        SignTime{chrono::steady_clock::now(), chrono::system_clock::now()};
}

// Signs stay recent and modes stay on only while both elapsed times agree.
// The same code applies whether steady counts sleep (Windows, macOS) or not (Linux).
struct SignMode {
    chrono::milliseconds window = kSignWindow, mode = kSignMode;
    optional<SignTime> last;
    chrono::steady_clock::time_point until{};

    bool active() const {
        auto now = signNow();
        return now.steady < until && clocksAgree(now);
    }
    bool recent() const { return recent(signNow()); }
    bool sign(bool force = false) {
        auto now = signNow();
        bool together = force || recent(now);
        last = now;
        until = together ? last->steady + mode : chrono::steady_clock::time_point{};
        return together;
    }

private:
    bool clocksAgree(const SignTime& now) const {
        if (!last) return false;
        // Convert before subtracting so even large clock steps cannot overflow ticks.
        using Milliseconds = chrono::duration<long double, milli>;
        auto steady = Milliseconds(now.steady.time_since_epoch()) - Milliseconds(last->steady.time_since_epoch());
        auto system = Milliseconds(now.system.time_since_epoch()) - Milliseconds(last->system.time_since_epoch());
        auto difference = system - steady;
        return difference >= -kSignClockTolerance && difference <= kSignClockTolerance;
    }
    bool recent(const SignTime& now) const {
        return last && now.steady - last->steady <= window && clocksAgree(now);
    }
};

// A restored copy still covers some older confirmations; a forgotten spool covers none.
static bool forgottenSpool(const records::RangeSet& done, uint64_t from,
                           const records::RangeSet& batch, const records::RangeSet& view) {
    bool had = false;
    for (auto [a, b] : done.r) {
        a = max(a, from);
        if (a > b || batch.countIn(a, b) == b - a + 1) continue;
        had = true;
        for (auto [c, d] : view.r) {
            uint64_t lo = max(a, c), hi = min(b, d);
            if (lo <= hi && batch.countIn(lo, hi) < hi - lo + 1) return false;
        }
    }
    return had;
}

// Best-effort push to the fleet server. Failures never affect supervision;
// reachability changes are logged once, not per attempt. Lives on the
// PushSender thread only (no locking of its own).
class ServerPush {
public:
    ServerPush(const string& url, shared_ptr<AppIdentity> identity, const string& token)
        : identity_(std::move(identity)) {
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
    function<void(const string&)> onAccepted;
    function<RecReply()> recordsForTest;   // Selftests supply replies without a server.

    // Per-request timeout for the following requests (the exit drain shortens it).
    void setTimeout(long sec) { cli_.setTimeout(sec); }

    // Records as one framed request (Records.h): the batch header, then one
    // item per record. JSON records and images go together.
    RecReply records(const string& spool, uint64_t from, const vector<OutRec>& recs, const records::RangeSet& gone) {
        if (recordsForTest) return recordsForTest();
        string body;
        Json header = venueRequest({{"spool", spool}, {"from", from}, {"sentAt", unixMs()}});
        if (!gone.r.empty()) header["gone"] = gone.toJson();
        frames::append(body, dumpSafe(header));
        for (auto& r : recs) frames::append(body, r.header, r.body);
        const string id = identity_->id();
        if (id.empty()) return {};
        RecReply rr = reply(cli_.request("POST", string(proto::kPrefix) + id + "/records", body,
                                         frames::kContentType),
                            "records");
        rr.usedId = id;
        if (rr.status == 401 || rr.status == 403) identity_->refused(id);
        if ((rr.kind == RecReply::Stored || rr.kind == RecReply::Partial) && onAccepted) onAccepted(id);
        rr.sent = body.size();
        return rr;
    }

    // src is "app" (the app's TRUSSC_LOG_FILE) or "sup" (supervisor events).
    // prev: the server position this batch continues from (nullopt = none
    // known); reset: ask the server to accept it regardless (see LogShipper).
    LogReply logs(const string& src, const LogBatch& b, const optional<LogPos>& prev, bool reset) {
        Json body = venueRequest({{"src", src}, {"file", b.file}, {"end", b.end}, {"lines", b.lines},
                                  {"prev", prev ? Json{{"file", prev->first}, {"end", prev->second}} : Json()}});
        if (reset) body["reset"] = true;
        const string data = dumpSafe(body);
        const string id = identity_->id();
        if (id.empty()) return {};
        auto res = cli_.request("POST", string(proto::kPrefix) + id + "/log", data, "application/json");
        if (res.statusCode == 401 || res.statusCode == 403) identity_->refused(id);
        LogReply r;
        r.usedId = id;
        r.status = res.statusCode;
        r.sent = data.size();
        Json j = jsafe::parse(res.body);
        string why = venueRefusal(r.status, j);
        // Any answer from the server itself means it is reachable; 5xx may
        // come from a proxy in front of a dead server.
        report(r.status >= 200 && r.status < 500,
               r.status >= 500 ? "log: HTTP " + to_string(r.status) : string("log"),
               why);
        // The reply is JSON (Proto.h): {ok, proto, protoMin, protoMax, pos} or an error.
        const Json& pj = jsafe::object(j, "pos");
        if (!jsafe::str(pj, "file").empty())
            r.pos = LogPos{jsafe::str(pj, "file"), jsafe::i64(pj, "end")};
        r.code = jsafe::str(j, "error");
        if (r.status == 200 && jsafe::boolean(j, "ok") && noteProtocol(j))  r.kind = LogReply::Accepted;
        else if (!why.empty())                           r.kind = LogReply::Mismatch;
        else if (r.code == proto::kErrLogMoved && r.pos) r.kind = LogReply::Moved;
        else if (r.status == 401 || r.status == 403)     r.kind = LogReply::Refused;
        else if (r.status == 413)                        r.kind = LogReply::TooLarge;
        else if (r.status == 400 || r.status == 415 || r.status == 200)
                                                         r.kind = LogReply::Rejected;
        else                                             r.kind = LogReply::Retry;
        if (r.kind == LogReply::Accepted && onAccepted) onAccepted(id);
        if (r.kind == LogReply::Mismatch) r.text = why;
        if (r.kind == LogReply::Rejected || r.kind == LogReply::TooLarge) r.text = replyError(j, res.body);
        return r;
    }

private:
    RecReply reply(const tcx::curl::HttpResponse& res, const char* what) {
        RecReply r;
        r.status = res.statusCode;
        Json j = jsafe::parse(res.body);
        if ((r.status == 200 || r.status == 507) && !jsafe::str(j, "spool").empty() &&
            noteProtocol(j)) {
            r.spool = jsafe::str(j, "spool");
            r.seq = jsafe::u64(j, "seq");
            r.ahead = records::RangeSet::fromJson(j.contains("ahead") ? j["ahead"] : Json());
            for (auto& v : jsafe::array(j, "refused"))
                if (v.is_number_unsigned()) r.refused.push_back(v.get<uint64_t>());
        }
        string why = venueRefusal(r.status, j);
        report(r.status >= 200 && r.status < 500,
               r.status >= 500 ? string(what) + ": HTTP " + to_string(r.status) : string(what),
               why);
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

    void report(bool success, const string& what, const string& refusal) {
        if (success && !reachable_) {
            reachable_ = true;
            if (refusal.empty()) logNotice("anchorbolt") << "fleet server reachable again";
            else logNotice("anchorbolt") << "fleet server reached again, but it refuses this venue ("
                                         << (refusal == proto::kNoVenueApi ? "no /api/v" : "protocol version") << ")";
        } else if (!success && reachable_) {
            reachable_ = false;
            logWarning("anchorbolt") << "fleet server unreachable (" << what << " failed)";
        }
    }

    tcx::curl::HttpClient cli_;
    shared_ptr<AppIdentity> identity_;
    bool reachable_ = true;  // assume up so the first failure logs
};


// One log source (prefix "app-" or "anchorbolt-"): reads complete lines from
// the store's log files in cursor order, rolling across days, and ships them
// via ServerPush. Cursor persistence is the caller's job (lazily, so SD cards
// aren't worn down by a write every cycle). Lives on the PushSender thread.
class LogShipper {
public:
    LogShipper(string src, string prefix) : src_(std::move(src)), prefix_(std::move(prefix)) {}

    // Without a cursor or an accepted id, start at the oldest file with a reset.
    // A saved cursor resumes its own offset and pending reset. Otherwise keep
    // the current tail until the server supplies its position.
    void init(const Json& saved, VenueStore& store) {
        const string active = store.activeLog(prefix_);
        resetNext_ = jsafe::boolean(saved, "reset");
        if (store.logsStartFresh()) {
            file_ = active;
            auto names = store.logNames(prefix_);
            if (!names.empty()) file_ = *min_element(names.begin(), names.end());
            auto span = store.logSpan(file_);
            offset_ = span ? span->base : 0;
            resetNext_ = saveNow_ = true;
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

    // Repeated record forgetting also makes each log batch a reset for a while.
    void otherStart() { signs_.sign(true); }
    bool resetMode() const { return signs_.active(); }
    void signWindow(chrono::milliseconds window) { signs_.window = signs_.mode = window; }

    // A new cycle: allow up to kMaxBatchesPerCycle more batches (the pace a
    // big backlog drains at, as before the sender thread).
    void nudge() { budget_ = kMaxBatchesPerCycle; }
    void retryNow() { retryAt_ = {}; nudge(); }
    bool pending() const { return budget_ > 0 && !unreadable_; }
    bool drained() const { return drained_; }
    bool unreadable() const { return unreadable_; }
    void pause() { budget_ = 0; }
    void wantReset() {
        drained_ = false;
        if (acked_) { resetNext_ = saveNow_ = dirty_ = true; }
    }

    // Ship ONE pending batch (the sender checks for a heartbeat between
    // batches). Transport failure or a refusal ends this cycle's budget and
    // keeps the batch for the next one.
    void shipOne(ServerPush& push, VenueStore& store) {
        if (!pending()) return;
        if (chrono::steady_clock::now() < retryAt_) { budget_ = 0; return; }  // refused: slow pace
        const string active = store.activeLog(prefix_);
        const auto before = make_pair(file_, offset_);
        if (!inflight_) inflight_ = nextBatch(store, active);
        if (!inflight_) {
            budget_ = 0;
            drained_ = true;
            if (store.olderLogs()) for (const auto& name : store.logNames(prefix_)) {
                auto span = store.logSpan(name);
                if (!span || (span->end > 0 && (name > file_ || (name == file_ && span->end > offset_)))) drained_ = false;
            }
            if (store.olderLogs() && !drained_ && before == make_pair(file_, offset_))
                unreadable_ = drained_ = true;
            return;
        }
        drained_ = false;
        --budget_;
        LogReply r = push.logs(src_, *inflight_, acked_, resetNext_ || resetMode());
        bool smallTaken = false;
        if (r.kind == LogReply::TooLarge && inflight_->lines.size() == 1 && (smallTaken = takesSmall(push)))
            r = push.logs(src_, *inflight_, acked_, resetNext_ || resetMode());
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
            store.acceptedId(r.usedId, PushKind::Logs);
            maxAccepted_ = max(maxAccepted_, r.sent);
            maxLines_ = min(kMaxBatchLines, maxLines_ * 2);   // back up after a 413
            accepted(store);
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
            // One line refused on its own, twice, with a request without
            // lines tried in between. It is dropped only when that one was
            // taken and every body taken so far was smaller than this one:
            // then this line really is too big. Otherwise the server or a
            // proxy refuses even small bodies, or took bodies at least this
            // big, and dropping would eat ordinary lines: keep it, retry
            // slowly.
            if (!smallTaken || r.sent <= maxAccepted_) {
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
            resetNext_ = saveNow_ = true;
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
        Json j = {{"file", file_}, {"offset", offset_},
                  {"acked", acked_ ? Json{{"file", acked_->first}, {"end", acked_->second}} : Json()}};
        if (resetNext_) j["reset"] = true;
        return j;
    }
    const string& file() const { return file_; }
    bool dirty() const { return dirty_; }
    bool takeSaveNow() { return exchange(saveNow_, false); }
    void clearDirty() { dirty_ = saveNow_ = false; }

private:
    friend bool logPositionSelftest(const fs::path& root);
    void accepted(VenueStore& store) {
        acceptedThisRun_ = true;
        saveNow_ |= resetNext_;
        offset_ = inflight_->end;
        acked_ = LogPos{inflight_->file, inflight_->end};
        resetNext_ = false;
        dirty_ = true;
        store.logDelivered(inflight_->file, inflight_->end);
        inflight_.reset();
    }
    static constexpr int     kMaxBatchesPerCycle = 20;
    static constexpr int64_t kMaxBatchBytes      = 256 * 1024;
    static constexpr size_t  kMaxBatchLines      = 500;
    static constexpr int     kRefusedRetrySec    = 60;

    // After a 413 on one line: does the server take a small log request right
    // now? Asked with a batch that has no lines and names no file: the server
    // stores nothing for it and keeps its position. A 409 (it holds another
    // position) or an error in its own words is an answer from it, too.
    bool takesSmall(ServerPush& push) {
        LogReply r = push.logs(src_, LogBatch{}, acked_, false);
        if (r.kind != LogReply::Accepted && r.kind != LogReply::Moved &&
            !(r.kind == LogReply::Rejected && !r.code.empty())) return false;
        maxAccepted_ = max(maxAccepted_, r.sent);
        return true;
    }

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
                hint = "; the server or a proxy refuses small requests, too, or has taken one at "
                       "least as big as this one (" + to_string(r.sent) + " bytes), so the line is "
                       "not dropped";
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

    // One of our log file names: the prefix, ".log", in between only what we use.
    bool ours(const string& n) const {
        return n.rfind(prefix_, 0) == 0 && n.size() > 4 &&
               n.compare(n.size() - 4, 4, ".log") == 0 &&
               n.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.") == string::npos;
    }

    // Ordinary batches end at newlines; long lines can end at raw slab boundaries.
    bool insideLine(VenueStore& store, const string& active, const LogPos& pos, const LogSpan& span) const {
        if (pos.second == span.base || (pos.first != active && pos.second == span.end)) return false;
        int64_t bytes = min(pos.second - span.base, kMaxBatchBytes);
        int64_t start = pos.second - bytes, at = start;
        string before = store.readLog(pos.first, at, bytes);
        if (at != start || (int64_t)before.size() != bytes || before.empty()) return false;
        return before.back() != '\n' && (bytes < kMaxBatchBytes || before.find('\n') != string::npos);
    }

    // The server holds `pos` for this source, not what we sent as prev:
    // continue from there. If that spot no longer exists here (file pruned,
    // or shorter than pos), resend from the oldest file we still have that
    // is not older than pos.file — or the start of the active file — and ask
    // the server to accept it as a reset. The cursor's file is what
    // pruneLogs protects, so files to be re-sent stay on disk.
    void moveTo(VenueStore& store, const string& active, const LogPos& pos) {
        const string& pf = pos.first;
        bool mine = ours(pf);
        string shown = mine ? pf : "a file that is not ours";
        optional<LogSpan> span = mine ? store.logSpan(pf) : nullopt;
        bool held = span && pos.second >= span->base && span->end >= pos.second;
        bool midLine = held && insideLine(store, active, pos, *span);
        if (acked_ && (midLine || (acceptedThisRun_ && pos != *acked_))) {
            if (signs_.sign(midLine || pos > *acked_)) {
                // A reset is always accepted, so this frozen batch cannot loop on Moved.
                resetNext_ = saveNow_ = dirty_ = true;
                if (!exchange(otherStartSaid_, true))
                    eventLog("[log] the fleet server's position for the " + src_ + " log is another start's (" +
                             shown + ":" + to_string(pos.second) + "); continuing at our own");
                return;
            }
        }
        string was = file_ + ":" + to_string(offset_);
        inflight_.reset();
        maxLines_ = kMaxBatchLines;
        dirty_ = true;
        if (held && !midLine) {
            file_ = pf;
            offset_ = pos.second;
            acked_ = pos;
            eventLog("[log] server holds the " + src_ + " log up to " + shown + ":" +
                     to_string(pos.second) + " (cursor was " + was + "); resuming from there");
            return;
        }
        if (store.olderLogs() && !midLine) {
            // A position outside this folder belongs to another start. Keep our
            // confirmed offset even when its file name sorts before that reply.
            if (acked_) { file_ = acked_->first; offset_ = acked_->second; }
            resetNext_ = saveNow_ = true;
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
        resetNext_ = saveNow_ = true;
        eventLog("[log] server holds the " + src_ + " log up to " + shown + ":" +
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
    bool drained_ = false, unreadable_ = false;
    bool dirty_ = false;   // cursor changed since the last save
    optional<LogBatch> inflight_;  // frozen until confirmed (exact resend)
    optional<LogPos> acked_;       // the server's position as last confirmed (prev)
    bool saveNow_ = false;        // reset transitions are persisted immediately
    bool resetNext_ = false;       // next batch does not continue acked_
    // Accepted resets give no signs; wait for records to renew them after keep mode ends.
    SignMode signs_{kSignWindow, kSignWindow};
    bool acceptedThisRun_ = false, otherStartSaid_ = false;   // see moveTo
    bool refused_ = false;         // 401/403 state (logged once per change)
    string rejectedSaid_;          // 400/415: the reply last logged ("" = none)
    size_t maxLines_ = kMaxBatchLines;  // lines per batch (smaller after a 413)
    size_t maxAccepted_ = 0;       // largest request body the server took (this process)
    chrono::steady_clock::time_point retryAt_{};  // no attempt before this
    int budget_ = 0;               // batches left in this cycle (see nudge)
};

struct CursorSaveState {
    uint64_t acked = 0;
    Json oversize;
    bool retry = false;

    bool needed(bool dirty, uint64_t position, const Json& state) const {
        return dirty || retry || position != acked || state != oversize;
    }
    void wrote(bool spoolOk, bool cursorOk, uint64_t position, const Json& state) {
        retry = !spoolOk || !cursorOk;
        if (spoolOk) acked = position;
        if (cursorOk) oversize = state;
    }
};

bool cursorSaveSelftest() {
    CursorSaveState saved;
    Json state = {{"count", 1}};
    if (saved.needed(false, 0, Json())) return false;
    if (!saved.needed(true, 0, Json()) || !saved.needed(false, 1, Json()) ||
        !saved.needed(false, 0, state)) return false;
    saved.wrote(true, true, 0, Json());
    if (saved.needed(false, 0, Json())) return false;
    saved.wrote(true, false, 0, state);
    if (!saved.needed(false, 0, state) || !saved.oversize.is_null()) return false;
    saved.wrote(true, true, 1, state);
    if (saved.needed(false, 1, state)) return false;
    saved.wrote(true, false, 2, state);
    if (!saved.needed(false, 2, state)) return false;
    saved.wrote(true, true, 2, state);
    if (saved.needed(false, 2, state)) return false;
    if (!saved.needed(false, 2, Json())) return false;
    saved.wrote(true, false, 2, Json());
    if (!saved.needed(false, 2, Json()) || saved.oversize != state) return false;
    saved.wrote(true, true, 2, Json());
    if (saved.needed(false, 2, Json())) return false;
    saved.wrote(false, true, 3, state);
    if (!saved.needed(false, 3, state) || saved.acked != 2 || saved.oversize != state) return false;
    saved.wrote(true, true, 3, state);
    return !saved.needed(false, 3, state);
}

struct SignClockForTest {
    SignTime now{};
    function<SignTime()> previous =
        exchange(detail::signNowForTest, [this] { return now; });
    ~SignClockForTest() { detail::signNowForTest = std::move(previous); }
    void pass(chrono::milliseconds d) { now.steady += d; now.system += d; }
    void step(chrono::milliseconds d) { now.system += d; }
    void sleep(chrono::milliseconds d) { step(d); }
};

bool recordPositionSelftest(const fs::path& root);

// Exercises persistence and reset transitions without a server or network.
bool logPositionSelftest(const fs::path& root) {
    SignClockForTest clock;
    bool ok = true;
    auto check = [&](const char* name, bool value) {
        if (!value) { cerr << "FAIL log-position: " << name << endl; ok = false; }
    };
    fs::create_directories(root);
    auto folder = root / "logs";
    auto last = root / "last-log-folder.json";
    auto makeStore = [&] { return unique_ptr<VenueStore>(newDiskStore(folder, 3, 1048576, "position-test", last)); };
    auto store = makeStore();
    fileutil::writeAtomic(folder / "mark.json", logFolderMark("https://fleet.example", "token").dump());
    const string oldest = "app-2000-01-01.log";
    fileutil::writeAtomic(folder / oldest, "first\nsecond\n");
    fileutil::writeAtomic(folder / "app-2000-01-02.log", "later\n");
    fileutil::writeAtomic(folder / store->activeLog("app-"), "today\n");
    LogShipper ship("app", "app-");
    ship.init({}, *store);
    check("no cursor starts at oldest with reset", ship.file_ == oldest && ship.offset_ == 0 && ship.resetNext_);
    check("save pending reset", store->saveCursor({{"app", ship.cursorJson()}}));
    LogShipper restarted("app", "app-");
    restarted.init(store->loadCursor()["app"], *store);
    check("restart keeps pending reset", restarted.file_ == oldest && restarted.offset_ == 0 && restarted.resetNext_);
    restarted.inflight_ = restarted.nextBatch(*store, store->activeLog("app-"));
    check("oldest file is shipped", restarted.inflight_ && restarted.inflight_->start == 0);
    if (!restarted.inflight_) return false;
    restarted.accepted(*store);
    check("accepted reset needs immediate save", restarted.takeSaveNow() && !restarted.resetNext_);
    check("immediate save request taken once, cursor stays dirty", !restarted.takeSaveNow() && restarted.dirty());
    store->saveCursor({{"app", restarted.cursorJson()}});
    auto saved = store->loadCursor();
    check("accepted reset gone from disk", !saved["app"].contains("reset"));
    LogShipper continued("app", "app-");
    continued.init(saved["app"], *store);
    check("confirmed cursor continues", continued.offset_ == 13 && !continued.resetNext_);
    fileutil::writeAtomic(folder / "push-cursor.json", "{");
    LogShipper unreadable("app", "app-");
    unreadable.init(store->loadCursor(), *store);
    check("unreadable cursor keeps active tail", unreadable.file_ == store->activeLog("app-") &&
          unreadable.offset_ == 6 && !unreadable.resetNext_);
    check("accepted id saved", setLogFolderId(folder, "position-app"));
    fs::remove(folder / "push-cursor.json");
    LogShipper missing("app", "app-");
    missing.init(store->loadCursor(), *store);
    check("missing cursor with accepted id keeps active tail", missing.file_ == store->activeLog("app-") &&
          missing.offset_ == 6 && !missing.resetNext_);
    missing.moveTo(*store, store->activeLog("app-"), {oldest, 6});
    check("server corrects missing cursor", missing.file_ == oldest && missing.offset_ == 6 && !missing.resetNext_);

    {
        struct RestoreStore {
            VenueStore* previous;
            ~RestoreStore() { g_store = previous; }
        } restore{exchange(g_store, store.get())};
        const string active = store->activeLog("app-");
        auto frozen = [](const LogShipper& s) {
            return s.inflight_ ? Json{{"file", s.inflight_->file}, {"start", s.inflight_->start},
                                     {"end", s.inflight_->end}, {"lines", s.inflight_->lines}} : Json();
        };
        LogShipper race("app", "app-");
        race.init(saved["app"], *store);
        race.inflight_ = LogBatch{oldest, 13, 20, {"own next line"}};
        race.accepted(*store);
        race.inflight_ = LogBatch{oldest, 20, 27, {"own pending line"}};
        auto own = race.cursorJson();
        own["reset"] = true;
        auto batch = frozen(race);
        race.clearDirty();
        store->acceptedId("position-app", PushKind::Logs);
        store->acceptedId("position-app", PushKind::Records);
        fileutil::writeAtomic(last, "{}");
        race.moveTo(*store, active, {"z-foreign\ninjected-ahead.log", 100});
        auto rewritten = [&] {
            string data;
            fileutil::readSecretFile(last, 4096, data);
            return jsafe::parse(data);
        };
        store->acceptedId("position-app", PushKind::Logs);
        check("log acceptance rereads last folder after ahead sign", jsafe::str(rewritten(), "logs") == store->records().id());
        store->acceptedId("position-app", PushKind::Records);
        check("record acceptance rereads last folder after ahead sign", jsafe::str(rewritten(), "records") == store->records().id());
        check("ahead position keeps cursor and frozen batch, adds reset", race.cursorJson() == own &&
              frozen(race) == batch && race.dirty() && race.takeSaveNow());
        race.moveTo(*store, active, {"app-2099-01-01.log", 1});
        check("ahead file also keeps cursor and reset wish", race.cursorJson() == own && frozen(race) == batch);
        store->saveCursor({{"app", race.cursorJson()}});
        LogShipper retry("app", "app-");
        retry.init(store->loadCursor()["app"], *store);
        check("reset wish survives restart", retry.cursorJson() == own && !retry.acceptedThisRun_);
        race.accepted(*store);
        check("accepting reset advances own cursor and clears wish", race.offset_ == 27 &&
              race.acked_ == LogPos(oldest, 27) && !race.resetNext_ && !race.inflight_ && race.takeSaveNow());

        check("ahead sign enables reset mode", race.resetMode());
        clock.pass(kSignWindow);
        check("reset mode ends at its deadline", !race.resetMode() && !race.resetNext_);
        race.inflight_ = LogBatch{oldest, 27, 34, {"next"}};
        race.moveTo(*store, active, {oldest, 6});
        check("behind shortly after ahead reset mode ends resumes resets", race.resetMode() && race.offset_ == 27);
        race.accepted(*store);
        clock.pass(kSignWindow + chrono::milliseconds(1));
        race.moveTo(*store, active, {oldest, 6});
        check("behind outside ahead window follows server", !race.resetMode() && race.offset_ == 6);

        LogShipper back("sup", "anchorbolt-");
        const string sup = "anchorbolt-2000-01-01.log";
        fileutil::writeAtomic(folder / sup, "first\nsecond\n");
        back.init({{"file", sup}, {"offset", 0}}, *store);
        back.inflight_ = LogBatch{sup, 0, 13, {"first", "second"}};
        back.accepted(*store);
        back.inflight_ = LogBatch{sup, 13, 19, {"third"}};
        fileutil::writeAtomic(last, "{}");
        back.moveTo(*store, store->activeLog("anchorbolt-"), {sup, 6});
        store->acceptedId("position-app", PushKind::Logs);
        store->acceptedId("position-app", PushKind::Records);
        check("acceptances reread both last-folder kinds after first behind", rewritten() ==
              Json{{"logs", store->records().id()}, {"records", store->records().id()}});
        check("first behind position moves", back.offset_ == 6 && back.acked_ == LogPos(sup, 6) &&
              !back.inflight_ && !back.resetNext_);
        clock.pass(kSignWindow + chrono::milliseconds(1));
        back.inflight_ = LogBatch{sup, 6, 13, {"second"}};
        back.accepted(*store);
        back.inflight_ = LogBatch{sup, 13, 19, {"third"}};
        back.moveTo(*store, store->activeLog("anchorbolt-"), {sup, 6});
        check("behind-behind outside window follows again", back.offset_ == 6 && !back.resetMode() && !back.resetNext_);
        back.inflight_ = LogBatch{sup, 6, 13, {"second"}};
        back.accepted(*store);
        back.inflight_ = LogBatch{sup, 13, 19, {"third"}};
        clock.pass(chrono::seconds(1));
        own = back.cursorJson(); own["reset"] = true;
        batch = frozen(back);
        back.moveTo(*store, store->activeLog("anchorbolt-"), {sup, 6});
        back.moveTo(*store, store->activeLog("anchorbolt-"), {sup, 0});
        check("second behind position keeps cursor, frozen batch and reset", back.cursorJson() == own &&
              frozen(back) == batch && back.takeSaveNow() && back.resetMode());
        back.accepted(*store);
        clock.pass(kSignWindow);
        check("behind reset mode ends", !back.resetMode() && !back.resetNext_);

        back.otherStart();
        clock.pass(kSignWindow);
        back.inflight_ = LogBatch{sup, 19, 26, {"fourth"}};
        back.moveTo(*store, store->activeLog("anchorbolt-"), {sup, 6});
        check("record keep sign counts toward a later behind position", back.offset_ == 19 && back.resetMode());

        LogShipper before("app", "app-");
        before.init(saved["app"], *store);
        before.moveTo(*store, active, {"app-2000-01-02.log", 6});
        check("before acceptance ahead still moves", before.file_ == "app-2000-01-02.log" && before.offset_ == 6);
        before.moveTo(*store, active, {oldest, 6});
        before.moveTo(*store, active, {oldest, 0});
        check("before acceptance repeated behind still moves", before.file_ == oldest && before.offset_ == 0 &&
              !before.resetNext_ && !before.signs_.last);
        const string foreign = "app-foreign\ninjected-follow.log";
        check("line break is not our file name", !before.ours(foreign));
        before.moveTo(*store, active, {foreign, 6});
        int64_t at = 0;
        string events = store->readLog(store->activeLog("anchorbolt-"), at, 65536);
        check("foreign names never reach either event path", events.find("injected-") == string::npos &&
              events.find("a file that is not ours:100") != string::npos &&
              events.find("a file that is not ours:6") != string::npos);
        for (const string src : {"app", "sup"}) {
            string phrase = "[log] the fleet server's position for the " + src + " log is another start's (";
            auto first = events.find(phrase);
            check("one conflict event per source", first != string::npos && events.find(phrase, first + 1) == string::npos);
        }

        for (bool afterAcceptance : {true, false}) {
            LogShipper s("app", "app-");
            s.init({{"file", oldest}, {"offset", 6}, {"acked", {{"file", oldest}, {"end", 6}}}}, *store);
            if (afterAcceptance) {
                s.inflight_ = LogBatch{oldest, 6, 13, {"second"}};
                s.accepted(*store);
            }
            s.inflight_ = LogBatch{oldest, s.offset_, s.offset_ + 6, {"pending"}};
            auto own = s.cursorJson(); own["reset"] = true;
            auto batch = frozen(s);
            s.clearDirty();
            s.moveTo(*store, active, {oldest, 9});
            check(afterAcceptance ? "first mid-line below accepted keeps own cursor and frozen batch" :
                                    "mid-line above saved cursor before acceptance keeps own cursor and frozen batch",
                  s.cursorJson() == own && frozen(s) == batch && s.dirty() && s.takeSaveNow() && s.resetMode());
            int64_t at = 0;
            auto noted = store->readLog(store->activeLog("anchorbolt-"), at, 65536);
            s.moveTo(*store, active, {oldest, 9});
            at = 0;
            check("repeated mid-line conflict adds no event", s.otherStartSaid_ &&
                  store->readLog(store->activeLog("anchorbolt-"), at, 65536) == noted);
        }
        {
            LogShipper s("app", "app-");
            s.init({}, *store);
            s.moveTo(*store, active, {oldest, 9});
            check("mid-line without ack starts at base as reset", s.file_ == oldest && s.offset_ == 0 &&
                  !s.acked_ && s.resetNext_ && s.takeSaveNow());
        }
        {
            LogShipper s("app", "app-");
            s.init(saved["app"], *store);
            s.moveTo(*store, active, {oldest, 6});
            check("line start still follows server", s.file_ == oldest && s.offset_ == 6 &&
                  s.acked_ == LogPos(oldest, 6) && !s.resetNext_ && !s.resetMode());
            const string edge = "app-2000-01-03.log";
            fileutil::writeAtomic(folder / edge, "unfinished");
            s.moveTo(*store, active, {edge, 10});
            check("finished file's unterminated end still follows server", s.file_ == edge && s.offset_ == 10 &&
                  s.acked_ == LogPos(edge, 10) && !s.resetNext_ && !s.resetMode());
            fileutil::writeAtomic(folder / edge, "first\n" + string(LogShipper::kMaxBatchBytes + 20, 'x') + "\n");
            int64_t slabEnd = 6 + LogShipper::kMaxBatchBytes;
            s.moveTo(*store, active, {edge, slabEnd});
            check("inside oversized line still follows server", s.file_ == edge && s.offset_ == slabEnd &&
                  s.acked_ == LogPos(edge, slabEnd) && !s.resetNext_ && !s.resetMode());
            fs::remove(folder / edge);
        }

        // Each case starts with its own sign history and confirmed position.
        for (auto step : {chrono::milliseconds(1000), chrono::milliseconds(-1000),
                          chrono::milliseconds(5000), chrono::milliseconds(-5000),
                          chrono::milliseconds(5001), chrono::milliseconds(-5001),
                          chrono::milliseconds(600000), chrono::milliseconds(-3600000)}) {
            SignClockForTest clock;
            LogShipper s("app", "app-");
            s.init(saved["app"], *store);
            auto accept = [&] {
                s.inflight_ = LogBatch{oldest, 6, 13, {"second"}};
                s.accepted(*store);
            };
            accept();
            s.moveTo(*store, active, {oldest, 6});
            accept();
            clock.pass(chrono::seconds(1));
            clock.step(step);
            s.moveTo(*store, active, {oldest, 6});
            bool close = step >= -kSignClockTolerance && step <= kSignClockTolerance;
            check("second behind respects clock tolerance in either direction",
                  s.resetMode() == close && s.resetNext_ == close && s.offset_ == (close ? 13 : 6));
        }
        for (bool backwards : {false, true}) {
            SignClockForTest clock;
            LogShipper s("app", "app-");
            s.init(saved["app"], *store);
            auto accept = [&] {
                s.inflight_ = LogBatch{oldest, 6, 13, {"second"}};
                s.accepted(*store);
            };
            accept();
            s.moveTo(*store, active, {oldest, 6});
            accept();
            clock.pass(chrono::seconds(1));
            s.moveTo(*store, active, {oldest, 6});
            check("close behind signs enable mode before clock change", s.resetMode());
            accept();
            if (backwards) clock.step(-chrono::hours(1));
            else clock.sleep(chrono::minutes(10));
            check("sleep or backwards step ends log reset mode", !s.resetMode());
            s.moveTo(*store, active, {oldest, 6});
            check("first sign after clock change follows without reviving mode",
                  !s.resetMode() && !s.resetNext_ && s.offset_ == 6);
            accept();
            clock.pass(chrono::seconds(1));
            s.moveTo(*store, active, {oldest, 6});
            check("next close sign after clock change enables reset mode again", s.resetMode() && s.offset_ == 13);
        }
        {
            SignClockForTest clock;
            LogShipper s("app", "app-");
            s.init(saved["app"], *store);
            s.inflight_ = LogBatch{oldest, 6, 13, {"second"}};
            s.accepted(*store);
            s.moveTo(*store, active, {oldest, 6});
            s.inflight_ = LogBatch{oldest, 6, 13, {"second"}};
            s.accepted(*store);
            clock.pass(chrono::minutes(10));
            s.moveTo(*store, active, {oldest, 6});
            check("sleep counted by both clocks follows server", !s.resetMode() && !s.resetNext_ && s.offset_ == 6);

            // Another start can write both kinds after the sign, before our acceptance.
            fileutil::writeAtomic(last, Json{{"logs", "other-l"}, {"records", "other-r"}}.dump());
            store->acceptedId("position-app", PushKind::Records);
            check("records acceptance after sign preserves other start's logs id", rewritten() ==
                  Json{{"logs", "other-l"}, {"records", store->records().id()}});
            store->acceptedId("position-app", PushKind::Logs);
            check("logs acceptance after sign completes both own ids", rewritten() ==
                  Json{{"logs", store->records().id()}, {"records", store->records().id()}});

            // Another start can write between the first acceptances of the two kinds.
            s.moveTo(*store, active, {oldest, 0});
            store->acceptedId("position-app", PushKind::Logs);
            fileutil::writeAtomic(last, Json{{"logs", "other-l"}, {"records", "other-r"}}.dump());
            store->acceptedId("position-app", PushKind::Records);
            check("records acceptance after logs rereads other start's ids", rewritten() ==
                  Json{{"logs", "other-l"}, {"records", store->records().id()}});
        }
    }

    // Both sources keep their own confirmed positions when another folder sent.
    saved["sup"] = {{"file", "anchorbolt-2000-01-01.log"}, {"offset", 7},
                    {"acked", {{"file", "anchorbolt-2000-01-01.log"}, {"end", 7}}}};
    store->saveCursor(saved);
    store->records().add("event", {{"text", "confirmed"}});
    store->records().add("event", {{"text", "pending"}});
    store->records().save(1);
    fileutil::writeAtomic(last, Json{{"logs", "other"}, {"records", "other"}}.dump());
    auto lastTime = fs::last_write_time(last) - chrono::seconds(10);
    fs::last_write_time(last, lastTime);
    auto lastIds = [&] {
        string data;
        fileutil::readSecretFile(last, 4096, data);
        return jsafe::parse(data);
    };
    store->preparePush(saved);
    check("prepare leaves last accepted folders untouched", fs::last_write_time(last) == lastTime &&
          lastIds() == Json{{"logs", "other"}, {"records", "other"}});
    check("returning spool starts above saved ack", store->records().from() == 2);
    records::RangeSet done;
    done.add(1, store->records().savedAcked());
    auto pending = store->records().backlog(done, 10);
    check("returning spool sends only pending records", pending.size() == 1 && pending[0].seq == 2);
    auto switched = store->loadCursor();
    check("switch persists both reset wishes", jsafe::boolean(switched["app"], "reset") && jsafe::boolean(switched["sup"], "reset"));
    LogShipper returned("app", "app-");
    returned.init(switched["app"], *store);
    check("switch keeps own offset", returned.offset_ == 13 && returned.resetNext_);
    LogShipper returnedSup("sup", "anchorbolt-");
    returnedSup.init(switched["sup"], *store);
    check("switch keeps supervisor offset", returnedSup.offset_ == 7 && returnedSup.resetNext_);
    store->records().closeClean();
    store.reset();
    store = makeStore();
    saved = store->loadCursor();
    store->preparePush(saved);
    LogShipper stopped("app", "app-");
    stopped.init(saved["app"], *store);
    check("stop after switch preserves reset", stopped.offset_ == 13 && stopped.resetNext_);
    check("stop without acceptance reapplies spool floor", store->records().from() == 2 && fs::last_write_time(last) == lastTime);
    auto reopen = [&] {
        // Remove the wishes to check whether the last accepted folders ask for them again.
        saved["app"].erase("reset"); saved["sup"].erase("reset");
        store->saveCursor(saved);
        store->records().closeClean();
        store.reset();
        store = makeStore();
        saved = store->loadCursor();
        store->preparePush(saved);
    };
    reopen();
    check("no acceptance restores both reset wishes and floor", jsafe::boolean(saved["app"], "reset") &&
          jsafe::boolean(saved["sup"], "reset") && store->records().from() == 2);
    store->acceptedId("position-app", PushKind::Records);
    check("records acceptance only changes records id", lastIds() == Json{{"logs", "other"}, {"records", store->records().id()}});
    fs::last_write_time(last, lastTime);
    store->acceptedId("position-app", PushKind::Records);
    check("same records id not rewritten", fs::last_write_time(last) == lastTime);
    reopen();
    check("records acceptance removes floor but keeps both resets", store->records().from() == 1 &&
          jsafe::boolean(saved["app"], "reset") && jsafe::boolean(saved["sup"], "reset"));
    store->acceptedId("position-app", PushKind::Logs);
    check("logs acceptance changes logs id", lastIds() == Json{{"logs", store->records().id()}, {"records", store->records().id()}});
    fs::last_write_time(last, lastTime);
    store->acceptedId("position-app", PushKind::Logs);
    check("same logs id not rewritten", fs::last_write_time(last) == lastTime);
    reopen();
    check("same folder needs neither reset nor spool floor", !saved["app"].contains("reset") &&
          !saved["sup"].contains("reset") && store->records().from() == 1);
    store->records().add("event", {{"text", "before crash"}});
    store->severalSenders(true);
    store->acceptedId("position-app", PushKind::Logs);
    store.reset();
    store = makeStore();
    saved = store->loadCursor();
    check("crash cursor has neither reset wish", !saved["app"].contains("reset") && !saved["sup"].contains("reset"));
    store->preparePush(saved);
    check("several senders after crash resumes above saved ack", store->records().savedAcked() == 1 &&
          store->records().from() == store->records().savedAcked() + 1);
    check("several senders after crash asks for both log resets", jsafe::boolean(saved["app"], "reset") &&
          jsafe::boolean(saved["sup"], "reset"));
    store->acceptedId("position-app", PushKind::Records);
    store->acceptedId("position-app", PushKind::Logs);
    reopen();
    string oldId = store->records().id();
    store->records().newId();
    store->acceptedId("position-app", PushKind::Records);
    check("acceptance uses current spool id", store->records().id() != oldId &&
          lastIds() == Json{{"logs", oldId}, {"records", store->records().id()}});
    store->acceptedId("position-app", PushKind::Logs);
    check("logs acceptance uses current spool id", lastIds() == Json{{"logs", store->records().id()}, {"records", store->records().id()}});
    fs::remove(last);
    store->preparePush(saved);
    check("missing last folder adds no reset", !saved["app"].contains("reset"));
    fileutil::writeAtomic(last, "{");
    store->preparePush(saved);
    check("unreadable last folder adds no reset", !saved["app"].contains("reset"));
    store->records().closeClean();
    return recordPositionSelftest(root / "records") && ok;
}

struct PushSender::Core {
    Core(const StartOptions& opt, VenueStore& st, function<void(const string&)> callback = {}, OlderFoldersOptions old = {})
        : store(st), options(opt), onIdentity(std::move(callback)), noScreenshots(opt.noScreenshots), spool(st.records()),
          push(opt.serverUrl, opt.identity, opt.token),
          appShip("app", "app-"), supShip("sup", "anchorbolt-"), older(std::move(old)) {
        push.onAccepted = [this](const string& id) { confirmIdentity(id); };
        // Restore each folder's own position before writing this run's logs.
        Json saved = store.loadCursor();
        store.preparePush(saved);
        appShip.init(jsafe::object(saved, "app"), store);
        supShip.init(jsafe::object(saved, "sup"), store);
        int hour = 3600;
        // Test hook: shorten image refusal and message waits.
        if (const char* value = getenv("ANCHORBOLT_TEST_OVERSIZE_SEC")) {
            char* end = nullptr;
            long n = strtol(value, &end, 10);
            if (end != value && !*end && n > 0 && n <= 3600) hour = (int)n;
        }
        // Test hook: shorten the window and keep/reset mode together.
        if (const char* value = getenv("ANCHORBOLT_TEST_OTHER_START_SEC")) {
            char* end = nullptr;
            long n = strtol(value, &end, 10);
            if (end != value && !*end && n >= 2 && n <= 600) {
                signs.window = chrono::seconds(n);
                signs.mode = signs.window / 2;
            }
        }
        appShip.signWindow(signs.window);
        supShip.signWindow(signs.window);
        oversize = OversizeImages(hour);
        oversize.load(jsafe::object(saved, "oversize"), unixMs());
        cursorSnap = cursorJson();
        // A stop before the first reply must preserve reset wishes.
        if ((appShip.dirty() || supShip.dirty()) && store.saveCursor(cursorSnap)) {
            appShip.clearDirty();
            supShip.clearDirty();
        }
        if (saved.contains("oversize")) cursorSaved.oversize = jsafe::object(saved, "oversize");
        lastCursorSave = chrono::steady_clock::now();
        // Until the server says otherwise, it holds what it last confirmed.
        acked = spool.savedAcked();
        cursorSaved.acked = acked;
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
        Json j = {{"app", appShip.cursorJson()}, {"sup", supShip.cursorJson()}};
        if (!oversize.cursorJson().is_null()) j["oversize"] = oversize.cursorJson();
        return j;
    }

    struct OlderShips {
        OlderFolder* folder;
        LogShipper app{"app", "app-"}, sup{"sup", "anchorbolt-"};
        bool nextApp = true, announced = false, said = false;
        chrono::steady_clock::time_point savedAt = chrono::steady_clock::now();
        explicit OlderShips(OlderFolder* f, bool follows, RecordStore& current) : folder(f) {
            auto saved = f->logs->loadCursor();
            app.init(jsafe::object(saved, "app"), *f->logs);
            sup.init(jsafe::object(saved, "sup"), *f->logs);
            if (!follows) { app.wantReset(); sup.wantReset(); }
            errno = 0;
            if (!save(true)) f->cannotWrite(current);
            app.nudge(); sup.nudge();
        }
        bool save(bool force = false) {
            bool transition = app.takeSaveNow();
            transition |= sup.takeSaveNow();
            auto now = chrono::steady_clock::now();
            if (!force && !transition && now - savedAt < chrono::minutes(1)) return true;
            if (folder->logs->saveCursor({{"app", app.cursorJson()}, {"sup", sup.cursorJson()}})) {
                app.clearDirty(); sup.clearDirty(); savedAt = now;
                return true;
            }
            return false;
        }
        ~OlderShips() { if (!folder->writeFailed) save(true); }
    };

    void abandonOlder() {
        oldShips.clear();
        older.clear();
    }
    void confirmIdentity(const string& id) {
        if (confirmedId.empty()) {
            confirmedId = id;
        }
        else if (confirmedId != id) {
            olderDisabled = true;
            // A log reply may still be executing inside an OlderShips object.
            // Release its lock and cursor at the next sender boundary.
        }
        identityConfirmed = !olderDisabled && confirmedId == id;
    }
    void openOlder() {
        if (olderDisabled) { abandonOlder(); return; }
        if (older.options.current.empty() || !spool.supportsTakeover()) return;
        const string id = options.identity->id();
        if (id.empty()) return;
        if (!confirmedId.empty() && id != confirmedId) {
            olderDisabled = true; abandonOlder(); return;
        }
        if (options.identity->inDoubt()) return;
        // The looking scan releases each lock; only a confirmed identity opens folders.
        bool& scanned = identityConfirmed ? scannedConfirmedOlder : scannedOlder;
        if (!scanned) {
            older.scan(id, spool, identityConfirmed); scanned = true;
            if (!askedOlder && !currentAccepted) questionSpool = older.recordsSpool;
        }
        if (!identityConfirmed || olderReady) return;
        auto followed = older.followed("logs", spool.id());
        bool first = true;
        for (auto& f : older.folders) {
            if (!f->prepareRecords(spool)) continue;
            if (!f->unsentLogs) continue;
            if (f->mark.contains("id") && !f->readableLogCursor()) { f->unsentLogs = false; continue; }
            auto ships = make_unique<OlderShips>(f.get(), first && followed == f.get(), spool);
            if (f->writeFailed) continue;
            oldShips.push_back(std::move(ships));
            first = false;
        }
        olderReady = true;
        olderTurn = true;
        logUntil = chrono::steady_clock::now() + firstTurn;
        nudgeLogs();
    }
    void logTurn() {
        auto now = chrono::steady_clock::now();
        if (olderTurn && logUntil != chrono::steady_clock::time_point{} && now >= logUntil) {
            if (!oldShips.empty()) {
                oldShips.front()->save(true);
                if (!exchange(turnSaid, true)) {
                    string line = "[log] older log lines have been going first for 10 minutes; the current ones go now, the older ones in between";
                    logNotice("anchorbolt") << line; eventLog(line, false);
                }
            }
            olderTurn = false; nudgeLogs();
        } else if (!olderTurn && !oldShips.empty() && appShip.drained() && supShip.drained()) {
            auto& s = *oldShips.front();
            s.app.wantReset(); s.sup.wantReset(); s.save(true);
            s.announced = false;
            olderTurn = true; logUntil = now + laterTurn; nudgeLogs();
        }
    }
    bool logsPending() const {
        if (olderTurn && !olderReady && older.waitingLogs) return false;
        if (olderTurn && !oldShips.empty()) return oldShips.front()->app.pending() || oldShips.front()->sup.pending();
        return appShip.pending() || supShip.pending();
    }
    void nudgeLogs() {
        if (olderTurn && !oldShips.empty()) { oldShips.front()->app.nudge(); oldShips.front()->sup.nudge(); }
        else { appShip.nudge(); supShip.nudge(); }
    }

    // Runs only on the sender thread. Network waits never hold the producer mutex.
    bool askIdentity() {
        const string old = options.identity->id();
        tcx::curl::HttpClient cli;
        cli.setBaseUrl(options.serverUrl);
        cli.setBearerToken(options.token);
        cli.setTimeout(5);
        auto res = cli.request("POST", string(proto::kPrefix) + "whoami",
                               dumpSafe(venueRequest()), "application/json");
        auto answer = whoamiAnswer(res.statusCode, res.body);
        Json reply = jsafe::parse(res.body);
        venueRefusal(res.statusCode, reply);
        auto now = chrono::steady_clock::now();
        if (answer.kind == WhoamiKind::Id) {
            confirmIdentity(answer.id);
            noteProtocol(reply);
            nextWhoami = now + whoamiWait(WhoamiKind::Id, 0);
            if (answer.id == old) { options.identity->trust(); return false; }
            options.identity->set(answer.id);
            if (onIdentity) onIdentity(answer.id);
            if (old.empty()) {
                logNotice("anchorbolt") << "pushing to fleet server " << urlForDisplay(options.serverUrl)
                    << " as '" << answer.id << "'"
                    << (options.denyUpdate ? " (remote update DENIED)" : "")
                    << (options.denyReboot ? " (remote reboot DENIED)" : "");
                if (whoamiWaiting.everWaited()) {
                    auto seconds = chrono::duration_cast<chrono::seconds>(now - identityStarted).count();
                    string elapsed = seconds < 60 ? to_string(seconds) + " s" : to_string(seconds / 60) + " min";
                    string line = "the fleet server knows this app as '" + answer.id +
                        "' (after " + elapsed + "); sending what was kept";
                    logNotice("anchorbolt") << line;
                    eventLog(line, false);
                }
            } else {
                string line = "the fleet server knows this token as '" + answer.id + "', not '" +
                    old + "'; going on as '" + answer.id + "'";
                logNotice("anchorbolt") << line;
                eventLog(line, false);
            }
            retryAt = {};
            appShip.retryNow();
            supShip.retryNow();
            return true;
        }
        if (old.empty()) {
            auto step = whoamiWaiting.next(answer.kind, now);
            if (step.say) {
                string line = "no app id from the fleet server yet: " + answer.text +
                    (answer.kind == WhoamiKind::Refused ? "; the app runs; records and logs " +
                     string(older.options.current.empty() ? "are kept in memory" : "are kept in this token's log folder") +
                     " and go out when the server accepts this token" :
                     "; the app runs, records and logs are kept here, asking again");
                logWarning("anchorbolt") << line;
                eventLog(line, false);
            }
            nextWhoami = now + step.wait;
        } else nextWhoami = now + whoamiWait(WhoamiKind::Refused, 0);
        return false;
    }

    void run() {
        unique_lock<mutex> lock(mu);
        auto idleRetry = chrono::steady_clock::now() + chrono::seconds(kIdleRetrySec);
        for (;;) {
            if (stopping) break;
            if (senderPass) senderPass();
            auto now = chrono::steady_clock::now();
            if (now - lastCapCheck >= chrono::seconds(60)) {
                lastCapCheck = now;
                lock.unlock();
                spool.enforceCap(done);
                maybeSave();
                lock.lock();
                continue;
            }
            if (pruneDays > 0) { step(lock); continue; }
            lock.unlock();
            openOlder();
            logTurn();
            lock.lock();
            if (stopping) break;
            bool unknown = options.identity->id().empty();
            bool doubt = options.identity->inDoubt();
            bool needIdentity = unknown || doubt;
            if (needIdentity && now >= nextWhoami) {
                lock.unlock();
                bool changed = askIdentity();
                lock.lock();
                if (changed) { recordsDue = true; logsDue = true; }
                continue;
            }
            if (unknown) {
                cv.wait_until(lock, min(nextWhoami, lastCapCheck + chrono::seconds(60)),
                              [&] { return stopping || pruneDays > 0; });
            } else if (hasWork()) {
                step(lock);
                idleRetry = chrono::steady_clock::now() + chrono::seconds(kIdleRetrySec);
            } else {
                auto wake = now + chrono::seconds(1); // Notice control/live refusals too.
                if (doubt) wake = min(wake, nextWhoami);
                wake = min(wake, idleRetry);
                if (olderTurn && logUntil != chrono::steady_clock::time_point{}) wake = min(wake, logUntil);
                if (!cv.wait_until(lock, wake, [&] { return stopping || hasWork(); }) &&
                    chrono::steady_clock::now() >= idleRetry) {
                    lock.unlock();
                    bool unsent = unsentRecords();
                    lock.lock();
                    // One cycle as the loop would start it: a request that fails
                    // ends it, and the waits after a refusal (retryAt) hold.
                    if (unsent) recordsDue = true;
                    logsDue = true;   // nothing new in the files: no request
                }
            }
        }
        drain(lock);
        lock.unlock();
        oldShips.clear();
        older.clear();
        lock.lock();
        cursorSnap = cursorJson();
        lock.unlock();
        saveCursor(false);
        lock.lock();
        finished = true;
        cv.notify_all();
    }

    // The sender's own thread only: the ranges are its own.
    bool unsentRecords() const { return done.contiguous() < spool.lastSeq(); }

    bool hasWork() const {
        return recordsDue || recActive || pruneDays > 0 ||
               logsDue || logsPending();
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
            nudgeLogs();
        }
        lock.unlock();
        for (auto& f : older.folders) if (f->spool == questionSpool && (askedOlder || currentAccepted)) {
            for (auto [a, b] : olderHeld.r) f->held.add(a, b);
            if (!askedOlder && !exchange(questionSaid, true)) {
                string line = "[records] the fleet server did not say how far it is with the records in " + f->path.string() + "; a few of them can be stored twice";
                logNotice("anchorbolt") << line; eventLog(line, false);
            }
        }
        if (olderReady && (askedOlder || currentAccepted || questionSpool.empty()) && !options.identity->inDoubt() && identityConfirmed && older.takeOne(spool, options.spoolKeepDays)) {
            recActive = true;
            backlogBudget = max(backlogBudget, 1);
        }
        older.releaseFinished();
        if (!recordStep(false)) {
            recActive = false;
            if (logsPending()) shipLogStep();
        }
        maybeSave();
        lock.lock();
    }

    static int64_t steadyMs() {
        return chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now().time_since_epoch()).count();
    }

    void oversizeEvent(const optional<OversizeImages::Event>& event) {
        if (!event) return;
        spool.add("event", Json{{"event", event->kind}, {"text", event->text}});
        {
            lock_guard<mutex> lock(mu);
            cursorSnap = cursorJson();
        }
        saveCursor(false);
    }

    void giveUpImage(uint64_t seq, int64_t now) {
        auto& h = oversize.held.at(seq);
        if (!spool.giveUp(h.rec)) {
            h.notBefore = now + oversize.waitMs();
            if (!h.failed) {
                h.failed = true;
                string msg = "[records] could not keep undelivered image " + to_string(seq) + "; retrying later";
                logWarning("anchorbolt") << msg;
                eventLog(msg);
            }
            return;
        }
        string msg = "[records] gave up sending record " + to_string(seq) + " (" + h.rec.kind +
            " '" + h.rec.name + "', " + OversizeImages::sizeText(h.rec.bytes) +
            "): refused as too large for " + to_string((now - h.firstMs) / 60000) + " minutes";
        string file = spool.undeliveredFile(h.rec);
        if (!file.empty()) msg += "; kept as " + file;
        logWarning("anchorbolt") << msg;
        eventLog(msg);
        oversizeEvent(oversize.gaveUp(seq, (int64_t)maxAccepted, unixMs(), !spool.undeliveredDir().empty()));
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
        auto dropped = oversize.prune(done, spool.from());
        oversizeEvent(oversize.dropped(dropped.count, dropped.size, (int64_t)maxAccepted, unixMs()));
        oversizeEvent(oversize.message(unixMs(), !spool.undeliveredDir().empty()));
        // Records refused alone as too large wait out their own retry
        // time (held); the others go on.
        records::RangeSet skip = done;
        for (const auto& [seq, h] : oversize.held) { (void)h; skip.add(seq); }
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
            if (done.contains(it->first) || it->first < spool.from()) { it = suspects.erase(it); continue; }
            if (oversize.filter(it->second, steadyMs())) { skip.add(it->first); it = suspects.erase(it); continue; }
            skip.add(it->first);
            ++it;
        }
        auto pick = [&](bool live) {
            for (;;) {
                auto picked = live ? spool.live(skip, liveCap) : spool.backlog(skip, backlogCap);
                if (picked.empty()) return picked;
                const uint64_t from = spool.from();
                picked.erase(remove_if(picked.begin(), picked.end(), [&](const SpoolRec& rec) {
                    if (rec.seq >= from && !oversize.filter(rec, steadyMs())) return false;
                    skip.add(rec.seq);
                    return true;
                }), picked.end());
                updateCovered();
                if (!picked.empty()) return picked;
            }
        };
        bool takeLive = order.takeLive();
        if (takeLive && !suspects.empty() && maxAccepted > 0) {
            SpoolRec rec = suspects.begin()->second;
            suspects.erase(suspects.begin());
            return sendBatch({rec}, liveCap);
        }
        vector<SpoolRec> batch = takeLive ? pick(true) : vector<SpoolRec>{};
        bool isLive = !batch.empty();
        bool lastTry = false;
        if (!isLive) {
            if (liveOnly || backlogBudget <= 0) return false;
            batch = pick(false);
            auto seq = oversize.probe(steadyMs());
            auto turn = order.next(liveOnly, backlogBudget, logsPending(),
                                   !batch.empty() || !suspects.empty(), seq.has_value());
            if (turn == RecordOrder::None) return false;
            if (turn == RecordOrder::Logs) { shipLogStep(); return true; }
            if (turn == RecordOrder::Image) {
                lastTry = oversize.lastTry(steadyMs()) == seq;
                batch = {oversize.held.at(*seq).rec};
                oversize.retry(steadyMs(), lastTry);
            } else if (batch.empty()) {
                batch = {suspects.begin()->second};
                suspects.erase(suspects.begin());
            }
        }
        return sendBatch(batch, isLive ? liveCap : backlogCap, isLive, lastTry);
    }

    // A spooled record as it goes on the wire (Records.h): the header
    // fields the server reads in plaintext, and the body by kind.
    OutRec outRec(const SpoolRec& rec) {
        Json line = jsafe::parse(rec.line, jsafe::kMaxStoredNesting);
        Json h = {{"seq", rec.seq}, {"at", rec.at}, {"kind", rec.kind}};
        OutRec o;
        const Json data = line.is_object() && line.contains("data") ? line["data"] : Json();
        if (BatchPacker::isImage(rec)) {
            if (rec.kind == "image") h["name"] = rec.name;
            // A JPEG that is gone goes empty: the server refuses it,
            // which settles it.
            if (auto size = spool.omitted(rec)) {
                h["omitted"] = "too_large";
                h["size"] = *size;
            } else if (!spool.blob(rec.seq, o.body)) o.body.clear();
        } else if (rec.kind == "heartbeat") {
            const Json& venue = jsafe::object(data, "venue");
            Json refuses = refusedGroups(options);
            if (!refuses.empty()) h["refuses"] = refuses;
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

    bool sendBatch(const vector<SpoolRec>& batch, size_t& batchCap, bool live = false, bool lastTry = false) {
        if (!askedOlder && !currentAccepted && !questionSpool.empty() && !olderDisabled && !options.identity->inDoubt()) {
            auto r = push.records(questionSpool, 1, {}, {});
            if (r.status > 0 && logUntil == chrono::steady_clock::time_point{}) logUntil = chrono::steady_clock::now() + firstTurn;
            if ((r.kind == RecReply::Stored || r.kind == RecReply::Partial) && r.spool == questionSpool) {
                askedOlder = true;
                if (r.seq) olderHeld.add(1, r.seq);
                for (auto [a, b] : r.ahead.r) olderHeld.add(a, b);
            }
        }
        string id = spool.id();
        uint64_t from = spool.from();
        vector<OutRec> out;
        out.reserve(batch.size());
        for (auto& rec : batch) out.push_back(outRec(rec));
        uint64_t top = 0;
        for (auto& rec : batch) top = max(top, rec.seq);
        auto gone = spool.skipped(top);
        RecReply r = push.records(id, from, out, gone);
        if (r.status > 0 && logUntil == chrono::steady_clock::time_point{}) logUntil = chrono::steady_clock::now() + firstTurn;
        if (r.kind == RecReply::Rejected && r.status == 400 && !gone.r.empty()) {
            string text = r.text;
            gone.clear();
            r = push.records(id, from, out, gone);
            if (r.kind == RecReply::Stored || r.kind == RecReply::Partial) {
                spool.forgetSkipped();
                string msg = "[records] the fleet server rejected the skipped record numbers this venue declared (" +
                             text + "): accepted without them";
                logWarning("anchorbolt") << msg;
                eventLog(msg);
            }
        }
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
        case RecReply::Partial: {
            currentAccepted = true;
            noteServerTakesUs();
            if (!signs.recent()) store.severalSenders(false);
            store.acceptedId(r.usedId, PushKind::Records);
            batchCap = min(records::kMaxBatchRecords, batchCap * 2);   // back up after a 413
            maxAccepted = max(maxAccepted, r.sent);
            oversize.takenRequest((int64_t)r.sent);
            optional<OversizeImages::Event> imageEvent;
            if (r.spool && *r.spool == id && r.seq <= spool.lastSeq()) {
                for (const auto& rec : batch) {
                    bool covered = r.kind == RecReply::Stored || rec.seq <= r.seq || r.ahead.contains(rec.seq);
                    bool refused = find(r.refused.begin(), r.refused.end(), rec.seq) != r.refused.end();
                    if (covered && BatchPacker::isImage(rec) && !refused && !spool.omitted(rec)) {
                        auto event = oversize.takenImage(rec.seq, rec.bytes, steadyMs(), unixMs());
                        if (event) imageEvent = std::move(event);
                    }
                }
            }
            if (live && r.kind == RecReply::Partial) order.skipLive = true;
            applyServerView(r, id, from, gone, batch);
            oversizeEvent(imageEvent);
            updateCovered();
            return r.kind == RecReply::Stored;   // 507: the rest goes next cycle
        }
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
            // goes through; one record alone refused waits on its own.
            if (batch.size() > 1) {
                // One record that makes up over half the request (a big
                // image among heartbeats) goes alone next, the others go
                // on without it; else fewer records per request.
                auto bytes = [](const SpoolRec& rec) {
                    return BatchPacker::isImage(rec) ? max<int64_t>(0, rec.bytes) : (int64_t)rec.line.size();
                };
                auto big = max_element(batch.begin(), batch.end(), [&](const SpoolRec& a, const SpoolRec& b) {
                    return bytes(a) < bytes(b);
                });
                if ((size_t)bytes(*big) * 2 > r.sent &&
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
                // whole channel waits instead. Images have a shared probe;
                // other records have at most kMaxHeld separate waits.
                const SpoolRec& rec = batch.front();
                if (OversizeImages::tooLarge(rec, r.sent, maxAccepted)) {
                    if (!oversize.held.count(rec.seq)) {
                        string msg = "[records] server refused record " + to_string(rec.seq) + " (" + rec.kind +
                            (rec.name.empty() ? string() : " '" + rec.name + "'") + ", " + to_string(rec.bytes) +
                            " bytes) on its own as too large (HTTP 413: " + r.text +
                            "); it stays in the spool and is tried again later, the other records go on";
                        logWarning("anchorbolt") << msg;
                        eventLog(msg);
                    }
                    if (oversize.refuse(rec, steadyMs(), (int64_t)maxAccepted, lastTry))
                        giveUpImage(rec.seq, steadyMs());
                    batchCap = records::kMaxBatchRecords;
                    updateCovered();
                    return true;
                }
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

    // Follow restores; nearby forgettings keep this run's confirmations temporarily
    // so competing starts do not keep resending their whole spools.
    void applyServerView(const RecReply& r, const string& id, uint64_t from, const records::RangeSet& gone,
                         const vector<SpoolRec>& batch) {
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
            oversize.resetHeld();
            held.clear();   // seqs of the old identity
            suspects.clear();
            updateCovered();
            return;
        }
        // Only numbers made here count: kept ones would settle records made later.
        records::RangeSet view, sent;
        for (auto [a, b] : r.ahead.r) view.add(a, min(b, last));
        if (r.seq > 0) view.add(1, r.seq);
        for (const auto& rec : batch) sent.add(rec.seq);
        if (forgottenSpool(done, from, sent, view)) {
            // Release the old floor before a fresh sign makes the window recent again.
            if (!signs.recent()) spool.resumeAfterAck(0);
            if (signs.sign()) {
                store.severalSenders(true);
                appShip.otherStart();
                supShip.otherStart();
                if (!exchange(otherStartSaid, true)) {
                    string msg = "another start sends for this app with the same token: the fleet server follows only one of them at a time, so some of what they send can be stored twice or be missing there. Give every app a token of its own";
                    logWarning("anchorbolt") << msg;
                    eventLog(msg);
                    spool.add("event", {{"event", "note"}, {"text", msg}});
                }
            }
        }
        bool keep = signs.active();
        if (keep) {
            for (auto [a, b] : view.r) done.add(a, b);
            if (done.r.size() > kMaxKeptRanges) {
                signs = {signs.window, signs.mode};
                keep = false;
            }
        }
        if (!keep && r.seq < acked) {
            string msg = "[records] the fleet server holds records only up to " + to_string(r.seq) +
                         " (it had confirmed " + to_string(acked) + "); " +
                         (from <= r.seq + 1
                              ? "sending again from " + to_string(r.seq + 1)
                              : "this machine still has them from " + to_string(from) +
                                    " (" + to_string(from - r.seq - 1) + " are gone)");
            logWarning("anchorbolt") << msg;
            eventLog(msg);
        }
        size_t refused = 0;
        for (const auto& rec : batch)
            if (find(r.refused.begin(), r.refused.end(), rec.seq) != r.refused.end() && !spool.omitted(rec)) ++refused;
        if (refused) {
            eventLog("[records] the fleet server refused " + to_string(refused) +
                             " record(s) (see its log); not sent again");
        }
        if (!keep) done = std::move(view);
        acked = keep ? done.contiguous() : r.seq;
        // The floor outlives keep mode until the window is over: with the other
        // start still there, the next sign finds everything confirmed below it.
        if (keep) spool.resumeAfterAck(acked);
        else if (!signs.recent()) spool.resumeAfterAck(0);
        ackedSnap = acked;
        spool.settleSkipped(done, gone, r.kind == RecReply::Stored);
        spool.settle(acked);
        updateCovered();
    }

    // One log batch, alternating the two sources while both have work,
    // then the lazy cursor save.
    void shipLogStep() {
        logTurn();
        if (olderTurn && !oldShips.empty()) {
            auto& s = *oldShips.front();
            if (options.identity->inDoubt() || olderDisabled) { s.app.pause(); s.sup.pause(); return; }
            if (!s.announced) {
                appShip.wantReset(); supShip.wantReset();
                { lock_guard<mutex> lock(mu); cursorSnap = cursorJson(); }
                if (!saveCursor(false)) { s.app.pause(); s.sup.pause(); return; }
                if (!exchange(s.said, true)) {
                    string line = "[log] sending the older log lines in " + s.folder->path.string() + " first";
                    logNotice("anchorbolt") << line; eventLog(line, false);
                }
                s.announced = true;
            }
            bool appFirst = s.nextApp || !s.sup.pending();
            if (appFirst && s.app.pending()) s.app.shipOne(push, *s.folder->logs);
            else if (s.sup.pending()) s.sup.shipOne(push, *s.folder->logs);
            s.nextApp = !appFirst;
            s.save();
            if (s.app.drained() && s.sup.drained()) {
                string line = s.app.unreadable() || s.sup.unreadable() ?
                    "[log] some older log lines in " + s.folder->path.string() + " cannot be read; they stay there" :
                    "[log] the older log lines in " + s.folder->path.string() + " are sent";
                logNotice("anchorbolt") << line; eventLog(line, false);
                s.folder->unsentLogs = false;
                oldShips.pop_front();
                older.releaseFinished();
                nudgeLogs();
            }
            return;
        }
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
        bool saveNow = appShip.takeSaveNow();
        saveNow |= supShip.takeSaveNow();
        if (saveNow) {
            lastCursorSave = chrono::steady_clock::now();
            saveCursor(false);
        } else maybeSave();
    }

    // The lazy save of the log cursor and the spool's confirmed position.
    void maybeSave() {
        for (auto& s : oldShips) s->save();
        auto now = chrono::steady_clock::now();
        {
            lock_guard<mutex> lock(mu);
            cursorSnap = cursorJson();
        }
        bool changed;
        {
            lock_guard<mutex> slock(saveMu);
            changed = cursorSaved.needed(appShip.dirty() || supShip.dirty(), ackedSnap.load(), oversize.cursorJson());
        }
        if (changed && now - lastCursorSave >= chrono::seconds(60)) {
            lastCursorSave = now;
            saveCursor(false);
        }
    }

    // Exit: the live records (the final events) first, then one last
    // round of logs (the shutdown lines), each request bounded by what is
    // left of the budget. The backlog stays in the spool for next time.
    void drain(unique_lock<mutex>& lock) {
        if (options.identity->id().empty()) return;
        pruneDays = 0;
        logsDue = true;
        recordsDue = false;
        recActive = true;
        nudgeLogs();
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
            if (!logsPending()) break;
            shipLogStep();
        }
        lock.lock();
    }

    // Write the latest cursor snapshot and the spool's confirmed position.
    // `final` (the exiting loop thread, after an overrun drain) closes the
    // files to this thread for good.
    bool saveCursor(bool final) {
        lock_guard<mutex> slock(saveMu);
        if (cursorClosed) return false;
        if (final) cursorClosed = true;
        Json snap;
        {
            lock_guard<mutex> lock(mu);
            snap = cursorSnap;
        }
        uint64_t position = ackedSnap.load();
        bool spoolOk = spool.save(position);
        bool cursorOk = store.saveCursor(snap);
        Json state = snap.contains("oversize") ? snap["oversize"] : Json();
        cursorSaved.wrote(spoolOk, cursorOk, position, state);
        // A failed write remains due at the next save interval.
        if (!cursorOk) {
            if (!cursorSaveFailing) {
                cursorSaveFailing = true;
                logWarning("anchorbolt") << "could not save the push cursor to "
                                         << store.cursorLocation() << "; retrying later";
            }
            return false;
        }
        if (cursorSaveFailing) {
            cursorSaveFailing = false;
            logNotice("anchorbolt") << "push cursor saved again";
        }
        if (!final) {   // on this thread: the shippers are ours to touch
            appShip.clearDirty();
            supShip.clearDirty();
        }
        return true;
    }

    static constexpr int kMaxBacklogPerCycle = 50;
    static constexpr int kSlowRetrySec = 60;
    // Without a word from the supervision loop, which starts a cycle at every
    // poll: it waits for a reboot, or something holds it up.
    static constexpr int kIdleRetrySec = 10;

    VenueStore& store;
    const StartOptions options;  // shared identity and refusal settings
    const function<void(const string&)> onIdentity;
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
    CursorSaveState cursorSaved;

    // --- thread-safe on its own ---
    RecordStore& spool;
    atomic<uint64_t> ackedSnap{0}; // acked, for the saver
    atomic<uint64_t> coveredSnap{0};   // every seq up to this is held by the server or held back here

    // --- sender thread only ---
    chrono::steady_clock::time_point identityStarted = chrono::steady_clock::now();
    chrono::steady_clock::time_point nextWhoami{};
    WhoamiWaiting whoamiWaiting;
    ServerPush push;
    LogShipper appShip, supShip;
    function<void()> senderPass = detail::senderPassForTest;
    OlderFolders older;
    deque<unique_ptr<OlderShips>> oldShips;
    bool scannedOlder = false, scannedConfirmedOlder = false, identityConfirmed = false;
    bool olderDisabled = false, askedOlder = false, olderReady = false;
    string confirmedId, questionSpool;
    records::RangeSet olderHeld;
    bool currentAccepted = false, questionSaid = false, olderTurn = true, turnSaid = false;
    chrono::milliseconds firstTurn = detail::olderTurnForTest.count() ? detail::olderTurnForTest : chrono::minutes(10);
    chrono::milliseconds laterTurn = detail::olderTurnForTest.count() ? detail::olderTurnForTest : chrono::minutes(1);
    chrono::steady_clock::time_point logUntil{};
    bool nextApp = true;
    chrono::steady_clock::time_point lastCursorSave, lastCapCheck;
    bool recActive = false;        // records may have work this cycle
    int backlogBudget = 0;         // backlog requests left this cycle
    RecordOrder order;
    chrono::steady_clock::time_point retryAt{};   // no record request before this
    records::RangeSet done;        // confirmed seqs; kept across replies after repeated forgetting
    SignMode signs;
    bool otherStartSaid = false;   // one warning and note per run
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
    OversizeImages oversize;
    map<uint64_t, SpoolRec> suspects;   // to go alone next (see recordStep)
    static constexpr int kHeldRetrySec = 60;
    static constexpr int kHeldMaxSec = 3600;
    static constexpr size_t kMaxHeld = 64;

    // coveredSnap for deliverNow: every seq up to it is on the server or
    // held back here.
    void updateCovered() {
        records::RangeSet c = done;
        for (auto& [s, h] : held) { (void)h; c.add(s); }
        for (auto& [s, h] : oversize.held) { (void)h; c.add(s); }
        coveredSnap = c.contiguous();
    }
};

bool recordPositionSelftest(const fs::path& root) {
    SignClockForTest clock;
    bool ok = true;
    auto check = [&](const char* name, bool value) {
        if (!value) { cerr << "FAIL record-position: " << name << endl; ok = false; }
    };
    auto ranges = [](initializer_list<pair<uint64_t, uint64_t>> values) {
        records::RangeSet out;
        for (auto [a, b] : values) out.add(a, b);
        return out;
    };
    auto done = ranges({{1, 8}, {12, 16}});
    auto batch = ranges({{9, 11}});
    check("forgotten spool", forgottenSpool(done, 1, batch, batch));
    check("restored older copy", !forgottenSpool(done, 1, batch, ranges({{1, 3}, {9, 11}})));
    check("nothing confirmed", !forgottenSpool({}, 1, batch, batch));
    check("only this batch confirmed", !forgottenSpool(batch, 1, batch, {}));
    check("confirmations below request floor ignored", !forgottenSpool(done, 17, batch, {}));
    check("batch overlap excluded from old confirmations", forgottenSpool(done, 5, ranges({{5, 8}}), ranges({{1, 8}})));
    check("batch covers all eligible confirmations", !forgottenSpool(done, 5, ranges({{5, 8}, {12, 16}}), {}));
    check("ahead range still covers older confirmations", !forgottenSpool(done, 5, batch, ranges({{15, 20}})));
    check("disjoint ahead ranges mean forgotten", forgottenSpool(done, 5, batch, ranges({{9, 11}, {17, 20}})));
    check("only overlap with this batch does not count", forgottenSpool(done, 5, ranges({{12, 14}}), ranges({{12, 14}})));

    auto lastFolder = root / "last-log-folder.json";
    unique_ptr<VenueStore> store(newDiskStore(root, 3, 1048576, "record-position-test", lastFolder));
    struct RestoreStore {
        VenueStore* previous;
        ~RestoreStore() { g_store = previous; }
    } restore{exchange(g_store, store.get())};
    auto& spool = store->records();
    for (int i = 1; i <= 12; ++i) spool.add("event", {{"event", "test"}, {"text", to_string(i)}});
    StartOptions options;
    PushSender::Core core(options, *store);
    RecReply r;
    r.kind = RecReply::Stored;
    r.spool = spool.id();
    auto reply = [&](uint64_t seq, records::RangeSet ahead, initializer_list<uint64_t> sent) {
        vector<SpoolRec> records;
        for (auto s : sent) { SpoolRec rec; rec.seq = s; records.push_back(rec); }
        r.seq = seq;
        r.ahead = ahead;
        core.applyServerView(r, spool.id(), spool.from(), {}, records);
    };
    reply(4, ranges({{10, 10}}), {1, 2, 3, 4, 10});
    check("initial confirmations", core.acked == 4 && core.done.r == ranges({{1, 4}, {10, 10}}).r);
    store->acceptedId("position-app", PushKind::Logs);
    store->acceptedId("position-app", PushKind::Records);
    fileutil::writeAtomic(lastFolder, "{}");
    reply(0, ranges({{5, 5}}), {5});
    store->acceptedId("position-app", PushKind::Logs);
    store->acceptedId("position-app", PushKind::Records);
    auto lastIds = [&] {
        string data;
        fileutil::readSecretFile(lastFolder, 4096, data);
        return jsafe::parse(data);
    };
    core.push.recordsForTest = [&] {
        RecReply accepted;
        accepted.kind = RecReply::Stored;
        accepted.status = 200;
        accepted.usedId = "position-app";
        accepted.spool = spool.id();
        accepted.seq = core.acked;
        accepted.ahead = core.done;
        return accepted;
    };
    auto accept = [&](PushKind kind) {
        if (kind == PushKind::Records) check("record acceptance through sender", core.sendBatch({}, core.liveCap));
        else store->acceptedId("position-app", kind);
    };
    check("acceptances reread both last-folder kinds after record sign", lastIds() ==
          Json{{"logs", spool.id()}, {"records", spool.id()}});
    check("first forgetting leaves log reset modes off", !core.appShip.resetMode() && !core.supShip.resetMode());
    check("records beyond the confirmed ones are unsent", core.unsentRecords());
    check("first forgetting follows server", core.signs.last && !core.signs.active() && core.acked == 0 &&
          core.done.r == ranges({{5, 5}}).r && spool.from() == 1 && spool.lastSeq() == 12);
    reply(5, ranges({{10, 10}}), {1, 2, 3, 4, 10});
    clock.pass(chrono::milliseconds(1));
    reply(0, ranges({{6, 6}}), {6});
    check("second forgetting enables both log reset modes", core.appShip.resetMode() && core.supShip.resetMode());
    check("second forgetting keeps done and contiguous ack", core.signs.active() && core.acked == 6 &&
          core.ackedSnap == 6 && core.done.r == ranges({{1, 6}, {10, 10}}).r);
    check("floor uses current ack instead of saved ack", spool.savedAcked() == 0 && spool.from() == 7);
    const Json several = {{"logs", kSeveralSenders}, {"records", kSeveralSenders}};
    for (auto kind : {PushKind::Logs, PushKind::Records}) {
        fileutil::writeAtomic(lastFolder, Json{{"logs", spool.id()}, {"records", spool.id()}}.dump());
        accept(kind);
        check("either acceptance after second sign names neither sender", lastIds() == several);
        auto lastTime = fs::last_write_time(lastFolder) - chrono::seconds(10);
        fs::last_write_time(lastFolder, lastTime);
        accept(kind);
        check("several senders not rewritten on another acceptance", fs::last_write_time(lastFolder) == lastTime);
        fileutil::writeAtomic(lastFolder, Json{{"logs", "0123456789abcdef"}, {"records", "0123456789abcdef"}}.dump());
        accept(kind);
        check("either acceptance restores several after another sender writes", lastIds() == several);
    }
    clock.pass(core.signs.mode);
    check("log reset modes outlast keep mode", !core.signs.active() &&
          core.appShip.resetMode() && core.supShip.resetMode());
    clock.pass(chrono::milliseconds(1));
    check("log reset modes stay on until the next record sign", !core.signs.active() && core.signs.recent() &&
          core.appShip.resetMode() && core.supShip.resetMode());
    accept(PushKind::Records);
    check("last folder still names neither sender after keep mode ends", lastIds() == several);
    reply(0, ranges({{7, 7}}), {7});
    check("next record sign renews both log reset modes without a gap",
          core.appShip.resetMode() && core.supShip.resetMode());
    check("third forgetting just after mode ends keeps confirmations immediately", core.signs.active() &&
          core.acked == 7 && core.done.r == ranges({{1, 7}, {10, 10}}).r && spool.from() == 8);
    auto afterThird = spool.backlog(core.done, 100);
    check("third forgetting offers no confirmed record again", afterThird.size() == 5 && afterThird.front().seq == 8);
    r.kind = RecReply::Partial;
    reply(3, ranges({{8, 8}}), {8, 9});
    check("later replies never shrink done or ack", core.acked == 8 && spool.from() == 9 &&
          core.done.r == ranges({{1, 8}, {10, 10}}).r);
    reply(0, ranges({{9, 9}}), {9});
    check("contiguous ack absorbs ahead range", core.acked == 10 && spool.from() == 11);
    auto remaining = spool.backlog(core.done, 100);
    check("confirmed records are not selected again", remaining.size() == 3 && remaining[0].seq == 11);
    const string warning = "another start sends for this app with the same token: the fleet server follows only one of them at a time, so some of what they send can be stored twice or be missing there. Give every app a token of its own";
    int notes = 0;
    for (const auto& rec : spool.backlog({}, 100)) {
        Json data = jsafe::object(jsafe::parse(rec.line), "data");
        if (jsafe::str(data, "event") == "note") {
            ++notes;
            check("note uses exact path-free text", jsafe::str(data, "text") == warning);
        }
    }
    check("exactly one note per run", notes == 1 && spool.lastSeq() == 13);
    int64_t at = 0;
    string events = store->readLog(store->activeLog("anchorbolt-"), at, 65536);
    auto first = events.find(warning);
    check("exactly one supervisor warning", first != string::npos && events.find(warning, first + 1) == string::npos);
    check("save current ack", spool.save(core.acked));
    PushSender::Core restarted(options, *store);
    check("new run starts with saved ack and fresh signs", restarted.acked == 10 && !restarted.signs.last && !restarted.signs.active());
    clock.pass(core.signs.mode);
    check("renewed log reset modes outlast keep mode and the original log deadline", !core.signs.active() &&
          core.appShip.resetMode() && core.supShip.resetMode());
    reply(10, {}, {});
    check("expired keep mode follows the server; the floor stays while signs are recent", !core.signs.active() &&
          core.acked == 10 && core.done.r == ranges({{1, 10}}).r && spool.from() == 11);
    clock.pass(core.signs.window - core.signs.mode - chrono::milliseconds(1));
    check("renewed log reset modes last a whole window", core.appShip.resetMode() && core.supShip.resetMode());
    clock.pass(chrono::milliseconds(1));
    check("both log reset modes end at the renewed window deadline", !core.appShip.resetMode() && !core.supShip.resetMode());
    clock.pass(core.signs.window + chrono::milliseconds(1));
    accept(PushKind::Records);
    check("records acceptance after sign window names this spool", lastIds() ==
          Json{{"logs", kSeveralSenders}, {"records", spool.id()}});
    reply(10, {}, {});
    check("floor is gone once the window is over", spool.from() == 1);
    reply(0, ranges({{11, 11}}), {11});
    remaining = spool.backlog(core.done, 100);
    check("forgetting outside window sends everything still here again", !core.signs.active() && core.acked == 0 &&
          !remaining.empty() && remaining.front().seq == 1 && !core.appShip.resetMode() && !core.supShip.resetMode());
    clock.pass(core.signs.window + chrono::milliseconds(1));
    reply(0, ranges({{12, 12}}), {12});
    check("two isolated forgettings never enable keep mode", !core.signs.active() &&
          core.acked == 0 && core.done.r == ranges({{12, 12}}).r);

    reply(4, ranges({{5, 1000000}}), {4});
    check("ahead crossing last sequence is clipped before following", core.acked == 4 &&
          core.done.r == ranges({{1, spool.lastSeq()}}).r);
    core.signs.sign(true);
    reply(4, ranges({{5, 1000000}}), {4});
    uint64_t last = spool.lastSeq();
    check("keep ack absorbs clipped ahead only through last sequence", core.acked == last && core.ackedSnap == last);
    check("everything confirmed leaves nothing unsent", !core.unsentRecords());
    spool.add("event", {{"text", "made after the oversized view"}});
    remaining = spool.backlog(core.done, 100);
    check("later record is still offered by backlog", remaining.size() == 1 && remaining.front().seq == last + 1);
    string id = spool.id();
    reply(last + 2, {}, {});
    check("a position above the last record still means a new identity", spool.id() != id && core.acked == 0 && core.done.r.empty());
    r.spool = spool.id();

    for (int i = 0; i < 2002; ++i) spool.add("event", {{"text", "range limit"}});
    core.done.clear();
    for (uint64_t seq = 2; seq <= 2000; seq += 2) core.done.add(seq);
    core.signs.sign(true);
    reply(0, ranges({{2, 2}}), {});
    check("keep mode allows 1000 ranges", core.signs.active() && core.done.r.size() == kMaxKeptRanges);
    reply(0, ranges({{2, 2}, {2002, 2002}}), {});
    check("more than 1000 kept ranges follows server again", !core.signs.active() && core.acked == 0 &&
          core.done.r == ranges({{2, 2}, {2002, 2002}}).r && spool.from() == 1);
    spool.closeClean();

    for (const string change : {"sleep", "backwards", "both"}) {
        SignClockForTest clock;
        auto folder = root / change;
        unique_ptr<VenueStore> store(newDiskStore(folder, 3, 1048576, "clock-" + change,
                                                folder / "last-log-folder.json"));
        RestoreStore restore{exchange(g_store, store.get())};
        auto& spool = store->records();
        for (int i = 1; i <= 12; ++i) spool.add("event", {{"text", to_string(i)}});
        PushSender::Core core(options, *store);
        auto reply = [&](uint64_t seq, records::RangeSet ahead) {
            RecReply r;
            r.kind = RecReply::Stored;
            r.spool = spool.id();
            r.seq = seq;
            r.ahead = ahead;
            core.applyServerView(r, spool.id(), spool.from(), {}, {});
        };
        reply(4, ranges({{10, 10}}));
        reply(0, ranges({{5, 5}}));
        reply(5, ranges({{10, 10}}));
        clock.pass(chrono::seconds(1));
        reply(0, ranges({{6, 6}}));
        check("clock test starts with keep mode and a resend floor",
              core.signs.active() && core.acked == 6 && spool.from() == 7);
        if (change == "sleep") clock.sleep(chrono::minutes(10));
        else if (change == "backwards") clock.step(-chrono::hours(1));
        else clock.pass(chrono::minutes(10));
        check("clock change ends keep and both log reset modes", !core.signs.active() &&
              !core.appShip.resetMode() && !core.supShip.resetMode());
        reply(0, {});
        auto offered = spool.backlog(core.done, 100);
        bool all = offered.size() == spool.lastSeq();
        for (size_t i = 0; i < offered.size(); ++i) all = all && offered[i].seq == i + 1;
        check("empty server after clock change releases floor and offers every retained record",
              !core.signs.active() && core.acked == 0 && core.ackedSnap == 0 &&
              core.done.r.empty() && spool.from() == 1 && all);
        spool.closeClean();
    }
    return ok;
}

PushSender::PushSender(const StartOptions& opt, VenueStore& store, function<void(const string&)> onIdentity, OlderFoldersOptions older)
    : core_(make_shared<Core>(opt, store, std::move(onIdentity), std::move(older))) {
    thread_ = thread([c = core_]() { c->run(); });
}

void PushSender::heartbeat(Json hb) {
    core_->spool.add("heartbeat", std::move(hb));
    core_->post([](Core& c) { c.recordsDue = true; });
}

void PushSender::image(const string& name, const vector<unsigned char>& jpg) {
    if (jpg.size() > kMaxImageBytes) {   // the server would refuse it
        logWarning("anchorbolt") << (name.empty() ? string("thumbnail") : "image '" + name + "'")
                                 << " not sent: " << jpg.size() << " bytes is over the "
                                 << kMaxImageBytes << " byte limit";
        return;
    }
    core_->spool.addImage(name.empty() ? "thumb" : "image", name, jpg);
    core_->post([](Core& c) { c.recordsDue = true; });
}

void PushSender::alert(const string& event, const string& text, const string& origin, int64_t atMs) {
    Json data = {{"event", event}, {"text", text}};
    if (!origin.empty()) data["origin"] = origin;
    core_->spool.add("event", std::move(data), atMs);
    core_->post([](Core& c) { c.recordsDue = true; });
}

void PushSender::remoteDesktop(Json report) {
    core_->spool.add("remote-desktop", std::move(report));
    core_->post([](Core& c) { c.recordsDue = true; });
}

void PushSender::shipLogs() {
    core_->post([](Core& c) { c.logsDue = true; });
}

void PushSender::prune(int keepDays) {
    core_->post([&](Core& c) { c.pruneDays = keepDays; });
}

void PushSender::deliverNow(int sec) {
    Core& c = *core_;
    c.spool.syncAll();
    if (c.options.identity->id().empty()) { c.spool.save(c.ackedSnap.load()); return; }
    uint64_t last = c.spool.lastSeq();
    c.post([](Core& k) { k.recordsDue = true; k.logsDue = true; });
    auto until = chrono::steady_clock::now() + chrono::seconds(sec);
    // Held records (too large for the server path) do not count: they
    // would only make the reboot wait the whole time.
    while (c.coveredSnap.load() < last && chrono::steady_clock::now() < until)
        this_thread::sleep_for(chrono::milliseconds(100));
    c.spool.save(c.ackedSnap.load());
}

bool PushSender::shutdown() {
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

} // namespace startimpl
