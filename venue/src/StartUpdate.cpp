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

// Windows scanners can briefly hold a file across a rename.
static void renameBinary(const fs::path& from, const fs::path& to, error_code& ec) {
#ifdef _WIN32
    auto until = chrono::steady_clock::now() + chrono::seconds(2);
    for (;;) {
        fs::rename(from, to, ec);
        if (!ec || (ec.value() != ERROR_ACCESS_DENIED && ec.value() != ERROR_SHARING_VIOLATION) ||
            chrono::steady_clock::now() >= until) return;
        this_thread::sleep_for(chrono::milliseconds(20));
    }
#else
    fs::rename(from, to, ec);
#endif
}

static bool copyBinary(const fs::path& source, const fs::path& tmp, string& reason, bool restoring) {
    error_code ec;
    auto fail = [&](const string& operation, const error_code& error) {
        reason = (restoring ? operation + ": " : "") + error.message();
        error_code cleanup;
        fs::remove(tmp, cleanup);
        if (restoring && cleanup) reason += "; remove " + tmp.string() + ": " + cleanup.message();
        return false;
    };
    // Remove stale links rather than copying through them.
    fs::remove(tmp, ec);
    if (ec) return fail("remove " + tmp.string(), ec);
    fs::copy_file(source, tmp, fs::copy_options::none, ec);
    if (ec) return fail("copy " + source.string(), ec);
    auto mode = fs::status(source, ec).permissions();
    if (ec) return fail("read permissions of " + source.string(), ec);
    fs::permissions(tmp, mode, ec);
    if (ec) return fail("set permissions of " + tmp.string(), ec);
    // Best effort: a build tool then sees a restored binary as old as it is
    // and links again.
    auto time = fs::last_write_time(source, ec);
    if (!ec) fs::last_write_time(tmp, time, ec);
#ifdef _WIN32
    HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(file);   // best effort
        CloseHandle(file);
    }
#else
    if (!fileutil::syncPath(tmp)) {
        int error = errno;
        if (restoring || (error != EINVAL && error != ENOTSUP && error != EOPNOTSUPP))
            return fail("flush " + tmp.string(), error_code(error, generic_category()));
    }
#endif
    return true;
}

void dropCurrentBinary(const fs::path& binary) {
    error_code ec;
    fs::remove(binary.string() + ".prev.new", ec);
}

BinaryBackup stageCurrentBinary(const fs::path& binary) {
    error_code ec;
    auto current = fs::status(binary, ec); // follows links, including a missing target
    if (ec == errc::no_such_file_or_directory || (!ec && !fs::exists(current)))
        return {BackupStatus::NothingToKeep, ""};
    if (ec) return {BackupStatus::Failed, ec.message()};
    if (!fs::is_regular_file(current))
        return {BackupStatus::Failed, make_error_code(errc::invalid_argument).message()};
    string reason;
    if (!copyBinary(binary, binary.string() + ".prev.new", reason, false))
        return {BackupStatus::Failed, reason};
    return {BackupStatus::Kept, ""};
}

BinaryBackup commitCurrentBinary(const fs::path& binary) {
    fs::path prev = binary.string() + ".prev", tmp = prev.string() + ".new";
    fs::path directory = binary.parent_path().empty() ? fs::path(".") : binary.parent_path();
    error_code ec;
    renameBinary(tmp, prev, ec);
    if (ec) return {BackupStatus::Failed, ec.message()};
    // The rename committed the backup. A later flush cannot undo that rename.
    if (!fileutil::syncPath(directory, true))
        eventLog("[update] backup warning: directory flush failed: " +
                 error_code(errno, generic_category()).message());
    return {BackupStatus::Kept, ""};
}

bool replaceRunningBinary(const fs::path& tmp, const fs::path& target, string& reason,
                          const RollbackRename& rename) {
    reason.clear();
    fs::path old = target.string() + ".old";
    error_code ec;
    bool exists = fs::exists(target, ec);
    if (ec) { reason = "inspect " + target.string() + ": " + ec.message(); return false; }
    if (exists) {
        fs::remove(old, ec);   // one that stays makes the rename fail
        rename(target, old, ec);
        if (ec) { reason = "rename binary to " + old.string() + ": " + ec.message(); return false; }
    }
    rename(tmp, target, ec);
    if (ec) {
        reason = "rename " + tmp.string() + " to binary: " + ec.message();
        if (exists) {
            error_code recovery;
            rename(old, target, recovery);
            if (recovery)
                reason += "; restoring binary from " + old.string() + " also failed: " +
                          recovery.message() + "; binary remains at " + old.string();
        }
        return false;
    }
    fs::remove(old, ec);   // a running executable can stay until the next replacement
    return true;
}

bool restorePreviousBinary(const fs::path& binary, string& reason, const fs::path& from) {
    reason.clear();
    error_code ec;
#ifdef _WIN32
    fs::path target = binary;
    // The same refusal as below, also before the temp name is touched.
    if (!target.has_filename() || fs::is_directory(target, ec)) {
        reason = "resolve " + binary.string() + ": the path leads to a directory";
        return false;
    }
#else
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
#endif
    fs::path prev = from.empty() ? fs::path(binary.string() + ".prev") : from;
    fs::path tmp = target.string() + ".rollback";
    if (!copyBinary(prev, tmp, reason, true)) return false;
#ifdef _WIN32
    bool replaced = replaceRunningBinary(tmp, target, reason, renameBinary);
#else
    fs::rename(tmp, target, ec);
    bool replaced = !ec;
    if (ec) reason = "rename " + tmp.string() + " to " + target.string() + ": " + ec.message();
#endif
    if (!replaced) {
        fs::remove(tmp, ec);
        if (ec) reason += "; remove " + tmp.string() + ": " + ec.message();
        return false;
    }
    // The replacement has happened; a durability warning cannot undo it.
    if (!fileutil::syncPath(target.parent_path(), true)) {
        string why = error_code(errno, generic_category()).message();
        eventLog("[update] rollback warning: directory flush failed: " + why);
    }
    return true;
}

// --- remote update -------------------------------------------------------------
// Dashboard-triggered deploy: stage the current binary, pull with the app
// running, then stop it for the build. Keep the backup as <binary>.prev and
// start the result after every step succeeds. A failed build restores the
// previous binary; a new binary that fails its first run rolls back too.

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

// Under g_updateMutex. A restart that was asked for meanwhile happens now.
static void updateOver() {
    if (g_updateRestart.exchange(false)) g_restartRequested = true;
    g_updateCanEnd = false;
    g_updateWaiting = false;
    g_updateHold = false;
    g_updateRunning = false;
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
        optional<pair<uint64_t, int64_t>> before;
        bool markerWritten = false, appStopped = false;
        bool stepLeft = false;
        string gitBefore, gitAfter;
        optional<chrono::steady_clock::time_point> began;
        enum class EndUpdate { No, StartEnds, Restart, Limit };
        auto endUpdate = [&]() {
            if (stopping()) return EndUpdate::StartEnds;
            if (g_updateRestart) return EndUpdate::Restart;
            if (began && opt.updateTimeoutSec > 0 &&
                chrono::steady_clock::now() - *began >= chrono::seconds(opt.updateTimeoutSec))
                return EndUpdate::Limit;
            return EndUpdate::No;
        };
        auto limitText = [&]() {
            return opt.updateTimeoutSec % 60 == 0 ? to_string(opt.updateTimeoutSec / 60) + " min" :
                to_string(opt.updateTimeoutSec) + " s";
        };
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
        // Called with the app down and the binary lock held.
        auto commitBackup = [&]() {
            if (!keepPrevious && backup.status == BackupStatus::Kept)
                backup = commitCurrentBinary(opt.runPath);
            if (backup.status == BackupStatus::Failed) return;
            staged.pending = false;
            committed = true;
            before = binaryStamp(opt.runPath);
            if (!keepPrevious) {
                lock_guard<mutex> lock(g_updateMutex);
                // An earlier check stays pending; .prev no longer belongs to it.
                g_updateBackupMade = false;
            }
        };
        enum class PutBack { Running, Restored, Unchanged, NoBackup, Failed };
        auto stateText = [](PutBack state) -> string {
            switch (state) {
                case PutBack::Running: return "the app keeps running";
                case PutBack::Restored: return "the previous binary was put back and the app is started again";
                case PutBack::Unchanged: return "the app is started again on the previous binary";
                case PutBack::NoBackup: return "there is no previous binary";
                case PutBack::Failed: return "the previous binary could not be put back";
            }
            return "";
        };
        auto putBack = [&]() {
            if (!committed) return PutBack::Unchanged;
            lock_guard<mutex> binaryLock(g_updateBinaryMutex);
            if (foundBinary(opt.runPath, before) == FoundBinary::Same) return PutBack::Unchanged;
            if (backup.status != BackupStatus::Kept) return PutBack::NoBackup;
            string reason;
            if (!restorePreviousBinary(opt.runPath, reason)) {
                eventLog("[update] the previous binary could not be put back: " + reason);
                return PutBack::Failed;
            }
            eventLog("[update] the previous binary was put back");
            if (keepPrevious) {
                lock_guard<mutex> lock(g_updateMutex);
                ++g_updateGeneration;
                g_updateVerify = false;
                g_updateBackupMade = false;
                g_updateCheckOpen = false;
                g_updateRestoreFailed = false;
                g_updateRolledBack = true;
            }
            return PutBack::Restored;
        };
        // A pull that changed nothing leaves the previous check or failure intact.
        auto beforeBuild = [&](bool unchanged) {
            if (!unchanged) { markUpdateFailed(); return; }
            bool checking, kept;
            {
                lock_guard<mutex> lock(g_updateMutex);
                checking = g_updateCheckOpen;
                kept = g_updateBackupMade;
            }
            if (checking && !g_updateFailed) {
                setUpdateMarker({opt.runPath, UpdatePhase::Checking, kept, nullopt, gitBefore, gitAfter});
                bool open;   // the check can have ended meanwhile
                { lock_guard<mutex> lock(g_updateMutex); open = g_updateCheckOpen; }
                if (!open) closeUpdateCheck();
            } else if (!g_updateFailed) clearUpdateMarker();
            // Looked at last: a binary can also be put back during the pull.
            if (g_updateFailed)
                setUpdateMarker({opt.runPath, UpdatePhase::Failed, false, nullopt, gitBefore, gitAfter});
        };
        auto endFailed = [&]() {
            if (!markerWritten) return appStopped ? PutBack::Unchanged : PutBack::Running;
            if (!appStopped) {
                string now = gitHash(opt.projectDir);
                beforeBuild(!stepLeft && now == gitBefore);
                return PutBack::Running;
            }
            g_updateFailed = true;
            PutBack state;
            try { state = putBack(); }
            catch (const exception& e) {
                eventLog(string("[update] the previous binary could not be put back: ") + e.what());
                return PutBack::Failed;
            } catch (...) {
                eventLog("[update] the previous binary could not be put back: unknown exception");
                return PutBack::Failed;
            }
            if (state != PutBack::Failed) markUpdateFailed();
            return state;
        };
        // putBack logs the other two states.
        auto failed = [&]() {
            const PutBack state = endFailed();
            if (state == PutBack::Unchanged)
                eventLog("[update] the binary is still the one from before the update");
            if (state == PutBack::NoBackup)
                eventLog("[update] there is no previous binary to put back");
            return state;
        };
        auto alert = [&](const string& text, PutBack state, bool exception = false) {
            if (!stopping()) queueSuperviseEvent("alert", text + "; " + stateText(state) +
                (exception ? ". The reason is in the log" : ". The output is in the log"));
        };
        auto stopped = [&](const string& cmd = "", bool left = false) {
            stepLeft = left;
            auto end = endUpdate();
            string why = end == EndUpdate::Limit ? "stopped after " + limitText() + " (--update-timeout)" :
                end == EndUpdate::Restart ? "stopped: a restart was requested" : "stopped: start is ending";
            if (!cmd.empty())
                why += (left ? "; a program of the step may still be running: " : "; the step was ended: ") + cmd;
            eventLog("[update] " + why);
            auto state = failed();
            if (end == EndUpdate::Limit) alert("update stopped after " + limitText(), state);
            if (end == EndUpdate::Restart) {
                const string text = "update ended by a restart request";
                if (state == PutBack::NoBackup || state == PutBack::Failed) alert(text, state);
                else if (!stopping()) queueSuperviseEvent("update", text + "; " +
                    (state == PutBack::Running ? "the app is restarted" : stateText(state)));
            }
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
                        g_updateCanEnd = true;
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
                updateOver();
            }
            result->reason = reason;
            result->done = true;
        }
        result->cv.notify_one();
        if (backup.status == BackupStatus::Failed) return;
        try {
            if (endUpdate() != EndUpdate::No) { stopped(); return; }
#ifdef _WIN32
            _putenv_s("GIT_TERMINAL_PROMPT", "0");  // never hang on a credential prompt
#else
            setenv("GIT_TERMINAL_PROMPT", "0", 1);  // never hang on a credential prompt
#endif
            began = chrono::steady_clock::now();
            eventLog("[update] started (" + to_string(opt.updateCmds.size()) +
                     " steps in " + opt.projectDir + ")");
            gitBefore = gitHash(opt.projectDir);
            if (endUpdate() != EndUpdate::No) { stopped(); return; }
            if (!opt.updateCustom) {
                error_code ec;
                bool kept = backup.status == BackupStatus::Kept || fs::is_regular_file(opt.runPath + ".prev", ec);
                setUpdateMarker({opt.runPath, UpdatePhase::Pulling, kept, binaryStamp(opt.runPath), gitBefore, ""});
                markerWritten = true;
            }
            auto beginBuild = [&]() {
                if (endUpdate() != EndUpdate::No) { stopped(); return false; }
                gitAfter = gitHash(opt.projectDir);
                if (endUpdate() != EndUpdate::No) { stopped(); return false; }
                eventLog("[update] stopping the app for the build");
                queueSuperviseEvent("update", (gitAfter.empty() ? string("update") : "update to " + gitAfter) +
                                   ": app stopped for the build");
                appStopped = true;
                g_updateHold = true;
                while (!g_updateAppDown && endUpdate() == EndUpdate::No)
                    this_thread::sleep_for(chrono::milliseconds(10));
                if (endUpdate() != EndUpdate::No) { stopped(); return false; }
                unique_lock<mutex> binaryLock(g_updateBinaryMutex);
                if (endUpdate() != EndUpdate::No) { binaryLock.unlock(); stopped(); return false; }
                commitBackup();
                if (backup.status == BackupStatus::Failed) {
                    string text = "update stopped: the current binary could not be kept (" +
                                  backup.reason + "). The build did not run.";
                    eventLog(text);
                    queueSuperviseEvent("alert", text);
                    markUpdateFailed();
                    return false;
                }
                setUpdateMarker({opt.runPath, UpdatePhase::Building, backup.status == BackupStatus::Kept,
                                 before, gitBefore, gitAfter});
                markerWritten = true;
                return true;
            };
            if (opt.updateCustom && !beginBuild()) return;

            int throwAfter = 0;
            if (const char* value = getenv("ANCHORBOLT_TEST_UPDATE_THROW")) {
                char* end = nullptr;
                long n = strtol(value, &end, 10);
                if (end != value && !*end && n >= 1 && n <= 99) throwAfter = (int)n;
            }
            for (size_t i = 0; i < opt.updateCmds.size(); ++i) {
                if (endUpdate() != EndUpdate::No) { stopped(); return; }
                const string& cmd = opt.updateCmds[i];
                eventLog("[update] $ " + cmd);
#ifdef _WIN32
                string full = "cd /d " + quotePath(opt.projectDir) + " && (" + cmd + ") 2>&1";
#else
                string full = "cd " + quotePath(opt.projectDir) + " && (" + cmd + ") 2>&1";
#endif
                auto step = sysutil::runStep(full, [&] { return endUpdate() != EndUpdate::No; },
                    [](const string& line) { eventLog("[update] " + line); });
                stepLeft = step.left;
                if (throwAfter == (int)i + 1) throw runtime_error("test");
                if (step.end == sysutil::StepResult::Stopped || endUpdate() != EndUpdate::No) {
                    stopped(cmd, step.left);
                    return;
                }
                if (step.end == sysutil::StepResult::NotStarted) {
                    eventLog("[update] FAILED to launch: " + cmd);
                    alert("update failed at step " + to_string(i + 1) + " (it could not be started)", failed());
                    return;
                }
                if (step.code != 0) {
                    // A shared stop signal can end the step before start observes it.
                    auto until = chrono::steady_clock::now() + chrono::milliseconds(500);
                    while (endUpdate() == EndUpdate::No && chrono::steady_clock::now() < until)
                        this_thread::sleep_for(chrono::milliseconds(10));
                    if (endUpdate() != EndUpdate::No) { stopped(cmd, step.left); return; }
                    eventLog("[update] update FAILED (exit " + to_string(step.code) + "): " + cmd +
                             (appStopped ? "" : " - the app keeps running"));
                    alert("update failed at step " + to_string(i + 1) + " (exit " + to_string(step.code) + ")", failed());
                    return;
                }
                // Smart skip, DEFAULT pipeline only (there step 1 IS the pull; a
                // custom pipeline makes no such promise, so it always runs fully
                // and restarts): if the pull brought nothing new, stop here —
                // no regeneration, no rebuild, no restart. Pressing Update "just
                // in case" costs seconds and touches nothing. After a rollback the
                // binary is not the one this commit built, so it is built again.
                if (i == 0 && !opt.updateCustom && (!keepPrevious || !waitLimit.empty()) &&
                    backup.status == BackupStatus::Kept) {
                    gitAfter = gitHash(opt.projectDir);
                    if (endUpdate() != EndUpdate::No) { stopped(cmd, step.left); return; }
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
                        eventLog("[update] already up to date (" + gitAfter + "); nothing to do, app keeps running");
                        beforeBuild(true);
                        return;
                    }
                }
                if (i == 0 && !opt.updateCustom && !beginBuild()) return;
            }
            if (endUpdate() != EndUpdate::No) { stopped(); return; }
            if (foundBinary(opt.runPath, before) == FoundBinary::Missing) {
                // A "successful" pipeline that produced no binary (custom
                // pipeline oddity): nothing to start.
                eventLog("[update] pipeline produced no binary at " + opt.runPath);
                alert("update failed: there is no binary after the last step", failed());
                return;
            }
            bool kept, ended;
            {
                lock_guard<mutex> lock(g_updateMutex);
                ended = g_updateRestart;
                g_updateCanEnd = false;   // from here on the new binary is started
                kept = keepPrevious ? g_updateBackupMade : backup.status == BackupStatus::Kept;
            }
            if (ended) { stopped(); return; }
            setUpdateMarker({opt.runPath, UpdatePhase::Checking, kept, nullopt, gitBefore, gitAfter});
            g_updateFailed = false;
            eventLog("[update] pipeline succeeded; starting the new binary");
            lock_guard<mutex> lock(g_updateMutex);
            ++g_updateGeneration;
            g_updateBackupMade = kept;
            g_updateCheckOpen = true;
            g_updateRestoreFailed = false;
            g_updateRolledBack = false;
            g_updateVerify = true;
        } catch (const exception& e) {
            eventLog(string("[update] failed: ") + e.what());
            alert("update failed: an error in the update itself", failed(), true);
        } catch (...) {
            eventLog("[update] failed: unknown exception");
            alert("update failed: an error in the update itself", failed(), true);
        }
    };
    bool waiting;
    chrono::steady_clock::time_point waitBegan;
    {
        lock_guard<mutex> lock(g_updateMutex);
        if (g_rebootPending) return {false, "a reboot is in progress; try again after it"};
        if (g_updateRunning.exchange(true)) return {false, "an update is already running"};
        waiting = g_updateWaiting = g_updateCheckOpen && !g_updateRestoreFailed;
        g_updateCanEnd = !waiting;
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
                        updateOver();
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
                        updateOver();
                    }
                    result->done = true;
                    result->cv.notify_one();
                } else {
                    eventLog("[update] failed: " + detail);
                }
            };
            try { pipeline(waiting, waitBegan); }
            catch (const system_error& e) { failed(e.code().message(), e.what()); }
            catch (const exception& e) { failed(make_error_code(errc::io_error).message(), e.what()); }
            catch (...) { failed(make_error_code(errc::io_error).message(), "unknown exception"); }
        }).detach();
    } catch (...) {
        lock_guard<mutex> lock(g_updateMutex);
        updateOver();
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
    return {true, "update started - progress streams into the log; the app is stopped only if there is something to build"};
}

} // namespace startimpl
