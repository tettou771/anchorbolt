// =============================================================================
// anchorbolt-server relay-selftest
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

int cmdRelaySelftest(const vector<string>& args) {
    if (!args.empty()) {
        cerr << "usage: anchorbolt-server relay-selftest" << endl;
        return 2;
    }
    int checks = 0, fails = 0;
    auto expect = [&](bool ok, const string& what) {
        ++checks;
        if (!ok) {
            ++fails;
            cerr << "FAIL " << what << endl;
        }
    };
    try {
        const string failMsg = "command failed";
        struct Case {
            Json reply;
            bool error;
            string text;
        };
        const Case cases[] = {
            {Json{{"ok", true}, {"result", Json{{"message", "x"}}}}, false, ""},
            {Json{{"ok", "yes"}, {"result", Json::object()}}, true, failMsg},
            {Json{{"ok", 1}}, true, failMsg},
            {Json{{"ok", false}, {"error", 5}}, true, failMsg},
            {Json{{"ok", false}, {"error", Json::object()}}, true, failMsg},
            {Json{{"ok", true}, {"error", "x"}, {"result", Json{{"msg", "good"}}}}, false, ""},
            {Json{{"ok", true}, {"isError", "yes"}, {"result", Json::object()}}, false, "{}"},
            {Json{{"ok", false}, {"error", "boom"}}, true, "boom"},
            {Json{{"ok", true}}, false, "null"},
            {Json("string"), true, failMsg},
            {Json::array(), true, failMsg},
            {Json(), true, failMsg},
            {Json{{"ok", false}, {"error", ""}}, true, failMsg},
        };
        for (auto format : {mcpFromCommand, mcpFromRelay}) {
            for (const auto& c : cases) {
                Json result = format(c.reply, failMsg);
                const Json& content = jsafe::array(result, "content");
                expect(jsafe::boolean(result, "isError") == c.error &&
                       (c.text.empty() || (!content.empty() && jsafe::str(content[0], "text") == c.text)),
                       string(format == mcpFromRelay ? "relay " : "command ") + c.reply.dump());
            }
        }
        for (auto format : {mcpFromCommand, mcpFromRelay}) {
            Json result = format(Json{{"ok", true}, {"isError", true},
                                      {"result", Json{{"msg", "bad"}}}}, failMsg);
            const Json& content = jsafe::array(result, "content");
            expect(jsafe::boolean(result, "isError") && !content.empty() &&
                   jsafe::str(content[0], "text").find("bad") != string::npos,
                   "tool error keeps its content");
            Approval a;
            setApprovalResult(a, result);
            expect(a.outcome == "failed", "tool error approval failed");
        }
        const pair<Json, Json> dashboardCases[] = {
            {Json{{"ok", "no"}}, Json{{"ok", false}, {"error", "failed"}}},
            {Json{{"ok", 1}}, Json{{"ok", false}, {"error", "failed"}}},
            {Json{{"ok", true}}, Json{{"ok", true}}},
            {Json{{"ok", true}, {"isError", true}, {"result", "boom"}},
             Json{{"ok", false}, {"isError", true}, {"result", "boom"}, {"error", "boom"}}},
            {Json{{"ok", false}, {"error", 5}}, Json{{"ok", false}, {"error", "failed"}}},
            {Json("string"), Json{{"ok", false}, {"error", "failed"}}},
            {Json::array(), Json{{"ok", false}, {"error", "failed"}}},
            {Json(), Json{{"ok", false}, {"error", "failed"}}},
            {Json{{"ok", true}, {"isError", "yes"}}, Json{{"ok", true}}},
            {Json{{"ok", true}, {"isError", true}, {"result", Json{{"msg", "bad"}}}},
             Json{{"ok", false}, {"isError", true}, {"result", Json{{"msg", "bad"}}},
                  {"error", R"({"msg":"bad"})"}}},
            {Json{{"ok", false}, {"isError", true}, {"error", "app error"}, {"result", "boom"}},
             Json{{"ok", false}, {"isError", true}, {"error", "app error"}, {"result", "boom"}}},
        };
        for (const auto& [reply, expected] : dashboardCases)
            expect(dashboardCommandReply(reply) == expected, "dashboard " + reply.dump());
        Json longError = dashboardCommandReply(Json{{"ok", true}, {"isError", true},
                                                    {"result", string(2001, 'x')}});
        expect(jsafe::str(longError, "error") == string(2000, 'x') &&
               jsafe::str(longError, "result") == string(2001, 'x'), "dashboard caps error text only");
        Json badImage = mcpFromRelay(Json{{"ok", true}, {"result", Json{
            {"data", "QUJD"}, {"mimeType", 5}, {"width", 2}}}}, failMsg);
        const Json& badContent = jsafe::array(badImage, "content");
        expect(badContent.size() == 1 && jsafe::str(badContent[0], "type") == "text" &&
               Json::parse(jsafe::str(badContent[0], "text"), nullptr, false) == Json{{"width", 2}},
               "relay drops image with non-string mimeType");
        Json image = mcpFromRelay(Json{{"ok", true}, {"result", Json{
            {"data", "QUJD"}, {"mimeType", "image/jpeg"}, {"width", 2}}}}, failMsg);
        const Json& content = jsafe::array(image, "content");
        expect(!jsafe::boolean(image, "isError") && !content.empty() &&
               jsafe::str(content[0], "type") == "image", "relay image passthrough");

        Approval a;
        setApprovalResult(a, Json{{"isError", "yes"}});
        expect(a.outcome == "ok", "approval ignores non-boolean isError");
        setApprovalResult(a, Json{{"isError", true}});
        expect(a.outcome == "failed", "approval error");
        setApprovalResult(a, Json("string"));
        expect(a.outcome == "ok", "approval non-object result");

        auto late = [&](const Json& reply, bool ok, const string& text) {
            auto summary = lateCommandSummary(reply);
            expect(summary.first == ok && summary.second == text, "late " + reply.dump());
        };
        late(Json{{"ok", "yes"}, {"result", Json{{"message", "m"}}}}, false, "reboot: reboot failed");
        late(Json{{"ok", "yes"}, {"result", Json{{"message", "m"}}}, {"error", "boom"}}, false, "reboot: boom");
        late(Json{{"ok", true}, {"result", Json{{"message", "m"}}}}, true, "reboot: m");
        for (const auto& reply : {Json{{"ok", false}}, Json{{"ok", false}, {"error", 5}},
                                  Json{{"ok", false}, {"error", ""}}}) {
            late(reply, false, "reboot: reboot failed");
            Json result = mcpFromCommand(reply, "reboot failed");
            const Json& content = jsafe::array(result, "content");
            Approval a;
            setApprovalResult(a, result);
            expect(a.outcome == "failed" && !content.empty() &&
                   jsafe::str(content[0], "text") == "reboot failed", "late approval fallback");
        }
        late(Json{{"ok", true}}, true, "reboot: ");
        late(Json("string"), false, "reboot: reboot failed");
    } catch (const exception& e) {
        expect(false, string("unexpected exception: ") + e.what());
    } catch (...) {
        expect(false, "unexpected exception");
    }
    if (fails) {
        cerr << "relay-selftest: " << fails << " of " << checks << " checks failed" << endl;
        return 1;
    }
    cout << "relay-selftest: all " << checks << " checks passed" << endl;
    return 0;
}
