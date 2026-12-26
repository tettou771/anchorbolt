#pragma once

#include <chrono>
#include <functional>
#include <mutex>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <impl/httplib.h>

namespace httpauth {

// Duplicate names count as no cookie, even when their values agree.
std::string cookieValue(const std::vector<std::string>& headerLines, const std::string& name,
                        bool* duplicated = nullptr);
std::string cookieValue(const httplib::Request& req, const std::string& name,
                        bool* duplicated = nullptr);

struct CookieNames {
    std::string session, share;
    bool secure = false;  // HTTPS public URL: __Host- names and Secure required.
};
CookieNames cookieNamesFor(const std::string& publicUrl);
bool cookieSecure(const CookieNames& names, bool publicUrlSet, bool requestSaysHttps);
std::string cookieAttributes(const CookieNames& names, bool publicUrlSet, bool requestSaysHttps);

enum class Caller {
    Public,     // Pages, assets and discovery; no credential or state change.
    PreAuth,    // Does work or parses input before checking a credential.
    Dashboard,  // Dashboard cookie (or open mode), checked before doing work.
    Venue,      // Venue token in the Authorization header.
    Mcp,        // OAuth/operator Authorization token or dashboard cookie.
};
struct Route {
    const char* method;
    const char* pattern;   // The exact httplib pattern, including regex syntax.
    Caller caller;
    int minRole;          // Dashboard: viewer=1, operator=2, admin=3; otherwise 0.
    bool sessionOnly;     // Dashboard: requires an os- session, not an operator token.
    const char* note;
    size_t maxBody;        // Bytes; zero means this endpoint takes no body (a POST ignores a chunked one).
    int bodySec;           // Content-Length read seconds (+ per-read timeout); zero means untimed.
};
const std::vector<Route>& routeTable();
const char* callerName(Caller caller);
const Route* findRoute(const std::string& method, const std::string& pattern);

// Returns the pending count when a status may log, zero while throttled.
class BodyRefusalThrottle {
public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;
    explicit BodyRefusalThrottle(Clock now = [] { return std::chrono::steady_clock::now(); });
    size_t record(int status);
private:
    struct Window {
        bool logged = false;
        size_t count = 0;
        std::chrono::steady_clock::time_point last{};
    };
    Clock now_;
    std::mutex mutex_;
    std::map<int, Window> windows_;
};
void logBodyRefusal(const httplib::Request& req, const httplib::Response& res);

using Gate = std::function<bool(const httplib::Request&, httplib::Response&)>;
using Refusal = std::function<void(const httplib::Request&, httplib::Response&, int, const std::string&)>;
enum class HandlerKind { Get, WrappedPost, ContentReaderPost };
struct Registration {
    std::string first, second;  // Method and pattern, like the original route list.
    HandlerKind kind;
    bool hasGate = false;
};

class RouteRecorder {
public:
    explicit RouteRecorder(httplib::Server& svr);
    httplib::Server& Get(const std::string& pattern, httplib::Server::Handler h);
    httplib::Server& Post(const std::string& pattern, httplib::Server::Handler h);
    httplib::Server& Post(const std::string& pattern, httplib::Server::HandlerWithContentReader h);
    void setRefusal(Refusal refusal);
    void gate(const std::string& method, const std::string& pattern, Gate check);
    const std::map<std::pair<std::string, std::string>, Gate>& gates() const;
    const std::vector<Registration>& seen() const;

private:
    httplib::Server& svr_;
    Refusal refusal_;
    std::map<std::pair<std::string, std::string>, Gate> gates_;
    std::vector<Registration> seen_;
};

std::vector<std::string> routeProblems(const std::vector<std::pair<std::string, std::string>>& seen);
std::vector<std::string> routeProblems(const std::vector<Registration>& seen);
int cmdSelftest(const std::vector<std::string>& args);

} // namespace httpauth
