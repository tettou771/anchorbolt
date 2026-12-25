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
// Times are "HH:MM" wall-clock times in the zone: "from" 00:00..23:59,
// "to" 00:00..24:00 ("00:00" is stored as "24:00", the end of the start
// day). to > from ends the same day, to < from ends the next day at "to",
// to == from is exactly 24 hours. A range belongs to the weekday it starts
// on; ranges of neighbouring days may touch or overlap. "from" is
// inclusive, "to" exclusive.
//
// Every "is it in hours now" decision goes through stateAt(), so another
// rule (e.g. closed dates) is added there only.
namespace hours {

// Check a "scheduledHours" object as sent to the API. Returns "" and fills
// `out` with the normalised form (all seven days present), or a one-line
// reason for a 400.
std::string validate(const tc::Json& in, tc::Json& out);

// A start or end of the hours.
struct Moment {
    int64_t     unixSec = 0;  // unix seconds ("unix" is a macro in GNU mode)
    std::string day;        // "mon" .. "sun" (weekday in the zone)
    std::string time;       // "HH:MM" wall clock in the zone
    bool        today = false;  // still today in the zone
};

enum class Kind { Unset, In, Out };

struct State {
    Kind kind = Kind::Unset;
    // In: the end of the range covering now (the latest, carried on through
    // ranges that start by then). None when that carries on for a whole
    // week (the hours never end).
    std::optional<Moment> until;
    std::optional<Moment> next;        // Out: next start (none when no day runs)
    // Set when a stored object could not be used (its zone does not load
    // here, or it is malformed); kind is Unset then.
    std::string problem;
};

// The state at time `t` for a stored object (null / missing = Unset).
// Never throws.
State stateAt(const tc::Json& stored, std::chrono::system_clock::time_point t);

const char* kindName(Kind k);   // "unset" | "in" | "out"

// {"unix", "day", "time", "today"} for the API and MCP.
tc::Json momentJson(const Moment& m);

// Whether this build supports named time zones.
bool zonesAvailable();

// Load the zone database now (serve start), so the first lookup does not
// parse it while a caller holds a lock. Never throws.
void preload();

// --- the offline watcher's decision, one app, one pass ---------------------
// How loud an offline is: hours in -> announced even after a clean stop;
// out -> never; unset -> unless a clean stop came first. An offline app not
// yet announced is announced once it is in hours (they began, or were set
// so), or once its hours are unset and no clean stop came first. "online"
// only follows an announced offline.

struct PassIn {
    bool offline = false;      // silent longer than --offline-after now (see Restored.grace)
    bool wasOffline = false;   // at the previous pass (first pass: Restored.offline)
    bool announced = false;    // this offline was announced (first pass: Restored.announced)
    Kind hoursNow = Kind::Unset;
    Kind hoursBefore = Kind::Unset;   // at the previous pass (first pass: unset)
    bool afterStop = false;    // a clean stop came right before the silence
    // This offline began outside the hours (quiet for that reason). Only
    // such an offline is announced when the hours become unset.
    bool outside = false;
};

// What the watcher starts from after a serve restart, per app.
enum class Source {
    Flags,        // the registry (state/apps-health.json) has the watcher's flags
    OldRegistry,  // a registry from an older serve: no flags
    Thumbnails,   // not in the registry (lost, unreadable): rebuilt from its newest thumbnail
};
struct RestoreIn {
    Source source = Source::Flags;
    bool storedOffline = false;   // Flags: the watcher's state at the last flush
    bool storedAnnounced = false;
    bool storedOutside = false;
    // For a registry from an older serve (no flags):
    int64_t lastSeenUnix = 0;
    int64_t lastStopUnix = 0;
    int64_t fileTimeUnix = 0;     // the registry file's mtime (its last flush)
    int offlineAfterSec = 60;
};
struct Restored {
    bool offline = false;     // offline at the last flush: the per-pass rules go on from there
    bool announced = false;
    bool outside = false;
    // Not offline then: its silence counts from serve start, so an app that
    // reports within --offline-after of the start sends nothing, and one that
    // does not is a new offline then.
    bool grace = false;
    // Restored offline: offline until a report arrives after serve start.
    // Serve clears this flag when it ingests one (watchSilence).
    bool untilReport = false;
};
Restored restore(const RestoreIn& in);

// The watcher's offline test, in seconds on one clock: silent longer than
// offlineAfter, counted from serve start instead of the last record while
// in the grace (until it reports); with untilReport, offline until it
// reports after serve start (serve clears the flag when it ingests one).
// real: the text gives the real silence, not
// offlineAfter (it began before serve started).
struct Silence { bool offline = false; bool real = false; };
Silence watchSilence(int64_t now, int64_t lastSeen, int64_t serveStart, bool grace, int offlineAfter,
                     bool untilReport = false);

enum class Say { Nothing, Log, Offline, Online };

// Which text goes with it (the watcher words them).
enum class Text {
    None,
    Unexpected,        // unset, no stop: "nothing heard ... (no stop received - unexpected)"
    DuringAfterStop,   // in, went offline after a stop
    DuringNoStop,      // in, went offline without a stop
    AtStart,           // already offline when the hours began
    During,            // already offline, now in hours (set so, or after a restart)
    QuietAfterStop,    // log: unset, after a clean stop
    QuietOutside,      // log: out of hours
    QuietOnline,       // log: back, but the offline was not announced
    Online,            // "the venue is reporting again"
};

struct PassOut {
    Say say = Say::Nothing;
    Text text = Text::None;
    bool announced = false;    // the new flag
    bool late = false;         // announces an offline that began before this pass
    bool outside = false;      // the new PassIn::outside
};

PassOut decide(const PassIn& in);

// `anchorbolt-server hours-selftest` (not in the help): validation and
// in/out/next-start cases, DST days included. Exit 0 when all pass.
int cmdSelftest(const std::vector<std::string>& args);

}  // namespace hours
