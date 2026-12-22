// anchorbolt E2E core for the browser (stage 1: not yet loaded by the
// dashboard). The byte formats are the ones in common/E2E.h and
// docs/ARCHITECTURE.md ("E2E encryption"); C++ and this file must stay
// byte-identical, which scripts/dev/e2e-smoke.sh checks.
//
//   HPKE (RFC 9180) Base mode: KEM 0x647a, MLKEM768-X25519
//   (draft-ietf-hpke-pq-05; the same construction as X-Wing), HKDF-SHA256,
//   AES-256-GCM. Composite signatures ML-DSA-44 + Ed25519 (RFC 10073).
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
// through JS memory; it is zeroed after use. Integers that may exceed 2^53
// (seq, counter, generation) are BigInt.
//
// Verify before decrypting: open() uses the private key only after both
// halves of the venue's signature verified. noble makes no constant-time
// promise, and this order keeps anyone but a certified venue from choosing
// the ciphertexts it is timed on.
(function (global) {
  'use strict';
  const subtle = crypto.subtle;
  const te = new TextEncoder();
  // Fatal: a name that is not valid UTF-8 makes the whole structure invalid.
  const td = new TextDecoder('utf-8', { fatal: true });

  const VERSION = 1;
  const KEM_ID = 0x647a, KDF_ID = 0x0001;
  // The last arc of the composite's OID, 1.3.6.1.5.5.7.6.39 (RFC 10073 6).
  const SIG_ID = 0x0027;
  const AEAD_AES128GCM = 0x0001, AEAD_AES256GCM = 0x0002;
  const AEAD_NK = { 1: 16, 2: 32, 3: 32 };   // 1 and 3: key schedule vectors only
  // ML-KEM-768 | X25519, and ML-DSA-44 | Ed25519
  const MLKEM_PK = 1184, MLKEM_CT = 1088, MLDSA_PK = 1312, MLDSA_SIG = 2420;
  const KEM_PK = MLKEM_PK + 32, KEM_ENC = MLKEM_CT + 32, SIG_PK = MLDSA_PK + 32, SIG_LEN = MLDSA_SIG + 64;
  const Nh = 32, Nn = 12, Nt = 16;
  const KEY_ID_LEN = 16, PAIRING_HASH_BYTES = 20;
  const MIN_BROWSER_NONCE = 16, MAX_BROWSER_NONCE = 64;

  const KIND = { log: 1, thumb: 2, screenshot: 3, heartbeat: 4, health: 5, event: 6, meta: 7, live: 8 };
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
  const u8 = (v) => Uint8Array.of(v & 0xff);
  const beN = (v, n) => {
    let b = BigInt.asUintN(n * 8, BigInt(v));
    const out = new Uint8Array(n);
    for (let i = n - 1; i >= 0; i--) { out[i] = Number(b & 0xffn); b >>= 8n; }
    return out;
  };
  const str16 = (b) => {
    if (typeof b === 'string') b = utf8(b);
    if (b.length > 0xffff) throw new Error('E2E: field longer than 65535 bytes');
    return concat(beN(b.length, 2), b);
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
    if (key.length === 0) key = new Uint8Array(Nh);
    const k = await subtle.importKey('raw', key, { name: 'HMAC', hash: 'SHA-256' }, false, ['sign']);
    return new Uint8Array(await subtle.sign('HMAC', k, msg));
  }
  async function expand(prk, info, L) {
    let t = new Uint8Array(0), out = new Uint8Array(0);
    for (let i = 1; out.length < L; i++) {
      t = await hmac(prk, concat(t, info, Uint8Array.of(i)));
      out = concat(out, t);
    }
    return out.slice(0, L);
  }
  const labeledExtract = (suite, salt, label, ikm) =>
    hmac(salt, concat(utf8('HPKE-v1'), suite, utf8(label), ikm));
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
      try {
        return await subtle.verify({ name: 'Ed25519' }, await ed25519.importPublic(pubRaw), sig, msg);
      } catch { return false; }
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
    if (!global.E2E_PQC) throw new Error('E2E: this browser needs noble-pqc.js');
    return global.E2E_PQC;
  };
  // Found out by use: a key of each kind is made, imported from its raw seed
  // non-extractable, and used once.
  async function probeKem() {
    try {
      const kp = await subtle.generateKey(NATIVE_KEM, true, ['encapsulateBits', 'decapsulateBits']);
      const pk = new Uint8Array(await subtle.exportKey('raw-public', kp.publicKey));
      const seed = new Uint8Array(await subtle.exportKey('raw-seed', kp.privateKey));
      const sk = await subtle.importKey('raw-seed', seed, NATIVE_KEM, false, ['decapsulateBits']);
      const pub = await subtle.importKey('raw-public', pk, NATIVE_KEM, true, ['encapsulateBits']);
      const { sharedKey, ciphertext } = await subtle.encapsulateBits(NATIVE_KEM, pub);
      const back = await subtle.decapsulateBits(NATIVE_KEM, sk, ciphertext);
      return pk.length === KEM_PK && seed.length === 32 && ciphertext.byteLength === KEM_ENC &&
        equal(new Uint8Array(back), new Uint8Array(sharedKey));
    } catch { return false; }
  }
  async function probeSig() {
    try {
      const alg = { name: 'ML-DSA-44', context: utf8('probe') };
      const kp = await subtle.generateKey({ name: 'ML-DSA-44' }, true, ['sign', 'verify']);
      const seed = new Uint8Array(await subtle.exportKey('raw-seed', kp.privateKey));
      const sk = await subtle.importKey('raw-seed', seed, { name: 'ML-DSA-44' }, false, ['sign']);
      const sig = await subtle.sign(alg, sk, seed);
      // The context must count: verifying without it has to fail.
      return seed.length === 32 && sig.byteLength === MLDSA_SIG && await subtle.verify(alg, kp.publicKey, sig, seed) &&
        !await subtle.verify({ name: 'ML-DSA-44' }, kp.publicKey, sig, seed);
    } catch { return false; }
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
    const ss = nobleLib().sha3_256(input);
    wipe(input);
    return ss;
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
        return { seed: new Uint8Array(await subtle.exportKey('raw-seed', kp.privateKey)),
          publicKey: new Uint8Array(await subtle.exportKey('raw-public', kp.publicKey)) };
      }
      const seed = random(32);
      const e = await kem.expand(seed);
      wipe(e.mlkem);
      return { seed, publicKey: e.publicKey };
    },
    // X-Wing 5.2, expandDecapsulationKey.
    async expand(seed) {
      need(seed, 32, 'a KEM seed');
      const n = nobleLib();
      const e = n.shake256(seed, { dkLen: 96 });
      const kp = n.ml_kem768.keygen(e.subarray(0, 64));
      const x = await x25519.importPrivate(e.subarray(64)).finally(() => wipe(e));
      const pkX = await dh(x, BASE_POINT);
      return { mlkem: kp.secretKey, x, pkX, publicKey: concat(kp.publicKey, pkX) };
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
        // WebCrypto does not give the public key of a private one: check the
        // pair by using it.
        const { enc, ss } = await kem.encap(publicKey);
        const back = await kem.decap(key, enc);
        const same = equal(ss, back);
        wipe(ss, back);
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
      let skE, ctX, m;
      if (eseed) {
        need(eseed, 64, 'eseed');
        m = eseed.slice(0, 32);
        skE = await x25519.importPrivate(eseed.subarray(32));
        ctX = await dh(skE, BASE_POINT);
      } else {
        m = random(32);
        const kp = await x25519.generate(false);
        skE = kp.privateKey;
        ctX = await x25519.exportPublic(kp.publicKey);
      }
      const pkX = pk.slice(MLKEM_PK);
      const ssX = await dh(skE, pkX);
      const { cipherText, sharedSecret } = nobleLib().ml_kem768.encapsulate(pk.slice(0, MLKEM_PK), m);
      const ss = combine(sharedSecret, ssX, ctX, pkX);
      wipe(m, ssX, sharedSecret);
      return { enc: concat(cipherText, ctX), ss };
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
      const ssX = await dh(k.x, ctX);
      const ssM = nobleLib().ml_kem768.decapsulate(enc.slice(0, MLKEM_CT), k.mlkem);
      const ss = combine(ssM, ssX, ctX, k.pkX);
      wipe(ssM, ssX);
      return ss;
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
  const NO_CTX = new Uint8Array(0);
  const sig = {
    // A new key as {mldsaSeed, edSeed (32 bytes each), publicKey}. The caller
    // wipes the seeds.
    async generateRaw() {
      let mldsaSeed, pkM;
      if (await native('sig')) {
        const kp = await subtle.generateKey({ name: 'ML-DSA-44' }, true, ['sign', 'verify']);
        mldsaSeed = new Uint8Array(await subtle.exportKey('raw-seed', kp.privateKey));
        pkM = new Uint8Array(await subtle.exportKey('raw-public', kp.publicKey));
      } else {
        mldsaSeed = random(32);
        const kp = nobleLib().ml_dsa44.keygen(mldsaSeed);
        wipe(kp.secretKey);
        pkM = kp.publicKey;
      }
      const ed = await ed25519.generate(true);
      const p8 = new Uint8Array(await subtle.exportKey('pkcs8', ed.privateKey));
      if (p8.length !== 48 || !equal(p8.subarray(0, 16), PKCS8_ED25519)) throw new Error('E2E: unexpected PKCS#8');
      const edSeed = p8.slice(16);
      wipe(p8);
      return { mldsaSeed, edSeed, publicKey: concat(pkM, await ed25519.exportPublic(ed.publicKey)) };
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
      inside.ed = await ed25519.importPrivate(edSeed);
      const key = Object.freeze({ type: 'signature-private' });
      sigKeys.set(key, inside);
      // WebCrypto does not give the public key of a private one: check the
      // pair by using it. This signs a random number, which starts with none
      // of the tags of the formats.
      const m = random(32);
      if (!await sig.verify(publicKey, m, await sig.sign(key, m))) {
        sigKeys.delete(key);
        wipe(inside.mldsa);
        throw new Error('E2E: not the private key of this public key');
      }
      return key;
    },
    // ctx is empty in every AnchorBolt format; the test vectors use it.
    async sign(key, msg, ctx = NO_CTX) {
      const k = sigKeys.get(key);
      if (!k) throw new Error('E2E: not a signature private key');
      const m = await compositeMessage(msg, ctx);
      let sM;
      if (k.native) {
        sM = new Uint8Array(await subtle.sign(NATIVE_SIG, k.native, m));
      } else {
        const rnd = random(32);   // hedged signing
        sM = nobleLib().ml_dsa44.sign(m, k.mldsa, { context: COMPOSITE_LABEL, extraEntropy: rnd });
        wipe(rnd);
      }
      return concat(sM, await ed25519.sign(k.ed, m));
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
        } catch { pq = false; }
      } else {
        const lib = nobleLib();   // missing is an error, not a bad signature
        try { pq = lib.ml_dsa44.verify(sM, m, pkM, { context: COMPOSITE_LABEL }); } catch { pq = false; }
      }
      const ed = await ed25519.verify(pk.slice(MLDSA_PK), m, s.slice(MLDSA_SIG));
      return pq === true && ed === true;
    },
  };

  // --- HPKE Base mode ---

  class Context {
    constructor(kemId, aead, key, baseNonce, exporterSecret) {
      this.kemId = kemId; this.aead = aead; this.key = key; this.baseNonce = baseNonce;
      this.exporterSecret = exporterSecret; this.seq = 0n;
    }
    nonce() {
      if (this.seq >= (1n << 64n) - 1n) throw new Error('E2E: message limit reached');
      const s = beN(this.seq, Nn), n = this.baseNonce.slice();
      for (let i = 0; i < Nn; i++) n[i] ^= s[i];
      return n;
    }
    async seal(aad, pt) {
      const ct = await subtle.encrypt({ name: 'AES-GCM', iv: this.nonce(), additionalData: aad, tagLength: 128 }, this.key, pt);
      this.seq++;
      return new Uint8Array(ct);
    }
    // Throws on a bad tag; seq advances only on success (RFC 9180 5.2).
    async open(aad, ct) {
      const pt = await subtle.decrypt({ name: 'AES-GCM', iv: this.nonce(), additionalData: aad, tagLength: 128 }, this.key, ct);
      this.seq++;
      return new Uint8Array(pt);
    }
    export(exporterContext, L) {
      return labeledExpand(hpkeSuite(this.kemId, this.aead), this.exporterSecret, 'sec', exporterContext, L);
    }
    wipe() { wipe(this.exporterSecret); wipe(this.baseNonce); }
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
    const secret = await labeledExtract(suite, sharedSecret, 'secret', empty);
    const keyRaw = await labeledExpand(suite, secret, 'key', ksc, AEAD_NK[aead]);
    const baseNonce = await labeledExpand(suite, secret, 'base_nonce', ksc, Nn);
    const exporterSecret = await labeledExpand(suite, secret, 'exp', ksc, Nh);
    const key = await subtle.importKey('raw', keyRaw, { name: 'AES-GCM' }, false, ['encrypt', 'decrypt']);
    wipe(keyRaw); wipe(secret);
    return new Context(kemId, aead, key, baseNonce, exporterSecret);
  }

  // eseed: see kem.encap (tests only).
  async function setupBaseS(pkR, info, eseed) {
    const { enc, ss } = await kem.encap(pkR, eseed);
    const ctx = await keySchedule(KEM_ID, AEAD_AES256GCM, ss, info);
    wipe(ss);
    return { enc, ctx };
  }
  async function setupBaseR(enc, kemKey, info) {
    const ss = await kem.decap(kemKey, enc);
    const ctx = await keySchedule(KEM_ID, AEAD_AES256GCM, ss, info);
    wipe(ss);
    return ctx;
  }

  // --- formats ---

  function kindByte(kind) {
    const k = typeof kind === 'number' ? kind : KIND[kind];
    if (!KIND_NAME[k]) throw new Error('E2E: unknown kind ' + kind);
    return k;
  }
  const infoFor = (kind) => utf8('anchorbolt/e2e/v1/' + KIND_NAME[kindByte(kind)]);

  // meta: {tenantId, appId, kind, seq (BigInt or number), timeMs (BigInt or number)}
  function buildAad(meta, keyId) {
    return concat(u8(VERSION), str16(meta.tenantId), str16(meta.appId), u8(kindByte(meta.kind)),
      beN(meta.seq, 8), beN(meta.timeMs, 8), str16(keyId));
  }

  function encodeEnvelopeBody(e) {
    return concat(u8(e.ver), beN(e.kem, 2), beN(e.kdf, 2), beN(e.aead, 2), beN(e.sigId, 2), str16(e.keyId), e.enc,
      beN(e.ct.length, 4), e.ct, str16(e.venueKeyId));
  }
  const encodeEnvelope = (e) => concat(encodeEnvelopeBody(e), e.sig);
  function decodeEnvelope(b) {
    const r = new Reader(b);
    const e = {};
    e.ver = Number(r.be(1)); e.kem = Number(r.be(2)); e.kdf = Number(r.be(2)); e.aead = Number(r.be(2));
    e.sigId = Number(r.be(2));
    e.keyId = r.str16();
    e.enc = r.bytes(KEM_ENC);
    e.ct = r.bytes(Number(r.be(4)));
    e.venueKeyId = r.str16();
    e.sig = r.bytes(SIG_LEN);
    r.done();
    return e;
  }
  const envelopeSigInput = (aad, e) =>
    concat(utf8('anchorbolt/e2e/v1/envelope-sig'), beN(aad.length, 4), aad, encodeEnvelopeBody(e));

  // Both public keys, each behind its suite number. A key of another suite
  // does not decode.
  const encodeKeys = (k, s) => {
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

  // tenant public: {tenantId, kem: Uint8Array(1216), sig: Uint8Array(1344)}
  const tenantKeyHash = async (t) =>
    sha256(concat(utf8('anchorbolt/tenant-key/v1'), str16(t.tenantId), encodeKeys(t.kem, t.sig)));
  const keyId = async (t) => (await tenantKeyHash(t)).slice(0, KEY_ID_LEN);
  const pairingCode = async (t) => base32((await tenantKeyHash(t)).slice(0, PAIRING_HASH_BYTES));
  // venue public: {kem, sig}
  const venueKeyId = async (v) =>
    (await sha256(concat(utf8('anchorbolt/venue-key/v1'), encodeKeys(v.kem, v.sig)))).slice(0, KEY_ID_LEN);

  // --- the tenant's two secrets ---
  //
  // decryptKey goes to every member and device; signingKey signs venue
  // certificates and rotation statements and is for admins only. They are two
  // exported forms and two kinds of handle, and neither works as the other.

  const DECRYPT_TAG = utf8('anchorbolt/tenant-decrypt-key/v1');
  const SIGNING_TAG = utf8('anchorbolt/tenant-signing-key/v1');
  // A new tenant key: {tenant (the public half), decryptKey, signingKey (the
  // exported forms, bytes)}. The caller wraps the two, imports them with the
  // functions below, and wipes them.
  async function newTenant(tenantId) {
    const k = await kem.generateRaw(), s = await sig.generateRaw();
    const decryptKey = concat(DECRYPT_TAG, str16(tenantId), beN(KEM_ID, 2), k.seed);
    const signingKey = concat(SIGNING_TAG, str16(tenantId), beN(SIG_ID, 2), s.mldsaSeed, s.edSeed);
    wipe(k.seed, s.mldsaSeed, s.edSeed);
    return { tenant: { tenantId, kem: k.publicKey, sig: s.publicKey }, decryptKey, signingKey };
  }
  // The seed bytes after tag | tenant_id | suite, or a throw.
  function secretBody(bytes, tag, suite, tenantId, n) {
    const head = concat(tag, str16(tenantId), beN(suite, 2));
    if (bytes.length !== head.length + n || !equal(bytes.subarray(0, head.length), head))
      throw new Error('E2E: not this tenant\'s exported key');
    return bytes.slice(head.length);
  }
  // pinned: the tenant public keys the caller already trusts. Both throw when
  // the secret is not theirs. Returns what open() takes.
  async function importDecryptKey(bytes, pinned) {
    const seed = secretBody(bytes, DECRYPT_TAG, KEM_ID, pinned.tenantId, 32);
    try {
      const kemKey = await kem.importSeed(seed, pinned.kem);
      return Object.freeze({ tenantId: pinned.tenantId, kem: pinned.kem.slice(), sig: pinned.sig.slice(), kemKey });
    } finally { wipe(seed); }
  }
  // Returns what signVenueCert() and signRotation() take.
  async function importSigningKey(bytes, pinned) {
    const seeds = secretBody(bytes, SIGNING_TAG, SIG_ID, pinned.tenantId, 64);
    try {
      const sigKey = await sig.importSeeds(seeds.subarray(0, 32), seeds.subarray(32), pinned.sig);
      return Object.freeze({ tenantId: pinned.tenantId, sig: pinned.sig.slice(), sigKey });
    } finally { wipe(seeds); }
  }

  // Record key from a raw exported secret: AES-256-GCM, non-extractable.
  async function importRecordKey(raw) {
    return subtle.importKey('raw', raw, { name: 'AES-GCM' }, false, ['encrypt', 'decrypt']);
  }
  async function exportFrom(ctx, label) {
    if (!label) return {};
    const raw = await ctx.export(utf8(label), 32);
    const recordKey = await importRecordKey(raw);
    wipe(raw);
    return { recordKey };
  }

  // Seal pt to the tenant, signed by a venue key {kem, sig (public),
  // sigKey (handle)}. opts.export: EXPORT.chunk / EXPORT.live.
  // Returns {envelope, recordKey?}.
  async function seal(meta, tenant, venue, pt, opts = {}) {
    const e = {
      ver: VERSION, kem: KEM_ID, kdf: KDF_ID, aead: AEAD_AES256GCM, sigId: SIG_ID,
      keyId: await keyId(tenant), venueKeyId: await venueKeyId(venue),
    };
    const aad = buildAad(meta, e.keyId);
    const { enc, ctx } = await setupBaseS(tenant.kem, infoFor(meta.kind));
    e.enc = enc;
    e.ct = await ctx.seal(aad, pt);
    const ex = await exportFrom(ctx, opts.export);
    ctx.wipe();
    e.sig = await sig.sign(venue.sigKey, envelopeSigInput(aad, e));
    return { envelope: encodeEnvelope(e), ...ex };
  }

  // Venue certificates that verifyVenueCert() accepted, mapped to private
  // copies of their fields: open() and verifyEnvelope() take only these, so
  // an unchecked venue key (or one changed after the check) never gets in.
  const verifiedCerts = new WeakMap();
  function certInfo(cert, meta) {
    const c = verifiedCerts.get(cert);
    if (!c) throw new Error('E2E: not a verified venue certificate');
    // The certificate must speak for exactly this tenant and app.
    if (meta.tenantId !== c.tenantId || meta.appId !== c.appId) throw new Error('E2E: certificate is for another app');
    return c;
  }

  // Check the certificate binding, decode, check the suite and the venue
  // signature. Returns {e, aad, c} or throws.
  async function verifyInto(meta, envelope, cert) {
    const c = certInfo(cert, meta);
    const venue = c.venue;
    const e = decodeEnvelope(envelope);
    if (e.ver !== VERSION || e.kem !== KEM_ID || e.kdf !== KDF_ID || e.aead !== AEAD_AES256GCM || e.sigId !== SIG_ID ||
        e.keyId.length !== KEY_ID_LEN || e.venueKeyId.length !== KEY_ID_LEN || e.ct.length < Nt)
      throw new Error('E2E: unsupported envelope');
    if (!equal(e.venueKeyId, await venueKeyId(venue))) throw new Error('E2E: other venue key');
    const aad = buildAad(meta, e.keyId);
    if (!await sig.verify(venue.sig, envelopeSigInput(aad, e), e.sig))
      throw new Error('E2E: bad venue signature');
    return { e, aad, c };
  }
  // cert: what verifyVenueCert() returned for meta.appId. What serve can do
  // without any secret.
  async function verifyEnvelope(meta, envelope, cert) {
    try { await verifyInto(meta, envelope, cert); return true; } catch { return false; }
  }

  // tenant: what importDecryptKey() returned; cert: what
  // verifyVenueCert() returned for meta.appId under this tenant key. Callers
  // find the certificate by the app, never by the envelope's venue_key_id.
  // Throws on any failure. Returns {pt, recordKey?}.
  async function open(meta, envelope, tenant, cert, opts = {}) {
    const kid = await keyId(tenant);
    const { e, aad, c } = await verifyInto(meta, envelope, cert);
    if (!equal(c.tenantKeyId, kid)) throw new Error('E2E: certificate from another tenant key');
    if (!equal(e.keyId, kid)) throw new Error('E2E: other tenant key');
    const ctx = await setupBaseR(e.enc, tenant.kemKey, infoFor(meta.kind));
    const pt = await ctx.open(aad, e.ct);
    const ex = await exportFrom(ctx, opts.export);
    ctx.wipe();
    return { pt, ...ex };
  }

  // --- records under an exported key ---

  const recordAad = (kind, counter, header) =>
    concat(u8(VERSION), u8(kindByte(kind)), beN(counter, 8), str16(header));
  const recordNonce = (counter) => concat(new Uint8Array(4), beN(counter, 8));
  const MAX_COUNTER = (1n << 64n) - 1n;

  async function recordSeal(key, kind, counter, header, pt) {
    counter = BigInt(counter);
    if (counter < 0n || counter >= MAX_COUNTER) throw new Error('E2E: bad counter');
    return new Uint8Array(await subtle.encrypt({ name: 'AES-GCM', iv: recordNonce(counter),
      additionalData: recordAad(kind, counter, header), tagLength: 128 }, key, pt));
  }
  async function recordOpen(key, kind, counter, header, ct) {
    counter = BigInt(counter);
    if (counter < 0n || counter >= MAX_COUNTER) throw new Error('E2E: bad counter');
    return new Uint8Array(await subtle.decrypt({ name: 'AES-GCM', iv: recordNonce(counter),
      additionalData: recordAad(kind, counter, header), tagLength: 128 }, key, ct));
  }
  // Receiver side: each counter must be above the last one accepted.
  class RecordOpener {
    constructor(key, kind) { this.key = key; this.kind = kind; this.last = -1n; }
    async open(counter, header, ct) {
      counter = BigInt(counter);
      if (counter <= this.last) throw new Error('E2E: replayed or reordered record');
      const pt = await recordOpen(this.key, this.kind, counter, header, ct);
      this.last = counter;
      return pt;
    }
  }
  class RecordSealer {
    constructor(key, kind) { this.key = key; this.kind = kind; this.next = 0n; }
    async seal(header, pt) {
      const counter = this.next;
      const ct = await recordSeal(this.key, this.kind, counter, header, pt);
      this.next++;
      return { counter, ct };
    }
  }

  // --- live stream setup ---

  async function liveSetupSeal(meta, tenant, venue, browserNonce, opts = {}) {
    if (kindByte(meta.kind) !== KIND.live) throw new Error('E2E: live setup needs kind live');
    if (browserNonce.length < MIN_BROWSER_NONCE || browserNonce.length > MAX_BROWSER_NONCE)
      throw new Error('E2E: bad browser nonce');
    const pt = concat(u8(VERSION), u8(browserNonce.length), browserNonce);
    return seal(meta, tenant, venue, pt, { ...opts, export: EXPORT.live });
  }
  // Returns {recordKey} or throws (also when the nonce differs).
  async function liveSetupOpen(meta, envelope, tenant, cert, browserNonce) {
    if (kindByte(meta.kind) !== KIND.live) throw new Error('E2E: live setup needs kind live');
    const { pt, recordKey } = await open(meta, envelope, tenant, cert, { export: EXPORT.live });
    if (pt.length < 2 || pt[0] !== VERSION || pt[1] !== pt.length - 2 || !equal(pt.slice(2), browserNonce))
      throw new Error('E2E: live setup for another request');
    return { recordKey };
  }

  // --- venue certificate ---

  const encodeVenueCertBody = (c) => concat(u8(c.ver ?? VERSION), beN(c.sigId ?? SIG_ID, 2), str16(c.tenantId),
    str16(c.appId), beN(c.generation, 8), encodeKeys(c.venue.kem, c.venue.sig));
  const venueCertSigInput = (c) => concat(utf8('anchorbolt/venue-cert/v1'), encodeVenueCertBody(c));
  function decodeVenueCert(b) {
    const r = new Reader(b);
    const c = { ver: Number(r.be(1)), sigId: Number(r.be(2)) };
    c.tenantId = td.decode(r.str16());
    c.appId = td.decode(r.str16());
    c.generation = r.be(8);
    c.venue = readKeys(r);
    c.sig = r.bytes(SIG_LEN);
    r.done();
    return c;
  }
  // One certificate per app: "this venue key may speak for this app".
  // c: {tenantId, appId, generation (1, 2, ... per app), venue: {kem, sig}};
  // signingKey: what importSigningKey() returned.
  async function signVenueCert(c, signingKey) {
    if (c.tenantId !== signingKey.tenantId) throw new Error('E2E: another tenant\'s signing key');
    if (BigInt(c.generation) < 1n) throw new Error('E2E: a certificate generation starts at 1');
    const s = await sig.sign(signingKey.sigKey, venueCertSigInput(c));
    return concat(encodeVenueCertBody(c), s);
  }
  // remembered: what the caller has kept for this app from the last
  // certificate it accepted, {generation, venueKeyId} (the returned object has
  // both), or NO_CERT_YET when it has never accepted one. A lower generation,
  // or another venue key at the same one, is an old certificate played back.
  // Anything else as `remembered` (missing, generation 0, no id) throws.
  // Returns a frozen verified certificate {tenantId, appId, generation,
  // venueKeyId, venue: {kem, sig}} for open() / verifyEnvelope(), or null.
  // It works with this tenant key only: after a rotation, verify again.
  const NO_CERT_YET = Symbol('no certificate accepted yet');
  function rememberedCert(m) {
    if (m === NO_CERT_YET) return null;
    const generation = BigInt(m.generation);
    if (generation < 1n) throw new Error('E2E: a remembered generation starts at 1');
    need(m.venueKeyId, KEY_ID_LEN, 'a remembered venue key id');
    return { generation, venueKeyId: m.venueKeyId.slice() };
  }
  async function verifyVenueCert(bytes, tenant, remembered) {
    const last = rememberedCert(remembered);
    let c;
    try { c = decodeVenueCert(bytes); } catch { return null; }
    if (c.ver !== VERSION || c.sigId !== SIG_ID || c.tenantId !== tenant.tenantId) return null;
    if (!await sig.verify(tenant.sig, venueCertSigInput(c), c.sig)) return null;
    const id = await venueKeyId(c.venue);
    if (c.generation < 1n) return null;
    if (last && (c.generation < last.generation || (c.generation === last.generation && !equal(id, last.venueKeyId)))) return null;
    try { await kem.checkPublic(c.venue.kem); } catch { return null; }
    const tenantKeyId = await keyId(tenant);
    const venue = () => Object.freeze({ kem: c.venue.kem.slice(), sig: c.venue.sig.slice() });
    const view = Object.freeze({ tenantId: c.tenantId, appId: c.appId, generation: c.generation, venueKeyId: id, venue: venue() });
    verifiedCerts.set(view, Object.freeze({ tenantId: c.tenantId, appId: c.appId, tenantKeyId, venue: venue() }));
    return view;
  }

  // --- rotation statement ---

  const encodeRotationBody = (r) => {
    need(r.fromHash, 32, 'a tenant key hash');
    return concat(u8(r.ver ?? VERSION), beN(r.sigId ?? SIG_ID, 2), str16(r.tenantId), r.fromHash,
      beN(r.generation, 8), encodeKeys(r.newKem, r.newSig), beN(r.timeMs, 8));
  };
  const rotationSigInput = (r) => concat(utf8('anchorbolt/rotate/v1'), encodeRotationBody(r));
  function decodeRotation(b) {
    const rd = new Reader(b);
    const r = { ver: Number(rd.be(1)), sigId: Number(rd.be(2)) };
    r.tenantId = td.decode(rd.str16());
    r.fromHash = rd.bytes(32);
    r.generation = rd.be(8);
    ({ kem: r.newKem, sig: r.newSig } = readKeys(rd));
    r.timeMs = BigInt.asIntN(64, rd.be(8));
    r.sig = rd.bytes(SIG_LEN);
    rd.done();
    return r;
  }
  // r: {tenantId, generation, newKem, newSig, timeMs}; from: the tenant
  // public keys being replaced (their full hash is signed too); signingKey:
  // theirs.
  async function signRotation(r, from, signingKey) {
    if (r.tenantId !== from.tenantId || from.tenantId !== signingKey.tenantId || !equal(from.sig, signingKey.sig))
      throw new Error('E2E: another tenant\'s signing key');
    r = { ...r, fromHash: await tenantKeyHash(from) };
    const s = await sig.sign(signingKey.sigKey, rotationSigInput(r));
    return concat(encodeRotationBody(r), s);
  }
  // Accept only a statement for this tenant that rotates from exactly
  // `current` (not from an earlier key with the same signing key), is signed
  // by its signing key, has a generation above currentGeneration (0 for a
  // holder that does not know it) and a usable new KEM key. Returns it, or
  // null.
  async function verifyRotation(bytes, current, currentGeneration) {
    const cur = BigInt(currentGeneration);
    let r;
    try { r = decodeRotation(bytes); } catch { return null; }
    if (r.ver !== VERSION || r.sigId !== SIG_ID || r.tenantId !== current.tenantId || r.generation <= cur) return null;
    if (!equal(r.fromHash, await tenantKeyHash(current))) return null;
    if (!await sig.verify(current.sig, rotationSigInput(r), r.sig)) return null;
    try { await kem.checkPublic(r.newKem); } catch { return null; }
    return r;
  }

  const api = {
    VERSION, KIND, KIND_NAME, EXPORT, KEM_ID, SIG_ID, AEAD_AES128GCM, AEAD_AES256GCM,
    // bytes and encodings
    concat, utf8, equal, wipe, b64u, unb64u, base32, hex, sha256,
    // keys
    pqc, kem, sig, x25519, ed25519, newTenant, importDecryptKey, importSigningKey,
    // HPKE
    setupBaseS, setupBaseR, keySchedule,
    // formats
    infoFor, buildAad, encodeEnvelope, decodeEnvelope, envelopeSigInput,
    tenantKeyHash, keyId, pairingCode, venueKeyId,
    seal, open, verifyEnvelope,
    recordAad, recordNonce, recordSeal, recordOpen, importRecordKey, RecordSealer, RecordOpener,
    liveSetupSeal, liveSetupOpen,
    NO_CERT_YET, signVenueCert, verifyVenueCert, decodeVenueCert, venueCertSigInput,
    signRotation, verifyRotation, decodeRotation, rotationSigInput,
  };
  for (const v of Object.values(api)) {
    if (v && typeof v === 'object') Object.freeze(v);
  }
  global.E2E = Object.freeze(api);
})(globalThis);
