#include "HttpsFetch.h"
#include "tcxCurl.h"
#include "tcCurlTlsInternal.h"

#include <curl/curl.h>
#include <algorithm>
#include <atomic>
#include <iostream>
#include <limits>

using namespace std;

namespace httpsfetch {

namespace {

char lowerAscii(char c) {
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

bool digit(char c) { return c >= '0' && c <= '9'; }
bool hexDigit(char c) {
    return digit(c) || (lowerAscii(c) >= 'a' && lowerAscii(c) <= 'f');
}

bool ipv4(string_view host) {
    int parts = 0;
    while (!host.empty()) {
        size_t end = min(host.find('.'), host.size());
        auto part = host.substr(0, end);
        if (part.empty() || part.size() > 3 || (part.size() > 1 && part[0] == '0')) return false;
        unsigned n = 0;
        for (char c : part) {
            if (!digit(c)) return false;
            n = n * 10 + (c - '0');
        }
        if (n > 255 || ++parts > 4) return false;
        if (end == host.size()) return parts == 4;
        host.remove_prefix(end + 1);
    }
    return false;
}

bool ipv6(string_view host) {
    size_t compressed = host.find("::");
    if (compressed != string_view::npos && host.find("::", compressed + 2) != string_view::npos)
        return false;
    int groups = 0;
    auto count = [&](string_view side, bool last) {
        if (side.empty()) return true;
        while (!side.empty()) {
            size_t end = 0;
            while (end < side.size() && side[end] != ':') ++end;
            auto part = side.substr(0, end);
            if (part.find('.') != string_view::npos) {
                if (!last || end != side.size() || !ipv4(part)) return false;
                groups += 2;
            } else {
                if (part.empty() || part.size() > 4 || !all_of(part.begin(), part.end(), hexDigit))
                    return false;
                ++groups;
            }
            if (end == side.size()) return true;
            side.remove_prefix(end + 1);
            if (side.empty()) return false;
        }
        return true;
    };
    if (compressed == string_view::npos) return count(host, true) && groups == 8;
    return count(host.substr(0, compressed), false) && count(host.substr(compressed + 2), true) && groups < 8;
}

bool dnsHost(string_view host) {
    if (host.empty() || host.size() > 254) return false;
    if (host.back() == '.') host.remove_suffix(1);
    if (host.empty() || host.size() > 253) return false;
    if (all_of(host.begin(), host.end(), [](char c) { return digit(c) || c == '.'; }))
        return ipv4(host);
    while (!host.empty()) {
        size_t end = min(host.find('.'), host.size());
        auto label = host.substr(0, end);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
        for (char c : label) {
            c = lowerAscii(c);
            if (!digit(c) && !(c >= 'a' && c <= 'z') && c != '-') return false;
        }
        if (end == host.size()) return true;
        host.remove_prefix(end + 1);
        if (host.empty()) return false;
    }
    return false;
}

bool parseUrl(string_view url, string_view& host, unsigned& port) {
    if (url.substr(0, 8) != "https://") return false;
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7f || c == '#' || c == '\\') return false;
    }
    auto authority = url.substr(8, min(url.find_first_of("/?", 8), url.size()) - 8);
    if (authority.empty() || authority.find('@') != string_view::npos) return false;
    size_t end;
    if (authority.front() == '[') {
        end = authority.find(']');
        if (end == string_view::npos || !ipv6(authority.substr(1, end - 1))) return false;
        ++end;
    } else {
        end = min(authority.find(':'), authority.size());
        if (!dnsHost(authority.substr(0, end))) return false;
    }
    host = authority.substr(0, end);
    port = 443;
    if (end == authority.size()) return true;
    if (authority[end] != ':') return false;
    auto number = authority.substr(end + 1);
    if (number.empty()) return false;
    port = 0;
    for (char c : number) {
        if (!digit(c)) return false;
        port = port * 10 + (c - '0');
        if (port > 65535) return false;
    }
    return port != 0;
}

struct Transfer {
    Response& response;
    size_t limit;
    bool tooLarge = false;
    bool callbackFailed = false;
    bool inHeaders = false;
};

size_t writeBody(char* data, size_t size, size_t count, void* userdata) noexcept {
    auto& t = *static_cast<Transfer*>(userdata);
    if (size && count > numeric_limits<size_t>::max() / size) {
        t.tooLarge = true;
        return 0;
    }
    size_t bytes = size * count;
    if (bytes > t.limit - t.response.body.size()) {
        t.tooLarge = true;
        return 0;
    }
    try {
        t.response.body.append(data, bytes);
    } catch (...) {
        // Exceptions must not unwind through curl's C callbacks.
        t.callbackFailed = true;
        return 0;
    }
    return bytes;
}

size_t readHeader(char* data, size_t size, size_t count, void* userdata) noexcept {
    auto& t = *static_cast<Transfer*>(userdata);
    if (size && count > numeric_limits<size_t>::max() / size) return 0;
    size_t bytes = size * count;
    string_view line(data, bytes);
    try {
        if (line.substr(0, 5) == "HTTP/") {
            // Discard interim response metadata; trailers cannot replace it.
            t.response.contentType.clear();
            t.inHeaders = true;
        } else if (line == "\r\n" || line == "\n") {
            t.inHeaders = false;
        } else if (t.inHeaders) {
            size_t colon = line.find(':');
            auto name = line.substr(0, colon);
            constexpr string_view target = "content-type";
            if (name.size() == target.size() && equal(name.begin(), name.end(), target.begin(),
                    [](char a, char b) { return lowerAscii(a) == b; })) {
                auto value = line.substr(colon + 1);
                while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
                while (!value.empty() && (value.back() == '\r' || value.back() == '\n' ||
                        value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
                if (value.size() > 1024) {
                    t.callbackFailed = true;
                    return 0;
                }
                t.response.contentType.assign(value);
            }
        }
    } catch (...) {
        t.callbackFailed = true;
        return 0;
    }
    return bytes;
}

bool tlsError(CURLcode code) {
    switch (code) {
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CACERT_BADFILE:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_SSL_CERTPROBLEM:
    case CURLE_SSL_CIPHER:
    case CURLE_USE_SSL_FAILED:
    case CURLE_SSL_ENGINE_NOTFOUND:
    case CURLE_SSL_ENGINE_SETFAILED:
    case CURLE_SSL_ENGINE_INITFAILED:
    case CURLE_SSL_SHUTDOWN_FAILED:
    case CURLE_SSL_CRL_BADFILE:
    case CURLE_SSL_ISSUER_ERROR:
#if LIBCURL_VERSION_NUM >= 0x072700
    case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
#endif
#if LIBCURL_VERSION_NUM >= 0x072900
    case CURLE_SSL_INVALIDCERTSTATUS:
#endif
#if LIBCURL_VERSION_NUM >= 0x074d00
    case CURLE_SSL_CLIENTCERT:
#endif
#if LIBCURL_VERSION_NUM >= 0x080800
    case CURLE_ECH_REQUIRED:
#endif
        return true;
    default:
        return false;
    }
}

string sanitizeDetail(string_view detail) {
    string out;
    bool space = false;
    for (unsigned char c : detail) {
        if (c <= 0x20 || c >= 0x7f) {
            space = !out.empty();
            continue;
        }
        if (space) out += ' ';
        if (out.size() == 300) break;
        out += c;
        if (out.size() == 300) break;
        space = false;
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

string safeDetail(const char* buffer, CURLcode code, const Request& req) {
    string detail(buffer);
    if (detail.empty()) return curl_easy_strerror(code);
    // Drop diagnostics that echo secrets, including a value cut off by curl's buffer.
    auto contains = [&](string_view secret) {
        if (secret.empty()) return false;
        if (detail.find(secret) != string::npos) return true;
        for (size_t i = 0; i < detail.size(); ++i) {
            auto tail = string_view(detail).substr(i);
            if (tail.size() < secret.size() && secret.substr(0, tail.size()) == tail) return true;
        }
        return false;
    };
    bool sensitive = contains(req.body) || contains(req.contentType);
    for (const auto& h : req.headers) sensitive = sensitive || contains(h.second);
    size_t query = req.url.find('?');
    if (query != string::npos) {
        auto rest = string_view(req.url).substr(query + 1);
        sensitive = sensitive || contains(rest);
        while (!rest.empty()) {
            size_t end = min(rest.find('&'), rest.size());
            auto field = rest.substr(0, end);
            size_t eq = field.find('=');
            sensitive = sensitive || contains(field) ||
                        (eq != string_view::npos && contains(field.substr(eq + 1)));
            if (end == rest.size()) break;
            rest.remove_prefix(end + 1);
        }
    }
    if (sensitive || detail.find('?') != string::npos) return curl_easy_strerror(code);
    return sanitizeDetail(detail);
}

string curlError(CURLcode code, const char* buffer, const Request& req, const Policy& policy) {
    string detail = safeDetail(buffer, code, req);
    if (tlsError(code)) return "TLS verification failed: " + detail;
    if (code == CURLE_OPERATION_TIMEDOUT) return "timed out after " + to_string(policy.totalTimeoutMs) + " ms";
    if (code == CURLE_COULDNT_CONNECT || code == CURLE_COULDNT_RESOLVE_HOST || code == CURLE_COULDNT_RESOLVE_PROXY)
        return "could not connect: " + detail;
    return string(curl_easy_strerror(code)) + ": " + detail;
}

}  // namespace

bool isHttpsUrl(string_view url) {
    string_view host;
    unsigned port;
    return parseUrl(url, host, port);
}

string originOf(string_view url) {
    string_view host;
    unsigned port;
    if (!parseUrl(url, host, port)) return "";
    string origin = "https://";
    for (char c : host) origin += lowerAscii(c);
    if (port != 443) origin += ":" + to_string(port);
    return origin;
}

Response fetch(const Request& req, const Policy& policy) {
    Response response;
    if (!isHttpsUrl(req.url)) {
        response.error = "only https URLs are allowed";
        return response;
    }
    if (req.method != "GET" && req.method != "POST") {
        response.error = "unsupported method";
        return response;
    }
    for (const auto& h : req.headers) {
        if (!tcx::curl::detail::validHeaderName(h.first) || !tcx::curl::detail::validHeaderValue(h.second)) {
            response.error = "invalid header";
            return response;
        }
    }
    if (!tcx::curl::detail::validHeaderValue(req.contentType)) {
        response.error = "invalid header";
        return response;
    }
    if (policy.connectTimeoutMs <= 0 || policy.totalTimeoutMs <= 0 ||
            policy.maxResponseBytes > static_cast<size_t>(numeric_limits<curl_off_t>::max()) ||
            req.body.size() > static_cast<size_t>(numeric_limits<curl_off_t>::max()) ||
            policy.caFile.find('\0') != string::npos) {
        response.error = "invalid HTTPS policy";
        return response;
    }

    tcx::curl::detail::ensureCurlInit();
    char errorBuffer[CURL_ERROR_SIZE] = {};
    Transfer transfer{response, policy.maxResponseBytes};
    unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
    unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
    if (!handle) {
        response.error = "could not initialize HTTPS client";
        return response;
    }
    auto addHeader = [&](const string& line) {
        auto* list = curl_slist_append(headers.get(), line.c_str());
        if (!list) {
            response.error = "could not allocate request headers";
            return false;
        }
        headers.release();
        headers.reset(list);
        return true;
    };
    for (const auto& h : req.headers) {
        // Curl uses a semicolon to send an explicitly empty header value.
        if (!addHeader(h.first + (h.second.empty() ? ";" : ": " + h.second))) return response;
    }
    if (req.method == "POST" && !req.contentType.empty() && !addHeader("Content-Type: " + req.contentType))
        return response;

    CURLcode setup = CURLE_OK;
    auto set = [&](CURLoption option, auto value) {
        if (setup == CURLE_OK) setup = curl_easy_setopt(handle.get(), option, value);
    };
    set(CURLOPT_ERRORBUFFER, errorBuffer);
    set(CURLOPT_URL, req.url.c_str());
#if LIBCURL_VERSION_NUM >= 0x075500
    set(CURLOPT_PROTOCOLS_STR, "https");
    set(CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
    set(CURLOPT_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
    set(CURLOPT_REDIR_PROTOCOLS, static_cast<long>(CURLPROTO_HTTPS));
#endif
    set(CURLOPT_FOLLOWLOCATION, 0L);
    set(CURLOPT_PROXY, "");
    set(CURLOPT_NOPROXY, "*");
    set(CURLOPT_SSL_VERIFYPEER, 1L);
    set(CURLOPT_SSL_VERIFYHOST, 2L);
    set(CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
    long sslOptions = tcx::curl::detail::defaultSslOptions(!policy.caFile.empty());
    if (sslOptions) set(CURLOPT_SSL_OPTIONS, sslOptions);
    if (!policy.caFile.empty()) {
        set(CURLOPT_CAINFO, policy.caFile.c_str());
        if (setup == CURLE_OK) {
            setup = curl_easy_setopt(handle.get(), CURLOPT_CAPATH, static_cast<char*>(nullptr));
            if (setup == CURLE_NOT_BUILT_IN || setup == CURLE_UNKNOWN_OPTION) setup = CURLE_OK;
        }
    }
    set(CURLOPT_CONNECTTIMEOUT_MS, policy.connectTimeoutMs);
    set(CURLOPT_TIMEOUT_MS, policy.totalTimeoutMs);
    set(CURLOPT_NOSIGNAL, 1L);
    set(CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(policy.maxResponseBytes));
    set(CURLOPT_HTTP_CONTENT_DECODING, 0L);
    set(CURLOPT_USERAGENT, "anchorbolt-server");
    set(CURLOPT_HTTPHEADER, headers.get());
    set(CURLOPT_WRITEFUNCTION, &writeBody);
    set(CURLOPT_WRITEDATA, &transfer);
    set(CURLOPT_HEADERFUNCTION, &readHeader);
    set(CURLOPT_HEADERDATA, &transfer);
    if (req.method == "POST") {
        set(CURLOPT_POST, 1L);
        set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(req.body.size()));
        set(CURLOPT_POSTFIELDS, req.body.c_str());
    } else {
        set(CURLOPT_HTTPGET, 1L);
    }
    if (setup != CURLE_OK) {
        response.error = curlError(setup, errorBuffer, req, policy);
        return response;
    }
    CURLcode result = curl_easy_perform(handle.get());
    curl_easy_getinfo(handle.get(), CURLINFO_RESPONSE_CODE, &response.status);
    if (transfer.tooLarge || result == CURLE_FILESIZE_EXCEEDED) {
        response.error = "response larger than " + to_string(policy.maxResponseBytes) + " bytes";
    } else if (transfer.callbackFailed) {
        response.error = "could not store response metadata or body";
    } else if (result != CURLE_OK) {
        response.error = curlError(result, errorBuffer, req, policy);
    } else if (response.status >= 300 && response.status < 400) {
        response.error = "redirect refused (HTTP " + to_string(response.status) + ")";
    } else if (response.status < 200 || response.status >= 300) {
        response.error = "HTTP " + to_string(response.status);
    } else {
        response.ok = true;
    }
    return response;
}

struct Gate::State {
    explicit State(int maximum) : max(maximum > 0 ? maximum : 0) {}
    const int max;
    atomic<int> used{0};
};

Gate::Gate(int max) : state_(make_shared<State>(max)) {}
Gate::Slot::Slot(shared_ptr<State> state) : state_(std::move(state)) {}
Gate::Slot::~Slot() {
    if (state_) state_->used.fetch_sub(1, memory_order_relaxed);
}
Gate::Slot::Slot(Slot&& other) noexcept : state_(std::move(other.state_)) {}
Gate::Slot& Gate::Slot::operator=(Slot&& other) noexcept {
    if (this != &other) {
        if (state_) state_->used.fetch_sub(1, memory_order_relaxed);
        state_ = std::move(other.state_);
    }
    return *this;
}

Gate::Slot Gate::tryEnter() {
    int used = state_->used.load(memory_order_relaxed);
    while (used < state_->max) {
        if (state_->used.compare_exchange_weak(used, used + 1, memory_order_relaxed)) return Slot(state_);
    }
    return Slot();
}

int Gate::inUse() const { return state_->used.load(memory_order_relaxed); }

string formEncode(string_view s) {
    constexpr char hex[] = "0123456789ABCDEF";
    string out;
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || digit(c) ||
                c == '-' || c == '_' || c == '.' || c == '~') {
            out += c;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

string base64Encode(string_view s) {
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    string out;
    size_t pos = 0;
    while (pos < s.size()) {
        unsigned a = static_cast<unsigned char>(s[pos++]);
        bool second = pos < s.size();
        unsigned b = second ? static_cast<unsigned char>(s[pos++]) : 0;
        bool third = pos < s.size();
        unsigned c = third ? static_cast<unsigned char>(s[pos++]) : 0;
        out += alphabet[a >> 2];
        out += alphabet[((a & 3) << 4) | (b >> 4)];
        out += second ? alphabet[((b & 15) << 2) | (c >> 6)] : '=';
        out += third ? alphabet[c & 63] : '=';
    }
    return out;
}

int cmdSelftest(const vector<string>& args) {
    if (!args.empty()) {
        cerr << "usage: anchorbolt-server fetch-selftest" << endl;
        return 2;
    }
    int passed = 0, failed = 0;
    auto check = [&](bool ok, const string& what) {
        if (ok) ++passed;
        else { ++failed; cerr << "FAIL " << what << endl; }
    };
    for (const string& url : {"https://a.example", "https://a.example:8443/x/y?z=1",
            "https://127.0.0.1:1/", "https://[::1]:2/p", "https://[2001:db8::1]/",
            "https://[::ffff:192.0.2.1]/", "https://A.EXAMPLE:65535?x=1", "https://a.example./"})
        check(isHttpsUrl(url), "accept " + url);
    for (const string& url : {"http://a", "HTTPS://a", "https://", "https://user@a", "https://a#f",
            "https://a b", "https://a:0", "https://a:65536", "https://a:x", "ftp://a", "https:/a",
            "https://a:", "https://a:9999999999999999999999", "https://a\\b", "https://a..b",
            "https://-a", "https://a-", "https://256.0.0.1", "https://[xyz]", "https://[:::1]",
            "https://[1::2::3]", "https://[1:2:3:4:5:6:7]", "https://::1", "https://[::1]junk",
            "https://[1:2:3:4:5:6:7:8::]", "https://%61.example", "https://[::1%25eth0]"})
        check(!isHttpsUrl(url), "refuse " + url);
    for (int c = 0; c <= 32; ++c)
        check(!isHttpsUrl(string("https://a/") + char(c)), "refuse control/space " + to_string(c));
    check(!isHttpsUrl(string("https://a/") + char(127)), "refuse DEL");
    check(originOf("https://A.Example:443/path?q=1") == "https://a.example", "default origin");
    check(originOf("https://A.Example:08443/path") == "https://a.example:8443", "port origin");
    check(originOf("https://[2001:DB8::1]:443/") == "https://[2001:db8::1]", "IPv6 origin");
    check(originOf("https://[::1]:2/p") == "https://[::1]:2", "IPv6 port origin");
    check(originOf("http://a").empty() && originOf("https://user@a").empty(), "invalid origin");
    check(formEncode("AZaz09-._~") == "AZaz09-._~", "unreserved form bytes");
    check(formEncode(" +&=/") == "%20%2B%26%3D%2F", "reserved form bytes");
    check(formEncode(string("\xc3\xa9\0\xff", 4)) == "%C3%A9%00%FF", "binary form bytes");
    const vector<pair<string, string>> vectors = {{"", ""}, {"f", "Zg=="}, {"fo", "Zm8="},
        {"foo", "Zm9v"}, {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"},
        {string("\xfb\xff\0", 3), "+/8A"}};
    for (size_t i = 0; i < vectors.size(); ++i)
        check(base64Encode(vectors[i].first) == vectors[i].second, "base64 vector " + to_string(i));
    Gate gate(2);
    {
        auto first = gate.tryEnter();
        auto second = gate.tryEnter();
        auto third = gate.tryEnter();
        check(first && second && !third && gate.inUse() == 2, "gate capacity");
        first = Gate::Slot();
        third = gate.tryEnter();
        check(third && gate.inUse() == 2, "gate release and reacquire");
        Gate::Slot moved(std::move(third));
        check(moved && !third && gate.inUse() == 2, "gate move construction");
        moved = std::move(second);
        check(moved && !second && gate.inUse() == 1, "gate move assignment releases slot");
    }
    check(gate.inUse() == 0, "gate scope release");
    check(!Gate(0).tryEnter() && !Gate(-1).tryEnter(), "closed gates");
    Gate::Slot survivor;
    { Gate temporary(1); survivor = temporary.tryEnter(); }
    check(bool(survivor), "slot can outlive gate");
    survivor = Gate::Slot();

    Request req;
    req.url = "http://127.0.0.1:1/";
    auto response = fetch(req, Policy{});
    check(!response.ok && response.status == 0 && response.error == "only https URLs are allowed", "refuse HTTP without I/O");
    req.url = "https://127.0.0.1:1/";
    req.method = "PUT";
    response = fetch(req, Policy{});
    check(!response.ok && response.status == 0 && response.error == "unsupported method", "refuse PUT without I/O");
    req.method = "POST";
    for (const auto& header : vector<pair<string, string>>{{"Bad\rName", "x"}, {"X-Test", "x\ny"},
            {"X-Test", string("x\0y", 3)}, {"", "x"}, {"Bad:Name", "x"}}) {
        req.headers = {header};
        check(fetch(req, Policy{}).error == "invalid header", "refuse invalid header without I/O");
    }
    req.headers.clear();
    req.contentType = "text/plain\r\nInjected: x";
    check(fetch(req, Policy{}).error == "invalid header", "refuse invalid content type without I/O");

    Response captured;
    Transfer transfer{captured, 3};
    char body[] = "abcd";
    check(writeBody(body, 1, 3, &transfer) == 3 && captured.body == "abc", "body at limit");
    check(writeBody(body, 1, 1, &transfer) == 0 && transfer.tooLarge && captured.body == "abc", "body over limit");
    auto header = [&](string line) { return readHeader(line.data(), 1, line.size(), &transfer); };
    header("HTTP/1.1 103 Early Hints\r\n");
    header("Content-Type: interim\r\n");
    header("HTTP/1.1 200 OK\r\n");
    check(captured.contentType.empty(), "discard interim content type");
    header("cOnTeNt-TyPe: application/json \r\n");
    header("\r\n");
    header("Content-Type: trailer\r\n");
    check(captured.contentType == "application/json", "final content type ignores trailers");
    header("HTTP/1.1 200 OK\r\n");
    check(header("Content-Type: " + string(1025, 'x') + "\r\n") == 0, "bounded content type");
    req.url = "https://a/?code=secret";
    req.body = "private-body";
    req.contentType.clear();
    req.headers = {{"Authorization", "Basic private"}};
    for (const char* detail : {"URL https://a/?code=secret", "echo private-body", "echo Basic private", "echo Basic priv"})
        check(safeDetail(detail, CURLE_RECV_ERROR, req) == curl_easy_strerror(CURLE_RECV_ERROR), "redact diagnostic");
    check(sanitizeDetail("bad \xc3\xa9\xff cert \xe3\x81\x82") == "bad cert", "non-ASCII diagnostic bytes");
    check(sanitizeDetail(" \r\nbad\r\n\t  cert\t\r\n ") == "bad cert", "collapse diagnostic whitespace");
    check(sanitizeDetail(" \xff\r\n\t ").empty(), "empty sanitized diagnostic");
    check(sanitizeDetail(string(301, 'x')) == string(300, 'x'), "bounded diagnostic");
    check(sanitizeDetail(string(299, 'x') + "  next") == string(299, 'x'), "trim diagnostic cut at space");
    check(curlError(CURLE_PEER_FAILED_VERIFICATION, "bad cert\r\nnext", req, Policy{}) ==
          "TLS verification failed: bad cert next", "one-line TLS diagnostic");
    check(curlError(CURLE_OPERATION_TIMEDOUT, "", req, Policy{}) == "timed out after 5000 ms", "timeout diagnostic");
    cout << "fetch-selftest: " << passed << " passed, " << failed << " failed" << endl;
    return failed ? 1 : 0;
}

}  // namespace httpsfetch
