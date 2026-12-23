#include "ScheduledHours.h"

#include <cstdio>
#include <iostream>

using namespace std;
using namespace tc;

// Time zones come from C++20 <chrono> (the IANA database: libstdc++ reads
// the system's tzdata, MSVC asks the ICU that ships with Windows 10 1903 and
// later). libc++ (macOS) has no time zone database in its default build yet;
// there every zone counts as unknown, so hours cannot be saved and stored
// ones are unset.
#if defined(_LIBCPP_VERSION)
#  if defined(__cpp_lib_chrono) && __cpp_lib_chrono >= 201907L
#    define AB_HAVE_TZDB 1
#  else
#    define AB_HAVE_TZDB 0
#  endif
#else
#  define AB_HAVE_TZDB 1
#endif

namespace hours {

namespace {

// Day keys by weekday::c_encoding() (0 = Sunday), and in the stored order.
const char* const kByWeekday[7] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat"};
const char* const kWeek[7] = {"mon", "tue", "wed", "thu", "fri", "sat", "sun"};

const char* const kEndAfterStart = "End must be after start. Midnight is 24:00.";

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

bool zoneLoads(const string& name) {
#if AB_HAVE_TZDB
    return findZone(name) != nullptr;
#else
    (void)name;
    return false;
#endif
}

#if AB_HAVE_TZDB
// One day's range out of a normalised week: false when the day is off.
bool dayRange(const Json& week, const char* key, int& from, int& to) {
    auto it = week.find(key);
    if (it == week.end() || !it->is_object()) return false;
    from = parseTime(it->value("from", Json()));
    to = parseTime(it->value("to", Json()));
    return from >= 0 && to > from;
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
        int from = parseTime((*it)["from"]);
        int to = parseTime((*it)["to"]);
        if (from < 0) return string(d) + " from: use HH:MM, two digits each (e.g. 09:05)";
        if (to < 0) return string(d) + " to: use HH:MM, two digits each (e.g. 19:30)";
        if (from >= 1440 || to <= from) return kEndAfterStart;
        normWeek[d] = Json{{"from", formatTime(from)}, {"to", formatTime(to)}};
    }
    // The zone last: a malformed week is reported even with a wrong zone.
    if (!zoneLoads(tz)) return "unknown time zone";
    out = Json{{"tz", tz}, {"week", normWeek}};
    return "";
}

State stateAt(const Json& stored, chrono::system_clock::time_point t) {
    State s;
    if (stored.is_null()) return s;
    Json norm;
    string err = validate(stored, norm);
    if (!err.empty()) {
        s.problem = err == "unknown time zone"
                        ? "time zone '" + stored.value("tz", string()) + "' does not load here"
                        : err;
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
        int nowMin = (int)floor<minutes>(lt - today).count();
        int from = 0, to = 0;
        const char* todayKey = kByWeekday[weekday(today).c_encoding()];
        // Local clock time decides: on a DST day the hour that is skipped
        // simply never comes, the repeated one counts twice.
        if (dayRange(week, todayKey, from, to) && nowMin >= from && nowMin < to) {
            s.kind = Kind::In;
            s.until = formatTime(to);
            return s;
        }
        s.kind = Kind::Out;
        // Next start: later today, then the following 7 days (the same
        // weekday a week on included).
        for (int d = 0; d <= 7; ++d) {
            local_days day = today + days(d);
            const char* key = kByWeekday[weekday(day).c_encoding()];
            if (!dayRange(week, key, from, to)) continue;
            if (d == 0 && nowMin >= from) continue;   // today's start has passed
            local_seconds start = local_seconds(day) + minutes(from);
            // A start the DST change skips begins when the clock jumps past
            // it; a repeated one at its first occurrence still ahead.
            local_info info = tz->get_info(start);
            sys_seconds at;
            if (info.result == local_info::nonexistent) {
                at = info.first.end;
            } else {
                at = sys_seconds((start - info.first.offset).time_since_epoch());
                if (info.result == local_info::ambiguous && at <= now)
                    at = sys_seconds((start - info.second.offset).time_since_epoch());
            }
            if (at <= now) continue;
            s.next = NextFrom{(int64_t)at.time_since_epoch().count(), key, formatTime(from), d == 0};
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

Json nextFromJson(const NextFrom& n) {
    return Json{{"unix", n.unixSec}, {"day", n.day}, {"time", n.time}, {"today", n.today}};
}

// --- selftest ---------------------------------------------------------------

namespace {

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
    if (s.kind == Kind::In) r += " until " + s.until;
    if (s.next) r += " next " + nextFromJson(*s.next).dump();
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
    auto rejects = [&](const string& what, const Json& in, const string& want = "") {
        Json out;
        string err = validate(in, out);
        c.expect(!err.empty() && (want.empty() || err == want), "rejects " + what,
                 err.empty() ? "accepted" : err);
    };
    auto accepts = [&](const string& what, const Json& in) {
        Json out;
        string err = validate(in, out);
        c.expect(err.empty(), "accepts " + what, err);
        return out;
    };
    auto day = [](const char* from, const char* to) { return Json{{"from", from}, {"to", to}}; };
    auto withDay = [&](const char* key, Json v) {
        return Json{{"tz", "Asia/Tokyo"}, {"week", Json{{key, v}}}};
    };
    const string kEnd = kEndAfterStart;

    // --- validation
    rejects("a string", Json("x"));
    rejects("an array", Json::array());
    rejects("an unknown top-level key", Json{{"tz", "UTC"}, {"week", Json::object()}, {"x", 1}});
    rejects("a missing tz", Json{{"week", Json::object()}});
    rejects("a tz that is not a string", Json{{"tz", 9}, {"week", Json::object()}});
    rejects("an unknown zone", Json{{"tz", "Nowhere/City"}, {"week", Json::object()}},
            "unknown time zone");
    rejects("a missing week", Json{{"tz", "UTC"}});
    rejects("a week that is not an object", Json{{"tz", "UTC"}, {"week", Json::array()}});
    rejects("an unknown day key", withDay("mo", day("09:00", "10:00")));
    rejects("a day that is a string", withDay("mon", Json("09:00-10:00")));
    rejects("a day that is an array", withDay("mon", Json::array()));
    rejects("a day without to", withDay("mon", Json{{"from", "09:00"}}));
    rejects("a day with an extra key", withDay("mon", Json{{"from", "09:00"}, {"to", "10:00"}, {"x", 1}}));
    rejects("from 9:05", withDay("mon", day("9:05", "10:00")));
    rejects("from 09:5", withDay("mon", day("09:5", "10:00")));
    rejects("from 09:60", withDay("mon", day("09:60", "10:00")));
    rejects("from 25:00", withDay("mon", day("25:00", "26:00")));
    rejects("from 09-05", withDay("mon", day("09-05", "10:00")));
    rejects("a number as from", withDay("mon", Json{{"from", 905}, {"to", "10:00"}}));
    rejects("to 24:01", withDay("mon", day("09:00", "24:01")));
    rejects("to 24:30", withDay("mon", day("09:00", "24:30")));
    rejects("from 24:00", withDay("mon", day("24:00", "24:00")), kEnd);
    rejects("to 00:00", withDay("mon", day("22:00", "00:00")), kEnd);
    rejects("to equal to from", withDay("mon", day("10:00", "10:00")), kEnd);
    rejects("to before from (across midnight)", withDay("mon", day("22:00", "02:00")), kEnd);
#if AB_HAVE_TZDB   // without a zone database every zone is unknown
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

    auto at = [&](const string& what, const Json& stored, chrono::system_clock::time_point t,
                  const string& want) {
        string got = describe(stateAt(stored, t));
        c.expect(got == want, what + " -> " + want, got);
    };
    auto nextJ = [](int64_t sec, const char* d, const char* tm, bool today) {
        return nextFromJson(NextFrom{sec, d, tm, today}).dump();
    };

    // --- in / out at the boundaries (Asia/Tokyo is UTC+9, no DST)
    // 2026-12-28 is a Monday.
    Json mon = withDay("mon", day("09:05", "19:30"));
    int64_t mon0905 = unixOf(utc(2026, 12, 28, 0, 5));
    at("unset (null)", Json(), utc(2026, 12, 28, 3, 0), "unset");
    at("one second before from", mon, utc(2026, 12, 28, 0, 4, 59),
       "out next " + nextJ(mon0905, "mon", "09:05", true));
    at("from is inclusive", mon, utc(2026, 12, 28, 0, 5), "in until 19:30");
    at("one second before to", mon, utc(2026, 12, 28, 10, 29, 59), "in until 19:30");
    at("to is exclusive; next start a week on", mon, utc(2026, 12, 28, 10, 30),
       "out next " + nextJ(mon0905 + 7 * 86400, "mon", "09:05", false));
    at("week wrap: Sunday evening -> Monday", mon, utc(2026, 12, 27, 11, 0),
       "out next " + nextJ(mon0905, "mon", "09:05", false));
    // Back to back: Monday 18:00-24:00, Tuesday 00:00-02:00.
    Json b2b = Json{{"tz", "Asia/Tokyo"},
                    {"week", Json{{"mon", day("18:00", "24:00")}, {"tue", day("00:00", "02:00")}}}};
    at("24:00: last second of the day", b2b, utc(2026, 12, 28, 14, 59, 59), "in until 24:00");
    at("24:00 -> 00:00 the next day", b2b, utc(2026, 12, 28, 15, 0), "in until 02:00");
    at("after the back-to-back pair", b2b, utc(2026, 12, 28, 17, 0),
       "out next " + nextJ(unixOf(utc(2027, 1, 4, 9, 0)), "mon", "18:00", false));
    at("an all-null week: out, no next start", Json{{"tz", "UTC"}, {"week", Json::object()}},
       utc(2026, 12, 28, 3, 0), "out");
    at("unknown zone at run time: unset", Json{{"tz", "Nowhere/City"}, {"week", Json::object()}},
       utc(2026, 12, 28, 3, 0), "unset problem: time zone 'Nowhere/City' does not load here");

    // --- DST, Europe/Rome. Spring: 2026-03-29 (Sunday) 02:00 CET -> 03:00
    // CEST at 01:00 UTC; 02:30 does not exist that day.
    Json spring = Json{{"tz", "Europe/Rome"}, {"week", Json{{"sun", day("02:30", "05:00")}}}};
    int64_t jump = unixOf(utc(2026, 3, 29, 1, 0));
    at("spring: before the skipped start", spring, utc(2026, 3, 29, 0, 30),
       "out next " + nextJ(jump, "sun", "02:30", true));
    at("spring: one second before the jump", spring, utc(2026, 3, 29, 0, 59, 59),
       "out next " + nextJ(jump, "sun", "02:30", true));
    at("spring: in from the jump (03:00 CEST)", spring, utc(2026, 3, 29, 1, 0), "in until 05:00");
    at("spring: to in CEST (05:00 = 03:00 UTC)", spring, utc(2026, 3, 29, 3, 0),
       "out next " + nextJ(unixOf(utc(2026, 4, 5, 0, 30)), "sun", "02:30", false));
    // Autumn: 2026-10-25 (Sunday) 03:00 CEST -> 02:00 CET at 01:00 UTC;
    // 02:30 happens twice (00:30 and 01:30 UTC).
    Json autumn = Json{{"tz", "Europe/Rome"}, {"week", Json{{"sun", day("02:30", "04:00")}}}};
    at("autumn: start at its first occurrence", autumn, utc(2026, 10, 25, 0, 0),
       "out next " + nextJ(unixOf(utc(2026, 10, 25, 0, 30)), "sun", "02:30", true));
    at("autumn: in at the first 02:30", autumn, utc(2026, 10, 25, 0, 30), "in until 04:00");
    at("autumn: the repeated 02:15 CET is before from again", autumn, utc(2026, 10, 25, 1, 15),
       "out next " + nextJ(unixOf(utc(2026, 10, 25, 1, 30)), "sun", "02:30", true));
    at("autumn: to in CET (04:00 = 03:00 UTC)", autumn, utc(2026, 10, 25, 2, 59, 59), "in until 04:00");
    at("autumn: out at 04:00 CET", autumn, utc(2026, 10, 25, 3, 0),
       "out next " + nextJ(unixOf(utc(2026, 11, 1, 1, 30)), "sun", "02:30", false));
#else
    cout << "hours-selftest: no time zone database in this build; zone cases skipped" << endl;
#endif

    if (c.fails) {
        cerr << "hours-selftest: " << c.fails << " of " << c.checks << " checks failed" << endl;
        return 1;
    }
    cout << "hours-selftest: all " << c.checks << " checks passed" << endl;
    return 0;
}

}  // namespace hours
