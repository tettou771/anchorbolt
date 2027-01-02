#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

// Reading stored days back for the dashboard: which days an app has, and one
// day's events, heartbeats and log within a reply's limits. Days are the
// server's local dates, as in the file names. A day is read line by line and
// only what the reply needs is kept, so the memory does not grow with the day.
namespace pastday {

constexpr size_t kMaxListedDays = 4000;                 // per kind; the newest
constexpr size_t kMaxEvents = 1000;                     // per reply
constexpr size_t kMaxEventBytes = 2 * 1024 * 1024;      // per reply
constexpr size_t kMaxHistoryRows = 1200;                // per reply
constexpr size_t kMaxHistoryBytes = 8 * 1024 * 1024;    // per reply
constexpr size_t kMaxLogLines = 8000;                   // per reply
constexpr size_t kMaxLogBytes = 8 * 1024 * 1024;        // per reply

// Calls its argument with each line of a day; the same day again when called
// again (lines may have been added meanwhile).
using EachLine = std::function<void(const std::function<void(std::string_view)>&)>;

// "YYYY-MM-DD" and a date in the calendar.
bool validDay(std::string_view day);

// The days with stored data, newest first. From file names only.
struct Listing {
    std::vector<std::string> heartbeat, event, log, image;
    bool truncated = false;   // a kind had more than maxDays
};
Listing list(const std::filesystem::path& appDir, size_t maxDays = kMaxListedDays);

// One day's events (alert-<day>.jsonl), in time order. Over a limit the
// oldest notes go first, then the oldest of the other events.
struct Events {
    std::vector<std::string> rows;   // JSON: at, event, text and, when stored, origin
    size_t total = 0;                // events of the day, those left out included
};
Events events(const EachLine& lines, size_t maxRows = kMaxEvents, size_t maxBytes = kMaxEventBytes);

// One day's heartbeats (heartbeat-<day>.jsonl) as a JSON array in time order:
// every n-th row, and always the last one. Reads the day twice, or a few
// times when the rows are too wide (at most 14).
std::string history(const EachLine& lines, size_t maxRows = kMaxHistoryRows,
                    size_t maxBytes = kMaxHistoryBytes);

// The newest rows of a log, as JSON, in the order they were added.
struct LogTail {
    std::deque<std::string> rows;
    size_t bytes = 0;
    bool truncated = false;
    void add(std::string row, size_t maxRows = kMaxLogLines, size_t maxBytes = kMaxLogBytes);
};

// Rows that are JSON as an array.
template<class Rows> std::string jsonArray(const Rows& rows) {
    size_t bytes = 2;
    for (const auto& r : rows) bytes += r.size() + 1;
    std::string out;
    out.reserve(bytes);
    out += '[';
    for (const auto& r : rows) {
        if (out.size() > 1) out += ',';
        out += r;
    }
    out += ']';
    return out;
}

// How many requests read stored days at once. One waits for its turn, in order
// of arrival; when too many wait already, or it waited too long, it is refused.
// One reader has a share of both, so that it cannot keep the others out.
class Gate {
public:
    struct Limits {
        size_t running, waiting;               // in all
        size_t readerRunning, readerWaiting;   // of one reader
        std::chrono::milliseconds wait;
    };
    explicit Gate(const Limits& limits) : limits_(limits) {}
    // Holds a place until it is destroyed; null = refused. Without a `reader`
    // (nobody signs in) there is no share.
    std::shared_ptr<void> enter(const std::string& reader = "");

private:
    struct Waiter { uint64_t ticket; std::string reader; };
    bool mayRun(const std::string& reader) const;
    std::mutex mutex_;
    std::condition_variable turn_;
    std::deque<Waiter> waiting_;
    std::map<std::string, size_t> running_;   // by reader
    size_t runningAll_ = 0;
    uint64_t next_ = 0;
    const Limits limits_;
};
// A dashboard asks for one day's heartbeats, events and log together, and
// answers quickly. AI clients may search many days, and a download lasts as
// long as the network needs, so neither takes places from the dashboards.
// Each request holds an HTTP worker: 24 in all, of at least 36.
constexpr std::chrono::seconds kReadWait{10};
constexpr Gate::Limits kDayReads{2, 8, 1, 4, kReadWait}, kMcpReads{2, 6, 1, 3, kReadWait}, kDownloads{4, 2, 1, 1, kReadWait};

// `anchorbolt-server past-days-selftest` (not in the help).
int cmdSelftest(const std::vector<std::string>& args);

}  // namespace pastday
