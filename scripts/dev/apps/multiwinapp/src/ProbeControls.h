#pragma once

#include <TrussC.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <thread>
#include <utility>
using namespace std;
using namespace tc;

// Kept identical in both fixtures so each trusscli app is self-contained.
class ProbeControls {
public:
    using Clock = chrono::steady_clock;

    ~ProbeControls() { stopBurst(); }

    void setup() {
        if (const char* dir = getenv("PROBE_CTL_DIR")) controlDir = dir;
        nextTick = nextLeak = Clock::now() + chrono::seconds(1);
        nextPoll = Clock::now();
    }

    void update() {
        // MCP is pumped before update; leave one update boundary for its reply.
        auto actions = std::move(ready);
        ready = exchange(pending, {});
        for (const auto& action : actions) act(action.first, action.second);

        auto now = Clock::now();
        if (now >= nextPoll) {
            nextPoll = now + chrono::milliseconds(100);
            pollFiles();
        }
        if (now >= nextTick) {
            nextTick = now + chrono::seconds(1);
            logNotice("probe") << "tick " << ++ticks << " fps=" << getFrameRate();
        }
        if (kibPerSec > 0 && now >= nextLeak) {
            nextLeak = now + chrono::seconds(1);
            size_t bytes = size_t(kibPerSec) * 1024;
            auto* block = new (nothrow) unsigned char[bytes];
            if (block) {
                memset(block, 0xA5, bytes);
                leaked.push_back(block); // Intentionally retained until process death.
                leakKiB += kibPerSec;
            } else {
                logNotice("probe") << "leak allocation failed; stopping leak";
                kibPerSec = 0;
            }
        }
    }

    json schedule(const string& action, int value = 0) {
        pending.emplace_back(action, value);
        return json{{"status", "ok"}, {"scheduled", action}};
    }

    void setLeak(int rate) {
        kibPerSec = max(0, rate);
        nextLeak = Clock::now() + chrono::seconds(1);
        logNotice("probe") << "leak rate " << kibPerSec << " KiB/s";
    }

    void startBurst(int lines) {
        if (bursting.load()) {
            logNotice("probe") << "burst ignored; already running";
            return;
        }
        if (worker.joinable()) worker.join();
        stopWorker = false;
        bursting = true;
        lines = max(0, lines);
        worker = thread([this, lines] {
            const string longLine(4000, 'x');
            int written = 0;
            while (written < lines && !stopWorker.load()) {
                auto deadline = Clock::now() + chrono::milliseconds(10);
                // At most 200 lines per 10 ms; never catch up with extra batches.
                for (int batch = 0; batch < 200 && written < lines && !stopWorker.load(); ++batch) {
                    int i = ++written;
                    string line = "burst " + to_string(i) + "/" + to_string(lines);
                    if (i % 7 == 0) line += " 日本語のログ行 🚀";
                    if (i % 100 == 0) line += " " + longLine;
                    logNotice("probe") << line;
                }
                this_thread::sleep_until(deadline);
            }
            if (written == lines) logNotice("probe") << "burst done " << lines << " lines";
            bursting = false;
        });
    }

    void stopBurst() {
        stopWorker = true;
        if (worker.joinable()) worker.join();
    }

    size_t leakKiB = 0;
    atomic<bool> bursting{false};

private:
    void act(const string& action, int value) {
        if (action == "hang") {
            logNotice("probe") << "hanging main thread";
            for (;;) this_thread::sleep_for(chrono::seconds(1));
        } else if (action == "crash") {
            logNotice("probe") << "crashing now";
            volatile int* address = nullptr;
            *address = 1;
        } else if (action == "exit") {
            logNotice("probe") << "exiting with code " << value;
            stopBurst();
            ::exit(value);
        } else if (action == "mcp-off") {
            mcp::stopHttpServer();
            logNotice("probe") << "mcp server stopped; still drawing";
        } else if (action == "leak") {
            setLeak(value);
        } else if (action == "burst") {
            startBurst(value);
        }
    }

    void pollFiles() {
        if (controlDir.empty()) return;
        for (const char* name : {"hang", "crash", "exit", "leak", "mcp-off", "alert", "burst"}) {
            auto path = controlDir / name;
            ifstream input(path);
            if (!input) continue;
            string content((istreambuf_iterator<char>(input)), istreambuf_iterator<char>());
            input.close();
            error_code error;
            if (!filesystem::remove(path, error) || error) {
                logNotice("probe") << "control file not removed: " << name;
                continue;
            }
            auto first = content.find_first_not_of(" \t\r\n\f\v");
            content = first == string::npos ? "" : content.substr(first, content.find_last_not_of(" \t\r\n\f\v") - first + 1);
            string action(name);
            if (action == "alert") {
                mcp::alert(content);
                continue;
            }
            int value = action == "exit" ? 3 : action == "leak" ? 512 : action == "burst" ? 20000 : 0;
            try {
                size_t end = 0;
                int parsed = stoi(content, &end);
                if (end == content.size()) value = parsed;
            } catch (const exception&) { /* Empty or invalid content uses the default. */ }
            act(action, value);
        }
    }

    filesystem::path controlDir;
    Clock::time_point nextTick, nextLeak, nextPoll;
    unsigned long long ticks = 0;
    int kibPerSec = 0;
    vector<unsigned char*> leaked;
    vector<pair<string, int>> pending, ready;
    atomic<bool> stopWorker{false};
    thread worker;
};
