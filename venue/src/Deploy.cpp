// =============================================================================
// anchorbolt deploy / where — getting an app onto a venue machine, and saying
// where anchorbolt keeps its files there.
// =============================================================================

#include "common/JsonSafe.h"
#include "Deploy.h"
#include "common/DataDir.h"
#include "SysUtil.h"
#include "Autostart.h"
#include "RefusalRecord.h"
#include "Kiosk.h"
#include "LogFolder.h"

#include <TrussC.h>

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

using namespace std;
using namespace tc;
using namespace sysutil;
namespace fs = std::filesystem;

namespace {

// Quote for POSIX sh on every platform. git hands GIT_SSH_COMMAND and
// core.sshCommand to sh, including Git for Windows (its bundled sh), so the
// key path inside them always needs sh quoting, not cmd.exe quoting.
string shQuote(const string& s) {
    string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

void setEnv(const string& key, const string& value) {
#ifdef _WIN32
    _putenv_s(key.c_str(), value.c_str());
#else
    setenv(key.c_str(), value.c_str(), 1);
#endif
}

bool endsWith(const string& s, const string& tail) {
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

// git's own rule: "ssh://", "git+ssh://", "ssh+git://", or the scp-like form
// [user@]host:path where the colon comes before any slash. A Windows drive
// letter ("C:\apps\x", "C:/apps/x") is a local path, not a host named "C".
bool isSshUrl(const string& url) {
    if (url.rfind("ssh://", 0) == 0 || url.rfind("git+ssh://", 0) == 0 ||
        url.rfind("ssh+git://", 0) == 0) return true;
    if (url.find("://") != string::npos) return false;
    size_t colon = url.find(':');
    if (colon == string::npos || colon == 0) return false;
    if (url.find_first_of("/\\") < colon) return false;
    if (colon == 1 && isalpha((unsigned char)url[0])) return false;
    return true;
}

// Local path or file:// URL (anything git does not reach over a network).
bool isLocalUrl(const string& url) {
    return url.rfind("file://", 0) == 0 ||
           (url.find("://") == string::npos && !isSshUrl(url));
}

// "git@github.com:owner/app.git" -> "app", "/srv/app/.git" -> "app". Follows
// what git clone picks as the directory name; "" when nothing usable is left
// (so "." or ".." never become the clone target).
string repoName(string url) {
    auto trimSeps = [&]() {
        while (!url.empty() && (url.back() == '/' || url.back() == '\\')) url.pop_back();
    };
    trimSeps();
    if (endsWith(url, "/.git") || endsWith(url, "\\.git")) url.resize(url.size() - 5);
    trimSeps();
    size_t cut = url.find_last_of("/\\:");
    string name = (cut == string::npos) ? url : url.substr(cut + 1);
    if (name.size() > 4 && endsWith(name, ".git")) name.resize(name.size() - 4);
    if (name == "." || name == ".." || name == ".git") return "";
    return name;
}

// "git@github.com:owner/app.git" -> "github.com"
string repoHost(const string& url) {
    string s = url;
    size_t scheme = s.find("://");
    if (scheme != string::npos) s = s.substr(scheme + 3);
    size_t at = s.find('@');
    if (at != string::npos) s = s.substr(at + 1);
    size_t end = s.find_first_of(":/");
    return end == string::npos ? s : s.substr(0, end);
}

// Directory holding the deploy key of one repository. Keyed by name + a hash
// of the full URL (FNV-1a, stable across builds), so two repositories with
// the same name never share a key.
fs::path deployKeyDir(const string& url) {
    string key = repoName(url);
    if (key.empty()) key = "repo";
    for (char& c : key)
        if (!isalnum((unsigned char)c) && c != '-' && c != '_' && c != '.') c = '-';
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : url) { h ^= c; h *= 1099511628211ull; }
    char hex[17];
    snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)h);
    return datadir::stateBase() / "deploy-keys" / (key + "-" + hex);
}

string sshCommandFor(const fs::path& keyFile) {
    // Forward slashes: sh would eat backslashes, and ssh on Windows accepts
    // "C:/Users/...". IdentitiesOnly: use this key and nothing from an agent.
    // BatchMode: never stop at a password or passphrase prompt (later pulls
    // run with nobody at the keyboard). accept-new: trust the host key on
    // first contact; a changed key still fails.
    return "ssh -i " + shQuote(keyFile.generic_string()) +
           " -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=accept-new";
}

string readFirstLine(const fs::path& file) {
    ifstream in(file);
    string line;
    getline(in, line);
    return trimWs(line);
}

// A command's output, indented, without blank lines. git's message on a
// refused key is a few lines (ssh's reason first, then git's "make sure you
// have access"), and only all of them together tell refused from unreachable.
string indented(const string& out) {
    istringstream in(out);
    string line, res;
    while (getline(in, line)) {
        line = trimWs(line);
        if (!line.empty()) res += "  " + line + "\n";
    }
    return res;
}

// git stores a local source as an absolute path, so a rerun with a relative
// path still has to match it.
bool sameRepo(const string& a, const string& b) {
    if (a == b) return true;
    if (!isLocalUrl(a) || !isLocalUrl(b)) return false;
    auto norm = [](string u) {
        if (u.rfind("file://", 0) == 0) u = u.substr(7);
        error_code ec;
        fs::path p = fs::weakly_canonical(fs::absolute(u, ec), ec);
        string s = p.string();
        while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) s.pop_back();
        return s;
    };
    return norm(a) == norm(b);
}

void printDeployHelp() {
    cout <<
        "USAGE\n"
        "  anchorbolt deploy <repo-url> [dir] [options]\n"
        "\n"
        "Clones the app into <dir> (default: ./<repo name>), fetches the TrussC\n"
        "version and addons the project pins (.trussc-version, addons.make) and\n"
        "builds it (trusscli build --release --yes). Needs git and trusscli on PATH.\n"
        "\n"
        "For an SSH URL (git@host:owner/repo.git) a deploy key is created for this\n"
        "repository on this machine and its public half is printed: add it to the\n"
        "repository as a read-only deploy key, then press Enter. The clone is\n"
        "configured to keep using that key, so later updates need nothing else.\n"
        "\n"
        "If <dir> is already a clone of the same repository (e.g. an earlier run\n"
        "stopped at the build), deploy continues there: it fetches, fast-forwards\n"
        "the checked-out branch and builds again. Any other non-empty <dir> is\n"
        "refused.\n"
        "\n"
        "After the build, deploy asks two questions (no default answer; with no\n"
        "terminal and no flag it asks nothing, changes nothing and prints the\n"
        "command to run later):\n"
        "  - on Ubuntu with GNOME: set the machine up for exhibition use?\n"
        "    ('anchorbolt " + string(kKioskCommand) + "', see its --help)\n"
        "  - start this app automatically at login? (shows the unit file it would\n"
        "    write first; 'anchorbolt setup-autostart' changes it later)\n"
        "\n"
        "OPTIONS\n"
        "  --ref <ref>        branch, tag or commit to check out (default: the default branch)\n"
        "  --no-key           SSH URL: use the SSH setup this user already has\n"
        "  --no-build         clone only (no autostart question)\n"
        "  --kiosk            exhibition setup: apply every item except automatic\n"
        "                     login, without asking\n"
        "  --no-kiosk         no exhibition setup\n"
        "  --autostart        register autostart without asking\n"
        "  --no-autostart     no autostart\n"
        "\n"
        "EXIT STATUS\n"
        "  0  deployed\n"
        "  1  error (message on stderr)\n"
        "  2  SSH URL, no terminal: the repository does not accept the deploy key\n"
        "     yet. Add the printed key and run the same command again.\n"
        "\n"
        "NEXT\n"
        "  cd <dir> && anchorbolt start --server <url> --pair <code>\n";
}

} // namespace

int cmdDeploy(const vector<string>& args) {
    string url, dir, ref;
    bool noKey = false, noBuild = false;
    int kioskAnswer = -1, autostartAnswer = -1;   // -1 = ask, 0 = no, 1 = yes
    for (size_t i = 0; i < args.size(); ++i) {
        const string& a = args[i];
        if (a == "-h" || a == "--help") { printDeployHelp(); return 0; }
        else if (a == "--ref") {
            if (i + 1 >= args.size()) { cerr << "anchorbolt deploy: --ref needs a value" << endl; return 1; }
            ref = args[++i];
            // A ref starting with '-' would reach git checkout as an option.
            if (ref.empty() || ref[0] == '-') { cerr << "anchorbolt deploy: invalid --ref '" << ref << "'" << endl; return 1; }
        }
        else if (a == "--no-key") noKey = true;
        else if (a == "--no-build") noBuild = true;
        else if (a == "--kiosk" || a == "--no-kiosk") {
            int v = a == "--kiosk";
            if (kioskAnswer >= 0 && kioskAnswer != v) { cerr << "anchorbolt deploy: --kiosk and --no-kiosk together" << endl; return 1; }
            kioskAnswer = v;
        }
        else if (a == "--autostart" || a == "--no-autostart") {
            int v = a == "--autostart";
            if (autostartAnswer >= 0 && autostartAnswer != v) { cerr << "anchorbolt deploy: --autostart and --no-autostart together" << endl; return 1; }
            autostartAnswer = v;
        }
        else if (!a.empty() && a[0] == '-') {
            cerr << "anchorbolt deploy: unknown option '" << a << "'" << endl;
            return 1;
        }
        else if (url.empty()) url = a;
        else if (dir.empty()) dir = a;
        else { cerr << "anchorbolt deploy: unexpected argument '" << a << "'" << endl; return 1; }
    }
    if (url.empty()) { printDeployHelp(); return 1; }

    string name = repoName(url);
    if (name.empty() && dir.empty()) {
        cerr << "anchorbolt deploy: cannot tell the project name from '" << url
             << "'; pass the target directory as the second argument" << endl;
        return 1;
    }
    error_code ec;
    fs::path target = fs::absolute(dir.empty() ? fs::path(name) : fs::path(dir), ec);
    if (ec) { cerr << "anchorbolt deploy: invalid directory '" << dir << "'" << endl; return 1; }
    string targetQ = quoteArg(target.string());

    if (!haveTool("git")) { cerr << "anchorbolt deploy: git is not on PATH" << endl; return 1; }

    // A non-empty target is only accepted when it is already a clone of this
    // same repository: that is what an earlier run leaves behind when it
    // stopped after the clone (build failed, Ctrl+C), and continuing there
    // is what the user wants. Anything else is not ours to touch.
    bool reuse = false;
    if (fs::exists(target, ec)) {
        if (!fs::is_directory(target, ec)) {
            cerr << "anchorbolt deploy: " << target.string() << " exists and is not a directory" << endl;
            return 1;
        }
        if (!fs::is_empty(target, ec)) {
            string origin;
            // Check for .git first: config --get would otherwise answer for an
            // enclosing repository when target is just a folder inside one.
            if (fs::exists(target / ".git", ec))
                runCapture("git -C " + targetQ + " config --get remote.origin.url", origin);
            origin = trimWs(origin);
            if (origin.empty()) {
                cerr << "anchorbolt deploy: " << target.string() << " already exists and is not empty.\n"
                     << "Pick another directory, or remove it and run again." << endl;
                return 1;
            }
            if (!sameRepo(origin, url)) {
                cerr << "anchorbolt deploy: " << target.string() << " is a clone of " << origin
                     << ", not " << url << ".\nPick another directory." << endl;
                return 1;
            }
            reuse = true;
        }
    }

    if (!noBuild) {
        // Check the flag up front: an older trusscli rejects --yes, and finding
        // that out only after a long clone is a waste.
        string help;
        if (!haveTool("trusscli")) {
            cerr << "anchorbolt deploy: trusscli is not on PATH (use --no-build to clone only)" << endl;
            return 1;
        }
        runCapture("trusscli build --help", help);
        if (help.find("--yes") == string::npos) {
            cerr << "anchorbolt deploy: the trusscli on PATH is too old (its build has no --yes).\n"
                 << "Update it with 'trusscli upgrade', or use --no-build to clone only." << endl;
            return 1;
        }
    }

    // --- deploy key (SSH URLs) ------------------------------------------------
    fs::path keyFile;
    if (isSshUrl(url) && !noKey) {
        if (!haveTool("ssh-keygen")) { cerr << "anchorbolt deploy: ssh-keygen is not on PATH" << endl; return 1; }
        fs::path keyDir = deployKeyDir(url);
        keyFile = keyDir / "id_ed25519";
        fs::path pubFile = keyFile.string() + ".pub";
        bool created = false;
        if (!fs::exists(keyFile, ec)) {
            fs::create_directories(keyDir, ec);
#ifndef _WIN32
            fs::permissions(keyDir, fs::perms::owner_all, ec);
#endif
            fs::remove(pubFile, ec);  // a stray .pub makes ssh-keygen ask to overwrite
            string comment = "anchorbolt-deploy " + name;
            if (!run("ssh-keygen -q -t ed25519 -N \"\" -C " + quoteArg(comment) +
                     " -f " + quoteArg(keyFile.string()))) {
                cerr << "anchorbolt deploy: could not create a deploy key in " << keyDir.string() << endl;
                return 1;
            }
            created = true;
        }
#ifndef _WIN32
        // Every run, not only on creation: a key dir copied or restored with
        // looser modes is fixed, and ssh refuses a group-readable key anyway.
        fs::permissions(keyDir, fs::perms::owner_all, ec);
        fs::permissions(keyFile, fs::perms::owner_read | fs::perms::owner_write, ec);
#endif
        string pub = readFirstLine(pubFile);
        if (pub.empty()) {
            cerr << "anchorbolt deploy: " << pubFile.string() << " is missing or empty.\n"
                 << "Remove " << keyDir.string() << " and run again to make a new key." << endl;
            return 1;
        }
        setEnv("GIT_SSH_COMMAND", sshCommandFor(keyFile));
        setEnv("GIT_TERMINAL_PROMPT", "0");

        auto showKey = [&]() {
            cout << "\nDeploy key for " << url << " (public half):\n\n  " << pub << "\n\n"
                 << "Add it to the repository as a read-only deploy key"
                 << (repoHost(url) == "github.com" ? " (Settings > Deploy keys > Add deploy key)" : "")
                 << ".\n"
                 << "Private half: " << keyFile.string() << "\n" << flush;
        };
        if (created) showKey();
        string out;
        while (!runCapture("git ls-remote " + quoteArg(url) + " HEAD", out)) {
            if (!created) showKey();
            created = true;
            cerr << "git ls-remote failed:\n" << indented(out) << flush;
            if (!stdinIsTty()) {
                cerr << "anchorbolt deploy: the repository does not accept this key yet "
                        "(or cannot be reached).\n"
                        "Add the key above and run the same command again." << endl;
                return 2;
            }
            cout << "Press Enter once the key is added (Ctrl+C to stop)..." << flush;
            string line;
            if (!getline(cin, line)) return 2;
        }
    }

    // --- clone ----------------------------------------------------------------
    if (reuse) {
        cout << "Using the existing clone in " << target.string() << " (same repository)" << endl;
    } else {
        cout << "Cloning " << url << " into " << target.string() << endl;
        // core.autocrlf=false: Git for Windows checks text files out with CRLF
        // by default. A build tool that rewrites one with LF (trusscli does,
        // for addons.make) then leaves it "modified", and the next
        // "git pull --ff-only" stops as soon as upstream touches that file.
        if (!run("git clone -c core.autocrlf=false -- " + quoteArg(url) + " " + targetQ)) {
            cerr << "anchorbolt deploy: git clone failed" << endl;
            return 1;
        }
    }
    if (!keyFile.empty()) {
        // Later pulls (remote update) run without our environment, so pin the
        // key in the clone's own config.
        if (!run("git -C " + targetQ + " config core.sshCommand " +
                 quoteArg(sshCommandFor(keyFile))))
            cerr << "anchorbolt deploy: warning: could not set core.sshCommand in the clone; "
                    "later pulls will not use the deploy key" << endl;
    }
    // A rerun usually follows a fix pushed to the repository, so an existing
    // clone is brought up to date before building; building the old commit
    // again would just repeat the failure.
    if (reuse && !run("git -C " + targetQ + " fetch --tags origin")) {
        cerr << "anchorbolt deploy: git fetch failed in " << target.string() << endl;
        return 1;
    }
    if (!ref.empty() && !run("git -C " + targetQ + " -c advice.detachedHead=false checkout " + quoteArg(ref))) {
        cerr << "anchorbolt deploy: cannot check out '" << ref << "'.\n"
             << "The clone stays in " << target.string()
             << "; run the same command with another --ref to continue there." << endl;
        return 1;
    }
    // Fast-forward only a branch that tracks one; a tag or commit checkout
    // (detached HEAD) is already exactly what was asked for.
    if (reuse && runQuiet("git -C " + targetQ + " symbolic-ref -q HEAD") &&
        runQuiet("git -C " + targetQ + " rev-parse -q --verify " + quoteArg("@{u}")) &&
        !run("git -C " + targetQ + " merge --ff-only " + quoteArg("@{u}"))) {
        cerr << "anchorbolt deploy: cannot fast-forward the existing clone in " << target.string()
             << " (local commits or changes in the way).\n"
             << "Resolve it there, or remove the folder and run again." << endl;
        return 1;
    }

    // --- build ----------------------------------------------------------------
    // Same steps and flags as the remote-update pipeline (Start.cpp), so the
    // first build and later updates produce the same kind of binary.
    if (!noBuild) {
        auto rerunHint = [&]() {
            cerr << "The clone stays in " << target.string()
                 << ". Fix the cause and run the same command again: it continues there." << endl;
        };
        cout << "Fetching TrussC and addons, generating build files" << endl;
        if (!run("trusscli update -p " + targetQ)) {
            cerr << "anchorbolt deploy: trusscli update failed" << endl;
            rerunHint();
            return 1;
        }
        cout << "Building" << endl;
        if (!run("trusscli build --release --yes -p " + targetQ)) {
            cerr << "anchorbolt deploy: trusscli build failed" << endl;
            rerunHint();
            return 1;
        }
    }

    cout << "\nDeployed to " << target.string() << "\n";
    if (noBuild)
        cout << "Not built (--no-build). To build:\n  trusscli update -p " << targetQ
             << " && trusscli build --release --yes -p " << targetQ << "\n";

    // --- machine setup questions ----------------------------------------------
    // Neither is ever done without a yes: a flag given up front, or an answer
    // typed here. No default answer, so Enter alone does not pass them by.
    // Without a terminal and without a flag nothing changes; the command to
    // do it later is printed instead.
    const string kiosk = kKioskCommand;
    if (kioskSuitableHere()) {
        bool doKiosk = false;
        if (kioskAnswer >= 0) doKiosk = kioskAnswer == 1;
        else if (stdinIsTty()) {
            cout << "\n";
            doKiosk = askChoice("Set up this Ubuntu machine for exhibition use? [y/n] ", "yn") == 'y';
        } else
            cout << "\nExhibition setup not asked (no terminal). To do it later:\n  anchorbolt "
                 << kiosk << "\n";
        if (doKiosk) {
            cout << "\n";
            kioskFromDeploy(kioskAnswer == 1);
        }
    } else if (kioskAnswer == 1) {
        cout << "\n--kiosk: the exhibition setup is for Ubuntu with GNOME (gsettings); skipped.\n";
    }

    int status = 0;
    if (autostartSupported() && !noBuild) {
        const auto registration = autostartRegistration(target.string(), true);
        if (registration == AutostartState::blocked) {
            if (autostartAnswer == 1) status = 1;
        } else if (registration == AutostartState::none) {
            bool doAuto = false;
            if (autostartAnswer >= 0) doAuto = autostartAnswer == 1;
            else if (stdinIsTty()) {
                // Show exactly what a yes writes before asking.
                cout << "\n";
                if (autostartPreview(target.string()))
                    doAuto = askChoice("Start this app automatically at login? [y/n] ", "yn") == 'y';
                else
                    status = 1;
            } else
                cout << "\nAutostart not asked (no terminal). To register it later:\n  anchorbolt setup-autostart -p "
                     << targetQ << "\n";
            if (doAuto) {
                cout << "\n";
                // A flag answered in advance: the block is shown as it is written.
                if (autostartRegister(target.string(), autostartAnswer == 1) != 0) {
                    cerr << "anchorbolt deploy: the app is deployed, but autostart was not registered" << endl;
                    status = 1;
                }
            }
        }
    } else if (autostartSupported()) {
        cout << "\nAutostart" << (autostartAnswer == 1 ? " not registered" : "")
             << ": nothing is built yet (--no-build). After building:\n  anchorbolt setup-autostart -p "
             << targetQ << "\n";
    } else if (autostartAnswer == 1) {
        cout << "\n--autostart: not supported on this OS yet\n";
    }

    cout << "\nNext:\n  cd " << targetQ
         << " && anchorbolt start --server <url> --pair <code>\n"
         << "'anchorbolt where' lists what anchorbolt keeps on this machine." << endl;
    return status;
}

int cmdWhere(const vector<string>& args) {
    for (const string& a : args) {
        if (a == "-h" || a == "--help") {
            cout << "USAGE\n  anchorbolt where\n\n"
                    "Lists every place anchorbolt has written on this machine: paired\n"
                    "identities (tokens), logs, deploy keys, autostart entries, the record\n"
                    "of the exhibition setup and the serve pointer. Apps it deployed and\n"
                    "files those apps wrote themselves are not tracked here.\n";
            return 0;
        }
    }
    fs::path base = datadir::stateBase();
    error_code ec;
    cout << "anchorbolt state directory:\n  " << base.string() << "\n";
    if (!fs::exists(base, ec)) {
        cout << "  (does not exist: anchorbolt has written nothing there for this user)\n";
        cout << "  Log folders below a --log-dir are not listed.\n";
        startimpl::refusalRecordsForWhere(cout, base);
        // Autostart entries live outside the state dir, so they can exist anyway.
        autostartListForWhere(cout);
        cout << flush;
        return 0;
    }

    vector<fs::path> identities, logDirs, keys;
    for (auto& e : fs::directory_iterator(base, ec)) {
        if (!e.is_directory(ec)) continue;
        if (e.path().filename() == "deploy-keys") {
            for (auto& k : fs::directory_iterator(e.path(), ec))
                if (k.is_directory(ec)) keys.push_back(k.path());
            continue;
        }
        if (fs::exists(e.path() / "anchorbolt.token.json", ec)) identities.push_back(e.path());
        bool hasLogs = false;
        for (auto& f : fs::directory_iterator(e.path(), ec)) {
            string n = f.path().filename().string();
            if (n.size() > 4 && n.compare(n.size() - 4, 4, ".log") == 0) hasLogs = true;
            if ((startimpl::logFolderNumber(n, false) || startimpl::logFolderNumber(n, true)) && f.is_directory(ec))
                logDirs.push_back(f.path());
        }
        if (hasLogs) logDirs.push_back(e.path());
    }

    cout << "\nPaired identities (each file holds a token):\n";
    if (identities.empty()) cout << "  (none)\n";
    for (auto& d : identities) {
        fs::path f = d / "anchorbolt.token.json";
        cout << "  " << f.string() << "\n";
        ifstream in(f);
        Json j = jsafe::parse(in);
        if (j.is_object()) {
            string id = j.value("id", ""), server = j.value("server", ""), path = j.value("path", "");
            if (!id.empty())     cout << "      app id:  " << id << "\n";
            if (!server.empty()) cout << "      server:  " << server << "\n";
            if (!path.empty())   cout << "      install: " << path << "\n";
        }
    }

    startimpl::refusalRecordsForWhere(cout, base);

    cout << "\nLogs:\n";
    sort(logDirs.begin(), logDirs.end());
    if (logDirs.empty()) cout << "  (none)\n";
    for (auto& d : logDirs) {
        cout << "  " << d.string();
        auto mark = startimpl::readLogFolderMark(d);
        if (jsafe::boolean(mark, "local")) cout << " (no fleet server)";
        else if (!jsafe::str(mark, "id").empty()) cout << " (app id: " << jsafe::str(mark, "id") << ")";
        cout << "\n";
    }
    cout << "  Log folders below a --log-dir are not listed.\n";

    cout << "\nDeploy keys (private key + .pub; remove the public half from the repository too):\n";
    if (keys.empty()) cout << "  (none)\n";
    for (auto& d : keys) cout << "  " << d.string() << "\n";

    autostartListForWhere(cout);

    fs::path record = kioskRecordPath();
    if (fs::exists(record, ec))
        cout << "\nExhibition setup record (what 'anchorbolt " << kKioskCommand
             << "' changed; '" << kKioskCommand << " undo' puts it back):\n  " << record.string() << "\n";

    datadir::printServePointer(cout);

    cout << "\nNot listed: app folders created by 'anchorbolt deploy', '<binary>.prev' next to\n"
            "an updated app, files an app wrote itself, and TrussC's cache (~/.trussc)." << endl;
    return 0;
}
