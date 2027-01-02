// anchorbolt start: the remote desktop scanner (RemoteDesktop.h does the scan).
#pragma once
#include "StartInternal.h"

namespace startimpl {

// A thread of its own scans while the server wants it, at once and then
// every 10 minutes, off the supervision loop and the live view; a
// remote-desktop record carries the report when it changed, when the server
// starts wanting it, and again once an hour (a server that lost it gets it
// back).
// Joined when start ends: a running tool is killed at once.
class RdScanner {
public:
    // ANCHORBOLT_TEST_RD_INTERVAL_SEC replaces the 10 minutes: a TEST HOOK ONLY.
    // The environment is copied here, on the main thread (see rdesk::Env).
    // workDir: the tools' private cwd (each scan creates and removes it).
    explicit RdScanner(const fs::path& workDir) : env_(rdesk::snapshotEnv()) {
        const char* v = getenv("ANCHORBOLT_TEST_RD_INTERVAL_SEC");
        int n = v && *v ? atoi(v) : 0;
        intervalSec_ = n > 0 ? n : 600;
        env_.stop = &stop_;
        env_.workDir = workDir;
        thread_ = thread([this] { run(); });
    }
    ~RdScanner() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        // A scan ended early may have left its dir; the parent goes too
        // when nothing else is in it.
        error_code ec;
        if (!env_.workDir.empty()) {
            fs::remove_all(env_.workDir, ec);
            fs::remove(env_.workDir.parent_path(), ec);
        }
    }
    // The report to send now, if any (called per heartbeat).
    optional<Json> due() {
        bool wanted = g_rdWanted;
        lock_guard<mutex> lock(m_);
        auto now = chrono::steady_clock::now();
        bool fresh = wanted && !wasWanted_;
        wasWanted_ = wanted;
        if (!wanted || gen_ == 0) return nullopt;
        if (gen_ == sentGen_ && !fresh && now - sentAt_ < chrono::hours(1)) return nullopt;
        sentGen_ = gen_;
        sentAt_ = now;
        return report_;
    }

private:
    void run() {
        auto next = chrono::steady_clock::time_point{};
        bool wasWanted = false;
        string lastSummary;
        while (!g_stop && !stop_) {
            bool wanted = g_rdWanted;
            // Scan when asked for the first time (or again after a pause) and
            // then on the interval.
            if (wanted && (!wasWanted || chrono::steady_clock::now() >= next)) {
                vector<rdesk::Finding> findings;
                Json r = rdesk::scan(env_, &findings);
                if (stop_) break;
                string summary = rdesk::scanSummary(findings);
                if (summary != lastSummary) {
                    // No ID, no tool output and no path in the line: viewers can read the log.
                    logNotice("anchorbolt") << summary;
                    eventLog(summary, false);
                    lastSummary = summary;
                }
                lock_guard<mutex> lock(m_);
                if (gen_ == 0 || r != report_) {
                    report_ = std::move(r);
                    ++gen_;
                }
                next = chrono::steady_clock::now() + chrono::seconds(intervalSec_);
            }
            wasWanted = wanted;
            this_thread::sleep_for(chrono::milliseconds(200));
        }
    }

    rdesk::Env env_;
    int intervalSec_ = 600;
    atomic<bool> stop_{false};
    mutex m_;
    Json report_;
    uint64_t gen_ = 0, sentGen_ = 0;    // gen_ bumped when the report changes
    chrono::steady_clock::time_point sentAt_{};
    bool wasWanted_ = false;
    thread thread_;
};

} // namespace startimpl
