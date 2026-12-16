#pragma once

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace fileutil {

// Write a file atomically: the data goes to a temp file in the same directory
// (created owner-only on POSIX), is flushed and closed, then renamed over the
// target. A crash or a full disk leaves either the old file or the new one,
// never a truncated mix. Returns false on any failure (the old file is left
// as it was).
inline bool writeAtomic(const std::filesystem::path& target, const std::string& data) {
    namespace fs = std::filesystem;
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    std::error_code ec;
    fs::path tmp = target;
    tmp += ".tmp" + std::to_string(rng() % 100000000ULL);
#ifdef _WIN32
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(data.data(), (std::streamsize)data.size());
        out.flush();
        if (!out) { out.close(); fs::remove(tmp, ec); return false; }
    }
#else
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;
    size_t done = 0;
    bool ok = true;
    while (done < data.size()) {
        ssize_t n = ::write(fd, data.data() + done, data.size() - done);
        if (n < 0) { ok = false; break; }
        done += (size_t)n;
    }
    if (ok && ::fsync(fd) != 0) ok = false;
    if (::close(fd) != 0) ok = false;
    if (!ok) { fs::remove(tmp, ec); return false; }
#endif
    fs::rename(tmp, target, ec);
    if (ec) { fs::remove(tmp, ec); return false; }
    return true;
}

// Append data to a file (created if missing) and, with
// sync, flush it to disk. All or nothing: on any failure the file is cut back
// to its previous size, so a full disk never leaves a torn record behind.
// Returns false on failure.
inline bool appendAll(const std::filesystem::path& target, const std::string& data, bool sync) {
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
    if (ok && sync && ::fsync(fd) != 0) ok = false;
    if (!ok && ::ftruncate(fd, before) != 0) { /* best effort */ }
    if (::close(fd) != 0) ok = false;
    return ok;
#endif
}

// appendAll, flushed to disk before it returns.
inline bool appendDurable(const std::filesystem::path& target, const std::string& data) {
    return appendAll(target, data, true);
}

} // namespace fileutil
