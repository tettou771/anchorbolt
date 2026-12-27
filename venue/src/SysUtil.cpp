#include "SysUtil.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <vector>
#endif

using namespace std;

namespace sysutil {

#ifdef _WIN32
filesystem::path windowsSystemDirectory(string& error) {
    error.clear();
    vector<wchar_t> directory(32768);
    UINT length = GetSystemDirectoryW(directory.data(), (UINT)directory.size());
    if (length && length < directory.size()) return wstring(directory.data(), length);
    DWORD code = length ? ERROR_INSUFFICIENT_BUFFER : GetLastError();
    error = "cannot find the Windows system directory (error " + to_string(code) + ")";
    return {};
}
#endif

int runLimited(const string& cmd, int seconds, string& out) {
#ifndef _WIN32
    string command = "LC_ALL=C " + (haveTool("timeout") ? "timeout -k 2 " + to_string(seconds) + " " : string()) +
                     "sh -c " + quoteArg(cmd) + " < /dev/null 2>&1";
    return runCaptureStatus(command, out);
#else
    out.clear();
    struct Handles {
        HANDLE rd = nullptr, wr = nullptr, nul = nullptr, job = nullptr;
        PROCESS_INFORMATION pi{};
        ~Handles() {
            for (HANDLE h : {pi.hThread, pi.hProcess, job, nul, wr, rd})
                if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
    } handles;
    HANDLE &rd = handles.rd, &wr = handles.wr, &nul = handles.nul, &job = handles.job;
    PROCESS_INFORMATION& pi = handles.pi;
    auto close = [](HANDLE& h) -> DWORD {
        HANDLE value = h;
        h = nullptr;
        return value && value != INVALID_HANDLE_VALUE && !CloseHandle(value) ? GetLastError() : ERROR_SUCCESS;
    };
    auto finish = [&](int status, DWORD error = ERROR_SUCCESS, bool stop = false) {
        auto remember = [&](DWORD e) { if (!error) error = e; };
        if (pi.hProcess && (error || stop)) {
            if (job && !TerminateJobObject(job, 124)) remember(GetLastError());
            DWORD ended = TerminateProcess(pi.hProcess, 124) ? ERROR_SUCCESS : GetLastError();
            DWORD wait = WaitForSingleObject(pi.hProcess, 1000);
            if (wait == WAIT_FAILED) remember(GetLastError());
            // The job may already have ended the shell.
            if (ended && wait != WAIT_OBJECT_0) remember(ended);
        }
        for (HANDLE* h : {&pi.hThread, &pi.hProcess, &job, &nul, &wr, &rd}) remember(close(*h));
        if (error) {
            out = "runLimited: GetLastError=" + to_string(error);
            return -1;
        }
        return status;
    };

    // Prefer UTF-8 (including non-ASCII test paths), falling back to the
    // current ANSI code page for existing command overrides.
    UINT page = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    int count = MultiByteToWideChar(page, flags, cmd.c_str(), -1, nullptr, 0);
    if (!count) {
        page = CP_ACP;
        flags = 0;
        count = MultiByteToWideChar(page, flags, cmd.c_str(), -1, nullptr, 0);
    }
    if (!count) return finish(-1, GetLastError());
    vector<wchar_t> wide(count);
    if (!MultiByteToWideChar(page, flags, cmd.c_str(), -1, wide.data(), count))
        return finish(-1, GetLastError());
    auto systemDir = windowsSystemDirectory(out);
    if (systemDir.empty()) return finish(-1);
    wstring exe = (systemDir / L"cmd.exe").wstring();
    wstring line = L"\"" + exe + L"\" /d /s /c \"" + wide.data() + L"\"";

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    if (!CreatePipe(&rd, &wr, &sa, 0)) return finish(-1, GetLastError());
    if (!SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0)) return finish(-1, GetLastError());
    nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                      &sa, OPEN_EXISTING, 0, nullptr);
    if (nul == INVALID_HANDLE_VALUE) return finish(-1, GetLastError());
    // Without a job the limit still ends the shell itself.
    job = CreateJobObjectW(nullptr, nullptr);
    // No KILL_ON_JOB_CLOSE: a successful reboot request may start work
    // that must survive the shell and this helper.
    HANDLE inherit[] = {wr, nul};
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    if (!attrSize) return finish(-1, GetLastError());
    vector<char> attrBuf(attrSize);
    auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize)) return finish(-1, GetLastError());
    if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                  inherit, sizeof(inherit), nullptr, nullptr)) {
        DWORD error = GetLastError();
        DeleteProcThreadAttributeList(attrs);
        return finish(-1, error);
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr;
    si.lpAttributeList = attrs;
    BOOL launched = CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED,
                                   nullptr, nullptr, &si.StartupInfo, &pi);
    DWORD error = launched ? ERROR_SUCCESS : GetLastError();
    DeleteProcThreadAttributeList(attrs);
    if (!launched) return finish(-1, error);
    if (job && !AssignProcessToJobObject(job, pi.hProcess)) close(job);
    if (DWORD e = close(wr)) return finish(-1, e);
    if (DWORD e = close(nul)) return finish(-1, e);
    auto deadline = chrono::steady_clock::now() + chrono::seconds(seconds);
    if (ResumeThread(pi.hThread) == (DWORD)-1) return finish(-1, GetLastError());

    constexpr size_t cap = 64 * 1024;
    auto available = [&](DWORD& bytes) -> DWORD {
        bytes = 0;
        if (PeekNamedPipe(rd, nullptr, 0, nullptr, &bytes, nullptr)) return ERROR_SUCCESS;
        DWORD e = GetLastError();
        return e == ERROR_BROKEN_PIPE ? ERROR_SUCCESS : e;
    };
    auto read = [&](DWORD& bytes) -> DWORD {
        char buf[4096];
        DWORD n = 0;
        if (!ReadFile(rd, buf, min<DWORD>(bytes, sizeof(buf)), &n, nullptr)) return GetLastError();
        out.append(buf, min<size_t>(n, cap - out.size()));
        bytes -= n;
        return ERROR_SUCCESS;
    };
    for (;;) {
        DWORD wait = WaitForSingleObject(pi.hProcess, 0);
        if (wait == WAIT_FAILED) return finish(-1, GetLastError());
        if (wait == WAIT_OBJECT_0) {
            DWORD code = 0, bytes = 0;
            if (!GetExitCodeProcess(pi.hProcess, &code)) return finish(-1, GetLastError());
            if (DWORD e = available(bytes)) return finish(-1, e);
            // Only the bytes already buffered. A surviving child may keep
            // the pipe open or keep writing; neither delays a finished shell.
            while (bytes && chrono::steady_clock::now() < deadline)
                if (DWORD e = read(bytes)) return finish(-1, e);
            return finish((int)code);
        }
        if (chrono::steady_clock::now() >= deadline) return finish(124, ERROR_SUCCESS, true);
        DWORD bytes = 0;
        if (DWORD e = available(bytes)) return finish(-1, e);
        if (bytes) {
            if (DWORD e = read(bytes)) return finish(-1, e);
        } else if (WaitForSingleObject(pi.hProcess, 20) == WAIT_FAILED) {
            return finish(-1, GetLastError());
        }
    }
#endif
}

} // namespace sysutil
