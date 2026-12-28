#include "LogFolder.h"
#include "StartInternal.h"
#include "VenueStore.h"

using namespace std;
using namespace tc;

namespace startimpl {
bool logPositionSelftest(const fs::path& root);
namespace {
struct TestLock {
    PortLock lock;
    void release() { releaseLogFolder(lock); }
    ~TestLock() { release(); }
};
struct TestFolder {
    fs::path path;
    ~TestFolder() {
        detail::logFolderForTest = {};
        if (!path.empty()) { error_code ec; fs::remove_all(path, ec); }
    }
};
#ifndef _WIN32
struct TestUmask {
    mode_t previous = umask(077);
    ~TestUmask() { umask(previous); }
};
#endif
}

int cmdLogFolderSelftest(const vector<string>&) {
    int checks = 0, failed = 0;
    auto expect = [&](const string& name, bool ok) {
        ++checks;
        if (!ok) { ++failed; cerr << "FAIL log-folder: " << name << endl; }
    };
    try {
#ifndef _WIN32
        TestUmask mask;
#endif
        TestFolder temp;
        temp.path = fs::temp_directory_path() / ("anchorbolt-log-folder-selftest-" + randomId());
        fs::create_directory(temp.path);
        const auto root = temp.path;
        const auto a = logFolderMark("https://fleet.example/api", "Ta");
        const auto b = logFolderMark("https://fleet.example/api", "Tb");
        const auto local = logFolderMark("", "");
        auto write = [&](const fs::path& folder, const string& data) {
            expect("fixture written", fileutil::writeAtomic(folder / "mark.json", data));
        };
        auto open = [&](const fs::path& parent, const Json& mark = Json()) {
            TestLock lock;
            auto r = openLogFolder(parent, mark.is_null() ? a : mark, lock.lock);
            expect("folder opened: " + r.error, !r.folder.empty());
            return r.folder;
        };
        auto dir = root / "identity";
        auto first = open(dir);
        expect("first start", first == dir / "logs" && readLogFolderMark(first) == a);
        expect("same identity", open(dir) == first);
        auto second = open(dir, b);
        expect("second token", second == dir / "logs-2" && readLogFolderMark(second) == b);
        expect("Ta Tb Ta", open(dir) == first);
        expect("another server", open(dir, logFolderMark("https://other.example", "Ta")) == dir / "logs-3");
        expect("server display hash", a == logFolderMark("https://u:p@fleet.example/api?secret=x", "Ta"));
        expect("local separate", open(dir, local) == dir / "logs-local");
        expect("local reused", open(dir, local) == dir / "logs-local");
        for (const string& n : {"logs-0", "logs-1", "logs-02", "logs-0002", "logs-1000000000", "logs-2x", "logs-", "logs-local-1"})
            expect("ignored number " + n, !logFolderNumber(n, false) && !logFolderNumber(n, true));
        auto localParent = root / "local-series";
        TestLock localHolder;
        auto localFirst = openLogFolder(localParent, local, localHolder.lock);
        expect("local second number", open(localParent, local) == localParent / "logs-local-2");
        expect("fleet separate from local numbers", open(localParent) == localParent / "logs");
        localHolder.release();
        expect("local highest matching", open(localParent, local) == localParent / "logs-local-2");
        expect("maximum number", logFolderNumber("logs-999999999", false) == 999999999);
        fs::create_directory(dir / "logs-9"); write(dir / "logs-9", a.dump());
        expect("highest matching wins", open(dir) == dir / "logs-9");

        auto busy = root / "busy";
        TestLock holder, other;
        auto held = openLogFolder(busy, a, holder.lock);
        auto began = chrono::steady_clock::now();
        auto passed = openLogFolder(busy, a, other.lock);
        expect("held folder passed over", held.folder == busy / "logs" && passed.folder == busy / "logs-2");
        expect("busy waits 300 ms", chrono::steady_clock::now() - began >= chrono::milliseconds(280));
#ifdef _WIN32
        DWORD flags = HANDLE_FLAG_INHERIT;
        expect("handle not inherited", GetHandleInformation(holder.lock.h, &flags) && !(flags & HANDLE_FLAG_INHERIT));
#else
        expect("descriptor not inherited", (::fcntl(holder.lock.fd, F_GETFD) & FD_CLOEXEC) != 0);
#endif
        holder.release(); other.release();
        held = openLogFolder(busy, a, holder.lock);
        passed = openLogFolder(busy, a, other.lock);
        expect("two holders reuse both", held.folder == busy / "logs-2" && passed.folder == busy / "logs" && !fs::exists(busy / "logs-3"));
        holder.release(); other.release();
        expect("retry fixture", lockLogFolder(held.folder, holder.lock) == FolderLock::Held);
        thread ending([&] { this_thread::sleep_for(chrono::milliseconds(100)); holder.release(); });
        auto retried = lockLogFolder(held.folder, other.lock);
        ending.join();
        expect("ending holder releases during retry", retried == FolderLock::Held);
        other.release();

        using Step = detail::LogFolderStep;
        for (auto at : {Step::Created, Step::Locked, Step::Marked}) {
            auto stopped = root / ("stop-" + to_string((int)at));
            detail::logFolderForTest = [=](Step s, const fs::path&) { return s != at; };
            auto r = openLogFolder(stopped, a, holder.lock);
            detail::logFolderForTest = {};
            expect("stopped returns error", r.folder.empty() && !r.error.empty());
            expect("restart after step", open(stopped) == stopped / (at == Step::Marked ? "logs" : "logs-2"));
            if (at == Step::Created) expect("missing mark avoids lock creation", !fs::exists(stopped / "logs" / "in-use.lock"));
        }
        auto thrown = root / "throw";
        detail::logFolderForTest = [](Step s, const fs::path&) {
            if (s == Step::Locked) throw runtime_error("stop");
            return true;
        };
        auto stoppedThrow = openLogFolder(thrown, a, holder.lock);
        detail::logFolderForTest = {};
        expect("throw stays inside open", !stoppedThrow.error.empty() && open(thrown) == thrown / "logs-2");
        auto taken = root / "taken-after-create";
        detail::logFolderForTest = [&](Step s, const fs::path& p) {
            if (s == Step::Created && p.filename() == "logs")
                expect("new folder lock taken by another", lockLogFolder(p, other.lock) == FolderLock::Held);
            return true;
        };
        auto next = openLogFolder(taken, a, holder.lock);
        detail::logFolderForTest = {};
        expect("newly created busy folder skipped", next.folder == taken / "logs-2" && !fs::exists(taken / "logs" / "mark.json"));
        holder.release(); other.release();
        auto race = root / "race";
        fs::path won;
        detail::logFolderForTest = [&](Step s, const fs::path&) {
            if (s == Step::BeforeCreate && won.empty()) {
                auto hook = std::move(detail::logFolderForTest);
                detail::logFolderForTest = {};
                won = openLogFolder(race, b, other.lock).folder;
                detail::logFolderForTest = std::move(hook);
            }
            return true;
        };
        auto lost = openLogFolder(race, a, holder.lock);
        detail::logFolderForTest = {};
        expect("two creators reserve different numbers", won == race / "logs" && lost.folder == race / "logs-2");
        expect("race keeps each mark", readLogFolderMark(won) == b && readLogFolderMark(lost.folder) == a);
        holder.release(); other.release();
        // The other creator can also be past its lock already, or not yet have taken it.
        for (bool marked : {false, true}) {
            auto parent = root / (marked ? "race-released" : "race-created");
            detail::logFolderForTest = [&](Step s, const fs::path& p) {
                if (s == Step::BeforeCreate && p.filename() == "logs") {
                    fs::create_directory(p);
                    if (marked) write(p, b.dump());
                }
                return true;
            };
            auto r = openLogFolder(parent, a, holder.lock);
            detail::logFolderForTest = {};
            expect("number of another creator is not taken", r.folder == parent / "logs-2");
            expect("folder of another creator is left alone", marked ? readLogFolderMark(parent / "logs") == b
                                                                      : fs::is_empty(parent / "logs"));
            holder.release();
        }

        auto changed = root / "changed";
        auto old = open(changed);
        detail::logFolderForTest = [&](Step s, const fs::path& p) {
            if (s == Step::BeforeRead) {
                TestLock contender;
                expect("mark read with lock held", lockLogFolder(p, contender.lock) == FolderLock::Busy);
                write(p, b.dump());
            }
            return true;
        };
        auto fresh = openLogFolder(changed, a, holder.lock);
        detail::logFolderForTest = {};
        expect("decision uses mark read under lock", fresh.folder == changed / "logs-2" && readLogFolderMark(old) == b);
        holder.release();

        vector<pair<string, string>> odd = {
            {"not JSON", "{"}, {"not object", "[]"}, {"null", "null"},
            {"too large", Json{{"server", a["server"]}, {"token", a["token"]}, {"padding", string(4096, 'x')}}.dump()},
            {"missing fields", "{}"}, {"number server", Json{{"server", 42}, {"token", a["token"]}}.dump()},
            {"number token", Json{{"server", a["server"]}, {"token", 42}}.dump()},
            {"short hash", Json{{"server", "abc"}, {"token", a["token"]}}.dump()},
            {"uppercase hash", Json{{"server", string(64, 'A')}, {"token", a["token"]}}.dump()},
            {"non-hex hash", Json{{"server", a["server"]}, {"token", string(64, 'g')}}.dump()},
            {"long hash", Json{{"server", string(65, 'a')}, {"token", a["token"]}}.dump()},
            {"non-ASCII hash", Json{{"server", string(62, 'a') + "é"}, {"token", a["token"]}}.dump()},
            {"wrong local type", "{\"local\":1}"}, {"false local", "{\"local\":false}"},
            {"number id", Json{{"server", a["server"]}, {"token", a["token"]}, {"id", 4}}.dump()},
            {"invalid id", Json{{"server", a["server"]}, {"token", a["token"]}, {"id", "../x"}}.dump()}
        };
        int i = 0;
        for (const auto& [label, data] : odd) {
            auto parent = root / ("odd-" + to_string(i++));
            auto bad = parent / "logs";
            fs::create_directories(bad); write(bad, data);
            expect(label + " ignored", open(parent) == parent / "logs-2");
            string after; fileutil::readSecretFile(bad / "mark.json", 8192, after);
            expect(label + " untouched", after == data);
            expect(label + " id refused", !setLogFolderId(bad, "valid"));
        }
        auto missing = root / "missing";
        fs::create_directories(missing / "logs");
        expect("missing mark skipped", open(missing) == missing / "logs-2");
        expect("missing mark leaves no lock", fs::is_empty(missing / "logs"));
        for (bool forLocal : {false, true}) {   // a mark of the other kind under a name of this series
            auto parent = root / (forLocal ? "kind-local" : "kind-fleet");
            string name = forLocal ? "logs-local" : "logs";
            fs::create_directories(parent / name); write(parent / name, (forLocal ? a : local).dump());
            expect("mark of the other kind skipped", open(parent, forLocal ? local : a) == parent / (name + "-2"));
        }
        auto directory = root / "directory";
        fs::create_directories(directory / "logs" / "mark.json");
        expect("directory mark skipped", open(directory) == directory / "logs-2");

        auto unknown = root / "unknown";
        auto u = open(unknown);
        fs::remove(u / "in-use.lock"); fs::create_directory(u / "in-use.lock");
        expect("unavailable lock still uses mark", open(unknown) == u);
        fs::remove(u / "in-use.lock");
#ifndef _WIN32
        auto target = root / "link-target";
        fs::create_symlink(target, u / "in-use.lock");
        expect("missing symlink target not followed", lockLogFolder(u, holder.lock) == FolderLock::Unknown && !fs::exists(target));
        fileutil::writeAtomic(target, "x");
        expect("symlink target not followed", lockLogFolder(u, holder.lock) == FolderLock::Unknown);
        other.lock.fd = ::open(target.c_str(), O_RDWR | O_CLOEXEC);
        expect("target not locked", other.lock.fd >= 0 && ::flock(other.lock.fd, LOCK_EX | LOCK_NB) == 0);
        other.release();
        expect("unknown is not held", holder.lock.fd == -1);
        expect("symlink lock still uses mark", open(unknown) == u);
        fs::remove(u / "in-use.lock");
#endif
        auto blocked = root / "blocked";
        fileutil::writeAtomic(blocked, "file");
        auto denied = openLogFolder(blocked, a, holder.lock);
        expect("file parent returns error", denied.folder.empty() && !denied.error.empty());
#ifndef _WIN32
        if (geteuid() != 0) {
            auto unreadableMark = root / "unreadable-mark";
            auto badMark = open(unreadableMark);
            chmod((badMark / "mark.json").c_str(), 0000);
            expect("unreadable mark skipped", open(unreadableMark) == unreadableMark / "logs-2");
            expect("unreadable mark id refused", !setLogFolderId(badMark, "app-one"));
            chmod((badMark / "mark.json").c_str(), 0600);
            expect("unreadable mark unchanged", readLogFolderMark(badMark) == a);
            auto privateDir = root / "private"; fs::create_directory(privateDir); chmod(privateDir.c_str(), 0500);
            denied = openLogFolder(privateDir, a, holder.lock);
            expect("unwritable parent returns error", denied.folder.empty() && !denied.error.empty());
            chmod(privateDir.c_str(), 0700);
            auto unreadable = root / "unreadable"; fs::create_directory(unreadable); chmod(unreadable.c_str(), 0300);
            denied = openLogFolder(unreadable, a, holder.lock);
            expect("unreadable parent returns error", denied.folder.empty() && !denied.error.empty());
            chmod(unreadable.c_str(), 0700);
        }
#endif
        auto failMark = root / "fail-mark";
        detail::logFolderForTest = [](Step s, const fs::path&) { return s != Step::BeforeMark; };
        denied = openLogFolder(failMark, a, holder.lock);
        detail::logFolderForTest = {};
        expect("failed mark removes created folder", !denied.error.empty() && fs::is_empty(failMark));
        expect("id written", setLogFolderId(first, "app-one"));
        Json named = a; named["id"] = "app-one";
        expect("id keeps hashes, whole mark", readLogFolderMark(first) == named);
        auto stamp = fs::last_write_time(first / "mark.json") - chrono::seconds(10);
        fs::last_write_time(first / "mark.json", stamp);
        expect("same id no write", setLogFolderId(first, "app-one") && fs::last_write_time(first / "mark.json") == stamp);
        expect("invalid id refused", !setLogFolderId(first, "../bad") && readLogFolderMark(first) == named);
        expect("local id refused", !setLogFolderId(dir / "logs-local", "app-one"));
#ifndef _WIN32
        auto mode = [](const fs::path& p) { struct stat st{}; return ::stat(p.c_str(), &st) == 0 ? st.st_mode & 0777 : 0; };
        expect("state modes", mode(dir) == 0700 && mode(first) == 0700);
        auto external = root / "external";
        auto ext = openLogFolder(external, a, holder.lock, true);
        expect("external modes", mode(external) == 0755 && mode(ext.folder) == 0755);
        holder.release();
        chmod(external.c_str(), 0711); chmod(ext.folder.c_str(), 0710);
        ext = openLogFolder(external, a, holder.lock, true);
        expect("existing modes unchanged", mode(external) == 0711 && mode(ext.folder) == 0710);
        unique_ptr<VenueStore> store(newDiskStore(ext.folder, 3, 1048576, "spool-mode"));
        store->acceptedId("accepted-id");
        expect("store records accepted id", jsafe::str(readLogFolderMark(ext.folder), "id") == "accepted-id");
        auto markTime = fs::last_write_time(ext.folder / "mark.json") - chrono::seconds(10);
        fs::last_write_time(ext.folder / "mark.json", markTime);
        store->acceptedId("accepted-id");
        expect("store remembers successful id write", fs::last_write_time(ext.folder / "mark.json") == markTime);
        store->saveCursor(Json::object());
        store->records().add("event", {{"text", "private"}});
        store->records().addImage("image", "test", vector<unsigned char>{1, 2, 3});
        auto pending = store->records().backlog({}, 20);
        for (const auto& r : pending) if (BatchPacker::isImage(r)) expect("undelivered fixture", store->records().giveUp(r));
        expect("spool modes", mode(ext.folder / "spool") == 0700 && mode(ext.folder / "spool" / "undelivered") == 0700);
        for (const auto& e : fs::recursive_directory_iterator(ext.folder))
            if (e.is_regular_file()) expect("private file " + e.path().filename().string(), mode(e.path()) == 0600);
        store->records().closeClean();
        holder.release();
#endif
        expect("log positions", logPositionSelftest(root / "positions"));
    } catch (const exception& e) {
        expect(string("exception: ") + e.what(), false);
    }
    cout << "log-folder-selftest: " << checks << " checks, " << failed << " failed\n";
    return failed ? 1 : 0;
}
} // namespace startimpl
