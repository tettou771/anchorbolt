// anchorbolt E2E core for the browser (stage 1: not yet loaded by the
// dashboard). WebCrypto only, no library. The byte formats are the ones in
// common/E2E.h and docs/ARCHITECTURE.md ("E2E encryption"); C++ and this file
// must stay byte-identical, which scripts/dev/e2e-smoke.sh checks.
//
//   HPKE (RFC 9180) Base mode: DHKEM(X25519, HKDF-SHA256), HKDF-SHA256,
//   AES-256-GCM (AES-128-GCM for the test vectors only). Ed25519 signatures.
//
// Private keys are CryptoKey objects and stay non-extractable. HPKE's key
// schedule needs the X25519 output (deriveBits), so that shared secret does
// pass through JS memory; it is zeroed after use. Integers that may exceed
// 2^53 (seq, counter, generation) are BigInt.
(function (global) {
  'use strict';
  const subtle = crypto.subtle;
  const te = new TextEncoder();
  // Fatal: a name that is not valid UTF-8 makes the whole structure invalid.
  const td = new TextDecoder('utf-8', { fatal: true });

  const VERSION = 1;
  const KEM_ID = 0x0020, KDF_ID = 0x0001;
  const AEAD_AES128GCM = 0x0001, AEAD_AES256GCM = 0x0002;
  const AEAD_NK = { 1: 16, 2: 32 };
  const Nh = 32, Nn = 12, Nt = 16;
  const KEY_ID_LEN = 16, PAIRING_HASH_BYTES = 20;
  const MIN_BROWSER_NONCE = 16, MAX_BROWSER_NONCE = 64;

  const KIND = { log: 1, thumb: 2, screenshot: 3, heartbeat: 4, health: 5, event: 6, meta: 7, live: 8, 'member-key': 9 };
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
  const wipe = (b) => { if (b) b.fill(0); };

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

  const kemSuite = concat(utf8('KEM'), beN(KEM_ID, 2));
  const hpkeSuite = (aead) => concat(utf8('HPKE'), beN(KEM_ID, 2), beN(KDF_ID, 2), beN(aead, 2));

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
  async function extractAndExpand(dhv, kemContext) {
    const prk = await labeledExtract(kemSuite, new Uint8Array(0), 'eae_prk', dhv);
    const ss = await labeledExpand(kemSuite, prk, 'shared_secret', kemContext, Nh);
    wipe(prk);
    return ss;
  }

  // --- HPKE Base mode ---

  class Context {
    constructor(aead, key, baseNonce, exporterSecret) {
      this.aead = aead; this.key = key; this.baseNonce = baseNonce;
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
      return labeledExpand(hpkeSuite(this.aead), this.exporterSecret, 'sec', exporterContext, L);
    }
    wipe() { wipe(this.exporterSecret); wipe(this.baseNonce); }
  }

  async function keySchedule(aead, sharedSecret, info) {
    if (!AEAD_NK[aead]) throw new Error('E2E: unsupported AEAD ' + aead);
    const suite = hpkeSuite(aead);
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
    return new Context(aead, key, baseNonce, exporterSecret);
  }

  // eph: {privateKey, publicKeyRaw} for test vectors; otherwise a fresh key.
  async function setupBaseS(aead, pkR, info, eph) {
    let e = eph;
    if (!e) {
      const kp = await x25519.generate(false);
      e = { privateKey: kp.privateKey, publicKeyRaw: await x25519.exportPublic(kp.publicKey) };
    }
    const d = await dh(e.privateKey, pkR);
    const ss = await extractAndExpand(d, concat(e.publicKeyRaw, pkR));
    wipe(d);
    const ctx = await keySchedule(aead, ss, info);
    wipe(ss);
    return { enc: e.publicKeyRaw, ctx };
  }
  async function setupBaseR(aead, enc, skR, pkR, info) {
    const d = await dh(skR, enc);
    const ss = await extractAndExpand(d, concat(enc, pkR));
    wipe(d);
    const ctx = await keySchedule(aead, ss, info);
    wipe(ss);
    return ctx;
  }
  // RFC 9180 7.1.3; returns the raw secret (test vectors only).
  async function deriveSecret(ikm) {
    const prk = await labeledExtract(kemSuite, new Uint8Array(0), 'dkp_prk', ikm);
    return labeledExpand(kemSuite, prk, 'sk', new Uint8Array(0), 32);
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
    return concat(u8(e.ver), beN(e.kem, 2), beN(e.kdf, 2), beN(e.aead, 2), str16(e.keyId), e.enc,
      beN(e.ct.length, 4), e.ct, str16(e.venueKeyId));
  }
  const encodeEnvelope = (e) => concat(encodeEnvelopeBody(e), e.sig);
  function decodeEnvelope(b) {
    const r = new Reader(b);
    const e = {};
    e.ver = Number(r.be(1)); e.kem = Number(r.be(2)); e.kdf = Number(r.be(2)); e.aead = Number(r.be(2));
    e.keyId = r.str16();
    e.enc = r.bytes(32);
    e.ct = r.bytes(Number(r.be(4)));
    e.venueKeyId = r.str16();
    e.sig = r.bytes(64);
    r.done();
    return e;
  }
  const envelopeSigInput = (aad, e) =>
    concat(utf8('anchorbolt/e2e/v1/envelope-sig'), beN(aad.length, 4), aad, encodeEnvelopeBody(e));

  // tenant public: {tenantId, x25519: Uint8Array(32), ed25519: Uint8Array(32)}
  const tenantKeyHash = (t) =>
    sha256(concat(utf8('anchorbolt/tenant-key/v1'), str16(t.tenantId), t.x25519, t.ed25519));
  const keyId = async (t) => (await tenantKeyHash(t)).slice(0, KEY_ID_LEN);
  const pairingCode = async (t) => base32((await tenantKeyHash(t)).slice(0, PAIRING_HASH_BYTES));
  // venue public: {x25519, ed25519}
  const venueKeyId = async (v) =>
    (await sha256(concat(utf8('anchorbolt/venue-key/v1'), v.x25519, v.ed25519))).slice(0, KEY_ID_LEN);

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

  // Seal pt to the tenant, signed by a venue key {edPrivate: CryptoKey,
  // x25519, ed25519 (public raw)}. opts.export: EXPORT.chunk / EXPORT.live.
  // Returns {envelope, recordKey?}.
  async function seal(meta, tenant, venue, pt, opts = {}) {
    const e = {
      ver: VERSION, kem: KEM_ID, kdf: KDF_ID, aead: AEAD_AES256GCM,
      keyId: await keyId(tenant), venueKeyId: await venueKeyId(venue),
    };
    const aad = buildAad(meta, e.keyId);
    const { enc, ctx } = await setupBaseS(e.aead, tenant.x25519, infoFor(meta.kind));
    e.enc = enc;
    e.ct = await ctx.seal(aad, pt);
    const ex = await exportFrom(ctx, opts.export);
    ctx.wipe();
    e.sig = await ed25519.sign(venue.edPrivate, envelopeSigInput(aad, e));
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
    if (e.ver !== VERSION || e.kem !== KEM_ID || e.kdf !== KDF_ID || e.aead !== AEAD_AES256GCM ||
        e.keyId.length !== KEY_ID_LEN || e.venueKeyId.length !== KEY_ID_LEN || e.ct.length < Nt)
      throw new Error('E2E: unsupported envelope');
    if (!equal(e.venueKeyId, await venueKeyId(venue))) throw new Error('E2E: other venue key');
    const aad = buildAad(meta, e.keyId);
    if (!await ed25519.verify(venue.ed25519, envelopeSigInput(aad, e), e.sig))
      throw new Error('E2E: bad venue signature');
    return { e, aad, c };
  }
  // cert: what verifyVenueCert() returned for meta.appId. What serve can do
  // without any secret.
  async function verifyEnvelope(meta, envelope, cert) {
    try { await verifyInto(meta, envelope, cert); return true; } catch { return false; }
  }

  // tenant secret: public fields plus xPrivate (CryptoKey); cert: what
  // verifyVenueCert() returned for meta.appId under this tenant key. Callers
  // find the certificate by the app, never by the envelope's venue_key_id.
  // Throws on any failure. Returns {pt, recordKey?}.
  async function open(meta, envelope, tenant, cert, opts = {}) {
    const kid = await keyId(tenant);
    const { e, aad, c } = await verifyInto(meta, envelope, cert);
    if (!equal(c.tenantKeyId, kid)) throw new Error('E2E: certificate from another tenant key');
    if (!equal(e.keyId, kid)) throw new Error('E2E: other tenant key');
    const ctx = await setupBaseR(e.aead, e.enc, tenant.xPrivate, tenant.x25519, infoFor(meta.kind));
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

  const encodeVenueCertBody = (c) =>
    concat(u8(c.ver ?? VERSION), str16(c.tenantId), str16(c.appId), c.venue.x25519, c.venue.ed25519);
  const venueCertSigInput = (c) => concat(utf8('anchorbolt/venue-cert/v1'), encodeVenueCertBody(c));
  function decodeVenueCert(b) {
    const r = new Reader(b);
    const c = { ver: Number(r.be(1)) };
    c.tenantId = td.decode(r.str16());
    c.appId = td.decode(r.str16());
    c.venue = { x25519: r.bytes(32), ed25519: r.bytes(32) };
    c.sig = r.bytes(64);
    r.done();
    return c;
  }
  // One certificate per app: "this venue key may speak for this app".
  // c: {tenantId, appId, venue: {x25519, ed25519}}; tenantEdPrivate: CryptoKey.
  async function signVenueCert(c, tenantEdPrivate) {
    const sig = await ed25519.sign(tenantEdPrivate, venueCertSigInput(c));
    return concat(encodeVenueCertBody(c), sig);
  }
  // Returns a frozen verified certificate {tenantId, appId, venue: {x25519,
  // ed25519}} for open() / verifyEnvelope(), or null.
  async function verifyVenueCert(bytes, tenant) {
    let c;
    try { c = decodeVenueCert(bytes); } catch { return null; }
    if (c.ver !== VERSION || c.tenantId !== tenant.tenantId) return null;
    if (!await ed25519.verify(tenant.ed25519, venueCertSigInput(c), c.sig)) return null;
    const tenantKeyId = await keyId(tenant);
    const view = Object.freeze({
      tenantId: c.tenantId, appId: c.appId,
      venue: Object.freeze({ x25519: c.venue.x25519.slice(), ed25519: c.venue.ed25519.slice() }),
    });
    verifiedCerts.set(view, Object.freeze({
      tenantId: c.tenantId, appId: c.appId, tenantKeyId,
      venue: Object.freeze({ x25519: c.venue.x25519.slice(), ed25519: c.venue.ed25519.slice() }),
    }));
    return view;
  }

  // --- rotation statement ---

  const encodeRotationBody = (r) =>
    concat(u8(r.ver ?? VERSION), str16(r.tenantId), beN(r.generation, 8), r.newX25519, r.newEd25519, beN(r.timeMs, 8));
  const rotationSigInput = (r) => concat(utf8('anchorbolt/rotate/v1'), encodeRotationBody(r));
  function decodeRotation(b) {
    const rd = new Reader(b);
    const r = { ver: Number(rd.be(1)) };
    r.tenantId = td.decode(rd.str16());
    r.generation = rd.be(8);
    r.newX25519 = rd.bytes(32);
    r.newEd25519 = rd.bytes(32);
    r.timeMs = BigInt.asIntN(64, rd.be(8));
    r.sig = rd.bytes(64);
    rd.done();
    return r;
  }
  async function signRotation(r, currentEdPrivate) {
    const sig = await ed25519.sign(currentEdPrivate, rotationSigInput(r));
    return concat(encodeRotationBody(r), sig);
  }
  // Accept only a statement for this tenant, signed by its current Ed25519
  // key, whose generation is above currentGeneration. Returns it, or null.
  async function verifyRotation(bytes, current, currentGeneration) {
    let r;
    try { r = decodeRotation(bytes); } catch { return null; }
    if (r.ver !== VERSION || r.tenantId !== current.tenantId || r.generation <= BigInt(currentGeneration)) return null;
    return (await ed25519.verify(current.ed25519, rotationSigInput(r), r.sig)) ? r : null;
  }

  const api = {
    VERSION, KIND, KIND_NAME, EXPORT, AEAD_AES128GCM, AEAD_AES256GCM,
    // bytes and encodings
    concat, utf8, equal, wipe, b64u, unb64u, base32, hex, sha256,
    // keys
    x25519, ed25519,
    // HPKE
    setupBaseS, setupBaseR, deriveSecret,
    // formats
    infoFor, buildAad, encodeEnvelope, decodeEnvelope, envelopeSigInput,
    tenantKeyHash, keyId, pairingCode, venueKeyId,
    seal, open, verifyEnvelope,
    recordAad, recordNonce, recordSeal, recordOpen, importRecordKey, RecordSealer, RecordOpener,
    liveSetupSeal, liveSetupOpen,
    signVenueCert, verifyVenueCert, decodeVenueCert, venueCertSigInput,
    signRotation, verifyRotation, decodeRotation, rotationSigInput,
  };
  for (const v of Object.values(api)) {
    if (v && typeof v === 'object') Object.freeze(v);
  }
  global.E2E = Object.freeze(api);
})(globalThis);
