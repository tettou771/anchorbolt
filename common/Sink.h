// =============================================================================
// Outbound notification sinks — ONE templated HTTP POST engine; presets
// (slack / discord / ntfy / uptime-kuma) just prefill the template. No
// per-service adapters, ever. Delivery is at-least-once with per-sink queues:
// a venue-network outage holds events until it heals (in-memory; events are
// rare, unlike logs). 429 waits and retries; other 4xx drop the event so a
// bad webhook URL cannot retry forever. Each sink sends at most one queued
// event per second; a full queue collapses into one summary, with later
// events queued behind it. The in-flight head is preserved during collapse.
// =============================================================================
#pragma once

#include <TrussC.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct SinkConfig {
    std::string name;                              // preset or host, for log lines
    std::string url;                               // resolved from url|urlEnv|urlFile
    std::string method = "POST";
    std::string contentType = "application/json";
    std::string bodyTemplate;                      // {{app}} {{event}} {{msg}} {{time}}
    std::vector<std::string> events;               // empty = all events
    std::vector<std::string> scope;                // serve-side: group names / "app:<id>";
                                                   // empty (or "all"/"*") = every app.
                                                   // Venue-side sinks ignore this.
    bool heartbeat = false;                        // uptime-kuma: ping while healthy
    int  intervalSec = 60;                         // heartbeat cadence
};

// Config fields shared by the venue validator and the sink reader.
enum class ConfigType { Any, Boolean, Number, Integer, String, Strings, Object, Array };
enum class SinkField { Preset, Url, UrlEnv, UrlFile, Method, ContentType, Body, Interval, Events, Scope };
struct SinkFieldInfo {
    SinkField field;
    const char* name;
    ConfigType type;
};
const std::vector<SinkFieldInfo>& sinkFields();
const char* sinkFieldName(SinkField field);

// Does this sink's scope cover (app, group)? Same semantics as operator scope:
// empty = all, "all"/"*" = all, "app:<id>" targets one app, anything else is
// a group name.
bool sinkCovers(const SinkConfig& cfg, const std::string& app,
                const std::string& group);

// Check one sink entry that arrives through the HTTP API (stricter than what
// parseSinks accepts from a config file): http(s) URL only, method GET/POST,
// a fixed set of content types, no line breaks in header-bound fields, no
// urlFile/urlEnv. Entries identical to one in `existing` (the saved list) are
// passed through unchanged. Returns "" when fine, else a short reason.
std::string validateApiSink(const tc::Json& entry, const tc::Json* existing = nullptr);

// Parse the config's "sinks" array. urlFile is a relative path that must stay
// inside configDir (same git-leak escape hatch as tokenFile); only http(s)
// URLs are accepted; invalid entries are logged and skipped, never fatal.
std::vector<SinkConfig> parseSinks(const tc::Json& arr,
                                   const std::filesystem::path& configDir);

struct NotSent {
    int total = 0;
    std::map<std::string, int> perEvent;
    std::string app;
    bool mixedApps = false;

    void add(const std::string& event, int n = 1, const std::string& appId = "");
    void merge(const NotSent& other);
    bool empty() const { return total == 0; }
};

struct SinkEvent {
    std::string event, msg, time;
    std::string app;        // per-event app (serve); empty = the fixed appId_
    NotSent notSent;       // non-empty marks a queue-overflow summary
};

enum class SinkSendResult { Done, Retry, RateLimited };

// Status code, or 0 for a network error. May be called concurrently at stop.
using SinkTransport = std::function<int(const SinkConfig&, const std::string&, long timeoutSec)>;

// Most serious first; picks the event type a summary goes out as.
int eventRank(const std::string& ev);

namespace sink {
int cmdSelftest(const std::vector<std::string>& args);
}

class Notifier {
public:
    Notifier(std::vector<SinkConfig> sinks, std::string appId);
    Notifier(std::vector<SinkConfig> sinks, std::string appId, SinkTransport transport);
    ~Notifier();
    void setApp(std::string app);

    // Queue an event for every subscribed sink. Thread-safe, returns fast —
    // delivery happens on the worker thread, never on the supervision loop.
    void notify(const std::string& event, const std::string& msg);

    // Serve-side variant: the app varies per event, and each sink's `scope`
    // filters which apps it hears about. {{app}} renders as `app`.
    void notify(const std::string& event, const std::string& msg,
                const std::string& app, const std::string& group);

    // Called on each healthy poll; feeds heartbeat-mode sinks (uptime-kuma
    // alerts on the ABSENCE of pushes, so only health produces one).
    void healthyTick();

    // Serve-side variant: a fresh heartbeat from `app` feeds heartbeat sinks
    // whose scope is exactly that app ("app:<id>") — parity with a venue-side sink.
    // Broader kuma scopes are rejected at load time (ambiguous semantics).
    void healthyTick(const std::string& app);

    // Drain idle sinks immediately, newest first, within a shared 3 s budget
    // from entry. Busy sinks wait for the worker's request (up to 5 s) and use
    // any budget left: total bound is max(3 s, that request's remaining time).
    // Return undelivered counts (including overflow summaries).
    NotSent flushAndStop();

private:
    struct SinkState {
        SinkConfig cfg;
        std::deque<SinkEvent> queue;
        bool sending = false;       // worker is sending the queue head or a heartbeat
        std::chrono::steady_clock::time_point nextAttempt{};
        std::chrono::steady_clock::time_point lastBeat{};
        std::chrono::steady_clock::time_point lastHealthyScoped{};  // per-app kuma (serve)
        bool failing = false;   // one-shot reachability logging
        int rateLimits = 0;     // consecutive 429s; 0 after a delivery
    };

    void worker();
    bool wants(const SinkState& s, const std::string& event) const;
    SinkSendResult attempt(SinkState& s);
    // Render normal events or full-queue summaries through the same template.
    // Worker sends at most once per second; 429 waits, other 4xx drop.
    SinkSendResult send(SinkState& s, const SinkEvent& p, long timeoutSec = 5);
    void beat(SinkState& s);

    std::string appId_;
    SinkTransport transport_;
    std::vector<SinkState> sinks_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<bool> stop_{false};
    std::chrono::steady_clock::time_point lastHealthy_{};
    std::thread worker_;
};

// Set by cmdStart while sinks are armed; the (detached) update job uses it to
// report update outcomes. shared_ptr so a late thread can't dangle.
extern std::shared_ptr<Notifier> g_notifier;
