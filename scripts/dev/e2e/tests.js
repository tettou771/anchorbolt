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
      const tag = 'hpke base/aead' + v.aead_id;
      const info = H(v.info);
      r.check(equal(await E2E.deriveSecret(H(v.ikmE)), H(v.skEm)), tag + ' DeriveKeyPair(E)');
      r.check(equal(await E2E.deriveSecret(H(v.ikmR)), H(v.skRm)), tag + ' DeriveKeyPair(R)');
      // Private keys imported non-extractable, as the dashboard will hold them.
      const skE = await E2E.x25519.importPrivate(H(v.skEm));
      const skR = await E2E.x25519.importPrivate(H(v.skRm));
      // key, shared_secret and key_schedule_context are not exposed; the
      // ciphertexts below match only when they are right.
      const s = await E2E.setupBaseS(v.aead_id, H(v.pkRm), info, { privateKey: skE, publicKeyRaw: H(v.pkEm) });
      const rc = await E2E.setupBaseR(v.aead_id, s.enc, skR, H(v.pkRm), info);
      r.check(equal(s.enc, H(v.enc)), tag + ' enc');
      r.check(equal(s.ctx.baseNonce, H(v.base_nonce)), tag + ' base_nonce');
      r.check(equal(s.ctx.exporterSecret, H(v.exporter_secret)), tag + ' exporter_secret');
      let n = 0;
      for (const e of v.encryptions) {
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

    // Low-order X25519 points, with and without the top bit.
    const good = await E2E.x25519.generate(false);
    let li = 0;
    for (const h of LOW_ORDER) {
      for (const top of [false, true]) {
        const p = H(h);
        if (top) p[31] ^= 0x80;
        await r.fails(E2E.setupBaseS(2, p, utf8('x')), `low-order point #${li} refused as pkR`);
        await r.fails(E2E.setupBaseR(2, p, good.privateKey, await E2E.x25519.exportPublic(good.publicKey), utf8('x')), `low-order point #${li} refused as enc`);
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
    r.check(equal(E2E.infoFor('member-key'), utf8('anchorbolt/e2e/v1/member-key')), 'info for member-key');
    const tp = { tenantId: 'tenant', x25519: Uint8Array.from({ length: 32 }, (_, j) => j), ed25519: Uint8Array.from({ length: 32 }, (_, j) => j + 32) };
    const kh = await E2E.tenantKeyHash(tp);
    r.check(equal(kh, await E2E.sha256(E2E.concat(utf8('anchorbolt/tenant-key/v1'), Uint8Array.of(0, 6), utf8('tenant'), tp.x25519, tp.ed25519))), 'tenant key hash input layout');
    r.check((await E2E.pairingCode(tp)).length === 32, 'pairing code is 32 characters');
    r.notes.push('fixed tenant key hash: ' + hex.to(kh));
    return done(r, { fixedTenantHash: hex.to(kh) });
  }

  // What the admin's browser does when it approves a pairing: certify a venue
  // key for one app, then verify it as every reader does.
  const certify = async (t, appId, venue) => E2E.verifyVenueCert(await E2E.signVenueCert(
    { tenantId: t.tenantId, appId, venue: { x25519: venue.x25519, ed25519: venue.ed25519 } }, t.edPrivate), t);
  const newVenue = async () => {
    const vx = await E2E.x25519.generate(false), ve = await E2E.ed25519.generate(false);
    return { x25519: await E2E.x25519.exportPublic(vx.publicKey), ed25519: await E2E.ed25519.exportPublic(ve.publicKey), edPrivate: ve.privateKey };
  };

  // --- the browser's tenant ---

  const state = {};

  async function makeTenant() {
    const x = await E2E.x25519.generate(false);
    const ed = await E2E.ed25519.generate(false);
    state.tenant = {
      tenantId: 'tenant-js-1',
      x25519: await E2E.x25519.exportPublic(x.publicKey),
      ed25519: await E2E.ed25519.exportPublic(ed.publicKey),
      xPrivate: x.privateKey,
      edPrivate: ed.privateKey,
    };
    state.browserNonce = rand(32);
    let extractable = true;
    try { await crypto.subtle.exportKey('pkcs8', x.privateKey); } catch { extractable = false; }
    const t = state.tenant;
    return {
      tenantId: t.tenantId, x25519: b64u(t.x25519), ed25519: b64u(t.ed25519),
      keyId: b64u(await E2E.keyId(t)), pairingCode: await E2E.pairingCode(t),
      browserNonce: b64u(state.browserNonce), privateExtractable: extractable,
    };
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
    let verifyPass = 0, openPass = 0;
    for (let i = 0; i < envelope.length; i++) {
      const e = envelope.slice();
      e[i] ^= 1 << (i % 8);
      if (await E2E.verifyEnvelope(m, e, cert)) verifyPass++;
      try { await E2E.open(m, e, t, cert); openPass++; } catch {}
    }
    r.check(verifyPass === 0 && openPass === 0, `every changed byte of the envelope fails (${envelope.length} tried)`);
    for (const [k, v] of [['tenantId', 'tenant-b'], ['appId', 'app-2'], ['kind', 'log'], ['seq', 43n], ['timeMs', 1766300000124n]])
      await r.fails(E2E.open({ ...m, [k]: v }, envelope, t, cert), 'changed AAD ' + k + ' fails');
    const other = await E2E.x25519.generate(false);
    await r.fails(E2E.open(m, envelope, { ...t, xPrivate: other.privateKey }, cert), 'wrong tenant private key fails');
    const ve2 = await E2E.ed25519.generate(false);
    const certWrongKey = await certify(t, 'app-1', { ...venue, ed25519: await E2E.ed25519.exportPublic(ve2.publicKey) });
    await r.fails(E2E.open(m, envelope, t, certWrongKey), 'cert with another venue key fails');

    // The core takes only verified certificates.
    const forgedView = { tenantId: cert.tenantId, appId: cert.appId, venue: { x25519: venue.x25519, ed25519: venue.ed25519 } };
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
    const otherEd = await E2E.ed25519.generate(false);
    const otherTenant = { ...t, ed25519: await E2E.ed25519.exportPublic(otherEd.publicKey), edPrivate: otherEd.privateKey };
    const certOther = await certify(otherTenant, 'app-1', venue);
    await r.fails(E2E.open(m, envelope, t, certOther), 'a cert signed by another tenant key fails');

    // Names in certificates must be valid UTF-8 (fatal decoding).
    const body = E2E.concat(Uint8Array.of(1, 0, t.tenantId.length), utf8(t.tenantId), Uint8Array.of(0, 2, 0xff, 0xfe), venue.x25519, venue.ed25519);
    const sig = await E2E.ed25519.sign(t.edPrivate, E2E.concat(utf8('anchorbolt/venue-cert/v1'), body));
    r.check(await E2E.verifyVenueCert(E2E.concat(body, sig), t) === null, 'a cert with an invalid UTF-8 app id is refused');
    return done(r);
  }

  // --- C++ sealed, the browser opens ---

  async function openCpp(out) {
    const r = R();
    const t = state.tenant;
    r.check(out.keyId === b64u(await E2E.keyId(t)), 'C++ key_id matches');
    r.check(out.pairingCode === await E2E.pairingCode(t), 'C++ pairing code matches');
    const venue = { x25519: unb64u(out.venue.x25519), ed25519: unb64u(out.venue.ed25519) };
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
      if (env.length < 400) {
        for (let i = 0; i < env.length; i++) {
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
    r.notes.push(`opened ${opened} C++ envelopes, swept every byte of ${swept} small ones`);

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
      const venueB = { x25519: unb64u(out.venueB.x25519), ed25519: unb64u(out.venueB.ed25519) };
      const certB = await certify(t, m.appId, venueB);
      await r.fails(E2E.open(m, env, t, certB), "impostor: venue B's cert for app-b refuses venue A's envelope");
      r.check(!await E2E.verifyEnvelope(m, env, certB), "impostor: verifyEnvelope refuses it too");
      await r.fails(E2E.open(m, env, t, await certFor('app-1')), "impostor: venue A's cert for app-1 refuses its app-b envelope");
    }

    // C++ signed a venue cert and a rotation statement under cppTenant.
    const ct = { tenantId: out.cppTenant.tenantId, x25519: unb64u(out.cppTenant.x25519), ed25519: unb64u(out.cppTenant.ed25519) };
    r.check(out.cppTenant.keyId === b64u(await E2E.keyId(ct)), 'cppTenant key_id matches');
    r.check(out.cppTenant.pairingCode === await E2E.pairingCode(ct), 'cppTenant pairing code matches');
    const cert = await E2E.verifyVenueCert(unb64u(out.certByCpp), ct);
    r.check(cert && cert.appId === 'app-cpp' && equal(cert.venue.ed25519, venue.ed25519), 'C++ venue cert verifies');
    const certX = unb64u(out.certByCpp); certX[10] ^= 1;
    r.check(!await E2E.verifyVenueCert(certX, ct), 'changed C++ venue cert fails');
    r.check(!await E2E.verifyVenueCert(unb64u(out.certByCpp), { ...ct, tenantId: 'other' }), 'C++ venue cert for another tenant id fails');
    const rot = await E2E.verifyRotation(unb64u(out.rotationByCpp), ct, 6n);
    r.check(rot && rot.generation === 7n, 'C++ rotation verifies over generation 6');
    r.check(!await E2E.verifyRotation(unb64u(out.rotationByCpp), ct, 7n), 'C++ rotation refused at generation 7');

    // The browser's tenant signs a venue cert for the C++ venue, and a rotation.
    const myCert = await E2E.signVenueCert({ tenantId: t.tenantId, appId: 'app-1', venue }, t.edPrivate);
    const nx = await E2E.x25519.generate(false), ne = await E2E.ed25519.generate(false);
    const myRot = await E2E.signRotation({ tenantId: t.tenantId, generation: 2n,
      newX25519: await E2E.x25519.exportPublic(nx.publicKey), newEd25519: await E2E.ed25519.exportPublic(ne.publicKey),
      timeMs: 1766300004000n }, t.edPrivate);
    r.check(!!await E2E.verifyVenueCert(myCert, t), 'own venue cert verifies');
    r.check(!!await E2E.verifyRotation(myRot, t, 1n), 'own rotation verifies');
    state.cert = myCert; state.rotation = myRot;
    return done(r);
  }

  // --- the browser seals, C++ opens ---

  async function sealForCpp(out) {
    const r = R();
    const to = { tenantId: out.cppTenant.tenantId, x25519: unb64u(out.cppTenant.x25519), ed25519: unb64u(out.cppTenant.ed25519) };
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
    r.check(envelopes.length === 36, 'sealed 36 envelopes');
    // Venue binding: this venue (A) signs an envelope claiming "js-impostor",
    // which C++ certifies for venue B only.
    const venueB = await newVenue();
    const im = { tenantId: to.tenantId, appId: 'js-impostor', kind: E2E.KIND.event, seq: 900, timeMs: 1766300040000 };
    const impostor = { meta: im, env: b64u((await E2E.seal(meta(im), to, venue, utf8('not js-impostor'))).envelope) };
    return done(r, {
      jsOut: {
        venue: { x25519: b64u(venue.x25519), ed25519: b64u(venue.ed25519), keyId: b64u(await E2E.venueKeyId(venue)) },
        envelopes, chunk, live, cert: b64u(state.cert), rotation: b64u(state.rotation),
        impostor, venueB: { x25519: b64u(venueB.x25519), ed25519: b64u(venueB.ed25519) },
      },
    });
  }

  globalThis.T = {
    ua: () => navigator.userAgent, runVectors, makeTenant, localTests, openCpp, sealForCpp,
  };
})();
