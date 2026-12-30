#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <TrussC.h>  // tc::Json

#include "RegistryLock.h"
#include "common/FileUtil.h"

// Token management. Registries live under the data dir's config/ (human-set,
// kept on cleanup) and state/ (machine-made; keep state/e2e/ in backups).
//
//   config/apps.json       {app-id: {token: hash, group?, hidden?, description?,
//                                     scheduledHours?}}
//     ONE roster per app: the agent token (publish-only identity for the
//     app's supervisor; every venue request (records, logs, control, live
//     frames) must carry it), its wall group, the hidden flag, the
//     operator's description and the scheduled hours (ScheduledHours.h).
//     Mirrors the settings Apps tab.
//
//   config/operators.json  {name: {id, role, hash, created, scope?, oidc?: {iss, sub}}}
//     humans (and AIs) at the dashboard. Roles: viewer (read-only),
//     operator (+ restart/update/tools/clear), admin (+ token management).
//     The dashboard requires login unless explicitly open with none registered. Optional
//     "scope" narrows what an operator sees (groups / app:<id>). "id" is
//     random and stays through a renew: it tells an operator from a later
//     one with the same name (missing in older files until it is needed).
//     "oidc" binds an OpenID Connect issuer + subject to this operator.
//
//   config/shares.json     {sha256(share-tok): {scope?, expires, created}}
//                          — read-only share links delivered as URLs
//   state/sessions.json    {sha256(session-tok): {name, created, expires}}
//                          — dashboard sessions (resolve to a live operator)
//                            OIDC also stores via: "oidc", iss, sub, authTime?
//   state/codes.json       {6-digit: {kind, subject, expires}}
//                          — single-use pairing / login codes (10 min TTL)
//   state/oauth.json       AI clients connected over OAuth (see OAuth.h)
//
// Tokens are shown once; only SHA-256 hashes are stored. With `serve --open`,
// a missing operator registry opens the dashboard only until operators have
// been seen; a readable empty registry opens it again. Without --open it stays
// closed. An unreadable registry denies access. All registry writes are atomic
// (temp file + rename), and operators, sessions and codes use
// operators.lock -> sessions.lock -> codes.lock
// in the data dir. Binding changes, removal and replacement end sessions and
// login codes under those locks. shares.lock and apps.lock cover shares and the
// app roster, each held alone.
// Verification checks the file per request: revocation is instant, no
// sessions to invalidate. (The app roster is parsed once and reused while a
// stat of the file shows it unchanged; any rewrite, by serve or the CLI,
// changes that.)
//
// CLI: anchorbolt-server token agent new|revoke <app-id>
//      anchorbolt-server token operator new <name> --role viewer|operator|admin [--scope a,app:b]
//      anchorbolt-server token operator revoke <name>
//      anchorbolt-server token operator bind-oidc <name> --issuer <url> --subject <sub> [--replace]
//      anchorbolt-server token operator unbind-oidc <name>
//      anchorbolt-server token oauth list | revoke <id>
//      anchorbolt-server token list
int cmdToken(const std::vector<std::string>& args);

namespace token {

// Why this data dir cannot be used ("" = it can): registry files of the flat
// layout before 0.8.1 at its top level, an unfinished migration, invalid
// registry file types, or an app's files in config/.
// Changes nothing.
std::string dataDirProblem(const std::string& dataDir);
// Create config/, state/ or apps/ of a data dir when missing: owner-only, its
// entry synced; run by root, it gets the data dir's owner.
bool createRegistryDir(const std::filesystem::path& path);

// On Windows, wait about 2 s for a file that cannot be opened, with at most
// 200 ms more for a file that is absent for a moment. Elsewhere, read once.
fileutil::ReadResult readRegistryFile(const std::filesystem::path& path, std::size_t limit, std::string& data);

// A non-durable save never removes a session or code, even an expired one.
// A later end writes nothing if the entry is already gone, so its removal
// must be on disk by then, whatever the clock says after a restart.
// DurableEnd also requires the directory flush to succeed; Durable saves
// report a failed directory flush in the log. Failed can therefore mean the
// change is visible but not confirmed on disk. Only sessions and codes may use NotDurable.
enum class Durability { Durable, DurableEnd, NotDurable };

// Flush an ending operation, check its mark without I/O, or record a save's result.
// Take the owed generation before the write or flush; zero means nothing owed.
enum class NoChange { Flush, CheckOwed };
bool syncRegistryDirectory(const std::filesystem::path& file, NoChange noChange = NoChange::Flush);
bool syncRegistryDirectory(const std::filesystem::path& file, std::uint64_t owed, bool synced);
std::uint64_t registryDirectorySyncOwed(const std::filesystem::path& file);
void syncRegistryDirectoriesAtStartup(const std::string& dataDir);
void retryOwedDirectoryFlushes(const std::atomic<bool>& stop);
void forgetDirectorySyncsForTest();

// Selftest hook: observe successful saves on this thread, while still locked.
void setRegistrySaveForTest(std::function<void(const std::filesystem::path&, Durability)> hook);

// At serve startup only, move readable but invalid session/code JSON aside.
// Unreadable files and files whose locks cannot be taken stay in place.
void recoverCredentialsAtStartup(const std::string& dataDir);

// Selftest hook: replace the steady clock before using the roster, without concurrent readers.
void setRosterClockForTest(std::function<std::chrono::steady_clock::time_point()> clock);
// Parse the test limit: positive seconds capped at 120; missing or invalid means 120.
int parseRosterLimitSec(const char* value);

// --- agent tokens ---

// Validate a presented agent token for an app id against the stored hash.
// On a miss, *unreadable means the roster could not be read; a cached match
// still succeeds for up to 120 seconds of continuous read failure. The same
// applies to resolveAgent.
bool verify(const std::string& dataDir, const std::string& appId,
            const std::string& tok, bool* unreadable = nullptr);

// Reverse lookup: the app id this raw token authenticates, if any. Lets a
// app learn its server-assigned id from the token alone (no client id).
std::optional<std::string> resolveAgent(const std::string& dataDir,
                                        const std::string& tok, bool* unreadable = nullptr);

// Mint (or replace) an agent token for an app id. Returns the plaintext token
// (shown once; only its hash is persisted). Empty on write failure.
std::string mintAgent(const std::string& dataDir, const std::string& appId);
// The caller supplies an already drawn token.
std::string mintAgent(const std::string& dataDir, const std::string& appId, const std::string& tok);

// Remove an agent token. False if absent or the registry could not be changed.
bool revokeAgent(const std::string& dataDir, const std::string& appId, Stored* how = nullptr);

// Agents as a JSON array [{id, hashPrefix}] for admin UIs.
// *unreadable is true when the roster could not be read, even with a cached roster.
// After 120 seconds of continuous failure the list is empty.
tc::Json listAgents(const std::string& dataDir, bool* unreadable = nullptr);

// --- operator tokens ---

struct Operator {
    std::string name;
    std::string role;                 // "viewer" | "operator" | "admin"
    std::vector<std::string> scope;   // group names or "app:<id>"; valid empty = all
    std::string id;                   // operators.json "id"; empty for a share link
    std::string via;                  // the AI client asking on their behalf (OAuth), else empty
    bool scopeInvalid = false;        // an invalid stored scope allows no apps
};

// Allow anonymous dashboard access while no operator is registered. Default: false.
void setOpenAllowed(bool on);

enum class Operators { None, Some, Unreadable };
// Read the registry once; missing after operators were seen is Unreadable.
Operators operatorsState(const std::string& dataDir);

// True unless open access is allowed and the registry is empty or never existed.
// Unreadable or missing after operators were seen stays closed. A readable empty
// registry allows open mode again only with setOpenAllowed(true).
// With operators, return the state read when open access is allowed.
bool signInRequired(const std::string& dataDir, Operators* operators = nullptr);

// Who is this token? Accepts operator tokens AND login-code session tokens
// (resolved back to their operator, so revoking the operator kills sessions).
// nullopt = invalid/revoked. An OAuth access token is never accepted here: it
// is good on /mcp only (oauth::verifyAccess). With *unreadable, nullopt means a
// registry could not be read or updated: return a server error, not "not signed in".
std::optional<Operator> verifyOperator(const std::string& dataDir,
                                       const std::string& tok, bool* unreadable = nullptr);

// The operator with this name as they are now. nullopt = none; *unknown is set
// when the registry is missing or cannot be read. *unreadable also includes
// a missing registry after operators were seen in this process.
std::optional<Operator> operatorNamed(const std::string& dataDir,
                                      const std::string& name, bool* unknown = nullptr,
                                      bool* unreadable = nullptr);

// The operator bound to exactly this issuer + subject. nullopt for empty inputs,
// no match, an ambiguous binding, or a missing/unreadable/corrupt registry.
// *unreadable is true only when the registry could not be read.
std::optional<Operator> operatorByOidc(const std::string& dataDir,
                                      const std::string& iss, const std::string& sub,
                                      bool* unreadable = nullptr);

// The operator's id in `id`, created now if they have none yet.
Stored ensureOperatorId(const std::string& dataDir, const std::string& name, std::string& id);

struct OperatorIdChange {
    std::string name, oldId;
};
// Draw replacements before locking; report only changes that were saved.
Stored repairOperatorIds(const std::string& dataDir, std::vector<OperatorIdChange>& changed);

// The lock every writer of operators.json holds (serve, and the CLI beside it).
RegistryLock::Gate& operatorsGate();
std::filesystem::path operatorsLockPath(const std::string& dataDir);

// A name that someone we do not know chose (an AI client's, or a tool's it
// asked for), for a line of text that is also read by other software: letters,
// digits, - and (inside a word) _ only, the rest becomes a space. So it is no mention, link
// or markup in a chat, and cannot close a bracket to add words of ours.
std::string plainName(const std::string& s);

// Text from outside on one line of a terminal: without control characters,
// invisible ones and those that turn the writing direction; a line break or a
// tab becomes a space.
std::string plainText(const std::string& s);

// Text from outside as it is, for telling two names apart on a terminal: what
// cannot be seen is written as an escape (\n, \u202e), and anything but letters,
// digits and _-./: puts it in quotes, so its spaces are no columns of ours. One of
// more than 200 bytes is cut, with its size and a hash of the whole.
std::string exactText(const std::string& s);

// "<operator>" or "<operator> (<AI client>)", for people to read; the client's
// name goes through plainName.
std::string displayName(const std::string& name, const std::string& via);

// viewer=1 operator=2 admin=3; unknown=0. For "at least this role" checks.
int roleRank(const std::string& role);

// Visibility test: false for an invalid stored scope; otherwise true when the
// scope is empty, the app's group is listed, or "app:<appId>" is listed.
bool inScope(const Operator& op, const std::string& appId,
             const std::string& group);

// Mint (or replace) an operator. Returns the plaintext "op-..." token
// (shown once). Empty on invalid role (*how is NotFound) or write failure.
// Replacing makes a new operator: the AI clients the old one had connected stop
// working, sessions and login codes end, and any OpenID Connect binding is dropped.
// With session, keep this browser signed in when requester is a live os- session
// of name, or when creating the first operator in open mode. Other sessions
// still end.
// *session is empty unless the whole change succeeds. With denied, re-check the
// requesting admin under the locks (except in open mode); refusal sets *denied
// and NotFound without changing anything. Omit denied for unchecked CLI use.
// Ends leftover sessions and login codes even if the name is absent; a later
// operator of the same name never inherits them. Cleanup failure refuses the mint
// (Failed), leaving the operator registry unchanged. Missing files are fine.
std::string mintOperator(const std::string& dataDir, const std::string& name,
                         const std::string& role,
                         const std::vector<std::string>& scope, Stored* how = nullptr,
                         const std::string& requester = "", std::string* session = nullptr,
                         bool* denied = nullptr);

// Why the last refused change on this thread was refused, for a message;
// empty when it was the lock or nothing.
std::string lastRegistryProblem();
bool lastRegistrySyncFailed();
inline constexpr const char* newTokenWarning =
    "the new token is valid, but the disk did not confirm the change: replace it again later, or check the disk";
void resetRegistrySyncFailure();

// Re-mint an operator's token keeping its role + scope (recovery without the
// risk of changing the role). Returns the new token, or empty if not found.
std::string renewOperator(const std::string& dataDir, const std::string& name, Stored* how = nullptr);

// Remove an operator and end their sessions and login codes. Cleanup failure
// does not block removal: credentials of an absent operator cannot authenticate.
// mintOperator ends any leftovers so a later operator of the same name never inherits them.
Stored revokeOperator(const std::string& dataDir, const std::string& name);

// Replace an operator's scope.
Stored setOperatorScope(const std::string& dataDir, const std::string& name,
                        const std::vector<std::string>& scope);

// Bind an OpenID Connect identity, ensuring the operator has an id.
// A different existing pair requires replace; replacement ends sessions, login
// codes and OAuth AI clients by changing the id. First or identical binding keeps it.
// NotFound = no such operator; Failed also covers invalid inputs or a pair
// already held by another operator. Neither refusal changes the registry.
Stored bindOperatorOidc(const std::string& dataDir, const std::string& name,
                        const std::string& iss, const std::string& sub, bool replace = false);

// Remove a binding, end sessions and login codes, and change the id to end OAuth
// AI clients. Ok also with no binding (the id is then kept).
// On success *tokenWorks says whether an operator token remains, read under the lock.
Stored unbindOperatorOidc(const std::string& dataDir, const std::string& name, bool* tokenWorks = nullptr);

// Operators as a JSON array [{name, role, scope, created, oidc?}] for admin UIs.
// An unreadable registry returns an empty array with *unreadable = true.
tc::Json listOperators(const std::string& dataDir, bool* unreadable = nullptr);

// --- app groups ---

// The whole groups map {app-id: group}. Apps absent from it are "ungrouped".
tc::Json loadGroups(const std::string& dataDir);

// The group of one app ("" when ungrouped). *unreadable is true only when the
// roster could not be read and the roster in use has no entry for this app, or
// continuous read failure reached 120 seconds. Without the argument, the cached
// group remains available for display even after that limit.
std::string groupOf(const std::string& dataDir, const std::string& appId, bool* unreadable = nullptr);

// False once the roster could not be read for 120 seconds: the groups known to
// serve no longer decide what an operator may see.
bool groupsUsable(const std::string& dataDir);

// Assign (empty group = remove). Persists the roster (config/apps.json).
bool setGroup(const std::string& dataDir, const std::string& appId,
              const std::string& group);

// --- hidden flag (wall visibility; admin-set => lives in config) ---

bool setHidden(const std::string& dataDir, const std::string& appId, bool hidden);

// App ids currently hidden, as a JSON array (seeds AppState on serve start).
tc::Json hiddenApps(const std::string& dataDir);

// --- description (plain text an operator writes about an app; shown to
// everyone who can see the app, never to the fleet MCP) ---

// Set (empty text = remove). Persists the roster (config/apps.json).
bool setDescription(const std::string& dataDir, const std::string& appId,
                    const std::string& text);

// Every app's description as {app-id: text}.
tc::Json descriptions(const std::string& dataDir);

// --- scheduled hours (ScheduledHours.h; already validated and normalised) ---

// Set (null = remove, back to unset). Persists the roster (config/apps.json).
bool setScheduledHours(const std::string& dataDir, const std::string& appId,
                       const tc::Json& hours);

// Every app's stored scheduled hours as {app-id: {tz, week}}.
tc::Json scheduledHours(const std::string& dataDir);

// --- sessions ---

// Mint a login session for an operator. Returns the plaintext "os-..." token.
// Sessions expire after 30 days (the cookie's lifetime); expired ones are
// treated as invalid and pruned.
struct OidcSession {
    std::string iss, sub;
    std::optional<int64_t> authTime;
};
// Holds operators -> sessions. Empty + NotFound if the operator is gone or its
// binding differs from oidc; Busy/Failed on lock or registry failure.
std::string mintSession(const std::string& dataDir, const std::string& name,
                        const OidcSession* oidc = nullptr, Stored* how = nullptr);

// Exchange a current op- credential for a session under operators -> sessions.
// Empty + NotFound if invalid; Busy/Failed on lock or registry failure.
std::string sessionForCredential(const std::string& dataDir, const std::string& credential,
                                  Operator* who = nullptr, Stored* how = nullptr);

// Mint for the unique operator bound to iss + sub under operators -> sessions.
// Empty + NotFound if none or ambiguous; Busy/Failed on lock or registry failure.
std::string mintOidcSession(const std::string& dataDir, const OidcSession& oidc,
                            Operator* who = nullptr, Stored* how = nullptr);

// End a session now (logout). False with NotFound, Busy or Failed; true with Ok.
// CheckOwed for an unverified cookie; Flush for an authenticated ending operation.
bool revokeSession(const std::string& dataDir, const std::string& tok, NoChange noChange, Stored* how = nullptr);

// End all sessions belonging to a name. Returns the count, or -1 on failure.
int revokeSessionsOf(const std::string& dataDir, const std::string& name);

// Cancel all login codes belonging to a name. Returns the count, or -1 when the
// code registry cannot be read or saved.
int revokeLoginCodesOf(const std::string& dataDir, const std::string& name);

// --- 6-digit codes (single-use, TTL) ---

// Mint a unique live 6-digit code. Empty + Busy/Failed on lock or registry failure.
// Random-source exceptions propagate before any write.
// Pair codes hold only the codes lock.
std::string mintPairCode(const std::string& dataDir, const std::string& appId,
                         int ttlSec, Stored* how = nullptr);

// Login codes hold operators -> sessions -> codes. Own codes require a live
// op-/os- credential for name; empty or invalid credentials return NotFound.
std::string mintOwnLoginCode(const std::string& dataDir, const std::string& name,
                             int ttlSec, const std::string& credential, Stored* how = nullptr);

// Requires a live admin credential; empty or invalid sets *denied = true and
// returns NotFound. Otherwise *denied = false; an absent name returns NotFound.
std::string mintLoginCodeAsAdmin(const std::string& dataDir, const std::string& name,
                                 int ttlSec, const std::string& adminCredential,
                                 Stored* how = nullptr, bool* denied = nullptr);

// For selftests only: checks only that the operator exists (else NotFound).
std::string mintLoginCodeUnchecked(const std::string& dataDir, const std::string& name,
                                   int ttlSec, Stored* how = nullptr);

// Redeem (and consume) a code. Returns {kind, subject} on success; nullopt if
// unknown or expired (NotFound). Holds codes; expired/matched entries are erased
// either way. Busy/Failed consumes nothing; Ok means redeemed.
std::optional<std::pair<std::string, std::string>> redeemCode(
    const std::string& dataDir, const std::string& code, Stored* how = nullptr);

// Consume any kind of code under operators -> sessions -> codes; a live login
// code for an existing operator stores the caller's already drawn os- token.
// Saves codes before sessions. Returns sessionToken and sets name on success;
// empty + NotFound for invalid codes or a missing operator, Busy/Failed otherwise.
std::string loginWithCode(const std::string& dataDir, const std::string& code,
                           const std::string& sessionToken, std::string& name, Stored* how = nullptr);

// Lock-free rejection for the login route; true also on read failure (and a
// missing file on Windows). A possible match must still be checked under locks.
bool codeMayBeLive(const std::string& dataDir, const std::string& code);

// --- share links (viewer-scoped tokens delivered as a URL) ---

// Mint a share token (viewer role) with the given scope and an optional expiry
// (ttlSec = 0 → never expires). Returns the plaintext token, shown once.
std::string mintShare(const std::string& dataDir,
                      const std::vector<std::string>& scope, int ttlSec);

// Active shares (hash prefix + scope + expiry), pruning expired ones.
tc::Json listShares(const std::string& dataDir, Stored* how = nullptr);

// Revoke a share by its hash prefix, preferring an exact stored key. An ambiguous
// prefix changes nothing and returns Failed with uniqueLength set to the number
// of characters needed.
bool revokeShare(const std::string& dataDir, const std::string& hashPrefix, Stored* how = nullptr,
                 std::size_t* uniqueLength = nullptr);

// Registry locking and single-use code checks, in scratch data directories.
int cmdSelftest(const std::vector<std::string>& args);

} // namespace token
