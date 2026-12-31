// anchorbolt start: the remote update pipeline.
#include "StartInternal.h"

using namespace std;
using namespace tc;

namespace startimpl {

namespace {
mutex eventMutex;
vector<SuperviseEvent> pendingEvents;
}

void queueSuperviseEvent(const string& kind, const string& text) {
    lock_guard<mutex> lock(eventMutex);
    pendingEvents.push_back({kind, text});
}

vector<SuperviseEvent> takeSuperviseEvents() {
    lock_guard<mutex> lock(eventMutex);
    vector<SuperviseEvent> events;
    events.swap(pendingEvents);
    return events;
}

int64_t updateWaitSec(int graceSec) {
    return max<int64_t>(kUpdateWaitMinSec, 2 * int64_t(graceSec));
}

FirstRunDecision firstRunDecision(bool pending, bool healthy, FirstRunEnd end, bool backupMade) {
    if (!pending || healthy) return FirstRunDecision::Nothing;
    if (end == FirstRunEnd::Restarted || end == FirstRunEnd::RebootFailed)
        return FirstRunDecision::Pending;
    return backupMade ? FirstRunDecision::Rollback : FirstRunDecision::NoBackup;
}

BinaryBackup keepCurrentBinaryWindows(const fs::path& binary, const RollbackRename& rename) {
    fs::path prev = binary.string() + ".prev", aside = prev.string() + ".old";
    error_code ec;
    auto current = fs::status(binary, ec); // follows links, including a missing target
    if (ec == errc::no_such_file_or_directory || (!ec && !fs::exists(current)))
        return {BackupStatus::NothingToKeep, ""};
    if (ec) return {BackupStatus::Failed, ec.message()};
    if (!fs::is_regular_file(current))
        return {BackupStatus::Failed, make_error_code(errc::invalid_argument).message()};
    auto occupied = [&](const fs::path& path) {
        auto status = fs::symlink_status(path, ec);
        if (ec == errc::no_such_file_or_directory) ec.clear();
        return fs::exists(status);
    };
    bool hadPrev = occupied(prev);
    if (ec) return {BackupStatus::Failed, ec.message()};
    if (hadPrev) {
        for (unsigned n = 1; occupied(aside); ++n) {
            if (ec) return {BackupStatus::Failed, ec.message()};
            aside = prev.string() + ".old." + to_string(n);
        }
        if (ec) return {BackupStatus::Failed, ec.message()};
        rename(prev, aside, ec);
        if (ec) return {BackupStatus::Failed, ec.message()};
    }
    rename(binary, prev, ec);
    if (ec) {
        string reason = ec.message();
        if (hadPrev) {
            error_code recovery;
            rename(aside, prev, recovery);
            if (recovery) reason += "; " + recovery.message();
        }
        return BinaryBackup{BackupStatus::Failed, reason};
    }
    if (hadPrev) fs::remove(aside, ec);
    return {BackupStatus::Kept, ""};
}

void dropCurrentBinary(const fs::path& binary) {
#ifdef _WIN32
    (void)binary;   // its stage made no file
#else
    error_code ec;
    fs::remove(binary.string() + ".prev.new", ec);
#endif
}

BinaryBackup stageCurrentBinary(const fs::path& binary) {
    error_code ec;
    auto current = fs::status(binary, ec); // follows links, including a missing target
    if (ec == errc::no_such_file_or_directory || (!ec && !fs::exists(current)))
        return {BackupStatus::NothingToKeep, ""};
    if (ec) return {BackupStatus::Failed, ec.message()};
    if (!fs::is_regular_file(current))
        return {BackupStatus::Failed, make_error_code(errc::invalid_argument).message()};
#ifndef _WIN32
    fs::path tmp = binary.string() + ".prev.new";
    auto fail = [&](const error_code& error) {
        string reason = error.message();
        error_code cleanup;
        fs::remove(tmp, cleanup);
        return BinaryBackup{BackupStatus::Failed, reason};
    };
    fs::remove(tmp, ec);
    if (ec) return fail(ec);
    fs::copy_file(binary, tmp, fs::copy_options::none, ec);
    if (ec) return fail(ec);
    auto mode = fs::status(binary, ec).permissions();
    if (ec) return fail(ec);
    fs::permissions(tmp, mode, ec);
    if (ec) return fail(ec);
    if (!fileutil::syncPath(tmp)) {
        int error = errno;
        if (error != EINVAL && error != ENOTSUP && error != EOPNOTSUPP)
            return fail(error_code(error, generic_category()));
    }
#endif
    return {BackupStatus::Kept, ""};
}

BinaryBackup commitCurrentBinary(const fs::path& binary) {
#ifdef _WIN32
    return keepCurrentBinaryWindows(binary,
        [](const fs::path& from, const fs::path& to, error_code& ec) {
            if (MoveFileW(from.c_str(), to.c_str())) ec.clear();
            else ec = error_code(GetLastError(), system_category());
        });
#else
    fs::path prev = binary.string() + ".prev", tmp = prev.string() + ".new";
    fs::path directory = binary.parent_path().empty() ? fs::path(".") : binary.parent_path();
    error_code ec;
    fs::rename(tmp, prev, ec);
    if (ec) return {BackupStatus::Failed, ec.message()};
    // The rename committed the backup. A later flush cannot undo that rename.
    if (!fileutil::syncPath(directory, true))
        eventLog("[update] backup warning: directory flush failed: " +
                 error_code(errno, generic_category()).message());
    return {BackupStatus::Kept, ""};
#endif
}

bool moveBinaryAsideWindows(const fs::path& binary, string& reason, const RollbackRename& rename) {
    reason.clear();
    fs::path old = binary.string() + ".old";
    error_code ec;
    fs::remove(old, ec);   // one that stays makes the next rename fail
    ec.clear();
    rename(binary, old, ec);
    if (ec) reason = "rename binary to " + old.string() + ": " + ec.message();
    return !ec;
}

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
    if (!moveBinaryAsideWindows(binary, reason, rename)) return false;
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

// Quote a path for the shell: cmd.exe wants double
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

// The first line of what git said, at most 63 bytes: it goes into every
// heartbeat and into event texts.
string commitName(string out) {
    out.resize(min(out.size(), min(out.find_first_of("\r\n"), (size_t)63)));
    while (!out.empty() && isspace((unsigned char)out.back())) out.pop_back();
    return out;
}

// Current commit of the project (short hash), for the fleet dashboard —
// "which app runs which version" at a glance. Empty if not a git checkout.
string gitHash(const string& projectDir) {
    if (projectDir.empty()) return "";
    string out;
#ifdef _WIN32
    // In a hidden console of its own and with a limit: a child in the console
    // of start waits without end when the window's host is gone, and this runs
    // before every start of the app.
    if (sysutil::runLimited("git -C " + quotePath(projectDir) + " rev-parse --short HEAD 2>nul", 5, out) != 0)
        return "";
#else
    string cmd = "git -C " + quotePath(projectDir) + " rev-parse --short HEAD 2>/dev/null";
    FILE* f = popen(cmd.c_str(), "r");
    if (!f) return "";
    char buf[64] = {};
    if (fgets(buf, sizeof(buf), f)) out = buf;
    pclose(f);
#endif
    return commitName(out);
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
UpdateStart startUpdateJob(const StartOptions& opt) {
    struct BackupResult {
        mutex mu;
        condition_variable cv;
        bool done = false;
        bool released = false; // only the update thread reads or writes this
        string reason;
    };
    auto result = make_shared<BackupResult>();
    auto failureText = [](const string& reason) {
        return "update not started: the current binary could not be kept (" + reason + "). Nothing was changed.";
    };
    auto pipeline = [opt, result, failureText](bool waiting, chrono::steady_clock::time_point waitBegan) {
        auto stopping = []() { return g_stop || g_updateEnd; };
        if (waiting) eventLog("[update] waiting for the first-run check of the last update");
        auto waitSec = updateWaitSec(opt.graceSec);
        if (const char* value = getenv("ANCHORBOLT_TEST_UPDATE_WAIT_SEC")) {
            char* end = nullptr;
            long n = strtol(value, &end, 10);
            if (end != value && !*end && n >= 1 && n <= 600) waitSec = n;
        }
        // Test hook: delay the backup while keeping stop responsive.
        if (const char* value = getenv("ANCHORBOLT_TEST_BACKUP_DELAY_MS")) {
            char* end = nullptr;
            long n = strtol(value, &end, 10);
            if (end != value && !*end && n > 0 && n <= 60000) {
                auto until = chrono::steady_clock::now() + chrono::milliseconds(n);
                while (!stopping() && chrono::steady_clock::now() < until)
                    this_thread::sleep_for(chrono::milliseconds(10));
            }
        }
        BinaryBackup backup;
        bool keepPrevious = false, committed = false;
#ifdef _WIN32
        bool movedAside = false;
#else
        uintmax_t originalSize = 0;
        fs::file_time_type originalTime{};
        bool originalKnown = false;
#endif
        string waitLimit;
        struct StagedBackup {
            const string& binary;
            bool pending = false;
            void drop() {
                if (!pending) return;
                lock_guard<mutex> binaryLock(g_updateBinaryMutex);
                dropCurrentBinary(binary);
                pending = false;
            }
            ~StagedBackup() { drop(); }
        } staged{opt.runPath};
        // Called with the binary lock held.
        auto commitBackup = [&]() {
#ifdef _WIN32
            if (keepPrevious) {
                string reason;
                movedAside = moveBinaryAsideWindows(opt.runPath, reason,
                    [](const fs::path& from, const fs::path& to, error_code& ec) { fs::rename(from, to, ec); });
                if (!movedAside) eventLog("[update] could not move the current binary aside: " + reason);
            }
#endif
            if (!keepPrevious && backup.status == BackupStatus::Kept)
                backup = commitCurrentBinary(opt.runPath);
            if (backup.status == BackupStatus::Failed) return;
            staged.pending = false;
            committed = true;
#ifndef _WIN32
            error_code ec;
            originalSize = fs::file_size(opt.runPath, ec);
            if (!ec) {
                originalTime = fs::last_write_time(opt.runPath, ec);
                originalKnown = !ec;
            }
#endif
#ifdef _WIN32
            if (movedAside || (!keepPrevious && backup.status == BackupStatus::Kept)) {
                lock_guard<mutex> lock(g_updateMutex);
                g_updateBinaryAway = true;
            }
#endif
            if (!keepPrevious) {
                lock_guard<mutex> lock(g_updateMutex);
                // An earlier check stays pending; .prev no longer belongs to it.
                g_updateBackupMade = false;
            }
        };
        auto putBack = [&]() {
            if (!committed || backup.status != BackupStatus::Kept) return;
            lock_guard<mutex> binaryLock(g_updateBinaryMutex);
            error_code ec;
#ifdef _WIN32
            if (keepPrevious) {
                if (movedAside) {
                    fs::rename(opt.runPath + ".old", opt.runPath, ec);
                    eventLog(ec ? "[update] the previous binary could not be put back: " + ec.message() :
                                  "[update] the previous binary was put back");
                }
                return;
            }
#else
            if (fs::exists(opt.runPath, ec) && originalKnown) {
                auto size = fs::file_size(opt.runPath, ec);
                if (!ec && size == originalSize) {
                    auto time = fs::last_write_time(opt.runPath, ec);
                    if (!ec && time == originalTime) return;
                }
            }
#endif
            string reason;
            if (restorePreviousBinary(opt.runPath, reason))
                eventLog("[update] the previous binary was put back");
            else eventLog("[update] the previous binary could not be put back: " + reason);
        };
        auto stopped = [&](const string& cmd = "", bool left = false) {
            eventLog("[update] stopped: start is ending" +
                     (cmd.empty() ? string() : (left ? "; a program of the step is still running: " : "; the step was ended: ") + cmd));
            g_updateFailed = true;
            putBack();
        };
        {
            unique_lock<mutex> binaryLock(g_updateBinaryMutex, defer_lock);
            for (;;) {
                if (waiting && stopping()) {
                    eventLog("[update] stopped while waiting for the first-run check of the last update");
                    return;
                }
                if (waiting) (void)binaryLock.try_lock();
                else binaryLock.lock();
                if (binaryLock.owns_lock()) {
                    lock_guard<mutex> lock(g_updateMutex);
                    if (g_updateWaitCancelled) {
                        eventLog("[update] cancelled by a Roll back before it began");
                        queueSuperviseEvent("note", "the waiting update was cancelled by a Roll back before it began");
                        return;
                    }
                    bool restarts = g_updateWaitRestarts >= kUpdateWaitRestarts;
                    bool expired = chrono::steady_clock::now() - waitBegan >= chrono::seconds(waitSec);
                    if (!waiting || (!g_rebootPending &&
                        (!g_updateCheckOpen || g_updateRestoreFailed || restarts || expired))) {
                        g_updateWaiting = false;
                        keepPrevious = g_updateRestoreFailed || (waiting && g_updateCheckOpen);
                        if (keepPrevious && !g_updateRestoreFailed)
                            waitLimit = restarts ? to_string(kUpdateWaitRestarts) + " restarts" :
                                waitSec % 60 == 0 ? to_string(waitSec / 60) + " minutes" : to_string(waitSec) + " seconds";
                        break;
                    }
                }
                if (binaryLock.owns_lock()) binaryLock.unlock();
                this_thread::sleep_for(chrono::milliseconds(10));
            }
            if (!waitLimit.empty()) {
                string text = "the update went on without a new backup: the first-run check of the last update was still open after " + waitLimit;
                eventLog(text);
                queueSuperviseEvent("note", text);
            } else if (waiting) eventLog("[update] the check of the last update is over; going on");
            if (keepPrevious && waitLimit.empty())
                eventLog("[update] the previous binary is kept as it is: the current one did not pass its first run");
            if (stopping()) { binaryLock.unlock(); stopped(); return; }
            staged.pending = !keepPrevious;
            backup = keepPrevious ? BinaryBackup{BackupStatus::Kept, ""} : stageCurrentBinary(opt.runPath);
            if (opt.updateCustom && !stopping() && backup.status != BackupStatus::Failed) commitBackup();
        }
        const string& reason = backup.reason;
        if (backup.status == BackupStatus::NothingToKeep)
            eventLog("[update] there is no current binary to keep; an existing previous one stays");
        {
            lock_guard<mutex> lock(result->mu);
            if (backup.status == BackupStatus::Failed) {
                staged.drop();
                string text = failureText(reason);
                eventLog(text);
                queueSuperviseEvent("alert", text);
                result->released = true;
                lock_guard<mutex> stateLock(g_updateMutex);
                g_updateRunning = false;
            }
            result->reason = reason;
            result->done = true;
        }
        result->cv.notify_one();
        if (backup.status == BackupStatus::Failed) return;
        if (stopping()) { stopped(); return; }
#ifdef _WIN32
        _putenv_s("GIT_TERMINAL_PROMPT", "0");  // never hang on a credential prompt
#else
        setenv("GIT_TERMINAL_PROMPT", "0", 1);  // never hang on a credential prompt
#endif
        eventLog("[update] started (" + to_string(opt.updateCmds.size()) +
                         " steps in " + opt.projectDir + ")");
        string gitBefore = gitHash(opt.projectDir);

        bool ok = true;
        for (size_t i = 0; i < opt.updateCmds.size(); ++i) {
            if (stopping()) { stopped(); return; }
            const string& cmd = opt.updateCmds[i];
            eventLog("[update] $ " + cmd);
#ifdef _WIN32
            string full = "cd /d " + quotePath(opt.projectDir) + " && (" + cmd + ") 2>&1";
#else
            string full = "cd " + quotePath(opt.projectDir) + " && (" + cmd + ") 2>&1";
#endif
            auto step = sysutil::runStep(full, stopping,
                [](const string& line) { eventLog("[update] " + line); });
            if (step.end == sysutil::StepResult::Stopped) { stopped(cmd, step.left); return; }
            if (step.end == sysutil::StepResult::NotStarted) {
                eventLog("[update] FAILED to launch: " + cmd);
                ok = false;
                break;
            }
            int code = step.code;
            if (code != 0) {
                // A shared stop signal can end the step before start observes it.
                auto until = chrono::steady_clock::now() + chrono::milliseconds(500);
                while (!stopping() && chrono::steady_clock::now() < until)
                    this_thread::sleep_for(chrono::milliseconds(10));
                if (stopping()) { stopped(cmd); return; }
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
            // in case" costs seconds and touches nothing. After a rollback the
            // binary is not the one this commit built, so it is built again.
            if (i == 0 && !opt.updateCustom && (!keepPrevious || !waitLimit.empty()) &&
                backup.status == BackupStatus::Kept) {
                string gitAfter = gitHash(opt.projectDir);
                bool rolledBack;
                {
                    lock_guard<mutex> lock(g_updateMutex);
                    rolledBack = g_updateRolledBack;
                }
                bool same = !gitAfter.empty() && gitAfter == gitBefore;
                if (same && rolledBack)
                    eventLog("[update] nothing new in the project (" + gitAfter +
                             "), but the binary was rolled back: building again");
                else if (same && g_updateFailed)
                    eventLog("[update] nothing new in the project (" + gitAfter +
                             "), but the last update failed: building again");
                else if (same) {
                    eventLog("[update] already up to date (" + gitAfter +
                                     "); nothing to do, app keeps running");
                    return;
                }
            }
            if (i == 0 && !opt.updateCustom) {
                unique_lock<mutex> binaryLock(g_updateBinaryMutex);
                if (stopping()) {
                    binaryLock.unlock();
                    stopped();
                    return;
                }
                commitBackup();
                if (backup.status == BackupStatus::Failed) {
                    string text = "update stopped: the current binary could not be kept (" +
                                  backup.reason + "). The build did not run.";
                    eventLog(text);
                    queueSuperviseEvent("alert", text);
                    ok = false;
                    break;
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
                ok = false;
            }
        }
        if (ok) {
            g_updateFailed = false;
            eventLog("[update] pipeline succeeded; restarting onto the new binary");
            lock_guard<mutex> lock(g_updateMutex);
            ++g_updateGeneration;
            // A kept backup counts only if the last update had made one.
            if (!keepPrevious) g_updateBackupMade = backup.status == BackupStatus::Kept;
            g_updateCheckOpen = true;
            g_updateRestoreFailed = false;
            g_updateRolledBack = false;
            g_updateBinaryAway = false;
            g_updateVerify = true;
            g_restartRequested = true;
        } else {
            g_updateFailed = true;
            putBack();
        }
    };
    bool waiting;
    chrono::steady_clock::time_point waitBegan;
    {
        lock_guard<mutex> lock(g_updateMutex);
        if (g_rebootPending) return {false, "a reboot is in progress; try again after it"};
        if (g_updateRunning.exchange(true)) return {false, "an update is already running"};
        waiting = g_updateWaiting = g_updateCheckOpen && !g_updateRestoreFailed;
        g_updateWaitRestarts = 0;
        g_updateWaitCancelled = false;
        waitBegan = chrono::steady_clock::now();
    }
    try {
        thread([pipeline = std::move(pipeline), result, failureText, waiting, waitBegan]() {
            struct Finish {
                BackupResult& result;
                ~Finish() {
                    if (!result.released) {
                        lock_guard<mutex> lock(g_updateMutex);
                        g_updateBinaryAway = false;
                        g_updateWaiting = false;
                        g_updateRunning = false;
                    }
                }
            } finish{*result};
            auto failed = [&](const string& reason, const string& detail) {
                lock_guard<mutex> lock(result->mu);
                if (!result->done) {
                    result->reason = reason;
                    string text = failureText(reason);
                    eventLog(text);
                    queueSuperviseEvent("alert", text);
                    result->released = true;
                    {
                        lock_guard<mutex> stateLock(g_updateMutex);
                        g_updateWaiting = false;
                        g_updateRunning = false;
                    }
                    result->done = true;
                    result->cv.notify_one();
                } else eventLog("[update] failed: " + detail);
            };
            try { pipeline(waiting, waitBegan); }
            catch (const system_error& e) { failed(e.code().message(), e.what()); }
            catch (const exception& e) { failed(make_error_code(errc::io_error).message(), e.what()); }
            catch (...) { failed(make_error_code(errc::io_error).message(), "unknown exception"); }
        }).detach();
    } catch (...) {
        lock_guard<mutex> lock(g_updateMutex);
        g_updateWaiting = false;
        g_updateRunning = false;
        throw;
    }
    if (waiting)
        return {true, "update started: it waits for the first-run check of the last update - progress streams into the log"};
    unique_lock<mutex> lock(result->mu);
    auto until = chrono::steady_clock::now() + chrono::seconds(10);
    while (!result->done && !(g_stop || g_updateEnd) && chrono::steady_clock::now() < until)
        result->cv.wait_for(lock, chrono::milliseconds(100));
    if (!result->done)
        return {true, "update started: keeping the current binary first - progress streams into the log"};
    if (!result->reason.empty()) return {false, failureText(result->reason)};
    return {true, "update started - progress streams into the log; the app restarts only if the build succeeds"};
}

} // namespace startimpl
