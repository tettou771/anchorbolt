#pragma once

// End-to-end encryption core (stage 1: formats and primitives, not yet used
// by start or serve). Venues seal records to the tenant's public key; only
// browsers and devices that hold the tenant's private key can open them.
// serve stores and relays ciphertext. docs/ARCHITECTURE.md, "E2E encryption
// (core, not yet active)", has the same formats in prose.
//
// Everything is hybrid: a key exchange of X25519 AND ML-KEM-768, a signature
// of Ed25519 AND ML-DSA-44. Breaking one half of either gains nothing.
//
// Primitives
//   HPKE (RFC 9180) Base mode with KEM 0x647a, MLKEM768-X25519
//   (draft-ietf-hpke-pq-05 section 8.2; the same construction as X-Wing,
//   draft-connolly-cfrg-xwing-kem-11), HKDF-SHA256, AES-256-GCM.
//   Signatures: the composite id-MLDSA44-Ed25519-SHA512 (RFC 10073) with an
//   empty ctx: what is signed starts with one of the tags below instead.
//   SHA-256 / HMAC / AES-GCM / RNG: TF-PSA-Crypto (PSA Crypto API).
//   X25519 / Ed25519 / SHA-512: Monocypher. ML-KEM / SHA-3: mlkem-native.
//   ML-DSA: mldsa-native.
//
// Every multi-byte integer below is big-endian. "str16" = u16 length + bytes.
// tenant_id and app_id are valid UTF-8 (no overlong forms, no surrogates).
// Any other name is refused when it is written and when it is read, here and
// in the browser. The bytes are the name: they are compared as they are, with
// no normalization, and a leading U+FEFF is part of the name.
//
// Suites. Numbers are in what is hashed or signed, so none can be changed:
//   kem_id 0x647a, kdf_id 0x0001, aead_id 0x0002: HPKE registry numbers.
//   sig_id 0x0027: 39, the last arc of the algorithm's OID
//   1.3.6.1.5.5.7.6.39 (RFC 10073 section 6).
// A reader accepts exactly the suite of the key it has pinned. It never
// chooses one by the number in a message: any other number is refused.
//
// "keys", a pair of public keys with their suites (2564 bytes):
//   u16    kem_id       0x647a
//   1216   KEM pk       ML-KEM-768 (1184) | X25519 (32)
//   u16    sig_id       0x0027
//   1344   signature pk ML-DSA-44 (1312) | Ed25519 (32)
//
// "sig", a composite signature (2484 bytes): ML-DSA-44 (2420) | Ed25519 (64).
//   It is not unique per message (RFC 10073 claims no strong unforgeability
//   against a quantum attacker): never use its bytes as an id or to detect
//   a replay.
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
//   u16    kem_id       0x647a
//   u16    kdf_id       0x0001 HKDF-SHA256
//   u16    aead_id      0x0002 AES-256-GCM
//   u16    sig_id       0x0027
//   str16  key_id       tenant key id, also in the AAD
//   1120   enc          HPKE encapsulated key: ML-KEM-768 ct (1088) | X25519 (32)
//   u32    ct_len       >= 16
//   ct_len ct           HPKE ciphertext (AES-GCM tag included)
//   str16  venue_key_id the sealing venue's key id (16 bytes, see venueKeyId)
//   2484   sig          by the venue over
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
//   SHA-256("anchorbolt/tenant-key/v1" | str16 tenant_id | keys)
//   key_id = its first 16 bytes; pairing code = base32 (RFC 4648, no
//   padding) of its first 20 bytes, 32 characters, 160 bits.
//
// Venue key id: first 16 bytes of
//   SHA-256("anchorbolt/venue-key/v1" | keys)
//
// The tenant has two secrets, in two types and two exported forms:
//   TenantSecret      decrypts; every member and device gets it.
//     "anchorbolt/tenant-decrypt-key/v1" | str16 tenant_id | u16 kem_id
//     | 32 KEM seed
//   TenantSigningKey  signs venue certificates and rotation statements;
//                     admins only.
//     "anchorbolt/tenant-signing-key/v1" | str16 tenant_id | u16 sig_id
//     | 32 ML-DSA seed | 32 Ed25519 seed
//
// Venue certificate (made in an admin's browser with the tenant's signing key
// when it approves the pairing of one app):
//   u8 ver(1) | u16 sig_id | str16 tenant_id | str16 app_id | u64 generation
//   | keys (the venue's) | sig
//   sig over "anchorbolt/venue-cert/v1" | every byte before sig.
// One certificate per app: it says "this venue key may speak for this app".
// A machine that supervises several apps keeps one venue key and holds one
// certificate per app. Opening or verifying an envelope needs a certificate
// that verified (VerifiedVenue) for the envelope's tenant AND app_id, so a
// venue can never pass its data off as another app's. Callers find the
// certificate by the app (app -> its certificate), never by the envelope's
// venue_key_id. The generation starts at 1 and grows each time the app gets
// another certificate. The verifier remembers, per app, the highest
// generation it has accepted and that certificate's venue key id
// (RememberedCert): a lower generation, or another key at the same one, is
// refused, so an old certificate cannot be played back.
// A certificate stays valid while the tenant's signing key is unchanged. When
// only the decryption key is replaced, nothing is re-issued, but the same
// bytes must be verified again under the new tenant public key: open()
// refuses a VerifiedVenue made under the old one. When the signing key is
// replaced every certificate is re-issued, and each app's generation
// continues from its last value. It never restarts at 1, or readers that
// remember the earlier one refuse the new certificate.
//
// Rotation statement (new tenant keys, signed by the current signing key):
//   u8 ver(1) | u16 sig_id | str16 tenant_id | 32 from_hash | u64 generation
//   | keys (the tenant's new ones) | i64 time_ms | sig
//   sig over "anchorbolt/rotate/v1" | every byte before sig. from_hash is the
//   full tenant key hash of the key it replaces. Accepted only by a holder of
//   exactly that key, and only when generation is above the one it holds. So
//   the decryption key can be replaced on its own: a statement of an earlier
//   step, signed by the same signing key, takes nobody back.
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
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace e2e {

using Bytes = std::vector<uint8_t>;
using Key32 = std::array<uint8_t, 32>;   // a public key or other non-secret 32 bytes
using Sig64 = std::array<uint8_t, 64>;

constexpr size_t kKemPublicLen = 1184 + 32;       // ML-KEM-768 | X25519
constexpr size_t kKemEncLen = 1088 + 32;          // ML-KEM-768 ct | X25519
constexpr size_t kSigPublicLen = 1312 + 32;       // ML-DSA-44 | Ed25519
constexpr size_t kSignatureLen = 2420 + 64;       // ML-DSA-44 | Ed25519
using KemPublic = std::array<uint8_t, kKemPublicLen>;
using KemEnc = std::array<uint8_t, kKemEncLen>;
using SigPublic = std::array<uint8_t, kSigPublicLen>;
using Signature = std::array<uint8_t, kSignatureLen>;

constexpr uint8_t kVersion = 1;
constexpr uint16_t kKemMlkem768X25519 = 0x647a;
constexpr uint16_t kSigMldsa44Ed25519 = 0x0027;
constexpr uint16_t kKdfHkdfSha256 = 0x0001;
constexpr uint16_t kAeadAes128Gcm = 0x0001;   // key schedule vectors only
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

// The hybrid KEM key: 32 secret bytes (the X-Wing decapsulation key) that
// both private halves are derived from. Only the seed is ever stored.
struct KemPair { Secret32 seed; KemPublic pk{}; };
std::optional<KemPair> kemGenerate();
std::optional<KemPair> kemFromSeed(const Secret32& seed);
// The checks of a public key that came from outside: the ML-KEM half is
// well-formed (FIPS 203 7.2) and the X25519 half is not a low-order point.
bool kemPublicValid(const KemPublic& pk);
// Encapsulate / decapsulate (X-Wing draft-11, 5.4 and 5.5). eseed: 64 fixed
// bytes for the test vectors (ML-KEM m | X25519 secret); null = fresh random.
// Both refuse a low-order X25519 share, encapsulation also a malformed
// ML-KEM key. A changed ML-KEM half gives another secret, not an error.
bool kemEncap(const KemPublic& pk, KemEnc& enc, Secret32& ss, const Bytes* eseed = nullptr);
bool kemDecap(const Secret32& seed, const KemEnc& enc, Secret32& ss);
// How many kemDecap() calls there were. For the selftest: a bad signature
// must stop open() before the private key is used.
uint64_t kemDecapCount();

// The check of a signature public key that came from outside. The Ed25519 half
// must have y below p and not be a point of small order; for those, one
// signature can hold for many messages. The ML-DSA half has no bad values.
bool sigPublicValid(const SigPublic& pk);

// The composite signature key. The two halves are made for this and used
// for nothing else (RFC 10073 section 9.3).
struct SigPair { Secret32 mldsaSeed, edSeed; SigPublic pk{}; };
std::optional<SigPair> sigGenerate();
std::optional<SigPair> sigFromSeeds(const Secret32& mldsaSeed, const Secret32& edSeed);
// RFC 10073 Composite-ML-DSA.Sign / Verify. ctx is empty in every AnchorBolt
// format; the test vectors use it. Verify needs both halves to be valid.
bool sigSign(const SigPair& key, const Bytes& msg, Signature& sig, const Bytes& ctx = {});
bool sigVerify(const SigPublic& pk, const Bytes& msg, const Signature& sig, const Bytes& ctx = {});

// Ed25519 alone (RFC 8032): a half of the above, exposed for its vectors.
// Verify refuses A and R as sigPublicValid() does, then is Monocypher's (S < L,
// the cofactored equation). WebCrypto checks sB - hA = R without the cofactor:
// a signature that holds only with the cofactor verifies here and not in a
// browser (see "Limit" in docs/ARCHITECTURE.md).
struct Ed25519Pair { Secret32 seed; Key32 pk{}; };
Ed25519Pair ed25519FromSeed(const Secret32& seed);
Sig64 ed25519Sign(const Secret32& seed, const uint8_t* msg, size_t len);
bool ed25519Verify(const Key32& pk, const uint8_t* msg, size_t len, const Sig64& sig);
// The public-key point check used by ed25519Verify().
bool ed25519PublicValid(const Key32& pk);

// False when PSA is unusable (out is then zeroed).
bool sha256(const uint8_t* p, size_t n, Key32& out);

// --- HPKE (RFC 9180), Base mode ---

namespace hpke {

class Context {
public:
    uint16_t kem = kKemMlkem768X25519, aead = kAeadAes256Gcm;
    Bytes key, baseNonce, exporterSecret;
    uint64_t seq = 0;   // the next one; seal() takes it even when it fails
    ~Context();
    std::optional<Bytes> seal(const Bytes& aad, const Bytes& pt);
    std::optional<Bytes> open(const Bytes& aad, const Bytes& ct);
    // RFC 9180 5.3 Export. Empty on failure.
    Bytes exportSecret(const Bytes& exporterContext, size_t len) const;
private:
    std::mutex m_;   // seq
};

// KEM 0x647a, HKDF-SHA256, AES-256-GCM; nothing else. False on a failed RNG,
// a malformed key or an all-zero X25519 output (RFC 9180 7.1.4). eseed as in
// kemEncap().
bool setupBaseS(const KemPublic& pkR, const Bytes& info, KemEnc& enc, Context& ctx,
                const Bytes* eseed = nullptr);
bool setupBaseR(const KemEnc& enc, const Secret32& seedR, const Bytes& info, Context& ctx);
// The RFC 9180 5.1 key schedule (Base mode, HKDF-SHA256) from a KEM shared
// secret. The suite numbers are inputs so that the published vectors, which
// use other suites, can check it; setupBase* pass the only suite in use.
bool keySchedule(uint16_t kem, uint16_t aead, const Bytes& sharedSecret, const Bytes& info,
                 Context& ctx);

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
    // 9 is reserved (the tenant decryption key wrapped for a member or
    // device): it needs a format of its own, as an Envelope is always signed
    // by a venue. Refused everywhere until then; never use it for another kind.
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
// Empty when a name is not valid UTF-8 or longer than 65535 bytes.
Bytes buildAad(const Meta& m, const Bytes& keyId);

struct Envelope {
    uint8_t ver = kVersion;
    uint16_t kem = kKemMlkem768X25519, kdf = kKdfHkdfSha256, aead = kAeadAes256Gcm;
    uint16_t sigId = kSigMldsa44Ed25519;
    Bytes keyId;
    KemEnc enc{};
    Bytes ct;
    Bytes venueKeyId;
    Signature sig{};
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
    KemPublic kem{};
    SigPublic sig{};
};
// What every member holds: it decrypts, and that is all it can do.
struct TenantSecret {
    TenantPublic pub;
    Secret32 kemSeed;
};
// What only admins hold. A separate type with no conversion to or from
// TenantSecret, and nothing takes both, so that sharing the one can never
// carry the other along.
struct TenantSigningKey {
    std::string tenantId;
    SigPair key;
};
// The exported forms (see the top). Importing needs the tenant public keys
// the caller already trusts and fails when the secret is not theirs. Each
// refuses the other's form. Empty / nullopt on failure; the caller wipes.
Bytes exportTenantSecret(const TenantSecret& s);
std::optional<TenantSecret> importTenantSecret(const Bytes& b, const TenantPublic& pinned);
Bytes exportTenantSigningKey(const TenantSigningKey& k);
std::optional<TenantSigningKey> importTenantSigningKey(const Bytes& b, const TenantPublic& pinned);

// These fail closed when hashing fails: nullopt / empty.
std::optional<Key32> tenantKeyHash(const TenantPublic& t);
Bytes keyId(const TenantPublic& t);                // 16 bytes, empty on failure
std::string pairingCode(const TenantPublic& t);    // 32 base32 characters, empty on failure
// Case-insensitive; ignores '-' and spaces; constant-time on the hash bytes.
// False when hashing fails, and for a tenant key that sigPublicValid() refuses.
bool pairingCodeMatches(const TenantPublic& t, const std::string& code);

// The venue's keys: a KEM key (for data sent to the venue later, e.g. live
// input) and a signature key (signs every envelope).
struct VenueKey {
    KemPair kem;
    SigPair sig;
};
struct VenuePublic {
    KemPublic kem{};
    SigPublic sig{};
};
VenuePublic venuePublic(const VenueKey& v);
Bytes venueKeyId(const VenuePublic& v);   // 16 bytes, empty on failure

class VerifiedVenue;

// What a reader has to remember of one app's certificate between runs: the
// highest generation it accepted and the venue key id at that generation.
// verifyVenueCert() cannot be called without one. There is no default: a
// reader that has never accepted a certificate for the app says none().
class RememberedCert {
public:
    static RememberedCert none();
    // From storage. Generation 0 or an id that is not 16 bytes (never
    // written, damaged) makes a memory under which every certificate is
    // refused.
    static RememberedCert of(uint64_t generation, const Bytes& venueKeyId);
    // A higher generation, or the same one with the same venue key.
    bool allows(uint64_t generation, const Bytes& venueKeyId) const;
private:
    RememberedCert() = default;
    bool none_ = false;
    uint64_t generation_ = 0;
    Bytes venueKeyId_;
};

// A venue certificate that verified under a tenant key. Only
// verifyVenueCert() makes one, so open() and verifyEnvelope() cannot be
// handed an unchecked venue key.
class VerifiedVenue {
public:
    const std::string& tenantId() const { return tenantId_; }
    const std::string& appId() const { return appId_; }
    uint64_t generation() const { return generation_; }
    const VenuePublic& venue() const { return venue_; }
    const Bytes& venueKeyId() const { return venueKeyId_; }
    // What to store and pass for this app's next certificate.
    RememberedCert remembered() const { return RememberedCert::of(generation_, venueKeyId_); }
    const Bytes& tenantKeyId() const { return tenantKeyId_; }   // the key that signed it
private:
    VerifiedVenue() = default;
    std::string tenantId_, appId_;
    uint64_t generation_ = 0;
    VenuePublic venue_;
    Bytes venueKeyId_, tenantKeyId_;
    friend std::optional<VerifiedVenue> verifyVenueCert(const Bytes& cert,
                                                        const TenantPublic& tenant,
                                                        const std::string& expectedAppId,
                                                        const RememberedCert& remembered);
};
std::optional<VenueKey> venueKeyGenerate();

// Where start keeps the venue key: <state base>/venue-key.json.
std::filesystem::path venueKeyPath();
// Load the venue key from `file`, or create it (owner-only) when the file
// does not exist. A file that exists but is unreadable, malformed, does not
// match its own public keys, or (POSIX) can be read by other users is an
// error, never silently replaced: err says what to do. When several processes
// create it at once, all of them return the key of the one that was first.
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
// Verify the venue signature (both halves) and the suite without any secret
// (what serve can do). The AAD is rebuilt from m and the envelope's key_id. `from` must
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

// Sender side: counters 0, 1, 2, ... never reused. seal() may be called from
// several threads. A call that fails has used its counter up, so a receiver
// may see a gap. Not copyable: a copy would use the same counters again.
class RecordSealer {
public:
    RecordSealer(const Secret32& key, Kind kind) : key_(key), kind_(kind) {}
    // Returns the counter used, or nullopt (exhausted or failed).
    std::optional<uint64_t> seal(const Bytes& header, const Bytes& pt, Bytes& ct);
private:
    std::mutex m_;   // next_
    Secret32 key_;
    Kind kind_;
    uint64_t next_ = 0;
    friend struct RecordSealerTest;   // the selftest starts it near the end
};
// Receiver side: each counter must be above the last one accepted (a replay
// or a reordering is refused). Of several threads that open the same record,
// one gets it. A record that does not authenticate changes nothing.
class RecordOpener {
public:
    RecordOpener(const Secret32& key, Kind kind) : key_(key), kind_(kind) {}
    std::optional<Bytes> open(uint64_t counter, const Bytes& header, const Bytes& ct);
private:
    std::mutex m_;   // any_, last_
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
    uint16_t sigId = kSigMldsa44Ed25519;
    std::string tenantId, appId;
    uint64_t generation = 0;   // 1, 2, ... per app; 0 is refused on both sides
    VenuePublic venue;
    Signature sig{};
};
Bytes encodeVenueCert(const VenueCert& c);
// Refuses a venue key of any other suite than the one above.
std::optional<VenueCert> decodeVenueCert(const Bytes& b);
Bytes venueCertSigInput(const VenueCert& c);
// Sign with the tenant's signing key; returns the encoded certificate. Empty
// when the key is another tenant's, the generation is 0 or a name is not
// valid UTF-8.
Bytes signVenueCert(VenueCert c, const TenantSigningKey& key);
// expectedAppId: the app the caller asked a certificate for. Without it, a
// server could answer with another app's old certificate, and storing that
// would take the other app back to an old venue key.
// Decode, then check version, suite, tenant id, app id, that `remembered`
// (what the caller has kept for this app) allows its generation and venue key, the
// tenant signature (over the bytes as they arrived), and that the venue's
// keys pass kemPublicValid() and sigPublicValid(). Generation 0 is always
// refused.
std::optional<VerifiedVenue> verifyVenueCert(const Bytes& cert, const TenantPublic& tenant,
                                             const std::string& expectedAppId,
                                             const RememberedCert& remembered);

// --- rotation statement ---

struct Rotation {
    uint8_t ver = kVersion;
    uint16_t sigId = kSigMldsa44Ed25519;
    std::string tenantId;
    Key32 fromHash{};   // tenantKeyHash() of the key it replaces; signRotation() sets it
    uint64_t generation = 0;
    KemPublic newKem{};
    SigPublic newSig{};
    int64_t timeMs = 0;
    Signature sig{};
};
Bytes encodeRotation(const Rotation& r);
std::optional<Rotation> decodeRotation(const Bytes& b);
Bytes rotationSigInput(const Rotation& r);
// from: the tenant keys being replaced; key: their signing key. Returns the
// encoded statement, or empty when the two do not belong together, the
// generation is 0 or the new keys are the ones being replaced.
Bytes signRotation(Rotation r, const TenantPublic& from, const TenantSigningKey& key);
// Accept only a statement for this tenant that rotates from exactly
// `current`, is signed by its signing key, has a generation above
// currentGeneration (0 for a holder that does not know it) and new keys that
// pass kemPublicValid() and sigPublicValid().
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
