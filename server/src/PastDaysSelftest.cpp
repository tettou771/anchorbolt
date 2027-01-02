#include "PastDays.h"
#include "Lz4File.h"
#include "ServeInternal.h"
#include "ServeZipWriter.h"
#include "common/FileUtil.h"

#include <tc/utils/tcCompress.h>

#include <algorithm>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif

using namespace std;
using tc::Json;

namespace pastday {
namespace {
struct Check {
    int checks = 0, fails = 0, skipped = 0;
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

// Made-up test data: the same numbers on every run and platform (SplitMix64).
struct Sequence {
    uint64_t state;
    uint32_t operator()() {
        uint64_t z = state += 0x9E3779B97F4A7C15u;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9u;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBu;
        return (uint32_t)((z ^ (z >> 31)) >> 32);
    }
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

EachLine in(const string& text) {
    return [&text](const function<void(string_view)>& line) {
        istringstream lines(text);
        string l;
        while (getline(lines, l)) if (!l.empty()) line(l);
    };
}

vector<Json> parsed(const Events& e) {
    vector<Json> out;
    for (const auto& r : e.rows) out.push_back(jsafe::parseOrThrow(r));
    return out;
}

void eventChecks(Check& c) {
    const string empty;
    auto none = events(in(empty));
    c.expect(none.rows.empty() && none.total == 0, "no events");
    string text = eventRow(stamp(300), "up", "third") + "\n{broken\n17\n" +
        R"({"at":"2026-01-02T00:02:00","seq":7,"sp":"abcd","event":"alert","text":"second","origin":"cli"})" "\n" +
        eventRow(stamp(60), "down", "first") + eventRow(stamp(60), "restart", "first, later row") +
        R"({"at":"2026-01-02T00:06:00","text":"no kind"})";
    auto day = events(in(text));
    auto rows = parsed(day);
    c.expect(day.total == 5 && rows.size() == 5, "broken lines are not events");
    vector<string> texts;
    for (const auto& r : rows) texts.push_back(jsafe::str(r, "text"));
    c.expect(texts == vector<string>{"first", "first, later row", "second", "third", "no kind"},
             "in time order, rows of one second as stored");
    c.expect(rows.size() == 5 && rows[2] == Json{{"at", "2026-01-02T00:02:00"}, {"event", "alert"},
                                                        {"text", "second"}, {"origin", "cli"}},
             "only at, event, text and origin");
    c.expect(rows.size() == 5 && !rows[0].contains("origin") && rows[4]["event"] == "alert",
             "no origin when none is stored; a row without a kind is an alert");

    // 3 notes around 3 others.
    string mixed;
    for (int i = 0; i < 6; ++i) mixed += eventRow(stamp(i), i % 2 ? "note" : "restart", "e" + to_string(i));
    auto kept = [&](size_t rows, size_t bytes) {
        string out;
        auto e = events(in(mixed), rows, bytes);
        c.expect(e.total == 6, "total counts what is left out");
        for (const auto& r : parsed(e)) out += jsafe::str(r, "text");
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
    string huge = eventRow(stamp(0), "restart", "old") + eventRow(stamp(1), "alert", string(5000, 'x')) +
                  eventRow(stamp(2), "note", "new");
    auto big = events(in(huge), 10, 1000);
    c.expect(big.total == 3 && big.rows.size() == 2 && jsafe::str(parsed(big)[0], "text") == "old",
             "an event over the limit on its own does not hide the others");
}

// Reading line by line keeps what sorting the whole day and choosing would.
void eventOrderChecks(Check& c) {
    Sequence pick{7};
    string differ;   // the rounds, which are the same on every run
    for (int round = 0; round < 300; ++round) {
        struct E { string at, row; bool note; };
        vector<E> day;
        string text;
        int n = (int)(pick() % 40);
        for (int i = 0; i < n; ++i) {
            bool note = pick() % 2;
            Json row = {{"at", stamp((int)(pick() % 20))}, {"event", note ? "note" : "up"},
                        {"text", to_string(i) + string(pick() % 60, 'x')}};
            day.push_back({row["at"], row.dump(), note});
            text += row.dump() + "\n";
        }
        size_t maxRows = pick() % 20, maxBytes = pick() % 2000;
        stable_sort(day.begin(), day.end(), [](const E& a, const E& b) { return a.at < b.at; });
        vector<bool> keep(day.size());
        size_t rows = 0, bytes = 0;
        for (bool note : {false, true}) {
            bool full = false;
            for (size_t i = day.size(); i-- > 0 && !full;) {
                size_t size = day[i].row.size() + 1;
                if (day[i].note != note || size > maxBytes) continue;
                full = rows == maxRows || bytes + size > maxBytes;
                if (!full) { keep[i] = true; ++rows; bytes += size; }
            }
            if (full) break;
        }
        vector<string> expected;
        for (size_t i = 0; i < day.size(); ++i) if (keep[i]) expected.push_back(day[i].row);
        auto got = events(in(text), maxRows, maxBytes);
        if (got.rows != expected || got.total != (size_t)n) differ += " " + to_string(round);
    }
    c.expect(differ.empty(), "300 made-up days: the same events as sorting the whole day; not in rounds" + differ);
}

void logChecks(Check& c) {
    LogTail tail;
    auto text = [&] { return jsonArray(tail.rows); };
    c.expect(text() == "[]" && !tail.truncated, "no log: an empty array");
    for (int i = 0; i < 3; ++i) tail.add(to_string(i), 3, 100);
    c.expect(text() == "[0,1,2]" && !tail.truncated, "exactly the line limit");
    tail.add("3", 3, 100);
    c.expect(text() == "[1,2,3]" && tail.truncated, "the oldest line goes");
    tail.add(string(95, '4'), 3, 100);
    c.expect(tail.rows.size() == 3 && tail.bytes == 100, "exactly the byte limit");
    tail.add("55", 3, 100);
    c.expect(tail.rows.size() == 2 && tail.bytes == 99, "a wide line makes the older ones go");
    tail.add(string(500, '6'), 3, 100);
    c.expect(tail.rows.size() == 1, "the newest line stays, however wide");
}

void fileChecks(Check& c) {
    TempDir temp;
    auto plain = temp.path / "heartbeat-2026-01-02.jsonl";
    auto packed = temp.path / "heartbeat-2026-01-02.jsonl.lz4";
    auto put = [](const fs::path& p, const string& text) { ofstream(p, ios::binary) << text; };
    auto lines = [&] {
        vector<string> out;
        lz4file::eachLine(plain, [&](string_view l) { out.emplace_back(l); });
        return out;
    };
    auto split = [&](const string& text) {
        vector<string> out;
        in(text)([&](string_view l) { out.emplace_back(l); });
        return out;
    };
    c.expect(lines().empty() && lz4file::readDay(plain).empty(), "no file: no lines");
    string rows;
    for (int i = 0; i < 20000; ++i) rows += "row " + to_string(i) + string((size_t)(i % 700), 'r') + "\n";   // 7 MB
    put(plain, rows + "\n\nlast");
    c.expect(lines() == split(rows + "last") && lz4file::readDay(plain) == rows + "\n\nlast",
             "a plain day over several pieces, empty lines, no newline at the end");
    string frames;
    lz4file::appendFrame(frames, rows);
    put(packed, frames);
    fs::remove(plain);
    c.expect(lines() == split(rows) && lz4file::readDay(plain) == rows, "a compressed day over several blocks");
    string late = "late 1\nlate 2\n";
    put(plain, late);
    c.expect(lines() == split(rows + late) && lz4file::readDay(plain) == rows + late, "late rows beside it");
    lz4file::appendFrame(frames, late);
    put(packed, frames);
    c.expect(lz4file::readDay(plain) == rows + late, "a plain file that is the last frame is not read twice");
    put(plain, late + "late 3\n");
    c.expect(lz4file::readDay(plain) == rows + late + "late 3\n", "only what was added to it since");
    put(plain, "late 1\nlate X\n");
    c.expect(lz4file::readDay(plain) == rows + late + "late 1\nlate X\n", "rows that are not the last frame are read");
    put(plain, "late 1\n");
    c.expect(lz4file::readDay(plain) == rows + late + "late 1\n", "nor is a shorter file the last frame");
    string cut = frames.substr(0, frames.size() - 9);
    put(packed, cut);
    fs::remove(plain);
    string got = lz4file::readDay(plain), whole;
    c.expect(!lz4file::decode(cut, whole) && got == whole && got.rfind(rows, 0) == 0, "a cut file: what decodes");
    string open;
    lz4file::appendFrame(open, "no newline");
    put(packed, open);
    put(plain, "next\n");
    c.expect(lines() == vector<string>{"no newline", "next"}, "a line ends with the compressed part");
    fs::remove(packed);
    put(plain, "a\n" + string(lz4file::kMaxLine + 1, 'w') + "\nb\n" + string(lz4file::kMaxLine, 'w') + "\nc");
    auto wide = lines();
    c.expect(wide.size() == 4 && wide[0] == "a" && wide[1] == "b" && wide[2].size() == lz4file::kMaxLine && wide[3] == "c",
             "only a line over the limit is left out");
}

// One frame made from a whole day in memory: what packDay() must write.
string wholeFrame(const string& data) {
    constexpr size_t block = 4 * 1024 * 1024;
    auto put32 = [](string& b, uint32_t v) { for (int i = 0; i < 32; i += 8) b += (char)(v >> i); };
    string out("\x04\x22\x4D\x18\x60\x70\x73", 7);
    vector<char> buf(trussc::compressBound(block, trussc::Codec::LZ4));
    for (size_t pos = 0; pos < data.size();) {
        size_t len = min(block, data.size() - pos);
        if (pos + len < data.size()) {
            size_t nl = data.rfind('\n', pos + len - 1);
            if (nl != string::npos && nl >= pos) len = nl + 1 - pos;
        }
        int n = trussc::compress(data.data() + pos, len, buf.data(), buf.size(), trussc::Codec::LZ4);
        if ((size_t)n < len) { put32(out, (uint32_t)n); out.append(buf.data(), (size_t)n); }
        else { put32(out, (uint32_t)len | 0x80000000u); out.append(data, pos, len); }
        pos += len;
    }
    put32(out, 0);
    return out;
}

void packChecks(Check& c) {
    TempDir temp;
    auto plain = temp.path / "log-2026-01-02.jsonl", packed = temp.path / "log-2026-01-02.jsonl.lz4";
    auto put = [](const fs::path& p, const string& text) { ofstream(p, ios::binary) << text; };
    auto get = [](const fs::path& p) {
        ifstream in(p, ios::binary);
        return string(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
    };
    auto files = [&] { return distance(fs::directory_iterator(temp.path), fs::directory_iterator()); };
    lz4file::PackStats st;
    Sequence pick{11};
    auto rows = [&](size_t bytes, size_t widest, bool noise) {
        string text;
        while (text.size() < bytes) {
            for (size_t n = pick() % widest; n > 0; --n) text += noise ? (char)(' ' + pick() % 95) : 'r';
            text += '\n';
        }
        return text;
    };
    constexpr size_t block = 4 * 1024 * 1024;
    string edge = rows(block - 300, 200, false);
    edge += string(block - 1 - edge.size(), 'e') + "\n";
    const vector<pair<string, string>> days = {
        {"one line", "a\n"}, {"no newline at the end", "a\nb"}, {"small lines over two blocks", rows(block + 100000, 90, false)},
        {"lines that do not shrink", rows(block + 100000, 300, true)}, {"wide lines", rows(3 * block, 700000, false)},
        {"a line over a block", string(block + 5000, 'w') + "\nx\n"}, {"exactly one block", edge},
        {"one block and a line", edge + "x\n"}, {"two blocks", edge + edge}};
    for (const auto& [name, text] : days) {
        put(plain, text);
        st = {};
        string frame = wholeFrame(text);
        c.expect(lz4file::packDay(plain, st) && !fs::exists(plain) && get(packed) == frame, "pack " + name + ": the same bytes");
        c.expect(st.files == 1 && st.before == text.size() && st.after == frame.size(), "pack " + name + ": counted");
        string late = rows(1000, 50, false);
        put(plain, late);
        c.expect(lz4file::packDay(plain, st) && get(packed) == frame + wholeFrame(late) && files() == 1 &&
                 lz4file::readDay(plain) == text + late, "pack " + name + ": late rows are one more frame");
        fs::remove(packed);
    }

    // What a crash leaves at each step: every state reads the same, and the
    // next pass ends the same.
    string first = rows(block + 50000, 300, false), late = rows(5000, 80, false);
    string old = wholeFrame(first), done = old + wholeFrame(late);
    auto temporary = temp.path / "log-2026-01-02.jsonl.lz4.tmp123";
    auto state = [&](const string& step, const string& tmp, const string& lz4, const string& text) {
        for (auto& p : {plain, packed, temporary}) fs::remove(p);
        if (!tmp.empty()) put(temporary, tmp);
        put(packed, lz4);
        if (!text.empty()) put(plain, text);
        bool reads = lz4file::readDay(plain) == first + late;
        bool packs = lz4file::packDay(plain, st) && !fs::exists(plain) && get(packed) == done;
        c.expect(reads && packs && lz4file::readDay(plain) == first + late, "crash " + step);
    };
    state("before the temp file", "", old, late);
    state("with half a temp file", done.substr(0, old.size() + 10), old, late);
    state("with a whole temp file", done, old, late);
    state("after the rename", "", done, late);
    state("at the end", "", done, "");
    fs::remove(temporary);

    // A plain file that goes on after the packed rows: only the rest is added.
    put(plain, late + "more\n");
    c.expect(lz4file::packDay(plain, st) && get(packed) == done + wholeFrame("more\n"), "rows added after a crash");

    // Failures leave everything as it was.
    auto untouched = [&](const string& what, const string& lz4) {
        put(plain, late);
        put(packed, lz4);
        bool ok = lz4file::packDay(plain, st);
        c.expect(!ok && get(plain) == late && get(packed) == lz4 && files() == 2, what + ": nothing changes");
    };
    untouched("a damaged .lz4", old.substr(0, old.size() - 6));
    untouched("a .lz4 with something after it", old + "junk");
    fileutil::detail::tempNameForTest = []() -> uint32_t { throw runtime_error("no name"); };
    untouched("no temp file", old);
    fileutil::detail::tempNameForTest = nullptr;
#ifndef _WIN32
    // A disk that fills up part way: a file may not grow past a limit.
    rlimit limit{};
    getrlimit(RLIMIT_FSIZE, &limit);
    auto handler = signal(SIGXFSZ, SIG_IGN);
    string noise = rows(2 * block, 300, true);
    fs::remove(packed);
    put(plain, noise);
    rlimit lowered = limit;
    lowered.rlim_cur = block + 1000;
    setrlimit(RLIMIT_FSIZE, &lowered);
    bool ok = lz4file::packDay(plain, st);
    setrlimit(RLIMIT_FSIZE, &limit);
    signal(SIGXFSZ, handler);
    c.expect(!ok && get(plain) == noise && files() == 1, "no room for the .lz4: the plain day stays, no temp file");
    c.expect(lz4file::packDay(plain, st) && lz4file::readDay(plain) == noise, "packed once there is room");
#else
    cout << "SKIP 2 disk that fills up while compressing (POSIX only)" << endl;
    c.skipped += 2;
#endif
}

void tailChecks(Check& c) {
    TempDir temp;
    auto plain = temp.path / "log-2026-01-02.jsonl", packed = temp.path / "log-2026-01-02.jsonl.lz4";
    auto put = [](const fs::path& p, const string& text) { ofstream(p, ios::binary) << text; };
    auto expected = [](const string& text, size_t lines, size_t bytes) {
        vector<string> all;
        in(text)([&](string_view l) { all.emplace_back(l); });
        size_t sum = 0, n = 0;
        while (n < all.size() && n < lines && (n == 0 || sum + all[all.size() - 1 - n].size() <= bytes))
            sum += all[all.size() - 1 - n++].size();
        return vector<string>(all.end() - (ptrdiff_t)n, all.end());
    };
    c.expect(lz4file::lastLines(plain, 5, 1000).empty(), "last lines of no file");
    Sequence pick{5};
    for (const auto& [name, widest] : vector<pair<string, size_t>>{{"short", 60}, {"long", 9000}, {"very long", 600000}}) {
        string text;
        for (int i = 0; i < (widest > 100000 ? 60 : 3000); ++i)
            text += to_string(i) + string(pick() % widest, 'x') + (i % 50 == 0 ? "\n\n" : "\n");
        for (const string end : {"", "torn"}) {
            put(plain, text + end);
            fs::remove(packed);
            auto same = [&] {
                return lz4file::lastLines(plain, 500, 8 << 20) == expected(text + end, 500, 8 << 20) &&
                       lz4file::lastLines(plain, 3, 100) == expected(text + end, 3, 100);
            };
            c.expect(same(), "last lines, " + name + end);
            lz4file::PackStats st;
            lz4file::packDay(plain, st);
            c.expect(same(), "last lines, compressed, " + name + end);
        }
    }
}

void gateChecks(Check& c) {
    using namespace chrono;
    Gate gate({2, 2, 1, 1, seconds(20)});
    auto a = gate.enter(), b = gate.enter();
    c.expect(a && b, "two places");
    mutex m;
    vector<int> order;
    vector<shared_ptr<void>> held;
    auto wait = [&](int n) {
        auto place = gate.enter();
        lock_guard<mutex> lock(m);
        if (place) { order.push_back(n); held.push_back(place); }
    };
    auto size = [&] { lock_guard<mutex> lock(m); return order.size(); };
    auto reaches = [&](size_t n) {
        for (int i = 0; i < 2000 && size() < n; ++i) this_thread::sleep_for(milliseconds(5));
        return size() == n;
    };
    thread first(wait, 1);
    this_thread::sleep_for(milliseconds(200));
    thread second(wait, 2);
    this_thread::sleep_for(milliseconds(200));
    auto start = steady_clock::now();
    c.expect(!gate.enter() && steady_clock::now() - start < seconds(10), "refused at once when enough wait");
    c.expect(size() == 0, "no more than two at a time");
    a.reset();
    c.expect(reaches(1), "a free place goes to one that waits");
    b.reset();
    c.expect(reaches(2) && order == vector<int>{1, 2}, "in order of arrival");
    first.join();
    second.join();
    held.clear();
    c.expect(gate.enter() != nullptr, "free again");
    Gate quick({1, 1, 1, 1, milliseconds(50)});
    auto only = quick.enter();
    c.expect(!quick.enter(), "refused after the wait");
    only.reset();
    c.expect(quick.enter() != nullptr, "a wait given up leaves no place taken");

    // One reader has one place and may wait twice; the others pass them.
    Gate shared({2, 4, 1, 2, seconds(20)});
    auto one = shared.enter("a");
    c.expect(one != nullptr, "a reader's first place");
    order.clear();
    auto as = [&](int n, const char* reader) {
        auto place = shared.enter(reader);
        lock_guard<mutex> lock(m);
        if (place) { order.push_back(n); held.push_back(place); }
    };
    vector<thread> threads;
    threads.emplace_back(as, 1, "a");
    this_thread::sleep_for(milliseconds(100));
    threads.emplace_back(as, 2, "a");
    this_thread::sleep_for(milliseconds(100));
    c.expect(!shared.enter("a"), "a reader over its share is refused at once");
    c.expect(size() == 0, "a free place does not go to a reader that has one");
    auto other = shared.enter("b");
    c.expect(other != nullptr, "another reader passes those who wait");
    one.reset();
    c.expect(reaches(1) && order[0] == 1, "then it is the first one's turn again");
    { lock_guard<mutex> lock(m); held.clear(); }
    c.expect(reaches(2) && order[1] == 2, "and the next one's");
    for (auto& t : threads) t.join();
    held.clear();
    other.reset();
    c.expect(shared.enter("a") && shared.enter("b"), "every place is free again");
}

void zipChecks(Check& c) {
    using serveimpl::ZipWriter;
    c.expect(ZipWriter::crc32("123456789") == 0xCBF43926u && ZipWriter::crc32("") == 0, "CRC-32");
    c.expect(ZipWriter::crc32("6789", ZipWriter::crc32("12345")) == 0xCBF43926u, "CRC-32 in pieces");
    auto get = [](const string& b, size_t at, int n) {
        uint64_t v = 0;
        for (int i = n; i-- > 0;) v = v << 8 | (unsigned char)b.at(at + (size_t)i);
        return v;
    };
    struct Entry { string name, data; bool operator==(const Entry& o) const { return name == o.name && data == o.data; } };
    // Read an archive from its end, as an unzipper does.
    auto read = [&](const string& z, bool& wide) {
        vector<Entry> out;
        size_t end = z.size() - 22;
        if (get(z, end, 4) != 0x06054b50) throw runtime_error("no end record");
        uint64_t n = get(z, end + 10, 2), at = get(z, end + 16, 4);
        wide = n == 0xFFFF;
        if (wide) {
            if (get(z, end - 20, 4) != 0x07064b50) throw runtime_error("no locator");
            size_t end64 = (size_t)get(z, end - 12, 8);
            if (get(z, end64, 4) != 0x06064b50) throw runtime_error("no ZIP64 end record");
            n = get(z, end64 + 32, 8);
            at = get(z, end64 + 48, 8);
        }
        for (; n > 0; --n) {
            if (get(z, at, 4) != 0x02014b50) throw runtime_error("no directory entry");
            uint64_t crc = get(z, at + 16, 4), size = get(z, at + 24, 4), name = get(z, at + 28, 2), extra = get(z, at + 30, 2);
            uint64_t from = get(z, at + 42, 4);
            string label = z.substr(at + 46, name);
            size_t x = at + 46 + name + 4;
            if (size == 0xFFFFFFFFu) { size = get(z, x, 8); x += 16; }
            if (from == 0xFFFFFFFFu) from = get(z, x, 8);
            if (get(z, from, 4) != 0x04034b50 || get(z, from + 14, 4) != crc) throw runtime_error("no local header");
            string data = z.substr(from + 30 + get(z, from + 26, 2) + get(z, from + 28, 2), size);
            if (ZipWriter::crc32(data) != crc) throw runtime_error("wrong CRC");
            out.push_back({label, data});
            at += 46 + name + extra;
        }
        return out;
    };
    const vector<Entry> entries = {{"logs.txt", string(5000, 'l')}, {"empty", ""}, {"thumbs/a.jpg", string("\0\xff\n", 3)}, {"z", "z"}};
    auto make = [&](uint64_t maxBytes, size_t maxEntries) {
        string z;
        ZipWriter w([&](string_view b) { z += b; return true; }, maxBytes, maxEntries);
        bool ok = true;
        for (const auto& e : entries) ok = w.add(e.name, e.data) && ok;
        if (!w.finish() || !ok) throw runtime_error("writer");
        return z;
    };
    bool wide = true;
    string plain = make(0xFFFFFFFFu, 0xFFFF);
    c.expect(read(plain, wide) == entries && !wide && get(plain, 4, 2) == 20, "an archive within the limits is a plain one");
    c.expect(read(make(5001, 0xFFFF), wide) == entries && wide, "offsets past the limit");
    c.expect(read(make(100, 0xFFFF), wide) == entries && wide, "sizes and offsets past the limit");
    c.expect(read(make(0xFFFFFFFFu, 4), wide) == entries && wide, "as many entries as the limit");
    int writes = 0;
    ZipWriter broken([&](string_view) { return ++writes < 3; });
    c.expect(!broken.add("a", "1") || !broken.add("b", "2"), "a failed write is told");
    broken.finish();
    c.expect(writes == 3, "and nothing is written after it");
}

void historyChecks(Check& c) {
    auto history = [](const string& text, size_t maxRows = kMaxHistoryRows, size_t maxBytes = kMaxHistoryBytes) {
        return pastday::history(in(text), maxRows, maxBytes);
    };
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

    string odd = R"({"n":1})" "\n" + row(3) + R"({"at":"soon","n":2})" "\n" + row(2);
    c.expect(picked(odd, 1200, roomy) == vector<int>{1, 2, 2, 3}, "rows without a time come first");
    // The first row, which is always taken, leaves room for little else: each
    // pass alone would only learn that one row fewer is not enough.
    string uneven = row(0, 99000);
    for (int i = 1; i < 2000; ++i) uneven += row(i);
    int pass = 0;
    auto narrow = pastday::history([&](const function<void(string_view)>& line) { ++pass; in(uneven)(line); }, 1200, 99100);
    c.expect(pass <= 14 && narrow.size() <= 99100 && jsafe::parseOrThrow(narrow).back().at("n") == 1999,
             "very uneven rows: " + to_string(pass) + " passes over the day");
    string growing = text;
    pass = 0;
    auto grown = pastday::history([&](const function<void(string_view)>& line) {
        if (pass++ == 1) growing = row(0) + growing + row(5000) + row(5001);
        in(growing)(line);
    }, 100, roomy);
    c.expect(jsafe::parseOrThrow(grown).back().at("n") == 999, "rows added while reading do not shift the others out");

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
        eventOrderChecks(c);
        logChecks(c);
        fileChecks(c);
        packChecks(c);
        tailChecks(c);
        gateChecks(c);
        zipChecks(c);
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
    cout << "past-days-selftest: all " << c.checks << " checks passed";
    if (c.skipped) cout << " (" << c.skipped << " skipped on this platform)";
    cout << endl;
    return 0;
}

}  // namespace pastday
