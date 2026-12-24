#pragma once

#include "HttpsFetch.h"
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace oidc {

constexpr size_t kMaxIssuerBytes = 2048;

struct Config {
    std::string issuer, clientId, clientSecret, caFile, publicUrl;
    bool sameOrigin = false;
};
// anyOption distinguishes no configuration from an explicitly empty option.
bool validateOptions(Config& config, const std::optional<std::string>& secretFile,
                     bool anyOption, const char* secretEnv, bool& enabled,
                     std::string& reason, std::string& warning);

struct Derived { std::string state, nonce, verifier, challenge; };
Derived derive(const std::array<uint8_t, 32>& r);
bool safeReturnPath(const std::string& path);
std::string encodeCookie(const std::array<uint8_t, 32>& r, const std::string& path);
bool decodeCookie(const std::string& cookie, std::array<uint8_t, 32>& r, std::string& path);

struct Discovery {
    std::string authorizationEndpoint, tokenEndpoint;
    bool basicAuth = true, postAuth = false;
};
bool validateDiscovery(const std::string& body, const Config& config,
                       Discovery& out, std::string& reason);
std::string authorizationUrl(const Config& config, const Discovery& discovery,
                             const Derived& derived);
struct Claims {
    std::string iss, sub;
    std::optional<int64_t> authTime;
};
bool isPrefetch(const std::string& purpose);
bool parseTokenResponse(const std::string& body, std::string& idToken, std::string& reason);
// Only for an ID token received directly from the verified-TLS token endpoint.
bool validateIdToken(const std::string& idToken, const Config& config,
                     const std::string& expectedNonce, int64_t now,
                     Claims& out, std::string& reason);

using Parameters = std::vector<std::pair<std::string, std::string>>;
// Parse the raw request target without collapsing identical query pairs.
Parameters callbackParameters(const std::string& target);
using Clock = std::function<int64_t()>;
struct Result {
    int status = 302;
    std::string page, logReason, cookie, location;
    Claims claims;
    std::string returnPath;
};
class Client {
public:
    explicit Client(Config config);
    ~Client();
    void startupProbe();
    Result beginLogin(const std::string& returnPath);
    Result finishLogin(const std::string& stateCookie, const Parameters& params,
                       const Clock& clock = [] { return std::time(nullptr); });
private:
    // Callers hold one gate slot throughout discovery and token exchange.
    bool discovery(Discovery& out, std::string& reason);
    Config config_;
    httpsfetch::Policy policy_;
    httpsfetch::Gate gate_{4};
    std::mutex mutex_;
    std::condition_variable ready_;
    bool fetching_ = false, cached_ = false;
    Discovery cachedDiscovery_;
    std::string lastReason_;
    std::chrono::steady_clock::time_point expires_{}, retry_{};
    std::thread probe_;
};

int cmdSelftest(const std::vector<std::string>& args);

} // namespace oidc
