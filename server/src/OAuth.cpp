#include "OAuth.h"
#include "DashboardFiles.h"
#include "LogThrottle.h"
#include "HttpAuth.h"
#include "FileStamp.h"
#include "RegistryLock.h"
#include "Sha.h"
#include "common/FileUtil.h"
#include "common/JsonSafe.h"
#include "common/Secret.h"

#include <TrussC.h>
#include <impl/httplib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <thread>

using namespace std;
using namespace tc;
namespace fs = std::filesystem;

namespace {

constexpr const char* kScopeRead    = "fleet:read";
constexpr const char* kScopeOperate = "fleet:operate";
constexpr const char* kScopesAll    = "fleet:read fleet:operate";
constexpr const char* kMetadataPath = "/.well-known/oauth-protected-resource/mcp";

constexpr size_t kMaxBody         = 16 * 1024;   // every OAuth request body
constexpr size_t kMaxRedirects    = 5;
constexpr size_t kMaxUriLen       = 512;
constexpr size_t kMaxNameChars    = 64;
constexpr size_t kMaxStateLen     = 2048;
constexpr size_t kMaxPendingCodes = 8;      // per operator; the oldest go first
constexpr size_t kMaxUsedCodes    = 32;     // per operator, kept to catch a second use
constexpr size_t kMaxGrants       = 32;     // per operator; the least recently used go first
constexpr size_t kMaxAccessTokens = 128;    // per grant; the first issued go first
constexpr size_t kMaxReplaced     = 32;     // refresh tokens a grant replaces within the grace
constexpr int    kRegisterLimit   = 20;     // new clients per window, everyone together
constexpr auto   kRegisterWindow  = chrono::minutes(10);
constexpr int64_t kLastUsedEverySec = 60;   // how often lastUsed is written
constexpr int64_t kNoteRetrySec     = 5;    // after a write that failed
constexpr int64_t kUsedCodeKeepSec  = 600;  // a used code is remembered to catch its reuse
constexpr int64_t kClockUnset       = 1796083200;   // 2026-12-01; no registry is older than this

// A limit that a test may lower, never raise.
int64_t limitOf(const char* env, int64_t normal) {
    const char* v = getenv(env);
    int64_t n = v ? atoll(v) : 0;
    return n > 0 ? min(n, normal) : normal;
}
int64_t codeTtl()      { static int64_t v = limitOf("ANCHORBOLT_TEST_OAUTH_CODE_SEC", 60); return v; }
int64_t accessTtl()    { static int64_t v = limitOf("ANCHORBOLT_TEST_OAUTH_ACCESS_SEC", 3600); return v; }
int64_t refreshTtl()   { static int64_t v = limitOf("ANCHORBOLT_TEST_OAUTH_REFRESH_SEC", 30 * 24 * 3600); return v; }
int64_t refreshGrace() { static int64_t v = limitOf("ANCHORBOLT_TEST_OAUTH_GRACE_SEC", 60); return v; }
int64_t clientIdle()   { static int64_t v = limitOf("ANCHORBOLT_TEST_OAUTH_CLIENT_IDLE_SEC", 24 * 3600); return v; }
int64_t clientCap()    { static int64_t v = limitOf("ANCHORBOLT_TEST_OAUTH_CLIENT_CAP", 200); return v; }

oauth::Options g_opt;

// For what is in memory only: the codes and the registrations. Never held
// while a file is read, written or waited for.
mutex g_mutex;

int64_t nowSec() { return (int64_t)time(nullptr); }

// For what is in memory only: it does not follow a clock that is set.
int64_t steadySec() {
    return chrono::duration_cast<chrono::seconds>(chrono::steady_clock::now().time_since_epoch()).count();
}

string lower(string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

bool isHex(char c) { return isxdigit((unsigned char)c) != 0; }

string htmlEscape(const string& s) {
    string out;
    for (char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&#39;"; break;
        default: out.push_back(c);
        }
    }
    return out;
}

string urlEncode(const string& s) {
    static const char* hex = "0123456789ABCDEF";
    string out;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') out.push_back((char)c);
        else { out.push_back('%'); out.push_back(hex[c >> 4]); out.push_back(hex[c & 15]); }
    }
    return out;
}

// SHA-256 of s as base64url without padding: the PKCE S256 transform.
string s256(const string& s) {
    static const char* abc = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    string hex = sha::sha256Hex(s), out;
    uint32_t acc = 0;
    int bits = 0;
    for (char c : hex) {
        acc = (acc << 4) | (uint32_t)(c <= '9' ? c - '0' : c - 'a' + 10);
        bits += 4;
        if (bits >= 6) { bits -= 6; out.push_back(abc[(acc >> bits) & 63]); }
    }
    if (bits > 0) out.push_back(abc[(acc << (6 - bits)) & 63]);
    return out;
}

// ---- addresses --------------------------------------------------------------

// host[:port] with nothing else in it: a DNS name, an IPv4 address or a
// bracketed IPv6 address. Anything else never reaches a reply.
bool splitHostPort(const string& hp, string& host, string& port) {
    host.clear();
    port.clear();
    size_t end;
    if (!hp.empty() && hp[0] == '[') {
        end = hp.find(']');
        if (end == string::npos || end < 3) return false;
        for (size_t i = 1; i < end; ++i)
            if (!isHex(hp[i]) && hp[i] != ':' && hp[i] != '.') return false;
        ++end;
    } else {
        end = min(hp.find(':'), hp.size());
        for (size_t i = 0; i < end; ++i)
            if (!isalnum((unsigned char)hp[i]) && hp[i] != '-' && hp[i] != '.') return false;
    }
    if (end == 0 || end > 253) return false;
    host = lower(hp.substr(0, end));
    if (end == hp.size()) return true;
    if (hp[end] != ':') return false;
    port = hp.substr(end + 1);
    if (port.empty() || port.size() > 5) return false;
    for (char c : port) if (!isdigit((unsigned char)c)) return false;
    int n = stoi(port);
    return n > 0 && n <= 65535;
}

bool isLoopbackHost(const string& host) {
    return host == "localhost" || host == "127.0.0.1" || host == "[::1]";
}

struct RedirectUri {
    string scheme, host, port, rest;   // rest = path and query
    bool loopback = false;
    string shown() const { return host + (port.empty() ? "" : ":" + port); }
};

// https anywhere, http only on this computer; no fragment, no userinfo, and
// no character that two URL parsers could read differently.
bool parseRedirectUri(const string& uri, RedirectUri& out) {
    if (uri.empty() || uri.size() > kMaxUriLen) return false;
    for (unsigned char c : uri)
        if (c <= 0x20 || c >= 0x7f || strchr("\"<>\\^`{|}#", c)) return false;
    size_t start;
    if (uri.rfind("https://", 0) == 0)     { out.scheme = "https"; start = 8; }
    else if (uri.rfind("http://", 0) == 0) { out.scheme = "http";  start = 7; }
    else return false;
    size_t end = min(uri.find_first_of("/?", start), uri.size());
    // splitHostPort refuses '@', so userinfo cannot get through.
    if (!splitHostPort(uri.substr(start, end - start), out.host, out.port)) return false;
    out.rest = uri.substr(end);
    out.loopback = isLoopbackHost(out.host);
    return out.scheme == "https" || out.loopback;
}

// Exact match, except that a loopback http URI may use any port: a desktop
// client listens on a free port it picks each time (RFC 8252, 7.3).
bool redirectMatches(const string& registered, const string& asked) {
    if (registered == asked) return true;
    RedirectUri a, b;
    if (!parseRedirectUri(registered, a) || !parseRedirectUri(asked, b)) return false;
    return a.scheme == "http" && b.scheme == "http" && a.loopback && b.loopback &&
           a.host == b.host && a.rest == b.rest;
}

// An origin as browsers write it: without the port when it is the scheme's own.
string originOf(const string& scheme, const string& host, const string& port) {
    int n = port.empty() ? 0 : stoi(port);
    if (n == 0 || n == (scheme == "https" ? 443 : 80)) return scheme + "://" + host;
    return scheme + "://" + host + ":" + to_string(n);
}

// Our own address for this request, or "" when OAuth is not offered on it:
// tokens must not travel in the clear, so it is https, or http that never
// leaves this computer.
string baseOf(const httplib::Request& req) {
    if (!g_opt.publicUrl.empty()) return g_opt.publicUrl;
    string scheme = oauth::requestScheme(req), host, port;
    if (!splitHostPort(req.get_header_value("Host"), host, port)) return "";
    if (scheme != "https" && !isLoopbackHost(host)) return "";
    return originOf(scheme, host, port);
}

// Offered = the address is fit for it and the server asks for a login at all.
string offeredBase(const httplib::Request& req) {
    if (g_opt.dataDir.empty() || !token::signInRequired(g_opt.dataDir)) return "";
    return baseOf(req);
}

// ---- registry (state/oauth.json) --------------------------------------------

fs::path registryPath(const string& dataDir) { return fs::path(dataDir) / "state" / "oauth.json"; }
fs::path lockPath(const string& dataDir)     { return fs::path(dataDir) / "state" / "oauth.lock"; }

// False = the file is there but cannot be trusted: every token is refused and
// nothing is written over it. A missing file is an empty registry.
bool loadRegistry(const string& dataDir, Json& out) {
    out = Json{{"clients", Json::object()}, {"grants", Json::object()}};
    fs::path path = registryPath(dataDir);
    error_code ec;
    auto status = fs::symlink_status(path, ec);
    if (status.type() == fs::file_type::not_found && (!ec || ec == errc::no_such_file_or_directory)) return true;
    string data;
    auto read = token::readRegistryFile(path, numeric_limits<size_t>::max(), data);
    Json j = read == fileutil::ReadResult::Ok ? jsafe::parse(data) : Json();
    auto isMap = [&](const char* key) {
        auto it = j.find(key);
        if (it == j.end() || !it->is_object()) return false;
        for (auto& e : *it) if (!e.is_object()) return false;
        return true;
    };
    if (!j.is_object() || !isMap("clients") || !isMap("grants")) {
        if (auto count = registryLogThrottle().record(path.string()))
            logError("anchorbolt") << "cannot read " << path.string() << " - OAuth tokens are refused"
                                  << LogThrottle::countNote(count);
        return false;
    }
    out = std::move(j);
    return true;
}

// The same for a reader, parsed again only when the file changed; null when it
// cannot be trusted. Every /mcp call of an AI client comes through here. The
// stamp is taken before the read, so a write in between only costs one more read.
mutex g_viewMutex;
struct { string dataDir; FileStamp stamp; shared_ptr<const Json> reg; } g_view;   // g_viewMutex

shared_ptr<const Json> registryView(const string& dataDir) {
    lock_guard<mutex> lock(g_viewMutex);
    FileStamp stamp = stampOf(registryPath(dataDir));
    if (g_view.reg && g_view.dataDir == dataDir && g_view.stamp.exists && g_view.stamp == stamp) return g_view.reg;
    g_view.reg = nullptr;
    Json reg;
    if (!loadRegistry(dataDir, reg)) return nullptr;
    g_view.dataDir = dataDir;
    g_view.stamp = stamp;
    g_view.reg = make_shared<const Json>(std::move(reg));
    return g_view.reg;
}

RegistryLock::Gate g_gate;   // state/oauth.lock

// The operator a grant belongs to, when they still exist and are still the
// one who gave it (operatorId: not a later operator with the same name).
// *unknown is set when operators.json is missing or cannot be read: the grant is
// then of no use, but not over either.
optional<token::Operator> grantOwner(const string& dataDir, const Json& g, bool* unknown = nullptr,
                                     bool* unreadable = nullptr) {
    auto op = token::operatorNamed(dataDir, jsafe::str(g, "operator"), unknown, unreadable);
    if (!op || op->id.empty() || op->id != jsafe::str(g, "operatorId")) return nullopt;
    return op;
}

// Whether a refresh token was replaced a moment ago and still works. The clock
// has whole seconds, so the grace is never shorter than it says.
bool inGrace(const Json& t, int64_t now) {
    return t.contains("used") && now - jsafe::i64(t, "used") <= refreshGrace();
}

bool grantExpired(const Json& g, int64_t now) {
    for (auto& t : jsafe::object(g, "refreshTokens"))
        if (!t.contains("used") && now < jsafe::i64(t, "expires")) return false;
    for (auto& t : jsafe::object(g, "accessTokens"))
        if (now < jsafe::i64(t, "expires")) return false;
    return true;
}

// Bring the times of a registry that lie in the future (the clock was ahead when
// they were written, and has been set back) to the latest that `now` allows.
// Returns true when something changed.
bool clampTimes(Json& reg, int64_t now) {
    // A machine without a clock battery starts in the past until it has asked the
    // network. Clamped to that, every login would be over a moment later.
    if (now < kClockUnset) return false;
    bool changed = false;
    auto clamp = [&](Json& j, const char* key, int64_t latest) {
        if (jsafe::i64(j, key) <= latest) return;
        j[key] = latest;
        changed = true;
    };
    for (auto& c : reg["clients"])
        for (const char* key : {"created", "idleSince"}) clamp(c, key, now);
    for (auto& g : reg["grants"]) {
        for (const char* key : {"created", "lastUsed"}) clamp(g, key, now);
        for (auto& t : g["accessTokens"]) clamp(t, "expires", now + accessTtl());
        for (auto& t : g["refreshTokens"]) {
            clamp(t, "expires", now + refreshTtl());
            clamp(t, "used", now);
        }
    }
    return changed;
}

// Drop what is dead: expired tokens, grants that are over or whose operator is
// gone, and clients that have had no grant for a day (the oldest of those also
// go when there are too many). A client with a grant always stays. Returns
// true when something changed. `keepClient` is spared by the cap.
bool prune(const string& dataDir, Json& reg, const string& keepClient = "") {
    int64_t now = nowSec();
    bool changed = false;
    set<string> inUse;
    Json& clients = reg["clients"];
    Json& grants = reg["grants"];
    for (auto it = grants.begin(); it != grants.end();) {
        Json& g = *it;
        for (const char* key : {"accessTokens", "refreshTokens"}) {
            if (!g.contains(key) || !g[key].is_object()) g[key] = Json::object();
            Json& m = g[key];
            for (auto t = m.begin(); t != m.end();) {
                // A replaced refresh token is known by its MAC once its grace is over.
                bool replaced = t->contains("used");
                if (replaced ? !inGrace(*t, now) : now >= jsafe::i64(*t, "expires")) { t = m.erase(t); changed = true; }
                else ++t;
            }
        }
        bool unknown = false;
        bool owned = grantOwner(dataDir, g, &unknown).has_value();
        string client = jsafe::str(g, "client");
        if (grantExpired(g, now) || (!owned && !unknown)) {
            // The day a client is kept without a grant starts here.
            if (clients.contains(client)) clients[client]["idleSince"] = now;
            it = grants.erase(it);
            changed = true;
        } else {
            inUse.insert(client);
            ++it;
        }
    }
    changed = clampTimes(reg, now) || changed;
    vector<pair<int64_t, string>> idle;
    for (auto it = clients.begin(); it != clients.end();) {
        if (inUse.count(it.key())) { ++it; continue; }
        int64_t since = max(jsafe::i64(*it, "created"), jsafe::i64(*it, "idleSince"));
        if (now - since >= clientIdle()) { it = clients.erase(it); changed = true; continue; }
        if (it.key() != keepClient) idle.push_back({since, it.key()});
        ++it;
    }
    size_t cap = (size_t)clientCap() - (keepClient.empty() ? 0 : 1);
    if (idle.size() > cap) {
        sort(idle.begin(), idle.end());
        for (size_t i = 0; i + cap < idle.size(); ++i) clients.erase(idle[i].second);
        changed = true;
    }
    return changed;
}

// What to log once a change is saved.
using Notes = vector<string>;

void logNotes(const Notes& notes) {
    for (auto& n : notes) logNotice("anchorbolt") << n;
}

void eraseGrant(Json& reg, const string& id, const string& why, Notes& notes) {
    Json& grants = reg["grants"];
    auto it = grants.find(id);
    if (it == grants.end()) return;
    string client = jsafe::str(*it, "client");
    notes.push_back("AI client '" + token::plainName(jsafe::str(*it, "clientName")) + "' of " +
                    jsafe::str(*it, "operator") + " disconnected (" + why + ")");
    if (reg["clients"].contains(client)) reg["clients"][client]["idleSince"] = nowSec();
    grants.erase(it);
}

// Grants that must end because a code or token of theirs was copied, by id with
// the reason. They work no more from the moment they are in here; each change
// of the registry takes them out of the file, and a save that failed leaves
// them for the next one.
map<string, string> g_condemned;   // g_mutex

void condemn(const string& id, const string& why) {
    lock_guard<mutex> lock(g_mutex);
    g_condemned.emplace(id, why);
}

bool condemned(const string& id) {
    lock_guard<mutex> lock(g_mutex);
    return g_condemned.count(id) > 0;
}

// Load, change, save, under the lock that serve and the CLI share. `change`
// returns true when there is something to write. DurableEnd also fails when
// the rename is visible but its directory flush failed. With `wait` false it
// gives up at once when the lock is taken. Startup repair skips housekeeping
// so unrelated grants and clients stay as they were.
template <class F>
Stored update(const string& dataDir, F change, const string& keepClient = "", bool wait = true,
              bool housekeeping = true, token::Durability durability = token::Durability::Durable,
              token::NoChange noChange = token::NoChange::CheckOwed) {
    token::resetRegistrySyncFailure();
    if (!token::createRegistryDir(fs::path(dataDir) / "state")) return Stored::Failed;
    RegistryLock lock(g_gate, lockPath(dataDir), wait);
    if (lock.state() != Stored::Ok) {
        if (wait || lock.state() != Stored::Busy)
            logError("anchorbolt") << lock.problem();
        return lock.state();
    }
    Json reg;
    if (!loadRegistry(dataDir, reg)) return Stored::Failed;
    bool credentialEnd = durability == token::Durability::DurableEnd && noChange == token::NoChange::CheckOwed;
    bool changed = credentialEnd && change(reg);
    if (credentialEnd && !changed)
        return token::syncRegistryDirectory(registryPath(dataDir), noChange) ? Stored::Ok : Stored::Failed;
    map<string, string> ending;
    {
        lock_guard<mutex> memory(g_mutex);
        ending = g_condemned;
    }
    Notes notes;
    for (auto& [id, why] : ending) eraseGrant(reg, id, why, notes);
    changed = (credentialEnd ? changed : change(reg)) || !notes.empty();
    if (housekeeping) changed = prune(dataDir, reg, keepClient) || changed;
    auto path = registryPath(dataDir);
    bool flushed = true;
    if (changed) {
        auto owed = token::registryDirectorySyncOwed(path);
        bool synced;
        if (!fileutil::writeOwnerOnly(path, reg.dump(2) + "\n", true, &synced)) {
            logError("anchorbolt") << "cannot write " << path.string();
            return Stored::Failed;
        }
        flushed = token::syncRegistryDirectory(path, owed, synced);
    } else if (durability == token::Durability::DurableEnd) flushed = token::syncRegistryDirectory(path, noChange);
    if (changed) {
        lock_guard<mutex> view(g_viewMutex);
        g_view.reg = nullptr;   // belt and braces: the stamp changes too
    }
    if (!flushed && durability == token::Durability::DurableEnd) return Stored::Failed;
    logNotes(notes);
    lock_guard<mutex> memory(g_mutex);
    for (auto& [id, why] : ending) g_condemned.erase(id);
    return Stored::Ok;
}

// A change that nobody waits for: it gives up at once when the lock is taken, and
// after a write that failed (a full disk) the next one is tried a little later,
// not with every request.
template <class F>
void updateNote(const string& dataDir, F change) {
    static atomic<int64_t> quietUntil{0};   // steadySec
    int64_t now = steadySec();
    int64_t until = quietUntil;
    if (now < until) return;
    // Only one of the requests that come at once tries.
    if (until != 0 && !quietUntil.compare_exchange_strong(until, now + kNoteRetrySec)) return;
    Stored saved = update(dataDir, change, "", false);
    if (saved == Stored::Failed) quietUntil = now + kNoteRetrySec;
    else if (saved == Stored::Ok) quietUntil = 0;
}

// ---- authorization codes (memory only) --------------------------------------

struct Code {
    string clientId, redirectUri, challenge;
    string operatorName, operatorId, access;
    int64_t expires = 0;        // steadySec
    int64_t seq = 0;            // later codes have a higher one
    bool used = false;
    bool reused = false;        // someone came with it a second time
    bool done = false;          // the first use has ended
    string grantId;             // the grant its first use makes
};
map<string, Code> g_codes;      // sha256(code) -> code; g_mutex

deque<chrono::steady_clock::time_point> g_registrations;   // g_mutex

// ---- request and reply helpers ----------------------------------------------

void noStore(httplib::Response& res) {
    res.set_header("Cache-Control", "no-store");
    res.set_header("Pragma", "no-cache");
}

void replyJson(httplib::Response& res, const Json& j, int status = 200) {
    res.status = status;
    res.set_content(j.dump(-1, ' ', false, Json::error_handler_t::replace), "application/json");
}

// RFC 6749 5.2 / RFC 7591 3.2.2 error body.
void replyError(httplib::Response& res, int status, const string& code, const string& text) {
    replyJson(res, Json{{"error", code}, {"error_description", text}}, status);
}

// The reply when a change of the registry was not stored.
void replyNotStored(httplib::Response& res, Stored how, const string& what) {
    if (how == Stored::Busy) {
        res.set_header("Retry-After", "5");
        replyError(res, 503, "temporarily_unavailable", what + ": the registry is busy, try again");
    } else {
        replyError(res, 500, "server_error", what);
    }
}

// Not invalid_grant: that ends the login in the client, and the operator may
// still be there when operators.json is back.
void replyNoOperators(httplib::Response& res) {
    res.set_header("Retry-After", "30");
    replyError(res, 503, "temporarily_unavailable", "the operator registry is missing or cannot be read");
}

bool contentTypeIs(const httplib::Request& req, const string& want) {
    string ct = lower(req.get_header_value("Content-Type"));
    return ct.compare(0, want.size(), want) == 0 &&
           (ct.size() == want.size() || ct[want.size()] == ';' || ct[want.size()] == ' ');
}

// Read a body of at most kMaxBody bytes; the rest of a bigger one is not read.
bool readBody(const httplib::ContentReader& reader, httplib::Response& res, string& body) {
    bool tooBig = false;
    bool ok = reader([&](const char* data, size_t n) {
        if (body.size() + n > kMaxBody) { tooBig = true; return false; }
        body.append(data, n);
        return true;
    });
    if (tooBig) { replyError(res, 413, "invalid_request", "request body too large"); return false; }
    if (!ok)    { replyError(res, 400, "invalid_request", "could not read the request body"); return false; }
    return true;
}

using Params = map<string, string>;

// application/x-www-form-urlencoded. A parameter given twice or broken
// escaping is an error (RFC 6749 3.2).
bool parseForm(const string& body, Params& out) {
    auto decode = [](const string& s, string& v) {
        v.clear();
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '+') v.push_back(' ');
            else if (s[i] != '%') v.push_back(s[i]);
            else {
                if (i + 2 >= s.size() || !isHex(s[i + 1]) || !isHex(s[i + 2])) return false;
                v.push_back((char)stoi(s.substr(i + 1, 2), nullptr, 16));
                i += 2;
            }
        }
        return true;
    };
    size_t pos = 0;
    while (pos < body.size()) {
        size_t end = min(body.find('&', pos), body.size());
        string kv = body.substr(pos, end - pos), key, value;
        pos = end + 1;
        if (kv.empty()) continue;
        size_t eq = min(kv.find('='), kv.size());
        if (!decode(kv.substr(0, eq), key)) return false;
        if (!decode(eq < kv.size() ? kv.substr(eq + 1) : "", value)) return false;
        if (!out.emplace(key, value).second) return false;
    }
    return true;
}

string param(const Params& p, const char* key) {
    auto it = p.find(key);
    return it == p.end() ? "" : it->second;
}

// A client's own name for itself, made safe to show on one line: control
// characters and the invisible ones that reorder or hide text are dropped.
string cleanName(const string& s) {
    string out = token::plainText(s);
    size_t chars = 0, i = 0;
    for (; i < out.size(); ++i)
        if (((unsigned char)out[i] & 0xc0) != 0x80 && ++chars > kMaxNameChars) break;
    out.resize(i);
    while (!out.empty() && out.back() == ' ') out.pop_back();
    out.erase(0, min(out.find_first_not_of(' '), out.size()));
    return out.empty() ? "unnamed client" : out;
}

string accessScope(const string& access) { return access == "operate" ? kScopesAll : kScopeRead; }

// The access a scope string asks for: "" = none of ours. Scopes we do not
// know are ignored (RFC 6749 3.3).
string scopeAccess(const string& scope) {
    if (scope.find_first_not_of(' ') == string::npos) return "operate";   // none named: all of them
    string got;
    size_t pos = 0;
    while (pos <= scope.size()) {
        size_t end = min(scope.find(' ', pos), scope.size());
        string s = scope.substr(pos, end - pos);
        pos = end + 1;
        if (s == kScopeOperate) got = "operate";
        else if (s == kScopeRead && got.empty()) got = "read";
    }
    return got;
}

bool resourceOk(const string& resource, const string& base) {
    return resource.empty() || resource == base || resource == base + "/" || resource == base + "/mcp";
}

// The dashboard session behind a request. Only a real login counts: a share
// link, and an operator token put into the cookie by hand, do not.
optional<token::Operator> sessionOf(const httplib::Request& req, httplib::Response& res) {
    string tok = g_opt.loginCookie ? g_opt.loginCookie(req) : "";
    if (tok.rfind("os-", 0) != 0) tok.clear();
    bool unreadable = false;
    auto op = token::verifyOperator(g_opt.dataDir, tok, &unreadable);
    if (unreadable) {
        res.status = 500;
        res.set_content("the operator registry cannot be read", "text/plain");
    }
    return op;
}

// A state-changing request from a page of another site carries that site's
// Origin. (The JSON content type already keeps plain forms out.)
bool sameOrigin(const httplib::Request& req, const string& base) {
    string origin = lower(req.get_header_value("Origin"));
    if (origin.empty() || origin == base) return true;
    return origin == oauth::requestScheme(req) + "://" + lower(req.get_header_value("Host"));
}

// ---- authorization request --------------------------------------------------

struct AuthRequest {
    string page;             // set: show this problem, never redirect
    string error, errorText; // set: redirect back with this error
    string clientId, clientName, redirectUri, state, challenge;
    string maxAccess;        // what the client asked for: "read" | "operate"
    RedirectUri target;
};

// `twice` holds the names of parameters that came more than once.
AuthRequest checkAuthRequest(const Params& p, const set<string>& twice, const string& base) {
    AuthRequest r;
    // The client and where the answer goes come first: until both are known to
    // be registered, nothing is sent to the address in the request.
    if (twice.count("client_id") || twice.count("redirect_uri")) {
        r.page = "The request names the app or its address twice.";
        return r;
    }
    auto reg = registryView(g_opt.dataDir);
    if (!reg) {
        r.page = "This server cannot read its list of AI clients. Its log says why.";
        return r;
    }
    r.clientId = param(p, "client_id");
    r.redirectUri = param(p, "redirect_uri");
    auto it = (*reg)["clients"].find(r.clientId);
    if (r.clientId.empty() || it == (*reg)["clients"].end()) {
        r.page = "This server does not know the app that sent you here. It may have been removed: "
                 "in the app, sign out of this server, or remove the connection, then connect again.";
        return r;
    }
    bool registered = false;
    for (auto& u : jsafe::array(*it, "redirect_uris"))
        if (u.is_string() && redirectMatches(u.get<string>(), r.redirectUri)) registered = true;
    if (!registered || !parseRedirectUri(r.redirectUri, r.target)) {
        r.page = "The app asked to be answered at an address it did not register.";
        return r;
    }
    r.clientName = jsafe::str(*it, "name", "unnamed client");
    r.state = param(p, "state");

    auto fail = [&](const char* code, const char* text) { r.error = code; r.errorText = text; };
    if (r.state.size() > kMaxStateLen) { r.state.clear(); fail("invalid_request", "state is too long"); return r; }
    if (!twice.empty()) { fail("invalid_request", "a parameter is given twice"); return r; }
    if (param(p, "response_type") != "code") { fail("unsupported_response_type", "response_type must be code"); return r; }
    r.challenge = param(p, "code_challenge");
    if (r.challenge.empty() || param(p, "code_challenge_method") != "S256") {
        fail("invalid_request", "PKCE with code_challenge_method S256 is required");
        return r;
    }
    bool wellFormed = r.challenge.size() == 43;
    for (unsigned char c : r.challenge) wellFormed = wellFormed && (isalnum(c) || c == '-' || c == '_');
    if (!wellFormed) { fail("invalid_request", "code_challenge is not an S256 challenge"); return r; }
    if (!resourceOk(param(p, "resource"), base)) { fail("invalid_target", "resource must be this server's /mcp"); return r; }
    r.maxAccess = scopeAccess(param(p, "scope"));
    if (r.maxAccess.empty()) { fail("invalid_scope", "supported scopes: fleet:read fleet:operate"); return r; }
    return r;
}

// The redirect URI with the answer's parameters; `iss` says who answered
// (RFC 9207).
string answerUrl(const AuthRequest& r, const string& base, const Params& extra) {
    string url = r.redirectUri + (r.redirectUri.find('?') == string::npos ? "?" : "&");
    for (auto& [k, v] : extra) url += k + "=" + urlEncode(v) + "&";
    if (!r.state.empty()) url += "state=" + urlEncode(r.state) + "&";
    return url + "iss=" + urlEncode(base);
}

string errorUrl(const AuthRequest& r, const string& base) {
    return answerUrl(r, base, {{"error", r.error}, {"error_description", r.errorText}});
}

// ---- pages ------------------------------------------------------------------

const char* kPageHead = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Connect an AI client - AnchorBolt</title>
<link rel="icon" type="image/svg+xml" href="{{asset:favicon.svg}}">
<style nonce="@NONCE@">
  /* The dashboard's look (server/dashboard/dashboard.css): one monospace face,
     square corners, a dusk ground; a thing to press is a filled key. */
  :root { color-scheme: dark;
    --mono: ui-monospace, "SF Mono", Menlo, Consolas, "DejaVu Sans Mono", monospace;
    --bg: #1e252f; --inset: #151c26; --lift: #242c38; --hover: #262f3b; --key: #323c4a; --key2: #3c4858;
    --line2: #38414e; --frame: #515d6e; --text: #cad5dd; --muted: #a7b0be; --accent: #97c9e1;
    --bad: #ee8e82; --warn: #dfbd85;
    /* fixed, not color-mix(): the frame towards the text, the accent key under the pointer */
    --edge: #737f8d; --accent2: #a0cbe0; --pri: #316280; --pri2: #3e7495; }
  * { box-sizing: border-box; }
  body { margin: 0; min-height: 100vh; background: var(--bg); color: var(--text); padding: 24px 16px;
         display: flex; align-items: center; justify-content: center; font: 13px/1.5 var(--mono); }
  main { width: 100%; max-width: 460px; }
  h1 { margin: 0 0 20px; font: 600 17px/1 var(--mono); text-align: center; }
  h1::after { content: "_"; margin-left: 2px; }
  /* the thin double line of the dashboard's login and overlays */
  .box { background: var(--lift); padding: 22px 22px 18px;
         border: 1px solid var(--edge); outline: 1px solid var(--edge); outline-offset: 3px;
         box-shadow: 0 0 0 4px var(--lift), 0 24px 70px 6px rgba(0,0,0,.42); }
  .label { color: var(--muted); font-size: 12px; }
  .name { font-size: 17px; font-weight: 600; overflow-wrap: anywhere; }
  .where { margin: 14px 0; padding: 10px 12px; background: var(--inset); border: 1px solid var(--line2);
           overflow-wrap: anywhere; }
  .where b { display: block; font-size: 15px; font-weight: 600; overflow-wrap: anywhere; }
  .who { display: flex; flex-wrap: wrap; align-items: baseline; gap: 4px 10px; margin-bottom: 14px; }
  .who span { flex: 1; min-width: 180px; overflow-wrap: anywhere; }
  .link { background: none; border: none; padding: 0; color: var(--accent); font: inherit; font-size: 12px;
          cursor: pointer; }
  .link:hover { color: var(--text); }
  .choice { display: flex; gap: 10px; padding: 10px 12px; border: 1px solid var(--line2);
            margin-bottom: 8px; cursor: pointer; }
  .choice:hover { background: var(--hover); }
  /* the chosen one: the accent on its edge, as on the dashboard's picked tab */
  .choice:has(input:checked) { background: var(--inset); border-color: var(--accent);
            box-shadow: inset 3px 0 0 var(--accent); }
  .choice input { margin: 4px 0 0; flex: none; accent-color: var(--accent); }
  .choice b { display: block; font-weight: 600; }
  .note { color: var(--muted); font-size: 12px; margin: 10px 0 0; }
  .note.warn { color: var(--warn); }
  .row { display: flex; gap: 10px; margin-top: 16px; }
  .row button, .login button { flex: 1; border: 0; border-radius: 0; padding: 11px; font: 500 12px/1 var(--mono);
          cursor: pointer; background: var(--key); color: var(--text);
          box-shadow: inset 0 1px 0 var(--key2), 0 1px 0 var(--inset); }
  .row button:hover { background: var(--key2); }
  /* Sign in has one answer: the brightest surface of the page */
  .login button { background: var(--accent); color: var(--bg); font-weight: 700; box-shadow: 0 1px 0 var(--inset); }
  .login button:hover { background: var(--accent2); }
  /* Allow is marked, and no brighter than the text: the person is deciding here,
     and nobody has checked who asks */
  .row button.go { background: var(--pri); color: #e9f0f4; font-weight: 600;
          box-shadow: inset 0 1px 0 var(--pri2), 0 1px 0 var(--inset); }
  .row button.go:hover { background: var(--pri2); }
  button:disabled { opacity: .45; cursor: default; }
  .login { display: flex; flex-direction: column; gap: 12px; margin-top: 16px; }
  .login input { background: var(--inset); border: 1px solid var(--line2); border-radius: 0; color: var(--text);
          padding: 9px 12px; font: 16px/1.3 var(--mono); width: 100%; outline: none; }
  .login input::placeholder { font-size: 13px; }
  .login input:focus { border-color: var(--frame); }
  :is(button, input):focus-visible { outline: 2px solid var(--accent); outline-offset: 2px; }
  .err { color: var(--bad); font-size: 12px; text-align: center; min-height: 18px; margin-top: 10px; }
  .err.ok { color: var(--accent); }
</style>
</head>
<body><main>
<h1>AnchorBolt</h1>
<div class="box">
)HTML";

const char* kPageTail = R"HTML(</div>
</main></body>
</html>
)HTML";

const char* kLoginBody = R"HTML(<form class="login" id="login">
  <div>Sign in to choose what it may do.</div>
  <input id="tok" type="password" placeholder="operator token or 6-digit code" autocomplete="off" autofocus>
  <button>Sign in</button>
</form>
<div class="err" id="err"></div>
<script nonce="@NONCE@">
const err = document.getElementById('err');
document.getElementById('login').addEventListener('submit', async e => {
  e.preventDefault();
  const val = document.getElementById('tok').value.trim();
  if (!val) return;
  if (val.startsWith('sh-')) { err.textContent = 'a share link cannot connect an AI client'; return; }
  const code = /^\d{6}$/.test(val);
  try {
    const r = await fetch(code ? '/api/login/code' : '/api/login', { method: 'POST',
      headers: {'Content-Type': 'application/json'}, body: JSON.stringify(code ? { code: val } : { token: val }) });
    if (r.ok) location.reload();
    else err.textContent = r.status === 429 ? 'too many attempts, try later' : 'invalid token or code';
  } catch { err.textContent = 'the server did not answer'; }
});
</script>
)HTML";

const char* kConsentScript = R"HTML(<div class="err" id="err"></div>
<script nonce="@NONCE@">
const err = document.getElementById('err');
const buttons = [document.getElementById('deny'), document.getElementById('allow')];
async function answer(decision) {
  for (const b of buttons) b.disabled = true;
  err.textContent = '';
  const body = Object.fromEntries(new URLSearchParams(location.search));
  body.decision = decision;
  body.as = document.getElementById('as').dataset.name;
  body.access = document.querySelector('input[name=access]:checked').value;
  try {
    const r = await fetch('/oauth/consent', { method: 'POST',
      headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body) });
    const j = await r.json();
    if (r.ok) {
      err.classList.add('ok');
      err.textContent = 'done, returning to the app';
      location.replace(j.redirect);
      return;
    }
    if (r.status === 401 || r.status === 409) { location.reload(); return; }
    err.textContent = j.error_description || 'failed';
  } catch { err.textContent = 'the server did not answer'; }
  for (const b of buttons) b.disabled = false;
}
buttons[0].addEventListener('click', () => answer('deny'));
buttons[1].addEventListener('click', () => answer('allow'));
document.getElementById('other').addEventListener('click', async () => {
  await fetch('/api/logout', { method: 'POST' });
  location.reload();
});
</script>
)HTML";

void replyPage(httplib::Response& res, int status, const string& body) {
    string nonce = secret::mint().substr(0, 32);
    string html = kPageHead;
    const string iconMark = "{{asset:favicon.svg}}";
    html.replace(html.find(iconMark), iconMark.size(), dashboard::assetPath("favicon.svg"));
    html += body + kPageTail;
    // Request values are escaped, and '@' cannot appear in this marker's place
    // by accident: only the page's own two tags carry it.
    const string mark = "nonce=\"@NONCE@\"";
    for (size_t pos = 0; (pos = html.find(mark, pos)) != string::npos;)
        html.replace(pos, mark.size(), "nonce=\"" + nonce + "\"");
    res.status = status;
    res.set_header("X-Frame-Options", "DENY");
    res.set_header("Content-Security-Policy",
                   "default-src 'none'; img-src 'self'; connect-src 'self'; style-src 'nonce-" + nonce +
                   "'; script-src 'nonce-" + nonce +
                   "'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'");
    res.set_header("Referrer-Policy", "no-referrer");
    res.set_header("X-Content-Type-Options", "nosniff");
    noStore(res);
    res.set_content(html, "text/html; charset=utf-8");
}

string consentBody(const AuthRequest& r, const optional<token::Operator>& op) {
    string b = "<div class=\"label\">An app wants to use this fleet server. It calls itself</div>\n"
               "<div class=\"name\">" + htmlEscape(r.clientName) + "</div>\n"
               "<div class=\"label\">The app chose this name; nobody has checked it.</div>\n";
    b += r.target.loopback
        ? "<div class=\"where\"><span class=\"label\">Access goes to</span><b>an app on this computer</b>"
          "<span class=\"label\">" + htmlEscape(r.target.shown()) + "</span></div>\n"
        : "<div class=\"where\"><span class=\"label\">Access goes to</span><b>" + htmlEscape(r.target.shown()) +
          "</b><span class=\"label\">Allow only if you know this site.</span></div>\n";
    if (!op) return b + kLoginBody;

    b += "<div class=\"who\"><span id=\"as\" data-name=\"" + htmlEscape(op->name) + "\">Signed in as <b>" +
         htmlEscape(op->name) + "</b> (" + htmlEscape(op->role) + ")</span>"
         "<button class=\"link\" id=\"other\" type=\"button\">use another account</button></div>\n";
    b += "<label class=\"choice\"><input type=\"radio\" name=\"access\" value=\"read\" checked><span><b>Read only</b>"
         "<span class=\"label\">Apps, logs, events, health and screenshots that you can see.</span></span></label>\n";
    bool canOperate = token::roleRank(op->role) >= 2;
    if (canOperate && r.maxAccess == "operate") {
        b += "<label class=\"choice\"><input type=\"radio\" name=\"access\" value=\"operate\"><span><b>Read and operate</b>"
             "<span class=\"label\">Also restart apps, reboot machines and call the apps' own tools.</span></span></label>\n";
        b += g_opt.autoApprove
            ? "<p class=\"note warn\">This server runs with --auto-approve: restarts, reboots and calls that "
              "change something run at once, without anyone's approval.</p>\n"
            : "<p class=\"note\">Restarts, reboots and calls that change something still wait for approval "
              "on the dashboard, by you or another operator.</p>\n";
    } else if (!canOperate) {
        b += "<p class=\"note\">Your role is viewer, so it can only read.</p>\n";
    }
    b += "<p class=\"note\">You can end this at any time: Settings, AI clients.</p>\n"
         "<div class=\"row\"><button id=\"deny\" type=\"button\">Deny</button>"
         "<button id=\"allow\" type=\"button\" class=\"go\">Allow</button></div>\n";
    return b + kConsentScript;
}

// ---- endpoint handlers ------------------------------------------------------

void handleRegister(const httplib::Request& req, httplib::Response& res, const httplib::ContentReader& reader) {
    noStore(res);
    if (!contentTypeIs(req, "application/json")) {
        replyError(res, 415, "invalid_client_metadata", "Content-Type: application/json required");
        return;
    }
    string raw;
    if (!readBody(reader, res, raw)) return;
    Json body = jsafe::parse(raw);
    if (!body.is_object()) { replyError(res, 400, "invalid_client_metadata", "invalid JSON"); return; }
    if (body.contains("client_name") && !body["client_name"].is_string()) {
        replyError(res, 400, "invalid_client_metadata", "client_name must be a string");
        return;
    }
    const Json& uris = jsafe::array(body, "redirect_uris");
    if (uris.empty() || uris.size() > kMaxRedirects) {
        replyError(res, 400, "invalid_redirect_uri", "1 to 5 redirect_uris are required");
        return;
    }
    for (auto& u : uris) {
        RedirectUri parsed;
        if (!u.is_string() || !parseRedirectUri(u.get<string>(), parsed)) {
            replyError(res, 400, "invalid_redirect_uri",
                       "a redirect URI is https, or http on localhost, 127.0.0.1 or [::1], "
                       "without a fragment or user info");
            return;
        }
    }
    string id = "oc-" + secret::mint().substr(0, 32);
    string name = cleanName(jsafe::str(body, "client_name"));
    int64_t now = nowSec();
    {
        lock_guard<mutex> lock(g_mutex);
        // Nobody has signed in yet, so the limit is one for everyone together.
        // It counts tries: what waits for the file below is limited too.
        auto t = chrono::steady_clock::now();
        while (!g_registrations.empty() && t - g_registrations.front() >= kRegisterWindow)
            g_registrations.pop_front();
        if ((int)g_registrations.size() >= kRegisterLimit) {
            res.set_header("Retry-After", "600");
            replyError(res, 429, "temporarily_unavailable", "too many new clients, try later");
            return;
        }
        g_registrations.push_back(t);
    }
    Stored saved = update(g_opt.dataDir, [&](Json& reg) {
        reg["clients"][id] = {{"name", name}, {"redirect_uris", uris}, {"created", now}};
        return true;
    }, id);
    if (saved != Stored::Ok) { replyNotStored(res, saved, "could not store the client"); return; }
    replyJson(res, Json{{"client_id", id}, {"client_id_issued_at", now}, {"client_name", name},
                        {"redirect_uris", uris}, {"token_endpoint_auth_method", "none"},
                        {"grant_types", Json::array({"authorization_code", "refresh_token"})},
                        {"response_types", Json::array({"code"})}, {"scope", kScopesAll}}, 201);
}

void handleAuthorize(const httplib::Request& req, httplib::Response& res, const string& base) {
    Params p;
    set<string> twice;
    for (auto& [k, v] : req.params) if (!p.emplace(k, v).second) twice.insert(k);
    AuthRequest r = checkAuthRequest(p, twice, base);
    if (!r.page.empty()) {
        replyPage(res, 400, "<div class=\"name\">This link does not work</div>\n<p>" + htmlEscape(r.page) + "</p>\n");
        return;
    }
    auto op = sessionOf(req, res);
    if (res.status == 500) return;
    if (!r.error.empty()) {
        // Anyone can register a website's address, so without a login this
        // would send whoever opens the link there: a redirect in our name. An
        // address on the visitor's own computer is no such target.
        if (!r.target.loopback && !op) {
            replyPage(res, 400, "<div class=\"name\">This link does not work</div>\n<p>The app's request is not "
                                "valid: " + htmlEscape(r.errorText) + ".</p>\n");
            return;
        }
        noStore(res);
        res.set_header("Referrer-Policy", "no-referrer");
        res.set_redirect(errorUrl(r, base));
        return;
    }
    replyPage(res, 200, consentBody(r, op));
}

// Allow or Deny. Everything is checked again: the page is only a form.
void handleConsent(const httplib::Request& req, httplib::Response& res, const httplib::ContentReader& reader,
                   const string& base) {
    optional<token::Operator> op;
    if (oauth::consentRefused(req, res, &op)) return;
    string raw;
    if (!readBody(reader, res, raw)) return;
    Json body = jsafe::parse(raw);
    if (!body.is_object()) { replyError(res, 400, "invalid_request", "invalid JSON"); return; }
    Params p;
    for (auto& [k, v] : body.items()) if (v.is_string()) p[k] = v.get<string>();
    // Another tab may have changed the login since the page was drawn.
    if (param(p, "as") != op->name) { replyError(res, 409, "login_required", "signed in as someone else"); return; }

    AuthRequest r = checkAuthRequest(p, {}, base);
    if (!r.page.empty()) { replyError(res, 400, "invalid_request", r.page); return; }
    if (!r.error.empty()) { replyJson(res, Json{{"redirect", errorUrl(r, base)}}); return; }

    string decision = param(p, "decision"), access = param(p, "access");
    if (decision == "deny") {
        r.error = "access_denied";
        r.errorText = "the operator denied the request";
        replyJson(res, Json{{"redirect", errorUrl(r, base)}});
        return;
    }
    if (decision != "allow" || (access != "read" && access != "operate")) {
        replyError(res, 400, "invalid_request", "decision and access are required");
        return;
    }
    if (access == "operate" && (r.maxAccess != "operate" || token::roleRank(op->role) < 2)) {
        replyError(res, 403, "access_denied", "this access is not yours to give");
        return;
    }
    string code = "ac-" + secret::mint();
    // An operator from before ids existed gets one now: the grant is tied to it.
    string opId = op->id;
    if (opId.empty()) {
        Stored how = token::ensureOperatorId(g_opt.dataDir, op->name, opId);
        // Revoked in this moment: the page is asked again, and wants a login.
        if (how == Stored::NotFound) { replyError(res, 401, "login_required", "sign in first"); return; }
        if (how != Stored::Ok) { replyNotStored(res, how, "could not write the operator registry"); return; }
    }
    {
        lock_guard<mutex> lock(g_mutex);
        int64_t now = steadySec();
        for (auto it = g_codes.begin(); it != g_codes.end();)
            it = now >= it->second.expires + kUsedCodeKeepSec ? g_codes.erase(it) : next(it);
        // A cap for each operator, so nobody can use up the codes of others.
        auto keepNewest = [&](bool used, size_t keep) {
            vector<pair<int64_t, string>> own;
            for (auto& [hash, c] : g_codes)
                if (c.operatorId == opId && c.used == used) own.push_back({c.seq, hash});
            sort(own.begin(), own.end());
            for (size_t i = 0; i + keep < own.size(); ++i) g_codes.erase(own[i].second);
        };
        keepNewest(false, kMaxPendingCodes - 1);
        keepNewest(true, kMaxUsedCodes);
        static int64_t seq = 0;
        g_codes[sha::sha256Hex(code)] = Code{r.clientId, r.redirectUri, r.challenge,
                                             op->name, opId, access, now + codeTtl(), ++seq};
    }
    replyJson(res, Json{{"redirect", answerUrl(r, base, {{"code", code}})}});
}

// ---- refresh tokens ---------------------------------------------------------
//
// A grant has one refresh token that is current. Its first use replaces it, and
// for the grace after that the replaced one is answered with whichever token is
// current by then: the reply may have been lost, or two processes share one
// login. So a grant holds no refresh token that nobody has used and nobody will.
// After the grace a replaced token ends the grant: there is a copy of it.
//
// A token is "or-" <grant id> <secret> <mac>. The file has the hash of the
// current one and of those in their grace. The MAC, made with the grant's own
// key, tells a token that was once good from a made-up one after its hash is
// gone. The secret of the next token is made from the one before it and a salt
// that is kept for the grace only, so it can be made again for whoever comes
// with that one, and the file alone gives away no token: whoever reads the key
// can end a grant with it, not use it.
//
// Nothing here is ever dropped to make room. When a grant has replaced
// kMaxReplaced tokens within one grace, the current one just stays current.

constexpr size_t kGrantIdLen = 12, kSecretLen = 64, kMacLen = 64;

// HMAC-SHA256 with a key of exactly one block, which secret::mint() makes.
string hmac(const string& key, const string& text) {
    string in = key, out = key, inner;
    for (char& c : in) c ^= 0x36;
    for (char& c : out) c ^= 0x5c;
    string hex = sha::sha256Hex(in + text);
    for (size_t i = 0; i < hex.size(); i += 2) inner.push_back((char)stoi(hex.substr(i, 2), nullptr, 16));
    return sha::sha256Hex(out + inner);
}

string makeRefresh(const string& grantId, const string& key, const string& secret) {
    string body = grantId + secret;
    return "or-" + body + hmac(key, body);
}

// The token that replaced `tok`.
string nextRefresh(const string& grantId, const string& key, const string& tok, const string& salt) {
    return makeRefresh(grantId, key, hmac(salt, tok));
}

// The id of the grant that `tok` was made for, or "" when it is not one of ours
// (any more). It says nothing about whether the token still works.
string refreshGrant(const Json& reg, const string& tok) {
    if (tok.size() != 3 + kGrantIdLen + kSecretLen + kMacLen || tok.rfind("or-", 0) != 0) return "";
    string id = tok.substr(3, kGrantIdLen), mac = tok.substr(tok.size() - kMacLen);
    const Json& grants = jsafe::object(reg, "grants");
    auto it = grants.find(id);
    if (it == grants.end()) return "";
    string key = jsafe::str(*it, "refreshKey");
    if (key.size() != 64) return "";
    string good = hmac(key, tok.substr(3, kGrantIdLen + kSecretLen));
    unsigned char diff = 0;
    for (size_t i = 0; i < kMacLen; ++i) diff |= (unsigned char)(good[i] ^ mac[i]);
    return diff == 0 ? id : "";
}

// Whether a token of `g` is one that has had its turn, grace included. A current
// one that expired is not: it ends nothing, and works no more.
bool refreshSpent(const Json& g, const string& hash) {
    const Json& tokens = jsafe::object(g, "refreshTokens");
    auto t = tokens.find(hash);
    return t == tokens.end() || (t->contains("used") && !inGrace(*t, nowSec()));
}

// The current refresh token of `g` for someone who holds `tok`, a token of it that
// is not spent. When that is the current one, it is replaced. "" = it expired.
string currentRefresh(const string& grantId, Json& g, const string& tok) {
    Json& tokens = g["refreshTokens"];
    string key = jsafe::str(g, "refreshKey"), cur = tok;
    int64_t now = nowSec();
    auto t = tokens.find(sha::sha256Hex(cur));
    for (size_t i = 0; t != tokens.end() && t->contains("used"); ++i) {
        string salt = jsafe::str(*t, "salt");
        if (i > tokens.size() || salt.size() != 64) return "";   // not a file of ours
        cur = nextRefresh(grantId, key, cur, salt);
        t = tokens.find(sha::sha256Hex(cur));
    }
    if (t == tokens.end() || now >= jsafe::i64(*t, "expires")) return "";
    if (cur != tok) return cur;
    size_t replaced = 0;
    for (auto& e : tokens)
        if (inGrace(e, now)) ++replaced;
    if (replaced >= kMaxReplaced) {
        (*t)["expires"] = now + refreshTtl();
        return cur;
    }
    string salt = secret::mint(), next = nextRefresh(grantId, key, tok, salt);
    (*t)["used"] = now;
    (*t)["salt"] = salt;
    tokens[sha::sha256Hex(next)] = {{"expires", now + refreshTtl()}};
    return next;
}

// A new access token in grant `g`, and the reply of the token endpoint. It always
// has the access of the grant: a narrower `scope` in a refresh is not honoured,
// and the reply says which one was given (RFC 6749 section 5.1).
Json issueTokens(Json& g, const string& refreshToken, const string& at) {
    Json& tokens = g["accessTokens"];
    int64_t n = 1;   // the order of issue; the expiry times follow the clock
    for (auto& t : tokens) n = max(n, jsafe::i64(t, "n") + 1);
    while (tokens.size() >= kMaxAccessTokens) {
        auto first = tokens.begin();
        for (auto it = tokens.begin(); it != tokens.end(); ++it)
            if (jsafe::i64(*it, "n") < jsafe::i64(*first, "n")) first = it;
        tokens.erase(first);
    }
    tokens[sha::sha256Hex(at)] = {{"expires", nowSec() + accessTtl()}, {"n", n}};
    return Json{{"access_token", at}, {"token_type", "Bearer"}, {"expires_in", accessTtl()},
                {"refresh_token", refreshToken}, {"scope", accessScope(jsafe::str(g, "access"))}};
}

void exchangeCode(const Params& p, httplib::Response& res) {
    auto dead = [&] { replyError(res, 400, "invalid_grant", "the code is invalid, expired or already used"); };
    string hash = sha::sha256Hex(param(p, "code")), verifier = param(p, "code_verifier");
    // No code is consumed until all of the credentials can be drawn.
    string grantId = secret::mint().substr(0, kGrantIdLen);
    string refreshKey = secret::mint(), refreshSecret = secret::mint();
    string accessToken = "oa-" + secret::mint();
    Code c;
    bool again = false;
    {
        lock_guard<mutex> lock(g_mutex);
        auto it = g_codes.find(hash);
        if (it == g_codes.end()) { dead(); return; }
        again = it->second.used;
        if (again) it->second.reused = true;
        it->second.used = true;   // one try, right or wrong
        if (it->second.grantId.empty()) it->second.grantId = grantId;
        c = it->second;
    }
    Notes notes;
    if (again) {
        // Someone else has seen this code: what it made is no longer trusted.
        // (A first use that has not ended sees `reused`, or is waited for here.)
        auto reg = registryView(g_opt.dataDir);
        if (c.done && reg && !(*reg)["grants"].contains(c.grantId)) {
            if (token::registryDirectorySyncOwed(registryPath(g_opt.dataDir)))
                replyNotStored(res, Stored::Failed, "the connection was ended but the disk did not confirm it, try again");
            else dead();
            return;
        }
        condemn(c.grantId, "its authorization code was used twice");
        Stored saved = update(g_opt.dataDir, [&](Json& reg) {
            eraseGrant(reg, c.grantId, "its authorization code was used twice", notes);
            return !notes.empty();
        }, "", true, false, token::Durability::DurableEnd, token::NoChange::CheckOwed);
        if (saved == Stored::Ok) { logNotes(notes); dead(); }
        else replyNotStored(res, saved, token::lastRegistrySyncFailed()
            ? "the connection was ended but the disk did not confirm it, try again"
            : "could not end the connection this code made");
        return;
    }
    if (steadySec() >= c.expires) { dead(); return; }
    int64_t now = nowSec();
    if (param(p, "client_id") != c.clientId || param(p, "redirect_uri") != c.redirectUri) { dead(); return; }
    if (verifier.size() < 43 || verifier.size() > 128 || s256(verifier) != c.challenge) {
        replyError(res, 400, "invalid_grant", "code_verifier does not match");
        return;
    }
    Json reply;
    string name;
    bool unknown = false;
    Stored saved = update(g_opt.dataDir, [&](Json& reg) {
        auto client = reg["clients"].find(c.clientId);
        if (client == reg["clients"].end()) return false;
        {
            lock_guard<mutex> lock(g_mutex);
            auto it = g_codes.find(hash);
            if (it == g_codes.end() || it->second.reused) return false;
        }
        name = jsafe::str(*client, "name", "unnamed client");
        RedirectUri target;
        parseRedirectUri(c.redirectUri, target);
        Json g = {{"client", c.clientId}, {"clientName", name}, {"redirectHost", target.shown()},
                  {"operator", c.operatorName}, {"operatorId", c.operatorId}, {"access", c.access},
                  {"created", now}, {"lastUsed", now}, {"refreshKey", refreshKey},
                  {"accessTokens", Json::object()}, {"refreshTokens", Json::object()}};
        // The operator may have been revoked since they pressed Allow.
        if (!grantOwner(g_opt.dataDir, g, &unknown)) return false;
        vector<pair<int64_t, string>> own;
        for (auto& [id, other] : reg["grants"].items())
            if (jsafe::str(other, "operatorId") == c.operatorId) own.push_back({jsafe::i64(other, "lastUsed"), id});
        sort(own.begin(), own.end());
        for (size_t i = 0; i + kMaxGrants - 1 < own.size(); ++i)
            eraseGrant(reg, own[i].second, "too many AI clients of one operator, this one unused the longest", notes);
        string rt = makeRefresh(c.grantId, jsafe::str(g, "refreshKey"), refreshSecret);
        g["refreshTokens"][sha::sha256Hex(rt)] = {{"expires", now + refreshTtl()}};
        reply = issueTokens(g, rt, accessToken);
        reg["grants"][c.grantId] = g;
        return true;
    });
    {
        // Nothing stored = nothing handed out: the client may come again with it.
        lock_guard<mutex> lock(g_mutex);
        auto it = g_codes.find(hash);
        if (it != g_codes.end()) {
            it->second.done = saved == Stored::Ok && !unknown;
            if (!it->second.done && !it->second.reused) it->second.used = false;
        }
    }
    if (saved != Stored::Ok) {
        replyNotStored(res, saved, "could not store the tokens");
        return;
    }
    if (unknown) { replyNoOperators(res); return; }
    if (reply.is_null()) { dead(); return; }
    logNotes(notes);
    logNotice("anchorbolt") << "AI client '" << token::plainName(name) << "' connected by " << c.operatorName
                            << " (" << (c.access == "operate" ? "read and operate" : "read only") << ")";
    replyJson(res, reply);
}

void exchangeRefresh(const Params& p, httplib::Response& res, const Json& known) {
    auto dead = [&] {
        replyError(res, 400, "invalid_grant", "the refresh token is invalid, expired or revoked");
    };
    string tok = param(p, "refresh_token"), hash = sha::sha256Hex(tok);
    string access = scopeAccess(param(p, "scope"));
    bool scopeGiven = p.count("scope") && !param(p, "scope").empty();
    // A token that is not ours, or not this client's, never gets to the lock.
    string id = refreshGrant(known, tok);
    if (id.empty() || jsafe::str(known["grants"][id], "client") != param(p, "client_id")) { dead(); return; }
    string accessToken = "oa-" + secret::mint();
    // Someone is holding a copy, and nobody can tell which of the two is the
    // real client: the grant ends.
    const char* why = "an old refresh token was used again";
    if (refreshSpent(known["grants"][id], hash)) condemn(id, why);
    Json reply;
    bool badScope = false, unknown = false;
    Notes notes;
    Stored saved = update(g_opt.dataDir, [&](Json& reg) {
        if (!reg["grants"].contains(id)) return false;
        Json& g = reg["grants"][id];
        int64_t now = nowSec();
        if (refreshSpent(g, hash)) {   // since we looked
            eraseGrant(reg, id, why, notes);
            return true;
        }
        if (!grantOwner(g_opt.dataDir, g, &unknown)) return false;
        if (scopeGiven && (access.empty() ||
                           (access == "operate" && jsafe::str(g, "access") != "operate"))) {
            badScope = true;
            return false;
        }
        string rt = currentRefresh(id, g, tok);
        if (rt.empty()) return false;
        g["lastUsed"] = now;
        reply = issueTokens(g, rt, accessToken);
        return true;
    });
    if (saved != Stored::Ok) { replyNotStored(res, saved, "could not store the tokens"); return; }
    logNotes(notes);
    if (unknown) { replyNoOperators(res); return; }
    if (badScope) { replyError(res, 400, "invalid_scope", "more than the operator allowed"); return; }
    if (reply.is_null()) { dead(); return; }
    replyJson(res, reply);
}

// The form body of the token and revocation endpoints; false = already answered.
bool readForm(const httplib::Request& req, httplib::Response& res, const httplib::ContentReader& reader, Params& p) {
    noStore(res);
    if (!contentTypeIs(req, "application/x-www-form-urlencoded")) {
        replyError(res, 400, "invalid_request", "Content-Type: application/x-www-form-urlencoded required");
        return false;
    }
    string raw;
    if (!readBody(reader, res, raw)) return false;
    if (parseForm(raw, p)) return true;
    replyError(res, 400, "invalid_request", "malformed form, or a parameter given twice");
    return false;
}

void handleToken(const httplib::Request& req, httplib::Response& res, const httplib::ContentReader& reader,
                 const string& base) {
    Params p;
    if (!readForm(req, res, reader, p)) return;
    if (param(p, "client_id").empty()) { replyError(res, 400, "invalid_request", "client_id is required"); return; }
    if (!resourceOk(param(p, "resource"), base)) {
        replyError(res, 400, "invalid_target", "resource must be this server's /mcp");
        return;
    }
    string type = param(p, "grant_type");
    if (type != "authorization_code" && type != "refresh_token") {
        replyError(res, 400, type.empty() ? "invalid_request" : "unsupported_grant_type",
                   "grant_type is authorization_code or refresh_token");
        return;
    }
    // A client we do not know (any more: it was unused for a day, or state/ was
    // deleted) hears so, and registers again. invalid_grant would send it to
    // /oauth/authorize with the same id, where a person can only read that the
    // app is unknown.
    auto reg = registryView(g_opt.dataDir);
    if (!reg) {
        replyError(res, 500, "server_error", "the list of AI clients cannot be read");
        return;
    }
    if (!(*reg)["clients"].contains(param(p, "client_id"))) {
        // Gone with the operators, both may come back: no reason to register again.
        bool unreadable = false;
        token::listOperators(g_opt.dataDir, &unreadable);
        if (unreadable) { replyNoOperators(res); return; }
        replyError(res, 401, "invalid_client", "unknown client_id: register again");
        return;
    }
    if (type == "authorization_code") exchangeCode(p, res);
    else exchangeRefresh(p, res, *reg);
}

// RFC 7009. Either token of a grant ends the whole grant; an unknown token is
// a success (there is nothing left to revoke).
void handleRevoke(const httplib::Request& req, httplib::Response& res, const httplib::ContentReader& reader) {
    Params p;
    if (!readForm(req, res, reader, p)) return;
    string tok = param(p, "token"), clientId = param(p, "client_id");
    if (tok.empty()) { replyError(res, 400, "invalid_request", "token is required"); return; }
    string hash = sha::sha256Hex(tok);
    auto known = registryView(g_opt.dataDir);
    if (!known) {
        res.set_header("Retry-After", "5");
        replyError(res, 503, "server_error", "could not revoke, try again");
        return;
    }
    string id = refreshGrant(*known, tok);
    for (auto& [gid, g] : (*known)["grants"].items())
        if (jsafe::object(g, "accessTokens").contains(hash)) id = gid;
    if (id.empty()) {
        if (token::registryDirectorySyncOwed(registryPath(g_opt.dataDir))) {
            res.set_header("Retry-After", "5");
            replyError(res, 503, "server_error", "the connection was ended but the disk did not confirm it, try again");
        } else replyJson(res, Json::object());
        return;
    }
    if (!id.empty() && !clientId.empty() && clientId != jsafe::str((*known)["grants"][id], "client")) {
        replyError(res, 400, "invalid_client", "the token belongs to another client");
        return;
    }
    Notes notes;
    Stored saved = update(g_opt.dataDir, [&](Json& reg) {
        eraseGrant(reg, id, "revoked by the client", notes);
        return !notes.empty();
    }, "", true, false, token::Durability::DurableEnd, token::NoChange::CheckOwed);
    if (saved != Stored::Ok) {
        res.set_header("Retry-After", "5");
        replyError(res, 503, "server_error", token::lastRegistrySyncFailed()
            ? "the connection was ended but the disk did not confirm it, try again"
            : "could not revoke, try again");
        return;
    }
    logNotes(notes);
    replyJson(res, Json::object());
}

} // namespace

namespace oauth {

void bodyError(httplib::Response& res, int status, const string& message) {
    noStore(res);
    replyError(res, status, "invalid_request", message);
}

bool consentRefused(const httplib::Request& req, httplib::Response& res,
                    optional<token::Operator>* who) {
    string base = offeredBase(req);
    if (base.empty()) { res.status = 404; return true; }
    noStore(res);
    if (!contentTypeIs(req, "application/json")) {
        replyError(res, 415, "invalid_request", "Content-Type: application/json required");
        return true;
    }
    if (!sameOrigin(req, base)) { replyError(res, 403, "access_denied", "request from another site"); return true; }
    auto op = sessionOf(req, res);
    if (res.status == 500) return true;
    if (!op) { replyError(res, 401, "login_required", "sign in first"); return true; }
    if (who) *who = op;
    return false;
}

bool clientsRefused(const httplib::Request& req, httplib::Response& res,
                    optional<token::Operator>* who) {
    noStore(res);
    if (who) who->reset();
    if (!token::signInRequired(g_opt.dataDir)) return false;  // open mode: no login, no OAuth
    auto op = sessionOf(req, res);
    if (res.status == 500) return true;
    if (!op) { res.status = 401; res.set_content("unauthorized", "text/plain"); return true; }
    if (who) *who = op;
    return false;
}

bool revokeClientRefused(const httplib::Request& req, httplib::Response& res,
                         optional<token::Operator>* who) {
    noStore(res);
    auto op = sessionOf(req, res);
    if (res.status == 500) return true;
    if (!op) { res.status = 401; res.set_content("unauthorized", "text/plain"); return true; }
    if (!contentTypeIs(req, "application/json")) {
        res.status = 415;
        res.set_content("Content-Type: application/json required", "text/plain");
        return true;
    }
    if (who) *who = op;
    return false;
}

IdentifierRepair repairIdentifiers(const string& dataDir) {
    IdentifierRepair result;
    vector<token::OperatorIdChange> changed;
    result.status = token::repairOperatorIds(dataDir, changed);
    if (result.status != Stored::Ok) return result;
    result.operatorsRegenerated = changed.size();
    set<string> oldIds;
    for (auto& op : changed)
        if (!op.oldId.empty()) oldIds.insert(op.oldId);
    {
        lock_guard<mutex> memory(g_mutex);
        for (auto it = g_codes.begin(); it != g_codes.end();) {
            if (oldIds.count(it->second.operatorId)) it = g_codes.erase(it);
            else ++it;
        }
    }
    auto allZero = [](const string& id) {
        return !id.empty() && id.find_first_not_of('0') == string::npos;
    };
    map<string, size_t> removedById;
    size_t invalidRemoved = 0, removed = 0;
    Notes notes;
    Json before;
    // A missing file loads as empty. Do not create it, or overwrite a file
    // that cannot be read. Ordinary expiry/pruning belongs to tidy(), not here.
    if (loadRegistry(dataDir, before) && !before["grants"].empty()) {
        result.status = update(dataDir, [&](Json& reg) {
            vector<string> ending;
            for (auto& [id, grant] : reg["grants"].items()) {
                string owner = jsafe::str(grant, "operatorId");
                bool invalid = allZero(id) || allZero(jsafe::str(grant, "refreshKey"));
                if (!invalid && !oldIds.count(owner)) continue;
                ending.push_back(id);
                if (oldIds.count(owner)) ++removedById[owner];
                if (invalid) ++invalidRemoved;
            }
            for (auto& id : ending) eraseGrant(reg, id, "invalid identifier", notes);
            removed = ending.size();
            return !ending.empty();
        }, "", true, false);
    }
    if (result.status == Stored::Ok) {
        result.grantsRemoved = removed;
        logNotes(notes);
        for (size_t i = 0; i < invalidRemoved; ++i)
            logNotice("anchorbolt") << "client grant removed: invalid identifier";
    }
    for (auto& op : changed)
        logNotice("anchorbolt") << "operator '" << token::plainText(op.name)
            << "': id regenerated; " << (result.status == Stored::Ok ? removedById[op.oldId] : 0)
            << " client grant(s) removed";
    return result;
}

string requestScheme(const httplib::Request& req) {
    string proto = req.get_header_value("X-Forwarded-Proto");
    size_t comma = proto.find(',');
    if (comma != string::npos) proto = proto.substr(0, comma);
    while (!proto.empty() && proto.back() == ' ') proto.pop_back();
    while (!proto.empty() && proto.front() == ' ') proto.erase(proto.begin());
    return lower(proto) == "https" ? "https" : "http";
}

bool normalizePublicUrl(string& url, string* err) {
    string u = url, host, port;
    if (!u.empty() && u.back() == '/') u.pop_back();
    size_t sep = u.find("://");
    string scheme = sep == string::npos ? "" : lower(u.substr(0, sep));
    if ((scheme != "https" && scheme != "http") || !splitHostPort(u.substr(sep + 3), host, port)) {
        *err = "needs the server's address, such as https://ops.example.com (no path)";
        return false;
    }
    if (scheme == "http" && !isLoopbackHost(host)) {
        *err = "needs https (http is accepted for localhost only)";
        return false;
    }
    url = originOf(scheme, host, port);
    return true;
}

void challenge(const httplib::Request& req, httplib::Response& res, bool tokenPresented) {
    string v = "Bearer";
    string sep = " ";
    auto add = [&](const string& k, const string& val) { v += sep + k + "=\"" + val + "\""; sep = ", "; };
    if (tokenPresented) add("error", "invalid_token");
    string base = offeredBase(req);
    if (!base.empty()) {
        add("resource_metadata", base + kMetadataPath);
        add("scope", kScopesAll);
    }
    res.set_header("WWW-Authenticate", v);
}

optional<token::Operator> verifyAccess(const string& dataDir, const string& tok, bool* unreadable) {
    if (unreadable) *unreadable = false;
    if (tok.rfind("oa-", 0) != 0) return nullopt;
    auto reg = registryView(dataDir);
    if (!reg) {
        if (unreadable) *unreadable = true;
        return nullopt;
    }
    string hash = sha::sha256Hex(tok);
    int64_t now = nowSec();
    for (auto& [id, g] : (*reg)["grants"].items()) {
        const Json& tokens = jsafe::object(g, "accessTokens");
        if (!tokens.contains(hash)) continue;
        if (condemned(id)) {   // the save that should have ended it failed; try again
            updateNote(dataDir, [](Json&) { return false; });
            return nullopt;
        }
        if (now >= jsafe::i64(tokens[hash], "expires")) return nullopt;
        auto op = grantOwner(dataDir, g, nullptr, unreadable);
        if (!op) return nullopt;
        // What the operator may do now, capped at what they allowed here.
        // Admin rank is never handed on.
        int cap = jsafe::str(g, "access") == "operate" ? 2 : 1;
        int rank = min(token::roleRank(op->role), cap);
        if (rank < 1) return nullopt;
        op->role = rank == 2 ? "operator" : "viewer";
        op->via = jsafe::str(g, "clientName", "unnamed client");
        if (now - jsafe::i64(g, "lastUsed") >= kLastUsedEverySec) {
            // Only a note: when the lock is taken, a later call makes it.
            updateNote(dataDir, [&, gid = id](Json& fresh) {
                auto it = fresh["grants"].find(gid);
                if (it == fresh["grants"].end() || jsafe::i64(*it, "lastUsed") >= now) return false;
                (*it)["lastUsed"] = now;
                return true;
            });
        }
        return op;
    }
    return nullopt;
}

void tidy(const string& dataDir) {
    static optional<FileStamp> unread;   // said once for each file that cannot be read
    FileStamp stamp = stampOf(registryPath(dataDir));
    if (!stamp.exists || (unread && *unread == stamp)) return;
    auto reg = registryView(dataDir);
    if (!reg) { unread = stamp; return; }
    unread.reset();
    bool due;
    {
        lock_guard<mutex> lock(g_mutex);
        due = !g_condemned.empty();
    }
    if (!due) {
        Json copy = *reg;
        due = prune(dataDir, copy);
    }
    if (due) updateNote(dataDir, [](Json&) { return false; });
}

bool listGrants(const string& dataDir, Json& out) {
    out = Json::array();
    Json reg;
    if (!loadRegistry(dataDir, reg)) return false;
    int64_t now = nowSec();
    for (auto& [id, g] : reg["grants"].items()) {
        if (grantExpired(g, now) || condemned(id) || !grantOwner(dataDir, g)) continue;
        out.push_back({{"id", id}, {"client", jsafe::str(g, "clientName")},
                       {"redirectHost", jsafe::str(g, "redirectHost")},
                       {"operator", jsafe::str(g, "operator")},
                       {"access", jsafe::str(g, "access") == "operate" ? "operate" : "read"},
                       {"created", jsafe::i64(g, "created")}, {"lastUsed", jsafe::i64(g, "lastUsed")}});
    }
    return true;
}

size_t grantsOf(const string& dataDir, const string& name) {
    Json all;
    listGrants(dataDir, all);
    return (size_t)count_if(all.begin(), all.end(), [&](const Json& g) { return g["operator"] == name; });
}

Stored revokeGrant(const string& dataDir, const string& id, const string& by, const token::Operator* owner) {
    Notes notes;
    bool otherOwner = false;
    Stored saved = update(dataDir, [&](Json& reg) {
        auto it = reg["grants"].find(id);
        if (it == reg["grants"].end()) return false;
        if (owner && (owner->id.empty() || owner->id != jsafe::str(*it, "operatorId"))) { otherOwner = true; return false; }
        eraseGrant(reg, id, "revoked by " + by, notes);
        return true;
    }, "", true, true, token::Durability::DurableEnd, token::NoChange::Flush);
    if (otherOwner) return Stored::NotFound;
    if (saved != Stored::Ok) return saved;
    logNotes(notes);
    return notes.empty() ? Stored::NotFound : Stored::Ok;
}

void mount(httpauth::RouteRecorder& routes, const Options& opt) {
    g_opt = opt;
    routes.gate("POST", "/oauth/consent", [](auto& req, auto& res) { return consentRefused(req, res); });
    routes.gate("GET", "/api/ai-clients", [](auto& req, auto& res) { return clientsRefused(req, res); });
    routes.gate("POST", "/api/ai-clients/revoke", [](auto& req, auto& res) { return revokeClientRefused(req, res); });

    // Where OAuth is not offered (open mode, plain http) its endpoints do not
    // exist. `base` is our own address for the request.
    using Handler = function<void(const httplib::Request&, httplib::Response&, const string& base)>;
    using BodyHandler = function<void(const httplib::Request&, httplib::Response&,
                                      const httplib::ContentReader&, const string& base)>;
    auto get = [&routes](const string& path, Handler h) {
        routes.Get(path, [h](const httplib::Request& req, httplib::Response& res) {
            string base = offeredBase(req);
            if (base.empty()) { res.status = 404; return; }
            try { h(req, res, base); }
            catch (const osrandom::Unavailable&) {
                replyError(res, 500, "server_error", "random source unavailable");
            }
        });
    };
    auto post = [&routes](const string& path, BodyHandler h) {
        routes.Post(path, [h](const httplib::Request& req, httplib::Response& res,
                           const httplib::ContentReader& reader) {
            string base = offeredBase(req);
            if (base.empty()) { res.status = 404; return; }
            try { h(req, res, reader, base); }
            catch (const osrandom::Unavailable&) {
                replyError(res, 500, "server_error", "random source unavailable");
            }
        });
    };

    Handler resourceMeta = [](const httplib::Request&, httplib::Response& res, const string& base) {
        replyJson(res, Json{{"resource", base + "/mcp"}, {"authorization_servers", Json::array({base})},
                            {"scopes_supported", Json::array({kScopeRead, kScopeOperate})},
                            {"bearer_methods_supported", Json::array({"header"})}, {"resource_name", "AnchorBolt"}});
    };
    get(R"(/\.well-known/oauth-protected-resource)", resourceMeta);
    get(R"(/\.well-known/oauth-protected-resource/mcp)", resourceMeta);
    get(R"(/\.well-known/oauth-authorization-server)",
        [](const httplib::Request&, httplib::Response& res, const string& base) {
        replyJson(res, Json{{"issuer", base},
                            {"authorization_endpoint", base + "/oauth/authorize"},
                            {"token_endpoint", base + "/oauth/token"},
                            {"registration_endpoint", base + "/oauth/register"},
                            {"revocation_endpoint", base + "/oauth/revoke"},
                            {"response_types_supported", Json::array({"code"})},
                            {"grant_types_supported", Json::array({"authorization_code", "refresh_token"})},
                            {"code_challenge_methods_supported", Json::array({"S256"})},
                            {"token_endpoint_auth_methods_supported", Json::array({"none"})},
                            {"revocation_endpoint_auth_methods_supported", Json::array({"none"})},
                            {"authorization_response_iss_parameter_supported", true},
                            {"scopes_supported", Json::array({kScopeRead, kScopeOperate})}});
    });
    post("/oauth/register", [](auto& req, auto& res, auto& reader, auto&) { handleRegister(req, res, reader); });
    get("/oauth/authorize", handleAuthorize);
    post("/oauth/consent", handleConsent);
    post("/oauth/token", handleToken);
    post("/oauth/revoke", [](auto& req, auto& res, auto& reader, auto&) { handleRevoke(req, res, reader); });

    // Settings, "AI clients": everyone sees and ends their own, an admin all.
    routes.Get("/api/ai-clients", [](const httplib::Request& req, httplib::Response& res) {
        optional<token::Operator> op;
        if (clientsRefused(req, res, &op)) return;
        if (!op) {
            replyJson(res, Json{{"offered", false}, {"reason", "open"}, {"clients", Json::array()}});
            return;
        }
        Json all, mine = Json::array();
        if (!listGrants(g_opt.dataDir, all)) {
            res.status = 500;
            res.set_content("the list of AI clients cannot be read", "text/plain");
            return;
        }
        for (auto& g : all)
            if (op->role == "admin" || g["operator"] == op->name) mine.push_back(g);
        string base = offeredBase(req);
        Json reply = {{"offered", !base.empty()}, {"mcpUrl", base.empty() ? "" : base + "/mcp"},
                      {"clients", mine}};
        if (base.empty()) reply["reason"] = "https";
        replyJson(res, reply);
    });
    routes.Post("/api/ai-clients/revoke", [](const httplib::Request& req, httplib::Response& res,
                                          const httplib::ContentReader& reader) {
        optional<token::Operator> op;
        if (revokeClientRefused(req, res, &op)) return;
        string raw;
        if (!readBody(reader, res, raw)) return;
        string id = jsafe::str(jsafe::parse(raw), "id");
        switch (revokeGrant(g_opt.dataDir, id, op->name, op->role == "admin" ? nullptr : &*op)) {
        case Stored::Ok: break;
        case Stored::NotFound:
            res.status = 404;
            res.set_content("no such AI client", "text/plain");
            return;
        case Stored::Busy:
            res.status = 503;
            res.set_header("Retry-After", "5");
            res.set_content("not revoked: the registry is busy, try again", "text/plain");
            return;
        case Stored::Failed:
            res.status = 500;
            res.set_content(token::lastRegistrySyncFailed()
                ? "the connection was ended but the disk did not confirm it, try again"
                : "not revoked: the change could not be saved (the server's log says why)", "text/plain");
            return;
        }
        res.set_content("ok", "text/plain");
    });
}

// ---- CLI --------------------------------------------------------------------

int cmdOauth(const string& dataDir, const vector<string>& args) {
    auto usage = [] {
        cerr << "usage: anchorbolt-server token oauth list          [--data <dir>]\n"
                "       anchorbolt-server token oauth revoke <id>   [--data <dir>]" << endl;
        return 1;
    };
    if (args.empty()) return usage();
    Json grants;
    if (!listGrants(dataDir, grants)) {
        cerr << "cannot read " << registryPath(dataDir).string() << endl;
        return 1;
    }
    if (args[0] == "list" && args.size() == 1) {
        if (grants.empty()) { cout << "no AI clients connected over OAuth" << endl; return 0; }
        auto stamp = [](int64_t t) {
            time_t tt = (time_t)t;
            char buf[32] = "?";
            if (tm* lt = localtime(&tt)) strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", lt);
            return string(buf);
        };
        cout << "AI clients (OAuth):" << endl;
        for (auto& g : grants)
            cout << "  " << g.value("id", "") << "  " << token::plainName(g.value("client", "")) << "  -> "
                 << g.value("redirectHost", "") << "  operator=" << g.value("operator", "")
                 << "  access=" << g.value("access", "") << "  since " << stamp(g.value("created", (int64_t)0))
                 << "  last used " << stamp(g.value("lastUsed", (int64_t)0)) << endl;
        return 0;
    }
    if (args[0] == "revoke" && args.size() == 2 && !args[1].empty()) {
        vector<string> hits;
        for (auto& g : grants)
            if (g.value("id", "").rfind(args[1], 0) == 0) hits.push_back(g.value("id", ""));
        if (hits.size() != 1) {
            if (hits.empty() && (!token::syncRegistryDirectory(fs::path(dataDir) / "config" / "operators.json") || !token::syncRegistryDirectory(registryPath(dataDir)))) {
                cerr << "the disk did not confirm the last change, try again" << endl;
                return 1;
            }
            cerr << (hits.empty() ? "no AI client with id '" : "more than one AI client with id '")
                 << args[1] << "' (see: anchorbolt-server token oauth list)" << endl;
            return 1;
        }
        Stored how = revokeGrant(dataDir, hits[0], "a command on the server");
        if (how != Stored::Ok) {
            if (token::lastRegistrySyncFailed()) {
                cerr << "the connection was ended but the disk did not confirm it, try again" << endl;
                return 1;
            }
            cerr << "could not revoke " << hits[0]
                 << (how == Stored::Busy ? ": " + lockPath(dataDir).string() + " is held by another process, try again"
                     : how == Stored::NotFound ? ": it is gone already"
                     : ": cannot write " + registryPath(dataDir).string())
                 << endl;
            return 1;
        }
        cout << "revoked AI client " << hits[0] << " - its tokens stopped working" << endl;
        return 0;
    }
    return usage();
}

} // namespace oauth
