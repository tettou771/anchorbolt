// What the remote desktop scan makes of a tool's answer. See RemoteDesktopParse.h.
#include "RemoteDesktopParse.h"
#include "common/RemoteDesktopIds.h"

#include <cstdio>

using namespace std;

namespace rdesk {

namespace {
bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isAlpha(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
} // namespace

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

// Drop ANSI colour sequences (ESC [ ... letter), which `teamviewer info` uses.
string stripAnsi(const string& s) {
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

bool RunResult::ok() const { return kind == Exited && code == 0; }

string answerLine(const RunResult& result, const string& out) {
    return result.ok() ? firstLine(out) : "";
}

TeamViewerInfo parseTeamViewerInfo(const string& text) {
    TeamViewerInfo info;
    // "TeamViewer ID:  123456789" (without root the ID can be missing), and a
    // "TeamViewer  15.x.y" line for the version.
    size_t b = 0;
    string out = stripAnsi(text);
    while (b < out.size()) {
        size_t nl = out.find('\n', b);
        if (nl == string::npos) nl = out.size();
        string line = trim(out.substr(b, nl - b));
        b = nl + 1;
        if (line.rfind("TeamViewer ID:", 0) == 0) {
            info.id = trim(line.substr(14));
        } else if (line.rfind("TeamViewer", 0) == 0 && info.version.empty()) {
            // first token that looks like a version number
            size_t i = 10;
            while (i < line.size()) {
                while (i < line.size() && line[i] == ' ') ++i;
                size_t j = line.find(' ', i);
                if (j == string::npos) j = line.size();
                string tok = line.substr(i, j - i);
                if (!tok.empty() && isDigit(tok[0]) && tok.find('.') != string::npos) {
                    info.version = tok;
                    break;
                }
                i = j;
            }
        }
    }
    return info;
}

string teamViewerRegistryId(unsigned long type, uint32_t value) {
    return type == 4 && value != 0 ? to_string(value) : "";
}

string noIdReason(const RunResult& result, const string& out) {
    // Reading stopped at the cap. The tool then ends well or blocks until the
    // timeout, depending on how much the pipe holds: the same reason for both.
    if (out.size() >= kRunOutputCap && (result.ok() || result.kind == RunResult::TimedOut))
        return "more output than expected";
    switch (result.kind) {
    case RunResult::TimedOut: return "timed out";
    case RunResult::Signaled: return "ended by signal " + to_string(result.code);
    case RunResult::NotExecutable: return "not executable by this user";
    case RunResult::NotStarted:
        return "could not be started" + (result.code ? " (error " + to_string(result.code) + ")" : "");
    case RunResult::NoWorkDir: return "no scratch folder to run it in";
    case RunResult::Exited:
        if (result.code < 0) {   // a Windows exception code (0xC0000135) in a 32-bit long
            char hex[16];
            snprintf(hex, sizeof(hex), "0x%08X", (unsigned)result.code);
            return string("exit status ") + hex;
        }
        if (result.code) return "exit status " + to_string(result.code);
        return firstLine(out).empty() ? "no output" : "no valid ID in its output";
    }
    return "could not be started";
}

string scanSummary(const vector<Finding>& findings) {
    string out = "remote desktop scan: ";
    bool first = true;
    for (const auto& f : findings) {
        if (!first) out += "; ";
        first = false;
        out += toolName(f.tool) + (f.found ? " found" : " not found");
        if (f.found && !f.hasId && f.tool != kChromeRd)
            out += ", but its ID could not be read: " + f.reason;
    }
    return out;
}

} // namespace rdesk
