#!/usr/bin/env bash
# E2E crypto core smoke test (stage 1; docs/ARCHITECTURE.md "E2E encryption").
# Builds nothing. Checks:
#   a. both binaries, `e2e-selftest --vectors` with every file of
#      scripts/dev/e2e/:
#        hpke-base-vectors.json  RFC 9180 key schedule, seal/open and exports
#                                (cfrg; its classical KEM is not used)
#        hpke-pq-vectors.json    KEM 0x647a (draft-ietf-hpke-pq)
#        kat.json                ML-KEM-768 and ML-DSA-44 (ACVP, Wycheproof),
#                                X-Wing, the RFC 10073 composite
#        e2e-vectors.json        our own, of the suite as a whole
#      and RFC 5869 HKDF, user key derivation from s and its abk1- text,
#      RFC 8032 Ed25519, the low-order X25519 points, the layouts, and
#      what must fail: changed HPKE messages and records, one valid half of a
#      signature, a swapped public key, an old rotation generation or a
#      rotation from an earlier key, the classical suite, wrong keys, changed
#      metadata, names that are not UTF-8, small-order and non-canonical
#      Ed25519 points. Records sealed and opened by several threads.
#   b. the SHA-256 of server/dashboard/noble-pqc.js
#   c. headless Chrome with server/dashboard/e2e.js: the same files, HKDF,
#      user key derivation from s and its abk1- text, then unsigned envelopes
#      (format version 2), key records and epoch records sealed and opened both
#      ways between C++ and the browser, with the key_id-before-decapsulation
#      check and rotation and off statements signed on each side and verified
#      on the other, with statement signing keys from the user key.
#      Each side also derives the other side's tenant keys
#      from its user key. Twice: with the browser's own ML-KEM / ML-DSA (skipped
#      when it has none) and with noble-pqc.js.
#      Also the browser's own versions of what must fail, overlapping calls,
#      and what e2e.js leaves unwiped
#   Part c is skipped (exit status unaffected) when no Chrome or no Node 22+
#   is found. Set CHROME=<path> to pick a browser.
#
#   scripts/dev/e2e-smoke.sh <path to anchorbolt binary>
#   (anchorbolt-server: server/bin/anchorbolt-server or its .app bundle; $ANCHORBOLT_SERVER overrides)
#
# Works in a temp dir (honors TMPDIR). Chrome's own temp files go to
# CHROME_TMPDIR (default: a new dir under /tmp; its socket paths must be
# short). Takes about 15 seconds.
# Chrome picks its own port; SMOKE_<NAME> overrides and SMOKE_PORT_MIN / SMOKE_PORT_MAX do not apply; plain PORT etc. are ignored.
set -u

BIN=${1:-}
if [ -z "$BIN" ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary>" >&2
    exit 2
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
# The fleet server is its own project and binary: this repository's
# server/bin/anchorbolt-server (or its .app bundle), or $ANCHORBOLT_SERVER.
source "$(cd "$(dirname "$0")" && pwd)/lib/portable.sh"

SBIN=${ANCHORBOLT_SERVER:-$(ab_bin "$(cd "$(dirname "$0")/../.." && pwd)/server" anchorbolt-server)}
if [ ! -x "$SBIN" ]; then
    echo "no $SBIN: build server/ first, or set ANCHORBOLT_SERVER" >&2
    exit 2
fi
HERE=$(cd "$(dirname "$0")" && pwd)
VECTORS=()
SELFTEST_ARGS=()
for f in hpke-base-vectors hpke-pq-vectors kat e2e-vectors; do
    VECTORS+=("$HERE/e2e/$f.json")
    SELFTEST_ARGS+=(--vectors "$HERE/e2e/$f.json")
done

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-e2e.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME"
CHROME_TMP_MADE=
cleanup() {
    if [ -f "$T/browser/chrome.pid" ]; then
        ab_track_browser "$T/browser"
    fi
    ab_cleanup_children || return 1
    if [ -n "$CHROME_TMP_MADE" ]; then rm -rf "$CHROME_TMP_MADE"; fi
    return 0
}

trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

fail=0
SKIPS=0

# Both binaries carry the same E2E core.
for B in "$BIN" "$SBIN"; do
    echo "== a. C++ selftest ($(basename "$B"))"
    if TMPDIR=$T "$B" e2e-selftest ${SELFTEST_ARGS[@]+"${SELFTEST_ARGS[@]}"} > "$T/selftest.out" 2>&1; then
        tail -n 5 "$T/selftest.out"
    else
        cat "$T/selftest.out"
        echo "FAIL: e2e-selftest ($(basename "$B"))"
        fail=1
    fi
    # e2e-selftest stays out of the help.
    if "$B" --help --verbose 2>&1 | grep -q e2e-selftest; then
        echo "FAIL: e2e-selftest is listed in the help of $(basename "$B")"
        fail=1
    fi
done

echo "== b. the vendored bundle"
if command -v sha256sum >/dev/null 2>&1; then SHA=(sha256sum); else SHA=(shasum -a 256); fi   # macOS
if ! (cd "$HERE/../../server/dashboard" && ${SHA[@]+"${SHA[@]}"} -c noble-pqc.js.sha256); then
    echo "FAIL: server/dashboard/noble-pqc.js is not the file that was reviewed (scripts/dev/e2e/build-noble.sh)"
    fail=1
fi

echo "== c. browser (server/dashboard/e2e.js)"
CHROME=${CHROME:-}
if [ -z "$CHROME" ]; then
    for c in google-chrome google-chrome-stable chromium chromium-browser; do
        if command -v "$c" >/dev/null 2>&1; then CHROME=$(command -v "$c"); break; fi
    done
fi
if [ -z "$CHROME" ] && [ "$(ab_os)" = macos ]; then
    for c in "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" \
             "/Applications/Chromium.app/Contents/MacOS/Chromium"; do
        if [ -x "$c" ]; then CHROME=$c; break; fi
    done
fi
NODE_OK=
if command -v node >/dev/null 2>&1 &&
   node -e 'process.exit(typeof WebSocket === "function" ? 0 : 1)' 2>/dev/null; then
    NODE_OK=1
fi
if [ -z "$CHROME" ] || [ -z "$NODE_OK" ]; then
    echo "SKIP browser part: needs Chrome/Chromium and Node 22+; chrome='${CHROME}'"
    SKIPS=$((SKIPS + 1))
else
    if [ -z "${CHROME_TMPDIR:-}" ]; then
        CHROME_TMPDIR=$(mktemp -d /tmp/ab-e2c.XXXXXX)
        CHROME_TMP_MADE=$CHROME_TMPDIR
    fi
    mkdir -p "$CHROME_TMPDIR" "$T/browser"
    LC_ALL=C CHROME_TMPDIR=$CHROME_TMPDIR TMPDIR=$T node "$HERE/e2e/run.mjs" "$BIN" "$CHROME" "$T/browser" ${VECTORS[@]+"${VECTORS[@]}"} \
            > "$T/browser.out" 2>&1 &
    BROWSER_PID=$!; ab_track_pid "$BROWSER_PID"
    ab_wait_or_fail "$BROWSER_PID" 300
    if wait "$BROWSER_PID"; then
        grep -E "^(browser|js |cpp |cross|RESULT)" "$T/browser.out" |
            sed 's/^js SKIP: /SKIP native browser checks: /'
    else
        cat "$T/browser.out"
        echo "FAIL: browser part"
        fail=1
    fi
    NATIVE_SKIPS=$(grep -c '^js SKIP:' "$T/browser.out")
    SKIPS=$((SKIPS + NATIVE_SKIPS))
fi

if [ $fail = 0 ]; then
    echo "e2e-smoke: PASS ($SKIPS skipped)"
    cleanup || exit 1
    trap - EXIT
    rm -rf "$T"
else
    echo "e2e-smoke: FAIL ($SKIPS skipped; work dir kept: $T)"
fi
exit $fail
