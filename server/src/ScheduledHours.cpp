#include "common/JsonSafe.h"
#include "ScheduledHours.h"

#include <cstdio>
#include <iostream>

using namespace std;
using namespace tc;

// Time zones come from C++20 <chrono> (the IANA database: libstdc++ reads
// the system's tzdata, MSVC asks the ICU that ships with Windows 10 1903 and
// later). libc++ (macOS) has no time zone database in its default build yet
// (it says so with _LIBCPP_HAS_NO_TIME_ZONE_DATABASE, or
// _LIBCPP_HAS_TIME_ZONE_DATABASE 0 in newer versions, and keeps
// __cpp_lib_chrono below 201907 until it is complete); hours cannot be saved
// there and stored ones are unset. Allow an override to test that build path.
#ifndef AB_HAVE_TZDB
#if defined(_LIBCPP_VERSION)
#  if defined(_LIBCPP_HAS_NO_TIME_ZONE_DATABASE)
#    define AB_HAVE_TZDB 0
#  elif defined(_LIBCPP_HAS_TIME_ZONE_DATABASE) && !_LIBCPP_HAS_TIME_ZONE_DATABASE
#    define AB_HAVE_TZDB 0
#  elif defined(__cpp_lib_chrono) && __cpp_lib_chrono >= 201907L
#    define AB_HAVE_TZDB 1
#  else
#    define AB_HAVE_TZDB 0
#  endif
#else
#  define AB_HAVE_TZDB 1
#endif
#endif

namespace hours {

namespace {

#if !AB_HAVE_TZDB
const char* const kNoZones =
    "this build cannot use named time zones (no time-zone database; scheduled hours are unavailable)";
#endif

#if AB_HAVE_TZDB
// Day keys by weekday::c_encoding() (0 = Sunday).
const char* const kByWeekday[7] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};
#endif
// Day keys in the stored order.
const char* const kWeek[7] = {"mon", "tue", "wed", "thu", "fri", "sat", "sun"};

// "HH:MM" (two digits each) -> minutes of the day, 0..1440 (24:00 only as
// exactly that); -1 when malformed.
int parseTime(const Json& v) {
    if (!v.is_string()) return -1;
    const string& s = v.get_ref<const string&>();
    if (s.size() != 5 || s[2] != ':') return -1;
    for (int i : {0, 1, 3, 4})
        if (s[i] < '0' || s[i] > '9') return -1;
    int h = (s[0] - '0') * 10 + (s[1] - '0');
    int m = (s[3] - '0') * 10 + (s[4] - '0');
    if (m > 59 || h > 24 || (h == 24 && m != 0)) return -1;
    return h * 60 + m;
}

string formatTime(int minutes) {
    char buf[16];
    snprintf(buf, sizeof buf, "%02d:%02d", minutes / 60, minutes % 60);
    return buf;
}

// A value as the reason quotes it.
string quoted(const Json& v) {
    return v.is_string() ? "\"" + v.get<string>() + "\"" : jsafe::shown(v);
}

#if AB_HAVE_TZDB
const chrono::time_zone* findZone(const string& name) {
    if (name.empty()) return nullptr;
    try {
        return chrono::locate_zone(name);
    } catch (...) {   // unknown name, or no database on this machine
        return nullptr;
    }
}
#endif

#if AB_HAVE_TZDB
// One day's range out of a normalised week, as minutes from the local
// midnight that starts that day: end in (start, start + 1440]. false when
// the day is off. to > from ends the same day; to < from ends the next day
// at to; to == from is exactly 24 hours.
bool dayRange(const Json& week, const char* key, int& start, int& end) {
    auto it = week.find(key);
    if (it == week.end() || !it->is_object()) return false;
    int from = parseTime(it->value("from", Json()));
    int to = parseTime(it->value("to", Json()));
    if (from < 0 || from >= 1440 || to < 0) return false;
    start = from;
    end = to > from ? to : to + 1440;
    return true;
}

// The instant of a wall-clock time in the zone, never throwing: a time the
// DST change skips is the moment the clock jumps past it; a time that
// happens twice is its first occurrence. Starts and ends alike.
chrono::sys_seconds resolve(const chrono::time_zone* tz, chrono::local_seconds lt) {
    using namespace chrono;
    local_info info = tz->get_info(lt);
    if (info.result == local_info::nonexistent) return info.first.end;
    return sys_seconds((lt - info.first.offset).time_since_epoch());
}

// A range's wall-clock bound as a Moment ("today" against `today`).
Moment moment(chrono::local_seconds lt, chrono::sys_seconds at, chrono::local_days today) {
    using namespace chrono;
    local_days d = floor<days>(lt);
    int min = (int)floor<minutes>(lt - d).count();
    return Moment{(int64_t)at.time_since_epoch().count(), kByWeekday[weekday(d).c_encoding()],
                  formatTime(min), d == today};
}
#endif

}  // namespace

string validate(const Json& in, Json& out) {
    if (!in.is_object()) return "scheduledHours must be an object or null";
    for (auto& [k, v] : in.items()) {
        (void)v;
        if (k != "tz" && k != "week") return "unknown key '" + k + "' in scheduledHours";
    }
    auto tzIt = in.find("tz");
    if (tzIt == in.end() || !tzIt->is_string() || tzIt->get_ref<const string&>().empty())
        return "tz is required (an IANA time zone such as Asia/Tokyo)";
    string tz = tzIt->get<string>();
    auto weekIt = in.find("week");
    if (weekIt == in.end() || !weekIt->is_object()) return "week must be an object";
    const Json& week = *weekIt;
    for (auto& [k, v] : week.items()) {
        (void)v;
        bool known = false;
        for (auto d : kWeek) known = known || k == d;
        if (!known) return "unknown day '" + k + "' (use mon tue wed thu fri sat sun)";
    }
    Json normWeek = Json::object();
    for (auto d : kWeek) {
        auto it = week.find(d);
        if (it == week.end() || it->is_null()) {
            normWeek[d] = nullptr;
            continue;
        }
        if (!it->is_object()) return string(d) + " must be null or {\"from\", \"to\"}";
        for (auto& [k, v] : it->items()) {
            (void)v;
            if (k != "from" && k != "to") return "unknown key '" + k + "' in " + d;
        }
        if (!it->contains("from") || !it->contains("to"))
            return string(d) + " needs both from and to";
        const Json& fromV = (*it)["from"];
        const Json& toV = (*it)["to"];
        int from = parseTime(fromV);
        int to = parseTime(toV);
        if (from < 0) return string(d) + " from: invalid time " + quoted(fromV) + " (HH:MM, 00:00 to 23:59)";
        if (from == 1440) return string(d) + " from: invalid time \"24:00\" (a start is 00:00 to 23:59)";
        if (to < 0) return string(d) + " to: invalid time " + quoted(toV) + " (HH:MM, 00:00 to 24:00)";
        // to 00:00 is the end of the start day, the same instant as 24:00.
        if (to == 0) to = 1440;
        normWeek[d] = Json{{"from", formatTime(from)}, {"to", formatTime(to)}};
    }
    // The zone last: a malformed week is reported even with a wrong zone.
#if AB_HAVE_TZDB
    if (!findZone(tz)) return "unknown time zone";
#else
    return kNoZones;
#endif
    out = Json{{"tz", tz}, {"week", normWeek}};
    return "";
}

State stateAt(const Json& stored, chrono::system_clock::time_point t) {
    State s;
    if (stored.is_null()) return s;
    Json norm;
    string err = validate(stored, norm);
    if (!err.empty()) {
#if AB_HAVE_TZDB
        s.problem = err == "unknown time zone"
                        ? "time zone '" + stored.value("tz", string()) + "' does not load here"
                        : err;
#else
        s.problem = err == kNoZones
                        ? "this build cannot use named time zones (no time-zone database; stored hours are treated as unset)"
                        : err;
#endif
        return s;
    }
#if AB_HAVE_TZDB
    using namespace chrono;
    const time_zone* tz = findZone(norm["tz"].get<string>());
    if (!tz) {   // validate() just loaded it; belt and braces
        s.problem = "time zone does not load here";
        return s;
    }
    const Json& week = norm["week"];
    try {
        sys_seconds now = floor<seconds>(t);
        local_seconds lt = tz->to_local(now);
        local_days today = floor<days>(lt);
        // A range belongs to the local date it starts on and runs from its
        // wall-clock "from" to its wall-clock "to" (the next date when it
        // crosses midnight), each made an instant (resolve()); now is
        // tested against the instants, so a time the DST change repeats
        // does not open the range twice. Yesterday's range may still run.
        struct Range { local_seconds fromL, toL; sys_seconds from, to; };
        auto rangeOf = [&](int d, Range& r) {
            local_days day = today + days(d);
            int a = 0, b = 0;
            if (!dayRange(week, kByWeekday[weekday(day).c_encoding()], a, b)) return false;
            r.fromL = local_seconds(day) + minutes(a);
            r.toL = local_seconds(day) + minutes(b);
            r.from = resolve(tz, r.fromL);
            r.to = resolve(tz, r.toL);
            return r.to > r.from;   // empty only if a DST change swallows it
        };
        Range r, end{};
        bool in = false;
        for (int d : {-1, 0}) {
            if (rangeOf(d, r) && r.from <= now && now < r.to) {
                if (!in || r.to > end.to) end = r;
                in = true;
            }
        }
        if (in) {
            // Until: the latest end of the ranges covering now, carried on
            // through ranges that start by then (touching or overlapping).
            for (bool grew = true; grew;) {
                grew = false;
                for (int d = 0; d <= 8; ++d) {
                    if (rangeOf(d, r) && r.from <= end.to && r.to > end.to) {
                        end = r;
                        grew = true;
                    }
                }
            }
            s.kind = Kind::In;
            // Carried on for a whole week, the hours never end: no until.
            if (end.to - now < days(7)) s.until = moment(end.toL, end.to, today);
            return s;
        }
        s.kind = Kind::Out;
        // Next start: later today, then the following 7 days (the same
        // weekday a week on included).
        for (int d = 0; d <= 7; ++d) {
            if (!rangeOf(d, r) || r.from <= now) continue;
            s.next = moment(r.fromL, r.from, today);
            break;
        }
    } catch (const exception& e) {
        s = State();
        s.problem = string("time zone error: ") + e.what();
    }
#else
    (void)t;
#endif
    return s;
}

const char* kindName(Kind k) {
    switch (k) {
        case Kind::In: return "in";
        case Kind::Out: return "out";
        default: return "unset";
    }
}

Json momentJson(const Moment& m) {
    return Json{{"unix", m.unixSec}, {"day", m.day}, {"time", m.time}, {"today", m.today}};
}

bool zonesAvailable() { return AB_HAVE_TZDB != 0; }

void preload() {
#if AB_HAVE_TZDB
    try {
        (void)chrono::get_tzdb();
    } catch (...) {   // no database here: every zone counts as unknown
    }
#endif
}

Restored restore(const RestoreIn& in) {
    Restored r;
    if (in.source == Source::Flags) {
        r.offline = in.storedOffline;
        r.announced = in.storedOffline && in.storedAnnounced;
        r.outside = in.storedOffline && in.storedOutside;
    } else if (in.source == Source::Thumbnails) {
        // Nothing known but its last thumbnail: an existing offline, not
        // announced, of unknown start. In hours it is announced on the first
        // pass; unset stays quiet (outside is false), so a serve that lost
        // its registry does not page every app. It stays offline until it
        // reports, so a young thumbnail never makes it "back" and then a new
        // offline.
        r.offline = true;
    } else {
        // An older serve kept no flags: offline when its last record is
        // older than --offline-after at the last flush; announced unless a
        // clean stop came first (what that serve did).
        r.offline = in.lastSeenUnix > 0 && in.lastSeenUnix < in.fileTimeUnix - in.offlineAfterSec;
        r.announced = r.offline && !(in.lastStopUnix >= in.lastSeenUnix - 15);
    }
    r.grace = !r.offline;
    // A restored offline must not end without a report. A real offline's
    // last record is older than --offline-after, but a flushed thumbnail may not be.
    r.untilReport = r.offline;
    return r;
}

Silence watchSilence(int64_t now, int64_t lastSeen, int64_t serveStart, bool grace, int offlineAfter,
                     bool untilReport) {
    Silence s;
    if (untilReport) {
        s.offline = true;
        return s;
    }
    bool fromStart = grace && lastSeen < serveStart;
    s.offline = now - (fromStart ? serveStart : lastSeen) > offlineAfter;
    s.real = fromStart;
    return s;
}

PassOut decide(const PassIn& p) {
    PassOut o;
    o.announced = p.announced;
    if (p.offline && !p.wasOffline) {
        if (p.hoursNow == Kind::In) {
            // In hours an offline is announced even after a clean stop: a
            // stop only says the venue got to run its stop path, not that a
            // person meant to stop it (a UPS that shuts the machine down on a
            // power cut produces a clean stop). Intent is expressed by the
            // scheduled hours, not by the stop.
            o = {Say::Offline, p.afterStop ? Text::DuringAfterStop : Text::DuringNoStop, true, false};
        } else if (p.hoursNow == Kind::Out) {
            o = {Say::Log, Text::QuietOutside, false, false};
        } else if (p.afterStop) {
            // No hours set: the stop announced this silence.
            o = {Say::Log, Text::QuietAfterStop, false, false};
        } else {
            o = {Say::Offline, Text::Unexpected, true, false};
        }
    } else if (!p.offline && p.wasOffline) {
        // online: only worth a page if the offline paged.
        if (p.announced) o = {Say::Online, Text::Online, false, false};
        else o = {Say::Log, Text::QuietOnline, false, false};
    } else if (p.offline && !p.announced) {
        if (p.hoursNow == Kind::In) {
            // Still offline, never announced, and now inside the hours: they
            // began while it was off (a machine nobody switched on in the
            // morning, or serve was down then), or were just set so.
            bool atStart = p.hoursBefore == Kind::Out;
            o = {Say::Offline, atStart ? Text::AtStart : Text::During, true, true};
        } else if (p.hoursNow == Kind::Unset && !p.afterStop && p.outside) {
            // Hours cleared (or their zone stopped loading) during an
            // offline that began outside them, without a stop: what unset
            // would have announced.
            o = {Say::Offline, Text::Unexpected, true, true};
        }
    }
    // The flags only mean something while offline.
    o.announced = o.announced && p.offline;
    o.outside = p.offline && (p.wasOffline ? p.outside : p.hoursNow == Kind::Out);
    return o;
}

// --- selftest ---------------------------------------------------------------

namespace {

constexpr int kZoneChecks = 61;  // Checks compiled out without a time-zone database; verified below.

struct Check {
    int checks = 0, fails = 0;
    void expect(bool ok, const string& what, const string& got = "") {
        ++checks;
        if (!ok) {
            ++fails;
            cerr << "FAIL " << what << (got.empty() ? "" : " (got " + got + ")") << endl;
        }
    }
};

#if AB_HAVE_TZDB
// A UTC instant from a civil date and time.
chrono::system_clock::time_point utc(int y, unsigned mo, unsigned d, int h, int mi, int sec = 0) {
    return chrono::sys_days(chrono::year(y) / chrono::month(mo) / chrono::day(d)) +
           chrono::hours(h) + chrono::minutes(mi) + chrono::seconds(sec);
}
int64_t unixOf(chrono::system_clock::time_point t) {
    return chrono::duration_cast<chrono::seconds>(t.time_since_epoch()).count();
}
#endif

string describe(const State& s) {
    string r = kindName(s.kind);
    if (s.until) r += " until " + momentJson(*s.until).dump();
    if (s.next) r += " next " + momentJson(*s.next).dump();
    if (!s.problem.empty()) r += " problem: " + s.problem;
    return r;
}

}  // namespace

int cmdSelftest(const vector<string>& args) {
    if (!args.empty()) {
        cerr << "usage: anchorbolt-server hours-selftest" << endl;
        return 2;
    }
    Check c;
    int skipped = 0;
    auto rejects = [&](const string& what, const Json& in, const string& want = "") {
        Json out;
        string err = validate(in, out);
        c.expect(!err.empty() && (want.empty() || err == want), "rejects " + what,
                 err.empty() ? "accepted" : err);
    };
#if AB_HAVE_TZDB
    auto accepts = [&](const string& what, const Json& in) {
        Json out;
        string err = validate(in, out);
        c.expect(err.empty(), "accepts " + what, err);
        return out;
    };
#endif
    auto day = [](const char* from, const char* to) { return Json{{"from", from}, {"to", to}}; };
    auto withDay = [&](const char* key, Json v) {
        return Json{{"tz", "Asia/Tokyo"}, {"week", Json{{key, v}}}};
    };

    // --- validation
    rejects("a string", Json("x"));
    rejects("an array", Json::array());
    rejects("an unknown top-level key", Json{{"tz", "UTC"}, {"week", Json::object()}, {"x", 1}});
    rejects("a missing tz", Json{{"week", Json::object()}});
    rejects("a tz that is not a string", Json{{"tz", 9}, {"week", Json::object()}});
    rejects("an unknown zone", Json{{"tz", "Nowhere/City"}, {"week", Json::object()}},
#if AB_HAVE_TZDB
            "unknown time zone");
#else
            kNoZones);
    rejects("UTC without a zone database", Json{{"tz", "UTC"}, {"week", Json::object()}},
            "this build cannot use named time zones (no time-zone database; scheduled hours are unavailable)");
    rejects("a malformed week before the unavailable zone", Json{{"tz", "UTC"}, {"week", Json::array()}},
            "week must be an object");
    c.expect(!zonesAvailable(), "named time zones are unavailable");
    string state = describe(stateAt(Json{{"tz", "UTC"}, {"week", Json::object()}}, {}));
    c.expect(state == "unset problem: this build cannot use named time zones (no time-zone database; stored hours are treated as unset)",
             "stored hours without a zone database are unset", state);
#endif
    rejects("a missing week", Json{{"tz", "UTC"}});
    rejects("a week that is not an object", Json{{"tz", "UTC"}, {"week", Json::array()}});
    rejects("an unknown day key", withDay("mo", day("09:00", "10:00")));
    rejects("a day that is a string", withDay("mon", Json("09:00-10:00")));
    rejects("a day that is an array", withDay("mon", Json::array()));
    rejects("a day without to", withDay("mon", Json{{"from", "09:00"}}));
    rejects("a day with an extra key", withDay("mon", Json{{"from", "09:00"}, {"to", "10:00"}, {"x", 1}}));
    rejects("from 9:05", withDay("mon", day("9:05", "10:00")),
            "mon from: invalid time \"9:05\" (HH:MM, 00:00 to 23:59)");
    rejects("from 09:5", withDay("mon", day("09:5", "10:00")));
    rejects("from 09:60", withDay("mon", day("09:60", "10:00")));
    rejects("from 25:00", withDay("mon", day("25:00", "10:00")),
            "mon from: invalid time \"25:00\" (HH:MM, 00:00 to 23:59)");
    rejects("from 09-05", withDay("mon", day("09-05", "10:00")));
    rejects("a number as from", withDay("mon", Json{{"from", 905}, {"to", "10:00"}}));
    rejects("from 24:00", withDay("mon", day("24:00", "02:00")));
    rejects("to 24:01", withDay("mon", day("09:00", "24:01")));
    rejects("to 24:30", withDay("mon", day("09:00", "24:30")),
            "mon to: invalid time \"24:30\" (HH:MM, 00:00 to 24:00)");
#if AB_HAVE_TZDB
    const int before = c.checks;
    {
        Json out = accepts("missing days", withDay("tue", day("09:05", "19:30")));
        bool seven = out.contains("week") && out["week"].size() == 7;
        for (auto d : kWeek) seven = seven && out["week"].contains(d);
        c.expect(seven && out["week"]["mon"].is_null() && out["week"]["tue"] == day("09:05", "19:30") &&
                     out["tz"] == "Asia/Tokyo",
                 "normalised form has all seven days", out.dump());
    }
    accepts("an all-null week", Json{{"tz", "UTC"}, {"week", Json::object()}});
    accepts("00:00 to 24:00", withDay("sun", day("00:00", "24:00")));
    accepts("23:59 to 24:00", withDay("sun", day("23:59", "24:00")));
    accepts("explicit nulls", Json{{"tz", "Europe/Rome"}, {"week", Json{{"mon", nullptr}}}});
    accepts("across midnight (22:00 to 02:00)", withDay("mon", day("22:00", "02:00")));
    accepts("to equal to from (24 hours)", withDay("mon", day("10:00", "10:00")));
    {
        Json out = accepts("to 00:00", withDay("mon", day("22:00", "00:00")));
        c.expect(out["week"]["mon"] == day("22:00", "24:00"), "to 00:00 is stored as 24:00", out.dump());
        out = accepts("00:00 to 00:00", withDay("mon", day("00:00", "00:00")));
        c.expect(out["week"]["mon"] == day("00:00", "24:00"), "00:00 to 00:00 is stored as the whole day",
                 out.dump());
    }

    auto at = [&](const string& what, const Json& stored, chrono::system_clock::time_point t,
                  const string& want) {
        string got = describe(stateAt(stored, t));
        c.expect(got == want, what + " -> " + want, got);
    };
    auto mj = [](int64_t sec, const char* d, const char* tm, bool today) {
        return momentJson(Moment{sec, d, tm, today}).dump();
    };
    auto inUntil = [&](int64_t sec, const char* d, const char* tm, bool today) {
        return "in until " + mj(sec, d, tm, today);
    };
    auto outNext = [&](int64_t sec, const char* d, const char* tm, bool today) {
        return "out next " + mj(sec, d, tm, today);
    };

    // --- in / out at the boundaries (Asia/Tokyo is UTC+9, no DST)
    // 2026-12-28 is a Monday.
    Json mon = withDay("mon", day("09:05", "19:30"));
    int64_t mon0905 = unixOf(utc(2026, 12, 28, 0, 5));
    int64_t mon1930 = unixOf(utc(2026, 12, 28, 10, 30));
    at("unset (null)", Json(), utc(2026, 12, 28, 3, 0), "unset");
    at("one second before from", mon, utc(2026, 12, 28, 0, 4, 59), outNext(mon0905, "mon", "09:05", true));
    at("from is inclusive", mon, utc(2026, 12, 28, 0, 5), inUntil(mon1930, "mon", "19:30", true));
    at("one second before to", mon, utc(2026, 12, 28, 10, 29, 59), inUntil(mon1930, "mon", "19:30", true));
    at("to is exclusive; next start a week on", mon, utc(2026, 12, 28, 10, 30),
       outNext(mon0905 + 7 * 86400, "mon", "09:05", false));
    at("week wrap: Sunday evening -> Monday", mon, utc(2026, 12, 27, 11, 0),
       outNext(mon0905, "mon", "09:05", false));
    // Back to back: Monday 18:00-24:00, Tuesday 00:00-02:00 -> one stretch.
    Json b2b = Json{{"tz", "Asia/Tokyo"},
                    {"week", Json{{"mon", day("18:00", "24:00")}, {"tue", day("00:00", "02:00")}}}};
    int64_t tue0200 = unixOf(utc(2026, 12, 28, 17, 0));
    at("24:00 followed by 00:00: until the end of both", b2b, utc(2026, 12, 28, 14, 59, 59),
       inUntil(tue0200, "tue", "02:00", false));
    at("24:00 -> 00:00 the next day", b2b, utc(2026, 12, 28, 15, 0), inUntil(tue0200, "tue", "02:00", true));
    at("after the back-to-back pair", b2b, utc(2026, 12, 28, 17, 0),
       outNext(unixOf(utc(2027, 1, 4, 9, 0)), "mon", "18:00", false));
    {   // 24:00 alone: the end is the next day's 00:00
        Json m24 = withDay("mon", day("18:00", "24:00"));
        at("until 24:00 is the next day at 00:00", m24, utc(2026, 12, 28, 10, 0),
           inUntil(unixOf(utc(2026, 12, 28, 15, 0)), "tue", "00:00", false));
    }
    // Across midnight: Monday 22:00 to 05:00 (Tuesday).
    Json night = withDay("mon", day("22:00", "05:00"));
    int64_t tue0500 = unixOf(utc(2026, 12, 28, 20, 0));
    at("across midnight: before the start", night, utc(2026, 12, 28, 12, 59, 59),
       outNext(unixOf(utc(2026, 12, 28, 13, 0)), "mon", "22:00", true));
    at("across midnight: in before midnight", night, utc(2026, 12, 28, 13, 0),
       inUntil(tue0500, "tue", "05:00", false));
    at("across midnight: in after midnight (yesterday's range)", night, utc(2026, 12, 28, 19, 59, 59),
       inUntil(tue0500, "tue", "05:00", true));
    at("across midnight: out at the end, the next day", night, utc(2026, 12, 28, 20, 0),
       outNext(unixOf(utc(2027, 1, 4, 13, 0)), "mon", "22:00", false));
    at("across midnight, week wrap: Sunday 22:00-05:00 seen on Monday 03:00",
       withDay("sun", day("22:00", "05:00")), utc(2026, 12, 27, 18, 0),
       inUntil(unixOf(utc(2026, 12, 27, 20, 0)), "mon", "05:00", true));
    // to == from: Wednesday 09:00 for 24 hours (2026-12-30 is a Wednesday).
    Json day24 = withDay("wed", day("09:00", "09:00"));
    at("24 hours: in at the start", day24, utc(2026, 12, 30, 0, 0),
       inUntil(unixOf(utc(2026, 12, 31, 0, 0)), "thu", "09:00", false));
    at("24 hours: in until the same time the next day", day24, utc(2026, 12, 30, 23, 59, 59),
       inUntil(unixOf(utc(2026, 12, 31, 0, 0)), "thu", "09:00", true));
    at("24 hours: out after them", day24, utc(2026, 12, 31, 0, 0),
       outNext(unixOf(utc(2027, 1, 6, 0, 0)), "wed", "09:00", false));
    // Overlapping neighbours: Monday 20:00-04:00 and Tuesday 02:00-06:00.
    Json overlap = Json{{"tz", "Asia/Tokyo"},
                        {"week", Json{{"mon", day("20:00", "04:00")}, {"tue", day("02:00", "06:00")}}}};
    int64_t tue0600 = unixOf(utc(2026, 12, 28, 21, 0));
    at("overlap: in Monday's range, until the end of Tuesday's", overlap, utc(2026, 12, 28, 12, 0),
       inUntil(tue0600, "tue", "06:00", false));
    at("overlap: covered by both, the latest end", overlap, utc(2026, 12, 28, 18, 0),
       inUntil(tue0600, "tue", "06:00", true));
    at("overlap: only Tuesday's", overlap, utc(2026, 12, 28, 20, 0), inUntil(tue0600, "tue", "06:00", true));
    at("an all-null week: out, no next start", Json{{"tz", "UTC"}, {"week", Json::object()}},
       utc(2026, 12, 28, 3, 0), "out");
    at("unknown zone at run time: unset", Json{{"tz", "Nowhere/City"}, {"week", Json::object()}},
       utc(2026, 12, 28, 3, 0), "unset problem: time zone 'Nowhere/City' does not load here");

    // --- DST, Europe/Rome. Spring: 2026-03-29 (Sunday) 02:00 CET -> 03:00
    // CEST at 01:00 UTC; 02:30 does not exist that day.
    Json spring = Json{{"tz", "Europe/Rome"}, {"week", Json{{"sun", day("02:30", "05:00")}}}};
    int64_t jump = unixOf(utc(2026, 3, 29, 1, 0));
    int64_t sun0500 = unixOf(utc(2026, 3, 29, 3, 0));
    at("spring: before the skipped start", spring, utc(2026, 3, 29, 0, 30), outNext(jump, "sun", "02:30", true));
    at("spring: one second before the jump", spring, utc(2026, 3, 29, 0, 59, 59),
       outNext(jump, "sun", "02:30", true));
    at("spring: in from the jump (03:00 CEST)", spring, utc(2026, 3, 29, 1, 0),
       inUntil(sun0500, "sun", "05:00", true));
    at("spring: to in CEST (05:00 = 03:00 UTC)", spring, utc(2026, 3, 29, 3, 0),
       outNext(unixOf(utc(2026, 4, 5, 0, 30)), "sun", "02:30", false));
    // Across midnight over the spring change: Saturday 22:00 CET to Sunday 04:00 CEST.
    Json springNight = Json{{"tz", "Europe/Rome"}, {"week", Json{{"sat", day("22:00", "04:00")}}}};
    at("spring, across midnight: in on Saturday", springNight, utc(2026, 3, 28, 21, 0),
       inUntil(unixOf(utc(2026, 3, 29, 2, 0)), "sun", "04:00", false));
    at("spring, across midnight: in after the jump", springNight, utc(2026, 3, 29, 1, 30),
       inUntil(unixOf(utc(2026, 3, 29, 2, 0)), "sun", "04:00", true));
    at("spring, across midnight: out at 04:00 CEST", springNight, utc(2026, 3, 29, 2, 0),
       outNext(unixOf(utc(2026, 4, 4, 20, 0)), "sat", "22:00", false));
    // Autumn: 2026-10-25 (Sunday) 03:00 CEST -> 02:00 CET at 01:00 UTC;
    // 02:30 happens twice (00:30 and 01:30 UTC).
    Json autumn = Json{{"tz", "Europe/Rome"}, {"week", Json{{"sun", day("02:30", "04:00")}}}};
    int64_t sun0400 = unixOf(utc(2026, 10, 25, 3, 0));
    at("autumn: start at its first occurrence", autumn, utc(2026, 10, 25, 0, 0),
       outNext(unixOf(utc(2026, 10, 25, 0, 30)), "sun", "02:30", true));
    at("autumn: in at the first 02:30", autumn, utc(2026, 10, 25, 0, 30), inUntil(sun0400, "sun", "04:00", true));
    at("autumn: the repeated 02:15 CET is inside (the range began at the first 02:30)", autumn,
       utc(2026, 10, 25, 1, 15), inUntil(sun0400, "sun", "04:00", true));
    at("autumn: to in CET (04:00 = 03:00 UTC)", autumn, utc(2026, 10, 25, 2, 59, 59),
       inUntil(sun0400, "sun", "04:00", true));
    at("autumn: out at 04:00 CET", autumn, utc(2026, 10, 25, 3, 0),
       outNext(unixOf(utc(2026, 11, 1, 1, 30)), "sun", "02:30", false));
    // Across midnight over the autumn change: Saturday 22:00 CEST to Sunday 03:00 CET.
    Json autumnNight = Json{{"tz", "Europe/Rome"}, {"week", Json{{"sat", day("22:00", "03:00")}}}};
    int64_t sun0300 = unixOf(utc(2026, 10, 25, 2, 0));
    at("autumn, across midnight: in during the first 02:30", autumnNight, utc(2026, 10, 25, 0, 30),
       inUntil(sun0300, "sun", "03:00", true));
    at("autumn, across midnight: in during the repeated 02:30", autumnNight, utc(2026, 10, 25, 1, 30),
       inUntil(sun0300, "sun", "03:00", true));
    at("autumn, across midnight: out at 03:00 CET", autumnNight, utc(2026, 10, 25, 2, 0),
       outNext(unixOf(utc(2026, 10, 31, 21, 0)), "sat", "22:00", false));
    // Ending at a time that happens twice: Saturday 22:00 to 02:30, autumn
    // night. It ends at the first 02:30 (00:30 UTC) and does not open again
    // during the repeated hour.
    Json autumnEnd = Json{{"tz", "Europe/Rome"}, {"week", Json{{"sat", day("22:00", "02:30")}}}};
    int64_t endFirst = unixOf(utc(2026, 10, 25, 0, 30));
    string nextSat = outNext(unixOf(utc(2026, 10, 31, 21, 0)), "sat", "22:00", false);
    at("autumn, ends at a repeated time: in before the first 02:30", autumnEnd, utc(2026, 10, 25, 0, 15),
       inUntil(endFirst, "sun", "02:30", true));
    at("autumn, ends at a repeated time: out at the first 02:30", autumnEnd, utc(2026, 10, 25, 0, 30), nextSat);
    at("autumn, ends at a repeated time: out at the repeated 02:15", autumnEnd, utc(2026, 10, 25, 1, 15), nextSat);
    at("autumn, ends at a repeated time: out after the repeated 02:30", autumnEnd, utc(2026, 10, 25, 1, 45),
       nextSat);

    // A zone with a non-hour offset: Asia/Kolkata (UTC+5:30), Asia/Kathmandu (UTC+5:45).
    Json kolkata = Json{{"tz", "Asia/Kolkata"}, {"week", Json{{"mon", day("09:00", "17:00")}}}};
    at("UTC+5:30: one second before from", kolkata, utc(2026, 12, 28, 3, 29, 59),
       outNext(unixOf(utc(2026, 12, 28, 3, 30)), "mon", "09:00", true));
    at("UTC+5:30: in at from", kolkata, utc(2026, 12, 28, 3, 30),
       inUntil(unixOf(utc(2026, 12, 28, 11, 30)), "mon", "17:00", true));
    at("UTC+5:30: out at to", kolkata, utc(2026, 12, 28, 11, 30),
       outNext(unixOf(utc(2027, 1, 4, 3, 30)), "mon", "09:00", false));
    at("UTC+5:45: in across midnight", Json{{"tz", "Asia/Kathmandu"}, {"week", Json{{"sun", day("23:00", "01:00")}}}},
       utc(2026, 12, 27, 18, 45), inUntil(unixOf(utc(2026, 12, 27, 19, 15)), "mon", "01:00", true));

    // Hours that never end: no until.
    {
        Json allDay = Json::object(), allFrom9 = Json::object(), sixDays = Json::object();
        for (auto d : kWeek) {
            allDay[d] = day("00:00", "24:00");
            allFrom9[d] = day("09:00", "09:00");
            if (string(d) != "thu") sixDays[d] = day("00:00", "24:00");
        }
        at("seven whole days: in, no until", Json{{"tz", "Asia/Tokyo"}, {"week", allDay}},
           utc(2026, 12, 28, 3, 0), "in");
        at("seven 09:00-09:00 days: in, no until", Json{{"tz", "Asia/Tokyo"}, {"week", allFrom9}},
           utc(2026, 12, 28, 3, 0), "in");
        at("six whole days: until the gap (Thursday 00:00)", Json{{"tz", "Asia/Tokyo"}, {"week", sixDays}},
           utc(2026, 12, 28, 3, 0), inUntil(unixOf(utc(2026, 12, 30, 15, 0)), "thu", "00:00", false));
    }
    const int zoneChecks = c.checks - before;
    c.expect(zoneChecks == kZoneChecks, "the zone cases number kZoneChecks (keep the SKIP count true)",
             to_string(zoneChecks));
#else
    skipped += kZoneChecks;
#endif

    // --- the offline watcher's decision (decide), its state table
    {
        using K = Kind;
        struct Row {
            const char* what;
            PassIn in;
            Say say; Text text; bool announced; bool late;
        };
        auto P = [](bool offline, bool wasOffline, bool announced, K now, K before, bool afterStop,
                    bool outside = false) {
            PassIn p;
            p.offline = offline; p.wasOffline = wasOffline; p.announced = announced;
            p.hoursNow = now; p.hoursBefore = before; p.afterStop = afterStop; p.outside = outside;
            return p;
        };
        const Row rows[] = {
            // going offline
            {"in, offline after a stop", P(true, false, false, K::In, K::In, true),
             Say::Offline, Text::DuringAfterStop, true, false},
            {"in, offline without a stop", P(true, false, false, K::In, K::In, false),
             Say::Offline, Text::DuringNoStop, true, false},
            {"out, offline without a stop", P(true, false, false, K::Out, K::Out, false),
             Say::Log, Text::QuietOutside, false, false},
            {"out, offline after a stop", P(true, false, false, K::Out, K::Out, true),
             Say::Log, Text::QuietOutside, false, false},
            {"unset, offline after a stop", P(true, false, false, K::Unset, K::Unset, true),
             Say::Log, Text::QuietAfterStop, false, false},
            {"unset, offline without a stop", P(true, false, false, K::Unset, K::Unset, false),
             Say::Offline, Text::Unexpected, true, false},
            // coming back
            {"back after an announced offline", P(false, true, true, K::Out, K::In, false),
             Say::Online, Text::Online, false, false},
            {"back after a quiet offline", P(false, true, false, K::Out, K::Out, false),
             Say::Log, Text::QuietOnline, false, false},
            // staying offline
            {"offline, out -> in: at the start", P(true, true, false, K::In, K::Out, false),
             Say::Offline, Text::AtStart, true, true},
            {"offline after a stop, unset -> in: during", P(true, true, false, K::In, K::Unset, true),
             Say::Offline, Text::During, true, true},
            {"offline without a stop, out -> unset: unset text", P(true, true, false, K::Unset, K::Out, false, true),
             Say::Offline, Text::Unexpected, true, true},
            {"offline after a stop, out -> unset: quiet", P(true, true, false, K::Unset, K::Out, true),
             Say::Nothing, Text::None, false, false},
            {"offline, announced, in -> out: nothing", P(true, true, true, K::Out, K::In, false),
             Say::Nothing, Text::None, true, false},
            {"offline, announced, still in: nothing", P(true, true, true, K::In, K::In, true),
             Say::Nothing, Text::None, true, false},
            {"offline, out, still out: nothing", P(true, true, false, K::Out, K::Out, false),
             Say::Nothing, Text::None, false, false},
            {"online, nothing changes", P(false, false, false, K::In, K::Out, false),
             Say::Nothing, Text::None, false, false},
            {"offline of unknown start (not outside), unset, no stop: quiet",
             P(true, true, false, K::Unset, K::Unset, false, false), Say::Nothing, Text::None, false, false},
            // the flag is false while online, by construction
            {"online, a stale announced flag is dropped", P(false, false, true, K::In, K::In, false),
             Say::Nothing, Text::None, false, false},
        };
        for (auto& r : rows) {
            PassOut o = decide(r.in);
            bool ok = o.say == r.say && o.text == r.text && o.announced == r.announced && o.late == r.late;
            c.expect(ok, string("decide: ") + r.what,
                     "say " + to_string((int)o.say) + " text " + to_string((int)o.text) +
                         " announced " + to_string(o.announced) + " late " + to_string(o.late));
        }
    }

    // --- serve restarts: restore() then decide() pass by pass, as the
    // watcher runs them. `passes` is the app's offline state at each pass
    // (during the grace an app not offline at the last flush is not
    // offline); the result lists what was sent: "offline:<text>",
    // "online", and "log" for a quiet line.
    {
        auto run = [&](const string& what, RestoreIn ri, Kind hoursNow, bool afterStop,
                       const vector<bool>& passes, const string& want) {
            Restored r = restore(ri);
            bool wasOffline = r.offline, announced = r.announced, outside = r.outside;
            Kind before = Kind::Unset;
            string got;
            for (bool offline : passes) {
                PassOut o = decide(PassIn{offline, wasOffline, announced, hoursNow, before, afterStop, outside});
                outside = o.outside;
                if (o.say == Say::Offline) got += "offline:" + to_string((int)o.text) + " ";
                else if (o.say == Say::Online) got += "online ";
                else if (o.say == Say::Log) got += "log ";
                wasOffline = offline;
                announced = o.announced;
                before = hoursNow;
            }
            if (!got.empty()) got.pop_back();
            c.expect(got == want, "restart: " + what + " -> [" + want + "]", "[" + got + "]");
        };
        auto flags = [](bool offline, bool announced) {
            RestoreIn ri;
            ri.source = Source::Flags; ri.storedOffline = offline; ri.storedAnnounced = announced;
            return ri;
        };
        // An old registry: written at 10000, --offline-after 60.
        auto old = [](int64_t lastSeen, int64_t lastStop) {
            RestoreIn ri;
            ri.source = Source::OldRegistry;
            ri.lastSeenUnix = lastSeen; ri.lastStopUnix = lastStop; ri.fileTimeUnix = 10000;
            ri.offlineAfterSec = 60;
            return ri;
        };
        string unexpected = "offline:" + to_string((int)Text::Unexpected);
        string duringNoStop = "offline:" + to_string((int)Text::DuringNoStop);
        string during = "offline:" + to_string((int)Text::During);
        c.expect(restore(flags(false, true)).grace && !restore(flags(false, true)).announced,
                 "restore: online at the last flush -> grace, not announced");
        c.expect(!restore(flags(true, false)).grace && restore(flags(true, false)).offline,
                 "restore: offline at the last flush -> offline, no grace");
        // online at shutdown, a restart longer than --offline-after
        run("online at shutdown, returns within the grace", flags(false, false), Kind::Unset, false,
            {false, false, false}, "");
        run("online at shutdown, in hours, returns within the grace", flags(false, false), Kind::In, false,
            {false, false}, "");
        run("online at shutdown, never returns: one offline after the grace", flags(false, false),
            Kind::Unset, false, {false, true, true}, unexpected);
        run("online at shutdown, in hours, never returns", flags(false, false), Kind::In, false,
            {false, true, true}, duringNoStop);
        run("online at shutdown, out of hours, never returns", flags(false, false), Kind::Out, false,
            {false, true, true}, "log");
        // offline at shutdown
        run("offline+announced: nothing on the first pass, online when it returns", flags(true, true),
            Kind::Unset, false, {true, true, false}, "online");
        run("offline, not announced, now in hours: announced on the first pass", flags(true, false),
            Kind::In, false, {true, true, false}, during + " online");
        run("offline after a stop, unset: quiet, also when it returns", flags(true, false), Kind::Unset,
            true, {true, false}, "log");
        run("offline, not announced, out: nothing, quiet return", flags(true, false), Kind::Out, false,
            {true, false}, "log");
        // a registry from an older serve (no flags)
        run("old registry: offline without a stop counts as announced", old(9000, 0), Kind::Unset, false,
            {true, false}, "online");
        run("old registry: offline after a clean stop, unset: quiet", old(9000, 8995), Kind::Unset, true,
            {true, false}, "log");
        run("old registry: offline after a clean stop, now in: announced", old(9000, 8995), Kind::In, true,
            {true, false}, during + " online");
        run("old registry: online at the flush, returns within the grace", old(9990, 0), Kind::Unset, false,
            {false, false}, "");
        run("old registry: online at the flush, never returns", old(9990, 0), Kind::Unset, false,
            {false, true}, unexpected);
        // not in the registry: rebuilt from a thumbnail (registry lost)
        RestoreIn thumb;
        thumb.source = Source::Thumbnails;
        c.expect(restore(flags(true, false)).untilReport && restore(flags(true, true)).untilReport,
                 "restore: offline flags stay offline until a report");
        c.expect(restore(old(9000, 0)).untilReport && restore(old(9000, 8995)).untilReport,
                 "restore: offline old registry stays offline until a report");
        c.expect(restore(thumb).untilReport, "restore: thumbnails stay offline until a report");
        c.expect(!restore(flags(false, false)).untilReport && !restore(old(9990, 0)).untilReport,
                 "restore: online registry states do not wait for a report");
        run("thumbnails, unset, no stop: quiet, quiet return", thumb, Kind::Unset, false,
            {true, true, false}, "log");
        run("thumbnails, unset, after a stop: quiet, quiet return", thumb, Kind::Unset, true,
            {true, false}, "log");
        run("thumbnails, out, no stop: quiet, quiet return", thumb, Kind::Out, false, {true, false}, "log");
        run("thumbnails, out, after a stop: quiet, quiet return", thumb, Kind::Out, true, {true, false}, "log");
        run("thumbnails, in, no stop: announced on the first pass", thumb, Kind::In, false,
            {true, true, false}, during + " online");
        run("thumbnails, in, after a stop: announced on the first pass", thumb, Kind::In, true,
            {true, false}, during + " online");
        run("thumbnails, unset, venue reporting already: quiet return", thumb, Kind::Unset, false,
            {false}, "log");
        // outside: kept across a restart, so clearing the hours still announces
        {
            RestoreIn ri = flags(true, false);
            ri.storedOutside = true;
            Restored r = restore(ri);
            PassOut o = decide(PassIn{true, r.offline, r.announced, Kind::Unset, Kind::Unset, false, r.outside});
            c.expect(o.say == Say::Offline && o.text == Text::Unexpected,
                     "restart: offline that began outside, hours now unset -> unset text");
        }
        {
            PassOut o = decide(PassIn{true, false, false, Kind::Out, Kind::Out, false, false});
            c.expect(o.outside, "decide: going offline out of hours sets outside");
            o = decide(PassIn{false, true, false, Kind::Out, Kind::Out, false, true});
            c.expect(!o.outside, "decide: outside is false once online");
            o = decide(PassIn{true, true, false, Kind::In, Kind::Out, false, true});
            c.expect(o.outside && o.say == Say::Offline, "decide: outside kept while offline");
        }
        // Restored state: watchSilence + decide pass by pass. Serve starts
        // at 1000, --offline-after 60; each {now, lastSeen} pass runs after
        // start. An advancing lastSeen models ingest clearing untilReport.
        auto timed = [&](const string& what, RestoreIn ri, Kind hoursNow, bool afterStop,
                         const vector<pair<int64_t, int64_t>>& passes, const string& want) {
            Restored r = restore(ri);
            bool wasOffline = r.offline, announced = r.announced, outside = r.outside;
            Kind before = Kind::Unset;
            string got;
            bool untilReport = r.untilReport;
            int64_t previous = passes.empty() ? 0 : passes.front().second;
            for (auto [now, lastSeen] : passes) {
                if (lastSeen > previous) untilReport = false;
                previous = lastSeen;
                bool offline = watchSilence(now, lastSeen, 1000, r.grace, 60, untilReport).offline;
                PassOut o = decide(PassIn{offline, wasOffline, announced, hoursNow, before, afterStop, outside});
                if (o.say == Say::Offline) got += "offline:" + to_string((int)o.text) + " ";
                else if (o.say == Say::Online) got += "online ";
                else if (o.say == Say::Log) got += "log ";
                wasOffline = offline;
                announced = o.announced;
                outside = o.outside;
                before = hoursNow;
            }
            if (!got.empty()) got.pop_back();
            c.expect(got == want, "timed restart: " + what + " -> [" + want + "]", "[" + got + "]");
        };
        vector<pair<int64_t, int64_t>> dead = {{1000, 980}, {1050, 980}, {1100, 980}, {1500, 980}};
        vector<pair<int64_t, int64_t>> back5 = {{1000, 980}, {1010, 1005}, {1020, 1018}, {1200, 1198}};
        vector<pair<int64_t, int64_t>> back90 = {{1000, 980}, {1050, 980}, {1095, 1090}, {1200, 1198}};
        for (bool stop : {false, true}) {
            string st = stop ? ", after a stop" : ", no stop";
            timed("unset, venue dead" + st, thumb, Kind::Unset, stop, dead, "");
            timed("out, venue dead" + st, thumb, Kind::Out, stop, dead, "");
            timed("in, venue dead" + st, thumb, Kind::In, stop, dead, during);
            timed("unset, reports after 5 s" + st, thumb, Kind::Unset, stop, back5, "log");
            timed("out, reports after 5 s" + st, thumb, Kind::Out, stop, back5, "log");
            timed("in, reports after 5 s" + st, thumb, Kind::In, stop, back5, during + " online");
            timed("unset, reports after 90 s" + st, thumb, Kind::Unset, stop, back90, "log");
            timed("out, reports after 90 s" + st, thumb, Kind::Out, stop, back90, "log");
            timed("in, reports after 90 s" + st, thumb, Kind::In, stop, back90, during + " online");
            for (int64_t lastSeen : {1000, 999}) {
                string age = lastSeen == 1000 ? ", equal second" : ", one second apart";
                vector<pair<int64_t, int64_t>> young = {
                    {1000, lastSeen}, {1010, lastSeen}, {1070, lastSeen}, {1500, lastSeen}};
                timed("unset, venue dead" + age + st, thumb, Kind::Unset, stop, young, "");
                timed("out, venue dead" + age + st, thumb, Kind::Out, stop, young, "");
                timed("in, venue dead" + age + st, thumb, Kind::In, stop, young, during);
            }
        }
        vector<pair<int64_t, int64_t>> backThenSilent = {{1000, 1000}, {1010, 1005}, {1060, 1005}, {1070, 1005}};
        timed("unset, report clears the flag, then silent", thumb, Kind::Unset, false,
              backThenSilent, "log " + unexpected);
        vector<pair<int64_t, int64_t>> flushedYoung = {{1000, 990}, {1010, 990}, {1070, 990}, {1500, 990}};
        timed("unset, flushed thumbnail stays quiet", flags(true, false), Kind::Unset, false, flushedYoung, "");
        timed("unset, announced offline with a young record stays quiet", flags(true, true), Kind::Unset,
              false, flushedYoung, "");
        auto flushedBack = flushedYoung;
        flushedBack.push_back({1510, 1505});
        timed("unset, announced offline with a young record returns", flags(true, true), Kind::Unset,
              false, flushedBack, "online");
        for (int64_t lastSeen : {980, 1000, 1490}) {
            Silence x = watchSilence(1500, lastSeen, 1000, false, 60, true);
            c.expect(x.offline && !x.real,
                     "watchSilence: untilReport stays offline regardless of lastSeen " + to_string(lastSeen));
        }
        c.expect(watchSilence(1500, 980, 1000, false, 60, false).offline &&
                     !watchSilence(1500, 1490, 1000, false, 60, false).offline,
                 "watchSilence: cleared untilReport follows normal silence rules");

        // What /api/apps shows as "offline" across a restart: the watcher's
        // value (restore + watchSilence), pass by pass. Serve listens at
        // 1000, --offline-after 60; each {now, lastSeen} pass runs after start.
        // An advancing lastSeen models ingest clearing untilReport. The result
        // is one digit per pass (1 = shown offline), then "!" where decide()
        // sends an offline (unset, no stop).
        auto shown = [&](const string& what, RestoreIn ri, const vector<pair<int64_t, int64_t>>& passes,
                         const string& want) {
            Restored r = restore(ri);
            bool wasOffline = r.offline, announced = r.announced, outside = r.outside;
            string got;
            bool untilReport = r.untilReport;
            int64_t previous = passes.empty() ? 0 : passes.front().second;
            for (auto [now, lastSeen] : passes) {
                if (lastSeen > previous) untilReport = false;
                previous = lastSeen;
                bool offline = watchSilence(now, lastSeen, 1000, r.grace, 60, untilReport).offline;
                PassOut o = decide(PassIn{offline, wasOffline, announced, Kind::Unset, Kind::Unset, false, outside});
                got += offline ? "1" : "0";
                if (o.say == Say::Offline) got += "!";
                wasOffline = offline;
                announced = o.announced;
                outside = o.outside;
            }
            c.expect(got == want, "shown offline: " + what + " -> " + want, got);
        };
        RestoreIn online = flags(false, false), offlineAtStop = flags(true, true);
        // last record at 900: silent for longer than --offline-after at listen
        shown("online at stop, returns within the grace: never", online,
              {{1000, 900}, {1030, 900}, {1040, 1035}, {1100, 1095}}, "0000");
        shown("online at stop, never returns: once the grace is over, with the offline", online,
              {{1000, 900}, {1050, 900}, {1060, 900}, {1061, 900}, {1100, 900}}, "0001!1");
        shown("offline at stop: from the first pass until it reports", offlineAtStop,
              {{1000, 900}, {1030, 900}, {1040, 1035}}, "110");
        shown("old registry, offline at the flush: from the first pass", old(9000, 0),
              {{10000, 9000}, {10040, 10035}}, "10");
        shown("thumbnails, young thumbnail: from the first pass until it reports", thumb,
              {{1000, 980}, {1030, 980}, {1040, 1035}}, "110");
        shown("thumbnails, equal second: offline throughout", thumb,
              {{1000, 1000}, {1010, 1000}, {1070, 1000}, {1500, 1000}}, "1111");
        shown("thumbnails, one second apart: offline throughout", thumb,
              {{1000, 999}, {1010, 999}, {1070, 999}, {1500, 999}}, "1111");
        shown("thumbnails, report clears the flag, then silent", thumb, backThenSilent, "1001!");
        shown("flushed thumbnail, young record: offline throughout", flags(true, false), flushedYoung, "1111");
        shown("announced offline, young record: offline throughout", flags(true, true), flushedYoung, "1111");
        shown("announced offline, young record: online only after a report", flags(true, true), flushedBack, "11110");
        // ...and the uptime-kuma beat's plain silence (grace off) in the grace
        c.expect(watchSilence(1030, 900, 1000, false, 60).offline && !watchSilence(1030, 900, 1000, true, 60).offline,
                 "plain silence (kuma) offline while the shown value is in the grace");

        // watchSilence (seconds): serve started at 1000, --offline-after 60
        auto ws = [&](const string& what, int64_t now, int64_t lastSeen, bool grace, bool off, bool real) {
            Silence x = watchSilence(now, lastSeen, 1000, grace, 60);
            c.expect(x.offline == off && x.real == real, "watchSilence: " + what,
                     to_string(x.offline) + " " + to_string(x.real));
        };
        ws("no grace: plain silence", 1030, 900, false, true, false);
        ws("grace: counted from serve start", 1030, 900, true, false, true);
        ws("grace: offline once --offline-after passed since start", 1061, 900, true, true, true);
        ws("grace: a report after the start counts as usual", 1100, 1050, true, false, false);
        ws("grace: silent again after reporting", 1200, 1050, true, true, false);

    }

    if (skipped)
        cout << "SKIP " << skipped << " time-zone checks: this build has no time-zone database" << endl;
    if (c.fails) {
        cerr << "hours-selftest: " << c.fails << " of " << c.checks << " checks failed" << endl;
        return 1;
    }
    cout << "hours-selftest: all " << c.checks << " checks passed" << endl;
    return 0;
}

}  // namespace hours
