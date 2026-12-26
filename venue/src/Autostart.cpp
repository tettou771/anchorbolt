// =============================================================================
// anchorbolt autostart — start the supervisor for an app when the user logs in.
//
// Linux: a systemd user unit tied to graphical-session.target. The app needs
// the desktop session (display, input, audio), and that target is reached
// only once the session is up and stops with it; the session hands its
// display variables to the user manager, so the unit sees the same display
// as an app started from the desktop. systemd also restarts anchorbolt
// itself if it ever exits with an error. Where no systemd user manager is
// reachable (or with --desktop-file), an XDG autostart entry in
// ~/.config/autostart is written instead: the desktop starts it at login,
// without the restart. Neither needs root.
//
// Registering never starts anything: the first run is by hand (it may need a
// pairing code), and two supervisors for one app must not run side by side.
// =============================================================================

#include "common/JsonSafe.h"
#include "Autostart.h"
#include "RefusalRecord.h"
#include "Start.h"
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
        "  anchorbolt autostart on     [-p <dir>] [--desktop-file]\n"
        "  anchorbolt autostart off    [-p <dir>]\n"
        "  anchorbolt autostart status [-p <dir>]\n"
        "\n"
        "Starts 'anchorbolt start -p <dir>' for the app when this user logs in to\n"
        "the desktop. <dir> is what 'start -p' takes (default: the current\n"
        "directory). The server URL and token come from the identity 'start'\n"
        "saved when the app was paired, so pair it by hand once first:\n"
        "  cd <dir> && anchorbolt start --server <url> --pair <code>\n"
        "\n"
        "'on' registers for the next login and does not start anything now.\n"
        "Linux: a systemd user unit (restarts anchorbolt if it fails, waiting\n"
        "longer each time, up to 5 min), or with\n"
        "--desktop-file / without a systemd user session an entry in\n"
        "~/.config/autostart. No root needed. To start at power-on without\n"
        "anyone at the keyboard, also turn on automatic login for this user.\n";
}

#ifdef __linux__

struct Target {
    fs::path path;     // absolute, as given to -p
    fs::path workDir;  // where start runs (it reads ./anchorbolt.json from here)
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

fs::path runningProgram() {
    string self = selfPath().string();
    const string deleted = " (deleted)";
    if (self.size() >= deleted.size() && self.compare(self.size() - deleted.size(), deleted.size(), deleted) == 0)
        self.resize(self.size() - deleted.size());
    error_code ec;
    auto canonical = fs::canonical(self, ec);
    return ec ? fs::path(self) : canonical;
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
    o << "# Written by 'anchorbolt autostart on'; 'anchorbolt autostart off' removes it.\n"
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
    o << "# Written by 'anchorbolt autostart on'; 'anchorbolt autostart off' removes it.\n"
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

void removeUnit(const Target& t) {
    error_code ec;
    if (!fs::exists(unitFile(t), ec)) return;
    if (haveTool("systemctl")) runQuiet("systemctl --user disable " + quoteArg(unitName(t)));
    fs::remove(unitFile(t), ec);
    if (haveTool("systemctl")) runQuiet("systemctl --user daemon-reload");
}

// What `start` will find at login (a paired identity, or local-only), and
// how to run it by hand this first time.
void printIdentityNote(const fs::path& runPath, const Target& t) {
    fs::path idFile = startIdentityFile(runPath);
    ifstream in(idFile);
    Json j = jsafe::parse(in);
    string server = j.is_object() ? j.value("server", "") : "";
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

// What `on` will write, worked out before anything is written, so the same
// block can be shown before a question (deploy) and when writing (`on`).
struct Plan {
    bool systemd = false;
    fs::path file, runPath, self;
    string content;
};

bool makePlan(const Target& t, bool forceDesktop, Plan& p) {
    vector<string> tried;
    p.runPath = startResolveApp(t.path, tried);
    if (p.runPath.empty()) {
        cerr << "anchorbolt autostart: no app found. Looked for:" << endl;
        for (auto& s : tried) cerr << "  " << s << endl;
        cerr << "Build it first, or point -p at a binary or a TrussC project directory." << endl;
        return false;
    }
    p.self = selfPath();
    if (p.self.empty()) { cerr << "anchorbolt autostart: cannot tell where this anchorbolt binary is" << endl; return false; }
    p.systemd = !forceDesktop && systemdUserAvailable();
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

void printPlan(const Target& t, const Plan& p, bool forceDesktop) {
    cout << "Autostart for " << t.path.string() << ":\n";
    if (p.systemd) {
        cout << "  writes   " << p.file.string() << "  (systemd user unit)\n"
             << "           " << lineOf(p.content, "ExecStart=") << "\n"
             << "           " << lineOf(p.content, "WorkingDirectory=") << "\n"
             << restartPlanLines()
             << "  enables  it for graphical-session.target: it starts when this user logs in\n"
             << "           to the desktop. Nothing is started now.\n";
    } else {
        cout << "  writes   " << p.file.string() << "  (desktop autostart entry"
             << (forceDesktop ? "" : "; no systemd user session reachable") << ")\n"
             << "           " << lineOf(p.content, "Exec=") << "\n"
             << "           " << lineOf(p.content, "Path=") << "\n"
             << "  starts   when this user logs in to the desktop (the desktop runs it).\n"
             << "           Nothing is started now.\n";
    }
    cout << "  settings come from " << (t.workDir / "anchorbolt.json").string()
         << " only; options given to start on the command line are not part of the entry.\n";
    startimpl::printRefusalPlan(cout, p.runPath, t.workDir / "anchorbolt.json");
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

int writePlan(const Target& t, const Plan& p) {
    error_code ec;
    bool same = fs::exists(p.file, ec) && readAll(p.file) == p.content;
    fs::create_directories(p.file.parent_path(), ec);
    if (!same && !fileutil::writeAtomic(p.file, p.content)) {
        cerr << "anchorbolt autostart: cannot write " << p.file.string() << endl;
        return 1;
    }
    if (p.systemd) {
        string out;
        runCapture("systemctl --user daemon-reload", out);
        if (!runCapture("systemctl --user enable " + quoteArg(unitName(t)), out)) {
            cerr << "anchorbolt autostart: systemctl --user enable failed:\n" << out;
            fs::remove(p.file, ec);
            runQuiet("systemctl --user daemon-reload");
            return 1;
        }
        fs::remove(desktopFile(t), ec);   // one mechanism per app, never both
    } else {
        removeUnit(t);
    }
    cout << (same ? "Already registered; nothing changed." : "Written" + string(p.systemd ? " and enabled." : ".")) << "\n";
    printIdentityNote(p.runPath, t);
    cout << "A second 'anchorbolt start' for the same app refuses to run, so the\n"
            "login entry never doubles one you started by hand.\n"
         << "Remove it with: anchorbolt autostart off -p " << quoteArg(t.path.string()) << endl;
    return 0;
}

int doOn(const Target& t, bool forceDesktop, bool showPlan) {
    Plan p;
    if (!makePlan(t, forceDesktop, p)) return 1;
    if (showPlan) printPlan(t, p, forceDesktop);
    return writePlan(t, p);
}

int doOff(const Target& t) {
    error_code ec;
    bool any = false;
    if (fs::exists(unitFile(t), ec)) {
        string active;
        if (haveTool("systemctl"))
            runCapture("systemctl --user is-active " + quoteArg(unitName(t)), active);
        removeUnit(t);
        cout << "Removed " << unitFile(t).string() << "\n";
        if (trimWs(active) == "active")
            cout << "The supervisor it started is still running; stop it with\n  systemctl --user stop "
                 << unitName(t) << "\n";
        any = true;
    }
    if (fs::exists(desktopFile(t), ec)) {
        fs::remove(desktopFile(t), ec);
        cout << "Removed " << desktopFile(t).string() << "\n";
        any = true;
    }
    if (!any) cout << "No autostart entry for " << t.path.string() << " (nothing to remove)\n";
    return 0;
}

int doStatus(const Target& t) {
    error_code ec;
    cout << "App: " << t.path.string() << "\n";
    bool any = false;
    if (fs::exists(unitFile(t), ec)) {
        any = true;
        cout << "Registered as a systemd user unit:\n  " << unitFile(t).string() << "\n";
        if (haveTool("systemctl")) {
            string en, act;
            runCapture("systemctl --user is-enabled " + quoteArg(unitName(t)), en);
            runCapture("systemctl --user is-active " + quoteArg(unitName(t)), act);
            cout << "  enabled: " << trimWs(en) << "\n  active:  " << trimWs(act) << "\n"
                 << "  logs:    journalctl --user -u " << unitName(t) << "\n"
                 << "  stop:    systemctl --user stop " << unitName(t) << "\n";
        }
    }
    if (fs::exists(desktopFile(t), ec)) {
        any = true;
        cout << "Registered as a desktop autostart entry:\n  " << desktopFile(t).string() << "\n";
    }
    if (!any) cout << "Not registered for autostart.\n";
    return 0;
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
    if (!resolveTarget(appPath, t, err)) { cerr << "anchorbolt autostart: " << err << endl; return false; }
    if (!makePlan(t, false, p)) return false;
    printPlan(t, p, false);
    return true;
#else
    (void)appPath;
    return false;
#endif
}

int autostartOn(const string& appPath, bool showPlan) {
#ifdef __linux__
    Target t;
    string err;
    if (!resolveTarget(appPath, t, err)) { cerr << "anchorbolt autostart: " << err << endl; return 1; }
    return doOn(t, false, showPlan);
#else
    (void)appPath;
    (void)showPlan;
    cerr << "anchorbolt autostart: not supported on this OS yet" << endl;
    return 1;
#endif
}


namespace {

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

} // namespace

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
    entry.workDir = target.workDir;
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
    if (!words.empty()) entry.program = words[0];
    if (execCount != 1 || !ok || words.size() != 4 || (fs::path(words[0]).filename() != "anchorbolt" &&
                                            fs::path(words[0]).filename() != runningProgram().filename()) ||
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

string autostartProgramChange(const AutostartEntry& entry) {
#ifdef __linux__
    error_code ec;
    auto running = runningProgram();
    auto program = fs::canonical(entry.program, ec);
    if (ec || program != running)
        return "it runs another program: " + startimpl::refusalText(entry.program.string());
#else
    (void)entry;
#endif
    return "";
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
    out << "\nAutostart entries ('anchorbolt autostart off -p <dir>' removes one):\n";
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

int cmdAutostart(const vector<string>& args) {
    string action, path;
    bool forceDesktop = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const string& a = args[i];
        if (a == "-h" || a == "--help") { printAutostartHelp(); return 0; }
        else if (a == "-p" || a == "--path") {
            if (i + 1 >= args.size()) { cerr << "anchorbolt autostart: -p needs a value" << endl; return 1; }
            path = args[++i];
        }
        else if (a == "--desktop-file") forceDesktop = true;
        else if (!a.empty() && a[0] == '-') { cerr << "anchorbolt autostart: unknown option '" << a << "'" << endl; return 1; }
        else if (action.empty()) action = a;
        else { cerr << "anchorbolt autostart: unexpected argument '" << a << "'" << endl; return 1; }
    }
    if (action != "on" && action != "off" && action != "status") { printAutostartHelp(); return 1; }
#ifdef __linux__
    Target t;
    string err;
    if (!resolveTarget(path, t, err)) { cerr << "anchorbolt autostart: " << err << endl; return 1; }
    if (action == "on") return doOn(t, forceDesktop, true);
    if (action == "off") return doOff(t);
    return doStatus(t);
#else
    (void)forceDesktop;
    cerr << "anchorbolt autostart: not supported on this OS yet" << endl;
    return 1;
#endif
}
