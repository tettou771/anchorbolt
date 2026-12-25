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

  // Ed25519 points refused as A or R: the eight of small order, and y >= p.
  const REFUSED_POINTS = [
    '0100000000000000000000000000000000000000000000000000000000000000',
    'ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f',
    'ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff',
    '0000000000000000000000000000000000000000000000000000000000000000',
    '0000000000000000000000000000000000000000000000000000000000000080',
    '26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc05',
    '26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc85',
    'c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a',
    'c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac03fa',
    '0100000000000000000000000000000000000000000000000000000000000080',
    'eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f',
    'edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f',
    'edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff',
    'eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff',
  ];
  // name, A, message, signature, verifies. The same table is in E2ESelftest.cpp.
  // null: holds only with the cofactor. C++ (Monocypher) accepts it; WebCrypto
  // answers by its engine, so edDiffer() reports the answer and run.mjs
  // compares it with Chrome's (docs/ARCHITECTURE.md, "Limit").
  const ED_EDGE = [
    ['ordinary', 'c1de54e150a9d0aa137fcc8322cce7953e44b3aa6823dea09fef589fa4e0352e', '00',
      '033377d6d9c46d4a9f1d5ed533ca3ae15b6321d6c86bf5dc6a70281ded5a7ffd99a3b93dd4941093b9c60f35292655a0d5d6268131da385199f60d2fefaa8705', true],
    ['mixed-order key, holds only with the cofactor', '3a5af045eeb3ee5e040367f3d735dfba19cbf431ebab3302cfe49cb642af81ed', '00',
      '033377d6d9c46d4a9f1d5ed533ca3ae15b6321d6c86bf5dc6a70281ded5a7ffdabe8bc47f6c8c3243c10fd33104ea987443f07b5902c3252eb5b17ad2b695608', null],
    ['mixed-order key, holds exactly', '3a5af045eeb3ee5e040367f3d735dfba19cbf431ebab3302cfe49cb642af81ed', '01',
      '4e9909c6cc1b8ba1c42732af6d29c8d1d3963b4ac0ffcd0b13a433cdf1ad48b669ad37bae9365976d6df9cfe1f7d5f4f300adff93c250455b1b58bd77a1af906', true],
    ['mixed-order R, holds only with the cofactor', 'c1de54e150a9d0aa137fcc8322cce7953e44b3aa6823dea09fef589fa4e0352e', '00',
      'fc23af0be8f49017be5493c5f3c69eaa314b802e235b34c11b433fde1ca2de8e6d6e25c8a5483ce21f14d5b4456612d91846e739365eabd7f38b0744fe964c09', null],
    ['small-order key, holds exactly for any message', '0100000000000000000000000000000000000000000000000000000000000000', '00',
      'b3dfb558cb7dc22a6f6b5256786aa19b1dc392a45c9b2ef52c397445f648aab8be10408b6bd2025150500b96cf33cec20f59f2da87f2dbbd45eb9c57d1fa6c06', false],
    ['small-order R, holds exactly', 'c1de54e150a9d0aa137fcc8322cce7953e44b3aa6823dea09fef589fa4e0352e', '00',
      '01000000000000000000000000000000000000000000000000000000000000000abe7c320d32020ed93afb190753546b14ddc75abd6062813dca157f5a84420b', false],
    ['non-canonical R', 'c1de54e150a9d0aa137fcc8322cce7953e44b3aa6823dea09fef589fa4e0352e', '00',
      'eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7ffb6f2219492eb77aae8f84738e131860f6447e238e079e5a672cc7a752409208', false],
  ];

  async function edDiffer() {
    const out = {};
    for (const [name, pk, msg, sg, ok] of ED_EDGE)
      if (ok === null) out[name] = await E2E.ed25519.verify(H(pk), H(msg), H(sg)) ? 'accepted' : 'refused';
    return out;
  }
  async function edgeTests(r) {
    for (const [name, pk, msg, sg, ok] of ED_EDGE)
      if (ok !== null) r.check(await E2E.ed25519.verify(H(pk), H(msg), H(sg)) === ok, `ed25519: ${name} ${ok ? 'verifies' : 'is refused'}`);
    const g = await E2E.sig.generateRaw(), m = utf8('m');
    const good = await E2E.ed25519.sign(await E2E.ed25519.importPrivate(g.edSeed), m);
    let pass = 0;
    for (const h of REFUSED_POINTS) {
      const s = good.slice(), k = g.publicKey.slice();
      s.set(H(h)); k.set(H(h), 1312);
      if (await E2E.ed25519.verify(k.slice(1312), m, good) || await E2E.ed25519.verify(g.publicKey.slice(1312), m, s)) pass++;
      try { E2E.sig.checkPublic(k); pass++; } catch {}
    }
    E2E.sig.checkPublic(g.publicKey);
    r.check(pass === 0, 'small-order and non-canonical Ed25519 points are no public keys');
  }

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
    r.check(hex.to(aad) === '02' + '0002' + '7431' + '0003' + '617070' + '02' + '0102030405060708' +
      'fffffffffffffffe' + '0010' + '00112233445566778899aabbccddeeff', 'AAD layout');
    r.check(hex.to(E2E.recordAad('live', 5n, H('aabb'))) === '02' + '08' + '0000000000000005' + '0002' + 'aabb', 'record AAD layout');
    r.check(equal(E2E.infoFor('live'), utf8('anchorbolt/e2e/v2/live')), 'info for live');
    // 9 is reserved: refused by name and by number.
    for (const kind of [0, 9, 11, 'member-key', undefined]) {
      let threw = 0;
      for (const f of [() => E2E.infoFor(kind), () => E2E.recordAad(kind, 0n, H('')), () => E2E.buildAad({ tenantId: 't1', appId: 'app', kind, seq: 1n, timeMs: 1n }, H('00'))])
        try { f(); } catch { threw++; }
      r.check(threw === 3, `kind ${kind} is refused`);
    }
    r.check(E2E.KIND.key === 10 && equal(E2E.infoFor(10), utf8('anchorbolt/e2e/v2/key')) &&
      equal(E2E.infoFor('key'), E2E.infoFor(10)) && E2E.recordAad(10, 0n, H(''))[1] === 10 &&
      equal(E2E.buildAad({ tenantId: 't', appId: 'a', kind: 10, seq: 0n, timeMs: 0n }, H('')),
        E2E.buildAad({ tenantId: 't', appId: 'a', kind: 'key', seq: 0n, timeMs: 0n }, H(''))), 'kind key / 10 is valid');
    const tp = { tenantId: 'tenant', kem: Uint8Array.from({ length: 1216 }, (_, j) => j * 7), sig: Uint8Array.from({ length: 1344 }, (_, j) => j * 5 + 1) };
    const kh = await E2E.tenantKeyHash(tp);
    r.check(equal(kh, await E2E.sha256(E2E.concat(utf8('anchorbolt/tenant-key/v1'), Uint8Array.of(0, 6), utf8('tenant'), Uint8Array.of(0x64, 0x7a), tp.kem, Uint8Array.of(0, 0x27), tp.sig))), 'tenant key hash input layout');
    r.check((await E2E.pairingCode(tp)).length === 32, 'pairing code is 32 characters');
    // Each of the four public keys is under the key id and the pairing code.
    for (const [name, f, at] of [['ML-KEM', 'kem', 0], ['X25519', 'kem', 1184], ['ML-DSA', 'sig', 0], ['Ed25519', 'sig', 1312]]) {
      const x = { ...tp, [f]: tp[f].slice() };
      x[f][at] ^= 1;
      r.check(!equal(await E2E.keyId(x), await E2E.keyId(tp)) && await E2E.pairingCode(x) !== await E2E.pairingCode(tp), `the key id and pairing code depend on the ${name} key`);
    }
    r.notes.push('fixed tenant key hash: ' + hex.to(kh));
    return done(r, { fixedTenantHash: hex.to(kh) });
  }

  // A tenant from one user key, with opaque KEM and signing handles.
  const tenantKeys = async (tenantId) => {
    const s = E2E.userKey.generate();
    let seeds;
    try {
      const t = await E2E.userKey.decryptionKey(s, tenantId);
      const signing = await E2E.userKey.signingKey(s, tenantId);
      seeds = await E2E.userKey.seeds(s, tenantId);
      const sigKey = await E2E.sig.importSeeds(seeds.mldsa, seeds.ed, t.sig);
      return { ...t, text: await E2E.userKey.toText(s), signing, rawSigning: { tenantId, sig: t.sig, sigKey } };
    } finally {
      E2E.wipe(s);
      if (seeds) E2E.wipe(...Object.values(seeds));
    }
  };

  // Export a record key and discard the raw secret after import.
  const recordKeyFrom = async (ctx, label) => {
    const raw = await ctx.export(utf8(label), 32);
    try { return await E2E.importRecordKey(raw); } finally { E2E.wipe(raw); }
  };
  const header = (h) => ({ ...h, seq: BigInt(h.seq), atMs: BigInt(h.atMs), ek: unb64u(h.ek) });
  const changedMeta = (m) => [
    ['tenantId', m.tenantId + 'x'], ['appId', m.appId + 'x'],
    ['kind', m.kind === 'log' || m.kind === E2E.KIND.log ? 'event' : 'log'],
    ['seq', m.seq + 1n], ['timeMs', m.timeMs + 1n],
  ];
  const changedHeader = (h) => [
    ...changedMeta({ ...h, timeMs: h.atMs }).filter(([k]) => k !== 'timeMs'),
    ['atMs', h.atMs + 1n], ['ek', Uint8Array.from(h.ek, (v) => v ^ 1)],
  ];
  // Every prefix and length byte, and samples of both halves of enc and ct.
  const envelopeOffsets = (b) => {
    const offsets = new Set([...Array(25).keys(), 1145, 1146, 1147, 1148, 1113, 1144, b.length - 1]);
    for (let i = 25; i < 1145; i += 97) offsets.add(i);
    for (let i = 1149; i < b.length; i += 97) offsets.add(i);
    return offsets;
  };

  // Bytes signed by hand, as only the holder of the tenant's signing key
  // could: what the signing functions refuse to make, the verifying ones must
  // refuse too. Names here are bytes.
  const be = (v, n) => Uint8Array.from({ length: n }, (_, i) => Number(BigInt(v) >> BigInt(8 * (n - 1 - i)) & 255n));
  const str = (b) => E2E.concat(be(b.length, 2), b);
  const keys = (kem, sig) => E2E.concat(be(E2E.KEM_ID, 2), kem, be(E2E.SIG_ID, 2), sig);
  const signedBytes = async (t, tag, body) => E2E.concat(body, await E2E.sig.sign(t.rawSigning.sigKey, E2E.concat(utf8(tag), body)));
  const rawRotation = (t, tenantId, fromHash, kem, sig) => signedBytes(t, 'anchorbolt/rotate/v1',
    E2E.concat(be(1, 1), be(E2E.SIG_ID, 2), str(tenantId), fromHash, be(2, 8), keys(kem, sig), be(1, 8)));

  const holder = (generation) => ({ generation, maxGenerationStep: 1000n, nowMs: 0n });
  const rawOff = (t, o, tag = 'anchorbolt/e2e-off/v1') => signedBytes(t, tag,
    E2E.concat(be(o.ver ?? 1, 1), be(o.sigId ?? E2E.SIG_ID, 2), str(typeof o.tenantId === 'string' ? utf8(o.tenantId) : o.tenantId),
      o.fromHash, be(o.generation, 8), be(o.mode ?? 0, 1), be(o.timeMs, 8), be(o.expiresMs, 8)));
  const rawRotationFields = (t, o, tag = 'anchorbolt/rotate/v1') => signedBytes(t, tag,
    E2E.concat(be(o.ver ?? 1, 1), be(o.sigId ?? E2E.SIG_ID, 2), str(utf8(o.tenantId)), o.fromHash,
      be(o.generation, 8), keys(o.newKem, o.newSig), be(o.timeMs, 8)));

  const withoutNoble = async (f) => {
    const lib = globalThis.E2E_PQC;
    globalThis.E2E_PQC = undefined;
    try { return await f(); } finally { globalThis.E2E_PQC = lib; }
  };
  const thrown = async (f) => { try { await f(); return ''; } catch (e) { return String(e.message || e); } };

  // Rotations: which names, which bytes, which keys.
  async function statementTests() {
    const r = R();
    const t = await tenantKeys('tenant-a'), next = await tenantKeys('tenant-a');
    const id = utf8('tenant-a'), from = await E2E.tenantKeyHash(t);
    const turn = (b, tenant = t) => E2E.verifyRotation(b, tenant, holder(1n));

    r.check(!!await turn(await rawRotation(t, id, from, next.kem, next.sig)), 'a rotation built by hand verifies');

    // Names: well-formed UTF-8 or refused. A JS string can only fail by an
    // unpaired surrogate.
    for (const h of ['61ff62', '80', 'c0af', 'e09fbf', 'f08fbfbf', 'eda080', 'f4908080', '61e381', 'c328', 'f5808080', 'f6808080', 'f7bfbfbf']) {
      const rt = await rawRotation(t, H(h), from, next.kem, next.sig);
      const as = new TextDecoder().decode(H(h));
      r.check(!await turn(rt, { ...t, tenantId: as }), `signed statements with the name ${h} are refused`);
      r.check(await thrown(() => E2E.decodeRotation(rt)), `... and do not decode`);
    }
    for (const name of [7, undefined, new Uint8Array(2), new String('a')])
      r.check(/must be a string/.test(await thrown(() => E2E.tenantKeyHash({ ...t, tenantId: name }))), `a name that is no string (${typeof name}) is refused as such`);
    for (const name of ['a\ud800', '\udc00b', 7, undefined, new Uint8Array(2)]) {
      const tag = `the name ${typeof name === 'string' ? JSON.stringify(name) : typeof name}`;
      const x = { ...t, tenantId: name };
      await r.fails(E2E.tenantKeyHash(x), tag + ': no tenant key hash');
      r.check(!!await thrown(() => E2E.buildAad({ tenantId: 'tenant-a', appId: name, kind: 'log', seq: 1n, timeMs: 1n }, H('00'))), tag + ': no AAD');
    }
    // EF BB BF put into a signed statement, the length adjusted.
    {
      const insert = (b, len) => { const x = E2E.concat(b.slice(0, len + 2), H('efbbbf'), b.slice(len + 2)); x[len + 1] += 3; return x; };
      const bt = { ...t, tenantId: '\ufefftenant-a' };
      const s = await rawRotation(t, id, from, next.kem, next.sig);
      r.check(!await turn(insert(s, 3)) && !await turn(insert(s, 3), bt), 'a rotation with EF BB BF put before the tenant id is refused');
      r.check(E2E.decodeRotation(insert(s, 3)).tenantId === '\ufefftenant-a', '... and decodes with it');
    }

    // Keys no signature of which means anything.
    {
      let rotations = 0;
      for (const h of REFUSED_POINTS) {
        const bad = (k) => { const x = k.slice(); x.set(H(h), 1312); return x; };
        if (await turn(await rawRotation(t, id, from, next.kem, bad(next.sig)))) rotations++;
      }
      r.check(rotations === 0, 'a rotation to a signing key with such an Ed25519 point is refused');
    }

    // Rotations.
    {
      const rot = { tenantId: 'tenant-a', generation: 2n, newKem: next.kem, newSig: next.sig, timeMs: 1n };
      const sign = (change, key = t.signing) => E2E.signRotation({ ...rot, ...change }, key);
      r.check(!!await turn(await sign({})), 'a rotation is signed and verifies');
      const low = next.kem.slice(), malformed = next.kem.slice();
      low.fill(0, 1184); malformed.fill(255, 0, 3);
      r.check(!await turn(await rawRotation(t, id, from, low, next.sig)), 'a rotation to a low-order X25519 key is refused');
      r.check(!await turn(await rawRotation(t, id, from, malformed, next.sig)), 'a rotation to a malformed ML-KEM key is refused');
      const good = await sign({}), renamed = { ...t, tenantId: 'tenant-b' };
      r.check(!await turn(good, renamed), 'a rotation for another tenant id is refused');
      // The same with the hash of the reader's own key in it: only the
      // tenant id in the statement is wrong.
      r.check(!await turn(await rawRotation(t, utf8('tenant-b'), from, next.kem, next.sig)), 'a signed rotation that names another tenant id is refused');
      r.check(/generation/.test(await thrown(() => sign({ generation: 0n }))), 'a rotation with generation 0 is not signed');
      r.check(/same keys/.test(await thrown(() => sign({ newKem: t.kem, newSig: t.sig }))), 'a rotation to the same keys is not signed');
      r.check(!!await sign({ newKem: t.kem }) && !!await sign({ newSig: t.sig }), 'a rotation of one of the two keys is signed');
      await r.fails(sign({ tenantId: 'tenant-b' }), 'a rotation is not signed for another tenant id');
      r.check(!await turn(await rawRotationFields(t, { ...rot, fromHash: await E2E.tenantKeyHash(renamed) })),
        'a rotation from a key of another tenant id is refused');
      await r.fails(sign({ tenantId: 'tenant-b' }, { ...t.signing, tenantId: 'tenant-b' }), 'a rotation is not signed with a signing key of another tenant id');
      let pass = 0;
      for (let i = 0; i < 32; i++) {
        const f = from.slice(); f[i] ^= 1;
        if (await turn(await rawRotation(t, id, f, next.kem, next.sig))) pass++;
      }
      r.check(pass === 0, `a signed rotation with any byte of from_hash changed is refused (${pass} of 32 passed)`);
    }

    // Numbers that do not fit are errors, not other numbers.
    for (const g of [(1n << 64n) + 1n, 1n << 64n, -1n]) {
      await r.fails(E2E.signRotation({ tenantId: 'tenant-a', generation: g, newKem: next.kem, newSig: next.sig, timeMs: 1n }, t.signing), `generation ${g} is not signed (rotation)`);
    }
    const m = { tenantId: 'tenant-a', appId: 'app-1', kind: 'log', seq: 1n, timeMs: 1n };
    for (const change of [{ seq: -1n }, { seq: 1n << 64n }, { timeMs: 1n << 63n }, { timeMs: -(1n << 63n) - 1n }])
      r.check(!!await thrown(() => E2E.buildAad({ ...m, ...change }, H('00'))), `${Object.keys(change)[0]} ${Object.values(change)[0]} is an error`);
    r.check(hex.to(E2E.buildAad({ ...m, timeMs: -1n }, H('00'))).includes('ffffffffffffffff') && !!E2E.buildAad({ ...m, seq: (1n << 64n) - 1n }, H('00')),
      'the largest seq and a negative time still encode');

    // Without noble-pqc.js on a browser that needs it, nothing is "a bad
    // signature": the caller must learn that it could not check.
    if (await mode() === 'js') {
      const rot = await rawRotation(t, id, from, next.kem, next.sig);
      r.check(/noble-pqc/.test(await withoutNoble(() => thrown(() => turn(rot)))), 'verifyRotation without noble-pqc.js is an error');
      r.check(!!await turn(rot), '... and with it, it verifies');
    }
    // The same on a browser whose WebCrypto lacks one of the curves.
    {
      const rot = await rawRotation(t, id, from, next.kem, next.sig);
      const S = SubtleCrypto.prototype, { importKey } = S;
      const without = async (curve, f) => {
        S.importKey = function (...a) {
          return (a[2].name || a[2]) === curve ? Promise.reject(new DOMException('no ' + curve, 'NotSupportedError')) : importKey.apply(this, a);
        };
        try { return await thrown(f); } finally { S.importKey = importKey; }
      };
      for (const [curve, name, f] of [['Ed25519', 'verifyRotation', () => turn(rot)], ['X25519', 'verifyRotation', () => turn(rot)]])
        r.check((await without(curve, f)).includes('no ' + curve), `${name} without ${curve} in WebCrypto is an error`);
    }
    await edgeTests(r);
    return done(r);
  }

  // Off statements: independently signed fields, holder limits and strict bytes.
  async function offTests() {
    const r = R(), t = await tenantKeys('tenant-off'), next = await tenantKeys('tenant-off');
    const fromHash = await E2E.tenantKeyHash(t);
    const o = { tenantId: t.tenantId, fromHash, generation: 2n, mode: E2E.OFF_MODE_KEEP_KEY,
      timeMs: 1766300003000n, expiresMs: 1766300063000n };
    const h = { ...holder(1n), nowMs: o.timeMs + 1000n };
    const rot = { tenantId: t.tenantId, fromHash, generation: 2n, newKem: next.kem, newSig: next.sig, timeMs: o.timeMs };
    const bytes = await E2E.signOff(o, t.signing), decoded = E2E.decodeOff(bytes), raw = await rawOff(t, o);
    r.check(equal(E2E.encodeOff(decoded), bytes), 'off round trip');
    r.check(bytes.length === 2546 + utf8(o.tenantId).length, 'off size 2546 + n');
    r.check(equal(raw.slice(0, -2484), bytes.slice(0, -2484)), 'off independent body matches encoder');
    r.check(equal(E2E.offSigInput(decoded), E2E.concat(utf8('anchorbolt/e2e-off/v1'), raw.slice(0, -2484))),
      'off layout byte by byte and tag');
    r.check(E2E.OFF_VERSION === 1 && E2E.OFF_MODE_KEEP_KEY === 0 &&
      E2E.OFF_MAX_LIFETIME_MS === 2592000000n && E2E.OFF_MAX_AHEAD_MS === 86400000n &&
      equal(E2E.OFF_TAG, utf8('anchorbolt/e2e-off/v1')), 'off constants');
    const check = async (what, change = {}, known = h, accept = false) =>
      r.check(!!await E2E.verifyOff(await rawOff(t, { ...o, ...change }), t, known) === accept, 'off: ' + what);
    await check('fresh', {}, h, true);
    await check('exactly 30 days', { expiresMs: o.timeMs + E2E.OFF_MAX_LIFETIME_MS }, h, true);
    await check('exactly 24 hours ahead', {}, { ...h, nowMs: o.timeMs - E2E.OFF_MAX_AHEAD_MS }, true);
    await check('24 hours plus 1 ms ahead', {}, { ...h, nowMs: o.timeMs - E2E.OFF_MAX_AHEAD_MS - 1n });
    for (const mode of [1, 255]) await check('mode ' + mode, { mode });
    for (const nowMs of [o.expiresMs, o.expiresMs + 1n]) await check('expired at ' + nowMs, {}, { ...h, nowMs });
    await check('30 days plus 1 ms', { expiresMs: o.timeMs + E2E.OFF_MAX_LIFETIME_MS + 1n });
    const min = -(1n << 63n), max = (1n << 63n) - 1n;
    for (const timeMs of [0n, -1n, min])
      await check('nonpositive time ' + timeMs, { timeMs, expiresMs: 1000n }, { ...h, nowMs: 1n });
    for (const expiresMs of [o.timeMs, o.timeMs - 1n])
      await check('expiry at or before signing time', { expiresMs }, { ...h, nowMs: expiresMs - 1n });
    await check('lifetime to INT64_MAX', { timeMs: 1n, expiresMs: max }, { ...h, nowMs: 2n });
    await check('ahead across both i64 ends', { timeMs: max - 1n, expiresMs: max }, { ...h, nowMs: min });
    await check('now INT64_MAX', {}, { ...h, nowMs: max });
    await check('expiry INT64_MIN', { expiresMs: min });
    await check('valid with negative holder clock', { timeMs: 1n, expiresMs: 1000n }, { ...h, nowMs: 1n - E2E.OFF_MAX_AHEAD_MS }, true);
    await check('negative holder clock too far behind', { timeMs: 1n, expiresMs: 1000n }, { ...h, nowMs: -E2E.OFF_MAX_AHEAD_MS });
    await check('valid at upper i64 end', { timeMs: max - 1n, expiresMs: max }, { ...h, nowMs: max - 1n }, true);
    for (let i = 0; i < 32; i++) {
      const hash = fromHash.slice(); hash[i] ^= 1;
      await check('from_hash byte ' + i, { fromHash: hash });
    }
    for (const generation of [o.generation, o.generation + 1n]) await check('generation equal or below', {}, { ...h, generation });
    await check('generation step too large', { generation: h.generation + h.maxGenerationStep + 1n });
    await check('generation step exactly at limit', { generation: h.generation + h.maxGenerationStep }, h, true);
    await check('zero maximum step', {}, { ...h, maxGenerationStep: 0n });
    await check('generation must not wrap', { generation: 0n }, { ...h, generation: (1n << 64n) - 1n });
    await check('another tenant', { tenantId: t.tenantId + '-other' });
    r.check(!await E2E.verifyOff(await rawOff(next, o), t, h), 'off: another signing key');
    r.check(!await E2E.verifyOff(bytes, next, h), 'off: another current key');
    await check('version 2', { ver: 2 });
    await check('another signature suite', { sigId: 0x0028 });
    for (const name of ['61ff62', 'c0af', 'eda080']) {
      const bad = await rawOff(t, { ...o, tenantId: H(name) });
      r.check(!!await thrown(() => E2E.decodeOff(bad)), 'off decoder refuses invalid UTF-8 ' + name);
      r.check(!await E2E.verifyOff(bad, t, h), 'off refuses invalid UTF-8 ' + name);
    }
    const other = E2E.decodeOff(await rawOff(t, { ...o, generation: 3n }));
    for (const [what, sig] of brokenSigs(decoded.sig, other.sig))
      r.check(!await E2E.verifyOff(E2E.encodeOff({ ...decoded, sig }), t, h), 'off signature: ' + what);
    let changed = 0, cut = 0, added = 0;
    for (let i = 0; i < bytes.length; i++) {
      const bad = bytes.slice(); bad[i] ^= 0x20;
      if (await E2E.verifyOff(bad, t, h)) changed++;
      if (await E2E.verifyOff(bytes.slice(0, i), t, h)) cut++;
      if (await E2E.verifyOff(E2E.concat(bytes.slice(0, i), H('00'), bytes.slice(i)), t, h)) added++;
    }
    r.check(changed === 0 && cut === 0 && added === 0, `off every byte changed/cut/added refused (${changed}/${cut}/${added} passed)`);
    const trailing = E2E.concat(bytes, H('00'));
    r.check(!!await thrown(() => E2E.decodeOff(trailing)) && !await E2E.verifyOff(trailing, t, h), 'off trailing byte refused');
    r.check(!await E2E.verifyOff(await signedBytes(t, 'anchorbolt/e2e-off/v1', E2E.concat(raw.slice(0, -2484), H('00'))), t, h),
      'off signed trailing body byte refused');

    const rotation = await E2E.signRotation(rot, t.signing);
    for (const [name, original, verify, input, decode] of [
      ['off', bytes, E2E.verifyOff, E2E.offSigInput, E2E.decodeOff],
      ['rotation', rotation, E2E.verifyRotation, E2E.rotationSigInput, E2E.decodeRotation],
    ]) {
      const expected = decode(original);
      for (const zero of [false, true]) {
        const copy = original.slice(), pending = verify(copy, t, h);
        if (zero) copy.fill(0); else copy[10] ^= 1;
        const statement = await pending;
        r.check(statement && equal(input(statement), input(expected)) && equal(statement.sig, expected.sig),
          name + ' verifies the bytes at entry when the caller ' + (zero ? 'zeros' : 'changes') + ' them');
      }
    }
    r.check(!!await thrown(() => E2E.decodeRotation(bytes)), 'off bytes do not decode as rotation');
    r.check(!!await thrown(() => E2E.decodeOff(rotation)), 'rotation bytes do not decode as off');
    r.check(!await E2E.verifyRotation(bytes, t, h) && !await E2E.verifyOff(rotation, t, h), 'statement formats cannot be crossed');
    r.check(!await E2E.verifyOff(await rawOff(t, o, 'anchorbolt/rotate/v1'), t, h), 'off signed with rotation tag refused');
    r.check(!await E2E.verifyRotation(await rawRotationFields(t, rot, 'anchorbolt/e2e-off/v1'), t, h), 'rotation signed with off tag refused');
    r.check(!!await E2E.verifyRotation(rotation, t, { ...h, maxGenerationStep: 1n }), 'rotation step exactly at limit');
    r.check(!await E2E.verifyRotation(rotation, t, { ...h, maxGenerationStep: 0n }), 'rotation zero maximum step');
    r.check(!await E2E.verifyRotation(await rawRotationFields(t, { ...rot, generation: 3n }), t, { ...h, maxGenerationStep: 1n }),
      'rotation step too large');
    const seenKeys = [fromHash, await E2E.tenantKeyHash(next)];
    r.check(!await E2E.verifyRotation(rotation, t, { ...h, seenKeys }), 'rotation to seen keys refused');
    const kemOnly = { ...next, sig: t.sig }, known = { ...h, seenKeys: [fromHash, await E2E.tenantKeyHash(kemOnly)] };
    r.check(!await E2E.verifyRotation(await rawRotationFields(t, { ...rot, newSig: t.sig }), t, known), 'KEM-only rotation to seen keys refused');
    r.check(!!await E2E.verifyRotation(rotation, t, known), 'old KEM half with different signature key accepted');
    r.check(!await E2E.verifyRotation(await rawRotationFields(t, { ...rot, newKem: t.kem, newSig: t.sig }), t, h), 'rotation to current keys refused');

    const sign = (change, key = t.signing) => E2E.signOff({ ...o, ...change }, key);
    r.check(equal(E2E.decodeOff(await sign({ fromHash: new Uint8Array(32) })).fromHash, fromHash), 'signOff sets from_hash');
    for (const change of [{ generation: 0n }, { generation: -1n }, { generation: 1n << 64n }, { mode: 1 }, { mode: 255 },
      { timeMs: 0n, expiresMs: 1000n }, { timeMs: -1n }, { expiresMs: o.timeMs }, { expiresMs: o.timeMs - 1n },
      { expiresMs: o.timeMs + E2E.OFF_MAX_LIFETIME_MS + 1n }, { timeMs: max, expiresMs: max + 1n },
      { timeMs: min - 1n }, { tenantId: t.tenantId + '-other' }])
      await r.fails(sign(change), 'signOff refuses ' + Object.keys(change).join('/'));
    r.check(!!await sign({ expiresMs: o.timeMs + E2E.OFF_MAX_LIFETIME_MS }), 'signOff accepts exactly 30 days');
    const renamed = { ...t, tenantId: t.tenantId + '-other' }, renamedKey = { ...t.signing, tenantId: renamed.tenantId };
    r.check(!await E2E.verifyOff(await rawOff(t, { ...o, fromHash: await E2E.tenantKeyHash(renamed) }), t, h),
      'off refuses another public key tenant');
    await r.fails(sign({ tenantId: renamed.tenantId }, renamedKey), 'signOff refuses another signing key tenant');
    r.check(!await E2E.verifyOff(await rawOff(t, { ...o, tenantId: renamed.tenantId }), t, h),
      'off requires public and signing key tenants to agree');
    r.check(!await E2E.verifyOff(await rawOff(next, o), t, h), 'off refuses another signing key');
    const badName = '\ud800';
    await r.fails(sign({ tenantId: badName }, { ...t.signing, tenantId: badName }), 'signOff refuses an unpaired surrogate');
    r.check(!!await thrown(() => E2E.encodeOff({ ...decoded, tenantId: badName })) &&
      !!await thrown(() => E2E.offSigInput({ ...o, tenantId: badName })), 'off invalid name cannot be written');
    const s = await E2E.userKey.fromText(t.text);
    let key;
    try {
      key = await E2E.userKey.signingKey(s, t.tenantId);
      const pub = await E2E.userKey.publicKeys(s, t.tenantId);
      r.check(equal(key.sig, pub.sig), 'user signing public key matches userKey.publicKeys');
      r.check(!!await E2E.verifyRotation(await E2E.signRotation(rot, key), t, h), 'user signing key signs rotation');
      r.check(!!await E2E.verifyOff(await E2E.signOff(o, key), t, h), 'user signing key signs off');
      r.check(!!await thrown(() => E2E.sig.sign(key.sigKey, E2E.offSigInput(o))), 'user signing handle refuses even assembled bytes through sig.sign');
      r.check(!!await thrown(() => E2E.sig.sign(key.sigKey, utf8('arbitrary bytes'))), 'user signing handle refuses arbitrary bytes');
      E2E.sig.release(key.sigKey);
      for (const [name, f] of [
        ['sig.sign', () => E2E.sig.sign(key.sigKey, utf8('arbitrary bytes'))],
        ['signRotation', () => E2E.signRotation(rot, key)],
        ['signOff', () => E2E.signOff(o, key)],
      ]) r.check(!!await thrown(f), name + ' refuses a released signing handle');
      await r.fails(E2E.userKey.signingKey(s, ''), 'user signing key refuses empty tenant');
    } finally { if (key) E2E.sig.release(key.sigKey); E2E.wipe(s); }
    // Number-valued holder fields and times work too; decoded i64s stay BigInt.
    const numeric = await sign({ generation: 2, timeMs: Number(o.timeMs), expiresMs: Number(o.expiresMs) });
    r.check(!!await E2E.verifyOff(numeric, t, { generation: 1, maxGenerationStep: 1, nowMs: Number(h.nowMs) }), 'off accepts number holder fields');
    r.check(!!await E2E.verifyRotation(rotation, t, { generation: 1, maxGenerationStep: 1 }), 'rotation accepts number holder fields');
    E2E.sig.release(t.signing.sigKey);
    E2E.sig.release(next.signing.sigKey);
    return done(r);
  }

  // Browser interface contracts, run unchanged with native and noble keys.
  async function interfaceTests() {
    const r = R(), t = await tenantKeys('tenant-interface'), next = await tenantKeys(t.tenantId);
    const fromHash = await E2E.tenantKeyHash(t), nextHash = await E2E.tenantKeyHash(next);
    const rot = { tenantId: t.tenantId, generation: 2n, newKem: next.kem, newSig: next.sig, timeMs: 1n };
    const off = { tenantId: t.tenantId, generation: 2n, timeMs: 1n, expiresMs: 1000n };
    const known = { generation: 0n, nowMs: 2n }, limit = 1n << 32n;
    const badIntegers = [2 ** 53, -(2 ** 53), 1.5, NaN, Infinity, '2', null, true, undefined];
    const cases = [
      ['rotation', rot, E2E.signRotation, E2E.verifyRotation, E2E.decodeRotation, rawRotationFields],
      ['off', off, E2E.signOff, E2E.verifyOff, E2E.decodeOff, rawOff],
    ];
    r.check(E2E.MAX_GENERATION_STEP === limit && E2E.SIGN_GENERATION_LIMIT === limit, 'generation bounds are 2^32');
    r.check(Object.isFrozen(t.signing) && equal(t.signing.kem, t.kem) && equal(t.signing.sig, t.sig),
      'statement signing key is frozen and contains the full public set');
    const secret = await E2E.userKey.fromText(t.text);
    const pub = await E2E.userKey.publicKeys(secret, t.tenantId), expectedHash = await E2E.tenantKeyHash(pub);
    try {
      for (const [name, fields, sign, verify, decode, raw] of cases) {
        const good = await sign(fields, t.signing), body = good.slice(0, -2484);
        r.check(!!await verify(await sign({ ...fields, generation: limit - 1n }, t.signing), t, known),
          name + ': default holder accepts signed 2^32 - 1');
        for (const generation of [limit, limit + 1n]) {
          r.check(!!await verify(await raw(t, { ...fields, fromHash, generation }), t, known) === (generation === limit),
            name + ': default holder raw generation ' + generation);
          r.check(!!await thrown(() => sign({ ...fields, generation }, t.signing)), name + ': signer refuses generation ' + generation);
        }
        r.check(!await verify(good, t, { ...known, maxGenerationStep: 0n }), name + ': zero step accepts none');
        const spoof = { ...t.signing, kem: next.kem, sig: next.sig, tenantId: 'another-wrapper-tenant' };
        for (const tenantId of [t.tenantId, spoof.tenantId])
          r.check(equal(decode(await sign({ ...fields, fromHash: nextHash }, { ...spoof, tenantId })).fromHash, expectedHash),
            name + ': from_hash comes only from the handle, ignoring wrapper and argument (' + tenantId + ')');
        r.check(!!await thrown(() => sign({ ...fields, tenantId: spoof.tenantId }, spoof)),
          name + ': tenant must match the private public set');
        r.check(!!await thrown(() => sign(fields, t.rawSigning)), name + ': raw signing handle refused');
        const constants = await sign({ ...fields, ver: 9, sigId: 1 }, t.signing);
        r.check(equal(constants.slice(0, -2484), body) && !!await verify(constants, t, known),
          name + ': signer writes version and suite constants');
        if (name === 'off') {
          r.check(decode(good).mode === E2E.OFF_MODE_KEEP_KEY, 'off: undefined mode becomes keep-key');
          for (const mode of [1, null, false, '0'])
            r.check(!!await thrown(() => sign({ ...fields, mode }, t.signing)), 'off: invalid mode is not signed (' + String(mode) + ')');
        }

        // Change a hash buffer and input key arrays after the body has been
        // handed to signing. Returned bytes must be the very bytes signed.
        const S = SubtleCrypto.prototype, { digest } = S;
        const input = { ...fields, newKem: next.kem.slice(), newSig: next.sig.slice() };
        let hash, touched = false, stable;
        S.digest = async function (alg, bytes) {
          if (alg === 'SHA-512' && hash) {
            hash.fill(0); input.newKem.fill(0); input.newSig.fill(0); touched = true;
          }
          const out = await digest.call(this, alg, bytes);
          if (alg === 'SHA-256') hash = new Uint8Array(out);
          return out;
        };
        try { stable = await sign(input, t.signing); } finally { S.digest = digest; }
        r.check(touched && equal(stable.slice(0, -2484), body) && !!await verify(stable, t, known),
          name + ': body is assembled once before signing awaits');

        const invalidHolders = [
          { generation: -1n }, { maxGenerationStep: -1n },
          ...badIntegers.map((generation) => ({ generation })),
          ...badIntegers.filter((v) => v !== undefined).map((maxGenerationStep) => ({ maxGenerationStep })),
          ...[null, {}, 'history', new Uint8Array(32)].map((seenKeys) => ({ seenKeys })),
          ...[null, {}, new Uint8Array(31), new Uint8Array(33), Array(32).fill(0), hex.to(nextHash), b64u(nextHash)]
            .map((hash) => ({ seenKeys: [hash] })),
          { seenKeys: Array(1) },
          ...(name === 'off' ? badIntegers.map((nowMs) => ({ nowMs })) : []),
        ];
        for (const change of invalidHolders) {
          for (const [what, bytes] of [['valid', good], ['invalid', H('')], ['non-byte', null]])
            r.check(!!await thrown(() => verify(bytes, t, { ...known, ...change })),
              name + ': holder misuse ' + Object.keys(change)[0] + ' throws with ' + what + ' statement (' + String(Object.values(change)[0]) + ')');
        }
        r.check(!!await verify(good, t, { ...known, seenKeys: undefined, maxGenerationStep: undefined }),
          name + ': undefined history and step use defaults');
        const numeric = await sign({ ...fields, generation: 2, timeMs: Number.MAX_SAFE_INTEGER - 1, expiresMs: Number.MAX_SAFE_INTEGER }, t.signing);
        r.check(!!await verify(numeric, t, { generation: 0, nowMs: Number.MAX_SAFE_INTEGER - 1 }),
          name + ': safe Number signing times accepted');
        r.check(!!await verify(good, t, { generation: 0, maxGenerationStep: Number.MAX_SAFE_INTEGER, nowMs: 2 }),
          name + ': safe Number holder fields accepted');
        for (const field of ['generation', 'timeMs', ...(name === 'off' ? ['expiresMs'] : [])])
          for (const value of badIntegers)
            r.check(!!await thrown(() => sign({ ...fields, [field]: value }, t.signing)),
              name + ': signer refuses non-integer ' + field + ' (' + String(value) + ')');
        const mutable = { generation: 0n, maxGenerationStep: 2n, nowMs: 2n, seenKeys: [fromHash.slice()] };
        const pending = verify(good, t, mutable);
        mutable.generation = 100n; mutable.maxGenerationStep = 0n; mutable.nowMs = 1000n;
        mutable.seenKeys.push(nextHash);
        r.check(!!await pending, name + ': holder values are captured at entry');
      }
      for (const field of ['ver', 'sigId', 'mode'])
        r.check(!!await thrown(() => E2E.offSigInput({ ...off, fromHash, [field]: null })), 'offSigInput: null ' + field + ' is not a default');
      for (const field of ['ver', 'sigId'])
        r.check(!!await thrown(() => E2E.rotationSigInput({ ...rot, fromHash, [field]: null })), 'rotationSigInput: null ' + field + ' is not a default');
      const rotation = await E2E.signRotation(rot, t.signing);
      for (const change of ['hash', 'array']) {
        const seenKeys = [nextHash.slice()], pending = E2E.verifyRotation(rotation, t, { ...known, seenKeys });
        if (change === 'hash') seenKeys[0].fill(0); else seenKeys.length = 0;
        r.check(!await pending, 'rotation: seen ' + change + ' copied at entry');
      }
      r.check(!!await E2E.verifyRotation(rotation, t, { generation: 0n, nowMs: null }), 'rotation does not need nowMs');
      t.signing.kem.fill(0); t.signing.sig.fill(0);
      for (const [name, fields, sign, verify, decode] of cases) {
        const bytes = await sign(fields, t.signing);
        r.check(equal(decode(bytes).fromHash, expectedHash) && !!await verify(bytes, t, known),
          name + ': mutating public arrays cannot change the bound keys');
      }
      E2E.sig.release(t.signing.sigKey);
      for (const [name, fields, sign] of cases)
        r.check(!!await thrown(() => sign(fields, t.signing)), name + ': released statement handle refused');

      const m = { tenantId: t.tenantId, appId: '', kind: 'log', seq: 2n, timeMs: 1n };
      const h = { ...m, atMs: 1n, ek: rand(8) }, kid = await E2E.keyId(t), key = await E2E.importRecordKey(rand(32));
      for (const [name, build, fields] of [
        ['buildAad', (x) => E2E.buildAad(x, kid), ['seq', 'timeMs']],
        ['recordHeader', E2E.recordHeader, ['seq', 'atMs']],
      ]) {
        for (const field of fields) {
          r.check(equal(build({ ...h, [field]: Number.MAX_SAFE_INTEGER }), build({ ...h, [field]: BigInt(Number.MAX_SAFE_INTEGER) })),
            name + ': safe Number ' + field + ' encodes exactly');
          for (const value of badIntegers)
            r.check(!!await thrown(() => build({ ...h, [field]: value })), name + ': refuses non-integer ' + field + ' (' + String(value) + ')');
        }
      }
      const pt = utf8('record'), header = E2E.recordHeader(h), ct = await E2E.recordSeal(key, 'log', 2n, header, pt);
      const counterCiphertexts = new Map([[2n, ct]]);
      for (const value of badIntegers) {
        let rawCounter;
        try { rawCounter = BigInt(value); } catch {}
        if (rawCounter !== undefined && rawCounter >= 0n && !counterCiphertexts.has(rawCounter))
          counterCiphertexts.set(rawCounter, await E2E.recordSeal(key, 'log', rawCounter, header, pt));
        const matchingCt = counterCiphertexts.get(rawCounter) || ct;
        for (const [name, f] of [
          ['recordSeal', () => E2E.recordSeal(key, 'log', value, header, pt)],
          ['recordOpen', () => E2E.recordOpen(key, 'log', value, header, matchingCt)],
          ['RecordOpener.open', () => new E2E.RecordOpener(key, 'log').open(value, header, matchingCt)],
        ]) r.check(!!await thrown(f), name + ': refuses non-integer counter (' + String(value) + ')');
        r.check(await E2E.openEpochRecord(key, { ...h, seq: value }, ct) === null, 'openEpochRecord: invalid integer stays null');
      }
      const safe = Number.MAX_SAFE_INTEGER, safeCt = await E2E.recordSeal(key, 'log', safe, header, pt);
      r.check(equal(await E2E.recordOpen(key, 'log', safe, header, safeCt), pt) &&
        equal(await new E2E.RecordOpener(key, 'log').open(safe, header, safeCt), pt), 'record counters accept safe Number');

      // Empty tenant bytes made independently, including a valid HPKE envelope,
      // so rejection cannot come from an unrelated bad key or ciphertext.
      const empty = { ...t, tenantId: '' }, emptyMeta = { ...m, tenantId: '', kind: 'key' };
      const emptyHash = await E2E.sha256(E2E.concat(utf8('anchorbolt/tenant-key/v1'), str(H('')), keys(t.kem, t.sig)));
      const emptyKid = emptyHash.slice(0, 16);
      const aad = E2E.concat(be(2, 1), str(H('')), str(H('')), be(10, 1), be(2, 8), be(1, 8), str(emptyKid));
      const setup = await E2E.setupBaseS(t.kem, E2E.infoFor('key'));
      let envelope;
      try { envelope = E2E.encodeEnvelope({ keyId: emptyKid, enc: setup.enc, ct: await setup.ctx.seal(aad, h.ek) }); }
      finally { setup.ctx.wipe(); }
      const validEnvelope = await E2E.sealEnvelope(t, { ...m, kind: 'key' }, h.ek);
      for (const field of ['seq', 'timeMs']) {
        const invalidMeta = { ...m, kind: 'key', [field]: String(m[field]) };
        r.check(await E2E.openEnvelope(t, invalidMeta, validEnvelope.envelope) === null, 'openEnvelope: invalid integer stays null');
        r.check(await E2E.openKeyRecord(t, invalidMeta, validEnvelope.envelope, h.ek) === null, 'openKeyRecord: invalid integer stays null');
      }
      const emptyOff = await rawOff(t, { ...off, tenantId: '', fromHash: emptyHash });
      const emptyRotation = await rawRotationFields(t, { ...rot, tenantId: '', fromHash: emptyHash });
      const written = [
        ['buildAad', () => E2E.buildAad(emptyMeta, kid)], ['recordHeader', () => E2E.recordHeader({ ...h, tenantId: '' })],
        ...['tenantKeyHash', 'keyId', 'pairingCode'].map((name) => [name, () => E2E[name](empty)]),
        ['signRotation', () => E2E.signRotation({ ...rot, tenantId: '' }, next.signing)],
        ['signOff', () => E2E.signOff({ ...off, tenantId: '' }, next.signing)],
        ['rotationSigInput', () => E2E.rotationSigInput({ ...rot, tenantId: '', fromHash })],
        ['offSigInput', () => E2E.offSigInput({ ...off, tenantId: '', fromHash })],
        ['encodeOff', () => E2E.encodeOff({ ...off, tenantId: '', fromHash, sig: new Uint8Array(2484) })],
        ['decodeRotation', () => E2E.decodeRotation(emptyRotation)], ['decodeOff', () => E2E.decodeOff(emptyOff)],
        ['sealEnvelope', () => E2E.sealEnvelope(empty, emptyMeta, h.ek)],
        ...['seeds', 'publicKeys', 'decryptionKey', 'signingKey'].map((name) => [name, () => E2E.userKey[name](secret, '')]),
      ];
      for (const [name, f] of written) r.check(!!await thrown(f), 'empty tenant: ' + name + ' throws');
      r.check(await E2E.decodeKeys('', E2E.encodeKeys(t)) === null, 'empty tenant: decodeKeys returns null');
      r.check(await E2E.openEnvelope(empty, emptyMeta, envelope) === null, 'empty tenant: openEnvelope returns null');
      r.check(await E2E.openKeyRecord(empty, emptyMeta, envelope, h.ek) === null, 'empty tenant: openKeyRecord returns null');
      const emptyHeader = E2E.concat(be(2, 1), str(H('')), str(H('')), be(1, 1), be(3, 8), be(1, 8), h.ek);
      const emptyCt = await E2E.recordSeal(key, 'log', 3n, emptyHeader, pt);
      r.check(await E2E.openEpochRecord(key, { ...h, tenantId: '', seq: 3n }, emptyCt) === null, 'empty tenant: openEpochRecord returns null');
      for (const [name, bytes, verify] of [['rotation', emptyRotation, E2E.verifyRotation], ['off', emptyOff, E2E.verifyOff]])
        r.check(await verify(bytes, empty, known) === null, 'empty tenant: ' + name + ' verifier returns null');
      r.check(!!E2E.buildAad(m, kid) && !!E2E.recordHeader(h), 'empty app id remains valid');
    } finally {
      E2E.wipe(secret);
      for (const tenant of [t, next]) { E2E.sig.release(tenant.signing.sigKey); E2E.sig.release(tenant.rawSigning.sigKey); }
    }
    return done(r);
  }

  // Overlapping calls (Promise.all) and failures: a counter is used once.
  async function counterTests() {
    const r = R();
    const N = 40, zero = new Uint8Array(32), key = await E2E.importRecordKey(rand(32));
    const distinct = (list) => new Set(list.map((b) => hex.to(b))).size;
    const settled = async (list) => (await Promise.allSettled(list)).map((x) => x.status === 'fulfilled');
    {
      const s = new E2E.RecordSealer(key, 'log'), H0 = utf8('h');
      const out = await Promise.all(Array.from({ length: N }, () => s.seal(H0, zero)));
      let right = 0;
      for (const { counter, ct } of out) { try { await E2E.recordOpen(key, 'log', counter, H0, ct); right++; } catch {} }
      r.check(distinct(out.map((o) => o.ct)) === N && new Set(out.map((o) => o.counter)).size === N && right === N, 'records sealed at once: one counter each');
      await r.fails(s.seal(new Uint8Array(65536), zero), 'a record header over 65535 bytes is refused');
      r.check((await s.seal(H0, zero)).counter === BigInt(N + 1), 'the counter of a failed record is not used again');
      // A failure inside WebCrypto, with another call on its way.
      const S = SubtleCrypto.prototype, { encrypt } = S;
      let first = true;
      S.encrypt = function (...a) { if (first) { first = false; return Promise.reject(new Error('no')); } return encrypt.apply(this, a); };
      let two;
      try { two = await Promise.allSettled([s.seal(H0, zero), s.seal(H0, zero)]); } finally { S.encrypt = encrypt; }
      r.check(two[0].status === 'rejected' && two[1].value.counter === BigInt(N + 3) && (await s.seal(H0, zero)).counter === BigInt(N + 4), 'nor is one that WebCrypto failed on');
      // The end of the counters. A record at 2^64-1, made without the check.
      const MAX = (1n << 64n) - 1n, end = new E2E.RecordSealer(key, 'log');
      end.next = MAX - 1n;
      const last = await end.seal(H0, zero);
      r.check(last.counter === MAX - 1n && !!await E2E.recordOpen(key, 'log', MAX - 1n, H0, last.ct), 'counter 2^64-2 is sealed and opens');
      await r.fails(end.seal(H0, zero), 'a record sealer stops after counter 2^64-2');
      await r.fails(E2E.recordSeal(key, 'log', MAX, H0, zero), 'a record with counter 2^64-1 is not sealed');
      const aad = E2E.concat(Uint8Array.of(E2E.RECORD_AAD_VERSION, E2E.KIND.log), H('ffffffffffffffff'), Uint8Array.of(0, H0.length), H0);
      const atMax = new Uint8Array(await crypto.subtle.encrypt({ name: 'AES-GCM', iv: H('00000000ffffffffffffffff'), additionalData: aad, tagLength: 128 }, key, zero));
      await r.fails(E2E.recordOpen(key, 'log', MAX, H0, atMax), '... nor opened');
    }
    {
      const cts = [];
      for (let i = 0; i < 6; i++) cts.push(await E2E.recordSeal(key, 'log', BigInt(i), H(''), zero));
      const open = (o, i, ct = cts[i]) => o.open(BigInt(i), H(''), ct);
      let o = new E2E.RecordOpener(key, 'log');
      r.check((await settled([open(o, 1), open(o, 1), open(o, 1)])).filter(Boolean).length === 1, 'one record opened three times at once is accepted once');
      o = new E2E.RecordOpener(key, 'log');
      r.check((await settled(cts.map((_, i) => open(o, i)))).every(Boolean), 'records opened at once in order are all accepted');
      await r.fails(open(o, 5), '... and none of them again');
      // The same when WebCrypto finishes the first one last.
      const S = SubtleCrypto.prototype, { decrypt } = S;
      let first = true, slow;
      S.decrypt = async function (...a) { if (first) { first = false; await new Promise((f) => setTimeout(f, 50)); } return decrypt.apply(this, a); };
      o = new E2E.RecordOpener(key, 'log');
      try { slow = await settled(cts.map((_, i) => open(o, i))); } finally { S.decrypt = decrypt; }
      r.check(slow.every(Boolean), '... whichever decrypts first');
      o = new E2E.RecordOpener(key, 'log');
      const back = await settled([open(o, 4), open(o, 2)]);
      r.check(back[0] && !back[1], 'an older record opened at the same time is refused');
      await r.fails(open(o, 3), '... and the opener does not go back');
      o = new E2E.RecordOpener(key, 'log');
      const mixed = await settled([open(o, 5, cts[1]), open(o, 1)]);
      r.check(!mixed[0] && mixed[1] && !!await open(o, 2), 'a record that fails changes nothing');
    }
    {
      const { publicKey, seed } = await E2E.kem.generateRaw();
      const { enc, ctx } = await E2E.setupBaseS(publicKey, utf8('i'));
      const cts = await Promise.all(Array.from({ length: N }, () => ctx.seal(H(''), zero)));
      r.check(distinct(cts) === N, 'HPKE seal, overlapping: one nonce each');
      const rc = await E2E.setupBaseR(enc, await E2E.kem.importSeed(seed, publicKey), utf8('i'));
      r.check((await settled(cts.map((ct) => rc.open(H(''), ct)))).every(Boolean), 'HPKE open, overlapping: in order');
      const rc2 = await E2E.setupBaseR(enc, await E2E.kem.importSeed(seed, publicKey), utf8('i'));
      const bad = cts[0].slice(); bad[0] ^= 1;
      const got = await settled([rc2.open(H(''), bad), rc2.open(H(''), cts[0]), rc2.open(H(''), cts[1])]);
      r.check(!got[0] && got[1] && got[2], 'HPKE open: a failed call does not use its number up');
      // an export longer than one HKDF block, wiped between two blocks
      const rc4 = await E2E.setupBaseR(enc, await E2E.kem.importSeed(seed, publicKey), utf8('i'));
      const whole = await rc2.export(utf8('x'), 64);
      const half = rc4.export(utf8('x'), 64);
      await null; await null;
      rc4.wipe();
      r.check(hex.to(await half) === hex.to(whole), 'HPKE export on its way when the context is wiped: still the right bytes');
      const rc3 = await E2E.setupBaseR(enc, await E2E.kem.importSeed(seed, publicKey), utf8('i'));
      const pending = rc3.open(H(''), cts[0]);
      rc3.wipe();
      ctx.wipe();
      r.check(/wiped/.test(await thrown(() => pending)) && /wiped/.test(await thrown(() => ctx.seal(H(''), zero))) &&
        /wiped/.test(await thrown(() => ctx.export(utf8('x'), 32))), 'a wiped HPKE context seals, opens and exports nothing, also an open on its way');
    }
    return done(r);
  }

  async function userKeyTests() {
    const r = R(), { hkdf, userKey, wipe } = E2E;
    const owned = [];
    const keep = (b) => { owned.push(b); return b; };
    const keepSeeds = (s) => { owned.push(...Object.values(s)); return s; };
    try {
      // RFC 5869 Appendix A, SHA-256 test cases 1, 2 and 3.
      const range = (start, n) => Uint8Array.from({ length: n }, (_, i) => start + i);
      const vectors = [
        [new Uint8Array(22).fill(0x0b), range(0, 13), range(0xf0, 10),
          '077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5',
          '3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865'],
        [range(0, 80), range(0x60, 80), range(0xb0, 80),
          '06a6b88c5853361a06104c9ceb35b45cef760014904671014a193f40c15fc244',
          'b11e398dc80327a1c8e7f78c596a49344f012eda2d4efad8a050cc4c19afa97c59045a99cac7827271cb41c65e590e09' +
          'da3275600c2f09b8367793a9aca3db71cc30c58179ec3e87c14c01d5c1f3434f1d87'],
        [new Uint8Array(22).fill(0x0b), H(''), H(''),
          '19ef24a32c717b167f33a91d6f648bdf96596776afdb6377ac434c1c293ccb04',
          '8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d9d201395faa4b61a96c8'],
      ];
      let i = 0;
      for (const [ikm, salt, info, expectedPrk, expectedOkm] of vectors) {
        keep(ikm);
        const tag = 'RFC 5869 #' + (++i), prk = keep(await hkdf.extract(salt, ikm));
        const want = keep(H(expectedOkm));
        r.check(equal(prk, keep(H(expectedPrk))), tag + ' Extract');
        r.check(equal(keep(await hkdf.expand(prk, info, want.length)), want), tag + ' Expand');
        r.check(equal(keep(await hkdf.derive(ikm, salt, info, want.length)), want), tag + ' Extract then Expand');
      }
      const prk = keep(new Uint8Array(32).fill(0x42)), empty = H('');
      for (const L of [0, 8161]) {
        r.check(!!await thrown(() => hkdf.expand(prk, empty, L)), 'HKDF Expand throws for L = ' + L);
        r.check(!!await thrown(() => hkdf.derive(prk, empty, empty, L)), 'HKDF throws for L = ' + L);
      }
      r.check(!!await thrown(() => hkdf.expand(prk.subarray(0, 31), empty, 32)), 'HKDF Expand throws for a 31-byte PRK');
      r.check(keep(await hkdf.expand(prk, empty, 8160)).length === 8160, 'HKDF Expand accepts maximum L');
      r.check(keep(await hkdf.derive(prk, empty, empty, 8160)).length === 8160, 'HKDF accepts maximum L');
      r.check(equal(keep(await hkdf.extract(empty, prk)), keep(await hkdf.extract(new Uint8Array(32), prk))),
        'HKDF Extract empty salt equals 32 zero bytes');
      r.check(equal(keep(await hkdf.derive(prk, empty, empty, 32)), keep(await hkdf.derive(prk, new Uint8Array(32), empty, 32))),
        'HKDF empty salt equals 32 zero bytes');
      const longPrk = keep(new Uint8Array(65536).fill(0x42));
      r.check(equal(keep(await hkdf.expand(longPrk, empty, 32)),
        keep(await hkdf.expand(keep(await E2E.sha256(longPrk)), empty, 32))), 'HKDF accepts and normalizes a long PRK');

      const s = keep(range(0, 32)), tenantId = 'tenant-a';
      const seeds = keepSeeds(await userKey.seeds(s, tenantId));
      const pub = await userKey.publicKeys(s, tenantId), sec = await userKey.decryptionKey(s, tenantId);
      const encoded = E2E.encodeKeys(pub);
      r.check(encoded.length === 2564 && equal(encoded, keys(pub.kem, pub.sig)), 'keys: suite and public-key bytes in order');
      const back = await E2E.decodeKeys(tenantId, encoded);
      r.check(back && back.tenantId === tenantId && equal(back.kem, pub.kem) && equal(back.sig, pub.sig), 'keys: round trip');
      const badKeys = [
        ['one byte short', encoded.slice(0, -1)], ['one byte long', E2E.concat(encoded, Uint8Array.of(0))],
      ];
      const changed = (what, f) => { const b = encoded.slice(); f(b); badKeys.push([what, b]); };
      changed('another kem_id', (b) => { b[0] ^= 1; });
      changed('another sig_id', (b) => { b[2 + 1216 + 1] ^= 1; });
      changed('ML-KEM coefficient 3329', (b) => { b[2] = 1; b[3] = (b[3] & 0xf0) | 0x0d; });
      for (const h of LOW_ORDER) for (const top of [false, true]) {
        const point = H(h); if (top) point[31] ^= 0x80;
        changed('a low-order X25519 half', (b) => b.set(point, 2 + 1184));
      }
      for (const h of REFUSED_POINTS) changed('an invalid Ed25519 half', (b) => b.set(H(h), b.length - 32));
      for (const [what, bad] of badKeys) r.check(await E2E.decodeKeys(tenantId, bad) === null, 'keys returns null for ' + what);
      for (const [what, id] of [['an empty tenant id', ''], ['an unpaired surrogate', '\ud800'], ['an oversized name', 'a'.repeat(65536)]]) {
        r.check(await E2E.decodeKeys(id, encoded) === null, 'keys returns null for ' + what);
        for (const name of ['seeds', 'publicKeys', 'decryptionKey'])
          r.check(!!await thrown(() => userKey[name](s, id)), 'user key ' + name + ' throws for ' + what);
      }
      // A browser limitation must not look like a malformed key list.
      const S = SubtleCrypto.prototype, importKey = S.importKey;
      try {
        S.importKey = async () => { throw new DOMException('unavailable', 'NotSupportedError'); };
        r.check(!!await thrown(() => E2E.decodeKeys(tenantId, encoded)), 'keys throws when WebCrypto cannot check');
      } finally { S.importKey = importKey; }

      for (const id of [tenantId, 'a', 'ab', '記録']) {
        const b = utf8(id), salt = E2E.concat(utf8(userKey.TAG), be(b.length, 2), b);
        const got = keepSeeds(await userKey.seeds(s, id));
        for (const [name, info] of [['kem', 'kem'], ['mldsa', 'mldsa'], ['ed', 'ed25519']])
          r.check(equal(got[name], keep(await hkdf.derive(s, salt, utf8(info), 32))), 'user key hand-built ' + info + ' salt: ' + id);
      }
      const otherSeeds = keepSeeds(await userKey.seeds(s, 'tenant-b')), otherPub = await userKey.publicKeys(s, 'tenant-b');
      const a = keepSeeds(await userKey.seeds(s, 'a')), ab = keepSeeds(await userKey.seeds(s, 'ab'));
      for (const name of ['kem', 'mldsa', 'ed']) {
        r.check(!equal(seeds[name], otherSeeds[name]), 'tenant id separates ' + name + ' seeds');
        r.check(!equal(a[name], ab[name]), 'length-prefixed names separate ' + name + ' seeds');
      }
      r.check(!equal(pub.kem, otherPub.kem) && !equal(pub.sig, otherPub.sig), 'tenant id separates public keys');
      r.check(!equal(seeds.kem, seeds.mldsa) && !equal(seeds.kem, seeds.ed) && !equal(seeds.mldsa, seeds.ed),
        'user key seed purposes are separated');
      r.check(sec.tenantId === tenantId && equal(sec.kem, pub.kem) && equal(sec.sig, pub.sig), 'decryption key has the same public keys');
      const { enc, ss } = await E2E.kem.encap(sec.kem);
      keep(ss);
      r.check(equal(keep(await E2E.kem.decap(sec.kemKey, enc)), ss), 'user key decryption key decapsulates for its public key');
      const another = keep(s.slice()); another[0] ^= 1;
      const anotherPub = await userKey.publicKeys(another, tenantId);
      r.check(!equal(pub.kem, anotherPub.kem) && !equal(pub.sig, anotherPub.sig), 'different user keys separate public keys');
      keepSeeds(await userKey.seeds(s, 'a'.repeat(65535)));
      r.check(true, 'user key accepts maximum name length');
      const fresh = keep(userKey.generate()), fresh2 = keep(userKey.generate());
      r.check(fresh.length === 32 && fresh2.length === 32 && !equal(fresh, fresh2), 'user key generator makes fresh secrets');
      // Older engines use noble and Ed25519 JWK export to recover public keys.
      const getPublicKey = S.getPublicKey;
      try {
        S.getPublicKey = undefined;
        const fallback = await userKey.publicKeys(s, tenantId);
        r.check(equal(pub.kem, fallback.kem) && equal(pub.sig, fallback.sig), 'user key public keys agree without getPublicKey');
      } finally {
        if (getPublicKey) S.getPublicKey = getPublicKey; else delete S.getPublicKey;
      }

      const text = await userKey.toText(s), compact = text.slice(5).replace(/-/g, '');
      const s1 = keep(s.slice());
      const pendingText = userKey.toText(s1), pendingSeeds = userKey.seeds(s1, 'tenant-a').then(keepSeeds);
      wipe(s1);
      const [copiedText, copiedSeeds] = await Promise.all([pendingText, pendingSeeds]);
      r.check(copiedText === text, 'user key text survives caller wiping the input before await');
      for (const name of ['kem', 'mldsa', 'ed'])
        r.check(equal(copiedSeeds[name], seeds[name]), 'user key ' + name + ' seed survives caller wiping the input before await');
      r.check(text.length === 77 && text.startsWith('abk1-'), 'user key text length and prefix');
      r.check(/^abk1-(?:[A-Z2-7]{4}-){14}[A-Z2-7]{2}$/.test(text), 'user key text groups of four and final two');
      const decoded = keep(await userKey.fromText(text));
      r.check(decoded && equal(decoded, s), 'user key text round trip');
      const checkInput = keep(E2E.concat(utf8(userKey.CHECK_TAG), s)), check = keep(await E2E.sha256(checkInput));
      r.check(compact === E2E.base32(keep(E2E.concat(s, check.subarray(0, 4)))), 'user key text has first four SHA-256 check bytes');
      for (const [what, variant] of [
        ['lower case', text.toLowerCase()], ['upper case', text.toUpperCase()], ['no dashes', text.replace(/-/g, '')],
        ['spaces', text.replace(/-/g, ' ')], ['extra dashes', '--' + text.split('').join('-') + '---'],
      ]) {
        const got = keep(await userKey.fromText(variant));
        r.check(got && equal(got, s), 'user key text accepts ' + what);
      }
      const flip = (c) => c === 'A' ? 'B' : 'A', alphabet = 'ABCDEFGHIJKLMNOPQRSTUVWXYZ234567';
      for (const [what, variant] of [
        ['changed check character', text.slice(0, -2) + flip(text.at(-2)) + text.at(-1)],
        ['changed secret character', text.slice(0, 5) + flip(text[5]) + text.slice(6)],
        ['abk2 prefix', 'abk2-' + text.slice(5)], ['no prefix', text.slice(5)],
        ['too short', text.slice(0, -1)], ['too long', text + 'A'],
        ...['0', '1', '8'].map((c) => ['outside alphabet ' + c, text.slice(0, 5) + c + text.slice(6)]),
        ['non-zero padding bits', text.slice(0, -1) + alphabet[alphabet.indexOf(text.at(-1)) | 1]], ['empty string', ''],
        ['tab', text + '\t'], ['non-ASCII case folding', text.replace('k', '\u212a')],
      ]) r.check(await userKey.fromText(variant) === null, 'user key text refuses ' + what);
      const ones = keep(new Uint8Array(32).fill(255)), allOnes = await userKey.toText(ones);
      for (const c of ['0', '1', '8'])
        r.check(await userKey.fromText(allOnes.slice(0, 5) + c + allOnes.slice(6)) === null, 'user key all-one text refuses ' + c);
    } finally { wipe(...owned); }
    return done(r);
  }

  // Runs on its own page, where run.mjs has put a Uint8Array that records
  // every array e2e.js makes (LEAK.all). After each operation, also one that
  // fails half way, none may still hold a raw secret that was given to or came
  // from WebCrypto. Arrays inside noble and WebCrypto are not seen here.
  async function leakTests() {
    const r = R();
    const S = SubtleCrypto.prototype, orig = {};
    const names = ['importKey', 'deriveBits', 'encrypt', 'decrypt', 'sign', 'verify', 'digest', 'exportKey', 'generateKey', 'getPublicKey', 'encapsulateBits', 'decapsulateBits'];
    let secrets = [], calls = 0, failAt = -1;
    let hmacKeys = new WeakSet(), randoms = [], digested = new Set(), jsKeys = [];
    const add = (what, b) => {
      const h = hex.to(b.length === 48 && what === 'pkcs8' ? b.slice(16) : b);
      if (b.length >= 16 && !/^0*$/.test(h)) secrets.push([what, h]);
    };
    const bytes = (b) => (b instanceof ArrayBuffer ? new LEAK.Plain(b) : new LEAK.Plain(b.buffer, b.byteOffset, b.length)).slice();
    for (const n of names) {
      orig[n] = S[n];
      if (!orig[n]) continue;
      S[n] = async function (...a) {
        if (n === 'digest') digested.add(hex.to(bytes(a[1])));
        if (calls++ === failAt) throw new Error('injected');
        if (n === 'importKey' && (a[0] === 'pkcs8' || a[0] === 'raw-seed' || (a[0] === 'raw' && /AES|HMAC/.test(a[2].name || a[2])))) add(a[0] === 'raw' ? a[2].name || a[2] : a[0], bytes(a[1]));
        const out = await orig[n].apply(this, a);
        // An HMAC gives a secret under a secret key or over a user key,
        // including with the empty HKDF salt. HPKE's public labels do not.
        if (n === 'importKey' && a[0] === 'raw' && /HMAC/.test(a[2].name) &&
          (bytes(a[1]).some((x) => x) || secrets.some(([what]) => what === 'user key'))) hmacKeys.add(out);
        if (n === 'sign' && hmacKeys.has(a[1])) add('HMAC output', bytes(out));
        if (n === 'decrypt') add('plaintext', bytes(out));
        // times the base point is the public key, not a secret
        const base = n === 'deriveBits' && /^090*$/.test(hex.to(bytes(await orig.exportKey.call(this, 'raw', a[0].public))));
        if (n === 'decapsulateBits' || (n === 'deriveBits' && !base)) add(n, bytes(out));
        if (n === 'encapsulateBits') add(n, bytes(out.sharedKey));
        if (n === 'exportKey' && (a[0] === 'pkcs8' || a[0] === 'raw-seed')) add(a[0], bytes(out));
        return out;
      };
    }
    // Seeds from the random generator, and the expanded keys noble-pqc.js
    // returns (kept as they are, to see whether they are zeros afterwards).
    const { getRandomValues } = Crypto.prototype, lib = globalThis.E2E_PQC;
    Crypto.prototype.getRandomValues = function (b) { const x = getRandomValues.call(this, b); randoms.push(bytes(x)); return x; };
    const watched = (o) => ({ ...o, keygen: (...a) => { const kp = o.keygen(...a); jsKeys.push(kp.secretKey); return kp; } });
    globalThis.E2E_PQC = { ...lib, ml_kem768: watched(lib.ml_kem768), ml_dsa44: watched(lib.ml_dsa44) };
    const run = async (f, at) => {
      LEAK.all.length = 0; secrets = []; calls = 0; failAt = at;
      hmacKeys = new WeakSet(); randoms = []; digested = new Set(); jsKeys = [];
      let ok = true;
      try { await f(); } catch { ok = false; }
      failAt = -1;
      const held = new Set();
      // A random number that was signed (to check a key pair) is no secret.
      for (const b of randoms) if (!digested.has(hex.to(b))) add('random', b);
      const texts = LEAK.all.filter((b) => b.length >= 16 && b.length < 6000).map((b) => hex.to(b));
      for (const [what, h] of secrets) if (texts.some((x) => x.includes(h))) held.add(what);
      return { ok, seen: secrets.length, held: [...held], jsKeys: jsKeys.filter((b) => b.some((x) => x)).length };
    };
    try {
      const k = await E2E.kem.generateRaw(), g = await E2E.sig.generateRaw();
      const t = { tenantId: 't', kem: k.publicKey, sig: g.publicKey,
        kemKey: await E2E.kem.importSeed(k.seed, k.publicKey) };
      const m = { tenantId: 't', appId: 'a', kind: 'heartbeat', seq: 1n, timeMs: 1n };
      const text = utf8('a plaintext of more than 16 bytes');
      const aad = E2E.buildAad(m, await E2E.keyId(t)), info = E2E.infoFor(m.kind);
      const sender = await E2E.setupBaseS(t.kem, info);
      const ct = await sender.ctx.seal(aad, text);
      sender.ctx.wipe();
      const { enc } = await E2E.kem.encap(t.kem);
      const envelope = (await E2E.sealEnvelope(t, m, text)).envelope;
      const km = { ...m, kind: 'key' }, ek = H('0011223344556677');
      const keyEnvelope = (await E2E.sealEnvelope(t, km, ek)).envelope;
      // A null open is a failed operation too, including injected failures.
      const opened = (x) => { if (!x) throw new Error('open failed'); return x; };
      // What the caller gets back holds the secret when it succeeds; then only
      // the failures count.
      const { ctx } = await E2E.setupBaseS(t.kem, utf8('i'));
      // The caller owns this fixed secret; run() watches only later copies.
      const s = H('000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f');
      const userText = await E2E.userKey.toText(s);
      const offSigning = await E2E.userKey.signingKey(s, 't');
      const userOperation = (f) => () => { add('user key', s); return f(); };
      const withoutGetPublicKey = async (f) => {
        const getPublicKey = S.getPublicKey;
        try { S.getPublicKey = undefined; return await f(); } finally {
          if (getPublicKey) S.getPublicKey = getPublicKey; else delete S.getPublicKey;
        }
      };
      for (const [name, returnsSecret, f] of [
        ['HPKE setup + seal + export', false, async () => {
          const { ctx } = await E2E.setupBaseS(t.kem, info);
          try { await ctx.seal(aad, text); await recordKeyFrom(ctx, E2E.EXPORT.chunk); } finally { ctx.wipe(); }
        }],
        ['HPKE setup + open + export', false, async () => {
          const ctx = await E2E.setupBaseR(sender.enc, t.kemKey, info);
          let pt;
          try { pt = await ctx.open(aad, ct); await recordKeyFrom(ctx, E2E.EXPORT.chunk); } finally { E2E.wipe(pt); ctx.wipe(); }
        }],
        ['sealEnvelope', false, () => E2E.sealEnvelope(t, m, text)],
        ['sealEnvelope + export', true, () => E2E.sealEnvelope(t, m, text, { exportLabel: 'chunk-key' })],
        ['openEnvelope', false, async () => {
          const x = opened(await E2E.openEnvelope(t, m, envelope));
          E2E.wipe(x.pt);
        }],
        ['openEnvelope + export', true, async () => {
          const x = opened(await E2E.openEnvelope(t, m, envelope, { exportLabel: 'chunk-key' }));
          E2E.wipe(x.pt);
          return x.exported;
        }],
        ['openKeyRecord', false, async () => opened(await E2E.openKeyRecord(t, km, keyEnvelope, ek))],
        ['openKeyRecord wrong ek', false, async () => {
          if (await E2E.openKeyRecord(t, km, keyEnvelope, H('8899aabbccddeeff'))) throw new Error('wrong ek opened');
        }],
        // Two rounds of HKDF: the first block goes into the second.
        ['a 64-byte export', false, async () => E2E.wipe(await ctx.export(utf8('x'), 64))],
        ['kem.generateRaw', false, async () => {
          const k = await E2E.kem.generateRaw();
          E2E.wipe(k.seed);
        }],
        ['sig.generateRaw', false, async () => {
          const g = await E2E.sig.generateRaw();
          E2E.wipe(g.mldsaSeed, g.edSeed);
        }],
        ['kem.importSeed', false, (b) => E2E.kem.importSeed(b[0], t.kem)],
        ['sig.importSeeds', false, (b) => E2E.sig.importSeeds(b[0], b[1], g.publicKey)],
        ['kem.encap', true, () => E2E.kem.encap(t.kem)],
        ['kem.decap', true, () => E2E.kem.decap(t.kemKey, enc)],
        ['userKey.seeds', true, userOperation(() => E2E.userKey.seeds(s, 't'))],
        ['userKey.publicKeys', false, userOperation(() => E2E.userKey.publicKeys(s, 't'))],
        ['userKey.signingKey', false, userOperation(async () => E2E.sig.release((await E2E.userKey.signingKey(s, 't')).sigKey))],
        ['signOff', false, () => E2E.signOff({ tenantId: 't', generation: 2n, timeMs: 1n, expiresMs: 1000n }, offSigning)],
        ['userKey.decryptionKey', false, userOperation(() => E2E.userKey.decryptionKey(s, 't'))],
        ['userKey.publicKeys without getPublicKey', false,
          userOperation(() => withoutGetPublicKey(() => E2E.userKey.publicKeys(s, 't')))],
        ['userKey.decryptionKey without getPublicKey', false,
          userOperation(() => withoutGetPublicKey(() => E2E.userKey.decryptionKey(s, 't')))],
        ['userKey.signingKey without getPublicKey', false,
          userOperation(() => withoutGetPublicKey(async () => E2E.sig.release((await E2E.userKey.signingKey(s, 't')).sigKey)))],
        ['userKey.toText', false, userOperation(() => E2E.userKey.toText(s))],
        ['userKey.fromText', false, userOperation(async () => E2E.wipe(await E2E.userKey.fromText(userText)))],
        ['userKey.fromText wrong check', false,
          userOperation(() => E2E.userKey.fromText(userText.slice(0, -2) + (userText.at(-2) === 'A' ? 'B' : 'A') + userText.at(-1)))],
        ['userKey.fromText bad padding', false,
          userOperation(() => E2E.userKey.fromText(userText.slice(0, -1) + 'B'))],
        ['userKey.fromText bad alphabet', false,
          userOperation(() => E2E.userKey.fromText(userText.slice(0, -1) + '0'))],
        ['hkdf.derive', false, userOperation(async () => E2E.wipe(await E2E.hkdf.derive(s, utf8('salt'), utf8('info'), 64)))],
        ['hkdf.derive empty salt', false, userOperation(async () => E2E.wipe(await E2E.hkdf.derive(s, H(''), utf8('info'), 64)))],
      ]) {
        // The caller's own copies of the seeds, made before run() counts.
        const own = name === 'kem.importSeed' || name === 'sig.importSeeds';
        const clean = async (at) => {
          if (!own) return run(f, at);
          const copies = (name === 'kem.importSeed' ? [k.seed] : [g.mldsaSeed, g.edSeed]).map((b) => b.slice());
          try { return await run(() => f(copies), at); } finally { E2E.wipe(...copies); }
        };
        const whole = await clean(-1), total = calls;
        // Native signOff uses its opaque key without making secret byte arrays.
        r.check(whole.ok && (whole.seen > 0 || name === 'signOff'), `${name} works (${whole.seen} secrets seen)`);
        if (!returnsSecret) r.check(whole.held.length === 0, `${name} wipes its arrays: left ${whole.held}`);
        // An imported key keeps its expanded form; signing handles are released.
        if (!own && !name.startsWith('userKey.decryptionKey')) r.check(whole.jsKeys === 0, `${name} wipes the expanded keys`);
        const left = [];
        for (let at = 0; at < total; at++) {
          const x = await clean(at);
          if (!x.ok && x.jsKeys) x.held.push('expanded key');
          if ((!x.ok || !returnsSecret) && x.held.length) left.push(`call ${at}: ${x.held}`);
        }
        r.check(left.length === 0, `${name} wipes its arrays when WebCrypto fails: left ${left.join('; ')}`);
        r.notes.push(`${name}: ${total} WebCrypto calls, each made to fail once`);
      }
      E2E.sig.release(offSigning.sigKey);
      E2E.wipe(s, k.seed, g.mldsaSeed, g.edSeed);
      ctx.wipe();
    } finally {
      for (const n of names) if (orig[n]) S[n] = orig[n];
      Crypto.prototype.getRandomValues = getRandomValues;
      globalThis.E2E_PQC = lib;
    }
    return done(r);
  }

  // --- the browser's tenant ---

  const state = {};

  async function makeTenant() {
    const t = state.tenant = await tenantKeys('tenant-js-' + await mode());
    return {
      tenantId: t.tenantId, kem: b64u(t.kem), sig: b64u(t.sig),
      keyId: b64u(await E2E.keyId(t)), pairingCode: await E2E.pairingCode(t), userKey: t.text,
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
    const k = await E2E.kem.generateRaw(), g = await E2E.sig.generateRaw();
    let kemKey, sigKey;
    try {
      seen.length = 0;
      kemKey = await E2E.kem.importSeed(k.seed, k.publicKey);
      sigKey = await E2E.sig.importSeeds(g.mldsaSeed, g.edSeed, g.publicKey);
    } finally { S.importKey = orig; }
    r.check(seen.length === (await mode() === 'native' ? 3 : 2) && seen.every(([, x]) => x === false),
      'private keys are imported non-extractable: ' + JSON.stringify(seen));
    r.check(JSON.stringify(Object.keys(kemKey)) === '["type"]' && JSON.stringify(Object.keys(sigKey)) === '["type"]',
      'key handles show nothing');
    await r.fails(E2E.sig.sign(kemKey, utf8('x')), 'a KEM handle does not sign');
    const { enc } = await E2E.kem.encap(k.publicKey);
    await r.fails(E2E.kem.decap(sigKey, enc), 'a signature handle does not decrypt');
    const otherKem = await E2E.kem.generateRaw();
    await r.fails(E2E.kem.importSeed(k.seed, otherKem.publicKey), 'a KEM seed with another public key is refused');
    const other = await E2E.sig.generateRaw();
    await r.fails(E2E.sig.importSeeds(other.mldsaSeed, g.edSeed, g.publicKey), 'a signing key with another ML-DSA half is refused');
    await r.fails(E2E.sig.importSeeds(g.mldsaSeed, other.edSeed, g.publicKey), 'a signing key with another Ed25519 half is refused');
    // A malformed ML-KEM key: at encapsulation and at import.
    for (const at of [0, 600, 1149]) {
      const bad = k.publicKey.slice();
      bad[at] = 0xff; bad[at + 1] |= 0x0f;
      await r.fails(E2E.kem.encap(bad), `malformed ML-KEM public key refused by encap (byte ${at})`);
      await r.fails(E2E.kem.importSeed(k.seed, bad), `... and at import (byte ${at})`);
    }
    await r.fails(E2E.kem.encap(k.publicKey.slice(1184)), 'an X25519-only public key is refused');
    E2E.wipe(k.seed, g.mldsaSeed, g.edSeed, otherKem.seed, other.mldsaSeed, other.edSeed);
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

  // Local round trip and tamper tests on the browser alone.
  async function localTests() {
    const r = R();
    const t = state.tenant, other = await tenantKeys(t.tenantId);
    const text = utf8('door sensor 3 tripped');
    for (const kind of Object.keys(E2E.KIND)) {
      const m = { tenantId: t.tenantId, appId: 'app-1', kind, seq: 42n, timeMs: 1766300000123n };
      for (const pt of [H(''), text, randBig(100000)]) {
        const sealed = await E2E.sealEnvelope(t, m, pt, { exportLabel: 'chunk-key' });
        const opened = await E2E.openEnvelope(t, m, sealed.envelope, { exportLabel: 'chunk-key' });
        const live = await E2E.openEnvelope(t, m, sealed.envelope, { exportLabel: 'live-key' });
        try {
          r.check(sealed.envelope.length === pt.length + 1165, `${kind}: envelope size ${pt.length}`);
          r.check(opened && equal(opened.pt, pt), `${kind}: envelope round trip ${pt.length}`);
          r.check(opened && live && equal(sealed.exported, opened.exported) && !equal(opened.exported, live.exported),
            `${kind}: exported chunk-key matches and differs from live-key`);
          if (pt !== text) continue;
          for (const at of envelopeOffsets(sealed.envelope)) {
            const bad = sealed.envelope.slice(); bad[at] ^= 1;
            r.check(await E2E.openEnvelope(t, m, bad) === null, `${kind}: changed envelope byte ${at} fails`);
          }
          for (const [k, v] of changedMeta(m))
            r.check(await E2E.openEnvelope(t, { ...m, [k]: v }, sealed.envelope) === null, `${kind}: changed metadata ${k} fails`);
          r.check(await E2E.openEnvelope({ ...t, kemKey: other.kemKey }, m, sealed.envelope) === null, `${kind}: wrong private key fails`);
          r.check(await E2E.openEnvelope(other, m, sealed.envelope) === null, `${kind}: another tenant key fails`);
        } finally {
          E2E.wipe(sealed.exported);
          if (opened) E2E.wipe(opened.pt, opened.exported);
          if (live) E2E.wipe(live.pt, live.exported);
        }
      }
    }
    {
      // One data key across kinds; the sequence number is the counter.
      const raw = rand(32), ek = rand(8);
      let key;
      try { key = await E2E.importRecordKey(raw); } finally { E2E.wipe(raw); }
      const records = [];
      for (const kind of Object.keys(E2E.KIND).filter((k) => k !== 'key')) {
        const h = { tenantId: t.tenantId, appId: 'app-1', kind, seq: 9007199254740993n + BigInt(records.length), atMs: -2n, ek };
        const pt = records.length % 2 ? text : H(''), ct = await E2E.sealEpochRecord(key, h, pt);
        r.check(equal(ct, await E2E.recordSeal(key, kind, h.seq, E2E.recordHeader(h), pt)), `${kind}: epoch counter is seq`);
        for (const [k, v] of changedHeader(h))
          r.check(await E2E.openEpochRecord(key, { ...h, [k]: v }, ct) === null, `${kind}: changed header ${k} fails`);
        records.push({ h, ct, pt });
      }
      for (const { h, ct, pt } of records.slice().reverse())
        r.check(equal(await E2E.openEpochRecord(key, h, ct), pt), `${h.kind}: epoch record opens in reverse order`);
    }
    {
      // The Ed25519 half signs M', not the message.
      const g = await E2E.sig.generateRaw(), k = await E2E.sig.importSeeds(g.mldsaSeed, g.edSeed, g.publicKey);
      const msg = utf8('a message'), sg = await E2E.sig.sign(k, msg);
      r.check(await E2E.sig.verify(g.publicKey, msg, sg) && !await E2E.sig.verify(g.publicKey, msg, sg, utf8('ctx')), 'composite: ctx counts');
      sg.set(await E2E.ed25519.sign(await E2E.ed25519.importPrivate(g.edSeed), msg), 2420);
      r.check(!await E2E.sig.verify(g.publicKey, msg, sg), 'composite: a plain Ed25519 signature as its half fails');
    }

    r.check(Object.isFrozen(E2E) && Object.isFrozen(E2E.ed25519) && Object.isFrozen(E2E.KIND), 'E2E is frozen');

    const r2 = await tenantKeys(t.tenantId);
    const rot = await E2E.signRotation({ tenantId: t.tenantId, generation: 2n, newKem: r2.kem, newSig: r2.sig, timeMs: 1n }, t.signing);
    const rot3 = await E2E.signRotation({ tenantId: t.tenantId, generation: 3n, newKem: r2.kem, newSig: r2.sig, timeMs: 1n }, t.signing);
    r.check(!!await E2E.verifyRotation(rot, t, holder(1n)) && !await E2E.verifyRotation(rot, t, holder(2n)) && !await E2E.verifyRotation(rot, t, holder(5n)), 'rotation generations');
    r.check(!await E2E.verifyRotation(rot, other, holder(1n)), 'a rotation under another tenant key fails');
    await rotationTests(r, t);
    const step = await mode() === 'native' ? 7 : 61;
    for (const [what, b, b2, f] of [['rotation', rot, rot3, (x) => E2E.verifyRotation(x, t, holder(1n))]]) {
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

  async function envelopeTests() {
    const r = R(), t = state.tenant, other = await tenantKeys(t.tenantId);
    const m = { tenantId: t.tenantId, appId: 'app-1', kind: 'key', seq: 9n, timeMs: 1766300000123n };
    const ek = rand(8), sealed = await E2E.sealEnvelope(t, m, ek, { exportLabel: 'chunk-key' });
    try {
      const e = E2E.decodeEnvelope(sealed.envelope);
      r.check(equal(E2E.encodeEnvelope(e), sealed.envelope), 'envelope encoding round trip');
      r.check(e.keyId.length === 16 && e.enc.length === 1120 && e.ct.length === 24, 'envelope field sizes');
      const bad = [];
      for (const ver of [1, 3]) {
        const b = sealed.envelope.slice(); b[0] = ver; bad.push(['version ' + ver, b]);
      }
      for (const [name, at] of [['KEM', 1], ['KDF', 3], ['AEAD', 5]]) {
        const b = sealed.envelope.slice(); b[at + 1] ^= 1; bad.push([name + ' suite', b]);
      }
      for (const len of [15, 17])
        bad.push(['key_id length ' + len, E2E.concat(sealed.envelope.slice(0, 7), str(new Uint8Array(len)), e.enc, be(e.ct.length, 4), e.ct)]);
      for (const delta of [-1, 1]) {
        const b = sealed.envelope.slice(); b.set(be(e.ct.length + delta, 4), 1145); bad.push(['ct_len ' + delta, b]);
      }
      bad.push(['trailing byte', E2E.concat(sealed.envelope, H('00'))]);
      bad.push(['ct shorter than tag', E2E.encodeEnvelope({ ...e, ct: e.ct.slice(0, 15) })]);
      for (let i = 0; i < sealed.envelope.length; i++) bad.push(['cut at ' + i, sealed.envelope.slice(0, i)]);
      for (const [what, bytes] of bad) {
        r.check(!!await thrown(() => E2E.decodeEnvelope(bytes)), 'decode refuses ' + what);
        r.check(await E2E.openEnvelope(t, m, bytes) === null, 'open refuses ' + what);
      }
      for (const len of [15, 17])
        r.check(!!await thrown(() => E2E.encodeEnvelope({ ...e, keyId: new Uint8Array(len) })), 'encode refuses key_id length ' + len);
      await r.fails(E2E.sealEnvelope(t, { ...m, tenantId: 'another' }, ek), 'seal refuses another tenant');
      for (const kind of [0, 9, 11, 'unknown']) {
        await r.fails(E2E.sealEnvelope(t, { ...m, kind }, ek), 'seal refuses kind ' + kind);
        r.check(await E2E.openEnvelope(t, { ...m, kind }, sealed.envelope) === null, 'open refuses kind ' + kind);
      }

      const wrong = await E2E.sealEnvelope(other, m, ek);
      const changed = sealed.envelope.slice(); changed[9] ^= 1;
      const S = SubtleCrypto.prototype, decap = S.decapsulateBits, lib = globalThis.E2E_PQC;
      let calls = 0;
      try {
        if (decap) S.decapsulateBits = function (...a) { calls++; return decap.apply(this, a); };
        globalThis.E2E_PQC = { ...lib, ml_kem768: { ...lib.ml_kem768,
          decapsulate: (...a) => { calls++; return lib.ml_kem768.decapsulate(...a); } } };
        for (const [what, bytes] of [['another key', wrong.envelope], ['changed key_id', changed]]) {
          calls = 0;
          r.check(await E2E.openEnvelope(t, m, bytes) === null && calls === 0, what + ' refused before decapsulation');
        }
        calls = 0;
        r.check(await E2E.openEnvelope(t, { ...m, tenantId: t.tenantId + 'x' }, sealed.envelope) === null && calls === 0,
          'wrong tenant metadata refused before decapsulation');
        calls = 0;
        const opened = await E2E.openEnvelope(t, m, sealed.envelope);
        try { r.check(opened && equal(opened.pt, ek) && calls === 1, 'matching envelope decapsulates exactly once'); }
        finally { if (opened) E2E.wipe(opened.pt); }
        // Missing platform support must stay distinguishable from bad input.
        const unsupported = () => { throw new DOMException('injected', 'NotSupportedError'); };
        if (decap) S.decapsulateBits = unsupported;
        globalThis.E2E_PQC = { ...lib, ml_kem768: { ...lib.ml_kem768, decapsulate: unsupported } };
        for (const [name, f] of [
          ['openEnvelope', () => E2E.openEnvelope(t, m, sealed.envelope)],
          ['openKeyRecord', () => E2E.openKeyRecord(t, m, sealed.envelope, ek)],
        ]) {
          let nameOfError;
          try { await f(); } catch (err) { nameOfError = err.name; }
          r.check(nameOfError === 'NotSupportedError', name + ' propagates unsupported');
        }
      } finally {
        if (decap) S.decapsulateBits = decap; else delete S.decapsulateBits;
        globalThis.E2E_PQC = lib;
      }

      const key = await E2E.openKeyRecord(t, m, sealed.envelope, ek);
      r.check(key instanceof CryptoKey && !key.extractable && key.algorithm.name === 'AES-GCM', 'key record imports a non-extractable AES-GCM key');
      const h = { tenantId: t.tenantId, appId: m.appId, kind: 'log', seq: m.seq, atMs: m.timeMs, ek };
      const pt = utf8('a record under the exported data key');
      const reference = await E2E.importRecordKey(sealed.exported);
      const ct = await E2E.sealEpochRecord(reference, h, pt);
      r.check(key.usages.length === 1 && key.usages[0] === 'decrypt', 'key record imports a decrypt-only key');
      r.check(!!await thrown(() => E2E.sealEpochRecord(key, h, pt)), 'key record key cannot seal epoch records');
      r.check(!!await thrown(() => E2E.recordSeal(key, h.kind, h.seq, E2E.recordHeader(h), pt)), 'key record key cannot seal records');
      r.check(key && equal(await E2E.openEpochRecord(key, h, ct), pt), 'key record opens a record under the exported key');
      r.check(await E2E.openKeyRecord(t, m, sealed.envelope, Uint8Array.from(ek, (v) => v ^ 1)) === null, 'key record refuses another ek');
      for (const len of [7, 9]) {
        const short = await E2E.sealEnvelope(t, m, len === 7 ? ek.slice(0, 7) : E2E.concat(ek, H('a5')));
        r.check(await E2E.openKeyRecord(t, m, short.envelope, ek) === null, 'key record refuses plaintext length ' + len);
        r.check(await E2E.openKeyRecord(t, m, sealed.envelope, new Uint8Array(len)) === null, 'key record refuses ek length ' + len);
      }
      const nonKey = { ...m, kind: 'log' }, nonKeyEnvelope = await E2E.sealEnvelope(t, nonKey, ek);
      r.check(await E2E.openKeyRecord(t, nonKey, nonKeyEnvelope.envelope, ek) === null, 'key record refuses a valid non-key envelope');
      for (const [k, v] of changedMeta(m))
        r.check(await E2E.openKeyRecord(t, { ...m, [k]: v }, sealed.envelope, ek) === null, 'key record refuses changed ' + k);

      r.check(hex.to(E2E.recordHeader({ tenantId: 't1', appId: 'app', kind: 'thumb', seq: 0x0102030405060708n,
        atMs: -2n, ek: H('0011223344556677') })) ===
        '02' + '0002' + '7431' + '0003' + '617070' + '02' + '0102030405060708' + 'fffffffffffffffe' + '0011223344556677', 'record header layout');
      const invalid = [
        ...[0, 9, 10, 11, 'key', 'unknown'].map((kind) => ({ ...h, kind })),
        ...[7, 9].map((len) => ({ ...h, ek: new Uint8Array(len) })),
        ...['tenantId', 'appId'].flatMap((field) => ['\ud800', 'x'.repeat(65536)].map((name) => ({ ...h, [field]: name }))),
      ];
      for (const bad of invalid) {
        r.check(!!await thrown(() => E2E.recordHeader(bad)), 'record header refuses invalid fields');
        await r.fails(E2E.sealEpochRecord(reference, bad, pt), 'epoch seal refuses invalid header');
        r.check(await E2E.openEpochRecord(key, bad, ct) === null, 'epoch open refuses invalid header');
      }
      r.check(await E2E.openEpochRecord(key, h, ct.slice(0, -1)) === null, 'epoch open refuses a cut ciphertext');
    } finally { E2E.wipe(sealed.exported); }
    return done(r);
  }

  // The decryption key replaced twice, K1 -> K2 -> K3, the signing key kept;
  // then check that the new signing key cannot sign for the current one.
  async function rotationTests(r, t) {
    const n2 = await tenantKeys(t.tenantId), n3 = await tenantKeys(t.tenantId);
    const p2 = { ...n2, sig: t.sig }, p3 = { ...n3, sig: t.sig };
    const step = async (from, to, generation) => rawRotationFields(t, { tenantId: t.tenantId, generation,
      newKem: to.kem, newSig: to.sig, timeMs: 1n, fromHash: await E2E.tenantKeyHash(from) });
    const s12 = await step(t, p2, 2n), s23 = await step(p2, p3, 3n);
    const d = E2E.decodeRotation(s12);
    r.check(equal(d.fromHash, await E2E.tenantKeyHash(t)) && s12.length === 1 + 2 + 2 + t.tenantId.length + 32 + 8 + 2564 + 8 + 2484,
      'a rotation carries the full hash of the key it replaces');
    r.check(!!await E2E.verifyRotation(s12, t, holder(1n)) && !!await E2E.verifyRotation(s12, t, holder(0n)) && !!await E2E.verifyRotation(s23, p2, holder(2n)) && !!await E2E.verifyRotation(s23, p2, holder(0n)),
      'decryption-key-only rotations verify in turn');
    // The replay: the K1 -> K2 statement shown to a holder of K3 that does not
    // know its generation. Its signature is good.
    r.check(await E2E.sig.verify(p3.sig, E2E.rotationSigInput(d), d.sig) && !await E2E.verifyRotation(s12, p3, holder(0n)) && !await E2E.verifyRotation(s12, p3, holder(1n)),
      'an old rotation is not replayed to the holder of a later key');
    r.check(!await E2E.verifyRotation(s23, t, holder(0n)) && !await E2E.verifyRotation(s23, p3, holder(0n)), 'a rotation from another key is refused');
    r.check(!await E2E.verifyRotation(await rawRotationFields({ rawSigning: n2.rawSigning }, { tenantId: t.tenantId,
      generation: 2n, newKem: p2.kem, newSig: p2.sig, timeMs: 1n, fromHash: await E2E.tenantKeyHash(t) }), t, holder(1n)),
      'the new key signs no valid rotation from the current one');
  }

  // --- C++ sealed, the browser opens ---

  async function openCpp(out) {
    const r = R();
    const t = state.tenant;
    const s = await E2E.userKey.fromText(out.cppTenant.userKey);
    try {
      const pub = s && await E2E.userKey.publicKeys(s, out.cppTenant.tenantId);
      r.check(pub && b64u(pub.kem) === out.cppTenant.kem && b64u(pub.sig) === out.cppTenant.sig,
        "C++'s user key derives C++'s tenant keys");
    } finally { E2E.wipe(s); }
    r.check(out.keyId === b64u(await E2E.keyId(t)), 'C++ key_id matches');
    r.check(out.pairingCode === await E2E.pairingCode(t), 'C++ pairing code matches');
    let opened = 0, swept = 0;
    for (const e of out.hpke) {
      const m = meta(e.meta), envelope = unb64u(e.envelope), want = unb64u(e.pt);
      const tag = `cpp envelope seq ${e.meta.seq} kind ${e.meta.kind}`;
      const back = await E2E.openEnvelope(t, m, envelope);
      try {
        r.check(back && equal(back.pt, want), tag + ' plaintext');
        if (back && equal(back.pt, want)) opened++;
      } finally { if (back) E2E.wipe(back.pt); }
      if (want.length < 1000 && swept < 4) {
        for (const i of envelopeOffsets(envelope)) {
          const x = envelope.slice(); x[i] ^= 1 << (i % 8);
          r.check(await E2E.openEnvelope(t, m, x) === null, tag + ` changed byte ${i} fails`);
        }
        swept++;
      }
      for (const [k, v] of changedMeta(m))
        r.check(await E2E.openEnvelope(t, { ...m, [k]: v }, envelope) === null, tag + ' changed ' + k + ' fails');
    }
    r.check(out.hpke.length === 32 && opened === 32, 'opened 32 C++ envelopes');
    r.notes.push(`opened ${opened} C++ envelopes, changed bytes throughout ${swept} small ones`);

    const chunk = out.chunk;
    const key = await E2E.openKeyRecord(t, meta(chunk.meta), unb64u(chunk.envelope), unb64u(chunk.ek));
    r.check(!!key, 'C++ chunk key record opens');
    r.check(chunk.records.length === 4, 'C++ chunk has four epoch records');
    if (key) {
      for (const rec of chunk.records) {
        const h = header(rec.header), ct = unb64u(rec.ct);
        for (const [k, v] of changedHeader(h))
          r.check(await E2E.openEpochRecord(key, { ...h, [k]: v }, ct) === null, `chunk record ${h.seq} changed ${k} fails`);
        const pt = await E2E.openEpochRecord(key, h, ct);
        try { r.check(pt && equal(pt, unb64u(rec.pt)), `chunk record ${h.seq} opens`); } finally { E2E.wipe(pt); }
      }
      for (const rec of chunk.records.slice().reverse()) {
        const pt = await E2E.openEpochRecord(key, header(rec.header), unb64u(rec.ct));
        try { r.check(pt && equal(pt, unb64u(rec.pt)), `chunk record ${rec.header.seq} opens in reverse order`); } finally { E2E.wipe(pt); }
      }
    }

    // C++ signed both statements with cppTenant's user-key signing handle.
    const ct = { tenantId: out.cppTenant.tenantId, kem: unb64u(out.cppTenant.kem), sig: unb64u(out.cppTenant.sig) };
    r.check(out.cppTenant.keyId === b64u(await E2E.keyId(ct)), 'cppTenant key_id matches');
    r.check(out.cppTenant.pairingCode === await E2E.pairingCode(ct), 'cppTenant pairing code matches');
    const known = { ...holder(6n), nowMs: BigInt(out.statementsNowMs) };
    const rot = await E2E.verifyRotation(unb64u(out.rotationByCpp), ct, known);
    r.check(rot && rot.generation === 7n, 'C++ rotation verifies over generation 6');
    r.check(!await E2E.verifyRotation(unb64u(out.rotationByCpp), ct, { ...known, generation: 7n }), 'C++ rotation refused at generation 7');
    const bytes = unb64u(out.offByCpp), off = await E2E.verifyOff(bytes, ct, { ...known, generation: 7n });
    r.check(off && off.generation === 8n && off.timeMs === 1766300003000n &&
      off.expiresMs - off.timeMs === E2E.OFF_MAX_LIFETIME_MS, 'C++ off verifies over generation 7 with a 30-day lifetime');
    if (off) {
      r.check(!await E2E.verifyOff(bytes, ct, { ...known, nowMs: off.expiresMs + 1n }), 'C++ off refused past expiry');
      r.check(!await E2E.verifyOff(bytes, ct, { ...known, generation: off.generation }), 'C++ off refused at its generation');
    }
    const failedBefore = r.failures.length;
    return done(r, { statementsOk: !!rot && !!off && failedBefore === 0 });
  }

  // --- the browser seals, C++ opens ---

  async function sealForCpp(out) {
    const r = R();
    const to = { tenantId: out.cppTenant.tenantId, kem: unb64u(out.cppTenant.kem), sig: unb64u(out.cppTenant.sig) };
    const hpke = [];
    let seq = 0n;
    for (const kind of Object.values(E2E.KIND)) {
      const sizes = [H(''), utf8('hello'), randBig(100000)];
      if (kind <= 5) sizes.push(utf8('ブラウザから ✓'));
      for (const pt of sizes) {
        const m = { tenantId: to.tenantId, appId: 'js-' + kind, kind, seq: String(seq++), timeMs: 1766300010000 + Number(seq) };
        const { envelope } = await E2E.sealEnvelope(to, meta(m), pt);
        hpke.push({ meta: m, envelope: b64u(envelope), pt: b64u(pt) });
      }
    }
    const m = { tenantId: to.tenantId, appId: 'js-1', kind: E2E.KIND.key, seq: '9007199254740993', timeMs: 1766300020000 };
    const ek = rand(8), sealed = await E2E.sealEnvelope(to, meta(m), ek, { exportLabel: 'chunk-key' });
    let key;
    try { key = await E2E.importRecordKey(sealed.exported); } finally { E2E.wipe(sealed.exported); }
    const records = [];
    for (let i = 0; i < 4; i++) {
      const h = { tenantId: m.tenantId, appId: m.appId, kind: i + 1, seq: String(BigInt(m.seq) + BigInt(i)), atMs: m.timeMs + i, ek: b64u(ek) };
      const pt = i === 2 ? randBig(70000) : utf8(`js chunk record ${i} / 記録`);
      const ct = await E2E.sealEpochRecord(key, header(h), pt);
      records.push({ header: h, ct: b64u(ct), pt: b64u(pt) });
    }
    const chunk = { meta: m, ek: b64u(ek), envelope: b64u(sealed.envelope), records };
    r.check(hpke.length === 32, 'sealed 32 envelopes');
    r.check(records.length === 4, 'sealed four epoch records');
    // The browser's tenant signs both statements for C++ to verify.
    const t = state.tenant, next = await tenantKeys(t.tenantId), timeMs = 1766300004000n;
    const rotation = await E2E.signRotation({ tenantId: t.tenantId, generation: 2n,
      newKem: next.kem, newSig: next.sig, timeMs }, t.signing);
    const off = await E2E.signOff({ tenantId: t.tenantId, generation: 3n,
      timeMs, expiresMs: timeMs + E2E.OFF_MAX_LIFETIME_MS }, t.signing);
    const known = { ...holder(1n), nowMs: timeMs + 1000n };
    r.check(!!await E2E.verifyRotation(rotation, t, known), 'own rotation verifies');
    r.check(!!await E2E.verifyOff(off, t, known), 'own off verifies');
    return done(r, { jsOut: { hpke, chunk, rotation: b64u(rotation), off: b64u(off), statementsNowMs: Number(known.nowMs) } });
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
    r.check(f.userKey.derive.length === 6, 'user key vectors: six derivations');
    for (const v of f.userKey.derive) {
      const s = unb64u(v.s), decoded = await E2E.userKey.fromText(v.text);
      let seeds;
      try {
        r.check(decoded && equal(decoded, s), 'user key vectors: text decodes to s');
        r.check(await E2E.userKey.toText(s) === v.text, 'user key vectors: s encodes to text');
        seeds = await E2E.userKey.seeds(s, v.tenantId);
        for (const [name, field] of [['kem', 'kemSeed'], ['mldsa', 'mldsaSeed'], ['ed', 'ed25519Seed']]) {
          const expected = unb64u(v[field]);
          try { r.check(equal(seeds[name], expected), 'user key vectors: ' + field); } finally { E2E.wipe(expected); }
        }
        const pub = await E2E.userKey.publicKeys(s, v.tenantId);
        r.check(b64u(await E2E.sha256(E2E.encodeKeys(pub))) === v.keysSha256, 'user key vectors: keys hash');
        r.check(b64u(await E2E.keyId(pub)) === v.keyId, 'user key vectors: key id');
        r.check(await E2E.pairingCode(pub) === v.pairingCode, 'user key vectors: pairing code');
      } finally { E2E.wipe(s, decoded); if (seeds) E2E.wipe(...Object.values(seeds)); }
    }
    for (const v of f.userKey.accepted) {
      const s = await E2E.userKey.fromText(v.text), expected = unb64u(v.s);
      try { r.check(s && equal(s, expected), 'user key vectors: accepted text'); } finally { E2E.wipe(s, expected); }
    }
    for (const v of f.userKey.refused)
      r.check(await E2E.userKey.fromText(v.text) === null, 'user key vectors: refuses ' + v.what);
    const dec = (o, ...names) => Object.fromEntries(names.map((x) => [x, unb64u(o[x])]));
    const body = (b) => b.slice(0, -2484);
    r.check(f.suite.kem === E2E.KEM_ID && f.suite.kdf === 1 && f.suite.aead === E2E.AEAD_AES256GCM && f.suite.sig === E2E.SIG_ID, 'suite numbers');
    const tp = { tenantId: f.tenant.tenantId, ...dec(f.tenant, 'kem', 'sig') };
    r.check(b64u(await E2E.keyId(tp)) === f.tenant.keyId && await E2E.pairingCode(tp) === f.tenant.pairingCode, 'tenant key id, pairing code');
    const seeds = dec(f.tenant, 'kemSeed', 'mldsaSeed', 'ed25519Seed');
    let kemKey, sigKey;
    try {
      kemKey = await E2E.kem.importSeed(seeds.kemSeed, tp.kem);
      sigKey = await E2E.sig.importSeeds(seeds.mldsaSeed, seeds.ed25519Seed, tp.sig);
    } finally { E2E.wipe(...Object.values(seeds)); }
    const signing = { tenantId: tp.tenantId, sig: tp.sig, sigKey };

    const rotBytes = unb64u(f.rotation.bytes);
    r.check(!!await E2E.verifyRotation(rotBytes, tp, holder(1n)) && !await E2E.verifyRotation(rotBytes, tp, holder(2n)), 'rotation verifies, once');
    const rotInput = E2E.rotationSigInput({ tenantId: tp.tenantId, generation: BigInt(f.rotation.generation),
      ...dec(f.rotation, 'newKem', 'newSig'), timeMs: BigInt(f.rotation.timeMs), fromHash: await E2E.tenantKeyHash(tp) });
    const rawRot = E2E.concat(rotInput.subarray(utf8('anchorbolt/rotate/v1').length), await E2E.sig.sign(signing.sigKey, rotInput));
    r.check(equal(body(rawRot), body(rotBytes)), 'rotation bytes');

    const statements = f.statements, secret = unb64u(statements.s);
    const current = { tenantId: statements.tenantId, ...dec(statements, 'kem', 'sig') };
    const vectorHolder = (v) => ({ generation: BigInt(v.holderGeneration), maxGenerationStep: BigInt(v.maxGenerationStep),
      nowMs: BigInt(v.nowMs), seenKeys: (v.seenKeys || []).map(unb64u) });
    let key;
    try {
      const pub = await E2E.userKey.publicKeys(secret, current.tenantId);
      key = await E2E.userKey.signingKey(secret, current.tenantId);
      r.check(equal(pub.kem, current.kem) && equal(pub.sig, current.sig) && equal(key.sig, pub.sig),
        'statement vectors: user key derives both public keys');
      for (const kind of ['rotation', 'off']) {
        const v = statements[kind], bytes = unb64u(v.bytes);
        const o = { tenantId: current.tenantId, generation: BigInt(v.generation), timeMs: BigInt(v.timeMs) };
        const made = kind === 'rotation'
          ? await E2E.signRotation({ ...o, ...dec(v, 'newKem', 'newSig') }, key)
          : await E2E.signOff({ ...o, expiresMs: BigInt(v.expiresMs) }, key);
        r.check(equal(body(made), body(bytes)), 'statement vectors: ' + kind + ' body');
        const verify = kind === 'off' ? E2E.verifyOff : E2E.verifyRotation;
        r.check(!!await verify(bytes, current, vectorHolder(statements)), 'statement vectors: ' + kind + ' verifies');
      }
      E2E.sig.release(key.sigKey);
      for (const v of statements.cases) {
        const verify = v.kind === 'off' ? E2E.verifyOff : v.kind === 'rotation' ? E2E.verifyRotation : null;
        r.check(!!verify && !!await verify(unb64u(v.bytes), current, vectorHolder(v)) === v.accept,
          'statement vectors: ' + v.kind + ': ' + v.what);
      }
    } finally { if (key) E2E.sig.release(key.sigKey); E2E.wipe(secret); }

    for (const e of f.hpke) {
      const m = meta(e.meta), x = dec(e, 'eseed', 'pt', 'aad', 'key', 'baseNonce', 'exporterSecret', 'chunkKey', 'liveKey', 'enc', 'ct');
      const tag = `HPKE kind ${e.meta.kind}: `;
      const keyId = await E2E.keyId(tp), aad = E2E.buildAad(m, keyId);
      r.check(equal(aad, x.aad), tag + 'AAD');
      const { enc, ctx } = await E2E.setupBaseS(tp.kem, E2E.infoFor(m.kind), x.eseed);
      const back = await E2E.setupBaseR(x.enc, kemKey, E2E.infoFor(m.kind));
      for (const [name, c] of [['sender', ctx], ['receiver', back]]) {
        r.check(equal(c.baseNonce, x.baseNonce) && equal(c.exporterSecret, x.exporterSecret), tag + name + ' nonce, exporter secret');
        r.check(equal(await c.export(utf8('chunk-key'), 32), x.chunkKey) && equal(await c.export(utf8('live-key'), 32), x.liveKey), tag + name + ' exported keys');
      }
      // The key is not exposed: the vector's key opens what the context sealed.
      const ct = await ctx.seal(aad, x.pt);
      const ref = await crypto.subtle.importKey('raw', x.key, 'AES-GCM', false, ['decrypt']);
      r.check(equal(new Uint8Array(await crypto.subtle.decrypt({ name: 'AES-GCM', iv: x.baseNonce, additionalData: aad }, ref, ct)), x.pt), tag + 'key');
      r.check(equal(enc, x.enc), tag + 'enc');
      r.check(equal(ct, x.ct), tag + 'ct');
      r.check(equal(await back.open(aad, x.ct), x.pt), tag + 'published ciphertext opens');
      ctx.wipe(); back.wipe();
    }
    const tenant = { ...tp, kemKey };
    r.check(f.envelopes.length === 19, 'suite vectors: 19 envelopes');
    for (const e of f.envelopes) {
      const m = meta(e.meta), pt = unb64u(e.pt);
      r.check(pt.every((v, i) => v === (i * 7 + 3) % 256), 'envelope vector plaintext pattern');
      const sealed = await E2E.sealEnvelope(tp, m, pt, { eseed: unb64u(e.eseed), exportLabel: 'chunk-key' });
      const opened = await E2E.openEnvelope(tenant, m, unb64u(e.envelope), { exportLabel: 'chunk-key' });
      const chunkKey = unb64u(e.chunkKey);
      try {
        r.check(equal(sealed.envelope, unb64u(e.envelope)), 'envelope vector bytes');
        r.check(equal(sealed.exported, chunkKey), 'envelope vector exported chunk-key');
        r.check(opened && equal(opened.pt, pt) && equal(opened.exported, chunkKey), 'envelope vector opens and exports');
      } finally {
        E2E.wipe(sealed.exported, chunkKey);
        if (opened) E2E.wipe(opened.pt, opened.exported);
      }
    }
    const epochKeys = new Map();
    r.check(f.keyRecords.length === 2, 'suite vectors: two key records');
    for (const e of f.keyRecords) {
      const ek = unb64u(e.ek), key = await E2E.openKeyRecord(tenant, meta(e.meta), unb64u(e.envelope), ek);
      const raw = unb64u(e.dataKey);
      let reference;
      try { reference = await E2E.importRecordKey(raw); } finally { E2E.wipe(raw); }
      const h = { tenantId: tp.tenantId, appId: e.meta.appId, kind: 'log', seq: 0n, atMs: 0n, ek };
      r.check(key && equal(await E2E.openEpochRecord(key, h,
        await E2E.sealEpochRecord(reference, h, new Uint8Array(16))), new Uint8Array(16)), 'key record vector dataKey');
      epochKeys.set(e.ek, { key, reference });
    }
    r.check(f.epochRecords.length === 8, 'suite vectors: eight epoch records');
    for (const e of f.epochRecords) {
      const h = header(e.header), { key, reference } = epochKeys.get(e.header.ek), pt = unb64u(e.pt), ct = unb64u(e.ct);
      r.check(equal(E2E.recordHeader(h), unb64u(e.headerBytes)), 'epoch vector header bytes');
      r.check(key && equal(await E2E.sealEpochRecord(reference, h, pt), ct), 'epoch vector ciphertext');
      const opened = key && await E2E.openEpochRecord(key, h, ct);
      try { r.check(opened && equal(opened, pt), 'epoch vector opens'); } finally { E2E.wipe(opened); }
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
    const t = await tenantKeys('tenant-bench');
    const m = { tenantId: t.tenantId, appId: 'app-1', kind: 'log', seq: 1n, timeMs: 1766300000000n };
    const aad = E2E.buildAad(m, await E2E.keyId(t)), info = E2E.infoFor(m.kind);
    const out = {};
    const time = async (name, f) => {
      await f();   // warm up
      const t0 = performance.now(); let n = 0;
      do { await f(); n++; } while (performance.now() - t0 < 250);
      out[name] = ((performance.now() - t0) / n).toFixed(2);
    };
    const msg = rand(1000), sig = await E2E.sig.sign(t.rawSigning.sigKey, msg);
    await time('sign', () => E2E.sig.sign(t.rawSigning.sigKey, msg));
    await time('verify', () => E2E.sig.verify(t.sig, msg, sig));
    for (const kib of [1, 256]) {
      const pt = randBig(kib * 1024), setup = await E2E.setupBaseS(t.kem, info);
      const ct = await setup.ctx.seal(aad, pt);
      setup.ctx.wipe();
      await time(`seal ${kib} KiB`, async () => {
        const { ctx } = await E2E.setupBaseS(t.kem, info);
        try { return await ctx.seal(aad, pt); } finally { ctx.wipe(); }
      });
      await time(`open ${kib} KiB`, async () => {
        const ctx = await E2E.setupBaseR(setup.enc, t.kemKey, info);
        try { return await ctx.open(aad, ct); } finally { ctx.wipe(); }
      });
    }
    return Object.entries(out).map(([k, v]) => `${k} ${v} ms`).join(', ');
  }

  globalThis.T = {
    ua: () => navigator.userAgent, use, runVectors, runKat, runSuiteVectors, bench, makeTenant, importTests, nativeKemProbe, edDiffer, localTests,
    statementTests, offTests, interfaceTests, counterTests, userKeyTests, envelopeTests, leakTests, openCpp, sealForCpp,
  };
})();
