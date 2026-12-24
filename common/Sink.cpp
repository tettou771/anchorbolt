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
    for (const auto& [ev, n] : t.perEvent)
        if (worst.empty() || eventRank(ev) < eventRank(worst)) worst = ev;
    return worst;
}

string notSentText(const NotSent& t) {
    string parts;
    auto part = [&](const string& ev, int n) {
        parts += (parts.empty() ? "" : ", ") + to_string(n) + " " + ev;
    };
    for (const auto& [ev, n] : t.perEvent)
        if (ev != "other") part(ev, n);
    auto other = t.perEvent.find("other");
    if (other != t.perEvent.end()) part(other->first, other->second);
    return to_string(t.total) + (t.total == 1 ? " notification was" : " notifications were") +
           " not sent (this sink's queue was full): " + parts + "; see the event list";
}

bool pushBounded(deque<SinkEvent>& q, SinkEvent e, bool keepHead) {
    if (q.size() < kQueueCap) {
        q.push_back(std::move(e));
        return false;
    }
    NotSent tally;
    auto fold = [&](const SinkEvent& p) {
        if (p.notSent.empty()) tally.add(p.event);
        else tally.merge(p.notSent);
    };
    auto first = q.begin() + (keepHead ? 1 : 0);
    for (auto it = first; it != q.end(); ++it) fold(*it);
    fold(e);
    q.erase(first, q.end());
    q.push_back({summaryEvent(tally), "", e.time, "", std::move(tally)});
    return true;
}

void mergeLeadingSummaries(deque<SinkEvent>& q) {
    if (q.size() < 2 || q[0].notSent.empty() || q[1].notSent.empty()) return;
    q[0].notSent.merge(q[1].notSent);
    q[0].event = summaryEvent(q[0].notSent);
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

void NotSent::add(const string& event, int n) {
    total += n;
    const size_t types = perEvent.size() - perEvent.count("other");
    if (event == "other" || perEvent.count(event) || types < kMaxSummaryTypes)
        perEvent[event] += n;
    else
        perEvent["other"] += n;
}

void NotSent::merge(const NotSent& other) {
    for (const auto& [ev, n] : other.perEvent) add(ev, n);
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

vector<SinkConfig> parseSinks(const Json& arr, const fs::path& configDir) {
    vector<SinkConfig> out;
    if (!arr.is_array()) return out;
    for (auto& j : arr) {
        if (!j.is_object()) continue;
        SinkConfig c;
        string preset = jsafe::str(j, "preset");

        // The webhook URL is effectively a secret (anyone holding it can post
        // to the channel) — same escape hatches as the agent token: inline
        // url, urlEnv (env var name), or urlFile (path next to the config).
        c.url = jsafe::str(j, "url");
        if (c.url.empty() && !jsafe::str(j, "urlEnv").empty()) {
            if (const char* v = getenv(jsafe::str(j, "urlEnv").c_str())) c.url = v;
        }
        if (c.url.empty() && !jsafe::str(j, "urlFile").empty()) {
            // The file must live inside the config dir (no absolute paths, no
            // ".." escapes).
            if (auto f = insideDir(configDir, jsafe::str(j, "urlFile"))) {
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
        c.method      = jsafe::str(j, "method", c.method);
        c.contentType = jsafe::str(j, "contentType", c.contentType);
        c.bodyTemplate = jsafe::str(j, "body", c.bodyTemplate);
        c.intervalSec = (int)jsafe::i64(j, "interval", c.intervalSec);
        if (j.contains("events") && j["events"].is_array()) {
            for (auto& e : j["events"]) if (e.is_string()) c.events.push_back(e.get<string>());
        }
        if (j.contains("scope") && j["scope"].is_array()) {
            for (auto& s : j["scope"]) if (s.is_string()) c.scope.push_back(s.get<string>());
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

Notifier::Notifier(vector<SinkConfig> sinks, string appId) : appId_(std::move(appId)) {
    for (auto& s : sinks) sinks_.push_back(SinkState{std::move(s)});
    worker_ = thread(&Notifier::worker, this);
}

Notifier::~Notifier() {
    stop_ = true;
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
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
SinkSendResult Notifier::send(SinkState& s, const SinkEvent& p) {
    string body = s.cfg.bodyTemplate;
    bool json = s.cfg.contentType.find("json") != string::npos;
    auto sub = [&](const char* key, const string& v) {
        replaceAll(body, key, json ? jsonEscape(v) : v);
    };
    sub("{{app}}", p.app.empty() ? appId_ : p.app);
    sub("{{event}}", p.event);
    sub("{{msg}}", p.notSent.empty() ? p.msg : notSentText(p.notSent));
    sub("{{time}}", p.time);

    tcx::curl::HttpClient cli;
    cli.setBaseUrl(s.cfg.url);
    cli.setTimeout(5);
    cli.setFollowRedirects(true);
    auto res = cli.request(s.cfg.method, "", body, s.cfg.contentType);

    SinkSendResult result = classifyStatus(res.statusCode);
    const int rateLimitsBefore = s.rateLimits;
    s.rateLimits = countRateLimits(s.rateLimits, res.statusCode);
    if (res.statusCode >= 200 && res.statusCode < 300) {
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
                               << res.statusCode << "); dropped: " << p.event;
    } else if (!s.failing) {
        s.failing = true;
        logWarning("anchorbolt") << "sink '" << s.cfg.name << "' unreachable ("
                                 << (res.statusCode ? to_string(res.statusCode) : res.error)
                                 << "); will retry";
    }
    return result;
}

SinkSendResult Notifier::attempt(SinkState& s) {
    SinkEvent p;
    {
        // Snapshot under the lock, send without it (HTTP can take seconds).
        lock_guard<mutex> lock(mutex_);
        if (s.queue.empty()) return SinkSendResult::Done;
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
}

void Notifier::worker() {
    while (!stop_) {
        for (auto& s : sinks_) {
            if (stop_) break;
            bool ready;
            {
                lock_guard<mutex> lock(mutex_);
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
                    // Venue path feeds the global tick; serve's per-app kuma
                    // sinks feed the scoped one. Either being fresh counts.
                    healthyNow = (lastHealthy_.time_since_epoch().count() != 0 &&
                                  now - lastHealthy_ < chrono::seconds(30)) ||
                                 (s.lastHealthyScoped.time_since_epoch().count() != 0 &&
                                  now - s.lastHealthyScoped < chrono::seconds(30));
                }
                if (healthyNow && now - s.lastBeat >= chrono::seconds(s.cfg.intervalSec)) {
                    s.lastBeat = now;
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

void Notifier::flushAndStop() {
    // Stop the worker FIRST (otherwise it could race this flush into a double
    // delivery), then drain synchronously. notify() may still add events.
    // A dead sink costs at most one 5s timeout here.
    stop_ = true;
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    for (auto& s : sinks_) {
        while (true) {
            {
                lock_guard<mutex> lock(mutex_);
                if (s.queue.empty()) break;
            }
            if (attempt(s) != SinkSendResult::Done) break;
        }
    }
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
    check(q.front().event == "down" && q.front().app.empty() && q.front().msg.empty() &&
          q.front().time == now, "summary severity, notifier app, empty message and overflow time");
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
          q[1].notSent.total == cap &&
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
    auto delivered = q;
    delivered.pop_front();
    check(delivered.size() == 1 && delivered.front().notSent.total == cap,
          "successful summary leaves only newer counts");
    mergeLeadingSummaries(q);
    check(q.size() == 1 && q.front().notSent.total == 2 * cap + 1 && q.front().event == "down" &&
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

    if (fails) {
        cerr << "sink-selftest: " << fails << " of " << checks << " checks failed" << endl;
        return 1;
    }
    cout << "sink-selftest: all " << checks << " checks passed" << endl;
    return 0;
}

} // namespace sink
