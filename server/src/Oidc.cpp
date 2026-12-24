#include "Oidc.h"
#include "JwtClaims.h"
#include "Sha.h"
#include "Token.h"
#include "common/E2E.h"

#include <algorithm>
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

string plainError(const string& text) {
    return token::plainText(text.substr(0, 64));
}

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
    if (!jwtclaims::stringClaim(header, "alg", 0, 16384, alg) || header.contains("crit"))
        return fail(reason, "bad id_token header");
    for (char& c : alg) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (alg == "none") return fail(reason, "bad id_token header");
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
    out = {config.issuer, move(sub)};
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
        error = refused(400, "provider error " + plainError(providerError->second),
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
        if (stat(secretFile->c_str(), &st) == 0 && (st.st_mode & (S_IRGRP | S_IROTH)))
            warning = "--oidc-client-secret-file is readable by group or others";
#endif
    } else {
        secret = secretEnv;
    }
    size_t first = secret.find_first_not_of(" \t\r\n\f\v");
    if (first == string::npos) secret.clear();
    else secret = secret.substr(first, secret.find_last_not_of(" \t\r\n\f\v") - first + 1);
    if (secret.empty() || secret.size() > 1024)
        return fail(reason, "OIDC client secret must be 1..1024 bytes after trimming");
    config.clientSecret = move(secret);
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
    path = move(local);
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
    if (j.contains("code_challenge_methods_supported") && !contains(j, "code_challenge_methods_supported", "S256"))
        return fail(reason, "discovery does not support S256");
    if (j.contains("token_endpoint_auth_methods_supported")) {
        d.basicAuth = contains(j, "token_endpoint_auth_methods_supported", "client_secret_basic");
        d.postAuth = contains(j, "token_endpoint_auth_methods_supported", "client_secret_post");
    }
    out = move(d);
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

Client::Client(Config config) : config_(move(config)) { policy_.caFile = config_.caFile; }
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
        cachedDiscovery_ = move(fetched);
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
    result.cookie = encodeCookie(r, returnPath);
    if (!discovery(d, reason)) {
        auto error = discoveryFailure(reason);
        error.cookie = move(result.cookie);
        return error;
    }
    result.location = authorizationUrl(config_, d, derive(r));
    return result;
}

Result Client::finishLogin(const string& stateCookie, const Parameters& params, int64_t now) {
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
    // An error status is an answer from the endpoint (its error JSON is worth
    // logging); anything else that is not ok failed in transport or policy.
    bool answered = response.status >= 400 && response.error == "HTTP " + to_string(response.status);
    if (!response.ok && !answered) return refused(502, "token request failed: " + response.error);
    if (response.status != 200) {
        reason = "token endpoint answered HTTP " + to_string(response.status);
        Json j;
        if (jwtclaims::parseObject(response.body, 64 * 1024, j) == jwtclaims::ObjectResult::Ok &&
            jwtclaims::stringClaim(j, "error")) reason += " " + plainError(j["error"].get<string>());
        return refused(502, reason);
    }
    string idToken;
    if (!parseTokenResponse(response.body, idToken, reason) ||
        !validateIdToken(idToken, config_, derived.nonce, now, result.claims, reason))
        return refused(502, reason);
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
        for (const Json& alg : {Json(1), Json(nullptr), Json::array(), Json("none"), Json("NONE"), Json("NoNe")}) {
            h = header; h["alg"] = alg; tokenTest("bad alg", h, payload, "bad id_token header");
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
        inputTest("provider error", cookie, {{"state", d.state}, {"error", "denied\ninjected"}}, "provider error denied injected");
        inputTest("provider error capped", cookie, {{"state", d.state}, {"error", string(100, 'x')}}, "provider error " + string(64, 'x'));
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
