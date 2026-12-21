// =============================================================================
// Remote desktop detection (start side) and the report check (both sides).
// See RemoteDesktop.h for the rules this file keeps.
// =============================================================================

#include "RemoteDesktop.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#pragma comment(lib, "advapi32.lib")
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

using namespace std;
using namespace tc;
namespace fs = std::filesystem;

namespace rdesk {

// --- patterns -----------------------------------------------------------------

namespace {

bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isAlpha(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
bool isAlnum(char c) { return isDigit(c) || isAlpha(c); }

// Printable ASCII only (no controls, no DEL), at most `maxLen` bytes. The
// dashboard shows these as text; the check keeps odd bytes out of the store.
bool printable(const string& s, size_t maxLen) {
    if (s.size() > maxLen) return false;
    for (unsigned char c : s)
        if (c < 0x20 || c > 0x7e) return false;
    return true;
}

} // namespace

bool validNumericId(const string& s) {
    if (s.size() < 6 || s.size() > 12) return false;
    return all_of(s.begin(), s.end(), isDigit);
}

bool validRustDeskId(const string& s) {
    if (validNumericId(s)) return true;
    // RustDesk's custom IDs: 6-16 characters, a letter first.
    if (s.size() < 6 || s.size() > 16 || !isAlpha(s[0])) return false;
    return all_of(s.begin(), s.end(), [](char c) { return isAlnum(c) || c == '_' || c == '-'; });
}

bool validAnyDeskAlias(const string& s) {
    size_t at = s.find('@');
    if (at == string::npos || at == 0 || at > 48) return false;
    string name = s.substr(0, at), ns = s.substr(at + 1);
    if (ns.empty() || ns.size() > 32) return false;
    if (!isAlnum(name[0]) || !isAlnum(ns[0])) return false;
    for (char c : name)
        if (!(isAlnum(c) || c == '.' || c == '_' || c == '-')) return false;
    for (char c : ns)
        if (!(isAlnum(c) || c == '-')) return false;
    return true;
}

Json sanitize(const Json& report) {
    Json out = Json::array();
    if (!report.is_array()) return out;
    set<string> seen;
    for (auto& e : report) {
        if (!e.is_object() || !e.contains("tool") || !e["tool"].is_string()) continue;
        string tool = e["tool"].get<string>();
        if (tool != kRustDesk && tool != kAnyDesk && tool != kTeamViewer && tool != kChromeRd)
            continue;
        if (!seen.insert(tool).second) continue;
        auto str = [&](const char* k) -> string {
            return e.contains(k) && e[k].is_string() ? e[k].get<string>() : string();
        };
        Json o = {{"tool", tool}};
        string id = str("id");
        bool idOk = tool == kRustDesk ? validRustDeskId(id)
                  : tool == kChromeRd ? false
                  : validNumericId(id);
        if (idOk) o["id"] = id;
        if (tool == kAnyDesk) {
            string alias = str("alias");
            if (validAnyDeskAlias(alias)) o["alias"] = alias;
        }
        string ver = str("version");
        if (!ver.empty() && printable(ver, 64)) o["version"] = ver;
        if (tool == kRustDesk && e.contains("config") && e["config"].is_boolean() &&
            e["config"].get<bool>()) {
            // What the venue's RustDesk connects through. Shown as text only,
            // never put in a link.
            string server = str("server"), api = str("apiServer");
            if (printable(server, 255) && printable(api, 255)) {
                o["config"] = true;
                o["server"] = server;
                o["apiServer"] = api;
            }
        }
        out.push_back(o);
        if (out.size() >= 8) break;
    }
    return out;
}

// --- running a tool -------------------------------------------------------------

namespace {

constexpr int kRunTimeoutMs = 5000;        // per command
constexpr size_t kRunOutputCap = 16 * 1024; // bytes kept from stdout

// The environment snapshot of the scan running on this thread (set by scan()).
thread_local const Env* t_env = nullptr;

// ANCHORBOLT_TEST_RD_ROOT: a TEST HOOK ONLY. Every fixed install path is
// looked up under this directory instead of "/", and the PATH search looks
// only in <root>/path, so a test runs fake tools and never the real ones.
const char* testRoot() {
    return t_env && !t_env->testRoot.empty() ? t_env->testRoot.c_str() : nullptr;
}

bool stopRequested() { return t_env && t_env->stop && t_env->stop->load(); }

// The tools' cwd for this scan ("" = none usable: no tool is run).
thread_local fs::path t_workDir;

fs::path rooted(const fs::path& p) {
    const char* r = testRoot();
    if (!r) return p;
    return fs::path(r) / p.relative_path();
}

bool isFile(const fs::path& p) {
    error_code ec;
    return fs::is_regular_file(p, ec);
}

bool isDir(const fs::path& p) {
    error_code ec;
    return fs::is_directory(p, ec);
}

// A directory from the snapshot. Empty when unset.
fs::path envDir(const char* name) {
    if (!t_env) return {};
    auto it = t_env->dirs.find(name);
    return it == t_env->dirs.end() ? fs::path() : it->second;
}

// The first of the known install paths that exists, else the first `name`
// found on PATH. Empty when neither has it.
fs::path findTool(const vector<fs::path>& known, const string& name) {
    for (auto& k : known) {
        if (k.empty()) continue;
        fs::path p = rooted(k);
        if (isFile(p)) return p;
    }
    if (name.empty()) return {};
    vector<fs::path> dirs;
    if (const char* r = testRoot()) {
        dirs.push_back(fs::path(r) / "path");
    } else {
#ifdef _WIN32
        const char sep = ';';
#else
        const char sep = ':';
#endif
        string path = t_env ? t_env->path : string();
        size_t b = 0;
        while (b <= path.size()) {
            size_t e = path.find(sep, b);
            if (e == string::npos) e = path.size();
            // Only absolute directories: an empty or relative entry would
            // mean "the current directory".
            fs::path d = path.substr(b, e - b);
            if (d.is_absolute()) dirs.push_back(d);
            b = e + 1;
        }
    }
    for (auto& d : dirs) {
        fs::path p = d / name;
        if (isFile(p)) return p;
#ifdef _WIN32
        p = d / (name + ".exe");
        if (isFile(p)) return p;
#endif
    }
    return {};
}

string trim(string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
        s.pop_back();
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t')) ++b;
    return s.substr(b);
}

// The first line with something on it.
string firstLine(const string& out) {
    size_t b = 0;
    while (b < out.size()) {
        size_t e = out.find('\n', b);
        if (e == string::npos) e = out.size();
        string line = trim(out.substr(b, e - b));
        if (!line.empty()) return line;
        b = e + 1;
    }
    return "";
}

// Environment variables a tool never gets: the supervisor's own secrets.
// Case-insensitive (Windows names are; on POSIX this only drops more).
template <class Str>
bool secretEnvEntry(const Str& nameEq) {
    auto starts = [&](const char* prefix) {
        size_t n = strlen(prefix);
        if (nameEq.size() < n) return false;
        for (size_t i = 0; i < n; ++i) {
            auto c = nameEq[i];
            if (c >= 'a' && c <= 'z') c = (decltype(c))(c - 'a' + 'A');
            if (c != (decltype(c))prefix[i]) return false;
        }
        return true;
    };
    return starts("ANCHORBOLT_") || starts("TRUSSC_MCP_TOKEN=");
}

#ifdef _WIN32

// Run `exe` with fixed arguments, no shell, no window; stdout into `out`
// (capped). False on launch failure, timeout or a non-zero exit.
bool runTool(const fs::path& exe, const vector<string>& args, string& out) {
    out.clear();
    if (t_workDir.empty()) return false;
    const wstring cwdW = t_workDir.wstring();
    wstring cl = L"\"" + exe.wstring() + L"\"";
    for (auto& a : args) cl += L" " + fs::path(a).wstring();   // fixed ASCII literals

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa, OPEN_EXISTING, 0, nullptr);
    if (nul == INVALID_HANDLE_VALUE) { CloseHandle(rd); CloseHandle(wr); return false; }

    // Only these two handles are inherited, not whatever else this process
    // holds open (the app's pipes, sockets).
    HANDLE inherit[2] = {wr, nul};
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    vector<char> attrBuf(attrSize);
    auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    bool attrOk = InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
                  UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                            inherit, sizeof(inherit), nullptr, nullptr);

    // The environment without the supervisor's secrets (from the snapshot).
    wstring envBlock = t_env ? t_env->block : wstring();
    if (envBlock.empty()) envBlock.push_back(L'\0');
    envBlock.push_back(L'\0');

    // A job object: the timeout ends the tool and whatever it started.
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = nul;
    si.lpAttributeList = attrOk ? attrs : nullptr;
    PROCESS_INFORMATION pi{};
    vector<wchar_t> clBuf(cl.begin(), cl.end());
    clBuf.push_back(L'\0');
    wstring exeW = exe.wstring();
    BOOL ok = attrOk && CreateProcessW(exeW.c_str(), clBuf.data(), nullptr, nullptr, TRUE,
                                       CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT |
                                           EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED,
                                       envBlock.data(), cwdW.c_str(), &si.StartupInfo, &pi);
    if (attrOk) DeleteProcThreadAttributeList(attrs);
    CloseHandle(wr);
    CloseHandle(nul);
    if (!ok) { CloseHandle(rd); if (job) CloseHandle(job); return false; }
    // In the job before it runs a single instruction, then let it go.
    if (job && !AssignProcessToJobObject(job, pi.hProcess)) { CloseHandle(job); job = nullptr; }
    ResumeThread(pi.hThread);

    auto deadline = chrono::steady_clock::now() + chrono::milliseconds(kRunTimeoutMs);
    // Reads what is there, up to the cap and never past the deadline. At the
    // cap reading stops: a tool that keeps writing blocks on the full pipe
    // and is ended at the deadline.
    auto drain = [&]() {
        DWORD avail = 0;
        while (out.size() < kRunOutputCap && chrono::steady_clock::now() < deadline &&
               PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            char buf[4096];
            DWORD want = (DWORD)min<size_t>({(size_t)avail, sizeof(buf), kRunOutputCap - out.size()});
            DWORD n = 0;
            if (!ReadFile(rd, buf, want, &n, nullptr) || n == 0) break;
            out.append(buf, n);
        }
    };
    bool exited = false;
    while (chrono::steady_clock::now() < deadline && !stopRequested()) {
        drain();
        if (WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0) { exited = true; break; }
    }
    if (exited) drain();
    DWORD code = 1;
    if (exited) {
        GetExitCodeProcess(pi.hProcess, &code);
    } else {
        if (job) TerminateJobObject(job, 1);
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 1000);
    }
    if (job) CloseHandle(job);   // KILL_ON_JOB_CLOSE: nothing it started outlives it
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(rd);
    return exited && code == 0;
}

#else

bool runTool(const fs::path& exe, const vector<string>& args, string& out) {
    out.clear();
    if (t_workDir.empty()) return false;
    // Everything the child needs is built before fork (only async-signal-
    // safe calls between fork and exec).
    string exeS = exe.string();
    string cwdS = t_workDir.string();
    vector<char*> argv;
    argv.push_back(const_cast<char*>(exeS.c_str()));
    for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    vector<char*> envp;
    if (t_env)
        for (auto& v : t_env->vars) envp.push_back(const_cast<char*>(v.c_str()));
    envp.push_back(nullptr);

    // CLOEXEC from the start where the platform can (pipe2), so an app spawn
    // forking on another thread meanwhile never inherits the pipe.
    int pfd[2] = {-1, -1};
#if defined(__linux__)
    if (::pipe2(pfd, O_CLOEXEC) != 0) return false;
#else
    if (::pipe(pfd) != 0) return false;
    fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
#endif
    fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL) | O_NONBLOCK);
    int devnull = ::open("/dev/null", O_RDWR | O_CLOEXEC);
    if (devnull < 0) { ::close(pfd[0]); ::close(pfd[1]); return false; }

    pid_t pid = fork();
    if (pid == 0) {
        // Its own group: a timeout kills whatever it started too. (A tool
        // that calls setsid() leaves the group and would outlive the kill;
        // these tools' read-only commands do not.)
        setpgid(0, 0);
        // Never start's cwd: whatever the tool writes there lands in the
        // scan's temp dir.
        if (chdir(cwdS.c_str()) != 0) _exit(127);
        dup2(devnull, STDIN_FILENO);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        execve(exeS.c_str(), argv.data(), envp.data());
        _exit(127);
    }
    ::close(pfd[1]);
    ::close(devnull);
    if (pid < 0) { ::close(pfd[0]); return false; }

    auto deadline = chrono::steady_clock::now() + chrono::milliseconds(kRunTimeoutMs);
    // Reads what is there, up to the cap and never past the deadline; false
    // once there is nothing more to read (EOF, or the cap: a tool that keeps
    // writing then blocks on the full pipe and is killed at the deadline).
    auto drain = [&]() -> bool {
        char buf[4096];
        while (out.size() < kRunOutputCap && chrono::steady_clock::now() < deadline) {
            ssize_t n = ::read(pfd[0], buf, min(sizeof(buf), kRunOutputCap - out.size()));
            if (n > 0) { out.append(buf, (size_t)n); continue; }
            if (n == 0) return false;
            return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
        }
        return out.size() < kRunOutputCap;
    };
    bool exited = false, open = true;
    int status = 0;
    while (chrono::steady_clock::now() < deadline && !stopRequested()) {
        if (open) {
            pollfd p{pfd[0], POLLIN, 0};
            ::poll(&p, 1, 20);
            open = drain();
        } else {
            ::poll(nullptr, 0, 20);
        }
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) { exited = true; break; }
        if (w < 0 && errno != EINTR) break;
    }
    if (open && exited) drain();
    if (!exited) {
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
    ::close(pfd[0]);
    return exited && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

#endif

// Run and return the first non-empty output line ("" on any failure).
string runLine(const fs::path& exe, const vector<string>& args) {
    string out;
    if (!runTool(exe, args, out)) return "";
    return firstLine(out);
}

// Drop ANSI colour sequences (ESC [ ... letter), which `teamviewer info` uses.
[[maybe_unused]] string stripAnsi(const string& s) {
    string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\x1b' && i + 1 < s.size() && s[i + 1] == '[') {
            i += 2;
            while (i < s.size() && !isAlpha(s[i])) ++i;
            continue;
        }
        o += s[i];
    }
    return o;
}

// --- RustDesk ---

// RustDesk2.toml: only [options] custom-rendezvous-server and api-server are
// taken; every other line is skipped without being kept. (RustDesk.toml,
// which holds the password and the key pair, is never opened.)
struct RustDeskConfig {
    bool read = false;
    string server, apiServer;
};

fs::path rustDeskConfigDir() {
#ifdef _WIN32
    fs::path appData = envDir("APPDATA");
    return appData.empty() ? fs::path() : appData / "RustDesk" / "config";
#elif defined(__APPLE__)
    fs::path home = envDir("HOME");
    return home.empty() ? fs::path() : home / "Library" / "Preferences" / "com.carriez.RustDesk";
#else
    fs::path xdg = envDir("XDG_CONFIG_HOME");
    if (!xdg.empty() && xdg.is_absolute()) return xdg / "rustdesk";
    fs::path home = envDir("HOME");
    return home.empty() ? fs::path() : home / ".config" / "rustdesk";
#endif
}

RustDeskConfig readRustDeskConfig() {
    RustDeskConfig c;
    fs::path dir = rustDeskConfigDir();
    if (dir.empty()) return c;
    fs::path file = dir / "RustDesk2.toml";
    error_code ec;
    auto size = fs::file_size(file, ec);
    if (ec || size > 256 * 1024) return c;
    ifstream in(file, ios::binary);
    if (!in) return c;
    c.read = true;
    string line, section;
    while (getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '[') { section = line; continue; }
        if (section != "[options]") continue;
        size_t eq = line.find('=');
        if (eq == string::npos) continue;
        string key = trim(line.substr(0, eq));
        if (key.size() >= 2 && (key[0] == '\'' || key[0] == '"') && key.back() == key[0])
            key = key.substr(1, key.size() - 2);
        string* dst = key == "custom-rendezvous-server" ? &c.server
                    : key == "api-server" ? &c.apiServer : nullptr;
        if (!dst) continue;
        string v = trim(line.substr(eq + 1));
        if (v.size() >= 2 && (v[0] == '\'' || v[0] == '"')) {
            size_t end = v.find(v[0], 1);
            v = end == string::npos ? string() : v.substr(1, end - 1);
        }
        *dst = trim(v);
    }
    return c;
}

Json scanRustDesk() {
    vector<fs::path> known;
#ifdef _WIN32
    for (auto* pf : {"ProgramFiles", "ProgramW6432"})
        if (!envDir(pf).empty()) known.push_back(envDir(pf) / "RustDesk" / "rustdesk.exe");
    fs::path exe = findTool(known, "rustdesk");
#elif defined(__APPLE__)
    known.push_back("/Applications/RustDesk.app/Contents/MacOS/RustDesk");
    fs::path exe = findTool(known, "rustdesk");
#else
    known.push_back("/usr/bin/rustdesk");
    known.push_back("/usr/local/bin/rustdesk");
    known.push_back("/usr/share/rustdesk/rustdesk");
    fs::path exe = findTool(known, "rustdesk");
#endif
    if (exe.empty()) return nullptr;
    Json e = {{"tool", kRustDesk}};
    e["id"] = runLine(exe, {"--get-id"});
    e["version"] = runLine(exe, {"--version"});
    RustDeskConfig c = readRustDeskConfig();
    if (c.read) {
        e["config"] = true;
        e["server"] = c.server;
        e["apiServer"] = c.apiServer;
    }
    return e;
}

// --- AnyDesk ---

Json scanAnyDesk() {
    vector<fs::path> known;
#ifdef _WIN32
    for (auto* pf : {"ProgramFiles(x86)", "ProgramFiles", "ProgramW6432"})
        if (!envDir(pf).empty()) known.push_back(envDir(pf) / "AnyDesk" / "AnyDesk.exe");
#elif defined(__APPLE__)
    known.push_back("/Applications/AnyDesk.app/Contents/MacOS/AnyDesk");
#else
    known.push_back("/usr/bin/anydesk");
    known.push_back("/usr/local/bin/anydesk");
    known.push_back("/opt/anydesk/anydesk");
#endif
    fs::path exe = findTool(known, "anydesk");
    if (exe.empty()) return nullptr;
    Json e = {{"tool", kAnyDesk}};
    e["id"] = runLine(exe, {"--get-id"});
    e["alias"] = runLine(exe, {"--get-alias"});
    e["version"] = runLine(exe, {"--version"});
    return e;
}

// --- TeamViewer ---

#ifdef _WIN32
// HKLM\SOFTWARE\TeamViewer (64-bit view, then the 32-bit one): ClientID
// (DWORD) and Version (string). Read-only key access. A view whose key opens
// without a ClientID does not end the search. False when the key is absent
// in both views.
bool teamViewerRegistry(string& id, string& version) {
    bool found = false;
    for (REGSAM view : {KEY_WOW64_64KEY, KEY_WOW64_32KEY}) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\TeamViewer", 0,
                          KEY_QUERY_VALUE | view, &key) != ERROR_SUCCESS)
            continue;
        found = true;
        DWORD v = 0, size = sizeof(v), type = 0;
        if (RegQueryValueExW(key, L"ClientID", nullptr, &type, reinterpret_cast<BYTE*>(&v),
                             &size) == ERROR_SUCCESS && type == REG_DWORD && v != 0)
            id = to_string(v);
        wchar_t buf[64] = {};
        DWORD bsize = sizeof(buf) - sizeof(wchar_t);
        string ver;
        if (RegQueryValueExW(key, L"Version", nullptr, &type, reinterpret_cast<BYTE*>(buf),
                             &bsize) == ERROR_SUCCESS && type == REG_SZ) {
            for (wchar_t* p = buf; *p; ++p)
                if (*p < 0x80) ver.push_back((char)*p);
        }
        RegCloseKey(key);
        if (version.empty() || !id.empty()) version = ver.empty() ? version : ver;
        if (!id.empty()) break;
    }
    return found;
}
#endif

Json scanTeamViewer() {
    Json e = {{"tool", kTeamViewer}};
#ifdef _WIN32
    string id, version;
    bool reg = teamViewerRegistry(id, version);
    vector<fs::path> known;
    for (auto* pf : {"ProgramFiles", "ProgramFiles(x86)", "ProgramW6432"})
        if (!envDir(pf).empty()) known.push_back(envDir(pf) / "TeamViewer" / "TeamViewer.exe");
    if (!reg && findTool(known, "").empty()) return nullptr;
    e["id"] = id;
    e["version"] = version;
#elif defined(__APPLE__)
    fs::path app;
    for (auto* a : {"/Applications/TeamViewer.app", "/Applications/TeamViewerHost.app"})
        if (isDir(rooted(a))) { app = rooted(a); break; }
    if (app.empty()) return nullptr;
    // plutil -extract ... raw -o - prints one value to stdout and writes nothing.
    fs::path plutil = rooted("/usr/bin/plutil");
    fs::path prefs = rooted("/Library/Preferences/com.teamviewer.teamviewer.preferences.plist");
    if (isFile(plutil) && isFile(prefs))
        e["id"] = runLine(plutil, {"-extract", "ClientID", "raw", "-o", "-", prefs.string()});
    fs::path info = app / "Contents" / "Info.plist";
    if (isFile(plutil) && isFile(info))
        e["version"] = runLine(plutil, {"-extract", "CFBundleShortVersionString", "raw", "-o", "-",
                                        info.string()});
#else
    fs::path exe = findTool({"/usr/bin/teamviewer", "/opt/teamviewer/tv_bin/script/teamviewer"},
                            "teamviewer");
    if (exe.empty()) return nullptr;
    string out;
    runTool(exe, {"info"}, out);
    // "TeamViewer ID:  123456789" (without root the ID can be missing), and a
    // "TeamViewer  15.x.y" line for the version.
    size_t b = 0;
    out = stripAnsi(out);
    while (b < out.size()) {
        size_t nl = out.find('\n', b);
        if (nl == string::npos) nl = out.size();
        string line = trim(out.substr(b, nl - b));
        b = nl + 1;
        if (line.rfind("TeamViewer ID:", 0) == 0) {
            e["id"] = trim(line.substr(14));
        } else if (line.rfind("TeamViewer", 0) == 0 && !e.contains("version")) {
            // first token that looks like a version number
            size_t i = 10;
            while (i < line.size()) {
                while (i < line.size() && line[i] == ' ') ++i;
                size_t j = line.find(' ', i);
                if (j == string::npos) j = line.size();
                string tok = line.substr(i, j - i);
                if (!tok.empty() && isDigit(tok[0]) && tok.find('.') != string::npos) {
                    e["version"] = tok;
                    break;
                }
                i = j;
            }
        }
    }
#endif
    return e;
}

// --- Chrome Remote Desktop (no ID: the host belongs to a Google account) ---

Json scanChromeRd() {
    bool found = false;
#ifdef _WIN32
    for (auto* pf : {"ProgramFiles(x86)", "ProgramFiles", "ProgramW6432"})
        if (!envDir(pf).empty() && isDir(envDir(pf) / "Google" / "Chrome Remote Desktop"))
            found = true;
#elif defined(__APPLE__)
    found = isDir(rooted("/Library/PrivilegedHelperTools/ChromeRemoteDesktopHost.app"));
#else
    found = isFile(rooted("/opt/google/chrome-remote-desktop/chrome-remote-desktop"));
#endif
    if (!found) return nullptr;
    return Json{{"tool", kChromeRd}};
}

} // namespace

Env snapshotEnv() {
    Env env;
    auto get = [](const char* n) { const char* v = getenv(n); return v ? string(v) : string(); };
    env.testRoot = get("ANCHORBOLT_TEST_RD_ROOT");
    env.path = get("PATH");
#ifdef _WIN32
    for (const wchar_t* n : {L"APPDATA", L"ProgramFiles", L"ProgramFiles(x86)", L"ProgramW6432"}) {
        const wchar_t* v = _wgetenv(n);
        if (v && *v) env.dirs[fs::path(n).string()] = fs::path(v);
    }
    if (wchar_t* block = GetEnvironmentStringsW()) {
        for (wchar_t* p = block; *p; p += wcslen(p) + 1) {
            wstring kv(p);
            if (secretEnvEntry(kv)) continue;
            env.block += kv;
            env.block.push_back(L'\0');
        }
        FreeEnvironmentStringsW(block);
    }
#else
    for (const char* n : {"HOME", "XDG_CONFIG_HOME"}) {
        string v = get(n);
        if (!v.empty()) env.dirs[n] = fs::path(v);
    }
    for (char** e = environ; e && *e; ++e)
        if (!secretEnvEntry(string(*e))) env.vars.push_back(*e);
#endif
    return env;
}

Json scan(const Env& env) {
    t_env = &env;
    // A fresh, private cwd for the tools; what they leave there (logs) goes
    // with it at the end. Without one, tools are found but not run.
    error_code ec;
    t_workDir.clear();
    if (!env.workDir.empty() && env.workDir.is_absolute()) {
        fs::remove_all(env.workDir, ec);
        ec.clear();
        fs::create_directories(env.workDir, ec);
        if (!ec && isDir(env.workDir)) {
#ifndef _WIN32
            fs::permissions(env.workDir, fs::perms::owner_all, fs::perm_options::replace, ec);
#endif
            t_workDir = env.workDir;
        }
    }
    Json raw = Json::array();
    for (auto f : {scanRustDesk, scanAnyDesk, scanTeamViewer, scanChromeRd}) {
        if (stopRequested()) break;
        Json e = f();
        if (e.is_object()) raw.push_back(e);
    }
    if (!t_workDir.empty()) fs::remove_all(t_workDir, ec);
    t_workDir.clear();
    t_env = nullptr;
    return sanitize(raw);
}

} // namespace rdesk
