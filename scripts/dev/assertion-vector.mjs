#!/usr/bin/env node
// Writes one fixed vector for `anchorbolt-server assertion-selftest`: a fresh
// Ed25519 key pair from WebCrypto (a second implementation, not the server's
// own), and one login assertion signed with it. Prints JSON: the public key
// (base64url), kid, iss, aud, the nonce, the token and the time to verify it
// at. The private key is never written anywhere, so
// rerunning gives a new key and a new token; paste all of them into
// server/src/Assertion.cpp together. Not needed at build time.
//
//   node scripts/dev/assertion-vector.mjs > vector.json

const { subtle } = globalThis.crypto;

const b64url = (bytes) => Buffer.from(bytes).toString('base64url');
const text = (s) => new TextEncoder().encode(s);

const kid = 'vector-1';
const iss = 'https://issuer.example';
const aud = 'serve:tenant-vector';
const iat = 1798000000;
const exp = iat + 60;
const now = iat + 10;
const nonce = 'n0nce_vector-0123456789';

const pair = await subtle.generateKey({ name: 'Ed25519' }, false, ['sign', 'verify']);
const publicKey = b64url(new Uint8Array(await subtle.exportKey('raw', pair.publicKey)));

async function sign(claims) {
    // The exact header bytes the verifier expects: this key order, no spaces.
    const header = b64url(text(`{"alg":"EdDSA","typ":"ab-login+jwt","kid":"${kid}"}`));
    const payload = b64url(text(JSON.stringify(claims)));
    const input = `${header}.${payload}`;
    const sig = new Uint8Array(await subtle.sign({ name: 'Ed25519' }, pair.privateKey, text(input)));
    return `${input}.${b64url(sig)}`;
}

const token = await sign({
    iss, aud, sub: 'user-42', iat, exp, nonce, jti: 'once-1',
    email: 'person@example.test', name: 'Test Person', sid: 'sess_1', auth_time: iat - 5,
});

console.log(JSON.stringify({ publicKey, kid, iss, aud, nonce, now, token }, null, 2));
