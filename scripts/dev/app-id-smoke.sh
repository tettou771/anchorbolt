#!/usr/bin/env bash
# Unknown and stale app identities: supervision, ownership, replay and commands.
# Usage: app-id-smoke.sh VENUE
# KEEP=1 retains fixtures and diagnostics. Tokens are never printed.
set +x
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
source "$HERE/lib/portable.sh"
source "$HERE/lib/ports.sh"
BIN=${1:-}
if [ "$#" != 1 ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <anchorbolt binary>" >&2
    exit 2
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
SBIN=${ANCHORBOLT_SERVER:-$(ab_bin "$HERE/../../server" anchorbolt-server)}
[ -x "$SBIN" ] || { echo 'build server/ or set ANCHORBOLT_SERVER' >&2; exit 2; }
SBIN=$(cd "$(dirname "$SBIN")" && pwd)/$(basename "$SBIN")
for tool in python3 curl jq; do command -v "$tool" >/dev/null || { echo "needs $tool" >&2; exit 2; }; done
pick_port PORT PROXY_PORT MCP_PORT HOOK_PORT
T=$(mktemp -d "${TMPDIR:-/tmp}/ab-app-id.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P)
export TMPDIR=$T AB_CHILDREN=$T/children.pids ANCHORBOLT_TEST_WHOAMI_SEC=2
: > "$AB_CHILDREN"
# Ignore inherited onboarding and proxy settings; every request stays on loopback.
unset ANCHORBOLT_TOKEN ANCHORBOLT_SERVER TRUSSC_MCP_TOKEN
unset http_proxy https_proxy all_proxy HTTP_PROXY HTTPS_PROXY ALL_PROXY
export NO_PROXY=127.0.0.1 no_proxy=127.0.0.1
export ANCHORBOLT_TEST_RD_ROOT=$T/no-remote-desktop
ab_no_remote_desktop "$T" || exit 2
mkdir -p "$ANCHORBOLT_TEST_RD_ROOT"
HELPER=$HERE/apps/log_folders.py
URL=http://127.0.0.1:$PROXY_PORT
REAL_URL=http://127.0.0.1:$PORT
SERVE_PID= PROXY_PID= START_PID= HOOK_PID=
FAILS=0 SKIPS=0 RESULTS=()
log() { echo "[$(date +%H:%M:%S)] $*"; }
result() {
    RESULTS+=("$1 $2")
    log "$1 $2"
    case $1 in FAIL) FAILS=$((FAILS + 1)) ;; SKIP) SKIPS=$((SKIPS + 1)) ;; esac
}
check() { local label=$1; shift; if "$@"; then result PASS "$label"; else result FAIL "$label"; fi; }
require() { local label=$1; shift; if ! "$@"; then result FAIL "$label"; exit 1; fi; }
summary() {
    echo 'summary:'
    for line in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $line"; done
    echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
}
cleanup() {
    ab_cleanup_children || return 1
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}
# Cleanup precedes the summary so its count is always the last output line.
trap 'rc=$?; if ! cleanup; then result FAIL cleanup; rc=1; fi; summary; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
py() { python3 -I "$HELPER" "$@"; }
idpy() { python3 -I "$HERE/apps/app_id.py" "$@"; }
switch_proxy() { printf '%s\n' "$1" > "$CASE/proxy/mode.next"; mv "$CASE/proxy/mode.next" "$CASE/proxy/mode"; }
mint() {
    require "token minted for $1" sh -c '"$1" token agent new "$2" --data "$3" > "$4" 2>&1' \
        sh "$SBIN" "$1" "$DATA" "$CASE/mint.out"
    grep -o 'tc-[0-9a-f]*' "$CASE/mint.out" | head -1 > "$CASE/$1.token"
    chmod 600 "$CASE/$1.token"
    rm -f "$CASE/mint.out"
    require "token captured for $1" test -s "$CASE/$1.token"
}
server_ready() { kill -0 "$SERVE_PID" 2>/dev/null && curl -sf --max-time 2 -o /dev/null "$REAL_URL/"; }
new_case() {
    CASE=$T/$1 DATA=$T/$1/data
    export HOME=$CASE/home XDG_STATE_HOME=$CASE/state XDG_CONFIG_HOME=$CASE/config
    mkdir -p "$HOME" "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$CASE/bin" "$CASE/runs" "$CASE/proxy"
    STATE=$(ab_state_base)
    APP=$CASE/bin/identity-app
    printf '#!/bin/sh\nexec python3 -I "$LF_HELPER" app\n' > "$APP"
    chmod +x "$APP"
    SF=$(dirname "$(ab_log_folder "$STATE" "$APP")")
    IDENTITY=$SF/anchorbolt.token.json
    printf '{}\n' > "$CASE/folders.json"
    mint r1; mint r2
    switch_proxy pass
    "$SBIN" serve --open --data "$DATA" --port "$PORT" --bind 127.0.0.1 > "$CASE/server.log" 2>&1 &
    SERVE_PID=$!; ab_track_pid "$SERVE_PID"
    require 'server ready' ab_wait_until 30 server_ready
    python3 -I "$HERE/apps/app_id.py" proxy "$PROXY_PORT" "$PORT" "$CASE/proxy" > "$CASE/proxy.log" 2>&1 &
    PROXY_PID=$!; ab_track_pid "$PROXY_PID"
    require 'proxy ready' ab_wait_until 10 test -f "$CASE/proxy/ready"
}
stop_process() {
    kill -TERM "$1"
    ab_wait_or_fail "$1" 20
    wait "$1" 2>/dev/null
}
end_case() {
    stop_process "$PROXY_PID"; PROXY_PID=
    stop_process "$SERVE_PID"; SERVE_PID=
}
# Run name, expected owner, log folder suffix, then optional start arguments.
# No server/token arguments means a genuine saved-identity start.
start_app() {
    RUN=$CASE/runs/$1 OWNER=$2
    FOLDER=$(ab_log_folder "$STATE" "$APP" "$3")
    shift 3
    mkdir -p "$RUN"
    printf '30\n' > "$RUN/target"
    LF_HELPER=$HELPER LF_RUN_DIR=$RUN LF_APP=$OWNER \
        python3 -I "$HELPER" exec "$BIN" start -p "$APP" --port "$MCP_PORT" \
        --watchdog-timeout 3 --no-screenshots "$@" > "$RUN/console.log" 2>&1 &
    START_PID=$!; ab_track_pid "$START_PID"
    require 'app wrote numbered lines' ab_wait_until 30 py ready "$RUN" 30
    require 'heartbeat spooled' ab_wait_until 30 py spooled-heartbeat "$FOLDER" "$RUN"
    # Revoked runs stay spooled but must never be included among delivered rows.
    if [ "$OWNER" != revoked ]; then
        require 'register expected owner' py register "$CASE" "$FOLDER" "$OWNER"
        require 'capture records before delivery or restart' py capture "$CASE"
    fi
}
child_pid() { jq -r .pid "$RUN/current.json"; }
beat() { require "$OWNER heartbeat stored" ab_wait_until 40 py heartbeat "$CASE" "$OWNER" "$RUN"; }
pair_is() { idpy identity "$IDENTITY" "$1" "$CASE/$1.token" "$URL"; }
pair_arrived() { require "identity saved as $1" ab_wait_until 30 pair_is "$1"; }
stop_app() {
    local limit=${1:-20} rc
    kill -TERM "$START_PID"
    require "start stopped within $limit seconds" ab_wait_pid "$START_PID" "$limit"
    wait "$START_PID" 2>/dev/null; rc=$?
    check 'start exit status 0' test "$rc" = 0
    ab_wait_or_fail "$(child_pid)" 10
    START_PID=
    if [ "$OWNER" != revoked ]; then require 'capture final records' py capture "$CASE"; fi
}
settle() {
    require 'lines, events and heartbeats delivered exactly once to their owner' ab_wait_until 60 py verify "$CASE" exact
    # verify inspects all registered owners; also check the unused roster entries.
    local id
    for id in r1 r2; do
        if ! grep -q "\"$id\"" "$CASE/folders.json"; then
            check "$id has no data from this case" idpy empty-app "$CASE" "$id"
        fi
    done
}
save_r1() {
    start_app saved r1 1 --server "$URL" --token "$(cat "$CASE/r1.token")"
    pair_arrived r1; beat; stop_app
    cp "$IDENTITY" "$CASE/identity.before"
}
offline_window() {
    require 'supervisor and app stay up for at least six seconds' idpy alive-window "$START_PID" "$(child_pid)" 6
}
kill_child() {
    local old
    old=$(child_pid)
    require 'capture records before child kill' py capture "$CASE"
    require 'SIGKILL child' ab_kill_pid KILL "$old"
    require 'child restarted and wrote new numbered lines' ab_wait_until 30 py ready "$RUN" 30 "$old"
    require 'replacement heartbeat spooled' ab_wait_until 30 py spooled-heartbeat "$FOLDER" "$RUN"
    require 'capture restart records' py capture "$CASE"
}
late_id() {
    switch_proxy pass
    pair_arrived "$OWNER"; beat
    check 'late identity announcement once' idpy once "$RUN/console.log" 'sending what was kept'
}
restart_ok() { jq -e '.ok == true' "$CASE/restart.json" >/dev/null; }

log "temp dir $T"
log 'a. replacement token and subsequent plain start use r2'
new_case a
save_r1
start_app replacement r2 2 --token "$(cat "$CASE/r2.token")"
pair_arrived r2; beat; stop_app
check 'a. no 401 after r2 arrived' idpy no-401-after-id "$RUN/console.log" r2
settle
start_app plain r2 2
pair_arrived r2; beat; stop_app
settle
end_case

log 'b. revoked token keeps the saved identity and supervision'
new_case b
save_r1
mint revoked
require 'revoke third app token' sh -c '"$1" token agent revoke revoked --data "$2" > "$3" 2>&1' \
    sh "$SBIN" "$DATA" "$CASE/revoke.out"
start_app refused revoked 2 --token "$(cat "$CASE/revoked.token")"
require 'revoked token reason' ab_wait_until 20 grep -q 'the server does not know this token: it was revoked, or --server is another server' "$RUN/console.log"
offline_window
check 'b. reason said once across retries' idpy once "$RUN/console.log" 'no app id from the fleet server yet:'
check 'b. saved identity byte-for-byte unchanged while waiting' cmp -s "$IDENTITY" "$CASE/identity.before"
stop_app
check 'b. saved identity unchanged after stop' cmp -s "$IDENTITY" "$CASE/identity.before"
check 'b. revoked records remain spooled' idpy unsent "$FOLDER"
check 'b. revoked app has no server data' idpy empty-app "$CASE" revoked
mv "$RUN" "$CASE/refused-run"
start_app plain r1 1
pair_arrived r1; beat; stop_app
settle
end_case

log 'c. stale saved id is corrected after refusal without restarting the app'
new_case c
require 'seed r1 id with r2 token' py seed "$SF" "$APP" "$URL" "$CASE/r2.token" r1
start_app stale r2 1
require 'stale pair refused' ab_wait_until 30 grep -q 'server refused.*HTTP 401' "$RUN/console.log"
pair_arrived r2; beat
check 'c. identity correction said once' idpy once "$RUN/console.log" "the fleet server knows this token as 'r2', not 'r1'; going on as 'r2'"
stop_app
check 'c. no child restart during correction' idpy one-child "$RUN"
settle
start_app plain r2 1
beat; stop_app
check 'c. second plain start sees no refusal' idpy no-refusal "$RUN/console.log"
settle
end_case

log 'd. unknown identity keeps supervision and replays after an outage'
new_case d
switch_proxy down
start_app offline r2 1 --server "$URL" --token "$(cat "$CASE/r2.token")"
offline_window
kill_child
check 'd. no identity file while down' test ! -e "$IDENTITY"
check 'd. records remain spooled' idpy unsent "$FOLDER"
late_id
stop_app; settle
end_case

log 'e. replacement token while down preserves the old pair until confirmed'
new_case e
save_r1
switch_proxy down
start_app replacement r2 2 --token "$(cat "$CASE/r2.token")"
offline_window
check 'e. identity unchanged while down' cmp -s "$IDENTITY" "$CASE/identity.before"
late_id
stop_app; settle
end_case

log 'f. whoami failures retry without records, log, control or live requests'
new_case f
switch_proxy whoami500
start_app busy r2 1 --server "$URL" --token "$(cat "$CASE/r2.token")"
offline_window
check 'f. several whoami attempts and no other endpoint' idpy only-whoami "$CASE/proxy/counts.json"
check 'f. busy reason said once' idpy once "$RUN/console.log" 'whoami failed (HTTP 500)'
check 'f. no identity file' test ! -e "$IDENTITY"
late_id
check 'f. records, log and control requests now flow' ab_wait_until 30 idpy sending "$CASE/proxy/counts.json"
stop_app; settle
end_case

log 'g. TERM while waiting exits cleanly and the next start replays the spool'
new_case g
switch_proxy down
start_app first r2 1 --server "$URL" --token "$(cat "$CASE/r2.token")"
require 'waiting reason appeared' ab_wait_until 15 grep -q 'no app id from the fleet server yet: server unreachable' "$RUN/console.log"
stop_app 5
check 'g. first run remains spooled' idpy unsent "$FOLDER"
check 'g. first run saved no identity' test ! -e "$IDENTITY"
switch_proxy pass
# No pair was saved: the next start needs the same explicit credentials.
start_app second r2 1 --server "$URL" --token "$(cat "$CASE/r2.token")"
pair_arrived r2; beat; stop_app; settle
end_case

log 'h. dashboard restart reaches the app after a late id'
new_case h
switch_proxy down
start_app late r2 1 --server "$URL" --token "$(cat "$CASE/r2.token")"
require 'waiting reason appeared' ab_wait_until 15 grep -q 'no app id from the fleet server yet:' "$RUN/console.log"
late_id
old=$(child_pid)
require 'h. command channel connected' ab_wait_until 15 idpy sending "$CASE/proxy/counts.json"
require 'capture before dashboard restart' py capture "$CASE"
require 'dashboard restart request answered' curl -sf --max-time 35 -o "$CASE/restart.json" \
    -H 'Content-Type: application/json' -d '{"action":"restart"}' "$REAL_URL/api/command/r2"
check 'h. dashboard restart succeeded' restart_ok
require 'h. app restarted after dashboard command' ab_wait_until 30 py ready "$RUN" 30 "$old"
beat
check 'h. restart event stored' ab_wait_until 30 py restart-event "$CASE" r2
stop_app; settle
end_case

log 'i. venue webhook uses the binary name before identity and app id afterwards'
new_case i
: > "$CASE/notify.jsonl"
python3 -I "$HELPER" webhook "$HOOK_PORT" "$CASE/notify.jsonl" > "$CASE/hook.log" 2>&1 &
HOOK_PID=$!; ab_track_pid "$HOOK_PID"
require 'venue webhook receiver ready' ab_wait_http "http://127.0.0.1:$HOOK_PORT/" 10
printf '{"sinks":[{"url":"http://127.0.0.1:%s/hook"}]}\n' "$HOOK_PORT" > "$CASE/venue.json"
switch_proxy down
start_app webhook r2 1 --server "$URL" --token "$(cat "$CASE/r2.token")" --config "$CASE/venue.json"
kill_child
before=$(child_pid)
check 'i. before identity, up webhook names the binary' ab_wait_until 20 idpy hook "$CASE/notify.jsonl" identity-app up "$before"
check 'i. identity still unknown' test ! -e "$IDENTITY"
late_id
kill_child
after=$(child_pid)
check 'i. after identity, up webhook names r2' ab_wait_until 20 idpy hook "$CASE/notify.jsonl" r2 up "$after"
beat; stop_app; settle
stop_process "$HOOK_PID"; HOOK_PID=
end_case

[ "$FAILS" = 0 ]
