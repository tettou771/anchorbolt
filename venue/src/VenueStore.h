// anchorbolt start: the venue store interface (logs, push cursor, record spool).
#pragma once
#include "StartInternal.h"

namespace startimpl {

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
        const size_t n = img && r.bytes == 0 ? 0 : r.line.size() + (img ? (size_t)max<int64_t>(0, r.bytes) : 0);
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
struct OlderSegment;

class RecordStore {
public:
    virtual ~RecordStore() = default;
    // Older-folder takeover is deliberately unavailable on memory stores.
    virtual bool supportsTakeover() const { return false; }
    virtual int64_t takeRoom() const { return 0; }
    virtual bool takeSegment(const OlderSegment&) { return false; }
    virtual bool recoverTaken(const fs::path&, const string&, size_t* = nullptr) { return false; }
    virtual bool takingFrom(const string&) const { return false; }
    virtual void recoverAbsentTaken(const set<string>&) {}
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
    // Set the resend floor after another folder sent; zero follows the server again.
    virtual void resumeAfterAck(uint64_t /*acked*/) {}
    // The newest records the server does not hold yet (live first), at most
    // maxRecs of them (BatchPacker).
    virtual vector<SpoolRec> live(const records::RangeSet& done, size_t maxRecs) = 0;
    // The oldest records the server does not hold yet (BatchPacker).
    virtual vector<SpoolRec> backlog(const records::RangeSet& done, size_t maxRecs) = 0;
    // The JPEG of a thumb/image record (false = gone).
    virtual bool blob(uint64_t seq, string& out) = 0;
    virtual bool giveUp(const SpoolRec& rec) = 0;
    virtual optional<int64_t> omitted(const SpoolRec& rec) = 0;
    virtual string undeliveredDir() const = 0;
    virtual string undeliveredFile(const SpoolRec& /*rec*/) const { return ""; }
    // Skipped reservation ranges pending for a batch ending at `top`.
    virtual records::RangeSet skipped(uint64_t top) const = 0;
    // Refresh coverage from this reply; a full reply may ignore the field.
    virtual void settleSkipped(const records::RangeSet& done, const records::RangeSet& sent, bool full) = 0;
    virtual void forgetSkipped() = 0;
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

enum class PushKind { Logs, Records };
// Not a spool id: every returning sender must resume its own position.
inline constexpr const char* kSeveralSenders = "several";

class VenueStore {
public:
    virtual ~VenueStore() = default;

    // For the startup line: where logs are kept.
    virtual string describe() const = 0;

    // One supervisor event line (no timestamp; the store adds it). Any thread.
    virtual void eventLine(const string& msg, bool echo = true) = 0;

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
    // True when neither a cursor nor an accepted id has been saved:
    // the shippers then send from the start and ask the server for a reset.
    virtual bool logsStartFresh() const = 0;
    virtual bool olderLogs() const { return false; }
    // Delete log files older than keepDays; `protect` maps a prefix to the
    // shipper's cursor file (not yet delivered, kept regardless of age).
    virtual void pruneLogs(int keepDays, const map<string, string>& protect) = 0;

    // The log push cursor (an empty object = none saved).
    virtual Json loadCursor() = 0;
    virtual bool saveCursor(const Json& cursor) = 0;
    virtual string cursorLocation() const = 0;
    // Before sending: persist resets when returning to a previously used folder.
    virtual void preparePush(Json&) {}
    // The server took logs or records under this app id.
    virtual void acceptedId(const string&, PushKind) {}
    // On while another start sends with the same token: the next acceptance
    // names neither, and then nothing is written until this changes.
    virtual void severalSenders(bool) {}

    // The record spool (created on first use: only a venue with a server has one).
    virtual RecordStore& records() = 0;
};

extern VenueStore* g_store;   // defined in Start.cpp

// VenueStore.cpp: the two backends. The caller never destroys the store.
VenueStore* newMemoryStore(int64_t budgetBytes, int keepDays, bool retain, const string& boot);
VenueStore* newDiskStore(const fs::path& logDir, int spoolKeepDays, int64_t spoolMaxBytes, const string& initialId,
                         const fs::path& lastLogFolder = {});

} // namespace startimpl
