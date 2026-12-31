// anchorbolt start: the venue's end of the command channel.
#include "common/JsonSafe.h"
#include "RemoteRefusal.h"
#include "CommandChannel.h"
#include "AppMcp.h"
#include "LivePolicy.h"

using namespace std;
using namespace tc;

namespace startimpl {

// The absolute path: cmd.exe looks for a bare name in the current directory first.
// /f: no program can hold the restart up, and a locked PC does not refuse it.
// Other programs are closed without saving.
string windowsRebootCommand(const string& directory) {
    return "\"" + directory + "\\shutdown.exe\" /r /f /t 0";
}

// Directory lookup failures are execution failures, not lack of support.
bool rebootSupported() {
#ifdef __APPLE__
    const char* c = getenv("ANCHORBOLT_REBOOT_CMD");
    return c && *c;
#else
    return true;
#endif
}

// The machine reboot command of this platform ("" = none, or not found: *error
// says why). ANCHORBOLT_REBOOT_CMD replaces it: a TEST HOOK ONLY, so the smoke test can run the whole reboot
// path with a script that leaves a marker file instead of rebooting the host.
string rebootCommand(string* error) {
    if (error) error->clear();
    if (const char* c = getenv("ANCHORBOLT_REBOOT_CMD"); c && *c) return c;
#if defined(_WIN32)
    string why;
    auto directory = sysutil::windowsSystemDirectory(why);
    if (directory.empty()) {
        if (error) *error = why;
        return "";
    }
    auto utf8 = directory.u8string();
    return windowsRebootCommand(string(utf8.begin(), utf8.end()));
#elif defined(__APPLE__)
    return "";   // needs administrator rights: no clean way for a user process
#else
    return "systemctl --no-ask-password reboot";
#endif
}

// Called under g_updateMutex, before stopping the app.
string rebootRefusal() {
    if (!rebootSupported()) return "reboot is not supported on this platform (macOS)";
    if (g_updateRunning && !g_updateWaiting) return "an update is running; wait for it to finish";
    if (g_rebootPending) return "a reboot is already in progress";
    return "";
}

// Why the reboot command failed. By the exit code where that is enough: what
// shutdown.exe says is in the language and code page of the PC.
string rebootFailure(const string& cmd, int status, const string& out) {
    // ERROR_MACHINE_LOCKED: "cannot be shut down without the force option".
    if (status == 1271) return "Windows refused the restart because the PC is locked";
    return "'" + cmd + "' failed" + (out.empty() ? string() : ": " + out);
}

// Run the reboot command. "" when it was accepted, else what it said.
string runReboot() {
    string out;
    string cmd = rebootCommand(&out);
    if (!out.empty()) return out;
    int limit = 20;
    if (const char* value = getenv("ANCHORBOLT_TEST_REBOOT_LIMIT_SEC")) {
        char* end = nullptr;
        long n = strtol(value, &end, 10);
        if (end != value && !*end && n >= 1 && n <= 20) limit = (int)n;
    }
    int status = sysutil::runLimited(cmd, limit, out);
    if (!status) return "";
    if (status == 124 || status == 137)
        return "the reboot command did not finish within " + to_string(limit) + " s";
    out = sysutil::trimWs(out);
#ifdef _WIN32
    out = sysutil::consoleToUtf8(out);
#endif
#if defined(__linux__)
    string lower = out;
    for (char& c : lower) c = (char)tolower((unsigned char)c);
    for (const char* denied : {"authentication required", "access denied", "permission denied", "not authorized"})
        if (lower.find(denied) != string::npos)
            return "not permitted: the system lets this user reboot only from an active local session "
                   "(a desktop login on the machine itself): 'systemctl reboot' said: " + out;
#endif
    return rebootFailure(cmd, status, out);
}

struct CommandChannel::Core {
    Core(const StartOptions& o, const string& runId) : opt(o), run(runId) { machineUptimeSec(); }

    static void launch(const shared_ptr<Core>& c) {
        c->self = c;
        c->alive = 3;
        thread([c]() { c->controlLoop(); c->exitThread(); }).detach();
        thread([c]() { c->runnerLoop(false); c->exitThread(); }).detach();
        thread([c]() { c->runnerLoop(true); c->exitThread(); }).detach();
        if (!c->opt.noScreenshots) {
            c->alive += kMaxUploadSlots;
            for (int i = 0; i < kMaxUploadSlots; ++i)
                thread([c, i]() { c->uploadLoop(i); c->exitThread(); }).detach();
        }
    }

    void exitThread() {
        lock_guard<mutex> lock(mu);
        --alive;
        cv.notify_all();
    }

    void stop() {
        lock_guard<mutex> lock(mu);
        if (stopping) return;
        stopping = true;
        stopFlag = true;
        deadline = chrono::steady_clock::now() + chrono::seconds(kDrainSec);
        liveRunning = false;
        cv.notify_all();
    }

    // True when every thread finished within the drain.
    bool waitDone() {
        unique_lock<mutex> lock(mu);
        return cv.wait_until(lock, deadline, [&] { return alive == 0; });
    }

    void addResult(Json r) {
        lock_guard<mutex> lock(mu);
        results.push_back(std::move(r));
        cv.notify_all();
    }

    static int64_t nowNs() {
        return chrono::duration_cast<chrono::nanoseconds>(
                   chrono::steady_clock::now().time_since_epoch()).count();
    }

    // --- control lane ---------------------------------------------------

    // Poll interval right now (mu held).
    chrono::milliseconds interval() const {
        int ms = control::kIdlePollMs;
        if (chrono::steady_clock::now() < fastUntil || liveRunning)
            ms = control::kFastPollMs;
        if (hintMs > 0) ms = min(ms, std::clamp(hintMs, control::kFastPollMs, control::kIdlePollMs));
        return chrono::milliseconds(ms);
    }

    void controlLoop() {
        tcx::curl::HttpClient cli;
        cli.setBaseUrl(opt.serverUrl);
        if (!opt.token.empty()) cli.setBearerToken(opt.token);
        uint64_t generation = opt.identity->generation();
        bool reachable = true, refusedWarned = false;
        string rejectedSaid;   // 400/415: the reply last logged ("" = none)
        auto nextAt = chrono::steady_clock::now();   // first poll at once
        unique_lock<mutex> lock(mu);
        for (;;) {
            string usedId = opt.identity->id();
            if (usedId.empty()) {
                if (stopping) break;
                cv.wait_for(lock, chrono::seconds(1), [&] { return stopping; });
                continue;
            }
            auto currentGeneration = opt.identity->generation();
            if (generation != currentGeneration) {
                generation = currentGeneration;
                nextAt = notBefore = chrono::steady_clock::now();
            }
            // A sender may resolve a refusal while this poll is asleep.
            auto wake = min(nextAt, chrono::steady_clock::now() + chrono::seconds(1));
            cv.wait_until(lock, wake, [&] {
                return stopping || (!results.empty() && chrono::steady_clock::now() >= notBefore);
            });
            if (!stopping && (generation != opt.identity->generation() ||
                (chrono::steady_clock::now() < nextAt &&
                 (results.empty() || chrono::steady_clock::now() < notBefore)))) continue;
            usedId = opt.identity->id();
            if (usedId.empty()) continue;
            const string path = string(proto::kPrefix) + usedId + "/control";
            bool last = stopping;
            if (last) {
                // The command in progress gets the drain to finish; queued
                // ones will not run, and their callers are told so.
                cv.wait_until(lock, deadline - chrono::milliseconds(700),
                              [&] { return running == 0; });
                for (auto* q : {&quickJobs, &appJobs}) {
                    for (auto& j : *q)
                        if (jsafe::boolean(j.cmd, "reply", true))
                            results.push_back(Json{{"id", jsafe::str(j.cmd, "id")}, {"ok", false},
                                                   {"error", "not run: anchorbolt start is stopping"}});
                    q->clear();
                }
                if (results.empty() && ackPending.empty()) break;
            }
            // One request: acks and results. The last one says closing,
            // so the server hands it no new commands.
            vector<string> acks(ackPending.begin(), ackPending.end());
            vector<Json> sent;
            // A result over kMaxResultBytes (a huge screenshot, say)
            // would make every poll too large: it goes as an error
            // instead. After a 413 the results go one per poll, and
            // one that is refused alone is replaced the same way.
            for (auto& r : results) {
                size_t n = dumpSafe(r).size();
                if (n > kMaxResultBytes) r = resultTooLarge(r, n);
            }
            if (bareNext && !last) {
                // A poll without results, to measure what the path takes
                // now (see the 413 below); the results stay queued.
            } else if (soloResults && results.size() > 1) {
                sent.push_back(std::move(results.front()));
                results.erase(results.begin());
            } else {
                sent.swap(results);
            }
            bareNext = false;
            Json body = venueRequest({{"run", run}, {"uptime", machineUptimeSec()},
                                      {"ack", acks}, {"results", sent}});
            if (last) body["closing"] = true;
            long timeout = last ? max<long>(1, (long)chrono::duration_cast<chrono::seconds>(
                                               deadline - chrono::steady_clock::now()).count())
                                : (sent.empty() ? 10 : 30);
            lock.unlock();
            cli.setTimeout(timeout);
            auto sentAt = chrono::steady_clock::now();
            const string data = dumpSafe(body);
            auto res = cli.request("POST", path, data, "application/json");
            Json j = jsafe::parse(res.body, jsafe::kMaxAppNesting);
            lock.lock();
            int st = res.statusCode;
            if (st == 401 || st == 403) opt.identity->refused(usedId);
            bool ok = st == 200 && noteProtocol(j);
            auto now = chrono::steady_clock::now();
            // A small request: the live ladder's round trip floor.
            if (ok) ladder.roundTrip(chrono::duration<double, milli>(now - sentAt).count());
            auto wait = chrono::milliseconds(control::kIdlePollMs);
            if (ok) maxAcceptedPoll = max(maxAcceptedPoll, data.size());
            if (ok && results.empty()) soloResults = false;
            if (ok) {
                for (auto& id : acks) ackPending.erase(id);
                if (!reachable) logNotice("anchorbolt") << "command channel: fleet server reachable again";
                noteServerTakesUs();
                reachable = true;
                refusedWarned = false;
                if (!rejectedSaid.empty()) {
                    rejectedSaid.clear();
                    logNotice("anchorbolt") << "command channel: the fleet server takes polls again";
                }
                hintMs = (int)jsafe::i64(j, "pollMs", 0);
                takeReply(j);
                wait = interval();
            } else {
                // Not delivered: the results go again (they are also the acks).
                // One result refused alone goes as an error only when the
                // server has taken a poll from us and every one it took
                // was smaller (the logs' rule); otherwise it refuses even
                // small polls (a proxy, or for a while): kept, tried in 60 s.
                if (st == 413 && sent.size() == 1 && maxAcceptedPoll > 0 && data.size() > maxAcceptedPoll) {
                    logWarning("anchorbolt") << "command channel: the result of " << jsafe::str(sent[0], "id")
                                             << " was refused as too large (HTTP 413, a " << data.size()
                                             << "-byte poll; it took " << maxAcceptedPoll
                                             << "-byte ones before); it goes as an error";
                    sent[0] = resultTooLarge(sent[0], dumpSafe(sent[0]).size());
                } else if (st == 413 && sent.size() > 1) {
                    soloResults = true;
                } else if (st == 413 && sent.size() == 1) {
                    // The path may have shrunk (a proxy's limit lowered):
                    // measure it again with a poll without results, so the
                    // next 413 of this result alone turns it into the error.
                    maxAcceptedPoll = 0;
                    bareNext = true;
                }
                results.insert(results.begin(), sent.begin(), sent.end());
                string why = venueRefusal(st, j);
                if (!why.empty()) {
                    noteVersionMismatch("control", st, why);   // said once
                    wait = chrono::seconds(60);
                } else if (st == 401 || st == 403) {
                    if (!refusedWarned) {
                        refusedWarned = true;
                        logWarning("anchorbolt") << "command channel: the fleet server refused us (HTTP "
                                                 << st << "): check the agent token; retrying every 60 s";
                    }
                    wait = chrono::seconds(60);
                } else if (st == 400 || st == 413 || st == 415 || st == 200) {
                    // Said once per distinct reply (415: a proxy or the
                    // server refused the content type; 200: a reply that
                    // is not the fleet server's).
                    string said = to_string(st) + " " + replyError(j, res.body);
                    if (said != rejectedSaid) {
                        rejectedSaid = said;
                        logWarning("anchorbolt") << "command channel: the fleet server rejected a poll (HTTP "
                                                 << st << "): " << replyError(j, res.body)
                                                 << "; retrying every 60 s";
                    }
                    wait = chrono::seconds(60);
                } else if (reachable) {
                    reachable = false;
                    logWarning("anchorbolt") << "command channel: fleet server unreachable ("
                                             << (st ? "HTTP " + to_string(st) : res.error) << ")";
                }
            }
            if (last) break;
            nextAt = now + wait;
            notBefore = ok ? now : nextAt;
        }
    }

    // A reply from the server (control poll or live frame), mu held: new
    // commands go to the runner, repeats are acknowledged again, and the
    // live state follows the server's.
    void takeReply(const Json& j) {
        auto now = chrono::steady_clock::now();
        for (auto& c : jsafe::array(j, "cmds")) {
            string id = jsafe::str(c, "id");
            if (id.empty()) continue;
            ackPending.insert(id);
            if (!seen.insert(id).second) continue;   // a resend: run once only
            seenOrder.push_back(id);
            if (seenOrder.size() > 1024) {
                seen.erase(seenOrder.front());
                seenOrder.pop_front();
            }
            string action = jsafe::str(c, "action");
            bool app = action == "call" || action == "list_tools";
            if (!jsafe::boolean(c, "reply", true)) liveInputAt = now;   // live input (speed's target)
            (app ? appJobs : quickJobs).push_back(Job{c, now});
            fastUntil = now + chrono::seconds(control::kFastForSec);
        }
        if (!quickJobs.empty() || !appJobs.empty()) cv.notify_all();
        // What else the server wants from this venue.
        g_rdWanted = jsafe::boolean(jsafe::object(j, "want"), "remoteDesktop", false);
        if (!j.is_object() || !j.contains("live")) return;
        const Json& l = j["live"];
        if (l.is_object()) {
            if (opt.noScreenshots) return;   // never stream (no images leave this machine)
            // The width cap: maxWidth. The step picks the quality and the
            // frame rate (at most control::kLiveMaxFps).
            int64_t cap = jsafe::i64(l, "maxWidth", control::kLiveDefaultMaxWidth);
            liveMaxWidth = (int)std::clamp<int64_t>(cap, control::kLiveMinWidth, control::kLiveMaxWidthLimit);
            // The mode, and for detail
            // serve's own cap when it was set explicitly (maxWidth also
            // holds the browsers' w, which detail does not follow).
            liveModeWant = parseLiveMode(l);
            liveMaxWidthSet = jsafe::boolean(l, "maxWidthSet");
            liveServerMaxW = (int)std::clamp<int64_t>(jsafe::i64(l, "serverMaxWidth", liveMaxWidth),
                                                      control::kLiveMinWidth, control::kLiveMaxWidthLimit);
            {
                string m = ladder.setMode(liveModeWant, now, liveTarget(), liveCap(), liveNativePx());
                if (!m.empty()) logNotice("anchorbolt") << m;
            }
            liveWantNs = nowNs();
            // A browser's mouse over the frame.
            const Json& f = jsafe::object(l, "focus");
            liveFocus = f.contains("x") && f.contains("y") && f["x"].is_number() && f["y"].is_number();
            if (liveFocus) {
                liveFocusX = std::clamp(jsafe::num(f, "x", 0.5), 0.0, 1.0);
                liveFocusY = std::clamp(jsafe::num(f, "y", 0.5), 0.0, 1.0);
                // The browser's shown width in device px (0 = the
                // dashboard did not say).
                liveFocusW = (int)std::clamp<int64_t>(jsafe::i64(f, "w", 0), 0, 16384);
            }
            if (!liveRunning && !stopping) startLive();
        } else if (l.is_null()) {
            liveFocus = false;
            if (liveRunning) {
                liveRunning = false;   // the capture thread logs the stop
                liveStopReason = "nobody watching";
            }
        }
    }

    // --- runner ----------------------------------------------------------

    // app = the runner for commands that ask the app; the other one runs
    // restart / reboot / update / rollback, which never wait on it.
    // That single runner checks and sets the update/reboot flags: startUpdateJob
    // sets g_updateRunning before launching its worker. There is no second
    // request thread between either check and setting its flag.
    void runnerLoop(bool app) {
        auto& q = app ? appJobs : quickJobs;
        unique_lock<mutex> lock(mu);
        for (;;) {
            auto ready = [&] { return stopping || !q.empty(); };
            // The app runner's connection goes after kRunnerIdle without
            // a call: kept between live inputs, never left idle on one of
            // the app's workers. (Only this thread touches runnerLink.)
            while (app && runnerLink.isOpen() && !ready()) {
                if (cv.wait_until(lock, runnerUsedAt + kRunnerIdle, ready)) break;
                if (chrono::steady_clock::now() >= runnerUsedAt + kRunnerIdle) {
                    lock.unlock();
                    runnerLink.close();
                    lock.lock();
                }
            }
            cv.wait(lock, ready);
            if (stopping) break;
            Job job = std::move(q.front());
            q.pop_front();
            // Refused input reaches execute for logging without changing input backoff.
            bool input = !jsafe::boolean(job.cmd, "reply", true) &&
                         commandRefusal(opt, jsafe::str(job.cmd, "action")).empty();
            // Stale input (the app hung or the queue backed up) is no use:
            // a click seconds late lands somewhere else.
            auto now = chrono::steady_clock::now();
            if (input && now - job.at > chrono::seconds(kInputStaleSec)) {
                ++inputDropped;
                continue;
            }
            // Failing input: one probe per kInputRetry, the rest dropped. A
            // relaunch that turned healthy since lets the next one through.
            if (input && inputFailing) {
                if (g_appUp != inputFailUp) inputRetryAt = {};
                if (now < inputRetryAt) { ++inputDropped; continue; }
            }
            ++running;
            lock.unlock();
            Json r;
            try {
                r = execute(job.cmd);
            } catch (const exception& e) {
                r = Json{{"id", jsafe::str(job.cmd, "id")}, {"ok", false}, {"error", string("failed: ") + e.what()}};
            }
            lock.lock();
            --running;
            if (!r.is_null()) results.push_back(std::move(r));
            if (input && inputFailing) {
                // Failing input: drop what is queued behind it too.
                for (auto it = appJobs.begin(); it != appJobs.end();) {
                    if (!jsafe::boolean(it->cmd, "reply", true)) { ++inputDropped; it = appJobs.erase(it); }
                    else ++it;
                }
            }
            cv.notify_all();
        }
        lock.unlock();
        if (app) runnerLink.close();
    }

    void logRefusal(const string& group, const string& reason) {
        lock_guard<mutex> lock(mu);
        auto now = chrono::steady_clock::now();
        auto& state = refusalLogs[group];
        ++state.second;
        if (state.first == chrono::steady_clock::time_point{} ||
            now - state.first >= chrono::minutes(10)) {
            string line = "refused '" + group + "' from the fleet server (" + reason + ")";
            if (state.first != chrono::steady_clock::time_point{})
                line += ", " + to_string(state.second) + " more since the last line";
            eventLog(line);
            state = {now, 0};
        }
    }

    // Run one command. The reply to post ({id, ok, result|error}), or null
    // when none goes out from here (reboot: the loop answers; input).
    Json execute(const Json& m) {
        string id = jsafe::str(m, "id");
        string action = jsafe::str(m, "action");
        bool wantsReply = jsafe::boolean(m, "reply", true);
        Json reply = {{"id", id}};

        string refusal = commandRefusal(opt, action);
        if (!refusal.empty()) {
            const string group = action == "rollback" ? "update" : action;
            const string reason = opt.monitorOnly ? "--monitor-only" : "--deny-" + group;
            logRefusal(group, reason);
            if (!wantsReply) return Json();
            reply["ok"] = false;
            reply["error"] = refusal;
            return reply;
        }

        if (action == "restart") {
            // At most one remote restart per kRemoteRestartInterval: a double
            // click or a repeated request restarts the app once. The
            // supervisor's own restarts (exit, hang) are not counted.
            auto now = chrono::steady_clock::now();
            lock_guard<mutex> stateLock(g_updateMutex);
            if (g_updateHold && !g_updateCanEnd) {   // built; about to start
                reply["ok"] = true;
                reply["result"] = {{"message", "the app is stopped for an update; it starts when the update is over"}};
            } else if (lastRemoteRestart && now - *lastRemoteRestart < kRemoteRestartInterval) {
                auto ago = chrono::duration_cast<chrono::seconds>(now - *lastRemoteRestart).count();
                reply["ok"] = false;
                reply["error"] = "restart refused: the last remote restart was requested " +
                                 to_string(ago) + " s ago (at most one per " +
                                 to_string(kRemoteRestartInterval.count()) + " s)";
            } else if (g_updateCanEnd) {
                // The way out of a step that never ends. The app starts, or is
                // restarted, once the update is over.
                lastRemoteRestart = now;
                g_updateRestart = true;
                reply["ok"] = true;
                reply["result"] = {{"message", g_updateHold
                    ? "restart initiated: the running update is ended and the app is started on the previous binary"
                    : "restart initiated: the running update is ended, then the app is restarted"}};
            } else {
                lastRemoteRestart = now;
                g_restartRequested = true;
                reply["ok"] = true;
                reply["result"] = {{"message", "restart initiated"}};
            }
        } else if (action == "reboot") {
            lock_guard<mutex> stateLock(g_updateMutex);
            string why = rebootRefusal();
            if (!why.empty()) {
                reply["ok"] = false;
                reply["error"] = why;
            } else {
                // Who asked, as the server names it; it goes into the event text.
                string by = jsafe::str(m, "by");
                for (char& c : by) if ((unsigned char)c < 0x20) c = ' ';
                if (by.size() > 120) by.resize(120);
                {
                    lock_guard<mutex> lock(g_rebootMutex);
                    g_rebootCmdId = id;
                    g_rebootBy = by.empty() ? "an operator" : by;
                }
                g_rebootPending = true;
                g_rebootRequested = true;
                // Answered by the supervision loop once the reboot command ran.
                return Json();
            }
        } else if (action == "update") {
            if (g_rebootPending) {
                reply["ok"] = false;
                reply["error"] = "a reboot is in progress; try again after it";
            } else if (g_updateRunning) {
                reply["ok"] = false;
                reply["error"] = "an update is already running";
            } else {
                auto started = startUpdateJob(opt);
                reply["ok"] = started.ok;
                if (started.ok) reply["result"] = {{"message", started.text}};
                else reply["error"] = started.text;
            }
        } else if (action == "rollback") {
            fs::path prev = opt.runPath + ".prev";
            error_code ec;
            unique_lock<mutex> stateLock(g_updateMutex);
            if (g_rebootPending) {
                reply["ok"] = false;
                reply["error"] = "a reboot is in progress; try again after it";
            } else if (g_updateRunning && !g_updateWaiting) {
                reply["ok"] = false;
                reply["error"] = "an update is running; wait for it to finish";
            } else {
                stateLock.unlock();
                lock_guard<mutex> binaryLock(g_updateBinaryMutex);
                {
                    lock_guard<mutex> lock(g_updateMutex);
                    if (g_updateRunning && !g_updateWaiting) {
                        reply["ok"] = false;
                        reply["error"] = "an update is running; wait for it to finish";
                        return reply;
                    }
                }
                bool kept = fs::exists(prev, ec);
                if (!kept && !ec) {
                    reply["ok"] = false;
                    reply["error"] = "no previous binary kept (no update has run here)";
                    return reply;
                }
                string reason;
                if (!restorePreviousBinary(opt.runPath, reason)) {
                    reply["ok"] = false;
                    reply["error"] = "restoring previous binary failed: " + reason;
                } else {
                    markUpdateFailed();
                    eventLog("[update] manual rollback: previous binary restored; restarting");
                    lock_guard<mutex> lock(g_updateMutex);
                    ++g_updateGeneration;
                    g_updateVerify = false;
                    g_updateBackupMade = false;
                    g_updateCheckOpen = false;
                    g_updateRestoreFailed = false;
                    g_updateRolledBack = true;
                    g_updateWaitCancelled = g_updateWaiting;
                    g_restartRequested = true;
                    reply["ok"] = true;
                    reply["result"] = {{"message", g_updateWaiting
                        ? "previous binary restored; restarting. The waiting update was cancelled."
                        : "previous binary restored; restarting"}};
                }
            }
        } else if (action == "list_tools" || action == "call") {
            // The runner's own connection (never the supervision loop's):
            // kept while live input flows (runnerLoop closes it after
            // kRunnerIdle without a call), closed after a lone tool call.
            // Live input gets a short timeout: nobody waits for it, and a
            // hung app must not hold the queue for long.
            if (!runnerLink.open(wantsReply ? chrono::milliseconds(10000)
                                            : chrono::milliseconds(kInputTimeoutSec * 1000),
                                 [this] { return g_stop.load() || stopFlag.load(); })) {
                reply["ok"] = false;
                reply["error"] = "no free connection to the app (start's " +
                                 to_string(kMaxAppConnections) + " are busy)";
            } else {
                AppClient& cli = runnerLink.cli(wantsReply ? 10 : kInputTimeoutSec);
                if (action == "list_tools") {
                    if (auto r = callRpc(cli, "tools/list")) {
                        reply["ok"] = true;
                        reply["result"] = *r;
                    } else {
                        reply["ok"] = false;
                        reply["error"] = "app did not answer tools/list";
                    }
                } else {
                    string tool = jsafe::str(m, "tool");
                    // The app exposes only the tools it registered.
                    bool toolError = false;
                    string errorText;
                    if (opt.noScreenshots && isImageTool(tool)) {
                        // Refused by name before the app is asked: no pixels read.
                        reply["ok"] = false;
                        reply["error"] = kNoScreenshotsError;
                    } else if (auto r = callTool(cli, tool, jsafe::object(m, "args"), {}, &toolError, &errorText)) {
                        // Catch-all for tools not on the list (e.g. an app's own
                        // tool that returns an image block): withhold the image.
                        if (opt.noScreenshots && r->is_object() && r->contains("mimeType") &&
                            r->contains("data")) {
                            reply["ok"] = false;
                            reply["error"] = kNoScreenshotsError;
                        } else {
                            reply["ok"] = true;
                            reply["result"] = *r;
                            if (toolError) reply["isError"] = true;
                        }
                    } else {
                        reply["ok"] = false;
                        reply["error"] = toolError && !errorText.empty() ? errorText.substr(0, 2000)
                                                                     : "tool call failed or app unresponsive";
                        if (toolError) reply["isError"] = true;
                    }
                }
            }
            auto now = chrono::steady_clock::now();
            runnerUsedAt = now;
            if (!wantsReply) runnerInputAt = now;
            // A tool call with no live input around (the tool console, an
            // app_call): its connection would only sit idle on a worker.
            if (wantsReply && now - runnerInputAt > kRunnerIdle) runnerLink.close();
        } else {
            reply["ok"] = false;
            reply["error"] = "unknown action";
        }

        if (wantsReply) return reply;
        // Live input: nobody waits for it. Failures are logged once per
        // streak; while they last, queued input is dropped.
        bool ok = reply.value("ok", false);
        lock_guard<mutex> lock(mu);
        if (!ok && !inputFailing) {
            logWarning("anchorbolt") << "live input " << jsafe::str(m, "tool") << " failed: "
                                     << jsafe::str(reply, "error") << "; dropping queued input";
        } else if (ok && inputFailing) {
            logNotice("anchorbolt") << "live input works again (" << inputDropped << " dropped)";
            inputDropped = 0;
        }
        inputFailing = !ok;
        if (!ok) {
            inputRetryAt = chrono::steady_clock::now() + kInputRetry;
            inputFailUp = g_appUp;
        }
        return Json();
    }

    // --- live ------------------------------------------------------------

    // Start the capture thread (mu held, not running). A stopped thread may
    // still be finishing its last screenshot call; the generation tells it
    // to exit without touching the new run.
    void startLive() {
        liveRunning = true;
        uint64_t gen = ++liveGen;
        liveStopReason = "nobody watching";
        ladder.restart(chrono::steady_clock::now());
        eventLog(string("live stream started (") +
                 liveModeName(ladder.mode()) + ", " +
                 "fps " + to_string(ladder.fps(liveTarget())) +
                 ", step " + to_string(ladder.step()) +
                 ": width " + liveWidthText(ladder.width(liveCap()), liveNativePx()) +
                 ", quality " + to_string(ladder.quality()) +
                 "; max width " + to_string(liveCap()) + ")");
        logNotice("anchorbolt") << "live stream started";
        ++alive;
        thread([c = self.lock(), gen]() { c->liveLoop(gen); c->exitThread(); }).detach();
    }

    // Ask the app's screenshot tool for a frame every 1/fps and hand each
    // JPEG to the upload slots. A call takes 2-5 of the app's frames
    // (capture, fence, encode on a worker), longer than a 30 fps interval,
    // and the app takes several at once at the same latency each, so the
    // calls overlap: up to ceil(latency x fps) of them (latency: the
    // slowest of the last kLatencyWindow), at most kMaxCaptures, each on
    // its own capture thread and connection (never the supervision
    // loop's; reused when this app's version supports it). The
    // calls also stay within the app connections the health poll and the
    // runner leave (kMaxAppConnections): when one of them needs a slot, a
    // capture gives its connection back after its call. A reply that comes back
    // after a later call's already went up is dropped: frames go out in
    // call order.
    //
    // Failures back off. A hidden/occluded window fails at once, and a window
    // that renders no frame fails only after ~5 s while holding one of the
    // app's few MCP worker threads. Asking at the requested fps through that
    // would just keep the app's workers busy for nothing, so after
    // kLiveFailsBeforeBackoff misses in a row we ask once per kLiveBackoff
    // (counted from the END of the failed call), one call at a time, until a
    // frame succeeds; the state change is logged once each way. The read
    // timeout is longer than the app's own 5 s capture timeout so we never
    // give up on a call the app is still working on and stack another behind it.
    static constexpr int kLiveFailsBeforeBackoff = 3;
    static constexpr chrono::seconds kLiveBackoff{5};
    static constexpr int kMaxCaptures = 3;      // tc_get_screenshot calls at once
    static constexpr int kMaxUploadSlots = 4;   // live frame POSTs at once (each holds a serve worker)
    static constexpr size_t kLatencyWindow = 30;   // captures the latency is taken over

    bool liveCurrent(uint64_t gen) const { return liveRunning && liveGen == gen && !g_stop; }

    // The frame width cap for the current mode (mu held): the server's
    // maxWidth (its --live-max-width or less for a browser), within
    // 1280 for speed and 1920 for balanced. Detail sends the window at its
    // own size however slow the link: held only to this venue's limit and
    // to a --live-max-width set explicitly, not to serve's default cap nor
    // to the browsers' w (a browser scales the frame down to show it).
    int liveCap() const {
        int cap = liveMaxWidth;
        switch (liveModeWant) {
            case LiveMode::Speed: return min(cap, 1280);
            case LiveMode::Detail:
                return liveMaxWidthSet ? liveServerMaxW : control::kLiveMaxWidthLimit;
            default: return min(cap, 1920);   // balanced
        }
    }
    // The target fps (mu held): control::kLiveMaxFps; in speed no more
    // than the app's own frame rate (health), which it could not show,
    // but at least kSpeedMinFps: an event-driven or idle app reports 1-2
    // fps and would leave speed below balanced. While live input came in
    // the last kSpeedInputSec (someone is driving it), the full rate.
    static constexpr int kSpeedMinFps = 10;
    static constexpr int kSpeedInputSec = 2;
    int liveTarget() const {
        int t = control::kLiveMaxFps;
        int app = g_appFps;
        if (liveModeWant == LiveMode::Speed && app > 0 &&
            chrono::steady_clock::now() - liveInputAt > chrono::seconds(kSpeedInputSec))
            t = min(t, max(app, kSpeedMinFps));
        return t;
    }

    // Add `crop` (livecrop) to this capture's arguments when the server
    // says a browser's mouse is over the frame, the app takes `crop` (its
    // tools/list schema, checked once per app launch, by one capture
    // thread) and the frame will be scaled down. True when added. Called
    // without mu.
    // checked (optional): set when this call asked tools/list.
    bool addCrop(AppClient& cli, Json& args, int width, int cropQuality, bool* checked = nullptr) {
        uint64_t launch = g_appLaunch;
        bool check = false;
        {
            lock_guard<mutex> lock(mu);
            syncLaunch();
            if (!liveFocus) return false;
            check = cropAble < 0 && !cropChecking && chrono::steady_clock::now() >= cropCheckAt;
            if (check) cropChecking = true;
        }
        if (checked) *checked = check;
        if (check) {
            int able = -1;
            if (auto r = callRpc(cli, "tools/list")) {
                able = 0;
                for (auto& t : jsafe::array(*r, "tools"))
                    if (jsafe::str(t, "name") == "tc_get_screenshot" &&
                        jsafe::object(jsafe::object(t, "inputSchema"), "properties").contains("crop"))
                        able = 1;
            }
            lock_guard<mutex> lock(mu);
            if (cropLaunch != launch) return false;
            cropChecking = false;
            cropAble = able;
            if (able < 0) cropCheckAt = chrono::steady_clock::now() + chrono::seconds(5);
            else if (able == 0) logNotice("anchorbolt") << "live view: the app's tc_get_screenshot has no crop"
                                                           " (TrussC before #2002): no full-resolution crops";
            else logNotice("anchorbolt") << "live view: the app's tc_get_screenshot takes crop";
        }
        lock_guard<mutex> lock(mu);
        if (!liveFocus || cropAble != 1 || shotSrcW <= 0 || width >= shotSrcW) return false;
        // The browser shows the frame no wider than it is: a crop would
        // be scaled down to the same detail.
        if (liveFocusW > 0 && width >= liveFocusW) return false;
        // dpiScale of the last reply; before one says, the window's px
        // over its points, else 1.
        int winW = g_appWinW, winH = g_appWinH;
        double dpi = shotDpi > 0 ? shotDpi : winW > 0 ? (double)shotSrcW / winW : 1.0;
        double ptW = winW > 0 ? winW : shotSrcW / dpi;
        double ptH = winH > 0 ? winH : shotSrcH / dpi;
        auto r = livecrop::rect(liveFocusX, liveFocusY, ptW, ptH, dpi);
        args["crop"] = {r[0], r[1], r[2], r[3]};
        args["cropQuality"] = cropQuality;
        return true;
    }

    // A new app launch (mu held): what the last one's captures said
    // about its window and crops is forgotten.
    void syncLaunch() {
        uint64_t launch = g_appLaunch;
        if (cropLaunch == launch) return;
        cropLaunch = launch;
        cropAble = -1;
        cropCheckAt = {};
        cropChecking = false;
        shotSrcW = shotSrcH = 0;
        shotDpi = 0;
    }
    // The window's px width for this launch (mu held; 0 = no capture
    // has said yet), for the log lines.
    int liveNativePx() const { return cropLaunch == g_appLaunch ? shotSrcW : 0; }

    // What a capture's reply tells about the window (mu held). An app
    // that answered a `crop` with one image ignores it (TrussC before
    // #2002 does not check arguments): no crops until it restarts.
    void tookShot(const livecrop::Shot& shot, bool cropAsked) {
        if (shot.dpiScale > 0) shotDpi = shot.dpiScale;
        if (shot.sourceWidth > 0) {
            shotSrcW = shot.sourceWidth;
            shotSrcH = shot.sourceHeight;
        } else if (shotDpi > 0 && g_appWinW > 0) {
            // Not said: the window's points (health) times dpiScale.
            shotSrcW = (int)lround(g_appWinW * shotDpi);
            shotSrcH = (int)lround(g_appWinH * shotDpi);
        }
        if (cropAsked && !shot.hasCrop && cropAble == 1) {
            cropAble = 0;
            logNotice("anchorbolt") << "live view: the app returned one image for a crop (it ignores"
                                       " crop): no full-resolution crops until it restarts";
        }
    }

    // A frame's "window" (mu held, after tookShot): the window in points
    // and its dpiScale. The capture's own px size over its dpiScale first
    // (it is this very frame's window), else the app's health (points;
    // dpiScale from an earlier capture, 0 = not known). null when
    // neither says: the dashboard then waits for health.
    Json windowJson(const livecrop::Shot& shot) const {
        double dpi = shot.dpiScale > 0 ? shot.dpiScale : shotDpi;
        long w = 0, h = 0;
        if (shot.sourceWidth > 0 && shot.sourceHeight > 0 && dpi > 0) {
            w = lround(shot.sourceWidth / dpi);
            h = lround(shot.sourceHeight / dpi);
        } else if (g_appWinW > 0 && g_appWinH > 0) {
            w = g_appWinW;
            h = g_appWinH;
        }
        if (w <= 0 || h <= 0) return Json();
        return Json{{"width", w}, {"height", h}, {"dpiScale", dpi}};
    }

    // One capture to make: its number (call order) and the step's settings.
    struct Ticket { uint64_t no; int step, width, quality, cropQuality; };
    // One live run's captures (mu): the issuer hands tickets to the
    // capture threads and they report back.
    struct Captures {
        condition_variable cv;
        deque<Ticket> tickets;
        int inflight = 0;                 // handed out, reply not in yet
        uint64_t issued = 0, delivered = 0;   // ticket numbers
        int fails = 0;                    // failed replies in a row
        bool backoff = false;
        chrono::steady_clock::time_point retryAt{};   // backoff: next call
        array<bool, kMaxCaptures> busy{};     // capture thread i has a ticket
        array<bool, kMaxCaptures> linked{};   // ...holds an open connection
        atomic<int> held{0};              // this run's threads holding a slot
        bool done = false;
    };

    void liveLoop(uint64_t gen) {
        Captures caps;
        vector<thread> workers;
        for (int i = 0; i < kMaxCaptures; ++i)
            workers.emplace_back([this, &caps, gen, i]() { captureLoop(caps, gen, i); });
        auto next = chrono::steady_clock::now();
        while (liveCurrent(gen)) {
            // Safety stop: the server's replies keep saying "live" while a
            // browser watches; 10 s without that (server gone) ends it.
            if (nowNs() - liveWantNs.load() > 10LL * 1000 * 1000 * 1000) {
                lock_guard<mutex> lock(mu);
                if (liveGen == gen) {
                    liveRunning = false;
                    liveStopReason = "idle timeout";
                }
                break;
            }
            string change;
            int fps;
            bool backoff;
            {
                lock_guard<mutex> lock(mu);
                auto now = chrono::steady_clock::now();
                fps = ladder.fps(liveTarget());
                backoff = caps.backoff;
                const bool detail = ladder.mode() == LiveMode::Detail;
                auto issue = [&]() {
                    caps.tickets.push_back(Ticket{++caps.issued, ladder.step(), ladder.width(liveCap()),
                                                  ladder.quality(), ladder.cropQuality()});
                    ++caps.inflight;
                    caps.cv.notify_all();   // the first idle thread takes it
                };
                if (backoff) {
                    if (caps.inflight == 0 && now >= caps.retryAt) issue();
                    ladder.restart(now);
                } else {
                    // As many calls at once as one takes frame intervals;
                    // a tick with all of them out is skipped.
                    int limit = std::clamp((int)ceil(captureMs * fps / 1000.0), 1, kMaxCaptures);
                    // ...and no more than the slots this run holds plus the
                    // free ones (an earlier run's captures may still hold some).
                    limit = min(limit, g_appConns.freeSlots() + caps.held.load());
                    // Detail: the frame rate is what the link carries. A
                    // capture only when its frame will find a slot free
                    // (none waiting, captures and uploads under the slots),
                    // so a slow link does not make the app capture
                    // full-size frames that are then dropped.
                    bool room = !detail || (pendingFrame.empty() && caps.inflight + uploading < uploadSlots);
                    if (caps.inflight < limit && room) issue();
                    change = ladder.tick(now, liveTarget(), liveCap(), liveNativePx());
                    fps = ladder.fps(liveTarget());
                    // Enough upload slots to keep a frame per interval
                    // going over the round trip, plus one. Detail's large
                    // frames take two: more would only split the link.
                    int slots = std::clamp((int)ceil(ladder.roundTripMs() * fps / 1000.0) + 1, 2,
                                           detail ? 2 : kMaxUploadSlots);
                    if (slots != uploadSlots) {
                        uploadSlots = slots;
                        cv.notify_all();
                    }
                }
            }
            if (!change.empty()) logNotice("anchorbolt") << change;
            // Pace to the target fps (a backoff checks for its retry time),
            // sleeping in slices so stop stays snappy. A late tick does not
            // bunch up the next ones.
            auto now = chrono::steady_clock::now();
            auto interval = chrono::duration_cast<chrono::steady_clock::duration>(
                chrono::duration<double>(1.0 / fps));
            next = backoff ? now + chrono::milliseconds(50) : max(next + interval, now);
            while (liveCurrent(gen) && chrono::steady_clock::now() < next) {
                this_thread::sleep_for(min<chrono::steady_clock::duration>(
                    chrono::milliseconds(10), next - chrono::steady_clock::now()));
            }
        }
        {
            lock_guard<mutex> lock(mu);
            caps.done = true;
        }
        caps.cv.notify_all();
        for (auto& t : workers) t.join();   // a call in flight ends within its timeout
        string reason;
        {
            lock_guard<mutex> lock(mu);
            if (liveGen != gen) return;   // a newer run took over: it logs its own stop
            pendingFrame.clear();
            pendingCrop.clear();
            pendingCropRect = Json();
            pendingWindow = Json();
            reason = stopping ? "shutdown" : liveStopReason;
        }
        eventLog("live stream stopped (" + reason + ")");
        logNotice("anchorbolt") << "live stream stopped (" << reason << ")";
    }

    // One capture thread (index i) of a live run: takes a ticket, asks
    // the app, and hands the frame to the upload slots unless a later one
    // went first. When this app supports reuse, a ticket goes to an idle
    // thread with an open connection first (the lowest such). Otherwise
    // each call opens and closes its own. A connection is given back
    // (closed) when the health poll or the
    // runner waits for one, or after kCaptureIdle without a ticket (live
    // slowed down), before the app's 1 s loopback idle timeout.
    // The next ticket opens it again.
    static constexpr chrono::milliseconds kCaptureIdle{500};
    void captureLoop(Captures& caps, uint64_t gen, int i) {
        AppLink link(opt.port, true);
        auto usedAt = chrono::steady_clock::now();
        // A wait for a slot ends with this run (live stopped, or stop).
        AppConnCancel cancel = [this, gen] { return !liveCurrent(gen); };
        // Slots are taken and given back here only, so caps.held stays
        // this run's count (called without mu).
        auto openSlot = [&](chrono::milliseconds wait) {
            if (link.isOpen()) return true;
            if (!link.open(wait, cancel)) return false;
            ++caps.held;
            return true;
        };
        auto closeSlot = [&](bool yielded) {
            if (!link.isOpen()) return;
            link.close(yielded);
            --caps.held;
        };
        // Between two calls of one capture (tools/list, then the shot; a
        // multi-window retry): the slot goes back and is taken again.
        // A transport retry stays inside the same slot.
        auto reslot = [&] {
            closeSlot(false);
            return openSlot(chrono::seconds(2));
        };
        unique_lock<mutex> lock(mu);
        auto mine = [&] {
            if (caps.done) return true;
            if (caps.tickets.empty()) return false;
            const bool me = caps.linked[i];
            for (int j = 0; j < kMaxCaptures; ++j) {
                if (j == i || caps.busy[j]) continue;
                // An idle thread with a connection goes first, then the lowest.
                if (caps.linked[j] && !me) return false;
                if (caps.linked[j] == me && j < i) return false;
            }
            return true;
        };
        auto giveBack = [&](bool yielded) {
            lock.unlock();
            closeSlot(yielded);
            lock.lock();
            caps.linked[i] = false;
            caps.cv.notify_all();   // a ticket may now be another thread's
        };
        for (;;) {
            while (!mine()) {
                if (!link.isOpen()) {
                    caps.cv.wait(lock);
                    continue;
                }
                caps.cv.wait_for(lock, chrono::milliseconds(20));
                if (mine()) break;
                if (g_appConns.claimYield()) giveBack(true);
                else if (chrono::steady_clock::now() - usedAt > kCaptureIdle) giveBack(false);
            }
            if (caps.done) break;
            Ticket t = caps.tickets.front();
            caps.tickets.pop_front();
            caps.busy[i] = true;
            if (!caps.tickets.empty()) caps.cv.notify_all();   // the next thread up takes it
            lock.unlock();
            // The issuer counted the room; a waiter that came since goes first.
            bool linked = openSlot(chrono::seconds(2));
            optional<livecrop::Shot> shot;
            bool cropAsked = false, checked = false;
            auto sentAt = chrono::steady_clock::now();
            Json args = {{"format", "jpg"}, {"width", t.width}, {"quality", t.quality}};
            if (linked) {
                AppClient& cli = link.cli(7);
                cropAsked = addCrop(cli, args, t.width, t.cropQuality, &checked);
                if (checked) linked = reslot();
            }
            if (linked) {
                AppClient& cli = link.cli(7);
                sentAt = chrono::steady_clock::now();
                if (auto r = callTool(cli, "tc_get_screenshot", args, reslot)) {
                    shot = livecrop::parse(*r);
                    if (shot->jpg.empty()) shot.reset();
                }
            }
            auto now = chrono::steady_clock::now();
            const int64_t capturedAt = unixMs();   // the frame's "at"
            usedAt = now;
            lock.lock();
            --caps.inflight;
            caps.busy[i] = false;
            caps.linked[i] = link.isOpen();
            caps.cv.notify_all();   // a ticket waiting for this thread
            if (link.isOpen()) {
                bool yielded = g_appConns.claimYield();
                if (yielded || !captureKeepsConnections()) giveBack(yielded);
            }
            // No slot in time: the ticket is skipped, not a failed capture
            // (in a backoff, the next one still waits for retryAt).
            if (!linked) {
                if (caps.backoff) caps.retryAt = now + kLiveBackoff;
                continue;
            }
            if (shot) {
                g_appFrameNs = now.time_since_epoch() / chrono::nanoseconds(1);
                // The app's latency: how many calls overlap. The slowest of
                // the last ~second, so a call a little over the interval
                // now and then does not cost a frame.
                captureLat.push_back(chrono::duration<double, milli>(now - sentAt).count());
                if (captureLat.size() > kLatencyWindow) captureLat.pop_front();
                captureMs = *max_element(captureLat.begin(), captureLat.end());
                tookShot(*shot, cropAsked);
                if (shot->cropSourceWidth == 0) {
                    shot->cropSourceWidth = shotSrcW;
                    shot->cropSourceHeight = shotSrcH;
                }
                if (t.no > caps.delivered && liveGen == gen && liveRunning) {
                    caps.delivered = t.no;
                    // Every slot busy: the newer frame replaces the waiting one.
                    ladder.captured(uploading >= uploadSlots || !pendingFrame.empty());
                    pendingFrame = std::move(shot->jpg);
                    pendingCrop.clear();
                    pendingCropRect = Json();
                    if (cropAsked && !shot->cropJpg.empty() && shot->cropSourceWidth > 0 &&
                        shot->cropSourceHeight > 0) {
                        pendingCrop = std::move(shot->cropJpg);
                        pendingCropRect = {{"x", shot->x}, {"y", shot->y}, {"w", shot->w}, {"h", shot->h},
                                           {"sourceWidth", shot->cropSourceWidth},
                                           {"sourceHeight", shot->cropSourceHeight}};
                    }
                    pendingWindow = windowJson(*shot);
                    pendingNo = ++frameNo;
                    pendingStep = t.step;
                    pendingAt = capturedAt;
                    cv.notify_all();
                }
                caps.fails = 0;
                if (caps.backoff) {
                    caps.backoff = false;
                    logNotice("anchorbolt") << "live view: screenshots work again; back to "
                                            << ladder.fps(liveTarget()) << " fps";
                }
            } else {
                if (++caps.fails >= kLiveFailsBeforeBackoff && !caps.backoff) {
                    caps.backoff = true;
                    logWarning("anchorbolt") << "live view: " << caps.fails
                                             << " screenshot failures in a row (window hidden or not rendering?);"
                                             << " retrying every " << kLiveBackoff.count() << "s";
                }
                if (caps.backoff) caps.retryAt = now + kLiveBackoff;
            }
        }
    }

    // One upload slot (index i; slots from uploadSlots on wait): sends the
    // newest captured frame and takes the reply like a control poll's. A
    // frame with a crop goes as one body (Frames.h): the batch header,
    // the frame, then the crop, so the two stay paired and the ladder
    // times both.
    void uploadLoop(int i) {
        tcx::curl::HttpClient cli;
        cli.setBaseUrl(opt.serverUrl);
        cli.setTimeout(5);
        if (!opt.token.empty()) cli.setBearerToken(opt.token);
        unique_lock<mutex> lock(mu);
        for (;;) {
            cv.wait(lock, [&] { return stopping || (!pendingFrame.empty() && i < uploadSlots); });
            if (stopping) break;
            const string usedId = opt.identity->id();
            if (usedId.empty()) {
                cv.wait_for(lock, chrono::seconds(1), [&] { return stopping; });
                continue;
            }
            const string path = string(proto::kPrefix) + usedId + "/live";
            string jpg, crop;
            jpg.swap(pendingFrame);
            crop.swap(pendingCrop);
            Json cropRect, window;
            cropRect.swap(pendingCropRect);
            window.swap(pendingWindow);
            uint64_t no = pendingNo;
            int step = pendingStep;
            int64_t at = pendingAt;
            // A detail frame is the window's own size: give it time on a
            // slow link (the others are small enough for 5 s).
            const int timeoutSec = ladder.mode() == LiveMode::Detail ? 30 : 5;
            vector<string> acks(ackPending.begin(), ackPending.end());
            ++uploading;
            lock.unlock();
            string body;
            frames::append(body, dumpSafe(venueRequest({{"run", run}, {"uptime", machineUptimeSec()},
                                                       {"ack", acks}})));
            Json fh = {{"frame", no}, {"at", at}, {"step", step}};
            if (!window.is_null()) fh["window"] = window;
            frames::append(body, dumpSafe(fh), jpg);
            if (!crop.empty() && !cropRect.is_null())
                frames::append(body, dumpSafe(Json{{"crop", cropRect}}), crop);
            cli.setTimeout(timeoutSec);
            auto sentAt = chrono::steady_clock::now();
            auto res = cli.request("POST", path, body, frames::kContentType);
            double ms = chrono::duration<double, milli>(chrono::steady_clock::now() - sentAt).count();
            Json j = jsafe::parse(res.body, jsafe::kMaxAppNesting);
            lock.lock();
            --uploading;
            bool ok = res.statusCode == 200 && noteProtocol(j);
            if (!ok) {
                string why = venueRefusal(res.statusCode, j);
                if (!why.empty()) noteVersionMismatch("live frames", res.statusCode, why);
            }
            if (res.statusCode == 401 || res.statusCode == 403) {
                opt.identity->refused(usedId);
                if (!liveRefusedWarned) {   // said once, like the command channel
                    liveRefusedWarned = true;
                    logWarning("anchorbolt") << "live frames: the fleet server refused us (HTTP "
                                             << res.statusCode << "): check the agent token";
                }
            } else if (ok) {
                liveRefusedWarned = false;
            }
            ladder.posted(ms, ok);
            if (ok) {
                for (auto& id : acks) ackPending.erase(id);
                takeReply(j);
            }
        }
    }

    static constexpr int kInputTimeoutSec = 2;   // live input: app read timeout
    static constexpr int kInputStaleSec = 3;     // live input older than this is dropped
    static constexpr chrono::seconds kInputRetry{1};   // failing input: probe interval
    static constexpr chrono::seconds kRunnerIdle{1};   // the runner's connection: closed after this idle

    struct Job {
        Json cmd;
        chrono::steady_clock::time_point at;   // when it arrived
    };

    const StartOptions opt;
    const string run;          // this process: serve never hands a command to two runs
    weak_ptr<Core> self;

    mutable mutex mu;          // guards everything below that is not atomic
    map<string, pair<chrono::steady_clock::time_point, uint64_t>> refusalLogs;
    bool liveRefusedWarned = false;   // live frames got 401/403 (said once)
    condition_variable cv;
    bool stopping = false;
    chrono::steady_clock::time_point deadline;
    int alive = 0;             // threads still running

    set<string> seen;          // command ids received in this run
    deque<string> seenOrder;   // ...oldest first, bounded
    set<string> ackPending;    // received; the server has not seen the ack yet
    vector<Json> results;      // finished; not delivered yet
    deque<Job> quickJobs;      // received, not run yet: restart, reboot, update, ...
    deque<Job> appJobs;        // ...tool calls and live input (they wait on the app)
    int running = 0;           // commands being run right now
    chrono::steady_clock::time_point fastUntil{}, notBefore{};
    int hintMs = 0;            // the server's pollMs
    bool soloResults = false;  // after a 413: one result per poll until they are out
    size_t maxAcceptedPoll = 0;   // largest control poll body the server took (this process)
    bool bareNext = false;     // the next poll goes without results (re-measure after a 413)

    atomic<bool> liveRunning{false};
    atomic<uint64_t> liveGen{0};
    string liveStopReason;
    atomic<int> liveMaxWidth{control::kLiveDefaultMaxWidth};   // the server's cap
    LiveMode liveModeWant = LiveMode::Balanced;   // the server's live.mode
    bool liveMaxWidthSet = false;   // live.maxWidthSet: serve's cap was set explicitly
    int liveServerMaxW = control::kLiveDefaultMaxWidth;   // live.serverMaxWidth: serve's --live-max-width
    atomic<int64_t> liveWantNs{0};   // last reply that asked for live
    LiveLadder ladder;         // width and quality; kept across streams of this run
    string pendingFrame;       // newest captured frame waiting for a slot
    string pendingCrop;        // ...its crop ("" = none)
    Json pendingCropRect;      // ...the crop's rect and the window in px (null = no crop)
    Json pendingWindow;        // ...the frame's window (null = not known)
    uint64_t pendingNo = 0, frameNo = 0;
    int pendingStep = 0;       // ...and the step it was taken at
    int64_t pendingAt = 0;     // ...and when it was captured (venue unix ms)
    int uploading = 0;         // upload slots with a frame in flight
    int uploadSlots = 2;       // ...slots in use now (2 to kMaxUploadSlots, by the round trip)
    double captureMs = 0;      // a capture's latency: the slowest of captureLat (0 = none yet)
    deque<double> captureLat;  // ...the last kLatencyWindow captures, ms
    // The crop (livecrop): the server's focus, and per app launch whether
    // the app takes `crop` and what its last capture said about the window.
    bool liveFocus = false;
    double liveFocusX = 0, liveFocusY = 0;
    int liveFocusW = 0;   // focus.w: the browser's shown width, device px
    uint64_t cropLaunch = 0;
    int cropAble = -1;         // -1 = not known yet, 0 = no, 1 = yes
    bool cropChecking = false; // a capture thread is asking tools/list
    chrono::steady_clock::time_point cropCheckAt{};   // tools/list retry
    int shotSrcW = 0, shotSrcH = 0;   // the window in px (sourceWidth/Height)
    double shotDpi = 0;

    bool inputFailing = false; // the last live input failed
    chrono::steady_clock::time_point inputRetryAt{};  // failing: next probe
    uint64_t inputFailUp = 0;  // g_appUp when the last input failed
    chrono::steady_clock::time_point liveInputAt{};   // the last live input came in
    uint64_t inputDropped = 0;

    // quick runner only
    optional<chrono::steady_clock::time_point> lastRemoteRestart;
    // app runner only (no lock): its connection to the app, when it was
    // last used and when it last carried live input
    AppLink runnerLink{opt.port, false};
    atomic<bool> stopFlag{false};   // stopping, readable without mu (a slot wait's cancel)
    chrono::steady_clock::time_point runnerUsedAt{}, runnerInputAt{};
};

CommandChannel::CommandChannel(const StartOptions& opt, const string& run) : core_(make_shared<Core>(opt, run)) {
    Core::launch(core_);
}

void CommandChannel::reply(const string& id, bool ok, const string& text) {
    Json r = {{"id", id}, {"ok", ok}};
    if (ok) r["result"] = {{"message", text}};
    else r["error"] = text;
    core_->addResult(std::move(r));
}

void CommandChannel::stop() { core_->stop(); }

bool CommandChannel::shutdown() {
    core_->stop();
    return core_->waitDone();
}

} // namespace startimpl
