// anchorbolt E2E core for the browser (stage 1: not yet loaded by the
// dashboard). The byte formats are the ones in common/E2E.h and
// docs/ARCHITECTURE.md ("E2E encryption"); C++ and this file must stay
// byte-identical, which scripts/dev/e2e-smoke.sh checks.
//
//   HPKE (RFC 9180) Base mode: KEM 0x647a, MLKEM768-X25519
//   (draft-ietf-hpke-pq-05; the same construction as X-Wing), HKDF-SHA256,
//   AES-256-GCM. Composite signatures ML-DSA-44 + Ed25519 (RFC 10073).
//   Envelopes are unsigned (format version 2). Opening checks the recipient's
//   key id before decapsulation. Anyone with the public key can make an
//   envelope: opened contents are untrusted input, not proof of a sender.
//
// Everything classical is WebCrypto. The post-quantum halves are WebCrypto
// too where the browser has them; elsewhere they come from noble-pqc.js
// (@noble/post-quantum), which must be loaded before this file. The two are
// chosen separately for the KEM and for signatures, make the same bytes, and
// pass the same tests; E2E.pqc.use('js') forces the second for those tests.
//
// Private keys are opaque handles. What is inside is a non-extractable
// CryptoKey wherever WebCrypto can hold the key. In the noble case the
// ML-KEM / ML-DSA half is an expanded key in JS memory for as long as the
// handle lives (the X25519 / Ed25519 half is a CryptoKey all the same).
// HPKE's key schedule needs the KEM's shared secret, so that does pass
// through JS memory; it is zeroed after use, also when a call fails. That
// covers the arrays of this file only: copies inside WebCrypto, inside noble
// or left by the garbage collector are out of reach. Integers that may exceed 2^53
// (seq, counter, generation) are BigInt.
(function (global) {
  'use strict';
  const subtle = crypto.subtle;
  const te = new TextEncoder();
  // Fatal: a name that is not valid UTF-8 makes the whole structure invalid.
  // ignoreBOM: a leading EF BB BF stays in the name instead of vanishing.
  const td = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });

  // This browser cannot do it, or a script is missing. Never taken for a bad
  // signature: the functions that answer false or null throw this.
  class Unsupported extends Error {}
  const raiseUnsupported = (e) => {
    if (e instanceof Unsupported || (e && e.name === 'NotSupportedError')) throw e;
  };

  const AAD_VERSION = 2, RECORD_AAD_VERSION = 2, ENVELOPE_VERSION = 2, RECORD_HEADER_VERSION = 2, ROTATION_VERSION = 1, OFF_VERSION = 1;
  const KEM_ID = 0x647a, KDF_ID = 0x0001;
  // The last arc of the composite's OID, 1.3.6.1.5.5.7.6.39 (RFC 10073 6).
  const SIG_ID = 0x0027;
  const AEAD_AES128GCM = 0x0001, AEAD_AES256GCM = 0x0002;
  const AEAD_NK = { 1: 16, 2: 32, 3: 32 };   // 1 and 3: key schedule vectors only
  // ML-KEM-768 | X25519, and ML-DSA-44 | Ed25519
  const MLKEM_PK = 1184, MLKEM_CT = 1088, MLDSA_PK = 1312, MLDSA_SIG = 2420;
  const KEM_PK = MLKEM_PK + 32, KEM_ENC = MLKEM_CT + 32, SIG_PK = MLDSA_PK + 32, SIG_LEN = MLDSA_SIG + 64;
  const Nh = 32, Nn = 12, Nt = 16;
  const OFF_MODE_KEEP_KEY = 0, OFF_MAX_LIFETIME_MS = 2592000000n, OFF_MAX_AHEAD_MS = 86400000n;
  // The largest generation step a holder accepts by default (kMaxGenerationStep
  // in common/E2E.h), and the first generation that is not signed here.
  const MAX_GENERATION_STEP = 1n << 32n, SIGN_GENERATION_LIMIT = 1n << 32n;
  const KEY_ID_LEN = 16, PAIRING_HASH_BYTES = 20;

  const KIND = { log: 1, thumb: 2, screenshot: 3, heartbeat: 4, health: 5, event: 6, meta: 7, live: 8, key: 10 };
  // 9 is reserved (see Kind in common/E2E.h): refused, and never another kind.
  const KIND_NAME = Object.fromEntries(Object.entries(KIND).map(([k, v]) => [v, k]));
  const EXPORT = { none: '', chunk: 'chunk-key', live: 'live-key' };

  // --- bytes ---

  const concat = (...parts) => {
    const out = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
    let o = 0;
    for (const p of parts) { out.set(p, o); o += p.length; }
    return out;
  };
  const utf8 = (s) => te.encode(s);
  const integer = (v) => {
    if (typeof v === 'bigint') return v;
    if (typeof v === 'number' && Number.isSafeInteger(v)) return BigInt(v);
    throw new Error('E2E: expected a BigInt or safe integer Number');
  };
  // v as n big-endian bytes. Throws when it does not fit: a cut number would
  // be signed as another one.
  const beN = (v, n) => {
    let b = integer(v);
    if (b < 0n || b >> BigInt(n * 8) !== 0n) throw new Error('E2E: ' + b + ' is not a u' + n * 8);
    const out = new Uint8Array(n);
    for (let i = n - 1; i >= 0; i--) { out[i] = Number(b & 0xffn); b >>= 8n; }
    return out;
  };
  const u8 = (v) => beN(v, 1);
  const i64 = (v) => {
    const b = integer(v);
    if (b !== BigInt.asIntN(64, b)) throw new Error('E2E: ' + b + ' is not an i64');
    return beN(BigInt.asUintN(64, b), 8);
  };
  const str16 = (b) => {
    if (b.length > 0xffff) throw new Error('E2E: field longer than 65535 bytes');
    return concat(beN(b.length, 2), b);
  };
  // tenant_id / app_id. An unpaired surrogate has no UTF-8 form; TextEncoder
  // would write U+FFFD, another name.
  const name16 = (s) => {
    if (typeof s !== 'string') throw new Error('E2E: a name must be a string');
    const b = utf8(s);
    if (td.decode(b) !== s) throw new Error('E2E: a name with an unpaired surrogate');
    return str16(b);
  };
  const tenant16 = (s) => {
    if (s === '') throw new Error('E2E: empty tenant id');
    return name16(s);
  };
  const readTenant = (r) => {
    const s = td.decode(r.str16());
    if (s === '') throw new Error('E2E: empty tenant id');
    return s;
  };
  const equal = (a, b) => {
    if (a.length !== b.length) return false;
    let acc = 0;
    for (let i = 0; i < a.length; i++) acc |= a[i] ^ b[i];
    return acc === 0;
  };
  const wipe = (...bs) => { for (const b of bs) if (b) b.fill(0); };
  const random = (n) => crypto.getRandomValues(new Uint8Array(n));
  const need = (b, n, what) => {
    if (!(b instanceof Uint8Array) || b.length !== n) throw new Error('E2E: ' + what + ' must be ' + n + ' bytes');
  };

  class Reader {
    constructor(b) { this.b = b; this.pos = 0; }
    need(n) { if (this.b.length - this.pos < n) throw new Error('E2E: truncated'); }
    be(n) {
      this.need(n);
      let v = 0n;
      for (let i = 0; i < n; i++) v = (v << 8n) | BigInt(this.b[this.pos++]);
      return v;
    }
    bytes(n) { this.need(n); const r = this.b.slice(this.pos, this.pos + n); this.pos += n; return r; }
    str16() { return this.bytes(Number(this.be(2))); }
    done() { if (this.pos !== this.b.length) throw new Error('E2E: trailing bytes'); }
  }

  // --- encodings ---

  const B64 = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_';
  function b64u(b) {
    let s = '';
    let i = 0;
    for (; i + 3 <= b.length; i += 3) {
      const v = (b[i] << 16) | (b[i + 1] << 8) | b[i + 2];
      s += B64[v >> 18] + B64[(v >> 12) & 63] + B64[(v >> 6) & 63] + B64[v & 63];
    }
    if (b.length - i === 1) {
      const v = b[i] << 16;
      s += B64[v >> 18] + B64[(v >> 12) & 63];
    } else if (b.length - i === 2) {
      const v = (b[i] << 16) | (b[i + 1] << 8);
      s += B64[v >> 18] + B64[(v >> 12) & 63] + B64[(v >> 6) & 63];
    }
    return s;
  }
  // Strict: no padding, canonical trailing bits. Throws on bad input.
  function unb64u(s) {
    if (s.length % 4 === 1) throw new Error('E2E: bad base64url');
    const out = new Uint8Array(Math.floor(s.length * 3 / 4));
    let acc = 0, bits = 0, o = 0;
    for (const c of s) {
      const v = B64.indexOf(c);
      if (v < 0 || c.length !== 1) throw new Error('E2E: bad base64url');
      acc = (acc << 6) | v;
      bits += 6;
      if (bits >= 8) { bits -= 8; out[o++] = (acc >> bits) & 0xff; acc &= (1 << bits) - 1; }
    }
    if (acc !== 0) throw new Error('E2E: bad base64url');
    return out.slice(0, o);
  }
  function base32(b) {
    const A = 'ABCDEFGHIJKLMNOPQRSTUVWXYZ234567';
    let s = '', acc = 0, bits = 0;
    for (const x of b) {
      acc = (acc << 8) | x;
      bits += 8;
      while (bits >= 5) { bits -= 5; s += A[(acc >> bits) & 31]; }
      acc &= (1 << bits) - 1;
    }
    if (bits > 0) s += A[(acc << (5 - bits)) & 31];
    return s;
  }
  const hex = {
    to: (b) => Array.from(b, (x) => x.toString(16).padStart(2, '0')).join(''),
    from: (h) => Uint8Array.from(h.match(/../g) || [], (x) => parseInt(x, 16)),
  };

  const sha256 = async (b) => new Uint8Array(await subtle.digest('SHA-256', b));

  // --- HKDF and the RFC 9180 labeled variants ---

  async function hmac(key, msg) {
    // WebCrypto refuses zero-length HMAC keys; HMAC zero-pads, so Nh zero
    // bytes is the same key as the empty salt of RFC 5869.
    const emptyKey = key.length === 0 ? new Uint8Array(Nh) : null;
    try {
      const k = await subtle.importKey('raw', emptyKey || key, { name: 'HMAC', hash: 'SHA-256' }, false, ['sign']);
      return new Uint8Array(await subtle.sign('HMAC', k, msg));
    } finally { wipe(emptyKey); }
  }
  async function expand(prk, info, L) {
    const out = new Uint8Array(L);
    let t = new Uint8Array(0);
    try {
      for (let i = 1, o = 0; o < L; i++, o += Nh) {
        const input = new Uint8Array(t.length + info.length + 1);
        input.set(t);
        input.set(info, t.length);
        input[input.length - 1] = i;
        wipe(t);
        t = await hmac(prk, input).finally(() => wipe(input));
        out.set(t.subarray(0, Math.min(Nh, L - o)), o);
      }
      return out;
    } catch (err) { wipe(out); throw err; } finally { wipe(t); }
  }
  // RFC 5869. Results are secrets; the caller wipes them.
  function hkdfLength(L) {
    if (!Number.isInteger(L) || L < 1 || L > 255 * Nh) throw new Error('E2E: bad HKDF length');
  }
  const hkdf = {
    async extract(salt, ikm) { return hmac(salt, ikm); },
    async expand(prk, info, L) {
      hkdfLength(L);
      if (prk.length < Nh) throw new Error('E2E: HKDF PRK shorter than 32 bytes');
      return expand(prk, info, L);
    },
    async derive(ikm, salt, info, L) {
      hkdfLength(L);
      const prk = await hkdf.extract(salt, ikm);
      try { return await hkdf.expand(prk, info, L); } finally { wipe(prk); }
    },
  };
  const labeledExtract = (suite, salt, label, ikm) => {
    const input = concat(utf8('HPKE-v1'), suite, utf8(label), ikm);
    return hmac(salt, input).finally(() => wipe(input));
  };
  const labeledExpand = (suite, prk, label, info, L) =>
    expand(prk, concat(beN(L, 2), utf8('HPKE-v1'), suite, utf8(label), info), L);

  const hpkeSuite = (kemId, aead) => concat(utf8('HPKE'), beN(kemId, 2), beN(KDF_ID, 2), beN(aead, 2));

  // --- X25519 and Ed25519 keys ---

  // WebCrypto imports raw private keys only as PKCS#8: a fixed 16-byte head.
  const PKCS8_X25519 = Uint8Array.from([0x30, 0x2e, 0x02, 0x01, 0x00, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x6e, 0x04, 0x22, 0x04, 0x20]);
  const PKCS8_ED25519 = Uint8Array.from([0x30, 0x2e, 0x02, 0x01, 0x00, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x04, 0x22, 0x04, 0x20]);
  const x25519 = {
    generate: (extractable = false) => subtle.generateKey({ name: 'X25519' }, extractable, ['deriveBits']),
    importPrivate: (raw, extractable = false) => {
      const p8 = concat(PKCS8_X25519, raw);
      return subtle.importKey('pkcs8', p8, { name: 'X25519' }, extractable, ['deriveBits']).finally(() => wipe(p8));
    },
    importPublic: (raw) => subtle.importKey('raw', raw, { name: 'X25519' }, true, []),
    exportPublic: async (key) => new Uint8Array(await subtle.exportKey('raw', key)),
  };
  // A point of an Ed25519 key or signature (A or R) that is refused whatever
  // is signed: y not below p, or one of the eight points of small order. With
  // such a key one signature holds for many messages. Engines differ: Chrome
  // takes a small-order A or R when sB - hA = R holds, Node refuses it. C++
  // refuses the same points, so that all agree. Raw little-endian y, without
  // the sign of x.
  const ED_P = (1n << 255n) - 19n;
  const leY = (b) => b.reduceRight((acc, x, i) => (acc << 8n) | BigInt(i === 31 ? x & 0x7f : x), 0n);
  const ED_SMALL_ORDER_Y = [1n, ED_P - 1n, 0n,   // orders 1, 2, 4; then the two of order 8
    leY(hex.from('26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc05')),
    leY(hex.from('c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a'))];
  const edPointRefused = (b) => { const y = leY(b); return y >= ED_P || ED_SMALL_ORDER_Y.includes(y); };
  const ed25519 = {
    generate: (extractable = false) => subtle.generateKey({ name: 'Ed25519' }, extractable, ['sign', 'verify']),
    importPrivate: (seed, extractable = false) => {
      const p8 = concat(PKCS8_ED25519, seed);
      return subtle.importKey('pkcs8', p8, { name: 'Ed25519' }, extractable, ['sign']).finally(() => wipe(p8));
    },
    importPublic: (raw) => subtle.importKey('raw', raw, { name: 'Ed25519' }, true, ['verify']),
    exportPublic: async (key) => new Uint8Array(await subtle.exportKey('raw', key)),
    sign: async (key, msg) => new Uint8Array(await subtle.sign({ name: 'Ed25519' }, key, msg)),
    verify: async (pubRaw, msg, sig) => {
      if (pubRaw.length !== 32 || sig.length !== 64) return false;
      if (edPointRefused(pubRaw) || edPointRefused(sig.subarray(0, 32))) return false;
      try {
        return await subtle.verify({ name: 'Ed25519' }, await ed25519.importPublic(pubRaw), sig, msg);
      } catch (err) { raiseUnsupported(err); return false; }
    },
  };

  // X25519 with the all-zero check of RFC 9180 7.1.4 (WebCrypto also refuses it).
  async function dh(privKey, pubRaw) {
    const pub = await x25519.importPublic(pubRaw);
    const out = new Uint8Array(await subtle.deriveBits({ name: 'X25519', public: pub }, privKey, 256));
    if (out.every((b) => b === 0)) throw new Error('E2E: all-zero DH output');
    return out;
  }

  // --- which implementation makes the post-quantum halves ---

  const NATIVE_KEM = { name: 'MLKEM768-X25519' };
  const nobleLib = () => {
    if (!global.E2E_PQC) throw new Unsupported('E2E: this browser needs noble-pqc.js');
    return global.E2E_PQC;
  };
  // Found out by use: a key of each kind is made, imported from its raw seed
  // non-extractable, and used once.
  async function probeKem() {
    let seed, shared, back;
    try {
      const kp = await subtle.generateKey(NATIVE_KEM, true, ['encapsulateBits', 'decapsulateBits']);
      const pk = new Uint8Array(await subtle.exportKey('raw-public', kp.publicKey));
      seed = new Uint8Array(await subtle.exportKey('raw-seed', kp.privateKey));
      const sk = await subtle.importKey('raw-seed', seed, NATIVE_KEM, false, ['decapsulateBits']);
      const pub = await subtle.importKey('raw-public', pk, NATIVE_KEM, true, ['encapsulateBits']);
      const { sharedKey, ciphertext } = await subtle.encapsulateBits(NATIVE_KEM, pub);
      shared = new Uint8Array(sharedKey);
      back = new Uint8Array(await subtle.decapsulateBits(NATIVE_KEM, sk, ciphertext));
      return pk.length === KEM_PK && seed.length === 32 && ciphertext.byteLength === KEM_ENC && equal(back, shared);
    } catch { return false; } finally { wipe(seed, shared, back); }
  }
  async function probeSig() {
    let seed;
    try {
      const alg = { name: 'ML-DSA-44', context: utf8('probe') };
      const kp = await subtle.generateKey({ name: 'ML-DSA-44' }, true, ['sign', 'verify']);
      seed = new Uint8Array(await subtle.exportKey('raw-seed', kp.privateKey));
      const sk = await subtle.importKey('raw-seed', seed, { name: 'ML-DSA-44' }, false, ['sign']);
      const sig = await subtle.sign(alg, sk, seed);
      // The context must count: verifying without it has to fail.
      return seed.length === 32 && sig.byteLength === MLDSA_SIG && await subtle.verify(alg, kp.publicKey, sig, seed) &&
        !await subtle.verify({ name: 'ML-DSA-44' }, kp.publicKey, sig, seed);
    } catch { return false; } finally { wipe(seed); }
  }
  let forced = null;
  const probed = {};
  const native = async (what) => {
    if (forced) return forced === 'native';
    probed[what] ??= what === 'kem' ? probeKem() : probeSig();
    return probed[what];
  };
  const pqc = {
    // 'js' or 'native' for both from now on (tests), null = by the browser.
    // A key handle keeps the implementation it was made with.
    use(which) {
      if (which !== null && which !== 'js' && which !== 'native') throw new Error('E2E: unknown implementation');
      forced = which;
    },
    // {kem, sig}: 'native' or 'js'
    async which() {
      return { kem: await native('kem') ? 'native' : 'js', sig: await native('sig') ? 'native' : 'js' };
    },
  };

  // --- the hybrid KEM (X-Wing, draft-connolly-cfrg-xwing-kem-11) ---

  // X-Wing 5.3: the draft's ASCII-art label.
  const XWING_LABEL = Uint8Array.of(0x5c, 0x2e, 0x2f, 0x2f, 0x5e, 0x5c);
  const BASE_POINT = Uint8Array.from({ length: 32 }, (_, i) => (i === 0 ? 9 : 0));
  // handle -> {native: CryptoKey} or {mlkem: Uint8Array(2400), x: CryptoKey, pkX}
  const kemKeys = new WeakMap();
  const kemInside = (key) => {
    const k = kemKeys.get(key);
    if (!k) throw new Error('E2E: not a KEM private key');
    return k;
  };
  const combine = (ssM, ssX, ctX, pkX) => {
    const input = concat(ssM, ssX, ctX, pkX, XWING_LABEL);
    try { return nobleLib().sha3_256(input); } finally { wipe(input); }
  };
  let lowOrderProbe;   // any private key: a low-order point gives zero with all
  async function checkX25519(pubRaw) {
    lowOrderProbe ??= x25519.generate(false);
    wipe(await dh((await lowOrderProbe).privateKey, pubRaw));
  }
  // FIPS 203 7.2: every 12-bit coefficient is below q. WebCrypto takes any
  // 1184 bytes at import, so this is checked here for both implementations.
  function mlkemPublicValid(pk) {
    for (let i = 0; i < MLKEM_PK - 32; i += 3) {
      if ((pk[i] | (pk[i + 1] & 15) << 8) >= 3329 || (pk[i + 1] >> 4 | pk[i + 2] << 4) >= 3329) return false;
    }
    return true;
  }
  const kem = {
    // Throws unless pk is a usable public key: well-formed, and no low-order
    // X25519 half.
    async checkPublic(pk) {
      need(pk, KEM_PK, 'a KEM public key');
      if (!mlkemPublicValid(pk)) throw new Error('E2E: malformed ML-KEM public key');
      await checkX25519(pk.subarray(MLKEM_PK));
    },
    // A new key as {seed (32 bytes), publicKey}. The caller wipes the seed.
    async generateRaw() {
      if (await native('kem')) {
        const kp = await subtle.generateKey(NATIVE_KEM, true, ['encapsulateBits', 'decapsulateBits']);
        const publicKey = new Uint8Array(await subtle.exportKey('raw-public', kp.publicKey));
        return { seed: new Uint8Array(await subtle.exportKey('raw-seed', kp.privateKey)), publicKey };
      }
      const seed = random(32);
      try {
        const e = await kem.expand(seed);
        wipe(e.mlkem);
        return { seed, publicKey: e.publicKey };
      } catch (err) { wipe(seed); throw err; }
    },
    // X-Wing 5.2, expandDecapsulationKey.
    async expand(seed) {
      need(seed, 32, 'a KEM seed');
      const n = nobleLib();
      const e = n.shake256(seed, { dkLen: 96 });
      let kp;
      try {
        kp = n.ml_kem768.keygen(e.subarray(0, 64));
        const x = await x25519.importPrivate(e.subarray(64));
        const pkX = await dh(x, BASE_POINT);
        return { mlkem: kp.secretKey, x, pkX, publicKey: concat(kp.publicKey, pkX) };
      } catch (err) { wipe(kp && kp.secretKey); throw err; } finally { wipe(e); }
    },
    // The handle of the private key for publicKey; throws when the seed is
    // another key's. The seed is not kept; the caller wipes its copy.
    async importSeed(seed, publicKey) {
      need(seed, 32, 'a KEM seed');
      await kem.checkPublic(publicKey);
      let inside;
      if (await native('kem')) {
        inside = { native: await subtle.importKey('raw-seed', seed, NATIVE_KEM, false, ['decapsulateBits']) };
      } else {
        const { mlkem, x, pkX, publicKey: own } = await kem.expand(seed);
        if (!equal(own, publicKey)) { wipe(mlkem); throw new Error('E2E: not the private key of this public key'); }
        inside = { mlkem, x, pkX };
      }
      const key = Object.freeze({ type: 'kem-private' });
      kemKeys.set(key, inside);
      if (inside.native) {
        // Check the pair by using it, also on browsers without getPublicKey.
        const { enc, ss } = await kem.encap(publicKey);
        let back, same;
        try {
          back = await kem.decap(key, enc);
          same = equal(ss, back);
        } finally { wipe(ss, back); }
        if (!same) throw new Error('E2E: not the private key of this public key');
      }
      return key;
    },
    // X-Wing 5.4. eseed (64 bytes: ML-KEM m | X25519 secret) is for the test
    // vectors and always runs in JS, as WebCrypto takes no randomness.
    async encap(pk, eseed) {
      await kem.checkPublic(pk);
      if (!eseed && await native('kem')) {
        const pub = await subtle.importKey('raw-public', pk, NATIVE_KEM, true, ['encapsulateBits']);
        const { sharedKey, ciphertext } = await subtle.encapsulateBits(NATIVE_KEM, pub);
        return { enc: new Uint8Array(ciphertext), ss: new Uint8Array(sharedKey) };
      }
      if (eseed) need(eseed, 64, 'eseed');
      const m = eseed ? eseed.slice(0, 32) : random(32);
      let ssX, ssM;
      try {
        let skE, ctX;
        if (eseed) {
          skE = await x25519.importPrivate(eseed.subarray(32));
          ctX = await dh(skE, BASE_POINT);
        } else {
          const kp = await x25519.generate(false);
          skE = kp.privateKey;
          ctX = await x25519.exportPublic(kp.publicKey);
        }
        const pkX = pk.slice(MLKEM_PK);
        ssX = await dh(skE, pkX);
        const r = nobleLib().ml_kem768.encapsulate(pk.slice(0, MLKEM_PK), m);
        ssM = r.sharedSecret;
        return { enc: concat(r.cipherText, ctX), ss: combine(ssM, ssX, ctX, pkX) };
      } finally { wipe(m, ssX, ssM); }
    },
    // X-Wing 5.5. A changed ML-KEM half gives another secret, not an error; a
    // low-order X25519 half throws.
    async decap(key, enc) {
      const k = kemInside(key);
      need(enc, KEM_ENC, 'enc');
      const ctX = enc.slice(MLKEM_CT);
      if (k.native) {
        await checkX25519(ctX);
        return new Uint8Array(await subtle.decapsulateBits(NATIVE_KEM, k.native, enc));
      }
      let ssX, ssM;
      try {
        ssX = await dh(k.x, ctX);
        ssM = nobleLib().ml_kem768.decapsulate(enc.slice(0, MLKEM_CT), k.mlkem);
        return combine(ssM, ssX, ctX, k.pkX);
      } finally { wipe(ssM, ssX); }
    },
  };

  // --- the composite signature (RFC 10073) ---

  // 2.2: M' = Prefix | Label | len(ctx) | ctx | SHA-512(M); the label is also
  // the ML-DSA context.
  const COMPOSITE_PREFIX = utf8('CompositeAlgorithmSignatures2025');
  const COMPOSITE_LABEL = utf8('COMPSIG-MLDSA44-Ed25519-SHA512');
  const NATIVE_SIG = { name: 'ML-DSA-44', context: COMPOSITE_LABEL };
  async function compositeMessage(msg, ctx) {
    if (ctx.length > 255) throw new Error('E2E: ctx longer than 255 bytes');
    return concat(COMPOSITE_PREFIX, COMPOSITE_LABEL, u8(ctx.length), ctx,
      new Uint8Array(await subtle.digest('SHA-512', msg)));
  }
  // handle -> {native: CryptoKey} or {mldsa: Uint8Array(2560)}, and {ed: CryptoKey}
  const sigKeys = new WeakMap();
  // A user-key signing handle only signs statements this file assembles from their parts.
  // That is a guard against mistakes, not a security boundary: code holding s
  // can derive the seeds and import a general signing key.
  // handle -> its own copy of the public keys derived from the same s
  const statementKeys = new WeakMap();
  const statementPublic = (key) => {
    const pub = statementKeys.get(key);
    if (!pub) throw new Error('E2E: not a statement signing handle');
    return pub;
  };
  const NO_CTX = new Uint8Array(0);
  async function signWithKey(key, msg, ctx = NO_CTX) {
    const k = sigKeys.get(key);
    if (!k) throw new Error('E2E: not a signature private key');
    const m = await compositeMessage(msg, ctx);
    let sM;
    if (k.native) {
      sM = new Uint8Array(await subtle.sign(NATIVE_SIG, k.native, m));
    } else {
      const rnd = random(32);   // hedged signing
      try {
        sM = nobleLib().ml_dsa44.sign(m, k.mldsa, { context: COMPOSITE_LABEL, extraEntropy: rnd });
      } finally { wipe(rnd); }
    }
    return concat(sM, await ed25519.sign(k.ed, m));
  }
  const sig = {
    // Throws unless pk is a public key to trust signatures of: its Ed25519
    // half has y below p and is no point of small order. The ML-DSA half has
    // no bad values.
    checkPublic(pk) {
      need(pk, SIG_PK, 'a signature public key');
      if (edPointRefused(pk.subarray(MLDSA_PK))) throw new Error('E2E: unusable Ed25519 public key');
    },
    // A new key as {mldsaSeed, edSeed (32 bytes each), publicKey}. The caller
    // wipes the seeds.
    async generateRaw() {
      const ed = await ed25519.generate(true);
      const pkEd = await ed25519.exportPublic(ed.publicKey);
      let mldsaSeed, pkM, p8;
      try {
        if (await native('sig')) {
          const kp = await subtle.generateKey({ name: 'ML-DSA-44' }, true, ['sign', 'verify']);
          pkM = new Uint8Array(await subtle.exportKey('raw-public', kp.publicKey));
          mldsaSeed = new Uint8Array(await subtle.exportKey('raw-seed', kp.privateKey));
        } else {
          mldsaSeed = random(32);
          const kp = nobleLib().ml_dsa44.keygen(mldsaSeed);
          wipe(kp.secretKey);
          pkM = kp.publicKey;
        }
        p8 = new Uint8Array(await subtle.exportKey('pkcs8', ed.privateKey));
        if (p8.length !== 48 || !equal(p8.subarray(0, 16), PKCS8_ED25519)) throw new Error('E2E: unexpected PKCS#8');
        return { mldsaSeed, edSeed: p8.slice(16), publicKey: concat(pkM, pkEd) };
      } catch (err) { wipe(mldsaSeed); throw err; } finally { wipe(p8); }
    },
    // The handle of the private key for publicKey; throws when a seed is
    // another key's. The seeds are not kept; the caller wipes its copies.
    async importSeeds(mldsaSeed, edSeed, publicKey) {
      need(mldsaSeed, 32, 'an ML-DSA seed');
      need(edSeed, 32, 'an Ed25519 seed');
      need(publicKey, SIG_PK, 'a signature public key');
      const inside = await native('sig')
        ? { native: await subtle.importKey('raw-seed', mldsaSeed, { name: 'ML-DSA-44' }, false, ['sign']) }
        : { mldsa: nobleLib().ml_dsa44.keygen(mldsaSeed).secretKey };
      const key = Object.freeze({ type: 'signature-private' });
      try {
        inside.ed = await ed25519.importPrivate(edSeed);
        sigKeys.set(key, inside);
        // Check the pair by using it, also on browsers without getPublicKey.
        // This signs a random number, which starts with none of the format tags.
        const m = random(32);
        if (!await sig.verify(publicKey, m, await sig.sign(key, m))) throw new Error('E2E: not the private key of this public key');
        return key;
      } catch (err) {
        sigKeys.delete(key);
        wipe(inside.mldsa);
        throw err;
      }
    },
    // Wipe the expanded key, if any, and forget the handle.
    release(key) {
      const k = sigKeys.get(key);
      if (k) wipe(k.mldsa);
      sigKeys.delete(key);
      statementKeys.delete(key);
    },
    // ctx is empty in every AnchorBolt format; the test vectors use it.
    async sign(key, msg, ctx = NO_CTX) {
      if (statementKeys.has(key)) throw new Error('E2E: this key signs statements only');
      return signWithKey(key, msg, ctx);
    },
    // Both halves must verify.
    async verify(pk, msg, s, ctx = NO_CTX) {
      if (pk.length !== SIG_PK || s.length !== SIG_LEN || ctx.length > 255) return false;
      const m = await compositeMessage(msg, ctx);
      const pkM = pk.slice(0, MLDSA_PK), sM = s.slice(0, MLDSA_SIG);
      let pq = false;
      if (await native('sig')) {
        try {
          const pub = await subtle.importKey('raw-public', pkM, { name: 'ML-DSA-44' }, true, ['verify']);
          pq = await subtle.verify(NATIVE_SIG, pub, sM, m);
        } catch (err) { raiseUnsupported(err); pq = false; }
      } else {
        const lib = nobleLib();   // missing is an error, not a bad signature
        try { pq = lib.ml_dsa44.verify(sM, m, pkM, { context: COMPOSITE_LABEL }); } catch { pq = false; }
      }
      const ed = await ed25519.verify(pk.slice(MLDSA_PK), m, s.slice(MLDSA_SIG));
      return pq === true && ed === true;
    },
  };

  // For a pair of public keys that a verified statement carries.
  async function usableKeys(k, s) {
    try { sig.checkPublic(s); await kem.checkPublic(k); return true; } catch (err) { raiseUnsupported(err); return false; }
  }

  // --- HPKE Base mode ---

  class Context {
    constructor(kemId, aead, key, baseNonce, exporterSecret) {
      this.kemId = kemId; this.aead = aead; this.key = key; this.baseNonce = baseNonce;
      this.exporterSecret = exporterSecret; this.seq = 0n;
      this.turn = Promise.resolve();
    }
    // Throws once wipe() has run.
    live() { if (!this.key) throw new Error('E2E: this HPKE context was wiped'); }
    // The nonce of this.seq. No await may come between this and seq++.
    nonce() {
      if (this.seq >= (1n << 64n) - 1n) throw new Error('E2E: message limit reached');
      const s = beN(this.seq, Nn), n = this.baseNonce.slice();
      for (let i = 0; i < Nn; i++) n[i] ^= s[i];
      return n;
    }
    // The number is taken before anything is encrypted and never given back:
    // a nonce is used at most once, also by overlapping calls and after a
    // failure.
    async seal(aad, pt) {
      this.live();
      const iv = this.nonce();
      this.seq++;
      return new Uint8Array(await subtle.encrypt({ name: 'AES-GCM', iv, additionalData: aad, tagLength: 128 }, this.key, pt));
    }
    // Throws on a bad tag; seq advances only on success (RFC 9180 5.2), so
    // calls run one after the other.
    async open(aad, ct) {
      aad = aad.slice();
      ct = ct.slice();
      const mine = this.turn.then(async () => {
        this.live();
        const pt = await subtle.decrypt({ name: 'AES-GCM', iv: this.nonce(), additionalData: aad, tagLength: 128 }, this.key, ct);
        this.seq++;
        return new Uint8Array(pt);
      });
      this.turn = mine.catch(() => {});
      return mine;
    }
    async export(exporterContext, L) {
      this.live();
      // A copy: wipe() between two blocks of a longer export would zero the key.
      const secret = this.exporterSecret.slice();
      try {
        return await labeledExpand(hpkeSuite(this.kemId, this.aead), secret, 'sec', exporterContext, L);
      } finally { wipe(secret); }
    }
    // It seals, opens and exports nothing after this.
    wipe() { wipe(this.exporterSecret, this.baseNonce); this.key = this.exporterSecret = null; }
  }

  // RFC 9180 5.1, Base mode. The suite numbers are inputs so that the
  // published vectors, which use other suites, can check it; setupBase* pass
  // the only suite in use.
  async function keySchedule(kemId, aead, sharedSecret, info) {
    if (!AEAD_NK[aead]) throw new Error('E2E: unsupported AEAD ' + aead);
    const suite = hpkeSuite(kemId, aead);
    const empty = new Uint8Array(0);
    const pskIdHash = await labeledExtract(suite, empty, 'psk_id_hash', empty);
    const infoHash = await labeledExtract(suite, empty, 'info_hash', info);
    const ksc = concat(Uint8Array.of(0x00), pskIdHash, infoHash);
    let secret, keyRaw, baseNonce, exporterSecret;
    try {
      secret = await labeledExtract(suite, sharedSecret, 'secret', empty);
      keyRaw = await labeledExpand(suite, secret, 'key', ksc, AEAD_NK[aead]);
      baseNonce = await labeledExpand(suite, secret, 'base_nonce', ksc, Nn);
      exporterSecret = await labeledExpand(suite, secret, 'exp', ksc, Nh);
      const key = await subtle.importKey('raw', keyRaw, { name: 'AES-GCM' }, false, ['encrypt', 'decrypt']);
      return new Context(kemId, aead, key, baseNonce, exporterSecret);
    } catch (err) { wipe(baseNonce, exporterSecret); throw err; } finally { wipe(keyRaw, secret); }
  }

  // eseed: see kem.encap (tests only).
  async function setupBaseS(pkR, info, eseed) {
    const { enc, ss } = await kem.encap(pkR, eseed);
    return { enc, ctx: await keySchedule(KEM_ID, AEAD_AES256GCM, ss, info).finally(() => wipe(ss)) };
  }
  async function setupBaseR(enc, kemKey, info) {
    const ss = await kem.decap(kemKey, enc);
    return keySchedule(KEM_ID, AEAD_AES256GCM, ss, info).finally(() => wipe(ss));
  }

  // --- formats ---

  function kindByte(kind) {
    const k = typeof kind === 'number' ? kind : KIND[kind];
    if (!KIND_NAME[k]) throw new Error('E2E: unknown kind ' + kind);
    return k;
  }
  const infoFor = (kind) => utf8('anchorbolt/e2e/v2/' + KIND_NAME[kindByte(kind)]);

  // meta: {tenantId, appId, kind, seq (BigInt or number), timeMs (BigInt or number)}
  function buildAad(meta, keyId) {
    return concat(u8(AAD_VERSION), tenant16(meta.tenantId), name16(meta.appId), u8(kindByte(meta.kind)),
      beN(meta.seq, 8), i64(meta.timeMs), str16(keyId));
  }

  // --- unsigned envelopes and epoch records ---

  function encodeEnvelope({ keyId, enc, ct }) {
    need(keyId, KEY_ID_LEN, 'a key id');
    need(enc, KEM_ENC, 'enc');
    return concat(u8(ENVELOPE_VERSION), beN(KEM_ID, 2), beN(KDF_ID, 2), beN(AEAD_AES256GCM, 2),
      str16(keyId), enc, beN(ct.length, 4), ct);
  }
  function decodeEnvelope(bytes) {
    const r = new Reader(bytes);
    if (Number(r.be(1)) !== ENVELOPE_VERSION || Number(r.be(2)) !== KEM_ID ||
        Number(r.be(2)) !== KDF_ID || Number(r.be(2)) !== AEAD_AES256GCM)
      throw new Error('E2E: unsupported envelope format or suite');
    const keyId = r.str16();
    need(keyId, KEY_ID_LEN, 'a key id');
    const enc = r.bytes(KEM_ENC), len = Number(r.be(4));
    if (len < Nt) throw new Error('E2E: ciphertext shorter than its tag');
    const ct = r.bytes(len);
    r.done();
    return { keyId, enc, ct };
  }
  const envelopeExport = (ctx, label) => {
    if (label === undefined || label === EXPORT.none) return undefined;
    if (label !== EXPORT.chunk && label !== EXPORT.live) throw new Error('E2E: unknown export label');
    return ctx.export(utf8(label), 32);
  };
  // The caller owns (and wipes) the returned exported secret.
  async function sealEnvelope(to, meta, pt, { exportLabel, eseed } = {}) {
    if (meta.tenantId !== to.tenantId) throw new Error('E2E: another tenant');
    if (pt.length > 0xffffffff - Nt) throw new Error('E2E: plaintext too long');
    const kid = await keyId(to), aad = buildAad(meta, kid), info = infoFor(meta.kind);
    let ctx, exported;
    try {
      const setup = await setupBaseS(to.kem, info, eseed);
      ctx = setup.ctx;
      const ct = await ctx.seal(aad, pt);
      exported = await envelopeExport(ctx, exportLabel);
      return { envelope: encodeEnvelope({ keyId: kid, enc: setup.enc, ct }), exported };
    } catch (err) { wipe(exported); throw err; } finally { if (ctx) ctx.wipe(); }
  }
  async function openEnvelope(me, meta, envelope, { exportLabel } = {}) {
    let ctx, pt, exported;
    try {
      const e = decodeEnvelope(envelope);
      if (!equal(e.keyId, await keyId(me))) return null;
      if (meta.tenantId !== me.tenantId) return null;
      const aad = buildAad(meta, e.keyId), info = infoFor(meta.kind);
      ctx = await setupBaseR(e.enc, me.kemKey, info);
      pt = await ctx.open(aad, e.ct);
      exported = await envelopeExport(ctx, exportLabel);
      return { pt, exported };
    } catch (err) { wipe(pt, exported); raiseUnsupported(err); return null; } finally { if (ctx) ctx.wipe(); }
  }
  async function openKeyRecord(me, meta, envelope, ek) {
    let opened;
    try {
      if (kindByte(meta.kind) !== KIND.key) return null;
      need(ek, 8, 'an epoch id');
      opened = await openEnvelope(me, meta, envelope, { exportLabel: EXPORT.chunk });
      if (!opened || !equal(opened.pt, ek)) return null;
      return await subtle.importKey('raw', opened.exported, { name: 'AES-GCM' }, false, ['decrypt']);
    } catch (err) { raiseUnsupported(err); return null; } finally {
      if (opened) wipe(opened.pt, opened.exported);
    }
  }
  function recordHeader(h) {
    const kind = kindByte(h.kind);
    if (kind === KIND.key) throw new Error('E2E: key records are envelopes');
    need(h.ek, 8, 'an epoch id');
    return concat(u8(RECORD_HEADER_VERSION), tenant16(h.tenantId), name16(h.appId), u8(kind),
      beN(h.seq, 8), i64(h.atMs), h.ek);
  }
  // Stateless: the caller must seal at most once per key and counter; a repeat
  // would reuse a nonce.
  // In this file sealing is for tests and RecordSealer; opening may repeat in any order.
  async function sealEpochRecord(key, h, pt) {
    return recordSeal(key, h.kind, h.seq, recordHeader(h), pt);
  }
  async function openEpochRecord(key, h, ct) {
    try { return await recordOpen(key, h.kind, h.seq, recordHeader(h), ct); }
    catch (err) { raiseUnsupported(err); return null; }
  }

  // Both public keys, each behind its suite number. A key of another suite
  // does not decode.
  const putKeys = (k, s) => {
    need(k, KEM_PK, 'a KEM public key');
    need(s, SIG_PK, 'a signature public key');
    return concat(beN(KEM_ID, 2), k, beN(SIG_ID, 2), s);
  };
  const readKeys = (r) => {
    if (Number(r.be(2)) !== KEM_ID) throw new Error('E2E: unsupported KEM');
    const k = r.bytes(KEM_PK);
    if (Number(r.be(2)) !== SIG_ID) throw new Error('E2E: unsupported signature suite');
    return { kem: k, sig: r.bytes(SIG_PK) };
  };

  const encodeKeys = (t) => putKeys(t.kem, t.sig);
  async function decodeKeys(tenantId, bytes) {
    try {
      tenant16(tenantId);
      need(bytes, 2 + KEM_PK + 2 + SIG_PK, 'a key list');
      const r = new Reader(bytes), keys = readKeys(r);
      r.done();
      if (!await usableKeys(keys.kem, keys.sig)) return null;
      return { tenantId, ...keys };
    } catch (err) { raiseUnsupported(err); return null; }
  }

  // --- user key ---

  async function publicFromSeeds(seeds, tenantId) {
    let pkK;
    if (await native('kem') && typeof subtle.getPublicKey === 'function') {
      const key = await subtle.importKey('raw-seed', seeds.kem, NATIVE_KEM, false, ['decapsulateBits']);
      const pub = await subtle.getPublicKey(key, ['encapsulateBits']);
      pkK = new Uint8Array(await subtle.exportKey('raw-public', pub));
    } else {
      const expanded = await kem.expand(seeds.kem);
      try { pkK = expanded.publicKey; } finally { wipe(expanded.mlkem); }
    }
    return { tenantId, kem: pkK, sig: await signaturePublicFromSeeds(seeds) };
  }
  async function signaturePublicFromSeeds(seeds) {
    let pkM;
    if (await native('sig') && typeof subtle.getPublicKey === 'function') {
      const key = await subtle.importKey('raw-seed', seeds.mldsa, { name: 'ML-DSA-44' }, false, ['sign']);
      const pub = await subtle.getPublicKey(key, ['verify']);
      pkM = new Uint8Array(await subtle.exportKey('raw-public', pub));
    } else {
      const kp = nobleLib().ml_dsa44.keygen(seeds.mldsa);
      try { pkM = kp.publicKey; } finally { wipe(kp.secretKey); }
    }
    let pkEd;
    const getPublic = typeof subtle.getPublicKey === 'function';
    // This is the one private key made extractable, only on browsers without
    // getPublicKey, to recover the public key through JWK export.
    const ed = await ed25519.importPrivate(seeds.ed, !getPublic);
    if (getPublic) {
      pkEd = await ed25519.exportPublic(await subtle.getPublicKey(ed, ['verify']));
    } else {
      const jwk = await subtle.exportKey('jwk', ed);
      // The JWK's d string cannot be wiped; drop the private field immediately.
      delete jwk.d;
      pkEd = unb64u(jwk.x);
    }
    return concat(pkM, pkEd);
  }
  async function userKeyCheck(s) {
    const input = concat(utf8(userKey.CHECK_TAG), s);
    try { return await sha256(input); } finally { wipe(input); }
  }
  const userKey = {
    TAG: 'anchorbolt/user-key/v1', CHECK_TAG: 'anchorbolt/user-key/v1/check', TEXT_PREFIX: 'abk1-',
    generate() {
      const s = new Uint8Array(32);
      try { crypto.getRandomValues(s); return s; } catch (err) { wipe(s); throw err; }
    },
    async seeds(s, tenantId) {
      need(s, 32, 'a user key');
      const salt = concat(utf8(userKey.TAG), tenant16(tenantId));
      const input = new Uint8Array(s);
      let kem, mldsa, ed;
      try {
        kem = await hkdf.derive(input, salt, utf8('kem'), 32);
        mldsa = await hkdf.derive(input, salt, utf8('mldsa'), 32);
        ed = await hkdf.derive(input, salt, utf8('ed25519'), 32);
        return { kem, mldsa, ed };
      } catch (err) { wipe(kem, mldsa, ed); throw err; } finally { wipe(input, salt); }
    },
    async publicKeys(s, tenantId) {
      const seeds = await userKey.seeds(s, tenantId);
      try { return await publicFromSeeds(seeds, tenantId); } finally { wipe(seeds.kem, seeds.mldsa, seeds.ed); }
    },
    async decryptionKey(s, tenantId) {
      const seeds = await userKey.seeds(s, tenantId);
      try {
        const pub = await publicFromSeeds(seeds, tenantId);
        return { ...pub, kemKey: await kem.importSeed(seeds.kem, pub.kem) };
      } finally { wipe(seeds.kem, seeds.mldsa, seeds.ed); }
    },
    // The caller releases the handle with sig.release(sigKey) right after signing.
    async signingKey(s, tenantId) {
      const seeds = await userKey.seeds(s, tenantId);
      try {
        const pub = await publicFromSeeds(seeds, tenantId);
        const sigKey = await sig.importSeeds(seeds.mldsa, seeds.ed, pub.sig);
        statementKeys.set(sigKey, { tenantId, kem: pub.kem.slice(), sig: pub.sig.slice() });
        return Object.freeze({ ...pub, sigKey });
      } finally { wipe(seeds.kem, seeds.mldsa, seeds.ed); }
    },
    // JS strings cannot be wiped, including the text and its normalized form.
    async toText(s) {
      need(s, 32, 'a user key');
      const input = new Uint8Array(s);
      let check, raw;
      try {
        check = await userKeyCheck(input);
        raw = concat(input, check.subarray(0, 4));
        return userKey.TEXT_PREFIX + base32(raw).match(/.{1,4}/g).join('-');
      } finally { wipe(input, check, raw); }
    },
    async fromText(text) {
      if (typeof text !== 'string') throw new Error('E2E: user key text must be a string');
      // ASCII folding only: other Unicode characters are outside the alphabet.
      const norm = text.replace(/[- ]/g, '').replace(/[a-z]/g, (c) => c.toUpperCase());
      if (norm.length !== 62 || !norm.startsWith('ABK1')) return null;
      const raw = new Uint8Array(36);
      let check;
      try {
        let acc = 0, bits = 0, o = 0;
        for (const c of norm.slice(4)) {
          const v = 'ABCDEFGHIJKLMNOPQRSTUVWXYZ234567'.indexOf(c);
          if (v < 0) return null;
          acc = (acc << 5) | v;
          bits += 5;
          if (bits >= 8) { bits -= 8; raw[o++] = (acc >> bits) & 255; acc &= (1 << bits) - 1; }
        }
        if (acc !== 0) return null;
        check = await userKeyCheck(raw.subarray(0, 32));
        if (!equal(check.subarray(0, 4), raw.subarray(32))) return null;
        return raw.slice(0, 32);
      } finally { wipe(raw, check); }
    },
  };

  // tenant public: {tenantId, kem: Uint8Array(1216), sig: Uint8Array(1344)}
  const tenantKeyHash = async (t) =>
    sha256(concat(utf8('anchorbolt/tenant-key/v1'), tenant16(t.tenantId), putKeys(t.kem, t.sig)));
  const keyId = async (t) => (await tenantKeyHash(t)).slice(0, KEY_ID_LEN);
  const pairingCode = async (t) => base32((await tenantKeyHash(t)).slice(0, PAIRING_HASH_BYTES));

  // Record key from a raw exported secret: AES-256-GCM, non-extractable.
  async function importRecordKey(raw) {
    return subtle.importKey('raw', raw, { name: 'AES-GCM' }, false, ['encrypt', 'decrypt']);
  }

  // --- records under an exported key ---

  const recordAad = (kind, counter, header) =>
    concat(u8(RECORD_AAD_VERSION), u8(kindByte(kind)), beN(counter, 8), str16(header));
  const recordNonce = (counter) => concat(new Uint8Array(4), beN(counter, 8));
  const MAX_COUNTER = (1n << 64n) - 1n;

  // Stateless: the caller must seal at most once per key and counter; a repeat
  // would reuse a nonce.
  // In this file sealing is for tests and RecordSealer; opening may repeat in any order.
  async function recordSeal(key, kind, counter, header, pt) {
    counter = integer(counter);
    if (counter < 0n || counter >= MAX_COUNTER) throw new Error('E2E: bad counter');
    return new Uint8Array(await subtle.encrypt({ name: 'AES-GCM', iv: recordNonce(counter),
      additionalData: recordAad(kind, counter, header), tagLength: 128 }, key, pt));
  }
  async function recordOpen(key, kind, counter, header, ct) {
    counter = integer(counter);
    if (counter < 0n || counter >= MAX_COUNTER) throw new Error('E2E: bad counter');
    return new Uint8Array(await subtle.decrypt({ name: 'AES-GCM', iv: recordNonce(counter),
      additionalData: recordAad(kind, counter, header), tagLength: 128 }, key, ct));
  }
  // Receiver side: each counter must be above the last one accepted.
  // Overlapping calls are accepted in the order they were made, so of two that
  // open the same record one fails. A record that does not authenticate
  // changes nothing.
  class RecordOpener {
    constructor(key, kind) { this.key = key; this.kind = kind; this.last = -1n; this.turn = Promise.resolve(); }
    async open(counter, header, ct) {
      counter = integer(counter);
      const above = () => { if (counter <= this.last) throw new Error('E2E: replayed or reordered record'); };
      above();
      const opened = recordOpen(this.key, this.kind, counter, header, ct);
      opened.catch(() => {});   // reported by `mine`
      const mine = this.turn.then(async () => {
        const pt = await opened;
        try { above(); } catch (err) { wipe(pt); throw err; }
        this.last = counter;
        return pt;
      });
      this.turn = mine.catch(() => {});
      return mine;
    }
  }
  // Sender side: counters 0, 1, 2, ... A counter is taken before anything is
  // encrypted and never given back, also when the call fails.
  class RecordSealer {
    constructor(key, kind) { this.key = key; this.kind = kind; this.next = 0n; }
    async seal(header, pt) {
      const counter = this.next++;
      return { counter, ct: await recordSeal(this.key, this.kind, counter, header, pt) };
    }
  }

  // --- rotation statement ---

  // What a rotation statement is signed over, from the bytes
  // that arrived (the decoder has checked the length).
  const receivedSigInput = (tag, b) => concat(tag, b.subarray(0, b.length - SIG_LEN));

  const encodeRotationBody = (r) => {
    need(r.fromHash, 32, 'a tenant key hash');
    return concat(u8(r.ver === undefined ? ROTATION_VERSION : r.ver), beN(r.sigId === undefined ? SIG_ID : r.sigId, 2), tenant16(r.tenantId), r.fromHash,
      beN(r.generation, 8), putKeys(r.newKem, r.newSig), i64(r.timeMs));
  };
  const ROTATE_TAG = utf8('anchorbolt/rotate/v1');
  const rotationSigInput = (r) => concat(ROTATE_TAG, encodeRotationBody(r));
  function decodeRotation(b) {
    const rd = new Reader(b);
    const r = { ver: Number(rd.be(1)), sigId: Number(rd.be(2)) };
    r.tenantId = readTenant(rd);
    r.fromHash = rd.bytes(32);
    r.generation = rd.be(8);
    ({ kem: r.newKem, sig: r.newSig } = readKeys(rd));
    r.timeMs = BigInt.asIntN(64, rd.be(8));
    r.sig = rd.bytes(SIG_LEN);
    rd.done();
    return r;
  }
  // r: {tenantId, generation, newKem, newSig, timeMs}. The keys being
  // replaced come only from the statement handle, not its public wrapper.
  async function signRotation(r, signingKey) {
    const sigKey = signingKey.sigKey, from = statementPublic(sigKey);
    const generation = integer(r.generation), timeMs = integer(r.timeMs);
    // Signer bound <= holder's step, so a holder starting at 0 accepts every
    // statement signed here.
    if (generation < 1n || generation >= SIGN_GENERATION_LIMIT) throw new Error('E2E: invalid rotation generation');
    if (equal(r.newKem, from.kem) && equal(r.newSig, from.sig)) throw new Error('E2E: a rotation to the same keys');
    if (r.tenantId !== from.tenantId) throw new Error('E2E: another tenant\'s signing key');
    r = { ...r, generation, timeMs, newKem: r.newKem.slice(), newSig: r.newSig.slice() };
    const body = encodeRotationBody({ ...r, ver: ROTATION_VERSION, sigId: SIG_ID, fromHash: await tenantKeyHash(from) });
    return concat(body, await signWithKey(sigKey, concat(ROTATE_TAG, body)));
  }
  // Holder misuse throws, even with an invalid statement. Undefined seenKeys
  // means no history. Values are copied here, so that the caller cannot change
  // them during an await.
  const checkHolder = (holder, off = false) => {
    const generation = integer(holder.generation);
    const maxGenerationStep = integer(holder.maxGenerationStep === undefined ? MAX_GENERATION_STEP : holder.maxGenerationStep);
    if (generation < 0n || maxGenerationStep < 0n) throw new Error('E2E: negative holder generation or step');
    const seen = holder.seenKeys;
    if (seen !== undefined && !Array.isArray(seen)) throw new Error('E2E: seenKeys must be an Array');
    const seenKeys = [];
    for (const hash of seen === undefined ? [] : seen) {
      need(hash, 32, 'a seen key hash');
      seenKeys.push(hash.slice());
    }
    return { generation, maxGenerationStep, seenKeys, nowMs: off ? integer(holder.nowMs) : undefined };
  };
  // Returns the statement or null; holder misuse and unsupported crypto throw.
  async function verifyRotation(bytes, current, holder) {
    const known = checkHolder(holder);
    if (!(bytes instanceof Uint8Array)) return null;
    bytes = bytes.slice();
    let r;
    try { r = decodeRotation(bytes); } catch { return null; }
    const cur = known.generation;
    if (r.ver !== ROTATION_VERSION || r.sigId !== SIG_ID || r.tenantId !== current.tenantId ||
        r.generation <= cur || r.generation - cur > known.maxGenerationStep) return null;
    if (!equal(r.fromHash, await tenantKeyHash(current))) return null;
    if (!await sig.verify(current.sig, receivedSigInput(ROTATE_TAG, bytes), r.sig)) return null;
    if (!await usableKeys(r.newKem, r.newSig)) return null;
    if (equal(r.newKem, current.kem) && equal(r.newSig, current.sig)) return null;
    const next = await tenantKeyHash({ tenantId: r.tenantId, kem: r.newKem, sig: r.newSig });
    for (const seen of known.seenKeys) if (equal(next, seen)) return null;
    return r;
  }

  // --- off statement ---

  const OFF_TAG = utf8('anchorbolt/e2e-off/v1');
  const encodeOffBody = (o) => {
    need(o.fromHash, 32, 'a tenant key hash');
    return concat(u8(o.ver === undefined ? OFF_VERSION : o.ver), beN(o.sigId === undefined ? SIG_ID : o.sigId, 2), tenant16(o.tenantId), o.fromHash,
      beN(o.generation, 8), u8(o.mode === undefined ? OFF_MODE_KEEP_KEY : o.mode), i64(o.timeMs), i64(o.expiresMs));
  };
  const encodeOff = (o) => {
    need(o.sig, SIG_LEN, 'a signature');
    return concat(encodeOffBody(o), o.sig);
  };
  const offSigInput = (o) => concat(OFF_TAG, encodeOffBody(o));
  function decodeOff(b) {
    const rd = new Reader(b);
    const o = { ver: Number(rd.be(1)), sigId: Number(rd.be(2)) };
    o.tenantId = readTenant(rd);
    o.fromHash = rd.bytes(32);
    o.generation = rd.be(8);
    o.mode = Number(rd.be(1));
    o.timeMs = BigInt.asIntN(64, rd.be(8));
    o.expiresMs = BigInt.asIntN(64, rd.be(8));
    o.sig = rd.bytes(SIG_LEN);
    rd.done();
    return o;
  }
  const offLifetimeValid = (o) => integer(o.mode === undefined ? OFF_MODE_KEEP_KEY : o.mode) === BigInt(OFF_MODE_KEEP_KEY) &&
    integer(o.timeMs) > 0n && integer(o.expiresMs) > integer(o.timeMs) &&
    integer(o.expiresMs) - integer(o.timeMs) <= OFF_MAX_LIFETIME_MS;

  async function signOff(o, signingKey) {
    const sigKey = signingKey.sigKey, from = statementPublic(sigKey);
    o = { ...o, generation: integer(o.generation), timeMs: integer(o.timeMs), expiresMs: integer(o.expiresMs),
      mode: o.mode === undefined ? OFF_MODE_KEEP_KEY : integer(o.mode) };
    if (o.generation < 1n || o.generation >= SIGN_GENERATION_LIMIT || !offLifetimeValid(o))
      throw new Error('E2E: invalid off generation or lifetime');
    if (o.tenantId !== from.tenantId) throw new Error('E2E: another tenant\'s signing key');
    const body = encodeOffBody({ ...o, ver: OFF_VERSION, sigId: SIG_ID, fromHash: await tenantKeyHash(from) });
    return concat(body, await signWithKey(sigKey, concat(OFF_TAG, body)));
  }
  async function verifyOff(bytes, current, holder) {
    const known = checkHolder(holder, true);
    if (!(bytes instanceof Uint8Array)) return null;
    bytes = bytes.slice();
    let o;
    try { o = decodeOff(bytes); } catch { return null; }
    const cur = known.generation;
    if (o.ver !== OFF_VERSION || o.sigId !== SIG_ID || o.tenantId !== current.tenantId ||
        o.generation <= cur || o.generation - cur > known.maxGenerationStep) return null;
    if (!equal(o.fromHash, await tenantKeyHash(current))) return null;
    if (!offLifetimeValid(o)) return null;
    const now = known.nowMs;
    // BigInt keeps both differences exact, even across the two i64 ends.
    if (o.timeMs > now && o.timeMs - now > OFF_MAX_AHEAD_MS) return null;
    if (now >= o.expiresMs) return null;
    if (!await sig.verify(current.sig, receivedSigInput(OFF_TAG, bytes), o.sig)) return null;
    return o;
  }

  const api = {
    AAD_VERSION, RECORD_AAD_VERSION, ENVELOPE_VERSION, RECORD_HEADER_VERSION, ROTATION_VERSION,
    OFF_VERSION, OFF_TAG: OFF_TAG.slice(), OFF_MODE_KEEP_KEY, OFF_MAX_LIFETIME_MS, OFF_MAX_AHEAD_MS,
    MAX_GENERATION_STEP, SIGN_GENERATION_LIMIT,
    KIND, KIND_NAME, EXPORT, KEM_ID, SIG_ID, AEAD_AES128GCM, AEAD_AES256GCM,
    // bytes and encodings
    concat, utf8, equal, wipe, b64u, unb64u, base32, hex, sha256,
    // keys
    pqc, kem, sig, x25519, ed25519, hkdf, userKey, encodeKeys, decodeKeys,
    // HPKE
    setupBaseS, setupBaseR, keySchedule,
    // formats
    infoFor, buildAad,
    encodeEnvelope, decodeEnvelope, sealEnvelope, openEnvelope, openKeyRecord,
    recordHeader, sealEpochRecord, openEpochRecord,
    tenantKeyHash, keyId, pairingCode,
    recordAad, recordNonce, recordSeal, recordOpen, importRecordKey, RecordSealer, RecordOpener,
    signRotation, verifyRotation, decodeRotation, rotationSigInput,
    encodeOff, decodeOff, offSigInput, signOff, verifyOff,
  };
  for (const v of Object.values(api)) {
    if (v && typeof v === 'object' && !ArrayBuffer.isView(v)) Object.freeze(v);
  }
  global.E2E = Object.freeze(api);
})(globalThis);
