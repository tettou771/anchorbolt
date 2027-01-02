#!/usr/bin/env bash
# Log folder ownership, resets, crashes, old-layout isolation, and two binaries
# sharing one token across returns, including equal-length logs across renewed
# reset modes and exact webhook delivery, token renewal and takeover across power
# cuts, recovered --log-dir, and rejected older identities (Linux/macOS).
# Usage: log-folders-smoke.sh VENUE [VENUE_0_16_0_OR_OLDER]
# KEEP=1 retains fixtures and diagnostics. Tokens are never printed.
set +x
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
source "$HERE/lib/portable.sh"
source "$HERE/lib/ports.sh"
BIN=${1:-}
OLD=${2:-}
if [ ! -x "$BIN" ] || { [ -n "$OLD" ] && [ ! -x "$OLD" ]; }; then
    echo "usage: $0 <anchorbolt binary> [<0.16.0 or older binary>]" >&2
    exit 2
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
if [ -n "$OLD" ]; then OLD=$(cd "$(dirname "$OLD")" && pwd)/$(basename "$OLD"); fi
SBIN=${ANCHORBOLT_SERVER:-$(ab_bin "$HERE/../../server" anchorbolt-server)}
[ -x "$SBIN" ] || { echo "build server/ or set ANCHORBOLT_SERVER" >&2; exit 2; }
SBIN=$(cd "$(dirname "$SBIN")" && pwd)/$(basename "$SBIN")
for tool in python3 curl jq; do command -v "$tool" >/dev/null || { echo "needs $tool" >&2; exit 2; }; done
pick_port PORT MCP_A MCP_B HOOK_PORT
T=$(mktemp -d "${TMPDIR:-/tmp}/ab-log-folders.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P)
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
HELPER=$HERE/apps/log_folders.py
URL=http://127.0.0.1:$PORT
SERVE_PID= START_PID=
FAILS=0 SKIPS=0 RESULTS=()
log() { echo "[$(date +%H:%M:%S)] $*"; }
result() {
    RESULTS+=("$1 $2")
    log "$1 $2"
    case $1 in FAIL) FAILS=$((FAILS + 1)) ;; SKIP) SKIPS=$((SKIPS + 1)) ;; esac
}
check() { local label=$1; shift; if "$@"; then result PASS "$label"; else result FAIL "$label"; fi; }
check_state() {
    local label=$1; shift
    if "$@"; then result PASS "$label"
    else
        py evidence "$CASE" >> "$CASE/verify-evidence.out" 2>&1
        result FAIL "$label"
    fi
}
require() { local label=$1; shift; if ! "$@"; then result FAIL "$label"; exit 1; fi; }
summary() {
    echo 'summary:'
    for line in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $line"; done
    echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
}
cleanup() {
    ab_cleanup_children || return 1
    chmod -R u+rwX "$T" 2>/dev/null
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}
trap 'rc=$?; summary; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
py() { python3 -I "$HELPER" "$@"; }
state_env() {
    export HOME=$1/home XDG_STATE_HOME=$1/state XDG_CONFIG_HOME=$1/config
    mkdir -p "$HOME" "$XDG_STATE_HOME" "$XDG_CONFIG_HOME"
    STATE=$(ab_state_base)
}
new_case() {
    CASE=$T/$1 DATA=$T/$1/data
    mkdir -p "$CASE/runs" "$CASE/bin"
    state_env "$CASE"
    printf '{}\n' > "$CASE/folders.json"
    A=$CASE/bin/app-a B=$CASE/bin/app-b
    make_app "$A"; make_app "$B"
    mint a; mint b
}
make_app() {
    # Environment supplies the helper path, so paths with spaces remain literal.
    printf '#!/bin/sh\nexec python3 -I "$LF_HELPER" app\n' > "$1"
    chmod +x "$1"
}
mint() {
    "$SBIN" token agent new "$1" --data "$DATA" > "$CASE/mint.out" 2>&1 || return 1
    grep -o 'tc-[0-9a-f]*' "$CASE/mint.out" | head -1 > "$CASE/$1.token"
    chmod 600 "$CASE/$1.token"
    rm -f "$CASE/mint.out"
    require "token minted for $1" test -s "$CASE/$1.token"
}
server_ready() { kill -0 "$SERVE_PID" 2>/dev/null && curl -sf --max-time 2 -o /dev/null "$URL/"; }
start_server() {
    "$SBIN" serve --open --data "$DATA" --port "$PORT" --bind 127.0.0.1 >> "$CASE/server.log" 2>&1 &
    SERVE_PID=$!; ab_track_pid "$SERVE_PID"
    require 'server ready' ab_wait_until 30 server_ready
}
stop_server() {
    kill -TERM "$SERVE_PID"
    ab_wait_or_fail "$SERVE_PID" 20; wait "$SERVE_PID" 2>/dev/null
    SERVE_PID=
}
port_free() {
    python3 -I -c 'import socket, sys
s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", int(sys.argv[1])))' "$1" 2>/dev/null
}
# owner, executable, run name, line target, --log-dir (empty = default), port,
# folder suffix (local, 1, 2), optional older venue. Globals describe this run.
start_app() {
    OWNER=$1 APP=$2 RUN=$CASE/runs/$3 COUNT=$4 LOG_DIR=$5 MCP=$6 SUFFIX=$7
    local venue=${8:-$BIN}
    # The ports were picked minutes ago and are idle between two starts.
    if ! port_free "$MCP"; then log "port $MCP was taken by another program"; pick_port MCP; fi
    mkdir -p "$RUN"
    printf '%s\n' "$COUNT" > "$RUN/target"
    if [ "$venue" = "$BIN" ]; then
        FOLDER=$(ab_log_folder "${LOG_DIR:-$STATE}" "$APP" "$SUFFIX")
    elif [ -n "$LOG_DIR" ]; then FOLDER=$LOG_DIR
    else FOLDER=$STATE/$OWNER; fi
    if [ -n "${EFFECTIVE_FOLDER:-}" ]; then FOLDER=$EFFECTIVE_FOLDER; fi
    local args=(start -p "$APP" --watchdog-timeout 3 --no-screenshots --port "$MCP")
    if [ "$SUFFIX" = local ]; then args+=(--no-server)
    elif [ "${TOKEN_FILES:-0}" = 1 ]; then
        if [ "${SAVED_IDENTITY:-0}" = 1 ]; then
            py token-config "$RUN/venue.json" || exit 1
        else
            py token-config "$RUN/venue.json" "$CASE/$OWNER.token" || exit 1
            args+=(--server "$URL")
        fi
        args+=(--config "$RUN/venue.json")
    else args+=(--server "$URL" --token "$(cat "$CASE/$OWNER.token")"); fi
    if [ -n "$LOG_DIR" ]; then args+=(--log-dir "$LOG_DIR"); fi
    LF_HELPER=$HELPER LF_RUN_DIR=$RUN LF_APP=$OWNER \
        python3 -I "$HELPER" exec "$venue" "${args[@]}" > "$RUN/console.log" 2>&1 &
    START_PID=$!; ab_track_pid "$START_PID"
    printf '%s\n' "$START_PID" > "$RUN/venue.pid"
    if ! ab_wait_until 40 py ready "$RUN" "$COUNT"; then
        tail -5 "$RUN/console.log" | sed 's/^/  venue: /'   # e.g. a port somebody else took
        result FAIL "$3: app wrote numbered lines (see $RUN/console.log)"
        exit 1
    fi
    if [ "$SUFFIX" != local ] && [ "$FOLDER" != memory ]; then
        if [ "$venue" = "$BIN" ]; then py register "$CASE" "$FOLDER" "$OWNER" || exit 1; fi
        # Save takeover identities before the first heartbeat can retire their segment.
        if [ "${TOKEN_FILES:-0}" = 1 ]; then
            require "$3: capture records and takeover numbers" py capture "$CASE"
        fi
        if [ "${SHORT_CRASH:-0}" != 1 ]; then
            if [ "${TOKEN_FILES:-0}" = 1 ]; then
                require "$3: heartbeat spooled" ab_wait_until 30 py capture-heartbeat "$CASE" "$FOLDER" "$RUN"
            else require "$3: heartbeat spooled" ab_wait_until 30 py spooled-heartbeat "$FOLDER" "$RUN"; fi
        fi
    fi
}
stop_app() {  # PID, run directory; snapshots include stop events and app restarts.
    kill -TERM "$1"
    ab_wait_or_fail "$1" 30; wait "$1" 2>/dev/null
    ab_wait_or_fail "$(jq -r .pid "$2/current.json")" 10
    START_PID=
    if [ -s "$CASE/folders.json" ] && [ "$(cat "$CASE/folders.json")" != '{}' ]; then
        require 'capture records after stop' py capture "$CASE"
    fi
}
crash_app() {
    if [ -n "${CUT_WINDOW_RUN:-}" ]; then
        require 'kill venue group 1 to 2 seconds after first line' py kill-group "$1" "$CUT_WINDOW_RUN"
    else require 'kill venue process group' py kill-group "$1"; fi
    ab_wait_or_fail "$1" 15; wait "$1" 2>/dev/null
    START_PID=
    require 'capture crash records' py capture "$CASE"
}
settle() {
    local label=$1
    if ab_wait_until 90 py verify "$CASE" exact; then
        result PASS "$label: all own content exactly once, no foreign content"
    else
        py verify "$CASE" exact
        # CI already masks and uploads *.out files; no workflow change is needed.
        py evidence "$CASE" >> "$CASE/verify-evidence.out" 2>&1
        result FAIL "$label: delivery or ownership (see $CASE)"
    fi
}
beat() { require "$OWNER: heartbeat reaches server" ab_wait_until 40 py heartbeat "$CASE" "$OWNER" "$RUN"; }
start_together() {
    local label=$1
    start_app a "$A" a-together 40 '' "$MCP_A" 1; beat
    PID_A=$START_PID RUN_A=$RUN
    start_app a "$B" b-same-time 40 '' "$MCP_B" 1; beat
    PID_B=$START_PID RUN_B=$RUN
    require "$label. A detects the shared token" ab_wait_until 90 grep -qF 'another start sends' "$RUN_A/console.log"
    require "$label. B detects the shared token" ab_wait_until 90 grep -qF 'another start sends' "$RUN_B/console.log"
    sleep 3
}
hook_ready() { kill -0 "$HOOK_PID" 2>/dev/null && curl -sf --max-time 2 -o /dev/null "http://127.0.0.1:$HOOK_PORT/"; }
start_hook() {
    if ! port_free "$HOOK_PORT"; then log "port $HOOK_PORT was taken by another program"; pick_port HOOK_PORT; fi
    mkdir -p "$DATA/config"
    printf '[{"url":"http://127.0.0.1:%s/hook"}]\n' "$HOOK_PORT" > "$DATA/config/notify.json"
    : > "$CASE/notify.jsonl"
    python3 -I "$HELPER" webhook "$HOOK_PORT" "$CASE/notify.jsonl" > "$CASE/hook.log" 2>&1 &
    HOOK_PID=$!; ab_track_pid "$HOOK_PID"
    require 'webhook receiver ready' ab_wait_until 30 hook_ready
}
settle_hook() {
    local label=$1
    if ab_wait_until 45 py verify-webhooks "$CASE"; then
        result PASS "$label: restart, up and stop webhooks exactly once"
    else
        py verify-webhooks "$CASE"
        result FAIL "$label: webhook delivery (see $CASE/notify.jsonl)"
    fi
}
stop_hook() {
    kill -TERM "$HOOK_PID"
    ab_wait_or_fail "$HOOK_PID" 10; wait "$HOOK_PID" 2>/dev/null
    HOOK_PID=
}

log "temp dir $T"
# Case p compares a time from the app process with one from a later helper.
require 'helper clock is the same in every process' py clock-check
log 'a. sequential apps sharing one --log-dir, including unsent A content'
new_case a
D=$CASE/shared
start_server
start_app a "$A" a-online 40 "$D" "$MCP_A" 1; beat
stop_app "$START_PID" "$RUN"
stop_server
start_app a "$A" a-offline 25 "$D" "$MCP_A" 1
stop_app "$START_PID" "$RUN"
start_server
start_app b "$B" b-online 35 "$D" "$MCP_B" 1; beat
stop_app "$START_PID" "$RUN"
start_app a "$A" a-return 20 "$D" "$MCP_A" 1; beat
stop_app "$START_PID" "$RUN"
settle a
stop_server

log 'b. simultaneous apps, each child killed once'
new_case b
start_server
start_app a "$A" a 30 "$CASE/shared" "$MCP_A" 1; beat
PA=$START_PID RA=$RUN
start_app b "$B" b 30 "$CASE/shared" "$MCP_B" 1; beat
PB=$START_PID RB=$RUN
for pair in a b; do
    if [ "$pair" = a ]; then run=$RA; else run=$RB; fi
    pid=$(jq -r .pid "$run/current.json")
    ab_kill_pid KILL "$pid"
    require "$pair: child restarted and wrote lines" ab_wait_until 40 py ready "$run" 30 "$pid"
    require "$pair: replacement heartbeat stored" ab_wait_until 40 py heartbeat "$CASE" "$pair" "$run"
    check "$pair: restart event stored" ab_wait_until 30 py restart-event "$CASE" "$pair"
done
stop_app "$PA" "$RA"; stop_app "$PB" "$RB"
settle b
stop_server

log 'c. local binary named lobby and unrelated fleet id lobby'
new_case c
mint lobby
LOCAL=$CASE/bin/lobby
make_app "$LOCAL"
start_app local "$LOCAL" local 30 '' "$MCP_A" local
stop_app "$START_PID" "$RUN"
mv "$RUN" "$CASE/local-run"
start_server
start_app lobby "$A" fleet 30 '' "$MCP_A" 1; beat
stop_app "$START_PID" "$RUN"
settle c
check 'c. no legacy state/lobby created' test ! -e "$STATE/lobby"
check 'c. local content never sent' py absent "$DATA/apps" 'app=local ' "$LOCAL"
stop_server

log 'd. switch log dirs and return, with both shorter and longer same-day files'
for relation in shorter longer; do
    new_case "d-$relation"
    D1=$CASE/d1 D2=$CASE/d2
    start_server
    start_app a "$A" d1 300 "$D1" "$MCP_A" 1; beat
    stop_app "$START_PID" "$RUN"
    stop_server
    if [ "$relation" = shorter ]; then count=10; else count=1000; fi
    start_app a "$A" d2 "$count" "$D2" "$MCP_A" 1
    check "d. D2 $relation than the server position" py position "$FOLDER" "$DATA" a "$relation"
    start_server; beat
    stop_app "$START_PID" "$RUN"
    settle "d. D2 $relation"
    stop_server
    # Back in D1, but stopped before the server has taken anything from it.
    start_app a "$A" return-offline 5 "$D1" "$MCP_A" 1
    if [ "$relation" = shorter ]; then stop_app "$START_PID" "$RUN"; else crash_app "$START_PID"; fi
    start_app a "$A" return 5 "$D1" "$MCP_A" 1
    if [ "$relation" = shorter ]; then inverse=longer; else inverse=shorter; fi
    check "d. returning D1 $inverse than the server position" py position "$FOLDER" "$DATA" a "$inverse"
    start_server; beat
    stop_app "$START_PID" "$RUN"
    settle "d. return from D2 $relation"
    stop_server
done

log 'e. same binary, other token while offline, then each token returns'
new_case e
D=$CASE/shared
start_server
start_app a "$A" ta-first 40 "$D" "$MCP_A" 1; beat
stop_app "$START_PID" "$RUN"
stop_server
# start keeps the saved app id beside a new --token, so each switch of the app
# comes with the pairing of that app, as after --pair.
SF=$(dirname "$(ab_log_folder "$STATE" "$A")")
pair_as() { require "e. paired as $1" py seed "$SF" "$A" "$URL" "$CASE/$1.token" "$1"; }
pair_as b
start_app b "$A" tb-offline 35 "$D" "$MCP_A" 2
crash_app "$START_PID"
start_server
pair_as a
start_app a "$A" ta-return 25 "$D" "$MCP_A" 1; beat
stop_app "$START_PID" "$RUN"
check 'e. Tb has not arrived under Ta' py absent "$DATA/apps/a" 'app=b ' 'folderApp":"b'
pair_as b
start_app b "$A" tb-return 20 "$D" "$MCP_A" 2; beat
stop_app "$START_PID" "$RUN"
settle e
check 'e. only logs and logs-2' py folders "$(dirname "$FOLDER")" logs logs-2
stop_server

log 'f. crash before any reply, and five seconds after the first accepted batch'
for when in pending accepted; do
    new_case "f-$when"
    D=$CASE/shared
    # As in proto-range, seed only a previously paired identity. This permits
    # the first ever log folder to start while whoami is unavailable.
    SF=$(dirname "$(ab_log_folder "$STATE" "$A")")
    require 'seed saved pairing' py seed "$SF" "$A" "$URL" "$CASE/a.token" a
    if [ "$when" = accepted ]; then start_server; fi
    start_app a "$A" first 50 "$D" "$MCP_A" 1
    if [ "$when" = pending ]; then
        check 'f. reset wish saved before any reply' ab_wait_until 30 py reset "$FOLDER" pending
    else
        require 'f. first batch accepted and reset cleared' ab_wait_until 30 py reset "$FOLDER" accepted
        accepted_at=$SECONDS   # one clock, this shell's: whole seconds, so 6 are at least 5
        beat
        # Time since acceptance is the condition under test, not a readiness delay.
        require 'f. five-second crash window' ab_wait_until 9 eval '[ "$((SECONDS - accepted_at))" -ge 6 ]'
    fi
    crash_app "$START_PID"
    if [ "$when" = pending ]; then
        check 'f. pending reset survived SIGKILL' py reset "$FOLDER" pending
        start_server
    fi
    start_app a "$A" second 40 "$D" "$MCP_A" 1; beat
    stop_app "$START_PID" "$RUN"
    settle "f. $when"
    stop_server
done

log 'g. same binary and token in two state dirs, simultaneous locks'
new_case g
D=$CASE/shared
start_server
for round in 1 2; do
    state_env "$CASE/state-a"
    if [ "$round" = 1 ]; then first=1 second=2; else first=2 second=1; fi
    start_app a "$A" "a-$round" 20 "$D" "$MCP_A" "$first"
    PA=$START_PID RA=$RUN FA=$FOLDER
    state_env "$CASE/state-b"
    start_app a "$A" "b-$round" 20 "$D" "$MCP_B" "$second"
    PB=$START_PID RB=$RUN FB=$FOLDER
    check "g. round $round: exactly two folders" py folders "$(dirname "$FA")" logs logs-2
    check "g. round $round: both folder locks held" py locks "$FA" "$FB"
    if [ "$(ab_os)" = linux ]; then
        check "g. round $round: A lock not inherited" py fds "$PA" "$(jq -r .pid "$RA/current.json")" "$FA"
        check "g. round $round: B lock not inherited" py fds "$PB" "$(jq -r .pid "$RB/current.json")" "$FB"
    else result SKIP "g. round $round: /proc descriptor checks (Linux only)"; fi
    stop_app "$PA" "$RA"; stop_app "$PB" "$RB"
done
stop_server

log 'h. legacy files are left alone and new same-day files reset the server position'
for layout in explicit default; do
    for relation in shorter longer; do
        new_case "h-$layout-$relation"
        D=$CASE/shared
        if [ "$layout" = default ]; then D=; LEGACY=$STATE/a
        else LEGACY=$D; fi
        NEW=$(ab_log_folder "${D:-$STATE}" "$A")
        EXCLUDE=$(dirname "$NEW")
        start_server
        if [ -n "$OLD" ]; then
            if [ "$relation" = shorter ]; then old_count=800; new_count=10
            else old_count=10; new_count=800; fi
            start_app a "$A" old "$old_count" "$D" "$MCP_A" 1 "$OLD"; beat
            require 'h. old app lines accepted' ab_wait_until 60 py run-stored "$CASE" a "$RUN"
            stop_server
            printf '%s\n' "$((old_count + 25))" > "$RUN/target.next"
            mv "$RUN/target.next" "$RUN/target"
            require 'h. old content remains unsent' ab_wait_until 20 py ready "$RUN" "$((old_count + 25))"
            stop_app "$START_PID" "$RUN"
            mv "$RUN" "$CASE/old-run"
            py baseline "$CASE" a
            py inventory "$LEGACY" "$EXCLUDE" "$CASE/old-files.json"
            start_app a "$A" new "$new_count" "$D" "$MCP_A" 1
            check "h. $layout: new file $relation, same day name" py position "$NEW" "$DATA" a "$relation"
            start_server; beat
        else
            require 'h. hand-made legacy layout' py legacy "$LEGACY"
            py inventory "$LEGACY" "$EXCLUDE" "$CASE/old-files.json"
            start_app a "$A" new 30 "$D" "$MCP_A" 1; beat
            result SKIP "h. $layout/$relation: real old binary and old server position (no older binary given)"
        fi
        stop_app "$START_PID" "$RUN"
        settle "h. $layout/$relation"
        check "h. $layout/$relation: old listing and checksums unchanged" py unchanged "$LEGACY" "$EXCLUDE" "$CASE/old-files.json"
        check "h. $layout/$relation: new folder used" test -s "$NEW/mark.json"
        if [ -z "$OLD" ]; then check "h. $layout/$relation: no legacy content sent" py no-legacy "$CASE"; fi
        stop_server
    done
done

log 'i. unusable --log-dir falls back to state, then memory, then recovers'
for obstruction in file mode link writable; do
    if [ "$obstruction" = mode ] && [ "$(id -u)" = 0 ]; then
        result SKIP 'i. mode 0500 fallback (root ignores directory write modes)'
        continue
    fi
    new_case "i-$obstruction"
    D=$CASE/shared
    PUBLIC=$(ab_log_folder "$D" "$A")
    FALLBACK=$(ab_log_folder "$STATE" "$A")
    mkdir -p "$D"
    case $obstruction in
        file) : > "$(dirname "$PUBLIC")" ;;
        mode) mkdir "$(dirname "$PUBLIC")"; chmod 500 "$(dirname "$PUBLIC")" ;;
        link) mkdir -m 700 "$CASE/elsewhere"; ln -s "$CASE/elsewhere" "$(dirname "$PUBLIC")" ;;
        writable) mkdir "$(dirname "$PUBLIC")"; chmod 777 "$(dirname "$PUBLIC")" ;;
    esac
    start_server
    EFFECTIVE_FOLDER=$FALLBACK start_app a "$A" fallback 30 "$D" "$MCP_A" 1
    beat
    check "i. $obstruction: state notice and path-free note" ab_wait_until 30 py fallback "$CASE" a "$RUN/console.log" "$FALLBACK" state
    stop_app "$START_PID" "$RUN"
    case $obstruction in
        link)
            check 'i. link: nothing in the folder it leads to, its mode unchanged' \
                eval '[ -z "$(ls -A "$CASE/elsewhere")" ] && [ "$(ab_stat "$CASE/elsewhere" mode)" = 700 ]'
            rm "$(dirname "$PUBLIC")" ;;
        writable)
            check 'i. writable: folder left as it was' \
                eval '[ -z "$(ls -A "$(dirname "$PUBLIC")")" ] && [ "$(ab_stat "$(dirname "$PUBLIC")" mode)" = 777 ]'
            chmod 755 "$(dirname "$PUBLIC")" ;;
        file) rm "$(dirname "$PUBLIC")" ;;
        mode) chmod 755 "$(dirname "$PUBLIC")" ;;
    esac
    start_app a "$A" recovered 30 "$D" "$MCP_A" 1; beat
    stop_app "$START_PID" "$RUN"
    settle "i. $obstruction recovered"
    check "i. $obstruction: --log-dir used again" test -s "$PUBLIC/mark.json"
    stop_server
done

# A disk that shows everything as writable for all, as FAT does.
new_case i-open
D=$CASE/shared
PUBLIC=$(ab_log_folder "$D" "$A")
mkdir -p "$PUBLIC"; chmod 777 "$D" "$(dirname "$PUBLIC")" "$PUBLIC"
ab_log_folder_mark "$PUBLIC" "$URL" "$(cat "$CASE/a.token")" || exit 1
chmod 777 "$(dirname "$PUBLIC")" "$PUBLIC"
start_server
start_app a "$A" open 30 "$D" "$MCP_A" 1; beat
stop_app "$START_PID" "$RUN"
settle 'i. open'
check 'i. open: a folder as open as --log-dir itself is used' \
    sh -c 'ls "$1"/app-*.log >/dev/null && ! grep -q "Logs and records are kept" "$2"' sh "$PUBLIC" "$RUN/console.log"
stop_server

if [ "$(id -u)" = 0 ]; then
    result SKIP 'i. memory fallback (root ignores directory write modes)'
else
    new_case i-memory
    start_server
    start_app a "$A" paired 30 "$CASE/pairing-logs" "$MCP_A" 1; beat
    stop_app "$START_PID" "$RUN"
    D=$CASE/recovery-logs
    PUBLIC=$(ab_log_folder "$D" "$A")
    FALLBACK=$(ab_log_folder "$STATE" "$A")
    mkdir -p "$(dirname "$PUBLIC")"
    chmod 500 "$(dirname "$PUBLIC")" "$(dirname "$FALLBACK")"
    touch "$CASE/memory"
    EFFECTIVE_FOLDER=memory start_app a "$A" memory 30 "$D" "$MCP_A" 1
    beat
    check 'i. memory notice and path-free note' ab_wait_until 30 py fallback "$CASE" a "$RUN/console.log" "$FALLBACK" memory
    require 'i. memory lines accepted before stopping' ab_wait_until 30 py run-stored "$CASE" a "$RUN"
    stop_app "$START_PID" "$RUN"
    chmod 755 "$(dirname "$PUBLIC")"
    chmod 700 "$(dirname "$FALLBACK")"
    start_app a "$A" recovered 30 "$D" "$MCP_A" 1; beat
    stop_app "$START_PID" "$RUN"
    settle 'i. memory recovered'
    check 'i. disk logs restored' test -s "$PUBLIC/mark.json"
    stop_server
fi

log 'j/k. permissions, where and private marks'
new_case jk
D=$CASE/shared
mkdir -p "$D"; chmod 755 "$D"
start_server
start_app a "$A" public 30 "$D" "$MCP_A" 1; beat
PUBLIC=$FOLDER
stop_app "$START_PID" "$RUN"
start_app a "$A" state 30 '' "$MCP_A" 1; beat
PRIVATE=$FOLDER
stop_app "$START_PID" "$RUN"
settle jk
check 'j. directory/file modes and umask 022' py modes "$PRIVATE" "$PUBLIC"
"$BIN" where > "$CASE/where.out" 2>&1
check 'k. where lists state logs with the accepted app id once' py where "$CASE/where.out" "$PRIVATE" a
check 'k. all marks contain hashes, no token and no URL' py marks "$T" "$URL"
stop_server

log 'l. two binaries with one token, one after the other'
new_case l-online
FA=$(ab_log_folder "$STATE" "$A") FB=$(ab_log_folder "$STATE" "$B")
start_hook
start_server
for turn in a-first b-first a-return b-return; do
    case $turn in a-*) app=$A; port=$MCP_A ;; b-*) app=$B; port=$MCP_B ;; esac
    start_app a "$app" "$turn" 40 '' "$port" 1; beat
    require 'l. capture before child restart' py capture "$CASE"
    pid=$(jq -r .pid "$RUN/current.json")
    ab_kill_pid KILL "$pid"
    require "l. $turn: child restarted and wrote lines" ab_wait_until 40 py ready "$RUN" 40 "$pid"
    require "l. $turn: replacement heartbeat spooled" ab_wait_until 30 py spooled-heartbeat "$FOLDER" "$RUN"
    require "l. $turn: restart and up spooled" ab_wait_until 30 py restarted-events "$CASE" "$RUN"
    beat
    stop_app "$START_PID" "$RUN"
    settle "l. $turn"
    settle_hook "l. $turn"
done
check 'l. both binaries retain their own folders' py shared-folders "$CASE" a "$FA" "$FB"
stop_server
check 'l. online webhooks after server drain' py verify-webhooks "$CASE"
stop_hook

new_case l-offline
FA=$(ab_log_folder "$STATE" "$A") FB=$(ab_log_folder "$STATE" "$B")
start_hook
start_server
start_app a "$A" a-first 40 '' "$MCP_A" 1; beat
stop_app "$START_PID" "$RUN"
settle 'l. short A'
settle_hook 'l. short A'
start_app a "$B" b-long 300 '' "$MCP_B" 1; beat
stop_app "$START_PID" "$RUN"
settle 'l. longer B'
settle_hook 'l. longer B'
stop_server
start_app a "$A" a-offline 600 '' "$MCP_A" 1
check 'l. returning A is longer than B server position' py position "$FOLDER" "$DATA" a longer
check 'l. both binaries retain their own folders offline' py shared-folders "$CASE" a "$FA" "$FB"
start_server; beat
stop_app "$START_PID" "$RUN"
settle 'l. A returns after offline backlog'
settle_hook 'l. A returns after offline backlog'
stop_server
check 'l. offline webhooks after server drain' py verify-webhooks "$CASE"
stop_hook

log 'm. two binaries with one token at the same time'
new_case m
B=$CASE/bin/app-b-second
make_app "$B"
FA=$(ab_log_folder "$STATE" "$A") FB=$(ab_log_folder "$STATE" "$B")
start_hook
start_server
start_app a "$A" a-together 40 '' "$MCP_A" 1; beat
PID_A=$START_PID RUN_A=$RUN
start_app a "$B" b-same-time 40 '' "$MCP_B" 1; beat
PID_B=$START_PID RUN_B=$RUN
CHILD_A=$(jq -r .pid "$RUN_A/current.json")
CHILD_B=$(jq -r .pid "$RUN_B/current.json")
# Keep both files growing as the conflict begins and across each child's restart.
for second in {1..20}; do
    target=$((40 + second * 5))
    printf '%s\n' "$target" > "$RUN_A/target.next"; mv "$RUN_A/target.next" "$RUN_A/target"
    printf '%s\n' "$target" > "$RUN_B/target.next"; mv "$RUN_B/target.next" "$RUN_B/target"
    if [ "$second" -eq 5 ]; then
        require 'm. capture before child restarts' py capture "$CASE"
        ab_kill_pid KILL "$CHILD_A"
        ab_kill_pid KILL "$CHILD_B"
    fi
    sleep 1
done
require 'm. A restarted and wrote lines' ab_wait_until 40 py ready "$RUN_A" "$target" "$CHILD_A"
require 'm. B restarted and wrote lines' ab_wait_until 40 py ready "$RUN_B" "$target" "$CHILD_B"
require 'm. A replacement heartbeat spooled' ab_wait_until 30 py spooled-heartbeat "$FA" "$RUN_A"
require 'm. B replacement heartbeat spooled' ab_wait_until 30 py spooled-heartbeat "$FB" "$RUN_B"
require 'm. A restart and up spooled' ab_wait_until 30 py restarted-events "$CASE" "$RUN_A"
require 'm. B restart and up spooled' ab_wait_until 30 py restarted-events "$CASE" "$RUN_B"
check_state 'm. the last log folder names neither start while both send' ab_wait_until 10 py several-senders "$STATE"
stop_app "$PID_A" "$RUN_A"
stop_app "$PID_B" "$RUN_B"
check 'm. both own folders retained' py shared-folders "$CASE" a "$FA" "$FB"
check_state 'm. all lines and records, at most three copies of each record' py verify "$CASE" concurrent
check 'm. each restart/up/stop webhook delivered at most three times' ab_wait_until 45 py verify-webhooks "$CASE" concurrent
check_state 'm. one note per start and bounded resending' py concurrent-notices "$CASE"
start_app a "$A" a-return 40 '' "$MCP_A" 1; beat
stop_app "$START_PID" "$RUN"
check_state 'm. A returns without losing either earlier run' py verify "$CASE" concurrent
check_state 'm. returning A adds no conflict note' py concurrent-notices "$CASE"
stop_server
check 'm. webhook bounds after server drain' py verify-webhooks "$CASE" concurrent
stop_hook

log 'm2. the start that stops first comes back'
new_case m2
B=$CASE/bin/app-b-second
make_app "$B"
start_server
start_together m2
require 'm2. capture before stops' py capture "$CASE"
stop_app "$PID_B" "$RUN_B"
stop_app "$PID_A" "$RUN_A"
start_app a "$B" b-return 40 '' "$MCP_B" 1; beat
stop_app "$START_PID" "$RUN"
check_state 'm2. all lines and records, at most three copies' py verify "$CASE" concurrent
check_state 'm2. returning B adds no conflict note' py concurrent-notices "$CASE"
stop_server

log 'm3. one start restarts while the other goes on'
new_case m3
B=$CASE/bin/app-b-second
make_app "$B"
start_server
start_together m3
require 'm3. capture before restart' py capture "$CASE"
stop_app "$PID_A" "$RUN_A"
sleep 3
start_app a "$A" a-return 40 '' "$MCP_A" 1; beat
PID_A=$START_PID RUN_A=$RUN
# The new run does not know yet that both send: the other one corrects the file.
sleep 3
check_state 'm3. the last log folder names neither start again' ab_wait_until 10 py several-senders "$STATE"
stop_app "$PID_A" "$RUN_A"
stop_app "$PID_B" "$RUN_B"
check_state 'm3. all lines and records, at most three copies' py verify "$CASE" concurrent
stop_server

log 'n. two starts with one token, logs of equal length'
new_case n
start_server
export ANCHORBOLT_TEST_OTHER_START_SEC=20
start_app a "$A" a-equal 40 '' "$MCP_A" 1
PID_A=$START_PID RUN_A=$RUN
start_app a "$B" b-equal 40 '' "$MCP_B" 1
PID_B=$START_PID RUN_B=$RUN
target=40
grow_equal_logs() {
    target=$((target + 2))
    printf '%s\n' "$target" > "$RUN_A/target.next"; mv "$RUN_A/target.next" "$RUN_A/target"
    printf '%s\n' "$target" > "$RUN_B/target.next"; mv "$RUN_B/target.next" "$RUN_B/target"
}
equal_notices_ready() {
    grow_equal_logs
    grep -qF 'another start sends for this app with the same token' "$RUN_A/console.log" &&
        grep -qF 'another start sends for this app with the same token' "$RUN_B/console.log"
}
AB_WAIT_STEP=1 require 'n. both starts detect the shared token while logs grow' ab_wait_until 90 equal_notices_ready
FIRST=$((target + 6))
for second in {1..45}; do
    sleep 1
    grow_equal_logs
done
require 'n. A wrote the final target' ab_wait_until 30 py ready "$RUN_A" "$target"
require 'n. B wrote the final target' ab_wait_until 30 py ready "$RUN_B" "$target"
stop_app "$PID_A" "$RUN_A"
stop_app "$PID_B" "$RUN_B"
unset ANCHORBOLT_TEST_OTHER_START_SEC
check 'n. both apps wrote lines of equal length' py equal-line-lengths "$RUN_A" "$RUN_B"
check 'n. every line after both notices is stored exactly once' py verify-suffix "$CASE" a "$FIRST" "$RUN_A" "$RUN_B"
stop_server

# New cases keep tokens in files, including the venue's tokenFile config.
TOKEN_FILES=1
unset ANCHORBOLT_TOKEN
log 'o. same app with a new token takes over its older folder'
new_case o
start_hook
start_server
start_app a "$A" old 30 '' "$MCP_A" 1; beat
OLD_RUN=$RUN OLD_FOLDER=$FOLDER
require 'o. online lines stored before outage' ab_wait_until 40 py run-stored "$CASE" a "$RUN"
stop_server
printf '60\n' > "$RUN/target.next"; mv "$RUN/target.next" "$RUN/target"
require 'o. more lines while offline' ab_wait_until 20 py ready "$RUN" 60
require 'o. capture before child kill' py capture "$CASE"
CHILD=$(jq -r .pid "$RUN/current.json")
ab_kill_pid KILL "$CHILD"
require 'o. child restarted offline' ab_wait_until 40 py ready "$RUN" 60 "$CHILD"
require 'o. replacement heartbeat spooled' ab_wait_until 30 py spooled-heartbeat "$FOLDER" "$RUN"
require 'o. restart and up events spooled' ab_wait_until 30 py restarted-events "$CASE" "$RUN"
stop_app "$START_PID" "$RUN"
mint a
start_server
start_app a "$A" renewed 30 '' "$MCP_A" 2; beat
NEW_RUN=$RUN
require 'o. older folder drained and joined' ab_wait_until 60 py joined "$OLD_FOLDER"
stop_app "$START_PID" "$RUN"
settle o
check 'o. exactly logs and logs-2' py folders "$(dirname "$OLD_FOLDER")" logs logs-2
check 'o. older app lines first; provenance stays local' py takeover "$CASE" a "$OLD_RUN" "$NEW_RUN"
check 'o. takeover and sent notices once' py takeover-notices "$CASE" "$OLD_FOLDER"
settle_hook o
SAVED_IDENTITY=1 start_app a "$A" saved 20 '' "$MCP_A" 2; beat
stop_app "$START_PID" "$RUN"
settle 'o. saved identity does not resend earlier content'
check 'o. saved identity does not repeat takeover notices' py takeover-notices "$CASE" "$OLD_FOLDER"
settle_hook 'o. saved identity'
check 'o. marks allow joined true' py marks "$CASE" "$URL"
stop_server
check 'o. webhooks after server drain' py verify-webhooks "$CASE"
stop_hook

log 'p. token renewal with power cuts in both starts'
new_case p
start_hook
start_server
start_app a "$A" old 30 '' "$MCP_A" 1; beat
OLD_RUN=$RUN OLD_FOLDER=$FOLDER
require 'p. online lines stored before outage' ab_wait_until 40 py run-stored "$CASE" a "$RUN"
stop_server
printf '60\n' > "$RUN/target.next"; mv "$RUN/target.next" "$RUN/target"
require 'p. more offline lines' ab_wait_until 20 py ready "$RUN" 60
require 'p. capture before child kill' py capture "$CASE"
CHILD=$(jq -r .pid "$RUN/current.json")
ab_kill_pid KILL "$CHILD"
require 'p. child restarted offline' ab_wait_until 40 py ready "$RUN" 60 "$CHILD"
require 'p. replacement heartbeat spooled' ab_wait_until 30 py spooled-heartbeat "$FOLDER" "$RUN"
require 'p. restart and up events spooled' ab_wait_until 30 py restarted-events "$CASE" "$RUN"
py crashed "$RUN" || exit 1
crash_app "$START_PID"
mint a
start_server
AB_WAIT_STEP=0.05 SHORT_CRASH=1 start_app a "$A" cut 1 '' "$MCP_A" 2
CUT_RUN=$RUN
AB_WAIT_STEP=0.05 require 'p. first-line crash window reached' ab_wait_until 5 py cut-ready "$RUN"
CUT_WINDOW_RUN=$RUN crash_app "$START_PID"
log 'p. the 1 to 2 second start can end before its first health poll; every heartbeat it spooled is counted exactly once below'
SAVED_IDENTITY=1 start_app a "$A" resumed 30 '' "$MCP_A" 2; beat
require 'p. older folder drained and joined after restart' ab_wait_until 60 py joined "$OLD_FOLDER"
stop_app "$START_PID" "$RUN"
settle 'p. both power cuts'
check 'p. older lines before short new start; provenance stays local' py takeover "$CASE" a "$OLD_RUN" "$CUT_RUN"
settle_hook p
check 'p. marks allow joined true' py marks "$CASE" "$URL"
stop_server
check 'p. webhooks after server drain' py verify-webhooks "$CASE"
stop_hook

log 'q. offline --log-dir fallback is sent when the requested folder recovers'
for obstruction in file mode; do
    if [ "$obstruction" = mode ] && [ "$(id -u)" = 0 ]; then
        result SKIP 'q. mode 0500 fallback (root ignores directory write modes)'
        continue
    fi
    new_case "q-$obstruction"
    D=$CASE/shared
    PUBLIC=$(ab_log_folder "$D" "$A") FALLBACK=$(ab_log_folder "$STATE" "$A")
    mkdir -p "$D"
    if [ "$obstruction" = file ]; then : > "$(dirname "$PUBLIC")"
    else mkdir "$(dirname "$PUBLIC")"; chmod 500 "$(dirname "$PUBLIC")"; fi
    EFFECTIVE_FOLDER=$FALLBACK start_app a "$A" fallback 30 "$D" "$MCP_A" 1
    OLD_RUN=$RUN
    stop_app "$START_PID" "$RUN"
    if [ "$obstruction" = file ]; then rm "$(dirname "$PUBLIC")"
    else chmod 755 "$(dirname "$PUBLIC")"; fi
    start_server
    start_app a "$A" recovered 30 "$D" "$MCP_A" 1; beat
    NEW_RUN=$RUN
    require 'q. state fallback drained and joined' ab_wait_until 60 py joined "$FALLBACK"
    stop_app "$START_PID" "$RUN"
    settle "q. $obstruction"
    check 'q. requested log folder used' test -s "$PUBLIC/mark.json"
    check 'q. older state app lines first; provenance stays local' py takeover "$CASE" a "$OLD_RUN" "$NEW_RUN"
    check 'q. one fallback notice and path-free note' py fallback "$CASE" a "$OLD_RUN/console.log" "$FALLBACK" state
    check 'q. marks allow joined true' py marks "$CASE" "$URL"
    stop_server
done

log 'r. another app and an unconfirmed token keep their unsent folders'
new_case r-other
start_server
start_app b "$A" b-old 30 '' "$MCP_A" 1; beat
FOREIGN=$FOLDER
stop_server
printf '60\n' > "$RUN/target.next"; mv "$RUN/target.next" "$RUN/target"
require 'r. b has offline lines' ab_wait_until 20 py ready "$RUN" 60
stop_app "$START_PID" "$RUN"
py inventory "$FOREIGN" "$CASE/no-exclusion" "$CASE/b-before.json" || exit 1
start_server
start_app a "$A" a 30 '' "$MCP_A" 2; beat
stop_app "$START_PID" "$RUN"
check 'r. other app named once' py stayed "$RUN/console.log" "$FOREIGN" b
check 'r. b folder remains unchanged' py unchanged "$FOREIGN" "$CASE/no-exclusion" "$CASE/b-before.json"
check 'r. nothing from b below a data' py isolation "$CASE" a b
check 'r. all a content exactly once' py verify "$CASE" exact a
start_app b "$A" b-return 30 '' "$MCP_A" 1; beat
check 'r. b returns to its own folder' test "$FOLDER" = "$FOREIGN"
stop_app "$START_PID" "$RUN"
settle 'r. b returns'
stop_server

new_case r-unconfirmed
cp "$CASE/a.token" "$CASE/refused.token"
mint a
start_server
start_app refused "$A" refused 30 '' "$MCP_A" 1
FOREIGN=$FOLDER
stop_app "$START_PID" "$RUN"
py inventory "$FOREIGN" "$CASE/no-exclusion" "$CASE/refused-before.json" || exit 1
start_app a "$A" accepted 30 '' "$MCP_A" 2; beat
stop_app "$START_PID" "$RUN"
check 'r. unconfirmed token named once' py stayed "$RUN/console.log" "$FOREIGN" unconfirmed
check 'r. unconfirmed folder remains unchanged' py unchanged "$FOREIGN" "$CASE/no-exclusion" "$CASE/refused-before.json"
check 'r. nothing from refused token below a data' py isolation "$CASE" a refused
check 'r. accepted run exactly once' py verify "$CASE" exact a
check 'r. marks contain only allowed fields' py marks "$CASE" "$URL"
stop_server
[ "$FAILS" -eq 0 ]
