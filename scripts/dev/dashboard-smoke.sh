#!/usr/bin/env bash
# Dashboard smoke test: the page, its files and its headers. A stand-in
# venue (dashboard/fake-venue.py) gives the server one app with heartbeats,
# thumbnails, a status image and live frames. Checks:
#   a. headers: the dashboard (/) and the webhook guide (/help/notify) with
#      their Content-Security-Policy, X-Content-Type-Options,
#      Referrer-Policy, X-Frame-Options, Cross-Origin-Opener-Policy and
#      Cache-Control: no-cache; the CSS and JS they name, by content hash,
#      with their types and immutable caching; a wrong hash and an unknown
#      name are 404; a JSON route, a download, an error and a venue
#      endpoint with nosniff and the CSP that allows nothing, an image with
#      the one that lets the browser's own viewer show it; an OAuth page
#      keeps its own (nonce) policy
#   b. headless Chrome (dashboard/run.mjs): the page loads and logs in with
#      an operator token, then the wall, the app's detail view (thumbnail,
#      time slider, status image, graph, live view), approvals and every
#      settings tab, the webhook guide in a new tab, logout; a thumbnail
#      opened on its own. Zero CSP or Trusted Types violations, console
#      errors or exceptions throughout
#   a2. the E2E preview (serve --e2e-preview, a second server): without the
#      flag the page is unchanged and its seven files (the Worker, the
#      page's script for it, noble-pqc.js, e2e.js, the test code, two vector
#      files) are 404; with it the page differs by one script line, its CSP
#      by the trusted-types directive, the files are served by content hash,
#      the Worker's script with the Worker's own CSP, the others with the CSP
#      that allows nothing, and noble-pqc.js is the pinned bundle. In the
#      browser (dashboard/run.mjs): the page without the flag starts no
#      Worker; with it the Worker starts and passes its selftest, no other
#      Trusted Types policy can be made in the page or the Worker, the page's
#      policy makes no URL but the Worker's, and nothing is reported
#   Part b and the browser half of a2 are skipped (exit status unaffected)
#   when no Chrome or no Node 22+ is found. Set CHROME=<path> to pick a
#   browser.
#
#   scripts/dev/dashboard-smoke.sh [path to anchorbolt-server binary]
#
# Works in a temp dir (honors TMPDIR); the server binds 127.0.0.1 on a port
# in 18000-18798 (PORT=<n> to pick it), the preview server on the next one,
# Chrome's debugging port is in
# 18800-18939 (CDP_PORT=<n>). Chrome's own temp files go to
# CHROME_TMPDIR (default: a new dir under /tmp; its socket paths must be
# short). Needs python3, curl. Takes about 30 seconds.
set -u

SBIN=${1:-${ANCHORBOLT_SERVER:-$(cd "$(dirname "$0")/../.." && pwd)/server/bin/anchorbolt-server}}
if [ ! -x "$SBIN" ]; then
    echo "no $SBIN: build server/ first, or give the path" >&2
    exit 2
fi
SBIN=$(cd "$(dirname "$SBIN")" && pwd)/$(basename "$SBIN")
for t in python3 curl; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done
HERE=$(cd "$(dirname "$0")" && pwd)
VER=$("$SBIN" --version | awk '{print $2}')

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-dash.XXXXXX")
T=$(cd "$T" && pwd)
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME"
DATA=$T/data
PORT=${PORT:-$((18000 + RANDOM % 400 * 2))}
URL=http://127.0.0.1:$PORT
APP=smoke-app

PURL=http://127.0.0.1:$((PORT + 1))   # serve --e2e-preview
SERVE_PID=
PSERVE_PID=
VENUE_PID=
CHROME_TMP_MADE=
FAILS=0
# A process's start time (run.mjs records Chrome's the same way): stop a PID
# only while it is still the process this script started.
pstart() {
    if [ -r "/proc/$1/stat" ]; then sed 's/^.*) //' "/proc/$1/stat" | awk '{print $20}'
    else ps -o lstart= -p "$1" 2>/dev/null | sed 's/^ *//; s/ *$//'; fi
}
stop_own() {  # $1 = PID, $2 = its start time as recorded
    [ -n "$1" ] && [ -n "$2" ] && [ "$(pstart "$1")" = "$2" ] && kill "$1" 2>/dev/null
}
cleanup() {
    stop_own "$VENUE_PID" "${VENUE_START:-}"
    stop_own "$SERVE_PID" "${SERVE_START:-}"
    stop_own "$PSERVE_PID" "${PSERVE_START:-}"
    if [ -f "$T/browser/chrome.pid" ] && [ -f "$T/browser/chrome.start" ]; then
        stop_own "$(cat "$T/browser/chrome.pid")" "$(cat "$T/browser/chrome.start")"
    fi
    [ -n "$CHROME_TMP_MADE" ] && rm -rf "$CHROME_TMP_MADE"
    wait 2>/dev/null
}
trap cleanup EXIT
trap 'exit 130' INT TERM

result() {  # $1 = PASS/FAIL, $2 = text
    echo "$1 $2"
    [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
    return 0
}
check() {  # $1 = text, rest = command; PASS when it succeeds
    local what=$1; shift
    if "$@"; then result PASS "$what"; else result FAIL "$what"; fi
}
# One request: CODE, and the reply in $T/body and $T/head (no CR).
req() {
    CODE=$(curl -s -o "$T/body" -D "$T/head.raw" -w '%{http_code}' "$@")
    tr -d '\r' < "$T/head.raw" > "$T/head"
}
# The value of a header in $T/head, and how many times it is there.
hval() { grep -i "^$1: " "$T/head" | head -1 | sed 's/^[^:]*: //'; }
hcount() { grep -ci "^$1: " "$T/head"; }
is() { [ "$1" = "$2" ]; }

PAGE_CSP="default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' blob: data:; connect-src 'self'; worker-src 'self'; frame-ancestors 'none'; base-uri 'none'; form-action 'self'; require-trusted-types-for 'script'"
NONE_CSP="default-src 'none'; frame-ancestors 'none'"
IMAGE_CSP="default-src 'none'; img-src 'self'; style-src 'unsafe-inline'; frame-ancestors 'none'"
# serve --e2e-preview: the page's, and the E2E Worker's own.
PREVIEW_PAGE_CSP="$PAGE_CSP; trusted-types anchorbolt-e2e-worker"
WORKER_CSP="default-src 'none'; script-src 'self'; connect-src 'self'; require-trusted-types-for 'script'; trusted-types anchorbolt-e2e-import"

"$SBIN" token operator new smoke --role admin --data "$DATA" | grep -oE 'op-[A-Za-z0-9]+' | head -1 > "$T/op-token"
ATOKEN=$("$SBIN" token agent new "$APP" --data "$DATA" | grep -oE 'tc-[0-9a-f]+' | head -1)
[ -s "$T/op-token" ] && [ -n "$ATOKEN" ] || { echo "token minting failed" >&2; exit 1; }

"$SBIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 > "$T/serve.log" 2>&1 &
SERVE_PID=$!
SERVE_START=$(pstart "$SERVE_PID")
# The server that answers must be this one: still running (a failed bind
# exits), and it knows the operator token just minted into this data dir.
ours() {
    kill -0 "$SERVE_PID" 2>/dev/null &&
        [ "$(curl -s -o /dev/null -w '%{http_code}' -H 'Content-Type: application/json' \
              -d "{\"token\":\"$(cat "$T/op-token")\"}" "$URL/api/login")" = 200 ]
}
for _ in $(seq 100); do ours && break; sleep 0.1; done
ours || { echo "serve did not start, or another server answers on $PORT:" >&2; tail -5 "$T/serve.log" >&2; exit 1; }
# The same build with the E2E preview, on a data dir of its own.
"$SBIN" serve --data "$T/data-preview" --port "$((PORT + 1))" --bind 127.0.0.1 --e2e-preview \
    > "$T/serve-preview.log" 2>&1 &
PSERVE_PID=$!
PSERVE_START=$(pstart "$PSERVE_PID")
pours() {
    kill -0 "$PSERVE_PID" 2>/dev/null && grep -q 'E2E preview' "$T/serve-preview.log" &&
        curl -s "$PURL/" | grep -q '/assets/e2e-preview\.'
}
for _ in $(seq 100); do pours && break; sleep 0.1; done
pours || { echo "serve --e2e-preview did not start, or another server answers on $((PORT + 1)):" >&2
           tail -5 "$T/serve-preview.log" >&2; exit 1; }
python3 -I "$HERE/dashboard/fake-venue.py" "$URL" "$APP" "$ATOKEN" "$VER" > "$T/venue.log" 2>&1 &
VENUE_PID=$!
VENUE_START=$(pstart "$VENUE_PID")

echo "== a. headers"
page_headers() {  # $1 = path, [$2 = server, $3 = its page CSP]
    req "${2:-$URL}$1"
    check "$1: 200 text/html" is "$CODE $(hval content-type)" "200 text/html; charset=utf-8"
    check "$1: the page's CSP, once" is "$(hval content-security-policy) $(hcount content-security-policy)" "${3:-$PAGE_CSP} 1"
    check "$1: nosniff, once" is "$(hval x-content-type-options) $(hcount x-content-type-options)" "nosniff 1"
    check "$1: Referrer-Policy" is "$(hval referrer-policy)" "no-referrer"
    check "$1: X-Frame-Options" is "$(hval x-frame-options)" "DENY"
    check "$1: Cross-Origin-Opener-Policy" is "$(hval cross-origin-opener-policy)" "same-origin"
    check "$1: Cache-Control" is "$(hval cache-control)" "no-cache"
    check "$1: no inline style or script" bash -c "! grep -qiE '<style|<script>|style=\"| on[a-z]+=\"' '$T/body'"
}
asset() {  # $1 = path, $2 = content type, [$3 = server]
    req "${3:-$URL}$1"
    check "$1: 200 $2" is "$CODE $(hval content-type)" "200 $2"
    check "$1: immutable" is "$(hval cache-control)" "public, max-age=31536000, immutable"
    check "$1: nosniff" is "$(hval x-content-type-options)" "nosniff"
    # The path names its content: the first 16 hex of the body's SHA-256.
    local want sum
    want=$(echo "$1" | sed -E 's/.*\.([0-9a-f]{16})\.[a-z]+$/\1/')
    sum=$(python3 -I -c 'import hashlib,sys; print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest()[:16])' "$T/body")
    check "$1: hash in the path is the content's" is "$sum" "$want"
}
page_headers /help/notify
check "/help/notify names its stylesheet" grep -qE 'href="/assets/notify-help\.[0-9a-f]{16}\.css"' "$T/body"
NOTIFY_CSS=$(grep -oE '/assets/notify-help\.[0-9a-f]{16}\.css' "$T/body" | head -1)
page_headers /
cp "$T/body" "$T/page.html"
CSS=$(grep -oE '/assets/dashboard\.[0-9a-f]{16}\.css' "$T/body" | head -1)
JS=$(grep -oE '/assets/dashboard\.[0-9a-f]{16}\.js' "$T/body" | head -1)
check "/ names its CSS and JS" test -n "$CSS" -a -n "$JS"
check "/ has no {{asset:...}} left" bash -c "! grep -q '{{asset:' '$T/body'"
asset "$CSS" "text/css; charset=utf-8"
asset "$JS" "text/javascript; charset=utf-8"
asset "$NOTIFY_CSS" "text/css; charset=utf-8"
req "$URL/assets/dashboard.0000000000000000.js"
check "a wrong hash: 404" is "$CODE" 404
req "$URL/assets/e2e.js"
check "a file that is not served (e2e.js): 404" is "$CODE" 404
req "$URL/assets/"
check "/assets/: 404" is "$CODE" 404
# Not pages: the CSP that allows nothing, and nosniff. Signed in where needed.
curl -s -c "$T/jar" -o /dev/null -H 'Content-Type: application/json' \
    -d "{\"token\":\"$(cat "$T/op-token")\"}" "$URL/api/login"
for _ in $(seq 50); do
    [ "$(curl -s -o /dev/null -w '%{http_code}' -b "$T/jar" "$URL/api/thumb/$APP")" = 200 ] && break
    sleep 0.2
done
not_page() {  # $1 = text, $2 = status, $3 = content type, rest = curl arguments
    local what=$1 code=$2 type=$3 csp=$NONE_CSP csp_name="the CSP that allows nothing"; shift 3
    case $type in image/jpeg) csp=$IMAGE_CSP csp_name="the image CSP" ;; esac
    req "$@"
    check "$what: $code $type" is "$CODE $(hval content-type)" "$code $type"
    check "$what: $csp_name, once" is "$(hval content-security-policy) $(hcount content-security-policy)" "$csp 1"
    check "$what: nosniff, once" is "$(hval x-content-type-options) $(hcount x-content-type-options)" "nosniff 1"
}
not_page "JSON (/api/apps)" 200 application/json -b "$T/jar" "$URL/api/apps"
not_page "image (/api/thumb)" 200 image/jpeg -b "$T/jar" "$URL/api/thumb/$APP"
not_page "download (/api/logdownload)" 200 application/zip -b "$T/jar" "$URL/api/logdownload/$APP?range=today"
not_page "not signed in (/api/apps)" 401 text/plain "$URL/api/apps"
not_page "an asset" 200 "text/css; charset=utf-8" "$URL$CSS"
req "$URL/nope"
check "an unknown path: 404 with the CSP that allows nothing and nosniff" \
    is "$CODE|$(hval content-security-policy)|$(hval x-content-type-options)" "404|$NONE_CSP|nosniff"
not_page "a venue endpoint (/api/v/<app>/control)" 200 application/json \
    -H "Authorization: Bearer $ATOKEN" -H 'Content-Type: application/json' \
    -d "{\"proto\":0,\"version\":\"$VER\",\"run\":\"curl\",\"ack\":[]}" "$URL/api/v/$APP/control"
# OAuth's pages keep their own policy (a nonce). Offered on http only for
# localhost, so asked as localhost.
req -H "Host: localhost:$PORT" "$URL/oauth/authorize"
check "an OAuth page: its own nonce CSP, once, and nosniff once" \
    is "$(hval content-security-policy | grep -c "script-src 'nonce-")|$(hcount content-security-policy)|$(hcount x-content-type-options)" "1|1|1"

echo "== a2. E2E preview (serve --e2e-preview)"
check "without it: / names no E2E script" bash -c "! grep -q 'e2e' '$T/page.html'"
page_headers / "$PURL" "$PREVIEW_PAGE_CSP"
check "with it: / is the same page and one script line more" \
    bash -c "[ \"\$(grep -c . '$T/body')\" = \$((\$(grep -c . '$T/page.html') + 1)) ] &&
             grep -v '^<script src=\"/assets/e2e-preview\.[0-9a-f]\{16\}\.js\"></script>\$' '$T/body' | cmp -s - '$T/page.html'"
PREVIEW_JS=$(grep -oE '/assets/e2e-preview\.[0-9a-f]{16}\.js' "$T/body" | head -1)
check "with it: the E2E script comes after dashboard.js" \
    bash -c "grep -n 'src=\"/assets/' '$T/body' | tail -2 | tr '\n' ' ' | grep -qE 'dashboard\.[0-9a-f]{16}\.js.*e2e-preview'"
asset "$PREVIEW_JS" "text/javascript; charset=utf-8" "$PURL"
check "$PREVIEW_JS: the CSP that allows nothing" is "$(hval content-security-policy)" "$NONE_CSP"
WORKER=$(grep -oE "/assets/e2e-worker\.[0-9a-f]{16}\.js" "$T/body" | head -1)
check "the E2E script names the Worker" test -n "$WORKER"
asset "$WORKER" "text/javascript; charset=utf-8" "$PURL"
check "$WORKER: the Worker's own CSP, once" is "$(hval content-security-policy) $(hcount content-security-policy)" "$WORKER_CSP 1"
cp "$T/head" "$T/worker-head"
PREVIEW_FILES=$(grep -oE "/assets/[a-z0-9-]+\.[0-9a-f]{16}\.(js|json)" "$T/body" | sort -u)
check "the Worker names its five files" is "$(echo "$PREVIEW_FILES" | sed -E 's/\.[0-9a-f]{16}\./ /' | tr '\n' ' ')" \
    "/assets/e2e js /assets/e2e-vectors json /assets/hpke-pq-vectors json /assets/noble-pqc js /assets/tests js "
for f in $PREVIEW_FILES; do
    case $f in *.json) type=application/json ;; *) type="text/javascript; charset=utf-8" ;; esac
    asset "$f" "$type" "$PURL"
    check "$f: the CSP that allows nothing" is "$(hval content-security-policy)" "$NONE_CSP"
    case $f in */noble-pqc.*)
        check "$f: the pinned bundle (noble-pqc.js.sha256)" \
            is "$(python3 -I -c 'import hashlib,sys; print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$T/body")" \
               "$(awk '{print $1}' "$HERE/../../server/dashboard/noble-pqc.js.sha256")" ;;
    esac
done
for f in $PREVIEW_JS $WORKER $PREVIEW_FILES; do
    req "$URL$f"
    check "without it: $f is 404" is "$CODE" 404
done

echo "== b. browser"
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
        CHROME_TMPDIR=$(mktemp -d /tmp/ab-dashc.XXXXXX)
        CHROME_TMP_MADE=$CHROME_TMPDIR
    fi
    mkdir -p "$CHROME_TMPDIR" "$T/browser"
    if CHROME_TMPDIR=$CHROME_TMPDIR TMPDIR=$T node "$HERE/dashboard/run.mjs" "$URL" "$APP" "$T/op-token" "$CHROME" \
            "$T/browser" "$PURL" > "$T/browser.out" 2>&1; then
        grep -vE '^PASS click ' "$T/browser.out"
    else
        cat "$T/browser.out"
        result FAIL "browser part"
    fi
fi

if [ $FAILS = 0 ]; then
    echo "dashboard-smoke: PASS"
    cleanup
    trap - EXIT
    rm -rf "$T"
else
    echo "dashboard-smoke: FAIL ($FAILS; work dir kept: $T)"
fi
exit $((FAILS > 0))
