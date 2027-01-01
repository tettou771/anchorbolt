#include "LogDayCap.h"

#include <algorithm>
#include <iomanip>
#include <locale>
#include <sstream>
#include <stdexcept>

using namespace std;
using tc::Json;

namespace logcap {

void add(Dropped& to, const Dropped& from) {
    if (!from.lines) return;
    if (!to.lines) { to.from = from.from; to.to = from.to; }
    else { to.from = min(to.from, from.from); to.to = max(to.to, from.to); }
    to.lines += from.lines;
    to.bytes += from.bytes;
}

Dropped totals(const Day& day) {
    Dropped out;
    add(out, day.app);
    add(out, day.sup);
    return out;
}

bool full(const Day& day, uint64_t limit) {
    return limit && limit <= day.limit && (day.app.full || day.sup.full);
}

optional<Day> roll(State& st, const string& date) {
    if (st.day.date == date) return nullopt;
    optional<Day> abandoned;
    if (totals(st.day).lines) {
        abandoned = st.ended;
        st.ended = st.day;
    }
    st.day = {};
    st.day.date = date;
    return abandoned;
}

Plan plan(const State& st, const string& src, const string& at, int64_t now,
          const vector<uint64_t>& sizes, uint64_t posSize, uint64_t fileSize, uint64_t limit) {
    Plan p;
    p.next = st;
    if (sizes.empty()) return p;
    auto& day = p.next.day;
    bool reopening = (day.app.full || day.sup.full) && day.limit && (!limit || limit > day.limit);
    if (reopening) {
        day.app.full = day.sup.full = false;
        day.since = 0;
        day.limit = limit;
    }
    bool closed = (src == "app" ? day.app : day.sup).full;
    uint64_t available = 0;
    if (limit) {
        uint64_t ceiling = limit + (src == "sup" ? kMiB : 0);
        if (ceiling > fileSize) available = ceiling - fileSize;
    }
    if (!closed || !limit) {
        uint64_t used = posSize;
        for (uint64_t size : sizes) {
            if (limit && (used > available || size > available - used)) break;
            used += size;
            ++p.stored;
        }
    }
    p.reopened = reopening && p.stored;
    auto& dropped = src == "app" ? day.app : day.sup;
    p.lines = sizes.size() - p.stored;
    for (size_t i = p.stored; i < sizes.size(); ++i) p.bytes += sizes[i];
    if (p.lines) {
        p.closes = !dropped.full;
        if (p.closes) {
            if (!day.app.full && !day.sup.full) day.since = now;
            day.limit = limit;
            dropped.full = true;
        }
        add(dropped, Dropped{false, p.lines, p.bytes, at, at});
        p.alert = p.next.alerted != day.date;
        if (p.alert) p.next.alerted = day.date;
    }
    return p;
}

string countText(uint64_t n) {
    string s = to_string(n);
    for (int i = (int)s.size() - 3; i > 0; i -= 3) s.insert(i, ",");
    return s;
}

string amountText(uint64_t bytes) {
    ostringstream out;
    out.imbue(locale::classic());
    out << fixed << setprecision(1) << (double)bytes / (bytes < kMiB ? 1024 : kMiB)
        << (bytes < kMiB ? " KB" : " MB");
    return out.str();
}

string limitText(uint64_t bytes) {
    return bytes % kMiB == 0 ? to_string(bytes / kMiB) + " MB" : amountText(bytes);
}

string zoneText(const string& abbreviation, const string& offset) {
    if (offset.size() != 5 || (offset[0] != '+' && offset[0] != '-') ||
        !all_of(offset.begin() + 1, offset.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return "server time";
    if (offset.substr(1) == "0000") return "UTC";
    // TZ=UTC-9 names a zone "UTC" that is nine hours ahead of it.
    if (abbreviation != "UTC" && abbreviation != "GMT" && abbreviation.size() >= 3 && abbreviation.size() <= 5 &&
        all_of(abbreviation.begin(), abbreviation.end(), [](char c) { return c >= 'A' && c <= 'Z'; }))
        return abbreviation;
    return "UTC" + offset.substr(0, 3) + ":" + offset.substr(3);
}

namespace {
Json droppedJson(const Dropped& d) {
    return {{"full", d.full}, {"lines", d.lines}, {"bytes", d.bytes}, {"from", d.from}, {"to", d.to}};
}
Json dayJson(const Day& d) {
    return {{"date", d.date}, {"limit", d.limit}, {"since", d.since},
            {"app", droppedJson(d.app)}, {"sup", droppedJson(d.sup)}};
}
bool dateValid(const string& s) {
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') return false;
    for (size_t i = 0; i < s.size(); ++i)
        if (i != 4 && i != 7 && (s[i] < '0' || s[i] > '9')) return false;
    int year = stoi(s.substr(0, 4)), month = stoi(s.substr(5, 2)), day = stoi(s.substr(8, 2));
    if (month < 1 || month > 12 || day < 1) return false;
    const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    return day <= days[month - 1] + (month == 2 && leap ? 1 : 0);
}
bool timeValid(const string& s) {
    if (s.size() != 8 || s[2] != ':' || s[5] != ':') return false;
    for (size_t i = 0; i < s.size(); ++i)
        if (i != 2 && i != 5 && (s[i] < '0' || s[i] > '9')) return false;
    return s.substr(0, 2) <= "23" && s.substr(3, 2) <= "59" && s.substr(6, 2) <= "59";
}
uint64_t number(const Json& j, const char* key) {
    const auto& v = j.at(key);
    if (!v.is_number_integer() || (v.is_number_integer() && !v.is_number_unsigned() && v.get<int64_t>() < 0))
        throw invalid_argument("count");
    return v.get<uint64_t>();
}
Dropped readDropped(const Json& j) {
    Dropped d;
    d.full = j.at("full").get<bool>();
    d.lines = number(j, "lines"); d.bytes = number(j, "bytes");
    d.from = j.at("from").get<string>(); d.to = j.at("to").get<string>();
    if (d.lines ? !timeValid(d.from) || !timeValid(d.to) : d.full || d.bytes || !d.from.empty() || !d.to.empty())
        throw invalid_argument("drops");
    return d;
}
Day readDay(const Json& j) {
    Day d;
    d.date = j.at("date").get<string>();
    if (!dateValid(d.date)) throw invalid_argument("date");
    d.limit = number(j, "limit");
    d.since = (int64_t)number(j, "since");
    if (d.since < 0) throw invalid_argument("since");
    d.app = readDropped(j.at("app")); d.sup = readDropped(j.at("sup"));
    return d;
}
Json marker(const Day& d, const string& kind, const string& at, const string& text) {
    auto t = totals(d);
    return {{"at", at}, {"src", "sup"}, {"text", text},
            {"cap", {{"kind", kind}, {"day", d.date}, {"limit", d.limit}, {"lines", t.lines}, {"bytes", t.bytes}}}};
}
}

Json toJson(const State& st) {
    if (!totals(st.day).lines && !st.ended && st.alerted.empty()) return nullptr;
    Json j = dayJson(st.day);
    j["alerted"] = st.alerted;
    if (st.ended) j["ended"] = dayJson(*st.ended);
    return j;
}

State fromJson(const Json& j) {
    try {
        State st;
        st.day = readDay(j);
        st.alerted = j.at("alerted").get<string>();
        if (!st.alerted.empty() && !dateValid(st.alerted)) return {};
        if (j.contains("ended")) st.ended = readDay(j.at("ended"));
        return st;
    } catch (...) { return {}; }
}

Json reached(const Plan& p, const string& src, const string& at) {
    const auto& d = p.next.day;
    Json row = marker(d, "reached", at, "[server] daily log limit reached (" + limitText(d.limit) + "): " +
                      (src == "app" ? "app" : "supervisor") + " lines after this are not stored today");
    row["cap"]["src"] = src;
    row["cap"]["lines"] = p.lines;
    row["cap"]["bytes"] = p.bytes;
    return row;
}

Json again(const Day& day, const string& at) {
    auto t = totals(day);
    return marker(day, "again", at, "[server] storing log lines again (" +
                  (day.limit ? "limit now " + limitText(day.limit) : "no limit now") + "); " +
                  countText(t.lines) + (t.lines == 1 ? " line (" : " lines (") + amountText(t.bytes) + ") not stored");
}

void reopen(Day& day) {
    day.app.full = day.sup.full = false;
    day.since = 0;
}

Json cleared(const Day& day, const string& at, const string& by, uint64_t bytes, uint64_t lines) {
    Json row = marker(day, "clear", at, "[server] today's log was cleared by " + by + ": " +
                      amountText(bytes) + ", " + countText(lines) + (lines == 1 ? " line" : " lines"));
    row["cap"]["cleared"] = {{"bytes", bytes}, {"lines", lines}};
    return row;
}

Json total(const Day& day) {
    auto t = totals(day);
    Json row = marker(day, "total", "23:59:59", "[server] " + countText(t.lines) +
                      (t.lines == 1 ? " line (" : " lines (") + amountText(t.bytes) + ") " +
                      (t.lines == 1 ? "was" : "were") + " not stored on this day, " + t.from + "-" + t.to +
                      ": daily log limit " + limitText(day.limit));
    row["cap"]["from"] = t.from; row["cap"]["to"] = t.to;
    return row;
}

Json notStored(const Day& day) {
    auto t = totals(day);
    if (!t.lines) return nullptr;
    return {{"lines", t.lines}, {"bytes", t.bytes}, {"from", t.from}, {"to", t.to}, {"limitBytes", day.limit}};
}

void readMarker(State& st, const Json& row, int64_t now) {
    try {
        const auto& c = row.at("cap");
        string kind = c.at("kind").get<string>(), date = c.at("day").get<string>();
        string at = row.at("at").get<string>();
        uint64_t limit = number(c, "limit"), lines = number(c, "lines"), bytes = number(c, "bytes");
        if (!dateValid(date) || !timeValid(at)) return;
        if (kind == "total") {
            if (st.ended && st.ended->date == date) st.ended.reset();
            if (st.day.date == date) { st.day = {}; st.day.date = date; }
            return;
        }
        string src;
        if (kind == "reached") {
            src = c.at("src").get<string>();
            if ((src != "app" && src != "sup") || !lines) return;
        } else if (kind != "again" && kind != "clear") return;
        roll(st, date);
        auto& d = st.day;
        if (kind == "again" || kind == "clear" || (kind == "reached" && (!d.limit || limit > d.limit)))
            reopen(d);
        d.limit = limit;
        if (kind == "reached") {
            if (!d.app.full && !d.sup.full) d.since = now;
            auto& drop = src == "app" ? d.app : d.sup;
            drop.full = true;
            add(drop, Dropped{false, lines, bytes, at, at});
            st.alerted = date;
        } else {
            if (lines) st.alerted = date;
            auto t = totals(d);
            if (lines > t.lines) add(d.app, Dropped{false, lines - t.lines, bytes > t.bytes ? bytes - t.bytes : 0,
                                                  t.from.empty() ? at : t.from, at});
        }
    } catch (...) {}
}

}  // namespace logcap
