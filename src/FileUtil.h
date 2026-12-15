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

} // namespace fileutil
