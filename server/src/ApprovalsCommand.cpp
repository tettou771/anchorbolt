// =============================================================================
// anchorbolt-server approvals — the approval queue on the command line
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

using namespace serveimpl;

// ---------------------------------------------------------------------------
// `anchorbolt-server approvals` — server-machine CLI over the same data directory.
// list reads approvals.json; approve/deny drop a one-file-per-decision intent
// under approval-decisions/ that the running serve's sweeper applies (so the
// execution — which needs the command channel — always happens inside serve), then
// poll for the outcome. Ids accept unique prefixes ("ap-3f" or just "3f");
// with exactly one pending entry the id can be omitted entirely.
int cmdApprovals(const std::vector<std::string>& args) {
    for (auto& a : args) {
        if (a == "-h" || a == "--help") {
            cout << "usage: anchorbolt-server approvals [list | approve [id] | deny [id]] [--data <dir>]" << endl;
            return 0;
        }
    }
    string dataDir;
    vector<string> rest;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--data" && i + 1 < args.size()) dataDir = args[++i];
        else rest.push_back(args[i]);
    }
    // One resolver for every CLI verb (see DataDir.h): --data >
    // ./anchorbolt-data > the running serve's runtime pointer.
    {
        string err;
        dataDir = datadir::resolveDataDir(dataDir, &err);
        if (dataDir.empty()) { cerr << err << endl; return 1; }
    }
    string problem = token::dataDirProblem(dataDir);
    if (!problem.empty()) {
        cerr << "anchorbolt-server approvals: " << problem << endl;
        return 1;
    }
    if (!fs::exists(dataDir)) {
        // A missing dir would silently read as "no pending approvals"; say so.
        cerr << "data directory not found: " << dataDir << endl;
        return 1;
    }
    auto load = [&]() -> Json {
        ifstream in(approvalsPath(fs::path(dataDir)));
        if (!in) return Json::object();
        try { return jsafe::parseOrThrow(in, jsafe::kMaxStoredNesting); } catch (...) { return Json::object(); }
    };
    auto fmtAge = [](int64_t s) -> string {
        if (s < 0) s = 0;
        if (s < 60) return to_string(s) + "s";
        if (s < 3600) return to_string(s / 60) + "m";
        return to_string(s / 3600) + "h";
    };
    // The tool's name exactly: "_reset" is not "reset" to whoever approves it.
    auto actionOf = [](const Json& e) {
        string a = e.value("action", "");
        return a == "call" ? "call " + token::exactText(e.value("tool", "?")) : token::plainText(a);
    };
    // The file holds no results (memory only, in serve): just how it went.
    auto outcomeText = [](const Json& e) -> string {
        string o = e.value("outcome", "");
        if (o == "ok") return "the call ran";
        if (o == "failed") return "the call failed";
        if (o == "unknown") return "serve restarted while the call ran; whether it finished is not known";
        return "";
    };
    // Names that came over the network never move the cursor or start a line.
    auto textOf = [](const Json& e, const char* key) { return token::plainText(e.value(key, "")); };
    auto requesterOf = [&](const Json& e) {
        return token::displayName(textOf(e, "requestedBy"), e.value("requestedVia", ""));
    };

    Json all = load();
    string verb = rest.empty() ? "list" : rest[0];

    if (verb == "list") {
        int64_t now = time(nullptr);
        vector<pair<string, Json>> rows;
        for (auto& [id, e] : all.items()) {
            string st = e.value("status", "");
            // pending always; decided entries only for 10 min of context
            if (st != "pending" && now - e.value("created", (int64_t)0) > 600) continue;
            rows.push_back({id, e});
        }
        sort(rows.begin(), rows.end(), [](auto& a, auto& b) {
            return a.second.value("created", (int64_t)0) < b.second.value("created", (int64_t)0);
        });
        if (rows.empty()) { cout << "no pending approvals" << endl; return 0; }
        printf("%-11s %-5s %-24s %-28s %-10s %s\n",
               "ID", "AGE", "APP", "ACTION", "BY", "STATUS");
        for (auto& [id, e] : rows) {
            string st = e.value("status", "");
            string tail = st == "pending"
                ? "expires " + fmtAge(e.value("expires", (int64_t)0) - now)
                : st + (e.contains("decidedBy") ? " by " + textOf(e, "decidedBy") : "") +
                  (e.contains("outcome") ? " (" + textOf(e, "outcome") + ")" : "");
            printf("%-11s %-5s %-24s %-28s %-10s %s\n", id.c_str(),
                   fmtAge(now - e.value("created", (int64_t)0)).c_str(),
                   textOf(e, "app").c_str(), actionOf(e).c_str(), requesterOf(e).c_str(),
                   tail.c_str());
        }
        return 0;
    }

    if (verb == "approve" || verb == "deny") {
        // Resolve the target among pending entries: unique prefix, or the only one.
        string want = rest.size() > 1 ? rest[1] : "";
        vector<string> hits;
        for (auto& [id, e] : all.items()) {
            if (e.value("status", "") != "pending") continue;
            if (want.empty() || id.rfind(want, 0) == 0 ||
                id.rfind("ap-" + want, 0) == 0) hits.push_back(id);
        }
        if (hits.empty()) {
            cerr << (want.empty() ? "no pending approvals" : "no pending approval matches '" + want + "'") << endl;
            return 1;
        }
        if (hits.size() > 1) {
            cerr << "ambiguous: " << hits.size() << " pending approvals match";
            if (!want.empty()) cerr << " '" << want << "'";
            cerr << " - run 'anchorbolt-server approvals list'" << endl;
            return 1;
        }
        string id = hits[0];
        Json entry = all[id];
        fs::path decDir = decisionsDir(fs::path(dataDir));
        error_code ec;
        fs::create_directories(decDir, ec);
        {
            ofstream out(decDir / (id + ".json"));
            if (!out) { cerr << "cannot write to " << decDir.string() << endl; return 1; }
            out << Json{{"decision", verb == "approve" ? "approve" : "deny"},
                        {"by", "cli"}}.dump() << "\n";
        }
        cout << (verb == "approve" ? "approving " : "denying ") << id << ": "
             << actionOf(entry) << " on " << textOf(entry, "app")
             << " (requested by " << requesterOf(entry) << ")" << endl;
        // Wait for the running serve to pick the decision up and (on approve)
        // execute; the sweeper polls every 2s.
        string st;
        Json cur;
        for (int i = 0; i < 15; i++) {
            this_thread::sleep_for(chrono::seconds(1));
            cur = load();
            if (!cur.contains(id)) continue;
            st = cur[id].value("status", "");
            if (st == "pending") continue;
            // An approved call: wait a little more for how it went.
            if (st == "approved" && !cur[id].contains("outcome") && i < 14) continue;
            break;
        }
        if (!st.empty() && st != "pending") {
            cout << st;
            if (st == "approved") {
                string txt = outcomeText(cur[id]);
                cout << " - " << (txt.empty() ? "the call is still running" : txt);
            }
            cout << endl;
            return 0;
        }
        cerr << "decision written but serve did not pick it up (is `anchorbolt-server serve` running with --data "
             << dataDir << "?)" << endl;
        return 1;
    }

    cerr << "usage: anchorbolt-server approvals [list | approve [id] | deny [id]] [--data <dir>]" << endl;
    return 1;
}
