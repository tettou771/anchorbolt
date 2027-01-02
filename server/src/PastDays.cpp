#include "PastDays.h"
#include "ServeInternal.h"
#include "common/JsonSafe.h"

#include <algorithm>
#include <functional>
#include <map>
#include <set>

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

namespace {
// The newest rows within a number of rows and bytes, whatever order they are
// added in: at every moment what choosing from all rows so far would keep.
class Newest {
public:
    using Key = pair<string, uint64_t>;   // time, then order of arrival
    Newest(size_t maxRows, size_t maxBytes) : maxRows_(maxRows), maxBytes_(maxBytes) {}
    // Whether a row at this key can still be one of them.
    bool wants(const Key& key) {
        if (left_ && key < newestLeft_) return false;
        if (rows.size() < maxRows_ || (!rows.empty() && rows.begin()->first < key)) return true;
        leave(key);
        return false;
    }
    void add(Key key, string row) {
        if (row.size() + 1 > maxBytes_) return;   // too large on its own: only this one is left out
        bytes += row.size() + 1;
        rows.emplace(std::move(key), std::move(row));
        trim(maxRows_, maxBytes_);
    }
    void trim(size_t maxRows, size_t maxBytes) {
        while (rows.size() > maxRows || bytes > maxBytes) {
            leave(rows.begin()->first);
            bytes -= rows.begin()->second.size() + 1;
            rows.erase(rows.begin());
        }
    }
    bool left() const { return left_; }
    map<Key, string> rows;
    size_t bytes = 0;

private:
    // Nothing older than a row that did not fit is kept: no gaps.
    void leave(const Key& key) {
        if (!left_ || newestLeft_ < key) newestLeft_ = key;
        left_ = true;
    }
    size_t maxRows_, maxBytes_;
    Key newestLeft_;
    bool left_ = false;
};
}  // namespace

Events events(const EachLine& lines, size_t maxRows, size_t maxBytes) {
    Newest notes(maxRows, maxBytes), others(maxRows, maxBytes);
    Events out;
    lines([&](string_view line) {
        Json j = jsafe::parse(line, jsafe::kMaxStoredNesting);
        if (!j.is_object()) return;
        // The order of arrival is not the order of time: a resent backlog
        // comes after newer events.
        Newest::Key key{jsafe::str(j, "at"), out.total++};
        string ev = jsafe::str(j, "event", "alert");
        auto& kind = ev == "note" ? notes : others;
        if (!kind.wants(key)) return;
        Json row = {{"at", key.first}, {"event", ev}, {"text", jsafe::str(j, "text")}};
        if (string origin = jsafe::str(j, "origin"); !origin.empty()) row["origin"] = origin;
        kind.add(std::move(key), serveimpl::dumpSafeS(row));
    });
    // Notes get the room the others leave.
    if (others.left()) notes.trim(0, 0);
    else notes.trim(maxRows - others.rows.size(), maxBytes - others.bytes);
    others.rows.merge(notes.rows);
    for (auto& [key, row] : others.rows) out.rows.push_back(std::move(row));
    return out;
}

string history(const EachLine& lines, size_t maxRows, size_t maxBytes) {
    // A row's place in time order, from the number of rows in each second of
    // the day: rows of one second stay as stored, rows without a time come first.
    constexpr size_t kSeconds = 86400 + 1;
    auto second = [](string_view line) -> size_t {
        size_t at = line.find("\"at\":\"");
        if (at == string_view::npos) return 0;
        string_view t = line.substr(at + 6, 19);   // YYYY-MM-DDTHH:MM:SS
        if (t.size() != 19 || t[13] != ':' || t[16] != ':') return 0;
        auto two = [&](size_t i) {
            unsigned a = (unsigned char)t[i] - '0', b = (unsigned char)t[i + 1] - '0';
            return a > 9 || b > 9 ? 100u : a * 10 + b;
        };
        unsigned h = two(11), m = two(14), s = two(17);
        return h > 23 || m > 59 || s > 59 ? 0 : 1 + h * 3600 + m * 60 + s;
    };
    vector<size_t> count(kSeconds), first(kSeconds), seen;
    lines([&](string_view line) { ++count[second(line)]; });
    size_t total = 0;
    for (size_t i = 0; i < kSeconds; ++i) { first[i] = total; total += count[i]; }
    if (total == 0) return "[]";
    int over = 0;
    for (size_t rows = maxRows;;) {
        size_t step = total <= rows ? 1
                    : rows < 2 ? 0                      // the last row only
                    : (total + rows - 2) / (rows - 1);   // room for the last row
        size_t even = step ? (total - 1) / step + 1 : 0;
        bool lastToo = !step || (total - 1) % step != 0;
        vector<string> pick(even + lastToo);
        size_t bytes = 2;
        seen.assign(kSeconds, 0);
        lines([&](string_view line) {
            size_t s = second(line);
            if (seen[s] == count[s]) return;   // added since the count
            size_t at = first[s] + seen[s]++;
            size_t slot = step && at % step == 0 ? at / step : at == total - 1 ? pick.size() - 1 : pick.size();
            if (slot == pick.size()) return;
            bytes += line.size() + 1;
            if (bytes <= maxBytes || pick.size() == 1) pick[slot] = line;
        });
        if (bytes > maxBytes && pick.size() > 1) {
            // Fewer rows, by how much these are over (at least one fewer). When
            // that is not enough twice, a few rows are far wider than the
            // others: then at most half as many, so that it ends soon.
            size_t most = ++over > 2 ? pick.size() / 2 : pick.size() - 1;
            rows = min(most, (size_t)((double)pick.size() * (double)maxBytes / (double)bytes));
            continue;
        }
        pick.erase(remove(pick.begin(), pick.end(), string()), pick.end());   // gone since the count
        return jsonArray(pick);
    }
}

void LogTail::add(string row, size_t maxRows, size_t maxBytes) {
    bytes += row.size() + 1;
    rows.push_back(std::move(row));
    while (rows.size() > maxRows || (bytes > maxBytes && rows.size() > 1)) {
        bytes -= rows.front().size() + 1;
        rows.pop_front();
        truncated = true;
    }
}

bool Gate::mayRun(const string& reader) const {
    auto it = running_.find(reader);
    return runningAll_ < limits_.running &&
           (reader.empty() || it == running_.end() || it->second < limits_.readerRunning);
}

shared_ptr<void> Gate::enter(const string& reader) {
    unique_lock<mutex> lock(mutex_);
    // The first in line who may run; one whose reader is at its share lets
    // the others pass.
    auto next = [&] { return find_if(waiting_.begin(), waiting_.end(), [&](const Waiter& w) { return mayRun(w.reader); }); };
    if (!mayRun(reader) || next() != waiting_.end()) {
        size_t mine = (size_t)count_if(waiting_.begin(), waiting_.end(), [&](const Waiter& w) { return w.reader == reader; });
        if (waiting_.size() >= limits_.waiting || (!reader.empty() && mine >= limits_.readerWaiting)) return nullptr;
        uint64_t me = next_++;
        waiting_.push_back({me, reader});
        bool turn = turn_.wait_until(lock, chrono::steady_clock::now() + limits_.wait, [&] {
            auto it = next();
            return it != waiting_.end() && it->ticket == me;
        });
        waiting_.erase(find_if(waiting_.begin(), waiting_.end(), [&](const Waiter& w) { return w.ticket == me; }));
        turn_.notify_all();   // the next in line may be free to go
        if (!turn) return nullptr;
    }
    ++running_[reader];
    ++runningAll_;
    return shared_ptr<void>(this, [this, reader](void*) {
        lock_guard<mutex> lock(mutex_);
        auto it = running_.find(reader);
        if (--it->second == 0) running_.erase(it);
        --runningAll_;
        turn_.notify_all();
    });
}

}  // namespace pastday
