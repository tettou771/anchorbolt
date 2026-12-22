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

#include <string>
#include <system_error>

using namespace std;
namespace fs = std::filesystem;

namespace fileutil {

bool writeOwnerOnly(const fs::path& target, const string& data) {
    error_code ec;
    fs::create_directories(target.parent_path(), ec);
#ifdef _WIN32
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;OW)", SDDL_REVISION_1,
                                                              &sd, nullptr))
        return false;
    SECURITY_ATTRIBUTES sa{(DWORD)sizeof(sa), sd, FALSE};
    fs::path tmp = target;
    tmp += L"." + to_wstring(GetCurrentProcessId()) + L".tmp";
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
    if (!CloseHandle(h)) ok = false;
    // A file that someone has open for reading cannot be replaced; readers of a
    // file this small are gone in a moment.
    for (int i = 0; ok; ++i) {
        if (MoveFileExW(tmp.wstring().c_str(), target.wstring().c_str(), MOVEFILE_REPLACE_EXISTING)) break;
        DWORD e = GetLastError();
        ok = i < 50 && (e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION);
        if (ok) Sleep(10);
    }
    if (!ok) DeleteFileW(tmp.wstring().c_str());
    return ok;
#else
    return fileutil::writeAtomic(target, data);
#endif
}

} // namespace fileutil
