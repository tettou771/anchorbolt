#!/usr/bin/env bash
# Shutdown smoke test (Linux/macOS): how a venue (`anchorbolt start`) that is being
# stopped tells the fleet server (`anchorbolt-server serve`). A tiny app (a
# shell loop) is supervised by each venue; the venue talks to the server
# through a small TCP proxy, so the test can make the server unreachable
# (proxy gone: connection refused) or black-holed (proxy frozen with SIGSTOP:
# connections are accepted, never answered) while the server keeps running.
#
#   - SIGTERM: the stop event arrives, it was recorded before the app was
#     told to quit, and the stop path finished within its bound
#   - venue and app terminated at the same moment: stop, no restart
#   - SIGHUP (the terminal closed): stop, "terminal closed"; a quick stop
#     path says once that it finished and never that it is still running
#   - the app dies 3 s or more before the venue's SIGTERM, no system shutdown:
#     restart, then stop (unchanged behaviour)
#   - the app dies while the system is shutting down (a `systemctl` on PATH
#     that answers is-system-running with "stopping"): stop "system
#     shutdown", no restart, no respawn, the venue exits by itself
#   - an app that ignores SIGTERM, server black-holed: the stop is recorded
#     first anyway, the venue says its stop path is still running at 3.5 s,
#     and later that it finished
#   - server unreachable / black-holed: the venue exits within its bound and
#     the stop arrives when the venue starts again
#   - SIGKILL: no stop (nothing on the machine can tell)
#
#   scripts/dev/shutdown-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); the server, proxy and app
# MCP ports are free ports (SMOKE_SPORT, SMOKE_PPORT, SMOKE_MCP=<n> pick them;
# the venues use MCP one after another). Needs python3, curl, jq. Takes under
# a minute.
# Checked SMOKE_<NAME> overrides (empty = unset); plain PORT etc. ignored; SMOKE_PORT_MIN / SMOKE_PORT_MAX set the range (lib/ports.sh).
set -u

BIN=${1:-}
if [ -z "$BIN" ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary>" >&2
    exit 2
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
source "$(cd "$(dirname "$0")" && pwd)/lib/portable.sh"

SBIN=${ANCHORBOLT_SERVER:-$(ab_bin "$(cd "$(dirname "$0")/../.." && pwd)/server" anchorbolt-server)}
if [ ! -x "$SBIN" ]; then
    echo "no $SBIN: build server/ first, or set ANCHORBOLT_SERVER" >&2
    exit 2
fi
for t in python3 curl jq; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done

source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port SPORT PPORT MCP

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-shutdownsmoke.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
# start looks for remote desktop tools under this (empty) root instead of the
# real install paths (a test hook), so none installed here is ever run.
export ANCHORBOLT_TEST_RD_ROOT=$T/no-rdesk
mkdir -p "$ANCHORBOLT_TEST_RD_ROOT" "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME"
SURL=http://127.0.0.1:$SPORT     # read by the test
URL=http://127.0.0.1:$PPORT      # the venues' server: through the proxy
DATA=$T/data
EXIT_BOUND=8     # stop path with an unreachable server: drain 3 s (+1) and the rest

SERVE_PID= PROXY_PID= VPID=
# Every process this test started: pid -> its start time. A signal goes only
# to a pid recorded here that still has that start time and runs something
# under $T (a recycled pid is never hit).
OWN_PIDS=()
OWN_STARTS=()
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
check() {  # $1 = text, rest = test command
    local what=$1; shift
    if "$@"; then result PASS "$what"; else result FAIL "$what"; fi
}

started() { ps -o lstart= -p "$1" 2>/dev/null; }
own() {  # record only PIDs launched by this smoke
    local p
    for p in "$@"; do
        [ -n "$p" ] || continue
        OWN_PIDS+=("$p"); OWN_STARTS+=("$(started "$p")")
        # Direct children are registered at launch; the fake app registers
        # itself. APID is a venue child, not a child of this shell.
    done
}
ours() {
    local i=0 found=0
    [ -n "$1" ] || return 1
    while [ "$i" -lt "${#OWN_PIDS[@]}" ]; do
        if [ "${OWN_PIDS[$i]}" = "$1" ] && [ -n "${OWN_STARTS[$i]}" ] &&
            [ "$(started "$1")" = "${OWN_STARTS[$i]}" ]; then found=1; break; fi
        i=$((i + 1))
    done
    [ "$found" = 1 ] || return 1
    if [ "$(ab_os)" = macos ]; then
        ps -o command= -p "$1" 2>/dev/null | grep -qF "$T"
    else
        tr '\0' ' ' < "/proc/$1/cmdline" 2>/dev/null | grep -qF "$T"
    fi
}
sig() {  # $1 = signal, rest = pids: only those still ours
    local s=$1 p; shift
    local to=()
    for p in "$@"; do ours "$p" && to+=("$p"); done
    [ ${#to[@]} -gt 0 ] && kill "-$s" ${to[@]+"${to[@]}"} 2>/dev/null
    return 0
}

cleanup() {
    ab_cleanup_children || return 1
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}

trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

# --- the server, the proxy, the app -----------------------------------------

"$SBIN" serve --open --data "$DATA" --port "$SPORT" --bind 127.0.0.1 > "$T/serve.log" 2>&1 &
SERVE_PID=$!; ab_track_pid "$SERVE_PID"; own "$SERVE_PID"
wait_running() {  # seconds, pid, condition command...
    local deadline=$((SECONDS + $1)) pid=$2; shift 2
    while kill -0 "$pid" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do
        "$@" >/dev/null 2>&1 && return 0
        sleep 0.1
    done
    return 1
}
wait_running 30 "$SERVE_PID" curl -s --max-time 2 -o /dev/null "$SURL/" || { echo "serve did not come up; see $T/serve.log" >&2; exit 1; }

cat > "$T/proxy.py" <<'EOF'
import socket, sys, threading
def pipe(a, b):
    try:
        while True:
            d = a.recv(65536)
            if not d: break
            b.sendall(d)
    except OSError: pass
    for s in (a, b):
        try: s.shutdown(socket.SHUT_RDWR)
        except OSError: pass
ls = socket.socket(); ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
ls.bind(('127.0.0.1', int(sys.argv[1]))); ls.listen(64)
while True:
    c, _ = ls.accept()
    try: u = socket.create_connection(('127.0.0.1', int(sys.argv[2])))
    except OSError: c.close(); continue
    threading.Thread(target=pipe, args=(c, u), daemon=True).start()
    threading.Thread(target=pipe, args=(u, c), daemon=True).start()
EOF
start_proxy() {
    python3 -I "$T/proxy.py" "$PPORT" "$SPORT" > "$T/proxy.log" 2>&1 &
    PROXY_PID=$!; ab_track_pid "$PROXY_PID"; own "$PROXY_PID"
    wait_running 30 "$PROXY_PID" curl -s --max-time 2 -o /dev/null "$URL/" && return 0
    echo "proxy did not come up; see $T/proxy.log" >&2; exit 1
}
proxy_stopped() { [[ "$(ps -o stat= -p "$PROXY_PID" 2>/dev/null)" == *T* ]]; }
stop_proxy() { sig KILL "$PROXY_PID"; ab_wait_or_fail "$PROXY_PID" 20; wait "$PROXY_PID" 2>/dev/null; PROXY_PID=; }
start_proxy

# The app: writes its pid, and on SIGTERM the time (ms) it got it, then
# quits after APP_TERM_DELAY seconds. APP_IGNORE_TERM=1: ignores SIGTERM.
mkdir -p "$T/apps"
cat > "$T/app.sh" <<'EOF'
#!/usr/bin/env bash
echo $$ > "$APP_DIR/pid"
printf '%s %s\n' "$$" "$(LC_ALL=C ps -o lstart= -p $$)" >> "$AB_CHILDREN"
term_time() {
    if [ -n "${EPOCHREALTIME:-}" ]; then
        local stamp=$EPOCHREALTIME sec frac
        sec=${stamp%.*}; frac=${stamp#*.}
        printf '%s%03d\n' "$sec" "$((10#${frac:0:3}))"
    else
        python3 -I -c 'import time; print(time.time_ns() // 1000000)'
    fi
}
if [ "${APP_IGNORE_TERM:-0}" = 1 ]; then
    trap 'term_time > "$APP_DIR/term"' TERM
else
    trap 'term_time > "$APP_DIR/term"; sleep "${APP_TERM_DELAY:-0}"; exit 143' TERM
fi
while :; do sleep 0.2; done
EOF
chmod +x "$T/app.sh"

# A systemctl that reports the system state from a file (default "running")
# and passes anything else on. On PATH for one scenario only.
mkdir -p "$T/fakebin"
cat > "$T/fakebin/systemctl" <<EOF
#!/bin/sh
if [ "\$1" = is-system-running ]; then cat "$T/system-state" 2>/dev/null || echo running; exit 1; fi
exec $(command -v systemctl || echo /bin/false) "\$@"
EOF
chmod +x "$T/fakebin/systemctl"

# --- helpers ------------------------------------------------------------------

# Tokens are kept in per-scenario files (bash 3.2 has no associative arrays).
VENV=()
start_venue() {  # $1 = id; environment assignments in the VENV array
    local id=$1 d=$T/apps/$1 token
    if [ ! -s "$d/token" ]; then
        mkdir -p "$d"
        cp "$T/app.sh" "$d/app"
        token=$("$SBIN" token agent new "$id" --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
        printf '%s\n' "$token" > "$d/token"
    fi
    rm -f "$d/pid" "$d/term"
    env APP_DIR="$d" ${VENV[@]+"${VENV[@]}"} "$BIN" start -p "$d/app" --server "$URL" --token "$(cat "$d/token")" \
        --no-screenshots --watchdog-timeout 3 --port "$MCP" --log-dir "$d/vlog" \
        >> "$d/venue.out" 2>&1 &
    VPID=$!; ab_track_pid "$VPID"; own "$VPID"
    wait_running 30 "$VPID" test -s "$d/pid" || {
        result FAIL "venue $id did not start; see $d/venue.out"; exit 1;
    }
    APID=$(cat "$d/pid" 2>/dev/null); own "$APID"
    # Running and reported: a heartbeat reached the server.
    wait_running 30 "$VPID" reported "$id" || {
        result FAIL "venue $id did not report; see $d/venue.out and $T/serve.log"; exit 1;
    }
}
reported() {
    [ "$(curl -s --max-time 2 "$SURL/api/apps" | jq -r --arg id "$1" '.[] | select(.id == $id) | .reported')" = true ]
}
gone_within() {  # $1 = pid, $2 = seconds; sets TOOK
    # One measurement process, with the original start time passed in so its
    # startup cannot hide any of the exit duration.
    local t0 rc; t0=$(ab_date now ms)
    TOOK=$(python3 -I - "$1" "$2" "$t0" <<'PYTIME'
import os, sys, time
pid, bound = int(sys.argv[1]), float(sys.argv[2])
t0 = int(sys.argv[3]) / 1000
while True:
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        elapsed = time.time() - t0
        print("%dms" % (elapsed * 1000) if elapsed <= bound else "timeout")
        sys.exit(0 if elapsed <= bound else 1)
    if time.time() - t0 >= bound:
        print("timeout")
        sys.exit(1)
    time.sleep(0.05)
PYTIME
    ); rc=$?
    if [ "$rc" -ne 0 ]; then
        TOOK=timeout
        sig KILL "$1" "${APID:-}"; ab_wait_or_fail "$1" 5; wait "$1" 2>/dev/null
        return 1
    fi
    wait "$1" 2>/dev/null
    return 0
}
events() {  # $1 = id: "event|text" per stored event, in arrival order
    curl -s --max-time 2 "$SURL/api/alert/$1" | jq -r '.alerts[] | "\(.event)|\(.text)"'
}
wait_events() {  # $1 = id, $2 = grep pattern, $3 = seconds
    ab_wait_until "$3" event_matches "$1" "$2" && return 0
    echo "venue $1 event '$2' never arrived; see $T/apps/$1/venue.out and $T/serve.log" >&2
    suplog "$1" | grep -i 'drain' >&2 || true
    return 1
}
event_matches() { events "$1" | grep -q -- "$2"; }
count() { events "$1" | grep -c -- "$2"; }
log_folder() { ab_log_folder "$T/apps/$1/vlog" "$T/apps/$1/app"; }
suplog() { local folder; folder=$(log_folder "$1"); cat "$folder"/anchorbolt-*.log 2>/dev/null; }
spool_stop_at() {  # $1 = id: record time (ms) of the newest stop in the venue's spool
    local folder; folder=$(log_folder "$1")
    cat "$folder"/spool/rec-*.jsonl 2>/dev/null |
        jq -r 'select(.kind == "event" and .data.event == "stop") | .at' | tail -n 1
}

# --- scenarios ----------------------------------------------------------------

log "=== SIGTERM"
APP_TERM_DELAY=1 start_venue term
sig TERM "$VPID"
gone_within "$VPID" 20; took=$TOOK
check "SIGTERM: venue exits ($took)" test "$took" != timeout
check "SIGTERM: the stop arrived" wait_events term '^stop|anchorbolt stopped (restarts: 0)$' 15
stopAt=$(spool_stop_at term); termAt=$(cat "$T/apps/term/term" 2>/dev/null)
check "SIGTERM: stop recorded ($stopAt) before the app was told to quit ($termAt)" \
    test -n "$stopAt" -a -n "$termAt" -a "${stopAt:-0}" -le "${termAt:-0}"
check "SIGTERM: stop path finished within its bound" grep -q 'stop path finished in' <(suplog term)

log "=== venue and app terminated together"
start_venue together
sig TERM "$VPID" "$APID"
gone_within "$VPID" 20
check "together: the stop arrived" wait_events together '^stop|' 15
check "together: no restart" test "$(count together '^restart|')" = 0

log "=== SIGHUP"
start_venue hup
sig HUP "$VPID"
gone_within "$VPID" 20
check "SIGHUP: stop, terminal closed" wait_events hup '^stop|anchorbolt stopped (restarts: 0; terminal closed)$' 15
check "SIGHUP: the app is gone" bash -c "! kill -0 $APID 2>/dev/null"   # signal 0: only asks
check "SIGHUP: one 'stop path finished' line" test "$(grep -c 'stop path finished in' <(suplog hup))" = 1
check "SIGHUP: no 'still running' line" test "$(grep -c 'stop path still running' <(suplog hup))" = 0

log "=== the app dies 3 s or more before the venue's SIGTERM (no shutdown)"
start_venue appfirst
sig TERM "$APID"
# Noticing the exit takes up to a poll (1 s), then the 2 s pause: SIGTERM
# once the restart is out, not at a fixed time that races it.
wait_events appfirst '^restart|' 30 || { result FAIL 'appfirst restart never arrived'; exit 1; }
sig TERM "$VPID"
gone_within "$VPID" 10
check "app first: restart, then stop" \
    bash -c "[ \"\$(curl -s $SURL/api/alert/appfirst | jq -r '[.alerts[].event] | join(\",\")')\" = restart,stop ]"

log "=== the app dies while the system shuts down"
if [ -d /run/systemd/system ]; then
    echo running > "$T/system-state"
    VENV=("PATH=$T/fakebin:$PATH")
    start_venue shutdown
    VENV=()
    echo stopping > "$T/system-state"
    sig TERM "$APID"
    if gone_within "$VPID" 20; then rc=0; else rc=timeout; fi
    check "shutdown: the venue stops by itself ($TOOK)" test "$rc" = 0
    check "shutdown: stop, system shutdown" wait_events shutdown '^stop|anchorbolt stopped (restarts: 0; system shutdown)$' 15
    check "shutdown: no restart" test "$(count shutdown '^restart|')" = 0
    check "shutdown: not started again" test "$(grep -c 'app launched' <(suplog shutdown))" = 1
else
    result SKIP "shutdown: no systemd here (/run/systemd/system), nothing to ask"
fi

log "=== an app that ignores SIGTERM, with the server black-holed"
# Closing the app takes 5 s (then SIGKILL) and the drain up to 4 s more: the
# stop path runs well past the 3.5 s after which the watcher warns.
APP_IGNORE_TERM=1 start_venue stubborn
sig STOP "$PROXY_PID"
wait_running 30 "$PROXY_PID" proxy_stopped || { result FAIL "proxy never stopped; see $T/proxy.log"; exit 1; }
sig TERM "$VPID"
gone_within "$VPID" 30; took=$TOOK
check "stubborn: venue exits ($took)" test "$took" != timeout
check "stubborn: stop recorded before the app was told to quit" \
    test "$(spool_stop_at stubborn)" -le "$(cat "$T/apps/stubborn/term" 2>/dev/null || echo 0)"
check "stubborn: the stop path says it overran its bound" grep -q 'stop path still running after 3500 ms' <(suplog stubborn)
check "stubborn: ...and when it finished" grep -q 'stop path finished in' <(suplog stubborn)
stop_proxy
start_proxy
start_venue stubborn
check "stubborn: the stop arrives with the next start" wait_events stubborn '^stop|' 30
sig TERM "$VPID"; gone_within "$VPID" 15

for mode in refused blackholed; do
    log "=== server $mode"
    start_venue "$mode"
    if [ $mode = refused ]; then stop_proxy; else sig STOP "$PROXY_PID"; fi
    if [ "$mode" = blackholed ]; then
        wait_running 30 "$PROXY_PID" proxy_stopped || { result FAIL "proxy never stopped; see $T/proxy.log"; exit 1; }
    fi
    sig TERM "$VPID"
    gone_within "$VPID" "$EXIT_BOUND"; took=$TOOK
    check "$mode: venue exits within ${EXIT_BOUND}s ($took)" test "$took" != timeout
    check "$mode: nothing arrived meanwhile" test "$(count "$mode" '^stop|')" = 0
    [ $mode = blackholed ] && stop_proxy
    start_proxy
    start_venue "$mode"
    check "$mode: the stop arrives with the next start" wait_events "$mode" '^stop|' 30
    sig TERM "$VPID"; gone_within "$VPID" 20
done

log "=== SIGKILL"
start_venue killed
sig KILL "$VPID" "$APID"
gone_within "$VPID" 5
sleep 2
check "SIGKILL: no stop" test "$(count killed '^stop|')" = 0

echo
log "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
if [ "$FAILS" -gt 0 ]; then
    log "$FAILS check(s) FAILED, $SKIPS skipped (run with KEEP=1 to keep the scratch dir)"
    exit 1
fi
log "$((${#RESULTS[@]} - SKIPS)) passed, $SKIPS skipped"
