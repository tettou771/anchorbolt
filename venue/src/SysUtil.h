#pragma once

// Small helpers shared by the machine-side commands (deploy, autostart,
// the exhibition setup): running shell commands, quoting their arguments, and asking the
// person at the terminal.

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <string>

#ifdef _WIN32
#include <filesystem>
#include <io.h>       // _isatty, _fileno
#else
#include <unistd.h>
#include <sys/wait.h>
#endif

namespace sysutil {

#ifdef _WIN32
bool toUtf8(const std::wstring& in, std::string& out);
unsigned consoleCodePage();
std::string consoleToUtf8(const std::string& text, unsigned codePage = 0);
// Native path; empty on failure, with a human-readable Windows error.
std::filesystem::path windowsSystemDirectory(std::string& error);
#endif

// Quote one argument for the shell system() runs commands in: double quotes
// for cmd.exe, single quotes for /bin/sh.
inline std::string quoteArg(const std::string& s) {
#ifdef _WIN32
    return "\"" + s + "\"";
#else
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
#endif
}

// True only when stdin is an interactive terminal: isatty() on POSIX, a real
// console on Windows (not NUL, a pipe, or an MSYS pty). Prompts check this
// before blocking on getline. Defined in Start.cpp, which has <windows.h>.
bool stdinIsTty();

// Run a command with its output going straight to the terminal.
inline bool run(const std::string& cmd) {
    return system(cmd.c_str()) == 0;
}

inline bool runQuiet(const std::string& cmd) {
#ifdef _WIN32
    return system((cmd + " >nul 2>nul").c_str()) == 0;
#else
    return system((cmd + " >/dev/null 2>&1").c_str()) == 0;
#endif
}

// Run a command and collect stdout+stderr, so a failure can be explained
// with the tool's own words instead of a guess.
inline int runCaptureStatus(const std::string& cmd, std::string& out) {
    out.clear();
#ifdef _WIN32
    FILE* f = _popen((cmd + " 2>&1").c_str(), "r");
#else
    FILE* f = popen((cmd + " 2>&1").c_str(), "r");
#endif
    if (!f) return -1;
    char buf[4096];
    while (fgets(buf, sizeof(buf), f)) out += buf;
#ifdef _WIN32
    return _pclose(f);
#else
    int status = pclose(f);
    if (status < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1;
#endif
}

inline bool runCapture(const std::string& cmd, std::string& out) {
    return runCaptureStatus(cmd, out) == 0;
}

// Empty stdin, combined output, exit status (124 on timeout). POSIX keeps
// the historical fallback without a limit when `timeout` is unavailable.
int runLimited(const std::string& cmd, int seconds, std::string& out);

struct StepResult {
    enum End { Exited, NotStarted, Stopped } end;
    int code;
    bool left = false;
};

StepResult runStep(const std::string& cmd, const std::function<bool()>& stop,
                   const std::function<void(const std::string&)>& onLine);

inline std::string trimWs(std::string s) {
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    size_t b = 0;
    while (b < s.size() && isspace((unsigned char)s[b])) ++b;
    return s.substr(b);
}

inline bool haveTool(const std::string& name) {
#ifdef _WIN32
    return runQuiet("where " + name);
#else
    return runQuiet("command -v " + name);
#endif
}

// Ask until one of `choices` is answered: a single letter, or yes/no/all/
// choose/quit spelled out. No default: an empty line asks again, so a
// question that matters is never passed by pressing Enter. Returns 0 at end
// of input.
inline char askChoice(const std::string& question, const std::string& choices) {
    for (;;) {
        std::cout << question << std::flush;
        std::string line;
        if (!std::getline(std::cin, line)) { std::cout << std::endl; return 0; }
        line = trimWs(line);
        for (char& c : line) c = (char)tolower((unsigned char)c);
        char c = 0;
        if (line.size() == 1) c = line[0];
        else if (line == "yes") c = 'y';
        else if (line == "no") c = 'n';
        else if (line == "all") c = 'a';
        else if (line == "choose") c = 'c';
        else if (line == "quit") c = 'q';
        if (c && choices.find(c) != std::string::npos) return c;
    }
}

// [Y/n]: Enter means yes. For questions inside a step the person already
// chose to enter, where most answers are yes. End of input means no.
inline bool askYesDefault(const std::string& question) {
    for (;;) {
        std::cout << question << " [Y/n] " << std::flush;
        std::string line;
        if (!std::getline(std::cin, line)) { std::cout << std::endl; return false; }
        line = trimWs(line);
        for (char& c : line) c = (char)tolower((unsigned char)c);
        if (line.empty() || line == "y" || line == "yes") return true;
        if (line == "n" || line == "no") return false;
    }
}

} // namespace sysutil
