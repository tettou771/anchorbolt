// =============================================================================
// anchorbolt-server serve — descriptions, scheduled hours, tenant, operator scope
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


// --- descriptions (plain text, per app and for the whole serve) ----------------
// Written by operators, shown to everyone who can see the app (viewers too)
// as text (textContent), never handed to the fleet MCP. No secrets belong
// there; the dashboard says so under the field.

constexpr size_t kDescriptionMaxChars = 2000;

// Check and normalize a description: valid UTF-8, CR LF -> LF, no control
// characters but tab and newline, at most kDescriptionMaxChars code points.
// Returns the error text ("" = ok).
string cleanDescription(const string& in, string& out) {
    out.clear();
    if (in.size() > kDescriptionMaxChars * 4) return "description is too long";
    size_t chars = 0;
    for (size_t i = 0; i < in.size();) {
        unsigned char c = (unsigned char)in[i];
        size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (n == 0 || i + n > in.size()) return "description is not valid UTF-8";
        for (size_t k = 1; k < n; ++k)
            if (((unsigned char)in[i + k] >> 6) != 0x2) return "description is not valid UTF-8";
        if (n == 1) {
            if (c == '\r') { i += 1; continue; }            // CR LF -> LF; a lone CR is dropped
            if ((c < 0x20 && c != '\n' && c != '\t') || c == 0x7f)
                return "description must be plain text (no control characters)";
        }
        out.append(in, i, n);
        i += n;
        ++chars;
    }
    if (chars > kDescriptionMaxChars)
        return "description is longer than " + to_string(kDescriptionMaxChars) + " characters";
    return "";
}

int64_t steadySec(chrono::steady_clock::time_point t) {
    return chrono::duration_cast<chrono::seconds>(t.time_since_epoch()).count();
}

// `all` is token::scheduledHours(): {app-id: stored object}.
hours::State appHours(const string& id, const Json& all, chrono::system_clock::time_point now) {
    auto it = all.find(id);
    if (it == all.end()) return hours::State();
    hours::State s = hours::stateAt(*it, now);
    if (!s.problem.empty()) {
        lock_guard<mutex> lock(g_hoursProblemMutex);
        if (g_hoursProblemLogged.insert(id).second)
            logNotice("anchorbolt") << id << ": scheduled hours not used, treated as unset ("
                                    << s.problem << ")";
    }
    return s;
}

fs::path tenantPath(const fs::path& dataDir) { return dataDir / "config" / "tenant.json"; }

Json loadTenant(const fs::path& dataDir) {
    ifstream in(tenantPath(dataDir));
    Json j = jsafe::parse(in);
    if (!j.is_object()) j = Json::object();
    Json out = Json::object();
    out["description"] = jsafe::str(j, "description");
    out["editedBy"] = jsafe::str(j, "editedBy");
    out["editedAt"] = jsafe::str(j, "editedAt");
    return out;
}

// A missing operator sees apps only while the server is in open mode.
// *unreadable: not seen because the app's group could not be read.
string readerOf(const token::Operator& op) {
    if (!op.id.empty()) return "id " + op.id;
    return op.name == "share" ? "" : "name " + op.name;
}

bool opSeesApp(const optional<token::Operator>& op, const string& dataDir,
               const string& appId, bool* unreadable) {
    // Always with the flag: groupOf() then answers for access, not for display.
    bool bad = false;
    if (!unreadable) unreadable = &bad;
    *unreadable = false;
    if (!op) return !token::signInRequired(dataDir);
    if (op->scopeInvalid) return false;
    if (token::inScope(*op, appId, "")) return true;
    return token::inScope(*op, appId, token::groupOf(dataDir, appId, unreadable));
}

} // namespace serveimpl
