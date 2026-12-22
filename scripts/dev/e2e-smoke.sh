#!/usr/bin/env bash
# E2E crypto core smoke test (stage 1; docs/ARCHITECTURE.md "E2E encryption").
# Builds nothing. Checks:
#   a. `anchorbolt e2e-selftest --vectors`: the cfrg HPKE Base-mode vectors
#      (AES-128-GCM and AES-256-GCM, 514 encryptions), RFC 8032 Ed25519, the
#      low-order X25519 points, envelope / AAD / record layouts, every 1-bit
#      change of an envelope, wrong keys, venue cert and rotation statement,
#      the venue key file (0600, reload, refusals)
#   b. headless Chrome with server/dashboard/e2e.js: the same vectors and
#      layouts, then C++ seals and the browser opens, and the browser seals
#      (and signs a venue cert and a rotation) and C++ opens: envelopes with
#      signatures, exported keys, chunk and live records with counters
#   Part b is skipped (exit status unaffected) when no Chrome or no Node 22+
#   is found. Set CHROME=<path> to pick a browser.
#
#   scripts/dev/e2e-smoke.sh <path to anchorbolt binary>
#   (anchorbolt-server: server/bin/anchorbolt-server, or $ANCHORBOLT_SERVER)
#
# Works in a temp dir (honors TMPDIR). Chrome's own temp files go to
# CHROME_TMPDIR (default: a new dir under /tmp; its socket paths must be
# short). Takes about 15 seconds.
set -u

BIN=${1:-}
if [ -z "$BIN" ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary>" >&2
    exit 2
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
# The fleet server is its own project and binary: this repository's
# server/bin/anchorbolt-server, or the one $ANCHORBOLT_SERVER names.
SBIN=${ANCHORBOLT_SERVER:-$(cd "$(dirname "$0")/../.." && pwd)/server/bin/anchorbolt-server}
if [ ! -x "$SBIN" ]; then
    echo "no $SBIN: build server/ first, or set ANCHORBOLT_SERVER" >&2
    exit 2
fi
HERE=$(cd "$(dirname "$0")" && pwd)
VECTORS=$HERE/e2e/hpke-base-vectors.json

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-e2e.XXXXXX")
T=$(cd "$T" && pwd)
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME"
CHROME_TMP_MADE=
cleanup() {
    if [ -f "$T/browser/chrome.pid" ]; then
        kill "$(cat "$T/browser/chrome.pid")" 2>/dev/null
    fi
    [ -n "$CHROME_TMP_MADE" ] && rm -rf "$CHROME_TMP_MADE"
}
trap cleanup EXIT

fail=0

# Both binaries carry the same E2E core.
for B in "$BIN" "$SBIN"; do
    echo "== a. C++ selftest ($(basename "$B"))"
    if TMPDIR=$T "$B" e2e-selftest --vectors "$VECTORS" > "$T/selftest.out" 2>&1; then
        tail -n 3 "$T/selftest.out"
    else
        cat "$T/selftest.out"
        echo "FAIL: e2e-selftest ($(basename "$B"))"
        fail=1
    fi
    # The selftest must not have made a venue key in the real state dir.
    if [ -e "$XDG_STATE_HOME/anchorbolt/venue-key.json" ]; then
        echo "FAIL: selftest ($(basename "$B")) wrote a venue key into the state dir"
        fail=1
    fi
    # e2e-selftest stays out of the help.
    if "$B" --help --verbose 2>&1 | grep -q e2e-selftest; then
        echo "FAIL: e2e-selftest is listed in the help of $(basename "$B")"
        fail=1
    fi
done

echo "== b. browser (server/dashboard/e2e.js, noble-pqc.js)"
if ! (cd "$HERE/../../server/dashboard" && sha256sum -c noble-pqc.js.sha256); then
    echo "FAIL: server/dashboard/noble-pqc.js is not the file that was reviewed (scripts/dev/e2e/build-noble.sh)"
    fail=1
fi
CHROME=${CHROME:-}
if [ -z "$CHROME" ]; then
    for c in google-chrome google-chrome-stable chromium chromium-browser; do
        if command -v "$c" >/dev/null 2>&1; then CHROME=$(command -v "$c"); break; fi
    done
fi
NODE_OK=
if command -v node >/dev/null 2>&1 &&
   node -e 'process.exit(typeof WebSocket === "function" ? 0 : 1)' 2>/dev/null; then
    NODE_OK=1
fi
if [ -z "$CHROME" ] || [ -z "$NODE_OK" ]; then
    echo "SKIP: browser part (needs Chrome/Chromium and Node 22+; chrome='${CHROME}')"
else
    if [ -z "${CHROME_TMPDIR:-}" ]; then
        CHROME_TMPDIR=$(mktemp -d /tmp/ab-e2c.XXXXXX)
        CHROME_TMP_MADE=$CHROME_TMPDIR
    fi
    mkdir -p "$CHROME_TMPDIR" "$T/browser"
    if CHROME_TMPDIR=$CHROME_TMPDIR TMPDIR=$T node "$HERE/e2e/run.mjs" "$BIN" "$CHROME" "$T/browser" "$VECTORS" \
            > "$T/browser.out" 2>&1; then
        grep -E "^(browser|js |cpp |cross|RESULT)" "$T/browser.out"
    else
        cat "$T/browser.out"
        echo "FAIL: browser part"
        fail=1
    fi
fi

if [ $fail = 0 ]; then
    echo "e2e-smoke: PASS"
    rm -rf "$T"
else
    echo "e2e-smoke: FAIL (work dir kept: $T)"
fi
exit $fail
