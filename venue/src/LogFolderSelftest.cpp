#include "LogFolder.h"
#include "StartInternal.h"

using namespace std;
using namespace tc;

namespace startimpl {
namespace {
struct TestLock {
    PortLock lock;
    void release() {
#ifdef _WIN32
        if (lock.h != INVALID_HANDLE_VALUE) CloseHandle(lock.h);
#else
        if (lock.fd >= 0) ::close(lock.fd);
#endif
        lock = {};
    }
    ~TestLock() { release(); }
};
struct TestFolder {
    fs::path path;
    ~TestFolder() { if (!path.empty()) { error_code ec; fs::remove_all(path, ec); } }
};
}

int cmdLogFolderSelftest(const vector<string>&) {
    int checks = 0, failed = 0;
    auto expect = [&](const string& name, bool ok) {
        ++checks;
        if (!ok) { ++failed; cerr << "FAIL log-folder: " << name << endl; }
    };
    try {
        TestFolder temp;
        for (int i = 0; i < 10 && temp.path.empty(); ++i) {
            auto path = fs::temp_directory_path() / ("anchorbolt-log-folder-selftest-" + randomId());
            if (fs::create_directory(path)) temp.path = path;
        }
        if (temp.path.empty()) throw runtime_error("cannot create temp directory");
        const auto& dir = temp.path;
        auto file = dir / "last-user.json";
        const string a = "app-A_1.0-0123456789abcdef", b = "app-b-fedcba9876543210";
        const string prefix = "this log folder is also used by another app";
        const string mixed = "; the records and logs of the two are mixed in it and on the fleet server they are sent to. ";
        const string own = "Give every app a --log-dir of its own";
        const string defaults = "Without --log-dir the folder is named after the app id, or after the binary when no fleet server is set: give one of the two a --log-dir of its own";
        auto warning = [&](const string& self, bool explicitDir = true) {
            TestLock lock;
            return logFolderWarning(dir, self, explicitDir, lock.lock);
        };
        auto read = [&] {
            string data;
            if (fileutil::readSecretFile(file, 4096, data) != fileutil::ReadResult::Ok) return Json();
            return jsafe::parse(data);
        };
        auto names = [&](const string& user) { return read() == Json{{"user", user}}; };
        auto write = [&](const string& data) {
            expect("fixture written", fileutil::writeAtomic(file, data));
        };
        expect("first start is silent", warning(a).empty());
        expect("first start writes whole file", names(a));
        auto modified = fs::last_write_time(file) - chrono::seconds(10);
        fs::last_write_time(file, modified);
        expect("same user is silent", warning(a).empty());
        expect("same user leaves file untouched", fs::last_write_time(file) == modified);
        expect("other user with explicit log dir", warning(b) == prefix + " (" + a + ")" + mixed + own);
        expect("other user rewrites whole file", names(b));
        expect("that user again is silent", warning(b).empty());
        expect("default log dir text", warning(a, false) == prefix + " (" + b + ")" + mixed + defaults);
        TestLock holder;
        expect("folder lock held", lockLogFolder(dir, holder.lock) == FolderLock::Held);
#ifdef _WIN32
        DWORD flags = HANDLE_FLAG_INHERIT;
        expect("handle is not inherited", GetHandleInformation(holder.lock.h, &flags) && !(flags & HANDLE_FLAG_INHERIT));
#else
        expect("descriptor closes on exec", (::fcntl(holder.lock.fd, F_GETFD) & FD_CLOEXEC) != 0);
#endif
        TestLock second;
        auto began = chrono::steady_clock::now();
        expect("second open is busy", lockLogFolder(dir, second.lock) == FolderLock::Busy);
        expect("busy waits about 300 ms", chrono::steady_clock::now() - began >= chrono::milliseconds(280));
        expect("busy and other user give one text", warning(b) == prefix + " (" + a + ")" + mixed + own);
        expect("busy rewrites whole file", names(b));
        expect("busy and self omit name", warning(b) == prefix + mixed + own);
        fs::remove(file);
        expect("busy and missing user omit name", warning(b, false) == prefix + mixed + defaults);
        holder.release();
        expect("released lock is silent", warning(b).empty());
        expect("lock file has no contents", fs::file_size(dir / "in-use.lock") == 0);
        expect("retry fixture held", lockLogFolder(dir, holder.lock) == FolderLock::Held);
        thread ending([&] { this_thread::sleep_for(chrono::milliseconds(100)); holder.release(); });
        auto retried = lockLogFolder(dir, second.lock);
        ending.join();
        expect("ending start releases during retry", retried == FolderLock::Held);
        second.release();
        expect("retry leaves no warning", warning(b).empty());

        fs::remove(dir / "in-use.lock");
        fs::create_directory(dir / "in-use.lock");
        expect("unopenable lock is unknown", lockLogFolder(dir, second.lock) == FolderLock::Unknown);
        expect("unopenable lock alone is silent", warning(b).empty());
        expect("known other user still warns with unknown lock", warning(a) == prefix + " (" + b + ")" + mixed + own);
        fs::remove(dir / "in-use.lock");
#ifndef _WIN32
        auto target = dir / "link-target";
        fs::create_symlink(target, dir / "in-use.lock");
        expect("link to a missing file is unknown", lockLogFolder(dir, second.lock) == FolderLock::Unknown);
        expect("link target is not created", !fs::exists(target));
        expect("link target fixture", fileutil::writeAtomic(target, "x"));
        expect("link to a file is unknown", lockLogFolder(dir, second.lock) == FolderLock::Unknown);
        TestLock other;
        other.lock.fd = ::open(target.c_str(), O_RDWR | O_CLOEXEC);
        expect("link target is not locked", other.lock.fd >= 0 && ::flock(other.lock.fd, LOCK_EX | LOCK_NB) == 0);
        other.release();
        fs::remove(dir / "in-use.lock");
        fs::remove(target);
#endif

        vector<pair<string, string>> odd = {
            {"not JSON", "{"}, {"not object", "[]"},
            {"too large", Json{{"user", b}, {"padding", string(4096, 'x')}}.dump()},
            {"missing user", "{}"}, {"number", "{\"user\":42}"},
            {"line break", Json{{"user", "bad\nname-0123456789abcdef"}}.dump()},
            {"escape", Json{{"user", "bad\x1bname-0123456789abcdef"}}.dump()},
            {"backslash", Json{{"user", "bad\\name-0123456789abcdef"}}.dump()},
            {"space", Json{{"user", "bad name-0123456789abcdef"}}.dump()},
            {"slash", Json{{"user", "bad/name-0123456789abcdef"}}.dump()},
            {"too long", Json{{"user", string(239, 'x') + "-0123456789abcdef"}}.dump()},
            {"no hash", Json{{"user", "bad-name"}}.dump()},
            {"upper-case hash", Json{{"user", "bad-0123456789abcdeF"}}.dump()},
            {"non-ASCII", Json{{"user", "bad-\xc3\xa9-0123456789abcdef"}}.dump()}
        };
        for (const auto& [label, data] : odd) {
            write(data);
            expect(label + " is silent", warning(a).empty());
            expect(label + " replaced with whole file", names(a));
            write(data);
            expect(label + " lock fixture", lockLogFolder(dir, holder.lock) == FolderLock::Held);
            expect(label + " never appears in busy warning", warning(a) == prefix + mixed + own);
            holder.release();
            expect(label + " busy leaves whole file", names(a));
        }
        fs::remove(file);
        fs::create_directory(file);
        expect("directory as last-user is silent", warning(a).empty());
        expect("directory left whole", fs::is_directory(file) && fs::is_empty(file));
        fs::remove(file);
        string longest = string(238, 'x') + "-0123456789abcdef";
        write(Json{{"user", longest}}.dump());
        expect("255 character name accepted", warning(a) == prefix + " (" + longest + ")" + mixed + own);
        expect("final file whole", names(a));
        expect("no temporary files left", distance(fs::directory_iterator(dir), fs::directory_iterator()) == 2);
    } catch (const exception& e) {
        expect(string("exception: ") + e.what(), false);
    }
    cout << "log-folder-selftest: " << checks << " checks, " << failed << " failed\n";
    return failed ? 1 : 0;
}
} // namespace startimpl
