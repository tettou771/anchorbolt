#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <TrussC.h>  // tc::Json

// Scheduled hours: per app, the hours in which the app is supposed to be
// running. Alerts if the app is offline during these hours. AnchorBolt does
// not start or stop it.
//
// Stored per app (config/apps.json, key "scheduledHours"), normalised by
// validate():
//   {"tz": "Asia/Tokyo",
//    "week": {"mon": null, "tue": {"from": "09:05", "to": "19:30"}, ... "sun": null}}
// Times are "HH:MM" in the zone; "to" may be "24:00" (end of that day) and is
// later than "from" (a range never crosses midnight). "from" is inclusive,
// "to" exclusive.
//
// Every "is it in hours now" decision goes through stateAt(), so another
// rule (e.g. closed dates) is added there only.
namespace hours {

// Check a "scheduledHours" object as sent to the API. Returns "" and fills
// `out` with the normalised form (all seven days present), or a one-line
// reason for a 400.
std::string validate(const tc::Json& in, tc::Json& out);

// The next start of the hours, when they are out.
struct NextFrom {
    int64_t     unixSec = 0;  // unix seconds ("unix" is a macro in GNU mode)
    std::string day;        // "mon" .. "sun" (weekday in the zone)
    std::string time;       // "HH:MM" in the zone
    bool        today = false;  // still today in the zone
};

enum class Kind { Unset, In, Out };

struct State {
    Kind kind = Kind::Unset;
    std::string until;                 // In: today's "to" ("HH:MM")
    std::optional<NextFrom> next;      // Out: next start (none when no day runs)
    // Set when a stored object could not be used (its zone does not load
    // here, or it is malformed); kind is Unset then.
    std::string problem;
};

// The state at time `t` for a stored object (null / missing = Unset).
// Never throws.
State stateAt(const tc::Json& stored, std::chrono::system_clock::time_point t);

const char* kindName(Kind k);   // "unset" | "in" | "out"

// {"unix", "day", "time", "today"} for the API and MCP.
tc::Json nextFromJson(const NextFrom& n);

// `anchorbolt-server hours-selftest` (not in the help): validation and
// in/out/next-start cases, DST days included. Exit 0 when all pass.
int cmdSelftest(const std::vector<std::string>& args);

}  // namespace hours
