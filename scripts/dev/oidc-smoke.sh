#!/usr/bin/env bash
# OpenID Connect RP smoke over loopback HTTP + a private-CA HTTPS issuer.
# scripts/dev/oidc-smoke.sh [path to anchorbolt-server binary]
# Needs python3, curl, jq, openssl. No external provider or network is needed.
# SMOKE_PORT_MIN / SMOKE_PORT_MAX and SMOKE_PORT / SMOKE_IPORT: lib/ports.sh.
# Never prints credentials, codes or tokens, including in failure diagnostics.
set +x
set -u
set -o pipefail
umask 077

# Normalize captured output from native Windows tools without hiding failures.
capture() { "$@" | tr -d '\r'; }
WINDOWS=0
case "$(capture uname -s)" in MINGW*|MSYS*|CYGWIN*) WINDOWS=1 ;; esac

DEV=$(cd "$(capture dirname "$0")" && pwd)
source "$DEV/lib/portable.sh"

SBIN=${1:-${ANCHORBOLT_SERVER:-$(ab_bin "$(cd "$DEV/../.." && pwd)/server" anchorbolt-server)}}
if [ ! -x "$SBIN" ]; then
    echo "no $SBIN: build server/ first, or give the path" >&2
    exit 2
fi
SBIN=$(cd "$(capture dirname "$SBIN")" && pwd)/$(capture basename "$SBIN")
for t in python3 curl jq openssl; do
    command -v "$t" >/dev/null || { echo "needs $t" >&2; exit 2; }
done
openssl() { MSYS2_ARG_CONV_EXCL='*' MSYS_NO_PATHCONV=1 command openssl "$@"; }
source "$DEV/lib/ports.sh"
pick_port PORT IPORT TPORT PPORT
# ports.sh captures native Python output; normalize its returned values here.
PORT=${PORT//$'\r'/} IPORT=${IPORT//$'\r'/} TPORT=${TPORT//$'\r'/} PPORT=${PPORT//$'\r'/}

T=$(capture mktemp -d "${TMPDIR:-/tmp}/ab-oidc.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
# OpenSSL receives literal arguments, so give it paths native tools can open.
if [ "$WINDOWS" = 1 ]; then T=$(capture cygpath -m "$T") || exit 2; fi
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
PROFILE_ENV=()
ISSUER_CURL=()
if [ "$WINDOWS" = 1 ]; then
    mkdir -p "$T/localappdata" "$T/appdata"
    PROFILE_ENV=("LOCALAPPDATA=$T/localappdata" "APPDATA=$T/appdata")
    ISSUER_CURL=(--ssl-revoke-best-effort)
fi
server() { env ${PROFILE_ENV[@]+"${PROFILE_ENV[@]}"} "$SBIN" "$@"; }
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home TMPDIR=$T/tmp
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME" "$TMPDIR"
# A caller's credentials must neither enable OIDC-off nor affect file tests.
unset ANCHORBOLT_OIDC_CLIENT_SECRET SERVE_ERR SSL_CERT_FILE SSL_CERT_DIR CURL_CA_BUNDLE
DATA=$T/data
URL=http://127.0.0.1:$PORT
ISSUER=https://localhost:$IPORT
PUBLIC=https://ops.example.test
REDIRECT=$PUBLIC/auth/oidc/callback
SERVE_PID=
ISSUER_PID=
TOKEN_ISSUER_PID=
SERVE_ENV=()
SYSTEM_TRUST=0
SAME_ORIGIN=0
FAILS=0
SKIPS=0
RESULTS=()
touch "$T/serve.log"

log() { echo "[$(capture date +%H:%M:%S)] $*"; }
result() {
    RESULTS+=("$1 $2"); log "$1 $2"
    [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
    [ "$1" = SKIP ] && SKIPS=$((SKIPS + 1))
    return 0
}
check() {
    local what=$1; shift
    if "$@"; then result PASS "$what"; else result FAIL "$what"; fi
}
stop_pid() {
    local pid=$1 deadline=$((SECONDS + 30))
    [ -n "$pid" ] || return 0
    kill "$pid" 2>/dev/null || true
    while kill -0 "$pid" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do sleep 0.1; done
    if kill -0 "$pid" 2>/dev/null; then kill -KILL "$pid" 2>/dev/null || true; fi
    wait "$pid" 2>/dev/null || true
}
stop_serve() { stop_pid "$SERVE_PID"; SERVE_PID=; }
stop_issuer() { stop_pid "$ISSUER_PID"; ISSUER_PID=; }
cleanup() {
    stop_serve; stop_issuer; stop_pid "$TOKEN_ISSUER_PID"
    if [ "$WINDOWS" = 0 ]; then
        ab_cleanup_children || { echo "kept $T"; return 1; }
    fi
    if [ "${KEEP:-0}" = 1 ] || [ "$FAILS" -ne 0 ] || [ "${rc:-0}" -ne 0 ]; then
        echo "kept $T"
    else
        rm -rf "$T"
    fi
}
trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
finish() {
    echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
    if [ "$FAILS" -ne 0 ]; then
        # Whitelist fixed messages; an unexpected server debug dump must never
        # turn our failure report into a dump of a secret, token or query string.
        echo 'serve log tail (values and unrecognized lines omitted):' >&2
        python3 -I - "$T/serve.log" <<'PY' >&2
import sys
markers = (
    "[oidc] discovery ok:", "[oidc] signed in", "[oidc] not a member:",
    "TLS verification failed:", "redirect refused (HTTP 302)",
    "discovery issuer mismatch", "token_endpoint is not an https URL",
    "no state cookie", "state mismatch", "token endpoint answered HTTP 400",
    "token request failed:", "nonce mismatch", "aud mismatch", "iss mismatch",
    "token expired", "iat out of range", "--oidc-issuer must be an https URL",
    "--oidc-issuer and --oidc-client-id go together",
    "OIDC needs a client secret", "OIDC needs an https --public-url",
)
with open(sys.argv[1], errors="replace") as stream:
    lines = stream.readlines()[-15:]
for line in lines:
    found = [marker for marker in markers if marker in line]
    print("; ".join(found) + " [details omitted]" if found else "[other serve output omitted]")
PY
        exit 1
    fi
    exit 0
}
fatal() {
    result FAIL "$1"
    if [ -n "${2:-}" ] && [ -f "$2" ]; then sed 's/^/  /' "$2" >&2; fi
    finish
}
is() { [ "$1" = "$2" ]; }

# Writes are atomic because the issuer reads this file on every request.
mode() { printf '%s\n' "$1" > "$T/mode.next" && mv "$T/mode.next" "$T/mode.json"; }
mark_log() { LOG_MARK=$(capture ab_stat "$T/serve.log" size); }
log_since() {
    python3 -I - "$T/serve.log" "$1" "$2" <<'PY'
import sys
with open(sys.argv[1], "rb") as stream:
    stream.seek(int(sys.argv[2]))
    found = sys.argv[3].encode() in stream.read()
sys.exit(0 if found else 1)
PY
}
await_log() {
    local offset=$1 text=$2 deadline=$((SECONDS + 15))
    while ! log_since "$offset" "$text"; do
        [ "$SECONDS" -lt "$deadline" ] || return 1
        sleep 0.05
    done
}
req() {
    # Ignore user curlrc, never follow redirects or use proxy environment vars.
    # Keep form values such as return=/settings literal under MSYS.
    : > "$T/head"; : > "$T/body"
    CODE=$(capture env MSYS2_ARG_CONV_EXCL='*' MSYS_NO_PATHCONV=1 curl -q -s --noproxy '*' --max-time 20 -o "$T/body" -D "$T/head" -w '%{http_code}' "$@")
}
header() {
    python3 -I - "$T/head" "$1" <<'PY'
import sys
with open(sys.argv[1]) as stream:
    values = [value.strip() for line in stream
              for key, sep, value in [line.partition(":")]
              if sep and key.lower() == sys.argv[2].lower()]
if len(values) != 1:
    sys.exit(1)
print(values[0])
PY
}
cookie() {  # exact name; value / state / session / expired / absent
    python3 -I - "$T/head" "$1" "$2" <<'PY'
import re
import sys
path, name, mode = sys.argv[1:]
cookies = []
with open(path) as stream:
    for line in stream:
        key, sep, value = line.partition(":")
        if not sep or key.lower() != "set-cookie":
            continue
        parts = [part.strip() for part in value.strip().split(";")]
        key, sep, value = parts[0].partition("=")
        if sep and key == name:
            attrs = {}
            for part in parts[1:]:
                attr, _, val = part.partition("=")
                attrs[attr.lower()] = val
            cookies.append((value, attrs))
if mode == "absent":
    sys.exit(0 if not cookies else 1)
if len(cookies) != 1:
    sys.exit(1)
value, attrs = cookies[0]
if mode == "value":
    print(value)
    sys.exit(0)
common = (attrs.get("path") == "/" and "httponly" in attrs and "secure" in attrs
          and attrs.get("samesite", "").lower() == "lax" and "domain" not in attrs)
if mode == "state":
    ok = bool(re.fullmatch(r"[A-Za-z0-9_-]{43}\.[A-Za-z0-9_-]+", value)) and attrs.get("max-age") == "600"
elif mode == "session":
    ok = value.startswith("os-") and attrs.get("max-age") == "2592000"
elif mode == "expired":
    ok = value == "" and attrs.get("max-age") == "0"
else:
    ok = False
sys.exit(0 if common and ok else 1)
PY
}
qparam() {
    python3 -I -c 'import sys, urllib.parse as u
v = u.parse_qs(u.urlsplit(sys.argv[1]).query).get(sys.argv[2], [])
if len(v) != 1: sys.exit(1)
print(v[0])' "$1" "$2"
}
with_query() {  # callback URL from a code and state (captured, never printed)
    python3 -I -c 'import sys, urllib.parse as u
print(sys.argv[1] + "?" + u.urlencode({"code":sys.argv[2], "state":sys.argv[3]}))' \
        "$URL/auth/oidc/callback" "$1" "$2"
}
csp_ok() {
    local csp
    csp=$(capture header Content-Security-Policy) || return 1
    [[ "$csp" == *"frame-ancestors 'none'"* && "$csp" == *"img-src 'self';"* ]]
}
privacy_headers() {
    is "$(capture header Cache-Control)" no-store && is "$(capture header Referrer-Policy)" no-referrer
}
authorization_ok() {
    is "$CODE" 302 && cookie __Host-aboidc state && privacy_headers &&
    python3 -I - "$AUTH_URL" "$ISSUER" "$REDIRECT" <<'PY'
import re
import sys
import urllib.parse as u
url, issuer, redirect = sys.argv[1:]
p = u.urlsplit(url)
q = u.parse_qs(p.query, keep_blank_values=True)
expected = {"response_type":"code", "client_id":"ab-test", "redirect_uri":redirect,
            "scope":"openid", "code_challenge_method":"S256"}
ok = url.startswith(issuer + "/authorize?") and not p.fragment
ok = ok and all(q.get(k) == [v] for k, v in expected.items())
ok = ok and all(len(q.get(k, [])) == 1 and re.fullmatch(r"[A-Za-z0-9_-]{43}", q[k][0])
                for k in ("state", "nonce", "code_challenge"))
sys.exit(0 if ok else 1)
PY
}
start_login() {
    req -G --data-urlencode "return=${1:-/settings}" "$URL/auth/oidc/login" || return 1
    AUTH_URL=$(capture header Location) || return 1
    STATE_COOKIE=$(capture cookie __Host-aboidc value) || return 1
    authorization_ok
}
authorize() {
    req ${ISSUER_CURL[@]+"${ISSUER_CURL[@]}"} --cacert "$T/ca.pem" "$AUTH_URL" || return 1
    is "$CODE" 302 || return 1
    local location
    location=$(capture header Location) || return 1
    [[ "$location" == "$REDIRECT?"* ]] || return 1
    AUTH_CODE=$(capture qparam "$location" code) || return 1
    STATE=$(capture qparam "$location" state) || return 1
    is "$STATE" "$(capture qparam "$AUTH_URL" state)" || return 1
    CALLBACK=$URL/auth/oidc/callback?${location#*\?}
}
prepare() {
    start_login "${1:-/settings}" && authorize || fatal "sign-in could not reach callback"
}
callback() {
    mark_log
    req -H "Cookie: __Host-aboidc=$STATE_COOKIE${CALLBACK_SESSION:+; __Host-abtoken=$CALLBACK_SESSION}" "$@" "$CALLBACK"
}
callback_ok() {
    is "$CODE" 302 && is "$(capture header Location)" "$1" &&
        cookie __Host-abtoken session && cookie __Host-aboidc expired && privacy_headers
}
happy() {
    local label=$1 return_path=${2:-/settings}
    prepare "$return_path"
    result PASS "$label: login redirect, state cookie and authorization request"
    result PASS "$label: provider returns code and matching state"
    callback
    check "$label: session, cleared state and safe return path" callback_ok "$return_path"
    check "$label: fresh signed-in log" await_log "$LOG_MARK" "[oidc] signed in 'alice'"
    SESSION=$(capture cookie __Host-abtoken value)
    req -H "Cookie: __Host-abtoken=$SESSION" "$URL/api/me"
    check "$label: api/me identifies alice as admin" me_ok
}
me_ok() { is "$CODE" 200 && jq -e '.name == "alice" and .role == "admin"' "$T/body" >/dev/null; }
options_on() { is "$CODE" 200 && jq -e '. == {oidc:true}' "$T/body" >/dev/null; }
options_off() { is "$CODE" 200 && jq -e '. == {oidc:false}' "$T/body" >/dev/null; }
image_refusal_ok() {
    is "$CODE" 403 && cookie __Host-abtoken absent && cookie __Host-aboidc expired && privacy_headers
}
operator_login_ok() { is "$CODE" 200 && cookie __Host-abtoken session; }
off_route_ok() { is "$CODE" 404 && cookie __Host-abtoken absent; }
refusal_ok() {
    is "$CODE" "$1" && cookie __Host-abtoken absent &&
        cookie __Host-aboidc expired && privacy_headers &&
        await_log "$LOG_MARK" "$2"
}
claim_refusal() {
    mode "$2"
    prepare
    callback
    check "$1" refusal_ok "${4:-502}" "[oidc] login refused: $3"
    mode '{}'
}

bind_alice() {
    server token operator bind-oidc alice --issuer "$ISSUER" --subject "$1" --data "$DATA" "${@:2}" \
        > "$T/bind.out" 2> "$T/bind.err"
}
unbind_count_ok() { is "$STATUS" 0 && grep -qF "unbound 'alice' (1 sessions ended)" "$T/unbind.out"; }
current_binding_refused() { is "$STATUS" 1 && grep -qF user-1 "$T/bind.err" && grep -qF -- --replace "$T/bind.err"; }
session_metadata() {
    local hash
    hash=$(printf '%s' "$SESSION" | capture python3 -I -c 'import hashlib, sys; print(hashlib.sha256(sys.stdin.buffer.read()).hexdigest())') || return 1
    jq -e --arg hash "$hash" --arg iss "$ISSUER" \
        '.[$hash] | .via == "oidc" and .iss == $iss and .sub == "user-1" and (.authTime | type == "number")' \
        "$DATA/state/sessions.json" >/dev/null
}
prefetch_refused() {
    is "$CODE" 403 && cookie __Host-aboidc absent && cookie __Host-abtoken absent &&
        await_log "$LOG_MARK" '[oidc] login refused: prefetch request'
}
start_token_issuer() {
    local deadline=$((SECONDS + 30))
    python3 -I "$DEV/oidc-fake-issuer.py" --port "$TPORT" \
        --cert "$T/self.pem" --key "$T/self.key" --issuer "$ISSUER" \
        --client-id ab-test --client-secret="$SECRET" --redirect-uri "$REDIRECT" \
        --mode-file "$T/mode.json" > "$T/token.ready" 2> "$T/token.err" &
    TOKEN_ISSUER_PID=$!
    if [ "$WINDOWS" = 0 ]; then ab_track_pid "$TOKEN_ISSUER_PID"; fi
    while kill -0 "$TOKEN_ISSUER_PID" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do
        tr -d '\r' < "$T/token.ready" | grep -qx ready && return 0
        sleep 0.1
    done
    fatal "second fake issuer did not become ready within 30 s; see $T/token.err"
}

make_certificates() {
    cat > "$T/ca.cnf" <<'EOF'
[req]
distinguished_name=dn
x509_extensions=ca
prompt=no
[dn]
CN=AnchorBolt OIDC smoke CA
[ca]
basicConstraints=critical,CA:TRUE
keyUsage=critical,keyCertSign,cRLSign
subjectKeyIdentifier=hash
EOF
    openssl req -new -x509 -newkey rsa:2048 -nodes -days 1 -sha256 \
        -config "$T/ca.cnf" -keyout "$T/ca.key" -out "$T/ca.pem" || return 1
    cat > "$T/req.cnf" <<'EOF'
[req]
distinguished_name=dn
prompt=no
[dn]
CN=localhost
EOF
    local name san serial=1
    for name in localhost wrong; do
        if [ "$name" = localhost ]; then san='DNS:localhost,IP:127.0.0.1'; else san='DNS:wrong.invalid'; fi
        # Both OpenSSL and LibreSSL read these section-less extensions by default.
        printf 'basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\nsubjectAltName=%s\n' "$san" > "$T/$name.ext"
        openssl req -new -newkey rsa:2048 -nodes -sha256 -subj "/CN=$name" \
            -config "$T/req.cnf" -keyout "$T/$name.key" -out "$T/$name.csr" || return 1
        openssl x509 -req -in "$T/$name.csr" -CA "$T/ca.pem" -CAkey "$T/ca.key" \
            -set_serial "$serial" -days 1 -sha256 -extfile "$T/$name.ext" -out "$T/$name.pem" || return 1
        serial=$((serial + 1))
    done
    cat > "$T/self.cnf" <<'EOF'
[req]
distinguished_name=dn
x509_extensions=server
prompt=no
[dn]
CN=localhost
[server]
basicConstraints=critical,CA:FALSE
keyUsage=critical,digitalSignature,keyEncipherment
extendedKeyUsage=serverAuth
subjectAltName=DNS:localhost
EOF
    openssl req -new -x509 -newkey rsa:2048 -nodes -days 1 -sha256 \
        -config "$T/self.cnf" -keyout "$T/self.key" -out "$T/self.pem"
}
start_issuer() {
    local cert=${1:-localhost} deadline
    stop_issuer
    deadline=$((SECONDS + 30))
    python3 -I "$DEV/oidc-fake-issuer.py" --port "$IPORT" \
        --cert "$T/$cert.pem" --key "$T/$cert.key" --issuer "$ISSUER" \
        --client-id ab-test --client-secret="$SECRET" --redirect-uri "$REDIRECT" \
        --mode-file "$T/mode.json" --log "$T/issuer.log" > "$T/issuer.ready" 2> "$T/issuer.err" &
    ISSUER_PID=$!
    if [ "$WINDOWS" = 0 ]; then ab_track_pid "$ISSUER_PID"; fi
    while kill -0 "$ISSUER_PID" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do
        tr -d '\r' < "$T/issuer.ready" | grep -qx ready && return 0
        sleep 0.1
    done
    fatal "fake issuer did not become ready within 30 s; see $T/issuer.err"
}
launch_serve() {  # raw options, SECRET_SOURCE=file/env/off/both
    mark_log; SERVE_MARK=$LOG_MARK
    local launch_env=(${SERVE_ENV[@]+"${SERVE_ENV[@]}"})
    if [ "$SECRET_SOURCE" = env ] || [ "$SECRET_SOURCE" = both ]; then
        launch_env+=("ANCHORBOLT_OIDC_CLIENT_SECRET=$SECRET")
    fi
    {
        # Open the combined log once; startup refusal tests need separate stderr.
        if [ -n "${SERVE_ERR:-}" ]; then exec 2>> "$SERVE_ERR"; fi
        exec env ${PROFILE_ENV[@]+"${PROFILE_ENV[@]}"} ${launch_env[@]+"${launch_env[@]}"} \
            "$SBIN" serve --data "$DATA" --bind 127.0.0.1 --port "$PORT" "$@"
    } >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!
    # The background group execs in a direct child of the main shell.
    if [ "$WINDOWS" = 0 ]; then ab_track_pid "$SERVE_PID"; fi
}
serve() {
    stop_serve
    SECRET_SOURCE=${1:-file}
    local args=(--public-url "$PUBLIC") deadline=$((SECONDS + 30))
    if [ "$SECRET_SOURCE" != off ]; then
        args+=(--oidc-issuer "$ISSUER" --oidc-client-id ab-test)
        [ "$SYSTEM_TRUST" = 1 ] || args+=(--oidc-ca-file "$T/ca.pem")
        [ "$SAME_ORIGIN" = 0 ] || args+=(--oidc-same-origin)
        [ "$SECRET_SOURCE" != file ] || args+=(--oidc-client-secret-file "$T/secret")
    fi
    launch_serve ${args[@]+"${args[@]}"}
    while kill -0 "$SERVE_PID" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do
        curl -q -s --noproxy '*' --max-time 1 -o /dev/null "$URL/api/login/options" && return 0
        sleep 0.1
    done
    fatal "serve did not become ready within 30 s; see $T/serve.log"
}
discovery_refusal() {
    local label=$1 reason=$2
    serve
    mark_log
    req "$URL/auth/oidc/login"
    check "$label" discovery_refusal_ok "$reason"
}
discovery_refusal_ok() {
    is "$CODE" 502 && cookie __Host-abtoken absent && cookie __Host-aboidc absent &&
        await_log "$LOG_MARK" "[oidc] discovery failed: $1"
}
startup_refusal() {  # label, expected message, secret source, raw options
    local label=$1 message=$2 status=0 deadline
    SECRET_SOURCE=$3; shift 3
    stop_serve
    # Startup errors must be on stderr, not merely somewhere in combined output.
    SERVE_ERR=$T/startup.err
    : > "$SERVE_ERR"
    launch_serve "$@"
    unset SERVE_ERR
    deadline=$((SECONDS + 30))
    while kill -0 "$SERVE_PID" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do sleep 0.1; done
    if kill -0 "$SERVE_PID" 2>/dev/null; then
        result FAIL "$label: process did not exit within 30 seconds; see $T/startup.err"
        stop_serve
        cat "$T/startup.err" >> "$T/serve.log"
        return
    fi
    wait "$SERVE_PID" || status=$?
    SERVE_PID=
    cat "$T/startup.err" >> "$T/serve.log"
    check "$label" startup_refusal_ok "$status" "$message"
}
startup_refusal_ok() { is "$1" 1 && grep -qF -- "$2" "$T/startup.err"; }
secret_absent() {
    python3 -I - "$T/secret" "$T/serve.log" <<'PYLOG'
import pathlib
import sys
secret = pathlib.Path(sys.argv[1]).read_bytes().strip()
sys.exit(0 if secret and secret not in pathlib.Path(sys.argv[2]).read_bytes() else 1)
PYLOG
}
secret_absent_argv() {  # inspect argv without printing it; Linux /proc, ps elsewhere
    python3 -I - "$T/secret" "$SERVE_PID" <<'PYARGV'
import pathlib
import subprocess
import sys
secret = pathlib.Path(sys.argv[1]).read_bytes().strip()
try:
    cmdline = pathlib.Path("/proc", sys.argv[2], "cmdline").read_bytes()
except FileNotFoundError:
    cmdline = subprocess.check_output(["ps", "-ww", "-p", sys.argv[2], "-o", "args="], stderr=subprocess.DEVNULL)
sys.exit(0 if secret and secret not in cmdline else 1)
PYARGV
}
check_secret() {
    check "secret absent from all serve logs ($1)" secret_absent
    if [ "$WINDOWS" = 1 ]; then
        result SKIP "argv check: no portable way to read another process's command line on Windows"
    else
        check "secret absent from $1 argv" secret_absent_argv
    fi
}

make_certificates > "$T/openssl.log" 2>&1 || fatal "test certificate generation"
result PASS "private CA, localhost, wrong-host and self-signed certificates created"
SECRET=$(capture python3 -I -c 'import secrets; print(secrets.token_urlsafe(32))') || fatal "client secret generation"
printf '%s\n' "$SECRET" > "$T/secret"
chmod 600 "$T/secret"
mode '{}'
if ! server token operator new alice --role admin --data "$DATA" > "$T/alice.token" 2> "$T/operator.err"; then
    fatal "create alice" "$T/operator.err"
fi
OP=$(capture grep -o 'op-[0-9a-f]*' "$T/alice.token")
[ -n "$OP" ] || fatal "capture alice operator token" "$T/operator.err"
if server token operator bind-oidc alice --issuer "$ISSUER" --subject user-1 --data "$DATA" \
        > "$T/bind.out" 2> "$T/bind.err"; then
    result PASS "bind alice to issuer and user-1"
else
    fatal "bind alice to issuer and user-1" "$T/bind.err"
fi
server token operator new bob --role viewer --data "$DATA" > "$T/bob.token" 2> "$T/operator.err" || fatal "create bob" "$T/operator.err"
STATUS=0
server token operator bind-oidc bob --issuer "$ISSUER" --subject user-1 --data "$DATA" \
    > "$T/bind.out" 2> "$T/bind.err" || STATUS=$?
check "same issuer/subject cannot bind to bob" is "$STATUS" 1

STATUS=0
bind_alice user-2 || STATUS=$?
check "different binding requires --replace and reports current subject" current_binding_refused
check "explicit replacement succeeds" bind_alice user-2 --replace
bind_alice user-1 --replace || fatal "restore original binding"

start_issuer
serve
happy "file secret happy path"
check "discovery success logged" await_log "$SERVE_MARK" '[oidc] discovery ok: issuer='
check "OIDC startup configuration logged" await_log "$SERVE_MARK" "[oidc] enabled: issuer=$ISSUER same-origin=off ca=$T/ca.pem"
check "OIDC session stores identity and authTime" session_metadata
OLD_SESSION=$SESSION
prepare
CALLBACK_SESSION=$OLD_SESSION callback
check "repeat sign-in issues a session" callback_ok /settings
SESSION=$(capture cookie __Host-abtoken value)
req -H "Cookie: __Host-abtoken=$OLD_SESSION" "$URL/api/me"
check "repeat sign-in ends previous session" is "$CODE" 401
STATUS=0
server token operator unbind-oidc alice --data "$DATA" > "$T/unbind.out" 2> "$T/bind.err" || STATUS=$?
check "unbind succeeds and reports session count" unbind_count_ok
req -H "Cookie: __Host-abtoken=$SESSION" "$URL/api/me"
check "unbind ends live session" is "$CODE" 401
bind_alice user-1 || fatal "rebind after unbinding"
prepare
callback
check "sign-in after rebind succeeds" callback_ok /settings
SESSION=$(capture cookie __Host-abtoken value)
check "identical rebind succeeds" bind_alice user-1
req -H "Cookie: __Host-abtoken=$SESSION" "$URL/api/me"
check "identical rebind keeps live session" me_ok
check "replacement with live session succeeds" bind_alice user-2 --replace
check "replacement reports session count" grep -qF '(1 sessions ended)' "$T/bind.out"
req -H "Cookie: __Host-abtoken=$SESSION" "$URL/api/me"
check "replacement ends live session" is "$CODE" 401
bind_alice user-1 --replace || fatal "restore binding after session replacement"
for purpose in Sec-Purpose Purpose; do
    mark_log
    req -H "$purpose: prefetch" "$URL/auth/oidc/login"
    check "$purpose prefetch login refused" prefetch_refused
    prepare
    callback -H "$purpose: prefetch"
    check "$purpose prefetch callback preserves state" prefetch_refused
    callback
    check "$purpose callback still works after prefetch" callback_ok /settings
done
req "$URL/api/login/options"
check "login options advertise OIDC" options_on

for unsafe in '//evil.example' 'https://evil.example' '/\evil'; do
    prepare "$unsafe"
    callback
    check "unsafe return path becomes / ($unsafe)" callback_ok /
done

prepare
mark_log
req "$CALLBACK"
check "callback without state cookie" refusal_ok 400 '[oidc] login refused: no state cookie'
check "callback refusal CSP prevents framing and allows its icon" csp_ok
check "callback refusal names its icon" grep -qE '<link rel="icon" type="image/svg\+xml" href="/assets/favicon\.[0-9a-f]{16}\.svg">' "$T/body"
prepare
CALLBACK=$(capture with_query "$AUTH_CODE" wrong-state)
callback
check "wrong state" refusal_ok 400 '[oidc] login refused: state mismatch'

prepare
CALLBACK="$CALLBACK&state=$STATE"
callback
check "identical duplicate state refused" refusal_ok 400 '[oidc] login refused: duplicate parameter'

prepare
A_COOKIE=$STATE_COOKIE A_STATE=$STATE
prepare
B_CODE=$AUTH_CODE
# B's intact callback with A's cookie fails the state check. Keeping A's
# state but substituting only B's code reaches the provider and fails PKCE.
STATE_COOKIE=$A_COOKIE
callback
check "another login's state and code with A's cookie" refusal_ok 400 '[oidc] login refused: state mismatch'
CALLBACK=$(capture with_query "$B_CODE" "$A_STATE")
callback
check "another login's code with A's state and cookie (PKCE)" refusal_ok 502 '[oidc] login refused: token endpoint answered HTTP 400'
prepare
callback
check "callback before replay succeeds" callback_ok /settings
callback
check "replayed authorization code" refusal_ok 502 '[oidc] login refused: token endpoint answered HTTP 400'

claim_refusal "non-JSON token response refused" '{"token_content_type":"text/html"}' 'bad token response'
claim_refusal "missing token content type refused" '{"token_content_type":null}' 'bad token response'
claim_refusal "wrong nonce" '{"nonce":"x"}' 'nonce mismatch'
claim_refusal "wrong audience" '{"aud":"other"}' 'aud mismatch'
claim_refusal "array audience refused" '{"aud":["ab-test"]}' 'aud mismatch'
claim_refusal "wrong issuer claim" '{"iss":"https://other.example"}' 'iss mismatch'
claim_refusal "expired ID token" '{"iat_offset":-7200,"exp_offset":-7200}' 'token expired'
claim_refusal "iat too old" '{"iat_offset":-3000}' 'iat out of range'
mode '{"sub":"user-2"}'
prepare
callback
check "unknown identity refused" refusal_ok 403 '[oidc] not a member: iss='
check "unknown identity sees not a member" grep -qF 'not a member' "$T/body"
check "not-member command uses NAME placeholder" grep -qF 'bind-oidc NAME --issuer' "$T/body"
check "not-member page directs administrators to server log" grep -qF '[oidc] not a member:' "$T/body"
mode '{}'
prepare
callback -H 'Sec-Fetch-Dest: image'
# The shared spec defines no log text for this guard.
check "image destination refused with no session" image_refusal_ok

SYSTEM_TRUST=1
discovery_refusal "system trust refuses test CA" 'TLS verification failed:'
SERVE_ENV=("SSL_CERT_FILE=$T/ca.pem" "CURL_CA_BUNDLE=$T/ca.pem")
discovery_refusal "TLS environment ignored (acceptance means serve's environment can change trust)" 'TLS verification failed:'
SERVE_ENV=()
SYSTEM_TRUST=0
start_token_issuer
mode "{\"token_endpoint\":\"https://localhost:$TPORT/token\"}"
serve
prepare
callback
check "token endpoint bad certificate refused after valid discovery" refusal_ok 502 '[oidc] login refused: token request failed: TLS verification failed:'
SAME_ORIGIN=1
discovery_refusal "same-origin refuses other token origin" "token_endpoint is not on the issuer's origin"
mode '{"omit_s256":true}'
discovery_refusal "same-origin requires advertised S256" 'discovery does not support S256'
mode '{}'
serve
happy "same-origin happy path"
SAME_ORIGIN=0
SERVE_ENV=("HTTPS_PROXY=http://127.0.0.1:$PPORT" "https_proxy=http://127.0.0.1:$PPORT"
           "ALL_PROXY=http://127.0.0.1:$PPORT" "all_proxy=http://127.0.0.1:$PPORT"
           "HTTP_PROXY=http://127.0.0.1:$PPORT" "http_proxy=http://127.0.0.1:$PPORT"
           "NO_PROXY=" "no_proxy=")
serve
happy "proxy environment ignored"
SERVE_ENV=()

mode '{"discovery_issuer":"https://localhost:1"}'
discovery_refusal "discovery issuer mismatch" 'discovery issuer mismatch'
mode "{\"token_endpoint\":\"http://localhost:$IPORT/token\"}"
discovery_refusal "http token endpoint refused" 'token_endpoint is not an https URL'
mode '{}'
stop_serve
start_issuer self
discovery_refusal "self-signed certificate refused" 'TLS verification failed:'
stop_serve
start_issuer wrong
discovery_refusal "trusted certificate for wrong host refused" 'TLS verification failed:'

startup_refusal "http issuer refused at startup" '--oidc-issuer must be an https URL' file \
    --public-url "$PUBLIC" --oidc-issuer "http://localhost:$IPORT" --oidc-client-id ab-test \
    --oidc-client-secret-file "$T/secret" --oidc-ca-file "$T/ca.pem"
start_issuer
mode '{"redirect_discovery":true}'
discovery_refusal "discovery redirect refused" 'redirect refused (HTTP 302)'
mode '{"redirect_token":true}'
serve
prepare
callback
check "token endpoint redirect refused" refusal_ok 502 '[oidc] login refused: token request failed: redirect refused (HTTP 302)'
mode '{}'

startup_refusal "missing CA file refused at startup" 'cannot read --oidc-ca-file' file \
    --public-url "$PUBLIC" --oidc-issuer "$ISSUER" --oidc-client-id ab-test \
    --oidc-client-secret-file "$T/secret" --oidc-ca-file "$T/missing.pem"

startup_refusal "empty CA file refused at startup" 'cannot read --oidc-ca-file' file \
    --public-url "$PUBLIC" --oidc-issuer "$ISSUER" --oidc-client-id ab-test \
    --oidc-client-secret-file "$T/secret" --oidc-ca-file ''

startup_refusal "issuer without client id" '--oidc-issuer and --oidc-client-id go together' file \
    --public-url "$PUBLIC" --oidc-issuer "$ISSUER" --oidc-client-secret-file "$T/secret"
startup_refusal "missing client secret" 'OIDC needs a client secret (--oidc-client-secret-file or ANCHORBOLT_OIDC_CLIENT_SECRET)' off \
    --public-url "$PUBLIC" --oidc-issuer "$ISSUER" --oidc-client-id ab-test
startup_refusal "http public URL refused" 'OIDC needs an https --public-url' file \
    --public-url "http://127.0.0.1:$PORT" --oidc-issuer "$ISSUER" --oidc-client-id ab-test --oidc-client-secret-file "$T/secret"
# The spec gives no exact ambiguity message: require both source names.
startup_refusal "ambiguous secret sources refused" '--oidc-client-secret-file' both \
    --public-url "$PUBLIC" --oidc-issuer "$ISSUER" --oidc-client-id ab-test --oidc-client-secret-file "$T/secret"
check "ambiguous-secret diagnostic names the environment variable" grep -qF ANCHORBOLT_OIDC_CLIENT_SECRET "$T/startup.err"

serve env
happy "environment secret happy path"
check_secret environment-mode
serve
check_secret file-mode
LOGIN_BODY=$(capture jq -nc --arg token "$OP" '{token:$token}')
req -H 'Content-Type: application/json' -d "$LOGIN_BODY" "$URL/api/login"
check "operator token login still works" operator_login_ok

serve off
req "$URL/auth/oidc/login"
check "OIDC-off login is 404 without a session" off_route_ok
req "$URL/auth/oidc/callback"
check "OIDC-off callback is 404 without a session" off_route_ok
req "$URL/api/login/options"
check "OIDC-off login options" options_off
check_secret OIDC-off
finish
