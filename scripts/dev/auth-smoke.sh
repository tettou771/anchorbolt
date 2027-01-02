#!/usr/bin/env bash
# Dashboard auth smoke test over real HTTP. curl plays the browser. Checks:
#   0. default sign-in, first-operator setup, venue access before registration,
#      --open transitions after CLI changes, compatibility and contradictory flags
#   a. https public URL: __Host- cookies, attributes, plain-cookie expiry,
#      exact names, duplicates, and server-side revocation of old sessions
#   b. every Dashboard route in auth-selftest --routes rejects an anonymous
#      request (the route list is never copied into this script)
#   c. no public URL: plain names, with Secure only for forwarded https
#   d. own-name replacement and open-mode bootstrap keep the browser signed in
#   e. removing config/ or the data directory keeps sign-in required
#   f. an empty sessions file at startup is moved aside and sign-in recovers
#   g. a share link's cookie beside a login: valid, sent twice, never valid,
#      revoked and expired; what each request answers, and who drops the cookie
#
#   scripts/dev/auth-smoke.sh [path to anchorbolt-server binary]
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports. Needs python3, curl, jq. Never prints token values.
# SMOKE_PORT_MIN / SMOKE_PORT_MAX set the range (lib/ports.sh).
set +x
set -u

source "$(cd "$(dirname "$0")" && pwd)/lib/portable.sh"
source "$(cd "$(dirname "$0")" && pwd)/lib/proto.sh"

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
        >> "${SERVE_LOG:-$T/serve.log}" 2>&1 &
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
cookie() {  # $1 = exact name, $2 = value / secure / plain / expired / dropped-secure / dropped-plain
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
if mode.startswith("dropped-"):   # dropped with the attributes it was set with
    if value != "" or attrs.pop("max-age", None) != "0":
        sys.exit(1)
    value, mode = "os-", mode[len("dropped-"):]
ok = (value.startswith("os-") and attrs.get("path") == "/"
      and "httponly" in attrs and "domain" not in attrs
      and ("secure" in attrs) == (mode == "secure"))
sys.exit(0 if ok else 1)
PY
}
# A share link beside a login. $1 = its cookie, $2 = the login's cookie,
# $3 = that session, $4 = secure / plain, rest = curl options. An ended share is
# refused, never answered as the login underneath, and only /api/me drops its cookie.
share_cookies() {
    local share=$1 cookie=$2 session=$3 attrs=$4 what tok id path state codes key
    shift 4
    local admin="Cookie: $cookie=$session"
    set_cookies() { grep -ci '^set-cookie:' "$T/head"; }
    new_share() {
        req -H "$admin" -H 'Content-Type: application/json' -d '{"scope":["app:none"],"days":1}' "$URL/api/admin/share/new"
        tok=$(jq -r '.token // ""' "$T/body")
        key=$(printf %s "$tok" | python3 -I -c 'import hashlib, sys; print(hashlib.sha256(sys.stdin.buffer.read()).hexdigest())')
    }
    new_share
    req "$@" -H 'Content-Type: application/json' -d "{\"token\":\"$tok\"}" "$URL/api/login"
    check "$share: a share link signs in" [ "$CODE" = 200 ]
    check "$share: set for the browser session only, $attrs" eval '[ "$(cookie "$share" value)" = "$tok" ] && ! grep -qi "^set-cookie: $share=.*max-age" "$T/head"'
    for path in "$admin; $share=$tok" "Cookie: $share=$tok"; do
        req -H "$path" "$URL/api/me"
        check "$share: a valid share link is the shared view$([ "$path" = "Cookie: $share=$tok" ] || echo ", over a login too")" \
            eval 'is "$CODE" 200 && body_is ".share == true and .role == \"viewer\"" && [ "$(set_cookies)" = 0 ]'
    done
    for what in twice garbage revoked expired; do
        case $what in
            twice) new_share; tok="$tok; $share=$tok" ;;   # a valid one, two times
            garbage) tok=sh-never-minted ;;
            revoked)
                new_share
                id=$(curl -s -H "$admin" "$URL/api/admin/shares" | jq -r --arg k "$key" '.[] | select(.id as $i | $k | startswith($i)) | .id')
                req -H "$admin" -H 'Content-Type: application/json' -d "{\"id\":\"$id\"}" "$URL/api/admin/share/revoke" ;;
            expired)
                new_share
                jq --arg k "$key" '.[$k].expires = 1' "$DATA/config/shares.json" > "$T/shares" && cat "$T/shares" > "$DATA/config/shares.json" ;;
        esac
        for state in over alone; do
            path="Cookie: $share=$tok"
            [ "$state" = alone ] || path="$admin; $share=$tok"
            codes=
            for get in /api/apps /api/approvals /api/thumb/none /api/log/none '/api/logdownload/none?range=today' \
                /api/days/none '/api/alert/none?date=2027-01-01' '/api/history/none?date=2027-01-01' \
                /api/live/none/stream /api/e2e /api/admin/operators; do
                req -H "$path" "$URL$get"; codes="$codes $CODE/$(set_cookies)"
            done
            for post in /api/approvals/decide /api/command/none /api/admin/share/new /api/my/login-code \
                /api/e2e/enable /mcp; do
                req "$@" -H "$path" -H 'Content-Type: application/json' -d '{"jsonrpc":"2.0","id":1,"method":"ping"}' "$URL$post"
                codes="$codes $CODE/$(set_cookies)"
            done
            check "$share: $what share $state a login: 401 for every request, and the cookie stays (status/cookies$codes)" \
                is "$codes" " 401/0 401/0 401/0 401/0 401/0 401/0 401/0 401/0 401/0 401/0 401/0 401/0 401/0 401/0 401/0 401/0 401/0"
            req "$@" -H "$path" "$URL/api/me"
            check "$share: $what share $state a login: /api/me is 401 and drops the cookie, $attrs" \
                eval 'is "$CODE" 401 && cookie "$share" dropped-$attrs && [ "$(set_cookies)" = 1 ]'
        done
    done
    req -H "$admin" "$URL/api/me"
    check "$share: without the cookie the login is itself again" eval 'is "$CODE" 200 && body_is ".role == \"admin\" and (has(\"share\") | not)"'
    req "$@" -X POST -H "$admin; $share=$tok" "$URL/api/share/exit"
    check "$share: leaving a share link works after it ended" eval 'is "$CODE" 200 && cookie "$share" dropped-$attrs'
    req "$@" -H "Cookie: $share=$tok" -H 'Content-Type: application/json' -d "$LOGIN_BODY" "$URL/api/login"
    check "$share: signing in works with an ended share link's cookie" is "$CODE" 200
    req -H "$admin; $share=$tok" -H "Authorization: Bearer $(jq -r .token <<< "$LOGIN_BODY")" -H 'Content-Type: application/json' \
        -d '{"jsonrpc":"2.0","id":1,"method":"ping"}' "$URL/mcp"
    check "$share: an MCP client's own token is not affected by it" is "$CODE" 200
    req -H "$admin; $cookie=$session" "$URL/api/me"
    check "$share: the login's cookie twice is no login, and is not dropped" eval 'is "$CODE" 401 && [ "$(set_cookies)" = 0 ]'
    req "$URL/api/me"
    check "$share: no cookie, nothing to drop" eval 'is "$CODE" 401 && [ "$(set_cookies)" = 0 ]'
}
login() {
    req -H 'Content-Type: application/json' -d "$LOGIN_BODY" "$@" "$URL/api/login"
    SESSION=$(cookie "$SESSION_NAME" value)
    check "login returns 200 and a session" login_ok
}
login_ok() { is "$CODE" 200 && [[ "$SESSION" == os-* ]]; }
apps() { req "$@" "$URL/api/apps"; }

log "Default: no operator, sign-in required"
DATA="$T/default data"
mkdir -p "$DATA/state"
# A locally issued pairing code is redeemable before any operator exists.
python3 -I - "$DATA/state/codes.json" <<'PYCODE'
import json, sys, time
with open(sys.argv[1], "w") as f:
    json.dump({"483201": {"kind": "pair", "subject": "paired", "expires": int(time.time()) + 600}}, f)
PYCODE
serve
apps
check "default: wall API requires sign-in" is "$CODE" 401
req "$URL/api/admin/operators"
check "default: admin API requires sign-in" is "$CODE" 401
req -H 'Content-Type: application/json' -d '{"jsonrpc":"2.0","id":1,"method":"ping"}' "$URL/mcp"
check "default: MCP requires sign-in" is "$CODE" 401
req -H 'Content-Type: application/json' -d '{"name":"anonymous","role":"admin"}' "$URL/api/admin/operator/new"
check "default: anonymous operator creation refused" is "$CODE" 401
check "refused creation leaves no operator registry" test ! -e "$DATA/config/operators.json"
req -H 'Content-Type: application/json' -d '{}' "$URL/api/admin/share/new"
check "default: anonymous share creation refused" is "$CODE" 401
req "$URL/api/login/options"
check "default: login options are public" is "$CODE" 200
check "default: setup hint says no operator exists" body_is '.operators == false'
req -H 'Host: unrecognised.invalid' "$URL/api/apps"
check "closed mode has no Host 421" is "$CODE" 401

AGENT=$("$SBIN" token agent new before-login --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
check "venue token minted without operator" test -n "$AGENT"
NOW=$(ab_date now ms)
VER=$("$SBIN" --version | awk '{print $2}')
python3 -I "$(dirname "$0")/abwire.py" frames "$T/before.frames" \
    '{'"$AB_PROTO_JSON"',"version":"'"$VER"'","spool":"before-login","from":1,"sentAt":'"$NOW"'}' \
    '{"seq":1,"at":'"$NOW"',"kind":"heartbeat"}' 'json:{"app":{"marker":"before-login"}}'
req -H "Authorization: Bearer $AGENT" -H 'Content-Type: application/vnd.anchorbolt.frames' \
    --data-binary @"$T/before.frames" "$URL/api/v/before-login/records"
check "default: records work before any operator exists" is "$CODE" 200
check "default: heartbeat is acknowledged" body_is '.ok == true and .spool == "before-login" and .seq == 1'
req -H "Authorization: Bearer $AGENT" -H 'Content-Type: application/json' \
    -d '{'"$AB_PROTO_JSON"',"version":"'"$VER"'","run":"before-login","uptime":1,"ack":[],"results":[]}' \
    "$URL/api/v/before-login/control"
check "default: control poll works before any operator exists" is "$CODE" 200
check "default: control poll returns a venue reply" body_is '.cmds == []'
req -H 'Content-Type: application/json' -d '{'"$AB_PROTO_JSON"',"code":"483201"}' "$URL/api/v/pair"
check "default: pairing code works before any operator exists" is "$CODE" 200
check "pairing returns a venue token" body_is '.ok == true and .app == "paired" and (.token | startswith("tc-"))'

COMMAND=$(grep '^anchorbolt-server token operator new <name> --role admin --data ' "$T/serve.log" | tail -1)
check "startup logs full command with quoted absolute data path" is "$COMMAND" \
    "anchorbolt-server token operator new <name> --role admin --data \"$DATA\""
mkdir -p "$T/cli"
ln -s "$SBIN" "$T/cli/anchorbolt-server"
# Run the logged line in a shell, replacing only its name placeholder.
if [ -n "$COMMAND" ] && PATH="$T/cli:$PATH" bash -c "${COMMAND/<name>/smoke}" > "$T/operator.token"
then result PASS "logged command creates the first operator"
else result FAIL "logged command could not create the first operator"; finish
fi
OP=$(grep -o 'op-[0-9a-f]*' "$T/operator.token")
LOGIN_BODY=$(jq -nc --arg token "$OP" '{token:$token}')
SESSION_NAME=abtoken
login
apps -H "Cookie: abtoken=$SESSION"
check "created operator signs in without a restart" is "$CODE" 200
req "$URL/api/login/options"
check "setup hint disappears once an operator exists" body_is 'has("operators") | not'
stop_serve

serve --open
for path in /api/apps /api/admin/operators; do
    req "$URL$path"
    check "--open with operators: $path requires sign-in" is "$CODE" 401
done
req -H 'Content-Type: application/json' -d '{"jsonrpc":"2.0","id":1,"method":"ping"}' "$URL/mcp"
check "--open with operators: MCP requires sign-in" is "$CODE" 401
req "$URL/api/login/options"
check "--open with operators: no setup hint" body_is 'has("operators") | not'
check "--open with operators logs one warning" is \
    "$(grep -Fc -- '--open: operators are registered, so a sign-in is required now. If the last operator is revoked, anyone who can reach this port becomes admin; remove --open to stay closed' "$T/serve.log")" 1
stop_serve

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
share_cookies __Host-abshare __Host-abtoken "$S4" secure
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
share_cookies abshare abtoken "$SESSION" plain
share_cookies abshare abtoken "$SESSION" secure -H 'X-Forwarded-Proto: https'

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
serve --open
apps
check "--open without operators admits the dashboard" is "$CODE" 200
req "$URL/api/admin/operators"
check "--open without operators admits admin routes" is "$CODE" 200
req -H 'Content-Type: application/json' -d '{"jsonrpc":"2.0","id":1,"method":"ping"}' "$URL/mcp"
check "--open without operators admits MCP" is "$CODE" 200
req "$URL/api/login/options"
check "open mode has no setup hint" body_is 'has("operators") | not'
req -H 'Host: unrecognised.invalid' "$URL/api/apps"
check "open mode refuses an unknown Host" is "$CODE" 421
check "open startup warning" grep -Fq -- '--open: no sign-in, anyone who can reach this port is admin (see --bind)' "$T/serve.log"
req -c "$T/bootstrap.jar" -H 'Content-Type: application/json' \
    -d '{"name":"first","role":"admin"}' "$URL/api/admin/operator/new"
check "open mode creates the first operator" is "$CODE" 200
check "first operator gets a session cookie" cookie abtoken plain
check "bootstrap reply says signed in" body_is '.signedIn == true and (.token | startswith("op-"))'
req -b "$T/bootstrap.jar" "$URL/api/me"
check "first operator is signed in" is "$CODE" 200
check "first operator has the chosen name and role" body_is '.name == "first" and .role == "admin"'
stop_serve

log "CLI operator changes while serve runs"
CREATED_NOTICE='the first operator was created: a sign-in is required from now on'
OPEN_WARNING='no operator is registered and serve runs with --open: no sign-in from now on, anyone who can reach this port is admin'
UNREADABLE_NOTICE='the operator registry cannot be read: a sign-in is required from now on'
for mode in closed open; do
    DATA=$T/transition-$mode
    SERVE_LOG=$T/transition-$mode.log
    EXPECTED=401
    if [ "$mode" = open ]; then EXPECTED=200; serve --open; else serve; fi
    apps
    check "$mode: initial anonymous access" is "$CODE" "$EXPECTED"
    "$SBIN" token operator new watcher --role admin --data "$DATA" > "$T/transition-create.token"
    check "$mode: CLI creates first operator" is "$?" 0
    apps
    check "$mode: first operator requires sign-in" is "$CODE" 401
    if [ "$mode" = open ]; then
        check "open: watcher logs first operator at NOTICE" ab_wait_until 20 \
            grep -Eq "NOTICE.*$CREATED_NOTICE" "$SERVE_LOG"
    elif ab_wait_until 12 grep -Eq "$CREATED_NOTICE|$OPEN_WARNING|$UNREADABLE_NOTICE" "$SERVE_LOG"; then
        result FAIL "closed: first operator logged a sign-in transition"
    else result PASS "closed: first operator logs no sign-in transition"
    fi
    "$SBIN" token operator revoke watcher --data "$DATA" > "$T/transition-revoke.out"
    check "$mode: CLI revokes last operator" is "$?" 0
    apps
    check "$mode: anonymous access after last revoke" is "$CODE" "$EXPECTED"
    if [ "$mode" = open ]; then
        check "open: watcher logs last revoke at WARNING" ab_wait_until 20 \
            grep -Eq "WARNING.*$OPEN_WARNING" "$SERVE_LOG"
    elif ab_wait_until 12 grep -Eq "$CREATED_NOTICE|$OPEN_WARNING|$UNREADABLE_NOTICE" "$SERVE_LOG"; then
        result FAIL "closed: last revoke logged a sign-in transition"
    else result PASS "closed: last revoke logs no sign-in transition"
    fi
    stop_serve
    if [ "$mode" = open ]; then
        check "open: first operator notice occurs once" is "$(grep -Fc "$CREATED_NOTICE" "$SERVE_LOG")" 1
        check "open: last revoke warning occurs once" is "$(grep -Fc "$OPEN_WARNING" "$SERVE_LOG")" 1
    else
        check "closed: no sign-in transition at shutdown" is \
            "$(grep -Ec "$CREATED_NOTICE|$OPEN_WARNING|$UNREADABLE_NOTICE" "$SERVE_LOG")" 0
    fi
done
unset SERVE_LOG

log "E: compatibility flag and contradictory flags"
DATA=$T/compat-data
serve --require-auth
for path in /api/apps /api/admin/operators; do
    req "$URL$path"
    check "--require-auth: $path requires sign-in" is "$CODE" 401
done
req -H 'Content-Type: application/json' -d '{"jsonrpc":"2.0","id":1,"method":"ping"}' "$URL/mcp"
check "--require-auth: MCP requires sign-in" is "$CODE" 401
req "$URL/api/login/options"
check "--require-auth: setup hint" body_is '.operators == false'
check "--require-auth adds no flag message" is "$(grep -Fc -- '--require-auth' "$T/serve.log")" 0
stop_serve
for order in open-first auth-first; do
    FLAGS=(--open --require-auth)
    if [ "$order" = auth-first ]; then FLAGS=(--require-auth --open); fi
    ab_timeout 10 "$SBIN" serve "${FLAGS[@]}" --data "$T/contradiction-$order" > "$T/contradiction.out" 2>&1
    check "$order exits 1" is "$?" 1
    check "$order exact diagnostic" is "$(cat "$T/contradiction.out")" \
        'anchorbolt-server serve: --open and --require-auth contradict each other'
    check "$order writes no data" test ! -e "$T/contradiction-$order"
done

finish
