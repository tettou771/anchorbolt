#include "LogDayCap.h"
#include "ServeInternal.h"
#include "Lz4File.h"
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

// These entries belong only to the selftest, including when a check throws.
struct ClearApps {
    vector<string> ids = {"clear-selftest", "clear-empty-selftest", "clear-unknown-selftest"};
    ~ClearApps() {
        using namespace serveimpl;
        { lock_guard<mutex> lock(g_appsMutex); for (const auto& id : ids) g_apps.erase(id); }
        { lock_guard<mutex> lock(g_logIngestMutex); for (const auto& id : ids) g_logIngest.erase(id); }
        { lock_guard<mutex> lock(g_recIngestMutex); for (const auto& id : ids) g_recIngest.erase(id); }
    }
};

void clearSelftest(Check& c) {
    using namespace serveimpl;
    const string date = localStampMs(nowUnixMs(), "%Y-%m-%d"), at = "12:00:00";
    vector<pair<bool, string>> checks;
    auto expect = [&](bool ok, const string& what) { checks.emplace_back(ok, what); };
    try {
        TempDir temp;
        ClearApps cleanup;
        const string id = cleanup.ids[0], empty = cleanup.ids[1], unknown = cleanup.ids[2];
        auto dir = appContentDir(temp.path, id);
        fs::create_directories(dir);
        auto read = [](const fs::path& file) {
            ifstream in(file, ios::binary);
            return string(istreambuf_iterator<char>(in), istreambuf_iterator<char>());
        };
        auto snapshot = [&] {
            map<string, string> files;
            for (const auto& e : fs::directory_iterator(dir))
                if (e.is_regular_file()) files[e.path().filename().string()] = read(e.path());
            return files;
        };
        auto ing = logIngestFor(id);
        ing->loaded = true;
        ing->pos["app"] = {"venue.jsonl", 999};
        ing->pos["sup"] = {"supervisor.jsonl", 456};
        Json first = {{"at", at}, {"src", "app"}, {"text", string(2048, 'a')}};
        Json last = {{"at", at}, {"src", "app"}, {"text", "second"},
                     {"pos", {{"file", "venue.jsonl"}, {"end", 999}, {"lines", 2}, {"n", 1}}}};
        string stored = dumpSafeRow(first) + dumpSafeRow(last);
        uint64_t limit = stored.size();
        State initial;
        roll(initial, date);
        Json lastText = last;
        lastText.erase("pos");
        uint64_t lastSize = dumpSafeRow(lastText).size();
        auto closed = plan(initial, "app", at, 1234, {dumpSafeRow(first).size(), lastSize, 1000},
                           dumpSafeRow(last).size() - lastSize, 0, limit);
        expect(closed.stored == 2 && closed.closes && closed.alert, "real batch stores two rows then closes");
        ing->cap = closed.next;
        string oldData = stored + dumpSafeRow(reached(closed, "app", at));
        string name = "log-" + date + ".jsonl";
        auto path = dir / name;
        expect(fileutil::writeAtomic(path, oldData), "seed capped day with position rows");
        ing->files.sizes[name] = oldData.size();
        expect(saveLogPos(dir, *ing, PosSync::Dir), "checkpoint capped day");
#ifndef _WIN32
        fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read);
#endif
        auto perms = fs::status(path).permissions();
        auto beforePos = ing->pos;
        auto beforeCap = ing->cap;
        const string other = "log-2001-01-01.jsonl", packedOther = "log-2001-01-02.jsonl.lz4";
        expect(fileutil::writeAtomic(dir / other, stored), "seed other plain day");
        string packed;
        expect(lz4file::appendFrame(packed, stored) && fileutil::writeAtomic(dir / packedOther, packed),
               "seed other packed day");
        {
            lock_guard<mutex> lock(g_appsMutex);
            auto& app = g_apps[id];
            appendLogRing(app, {first, last, reached(closed, "app", at)});
            copyLogCap(app, *ing, date);
        }
        uint64_t nextSeq = g_apps.at(id).nextLogSeq;
        auto before = snapshot();
        auto preview = todaysLog(temp.path, id);
        expect(preview.status == 200 && preview.day == date && preview.lines == 2 && preview.bytes == oldData.size() &&
               preview.bytes == g_apps.at(id).logCap.bytes && snapshot() == before, "preview counts without changing files");
        auto result = clearTodaysLog(temp.path, id, date, "alice");
        expect(result.status == 200 && result.cleared && result.day == date && result.lines == 2 &&
               result.bytes == oldData.size(), "clear returns deleted counts");
        string newData = read(path);
        Json row = jsafe::parse(newData);
        expect(row.is_object() && row["cap"]["kind"] == "clear" &&
               row["cap"]["cleared"] == Json{{"bytes", oldData.size()}, {"lines", 2}} &&
               newData == dumpSafeRow(row), "day holds only one clear marker");
        expect(ing->files.sizes[name] == newData.size() && fs::status(path).permissions() == perms &&
               ing->pos == beforePos, "clear keeps positions and permissions, updates size");
        State opened = beforeCap;
        reopen(opened.day);
        expect(toJson(ing->cap) == toJson(opened), "clear opens cap and keeps dropped totals and alerted");
        const auto& app = g_apps.at(id);
        expect(app.preloaded && app.logs.size() == 1 && app.logs.front().cap == row["cap"] &&
               app.logs.front().seq == nextSeq && app.nextLogSeq == nextSeq + 1 && app.logCap.bytes == newData.size() &&
               toJson(app.logCap.state) == toJson(opened), "ring contains only clear marker with continuing sequence");
        auto events = dir / ("alert-" + date + ".jsonl");
        Json event = jsafe::parse(read(events));
        expect(event.is_object() && event["event"] == "log-clear" && event["text"] ==
               "today's log cleared by alice: " + amountText(oldData.size()) +
               ", 2 lines (1 line had not been stored)", "one clear event with dropped count");
        expect(read(dir / other) == stored && read(dir / packedOther) == packed, "other day bytes stay untouched");
        LogIngest recovered;
        loadLogPos(dir, id, recovered);
        expect(recovered.pos == beforePos && toJson(recovered.cap) == toJson(opened) &&
               recovered.files.sizes[name] == newData.size(), "fresh load preserves cleared positions and state");
        before = snapshot();
        auto gen = ing->files.gen;
        result = clearTodaysLog(temp.path, id, date, "alice");
        preview = todaysLog(temp.path, id);
        expect(result.status == 200 && !result.cleared && !result.lines && !result.bytes &&
               !preview.lines && !preview.bytes && lz4file::dayExists(path) && snapshot() == before &&
               ing->files.gen == gen && g_apps.at(id).nextLogSeq == nextSeq + 1,
               "second clear writes no row, event or position; marker remains downloadable");
        result = clearTodaysLog(temp.path, id, "2000-01-01", "alice");
        expect(result.status == 409 && result.day == date && snapshot() == before && ing->files.gen == gen,
               "wrong date returns today and changes nothing");
        expect(todaysLog(temp.path, unknown).status == 404 &&
               clearTodaysLog(temp.path, unknown, date, "alice").status == 404 &&
               !fs::exists(appContentDir(temp.path, unknown)) && !g_logIngest.count(unknown),
               "unknown app makes no folder or ingest entry");
        g_apps[empty] = AppState{};
        auto emptyIngest = logIngestFor(empty);
        result = clearTodaysLog(temp.path, empty, date, "alice");
        expect(result.status == 200 && !result.cleared && !fs::exists(appContentDir(temp.path, empty)) &&
               emptyIngest->files.gen == 0, "empty known app writes nothing");

        auto emptyDir = appContentDir(temp.path, empty);
        fs::create_directories(emptyDir);
        auto oversized = plan(initial, "app", at, 1234, {limit + 1}, 0, 0, limit);
        expect(!oversized.stored && oversized.closes, "oversized first line closes without storing a line");
        string onlyMarker = dumpSafeRow(reached(oversized, "app", at));
        expect(fileutil::writeAtomic(emptyDir / name, onlyMarker), "seed marker-only closed day");
        emptyIngest->cap = oversized.next;
        emptyIngest->files.sizes[name] = onlyMarker.size();
        expect(saveLogPos(emptyDir, *emptyIngest, PosSync::Dir), "checkpoint marker-only closed day");
        result = clearTodaysLog(temp.path, empty, date, "alice");
        Json emptyRow = jsafe::parse(read(emptyDir / name));
        expect(result.status == 200 && result.cleared && !result.lines && !result.bytes &&
               !emptyIngest->cap.day.app.full && !emptyIngest->cap.day.sup.full && !emptyIngest->cap.day.since &&
               emptyRow.is_object() && emptyRow["cap"]["kind"] == "clear" &&
               emptyRow["cap"]["cleared"]["lines"] == 0, "clear reopens marker-only day with zero lines");
        auto emptyEvents = emptyDir / ("alert-" + date + ".jsonl");
        string emptyEvent = read(emptyEvents);
        expect(jsafe::parse(emptyEvent).value("event", "") == "log-clear" &&
               g_apps.at(empty).logs.size() == 1 && g_apps.at(empty).logs.front().cap == emptyRow["cap"],
               "marker-only clear writes a row and event");
        auto fitting = plan(emptyIngest->cap, "app", at, 1400, {lastSize}, 0,
                            emptyIngest->files.sizes[name], limit);
        expect(fitting.stored == 1 && !fitting.alert, "fitting line can be stored after marker-only clear");
        auto emptyGen = emptyIngest->files.gen;
        result = clearTodaysLog(temp.path, empty, date, "alice");
        expect(result.status == 200 && !result.cleared && !result.lines &&
               read(emptyDir / name) == dumpSafeRow(emptyRow) && read(emptyEvents) == emptyEvent &&
               emptyIngest->files.gen == emptyGen, "another marker-only clear changes nothing");

        // Step 4 alone, then step 5 alone, using the same writes as the action.
        for (const string stage : {"before", "after", "tiny", "equal"}) {
            auto crashDir = temp.path / stage;
            fs::create_directory(crashDir);
            LogIngest checkpoint;
            checkpoint.loaded = true;
            checkpoint.pos = beforePos;
            checkpoint.cap = beforeCap;
            string replacement = dumpSafeRow(cleared(opened.day, at, "alice", oldData.size(), 2));
            string original = stage == "tiny" ? dumpSafeRow(last) : oldData;
            if (stage == "equal") {
                original = dumpSafeRow(last);
                original.insert(original.size() - 1, replacement.size() - original.size(), ' ');
            }
            expect(fileutil::writeAtomic(crashDir / name, original), stage + ": write old day");
            checkpoint.files.sizes[name] = original.size();
            expect(saveLogPos(crashDir, checkpoint, PosSync::Dir), stage + ": save closed state");
            reopen(checkpoint.cap.day);
            expect(saveLogPos(crashDir, checkpoint, PosSync::File), stage + ": save step 4");
            if (stage != "before")
                expect(fileutil::writeAtomic(crashDir / name, replacement), stage + ": replace at step 5");
            LogIngest crash;
            loadLogPos(crashDir, id, crash);
            expect(crash.pos == beforePos && toJson(crash.cap) == toJson(opened),
                   stage + ": crash recovery keeps positions, open cap and undoubled totals");
            expect(crash.files.sizes[name] == fs::file_size(crashDir / name), stage + ": recovered size is actual");
            if (stage == "before") {
                auto next = plan(crash.cap, "app", at, 1400, {1}, 0, original.size(), limit);
                expect(next.closes && !next.stored && !next.alert, "step 4 crash: old size recloses without another alert");
            }
        }

        // A plain day with an older packed part after the server clock went back.
        string small = dumpSafeRow(last), compressed;
        expect(lz4file::appendFrame(compressed, dumpSafeRow(first)) &&
               fileutil::writeAtomic(path.string() + ".lz4", compressed) && fileutil::writeAtomic(path, small),
               "seed packed and plain parts of today");
        ing->cap = initial;
        ing->files.sizes[name] = small.size();
        expect(saveLogPos(dir, *ing, PosSync::Dir), "save uncapped day");
        preview = todaysLog(temp.path, id);
        expect(preview.lines == 2 && preview.bytes == stored.size(), "preview counts both parts using uncompressed bytes");
        result = clearTodaysLog(temp.path, id, date, "bob");
        expect(result.status == 200 && result.cleared && result.lines == 2 && result.bytes == stored.size() &&
               !fs::exists(path.string() + ".lz4") && !fs::exists(path.string() + ".lz4.tmpclear") &&
               ing->pos == beforePos,
               "clear works below cap and removes today's packed part");
        expect(fileutil::writeAtomic(path, small), "seed one small plain row below cap");
        ing->files.sizes[name] = small.size();
        expect(saveLogPos(dir, *ing, PosSync::Dir), "checkpoint small plain day");
        result = clearTodaysLog(temp.path, id, date, "bob");
        expect(result.status == 200 && result.cleared && result.lines == 1 && result.bytes == small.size(),
               "clear small plain day below cap");

        // A checkpoint failure leaves the day intact and restores the closed cap.
        expect(fileutil::writeAtomic(path, oldData), "seed day for checkpoint failure");
        ing->cap = beforeCap;
        ing->files.sizes[name] = oldData.size();
        expect(saveLogPos(dir, *ing, PosSync::Dir), "save state before failed clear");
        fs::remove(dir / "logpos.checkpoint.json");
        fs::create_directory(dir / "logpos.checkpoint.json");
        string oldEvents = read(events);
        result = clearTodaysLog(temp.path, id, date, "alice");
        expect(result.status == 500 && !result.cleared && read(path) == oldData &&
               toJson(ing->cap) == toJson(beforeCap) && ing->pos == beforePos && read(events) == oldEvents,
               "failed checkpoint restores cap and deletes nothing");
        fs::remove(dir / "logpos.checkpoint.json");
        expect(saveLogPos(dir, *ing, PosSync::Dir), "repair checkpoint after failure test");
        // A non-empty directory prevents moving the packed part aside.
        fs::path packedPath = path.string() + ".lz4", aside = packedPath.string() + ".tmpclear";
        expect(fileutil::writeAtomic(packedPath, compressed), "seed packed part for failed clears");
        fs::create_directory(aside);
        expect(fileutil::writeAtomic(aside / "keep", "collision"), "block packed rename with a non-empty directory");
        result = clearTodaysLog(temp.path, id, date, "alice");
        expect(result.status == 500 && !result.cleared && read(path) == oldData && read(packedPath) == compressed &&
               read(aside / "keep") == "collision" && toJson(ing->cap) == toJson(beforeCap) &&
               ing->pos == beforePos && ing->files.sizes[name] == oldData.size() && read(events) == oldEvents,
               "failed packed rename restores cap, keeps both files and writes no event");
        LogIngest renameFailed;
        loadLogPos(dir, id, renameFailed);
        expect(renameFailed.pos == beforePos && toJson(renameFailed.cap) == toJson(beforeCap),
               "failed packed rename restores durable position copies");
        fs::remove_all(aside);
        // A deterministic collision fails only the day-file replacement.
        struct TempNames {
            function<uint32_t()> previous = fileutil::detail::tempNameForTest;
            ~TempNames() { fileutil::detail::tempNameForTest = std::move(previous); }
        } tempNames;
        fileutil::detail::tempNameForTest = [] { return uint32_t(12345); };
        expect(fileutil::writeAtomic(path.string() + ".tmp12345", "collision"), "seed day temp collision");
        result = clearTodaysLog(temp.path, id, date, "alice");
        expect(result.status == 500 && !result.cleared && read(path) == oldData &&
               read(packedPath) == compressed && !fs::exists(aside) &&
               toJson(ing->cap) == toJson(beforeCap) && ing->pos == beforePos && read(events) == oldEvents,
               "failed replacement restores packed name and cap, and deletes nothing");
        LogIngest failed;
        loadLogPos(dir, id, failed);
        expect(failed.pos == beforePos && toJson(failed.cap) == toJson(beforeCap),
               "failed clear restores durable position copies too");
    } catch (const exception& e) { expect(false, string("clear selftest: ") + e.what()); }
    if (localStampMs(nowUnixMs(), "%Y-%m-%d") != date) {
        cout << "SKIP clear selftest: server date changed" << endl;
        return;
    }
    for (const auto& [ok, what] : checks) c.expect(ok, what);
}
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
    const vector<vector<string>> zones = {
        {"UTC", "+0000", "UTC"}, {"GMT", "+0000", "UTC"}, {"JST", "+0900", "JST"},
        {"PST", "-0800", "PST"}, {"+09", "+0900", "UTC+09:00"}, {"-03", "-0300", "UTC-03:00"},
        {"", "+0530", "UTC+05:30"}, {"", "-0330", "UTC-03:30"},
        {"Tokyo Standard Time", "+0900", "UTC+09:00"}, {"JST", "+09:00", "server time"},
        {"UTC", "+0900", "UTC+09:00"}, {"GMT", "-0300", "UTC-03:00"},   // TZ=UTC-9, TZ=GMT+3
        {"UT", "+0900", "UTC+09:00"}, {"Z", "+0900", "UTC+09:00"},
        {"GMT", "-0000", "UTC"}, {"ABCDE", "+0100", "ABCDE"}, {"ABCDEF", "+0100", "UTC+01:00"},
        {"Jst", "+0900", "UTC+09:00"}, {"JST", "x0900", "server time"},
        {"JST", "+09x0", "server time"}, {"JST", "", "server time"}
    };
    for (const auto& zone : zones)
        c.expect(zoneText(zone[0], zone[1]) == zone[2], "zone text: " + zone[0] + " / " + zone[1]);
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
        // U+061C, 200B, 200E, 200F, 202A-202E, 2066-2069, FEFF; then their neighbours (ZWJ and others), kept.
        const vector<string> marks = {"\xd8\x9c", "\xe2\x80\x8b", "\xe2\x80\x8e", "\xe2\x80\x8f", "\xe2\x80\xaa",
            "\xe2\x80\xab", "\xe2\x80\xac", "\xe2\x80\xad", "\xe2\x80\xae", "\xe2\x81\xa6", "\xe2\x81\xa7",
            "\xe2\x81\xa8", "\xe2\x81\xa9", "\xef\xbb\xbf"};
        bool spaces = true;
        for (const auto& mark : marks)
            spaces = logRowText({{"src", "app"}, {"text", mark + "x"}}) == "[app]  x" && spaces;
        c.expect(spaces, "direction marks and zero-width characters become one space");
        kept = "\xd8\x9b\xe2\x80\x8d\xe2\x80\x90\xe2\x80\xaf\xe2\x81\xa5\xe2\x81\xaa\xef\xbb\xbe";
        c.expect(logRowText({{"src", "app"}, {"text", kept}}) == "[app] " + kept, "characters next to them stay");
        auto clear = cleared(both.day, at, "alice", 40 * kMiB, 291204);
        c.expect(clear["text"] == "[server] today's log was cleared by alice: 40.0 MB, 291,204 lines" &&
                 cleared(both.day, at, "alice", 1024, 1)["text"] ==
                 "[server] today's log was cleared by alice: 1.0 KB, 1 line", "clear plural and singular text");
        c.expect(clear["cap"]["kind"] == "clear" && clear["cap"]["day"] == date &&
                 clear["cap"]["limit"] == both.day.limit && clear["cap"]["lines"] == totals(both.day).lines &&
                 clear["cap"]["bytes"] == totals(both.day).bytes &&
                 clear["cap"]["cleared"] == Json{{"bytes", 40 * kMiB}, {"lines", 291204}}, "clear cap fields");
        State opened = both;
        reopen(opened.day);
        c.expect(!opened.day.app.full && !opened.day.sup.full && !opened.day.since &&
                 opened.day.limit == both.day.limit && totals(opened.day).lines == totals(both.day).lines &&
                 opened.alerted == both.alerted, "reopen keeps limit, totals and alert");
        State clearReplay = both;
        readMarker(clearReplay, clear, 1400);
        c.expect(toJson(clearReplay) == toJson(opened), "clear replay opens both and preserves state");
        clearReplay = {};
        readMarker(clearReplay, clear, 1400);
        c.expect(!clearReplay.day.app.full && !clearReplay.day.sup.full && !clearReplay.day.since &&
                 totals(clearReplay.day).lines == totals(both.day).lines &&
                 totals(clearReplay.day).bytes == totals(both.day).bytes && clearReplay.alerted == date,
                 "clear replay without state restores totals and alert");
        auto afterClear = batch(opened, {30});
        c.expect(afterClear.stored == 1 && !afterClear.alert, "clear permits storing again");
        auto reclosed = batch(afterClear.next, {200});
        c.expect(reclosed.closes && !reclosed.alert, "second close after clear does not alert");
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
    clearSelftest(c);
    if (c.fails) {
        cerr << "log-day-cap-selftest: " << c.fails << " of " << c.checks << " checks failed" << endl;
        return 1;
    }
    cout << "log-day-cap-selftest: all " << c.checks << " checks passed" << endl;
    return 0;
}

}  // namespace logcap
