// =============================================================================
// anchorbolt-server serve — approval queue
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


// What the server writes of an approval: a status line — who asked for which
// tool on which app, when, the decision and (once an approved call finished)
// whether it went well. Its arguments and result are content: they live in
// memory only (g_approvals), at most kApprovalContentSec after the request
// ended, and are never written. That clock and the retention below count from
// `expires`, the end of the approval window: there is no decision time of its
// own, but every decision happens before it (decideApproval refuses later
// ones) and an expired entry is marked right after it. Old entries without it
// fall back to created.
constexpr int64_t kApprovalContentSec = 24 * 3600;

int64_t approvalEnded(const Approval& a) { return a.expires > 0 ? a.expires : a.created; }

// An approved call's result (caller holds g_approvalsMutex).
void setApprovalResult(Approval& a, Json result) {
    a.outcome = jsafe::boolean(result, "isError") ? "failed" : "ok";
    a.result = std::move(result);
}

// Persist the status lines (caller holds g_approvalsMutex). Decided entries
// are kept so `get_approval` / the CLI can report the outcome; pruneApprovals
// ages them out. Written atomically (owner-only): the CLI reads this file
// while serve rewrites it, and a crash must not leave half of it.
void flushApprovals(const fs::path& dataDir) {
    Json all = Json::object();
    for (auto& [id, a] : g_approvals) {
        Json e = {{"app", a.app},       {"action", a.action},
                  {"requestedBy", a.requestedBy},
                  {"created", a.created}, {"expires", a.expires},
                  {"status", a.status}};
        if (!a.requestedVia.empty()) e["requestedVia"] = a.requestedVia;
        if (!a.tool.empty()) e["tool"] = a.tool;
        if (!a.decidedBy.empty()) e["decidedBy"] = a.decidedBy;
        if (!a.outcome.empty()) e["outcome"] = a.outcome;
        all[id] = e;
    }
    if (!token::createRegistryDir(approvalsPath(dataDir).parent_path()) ||
        !fileutil::writeAtomic(approvalsPath(dataDir), all.dump(2) + "\n"))
        logWarning("anchorbolt") << "cannot write " << approvalsPath(dataDir).string();
}

// Load the status lines at serve start. Nothing loaded has its arguments, so
// a pending entry could only run with none: it is marked expired ("by server
// restart"), and the requester asks again. An approved entry without an
// outcome was cut off by the restart: "unknown". A file from before 0.13 has
// args and result in it; they are read for the outcome only, and the file is
// rewritten without them at once.
void loadApprovals(const fs::path& dataDir) {
    Json all = loadStoredObject(approvalsPath(dataDir), jsafe::kMaxStoredNesting,
                                 "earlier approvals are not listed");
    if (!all.is_object()) return;
    int64_t now = time(nullptr);
    int dropped = 0, scrubbed = 0;
    bool dirty = false;
    lock_guard<mutex> lock(g_approvalsMutex);
    for (auto& [id, e] : all.items()) {
        if (!e.is_object()) continue;
        Approval a;
        a.app         = e.value("app", "");
        a.action      = e.value("action", "");
        a.tool        = e.value("tool", "");
        a.requestedBy = e.value("requestedBy", "");
        a.requestedVia = e.value("requestedVia", "");
        a.created     = e.value("created", (int64_t)0);
        a.expires     = e.value("expires", (int64_t)0);
        a.status      = e.value("status", "pending");
        a.decidedBy   = e.value("decidedBy", "");
        a.outcome     = e.value("outcome", "");
        if (e.contains("args") || e.contains("result")) ++scrubbed;
        if (a.status == "approved" && a.outcome.empty()) {
            const Json* r = e.contains("result") && e["result"].is_object() ? &e["result"] : nullptr;
            a.outcome = r ? (jsafe::boolean(*r, "isError") ? "failed" : "ok") : "unknown";
            dirty = true;
        }
        if (a.status == "pending") {
            a.status = "expired";
            if (now <= a.expires) { a.decidedBy = "server restart"; ++dropped; }
            dirty = true;
        }
        g_approvals[id] = std::move(a);
    }
    if (dropped > 0)
        logNotice("anchorbolt") << "approvals: " << dropped << " pending request(s) dropped by the restart "
                                   "(their arguments are not kept on disk); the requester has to ask again";
    if (scrubbed > 0)
        logNotice("anchorbolt") << "approvals: removed the arguments and results of " << scrubbed
                                << " entr(ies) from " << approvalsPath(dataDir).string()
                                << " (written by an older version)";
    if (dirty || scrubbed > 0) flushApprovals(dataDir);
}

// Retention, run by the approval sweeper (every 2 s):
// - arguments and results leave memory kApprovalContentSec after the request
//   ended, whatever its state;
// - a denied / expired entry (nothing ran) goes at that same time; the
//   status line is kept that long only so a client polling get_approval
//   still reads "denied" / "expired" instead of "unknown";
// - an approved entry's status line stays for keepDays like other stored
//   data (0 = forever); approvalKeepSec is the one place that decides that;
// - pending entries never age out here (the sweeper expires them first).
// Done on the in-memory queue, which owns approvals.json, never on the file.
int64_t approvalKeepSec(const string& status, int keepDays) {   // -1 = forever
    if (status == "denied" || status == "expired") return kApprovalContentSec;
    return keepDays > 0 ? (int64_t)keepDays * 24 * 3600 : -1;
}

void pruneApprovals(const fs::path& dataDir, int keepDays) {
    int64_t now = time(nullptr);
    int removed = 0;
    {
        lock_guard<mutex> lock(g_approvalsMutex);
        for (auto it = g_approvals.begin(); it != g_approvals.end();) {
            Approval& a = it->second;
            if (a.status == "pending") { ++it; continue; }
            int64_t ended = approvalEnded(a);
            if (ended < now - kApprovalContentSec) {   // memory only, nothing to flush
                a.args = Json();
                a.result = Json();
            }
            int64_t keep = approvalKeepSec(a.status, keepDays);
            if (keep >= 0 && ended < now - keep) {
                it = g_approvals.erase(it);
                ++removed;
            } else {
                ++it;
            }
        }
        if (removed > 0) flushApprovals(dataDir);
    }
    if (removed > 0) {
        logNotice("anchorbolt") << "retention: removed " << removed << " decided approval(s)"
                                << " (denied / expired after " << kApprovalContentSec / 3600 << " h"
                                << (keepDays > 0 ? ", approved after " + to_string(keepDays) + " days)" : ")");
    }
}

// ---- approval queue mechanics ---------------------------------------------

string newApprovalId() {
    return "ap-" + osrandom::hex(3);
}

// The same MCP result for direct and approved log clears.
Json logClearResult(const LogClear& result) {
    if (result.status == 200)
        return mcpJson({{"day", result.day}, {"cleared", result.cleared},
                        {"bytes", result.bytes}, {"lines", result.lines}});
    if (result.status == 409) return mcpError("the day changed since the request; ask again");
    return mcpError(result.error);
}

// Run an approved entry on this server or over the agent relay. MCP-shaped result.
Json execApproval(const fs::path& dataDir, const string& id, const Approval& a) {
    if (a.action == "clear-log")
        return logClearResult(clearTodaysLog(dataDir, a.app, jsafe::str(a.args, "day"),
                                            a.requester() + " (approved by " + a.decidedBy + ")"));
    if (a.action == "reboot") {
        Json r = g_agents.command(a.app, Json{{"action", "reboot"},
                                              {"by", a.requester() + " (approved by " + a.decidedBy + ")"}},
                                  0, id);
        return mcpFromCommand(r, "reboot failed");
    }
    if (a.action == "restart") {
        Json r = g_agents.command(a.app, Json{{"action", "restart"}});
        return mcpFromCommand(r, "restart failed");
    }
    Json r = g_agents.command(a.app, Json{{"action", "call"},
                                          {"tool", a.tool},
                                          {"args", a.args}});
    return mcpFromRelay(r, "tool call failed");
}

// Caller holds g_approvalsMutex; the venue check happened outside it.
void denyApprovalByVenue(const string& id, Approval& a) {
    a.status = "denied";
    a.decidedBy = "the venue (started with --deny-" + a.action + " or --monitor-only)";
    logNotice("anchorbolt") << "approval " << id << " denied by " << a.decidedBy;
}

void refuseApprovals(const fs::path& dataDir) {
    struct Pending { string id, app, action; };
    vector<Pending> pending;
    {
        lock_guard<mutex> lock(g_approvalsMutex);
        for (const auto& [id, a] : g_approvals)
            if (a.status == "pending") pending.push_back({id, a.app, a.action});
    }
    for (const auto& p : pending) {
        if (venueRefuses(p.app, p.action).empty()) continue;
        lock_guard<mutex> lock(g_approvalsMutex);
        auto it = g_approvals.find(p.id);
        if (it == g_approvals.end()) continue;
        auto& a = it->second;
        if (a.status != "pending" || a.app != p.app || a.action != p.action) continue;
        denyApprovalByVenue(p.id, a);
        flushApprovals(dataDir);
    }
}

// Apply a human decision (dashboard or CLI). On approve, executes the action
// and stores its result on the entry; the execution runs outside the lock —
// the agent relay can take seconds — with status already "approved", so
// concurrent deciders are rejected by the status check.
bool decideApproval(const fs::path& dataDir, const string& id, bool approve,
                    const string& by, string* err) {
    Approval copy;
    string refusal;
    for (int pass = 0; ; ++pass) {
        {
            lock_guard<mutex> lock(g_approvalsMutex);
            auto it = g_approvals.find(id);
            if (it == g_approvals.end()) { *err = "unknown approval id"; return false; }
            auto& a = it->second;
            if (a.status != "pending") { *err = "already " + a.status; return false; }
            // An operator token can also sign in to the dashboard, so its requests
            // need someone else. An AI client's token (OAuth, requestedVia) works
            // on /mcp only and can never decide, so the operator who connected it may.
            if (by == a.requestedBy && a.requestedVia.empty()) {
                *err = "this was requested with your own operator token, so another operator has to decide it "
                       "(an AI client connected by signing in, without a token, can be approved by you)";
                return false;
            }
            if (time(nullptr) > a.expires) {
                a.status = "expired";
                flushApprovals(dataDir);
                *err = "expired";
                return false;
            }
            if (approve && pass == 0) {
                copy = a;
            } else {
                if (!refusal.empty()) {
                    denyApprovalByVenue(id, a);
                    flushApprovals(dataDir);
                    *err = refusal;
                    return false;
                }
                a.status = approve ? "approved" : "denied";
                a.decidedBy = by;
                if (!approve) { flushApprovals(dataDir); return true; }
                copy = a;
                break;
            }
        }
        // No app lock while holding the approval lock. Recheck the entry on return.
        refusal = venueRefuses(copy.app, copy.action);
    }
    logNotice("anchorbolt") << "approval " << id << " approved by " << by
                            << " -> executing " << copy.action << " on " << copy.app;
    Json result = execApproval(dataDir, id, copy);
    {
        lock_guard<mutex> lock(g_approvalsMutex);
        auto it = g_approvals.find(id);
        if (it != g_approvals.end()) setApprovalResult(it->second, result);
        flushApprovals(dataDir);
    }
    return true;
}

// Public view of one entry (no args echo — they can be large).
Json approvalJson(const string& id, const Approval& a) {
    int64_t now = time(nullptr);
    Json e = {{"id", id}, {"app", a.app}, {"action", a.action},
              {"requestedBy", a.requestedBy}, {"status", a.status},
              {"ageSec", now - a.created},
              {"expiresInSec", a.status == "pending" ? a.expires - now : 0}};
    if (!a.requestedVia.empty()) e["requestedVia"] = a.requestedVia;
    if (!a.tool.empty()) e["tool"] = a.tool;
    if (!a.decidedBy.empty()) e["decidedBy"] = a.decidedBy;
    if (!a.outcome.empty()) e["outcome"] = a.outcome;
    return e;
}

// The entry as shown to someone who may decide it (the dashboard's
// GET /api/approvals and /api/approvals/decide only): approvalJson plus the
// call's arguments while memory still holds them, so the approver sees what
// they approve. Over kApprovalArgsShowBytes only their size (argsBytes). MCP
// replies and notifications keep approvalJson.
constexpr size_t kApprovalArgsShowBytes = 16 * 1024;
Json approvalJsonForDecider(const string& id, const Approval& a) {
    Json e = approvalJson(id, a);
    if ((a.action != "call" && a.action != "clear-log") || a.args.is_null()) return e;
    size_t bytes = dumpSafeS(a.args).size();
    if (bytes > kApprovalArgsShowBytes) e["argsBytes"] = bytes;
    else e["args"] = a.args;
    return e;
}

// Queue a mutating call and give a human a short window to decide before the
// MCP call returns: many approvals happen within seconds of the request when
// someone is at the dashboard. Undecided after ~20s -> a pending ticket the
// caller polls with get_approval.
Json enqueueApproval(const fs::path& dataDir, Approval a) {
    a.created = time(nullptr);
    a.expires = a.created + g_approvalTtlSec;
    string id;
    {
        lock_guard<mutex> lock(g_approvalsMutex);
        do { id = newApprovalId(); } while (g_approvals.count(id));
        g_approvals[id] = a;
        flushApprovals(dataDir);
    }
    logNotice("anchorbolt") << "approval " << id << " queued: " << a.action
                            << " on " << a.app << " (by " << a.requester() << ")";
    serveNotify(dataDir, a.app, "approval",
                (a.action == "call" ? "call " + token::plainName(a.tool) :
                 a.action == "clear-log" ? "clear today's log" : a.action) +
                " requested by " + a.requester() + " (" + id + ")" +
                (a.action == "restart" ? "; a restart during an update ends the update" : "") +
                " - approve on the dashboard or `anchorbolt-server approvals`");
    for (int i = 0; i < 40 && !g_stop; i++) {
        this_thread::sleep_for(chrono::milliseconds(500));
        lock_guard<mutex> lock(g_approvalsMutex);
        auto it = g_approvals.find(id);
        if (it == g_approvals.end()) break;
        const Approval& e = it->second;
        if (e.status == "denied")
            return mcpError("denied by " + e.decidedBy);
        if (e.status == "expired") break;
        // approved: the result lands right after execution finishes.
        if (e.status == "approved" && !e.result.is_null()) return e.result;
    }
    lock_guard<mutex> lock(g_approvalsMutex);
    auto it = g_approvals.find(id);
    // Decided just now: the answer, not a ticket.
    if (it != g_approvals.end() && it->second.status == "denied")
        return mcpError("denied by " + it->second.decidedBy);
    Json ticket = (it != g_approvals.end()) ? approvalJson(id, it->second)
                                            : Json{{"id", id}, {"status", "pending"}};
    ticket["note"] = "awaiting human approval (dashboard or `anchorbolt-server approvals`); "
                     "poll get_approval with this id";
    return mcpJson(ticket);
}

} // namespace serveimpl
