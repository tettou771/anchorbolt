#include "StoreLimits.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <stdexcept>

using namespace std;

namespace limits {

Retention resolve(Retention r) {
    if (r.logDays == -1) r.logDays = r.keepDays;
    if (r.heartbeatDays == -1) r.heartbeatDays = r.keepDays;
    if (r.eventDays == -1) r.eventDays = r.keepDays;
    if (r.imageDays == -1) r.imageDays = r.keepDays;
    return r;
}

int daysForPrefix(const string& prefix, const Retention& r) {
    if (prefix == "log-") return r.logDays;
    if (prefix == "heartbeat-") return r.heartbeatDays;
    if (prefix == "alert-") return r.eventDays;
    return 0;  // not a daily JSONL kind
}

namespace {

string fmtTimePoint(chrono::system_clock::time_point t, const char* fmt) {
    time_t tt = chrono::system_clock::to_time_t(t);
    tm local{};
#ifdef _WIN32
    if (localtime_s(&local, &tt) != 0) return "";
#else
    if (!localtime_r(&tt, &local)) return "";
#endif
    char buf[40];
    if (strftime(buf, sizeof(buf), fmt, &local) == 0) return "";
    return buf;
}

}  // namespace

string dropDate(chrono::system_clock::time_point now, int days) {
    if (days <= 0) return "";
    auto cutoff = now - chrono::hours(24) * days;
    // Use the same no-cutoff rule on POSIX and Windows, including the epoch.
    if (chrono::system_clock::to_time_t(cutoff) <= 0) return "";
    return fmtTimePoint(cutoff, "%Y-%m-%d");
}

string dropStamp(chrono::system_clock::time_point now, int days) {
    if (days <= 0) return "";
    auto cutoff = now - chrono::hours(24) * days;
    if (chrono::system_clock::to_time_t(cutoff) <= 0) return "";
    return fmtTimePoint(cutoff, "%Y%m%d-%H%M%S");
}

string hourlyBefore(chrono::system_clock::time_point now, int hours) {
    auto cutoff = now - chrono::hours(hours);
    if (chrono::system_clock::to_time_t(cutoff) <= 0) return "";
    return fmtTimePoint(cutoff, "%Y%m%d-%H%M%S");
}

string thumbWindowText(int thumbFullHours, int imageDays) {
    if (thumbFullHours == 0) return "Thumbnails are kept one per hour.";
    if (imageDays > 0 && imageDays * 24 <= thumbFullHours)
        return "All thumbnails of the last " + to_string(imageDays * 24) + "h are kept.";
    return "Recent " + to_string(thumbFullHours) + "h is complete; older thins to one per hour.";
}

bool parseCount(const string& text, int lo, int hi, int& out) {
    // stoi accepts leading whitespace and signs; these options accept digits only.
    if (text.empty() || !all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return false;
    try {
        size_t used = 0;
        int n = stoi(text, &used);
        if (used != text.size() || n < lo || n > hi) return false;
        out = n;
        return true;
    } catch (const exception&) {
        return false;
    }
}

// --- selftest ---------------------------------------------------------------

namespace {

struct Check {
    int checks = 0, fails = 0, skipped = 0;
    void expect(bool ok, const string& what, const string& got = "") {
        ++checks;
        if (!ok) {
            ++fails;
            cerr << "FAIL " << what << (got.empty() ? "" : " (got " + got + ")") << endl;
        }
    }
};

// Restore the caller's timezone on success, failure, and usage-error returns.
struct SavedTimezone {
    bool wasSet;
    string value;
    SavedTimezone() {
        const char* tz = getenv("TZ");
        wasSet = tz != nullptr;
        if (wasSet) value = tz;
    }
    static void set(const char* value) {
#ifdef _WIN32
        _putenv_s("TZ", value ? value : "");
        _tzset();
#else
        if (value) setenv("TZ", value, 1);
        else unsetenv("TZ");
        tzset();
#endif
    }
    ~SavedTimezone() { set(wasSet ? value.c_str() : nullptr); }
};

// UTC-only conversion, independent of TZ even during the DST cases.
chrono::system_clock::time_point utc(int y, int mo, int d, int h, int mi, int s = 0) {
    tm t{};
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    t.tm_sec = s;
#ifdef _WIN32
    return chrono::system_clock::from_time_t(_mkgmtime(&t));
#else
    return chrono::system_clock::from_time_t(timegm(&t));
#endif
}

}  // namespace

int cmdSelftest(const vector<string>& args) {
    SavedTimezone savedTimezone;
    if (!args.empty()) {
        cerr << "usage: anchorbolt-server limits-selftest" << endl;
        return 2;
    }
    SavedTimezone::set("UTC0");
    Check c;
    auto now = utc(2026, 3, 1, 10, 0);
    auto cutoff = [&](chrono::system_clock::time_point t, int days,
                      const string& date, const string& stamp) {
        c.expect(dropDate(t, days) == date, "dropDate " + to_string(days), dropDate(t, days));
        c.expect(dropStamp(t, days) == stamp, "dropStamp " + to_string(days), dropStamp(t, days));
    };
    cutoff(now, 0, "", "");
    cutoff(now, -1, "", "");
    cutoff(now, 36500, "", "");  // 100 years back is before the epoch.
    cutoff(utc(1970, 1, 2, 0, 0), 1, "", "");  // Exactly epoch second 0.
    cutoff(utc(1970, 1, 2, 0, 0, 1), 1, "1970-01-01", "19700101-000001");
    cutoff(utc(1970, 1, 3, 0, 0, 1), 1, "1970-01-02", "19700102-000001");
    cutoff(now, 1, "2026-02-28", "20260228-100000");
    cutoff(now, 2, "2026-02-27", "20260227-100000");
    cutoff(now, 90, "2025-12-01", "20251201-100000");
    cutoff(utc(2027, 1, 1, 0, 30), 1, "2026-12-31", "20261231-003000");
    c.expect(hourlyBefore(now, 0) == "20260301-100000", "hourlyBefore 0");
    c.expect(hourlyBefore(now, 24) == "20260228-100000", "hourlyBefore 24");
    c.expect(hourlyBefore(now, 48) == "20260227-100000", "hourlyBefore 48");
    auto midnight = utc(2026, 3, 1, 0, 0);
    cutoff(midnight, 1, "2026-02-28", "20260228-000000");
    cutoff(midnight - chrono::seconds(1), 1, "2026-02-27", "20260227-235959");
    c.expect(hourlyBefore(midnight, 24) == "20260228-000000", "hourlyBefore at midnight");
    // A window reaching before the epoch never reaches the local-time
    // conversion (MSVC refuses negative time_t): no thinning.
    c.expect(hourlyBefore(utc(1970, 1, 2, 0, 0), 48).empty(), "pre-epoch hourly cutoff");
#ifndef _WIN32
    // A full buffer gives "" (POSIX only: MSVC may treat it as an invalid parameter).
    c.expect(fmtTimePoint(now, string(40, 'x').c_str()).empty(), "format buffer exhaustion");
#else
    c.skipped += 1;
#endif

    c.expect(thumbWindowText(0, 90) == "Thumbnails are kept one per hour.", "zero full window");
    c.expect(thumbWindowText(48, 1) == "All thumbnails of the last 24h are kept.", "life below full window");
    c.expect(thumbWindowText(24, 1) == "All thumbnails of the last 24h are kept.", "life equals full window");
    c.expect(thumbWindowText(48, 0) == "Recent 48h is complete; older thins to one per hour.",
             "unlimited image life");
    c.expect(thumbWindowText(24, 90) == "Recent 24h is complete; older thins to one per hour.",
             "default thumbnail window text");

    for (int days : {90, 0}) {
        Retention r;
        r.keepDays = days;
        r = resolve(r);
        c.expect(r.logDays == days && r.heartbeatDays == days && r.eventDays == days && r.imageDays == days,
                 "all omitted kinds use keepDays " + to_string(days));
        c.expect(r.thumbFullHours == 24, "default complete window");
    }
    Retention a;
    a.logDays = 3;
    a.eventDays = 0;
    a.keepDays = 10;
    Retention b;
    b.keepDays = 10;
    b.eventDays = 0;
    b.logDays = 3;
    a = resolve(a);
    b = resolve(b);
    c.expect(a.logDays == 3 && a.eventDays == 0 && a.heartbeatDays == 10 && a.imageDays == 10,
             "given kinds win, including forever");
    c.expect(a.logDays == b.logDays && a.heartbeatDays == b.heartbeatDays &&
             a.eventDays == b.eventDays && a.imageDays == b.imageDays, "resolution ignores assignment order");
    Retention r{90, 2, 5, 10, 3, 48};
    c.expect(daysForPrefix("log-", r) == 2, "log prefix");
    c.expect(daysForPrefix("heartbeat-", r) == 5, "heartbeat prefix");
    c.expect(daysForPrefix("alert-", r) == 10, "event prefix");
    c.expect(daysForPrefix("other-", r) == 0, "unknown prefix has no cutoff");
    r = resolve(r);
    c.expect(r.keepDays == 90 && r.imageDays == 3 && r.thumbFullHours == 48,
             "resolution preserves base, image days and complete hours");

    for (const string text : {"0", "1", "36500"}) {
        int n = -1;
        c.expect(parseCount(text, 0, 36500, n) && n == stoi(text), "accept days '" + text + "'");
    }
    for (const string text : {"", "abc", "5x", " 5", "-1", "36501", "99999999999", "+5", "5 "}) {
        int n = -1;
        c.expect(!parseCount(text, 0, 36500, n) && n == -1, "reject days '" + text + "'");
    }
    for (const string text : {"0", "24", "48", "8760"}) {
        int n = -1;
        c.expect(parseCount(text, 0, 8760, n) && n == stoi(text), "accept hours '" + text + "'");
    }
    int n = -1;
    c.expect(!parseCount("8761", 0, 8760, n), "reject hours above limit");
    c.expect(!parseCount("9000", 0, 8760, n), "reject hours 9000");

    // With days 1, D is dropped only when D < local date(now - 24h).
    c.expect(string("2026-03-01") >= dropDate(now, 1), "today is kept with days 1");
    c.expect(string("2026-02-28") == dropDate(now, 1), "yesterday is kept at the cutoff date");
    c.expect(string("2026-02-27") < dropDate(now, 1), "day before yesterday is dropped with days 1");
    c.expect(string("2026-02-28") < dropDate(now + chrono::hours(24), 1),
             "yesterday is dropped after the cutoff advances a day");

    struct DstCase {
        int month, day, hour, minute;
        const char* date;
        const char* stamp;
        int hours;
        const char* hourly;
    };
    const DstCase dstCases[] = {
        // Nov 1 23:30 EST - 24h = Nov 1 00:30 EDT (04:30 UTC), same local date.
        {11, 2, 4, 30, "2026-11-01", "20261101-003000", 24, "20261101-003000"},
        // Mar 9 00:30 EDT - 24h = Mar 7 23:30 EST (Mar 8 04:30 UTC), two dates back.
        {3, 9, 4, 30, "2026-03-07", "20260307-233000", 24, "20260307-233000"},
        // Mar 8 01:30 EST - 24h = Mar 7 01:30 EST (06:30 UTC), before the jump.
        {3, 8, 6, 30, "2026-03-07", "20260307-013000", 24, "20260307-013000"},
        // Mar 8 03:30 EDT - 24h = Mar 7 02:30 EST (07:30 UTC).
        // Minus 1h = Mar 8 01:30 EST (06:30 UTC); 02:30 local is skipped.
        {3, 8, 7, 30, "2026-03-07", "20260307-023000", 1, "20260308-013000"},
        // First Nov 1 01:30 (EDT) - 24h = Oct 31 01:30 EDT (05:30 UTC).
        {11, 1, 5, 30, "2026-10-31", "20261031-013000", 24, "20261031-013000"},
        // Second Nov 1 01:30 (EST) - 24h = Oct 31 02:30 EDT (06:30 UTC).
        // Minus 1h = first Nov 1 01:30 EDT (05:30 UTC), the repeated local hour.
        {11, 1, 6, 30, "2026-10-31", "20261031-023000", 1, "20261101-013000"},
    };
#ifndef _WIN32
    // Explicit US DST rules make this independent of installed zone data.
    const char* dstZone = "EST5EDT,M3.2.0,M11.1.0";
    SavedTimezone::set(dstZone);
    auto zoneMatches = [](int month, int day, int hour, bool dst) {
        time_t tt = chrono::system_clock::to_time_t(utc(2026, month, day, 12, 0));
        tm local{};
        if (!localtime_r(&tt, &local)) return false;
        return local.tm_year == 126 && local.tm_mon == month - 1 && local.tm_mday == day &&
               local.tm_hour == hour && local.tm_min == 0 && local.tm_sec == 0 &&
               (dst ? local.tm_isdst > 0 : local.tm_isdst == 0);
    };
    if (zoneMatches(7, 1, 8, true) && zoneMatches(1, 15, 7, false)) {
        for (const auto& test : dstCases) {
            auto instant = utc(2026, test.month, test.day, test.hour, test.minute);
            cutoff(instant, 1, test.date, test.stamp);
            string got = hourlyBefore(instant, test.hours);
            c.expect(got == test.hourly, "DST hourlyBefore " + to_string(test.hours), got);
        }
    } else {
        const int skipped = 3 * (sizeof(dstCases) / sizeof(dstCases[0]));
        c.skipped += skipped;
        cout << "limits-selftest: skipping " << skipped << " DST checks: TZ rules '"
             << dstZone << "' did not take effect on this host" << endl;
    }
#else
    c.skipped += 3 * (sizeof(dstCases) / sizeof(dstCases[0]));
#endif

    if (c.fails) {
        cerr << "limits-selftest: " << c.fails << " of " << c.checks << " checks failed" << endl;
        return 1;
    }
    cout << "limits-selftest: all " << c.checks << " checks passed";
    if (c.skipped) cout << " (" << c.skipped << " skipped on this platform)";
    cout << endl;
    return 0;
}

}  // namespace limits
