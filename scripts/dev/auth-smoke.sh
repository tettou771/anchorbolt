#!/usr/bin/env bash
# Dashboard auth smoke test over real HTTP. curl plays the browser. Checks:
#   a. https public URL: __Host- cookies, attributes, plain-cookie expiry,
#      exact names, duplicates, and server-side revocation of old sessions
#   b. every Dashboard route in auth-selftest --routes rejects an anonymous
#      request (the route list is never copied into this script)
#   c. no public URL: plain names, with Secure only for forwarded https
#   d. own-name replacement and open-mode bootstrap keep the browser signed in
#   e. removing config/ or the data directory keeps sign-in required
#   f. an empty sessions file at startup is moved aside and sign-in recovers
#
#   scripts/dev/auth-smoke.sh [path to anchorbolt-server binary]
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports. Needs python3, curl, jq. Never prints token values.
# SMOKE_PORT_MIN / SMOKE_PORT_MAX set the range (lib/ports.sh).
set +x
set -u

source "$(cd "$(dirname "$0")" && pwd)/lib/portable.sh"

SBIN=${1:-${ANCHORBOLT_SERVER:-$(ab_bin "$(cd "$(dirname "$0")/../.." && pwd)/server" anchorbolt-server)}}
if [ ! -x "$SBIN" ]; then
    echo "no $SBIN: build server/ first, or give the path" >&2
    exit 2
fi
SBIN=$(cd "$(dirname "$SBIN")" && pwd)/$(basename "$SBIN")
for t in python3 curl jq; do
    command -v "$t" >/dev/null || { echo "needs $t" >&2; exit 2; }
done

source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-auth.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME"
DATA=$T/data
URL=http://127.0.0.1:$PORT
SERVE_PID=
FAILS=0
RESULTS=()

log() { echo "[$(date +%H:%M:%S)] $*"; }
result() {  # $1 = PASS/FAIL, $2 = text
    RESULTS+=("$1 $2"); log "$1 $2"
    [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
    return 0
}
check() {  # $1 = text, rest = command; PASS when it succeeds
    local what=$1; shift
    if "$@"; then result PASS "$what"; else result FAIL "$what"; fi
}
stop_serve() {
    if [ -n "$SERVE_PID" ]; then
        kill "$SERVE_PID" 2>/dev/null
        ab_wait_or_fail "$SERVE_PID" 20; wait "$SERVE_PID" 2>/dev/null
        SERVE_PID=
    fi
}
cleanup() {
    ab_cleanup_children || return 1
    rm -rf "$T"
}

trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
finish() {
    echo "$((${#RESULTS[@]} - FAILS)) passed, $FAILS failed"
    [ "$FAILS" -eq 0 ] && exit 0
    exit 1
}
serve() {
    "$SBIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 "$@" \
        >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!; ab_track_pid "$SERVE_PID"
    for _ in $(seq 100); do
        kill -0 "$SERVE_PID" 2>/dev/null || break
        curl -s --max-time 5 -o /dev/null "$URL/" && return 0
        sleep 0.1
    done
    result FAIL "serve did not start"
    finish
}

# One request: CODE, and the reply in $T/body and $T/head. No cookie jar:
# cookies are sent explicitly, including Secure cookies over loopback HTTP.
req() { CODE=$(curl -s --max-time 5 -o "$T/body" -D "$T/head" -w '%{http_code}' "$@"); }
is() { [ "$1" = "$2" ]; }
body_is() { jq -e "$1" "$T/body" >/dev/null 2>&1; }
cookie() {  # $1 = exact name, $2 = value / secure / plain / expired
    python3 -I - "$T/head" "$1" "$2" <<'PY'
import sys
path, name, mode = sys.argv[1:]
cookies = []
with open(path) as headers:
    for line in headers:
        key, sep, value = line.partition(":")
        if not sep or key.lower() != "set-cookie":
            continue
        parts = [p.strip() for p in value.strip().split(";")]
        key, sep, value = parts[0].partition("=")
        if sep and key == name:
            attrs = {}
            for part in parts[1:]:
                attr, _, val = part.partition("=")
                attrs[attr.lower()] = val
            cookies.append((value, attrs))
if len(cookies) != 1:
    sys.exit(1)
value, attrs = cookies[0]
if mode == "value":
    print(value)
    sys.exit(0)
if mode == "expired":
    sys.exit(0 if value == "" and attrs.get("max-age") == "0" else 1)
ok = (value.startswith("os-") and attrs.get("path") == "/"
      and "httponly" in attrs and "domain" not in attrs
      and ("secure" in attrs) == (mode == "secure"))
sys.exit(0 if ok else 1)
PY
}
login() {
    req -H 'Content-Type: application/json' -d "$LOGIN_BODY" "$@" "$URL/api/login"
    SESSION=$(cookie "$SESSION_NAME" value)
    check "login returns 200 and a session" login_ok
}
login_ok() { is "$CODE" 200 && [[ "$SESSION" == os-* ]]; }
apps() { req "$@" "$URL/api/apps"; }

OP=$("$SBIN" token operator new smoke --role admin --data "$DATA" 2> "$T/operator.err" | grep -o 'op-[0-9a-f]*')
check "admin operator created" [ -n "$OP" ]
[ -n "$OP" ] || finish
LOGIN_BODY=$(jq -nc --arg token "$OP" '{token:$token}')
if "$SBIN" auth-selftest --routes > "$T/routes" 2> "$T/routes.err"; then
    result PASS "route table read"
else
    result FAIL "route table read"
fi

log "A: https public URL"
serve --public-url https://ops.example.com
SESSION_NAME=__Host-abtoken
login
S1=$SESSION
check "https session has __Host- name, Secure, Path=/, HttpOnly, no Domain" cookie __Host-abtoken secure
check "login expires plain session" cookie abtoken expired
check "login expires plain share" cookie abshare expired
apps -H "Cookie: __Host-abtoken=$S1"
check "https session works with the current name" is "$CODE" 200
apps -H "Cookie: abtoken=$S1"
check "plain name cannot authenticate in https mode" is "$CODE" 401
for name in xabtoken x__Host-abtoken; do
    apps -H "Cookie: $name=$S1"
    check "suffix-only name $name rejected" is "$CODE" 401
done
apps -H "Cookie: __Host-abtoken=$S1; __Host-abtoken=$S1"
check "duplicate name in one Cookie header rejected" is "$CODE" 401
apps -H "Cookie: __Host-abtoken=$S1" -H "Cookie: __Host-abtoken=$S1"
check "duplicate name across Cookie headers rejected" is "$CODE" 401

login
S2=$SESSION
req -X POST -H "Cookie: abtoken=$S1" "$URL/api/logout"
check "logout with plain session succeeds" is "$CODE" 200
check "logout expires plain session" cookie abtoken expired
check "logout expires plain share" cookie abshare expired
apps -H "Cookie: __Host-abtoken=$S1"
check "logout revoked the plain-named session on the server" is "$CODE" 401
login -H "Cookie: abtoken=$S2"
S3=$SESSION
apps -H "Cookie: __Host-abtoken=$S2"
check "login revoked the plain-named session on the server" is "$CODE" 401
apps -H "Cookie: __Host-abtoken=$S3"
check "replacement session works" is "$CODE" 200

# Code login also ends an old plain-named session.
req -H "Cookie: __Host-abtoken=$S3" -H 'Content-Type: application/json' \
    -X POST "$URL/api/my/login-code"
check "login code minted" is "$CODE" 200
LOGIN_CODE=$(jq -r '.code // ""' "$T/body" 2>/dev/null)
req -H "Cookie: abtoken=$S3" -H 'Content-Type: application/json' \
    -d "$(jq -nc --arg code "$LOGIN_CODE" '{code:$code}')" "$URL/api/login/code"
check "code login succeeds" is "$CODE" 200
S4=$(cookie __Host-abtoken value)
check "code login expires plain session" cookie abtoken expired
check "code login expires plain share" cookie abshare expired
apps -H "Cookie: __Host-abtoken=$S3"
check "code login revoked the plain-named session on the server" is "$CODE" 401
apps -H "Cookie: __Host-abtoken=$S4"
check "code login session works" is "$CODE" 200

DASHBOARD_COUNT=0
while IFS=$'\t' read -r method pattern caller minrole sessiononly; do
    [ "$caller" = Dashboard ] || continue
    DASHBOARD_COUNT=$((DASHBOARD_COUNT + 1))
    path=$(python3 -I -c 'import sys
print(sys.argv[1].replace("([^/]+)", "smoke").replace("[^/]+", "x").replace(r"\.", "."))' "$pattern")
    case "$method" in
        GET) req "$URL$path" ;;
        POST) req -H 'Content-Type: application/json' -d '{}' "$URL$path" ;;
        *) result FAIL "unsupported Dashboard method $method $pattern"; continue ;;
    esac
    if [ "$CODE" = 401 ] || [ "$CODE" = 403 ]; then
        result PASS "anonymous $method $pattern -> $CODE"
    else
        result FAIL "anonymous $method $pattern ($path) -> $CODE"
    fi
done < "$T/routes"
check "Dashboard route count > 30 ($DASHBOARD_COUNT)" [ "$DASHBOARD_COUNT" -gt 30 ]
stop_serve

log "B: no public URL, same data"
serve
SESSION_NAME=abtoken
login -H 'X-Forwarded-Proto: https'
check "no public URL, forwarded https: abtoken with Secure" cookie abtoken secure
login
check "no public URL, no forwarded https: abtoken without Secure" cookie abtoken plain
apps -H "Cookie: abtoken=$SESSION"
check "plain session works with the current name" is "$CODE" 200
apps -H "Cookie: __Host-abtoken=$SESSION"
check "__Host- name cannot authenticate without public URL" is "$CODE" 401

log "B: registry disappears while signed in"
OLD_SESSION=$SESSION
registry_error() { [ "$CODE" = 500 ] || [ "$CODE" = 503 ]; }
for missing in config data; do
    if [ "$missing" = config ]; then gone=$DATA/config; else gone=$DATA; fi
    saved=$T/saved-$missing
    mv "$gone" "$saved" || { result FAIL "move $missing away"; finish; }
    for credential in anonymous session; do
        header='Cookie:'
        if [ "$credential" = session ]; then header="Cookie: abtoken=$OLD_SESSION"; fi
        for path in /api/apps /api/me; do
            req -H "$header" "$URL$path"
            check "missing $missing: $credential GET $path returns a registry error" registry_error
        done
        req -H "$header" -H 'Content-Type: application/json' \
            -d '{"text":"registry disappearance probe"}' "$URL/api/tenant/description"
        check "missing $missing: $credential change returns a registry error" registry_error
        req -H "$header" -H 'Content-Type: application/json' \
            -d '{"jsonrpc":"2.0","id":1,"method":"ping"}' "$URL/mcp"
        check "missing $missing: $credential MCP returns a registry error" registry_error
    done
    # A health flush may have recreated the path. Rename exactly, never into
    # that directory, and retry if another flush races the restoration.
    if python3 -I - "$saved" "$gone" <<'PY'
import errno, os, sys
saved, gone = sys.argv[1:]
for attempt in range(20):
    if os.path.lexists(gone):
        os.rename(gone, saved + ".recreated-" + str(attempt))
    try:
        os.rename(saved, gone)
        break
    except OSError as e:
        if e.errno not in (errno.EEXIST, errno.ENOTEMPTY):
            raise
else:
    raise RuntimeError("could not restore registry directory")
PY
    then result PASS "restored $missing"
    else result FAIL "restore $missing"; finish
    fi
    login
    apps -H "Cookie: abtoken=$SESSION"
    check "restored $missing: new session works" is "$CODE" 200
    apps -H "Cookie: abtoken=$OLD_SESSION"
    check "restored $missing: old session works" is "$CODE" 200
    req -H "Cookie: abtoken=$OLD_SESSION" "$URL/api/me"
    check "restored $missing: old session identity works" is "$CODE" 200
    apps
    check "restored $missing: anonymous request needs sign-in" is "$CODE" 401
done

log "B: sessions damaged by a power cut"
OLD_SESSION=$SESSION
stop_serve
: > "$DATA/state/sessions.json"
serve
apps -H "Cookie: abtoken=$OLD_SESSION"
check "empty sessions at startup: old session gets 401" is "$CODE" 401
check "empty sessions moved aside" test -f "$DATA/state/sessions.json.unreadable"
check "moved sessions file is empty" test ! -s "$DATA/state/sessions.json.unreadable"
check "startup log names damaged sessions and moved file" grep -Fq \
    "$DATA/state/sessions.json is not a valid JSON object; moved to $DATA/state/sessions.json.unreadable (everyone signs in again)" "$T/serve.log"
login
apps -H "Cookie: abtoken=$SESSION"
check "new session works after startup recovery" is "$CODE" 200

log "C: re-create the signed-in admin"
login -c "$T/admin.jar"
login -c "$T/other.jar"
req -b "$T/admin.jar" -c "$T/admin.jar" -H 'Content-Type: application/json' \
    -d '{"name":"smoke","role":"admin"}' "$URL/api/admin/operator/new"
check "re-create own operator returns 200" is "$CODE" 200
check "re-create returns a token and signedIn" body_is '.signedIn == true and (.token | startswith("op-"))'
NEW_OP=$(jq -r '.token // ""' "$T/body" 2>/dev/null)
check "re-create sets a session cookie" cookie abtoken plain
req -b "$T/admin.jar" "$URL/api/me"
check "requesting admin stays signed in" is "$CODE" 200
check "requesting admin keeps its name and role" body_is '.name == "smoke" and .role == "admin"'
req -b "$T/other.jar" "$URL/api/me"
check "other session of the same admin ended" is "$CODE" 401
req -H 'Content-Type: application/json' -d "$LOGIN_BODY" "$URL/api/login"
check "old operator token no longer logs in" is "$CODE" 401
LOGIN_BODY=$(jq -nc --arg token "$NEW_OP" '{token:$token}')
login -c "$T/new.jar"
stop_serve

log "D: first operator in open mode"
DATA=$T/open-data
serve
req -c "$T/bootstrap.jar" -H 'Content-Type: application/json' \
    -d '{"name":"first","role":"admin"}' "$URL/api/admin/operator/new"
check "open mode creates the first operator" is "$CODE" 200
check "first operator gets a session cookie" cookie abtoken plain
check "bootstrap reply says signed in" body_is '.signedIn == true and (.token | startswith("op-"))'
req -b "$T/bootstrap.jar" "$URL/api/me"
check "first operator is signed in" is "$CODE" 200
check "first operator has the chosen name and role" body_is '.name == "first" and .role == "admin"'
stop_serve

finish
