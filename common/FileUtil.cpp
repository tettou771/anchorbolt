#include "FileUtil.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>
#pragma comment(lib, "advapi32.lib")
#endif

#include <atomic>
#include <cerrno>
#include <chrono>
#include <string>
#include <system_error>
#include <vector>

using namespace std;
namespace fs = std::filesystem;

namespace fileutil {

#ifdef _WIN32
// Another process has the file open in a way that excludes us. Both codes
// also have lasting causes (permissions), hence the limit in retryBusy.
static bool isBusy(DWORD e) { return e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED; }

// Repeat f until it returns true or `again` says no, for 2 seconds at most.
template <class F, class G> static bool retryBusy(F f, G again) {
    const ULONGLONG end = GetTickCount64() + 2000;
    while (!f()) {
        if (!again(GetLastError()) || GetTickCount64() >= end) return false;
        Sleep(10);
    }
    return true;
}

static bool existsW(const fs::path& p) {
    return GetFileAttributesW(p.wstring().c_str()) != INVALID_FILE_ATTRIBUTES;
}

// The data in a new temp file next to target, under a protected DACL that
// grants only the owner. False, and no file left, on any failure.
static bool writeTempOwnerOnly(const fs::path& target, const string& data, fs::path& tmp) {
    try { if (detail::tempNameForTest) detail::tempNameForTest(); }
    catch (...) { return false; }
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;OW)", SDDL_REVISION_1,
                                                              &sd, nullptr))
        return false;
    SECURITY_ATTRIBUTES sa{(DWORD)sizeof(sa), sd, FALSE};
    // The counter keeps two threads of this process apart.
    static atomic<unsigned> counter{0};
    tmp = target;
    tmp += L"." + to_wstring(GetCurrentProcessId()) + L"." + to_wstring(counter++) + L".tmp";
    // CREATE_NEW: an existing file would keep its own DACL (a leftover temp
    // file from a crashed run is removed first).
    DeleteFileW(tmp.wstring().c_str());
    HANDLE h = CreateFileW(tmp.wstring().c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    LocalFree(sd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    size_t done = 0;
    while (done < data.size()) {
        DWORD n = 0;
        if (!WriteFile(h, data.data() + done, (DWORD)(data.size() - done), &n, nullptr) || n == 0) {
            ok = false;
            break;
        }
        done += n;
    }
    if (!FlushFileBuffers(h)) ok = false;
    if (!CloseHandle(h)) ok = false;
    if (!ok) DeleteFileW(tmp.wstring().c_str());
    return ok;
}
#endif

bool writeDurable(const fs::path& target, const string& data) {
#ifdef _WIN32
    fs::path tmp;
    if (!writeTempOwnerOnly(target, data, tmp)) return false;
    bool ok = MoveFileExW(tmp.c_str(), target.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    for (int i = 0; !ok && i < 50 && isBusy(GetLastError()); ++i) {
        Sleep(10);
        ok = MoveFileExW(tmp.c_str(), target.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    }
    if (!ok) retryBusy([&] { return DeleteFileW(tmp.c_str()) != 0; }, isBusy);
    return ok;
#else
    if (!writeAtomic(target, data, true)) return false;
    fs::path parent = target.parent_path();
    return syncPath(parent.empty() ? fs::path(".") : parent, true);
#endif
}

bool writeOwnerOnly(const fs::path& target, const string& data, bool dirOwner, bool* directorySynced) {
    if (directorySynced) *directorySynced = true;
    error_code ec;
    fs::create_directories(target.parent_path(), ec);
#ifdef _WIN32
    (void)dirOwner;
    fs::path tmp;
    if (!writeTempOwnerOnly(target, data, tmp)) return false;
    bool ok = replaceFile(tmp, target);
    if (!ok) DeleteFileW(tmp.wstring().c_str());
    return ok;
#else
    if (!writeAtomic(target, data, true, dirOwner)) return false;
    // Or a power loss may bring the old file back. When this fails the new file
    // is in place all the same, so it is no failed write.
    bool synced = syncPath(target.parent_path(), true);
    if (directorySynced) *directorySynced = synced;
    return true;
#endif
}

Create createOwnerOnly(const fs::path& target, const string& data) {
    error_code ec;
    fs::create_directories(target.parent_path(), ec);
    fs::path tmp;
#ifdef _WIN32
    if (!writeTempOwnerOnly(target, data, tmp)) return Create::Failed;
    // Without MOVEFILE_REPLACE_EXISTING the move fails when target exists.
    // A scanner that holds the temp file makes it fail too: try again, unless
    // another creator has been faster meanwhile.
    if (retryBusy([&] { return MoveFileExW(tmp.wstring().c_str(), target.wstring().c_str(), MOVEFILE_WRITE_THROUGH) != 0; },
                  [&](DWORD e) { return isBusy(e) && !existsW(target); }))
        return Create::Created;
    retryBusy([&] { return DeleteFileW(tmp.wstring().c_str()) != 0; }, isBusy);
    return existsW(target) ? Create::Exists : Create::Failed;
#else
    if (!writeTemp(target, data, true, tmp)) return Create::Failed;
    // link() fails when target exists; rename() would replace it.
    int e = ::link(tmp.c_str(), target.c_str()) == 0 ? 0 : errno;
    ::unlink(tmp.c_str());
    // With target there, any error means that another creator was first
    // (ENOENT: removeStaleTemps took this temp file).
    if (e != 0) return e == EEXIST || fs::exists(target, ec) ? Create::Exists : Create::Failed;
    syncPath(target.parent_path(), true);
    return Create::Created;
#endif
}

// Is `rest` what the temp files of createOwnerOnly add to the target's name?
static bool isTempSuffix(const string& rest) {
    auto digits = [&](size_t from, size_t to) {
        if (from >= to || to - from > 10) return false;
        for (size_t i = from; i < to; i++)
            if (rest[i] < '0' || rest[i] > '9') return false;
        return true;
    };
#ifdef _WIN32
    // .<pid>.<counter>.tmp
    const size_t n = rest.size(), dot = rest.find('.', 1);
    return n > 4 && rest[0] == '.' && rest.compare(n - 4, 4, ".tmp") == 0 && dot != string::npos && dot < n - 4 &&
           digits(1, dot) && digits(dot + 1, n - 4);
#else
    // .tmp<number below 10^8>
    return rest.compare(0, 4, ".tmp") == 0 && rest.size() <= 12 && digits(4, rest.size());
#endif
}

void removeStaleTemps(const fs::path& target) {
    error_code ec;
    if (!fs::exists(target, ec) || ec) return;
    const auto name = target.filename().native();
    const auto limit = fs::file_time_type::clock::now() - chrono::hours(1);
    vector<fs::path> stale;
    for (fs::directory_iterator it(target.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        const auto n = it->path().filename().native();
        if (n.size() <= name.size() || n.compare(0, name.size(), name) != 0) continue;
        string rest;
        for (size_t i = name.size(); i < n.size(); i++) {
            unsigned char c = (unsigned char)n[i];
            // Wide filenames must also match before narrowing to ASCII.
            rest += c > 0 && c < 128 && n[i] == c ? (char)c : '?';
        }
        if (!isTempSuffix(rest)) continue;
        error_code e;
        if (it->symlink_status(e).type() != fs::file_type::regular || e) continue;
        const auto time = it->last_write_time(e);
        if (!e && time < limit) stale.push_back(it->path());
    }
    for (auto& p : stale) fs::remove(p, ec);
}

ReadResult readSecretFile(const fs::path& file, size_t limit, string& data) {
    if (detail::readSecretFileForTest) detail::readSecretFileForTest();
    data.clear();
    bool ok = true;
    size_t done = 0;
#ifdef _WIN32
    HANDLE h = INVALID_HANDLE_VALUE;
    if (!retryBusy([&] {
            h = CreateFileW(file.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            return h != INVALID_HANDLE_VALUE;
        }, isBusy))
        return ReadResult::Failed;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size)) ok = false;
    const bool large = ok && (unsigned long long)size.QuadPart > limit;
    if (ok && !large) data.assign((size_t)size.QuadPart, '\0');
    while (ok && done < data.size()) {
        DWORD n = 0;
        if (!ReadFile(h, &data[done], (DWORD)(data.size() - done), &n, nullptr) || n == 0) ok = false;
        done += n;
    }
    CloseHandle(h);
#else
    int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return ReadResult::Failed;
    struct stat st;
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return ReadResult::Failed;
    }
    const off_t size = ::lseek(fd, 0, SEEK_END);
    if (size < 0 || ::lseek(fd, 0, SEEK_SET) != 0) ok = false;
    const bool large = ok && (unsigned long long)size > limit;
    if (ok && !large) data.assign((size_t)size, '\0');
    while (ok && done < data.size()) {
        ssize_t n = ::read(fd, &data[done], data.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = false; break; }
        done += (size_t)n;
    }
    ::close(fd);
#endif
    return !ok ? ReadResult::Failed : large ? ReadResult::TooLarge : ReadResult::Ok;
}

} // namespace fileutil
