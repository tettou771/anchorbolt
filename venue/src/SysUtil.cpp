#include "SysUtil.h"

#include <algorithm>
#include <chrono>
#include <optional>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#include "common/MessageText.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#ifdef __APPLE__
#include <libproc.h>
#else
#include <filesystem>
#include <fstream>
#endif
#endif

using namespace std;

namespace sysutil {

#ifdef _WIN32
bool toUtf8(const wstring& in, string& out) {
    out.clear();
    if (in.empty()) return true;
    int n = WideCharToMultiByte(CP_UTF8, 0, in.data(), (int)in.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return false;
    out.resize(n);
    return WideCharToMultiByte(CP_UTF8, 0, in.data(), (int)in.size(), out.data(), n, nullptr, nullptr) == n;
}

unsigned consoleCodePage() {
    DWORD value = 0;
    return GetLocaleInfoEx(LOCALE_NAME_SYSTEM_DEFAULT, LOCALE_IDEFAULTCODEPAGE | LOCALE_RETURN_NUMBER,
                           reinterpret_cast<LPWSTR>(&value), sizeof(value) / sizeof(wchar_t)) ? value : GetOEMCP();
}

string consoleToUtf8(const string& text, unsigned codePage) {
    if (msgtext::validUtf8(text)) return text;
    // Use the system locale's OEM code page; the manifest makes GetOEMCP return UTF-8.
    if (!codePage) codePage = consoleCodePage();
    int n = MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS, text.data(), (int)text.size(), nullptr, 0);
    if (n <= 0) return text;
    wstring wide(n, L'\0');
    string out;
    if (MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS, text.data(), (int)text.size(), wide.data(), n) != n ||
        !toUtf8(wide, out)) return text;
    return out;
}

filesystem::path windowsSystemDirectory(string& error) {
    error.clear();
    vector<wchar_t> directory(32768);
    UINT length = GetSystemDirectoryW(directory.data(), (UINT)directory.size());
    if (length && length < directory.size()) return wstring(directory.data(), length);
    DWORD code = length ? ERROR_INSUFFICIENT_BUFFER : GetLastError();
    error = "cannot find the Windows system directory (error " + to_string(code) + ")";
    return {};
}

static bool commandWide(const string& cmd, vector<wchar_t>& wide) {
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
    if (!count) return false;
    wide.resize(count);
    if (!MultiByteToWideChar(page, flags, cmd.c_str(), -1, wide.data(), count))
        return false;
    return true;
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

    vector<wchar_t> wide;
    if (!commandWide(cmd, wide)) return finish(-1, GetLastError());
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

#ifndef _WIN32
// Collect the live processes of the step's session, including those in their own process groups.
static bool sessionMembers(pid_t sid, bool shellExited, vector<pid_t>& members) {
    members.clear();
    if (!shellExited) members.push_back(sid);
#ifdef __APPLE__
    int count = proc_listallpids(nullptr, 0);
    if (count <= 0) return false;
    vector<pid_t> pids(count + 128);
    count = proc_listallpids(pids.data(), (int)(pids.size() * sizeof(pid_t)));
    if (count <= 0 || (size_t)count >= pids.size()) return false;
    pids.resize(count);
    for (pid_t pid : pids)
        if (pid > 1 && pid != getpid() && pid != sid && getsid(pid) == sid)
            members.push_back(pid);
#else
    error_code ec;
    filesystem::directory_iterator it("/proc", ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        pid_t pid = strtol(it->path().filename().c_str(), nullptr, 10);
        if (pid <= 1 || pid == getpid() || (pid == sid && !shellExited)) continue;
        ifstream in(it->path() / "stat");
        string stat;
        if (!getline(in, stat, '\0')) continue;
        auto pos = stat.rfind(')');
        char state;
        int parent, group, session;
        if (pos == string::npos) continue;
        istringstream fields(stat.substr(pos + 1));
        if (!(fields >> state >> parent >> group >> session) || session != sid || state == 'X') continue;
        // A zombie main thread can still have live threads in its process.
        string ignored;
        for (int field = 7; field < 20; ++field) fields >> ignored;
        int threads = 0;
        fields >> threads;
        if (state != 'Z' || threads > 1) members.push_back(pid);
    }
    if (ec) return false;
#endif
    return true;
}
#endif

StepResult runStep(const string& cmd, const function<bool()>& stop,
                   const function<void(const string&)>& onLine) {
    if (stop()) return {StepResult::Stopped, -1};
#ifdef _WIN32
    // Keep normal long lines whole for conversion; only a limit cut can split a character.
    constexpr size_t lineLimit = 64 * 1024;
#else
    constexpr size_t lineLimit = 4095;
#endif
    string line;
    auto emit = [&]() {
        string text = line.substr(0, line.find('\0'));
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
#ifdef _WIN32
        text = consoleToUtf8(text);
#endif
        if (!text.empty()) onLine(text);
        line.clear();
    };
    auto output = [&](const char* buf, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            line += buf[i];
            if (buf[i] == '\n' || line.size() == lineLimit) emit();
        }
    };
#ifndef _WIN32
    int pfd[2];
#if defined(__linux__)
    if (pipe2(pfd, O_CLOEXEC) != 0) return {StepResult::NotStarted, -1};
#else
    if (pipe(pfd) != 0) return {StepResult::NotStarted, -1};
    if (fcntl(pfd[0], F_SETFD, FD_CLOEXEC) < 0 || fcntl(pfd[1], F_SETFD, FD_CLOEXEC) < 0) {
        close(pfd[0]); close(pfd[1]);
        return {StepResult::NotStarted, -1};
    }
#endif
    if (fcntl(pfd[0], F_SETFL, O_NONBLOCK) < 0) {
        close(pfd[0]); close(pfd[1]);
        return {StepResult::NotStarted, -1};
    }
    const char* command = cmd.c_str();
    pid_t pid = fork();
    if (pid == 0) {
        // A separate session makes terminal prompts fail instead of suspending
        // the step, and Ctrl+C reaches it only through start.
        if (setsid() < 0) _exit(127);
        close(pfd[0]);
        int nul = open("/dev/null", O_RDONLY);
        if (nul < 0 || dup2(nul, STDIN_FILENO) < 0) _exit(127);
        if (nul != STDIN_FILENO) close(nul);
        for (int target : {STDOUT_FILENO, STDERR_FILENO}) {
            if (pfd[1] == target) {
                if (fcntl(target, F_SETFD, 0) < 0) _exit(127);
            } else if (dup2(pfd[1], target) < 0) _exit(127);
        }
        if (pfd[1] > STDERR_FILENO) close(pfd[1]);
        execl("/bin/sh", "sh", "-c", command, (char*)nullptr);
        _exit(127);
    }
    close(pfd[1]);
    if (pid < 0) {
        close(pfd[0]);
        return {StepResult::NotStarted, -1};
    }
    bool shellExited = false, ended = false;
    int code = -1;
    auto observe = [&]() {
        if (!shellExited) {
            siginfo_t info{};
            // WNOWAIT keeps the pid, also the session id, from being reused until the step is over.
            int result = waitid(P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT);
            if (!result && info.si_pid == pid) {
                shellExited = true;
                if (info.si_code == CLD_EXITED) code = info.si_status;
            } else if (result < 0 && errno == ECHILD) shellExited = true;
        }
    };
    auto endSession = [&]() {
        vector<pid_t> members;
        bool unlisted = false;
        for (int sig : {SIGTERM, SIGKILL}) {
            bool first = true;
            auto until = chrono::steady_clock::now() + chrono::seconds(1);
            optional<chrono::steady_clock::time_point> shellGone;
            do {
                observe();
                bool listed = sessionMembers(pid, shellExited, members);
                unlisted = unlisted || !listed;
                if (listed && members.empty() && !unlisted) return false;
                if (first || sig == SIGKILL) {
                    kill(-pid, sig);
                    for (pid_t member : members)
                        if (getpgid(member) != pid) kill(member, sig);
                }
                if (sig == SIGKILL && unlisted && shellExited) {
                    auto now = chrono::steady_clock::now();
                    if (!shellGone) shellGone = now;
                    if (now - *shellGone >= chrono::milliseconds(100)) return true;
                }
                first = false;
                this_thread::sleep_for(chrono::milliseconds(20));
            } while (chrono::steady_clock::now() < until);
        }
        observe();
        return unlisted || !sessionMembers(pid, shellExited, members) || !members.empty();
    };
    struct Cleanup {
        int fd;
        pid_t pid;
        bool& ended;
        const function<void()> stop;
        ~Cleanup() { if (!ended) stop(); waitpid(pid, nullptr, WNOHANG); close(fd); }
    } cleanup{pfd[0], pid, ended, endSession};
    bool eof = false;
    for (;;) {
        char buf[4096];
        ssize_t n = 0;
        if (!eof) {
            n = read(pfd[0], buf, sizeof(buf));
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) eof = true;
        }
        observe();
        if (shellExited && eof) {
            ended = true;
            emit();
            return {StepResult::Exited, code};
        }
        if (stop()) { bool left = endSession(); ended = true; return {StepResult::Stopped, -1, left}; }
        if (n > 0) output(buf, (size_t)n);
        else this_thread::sleep_for(chrono::milliseconds(20));
    }
#else
    struct Handles {
        HANDLE rd = nullptr, wr = nullptr, input = nullptr, job = nullptr;
        PROCESS_INFORMATION pi{};
        ~Handles() {
            for (HANDLE h : {pi.hThread, pi.hProcess, job, input, wr, rd})
                if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
    } handles;
    auto close = [](HANDLE& h) {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = nullptr;
    };
    auto& pi = handles.pi;
    HANDLE &rd = handles.rd, &wr = handles.wr, &input = handles.input, &job = handles.job;
    vector<wchar_t> wide;
    if (!commandWide(cmd, wide)) return {StepResult::NotStarted, -1};
    string error;
    auto directory = windowsSystemDirectory(error);
    if (directory.empty()) return {StepResult::NotStarted, -1};
    wstring exe = (directory / L"cmd.exe").wstring();
    wstring command = L"\"" + exe + L"\" /s /c \"" + wide.data() + L"\"";
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    if (!CreatePipe(&rd, &wr, &sa, 64 * 1024) || !SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0))
        return {StepResult::NotStarted, -1};
    HANDLE source = GetStdHandle(STD_INPUT_HANDLE);
    if (!source || source == INVALID_HANDLE_VALUE ||
        !DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &input, 0, TRUE, DUPLICATE_SAME_ACCESS))
        input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            &sa, OPEN_EXISTING, 0, nullptr);
    if (input == INVALID_HANDLE_VALUE) return {StepResult::NotStarted, -1};
    HANDLE inherit[] = {wr, input};
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    if (!size) return {StepResult::NotStarted, -1};
    vector<char> buffer(size);
    auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &size)) return {StepResult::NotStarted, -1};
    if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                  inherit, sizeof(inherit), nullptr, nullptr)) {
        DeleteProcThreadAttributeList(attrs);
        return {StepResult::NotStarted, -1};
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = input;
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = wr;
    si.lpAttributeList = attrs;
    BOOL launched = CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE,
                                   CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                                   nullptr, nullptr, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    if (!launched) return {StepResult::NotStarted, -1};
    close(wr);
    close(input);
    // Let the step finish if start is killed: nobody can then put the binary back.
    job = CreateJobObjectW(nullptr, nullptr);
    DWORD jobError = job ? ERROR_SUCCESS : GetLastError();
    if (job && !AssignProcessToJobObject(job, pi.hProcess)) { jobError = GetLastError(); close(job); }
    auto end = [&]() {
        if (!job || !TerminateJobObject(job, 1)) TerminateProcess(pi.hProcess, 1);
        auto until = chrono::steady_clock::now() + chrono::seconds(2);
        for (;;) {
            bool shellEnded = WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0;
            JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
            bool childrenEnded = !job ||
                (QueryInformationJobObject(job, JobObjectBasicAccountingInformation,
                                           &accounting, sizeof(accounting), nullptr) && !accounting.ActiveProcesses);
            if (shellEnded && childrenEnded) return false;
            if (chrono::steady_clock::now() >= until) return true;
            Sleep(20);
        }
    };
    bool ended = false;
    struct Cleanup {
        bool& ended;
        const function<void()> stop;
        ~Cleanup() { if (!ended) stop(); }
    } cleanup{ended, end};
    if (jobError) onLine("the step could not be put in a job (error " + to_string(jobError) + "): a stop ends only its shell");
    if (ResumeThread(pi.hThread) == (DWORD)-1) return {StepResult::NotStarted, -1};
    close(pi.hThread);
    auto finish = [&]() -> StepResult {
        DWORD code = 0;
        bool haveCode = GetExitCodeProcess(pi.hProcess, &code) != 0;
        ended = true;
        emit();
        return {StepResult::Exited, haveCode ? (int)code : -1};
    };
    bool eof = false, shellEnded = false;
    chrono::steady_clock::time_point quietSince;
    for (;;) {
        char buf[4096];
        DWORD bytes = 0, n = 0;
        if (!eof && !PeekNamedPipe(rd, nullptr, 0, nullptr, &bytes, nullptr)) eof = true;
        if (bytes && !ReadFile(rd, buf, min<DWORD>(bytes, sizeof(buf)), &n, nullptr)) eof = true;
        auto now = chrono::steady_clock::now();
        if (!shellEnded || n) quietSince = now;
        shellEnded = WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0;
        // A redirected child can inherit the pipe; finish after 500 ms without output once the shell ends.
        if (shellEnded && (eof || now - quietSince >= chrono::milliseconds(500))) return finish();
        if (stop()) { bool left = end(); ended = true; return {StepResult::Stopped, -1, left}; }
        if (n) output(buf, n);
        else Sleep(20);
    }
#endif
}

} // namespace sysutil
