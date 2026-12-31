#!/usr/bin/env bash
# OAuth smoke test: an AI client connects to the fleet server's /mcp by its
# URL alone, and an operator allows it in the browser. curl plays both the
# client and the browser. Checks:
#   a. discovery: the two metadata documents, the 401 of /mcp; where OAuth is
#      not offered (plain http on another host, open mode) there is none of it
#   b. registration: what is kept, which redirect URIs are refused, body cap,
#      rate limit, client cap and the 24 h of a client without a grant
#   c. authorization: client and redirect URI first (never redirected when
#      bad), the other errors sent back with state and iss, the login on the
#      page (never a share link), escaping, headers, Allow / Deny
#   d. tokens: PKCE, single-use codes, refresh rotation with its grace, reuse
#      ends the grant, expiry, revocation, hashes only on disk
#   e. an access token is good on /mcp only: not in a cookie, not on
#      /api/login, not for approvals; role and scope follow the operator; an
#      unknown tool is answered as one
#   f. seeing and ending access: /api/ai-clients, the CLI, a revoked operator,
#      a new one with the same name, OIDC unbind/replace, an unreadable oauth.json
#   g/h. limits (shortened), --public-url, --auto-approve, open mode
#   i. an unknown client registers again; what cannot be saved is not called
#      done; one lock for operators.json; no redirect to a website without a
#      login; a lock held elsewhere does not stop the server; caps per
#      operator; a missing operators.json; names in notifications
#   j. an old refresh token after thousands of refreshes, a made-up one; saves
#      that fail; a reuse seen while nothing can be saved still ends the grant;
#      names in the log and the CLI; a wrong --data; lock files; many
#      refreshes of one token inside its grace; the cap of the access tokens;
#      no agent token for an invalid app id
#      (each refresh is flushed, so j11-j15, which have to fit many of them in
#      a grace of 3 s, use a server with its data in memory on Linux, /dev/shm;
#      on a disk a check whose refreshes did not fit is skipped)
#
#   scripts/dev/oauth-smoke.sh [path to anchorbolt-server binary]
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports. Needs python3, curl, jq. Takes about two minutes.
# Checked SMOKE_<NAME> overrides (empty = unset); plain PORT etc. ignored; SMOKE_PORT_MIN / SMOKE_PORT_MAX set the range (lib/ports.sh).
set -u

source "$(cd "$(dirname "$0")" && pwd)/lib/portable.sh"

SBIN=${1:-${ANCHORBOLT_SERVER:-$(ab_bin "$(cd "$(dirname "$0")/../.." && pwd)/server" anchorbolt-server)}}
if [ ! -x "$SBIN" ]; then
    echo "no $SBIN: build server/ first, or give the path" >&2
    exit 2
fi
SBIN=$(cd "$(dirname "$SBIN")" && pwd)/$(basename "$SBIN")
for t in python3 curl jq; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done

source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT HOOK_PORT CALLBACK_PORT ALT_CALLBACK_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-oauth.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME"
DATA=$T/data
URL=http://127.0.0.1:$PORT
OAUTH=$DATA/state/oauth.json

SERVE_PID=
HOOK_PID=
HOLD_PID=
FAILS=0
SKIPS=0
RESULTS=()

log() { echo "[$(date +%H:%M:%S)] $*"; }
result() {  # $1 = PASS/FAIL, $2 = text
    RESULTS+=("$1 $2"); log "$1 $2"
    [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
    [ "$1" = SKIP ] && SKIPS=$((SKIPS + 1))
    return 0
}
check() {  # $1 = text, rest = command; PASS when it succeeds
    local what=$1; shift
    if "$@"; then result PASS "$what"; else result FAIL "$what"; fi
}
cleanup() {
    ab_cleanup_children || return 1
    ab_data_cleanup
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}

trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

serve() {  # $1 = data dir, rest = VAR=value for its environment, then -- and options
    local data=$1; shift
    local envs=()
    while [ $# -gt 0 ] && [ "$1" != -- ]; do envs+=("$1"); shift; done
    shift
    env ${envs[@]+"${envs[@]}"} "$SBIN" serve --data "$data" --port "$PORT" --bind 127.0.0.1 "$@" \
        >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!; ab_track_pid "$SERVE_PID"
    local deadline=$((SECONDS + 60))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$SERVE_PID" 2>/dev/null || break
        curl -s --max-time 2 -o /dev/null "$URL/" && return 0
        sleep 0.1
    done
    echo "serve did not start within 60 s; see $T/serve.log:" >&2; tail -5 "$T/serve.log" >&2; exit 1
}
stop_serve() { kill "$SERVE_PID" 2>/dev/null; ab_wait_or_fail "$SERVE_PID" 20; wait "$SERVE_PID" 2>/dev/null; SERVE_PID=; }

# One request: CODE, and the reply in $T/body and $T/head.
req() { CODE=$(curl -s -o "$T/body" -D "$T/head" -w '%{http_code}' "$@"); }
pending_approval() {
    req --max-time 2 -b "$T/root" "$URL/api/approvals"
    AP=$(j '[.[] | select(.status == "pending")] | .[0].id // empty')
    [ -n "$AP" ]
}
wait_approval() {
    ab_wait_until 15 pending_approval || { result FAIL "precondition: pending approval missing within 15 s; see $T/serve.log"; exit 1; }
}
head_has() { tr -d '\r' < "$T/head" | grep -qiE "$1"; }
body_has() { grep -qF -- "$1" "$T/body"; }
is() { [ "$1" = "$2" ]; }
j() { jq -r "$1" "$T/body" 2>/dev/null; }
error_is() { is "$CODE" "$1" && is "$(j .error)" "$2"; }   # status, OAuth error
# A parameter of the URL in $1 (its query), or nothing.
qparam() { python3 -I -c 'import sys,urllib.parse as u
print((u.parse_qs(u.urlsplit(sys.argv[1]).query).get(sys.argv[2]) or [""])[0])' "$1" "$2"; }
location() { tr -d '\r' < "$T/head" | sed -n 's/^[Ll]ocation: //p'; }

VERIFIER=$(python3 -I -c 'import secrets; print(secrets.token_urlsafe(48))')
CHALLENGE=$(python3 -I -c 'import sys,hashlib,base64
print(base64.urlsafe_b64encode(hashlib.sha256(sys.argv[1].encode()).digest()).decode().rstrip("="))' "$VERIFIER")
CB=http://127.0.0.1:$CALLBACK_PORT/callback
STATE='s+t/a=t&e'

register() {  # $1 = JSON; CLIENT = the new id
    req -H 'Content-Type: application/json' -d "$1" "$URL/oauth/register"
    CLIENT=$(j '.client_id // ""')
}
authorize() {  # $1 = client, $2 = redirect_uri, rest = curl arguments (may override by hand)
    local c=$1 r=$2; shift 2
    req -G --data-urlencode "client_id=$c" --data-urlencode "redirect_uri=$r" \
        --data-urlencode "state=$STATE" "$@" "$URL/oauth/authorize"
}
GOOD=(--data-urlencode response_type=code --data-urlencode code_challenge_method=S256
      --data-urlencode "code_challenge=$CHALLENGE")
consent() {  # $1 = cookie jar, $2 = who, $3 = client, $4 = redirect_uri, $5 = access, $6 = decision
    req -b "$1" -H 'Content-Type: application/json' \
        -d "$(jq -n --arg a "$2" --arg c "$3" --arg r "$4" --arg x "$5" --arg d "${6:-allow}" --arg s "$STATE" \
              --arg ch "$CHALLENGE" --arg scope "${SCOPE:-}" \
              '{as:$a, client_id:$c, redirect_uri:$r, access:$x, decision:$d, state:$s, response_type:"code",
                code_challenge:$ch, code_challenge_method:"S256"} + (if $scope == "" then {} else {scope:$scope} end)')" \
        "$URL/oauth/consent"
}
take_code() { AC=$(qparam "$(j .redirect)" code); }
exchange() {  # $1 = code, $2 = client, $3 = redirect_uri, $4 = verifier
    req --data-urlencode grant_type=authorization_code --data-urlencode "code=$1" --data-urlencode "client_id=$2" \
        --data-urlencode "redirect_uri=$3" --data-urlencode "code_verifier=$4" "$URL/oauth/token"
}
refresh() {  # $1 = refresh token, $2 = client
    req --data-urlencode grant_type=refresh_token --data-urlencode "refresh_token=$1" \
        --data-urlencode "client_id=$2" "$URL/oauth/token"
}
take_tokens() { AT=$(j '.access_token // ""'); RT=$(j '.refresh_token // ""'); }
connect() {  # $1 = jar, $2 = who, $3 = client, $4 = access; AT and RT = the tokens
    consent "$1" "$2" "$3" "$CB" "$4"; take_code
    exchange "$AC" "$3" "$CB" "$VERIFIER"
    REFRESH_ISSUED=$(ab_date now seconds)
    take_tokens
    [ -n "$AT" ] || result FAIL "connect $2: $(cat "$T/body")"
}
mcp() {  # $1 = bearer, $2 = JSON-RPC
    req -H "Authorization: Bearer $1" -H 'Content-Type: application/json' -d "$2" "$URL/mcp"
}
PING='{"jsonrpc":"2.0","id":1,"method":"ping"}'
LISTAPPS='{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"list_apps","arguments":{}}}'
RESTART='{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"restart_app","arguments":{"app":"alpha"}}}'
mcp_ok() { mcp "$1" "$PING"; is "$CODE" 200; }
mcp_dead() { mcp "$1" "$PING"; is "$CODE" 401; }
login() {  # $1 = token, $2 = jar
    req -c "$2" -H 'Content-Type: application/json' -d "$(jq -n --arg t "$1" '{token:$t}')" "$URL/api/login"
}
new_op() { "$SBIN" token operator new "$@" --data "$DATA" | grep -o 'op-[0-9a-f]*'; }

ADMIN=$(new_op root --role admin)
OPER=$(new_op alice --role operator --scope app:alpha)
VIEW=$(new_op vera --role viewer)
"$SBIN" token agent new alpha --data "$DATA" >/dev/null
"$SBIN" token agent new beta --data "$DATA" >/dev/null
# alice is from before operators had an id.
jq 'del(.alice.id)' "$DATA/config/operators.json" > "$T/ops.json"
cp "$T/ops.json" "$DATA/config/operators.json"

log "a. discovery"
serve "$DATA" ANCHORBOLT_TEST_OAUTH_GRACE_SEC=3 --
OPS=$DATA/config/operators.json
for p in /.well-known/oauth-protected-resource /.well-known/oauth-protected-resource/mcp; do
    req "$URL$p"
    check "a1 $p" is "$CODE $(j '[.resource, .authorization_servers, .bearer_methods_supported, .scopes_supported] | tojson')" \
        "200 [\"$URL/mcp\",[\"$URL\"],[\"header\"],[\"fleet:read\",\"fleet:operate\"]]"
done
req "$URL/.well-known/oauth-authorization-server"
check "a2 authorization server metadata" is "$(jq -c '[.issuer, .authorization_endpoint, .token_endpoint,
    .registration_endpoint, .revocation_endpoint, .response_types_supported, .grant_types_supported,
    .code_challenge_methods_supported, .token_endpoint_auth_methods_supported,
    .authorization_response_iss_parameter_supported]' "$T/body")" \
    "[\"$URL\",\"$URL/oauth/authorize\",\"$URL/oauth/token\",\"$URL/oauth/register\",\"$URL/oauth/revoke\",[\"code\"],[\"authorization_code\",\"refresh_token\"],[\"S256\"],[\"none\"],true]"
check "a3 no Client ID Metadata Documents" is "$(j .client_id_metadata_document_supported)" null
req -H 'Content-Type: application/json' -d "$PING" "$URL/mcp"
check "a4 401 of /mcp names the metadata" eval \
    'is "$CODE" 401 && head_has "^www-authenticate: Bearer resource_metadata=\"$URL/.well-known/oauth-protected-resource/mcp\", scope=\"fleet:read fleet:operate\"$"'
req -X POST "$URL/mcp"
check "a5 ...also without a JSON body" is "$CODE" 401
mcp oa-nope "$PING"
check "a6 ...and invalid_token for a bad one" eval 'is "$CODE" 401 && head_has "error=\"invalid_token\""'
req -H 'Host: ops.example.com' -H 'X-Forwarded-Proto: https' "$URL/.well-known/oauth-authorization-server"
check "a7 behind an https proxy: its address" is "$(j .issuer)" https://ops.example.com
req -H 'Host: 192.0.2.7:54722' "$URL/.well-known/oauth-authorization-server"
check "a8 plain http on another host: 404" is "$CODE" 404
for p in register token revoke consent; do
    req -H 'Host: 192.0.2.7:54722' -H 'Content-Type: application/json' -d '{}' "$URL/oauth/$p"
    check "a9 plain http: /oauth/$p 404" is "$CODE" 404
done
req -H 'Host: 192.0.2.7:54722' -H 'Content-Type: application/json' -d "$PING" "$URL/mcp"
check "a10 plain http: 401 without metadata" eval 'is "$CODE" 401 && ! head_has resource_metadata'
for h in 'a.example"x' 'a.example/x' 'a@b.example' 'a.example:99999' '[::1' 'a.example:80:80'; do
    req -H "Host: $h" -H 'X-Forwarded-Proto: https' "$URL/.well-known/oauth-authorization-server"
    check "a11 Host '$h' is not used" eval 'is "$CODE" 404 || is "$CODE" 400'
done

log "b. registration"
register "$(jq -n --arg r "$CB" '{client_name:"Test <b>client</b>\u0007‮", redirect_uris:[$r, "https://app.example.com/cb?x=1"],
                                 token_endpoint_auth_method:"client_secret_basic"}')"
C1=$CLIENT
check "b1 registered as a public client" is "$CODE $(j '[.token_endpoint_auth_method, .client_secret, .client_name] | tojson')" \
    '201 ["none",null,"Test <b>client</b>"]'
bad_uri() { register "$(jq -n --arg r "$1" '{redirect_uris:[$r]}')"; error_is 400 invalid_redirect_uri; }
for r in 'http://app.example.com/cb' 'https://a.example/cb#f' 'https://user@a.example/cb' 'http://localhost@a.example/' \
         'http://localhost.a.example/' 'myapp://cb' 'javascript:alert(1)' 'https://a.example\@b.example/' \
         'https:///cb' "https://a.example/$(printf 'a%.0s' $(seq 600))"; do
    check "b2 redirect URI refused: ${r:0:40}" bad_uri "$r"
done
register '{"redirect_uris":[]}'
check "b3 none is refused" error_is 400 invalid_redirect_uri
register "$(jq -n '{redirect_uris:[range(6) | "https://a.example/\(.)"]}')"
check "b4 six are refused" error_is 400 invalid_redirect_uri
register "$(jq -n '{client_name:("x"*20000), redirect_uris:["https://a.example/"]}')"
check "b5 a body over the cap: 413" is "$CODE" 413
register "$(jq -n --arg p "$CALLBACK_PORT" --arg q "$ALT_CALLBACK_PORT" '{client_name:("n"*500), redirect_uris:["http://[::1]:\($p)/cb", "http://127.0.0.1:\($q)/callback"]}')"
check "b6 a long name is cut" is "$CODE $(j '.client_name | length')" "201 64"
C2=$CLIENT
check "b7 oauth.json is 0600" is "$(ab_stat "$OAUTH" mode)" 600

log "c. authorization"
login "$ADMIN" "$T/root"; login "$OPER" "$T/alice"; login "$VIEW" "$T/vera"
authorize oc-nope "$CB" ${GOOD[@]+"${GOOD[@]}"}
check "c1 unknown client: a page, no redirect" eval 'is "$CODE" 400 && ! head_has ^location: && head_has "content-type: text/html"'
for r in https://evil.example/cb http://127.0.0.1:$CALLBACK_PORT/other http://localhost:$CALLBACK_PORT/callback \
         "$CB?x=1" https://app.example.com/cb 'https://app.example.com:8443/cb?x=1'; do
    authorize "$C1" "$r" -b "$T/root" ${GOOD[@]+"${GOOD[@]}"}
    check "c2 unregistered redirect_uri: $r" eval 'is "$CODE" 400 && ! head_has ^location:'
done
consent "$T/root" root "$C1" https://evil.example/cb read
check "c3 ...nor by posting the consent" eval 'is "$CODE" 400 && is "$(j .redirect)" null'
authorize "$C1" http://127.0.0.1:$ALT_CALLBACK_PORT/callback -b "$T/root" ${GOOD[@]+"${GOOD[@]}"}
check "c4 a loopback URI may use another port" is "$CODE" 200
sent_back() {  # $1 = the error
    local l; l=$(location)
    is "$CODE" 302 && [[ $l == "$CB?"* ]] && is "$(qparam "$l" error)" "$1" &&
        is "$(qparam "$l" state)" "$STATE" && is "$(qparam "$l" iss)" "$URL"
}
authorize "$C1" "$CB" --data-urlencode response_type=token
check "c5 response_type: sent back with state and iss" sent_back unsupported_response_type
authorize "$C1" "$CB" --data-urlencode response_type=code
check "c6 no PKCE" sent_back invalid_request
authorize "$C1" "$CB" --data-urlencode response_type=code --data-urlencode code_challenge_method=plain \
    --data-urlencode "code_challenge=$VERIFIER"
check "c7 PKCE plain" sent_back invalid_request
authorize "$C1" "$CB" ${GOOD[@]+"${GOOD[@]}"} --data-urlencode resource=https://other.example/mcp
check "c8 another resource" sent_back invalid_target
authorize "$C1" "$CB" ${GOOD[@]+"${GOOD[@]}"} --data-urlencode scope=admin
check "c9 a scope we do not have" sent_back invalid_scope
authorize "$C1" "$CB" ${GOOD[@]+"${GOOD[@]}"} --data-urlencode scope=fleet:read --data-urlencode scope=fleet:operate
check "c10 a parameter given twice" sent_back invalid_request

authorize "$C1" "$CB" ${GOOD[@]+"${GOOD[@]}"} --data-urlencode "resource=$URL/mcp"
check "c11 not signed in: the login, no Allow" eval 'is "$CODE" 200 && body_has "operator token or 6-digit code" && ! body_has "id=\"allow\""'
check "c12 the name is escaped" eval 'body_has "Test &lt;b&gt;client&lt;/b&gt;" && ! body_has "<b>client"'
check "c13 X-Frame-Options, CSP, Referrer-Policy, no-store" eval 'head_has "^x-frame-options: DENY$" &&
    head_has "^content-security-policy:.*frame-ancestors .none." && head_has "^referrer-policy: no-referrer$" && head_has "^cache-control: no-store$"'
req -b "$T/root" -H 'Content-Type: application/json' -d '{"days":1}' "$URL/api/admin/share/new"
SHARE=$(j .token)
authorize "$C1" "$CB" ${GOOD[@]+"${GOOD[@]}"} -H "Cookie: abshare=$SHARE"
check "c14 a share link is not a login" eval 'is "$CODE" 200 && ! body_has "id=\"allow\""'
authorize "$C1" "$CB" ${GOOD[@]+"${GOOD[@]}"} -H "Cookie: abtoken=$SHARE"
check "c15 ...nor in the login cookie" eval 'is "$CODE" 200 && ! body_has "id=\"allow\""'
for c in "abshare=$SHARE" "abtoken=$SHARE" "abtoken=$ADMIN"; do
    for who in share root; do
        printf '# Netscape HTTP Cookie File\n127.0.0.1\tFALSE\t/\tFALSE\t0\t%s\t%s\n' "${c%%=*}" "${c#*=}" > "$T/forged"
        consent "$T/forged" $who "$C1" "$CB" read
        check "c16 consent refused: forged cookie as $who" is "$CODE" 401
    done
done
consent /dev/null root "$C1" "$CB" read
check "c17 consent without a login" is "$CODE" 401
req -b "$T/root" -d 'decision=allow' "$URL/oauth/consent"
check "c18 consent from a plain form" is "$CODE" 415
req -b "$T/root" -H 'Content-Type: application/json' -H 'Origin: https://evil.example' -d '{}' "$URL/oauth/consent"
check "c19 consent from another site" is "$CODE" 403
consent "$T/alice" root "$C1" "$CB" read
check "c20 signed in as someone else since: asked again" is "$CODE" 409

authorize "$C1" "$CB" -b "$T/alice" ${GOOD[@]+"${GOOD[@]}"}
check "c21 signed in: who, where, the choice" eval 'body_has "<b>alice</b> (operator)" && body_has "an app on this computer" &&
    body_has "value=\"read\" checked" && body_has "value=\"operate\"" && body_has "wait for approval"'
authorize "$C1" 'https://app.example.com/cb?x=1' -b "$T/alice" ${GOOD[@]+"${GOOD[@]}"}
check "c22 the host of a website" eval 'body_has "<b>app.example.com</b>" && ! body_has "an app on this computer"'
authorize "$C1" "$CB" -b "$T/vera" ${GOOD[@]+"${GOOD[@]}"}
check "c23 a viewer is offered read only" eval 'body_has "value=\"read\"" && ! body_has "value=\"operate\""'
consent "$T/vera" vera "$C1" "$CB" operate
check "c24 ...and cannot post more" error_is 403 access_denied
SCOPE=fleet:read consent "$T/alice" alice "$C1" "$CB" operate
check "c25 nor more than the client asked for" error_is 403 access_denied
consent "$T/alice" alice "$C1" "$CB" read deny
R=$(j .redirect)
check "c26 Deny" is "$(qparam "$R" error) $(qparam "$R" state) $(qparam "$R" iss)" "access_denied $STATE $URL"
consent "$T/alice" alice "$C1" 'https://app.example.com/cb?x=1' read
R=$(j .redirect)
check "c27 Allow: code, state and iss, the URI's own query kept" eval '[[ $R == "https://app.example.com/cb?x=1&"* ]] &&
    [[ $(qparam "$R" code) == ac-* ]] && is "$(qparam "$R" state) $(qparam "$R" iss)" "$STATE $URL"'
authorize "$C1" "$CB" -b "$T/alice" ${GOOD[@]+"${GOOD[@]}"}
check "c28 asked again every time" body_has 'id="allow"'

log "d. tokens"
consent "$T/alice" alice "$C1" "$CB" operate; take_code
exchange "$AC" "$C1" "$CB" "$VERIFIER"; take_tokens
check "d1 the code gives tokens, no-store" eval 'is "$CODE $(j "[.token_type,.expires_in,.scope]|tojson")" \
    "200 [\"Bearer\",3600,\"fleet:read fleet:operate\"]" && [[ $AT == oa-* && $RT == or-* ]] && head_has "^cache-control: no-store$"'
check "d2 the access token works on /mcp" mcp_ok "$AT"
check "d3 only hashes on disk" eval '! grep -qE "o[ar]-[0-9a-f]{8}" "$OAUTH" && ! grep -q "$AC" "$OAUTH"'
check "d4 no token in the log" eval '! grep -qE "o[ar]-[0-9a-f]{16}|ac-[0-9a-f]{16}" "$T/serve.log"'
exchange "$AC" "$C1" "$CB" "$VERIFIER"
check "d5 a code used twice: invalid_grant" error_is 400 invalid_grant
check "d6 ...and what it made is revoked" eval 'mcp_dead "$AT" && { refresh "$RT" "$C1"; error_is 400 invalid_grant; }'

consent "$T/alice" alice "$C1" "$CB" read; take_code
exchange "$AC" "$C1" "$CB" "$(printf 'w%.0s' $(seq 50))"
check "d7 a wrong PKCE verifier" error_is 400 invalid_grant
exchange "$AC" "$C1" "$CB" "$VERIFIER"
check "d8 ...ends the code" error_is 400 invalid_grant
consent "$T/alice" alice "$C1" "$CB" read; take_code
exchange "$AC" "$C1" "$CB" ""
check "d9 no PKCE verifier" error_is 400 invalid_grant
consent "$T/alice" alice "$C1" "$CB" read; take_code
exchange "$AC" "$C2" "$CB" "$VERIFIER"
check "d10 another client's code" error_is 400 invalid_grant
consent "$T/alice" alice "$C1" "$CB" read; take_code
exchange "$AC" "$C1" http://127.0.0.1:$ALT_CALLBACK_PORT/callback "$VERIFIER"
check "d11 another redirect_uri than the code's" error_is 400 invalid_grant
req --data-urlencode grant_type=password --data-urlencode "client_id=$C1" "$URL/oauth/token"
check "d12 another grant_type" error_is 400 unsupported_grant_type
req -H 'Content-Type: application/json' -d '{"grant_type":"refresh_token"}' "$URL/oauth/token"
check "d13 a JSON body" error_is 400 invalid_request
req -d 'grant_type=refresh_token&grant_type=refresh_token&client_id=x' "$URL/oauth/token"
check "d14 a parameter given twice" error_is 400 invalid_request

connect "$T/alice" alice "$C1" read
AT1=$AT RT1=$RT
refresh "$RT1" "$C2"
check "d15 a refresh token of another client" error_is 400 invalid_grant
refresh "$RT1" "$C1"; take_tokens; RT2=$RT AT2=$AT
check "d16 refresh: new tokens" eval 'is "$CODE" 200 && [ -n "$RT2" ] && [ "$RT2" != "$RT1" ] && mcp_ok "$AT2"'
refresh "$RT1" "$C1"; take_tokens; RT3=$RT
check "d17 the previous one still works in the grace" eval 'is "$CODE" 200 && mcp_ok "$AT"'
refresh "$RT2" "$C1"
check "d18 ...and so does its sibling" is "$CODE" 200
sleep 4
refresh "$RT1" "$C1"
check "d19 used again after the grace: invalid_grant" error_is 400 invalid_grant
check "d20 ...and the whole grant is gone" eval 'mcp_dead "$AT2" && mcp_dead "$AT1" && { refresh "$RT3" "$C1"; error_is 400 invalid_grant; }'
connect "$T/alice" alice "$C1" operate
req --data-urlencode "token=$RT" --data-urlencode "client_id=$C2" "$URL/oauth/revoke"
check "d21 revoke by another client: refused" eval 'is "$CODE" 400 && mcp_ok "$AT"'
req --data-urlencode "token=$RT" --data-urlencode "client_id=$C1" "$URL/oauth/revoke"
check "d22 revoke ends the grant" eval 'is "$CODE" 200 && mcp_dead "$AT"'
req --data-urlencode token=oa-nope "$URL/oauth/revoke"
check "d23 revoking an unknown token is a success" is "$CODE" 200

log "e. /mcp only"
connect "$T/alice" alice "$C1" operate
for p in /api/me /api/apps /api/approvals; do
    req -H "Cookie: abtoken=$AT" "$URL$p"
    check "e1 in a cookie, $p" is "$CODE" 401
    req -H "Authorization: Bearer $AT" "$URL$p"
    check "e2 in the header, $p" is "$CODE" 401
done
req -H "Cookie: abtoken=$AT" -H 'Content-Type: application/json' -d "$PING" "$URL/mcp"
check "e3 in a cookie, not even /mcp" is "$CODE" 401
login "$AT" "$T/ai"
check "e4 /api/login refuses it" eval 'is "$CODE" 401 && ! head_has ^set-cookie:'
login "$RT" "$T/ai"
check "e5 ...and a refresh token" is "$CODE" 401
check "e6 a refresh token is no access token" mcp_dead "$RT"
req -H "Cookie: abtoken=$AT" -X POST "$URL/api/my/login-code"
check "e7 no login code for it" is "$CODE" 401
mcp "$AT" "$LISTAPPS"
check "e8 the operator's scope: alpha, not beta" eval 'body_has alpha && ! body_has beta'
mcp "$AT" '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"no_such_tool","arguments":{}}}'
check "e8b an unknown tool is named, not taken for a bad app" \
    is "$(j '[.error.code, .error.message] | tojson')" "[-32602,\"unknown tool 'no_such_tool' (see tools/list)\"]"
mcp "$AT" '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"tail_logs","arguments":{}}}'
check "e8c a known tool without an app still says so" \
    eval 'is "$(j .result.isError)" true && body_has "missing or invalid '"'app'"' (see list_apps)"'
curl -s -o "$T/restart" -H "Authorization: Bearer $AT" -H 'Content-Type: application/json' -d "$RESTART" "$URL/mcp" &
CURL=$!; ab_track_pid "$CURL"
wait_approval
check "e9 a restart waits for approval, asked by operator and client" is \
    "$(j '.[0] | [.requestedBy, .requestedVia] | tojson')" '["alice","Test <b>client</b>"]'
check "e10 ...so in the CLI and the log" eval '"$SBIN" approvals list --data "$DATA" | grep -qF "alice (Test b client b)" &&
    grep -qF "(by alice (Test b client b))" "$T/serve.log"'
for h in "Cookie: abtoken=$AT" "Authorization: Bearer $AT"; do
    req -H "$h" -H 'Content-Type: application/json' -d "$(jq -n --arg i "$AP" '{id:$i, approve:true}')" "$URL/api/approvals/decide"
    check "e11 it cannot approve its own call (${h%%:*})" is "$CODE" 401
done
req -b "$T/root" "$URL/api/approvals"
check "e12 ...which is still pending" is "$(j '.[0].status')" pending
req -b "$T/alice" -H 'Content-Type: application/json' -d "$(jq -n --arg i "$AP" '{id:$i, approve:true}')" "$URL/api/approvals/decide"
check "e13 the operator who connected it can" is "$CODE" 200
ab_wait_or_fail "$CURL" 180; wait "$CURL"
req -b "$T/root" "$URL/api/approvals"
check "e14 ...and it is approved by them" is "$(j '.[] | select(.id == "'"$AP"'") | [.status, .decidedBy] | tojson')" '["approved","alice"]'
curl -s -o "$T/restart2" -H "Authorization: Bearer $OPER" -H 'Content-Type: application/json' -d "$RESTART" "$URL/mcp" &
CURL=$!; ab_track_pid "$CURL"
wait_approval
req -b "$T/alice" -H 'Content-Type: application/json' -d "$(jq -n --arg i "$AP" '{id:$i, approve:true}')" "$URL/api/approvals/decide"
check "e14b a request made with their operator token they cannot" body_has "another operator has to decide it"
req -b "$T/root" -H 'Content-Type: application/json' -d "$(jq -n --arg i "$AP" '{id:$i, approve:false}')" "$URL/api/approvals/decide"
check "e14c ...someone else can" is "$CODE" 200
ab_wait_or_fail "$CURL" 180; wait "$CURL"
role() { jq --arg r "$1" '.alice.role = $r' "$OPS" > "$T/ops.json" && cp "$T/ops.json" "$OPS"; }
role viewer
mcp "$AT" "$RESTART"
check "e15 the operator is a viewer now: no restart" body_has 'needs the operator role'
connect "$T/alice" alice "$C1" read
for r in operator admin; do
    role $r
    mcp "$AT" "$RESTART"
    check "e16 read only stays read only when the operator is $r" body_has 'needs the operator role'
done
role operator

log "f. seeing and ending access"
connect "$T/vera" vera "$C2" read; VAT=$AT
req -b "$T/root" "$URL/api/ai-clients"
check "f1 an admin sees all" is "$(j '[.clients[].operator] | unique | tojson')" '["alice","vera"]'
VID=$(j '.clients[] | select(.operator == "vera") | .id')
req -b "$T/alice" "$URL/api/ai-clients"
check "f2 an operator sees their own" is "$(j '[.clients[].operator] | unique | tojson')" '["alice"]'
check "f3 ...what is shown" is "$(j '.clients[0] | [.client, .redirectHost, (.created > 0), (.lastUsed > 0)] | tojson')" \
    '["Test <b>client</b>","127.0.0.1:'"$CALLBACK_PORT"'",true,true]'
revoke_ui() { req -b "$1" -H 'Content-Type: application/json' -d "$(jq -n --arg i "$2" '{id:$i}')" "$URL/api/ai-clients/revoke"; }
revoke_ui "$T/alice" "$VID"
check "f4 not someone else's" eval 'is "$CODE" 404 && mcp_ok "$VAT"'
req -H "Cookie: abshare=$SHARE" "$URL/api/ai-clients"
check "f5 a share link sees none" is "$CODE" 401
revoke_ui "$T/root" "$VID"
check "f6 an admin revokes it" eval 'is "$CODE" 200 && mcp_dead "$VAT"'
connect "$T/vera" vera "$C2" read
VID=$(req -b "$T/vera" "$URL/api/ai-clients"; j '.clients[0].id')
revoke_ui "$T/vera" "$VID"
check "f7 and everyone their own" eval 'is "$CODE" 200 && mcp_dead "$AT"'
connect "$T/vera" vera "$C2" read; VAT=$AT VRT=$RT
VID=$(req -b "$T/vera" "$URL/api/ai-clients"; j '.clients[0].id')
"$SBIN" token oauth list --data "$DATA" > "$T/list"
check "f8 token oauth list" grep -qE "^  $VID .*operator=vera  access=read" "$T/list"
check "f9 token list mentions them" eval '"$SBIN" token list --data "$DATA" | grep -q "AI clients (OAuth): .* connected"'
"$SBIN" token oauth revoke nope --data "$DATA" 2>/dev/null
check "f10 token oauth revoke of an unknown id fails" is $? 1
"$SBIN" token oauth revoke "$VID" --data "$DATA" >/dev/null
check "f11 token oauth revoke" eval 'mcp_dead "$VAT" && { refresh "$VRT" "$C2"; error_is 400 invalid_grant; }'

connect "$T/alice" alice "$C1" operate; A1=$AT
"$SBIN" token renew alice --data "$DATA" > "$T/out"
check "f12 a renewed operator keeps their clients" mcp_ok "$A1"
check "f12b and renew says so" grep -qE "^[0-9]+ AI clients? that 'alice' connected" "$T/out"
consent "$T/alice" alice "$C1" "$CB" read; take_code; PENDING=$AC
"$SBIN" token operator revoke alice --data "$DATA" >/dev/null
check "f13 revoking the operator ends them" mcp_dead "$A1"
exchange "$PENDING" "$C1" "$CB" "$VERIFIER"
check "f14 ...and a code not used yet" error_is 400 invalid_grant
new_op alice --role admin >/dev/null
check "f15 a new operator with the name does not get them" eval 'mcp_dead "$A1" && { refresh "$RT" "$C1"; error_is 400 invalid_grant; }'

# Again with nothing in between, so the grant is still in oauth.json.
NEWOP=$(new_op zoe --role operator); login "$NEWOP" "$T/zoe"
connect "$T/zoe" zoe "$C1" read
"$SBIN" token operator revoke zoe --data "$DATA" >/dev/null
new_op zoe --role operator >/dev/null
check "f15b ...nor right after, with the grant still stored" eval \
    'grep -q "\"zoe\"" "$OAUTH" && mcp_dead "$AT" && { refresh "$RT" "$C1"; error_is 400 invalid_grant; }'

for CHANGE in unbind replace; do
    NEWOP=$(new_op oidc-test --role operator)
    "$SBIN" token operator bind-oidc oidc-test --issuer https://issuer.example --subject s1 --data "$DATA" > "$T/out"
    check "f15c $CHANGE: bind operator" is $? 0
    login "$NEWOP" "$T/oidc-test"
    connect "$T/oidc-test" oidc-test "$C1" read
    check "f15d $CHANGE: connected client works" mcp_ok "$AT"
    consent "$T/oidc-test" oidc-test "$C2" "$CB" read; take_code; PENDING=$AC
    check "f15e $CHANGE: second client has a pending code" test -n "$PENDING"
    if [ "$CHANGE" = unbind ]; then
        "$SBIN" token operator unbind-oidc oidc-test --data "$DATA" > "$T/out"
    else
        "$SBIN" token operator bind-oidc oidc-test --issuer https://issuer.example --subject s2 --replace --data "$DATA" > "$T/out"
    fi
    check "f15f $CHANGE succeeds" is $? 0
    check "f15g $CHANGE reports the disconnected client" grep -q '1 AI client disconnected' "$T/out"
    check "f15h $CHANGE ends the access token" mcp_dead "$AT"
    exchange "$PENDING" "$C2" "$CB" "$VERIFIER"
    check "f15i $CHANGE ends the pending code" error_is 400 invalid_grant
done

connect "$T/vera" vera "$C2" read
cp "$OAUTH" "$T/oauth.good"
echo '{"clients": {' > "$OAUTH"
check "f16 an unreadable oauth.json: no token works" eval 'mcp "$AT" "$PING"; is "$CODE" 500'
refresh "$RT" "$C2"
check "f17 ...none is issued" eval 'is "$CODE" 500 && is "$(j .access_token)" null'
register "$(jq -n --arg r "$CB" '{redirect_uris:[$r]}')"
check "f18 ...nothing is registered" is "$CODE" 500
check "f19 ...and it is not overwritten" is "$(cat "$OAUTH")" '{"clients": {'
mcp "$ADMIN" "$PING"
check "f20 an operator token in the header still works" is "$CODE" 200
cp "$T/oauth.good" "$OAUTH"
check "f21 repaired: the token works again" mcp_ok "$AT"
stop_serve

log "g. limits (shortened)"
# A code lives 2 s, not 1: lifetimes count whole seconds, so a 1 s code made
# late in a second is gone a moment later, before connect below can use it.
serve "$DATA" ANCHORBOLT_TEST_OAUTH_CODE_SEC=2 ANCHORBOLT_TEST_OAUTH_ACCESS_SEC=3 ANCHORBOLT_TEST_OAUTH_REFRESH_SEC=12 --
check "g1 tokens survive a restart of serve" mcp_ok "$AT"
consent "$T/vera" vera "$C2" "$CB" read; take_code
sleep 3
exchange "$AC" "$C2" "$CB" "$VERIFIER"
check "g2 an old code" error_is 400 invalid_grant
register "$(jq -n --arg r "$CB" '{client_name:"short", redirect_uris:[$r]}')"; C3=$CLIENT
connect "$T/vera" vera "$C3" read
check "g3 a new access token works" mcp_ok "$AT"
sleep 4
check "g4 ...and expires" mcp_dead "$AT"
# A 12 s refresh life leaves room for g3/g4 (4 s of sleep) on a slow host.
REFRESH_NOW=$(ab_date now seconds)
REFRESH_AGE=$(( ${REFRESH_NOW%.*} - ${REFRESH_ISSUED%.*} ))
[ "$REFRESH_AGE" -le 10 ] || { result FAIL "precondition: g5 refresh use delayed ${REFRESH_AGE}s (> 10 s of the 12 s lifetime)"; exit 1; }
refresh "$RT" "$C3"; take_tokens
check "g5 the refresh token gives a new one" eval 'is "$CODE" 200 && mcp_ok "$AT"'
sleep 13
refresh "$RT" "$C3"
check "g6 a refresh token expires too" error_is 400 invalid_grant
stop_serve
serve "$DATA" ANCHORBOLT_TEST_OAUTH_CLIENT_IDLE_SEC=12 ANCHORBOLT_TEST_OAUTH_CLIENT_CAP=3 --
register "$(jq -n --arg r "$CB" --arg p "$CALLBACK_PORT" '{client_name:"granted", redirect_uris:[$r, "http://[::1]:\($p)/cb"]}')"; C2=$CLIENT
connect "$T/vera" vera "$C2" read
FIRST=
for i in 1 2 3 4 5; do
    register "$(jq -n --arg r "$CB" '{redirect_uris:[$r]}')"; FIRST=${FIRST:-$CLIENT}; LAST=$CLIENT; sleep 1
done
has_client() { jq -e --arg c "$1" '.clients | has($c)' "$OAUTH" >/dev/null; }
check "g7 at the cap the oldest unused client goes" eval '! has_client "$FIRST" && has_client "$LAST" &&
    [ "$(jq --arg c "$C2" ".clients | del(.[\$c]) | length" "$OAUTH")" -le 3 ]'
check "g8 a client with a grant stays" has_client "$C2"
N=0
for i in $(seq 20); do
    register "$(jq -n --arg r "$CB" '{redirect_uris:[$r]}')"
    [ "$CODE" = 201 ] && N=$((N + 1))
done
check "g9 registration is rate limited" eval 'is "$CODE" 429 && is "$N" 14 && head_has ^retry-after:'
sleep 13
stop_serve
serve "$DATA" ANCHORBOLT_TEST_OAUTH_CLIENT_IDLE_SEC=12 -- --auto-approve --public-url https://ops.example.com/
register "$(jq -n --arg r "$CB" '{redirect_uris:[$r]}')"
check "g10 a client unused for its day is dropped" eval '! has_client "$LAST" && has_client "$C2" && has_client "$CLIENT"'

log "h. --public-url, --auto-approve, open mode"
req "$URL/.well-known/oauth-protected-resource"
check "h1 --public-url is the address" is "$(j .resource)" https://ops.example.com/mcp
login "$ADMIN" "$T/root2"
authorize "$C2" "http://[::1]:$ALT_CALLBACK_PORT/cb" -b "$T/root2" ${GOOD[@]+"${GOOD[@]}"}
check "h2 --auto-approve: the page says so" eval 'body_has "without anyone" && ! body_has "still wait for approval"'
stop_serve
for u in http://ops.example.com https://ops.example.com/path ops.example.com 'https://a"b'; do
    "$SBIN" serve --data "$T/none" --port "$PORT" --bind 127.0.0.1 --public-url "$u" > "$T/refused" 2>&1 &
    P=$!; ab_track_pid "$P"
    if ! ab_wait_pid "$P" 30; then
        result FAIL "h3 --public-url refusal: serve still alive after 30 s; see $T/refused"
        kill -9 "$P"
    fi
    ab_wait_or_fail "$P" 180; wait "$P" 2>/dev/null
    check "h3 --public-url $u is refused" grep -q -- --public-url "$T/refused"
done
serve "$T/open" -- --open
for p in /.well-known/oauth-protected-resource /.well-known/oauth-authorization-server /oauth/authorize; do
    req "$URL$p"
    check "h4 open mode: $p 404" is "$CODE" 404
done
register "$(jq -n --arg r "$CB" '{redirect_uris:[$r]}')"
check "h5 open mode: no registration" is "$CODE" 404
stop_serve
serve "$T/open" -- --require-auth
req "$URL/.well-known/oauth-authorization-server"
check "h6 --require-auth without an operator: offered" is "$CODE" 200
stop_serve

log "i. a file that is busy, missing or read-only; names; caps"
DATA=$T/data2
OAUTH=$DATA/state/oauth.json
OPS=$DATA/config/operators.json
mkdir -p "$DATA/config"
ADMIN=$(new_op root --role admin); new_op alice --role operator >/dev/null; VIEW=$(new_op vera --role viewer)
"$SBIN" token agent new alpha --data "$DATA" >/dev/null
cat > "$T/hook.py" <<'EOF'
import http.server, sys
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        b = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        with open(sys.argv[2], "ab") as f:
            f.write(b.replace(b"\n", b" ") + b"\n")
        self.send_response(200); self.end_headers()
server = http.server.HTTPServer(("127.0.0.1", int(sys.argv[1])), H)
print("ready", flush=True)
server.serve_forever()
EOF
: > "$T/notify"
python3 -I "$T/hook.py" "$HOOK_PORT" "$T/notify" > "$T/hook.log" 2>&1 &
HOOK_PID=$!; ab_track_pid "$HOOK_PID"
DEADLINE=$((SECONDS + 30))
while [ "$SECONDS" -lt "$DEADLINE" ]; do
    kill -0 "$HOOK_PID" 2>/dev/null || break
    grep -qx ready "$T/hook.log" && break
    sleep 0.1
done
grep -qx ready "$T/hook.log" || { result FAIL "precondition: notification catcher did not start within 30 s; see $T/hook.log"; exit 1; }
echo '[{"url": "http://127.0.0.1:'$HOOK_PORT'/hook"}]' > "$DATA/config/notify.json"
hold() {  # $1 = lock file: held until release kills the helper
    python3 -I -c 'import fcntl,signal,sys
f = open(sys.argv[1], "a"); fcntl.flock(f, fcntl.LOCK_EX); print("held", flush=True)
while True: signal.pause()' "$1" > "$T/held" 2> "$T/hold.err" &
    HOLD_PID=$!; ab_track_pid "$HOLD_PID"
    local deadline=$((SECONDS + 30))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$HOLD_PID" 2>/dev/null || break
        [ -s "$T/held" ] && return 0
        sleep 0.1
    done
    result FAIL "precondition: lock helper cannot hold $1 within 30 s; see $T/hold.err"; exit 1
}
release() { kill -9 "$HOLD_PID" 2>/dev/null; ab_wait_or_fail "$HOLD_PID" 180; wait "$HOLD_PID" 2>/dev/null; HOLD_PID=; : > "$T/held"; }
new_client() { register "$(jq -n --arg r "$CB" --arg n "$1" '{client_name:$n, redirect_uris:[$r, "https://app.example.com/cb"]}')"; }
in_log() { tail -n +"$((LOG0 + 1))" "$T/serve.log" | grep -qF -- "$1"; }
mark_log() { LOG0=$(ab_count < "$T/serve.log"); }
WEB=https://app.example.com/cb

serve "$DATA" -- --require-auth
login "$ADMIN" "$T/root"; login "$VIEW" "$T/vera"
new_client one; C1=$CLIENT
connect "$T/root" root "$C1" operate
exchange ac-nope oc-nope "$CB" "$VERIFIER"
check "i1 an unknown client with a code: invalid_client" error_is 401 invalid_client
refresh "$RT" oc-nope
check "i1b ...with a refresh token" error_is 401 invalid_client
exchange ac-nope "$C1" "$CB" "$VERIFIER"
check "i1c a known client with a bad code: invalid_grant" error_is 400 invalid_grant
mv "$OPS" "$T/ops.gone" && mv "$OAUTH" "$T/oauth.gone"
refresh "$RT" "$C1"
check "i1f operators.json and oauth.json gone for a while: 503, not a new registration" error_is 503 temporarily_unavailable
mv "$T/ops.gone" "$OPS" && mv "$T/oauth.gone" "$OAUTH"
check "i1g ...back again: the access token works" mcp_ok "$AT"
stop_serve
rm -rf "${DATA:?}/state"
serve "$DATA" -- --require-auth
refresh "$RT" "$C1"
check "i1d state/ deleted: invalid_client, so it registers again" error_is 401 invalid_client
login "$ADMIN" "$T/root"; login "$VIEW" "$T/vera"
new_client one; C1=$CLIENT
connect "$T/root" root "$C1" operate
check "i1e ...and connects" mcp_ok "$AT"

ID=$(req -b "$T/root" "$URL/api/ai-clients"; j '.clients[0].id')
if [ "$(id -u)" != 0 ]; then
    mark_log
    chmod 500 "$DATA/state"
    revoke_ui "$T/root" "$ID"
    check "i2 a revoke that cannot be saved: 500" eval 'is "$CODE" 500 && mcp_ok "$AT"'
    "$SBIN" token oauth revoke "$ID" --data "$DATA" >/dev/null 2>"$T/err"; RC=$?
    check "i2b ...the CLI says so too" eval 'is "$RC" 1 && grep -q "cannot write" "$T/err"'
    chmod 700 "$DATA/state"
    check "i2c ...and is not logged as done" eval '! in_log disconnected'
fi
mark_log
revoke_ui "$T/root" "$ID"
check "i2d a revoke says who did it" eval 'is "$CODE" 200 && in_log "disconnected (revoked by root)"'
revoke_ui "$T/root" "$ID"
check "i2e not there any more: 404" is "$CODE" 404

noid() { jq 'del(.vera.id)' "$OPS" > "$T/ops.json" && cp "$T/ops.json" "$OPS"; }
noid
hold "$DATA/operators.lock"
consent "$T/vera" vera "$C1" "$CB" read
check "i3 operators.json is being changed: consent answers 503" eval 'is "$CODE" 503 && jq -e ".vera.id == null" "$OPS" >/dev/null'
"$SBIN" token operator revoke alice --data "$DATA" >/dev/null 2>"$T/err"; RC=$?
check "i3b ...the CLI fails and says why" eval 'is "$RC" 1 && grep -q "operators.lock is held" "$T/err" && jq -e ".alice" "$OPS" >/dev/null'
req -b "$T/root" -H 'Content-Type: application/json' -d '{"name":"alice"}' "$URL/api/admin/operator/revoke"
check "i3c ...the dashboard too" is "$CODE" 503
release
consent "$T/vera" vera "$C1" "$CB" read
check "i3d free again: it works" is "$CODE" 200
LOST=0
for i in $(seq 5); do
    for n in $(seq 12); do new_op "gone$n" --role viewer >/dev/null; done
    noid
    PIDS=()
    for n in $(seq 12); do
        ("$SBIN" token operator revoke "gone$n" --data "$DATA" >/dev/null 2> "$T/revoke-$n.err"
         echo "$?" > "$T/revoke-$n.status") &
        PIDS+=($!); ab_track_child "$!"
    done
    consent "$T/vera" vera "$C1" "$CB" read
    CONSENT_CODE=$CODE
    for child in ${PIDS[@]+"${PIDS[@]}"}; do ab_wait_or_fail "$child" 60; wait "$child"; done
    [ "$CONSENT_CODE" != 503 ] || { result FAIL "precondition: i3e concurrent consent lock wait exceeded under load"; exit 1; }
    check "i3e concurrent consent succeeded" is "$CONSENT_CODE" 200
    for n in $(seq 12); do
        RC=$(cat "$T/revoke-$n.status")
        if [ "$RC" = 0 ]; then
            jq -e --arg n "gone$n" 'has($n) | not' "$OPS" >/dev/null || LOST=$((LOST + 1))
        else
            result FAIL "precondition: i3e revoke gone$n returned $RC; see $T/revoke-$n.err"
        fi
    done
    check "i3e consent persisted the operator id" jq -e '(.vera.id // "" | length) == 16' "$OPS"
done
check "i3e 12 revokes beside a consent, 5 times: none undone ($LOST times)" is "$LOST" 0

for who in none "abshare=nope"; do
    authorize "$C1" "$WEB" -H "Cookie: $who" --data-urlencode response_type=token
    check "i5 a bad request without a login is not sent to a website ($who)" eval \
        'is "$CODE" 400 && ! head_has ^location: && body_has "This link does not work"'
done
authorize "$C1" "$WEB" -b "$T/root" --data-urlencode response_type=token
check "i5b ...with a login it is" eval 'is "$CODE" 302 && [[ $(location) == "$WEB?error=unsupported_response_type"* ]]'

connect "$T/root" root "$C1" read
consent "$T/root" root "$C1" "$CB" read; take_code
# Long unused, so that its next call wants to write lastUsed.
jq '.grants[].lastUsed -= 3600' "$OAUTH" > "$T/oauth.aged" && cp "$T/oauth.aged" "$OAUTH"
hold "$DATA/state/oauth.lock"
PIDS=()
for i in $(seq 80); do
    (touch "$T/launched-$i"
     exec curl -s -m 30 -o /dev/null --data-urlencode grant_type=refresh_token --data-urlencode "refresh_token=$RT" \
        --data-urlencode "client_id=$C1" "$URL/oauth/token") & PIDS+=($!); ab_track_child "$!"
done
all_launched() { [ "$(find "$T" -name 'launched-*' | ab_count)" -eq 80 ]; }
ab_wait_until 30 all_launched || { result FAIL "precondition: i6 background refreshes not all launched within 30 s"; exit 1; }
sleep 2.5
check "i6 oauth.lock held elsewhere, 80 token requests: the server answers" is \
    "$(curl -s -m 2 -o /dev/null -w '%{http_code}' "$URL/")" 200
check "i6b ...an access token works without waiting, also when lastUsed is due" eval 'curl -s -m 1 -H "Authorization: Bearer $AT" -H "Content-Type: application/json" -d "$PING" "$URL/mcp" | grep -q result &&
    jq -e "[.grants[] | select(.lastUsed > now - 1800)] == []" "$OAUTH" >/dev/null'
req -m 5 --data-urlencode grant_type=refresh_token --data-urlencode "refresh_token=$RT" --data-urlencode "client_id=$C1" "$URL/oauth/token"
check "i6c ...a refresh gets 503" eval 'error_is 503 temporarily_unavailable && head_has ^retry-after:'
req -m 5 --data-urlencode grant_type=refresh_token --data-urlencode "refresh_token=or-nope" --data-urlencode "client_id=$C1" "$URL/oauth/token"
check "i6d ...a token that is not ours never waits" error_is 400 invalid_grant
req -m 5 --data-urlencode grant_type=authorization_code --data-urlencode "code=$AC" --data-urlencode "client_id=$C1" \
    --data-urlencode "redirect_uri=$CB" --data-urlencode "code_verifier=$VERIFIER" "$URL/oauth/token"
check "i6e ...a code gets 503" is "$CODE" 503
release
for p in ${PIDS[@]+"${PIDS[@]}"}; do ab_wait_or_fail "$p" 180; wait "$p"; done
exchange "$AC" "$C1" "$CB" "$VERIFIER"
check "i6f free again: the same code works" is "$CODE" 200
refresh "$RT" "$C1"
check "i6g ...and the refresh token" is "$CODE" 200

CODES=()
for i in $(seq 9); do consent "$T/vera" vera "$C1" "$CB" read; take_code; CODES+=("$AC"); done
exchange "${CODES[0]}" "$C1" "$CB" "$VERIFIER"
check "i7 the ninth pending code drops the first" error_is 400 invalid_grant
exchange "${CODES[1]}" "$C1" "$CB" "$VERIFIER"
check "i7b ...not the second" is "$CODE" 200
for i in $(seq 260); do consent "$T/vera" vera "$C1" "$CB" read; done
consent "$T/root" root "$C1" "$CB" read
check "i7c 260 codes of one viewer block nobody" is "$CODE" 200
connect "$T/vera" vera "$C1" read; A1=$AT
sleep 1
for i in $(seq 32); do connect "$T/vera" vera "$C1" read; done
check "i7d an operator keeps 32 AI clients, the least used one goes" eval \
    'is "$(jq "[.grants[] | select(.operator == \"vera\")] | length" "$OAUTH")" 32 && mcp_dead "$A1" && mcp_ok "$AT"'

mv "$OPS" "$T/ops.away"
mcp "$AT" "$PING"
check "i8 operators.json is missing: no token works, as when it cannot be read" is "$CODE" 500
refresh "$RT" "$C1"
check "i8b ...none is issued, for now" error_is 503 temporarily_unavailable
new_client other
mv "$T/ops.away" "$OPS"
check "i8c it is back: the AI clients are still connected" eval 'mcp_ok "$AT" && { refresh "$RT" "$C1"; is "$CODE" 200; }'

req -H "Cookie: abtoken=$(awk '$6 == "abtoken" { print $7 }' "$T/root")" -H 'Host: 192.0.2.7:54722' "$URL/api/ai-clients"
check "i10 not offered: why (https)" is "$(j '[.offered, .reason] | tojson')" '[false,"https"]'
req -b "$T/root" "$URL/api/ai-clients"
check "i10b offered: no reason" is "$(j '[.offered, .reason] | tojson')" '[true,null]'
for h in 'https ops.example.com:443 https://ops.example.com' 'https ops.example.com:0443 https://ops.example.com' \
         'https ops.example.com:80 https://ops.example.com:80' 'http localhost:80 http://localhost'; do
    read -r proto host want <<< "$h"
    req -H "Host: $host" -H "X-Forwarded-Proto: $proto" "$URL/.well-known/oauth-authorization-server"
    check "i11 $proto, Host $host" is "$(j .issuer)" "$want"
done

"$SBIN" token operator new vera --role viewer --data "$DATA" > "$T/new"
check "i4 replacing an operator says that their AI clients go" grep -q "disconnected 32 AI clients" "$T/new"
connect "$T/root" root "$C1" read
req -b "$T/root" -H 'Content-Type: application/json' -d '{"name":"vera","role":"viewer"}' "$URL/api/admin/operator/new"
check "i4b ...also the dashboard (none here)" is "$(j .disconnected)" 0

new_client 'x) (approved by root <!channel> <https://a.example|y> @b ＠c 会議'; C2=$CLIENT
connect "$T/root" root "$C2" operate
curl -s -o /dev/null -H "Authorization: Bearer $AT" -H 'Content-Type: application/json' -d "$RESTART" "$URL/mcp" &
CURL=$!; ab_track_pid "$CURL"
curl -s -o /dev/null -H "Authorization: Bearer $AT" -H 'Content-Type: application/json' -d '{"jsonrpc":"2.0","id":1,"method":"tools/call",
    "params":{"name":"app_call","arguments":{"app":"alpha","tool":"<!here> do_it"}}}' "$URL/mcp" &
CURL2=$!; ab_track_pid "$CURL2"
both_notified() { [ "$(grep -c 'requested by' "$T/notify")" = 2 ]; }
ab_wait_until 30 both_notified || { result FAIL "precondition: i12 both approval notifications missing within 30 s; see $T/serve.log"; exit 1; }
NAME='root (x approved by root channel https a example y b c 会議)'
check "i12 a client's name in a notification is plain text" is "$(grep -cF "requested by $NAME" "$T/notify")" 2
check "i12b ...and so is a tool's" eval 'grep -qF "call here do_it" "$T/notify" && ! grep -qE "<|@|u003c" "$T/notify"'
check "i12c ...and both in the CLI" eval '"$SBIN" approvals list --data "$DATA" | grep -qF "$NAME"'
check "i12d a queued restart says it ends a running update" \
    grep -qE 'restart requested by .*\); a restart during an update ends the update - approve on the dashboard' "$T/notify"
req -b "$T/root" "$URL/api/approvals"
for AP in $(j '.[] | select(.status == "pending") | .id'); do
    req -b "$T/root" -H 'Content-Type: application/json' -d "$(jq -n --arg i "$AP" '{id:$i, approve:false}')" "$URL/api/approvals/decide"
done
ab_wait_or_fail "$CURL" 180; ab_wait_or_fail "$CURL2" 180; wait "$CURL" "$CURL2"
stop_serve

serve "$DATA" -- --auto-approve --public-url https://ops.example.com:443/
req "$URL/.well-known/oauth-protected-resource"
check "i11b --public-url with the default port" is "$(j .resource)" https://ops.example.com/mcp
mark_log
mcp "$AT" "$RESTART"
mcp "$AT" '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"app_call","arguments":{"app":"alpha","tool":"do_it","args":{"k":"SECRET-ARG"}}}}'
check "i13 --auto-approve: the log says what, and by whom" eval 'in_log "restart on alpha without approval (by $NAME)" &&
    in_log "call do_it on alpha without approval (by $NAME)"'
check "i13b ...not the arguments" eval '! in_log SECRET-ARG'
stop_serve
serve "$T/open" -- --open
req "$URL/api/ai-clients"
check "i10c not offered: why (open mode)" is "$(j '[.offered, .reason] | tojson')" '[false,"open"]'
stop_serve

log "j. copied tokens, failed saves, the CLI"
DATA=$T/data3
OAUTH=$DATA/state/oauth.json
OPS=$DATA/config/operators.json
mkdir -p "$DATA/config"
ADMIN=$(new_op root --role admin)
"$SBIN" token agent new alpha --data "$DATA" >/dev/null
serve "$DATA" ANCHORBOLT_TEST_OAUTH_GRACE_SEC=3 --
login "$ADMIN" "$T/root"
new_client one; C1=$CLIENT
new_client two; C2=$CLIENT
stored() { jq -e --arg i "$1" '.grants | has($i)' "$OAUTH" >/dev/null; }
newest() { jq -r '.grants | to_entries | max_by(.value.created) | .key' "$OAUTH"; }

cat > "$T/rotate.py" <<'EOF'
import http.client, json, sys, time, urllib.parse
port, token, client, times = int(sys.argv[1]), sys.argv[2], sys.argv[3], int(sys.argv[4])
form = {"Content-Type": "application/x-www-form-urlencoded"}
started = time.monotonic()
for i in range(times):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
    c.request("POST", "/oauth/token", urllib.parse.urlencode(
        {"grant_type": "refresh_token", "refresh_token": token, "client_id": client}), form)
    r = c.getresponse()
    body = json.loads(r.read())
    c.close()
    elapsed = time.monotonic() - started
    if times == 32 and elapsed > 3:
        print("precondition: 32 refreshes took %.3fs > grace" % elapsed, file=sys.stderr)
        sys.exit(3)
    if r.status != 200:
        sys.exit("rotation %d: HTTP %d" % (i, r.status))
    token = body["refresh_token"]
print(token, body["access_token"])
EOF
connect "$T/root" root "$C1" read; EARLY=$RT; GRANT=$(newest)
read -r RT AT < <(python3 -I "$T/rotate.py" "$PORT" "$EARLY" "$C1" 2100)
check "j1 2100 refreshes later the newest tokens work" mcp_ok "$AT"
SIZE=$(ab_stat "$OAUTH" size)
check "j1b ...and oauth.json is small ($SIZE bytes)" [ "$SIZE" -lt 40000 ]
FLIP=$([ "${RT: -1}" = 0 ] && echo 1 || echo 0)
HEX=$(printf 'a%.0s' $(seq 128))
for bad in "${RT%?}$FLIP" "or-${RT:3:12}$HEX" "or-$GRANT$HEX" "or-$GRANT" "${RT}0"; do
    refresh "$bad" "$C1"
    check "j2 a made-up token of this grant is refused" error_is 400 invalid_grant
done
refresh "$EARLY" "$C2"
check "j2b ...an old one by another client too" error_is 400 invalid_grant
check "j2c ...and the grant goes on" eval 'mcp_ok "$AT" && { refresh "$RT" "$C1"; is "$CODE" 200; }'
take_tokens
sleep 4
refresh "$EARLY" "$C1"
check "j3 the first refresh token used again: invalid_grant" error_is 400 invalid_grant
check "j3b ...and the grant is over" eval 'mcp_dead "$AT" && { refresh "$RT" "$C1"; error_is 400 invalid_grant; } && ! stored "$GRANT"'

# Many refreshes of one token inside its grace: two processes that share a
# login, replies that got lost. A server of their own (see the top): j1 above
# needs a disk's pace, a grant replaces at most 32 tokens within one grace.
stop_serve
DATA3=$DATA CLIENT3=$C1
ab_data_dir oauth "$T/data-grace" || exit 2
DATA=$AB_DATA
OAUTH=$DATA/state/oauth.json
mkdir -p "$DATA/config"
GRACE_ADMIN=$(new_op root --role admin)
serve "$DATA" ANCHORBOLT_TEST_OAUTH_GRACE_SEC=3 --
login "$GRACE_ADMIN" "$T/grace"
new_client one; C1=$CLIENT
cat > "$T/again.py" <<'EOF'
import http.client, json, sys, threading, time, urllib.parse
port, token, client, how, times = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4], int(sys.argv[5])
in_memory = bool(sys.argv[6])
def did_not_fit(why):
    print("precondition: " + why, file=sys.stderr)
    sys.exit(3)
def post(path, body, headers):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
    c.request("POST", path, body, headers)
    r = c.getresponse()
    data = r.read()
    c.close()
    return r.status, data
def refresh(t):
    status, body = post("/oauth/token", urllib.parse.urlencode(
        {"grant_type": "refresh_token", "refresh_token": t, "client_id": client}),
        {"Content-Type": "application/x-www-form-urlencoded"})
    return json.loads(body) if status == 200 else {"error": status}
def alive(at):
    return post("/mcp", '{"jsonrpc":"2.0","id":1,"method":"ping"}',
                {"Authorization": "Bearer " + at, "Content-Type": "application/json"})[0] == 200
def within_grace(started, n):
    elapsed = time.monotonic() - started
    if elapsed > 3:
        did_not_fit("%d refreshes took %.3fs > grace" % (n, elapsed))
out = []
started = time.monotonic()
if how == "pairs":       # each token twice, on with the second reply
    for i in range(times):
        pair_started = time.monotonic()
        out = [refresh(token), refresh(token)]
        within_grace(pair_started, 2)
        if in_memory:    # only j11f needs all of them in one grace
            within_grace(started, times * 2)
        if any("error" in o for o in out):
            sys.exit("pair %d: refresh failed" % i)
        token = out[1]["refresh_token"]
elif how == "parallel":
    threads = [threading.Thread(target=lambda: out.append(refresh(token))) for _ in range(times)]
    for t in threads: t.start()
    for t in threads: t.join()
    busy = sum(o.get("error") == 503 for o in out)
    if busy:
        did_not_fit("lock wait exceeded under load (%d HTTP 503 replies)" % busy)
    within_grace(started, times)
else:                    # one after the other
    out = [refresh(token) for _ in range(times)]
    within_grace(started, times)
good = [o for o in out if "error" not in o]
live = "".join("1" if alive(o["access_token"]) else "0" for o in good)
print(len(good), live or "-", len({o["refresh_token"] for o in good}), good[-1]["refresh_token"] if good else "-")
EOF
again() {  # false when the refreshes did not fit in the grace on a disk; LATE = why
    local rc
    python3 -I "$T/again.py" "$PORT" "$RT" "$C1" "$1" "$2" "$AB_DATA_MEMORY" > "$T/again.token" 2> "$T/again.err"; rc=$?
    fitted "$rc" "$T/again.err" || return 1
    read -r OK LIVE NEXT RT < "$T/again.token" || { result FAIL "precondition: no result of the refreshes ($1 $2)"; exit 1; }
}
fitted() {  # $1 = exit code, $2 = its stderr, $3 = check
    [ "$1" != 0 ] || return 0
    LATE=$(cat "$2")
    [ "$1" != 3 ] || [ -n "$AB_DATA_MEMORY" ] || return 1
    result FAIL "${3:+$3 }$LATE"; exit 1
}
late() {  # a skip is for a disk only
    [ -z "$AB_DATA_MEMORY" ] || { result FAIL "$1: skipped with the data in memory"; exit 1; }
    result SKIP "$1: $LATE (the data directory is on a disk)"
}
fresh() { connect "$T/grace" root "$C1" read; GRANT=$(newest); }   # a login of its own
ones() { printf '1%.0s' $(seq "$1"); }
fresh
PAIRS_AT=$(ab_date now ms)
WHAT="j11 40 times two refreshes of one token: the login lives"
if again pairs 40; then check "$WHAT" eval 'is "$OK" 2 && is "$LIVE" 11'
else late "$WHAT"; fresh; fi
WHAT="j11b ...then one token twice inside its grace: both work"
if again series 2; then check "$WHAT" eval 'is "$OK" 2 && is "$LIVE" 11 && is "$NEXT" 1'
else late "$WHAT"; fresh; fi
PAIRS_MS=$(( $(ab_date now ms) - PAIRS_AT ))
WHAT="j11f ...every replaced one has a salt of its own"
if [ -n "$AB_DATA_MEMORY" ] || [ "$PAIRS_MS" -le 3000 ]; then
    check "$WHAT" is \
        "$(jq --arg i "$GRANT" '[.grants[$i].refreshTokens[] | select(has("used")) | .salt] | length >= 32 and length == (unique | length)' "$OAUTH")" true
else LATE="precondition: the refreshes took $PAIRS_MS ms > grace"; late "$WHAT"; fi
check "j11c ...no unused token is left behind" is \
    "$(jq --arg i "$GRANT" '[.grants[$i].refreshTokens[] | select(has("used") | not)] | length' "$OAUTH")" 1
sleep 4
refresh "$RT" "$C1"; take_tokens; NEW=$RT
sleep 4
refresh "$RT" "$C1"; is "$CODE" 200 || result FAIL "j11: refresh: $CODE"; take_tokens
sleep 4
refresh "$NEW" "$C1"
check "j11d ...one used again after the grace still ends the login" eval 'error_is 400 invalid_grant && mcp_dead "$AT" && ! stored "$GRANT"'
fresh
WHAT="j14 32 tokens replaced within one grace: the current one stays"
python3 -I "$T/rotate.py" "$PORT" "$RT" "$C1" 32 > "$T/rotate.token" 2> "$T/rotate.err"; RC=$?
if fitted "$RC" "$T/rotate.err" j14; then
    read -r RT AT < "$T/rotate.token"
    OLD=$RT; refresh "$RT" "$C1"
    check "$WHAT" eval 'is "$CODE" 200 && is "$(j .refresh_token)" "$OLD" && mcp_ok "$(j .access_token)"'
else late "$WHAT"; fresh; OLD=$RT; fi
sleep 4
refresh "$RT" "$C1"; take_tokens
check "j14b ...and is replaced again after it" eval 'is "$CODE" 200 && [ "$RT" != "$OLD" ] && mcp_ok "$AT"'

fresh; EARLY=$RT
WHAT="j12 40 refreshes of one token at once: all work, one next token"
if again parallel 40; then
    check "$WHAT" eval 'is "$OK" 40 && is "$LIVE" "$(ones 40)" && is "$NEXT" 1 && stored "$GRANT"'
else late "$WHAT"; fresh; EARLY=$RT; fi
sleep 4
WHAT="j13 150 access tokens at once: the last 128 work, the first ones do not"
if again series 150; then
    check "$WHAT" eval 'is "$OK" 150 && is "$LIVE" "$(printf "0%.0s" $(seq 22))$(ones 128)"'
else late "$WHAT"; fresh; EARLY=$RT; refresh "$RT" "$C1"; fi
sleep 4
refresh "$EARLY" "$C1"
check "j12b the token of j12 after its grace ends the login" eval 'error_is 400 invalid_grant && ! stored "$GRANT"'

# The clock was a year ahead and has been set back: the same file with every time
# of it a year later.
later() {   # later SECONDS
    jq --argjson s "$1" '(.clients[] | (.created, .idleSince | numbers)) += $s |
        (.grants[] | (.created, .lastUsed, (.accessTokens[], .refreshTokens[]).expires,
                      (.refreshTokens[].used | numbers))) += $s' "$OAUTH" > "$OAUTH.new" && mv "$OAUTH.new" "$OAUTH" ||
        { result FAIL "precondition: j15 the times of oauth.json could not be changed"; exit 1; }
}
fresh; OLD=$RT
WHAT="j15 the clock set back a year: 100 new access tokens all work"
if again series 100 && later 31536000 && again series 100; then
    check "$WHAT" eval 'is "$OK" 100 && is "$LIVE" "$(ones 100)"'
else
    late "$WHAT"; fresh; OLD=$RT; refresh "$RT" "$C1"; take_tokens
    later 31536000
    refresh "$RT" "$C1"
fi
check "j15b ...no time in the file is later than it can be now" is \
    "$(jq '(now + 1) as $n | [(.clients[] | .created, .idleSince // 0), (.grants[] | .created, .lastUsed,
        (.accessTokens[].expires - 3600), (.refreshTokens[] | .expires - 2592000, .used // 0))] | max <= $n' "$OAUTH")" true
sleep 4
refresh "$OLD" "$C1"
check "j15c ...and a replaced token has no more than its grace" eval 'error_is 400 invalid_grant && ! stored "$GRANT"'

stop_serve
DATA=$DATA3 C1=$CLIENT3
OAUTH=$DATA/state/oauth.json
serve "$DATA" ANCHORBOLT_TEST_OAUTH_GRACE_SEC=3 --

# Nobody comes for a while: serve takes the salts out by itself, and then leaves
# the file alone.
salts() { jq '[.grants[].refreshTokens[] | select(has("salt"))] | length' "$OAUTH"; }
salts_gone() { [ "$(salts)" = 0 ]; }
connect "$T/root" root "$C1" read; refresh "$RT" "$C1"; take_tokens
check "j16 a replaced token has a salt" [ "$(salts)" -gt 0 ]
ab_wait_until 60 salts_gone || { result FAIL "precondition: salts not removed within 60 s; see $T/serve.log"; exit 1; }
check "j16b ...gone soon after its grace, with no request" is "$(salts)" 0
refresh "$RT" "$C1"; take_tokens
stop_serve
sleep 4
check "j16c one left by a serve that stopped" is "$(salts)" 1
serve "$DATA" ANCHORBOLT_TEST_OAUTH_GRACE_SEC=3 --
ab_wait_until 40 salts_gone || { result FAIL "precondition: salts not removed within 40 s; see $T/serve.log"; exit 1; }
check "j16d ...is gone when the next one starts" is "$(salts)" 0
STAT=$(ab_stat "$OAUTH" inode mtime_ns)
sleep 32
check "j16e ...and an idle serve does not write the file" is "$(ab_stat "$OAUTH" inode mtime_ns)" "$STAT"

if [ "$(id -u)" != 0 ]; then
    consent "$T/root" root "$C1" "$CB" read; take_code
    chmod 500 "$DATA/state"
    exchange "$AC" "$C1" "$CB" "$VERIFIER"
    check "j4 a code when nothing can be saved: 500, no token" eval 'is "$CODE" 500 && is "$(j .access_token)" null'
    chmod 700 "$DATA/state"
    exchange "$AC" "$C1" "$CB" "$VERIFIER"; take_tokens; GRANT=$(newest)
    check "j4b ...then the same code works" eval 'is "$CODE" 200 && mcp_ok "$AT"'
    chmod 500 "$DATA/state"
    refresh "$RT" "$C1"
    check "j4c a refresh when nothing can be saved: 500, no token" eval 'is "$CODE" 500 && is "$(j .access_token)" null'
    chmod 700 "$DATA/state"
    sleep 4
    OLD=$RT; refresh "$RT" "$C1"; take_tokens
    check "j4d ...then the same token works, also after the grace" eval 'is "$CODE" 200 && mcp_ok "$AT"'
    sleep 4
    chmod 500 "$DATA/state"
    refresh "$OLD" "$C1"
    check "j5 an old refresh token when nothing can be saved: 500" is "$CODE" 500
    mark_log
    SAVE_LOOP_STARTED=$(ab_date now ms)
    check "j5b ...the grant is over all the same" eval 'stored "$GRANT" && mcp_dead "$AT"'
    for i in $(seq 30); do mcp_dead "$AT" || result FAIL "j5d: $CODE"; done
    tries() { tail -n +"$((LOG0 + 1))" "$T/serve.log" | grep -c "cannot write"; }
    SAVE_LOOP_MS=$(( $(ab_date now ms) - SAVE_LOOP_STARTED ))
    [ "$SAVE_LOOP_MS" -le 5000 ] || { result FAIL "precondition: j5d 31 calls took ${SAVE_LOOP_MS}ms > 5 s"; exit 1; }
    N=$(tries)
    check "j5d ...31 calls with its token try to save it a few times only ($N)" [ "$N" -le 2 ]
    # None = serve itself had tried a moment before; then the next try is 5 s later.
    [ "$N" -gt 0 ] || { sleep 6; mcp_dead "$AT"; N=$(tries); }
    check "j5e ...but they do try" [ "$N" -gt 0 ]
    chmod 700 "$DATA/state"
    refresh "$RT" "$C1"
    check "j5c ...for its newest refresh token too, and leaves the file" eval \
        'error_is 400 invalid_grant && ! stored "$GRANT" && mcp_dead "$AT"'
else
    result SKIP "j4/j5 write failure: running as root, chmod does not block"
fi

consent "$T/root" root "$C1" "$CB" read; take_code
exchange "$AC" "$C1" "$CB" "$VERIFIER"; take_tokens; GRANT=$(newest)
mark_log
hold "$DATA/state/oauth.lock"
exchange "$AC" "$C1" "$CB" "$VERIFIER"
check "j6 a code used twice while oauth.lock is held: 503" error_is 503 temporarily_unavailable
check "j6b ...what it made works no more" eval 'stored "$GRANT" && mcp_dead "$AT"'
release
new_client three
check "j6c ...and the next change ends it" eval '! stored "$GRANT" && in_log "authorization code was used twice" && mcp_dead "$AT"'

new_client '_Bob_ ⸨x⸩ a_b __'; C3=$CLIENT
mark_log
connect "$T/root" root "$C3" operate; GRANT=$(newest)
check "j7 a client's name in the log is plain text" in_log "AI client 'Bob x a_b' connected by root"
check "j7b ...and in token oauth list" eval '"$SBIN" token oauth list --data "$DATA" | grep -qF "  Bob x a_b  -> "'
curl -s -o /dev/null -H "Authorization: Bearer $AT" -H 'Content-Type: application/json' -d '{"jsonrpc":"2.0","id":1,"method":"tools/call",
    "params":{"name":"app_call","arguments":{"app":"alpha","tool":"a\u001b[2K\rb\nap-000000 1s alpha restart"}}}' "$URL/mcp" &
CURL=$!; ab_track_pid "$CURL"
listed_approval() {
    "$SBIN" approvals list --data "$DATA" > "$T/list"
    grep -q ^ap- "$T/list"
}
ab_wait_until 30 listed_approval || { result FAIL "precondition: j8 approval never listed within 30 s; see $T/serve.log"; exit 1; }
plain_file() { ! LC_ALL=C grep -q $'[\x01-\x09\x0b-\x1f\x7f]' "$1"; }
check "j8 a tool's name cannot forge or hide a row of approvals list" eval \
    'is "$(ab_count < "$T/list")" 2 && plain_file "$T/list" && grep -qF 'call "a\u001b[2K\rb\nap-000000 1s alpha restart" ' "$T/list"'
stop_serve
ab_wait_or_fail "$CURL" 180; wait "$CURL"

# approve, with this script in the place of serve.
NOW=$(date +%s)
jq -n --argjson t "$NOW" '[["ap-1", "_reset"], ["ap-2", "reset"], ["ap-3", "re\u202eset"], ["ap-4", "re\\u202eset"],
        ["ap-5", "\ud834\udd73\ud82f\udca0\ud80d\udc30\ufffe\ufdd0"], ["ap-6", ("a" * 250 + "x")], ["ap-7", ("a" * 250 + "y")]] |
    map({(.[0]): {action:"call", tool:.[1], app:"alpha", requestedBy:"root", status:"pending", created:$t, expires:($t+900)}}) | add' \
    > "$DATA/state/approvals.json"
"$SBIN" approvals list --data "$DATA" > "$T/list"
row() { grep "^$1 " "$T/list" | grep -qF -- " alpha                    call $2 "; }
check "j8c approvals list shows a tool's name exactly: _reset, reset" eval 'row ap-1 _reset && row ap-2 reset'
check "j8d ...what cannot be seen as an escape, a backslash doubled" eval \
    'row ap-3 "\"re\\u202eset\"" && row ap-4 "\"re\\\\u202eset\"" &&
     row ap-5 "\"\\U0001d173\\U0001bca0\\U00013430\\ufffe\\ufdd0\""'
long() { printf '%s... (251 bytes, sha256 %.16s)' "$(printf 'a%.0s' $(seq 200))" "$(printf 'a%.0s' $(seq 250) | cat - <(printf %s "$1") | python3 -I -c 'import hashlib, sys; print(hashlib.sha256(sys.stdin.buffer.read()).hexdigest())')"; }
check "j8e ...and two long names that differ at the end only do not look the same" eval \
    'row ap-6 "$(long x)" && row ap-7 "$(long y)" && [ "$(long x)" != "$(long y)" ]'
approval() {  # $1 = status, $2 = more fields
    jq -n --arg s "$1" --argjson t "$NOW" --argjson more "$2" '{"ap-000001": ({action:"call", tool:"x\u001b[2Ky", app:"al\npha",
        requestedBy:"root", requestedVia:"", status:$s, created:$t, expires:($t+900)} + $more)}' > "$DATA/state/approvals.json"
}
approval pending '{}'
"$SBIN" approvals approve --data "$DATA" > "$T/out" &
CLI=$!; ab_track_pid "$CLI"
DEADLINE=$((SECONDS + 30))
while [ "$SECONDS" -lt "$DEADLINE" ]; do
    [ -s "$T/out" ] && break
    kill -0 "$CLI" 2>/dev/null || break
    sleep 0.1
done
[ -s "$T/out" ] || { result FAIL "precondition: j8b approve CLI produced no output within 30 s; see $T/out"; exit 1; }
# A result in the file (as 0.12.0 wrote it) is never printed: only the outcome.
approval approved '{"decidedBy":"cli", "outcome":"ok", "result":{"content":[{"type":"text", "text":"done\u001b[2K\r\nap-000002: denied\u009b1A"}]}}'
ab_wait_or_fail "$CLI" 180; wait "$CLI"; RC=$?
check "j8b ...nor what approve prints" eval 'is "$RC" 0 && is "$(ab_count < "$T/out")" 2 && plain_file "$T/out" &&
    grep -qxF "approved - the call ran" "$T/out" && ! grep -q denied "$T/out"'
rm -f "$DATA/state/approvals.json"

TYPO=$T/typo
for cmd in "token renew root" "token operator revoke root" "token oauth revoke $GRANT"; do
    # shellcheck disable=SC2086
    "$SBIN" $cmd --data "$TYPO" >/dev/null 2>"$T/err"; RC=$?
    check "j9 $cmd with a wrong --data says so and makes nothing" eval \
        'is "$RC" 1 && grep -qE "no (operator named|AI client with id)" "$T/err" && [ ! -e "$TYPO" ]'
done
"$SBIN" token operator new root --role admin --data "$TYPO" >/dev/null
check "j9b token operator new makes it" [ -s "$TYPO/config/operators.json" ]

if [ "$(id -u)" != 0 ]; then
    chmod 400 "$DATA/operators.lock"
    check "j10 a lock file that can only be read is enough" eval '"$SBIN" token renew root --data "$DATA" >/dev/null 2>&1'
    chmod 000 "$DATA/operators.lock"
    "$SBIN" token renew root --data "$DATA" > "$T/out" 2>&1; RC=$?
    check "j10b one that cannot be opened: the file and its owner are named" eval \
        'is "$RC" 1 && grep -qF "$DATA/operators.lock: Permission denied (it belongs to $(id -un))" "$T/out"'
fi
rm -f "$DATA/operators.lock"
ln -s "$T/elsewhere" "$DATA/operators.lock"
"$SBIN" token renew root --data "$DATA" > "$T/out" 2>&1; RC=$?
check "j10c a symbolic link is not followed" eval 'is "$RC" 1 && grep -q "symbolic link" "$T/out" && [ ! -e "$T/elsewhere" ]'
"$SBIN" token agent new 'bad id' --data "$T/data4" > "$T/out" 2>&1; RC=$?
check "j10d token agent new refuses an id the server would not take" \
    eval 'is "$RC" 1 && grep -qF "invalid app id '"'bad id'"'" "$T/out" && ! grep -q "tc-" "$T/out"'

echo
echo "summary:"
printf '  %s\n' ${RESULTS[@]+"${RESULTS[@]}"}
echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
[ "$FAILS" = 0 ]
