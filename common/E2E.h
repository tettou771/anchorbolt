#pragma once

// End-to-end encryption core (stage 1: formats and primitives, not yet used
// by start or serve). Venues seal records to the tenant's public key; only
// browsers and devices that hold the tenant's private key can open them.
// serve stores and relays ciphertext. docs/ARCHITECTURE.md, "E2E encryption
// (core, not yet active)", has the same formats in prose.
//
// Primitives
//   HPKE (RFC 9180) Base mode: DHKEM(X25519, HKDF-SHA256), HKDF-SHA256,
//   AES-256-GCM (AES-128-GCM only for the RFC test vectors).
//   Ed25519 (RFC 8032, pure) signatures by the venue over each envelope.
//   SHA-256 / HMAC / AES-GCM / RNG: TF-PSA-Crypto (PSA Crypto API).
//   X25519 / Ed25519: Monocypher. All keys are raw 32-byte strings.
//
// Every multi-byte integer below is big-endian. "str16" = u16 length + bytes.
//
// AAD (bound into every envelope; built by both ends from the plaintext
// record metadata, never sent as such):
//   u8     ver          1
//   str16  tenant_id
//   str16  app_id
//   u8     kind         Kind below
//   u64    seq
//   i64    time_ms      Unix ms
//   str16  key_id       the tenant key's id (16 bytes, see keyId)
//
// Envelope:
//   u8     ver          1
//   u16    kem_id       0x0020 DHKEM(X25519, HKDF-SHA256)
//   u16    kdf_id       0x0001 HKDF-SHA256
//   u16    aead_id      0x0002 AES-256-GCM
//   str16  key_id       tenant key id, also in the AAD
//   32     enc          HPKE encapsulated key
//   u32    ct_len       >= 16
//   ct_len ct           HPKE ciphertext (AES-GCM tag included)
//   str16  venue_key_id the sealing venue's key id (16 bytes, see venueKeyId)
//   64     sig          Ed25519 by the venue over
//                       "anchorbolt/e2e/v1/envelope-sig" | u32 len(AAD) | AAD
//                       | every envelope byte before sig
//   Nothing may follow sig. HPKE info = "anchorbolt/e2e/v1/" + kindName(kind).
//
// Records under an exported key (log / heartbeat chunks, live frames): the
// envelope's HPKE context exports a 32-byte key ("chunk-key" or "live-key"),
// then each record is AES-256-GCM with
//   nonce = 4 zero bytes | u64 counter
//   AAD   = u8 ver(1) | u8 kind | u64 counter | str16 header
// where header is the record's plaintext header (for live: step, width,
// crop, window size, as sent). A new connection always seals a new envelope
// and so exports a new key: a counter never restarts under the same key.
//
// Tenant key hash (key_id and the pairing code):
//   SHA-256("anchorbolt/tenant-key/v1" | str16 tenant_id | X25519 pk | Ed25519 pk)
//   key_id = its first 16 bytes; pairing code = base32 (RFC 4648, no
//   padding) of its first 20 bytes, 32 characters, 160 bits.
//
// Venue key id: first 16 bytes of
//   SHA-256("anchorbolt/venue-key/v1" | X25519 pk | Ed25519 pk)
//
// Venue certificate (made in the browser by the tenant's Ed25519 key when it
// approves the pairing of one app):
//   u8 ver(1) | str16 tenant_id | str16 app_id | 32 venue X25519 pk
//   | 32 venue Ed25519 pk | 64 sig
//   sig over "anchorbolt/venue-cert/v1" | every byte before sig.
// One certificate per app: it says "this venue key may speak for this app".
// A machine that supervises several apps keeps one venue key and holds one
// certificate per app. Opening or verifying an envelope needs a certificate
// that verified (VerifiedVenue) for the envelope's tenant AND app_id, so a
// venue can never pass its data off as another app's. Callers find the
// certificate by the app (app -> its certificate), never by the envelope's
// venue_key_id.
//
// Rotation statement (new tenant keys, signed by the current tenant Ed25519 key):
//   u8 ver(1) | str16 tenant_id | u64 generation | 32 new X25519 pk
//   | 32 new Ed25519 pk | i64 time_ms | 64 sig
//   sig over "anchorbolt/rotate/v1" | every byte before sig. Accepted only
//   when generation is above the one the verifier holds.
//
// Live stream setup: an envelope of kind Live whose plaintext is
//   u8 ver(1) | u8 len | browser nonce (16-64 bytes)
// The browser checks that the nonce is the one it sent for this stream, then
// uses the exported "live-key" for the frames.
//
// Threads: every call is safe from any thread (PSA calls are serialized
// internally). If PSA fails to initialise, every operation fails: no key is
// made and nothing is sealed or opened.

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace e2e {

using Bytes = std::vector<uint8_t>;
using Key32 = std::array<uint8_t, 32>;   // a public key or other non-secret 32 bytes
using Sig64 = std::array<uint8_t, 64>;

constexpr uint8_t kVersion = 1;
constexpr uint16_t kKemX25519Sha256 = 0x0020;
constexpr uint16_t kKdfHkdfSha256 = 0x0001;
constexpr uint16_t kAeadAes128Gcm = 0x0001;   // test vectors only
constexpr uint16_t kAeadAes256Gcm = 0x0002;
constexpr size_t kKeyIdLen = 16;
constexpr size_t kPairingHashBytes = 20;
constexpr size_t kMinBrowserNonce = 16, kMaxBrowserNonce = 64;

// 32 secret bytes, wiped when destroyed.
struct Secret32 {
    std::array<uint8_t, 32> b{};
    Secret32() = default;
    Secret32(const Secret32&) = default;
    Secret32& operator=(const Secret32&) = default;
    ~Secret32();
    uint8_t* data() { return b.data(); }
    const uint8_t* data() const { return b.data(); }
};

// Overwrite memory with zeros in a way the compiler keeps.
void wipe(void* p, size_t n);
inline void wipe(Bytes& b) { wipe(b.data(), b.size()); }
// Constant-time equality (for equal lengths; different lengths are unequal).
bool ctEqual(const uint8_t* a, const uint8_t* b, size_t n);
bool ctEqual(const Bytes& a, const Bytes& b);

// Initialise PSA Crypto (once; later calls return the first result). Every
// other function calls it, so callers need not; it is here for a clear error
// at startup.
bool init();

// OS-seeded CSPRNG (psa_generate_random). False when PSA is unusable.
bool randomBytes(uint8_t* out, size_t n);

// --- keys ---

struct X25519Pair { Secret32 sk; Key32 pk{}; };
struct Ed25519Pair { Secret32 seed; Key32 pk{}; };   // seed = RFC 8032 private key

std::optional<X25519Pair> x25519Generate();
X25519Pair x25519FromSecret(const Secret32& sk);
std::optional<Ed25519Pair> ed25519Generate();
Ed25519Pair ed25519FromSeed(const Secret32& seed);
Sig64 ed25519Sign(const Secret32& seed, const uint8_t* msg, size_t len);
bool ed25519Verify(const Key32& pk, const uint8_t* msg, size_t len, const Sig64& sig);

// False when PSA is unusable (out is then zeroed).
bool sha256(const uint8_t* p, size_t n, Key32& out);

// --- HPKE (RFC 9180), Base mode ---

namespace hpke {

class Context {
public:
    uint16_t aead = kAeadAes256Gcm;
    Bytes key, baseNonce, exporterSecret;
    uint64_t seq = 0;
    ~Context();
    std::optional<Bytes> seal(const Bytes& aad, const Bytes& pt);
    std::optional<Bytes> open(const Bytes& aad, const Bytes& ct);
    // RFC 9180 5.3 Export. Empty on failure.
    Bytes exportSecret(const Bytes& exporterContext, size_t len) const;
};

// skE: a fixed ephemeral secret for the test vectors; null = fresh random.
// False on an unsupported AEAD, a failed RNG, or an all-zero X25519 output
// (a low-order public key, RFC 9180 7.1.4).
bool setupBaseS(uint16_t aead, const Key32& pkR, const Bytes& info, Key32& enc, Context& ctx,
                const Secret32* skE = nullptr);
bool setupBaseR(uint16_t aead, const Key32& enc, const X25519Pair& recipient, const Bytes& info,
                Context& ctx);
// RFC 9180 7.1.3 DeriveKeyPair (test vectors).
X25519Pair deriveKeyPair(const Bytes& ikm);

} // namespace hpke

// --- formats ---

enum class Kind : uint8_t {
    Log = 1,         // log text and log chunks
    Thumb = 2,       // thumbnails
    Screenshot = 3,  // full screenshots
    Heartbeat = 4,   // heartbeat and its 5-minute chunks
    Health = 5,      // health replies
    Event = 6,       // event bodies (alerts included)
    Meta = 7,        // app name and descriptions
    Live = 8,        // live stream setup
    MemberKey = 9,   // tenant private key wrapped for a member or device
};
// "log", "thumb", ... ; nullptr for a value outside the enum.
const char* kindName(Kind k);
std::optional<Kind> kindFromByte(uint8_t b);
// "anchorbolt/e2e/v1/" + kindName(k)
Bytes infoFor(Kind k);

// The plaintext metadata a record travels with.
struct Meta {
    std::string tenantId, appId;
    Kind kind = Kind::Log;
    uint64_t seq = 0;
    int64_t timeMs = 0;
};
// Empty when a string is longer than 65535 bytes.
Bytes buildAad(const Meta& m, const Bytes& keyId);

struct Envelope {
    uint8_t ver = kVersion;
    uint16_t kem = kKemX25519Sha256, kdf = kKdfHkdfSha256, aead = kAeadAes256Gcm;
    Bytes keyId;
    Key32 enc{};
    Bytes ct;
    Bytes venueKeyId;
    Sig64 sig{};
};
Bytes encodeEnvelope(const Envelope& e);
// Strict: exact lengths, nothing trailing. Any ver/suite is decoded; open()
// and verifyEnvelope() refuse what they do not support.
std::optional<Envelope> decodeEnvelope(const Bytes& b);
// The bytes the venue signs: tag | u32 len(aad) | aad | envelope before sig.
Bytes envelopeSigInput(const Bytes& aad, const Envelope& e);

// The tenant's public half, as venues hold it.
struct TenantPublic {
    std::string tenantId;
    Key32 x25519{}, ed25519{};
};
struct TenantSecret {
    TenantPublic pub;
    Secret32 x25519Sk;   // the decryption key; the Ed25519 seed is not needed to open
};
// These fail closed when hashing fails: nullopt / empty.
std::optional<Key32> tenantKeyHash(const TenantPublic& t);
Bytes keyId(const TenantPublic& t);                // 16 bytes, empty on failure
std::string pairingCode(const TenantPublic& t);    // 32 base32 characters, empty on failure
// Case-insensitive; ignores '-' and spaces; constant-time on the hash bytes.
// False when hashing fails.
bool pairingCodeMatches(const TenantPublic& t, const std::string& code);

// The venue's key pair: X25519 (for data sent to the venue later, e.g. live
// input) and Ed25519 (signs every envelope).
struct VenueKey {
    X25519Pair x;
    Ed25519Pair ed;
};
struct VenuePublic {
    Key32 x25519{}, ed25519{};
};
VenuePublic venuePublic(const VenueKey& v);
Bytes venueKeyId(const VenuePublic& v);   // 16 bytes, empty on failure

// A venue certificate that verified under a tenant key. Only
// verifyVenueCert() makes one, so open() and verifyEnvelope() cannot be
// handed an unchecked venue key.
class VerifiedVenue {
public:
    const std::string& tenantId() const { return tenantId_; }
    const std::string& appId() const { return appId_; }
    const VenuePublic& venue() const { return venue_; }
    const Bytes& tenantKeyId() const { return tenantKeyId_; }   // the key that signed it
private:
    VerifiedVenue() = default;
    std::string tenantId_, appId_;
    VenuePublic venue_;
    Bytes tenantKeyId_;
    friend std::optional<VerifiedVenue> verifyVenueCert(const Bytes& cert,
                                                        const TenantPublic& tenant);
};
std::optional<VenueKey> venueKeyGenerate();

// Where start keeps the venue key: <state base>/venue-key.json.
std::filesystem::path venueKeyPath();
// Load the venue key from `file`, or create it (owner-only) when the file
// does not exist. A file that exists but is unreadable, malformed, does not
// match its own public keys, or (POSIX) can be read by other users is an
// error, never silently replaced: err says what to do.
std::optional<VenueKey> loadOrCreateVenueKey(const std::filesystem::path& file, std::string* err);

// What a sealed envelope may also hand back: a key exported from its HPKE
// context for the records that follow.
enum class Export { None, ChunkKey, LiveKey };
const char* exportLabel(Export e);   // "chunk-key" / "live-key"

// Seal `pt` to the tenant and sign it with the venue key. With exp != None,
// *exported receives the 32-byte record key. Empty on failure.
std::optional<Bytes> seal(const Meta& m, const TenantPublic& to, const VenueKey& from,
                          const Bytes& pt, Export exp = Export::None,
                          Secret32* exported = nullptr);
// Verify the venue signature and the suite without any secret (what serve
// can do). The AAD is rebuilt from m and the envelope's key_id. `from` must
// be the certificate of m.appId under m.tenantId; anything else fails.
bool verifyEnvelope(const Meta& m, const Bytes& envelope, const VerifiedVenue& from);
// Verify as above, check that the certificate was signed by this tenant key
// and that key_id is this tenant key's, then open. Empty on any failure.
std::optional<Bytes> open(const Meta& m, const Bytes& envelope, const TenantSecret& tenant,
                          const VerifiedVenue& from, Export exp = Export::None,
                          Secret32* exported = nullptr);

// --- records under an exported key ---

Bytes recordAad(Kind kind, uint64_t counter, const Bytes& header);
// counter UINT64_MAX is refused. Empty / nullopt on failure.
std::optional<Bytes> recordSeal(const Secret32& key, Kind kind, uint64_t counter,
                                const Bytes& header, const Bytes& pt);
std::optional<Bytes> recordOpen(const Secret32& key, Kind kind, uint64_t counter,
                                const Bytes& header, const Bytes& ct);

// Sender side: counters 0, 1, 2, ... never reused.
class RecordSealer {
public:
    RecordSealer(const Secret32& key, Kind kind) : key_(key), kind_(kind) {}
    // Returns the counter used, or nullopt (exhausted or failed).
    std::optional<uint64_t> seal(const Bytes& header, const Bytes& pt, Bytes& ct);
private:
    Secret32 key_;
    Kind kind_;
    uint64_t next_ = 0;
};
// Receiver side: each counter must be above the last one accepted (a replay
// or a reordering is refused).
class RecordOpener {
public:
    RecordOpener(const Secret32& key, Kind kind) : key_(key), kind_(kind) {}
    std::optional<Bytes> open(uint64_t counter, const Bytes& header, const Bytes& ct);
private:
    Secret32 key_;
    Kind kind_;
    bool any_ = false;
    uint64_t last_ = 0;
};

// --- live stream setup ---

// m.kind must be Kind::Live. *liveKey receives the frame key.
std::optional<Bytes> liveSetupSeal(const Meta& m, const TenantPublic& to, const VenueKey& from,
                                   const Bytes& browserNonce, Secret32& liveKey);
std::optional<Secret32> liveSetupOpen(const Meta& m, const Bytes& envelope,
                                      const TenantSecret& tenant, const VerifiedVenue& from,
                                      const Bytes& browserNonce);

// --- venue certificate ---

struct VenueCert {
    uint8_t ver = kVersion;
    std::string tenantId, appId;
    VenuePublic venue;
    Sig64 sig{};
};
Bytes encodeVenueCert(const VenueCert& c);
std::optional<VenueCert> decodeVenueCert(const Bytes& b);
Bytes venueCertSigInput(const VenueCert& c);
// Sign with the tenant's Ed25519 seed; returns the encoded certificate.
Bytes signVenueCert(VenueCert c, const Secret32& tenantEdSeed);
// Decode, then check version, tenant id and the tenant signature.
std::optional<VerifiedVenue> verifyVenueCert(const Bytes& cert, const TenantPublic& tenant);

// --- rotation statement ---

struct Rotation {
    uint8_t ver = kVersion;
    std::string tenantId;
    uint64_t generation = 0;
    Key32 newX25519{}, newEd25519{};
    int64_t timeMs = 0;
    Sig64 sig{};
};
Bytes encodeRotation(const Rotation& r);
std::optional<Rotation> decodeRotation(const Bytes& b);
Bytes rotationSigInput(const Rotation& r);
// Sign with the CURRENT tenant Ed25519 seed; returns the encoded statement.
Bytes signRotation(Rotation r, const Secret32& currentEdSeed);
// Accept only a statement for this tenant, signed by its current Ed25519 key,
// whose generation is above currentGeneration.
std::optional<Rotation> verifyRotation(const Bytes& stmt, const TenantPublic& current,
                                       uint64_t currentGeneration);

// --- encodings ---

std::string base64url(const uint8_t* p, size_t n);   // no padding
inline std::string base64url(const Bytes& b) { return base64url(b.data(), b.size()); }
// Strict: no padding, no whitespace, canonical trailing bits.
std::optional<Bytes> base64urlDecode(const std::string& s);
std::string base32(const uint8_t* p, size_t n);      // RFC 4648 alphabet, no padding
std::string hex(const uint8_t* p, size_t n);
inline std::string hex(const Bytes& b) { return hex(b.data(), b.size()); }
std::optional<Bytes> fromHex(const std::string& h);

// `anchorbolt e2e-selftest` (hidden from help): RFC vectors, negative tests
// and the C++ half of scripts/dev/e2e-smoke.sh. E2ESelftest.cpp.
int cmdSelftest(const std::vector<std::string>& args);

} // namespace e2e
