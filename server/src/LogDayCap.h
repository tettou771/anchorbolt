#pragma once

#include "common/JsonSafe.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Daily stored-log limits. The caller supplies row sizes and arrival times;
// planning changes no state until the caller has appended the rows.
namespace logcap {

constexpr uint64_t kMiB = 1048576;
// One source's closure and the lines it could not store.
struct Dropped {
    bool full = false;
    uint64_t lines = 0, bytes = 0;
    std::string from, to;
};
// Drops and the cap in force on one server-local date.
struct Day {
    std::string date;
    uint64_t limit = 0;
    int64_t since = 0;
    Dropped app, sup;
};
// Current day, an owed total, and the last date that raised an alert.
struct State {
    Day day;
    std::optional<Day> ended;
    std::string alerted;
};
// A batch's proposed state, committed only after its rows are appended.
struct Plan {
    State next;
    size_t stored = 0;
    uint64_t lines = 0, bytes = 0;
    bool closes = false, reopened = false, alert = false;
};

// Combine both sources' dropped lines and time ranges.
Dropped totals(const Day& day);
// Add counts and widen the time range.
void add(Dropped& to, const Dropped& from);
// Whether a closed source stays closed under this limit.
bool full(const Day& day, uint64_t limit);
// Returns a day whose unwritten total was displaced by another ended day.
std::optional<Day> roll(State& st, const std::string& date);
// Select the stored prefix and account for the dropped suffix on a copy.
Plan plan(const State& st, const std::string& src, const std::string& at, int64_t now,
          const std::vector<uint64_t>& sizes, uint64_t posSize, uint64_t fileSize, uint64_t limit);
// Position-file state; null when there is nothing to remember.
tc::Json toJson(const State& st);
// Read position-file state, treating malformed data as absent.
State fromJson(const tc::Json& j);
// Restore cap state from a durable marker past the position copy.
void readMarker(State& st, const tc::Json& row, int64_t now);
// Marker for the batch that closes a source.
tc::Json reached(const Plan& p, const std::string& src, const std::string& at);
// Marker for a reopening batch that stores at least one line.
tc::Json again(const Day& day, const std::string& at);
// Open both sources without forgetting the day's limit or dropped totals.
void reopen(Day& day);
// Marker for clearing today's stored rows.
tc::Json cleared(const Day& day, const std::string& at, const std::string& by,
                 uint64_t bytes, uint64_t lines);
// Final dropped-line summary for an ended day.
tc::Json total(const Day& day);
// API summary of a day's dropped lines, or null when none were dropped.
tc::Json notStored(const Day& day);
// Human-readable line count with thousands separators.
std::string countText(uint64_t n);
// Human-readable stored or dropped bytes in KB or MB.
std::string amountText(uint64_t bytes);
// Human-readable cap, using whole MB when possible.
std::string limitText(uint64_t bytes);
// A time zone for a text, from strftime's %Z and %z: "UTC" at offset 0, a name of
// 3 to 5 capital letters ("JST"; not UTC or GMT, which mean offset 0), else the offset ("UTC+05:30").
std::string zoneText(const std::string& abbreviation, const std::string& offset);

// `anchorbolt-server log-day-cap-selftest` (not in the help).
int cmdSelftest(const std::vector<std::string>& args);

}  // namespace logcap
