// =============================================================================
// anchorbolt setup-autostart — start the supervisor for an app when the user
// logs in. It shows the state and asks; `setup-autostart status` only shows.
// `deploy --autostart` registers without questions.
//
// Linux: a systemd user unit tied to graphical-session.target. The app needs
// the desktop session (display, input, audio), and that target is reached
// only once the session is up and stops with it; the session hands its
// display variables to the user manager, so the unit sees the same display
// as an app started from the desktop. systemd also restarts anchorbolt
// itself if it ever exits with an error. Where no systemd user manager is
// reachable, or the desktop does not reach that target, an XDG autostart entry
// in ~/.config/autostart does it: the desktop starts it at login, without the
// restart. Neither needs root.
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
        "It starts no app itself. Every question says which file it is about and what\n"
        "changes; nothing is written before the last one, a [y/n] without a default.\n"
        "Only entries written by this command are looked at.\n"
        "Linux: a systemd user unit (restarts anchorbolt if it fails, waiting longer\n"
        "each time, up to 5 min) or an entry in ~/.config/autostart. No root needed.\n"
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
        if (!isalnum((unsigned char)c) && c != '-' && c != '_' && c != '.') c = '-';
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
    ostringstream o;
    o << "# Written by 'anchorbolt setup-autostart', which also removes it.\n"
         "[Unit]\n"
         "Description=AnchorBolt supervising " << unitPlain(t.path.filename().string()) << "\n"
         "X-AnchorBolt-App=" << t.path.string() << "\n"
         "# The app needs the desktop session: start with it, stop with it.\n"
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
         "RestartPreventExitStatus=" << kStartExitAlreadyRunning << "\n"
         "\n"
         "[Install]\n"
         "WantedBy=graphical-session.target\n";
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

bool ours(const fs::path& entry) { return !appOf(entry).empty(); }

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

void removeUnit(const Target& t) {
    error_code ec;
    if (!entryThere(unitFile(t))) return;
    if (haveTool("systemctl")) runQuiet("systemctl --user disable " + quoteArg(unitName(t)));
    fs::remove(unitFile(t), ec);
    if (haveTool("systemctl")) runQuiet("systemctl --user daemon-reload");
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
struct Plan {
    bool systemd = false;
    fs::path file, runPath, self;
    string content;
};

bool makePlan(const Target& t, bool systemd, Plan& p) {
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
    p.systemd = systemd;
    p.file = p.systemd ? unitFile(t) : desktopFile(t);
    p.content = p.systemd ? unitContent(t, p.self, restartBackoff()) : desktopContent(t, p.self);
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

void printPlan(const Target& t, const Plan& p) {
    cout << "Autostart for " << t.path.string() << ":\n";
    const string link = linkNote(p.file);
    if (p.systemd) {
        cout << "  writes   " << p.file.string() << "  (systemd user unit)\n"
             << "           " << lineOf(p.content, "ExecStart=") << "\n"
             << "           " << lineOf(p.content, "WorkingDirectory=") << "\n"
             << restartPlanLines()
             << "  enables  it for graphical-session.target: it starts when this user logs in\n"
             << "           to the desktop. Nothing is started now.\n";
        if (dropInsFor(p.file))
            cout << "  leaves   " << p.file.string() << ".d  (its drop-in files still apply)\n";
    } else {
        cout << "  writes   " << p.file.string() << "  (desktop autostart entry; no systemd user session reachable)\n"
             << "           " << lineOf(p.content, "Exec=") << "\n"
             << "           " << lineOf(p.content, "Path=") << "\n"
             << "  starts   when this user logs in to the desktop (the desktop runs it).\n"
             << "           Nothing is started now.\n";
    }
    if (!link.empty()) cout << "  replaces what is there now: " << link << "\n";
    const fs::path other = p.systemd ? desktopFile(t) : unitFile(t);
    if (deadLink(other)) cout << "  removes  " << other.string() << "  (" << linkNote(other) << ")\n";
    printPlanSettings(t, p);
}

// --- state -------------------------------------------------------------------

const char* methodName(bool systemd) { return systemd ? "systemd user unit" : "desktop autostart entry"; }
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
    for (bool systemd : {true, false}) {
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

// What is registered for this app, and where it differs from what would be
// written now. `runPath` is empty when no app is found.
void printState(const Target& t, const vector<Entry>& entries, const Session& session,
                const fs::path& runPath, const vector<string>& tried) {
    cout << "App: " << t.path.string() << "\n";
    if (entries.empty())
        cout << "  registered   no  (only entries written by this command are looked at)\n"
             << "  looked for   " << unitFile(t).string() << "\n"
             << "               " << desktopFile(t).string() << "\n";
    for (const auto& e : entries) {
        if (e.dead) {
            cout << "  registered   " << methodName(e.systemd) << ", but the file leads nowhere\n"
                 << "  file         " << e.read.file.string() << "\n"
                 << "               " << e.link << "\n";
            continue;
        }
        cout << "  registered   yes, " << methodName(e.systemd);
        if (!e.read.changed.empty()) cout << ", changed by hand (" << e.read.changed << ")";
        cout << "\n  file         " << e.read.file.string() << "\n";
        if (!e.link.empty()) cout << "               " << e.link << "\n";
        cout << "  command      " << autostartShown("", e.command, e.systemd) << "\n"
             << "  directory    " << e.dir << "\n";
        printConfigLine(e);
        if (!e.systemd) continue;
        if (!session.systemd) {
            cout << "  state        not known: systemctl --user does not answer\n";
            continue;
        }
        const string enabled = systemctlWord("is-enabled", unitName(t)), active = systemctlWord("is-active", unitName(t));
        cout << "  state        " << enabled << ", " << (active == "active" ? "running now" : "not running (" + active + ")") << "\n";
        if (!session.target)
            cout << "               it starts with graphical-session.target, which is not active now\n";
        cout << "  logs         journalctl --user -u " << unitName(t) << "\n";
        if (active == "active") cout << "  stop         systemctl --user stop " << unitName(t) << "\n";
    }
    if (entries.size() > 1 && !entries[0].dead && !entries[1].dead)
        cout << "  Both start the app at login; the second one refuses to run.\n";
    for (const auto& file : {unitFile(t), desktopFile(t)})
        if (taken(file))
            cout << "  not ours     " << file.string() << "\n"
                 << (linkNote(file).empty() ? "" : "               " + linkNote(file) + "\n") <<
                    "               has no X-AnchorBolt-App= line, so it is left alone\n";
    if (runPath.empty()) {
        cout << "  no app found here now. Looked for:\n";
        for (const auto& s : tried) cout << "    " << s << "\n";
        cout << "  Build it first, or point -p at a binary or a TrussC project directory.\n";
        return;
    }
    if (!entries.empty())
        startimpl::printRefusalPlan(cout, runPath, startimpl::findConfig(t.path).file);
    for (const auto& e : entries) {
        Plan p;
        if (e.dead || !makePlan(t, e.systemd, p)) continue;
        const auto now = settingsButPath(e.content, e.systemd), next = settingsButPath(p.content, e.systemd);
        if (now == next) continue;
        cout << "This entry differs from what would be written now (" << p.file.filename().string() << "):\n";
        printDifferences(now, next, e.systemd);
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

int writePlan(const Target& t, const Plan& p) {
    error_code ec;
    const bool existed = fs::exists(p.file, ec);
    const string before = existed ? readAll(p.file) : "";
    const bool same = existed && before == p.content;
    const fs::path link = fs::read_symlink(p.file, ec);   // empty: not a link
    const bool wasEnabled = p.systemd && systemctlWord("is-enabled", unitName(t)) == "enabled";
    fs::create_directories(p.file.parent_path(), ec);
    if (!same && !fileutil::writeAtomic(p.file, p.content)) {
        cerr << "anchorbolt setup-autostart: cannot write " << p.file.string() << endl;
        return 1;
    }
    if (p.systemd) {
        string out;
        runCapture("systemctl --user daemon-reload", out);
        if (!runCapture("systemctl --user enable " + quoteArg(unitName(t)), out)) {
            cerr << "anchorbolt setup-autostart: systemctl --user enable failed:\n" << out;
            // It can fail after it made its link in graphical-session.target.wants.
            if (!wasEnabled) runQuiet("systemctl --user disable " + quoteArg(unitName(t)));
            bool back = true;
            if (!link.empty() && !same) {
                fs::remove(p.file, ec);
                fs::create_symlink(link, p.file, ec);
                back = !ec;
            } else if (!existed) {
                fs::remove(p.file, ec);
                back = !ec;
            } else if (!same) back = fileutil::writeAtomic(p.file, before);
            const bool added = !existed && link.empty();
            if (!back) cerr << "anchorbolt setup-autostart: cannot " << (added ? "remove " : "put back the previous ")
                            << p.file.string() << endl;
            else cerr << p.file.string() << (added ? "\n  is removed again.\n" : same ? "\n  is as it was.\n"
                                                                                  : "\n  is put back as it was.\n") << flush;
            runQuiet("systemctl --user daemon-reload");
            return 1;
        }
        if (entryThere(desktopFile(t))) fs::remove(desktopFile(t), ec);   // one mechanism per app, never both
    } else {
        removeUnit(t);
    }
    if (entryThere(p.systemd ? desktopFile(t) : unitFile(t))) {
        cerr << "anchorbolt setup-autostart: cannot remove "
             << (p.systemd ? desktopFile(t) : unitFile(t)).string() << endl;
        return 1;
    }
    cout << (same ? "Kept" : "Written") << (p.systemd ? " and enabled.\n" : ".\n");
    printIdentityNote(p.runPath, t);
    cout << "A second 'anchorbolt start' for the same app refuses to run, so the\n"
            "login entry never doubles one you started by hand.\n"
         << "Change or remove it with: anchorbolt setup-autostart -p " << quoteArg(t.path.string()) << endl;
    return 0;
}

// Which method: 1 = systemd user unit, 0 = desktop entry, -1 = no answer or none
// possible. There is no default; which one is recommended, and why, is on the screen.
int chooseMethod(const Target& t, const vector<Entry>& entries, const Session& session) {
    struct Method { bool systemd; string impossible, note; };
    Method unit{true, "", "started again after an error ("
        + (restartBackoff() ? to_string(kRestartFirstSec) + " s, growing to " + to_string(kRestartMaxSec / 60) + " min)"
                            : "every " + to_string(kRestartFixedSec) + " s)")};
    Method desktop{false, "", "not started again if anchorbolt exits with an error"};
    if (!session.systemd) unit.impossible = "systemctl --user does not answer";
    else if (taken(unitFile(t))) unit.impossible = unitFile(t).string() + " is not ours";
    else if (!session.target && session.desktop)
        unit.note += "\n       would not start on this desktop: graphical-session.target is not active";
    else if (!session.target)
        unit.note += "\n       starts only on a desktop that reaches graphical-session.target (not active now)";
    if (taken(desktopFile(t))) desktop.impossible = desktopFile(t).string() + " is not ours";

    int advised = -1;   // as the result
    string why;
    vector<const Entry*> used;
    for (const auto& e : entries) if (!e.dead) used.push_back(&e);
    const bool unitWaits = session.desktop && !session.target;   // it would not start here
    if (used.size() == 1 && !(used[0]->systemd && unitWaits)) { advised = used[0]->systemd; why = "it is used now"; }
    else if (session.target) { advised = 1; why = "graphical-session.target is active, so this desktop starts the unit"; }
    else if (session.desktop) {
        advised = 0;
        why = used.size() == 1 ? "the unit, used now, would not start on this desktop: graphical-session.target is not active"
                               : "this desktop has not reached graphical-session.target, which the unit waits for";
    }
    else why = "no desktop session is seen from this terminal, so it cannot be told\n"
               "whether the desktop reaches graphical-session.target, which the unit waits for";

    vector<Method> methods = {unit, desktop};
    if (advised == 0) swap(methods[0], methods[1]);
    vector<Method> possible;
    cout << "\nHow should it start?\n";
    for (const auto& m : methods) {
        if (!m.impossible.empty()) {
            cout << "  -  " << methodName(m.systemd) << ": not possible here (" << m.impossible << ")\n";
            continue;
        }
        possible.push_back(m);
        const Entry* now = entryOf(entries, m.systemd);
        cout << "  " << possible.size() << ". " << methodName(m.systemd)
             << (!now ? "" : now->dead ? "  (the file leads nowhere now)" : "  (used now)") << "\n       "
             << (m.systemd ? unitFile(t) : desktopFile(t)).string() << "\n       " << m.note << "\n";
    }
    if (possible.empty()) return -1;
    if (possible.size() == 1) {
        cout << "Only one is possible, so it is not asked.\n";
        return possible[0].systemd;
    }
    if (used.size() > 1) cout << "Both are registered now; the one not chosen is removed.\n";
    if (advised < 0) cout << "No recommendation: " << why << ".\n";
    else cout << "Recommended: 1 (" << methodName(advised) << "), because\n" << why << ".\n";
    cout << "No default here: Enter asks again.\n";
    char answer = askChoice("Method [1/2] : ", "12");
    return answer ? possible[answer - '1'].systemd : -1;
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
    int method = chooseMethod(t, entries, session);
    if (method < 0) { cout << "Nothing changed." << endl; return 0; }
    Plan p;
    if (!makePlan(t, method == 1, p)) return 1;
    const Entry* current = entryOf(entries, p.systemd);
    const Entry* other = entryOf(entries, !p.systemd);
    const bool same = current && settingsIn(current->content, p.systemd) == settingsIn(p.content, p.systemd);
    const bool enabled = !p.systemd || (current && systemctlWord("is-enabled", unitName(t)) == "enabled");
    if (same && enabled && !other) { cout << "Already registered; nothing to change." << endl; return 0; }

    cout << "\n";
    if (same) {
        p.content = current->content;   // comments of an older version stay
        cout << "  keeps     " << p.file.string() << "  (as it is)\n";
    } else {
        cout << (current ? "  replaces  " : "  writes    ") << p.file.string()
             << (!current ? "  (new file)" : current->link.empty() ? "" : "\n            " + current->link +
                 (current->dead ? "" : "; the link is replaced, that file stays")) << "\n";
        printIndented(p.content);
        if (current && !current->dead) {
            cout << "  changes\n";
            printDifferences(settingsIn(current->content, p.systemd), settingsIn(p.content, p.systemd), p.systemd);
        }
    }
    const fs::path config = startimpl::findConfig(t.path).file;
    if (p.systemd) cout << "  enables   " << unitName(t) << " for graphical-session.target\n";
    if (other) cout << "  removes   " << other->read.file.string() << "  (" << methodName(other->systemd)
                    << (other->link.empty() ? "" : "; " + other->link) << ")\n";
    for (const Entry* e : {current, other})
        if (e && (e == other || !same)) printDropped(*e, config);
    if (p.systemd && dropInsFor(p.file))
        cout << "  leaves    " << p.file.string() << ".d  (its drop-in files still apply)\n";
    string server = identityServer(p.runPath);
    cout << "  server    " << (server.empty() ? "none yet: local-only until the app is paired"
                                              : server + "  (identity saved when it was paired)") << "\n";
    cout << "  starts    at the next desktop login. Nothing is started now.\n";
    if (session.systemd && entryOf(entries, true) && systemctlWord("is-active", unitName(t)) == "active")
        cout << "            The start that runs now from the unit keeps running. To stop it:\n"
                "              systemctl --user stop " << unitName(t) << "\n";
    printPlanSettings(t, p);

    string question = same ? (enabled ? "Remove the other entry? [y/n] " : "Enable it? [y/n] ")
                           : current ? "Replace the file? [y/n] " : "Write this file? [y/n] ";
    if (!same && current && !current->read.changed.empty() && current->read.changed != kDropIns)
        question = "Replace the file? The changes made by hand are lost. [y/n] ";
    if (askChoice(question, "yn") != 'y') { cout << "Nothing changed." << endl; return 0; }
    return writePlan(t, p);
}

int doRemove(const Target& t, const vector<Entry>& entries, const Session& session) {
    bool active = false;
    cout << "\n";
    for (const auto& e : entries) {
        if (e.systemd) {
            cout << "  disables  " << unitName(t) << "\n";
            active = session.systemd && systemctlWord("is-active", unitName(t)) == "active";
        }
        cout << "  deletes   " << e.read.file.string() << "\n";
        if (!e.link.empty()) cout << "            " << e.link << (e.dead ? "" : "; that file stays") << "\n";
        error_code ec;
        if (e.systemd && fs::is_directory(e.read.file.string() + ".d", ec))
            cout << "  leaves    " << e.read.file.string() << ".d  (not written by this command)\n";
    }
    if (active)
        cout << "  The start it launched keeps running. To stop it:\n"
                "    systemctl --user stop " << unitName(t) << "\n";
    if (askChoice("Remove it? [y/n] ", "yn") != 'y') { cout << "Nothing changed." << endl; return 0; }
    int failed = 0;
    for (const auto& e : entries) {
        error_code ec;
        if (e.systemd) removeUnit(t);
        else fs::remove(e.read.file, ec);
        if (!entryThere(e.read.file)) continue;
        cerr << "anchorbolt setup-autostart: cannot remove " << e.read.file.string() << endl;
        ++failed;
    }
    if (failed) return 1;
    cout << "Removed. This command has no entry for this app now." << endl;
    return 0;
}

void showFiles(const vector<Entry>& entries) {
    cout << "\nAs written in the file: a token in it is not hidden here.\n";
    for (const auto& e : entries) {
        vector<fs::path> files = {e.read.file};
        error_code ec;
        if (e.systemd)
            for (auto& d : fs::directory_iterator(e.read.file.string() + ".d", ec))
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
    if (!runPath.empty()) { question = entries.empty() ? "Register [r] / " : "Register again [r] / "; choices = "r"; }
    if (!entries.empty()) { question += "remove [d] / show the file [s] / "; choices += "ds"; }
    cout << "Nothing is written or deleted before a last [y/n], which names the file.\n"
            "No default here: Enter asks again.\n";
    for (;;) {
        char c = askChoice(question + "quit [q] : ", choices + "q");
        if (c == 'r') return doRegister(t, entries, session);
        if (c == 'd') return doRemove(t, entries, session);
        if (c != 's') { cout << "Nothing changed." << endl; return 0; }
        showFiles(entries);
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

bool autostartRegistered(const string& appPath) {
#ifdef __linux__
    Target t;
    string err;
    if (!resolveTarget(appPath, t, err)) return false;
    error_code ec;
    return fs::exists(unitFile(t), ec) || fs::exists(desktopFile(t), ec);
#else
    (void)appPath;
    return false;
#endif
}

bool autostartPreview(const string& appPath) {
#ifdef __linux__
    Target t;
    Plan p;
    string err;
    if (!resolveTarget(appPath, t, err)) { cerr << "anchorbolt setup-autostart: " << err << endl; return false; }
    if (!makePlan(t, systemdUserAvailable(), p)) return false;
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
    Plan p;
    if (!makePlan(t, systemdUserAvailable(), p)) return 1;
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
            if (entry.app.empty()) continue;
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
    bool any = false;
    error_code ec;
    for (const fs::path& dir : {unitDir(), desktopDir()}) {
        for (auto& e : fs::directory_iterator(dir, ec)) {
            string n = e.path().filename().string();
            if (n.rfind("anchorbolt-", 0) != 0) continue;
            string app = appOf(e.path());
            if (app.empty()) continue;   // not one of ours
            out << "  " << e.path().string() << "\n      app:     " << app << "\n";
            any = true;
        }
    }
    if (!any) out << "  (none)\n";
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
            if (i + 1 >= args.size()) { cerr << "anchorbolt setup-autostart: -p needs a value" << endl; return 1; }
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
