#!/usr/bin/env bash
# Command limits smoke test (Linux).
#
#   1. `serve --allow-commands restart,live`: update, rollback, call,
#      list_tools and reboot are refused by the server with its own message
#      (the venue never answers them), the fleet MCP tools say so, /api/me
#      lists only restart and live, and restart still works. A second remote
#      restart within 60 s is refused by the venue.
#   2. Default server: reboot runs the venue's reboot command (here a script
#      that leaves a marker file and stops the venue the way a real shutdown
#      would), a failing reboot command is reported back and the app comes
#      back, --deny-reboot refuses, and a venue without autostart refuses.
#   3. Approval retention (serve only, a state/approvals.json seeded with old
#      entries before serve starts): decided entries (approved, denied,
#      expired, and an old one without `expires`) whose approval window ended
#      more than --keep-days ago are removed at startup; pending ones and
#      newer ones stay, unchanged; get_approval and `anchorbolt-server
#      approvals approve` answer a removed ticket as unknown; the file is
#      0600 with no temp file left; with --keep-days 0 nothing is removed.
#
# The machine is never rebooted: the venue's reboot command is replaced
# through ANCHORBOLT_REBOOT_CMD (a test hook). Autostart is "set up" by
# writing an entry into a temp XDG_CONFIG_HOME, which is all the venue checks;
# nothing is registered with systemd.
#
#   scripts/dev/command-limits-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# ports >= 18000 (PORT=<n> picks serve's, MCP_PORT=<n> the app's). Needs
# python3, curl, jq. Takes about one minute.
set -u

BIN=${1:-}
if [ -z "$BIN" ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary>" >&2
    exit 2
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
# The fleet server is its own project and binary: this repository's
# server/bin/anchorbolt-server, or the one $ANCHORBOLT_SERVER names.
SBIN=${ANCHORBOLT_SERVER:-$(cd "$(dirname "$0")/../.." && pwd)/server/bin/anchorbolt-server}
if [ ! -x "$SBIN" ]; then
    echo "no $SBIN: build server/ first, or set ANCHORBOLT_SERVER" >&2
    exit 2
fi
for t in python3 curl jq; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-cmdsmoke.XXXXXX")
T=$(cd "$T" && pwd)
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
# start looks for remote desktop tools under this (empty) root instead of the
# real install paths and PATH (a test hook), so a RustDesk / AnyDesk /
# TeamViewer installed on this machine is never run.
export ANCHORBOLT_TEST_RD_ROOT=$T/no-rdesk
mkdir -p "$ANCHORBOLT_TEST_RD_ROOT"
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME" "$T/app"
DATA=$T/data
VLOG=$T/venue-logs
PORT=${PORT:-$((18000 + RANDOM % 1000 * 2))}
MCP_PORT=${MCP_PORT:-$((PORT + 2000))}
URL=http://127.0.0.1:$PORT
MARK=$T/reboot-marker

SERVE_PID=
START_PID=
FAILS=0
RESULTS=()

log() { echo "[$(date +%H:%M:%S)] $*"; }
result() {  # $1 = PASS/FAIL, $2 = text
    RESULTS+=("$1 $2"); log "$1 $2"
    [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
}
check() {  # $1 = text, rest = command; PASS when it succeeds
    local what=$1; shift
    if "$@"; then result PASS "$what"; else result FAIL "$what"; fi
}

app_pid() { cat "$T/app.pid" 2>/dev/null; }

cleanup() {
    [ -n "$START_PID" ] && kill -9 "$START_PID" 2>/dev/null
    local a; a=$(app_pid); [ -n "$a" ] && kill -9 "$a" 2>/dev/null
    [ -n "$SERVE_PID" ] && kill -9 "$SERVE_PID" 2>/dev/null
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM

# The app: a loop with no health endpoint (supervised by process exit).
cat > "$T/app/smokeapp" <<'EOF'
#!/bin/sh
echo $$ > "$APP_PIDFILE"
while :; do sleep 0.1; done
EOF
chmod +x "$T/app/smokeapp"
export APP_PIDFILE=$T/app.pid

# Reboot hooks. "ok": leave the marker, then stop the venue like a system
# shutdown does (SIGTERM). "fail": refuse like a user without permission.
cat > "$T/reboot-ok" <<EOF
#!/bin/sh
touch "$MARK"
kill -TERM \$(cat "$T/start.pid")
EOF
cat > "$T/reboot-fail" <<'EOF'
#!/bin/sh
echo "Access denied (smoke test)" >&2
exit 1
EOF
chmod +x "$T/reboot-ok" "$T/reboot-fail"

autostart_on() {
    mkdir -p "$XDG_CONFIG_HOME/autostart"
    printf '[Desktop Entry]\nType=Application\nX-AnchorBolt-App=%s\n' "$T/app/smokeapp" \
        > "$XDG_CONFIG_HOME/autostart/anchorbolt-smokeapp-test.desktop"
}
autostart_off() { rm -f "$XDG_CONFIG_HOME/autostart/anchorbolt-smokeapp-test.desktop"; }

start_serve() {  # extra args
    "$SBIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 "$@" >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!
    for _ in $(seq 50); do
        curl -s -o /dev/null "$URL/" && return 0
        sleep 0.2
    done
    echo "serve did not come up; see $T/serve.log" >&2
    exit 1
}
stop_serve() { kill -TERM "$SERVE_PID" 2>/dev/null; wait "$SERVE_PID" 2>/dev/null; SERVE_PID=; }

start_venue() {  # $1 = reboot hook, rest = extra args
    local hook=$1; shift
    rm -f "$T/app.pid"
    ANCHORBOLT_REBOOT_CMD=$hook "$BIN" start -p "$T/app/smokeapp" --no-screenshots \
        --watchdog-timeout 3 --port "$MCP_PORT" --log-dir "$VLOG" \
        --server "$URL" --token "$TOKEN" "$@" >> "$T/start.log" 2>&1 &
    START_PID=$!
    echo "$START_PID" > "$T/start.pid"
    wait_app >/dev/null || { echo "app never started; see $T/start.log" >&2; exit 1; }
    # The command channel is up once the server lists the agent as live, and
    # the health shown is this run's (its heartbeat carries the new app pid).
    local pid; pid=$(app_pid)
    for _ in $(seq 100); do
        [ "$(curl -s "$URL/api/apps" | jq -r '.[] | select(.id == "smoke") | .live')" = true ] &&
            [ "$(curl -s "$URL/api/apps" | jq -r '.[] | select(.id == "smoke") | .health.pid // empty')" = "$pid" ] &&
            return 0
        sleep 0.2
    done
    echo "venue never connected; see $T/start.log" >&2
    exit 1
}
stop_venue() {
    [ -n "$START_PID" ] || return 0
    kill -TERM "$START_PID" 2>/dev/null; wait "$START_PID" 2>/dev/null; START_PID=
}

wait_app() {  # wait for an app pid other than $1; prints it
    for _ in $(seq 300); do
        local a; a=$(app_pid)
        if [ -n "$a" ] && [ "$a" != "${1:-}" ] && kill -0 "$a" 2>/dev/null; then
            echo "$a"; return 0
        fi
        sleep 0.1
    done
    return 1
}

cmd() {  # $1 = JSON body; prints the reply
    curl -s --max-time 60 -X POST -H 'Content-Type: application/json' -d "$1" "$URL/api/command/smoke"
}
mcp_call() {  # $1 = tool, $2 = arguments JSON
    curl -s --max-time 60 -X POST -H 'Content-Type: application/json' \
        -d "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"$1\",\"arguments\":$2}}" \
        "$URL/mcp"
}
refused() {  # $1 = reply JSON, $2 = group
    [ "$(jq -r '.ok' <<<"$1")" = false ] &&
        jq -r '.error' <<<"$1" | grep -q "^'$2' commands are not available on this server"
}
venue_log() { cat "$VLOG"/anchorbolt-*.log 2>/dev/null; }

# ---------------------------------------------------------------------------
log "temp dir $T, serve port $PORT, binary $BIN"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] || { echo "token minting failed" >&2; exit 1; }
autostart_on

log "1. serve --allow-commands restart,live"
start_serve --allow-commands restart,live
start_venue "$T/reboot-ok"
for body in '{"action":"update"}:update' '{"action":"rollback"}:update' \
            '{"action":"call","tool":"tc_get_health"}:call' '{"action":"list_tools"}:call' \
            '{"action":"reboot"}:reboot'; do
    b=${body%:*}; g=${body##*:}
    r=$(cmd "$b")
    echo "  $b -> $(jq -r '.error' <<<"$r")"
    check "$(jq -r .action <<<"$b") refused by the server" refused "$r" "$g"
done
check "nothing reached the venue (no reboot marker, no update, no reboot event)" \
    sh -c "[ ! -e '$MARK' ] && ! cat '$VLOG'/anchorbolt-*.log | grep -q -e '\[update\] started' -e 'reboot requested'"
check "/api/me lists restart and live only" \
    sh -c "[ \"\$(curl -s '$URL/api/me' | jq -c .commands)\" = '[\"restart\",\"live\"]' ]"
r=$(curl -s -X POST -H 'Content-Type: application/json' \
    -d '{"jsonrpc":"2.0","id":1,"method":"tools/list"}' "$URL/mcp")
check "fleet MCP describes reboot_machine as not available" \
    sh -c "jq -r '.result.tools[] | select(.name == \"reboot_machine\") | .description' <<'J' | grep -q '^NOT AVAILABLE on this server'
$r
J"
INSTR=$(curl -s -X POST -H 'Content-Type: application/json' \
    -d '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26"}}' "$URL/mcp" |
    jq -r .result.instructions)
check "the instructions name the tools that are not available" \
    grep -q '^Not available on this server: reboot_machine, app_list_tools, app_call\.' <<<"$INSTR"
check "the instructions do not offer the live tools" \
    [ "${INSTR#*Live, through the venue}" = "$INSTR" ]
r=$(mcp_call reboot_machine '{"app":"smoke"}')
echo "  mcp reboot_machine -> $(jq -r '.result.content[0].text' <<<"$r")"
check "fleet MCP reboot_machine refused without queueing an approval" \
    sh -c "jq -e '.result.isError == true' >/dev/null <<'J' && [ \"\$(curl -s '$URL/api/approvals' | jq length)\" = 0 ]
$r
J"
r=$(mcp_call app_call '{"app":"smoke","tool":"tc_get_health"}')
check "fleet MCP app_call refused" \
    sh -c "jq -r '.result.content[0].text' <<'J' | grep -q \"^'call' commands are not available\"
$r
J"
check "live view refused by the server" \
    sh -c "[ \"\$(curl -s -o /dev/null -w '%{http_code}' '$URL/api/live/smoke')\" = 403 ]"
old=$(app_pid)
r=$(cmd '{"action":"restart"}')
echo "  restart -> $(jq -c . <<<"$r")"
if [ "$(jq -r .ok <<<"$r")" = true ] && new=$(wait_app "$old"); then
    result PASS "restart still works (app pid $old -> $new)"
else
    result FAIL "restart did not work: $r"
fi
r=$(cmd '{"action":"restart"}')
echo "  second restart -> $(jq -r '.error' <<<"$r")"
check "second remote restart within 60 s refused by the venue" \
    sh -c "jq -r .error <<'J' | grep -q '^restart refused: the last remote restart was requested [0-9]* s ago'
$r
J"
stop_venue
stop_serve

log "2. default server"
start_serve
r=$(curl -s "$URL/api/me" | jq -c .commands)
check "/api/me lists every group by default" \
    [ "$r" = '["restart","live","update","call","reboot"]' ]

log "2a. reboot with autostart set up"
start_venue "$T/reboot-ok"
check "caps.reboot advertised" \
    sh -c "[ \"\$(curl -s '$URL/api/apps' | jq -r '.[] | select(.id == \"smoke\") | .health.caps.reboot')\" = true ]"
APP=$(app_pid)
r=$(cmd '{"action":"reboot","by":"someone else"}')
echo "  reboot -> $(jq -c . <<<"$r")"
check "reboot accepted" sh -c "jq -e '.ok == true' >/dev/null <<'J'
$r
J"
check "reboot hook ran (marker file)" [ -e "$MARK" ]
for _ in $(seq 100); do kill -0 "$START_PID" 2>/dev/null || break; sleep 0.1; done
check "venue stopped by the (simulated) shutdown" sh -c "! kill -0 $START_PID 2>/dev/null"
wait "$START_PID" 2>/dev/null; START_PID=
check "app stopped before the reboot" sh -c "! kill -0 $APP 2>/dev/null"
check "venue logged who asked (the server's name, not the client's)" \
    sh -c "cat '$VLOG'/anchorbolt-*.log | grep -q 'remote reboot requested by open (dashboard); terminating app'"
EV=
for _ in $(seq 50); do
    EV=$(find "$DATA" -name "alert-*.jsonl" -path "*smoke*" -exec cat {} + 2>/dev/null | grep 'reboot requested by')
    [ -n "$EV" ] && break
    sleep 0.2
done
echo "  server event: $EV"
check "reboot event reached the server" [ -n "$EV" ]
rm -f "$MARK"

log "2b. reboot command fails"
start_venue "$T/reboot-fail"
old=$(app_pid)
r=$(cmd '{"action":"reboot"}')
echo "  reboot -> $(jq -r '.error' <<<"$r")"
check "failure text reported back" sh -c "jq -r .error <<'J' | grep -q \"^reboot failed: '.*reboot-fail' failed: Access denied (smoke test); restarting the app\"
$r
J"
if new=$(wait_app "$old"); then result PASS "app restarted after the failed reboot ($old -> $new)"
else result FAIL "app not restarted after the failed reboot"; fi
stop_venue

log "2c. --deny-reboot"
start_venue "$T/reboot-ok" --deny-reboot
check "caps.reboot false" \
    sh -c "[ \"\$(curl -s '$URL/api/apps' | jq -r '.[] | select(.id == \"smoke\") | .health.caps.reboot')\" = false ]"
r=$(cmd '{"action":"reboot"}')
echo "  reboot -> $(jq -r '.error' <<<"$r")"
check "--deny-reboot refuses" sh -c "jq -r .error <<'J' | grep -q '^blocked by supervisor: this app was started with --deny-reboot'
$r
J"
check "no reboot hook run" [ ! -e "$MARK" ]
stop_venue

log "2d. no autostart for the app"
autostart_off
start_venue "$T/reboot-ok"
r=$(cmd '{"action":"reboot"}')
echo "  reboot -> $(jq -r '.error' <<<"$r")"
check "missing autostart refuses" sh -c "jq -r .error <<'J' | grep -q '^refused: autostart is not set up for this app'
$r
J"
check "no reboot hook run" [ ! -e "$MARK" ]
check "app still running" sh -c "kill -0 $(app_pid) 2>/dev/null"
stop_venue
stop_serve

log "3. approval retention"
# Seeded before serve starts: ids "gone-*" must be removed by the startup
# pass of the default --keep-days 90, "kept-*" must stay. Age counts from
# `expires` (the end of the approval window), else from `created`.
seed_approvals() {  # $1 = data dir
    local now day; now=$(date +%s); day=86400
    mkdir -p "$1/config" "$1/state"
    jq -n --argjson now "$now" --argjson d "$day" '{
      "ap-gone01": {app: "smoke", action: "call", tool: "tc_set", args: {v: "secret-arg"},
                    requestedBy: "open", created: ($now - 100*$d), expires: ($now - 100*$d + 900),
                    status: "approved", decidedBy: "alice",
                    result: {content: [{type: "text", text: "secret-result"}]}},
      "ap-gone02": {app: "smoke", action: "restart", requestedBy: "open",
                    created: ($now - 91*$d), expires: ($now - 91*$d + 900),
                    status: "denied", decidedBy: "alice"},
      "ap-gone03": {app: "smoke", action: "reboot", requestedBy: "open",
                    created: ($now - 95*$d), expires: ($now - 95*$d + 900), status: "expired"},
      "ap-gone04": {app: "smoke", action: "restart", requestedBy: "open",
                    created: ($now - 200*$d), status: "approved", decidedBy: "alice"},
      "ap-kept01": {app: "smoke", action: "restart", requestedBy: "open",
                    created: ($now - 100*$d), expires: ($now - 100*$d + 900), status: "pending"},
      "ap-kept02": {app: "smoke", action: "restart", requestedBy: "open",
                    created: ($now - 89*$d), expires: ($now - 89*$d + 900),
                    status: "denied", decidedBy: "alice"},
      "ap-kept03": {app: "smoke", action: "call", tool: "tc_set", args: {v: 1},
                    requestedBy: "open", created: ($now - 90*$d - 600), expires: ($now - 90*$d + 300),
                    status: "approved", decidedBy: "alice",
                    result: {content: [{type: "text", text: "ok"}]}}
    }' > "$1/state/approvals.json"
}
ids() { jq -r 'keys | join(" ")' "$DATA/state/approvals.json"; }
DATA=$T/data-approvals
seed_approvals "$DATA"
BEFORE=$(jq -cS '."ap-kept02", ."ap-kept03"' "$DATA/state/approvals.json")
start_serve
for _ in $(seq 50); do grep -q 'retention: removed 4 decided approval' "$T/serve.log" && break; sleep 0.1; done
echo "  left: $(ids)"
check "decided entries past --keep-days removed, pending and newer kept" \
    [ "$(ids)" = "ap-kept01 ap-kept02 ap-kept03" ]
check "the removal is logged" grep -q 'retention: removed 4 decided approval(s) (keep 90 days)' "$T/serve.log"
check "nothing of a removed entry's args or result left in the data dir" \
    sh -c "! grep -rq -e secret-arg -e secret-result '$DATA'"
check "kept decided entries unchanged on disk" \
    [ "$(jq -cS '."ap-kept02", ."ap-kept03"' "$DATA/state/approvals.json")" = "$BEFORE" ]
mcp_text() { jq -r '"\(.result.isError // false): \(.result.content[0].text)"' <<<"$1"; }
r=$(mcp_text "$(mcp_call get_approval '{"id":"ap-gone01"}')")
echo "  get_approval ap-gone01 -> $r"
check "get_approval on a removed ticket: unknown approval id" \
    [ "$r" = "true: unknown approval id 'ap-gone01'" ]
r=$(mcp_text "$(mcp_call get_approval '{"id":"ap-kept02"}')")
check "get_approval on a kept decided ticket still answers" [ "$r" = "true: denied by alice" ]
out=$("$SBIN" approvals approve gone01 --data "$DATA" 2>&1); rc=$?
echo "  approvals approve gone01 -> $out (exit $rc)"
check "approvals approve on a removed ticket: no pending approval matches" \
    [ "$rc: $out" = "1: no pending approval matches 'gone01'" ]
check "approvals list still runs" "$SBIN" approvals list --data "$DATA"
for _ in $(seq 50); do
    [ "$(jq -r '."ap-kept01".status' "$DATA/state/approvals.json")" = expired ] && break; sleep 0.1
done
check "the old pending entry is expired by the sweeper, not removed" \
    [ "$(jq -r '."ap-kept01".status' "$DATA/state/approvals.json")" = expired ]
check "approvals.json is 0600, no temp file left" \
    sh -c "[ \"\$(stat -c %a '$DATA/state/approvals.json')\" = 600 ] && ! ls '$DATA/state' | grep -q 'approvals.json.tmp'"
stop_serve

log "3b. approval retention with --keep-days 0"
DATA=$T/data-approvals-keep
seed_approvals "$DATA"
start_serve --keep-days 0
for _ in $(seq 50); do
    [ "$(jq -r '."ap-kept01".status' "$DATA/state/approvals.json")" = expired ] && break; sleep 0.1
done
echo "  left: $(ids)"
check "--keep-days 0 keeps every entry" \
    [ "$(ids)" = "ap-gone01 ap-gone02 ap-gone03 ap-gone04 ap-kept01 ap-kept02 ap-kept03" ]
stop_serve

echo
echo "summary:"
for r in "${RESULTS[@]}"; do echo "  $r"; done
[ $FAILS -eq 0 ]
