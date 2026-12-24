#pragma once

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
};
const std::vector<Route>& routeTable();
const char* callerName(Caller caller);

class RouteRecorder {
public:
    explicit RouteRecorder(httplib::Server& svr);
    httplib::Server& Get(const std::string& pattern, httplib::Server::Handler h);
    httplib::Server& Post(const std::string& pattern, httplib::Server::Handler h);
    httplib::Server& Post(const std::string& pattern, httplib::Server::HandlerWithContentReader h);
    const std::vector<std::pair<std::string, std::string>>& seen() const;

private:
    httplib::Server& svr_;
    std::vector<std::pair<std::string, std::string>> seen_;
};

std::vector<std::string> routeProblems(const std::vector<std::pair<std::string, std::string>>& seen);
int cmdSelftest(const std::vector<std::string>& args);

} // namespace httpauth
