// anchorbolt start: the venue store backends (DiskStore, MemoryStore) and the spool.
#include "common/JsonSafe.h"
#include "VenueStore.h"
#include "LogFolder.h"
#include "OlderFolders.h"

using namespace std;
using namespace tc;

namespace startimpl {

void storeEventLine(const string& msg, bool echo) {
    if (g_store) g_store->eventLine(msg, echo);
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
//                         plus the durably reserved sequence bound,
//                         skipped ranges and a clean-stop marker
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
    uint64_t lastSeq() const override {
        lock_guard<mutex> lock(mu_);
        uint64_t last = nextSeq_ - 1;
        for (auto it = segs_.rbegin(); it != segs_.rend() && it->pending; ++it) last = min(last, it->first - 1);
        return last;
    }
    // Flush every segment to disk before a reboot.
    void syncAll() override {
        lock_guard<mutex> lock(mu_);
        syncSegmentsLocked();
    }
    void closeClean() override {
        lock_guard<mutex> lock(mu_);
        if (nextSeq_ > kMaxSeq || !syncSegmentsLocked() || !fileutil::syncPath(dir_, true)) return;
        string data = metadataLocked(savedAcked_, nextSeq_, true);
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
        return fromLocked();
    }
    uint64_t savedAcked() const override { return savedAcked_; }
    void resumeAfterAck(uint64_t acked) override {
        lock_guard<mutex> lock(mu_);
        resumeFrom_ = acked + 1;
    }

    bool blob(uint64_t seq, string& out) override {
        ifstream in(blobPath(seq), ios::binary);
        if (!in) return false;
        out.assign(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
        return !out.empty();
    }

    string undeliveredDir() const override { return (dir_ / "undelivered").string(); }
    string undeliveredFile(const Rec& rec) const override {
        lock_guard<mutex> lock(mu_);
        auto it = undelivered_.find(undeliveredName(rec));
        return it == undelivered_.end() ? "" : (dir_ / "undelivered" / it->first).string();
    }
    optional<int64_t> omitted(const Rec& rec) override {
        lock_guard<mutex> lock(mu_);
        return omittedLocked(rec);
    }
    bool giveUp(const Rec& rec) override {
        lock_guard<mutex> lock(mu_);
        if (!BatchPacker::isImage(rec)) return false;
        if (omittedLocked(rec)) return true;
        error_code ec;
        const uint64_t seq = rec.seq;
        const auto src = blobPath(seq);
        if (!fs::is_regular_file(fs::symlink_status(src, ec))) return false;
        int64_t bytes = (int64_t)fs::file_size(src, ec);
        if (ec || bytes <= 0) return false;
        int64_t at = fileAt(src);
        string name = undeliveredName(rec);
        if (name.empty()) return false;
        const auto dir = dir_ / "undelivered";
        fs::create_directories(dir, ec);
        if (ec || !fileutil::syncPath(dir_, true)) return false;
        const auto dest = dir / name;
        fs::rename(src, dest, ec);
        if (ec) return false;
        bool keptSynced = fileutil::syncPath(dir, true);
        bool spoolSynced = fileutil::syncPath(dir_, true);
        if (!keptSynced || !spoolSynced) {
            fs::rename(dest, src, ec);
            if (!ec) {
                fileutil::syncPath(dir_, true);
                fileutil::syncPath(dir, true);
                return false;
            }
            // It stays there: kept and counted like the others.
        }
        undelivered_[name] = {bytes, at};
        for (auto& g : segs_) {
            auto it = find(g.blobs.begin(), g.blobs.end(), seq);
            if (it == g.blobs.end()) continue;
            g.blobs.erase(it);
            g.blobBytes -= bytes;
            break;
        }
        return true;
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
                Rec picked = r;
                if (BatchPacker::isImage(r)) {
                    error_code ec;
                    auto bytes = fs::file_size(blobPath(r.seq), ec);
                    picked.bytes = ec ? 0 : (int64_t)bytes;
                }
                if (!pack.take(picked)) break;
            }
        return std::move(pack.out);
    }

    // The oldest records the server does not hold yet, read from the
    // segments, as many as one request takes. An image whose JPEG is gone
    // goes with an empty body: the server refuses it, which settles it.
    vector<Rec> backlog(const records::RangeSet& done, size_t maxRecs) override {
        vector<pair<uint64_t, fs::path>> segs;
        uint64_t newestEnd;
        {
            lock_guard<mutex> lock(mu_);
            for (auto& g : segs_) if (!g.pending) segs.push_back({g.first, dir_ / g.name});
            newestEnd = nextSeq_;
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
                    if (seq == 0) continue;
                    uint64_t end = si + 1 < segs.size() ? segs[si + 1].first : newestEnd;
                    if (si + 1 == segs.size() && seq >= end) {
                        lock_guard<mutex> lock(mu_);
                        end = newestEnd = nextSeq_;
                    }
                    if (seq < segs[si].first || seq >= end) {
                        if (outsideReported_.insert(segs[si].first).second) {
                            string msg = "[records] " + segs[si].second.filename().string() +
                                         ": row(s) numbered outside their segment (first " +
                                         to_string(segs[si].first) + ") are not sent";
                            logWarning("anchorbolt") << msg;
                            eventLog(msg);
                        }
                        continue;
                    }
                    if (seq > kPlausibleSeq || done.contains(seq)) continue;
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

    records::RangeSet skipped(uint64_t top) const override {
        lock_guard<mutex> lock(mu_);
        records::RangeSet out;
        uint64_t from = fromLocked();
        for (auto [a, b] : skipped_.r) {
            a = max(a, from + 1);
            if (a > b || b >= top || skippedSettledLocked(a, b)) continue;
            out.add(a, b);
            if (out.r.size() == records::kMaxGoneRanges) break;
        }
        return out;
    }

    void settleSkipped(const records::RangeSet& done, const records::RangeSet& sent, bool full) override {
        lock_guard<mutex> lock(mu_);
        // Reconsider ignored declarations when the server's position moves back.
        for (auto [a, b] : skippedDone_.r) {
            if (done.countIn(a, b) != b - a + 1) { skippedGivenUp_.clear(); break; }
        }
        skippedDone_ = done;
        if (full) {
            for (auto [a, b] : sent.r)
                if (done.countIn(a, b) != b - a + 1) skippedGivenUp_.add(a, b);
        }
    }

    void forgetSkipped() override {
        lock_guard<mutex> lock(mu_);
        skipped_.clear();
        skippedDone_.clear();
        skippedGivenUp_.clear();
    }

    // The server holds every record up to `acked`: drop the segments (and
    // their images) that lie wholly below it.
    void settle(uint64_t acked) override {
        lock_guard<mutex> lock(mu_);
        while (segs_.size() > 1 && !segs_.front().pending && lastOf(0) <= acked) {
            bool pending = false;
            for (auto [a, b] : skipped_.r) {
                a = max(a, max(lastOf(0), fromLocked()) + 1);
                b = min(b, segs_[1].first - 1);
                if (a <= b && !skippedSettledLocked(a, b)) { pending = true; break; }
            }
            if (pending) break;
            dropFrontLocked();
        }
    }

    // The cap: drop the oldest segments while over --spool-max-mb or older
    // than --spool-keep, even if the server has not taken them yet (logged).
    void enforceCap(const records::RangeSet& done) override {
        const uint64_t acked = done.contiguous();
        string msg;
        vector<string> unreadable;
        string imagesDropped;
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
            for (auto& [name, f] : undelivered_) {
                f.at = msgtime::clampStoredAt(f.at, now);
                total += f.bytes;
            }
            int64_t cutoff = keepDays_ > 0 ? now - (int64_t)keepDays_ * 86400000 : INT64_MIN;
            uint64_t lostFirst = 0, lostLast = 0, lost = 0;
            int64_t lostFromAt = 0, lostToAt = 0;
            size_t droppedImages = 0;
            vector<map<string, Undelivered>::iterator> files;
            for (auto it = undelivered_.begin(); it != undelivered_.end(); ++it) files.push_back(it);
            sort(files.begin(), files.end(), [](auto a, auto b) {
                return a->second.at < b->second.at || (a->second.at == b->second.at && a->first < b->first);
            });
            size_t nextFile = 0;
            int64_t imageFrom = 0, imageTo = 0;
            for (;;) {
                auto oldest = nextFile < files.size() ? files[nextFile] : undelivered_.end();
                bool over = maxBytes_ > 0 && total > maxBytes_;
                optional<size_t> taken;
                for (size_t i = 0; i < segs_.size(); ++i) {
                    auto& g = segs_[i];
                    if (!g.taken || (!over && g.lastAt >= cutoff)) continue;
                    if (!taken || g.lastAt < segs_[*taken].lastAt) taken = i;
                }
                // A young taken front must not hide expired segments made here.
                if (!taken && !over && !segs_.empty() && segs_.front().taken)
                    for (size_t i = 1; i + 1 < segs_.size(); ++i)
                        if (segs_[i].lastAt < cutoff) { taken = i; break; }
                if (taken) {
                    size_t i = *taken;
                    const auto& g = segs_[i];
                    uint64_t last = lastOf(i), a = max(g.first, acked + 1);
                    if (last >= a) {
                        uint64_t n = last - a + 1 - done.countIn(a, last);
                        if (n) {
                            if (!lost) { lostFirst = a; lostFromAt = g.firstAt; }
                            lost += n; lostLast = last; lostToAt = g.lastAt;
                        }
                    }
                    total -= g.bytes + g.blobBytes;
                    // Close the preceding segment before removing a middle range.
                    if (i && !segs_[i - 1].last) segs_[i - 1].last = g.first - 1;
                    skipped_.add(g.first, last);
                    saveLocked(savedAcked_);
                    error_code ec;
                    fs::remove(dir_ / g.name, ec);
                    fs::remove(dir_ / ("take-" + g.name + ".json"), ec);
                    for (auto seq : g.blobs) fs::remove(blobPath(seq), ec);
                    fileutil::syncPath(dir_, true);
                    segs_.erase(segs_.begin() + i);
                    cursorSeq_ = cursorFirst_ = 0;
                    continue;
                }
                bool segment = segs_.size() > 1;
                bool image = oldest != undelivered_.end();
                bool oldSegment = segment && segs_.front().lastAt < cutoff;
                bool oldImage = image && oldest->second.at < cutoff;
                if (!over && !oldSegment && !oldImage) break;
                if (image && (over || oldImage)) {
                    error_code ec;
                    ++nextFile;
                    fs::remove(dir_ / "undelivered" / oldest->first, ec);
                    total -= oldest->second.bytes;
                    if (ec) continue;   // exclude undeletable bytes from this pass
                    if (!droppedImages) imageFrom = oldest->second.at;
                    imageTo = oldest->second.at;
                    ++droppedImages;
                    undelivered_.erase(oldest);
                    continue;
                }
                if (!segment || (!over && !oldSegment)) break;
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
            if (droppedImages)
                imagesDropped = "[records] spool over its cap: dropped " + to_string(droppedImages) +
                    " undelivered images (" + stampMs(imageFrom) + " to " + stampMs(imageTo) + ")";
            if (lost) {
                msg = "[records] spool over its cap (" + to_string(keepDays_) + " days / " +
                      to_string(maxBytes_ / 1048576) + " MB): dropped " + to_string(lost) +
                      " records the fleet server has not taken (seq " + to_string(lostFirst) + ".." +
                      to_string(lostLast) + ", " + stampMs(lostFromAt) + " to " + stampMs(lostToAt) + ")";
            }
        }
        if (!imagesDropped.empty()) {
            logWarning("anchorbolt") << imagesDropped;
            eventLog(imagesDropped);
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
        skippedDone_.clear();
        skippedGivenUp_.clear();
        saveLocked(savedAcked_);
    }

    // Persist the server's confirmed position (lazily, with the log cursor).
    bool save(uint64_t acked) override {
        lock_guard<mutex> lock(mu_);
        return saveLocked(acked);
    }

    bool supportsTakeover() const override { return true; }
    bool takingFrom(const string& spool) const override {
        lock_guard<mutex> lock(mu_);
        return any_of(segs_.begin(), segs_.end(), [&](const Seg& s) {
            return s.pending && jsafe::str(s.take, "spool") == spool;
        });
    }
    int64_t takeRoom() const override {
        lock_guard<mutex> lock(mu_);
        return takeRoomLocked();
    }
    bool recoverTaken(const fs::path& folder, const string& spool, size_t* recovered = nullptr) override {
        lock_guard<mutex> lock(mu_);
        for (auto& g : segs_) if (g.pending && jsafe::str(g.take, "spool") == spool) {
            if (!finishTakeLocked(g, folder)) return false;
            if (recovered) *recovered += (size_t)(*g.last - g.first + 1);
        }
        return true;
    }
    void recoverAbsentTaken(const set<string>& found) override {
        lock_guard<mutex> lock(mu_);
        for (auto& g : segs_) if (g.pending && !found.count(jsafe::str(g.take, "spool")))
            finishTakeLocked(g, {});
    }
    bool takeSegment(const OlderSegment& s) override {
        lock_guard<mutex> lock(mu_);
        if (s.rows.empty() || takenSegmentBytes(s, nextSeq_) > takeRoomLocked() || nextSeq_ > kMaxSeq - s.rows.size() - kSeqBlock) return false;
        uint64_t first = nextSeq_, end = first + s.rows.size();
        // Reserve before writing: an interrupted import can never reuse numbers.
        if (!saveLocked(savedAcked_, max(reserved_, end + kSeqBlock))) return false;
        nextSeq_ = end;
        if (!segs_.empty() && !segs_.back().last) segs_.back().last = first - 1;
        Seg g;
        g.first = first; g.last = end - 1; g.name = segName(first);
        g.taken = g.pending = true;
        g.take = {{"file", s.file.filename().string()},
                  {"spool", s.spool}, {"images", s.images}, {"moves", Json::array()},
                  {"modified", (int64_t)s.modified.time_since_epoch().count()}, {"blobBytes", s.imageBytes}};
        string data = takenSegmentData(s, first);
        uint64_t seq = first;
        for (const auto& row : s.rows) {
            uint64_t old = jsafe::u64(row, "seq");
            string kind = jsafe::str(row, "kind");
            if (kind == "thumb" || kind == "image") {
                g.take["moves"].push_back(Json::array({old, seq}));
                g.blobs.push_back(seq);
                error_code ec;
                auto bytes = fs::file_size(s.file.parent_path() / ("img-" + to_string(old) + ".jpg"), ec);
                if (!ec) g.blobBytes += (int64_t)bytes;
            }
            ++seq;
        }
        auto journal = dir_ / ("take-" + g.name + ".json");
        auto unused = [&] {
            skipped_.add(first, end - 1);
            saveLocked(savedAcked_);
            return false;
        };
        if (!fileutil::writeDurable(journal, dumpSafe(g.take) + "\n")) return unused();
        if (!detail::takeStep(detail::TakeStep::Journal, s.file)) return false;
        bool wrote = fileutil::writeDurable(dir_ / g.name, data);
        error_code ec;
        if (!fs::exists(dir_ / g.name, ec)) return unused();
        g.bytes = (int64_t)data.size();
        fs::last_write_time(dir_ / g.name, s.modified, ec);
        g.firstAt = g.lastAt = fileAt(dir_ / g.name);
        segs_.push_back(std::move(g));
        cursorSeq_ = cursorFirst_ = 0;
        if (!wrote || ec || !detail::takeStep(detail::TakeStep::Written, s.file)) return false;
        return finishTakeLocked(segs_.back(), s.file.parent_path().parent_path());
    }

private:
    int64_t takeRoomLocked() const {
        if (maxBytes_ <= 0) return INT64_MAX;
        int64_t used = 0;
        for (auto& g : segs_) used += max<int64_t>(0, g.bytes) + g.blobBytes;
        for (auto& [name, f] : undelivered_) used += f.bytes;
        return max<int64_t>(0, maxBytes_ - used);
    }
    static constexpr int64_t kLiveWindowMs    = 10 * 60 * 1000;
    static constexpr int64_t kSegmentBytes    = 1024 * 1024;
    static constexpr int64_t kSegmentMs       = 3600 * 1000;
    static constexpr size_t  kReadChunk       = 256 * 1024;
    friend int ::cmdSpoolSelftest(const vector<string>&);
    static constexpr uint64_t kSeqBlock       = 1000;
    static constexpr size_t  kMaxSkipped      = 1024;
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
        bool taken = false, pending = false;
        Json take;
        bool syncDir = false;     // first successful append must sync the new entry
        string   name;
        int64_t  bytes = 0, blobBytes = 0;
        int64_t  firstAt = 0, lastAt = 0;   // spool intake time, not the event's original time
        vector<uint64_t> blobs;
    };

    bool finishTakeLocked(Seg& g, const fs::path& folder) {
        const auto oldDir = folder / "spool";
        const string oldName = jsafe::str(g.take, "file");
        if (!olderSegmentNumber(oldName)) return false;
        const auto oldFile = oldDir / oldName;
        error_code timeError;
        fs::last_write_time(dir_ / g.name, fs::file_time_type(fs::file_time_type::duration(jsafe::i64(g.take, "modified"))), timeError);
        if (timeError) return false;
        g.firstAt = g.lastAt = fileAt(dir_ / g.name);
        if (!fileutil::syncPath(dir_ / g.name)) return false;
        if (!folder.empty()) for (const auto& move : jsafe::array(g.take, "moves")) {
            if (!move.is_array() || move.size() != 2 || !move[0].is_number_unsigned() || !move[1].is_number_unsigned()) return false;
            uint64_t old = move[0].get<uint64_t>(), seq = move[1].get<uint64_t>();
            auto src = oldDir / ("img-" + to_string(old) + ".jpg"), dst = blobPath(seq);
            error_code ec;
            bool have = fs::is_regular_file(fs::symlink_status(dst, ec));
            if (!have) {
                ec.clear();
                auto status = fs::symlink_status(src, ec);
                if (status.type() == fs::file_type::not_found) continue;
                if (ec || !fs::is_regular_file(status)) return false;
                fs::rename(src, dst, ec);
                if (ec) {
                    if (ec != errc::cross_device_link) return false;
                    // Copies need a durable destination before removing their source.
                    ifstream in(src, ios::binary);
                    string bytes((istreambuf_iterator<char>(in)), {});
                    if (!in || in.bad() || !fileutil::writeDurable(dst, bytes)) return false;
                }
            }
            fs::remove(src, ec);
            if (ec) return false;
            if (!detail::takeStep(detail::TakeStep::ImageMoved, oldFile)) return false;
        }
        // Commit all renames together before removing the source segment.
        error_code ec;
        if (!fileutil::syncPath(dir_, true)) return false;
        if (!folder.empty()) {
            bool sourceExists = fs::exists(oldDir, ec);
            if (ec || (sourceExists && !fileutil::syncPath(oldDir, true))) return false;
            OlderSegment old;
            old.file = oldFile;
            for (const auto& n : jsafe::array(g.take, "images")) if (n.is_number_unsigned()) old.images.push_back(n.get<uint64_t>());
            if (!removeOlderSegment(old) || !detail::takeStep(detail::TakeStep::Removed, oldFile)) return false;
        }
        fs::remove(dir_ / ("take-" + g.name + ".json"), ec);
        if (ec || !fileutil::syncPath(dir_, true)) return false;
        g.pending = false;
        g.take = Json();
        g.blobBytes = 0;
        for (auto seq : g.blobs) {
            auto bytes = fs::file_size(blobPath(seq), ec);
            if (!ec) g.blobBytes += (int64_t)bytes;
        }
        cursorSeq_ = cursorFirst_ = 0;
        return true;
    }

    struct Undelivered { int64_t bytes = 0, at = 0; };
    map<string, Undelivered> undelivered_;

    static int64_t fileAt(const fs::path& path) {
        error_code ec;
        auto ft = fs::last_write_time(path, ec);
        const int64_t now = unixMs();
        if (ec) return now;
        int64_t at = chrono::duration_cast<chrono::milliseconds>(
            (ft - fs::file_time_type::clock::now() + chrono::system_clock::now()).time_since_epoch()).count();
        return msgtime::clampStoredAt(at, now);
    }
    static string undeliveredName(const Rec& r) {
        time_t sec = (time_t)(r.at / 1000);
        tm local{};
#ifdef _WIN32
        if (localtime_s(&local, &sec) != 0) return "";
#else
        if (!localtime_r(&sec, &local)) return "";
#endif
        char stamp[32]{};
        if (strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local) != 15) return "";
        string name = r.kind == "thumb" ? "thumb" : r.name;
        name = name.substr(0, 64);
        for (char& c : name)
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) c = '_';
        return string(stamp) + "-" + name + "-" + to_string(r.seq) + ".jpg";
    }
    optional<int64_t> omittedLocked(const Rec& rec) const {
        if (!BatchPacker::isImage(rec)) return nullopt;
        auto it = undelivered_.find(undeliveredName(rec));
        if (it == undelivered_.end()) return nullopt;
        error_code ec;
        auto status = fs::symlink_status(blobPath(rec.seq), ec);
        if (status.type() != fs::file_type::not_found) return nullopt;
        if (!fs::is_regular_file(fs::symlink_status(dir_ / "undelivered" / it->first, ec)) || ec) return nullopt;
        return it->second.bytes;
    }
    void readUndelivered() {
        error_code ec;
        for (const auto& e : fs::directory_iterator(dir_ / "undelivered", ec)) {
            const string n = e.path().filename().string();
            if (n.size() < 22 || n.size() > 104 || n[8] != '-' || n[15] != '-' ||
                n.substr(n.size() - 4) != ".jpg") continue;
            string date = n.substr(0, 8) + n.substr(9, 6);
            if (date.find_first_not_of("0123456789") != string::npos) continue;
            int year = stoi(n.substr(0, 4)), month = stoi(n.substr(4, 2)), day = stoi(n.substr(6, 2));
            const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
            bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
            if (!year || month < 1 || month > 12 || day < 1 ||
                day > days[month - 1] + (month == 2 && leap ? 1 : 0) ||
                stoi(n.substr(9, 2)) > 23 || stoi(n.substr(11, 2)) > 59 || stoi(n.substr(13, 2)) > 60) continue;
            auto dash = n.rfind('-', n.size() - 5);
            if (dash < 16 || dash - 16 > 64) continue;
            string name = n.substr(16, dash - 16), number = n.substr(dash + 1, n.size() - dash - 5);
            if (name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") != string::npos ||
                number.empty() || number.find_first_not_of("0123456789") != string::npos) continue;
            uint64_t seq;
            try { seq = stoull(number); } catch (...) { continue; }
            if (!seq || seq > kDiskSeq || number != to_string(seq)) continue;
            if (!fs::is_regular_file(e.symlink_status(ec)) || ec) continue;
            auto bytes = e.file_size(ec);
            if (ec || bytes > (uint64_t)INT64_MAX) continue;
            undelivered_[n] = {(int64_t)bytes, fileAt(e.path())};
        }
    }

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
        if (!segs_.empty() && !segs_.back().last && !segs_.back().taken && !segs_.back().unreadable && segs_.back().bytes < kSegmentBytes &&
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
            // Failed row numbers stay used even if the recovered tail is lost.
            // At most once per reserveRetry_, also when writes come and go.
            if (rowReservePending_ && (rowReserveAttemptAt_ == chrono::steady_clock::time_point{} ||
                                      now - rowReserveAttemptAt_ >= reserveRetry_)) {
                rowReserveAttemptAt_ = now;
                ++reserveAttempts_;
                if (saveLocked(savedAcked_, nextSeq_ + kSeqBlock)) {
                    rowReservePending_ = false;
                    reservationWritten();
                }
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
            rowReservePending_ = true;
            writeFailed(g.name);
            if (blob > 0) { g.blobBytes += blob; g.blobs.push_back(r.seq); }
        }
        // Sent live from memory either way (see live()).
        recent_.push_back(r);
    }

    uint64_t fromLocked() const { return max(resumeFrom_, segs_.empty() ? nextSeq_ : segs_.front().first); }

    bool skippedSettledLocked(uint64_t a, uint64_t b) const {
        return skippedDone_.countIn(a, b) == b - a + 1 ||
               skippedGivenUp_.countIn(a, b) == b - a + 1;
    }

    static void boundSkipped(records::RangeSet& ranges) {
        if (ranges.r.size() > kMaxSkipped)
            ranges.r.erase(ranges.r.begin(), ranges.r.end() - kMaxSkipped);
    }

    void dropFrontLocked() {
        const Seg& g = segs_.front();
        error_code ec;
        fs::remove(dir_ / g.name, ec);
        for (uint64_t b : g.blobs) fs::remove(blobPath(b), ec);
        segs_.erase(segs_.begin());
        uint64_t from = fromLocked();
        auto prune = [&](records::RangeSet& ranges) {
            ranges.r.erase(remove_if(ranges.r.begin(), ranges.r.end(),
                [&](const auto& r) { return r.second <= from; }), ranges.r.end());
        };
        prune(skipped_);
        prune(skippedGivenUp_);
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

    string metadataLocked(uint64_t acked, uint64_t bound, bool clean = false) const {
        Json j = {{"id", id_}, {"acked", acked}, {"reserved", bound}};
        if (!skipped_.r.empty()) j["skipped"] = skipped_.toJson();
        if (clean) j["clean"] = true;
        return dumpSafe(j) + "\n";
    }

    bool saveLocked(uint64_t acked, optional<uint64_t> reserve = nullopt) {
        uint64_t bound = max(reserve.value_or(reserved_), written_);
        string data = metadataLocked(acked, bound);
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
            auto row = jsafe::parse(line, jsafe::kMaxStoredNesting);
            uint64_t s = jsafe::u64(row, "seq");
            if (row.contains("takenFrom") && row["takenFrom"].is_array() && row["takenFrom"].size() == 2) g.taken = true;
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
        lock_guard<mutex> lock(mu_);
        error_code ec;
        fs::create_directories(dir_, ec);
        uint64_t acked = 0;
        bool upgrade = false, clean = false;
        Json metadata;
        if (ifstream in(dir_ / "spool.json"); in) {
            metadata = jsafe::parse(in);
            const Json& j = metadata;
            clean = jsafe::boolean(j, "clean");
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
            metadata = Json();
            clean = false;
            upgrade = false;   // a new identity can continue directly from its rows
        }
        savedAcked_ = acked;

        map<uint64_t, string> names;
        for (auto& e : fs::directory_iterator(dir_, ec)) {
            string n = e.path().filename().string();
            if (n.rfind("take-", 0) == 0 && n.size() > 10 && n.compare(n.size() - 5, 5, ".json") == 0) {
                string segment = n.substr(5, n.size() - 10);
                error_code missing;
                if (olderSegmentNumber(segment) && !fs::exists(dir_ / segment, missing) && !missing)
                    fs::remove(e.path(), missing);
            }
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
        optional<size_t> newestRows;
        for (size_t i = 0; i < segs_.size(); ++i) {
            Seg& g = segs_[i];
            bool newest = i + 1 == segs_.size();
            auto row = lastRowSeq(g, newest);
            g.take = readOlderJson(dir_ / ("take-" + g.name + ".json"));
            g.pending = g.take.is_object();
            g.taken |= g.pending;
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
            if (last > 0) {
                lastRow = max(lastRow, last);
                newestRows = i;
            }
            uint64_t end = last > 0 ? last : g.first - 1;
            if (g.taken || newest || end != segs_[i + 1].first - 1) g.last = end;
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
        for (const auto& entry : jsafe::array(metadata, "skipped")) {
            if (!entry.is_array() || entry.size() != 2 ||
                !entry[0].is_number_unsigned() || !entry[1].is_number_unsigned()) continue;
            uint64_t a = entry[0].get<uint64_t>(), b = entry[1].get<uint64_t>();
            if (a == 0 || a > b || b > kDiskSeq || b >= nextSeq_) continue;
            skipped_.add(a, b);
            boundSkipped(skipped_);
        }
        records::RangeSet storedSkipped = skipped_;
        if (!clean) {
            uint64_t a = max(lastRow + 1, reserved_ > kSeqBlock ? reserved_ - kSeqBlock : 1);
            uint64_t end = min(reserved_, nextSeq_);
            if (a < end) skipped_.add(a, end - 1);
        }
        records::RangeSet holes;
        bool readable = true;
        if (segs_.empty()) holes.add(1, nextSeq_ - 1);
        for (size_t i = 0; i < segs_.size(); ++i) {
            if (segs_[i].unreadable) { readable = false; break; }
            uint64_t end = i + 1 < segs_.size() ? segs_[i + 1].first : nextSeq_;
            if (lastOf(i) + 1 < end) holes.add(lastOf(i) + 1, end - 1);
        }
        records::RangeSet clipped;
        if (readable) {
            for (auto [a, b] : skipped_.r) {
                for (auto [lo, hi] : holes.r) {
                    if (lo > b) break;
                    if (hi < a) continue;
                    clipped.add(max(a, lo), min(b, hi));
                    boundSkipped(clipped);
                }
            }
        }
        for (size_t i = 0; i < segs_.size() && !clipped.r.empty(); ++i) {
            uint64_t last = lastOf(i);
            uint64_t end = i + 1 < segs_.size() ? segs_[i + 1].first : nextSeq_;
            bool check = newestRows && i == *newestRows &&
                         clipped.countIn(lastRow + 1, nextSeq_ - 1) > 0;
            if (i + 1 < segs_.size() && storedSkipped.countIn(last + 1, end - 1) > 0 &&
                clipped.countIn(last + 1, end - 1) > 0) check = true;
            if (!check) continue;
            // A last row below an earlier seq does not prove a gap. A file far
            // over the segment size is not one the writer made: not read.
            bool valid = segs_[i].bytes >= 0 && segs_[i].bytes <= kSegmentBytes * 4;
            ifstream in;
            if (valid) in.open(dir_ / segs_[i].name, ios::binary);
            for (string line; valid && getline(in, line);) {
                uint64_t seq = jsafe::u64(jsafe::parse(line, jsafe::kMaxStoredNesting), "seq");
                valid = seq <= last && (seq == 0 || seq >= segs_[i].first);
            }
            if (!valid || !in.eof() || in.bad()) clipped.clear();
        }
        skipped_ = std::move(clipped);
        if (!segs_.empty() && !segs_.back().taken && segs_.back().last == nextSeq_ - 1) segs_.back().last.reset();
        if (nextSeq_ > lastRow + 1) {
            string declared;
            if (skipped_.countIn(lastRow + 1, nextSeq_ - 1) == nextSeq_ - lastRow - 1)
                declared = " and declared to the fleet server";
            else {
                for (auto [a, b] : skipped_.r) {
                    a = max(a, lastRow + 1);
                    b = min(b, nextSeq_ - 1);
                    if (a <= b) declared += "; seqs " + to_string(a) + ".." + to_string(b) +
                                           " are declared to the fleet server";
                }
            }
            logNotice("anchorbolt") << "[records] spool continues at seq " << nextSeq_
                << "; seqs " << lastRow + 1 << ".." << nextSeq_ - 1
                << " were reserved before the restart and are skipped" << declared;
        }
        // nextSeq_ is at least the loaded bound, so this writes the new reservation and skipped ranges.
        if (nextSeq_ <= kMaxSeq - kSeqBlock) reserveLocked();
        readUndelivered();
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
        for (auto& g : segs_) if (g.pending) {
            g.blobs.clear();
            for (const auto& move : jsafe::array(g.take, "moves"))
                if (move.is_array() && move.size() == 2 && move[1].is_number_unsigned()) g.blobs.push_back(move[1].get<uint64_t>());
            g.blobBytes = jsafe::i64(g.take, "blobBytes");
        }
    }

    const fs::path dir_;
    const int keepDays_;
    int64_t maxBytes_;   // constant, except in spool-selftest

    // --- guarded by mu_ ---
    mutable mutex mu_;
    string id_;
    uint64_t nextSeq_ = 1;
    uint64_t resumeFrom_ = 0;
    uint64_t reserved_ = 0;     // durable bound; adds may pass it while writes fail
    uint64_t written_ = 0;      // highest bound attempted since open or clean stop
    records::RangeSet skipped_, skippedDone_, skippedGivenUp_;
    vector<Seg> segs_;
    deque<Rec> recent_;        // this session's records of the last kLiveWindowMs
    bool writeFailing_ = false;
    bool rowReservePending_ = false;
    bool dirSyncFailing_ = false;
    bool reserveFailing_ = false;
    bool limitReached_ = false;
    size_t reserveAttempts_ = 0;   // inspected by spool-selftest
    chrono::milliseconds reserveRetry_{10000};
    chrono::steady_clock::time_point reserveAttemptAt_{};
    chrono::steady_clock::time_point rowReserveAttemptAt_{};
    chrono::steady_clock::time_point lastSync_{};
    atomic<uint64_t> savedAcked_{0};

    // --- sender thread only (backlog scan position) ---
    uint64_t cursorFirst_ = 0, cursorSeq_ = 0;
    int64_t cursorOff_ = 0;
    set<uint64_t> outsideReported_;
};

// The default store: everything on disk in the log dir.
//   app-<day>.log / anchorbolt-<day>.log   the app's log (TRUSSC_LOG_FILE) and
//                                         the supervisor event log, daily
//   push-cursor.json                      how far the server holds the logs
//   spool/                                the record spool (RecordSpool)
// The log files are the offline spool of the log channel.
class DiskStore final : public VenueStore {
public:
    DiskStore(const fs::path& logDir, int spoolKeepDays, int64_t spoolMaxBytes, const string& initialId,
              const fs::path& lastLogFolder = {})
        : dir_(logDir), cursorPath_(logDir / "push-cursor.json"), lastLogFolder_(lastLogFolder),
          spoolKeepDays_(spoolKeepDays), spoolMaxBytes_(spoolMaxBytes), initialId_(initialId) {
        fs::create_directories(dir_);
        appActive_ = dayFile("app-");
    }

    string describe() const override { return "logs " + dir_.string(); }

    // The mutex keeps each line whole and in one file.
    void eventLine(const string& msg, bool) override {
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

    bool logsStartFresh() const override {
        error_code ec;
        return !fs::exists(cursorPath_, ec) && !ec && !readLogFolderMark(dir_).contains("id");
    }

    void acceptedId(const string& id, PushKind kind) override {
        if (idSaved_ != id && setLogFolderId(dir_, id)) idSaved_ = id;
        if (lastLogFolder_.empty()) return;
        if (lastSentStale_[(int)kind]) {
            readLastSent();
            lastSentStale_[(int)kind] = false;
        }
        const char* key = kind == PushKind::Logs ? "logs" : "records";
        const string self = records().id();
        if (jsafe::str(lastSent_, key) == self) return;
        Json now = lastSent_;
        now[key] = self;
        if (fileutil::writeAtomic(lastLogFolder_, dumpSafe(now) + "\n")) lastSent_ = std::move(now);
    }

    void forgetLastSent() override { lastSentStale_[0] = lastSentStale_[1] = true; }

    void preparePush(Json& saved) override {
        if (lastLogFolder_.empty()) return;
        // A folder is named by its spool's id: no path that JSON might not hold.
        const string self = records().id();
        readLastSent();
        lastSentStale_[0] = lastSentStale_[1] = false;
        auto logs = jsafe::str(lastSent_, "logs"), recs = jsafe::str(lastSent_, "records");
        if (!recs.empty() && recs != self) records().resumeAfterAck(records().savedAcked());
        if (!logs.empty() && logs != self) {
            bool confirmed = false;
            for (const char* source : {"app", "sup"}) {
                const auto& c = jsafe::object(saved, source);
                if (!jsafe::str(jsafe::object(c, "acked"), "file").empty()) {
                    saved[source]["reset"] = true;
                    confirmed = true;
                }
            }
            if (confirmed) saveCursor(saved);
        }
    }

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
        return fileutil::writeAtomic(cursorPath_, dumpSafe(cursor) + "\n");
    }
    string cursorLocation() const override { return cursorPath_.string(); }

    RecordStore& records() override {
        lock_guard<mutex> lock(mu_);
        if (!spool_) spool_ = make_unique<RecordSpool>(dir_, spoolKeepDays_, spoolMaxBytes_, initialId_);
        return *spool_;
    }

private:
    void readLastSent() {
        string data;
        lastSent_ = Json::object();
        if (fileutil::readSecretFile(lastLogFolder_, 4096, data) == fileutil::ReadResult::Ok)
            if (Json j = jsafe::parse(data); j.is_object()) lastSent_ = std::move(j);
    }

    static string dayFile(const string& prefix) {
        return prefix + localStamp("%Y-%m-%d") + ".log";
    }

    const fs::path dir_, cursorPath_, lastLogFolder_;
    string idSaved_;
    Json lastSent_ = Json::object();   // The token's last accepted log and record spool ids.
    // Re-read once per kind after a sign: another start can write between their first acceptances.
    bool lastSentStale_[2] = {};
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
    void eventLine(const string& msg, bool echo) override {
        string stamp = "[" + localStamp("%H:%M:%S") + "] ";
        if (echo && lastLogged() != "[anchorbolt] " + msg) {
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

    static bool sameImage(const SpoolRec& a, const SpoolRec& b) {
        return BatchPacker::isImage(a) && a.seq == b.seq && a.at == b.at && a.kind == b.kind && a.name == b.name;
    }
    string undeliveredDir() const override { return ""; }
    optional<int64_t> omitted(const SpoolRec& rec) override {
        lock_guard<mutex> lock(mu_);
        size_t i = indexOf(rec.seq);
        return i < recs_.size() && sameImage(recs_[i].r, rec) ? recs_[i].omitted : nullopt;
    }
    bool giveUp(const SpoolRec& rec) override {
        lock_guard<mutex> lock(mu_);
        size_t i = indexOf(rec.seq);
        if (i >= recs_.size() || !sameImage(recs_[i].r, rec)) return false;
        auto& m = recs_[i];
        if (m.omitted) return true;
        if (m.jpg.empty()) return false;
        m.omitted = m.r.bytes;
        auto before = m.jpg.capacity();
        string().swap(m.jpg);
        int64_t freed = (int64_t)before - (int64_t)m.jpg.capacity();
        m.cost -= freed;
        used_ -= freed;
        m.r.bytes = 0;
        return true;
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
    records::RangeSet skipped(uint64_t) const override { return {}; }
    void settleSkipped(const records::RangeSet&, const records::RangeSet&, bool) override {}
    void forgetSkipped() override {}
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
        optional<int64_t> omitted;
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

VenueStore* newDiskStore(const fs::path& logDir, int spoolKeepDays, int64_t spoolMaxBytes, const string& initialId,
                         const fs::path& lastLogFolder) {
    return new DiskStore(logDir, spoolKeepDays, spoolMaxBytes, initialId, lastLogFolder);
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
        {
            const fs::path dir = root / "undelivered";
            fs::path kept;
            string jpeg(1536 * 1024, 'j');
            uint64_t seq;
            SpoolRec rec;
            {
                RecordSpool spool(dir, 7, 0, "omitted");
                spool.add("heartbeat", Json::object());
                expect("giveUp rejects JSON", !spool.giveUp(spool.live({}, 500).front()));
                spool.addImage("image", "../bad/name!" + string(80, 'x'), vector<unsigned char>(jpeg.begin(), jpeg.end()));
                seq = spool.lastSeq();
                rec = spool.live({}, 500).back();
                const auto oldTime = fs::last_write_time(spool.blobPath(seq));
                expect("giveUp moves image", spool.giveUp(rec));
                kept = spool.undeliveredFile(rec);
                expect("giveUp size and file", spool.omitted(rec) == (int64_t)jpeg.size() &&
                    fs::file_size(kept) == jpeg.size() && !fs::exists(spool.blobPath(seq)));
                string got;
                ifstream in(kept, ios::binary);
                got.assign(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
                expect("giveUp preserves bytes and mtime", got == jpeg && fs::last_write_time(kept) == oldTime);
                auto name = kept.filename().string();
                expect("giveUp sanitizes and bounds name", name.substr(16, 12) == ".._bad_name_" &&
                    name.size() == 16 + 64 + 1 + to_string(seq).size() + 4);
                expect("giveUp detaches segment blob", spool.segs_.front().blobs.empty() && spool.segs_.front().blobBytes == 0);
                expect("giveUp idempotent", spool.giveUp(rec));
                auto live = spool.live({}, 500);
                expect("omitted image packs with zero bytes", live.size() == 2 && live.back().bytes == 0);
                spool.closeClean();
            }
            {
                RecordSpool spool(dir, 7, 0, "ignored");
                expect("reopen recognizes omitted record", spool.omitted(rec) == (int64_t)jpeg.size());
                auto back = spool.backlog({}, 500);
                expect("reopened omitted image has zero packing bytes", back.size() == 2 && back.back().bytes == 0);
                spool.segs_.back().firstAt = unixMs() - 3600001;
                spool.add("heartbeat", Json::object());
                expect("test rolled segment", spool.segs_.size() == 2);
                spool.settle(seq);
                expect("settled segment leaves undelivered file", spool.segs_.size() == 1 && fs::exists(kept) && spool.omitted(rec) == (int64_t)jpeg.size());
                spool.addImage("thumb", "", {'x'});
                uint64_t missing = spool.lastSeq();
                fs::remove(spool.blobPath(missing));
                auto missingRec = spool.live({}, 500).back();
                auto absent = missingRec; ++absent.seq;
                expect("giveUp rejects missing image", !spool.giveUp(missingRec) && !spool.giveUp(absent));
                spool.closeClean();
            }
            const vector<string> foreign = {"foreign.jpg", "20260101-120000-thumb-0.jpg",
                "20260101-120000-thumb-01.jpg", "20260101-120000-thumb-1152921504606846976.jpg",
                "20261301-120000-thumb-100.jpg", "20260101-250000-thumb-101.jpg"};
            for (const auto& name : foreign)
                fileutil::writeAtomic(dir / "spool" / "undelivered" / name, "foreign");
            {
                RecordSpool spool(dir, 7, 0, "ignored");
                expect("reopen retains detached file accounting", spool.undelivered_.size() == 1 &&
                    spool.undelivered_.at(kept.filename().string()).bytes == (int64_t)jpeg.size());
                spool.enforceCap({});
                expect("young detached file kept", fs::exists(kept));
                spool.closeClean();
            }
            auto old = fs::file_time_type::clock::now() - chrono::hours(24 * 8);
            fs::last_write_time(kept, old);
            for (const auto& name : foreign)
                fs::last_write_time(dir / "spool" / "undelivered" / name, old);
            {
                RecordSpool spool(dir, 7, 0, "ignored");
                spool.enforceCap({});
                expect("age drops detached file only", !fs::exists(kept) && spool.undelivered_.empty() &&
                    fs::exists(dir / "spool" / "undelivered" / "foreign.jpg"));
                for (const auto& name : foreign)
                    expect("foreign undelivered entry untouched", fs::file_size(dir / "spool" / "undelivered" / name) == 7);
            }
        }
        {
            fs::path dir = root / "giveup-failure";
            RecordSpool spool(dir, 1, 1, "giveup-failure");
            spool.addImage("thumb", "", vector<unsigned char>(1000, 'j'));
            auto rec = spool.live({}, 500).front();
            fileutil::writeAtomic(spool.dir_ / "undelivered", "blocked");
            expect("giveUp failure leaves JPEG and accounting", !spool.giveUp(rec) &&
                fs::exists(spool.blobPath(1)) && spool.segs_.front().blobBytes == 1000 && !spool.omitted(rec));
            fs::remove(spool.dir_ / "undelivered");
            expect("giveUp retries after directory failure", spool.giveUp(rec));
            fs::path file = spool.undeliveredFile(rec);
            spool.enforceCap({});
            expect("cap drops image but keeps newest segment", !fs::exists(file) && spool.segs_.size() == 1 &&
                fs::exists(spool.dir_ / spool.segs_.back().name));
            expect("removed kept file leaves an empty live image", !spool.omitted(rec) && spool.live({}, 500).front().bytes == 0);
        }
        {
            fs::path dir = root / "giveup-clock";
            RecordSpool spool(dir, 1, 0, "giveup-clock");
            spool.addImage("thumb", "", {'j'});
            auto rec = spool.live({}, 500).front();
            fs::last_write_time(spool.blobPath(1), fs::file_time_type::clock::now() + chrono::hours(48));
            expect("giveUp clamps future mtime", spool.giveUp(rec) && spool.undelivered_.at(RecordSpool::undeliveredName(rec)).at <= unixMs());
            spool.undelivered_.at(RecordSpool::undeliveredName(rec)).at = unixMs() + 86400000;
            spool.enforceCap({});
            expect("cap rebases undelivered clock after rollback", spool.undelivered_.at(RecordSpool::undeliveredName(rec)).at <= unixMs() && spool.omitted(rec) == 1);
        }
        for (bool imageFirst : {false, true}) {
            fs::path dir = root / (imageFirst ? "cap-image-first" : "cap-segment-first");
            RecordSpool spool(dir, 0, 1500, "cap-order");
            spool.addImage("thumb", "", vector<unsigned char>(1000, 'j'));
            auto rec = spool.live({}, 500).front();
            expect("cap fixture omitted", spool.giveUp(rec));
            fs::path file = spool.undeliveredFile(rec);
            int64_t now = unixMs();
            spool.segs_.front().bytes = 1000;
            spool.segs_.front().firstAt = now - 7200000;
            spool.segs_.front().lastAt = now - 3600000;
            spool.undelivered_.at(RecordSpool::undeliveredName(rec)).at = now - (imageFirst ? 7200000 : 1800000);
            spool.add("heartbeat", Json::object());
            spool.enforceCap({});
            expect("size drops kept file before older or newer segment", !fs::exists(file) && spool.segs_.size() == 2);
            expect("size keeps newest segment", fs::exists(spool.dir_ / spool.segs_.back().name));
        }
        {
            MemoryStore mem(1024 * 1024, 7, false, "omitted");
            mem.addImage("thumb", "", vector<unsigned char>(800000, 'j'));
            auto seq = mem.lastSeq();
            auto rec = mem.live({}, 500).front();
            expect("memory giveUp", mem.giveUp(rec) && mem.omitted(rec) == 800000 && mem.undeliveredDir().empty());
            string jpg;
            expect("memory frees JPEG", !mem.blob(seq, jpg));
            mem.addImage("thumb", "", vector<unsigned char>(800000, 'j'));
            expect("memory frees budget", mem.from() == seq && mem.omitted(rec) == 800000);
            mem.add("heartbeat", Json::object());
            auto json = mem.live({}, 500).front();
            auto absent = rec; absent.seq = mem.lastSeq() + 1;
            expect("memory rejects non-image and missing", !mem.giveUp(json) && !mem.giveUp(absent));
            auto other = rec; ++other.at;
            expect("memory matches image identity", !mem.omitted(other) && !mem.giveUp(other));
            auto rows = mem.backlog({}, 500);
            expect("memory omitted packs as zero", rows.size() == 3 && rows.front().bytes == 0);
        }
        {
            fs::path dir = root / "kept-same-seq";
            SpoolRec older, newer;
            string oldName, newName;
            {
                RecordSpool spool(dir, 1, 0, "kept-same-seq");
                spool.addImage("image", "screen", vector<unsigned char>(1000, 'j'));
                older = spool.live({}, 500).front();
                newer = older; newer.at += 1000;
                oldName = RecordSpool::undeliveredName(older);
                newName = RecordSpool::undeliveredName(newer);
                expect("newer kept image fixture", spool.giveUp(newer));
                spool.closeClean();
            }
            {
                RecordSpool spool(dir, 1, 0, "ignored");
                auto rec = spool.backlog({}, 500).front();
                expect("older restored record is not omitted by newer same-seq file", rec.at == older.at &&
                    !spool.omitted(rec) && spool.undeliveredFile(rec).empty() && spool.omitted(newer) == 1000);
                fileutil::writeAtomic(spool.blobPath(rec.seq), string(2000, 'k'));
                expect("existing spool image prevents omission even with matching kept name", !spool.omitted(newer));
                spool.closeClean();
            }
            {
                RecordSpool spool(dir, 1, 0, "ignored");
                expect("same seq keeps both names", spool.giveUp(older) && spool.undelivered_.size() == 2 &&
                    spool.undelivered_.at(oldName).bytes == 2000 && spool.undelivered_.at(newName).bytes == 1000);
                spool.closeClean();
            }
            {
                RecordSpool spool(dir, 1, 0, "ignored");
                expect("reopen indexes both same-seq names", spool.undelivered_.size() == 2 &&
                    spool.omitted(older) == 2000 && spool.omitted(newer) == 1000);
                auto other = older; other.name = "other";
                expect("omission matches image name", !spool.omitted(other) && spool.undeliveredFile(other).empty());
                other = older; other.kind = "thumb";
                expect("omission matches image kind", !spool.omitted(other));
                int64_t segments = 0;
                for (const auto& g : spool.segs_) segments += g.bytes + g.blobBytes;
                spool.maxBytes_ = segments + 2500;
                spool.undelivered_.at(newName).at = unixMs() - 1000;
                spool.enforceCap({});
                expect("both same-seq files count toward cap, oldest file first", spool.undelivered_.size() == 1 &&
                    spool.undelivered_.count(oldName) == 1 && !spool.omitted(newer));
                spool.undelivered_.at(oldName).at = unixMs() - 2 * 86400000;
                spool.enforceCap({});
                expect("same-seq files age independently", spool.undelivered_.empty() && !spool.omitted(older));
            }
        }
#ifndef _WIN32
        for (int failAt : {1, 2, 3}) {
            RecordSpool spool(root / ("giveup-sync-" + to_string(failAt)), 0, 0, "giveup-sync");
            spool.addImage("thumb", "", vector<unsigned char>(1000, 'j'));
            auto rec = spool.live({}, 500).front();
            vector<fs::path> synced;
            auto previous = std::move(fileutil::detail::directorySyncForTest);
            fileutil::detail::directorySyncForTest = [&](const fs::path& path) {
                synced.push_back(path);
                return (int)synced.size() != failAt;
            };
            bool kept = spool.giveUp(rec);
            fileutil::detail::directorySyncForTest = std::move(previous);
            expect("giveUp sync failure restores image and accounting", !kept && fs::exists(spool.blobPath(rec.seq)) &&
                !fs::exists(spool.dir_ / "undelivered" / RecordSpool::undeliveredName(rec)) &&
                spool.undelivered_.empty() && spool.segs_.front().blobBytes == 1000 && !spool.omitted(rec));
            expect("giveUp syncs parent entry then both rename directories, and both again after moving back",
                failAt == 1 ? synced == vector<fs::path>{spool.dir_}
                            : synced == vector<fs::path>{spool.dir_, spool.dir_ / "undelivered", spool.dir_,
                                                         spool.dir_, spool.dir_ / "undelivered"});
            expect("giveUp retries after sync failure", spool.giveUp(rec));
        }
#else
        for (const char* name : {"giveUp sync failure restores image and accounting",
                                 "giveUp syncs parent entry then both rename directories, and both again after moving back",
                                 "giveUp retries after sync failure"}) {
            cout << "SKIP " << name << " (three cases; directories are not synced on Windows)" << endl;
            skips += 3;
        }
#endif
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
        // Existing retention cases model a full reply from an older server.
        auto settleRows = [](RecordSpool& spool, uint64_t acked) {
            records::RangeSet done;
            if (acked) done.add(1, acked);
            spool.settleSkipped(done, spool.skipped(spool.lastSeq() + 1), true);
            spool.settle(acked);
        };
        vector<unsigned char> jpg{0xff, 0xd8, 0xff, 0xd9};
        vector<string> reports, skipsLogged, recoveries, dirFailures, dirRecoveries, limitReports, outsideReports;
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
            if (e.message.find(": row(s) numbered outside their segment (first ") != string::npos)
                outsideReports.push_back(e.message);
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
                settleRows(spool, 6);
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
                settleRows(spool, 5);
                expect("f. settling the old rows advances from past the skip",
                       !fs::exists(old) && spool.from() == first);
                settleRows(spool, first);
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
                settleRows(spool, 5);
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
            settleRows(spool, 1);
            expect("i. corrupt older tail: settling before the image retains its segment",
                   fs::exists(old) && fs::exists(dir / "spool" / "img-2.jpg") && spool.from() == 1);
            settleRows(spool, 2);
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
        if (canChmod) {
            RecordSpool spool(root / "kept-undeletable", 0, 1500, "kept-undeletable");
            spool.addImage("thumb", "", vector<unsigned char>(1000, 'j'));
            auto rec = spool.live({}, 500).front();
            expect("undeletable fixture kept", spool.giveUp(rec));
            spool.segs_.front().firstAt = unixMs() - 7200000;
            spool.segs_.front().bytes = 1000;
            spool.add("heartbeat", Json::object());
            auto dir = spool.dir_ / "undelivered";
            auto perms = fs::status(dir).permissions();
            fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec);
            spool.enforceCap({});
            expect("undeletable file skipped without losing its accounting", spool.undelivered_.size() == 1 &&
                spool.undelivered_.begin()->second.bytes == 1000 && fs::exists(spool.undeliveredFile(rec)) &&
                spool.segs_.size() == 2);
            fs::permissions(dir, perms);
            spool.maxBytes_ = 1;
            spool.enforceCap({});
            expect("undeletable file retried on next cap call", spool.undelivered_.empty());
        } else {
            ++skips;
            cout << "SKIP undeletable kept file (requires POSIX non-root)" << endl;
        }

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
                       rows.size() == 6 &&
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
                settleRows(spool, 3);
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
            settleRows(spool, 1001);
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
                settleRows(spool, 1);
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
                settleRows(spool, 0);
                expect(string("k. ") + (unreadable ? "unreadable" : "below-first") + " older segment and its image survive settle(0)",
                       fs::exists(old) && spool.from() == first &&
                       fs::exists(dir / "spool" / ("img-" + to_string(first) + ".jpg")));
                settleRows(spool, spool.lastSeq() - 1);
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


        auto writeMeta = [&](const fs::path& dir, const Json& j) {
            if (!fileutil::writeAtomic(dir / "spool" / "spool.json", j.dump()))
                throw runtime_error("cannot write skipped test metadata");
        };
        auto ranges = [](initializer_list<pair<uint64_t, uint64_t>> values) {
            records::RangeSet out;
            for (auto [a, b] : values) out.add(a, b);
            return out;
        };
        auto isSkipped = [&](RecordSpool& spool, const records::RangeSet& want) {
            return spool.skipped(spool.lastSeq() + 1).r == want.r;
        };
        {
            RecordSpool spool(root / "gone-fresh", 0, 0, randomId());
            add(spool);
            expect("o. fresh spool declares nothing", isSkipped(spool, {}) && !meta(root / "gone-fresh").contains("skipped"));
        }
        for (const string& mode : {string("newest"), string("empty-tail"), string("older"), string("older-no-range")}) {
            for (bool damaged : {false, true}) {
                string test = mode + (damaged ? "-lower-last" : "-unparsable-middle");
                fs::path dir = root / ("gone-" + test);
                {
                    RecordSpool spool(dir, 0, 0, randomId());
                    for (int i = 0; i < 4; ++i) add(spool);
                }
                auto old = segments(dir).front();
                auto rows = lines(old);
                if (damaged) {
                    Json j = jsafe::parseOrThrow(rows.back(), jsafe::kMaxStoredNesting);
                    j["seq"] = uint64_t(2);
                    rows.back() = j.dump();
                } else {
                    rows.insert(rows.begin() + 2, "{unparsable");
                }
                string data;
                for (auto& row : rows) data += row + "\n";
                if (!fileutil::writeAtomic(old, data)) throw runtime_error("cannot write skipped test rows");
                Json j = meta(dir);
                j["reserved"] = uint64_t(1001);
                bool older = mode == "older" || mode == "older-no-range";
                if (mode != "newest") {
                    string next;
                    if (older) {
                        next = Json{{"seq", uint64_t(1001)}, {"kind", "heartbeat"},
                                    {"at", unixMs()}, {"data", Json::object()}}.dump() + "\n";
                        j["reserved"] = uint64_t(2001);
                        if (mode == "older") j["skipped"] = ranges({{3, 1000}}).toJson();
                    }
                    if (!fileutil::writeAtomic(dir / "spool" / RecordSpool::segName(1001), next))
                        throw runtime_error("cannot write skipped test segment");
                }
                writeMeta(dir, j);
                RecordSpool spool(dir, 0, 0, randomId());
                records::RangeSet want;
                if (!damaged || mode == "older-no-range") {
                    if (mode != "older-no-range") want.add(5, 1000);
                    if (older) want.add(1002, 2000);
                }
                expect("o. " + test + ": declarations require a checked gap",
                       spool.skipped_.r == want.r && isSkipped(spool, want));
                auto backlog = spool.backlog({}, 100);
                bool safe = backlog.size() == (older ? 5 : 4), foundThree = false;
                for (auto& row : backlog) {
                    safe = safe && !spool.skipped_.contains(row.seq);
                    if (row.seq == 3) foundThree = true;
                }
                expect("o. " + test + ": backlog retains row 3 and no row is declared", safe && foundThree);
                expect("o. " + test + ": numbering and segment contents stay unchanged",
                       spool.lastSeq() == (older ? 2000 : 1000) && lines(old) == rows);
            }
        }
        for (int crashes : {1, 2, 3}) {
            for (bool rowsBetween : {false, true}) {
                fs::path dir = root / ("gone-crashes-" + to_string(crashes) + (rowsBetween ? "-rows" : "-empty"));
                records::RangeSet want;
                uint64_t lastRow = 0;
                for (int run = 0; run <= crashes; ++run) {
                    RecordSpool spool(dir, 0, 0, randomId());
                    if (run == 0 || rowsBetween || run == crashes) { add(spool); lastRow = spool.lastSeq(); }
                    if (run < crashes) want.add(lastRow + 1, reserved(dir) - 1);
                    else {
                        expect("o. " + to_string(crashes) + " crashes" + (rowsBetween ? " with rows" : " without rows") + " merge exactly",
                               isSkipped(spool, want) && spool.skipped_.r == want.r &&
                               jsafe::array(meta(dir), "skipped") == want.toJson());
                    }
                }
            }
        }
        for (bool lost : {false, true}) {
            fs::path dir = root / (lost ? "gone-clean-lost" : "gone-clean");
            {
                RecordSpool spool(dir, 0, 0, randomId());
                for (int i = 0; i < 7; ++i) add(spool);
                if (lost) keepLines(segments(dir).back(), 2);
                spool.closeClean();
                expect("o. clean marker is written", jsafe::boolean(meta(dir), "clean"));
            }
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            expect("o. clean reopen declares nothing, including lost rows", isSkipped(spool, {}) && !meta(dir).contains("clean"));
        }
        for (bool upgrade : {false, true}) {
            fs::path dir = root / (upgrade ? "gone-upgrade" : "gone-loss");
            {
                RecordSpool spool(dir, 0, 0, randomId());
                for (int i = 0; i < 5; ++i) add(spool);
            }
            Json j = meta(dir);
            if (upgrade) j.erase("reserved");
            else j["reserved"] = uint64_t(2201);
            writeMeta(dir, j);
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            expect(upgrade ? "o. older metadata skips exactly 1000" : "o. losses below R - 1000 are never declared",
                   isSkipped(spool, upgrade ? ranges({{6, 1005}}) : ranges({{1201, 2200}})));
            expect("o. restart log names the declared portion",
                   skipsLogged.back().find(upgrade ? "are skipped and declared to the fleet server" :
                       "are skipped; seqs 1201..2200 are declared to the fleet server") != string::npos);
        }
        for (const string& mode : {string("covered"), string("ignored"), string("partial"), string("cap")}) {
            fs::path dir = root / ("gone-settle-" + mode);
            { RecordSpool spool(dir, 0, 0, randomId()); add(spool); }
            RecordSpool spool(dir, 0, mode == "cap" ? 1 : 0, randomId());
            add(spool);
            auto sent = spool.skipped(spool.lastSeq());
            auto old = segments(dir).front();
            spool.settle(1);
            expect("o. " + mode + ": unsettled hole keeps the front segment", fs::exists(old) && spool.from() == 1);
            records::RangeSet done = ranges({{1, 1}, {1001, 1001}});
            if (mode == "covered") done.add(2, 1000);
            spool.settleSkipped(done, sent, mode == "covered" || mode == "ignored");
            expect("o. " + mode + ": reply settles only coverage or a full 200",
                   isSkipped(spool, mode == "partial" || mode == "cap" ? sent : records::RangeSet{}));
            if (mode == "partial") {
                spool.settle(1);
                expect("o. 507 keeps the segment and declaration", fs::exists(old) && isSkipped(spool, sent));
                done.add(2, 1000);
                spool.settleSkipped(done, sent, false);
            }
            if (mode == "cap") spool.enforceCap(done);
            else spool.settle(1);
            spool.save(1);
            expect("o. " + mode + ": segment drop removes the range on the next save",
                   !fs::exists(old) && spool.from() == 1001 && spool.skipped_.r.empty() && !meta(dir).contains("skipped"));
        }
        {
            fs::path dir = root / "gone-persistence";
            { RecordSpool spool(dir, 0, 0, randomId()); add(spool); }
            records::RangeSet want = ranges({{2, 1000}});
            {
                RecordSpool spool(dir, 0, 0, randomId());
                add(spool);
                spool.save(1);
                expect("o. save retains declarations", jsafe::array(meta(dir), "skipped") == want.toJson());
                auto held = ranges({{1, 1001}});
                spool.settleSkipped(held, want, true);
                expect("o. covered declaration is settled", isSkipped(spool, {}));
                spool.settleSkipped(ranges({{1, 1}}), {}, false);
                expect("o. lost server position makes it pending again", isSkipped(spool, want));
                spool.settleSkipped(ranges({{1, 1}, {1001, 1001}}), want, true);
                expect("o. ignored field is given up", isSkipped(spool, {}));
                spool.settleSkipped(ranges({{1, 1}}), {}, false);
                expect("o. giving up belongs to the server view", isSkipped(spool, want));
                spool.settleSkipped(held, want, true);
                spool.newId();
                expect("o. newId keeps declarations pending and saved", isSkipped(spool, want) && jsafe::array(meta(dir), "skipped") == want.toJson());
                spool.closeClean();
                expect("o. closeClean retains declarations", jsafe::array(meta(dir), "skipped") == want.toJson());
            }
            {
                RecordSpool spool(dir, 0, 0, randomId());
                expect("o. declarations survive clean reopen", isSkipped(spool, want));
                spool.forgetSkipped();
                spool.save(0);
                expect("o. forgetting declarations persists on save", isSkipped(spool, {}) && !meta(dir).contains("skipped"));
            }
        }
        {
            fs::path dir = root / "gone-many";
            { RecordSpool spool(dir, 0, 0, randomId()); add(spool); }
            Json j = meta(dir);
            j["reserved"] = uint64_t(5001);
            j["clean"] = true;
            j["skipped"] = Json::array();
            for (uint64_t n = 1500; n > 0; --n) j["skipped"].push_back(Json::array({n * 2, n * 2}));
            writeMeta(dir, j);
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            expect("o. only the highest 1024 file ranges are kept", spool.skipped_.r.size() == 1024 &&
                   spool.skipped_.r.front().first == 954 && spool.skipped_.r.back().second == 3000);
            records::RangeSet done;
            size_t count = 0;
            uint64_t next = 954;
            while (true) {
                auto sent = spool.skipped(spool.lastSeq());
                if (sent.r.empty()) break;
                expect("o. pending ranges go lowest first, 64 at a time", sent.r.size() == 64 && sent.r.front().first == next);
                for (auto [a, b] : sent.r) done.add(a, b);
                count += sent.r.size();
                next = sent.r.back().second + 2;
                spool.settleSkipped(done, sent, false);
            }
            expect("o. every pending range is eventually declared", count == 1024);
            spool.newId();
            expect("o. batch top excludes ranges ending at or above it", spool.skipped(954).r.empty() && spool.skipped(955).r.size() == 1);
            // Model from advancing into a declaration.
            spool.skipped_ = ranges({{1, 5}});
            expect("o. declarations are clipped strictly above from", spool.skipped(100).r == ranges({{2, 5}}).r);
        }
        vector<string> malformed = {
            "null", "{}", "false", "42", "\"ranges\"", "[null,{},[],[1],[1,2,3]]",
            "[[\"3\",4],[-1,4],[3,4.5],[0,4],[4,3],[3,true]]",
            "[[1003,2000],[3,1000],[4,8],[2,1003],[2002,3000]]",
            "[[1,3000]]", "[[1,576460752303423488]]",
            "[[3,576460752303423489],[3,18446744073709551615],[3,18446744073709551616]]",
            "[[3,3001],[3002,4000]]", string(70, '[') + "1" + string(70, ']')
        };
        string longList = "[";
        for (int i = 0; i < 12000; ++i) longList += (i ? "," : "") + string("[1,3000]");
        malformed.push_back(longList + "]");
        malformed.push_back("[[3,4],false,[5,-1],[6,\"7\"],null,[8,7],[0,2],[5,6.5],[8,3001]]");
        for (size_t i = 0; i < malformed.size(); ++i) {
            fs::path dir = root / ("gone-malformed-" + to_string(i));
            fs::create_directories(dir / "spool");
            for (uint64_t first : {uint64_t(1), uint64_t(1001), uint64_t(2001)}) {
                string data;
                for (uint64_t seq : {first, first + 1})
                    data += Json{{"seq", seq}, {"kind", "heartbeat"}, {"at", unixMs()}, {"data", Json::object()}}.dump() + "\n";
                if (!fileutil::writeAtomic(dir / "spool" / RecordSpool::segName(first), data))
                    throw runtime_error("cannot write skipped test rows");
            }
            string metadata = "{\"id\":\"skipped-test\",\"reserved\":3001,\"skipped\":" + malformed[i] + "}";
            if (!fileutil::writeAtomic(dir / "spool" / "spool.json", metadata))
                throw runtime_error("cannot write malformed skipped test metadata");
            RecordSpool spool(dir, 0, 0, randomId());
            auto rows = spool.backlog({}, 100);
            bool safe = rows.size() == 6;
            for (auto& row : rows) safe = safe && !spool.skipped_.contains(row.seq);
            expect("o. malformed skipped " + to_string(i) + " preserves every row and never declares one", safe);
            records::RangeSet want = ranges({{2003, 3000}});
            if (i == 7 || i == 8 || i == 13) want = ranges({{3, 1000}, {1003, 2000}, {2003, 3000}});
            if (i == 12) want.clear();   // excessive nesting rejects the metadata, including its identity
            if (i == 14) want.add(3, 4);
            expect("o. malformed skipped " + to_string(i) + " ignores invalid entries and clips valid ones",
                   spool.skipped_.r == want.r);
        }
        {
            fs::path dir = root / "gone-disk-limit";
            { RecordSpool spool(dir, 0, 0, randomId()); add(spool); }
            Json j = meta(dir);
            j["acked"] = RecordSpool::kDiskSeq;
            j["reserved"] = RecordSpool::kDiskSeq;
            j["skipped"] = ranges({{1, RecordSpool::kDiskSeq}}).toJson();
            writeMeta(dir, j);
            RecordSpool spool(dir, 0, 0, randomId());
            auto rows = spool.backlog({}, 100);
            expect("o. a declaration covering 1..2^59 excludes the stored row",
                   spool.skipped_.r == ranges({{2, RecordSpool::kDiskSeq}}).r && rows.size() == 1 && rows[0].seq == 1);
        }
        for (const string& value : {string("false"), string("1"), string("\"true\""), string("[]"), string("{}")}) {
            fs::path dir = root / ("gone-clean-type-" + to_string(checks));
            { RecordSpool spool(dir, 0, 0, randomId()); add(spool); }
            Json j = meta(dir);
            j["clean"] = jsafe::parseOrThrow(value);
            writeMeta(dir, j);
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            expect("o. only boolean true is a clean stop: " + value, isSkipped(spool, ranges({{2, 1000}})));
        }
        {
            fs::path dir = root / "gone-no-id";
            { RecordSpool spool(dir, 0, 0, randomId()); add(spool); }
            Json j = meta(dir);
            j.erase("id");
            j["skipped"] = ranges({{2, 1000}}).toJson();
            writeMeta(dir, j);
            RecordSpool spool(dir, 0, 0, randomId());
            expect("o. missing identity ignores declarations", spool.skipped_.r.empty());
        }
        if (canChmod) {
            fs::path dir = root / "gone-reserve-failure";
            { RecordSpool spool(dir, 0, 0, randomId()); add(spool); }
            auto perms = fs::status(dir / "spool").permissions();
            fs::permissions(dir / "spool", fs::perms::owner_read | fs::perms::owner_exec);
            {
                RecordSpool spool(dir, 0, 0, randomId());
                expect("o. failed durable reservation keeps declarations in memory",
                       spool.reserveFailing_ && spool.skipped_.r == ranges({{2, 1000}}).r);
                fs::permissions(dir / "spool", perms);
                add(spool);
                expect("o. failed reservation declarations still go with a batch", isSkipped(spool, ranges({{2, 1000}})));
            }
        } else {
            ++skips;
            cout << "SKIP o. failed skipped reservation (requires POSIX non-root)" << endl;
        }
        if (canChmod) {
            fs::path dir = root / "gone-unreadable";
            { RecordSpool spool(dir, 0, 0, randomId()); add(spool); }
            { RecordSpool spool(dir, 0, 0, randomId()); add(spool); }
            auto old = segments(dir).front();
            auto perms = fs::status(old).permissions();
            fs::permissions(old, fs::perms::none);
            {
                RecordSpool spool(dir, 0, 0, randomId());
                add(spool);
                expect("o. unreadable segment suppresses every declaration", spool.skipped_.r.empty() && isSkipped(spool, {}));
            }
            fs::permissions(old, perms);
        } else {
            ++skips;
            cout << "SKIP o. unreadable skipped segment (requires POSIX non-root)" << endl;
        }

        // p. Backlog segment bounds.
        auto changeSeq = [&](const fs::path& path, size_t row, uint64_t seq) {
            auto data = lines(path);
            Json j = jsafe::parseOrThrow(data.at(row), jsafe::kMaxStoredNesting);
            j["seq"] = seq;
            data[row] = j.dump();
            string text;
            for (auto& line : data) text += line + "\n";
            if (!fileutil::writeAtomic(path, text)) throw runtime_error("cannot change test row");
        };
        auto seqs = [](const vector<SpoolRec>& rows) {
            vector<uint64_t> out;
            for (auto& row : rows) out.push_back(row.seq);
            return out;
        };
        {
            fs::path dir = root / "backlog-bounds";
            RecordSpool spool(dir, 0, 0, randomId());
            for (int i = 1; i <= 12; ++i) {
                if (i == 4 || i == 9) spool.segs_.back().last = spool.lastSeq();
                add(spool);
            }
            auto paths = segments(dir);
            changeSeq(paths.at(1), 1, 11);
            changeSeq(paths.at(1), 2, 2);
            changeSeq(paths.at(2), 1, spool.nextSeq_ + 100);
            const vector<uint64_t> want{1, 2, 3, 4, 7, 8, 9, 11, 12};
            size_t notices = outsideReports.size();
            for (int scan = 0; scan < 3; ++scan)
                expect("p. bounds scan " + to_string(scan) + " sends every intact row once",
                       seqs(spool.backlog({}, 100)) == want);
            for (size_t i : {size_t(1), size_t(2)}) {
                string msg = "[records] " + paths[i].filename().string() +
                             ": row(s) numbered outside their segment (first " +
                             to_string(spool.segs_[i].first) + ") are not sent";
                expect("p. one exact warning for segment " + to_string(i) + " across scans",
                       count_if(outsideReports.begin() + notices, outsideReports.end(),
                                [&](const string& line) { return line.find(msg) != string::npos; }) == 1);
            }
            expect("p. intact segment has no warning", outsideReports.size() == notices + 2);
            records::RangeSet done;
            vector<uint64_t> sent;
            for (int scan = 0; scan < 20; ++scan) {
                auto rows = spool.backlog(done, 2);
                if (rows.empty()) break;
                for (auto& row : rows) { sent.push_back(row.seq); done.add(row.seq); }
            }
            expect("p. paged backlog sends intact rows exactly once", sent == want);
            expect("p. skipped rows never become the cursor's first owed record",
                   spool.cursorFirst_ == 9 && spool.cursorSeq_ == 5 && spool.backlog(done, 2).empty());
            for (uint64_t seq : {uint64_t(13), uint64_t(14)}) {
                add(spool);
                auto rows = spool.backlog(done, 2);
                expect("p. append between scans sends row " + to_string(seq), seqs(rows) == vector<uint64_t>{seq});
                done.add(seq);
            }
            spool.backlog({}, 100);
            expect("p. further scans do not repeat warnings", outsideReports.size() == notices + 2);
        }
        {
            fs::path dir = root / "backlog-growing";
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            add(spool);
            spool.segs_.back().last = spool.lastSeq();
            add(spool);
            changeSeq(segments(dir).front(), 1, 100);
            bool appended = false;
            auto grow = getLogger().onLog.listen([&](LogEventArgs& e) {
                if (appended || e.message.find(": row(s) numbered outside their segment (first 1)") == string::npos) return;
                appended = true;
                add(spool);
                spool.segs_.back().last = spool.lastSeq();
                add(spool);
            });
            size_t notices = outsideReports.size();
            expect("p. newest snapshot accepts appended rows even after a successor appears",
                   seqs(spool.backlog({}, 100)) == vector<uint64_t>{1, 3, 4} && appended);
            expect("p. refreshing nextSeq does not warn about the appended row", outsideReports.size() == notices + 1);
            expect("p. next scan finds the new successor", seqs(spool.backlog(ranges({{1, 4}}), 100)) == vector<uint64_t>{5});
        }
        {
            fs::path dir = root / "backlog-lowered-last";
            { RecordSpool spool(dir, 0, 0, randomId()); for (int i = 0; i < 4; ++i) add(spool); }
            changeSeq(segments(dir).front(), 3, 2);
            RecordSpool spool(dir, 0, 0, randomId());
            expect("p. a last row lowered within its segment does not bound backlog",
                   spool.segs_.front().last == 2 && seqs(spool.backlog(ranges({{1, 2}}), 100)) == vector<uint64_t>{3});
        }

        // q. Row append recovery reservations.
        auto blockFile = [](const fs::path& path) {
            fs::rename(path, fs::path(path.string() + ".kept"));
            if (!fs::create_directory(path)) throw runtime_error("cannot block test file");
        };
        auto unblockFile = [](const fs::path& path) {
            if (!fs::remove(path)) throw runtime_error("cannot unblock test file");
            fs::rename(fs::path(path.string() + ".kept"), path);
        };
        {
            fs::path dir = root / "row-recovery";
            uint64_t firstFailed, lastFailed, next;
            {
                RecordSpool spool(dir, 0, 0, randomId());
                add(spool);
                auto path = segments(dir).front();
                size_t attempts = spool.reserveAttempts_;
                blockFile(path);
                firstFailed = spool.nextSeq_;
                for (int i = 0; i < 5; ++i) add(spool);
                lastFailed = spool.lastSeq();
                expect("q. failed row appends use consecutive numbers and stay live",
                       lastFailed == firstFailed + 4 && spool.live({}, 100).size() == 6 &&
                       spool.writeFailing_ && spool.rowReservePending_ && spool.reserveAttempts_ == attempts);
                unblockFile(path);
                add(spool);
                next = spool.nextSeq_;
                expect("q. row recovery reserves exactly nextSeq + 1000 without skipping a number",
                       reserved(dir) == next + 1000 && spool.lastSeq() == lastFailed + 1 &&
                       spool.reserveAttempts_ == attempts + 1 && !spool.writeFailing_ && !spool.rowReservePending_);
                keepLines(path, 1);   // Model loss of the recovered tail before a crash.
            }
            RecordSpool spool(dir, 0, 0, randomId());
            auto declared = spool.skipped(spool.lastSeq() + 1);
            expect("q. unclean reopen with lost recovery row never declares failed row numbers",
                   declared.countIn(firstFailed, lastFailed) == 0 && declared.r == ranges({{next, next + 999}}).r);
        }
        {
            fs::path dir = root / "row-no-failure";
            RecordSpool spool(dir, 0, 0, randomId());
            size_t attempts = spool.reserveAttempts_;
            uint64_t bound = reserved(dir);
            for (int i = 0; i < 5; ++i) add(spool);
            expect("q. successful row appends make no extra reservation",
                   spool.reserveAttempts_ == attempts && reserved(dir) == bound && !spool.rowReservePending_);
            bool imagesFailed = true;
            for (int i = 0; i < 5; ++i) {
                auto path = spool.blobPath(spool.nextSeq_);
                if (!fs::create_directory(path)) throw runtime_error("cannot block test image");
                spool.addImage("thumb", "", jpg);
                imagesFailed = imagesFailed && fs::is_directory(path);
                fs::remove(path);
            }
            expect("q. failed image files alone make no extra reservation",
                   imagesFailed && spool.reserveAttempts_ == attempts && reserved(dir) == bound &&
                   !spool.rowReservePending_ && lines(segments(dir).front()).size() == 10);
        }
        {
            fs::path dir = root / "row-reservation-retry";
            RecordSpool spool(dir, 0, 0, randomId());
            add(spool);
            auto path = segments(dir).front(), metadata = dir / "spool" / "spool.json";
            blockFile(path);
            add(spool);
            unblockFile(path);
            blockFile(metadata);
            spool.reserveRetry_ = chrono::hours(1);
            size_t attempts = spool.reserveAttempts_;
            add(spool);
            expect("q. failed recovery reservation remains pending while row writes recover",
                   spool.rowReservePending_ && !spool.writeFailing_ && spool.reserveAttempts_ == attempts + 1);
            for (int i = 0; i < 5; ++i) add(spool);
            expect("q. pending recovery reservation observes backoff", spool.reserveAttempts_ == attempts + 1);
            unblockFile(metadata);
            add(spool);
            expect("q. restoring metadata does not bypass recovery backoff",
                   spool.rowReservePending_ && spool.reserveAttempts_ == attempts + 1);
            spool.rowReserveAttemptAt_ -= spool.reserveRetry_;
            add(spool);
            expect("q. recovery reservation retries after backoff",
                   !spool.rowReservePending_ && spool.reserveAttempts_ == attempts + 2 && reserved(dir) == spool.nextSeq_ + 1000);
            add(spool);
            expect("q. a successful retry stops recovery reservation writes", spool.reserveAttempts_ == attempts + 2);
            blockFile(path);
            add(spool);
            unblockFile(path);
            add(spool);
            expect("q. a row failure right after a reservation waits for the next one",
                   spool.rowReservePending_ && spool.reserveAttempts_ == attempts + 2);
            spool.rowReserveAttemptAt_ -= spool.reserveRetry_;
            add(spool);
            expect("q. a later row failure gets its own recovery reservation",
                   !spool.rowReservePending_ && spool.reserveAttempts_ == attempts + 3 && reserved(dir) == spool.nextSeq_ + 1000);
        }
        {
            fs::path dir = root / "row-still-failing";
            uint64_t firstFailed, lastFailed;
            fs::path path;
            {
                RecordSpool spool(dir, 0, 0, randomId());
                add(spool);
                path = segments(dir).front();
                blockFile(path);
                firstFailed = spool.nextSeq_;
                for (int i = 0; i < 5; ++i) add(spool);
                lastFailed = spool.lastSeq();
            }
            unblockFile(path);
            RecordSpool spool(dir, 0, 0, randomId());
            expect("q. known limit: dying while rows still fail can declare their numbers unused",
                   spool.skipped(spool.lastSeq() + 1).countIn(firstFailed, lastFailed) == lastFailed - firstFailed + 1);
        }

        // r. Whole-segment checks reject rows below first.
        for (bool older : {false, true}) {
            fs::path dir = root / (older ? "below-first-older-check" : "below-first-newest-check");
            fs::create_directories(dir / "spool");
            string data;
            for (uint64_t seq : {uint64_t(101), uint64_t(100), uint64_t(103)})
                data += Json{{"seq", seq}, {"kind", "heartbeat"}}.dump() + "\n";
            if (!fileutil::writeAtomic(dir / "spool" / RecordSpool::segName(101), data))
                throw runtime_error("cannot write below-first test segment");
            Json j = {{"id", "below-first-check"}, {"reserved", uint64_t(1101)}};
            if (older) {
                if (!fileutil::writeAtomic(dir / "spool" / RecordSpool::segName(1101),
                                          Json{{"seq", uint64_t(1101)}, {"kind", "heartbeat"}}.dump() + "\n"))
                    throw runtime_error("cannot write below-first successor");
                j["reserved"] = uint64_t(2101);
                j["skipped"] = ranges({{104, 1100}}).toJson();
            }
            writeMeta(dir, j);
            RecordSpool spool(dir, 0, 0, randomId());
            string name = older ? "older" : "newest";
            expect("r. " + name + " row below first suppresses all declarations",
                   spool.skipped_.r.empty() && isSkipped(spool, {}));
            expect("r. " + name + " backlog retains only intact rows",
                   seqs(spool.backlog({}, 100)) == (older ? vector<uint64_t>{101, 103, 1101} : vector<uint64_t>{101, 103}));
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
            spool.settleSkipped(ranges({{1, 2}}), ranges({{3, 4}}), true);
            spool.forgetSkipped();
            expect("o. memory store has no skipped declarations", spool.skipped(100).r.empty());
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
