#!/usr/bin/env python3
"""Make kat.json and hpke-pq-vectors.json from the published test vectors.

  python3 -I scripts/dev/e2e/make-kat.py <download dir> <out dir>

Downloads what is missing (curl), checks every file's SHA-256 against the list
below, and writes the subset the E2E core can use: ML-KEM-768, ML-DSA-44 (pure
mode), X-Wing, the RFC 10073 composite and HPKE KEM 0x647a. What is only an
output (a public key, a ciphertext to compare, a deterministic signature) is
stored as its SHA-256 to keep the file small. Bytes are base64url.
"""
import base64, hashlib, json, os, re, subprocess, sys

ACVP = 'https://raw.githubusercontent.com/usnistgov/ACVP-Server/15c0f3deeefbfa8cb6cd32a99e1ca3b738c66bf0/gen-val/json-files/%s/internalProjection.json'
WP = 'https://raw.githubusercontent.com/C2SP/wycheproof/7a325932231bd7a724c791c8b0d65ea4d6d2f435/testvectors_v1/%s.json'
SOURCES = {
    'acvp-mlkem-keygen.json': (ACVP % 'ML-KEM-keyGen-FIPS203',
        'd7a62a2c3476957f56dd8d24f9004ea6776ccfe995ffe71a65bb9506dc9c7b1b'),
    'acvp-mlkem-encapdecap.json': (ACVP % 'ML-KEM-encapDecap-FIPS203',
        'f1e22b7d399dde7bf61b838770c658a380e4b1cfc4bd395dbed9ec6c1d977d9d'),
    'acvp-mldsa-keygen.json': (ACVP % 'ML-DSA-keyGen-FIPS204',
        '6027a0ad263de2fa4a96a6bc086b17daa494dcadeb4a51e31b1258225c1d382f'),
    'acvp-mldsa-siggen.json': (ACVP % 'ML-DSA-sigGen-FIPS204',
        '9217e65242588b63fb8169cd64d1d92f6611cf41380802d7e043fffc07b0562a'),
    'acvp-mldsa-sigver.json': (ACVP % 'ML-DSA-sigVer-FIPS204',
        '85827fd9f058d617b956301d342f2792d66ff188987ccce87f014f0bdb282457'),
    'wycheproof-mlkem-keygen.json': (WP % 'mlkem_768_keygen_seed_test',
        'fde5abe284396f4cb3c4610b90d680f0b57782e94c3365c97aee59e24881ebe4'),
    'wycheproof-mlkem-encaps.json': (WP % 'mlkem_768_encaps_test',
        '9d4381f94c40853bba430245b94968b7390d9175aacd9f1ae4e250a71c78b713'),
    'wycheproof-mlkem.json': (WP % 'mlkem_768_test',
        'c59c067ae794c343df575dd90f6f7458f51881b11a22d6e9d8677c8d9ee21e90'),
    'wycheproof-mldsa-sign.json': (WP % 'mldsa_44_sign_seed_test',
        'cc12df1c6c7dd5591195151ed2ae98708bf5de2df24bb06dc00b031f7c60b8cd'),
    'wycheproof-mldsa-verify.json': (WP % 'mldsa_44_verify_test',
        'f70759c95146ff3057ae9708438f6e8d25ba822e3af11d2e87bb20d9a9c39d0e'),
    'xwing-11.txt': ('https://www.ietf.org/archive/id/draft-connolly-cfrg-xwing-kem-11.txt',
        '1353f61f0d706199d86b6802eab83cabbb5195b2d99fb35bca20f5e4f83db786'),
    'rfc10073.txt': ('https://www.rfc-editor.org/rfc/rfc10073.txt',
        'f3c1a1e2499eec60c54a6334281b3341307214c41938230a65dbb711dafb43c0'),
    'hpke-pq-vectors.json': ('https://raw.githubusercontent.com/hpkewg/hpke-pq/11b5b9541e9976fc9ce25902011d20dacc089066/test-vectors.json',
        '35c59f4a0132e5631e50ac039d8ca3a72e99f5e92dfd94d45338d6ae243f613c'),
}

def b(x):
    return base64.urlsafe_b64encode(x).decode().rstrip('=')
def h(s):
    return bytes.fromhex(s or '')
def sha(x):
    return b(hashlib.sha256(x).digest())

def main(dl, out):
    os.makedirs(dl, exist_ok=True)
    raw = {}
    for name, (url, want) in SOURCES.items():
        p = os.path.join(dl, name)
        if not os.path.exists(p):
            subprocess.run(['curl', '-sfL', '-o', p, url], check=True)
        with open(p, 'rb') as f:
            raw[name] = f.read()
        got = hashlib.sha256(raw[name]).hexdigest()
        if got != want:
            sys.exit(f'{name}: SHA-256 is {got}, not {want}')
    J = lambda n: json.loads(raw[n])
    groups = lambda n, p: [g for g in J(n)['testGroups'] if g.get('parameterSet', p) == p]

    kat = {'kat': 1,
           'about': 'Made by scripts/dev/e2e/make-kat.py from published test vectors; do not edit. The entries marked wycheproof are a changed subset of C2SP/wycheproof, Apache-2.0.',
           'sources': [{'file': n, 'url': u, 'sha256': s} for n, (u, s) in SOURCES.items()]}

    # coins = d | z; ek and dk as SHA-256
    kg = kat['mlkemKeygen'] = []
    for g in groups('acvp-mlkem-keygen.json', 'ML-KEM-768'):
        for t in g['tests']:
            kg.append({'id': f"acvp {t['tcId']}", 'coins': b(h(t['d']) + h(t['z'])), 'ek': sha(h(t['ek'])), 'dk': sha(h(t['dk']))})
    for g in groups('wycheproof-mlkem-keygen.json', 'ML-KEM-768'):
        for t in g['tests']:
            if t['result'] == 'valid':
                kg.append({'id': f"wycheproof {t['tcId']}", 'coins': b(h(t['seed'])), 'ek': sha(h(t['ek'])), 'dk': sha(h(t['dk']))})

    # c as SHA-256; ok false: the key must be refused
    en = kat['mlkemEncaps'] = []
    for g in groups('acvp-mlkem-encapdecap.json', 'ML-KEM-768'):
        for t in g['tests']:
            if g['function'] == 'encapsulation':
                en.append({'id': f"acvp {t['tcId']}", 'ok': True, 'ek': b(h(t['ek'])), 'm': b(h(t['m'])), 'c': sha(h(t['c'])), 'k': b(h(t['k']))})
            elif g['function'] == 'encapsulationKeyCheck' and not t['testPassed']:
                en.append({'id': f"acvp {t['tcId']}", 'ok': False, 'ek': b(h(t['ek']))})
    count = {}
    for i, g in enumerate(groups('wycheproof-mlkem-encaps.json', 'ML-KEM-768')):
        for t in g['tests']:
            ok = t['result'] == 'valid'
            count[i, ok] = count.get((i, ok), 0) + 1
            if count[i, ok] > 20:
                continue
            e = {'id': f"wycheproof {t['tcId']}", 'ok': ok, 'ek': b(h(t['ek']))}
            if ok:
                e.update(m=b(h(t['m'])), c=sha(h(t['c'])), k=b(h(t['K'])))
            en.append(e)

    # From the expanded key (ACVP) or the seed (Wycheproof). A changed c gives
    # the k listed (implicit rejection); ok false: the length must be refused.
    de = kat['mlkemDecaps'] = []
    for g in groups('acvp-mlkem-encapdecap.json', 'ML-KEM-768'):
        if g['function'] == 'decapsulation':
            for t in g['tests']:
                de.append({'id': f"acvp {t['tcId']}", 'ok': True, 'dk': b(h(t['dk'])), 'c': b(h(t['c'])), 'k': b(h(t['k']))})
    n = 0
    for g in groups('wycheproof-mlkem.json', 'ML-KEM-768'):
        for t in g['tests']:
            ok = t['result'] == 'valid'
            if len(h(t['seed'])) != 64 or (ok and n >= 40):
                continue
            n += ok
            de.append({'id': f"wycheproof {t['tcId']}", 'ok': ok, 'coins': b(h(t['seed'])), 'c': b(h(t['c'])), 'k': b(h(t.get('K')))})

    # sig as SHA-256. rnd missing = deterministic.
    sg = kat['mldsaSign'] = []
    for g in J('acvp-mldsa-siggen.json')['testGroups']:
        if g['parameterSet'] != 'ML-DSA-44' or g['signatureInterface'] != 'external' or g['preHash'] != 'pure':
            continue
        for t in g['tests']:
            if len(t['message']) > 8000:
                continue
            sg.append({'id': f"acvp {t['tcId']}", 'ok': True, 'sk': b(h(t['sk'])), 'msg': b(h(t['message'])), 'ctx': b(h(t['context'])),
                       'rnd': b(h(t.get('rnd'))), 'sig': sha(h(t['signature']))})
    for g in J('wycheproof-mldsa-sign.json')['testGroups']:
        for t in g['tests']:
            if len(g['privateSeed']) != 64 or 'msg' not in t:
                continue
            sg.append({'id': f"wycheproof {t['tcId']}", 'ok': t['result'] == 'valid', 'seed': b(h(g['privateSeed'])), 'pk': sha(h(g['publicKey'])),
                       'msg': b(h(t['msg'])), 'ctx': b(h(t.get('ctx'))), 'rnd': b(h(t.get('rnd'))), 'sig': sha(h(t['sig']))})
    for g in J('acvp-mldsa-keygen.json')['testGroups']:
        if g['parameterSet'] == 'ML-DSA-44':
            kat['mldsaKeygen'] = [{'id': f"acvp {t['tcId']}", 'seed': b(h(t['seed'])), 'pk': sha(h(t['pk'])), 'sk': sha(h(t['sk']))} for t in g['tests']]

    # Wycheproof repeats a case for many positions: at most two of each, going
    # by the comment without its numbers. Of the valid ones the first few and
    # the boundary cases (the rest are the outputs of the signing tests).
    ve, pks = kat.setdefault('mldsaVerify', []), kat.setdefault('mldsaPublicKeys', [])
    def verify(tid, pk, msg, ctx, sig, ok):
        if b(pk) not in pks:
            pks.append(b(pk))
        ve.append({'id': tid, 'ok': ok, 'pk': pks.index(b(pk)), 'msg': b(msg), 'ctx': b(ctx), 'sig': b(sig)})
    for g in J('acvp-mldsa-sigver.json')['testGroups']:
        if g['parameterSet'] == 'ML-DSA-44' and g['signatureInterface'] == 'external' and g['preHash'] == 'pure':
            for t in g['tests']:
                verify(f"acvp {t['tcId']}", h(t['pk']), h(t['message']), h(t['context']), h(t['signature']), t['testPassed'])
    n, seen = 0, {}
    for g in J('wycheproof-mldsa-verify.json')['testGroups']:
        for t in g['tests']:
            ok = t['result'] == 'valid'
            case = ok, re.sub(r'\d+', '', t.get('comment', ''))
            seen[case] = seen.get(case, 0) + 1
            if seen[case] > 2:
                continue
            n += ok
            if not ok or n <= 10 or 'BoundaryCondition' in t['flags']:
                verify(f"wycheproof {t['tcId']}", h(g['publicKey']), h(t['msg']), h(t.get('ctx')), h(t['sig']), ok)

    # draft-connolly-cfrg-xwing-kem-11, Appendix C
    text = re.sub(r'\n+[^\n]*\[Page \d+\]\n\f?\n*Internet-Draft[^\n]*\n+', '\n', raw['xwing-11.txt'].decode())
    text = text[text.rindex('Appendix C.'):]
    xw = kat['xwing'] = []
    for part in re.split(r'\nseed ', text)[1:]:
        f = {k: re.sub(r'\s', '', v) for k, v in re.findall(r'\n(sk|pk|eseed|ct|ss)((?:\s+[0-9a-f]+(?=\n))+)', '\nseed ' + part)}
        assert len(f['pk']) == 2432 and len(f['ct']) == 2240 and len(f['eseed']) == 128 and len(f['ss']) == 64, {k: len(v) for k, v in f.items()}
        xw.append({k: b(h(v)) if k in ('sk', 'eseed', 'ss') else sha(h(v)) for k, v in f.items()})
    assert len(xw) == 3

    # RFC 10073, Appendix: the ML-DSA-44 + Ed25519 vector
    text = re.sub(r'\n+Ounsworth, et al\.[^\n]*\n\f?\n*RFC 10073[^\n]*\n+', '\n', raw['rfc10073.txt'].decode())
    i = text.index('"tcId": "id-MLDSA44-Ed25519-SHA512"')
    part = text[i:text.index('"tcId"', i + 10)]
    field = lambda s, k: base64.b64decode(re.sub(r'\s', '', re.search(r'"%s":\s*"([^"]+)"' % k, s).group(1)), validate=True)
    kat['composite'] = {'m': b(field(text, 'm')), 'ctx': b(field(text, 'ctx')), **{k: b(field(part, k)) for k in ('pk', 'sk', 's', 'sWithContext')}}

    with open(os.path.join(out, 'kat.json'), 'w') as f:
        f.write('{\n' + ',\n'.join(f'{json.dumps(k)}: ' + ('[\n' + ',\n'.join(json.dumps(x) for x in v) + '\n]' if isinstance(v, list) else json.dumps(v)) for k, v in kat.items()) + '\n}\n')
    # Same format as hpke-base-vectors.json. The suite's AEAD is
    # ChaCha20-Poly1305: there is none with AES-256-GCM.
    pq = [v for v in J('hpke-pq-vectors.json') if v['mode'] == 0 and v['kem_id'] == 0x647a and v['kdf_id'] == 1]
    with open(os.path.join(out, 'hpke-pq-vectors.json'), 'w') as f:
        json.dump(pq, f)
        f.write('\n')
    print({k: len(v) for k, v in kat.items() if isinstance(v, list)}, 'hpke-pq:', len(pq))

if len(sys.argv) != 3:
    sys.exit(__doc__)
main(sys.argv[1], sys.argv[2])
