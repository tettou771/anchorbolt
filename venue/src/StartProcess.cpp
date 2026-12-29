// anchorbolt start: the child process layer (spawn, exit, stop) and, on
// Windows, the console handler and the session window.
#include "StartProcess.h"
#include "StartEnvironment.h"

#include <cwchar>

using namespace std;
using namespace tc;

namespace startimpl {

// Wait briefly for the readers to take the last output of an app that has
// just exited (before the final log push).
void waitOutputReaders(int ms) {
    auto until = chrono::steady_clock::now() + chrono::milliseconds(ms);
    while (g_outputReaders.load() > 0 && chrono::steady_clock::now() < until)
        this_thread::sleep_for(chrono::milliseconds(20));
}

#ifdef _WIN32

namespace {
// Match _putenv_s / CreateProcessA: these strings use the ANSI code page.
optional<wstring> environmentText(const string& text) {
    if (text.empty()) return wstring{};
    int count = MultiByteToWideChar(CP_ACP, 0, text.data(), (int)text.size(), nullptr, 0);
    if (!count) return nullopt;
    wstring wide(count, L'\0');
    if (!MultiByteToWideChar(CP_ACP, 0, text.data(), (int)text.size(), wide.data(), count))
        return nullopt;
    return wide;
}
}

// CreateProcess with a private ops environment; start's environment stays clean.
// The child goes into a job object with KILL_ON_JOB_CLOSE, so the whole app
// process tree dies with the supervisor — no orphaned fullscreen window left
// on the venue machine if anchorbolt itself is killed.
// Output capture: the pipe's write end is the only handle the child inherits
// (PROC_THREAD_ATTRIBUTE_HANDLE_LIST), so no socket or lock of ours leaks in.
Proc spawnApp(const StartOptions& opt, const string& logFile, VenueStore* capture,
              const string& mcpToken) {
    Proc p;
    auto wideLog = environmentText(logFile);
    auto wideToken = environmentText(mcpToken);
    if (!wideLog || !wideToken) return p;
    wchar_t* current = GetEnvironmentStringsW();
    if (!current) return p;
    vector<wstring> inherited;
    for (const wchar_t* entry = current; *entry; entry += wcslen(entry) + 1)
        inherited.emplace_back(entry);
    FreeEnvironmentStringsW(current);
    auto environment = windowsEnvironmentBlock(inherited, {
        {L"TRUSSC_MCP", L"1"},
        {L"TRUSSC_MCP_PORT", to_wstring(opt.port)},
        {L"TRUSSC_LOG_FILE", logFile.empty() ? nullopt : wideLog},
        {L"TRUSSC_MCP_TOKEN", mcpToken.empty() ? nullopt : wideToken}
    });
    string cmdLine = "\"" + opt.runPath + "\"";
    for (const auto& a : opt.appArgs) cmdLine += " \"" + a + "\"";
    vector<char> cl(cmdLine.begin(), cmdLine.end());
    cl.push_back('\0');

    HANDLE rd = nullptr, wr = nullptr;
    if (capture && capture->capturesAppOutput()) {
        SECURITY_ATTRIBUTES sa{(DWORD)sizeof(sa), nullptr, TRUE};
        if (!CreatePipe(&rd, &wr, &sa, 0)) {
            logWarning("anchorbolt") << "cannot capture the app's output (CreatePipe failed);"
                                        " its log is not kept this run";
            rd = wr = nullptr;
        } else {
            SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        }
    }
    STARTUPINFOEXA si{};
    si.StartupInfo.cb = sizeof(STARTUPINFOA);
    vector<char> attrBuf;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = nullptr;
    DWORD flags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT; // join job BEFORE it runs
    if (wr) {
        si.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = nullptr;
        si.StartupInfo.hStdOutput = wr;
        si.StartupInfo.hStdError = wr;
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        attrBuf.resize(size);
        attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attrBuf.data();
        bool listInit = InitializeProcThreadAttributeList(attrs, 1, 0, &size) != FALSE;
        if (listInit &&
            UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                      &wr, sizeof(HANDLE), nullptr, nullptr)) {
            si.lpAttributeList = attrs;
            si.StartupInfo.cb = sizeof(STARTUPINFOEXA);
            flags |= EXTENDED_STARTUPINFO_PRESENT;
        } else {
            // No handle list: do not hand the child handles it cannot inherit.
            if (listInit) DeleteProcThreadAttributeList(attrs);
            attrs = nullptr;
            si.StartupInfo.dwFlags &= ~STARTF_USESTDHANDLES;
            si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = nullptr;
            logWarning("anchorbolt") << "cannot capture the app's output (handle list failed);"
                                        " its log is not kept this run";
        }
    }
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessA(opt.runPath.c_str(), cl.data(), nullptr, nullptr,
                             (wr && attrs) ? TRUE : FALSE, flags, environment.data(),
                             opt.cwd.empty() ? nullptr : opt.cwd.c_str(),
                             &si.StartupInfo, &pi);
    if (attrs) DeleteProcThreadAttributeList(attrs);
    if (wr) CloseHandle(wr);   // the child holds its own copy
    if (!ok) {
        if (rd) CloseHandle(rd);
        return p;  // invalid -> caller gives up (bad path is the usual cause)
    }
    p.job = CreateJobObjectA(nullptr, nullptr);
    if (p.job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(p.job, JobObjectExtendedLimitInformation, &li, sizeof(li));
        AssignProcessToJobObject(p.job, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    p.process = pi.hProcess;
    p.pid = pi.dwProcessId;
    if (rd && !attrs) {
        CloseHandle(rd);   // no handle list: the child was not given the pipe
    } else if (rd) {
        ++g_outputReaders;
        uint64_t run = capture->beginAppRun();
        thread([rd, capture, run]() {
            char buf[8192];
            DWORD n = 0;
            // A zero-byte write reads as success with n == 0: keep reading;
            // only a failure (the write end closed) ends it.
            while (ReadFile(rd, buf, sizeof(buf), &n, nullptr))
                if (n > 0) capture->appOutput(buf, n, false, run);
            capture->appOutput(nullptr, 0, true, run);
            CloseHandle(rd);
            --g_outputReaders;
        }).detach();
    }
    return p;
}

// Observe only: pollExit owns the exit status and reporting.
bool appExited(const Proc& p) {
    return WaitForSingleObject(p.process, 0) == WAIT_OBJECT_0;
}

// Exited? Fills `exit.how` for the event log; exit.giveUp = unrecoverable, stop retrying.
bool pollExit(Proc& p, ProcExit& exit) {
    if (WaitForSingleObject(p.process, 0) != WAIT_OBJECT_0) return false;
    DWORD code = 0;
    GetExitCodeProcess(p.process, &code);
    exit.how = "app exited (code " + to_string((unsigned long)code) + ")";
    exit.giveUp = false;
    exit.signaled = false;
    return true;
}

// WM_CLOSE to the app's top-level windows first (a clean quit request — the
// sokol window handles it), then TerminateProcess. Windows has no SIGTERM.
//
// At the end of the session (g_sessionEnd) the app gets kSessionEndCloseMs
// instead, and if it is still running then it is released, not killed: out
// of the job's kill-on-close, so it outlives us and Windows ends it with its
// own session-end messages and timeouts, as it would without a supervisor.
void terminateApp(Proc& p) {
    struct Ctx { DWORD pid; };
    Ctx ctx{p.pid};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        DWORD wpid = 0;
        GetWindowThreadProcessId(h, &wpid);
        if (wpid == ((Ctx*)lp)->pid) PostMessageA(h, WM_CLOSE, 0, 0);
        return TRUE;
    }, (LPARAM)&ctx);
    if (g_sessionEnd) {
        if (WaitForSingleObject(p.process, kSessionEndCloseMs) == WAIT_OBJECT_0) return;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};   // no KILL_ON_JOB_CLOSE
        bool released = !p.job || SetInformationJobObject(p.job, JobObjectExtendedLimitInformation,
                                                          &li, sizeof(li));
        string msg = released
            ? "app still running " + to_string(kSessionEndCloseMs) +
              " ms into the session end: left for Windows to end, not killed"
            : "app still running at the session end and could not be released from its job"
              " (error " + to_string(GetLastError()) + "): it ends with us";
        logNotice("anchorbolt") << msg;
        eventLog(msg);
        return;
    }
    if (WaitForSingleObject(p.process, 5000) != WAIT_OBJECT_0) {
        logWarning("anchorbolt") << "app ignored WM_CLOSE for 5s; terminating";
        TerminateProcess(p.process, 1);
        WaitForSingleObject(p.process, 2000);
    }
}

// Closing the job handle fires KILL_ON_JOB_CLOSE for any leftover children.
void closeProc(Proc& p) {
    if (p.process) CloseHandle(p.process);
    if (p.job) CloseHandle(p.job);
    p = Proc{};
}

// --- Windows: stopping with the session ---------------------------------------
// start is a console program that loads user32, so Windows treats it as a GUI
// program at logoff and shutdown: its console handler gets CTRL_CLOSE_EVENT
// (console window closed) but never CTRL_LOGOFF_EVENT / CTRL_SHUTDOWN_EVENT.
// Those arrive as WM_QUERYENDSESSION / WM_ENDSESSION, and only at a top-level
// window (a message-only window gets no broadcasts), so a hidden one on a
// thread of its own receives them. Both paths return only when the stop path
// has finished or their bound has passed: the process is ended as soon as
// they return.

// Ctrl+C / Ctrl+Break: the loop stops as before and the process lives on.
// Close / logoff / shutdown: wait for the stop path, then let it end.
BOOL WINAPI consoleCtrl(DWORD type) {
    switch (type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
            requestStop(kStopUnknown);
            return TRUE;
        case CTRL_CLOSE_EVENT:    requestStop(kStopConsoleClosed); break;
        case CTRL_LOGOFF_EVENT:   g_sessionEnd = true; requestStop(kStopSessionEnded); break;
        case CTRL_SHUTDOWN_EVENT: g_sessionEnd = true; requestStop(kStopShutdown); break;
        default: return FALSE;
    }
    g_stopGate.wait(kStopWaitConsole);
    return TRUE;
}

bool askToBeToldOfShutdown(DWORD level) {
    // NORETRY: if we overrun, Windows ends us without a dialog instead of waiting.
    return SetProcessShutdownParameters(level, SHUTDOWN_NORETRY) != 0;
}

const wchar_t kSessionWindowClass[] = L"AnchorBoltVenueSession";
constexpr UINT kSessionWindowQuit = WM_APP + 1;   // our own "end the thread"...

// ENDSESSION_CLOSEAPP is the Restart Manager (an installer or update wants
// files we hold): the system keeps running, so that is a request to close,
// not the end of the session.
LRESULT CALLBACK sessionWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_QUERYENDSESSION:
            // Agree at once; the stop starts when the session really ends
            // (another program may still cancel it). The reason is what
            // Windows shows if it lists programs holding up the shutdown.
            if (!(lp & ENDSESSION_CLOSEAPP)) {
                g_sessionEndCancelled = false;
                ShutdownBlockReasonCreate(h, L"AnchorBolt is recording that the app stopped");
            }
            return TRUE;
        case WM_ENDSESSION:
            if (!wp) {
                // Cancelled: SM_SHUTTINGDOWN no longer says anything.
                if (!(lp & ENDSESSION_CLOSEAPP)) g_sessionEndCancelled = true;
            } else if (lp & ENDSESSION_CLOSEAPP) {
                requestStop(kStopAsked);
                g_stopGate.wait(kStopWaitEndSession);
            } else {
                g_sessionEnd = true;
                requestStop((lp & ENDSESSION_LOGOFF) ? kStopSessionEnded : kStopShutdown);
                g_stopGate.wait(kStopWaitEndSession);
            }
            ShutdownBlockReasonDestroy(h);
            return 0;
        case WM_CLOSE:
            // From outside (taskkill without /f): a polite request to stop.
            requestStop(kStopAsked);
            return 0;
        case kSessionWindowQuit:
            if (g_sessionWindowQuitting) DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

#else
Proc spawnApp(const StartOptions& opt, const string& logFile, VenueStore* capture,
              const string& mcpToken) {
    int pfd[2] = {-1, -1};
    if (capture && capture->capturesAppOutput()) {
        // CLOEXEC on both ends: only the child's dup2'd stdout/stderr keep the
        // write end, not processes our other threads start (popen).
#if defined(__linux__)
        bool ok = ::pipe2(pfd, O_CLOEXEC) == 0;
#else
        bool ok = ::pipe(pfd) == 0;
        if (ok) {
            fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
            fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
        }
#endif
        if (!ok) {
            logWarning("anchorbolt") << "cannot capture the app's output (pipe failed);"
                                        " its log is not kept this run";
            pfd[0] = pfd[1] = -1;
        }
    }
    pid_t pid = fork();
    if (pid == 0) {
        umask(g_inheritedUmask);
        if (!opt.cwd.empty() && chdir(opt.cwd.c_str()) != 0) _exit(126);
        if (pfd[1] >= 0) {
            // dup2 clears CLOEXEC on the copy, but dup2(x, x) does nothing:
            // when the write end already is fd 1 or 2 (start was launched
            // with them closed), clear CLOEXEC by hand.
            for (int target : {STDOUT_FILENO, STDERR_FILENO}) {
                if (pfd[1] == target) fcntl(target, F_SETFD, 0);
                else dup2(pfd[1], target);
            }
            // Captured output: if start dies, the pipe has no reader and a
            // write would kill the app with SIGPIPE. Ignored, the write
            // fails with EPIPE instead and the app keeps running, as it does
            // when it writes to a log file. (An ignored signal stays ignored
            // across exec.)
            signal(SIGPIPE, SIG_IGN);
        }
        setenv("TRUSSC_MCP", "1", 1);
        setenv("TRUSSC_MCP_PORT", to_string(opt.port).c_str(), 1);
        setenv("TRUSSC_LOG_FILE", logFile.c_str(), 1);   // "" = no log file
        // Start consumed both tokens before workers existed. Restore the effective
        // MCP token only in this child (generated, supplied to start, or none).
        if (!mcpToken.empty()) setenv("TRUSSC_MCP_TOKEN", mcpToken.c_str(), 1);
        vector<char*> argv;
        argv.push_back(const_cast<char*>(opt.runPath.c_str()));
        for (const auto& a : opt.appArgs) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execv(opt.runPath.c_str(), argv.data());
        _exit(127);  // exec failed
    }
    if (pfd[1] >= 0) ::close(pfd[1]);
    if (pfd[0] >= 0) {
        if (pid < 0) {
            ::close(pfd[0]);
        } else {
            int rd = pfd[0];
            ++g_outputReaders;
            uint64_t run = capture->beginAppRun();
            thread([rd, capture, run]() {
                char buf[8192];
                for (;;) {
                    ssize_t n = ::read(rd, buf, sizeof(buf));
                    if (n > 0) { capture->appOutput(buf, (size_t)n, false, run); continue; }
                    if (n < 0 && errno == EINTR) continue;
                    break;
                }
                capture->appOutput(nullptr, 0, true, run);
                ::close(rd);
                --g_outputReaders;
            }).detach();
        }
    }
    return Proc{pid};
}

// Leave the child waitable for pollExit.
bool appExited(const Proc& p) {
    siginfo_t info{};
    return waitid(P_PID, p.pid, &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid == p.pid;
}

// Exited? Fills `exit.how` for the event log; exit.giveUp = exec failure (bad path) —
// retrying would fail forever.
bool pollExit(Proc& p, ProcExit& exit) {
    int st = 0;
    if (waitpid(p.pid, &st, WNOHANG) != p.pid) return false;
    exit.giveUp = false;
    exit.signaled = false;
    if (WIFEXITED(st)) {
        int code = WEXITSTATUS(st);
        if (code == 127) {
            exit.how = "app failed to exec (bad path?)";
            exit.giveUp = true;
        } else {
            exit.how = "app exited (code " + to_string(code) + ")";
        }
    } else if (WIFSIGNALED(st)) {
        exit.signaled = true;
        exit.how = "app killed by signal " + to_string(WTERMSIG(st));
    } else {
        exit.how = "app stopped unexpectedly";
    }
    return true;
}

// SIGTERM with a 5s window for a clean shutdown, then SIGKILL. Reaps the child.
void terminateApp(Proc& p) {
    kill(p.pid, SIGTERM);
    for (int i = 0; i < 50; ++i) {
        int st = 0;
        if (waitpid(p.pid, &st, WNOHANG) == p.pid) return;
        this_thread::sleep_for(chrono::milliseconds(100));
    }
    logWarning("anchorbolt") << "app ignored SIGTERM for 5s; sending SIGKILL";
    kill(p.pid, SIGKILL);
    int st = 0;
    waitpid(p.pid, &st, 0);
}

void closeProc(Proc&) {}

#endif

} // namespace startimpl
