#include "AppReply.h"
#include "common/JsonSafe.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <limits>
#include <thread>

#if defined(__linux__) || defined(__APPLE__)
#include <pthread.h>
#endif

using namespace std;
using tc::Json;

namespace appreply {

static_assert(kMaxDepth + 16 <= jsafe::kMaxAppNesting);

namespace {
atomic<uint64_t> droppedReplies{0};

void recordDepthDrop() {
    droppedReplies.fetch_add(1, memory_order_relaxed);
    using Clock = chrono::steady_clock;
    static atomic<Clock::rep> nextWarning{Clock::duration::min().count()};
    auto now = Clock::now().time_since_epoch();
    auto next = nextWarning.load(memory_order_relaxed);
    while (now.count() >= next) {
        auto later = now + chrono::duration_cast<Clock::duration>(chrono::hours(1));
        if (nextWarning.compare_exchange_weak(next, later.count(), memory_order_relaxed)) {
            tc::logWarning("anchorbolt") << "an app reply nested deeper than " << kMaxDepth
                                        << " levels; the over-deep part was dropped";
            break;
        }
    }
}
}  // namespace

uint64_t depthDrops() noexcept {
    return droppedReplies.load(memory_order_relaxed);
}

Json parse(const string& text) noexcept {
    try {
        if (jsafe::withinNesting(text, kMaxDepth)) return jsafe::parse(text, kMaxDepth);

        // Validate without a DOM, including syntax in fields we will drop.
        if (!Json::accept(text)) return Json(Json::value_t::discarded);
        size_t root = text.find_first_not_of(" \t\r\n");
        if (root == string::npos || text[root] != '{') {
            recordDepthDrop();
            return Json();
        }
        string kept;
        kept.reserve(text.size());
        kept.append(text, 0, root + 1);
        size_t start = string::npos;
        bool haveMember = false, dropped = false;
        size_t depth = 1, maxDepth = 1;
        bool quoted = false;
        for (size_t i = root + 1; i < text.size(); ++i) {
            char c = text[i];
            if (!quoted && depth == 1 && (c == ',' || c == '}')) {
                if (start != string::npos) {
                    if (maxDepth <= kMaxDepth) {
                        if (haveMember) kept += ',';
                        kept.append(text, start, i - start);
                        haveMember = true;
                    } else dropped = true;
                }
                if (c == '}') {
                    kept.append(text, i, text.size() - i);
                    if (dropped) recordDepthDrop();
                    return jsafe::parse(kept, kMaxDepth);
                }
                start = string::npos;
                maxDepth = 1;
                continue;
            }
            if (start == string::npos && c != ' ' && c != '\t' && c != '\r' && c != '\n')
                start = i;
            if (quoted) {
                if (c == '\\' && i + 1 < text.size()) ++i;
                else if (c == '"') quoted = false;
            } else if (c == '"') quoted = true;
            else if (c == '[' || c == '{') {
                ++depth;
                if (depth > maxDepth) maxDepth = depth;
            } else if (c == ']' || c == '}') --depth;
        }
        return Json(Json::value_t::discarded);
    } catch (...) {
        return Json(Json::value_t::discarded);
    }
}

// Older apps send replies over 16 KB as headers, then body, without TCP_NODELAY.
// On a reused connection Nagle holds the body for the headers' delayed ACK:
// 40 ms on Linux (measured: 30 -> 13 fps), up to 200 ms on Windows.
// A new connection ACKs at once, so older apps get one connection per capture.
// git describe's release tag, optional distance/hash, and optional dirty mark.
bool keepsCaptureConnections(const string& version) noexcept {
    size_t i = 0;
    auto number = [&](uint64_t& n) {
        size_t start = i;
        n = 0;
        while (i < version.size() && version[i] >= '0' && version[i] <= '9') {
            unsigned digit = version[i++] - '0';
            if (n > (numeric_limits<uint64_t>::max() - digit) / 10) return false;
            n = n * 10 + digit;
        }
        return i > start && (i - start == 1 || version[start] != '0');
    };
    auto take = [&](char c) { return i < version.size() && version[i++] == c; };
    uint64_t major, minor, patch, distance;
    if (!take('v') || !number(major) || !take('.') || !number(minor) ||
        !take('.') || !number(patch)) return false;
    if (i < version.size() && version.compare(i, 6, "-dirty") != 0) {
        if (!take('-') || !number(distance) || !take('-') || !take('g')) return false;
        size_t start = i;
        while (i < version.size() && ((version[i] >= '0' && version[i] <= '9') ||
               (version[i] >= 'a' && version[i] <= 'f') || (version[i] >= 'A' && version[i] <= 'F'))) ++i;
        if (i == start) return false;
    }
    if (version.compare(i, 6, "-dirty") == 0) i += 6;
    return i == version.size() && (major > 0 || minor > 9 || (minor == 9 && patch >= 2));
}

Health readHealth(const Json& h, Problems& problems) {
    Health out;
    if (!h.is_object()) {
        problems.push_back("health: reply is not a JSON object");
        return out;
    }
    auto pid = h.find("pid");
    if (pid != h.end()) {
        if (!pid->is_number_integer()) problems.push_back("health: \"pid\" is not an integer");
        else if ((!pid->is_number_unsigned() && jsafe::i64(h, "pid") < 0) ||
                 jsafe::u64(h, "pid") > 4294967295ULL)
            problems.push_back("health: \"pid\" is out of range");
        else out.pid = (int64_t)jsafe::u64(h, "pid");
    }
    auto version = h.find("version");
    if (version != h.end() && version->is_string()) {
        const auto& v = version->get_ref<const string&>();
        if (!v.empty() && v.size() <= 64) out.version = v;
    }
    auto level = h.find("toolLevel");
    if (level != h.end()) {
        if (!level->is_string()) problems.push_back("health: \"toolLevel\" is not a string");
        else if (level->get_ref<const string&>().empty() || level->get_ref<const string&>().size() > 32)
            problems.push_back("health: \"toolLevel\" must be 1..32 bytes");
        else out.toolLevel = jsafe::str(h, "toolLevel");
    }
    for (const char* key : {"fps", "width", "height", "cpuSeconds"}) {
        auto it = h.find(key);
        if (it != h.end() && !it->is_number())
            problems.push_back(string("health: \"") + key + "\" is not a number");
    }
    return out;
}

optional<ToolSet> readToolsList(const Json& result, Problems& problems) {
    if (!result.is_object()) {
        problems.push_back("tools/list: reply is not a JSON object");
        return nullopt;
    }
    auto tools = result.find("tools");
    if (tools == result.end() || !tools->is_array()) {
        problems.push_back("tools/list: \"tools\" is missing or not an array");
        return nullopt;
    }
    ToolSet out;
    for (const auto& t : jsafe::array(result, "tools")) {
        if (!t.is_object()) {
            problems.push_back("tools/list: an entry is not an object");
            continue;
        }
        auto name = t.find("name");
        if (name == t.end() || !name->is_string()) {
            problems.push_back("tools/list: an entry has no string \"name\"");
            continue;
        }
        string n = jsafe::str(t, "name");
        if (n == "tc_get_status") out.status = true;
        if (n == "tc_get_alerts") out.alerts = true;
        if (n == "tc_mouse_move" || n == "tc_key_press") out.control = true;
        if (n == "tc_list_windows") out.listWindows = true;
        if (jsafe::object(jsafe::object(t, "inputSchema"), "properties").contains("window"))
            out.windowTools.insert(n);
    }
    return out;
}

vector<string> readAlerts(const Json& reply, Problems& problems) {
    vector<string> out;
    if (!reply.is_object()) {
        problems.push_back("tc_get_alerts: reply is not a JSON object");
        return out;
    }
    auto alerts = reply.find("alerts");
    if (alerts != reply.end() && !alerts->is_array())
        problems.push_back("tc_get_alerts: \"alerts\" is not an array");
    for (const auto& a : jsafe::array(reply, "alerts")) {
        if (!a.is_object()) {
            problems.push_back("tc_get_alerts: an \"alerts\" entry is not an object");
            continue;
        }
        auto text = a.find("text");
        if (text == a.end() || !text->is_string()) {
            problems.push_back("tc_get_alerts: an \"alerts\" entry has no string \"text\"");
            continue;
        }
        string s = jsafe::str(a, "text");
        if (!s.empty()) out.push_back(std::move(s));
    }
    return out;
}

Status readStatus(const Json& reply, Problems& problems) {
    Status out;
    if (!reply.is_object()) {
        problems.push_back("tc_get_status: reply is not a JSON object");
        return out;
    }
    auto images = reply.find("images");
    if (images != reply.end() && !images->is_array())
        problems.push_back("tc_get_status: \"images\" is not an array");
    for (const auto& image : jsafe::array(reply, "images")) {
        if (image.is_string()) out.images.push_back(image.get<string>());
        else problems.push_back("tc_get_status: an \"images\" entry is not a string");
    }
    auto values = reply.find("values");
    if (values != reply.end() && !values->is_structured())
        problems.push_back("tc_get_status: \"values\" is not an array or object");
    out.hasContent = !jsafe::array(reply, "values").empty() ||
                     !jsafe::object(reply, "values").empty() || !out.images.empty();
    return out;
}

vector<int64_t> readWindowList(const Json& reply) {
    vector<int64_t> out;
    set<int64_t> seen;
    for (const auto& w : jsafe::array(reply, "windows")) {
        if (!w.is_object()) continue;
        auto id = w.find("id");
        if (id == w.end() || !id->is_number_integer()) continue;
        uint64_t n = jsafe::u64(w, "id");
        if (n == 0 || n > (uint64_t)numeric_limits<int64_t>::max()) continue;
        if (seen.insert((int64_t)n).second) out.push_back((int64_t)n);
    }
    return out;
}

int toolsListRetrySec(int failures) {
    if (failures <= 1) return 5;
    if (failures >= 5) return 60;
    return 5 << (failures - 1);
}

// ---- selftest ----

namespace {
#if defined(__linux__) || defined(__APPLE__)
template<class F>
bool onSmallStack(F& run) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return false;
    int error = pthread_attr_setstacksize(&attr, 512 * 1024);
    pthread_t worker;
    if (!error) error = pthread_create(&worker, &attr, [](void* arg) -> void* {
        (*static_cast<F*>(arg))();
        return nullptr;
    }, &run);
    pthread_attr_destroy(&attr);
    if (error) return false;
    // Do not let the callable go out of scope while the worker might use it.
    if (pthread_join(worker, nullptr) != 0) terminate();
    return true;
}
#endif

bool depthRoundTrip(int depth, const string& shape) {
    string text = R"({"ok":true,"values":)";
    string close;
    for (int i = 1; i < depth; ++i) {
        bool object = shape == "objects" || (shape == "mixed" && i % 2 == 0);
        text += object ? R"({"children":)" : "[";
        close += object ? '}' : ']';
    }
    text += "\"leaf\"";
    text.append(close.rbegin(), close.rend());
    text += '}';

    uint64_t drops = depthDrops();
    Json parsed = parse(text);
    Json copy = parsed;                         // health/status copies in StartSupervise.cpp
    string dumped = copy.dump(-1, ' ', false, Json::error_handler_t::replace);
    bool kept = depth <= kMaxDepth;
    if (dumped != (kept ? text : R"({"ok":true})") ||
        !copy.is_object() || !copy.value("ok", false) || copy.contains("values") != kept ||
        depthDrops() != drops + (kept ? 0 : 1)) return false;

    Json out = Json::object();
    out.update(copy);                           // tools/call text block merge
    Json heartbeat = {{"custom", out}};
    if (heartbeat.dump() != "{\"custom\":" + dumped + "}") return false;
    Problems problems;
    if (readStatus(out, problems).hasContent != kept || !problems.empty()) return false;

    // Match parseMcpReply's recursive string-restoration walk.
    int deepest = 0, leaves = 0;
    auto walk = [&](auto& self, Json& j, int level) -> void {
        if (j.is_structured()) {
            if (level > deepest) deepest = level;
            for (auto& v : j) self(self, v, level + 1);
        } else if (j.is_string()) {
            if (j.get_ref<const string&>() == "leaf") ++leaves;
        }
    };
    walk(walk, out, 1);
    return deepest == (kept ? depth : 1) && leaves == (kept ? 1 : 0);
}
}  // namespace

int cmdSelftest(const vector<string>&) {
    int checks = 0, fails = 0, skipped = 0;
    auto expect = [&](const string& what, bool ok) {
        ++checks;
        if (!ok) { ++fails; cerr << "FAIL " << what << endl; }
    };
    for (const string& shape : {"arrays", "objects", "mixed"}) {
        for (int depth : {kMaxDepth, kMaxDepth + 1}) {
            for (bool small : {false, true}) {
#if !defined(__linux__) && !defined(__APPLE__)
                if (small) { ++skipped; continue; }
#endif
                string what = "depth " + to_string(depth) + " on a " +
                              (small ? "512 KiB" : "platform-default") + " thread (" + shape + ")";
                cout << "appreply-selftest: " << what << endl;
                bool ok = false;
                auto run = [&] {
                    try { ok = depthRoundTrip(depth, shape); }
                    catch (const exception& e) { cerr << what << ": " << e.what() << endl; }
                    catch (...) { cerr << what << ": unexpected exception" << endl; }
                };
                try {
                    if (!small) {
                        thread worker(run);
                        worker.join();
                    }
#if defined(__linux__) || defined(__APPLE__)
                    else if (!onSmallStack(run)) ok = false;
#endif
                } catch (const exception& e) { cerr << what << ": " << e.what() << endl; }
                expect(what, ok);
            }
        }
    }
    const vector<pair<string, bool>> versions = {
        {"v0.9.0", false}, {"v0.9.1", false}, {"v0.9.2", true}, {"v0.9.3", true},
        {"v0.9.10", true}, {"v0.10.0", true}, {"v1.0.0", true}, {"v10.0.0", true},
        {"v0.9.2-dirty", true}, {"v0.9.1-327-g50985a1e5", false},
        {"v0.9.2-3-gabcdef0-dirty", true}, {"v0.9.2-3-gabcdef0", true},
        {"v0.9.1-dirty", false}, {"v0.9.2-0-gABCDEF0", true},
        {"", false}, {"unknown", false}, {"50985a1e5", false},
        {"v0.10.0-rc1", false}, {" v0.9.2", false}, {"v0.9.2 ", false},
        {"v0.9.2\n", false}, {"v0. 9.2", false}, {"0.9.2", false},
        {"v0.9", false}, {"v0.9.", false}, {"v0.9.02", false}, {"v00.9.2", false}, {"v0.09.2", false}, {"v.9.2", false}, {"v0..2", false},
        {"v-1.9.2", false}, {"v0.+9.2", false}, {"v0.9.2.1", false},
        {"v0.9.2-3", false}, {"v0.9.2-3-g", false}, {"v0.9.2-3-gxyz", false},
        {"v0.9.2--gabc", false}, {"v0.9.2-3-abc", false},
        {"v0.9.2-dirty-3-gabc", false}, {"v0.9.2-dirty-dirty", false},
        {"v0.9.2-3-gabc-dirty-extra", false}, {string("v0.9.2\0", 7), false},
        {"v18446744073709551615.0.0", true},
        {"v18446744073709551616.0.0", false}, {"v0.18446744073709551616.2", false},
        {"v0.9.18446744073709551616", false}, {"v0.9.2-18446744073709551616-gabc", false}
    };
    for (const auto& v : versions)
        expect("capture connections: " + v.first, keepsCaptureConnections(v.first) == v.second);
    Problems p;
    expect("version absent", readHealth(Json::object(), p).version.empty() && p.empty());
    for (const Json& v : vector<Json>{nullptr, true, 1, 1.5, Json::array(), Json::object(), "", string(65, 'a'), string(1024 * 1024, 'a')}) {
        expect("bad version quiet", readHealth({{"version", v}}, p).version.empty() && p.empty());
    }
    for (const string& v : vector<string>{"v0.9.2", "unknown", "a", string(64, 'a'), string("v0\0\n", 4)}) {
        expect("version preserved", readHealth({{"version", v}}, p).version == v && p.empty());
    }
    Json h = {{"pid", 123}, {"fps", 59.5}, {"width", 1280}, {"height", 720},
              {"cpuSeconds", 2.5}, {"toolLevel", "ReadOnly"}};
    auto health = readHealth(h, p);
    expect("health", health.pid == 123 && health.toolLevel == "ReadOnly" && p.empty());
    expect("shallow parse unchanged", parse(h.dump()) == h);
    vector<Json> wrong = {"str", Json::array(), Json::object(), nullptr, true};
    for (const auto& v : wrong) {
        p.clear();
        expect("bad pid absent", readHealth({{"pid", v}}, p).pid == 0 && p.size() == 1);
        for (const char* key : {"fps", "width", "height", "cpuSeconds"}) {
            p.clear(); readHealth({{key, v}}, p);
            expect(string("bad ") + key, p.size() == 1);
        }
    }
    for (const Json& v : vector<Json>{nullptr, true, 1, 1.5, Json::array(), Json::object(), "", string(33, 'a'), string(1024 * 1024, 'a')}) {
        p.clear();
        expect("bad toolLevel", readHealth({{"toolLevel", v}}, p).toolLevel.empty() && p.size() == 1);
    }
    for (const Json& v : vector<Json>{-1, 1.0, uint64_t(1) << 63, numeric_limits<uint64_t>::max(), uint64_t(4294967296ULL)}) {
        p.clear();
        expect("pid range/type", readHealth({{"pid", v}}, p).pid == 0 && p.size() == 1);
    }
    p.clear();
    expect("pid beyond uint64", readHealth(parse("{\"pid\":1180591620717411303424}"), p).pid == 0 && p.size() == 1);
    Problems same;
    readHealth({{"pid", "wrong"}}, same);
    expect("stable pid problem", same == p);
    p.clear();
    expect("pid upper bound", readHealth({{"pid", 4294967295ULL}}, p).pid == 4294967295LL && p.empty());
    expect("pid zero", readHealth({{"pid", 0}}, p).pid == 0 && p.empty());
    expect("health absent fields", readHealth(Json::object(), p).pid == 0 && p.empty());
    expect("toolLevel 32 bytes", readHealth({{"toolLevel", string(32, 'a')}}, p).toolLevel.size() == 32 && p.empty());
    h["version"] = string(1024 * 1024, 'a');
    expect("large string unchanged", parse(h.dump()) == h);
    Json tools = {{"tools", Json::array({
        {{"name", "tc_get_health"}, {"inputSchema", {{"properties", {{"window", {{"type", "integer"}}}}}}}},
        {{"name", "tc_get_status"}}, {{"name", "tc_get_alerts"}},
        {{"name", "tc_key_press"}}, {{"name", "tc_list_windows"}}
    })}};
    p.clear();
    auto ts = readToolsList(tools, p);
    expect("tools/list", ts && ts->status && ts->alerts && ts->control && ts->listWindows &&
           ts->windowTools == set<string>{"tc_get_health"} && p.empty());
    expect("tools parse unchanged", parse(tools.dump()) == tools);
    for (const auto& v : wrong) {
        p.clear();
        if (!v.is_array()) expect("bad tools array", !readToolsList({{"tools", v}}, p) && p.size() == 1);
        p.clear();
        auto t = readToolsList({{"tools", Json::array({v})}}, p);
        expect("bad tools entry", t && !t->status && p.size() == 1);
        p.clear();
        if (!v.is_string()) {
            t = readToolsList({{"tools", Json::array({{{"name", v}}})}}, p);
            expect("bad tool name", t && !t->control && p.size() == 1);
        }
        p.clear();
        t = readToolsList({{"tools", Json::array({{{"name", "x"}, {"inputSchema", v}}})}}, p);
        expect("bad schema", t && t->windowTools.empty());
        t = readToolsList({{"tools", Json::array({{{"name", "x"}, {"inputSchema", {{"properties", v}}}}})}}, p);
        expect("bad properties", t && t->windowTools.empty());
    }
    p.clear();
    expect("missing tools", !readToolsList(Json::object(), p) && p.size() == 1);
    p.clear();
    auto emptyTools = readToolsList({{"tools", Json::array()}}, p);
    expect("empty tools valid", emptyTools && !emptyTools->status && !emptyTools->alerts &&
           !emptyTools->control && !emptyTools->listWindows && p.empty());
    auto mouse = readToolsList({{"tools", Json::array({{{"name", "tc_mouse_move"}}})}}, p);
    expect("mouse control", mouse && mouse->control);
    Json status = {{"values", Json::array({{{"label", "x"}, {"value", 1}}})}, {"images", {"view"}}};
    p.clear();
    auto s = readStatus(status, p);
    expect("status", s.hasContent && s.images == vector<string>{"view"} && p.empty());
    expect("status object values", readStatus({{"values", {{"x", 1}}}}, p).hasContent);
    expect("empty status", !readStatus(Json::object(), p).hasContent && p.empty());
    expect("empty values", !readStatus({{"values", Json::array()}}, p).hasContent);
    Json alerts = {{"alerts", Json::array({{{"text", "hello"}}, {{"text", ""}}})}};
    expect("alerts", readAlerts(alerts, p) == vector<string>{"hello"} && p.empty());
    expect("missing alerts", readAlerts(Json::object(), p).empty() && p.empty());
    for (const Json& v : vector<Json>{nullptr, false, 1, 1.5, "str", Json::object(), Json::array()}) {
        if (!v.is_array()) {
            p.clear();
            expect("bad alerts array", readAlerts({{"alerts", v}}, p).empty() && p.size() == 1);
            p.clear();
            expect("bad images array", readStatus({{"images", v}}, p).images.empty() && p.size() == 1);
        }
        p.clear();
        expect("bad alert entry", readAlerts({{"alerts", Json::array({v})}}, p).empty() && p.size() == 1);
        if (!v.is_string()) {
            p.clear();
            expect("bad alert text", readAlerts({{"alerts", Json::array({{{"text", v}}})}}, p).empty() && p.size() == 1);
            p.clear();
            expect("bad image entry", readStatus({{"images", Json::array({v})}}, p).images.empty() && p.size() == 1);
        }
        p.clear();
        expect("bad/empty values", !readStatus({{"values", v}}, p).hasContent && p.size() == (v.is_structured() ? 0 : 1));
        expect("bad windows", readWindowList({{"windows", v}}).empty());
        expect("bad window entry", readWindowList({{"windows", Json::array({v})}}).empty());
        auto ids = readWindowList({{"windows", Json::array({{{"id", v}}})}});
        expect("window id type", v.is_number_integer() ? ids == vector<int64_t>{1} : ids.empty());
    }
    Json windows = {{"windows", Json::array({{{"id", 3}, {"title", "main"}}, {{"id", 7}}, {{"id", 3}},
        {{"id", 0}}, {{"id", -1}}, {{"id", 1.0}}, {{"id", uint64_t(1) << 63}},
        {{"id", numeric_limits<uint64_t>::max()}}, {{"id", numeric_limits<int64_t>::max()}}})}};
    expect("windows ordered unique and bounded", readWindowList(windows) == vector<int64_t>{3, 7, numeric_limits<int64_t>::max()});
    expect("missing window id", readWindowList({{"windows", Json::array({Json::object()})}}).empty());
    for (const Json& v : vector<Json>{Json::array(), "str", 12, 1.5, nullptr, false}) {
        p.clear();
        expect("health root", readHealth(v, p).pid == 0 && p.size() == 1);
        p.clear(); expect("tools root", !readToolsList(v, p) && p.size() == 1);
        p.clear(); expect("alerts root", readAlerts(v, p).empty() && p.size() == 1);
        p.clear(); expect("status root", !readStatus(v, p).hasContent && p.size() == 1);
        expect("windows root", readWindowList(v).empty());
        expect("root parse unchanged", parse(v.dump()) == v);
    }
    string deep = string(100000, '[') + "0" + string(100000, ']');
    expect("deep field dropped", parse("{\"before\":1,\"deep\":" + deep + ",\"after\":2}") == Json({{"before", 1}, {"after", 2}}));
    expect("deep root dropped", parse(deep).is_null());
    string objects;
    for (int i = 0; i < 100000; ++i) objects += "{\"x\":";
    objects += "0" + string(100000, '}');
    expect("deep objects dropped", parse("{\"deep\":" + objects + ",\"ok\":true}") == Json({{"ok", true}}));
    string boundary = string(kMaxDepth, '[') + "0" + string(kMaxDepth, ']');
    expect("depth boundary preserved", parse(boundary) == jsafe::parse(boundary, kMaxDepth));
    for (const string& text : {string("{"), string("[true,]"), string("1e9999"), deep + "!"})
        expect("parse error", parse(text).is_discarded());
    uint64_t drops = depthDrops();
    expect("drop counted", parse(deep).is_null() && depthDrops() == drops + 1);
    drops = depthDrops();
    expect("within cap not counted", parse(boundary) == jsafe::parse(boundary, kMaxDepth) && depthDrops() == drops);
    for (int nodes : {255, 256}) {
        string chain = "{\"status\":\"ok\",\"tree\":";
        for (int i = 0; i < nodes; ++i) chain += "{\"children\":[";
        chain += '0';
        for (int i = 0; i < nodes; ++i) chain += "]}";
        chain += '}';
        Json result = parse(chain);
        expect("node chain", result.is_object() && result["status"] == "ok" &&
               result.contains("tree") == (nodes == 255));
    }
    for (const string& text : {string("{\"fps\":NaN}"), string("{\"fps\":Infinity}"),
                              string("{\"fps\":1e400}"), "{\"pid\":" + string(5000, '9') + "}"})
        expect("unrepresentable number", parse(text).is_discarded());
    p.clear();
    Json zero = parse("{\"pid\":-0}");
    expect("negative zero parses", !zero.is_discarded());
    expect("negative zero pid", readHealth(zero, p).pid == 0 && p.empty());
    p.clear();
    Json exponent = parse("{\"pid\":1e2}");
    expect("exponent parses", !exponent.is_discarded());
    readHealth(exponent, p);
    expect("exponent pid is not integer", p.size() == 1);
    string brackets = "{\"a\":\"" + string(600, '[') + "\"}";
    expect("brackets in string", parse(brackets) == jsafe::parse(brackets, kMaxDepth));
    string escaped = R"({"a":"x\"[[[","b":1})";
    expect("escaped quote", parse(escaped) == jsafe::parse(escaped, kMaxDepth));
    string over = string(kMaxDepth + 10, '[') + "0" + string(kMaxDepth + 10, ']');
    expect("deep only member", parse("{\"deep\":" + over + "}") == Json::object());
    expect("deep first member", parse("{\"deep\":" + over + ",\"a\":1}") == Json({{"a", 1}}));
    expect("deep last member", parse("{\"a\":1,\"deep\":" + over + "}") == Json({{"a", 1}}));
    expect("member whitespace", parse(" \n { \t \"deep\" : " + over + " , \"a\" : 1 \n } \t") == Json({{"a", 1}}));
    expect("escaped quote with deep member", parse(escaped.substr(0, escaped.size() - 1) +
           ",\"deep\":" + over + "}") == jsafe::parse(escaped, kMaxDepth));
    expect("deep object trailing garbage", parse("{\"deep\":" + over + "}!").is_discarded());
    expect("unbalanced deep text", parse("{\"a\":" + string(1000, '[')).is_discarded());

    for (bool withDeep : {false, true}) {
        double times[2];
        int index = 0;
        for (int n : {50000, 200000}) {
            string text = "{\"values\":[";
            for (int i = 0; i < n; ++i) {
                if (i) text += ',';
                text += R"({"label":"x","value":1})";
            }
            text += ']';
            if (withDeep) text += ",\"deep\":" + over;
            text += '}';
            double best = numeric_limits<double>::max();
            for (int run = 0; run < 3; ++run) {
                auto begin = chrono::steady_clock::now();
                Json result = parse(text);
                double elapsed = chrono::duration<double>(chrono::steady_clock::now() - begin).count();
                if (elapsed < best) best = elapsed;
                expect("wide reply values", result.is_object() && result.contains("values") &&
                       result["values"].is_array() && result["values"].size() == (size_t)n &&
                       !result.contains("deep"));
                if (!withDeep) expect("wide plain parse unchanged", result == jsafe::parse(text, kMaxDepth));
            }
            times[index++] = best;
        }
        if (times[0] < 0.001) ++skipped;
        else expect(withDeep ? "over-cap parse linearity" : "plain parse linearity", times[1] / times[0] <= 10);
    }
    vector<int> backoff = {5, 10, 20, 40, 60, 60, 60};
    for (size_t i = 0; i < backoff.size(); ++i)
        expect("back-off", toolsListRetrySec((int)i + 1) == backoff[i]);
    expect("back-off large", toolsListRetrySec(numeric_limits<int>::max()) == 60);
    if (fails) {
        cerr << "appreply-selftest: " << fails << " of " << checks << " checks failed (" << skipped << " skipped)" << endl;
        return 1;
    }
    cout << "appreply-selftest: all " << checks << " checks passed (" << skipped << " skipped)" << endl;
    return 0;
}

}  // namespace appreply
