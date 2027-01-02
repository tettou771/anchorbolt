#!/usr/bin/env bash
# Dashboard smoke test: the page, its files and its headers. A stand-in
# venue (dashboard/fake-venue.py) gives the server one app with heartbeats
# (with CPU % and memory figures), thumbnails, a status image and live frames; a second one an
# app whose health has no CPU or memory fields and refuses all four command groups. Checks:
#   a. headers: the dashboard (/) and the webhook guide (/help/notify) with
#      their Content-Security-Policy, X-Content-Type-Options,
#      Referrer-Policy, X-Frame-Options, Cross-Origin-Opener-Policy and
#      Cache-Control: no-cache; the CSS, JS and shared SVG icon they name,
#      by content hash, with their types and immutable caching; a wrong hash,
#      an unknown name and /favicon.ico are 404; a JSON route, a download,
#      an error and a venue endpoint with nosniff and the CSP that allows
#      nothing, an image with the one that lets the browser's own viewer
#      show it; an OAuth page names the same icon and keeps its own (nonce)
#      policy with img-src 'self'; the icon needs no cookie and gets the CSP
#      that allows nothing
#   b. headless Chrome (dashboard/run.mjs): the page loads and logs in with
#      an operator token, then the wall, the app's detail view (thumbnail,
#      time slider, status image, graph, CPU in the stats line and its
#      graph right after fps; neither for the app without CPU fields, live
#      view), refused command controls hidden while Live/Screenshot stay usable,
#      no tool list or call sent to the refusing app, missing caps still allowed,
#      graphs drawn by time (positions recorded from the canvas calls: gaps, uneven
#      steps, a custom value that stopped, labels in the server's zone, a whole day,
#      rows from before 0.13.0, phone width),
#      approvals and every
#      settings tab, own-name re-creation across refresh, the webhook guide,
#      an app at its daily log limit (lamp, Not ok, notice, the confirmation that
#      deletes today's log, the same by an AI client's approval; the button for
#      admin and operator, not for viewer), what a page asks while it loads (who it
#      is for first, also for a share link opened over an operator's login) and
#      that viewers and share links see a waiting AI call without its arguments
#      and without Approve or Deny, a share link that is revoked or expires while
#      its page is open (every request refused, then the login's own page),
#      remote desktop IDs and links for admin, tool names only for viewer; logout
#      (including sessions.lock held with Python flock, then released for retry), revoke
#      failures and share list failures (shares.lock held, then released for retry); a thumbnail
#      opened on its own. Zero CSP or Trusted Types violations, console
#      errors or exceptions throughout
#   Part b is skipped (exit status unaffected) when no Chrome or no Node 22+
#   is found. Set CHROME=<path> to pick a browser.
#
#   scripts/dev/dashboard-smoke.sh [path to anchorbolt-server binary]
#
# Works in a temp dir (honors TMPDIR); the server and Chrome bind free
# loopback ports (SMOKE_PORT=<n> for serve, SMOKE_CDP_PORT=<n> for Chrome). Chrome's
# own temp files go to CHROME_TMPDIR (default: a new dir under /tmp; its socket paths must be
# short). Needs python3, curl, jq. Takes about 75 seconds.
# Checked SMOKE_<NAME> overrides (empty = unset); plain PORT etc. ignored; SMOKE_PORT_MIN / SMOKE_PORT_MAX set the range (lib/ports.sh).
set -u

source "$(cd "$(dirname "$0")" && pwd)/lib/portable.sh"
source "$(cd "$(dirname "$0")" && pwd)/lib/proto.sh"

SBIN=${1:-${ANCHORBOLT_SERVER:-$(ab_bin "$(cd "$(dirname "$0")/../.." && pwd)/server" anchorbolt-server)}}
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

source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT CDP_PORT BOOT_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-dash.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME"
DATA=$T/data
URL=http://127.0.0.1:$PORT
APP=smoke-app
APP3=smoke-full    # sends more log than serve stores in a day
APP2=smoke-nocpu   # no CPU or memory fields; all four command groups refused

SERVE_PID=
VENUE_PID=
VENUE2_PID=
VENUE3_PID=
CHROME_TMP_MADE=
FAILS=0
SKIPS=0
# A process's start time (run.mjs records Chrome's the same way): stop a PID
# only while it is still the process this script started.
pstart() {
    if [ -r "/proc/$1/stat" ]; then sed 's/^.*) //' "/proc/$1/stat" | awk '{print $20}'
    # macOS has no /proc; match run.mjs's trimmed ps start time.
    else ps -o lstart= -p "$1" 2>/dev/null | sed 's/^ *//; s/ *$//'; fi
}
stop_own() {  # $1 = PID, $2 = its start time as recorded
    [ -n "$1" ] && [ -n "$2" ] && [ "$(pstart "$1")" = "$2" ] && kill "$1" 2>/dev/null
}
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

"$SBIN" token operator new smoke --role admin --data "$DATA" | grep -oE 'op-[A-Za-z0-9]+' | head -1 > "$T/op-token"
ATOKEN=$("$SBIN" token agent new "$APP" --data "$DATA" | grep -oE 'tc-[0-9a-f]+' | head -1)
ATOKEN2=$("$SBIN" token agent new "$APP2" --data "$DATA" | grep -oE 'tc-[0-9a-f]+' | head -1)
ATOKEN3=$("$SBIN" token agent new "$APP3" --data "$DATA" | grep -oE 'tc-[0-9a-f]+' | head -1)
[ -s "$T/op-token" ] && [ -n "$ATOKEN" ] && [ -n "$ATOKEN2" ] && [ -n "$ATOKEN3" ] || { echo "token minting failed" >&2; exit 1; }

"$SBIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 --max-log-mb-per-day 1 > "$T/serve.log" 2>&1 &
SERVE_PID=$!; ab_track_pid "$SERVE_PID"
SERVE_START=$(pstart "$SERVE_PID")
# The server that answers must be this one: still running (a failed bind
# exits), and it knows the operator token just minted into this data dir.
ours() {
    kill -0 "$SERVE_PID" 2>/dev/null &&
        [ "$(curl -s --max-time 2 -o /dev/null -w '%{http_code}' -H 'Content-Type: application/json' \
              -d "{\"token\":\"$(cat "$T/op-token")\"}" "$URL/api/login")" = 200 ]
}
DEADLINE=$((SECONDS + 30))
while [ "$SECONDS" -lt "$DEADLINE" ]; do
    kill -0 "$SERVE_PID" 2>/dev/null || break
    ours && break
    sleep 0.1
done
ours || { echo "serve did not start within 30 s, or another server answers on $PORT; see $T/serve.log:" >&2; tail -5 "$T/serve.log" >&2; exit 1; }
python3 -I "$HERE/dashboard/fake-venue.py" "$URL" "$APP" "$ATOKEN" "$VER" --remote-desktop > "$T/venue.log" 2>&1 &
VENUE_PID=$!; ab_track_pid "$VENUE_PID"
VENUE_START=$(pstart "$VENUE_PID")
python3 -I "$HERE/dashboard/fake-venue.py" "$URL" "$APP2" "$ATOKEN2" "$VER" --no-cpu --no-memory --monitor-only > "$T/venue2.log" 2>&1 &
VENUE2_PID=$!; ab_track_pid "$VENUE2_PID"
VENUE2_START=$(pstart "$VENUE2_PID")
python3 -I "$HERE/dashboard/fake-venue.py" "$URL" "$APP3" "$ATOKEN3" "$VER" --logs "$T/flood" > "$T/venue3.log" 2>&1 &
VENUE3_PID=$!; ab_track_pid "$VENUE3_PID"

echo "== a. headers"
page_headers() {  # $1 = path
    req "$URL$1"
    check "$1: 200 text/html" is "$CODE $(hval content-type)" "200 text/html; charset=utf-8"
    check "$1: the page's CSP, once" is "$(hval content-security-policy) $(hcount content-security-policy)" "$PAGE_CSP 1"
    check "$1: nosniff, once" is "$(hval x-content-type-options) $(hcount x-content-type-options)" "nosniff 1"
    check "$1: Referrer-Policy" is "$(hval referrer-policy)" "no-referrer"
    check "$1: X-Frame-Options" is "$(hval x-frame-options)" "DENY"
    check "$1: Cross-Origin-Opener-Policy" is "$(hval cross-origin-opener-policy)" "same-origin"
    check "$1: Cache-Control" is "$(hval cache-control)" "no-cache"
    check "$1: no inline style or script" bash -c "! grep -qiE '<style|<script>|style=\"| on[a-z]+=\"' '$T/body'"
}
asset() {  # $1 = path, $2 = content type
    req "$URL$1"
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
check "/help/notify names its icon" grep -qE '<link rel="icon" type="image/svg\+xml" href="/assets/favicon\.[0-9a-f]{16}\.svg">' "$T/body"
ICON=$(grep -oE '/assets/favicon\.[0-9a-f]{16}\.svg' "$T/body" | head -1)
check "/help/notify names its touch icon" grep -qE '<link rel="apple-touch-icon" href="/assets/apple-touch-icon\.[0-9a-f]{16}\.png">' "$T/body"
TOUCH=$(grep -oE '/assets/apple-touch-icon\.[0-9a-f]{16}\.png' "$T/body" | head -1)
check "/help/notify names its stylesheet" grep -qE 'href="/assets/notify-help\.[0-9a-f]{16}\.css"' "$T/body"
NOTIFY_CSS=$(grep -oE '/assets/notify-help\.[0-9a-f]{16}\.css' "$T/body" | head -1)
page_headers /
check "/ names the same icon" grep -qF "<link rel=\"icon\" type=\"image/svg+xml\" href=\"$ICON\">" "$T/body"
check "/ names the same touch icon" grep -qF "<link rel=\"apple-touch-icon\" href=\"$TOUCH\">" "$T/body"
CSS=$(grep -oE '/assets/dashboard\.[0-9a-f]{16}\.css' "$T/body" | head -1)
JS=$(grep -oE '/assets/dashboard\.[0-9a-f]{16}\.js' "$T/body" | head -1)
check "/ names its CSS and JS" test -n "$CSS" -a -n "$JS"
check "/ has no {{asset:...}} left" bash -c "! grep -q '{{asset:' '$T/body'"
asset "$CSS" "text/css; charset=utf-8"
asset "$JS" "text/javascript; charset=utf-8"
asset "$NOTIFY_CSS" "text/css; charset=utf-8"
asset "$ICON" "image/svg+xml"
asset "$TOUCH" "image/png"
req "$URL/favicon.ico"
check "/favicon.ico: 404" is "$CODE" 404
req "$URL/assets/dashboard.0000000000000000.js"
check "a wrong hash: 404" is "$CODE" 404
req "$URL/assets/e2e.js"
check "a file that is not served (e2e.js): 404" is "$CODE" 404
req "$URL/assets/"
check "/assets/: 404" is "$CODE" 404
# Not pages: the CSP that allows nothing, and nosniff. Signed in where needed.
curl -s -c "$T/jar" -o /dev/null -H 'Content-Type: application/json' \
    -d "{\"token\":\"$(cat "$T/op-token")\"}" "$URL/api/login"
thumb_ready() { [ "$(curl -s --max-time 2 -o /dev/null -w '%{http_code}' -b "$T/jar" "$URL/api/thumb/$APP")" = 200 ]; }
wait_venues_ready() {  # condition, component description
    local condition=$1 what=$2 deadline=$((SECONDS + 30))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$SERVE_PID" 2>/dev/null && kill -0 "$VENUE_PID" 2>/dev/null && kill -0 "$VENUE2_PID" 2>/dev/null &&
            kill -0 "$VENUE3_PID" 2>/dev/null || break
        "$condition" && return 0
        sleep 0.2
    done
    result FAIL "precondition: $what missing within 30 s; see $T/serve.log, $T/venue.log, $T/venue2.log and $T/venue3.log"; exit 1
}
wait_venues_ready thumb_ready 'first thumbnail'
not_page() {  # $1 = text, $2 = status, $3 = content type, rest = curl arguments
    local what=$1 code=$2 type=$3 csp=$NONE_CSP csp_name="the CSP that allows nothing"; shift 3
    case $type in image/jpeg) csp=$IMAGE_CSP csp_name="the image CSP" ;; esac
    req "$@"
    check "$what: $code $type" is "$CODE $(hval content-type)" "$code $type"
    check "$what: $csp_name, once" is "$(hval content-security-policy) $(hcount content-security-policy)" "$csp 1"
    check "$what: nosniff, once" is "$(hval x-content-type-options) $(hcount x-content-type-options)" "nosniff 1"
}
not_page "JSON (/api/apps)" 200 application/json -b "$T/jar" "$URL/api/apps"
# CPU % is in the health of the app that sends it, and only there.
heartbeats_ready() {
    curl -s --max-time 2 -b "$T/jar" "$URL/api/apps" > "$T/apps.json"
    jq -e --arg a "$APP" --arg b "$APP2" '[.[] | select((.id == $a or .id == $b) and .health.app != null)] | length == 2' "$T/apps.json" >/dev/null &&
        grep -q cpuPercent "$T/apps.json"
}
wait_venues_ready heartbeats_ready 'both fake venues heartbeats'
cpu_fields() {  # $1 = app id: the CPU fields its health has, as "total thread"
    python3 -I -c 'import json, sys
h = next(a for a in json.load(open(sys.argv[1])) if a["id"] == sys.argv[2])["health"]["venue"]
print(" ".join(str(type(h.get(k)).__name__) for k in ("cpuPercent", "cpuThreadMaxPercent")))' "$T/apps.json" "$1"
}
check "/api/apps: health.venue has cpuPercent and cpuThreadMaxPercent" is "$(cpu_fields "$APP")" "float float"
check "/api/apps: no CPU fields for the app that sends none" is "$(cpu_fields "$APP2")" "NoneType NoneType"

log_full() {
    curl -s --max-time 2 -b "$T/jar" "$URL/api/apps" | jq -e --arg a "$APP3" '.[] | select(.id == $a) | .log.full' >/dev/null
}
wait_venues_ready log_full 'the third app at its daily log limit'

for tool in odd_ok int_ok normal_ok; do
    want=false
    [ "$tool" = normal_ok ] && want=true
    req --max-time 30 -b "$T/jar" -H 'Content-Type: application/json' \
        -d "{\"action\":\"call\",\"tool\":\"$tool\"}" "$URL/api/command/$APP"
    check "command $tool: HTTP 200" is "$CODE" 200
    check "command $tool: ok is boolean $want" python3 -I -c \
        'import json, sys; assert json.load(open(sys.argv[1]))["ok"] is (sys.argv[2] == "true")' "$T/body" "$want"
done
not_page "image (/api/thumb)" 200 image/jpeg -b "$T/jar" "$URL/api/thumb/$APP"
not_page "download (/api/logdownload)" 200 application/zip -b "$T/jar" "$URL/api/logdownload/$APP?range=today"
not_page "not signed in (/api/apps)" 401 text/plain "$URL/api/apps"
not_page "an asset" 200 "text/css; charset=utf-8" "$URL$CSS"
not_page "the icon without a cookie" 200 "image/svg+xml" "$URL$ICON"
not_page "the touch icon without a cookie" 200 "image/png" "$URL$TOUCH"
req "$URL/nope"
check "an unknown path: 404 with the CSP that allows nothing and nosniff" \
    is "$CODE|$(hval content-security-policy)|$(hval x-content-type-options)" "404|$NONE_CSP|nosniff"
not_page "a venue endpoint (/api/v/<app>/control)" 200 application/json \
    -H "Authorization: Bearer $ATOKEN" -H 'Content-Type: application/json' \
    -d "{$AB_PROTO_JSON,\"version\":\"$VER\",\"run\":\"curl\",\"ack\":[]}" "$URL/api/v/$APP/control"
# OAuth's pages keep their own policy (a nonce). Offered on http only for
# localhost, so asked as localhost.
req -H "Host: localhost:$PORT" "$URL/oauth/authorize"
check "an OAuth page: its own nonce CSP, once, and nosniff once" \
    is "$(hval content-security-policy | grep -c "script-src 'nonce-")|$(hcount content-security-policy)|$(hcount x-content-type-options)" "1|1|1"
check "an OAuth page: names the same icon" grep -qF "<link rel=\"icon\" type=\"image/svg+xml\" href=\"$ICON\">" "$T/body"
check "an OAuth page: names the same touch icon" grep -qF "<link rel=\"apple-touch-icon\" href=\"$TOUCH\">" "$T/body"
check "an OAuth page: CSP allows its icon" is "$(hval content-security-policy | grep -c "img-src 'self';")" 1

echo "== b. browser"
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
        CHROME_TMPDIR=$(mktemp -d /tmp/ab-dashc.XXXXXX)
        CHROME_TMP_MADE=$CHROME_TMPDIR
    fi
    mkdir -p "$CHROME_TMPDIR" "$T/browser"
    BOOT_DATA="$T/bootstrap data"
    BOOT_URL=http://127.0.0.1:$BOOT_PORT
    "$SBIN" serve --data "$BOOT_DATA" --port "$BOOT_PORT" --bind 127.0.0.1 > "$T/bootstrap-serve.log" 2>&1 &
    BOOT_PID=$!; ab_track_pid "$BOOT_PID"
    if ! ab_wait_http "$BOOT_URL/api/login/options" 30 || ! kill -0 "$BOOT_PID" 2>/dev/null; then
        result FAIL "operator-free server did not start"
        exit 1
    fi
    LC_ALL=C CDP_PORT=$CDP_PORT CHROME_TMPDIR=$CHROME_TMPDIR TMPDIR=$T node "$HERE/dashboard/run.mjs" "$URL" "$APP" "$T/op-token" "$CHROME" \
            "$T/browser" "$APP2" "$DATA" "$BOOT_URL" "$BOOT_DATA" "$SBIN" "$APP3" "$T/flood" > "$T/browser.out" 2>&1 &
    BROWSER_PID=$!; ab_track_pid "$BROWSER_PID"
    if ! ab_wait_pid "$BROWSER_PID" 300; then
        cat "$T/browser.out"
        result FAIL "browser runner timed out after 300 s; see $T/browser.out"
        exit 1
    fi
    ab_wait_or_fail "$BROWSER_PID" 1
    if wait "$BROWSER_PID"; then
        grep -vE '^PASS click ' "$T/browser.out"
    else
        cat "$T/browser.out"
        result FAIL "browser part"
    fi
fi

if [ $FAILS = 0 ]; then
    echo "dashboard-smoke: PASS ($SKIPS skipped)"
    cleanup || exit 1
    trap - EXIT
    rm -rf "$T"
else
    echo "dashboard-smoke: FAIL ($FAILS; $SKIPS skipped; work dir kept: $T)"
fi
exit $((FAILS > 0))
