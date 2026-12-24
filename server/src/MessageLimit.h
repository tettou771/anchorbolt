#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Per-app venue message windows. All times are supplied by the caller;
// storage, local-time formatting and notification belong to Serve.cpp.
namespace msglimit {

struct Summary {
    uint64_t alerts = 0, notes = 0;
    int64_t receivedFirstMs = 0, receivedLastMs = 0;
    int64_t madeFirstMs = 0, madeLastMs = 0;

    bool empty() const { return alerts == 0 && notes == 0; }
    const char* type() const { return alerts ? "alert" : "note"; }
};

struct State {
    int64_t windowStartMs = 0;   // steady-clock ms; 0 = none
    uint64_t admitted = 0;
    Summary counted;
    Summary pending;            // closed windows not yet taken, added together
};

bool isMessage(const std::string& kind, const std::string& event);

// steadyMs is nonzero, on one monotonic clock; windowMs > 0, limit >= 0.
// Non-message records and limit 0 pass through without changing the state.
bool admit(State& st, const std::string& kind, const std::string& event,
           int limit, int64_t windowMs, int64_t steadyMs, int64_t receivedMs, int64_t madeMs);

// Undo a failed write's admission only while its original window is still open.
void unadmit(State& st, int64_t windowStartMs);

// Close an expired window and take any pending counts exactly once.
// flush also closes a still-open window, for a clean serve shutdown.
std::optional<Summary> take(State& st, int64_t windowMs, int64_t steadyMs, bool flush = false);

// `anchorbolt-server message-limit-selftest` (not in the help).
int cmdSelftest(const std::vector<std::string>& args);

}  // namespace msglimit
