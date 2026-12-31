// anchorbolt start: app launches, health polls, restarts and the stop record.
#include "StartSupervise.h"
#include "StartProcess.h"
#include "StartRemoteDesktop.h"
#include "AppMcp.h"
#include "FleetPush.h"
#include "CommandChannel.h"
#include "RemoteRefusal.h"

namespace startimpl {
namespace {

const char* stopReasonText(int why) {
    switch (why) {
        case kStopShutdown:       return "system shutdown";
        case kStopSessionEnded:   return "session ended";
        case kStopSessionEnding:  return "session ending";
        case kStopTerminalClosed: return "terminal closed";
        case kStopConsoleClosed:  return "console closed";
        case kStopAsked:          return "asked to close";
        default:                  return "";
    }
}

// Is the operating system going down right now? The reason to stop with, or
// kStopUnknown when it is not. Asked when the app has exited, before respawn,
// and when a stop came without a reason, never per poll.
//   Windows: GetSystemMetrics(SM_SHUTTINGDOWN), which is set for this session
//            at sign-out as well as at shutdown: "session ending". Not after
//            a session end we saw cancelled (until the next query).
//   Linux:   the system manager's own state, `systemctl is-system-running`
//            = "stopping" (set from the moment the shutdown job is queued).
//            No file says so for an immediate shutdown (/run/nologin and
//            /run/systemd/shutdown/scheduled appear only for a scheduled
//            one, and /run/nologin also by hand), and asking over D-Bus
//            would need a D-Bus client; systemctl answers in milliseconds.
//            Found on PATH, bounded by `timeout`; only where systemd runs.
//   macOS:   not detected ("" reason; launchd's SIGTERM still stops cleanly).
StopReason systemGoingDown() {
#ifdef _WIN32
    if (g_sessionEndCancelled) return kStopUnknown;
    return GetSystemMetrics(SM_SHUTTINGDOWN) != 0 ? kStopSessionEnding : kStopUnknown;
#elif defined(__linux__)
    error_code ec;
    if (!fs::exists("/run/systemd/system", ec)) return kStopUnknown;
    string out;
    sysutil::runCapture("timeout 2 systemctl is-system-running", out);   // non-zero unless "running"
    return sysutil::trimWs(out) == "stopping" ? kStopShutdown : kStopUnknown;
#else
    return kStopUnknown;
#endif
}

// Sleep in small slices so SIGINT stays responsive.
void sleepChecked(double sec) {
    auto until = chrono::steady_clock::now() + chrono::duration<double>(sec);
    while (!g_stop && chrono::steady_clock::now() < until) {
        this_thread::sleep_for(chrono::milliseconds(100));
    }
}

// Why the app is started again, and the text the "restart" event gives for it.
enum class RestartCause {
    EndedBySignal, ExitedByItself, Unresponsive, RequestedByCommand, RebootFailed, UpdateOver
};

struct RestartReason {
    RestartCause cause;
    string text;
    bool appEnded() const { return cause == RestartCause::EndedBySignal || cause == RestartCause::ExitedByItself; }
};

RestartReason makeRestartReason(RestartCause cause, const string& how = "",
                                int silentSec = 0, bool addMemory = false) {
    string text;
    switch (cause) {
        case RestartCause::EndedBySignal:
        case RestartCause::ExitedByItself: text = how; break;
        case RestartCause::Unresponsive:
            text = "app unresponsive for " + to_string(silentSec) + "s";
            break;
        case RestartCause::RequestedByCommand: text = "remote restart requested"; break;
        case RestartCause::RebootFailed: text = "reboot failed"; break;
        case RestartCause::UpdateOver: text = "update over"; break;
    }
    if (addMemory) text += " (" + machineMemNote() + ")";
    return {cause, std::move(text)};
}

// The wait before each restart of the app; the last one also serves every
// restart after it.
constexpr array<int, 1> kRestartWaitSec{2};
constexpr int kForkRetrySec = 5;   // before another try when the app could not be forked

// After a reboot that did not happen the shutdown may still be pending: a
// person has to decide at the screen of a program that holds it up. An app
// that ends this soon this often is then started at a slower pace, until a
// run lasts longer.
constexpr int kAfterRebootShortSec = 10, kAfterRebootShortRuns = 3, kAfterRebootWaitSec = 30;

int restartWaitSec(int restarts) {   // counted from 1
    return kRestartWaitSec[min((size_t)(restarts - 1), kRestartWaitSec.size() - 1)];
}

// What lives across the runs of the app.
struct SuperviseState {
    SuperviseInputs& in;
    const StartOptions& opt;
    string& pruneDay;
    int restarts = 0;
    string appGit;   // commit of the last app launched
    uint64_t rollbackFailureGeneration = 0;
    bool afterFailedReboot = false;   // no longer run of the app since
    int shortRuns = 0;                // in a row, counted only then
    // The stop event, once. Recorded (spooled with fsync) and on its way to
    // the server BEFORE the app is stopped and the sinks are flushed: an OS
    // that ends the process part-way through the stop path still finds it.
    bool stopRecorded = false;
    chrono::steady_clock::time_point lastInboxPoll{};

    explicit SuperviseState(SuperviseInputs& inputs)
        : in(inputs), opt(in.opt), pruneDay(in.pruneDay) {}

    // ONE event stream, two audiences: the notification sinks (Slack etc.)
    // and the fleet dashboard (wall badge + event list) get the same events.
    void fireEvent(const string& ev, const string& msg) {
        if (in.notifier) in.notifier->notify(ev, msg);
        if (in.push) in.push->alert(ev, msg);
    }

    void pruneOldLogs() {
        if (in.push) in.push->prune(opt.logKeepDays);
        else g_store->pruneLogs(opt.logKeepDays, {});
    }

    void recordStop() {
        if (stopRecorded) return;
        stopRecorded = true;
        noteStopAsked();   // a signal records no time of its own
        if (g_stopReason.load() == kStopUnknown)   // e.g. SIGTERM from a system going down
            if (StopReason r = systemGoingDown(); r != kStopUnknown) g_stopReason = r;
        string why = stopReasonText(g_stopReason.load());
        string text = "anchorbolt stopped (restarts: " + to_string(restarts) +
                      (why.empty() ? "" : "; " + why) + ")";
        logNotice("anchorbolt") << text;
        eventLog(text);
        fireEvent("stop", text);
    }

    void pollInbox() {
        for (const auto& event : takeSuperviseEvents()) {
            if (event.kind != "note") fireEvent(event.kind, event.text);
            else if (in.push) in.push->alert(event.kind, event.text);
        }
        if (opt.noDisk) return; // Leave even an existing inbox entirely untouched.
        auto now = chrono::steady_clock::now();
        if (now - lastInboxPoll < chrono::seconds(opt.pollSec())) return;
        lastInboxPoll = now;
        try {
            drainMessages(in.inbox, in.notifier, in.push, opt.spoolKeepDays);
        } catch (const exception& e) {
            eventLog(string("[send-message] inbox drain failed: ") + e.what());
        } catch (...) {
            eventLog("[send-message] inbox drain failed: unknown exception");
        }
    }

    // Keep draining during restart/fork/reboot waits too. The same cadence
    // gate serves these waits and the app's main poll loop. A given `wake`
    // is checked each step and ends the wait early: true when it did.
    bool waitWithInbox(double sec, const function<bool()>& wake = {}) {
        auto until = chrono::steady_clock::now() + chrono::duration<double>(sec);
        while (!g_stop && chrono::steady_clock::now() < until) {
            pollInbox();
            if (wake && wake()) return true;
            sleepChecked(min(0.1, chrono::duration<double>(until - chrono::steady_clock::now()).count()));
        }
        if (!g_stop) pollInbox();
        return !g_stop && wake && wake();
    }

    void restart(const optional<RestartReason>& reason) {
        ++restarts;
        const bool slow = afterFailedReboot && shortRuns >= kAfterRebootShortRuns && reason && reason->appEnded();
        const int waitSec = slow ? kAfterRebootWaitSec : restartWaitSec(restarts);
        if (slow && shortRuns == kAfterRebootShortRuns) {
            string msg = "the app ended " + to_string(shortRuns) + " times within " +
                         to_string(kAfterRebootShortSec) + " s after a reboot that did not happen; it is started again every " +
                         to_string(waitSec) + " s until it runs longer";
            logWarning("anchorbolt") << msg;
            eventLog(msg);
            if (in.push) in.push->alert("note", msg);
        }
        logNotice("anchorbolt") << "restarting app (#" << restarts << ") in " << waitSec << "s";
        eventLog("restarting app (#" + to_string(restarts) + ")");
        // What an operator asks for does not wait for the slower pace.
        waitWithInbox(waitSec, [&] { return g_updateHold || (slow && (g_restartRequested || g_rebootRequested)); });
        if (!g_stop)
            if (StopReason r = systemGoingDown(); r != kStopUnknown) requestStop(r);
        // Fire only if we are actually going to respawn — if g_stop arrived
        // during the pause (OS shutdown killed the app first), this was never
        // an incident and only the "stop" event goes out.
        if (!g_stop) {
            fireEvent("restart", !reason || reason->text.empty()
                ? "restarting (#" + to_string(restarts) + ")"
                : reason->text + " - restarting (#" + to_string(restarts) + ")");
        }
    }
};

enum class LaunchResult { Launched, Retry, StopAsked, GaveUp, Failed, CannotStart };
// How one run of the app ended.
enum class RunEnd {
    StopAsked,  // start is to stop; the app still runs
    GaveUp,     // the app cannot run here
    Reboot,     // for a remote reboot
    Update,     // stopped for the build
    Restart     // AppRun::restartReason says why
};
enum class PollStep { Next, Again, Ended };

// One run of the app, from its launch to what follows its end.
struct AppRun {
    SuperviseState& state;
    SuperviseInputs& in;
    const StartOptions& opt;
    Proc proc;
    string appGit;
    bool audit = false;
    uint64_t generation = 0;
    FirstRunEnd firstRunEnd = FirstRunEnd::Exited;
    chrono::steady_clock::time_point bootAt;
    chrono::steady_clock::time_point lastOkAt;  // last healthy reply (watchdog reference point)
    bool healthy = false;    // first successful poll seen: arms the hang watchdog
    bool noHealthNoticed = false;
    chrono::steady_clock::time_point lastSkipNotice{};   // "health poll skipped", once a minute
    string mcpState = "closed";  // reset for each child run
    bool pidWarned = false;  // one-shot port-collision warning
    chrono::steady_clock::time_point lastThumb{};  // epoch -> push right away
    bool toolsKnown = false;     // optional conventions, once discovery succeeds
    int toolsFailures = 0;
    chrono::steady_clock::time_point toolsNextAt{};
    bool hasStatus = false;
    bool hasAlerts = false;
    bool hasControlTools = false; // app exposes input injection (=> control ok)
    // Why this run ended. The "restart" event fires at the actual respawn
    // (not at detection): when an OS shutdown kills the app before us,
    // g_stop arrives during the pre-respawn pause and no phantom incident
    // is recorded — a normal power-off leaves only a quiet "stop".
    optional<RestartReason> restartReason;
    vector<string> imageNames;    // statusImage names from the last status
    cpuusage::Reading cpuLast;    // CPU counters of the last health reply

    explicit AppRun(SuperviseState& supervisor)
        : state(supervisor), in(state.in), opt(in.opt), appGit(state.appGit) {}

    // The first launch after an unfinished first-run check failed: put the
    // previous binary back, once. False: give up as for any other binary.
    bool restoreUnchecked() {
        if (in.firstLaunch != FirstLaunch::UncheckedBackup) return false;
        in.firstLaunch = FirstLaunch::Normal;
        lock_guard<mutex> binaryLock(g_updateBinaryMutex);
        // A cut from here on is found as a build to undo.
        setUpdatePhase(UpdatePhase::Building, true);
        string reason;
        bool restored = false;
        try { restored = restorePreviousBinary(opt.runPath, reason); }
        catch (const exception& e) { reason = e.what(); }
        catch (...) { reason = "unknown exception"; }
        if (!restored) {
            setUpdatePhase(UpdatePhase::Checking, true);
            eventLog("[update] the previous binary could not be put back: " + reason);
            return false;
        }
        markUpdateFailed();
        string text = "the new binary could not be started and its first-run check had not finished; "
                      "the previous binary was put back and is started. The next Update builds it again";
        eventLog("[update] " + text);
        state.fireEvent("alert", text);
        restartReason = makeRestartReason(RestartCause::ExitedByItself, "app failed to launch");
        return true;
    }

    // The unchecked binary could be launched: nothing is left to find at the next start.
    void launchJudged() {
        if (in.firstLaunch == FirstLaunch::Normal) return;
        in.firstLaunch = FirstLaunch::Normal;
        closeUpdateCheck();
    }

    LaunchResult launch() {
#ifdef _WIN32
        // A Windows replacement has a gap between renames. Look before the
        // preparation below, and do not hold the lock during it.
        if (!unique_lock<mutex>(g_updateBinaryMutex, try_to_lock).owns_lock()) {
            state.waitWithInbox(0.1);
            return LaunchResult::Retry;
        }
#endif
        // The app's log for this run (a daily file, or none with --no-disk).
        string logFile = g_store->appLogTarget();
        // Once per app run (it only changes through updates): the commit the
        // dashboard shows next to this app.
        appGit = gitHash(opt.projectDir);
        // App MCP token for this launch: --mcp-token makes a new one unless
        // start was given one; without the flag only a given one is used.
        // The effective token ("" = none) goes explicitly to the child.
        string launchToken = in.inheritedMcpToken;
        try {
            if (opt.mcpToken && in.inheritedMcpToken.empty()) launchToken = secret::mint();
        } catch (const osrandom::Unavailable& e) {
            cerr << "anchorbolt start: cannot read the operating system's random source: "
                 << e.what() << "; app not launched" << endl;
            return LaunchResult::Failed;
        }
        setAppMcpToken(launchToken);
        if (opt.mcpToken && !opt.noDisk) {
            if (fileutil::writeOwnerOnly(in.mcpTokenFile, appMcpToken() + "\n")) {
                in.mcpTokenWritten = true;
            } else {
                logWarning("anchorbolt") << "could not write the app MCP token to "
                                         << in.mcpTokenFile.string();
            }
        }

#ifdef _WIN32
        // Held for the claim and the spawn. Retry a busy launch.
        unique_lock<mutex> binaryLock(g_updateBinaryMutex, try_to_lock);
        if (!binaryLock.owns_lock()) {
            state.waitWithInbox(0.1);
            return LaunchResult::Retry;
        }
#endif
        // Claim the check for this spawn. No file work under the state lock.
        {
            lock_guard<mutex> lock(g_updateMutex);
            if (g_updateHold) return LaunchResult::Retry;
            audit = g_updateVerify.exchange(false);
            // This start is the restart that was asked for until now (whoever
            // asks has put the binary in place before).
            g_restartRequested = false;
            generation = g_updateGeneration;
        }
        // An update or a Roll back since then put another binary in place.
        if (audit || g_updateFailed) in.firstLaunch = FirstLaunch::Normal;
        if (g_stop) return LaunchResult::StopAsked;
        proc = spawnApp(opt, logFile, g_store, launchToken);
#ifdef _WIN32
        binaryLock.unlock();
#endif
        if (!proc.valid()) {
#ifdef _WIN32
            // No new processes while Windows shuts down: that is the stop.
            if (StopReason r = systemGoingDown(); r != kStopUnknown) {
                logNotice("anchorbolt") << "app not started again: the session is ending";
                eventLog("app not started again: the session is ending");
                requestStop(r);
                return LaunchResult::StopAsked;
            }
            if (audit) {
                restartReason = makeRestartReason(RestartCause::ExitedByItself, "app failed to launch");
                firstRunEnd = FirstRunEnd::CannotStart;
                return LaunchResult::CannotStart;
            }
            if (restoreUnchecked()) return LaunchResult::CannotStart;
            // CreateProcess fails synchronously — almost always a bad path.
            logError("anchorbolt") << "app failed to launch (bad path?); giving up";
            eventLog("app failed to launch; giving up");
            state.fireEvent("down", "app failed to launch; giving up");
            if (in.notifier) in.notifier->flushAndStop();
            return LaunchResult::GaveUp;
#else
            logError("anchorbolt") << "fork failed; retrying in " << kForkRetrySec << "s";
            eventLog("fork failed; retrying in " + to_string(kForkRetrySec) + "s");
            firstRunEnd = FirstRunEnd::Restarted;
            rollbackUpdate();
            state.waitWithInbox(kForkRetrySec, [] { return g_updateHold.load(); });
            return LaunchResult::Retry;
#endif
        }
        state.appGit = appGit;
        logNotice("anchorbolt") << "app launched (pid " << proc.pid << ")";
        eventLog("app launched (pid " + to_string(proc.pid) + ")");
        g_appWinW = g_appWinH = 0;
        g_appFps = 0;
        ++g_appLaunch;
        bootAt = chrono::steady_clock::now();
        lastOkAt = bootAt;
        return LaunchResult::Launched;
    }

    void sendHeartbeat(Json hb) {
        if (!in.push) return;
        Json& venue = hb["venue"];
        MachineMem mm = machineMem();
        venue["machine"] = {{"memTotalBytes", mm.totalBytes},
                            {"memAvailBytes", mm.availBytes}};
        // Capabilities reflect local refusals; reboot also needs platform support.
        venue["caps"] = commandCaps(opt, hasControlTools, in.canReboot, mcpState);
        if (!appGit.empty()) venue["git"] = appGit;
        if (in.rdScanner)
            if (auto rd = in.rdScanner->due()) in.push->remoteDesktop(rdesk::sanitize(*rd));
        in.push->heartbeat(std::move(hb));
    }

    optional<RunEnd> checkExit(ProcExit& exit, bool addMemory) {
        if (!pollExit(proc, exit)) return nullopt;
        const string& how = exit.how;
        firstRunEnd = exit.giveUp ? FirstRunEnd::CannotStart :
            exit.signaled ? FirstRunEnd::Signaled : FirstRunEnd::Exited;
        if (exit.giveUp && !audit) {
            if (restoreUnchecked()) return RunEnd::Restart;
            logError("anchorbolt") << how << "; giving up";
            eventLog(how + "; giving up");
            state.fireEvent("down", how + "; giving up");
            if (in.notifier) in.notifier->flushAndStop();
            closeProc(proc);
            return RunEnd::GaveUp;
        }
        launchJudged();
        logWarning("anchorbolt") << how;
        eventLog(how + " (" + machineMemNote() + ")");
        restartReason = makeRestartReason(exit.signaled ? RestartCause::EndedBySignal
                                                      : RestartCause::ExitedByItself,
                                          how, 0, addMemory);
        return RunEnd::Restart;
    }

    bool waitForPoll() {
        // An exit goes straight to the exit handling above, unless a remote
        // reboot or restart or an update is pending: those run as before, so
        // an app that keeps exiting within the interval cannot hold them off.
        // Observe only while the child is owned: pollExit reaps it.
        if (state.waitWithInbox(opt.pollSec(), [&] { return g_updateHold || appExited(proc); }) &&
            !g_updateHold && !g_rebootRequested && !g_restartRequested)
            return true;
        return false;
    }

    void pollMaintenance() {
        // Day changed? Prune old logs once per day.
        string today = localStamp("%Y-%m-%d");
        if (today != state.pruneDay) {
            state.pruneDay = today;
            state.pruneOldLogs();
        }

        if (in.push) in.push->shipLogs();
    }

    // The app is down: say so and wait until the update lets it start again.
    void holdForUpdate() {
        if (!g_updateHold) return;
        mcpState = "closed";
        hasControlTools = false;
        g_updateAppDown = true;
        while (g_updateHold && !g_stop) {
            sendHeartbeat({{"venue", Json::object()}});
            pollMaintenance();
            state.waitWithInbox(opt.pollSec(), [] { return !g_updateHold; });
        }
        g_updateAppDown = false;
    }

    void endForCommand(FirstRunEnd requested) {
        // Only a pending check needs to distinguish an earlier natural exit.
        // Reaping it changes the check's reason, never the requested action.
        if (audit) {
            ProcExit exit;
            if (pollExit(proc, exit)) {
                firstRunEnd = exit.giveUp ? FirstRunEnd::CannotStart :
                    exit.signaled ? FirstRunEnd::Signaled : FirstRunEnd::Exited;
                return;
            }
        }
        firstRunEnd = requested;
        terminateApp(proc);
    }

    optional<RunEnd> commands() {
        // Remote reboot: stop the app here; the reboot itself follows
        // below, once the app is down.
        if (g_rebootRequested.exchange(false)) {
            string by;
            {
                lock_guard<mutex> lock(g_rebootMutex);
                by = g_rebootBy;
            }
            logNotice("anchorbolt") << "remote reboot requested by " << by;
            eventLog("remote reboot requested by " + by + "; terminating app");
            endForCommand(FirstRunEnd::RebootFailed);
            return RunEnd::Reboot;
        }

        if (g_updateHold) {
            g_restartRequested = false;
            logNotice("anchorbolt") << "stopping the app for an update";
            eventLog("stopping the app for an update");
            endForCommand(FirstRunEnd::Restarted);
            return RunEnd::Update;
        }

        // Remote restart (dashboard button relayed over the command
        // channel): same path as hang recovery, but by request.
        bool restart;
        {
            lock_guard<mutex> lock(g_updateMutex);
            restart = g_restartRequested.exchange(false);
        }
        if (restart) {
            logNotice("anchorbolt") << "remote restart requested";
            eventLog("remote restart requested; terminating app");
            endForCommand(FirstRunEnd::Restarted);
            restartReason = makeRestartReason(RestartCause::RequestedByCommand);
            return RunEnd::Restart;
        }
        return nullopt;
    }

    void skippedHealth() {
        // No slot in time: start's own connections were busy (live
        // captures, input). That says nothing about the app: no miss,
        // no "not responding", and the watchdog counts from the last
        // frame a capture brought if that is newer.
        auto frameAt = chrono::steady_clock::time_point(
            chrono::duration_cast<chrono::steady_clock::duration>(chrono::nanoseconds(g_appFrameNs.load())));
        if (frameAt > lastOkAt) lastOkAt = frameAt;
        auto now = chrono::steady_clock::now();
        if (!g_stop && now - lastSkipNotice >= chrono::minutes(1)) {
            lastSkipNotice = now;
            logNotice("anchorbolt") << "health poll skipped: start's connections to the app are busy";
        }
    }

    void discoverTools(AppLink& pollLink) {
        // Discover optional conventions; retry failures with back-off.
        // Once known, there is no more discovery load during this run.
        auto toolsNow = chrono::steady_clock::now();
        if ((in.push || in.notifier) && !toolsKnown && toolsNow >= toolsNextAt) {
            optional<appreply::ToolSet> tools;
            appreply::Problems problems;
            if (auto r = callRpc(pollLink.cli(2), "tools/list"))
                tools = appreply::readToolsList(*r, problems);
            logReplyProblems(problems);
            if (tools) {
                toolsKnown = true;
                hasStatus = tools->status;
                hasAlerts = tools->alerts;
                hasControlTools = tools->control;
                auto& at = appTools();
                {
                    lock_guard<mutex> lock(at.mtx);
                    at.syncLaunch();
                    at.tools = *tools;
                    if (!tools->listWindows) at.listWindows = 0;
                    else if (at.listWindows < 0) at.listWindows = 1;
                }
                if (toolsFailures)
                    logNotice("anchorbolt") << "tools/list answered after " << toolsFailures + 1 << " attempts";
            } else {
                ++toolsFailures;
                toolsNextAt = toolsNow + chrono::seconds(appreply::toolsListRetrySec(toolsFailures));
                if (toolsFailures == 1)
                    logWarning("anchorbolt") << "tools/list did not answer; status, alerts and remote control stay off until it does (retrying with back-off)";
            }
        }
    }

    void pollAlerts(AppLink& pollLink) {
        // App-raised operator alerts (mcp::alert) -> sinks. Drain on
        // the health cadence; the tool clears what it returns.
        if ((in.notifier || in.push) && hasAlerts) {
            if (auto a = callTool(pollLink.cli(2), "tc_get_alerts")) {
                appreply::Problems problems;
                for (const auto& text : appreply::readAlerts(*a, problems)) state.fireEvent("alert", text);
                logReplyProblems(problems);
            }
        }
    }

    void pollImages(AppLink& pollLink) {
        auto now = chrono::steady_clock::now();
        if (!opt.noScreenshots && opt.thumbIntervalSec > 0 &&
            now - lastThumb >= chrono::seconds(opt.thumbIntervalSec)) {
            lastThumb = now;
            if (auto t = callTool(pollLink.cli(2), "tc_get_screenshot",
                                  {{"format", "jpg"},
                                   {"width", opt.thumbWidth},
                                   {"quality", opt.thumbQuality}})) {
                if (t->contains("data") && (*t)["data"].is_string()) {
                    auto jpg = b64decode((*t)["data"].get<string>());
                    if (!jpg.empty()) in.push->thumbnail(jpg);
                }
            }
            for (const auto& n : imageNames) {
                if (auto t = callTool(pollLink.cli(2), "tc_get_status_image", {{"name", n}})) {
                    if (t->contains("data") && (*t)["data"].is_string()) {
                        auto jpg = b64decode((*t)["data"].get<string>());
                        if (!jpg.empty()) in.push->image(n, jpg);
                    }
                }
            }
        }
    }

    void pollStatus(AppLink& pollLink, const Json& h, Json& venue) {
        // The reply goes under app only when it is a JSON object
        // (readHealth logged the problem otherwise).
        Json hb = {{"venue", std::move(venue)}};
        if (h.is_object()) hb["app"] = h;
        if (hasStatus) {
            if (auto s = callTool(pollLink.cli(2), "tc_get_status")) {
                appreply::Problems problems;
                auto status = appreply::readStatus(*s, problems);
                logReplyProblems(problems);
                imageNames = std::move(status.images);
                if (status.hasContent) hb["venue"]["custom"] = *s;
            }
        }
        sendHeartbeat(hb);
        pollImages(pollLink);
    }

    void healthyReply(AppLink& pollLink, Json& h, const appreply::Health& health) {
        noteAppVersion(health.version);
        lastOkAt = chrono::steady_clock::now();
        // CPU % against the previous reply; the raw thread list stays here.
        Json venue = Json::object();
        cpuusage::apply(h, venue, cpuLast, (int64_t)proc.pid,
                        chrono::duration<double>(lastOkAt.time_since_epoch()).count());
        g_appWinW = (int)std::clamp(jsafe::num(h, "width", 0), 0.0, 100000.0);
        g_appWinH = (int)std::clamp(jsafe::num(h, "height", 0), 0.0, 100000.0);
        g_appFps = (int)lround(std::clamp(jsafe::num(h, "fps", 0), 0.0, 1000.0));
        if (in.notifier) in.notifier->healthyTick();
        if (!healthy) {
            healthy = true;
            ++g_appUp;
            logNotice("anchorbolt") << "app healthy (fps "
                               << (float)jsafe::num(h, "fps", 0) << ", "
                               << g_appWinW.load() << "x" << g_appWinH.load() << ")";
            eventLog("app healthy");
            if (state.restarts > 0) {
                state.fireEvent("up", "app healthy again (pid " +
                                to_string(proc.pid) + ", restart #" +
                                to_string(state.restarts) + ")");
            }
            finishAudit("update verified: app healthy on the new binary");
            launchJudged();
        }
        discoverTools(pollLink);
        // New TrussC reports its grant directly; older apps expose tools.
        mcpState = health.toolLevel.empty() ? (hasControlTools ? "Control" : "ReadOnly") : health.toolLevel;
        pollAlerts(pollLink);
        if (in.push) pollStatus(pollLink, h, venue);
        pollLink.close();
    }

    PollStep missedHealth() {
        if (appExited(proc)) return PollStep::Again;
        auto now = chrono::steady_clock::now();
        if (healthy && opt.watchdogTimeoutSec > 0) {
            int silentSec = (int)chrono::duration_cast<chrono::seconds>(now - lastOkAt).count();
            logWarning("anchorbolt") << "health poll miss (silent " << silentSec
                                     << "s / " << opt.watchdogTimeoutSec << "s)";
            if (silentSec >= opt.watchdogTimeoutSec) {
                logError("anchorbolt") << "app unresponsive; restarting";
                eventLog("app unresponsive for " + to_string(silentSec) +
                                 "s; terminating (" + machineMemNote() + ")");
                restartReason = makeRestartReason(RestartCause::Unresponsive, "", silentSec, true);
                terminateApp(proc);
                return PollStep::Ended;
            }
        }
        // A heartbeat every cycle no matter what: the server's "venue
        // connected" is that something arrives, and "app healthy" is
        // what the heartbeat says. Before the first healthy reply (or
        // with no health endpoint at all) venue carries the pid, without
        // app; after an answer, a miss reports it as not responding.
        if (!healthy) {
            sendHeartbeat({{"venue", {{"pid", proc.pid}}}});
        } else {
            int silentSec = (int)chrono::duration_cast<chrono::seconds>(now - lastOkAt).count();
            sendHeartbeat({{"venue", {{"pid", proc.pid}, {"responding", false}, {"silentSec", silentSec}}}});
        }
        return PollStep::Next;
    }

    PollStep pollHealth(AppLink& pollLink) {
        optional<Json> h;
        const bool skipped = !pollLink.open(healthSlotWait(), [] { return g_stop.load(); });
        // threads: per-thread CPU times for cpuThreadMaxPercent (TrussC
        // builds before it ignore the argument). Not on Windows: the app
        // lists its threads from a system-wide snapshot on its main
        // thread, tens of milliseconds per poll (40-60 ms measured), so
        // there only the process total is asked for.
#ifdef _WIN32
        const Json healthArgs = Json::object();
#else
        const Json healthArgs = {{"threads", true}};
#endif
        if (!skipped) h = callTool(pollLink.cli(2), "tc_get_health", healthArgs);
        appreply::Health health;
        if (h) {
            appreply::Problems problems;
            health = appreply::readHealth(*h, problems);
            logReplyProblems(problems);
            // Confirm the reply is from OUR child — on a shared port a
            // stale or foreign app could answer and mask a dead child.
            int64_t hpid = health.pid;
            if (hpid != 0 && hpid != (int64_t)proc.pid) {
                if (!pidWarned) {
                    pidWarned = true;
                    logError("anchorbolt") << "health answered by pid " << hpid
                                           << ", expected " << proc.pid << " (port collision?)";
                    eventLog("health answered by pid " + to_string(hpid) +
                                     ", expected " + to_string(proc.pid) + " (port collision?)");
                }
                h.reset();  // our app is unobservable -> counts as a miss
            }
        }
        if (skipped) {
            skippedHealth();
        } else if (h) {
            healthyReply(pollLink, *h, health);
        } else {
            pollLink.close();
            return missedHealth();
        }
        return PollStep::Next;
    }

    optional<RunEnd> bootGrace(ProcExit& exit) {
        // Recheck exit after polling: a child that died during the grace must
        // not pass its audition just because a blocking request took us past it.
        if (!healthy && !noHealthNoticed &&
            chrono::steady_clock::now() - bootAt >= chrono::seconds(opt.graceSec)) {
            if (auto ended = checkExit(exit, false)) return ended;
            noHealthNoticed = true;
            string msg = "no health endpoint: supervising by process exit only";
            logNotice("anchorbolt") << msg;
            eventLog(msg);
            finishAudit("update verified: app survived the boot grace without a health endpoint");
            launchJudged();
        }
        return nullopt;
    }

    RunEnd poll() {
        while (!g_stop) {
            state.pollInbox();
            // Process exit?
            ProcExit exit;
            if (auto ended = checkExit(exit, true)) return *ended;
            if (waitForPoll()) continue;
            if (g_stop) break;
            pollMaintenance();
            if (auto ended = commands()) return *ended;

            // Hang detection via tc_get_health. One connection per poll:
            // what follows health (tools/list, alerts, status, thumbnail)
            // reuses it, and it closes when the poll is done; between polls
            // it would only sit idle on one of the app's workers.
            AppLink pollLink(opt.port, false);
            PollStep step = pollHealth(pollLink);
            if (step == PollStep::Again) continue;
            if (step == PollStep::Ended) return RunEnd::Restart;
            if (auto ended = bootGrace(exit)) return *ended;
        }
        return RunEnd::StopAsked;
    }

    void stop(RunEnd end) {
        state.recordStop();
        if (end == RunEnd::StopAsked) terminateApp(proc);
        closeProc(proc);
        waitOutputReaders(1000);   // its last lines, before the final push
    }

    bool stopForShutdown(RunEnd end) {
        // The app ended because the session or the system is going down
        // (Windows may end it before we hear of the session end; a Linux
        // session takes its display away): that is the stop, not an
        // incident. No restart event, no respawn, no update rollback.
        if (StopReason r = end == RunEnd::Reboot || end == RunEnd::Update ? kStopUnknown : systemGoingDown(); r != kStopUnknown) {
            string msg = "app ended (" + (restartReason ? restartReason->text : "") + "), " + stopReasonText(r) + ": stopping";
            logNotice("anchorbolt") << msg;
            eventLog(msg);
            requestStop(r);
            state.recordStop();
            waitOutputReaders(1000);
            return true;
        }
        return false;
    }

    bool reboot() {
        // The app is down. Records to disk and the event out (briefly),
        // then the reboot command; the command is answered from here.
        string cmdId;
        string by;
        {
            lock_guard<mutex> lock(g_rebootMutex);
            cmdId = g_rebootCmdId;
            by = g_rebootBy;
        }
        state.fireEvent("stop", "reboot requested by " + by + ": app stopped, rebooting the machine");
        if (in.push) in.push->deliverNow(kRebootDeliverSec);
#ifdef _WIN32
        // The app is down, so nothing is left to do before the others.
        bool last = askToBeToldOfShutdown(kShutdownToldLast);
        eventLog(last ? "asked Windows to tell this supervisor last of the shutdown"
                      : "could not ask Windows to tell this supervisor last of the shutdown (error " +
                            to_string(GetLastError()) + ")");
        struct ToldFirstAgain {
            ~ToldFirstAgain() {
                if (g_stop || askToBeToldOfShutdown(kShutdownToldFirst)) return;
                DWORD error = GetLastError();
                string msg = "could not ask Windows to tell this supervisor first of a shutdown again (error " +
                             to_string(error) + "): at the next one Windows may end the app before this supervisor";
                logWarning("anchorbolt") << msg;
                eventLog(msg);
            }
        } toldFirstAgain;
#endif
        string fail = runReboot();
        if (fail.empty()) {
            logNotice("anchorbolt") << "reboot command accepted; waiting for the system to stop us";
            eventLog("reboot command accepted; waiting for the system to stop us");
            if (in.channel) in.channel->reply(cmdId, true, "reboot initiated: the app is stopped and the machine is going down");
            // The system stops us (SIGTERM). If it never does, the reboot
            // did not happen: bring the app back.
            int waitSec = kRebootWaitSec;
            // Test hook: shorten the wait for a reboot command that only returns success.
            if (const char* value = getenv("ANCHORBOLT_TEST_REBOOT_WAIT_SEC")) {
                char* end = nullptr;
                long n = strtol(value, &end, 10);
                if (end != value && !*end && n > 0 && n <= kRebootWaitSec) waitSec = (int)n;
            }
            state.waitWithInbox(waitSec);
            if (g_stop) return true;
            fail = "the machine did not go down within " + to_string(waitSec) + " s";
            state.afterFailedReboot = true;
            state.shortRuns = 0;
#ifdef _WIN32
            // Told last, we were not asked about a shutdown that another
            // program held up, nor told of its end. SM_SHUTTINGDOWN then says
            // nothing until the next query, as after a cancel we heard of.
            g_sessionEndCancelled = true;
#endif
        } else if (in.channel) {
            in.channel->reply(cmdId, false, "reboot failed: " + fail + "; restarting the app");
        }
        logError("anchorbolt") << "reboot failed: " << fail << "; restarting the app";
        eventLog("reboot failed: " + fail + "; restarting the app");
        state.fireEvent("alert", "reboot failed: " + fail);
        restartReason = makeRestartReason(RestartCause::RebootFailed);
        lock_guard<mutex> lock(g_updateMutex);
        g_rebootPending = false;
        return false;
    }

    void closeCheck() {
        lock_guard<mutex> lock(g_updateMutex);
        if (generation == g_updateGeneration) {
            g_updateCheckOpen = false;
            g_updateRestoreFailed = false;
        }
    }

    void finishAudit(string text) {
        {
            lock_guard<mutex> lock(g_updateMutex);
            bool pending = audit && generation == g_updateGeneration;
            audit = false;
            if (!pending) return;
        }
        text += appGit.empty() ? "" : " (" + appGit + ")";
        eventLog("[update] " + text);
        state.fireEvent("update", text);
        closeCheck();
        closeUpdateCheck();
    }

    void rollbackUpdate() {
        FirstRunDecision decision;
        {
            lock_guard<mutex> lock(g_updateMutex);
            decision = firstRunDecision(audit && generation == g_updateGeneration,
                                        healthy, firstRunEnd, g_updateBackupMade);
            audit = false;
            if (decision == FirstRunDecision::Pending) {
                g_updateVerify = true;
                if (g_updateWaiting) ++g_updateWaitRestarts;
            }
        }
        string text;
        if (decision == FirstRunDecision::Rollback) {
            unique_lock<mutex> binaryLock(g_updateBinaryMutex, defer_lock);
            for (;;) {
                {
                    lock_guard<mutex> lock(g_updateMutex);
                    if (g_stop || generation != g_updateGeneration) return;
                }
                if (binaryLock.try_lock()) break;
                this_thread::sleep_for(chrono::milliseconds(10));
            }
            {
                lock_guard<mutex> lock(g_updateMutex);
                if (g_stop || generation != g_updateGeneration) return;
                if (g_updateRunning && !g_updateWaiting) {
                    g_updateVerify = true;
                    return;
                }
                if (!g_updateBackupMade) decision = FirstRunDecision::NoBackup;
            }
            if (decision == FirstRunDecision::Rollback) {
                // Once begun, finish the restore and report it even on stop.
                bool restored = false;
                try {
                    string reason;
                    restored = restorePreviousBinary(opt.runPath, reason);
                    text = !restored ? "rollback FAILED: " + reason :
                        firstRunEnd == FirstRunEnd::CannotStart
                        ? "rolling back: the new binary could not be started; previous binary restored"
                        : "rolling back: the new binary exited before passing the boot grace; previous binary restored";
                } catch (const exception& e) {
                    text = string("rollback FAILED: ") + e.what();
                } catch (...) {
                    text = "rollback FAILED: unknown exception";
                }
                if (restored) markUpdateFailed();
                {
                    lock_guard<mutex> lock(g_updateMutex);
                    g_updateBackupMade = !restored;
                    g_updateVerify = !restored;
                    g_updateRestoreFailed = !restored;
                    if (restored) g_updateRolledBack = true;
                }
                if (!restored) {
                    eventLog("[update] " + text);
                    if (state.rollbackFailureGeneration != generation) {
                        state.rollbackFailureGeneration = generation;
                        state.fireEvent("update", "rollback FAILED: the previous binary could not be restored; the reason is in the venue's log");
                    }
                    return;
                }
            }
        }
        if (decision == FirstRunDecision::NoBackup) {
            closeUpdateCheck();
            text = "the new binary did not pass its first run and there is no previous binary from this update; it is not rolled back";
        }
        if (!text.empty()) {
            eventLog("[update] " + text);
            state.fireEvent(decision == FirstRunDecision::NoBackup ? "alert" : "update", text);
            closeCheck();
        }
    }
};

} // namespace

SuperviseResult superviseApp(SuperviseInputs& in) {
    SuperviseState state(in);
    int exitCode = 0;
    while (!g_stop) {
        state.pollInbox();
        AppRun run(state);
        run.holdForUpdate();
        if (g_stop) break;
        LaunchResult launch = run.launch();
        if (launch == LaunchResult::GaveUp) return {true, 1};
        if (launch == LaunchResult::Failed) { exitCode = 1; break; }
        if (launch == LaunchResult::StopAsked) break;
        if (launch == LaunchResult::Retry) continue;

        RunEnd end = launch == LaunchResult::CannotStart ? RunEnd::Restart : run.poll();
        if (end == RunEnd::GaveUp) return {true, 1};
        if (g_stop) {
            run.stop(end);
            break;
        }
        closeProc(run.proc);
        if (run.stopForShutdown(end)) break;
        if (end == RunEnd::Reboot && run.reboot()) break;
        run.rollbackUpdate();
        if (end == RunEnd::Update) {
            run.holdForUpdate();
            if (g_stop) break;
            // Set when a remote restart ended the update.
            run.restartReason = makeRestartReason(g_restartRequested ? RestartCause::RequestedByCommand
                                                                     : RestartCause::UpdateOver);
        }
        if (state.afterFailedReboot && end != RunEnd::Reboot) {
            if (chrono::steady_clock::now() - run.bootAt >= chrono::seconds(kAfterRebootShortSec))
                state.afterFailedReboot = false;
            else if (run.restartReason && run.restartReason->appEnded())
                ++state.shortRuns;
        }
        state.restart(run.restartReason);
    }
    state.recordStop();
    return {false, exitCode};
}

} // namespace startimpl
