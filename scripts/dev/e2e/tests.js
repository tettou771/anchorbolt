// Browser half of scripts/dev/e2e-smoke.sh: runs inside headless Chrome next
// to server/dashboard/e2e.js; run.mjs calls these over CDP. Each returns
// {checks, failures: [...], notes: [...], ...data}.
(function () {
  'use strict';
  const { hex, b64u, unb64u, utf8, equal } = E2E;
  const H = hex.from;

  function R() {
    const r = { checks: 0, failures: [], notes: [] };
    r.check = (ok, what) => { r.checks++; if (!ok) r.failures.push(what); };
    // Passes when the promise rejects (or resolves to a falsy value).
    r.fails = async (p, what) => {
      let ok;
      try { ok = !(await p); } catch { ok = true; }
      r.check(ok, what);
    };
    return r;
  }
  const done = (r, extra = {}) => ({ checks: r.checks, failures: r.failures, notes: r.notes, ...extra });
  const rand = (n) => crypto.getRandomValues(new Uint8Array(n));
  const randBig = (n) => { const b = new Uint8Array(n); for (let o = 0; o < n; o += 65536) crypto.getRandomValues(b.subarray(o, Math.min(n, o + 65536))); return b; };
  const meta = (m) => ({ tenantId: m.tenantId, appId: m.appId, kind: m.kind, seq: BigInt(m.seq), timeMs: BigInt(m.timeMs) });

  // Which implementation of the post-quantum halves the following calls use:
  // 'native' or 'js'. False when the browser does not have it.
  async function use(which) {
    E2E.pqc.use(null);
    const has = await E2E.pqc.which();
    if (which === 'native' && (has.kem !== 'native' || has.sig !== 'native')) return false;
    E2E.pqc.use(which);
    return true;
  }
  const mode = async () => (await E2E.pqc.which()).kem;

  // Positions to change in an envelope: all bytes of the short fields and ct,
  // every step-th of enc and sig, which are long.
  function positions(env, step) {
    const enc = 1 + 8 + 2 + 16, ct = enc + 1120, sig = env.length - 2484;
    const out = [];
    for (let i = 0; i < env.length; i++) {
      if (((i >= enc && i < ct) || i >= sig) && i % step !== 0 && i !== env.length - 1 && i !== ct - 1) continue;
      out.push(i);
    }
    return out;
  }

  // A composite signature with one half changed, zeroed, or taken from a
  // valid signature of another message.
  function brokenSigs(good, other) {
    const ml = 2420;
    const mk = (f) => { const s = good.slice(); f(s); return s; };
    return [
      ['ML-DSA half changed', mk((s) => { s[100] ^= 1; })],
      ['Ed25519 half changed', mk((s) => { s[ml + 7] ^= 1; })],
      ['ML-DSA half zeroed', mk((s) => s.fill(0, 0, ml))],
      ['Ed25519 half zeroed', mk((s) => s.fill(0, ml))],
      ['ML-DSA half of another message', mk((s) => s.set(other.subarray(0, ml)))],
      ['Ed25519 half of another message', mk((s) => s.set(other.subarray(ml), ml))],
    ];
  }

  const LOW_ORDER = [
    '0000000000000000000000000000000000000000000000000000000000000000',
    '0100000000000000000000000000000000000000000000000000000000000000',
    'e0eb7a7c3b41b8ae1656e3faf19fc46ada098deb9c32b1fd866205165f49b800',
    '5f9c95bca3508c24b1d0b1559c83ef5b04445cc4581c8e86d8224eddd09f1157',
    'ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f',
    'edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f',
    'eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f',
  ];

  async function runVectors(vs) {
    const r = R();
    for (const v of vs) {
      if (v.mode !== 0) continue;
      const tag = `hpke base/kem${v.kem_id}/aead${v.aead_id}`;
      const info = H(v.info);
      if (v.kem_id === E2E.KEM_ID) {
        const { enc, ss } = await E2E.kem.encap(H(v.pkRm), H(v.ikmE));
        r.check(equal(enc, H(v.enc)) && equal(ss, H(v.shared_secret)), tag + ' Encap');
        const sk = await E2E.kem.importSeed(H(v.skRm), H(v.pkRm));
        r.check(equal(await E2E.kem.decap(sk, H(v.enc)), H(v.shared_secret)), tag + ' Decap');
      }
      const s = { ctx: await E2E.keySchedule(v.kem_id, v.aead_id, H(v.shared_secret), info) };
      const rc = await E2E.keySchedule(v.kem_id, v.aead_id, H(v.shared_secret), info);
      r.check(equal(s.ctx.baseNonce, H(v.base_nonce)), tag + ' base_nonce');
      r.check(equal(s.ctx.exporterSecret, H(v.exporter_secret)), tag + ' exporter_secret');
      // The key is not exposed: one block under it and under the vector's.
      const gcm = { name: 'AES-GCM', iv: new Uint8Array(12) };
      const ref = await crypto.subtle.importKey('raw', H(v.key), 'AES-GCM', false, ['encrypt']);
      r.check(equal(new Uint8Array(await crypto.subtle.encrypt(gcm, s.ctx.key, new Uint8Array(16))),
        new Uint8Array(await crypto.subtle.encrypt(gcm, ref, new Uint8Array(16)))), tag + ' key');
      let n = 0;
      for (const e of v.aead_id === 3 ? [] : v.encryptions) {   // 3: ChaCha20-Poly1305
        const ct = await s.ctx.seal(H(e.aad), H(e.pt));
        r.check(equal(ct, H(e.ct)), tag + ' seal #' + n);
        const pt = await rc.open(H(e.aad), H(e.ct));
        r.check(equal(pt, H(e.pt)), tag + ' open #' + n);
        n++;
      }
      for (const x of v.exports) {
        r.check(equal(await s.ctx.export(H(x.exporter_context), x.L), H(x.exported_value)), tag + ' export');
        r.check(equal(await rc.export(H(x.exporter_context), x.L), H(x.exported_value)), tag + ' export (receiver)');
      }
      r.notes.push(`${tag}: ${n} encryptions, ${v.exports.length} exports`);
    }

    // RFC 8032 7.1: TEST 1, 2, 3 and TEST SHA(abc).
    const ed = [
      ['9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60', 'd75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a', '',
       'e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b'],
      ['4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb', '3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c', '72',
       '92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00'],
      ['c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7', 'fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025', 'af82',
       '6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a'],
      ['833fe62409237b9d62ec77587520911e9a759cec1d19755b7da901b96dca3d42', 'ec172b93ad5e563bf4932c70e1245034c35467ef2efd4d64ebf819683467e2bf',
       'ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f',
       'dc2a4459e7369633a52b1bf277839a00201009a3efbf3ecb69bea2186c26b58909351fc9ac90b3ecfdfbc7c66431e0303dca179c138ac17ad9bef1177331a704'],
    ];
    let i = 0;
    for (const [sk, pk, msg, sig] of ed) {
      const tag = 'ed25519 rfc8032 #' + (++i);
      const k = await E2E.ed25519.importPrivate(H(sk));
      r.check(equal(await E2E.ed25519.sign(k, H(msg)), H(sig)), tag + ' sign');
      r.check(await E2E.ed25519.verify(H(pk), H(msg), H(sig)), tag + ' verify');
      const bad = H(sig); bad[7] ^= 0x10;
      r.check(!await E2E.ed25519.verify(H(pk), H(msg), bad), tag + ' verify refuses a changed sig');
      r.check(!await E2E.ed25519.verify(H(pk), E2E.concat(H(msg), new Uint8Array(1)), H(sig)), tag + ' verify refuses a changed msg');
    }

    // Low-order X25519 points, with and without the top bit, as either half.
    const raw = await E2E.kem.generateRaw();
    const key = await E2E.kem.importSeed(raw.seed, raw.publicKey);
    const good = await E2E.kem.encap(raw.publicKey);
    let li = 0;
    for (const h of LOW_ORDER) {
      for (const top of [false, true]) {
        const p = H(h);
        if (top) p[31] ^= 0x80;
        const pk = raw.publicKey.slice(), enc = good.enc.slice();
        pk.set(p, 1184);
        enc.set(p, 1088);
        await r.fails(E2E.setupBaseS(pk, utf8('x')), `low-order point #${li} refused as pkR`);
        await r.fails(E2E.setupBaseR(enc, key, utf8('x')), `low-order point #${li} refused as enc`);
        li++;
      }
    }

    // Encodings and layouts (the same bytes the C++ selftest expects).
    for (const [plain, enc] of [['', ''], ['f', 'Zg'], ['fo', 'Zm8'], ['foo', 'Zm9v'], ['foob', 'Zm9vYg'], ['fooba', 'Zm9vYmE'], ['foobar', 'Zm9vYmFy']]) {
      r.check(b64u(utf8(plain)) === enc, `base64url encode '${plain}'`);
      r.check(equal(unb64u(enc), utf8(plain)), `base64url decode '${enc}'`);
    }
    const all = Uint8Array.from({ length: 256 }, (_, j) => j);
    r.check(equal(unb64u(b64u(all)), all), 'base64url round trip of 0..255');
    for (const bad of ['Zg==', 'Zh', 'Z', 'Zm9v+A', 'Zm9v/A', 'Zm 9v', 'Zm9vY']) {
      let threw = false;
      try { unb64u(bad); } catch { threw = true; }
      r.check(threw, `base64url refuses '${bad}'`);
    }
    r.check(E2E.base32(utf8('foobar')) === 'MZXW6YTBOI', "base32 'foobar'");
    const aad = E2E.buildAad({ tenantId: 't1', appId: 'app', kind: 'thumb', seq: 0x0102030405060708n, timeMs: -2n },
      H('00112233445566778899aabbccddeeff'));
    r.check(hex.to(aad) === '01' + '0002' + '7431' + '0003' + '617070' + '02' + '0102030405060708' +
      'fffffffffffffffe' + '0010' + '00112233445566778899aabbccddeeff', 'AAD layout');
    r.check(hex.to(E2E.recordAad('live', 5n, H('aabb'))) === '01' + '08' + '0000000000000005' + '0002' + 'aabb', 'record AAD layout');
    r.check(equal(E2E.infoFor('live'), utf8('anchorbolt/e2e/v1/live')), 'info for live');
    // 9 is reserved: refused by name and by number.
    for (const kind of [0, 9, 10, 'member-key', undefined]) {
      let threw = 0;
      for (const f of [() => E2E.infoFor(kind), () => E2E.recordAad(kind, 0n, H('')), () => E2E.buildAad({ tenantId: 't1', appId: 'app', kind, seq: 1n, timeMs: 1n }, H('00'))])
        try { f(); } catch { threw++; }
      r.check(threw === 3, `kind ${kind} is refused`);
    }
    const tp = { tenantId: 'tenant', kem: Uint8Array.from({ length: 1216 }, (_, j) => j * 7), sig: Uint8Array.from({ length: 1344 }, (_, j) => j * 5 + 1) };
    const kh = await E2E.tenantKeyHash(tp);
    r.check(equal(kh, await E2E.sha256(E2E.concat(utf8('anchorbolt/tenant-key/v1'), Uint8Array.of(0, 6), utf8('tenant'), Uint8Array.of(0x64, 0x7a), tp.kem, Uint8Array.of(0, 0x27), tp.sig))), 'tenant key hash input layout');
    r.check((await E2E.pairingCode(tp)).length === 32, 'pairing code is 32 characters');
    // Each of the four public keys is under both ids and the pairing code.
    for (const [name, f, at] of [['ML-KEM', 'kem', 0], ['X25519', 'kem', 1184], ['ML-DSA', 'sig', 0], ['Ed25519', 'sig', 1312]]) {
      const x = { ...tp, [f]: tp[f].slice() };
      x[f][at] ^= 1;
      r.check(!equal(await E2E.keyId(x), await E2E.keyId(tp)) && await E2E.pairingCode(x) !== await E2E.pairingCode(tp) &&
        !equal(await E2E.venueKeyId(x), await E2E.venueKeyId(tp)), `the ids depend on the ${name} key`);
    }
    r.notes.push('fixed tenant key hash: ' + hex.to(kh));
    return done(r, { fixedTenantHash: hex.to(kh) });
  }

  // What the admin's browser does when it approves a pairing: certify a venue
  // key for one app, then verify it as every reader does.
  const NONE = E2E.NO_CERT_YET;
  const makeCert = (t, appId, venue, generation = 1n) => E2E.signVenueCert(
    { tenantId: t.tenantId, appId, generation, venue: { kem: venue.kem, sig: venue.sig } }, t.signing);
  const certify = async (t, appId, venue) => E2E.verifyVenueCert(await makeCert(t, appId, venue), t, NONE);
  // What a reader remembers after a certificate for venue at this generation.
  const seen = async (generation, venue) => ({ generation, venueKeyId: await E2E.venueKeyId(venue) });
  const newVenue = async () => {
    const k = await E2E.kem.generateRaw(), g = await E2E.sig.generateRaw();
    return { kem: k.publicKey, sig: g.publicKey, sigKey: await E2E.sig.importSeeds(g.mldsaSeed, g.edSeed, g.publicKey) };
  };
  // A tenant with both secrets as handles: what open() takes, plus `signing`.
  const newTenant = async (id) => {
    const n = await E2E.newTenant(id);
    return { ...await E2E.importDecryptKey(n.decryptKey, n.tenant), signing: await E2E.importSigningKey(n.signingKey, n.tenant), raw: n };
  };

  // --- the browser's tenant ---

  const state = {};

  async function makeTenant() {
    const t = state.tenant = await newTenant('tenant-js-' + await mode());
    state.browserNonce = rand(32);
    return {
      tenantId: t.tenantId, kem: b64u(t.kem), sig: b64u(t.sig),
      keyId: b64u(await E2E.keyId(t)), pairingCode: await E2E.pairingCode(t),
      browserNonce: b64u(state.browserNonce),
    };
  }

  // Everything the importer hands WebCrypto as a private key is
  // non-extractable, and the seed goes nowhere else.
  async function importTests() {
    const r = R();
    const S = SubtleCrypto.prototype, orig = S.importKey;
    const seen = [];
    S.importKey = function (format, data, alg, extractable, usages) {
      if (format === 'pkcs8' || format === 'raw-seed') seen.push([alg.name || alg, extractable]);
      return orig.call(this, format, data, alg, extractable, usages);
    };
    let t, n;
    try {
      n = await E2E.newTenant('tenant-x');
      seen.length = 0;
      const dec = await E2E.importDecryptKey(n.decryptKey, n.tenant);
      t = { ...dec, signing: await E2E.importSigningKey(n.signingKey, n.tenant) };
    } finally { S.importKey = orig; }
    r.check(seen.length === (await mode() === 'native' ? 3 : 2) && seen.every(([, x]) => x === false),
      'private keys are imported non-extractable: ' + JSON.stringify(seen));
    r.check(JSON.stringify(Object.keys(t.kemKey)) === '["type"]' && JSON.stringify(Object.keys(t.signing.sigKey)) === '["type"]',
      'key handles show nothing');
    r.check(n.decryptKey.length === 32 + 2 + 8 + 2 + 32 && n.signingKey.length === 32 + 2 + 8 + 2 + 64, 'exported key sizes');
    // The two exported forms, and the two handles, do not stand in for each other.
    await r.fails(E2E.importDecryptKey(n.signingKey, n.tenant), 'the signing key does not import as the decryption key');
    await r.fails(E2E.importSigningKey(n.decryptKey, n.tenant), 'the decryption key does not import as the signing key');
    await r.fails(E2E.sig.sign(t.kemKey, utf8('x')), 'a KEM handle does not sign');
    const { enc } = await E2E.kem.encap(t.kem);
    await r.fails(E2E.kem.decap(t.signing.sigKey, enc), 'a signature handle does not decrypt');
    await r.fails(makeCert({ ...t, signing: t }, 'a', t), 'the decryption key signs no certificate');
    // Not the pinned key's.
    const o = await E2E.newTenant('tenant-x');
    await r.fails(E2E.importDecryptKey(n.decryptKey, o.tenant), 'a decryption key of other public keys is refused');
    await r.fails(E2E.importSigningKey(n.signingKey, o.tenant), 'a signing key of other public keys is refused');
    const mixed = n.signingKey.slice();
    mixed.set(o.signingKey.subarray(-32), mixed.length - 32);
    await r.fails(E2E.importSigningKey(mixed, n.tenant), 'a signing key with another Ed25519 half is refused');
    await r.fails(E2E.importDecryptKey(n.decryptKey, { ...n.tenant, tenantId: 'tenant-y' }), 'a key of another tenant id is refused');
    for (const [name, b, f] of [['decryption', n.decryptKey, E2E.importDecryptKey], ['signing', n.signingKey, E2E.importSigningKey]]) {
      let pass = 0;
      for (let i = 0; i < b.length; i++) {
        const x = b.slice(); x[i] ^= 1;
        try { await f(x, n.tenant); pass++; } catch {}
        try { await f(b.slice(0, i), n.tenant); pass++; } catch {}
      }
      try { await f(E2E.concat(b, new Uint8Array(1)), n.tenant); pass++; } catch {}
      r.check(pass === 0, `a changed, cut or longer ${name} key is refused`);
    }
    // A malformed ML-KEM key: at encapsulation and at import.
    for (const at of [0, 600, 1149]) {
      const bad = n.tenant.kem.slice();
      bad[at] = 0xff; bad[at + 1] |= 0x0f;
      await r.fails(E2E.kem.encap(bad), `malformed ML-KEM public key refused by encap (byte ${at})`);
      await r.fails(E2E.importDecryptKey(n.decryptKey, { ...n.tenant, kem: bad }), `... and at import (byte ${at})`);
    }
    await r.fails(E2E.kem.encap(n.tenant.kem.slice(0, 32)), 'an X25519-only public key is refused');
    return done(r);
  }

  // Do the browser's own KEMs refuse a low-order X25519 half, and a malformed
  // ML-KEM key? Only a report: e2e.js checks both itself.
  async function nativeKemProbe() {
    const s = crypto.subtle, alg = { name: 'MLKEM768-X25519' }, out = {};
    const attempt = async (name, f) => { try { await f(); out[name] = 'accepted'; } catch (e) { out[name] = 'refused (' + e.name + ')'; } };
    const kp = await s.generateKey(alg, false, ['encapsulateBits', 'decapsulateBits']);
    const pk = new Uint8Array(await s.exportKey('raw-public', kp.publicKey));
    const { ciphertext } = await s.encapsulateBits(alg, kp.publicKey);
    let encap = 0, decap = 0, imported = 0;
    for (const h of LOW_ORDER) {
      const p = pk.slice(); p.set(H(h), 1184);
      const c = new Uint8Array(ciphertext).slice(); c.set(H(h), 1088);
      try {
        const k = await s.importKey('raw-public', p, alg, true, ['encapsulateBits']); imported++;
        await s.encapsulateBits(alg, k); encap++;
      } catch {}
      try { await s.decapsulateBits(alg, kp.privateKey, c); decap++; } catch {}
    }
    const n = LOW_ORDER.length;
    out.lowOrder = `of ${n} low-order X25519 points, import takes ${imported}, encapsulate ${encap}, decapsulate ${decap}`;
    const bad = pk.slice(); bad.fill(255, 0, 3);
    let k;
    await attempt('malformed ML-KEM key, import', async () => { k = await s.importKey('raw-public', bad, alg, true, ['encapsulateBits']); });
    if (k) await attempt('malformed ML-KEM key, encapsulate', () => s.encapsulateBits(alg, k));
    return out;
  }

  // How often f used a private decryption key: every path goes through
  // deriveBits (X25519) or decapsulateBits.
  async function countKeyUses(f) {
    const S = SubtleCrypto.prototype, { deriveBits, decapsulateBits } = S;
    let n = 0;
    S.deriveBits = function (...a) { n++; return deriveBits.apply(this, a); };
    if (decapsulateBits) S.decapsulateBits = function (...a) { n++; return decapsulateBits.apply(this, a); };
    try { await f(); } finally {
      S.deriveBits = deriveBits;
      if (decapsulateBits) S.decapsulateBits = decapsulateBits;
    }
    return n;
  }

  // Local round trip and tamper tests on the browser alone.
  async function localTests() {
    const r = R();
    const t = state.tenant;
    const venue = await newVenue();
    const cert = await certify(t, 'app-1', venue);
    r.check(!!cert && Object.isFrozen(cert), 'venue cert for app-1 (frozen)');
    const m = { tenantId: t.tenantId, appId: 'app-1', kind: 'event', seq: 42n, timeMs: 1766300000123n };
    const { envelope } = await E2E.seal(m, t, venue, utf8('door sensor 3 tripped'));
    const { pt } = await E2E.open(m, envelope, t, cert);
    r.check(new TextDecoder().decode(pt) === 'door sensor 3 tripped', 'local envelope round trip');
    // The noble half is slower: there every 16th byte of enc and sig.
    const pos = positions(envelope, await mode() === 'native' ? 1 : 16);
    let verifyPass = 0, openPass = 0;
    const uses = await countKeyUses(async () => {
      for (const i of pos) {
        const e = envelope.slice();
        e[i] ^= 1 << (i % 8);
        if (await E2E.verifyEnvelope(m, e, cert)) verifyPass++;
        try { await E2E.open(m, e, t, cert); openPass++; } catch {}
      }
    });
    r.check(uses === 0, 'a bad signature stops open() before the private key is used');
    r.check(await countKeyUses(() => E2E.open(m, envelope, t, cert)) > 0, '... and a good one does not (the counter works)');
    let cut = 0;
    for (let n = 0; n < envelope.length; n++) if (await E2E.verifyEnvelope(m, envelope.slice(0, n), cert)) cut++;
    if (await E2E.verifyEnvelope(m, E2E.concat(envelope, new Uint8Array(1)), cert)) cut++;
    r.check(cut === 0, 'an envelope cut at any length, or longer, fails');
    r.check(verifyPass === 0 && openPass === 0, `every changed byte of the envelope fails (${pos.length} tried)`);
    for (const [k, v] of [['tenantId', 'tenant-b'], ['appId', 'app-2'], ['kind', 'log'], ['seq', 43n], ['timeMs', 1766300000124n]])
      await r.fails(E2E.open({ ...m, [k]: v }, envelope, t, cert), 'changed AAD ' + k + ' fails');
    const other = await newTenant(t.tenantId);
    await r.fails(E2E.open(m, envelope, { ...t, kemKey: other.kemKey }, cert), 'wrong tenant private key fails');
    await r.fails(E2E.open(m, envelope, other, await certify(other, 'app-1', venue)), 'another tenant key fails');
    // A certificate with one of the venue's four public keys swapped.
    const venue2 = await newVenue();
    for (const [name, f, from, to] of [['ML-KEM', 'kem', 0, 1184], ['X25519', 'kem', 1184, 1216], ['ML-DSA', 'sig', 0, 1312], ['Ed25519', 'sig', 1312, 1344]]) {
      const sw = { ...venue, [f]: venue[f].slice() };
      sw[f].set(venue2[f].subarray(from, to), from);
      const c = await certify(t, 'app-1', sw);
      r.check(!!c, `cert with another ${name} key verifies`);
      await r.fails(E2E.open(m, envelope, t, c), `cert with another ${name} key fails to open`);
    }

    // Changes the venue itself signs again: only what comes after the
    // signature check can stop these.
    const second = E2E.decodeEnvelope((await E2E.seal(m, t, venue, utf8('door sensor 3 tripped'))).envelope);
    const base = E2E.decodeEnvelope(envelope);
    const aad = E2E.buildAad(m, base.keyId);
    const resigned = async (change) => {
      const e = { ...base, enc: base.enc.slice(), ct: base.ct.slice() };
      change(e);
      e.sig = await E2E.sig.sign(venue.sigKey, E2E.envelopeSigInput(aad, e));
      return E2E.encodeEnvelope(e);
    };
    for (const [name, change] of [
      ['changed ct', (e) => { e.ct[0] ^= 1; }],
      ['changed ML-KEM half of enc', (e) => { e.enc[9] ^= 1; }],
      ['changed X25519 half of enc', (e) => { e.enc[1088 + 9] ^= 1; }],
      ['ML-KEM half of another envelope', (e) => e.enc.set(second.enc.subarray(0, 1088))],
      ['X25519 half of another envelope', (e) => e.enc.set(second.enc.subarray(1088), 1088)],
      ['enc of another envelope', (e) => { e.enc = second.enc; }],
      ['low-order X25519 half', (e) => e.enc.fill(0, 1088)],
    ]) {
      const e = await resigned(change);
      r.check(await E2E.verifyEnvelope(m, e, cert), `re-signed ${name} verifies`);
      await r.fails(E2E.open(m, e, t, cert), `re-signed ${name} does not open`);
    }
    for (const [name, change] of [['version 2', { ver: 2 }], ['KEM 0x0020 (X25519 alone)', { kem: 0x20 }], ['KEM 0x0041', { kem: 0x41 }],
      ['KDF 2', { kdf: 2 }], ['AES-128', { aead: 1 }], ['signature suite 0', { sigId: 0 }]]) {
      const e = await resigned((x) => Object.assign(x, change));
      r.check(!await E2E.verifyEnvelope(m, e, cert), `re-signed ${name} is refused`);
      await r.fails(E2E.open(m, e, t, cert), `re-signed ${name} does not open`);
    }
    r.check(!!await E2E.open(m, await resigned(() => {}), t, cert), 're-signed unchanged envelope opens');
    for (const [name, sg] of brokenSigs(base.sig, second.sig)) {
      const e = E2E.encodeEnvelope({ ...base, sig: sg });
      r.check(!await E2E.verifyEnvelope(m, e, cert), `envelope: ${name} fails`);
      await r.fails(E2E.open(m, e, t, cert), `envelope: ${name} does not open`);
    }
    {
      // The Ed25519 half signs M', not the message.
      const g = await E2E.sig.generateRaw(), k = await E2E.sig.importSeeds(g.mldsaSeed, g.edSeed, g.publicKey);
      const msg = utf8('a message'), sg = await E2E.sig.sign(k, msg);
      r.check(await E2E.sig.verify(g.publicKey, msg, sg) && !await E2E.sig.verify(g.publicKey, msg, sg, utf8('ctx')), 'composite: ctx counts');
      sg.set(await E2E.ed25519.sign(await E2E.ed25519.importPrivate(g.edSeed), msg), 2420);
      r.check(!await E2E.sig.verify(g.publicKey, msg, sg), 'composite: a plain Ed25519 signature as its half fails');
    }

    // The core takes only verified certificates.
    const forgedView = { tenantId: cert.tenantId, appId: cert.appId, venue: { kem: venue.kem, sig: venue.sig } };
    await r.fails(E2E.open(m, envelope, t, forgedView), 'a hand-made cert object is refused');
    r.check(!await E2E.verifyEnvelope(m, envelope, forgedView), 'verifyEnvelope refuses a hand-made cert object');
    let threw = false;
    try { cert.appId = 'app-2'; } catch { threw = true; }
    r.check(cert.appId === 'app-1', 'a verified cert cannot be changed' + (threw ? '' : ' (silently ignored)'));
    r.check(Object.isFrozen(E2E) && Object.isFrozen(E2E.ed25519) && Object.isFrozen(E2E.KIND), 'E2E is frozen');

    // Venue to app binding: venue B is certified for app-2 only; it signs an
    // envelope that claims to be app-1's.
    const venueB = await newVenue();
    const certB = await certify(t, 'app-2', venueB);
    const forged = (await E2E.seal(m, t, venueB, utf8('not app-1'))).envelope;
    await r.fails(E2E.open(m, forged, t, certB), "app-2's cert refuses venue B's envelope claiming app-1");
    r.check(!await E2E.verifyEnvelope(m, forged, certB), "verifyEnvelope: app-2's cert refuses it too");
    await r.fails(E2E.open(m, forged, t, cert), "app-1's cert (venue A) refuses venue B's envelope claiming app-1");
    const m2 = { ...m, appId: 'app-2' };
    const own = (await E2E.seal(m2, t, venueB, utf8('app-2 data'))).envelope;
    r.check(new TextDecoder().decode((await E2E.open(m2, own, t, certB)).pt) === 'app-2 data', "venue B's own app-2 envelope opens");
    await r.fails(E2E.open(m2, own, t, cert), "app-1's cert refuses an app-2 envelope");

    // A certificate signed by another tenant key with the same tenant id.
    const certOther = await certify(other, 'app-1', venue);
    await r.fails(E2E.open(m, envelope, t, certOther), 'a cert signed by another tenant key fails');

    // Names in certificates must be valid UTF-8 (fatal decoding).
    const body = E2E.concat(Uint8Array.of(1, 0, 0x27, 0, t.tenantId.length), utf8(t.tenantId), Uint8Array.of(0, 2, 0xff, 0xfe),
      Uint8Array.of(0, 0, 0, 0, 0, 0, 0, 1), Uint8Array.of(0x64, 0x7a), venue.kem, Uint8Array.of(0, 0x27), venue.sig);
    const bodySig = await E2E.sig.sign(t.signing.sigKey, E2E.concat(utf8('anchorbolt/venue-cert/v1'), body));
    r.check(await E2E.verifyVenueCert(E2E.concat(body, bodySig), t, NONE) === null, 'a cert with an invalid UTF-8 app id is refused');

    // Certificates: generation, app, every byte, one half of the signature.
    const c3 = await makeCert(t, 'app-7', venue, 3n);
    const v3 = await E2E.verifyVenueCert(c3, t, NONE);
    r.check(v3 && v3.generation === 3n && c3.length === 1 + 2 + 2 + t.tenantId.length + 2 + 5 + 8 + 2564 + 2484, 'venue cert, generation 3');
    r.check(!!await E2E.verifyVenueCert(c3, t, await seen(2n, venueB)) && !!await E2E.verifyVenueCert(c3, t, await seen(3n, venue)),
      'a cert above the remembered generation, or the remembered one again, verifies');
    r.check(!await E2E.verifyVenueCert(c3, t, await seen(4n, venue)), 'a cert below the remembered generation is refused');
    // Two certificates with one generation: whichever the reader accepted
    // first stands, the other venue key is refused. A verified certificate is
    // itself what to remember.
    const twin = await makeCert(t, 'app-7', venueB, 3n), vt = await E2E.verifyVenueCert(twin, t, NONE);
    r.check(!!vt && !await E2E.verifyVenueCert(twin, t, v3) && !await E2E.verifyVenueCert(c3, t, vt), 'another venue key at the remembered generation is refused');
    r.check(!!await E2E.verifyVenueCert(c3, t, v3) && !!await E2E.verifyVenueCert(await makeCert(t, 'app-7', venueB, 4n), t, v3),
      'the same cert again, and another venue key one generation up, verify');
    // It cannot be left out, and a value that looks uninitialised is an error.
    await r.fails(E2E.verifyVenueCert(c3, t), 'verifyVenueCert without a remembered certificate is an error');
    const vid = await E2E.venueKeyId(venue);
    for (const [name, m] of [['null', null], ['a bare number', 1n], ['no generation', { venueKeyId: vid }], ['generation 0', { generation: 0n, venueKeyId: vid }],
      ['no venue key id', { generation: 1n }], ['a short venue key id', { generation: 1n, venueKeyId: vid.slice(1) }], ['nothing', {}]])
      await r.fails(E2E.verifyVenueCert(c3, t, m), `a remembered certificate with ${name} is an error`);
    await r.fails(makeCert(t, 'app-7', venue, 0n), 'generation 0 is not signed');
    await r.fails(E2E.signVenueCert({ tenantId: 'tenant-b', appId: 'a', generation: 1n, venue }, t.signing), 'a signing key signs only for its own tenant');
    r.check(!await E2E.verifyVenueCert(c3, other, NONE), 'a cert under another tenant key fails');
    const reCert = async (change) => {
      const c = E2E.decodeVenueCert(c3);
      change(c);
      const input = E2E.venueCertSigInput(c);
      return E2E.concat(input.slice('anchorbolt/venue-cert/v1'.length), await E2E.sig.sign(t.signing.sigKey, input));
    };
    r.check(!!await E2E.verifyVenueCert(await reCert(() => {}), t, NONE), 're-signed unchanged cert verifies');
    r.check(!await E2E.verifyVenueCert(await reCert((c) => { c.generation = 0n; }), t, NONE), 'a signed generation 0 is refused');
    r.check(!await E2E.verifyVenueCert(await reCert((c) => c.venue.kem.fill(0, 1184)), t, NONE), 'a cert for a low-order X25519 key is refused');
    r.check(!await E2E.verifyVenueCert(await reCert((c) => c.venue.kem.fill(255, 0, 3)), t, NONE), 'a cert for a malformed ML-KEM key is refused');
    r.check(!await E2E.verifyVenueCert(await reCert((c) => { c.sigId = 0; }), t, NONE), 'a cert of another signature suite is refused');
    const r2 = await E2E.newTenant(t.tenantId);
    const rot = await E2E.signRotation({ tenantId: t.tenantId, generation: 2n, newKem: r2.tenant.kem, newSig: r2.tenant.sig, timeMs: 1n }, t, t.signing);
    const rot3 = await E2E.signRotation({ tenantId: t.tenantId, generation: 3n, newKem: r2.tenant.kem, newSig: r2.tenant.sig, timeMs: 1n }, t, t.signing);
    r.check(!!await E2E.verifyRotation(rot, t, 1n) && !await E2E.verifyRotation(rot, t, 2n) && !await E2E.verifyRotation(rot, t, 5n), 'rotation generations');
    r.check(!await E2E.verifyRotation(rot, other, 1n), 'a rotation under another tenant key fails');
    r.check(!await E2E.verifyVenueCert(rot, t, NONE), 'a rotation is not a venue cert');
    await rotationTests(r, t, venue);
    const step = await mode() === 'native' ? 7 : 61;
    const c8 = await makeCert(t, 'app-8', venue, 3n);
    for (const [what, b, b2, f] of [['venue cert', c3, c8, (x) => E2E.verifyVenueCert(x, t, NONE)], ['rotation', rot, rot3, (x) => E2E.verifyRotation(x, t, 1n)]]) {
      let pass = 0;
      for (let i = 0; i < b.length; i += i < 40 ? 1 : step) { const x = b.slice(); x[i] ^= 4; if (await f(x)) pass++; }
      for (let i = 0; i < b.length; i++) if (await f(b.slice(0, i))) pass++;
      if (await f(E2E.concat(b, new Uint8Array(1)))) pass++;
      r.check(pass === 0, `a ${what} with a byte changed, cut or added fails`);
      for (const [name, sg] of brokenSigs(b.slice(-2484), b2.slice(-2484)))
        r.check(!await f(E2E.concat(b.slice(0, -2484), sg)), `${what}: ${name} fails`);
    }
    return done(r);
  }

  // The decryption key replaced twice, K1 -> K2 -> K3, the signing key kept;
  // then the signing key. t is K1, venue the app's venue.
  async function rotationTests(r, t, venue) {
    const n2 = await E2E.newTenant(t.tenantId), n3 = await E2E.newTenant(t.tenantId);
    const p2 = { ...n2.tenant, sig: t.sig }, p3 = { ...n3.tenant, sig: t.sig };
    const step = (from, to, generation) => E2E.signRotation({ tenantId: t.tenantId, generation, newKem: to.kem, newSig: to.sig, timeMs: 1n }, from, t.signing);
    const s12 = await step(t, p2, 2n), s23 = await step(p2, p3, 3n);
    const d = E2E.decodeRotation(s12);
    r.check(equal(d.fromHash, await E2E.tenantKeyHash(t)) && s12.length === 1 + 2 + 2 + t.tenantId.length + 32 + 8 + 2564 + 8 + 2484,
      'a rotation carries the full hash of the key it replaces');
    r.check(!!await E2E.verifyRotation(s12, t, 1n) && !!await E2E.verifyRotation(s12, t, 0n) && !!await E2E.verifyRotation(s23, p2, 2n) && !!await E2E.verifyRotation(s23, p2, 0n),
      'decryption-key-only rotations verify in turn');
    // The replay: the K1 -> K2 statement shown to a holder of K3 that does not
    // know its generation. Its signature is good.
    r.check(await E2E.sig.verify(p3.sig, E2E.rotationSigInput(d), d.sig) && !await E2E.verifyRotation(s12, p3, 0n) && !await E2E.verifyRotation(s12, p3, 1n),
      'an old rotation is not replayed to the holder of a later key');
    r.check(!await E2E.verifyRotation(s23, t, 0n) && !await E2E.verifyRotation(s23, p3, 0n), 'a rotation from another key is refused');
    const nextSigning = await E2E.importSigningKey(n2.signingKey, n2.tenant);
    await r.fails(E2E.signRotation({ tenantId: t.tenantId, generation: 2n, newKem: p2.kem, newSig: p2.sig, timeMs: 1n }, t, nextSigning),
      'the new key signs no rotation from the current one');

    // Certificates across that rotation: the bytes stay valid, the object
    // verified under the old key does not.
    const cert = await makeCert(t, 'app-1', venue, 3n);
    const t3 = await E2E.importDecryptKey(n3.decryptKey, p3);
    const oldView = await E2E.verifyVenueCert(cert, t, NONE), newView = await E2E.verifyVenueCert(cert, p3, oldView);
    r.check(!!newView, 'a cert verifies again after a decryption-key-only rotation');
    const m = { tenantId: t.tenantId, appId: 'app-1', kind: 'log', seq: 1n, timeMs: 1n };
    const { envelope } = await E2E.seal(m, p3, venue, utf8('after the rotation'));
    r.check(equal((await E2E.open(m, envelope, t3, newView)).pt, utf8('after the rotation')), 'verified again under the new tenant key, it opens');
    await r.fails(E2E.open(m, envelope, t3, oldView), 'the cert object verified under the old tenant key is refused');

    // The signing key replaced: every certificate is re-issued, and the
    // generation goes on.
    const next = { ...n2.tenant, signing: nextSigning };
    r.check(!await E2E.verifyVenueCert(cert, next, oldView), 'a cert of the replaced signing key is refused');
    r.check(!await E2E.verifyVenueCert(await makeCert(next, 'app-1', venue, 1n), next, oldView), 'a re-issue that restarts at generation 1 is refused');
    r.check(!!await E2E.verifyVenueCert(await makeCert(next, 'app-1', venue, 4n), next, oldView), 'a re-issue that continues the generation verifies');
  }

  // --- C++ sealed, the browser opens ---

  async function openCpp(out) {
    const r = R();
    const t = state.tenant;
    r.check(out.keyId === b64u(await E2E.keyId(t)), 'C++ key_id matches');
    r.check(out.pairingCode === await E2E.pairingCode(t), 'C++ pairing code matches');
    const venue = { kem: unb64u(out.venue.kem), sig: unb64u(out.venue.sig) };
    r.check(out.venue.keyId === b64u(await E2E.venueKeyId(venue)), 'C++ venue key id matches');
    const certs = new Map();
    const certFor = async (app) => {
      if (!certs.has(app)) certs.set(app, await certify(t, app, venue));
      return certs.get(app);
    };
    let opened = 0, swept = 0;
    for (const e of out.envelopes) {
      const m = meta(e.meta), env = unb64u(e.env), want = unb64u(e.pt);
      const tag = `cpp envelope seq ${e.meta.seq} kind ${e.meta.kind}`;
      const cert = await certFor(m.appId);
      r.check(await E2E.verifyEnvelope(m, env, cert), tag + ' verify');
      try {
        const { pt } = await E2E.open(m, env, t, cert);
        r.check(equal(pt, want), tag + ' plaintext');
        opened++;
      } catch (err) { r.check(false, tag + ' open: ' + err); }
      if (env.length < 3800 && swept < 4) {
        for (const i of positions(env, 97)) {
          const x = env.slice(); x[i] ^= 1 << (i % 8);
          let ok = false;
          try { await E2E.open(m, x, t, cert); ok = true; } catch {}
          r.check(!ok, tag + ' changed byte ' + i + ' fails');
        }
        swept++;
      }
      await r.fails(E2E.open({ ...m, seq: m.seq + 1n }, env, t, cert), tag + ' other seq fails');
      await r.fails(E2E.open({ ...m, appId: m.appId + 'x' }, env, t, cert), tag + ' other app fails');
    }
    r.notes.push(`opened ${opened} C++ envelopes, changed bytes throughout ${swept} small ones`);

    for (const [name, kind] of [['chunk', 'log'], ['live', 'live']]) {
      const s = out[name], m = meta(s.meta), env = unb64u(s.env);
      // The exported keys match when the C++ records open below.
      const cert = await certFor(m.appId);
      let key;
      try {
        if (name === 'live') {
          ({ recordKey: key } = await E2E.liveSetupOpen(m, env, t, cert, state.browserNonce));
          const wrong = state.browserNonce.slice(); wrong[0] ^= 1;
          await r.fails(E2E.liveSetupOpen(m, env, t, cert, wrong), 'live setup with another nonce fails');
        } else {
          const o = await E2E.open(m, env, t, cert, { export: E2E.EXPORT.chunk });
          key = o.recordKey;
          r.check(equal(o.pt, unb64u(s.pt)), 'chunk setup plaintext');
        }
      } catch (err) { r.check(false, name + ' setup open: ' + err); continue; }
      const op = new E2E.RecordOpener(key, kind);
      for (const rec of s.records) {
        const hdr = unb64u(rec.header), ct = unb64u(rec.ct), c = BigInt(rec.counter);
        const h2 = hdr.slice(); h2[0] ^= 1;
        await r.fails(E2E.recordOpen(key, kind, c, h2, ct), `${name} record ${c} with a changed header fails`);
        await r.fails(E2E.recordOpen(key, kind, c + 1n, hdr, ct), `${name} record ${c} under another counter fails`);
        try {
          r.check(equal(await op.open(c, hdr, ct), unb64u(rec.pt)), `${name} record ${c} opens`);
        } catch (err) { r.check(false, `${name} record ${c} open: ${err}`); }
        await r.fails(op.open(c, hdr, ct), `${name} record ${c} replay refused`);
      }
    }

    // Venue binding: C++ venue A signed an envelope claiming "app-b", which
    // this browser certifies for venue B only.
    {
      const m = meta(out.impostor.meta), env = unb64u(out.impostor.env);
      const venueB = { kem: unb64u(out.venueB.kem), sig: unb64u(out.venueB.sig) };
      const certB = await certify(t, m.appId, venueB);
      await r.fails(E2E.open(m, env, t, certB), "impostor: venue B's cert for app-b refuses venue A's envelope");
      r.check(!await E2E.verifyEnvelope(m, env, certB), "impostor: verifyEnvelope refuses it too");
      await r.fails(E2E.open(m, env, t, await certFor('app-1')), "impostor: venue A's cert for app-1 refuses its app-b envelope");
    }

    // C++ signed a venue cert and a rotation statement under cppTenant.
    const ct = { tenantId: out.cppTenant.tenantId, kem: unb64u(out.cppTenant.kem), sig: unb64u(out.cppTenant.sig) };
    r.check(out.cppTenant.keyId === b64u(await E2E.keyId(ct)), 'cppTenant key_id matches');
    r.check(out.cppTenant.pairingCode === await E2E.pairingCode(ct), 'cppTenant pairing code matches');
    const cert = await E2E.verifyVenueCert(unb64u(out.certByCpp), ct, await seen(4n, venue));
    r.check(cert && cert.appId === 'app-cpp' && cert.generation === 4n && equal(cert.venue.kem, venue.kem) && equal(cert.venue.sig, venue.sig), 'C++ venue cert verifies');
    r.check(!await E2E.verifyVenueCert(unb64u(out.certByCpp), ct, await seen(5n, venue)), 'C++ venue cert refused below generation 5');
    r.check(!await E2E.verifyVenueCert(unb64u(out.certByCpp), ct, await seen(4n, t)), 'C++ venue cert refused for another venue key at generation 4');
    const certX = unb64u(out.certByCpp); certX[10] ^= 1;
    r.check(!await E2E.verifyVenueCert(certX, ct, NONE), 'changed C++ venue cert fails');
    r.check(!await E2E.verifyVenueCert(unb64u(out.certByCpp), { ...ct, tenantId: 'other' }, NONE), 'C++ venue cert for another tenant id fails');
    const rot = await E2E.verifyRotation(unb64u(out.rotationByCpp), ct, 6n);
    r.check(rot && rot.generation === 7n, 'C++ rotation verifies over generation 6');
    r.check(!await E2E.verifyRotation(unb64u(out.rotationByCpp), ct, 7n), 'C++ rotation refused at generation 7');

    // The browser's tenant signs a venue cert for the C++ venue, and a rotation.
    const myCert = await makeCert(t, 'app-1', venue, 5n);
    const next = await E2E.newTenant(t.tenantId);
    const myRot = await E2E.signRotation({ tenantId: t.tenantId, generation: 2n,
      newKem: next.tenant.kem, newSig: next.tenant.sig, timeMs: 1766300004000n }, t, t.signing);
    r.check(!!await E2E.verifyVenueCert(myCert, t, await seen(5n, venue)), 'own venue cert verifies');
    r.check(!!await E2E.verifyRotation(myRot, t, 1n), 'own rotation verifies');
    state.cert = myCert; state.rotation = myRot;
    return done(r);
  }

  // --- the browser seals, C++ opens ---

  async function sealForCpp(out) {
    const r = R();
    const to = { tenantId: out.cppTenant.tenantId, kem: unb64u(out.cppTenant.kem), sig: unb64u(out.cppTenant.sig) };
    const venue = await newVenue();
    const envelopes = [];
    let seq = 0;
    for (const kind of Object.keys(E2E.KIND)) {
      for (const pt of [new Uint8Array(0), utf8('hello'), utf8('ブラウザから ✓'), randBig(100000)]) {
        const m = { tenantId: to.tenantId, appId: 'js-' + kind, kind: E2E.KIND[kind], seq: seq++, timeMs: 1766300010000 + seq };
        const { envelope } = await E2E.seal(meta(m), to, venue, pt);
        envelopes.push({ meta: m, env: b64u(envelope), pt: b64u(pt) });
      }
    }
    const header = (i) => E2E.concat(H('03' + '0500' + '0000000002800168'), Uint8Array.of(i));
    async function stream(kind, m, setup) {
      const { envelope, recordKey } = await setup();
      const s = new E2E.RecordSealer(recordKey, kind);
      const records = [];
      for (let i = 0; i < 4; i++) {
        const pt = i === 2 ? randBig(70000) : utf8(`js ${kind} record ${i} / 記録`);
        const { counter, ct } = await s.seal(header(i), pt);
        records.push({ counter: Number(counter), header: b64u(header(i)), ct: b64u(ct), pt: b64u(pt) });
      }
      return { meta: m, env: b64u(envelope), records };
    }
    const cm = { tenantId: to.tenantId, appId: 'js-1', kind: E2E.KIND.log, seq: 500, timeMs: 1766300020000 };
    const chunk = await stream('log', cm, () => E2E.seal(meta(cm), to, venue, utf8('js chunk stream'), { export: E2E.EXPORT.chunk }));
    chunk.pt = b64u(utf8('js chunk stream'));
    const lm = { tenantId: to.tenantId, appId: 'js-1', kind: E2E.KIND.live, seq: 2, timeMs: 1766300030000 };
    const live = await stream('live', lm, () => E2E.liveSetupSeal(meta(lm), to, venue, unb64u(out.cppNonce)));
    r.check(envelopes.length === 32, 'sealed 32 envelopes');
    // Venue binding: this venue (A) signs an envelope claiming "js-impostor",
    // which C++ certifies for venue B only.
    const venueB = await newVenue();
    const im = { tenantId: to.tenantId, appId: 'js-impostor', kind: E2E.KIND.event, seq: 900, timeMs: 1766300040000 };
    const impostor = { meta: im, env: b64u((await E2E.seal(meta(im), to, venue, utf8('not js-impostor'))).envelope) };
    return done(r, {
      jsOut: {
        venue: { kem: b64u(venue.kem), sig: b64u(venue.sig), keyId: b64u(await E2E.venueKeyId(venue)) },
        envelopes, chunk, live, cert: b64u(state.cert), rotation: b64u(state.rotation),
        impostor, venueB: { kem: b64u(venueB.kem), sig: b64u(venueB.sig) },
        // The tenant's two secrets as the browser exports them.
        decryptKey: b64u(state.tenant.raw.decryptKey), signingKey: b64u(state.tenant.raw.signingKey),
      },
    });
  }

  // kat.json: published vectors of the parts. ML-KEM-768 and ML-DSA-44 on
  // their own are noble's or the browser's; e2e.js uses the first only
  // inside the hybrid KEM. WebCrypto takes no randomness and gives no public
  // key of a private one, so natively the keys come from seeds and a
  // signature is checked by verifying it.
  async function runKat(k) {
    const r = R(), native = await mode() === 'native', n = globalThis.E2E_PQC, s = crypto.subtle;
    const get = (t, f) => unb64u(t[f] || '');
    const isHash = async (b, t, f) => equal(await E2E.sha256(b), get(t, f));
    const attempt = (f) => { try { return f(); } catch { return null; } };
    const count = {};
    const part = (name, from) => { count[name] = r.checks - from; return r.checks; };
    let at = 0;
    const KEM = { name: 'ML-KEM-768' }, SIG = { name: 'ML-DSA-44' };
    if (!native) {
      for (const t of k.mlkemKeygen) {
        const kp = n.ml_kem768.keygen(get(t, 'coins'));
        r.check(await isHash(kp.publicKey, t, 'ek') && await isHash(kp.secretKey, t, 'dk'), 'ML-KEM-768 keygen ' + t.id);
      }
      for (const t of k.mlkemEncaps) {
        const m = new Uint8Array(32); m.set(get(t, 'm'));
        const x = attempt(() => n.ml_kem768.encapsulate(get(t, 'ek'), m));
        r.check(!!x === t.ok, 'ML-KEM-768 encaps ' + t.id);
        if (x) r.check(await isHash(x.cipherText, t, 'c') && equal(x.sharedSecret, get(t, 'k')), 'ML-KEM-768 encaps output ' + t.id);
      }
      for (const t of k.mlkemDecaps) {
        const sk = t.coins ? n.ml_kem768.keygen(get(t, 'coins')).secretKey : get(t, 'dk');
        const ss = attempt(() => n.ml_kem768.decapsulate(get(t, 'c'), sk));
        r.check(!!ss === t.ok, 'ML-KEM-768 decaps ' + t.id);
        if (ss) r.check(equal(ss, get(t, 'k')), 'ML-KEM-768 decaps output ' + t.id);
      }
      at = part('ML-KEM-768', at);
      for (const t of k.mldsaKeygen) {
        const kp = n.ml_dsa44.keygen(get(t, 'seed'));
        r.check(await isHash(kp.publicKey, t, 'pk') && await isHash(kp.secretKey, t, 'sk'), 'ML-DSA-44 keygen ' + t.id);
      }
      for (const t of k.mldsaSign) {
        const sk = t.seed ? n.ml_dsa44.keygen(get(t, 'seed')).secretKey : get(t, 'sk');
        const sig = attempt(() => n.ml_dsa44.sign(get(t, 'msg'), sk, { context: get(t, 'ctx'), extraEntropy: t.rnd ? get(t, 'rnd') : false }));
        r.check(!!sig === t.ok, 'ML-DSA-44 sign ' + t.id);
        if (sig) r.check(await isHash(sig, t, 'sig'), 'ML-DSA-44 sign output ' + t.id);
      }
    } else {
      const has = await s.importKey('raw-seed', new Uint8Array(64), KEM, false, ['decapsulateBits']).then(() => true, () => false);
      for (const t of has ? k.mlkemDecaps.filter((x) => x.coins) : []) {
        let ss = null;
        try {
          const sk = await s.importKey('raw-seed', get(t, 'coins'), KEM, false, ['decapsulateBits']);
          ss = new Uint8Array(await s.decapsulateBits(KEM, sk, get(t, 'c')));
        } catch {}
        r.check(!!ss === t.ok && (!ss || equal(ss, get(t, 'k'))), 'ML-KEM-768 decaps ' + t.id);
      }
      at = part('ML-KEM-768', at);
      for (const t of k.mldsaSign.filter((x) => x.seed)) {
        let ok = false;
        try {
          const alg = { ...SIG, context: get(t, 'ctx') };
          const sk = await s.importKey('raw-seed', get(t, 'seed'), SIG, false, ['sign']);
          const sig = new Uint8Array(await s.sign(alg, sk, get(t, 'msg')));
          const pk = n.ml_dsa44.keygen(get(t, 'seed')).publicKey;
          ok = await isHash(pk, t, 'pk') && n.ml_dsa44.verify(sig, get(t, 'msg'), pk, { context: get(t, 'ctx') });
        } catch {}
        r.check(ok === t.ok, 'ML-DSA-44 sign, checked by noble ' + t.id);
      }
    }
    for (const t of k.mldsaVerify) {
      const pk = unb64u(k.mldsaPublicKeys[t.pk]), ctx = get(t, 'ctx'), sig = get(t, 'sig'), msg = get(t, 'msg');
      let ok = false;
      try {
        ok = native
          ? await s.verify({ ...SIG, context: ctx }, await s.importKey('raw-public', pk, SIG, true, ['verify']), sig, msg)
          : n.ml_dsa44.verify(sig, msg, pk, { context: ctx });
      } catch {}
      r.check(ok === t.ok, 'ML-DSA-44 verify ' + t.id);
    }
    at = part('ML-DSA-44', at);
    for (const t of k.xwing) {
      const own = await E2E.kem.expand(get(t, 'sk'));
      r.check(await isHash(own.publicKey, t, 'pk'), 'X-Wing pk');
      const { enc, ss } = await E2E.kem.encap(own.publicKey, get(t, 'eseed'));
      r.check(await isHash(enc, t, 'ct') && equal(ss, get(t, 'ss')), 'X-Wing encapsulate');
      const key = await E2E.kem.importSeed(get(t, 'sk'), own.publicKey);
      r.check(equal(await E2E.kem.decap(key, enc), get(t, 'ss')), 'X-Wing decapsulate');
    }
    at = part('X-Wing', at);
    const c = k.composite, pk = get(c, 'pk'), m = get(c, 'm'), ctx = get(c, 'ctx'), sig = get(c, 's'), sigC = get(c, 'sWithContext');
    r.check(await E2E.sig.verify(pk, m, sig), 'RFC 10073 s');
    r.check(await E2E.sig.verify(pk, m, sigC, ctx), 'RFC 10073 sWithContext');
    r.check(!await E2E.sig.verify(pk, m, sigC) && !await E2E.sig.verify(pk, m, sig, ctx), 'RFC 10073: the context counts');
    for (const [name, b] of brokenSigs(sig, sigC)) r.check(!await E2E.sig.verify(pk, m, b), `RFC 10073: ${name} fails`);
    const sk = await E2E.sig.importSeeds(get(c, 'sk').slice(0, 32), get(c, 'sk').slice(32), pk).catch(() => null);
    r.check(!!sk, 'RFC 10073 sk gives pk');
    if (sk) {
      r.check(await E2E.sig.verify(pk, m, await E2E.sig.sign(sk, m, ctx), ctx), 'RFC 10073 sk signs');
      r.check(equal((await E2E.sig.sign(sk, m)).slice(2420), sig.slice(2420)), 'RFC 10073 Ed25519 half');
    }
    part('RFC 10073', at);
    r.notes.push('checks: ' + Object.entries(count).map(([a, b]) => `${a} ${b}`).join(', '));
    return done(r);
  }

  // e2e-vectors.json: this suite as a whole, as C++ wrote it. Everything but
  // the signatures is computed again here and must be the same bytes.
  async function runSuiteVectors(f) {
    const r = R();
    const dec = (o, ...names) => Object.fromEntries(names.map((x) => [x, unb64u(o[x])]));
    const body = (b) => b.slice(0, -2484);
    r.check(f.suite.kem === E2E.KEM_ID && f.suite.kdf === 1 && f.suite.aead === E2E.AEAD_AES256GCM && f.suite.sig === E2E.SIG_ID, 'suite numbers');
    const tp = { tenantId: f.tenant.tenantId, ...dec(f.tenant, 'kem', 'sig') };
    r.check(b64u(await E2E.keyId(tp)) === f.tenant.keyId && await E2E.pairingCode(tp) === f.tenant.pairingCode, 'tenant key id, pairing code');
    const t = await E2E.importDecryptKey(unb64u(f.tenant.decryptKey), tp);
    const signing = await E2E.importSigningKey(unb64u(f.tenant.signingKey), tp);
    const v = dec(f.venue, 'kem', 'sig', 'mldsaSeed', 'ed25519Seed');
    const vid = await E2E.venueKeyId(v);
    r.check(b64u(vid) === f.venue.keyId, 'venue key id');
    const sigKey = await E2E.sig.importSeeds(v.mldsaSeed, v.ed25519Seed, v.sig);

    const certBytes = unb64u(f.cert.bytes);
    const cert = await E2E.verifyVenueCert(certBytes, tp, await seen(3n, v));
    r.check(!!cert && cert.appId === f.cert.appId && cert.generation === BigInt(f.cert.generation), 'cert verifies');
    r.check(!await E2E.verifyVenueCert(certBytes, tp, await seen(4n, v)), 'cert below the remembered generation is refused');
    r.check(equal(body(await E2E.signVenueCert({ tenantId: tp.tenantId, appId: f.cert.appId, generation: BigInt(f.cert.generation), venue: v }, signing)),
      body(certBytes)), 'cert bytes');
    const rotBytes = unb64u(f.rotation.bytes);
    r.check(!!await E2E.verifyRotation(rotBytes, tp, 1n) && !await E2E.verifyRotation(rotBytes, tp, 2n), 'rotation verifies, once');
    r.check(equal(body(await E2E.signRotation({ tenantId: tp.tenantId, generation: BigInt(f.rotation.generation),
      ...dec(f.rotation, 'newKem', 'newSig'), timeMs: BigInt(f.rotation.timeMs) }, tp, signing)), body(rotBytes)), 'rotation bytes');

    for (const e of f.envelopes) {
      const m = meta(e.meta), x = dec(e, 'eseed', 'pt', 'aad', 'key', 'baseNonce', 'exporterSecret', 'chunkKey', 'liveKey', 'env');
      const tag = `envelope kind ${e.meta.kind}: `;
      const keyId = await E2E.keyId(tp), aad = E2E.buildAad(m, keyId);
      r.check(equal(aad, x.aad), tag + 'AAD');
      const { enc, ctx } = await E2E.setupBaseS(tp.kem, E2E.infoFor(m.kind), x.eseed);
      const back = await E2E.setupBaseR(enc, t.kemKey, E2E.infoFor(m.kind));
      for (const [name, c] of [['sender', ctx], ['receiver', back]]) {
        r.check(equal(c.baseNonce, x.baseNonce) && equal(c.exporterSecret, x.exporterSecret), tag + name + ' nonce, exporter secret');
        r.check(equal(await c.export(utf8('chunk-key'), 32), x.chunkKey) && equal(await c.export(utf8('live-key'), 32), x.liveKey), tag + name + ' exported keys');
      }
      // The key is not exposed: the vector's key opens what the context sealed.
      const ct = await ctx.seal(aad, x.pt);
      const ref = await crypto.subtle.importKey('raw', x.key, 'AES-GCM', false, ['decrypt']);
      r.check(equal(new Uint8Array(await crypto.subtle.decrypt({ name: 'AES-GCM', iv: x.baseNonce, additionalData: aad }, ref, ct)), x.pt), tag + 'key');
      const env = { ver: 1, kem: E2E.KEM_ID, kdf: 1, aead: E2E.AEAD_AES256GCM, sigId: E2E.SIG_ID, keyId, enc, ct, venueKeyId: vid };
      env.sig = await E2E.sig.sign(sigKey, E2E.envelopeSigInput(aad, env));
      const own = E2E.encodeEnvelope(env);
      r.check(equal(body(own), body(x.env)), tag + 'bytes');
      for (const [name, b] of [['the published one', x.env], ['our own', own]])
        r.check(equal((await E2E.open(m, b, t, cert)).pt, x.pt), tag + name + ' opens');
    }
    for (const c of f.records) {
      const x = dec(c, 'key', 'header', 'pt', 'ct'), key = await E2E.importRecordKey(x.key);
      r.check(equal(await E2E.recordSeal(key, c.kind, BigInt(c.counter), x.header, x.pt), x.ct), 'record ' + c.counter);
      r.check(equal(await E2E.recordOpen(key, c.kind, BigInt(c.counter), x.header, x.ct), x.pt), 'record open ' + c.counter);
    }
    return done(r);
  }

  // Mean milliseconds per operation, for the docs; no check.
  async function bench() {
    const t = await newTenant('tenant-bench'), venue = await newVenue(), cert = await certify(t, 'app-1', venue);
    const m = { tenantId: t.tenantId, appId: 'app-1', kind: 'log', seq: 1n, timeMs: 1766300000000n };
    const out = {};
    const time = async (name, f) => {
      await f();   // warm up
      const t0 = performance.now(); let n = 0;
      do { await f(); n++; } while (performance.now() - t0 < 250);
      out[name] = ((performance.now() - t0) / n).toFixed(2);
    };
    const msg = rand(1000), sig = await E2E.sig.sign(venue.sigKey, msg);
    await time('sign', () => E2E.sig.sign(venue.sigKey, msg));
    await time('verify', () => E2E.sig.verify(venue.sig, msg, sig));
    for (const kib of [1, 256]) {
      const pt = randBig(kib * 1024), { envelope } = await E2E.seal(m, t, venue, pt);
      await time(`seal ${kib} KiB`, () => E2E.seal(m, t, venue, pt));
      await time(`open ${kib} KiB`, () => E2E.open(m, envelope, t, cert));
    }
    return Object.entries(out).map(([k, v]) => `${k} ${v} ms`).join(', ');
  }

  globalThis.T = {
    ua: () => navigator.userAgent, use, runVectors, runKat, runSuiteVectors, bench, makeTenant, importTests, nativeKemProbe, localTests, openCpp, sealForCpp,
  };
})();
