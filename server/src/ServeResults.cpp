// =============================================================================
// anchorbolt-server serve — command results and MCP-shaped replies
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


// --- agent command channel (HTTP, Control.h) -----------------------------------
// Venues poll POST /api/v/<id>/control; a command waits here in the app's outbox
// until a poll picks it up, and the dashboard's / fleet MCP's request blocks on
// the venue's result. Delivery rules (see Control.h): resent to the same run
// until acknowledged, never handed to another run.

Json mcpJson(const Json& j);
Json mcpError(const string& msg);

Json mcpFromCommand(const Json& r, const string& failMsg) {
    if (!jsafe::boolean(r, "ok")) {
        string error = jsafe::str(r, "error", failMsg);
        return mcpError(error.empty() ? failMsg : error);
    }
    Json out = mcpJson(r.contains("result") ? r["result"] : Json());
    if (jsafe::boolean(r, "isError")) out["isError"] = true;
    return out;
}

Json dashboardCommandReply(const Json& r) {
    bool toolError = jsafe::boolean(r, "isError");
    bool ok = jsafe::boolean(r, "ok") && !toolError;
    Json out = {{"ok", ok}};
    if (r.contains("result")) out["result"] = r["result"];
    if (toolError) out["isError"] = true;
    if (!ok) {
        string error = jsafe::str(r, "error");
        if (error.empty() && toolError && r.contains("result")) {
            const Json& result = r["result"];
            error = result.is_string() ? result.get<string>()
                                      : result.dump(-1, ' ', false, Json::error_handler_t::replace);
            error.resize(min(error.size(), size_t(2000)));
        }
        out["error"] = error.empty() ? "failed" : error;
    }
    return out;
}

pair<bool, string> lateCommandSummary(const Json& r) {
    bool ok = jsafe::boolean(r, "ok");
    string error = jsafe::str(r, "error");
    return {ok, "reboot: " + (ok ? jsafe::str(jsafe::object(r, "result"), "message")
                                : (error.empty() ? "reboot failed" : error))};
}
// Same U+FFFD-replacing dump as the agent side: stored log text can carry
// invalid UTF-8 (localized toolchains), and a search result must not crash
// the fleet server.
string dumpSafeS(const Json& j) {
    return j.dump(-1, ' ', false, Json::error_handler_t::replace);
}
// --- fleet MCP server ---------------------------------------------------------
// POST /mcp: the fleet server is itself an MCP server (same JSON-RPC-over-
// HTTP transport as TrussC apps), so an AI assistant can investigate "the
// Osaka piece crashed last night" end-to-end: search logs, pull screenshot
// history, check health series, and — with the operator role — restart the
// app or call its own MCP tools through the command channel. Auth: Bearer
// operator token (viewer = read-only tools, operator+ = restart/app_call);
// open mode only with --open and no operators registered.

Json mcpText(const string& s) {
    return Json{{"content", Json::array({Json{{"type", "text"}, {"text", s}}})}};
}

Json mcpJson(const Json& j) {
    return mcpText(j.dump(2));
}

Json mcpError(const string& msg) {
    Json r = mcpText(msg);
    r["isError"] = true;
    return r;
}

Json mcpImage(const vector<unsigned char>& jpg, const Json& meta) {
    return Json{{"content", Json::array({
        Json{{"type", "image"}, {"data", toBase64(jpg)}, {"mimeType", "image/jpeg"}},
        Json{{"type", "text"}, {"text", meta.dump()}}})}};
}

// Format an agent-relay reply as an MCP result. The agent folds app image
// blocks into {data, mimeType, ...}; unfold back into a real image block so
// the AI sees the picture. (Shared by app_call and approved-call execution.)
Json mcpFromRelay(const Json& r, const string& failMsg) {
    if (!jsafe::boolean(r, "ok")) return mcpFromCommand(r, failMsg);
    Json result = r.contains("result") ? r["result"] : Json();
    Json out;
    if (result.is_object() && result.contains("data") && result.contains("mimeType") &&
        result["data"].is_string() && result["mimeType"].is_string()) {
        Json meta = Json::object();
        for (auto key : {"width", "height"}) {
            if (result.contains(key)) meta[key] = result[key];
        }
        out = Json{{"content", Json::array({
            Json{{"type", "image"}, {"data", result["data"]}, {"mimeType", result["mimeType"]}},
            Json{{"type", "text"}, {"text", meta.dump()}}})}};
    } else {
        // An image entry whose data or mimeType is not a string is dropped;
        // any other result goes as JSON text, unchanged.
        if (result.is_object() && result.contains("data") && result.contains("mimeType")) {
            result.erase("data");
            result.erase("mimeType");
        }
        out = mcpJson(result);
    }
    if (jsafe::boolean(r, "isError")) out["isError"] = true;
    return out;
}

} // namespace serveimpl
