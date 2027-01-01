#include "Cli.h"
#include "Version.h"

#include <TrussC.h>

#include <algorithm>
#include <iostream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <crt_externs.h>
#else
extern char** environ;
#endif

using namespace std;

namespace cli {

#ifdef _WIN32
namespace {
// Our output is UTF-8 (paths, app names, the app's own log lines). A console
// on a legacy code page (932 on Japanese Windows) would show it garbled, so
// while anchorbolt runs in a console its output code page is UTF-8; the
// previous one comes back at exit (a normal return or exit(), not a kill).
// Pipes and files are untouched: CLI text itself is kept ASCII for them.
struct ConsoleUtf8 {
    UINT prev = 0;   // 0 = nothing to restore
    ConsoleUtf8() {
        auto isConsole = [](DWORD which) {
            HANDLE h = GetStdHandle(which);
            DWORD mode = 0;
            return h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode);
        };
        if (!isConsole(STD_OUTPUT_HANDLE) && !isConsole(STD_ERROR_HANDLE)) return;
        UINT cp = GetConsoleOutputCP();
        if (cp != 0 && cp != CP_UTF8 && SetConsoleOutputCP(CP_UTF8)) prev = cp;
    }
    ~ConsoleUtf8() {
        if (prev) SetConsoleOutputCP(prev);
    }
};
}  // namespace
#endif

void useUtf8Console() {
#ifdef _WIN32
    // Static: its destructor also runs on exit() from deeper in a command.
    static ConsoleUtf8 consoleUtf8;
#endif
}

vector<string> testSwitches() {
    vector<string> names;
    auto add = [&](const auto* entry) {
        auto begins = [&](const string& text) {
            for (size_t i = 0; i < text.size(); ++i) {
                auto c = entry[i];
#ifdef _WIN32
                if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
#endif
                if (c != text[i]) return false;
            }
            return true;
        };
        // The reboot command's test hook has a name of its own.
        if (!begins("ANCHORBOLT_TEST_") && !begins("ANCHORBOLT_REBOOT_CMD=")) return;
        string name;
        for (size_t i = 0; entry[i] && entry[i] != '=' && i < 64; ++i) {
            auto c = entry[i];
            name += (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '_' ? (char)c : '?';
        }
        names.push_back(std::move(name));
    };
#ifdef _WIN32
    wchar_t* block = GetEnvironmentStringsW();
    if (block) {
        for (const wchar_t* entry = block; *entry;) {
            if (*entry != '=') add(entry);
            while (*entry) ++entry;
            ++entry;
        }
        FreeEnvironmentStringsW(block);
    }
    sort(names.begin(), names.end(), [](const string& a, const string& b) {
        return lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
            if (x >= 'a' && x <= 'z') x -= 'a' - 'A';
            if (y >= 'a' && y <= 'z') y -= 'a' - 'A';
            return x < y;
        });
    });
#else
#ifdef __APPLE__
    char** env = *_NSGetEnviron();
#else
    char** env = environ;
#endif
    if (env) for (; *env; ++env) add(*env);
    sort(names.begin(), names.end());
#endif
    return names;
}

string testSwitchWarning(const vector<string>& names) {
    if (names.empty()) return "";
    string text = "test switches are set in the environment (not for normal use): ";
    for (size_t i = 0; i < names.size(); ++i) {
        if (i) text += ", ";
        text += names[i];
    }
    return text;
}

bool wantsHelp(const vector<string>& args) {
    for (size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--") break;
        if (args[i] == "-h" || args[i] == "--help") return true;
    }
    return false;
}

bool isHelpRequest(const vector<string>& args, bool* verbose) {
    if (args.empty()) return false;
    const string& cmd = args[0];
    if (cmd != "-h" && cmd != "--help" && cmd != "help" && cmd != "--help-all") return false;
    if (verbose)
        *verbose = cmd == "--help-all" ||
                   any_of(args.begin(), args.end(),
                          [](const string& a) { return a == "--verbose" || a == "-v"; });
    return true;
}

bool isVersionRequest(const string& cmd) {
    return cmd == "-v" || cmd == "--version" || cmd == "version";
}

void printVersion() {
    cout << "AnchorBolt " << kAnchorboltVersion
         << " (TrussC " << tc::getVersion() << ")" << endl;
}

int rejectOtherBinary(bool server, const string& cmd) {
    static const char* const serverCmds[] = {"serve", "token", "approvals"};
    static const char* const venueCmds[] = {"start", "deploy", "setup-autostart", "autostart", kKioskCommand};
    bool other = false;
    if (server) {
        for (const char* c : venueCmds) other = other || cmd == c;
    } else {
        for (const char* c : serverCmds) other = other || cmd == c;
    }
    if (!other) return -1;
    cerr << (server ? kServerBinary : kVenueBinary) << ": '" << cmd << "' is a "
         << (server ? "venue" : "fleet server") << " command; run '"
         << (server ? kVenueBinary : kServerBinary) << " " << cmd << "' instead" << endl;
    return 2;
}

} // namespace cli
