#pragma once

#include "common/FileUtil.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#ifdef _WIN32
#include <share.h>
#else
#include <fcntl.h>
#include <pwd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// How a change of a registry file ended.
enum class Stored {
    Ok,
    NotFound,   // nothing to change: no entry with that name or id
    Busy,       // the lock was not free in time; nothing was changed
    Failed,     // the file could not be read or written; nothing was changed
};

// Held while a registry file is read, changed and written back, by serve and
// by an `anchorbolt-server` command beside it, so neither undoes the other's
// change with a copy read before it. Waiting ends after kWait: a process that
// keeps the lock costs the callers their change, never an HTTP worker. After
// one wait that ran out, the next callers only try, until the lock is free
// again; a pile of requests is then answered at once.
class RegistryLock {
public:
    static constexpr auto kWait = std::chrono::milliseconds(1500);

    // One per lock file, for the threads of this process.
    struct Gate {
        std::timed_mutex mutex;
        std::atomic<bool> stuck{false};
    };

    RegistryLock(Gate& g, const std::filesystem::path& p, bool wait = true) : gate(g), path(p) {
        auto deadline = std::chrono::steady_clock::now();
        bool patient = wait && !gate.stuck;
        if (patient) deadline += kWait;
        owned = patient ? gate.mutex.try_lock_until(deadline) : gate.mutex.try_lock();
        if (owned) {
            while (!open() && result == Stored::Busy && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (result == Stored::Ok) gate.stuck = false;
        else if (result == Stored::Busy && patient) gate.stuck = true;
    }
    ~RegistryLock() {
#ifdef _WIN32
        if (file) std::fclose(file);
#else
        if (fd >= 0) ::close(fd);
#endif
        if (owned) gate.mutex.unlock();
    }
    RegistryLock(const RegistryLock&) = delete;
    RegistryLock& operator=(const RegistryLock&) = delete;

    // Ok = held; Busy = someone else has it; Failed = no lock file can be made.
    Stored state() const { return result; }

    // Why state() is not Ok, for the log and for a person: the file, and when it
    // cannot be opened also whose it is.
    std::string problem() const {
        if (result != Stored::Failed) return "timed out waiting for " + path.string();
#ifdef _WIN32
        return "cannot open " + path.string();
#else
        std::string why = "cannot open " + path.string() + ": " + std::strerror(err);
        struct stat st;
        bool file = ::lstat(path.c_str(), &st) == 0;
        if (file && S_ISLNK(st.st_mode)) return why + " (it is a symbolic link)";
        if (!file && ::stat(path.parent_path().c_str(), &st) != 0) return why;
        passwd entry, *pw = nullptr;
        char buf[4096];
        if (::getpwuid_r(st.st_uid, &entry, buf, sizeof(buf), &pw) != 0) pw = nullptr;
        return why + (file ? " (it" : " (its directory") + " belongs to " +
               (pw ? std::string(pw->pw_name) : "uid " + std::to_string(st.st_uid)) + ")";
#endif
    }

private:
    bool open() {
#ifdef _WIN32
        // A second opener with no sharing is refused ("N": not inherited).
        // 32 = ERROR_SHARING_VIOLATION, 33 = ERROR_LOCK_VIOLATION; any other
        // refusal does not go away by waiting.
        file = _wfsopen(path.wstring().c_str(), L"wN", _SH_DENYRW);
        unsigned long why = file ? 0 : _doserrno;
        result = file ? Stored::Ok : why == 32 || why == 33 ? Stored::Busy : Stored::Failed;
#else
        if (fd < 0) fd = openFile();
        if (fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            result = Stored::Ok;
        } else {
            err = errno;
            result = fd >= 0 && (err == EWOULDBLOCK || err == EINTR) ? Stored::Busy : Stored::Failed;
        }
#endif
        return result == Stored::Ok;
    }

#ifndef _WIN32
    // The lock file is made once and stays. One that root makes goes to the
    // owner of the directory, or a serve that runs as that user could never
    // take the lock again. To hold it, being allowed to read is enough.
    int openFile() {
        constexpr int flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
        int f = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | flags, 0600);
        if (f >= 0) { fileutil::giveToDirOwner(f, path.parent_path()); return f; }
        if (errno != EEXIST) return f;
        f = ::open(path.c_str(), O_RDWR | flags);
        if (f < 0 && (errno == EACCES || errno == EPERM || errno == EROFS)) f = ::open(path.c_str(), O_RDONLY | flags);
        return f;
    }
#endif

    Gate& gate;
    std::filesystem::path path;
    bool owned = false;
    Stored result = Stored::Busy;
#ifdef _WIN32
    FILE* file = nullptr;
#else
    int fd = -1;
    int err = 0;
#endif
};
