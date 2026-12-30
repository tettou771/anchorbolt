// anchorbolt start: the child process layer (spawn, exit, stop) and, on
// Windows, the console handler and the session window.
#pragma once
#include "StartInternal.h"
#include "VenueStore.h"

namespace startimpl {

#ifdef _WIN32

struct Proc {
    HANDLE process = nullptr;
    HANDLE job = nullptr;
    DWORD  pid = 0;
    bool valid() const { return process != nullptr; }
};

BOOL WINAPI consoleCtrl(DWORD type);
LRESULT CALLBACK sessionWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp);
extern const wchar_t kSessionWindowClass[];
extern const UINT kSessionWindowQuit;

// The hidden window's thread. Its message loop only ever sees this thread's
// own messages; the supervised app's windows live in another process.
class SessionWatch {
public:
    void start() {
        thread_ = thread([this] { run(); });
        unique_lock<mutex> lock(mu_);
        cv_.wait_for(lock, chrono::seconds(2), [&] { return ready_; });
    }
    // Normal stop: end the thread (after the stop gate opened, so a
    // WM_ENDSESSION in progress returns first).
    void stop() {
        if (!thread_.joinable()) return;
        HWND h;
        {
            lock_guard<mutex> lock(mu_);
            h = hwnd_;
        }
        g_sessionWindowQuitting = true;
        if (h && PostMessageW(h, kSessionWindowQuit, 0, 0)) thread_.join();
        else thread_.detach();   // never came up: nothing to wait for
    }
private:
    void run() {
        HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSW wc{};
        wc.lpfnWndProc = sessionWndProc;
        wc.hInstance = inst;
        wc.lpszClassName = kSessionWindowClass;
        RegisterClassW(&wc);
        // Top-level and never shown: WS_OVERLAPPED without WS_VISIBLE.
        HWND h = CreateWindowExW(0, kSessionWindowClass, L"AnchorBolt venue", WS_OVERLAPPED,
                                 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
        {
            lock_guard<mutex> lock(mu_);
            hwnd_ = h;
            ready_ = true;
        }
        cv_.notify_all();
        if (!h) {
            logWarning("anchorbolt") << "no session window (error " << GetLastError()
                                     << "): a logoff or shutdown will not be reported as a stop";
            return;
        }
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    thread thread_;
    mutex mu_;
    condition_variable cv_;
    bool ready_ = false;
    HWND hwnd_ = nullptr;
};

#else

struct Proc {
    pid_t pid = -1;
    bool valid() const { return pid > 0; }
};

#endif

// StartProcess.cpp
void waitOutputReaders(int ms);
Proc spawnApp(const StartOptions& opt, const string& logFile, VenueStore* capture,
              const string& mcpToken);
bool appExited(const Proc& p);
struct ProcExit {
    string how;
    bool giveUp = false;
    bool signaled = false;
};
bool pollExit(Proc& p, ProcExit& exit);
void terminateApp(Proc& p);

#ifdef _WIN32
// At a shutdown Windows tells the programs from the highest level down
// (applications: 0x100-0x3FF, 0x280 by default).
// First: we hear of it before the app we supervise does, so the stop is
// recorded and the app is closed by us, not ended under us.
// Last: for a remote reboot, once the app is down. A program that holds the
// shutdown up is asked while we still run, so when it is cancelled the app
// can be started again.
constexpr DWORD kShutdownToldFirst = 0x3FF;
constexpr DWORD kShutdownToldLast = 0x100;
bool askToBeToldOfShutdown(DWORD level);
#endif
void closeProc(Proc& p);

} // namespace startimpl
