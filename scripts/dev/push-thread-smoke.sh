#!/usr/bin/env bash
# Push thread smoke test (Linux/macOS): the supervision loop must not wait on the
# fleet server. A venue (`anchorbolt start`) supervises a tiny app that
# writes numbered lines and pushes to a local `anchorbolt-server serve`. The test
# kills the app and times how long the venue takes to restart it, first with
# a healthy server, then with the server frozen (SIGSTOP: connections are
# accepted but never answered, so every request runs into its timeout).
# Then it resumes the server and checks that heartbeats, logs and commands
# come back with every app line stored exactly once, that a clean exit with the server
# frozen returns within a few seconds, and that --no-server still supervises.
#
#   scripts/dev/push-thread-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports. Needs python3, curl, jq. Takes about one minute.
# Checked SMOKE_<NAME> overrides (empty = unset); plain PORT etc. ignored; SMOKE_PORT_MIN / SMOKE_PORT_MAX set the range (lib/ports.sh).
set -u

BIN=${1:-}
if [ -z "$BIN" ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary>" >&2
    exit 2
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
# The fleet server is its own project and binary: this repository's
# server/bin/anchorbolt-server (or its .app bundle), or $ANCHORBOLT_SERVER.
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
pick_port PORT MCP_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-pushsmoke.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
# start looks for remote desktop tools under this (empty) root instead of the
# real install paths and PATH (a test hook), so a RustDesk / AnyDesk /
# TeamViewer installed on this machine is never run.
export ANCHORBOLT_TEST_RD_ROOT=$T/no-rdesk
mkdir -p "$ANCHORBOLT_TEST_RD_ROOT"
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME" "$T/app"
DATA=$T/data
VLOG=$T/venue-logs
URL=http://127.0.0.1:$PORT
SAMPLES=3
MAX_RESTART_SEC=8     # kill -> new app pid, healthy or frozen server
MAX_EXIT_SEC=8        # SIGTERM -> venue gone, frozen server

SERVE_PID=
START_PID=
FAILS=0
RESULTS=()

log() { echo "[$(date +%H:%M:%S)] $*"; }
now() { ab_date now seconds; }
since() { python3 -c "import sys; print('%.1f' % (float(sys.argv[2]) - float(sys.argv[1])))" "$1" "$(now)"; }
result() {  # $1 = PASS/FAIL, $2 = text
    RESULTS+=("$1 $2"); log "$1 $2"
    [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
}

app_pid() { cat "$T/app.pid" 2>/dev/null; }

cleanup() {
    ab_cleanup_children || return 1
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}

trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

# The app: one numbered line every 50 ms into $TRUSSC_LOG_FILE (start sets
# it), tagged with a per-run id. No health endpoint: the venue supervises it
# by process exit, which is what this test times.
cat > "$T/app/smokeapp" <<'EOF'
#!/bin/sh
run=$(python3 -I -c 'import time; print(time.time_ns() // 1000000)')-$$
echo $$ > "$APP_PIDFILE"
printf '%s %s\n' "$$" "$(LC_ALL=C ps -o lstart= -p $$)" >> "$AB_CHILDREN"
i=0
while :; do
    i=$((i + 1))
    echo "run=$run line $i" >> "$TRUSSC_LOG_FILE"
    sleep 0.05
done
EOF
chmod +x "$T/app/smokeapp"
export APP_PIDFILE=$T/app.pid

start_serve() {
    "$SBIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!; ab_track_pid "$SERVE_PID"
    for _ in $(seq 50); do
        curl -s --max-time 2 -o /dev/null "$URL/" && return 0
        sleep 0.2
    done
    echo "serve did not come up; see $T/serve.log" >&2
    exit 1
}

start_venue() {  # extra args
    "$BIN" start -p "$T/app/smokeapp" --no-screenshots --watchdog-timeout 3 \
        --port "$MCP_PORT" --log-dir "$VLOG" "$@" >> "$T/start.log" 2>&1 &
    START_PID=$!; ab_track_pid "$START_PID"
}

wait_app() {  # wait for an app pid other than $1; prints it
    for _ in $(seq 600); do
        local a; a=$(app_pid)
        if [ -n "$a" ] && [ "$a" != "${1:-}" ] && kill -0 "$a" 2>/dev/null; then
            echo "$a"; return 0
        fi
        sleep 0.1
    done
    return 1
}

# Kill the app and time until the venue has a new one running. Prints seconds.
time_restart() {
    local old t0; old=$(wait_app) || return 1
    t0=$(now)
    ab_kill_pid KILL "$old"
    wait_app "$old" >/dev/null || { echo timeout; return 1; }
    since "$t0"
}

restart_samples() {  # $1 = label; sets WORST
    local i s
    WORST=0
    for i in $(seq $SAMPLES); do
        s=$(time_restart) || s=timeout
        echo "  $1 restart #$i: ${s}s"
        [ "$s" = timeout ] && { WORST=999; continue; }
        WORST=$(python3 -c "print(max(float('$WORST'), float('$s')))")
        sleep 2
    done
}

# Every venue app line from the server's first stored one on is stored once, in order.
verify() {
    python3 -I - "$1" "$DATA" "$VLOG" "${2:-0}" <<'PY'
import glob, json, os, sys
mode, data, vlog, target = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
srv = []
for f in sorted(glob.glob(os.path.join(data, "**", "smoke", "log-*.jsonl"), recursive=True)):
    for ln in open(f, encoding="utf-8", errors="replace"):
        j = json.loads(ln)
        if j.get("src") == "app":
            srv.append(j.get("text", ""))
ven = []
for f in sorted(glob.glob(os.path.join(vlog, "app-*.log"))):
    ven += [l for l in open(f, encoding="utf-8", errors="replace").read().split("\n") if l]
if mode == "count":
    print(len(ven)); sys.exit(0)
if not srv:
    sys.exit(3)
if srv[0] not in ven:
    print("  first server row not found on the venue: %r" % srv[0]); sys.exit(1)
k = ven.index(srv[0])
if mode == "wait":
    sys.exit(0 if k + len(srv) >= target else 3)
for i, s in enumerate(srv):
    if k + i >= len(ven) or ven[k + i] != s:
        print("  mismatch at server row %d: got %r, venue has %r" %
              (i, s, ven[k + i] if k + i < len(ven) else None))
        sys.exit(1)
print("  %d rows stored exactly once and in order" % len(srv))
PY
}

app_age() {  # seconds since the server last heard from the venue
    curl -s --max-time 5 "$URL/api/apps" |
        jq -r '.[] | select(.id == "smoke") | .ageSec | floor' 2>/dev/null
}

# ---------------------------------------------------------------------------
log "temp dir $T, serve port $PORT, binary $BIN"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] || { echo "token minting failed" >&2; exit 1; }
start_serve
start_venue --server "$URL" --token "$TOKEN"
wait_app >/dev/null || { echo "app never started; see $T/start.log" >&2; exit 1; }
sleep 5

log "1. restart time with a healthy server"
restart_samples healthy
HEALTHY=$WORST

log "2. restart time with the server frozen (SIGSTOP)"
kill -STOP "$SERVE_PID"
sleep 3            # let requests pile into their timeouts
restart_samples frozen
FROZEN=$WORST
echo "  worst restart: healthy ${HEALTHY}s, frozen ${FROZEN}s (limit ${MAX_RESTART_SEC}s)"
if python3 -c "import sys; sys.exit(0 if float('$HEALTHY') <= $MAX_RESTART_SEC and float('$FROZEN') <= $MAX_RESTART_SEC else 1)"; then
    result PASS "restart not delayed by a frozen server (healthy ${HEALTHY}s, frozen ${FROZEN}s)"
else
    result FAIL "restart delayed (healthy ${HEALTHY}s, frozen ${FROZEN}s)"
fi

log "3. resume the server: heartbeats and logs come back"
kill -CONT "$SERVE_PID"
sleep 12           # requests stuck in their 10 s timeout give up, then fresh ones go
AGE=$(app_age)
echo "  last heartbeat ${AGE:-?}s ago"
if [ -n "$AGE" ] && [ "$AGE" -le 5 ]; then result PASS "heartbeat fresh after resume"
else result FAIL "heartbeat not fresh after resume (age ${AGE:-?})"; fi
# The command channel has its own thread: back as soon as the server is.
t0=$(now)
R=$(curl -s --max-time 30 -X POST -H 'Content-Type: application/json' \
    -d '{"action":"restart"}' "$URL/api/command/smoke")
CMD_SEC=$(since "$t0")
echo "  remote restart after resume: ${CMD_SEC}s: $R"
if [ "$(jq -r .ok <<<"$R" 2>/dev/null)" = true ] &&
   python3 -c "import sys; sys.exit(0 if float('$CMD_SEC') <= 5 else 1)"; then
    result PASS "command answered after resume (${CMD_SEC}s)"
else
    result FAIL "command after resume: ${CMD_SEC}s: $R"
fi
TARGET=$(verify count)
rc=3
for _ in $(seq 60); do
    verify wait "$TARGET" >/dev/null; rc=$?
    [ $rc -eq 0 ] && break
    sleep 1
done
if [ $rc -eq 0 ] && OUT=$(verify check); then
    echo "$OUT"; result PASS "logs caught up after resume"
else
    verify check; result FAIL "logs did not catch up within 60 s"
fi

log "4. clean exit (SIGTERM) with the server frozen"
kill -STOP "$SERVE_PID"
sleep 3
t0=$(now)
kill -TERM "$START_PID"
EXITED=
for _ in $(seq 600); do
    kill -0 "$START_PID" 2>/dev/null || { EXITED=1; break; }
    sleep 0.1
done
if [ -n "$EXITED" ]; then
    ab_wait_or_fail "$START_PID" 20; wait "$START_PID"; RC=$?
    EXIT_SEC=$(since "$t0")
    START_PID=
    echo "  venue exited with $RC after ${EXIT_SEC}s"
    if [ "$RC" -eq 0 ] && python3 -c "import sys; sys.exit(0 if float('$EXIT_SEC') <= $MAX_EXIT_SEC else 1)"; then
        result PASS "clean exit with a frozen server (${EXIT_SEC}s)"
    else
        result FAIL "clean exit with a frozen server (rc $RC, ${EXIT_SEC}s)"
    fi
else
    result FAIL "venue did not exit within 60 s of SIGTERM"
fi
kill -CONT "$SERVE_PID"
a=$(app_pid); [ -n "$a" ] && kill -0 "$a" 2>/dev/null && { result FAIL "app left running after exit"; ab_kill_pid KILL "$a"; }
rm -f "$T/app.pid"

log "5. --no-server still supervises"
start_venue --no-server
if wait_app >/dev/null; then
    s=$(time_restart) || s=timeout
    echo "  no-server restart: ${s}s"
    t0=$(now)
    kill -TERM "$START_PID"; ab_wait_or_fail "$START_PID" 20; wait "$START_PID"; RC=$?
    START_PID=
    echo "  venue exited with $RC after $(since "$t0")s"
    if [ "$s" != timeout ] && [ "$RC" -eq 0 ]; then result PASS "--no-server restart and exit"
    else result FAIL "--no-server (restart ${s}, rc $RC)"; fi
else
    result FAIL "--no-server: app never started"
fi

echo
echo "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
[ $FAILS -eq 0 ]
