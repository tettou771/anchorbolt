// anchorbolt start: connections to the app's MCP server and the tool calls on them.
#include "AppMcp.h"

using namespace std;
using namespace tc;

namespace startimpl {

// The app's MCP server binds 127.0.0.1 (TrussC's default). "localhost" can
// resolve to ::1 first on Windows and then never reaches it.
const char* const kAppMcpHost = "127.0.0.1";

namespace {
atomic<uint64_t> captureKeepLaunch{0};
} // namespace

bool captureKeepsConnections() {
    uint64_t launch = g_appLaunch;
    return launch != 0 && captureKeepLaunch == launch;
}

void noteAppVersion(const string& version) {
    static uint64_t notedLaunch = 0;
    static optional<bool> last;
    uint64_t launch = g_appLaunch;
    if (notedLaunch == launch) return;
    notedLaunch = launch;
    bool keep = appreply::keepsCaptureConnections(version);
    captureKeepLaunch = keep ? launch : 0;
    if (!last || *last != keep) {
        string safe = version.substr(0, 64);
        for (char& ch : safe) {
            unsigned char b = ch;
            if (b < 32 || b > 126) ch = '?';
        }
        logNotice("anchorbolt") << "live captures "
            << (keep ? "reuse their connections" : "open one connection per call")
            << " (" << (safe.empty() ? "unknown version" : safe) << ")";
    }
    last = keep;
}

httplib::Result AppClient::post(const httplib::Headers& headers, const string& body) {
    if (!retry) return Post("/mcp", headers, body, "application/json");

    httplib::Request req;
    req.method = "POST";
    req.path = "/mcp";
    req.headers = headers;
    req.set_header("Content-Type", "application/json");
    req.body = body;
    auto res = make_unique<httplib::Response>();
    httplib::Error error;
    bool reused = is_socket_open();
    freshSocket = false;
    uint64_t launch = g_appLaunch;
    auto sentAt = chrono::steady_clock::now();
    bool ok = send(req, *res, error);
    // Plain HTTP has no httplib send retry. Its pre-send stale-socket check
    // may reconnect: socket_options marks that as a first request, too.
    // Read also means timeout in httplib; elapsed time excludes that case
    // conservatively. A parsed HTTP status excludes even a truncated answer.
    bool connectionError = error == httplib::Error::Read || error == httplib::Error::Write ||
                           error == httplib::Error::ConnectionClosed;
    if (!ok && reused && !freshSocket && res->status == -1 && connectionError &&
        chrono::steady_clock::now() - sentAt < chrono::seconds(readSec) &&
        g_appLaunch == launch && !g_stop) {
        stop();   // retain the slot through the one retry
        res = make_unique<httplib::Response>();
        ok = send(req, *res, error);
    }
    return httplib::Result(ok ? std::move(res) : nullptr, error, std::move(req.headers));
}

// Match spawnApp's explicit child token, never read the process environment.
void setAppMcpToken(const string& tok) {
    lock_guard<mutex> lock(g_appMcpTokenMutex);
    g_appMcpToken = tok;
    g_appMcp401Logged = false;
}

string appMcpToken() {
    lock_guard<mutex> lock(g_appMcpTokenMutex);
    return g_appMcpToken;
}

// POST /mcp with the app MCP token, if any. A 401 means the app wants a
// token start does not have (or not this one); say so once per launch,
// since the caller only sees a failed request (a missed health poll).
httplib::Result postMcp(AppClient& cli, const string& body) {
    string tok = appMcpToken();
    httplib::Headers headers;
    if (!tok.empty()) headers.emplace("Authorization", "Bearer " + tok);
    auto res = cli.post(headers, body);
    if (res && res->status == 401 && !g_appMcp401Logged.exchange(true)) {
        if (tok.empty()) {
            logError("anchorbolt") << "the app's MCP server answered 401: it requires a token"
                                      " start does not have. Set TRUSSC_MCP_TOKEN in start's"
                                      " environment to the app's token, or use --mcp-token";
        } else {
            logError("anchorbolt") << "the app's MCP server answered 401: it does not accept"
                                      " start's token (does the app set its own token in code?)";
        }
    }
    return res;
}

// How long a health poll waits for a slot before it is skipped. A capture
// gives one back after its call (7 s read timeout, plus a possible transport
// retry), and the poll usually falls in step with the captures' ends.
// ANCHORBOLT_TEST_HEALTH_SLOT_WAIT_MS replaces it: a TEST HOOK ONLY (the
// smoke makes slow captures outlast it).
chrono::milliseconds healthSlotWait() {
    static const chrono::milliseconds w = [] {
        const char* v = getenv("ANCHORBOLT_TEST_HEALTH_SLOT_WAIT_MS");
        int n = v && *v ? atoi(v) : 0;
        return chrono::milliseconds(n > 0 ? n : 5000);
    }();
    return w;
}

// Json::parse for an MCP reply, without running nlohmann's lexer over big
// base64 strings. A 1920 px screenshot is ~270 KB of base64, and the lexer
// copies a string one character at a time: about half of start's CPU per
// live frame. Long strings that are plain base64 (alphabet and '=' only, so
// no escapes, no control characters, valid UTF-8) are cut out of the text,
// replaced by a short marker, and put back into the tree after the parse.
// Depth is capped by appreply::parse, including the fast path. Keys are
// never cut; a reply with "\u0000" anywhere goes to that parser as is.
Json parseMcpReply(const string& body) {
    static constexpr size_t kMinCut = 1024;   // shorter strings: not worth it
    // "\u0000ab:<n>": a NUL first, so no real reply value looks like it.
    static const string kMark = "\\u0000ab:";
    const auto& tab = b64Table();
    const char* p = body.data();
    const size_t n = body.size();
    // A reply that has a NUL in some string could hold a marker itself.
    if (body.find("\\u0000") != string::npos) return appreply::parse(body);
    vector<pair<size_t, size_t>> cuts;   // offset, length in body
    string rest;
    size_t from = 0, i = 0;
    while (i < n) {
        const char* q = (const char*)memchr(p + i, '"', n - i);
        if (!q) break;
        size_t a = q - p + 1;   // the string's first character
        const char* e = (const char*)memchr(p + a, '"', n - a);
        if (!e) break;          // malformed: Json::parse says so
        size_t end = e - p;
        if (memchr(p + a, '\\', end - a)) {
            // Escapes: the quote found may be one. Walk to the real end.
            size_t k = a;
            while (k < n && p[k] != '"') k += p[k] == '\\' ? 2 : 1;
            i = k + 1;
            continue;
        }
        size_t after = end + 1;   // a key (':' next) stays: only values go back
        while (after < n && (p[after] == ' ' || p[after] == '\t' || p[after] == '\n' || p[after] == '\r'))
            ++after;
        if (end - a >= kMinCut && (after >= n || p[after] != ':')) {
            bool plain = true;
            for (size_t k = a; k < end && plain; ++k)
                plain = tab[(unsigned char)p[k]] >= 0 || p[k] == '=';
            if (plain) {
                if (rest.empty()) rest.reserve(n < 65536 ? n : 65536);
                rest.append(p + from, a - from);
                rest += kMark;
                rest += to_string(cuts.size());
                cuts.push_back({a, end - a});
                from = end;
            }
        }
        i = end + 1;
    }
    if (cuts.empty()) return appreply::parse(body);
    rest.append(p + from, n - from);
    Json doc = appreply::parse(rest);
    // Put the cut strings back. The marker parses to "\0ab:<n>".
    auto restore = [&](auto& self, Json& j) -> void {
        if (j.is_structured()) {
            for (auto& v : j) self(self, v);
        } else if (j.is_string()) {
            const string& s = j.get_ref<const string&>();
            if (s.size() > 4 && s[0] == '\0' && s.compare(1, 3, "ab:") == 0) {
                size_t k = strtoul(s.c_str() + 4, nullptr, 10);
                if (k < cuts.size()) j = string(p + cuts[k].first, cuts[k].second);
            }
        }
    };
    restore(restore, doc);
    return doc;
}

// Raw JSON-RPC call, returns the "result" object (used for tools/list).
optional<Json> callRpc(AppClient& cli, const string& method) {
    Json req = {{"jsonrpc", "2.0"},
                {"id", 1},
                {"method", method},
                {"params", Json::object()}};
    auto res = postMcp(cli, req.dump());
    if (!res || res->status != 200) return nullopt;
    try {
        Json doc = appreply::parse(res->body);
        if (!doc.is_object() || !doc.contains("result")) return nullopt;
        return std::move(doc["result"]);
    } catch (...) {
        return nullopt;
    }
}

// One JSON-RPC tools/call round trip.
// out = nullopt on transport failure or malformed reply (both count as a miss).
// Content blocks are folded back into one object: image tools return an MCP
// image block + a text metadata block; those merge into the familiar
// {data, mimeType, width, height} shape, so consumers don't care.
// isError / text carry the MCP error flag and the raw first text block, so
// callTool can recognize the multi-window error.
struct ToolReply {
    optional<Json> out;
    bool isError = false;
    bool answered = false;   // HTTP 200 and a parsed JSON-RPC envelope
    bool hasResult = false;
    string text;
};

ToolReply callToolOnce(AppClient& cli, const string& name, const Json& arguments) {
    ToolReply reply;
    Json req = {{"jsonrpc", "2.0"},
                {"id", 1},
                {"method", "tools/call"},
                {"params", {{"name", name}, {"arguments", arguments}}}};
    auto res = postMcp(cli, req.dump());
    if (!res || res->status != 200) return reply;
    try {
        // Taken apart in place: the image data moves into `out`, never copied.
        Json doc = parseMcpReply(res->body);
        reply.answered = !doc.is_discarded();
        if (!doc.is_object() || !doc.contains("result")) return reply;
        reply.hasResult = true;
        Json& result = doc["result"];
        reply.isError = jsafe::boolean(result, "isError");
        if (!result.is_object() || !result.contains("content") || !result["content"].is_array()) return reply;
        Json& content = result["content"];
        Json out = Json::object();
        bool haveImage = false, haveText = false;
        int images = 0;
        for (auto& block : content) {
            if (!block.is_object()) continue;
            string type = jsafe::str(block, "type");
            if (type == "image" && (!block.contains("data") || !block["data"].is_string())) continue;
            if (type == "text" && (!block.contains("text") || !block["text"].is_string())) continue;
            if (type == "image" && images == 1) {
                // A second image (tc_get_screenshot with `crop`): it and the
                // text after it go to out["crop"].
                Json crop = Json::object();
                crop["data"] = std::move(block.at("data"));
                crop["mimeType"] = jsafe::str(block, "mimeType", "image/jpeg");
                out["crop"] = std::move(crop);
                ++images;
            } else if (type == "image" && images == 0) {
                out["data"] = std::move(block.at("data"));
                out["mimeType"] = jsafe::str(block, "mimeType", "image/jpeg");
                haveImage = true;
                ++images;
            } else if (type == "text" && images == 2) {
                Json t = appreply::parse(jsafe::str(block, "text"));
                if (t.is_object() && out["crop"].size() == 2) out["crop"].update(t);
            } else if (type == "text" && !haveText) {
                haveText = true;
                reply.text = jsafe::str(block, "text");
                Json t = appreply::parse(reply.text);
                if (t.is_discarded()) {
                    if (!haveImage) return reply;
                } else if (t.is_object()) out.update(t);
                else if (!haveImage) { reply.out = std::move(t); return reply; }
            }
        }
        if (!haveImage && !haveText) return reply;
        reply.out = std::move(out);
        return reply;
    } catch (...) {
        reply.out = nullopt;
        return reply;
    }
}

// Compatibility fallback when tc_list_windows is unavailable: older apps
// list the open window IDs in their missing-window MCP error, either
// as {"status":"error","windows":[...]} or as text ending in
// "available IDs: [1, 2]". Collect those IDs (empty = some other error).
vector<int64_t> windowIdsFromError(const ToolReply& r) {
    vector<int64_t> ids;
    if (r.out && r.out->is_object() && r.out->contains("windows") && (*r.out)["windows"].is_array()) {
        for (auto& v : (*r.out)["windows"]) {
            if (!v.is_number_integer()) continue;
            if (v.is_number_unsigned() && v.get<uint64_t>() > (uint64_t)numeric_limits<int64_t>::max()) continue;
            ids.push_back(v.get<int64_t>());
        }
        return ids;
    }
    size_t at = r.text.find("IDs: [");
    if (at == string::npos) return ids;
    for (size_t i = at + 6; i < r.text.size() && r.text[i] != ']'; ++i) {
        if (!isdigit((unsigned char)r.text[i])) continue;
        int64_t v = 0;
        bool overflow = false;
        while (i < r.text.size() && isdigit((unsigned char)r.text[i])) {
            int digit = r.text[i++] - '0';
            if (v > (numeric_limits<int64_t>::max() - digit) / 10) overflow = true;
            else if (!overflow) v = v * 10 + digit;
        }
        if (!overflow) ids.push_back(v);
        --i;
    }
    return ids;
}
AppTools& appTools() {
    static AppTools c;
    return c;
}

void logReplyProblems(const appreply::Problems& problems) {
    static mutex mtx;
    static uint64_t launch = 0;
    static set<string> seen;
    lock_guard<mutex> lock(mtx);
    uint64_t now = g_appLaunch;
    if (launch != now) { launch = now; seen.clear(); }
    for (const auto& problem : problems) {
        if (seen.insert(problem).second)
            logWarning("anchorbolt") << "the app's reply is malformed, ignoring it: " << problem;
    }
}

// The window we talk to in a multi-window app, shared by every MCP caller
// (supervision loop, live view, command channel). 0 = none picked yet, i.e.
// single-window behavior: no `window` argument is ever added.
struct WindowChoice {
    mutex mtx;
    uint64_t launch = 0;
    int64_t id = 0;
    set<string> tools;       // tools that needed `window` and worked with it
    set<string> noWindow;    // tools that keep listing windows even with one (no `window` arg)
    map<string, chrono::steady_clock::time_point> lastWarn;

    void syncLaunch() {   // mtx held
        uint64_t now = g_appLaunch;
        if (launch == now) return;
        launch = now;
        id = 0;
        tools.clear();
        noWindow.clear();
        lastWarn.clear();
    }
};
WindowChoice& windowChoice() {
    static WindowChoice c;
    return c;
}

// True at most once per 10 s per tool: a failing call can run at live-view rate.
bool windowWarnDue(WindowChoice& wc, const string& name) {
    lock_guard<mutex> lock(wc.mtx);
    wc.syncLaunch();
    auto now = chrono::steady_clock::now();
    auto it = wc.lastWarn.find(name);
    if (it != wc.lastWarn.end() && now - it->second < chrono::seconds(10)) return false;
    wc.lastWarn[name] = now;
    return true;
}

// JSON-RPC tools/call against the app's local MCP endpoint.
// nullopt = transport failure or malformed reply (both count as a miss).
// Retry window-related errors using tc_list_windows (cached for 1 s), or
// the error's IDs when unavailable. A missing remembered window is cleared;
// with one window left, retry without `window`. Otherwise remember successful
// choices and warn only on a change. A caller's own `window` always wins.
// beforeRetry runs before every call after the first; false returns the first
// reply (live capture must take a fresh slot).
optional<Json> callTool(AppClient& cli, const string& name,
                        const Json& arguments,
                        const function<bool()>& beforeRetry,
                        bool* toolError, string* errorText) {
    auto finish = [&](ToolReply& reply) {
        if (toolError) *toolError = reply.isError;
        if (errorText) *errorText = reply.text;
        return std::move(reply.out);
    };
    auto& wc = windowChoice();
    Json args = arguments;
    bool injected = false, known = false;
    uint64_t launch;
    int64_t remembered = 0;
    {
        lock_guard<mutex> lock(wc.mtx);
        wc.syncLaunch();
        launch = wc.launch;
        remembered = wc.id;
        known = wc.noWindow.count(name) > 0;
        if (wc.id != 0 && wc.tools.count(name) && args.is_object() && !args.contains("window")) {
            args["window"] = wc.id;
            injected = true;
        }
    }
    ToolReply r = callToolOnce(cli, name, args);
    if (g_appLaunch != launch) return finish(r);
    if (!r.isError) {
        if (known) {
            lock_guard<mutex> lock(wc.mtx);
            wc.syncLaunch();
            if (wc.launch == launch) wc.noWindow.erase(name);  // works again
        }
        return finish(r);
    }
    if (args.is_object() && args.contains("window") && !injected) return finish(r);
    if (!args.is_object()) return finish(r);
    auto errIds = windowIdsFromError(r);
    const char window[] = "window";
    bool aboutWindow = !errIds.empty() ||
        search(r.text.begin(), r.text.end(), window, window + 6, [](unsigned char c, char lower) {
            return (c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c) == lower;
        }) != r.text.end();
    if (!aboutWindow && !injected) return finish(r);
    vector<int64_t> ids;
    bool fromList = false, usable = false, cached = false;
    auto& at = appTools();
    {
        lock_guard<mutex> lock(at.mtx);
        at.syncLaunch();
        if (at.launch != launch) return finish(r);
        usable = at.listWindows != 0 && (!at.tools || at.tools->listWindows);
        if (usable && at.tools && !at.tools->windowTools.count(name)) return finish(r);
        cached = usable && at.windowsAt != chrono::steady_clock::time_point{} &&
                 chrono::steady_clock::now() - at.windowsAt < chrono::seconds(1);
        if (cached) ids = at.windows;
    }
    if (usable) {
        if (cached) fromList = true;
        else {
            if (beforeRetry && !beforeRetry()) return finish(r);
            ToolReply windows = callToolOnce(cli, "tc_list_windows", Json::object());
            if (windows.answered) {
                bool normal = windows.hasResult && !windows.isError;
                if (normal) {
                    if (windows.out) ids = appreply::readWindowList(*windows.out);
                    fromList = true;
                }
                lock_guard<mutex> lock(at.mtx);
                at.syncLaunch();
                if (at.launch == launch) {
                    at.listWindows = normal ? 1 : 0;
                    if (normal) {
                        at.windows = ids;
                        at.windowsAt = chrono::steady_clock::now();
                    }
                }
            }
        }
    }
    if (g_appLaunch != launch) return finish(r);
    if (!fromList) ids = std::move(errIds);
    if (injected) {
        if (find(ids.begin(), ids.end(), remembered) != ids.end()) return finish(r);
        if (fromList || !ids.empty()) {
            {
                lock_guard<mutex> lock(wc.mtx);
                if (wc.launch == launch && wc.id == remembered) {
                    wc.id = 0;
                    wc.tools.clear();
                    logWarning("anchorbolt") << "multi-window app: window " << remembered
                                             << " is gone; choosing again";
                }
            }
            remembered = 0;
            args.erase("window");
        }
    }
    if (ids.empty()) return finish(r);

    string list;
    for (int64_t v : ids) list += (list.empty() ? "" : ", ") + to_string(v);
    if (!fromList && known) {
        if (windowWarnDue(wc, name)) {
            logWarning("anchorbolt") << "multi-window app (windows " << list << "): " << name
                                     << " takes no window argument and cannot be used";
        }
        return finish(r);
    }

    if (ids.size() == 1) {
        if (!injected) return finish(r);
        if (beforeRetry && !beforeRetry()) return finish(r);
        ToolReply retry = callToolOnce(cli, name, args);
        return finish(retry);
    }
    int64_t pick = ids.front();
    if (remembered != 0 && find(ids.begin(), ids.end(), remembered) != ids.end()) pick = remembered;
    args["window"] = pick;
    if (beforeRetry && !beforeRetry()) return finish(r);
    ToolReply retry = callToolOnce(cli, name, args);
    if (retry.isError || !retry.hasResult) {
        // Only the compatibility fallback interprets another window-list
        // error as a tool that takes no `window` argument.
        bool noArg = !fromList && !windowIdsFromError(retry).empty();
        {
            lock_guard<mutex> lock(wc.mtx);
            wc.syncLaunch();
            if (wc.launch != launch) return finish(retry);
            wc.tools.erase(name);
            if (noArg) wc.noWindow.insert(name);
        }
        if (windowWarnDue(wc, name)) {
            logWarning("anchorbolt") << "multi-window app (windows " << list << "): " << name
                                     << (noArg ? " takes no window argument and cannot be used"
                                               : " failed with window " + to_string(pick));
        }
        return finish(retry);
    }
    bool changed;
    {
        lock_guard<mutex> lock(wc.mtx);
        wc.syncLaunch();
        if (wc.launch != launch) return finish(retry);
        changed = wc.id != pick;
        wc.id = pick;
        wc.tools.insert(name);
    }
    if (changed) {
        logWarning("anchorbolt") << "multi-window app (windows " << list << "): " << name
                                 << " needs a window; using window " << pick
                                 << (pick == ids.front() ? " (first listed)" : " (as before)");
    }
    return finish(retry);
}

// App tools that read pixels (screen, Fbos, status images) or write captures
// to disk. With --no-screenshots the command channel refuses these by name
// BEFORE calling the app, so the app never reads its screen for us. Metadata
// tools (tc_list_images, tc_list_fbos, tc_get_status) stay allowed, and so
// does tc_stop_recording (stopping is always fine).
bool isImageTool(const string& name) {
    static const set<string> kImageTools = {
        "tc_get_screenshot",    // screen as PNG/JPEG
        "tc_save_screenshot",   // screen to a file
        "tc_get_status_image",  // app-registered status images
        "tc_get_stencil",       // Fbo stencil as PNG
        "tc_analyze_image",     // pixel values (pixel/grid/line ops), optional capture file
        "tc_start_recording",   // screen to a video file
    };
    return kImageTools.count(name) > 0;
}

const char* const kNoScreenshotsError =
    "this app does not send screenshots (--no-screenshots at the venue)";

} // namespace startimpl
