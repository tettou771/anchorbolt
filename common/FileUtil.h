#pragma once

#include "OsRandom.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#ifdef _WIN32
#include <chrono>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <thread>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fileutil {

namespace detail {
// Test-only override for deterministic temp-name collisions, on this thread.
inline thread_local std::function<std::uint32_t()> tempNameForTest;
inline thread_local std::function<bool(const std::filesystem::path&)> directorySyncForTest;
inline thread_local std::function<void()> readSecretFileForTest;
}

// Rename a finished temp file over the target. On Windows a file that someone
// has open cannot be replaced, so that is tried again for half a second:
// readers of files this small are gone in a moment.
inline bool replaceFile(const std::filesystem::path& tmp, const std::filesystem::path& target) {
    std::error_code ec;
    std::filesystem::rename(tmp, target, ec);
#ifdef _WIN32
    // 5 = ERROR_ACCESS_DENIED, 32 = ERROR_SHARING_VIOLATION
    for (int i = 0; i < 50 && (ec.value() == 5 || ec.value() == 32); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::filesystem::rename(tmp, target, ec);
    }
#endif
    return !ec;
}

#ifndef _WIN32
// Create a file that must not exist yet, 0600, and open it. One that root makes
// in a directory of another user (a command run with sudo beside a service)
// goes to that user, who could not open it otherwise. The directory is opened
// once, and asked for its owner by descriptor: one that is swapped meanwhile
// cannot give the file to someone else.
inline int createForDirOwner(const std::filesystem::path& p, int flags) {
    flags |= O_CREAT | O_EXCL;
    if (::geteuid() != 0) return ::open(p.c_str(), flags, 0600);
    std::filesystem::path parent = p.parent_path();
    int dir = ::open(parent.empty() ? "." : parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return -1;
    int fd = ::openat(dir, p.filename().c_str(), flags, 0600);
    int err = errno;
    struct stat st;
    if (fd >= 0 && ::fstat(dir, &st) == 0 && st.st_uid != 0 && ::fchown(fd, st.st_uid, st.st_gid) != 0) {
        /* whoever cannot open it says so */
    }
    ::close(dir);
    errno = err;
    return fd;
}
#endif

// The first half of writeAtomic: the data in a new temp file next to target
// (created owner-only on POSIX), flushed and closed. The caller moves tmp into
// place or removes it. False, and no file left, on any failure.
// dirOwner as for writeAtomic. isTempSuffix() in FileUtil.cpp knows the form of the name.
// `fill` gives the data in pieces: it calls its argument with each one, and
// returns false to give up (also when that call returned false).
using WritePiece = std::function<bool(std::string_view)>;
inline bool writeTemp(const std::filesystem::path& target, const std::function<bool(const WritePiece&)>& fill,
                      bool sync, std::filesystem::path& tmp, bool dirOwner = false) {
    namespace fs = std::filesystem;
    std::error_code ec;
    int fd = -1;
    for (int attempt = 0; attempt < 16; ++attempt) {
        std::uint32_t n;
        try {
            if (detail::tempNameForTest) n = detail::tempNameForTest();
            else if (!osrandom::uniform(100000000, n)) return false;
        } catch (...) { return false; }
        tmp = target;
        tmp += ".tmp" + std::to_string(n);
#ifdef _WIN32
        fd = ::_wopen(tmp.c_str(), _O_CREAT | _O_EXCL | _O_BINARY | _O_WRONLY,
                      _S_IREAD | _S_IWRITE);
#else
        fd = dirOwner ? createForDirOwner(tmp, O_WRONLY)
                      : ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
#endif
        if (fd >= 0) break;
        if (errno != EEXIST) return false;
    }
    if (fd < 0) return false;
    auto write = [fd](std::string_view data) {
        size_t done = 0;
        while (done < data.size()) {
#ifdef _WIN32
            int n = ::_write(fd, data.data() + done,
                             (unsigned)(std::min)(data.size() - done, (std::size_t)(std::numeric_limits<int>::max)()));
#else
            ssize_t n = ::write(fd, data.data() + done, data.size() - done);
#endif
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            done += (size_t)n;
        }
        return true;
    };
    bool ok;
    try { ok = fill(write); }
    catch (...) { ok = false; }
#ifdef _WIN32
    if (ok && sync && ::_commit(fd) != 0) ok = false;
    if (::_close(fd) != 0) ok = false;
    (void)dirOwner;
#else
    if (ok && sync && ::fsync(fd) != 0) ok = false;
    if (::close(fd) != 0) ok = false;
#endif
    if (!ok) { fs::remove(tmp, ec); return false; }
    return true;
}
inline bool writeTemp(const std::filesystem::path& target, const std::string& data, bool sync,
                      std::filesystem::path& tmp, bool dirOwner = false) {
    return writeTemp(target, [&](const WritePiece& write) { return write(data); }, sync, tmp, dirOwner);
}

// Write a file atomically: the data goes to a temp file in the same directory
// (created owner-only on POSIX), is flushed and closed, then renamed over the
// target. A crash or a full disk leaves either the old file or the new one,
// never a truncated mix. Returns false on any failure (the old file is left
// as it was). With sync false the temp file is not fsynced: cheaper, but
// after a power loss the target may hold the old data, the new data, or
// (depending on the filesystem) nothing; only for copies that can be rebuilt. With
// dirOwner a file written by root belongs to the owner of its directory.
inline bool writeAtomic(const std::filesystem::path& target, const std::string& data,
                        bool sync = true, bool dirOwner = false) {
    std::error_code ec;
    std::filesystem::path tmp;
    if (!writeTemp(target, data, sync, tmp, dirOwner)) return false;
    if (!replaceFile(tmp, target)) { std::filesystem::remove(tmp, ec); return false; }
    return true;
}

// The same with the data given in pieces (see writeTemp), for one too large to hold.
inline bool writeAtomicPieces(const std::filesystem::path& target,
                              const std::function<bool(const WritePiece&)>& fill) {
    std::error_code ec;
    std::filesystem::path tmp;
    if (!writeTemp(target, fill, true, tmp)) return false;
    if (!replaceFile(tmp, target)) { std::filesystem::remove(tmp, ec); return false; }
    return true;
}

// Append data to a file (created if missing) and, with
// sync, flush it to disk. All or nothing: on any failure the file is cut back
// to its previous size, so a full disk never leaves a torn record behind.
// Returns false on failure. On success `end` (if given) receives the size of
// the file right after this append.
inline bool appendAll(const std::filesystem::path& target, const std::string& data, bool sync,
                      std::uintmax_t* end = nullptr) {
    namespace fs = std::filesystem;
    std::error_code ec;
#ifdef _WIN32
    uintmax_t before = fs::exists(target, ec) ? fs::file_size(target, ec) : 0;
    if (ec) return false;
    bool ok;
    {
        std::ofstream out(target, std::ios::binary | std::ios::app);
        if (!out) return false;
        out.write(data.data(), (std::streamsize)data.size());
        out.flush();
        ok = (bool)out;
    }
    if (!ok) fs::resize_file(target, before, ec);
    else if (end) *end = before + data.size();
    (void)sync;
    return ok;
#else
    int fd = ::open(target.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return false;
    off_t before = ::lseek(fd, 0, SEEK_END);
    if (before < 0) { ::close(fd); return false; }
    size_t done = 0;
    bool ok = true;
    while (done < data.size()) {
        ssize_t n = ::write(fd, data.data() + done, data.size() - done);
        if (n < 0) { ok = false; break; }
        done += (size_t)n;
    }
    off_t after = ok ? ::lseek(fd, 0, SEEK_CUR) : -1;
    if (ok && sync && ::fsync(fd) != 0) ok = false;
    if (!ok && ::ftruncate(fd, before) != 0) { /* best effort */ }
    if (::close(fd) != 0) ok = false;
    if (ok && end) *end = after >= 0 ? (std::uintmax_t)after : (std::uintmax_t)before + data.size();
    return ok;
#endif
}

// appendAll, flushed to disk before it returns.
inline bool appendDurable(const std::filesystem::path& target, const std::string& data,
                          std::uintmax_t* end = nullptr) {
    return appendAll(target, data, true, end);
}

// Flush a file, or with dir a directory (making the renames in it durable),
// to disk. Returns false on failure. A no-op on Windows.
inline bool syncPath(const std::filesystem::path& p, bool dir = false) {
#ifdef _WIN32
    (void)p; (void)dir;
    return true;
#else
    if (dir && detail::directorySyncForTest) return detail::directorySyncForTest(p);
    int fd = ::open(p.c_str(), dir ? (O_RDONLY | O_DIRECTORY) : O_RDONLY);
    if (fd < 0) return false;
    bool ok = ::fsync(fd) == 0;
    int error = errno;
    if (::close(fd) != 0 && ok) return false;
    if (!ok) errno = error;
    return ok;
#endif
}

// Atomically replace target and make both its contents and replacement durable.
// False on any failure, including a directory sync after a successful rename.
bool writeDurable(const std::filesystem::path& target, const std::string& data);

// Write a secret file readable by its owner only, atomically (temp file +
// rename), owner-only from creation on: POSIX mode 0600 (writeAtomic),
// Windows a protected DACL that grants only the owner (the Windows equivalent
// of 0600; nothing is inherited from the directory). Creates the parent
// directory. Flushes contents and attempts the directory flush on POSIX;
// directorySynced reports the latter without changing the file-write result.
// dirOwner as for writeAtomic. Defined in FileUtil.cpp (it needs <windows.h>).
bool writeOwnerOnly(const std::filesystem::path& target, const std::string& data,
                    bool dirOwner = false, bool* directorySynced = nullptr);

// Like writeOwnerOnly, but only when target does not exist yet, decided by
// the filesystem in one step: of several processes that create the same file
// at once exactly one gets Created, and the file is complete from the moment
// it appears. Never replaces anything. POSIX needs a filesystem with hard
// links (link(2)); without them this is Failed.
enum class Create { Created, Exists, Failed };
Create createOwnerOnly(const std::filesystem::path& target, const std::string& data);

// Remove what a createOwnerOnly(target) that died between writing its temp
// file and moving it into place has left: regular files next to target with
// exactly the names it makes, not modified for an hour. Does nothing unless
// target exists, so even a creator that is still alive (stopped for an hour)
// loses nothing: it gets Exists, as it would have.
void removeStaleTemps(const std::filesystem::path& target);

// A secret or registry file, read into data (its final size at once, so no
// reallocation leaves a copy behind; callers wipe secrets). On Windows a file
// that another process holds for a moment (the one that is just moving it into
// place, a virus scanner) is waited for, 2 seconds at most.
enum class ReadResult { Ok, TooLarge, Failed };
ReadResult readSecretFile(const std::filesystem::path& file, std::size_t limit, std::string& data);

} // namespace fileutil
