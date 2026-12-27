// =============================================================================
// anchorbolt-server serve — command groups and the agent command channel's helpers
// =============================================================================

#include "ServeInternal.h"

#include "Serve.h"
#include "DashboardFiles.h"
#include "HostCheck.h"
#include "HttpAuth.h"
#include "StoreLimits.h"
#include "MessageLimit.h"
#include "OAuth.h"
#include "Oidc.h"
#include "ScheduledHours.h"
#include "Token.h"
#include "common/Control.h"
#include "common/MessageText.h"

#include <TrussC.h>
#include <impl/httplib.h>

#include <functional>
#include <future>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <limits>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>

#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/stat.h>
#endif

#include "common/DataDir.h"
#include "common/Sink.h"
#include "common/JsonSafe.h"
#include "common/FileUtil.h"
#include "common/Secret.h"
#include "Lz4File.h"
#include "common/Records.h"
#include "common/Proto.h"
#include "common/Frames.h"
#include "common/Version.h"
#include "common/RemoteDesktopIds.h"
#include <tcxCurl.h>    // sink test button: one direct delivery, outcome reported

using namespace std;
using namespace tc;
namespace fs = std::filesystem;

namespace serveimpl {

// Wait on this request's worker until there is something for the venue. The
// ticket is from the request's poll(): what happened since then counts.
AgentChannel::HoldResult AgentChannel::hold(const string& appId, const Ticket& ticket,
                                           int seconds, function<bool()> closed,
                                           function<bool()> onHeld) {
    unique_lock<mutex> lock(mutex_);
    if (stopping || maxHeld <= 0 || seconds <= 0) return {};
    auto& a = apps.at(appId);
    if (a.slots >= kMaxSlotsPerApp) return {};   // its earlier connections are still closing
    if (heldPolls >= maxHeld) {
        auto now = clock();
        bool warn = !limitWarnedAt_ || now - *limitWarnedAt_ >= chrono::hours(1);
        if (warn) limitWarnedAt_ = now;
        int count = heldPolls;
        lock.unlock();
        if (warn) logWarning("anchorbolt") << "control polls held: " << count
            << ", the limit (--max-held-polls); further ones are answered at once";
        return {};
    }
    HoldResult result{min(seconds, control::kMaxWaitSec), End::Expired, ""};
    auto deadline = clock() + chrono::seconds(result.waitSec);
    bool registered = false, peerClosed = false, slotKept = false;
    for (;;) {
        if (stopping) { result.end = End::Stopped; break; }
        if (a.arrival != ticket.arrival) {
            result.end = End::Superseded;
            result.superseded = a.arrivalRun == ticket.run ? "run" : "other";
            break;
        }
        if (peerClosed) { result.end = End::Closed; break; }
        if (a.wakeGen != ticket.wakeGen) { result.end = End::Woken; break; }
        auto now = clock();
        if (now >= deadline) break;
        if (!registered) {
            a.held = true;
            ++a.slots;
            ++heldPolls;
            registered = true;
            if (onHeld) {
                lock.unlock();
                try {
                    slotKept = onHeld();
                } catch (...) {   // nobody will report the end
                    lock.lock();
                    if (a.arrival == ticket.arrival) a.held = false;
                    releaseSlot(a);
                    throw;
                }
                lock.lock();
                continue;
            }
        }
        auto interval = min<chrono::steady_clock::duration>(heldCheck, deadline - now);
        a.cv.wait_for(lock, interval);
        // Connection checks may call the socket layer; no channel lock is held.
        lock.unlock();
        peerClosed = closed && closed();
        lock.lock();
    }
    if (registered && a.arrival == ticket.arrival) a.held = false;
    if (registered && !slotKept) releaseSlot(a);
    a.lastPoll = clock();
    return result;
}

// The connection of a poll that was held is done: its slot is free.
void AgentChannel::connectionEnded(const string& appId) {
    lock_guard<mutex> lock(mutex_);
    releaseSlot(apps.at(appId));
}

// The commands for a poll that was held. nullopt: a later request of the app
// has arrived, and what is queued is its to take.
optional<Json> AgentChannel::take(const string& appId, const Ticket& ticket, int64_t uptimeSec,
                                  string* superseded) {
    Answers answers;
    vector<Late> late;
    Json cmds;
    {
        lock_guard<mutex> lock(mutex_);
        auto& a = apps.at(appId);
        if (a.arrival != ticket.arrival) {
            if (superseded) *superseded = a.arrivalRun == ticket.run ? "run" : "other";
            return nullopt;
        }
        cmds = collect(appId, a, ticket.run, uptimeSec, "", {}, Json::array(), false, answers, late,
                       ticket.arrival);
    }
    finish(answers, late);
    return cmds;
}

// The commands take() just marked as handed over did not go out: they wait
// for the next request again, unless a later one has come meanwhile.
void AgentChannel::giveBack(const string& appId, const Ticket& ticket) {
    lock_guard<mutex> lock(mutex_);
    auto& a = apps.at(appId);
    if (a.arrival != ticket.arrival) return;
    for (auto& e : a.outbox)
        if (e.takenBy == ticket.arrival && !e.acked) {
            e.run.clear();
            e.takenBy = 0;
        }
}

void AgentChannel::wake(const string& appId) {
    lock_guard<mutex> lock(mutex_);
    auto it = apps.find(appId);
    if (it == apps.end()) return;
    ++it->second.wakeGen;
    it->second.cv.notify_all();
}

void AgentChannel::stopHolding() {
    lock_guard<mutex> lock(mutex_);
    stopping = true;
    for (auto& [id, a] : apps) a.cv.notify_all();
}

// list_tools belongs to call: it only serves picking a tool to call.
const vector<CommandGroup> kCommandGroups = {
    {"restart", {"restart"}},
    {"live",    {"live_start", "live_stop"}},
    {"update",  {"update", "rollback"}},
    {"call",    {"call", "list_tools"}},
    {"reboot",  {"reboot"}},
};

// Parse "restart,live" into g_allowedGroups ("none" = no commands at all).
// False (with the reason) on an unknown group name.
bool setAllowedCommands(const string& list, string& err) {
    set<string> out;
    string cur;
    auto take = [&]() {
        if (cur.empty() || cur == "none") { cur.clear(); return true; }
        bool known = any_of(kCommandGroups.begin(), kCommandGroups.end(),
                            [&](const CommandGroup& g) { return cur == g.name; });
        if (!known) { err = "unknown command group '" + cur + "'"; return false; }
        out.insert(cur);
        cur.clear();
        return true;
    };
    for (char c : list) {
        if (c == ',') { if (!take()) return false; }
        else if (c != ' ') cur.push_back((char)tolower((unsigned char)c));
    }
    if (!take()) return false;
    g_allowedGroups = std::move(out);
    return true;
}

string commandGroupOf(const string& action) {
    for (const auto& g : kCommandGroups)
        if (find(g.actions.begin(), g.actions.end(), action) != g.actions.end()) return g.name;
    return "";
}

bool groupAllowed(const string& group) { return g_allowedGroups.count(group) > 0; }
bool commandAllowed(const string& action) { return groupAllowed(commandGroupOf(action)); }

// Allowed groups in their fixed order, as JSON (for /api/me).
Json allowedGroupsJson() {
    Json a = Json::array();
    for (const auto& g : kCommandGroups)
        if (groupAllowed(g.name)) a.push_back(g.name);
    return a;
}

string allowedGroupsText() {
    string t;
    for (const auto& g : kCommandGroups)
        if (groupAllowed(g.name)) t += (t.empty() ? "" : ",") + string(g.name);
    return t.empty() ? "none" : t;
}

// The refusal text, the same everywhere (HTTP API, dashboard, fleet MCP).
string commandRefusal(const string& group) {
    return "'" + group + "' commands are not available on this server (it sends only: " +
           allowedGroupsText() + "; see serve " + kAllowCommandsFlag + ")";
}

// How long a reboot caller waits for the venue's answer. ANCHORBOLT_REBOOT_WAIT_SEC
// replaces the 45 s: a TEST HOOK ONLY, so the smoke test can let the wait run
// out and see the outcome reported afterwards.
int rebootWaitSec() {
    static const int sec = [] {
        const char* v = getenv("ANCHORBOLT_REBOOT_WAIT_SEC");
        int n = v && *v ? atoi(v) : 0;
        return n > 0 ? n : 45;
    }();
    return sec;
}

} // namespace serveimpl
