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
#include <string>
#include <system_error>

using namespace std;
namespace fs = std::filesystem;

namespace fileutil {

#ifdef _WIN32
// The data in a new temp file next to target, under a protected DACL that
// grants only the owner. False, and no file left, on any failure.
static bool writeTempOwnerOnly(const fs::path& target, const string& data, fs::path& tmp) {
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

bool writeOwnerOnly(const fs::path& target, const string& data) {
    error_code ec;
    fs::create_directories(target.parent_path(), ec);
#ifdef _WIN32
    fs::path tmp;
    if (!writeTempOwnerOnly(target, data, tmp)) return false;
    bool ok = MoveFileExW(tmp.wstring().c_str(), target.wstring().c_str(),
                          MOVEFILE_REPLACE_EXISTING) != 0;
    if (!ok) DeleteFileW(tmp.wstring().c_str());
    return ok;
#else
    return fileutil::writeAtomic(target, data);
#endif
}

Create createOwnerOnly(const fs::path& target, const string& data) {
    error_code ec;
    fs::create_directories(target.parent_path(), ec);
    fs::path tmp;
#ifdef _WIN32
    if (!writeTempOwnerOnly(target, data, tmp)) return Create::Failed;
    // Without MOVEFILE_REPLACE_EXISTING the move fails when target exists.
    if (MoveFileExW(tmp.wstring().c_str(), target.wstring().c_str(), MOVEFILE_WRITE_THROUGH))
        return Create::Created;
    DWORD e = GetLastError();
    DeleteFileW(tmp.wstring().c_str());
    return e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS ? Create::Exists : Create::Failed;
#else
    if (!writeTemp(target, data, true, tmp)) return Create::Failed;
    // link() fails when target exists; rename() would replace it.
    int e = ::link(tmp.c_str(), target.c_str()) == 0 ? 0 : errno;
    ::unlink(tmp.c_str());
    if (e == EEXIST) return Create::Exists;
    if (e != 0) return Create::Failed;
    syncPath(target.parent_path(), true);
    return Create::Created;
#endif
}

} // namespace fileutil
