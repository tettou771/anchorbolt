// =============================================================================
// anchorbolt kiosk — set an Ubuntu desktop up for unattended exhibition use.
//
// Everything that can put a window, a banner or a dark screen over an exhibit
// nobody is watching: update and release-upgrade popups, notification
// banners, idle blanking / lock / suspend, crash-report dialogs, the "not
// responding" dialog and the Activities hot corner. Per-user settings
// (gsettings, a file in ~/.config) need no root; the two items under /etc go
// through sudo, and only after a yes.
//
// Every change is recorded first (setting, previous value, new value, time)
// in the state dir; `kiosk undo` puts the previous values back. A second run
// reports what is already set and keeps the first run's previous values.
// =============================================================================

#include "Kiosk.h"
#include "DataDir.h"
#include "SysUtil.h"
#include "FileUtil.h"

#include <TrussC.h>

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>

#ifndef _WIN32
#include <pwd.h>      // getpwuid
#include <unistd.h>   // geteuid, getpid
#endif

using namespace std;
using namespace tc;
using namespace sysutil;
namespace fs = std::filesystem;

namespace {

void printKioskHelp() {
    string c = kKioskCommand;
    cout <<
        "USAGE\n"
        "  anchorbolt " << c << "                  list the items, then apply all / choose / quit\n"
        "  anchorbolt " << c << " --yes            apply every item that is not set yet\n"
        "  anchorbolt " << c << " --items a,b      apply only these items (keys from the list)\n"
        "  anchorbolt " << c << " status           the items, their state, and what was changed\n"
        "  anchorbolt " << c << " undo             put back the values recorded before the changes\n"
        "\n"
        "Sets an Ubuntu desktop (GNOME) up for exhibition use: no update or crash\n"
        "popups, no notification banners, no screen blanking, lock or suspend when\n"
        "idle, and so on. Settings are per user, for the user running it; items\n"
        "under /etc say '(needs sudo)' and run sudo only when chosen. Each previous\n"
        "value is recorded in the state dir ('anchorbolt where' shows it) before it\n"
        "is changed. Automatic login ('autologin', GDM) is never part of --yes or\n"
        "'apply all': it is asked on its own with no default, or applied when named\n"
        "in --items.\n"
        "\n"
        "EXIT STATUS\n"
        "  0  every chosen item is set (or nothing was chosen)\n"
        "  1  error, or an item could not be set (e.g. no sudo); the output says which\n";
}

// --- the items ----------------------------------------------------------------
// One table holds every item: what it is called, which settings it touches
// and what each should become. Reading, applying and undoing go by the
// setting's kind, so another front end can drive the same table.

struct Setting {
    enum Kind { GSetting, IniFile } kind = GSetting;
    // GSetting: the value as `gsettings get` prints it, so the two compare.
    string schema, key, value;
    // IniFile: a key=value line in a file, inside [group] when group is set.
    fs::path (*file)() = nullptr;
    string group;
    string createAs;     // content when the file is absent ("" = item n/a then)
    fs::path onlyIf;     // n/a unless this exists
    bool sudo = false;

    string id() const {
        return kind == GSetting ? "gsettings " + schema + " " + key
                                : "file " + file().string() + " " + key;
    }
};

struct Item {
    Item() = default;
    Item(string k, string l, string d, vector<Setting> s)
        : key(move(k)), label(move(l)), detail(move(d)), settings(move(s)) {}
    string key, label, detail;
    vector<Setting> settings;
    // Never part of "apply all" / --yes: asked on its own, with no default,
    // or applied when named in --items.
    bool separate = false;
    string warning, question;   // for a separate item: what it means, what to ask
    string naReason;     // shown when the item does not exist on this machine
    bool sudo() const {
        return any_of(settings.begin(), settings.end(), [](const Setting& s) { return s.sudo; });
    }
};

fs::path configHome() {
    if (const char* x = getenv("XDG_CONFIG_HOME"); x && *x) return x;
    const char* home = getenv("HOME");
    return fs::path(home ? home : ".") / ".config";
}

// A path under $HOME as ~/..., for display only.
string shortPath(const fs::path& p) {
    string s = p.string();
    const char* home = getenv("HOME");
    if (home && *home) {
        string h = home;
        if (s.size() > h.size() && s.compare(0, h.size(), h) == 0 && s[h.size()] == '/')
            return "~" + s.substr(h.size());
    }
    return s;
}

fs::path updateNotifierOverride() { return configHome() / "autostart" / "update-notifier.desktop"; }
fs::path releaseUpgradesFile() { return "/etc/update-manager/release-upgrades"; }
fs::path apportFile() { return "/etc/default/apport"; }
fs::path gdmConfFile() { return "/etc/gdm3/custom.conf"; }

string currentUser() {
#ifndef _WIN32
    if (struct passwd* pw = getpwuid(geteuid()); pw && pw->pw_name) return pw->pw_name;
#endif
    const char* u = getenv("USER");
    return u ? u : "";
}

Setting gs(const string& schema, const string& key, const string& value) {
    Setting s;
    s.kind = Setting::GSetting;
    s.schema = schema; s.key = key; s.value = value;
    return s;
}

Setting ini(fs::path (*file)(), const string& group, const string& key, const string& value, bool sudo) {
    Setting s;
    s.kind = Setting::IniFile;
    s.file = file; s.group = group; s.key = key; s.value = value; s.sudo = sudo;
    return s;
}

const vector<Item>& items() {
    static const vector<Item> table = [] {
        // A user file of the same name hides a system autostart entry (XDG
        // autostart spec), which stops update-notifier for this user only:
        // the Software Updater window it opens on its own and its notices.
        Setting hideNotifier = ini(updateNotifierOverride, "Desktop Entry", "Hidden", "true", false);
        hideNotifier.createAs = "[Desktop Entry]\nType=Application\nName=Update Notifier\nHidden=true\n";
        hideNotifier.onlyIf = "/etc/xdg/autostart/update-notifier.desktop";
        // GDM reads these two keys from [daemon] at boot.
        Item autologin;
        autologin.key = "autologin";
        autologin.label = "Automatic login";
        autologin.detail = "the desktop of " + currentUser() + " starts at power-on without a password";
        autologin.settings = {ini(gdmConfFile, "daemon", "AutomaticLoginEnable", "true", true),
                              ini(gdmConfFile, "daemon", "AutomaticLogin", currentUser(), true)};
        autologin.separate = true;
        autologin.warning = "With this, anyone who powers on this machine gets the desktop of " +
                            currentUser() + " without a password.";
        autologin.question = "Turn on automatic login for " + currentUser() + "?";
        autologin.naReason = "no " + gdmConfFile().string() + ": GDM is not the display manager here";
        return vector<Item>{
            {"updates", "Software update popups",
             "Software Updater no longer opens or notifies by itself (from the next login)",
             {hideNotifier,
              gs("com.ubuntu.update-notifier", "no-show-notifications", "true"),
              gs("com.ubuntu.update-notifier", "regular-auto-launch-interval", "36500")}},
            {"release-upgrade", "New Ubuntu release offers",
             "Prompt=never in /etc/update-manager/release-upgrades",
             {ini(releaseUpgradesFile, "DEFAULT", "Prompt", "never", true)}},
            {"notifications", "Notification banners",
             "no pop-up banners; notifications still collect in the tray",
             {gs("org.gnome.desktop.notifications", "show-banners", "false")}},
            {"screen-blank", "Screen blanking, dimming and lock when idle",
             "the screen stays on and unlocked however long nobody touches it",
             {gs("org.gnome.desktop.session", "idle-delay", "uint32 0"),
              gs("org.gnome.settings-daemon.plugins.power", "idle-dim", "false"),
              gs("org.gnome.desktop.screensaver", "idle-activation-enabled", "false"),
              gs("org.gnome.desktop.screensaver", "lock-enabled", "false")}},
            {"suspend", "Automatic suspend when idle",
             "never suspends by itself, on mains power or on battery",
             {gs("org.gnome.settings-daemon.plugins.power", "sleep-inactive-ac-type", "'nothing'"),
              gs("org.gnome.settings-daemon.plugins.power", "sleep-inactive-battery-type", "'nothing'")}},
            {"crash-dialog", "Crash report dialog",
             "no \"problem detected\" dialog after a program crashes",
             {gs("com.ubuntu.update-notifier", "show-apport-crashes", "false")}},
            {"apport", "Crash report collection",
             "enabled=0 in /etc/default/apport (from the next boot)",
             {ini(apportFile, "", "enabled", "0", true)}},
            {"not-responding", "\"Not responding\" dialog",
             "no force-quit dialog over a busy app; anchorbolt's watchdog handles hangs",
             {gs("org.gnome.mutter", "check-alive-timeout", "uint32 0")}},
            {"hot-corner", "Activities hot corner",
             "a pointer in the top-left corner no longer opens the overview",
             {gs("org.gnome.desktop.interface", "enable-hot-corners", "false")}},
            autologin,
        };
    }();
    return table;
}

// --- reading and writing one setting ------------------------------------------

optional<string> readFile(const fs::path& f) {
    error_code ec;
    if (!fs::is_regular_file(f, ec)) return nullopt;
    ifstream in(f, ios::binary);
    if (!in) return nullopt;
    ostringstream s;
    s << in.rdbuf();
    return s.str();
}

bool isKeyLine(const string& line, const string& key, string* value) {
    string t = trimWs(line);
    if (t.rfind(key, 0) != 0) return false;
    string rest = trimWs(t.substr(key.size()));
    if (rest.empty() || rest[0] != '=') return false;
    if (value) *value = trimWs(rest.substr(1));
    return true;
}

bool isGroupLine(const string& line, string* name) {
    string t = trimWs(line);
    if (t.size() < 2 || t.front() != '[' || t.back() != ']') return false;
    if (name) *name = t.substr(1, t.size() - 2);
    return true;
}

optional<string> iniGet(const string& content, const string& group, const string& key) {
    istringstream in(content);
    string line, cur, v;
    while (getline(in, line)) {
        if (isGroupLine(line, &cur)) continue;
        if ((group.empty() || cur == group) && isKeyLine(line, key, &v)) return v;
    }
    return nullopt;
}

// "#key=value" / "# key = value": a key shipped commented out, as GDM ships
// AutomaticLoginEnable.
bool isCommentedKeyLine(const string& line, const string& key) {
    string t = trimWs(line);
    if (t.empty() || t[0] != '#') return false;
    return isKeyLine(t.substr(1), key, nullptr);
}

// Set key=value: the existing line is replaced in place (comments and the
// rest of the file stay as they were). A key that is only there commented out
// is set on that line; a missing key goes right under its group header; a
// missing group is added at the end.
string iniSet(const string& content, const string& group, const string& key, const string& value) {
    vector<string> lines;
    {
        istringstream in(content);
        string l;
        while (getline(in, l)) lines.push_back(l);
    }
    string cur;
    int header = -1, commented = -1;
    for (size_t i = 0; i < lines.size(); ++i) {
        string g;
        if (isGroupLine(lines[i], &g)) { cur = g; if (g == group) header = (int)i; continue; }
        if (!group.empty() && cur != group) continue;
        if (isKeyLine(lines[i], key, nullptr)) {
            lines[i] = key + "=" + value;
            header = -2;
            break;
        }
        if (commented < 0 && isCommentedKeyLine(lines[i], key)) commented = (int)i;
    }
    if (header == -2) {}
    else if (commented >= 0) lines[commented] = key + "=" + value;
    else if (header >= 0) lines.insert(lines.begin() + header + 1, key + "=" + value);
    else if (header == -1) {
        if (!group.empty()) lines.push_back("[" + group + "]");
        lines.push_back(key + "=" + value);
    }
    string out;
    for (auto& l : lines) out += l + "\n";
    return out;
}

bool gsGet(const string& schema, const string& key, string& out) {
    if (!runCapture("gsettings get " + quoteArg(schema) + " " + quoteArg(key), out)) return false;
    out = trimWs(out);
    return true;
}

// Set, then read back from a fresh process: without a desktop session for
// this user gsettings can fall back to memory and change nothing on disk.
bool gsSet(const string& schema, const string& key, const string& value, string& why) {
    string out;
    if (!runCapture("gsettings set " + quoteArg(schema) + " " + quoteArg(key) + " " + quoteArg(value), out)) {
        why = trimWs(out);
        return false;
    }
    string now;
    if (!gsGet(schema, key, now) || now != value) {
        why = "the value did not stick (is this user's desktop session running?)";
        return false;
    }
    return true;
}

// Write a file under /etc: the content goes to a private temp file, then
// `sudo cp` copies it over the target (cp keeps the target's owner and mode).
// Without a terminal sudo must not wait for a password: -n.
bool writeWithSudo(const fs::path& target, const string& content, string& why) {
    if (!haveTool("sudo")) { why = "sudo is not available"; return false; }
    error_code ec;
    fs::create_directories(datadir::stateBase(), ec);
    fs::path tmp = datadir::stateBase() / ("kiosk-" + to_string(
#ifdef _WIN32
        0
#else
        (long)getpid()
#endif
        ) + ".tmp");
    if (!fileutil::writeAtomic(tmp, content)) { why = "cannot write " + tmp.string(); return false; }
    cout << "    sudo: writing " << target.string() << endl;
    bool ok = run(string(stdinIsTty() ? "sudo " : "sudo -n ") + "cp " +
                  quoteArg(tmp.string()) + " " + quoteArg(target.string()));
    fs::remove(tmp, ec);
    if (!ok) { why = "sudo did not run (no permission, or no password given)"; return false; }
    auto back = readFile(target);
    if (!back || *back != content) { why = "the file did not change"; return false; }
    return true;
}

bool writeFileAs(const fs::path& target, const string& content, bool sudo, string& why) {
    if (sudo) return writeWithSudo(target, content, why);
    error_code ec;
    fs::create_directories(target.parent_path(), ec);
    if (!fileutil::writeAtomic(target, content)) { why = "cannot write " + target.string(); return false; }
    return true;
}

// The state of one setting right now.
struct Current {
    bool available = false;
    bool atTarget = false;
    string shown;                 // value for display
    string why;                   // why it is not available
    optional<string> content;     // IniFile: whole file (nullopt = absent)
};

bool iniHasCommented(const string& content, const string& group, const string& key) {
    istringstream in(content);
    string line, cur;
    while (getline(in, line)) {
        if (isGroupLine(line, &cur)) continue;
        if ((group.empty() || cur == group) && isCommentedKeyLine(line, key)) return true;
    }
    return false;
}

Current readSetting(const Setting& s) {
    Current c;
    if (s.kind == Setting::GSetting) {
        string v;
        if (!gsGet(s.schema, s.key, v)) { c.why = "(not on this machine)"; return c; }
        c.available = true;
        c.shown = v;
        c.atTarget = v == s.value;
        return c;
    }
    error_code ec;
    if (!s.onlyIf.empty() && !fs::exists(s.onlyIf, ec)) {
        c.why = "(not needed: no " + s.onlyIf.string() + ")";
        return c;
    }
    c.content = readFile(s.file());
    if (!c.content) {
        if (s.createAs.empty()) { c.why = "(no such file)"; return c; }
        c.available = true;
        c.shown = "(no file)";
        return c;
    }
    c.available = true;
    auto v = iniGet(*c.content, s.group, s.key);
    c.shown = v ? s.key + "=" + *v
                : iniHasCommented(*c.content, s.group, s.key) ? "#" + s.key + " (commented out)"
                                                               : "(no " + s.key + " line)";
    c.atTarget = v && *v == s.value;
    return c;
}

enum class State { NotAvailable, NotSet, Partly, Set };

State itemState(const Item& it) {
    int avail = 0, set = 0;
    for (auto& s : it.settings) {
        Current c = readSetting(s);
        if (!c.available) continue;
        ++avail;
        if (c.atTarget) ++set;
    }
    if (avail == 0) return State::NotAvailable;
    if (set == avail) return State::Set;
    return set == 0 ? State::NotSet : State::Partly;
}

const char* stateText(State s) {
    switch (s) {
        case State::NotAvailable: return "[not on this machine]";
        case State::NotSet:       return "[not set]";
        case State::Partly:       return "[partly set]";
        case State::Set:          return "[already set]";
    }
    return "";
}

// --- the record ---------------------------------------------------------------

Json loadRecord() {
    ifstream in(kioskRecordPath());
    Json j = Json::parse(in, nullptr, false);
    if (!j.is_object() || !j.contains("changes") || !j["changes"].is_array())
        j = Json{{"changes", Json::array()}};
    return j;
}

bool saveRecord(const Json& j) {
    error_code ec;
    if (j["changes"].empty()) { fs::remove(kioskRecordPath(), ec); return true; }
    fs::create_directories(kioskRecordPath().parent_path(), ec);
    return fileutil::writeAtomic(kioskRecordPath(), j.dump(2) + "\n");
}

Json* findEntry(Json& rec, const string& id) {
    for (auto& e : rec["changes"])
        if (e.value("setting", "") == id) return &e;
    return nullptr;
}

void eraseEntry(Json& rec, const string& id) {
    auto& a = rec["changes"];
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].value("setting", "") == id) { a.erase(a.begin() + i); return; }
}

// --- applying -----------------------------------------------------------------

// Record first, then change: an interrupted run still leaves the previous
// value on disk. An entry from an earlier run keeps its original "from".
bool applySetting(const Item& it, const Setting& s, Json& rec, string& why) {
    Current c = readSetting(s);
    if (!c.available || c.atTarget) return true;
    string id = s.id();
    Json* existing = findEntry(rec, id);
    bool added = existing == nullptr;
    string now = getTimestampString("%Y-%m-%d %H:%M:%S");
    string newContent;
    if (s.kind == Setting::IniFile)
        newContent = iniSet(c.content ? *c.content : s.createAs, s.group, s.key, s.value);
    if (added) {
        Json e = {{"item", it.key}, {"setting", id}, {"at", now}};
        if (s.kind == Setting::GSetting) {
            e["kind"] = "gsettings"; e["schema"] = s.schema; e["key"] = s.key;
            e["from"] = c.shown; e["to"] = s.value;
        } else {
            e["kind"] = "file"; e["path"] = s.file().string(); e["key"] = s.key; e["sudo"] = s.sudo;
            e["fromShown"] = c.shown; e["toShown"] = s.key + "=" + s.value;
            e["from"] = c.content ? Json(*c.content) : Json(nullptr);
            e["to"] = newContent;
        }
        rec["changes"].push_back(e);
    } else if (s.kind == Setting::IniFile) {
        (*existing)["to"] = newContent;   // undo compares against what is there now
    }
    if (!saveRecord(rec)) { why = "cannot write the record " + kioskRecordPath().string(); return false; }

    bool ok = s.kind == Setting::GSetting ? gsSet(s.schema, s.key, s.value, why)
                                          : writeFileAs(s.file(), newContent, s.sudo, why);
    if (!ok && added) { eraseEntry(rec, id); saveRecord(rec); }
    if (ok) {
        cout << "    " << (s.kind == Setting::GSetting ? s.schema + " " + s.key : shortPath(s.file()))
             << ": " << c.shown << " -> " << (s.kind == Setting::GSetting ? s.value : s.key + "=" + s.value) << "\n";
    }
    return ok;
}

// Returns the number of items not completely set (a skipped sudo item, ...).
int applyItems(const vector<const Item*>& chosen) {
    Json rec = loadRecord();
    int changed = 0, failed = 0;
    for (const Item* it : chosen) {
        cout << "  " << it->label << "\n";
        bool itemOk = true;
        for (auto& s : it->settings) {
            string why;
            if (!applySetting(*it, s, rec, why)) {
                cout << "    skipped " << (s.kind == Setting::GSetting ? s.schema + " " + s.key : shortPath(s.file()))
                     << ": " << why << "\n";
                itemOk = false;
            }
        }
        if (itemOk) ++changed; else ++failed;
    }
    cout << "\n" << changed << " item(s) set" << (failed ? ", " + to_string(failed) + " not completely" : "")
         << ".\n" << flush;
    return failed;
}

void printFooter() {
    error_code ec;
    if (fs::exists(kioskRecordPath(), ec))
        cout << "Previous values are recorded in " << kioskRecordPath().string() << "\n"
             << "'anchorbolt " << kKioskCommand << " status' shows them; 'anchorbolt " << kKioskCommand
             << " undo' puts them back." << endl;
}

// --- showing the items ----------------------------------------------------------
// Every item is shown with its mechanism, one line per setting: which key in
// which schema or file, its value now, and the value it gets. Reading the
// list is enough to predict the exact change.

struct MechLine {
    string left, right;
    vector<string> extra;   // file content shown under the line
};

vector<MechLine> mechanism(const Item& it) {
    vector<MechLine> out;
    for (auto& s : it.settings) {
        Current c = readSetting(s);
        MechLine m;
        if (s.kind == Setting::GSetting) {
            m.left = s.schema + " " + s.key;
            m.right = !c.available ? c.why
                    : c.atTarget  ? c.shown + " (already)"
                                  : c.shown + " -> " + s.value;
        } else {
            m.left = shortPath(s.file());
            string to = s.key + "=" + s.value;
            if (!c.available) m.right = c.why;
            else if (!c.content) {
                m.right = "(no file) -> new file with:";
                istringstream in(s.createAs);
                string l;
                while (getline(in, l)) m.extra.push_back(l);
            } else m.right = c.atTarget ? c.shown + " (already)" : c.shown + " -> " + to;
            if (s.sudo && c.available && !c.atTarget) m.right += "   [sudo]";
        }
        out.push_back(m);
    }
    return out;
}

// The mechanism lines of one item are aligned among themselves (aligning
// across items would push short lines far right for one long key).
void printItem(size_t index, const Item& it, State st, size_t labelW) {
    string label = it.label + (it.sudo() ? " (needs sudo)" : "");
    if (labelW == 0) labelW = label.size();   // shown on its own
    cout << "  " << setw(2) << (index + 1) << ". " << left << setw((int)labelW + 2) << label << right
         << stateText(st) << "\n"
         << "      " << it.key << ": " << it.detail << "\n";
    if (st == State::NotAvailable && !it.naReason.empty()) {
        cout << "        " << it.naReason << "\n";
        return;
    }
    vector<MechLine> lines = mechanism(it);
    size_t w = 0;
    for (auto& m : lines) w = max(w, m.left.size());
    for (auto& m : lines) {
        cout << "        " << left << setw((int)w + 1) << (m.left + ":") << right << " " << m.right << "\n";
        for (auto& e : m.extra) cout << "        " << string(w + 4, ' ') << e << "\n";
    }
}

size_t labelWidth() {
    size_t w = 0;
    for (auto& it : items()) w = max(w, it.label.size() + (it.sudo() ? 13 : 0));
    return w;
}

size_t indexOf(const Item* it) { return (size_t)(it - &items()[0]); }

void printList(const vector<State>& states) {
    size_t lw = labelWidth();
    for (size_t i = 0; i < items().size(); ++i) printItem(i, items()[i], states[i], lw);
}

vector<State> allStates() {
    vector<State> st;
    for (auto& it : items()) st.push_back(itemState(it));
    return st;
}

// Items "apply all" covers: not yet set, and not one that is asked on its own.
vector<const Item*> pending(const vector<State>& st) {
    vector<const Item*> out;
    for (size_t i = 0; i < items().size(); ++i)
        if (!items()[i].separate && (st[i] == State::NotSet || st[i] == State::Partly))
            out.push_back(&items()[i]);
    return out;
}

vector<const Item*> pendingSeparate(const vector<State>& st) {
    vector<const Item*> out;
    for (size_t i = 0; i < items().size(); ++i)
        if (items()[i].separate && (st[i] == State::NotSet || st[i] == State::Partly))
            out.push_back(&items()[i]);
    return out;
}

// A separate item: its mechanism, what it means, then [y/n] with no default.
int askSeparate(const Item& it, State st) {
    vector<const Item*> one{&it};
    cout << "\n";
    printItem(indexOf(&it), it, st, 0);
    cout << "  " << it.warning << "\n";
    if (askChoice("  " + it.question + " [y/n] ", "yn") != 'y') {
        cout << "  Left as it is." << endl;
        return 0;
    }
    cout << "\n";
    return applyItems(one);
}

// Interactive: list, one question with no default (a/c/q), then the separate
// items, each with its own question.
int runMenu() {
    cout << "This sets the machine up for exhibition use.\n\n";
    vector<State> st = allStates();
    printList(st);
    vector<const Item*> todo = pending(st), sep = pendingSeparate(st);
    cout << "\n";
    if (todo.empty() && sep.empty()) { cout << "Everything here is already set." << endl; return 0; }
    int failed = 0;
    bool applied = false;
    for (const Item* it : sep)
        if (!todo.empty())
            cout << "Item " << indexOf(it) + 1 << " (" << it->key << ") is not part of \"apply all\"; it is asked on its own afterwards.\n";
    if (!todo.empty()) {
        char c = askChoice("Apply all [a] / choose one by one [c] / quit [q] : ", "acq");
        if (c == 'a') {
            cout << "\n";
            failed += applyItems(todo);
            applied = true;
        } else if (c == 'c') {
            vector<const Item*> chosen;
            for (const Item* it : todo) {
                cout << "\n";
                printItem(indexOf(it), *it, st[indexOf(it)], 0);
                if (askYesDefault("  Apply this?")) chosen.push_back(it);
            }
            if (!chosen.empty()) {
                cout << "\n";
                failed += applyItems(chosen);
                applied = true;
            }
        } else {
            cout << "Nothing changed." << endl;
            return 0;
        }
    }
    for (const Item* it : sep) {
        int f = askSeparate(*it, st[indexOf(it)]);
        failed += f;
        applied = applied || itemState(*it) != st[indexOf(it)] || f;
    }
    if (applied) printFooter();
    else cout << "Nothing changed." << endl;
    return failed;
}

// --yes and deploy --kiosk: everything except the separate items, which are
// only ever applied after their own question or when named in --items.
int applyAllPending(const string& how) {
    vector<State> st = allStates();
    printList(st);
    vector<const Item*> todo = pending(st), sep = pendingSeparate(st);
    cout << "\n";
    int failed = 0;
    if (todo.empty()) cout << "Everything " << how << " covers is already set.\n";
    else { failed = applyItems(todo); printFooter(); }
    for (const Item* it : sep)
        cout << "Not part of " << how << ": " << it->label << ". To apply it:\n  anchorbolt "
             << kKioskCommand << " --items " << it->key << "\n";
    cout << flush;
    return failed;
}

bool readyToApply() {
#ifdef __linux__
    if (geteuid() == 0) {
        cerr << "anchorbolt " << kKioskCommand << ": run it as the user who is logged in on the exhibit\n"
                "screen, not as root; it runs sudo itself for the items that need it." << endl;
        return false;
    }
    if (!haveTool("gsettings")) {
        cerr << "anchorbolt " << kKioskCommand << ": gsettings is not on PATH (this is for an Ubuntu\n"
                "desktop with GNOME)" << endl;
        return false;
    }
    if (!kioskSuitableHere())
        cout << "Note: made for Ubuntu (GNOME); items this machine does not have are shown as such.\n\n";
    return true;
#else
    cerr << "anchorbolt " << kKioskCommand << ": not supported on this OS yet" << endl;
    return false;
#endif
}

// --- status / undo ------------------------------------------------------------

int doStatus() {
#ifdef __linux__
    if (haveTool("gsettings")) {
        printList(allStates());
        cout << "\n";
    }
#endif
    Json rec = loadRecord();
    cout << "Record: " << kioskRecordPath().string() << "\n";
    if (rec["changes"].empty()) {
        cout << "  (nothing changed by '" << kKioskCommand << "' on this machine for this user)" << endl;
        return 0;
    }
    for (auto& e : rec["changes"]) {
        bool file = e.value("kind", "") == "file";
        cout << "  " << e.value("at", "") << "  " << e.value("item", "") << "\n      "
             << (file ? e.value("path", "") : e.value("schema", "") + " " + e.value("key", "")) << ": "
             << (file ? e.value("fromShown", "") : e.value("from", "")) << " -> "
             << (file ? e.value("toShown", "") : e.value("to", "")) << "\n";
    }
    cout << "'anchorbolt " << kKioskCommand << " undo' puts the previous values back." << endl;
    return 0;
}

// Only a setting that still holds the value we set is put back; one changed
// since then by someone else is left alone (and kept in the record).
int doUndo() {
#ifdef __linux__
    if (geteuid() == 0) {
        cerr << "anchorbolt " << kKioskCommand << ": run it as the user who ran the setup, not as root" << endl;
        return 1;
    }
#endif
    Json rec = loadRecord();
    if (rec["changes"].empty()) { cout << "Nothing recorded; nothing to undo." << endl; return 0; }
    Json keep = Json::array();
    auto& a = rec["changes"];
    int restored = 0;
    for (size_t n = a.size(); n-- > 0;) {
        Json e = a[n];
        string why;
        bool done = false;
        if (e.value("kind", "") == "gsettings") {
            string schema = e.value("schema", ""), key = e.value("key", "");
            string from = e.value("from", ""), to = e.value("to", ""), cur;
            if (!gsGet(schema, key, cur)) why = "cannot read it";
            else if (cur == from) done = true;
            else if (cur != to) why = "changed since (now " + cur + "); left as it is";
            else if (gsSet(schema, key, from, why)) {
                cout << "  " << schema << " " << key << ": " << cur << " -> " << from << "\n";
                done = true;
            }
        } else {
            fs::path path = e.value("path", "");
            bool sudo = e.value("sudo", false);
            auto cur = readFile(path);
            string to = e.value("to", "");
            bool atFrom = e["from"].is_null() ? !cur : (cur && e["from"].is_string() && *cur == e["from"].get<string>());
            if (atFrom) done = true;   // already back as it was (e.g. an interrupted run)
            else if (!cur || *cur != to) why = "changed since; left as it is";
            else if (e["from"].is_null()) {
                error_code ec;
                if (sudo) why = "was created with sudo; remove it by hand";
                else if (fs::remove(path, ec)) {
                    cout << "  removed " << path.string() << "\n";
                    done = true;
                } else why = "cannot remove it";
            } else if (writeFileAs(path, e["from"].get<string>(), sudo, why)) {
                cout << "  " << path.string() << ": " << e.value("toShown", "") << " -> "
                     << e.value("fromShown", "") << "\n";
                done = true;
            }
        }
        if (done) ++restored;
        else {
            cout << "  kept " << e.value("setting", "") << ": " << why << "\n";
            keep.insert(keep.begin(), e);
        }
    }
    rec["changes"] = keep;
    saveRecord(rec);
    cout << restored << " setting(s) put back.";
    if (!keep.empty())
        cout << "\n" << keep.size() << " left in " << kioskRecordPath().string() << ":\n"
             << "they were changed after the setup. Set them by hand if needed, then delete\n"
             << "the record.";
    cout << endl;
    return keep.empty() ? 0 : 1;
}

} // namespace

fs::path kioskRecordPath() { return datadir::stateBase() / "kiosk-record.json"; }

bool kioskSuitableHere() {
#ifdef __linux__
    ifstream in("/etc/os-release");
    string line;
    bool ubuntu = false;
    while (getline(in, line)) {
        if (line.rfind("ID=", 0) != 0) continue;
        string id = line.substr(3);
        id.erase(remove(id.begin(), id.end(), '"'), id.end());
        ubuntu = trimWs(id) == "ubuntu";
    }
    return ubuntu && haveTool("gsettings");
#else
    return false;
#endif
}

void kioskFromDeploy(bool applyAll) {
    if (!readyToApply()) return;
    if (applyAll) applyAllPending("--kiosk");
    else runMenu();
}

int cmdKiosk(const vector<string>& args) {
    string action, itemList;
    bool yes = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const string& a = args[i];
        if (a == "-h" || a == "--help") { printKioskHelp(); return 0; }
        else if (a == "--yes" || a == "-y") yes = true;
        else if (a == "--items") {
            if (i + 1 >= args.size()) { cerr << "anchorbolt " << kKioskCommand << ": --items needs a value" << endl; return 1; }
            itemList = args[++i];
        }
        else if (!a.empty() && a[0] == '-') {
            cerr << "anchorbolt " << kKioskCommand << ": unknown option '" << a << "'" << endl;
            return 1;
        }
        else if (action.empty()) action = a;
        else { cerr << "anchorbolt " << kKioskCommand << ": unexpected argument '" << a << "'" << endl; return 1; }
    }
    if (action == "status") return doStatus();
    if (action == "undo") return doUndo();
    if (!action.empty()) { printKioskHelp(); return 1; }
    if (yes && !itemList.empty()) {
        cerr << "anchorbolt " << kKioskCommand << ": use either --yes or --items" << endl;
        return 1;
    }

    // Unknown keys are an error before anything changes.
    vector<const Item*> picked;
    if (!itemList.empty()) {
        stringstream ss(itemList);
        string k;
        while (getline(ss, k, ',')) {
            k = trimWs(k);
            if (k.empty()) continue;
            auto it = find_if(items().begin(), items().end(), [&](const Item& x) { return x.key == k; });
            if (it == items().end()) {
                cerr << "anchorbolt " << kKioskCommand << ": no item '" << k << "'. Items:";
                for (auto& x : items()) cerr << " " << x.key;
                cerr << endl;
                return 1;
            }
            if (find(picked.begin(), picked.end(), &*it) == picked.end()) picked.push_back(&*it);
        }
        if (picked.empty()) { cerr << "anchorbolt " << kKioskCommand << ": --items is empty" << endl; return 1; }
    }
    if (!yes && picked.empty() && !stdinIsTty()) {
        cerr << "anchorbolt " << kKioskCommand << ": no terminal to ask in. Pass --yes to apply every item,\n"
                "or --items <key,...> for some of them ('anchorbolt " << kKioskCommand
             << " status' lists the keys)." << endl;
        return 1;
    }
    if (!readyToApply()) return 1;
    if (yes) return applyAllPending("--yes") ? 1 : 0;
    if (picked.empty()) return runMenu() ? 1 : 0;

    vector<const Item*> todo;
    for (const Item* it : picked) {
        State s = itemState(*it);
        printItem(indexOf(it), *it, s, labelWidth());
        if (s == State::NotSet || s == State::Partly) todo.push_back(it);
    }
    cout << "\n";
    if (todo.empty()) { cout << "Nothing to change." << endl; return 0; }
    int failed = applyItems(todo);
    printFooter();
    return failed ? 1 : 0;
}
