#pragma once

#include <cstdint>
#include <filesystem>
#ifndef _WIN32
#include <sys/stat.h>
#endif

// What a stat says about a registry file. Every write replaces the file
// (temp + rename: a new inode, new times), whether serve or a CLI command on
// the same machine made it, so new content means a changed stamp. On Linux and
// macOS a change of permissions or owner changes it too (ctime); on Windows
// only the size and the last write time count.
struct FileStamp {
    bool exists = false;
    std::uintmax_t ino = 0, size = 0;
    int64_t mtimeNs = 0, ctimeNs = 0;
    bool operator==(const FileStamp& o) const {
        return exists == o.exists && ino == o.ino && size == o.size &&
               mtimeNs == o.mtimeNs && ctimeNs == o.ctimeNs;
    }
};

inline FileStamp stampOf(const std::filesystem::path& p) {
    FileStamp s;
#ifdef _WIN32
    std::error_code ec;
    s.size = std::filesystem::file_size(p, ec);
    if (ec) return FileStamp{};
    s.mtimeNs = (int64_t)std::filesystem::last_write_time(p, ec).time_since_epoch().count();
    s.exists = !ec;
#else
    struct stat st;
    if (::stat(p.c_str(), &st) != 0) return s;
    s.exists = true;
    s.ino = (std::uintmax_t)st.st_ino;
    s.size = (std::uintmax_t)st.st_size;
#ifdef __APPLE__
    s.mtimeNs = (int64_t)st.st_mtimespec.tv_sec * 1000000000 + st.st_mtimespec.tv_nsec;
    s.ctimeNs = (int64_t)st.st_ctimespec.tv_sec * 1000000000 + st.st_ctimespec.tv_nsec;
#else
    s.mtimeNs = (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
    s.ctimeNs = (int64_t)st.st_ctim.tv_sec * 1000000000 + st.st_ctim.tv_nsec;
#endif
#endif
    return s;
}
