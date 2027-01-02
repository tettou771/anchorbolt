#include "PastDays.h"
#include "ServeInternal.h"

#include <algorithm>
#include <functional>
#include <set>
#include <sstream>

using namespace std;
using tc::Json;

namespace pastday {

bool validDay(string_view day) {
    if (day.size() != 10 || day[4] != '-' || day[7] != '-') return false;
    for (size_t i = 0; i < day.size(); ++i)
        if (i != 4 && i != 7 && (day[i] < '0' || day[i] > '9')) return false;
    auto number = [&](size_t at, size_t n) {
        int v = 0;
        for (size_t i = at; i < at + n; ++i) v = v * 10 + (day[i] - '0');
        return v;
    };
    int y = number(0, 4), m = number(5, 2), d = number(8, 2);
    if (m < 1 || m > 12 || d < 1) return false;
    const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return d <= days[m - 1] + (m == 2 && leap ? 1 : 0);
}

Listing list(const fs::path& appDir, size_t maxDays) {
    set<string> heartbeat, event, log, image;
    auto names = [](const fs::path& dir, const function<void(const string&)>& each) {
        error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
            each(it->path().filename().string());
    };
    // A day can have a plain and a compressed file: one entry.
    names(appDir, [&](const string& n) {
        size_t ps = serveimpl::dailyPrefixLen(n);
        if (ps == 0) return;
        string day = n.substr(ps, 10);
        if (!validDay(day)) return;
        (n[0] == 'h' ? heartbeat : n[0] == 'a' ? event : log).insert(day);
    });
    names(appDir / "thumbs", [&](const string& n) {   // YYYYMMDD-HHMMSS.jpg
        if (n.size() != 19 || n.compare(15, 4, ".jpg") != 0) return;
        string day = n.substr(0, 4) + "-" + n.substr(4, 2) + "-" + n.substr(6, 2);
        if (validDay(day)) image.insert(day);
    });
    Listing out;
    auto newest = [&](const set<string>& days) {
        if (days.size() > maxDays) out.truncated = true;
        return vector<string>(days.rbegin(), next(days.rbegin(), (ptrdiff_t)min(days.size(), maxDays)));
    };
    out.heartbeat = newest(heartbeat);
    out.event = newest(event);
    out.log = newest(log);
    out.image = newest(image);
    return out;
}

Events events(const string& text, size_t maxRows, size_t maxBytes) {
    struct Event {
        string at;
        Json row;
        bool note = false, keep = false;
    };
    vector<Event> day;
    istringstream in(text);
    string line;
    while (getline(in, line)) {
        Json j = jsafe::parse(line, jsafe::kMaxStoredNesting);
        if (!j.is_object()) continue;
        string at = jsafe::str(j, "at"), ev = jsafe::str(j, "event", "alert"), origin = jsafe::str(j, "origin");
        Json row = {{"at", at}, {"event", ev}, {"text", jsafe::str(j, "text")}};
        if (!origin.empty()) row["origin"] = origin;
        day.push_back({std::move(at), std::move(row), ev == "note"});
    }
    // Stored in the order of arrival: a resent backlog comes after newer ones.
    stable_sort(day.begin(), day.end(), [](const Event& a, const Event& b) { return a.at < b.at; });
    size_t rows = 0, bytes = 0;
    for (bool note : {false, true}) {
        bool full = false;
        for (auto it = day.rbegin(); it != day.rend(); ++it) {
            if (it->note != note) continue;
            size_t size = serveimpl::dumpSafeS(it->row).size() + 1;
            if (size > maxBytes) continue;   // too large on its own: only this one is left out
            full = rows == maxRows || size > maxBytes - bytes;
            if (full) break;
            it->keep = true;
            ++rows;
            bytes += size;
        }
        if (full) break;   // no older or less important event takes the room left
    }
    Events out;
    out.total = day.size();
    for (auto& e : day)
        if (e.keep) out.rows.push_back(std::move(e.row));
    return out;
}

string history(const string& text, size_t maxRows, size_t maxBytes) {
    // Views into `text`: a day is tens of MB, so it is not copied again.
    struct Row { string_view at, line; };
    vector<Row> day;
    for (size_t p = 0; p < text.size();) {
        size_t end = text.find('\n', p);
        if (end == string::npos) end = text.size();
        string_view line(text.data() + p, end - p);
        p = end + 1;
        if (line.empty()) continue;
        size_t at = line.find("\"at\":\"");   // ISO local time sorts as text
        day.push_back({at == string_view::npos ? string_view() : line.substr(at + 6, 19), line});
    }
    stable_sort(day.begin(), day.end(), [](const Row& a, const Row& b) { return a.at < b.at; });
    vector<size_t> pick;
    size_t bytes = 0;
    for (size_t rows = maxRows;;) {
        size_t step = day.size() <= rows ? 1
                    : rows < 2 ? day.size()
                    : (day.size() + rows - 2) / (rows - 1);   // room for the last row
        pick.clear();
        for (size_t i = 0; i < day.size(); i += step) pick.push_back(i);
        if (!day.empty() && pick.back() != day.size() - 1) {
            if (rows < 2) pick.clear();
            pick.push_back(day.size() - 1);
        }
        bytes = 2;
        for (size_t i : pick) bytes += day[i].line.size() + 1;
        if (bytes <= maxBytes || pick.size() <= 1) break;
        // Fewer rows, by how much these are over (at least one fewer).
        rows = min(pick.size() - 1, (size_t)((double)pick.size() * (double)maxBytes / (double)bytes));
    }
    string out;
    out.reserve(bytes);
    out += '[';
    for (size_t i : pick) {
        if (out.size() > 1) out += ',';
        out += day[i].line;
    }
    out += ']';
    return out;
}

}  // namespace pastday
