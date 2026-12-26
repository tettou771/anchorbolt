// anchorbolt start: the venue store backends (DiskStore, MemoryStore) and the spool.
#include "common/JsonSafe.h"
#include "VenueStore.h"

using namespace std;
using namespace tc;

namespace startimpl {

void storeEventLine(const string& msg) {
    if (g_store) g_store->eventLine(msg);
}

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
                    Json j = jsafe::parse(string_view(carry.data() + start, nl - start), jsafe::kMaxStoredNesting);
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
            uint64_t s = jsafe::u64(jsafe::parse(line, jsafe::kMaxStoredNesting), "seq");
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
            Json j = jsafe::parse(in);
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
        Json saved = jsafe::parse(in);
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

VenueStore* newMemoryStore(int64_t budgetBytes, int keepDays, bool retain, const string& boot) {
    return new MemoryStore(budgetBytes, keepDays, retain, boot);
}

VenueStore* newDiskStore(const fs::path& logDir, int spoolKeepDays, int64_t spoolMaxBytes, const string& initialId) {
    return new DiskStore(logDir, spoolKeepDays, spoolMaxBytes, initialId);
}

} // namespace startimpl

using namespace startimpl;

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
            return jsafe::parseOrThrow(in);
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
            if (value != "missing") j["reserved"] = jsafe::parseOrThrow(value);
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
                   jsafe::u64(jsafe::parseOrThrow(lines(paths.back()).at(0), jsafe::kMaxStoredNesting), "seq") == first);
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
            uint64_t second = jsafe::u64(jsafe::parseOrThrow(lines(paths.back()).at(0), jsafe::kMaxStoredNesting), "seq");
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
            j["acked"] = jsafe::parseOrThrow(value);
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
