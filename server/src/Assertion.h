#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/E2E.h"

// Signed login assertions: one pinned Ed25519 key, issuer and audience.
// The protected header is compared with prepared bytes, never parsed.
// Nothing in serve calls this yet. Verification has no logging or clock
// access; callers supply the expected kind and current Unix seconds.
namespace assertion {

// Encoded token/part lengths and decoded string/file lengths, in bytes.
constexpr std::size_t kMaxTokenLength = 4096;
constexpr std::size_t kMaxHeaderLength = 256;
constexpr std::size_t kMaxPayloadLength = 3072;
constexpr std::size_t kSignatureLength = 86;
constexpr std::size_t kMaxKeyIdLength = 64;
constexpr std::size_t kMaxSubjectLength = 64;
constexpr std::size_t kMaxEmailLength = 254;
constexpr std::size_t kMaxNameLength = 128;
constexpr std::size_t kMaxSidLength = 128;
constexpr std::size_t kMaxJtiLength = 128;
constexpr std::size_t kMaxKeyFileLength = 256;
constexpr int64_t kMaxLifetime = 60;
constexpr int64_t kClockSkew = 30;

enum class Kind { Human, Machine };
enum class Role { Viewer, Operator, Admin };
enum class Reason {
    Ok, TooLong, BadShape, BadHeader, BadSignature, BadPayload,
    DuplicateClaim, BadIss, BadAud, BadSub, BadRole, BadIat, BadExp,
    BadLifetime, LifetimeTooLong, NotYetValid, Expired,
    BadEmail, BadName, BadSid, BadAuthTime, BadJti,
    KeyFileRead, BadPublicKey, InternalError
};
const char* reasonName(Reason reason);

struct Config {
    std::string issuer, audience, keyId;
    e2e::Key32 publicKey{};
};
class Prepared {
public:
    const std::string& issuer() const { return config_.issuer; }
    const std::string& audience() const { return config_.audience; }
    const e2e::Key32& publicKey() const { return config_.publicKey; }
    const std::string& header(Kind kind) const {
        return kind == Kind::Human ? humanHeader_ : machineHeader_;
    }
private:
    explicit Prepared(const Config& config);
    const Config config_;
    const std::string humanHeader_, machineHeader_;
    friend std::optional<Prepared> prepare(const Config& config) noexcept;
};

// nullopt for an empty issuer/audience, a refused public key, a key id
// outside non-empty A-Za-z0-9._- (at most kMaxKeyIdLength), or allocation failure.
std::optional<Prepared> prepare(const Config& config) noexcept;

struct Claims {
    std::string iss, aud, sub;
    Role role = Role::Viewer;
    int64_t iat = 0, exp = 0;
    // name and email are display text chosen by a person and must be
    // escaped by whoever prints or stores them.
    std::optional<std::string> email, name, sid, jti;
    std::optional<int64_t> auth_time;
};
struct Result {
    Reason reason = Reason::InternalError;
    // Engaged only on success; refusals never carry assertion text.
    std::optional<Claims> claims = std::nullopt;
};

// Size bounds precede the header comparison. The exact signature length
// is checked after the header, including for an empty alg:none signature.
// Times whose skew bounds cannot fit in int64_t are refused.
Result verify(const Prepared& prepared, Kind expected, std::string_view token,
              int64_t now) noexcept;

struct KeyResult {
    Reason reason = Reason::InternalError;
    std::optional<e2e::Key32> key = std::nullopt;
};
// Strict base64url (unpadded) or standard base64 (padding optional),
// with surrounding ASCII whitespace. Reads at most kMaxKeyFileLength + 1.
KeyResult loadPublicKey(const std::filesystem::path& path) noexcept;

// `anchorbolt-server assertion-selftest` (not in the help): signed tokens,
// claim boundaries and key files. Exit 0 when every check passes.
int cmdSelftest(const std::vector<std::string>& args);

}  // namespace assertion
