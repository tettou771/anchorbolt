#include "LogFolder.h"
#include "StartInternal.h"
#include "common/E2E.h"

namespace startimpl {
// Not inherited by the app or update steps, like the supervisor lock. Only "would
// block" is Busy, and only when it lasts: a start that is ending lets go of its
// supervisor lock a moment before this one.
FolderLock lockLogFolder(const fs::path& folder, PortLock& lock) {
    auto file = folder / "in-use.lock";
#ifdef _WIN32
    lock.h = CreateFileW(file.wstring().c_str(), GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (lock.h != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(lock.h, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            releaseLogFolder(lock);
            return FolderLock::Unknown;
        }
    }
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

void releaseLogFolder(PortLock& lock) {
#ifdef _WIN32
    if (lock.h != INVALID_HANDLE_VALUE) CloseHandle(lock.h);
#else
    if (lock.fd >= 0) ::close(lock.fd);
#endif
    lock = {};
}

namespace {
bool validHash(const Json& j, const char* key) {
    auto s = jsafe::str(j, key);
    return s.size() == 64 && s.find_first_not_of("0123456789abcdef") == string::npos;
}
bool validMark(const Json& j) {
    if (!j.is_object()) return false;
    if (j.contains("local")) return j.size() == 1 && j["local"].is_boolean() && j["local"] == true;
    for (auto it = j.begin(); it != j.end(); ++it)
        if (it.key() != "server" && it.key() != "token" && it.key() != "id" && it.key() != "joined") return false;
    if (j.contains("joined") && (!j["joined"].is_boolean() || j["joined"] != true)) return false;
    return validHash(j, "server") && validHash(j, "token") &&
        (!j.contains("id") || (j["id"].is_string() && proto::validId(jsafe::str(j, "id"))));
}
bool step(detail::LogFolderStep at, const fs::path& path) {
    return !detail::logFolderForTest || detail::logFolderForTest(at, path);
}
// start's own umask is owner-only. A folder made below a --log-dir gets the mode
// of the umask start was run with instead, without write for others. mkdir gives
// it to the new folder itself, so nobody can put another one in its place first.
// The umask belongs to the whole process, so no other thread of start may exist
// here: a file it made meanwhile would get this umask. If one ever has to be
// started earlier, make the folder in a child process instead.
struct LogDirUmask {
#ifdef _WIN32
    explicit LogDirUmask(bool) {}
#else
    explicit LogDirUmask(bool below) : below(below) { if (below) own = ::umask((g_inheritedUmask & 0077) | 0022); }
    ~LogDirUmask() { if (below) ::umask(own); }
    bool below;
    mode_t own = 0;
#endif
};
string checkLogDirectory(const fs::path& folder, const fs::path& logDir, bool made, string& notice) {
    const string subject = "the folder of this app in it";
#ifdef _WIN32
    (void)made;
    (void)logDir;
    (void)notice;
    error_code ec;
    auto status = fs::symlink_status(folder, ec);
    if (fs::is_symlink(status)) return subject + " is a link";
    if (ec || !fs::is_directory(status)) return subject + " is not a directory";
#else
    auto checkedStat = [](const char* what, struct stat& st) {
        if (detail::logFolderStatForTest) detail::logFolderStatForTest(what, st);
    };
    struct stat base{};
    bool haveBase = ::stat(logDir.c_str(), &base) == 0; // Follow a link chosen as --log-dir.
    if (haveBase) checkedStat("dir", base);
    int fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        struct stat st{};
        if (::lstat(folder.c_str(), &st) != 0) return subject + " cannot be checked";
        checkedStat("folder", st);
        if (S_ISLNK(st.st_mode)) return subject + " is a link";
        if (!S_ISDIR(st.st_mode)) return subject + " is not a directory";
        return subject + (st.st_uid != geteuid() && (!haveBase || st.st_uid != base.st_uid)
                          ? " belongs to another user" : " cannot be opened");
    }
    struct Close { int fd; ~Close() { ::close(fd); } } opened{fd};
    struct stat st{};
    if (::fstat(fd, &st) != 0) return subject + " cannot be checked";
    checkedStat("folder", st);
    if (!S_ISDIR(st.st_mode)) return subject + " is not a directory";
    if (made && (st.st_mode & 0777) != (0700 | (0055 & ~g_inheritedUmask)))
        notice = "the mode of the log folder cannot be set on this disk";
    if (st.st_uid != geteuid() && (!haveBase || st.st_uid != base.st_uid)) {
        // Mapped users may own new files under a different uid on this disk.
        auto name = ".owner-" + randomId();
        int probe = ::openat(fd, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (probe < 0) return subject + " belongs to another user";
        struct stat created{};
        bool readProbe = ::fstat(probe, &created) == 0;
        ::close(probe);
        bool removed = ::unlinkat(fd, name.c_str(), 0) == 0;
        if (readProbe) checkedStat("temporary file", created);
        if (!readProbe || !removed || st.st_uid != created.st_uid) return subject + " belongs to another user";
    }
    // A sticky base protects its entries, not files inside a writable child.
    bool writableBase = haveBase && !(base.st_mode & S_ISVTX);
    if (((st.st_mode & S_IWOTH) && !(writableBase && (base.st_mode & S_IWOTH))) ||
        ((st.st_mode & S_IWGRP) && !(writableBase && (base.st_mode & S_IWGRP) && st.st_gid == base.st_gid)))
        return subject + " can be written by other users";
#endif
    return {};
}
bool writeMark(const fs::path& folder, const Json& mark) {
    if (!fileutil::writeAtomic(folder / "mark.json", dumpSafe(mark) + "\n")) return false;
    fileutil::syncPath(folder, true);
    fileutil::syncPath(folder.parent_path(), true);
    return true;
}
}

Json logFolderMark(const string& server, const string& token) {
    if (server.empty()) return {{"local", true}};
    auto hash = [](const string& s) {
        e2e::Key32 bytes{};
        if (!e2e::sha256((const uint8_t*)s.data(), s.size(), bytes)) return string();
        string out;
        for (auto c : bytes) { out += "0123456789abcdef"[c >> 4]; out += "0123456789abcdef"[c & 15]; }
        return out;
    };
    auto shown = urlForDisplay(server);
    // A redacted address cannot distinguish servers; salt the full address with the token.
    auto scheme = shown.find("://");
    if (shown == "..." || shown == "//..." || (scheme != string::npos && shown.substr(scheme + 3) == "..."))
        shown = token + "\n" + server;
    return {{"server", hash(shown)}, {"token", hash(token)}};
}

fs::path lastLogFolderPath(const fs::path& stateBase, const Json& mark) {
    if (jsafe::boolean(mark, "local")) return {};
    return stateBase / ("last-log-folder-" + jsafe::str(mark, "token").substr(0, 16) + ".json");
}

Json readLogFolderMark(const fs::path& folder) {
    string data;
    if (fileutil::readSecretFile(folder / "mark.json", 4096, data) != fileutil::ReadResult::Ok) return Json();
    auto j = jsafe::parse(data);
    return validMark(j) ? j : Json();
}

int logFolderNumber(const string& name, bool local) {
    string base = local ? "logs-local" : "logs";
    if (name == base) return 1;
    base += '-';
    if (name.compare(0, base.size(), base) != 0) return 0;
    string n = name.substr(base.size());
    if (n.empty() || n.size() > 9 || n[0] == '0' || n.find_first_not_of("0123456789") != string::npos) return 0;
    int v = 0;
    for (char c : n) v = v * 10 + c - '0';
    return v >= 2 ? v : 0;
}

LogFolderResult openLogFolder(const fs::path& parent, const Json& wanted, PortLock& lock, bool belowLogDir) noexcept {
    using Step = detail::LogFolderStep;
    try {
        if (!validMark(wanted)) return {{}, "invalid log folder identity"};
        error_code ec;
        bool made;
        { LogDirUmask mode(belowLogDir); made = fs::create_directories(parent, ec); }
        if (ec) return {{}, ec.message()};
        if (!step(Step::ParentCreated, parent)) return {{}, "log folder open interrupted"};
        const auto logDir = parent.parent_path();
        string notice;
        if (belowLogDir) {
            auto reason = checkLogDirectory(parent, logDir, made, notice);
            if (!reason.empty()) return {{}, reason};
        }
        bool local = jsafe::boolean(wanted, "local");
        map<int, fs::path, greater<int>> folders;
        int highest = 0;
        fs::directory_iterator it(parent, ec), end;
        if (ec) return {{}, ec.message()};
        for (; it != end; it.increment(ec)) {
            if (ec) return {{}, ec.message()};
            int n = logFolderNumber(it->path().filename().string(), local);
            if (!n) continue;
            highest = max(highest, n); // Files and abandoned folders also take a number.
            auto status = it->symlink_status(ec);
            if (ec) { ec.clear(); continue; }
            if (belowLogDir && fs::is_symlink(status)) return {{}, checkLogDirectory(it->path(), logDir, false, notice)};
            if (fs::is_directory(status)) folders.emplace(n, it->path());
        }
        if (ec) return {{}, ec.message()};
        for (const auto& [n, folder] : folders) {
            if (!fs::exists(folder / "mark.json", ec)) { ec.clear(); continue; }
            if (lockLogFolder(folder, lock) == FolderLock::Busy) continue;
            if (!step(Step::BeforeRead, folder)) { releaseLogFolder(lock); return {{}, "log folder open interrupted"}; }
            auto mark = readLogFolderMark(folder);
            bool matches = !mark.is_null() && !jsafe::boolean(mark, "joined") && (local ? jsafe::boolean(mark, "local") :
                !mark.contains("local") && mark["server"] == wanted["server"] && mark["token"] == wanted["token"]);
            if (matches) {
                if (belowLogDir) {
                    auto reason = checkLogDirectory(folder, logDir, false, notice);
                    if (!reason.empty()) { releaseLogFolder(lock); return {{}, reason}; }
                }
                return {folder, {}, notice};
            }
            releaseLogFolder(lock);
        }
        for (int attempt = 0, n = highest + 1; attempt < 1000 && n <= 999999999; ++attempt, ++n) {
            string name = local ? "logs-local" : "logs";
            if (n > 1) name += "-" + to_string(n);
            auto folder = parent / name;
            if (!step(Step::BeforeCreate, folder)) return {{}, "log folder open interrupted"};
            { LogDirUmask mode(belowLogDir); made = fs::create_directory(folder, ec); }
            if (!made) {
                if (ec) return {{}, ec.message()};
                continue;
            }
            if (!step(Step::Created, folder)) return {{}, "log folder open interrupted"};
            if (belowLogDir) {
                auto reason = checkLogDirectory(folder, logDir, true, notice);
                if (!reason.empty()) return {{}, reason};
            }
            if (lockLogFolder(folder, lock) == FolderLock::Busy) continue;
            if (!step(Step::Locked, folder)) { releaseLogFolder(lock); return {{}, "log folder open interrupted"}; }
            if (!step(Step::BeforeMark, folder) || !writeMark(folder, wanted)) {
                releaseLogFolder(lock);
                fs::remove(folder / "in-use.lock", ec);
                fs::remove(folder, ec);
                return {{}, "cannot write log folder mark"};
            }
            if (!step(Step::Marked, folder)) { releaseLogFolder(lock); return {{}, "log folder open interrupted"}; }
            return {folder, {}, notice};
        }
        return {{}, "log folder numbers exhausted"};
    } catch (const system_error& e) {
        releaseLogFolder(lock);
        return {{}, e.code().message()};
    } catch (...) {
        releaseLogFolder(lock);
        return {{}, "cannot open log folder"};
    }
}

bool maySend(const Json& mark, const Json& now) {
    if (!validMark(mark) || !validMark(now) || mark.contains("local") || now.contains("local") ||
        !proto::validId(jsafe::str(now, "id"))) return false;
    bool server = mark["server"] == now["server"], token = mark["token"] == now["token"];
    return (server && token) || ((server || token) && jsafe::str(mark, "id") == jsafe::str(now, "id"));
}

optional<Json> openOlderLogFolder(const fs::path& folder, const fs::path& logDir, PortLock& lock) {
    error_code ec;
    string notice;
    if (!logDir.empty()) {
        if (!checkLogDirectory(folder.parent_path(), logDir, false, notice).empty() ||
            !checkLogDirectory(folder, logDir, false, notice).empty()) return {};
    }
    if (!fs::is_directory(fs::symlink_status(folder, ec)) || ec) return {};
    if (!fs::exists(folder / "mark.json", ec) || ec) return {};
    if (lockLogFolder(folder, lock) == FolderLock::Busy) return {}; // Where locking does not work, go on as openLogFolder does.
    if (!step(detail::LogFolderStep::BeforeRead, folder)) { releaseLogFolder(lock); return {}; }
    auto mark = readLogFolderMark(folder);
    if (mark.is_null() || mark.contains("local")) { releaseLogFolder(lock); return {}; }
    return mark;
}

bool setLogFolderJoined(const fs::path& folder) {
    auto mark = readLogFolderMark(folder);
    if (mark.is_null() || mark.contains("local")) return false;
    if (jsafe::boolean(mark, "joined")) return true;
    mark["joined"] = true;
    return writeMark(folder, mark);
}

bool setLogFolderId(const fs::path& folder, const string& id) {
    if (!proto::validId(id)) return false;
    auto mark = readLogFolderMark(folder);
    if (mark.is_null() || mark.contains("local")) return false;
    if (jsafe::str(mark, "id") == id) return true;
    mark["id"] = id;
    return writeMark(folder, mark);
}
} // namespace startimpl
