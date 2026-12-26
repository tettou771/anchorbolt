// anchorbolt start: the remote update pipeline.
#include "StartInternal.h"

using namespace std;
using namespace tc;

namespace startimpl {

// --- remote update -------------------------------------------------------------
// Dashboard-triggered deploy: run a pipeline (default git pull -> trusscli
// update -> trusscli build --release --yes) in the project directory WHILE the old binary
// keeps running, and restart onto the new binary only if every step succeeds
// — a failed build never takes the installation down. The previous binary is
// kept as <binary>.prev; if the new one doesn't prove itself on its first
// run, the supervision loop rolls back automatically.

#ifdef _WIN32
#define popen _popen
#define pclose _pclose
#endif

// Quote a path for the shell popen() runs commands in: cmd.exe wants double
// quotes, /bin/sh gets the bulletproof single-quote form.
string quotePath(const string& s) {
#ifdef _WIN32
    return "\"" + s + "\"";
#else
    string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
#endif
}

// Current commit of the project (short hash), for the fleet dashboard —
// "which app runs which version" at a glance. Empty if not a git checkout.
string gitHash(const string& projectDir) {
    if (projectDir.empty()) return "";
#ifdef _WIN32
    string cmd = "git -C " + quotePath(projectDir) + " rev-parse --short HEAD 2>nul";
#else
    string cmd = "git -C " + quotePath(projectDir) + " rev-parse --short HEAD 2>/dev/null";
#endif
    FILE* f = popen(cmd.c_str(), "r");
    if (!f) return "";
    char buf[64] = {};
    string out;
    if (fgets(buf, sizeof(buf), f)) out = buf;
    pclose(f);
    while (!out.empty() && isspace((unsigned char)out.back())) out.pop_back();
    return out;
}

// The directory git/trusscli operate in: the ancestor above bin/ (trusscli
// project layout), falling back to the app's working directory.
string deriveProjectDir(const fs::path& runPath, const string& cwd) {
    for (fs::path p = runPath.parent_path(); !p.empty() && p != p.root_path();
         p = p.parent_path()) {
        if (p.filename() == "bin") return p.parent_path().string();
    }
    return cwd;
}

// Runs detached: pipeline output streams into the supervisor event log line
// by line (prefixed "[update]"), which the log push forwards live — the
// dashboard's log panel doubles as the build console.
string startUpdateJob(const StartOptions& opt) {
    auto pipeline = [opt]() {
#ifdef _WIN32
        _putenv_s("GIT_TERMINAL_PROMPT", "0");  // never hang on a credential prompt
#else
        setenv("GIT_TERMINAL_PROMPT", "0", 1);  // never hang on a credential prompt
#endif
        eventLog("[update] started (" + to_string(opt.updateCmds.size()) +
                         " steps in " + opt.projectDir + ")");
        string gitBefore = gitHash(opt.projectDir);
        // Keep the running binary for rollback BEFORE the build replaces it.
        fs::path prev = opt.runPath + ".prev";
        error_code ec;
#ifdef _WIN32
        // Windows write-locks a running exe but allows RENAME: moving the
        // live binary aside both frees the path for the linker and doubles
        // as the rollback backup. The running process keeps its image.
        fs::remove(prev, ec);
        ec.clear();
        fs::rename(opt.runPath, prev, ec);
        // Any exit below that leaves no new binary at runPath must put the
        // live one back, or the next (re)spawn finds nothing to launch.
        auto restoreIfMissing = [&]() {
            error_code e2;
            if (!fs::exists(opt.runPath, e2)) fs::rename(prev, opt.runPath, e2);
        };
#else
        fs::copy_file(opt.runPath, prev, fs::copy_options::overwrite_existing, ec);
        auto restoreIfMissing = []() {};
#endif
        if (ec) eventLog("[update] warning: binary backup failed: " + ec.message());

        bool ok = true;
        for (size_t i = 0; i < opt.updateCmds.size(); ++i) {
            const string& cmd = opt.updateCmds[i];
            eventLog("[update] $ " + cmd);
#ifdef _WIN32
            string full = "cd /d " + quotePath(opt.projectDir) + " && (" + cmd + ") 2>&1";
#else
            string full = "cd " + quotePath(opt.projectDir) + " && (" + cmd + ") 2>&1";
#endif
            FILE* f = popen(full.c_str(), "r");
            if (!f) {
                eventLog("[update] FAILED to launch: " + cmd);
                ok = false;
                break;
            }
            char buf[4096];
            while (fgets(buf, sizeof(buf), f)) {
                string line(buf);
                while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
                    line.pop_back();
                if (!line.empty()) eventLog("[update] " + line);
            }
            int st = pclose(f);
#ifdef _WIN32
            int code = st;
#else
            int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
#endif
            if (code != 0) {
                string fmsg = "update FAILED (exit " + to_string(code) + "): " + cmd +
                              " - app keeps running on the old binary";
                eventLog("[update] " + fmsg);
                if (auto n = g_notifier) n->notify("update", fmsg);
                ok = false;
                break;
            }
            // Smart skip, DEFAULT pipeline only (there step 1 IS the pull; a
            // custom pipeline makes no such promise, so it always runs fully
            // and restarts): if the pull brought nothing new, stop here —
            // no regeneration, no rebuild, no restart. Pressing Update "just
            // in case" costs seconds and touches nothing.
            if (i == 0 && !opt.updateCustom) {
                string gitAfter = gitHash(opt.projectDir);
                if (!gitAfter.empty() && gitAfter == gitBefore && gitAfter != g_updateFailedAt) {
                    eventLog("[update] already up to date (" + gitAfter +
                                     "); nothing to do, app keeps running");
                    restoreIfMissing();
                    return;
                }
            }
        }
        if (ok) {
            error_code e2;
            if (!fs::exists(opt.runPath, e2)) {
                // A "successful" pipeline that produced no binary (custom
                // pipeline oddity): nothing to restart onto.
                eventLog("[update] pipeline produced no binary at " + opt.runPath +
                                 "; app keeps running");
                restoreIfMissing();
                ok = false;
            }
        }
        if (ok) {
            g_updateFailedAt.clear();
            eventLog("[update] pipeline succeeded; restarting onto the new binary");
            g_updateVerify = true;
            g_restartRequested = true;
        } else {
            g_updateFailedAt = gitHash(opt.projectDir);
            restoreIfMissing();
        }
    };
    if (g_updateRunning.exchange(true)) return "an update is already running";
    string why = beginRefusalUpdate(opt);
    if (!why.empty()) { g_updateRunning = false; return why; }
    try {
        thread([pipeline = std::move(pipeline)]() {
            struct Finish {
                ~Finish() { endRefusalUpdate(); g_updateRunning = false; }
            } finish;
            try { pipeline(); }
            catch (const exception& e) { eventLog(string("[update] failed: ") + e.what()); }
        }).detach();
    } catch (...) {
        endRefusalUpdate();
        g_updateRunning = false;
        throw;
    }
    return "";
}

} // namespace startimpl
