#include "Oidc.h"
#include "JwtClaims.h"
#include "Sha.h"
#include "Token.h"
#include "common/E2E.h"
#include "common/JsonSafe.h"

#include <impl/httplib.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#ifndef _WIN32
#include <sys/stat.h>
#endif

using namespace std;
using namespace tc;

namespace oidc {

namespace {

string encode(string_view text) {
    return e2e::base64url(reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

string digest(const string& text) {
    string hex = sha::sha256Hex(text), bytes;
    for (size_t i = 0; i < hex.size(); i += 2)
        bytes.push_back(char(stoi(hex.substr(i, 2), nullptr, 16)));
    return bytes;
}

string hmac(const array<uint8_t, 32>& r, const string& label) {
    string inner(r.begin(), r.end());
    inner.resize(64, '\0');
    string outer = inner;
    for (char& c : inner) c ^= 0x36;
    for (char& c : outer) c ^= 0x5c;
    return encode(digest(outer + digest(inner + label)));
}

bool fail(string& reason, const char* text) {
    reason = text;
    return false;
}

bool contains(const Json& j, const char* key, const string& value) {
    auto it = j.find(key);
    if (it == j.end() || !it->is_array()) return false;
    return any_of(it->begin(), it->end(), [&](const Json& item) {
        return item.is_string() && item.get_ref<const string&>() == value;
    });
}

bool equalClaim(const Json& j, const char* key, const string& expected) {
    string value;
    return jwtclaims::stringClaim(j, key, 0, 64 * 1024, value) && value == expected;
}

bool constantEqual(const string& a, const string& b) {
    if (a.size() != b.size()) return false;
    volatile unsigned diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= uint8_t(a[i]) ^ uint8_t(b[i]);
    return diff == 0;
}

const vector<string> tokenErrors = {"invalid_request", "invalid_client", "invalid_grant",
    "unauthorized_client", "unsupported_grant_type", "invalid_scope"};
const vector<string> providerErrors = {"invalid_request", "unauthorized_client", "access_denied",
    "unsupported_response_type", "invalid_scope", "server_error", "temporarily_unavailable",
    "interaction_required", "login_required", "account_selection_required", "consent_required",
    "invalid_request_uri", "invalid_request_object", "request_not_supported",
    "request_uri_not_supported", "registration_not_supported"};
const vector<string> algorithms = {"RS256", "RS384", "RS512", "PS256", "PS384", "PS512",
    "ES256", "ES384", "ES512", "EdDSA", "HS256", "HS384", "HS512"};

Result refused(int status, const string& reason, const string& page = "Sign-in failed, start again") {
    Result result;
    result.status = status;
    result.page = page;
    result.logReason = "login refused: " + reason;
    return result;
}

Result discoveryFailure(const string& reason) {
    auto result = refused(reason == "busy" ? 503 : 502, reason);
    if (reason != "busy") result.logReason = "discovery failed: " + reason;
    return result;
}

// Claim checks deliberately take decoded objects, after the verification seam.
bool validateClaims(const Json& header, const Json& payload, const Config& config,
                    const string& expectedNonce, int64_t now, Claims& out, string& reason) {
    string alg;
    if (!jwtclaims::stringClaim(header, "alg", 1, 16384, alg) || header.contains("crit") ||
        find(algorithms.begin(), algorithms.end(), alg) == algorithms.end())
        return fail(reason, "bad id_token header");
    if (!equalClaim(payload, "iss", config.issuer)) return fail(reason, "iss mismatch");
    if (!equalClaim(payload, "aud", config.clientId)) return fail(reason, "aud mismatch");
    if (payload.contains("azp") && !equalClaim(payload, "azp", config.clientId))
        return fail(reason, "azp mismatch");
    string sub;
    if (!jwtclaims::stringClaim(payload, "sub", 1, 255, sub) ||
        !jwtclaims::printableAscii(sub, 1, 255)) return fail(reason, "bad sub");
    int64_t exp, iat, authTime;
    if (!jwtclaims::integerClaim(payload, "exp", exp) ||
        (now >= INT64_MIN + 60 && exp <= now - 60)) return fail(reason, "token expired");
    if (!jwtclaims::integerClaim(payload, "iat", iat) ||
        (now >= INT64_MIN + 600 && iat < now - 600) ||
        (now <= INT64_MAX - 60 && iat > now + 60)) return fail(reason, "iat out of range");
    if (exp <= iat) return fail(reason, "bad exp");
    if (!equalClaim(payload, "nonce", expectedNonce)) return fail(reason, "nonce mismatch");
    if (payload.contains("auth_time") &&
        (!jwtclaims::integerClaim(payload, "auth_time", authTime) || authTime <= 0 ||
         (now <= INT64_MAX - 60 && authTime > now + 60))) return fail(reason, "bad auth_time");
    out = {config.issuer, std::move(sub), nullopt};
    if (payload.contains("auth_time")) out.authTime = authTime;
    reason.clear();
    return true;
}

bool callbackInput(const string& cookie, const Parameters& params, Derived& derived,
                   string& code, string& path, Result& error) {
    map<string, string> values;
    for (const auto& p : params) {
        if (!values.emplace(p).second) {
            error = refused(400, "duplicate parameter");
            return false;
        }
    }
    array<uint8_t, 32> r{};
    if (!decodeCookie(cookie, r, path)) {
        error = refused(400, "no state cookie", "Sign-in expired, start again");
        return false;
    }
    derived = derive(r);
    if (!constantEqual(derived.state, values["state"])) {
        error = refused(400, "state mismatch");
        return false;
    }
    auto providerError = values.find("error");
    if (providerError != values.end()) {
        const auto& value = providerError->second;
        bool standard = find(providerErrors.begin(), providerErrors.end(), value) != providerErrors.end();
        error = refused(400, "provider error " + (standard ? value : "(other)"),
                        "the provider did not sign you in");
        return false;
    }
    code = values["code"];
    if (!jwtclaims::printableAscii(code, 1, 2048, true)) {
        error = refused(400, "bad code");
        return false;
    }
    return true;
}

Result tokenResponse(const httpsfetch::Response& response, const Config& config,
                     const string& nonce, const Clock& clock) {
    // Only standard error codes from an endpoint answer are safe to log.
    bool answered = response.status >= 400 && response.error == "HTTP " + to_string(response.status);
    if (!response.ok && !answered) return refused(502, "token request failed: " + response.error);
    string reason;
    if (response.status != 200) {
        reason = "token endpoint answered HTTP " + to_string(response.status);
        Json j;
        string error;
        if (jwtclaims::parseObject(response.body, 64 * 1024, j) == jwtclaims::ObjectResult::Ok &&
            jwtclaims::stringClaim(j, "error", 1, 64, error) &&
            find(tokenErrors.begin(), tokenErrors.end(), error) != tokenErrors.end())
            reason += " " + error;
        return refused(502, reason);
    }
    string contentType = response.contentType;
    transform(contentType.begin(), contentType.end(), contentType.begin(), [](unsigned char c) {
        return c >= 'A' && c <= 'Z' ? char(c + ('a' - 'A')) : char(c);
    });
    if (contentType.rfind("application/json", 0) != 0) return refused(502, "bad token response");
    string idToken;
    Result result;
    if (!parseTokenResponse(response.body, idToken, reason) ||
        !validateIdToken(idToken, config, nonce, clock(), result.claims, reason))
        return refused(502, reason);
    return result;
}

} // namespace

bool validateOptions(Config& config, const optional<string>& secretFile, bool anyOption,
                     const char* secretEnv, bool& enabled, string& reason, string& warning) {
    enabled = false;
    reason.clear();
    warning.clear();
    if (!anyOption && !secretEnv) return true;
    if (secretFile && secretEnv)
        return fail(reason, "give the client secret either with --oidc-client-secret-file or ANCHORBOLT_OIDC_CLIENT_SECRET, not both");
    if (!config.issuer.empty() && (!httpsfetch::isHttpsUrl(config.issuer) ||
        config.issuer.find_first_of("?#") != string::npos))
        return fail(reason, "--oidc-issuer must be an https URL");
    if (config.issuer.size() > kMaxIssuerBytes)
        return fail(reason, "--oidc-issuer must be an https URL of at most 2048 bytes");
    if (config.issuer.empty() || config.clientId.empty())
        return fail(reason, "--oidc-issuer and --oidc-client-id go together");
    if (!jwtclaims::printableAscii(config.clientId, 1, 255, true))
        return fail(reason, "--oidc-client-id must be 1..255 printable ASCII bytes");
    if (!secretFile && !secretEnv)
        return fail(reason, "OIDC needs a client secret (--oidc-client-secret-file or ANCHORBOLT_OIDC_CLIENT_SECRET)");
    if (config.publicUrl.compare(0, 8, "https://") != 0)
        return fail(reason, "OIDC needs an https --public-url");
    string secret;
    if (secretFile) {
        // Some C++ libraries open a directory as an empty stream.
        error_code ec;
        if (!filesystem::is_regular_file(*secretFile, ec))
            return fail(reason, "cannot read --oidc-client-secret-file");
        ifstream file(*secretFile, ios::binary);
        if (!file) return fail(reason, "cannot read --oidc-client-secret-file");
        array<char, 4096> bytes{};
        file.read(bytes.data(), bytes.size());
        size_t count = size_t(file.gcount());
        if (file.bad() || (file.fail() && !file.eof()))
            return fail(reason, "cannot read --oidc-client-secret-file");
        if (count == bytes.size()) {
            // Check the size without reading a 4097th byte. Exactly 4096 bytes
            // are allowed when trimming leaves a secret within its own cap.
            file.clear();
            file.seekg(0, ios::end);
            if (!file || file.tellg() != streampos(bytes.size()))
                return fail(reason, "--oidc-client-secret-file exceeds 4096 bytes");
        }
        secret.assign(bytes.data(), count);
#ifndef _WIN32
        struct stat st{};
        if (stat(secretFile->c_str(), &st) == 0 && (st.st_mode & (S_IRGRP | S_IROTH | S_IWGRP | S_IWOTH)))
            warning = "--oidc-client-secret-file is readable or writable by group or others";
#endif
    } else {
        secret = secretEnv;
    }
    size_t first = secret.find_first_not_of(" \t\r\n\f\v");
    if (first == string::npos) secret.clear();
    else secret = secret.substr(first, secret.find_last_not_of(" \t\r\n\f\v") - first + 1);
    if (secret.empty() || secret.size() > 1024)
        return fail(reason, "OIDC client secret must be 1..1024 bytes after trimming");
    if (!config.caFile.empty()) {
        error_code ec;
        if (!filesystem::is_regular_file(config.caFile, ec)) return fail(reason, "cannot read --oidc-ca-file");
        ifstream file(config.caFile, ios::binary);
        if (!file) return fail(reason, "cannot read --oidc-ca-file");
        array<char, 4096> bytes{};
        while (file.read(bytes.data(), bytes.size())) {}
        if (file.bad() || !file.eof()) return fail(reason, "cannot read --oidc-ca-file");
#ifndef _WIN32
        struct stat st{};
        if (stat(config.caFile.c_str(), &st) == 0 && (st.st_mode & (S_IWGRP | S_IWOTH))) {
            if (!warning.empty()) warning += "\n";
            warning += "--oidc-ca-file is writable by group or others";
        }
#endif
    }
    config.clientSecret = std::move(secret);
    enabled = true;
    return true;
}

Derived derive(const array<uint8_t, 32>& r) {
    Derived d;
    d.state = hmac(r, "anchorbolt oidc state");
    d.nonce = hmac(r, "anchorbolt oidc nonce");
    d.verifier = hmac(r, "anchorbolt oidc pkce");
    d.challenge = encode(digest(d.verifier));
    return d;
}

bool isPrefetch(const string& purpose) {
    string lower = purpose;
    transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return c >= 'A' && c <= 'Z' ? char(c + ('a' - 'A')) : char(c);
    });
    return lower.find("prefetch") != string::npos;
}

bool safeReturnPath(const string& path) {
    return jwtclaims::printableAscii(path, 1, 512) && path[0] == '/' &&
           (path.size() == 1 || path[1] != '/') && path.find('\\') == string::npos;
}

string encodeCookie(const array<uint8_t, 32>& r, const string& path) {
    return e2e::base64url(r.data(), r.size()) + "." + encode(safeReturnPath(path) ? path : "/");
}

bool decodeCookie(const string& cookie, array<uint8_t, 32>& r, string& path) {
    if (cookie.size() > 1024) return false;
    size_t dot = cookie.find('.');
    if (dot == string::npos || cookie.find('.', dot + 1) != string::npos) return false;
    auto random = jwtclaims::decode(string_view(cookie).substr(0, dot), 43);
    auto decodedPath = jwtclaims::decode(string_view(cookie).substr(dot + 1), 683);
    if (!random || random->size() != 32 || !decodedPath) return false;
    string local(decodedPath->begin(), decodedPath->end());
    if (!safeReturnPath(local)) return false;
    copy(random->begin(), random->end(), r.begin());
    path = std::move(local);
    return true;
}

bool validateDiscovery(const string& body, const Config& config, Discovery& out, string& reason) {
    Json j;
    if (jwtclaims::parseObject(body, 64 * 1024, j) != jwtclaims::ObjectResult::Ok)
        return fail(reason, "bad discovery response");
    if (!equalClaim(j, "issuer", config.issuer)) return fail(reason, "discovery issuer mismatch");
    Discovery d;
    if (!jwtclaims::stringClaim(j, "authorization_endpoint", 1, 64 * 1024, d.authorizationEndpoint) ||
        !httpsfetch::isHttpsUrl(d.authorizationEndpoint))
        return fail(reason, "authorization_endpoint is not an https URL");
    if (!jwtclaims::stringClaim(j, "token_endpoint", 1, 64 * 1024, d.tokenEndpoint) ||
        !httpsfetch::isHttpsUrl(d.tokenEndpoint))
        return fail(reason, "token_endpoint is not an https URL");
    if (config.sameOrigin) {
        if (httpsfetch::originOf(d.authorizationEndpoint) != httpsfetch::originOf(config.issuer))
            return fail(reason, "authorization_endpoint is not on the issuer's origin");
        if (httpsfetch::originOf(d.tokenEndpoint) != httpsfetch::originOf(config.issuer))
            return fail(reason, "token_endpoint is not on the issuer's origin");
    }
    if (j.contains("response_types_supported") && !contains(j, "response_types_supported", "code"))
        return fail(reason, "discovery does not support code");
    if ((config.sameOrigin || j.contains("code_challenge_methods_supported")) &&
        !contains(j, "code_challenge_methods_supported", "S256"))
        return fail(reason, "discovery does not support S256");
    if (j.contains("token_endpoint_auth_methods_supported")) {
        d.basicAuth = contains(j, "token_endpoint_auth_methods_supported", "client_secret_basic");
        d.postAuth = contains(j, "token_endpoint_auth_methods_supported", "client_secret_post");
    }
    out = std::move(d);
    reason.clear();
    return true;
}

string authorizationUrl(const Config& config, const Discovery& discovery, const Derived& derived) {
    const auto& url = discovery.authorizationEndpoint;
    return url + (url.find('?') == string::npos ? "?" : "&") +
        "response_type=code&client_id=" + httpsfetch::formEncode(config.clientId) +
        "&redirect_uri=" + httpsfetch::formEncode(config.publicUrl + "/auth/oidc/callback") +
        "&scope=openid&state=" + httpsfetch::formEncode(derived.state) +
        "&nonce=" + httpsfetch::formEncode(derived.nonce) +
        "&code_challenge=" + httpsfetch::formEncode(derived.challenge) + "&code_challenge_method=S256";
}

bool parseTokenResponse(const string& body, string& idToken, string& reason) {
    Json j;
    if (jwtclaims::parseObject(body, 64 * 1024, j) != jwtclaims::ObjectResult::Ok ||
        !jwtclaims::stringClaim(j, "id_token", 0, 64 * 1024, idToken))
        return fail(reason, "bad token response");
    reason.clear();
    return true;
}

bool validateIdToken(const string& idToken, const Config& config, const string& expectedNonce,
                     int64_t now, Claims& out, string& reason) {
    if (idToken.size() > 16384) return fail(reason, "bad id_token");
    size_t first = idToken.find('.');
    size_t second = first == string::npos ? string::npos : idToken.find('.', first + 1);
    if (first == string::npos || second == string::npos || idToken.find('.', second + 1) != string::npos)
        return fail(reason, "bad id_token");
    auto headerBytes = jwtclaims::decode(string_view(idToken).substr(0, first), 16384);
    auto payloadBytes = jwtclaims::decode(string_view(idToken).substr(first + 1, second - first - 1), 16384);
    auto signature = jwtclaims::decode(string_view(idToken).substr(second + 1), 16384);
    Json header, payload;
    if (!headerBytes || !payloadBytes || !signature || signature->empty() ||
        jwtclaims::parseObject(string(headerBytes->begin(), headerBytes->end()), 16384, header) != jwtclaims::ObjectResult::Ok ||
        jwtclaims::parseObject(string(payloadBytes->begin(), payloadBytes->end()), 16384, payload) != jwtclaims::ObjectResult::Ok)
        return fail(reason, "bad id_token");
    // Future: verify the signature against issuer keys here, before claim checks.
    // OpenID Connect Core 1.0, 3.1.3.7 (6) allows TLS server validation instead:
    // this ID token comes ONLY from the token endpoint over TLS with a verified
    // certificate chain and host name, never from callback parameters.
    return validateClaims(header, payload, config, expectedNonce, now, out, reason);
}

Client::Client(Config config) : config_(std::move(config)) { policy_.caFile = config_.caFile; }
Client::~Client() { if (probe_.joinable()) probe_.join(); }

bool Client::discovery(Discovery& out, string& reason) {
    unique_lock<mutex> lock(mutex_);
    ready_.wait(lock, [&] { return !fetching_; });
    auto now = chrono::steady_clock::now();
    if (cached_ && now < expires_) {
        out = cachedDiscovery_;
        return true;
    }
    if (now < retry_) { reason = lastReason_; return false; }
    fetching_ = true;
    lock.unlock();
    Discovery fetched;
    bool ok = false;
    try {
        string url = config_.issuer;
        if (!url.empty() && url.back() == '/') url.pop_back();
        httpsfetch::Request req;
        req.url = url + "/.well-known/openid-configuration";
        req.headers = {{"Accept", "application/json"}};
        auto response = httpsfetch::fetch(req, policy_);
        if (!response.ok) reason = response.error;
        else if (response.status != 200) reason = "HTTP " + to_string(response.status);
        else ok = validateDiscovery(response.body, config_, fetched, reason);
    } catch (...) {
        reason = "discovery request failed";
    }
    lock.lock();
    fetching_ = false;
    now = chrono::steady_clock::now();
    if (ok) {
        cachedDiscovery_ = std::move(fetched);
        cached_ = true;
        expires_ = now + chrono::hours(1);
        retry_ = {};
        lastReason_.clear();
        out = cachedDiscovery_;
    } else {
        cached_ = false;
        lastReason_ = reason;
        retry_ = now + chrono::seconds(10);
    }
    lock.unlock();
    ready_.notify_all();
    return ok;
}

void Client::startupProbe() {
    if (probe_.joinable()) return;
    probe_ = thread([this] {
        auto slot = gate_.tryEnter();
        Discovery d;
        string reason;
        if (!slot) reason = "busy";
        if (slot && discovery(d, reason)) logNotice("oidc") << "discovery ok: issuer=" << config_.issuer;
        else logWarning("oidc") << "discovery failed: " << reason;
    });
}

Result Client::beginLogin(const string& returnPath) {
    array<uint8_t, 32> r{};
    if (!e2e::randomBytes(r.data(), r.size())) return refused(500, "random generation failed");
    auto slot = gate_.tryEnter();
    if (!slot) return refused(503, "busy");
    Discovery d;
    string reason;
    Result result;
    if (!discovery(d, reason)) return discoveryFailure(reason);
    result.cookie = encodeCookie(r, returnPath);
    result.location = authorizationUrl(config_, d, derive(r));
    return result;
}

Parameters callbackParameters(const string& target) {
    Parameters params;
    size_t query = target.find('?');
    if (query == string::npos) return params;
    size_t start = query + 1;
    while (start < target.size()) {
        size_t end = min(target.find('&', start), target.size());
        if (end != start) {
            size_t equal = min(target.find('=', start), end);
            string name = target.substr(start, equal - start);
            string value = equal == end ? "" : target.substr(equal + 1, end - equal - 1);
            params.emplace_back(httplib::decode_query_component(name), httplib::decode_query_component(value));
        }
        start = end + 1;
    }
    return params;
}

Result Client::finishLogin(const string& stateCookie, const Parameters& params, const Clock& clock) {
    Derived derived;
    string code, path;
    Result result;
    if (!callbackInput(stateCookie, params, derived, code, path, result)) return result;
    auto slot = gate_.tryEnter();
    if (!slot) return refused(503, "busy");
    Discovery d;
    string reason;
    if (!discovery(d, reason)) return discoveryFailure(reason);
    if (!d.basicAuth && !d.postAuth) return refused(502, "no supported client authentication");
    httpsfetch::Request request;
    request.method = "POST";
    request.url = d.tokenEndpoint;
    request.contentType = "application/x-www-form-urlencoded";
    request.headers = {{"Accept", "application/json"}};
    request.body = "grant_type=authorization_code&code=" + httpsfetch::formEncode(code) +
        "&redirect_uri=" + httpsfetch::formEncode(config_.publicUrl + "/auth/oidc/callback") +
        "&code_verifier=" + httpsfetch::formEncode(derived.verifier);
    string client = httpsfetch::formEncode(config_.clientId);
    string secret = httpsfetch::formEncode(config_.clientSecret);
    if (d.basicAuth) request.headers.emplace_back("Authorization", "Basic " + httpsfetch::base64Encode(client + ":" + secret));
    else request.body += "&client_id=" + client + "&client_secret=" + secret;
    auto response = httpsfetch::fetch(request, policy_);
    result = tokenResponse(response, config_, derived.nonce, clock);
    if (result.status != 302) return result;
    result.returnPath = safeReturnPath(path) ? path : "/";
    return result;
}

int cmdSelftest(const vector<string>& args) {
    (void)args;
    int passed = 0, failed = 0;
    auto check = [&](const string& name, bool ok) {
        if (ok) ++passed;
        else { ++failed; cerr << "FAIL: " << name << '\n'; }
    };
    try {
        array<uint8_t, 32> r{};
        for (size_t i = 0; i < r.size(); ++i) r[i] = uint8_t(i);
        auto d = derive(r), again = derive(r);
        // Independent Python hmac/hashlib vectors, key = bytes(range(32)),
        // labels = b"anchorbolt oidc " + b"state" / b"nonce" / b"pkce".
        check("state vector", d.state == "DCzu7Ud_ieCrRVL7wGgL1qTnfaPeVsJ_GaV4Edcgdh4");
        check("nonce vector", d.nonce == "7dhmW1Cuxtk9ZHG_yu5IsE7MdgEr_bNzCkITp5JTbQ4");
        check("verifier vector", d.verifier == "LP-gpZqQiAWpEIh0UMaF5wieW4fBDSh4nTynEFnpdvs");
        check("challenge vector", d.challenge == "khW2FO0gUqaifSZ6Ste-_LbK0bl-wvvlJVwgwohbhbE");
        check("deterministic", d.state == again.state && d.nonce == again.nonce &&
                               d.verifier == again.verifier && d.challenge == again.challenge);
        check("distinct labels", d.state != d.nonce && d.state != d.verifier && d.nonce != d.verifier);
        check("verifier alphabet and length", jwtclaims::identifier(d.verifier, 43, 43));
        e2e::Key32 hash{};
        check("challenge independent SHA backend", e2e::sha256(reinterpret_cast<const uint8_t*>(d.verifier.data()),
              d.verifier.size(), hash) && d.challenge == e2e::base64url(hash.data(), hash.size()));
        check("constant comparison", constantEqual(d.state, d.state) && !constantEqual(d.state, d.nonce) &&
                                     !constantEqual(d.state, "") && !constantEqual(d.state, d.state + "x"));

        check("prefetch purpose", isPrefetch("prefetch") && isPrefetch("prefetch;prerender") && isPrefetch("PREFETCH"));
        check("ordinary purpose", !isPrefetch("") && !isPrefetch("navigate"));
        check("discovery failure has no state cookie", discoveryFailure("unavailable").cookie.empty());

        for (const string& path : {string("/"), string("/settings?x=1"), "/" + string(511, 'a')})
            check("safe path " + to_string(path.size()), safeReturnPath(path));
        for (const string& path : {string("//a"), string("/\\a"), string("https://a"), string("a"),
                                  string(), string("/a b"), string(" "), "/" + string(512, 'a'),
                                  string("/\x7f"), string("/\xc3\xa9"), string("/\n")})
            check("unsafe path " + to_string(path.size()), !safeReturnPath(path));
        string cookie = encodeCookie(r, "/settings?x=1"), path;
        array<uint8_t, 32> decoded{};
        check("cookie round trip", decodeCookie(cookie, decoded, path) && decoded == r && path == "/settings?x=1");
        check("unsafe return defaults to root", decodeCookie(encodeCookie(r, "//evil"), decoded, path) && path == "/");
        string randomPart = e2e::base64url(r.data(), r.size());
        for (const string& bad : {cookie + ".", string("AA.Lw"), string("!.Lw"), randomPart + ".!",
                                  randomPart + "=.Lw", randomPart + ".Lw=", randomPart + "." + encode("//evil"),
                                  randomPart + "." + encode("/\\a"), randomPart + ".", string(1025, 'a'), randomPart})
            check("bad cookie " + to_string(bad.size()), !decodeCookie(bad, decoded, path));
        for (const string& bad : {string("Z"), string("Zh"), string("Zg="), string("Zg+"), string("Zg/")})
            check("strict base64url " + bad, !jwtclaims::decode(bad, 16));
        check("base64url cap", !jwtclaims::decode("Zg", 1));
        Json parsed;
        check("decoded duplicate JSON names", jwtclaims::parseObject(R"({"a":1,"\u0061":2})", 100, parsed) == jwtclaims::ObjectResult::Duplicate);
        check("sibling JSON objects", jwtclaims::parseObject(R"({"x":{"a":1},"y":{"a":2}})", 100, parsed) == jwtclaims::ObjectResult::Ok);
        check("Assertion root-only duplicates unchanged", jwtclaims::parseObject(R"({"x":{"a":1,"a":2}})", 100, parsed, false) == jwtclaims::ObjectResult::Ok);
        check("OIDC nested duplicates", jwtclaims::parseObject(R"({"x":{"a":1,"a":2}})", 100, parsed) == jwtclaims::ObjectResult::Duplicate);
        check("literal NUL JSON refused", jwtclaims::parseObject(string("{}\0", 3), 100, parsed) == jwtclaims::ObjectResult::BadObject);

        Config config{"https://issuer.example", "client", "secret", "", "https://ops.example", false};
        Json discoveryJson = {{"issuer", config.issuer}, {"authorization_endpoint", config.issuer + "/authorize"},
                              {"token_endpoint", config.issuer + "/token"}, {"response_types_supported", {"code"}},
                              {"code_challenge_methods_supported", {"S256"}}};
        Discovery discoveryOut;
        string reason;
        auto discoveryTest = [&](const string& name, const Json& j, const string& expected) {
            bool ok = validateDiscovery(j.dump(), config, discoveryOut, reason);
            check(name, expected.empty() ? ok : !ok && reason == expected);
        };
        config.sameOrigin = true;
        auto noS256 = discoveryJson;
        noS256.erase("code_challenge_methods_supported");
        discoveryTest("same-origin requires explicit S256", noS256, "discovery does not support S256");
        discoveryTest("same-origin supports S256", discoveryJson, "");
        config.sameOrigin = false;
        discoveryTest("discovery valid", discoveryJson, "");
        check("default basic auth", discoveryOut.basicAuth && !discoveryOut.postAuth);
        for (const char* key : {"issuer", "authorization_endpoint", "token_endpoint"}) {
            string expected = string(key) == "issuer" ? "discovery issuer mismatch" : string(key) + " is not an https URL";
            auto j = discoveryJson; j.erase(key); discoveryTest(string(key) + " missing", j, expected);
            j = discoveryJson; j[key] = 1; discoveryTest(string(key) + " type", j, expected);
        }
        for (const string& issuer : {string("https://other.example"), config.issuer + "/"}) {
            auto j = discoveryJson; j["issuer"] = issuer; discoveryTest("issuer exact", j, "discovery issuer mismatch");
        }
        for (const char* key : {"authorization_endpoint", "token_endpoint"}) {
            auto j = discoveryJson; j[key] = "http://issuer.example/endpoint";
            discoveryTest(string(key) + " http", j, string(key) + " is not an https URL");
            j[key] = "https://other.example/endpoint";
            discoveryTest(string(key) + " cross origin allowed", j, "");
            config.sameOrigin = true;
            discoveryTest(string(key) + " cross origin denied", j, string(key) + " is not on the issuer's origin");
            j[key] = "https://ISSUER.example:443/endpoint";
            discoveryTest(string(key) + " normalized origin", j, "");
            config.sameOrigin = false;
        }
        for (const char* key : {"response_types_supported", "code_challenge_methods_supported"}) {
            string expected = string(key) == "response_types_supported" ? "discovery does not support code" : "discovery does not support S256";
            auto j = discoveryJson; j[key] = Json::array({"other"}); discoveryTest(string(key) + " absent value", j, expected);
            j[key] = "code"; discoveryTest(string(key) + " type", j, expected);
            j.erase(key); discoveryTest(string(key) + " optional", j, "");
        }
        for (const string& body : {string("[]"), string("null"), string("{"), string(65537, ' '),
                                  string("{\"issuer\":1,\"issuer\":2}"), string("{\"x\":{\"a\":1,\"a\":2}}")})
            check("bad discovery object", !validateDiscovery(body, config, discoveryOut, reason) && reason == "bad discovery response");
        auto j = discoveryJson;
        j["token_endpoint_auth_methods_supported"] = {"client_secret_post"};
        discoveryTest("post auth", j, "");
        check("post auth selected", !discoveryOut.basicAuth && discoveryOut.postAuth);
        j["token_endpoint_auth_methods_supported"] = {"client_secret_post", "client_secret_basic"};
        discoveryTest("both auth methods", j, "");
        check("basic preferred", discoveryOut.basicAuth && discoveryOut.postAuth);
        j["token_endpoint_auth_methods_supported"] = {"private_key_jwt"};
        discoveryTest("unsupported auth metadata", j, "");
        check("unsupported auth refused at exchange", !discoveryOut.basicAuth && !discoveryOut.postAuth);
        discoveryTest("reset discovery", discoveryJson, "");
        string url = authorizationUrl(config, discoveryOut, d);
        check("authorization parameters", url.find("?response_type=code&client_id=client&redirect_uri=https%3A%2F%2Fops.example%2Fauth%2Foidc%2Fcallback&scope=openid&state=" + d.state) != string::npos &&
              url.find("&nonce=" + d.nonce) != string::npos && url.find("&code_challenge=" + d.challenge + "&code_challenge_method=S256") != string::npos);
        discoveryOut.authorizationEndpoint += "?existing=1";
        check("authorization existing query", authorizationUrl(config, discoveryOut, d).find("?existing=1&response_type=code") != string::npos);

        constexpr int64_t now = 1700000000;
        Json header = {{"alg", "RS256"}, {"typ", "JWT"}};
        Json payload = {{"iss", config.issuer}, {"aud", config.clientId}, {"sub", "user-1"},
                        {"exp", now + 3600}, {"iat", now}, {"nonce", d.nonce}, {"auth_time", now}};
        auto pack = [&](const Json& h, const Json& p) { return encode(h.dump()) + "." + encode(p.dump()) + ".c2ln"; };
        Claims claims;
        auto tokenTest = [&](const string& name, const Json& h, const Json& p, const string& expected) {
            bool ok = validateIdToken(pack(h, p), config, d.nonce, now, claims, reason);
            check(name, expected.empty() ? ok : !ok && reason == expected);
        };
        tokenTest("valid ID token", header, payload, "");
        check("claims returned", claims.iss == config.issuer && claims.sub == "user-1");
        check("auth_time returned", claims.authTime == now);
        const vector<pair<string, string>> required = {{"iss", "iss mismatch"}, {"aud", "aud mismatch"},
            {"sub", "bad sub"}, {"exp", "token expired"}, {"iat", "iat out of range"}, {"nonce", "nonce mismatch"}};
        for (const auto& [key, expected] : required) {
            auto p = payload; p.erase(key); tokenTest(key + " missing", header, p, expected);
            for (const Json& wrong : {Json(nullptr), Json(true), Json::array(), Json::object()}) {
                p = payload; p[key] = wrong; tokenTest(key + " wrong type", header, p, expected);
            }
        }
        for (const char* key : {"iss", "aud", "nonce"}) {
            auto p = payload; p[key] = "wrong"; tokenTest(string(key) + " wrong value", header, p, string(key) + " mismatch");
            p[key] = 12; tokenTest(string(key) + " numeric", header, p, string(key) + " mismatch");
        }
        auto p = payload; p["aud"] = Json::array({config.clientId}); tokenTest("array audience", header, p, "aud mismatch");
        p = payload; p["iss"] = config.issuer + "/"; tokenTest("claim issuer trailing slash", header, p, "iss mismatch");
        p = payload; p["azp"] = config.clientId; tokenTest("valid azp", header, p, "");
        for (const Json& azp : {Json("wrong"), Json(nullptr), Json(1), Json::array({config.clientId})}) {
            p["azp"] = azp; tokenTest("bad azp", header, p, "azp mismatch");
        }
        auto h = header; h.erase("alg"); tokenTest("missing alg", h, payload, "bad id_token header");
        for (const Json& alg : {Json(1), Json(nullptr), Json::array(), Json(""), Json("none"),
                               Json("None"), Json("NONE"), Json("NoNe"), Json("unknown"),
                               Json("rs256"), Json("EDDSA"), Json("RS256 "), Json("HS257")}) {
            h = header; h["alg"] = alg; tokenTest("bad alg", h, payload, "bad id_token header");
        }
        for (const char* alg : {"RS256", "RS384", "RS512", "PS256", "PS384", "PS512",
                               "ES256", "ES384", "ES512", "EdDSA", "HS256", "HS384", "HS512"}) {
            h = header; h["alg"] = alg; tokenTest(string("registered alg ") + alg, h, payload, "");
        }
        for (const Json& crit : {Json(nullptr), Json::array(), Json::array({"x"})}) {
            h = header; h["crit"] = crit; tokenTest("crit present", h, payload, "bad id_token header");
        }
        for (int offset : {-61, -60, -59}) {
            p = payload; p["exp"] = now + offset; p["iat"] = now - 100;
            tokenTest("exp skew " + to_string(offset), header, p, offset <= -60 ? "token expired" : "");
        }
        for (int offset : {-601, -600, 60, 61}) {
            p = payload; p["iat"] = now + offset;
            tokenTest("iat skew " + to_string(offset), header, p, offset < -600 || offset > 60 ? "iat out of range" : "");
        }
        for (int offset : {-1, 0}) {
            p = payload; p["exp"] = now + offset;
            tokenTest("exp ordering " + to_string(offset), header, p, "bad exp");
        }
        for (const char* key : {"exp", "iat", "auth_time"}) {
            for (const Json& value : {Json(double(now)), Json(to_string(now)), Json(uint64_t(INT64_MAX) + 1)}) {
                p = payload; p[key] = value;
                tokenTest(string(key) + " integer required", header, p,
                          string(key) == "exp" ? "token expired" : string(key) == "iat" ? "iat out of range" : "bad auth_time");
            }
        }
        p = payload; p.erase("auth_time"); tokenTest("optional auth_time", header, p, "");
        check("absent auth_time clears previous value", !claims.authTime);
        for (int64_t value : {int64_t(-1), int64_t(0), int64_t(1), now + 60, now + 61}) {
            p = payload; p["auth_time"] = value;
            tokenTest("auth_time " + to_string(value), header, p, value <= 0 || value > now + 60 ? "bad auth_time" : "");
        }
        p = payload; p["auth_time"] = nullptr; tokenTest("null auth_time", header, p, "bad auth_time");
        for (size_t size : {size_t(0), size_t(1), size_t(255), size_t(256)}) {
            p = payload; p["sub"] = string(size, 's');
            tokenTest("sub length " + to_string(size), header, p, size == 0 || size > 255 ? "bad sub" : "");
        }
        for (const Json& sub : {Json("a b"), Json("\x7f"), Json("\xc3\xa9"), Json("\n"), Json(1)}) {
            p = payload; p["sub"] = sub; tokenTest("sub printable ASCII", header, p, "bad sub");
        }
        string goodToken = pack(header, payload);
        for (const string& bad : {goodToken + ".four", string(16385, 'a'), string("x"),
                                  encode(header.dump()) + "=." + encode(payload.dump()) + ".c2ln",
                                  encode(header.dump()) + "." + encode(payload.dump()) + "=.c2ln",
                                  goodToken + "=", string("!.e30.c2ln"), string("e30.!.c2ln"),
                                  string("e30.e30.!"), string("e30.e30."), string(".e30.c2ln"),
                                  encode("{") + "." + encode(payload.dump()) + ".c2ln",
                                  encode(header.dump()) + "." + encode("{") + ".c2ln",
                                  encode("[]") + "." + encode(payload.dump()) + ".c2ln",
                                  encode(header.dump()) + "." + encode("[]") + ".c2ln",
                                  encode("{\"alg\":\"RS256\",\"alg\":\"RS256\"}") + "." + encode(payload.dump()) + ".c2ln",
                                  encode(header.dump()) + "." + encode("{\"sub\":\"a\",\"sub\":\"b\"}") + ".c2ln",
                                  encode(header.dump()) + "." + encode("{\"x\":{\"a\":1,\"a\":2}}") + ".c2ln"})
            check("bad token shape or JSON", !validateIdToken(bad, config, d.nonce, now, claims, reason) && reason == "bad id_token");
        string idToken;
        check("token response valid", parseTokenResponse(Json({{"id_token", goodToken}}).dump(), idToken, reason) && idToken == goodToken);
        for (const string& body : {string("[]"), string("{}"), string("{\"id_token\":1}"),
                                  string("{\"id_token\":null}"), string("{\"id_token\":\"a\",\"id_token\":\"b\"}")})
            check("bad token response", !parseTokenResponse(body, idToken, reason) && reason == "bad token response");

        int64_t currentTime = now;
        int clockReads = 0;
        Clock clock = [&] { ++clockReads; return currentTime; };
        httpsfetch::Response response;
        response.ok = true; response.status = 200;
        response.body = Json({{"id_token", goodToken}}).dump();
        for (const string& type : {string(), string("text/html"), string("text/plain; application/json")}) {
            response.contentType = type;
            check("token response requires JSON content type", tokenResponse(response, config, d.nonce, clock).logReason ==
                  "login refused: bad token response");
        }
        check("bad content type does not read clock", clockReads == 0);
        for (const char* type : {"application/json", "Application/JSON; charset=utf-8"}) {
            response.contentType = type;
            check("JSON content type case and parameters", tokenResponse(response, config, d.nonce, clock).status == 302);
        }
        response.contentType = "application/json";
        clockReads = 0;
        p = payload; p["exp"] = now - 59; p["iat"] = now - 100;
        response.body = Json({{"id_token", pack(header, p)}}).dump();
        check("token valid before exchange delay", tokenResponse(response, config, d.nonce, clock).status == 302);
        currentTime += 2;
        auto result = tokenResponse(response, config, d.nonce, clock);
        check("clock refreshed after exchange delay", clockReads == 2 && result.status == 502 &&
              result.logReason == "login refused: token expired");
        p = payload; p["iat"] = now + 61;
        response.body = Json({{"id_token", pack(header, p)}}).dump();
        result = tokenResponse(response, config, d.nonce, clock);
        check("iat uses refreshed clock", result.status == 302 && result.claims.sub == "user-1");
        p = payload; p["iat"] = now - 600;
        response.body = Json({{"id_token", pack(header, p)}}).dump();
        check("iat ages during exchange", tokenResponse(response, config, d.nonce, clock).logReason ==
              "login refused: iat out of range");
        clockReads = 0;
        response.body = "{}";
        check("bad response does not read clock", tokenResponse(response, config, d.nonce, clock).status == 502 && clockReads == 0);
        response.ok = false; response.status = 400; response.error = "HTTP 400";
        for (const char* value : {"invalid_request", "invalid_client", "invalid_grant",
                                 "unauthorized_client", "unsupported_grant_type", "invalid_scope"}) {
            response.body = Json({{"error", value}}).dump();
            result = tokenResponse(response, config, d.nonce, clock);
            check(string("standard token error ") + value, result.status == 502 &&
                  result.logReason == string("login refused: token endpoint answered HTTP 400 ") + value);
        }
        for (const Json& value : {Json(""), Json("secret-code"), Json("invalid_grant\ninjected"),
                                 Json("INVALID_GRANT"), Json("invalid_grant "), Json("access_denied"),
                                 Json(string(100, 'x')), Json(nullptr), Json(1), Json::array()}) {
            response.body = Json({{"error", value}, {"error_description", "secret-description"}}).dump();
            result = tokenResponse(response, config, d.nonce, clock);
            check("nonstandard token error omitted", result.status == 502 &&
                  result.logReason == "login refused: token endpoint answered HTTP 400");
        }
        check("error response does not read clock", clockReads == 0);

        Result error;
        Derived callbackDerived;
        string code;
        Parameters params = {{"state", d.state}, {"code", "code"}, {"id_token", "ignored"}};
        check("callback input", callbackInput(cookie, params, callbackDerived, code, path, error) &&
                                callbackDerived.nonce == d.nonce && code == "code" && path == "/settings?x=1");
        auto inputTest = [&](const string& name, const string& stateCookie, const Parameters& query, const string& expected) {
            check(name, !callbackInput(stateCookie, query, callbackDerived, code, path, error) &&
                        error.status == 400 && error.logReason == "login refused: " + expected);
        };
        inputTest("missing state cookie", "", params, "no state cookie");
        inputTest("malformed state cookie", "broken", params, "no state cookie");
        inputTest("missing state", cookie, {{"code", "code"}}, "state mismatch");
        inputTest("wrong state", cookie, {{"code", "code"}, {"state", "bad"}}, "state mismatch");
        for (const char* key : {"state", "code", "error", "unknown", "id_token"}) {
            auto query = params; query.emplace_back(key, "x"); query.emplace_back(key, "y");
            inputTest(string("duplicate ") + key, cookie, query, "duplicate parameter");
        }
        check("raw callback query decoding", callbackParameters("/auth/oidc/callback?st%61te=s+v&code=c%2B%26%3D&flag&&") ==
              Parameters({{"state", "s v"}, {"code", "c+&="}, {"flag", ""}}));
        check("callback without query", callbackParameters("/auth/oidc/callback").empty());
        for (const string& query : {"state=" + d.state + "&state=" + d.state + "&code=c",
                "state=" + d.state + "&st%61te=" + d.state + "&code=c",
                "st%61te=" + d.state + "&%73tate=" + d.state + "&code=c",
                "state=" + d.state + "&code=c&code=c", "state=" + d.state + "&x&x",
                "state=" + d.state + "&x+y=1&x%20y=1", "state=" + d.state + "&%2f=1&%2F=1",
                "state=" + d.state + "&error=access_denied&error=access_denied"}) {
            auto raw = callbackParameters("/auth/oidc/callback?" + query);
            inputTest("duplicate raw query name", cookie, raw, "duplicate parameter");
            Client client(config);
            result = client.finishLogin(cookie, raw, clock);
            check("duplicate refused before exchange", result.status == 400 &&
                  result.logReason == "login refused: duplicate parameter" && clockReads == 0);
        }
        for (const char* value : {"invalid_request", "unauthorized_client", "access_denied",
                "unsupported_response_type", "invalid_scope", "server_error", "temporarily_unavailable",
                "interaction_required", "login_required", "account_selection_required", "consent_required",
                "invalid_request_uri", "invalid_request_object", "request_not_supported",
                "request_uri_not_supported", "registration_not_supported"})
            inputTest("standard provider error", cookie, {{"state", d.state}, {"error", value}}, string("provider error ") + value);
        for (const string& value : {string(), string("denied\ninjected"), string(100, 'x'),
                                   string("ACCESS_DENIED"), string("access_denied "), string("invalid_grant")})
            inputTest("nonstandard provider error", cookie, {{"state", d.state}, {"error", value}}, "provider error (other)");
        inputTest("missing code", cookie, {{"state", d.state}}, "bad code");
        for (const string& value : {string(), string(2049, 'a'), string("\n"), string("\x7f"), string("\xc3\xa9")})
            inputTest("bad code", cookie, {{"state", d.state}, {"code", value}}, "bad code");
        check("maximum code", callbackInput(cookie, {{"state", d.state}, {"code", string(2048, 'a')}}, callbackDerived, code, path, error));

        bool enabled;
        string warning;
        auto optionTest = [&](const string& name, Config c, bool any, const char* env, const string& expected) {
            bool ok = validateOptions(c, nullopt, any, env, enabled, reason, warning);
            check(name, expected.empty() ? ok : !ok && reason == expected);
        };
        optionTest("OIDC off", {}, false, nullptr, ""); check("off flag", !enabled);
        optionTest("OIDC enabled", config, true, " secret\n", ""); check("enabled flag", enabled);
        Config c = config; c.issuer = "http://issuer.example";
        optionTest("http issuer", c, true, "secret", "--oidc-issuer must be an https URL");
        for (const string& issuer : {string("https://user@issuer.example"), config.issuer + "?q=1", config.issuer + "#f"}) {
            c = config; c.issuer = issuer; optionTest("invalid issuer", c, true, "secret", "--oidc-issuer must be an https URL");
        }
        struct TempDir {
            filesystem::path path;
            ~TempDir() { if (!path.empty()) { error_code ec; filesystem::remove_all(path, ec); } }
        } temp;
        auto stamp = chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            auto dir = filesystem::temp_directory_path() / ("oidc-selftest-" + to_string(stamp) + '-' + to_string(attempt));
            if (filesystem::create_directory(dir)) { temp.path = std::move(dir); break; }
        }
        if (temp.path.empty()) throw runtime_error("temp directory");
        string dataDir = temp.path.string();
        check("create issuer limit test operator", !token::mintOperator(dataDir, "alice", "admin", {}).empty());
        for (size_t size : {size_t(255), size_t(256), size_t(2047), size_t(2048), size_t(2049)}) {
            c = config; c.issuer += "/" + string(size - c.issuer.size() - 1, 'a');
            optionTest("issuer length " + to_string(size), c, true, "secret",
                       size > 2048 ? "--oidc-issuer must be an https URL of at most 2048 bytes" : "");
            check("bind issuer length " + to_string(size), token::bindOperatorOidc(dataDir, "alice", c.issuer, "user-1", true) ==
                  (size > 2048 ? Stored::Failed : Stored::Ok));
            if (size <= 2048)
                check("resolve long issuer", bool(token::operatorByOidc(dataDir, c.issuer, "user-1")));
        }
        for (const char* issuer : {"https://issuer.example?q=1", "https://issuer.example#f",
                "https://user@issuer.example", "https://issuer.example:bad", "https://[1:::2]", "https://"})
            check("bind rejects invalid issuer", token::bindOperatorOidc(dataDir, "alice", issuer, "user-1", true) == Stored::Failed);
        check("bind original identity", token::bindOperatorOidc(dataDir, "alice", config.issuer, "user-1", true) == Stored::Ok);
        string oldSession = token::mintSession(dataDir, "alice");
        check("different binding requires replace", token::bindOperatorOidc(dataDir, "alice", config.issuer, "user-2") == Stored::Failed &&
              bool(token::operatorByOidc(dataDir, config.issuer, "user-1")) && bool(token::verifyOperator(dataDir, oldSession)));
        check("identical binding keeps sessions", token::bindOperatorOidc(dataDir, "alice", config.issuer, "user-1") == Stored::Ok &&
              bool(token::verifyOperator(dataDir, oldSession)));
        check("replacement ends sessions", token::bindOperatorOidc(dataDir, "alice", config.issuer, "user-2", true) == Stored::Ok &&
              !token::verifyOperator(dataDir, oldSession));
        check("create second operator", !token::mintOperator(dataDir, "bob", "viewer", {}).empty());
        check("replace cannot take another operator pair", token::bindOperatorOidc(dataDir, "bob", config.issuer, "user-2", true) == Stored::Failed);
        string bobSession = token::mintSession(dataDir, "bob");
        token::OidcSession origin{config.issuer, "user-2", now};
        string withTime = token::mintSession(dataDir, "alice", &origin);
        origin.authTime.reset();
        string withoutTime = token::mintSession(dataDir, "alice", &origin);
        Json sessions;
        { ifstream file(temp.path / "sessions.json"); sessions = jsafe::parseOrThrow(file); }
        const auto& entry = sessions.at(sha::sha256Hex(withTime));
        check("OIDC session metadata stored", entry.at("via") == "oidc" && entry.at("iss") == config.issuer &&
              entry.at("sub") == "user-2" && entry.at("authTime") == now);
        check("OIDC session omits absent authTime", !sessions.at(sha::sha256Hex(withoutTime)).contains("authTime"));
        check("other sessions have no OIDC metadata", !sessions.at(sha::sha256Hex(bobSession)).contains("via"));
        check("session revocation count and isolation", token::revokeSessionsOf(dataDir, "alice") == 2 &&
              !token::verifyOperator(dataDir, withTime) && !token::verifyOperator(dataDir, withoutTime) &&
              bool(token::verifyOperator(dataDir, bobSession)));
        oldSession = token::mintSession(dataDir, "alice");
        string aliceCode = token::mintLoginCodeUnchecked(dataDir, "alice", 600);
        string bobCode = token::mintLoginCodeUnchecked(dataDir, "bob", 600);
        check("unbind ends sessions", token::unbindOperatorOidc(dataDir, "alice") == Stored::Ok &&
              !token::verifyOperator(dataDir, oldSession));
        check("unbind cancels operator login codes", !token::redeemCode(dataDir, aliceCode));
        check("unbind keeps other operator login codes", bool(token::redeemCode(dataDir, bobCode)));
        oldSession = token::mintSession(dataDir, "alice");
        check("unbound no-op keeps sessions", token::unbindOperatorOidc(dataDir, "alice") == Stored::Ok &&
              bool(token::verifyOperator(dataDir, oldSession)));
        check("no matching sessions returns zero", token::revokeSessionsOf(dataDir, "nobody") == 0);
        check("bind for login code replacement", token::bindOperatorOidc(dataDir, "alice", config.issuer, "user-1") == Stored::Ok);
        aliceCode = token::mintLoginCodeUnchecked(dataDir, "alice", 600);
        bobCode = token::mintLoginCodeUnchecked(dataDir, "bob", 600);
        check("replace binding with login codes", token::bindOperatorOidc(dataDir, "alice", config.issuer, "user-2", true) == Stored::Ok);
        check("replacement cancels operator login codes", !token::redeemCode(dataDir, aliceCode));
        check("replacement keeps other operator login codes", bool(token::redeemCode(dataDir, bobCode)));
        {
            // The code registry sits in state/ or at the top, by data layout.
            token::mintLoginCodeUnchecked(dataDir, "alice", 600);
            auto codesFile = temp.path / "state" / "codes.json";
            if (!filesystem::exists(codesFile)) codesFile = temp.path / "codes.json";
            bool present = filesystem::exists(codesFile);
            if (present) { ofstream(codesFile, ios::trunc) << "not json"; }
            check("unreadable code registry keeps the binding", present &&
                  token::unbindOperatorOidc(dataDir, "alice") == Stored::Failed);
            filesystem::remove(codesFile);
        }
        c = config; c.caFile = (temp.path / "missing.pem").string();
        optionTest("missing CA file refused", c, true, "secret", "cannot read --oidc-ca-file");
        c.caFile = temp.path.string();
        optionTest("unreadable CA file refused", c, true, "secret", "cannot read --oidc-ca-file");
        c = config;
        check("directory as secret file refused", !validateOptions(c, temp.path.string(), true, nullptr, enabled, reason, warning) &&
              reason == "cannot read --oidc-client-secret-file");
        auto caPath = temp.path / "ca.pem";
        { ofstream file(caPath); file << "test CA readability"; }
        c.caFile = caPath.string();
        optionTest("readable CA file accepted", c, true, "secret", "");
#ifndef _WIN32
        chmod(caPath.c_str(), 0660);
        check("writable CA warning", validateOptions(c, nullopt, true, "secret", enabled, reason, warning) &&
              warning == "--oidc-ca-file is writable by group or others");
        auto secretPath = temp.path / "secret";
        { ofstream file(secretPath); file << "secret"; }
        chmod(secretPath.c_str(), 0620);
        c = config;
        check("writable secret warning", validateOptions(c, secretPath.string(), true, nullptr, enabled, reason, warning) &&
              warning == "--oidc-client-secret-file is readable or writable by group or others");
#endif
        c = config; c.issuer = "http://issuer.example/" + string(2048, 'a');
        optionTest("long http issuer keeps scheme error", c, true, "secret", "--oidc-issuer must be an https URL");
        for (const char* host : {"::", "1::", "::1", "1:2:3:4:5:6:7:8", "::ffff:192.0.2.1", "1:2:3:4:5:6:192.0.2.1"}) {
            c = config; c.issuer = string("https://[") + host + "]";
            optionTest("IPv6 issuer", c, true, "secret", "");
        }
        for (const char* host : {":1", "1:", "1:::2", "1:2:3:4:5:6:7:8::", "::12345", "::ffff:192.0.2.256", "192.0.2.1::"}) {
            c = config; c.issuer = string("https://[") + host + "]";
            optionTest("invalid IPv6 issuer", c, true, "secret", "--oidc-issuer must be an https URL");
        }
        c = config; c.clientId.clear(); optionTest("missing client id", c, true, "secret", "--oidc-issuer and --oidc-client-id go together");
        c = config; c.issuer.clear(); optionTest("missing issuer", c, true, "secret", "--oidc-issuer and --oidc-client-id go together");
        optionTest("env alone", {}, false, "secret", "--oidc-issuer and --oidc-client-id go together");
        optionTest("auxiliary option alone", {}, true, nullptr, "--oidc-issuer and --oidc-client-id go together");
        optionTest("missing secret", config, true, nullptr, "OIDC needs a client secret (--oidc-client-secret-file or ANCHORBOLT_OIDC_CLIENT_SECRET)");
        for (const string& publicUrl : {string(), string("http://localhost")}) {
            c = config; c.publicUrl = publicUrl; optionTest("https public URL required", c, true, "secret", "OIDC needs an https --public-url");
        }
        for (const string& secret : {string(), string(" \n"), string(1025, 's')})
            optionTest("secret length", config, true, secret.c_str(), "OIDC client secret must be 1..1024 bytes after trimming");
        c = config;
        check("trimmed env secret", validateOptions(c, nullopt, true, " \tsecret\r\n", enabled, reason, warning) && c.clientSecret == "secret");
        string maxSecret(1024, 's');
        optionTest("maximum secret", config, true, maxSecret.c_str(), "");
        c = config; c.clientId = string(255, 'c'); optionTest("maximum client id", c, true, "secret", "");
        for (const string& id : {string(256, 'c'), string("a\n"), string("\x7f"), string("\xc3\xa9")}) {
            c = config; c.clientId = id;
            optionTest("bad client id", c, true, "secret", "--oidc-client-id must be 1..255 printable ASCII bytes");
        }
        c = config;
        check("secret source ambiguity", !validateOptions(c, string("unused"), true, "secret", enabled, reason, warning) &&
              reason == "give the client secret either with --oidc-client-secret-file or ANCHORBOLT_OIDC_CLIENT_SECRET, not both");
    } catch (const exception& e) {
        check(string("unexpected exception: ") + e.what(), false);
    }
    cout << "oidc-selftest: " << passed << " passed, " << failed << " failed" << endl;
    return failed ? 1 : 0;
}

} // namespace oidc
