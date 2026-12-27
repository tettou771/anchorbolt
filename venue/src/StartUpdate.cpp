// anchorbolt start: the remote update pipeline.
#include "StartInternal.h"

using namespace std;
using namespace tc;

namespace startimpl {

bool restorePreviousBinaryWindows(const fs::path& binary, string& reason,
                                  const RollbackRename& rename) {
    reason.clear();
    fs::path old = binary.string() + ".old", prev = binary.string() + ".prev";
    error_code ec;
    bool exists = fs::exists(binary, ec);
    if (ec) { reason = "inspect " + binary.string() + ": " + ec.message(); return false; }
    if (!exists) {
        rename(prev, binary, ec);
        if (!ec) return true;
        reason = "rename " + prev.string() + " to binary: " + ec.message();
        error_code statusError;
        if (fs::exists(old, statusError)) reason += "; binary remains at " + old.string();
        return false;
    }
    fs::remove(old, ec);   // one that stays makes the next rename fail
    ec.clear();
    rename(binary, old, ec);
    if (ec) { reason = "rename binary to " + old.string() + ": " + ec.message(); return false; }
    rename(prev, binary, ec);
    if (!ec) return true;
    // Preserve the second rename's error even when recovery succeeds.
    reason = "rename " + prev.string() + " to binary: " + ec.message();
    error_code recovery;
    rename(old, binary, recovery);
    if (recovery)
        reason += "; restoring binary from " + old.string() + " also failed: " +
                  recovery.message() + "; binary remains at " + old.string();
    return false;
}

bool restorePreviousBinary(const fs::path& binary, string& reason) {
#ifdef _WIN32
    return restorePreviousBinaryWindows(binary, reason,
        [](const fs::path& from, const fs::path& to, error_code& ec) { fs::rename(from, to, ec); });
#else
    reason.clear();
    error_code ec;
    // Keep the app's symlink (and the backup at the configured path), as the
    // update pipeline does. Stage next to the resolved target for one rename.
    // Resolve even dangling links by hand: weakly_canonical leaves those at
    // the link itself. Resolve each parent before interpreting relative links.
    fs::path target = fs::absolute(binary, ec);
    if (ec) { reason = "resolve " + binary.string() + ": " + ec.message(); return false; }
    for (size_t links = 0;; ++links) {
        fs::path directory = fs::canonical(target.parent_path(), ec);
        if (!ec && !fs::is_directory(directory, ec) && !ec)
            ec = make_error_code(errc::not_a_directory);
        if (ec) { reason = "resolve directory " + target.parent_path().string() + ": " + ec.message(); return false; }
        target = directory / target.filename();
        auto status = fs::symlink_status(target, ec);
        if (ec == errc::no_such_file_or_directory) ec.clear();
        if (ec) { reason = "inspect " + target.string() + ": " + ec.message(); return false; }
        // Also a path that ends in a slash. Before the temp name is touched:
        // it would be a file inside that directory.
        if (fs::is_directory(status) || target.filename().empty()) {
            reason = "resolve " + binary.string() + ": the path leads to a directory";
            return false;
        }
        if (!fs::is_symlink(status)) break;
        if (links == 40) {
            reason = "resolve " + binary.string() + ": too many symbolic links";
            return false;
        }
        fs::path next = fs::read_symlink(target, ec);
        if (ec) { reason = "read symlink " + target.string() + ": " + ec.message(); return false; }
        target = next.is_absolute() ? next : directory / next;
    }
    fs::path prev = binary.string() + ".prev", tmp = target.string() + ".rollback";
    auto fail = [&](const string& operation, const error_code& error) {
        reason = operation + ": " + error.message();
        error_code cleanup;
        fs::remove(tmp, cleanup);
        if (cleanup) reason += "; remove " + tmp.string() + ": " + cleanup.message();
        return false;
    };
    // Remove instead of overwriting: even a stale symlink must not redirect
    // the copy to the live binary or to another file.
    fs::remove(tmp, ec);
    if (ec) return fail("remove " + tmp.string(), ec);
    fs::copy_file(prev, tmp, fs::copy_options::none, ec);
    if (ec) return fail("copy " + prev.string(), ec);
    auto mode = fs::status(prev, ec).permissions();
    if (ec) return fail("read permissions of " + prev.string(), ec);
    fs::permissions(tmp, mode, ec);
    if (ec) return fail("set permissions of " + tmp.string(), ec);
    if (!fileutil::syncPath(tmp))
        return fail("flush " + tmp.string(), error_code(errno, generic_category()));
    fs::rename(tmp, target, ec);
    if (ec) return fail("rename " + tmp.string() + " to " + target.string(), ec);
    // The replacement has happened; a durability warning cannot undo it.
    if (!fileutil::syncPath(target.parent_path(), true)) {
        string why = error_code(errno, generic_category()).message();
        eventLog("[update] rollback warning: directory flush failed: " + why);
    }
    return true;
#endif
}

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
void startUpdateJob(const StartOptions& opt) {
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
    if (g_updateRunning.exchange(true)) return;
    try {
        thread([pipeline = std::move(pipeline)]() {
            struct Finish {
                ~Finish() { g_updateRunning = false; }
            } finish;
            try { pipeline(); }
            catch (const exception& e) { eventLog(string("[update] failed: ") + e.what()); }
            catch (...) { eventLog("[update] failed: unknown exception"); }
        }).detach();
    } catch (...) {
        g_updateRunning = false;
        throw;
    }
}

} // namespace startimpl
