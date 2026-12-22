#pragma once

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <thread>
#ifdef _WIN32
#include <share.h>
#else
#include <fcntl.h>
#include <sys/file.h>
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

    RegistryLock(Gate& g, const std::filesystem::path& path, bool wait = true) : gate(g) {
        auto deadline = std::chrono::steady_clock::now();
        bool patient = wait && !gate.stuck;
        if (patient) deadline += kWait;
        owned = patient ? gate.mutex.try_lock_until(deadline) : gate.mutex.try_lock();
        if (owned) {
            while (!open(path) && result == Stored::Busy && std::chrono::steady_clock::now() < deadline)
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

private:
    bool open(const std::filesystem::path& path) {
#ifdef _WIN32
        // A second opener with no sharing is refused ("N": not inherited).
        file = _wfsopen(path.wstring().c_str(), L"wN", _SH_DENYRW);
        result = file ? Stored::Ok : errno == EACCES ? Stored::Busy : Stored::Failed;
#else
        if (fd < 0) fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0) result = Stored::Failed;
        else if (::flock(fd, LOCK_EX | LOCK_NB) == 0) result = Stored::Ok;
        else result = errno == EWOULDBLOCK || errno == EINTR ? Stored::Busy : Stored::Failed;
#endif
        return result == Stored::Ok;
    }

    Gate& gate;
    bool owned = false;
    Stored result = Stored::Busy;
#ifdef _WIN32
    FILE* file = nullptr;
#else
    int fd = -1;
#endif
};
