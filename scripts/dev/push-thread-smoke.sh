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
FLOG=$(ab_log_folder "$VLOG" "$T/app/smokeapp")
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
since() { python3 -I -c "import sys; print('%.1f' % (float(sys.argv[2]) - float(sys.argv[1])))" "$1" "$(now)"; }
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
printf '%s %s\n' "$$" "$(LC_ALL=C ps -o lstart= -p $$)" >> "$AB_CHILDREN"
echo $$ > "$APP_PIDFILE"
run=$(python3 -I -c 'import time; print(time.time_ns() // 1000000)')-$$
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
    "$SBIN" serve --open --data "$DATA" --port "$PORT" --bind 127.0.0.1 >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!; ab_track_pid "$SERVE_PID"
    ab_wait_until 30 curl -s --max-time 2 -o /dev/null "$URL/" && return 0
    result FAIL "precondition: serve did not come up within 30 s; see $T/serve.log"
    exit 1
}

start_venue() {  # extra args
    FLOG=$(ab_log_folder "$VLOG" "$T/app/smokeapp")
    case " $* " in *" --no-server "*) FLOG=$(ab_log_folder "$VLOG" "$T/app/smokeapp" local) ;; esac
    "$BIN" start -p "$T/app/smokeapp" --no-screenshots --watchdog-timeout 3 \
        --port "$MCP_PORT" --log-dir "$VLOG" "$@" >> "$T/start.log" 2>&1 &
    START_PID=$!; ab_track_pid "$START_PID"
}

app_ready() {
    APP_READY_PID=$(app_pid)
    case $APP_READY_PID in ""|*[!0-9]*) return 1 ;; esac
    [ "$APP_READY_PID" != "${1:-}" ] && kill -0 "$APP_READY_PID" 2>/dev/null &&
        grep -q "^$APP_READY_PID " "$AB_CHILDREN"
}
wait_app() {  # wait for a registered app pid other than $1; prints it
    if ab_wait_until 60 app_ready "${1:-}"; then
        echo "$APP_READY_PID"
    else
        echo "precondition: live registered app ${1:+after pid $1 }missing after 60 s" >&2
        return 1
    fi
}
app_logging() {
    [ "$(app_pid)" = "$1" ] &&
        grep -Eq "run=[0-9]+-$1 line [0-9]+" "$FLOG"/app-*.log
}

# Kill the app and time until the venue has a new one running. Prints seconds.
time_restart() {
    local old t0; old=$(wait_app) || return 1
    ab_wait_until 30 app_logging "$old" || {
        echo "precondition: app pid $old produced no log line within 30 s" >&2
        return 1
    }
    ab_kill_pid KILL "$old" || { echo "kill not sent (pid $old)" >&2; return 1; }
    t0=$(now)
    wait_app "$old" >/dev/null || return 1
    since "$t0"
}

restart_samples() {  # $1 = label; sets WORST
    local i s
    WORST=0
    for i in $(seq $SAMPLES); do
        s=$(time_restart) || s=timeout
        echo "  $1 restart #$i: ${s}s"
        [ "$s" = timeout ] && { WORST=999; continue; }
        WORST=$(python3 -I -c "print(max(float('$WORST'), float('$s')))")
    done
}

# Every venue app line from the server's first stored one on is stored once, in order.
verify() {
    python3 -I - "$1" "$DATA" "$FLOG" "${2:-0}" <<'PY'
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
heartbeat_fresh() {
    AGE=$(app_age)
    [ -n "$AGE" ] && [ "$AGE" -le 5 ]
}
venue_live() {
    curl -s --max-time 5 "$URL/api/apps" |
        jq -e '.[] | select(.id == "smoke") | .live == true' >/dev/null
}
# Keep the original three-second stalled-I/O exposure, and require a stopped
# server with records beyond its durable position before measuring anything.
records_pending() {
    [ "$SECONDS" -ge "$((FROZEN_AT + 3))" ] || return 1
    case $(ps -o stat= -p "$SERVE_PID" 2>/dev/null) in *T*) ;; *) return 1 ;; esac
    python3 -I - "$FLOG" "$DATA" <<'PY'
import json, pathlib, sys
try:
    spool = pathlib.Path(sys.argv[1]) / "spool"
    segments = sorted(spool.glob("rec-*.jsonl"))
    rows = [json.loads(line) for line in segments[-1].read_text().splitlines()]
    have = json.loads((pathlib.Path(sys.argv[2]) / "apps/smoke/recpos.json").read_text())["have"]
    assert rows and any(not any(lo <= row["seq"] <= hi for lo, hi in have) for row in rows)
except (OSError, ValueError, KeyError, IndexError, AssertionError):
    sys.exit(1)
PY
}

# ---------------------------------------------------------------------------
log "temp dir $T, serve port $PORT, binary $BIN"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] || { echo "token minting failed" >&2; exit 1; }
start_serve
start_venue --server "$URL" --token "$TOKEN"
wait_app >/dev/null || { echo "app never started; see $T/start.log" >&2; exit 1; }
ab_wait_until 30 heartbeat_fresh || { result FAIL "precondition: initial heartbeat not fresh within 30 s"; exit 1; }
TARGET=$(verify count)
ab_wait_until 60 verify wait "$TARGET" || { result FAIL "precondition: initial app logs not stored within 60 s"; exit 1; }

log "1. restart time with a healthy server"
restart_samples healthy
HEALTHY=$WORST

log "2. restart time with the server frozen (SIGSTOP)"
kill -STOP "$SERVE_PID"
FROZEN_AT=$SECONDS
ab_wait_until 30 records_pending || { result FAIL "precondition: frozen server has no pending records within 30 s"; exit 1; }
restart_samples frozen
FROZEN=$WORST
echo "  worst restart: healthy ${HEALTHY}s, frozen ${FROZEN}s (limit ${MAX_RESTART_SEC}s)"
if python3 -I -c "import sys; sys.exit(0 if float('$HEALTHY') <= $MAX_RESTART_SEC and float('$FROZEN') <= $MAX_RESTART_SEC else 1)"; then
    result PASS "restart not delayed by a frozen server (healthy ${HEALTHY}s, frozen ${FROZEN}s)"
else
    result FAIL "restart delayed (healthy ${HEALTHY}s, frozen ${FROZEN}s)"
fi

log "3. resume the server: heartbeats and logs come back"
kill -CONT "$SERVE_PID"
if ab_wait_until 30 heartbeat_fresh; then result PASS "heartbeat fresh after resume"
else result FAIL "heartbeat not fresh after resume (age ${AGE:-?})"; fi
echo "  last heartbeat ${AGE:-?}s ago"
# The command channel has its own thread: back as soon as the server is.
ab_wait_until 20 venue_live || { result FAIL "precondition: venue not live within 20 s after resume"; exit 1; }
t0=$(now)
R=$(curl -s --max-time 30 -X POST -H 'Content-Type: application/json' \
    -d '{"action":"restart"}' "$URL/api/command/smoke")
CMD_SEC=$(since "$t0")
echo "  remote restart after resume: ${CMD_SEC}s: $R"
if [ "$(jq -r .ok <<<"$R" 2>/dev/null)" = true ] &&
   python3 -I -c "import sys; sys.exit(0 if float('$CMD_SEC') <= 5 else 1)"; then
    result PASS "command answered after resume (${CMD_SEC}s)"
else
    result FAIL "command after resume: ${CMD_SEC}s: $R"
fi
TARGET=$(verify count)
if ab_wait_until 60 verify wait "$TARGET" && OUT=$(verify check); then
    echo "$OUT"; result PASS "logs caught up after resume"
else
    verify check; result FAIL "logs did not catch up within 60 s"
fi

log "3b. records go out while the supervision loop is held up"
# start looks up the project's commit with git before it starts the app again.
# This git waits as long as the file is there, and the loop with it.
prior=$(app_pid)
kill -TERM "$START_PID"; ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
mkdir -p "$T/shim"
cat > "$T/shim/git" <<'EOF'
#!/bin/sh
[ -e "$SLOW_GIT" ] || exit 1
echo $$ > "$SLOW_GIT.pid"
i=0
while [ -e "$SLOW_GIT" ] && [ "$i" -lt 60 ]; do i=$((i + 1)); sleep 1; done
exit 1
EOF
chmod +x "$T/shim/git"
export SLOW_GIT=$T/slow-git
PATH=$T/shim:$PATH start_venue --server "$URL" --token "$TOKEN"
old=$(wait_app "$prior") || { result FAIL "precondition: no new app in 3b"; exit 1; }
ab_wait_until 30 venue_live || { result FAIL "precondition: venue not live within 30 s in 3b"; exit 1; }
kill -TERM "$SERVE_PID"; ab_wait_or_fail "$SERVE_PID" 20; wait "$SERVE_PID" 2>/dev/null
: > "$SLOW_GIT"
ab_kill_pid KILL "$old"
held_up() { [ -s "$SLOW_GIT.pid" ]; }
ab_wait_until 20 held_up || { result FAIL "precondition: start did not look up the commit"; exit 1; }
sleep 2   # the last attempt of the loop's own cycle has failed by now
start_serve
restart_event_stored() {
    curl -s --max-time 5 "$URL/api/alert/smoke" |
        jq -e --arg pid "$old" '[.alerts[] | select(.event == "restart" and (.text | contains("signal 9")))] | length > 0' >/dev/null
}
t0=$(now)
if ab_wait_until 25 restart_event_stored; then
    if [ "$(app_pid)" = "$old" ]; then result PASS "restart event sent after $(since "$t0")s while the loop is held up"
    else result FAIL "3b: the app was started before the event came: nothing was tested"; fi
else
    result FAIL "restart event not sent within 25 s while the loop is held up"
fi
rm -f "$SLOW_GIT"
wait_app "$old" >/dev/null || { result FAIL "3b: the app did not come back"; exit 1; }

log "4. clean exit (SIGTERM) with the server frozen"
kill -STOP "$SERVE_PID"
FROZEN_AT=$SECONDS
ab_wait_until 30 records_pending || { result FAIL "precondition: frozen server has no pending records before stop within 30 s"; exit 1; }
t0=$(now)
kill -TERM "$START_PID"
if ab_wait_pid "$START_PID" 60; then
    ab_wait_or_fail "$START_PID" 20; wait "$START_PID"; RC=$?
    EXIT_SEC=$(since "$t0")
    START_PID=
    echo "  venue exited with $RC after ${EXIT_SEC}s"
    if [ "$RC" -eq 0 ] && python3 -I -c "import sys; sys.exit(0 if float('$EXIT_SEC') <= $MAX_EXIT_SEC else 1)"; then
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
