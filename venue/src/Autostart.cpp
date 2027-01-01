// =============================================================================
// anchorbolt setup-autostart — start the supervisor for an app when the user
// logs in. It shows the state and asks; `setup-autostart status` only shows.
// `deploy --autostart` registers without questions.
//
// Linux: a desktop entry imports this login's display and starts a systemd
// user unit. The unit restarts start after an error. Without systemd, a desktop
// entry runs start directly; nothing starts it again after an error.
// Neither needs root.
//
// Only files written by this command are shown, replaced or removed: they have
// both the name made from the app path and the X-AnchorBolt-App= line.
//
// Registering never starts anything: the first run is by hand (it may need a
// pairing code), and two supervisors for one app must not run side by side.
// =============================================================================

#include "common/JsonSafe.h"
#include "Autostart.h"
#include "ConfigKeys.h"
#include "RefusalRecord.h"
#include "Start.h"
#include "StartInternal.h"
#include "SysUtil.h"
#include "common/FileUtil.h"
#include "Kiosk.h"

#include <TrussC.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>

using namespace std;
using namespace tc;
using namespace sysutil;
namespace fs = std::filesystem;

namespace {

void printAutostartHelp() {
    cout <<
        "USAGE\n"
        "  anchorbolt setup-autostart        [-p <dir>]   show the state, then ask\n"
        "  anchorbolt setup-autostart status [-p <dir>]   show the state only\n"
        "\n"
        "Sets up 'anchorbolt start -p <dir>' to run when this user logs in to the\n"
        "desktop, or removes that. <dir> is what 'start -p' takes (default: the\n"
        "current directory). The server URL and token come from the identity 'start'\n"
        "saved when the app was paired, so pair it by hand once first:\n"
        "  cd <dir> && anchorbolt start --server <url> --pair <code>\n"
        "\n"
        "It starts no app itself. The files and changes are shown before the last\n"
        "question, a [y/n] without a default; nothing is written before it.\n"
        "Only entries written by this command are looked at.\n"
        "Linux: a desktop entry starts a systemd user unit at login; systemd starts\n"
        "it again after an error. Without systemd, a desktop entry alone runs start,\n"
        "which nothing starts again after an error. No root needed.\n"
        "To start at power-on without anyone at the keyboard, also turn on automatic\n"
        "login for this user.\n"
        "Without questions, while deploying: anchorbolt deploy <repo-url> --autostart\n";
}

string desktopUnescape(const string& value, bool& ok) {
    string out;
    for (size_t i = 0; i < value.size(); ++i) {
        char c = value[i];
        if (c == '\\') {
            if (++i == value.size()) { ok = false; break; }
            c = value[i];
            if (c == 's') c = ' ';
            else if (c == 'n') c = '\n';
            else if (c == 't') c = '\t';
            else if (c == 'r') c = '\r';
            else if (c != '\\') ok = false;
        }
        out += c;
    }
    return out;
}

vector<string> execWords(string value, bool unit, bool& ok) {
    if (!unit) value = desktopUnescape(value, ok);
    vector<string> words;
    string word;
    char quote = 0;
    bool started = false;
    for (size_t i = 0; i < value.size(); ++i) {
        char c = value[i];
        if (c == '\\') {
            if (++i == value.size()) { ok = false; break; }
            word += value[i]; started = true;
        } else if (c == '"' || (unit && c == '\'')) {
            if (!quote) quote = c;
            else if (quote == c) quote = 0;
            else word += c;
            started = true;
        } else if (c == '%' || (unit && c == '$')) {
            if (i + 1 == value.size() || value[i + 1] != c) { ok = false; break; }
            ++i; word += c; started = true;
        } else if (!quote && (c == ' ' || c == '\t')) {
            if (started) { words.push_back(word); word.clear(); started = false; }
        } else { word += c; started = true; }
    }
    if (quote) ok = false;
    if (started) words.push_back(word);
    return words;
}

// One word of a line of an entry, and where each of its characters is in the
// line as written.
struct RawWord {
    string text;
    vector<size_t> at;
    size_t begin = 0, end = 0;
};

// Split like execWords, and never fail: false when a quote is left open.
bool rawWords(const string& line, bool unit, vector<RawWord>& words) {
    // A desktop entry escapes the whole value once more (see execQuote).
    string value;
    vector<size_t> at;
    for (size_t i = 0; i < line.size(); ++i) {
        at.push_back(i);
        if (!unit && line[i] == '\\' && i + 1 < line.size()) ++i;
        value += line[i];
    }
    at.push_back(line.size());
    RawWord word;
    char quote = 0;
    bool started = false;
    for (size_t i = 0; i < value.size(); ++i) {
        char c = value[i];
        if (!quote && (c == ' ' || c == '\t')) {
            if (started) { word.end = at[i]; words.push_back(word); word = {}; started = false; }
            continue;
        }
        if (!started) { started = true; word.begin = at[i]; }
        size_t from = at[i];
        if (c == '\\' && i + 1 < value.size()) c = value[++i];
        else if (c == '"' || (unit && c == '\'')) {
            if (!quote) { quote = c; continue; }
            if (quote == c) { quote = 0; continue; }
        }
        word.text += c;
        word.at.push_back(from);
    }
    if (started) { word.end = line.size(); words.push_back(word); }
    return !quote;
}

const char* const kHidden = "***";

// `value` with `mark` in place of each word from that character on (npos: all of it stays).
string cutWords(const string& value, const vector<RawWord>& raw, const vector<size_t>& from, const string& mark) {
    string out;
    size_t done = 0;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (from[i] == string::npos || (from[i] && from[i] >= raw[i].at.size())) continue;
        const size_t cut = from[i] ? raw[i].at[from[i]] : raw[i].begin;
        out += value.substr(done, cut - done) + mark;
        // A quote opened before the cut is closed after it.
        const char last = value[raw[i].end - 1];
        if (from[i] && (last == '"' || last == '\'') &&
            (value[raw[i].begin] == last || value[cut - 1] == last)) out += last;
        done = raw[i].end;
    }
    return out + value.substr(done);
}

// From which character on each word is not shown (npos: all of it is). The values
// of --token and --pair, also inside a word (sh -c "..."), and ANCHORBOLT_TOKEN.
vector<size_t> secretFrom(const vector<string>& words) {
    vector<size_t> out(words.size(), string::npos);
    for (size_t i = 0; i < words.size(); ++i) {
        const string& w = words[i];
        if (i && (words[i - 1] == "--token" || words[i - 1] == "--pair")) { out[i] = 0; continue; }
        for (const string name : {"--token", "--pair", "ANCHORBOLT_TOKEN="}) {
            for (size_t p = w.find(name); p != string::npos; p = w.find(name, p + 1)) {
                size_t after = p + name.size();
                if (name.back() == '=') { out[i] = min(out[i], after); break; }
                if (after == w.size() || w[after] == '-' || isalnum((unsigned char)w[after])) continue;
                out[i] = min(out[i], after + 1);   // the '=' or the blank stays
                break;
            }
        }
    }
    return out;
}

#ifdef __linux__

struct Target {
    fs::path path;     // absolute, as given to -p
    fs::path workDir;  // where start runs (older versions read only the anchorbolt.json here)
    string base;       // "anchorbolt-<name>-<hash>": file name of the entry
};

bool resolveTarget(const string& input, Target& t, string& err) {
    error_code ec;
    fs::path p = input.empty() ? fs::current_path(ec) : fs::path(input);
    p = fs::absolute(p, ec).lexically_normal();
    if (!p.has_filename()) p = p.parent_path();   // "/apps/x/" -> "/apps/x"
    for (char c : p.string()) {
        // A line break would end the value inside the unit / desktop file.
        if ((unsigned char)c < 0x20) { err = "the path contains a control character"; return false; }
    }
    t.path = p;
    t.workDir = fs::is_directory(p, ec) ? p : p.parent_path();
    string name = p.filename().string();
    for (char& c : name)
        if (!(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') &&
            !(c >= '0' && c <= '9') && c != '-' && c != '_' && c != '.') c = '-';
    if (name.empty()) name = "app";
    // FNV-1a of the full path: two apps with the same folder name get
    // separate entries, and the name is stable across builds.
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : p.string()) { h ^= c; h *= 1099511628211ull; }
    char hex[9];
    snprintf(hex, sizeof(hex), "%08llx", (unsigned long long)(h & 0xffffffffull));
    t.base = "anchorbolt-" + name + "-" + hex;
    return true;
}

fs::path configHome() {
    if (const char* x = getenv("XDG_CONFIG_HOME"); x && *x) return x;
    const char* home = getenv("HOME");
    return fs::path(home ? home : ".") / ".config";
}

fs::path unitDir() { return configHome() / "systemd" / "user"; }
fs::path desktopDir() { return configHome() / "autostart"; }
fs::path unitFile(const Target& t) { return unitDir() / (t.base + ".service"); }
fs::path desktopFile(const Target& t) { return desktopDir() / (t.base + ".desktop"); }
string unitName(const Target& t) { return t.base + ".service"; }

bool systemdUserAvailable() {
    return haveTool("systemctl") && runQuiet("systemctl --user show-environment");
}

enum class Method { triggeredUnit, directEntry };

Method methodForOS() {
    if (!haveTool("systemctl")) return Method::directEntry;
    if (systemdUserAvailable()) return Method::triggeredUnit;
    string out;
    runCapture("systemctl is-system-running", out);
    for (const string state : {"initializing", "starting", "running", "degraded", "maintenance", "stopping"})
        if (trimWs(out) == state) return Method::triggeredUnit;
    return Method::directEntry;
}

fs::path selfPath() {
    error_code ec;
    fs::path p = fs::read_symlink("/proc/self/exe", ec);
    return ec ? fs::path() : p;
}

// systemd: double-quoted word; '%' starts a specifier and '$' a variable.
string unitQuote(const string& s) {
    string out = "\"";
    for (char c : s) {
        if (c == '\\' || c == '"') { out += '\\'; out += c; }
        else if (c == '%') out += "%%";
        else if (c == '$') out += "$$";
        else out += c;
    }
    return out + "\"";
}

string unitPlain(const string& s) {
    string out;
    for (char c : s) out += (c == '%') ? string("%%") : string(1, c);
    return out;
}

// Desktop Entry Exec: each argument double-quoted with " ` $ \ escaped, then
// the value as a whole is a string, where '\' is escaped once more; '%' is a
// field code.
string execQuote(const string& s) {
    string q = "\"";
    for (char c : s) {
        if (c == '"' || c == '`' || c == '$' || c == '\\') q += '\\';
        q += c;
    }
    q += "\"";
    string out;
    for (char c : q) {
        if (c == '\\') out += "\\\\";
        else if (c == '%') out += "%%";
        else out += c;
    }
    return out;
}

string desktopString(const string& s) {
    string out;
    for (char c : s) out += (c == '\\') ? string("\\\\") : string(1, c);
    return out;
}

// The systemd version (systemctl --version: "systemd 255 (255.4-1ubuntu8)"),
// 0 when unknown.
int systemdVersion() {
    string out;
    if (!runCapture("systemctl --version", out)) return 0;
    istringstream in(out);
    string word;
    int v = 0;
    if (in >> word && word == "systemd") in >> v;
    return v;
}

// Restart policy after a failed start (no app binary, a busy port, a server
// that cannot be reached, ...). It never gives up, so the machine recovers by
// itself once the cause is gone, but it backs off instead of retrying every
// few seconds all day. RestartSteps= / RestartMaxDelaySec= exist from systemd
// 254 on; an older one gets a fixed, longer delay instead.
constexpr int kRestartFirstSec = 5, kRestartMaxSec = 300, kRestartSteps = 6, kRestartFixedSec = 30;
constexpr int kRestartStepsMinSystemd = 254;

bool restartBackoff() { return systemdVersion() >= kRestartStepsMinSystemd; }

string unitContent(const Target& t, const fs::path& self, bool backoff) {
    // The target orders the unit and stops it at logout on desktops that reach it.
    ostringstream o;
    o << "# Written by 'anchorbolt setup-autostart', which also removes it.\n"
         "[Unit]\n"
         "Description=AnchorBolt supervising " << unitPlain(t.path.filename().string()) << "\n"
         "X-AnchorBolt-App=" << t.path.string() << "\n"
         "# The desktop entry of the same name starts this unit at login.\n"
         "After=graphical-session.target\n"
         "PartOf=graphical-session.target\n"
         "\n"
         "[Service]\n"
         "Type=simple\n"
         "WorkingDirectory=" << unitPlain(t.workDir.string()) << "\n";
    // The PATH of the shell that registered it: remote updates run git and
    // trusscli (often in ~/.local/bin, which the user manager may not have).
    if (const char* path = getenv("PATH"); path && *path)
        o << "Environment=" << unitQuote(string("PATH=") + path) << "\n";
    o << "ExecStart=" << unitQuote(self.string()) << " start -p " << unitQuote(t.path.string()) << "\n"
         "Restart=on-failure\n";
    if (backoff) {
        o << "# After a failed start: wait " << kRestartFirstSec << " s, growing to " << kRestartMaxSec
          << " s over " << kRestartSteps << " restarts,\n"
             "# then every " << kRestartMaxSec << " s; never gives up. The count starts over at each login.\n"
             "RestartSec=" << kRestartFirstSec << "\n"
             "RestartSteps=" << kRestartSteps << "\n"
             "RestartMaxDelaySec=" << kRestartMaxSec << "\n";
    } else {
        o << "# After a failed start: wait " << kRestartFixedSec << " s; never gives up.\n"
             "RestartSec=" << kRestartFixedSec << "\n";
    }
    o << "# Another anchorbolt start already supervises this app: nothing to retry.\n"
         "RestartPreventExitStatus=" << kStartExitAlreadyRunning << "\n";
    return o.str();
}

string desktopContent(const Target& t, const fs::path& self) {
    ostringstream o;
    o << "# Written by 'anchorbolt setup-autostart', which also removes it.\n"
         "[Desktop Entry]\n"
         "Type=Application\n"
         "Name=AnchorBolt (" << desktopString(t.path.filename().string()) << ")\n"
         "Exec=" << execQuote(self.string()) << " start -p " << execQuote(t.path.string()) << "\n"
         "Path=" << desktopString(t.workDir.string()) << "\n"
         "Terminal=false\n"
         "NoDisplay=true\n"
         "X-GNOME-Autostart-enabled=true\n"
         "X-AnchorBolt-App=" << t.path.string() << "\n";
    return o.str();
}

string triggerCommand(const string& base) {
    // Import the display even when the desktop does not hand it to the user manager.
    // Restart gives a start left over from an earlier login the new display too.
    return "sh -c \"systemctl --user import-environment DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_CURRENT_DESKTOP; "
           "exec systemctl --user restart " + base + ".service\"";
}

string triggerContent(const Target& t) {
    // With X-systemd-skip, desktops that start entries through systemd would skip
    // this entry, which is the only thing that starts the unit.
    ostringstream o;
    o << "# Written by 'anchorbolt setup-autostart', which also removes it.\n"
         "[Desktop Entry]\n"
         "Type=Application\n"
         "Name=AnchorBolt (" << desktopString(t.path.filename().string()) << ")\n"
         "Exec=" << triggerCommand(t.base) << "\n"
         "Terminal=false\n"
         "NoDisplay=true\n"
         "X-GNOME-Autostart-enabled=true\n"
         "X-AnchorBolt-App=" << t.path.string() << "\n";
    return o.str();
}

string readAll(const fs::path& f) {
    ifstream in(f, ios::binary);
    ostringstream s;
    s << in.rdbuf();
    return s.str();
}

string appOf(const fs::path& entry) {
    ifstream in(entry);
    string line;
    while (getline(in, line))
        if (line.rfind("X-AnchorBolt-App=", 0) == 0) return line.substr(17);
    return "";
}

bool ours(const fs::path& entry) {
    ifstream in(entry);
    string line;
    while (getline(in, line))
        if (line.rfind("X-AnchorBolt-App=", 0) == 0) return true;
    return false;
}

// A link that leads nowhere, at the name of our entry.
bool deadLink(const fs::path& entry) {
    error_code ec;
    return fs::is_symlink(fs::symlink_status(entry, ec)) && fs::status(entry, ec).type() == fs::file_type::not_found;
}

// What can be replaced and removed.
bool entryThere(const fs::path& entry) { return ours(entry) || deadLink(entry); }

// "a link to <target>" ("" for a file that is not a link).
string linkNote(const fs::path& entry) {
    error_code ec;
    const fs::path to = fs::read_symlink(entry, ec);
    if (ec) return "";
    return "a link to " + to.string() + (deadLink(entry) ? ", which is not there" : "");
}

// Drop-in files that systemd adds to a unit of this name, whoever wrote it.
bool dropInsFor(const fs::path& unit) {
    error_code ec;
    for (fs::directory_iterator it(unit.string() + ".d", ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".conf") return true;
    return false;
}

// What `start` will find at login (a paired identity, or local-only), and
// how to run it by hand this first time.
string identityServer(const fs::path& runPath) {
    ifstream in(startIdentityFile(runPath));
    Json j = jsafe::parse(in);
    return j.is_object() ? j.value("server", "") : "";
}

void printIdentityNote(const fs::path& runPath, const Target& t) {
    fs::path idFile = startIdentityFile(runPath);
    string server = identityServer(runPath);
    string cd = "  cd " + quoteArg(t.workDir.string()) + " && anchorbolt start";
    if (!server.empty()) {
        cout << "At login it connects to " << server << " with the identity saved in\n  "
             << idFile.string() << "\n"
             << "If the app is not running now, start it by hand this time:\n" << cd << "\n";
    } else {
        cout << "No paired identity for this app yet, so at login it would run local-only.\n"
                "Pair and start it by hand this time:\n" << cd << " --server <url> --pair <code>\n";
    }
}

// What will be written, worked out before anything is, so it can be shown
// before the question.
struct PlanFile {
    fs::path path;
    string content;
    bool isUnit = false;
    bool keep = false;
};

struct Plan {
    Method method = Method::directEntry;
    vector<PlanFile> files;
    vector<fs::path> removes;
    fs::path runPath, self;
};

bool makePlan(const Target& t, Method method, Plan& p) {
    vector<string> tried;
    p.runPath = startResolveApp(t.path, tried);
    if (p.runPath.empty()) {
        cerr << "anchorbolt setup-autostart: no app found. Looked for:" << endl;
        for (auto& s : tried) cerr << "  " << s << endl;
        cerr << "Build it first, or point -p at a binary or a TrussC project directory." << endl;
        return false;
    }
    p.self = selfPath();
    if (p.self.empty()) { cerr << "anchorbolt setup-autostart: cannot tell where this anchorbolt binary is" << endl; return false; }
    p.method = method;
    p.files = {{desktopFile(t), method == Method::triggeredUnit ? triggerContent(t) : desktopContent(t, p.self), false}};
    p.removes.clear();
    if (method == Method::triggeredUnit)
        p.files.push_back({unitFile(t), unitContent(t, p.self, restartBackoff()), true});
    else if (entryThere(unitFile(t)))
        p.removes.push_back(unitFile(t));
    return true;
}

string lineOf(const string& content, const string& prefix) {
    istringstream in(content);
    string l;
    while (getline(in, l))
        if (l.rfind(prefix, 0) == 0) return l;
    return "";
}

string restartPlanLines() {
    ostringstream o;
    int v = systemdVersion();
    if (v >= kRestartStepsMinSystemd) {
        o << "           Restart=on-failure, RestartSec=" << kRestartFirstSec << ", RestartSteps=" << kRestartSteps
          << ", RestartMaxDelaySec=" << kRestartMaxSec << ":\n"
          << "           if anchorbolt exits with an error (e.g. the app binary is missing), it\n"
          << "           is started again after " << kRestartFirstSec << " s, the wait growing to "
          << kRestartMaxSec << " s over " << kRestartSteps << " restarts,\n"
          << "           then every " << kRestartMaxSec << " s, without giving up; the count starts over at each login\n";
    } else {
        o << "           Restart=on-failure, RestartSec=" << kRestartFixedSec << ": if anchorbolt exits with an error\n"
          << "           it is started again every " << kRestartFixedSec << " s, without giving up (systemd "
          << (v ? to_string(v) : string("version unknown")) << "; RestartSteps= needs " << kRestartStepsMinSystemd << "+)\n";
    }
    return o.str();
}

// The config the entry leads to, and whether this user is logged in at power-on.
void printPlanSettings(const Target& t, const Plan& p) {
    const fs::path config = startimpl::findConfig(t.path).file;
    cout << "  settings come from " << config.string()
         << " only; options given to start on the command line are not part of the entry.\n";
    startimpl::printRefusalPlan(cout, p.runPath, config);
    string user;
    int autologin = kioskAutologinState(user);
    if (autologin == 1)
        cout << "  Automatic login is on for " << user << " (/etc/gdm3/custom.conf), so it also\n"
                "  starts at power-on.\n" << flush;
    else if (autologin == 0)
        cout << "  From power-on to running also needs automatic login for " << user << ", which is\n"
                "  off now (/etc/gdm3/custom.conf; 'anchorbolt " << kKioskCommand << "' offers it as a separate question).\n" << flush;
    else
        cout << "  From power-on to running also needs automatic login for this user, set in\n"
                "  the display manager (no /etc/gdm3/custom.conf here).\n" << flush;
}

void printMethod(const Plan& p) {
    if (p.method == Method::triggeredUnit)
        cout << "At login the desktop runs the first file, which starts the unit in the second.\n"
             << "systemd starts it again after an error:\n" << restartPlanLines();
    else cout << "This Linux runs no systemd, so the desktop runs start directly at login. "
                 "If it ends with an error, nothing starts it again.\n";
}

void printPlan(const Target& t, const Plan& p) {
    cout << "Autostart for " << t.path.string() << ":\n";
    printMethod(p);
    for (const auto& f : p.files) {
        cout << "  writes   " << f.path.string() << "  ("
             << (f.isUnit ? "systemd user unit: runs start" : p.method == Method::triggeredUnit
                 ? "desktop entry: starts the unit at login" : "desktop entry: runs start at login") << ")\n";
        for (const string key : {"Exec=", "ExecStart=", "WorkingDirectory=", "Path="})
            if (string line = lineOf(f.content, key); !line.empty()) cout << "           " << line << "\n";
        if (string link = linkNote(f.path); !link.empty()) cout << "  replaces " << link << "\n";
        if (f.isUnit && dropInsFor(f.path))
            cout << "  leaves   " << f.path.string() << ".d  (its drop-in files still apply)\n";
    }
    for (const auto& file : p.removes)
        cout << "  removes  " << file.string() << "  (" << linkNote(file) << ")\n";
    cout << "  starts   at the next desktop login. Nothing is started now.\n";
    printPlanSettings(t, p);
}

// --- state -------------------------------------------------------------------

const char* const kDropIns = "it has drop-in files";

struct Entry {
    bool systemd = false;
    bool dead = false;   // a link that leads nowhere: nothing to read
    string link;
    AutostartEntry read;
    string content, command, dir;
};

// The entries of this app that this command wrote: one, or both after an
// older version or a hand edit.
vector<Entry> ownEntries(const Target& t) {
    vector<Entry> out;
    for (bool systemd : {false, true}) {
        const fs::path file = systemd ? unitFile(t) : desktopFile(t);
        if (!entryThere(file)) continue;
        Entry e;
        e.systemd = systemd;
        e.dead = deadLink(file);
        e.link = linkNote(file);
        if (e.dead) { e.read.file = file; out.push_back(std::move(e)); continue; }
        e.read = readAutostartEntry(file, systemd);
        e.content = readAll(file);
        const string exec = systemd ? "ExecStart=" : "Exec=", dir = systemd ? "WorkingDirectory=" : "Path=";
        if (string l = lineOf(e.content, exec); !l.empty()) e.command = l.substr(exec.size());
        if (string l = lineOf(e.content, dir); !l.empty()) e.dir = l.substr(dir.size());
        out.push_back(std::move(e));
    }
    return out;
}

const Entry* entryOf(const vector<Entry>& entries, bool systemd) {
    for (const auto& e : entries) if (e.systemd == systemd) return &e;
    return nullptr;
}

// A file with the name of our entry but without our line.
bool taken(const fs::path& file) {
    error_code ec;
    return fs::exists(fs::symlink_status(file, ec)) && !entryThere(file);
}

string systemctlWord(const string& verb, const string& unit) {
    string out;
    runCapture("systemctl --user " + verb + " " + quoteArg(unit), out);
    return trimWs(out);
}

struct Session {
    bool systemd = false;   // systemctl --user answers
    bool target = false;    // graphical-session.target is active
    bool desktop = false;   // this terminal is in a desktop session
};

Session currentSession() {
    Session s;
    s.systemd = systemdUserAvailable();
    s.target = s.systemd && systemctlWord("is-active", "graphical-session.target") == "active";
    auto set = [](const char* name) { const char* v = getenv(name); return v && *v; };
    s.desktop = (set("WAYLAND_DISPLAY") || set("DISPLAY")) && !set("SSH_CONNECTION");
    return s;
}

struct Registration {
    AutostartState state = AutostartState::none;
    bool oldUnit = false, oldDesktop = false;
    vector<fs::path> blocked;
};

Registration registration(const Target& t, Method method, const vector<Entry>& entries) {
    Registration r;
    if (taken(desktopFile(t))) r.blocked.push_back(desktopFile(t));
    if (method == Method::triggeredUnit && taken(unitFile(t))) r.blocked.push_back(unitFile(t));
    const Entry* unit = entryOf(entries, true), *desktop = entryOf(entries, false);
    const bool u = unit && !unit->dead, d = desktop && !desktop->dead;
    r.oldUnit = u && unit->content.find("[Install]") != string::npos &&
                unit->content.find("WantedBy=graphical-session.target") != string::npos && !(d && desktop->read.trigger);
    r.oldDesktop = d && !desktop->read.trigger && method == Method::triggeredUnit;
    if ((u && desktop && desktop->dead) || (d && unit && unit->dead)) r.state = AutostartState::half;
    else if (u && d && desktop->read.trigger) r.state = AutostartState::registered;
    else if (r.oldUnit || r.oldDesktop) r.state = AutostartState::old;
    else if (method == Method::directEntry && d && !desktop->read.trigger) r.state = AutostartState::registered;
    else if (u || d) r.state = AutostartState::half;
    return r;
}

string halfReason(const Registration& r, const vector<Entry>& entries) {
    const Entry* desktop = entryOf(entries, false);
    if (r.oldUnit) return "the desktop link leads nowhere; the unit still relies on graphical-session.target";
    if (desktop && !desktop->dead && !desktop->read.trigger)
        return "the unit link leads nowhere; the desktop entry still runs start directly";
    return desktop && !desktop->dead ? "without the unit the desktop entry has nothing to start"
                                    : "without the desktop entry nothing starts the unit at login";
}

string oldDescription(const Registration& r) {
    string text;
    if (r.oldUnit) text = "a systemd user unit that graphical-session.target starts";
    if (r.oldUnit && r.oldDesktop) text += "; also ";
    if (r.oldDesktop) text += "a desktop entry that runs start directly";
    return text;
}

bool unitEnabled(const Target& t, bool available) {
    if (available) {
        const string word = systemctlWord("is-enabled", unitName(t));
        return word == "enabled" || word == "enabled-runtime";
    }
    error_code ec;
    return fs::is_symlink(fs::symlink_status(unitDir() / "graphical-session.target.wants" / unitName(t), ec));
}

// The lines that count: no comments, no blank lines. In a unit a line that ends
// with a backslash goes on in the next one.
vector<pair<string, string>> settingsIn(const string& content, bool unit) {
    vector<pair<string, string>> out;
    istringstream in(content);
    string l, joined;
    while (getline(in, l)) {
        l = trimWs(l);
        if (l.empty() || l[0] == '#' || l[0] == ';') continue;
        if (unit && l.back() == '\\') { joined += l.substr(0, l.size() - 1) + " "; continue; }
        l = joined + l;
        joined.clear();
        size_t eq = l[0] == '[' ? string::npos : l.find('=');
        if (eq == string::npos) out.push_back({l, ""});
        else out.push_back({l.substr(0, eq), l.substr(eq + 1)});
    }
    if (!joined.empty()) out.push_back({trimWs(joined), ""});
    return out;
}

// For the state only: PATH= is there, its value is not compared. It is the one of the
// shell that registered the entry, so it differs in an SSH login without any edit.
vector<pair<string, string>> settingsButPath(const string& content, bool unit) {
    auto out = settingsIn(content, unit);
    if (!unit) return out;
    for (auto& [key, value] : out) {
        vector<RawWord> raw;
        if (trimWs(key) != "Environment" || !rawWords(value, unit, raw)) continue;
        vector<size_t> from;
        for (const auto& w : raw) from.push_back(w.text.rfind("PATH=", 0) == 0 ? 5 : string::npos);
        value = cutWords(value, raw, from, "...");
    }
    return out;
}

void printDifferences(const vector<pair<string, string>>& a, const vector<pair<string, string>>& b, bool unit) {
    auto values = [](const vector<pair<string, string>>& from, const string& key) {
        vector<string> out;
        for (const auto& [k, v] : from) if (k == key) out.push_back(v);
        return out;
    };
    vector<string> seen;
    bool any = false;
    for (const auto* from : {&a, &b}) {
        for (const auto& [key, unused] : *from) {
            if (find(seen.begin(), seen.end(), key) != seen.end()) continue;
            seen.push_back(key);
            auto before = values(a, key), after = values(b, key);
            if (before == after) continue;
            any = true;
            cout << "  " << autostartShown("", key, unit) << "\n";
            auto print = [&](const char* label, const vector<string>& list) {
                if (list.empty()) cout << "    " << label << "  (not there)\n";
                for (const auto& v : list) cout << "    " << label << "  " << autostartShown(key, v, unit) << "\n";
            };
            print("now", before);
            print("new", after);
        }
    }
    if (!any) cout << "  the order of the lines\n";
}

void printConfigLine(const Entry& e) {
    bool ok = true;
    const auto words = execWords(e.command, e.systemd, ok);
    if (find(words.begin(), words.end(), "--config") != words.end()) {
        cout << "  config       the one named by --config in the command\n";
        return;
    }
    const auto choice = startimpl::findConfig(e.read.app);
    cout << "  config       " << choice.file.string() << "  ("
         << (choice.found ? "found" : choice.error.empty() ? "not there" : choice.error) << ")\n";
}

string unitPath(const string& content) {
    string path = "not set in the unit";
    for (const auto& [key, value] : settingsIn(content, true)) {
        if (key != "Environment") continue;
        bool ok = true;
        auto words = execWords(value, true, ok);
        if (value.empty()) path = "not set in the unit";
        if (ok) for (const auto& word : words)
            if (word.rfind("PATH=", 0) == 0) path = word.substr(5);
    }
    return path;
}

void printNotOurs(const fs::path& file) {
    cout << "  not ours     " << file.string() << "\n";
    if (string link = linkNote(file); !link.empty()) cout << "               " << link << "\n";
    cout << "               has no X-AnchorBolt-App= line, so it is left alone\n";
}

void printState(const Target& t, const vector<Entry>& entries, const Session& session,
                const fs::path& runPath, const vector<string>& tried) {
    const Method method = methodForOS();
    const auto r = registration(t, method, entries);
    const Entry* unit = entryOf(entries, true), *desktop = entryOf(entries, false);
    const bool pair = unit && !unit->dead && desktop && !desktop->dead && desktop->read.trigger;
    cout << "App: " << t.path.string() << "\n";
    if (r.state == AutostartState::none)
        cout << "  registered   no  (only entries written by this command are looked at)\n"
             << "  looked for   " << desktopFile(t).string() << "\n"
             << "               " << unitFile(t).string() << "\n";
    else if (r.state == AutostartState::registered)
        cout << "  registered   yes: " << (pair ? "at login a desktop entry starts a systemd user unit, which runs start"
                                              : "this Linux runs no systemd, so the desktop runs start directly at login; if it ends with an error, nothing starts it again") << "\n";
    else if (r.state == AutostartState::half)
        cout << "  registered   half: " << halfReason(r, entries) << "\n";
    else {
        cout << "  registered   the old way: " << oldDescription(r) << "\n";
        if (r.oldUnit) {
            string atLogin = "cannot be told from this terminal";
            if (session.systemd && !unitEnabled(t, true)) atLogin = "not enabled: nothing starts it";
            else if (session.target) atLogin = "starts on this desktop";
            else if (session.desktop && session.systemd) atLogin = "would not start on this desktop: graphical-session.target is not active";
            cout << "  at login     " << atLogin << "\n";
        }
        if (r.oldDesktop)
            cout << "  at login     the desktop starts it, and nothing starts it again after an error\n";
        cout << "  replace it   anchorbolt setup-autostart -p " << quoteArg(t.path.string()) << "\n";
    }
    if (r.state == AutostartState::half) {
        for (const auto& file : {desktopFile(t), unitFile(t)}) {
            error_code ec;
            if (!fs::exists(fs::symlink_status(file, ec))) cout << "  missing      " << file.string() << "\n";
        }
    }
    for (const auto& e : entries) {
        cout << (e.systemd ? "  unit         " : "  entry        ") << e.read.file.string() << "\n";
        if (!e.link.empty()) cout << "               " << e.link << "\n";
        if (e.dead) continue;
        if (!e.read.changed.empty()) cout << "               changed by hand (" << e.read.changed << ")\n";
        if (e.read.trigger) {
            if (!unit || unit->dead) printConfigLine(e);
            continue;
        }
        cout << "  command      " << autostartShown("", e.command, e.systemd) << "\n"
             << "  directory    " << e.dir << "\n";
        if (e.systemd) cout << "  PATH         " << unitPath(e.content) << "\n";
        printConfigLine(e);
        if (!e.systemd) continue;
        if (!session.systemd) cout << "  state        not known: systemctl --user does not answer\n";
        else {
            const string enabled = systemctlWord("is-enabled", unitName(t)), active = systemctlWord("is-active", unitName(t));
            cout << "  state        " << (active == "active" ? "running now" : "not running (" + active + ")") << "\n";
            cout << "               systemctl --user is-enabled says \"" << enabled << "\"";
            if (pair) cout << (unitEnabled(t, true) ? ": it is also started by graphical-session.target"
                                                  : ": the desktop entry starts it, not a target");
            cout << "\n";
            if (active == "active") cout << "  stop         systemctl --user stop " << unitName(t) << "\n";
        }
        cout << "  logs         journalctl --user -u " << unitName(t) << "\n";
    }
    for (const auto& file : {desktopFile(t), unitFile(t)})
        if (taken(file)) printNotOurs(file);
    if (runPath.empty()) {
        cout << "  no app found here now. Looked for:\n";
        for (const auto& path : tried) cout << "    " << path << "\n";
        cout << "  Build it first, or point -p at a binary or a TrussC project directory.\n";
        return;
    }
    if (!entries.empty()) startimpl::printRefusalPlan(cout, runPath, startimpl::findConfig(t.path).file);
    if (r.state == AutostartState::old) return;
    Plan p;
    if (entries.empty() || !makePlan(t, method, p)) return;
    for (const auto& f : p.files) {
        const Entry* e = entryOf(entries, f.isUnit);
        if (!e || e->dead || (f.isUnit ? r.oldUnit : r.oldDesktop)) continue;
        const auto now = settingsButPath(e->content, f.isUnit), next = settingsButPath(f.content, f.isUnit);
        if (now == next) continue;
        cout << "This entry differs from what would be written now (" << f.path.filename().string() << "):\n";
        printDifferences(now, next, f.isUnit);
    }
}

int doStatus(const Target& t) {
    vector<string> tried;
    const fs::path runPath = startResolveApp(t.path, tried);
    printState(t, ownEntries(t), currentSession(), runPath, tried);
    cout << flush;
    return 0;
}

// --- register / remove ---------------------------------------------------------

bool systemctlChange(const string& args) {
    string out;
    if (runCapture("systemctl --user " + args, out)) return true;
    cerr << "anchorbolt setup-autostart: systemctl --user " << args << " failed:\n" << out << flush;
    return false;
}

struct Snapshot {
    fs::path path;
    fs::file_type type = fs::file_type::not_found;
    string value;
};

bool snapshot(const fs::path& path, Snapshot& s) {
    s.path = path;
    error_code ec;
    s.type = fs::symlink_status(path, ec).type();
    if (s.type == fs::file_type::not_found) return true;
    if (ec) return false;
    if (s.type == fs::file_type::symlink) {
        s.value = fs::read_symlink(path, ec).string();
        return !ec;
    }
    if (s.type != fs::file_type::regular) return false;
    ifstream in(path, ios::binary);
    if (!in) return false;
    ostringstream out;
    out << in.rdbuf();
    s.value = out.str();
    return !in.bad();
}

bool asBefore(const Snapshot& s) {
    Snapshot now;
    return snapshot(s.path, now) && now.type == s.type && now.value == s.value;
}

bool restore(const Snapshot& s) {
    if (asBefore(s)) return true;
    error_code ec;
    // Replacing the name never writes through a link to someone else's file.
    if (s.type == fs::file_type::regular) return fileutil::writeAtomic(s.path, s.value);
    fs::remove(s.path, ec);
    if (ec) return false;
    if (s.type == fs::file_type::symlink) fs::create_symlink(s.value, s.path, ec);
    return !ec && asBefore(s);
}

bool planAllowed(const Plan& p) {
    bool ok = true;
    for (const auto& f : p.files) {
        if (!taken(f.path)) continue;
        cerr << f.path.string() << " is not ours. It is left alone; move it away or rename it first.\n";
        ok = false;
    }
    if (!ok) cerr << "Nothing changed.\n";
    return ok;
}

void keepSettings(Plan& p, const vector<Entry>& entries) {
    for (auto& f : p.files) {
        const Entry* e = entryOf(entries, f.isUnit);
        f.keep = e && !e->dead && settingsIn(e->content, f.isUnit) == settingsIn(f.content, f.isUnit);
        if (f.keep) f.content = e->content;
    }
}

int writePlan(const Target& t, const Plan& p) {
    if (!planAllowed(p)) return 1;
    for (const auto& file : p.removes) {
        if (!taken(file)) continue;
        printNotOurs(file);
        cerr << "Nothing changed.\n";
        return 1;
    }
    vector<Snapshot> before;
    vector<fs::path> files;
    for (const auto& f : p.files) files.push_back(f.path);
    files.insert(files.end(), p.removes.begin(), p.removes.end());
    for (const auto& file : files) {
        Snapshot s;
        if (!snapshot(file, s)) {
            cerr << "Cannot save the previous state of " << file.string() << ". Nothing changed.\n";
            return 1;
        }
        before.push_back(s);
    }
    const bool available = systemdUserAvailable();
    const string enabledBefore = available ? systemctlWord("is-enabled", unitName(t)) : "";
    const bool enabled = available ? enabledBefore == "enabled" || enabledBefore == "enabled-runtime" : unitEnabled(t, false);
    const bool touchesUnit = any_of(p.files.begin(), p.files.end(), [](const auto& f) { return f.isUnit; }) || !p.removes.empty();
    const fs::path wants = unitDir() / "graphical-session.target.wants" / unitName(t);
    if (!available && enabled && touchesUnit) {
        Snapshot link;
        if (!snapshot(wants, link)) { cerr << "Cannot save " << wants.string() << ". Nothing changed.\n"; return 1; }
        before.push_back(link);
    }
    auto rollback = [&] {
        vector<bool> unchanged;
        for (const auto& s : before) {
            unchanged.push_back(asBefore(s));
            restore(s);
        }
        if (available && touchesUnit) {
            systemctlChange("daemon-reload");
            if (enabled && !unitEnabled(t, true))
                systemctlChange(string("enable ") + (enabledBefore == "enabled-runtime" ? "--runtime " : "") + quoteArg(unitName(t)));
        }
        for (size_t i = 0; i < before.size(); ++i) {
            const auto& s = before[i];
            cerr << s.path.string() << "\n  " << (!asBefore(s) ? "cannot be put back."
                 : unchanged[i] ? "is as it was." : s.type == fs::file_type::not_found
                 ? "is removed again." : "is put back as it was.") << "\n";
        }
        if (enabled && touchesUnit && !unitEnabled(t, available))
            cerr << "The unit was enabled before and is not enabled now. To enable it again:\n  systemctl --user enable "
                 << (enabledBefore == "enabled-runtime" ? "--runtime " : "") << unitName(t) << "\n";
        return 1;
    };
    error_code ec;
    if (enabled && touchesUnit) {
        if (available) {
            if (!systemctlChange("disable " + quoteArg(unitName(t)))) return rollback();
        } else {
            fs::remove(wants, ec);
            if (ec) { cerr << "Cannot remove " << wants.string() << ": " << ec.message() << "\n"; return rollback(); }
        }
    }
    for (const auto& f : p.files) {
        fs::create_directories(f.path.parent_path(), ec);
        bool ok = !ec;
        if (ok && f.keep) {
            // disable also removes a unit file that is itself a link.
            for (const auto& s : before) if (s.path == f.path) ok = restore(s);
        } else if (ok) ok = fileutil::writeAtomic(f.path, f.content);
        if (!ok) { cerr << "Cannot write " << f.path.string() << "\n"; return rollback(); }
    }
    for (const auto& file : p.removes) {
        fs::remove(file, ec);
        if (ec) { cerr << "Cannot remove " << file.string() << ": " << ec.message() << "\n"; return rollback(); }
    }
    if (touchesUnit && available) {
        if (!systemctlChange("daemon-reload")) return rollback();
        if (unitEnabled(t, true)) { cerr << "The unit is still enabled for a target.\n"; return rollback(); }
    } else if (touchesUnit) {
        cout << "systemctl --user could not be asked to reload; the unit is read at the next login.\n";
    }
    cout << "Registered.\n";
    printIdentityNote(p.runPath, t);
    cout << "A second 'anchorbolt start' for the same app refuses to run, so the\n"
            "login entry never doubles one you started by hand.\n"
         << "Change or remove it with: anchorbolt setup-autostart -p " << quoteArg(t.path.string()) << endl;
    return 0;
}

bool removeUnit(const Target& t, bool available) {
    if (!entryThere(unitFile(t))) return true;
    error_code ec;
    if (unitEnabled(t, available) || readAll(unitFile(t)).find("WantedBy=") != string::npos) {
        if (available) {
            if (!systemctlChange("disable " + quoteArg(unitName(t)))) return false;
        } else {
            const fs::path wants = unitDir() / "graphical-session.target.wants" / unitName(t);
            if (fs::is_symlink(fs::symlink_status(wants, ec))) {
                fs::remove(wants, ec);
                if (ec) return false;
            }
        }
    }
    fs::remove(unitFile(t), ec);
    return !ec;
}

// Options someone added to the command of an entry, which a new one does not have.
void printDropped(const Entry& e, const fs::path& config) {
    bool ok = true;
    auto words = execWords(e.command, e.systemd, ok);
    if (!ok || words.size() < 2 || words[1] != "start") return;
    const auto secret = secretFrom(words);
    for (size_t i = 0; i < words.size(); ++i)
        if (secret[i] < words[i].size()) words[i] = words[i].substr(0, secret[i]) + kHidden;
    startimpl::RefusalSettings refusals;
    string others;
    for (size_t i = 2; i < words.size(); ++i) {
        const string& w = words[i];
        auto flag = startimpl::startFlags().find(w);
        bool value = flag != startimpl::startFlags().end() && flag->second && i + 1 < words.size();
        if (w == "-p" || w == "--path") { if (value) ++i; continue; }
        if (string key = startimpl::refusalKeyOfFlag(w); !key.empty()) { refusals[key] = {true, false}; continue; }
        others += (others.empty() ? "" : " ") + w;
        if (value) others += " " + words[++i];
        if (w == "--") { while (++i < words.size()) others += " " + words[i]; }
    }
    string text;
    Json json;
    if (startimpl::readConfigFile(config, text).empty()) {
        auto parsed = startimpl::parseConfig(text);
        if (parsed.error.empty()) json = std::move(parsed.json);
    }
    for (const auto& option : startimpl::missingRefusalOptions(refusals, json))
        cout << "  drops     " << option.flag << "  (to keep it, write \"" << option.key << "\": true in\n"
             << "            " << config.string() << ")\n";
    if (!others.empty())
        cout << "  drops     " << others << "  (to keep them, use the keys of\n"
             << "            " << config.string() << "; 'anchorbolt start --generate-config' lists them)\n";
}

void printIndented(const string& content) {
    istringstream in(content);
    string l;
    while (getline(in, l)) cout << "              " << l << "\n";
}

int doRegister(const Target& t, const vector<Entry>& entries, const Session& session) {
    Plan p;
    if (!makePlan(t, methodForOS(), p) || !planAllowed(p)) return 1;
    keepSettings(p, entries);
    const bool enabled = unitEnabled(t, session.systemd) &&
        (entryOf(entries, true) || any_of(p.files.begin(), p.files.end(), [](const auto& f) { return f.isUnit; }));
    if (!enabled && p.removes.empty() && all_of(p.files.begin(), p.files.end(), [](const auto& f) { return f.keep; })) {
        cout << "Already registered; nothing to change." << endl;
        return 0;
    }
    cout << "\n";
    printMethod(p);
    bool losesChanges = false;
    const fs::path config = startimpl::findConfig(t.path).file;
    for (const auto& f : p.files) {
        const Entry* current = entryOf(entries, f.isUnit);
        cout << (f.keep ? "  keeps     " : current ? "  replaces  " : "  writes    ") << f.path.string()
             << (f.keep ? "  (as it is)" : !current ? "  (new file)" : "") << "\n";
        if (current && !current->link.empty())
            cout << "            " << current->link << (f.keep || current->dead ? "" : "; the link is replaced, that file stays") << "\n";
        printIndented(f.content);
        if (current && !f.keep && !current->dead) {
            cout << "  changes\n";
            printDifferences(settingsIn(current->content, f.isUnit), settingsIn(f.content, f.isUnit), f.isUnit);
            printDropped(*current, config);
            losesChanges |= !current->read.changed.empty() && current->read.changed != kDropIns;
        }
        if (f.isUnit && dropInsFor(f.path))
            cout << "  leaves    " << f.path.string() << ".d  (its drop-in files still apply)\n";
    }
    for (const auto& file : p.removes) {
        cout << "  removes   " << file.string() << "\n";
        if (string link = linkNote(file); !link.empty()) cout << "            " << link << "\n";
        for (const auto& e : entries) if (e.read.file == file) {
            printDropped(e, config);
            losesChanges |= !e.read.changed.empty() && e.read.changed != kDropIns;
        }
        if (dropInsFor(file)) cout << "  leaves    " << file.string() << ".d  (not written by this command)\n";
    }
    if (enabled) cout << "  disables  " << unitName(t) << " for graphical-session.target  (systemctl --user disable " << unitName(t) << ")\n";
    string server = identityServer(p.runPath);
    cout << "  server    " << (server.empty() ? "none yet: local-only until the app is paired"
                                              : server + "  (identity saved when it was paired)") << "\n";
    cout << "  starts    at the next desktop login. Nothing is started now.\n";
    if (session.systemd && entryOf(entries, true) && systemctlWord("is-active", unitName(t)) == "active")
        cout << "            The start that runs now from the unit keeps running. To stop it:\n"
                "              systemctl --user stop " << unitName(t) << "\n";
    printPlanSettings(t, p);
    string question = losesChanges ? "The changes made by hand are lost. Register it this way? [y/n] "
                                  : "Register it this way? [y/n] ";
    if (askChoice(question, "yn") != 'y') { cout << "Nothing changed." << endl; return 0; }
    return writePlan(t, p);
}

Plan existingPlan(const vector<Entry>& entries) {
    Plan p;
    for (const auto& e : entries) p.files.push_back({e.read.file, e.content, e.systemd});
    return p;
}

int doRemove(const Target& t, const Plan& p, const Session& session) {
    bool active = false;
    cout << "\n";
    for (const auto& f : p.files) {
        if (f.isUnit) {
            if (unitEnabled(t, session.systemd) || f.content.find("WantedBy=") != string::npos)
                cout << "  disables  " << unitName(t) << " for graphical-session.target  (systemctl --user disable " << unitName(t) << ")\n";
            active = session.systemd && systemctlWord("is-active", unitName(t)) == "active";
        }
        cout << "  deletes   " << f.path.string() << "\n";
        if (string link = linkNote(f.path); !link.empty())
            cout << "            " << link << (deadLink(f.path) ? "" : "; that file stays") << "\n";
        error_code ec;
        if (f.isUnit && fs::is_directory(f.path.string() + ".d", ec))
            cout << "  leaves    " << f.path.string() << ".d  (not written by this command)\n";
    }
    for (const auto& file : {desktopFile(t), unitFile(t)})
        if (taken(file)) printNotOurs(file);
    if (active)
        cout << "  The start it launched keeps running. To stop it:\n"
                "    systemctl --user stop " << unitName(t) << "\n";
    if (askChoice("Remove it? [y/n] ", "yn") != 'y') { cout << "Nothing changed." << endl; return 0; }
    int failed = 0;
    bool removedUnit = false;
    for (const auto& f : p.files) {
        if (taken(f.path)) { printNotOurs(f.path); ++failed; continue; }
        error_code ec;
        bool ok = f.isUnit ? removeUnit(t, session.systemd) : (fs::remove(f.path, ec), !ec);
        if (fs::exists(fs::symlink_status(f.path, ec))) {
            cerr << "anchorbolt setup-autostart: cannot remove " << f.path.string() << endl;
            ++failed;
        } else {
            removedUnit |= f.isUnit;
            if (!ok) ++failed;
        }
    }
    if (removedUnit && session.systemd && !systemctlChange("daemon-reload")) {
        cerr << (failed ? "The unit file is removed" : "The files are removed")
             << ", but systemd was not told. Run:\n  systemctl --user daemon-reload\n";
        return 1;
    }
    if (failed) return 1;
    cout << "Removed. This command has no entry for this app now." << endl;
    return 0;
}

void showFiles(const Plan& p) {
    cout << "\nAs written in the file: a token in it is not hidden here.\n";
    for (const auto& f : p.files) {
        vector<fs::path> files = {f.path};
        error_code ec;
        if (f.isUnit)
            for (auto& d : fs::directory_iterator(f.path.string() + ".d", ec))
                if (d.path().extension() == ".conf") files.push_back(d.path());
        for (const auto& file : files) {
            cout << "\n" << file.string() << "\n";
            if (string link = linkNote(file); !link.empty()) cout << "  " << link << "\n";
            printIndented(readAll(file));
        }
    }
    cout << "\n";
}

int doSetup(const Target& t) {
    const auto entries = ownEntries(t);
    const Session session = currentSession();
    vector<string> tried;
    const fs::path runPath = startResolveApp(t.path, tried);
    cout << "Sets up what starts when this user logs in. It does not start the app itself.\n";
    printState(t, entries, session, runPath, tried);
    cout << "\n";
    if (!stdinIsTty()) {
        cout << "Not asked (no terminal). Nothing was changed. To set it up, run this in a terminal:\n"
                "  anchorbolt setup-autostart -p " << quoteArg(t.path.string()) << "\n"
                "To register without questions while deploying: anchorbolt deploy <repo-url> --autostart" << endl;
        return 1;
    }
    if (entries.empty() && runPath.empty()) { cout << "Nothing to register. Nothing changed." << endl; return 1; }
    string question, choices;
    if (!runPath.empty()) {
        const auto r = registration(t, methodForOS(), entries);
        question = r.state == AutostartState::old ? "Register the new way [r] / "
                 : entries.empty() ? "Register [r] / " : "Register again [r] / ";
        choices = "r";
    }
    if (!entries.empty()) { question += "remove [d] / show the file(s) [s] / "; choices += "ds"; }
    cout << "Nothing is written or deleted before a last [y/n]; the files are shown before it.\n"
            "No default here: Enter asks again.\n";
    for (;;) {
        char c = askChoice(question + "quit [q] : ", choices + "q");
        if (c == 'r') return doRegister(t, entries, session);
        if (c == 'd') return doRemove(t, existingPlan(entries), session);
        if (c != 's') { cout << "Nothing changed." << endl; return 0; }
        showFiles(existingPlan(entries));
    }
}

#endif // __linux__

} // namespace

bool autostartSupported() {
#ifdef __linux__
    return true;
#else
    return false;
#endif
}

AutostartState autostartRegistration(const string& appPath, bool explain) {
#ifdef __linux__
    Target t;
    string err;
    if (!resolveTarget(appPath, t, err)) {
        cerr << "anchorbolt setup-autostart: " << err << endl;
        return AutostartState::blocked;
    }
    const auto entries = ownEntries(t);
    const auto r = registration(t, methodForOS(), entries);
    if (!r.blocked.empty()) {
        if (explain) {
            for (const auto& file : r.blocked) printNotOurs(file);
            cout << "Nothing registered; move the file away or rename it first.\n";
        }
        return AutostartState::blocked;
    }
    if (explain && r.state != AutostartState::none) {
        if (r.state == AutostartState::registered)
            cout << "\nAutostart is already registered for this app. To see it:\n  anchorbolt setup-autostart status -p "
                 << quoteArg(t.path.string()) << "\n";
        else cout << "\nAutostart is " << (r.state == AutostartState::half ? "half registered" : "registered the old way")
                  << ": " << (r.state == AutostartState::half ? halfReason(r, entries) : oldDescription(r))
                  << ". It is left as it is; this " << (r.state == AutostartState::half ? "completes" : "replaces")
                  << " it:\n  anchorbolt setup-autostart -p " << quoteArg(t.path.string()) << "\n";
    }
    return r.state;
#else
    (void)appPath; (void)explain;
    return AutostartState::none;
#endif
}

bool autostartPreview(const string& appPath) {
#ifdef __linux__
    Target t;
    Plan p;
    string err;
    if (!resolveTarget(appPath, t, err)) { cerr << "anchorbolt setup-autostart: " << err << endl; return false; }
    if (!makePlan(t, methodForOS(), p)) return false;
    if (autostartRegistration(appPath, true) != AutostartState::none || !planAllowed(p)) return false;
    printPlan(t, p);
    return true;
#else
    (void)appPath;
    return false;
#endif
}

int autostartRegister(const string& appPath, bool showPlan) {
#ifdef __linux__
    Target t;
    string err;
    if (!resolveTarget(appPath, t, err)) { cerr << "anchorbolt setup-autostart: " << err << endl; return 1; }
    const auto state = autostartRegistration(appPath, true);
    if (state != AutostartState::none) return state == AutostartState::blocked ? 1 : 0;
    Plan p;
    if (!makePlan(t, methodForOS(), p) || !planAllowed(p)) return 1;
    if (showPlan) printPlan(t, p);
    return writePlan(t, p);
#else
    (void)appPath;
    (void)showPlan;
    cerr << "anchorbolt setup-autostart: not supported on this OS yet" << endl;
    return 1;
#endif
}

string autostartShown(const string& key, const string& value, bool unit) {
    vector<RawWord> raw;
    if (!rawWords(value, unit, raw)) return string(kHidden) + " (a quote is not closed)";
    vector<string> words;
    for (const auto& w : raw) words.push_back(w.text);
    auto from = secretFrom(words);
    if (unit && trimWs(key) == "Environment")
        for (size_t i = 0; i < words.size(); ++i) {
            size_t eq = words[i].find('=');
            from[i] = eq == string::npos ? 0 : words[i].compare(0, eq, "PATH") == 0 ? string::npos : eq + 1;
        }
    return cutWords(value, raw, from, kHidden);
}

string autostartContent(const fs::path& app, const fs::path& program, bool unit) {
#ifdef __linux__
    Target t;
    string error;
    if (!resolveTarget(app.string(), t, error)) return "";
    return unit ? unitContent(t, program, false) : desktopContent(t, program);
#else
    (void)app; (void)program; (void)unit;
    return "";
#endif
}

string autostartTriggerContent(const fs::path& app) {
#ifdef __linux__
    Target t;
    string error;
    return resolveTarget(app.string(), t, error) ? triggerContent(t) : "";
#else
    (void)app;
    return "";
#endif
}

AutostartEntry readAutostartEntry(const fs::path& file, bool unit) {
    AutostartEntry entry;
    entry.file = file;
#ifdef __linux__
    entry.app = appOf(file);
    if (entry.app.empty()) return entry;
    Target target;
    string error;
    if (!resolveTarget(entry.app, target, error)) { entry.changed = "the app path differs"; return entry; }
    string exec, dir, line;
    bool otherExec = false;
    int execCount = 0, dirCount = 0;
    ifstream in(file);
    const string execKey = unit ? "ExecStart=" : "Exec=", dirKey = unit ? "WorkingDirectory=" : "Path=";
    while (getline(in, line)) {
        line = trimWs(line);
        if (line.rfind(execKey, 0) == 0) { exec = line.substr(execKey.size()); ++execCount; }
        else if (unit && line.rfind("Exec", 0) == 0) otherExec = true;
        if (line.rfind(dirKey, 0) == 0) { dir = line.substr(dirKey.size()); ++dirCount; }
    }
    bool ok = true;
    auto words = execWords(exec, unit, ok);
    entry.trigger = !unit && !words.empty() &&
        (fs::path(words[0]).filename() == "systemctl" ||
         (words.size() >= 3 && fs::path(words[0]).filename() == "sh" && words[1] == "-c" &&
          words[2].find("systemctl ") != string::npos));
    if (entry.trigger) {
        if (execCount != 1 || exec != triggerCommand(file.stem().string())) entry.changed = "the command line differs";
        else if (dirCount) entry.changed = "the working directory differs";
        return entry;
    }
    if (execCount != 1 || !ok || words.size() != 4 || words[0].empty() ||
        words[1] != "start" || words[2] != "-p" || words[3] != entry.app ||
        (unit && string("-@:+!").find(words[0][0]) != string::npos))
        entry.changed = "the command line differs";
    if (unit && (otherExec || execCount > 1)) entry.changed = "it runs other commands too";
    string decoded;
    if (unit) {
        for (size_t i = 0; i < dir.size(); ++i) {
            char c = dir[i];
            if (c == '%') {
                if (i + 1 == dir.size() || dir[++i] != '%') ok = false;
            }
            decoded += c;
        }
    } else decoded = desktopUnescape(dir, ok);
    if (entry.changed.empty() && (dirCount != 1 || !ok || decoded != target.workDir.string()))
        entry.changed = "the working directory differs";
    if (unit) {
        error_code ec;
        fs::directory_iterator it(file.string() + ".d", ec), end;
        while (!ec && it != end) {
            if (it->path().extension() == ".conf") { entry.changed = "it has drop-in files"; break; }
            it.increment(ec);
        }
    }
#else
    (void)unit;
#endif
    return entry;
}

vector<AutostartEntry> autostartEntries() {
    vector<AutostartEntry> out;
#ifdef __linux__
    error_code ec;
    for (const fs::path& dir : {unitDir(), desktopDir()}) {
        for (auto& e : fs::directory_iterator(dir, ec)) {
            if (e.path().filename().string().rfind("anchorbolt-", 0) != 0) continue;
            bool unit = dir == unitDir();
            if (e.path().extension() != (unit ? ".service" : ".desktop") || !e.is_regular_file(ec)) continue;
            auto entry = readAutostartEntry(e.path(), unit);
            if (entry.app.empty() || entry.trigger) continue;
            out.push_back(std::move(entry));
        }
    }
    sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.file < b.file; });
#endif
    return out;
}

vector<string> autostartApps() {
    vector<string> out;
    for (const auto& entry : autostartEntries()) out.push_back(entry.app);
    return out;
}

void autostartListForWhere(ostream& out) {
#ifdef __linux__
    out << "\nAutostart entries ('anchorbolt setup-autostart -p <dir>' removes one):\n";
    vector<pair<string, vector<fs::path>>> apps;
    error_code ec;
    for (const fs::path& dir : {desktopDir(), unitDir()}) {
        for (auto& e : fs::directory_iterator(dir, ec)) {
            const string name = e.path().filename().string();
            if (name.rfind("anchorbolt-", 0) != 0 || e.path().extension() != (dir == unitDir() ? ".service" : ".desktop")) continue;
            const string app = appOf(e.path());
            if (app.empty()) continue;
            auto found = find_if(apps.begin(), apps.end(), [&](const auto& item) { return item.first == app; });
            if (found == apps.end()) apps.push_back({app, {e.path()}});
            else found->second.push_back(e.path());
        }
    }
    for (const auto& [app, files] : apps) {
        out << "  app: " << app << "\n";
        for (const auto& file : files) out << "      " << file.string() << "\n";
    }
    if (apps.empty()) out << "  (none)\n";
#else
    (void)out;
#endif
}

int cmdSetupAutostart(const vector<string>& args) {
    string path;
    bool status = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const string& a = args[i];
        if (a == "-h" || a == "--help") { printAutostartHelp(); return 0; }
        else if (a == "-p" || a == "--path") {
            if (i + 1 >= args.size() || args[i + 1].empty()) { cerr << "anchorbolt setup-autostart: " << a << " needs a value" << endl; return 1; }
            path = args[++i];
        }
        else if (!a.empty() && a[0] == '-') { cerr << "anchorbolt setup-autostart: unknown option '" << a << "'" << endl; return 1; }
        else if (a == "status" && !status) status = true;
        else { cerr << "anchorbolt setup-autostart: unexpected argument '" << a << "'" << endl; return 1; }
    }
#ifdef __linux__
    Target t;
    string err;
    if (!resolveTarget(path, t, err)) { cerr << "anchorbolt setup-autostart: " << err << endl; return 1; }
    return status ? doStatus(t) : doSetup(t);
#else
    (void)status;
    cerr << "anchorbolt setup-autostart: not supported on this OS yet" << endl;
    return 1;
#endif
}

int cmdAutostartRenamed() {
    cerr << "anchorbolt: 'autostart' is now 'setup-autostart'. Nothing was done.\n"
            "  set up or remove   anchorbolt setup-autostart [-p <dir>]\n"
            "  show the state     anchorbolt setup-autostart status [-p <dir>]\n"
            "If this is in a login entry: it starts no app. The entry needs\n"
            "  anchorbolt start -p <dir>" << endl;
    return 1;
}
