#!/usr/bin/env bash
# Tenant E2E state over real HTTP; no venue or dashboard assets are involved.
# Usage: e2e-state-smoke.sh [anchorbolt-server]. KEEP=1 keeps diagnostics.
set +x
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
source "$HERE/lib/portable.sh"
source "$HERE/lib/ports.sh"
SBIN=${1:-${ANCHORBOLT_SERVER:-$(ab_bin "$HERE/../../server" anchorbolt-server)}}
[ -x "$SBIN" ] || { echo 'build server/ or pass anchorbolt-server' >&2; exit 2; }
SBIN=$(cd "$(dirname "$SBIN")" && pwd)/$(basename "$SBIN")
for tool in python3 curl jq; do command -v "$tool" >/dev/null || { echo "needs $tool" >&2; exit 2; }; done
pick_port PORT
T=$(mktemp -d "${TMPDIR:-/tmp}/ab-e2e-state.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P)
export HOME=$T/home XDG_STATE_HOME=$T/state XDG_CONFIG_HOME=$T/config TMPDIR=$T
export AB_CHILDREN=$T/children.pids
mkdir -p "$HOME" "$XDG_STATE_HOME" "$XDG_CONFIG_HOME"
: > "$AB_CHILDREN"
unset http_proxy https_proxy all_proxy HTTP_PROXY HTTPS_PROXY ALL_PROXY
export NO_PROXY=127.0.0.1 no_proxy=127.0.0.1
DATA=$T/data
URL=http://127.0.0.1:$PORT
SERVE_PID= COOKIE= CODE= PASS=0 FAIL=0
check() {
    local label=$1; shift
    if "$@"; then PASS=$((PASS + 1)); echo "PASS $label"; else FAIL=$((FAIL + 1)); echo "FAIL $label"; fi
}
cleanup() {
    ab_cleanup_children || FAIL=$((FAIL + 1))
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
    echo "$PASS passed, $FAIL failed"
    [ "$FAIL" = 0 ]
}
trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
stop() {
    if [ -n "$SERVE_PID" ]; then
        kill "$SERVE_PID" 2>/dev/null
        ab_wait_or_fail "$SERVE_PID" 20 || { FAIL=$((FAIL + 1)); exit 1; }
        wait "$SERVE_PID" 2>/dev/null
        SERVE_PID=
    fi
}
serve() {
    "$SBIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 "$@" >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!; ab_track_pid "$SERVE_PID"
    for _ in $(seq 100); do
        kill -0 "$SERVE_PID" 2>/dev/null || break
        curl -s --max-time 2 -o /dev/null "$URL/" && return 0
        sleep 0.1
    done
    check 'serve starts' false
    exit 1
}
req() {
    local method=$1 path=$2; shift 2
    CODE=$(curl -s --max-time 10 -o "$T/body" -D "$T/headers" -w '%{http_code}' \
        -X "$method" -H "Cookie: $COOKIE" -H 'Content-Type: application/json' "$@" "$URL$path")
}
no_statement_bytes() { ! grep -Fq -f "$T/material/rot12" -f "$T/material/off2" -f "$T/material/rot23" -f "$T/material/short13" "$T/body"; }
body() { jq -e "$1" "$T/body" >/dev/null 2>&1; }
status() { [ "$CODE" = "$1" ]; }
error_is() { status "$1" && body '.error == "'"$2"'" and (.message | type == "string")'; }
capture_cookie() {
    sed -n 's/^[Ss]et-[Cc]ookie: abtoken=\([^;]*\);.*/abtoken=\1/p' "$T/headers" | head -1
}
login() {
    jq -nc --rawfile token "$T/$1.token" '{token:($token|rtrimstr("\n"))}' > "$T/login.json"
    COOKIE=
    req POST /api/login --data-binary "@$T/login.json"
    check "login $1" status 200
    COOKIE=$(capture_cookie)
    printf '%s\n' "$COOKIE" > "$T/$1.cookie"
}
post_enable() { req POST /api/e2e/enable --data-binary "@$T/enable.json"; }
post_statement() {
    jq -nc --rawfile statement "$T/material/$1" '{statement:($statement|rtrimstr("\n"))}' > "$T/statement.json"
    req POST /api/e2e/statements --data-binary "@$T/statement.json"
}
"$SBIN" e2e-state-selftest --make "$T/material" smoke-tenant > "$T/make.log" 2>&1 || exit 1
jq -nc --rawfile keys "$T/material/k1.keys" '{tenantId:"smoke-tenant",keys:($keys|rtrimstr("\n")),deleteBefore:false}' > "$T/enable.json"
for role in admin operator viewer; do
    "$SBIN" token operator new "$role" --role "$role" --data "$DATA" > "$T/mint.log" 2>&1 || exit 1
    sed -n 's/.*\(op-[0-9a-f]*\).*/\1/p' "$T/mint.log" | head -1 > "$T/$role.token"
    [ -s "$T/$role.token" ] || exit 1
    rm -f "$T/mint.log"
done
"$SBIN" token operator new scoped --role admin --scope app:one --data "$DATA" > "$T/mint.log" 2>&1 || exit 1
sed -n 's/.*\(op-[0-9a-f]*\).*/\1/p' "$T/mint.log" | head -1 > "$T/scoped.token"
[ -s "$T/scoped.token" ] || exit 1
rm -f "$T/mint.log"
serve --e2e-tenant-id smoke-tenant
login admin
ADMIN=$COOKIE
req GET /api/e2e
check 'without preview: none and cannot enable' body '.state == "none" and .canEnable == false'
post_enable
check 'without preview enable refused' error_is 403 not_available
check 'without preview creates no e2e directory' test ! -e "$DATA/state/e2e"
stop
serve --e2e-preview --e2e-tenant-id smoke-tenant
COOKIE=
req GET /api/e2e
check 'anonymous GET refused' status 401
post_enable
check 'anonymous POST refused' status 401
login viewer
req GET /api/e2e
check 'viewer GET works' status 200
check 'viewer sees none, tenant id and unchecked sign-in' body '.state == "none" and .canEnable and .tenantId == "smoke-tenant" and .signInCheck == "not_checked"'
post_enable
check 'viewer cannot enable' error_is 403 forbidden
login operator
post_enable
check 'operator cannot enable' error_is 403 forbidden
login scoped
post_enable
check 'scoped admin cannot enable' error_is 403 forbidden
COOKIE=$ADMIN
req POST /api/admin/share/new -d '{}'
check 'share created' status 200
SHARE=$(jq -r '.token' "$T/body")
COOKIE="abshare=$SHARE; $ADMIN"
req GET /api/e2e
check 'share overlay refused' status 403
post_enable
check 'share cannot enable' status 403
COOKIE=$ADMIN
cp "$T/enable.json" "$T/original.json"
jq '.tenantId="changed"' "$T/original.json" > "$T/enable.json"
post_enable
check 'wrong tenant refused' error_is 409 tenant_id_changed
jq 'del(.deleteBefore)' "$T/original.json" > "$T/enable.json"
post_enable
check 'missing deleteBefore refused' error_is 400 bad_request
jq '.deleteBefore="false"' "$T/original.json" > "$T/enable.json"
post_enable
check 'non-bool deleteBefore refused' status 400
jq '.deleteBefore=true' "$T/original.json" > "$T/enable.json"
post_enable
check 'deletion unsupported' error_is 501 not_supported
cp "$T/original.json" "$T/enable.json"
post_enable
check 'enable succeeds' status 200
check 'enable reports changed, on and unchecked sign-in' body '.state == "on" and .changed and .generation == 0 and .signInCheck == "not_checked"'
post_enable
check 'same enable succeeds unchanged' body '.state == "on" and .changed == false'
jq --rawfile keys "$T/material/k2.keys" '.keys=($keys|rtrimstr("\n"))' "$T/original.json" > "$T/enable.json"
post_enable
check 'other keys refused while on' error_is 409 already_on
stop
serve --e2e-preview --e2e-tenant-id another-id
req GET /api/e2e
check 'restart preserves chain and tenant id' body '.state == "on" and .tenantId == "smoke-tenant" and .generation == 0'
req POST /api/e2e/statements -d '{"statement":"bad"}'
check 'malformed statement refused' error_is 400 bad_statement
post_statement bad-signature
check 'bad signature refused' error_is 409 bad_signature
post_statement wrong-tenant
check 'statement tenant mismatch refused' error_is 409 wrong_tenant
post_statement unrelated
check 'unrelated signer refused' error_is 409 not_from_head
post_statement rot23
check 'future key cannot rotate head' error_is 409 not_from_head
post_statement jump
check 'generation jump refused' error_is 409 generation_step_too_large
post_statement rot12
check 'rotation succeeds' body '.state == "on" and .generation == 1 and .changed'
post_statement rot12
check 'rotation retry succeeds unchanged' body '.changed == false and .generation == 1'
post_statement old-key
check 'previous key cannot be reused' error_is 409 key_used_before
post_statement expired
check 'expired off refused' error_is 409 expired
post_statement too-high
check 'generation above signer range refused' error_is 400 generation_too_high
post_statement off2
check 'off succeeds' body '.state == "off" and .generation == 2 and .changed'
post_enable
check 'enable while off needs statement even with head keys' error_is 409 needs_statement
post_statement rot12
check 'old generation refused' error_is 409 old_generation
stop
serve
post_statement rot23
check 'rotation without preview turns on again' body '.state == "on" and .generation == 3 and .changed'
post_statement short13
check 'shortcut accepted' body '.generation == 4 and .changed and .chain[-1].shortcut and .state == "on"'
post_statement short13-again
check 'second shortcut refused' error_is 409 shortcut_used
req GET /api/e2e
check 'GET contains no statements' body 'all(.chain[]; has("statement") | not)'
check 'GET never exposes raw statement bytes' no_statement_bytes
check 'GET has one head and five summaries' body '(.head.keys | length) > 0 and (.head.keyId | length) == 32 and (.chain | length) == 5'
check 'admin GET includes names and entry counts' body 'all(.chain[]; has("by")) and .entriesUsed == 5 and .entriesMax == 1024'
COOKIE=$(cat "$T/viewer.cookie")
req GET /api/e2e
check 'viewer GET of populated chain works' status 200
check 'viewer GET hides operator names in all five rows' body '(.chain | length) == 5 and all(.chain[]; (has("by") | not) and (tostring | contains("admin") | not))'
COOKIE=$ADMIN
stop
printf '%s' 'damaged chain' > "$DATA/state/e2e/chain.json"
cp "$DATA/state/e2e/chain.json" "$T/damaged"
serve
req GET /api/e2e
check 'damaged chain starts unreadable' body '.state == "unreadable" and .canEnable == false'
post_enable
check 'damaged chain enable refused' error_is 500 unreadable
post_statement rot12
check 'damaged chain statement refused' error_is 500 unreadable
check 'damaged bytes unchanged' cmp -s "$DATA/state/e2e/chain.json" "$T/damaged"
stop
DATA=$T/open
COOKIE=
serve --open --e2e-preview --e2e-tenant-id smoke-tenant
post_enable
check 'open mode cannot enable' error_is 403 sign_in_required
post_statement rot12
check 'open mode cannot submit statements' error_is 403 sign_in_required
stop
[ "$FAIL" = 0 ]
