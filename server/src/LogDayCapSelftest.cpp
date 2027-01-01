#include "LogDayCap.h"
#include "ServeInternal.h"
#include "common/FileUtil.h"

#include <fstream>
#include <iostream>

using namespace std;
using tc::Json;

namespace logcap {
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
            auto p = fs::temp_directory_path() / ("log-day-cap-selftest-" + to_string(stamp) + "-" + to_string(i));
            if (fs::create_directory(p)) { path = p; return; }
        }
        throw runtime_error("cannot create selftest directory");
    }
    ~TempDir() { error_code ec; fs::remove_all(path, ec); }
};
}

int cmdSelftest(const vector<string>& args) {
    if (!args.empty()) {
        cerr << "usage: anchorbolt-server log-day-cap-selftest" << endl;
        return 2;
    }
    Check c;
    serveimpl::ServeOptions options;
    c.expect(options.maxLogMbPerDay == 0, "default option is unlimited");
    c.expect(serveimpl::parseArgs({"--max-log-mb-per-day", "100000"}, options) && options.maxLogMbPerDay == 100000,
             "maximum CLI cap parses");
    c.expect(serveimpl::parseArgs({"--max-log-mb-per-day", "0"}, options) && options.maxLogMbPerDay == 0,
             "zero CLI cap parses");
    const string date = "2027-01-01", at = "14:24:05";
    auto fresh = [&] { State st; roll(st, date); return st; };
    auto batch = [&](const State& st, vector<uint64_t> sizes, uint64_t limit = 100,
                     uint64_t fileSize = 0, uint64_t posSize = 10, const string& src = "app") {
        return plan(st, src, at, 1234, sizes, posSize, fileSize, limit);
    };
    auto original = fresh();
    auto discarded = batch(original, {100});
    c.expect(toJson(original).is_null() && discarded.closes, "planning alone leaves original state unchanged");
    auto p = batch(fresh(), {30, 60});
    c.expect(p.stored == 2 && !p.lines && !p.closes, "exact cap including pos fits");
    c.expect(toJson(p.next).is_null(), "state without drops writes no day");
    p = batch(fresh(), {30, 61});
    c.expect(p.stored == 1 && p.lines == 1 && p.bytes == 61 && p.closes, "one byte over cuts last row");
    p = batch(fresh(), {91});
    c.expect(!p.stored && p.closes && p.bytes == 91, "first row does not fit; dropped bytes omit pos");
    p = batch(fresh(), {30, 40, 50, 60});
    c.expect(p.stored == 2 && p.lines == 2 && p.bytes == 110, "middle cut stores two rows");
    State closed = p.next;
    c.expect(closed.day.app.full && closed.day.since == 1234 && p.alert, "close and first alert");
    p = batch(closed, {1}, 100, 0, 0);
    c.expect(!p.stored && !p.closes && !p.alert && p.next.day.app.lines == 3,
             "small row stays dropped after closing, no second alert");
    c.expect(full(closed.day, 100) && full(closed.day, 50) && !full(closed.day, 101) && !full(closed.day, 0),
             "full is evaluated against cap in force");
    p = batch(closed, {kMiB}, 100, 90, 10, "sup");
    c.expect(p.stored == 1 && !p.lines, "supervisor extra MiB fits at its exact end despite app full");
    p = batch(closed, {kMiB + 1}, 100, 90, 10, "sup");
    c.expect(!p.stored && p.closes && p.next.day.sup.full, "supervisor extra MiB ends");
    auto both = p.next;
    p = batch(both, {1}, 200);
    c.expect(p.stored == 1 && p.reopened && !p.next.day.app.full && !p.next.day.sup.full && !p.alert,
             "raised cap opens both; alert does not repeat");
    c.expect(totals(p.next.day).lines == totals(both.day).lines, "reopening keeps totals");
    c.expect(!batch(p.next, {1}, 300).reopened, "raising an already open cap does not repeat again");
    p = batch(both, {1}, 50);
    c.expect(!p.stored && !p.reopened && p.next.day.app.full, "lower cap keeps closed sources closed");
    p = batch(fresh(), {41}, 50);
    c.expect(p.closes, "open source judged against lower cap");
    p = batch(both, {5000000}, 0);
    c.expect(p.stored == 1 && p.reopened && !p.next.day.app.full && !p.next.day.sup.full,
             "removing cap opens both");
    p = batch(fresh(), {5000000, 5000000}, 0);
    c.expect(p.stored == 2 && toJson(p.next).is_null(), "unlimited from start does not persist state");
    p = batch(closed, {300}, 200);
    c.expect(p.closes && !p.reopened && p.next.day.limit == 200,
             "raised cap that still cannot fit only closes under new cap");
    auto raised = fromJson(toJson(p.next));
    State raisedReplay = closed;
    readMarker(raisedReplay, reached(p, "app", at), 1234);
    c.expect(toJson(raisedReplay) == toJson(raised), "reached under raised cap restores closure without again");
    p = batch(raised, {1}, 200, 0, 0, "sup");
    c.expect(p.stored == 1 && !p.reopened && p.next.day.app.full,
             "later supervisor batch stores without a deferred again or reopening app");
    p = batch(both, {300}, 200);
    raisedReplay = both;
    readMarker(raisedReplay, reached(p, "app", at), 1234);
    c.expect(toJson(raisedReplay) == toJson(p.next) && !raisedReplay.day.sup.full,
             "reached under raised cap opens both before reclosing its source");
    auto unlimited = batch(both, {1}, 0).next;
    p = batch(unlimited, {300}, 200);
    raisedReplay = unlimited;
    readMarker(raisedReplay, reached(p, "app", at), 1234);
    c.expect(toJson(raisedReplay) == toJson(p.next), "reached after unlimited restores the newly closed source");
    p = batch(both, {}, 200);
    c.expect(!p.reopened && toJson(p.next) == toJson(both), "empty probe does not reopen or change cap state");
    p = batch(closed, {1}, 200);
    p = batch(p.next, {300}, 200);
    c.expect(p.closes && !p.alert, "reclose same day does not alert again");
    State rolled = closed;
    c.expect(!roll(rolled, "2027-01-02") && rolled.ended && rolled.ended->date == date &&
             !rolled.day.app.full && !totals(rolled.day).lines, "new date opens and moves drops to ended");
    p = batch(rolled, {100});
    c.expect(p.alert && p.next.alerted == "2027-01-02", "next day alerts again");
    auto lost = roll(p.next, "2027-01-03");
    c.expect(lost && lost->date == date && p.next.ended->date == "2027-01-02", "second ended day displaces older pending total");
    auto quiet = fresh(); roll(quiet, "2027-01-02");
    c.expect(!quiet.ended, "day without drops leaves no ended");
    quiet = closed; roll(quiet, "2026-12-31");
    c.expect(quiet.ended && quiet.day.date == "2026-12-31" && !quiet.day.app.full, "earlier date also rolls");
    c.expect(toJson(fromJson(toJson(quiet))) == toJson(quiet), "JSON round trip including ended and alert");
    vector<Json> malformed = {nullptr, true, 4, "day", Json::array(), Json::object()};
    for (const string key : {"date", "limit", "since", "app", "sup", "alerted", "ended"}) {
        auto j = toJson(quiet); j[key] = Json::array(); malformed.push_back(j);
    }
    for (const string key : {"full", "lines", "bytes", "from", "to"}) {
        auto j = toJson(closed); j["app"][key] = nullptr; malformed.push_back(j);
    }
    auto j = toJson(closed); j["limit"] = -1; malformed.push_back(j);
    j = toJson(closed); j["date"] = "../../oops"; malformed.push_back(j);
    j = toJson(closed); j["app"]["from"] = "24:00:00"; malformed.push_back(j);
    j = toJson(closed); j["app"]["lines"] = 1.5; malformed.push_back(j);
    bool absent = true;
    for (const auto& bad : malformed) absent = toJson(fromJson(bad)).is_null() && absent;
    c.expect(absent, "malformed day shapes and types are absent without throwing");
    p = batch(fresh(), {30, 40, 50, 60});
    auto marker = reached(p, "app", at);
    c.expect(marker["cap"]["lines"] == 2 && marker["cap"]["bytes"] == 110, "reached contains batch drops");
    State replay;
    readMarker(replay, marker, 1234);
    c.expect(toJson(replay) == toJson(p.next), "reached read-back recovers counts, full, since and alert");
    auto reopened = replay.day; reopened.limit = 200;
    readMarker(replay, again(reopened, "15:00:00"), 1300);
    c.expect(!replay.day.app.full && replay.day.limit == 200 && totals(replay.day).lines == 2,
             "again read-back opens and keeps totals");
    readMarker(replay, total(reopened), 1400);
    c.expect(!replay.ended && !totals(replay.day).lines && !replay.day.app.full, "total forgets that day");
    c.expect(!fromJson(toJson(replay)).alerted.empty(), "total leaves a readable alerted-only state");
    replay = fresh(); readMarker(replay, marker, 1234); roll(replay, "2027-01-02");
    auto second = batch(replay, {100});
    readMarker(replay, reached(second, "app", at), 1300);
    readMarker(replay, total(closed.day), 1400);
    c.expect(!replay.ended && replay.day.date == "2027-01-02" && replay.day.app.full,
             "old total leaves current day's drops alone");
    replay = closed; auto other = marker; other["cap"]["day"] = "2026-12-31";
    readMarker(replay, other, 1200);
    c.expect(replay.day.date == "2026-12-31" && replay.ended && replay.ended->date == date,
             "reached for another day rolls first");
    c.expect(countText(1234567) == "1,234,567" && countText(1) == "1" && countText(1000) == "1,000",
             "line count separators");
    c.expect(amountText(169 * kMiB) == "169.0 MB" && amountText(6758) == "6.6 KB" && amountText(0) == "0.0 KB",
             "amount formatting");
    c.expect(limitText(40 * kMiB) == "40 MB" && limitText(kMiB + kMiB / 2) == "1.5 MB", "limit formatting");
    auto singular = batch(fresh(), {100});
    c.expect(total(singular.next.day)["text"].get<string>().find("1 line (0.1 KB) was") != string::npos,
             "singular total text");
    c.expect(total(closed.day)["at"] == "23:59:59" && total(closed.day)["cap"]["from"] == at,
             "total time and range");
    reopened.limit = 0;
    c.expect(again(reopened, at)["text"].get<string>().find("(no limit now)") != string::npos, "unlimited again text");
    {
        using serveimpl::logRowText;
        c.expect(logRowText({{"src", "app"}, {"text", "hello"}}) == "[app] hello", "app text tag");
        c.expect(logRowText({{"src", "sup"}, {"text", "hello"}}) == "[sup] hello", "supervisor text tag");
        c.expect(logRowText({{"src", "sup"}, {"text", "[server] hello"}, {"cap", Json::object()}}) ==
                 "[server] hello", "server tag removes leading prefix");
        c.expect(logRowText({{"src", "app"}, {"text", "[server] hello"}}) == "[app] [server] hello",
                 "venue text cannot supply the server tag");
        string controls, expected = "[app] ";
        for (int ch = 0; ch < 32; ++ch) { controls += (char)ch; expected += ch == 9 ? '\t' : ' '; }
        controls += '\x7f'; expected += ' ';
        for (int ch = 0x80; ch <= 0x9f; ++ch) { controls += '\xc2'; controls += (char)ch; expected += ' '; }
        controls += "\xe2\x80\xa8\xe2\x80\xa9"; expected += "  ";
        string kept = "\xc3\xa9\xc2\xa0\xe6\x97\xa5";
        c.expect(logRowText({{"src", "app"}, {"text", controls + kept}}) == expected + kept,
                 "all C0 except tab, DEL, C1 and Unicode separators become one space; other UTF-8 stays");
    }
    try {
        using namespace serveimpl;
        TempDir dir;
        LogIngest ing;
        ing.loaded = true;
        ing.pos["app"] = {"venue.jsonl", 10};
        c.expect(saveLogPos(dir.path, ing, PosSync::File), "write initial position copies");
        p = batch(fresh(), {30, 40, 50, 60});
        Json first = {{"at", at}, {"src", "app"}, {"text", "one"}};
        Json last = {{"at", at}, {"src", "app"}, {"text", "two"},
                     {"pos", {{"file", "venue.jsonl"}, {"end", 999}, {"lines", p.stored}, {"n", ing.files.gen + 1}}}};
        string name = "log-" + date + ".jsonl";
        c.expect(fileutil::appendDurable(dir.path / name, dumpSafeRow(first) + dumpSafeRow(last) + dumpSafeRow(marker)),
                 "append partial batch and marker past copy");
        LogIngest recovered;
        loadLogPos(dir.path, "selftest", recovered);
        c.expect(recovered.pos["app"] == make_pair(string("venue.jsonl"), int64_t(999)),
                 "read-back accepts partial batch's stored line count followed by marker");
        c.expect(recovered.cap.day.app.full && recovered.cap.day.app.lines == 2, "read-back recovers full past copy");
        c.expect(recovered.files.sizes[name] == fs::file_size(dir.path / name), "read-back uses real plain file size");
        LogIngest same;
        loadLogPos(dir.path, "selftest", same);
        c.expect(same.pos == recovered.pos && toJson(same.cap) == toJson(recovered.cap),
                 "position copies with day keep their positions and cap state");
        Json broken = last;
        broken["pos"]["n"] = same.files.gen + 1;
        broken["pos"]["end"] = 2000;
        c.expect(fileutil::appendDurable(dir.path / name, dumpSafeRow(first) + dumpSafeRow(marker) + dumpSafeRow(broken)),
                 "append batch interrupted by cap marker");
        LogIngest interrupted;
        loadLogPos(dir.path, "selftest", interrupted);
        c.expect(interrupted.pos["app"].second == 999, "cap marker ends consecutive-row run");
        Json legacy = {{"app", {{"file", "legacy"}, {"end", 123}}}, {"day", toJson(closed)}};
        c.expect(fileutil::writeAtomic(dir.path / "logpos.json", legacy.dump()), "write legacy-shaped position with day");
        LogIngest old;
        loadLogPos(dir.path, "selftest", old);
        c.expect(old.pos["app"] == make_pair(string("legacy"), int64_t(123)) && old.cap.day.app.full,
                 "legacy position shape with day remains readable");
        AppState view;
        copyLogCap(view, old, date);
        c.expect(view.logCap.venueKeeps && *view.logCap.venueKeeps, "known disk venue keeps files");
        old.pos["sup"] = {"anchorbolt-mem-abc", 1}; copyLogCap(view, old, date);
        c.expect(view.logCap.venueKeeps && !*view.logCap.venueKeeps, "memory supervisor means no venue files");
        old.pos.clear(); old.pos["app"] = {"app-mem-abc", 1}; copyLogCap(view, old, date);
        c.expect(view.logCap.venueKeeps && !*view.logCap.venueKeeps, "memory app means no venue files");
        old.pos.clear(); copyLogCap(view, old, date);
        c.expect(!view.logCap.venueKeeps, "unknown position omits venueKeeps");
        auto totalDir = dir.path / "apps" / "cap-selftest";
        fs::create_directories(totalDir);
        LogIngest ending;
        lock_guard<mutex> endingLock(ending.m);
        ending.loaded = true;
        ending.cap = closed;
        roll(ending.cap, "2027-01-02");
        // A directory at the target file makes append fail on every platform.
        fs::create_directory(totalDir / name);
        finishLogDay(totalDir, "cap-selftest", ending, "2027-01-02");
        c.expect(ending.cap.ended && ending.totalFailing && ending.files.sizes.empty(),
                 "failed total preserves pending day and sizes");
        fs::remove(totalDir / name);
        size_t appsBefore = g_apps.size();
        finishLogDay(totalDir, "cap-selftest", ending, "2027-01-02");
        c.expect(!ending.cap.ended && !ending.totalFailing && ending.files.sizes[name] == fs::file_size(totalDir / name),
                 "total retry succeeds and updates the old file's size");
        c.expect(g_apps.size() == appsBefore, "total writer does not create an app");
        auto bytes = fs::file_size(totalDir / name);
        auto gen = ending.files.gen;
        finishLogDay(totalDir, "cap-selftest", ending, "2027-01-02");
        finishLogDay(totalDir, "cap-selftest", ending, "2027-01-02");
        c.expect(fs::file_size(totalDir / name) == bytes && ending.files.sinceCheckpoint == bytes && ending.files.gen == gen,
                 "same-date helper twice writes neither another total nor another position");
        LogIngest totalCopy;
        loadLogPos(totalDir, "cap-selftest", totalCopy);
        c.expect(!totalCopy.cap.ended && totalCopy.cap.alerted == date, "total completion is saved in position copy");
        g_apps["cap-selftest"].preloaded = true;
        ending.cap = closed;
        ending.cap.day.date = "2026-12-31";
        roll(ending.cap, "2027-01-02");
        finishLogDay(totalDir, "cap-selftest", ending, "2027-01-02");
        c.expect(g_apps.at("cap-selftest").logs.size() == 1 &&
                 g_apps.at("cap-selftest").logs.front().cap["kind"] == "total",
                 "total goes to a preloaded ring");
        g_apps.at("cap-selftest").preloaded = false;
        ending.cap = closed;
        ending.cap.day.date = "2026-12-30";
        roll(ending.cap, "2027-01-02");
        finishLogDay(totalDir, "cap-selftest", ending, "2027-01-02");
        c.expect(g_apps.at("cap-selftest").logs.size() == 1, "total does not go to an unpreloaded ring");
        g_apps.erase("cap-selftest");
        auto midnightDir = dir.path / "apps" / "midnight-selftest";
        fs::create_directories(midnightDir);
        LogIngest midnight;
        lock_guard<mutex> midnightLock(midnight.m);
        midnight.loaded = true;
        midnight.cap = closed;
        g_apps["midnight-selftest"].preloaded = true;
        finishLogDay(midnightDir, "midnight-selftest", midnight, "2027-01-02");
        c.expect(midnight.cap.day.date == "2027-01-02" && !midnight.cap.ended && midnight.files.gen == 1,
                 "midnight helper rolls on ingest state and saves the total once before planning");
        auto midnightPlan = batch(midnight.cap, {30});
        Json newRow = {{"at", "00:00:01"}, {"src", "app"}, {"text", "after midnight"},
                       {"pos", {{"file", "venue.jsonl"}, {"end", 1000}, {"lines", 1}, {"n", midnight.files.gen + 1}}}};
        c.expect(fileutil::appendDurable(midnightDir / "log-2027-01-02.jsonl", dumpSafeRow(newRow)),
                 "append first batch after midnight");
        midnight.cap = std::move(midnightPlan.next);
        {
            lock_guard<mutex> appsLock(g_appsMutex);
            auto& app = g_apps.at("midnight-selftest");
            appendLogRing(app, {newRow});
            c.expect(app.logs.size() == 2 && app.logs.front().cap["kind"] == "total" &&
                     app.logs.front().cap["day"] == date && app.logs.back().text == "after midnight" &&
                     app.logs.front().seq < app.logs.back().seq && newRow["pos"]["n"] == 2,
                     "batch after midnight puts yesterday's total in the ring before its own rows");
        }
        g_apps.erase("midnight-selftest");
        LogIngest quietIngest;
        lock_guard<mutex> quietLock(quietIngest.m);
        quietIngest.loaded = true;
        auto quietDir = dir.path / "quiet";
        finishLogDay(quietDir, "quiet-selftest", quietIngest, date);
        finishLogDay(quietDir, "quiet-selftest", quietIngest, date);
        c.expect(!fs::exists(quietDir) && quietIngest.files.gen == 0,
                 "same-date helper twice without drops writes nothing");
        appendLogRing(view, {first, marker});
        c.expect(view.logs.size() == 2 && view.logs.front().cap.is_null() && view.logs.back().cap == marker["cap"],
                 "ring retains cap only on markers");
    } catch (const exception& e) { c.expect(false, string("file selftest: ") + e.what()); }
    if (c.fails) {
        cerr << "log-day-cap-selftest: " << c.fails << " of " << c.checks << " checks failed" << endl;
        return 1;
    }
    cout << "log-day-cap-selftest: all " << c.checks << " checks passed" << endl;
    return 0;
}

}  // namespace logcap
