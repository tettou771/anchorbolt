#pragma once

#include "common/JsonSafe.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// Reading stored days back for the dashboard: which days an app has, and one
// day's events and heartbeats within a reply's limits. Days are the server's
// local dates, as in the file names.
namespace pastday {

constexpr size_t kMaxListedDays = 4000;                 // per kind; the newest
constexpr size_t kMaxEvents = 1000;                     // per reply
constexpr size_t kMaxEventBytes = 2 * 1024 * 1024;      // per reply
constexpr size_t kMaxHistoryRows = 1200;                // per reply
constexpr size_t kMaxHistoryBytes = 8 * 1024 * 1024;    // per reply

// "YYYY-MM-DD" and a date in the calendar.
bool validDay(std::string_view day);

// The days with stored data, newest first. From file names only.
struct Listing {
    std::vector<std::string> heartbeat, event, log, image;
    bool truncated = false;   // a kind had more than maxDays
};
Listing list(const std::filesystem::path& appDir, size_t maxDays = kMaxListedDays);

// One day's events (the text of an alert-<day>.jsonl), in time order. Over a
// limit the oldest notes go first, then the oldest of the other events.
struct Events {
    std::vector<tc::Json> rows;   // at, event, text and, when stored, origin
    size_t total = 0;             // events of the day, those left out included
};
Events events(const std::string& text, size_t maxRows = kMaxEvents, size_t maxBytes = kMaxEventBytes);

// One day's heartbeats (the text of a heartbeat-<day>.jsonl) as a JSON array
// in time order: every n-th row, and always the last one.
std::string history(const std::string& text, size_t maxRows = kMaxHistoryRows,
                    size_t maxBytes = kMaxHistoryBytes);

// `anchorbolt-server past-days-selftest` (not in the help).
int cmdSelftest(const std::vector<std::string>& args);

}  // namespace pastday
