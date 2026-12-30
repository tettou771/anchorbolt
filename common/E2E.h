#pragma once

// End-to-end encryption core. Serve records tenant keys and statements;
// venue records are not yet encrypted. HPKE encrypts to the tenant's public
// key; only holders of the tenant's private key can open the ciphertext.
// docs/ARCHITECTURE.md, "E2E encryption (server state preview)", has the same
// formats in prose.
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
// tenant_id is non-empty; tenant_id and app_id are valid UTF-8
// (no overlong forms, no surrogates).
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
// encodeKeys() writes this layout; decodeKeys() reads it strictly.
//
// "sig", a composite signature (2484 bytes): ML-DSA-44 (2420) | Ed25519 (64).
//   It is not unique per message (RFC 10073 claims no strong unforgeability
//   against a quantum attacker): never use its bytes as an id or to detect
//   a replay.
//
// AAD (built by both ends from the plaintext record metadata, never sent
// as such), used with HPKE info "anchorbolt/e2e/v2/" + kindName(kind):
//   u8     ver          2
//   str16  tenant_id
//   str16  app_id
//   u8     kind         Kind below
//   u64    seq
//   i64    time_ms      Unix ms
//   str16  key_id       the tenant key's id (16 bytes, see keyId)
//
// Unsigned envelope (format version 2), HPKE Base mode, one seal at seq 0:
//   u8 ver(2) | u16 kem_id | u16 kdf_id | u16 aead_id | str16 key_id
//   | 1120 enc | u32 ct_len | ct (including the 16-byte GCM tag).
// Size = plaintext + 1165. Opening checks key_id before decapsulation.
// Envelope format version 1 was used by an earlier signed form and is refused.
// Envelopes and records carry no signature: anyone with the tenant's public
// key can make one. Opening proves only that it was made for this key and
// this metadata, not who made it.
//
// Records under an exported key (log / heartbeat chunks, live frames): the
// key is 32 bytes, exported from an HPKE context ("chunk-key" or "live-key").
// Each record is AES-256-GCM with
//   nonce = 4 zero bytes | u64 counter
//   AAD   = u8 ver(2) | u8 kind | u64 counter | str16 header
// where header is the record's plaintext header. A fresh HPKE context
// exports a fresh key: a counter never restarts under the same key.
//
// A key record (kind 10) is an envelope whose plaintext is an 8-byte epoch
// id (ek); its exported "chunk-key" is that epoch's data key. Opening checks
// the plaintext against the expected ek. Kind 9 is reserved and refused.
// Epoch record header (version 2):
//   u8 ver(2) | str16 tenant_id | str16 app_id | u8 kind | u64 seq
//   | i64 at_ms (sender's Unix ms) | 8 ek.
// Epoch records use counter = seq across all kinds, excluding kind key.
// EpochSealer takes caller-supplied seqs once per data key. A repeated or
// decreasing seq starts a new epoch and returns its key record alongside
// the first encrypted record. Excessive epoch changes fail it permanently.
//
// Tenant key hash (key_id and the pairing code):
//   SHA-256("anchorbolt/tenant-key/v1" | str16 tenant_id | keys)
//   key_id = its first 16 bytes; pairing code = base32 (RFC 4648, no
//   padding) of its first 20 bytes, 32 characters, 160 bits.
//
// The user key is one random 32-byte secret. Public HKDF-SHA256 derives
// the KEM and signature seeds, with the tenant id in the salt. Its abk1-
// text form is grouped base32 of the secret and a four-byte SHA-256 check.
// Each byte format has its own version number, counted on its own: changing
// one format never changes another's number.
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
// Threads: every call is safe from any thread (PSA calls are serialized
// internally). If PSA fails to initialise, every operation fails: no key is
// made and nothing is sealed or opened.

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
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

constexpr uint8_t kAadVersion = 2;          // the AAD of buildAad()
constexpr uint8_t kRecordAadVersion = 2;    // the AAD of recordAad()
constexpr uint8_t kEnvelopeVersion = 2;     // the unsigned envelope
constexpr uint8_t kRecordHeaderVersion = 2; // the record header of an epoch record
constexpr uint8_t kRotationVersion = 1;     // the rotation statement
constexpr uint8_t kOffVersion = 1;          // the off statement
constexpr char kOffTag[] = "anchorbolt/e2e-off/v1";
constexpr char kRotateTag[] = "anchorbolt/rotate/v1";
constexpr uint8_t kOffModeKeepKey = 0;       // stop encrypting, keep the pinned key
constexpr int64_t kOffMaxLifetimeMs = 30LL * 24 * 60 * 60 * 1000;
constexpr int64_t kOffMaxAheadMs = 24LL * 60 * 60 * 1000;
constexpr uint16_t kKemMlkem768X25519 = 0x647a;
constexpr uint16_t kSigMldsa44Ed25519 = 0x0027;
constexpr uint16_t kKdfHkdfSha256 = 0x0001;
constexpr uint16_t kAeadAes128Gcm = 0x0001;   // key schedule vectors only
constexpr uint16_t kAeadAes256Gcm = 0x0002;
constexpr size_t kKeyIdLen = 16;
constexpr size_t kPairingHashBytes = 20;
// A signer signs only generations below 2^32 (the browser core refuses the
// rest), so a holder starting at 0 accepts every statement a correct signer
// makes. A lower limit would keep a newly paired holder from following a long chain.
constexpr uint64_t kMaxGenerationStep = 1ULL << 32;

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

// --- HKDF ---

// HKDF-SHA256 (RFC 5869). Each returns empty on failure: a PRK shorter than
// 32 bytes, L of 0 or above 255 * 32, or an unusable PSA. The results are
// secrets: the caller wipes them.
Bytes hkdfExtract(const Bytes& salt, const Bytes& ikm);            // the PRK, 32 bytes
Bytes hkdfExpand(const Bytes& prk, const Bytes& info, size_t L);
Bytes hkdf(const Bytes& ikm, const Bytes& salt, const Bytes& info, size_t L);   // Extract, then Expand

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
// How many kemDecap() calls there were; for the selftest.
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
    Live = 8,        // live stream
    // 9 is reserved: never used by any format; refused everywhere.
    Key = 10,        // an epoch's data key
};
// "log", "thumb", ... ; nullptr for a value outside the enum.
const char* kindName(Kind k);
std::optional<Kind> kindFromByte(uint8_t b);
// "anchorbolt/e2e/v2/" + kindName(k)
Bytes infoFor(Kind k);

// The plaintext metadata a record travels with.
struct Meta {
    std::string tenantId, appId;
    Kind kind = Kind::Log;
    uint64_t seq = 0;
    int64_t timeMs = 0;
};
// Empty when tenant_id is empty, or a name is not valid UTF-8 or exceeds 65535 bytes.
Bytes buildAad(const Meta& m, const Bytes& keyId);

// The tenant's public half, as venues hold it.
struct TenantPublic {
    std::string tenantId;
    KemPublic kem{};
    SigPublic sig{};
};
// "keys" (2564 bytes) of a tenant's public keys, the layout above.
Bytes encodeKeys(const TenantPublic& t);
// Strict: exactly 2564 bytes with the two suite numbers, a KEM key that passes
// kemPublicValid() and a signature key that passes sigPublicValid(), and a
// tenant id that is a valid, non-empty name. nullopt otherwise.
std::optional<TenantPublic> decodeKeys(const std::string& tenantId, const Bytes& keys);

// The KEM seed with the tenant's public keys.
struct TenantSecret {
    TenantPublic pub;
    Secret32 kemSeed;
};
struct Rotation;
struct Off;

// The tenant's public keys and composite signing key, from the same user key.
class TenantSigningKey {
public:
    const TenantPublic& pub() const { return pub_; }
private:
    TenantSigningKey(const TenantPublic& pub, const SigPair& key) : pub_(pub), key_(key) {}
    TenantPublic pub_;
    SigPair key_;
    friend std::optional<TenantSigningKey> signingKeyFromUserKey(const Secret32&, const std::string&);
    friend Bytes signRotation(Rotation, const TenantSigningKey&);
    friend Bytes signOff(Off, const TenantSigningKey&);
};

// These fail closed when hashing fails: nullopt / empty.
std::optional<Key32> tenantKeyHash(const TenantPublic& t);
Bytes keyId(const TenantPublic& t);                // 16 bytes, empty on failure
std::string pairingCode(const TenantPublic& t);    // 32 base32 characters, empty on failure
// Case-insensitive; ignores '-' and spaces; constant-time on the hash bytes.
// False when hashing fails, and for a tenant key that sigPublicValid() refuses.
bool pairingCodeMatches(const TenantPublic& t, const std::string& code);

// --- user key ---

// The user key: one secret s, 32 random bytes, from which all of a tenant's
// keys come. With salt = "anchorbolt/user-key/v1" | str16 tenant_id:
//   kemSeed   = HKDF-SHA256(ikm = s, salt, info = "kem",     L = 32)
//   mldsaSeed = HKDF-SHA256(ikm = s, salt, info = "mldsa",   L = 32)
//   edSeed    = HKDF-SHA256(ikm = s, salt, info = "ed25519", L = 32)
// The KEM key is kemFromSeed(kemSeed), the signature key
// sigFromSeeds(mldsaSeed, edSeed). The tenant id is in the salt, so one s gives
// unrelated keys in two tenants. The tenant id must be a valid, non-empty name.
// Text form (what a person keeps):
//   "abk1-" + base32(s | first 4 bytes of SHA-256("anchorbolt/user-key/v1/check" | s)),
//   RFC 4648 alphabet, no padding, 58 characters in groups of 4 joined by '-'.
constexpr char kUserKeyTag[] = "anchorbolt/user-key/v1";
constexpr char kUserKeyCheckTag[] = "anchorbolt/user-key/v1/check";
constexpr char kUserKeyTextPrefix[] = "abk1-";

struct UserKeySeeds { Secret32 kem, mldsa, ed; };
std::optional<Secret32> userKeyGenerate();                                  // a new random s
std::optional<UserKeySeeds> userKeySeeds(const Secret32& s, const std::string& tenantId);
std::optional<TenantPublic> userKeyPublic(const Secret32& s, const std::string& tenantId);
// The KEM seed with the public keys; the signature seeds are not kept.
std::optional<TenantSecret> userKeySecret(const Secret32& s, const std::string& tenantId);
// The full tenant public keys and signing key derived from the user key.
// Make it only to sign, and let it go out of scope right after: SigPair's seeds wipe themselves.
std::optional<TenantSigningKey> signingKeyFromUserKey(const Secret32& s, const std::string& tenantId);
std::string userKeyText(const Secret32& s);                                 // empty on failure
// Ignores upper/lower case and every '-' and ' '. Refuses another prefix (also
// "abk2"), another length, a character outside the alphabet, non-zero bits in
// the last character's padding, and a check that does not match (compared in
// constant time). nullopt when refused.
std::optional<Secret32> userKeyFromText(const std::string& text);

// A key exported from an HPKE context for the records that follow.
enum class Export { None, ChunkKey, LiveKey };
const char* exportLabel(Export e);   // "chunk-key" / "live-key"

struct Envelope {
    uint8_t ver = kEnvelopeVersion;
    uint16_t kemId = kKemMlkem768X25519, kdfId = kKdfHkdfSha256, aeadId = kAeadAes256Gcm;
    Bytes keyId;     // 16 bytes
    KemEnc enc{};
    Bytes ct;
};
// Empty when key_id is not 16 bytes or ct is over 2^32-1.
Bytes encodeEnvelope(const Envelope& e);
// Strict: version 2, the one suite, 16-byte key_id, ct >= 16, no trailing bytes.
std::optional<Envelope> decodeEnvelope(const Bytes& b);
// m.tenantId must match to.tenantId, and m.kind must be known. eseed is fixed
// encapsulation randomness for vectors, as in kemEncap(). Empty on failure.
// exp != None also exports exportLabel(exp); *exported is set only on success.
Bytes sealEnvelope(const TenantPublic& to, const Meta& m, const Bytes& pt, Export exp = Export::None,
                   Secret32* exported = nullptr, const Bytes* eseed = nullptr);
// Decode and check the suite, then compare key_id in constant time before
// any decapsulation, then check tenantId and open with the metadata as AAD.
// nullopt on failure; *exported is set only on success.
std::optional<Bytes> openEnvelope(const TenantSecret& me, const Meta& m, const Bytes& envelope,
                                  Export exp = Export::None, Secret32* exported = nullptr);

using EpochId = std::array<uint8_t, 8>;
// Requires kind Key and an opened plaintext of exactly 8 bytes, equal to ek
// in constant time. Returns the envelope's exported chunk-key.
std::optional<Secret32> openKeyRecord(const TenantSecret& me, const Meta& m, const Bytes& envelope,
                                     const EpochId& ek);

struct RecordHeader {
    std::string tenantId, appId;
    Kind kind = Kind::Log;
    uint64_t seq = 0;
    int64_t atMs = 0;
    EpochId ek{};
};
// Empty for an empty tenant id, a bad name, an unknown kind, or Kind::Key.
Bytes recordHeader(const RecordHeader& h);
// Stateless: counter = h.seq, kind = h.kind, header = recordHeader(h).
// Records may be opened in any order, any number of times; seq UINT64_MAX is
// refused. Sealing is not repeatable like this: use EpochSealer.
std::optional<Bytes> openEpochRecord(const Secret32& dataKey, const RecordHeader& h, const Bytes& ct);

// One sequence (one spool), one data key across kinds. A seq is taken before
// encryption, even if it then fails. First call, no key, or seq <= last starts
// a random epoch, wiping the old key. More than maxEpochs within windowMs,
// or RNG / HPKE setup failure, permanently fails the sealer. Invalid kinds
// and unbuildable headers take no seq. Invalid constructor names, an
// oversized record header, maxEpochs == 0 or windowMs <= 0 fail it.
// Thread-safe: one lock around seal(). Not copyable.
class EpochSealer {
public:
    struct KeyRecord { EpochId ek{}; Meta meta; Bytes envelope; };
    struct Sealed { EpochId ek{}; Bytes ct; std::optional<KeyRecord> keyRecord; };
    EpochSealer(const TenantPublic& pin, std::string appId, unsigned maxEpochs, int64_t windowMs,
                std::function<int64_t()> nowMs = {});   // empty: steady clock in ms
    std::optional<Sealed> seal(Kind kind, uint64_t seq, int64_t atMs, const Bytes& pt);
    bool failed() const;
private:
    mutable std::mutex m_;
    TenantPublic pin_;
    std::string appId_;
    unsigned maxEpochs_;
    int64_t windowMs_;
    std::function<int64_t()> nowMs_;
    std::deque<int64_t> starts_;
    Secret32 key_;
    EpochId ek_{};
    uint64_t last_ = 0;
    bool haveKey_ = false, failed_ = false;
};

// --- records under an exported key ---

Bytes recordAad(Kind kind, uint64_t counter, const Bytes& header);
// Opening is allowed in any order, any number of times.
// counter UINT64_MAX is refused. nullopt on failure.
std::optional<Bytes> recordOpen(const Secret32& key, Kind kind, uint64_t counter,
                                const Bytes& header, const Bytes& ct);

// Sender side: counters 0, 1, 2, ... never reused. seal() may be called from
// several threads. A call that fails has used its counter up, so a receiver
// may see a gap. Not copyable: a copy would use the same counters again.
// Counters per kind from 0; not for the data key of an epoch (use EpochSealer:
// one key across kinds needs counter = seq).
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
// Counters per kind from 0; not for the data key of an epoch (use EpochSealer:
// one key across kinds needs counter = seq).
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

// --- rotation statement ---

struct Rotation {
    uint8_t ver = kRotationVersion;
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
// Sets ver, sigId and from_hash from the constants and key.pub(). Returns the
// encoded statement, or empty when the tenant id differs from the key's,
// generation is 0 or the new keys are the ones being replaced.
Bytes signRotation(Rotation r, const TenantSigningKey& key);

// Off statement (2546 + tenant id length bytes, big-endian):
//   u8 ver(1) | u16 sig_id | str16 tenant_id | 32 from_hash | u64 generation
//   | u8 mode(0) | i64 time_ms | i64 expires_ms | sig
// The signature covers kOffTag and every byte before sig.
struct Off {
    uint8_t ver = kOffVersion;
    uint16_t sigId = kSigMldsa44Ed25519;
    std::string tenantId;
    Key32 fromHash{};
    uint64_t generation = 0;
    uint8_t mode = kOffModeKeepKey;
    int64_t timeMs = 0, expiresMs = 0;
    Signature sig{};
};
Bytes encodeOff(const Off& o);
// Strict: exact length, valid name, no trailing bytes.
std::optional<Off> decodeOff(const Bytes& b);
Bytes offSigInput(const Off& o);
// Returns the encoded statement, or empty when generation is 0, mode is not 0,
// time_ms <= 0, expires_ms <= time_ms, expires_ms - time_ms > kOffMaxLifetimeMs,
// or the tenant id differs from the key's.
// Sets ver, sigId and from_hash from the constants and key.pub().
Bytes signOff(Off o, const TenantSigningKey& key);

// What the holder of a pinned key knows when it checks a statement.
struct Holder {
    uint64_t generation = 0;          // the generation it holds; 0 when it does not know one
    uint64_t maxGenerationStep = kMaxGenerationStep; // largest accepted generation step; 0 accepts none
    std::vector<Key32> seenKeys;      // tenantKeyHash() of every key it held before (and the current one)
    int64_t nowMs = 0;                // its clock, Unix ms (off statements)
};
// Both verifiers require strict decoding, the format's version, sig_id 0x0027,
// tenant_id == current.tenantId, generation > h.generation and
// generation - h.generation <= h.maxGenerationStep, without overflow.
// from_hash must equal tenantKeyHash(current), compared in constant time.
// The signature must verify under current.sig over the tag and the received
// bytes before the signature, never re-encoded bytes.
// Rotation also requires new keys that pass kemPublicValid() / sigPublicValid(),
// differ from the current keys, and whose full tenantKeyHash() is absent from
// h.seenKeys (constant-time comparisons): a key appears at most once in a chain.
std::optional<Rotation> verifyRotation(const Bytes& stmt, const TenantPublic& current, const Holder& h);
// Off additionally requires, in order: mode == 0; time_ms > 0;
// expires_ms > time_ms, then unsigned expires_ms - time_ms <= kOffMaxLifetimeMs
// (exactly 30 days is accepted); when time_ms > h.nowMs, unsigned time_ms - h.nowMs
// <= kOffMaxAheadMs (at most 24 hours ahead); and h.nowMs < expires_ms.
// All arithmetic is overflow-free for int64_t inputs anywhere in their range.
std::optional<Off> verifyOff(const Bytes& stmt, const TenantPublic& current, const Holder& h);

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
