// =============================================================================
// anchorbolt-server serve — serve-side notify (sinks)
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


fs::path sinksPath(const fs::path& dataDir) {
    return newLayout(dataDir) ? dataDir / "config" / "notify.json"
                              : dataDir / "sinks.json";
}

// (Re)build the notifier from sinks.json. Returns how many sinks are armed.
int loadServeSinks(const fs::path& dataDir) {
    Json arr = Json::array();
    {
        ifstream in(sinksPath(dataDir));
        if (in) {
            try {
                Json j = jsafe::parseOrThrow(in);
                if (j.is_array()) arr = j;
                else if (j.is_object() && j["sinks"].is_array()) arr = j["sinks"];
            } catch (...) {
                logWarning("anchorbolt") << "sinks.json is not valid JSON; notify disabled";
            }
        }
    }
    auto cfgs = parseSinks(arr, dataDir);
    // uptime-kuma needs one monitor per app: allow it only when scoped to
    // exactly one app (then it beats while THAT app's heartbeats are fresh —
    // parity with an app-side sink). Broader scopes have no sound "healthy" semantics here.
    for (auto it = cfgs.begin(); it != cfgs.end();) {
        if (it->heartbeat &&
            !(it->scope.size() == 1 && it->scope[0].rfind("app:", 0) == 0)) {
            logWarning("anchorbolt") << "sink '" << it->name
                << "' skipped: uptime-kuma on the server needs scope [\"app:<id>\"]";
            it = cfgs.erase(it);
        } else {
            ++it;
        }
    }
    int armed = (int)cfgs.size();
    shared_ptr<Notifier> fresh =
        cfgs.empty() ? nullptr : make_shared<Notifier>(std::move(cfgs), "fleet");
    shared_ptr<Notifier> old;
    {
        lock_guard<mutex> lock(g_serveNotifierMutex);
        old = std::exchange(g_serveNotifier, fresh);
    }
    if (old) old->flushAndStop();
    return armed;
}

// Fire a fleet-level event into the sinks (no-op when none configured).
void serveNotify(const fs::path& dataDir, const string& app,
                 const string& event, const string& msg) {
    shared_ptr<Notifier> n;
    {
        lock_guard<mutex> lock(g_serveNotifierMutex);
        n = g_serveNotifier;
    }
    if (n) n->notify(event, msg, app, token::groupOf(dataDir.string(), app));
}

} // namespace serveimpl
