#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <TrussC.h>  // tc::Json

#include "Token.h"

namespace httpauth { class RouteRecorder; }

namespace httplib {
class Server;
struct Request;
struct Response;
}

// OAuth for the fleet MCP endpoint (/mcp): an AI client is connected by its
// URL alone, and a signed-in operator presses Allow in the browser. serve is
// its own authorization server (OAuth 2.1: authorization code + PKCE S256,
// public clients that register themselves), so no outside login service is
// involved. An operator token in the Authorization header keeps working.
//
//   state/oauth.json   {clients: {client-id: {name, redirect_uris, created, idleSince}},
//                       grants:  {grant-id: {client, clientName, redirectHost,
//                                 operator, operatorId, access, created, lastUsed,
//                                 accessTokens: {hash: {expires, n}},   (n: order of issue)
//                                 refreshTokens: {hash: {expires, used?, salt?}}}}}
//
// Access tokens (oa-...) and refresh tokens (or-...) are stored as SHA-256
// hashes only. Authorization codes live in memory. An access token is good on
// /mcp and nowhere else: token::verifyOperator() refuses it, so it is no
// dashboard login and cannot approve a queued call.
namespace oauth {

// "https" or "http": how the client reached us (a reverse proxy says so with
// X-Forwarded-Proto).
std::string requestScheme(const httplib::Request& req);

// Check and normalize a --public-url value (an origin: https://host[:port],
// or http on a loopback host). False with *err set when it is not usable.
bool normalizePublicUrl(std::string& url, std::string* err);

struct Options {
    std::string dataDir;
    std::string publicUrl;      // --public-url; empty = scheme + Host of the request
    bool        autoApprove = false;   // the consent page says what the server does
    // The dashboard login cookie of a request ("" = none), never a share link.
    std::function<std::string(const httplib::Request&)> loginCookie;
};

// Register the endpoints: /.well-known/oauth-*, /oauth/*, /api/ai-clients.
void mount(httpauth::RouteRecorder& routes, const Options& opt);

// Body refusals use the OAuth invalid_request shape and no-store headers.
void bodyError(httplib::Response& res, int status, const std::string& message);

// The same pre-body checks used by the handlers and the HTTP route gates.
// True means refused; successful calls can also return the checked identity.
bool consentRefused(const httplib::Request& req, httplib::Response& res,
                    std::optional<token::Operator>* who = nullptr);
bool clientsRefused(const httplib::Request& req, httplib::Response& res,
                    std::optional<token::Operator>* who = nullptr);
bool revokeClientRefused(const httplib::Request& req, httplib::Response& res,
                         std::optional<token::Operator>* who = nullptr);

// The WWW-Authenticate header of a 401 from /mcp. Points at the resource
// metadata only when OAuth is offered on this address.
void challenge(const httplib::Request& req, httplib::Response& res, bool tokenPresented);

// Who is behind this access token: the operator as they are now, the role
// capped at what the grant allows, `via` set to the client's name. nullopt =
// invalid, expired or revoked. With *unreadable, operators.json or
// state/oauth.json could not be read (a server error). A missing file is
// not unreadable: there is no owner or grant.
std::optional<token::Operator> verifyAccess(const std::string& dataDir, const std::string& tok,
                                            bool* unreadable = nullptr);

// Take what is over out of the registry, such as replaced tokens past their grace.
// serve calls it when it starts and every half minute, always from the same
// thread. It writes only when there is something to take out.
void tidy(const std::string& dataDir);

struct IdentifierRepair {
    Stored status = Stored::Ok;
    size_t operatorsRegenerated = 0;
    size_t grantsRemoved = 0;
};
// Repair degenerate identifiers at serve/token startup. Missing or unreadable
// registries are left alone; random-source failures propagate to the caller.
// Counts reflect saved changes; the two registries are saved separately.
IdentifierRepair repairIdentifiers(const std::string& dataDir);

// Connected AI clients [{id, client, redirectHost, operator, access, created,
// lastUsed}]. False when the registry cannot be read.
bool listGrants(const std::string& dataDir, tc::Json& out);

// How many AI clients the operator with this name has connected.
size_t grantsOf(const std::string& dataDir, const std::string& name);

// End a grant by id. With `owner`, only one that belongs to that operator. `by`
// is who asked for it, for the log.
Stored revokeGrant(const std::string& dataDir, const std::string& id, const std::string& by,
                   const token::Operator* owner = nullptr);

// `anchorbolt-server token oauth list | revoke <id>` (args after "oauth").
int cmdOauth(const std::string& dataDir, const std::vector<std::string>& args);

} // namespace oauth
