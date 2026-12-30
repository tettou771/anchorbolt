#include "Sink.h"
#include "JsonSafe.h"

#include <tcxCurl.h>

#include <algorithm>
#include <fstream>
#include <iostream>

using namespace std;
using namespace tc;
namespace fs = std::filesystem;

shared_ptr<Notifier> g_notifier;

namespace {

// Each sink sends at most one queued event per kMinSendInterval, so
// kQueueCap × kMinSendInterval (about 50 s) is the most a notification can
// be late from queuing; beyond that the queue collapses into one summary.
constexpr size_t kQueueCap = 50;
constexpr auto kMinSendInterval = chrono::seconds(1);
constexpr auto kRetryDelay = chrono::seconds(15);
// From flushAndStop entry, every sink the worker is not busy with drains
// within this budget. A busy sink first waits for its in-flight request
// (at most its 5 s timeout), then uses any budget left. The whole call is
// bounded by max(this budget, the in-flight request's remainder). Previously
// dead sinks cost a 5 s timeout each, one sink after another.
constexpr auto kFinalDrainBudget = chrono::seconds(3);
// The HTTP client in use does not expose response headers, so the receiver's
// own Retry-After is not available: a 429 waits 2 s, doubling on each
// consecutive 429 up to 60 s, back to 2 s after the next delivery.
constexpr auto kRateLimitFirst = chrono::seconds(2);
constexpr auto kRateLimitMax = chrono::seconds(60);
constexpr size_t kMaxSummaryTypes = 8;

SinkSendResult classifyStatus(int status) {
    if (status == 429) return SinkSendResult::RateLimited;
    if ((status >= 200 && status < 300) || (status >= 400 && status < 500))
        return SinkSendResult::Done;
    return SinkSendResult::Retry;
}

// Consecutive 429s after a response: one more on 429, back to 0 on a
// delivery, unchanged otherwise (a 5xx between two 429s does not reset it).
int countRateLimits(int n, int status) {
    if (status == 429) return n + 1;
    if (status >= 200 && status < 300) return 0;
    return n;
}

// Wait after the n-th consecutive 429 (n >= 1).
chrono::milliseconds rateLimitWait(int n) {
    chrono::milliseconds w = kRateLimitFirst;
    for (int i = 1; i < n && w < kRateLimitMax; ++i) w *= 2;
    return min<chrono::milliseconds>(w, kRateLimitMax);
}

// rateLimits = consecutive 429s so far, this one included.
chrono::milliseconds retryAfter(SinkSendResult result, int rateLimits = 0) {
    switch (result) {
        case SinkSendResult::Done: return kMinSendInterval;
        case SinkSendResult::Retry: return kRetryDelay;
        case SinkSendResult::RateLimited:
            return max<chrono::milliseconds>(kMinSendInterval, rateLimitWait(rateLimits));
    }
    return kRetryDelay;
}

string summaryEvent(const NotSent& t) {
    string worst;
    int count = 0;
    for (const auto& [ev, n] : t.perEvent) {
        if (ev == "other" && t.perEvent.size() > 1) continue;
        // Map order breaks a full tie alphabetically.
        if (worst.empty() || eventRank(ev) < eventRank(worst) ||
            (eventRank(ev) == eventRank(worst) && n > count)) {
            worst = ev;
            count = n;
        }
    }
    return worst;
}

string notSentParts(const NotSent& t) {
    string parts;
    auto part = [&](const string& ev, int n) {
        parts += (parts.empty() ? "" : ", ") + to_string(n) + " " + ev;
    };
    for (const auto& [ev, n] : t.perEvent)
        if (ev != "other") part(ev, n);
    auto other = t.perEvent.find("other");
    if (other != t.perEvent.end()) part(other->first, other->second);
    return parts;
}

string notSentText(const NotSent& t) {
    return to_string(t.total) + (t.total == 1 ? " notification was" : " notifications were") +
           " not sent (this sink's queue was full): " + notSentParts(t) + "; see the event list";
}

void countNotSent(NotSent& tally, const SinkEvent& p) {
    if (p.notSent.empty()) tally.add(p.event, 1, p.app);
    else tally.merge(p.notSent);
}

bool pushBounded(deque<SinkEvent>& q, SinkEvent e, bool keepHead) {
    if (q.size() < kQueueCap) {
        q.push_back(std::move(e));
        return false;
    }
    NotSent tally;
    auto first = q.begin() + (keepHead ? 1 : 0);
    for (auto it = first; it != q.end(); ++it) countNotSent(tally, *it);
    countNotSent(tally, e);
    q.erase(first, q.end());
    q.push_back({summaryEvent(tally), "", e.time, tally.app, std::move(tally)});
    return true;
}

void mergeLeadingSummaries(deque<SinkEvent>& q) {
    if (q.size() < 2 || q[0].notSent.empty() || q[1].notSent.empty()) return;
    q[0].notSent.merge(q[1].notSent);
    q[0].event = summaryEvent(q[0].notSent);
    q[0].app = q[0].notSent.app;
    q.erase(q.begin() + 1);
}

// JSON-string-escape a substituted value (no surrounding quotes) so an app
// name or log line with quotes can't break a JSON body template.
string jsonEscape(const string& v) {
    string out;
    out.reserve(v.size());
    for (unsigned char c : v) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += (char)c;
                }
        }
    }
    return out;
}

void replaceAll(string& s, const string& key, const string& val) {
    size_t pos = 0;
    while ((pos = s.find(key, pos)) != string::npos) {
        s.replace(pos, key.size(), val);
        pos += val.size();
    }
}

bool hasCtl(const string& v) {
    return v.find_first_of("\r\n") != string::npos;
}

// http:// or https:// only (case-insensitive scheme), no whitespace/control
// characters anywhere in the URL.
bool isHttpUrl(const string& url) {
    if (url.size() > 2048) return false;
    string head = url.substr(0, 8);
    for (char& c : head) c = (char)tolower((unsigned char)c);
    if (head.rfind("https://", 0) != 0 && head.rfind("http://", 0) != 0) return false;
    for (unsigned char c : url)
        if (c <= 0x20 || c == 0x7f) return false;
    return true;
}

// `rel` resolved against `base`, only if it stays inside base.
optional<fs::path> insideDir(const fs::path& base, const string& rel) {
    fs::path r(rel);
    if (rel.empty() || r.is_absolute() || r.has_root_name() || r.has_root_directory())
        return nullopt;
    error_code ec;
    fs::path b = fs::weakly_canonical(base, ec);
    if (ec) return nullopt;
    fs::path f = fs::weakly_canonical(b / r, ec);
    if (ec) return nullopt;
    fs::path relToBase = f.lexically_relative(b);
    if (relToBase.empty() || *relToBase.begin() == "..") return nullopt;
    return f;
}

string hostOf(const string& url) {
    size_t start = url.find("://");
    start = (start == string::npos) ? 0 : start + 3;
    size_t end = url.find_first_of("/:", start);
    return url.substr(start, end == string::npos ? string::npos : end - start);
}

} // namespace

// Most serious first; picks the event type a summary goes out as.
int eventRank(const string& ev) {
    static const char* const order[] = {"down", "restart", "alert", "update", "up", "stop"};
    for (int i = 0; i < 6; ++i) if (ev == order[i]) return i;
    return 6;
}

void NotSent::add(const string& event, int n, const string& appId) {
    if (n <= 0) return;
    if (empty()) app = appId;
    else if (app != appId) mixedApps = true;
    if (mixedApps) app.clear();
    total += n;
    const size_t types = perEvent.size() - perEvent.count("other");
    if (event == "other" || perEvent.count(event) || types < kMaxSummaryTypes)
        perEvent[event] += n;
    else
        perEvent["other"] += n;
}

void NotSent::merge(const NotSent& other) {
    for (const auto& [ev, n] : other.perEvent) add(ev, n, other.app);
    if (other.mixedApps) {
        mixedApps = true;
        app.clear();
    }
}

bool sinkCovers(const SinkConfig& cfg, const string& app, const string& group) {
    if (cfg.scope.empty()) return true;
    for (const auto& s : cfg.scope) {
        if (s == "all" || s == "All" || s == "ALL" || s == "*") return true;
        if (s == "app:" + app) return true;
        if (!group.empty() && s == group) return true;
    }
    return false;
}

const vector<SinkFieldInfo>& sinkFields() {
    static const vector<SinkFieldInfo> fields = {
        {SinkField::Preset, "preset", ConfigType::String},
        {SinkField::Url, "url", ConfigType::String},
        {SinkField::UrlEnv, "urlEnv", ConfigType::String},
        {SinkField::UrlFile, "urlFile", ConfigType::String},
        {SinkField::Method, "method", ConfigType::String},
        {SinkField::ContentType, "contentType", ConfigType::String},
        {SinkField::Body, "body", ConfigType::String},
        {SinkField::Interval, "interval", ConfigType::Integer},
        {SinkField::Events, "events", ConfigType::Strings},
        {SinkField::Scope, "scope", ConfigType::Strings}
    };
    return fields;
}

const char* sinkFieldName(SinkField field) {
    for (const auto& info : sinkFields())
        if (info.field == field) return info.name;
    throw logic_error("unknown sink field");
}

vector<SinkConfig> parseSinks(const Json& arr, const fs::path& configDir) {
    vector<SinkConfig> out;
    if (!arr.is_array()) return out;
    for (auto& j : arr) {
        if (!j.is_object()) continue;
        SinkConfig c;
        string preset = jsafe::str(j, sinkFieldName(SinkField::Preset));

        // The webhook URL is effectively a secret (anyone holding it can post
        // to the channel) — same escape hatches as the agent token: inline
        // url, urlEnv (env var name), or urlFile (path next to the config).
        c.url = jsafe::str(j, sinkFieldName(SinkField::Url));
        if (c.url.empty() && !jsafe::str(j, sinkFieldName(SinkField::UrlEnv)).empty()) {
            if (const char* v = getenv(jsafe::str(j, sinkFieldName(SinkField::UrlEnv)).c_str())) c.url = v;
        }
        if (c.url.empty() && !jsafe::str(j, sinkFieldName(SinkField::UrlFile)).empty()) {
            // The file must live inside the config dir (no absolute paths, no
            // ".." escapes).
            if (auto f = insideDir(configDir, jsafe::str(j, sinkFieldName(SinkField::UrlFile)))) {
                ifstream in(*f);
                if (in) getline(in, c.url);
                while (!c.url.empty() && (c.url.back() == '\r' || c.url.back() == ' '))
                    c.url.pop_back();
            } else {
                logWarning("anchorbolt") << "sink skipped: urlFile must be a relative path "
                                            "inside the config directory (preset '" << preset << "')";
                continue;
            }
        }
        if (c.url.empty()) {
            logWarning("anchorbolt") << "sink skipped: no url (preset '" << preset << "')";
            continue;
        }
        if (!isHttpUrl(c.url)) {
            logWarning("anchorbolt") << "sink skipped: url must be http:// or https:// (preset '"
                                     << preset << "')";
            continue;
        }

        if (preset == "slack") {
            c.bodyTemplate = R"({"text":"[{{app}}] {{event}}: {{msg}}"})";
        } else if (preset == "discord") {
            c.bodyTemplate = R"({"content":"[{{app}}] {{event}}: {{msg}}"})";
        } else if (preset == "ntfy") {
            c.contentType = "text/plain";
            c.bodyTemplate = "[{{app}}] {{event}}: {{msg}}";
        } else if (preset == "uptime-kuma") {
            c.heartbeat = true;
            c.method = "GET";
        } else if (!preset.empty()) {
            logWarning("anchorbolt") << "sink preset '" << preset
                                     << "' unknown; treating as generic";
        }
        // Explicit keys override whatever the preset filled in.
        c.method      = jsafe::str(j, sinkFieldName(SinkField::Method), c.method);
        c.contentType = jsafe::str(j, sinkFieldName(SinkField::ContentType), c.contentType);
        c.bodyTemplate = jsafe::str(j, sinkFieldName(SinkField::Body), c.bodyTemplate);
        c.intervalSec = (int)jsafe::i64(j, sinkFieldName(SinkField::Interval), c.intervalSec);
        if (j.contains(sinkFieldName(SinkField::Events)) && j[sinkFieldName(SinkField::Events)].is_array()) {
            for (auto& e : j[sinkFieldName(SinkField::Events)]) if (e.is_string()) c.events.push_back(e.get<string>());
        }
        if (j.contains(sinkFieldName(SinkField::Scope)) && j[sinkFieldName(SinkField::Scope)].is_array()) {
            for (auto& s : j[sinkFieldName(SinkField::Scope)]) if (s.is_string()) c.scope.push_back(s.get<string>());
        }
        if (!c.heartbeat && c.bodyTemplate.empty()) {
            c.bodyTemplate =
                R"({"app":"{{app}}","event":"{{event}}","msg":"{{msg}}","time":"{{time}}"})";
        }
        c.name = preset.empty() ? hostOf(c.url) : preset;
        out.push_back(std::move(c));
    }
    return out;
}

string validateApiSink(const Json& j, const Json* existing) {
    if (!j.is_object()) return "each sink must be an object";
    // A row identical to one already saved is kept as it is: the dashboard
    // sends the whole list back on every save, including entries that were
    // written by hand in the config file.
    if (existing && existing->is_array())
        for (const auto& e : *existing)
            if (e == j) return "";

    for (auto it = j.begin(); it != j.end(); ++it) {
        if (it.key() == "urlFile" || it.key() == "urlEnv")
            return "urlFile / urlEnv can only be set in the config file";
        const Json& v = it.value();
        if (v.is_string() && hasCtl(v.get<string>()) && it.key() != "body")
            return "'" + it.key() + "' must not contain line breaks";
        if (v.is_array()) {
            for (const auto& x : v)
                if (x.is_string() && hasCtl(x.get<string>()))
                    return "'" + it.key() + "' must not contain line breaks";
        }
    }

    if (!j.contains("url") || !j["url"].is_string() || !isHttpUrl(j["url"].get<string>()))
        return "url must be an http:// or https:// address";

    if (j.contains("method")) {
        if (!j["method"].is_string()) return "method must be GET or POST";
        string m = j["method"].get<string>();
        if (m != "GET" && m != "POST") return "method must be GET or POST";
    }
    if (j.contains("contentType")) {
        if (!j["contentType"].is_string()) return "unsupported contentType";
        string ct = j["contentType"].get<string>();
        if (ct != "application/json" && ct != "text/plain" &&
            ct != "application/x-www-form-urlencoded")
            return "contentType must be application/json, text/plain or "
                   "application/x-www-form-urlencoded";
    }
    for (const char* k : {"body", "preset"})
        if (j.contains(k) && !j[k].is_string()) return string("'") + k + "' must be a string";
    for (const char* k : {"events", "scope"}) {
        if (!j.contains(k)) continue;
        if (!j[k].is_array()) return string("'") + k + "' must be an array of strings";
        for (const auto& x : j[k])
            if (!x.is_string()) return string("'") + k + "' must be an array of strings";
    }
    if (j.contains("interval") && !j["interval"].is_number_integer())
        return "interval must be a whole number";
    return "";
}

Notifier::Notifier(vector<SinkConfig> sinks, string appId)
    : Notifier(std::move(sinks), std::move(appId), {}) {}

Notifier::Notifier(vector<SinkConfig> sinks, string appId, SinkTransport transport)
    : appId_(std::move(appId)), transport_(std::move(transport)) {
    for (auto& s : sinks) sinks_.push_back(SinkState{std::move(s)});
    worker_ = thread(&Notifier::worker, this);
}

Notifier::~Notifier() {
    {
        lock_guard<mutex> lock(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void Notifier::setApp(string app) {
    lock_guard<mutex> lock(mutex_);
    appId_ = std::move(app);
}

void Notifier::notify(const string& event, const string& msg) {
    notify(event, msg, "", "");
}

void Notifier::notify(const string& event, const string& msg,
                      const string& app, const string& group) {
    SinkEvent p{event, msg, getTimestampString("%Y-%m-%dT%H:%M:%S"), app, {}};
    lock_guard<mutex> lock(mutex_);
    for (auto& s : sinks_) {
        if (s.cfg.heartbeat || !wants(s, event)) continue;
        if (!app.empty() && !sinkCovers(s.cfg, app, group)) continue;
        if (pushBounded(s.queue, p, s.sending)) {
            logWarning("anchorbolt") << "sink '" << s.cfg.name << "' queue full ("
                                     << kQueueCap << "); collapsed into one summary, "
                                     << s.queue.back().notSent.total
                                     << " notifications not sent so far";
        }
    }
    cv_.notify_all();
}

void Notifier::healthyTick() {
    lock_guard<mutex> lock(mutex_);
    lastHealthy_ = chrono::steady_clock::now();
}

void Notifier::healthyTick(const string& app) {
    lock_guard<mutex> lock(mutex_);
    for (auto& s : sinks_) {
        if (s.cfg.heartbeat && s.cfg.scope.size() == 1 &&
            s.cfg.scope[0] == "app:" + app) {
            s.lastHealthyScoped = chrono::steady_clock::now();
        }
    }
}

bool Notifier::wants(const SinkState& s, const string& event) const {
    if (s.cfg.events.empty()) return true;
    for (auto& e : s.cfg.events) {
        if (e == event) return true;
    }
    return false;
}

// One delivery attempt. Done = delivered or permanently rejected (other 4xx);
// Full queues collapse into summary entries rendered here like normal events.
// The worker paces Done at one second; Retry / 429 wait before trying again.
SinkSendResult Notifier::send(SinkState& s, const SinkEvent& p, long timeoutSec) {
    string body = s.cfg.bodyTemplate;
    bool json = s.cfg.contentType.find("json") != string::npos;
    auto sub = [&](const char* key, const string& v) {
        replaceAll(body, key, json ? jsonEscape(v) : v);
    };
    string app = p.app;
    if (app.empty()) {
        lock_guard<mutex> lock(mutex_);
        app = appId_;
    }
    sub("{{app}}", app);
    sub("{{event}}", p.event);
    sub("{{msg}}", p.notSent.empty() ? p.msg : notSentText(p.notSent));
    sub("{{time}}", p.time);

    int status;
    string error;
    if (transport_) {
        status = transport_(s.cfg, body, timeoutSec);
        if (!status) error = "network error";
    } else {
        tcx::curl::HttpClient cli;
        cli.setBaseUrl(s.cfg.url);
        cli.setTimeout(timeoutSec);
        cli.setFollowRedirects(true);
        auto res = cli.request(s.cfg.method, "", body, s.cfg.contentType);
        status = res.statusCode;
        error = res.error;
    }

    SinkSendResult result = classifyStatus(status);
    const int rateLimitsBefore = s.rateLimits;
    s.rateLimits = countRateLimits(s.rateLimits, status);
    if (status >= 200 && status < 300) {
        if (s.failing) {
            s.failing = false;
            logNotice("anchorbolt") << "sink '" << s.cfg.name << "' reachable again";
        }
        if (rateLimitsBefore > 0) {
            logNotice("anchorbolt") << "sink '" << s.cfg.name << "' no longer rate-limited";
        }
    } else if (result == SinkSendResult::RateLimited) {
        if (rateLimitsBefore == 0) {
            logWarning("anchorbolt") << "sink '" << s.cfg.name
                                     << "' rate-limited (429); backing off from "
                                     << kRateLimitFirst.count() << " s up to "
                                     << kRateLimitMax.count() << " s";
        }
    } else if (result == SinkSendResult::Done) {
        // The service understood us and said no — retrying can't fix a bad
        // webhook URL or a malformed template. Drop THIS event, keep the sink.
        logError("anchorbolt") << "sink '" << s.cfg.name << "' rejected event ("
                               << status << "); dropped: "
                               << (p.notSent.empty() ? p.event :
                                   "summary of " + to_string(p.notSent.total) +
                                   " notifications (" + notSentParts(p.notSent) + ")");
    } else if (!s.failing) {
        s.failing = true;
        logWarning("anchorbolt") << "sink '" << s.cfg.name << "' unreachable ("
                                 << (status ? to_string(status) : error)
                                 << "); will retry";
    }
    return result;
}

SinkSendResult Notifier::attempt(SinkState& s) {
    SinkEvent p;
    {
        // Snapshot under the lock, send without it (HTTP can take seconds).
        lock_guard<mutex> lock(mutex_);
        if (stop_ || s.queue.empty()) return SinkSendResult::Done;
        p = s.queue.front();
        s.sending = true;
    }
    const auto started = chrono::steady_clock::now();
    SinkSendResult result = send(s, p);
    {
        lock_guard<mutex> lock(mutex_);
        s.sending = false;
        s.nextAttempt = started + retryAfter(result, s.rateLimits);
        if (result == SinkSendResult::Done) s.queue.pop_front();
        else mergeLeadingSummaries(s.queue);
    }
    return result;
}

// uptime-kuma push: GET <url>?status=up — the monitor alerts when these stop.
void Notifier::beat(SinkState& s) {
    {
        lock_guard<mutex> lock(mutex_);
        if (stop_) return;
        s.sending = true;
        s.lastBeat = chrono::steady_clock::now();
    }
    tcx::curl::HttpClient cli;
    cli.setBaseUrl(s.cfg.url);
    cli.setTimeout(5);
    cli.setFollowRedirects(true);
    string sep = s.cfg.url.find('?') == string::npos ? "?" : "&";
    auto res = cli.request(s.cfg.method, sep + "status=up&msg=ok", "", s.cfg.contentType);
    if (res.ok() && s.failing) {
        s.failing = false;
        logNotice("anchorbolt") << "sink '" << s.cfg.name << "' reachable again";
    } else if (!res.ok() && !s.failing) {
        s.failing = true;
        logWarning("anchorbolt") << "sink '" << s.cfg.name << "' unreachable; will retry";
    }
    lock_guard<mutex> lock(mutex_);
    s.sending = false;
}

void Notifier::worker() {
    while (!stop_) {
        for (auto& s : sinks_) {
            if (stop_) break;
            bool ready;
            {
                lock_guard<mutex> lock(mutex_);
                if (stop_) break;
                ready = !s.cfg.heartbeat && !s.queue.empty() &&
                        chrono::steady_clock::now() >= s.nextAttempt;
            }
            if (ready) attempt(s);
            auto now = chrono::steady_clock::now();
            // Heartbeat sinks: ping while the app is actually healthy.
            if (s.cfg.heartbeat && !stop_) {
                bool healthyNow;
                {
                    lock_guard<mutex> lock(mutex_);
                    if (stop_) break;
                    // Venue path feeds the global tick; serve's per-app kuma
                    // sinks feed the scoped one. Either being fresh counts.
                    healthyNow = (lastHealthy_.time_since_epoch().count() != 0 &&
                                  now - lastHealthy_ < chrono::seconds(30)) ||
                                 (s.lastHealthyScoped.time_since_epoch().count() != 0 &&
                                  now - s.lastHealthyScoped < chrono::seconds(30));
                }
                if (healthyNow && now - s.lastBeat >= chrono::seconds(s.cfg.intervalSec)) {
                    beat(s);
                }
            }
        }
        unique_lock<mutex> lock(mutex_);
        if (stop_) break;
        auto wake = chrono::steady_clock::now() + chrono::seconds(2);
        for (const auto& s : sinks_)
            if (!s.cfg.heartbeat && !s.queue.empty()) wake = min(wake, s.nextAttempt);
        cv_.wait_until(lock, wake);
    }
}

NotSent Notifier::flushAndStop() {
    const auto deadline = chrono::steady_clock::now() + kFinalDrainBudget;
    // Drain idle sinks immediately, alongside the worker's in-flight request.
    // Deferred sinks share this same deadline after that request finishes:
    // total time is max(kFinalDrainBudget, the request's remaining timeout).
    // notify() may still add events while the sinks drain.
    vector<NotSent> tallies(sinks_.size());
    vector<deque<SinkEvent>> queues(sinks_.size());
    vector<size_t> deferred;
    {
        lock_guard<mutex> lock(mutex_);
        stop_ = true;
        for (size_t i = 0; i < sinks_.size(); ++i) {
            if (sinks_[i].sending) deferred.push_back(i);
            else queues[i].swap(sinks_[i].queue);
        }
    }
    cv_.notify_all();
    vector<thread> drains;
    auto startDrain = [&](size_t i) {
        if (queues[i].empty()) return;
        drains.emplace_back([this, i, deadline, &queues, &tallies]() {
            auto& pending = queues[i];
            auto& s = sinks_[i];
            auto attemptOnce = [&](const SinkEvent& p) {
                const auto left = chrono::duration_cast<chrono::seconds>(
                    deadline - chrono::steady_clock::now()).count();
                if (left < 1 || send(s, p, static_cast<long>(min<chrono::seconds::rep>(5, left))) !=
                                    SinkSendResult::Done)
                    countNotSent(tallies[i], p);
            };
            // The newest entry is normally the venue's stop / giving-up event.
            attemptOnce(pending.back());
            pending.pop_back();
            for (const auto& p : pending) attemptOnce(p);
        });
    };
    for (size_t i = 0; i < sinks_.size(); ++i) startDrain(i);
    if (worker_.joinable()) worker_.join();
    {
        lock_guard<mutex> lock(mutex_);
        for (size_t i : deferred) queues[i].swap(sinks_[i].queue);
    }
    for (size_t i : deferred) startDrain(i);
    for (auto& drain : drains) drain.join();
    NotSent notSent;
    for (const auto& tally : tallies) notSent.merge(tally);
    {
        // Include arrivals during the drain, even on a sink initially empty.
        lock_guard<mutex> lock(mutex_);
        for (auto& s : sinks_) {
            for (const auto& p : s.queue) countNotSent(notSent, p);
            s.queue.clear();
        }
    }
    if (!notSent.empty())
        logWarning("anchorbolt") << "notifications not sent at stop: " << notSent.total
                                 << " (" << notSentParts(notSent) << ")";
    return notSent;
}

namespace sink {

int cmdSelftest(const vector<string>&) {
    int checks = 0, fails = 0;
    auto check = [&](bool ok, const string& what) {
        ++checks;
        if (!ok) {
            ++fails;
            cerr << "FAIL " << what << endl;
        }
    };
    for (int status : {200, 204, 299, 400, 404, 410, 499})
        check(classifyStatus(status) == SinkSendResult::Done, "status " + to_string(status) + " done");
    check(classifyStatus(429) == SinkSendResult::RateLimited, "status 429 rate-limited");
    for (int status : {0, 100, 199, 300, 302, 500, 503, 600})
        check(classifyStatus(status) == SinkSendResult::Retry, "status " + to_string(status) + " retry");

    check(retryAfter(SinkSendResult::Done) == kMinSendInterval, "done pacing");
    check(retryAfter(SinkSendResult::Retry) == kRetryDelay, "retry delay");
    check(rateLimitWait(1) == chrono::seconds(2) && rateLimitWait(2) == chrono::seconds(4) &&
          rateLimitWait(3) == chrono::seconds(8) && rateLimitWait(4) == chrono::seconds(16) &&
          rateLimitWait(5) == chrono::seconds(32), "429 waits 2, 4, 8, 16, 32 s");
    check(rateLimitWait(6) == kRateLimitMax && rateLimitWait(100) == kRateLimitMax,
          "429 wait capped at 60 s");
    check(retryAfter(SinkSendResult::RateLimited, 1) == kRateLimitFirst &&
          retryAfter(SinkSendResult::RateLimited, 7) == kRateLimitMax,
          "rate-limit delay");
    int n = 0;
    for (int status : {429, 429, 429}) n = countRateLimits(n, status);
    check(n == 3 && retryAfter(SinkSendResult::RateLimited, n) == chrono::seconds(8),
          "three consecutive 429s wait 8 s");
    n = countRateLimits(n, 503);
    check(n == 3, "a 5xx between 429s keeps the step");
    n = countRateLimits(n, 200);
    check(n == 0 && retryAfter(SinkSendResult::RateLimited, countRateLimits(n, 429)) == kRateLimitFirst,
          "a delivery resets the step to 2 s");

    NotSent t;
    check(t.empty(), "new tally is empty");
    t.add("alert");
    check(!t.empty() && t.total == 1 && t.perEvent == map<string, int>{{"alert", 1}},
          "one notification counted");
    check(notSentText(t) == "1 notification was not sent (this sink's queue was full): "
                            "1 alert; see the event list", "singular wording");
    t.add("alert", 2);
    NotSent more;
    more.add("restart", 2);
    more.add("other", 4);
    t.merge(more);
    check(t.total == 9 && t.perEvent == map<string, int>{{"alert", 3}, {"restart", 2}, {"other", 4}},
          "add and merge keep exact totals");
    check(notSentText(t) == "9 notifications were not sent (this sink's queue was full): "
                            "3 alert, 2 restart, 4 other; see the event list",
          "plural wording, map order, other last");
    t.merge(NotSent{});
    check(t.total == 9, "merge empty tally");

    t = {};
    for (size_t i = 0; i < kMaxSummaryTypes + 1; ++i) t.add("type" + to_string(i));
    bool kept = true;
    for (size_t i = 0; i < kMaxSummaryTypes; ++i)
        kept = kept && t.perEvent.count("type" + to_string(i)) == 1;
    check(kept && t.total == int(kMaxSummaryTypes + 1) &&
          t.perEvent.size() == kMaxSummaryTypes + 1 && t.perEvent.at("other") == 1 &&
          !t.perEvent.count("type" + to_string(kMaxSummaryTypes)),
          "eight distinct types retained, ninth goes to other");
    t.add("type0", 2);
    check(t.perEvent.at("type0") == 3 && t.perEvent.at("other") == 1,
          "existing type still counted separately at the limit");
    more = {};
    for (size_t i = kMaxSummaryTypes / 2; i < 2 * kMaxSummaryTypes; ++i)
        more.add("type" + to_string(i), 2);
    const int combined = t.total + more.total;
    t.merge(more);
    int sum = 0;
    for (const auto& [ev, n] : t.perEvent) sum += n;
    check(t.perEvent.size() == kMaxSummaryTypes + 1 && t.total == combined && sum == combined &&
          t.perEvent.at("type0") == 3 && t.perEvent.at("type4") == 3,
          "merging overlapping tallies bounds types and preserves every count");
    t = {};
    t.add("other");
    for (size_t i = 0; i < kMaxSummaryTypes; ++i) t.add("type" + to_string(i));
    check(t.perEvent.size() == kMaxSummaryTypes + 1 && t.perEvent.at("other") == 1,
          "other does not consume a named type slot");

    const int cap = static_cast<int>(kQueueCap);
    const string first = "2026-12-24T09:01:02", now = "2026-12-24T11:05:06";
    deque<SinkEvent> q;
    for (size_t i = 0; i < kQueueCap; ++i)
        check(!pushBounded(q, {"alert", to_string(i), first, "burst", {}}, false),
              "no collapse before capacity " + to_string(i));
    bool ordered = q.size() == kQueueCap;
    for (size_t i = 0; i < q.size(); ++i)
        ordered = ordered && q[i].msg == to_string(i) && q[i].notSent.empty();
    check(ordered, "queue at capacity preserves order");
    check(pushBounded(q, {"down", "overflow", now, "burst", {}}, false), "first collapse");
    check(q.size() == 1 && q.front().notSent.total == cap + 1 &&
          q.front().notSent.perEvent == map<string, int>{{"alert", cap}, {"down", 1}},
          "first summary counts the whole queue and overflowing event");
    check(q.front().event == "down" && q.front().app == "burst" && q.front().msg.empty() &&
          q.front().time == now, "summary severity, common app, empty message and overflow time");
    for (int i = 0; i < 9; ++i)
        check(!pushBounded(q, {"restart", to_string(i), first, "burst", {}}, false),
              "later events queue behind summary " + to_string(i));
    check(q.size() == 10 && !q.front().notSent.empty(), "summary plus nine events");
    ordered = true;
    for (size_t i = 1; i < q.size(); ++i) ordered = ordered && q[i].msg == to_string(i - 1);
    check(ordered, "later events retain order behind summary");
    for (size_t i = 10; i < kQueueCap; ++i)
        check(!pushBounded(q, {"alert", "fill", first, "burst", {}}, false),
              "refill to capacity " + to_string(i));
    check(pushBounded(q, {"down", "overflow again", now, "burst", {}}, false), "second collapse");
    check(q.size() == 1 && q.front().notSent.total == 2 * cap + 1 &&
          q.front().notSent.perEvent == map<string, int>{{"alert", 2 * cap - 10},
                                                       {"down", 2}, {"restart", 9}},
          "second collapse merges old summary and all new events exactly");
    check(!pushBounded(q, {"up", "later", now, "burst", {}}, false) && q.size() == 2 &&
          q.back().msg == "later" && q.back().notSent.empty(), "later event follows second summary");
    mergeLeadingSummaries(q);
    check(q.size() == 2 && q.front().notSent.total == 2 * cap + 1,
          "summary followed by normal event is not merged");

    q.clear();
    for (size_t i = 0; i < kQueueCap; ++i)
        pushBounded(q, {"alert", to_string(i), first, "burst", {}}, false);
    const SinkEvent head = q.front();
    check(pushBounded(q, {"down", "new", now, "another", {}}, true), "collapse keeps in-flight head");
    check(q.size() == 2 && q.front().event == head.event && q.front().msg == head.msg &&
          q.front().time == head.time && q.front().app == head.app && q.front().notSent.empty() &&
          q[1].notSent.total == cap && q[1].app.empty() && q[1].notSent.mixedApps &&
          q[1].notSent.perEvent == map<string, int>{{"alert", cap - 1}, {"down", 1}},
          "in-flight normal head unchanged and excluded from summary");
    mergeLeadingSummaries(q);
    check(q.size() == 2 && q.front().notSent.empty(), "normal head is not merged into summary");

    q.clear();
    for (size_t i = 0; i <= kQueueCap; ++i)
        pushBounded(q, {"alert", to_string(i), first, "burst", {}}, false);
    for (size_t i = 1; i < kQueueCap; ++i)
        pushBounded(q, {"restart", to_string(i), first, "burst", {}}, true);
    check(pushBounded(q, {"down", "new", now, "another", {}}, true), "collapse behind in-flight summary");
    check(q.size() == 2 && q[0].notSent.total == cap + 1 && q[1].notSent.total == cap &&
          q[0].event == "alert" && q[0].time == first && q[1].event == "down" && q[1].time == now,
          "in-flight summary and newer summary retain separate counts");
    mergeLeadingSummaries(q);
    check(q.size() == 1 && q.front().notSent.total == 2 * cap + 1 && q.front().event == "down" &&
          q.front().app.empty() && q.front().notSent.mixedApps &&
          q.front().notSent.perEvent == map<string, int>{{"alert", cap + 1},
                                                       {"restart", cap - 1}, {"down", 1}},
          "failed summary merges newer summary and updates severity without losing counts");
    mergeLeadingSummaries(q);
    check(q.size() == 1 && q.front().notSent.total == 2 * cap + 1, "single summary merge is a no-op");
    q.clear();
    mergeLeadingSummaries(q);
    check(q.empty(), "empty queue merge is a no-op");
    check(eventRank("down") < eventRank("alert") && eventRank("stop") < eventRank("unknown"),
          "shared event severity order");

    t = {};
    t.add("alert", 2, "app-a");
    t.add("stop", 1, "app-a");
    check(t.app == "app-a" && !t.mixedApps, "one app retained in tally");
    t.add("alert", 1, "app-b");
    check(t.app.empty() && t.mixedApps, "two apps use notifier app");
    NotSent a, b;
    a.add("alert", 2, "app-a");
    b.add("stop", 3, "app-b");
    q = {{"alert", "", now, a.app, a}, {"stop", "", now, b.app, b}};
    mergeLeadingSummaries(q);
    check(q.size() == 1 && q[0].app.empty() && q[0].notSent.mixedApps &&
          q[0].notSent.total == 5, "different one-app summaries merge into mixed app");
    a = {};
    a.merge(q[0].notSent);
    a.add("up", 1, "app-a");
    check(a.app.empty() && a.mixedApps, "merging mixed summary preserves mixed state");
    t = {};
    t.add("zeta", 2);
    t.add("alpha");
    check(summaryEvent(t) == "zeta", "equal rank chooses larger count");
    t.add("alpha");
    check(summaryEvent(t) == "alpha", "equal rank and count choose alphabetically");
    t.add("other", 10);
    check(summaryEvent(t) == "alpha", "other loses to named unknown type regardless of count");

    // These exercise the actual worker / attempt / drain paths without sockets.
    using Clock = chrono::steady_clock;
    struct Call {
        string body, sink;
        Clock::time_point time;
        long timeout;
    };
    struct RecordingTransport {
        mutex lock;
        condition_variable cv;
        vector<Call> calls;
        vector<int> answers;
        int fallback = 200;
        bool holdFirst = false, released = false, hang = false;

        int send(const SinkConfig& cfg, const string& body, long timeout) {
            unique_lock<mutex> guard(lock);
            size_t i = calls.size();
            calls.push_back({body, cfg.name, Clock::now(), timeout});
            cv.notify_all();
            if (holdFirst && i == 0) cv.wait(guard, [&] { return released; });
            int status = i < answers.size() ? answers[i] : fallback;
            guard.unlock();
            if (hang) this_thread::sleep_for(chrono::seconds(min(timeout, 10L)));
            return status;
        }
        bool waitFor(size_t count, chrono::milliseconds timeout) {
            unique_lock<mutex> guard(lock);
            return cv.wait_for(guard, timeout, [&] { return calls.size() >= count; });
        }
        void release() {
            lock_guard<mutex> guard(lock);
            released = true;
            cv.notify_all();
        }
        vector<Call> snapshot() {
            lock_guard<mutex> guard(lock);
            return calls;
        }
        SinkTransport transport() {
            return [this](const SinkConfig& cfg, const string& body, long timeout) {
                return send(cfg, body, timeout);
            };
        }
    };
    SinkConfig cfg;
    cfg.name = "selftest";
    cfg.bodyTemplate = "{{event}}|{{msg}}|{{app}}";
    cfg.contentType = "text/plain";
    const auto slack = chrono::milliseconds(20);
    {
        RecordingTransport rec;
        Notifier notifier({cfg}, "fleet", rec.transport());
        auto started = Clock::now();
        notifier.notify("alert", "e1");
        notifier.notify("alert", "e2");
        notifier.notify("alert", "e3");
        check(rec.waitFor(1, chrono::milliseconds(500)), "idle worker sends within 500 ms");
        check(rec.waitFor(3, chrono::milliseconds(3000)), "worker sends three paced entries");
        auto calls = rec.snapshot();
        check(calls.size() == 3 && calls[0].time - started <= chrono::milliseconds(500) &&
              calls[0].body == "alert|e1|fleet" && calls[1].body == "alert|e2|fleet" &&
              calls[2].body == "alert|e3|fleet", "idle latency and worker FIFO bodies");
        check(calls.size() == 3 && calls[1].time - calls[0].time >= kMinSendInterval - slack &&
              calls[2].time - calls[1].time >= kMinSendInterval - slack,
              "real worker pacing with at most 20 ms slack");
        check(notifier.flushAndStop().empty(), "delivered worker entries leave no drain tally");
    }
    {
        RecordingTransport rec;
        rec.answers = {429, 429, 200, 200};
        Notifier notifier({cfg}, "fleet", rec.transport());
        notifier.notify("alert", "e1");
        notifier.notify("alert", "e2");
        check(rec.waitFor(4, chrono::milliseconds(8500)), "429 worker retries finish");
        auto calls = rec.snapshot();
        check(calls.size() == 4 && calls[0].body == "alert|e1|fleet" &&
              calls[1].body == calls[0].body && calls[2].body == calls[0].body &&
              calls[3].body == "alert|e2|fleet", "429 keeps head until delivery");
        check(calls.size() == 4 && calls[1].time - calls[0].time >= rateLimitWait(1) - slack &&
              calls[2].time - calls[1].time >= rateLimitWait(2) - slack &&
              calls[3].time - calls[2].time >= kMinSendInterval - slack,
              "real worker waits 2 s then 4 s for 429");
        check(notifier.flushAndStop().empty(), "429 retries eventually deliver both entries");
    }
    {
        RecordingTransport rec;
        rec.holdFirst = true;
        rec.fallback = 429;
        Notifier notifier({cfg}, "fleet", rec.transport());
        notifier.notify("alert", "e1", "app-a", "");
        check(rec.waitFor(1, chrono::milliseconds(500)), "hold first worker call for drain ordering");
        notifier.notify("alert", "e2", "app-a", "");
        notifier.notify("alert", "e3", "app-a", "");
        notifier.notify("stop", "stop", "app-a", "");
        thread release([&] {
            this_thread::sleep_for(chrono::milliseconds(200));
            rec.release();
        });
        auto missed = notifier.flushAndStop();
        release.join();
        auto calls = rec.snapshot();
        check(calls.size() == 5 && calls[1].body == "stop|stop|app-a" &&
              calls[2].body == "alert|e1|app-a" && calls[3].body == "alert|e2|app-a" &&
              calls[4].body == "alert|e3|app-a", "drain sends newest first then oldest to newest despite 429");
        check(missed.total == 4 && missed.perEvent == map<string, int>{{"alert", 3}, {"stop", 1}} &&
              missed.app == "app-a", "drain counts each failed entry once");
        check(notifier.flushAndStop().empty(), "drain consumes failed entries");
    }
    {
        RecordingTransport rec;
        rec.fallback = 429;
        auto slow = cfg, limited = cfg;
        slow.name = "selftest-slow";
        slow.url = "https://selftest.invalid/slow";
        slow.events = {"down"};
        limited.name = "selftest-limited";
        limited.url = "https://selftest.invalid/limited";
        limited.events = {"alert", "stop"};
        int slowCalls = 0;
        Clock::time_point slowFinished;
        Notifier notifier({slow, limited}, "fleet",
            [&](const SinkConfig& target, const string& body, long timeout) {
                int status = rec.send(target, body, timeout);
                if (target.url == slow.url) {
                    if (++slowCalls == 1) {
                        this_thread::sleep_for(chrono::milliseconds(2500));
                        slowFinished = Clock::now();
                    }
                    return 0;
                }
                return status;
            });
        notifier.notify("down", "worker");
        check(rec.waitFor(1, chrono::milliseconds(500)), "sink A worker request starts");
        this_thread::sleep_for(chrono::milliseconds(100));
        // The serial worker is blocked in A, so all three entries stay in B.
        notifier.notify("alert", "e1");
        notifier.notify("alert", "e2");
        notifier.notify("stop", "stop");
        auto started = Clock::now();
        auto missed = notifier.flushAndStop();
        check(Clock::now() - started <= kFinalDrainBudget + chrono::milliseconds(500),
              "in-flight worker request and idle sink drain share the entry deadline");
        auto calls = rec.snapshot();
        check(calls.size() == 4 && calls[0].sink == slow.name &&
              calls[0].body == "down|worker|fleet" && calls[0].timeout == 5 &&
              calls[1].sink == limited.name && calls[1].body == "stop|stop|fleet" &&
              calls[1].time >= started && calls[1].time - started <= chrono::milliseconds(300) &&
              calls[1].time < slowFinished,
              "sink B drains its stop within 300 ms while sink A is still in flight");
        check(calls.size() == 4 && calls[2].sink == limited.name &&
              calls[2].body == "alert|e1|fleet" && calls[3].sink == limited.name &&
              calls[3].body == "alert|e2|fleet",
              "sink B drains its older entries once each despite 429");
        check(slowCalls == 1, "deferred sink A starts no request with less than one second left");
        check(missed.total == 4 && missed.perEvent ==
              map<string, int>{{"alert", 2}, {"down", 1}, {"stop", 1}},
              "overlapping drain counts B's three failures and A's undelivered head");
    }
    {
        RecordingTransport rec;
        rec.hang = true;
        rec.fallback = 0;
        auto second = cfg;
        second.name = "selftest-second";
        Notifier notifier({cfg, second}, "fleet", rec.transport());
        // Stop the idle worker first so this measures the shared drain budget,
        // independent of an in-flight worker request's normal 5 s timeout.
        notifier.flushAndStop();
        for (int i = 0; i < 5; ++i) notifier.notify("alert", to_string(i));
        auto started = Clock::now();
        NotSent missed;
        thread drain([&] { missed = notifier.flushAndStop(); });
        bool bothStarted = rec.waitFor(2, chrono::milliseconds(500));
        // Concurrent arrivals must be counted, including their summary tally.
        for (int i = 0; i <= cap; ++i) notifier.notify("stop", "late", "late-app", "");
        drain.join();
        check(Clock::now() - started <= kFinalDrainBudget + chrono::milliseconds(500),
              "all sinks share one final drain budget");
        auto calls = rec.snapshot();
        check(bothStarted && calls.size() == 2 && calls[0].sink != calls[1].sink &&
              calls[0].timeout >= 1 && calls[0].timeout <= 3 &&
              calls[1].timeout >= 1 && calls[1].timeout <= 3,
              "hanging sinks drain in parallel with whole seconds remaining");
        check(missed.total == 2 * (5 + cap + 1) &&
              missed.perEvent == map<string, int>{{"alert", 10}, {"stop", 2 * (cap + 1)}},
              "budget counts failures, skipped entries and summaries arriving during drain");
    }
    {
        RecordingTransport rec;
        rec.answers = {503, 400, 200, 500, 0};
        Notifier notifier({cfg}, "fleet", rec.transport());
        notifier.flushAndStop();
        for (int i = 0; i <= cap; ++i) notifier.notify("alert", "overflow", "app-a", "");
        notifier.notify("up", "delivered");
        notifier.notify("restart", "server error");
        notifier.notify("down", "network error");
        notifier.notify("stop", "newest");
        auto missed = notifier.flushAndStop();
        auto calls = rec.snapshot();
        check(calls.size() == 5 && calls[1].body ==
              "alert|" + to_string(cap + 1) + " notifications were not sent (this sink's queue was full): " +
              to_string(cap + 1) + " alert; see the event list|app-a",
              "real summary rendering preserves common app and rejected summary details");
        check(missed.total == 3 && missed.perEvent ==
              map<string, int>{{"stop", 1}, {"restart", 1}, {"down", 1}},
              "drain proceeds after 5xx, rejection and network errors; Done entries excluded");
    }
    {
        RecordingTransport rec;
        rec.fallback = 429;
        Notifier notifier({cfg}, "fleet", rec.transport());
        notifier.flushAndStop();
        for (int i = 0; i < cap; ++i) notifier.notify("alert", "overflow", "app-a", "");
        notifier.notify("down", "overflow", "app-b", "");
        auto missed = notifier.flushAndStop();
        auto calls = rec.snapshot();
        check(calls.size() == 1 && calls[0].body ==
              "down|" + to_string(cap + 1) + " notifications were not sent (this sink's queue was full): " +
              to_string(cap) + " alert, 1 down; see the event list|fleet",
              "mixed-app summary renders notifier app through real send");
        check(missed.total == cap + 1 && missed.perEvent ==
              map<string, int>{{"alert", cap}, {"down", 1}} && missed.mixedApps && missed.app.empty(),
              "failed summary drain merges its full tally and app state");
    }

    if (fails) {
        cerr << "sink-selftest: " << fails << " of " << checks << " checks failed" << endl;
        return 1;
    }
    cout << "sink-selftest: all " << checks << " checks passed" << endl;
    return 0;
}

} // namespace sink
