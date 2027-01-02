#include "PastDays.h"
#include "ServeInternal.h"

#include <fstream>
#include <iostream>

using namespace std;
using tc::Json;

namespace pastday {
namespace {
struct Check {
    int checks = 0, fails = 0;
    void expect(bool ok, const string& what) {
        ++checks;
        if (!ok) { ++fails; cerr << "FAIL " << what << endl; }
    }
};
struct TempDir {
    fs::path path;
    TempDir() {
        auto stamp = chrono::steady_clock::now().time_since_epoch().count();
        for (int i = 0; i < 100; ++i) {
            auto p = fs::temp_directory_path() / ("past-days-selftest-" + to_string(stamp) + "-" + to_string(i));
            if (fs::create_directory(p)) { path = p; return; }
        }
        throw runtime_error("cannot create selftest directory");
    }
    ~TempDir() { error_code ec; fs::remove_all(path, ec); }
};

string two(int n) { return (n < 10 ? "0" : "") + to_string(n); }
string stamp(int second) {
    return "2026-01-02T" + two(second / 3600) + ":" + two(second / 60 % 60) + ":" + two(second % 60);
}
string eventRow(const string& at, const string& ev, const string& text) {
    return Json{{"at", at}, {"event", ev}, {"text", text}}.dump() + "\n";
}

void dateChecks(Check& c) {
    for (const char* day : {"2026-01-02", "2026-12-31", "2024-02-29", "2000-02-29", "2026-02-28", "9999-12-31"})
        c.expect(validDay(day), string("accept ") + day);
    for (const char* day : {"", "2026-99-99", "2026-02-29", "2100-02-29", "2026-04-31", "2026-13-01", "2026-00-10",
                            "2026-01-00", "2026-01-32", "2026-1-2", "20260102", "2026/01/02", "2026-01-02 ",
                            " 2026-01-02", "2026-01-0x", "+026-01-02", "-026-01-02", "2026-01-02T", "../../../x",
                            "----------"})
        c.expect(!validDay(day), string("refuse '") + day + "'");
    c.expect(!validDay(string_view("2026-01-0\0", 10)), "refuse a NUL");
}

void listChecks(Check& c) {
    TempDir temp;
    auto touch = [&](const fs::path& p) {
        fs::create_directories(p.parent_path());
        ofstream(p) << "x";
    };
    auto none = list(temp.path / "missing");
    c.expect(none.heartbeat.empty() && none.event.empty() && none.log.empty() && none.image.empty() && !none.truncated,
             "no folder: no days");
    for (const char* name : {"heartbeat-2026-01-01.jsonl.lz4", "heartbeat-2026-01-02.jsonl",
                             "heartbeat-2026-01-03.jsonl", "heartbeat-2026-01-03.jsonl.lz4",
                             "heartbeat-2025-12-31.jsonl.lz4.tmp123", "heartbeat-2026-02-30.jsonl",
                             "heartbeat-2026-01-04.json", "heartbeat-latest0000.jsonl",
                             "alert-2026-01-09.jsonl", "log-2026-01-05.jsonl.lz4", "logpos.json", "recpos.json",
                             "other-2026-01-06.jsonl"})
        touch(temp.path / name);
    for (const char* name : {"20260107-000001.jpg", "20260107-235959.jpg", "20260108-120000.jpg",
                             "20269999-120000.jpg", "20260110-120000.png", "20260110.jpg", "notastamp-00000.jpg"})
        touch(temp.path / "thumbs" / name);
    touch(temp.path / "images" / "camera" / "20260111-120000.jpg");
    auto days = list(temp.path);
    c.expect(days.heartbeat == vector<string>{"2026-01-03", "2026-01-02", "2026-01-01"},
             "heartbeat days: plain, compressed and both, each once, newest first");
    c.expect(days.event == vector<string>{"2026-01-09"}, "a day with events only");
    c.expect(days.log == vector<string>{"2026-01-05"}, "a compressed log day");
    c.expect(days.image == vector<string>{"2026-01-08", "2026-01-07"}, "a day with images only, from the thumbnails");
    c.expect(!days.truncated, "not truncated");
    auto two = list(temp.path, 2);
    c.expect(two.truncated && two.heartbeat == vector<string>{"2026-01-03", "2026-01-02"} && two.image.size() == 2,
             "the oldest days go over the limit");
    c.expect(!list(temp.path, 3).truncated, "exactly at the limit");
}

void eventChecks(Check& c) {
    auto none = events("");
    c.expect(none.rows.empty() && none.total == 0, "no events");
    string text = eventRow(stamp(300), "up", "third") + "\n{broken\n17\n" +
        R"({"at":"2026-01-02T00:02:00","seq":7,"sp":"abcd","event":"alert","text":"second","origin":"cli"})" "\n" +
        eventRow(stamp(60), "down", "first") + eventRow(stamp(60), "restart", "first, later row") +
        R"({"at":"2026-01-02T00:06:00","text":"no kind"})";
    auto day = events(text);
    c.expect(day.total == 5 && day.rows.size() == 5, "broken lines are not events");
    vector<string> texts;
    for (const auto& r : day.rows) texts.push_back(jsafe::str(r, "text"));
    c.expect(texts == vector<string>{"first", "first, later row", "second", "third", "no kind"},
             "in time order, rows of one second as stored");
    c.expect(day.rows.size() == 5 && day.rows[2] == Json{{"at", "2026-01-02T00:02:00"}, {"event", "alert"},
                                                        {"text", "second"}, {"origin", "cli"}},
             "only at, event, text and origin");
    c.expect(day.rows.size() == 5 && !day.rows[0].contains("origin") && day.rows[4]["event"] == "alert",
             "no origin when none is stored; a row without a kind is an alert");

    // 3 notes around 3 others.
    string mixed;
    for (int i = 0; i < 6; ++i) mixed += eventRow(stamp(i), i % 2 ? "note" : "restart", "e" + to_string(i));
    auto kept = [&](size_t rows, size_t bytes) {
        string out;
        auto e = events(mixed, rows, bytes);
        c.expect(e.total == 6, "total counts what is left out");
        for (const auto& r : e.rows) out += jsafe::str(r, "text");
        return out;
    };
    c.expect(kept(6, 1 << 20) == "e0e1e2e3e4e5", "at the limit nothing goes");
    c.expect(kept(5, 1 << 20) == "e0e2e3e4e5", "the oldest note goes first");
    c.expect(kept(3, 1 << 20) == "e0e2e4", "every note before any other event");
    c.expect(kept(2, 1 << 20) == "e2e4", "then the oldest event");
    c.expect(kept(0, 1 << 20).empty(), "no room");
    size_t one = Json{{"at", stamp(0)}, {"event", "restart"}, {"text", "e0"}}.dump().size() + 1;
    c.expect(kept(6, one * 2) == "e2e4", "the byte limit takes the newest");
    c.expect(kept(6, one * 2 - 1) == "e4", "one byte short of two");
    auto big = events(eventRow(stamp(0), "restart", "old") + eventRow(stamp(1), "alert", string(5000, 'x')), 10, 1000);
    c.expect(big.total == 2 && big.rows.size() == 1 && jsafe::str(big.rows[0], "text") == "old",
             "an event over the limit on its own does not hide the others");
}

void historyChecks(Check& c) {
    c.expect(history("") == "[]" && history("\n\n") == "[]", "no heartbeats: an empty array");
    auto row = [](int second, size_t pad = 0) {
        return Json{{"at", stamp(second)}, {"n", second}, {"pad", string(pad, 'x')}}.dump() + "\n";
    };
    auto picked = [&](const string& text, size_t rows, size_t bytes, size_t* size = nullptr) {
        string out = history(text, rows, bytes);
        if (size) *size = out.size();
        vector<int> n;
        for (const auto& r : jsafe::parseOrThrow(out)) n.push_back(r.at("n").get<int>());
        return n;
    };
    const size_t roomy = 1 << 24;
    string late = row(5) + row(6) + row(1) + row(7);
    late.pop_back();   // no newline at the end of the file
    c.expect(picked(late, 1200, roomy) == vector<int>{1, 5, 6, 7}, "time order, every row");

    string text;
    for (int i = 0; i < 1000; ++i) text += row(i);
    c.expect(picked(text, 1000, roomy).size() == 1000, "exactly the row limit: every row");
    auto some = picked(text, 100, roomy);
    bool even = true;
    for (size_t i = 0; i + 2 < some.size(); ++i) even = even && some[i + 1] - some[i] == some[1] - some[0];
    c.expect(some.size() <= 100 && some.size() > 80 && some.front() == 0 && some.back() == 999 && even,
             "over the row limit: evenly spaced, first and last kept");
    c.expect(picked(text, 2, roomy) == vector<int>{0, 999}, "two rows");
    c.expect(picked(text, 1, roomy) == vector<int>{999}, "one row: the last");

    string wide;
    for (int i = 0; i < 300; ++i) wide += row(i, 2000);
    size_t size = 0;
    auto thin = picked(wide, 1200, 100000, &size);
    even = true;
    for (size_t i = 0; i + 2 < thin.size(); ++i) even = even && thin[i + 1] - thin[i] == thin[1] - thin[0];
    c.expect(size <= 100000 && thin.size() > 30 && thin.front() == 0 && thin.back() == 299 && even,
             "over the byte limit: fewer rows, still evenly spaced");
    c.expect(picked(wide, 1200, wide.size() + 2).size() == 300, "under the byte limit: every row");
    c.expect(picked(wide, 1200, 10) == vector<int>{299}, "a row over the byte limit: the last one only");
}
}  // namespace

int cmdSelftest(const vector<string>& args) {
    if (!args.empty()) {
        cerr << "usage: anchorbolt-server past-days-selftest" << endl;
        return 2;
    }
    Check c;
    try {
        dateChecks(c);
        listChecks(c);
        eventChecks(c);
        historyChecks(c);
        c.expect(serveimpl::dayZoneText("nonsense") == "server time", "no zone for no date");
        auto today = serveimpl::localStampMs(serveimpl::nowUnixMs(), "%Y-%m-%d");
        c.expect(!serveimpl::dayZoneText(today).empty() && serveimpl::dayZoneText(today) != "server time",
                 "today has a zone");
    } catch (const exception& e) { c.expect(false, string("past days selftest: ") + e.what()); }
    if (c.fails) {
        cerr << "past-days-selftest: " << c.fails << " of " << c.checks << " checks failed" << endl;
        return 1;
    }
    cout << "past-days-selftest: all " << c.checks << " checks passed" << endl;
    return 0;
}

}  // namespace pastday
