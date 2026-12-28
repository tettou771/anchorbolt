#include "LogFolder.h"
#include "StartInternal.h"

namespace startimpl {
// Not inherited by the app or update steps, like the supervisor lock. Only "would
// block" is Busy, and only when it lasts: a start that is ending lets go of its
// supervisor lock a moment before this one.
FolderLock lockLogFolder(const fs::path& folder, PortLock& lock) {
    auto file = folder / "in-use.lock";
#ifdef _WIN32
    lock.h = CreateFileW(file.wstring().c_str(), GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lock.h == INVALID_HANDLE_VALUE) return FolderLock::Unknown;
#else
    lock.fd = ::open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock.fd < 0) return FolderLock::Unknown;
#endif
    auto until = chrono::steady_clock::now() + chrono::milliseconds(300);
    FolderLock result;
    for (;;) {
#ifdef _WIN32
        OVERLAPPED ov{};
        if (LockFileEx(lock.h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov)) return FolderLock::Held;
        auto err = GetLastError();
        bool busy = err == ERROR_LOCK_VIOLATION || err == ERROR_IO_PENDING;
#else
        if (::flock(lock.fd, LOCK_EX | LOCK_NB) == 0) return FolderLock::Held;
        bool busy = errno == EWOULDBLOCK;
#endif
        result = busy ? FolderLock::Busy : FolderLock::Unknown;
        if (!busy || chrono::steady_clock::now() >= until) break;
        this_thread::sleep_for(chrono::milliseconds(20));
    }
#ifdef _WIN32
    CloseHandle(lock.h);
#else
    ::close(lock.fd);
#endif
    lock = {};
    return result;
}

// "" when nobody else is known to use the folder. A name that does not have the
// form of a state folder is not known, and never printed.
string logFolderWarning(const fs::path& folder, const string& self, bool ownLogDir, PortLock& lock) {
    auto state = lockLogFolder(folder, lock);
    auto file = folder / "last-user.json";
    string data, user;
    if (fileutil::readSecretFile(file, 4096, data) == fileutil::ReadResult::Ok)
        user = jsafe::str(jsafe::parse(data), "user");
    if (user.size() < 17 || user.size() > 255 ||
        user.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != string::npos ||
        user[user.size() - 17] != '-' ||
        user.find_first_not_of("0123456789abcdef", user.size() - 16) != string::npos) user.clear();
    bool other = !user.empty() && user != self;
    string text;
    if (other || state == FolderLock::Busy) text = "this log folder is also used by another app" + (other ? " (" + user + ")" : string()) +
        "; the records and logs of the two are mixed in it and on the fleet server they are sent to. " +
        (ownLogDir ? "Give every app a --log-dir of its own" :
         "Without --log-dir the folder is named after the app id, or after the binary when no fleet server is set: give one of the two a --log-dir of its own");
    try {
        if (user != self) fileutil::writeAtomic(file, Json{{"user", self}}.dump());
    } catch (...) {} // A failed write must not lose the text.
    return text;
}
} // namespace startimpl
