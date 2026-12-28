#include "LogFolder.h"
#include "StartInternal.h"
#include "VenueStore.h"
#include <regex>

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
#ifndef _WIN32
        detail::logFolderStatForTest = {};
#endif
        if (!path.empty()) { error_code ec; fs::remove_all(path, ec); }
    }
};
#ifndef _WIN32
struct TestUmask {
    mode_t previous = umask(077);
    mode_t inherited = g_inheritedUmask;
    ~TestUmask() { umask(previous); g_inheritedUmask = inherited; }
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
        g_inheritedUmask = 022;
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
        const string hiddenA = "https://u:p/a@fleet.example", hiddenB = "https://u:p/b@fleet.example";
        expect("redacted address fixture", urlForDisplay(hiddenA) == "https://..." && urlForDisplay(hiddenB) == "https://...");
        auto hiddenMark = logFolderMark(hiddenA, "Ta");
        expect("redacted addresses have distinct hashes", hiddenMark["server"] != logFolderMark(hiddenB, "Ta")["server"]);
        expect("redacted address hash is stable", hiddenMark == logFolderMark(hiddenA, "Ta"));
        expect("redacted address hash includes token", hiddenMark["server"] != logFolderMark(hiddenA, "Tb")["server"]);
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
            {"unknown key", Json{{"server", a["server"]}, {"token", a["token"]}, {"future", true}}.dump()},
            {"unknown local key", "{\"local\":true,\"future\":true}"},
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
        for (auto at : {Step::ParentCreated, Step::Created}) {
            auto parent = root / ("replaced-" + to_string((int)at));
            auto target = root / ("private-target-" + to_string((int)at));
            fs::create_directory(target);
            chmod(target.c_str(), 0700);
            detail::logFolderForTest = [&](Step s, const fs::path& p) {
                if (s == at) { fs::remove(p); fs::create_directory_symlink(target, p); }
                return true;
            };
            auto r = openLogFolder(parent, a, holder.lock, true);
            detail::logFolderForTest = {};
            expect("replacement link refused", r.folder.empty() && r.error == "the folder of this app in it is a link");
            expect("replacement target unchanged", mode(target) == 0700 && fs::is_empty(target));
        }
        for (bool atParent : {true, false}) {   // another directory of this user in the new folder's place
            auto logDir = root / (atParent ? "open-dir-parent" : "open-dir-logs");
            fs::create_directory(logDir);
            chmod(logDir.c_str(), 0777);
            auto parent = logDir / "install", target = logDir / "private", moved = logDir / "moved";
            fs::create_directory(target);
            mode_t during = 0;
            detail::logFolderForTest = [&](Step s, const fs::path& p) {
                if (s == (atParent ? Step::ParentCreated : Step::Created)) {
                    during = umask(077);
                    umask(during);
                    fs::rename(p, moved);
                    fs::rename(target, p);
                }
                return true;
            };
            openLogFolder(parent, a, holder.lock, true);
            detail::logFolderForTest = {};
            holder.release();
            expect("mode of an exchanged directory unchanged", mode(atParent ? parent : parent / "logs") == 0700);
            expect("new folder had its mode from the start", mode(moved) == 0755);
            expect("own umask is back", during == 077);
        }
        auto linkParent = root / "linked-parent", linkTarget = root / "parent-target";
        fs::create_directory(linkTarget);
        fs::create_directory_symlink(linkTarget, linkParent);
        auto linked = openLogFolder(linkParent, a, holder.lock, true);
        expect("existing parent link refused", linked.folder.empty() && linked.error == "the folder of this app in it is a link");
        expect("existing parent link target unchanged", mode(linkTarget) == 0700 && fs::is_empty(linkTarget));
        auto linkedLogs = root / "linked-logs";
        fs::create_directory(linkedLogs);
        chmod(linkedLogs.c_str(), 0755);
        fs::create_directory_symlink(linkTarget, linkedLogs / "logs");
        linked = openLogFolder(linkedLogs, a, holder.lock, true);
        expect("linked logs refused", linked.folder.empty() && linked.error == "the folder of this app in it is a link");
        expect("linked logs target unchanged", mode(linkTarget) == 0700 && fs::is_empty(linkTarget));
        chmod(root.c_str(), 0755); // The chosen --log-dir gives no writable-mode exception here.
        for (auto permissions : {0775, 0757}) {
            auto parent = root / ("writable-parent-" + to_string(permissions));
            fs::create_directory(parent);
            chmod(parent.c_str(), permissions);
            auto r = openLogFolder(parent, a, holder.lock, true);
            expect("writable parent refused", r.folder.empty() && r.error == "the folder of this app in it can be written by other users");
            expect("writable parent unchanged", mode(parent) == permissions && fs::is_empty(parent));
        }
        auto writable = root / "writable-logs";
        auto writableLogs = open(writable);
        chmod(writableLogs.c_str(), 0770);
        auto rejected = openLogFolder(writable, a, holder.lock, true);
        expect("matching writable logs refused", rejected.folder.empty() && rejected.error == "the folder of this app in it can be written by other users");
        expect("matching writable logs unchanged", mode(writableLogs) == 0770 && readLogFolderMark(writableLogs) == a);
        const uid_t user = geteuid(), x = user == 12345 ? 12346 : 12345, y = x + 1;
        const string ownerError = "the folder of this app in it belongs to another user";
        const string writeError = "the folder of this app in it can be written by other users";
        const string modeNotice = "the mode of the log folder cannot be set on this disk";
        struct Disk {
            string name;
            mode_t baseMode, folderMode;
            uid_t baseOwner, folderOwner, fileOwner;
            gid_t baseGroup, folderGroup;
            string error;
        };
        for (const auto& disk : vector<Disk>{
            {"fat", 0777, 0777, x, x, x, 42, 42, {}},
            {"fixed-owner", 0755, 0755, x, x, user, 42, 43, {}},
            {"mapped-owner", 0755, 0755, y, x, x, 42, 43, {}},
            {"foreign-sticky", 01777, 0755, 0, x, user, 42, 42, ownerError},
            {"own-sticky", 01777, 0777, 0, user, user, 42, 42, writeError},
            {"wide-folder", 0755, 0777, user, user, user, 42, 42, writeError},
            {"same-group", 0775, 0775, user, user, user, 42, 42, {}},
            {"other-group", 0775, 0775, user, user, user, 42, 43, writeError},
            {"others-only", 0757, 0757, user, user, user, 42, 43, {}},
            {"private-sticky", 01777, 0755, 0, user, user, 42, 42, {}},
            {"unmapped-owner", 0755, 0755, y, x, user, 42, 42, ownerError}
        }) {
            // Exercise both the install folder and matching logs against --log-dir itself.
            for (bool existingLogs : {false, true}) {
                auto parent = root / (disk.name + (existingLogs ? "-logs" : "-install"));
                if (existingLogs) open(parent);
                int probes = 0, folders = 0;
                bool checkingLogs = false;
                detail::logFolderForTest = [&](Step s, const fs::path& p) {
                    if (s == Step::ParentCreated) checkingLogs = false;
                    if (s == Step::BeforeRead || s == Step::Created) checkingLogs = true;
                    return true;
                };
                detail::logFolderStatForTest = [&](const char* what, struct stat& st) {
                    string part = what;
                    if (part == "temporary file") {
                        ++probes;
                        st.st_uid = disk.fileOwner;
                    } else if (part == "dir") {
                        st.st_uid = disk.baseOwner; st.st_gid = disk.baseGroup;
                        st.st_mode = (st.st_mode & ~07777) | disk.baseMode;
                    } else {
                        ++folders;
                        st.st_uid = existingLogs && !checkingLogs ? user : disk.folderOwner;
                        st.st_gid = disk.folderGroup;
                        st.st_mode = (st.st_mode & ~07777) | (existingLogs && !checkingLogs ? 0755 : disk.folderMode);
                    }
                };
                auto r = openLogFolder(parent, a, holder.lock, true);
                holder.release();
                expect(disk.name + " decision", r.error == disk.error &&
                    (disk.error.empty() ? r.folder == parent / "logs" : r.folder.empty()));
                expect(disk.name + " creation notice", r.notice ==
                    (!existingLogs && disk.error.empty() && disk.folderMode != 0755 ? modeNotice : ""));
                if (disk.error.empty()) {
                    auto again = openLogFolder(parent, a, holder.lock, true);
                    holder.release();
                    expect(disk.name + " same folder without notice", again.folder == r.folder &&
                        again.error.empty() && again.notice.empty());
                }
                int expectedProbes = disk.folderOwner != user && disk.folderOwner != disk.baseOwner
                    ? (existingLogs ? (disk.error.empty() ? 2 : 1) : folders) : 0;
                expect(disk.name + " probes only for mapped ownership", probes == expectedProbes);
                for (const auto& e : fs::recursive_directory_iterator(parent))
                    expect(disk.name + " no probe left", e.path().filename() == "logs" ||
                        e.path().filename() == "mark.json" || e.path().filename() == "in-use.lock");
                detail::logFolderForTest = {};
                detail::logFolderStatForTest = {};
            }
        }
        if (user != 0) {
            auto parent = root / "probe-denied";
            fs::create_directory(parent);
            chmod(parent.c_str(), 0500);
            int probes = 0;
            detail::logFolderStatForTest = [&](const char* what, struct stat& st) {
                string part = what;
                st.st_uid = part == "dir" ? y : x;
                if (part == "temporary file") ++probes;
            };
            auto r = openLogFolder(parent, a, holder.lock, true);
            detail::logFolderStatForTest = {};
            chmod(parent.c_str(), 0700);
            expect("failed owner probe refused", r.folder.empty() && r.error == ownerError && probes == 0);
            expect("failed owner probe leaves nothing", fs::is_empty(parent));
        }
        auto baseTarget = root / "base-target", baseLink = root / "base-link";
        fs::create_directory(baseTarget);
        chmod(baseTarget.c_str(), 0777);
        fs::create_directory_symlink(baseTarget, baseLink);
        auto linkedInstall = baseLink / "install";
        fs::create_directory(linkedInstall);
        chmod(linkedInstall.c_str(), 0777);
        auto followed = openLogFolder(linkedInstall, a, holder.lock, true);
        holder.release();
        expect("log-dir link followed for permissions", followed.folder == linkedInstall / "logs" && followed.error.empty());
        auto groupDir = root / "group-dir";
        fs::create_directory(groupDir);
        chmod(groupDir.c_str(), 02755);
        fs::create_directory(groupDir / "plain");
        struct stat plain{}, made{};
        ::stat((groupDir / "plain").c_str(), &plain);
        auto grouped = openLogFolder(groupDir / "install", a, holder.lock, true);
        holder.release();
        ::stat(grouped.folder.c_str(), &made);
        expect("inherited set-group-ID bit is kept", (made.st_mode & 07777) == (0755 | (plain.st_mode & S_ISGID)) &&
               grouped.notice.empty());
        for (const auto& [inherited, permissions] : vector<pair<mode_t, mode_t>>{{022, 0755}, {027, 0750}, {077, 0700}, {002, 0755}}) {
            g_inheritedUmask = inherited;
            auto parent = root / ("umask-" + to_string(inherited));
            auto r = openLogFolder(parent, a, holder.lock, true);
            expect("inherited umask modes", !r.folder.empty() && mode(parent) == permissions && mode(r.folder) == permissions);
            holder.release();
            auto again = openLogFolder(parent, a, holder.lock, true);
            expect("inherited umask reuses folder", again.folder == r.folder && again.error.empty());
            holder.release();
        }
        g_inheritedUmask = 022;
        auto external = root / "external";
        auto ext = openLogFolder(external, a, holder.lock, true);
        expect("external modes", mode(external) == 0755 && mode(ext.folder) == 0755);
        holder.release();
        chmod(external.c_str(), 0711); chmod(ext.folder.c_str(), 0710);
        ext = openLogFolder(external, a, holder.lock, true);
        expect("existing modes unchanged", mode(external) == 0711 && mode(ext.folder) == 0710);
        unique_ptr<VenueStore> store(newDiskStore(ext.folder, 3, 1048576, "spool-mode"));
        store->acceptedId("accepted-id", PushKind::Records);
        expect("store records accepted id", jsafe::str(readLogFolderMark(ext.folder), "id") == "accepted-id");
        auto markTime = fs::last_write_time(ext.folder / "mark.json") - chrono::seconds(10);
        fs::last_write_time(ext.folder / "mark.json", markTime);
        store->acceptedId("accepted-id", PushKind::Logs);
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
        for (bool sharedToken : {true, false}) {
            auto state = root / (sharedToken ? "shared-token" : "separate-tokens");
            auto pathA = lastLogFolderPath(state, a);
            auto pathB = lastLogFolderPath(state, sharedToken ? a : b);
            expect("last folder belongs to state base", pathA.parent_path() == state);
            expect("last folder filename contains only token hash", regex_match(pathA.filename().string(),
                regex("last-log-folder-[0-9a-f]{16}\\.json")) && pathA.filename().string().find("Ta") == string::npos &&
                pathA.filename() == "last-log-folder-" + jsafe::str(a, "token").substr(0, 16) + ".json");
            expect("token determines shared path", (pathA == pathB) == sharedToken);
            expect("local start has no last folder path", lastLogFolderPath(state, local).empty());
            auto makeStore = [&](bool second) {
                auto folder = state / (second ? "binary-b-hash" : "binary-a-hash") / "logs";
                return unique_ptr<VenueStore>(newDiskStore(folder, 3, 1048576,
                    second ? "binary-b-spool" : "binary-a-spool", second ? pathB : pathA));
            };
            Json confirmed = Json::object();
            for (const char* source : {"app", "sup"})
                confirmed[source] = {{"file", "day.log"}, {"offset", 20},
                                     {"acked", {{"file", "day.log"}, {"end", 20}}}};
            for (bool second : {false, true}) {
                auto store = makeStore(second);
                store->records().add("event", {{"text", "accepted"}});
                store->records().add("event", {{"text", "pending"}});
                expect("shared path fixture ack saved", store->records().save(1));
                Json saved = Json::object();
                store->preparePush(saved);
                store->acceptedId("app-one", PushKind::Logs);
                store->acceptedId("app-one", PushKind::Records);
                expect("shared path fixture cursor saved", store->saveCursor(confirmed));
                store->records().closeClean();
            }
#ifndef _WIN32
            expect("last folder file is owner-only", mode(pathA) == 0600 && mode(pathB) == 0600);
#endif
            // Each returning binary reads the last acceptance made by the other.
            // Distinct tokens keep both their log cursors and record floors independent.
            for (bool second : {false, true}) {
                auto store = makeStore(second);
                auto saved = store->loadCursor();
                expect("return starts without a record floor", store->records().from() == 1);
                store->preparePush(saved);
                expect("return sets floor only for shared token", store->records().from() == (sharedToken ? 2 : 1));
                for (const char* source : {"app", "sup"}) {
                    expect("return sets reset only for shared token", jsafe::boolean(saved[source], "reset") == sharedToken);
                    expect("return keeps confirmed log position", saved[source]["acked"] == confirmed[source]["acked"] &&
                        saved[source]["offset"] == 20);
                }
                expect("return persists reset wishes", store->loadCursor() == saved);
                store->acceptedId("app-one", PushKind::Logs);
                store->acceptedId("app-one", PushKind::Records);
                store->records().closeClean();
            }
        }
        expect("log positions", logPositionSelftest(root / "positions"));
    } catch (const exception& e) {
        expect(string("exception: ") + e.what(), false);
    }
    cout << "log-folder-selftest: " << checks << " checks, " << failed << " failed\n";
    return failed ? 1 : 0;
}
} // namespace startimpl
