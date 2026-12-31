#pragma once
#include "VenueStore.h"
#include "LogFolder.h"

namespace startimpl {
// Empty for memory stores and callers that do not own a binary's log folders.
struct OlderFoldersOptions {
    fs::path current, stateFolder, logDir, stateBase;
};

struct OlderSegment {
    fs::path file;
    string spool;
    uint64_t first = 0, last = 0;
    fs::file_time_type modified{};
    vector<Json> rows;
    vector<uint64_t> images; // Includes held and expired rows, removed with the segment.
    size_t expired = 0, unsentRows = 0;
    int64_t imageBytes = 0, estimate = 0;
};
string olderSegmentName(uint64_t first);
string takenSegmentData(const OlderSegment& segment, uint64_t first);
int64_t takenSegmentBytes(const OlderSegment& segment, uint64_t first);
uint64_t olderSegmentNumber(const string& name);
// Only complete, plausible rows inside [first,last] count. Never repairs the file.
bool readOlderSegment(OlderSegment& segment, const records::RangeSet& held, int keepDays, bool inspect = false);
bool removeOlderSegment(const OlderSegment& segment);
Json readOlderJson(const fs::path& file);

namespace detail {
enum class TakeStep { Journal, Written, ImageMoved, Removed, BeforeJoined };
inline thread_local function<bool(TakeStep, const fs::path&)> takeForTest;
bool takeStep(TakeStep step, const fs::path& file);
}

// Holds the lock and a log-only view. A normal DiskStore would create a spool
// and change the mark, neither of which is allowed on an older folder.
struct OlderFolder {
    fs::path path;
    PortLock lock;
    Json mark;
    string spool;
    records::RangeSet held;
    unique_ptr<VenueStore> logs;
    bool unsentLogs = false, unsentRecords = false, taking = false, readable = true;
    fs::file_time_type newestLog = fs::file_time_type::min();
    bool tookSaid = false, fullSaid = false, expiredSaid = false, readSaid = false;
    size_t takenCount = 0, expiredCount = 0;
    bool writeReady = false, writeFailed = false;
    bool prepareRecords(RecordStore& current);
    void cannotWrite(RecordStore& current);
    void report(int keepDays);
    deque<OlderSegment> selected;
    chrono::steady_clock::time_point nextTake{};
    ~OlderFolder();
    vector<OlderSegment> segments();
    void inspect(const Json& meta);
    bool readableLogCursor();
    // One segment per sender step; space is reconsidered once a minute.
    bool takeOne(RecordStore& current, int keepDays);
};

class OlderFolders {
public:
    explicit OlderFolders(OlderFoldersOptions options = {}) : options(std::move(options)) {}
    void scan(const string& id, RecordStore& current, bool confirmed = true);
    void releaseFinished();
    void clear() { folders.clear(); candidate_ = waitingLogs = false; recordsSpool.clear(); }
    bool available() const { return candidate_ || !folders.empty(); }
    // Only one server spool can be queried: the current token wins over old tokens.
    OlderFolder* followed(const char* kind, const string& currentSpool) const;
    bool takeOne(RecordStore& current, int keepDays);
    string recordsSpool; // Looking scan remembers no lock, only the spool to ask about.
    bool waitingLogs = false;
    OlderFoldersOptions options;
    vector<unique_ptr<OlderFolder>> folders;
private:
    bool candidate_ = false;
    set<fs::path> unavailable_, warned_;
    void warn(const fs::path& path, const Json& mark);
};
int cmdOlderFoldersSelftest(const vector<string>& args);
} // namespace startimpl
