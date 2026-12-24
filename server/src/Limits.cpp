#include "Limits.h"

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
    localtime_s(&local, &tt);
#else
    localtime_r(&tt, &local);
#endif
    char buf[40];
    strftime(buf, sizeof(buf), fmt, &local);
    return buf;
}

}  // namespace

string dropDate(chrono::system_clock::time_point now, int days) {
    return days > 0 ? fmtTimePoint(now - chrono::hours(24) * days, "%Y-%m-%d") : "";
}

string dropStamp(chrono::system_clock::time_point now, int days) {
    return days > 0 ? fmtTimePoint(now - chrono::hours(24) * days, "%Y%m%d-%H%M%S") : "";
}

string hourlyBefore(chrono::system_clock::time_point now, int hours) {
    return fmtTimePoint(now - chrono::hours(hours), "%Y%m%d-%H%M%S");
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
    int checks = 0, fails = 0;
    void expect(bool ok, const string& what, const string& got = "") {
        ++checks;
        if (!ok) {
            ++fails;
            cerr << "FAIL " << what << (got.empty() ? "" : " (got " + got + ")") << endl;
        }
    }
};

// TZ is UTC in the selftest, including builds without C++20 calendar support.
chrono::system_clock::time_point utc(int y, int mo, int d, int h, int mi) {
    tm t{};
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    return chrono::system_clock::from_time_t(mktime(&t));
}

}  // namespace

int cmdSelftest(const vector<string>& args) {
    if (!args.empty()) {
        cerr << "usage: anchorbolt-server limits-selftest" << endl;
        return 2;
    }
#ifdef _WIN32
    _putenv_s("TZ", "UTC0");
    _tzset();
#else
    setenv("TZ", "UTC0", 1);
    tzset();
#endif
    Check c;
    auto now = utc(2026, 3, 1, 10, 0);
    auto cutoff = [&](chrono::system_clock::time_point t, int days,
                      const string& date, const string& stamp) {
        c.expect(dropDate(t, days) == date, "dropDate " + to_string(days), dropDate(t, days));
        c.expect(dropStamp(t, days) == stamp, "dropStamp " + to_string(days), dropStamp(t, days));
    };
    cutoff(now, 0, "", "");
    cutoff(now, 1, "2026-02-28", "20260228-100000");
    cutoff(now, 2, "2026-02-27", "20260227-100000");
    cutoff(now, 90, "2025-12-01", "20251201-100000");
    cutoff(utc(2027, 1, 1, 0, 30), 1, "2026-12-31", "20261231-003000");
    c.expect(hourlyBefore(now, 0) == "20260301-100000", "hourlyBefore 0");
    c.expect(hourlyBefore(now, 24) == "20260228-100000", "hourlyBefore 24");
    c.expect(hourlyBefore(now, 48) == "20260227-100000", "hourlyBefore 48");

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

    if (c.fails) {
        cerr << "limits-selftest: " << c.fails << " of " << c.checks << " checks failed" << endl;
        return 1;
    }
    cout << "limits-selftest: all " << c.checks << " checks passed" << endl;
    return 0;
}

}  // namespace limits
