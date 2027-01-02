#!/usr/bin/env bash
# Command limits smoke test (Linux/macOS).
#
#   1. `serve --allow-commands restart,live`: update, rollback, call,
#      list_tools and reboot are refused by the server with its own message
#      (the venue never answers them), the fleet MCP tools say so, /api/me
#      lists only restart and live, and restart still works. A second remote
#      restart within 60 s is refused by the venue.
#   2. Default server: reboot runs the venue's reboot command (here a script
#      that leaves a marker file and stops the venue the way a real shutdown
#      would), a failing reboot command is reported back and the app comes
#      back, --deny-reboot refuses, and a venue without autostart accepts.
#   3. Approval retention (serve only, a state/approvals.json seeded with old
#      entries before serve starts): entries that ended without running
#      (denied, expired) are removed 24 h after they ended, also with
#      --keep-days 0; approved ones (and an old one without `expires`) after
#      --keep-days; newer ones stay, unchanged (a pending one is expired at load:
#      its arguments are not on disk, so it goes too); get_approval
#      and `anchorbolt-server approvals approve` answer a removed ticket as
#      unknown; the file is 0600 with no temp file left. A file written by
#      0.12.0 (with args and result) is rewritten without them at start; an
#      approved entry's outcome is kept, and get_approval says its result is
#      no longer held.
#   4. Approval content stays off the disk (serve and a venue whose app
#      speaks MCP): a call queued and approved (it runs), one denied, one
#      left pending: their argument values and the app's result text are
#      nowhere under the data dir nor in serve's log, while the caller gets
#      the result. After a serve restart the pending one is expired "by
#      server restart" (cannot be approved), the approved one answers "ran,
#      result no longer held"; the CLI and /api/approvals say the same.
#      Meanwhile the call's arguments are shown to whom may decide it
#      (/api/approvals and the decide reply: anyone in open mode, then an
#      operator's dashboard session in scope), never to a viewer, a share
#      link, an operator out of scope nor in an MCP reply; over 16 KB only
#      their size (argsBytes). MCP replies say Cache-Control: no-store.
#   5. Venue refusals: --deny-call keeps monitoring, thumbnails, live pictures
#      and tool lists; --deny-restart still lets the supervisor recover a dead
#      child; --monitor-only refuses every remote mutation, including through
#      config. MCP refusals take at most 3 s without queueing approvals. Pending
#      approvals are denied when the venue starts refusing; removing the options
#      restores commands after the first heartbeat. Adds about 1–2 minutes.
#      An autostart entry run from another folder has the settings of the
#      anchorbolt.json in the -p folder, and only those.
#   6. Refusal records, lost settings, other live apps, edited entries,
#      updates that change config, and accepted reboots that do not stop start.
#      Updates stop the app for builds, keep heartbeats and logs flowing, and
#      start it again on success or failure; rollback permits the next link.
#      An update cut off in the pull, the build or the first-run check is
#      repaired by the next start; failed builds are remembered; a time limit
#      ends an update, and so does a remote restart. Adds about 8 minutes.
#      Update/reboot children receive neither token; only the app gets its MCP
#      token, including with --no-disk, and start's requests authenticate with it.
#   7. A reboot command that hangs is ended; one that is not permitted says so.
#   8. Log folders shared in turn or concurrently warn once per start on the
#      console, in the supervisor log and as a note; both apps keep reporting.
#      The default folder also warns when a local binary and a fleet id coincide.
#
# The machine is never rebooted: the venue's reboot command is replaced
# through ANCHORBOLT_REBOOT_CMD (a test hook). Autostart is "set up" by
# answering setup-autostart on a pseudo terminal with a temp XDG_CONFIG_HOME and
# a systemctl that does not answer: a desktop entry, nothing in systemd.
#
#   scripts/dev/command-limits-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports (SMOKE_PORT=<n> picks serve's, SMOKE_MCP_PORT=<n> the app's). Needs
# python3, curl, jq. Takes about 2–3 minutes.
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
pick_port PORT MCP_PORT OTHER_MCP_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-cmdsmoke.XXXXXX") || exit 2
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
MARK=$T/reboot-marker

SERVE_PID=
START_PID=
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

app_pid() { cat "$T/app.pid" 2>/dev/null; }

cleanup() {
    ab_cleanup_children || return 1
    rm -f "$T/app/anchorbolt.json"
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}

trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

# The app: a loop with no health endpoint (supervised by process exit).
cat > "$T/app/smokeapp" <<'EOF'
#!/bin/sh
echo $$ > "$APP_PIDFILE"
printf '%s %s\n' "$$" "$(LC_ALL=C ps -o lstart= -p $$)" >> "$AB_CHILDREN"
while :; do sleep 0.1; done
EOF
chmod +x "$T/app/smokeapp"
export APP_PIDFILE=$T/app.pid

# Reboot hooks. "ok": leave the marker, then stop the venue like a system
# shutdown does (SIGTERM). "fail": refuse like a user without permission.
cat > "$T/reboot-ok" <<EOF
#!/usr/bin/env bash
source "$(cd "$(dirname "$0")" && pwd)/lib/portable.sh"
pid=\$(cat "$T/start.pid")
ab_kill_pid 0 "\$pid" || exit 1
touch "$MARK"
ab_kill_pid TERM "\$pid"
EOF
cat > "$T/reboot-fail" <<'EOF'
#!/bin/sh
echo "Access denied (smoke test)" >&2
exit 1
EOF
chmod +x "$T/reboot-ok" "$T/reboot-fail"

mkdir -p "$T/no-systemd"
printf '#!/bin/sh\nexit 1\n' > "$T/no-systemd/systemctl"
chmod +x "$T/no-systemd/systemctl"
desktop_entry() {  # APP
    PATH=$T/no-systemd:$PATH python3 -I "$(dirname "$0")/lib/pty-answers.py" 'quit [q] :' r '[y/n]' y -- \
        "$BIN" setup-autostart -p "$1"
}
autostart_on() {
    [ "$(ab_os)" = linux ] || return 0
    rm -f "$XDG_CONFIG_HOME"/autostart/anchorbolt-*.desktop
    desktop_entry "${VENUE_APP:-$T/app/smokeapp}" >> "$T/autostart.log" 2>&1
}
autostart_off() { rm -f "$XDG_CONFIG_HOME"/autostart/anchorbolt-*.desktop; }

start_serve() {  # extra args
    "$SBIN" serve --open --data "$DATA" --port "$PORT" --bind 127.0.0.1 "$@" >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!; ab_track_pid "$SERVE_PID"
    local deadline=$((SECONDS + 60))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$SERVE_PID" 2>/dev/null || break
        curl -s --max-time 2 -o /dev/null "$URL/" && return 0
        sleep 0.2
    done
    echo "serve did not come up; see $T/serve.log" >&2
    exit 1
}
stop_serve() { kill -TERM "$SERVE_PID" 2>/dev/null; ab_wait_or_fail "$SERVE_PID" 20; wait "$SERVE_PID" 2>/dev/null; SERVE_PID=; }

VENUE_PREFIX=()   # a command in front of start, for one block of 6h4
start_venue() {  # $1 = reboot hook, rest = extra args; the app is $VENUE_APP
    local hook=$1; shift
    FLOG=$(ab_log_folder "$VLOG" "${VENUE_APP:-$T/app/smokeapp}")
    rm -f "$T/app.pid"
    # Existing sections keep images off; section 5 opts in explicitly.
    [ "${VENUE_SCREENSHOTS:-0}" = 1 ] || set -- --no-screenshots "$@"
    [ "${VENUE_TOKEN_ENV:-0}" = 1 ] || set -- --token "$TOKEN" "$@"
    if [ "${VENUE_NO_DISK:-0}" = 1 ]; then
        set -- --no-disk "$@"
    else
        set -- --log-dir "$VLOG" "$@"
    fi
    (
        if [ -n "${VENUE_START_DIR:-}" ]; then cd "$VENUE_START_DIR" || exit 1; fi
        ANCHORBOLT_REBOOT_CMD=$hook exec ${VENUE_PREFIX[@]+"${VENUE_PREFIX[@]}"} "$BIN" start -p "${VENUE_APP:-$T/app/smokeapp}" \
            --watchdog-timeout 3 --port "$MCP_PORT" --server "$URL" "$@"
    ) >> "$T/start.log" 2>&1 &
    START_PID=$!; ab_track_pid "$START_PID"
    echo "$START_PID" > "$T/start.pid"
    # The pid as wait_app saw it: the rollback app writes the file twice, so a
    # second look can find it empty.
    local pid; pid=$(wait_app) || { echo "app never started; see $T/start.log" >&2; exit 1; }
    # The command channel is up once the server lists the agent as live, and
    # the health shown is this run's (its heartbeat carries the new app pid).
    local deadline=$((SECONDS + 60))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$START_PID" 2>/dev/null || break
        [ "$(curl -s --max-time 2 "$URL/api/apps" | jq -r '.[] | select(.id == "'"$APP_ID"'") | .live')" = true ] &&
            [ "$(curl -s --max-time 2 "$URL/api/apps" | jq -r '.[] | select(.id == "'"$APP_ID"'") | .health.app.pid // .health.venue.pid // empty')" = "$pid" ] &&
            return 0
        sleep 0.2
    done
    echo "venue never connected; see $T/start.log" >&2
    exit 1
}
stop_venue() {
    [ -n "$START_PID" ] || return 0
    kill -TERM "$START_PID" 2>/dev/null; ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
}

wait_app() {  # wait for an app pid other than $1; prints it
    local deadline=$((SECONDS + 60))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$START_PID" 2>/dev/null || break
        local a; a=$(app_pid)
        if [ -n "$a" ] && [ "$a" != "${1:-}" ] && kill -0 "$a" 2>/dev/null; then
            echo "$a"; return 0
        fi
        sleep 0.1
    done
    return 1
}

# The server keeps one spool per app, so another binary needs an agent of its
# own: with a shared one the records of the first come again as new when it
# returns. use_app <id> mints one; use_app <id> <token> goes back to one.
APP_ID=smoke
use_app() {
    APP_ID=$1
    TOKEN=${2:-$("$SBIN" token agent new "$1" --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)}
    [ -n "$TOKEN" ] || { echo "token minting for $1 failed" >&2; exit 1; }
}

cmd() {  # $1 = JSON body; prints the reply
    curl -s --max-time 60 -X POST -H 'Content-Type: application/json' -d "$1" "$URL/api/command/$APP_ID"
}
mcp_call() {  # $1 = tool, $2 = arguments JSON
    curl -s --max-time "${MCP_TIMEOUT:-60}" -X POST -H 'Content-Type: application/json' \
        -d "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"$1\",\"arguments\":$2}}" \
        "$URL/mcp"
}
refused() {  # $1 = reply JSON, $2 = group
    [ "$(jq -r '.ok' <<<"$1")" = false ] &&
        jq -r '.error' <<<"$1" | grep -q "^'$2' commands are not available on this server"
}
# The supervisor lines of every app and folder in this --log-dir, the folder
# written last at the end: counts and "from line N on" hold across starts.
venue_log() {
    local file
    ls -tr "$VLOG"/*/logs*/anchorbolt-*.log 2>/dev/null | while IFS= read -r file; do cat "$file"; done
}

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
    sh -c "[ ! -e '$MARK' ] && ls '$FLOG'/anchorbolt-*.log >/dev/null 2>&1 && ! cat '$FLOG'/anchorbolt-*.log | grep -q -e '\[update\] started' -e 'reboot requested'"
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
FIRST_RESTART_AT=$SECONDS
r=$(cmd '{"action":"restart"}')
echo "  restart -> $(jq -c . <<<"$r")"
if [ "$(jq -r .ok <<<"$r")" = true ] && new=$(wait_app "$old"); then
    result PASS "restart still works (app pid $old -> $new)"
else
    result FAIL "restart did not work: $r"
fi
[ $((SECONDS - FIRST_RESTART_AT)) -lt 55 ] || {
    result FAIL "precondition: second restart reached after $((SECONDS - FIRST_RESTART_AT)) s of the 60 s refusal window"; exit 1;
}
r=$(cmd '{"action":"restart"}')
echo "  second restart -> $(jq -r '.error' <<<"$r")"
check "second remote restart within 60 s refused by the venue" \
    sh -c "jq -r .error <<'J' | grep -q '^restart refused: the last remote restart was requested [0-9]* s ago'
$r
J"
stop_venue
stop_serve

log "2. default server"
printf '%s\n' '{"noScreenshots":true}' > "$T/app/anchorbolt.json"
start_serve
r=$(curl -s "$URL/api/me" | jq -c .commands)
check "/api/me lists every group by default" \
    [ "$r" = '["restart","live","update","call","reboot"]' ]

log "2a. reboot with autostart set up"
start_venue "$T/reboot-ok"
REBOOT_CAP=$(curl -s "$URL/api/apps" | jq -r '.[] | select(.id == "smoke") | .health.venue.caps.reboot')
check "caps.reboot advertised with the test hook on every platform" [ "$REBOOT_CAP" = true ]
APP=$(app_pid)
r=$(cmd '{"action":"reboot","by":"someone else"}')
echo "  reboot -> $(jq -c . <<<"$r")"
check "reboot accepted" sh -c "jq -e '.ok == true' >/dev/null <<'J'
$r
J"
check "reboot hook ran (marker file)" [ -e "$MARK" ]
check "venue stopped by the (simulated) shutdown" ab_wait_pid "$START_PID" 30
ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
check "app stopped before the reboot" sh -c "! kill -0 $APP 2>/dev/null"
check "venue logged who asked (the server's name, not the client's)" \
    sh -c "cat '$FLOG'/anchorbolt-*.log | grep -q 'remote reboot requested by open (dashboard); terminating app'"
reboot_received() {
    EV=$(find "$DATA" -name "alert-*.jsonl" -path "*smoke*" -exec cat {} + 2>/dev/null | grep 'reboot requested by')
    [ -n "$EV" ]
}
if ab_wait_until 30 reboot_received; then
    echo "  server event: $EV"
    result PASS "reboot event reached the server"
elif grep -q 'reboot requested by' "$FLOG"/spool/rec-*.jsonl 2>/dev/null; then
    result FAIL "reboot event still in the venue spool; see $T/start.log and $T/serve.log"
else
    result FAIL "reboot event did not reach the server within 30 s; see $T/start.log and $T/serve.log"
fi
rm -f "$MARK"

log "2a2. a restart asked for while the app is being started again"
start_venue "$T/reboot-ok"
old=$(app_pid)
restarts_before=$(venue_log | grep -Fc 'remote restart requested; terminating app')
check "2a2. kill the smoke's own app" ab_kill_pid KILL "$old"
app_exit_seen() { venue_log | tail -5 | grep -Fq 'restarting app (#1)'; }
check "2a2. the exit is seen" ab_wait_until 10 app_exit_seen
r=$(cmd '{"action":"restart"}')
check "2a2. restart accepted during the pause" jq -e '.ok == true' <<<"$r"
new=$(wait_app "$old")
sleep 5
check "2a2. the app is started once" [ "$(app_pid)" = "$new" ]
check "2a2. the new app is not stopped for it" \
    [ "$(venue_log | grep -Fc 'remote restart requested; terminating app')" = "$restarts_before" ]
stop_venue

log "2b. reboot command fails"
start_venue "$T/reboot-fail"
old=$(app_pid)
r=$(cmd '{"action":"reboot"}')
echo "  reboot -> $(jq -r '.error' <<<"$r")"
if [ "$(ab_os)" = linux ]; then
    reboot_failure_expected="reboot failed: not permitted: the system lets this user reboot only from an active local session (a desktop login on the machine itself): 'systemctl reboot' said: Access denied (smoke test); restarting the app"
else
    reboot_failure_expected="reboot failed: '$T/reboot-fail' failed: Access denied (smoke test); restarting the app"
fi
check "failure text reported back" jq -e --arg text "$reboot_failure_expected" '.ok == false and .error == $text' <<<"$r"
if new=$(wait_app "$old"); then result PASS "app restarted after the failed reboot ($old -> $new)"
else result FAIL "app not restarted after the failed reboot"; fi
stop_venue

log "2c. --deny-reboot"
start_venue "$T/reboot-ok" --deny-reboot
check "caps.reboot false" \
    sh -c "[ \"\$(curl -s '$URL/api/apps' | jq -r '.[] | select(.id == \"smoke\") | .health.venue.caps.reboot')\" = false ]"
r=$(cmd '{"action":"reboot"}')
echo "  reboot -> $(jq -r '.error' <<<"$r")"
check "--deny-reboot refuses" sh -c "jq -r .error <<'J' | grep -q '^blocked by supervisor: this app was started with --deny-reboot'
$r
J"
check "no reboot hook run" [ ! -e "$MARK" ]
stop_venue

log "2c. denyReboot from config"
printf '%s\n' '{"denyReboot":true}' > "$T/deny-reboot.json"
start_venue "$T/reboot-ok" --config "$T/deny-reboot.json"
r=$(cmd '{"action":"reboot"}')
check "config denyReboot refuses" jq -e '.ok == false and .error == "blocked by supervisor: this app was started with --deny-reboot"' <<<"$r"
check "config denyReboot: marker absent" [ ! -e "$MARK" ]
stop_venue

log "2d. no autostart for the app"
autostart_off
: > "$T/start.log"
start_venue "$T/reboot-ok"
r=$(cmd '{"action":"reboot"}')
check "no entry: reboot accepted" jq -e '.ok == true' <<<"$r"
check "no entry: marker written" [ -e "$MARK" ]
check "no entry: no autostart information" [ "$(grep -Fc 'the autostart entry ' "$T/start.log")" = 0 ]
ab_wait_or_fail "$START_PID" 30; wait "$START_PID" 2>/dev/null; START_PID=
rm -f "$MARK"
stop_serve
rm -f "$T/app/anchorbolt.json"

log "3. approval retention"
# Seeded before serve starts, removed or kept by the startup pass. Age counts
# from `expires` (the end of the approval window), else from `created`.
seed_approvals() {  # $1 = data dir
    local now; now=$(date +%s)
    mkdir -p "$1/config" "$1/state"
    jq -n --argjson now "$now" '
      def e(st; ended): {app: "smoke", action: "restart", requestedBy: "open",
                         created: (ended - 900), expires: ended, status: st}
                        + (if st == "approved" or st == "denied" then {decidedBy: "alice"} else {} end);
      ($now - 86400*100) as $d100 | {
      "ap-ran100d":   (e("approved"; $d100) + {action: "call", tool: "tc_set", args: {v: "secret-arg"},
                        result: {content: [{type: "text", text: "secret-result"}]}}),
      "ap-ranlegacy": (e("approved"; $now - 86400*200) | del(.expires)),
      "ap-ran89d":    e("approved"; $now - 86400*89),
      "ap-ranedge":   (e("approved"; $now - 86400*90 + 300) + {action: "call", tool: "tc_set",
                        args: {v: "old-arg-mark"}, result: {content: [{type: "text", text: "old-result-mark"}]}}),
      "ap-den91d":    e("denied"; $now - 86400*91),
      "ap-exp95d":    e("expired"; $now - 86400*95),
      "ap-den25h":    e("denied"; $now - 3600*25),
      "ap-exp25h":    e("expired"; $now - 3600*25),
      "ap-den23h":    e("denied"; $now - 3600*23),
      "ap-pendold":   e("pending"; $d100)
    }' > "$1/state/approvals.json"
}
ids() { jq -r 'keys | join(" ")' "$DATA/state/approvals.json"; }
DATA=$T/data-approvals
seed_approvals "$DATA"
status_lines() { jq -cS '."ap-den23h", ."ap-ran89d", ."ap-ranedge" | del(.args, .result, .outcome)' "$DATA/state/approvals.json"; }
BEFORE=$(status_lines)
start_serve
DEADLINE=$((SECONDS + 60))
while [ "$SECONDS" -lt "$DEADLINE" ]; do
    kill -0 "$SERVE_PID" 2>/dev/null || break
    grep -q 'retention: removed 7 decided approval' "$T/serve.log" && break
    sleep 0.1
done
grep -q 'retention: removed 7 decided approval' "$T/serve.log" || { result FAIL "precondition: approval retention did not finish within 60 s; see $T/serve.log"; exit 1; }
echo "  left: $(ids)"
# A pending entry is expired at load (its arguments are not on disk); this
# one's window ended long ago, so it goes with the other expired ones.
check "denied / expired removed 24 h after they ended, approved after --keep-days 90" \
    [ "$(ids)" = "ap-den23h ap-ran89d ap-ranedge" ]
check "the removal is logged" \
    grep -q 'retention: removed 7 decided approval(s) (denied / expired after 24 h, approved after 90 days)' "$T/serve.log"
check "no args or result of the 0.12.0 file left in the data dir" \
    sh -c "! grep -rq -e secret-arg -e secret-result -e old-arg-mark -e old-result-mark '$DATA'"
check "the scrub is logged" grep -q 'approvals: removed the arguments and results of 2 entr(ies)' "$T/serve.log"
check "kept entries' status lines unchanged on disk" [ "$(status_lines)" = "$BEFORE" ]
check "outcome from the old result, unknown without one" \
    [ "$(jq -r '[."ap-ranedge".outcome, ."ap-ran89d".outcome] | join(" ")' "$DATA/state/approvals.json")" = "ok unknown" ]
mcp_text() { jq -r '"\(.result.isError // false): \(.result.content[0].text)"' <<<"$1"; }
for id in ap-ran100d ap-exp25h; do
    r=$(mcp_text "$(mcp_call get_approval "{\"id\":\"$id\"}")")
    echo "  get_approval $id -> $r"
    check "get_approval on removed $id: unknown approval id" [ "$r" = "true: unknown approval id '$id'" ]
done
r=$(mcp_call get_approval '{"id":"ap-ranedge"}' | jq -r '.result.content[0].text | fromjson | "\(.status) \(.outcome): \(.note)"')
echo "  get_approval ap-ranedge -> $r"
check "get_approval on an old approved ticket: ran, result no longer held" \
    [ "$r" = "approved ok: approved by alice; the call ran; its result is no longer held (results are kept in memory only, for 24 h after the request ended, and not across a server restart)" ]
r=$(mcp_text "$(mcp_call get_approval '{"id":"ap-den23h"}')")
check "get_approval on a denied ticket inside the 24 h still says denied" [ "$r" = "true: denied by alice" ]
out=$("$SBIN" approvals approve ran100d --data "$DATA" 2>&1); rc=$?
echo "  approvals approve ran100d -> $out (exit $rc)"
check "approvals approve on a removed ticket: no pending approval matches" \
    [ "$rc: $out" = "1: no pending approval matches 'ran100d'" ]
check "approvals list still runs" "$SBIN" approvals list --data "$DATA"
check "approvals.json is 0600, no temp file left" \
    eval '[ "$(ab_stat "$DATA/state/approvals.json" mode)" = 600 ] && ! ls "$DATA/state" | grep -q "approvals.json.tmp"'
stop_serve

log "3b. approval retention with --keep-days 0"
DATA=$T/data-approvals-keep
seed_approvals "$DATA"
start_serve --keep-days 0
DEADLINE=$((SECONDS + 60))
while [ "$SECONDS" -lt "$DEADLINE" ]; do
    kill -0 "$SERVE_PID" 2>/dev/null || break
    grep -q 'retention: removed 5 decided approval' "$T/serve.log" && break
    sleep 0.1
done
grep -q 'retention: removed 5 decided approval' "$T/serve.log" || { result FAIL "precondition: approval retention did not finish within 60 s; see $T/serve.log"; exit 1; }
echo "  left: $(ids)"
check "--keep-days 0 keeps approved entries; denied / expired still go after 24 h" \
    [ "$(ids)" = "ap-den23h ap-ran100d ap-ran89d ap-ranedge ap-ranlegacy" ]
check "...and their args and results are scrubbed all the same" \
    sh -c "! grep -rq -e secret-arg -e secret-result -e old-arg-mark -e old-result-mark '$DATA'"
check "the removal is logged" \
    grep -q 'retention: removed 5 decided approval(s) (denied / expired after 24 h)' "$T/serve.log"
stop_serve

log "4. approval content stays off the disk"
# An app that speaks MCP: health, images and input tools for section 5, and
# tc_set, whose result is made from its "echo" argument (reversed), so that
# text appears in the result only. Record tool names, never their arguments.
cat > "$T/app/mcpapp" <<'EOF'
#!/usr/bin/env -S python3 -I
import http.server, json, os, time
if os.environ.get("APP_ENV_REPORT"):
    with open(os.environ["APP_ENV_REPORT"], "w") as f:
        json.dump({"anchorbolt_absent": "yes" if "ANCHORBOLT_TOKEN" not in os.environ else "no",
                   "mcp_matches": "yes" if os.environ.get("TRUSSC_MCP_TOKEN") == "smoke-environment-dummy-B" else "no"}, f)
# The live rollback fixture supervises a native Bash parent of this fake app.
APP_PID = int(os.environ.get("AB_WRAPPER_PID", os.getpid()))
open(os.environ["APP_PIDFILE"], "w").write(str(APP_PID))
if "AB_WRAPPER_PID" in os.environ:
    import signal
    signal.signal(signal.SIGINT, signal.SIG_DFL)
import subprocess
with open(os.environ["AB_CHILDREN"], "a") as f:
    f.write("%d %s\n" % (os.getpid(), subprocess.check_output(["ps", "-o", "lstart=", "-p", str(os.getpid())], env=dict(os.environ, LC_ALL="C")).decode().strip()))
JPEG = (
    "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDABALDA4MChAODQ4SERATGCgaGBYWGDEjJR0oOjM9PDkzODdASFxOQERXRTc4UG1RV19iZ2hnPk1x"
    "eXBkeFxlZ2P/2wBDARESEhgVGC8aGi9jQjhCY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2P/wAAR"
    "CAAkAEADASIAAhEBAxEB/8QAHwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQAAAF9AQIDAAQRBRIhMUEG"
    "E1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWG"
    "h4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLDxMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEAAwEBAQEB"
    "AQEBAQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEEBSExBhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYk"
    "NOEl8RcYGRomJygpKjU2Nzg5OkNERUZHSElKU1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiImKkpOUlZaXmJmaoqOkpaanqKmqsrO0"
    "tba3uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9oADAMBAAIRAxEAPwCnRRRXsnkhRRRQAUUUUAFFFFABRRRQAUUU"
    "UAFFFFABRRRQAUUUUAFFFFABRRRQAUUUUAf/2Q==")
BOOT = time.monotonic()
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if os.environ.get("APP_AUTH_REPORT"):
            accepted = self.headers.get("Authorization") == "Bearer " + os.environ.get("TRUSSC_MCP_TOKEN", "")
            with open(os.environ["APP_AUTH_REPORT"], "a") as f:
                f.write("yes\n" if accepted else "no\n")
            if not accepted:
                self.send_response(401)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
        p = req.get("params", {})
        name, args = p.get("name"), p.get("arguments", {})
        if req.get("method") == "tools/call":
            with open(os.environ["APP_CALLS"], "a") as f:
                f.write(str(name) + "\n")
        if req.get("method") == "tools/list":
            res = {"tools": [{"name": n, "inputSchema": {"type": "object", "properties": {}}}
                             for n in ("tc_get_health", "tc_set", "tc_get_screenshot", "tc_mouse_move", "tc_mouse_press")]}
        elif name == "tc_get_health" and time.monotonic() - BOOT < float(os.environ.get("AB_HEALTH_DELAY", 0)):
            body = json.dumps({"jsonrpc": "2.0", "id": req.get("id"),
                               "error": {"code": -32000, "message": "warming up"}}).encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        elif name == "tc_get_health":
            res = {"content": [{"type": "text", "text": json.dumps({"pid": APP_PID, "fps": 60, "toolLevel": "Control",
                                                                 "width": 64, "height": 36, "uptimeSec": time.monotonic() - BOOT})}]}
        elif name == "tc_get_screenshot":
            res = {"content": [{"type": "image", "mimeType": "image/jpeg", "data": JPEG},
                               {"type": "text", "text": json.dumps({"width": 64, "height": 36, "dpiScale": 1})}]}
        else:
            said = "said-" + str(args.get("echo", ""))[::-1]
            res = {"content": [{"type": "text", "text": json.dumps({"said": said})}]}
        body = json.dumps({"jsonrpc": "2.0", "id": req.get("id"), "result": res}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
if os.environ.get("AB_NO_HEALTH"):
    while True: time.sleep(1)
http.server.ThreadingHTTPServer(("127.0.0.1", int(os.environ["TRUSSC_MCP_PORT"])), H).serve_forever()
EOF
chmod +x "$T/app/mcpapp"
export APP_CALLS=$T/app-calls
: > "$APP_CALLS"
DATA=$T/data-content
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
start_serve
VENUE_APP=$T/app/mcpapp start_venue "$T/reboot-ok"
pending_id() {  # the newest pending approval
    local deadline=$((SECONDS + 30))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$SERVE_PID" 2>/dev/null || break
        local id; id=$(curl -s --max-time 2 "$URL/api/approvals" | jq -r '[.[] | select(.status == "pending")] | sort_by(.ageSec) | .[0].id // empty')
        [ -n "$id" ] && { echo "$id"; return 0; }
        sleep 0.2
    done
    return 1
}
queue_call() {  # $1 = marker; the caller's answer goes to $T/q-$1.json
    mcp_call app_call "{\"app\":\"smoke\",\"tool\":\"tc_set\",\"args\":{\"note\":\"$1-arg\",\"echo\":\"$1-echo\"}}" \
        > "$T/q-$1.json" &
}
M=mk$RANDOM$RANDOM
rev_of() { rev <<<"$1-echo"; }
# a. approved with the CLI: it runs. Wake the fast control poll first.
WARM=$(cmd '{"action":"call","tool":"tc_get_health"}')
[ "$(jq -r .ok <<<"$WARM")" = true ] || { result FAIL "precondition: harmless command did not wake control polling"; exit 1; }
APPROVAL_QUEUED=$(ab_date now ms)
queue_call "${M}a"; QA=$!; ab_track_pid "$QA"
IDA=$(pending_id) || { result FAIL "precondition: IDA pending approval missing within 30 s; see $T/serve.log"; exit 1; }
APPROVAL_MS=$(( $(ab_date now ms) - APPROVAL_QUEUED ))
APPROVAL_ELAPSED=$(printf '%d.%03d' "$((APPROVAL_MS / 1000))" "$((APPROVAL_MS % 1000))")
[ "$APPROVAL_MS" -le 15000 ] || {
    result FAIL "precondition: approval took ${APPROVAL_ELAPSED}s of the ~20 s window"; exit 1;
}
out=$("$SBIN" approvals approve "$IDA" --data "$DATA" 2>&1)
echo "  approvals approve $IDA -> $(tail -1 <<<"$out")"
check "the CLI says the approved call ran" [ "$(tail -1 <<<"$out")" = "approved - the call ran" ]
ab_wait_or_fail "$QA" 180; wait "$QA"
echo "  caller got: $(jq -c .result "$T/q-${M}a.json")"
check "the caller got the app's result" grep -qF "said-$(rev_of "${M}a")" "$T/q-${M}a.json"
r=$(mcp_text "$(mcp_call get_approval "{\"id\":\"$IDA\"}")")
ok=0; [ "${r%%:*}" = false ] && grep -qF "said-$(rev_of "${M}a")" <<<"$r" && ok=1
check "get_approval gives the result while serve holds it" [ $ok = 1 ]
# b. denied on the dashboard; the decide reply shows the arguments
queue_call "${M}b"; QB=$!; ab_track_pid "$QB"
IDB=$(pending_id) || { result FAIL "precondition: IDB pending approval missing within 30 s; see $T/serve.log"; exit 1; }
r=$(curl -s -X POST -H 'Content-Type: application/json' \
    -d "{\"id\":\"$IDB\",\"approve\":false}" "$URL/api/approvals/decide")
ab_wait_or_fail "$QB" 180; wait "$QB"
check "the denied call was denied" grep -q 'denied by' "$T/q-${M}b.json"
check "the decide reply shows the call's arguments" \
    [ "$(jq -r '.approval.args.note' <<<"$r")" = "${M}b-arg" ]
# c. left pending (the caller gets a ticket after ~20 s)
queue_call "${M}c"; QC=$!; ab_track_pid "$QC"
IDC=$(pending_id) || { result FAIL "precondition: IDC pending approval missing within 30 s; see $T/serve.log"; exit 1; }
check "/api/approvals shows a pending call's arguments (open mode: anyone may decide)" \
    [ "$(curl -s --max-time 2 "$URL/api/approvals" | jq -r --arg c "$IDC" '.[] | select(.id == $c) | .args.note')" = "${M}c-arg" ]
r=$(mcp_call get_approval "{\"id\":\"$IDC\"}" | jq -r '.result.content[0].text | fromjson | [.status, has("args"), has("argsBytes")] | join(" ")')
check "get_approval (MCP) has no arguments (got $r)" [ "$r" = "pending false false" ]
ab_wait_or_fail "$QC" 180; wait "$QC"
check "the pending call gave a ticket" [ "$(jq -r '.result.content[0].text | fromjson | .status' "$T/q-${M}c.json")" = pending ]
check "...without the arguments" [ "$(jq -r '.result.content[0].text | fromjson | has("args")' "$T/q-${M}c.json")" = false ]
check "Cache-Control: no-store on the MCP reply" \
    sh -c "curl -s -o /dev/null -D - -X POST -H 'Content-Type: application/json' \
        -d '{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}' '$URL/mcp' | tr -d '\r' | grep -qix 'cache-control: no-store'"
# d. arguments over 16 KB: only their size is shown; denied
BIG=$(head -c 20000 /dev/zero | tr '\0' x)
mcp_call app_call "{\"app\":\"smoke\",\"tool\":\"tc_set\",\"args\":{\"note\":\"${M}d-$BIG\"}}" > "$T/q-${M}d.json" &
QD=$!; ab_track_pid "$QD"
IDD=
DEADLINE=$((SECONDS + 30))
while [ "$SECONDS" -lt "$DEADLINE" ]; do
    kill -0 "$SERVE_PID" 2>/dev/null || break
    IDD=$(curl -s --max-time 2 "$URL/api/approvals" | jq -r --arg c "$IDC" '[.[] | select(.status == "pending" and .id != $c)] | .[0].id // empty')
    [ -n "$IDD" ] && break
    sleep 0.2
done
[ -n "$IDD" ] || { result FAIL "precondition: IDD pending approval missing within 30 s; see $T/serve.log"; exit 1; }
r=$(curl -s --max-time 2 "$URL/api/approvals" | jq -c --arg d "$IDD" '.[] | select(.id == $d) | [has("args"), .argsBytes > 16384]')
check "an oversized call shows argsBytes instead of args (got $r)" [ "$r" = "[false,true]" ]
r=$(curl -s -X POST -H 'Content-Type: application/json' \
    -d "{\"id\":\"$IDD\",\"approve\":false}" "$URL/api/approvals/decide" | jq -c '.approval | [has("args"), .argsBytes > 16384]')
check "...in the decide reply too (got $r)" [ "$r" = "[false,true]" ]
ab_wait_or_fail "$QD" 180; wait "$QD"

log "4a. who sees a call's arguments (operators registered)"
new_op() { "$SBIN" token operator new "$@" --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1; }
login() {  # $1 = operator token; prints the dashboard session cookie
    curl -s -D - -o /dev/null -X POST -H 'Content-Type: application/json' -d "{\"token\":\"$1\"}" \
        "$URL/api/login" | tr -d '\r' | grep -io 'abtoken=os-[0-9a-zA-Z_-]*' | head -1
}
ADM=$(new_op boss --role admin)
OPR=$(new_op opal --role operator)
OUTS=$(new_op otto --role operator --scope app:elsewhere)
VW=$(new_op vic --role viewer)
OPR_S=$(login "$OPR"); VW_S=$(login "$VW"); OUTS_S=$(login "$OUTS")
SH=$(curl -s -X POST -H 'Content-Type: application/json' -H "Cookie: abtoken=$ADM" -d '{}' \
     "$URL/api/admin/share/new" | jq -r .token)
curl -s --max-time 60 -X POST -H 'Content-Type: application/json' -H "Authorization: Bearer $ADM" \
    -d "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"app_call\",\"arguments\":{\"app\":\"smoke\",\"tool\":\"tc_set\",\"args\":{\"note\":\"${M}e-arg\"}}}}" \
    "$URL/mcp" > "$T/q-${M}e.json" &
QE=$!; ab_track_pid "$QE"
IDE=
DEADLINE=$((SECONDS + 30))
while [ "$SECONDS" -lt "$DEADLINE" ]; do
    kill -0 "$SERVE_PID" 2>/dev/null || break
    IDE=$(curl -s --max-time 2 -H "Cookie: $OPR_S" "$URL/api/approvals" |
          jq -r --arg c "$IDC" '[.[] | select(.status == "pending" and .id != $c)] | .[0].id // empty')
    [ -n "$IDE" ] && break
    sleep 0.2
done
[ -n "$IDE" ] || { result FAIL "precondition: IDE pending approval missing within 30 s; see $T/serve.log"; exit 1; }
seen() {  # $1 = Cookie header; prints "<listed> <args note or ->"
    curl -s -H "Cookie: $1" "$URL/api/approvals" |
        jq -r --arg e "$IDE" '[.[] | select(.id == $e)] | "\(length) \(.[0].args.note // "-")"'
}
check "an operator's session in scope sees the arguments" [ "$(seen "$OPR_S")" = "1 ${M}e-arg" ]
check "a viewer gets the entry without them" [ "$(seen "$VW_S")" = "1 -" ]
check "a share link gets the entry without them" [ "$(seen "abshare=$SH")" = "1 -" ]
check "an operator token in the cookie (no dashboard session, cannot decide) gets none" [ "$(seen "abtoken=$OPR")" = "1 -" ]
check "an operator out of scope does not see the entry" [ "$(seen "$OUTS_S")" = "0 -" ]
r=$(curl -s -X POST -H 'Content-Type: application/json' -H "Authorization: Bearer $ADM" \
    -d "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"get_approval\",\"arguments\":{\"id\":\"$IDE\"}}}" \
    "$URL/mcp" | jq -r '.result.content[0].text | fromjson | has("args")')
check "get_approval (MCP, admin) has no arguments" [ "$r" = false ]
r=$(curl -s -X POST -H 'Content-Type: application/json' -H "Cookie: $OPR_S" \
    -d "{\"id\":\"$IDE\",\"approve\":false}" "$URL/api/approvals/decide" | jq -r '.approval.args.note')
check "the operator's decide reply shows them" [ "$r" = "${M}e-arg" ]
ab_wait_or_fail "$QE" 180; wait "$QE"
for n in boss opal otto vic; do "$SBIN" token operator revoke "$n" --data "$DATA" > /dev/null; done
hits=$(grep -rl -e "$M" -e "said-$(rev_of "${M}a")" "$DATA" "$T/serve.log" 2>/dev/null)
[ -n "$hits" ] && echo "  found in: $hits"
check "no argument value nor result text under the data dir or in serve's log" [ -z "$hits" ]
check "approvals.json has the status lines (tool, decision, outcome)" \
    [ "$(jq -r --arg a "$IDA" --arg b "$IDB" --arg c "$IDC" \
         '[.[$a].tool, .[$a].status, .[$a].outcome, .[$b].status, .[$c].status] | join(" ")' \
         "$DATA/state/approvals.json")" = "tc_set approved ok denied pending" ]
stop_venue
stop_serve
log "4b. serve restarted"
start_serve
check "the restart says one pending request was dropped" \
    grep -q 'approvals: 1 pending request(s) dropped by the restart' "$T/serve.log"
r=$(mcp_text "$(mcp_call get_approval "{\"id\":\"$IDC\"}")")
echo "  get_approval $IDC -> $r"
check "get_approval: the pending one expired by the restart" \
    [ "$r" = "true: approval expired undecided: the server restarted, and a queued call's arguments are not kept across a restart; ask again" ]
out=$("$SBIN" approvals approve "$IDC" --data "$DATA" 2>&1); rc=$?
check "...and the CLI cannot approve it" [ "$rc: $out" = "1: no pending approval matches '$IDC'" ]
r=$(mcp_call get_approval "{\"id\":\"$IDA\"}" | jq -r '.result.content[0].text | fromjson? // . | "\(.status) \(.outcome)"')
echo "  get_approval $IDA -> $r"
check "get_approval: the approved one ran, result no longer held" [ "$r" = "approved ok" ]
check "/api/approvals says the same" \
    [ "$(curl -s --max-time 2 "$URL/api/approvals" | jq -r --arg a "$IDA" --arg c "$IDC" \
         '[(.[] | select(.id == $a) | .outcome), (.[] | select(.id == $c) | .status + " by " + .decidedBy)] | join(", ")')" \
      = "ok, expired by server restart" ]
"$SBIN" approvals list --data "$DATA" | sed 's/^/  | /'
check "approvals list says how each ended" \
    sh -c "\"$SBIN\" approvals list --data '$DATA' | grep '^$IDA ' | grep -q 'approved by cli (ok)' &&
           \"$SBIN\" approvals list --data '$DATA' | grep '^$IDC ' | grep -q 'expired by server restart'"
hits=$(grep -rl -e "$M" -e "said-$(rev_of "${M}a")" "$DATA" "$T/serve.log" 2>/dev/null)
check "still nothing of the content on disk after the restart" [ -z "$hits" ]
stop_serve

log "5. venue command refusals"
DATA=$T/data-refusals
VLOG=$T/venue-refusals
VENUE_APP=$T/app/mcpapp
VENUE_SCREENSHOTS=1
: > "$APP_CALLS"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] || { result FAIL "precondition: refusal token minting failed"; exit 1; }
autostart_on
start_serve

app_state() { curl -sf --max-time 2 "$URL/api/apps" | jq -e --arg id "$APP_ID" '.[] | select(.id == $id)'; }
caps_match() { app_state | jq -e ".health.venue.caps | $1" >/dev/null; }
approvals() { curl -sf --max-time 2 "$URL/api/approvals"; }
no_pending() { approvals | jq -e '[.[] | select(.status == "pending")] | length == 0' >/dev/null; }
no_mutating_calls() { [ -f "$APP_CALLS" ] && ! grep -Eq '^(tc_set|tc_mouse_.*)$' "$APP_CALLS"; }
http_refusal() {  # action, tool, option: the venue's exact direct-command reply
    local body reply
    body=$(jq -nc --arg a "$1" --arg t "$2" '{action:$a, tool:$t}')
    reply=$(cmd "$body")
    jq -e --arg flag "$3" '.ok == false and
        .error == ("blocked by supervisor: this app was started with " + $flag)' <<<"$reply" >/dev/null
}
quick_refusal() {  # MCP tool, arguments; include request overhead in the 3 s bound
    local before after started elapsed reply rc
    before=$(approvals | jq -er 'length') || return 1
    started=$(ab_date now ms)
    reply=$(MCP_TIMEOUT=3 mcp_call "$1" "$2"); rc=$?
    elapsed=$(( $(ab_date now ms) - started ))
    after=$(approvals | jq -er 'length') || return 1
    [ "$rc" = 0 ] && [ "$elapsed" -le 3000 ] && [ "$before" = "$after" ] &&
        jq -e '.result.isError == true and
            (.result.content[0].text | startswith("refused by the venue"))' <<<"$reply" >/dev/null &&
        no_pending
}
heartbeat_after() {  # uptime from the current app, and its pid
    app_state | jq -e --argjson t "$1" --argjson pid "$2" \
        '.live and .health.app.pid == $pid and .health.app.uptimeSec > $t' >/dev/null
}
heartbeats_continue() {
    local tick pid
    tick=$(app_state | jq -er '.health.app.uptimeSec') || return 1
    pid=$(app_pid)
    ab_wait_until 15 heartbeat_after "$tick" "$pid"
}
image_ready() {  # path, output filename; require a JPEG, not an HTTP error body
    [ "$(curl -s --max-time 3 -o "$T/$2" -w '%{http_code}' "$URL$1")" = 200 ] &&
        python3 -I -c 'import sys; b=open(sys.argv[1], "rb").read(); sys.exit(not (b.startswith(b"\xff\xd8") and b.endswith(b"\xff\xd9")))' "$T/$2"
}
call_works() {
    cmd '{"action":"call","tool":"tc_set","args":{"echo":"allowed"}}' |
        jq -e '.ok == true and .result.said == "said-dewolla"' >/dev/null
}
reboot_cap_restored() {
    check "$1: caps.reboot true" caps_match '.reboot == true'
}

log "5a. --deny-call: monitoring and remote restart remain available"
start_venue "$T/reboot-ok" --deny-call --thumb-interval 1
check "deny-call caps: call/control false; restart/update/screenshots true" caps_match \
    '.call == false and .control == false and .restart == true and .update == true and .screenshots == true'
check "start output names --deny-call" grep -Fq \
    'commands refused here: call (--deny-call)' "$T/start.log"
check "deny-call: caps.reboot true" caps_match '.reboot == true'
for tool in tc_set tc_get_health tc_get_screenshot; do
    check "deny-call: HTTP $tool refused" http_refusal call "$tool" --deny-call
done
code=$(curl -s --max-time 3 -o "$T/input.json" -w '%{http_code}' -H 'Content-Type: application/json' \
    -d '{"tool":"tc_mouse_press","args":{"x":1,"y":1,"button":0}}' "$URL/api/input/smoke")
check "deny-call: live input accepted for delivery (202)" [ "$code" = 202 ]
r=$(cmd '{"action":"list_tools"}')
check "deny-call: HTTP list_tools works" jq -e \
    '.ok == true and ([.result.tools[].name] | index("tc_set") != null and index("tc_mouse_press") != null)' <<<"$r"
check "deny-call: a thumbnail arrives" ab_wait_until 20 image_ready /api/thumb/smoke deny-thumb.jpg
code=$(curl -s --max-time 3 -o "$T/view.json" -w '%{http_code}' -H 'Content-Type: application/json' \
    -d '{"v":"deny-smoke","w":64,"mode":"speed","idle":0}' "$URL/api/live/smoke/view")
check "deny-call: live /view accepted" [ "$code" = 200 ]
check "deny-call: a live JPEG arrives" ab_wait_until 20 image_ready '/api/live/smoke?v=deny-smoke&idle=0' deny-live.jpg
check "deny-call: heartbeats continue" heartbeats_continue
for tool in tc_set tc_get_health; do
    check "deny-call: MCP $tool refused within 3 s, no approval" quick_refusal app_call \
        "{\"app\":\"smoke\",\"tool\":\"$tool\"}"
done
r=$(mcp_call app_list_tools '{"app":"smoke"}')
check "deny-call: MCP app_list_tools works" jq -e '.result.isError != true and
    (.result.content[0].text | fromjson | [.tools[].name] | index("tc_set") != null)' <<<"$r"
mcp_call restart_app '{"app":"smoke"}' > "$T/deny-call-restart.json" &
QR=$!; ab_track_pid "$QR"
IDR=$(pending_id) || { result FAIL "precondition: deny-call restart approval missing"; exit 1; }
check "deny-call: restart_app still queues an approval" \
    jq -e --arg id "$IDR" '.[] | select(.id == $id) | .status == "pending" and .action == "restart"' <<<"$(approvals)"
r=$(curl -s --max-time 5 -H 'Content-Type: application/json' \
    -d "{\"id\":\"$IDR\",\"approve\":false}" "$URL/api/approvals/decide")
check "deny-call: restart approval denied" jq -e '.approval.status == "denied"' <<<"$r"
ab_wait_or_fail "$QR" 30; wait "$QR"
check "deny-call: no pending approvals" no_pending
# Several command round trips and a later heartbeat give queued input time to
# drain; check once more after stopping, so a delayed call cannot escape notice.
check "deny-call: app saw no tc_set or mouse calls" no_mutating_calls
check "deny-call: exactly one refusal log line after repeated refusals" \
    [ "$(venue_log | grep -c "refused 'call' from the fleet server (--deny-call)$")" = 1 ]
old=$(app_pid)
r=$(cmd '{"action":"restart"}')
check "deny-call: remote restart accepted" jq -e '.ok == true' <<<"$r"
check "deny-call: remote restart changes app pid" wait_app "$old"
stop_venue
check "deny-call: stopped app never received mutation/input" no_mutating_calls

log "5b. --deny-restart: only remote restart is refused"
start_venue "$T/reboot-ok" --deny-restart --thumb-interval 1
check "deny-restart caps: restart false, call true" caps_match '.restart == false and .call == true'
check "start output names --deny-restart" grep -Fq \
    'commands refused here: restart (--deny-restart)' "$T/start.log"
old=$(app_pid)
check "deny-restart: HTTP restart refused" http_refusal restart '' --deny-restart
check "deny-restart: MCP restart refused within 3 s, no approval" quick_refusal restart_app '{"app":"smoke"}'
check "deny-restart: app pid unchanged" [ "$(app_pid)" = "$old" ]
check "deny-restart: call works" call_works
# This PID belongs to the app just started and recorded in AB_CHILDREN.
check "deny-restart: kill the smoke's own app" ab_kill_pid KILL "$old"
check "deny-restart: supervisor recovers with a new app pid" wait_app "$old"
stop_venue

log "5c. --monitor-only: all remote mutations refused, monitoring continues"
: > "$APP_CALLS"
start_venue "$T/reboot-ok" --monitor-only --thumb-interval 1
check "monitor-only: all four command caps false" caps_match \
    '.call == false and .restart == false and .update == false and .reboot == false'
check "start output names the refusal options" grep -Fq \
    'commands refused here: call (--monitor-only), restart (--monitor-only), update (--monitor-only), reboot (--monitor-only)' "$T/start.log"
old=$(app_pid)
LOG_CURSOR=$(curl -sf --max-time 2 "$URL/api/log/smoke" | jq -er '.next') || {
    result FAIL "precondition: could not read the server log cursor"; exit 1;
}
for action in call restart update rollback reboot; do
    check "monitor-only: HTTP $action refused" http_refusal "$action" tc_set --monitor-only
done
check "monitor-only: no reboot marker" [ ! -e "$MARK" ]
check "monitor-only: heartbeats continue" heartbeats_continue
monitor_log_arrived() {
    curl -sf --max-time 2 "$URL/api/log/smoke?after=$LOG_CURSOR" |
        jq -e '.lines | any(.text | contains("from the fleet server (--monitor-only)"))' >/dev/null
}
check "monitor-only: a supervisor log written after start reaches the server" ab_wait_until 20 monitor_log_arrived
check "monitor-only: MCP app_call refused within 3 s, no approval" quick_refusal app_call '{"app":"smoke","tool":"tc_set"}'
for tool in restart_app reboot_machine; do
    check "monitor-only: MCP $tool refused within 3 s, no approval" quick_refusal "$tool" '{"app":"smoke"}'
done
check "monitor-only: app pid unchanged" [ "$(app_pid)" = "$old" ]
stop_venue
check "monitor-only: app saw no mutating calls" no_mutating_calls

log "5d. configuration refusals"
printf '%s\n' '{"monitorOnly":true,"denyCall":false}' > "$T/monitor.json"
start_venue "$T/reboot-ok" --config "$T/monitor.json" --thumb-interval 1
check "config monitorOnly wins over denyCall:false: all four caps false" caps_match \
    '.call == false and .restart == false and .update == false and .reboot == false'
stop_venue
printf '%s\n' '{"denyCall":true}' > "$T/deny-call.json"
start_venue "$T/reboot-ok" --config "$T/deny-call.json" --thumb-interval 1
check "config denyCall only: call false, restart/update true" caps_match \
    '.call == false and .restart == true and .update == true'
check "elsewhere config denyCall: caps.reboot true" caps_match '.reboot == true'
stop_venue

log "5e. pending approvals denied when the venue starts refusing"
: > "$APP_CALLS"
start_venue "$T/reboot-ok" --thumb-interval 1
reboot_cap_restored "before queueing"
check "before queueing: all commands enabled again" caps_match '.call == true and .restart == true and .update == true'
mcp_call restart_app '{"app":"smoke"}' > "$T/waiting-restart.json" &
QR=$!; ab_track_pid "$QR"
mcp_call app_call '{"app":"smoke","tool":"tc_set"}' > "$T/waiting-call.json" &
QC=$!; ab_track_pid "$QC"
both_pending() {
    approvals > "$T/waiting.json" && jq -e \
        '[.[] | select(.status == "pending") | .action] | sort == ["call","restart"]' "$T/waiting.json" >/dev/null
}
ab_wait_until 15 both_pending || { result FAIL "precondition: both pending approvals missing"; exit 1; }
IDR=$(jq -r '.[] | select(.status == "pending" and .action == "restart") | .id' "$T/waiting.json")
IDC=$(jq -r '.[] | select(.status == "pending" and .action == "call") | .id' "$T/waiting.json")
stop_venue
start_venue "$T/reboot-ok" --monitor-only --thumb-interval 1
both_denied() {
    approvals | jq -e --arg r "$IDR" --arg c "$IDC" \
        '[.[] | select(.id == $r or .id == $c)] | length == 2 and all(.status == "denied")' >/dev/null
}
check "both pending approvals become denied" ab_wait_until 15 both_denied
ab_wait_or_fail "$QR" 30; wait "$QR"
ab_wait_or_fail "$QC" 30; wait "$QC"
denied_reply() {  # caller's file, approval id, action; ticket fallback only
    local reply expected
    reply=$(cat "$1")
    if jq -e --arg id "$2" '.result.isError != true and
        (.result.content[0].text | fromjson | .id == $id and .status == "pending")' <<<"$reply" >/dev/null 2>&1; then
        reply=$(mcp_call get_approval "{\"id\":\"$2\"}")
    fi
    expected="denied by the venue (started with --deny-$3 or --monitor-only)"
    jq -e --arg text "$expected" '.result.isError == true and .result.content[0].text == $text' <<<"$reply" >/dev/null
}
check "waiting restart caller (or its ticket) gets the venue denial" denied_reply "$T/waiting-restart.json" "$IDR" restart
check "waiting call caller (or its ticket) gets the venue denial" denied_reply "$T/waiting-call.json" "$IDC" call
check "no approvals remain pending" no_pending
code=$(curl -s --max-time 5 -o "$T/already-denied.txt" -w '%{http_code}' -H 'Content-Type: application/json' \
    -d "{\"id\":\"$IDC\",\"approve\":true}" "$URL/api/approvals/decide")
check "approving a venue-denied ticket returns 409" [ "$code" = 409 ]
check "the decision says already denied" [ "$(cat "$T/already-denied.txt")" = 'already denied' ]
stop_venue
check "pending tc_set never reached the app" no_mutating_calls

log "5f. removing the options restores commands after the first heartbeat"
start_venue "$T/reboot-ok" --thumb-interval 1
check "restored caps: call/control/restart/update/screenshots true" caps_match \
    '.call == true and .control == true and .restart == true and .update == true and .screenshots == true'
reboot_cap_restored "options removed"
check "restored HTTP call works" call_works
r=$(mcp_call app_call '{"app":"smoke","tool":"tc_get_health"}')
check "restored read-only MCP call works" jq -e --argjson pid "$(app_pid)" \
    '.result.isError != true and (.result.content[0].text | fromjson | .pid == $pid)' <<<"$r"
check "restored read-only call needs no approval" no_pending
stop_venue
"$BIN" start --config > "$T/missing-config.log" 2>&1
rc=$?
missing_config_rejected() {
    [ "$rc" = 1 ] && grep -Fxq 'anchorbolt start: --config needs a value' "$T/missing-config.log"
}
check "--config without a value exits 1 with its diagnostic" missing_config_rejected
log "wrong-type config is rejected before launching the app"
ENTRY_CONFIG=$T/app/anchorbolt.json
printf '%s\n' '{"denyCall":"yes"}' > "$ENTRY_CONFIG"
rm -f "$T/app.pid"
(cd "$T/app" && "$BIN" start -p "$VENUE_APP" --no-server --port "$MCP_PORT" --log-dir "$VLOG") \
    > "$T/bad-config.log" 2>&1
rc=$?
check "wrong config type exits 1" [ "$rc" = 1 ]
check "wrong config type names file and key" grep -Fq \
    "anchorbolt start: $ENTRY_CONFIG: \"denyCall\" must be true or false (got a string)" "$T/bad-config.log"
check "wrong config type starts no app" [ ! -e "$T/app.pid" ]
check "wrong config type does not terminate" \
    sh -c '! grep -Fq "terminate called" "$1"' sh "$T/bad-config.log"
printf '%s\n' '{"deny-call":true}' > "$ENTRY_CONFIG"
: > "$T/start.log"
CONFIG_WARNING="config $ENTRY_CONFIG: \"deny-call\" is not a setting of this version; it is ignored (did you mean \"denyCall\"?)"
CONFIG_NOTE="commands refused here: none; config file: $ENTRY_CONFIG"
MISTAKE_NOTE='the config has a mistake in a key that refuses commands or images: "deny-call" (did you mean "denyCall"?); see this start'"'"'s log'
# Scope event checks to this start, even if earlier runs left notes in the list.
mistake_notes() {
    curl -sf --max-time 2 "$URL/api/alert/smoke?after=$MISTAKE_AFTER" |
        jq -er '[.alerts[] | select(.event == "note" and
            (.text | startswith("the config has a mistake")))] | length'
}
mistake_notes_equal() { [ "$(mistake_notes)" = "$1" ]; }
start_event_cursor() {
    curl -sf --max-time 2 "$URL/api/alert/$APP_ID" | jq -er '.next'
}
MISTAKE_AFTER=$(start_event_cursor)
MISTAKE_BEFORE=$(venue_log | grep -Fc "$MISTAKE_NOTE")
BADGE_BEFORE=$(app_state | jq -er '.alerts')
WARNING_BEFORE=$(venue_log | grep -Fc "$CONFIG_WARNING")
NOTE_BEFORE=$(venue_log | grep -Fc "$CONFIG_NOTE")
VENUE_START_DIR=$T/app start_venue "$T/reboot-ok"
check "near-miss config starts the app" kill -0 "$(app_pid)"
check "near-miss config warns once on console" [ "$(grep -Fc "$CONFIG_WARNING" "$T/start.log")" = 1 ]
check "near-miss config warns once in supervisor log" [ "$(venue_log | grep -Fc "$CONFIG_WARNING")" = "$((WARNING_BEFORE + 1))" ]
check "near-miss config reports no refusals once on console" [ "$(grep -Fc "$CONFIG_NOTE" "$T/start.log")" = 1 ]
check "near-miss config reports no refusals once in supervisor log" [ "$(venue_log | grep -Fc "$CONFIG_NOTE")" = "$((NOTE_BEFORE + 1))" ]
check "near-miss config allows call" call_works
check "near-miss config sends exactly one note" ab_wait_until 30 mistake_notes_equal 1
check "near-miss note has the expected text" jq -e --arg text "$MISTAKE_NOTE" \
    '[.alerts[] | select(.event == "note" and .text == $text)] | length == 1' \
    <<<"$(curl -sf --max-time 2 "$URL/api/alert/smoke?after=$MISTAKE_AFTER")"
check "near-miss note is logged once" [ "$(venue_log | grep -Fc "$MISTAKE_NOTE")" = "$((MISTAKE_BEFORE + 1))" ]
check "near-miss note leaves badge unchanged" [ "$(app_state | jq -er '.alerts')" = "$BADGE_BEFORE" ]
old=$(app_pid)
r=$(cmd '{"action":"restart"}')
check "near-miss remote restart accepted" jq -e '.ok == true' <<<"$r"
check "near-miss app returns after restart" wait_app "$old"
check "near-miss restarted app reaches server" ab_wait_until 30 heartbeat_after -1 "$(app_pid)"
check "near-miss restarted app sends a later heartbeat" heartbeats_continue
check "near-miss note stays one after app restart" mistake_notes_equal 1
check "near-miss log line stays one after app restart" [ "$(venue_log | grep -Fc "$MISTAKE_NOTE")" = "$((MISTAKE_BEFORE + 1))" ]
near_miss_warning_received_once() {
    local count
    count=$(find "$DATA" -name 'log-*.jsonl' -path '*smoke*' -exec cat {} + 2>/dev/null |
        jq -r '.text // empty' 2>/dev/null | grep -Fc "$CONFIG_WARNING")
    [ "$count" = 1 ]
}
check "near-miss warning reaches server log once" ab_wait_until 30 near_miss_warning_received_once
stop_venue
check "near-miss warning stays once in server log" near_miss_warning_received_once

printf '%s\n' '{"refuse":{"denyCall":true}}' > "$ENTRY_CONFIG"
NESTED_NOTE='the config has a mistake in a key that refuses commands or images: "refuse.denyCall" (belongs at the top level); see this start'"'"'s log'
MISTAKE_AFTER=$(start_event_cursor)
MISTAKE_BEFORE=$(venue_log | grep -Fc "$NESTED_NOTE")
: > "$T/start.log"
VENUE_START_DIR=$T/app start_venue "$T/reboot-ok"
check "unknown object config starts the app" kill -0 "$(app_pid)"
check "unknown object config allows call" call_works
for warning in \
    '"refuse" is not a setting of this version; it is ignored' \
    '"refuse.denyCall" is not a setting of this version; it is ignored ("denyCall" belongs at the top level)'; do
    check "unknown object warning: $warning" \
        [ "$(grep -Fc "config $ENTRY_CONFIG: $warning" "$T/start.log")" = 1 ]
done
check "unknown object config sends exactly one note" ab_wait_until 30 mistake_notes_equal 1
check "unknown object note has the expected text" jq -e --arg text "$NESTED_NOTE" \
    '[.alerts[] | select(.event == "note" and .text == $text)] | length == 1' \
    <<<"$(curl -sf --max-time 2 "$URL/api/alert/smoke?after=$MISTAKE_AFTER")"
check "unknown object note is logged once" [ "$(venue_log | grep -Fc "$NESTED_NOTE")" = "$((MISTAKE_BEFORE + 1))" ]
check "unknown object config sends a later heartbeat" heartbeats_continue
check "unknown object note stays one" mistake_notes_equal 1
stop_venue

printf '%s\n' '{"noScreenshot":true,"watchdogtimeout":5}' > "$ENTRY_CONFIG"
MISTAKE_AFTER=$(start_event_cursor)
MISTAKE_BEFORE=$(venue_log | grep -Fc 'the config has a mistake')
: > "$T/start.log"
VENUE_START_DIR=$T/app start_venue "$T/reboot-ok"
for key in noScreenshot watchdogtimeout; do
    check "unknown config key $key warns once" \
        [ "$(grep -Fc "config $ENTRY_CONFIG: \"$key\" is not a setting of this version" "$T/start.log")" = 1 ]
done
config_warning_received() {
    find "$DATA" -name 'log-*.jsonl' -path '*smoke*' -exec cat {} + 2>/dev/null |
        jq -r '.text // empty' 2>/dev/null |
        grep -Fq "config $ENTRY_CONFIG: \"noScreenshot\" is not a setting of this version"
}
check "config warning reaches server log" ab_wait_until 30 config_warning_received
check "other misspellings send a later heartbeat" heartbeats_continue
check "other misspellings send no config mistake note" mistake_notes_equal 0
check "other misspellings log no config mistake note" [ "$(venue_log | grep -Fc 'the config has a mistake')" = "$MISTAKE_BEFORE" ]
stop_venue

printf '%s\n' '{"deny-call":true}' > "$ENTRY_CONFIG"
MISTAKE_AFTER=$(start_event_cursor)
MISTAKE_BEFORE=$(venue_log | grep -Fc "$MISTAKE_NOTE")
VENUE_START_DIR=$T/app start_venue "$T/reboot-ok" --monitor-only
check "monitor-only still sends the config mistake note" ab_wait_until 30 mistake_notes_equal 1
check "monitor-only still logs the note once" [ "$(venue_log | grep -Fc "$MISTAKE_NOTE")" = "$((MISTAKE_BEFORE + 1))" ]
check "monitor-only sends a later heartbeat" heartbeats_continue
check "monitor-only note stays one" mistake_notes_equal 1
stop_venue

MISTAKE_BEFORE=$(venue_log | grep -Fc "$MISTAKE_NOTE")
rm -f "$T/app.pid"
(cd "$T/app" && exec "$BIN" start -p "$VENUE_APP" --no-server --port "$MCP_PORT" --log-dir "$VLOG") \
    >> "$T/start.log" 2>&1 &
START_PID=$!; ab_track_pid "$START_PID"
echo "$START_PID" > "$T/start.pid"
check "near-miss app starts without a server" wait_app
check "near-miss note is logged once without a server" [ "$(venue_log | grep -Fc "$MISTAKE_NOTE")" = "$((MISTAKE_BEFORE + 1))" ]
stop_venue
rm -f "$ENTRY_CONFIG"

log "5g. autostart reports settings that the entry does not carry"
if [ "$(ab_os)" != linux ]; then
    result SKIP "5g. autostart entries (Linux only)"
else
    autostart_off
    log "5g. a unit and its desktop trigger report one entry"
    mkdir -p "$T/with-systemd"
    cat > "$T/with-systemd/systemctl" <<'FAKE'
#!/bin/sh
case "$*" in
    --version) echo 'systemd 255 (fake)' ;;
    '--user show-environment'|'--user daemon-reload') exit 0 ;;
    '--user is-active '*) echo inactive; exit 3 ;;
    '--user is-enabled '*)
        if [ -f "$XDG_CONFIG_HOME/systemd/user/$3" ]; then echo static
        else echo not-found; exit 4; fi ;;
    *) exit 1 ;;
esac
FAKE
    chmod +x "$T/with-systemd/systemctl"
    PATH=$T/with-systemd:$PATH python3 -I "$(dirname "$0")/lib/pty-answers.py" 'quit [q] :' r '[y/n]' y -- \
        "$BIN" setup-autostart -p "$VENUE_APP" > "$T/pair-autostart.log" 2>&1 || {
        result FAIL "could not write the unit and its trigger"; exit 1;
    }
    pair_units=("$XDG_CONFIG_HOME"/systemd/user/anchorbolt-*.service)
    pair_entries=("$XDG_CONFIG_HOME"/autostart/anchorbolt-*.desktop)
    [ "${#pair_units[@]}" = 1 ] && [ -f "${pair_units[0]}" ] &&
        [ "${#pair_entries[@]}" = 1 ] && [ -f "${pair_entries[0]}" ] || {
        result FAIL "expected one unit and its trigger"; exit 1;
    }
    check "pair: no config" [ ! -e "$ENTRY_CONFIG" ]
    mv "$T/start.log" "$T/before-pair.log"
    : > "$T/start.log"
    start_venue "$T/reboot-ok" --deny-call
    information="the autostart entry ${pair_units[0]} does not carry --deny-call: started from it, this app would run without it; to keep it, write \"denyCall\": true in $ENTRY_CONFIG"
    check "pair: missing --deny-call names the unit once" [ "$(grep -Fc "$information" "$T/start.log")" = 1 ]
    check "pair: exactly one autostart information line" [ "$(grep -Fc 'the autostart entry ' "$T/start.log")" = 1 ]
    check "pair: the trigger has no separate information line" eval \
        '[ -s "$T/start.log" ] && [ "$(grep -Fc "the autostart entry ${pair_entries[0]}" "$T/start.log")" = 0 ]'
    stop_venue
    rm -f "${pair_units[0]}" "${pair_entries[0]}"
    mv "$T/before-pair.log" "$T/start.log"
    desktop_entry "$VENUE_APP" > "$T/autostart.log" 2>&1 || {
        result FAIL "could not write desktop entry"; exit 1;
    }
    entry_files=("$XDG_CONFIG_HOME"/autostart/anchorbolt-*.desktop)
    [ "${#entry_files[@]}" = 1 ] && [ -f "${entry_files[0]}" ] || {
        result FAIL "expected one desktop entry"; exit 1;
    }
    ENTRY_FILE=${entry_files[0]}
    read_entry_launch() {
        python3 - "$ENTRY_FILE" > "$T/entry-launch" <<'PYENTRY'
import re, shlex, sys
values = dict(line.rstrip('\n').split('=', 1) for line in open(sys.argv[1]) if '=' in line)
def decode(value):
    escapes = {'s': ' ', 'n': '\n', 't': '\t', 'r': '\r', '\\': '\\'}
    return re.sub(r'\\([sntr\\])', lambda m: escapes[m[1]], value)
args = shlex.split(decode(values['Exec']))
print(decode(values['Path']))
print(args[args.index('-p') + 1].replace('%%', '%'))
PYENTRY
        [ "$?" = 0 ] || { result FAIL "could not read desktop launch paths"; exit 1; }
        { IFS= read -r ENTRY_DIR; IFS= read -r ENTRY_APP; } < "$T/entry-launch"
    }
    start_entry_venue() {
        read_entry_launch
        VENUE_START_DIR=$ENTRY_DIR VENUE_APP=$ENTRY_APP start_venue "$T/reboot-ok"
    }
    read_entry_launch
    ENTRY_CONFIG=$ENTRY_DIR/anchorbolt.json
    entry_loss_notes() {
        curl -sf --max-time 2 "$URL/api/alert/smoke" |
            jq --arg text "$LOSS" '[.alerts[] | select(.event == "note" and (.text | startswith($text)))] | length'
    }
    entry_notes_equal() { [ "$(entry_loss_notes)" = "$1" ]; }
    printf '%s\n' '{"deny-call":true}' > "$ENTRY_CONFIG"
    rm -f "$MARK"
    : > "$T/start.log"
    information="the autostart entry $ENTRY_FILE does not carry --deny-call: started from it, this app would run without it; to keep it, write \"denyCall\": true in $ENTRY_CONFIG"
    LOG_INFORMATION_BEFORE=$(venue_log | grep -Fc "$information")
    MISTAKE_AFTER=$(start_event_cursor)
    start_venue "$T/reboot-ok" --deny-call
    check "entry-only config sends a later heartbeat" heartbeats_continue
    check "entry config read from another folder sends its mistake note once" mistake_notes_equal 1
    check "misspelt entry setting reports missing option once" [ "$(grep -Fc "$information" "$T/start.log")" = 1 ]
    check "misspelt entry setting reports missing option once in log" [ "$(venue_log | grep -Fc "$information")" = "$((LOG_INFORMATION_BEFORE + 1))" ]
    check "misspelt entry config is usable" [ "$(grep -Fc 'could not start this app now' "$T/start.log")" = 0 ]
    check "misspelt entry setting leaves reboot available" caps_match '.reboot == true'
    r=$(cmd '{"action":"reboot"}')
    check "misspelt entry setting allows reboot" jq -e '.ok == true' <<<"$r"
    check "misspelt entry setting reboot marker written" [ -e "$MARK" ]
    ab_wait_or_fail "$START_PID" 30; wait "$START_PID" 2>/dev/null; START_PID=
    rm -f "$ENTRY_CONFIG" "$MARK"
    for setting in call images; do
        if [ "$setting" = call ]; then
            flag=--deny-call; key=denyCall
            LOSS='this start refuses less than the last one: call is not refused any more (was set by --deny-call)'
        else
            flag=--no-screenshots; key=noScreenshots
            LOSS='this start refuses less than the last one: images are sent again (was set by --no-screenshots)'
        fi
        rm -f "$ENTRY_CONFIG" "$MARK"
        information="the autostart entry $ENTRY_FILE does not carry $flag: started from it, this app would run without it; to keep it, write \"$key\": true in $ENTRY_CONFIG"
        LOG_INFORMATION_BEFORE=$(venue_log | grep -Fc "$information")
        : > "$T/start.log"
        start_venue "$T/reboot-ok" "$flag"
        check "$setting: caps.reboot true" caps_match '.reboot == true'
        check "$setting: only explicit command refusals" jq -e --arg setting "$setting" \
            'if $setting == "call" then .refuses == ["call"] else (.refuses // []) == [] end' <<<"$(app_state)"
        check "$setting: later heartbeats continue" heartbeats_continue
        check "$setting: more heartbeats continue" heartbeats_continue
        check "$setting: information once on console" [ "$(grep -Fc "$information" "$T/start.log")" = 1 ]
        check "$setting: information once in supervisor log" [ "$(venue_log | grep -Fc "$information")" = "$((LOG_INFORMATION_BEFORE + 1))" ]
        stop_venue
        start_venue "$T/reboot-ok" "$flag"
        check "$setting: the next start gives the information again" [ "$(grep -Fc "$information" "$T/start.log")" = 2 ]
        BASE_NOTES=$(entry_loss_notes)
        r=$(cmd '{"action":"reboot"}')
        check "$setting: reboot accepted" jq -e '.ok == true' <<<"$r"
        check "$setting: reboot marker written" [ -e "$MARK" ]
        ab_wait_or_fail "$START_PID" 30; wait "$START_PID" 2>/dev/null; START_PID=
        : > "$T/start.log"
        start_entry_venue
        check "$setting: entry launch reports loss once" [ "$(grep -Fc "$LOSS" "$T/start.log")" = 1 ]
        check "$setting: entry launch sends one note" ab_wait_until 20 entry_notes_equal "$((BASE_NOTES + 1))"
        check "$setting: entry launch carries no refusal" caps_match '.call == true and .screenshots == true and .reboot == true'
        check "$setting: no information without settings" [ "$(grep -Fc 'the autostart entry ' "$T/start.log")" = 0 ]
        stop_venue
        start_venue "$T/reboot-ok" "$flag"
        stop_venue
        start_entry_venue
        check "$setting: a second loss is reported again" [ "$(grep -Fc "$LOSS" "$T/start.log")" = 2 ]
        check "$setting: a second loss sends another note" ab_wait_until 20 entry_notes_equal "$((BASE_NOTES + 2))"
        stop_venue
        rm -f "$MARK"

        printf '{"%s":true}\n' "$key" > "$ENTRY_CONFIG"
        : > "$T/start.log"
        start_entry_venue
        check "$setting: persisted entry has no missing setting" [ "$(grep -Fc 'does not carry' "$T/start.log")" = 0 ]
        if [ "$setting" = call ]; then
            check "persisted entry refuses call" http_refusal call tc_set --deny-call
        else
            check "persisted entry keeps images off" caps_match '.screenshots == false'
        fi
        stop_venue
        rm -f "$ENTRY_CONFIG"
    done

    log "5h. a start from another folder has the refusals of the -p folder's config"
    REFUSAL_TOKEN=$TOKEN
    use_app smoke-entry
    ENTRY_PROJECT=$T/entry-app
    ENTRY_HOME=$T/entry-home   # where a desktop that ignores Path= runs the entry
    mkdir -p "$ENTRY_PROJECT/bin" "$ENTRY_PROJECT/work" "$ENTRY_HOME"
    cp "$T/app/mcpapp" "$ENTRY_PROJECT/bin/entry-app"
    jq -n --argjson port "$MCP_PORT" \
        '{denyCall:true, denyUpdate:true, cwd:"work", port:$port, watchdogTimeout:3}' > "$ENTRY_PROJECT/anchorbolt.json"
    VENUE_APP=$ENTRY_PROJECT start_venue "$T/reboot-ok"   # the entry has no token: save the identity
    stop_venue
    autostart_off
    desktop_entry "$ENTRY_PROJECT" > "$T/entry-on.log" 2>&1
    check "5h. setup-autostart names the settings of the -p folder" grep -Fq \
        'refusal settings in it now: denyCall, denyUpdate' "$T/entry-on.log"
    python3 - "$XDG_CONFIG_HOME"/autostart/anchorbolt-*.desktop > "$T/entry-exec" <<'PYEXEC'
import shlex, sys
line = next(l for l in open(sys.argv[1]) if l.startswith('Exec='))
print(*shlex.split(line[len('Exec='):]), sep='\n')
PYEXEC
    ENTRY_EXEC=()
    while IFS= read -r word; do ENTRY_EXEC+=("$word"); done < "$T/entry-exec"
    check "5h. the entry runs start -p <folder>" [ "${ENTRY_EXEC[*]}" = "$BIN start -p $ENTRY_PROJECT" ]
    unread_notes() {  # notes about a config that is not read, since $ENTRY_AFTER
        curl -sf --max-time 2 "$URL/api/alert/$APP_ID?after=$ENTRY_AFTER" |
            jq -r '.alerts[] | select(.event == "note" and (.text | contains(" is not read "))) | .text'
    }
    unread_note_once() { [ "$(unread_notes)" = "$left_out" ]; }
    start_entry_home() {  # the entry's command, run from $ENTRY_HOME
        rm -f "$T/app.pid"
        : > "$T/entry-start.log"
        (cd "$ENTRY_HOME" && exec "${ENTRY_EXEC[@]}") > "$T/entry-start.log" 2>&1 &
        START_PID=$!; ab_track_pid "$START_PID"
        echo "$START_PID" > "$T/start.pid"
    }
    entry_home_up() {
        local pid; pid=$(app_pid)
        [ -n "$pid" ] && app_state | jq -e --argjson pid "$pid" '.live == true and .health.app.pid == $pid' >/dev/null
    }
    entry_home_refuses() {  # $1 = label
        check "5h. $1: the server sees the app" ab_wait_until 30 entry_home_up
        check "5h. $1: the config of the -p folder is loaded" \
            [ "$(grep -Fc "config loaded: $ENTRY_PROJECT/anchorbolt.json" "$T/entry-start.log")" = 1 ]
        check "5h. $1: its refusals are in effect" grep -Fq \
            "commands refused here: call (config \"denyCall\": true), update (config \"denyUpdate\": true); config file: $ENTRY_PROJECT/anchorbolt.json" \
            "$T/entry-start.log"
        check "5h. $1: caps" caps_match '.call == false and .update == false and .restart == true'
        check "5h. $1: a call is refused" http_refusal call tc_set --deny-call
        check "5h. $1: the app runs in the folder next to the config" \
            [ "$(readlink "/proc/$(app_pid)/cwd")" = "$ENTRY_PROJECT/work" ]
    }
    ENTRY_AFTER=$(start_event_cursor)
    start_entry_home
    entry_home_refuses "empty folder"
    check "5h. empty folder: no config is left out" [ "$(grep -Fc 'is not read' "$T/entry-start.log")" = 0 ]
    check "5h. empty folder: no note about it" eval 'heartbeats_continue && [ -z "$(unread_notes)" ]'
    stop_venue
    printf '%s\n' '{"denyReboot":true}' > "$ENTRY_HOME/anchorbolt.json"
    start_entry_home
    entry_home_refuses "config in the current folder"
    check "5h. config in the current folder: reboot is not refused" caps_match '.reboot == true'
    left_out="$ENTRY_HOME/anchorbolt.json is not read (config: $ENTRY_PROJECT/anchorbolt.json); to use it, pass --config $ENTRY_HOME/anchorbolt.json"
    check "5h. the config left out is named once" [ "$(grep -Fc 'is not read' "$T/entry-start.log")" = 1 ]
    check "5h. it is named with the way to use it" grep -Fq "$left_out" "$T/entry-start.log"
    check "5h. the same line arrives as a note" ab_wait_until 30 unread_note_once
    check "5h. a later heartbeat" heartbeats_continue
    check "5h. the note stays one" unread_note_once
    stop_venue
    rm -f "$ENTRY_PROJECT/anchorbolt.json"
    LOSS='this start refuses less than the last one: call is not refused any more (was set by config "denyCall": true)'
    start_entry_home
    check "5h. no config in the -p folder: the current folder's is still not read" ab_wait_until 30 grep -Fq \
        "$ENTRY_HOME/anchorbolt.json is not read (config: none); to use it, pass --config $ENTRY_HOME/anchorbolt.json" "$T/entry-start.log"
    check "5h. no config in the -p folder: nothing is refused" ab_wait_until 30 grep -Fq \
        'commands refused here: none; config file: none' "$T/entry-start.log"
    check "5h. no config in the -p folder: the loss names the file to write" ab_wait_until 30 eval \
        'grep -F "$LOSS" "$T/entry-start.log" | grep -Fq " in $ENTRY_PROJECT/anchorbolt.json"'
    stop_venue
    jq -n --argjson port "$MCP_PORT" '{cwd:"absent", port:$port}' > "$ENTRY_PROJECT/anchorbolt.json"
    start_entry_home
    check "5h. a working directory that does not exist is named" ab_wait_until 30 grep -Fq \
        "the app's working directory $ENTRY_PROJECT/absent does not exist" "$T/entry-start.log"
    check "5h. the app is still tried" ab_wait_until 30 grep -Fq 'app exited (code 126)' "$T/entry-start.log"
    stop_venue
    cp "$T/app/mcpapp" "$ENTRY_PROJECT/bin/other"
    jq -n --argjson port "$MCP_PORT" '{app:"bin/other", port:$port}' > "$ENTRY_PROJECT/anchorbolt.json"
    ENTRY_EXEC=("$BIN" start -p "$ENTRY_PROJECT/")
    start_entry_home
    check "5h. a separator at the end of -p: the folder's own app wins over the config's" ab_wait_until 30 \
        grep -Fq "supervising $ENTRY_PROJECT/bin/entry-app (" "$T/entry-start.log"
    stop_venue
    autostart_off
    use_app smoke "$REFUSAL_TOKEN"
fi
stop_serve

log "6. refusal records and other live apps"
DATA=$T/data-refusal-records
VLOG=$T/venue-records
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] || { result FAIL "record token minting failed"; exit 1; }
TOKEN_B=$("$SBIN" token agent new smoke-b --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN_B" ] || { result FAIL "second app token minting failed"; exit 1; }
VENUE_APP=$T/app/mcpapp
VENUE_START_DIR=$T/app
ENTRY_CONFIG=$T/app/anchorbolt.json
rm -f "$ENTRY_CONFIG"
autostart_on
start_serve
LOSS='this start refuses less than the last one: call is not refused any more (was set by --deny-call)'
loss_notes() {
    curl -sf --max-time 2 "$URL/api/alert/smoke" |
        jq --arg text "$LOSS" '[.alerts[] | select(.event == "note" and (.text | startswith($text)))] | length'
}
notes_equal() { [ "$(loss_notes)" = "$1" ]; }
start_venue "$T/reboot-ok" --deny-call
stop_venue
BASE_NOTES=$(loss_notes)
: > "$T/start.log"
start_venue "$T/reboot-ok"
check "6a. losing call is said once" [ "$(grep -Fc "$LOSS" "$T/start.log")" = 1 ]
check "6a. one note reaches the server" ab_wait_until 20 notes_equal "$((BASE_NOTES + 1))"
stop_venue
: > "$T/start.log"
start_venue "$T/reboot-ok"
check "6a. third start says no loss" [ "$(grep -Fc "$LOSS" "$T/start.log")" = 0 ]
stop_venue
: > "$T/start.log"
start_venue "$T/reboot-ok" --deny-call
check "6a. stronger start says no loss" [ "$(grep -Fc "$LOSS" "$T/start.log")" = 0 ]
check "6a. still only one note" notes_equal "$((BASE_NOTES + 1))"

old=$(app_pid)
check "6b. kill the recorded start" ab_kill_pid KILL "$START_PID"
ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
# A child can outlive SIGKILL of its parent; only the recorded child is stopped.
ab_kill_pid TERM "$old" 2>/dev/null || true
ab_wait_or_fail "$old" 20
: > "$T/start.log"
start_venue "$T/reboot-ok"
check "6b. loss after SIGKILL is said once" [ "$(grep -Fc "$LOSS" "$T/start.log")" = 1 ]
check "6b. loss after SIGKILL is a note" ab_wait_until 20 notes_equal "$((BASE_NOTES + 2))"
stop_venue

log "6c. another app's settings do not refuse a reboot"
mkdir -p "$T/app-b"
cp "$VENUE_APP" "$T/app-b/mcpapp"
cat > "$T/reboot-b" <<HOOK
#!/usr/bin/env bash
source "$(cd "$(dirname "$0")" && pwd)/lib/portable.sh"
pid=\$(cat "$T/start-b.pid")
ab_kill_pid 0 "\$pid" || exit 1
touch "$T/reboot-b-marker"
ab_kill_pid TERM "\$pid"
HOOK
chmod +x "$T/reboot-b"
b_state() { curl -sf --max-time 2 "$URL/api/apps" | jq -e '.[] | select(.id == "smoke-b")'; }
b_ready() {
    [ -s "$T/b-app.pid" ] || return 1
    b_state | jq -e --argjson pid "$(cat "$T/b-app.pid")" \
        '.live == true and .health.app.pid == $pid' >/dev/null
}
start_venue "$T/reboot-ok" --deny-call
(cd "$T/app-b" && APP_PIDFILE=$T/b-app.pid APP_CALLS=$T/b-calls \
    ANCHORBOLT_REBOOT_CMD=$T/reboot-b exec "$BIN" start -p "$T/app-b/mcpapp" \
    --server "$URL" --token "$TOKEN_B" --port "$OTHER_MCP_PORT" --watchdog-timeout 3 \
    --log-dir "$T/b-logs") >> "$T/start-b.log" 2>&1 &
B_PID=$!; ab_track_pid "$B_PID"
echo "$B_PID" > "$T/start-b.pid"
ab_wait_until 30 b_ready || { result FAIL "second app did not connect"; exit 1; }
check "6c. B advertises reboot" jq -e '.health.venue.caps.reboot == true and (.refuses // []) == []' <<<"$(b_state)"
r=$(curl -s --max-time 60 -H 'Content-Type: application/json' -d '{"action":"reboot"}' "$URL/api/command/smoke-b")
check "6c. B reboot accepted while A's entry lacks denyCall" jq -e '.ok == true' <<<"$r"
check "6c. B marker written" [ -e "$T/reboot-b-marker" ]
ab_wait_or_fail "$B_PID" 30; wait "$B_PID" 2>/dev/null
check "6c. B hook left A running" kill -0 "$START_PID"
stop_venue

if [ "$(ab_os)" != linux ]; then
    result SKIP "6d/g. autostart entries (Linux only)"
else
    printf '%s\n' '{"noScreenshots":true}' > "$ENTRY_CONFIG"
    start_venue "$T/reboot-ok" --deny-call
    "$BIN" setup-autostart status -p "$VENUE_APP" > "$T/record-plan.log" 2>&1
    check "6g. status prints config refusal keys" grep -Fq 'refusal settings in it now: noScreenshots' "$T/record-plan.log"
    check "6g. status prints last start's missing refusal" grep -Fq \
        'the last start of this app refused call (--deny-call), which that file does not have: started from this entry it would not be refused; to keep it, write "denyCall": true in ' "$T/record-plan.log"
    stop_venue

    printf '%s\n' '{"denyCall":true}' > "$ENTRY_CONFIG"
    ENTRY_FILE=$(grep -Fl "X-AnchorBolt-App=$VENUE_APP" "$XDG_CONFIG_HOME"/autostart/anchorbolt-*.desktop)
    sed '/^Exec=/s/$/ --config x.json/' "$ENTRY_FILE" > "$T/changed-entry"
    cp "$T/changed-entry" "$ENTRY_FILE"
    : > "$T/start.log"
    rm -f "$MARK"
    start_venue "$T/reboot-ok"
    information="the autostart entry $ENTRY_FILE was changed by hand (the command line differs); what it carries over is not known here"
    check "6d. hand-edited entry information once" [ "$(grep -Fc "$information" "$T/start.log")" = 1 ]
    check "6d. hand-edited entry information in supervisor log" [ "$(venue_log | grep -Fc "$information")" = 1 ]
    r=$(cmd '{"action":"reboot"}')
    check "6d. hand-edited entry accepts reboot" jq -e '.ok == true' <<<"$r"
    check "6d. edited entry runs marker" [ -e "$MARK" ]
    ab_wait_or_fail "$START_PID" 30; wait "$START_PID" 2>/dev/null; START_PID=
    desktop_entry "$VENUE_APP" >> "$T/autostart.log" 2>&1
    rm -f "$MARK" "$ENTRY_CONFIG"
fi

log "6f0. an app that keeps ending after a reboot that did not happen"
mkdir -p "$T/short-app"
cat > "$T/short-app/app" <<'SHORT'
#!/bin/sh
echo $$ > "$APP_PIDFILE"
printf '%s %s\n' "$$" "$(LC_ALL=C ps -o lstart= -p $$)" >> "$AB_CHILDREN"
if [ -e "$SHORT_RUNS" ]; then echo run >> "$SHORT_RUNS"; exit 3; fi
exec sleep 600
SHORT
chmod +x "$T/short-app/app"
export SHORT_RUNS=$T/short-runs
SHORT_TEXT='the app ended 3 times within 10 s after a reboot that did not happen; it is started again every 30 s until it runs longer'
short_state() { curl -sf --max-time 2 "$URL/api/apps" | jq -e '.[] | select(.id == "smoke-short") | .live == true' >/dev/null; }
short_cmd() { curl -s --max-time 60 -H 'Content-Type: application/json' -d "$1" "$URL/api/command/smoke-short"; }
short_notes() {
    curl -sf --max-time 2 "$URL/api/alert/smoke-short" |
        jq -e --arg text "$SHORT_TEXT" '[.alerts[] | select(.event == "note" and .text == $text)] | length == 1' >/dev/null
}
short_count() { [ "$(wc -l < "$SHORT_RUNS" 2>/dev/null)" -ge "$1" ]; }
SHORT_TOKEN=$("$SBIN" token agent new smoke-short --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
rm -f "$T/app.pid"
ANCHORBOLT_REBOOT_CMD=true ANCHORBOLT_TEST_REBOOT_WAIT_SEC=2 "$BIN" start -p "$T/short-app/app" --log-dir "$VLOG" \
    --watchdog-timeout 3 --port "$MCP_PORT" --server "$URL" --token "$SHORT_TOKEN" --no-screenshots >> "$T/start.log" 2>&1 &
START_PID=$!; ab_track_pid "$START_PID"
check "6f0. venue connects" ab_wait_until 30 short_state
: > "$SHORT_RUNS"
r=$(short_cmd '{"action":"reboot"}')
check "6f0. reboot accepted" jq -e '.ok == true' <<<"$r"
check "6f0. started again three times at the usual pace" ab_wait_until 25 short_count 3
check "6f0. one note" ab_wait_until 8 short_notes
sleep 6
check "6f0. no fourth start in the longer pause" [ "$(wc -l < "$SHORT_RUNS")" -eq 3 ]
rm -f "$SHORT_RUNS"   # from now on it runs
old=$(app_pid)
r=$(short_cmd '{"action":"restart"}')
check "6f0. restart accepted in the longer pause" jq -e '.ok == true' <<<"$r"
short_new() { [ "$(app_pid)" != "$old" ] && kill -0 "$(app_pid)" 2>/dev/null; }
check "6f0. a restart does not wait for the pause" ab_wait_until 5 short_new
check "6f0. still one note" short_notes
stop_venue

log "6f. update during reboot wait, and reboot during update"
printf '%s\n' '{"noScreenshots":true,"update":["sleep 10"]}' > "$ENTRY_CONFIG"
: > "$T/start.log"
ANCHORBOLT_TEST_REBOOT_WAIT_SEC=15 start_venue true
old=$(app_pid)
r=$(cmd '{"action":"reboot"}')
check "6f. inert reboot command accepted" jq -e '.ok == true' <<<"$r"
r=$(cmd '{"action":"reboot"}')
check "6f. another reboot reports in progress" jq -e '.ok == false and .error == "a reboot is already in progress"' <<<"$r"
r=$(cmd '{"action":"update"}')
check "6f. update refused during reboot wait" jq -e '.ok == false and .error == "a reboot is in progress; try again after it"' <<<"$r"
r=$(cmd '{"action":"rollback"}')
check "6f. rollback refused during reboot wait" jq -e '.ok == false and .error == "a reboot is in progress; try again after it"' <<<"$r"
check "6f. app comes back after reboot wait" wait_app "$old"
old=$(app_pid)
r=$(cmd '{"action":"update"}')
check "6f. update accepted after reboot wait" jq -e '.ok == true' <<<"$r"
check "6f. update finishes and app restarts" wait_app "$old"
old=$(app_pid)
r=$(cmd '{"action":"rollback"}')
check "6f. rollback accepted after reboot wait" jq -e '.ok == true' <<<"$r"
check "6f. app restarts after rollback" wait_app "$old"
stop_venue

printf '%s\n' '{"noScreenshots":true,"update":["sleep 30"]}' > "$ENTRY_CONFIG"
: > "$T/start.log"
rm -f "$MARK"
start_venue "$T/reboot-ok"
old=$(app_pid)
r=$(cmd '{"action":"update"}')
check "6f. sleeping update accepted" jq -e '.ok == true' <<<"$r"
update_sleeping() { venue_log | grep -Fq '[update] $ sleep 30'; }
check "6f. update reaches sleeping step" ab_wait_until 10 update_sleeping
r=$(cmd '{"action":"update"}')
check "6f. second update still reports running" jq -e '.ok == false and .error == "an update is already running"' <<<"$r"
r=$(cmd '{"action":"rollback"}')
check "6f. rollback still reports running update" jq -e '.ok == false and .error == "an update is running; wait for it to finish"' <<<"$r"
r=$(cmd '{"action":"reboot"}')
check "6f. reboot refused during update" jq -e '.ok == false and .error == "an update is running; wait for it to finish"' <<<"$r"
check "6f. reboot during update leaves no marker" [ ! -e "$MARK" ]
check "6f. sleeping update finishes and app restarts" wait_app "$old"
r=$(cmd '{"action":"reboot"}')
check "6f. reboot accepted after update" jq -e '.ok == true' <<<"$r"
check "6f. reboot after update runs marker" [ -e "$MARK" ]
ab_wait_or_fail "$START_PID" 30; wait "$START_PID" 2>/dev/null; START_PID=
rm -f "$MARK" "$ENTRY_CONFIG"

log "6f2. start is stopped while a step of an update runs that prints nothing"
cat > "$T/app/silent-step" <<'STEP'
#!/bin/sh
printf '%s %s\n' "$$" "$(LC_ALL=C ps -o lstart= -p $$)" >> "$AB_CHILDREN"
case "${1:-}" in
    removed) rm -f mcpapp || exit 1 ;;
    replaced|together|owngroup) rm -f mcpapp && printf 'cut off\n' > mcpapp || exit 1 ;;
esac
sleep 25 &
child=$!
printf '%s %s\n' "$child" "$(LC_ALL=C ps -o lstart= -p "$child")" >> "$AB_CHILDREN"
echo "$child" > step-child.pid
echo $$ > step.pid
wait "$child"
STEP
chmod +x "$T/app/silent-step"
cp -p "$VENUE_APP" "$T/before-silent-step"
silent_step() {
    STEP_PID=$(cat "$T/app/step.pid" 2>/dev/null)
    STEP_CHILD_PID=$(cat "$T/app/step-child.pid" 2>/dev/null)
    [ -n "$STEP_PID" ] && [ -n "$STEP_CHILD_PID" ] &&
        kill -0 "$STEP_PID" 2>/dev/null && kill -0 "$STEP_CHILD_PID" 2>/dev/null
}
silent_cut_received() {
    curl -sf --max-time 2 "$URL/api/log/$APP_ID?after=$SILENT_LOG_AFTER" |
        jq -e '.lines | any(.text | contains("[update] stopped: start is ending; the step was ended"))' >/dev/null
}
for scenario in up frozen removed replaced together owngroup; do
    step="exec ./silent-step $scenario"
    if [ "$scenario" = owngroup ]; then
        if command -v timeout >/dev/null 2>&1; then step="timeout 60 ./silent-step owngroup"
        else step='bash -c "set -m; ./silent-step owngroup & wait"'; fi
    fi
    jq -n --arg step "$step" '{noScreenshots:true, update:[$step]}' > "$ENTRY_CONFIG"
    rm -f "$T/app/step.pid" "$T/app/step-child.pid"
    start_venue "$T/reboot-ok"
    if [ "$scenario" = replaced ] || [ "$scenario" = together ] || [ "$scenario" = owngroup ]; then
        SILENT_LOG_AFTER=$(curl -sf --max-time 2 "$URL/api/log/$APP_ID" | jq -er '.next')
        check "6f2. $scenario: read the server log cursor" [ -n "$SILENT_LOG_AFTER" ]
    fi
    r=$(cmd '{"action":"update"}')
    check "6f2. $scenario: silent update accepted" jq -e '.ok == true' <<<"$r"
    check "6f2. $scenario: the step and its child run" ab_wait_until 10 silent_step
    if [ "$scenario" = owngroup ]; then
        step_group=$(ps -o pgid= -p "$STEP_PID" | tr -d ' ')
        step_session=$(ps -o sess= -p "$STEP_PID" 2>/dev/null | tr -d ' ')
        if [ "$(uname -s)" != Darwin ]; then
            session_group=$(ps -o pgid= -p "$step_session" | tr -d ' ')
            check "6f2. $scenario: the step has its own group in the session" \
                test -n "$step_group" -a -n "$session_group" -a "$step_group" != "$session_group"
        fi
    fi
    if [ "$scenario" = frozen ]; then kill -STOP "$SERVE_PID"; sleep 4; fi
    if [ "$scenario" = together ]; then
        kill -TERM "$STEP_PID" "$STEP_CHILD_PID" "$START_PID"
    else
        kill -TERM "$START_PID"
    fi
    # A frozen server holds the stop up for its bound of 4 s.
    check "6f2. $scenario: start ends within 8 seconds" ab_wait_pid "$START_PID" 8
    ab_wait_or_fail "$START_PID" 40; wait "$START_PID"; status=$?; START_PID=
    check "6f2. $scenario: with status 0" [ "$status" = 0 ]
    check "6f2. $scenario: the step is gone" ab_wait_pid "$STEP_PID" 3
    check "6f2. $scenario: its child is gone" ab_wait_pid "$STEP_CHILD_PID" 3
    [ "$scenario" != frozen ] || kill -CONT "$SERVE_PID"
    if [ "$scenario" != up ] && [ "$scenario" != frozen ]; then
        check "6f2. $scenario: the old binary is back byte for byte" cmp -s "$T/before-silent-step" "$VENUE_APP"
        check "6f2. $scenario: the binary is executable" [ -x "$VENUE_APP" ]
    fi
    start_venue "$T/reboot-ok"
    check "6f2. $scenario: another start runs" kill -0 "$START_PID"
    if [ "$scenario" = replaced ] || [ "$scenario" = together ] || [ "$scenario" = owngroup ]; then
        check "6f2. $scenario: the cut reaches the server after the next start connects" ab_wait_until 20 silent_cut_received
        r=$(curl -sf --max-time 2 "$URL/api/log/$APP_ID?after=$SILENT_LOG_AFTER")
        check "6f2. $scenario: no failed update in the server log" jq -e '.lines | all(.text | contains("update FAILED") | not)' <<<"$r"
    fi
    stop_venue
done
rm -f "$ENTRY_CONFIG" "$T/app/step.pid" "$T/app/step-child.pid"

log "6f3. a step fails after it removed or replaced the app's binary"
silent_log() {  # text
    curl -sf --max-time 2 "$URL/api/log/$APP_ID?after=$SILENT_LOG_AFTER" |
        jq -e --arg text "$1" '.lines | any(.text | contains($text))' >/dev/null
}
for scenario in removed replaced untouched blocked; do
    case $scenario in
        removed) step='rm -f mcpapp; exit 3' ;;
        replaced) step="rm -f mcpapp; printf 'cut off\\n' > mcpapp; exit 3" ;;
        untouched) step='exit 3' ;;
        blocked) step='rm -f mcpapp; mkdir mcpapp; exit 3' ;;
    esac
    jq -n --arg step "$step" '{noScreenshots:true, update:[$step]}' > "$ENTRY_CONFIG"
    start_venue "$T/reboot-ok"
    SILENT_LOG_AFTER=$(curl -sf --max-time 2 "$URL/api/log/$APP_ID" | jq -er '.next')
    old=$(app_pid)
    r=$(cmd '{"action":"update"}')
    check "6f3. $scenario: update accepted" jq -e '.ok == true' <<<"$r"
    check "6f3. $scenario: the failure is in the log" ab_wait_until 20 silent_log 'update FAILED (exit 3)'
    if [ "$scenario" = blocked ]; then
        check "6f3. blocked: the log says that the binary could not be put back" \
            ab_wait_until 10 silent_log '[update] the previous binary could not be put back: '
        check "6f3. blocked: no line says that the previous binary is used" \
            [ "$(silent_log 'previous binary is used' && echo yes)" = "" ]
        # Nothing to start: start gives up.
        ab_wait_or_fail "$START_PID" 20; wait "$START_PID"; status=$?; START_PID=
        check "6f3. blocked: start ends with status 1" [ "$status" = 1 ]
        check "6f3. blocked: the directory stays" rmdir "$VENUE_APP"
        cp "$T/before-silent-step" "$VENUE_APP"
        chmod +x "$VENUE_APP"
        continue
    fi
    if [ "$scenario" != untouched ]; then
        check "6f3. $scenario: the log says that the binary was put back" ab_wait_until 10 silent_log '[update] the previous binary was put back'
    else
        check "6f3. untouched: the log says that the binary is the same" \
            ab_wait_until 10 silent_log '[update] the binary is still the one from before the update'
    fi
    check "6f3. $scenario: the binary is the old one" cmp -s "$T/before-silent-step" "$VENUE_APP"
    check "6f3. $scenario: the app starts again after the failed step" wait_app "$old"
    [ "$scenario" != untouched ] ||
        check "6f3. untouched: nothing was put back" [ "$(silent_log 'was put back' && echo yes)" = "" ]
    stop_venue
done
rm -f "$ENTRY_CONFIG" "$T/before-silent-step"

log "6e. an update drops a config key and leaves an app that cannot start"
mkdir -p "$T/update-project/bin"
cp "$T/app/mcpapp" "$T/update-project/bin/mcpapp"
cat > "$T/update-project/drop-key" <<'HOOK'
#!/bin/sh
printf '%s\n' '{}' > anchorbolt.json
printf '#!/bin/sh\nexit 127\n' > bin/mcpapp
chmod +x bin/mcpapp
HOOK
chmod +x "$T/update-project/drop-key"
jq -n --arg step "$T/update-project/drop-key" '{denyCall:true, update:[$step]}' > "$T/update-project/anchorbolt.json"
SMOKE_TOKEN=$TOKEN
use_app smoke-update
VENUE_APP=$T/update-project/bin/mcpapp
VENUE_START_DIR=$T/update-project
: > "$T/start.log"
start_venue "$T/reboot-ok"
r=$(cmd '{"action":"update"}')
check "6e. update starts" jq -e '.ok == true' <<<"$r"
UPDATE_LOG_FROM=$(($(venue_log | wc -l) + 1))
unstartable_rolled_back() {
    venue_log | tail -n "+$UPDATE_LOG_FROM" | grep -Fq 'rolling back: the new binary could not be started; previous binary restored'
}
check "6e. exit 127 rolls back" ab_wait_until 20 unstartable_rolled_back
check "6e. start stays up" kill -0 "$START_PID"
check "6e. the previous app is back" cmp -s "$T/app/mcpapp" "$VENUE_APP"
stop_venue
: > "$T/start.log"
start_venue "$T/reboot-ok"
check "6e. new start reports the lost config refusal" grep -Fq \
    'call is not refused any more (was set by config "denyCall": true)' "$T/start.log"
stop_venue
# Lines of a venue that sends records again because the server holds fewer.
resend_count() { venue_log | grep -Fc 'the fleet server holds records only up to'; }
RESENDS_BEFORE=$(resend_count)
# Unlike the script fixtures above, this app holds the executable inode open.
log "6h. update and rollback while a real executable is running"
# Events from here on: after this place in the list, and made after this time.
mark_events() { ROLL_AFTER=$(start_event_cursor); ROLL_SINCE=$(date +%Y-%m-%dT%H:%M:%S); }
rollback_events() {
    curl -sf --max-time 2 "$URL/api/alert/$APP_ID?after=$ROLL_AFTER" |
        jq --arg since "$ROLL_SINCE" '.alerts |= map(select(.at >= $since))'
}
ROLL_PROJECT=$T/rollback-project
mkdir -p "$ROLL_PROJECT/bin"
ROLL_BASH=$(command -v bash)
# macOS ends a copied system binary at its start until the copy is signed again
# (ad hoc here), and the copy starts only when it is signed before the trailer is
# appended. cp keeps the mode, and the original may be read-only.
rollback_copy() {  # target, trailer ("" = none)
    cp "$ROLL_BASH" "$1" && chmod u+w "$1" || return 1
    if [ "$(ab_os)" = macos ] && command -v codesign >/dev/null; then
        codesign -f -s - "$1" || return 1
    fi
    if [ -n "$2" ]; then printf "$2" >> "$1"; fi
}
# Check the renamed copy and both appended versions before using them.
rollback_bash_probe() {
    rollback_copy "$ROLL_PROJECT/bin/app" "" &&
        rollback_copy "$ROLL_PROJECT/next-app" '\nAB_ROLLBACK_NEW\n' &&
        rollback_copy "$ROLL_PROJECT/bad-app" '\nAB_ROLLBACK_FAIL' || return 1
    python3 -I - "$ROLL_PROJECT/bin/app" <<'PYPROBE' || return 1
import sys
with open(sys.argv[1], "rb") as f:
    magic = f.read(4)
sys.exit(0 if magic in (b"\x7fELF", b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe",
                        b"\xfe\xed\xfa\xcf", b"\xca\xfe\xba\xbf") else 1)
PYPROBE
    "$ROLL_PROJECT/bin/app" --noprofile --norc -c 'test -n "$BASH_VERSION"' &&
        "$ROLL_PROJECT/next-app" --noprofile --norc -c 'test -n "$BASH_VERSION"' &&
        "$ROLL_PROJECT/bad-app" --noprofile --norc -c 'test -n "$BASH_VERSION"'
}
{ rollback_bash_probe; ROLL_PROBE=$?; } > "$T/rollback-probe.log" 2>&1
if [ "$ROLL_PROBE" != 0 ]; then
    if [ "$(ab_os)" = macos ]; then
        result SKIP "6h. live executable update/rollback (1 section; a copied bash does not run here, exit $ROLL_PROBE)"
    else
        result FAIL "6h. copied bash must run; see rollback-probe.log"
    fi
else
    cat > "$ROLL_PROJECT/run-child" <<'WRAPPER'
# Run by bin/app (the copied bash), with fake app and project as arguments.
# Only the bad update exits immediately; the restored old file runs normally.
if [ "$(tail -c 16 "$2/bin/app")" = AB_ROLLBACK_FAIL ]; then exit 1; fi
export AB_WRAPPER_PID=$$
"$1" &
child=$!
printf '%s\n' "$child" >> "$2/child-pids"
printf '%s %s\n' "$$" "$(LC_ALL=C ps -o lstart= -p $$)" >> "$AB_CHILDREN"
trap 'kill -TERM "$child" 2>/dev/null || :' TERM
trap 'kill -INT "$child" 2>/dev/null || :' INT
trap 'kill -HUP "$child" 2>/dev/null || :' HUP
status=0
# wait can return because a trap ran; keep waiting until the child is reaped.
while :; do
    wait "$child"
    status=$?
    kill -0 "$child" 2>/dev/null || break
done
exit "$status"
WRAPPER
    cat > "$ROLL_PROJECT/install-next" <<'INSTALL'
#!/bin/sh
set -eu
# A linker replaces the directory entry, rather than writing the running inode.
rm -f bin/app
cp next-app bin/app
chmod +x bin/app
INSTALL
    chmod +x "$ROLL_PROJECT/install-next"
    jq -n --arg wrapper "$ROLL_PROJECT/run-child" --arg fake "$T/app/mcpapp" \
        --arg project "$ROLL_PROJECT" \
        '{args:["--noprofile","--norc",$wrapper,$fake,$project], update:["./install-next"]}' \
        > "$ROLL_PROJECT/anchorbolt.json"
    VENUE_APP=$ROLL_PROJECT/bin/app
    VENUE_START_DIR=$ROLL_PROJECT
    # cksum on stdin is portable to BSD and compares content, without filenames.
    rollback_sum() { cksum < "$1"; }
    ROLL_OLD_SUM=$(rollback_sum "$VENUE_APP")
    ROLL_NEW_SUM=$(rollback_sum "$ROLL_PROJECT/next-app")
    check "6h. old and updated binaries differ" [ "$ROLL_OLD_SUM" != "$ROLL_NEW_SUM" ]
    use_app smoke-rollback
    ROLL_TOKEN=$TOKEN
    mark_events
    ROLL_LOG_AFTER=$(curl -sf --max-time 2 "$URL/api/log/$APP_ID" | jq -er '.next')
    rollback_event() {  # event type, text prefix, minimum count
        rollback_events | jq -e --arg event "$1" --arg text "$2" --argjson count "$3" \
            '[.alerts[] | select(.event == $event and (.text | startswith($text)))] | length >= $count' >/dev/null
    }
    rollback_log() {  # text, minimum count
        curl -sf --max-time 2 "$URL/api/log/$APP_ID?after=$ROLL_LOG_AFTER" |
            jq -e --arg text "$1" --argjson count "$2" \
                '[.lines[] | select(.text | contains($text))] | length >= $count' >/dev/null
    }
    rollback_healthy() {  # the server has health for the current wrapper PID
        local pid; pid=$(app_pid)
        [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null || return 1
        app_state | jq -e --argjson pid "$pid" \
            '.live == true and .health.app.pid == $pid' >/dev/null
    }
    ROLL_EXE_SKIPPED=0
    rollback_exe_check() {  # $1 = text; only /proc tells which file a process runs
        if [ "$(ab_os)" = linux ]; then check "$1" rollback_exe
        else ROLL_EXE_SKIPPED=$((ROLL_EXE_SKIPPED + 1)); fi
    }
    rollback_exe() {
        local pid; pid=$(app_pid)
        [ "$(readlink "/proc/$pid/exe")" = "$VENUE_APP" ] &&
            [ "/proc/$pid/exe" -ef "$VENUE_APP" ]
    }
    rollback_bin_clean() {
        python3 -I - "$ROLL_PROJECT/bin" <<'PYCLEAN'
import os, sys
names = set(os.listdir(sys.argv[1]))
sys.exit(0 if names == {"app", "app.prev"} else "unexpected bin entries: " + repr(names))
PYCLEAN
    }
    rollback_children_gone() {
        local pid
        while read -r pid; do
            if kill -0 "$pid" 2>/dev/null; then return 1; fi
        done < "$ROLL_PROJECT/child-pids"
    }
    start_venue "$T/reboot-ok"
    rollback_exe_check "6h. original process runs bin/app (Linux /proc)"
    old=$(app_pid)
    r=$(cmd '{"action":"update"}')
    check "6h. real update accepted" jq -e '.ok == true' <<<"$r"
    check "6h. updated app has a new pid" wait_app "$old"
    check "6h. updated app answers health" ab_wait_until 30 rollback_healthy
    check "6h. updated binary checksum" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_NEW_SUM" ]
    rollback_exe_check "6h. updated process runs bin/app (Linux /proc)"
    check "6h. update verified in server event list" ab_wait_until 30 rollback_event update \
        'update verified: app healthy on the new binary' 1
    for round in 1 2; do
        old=$(app_pid)
        r=$(cmd '{"action":"rollback"}')
        check "6h. rollback $round accepted with its text" jq -e \
            '.ok == true and .result.message == "previous binary restored; restarting"' <<<"$r"
        check "6h. rollback $round has a new pid" wait_app "$old"
        check "6h. rollback $round answers health" ab_wait_until 30 rollback_healthy
        check "6h. rollback $round restores original checksum" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
        check "6h. rollback $round keeps prev checksum" [ "$(rollback_sum "$VENUE_APP.prev")" = "$ROLL_OLD_SUM" ]
        rollback_exe_check "6h. rollback $round process runs bin/app (Linux /proc)"
        check "6h. rollback $round leaves no temp in bin" rollback_bin_clean
        check "6h. rollback $round log reaches server" ab_wait_until 20 rollback_log \
            '[update] manual rollback: previous binary restored; restarting' "$round"
        check "6h. rollback $round restart reaches server event list" ab_wait_until 20 rollback_event restart \
            'remote restart requested' "$round"
    done
    # Same binary format and launch arguments, but the trailer makes the new
    # bash exit before starting its child or answering health.
    cp "$ROLL_PROJECT/bad-app" "$ROLL_PROJECT/next-app"
    old=$(app_pid)
    r=$(cmd '{"action":"update"}')
    check "6h. failing update accepted" jq -e '.ok == true' <<<"$r"
    check "6h. automatic rollback event reaches server" ab_wait_until 40 rollback_event update \
        'rolling back: the new binary exited before passing the boot grace; previous binary restored' 1
    check "6h. automatic rollback launches a new pid" wait_app "$old"
    check "6h. automatic rollback answers health" ab_wait_until 30 rollback_healthy
    check "6h. automatic rollback restores checksum" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
    rollback_exe_check "6h. automatic rollback process runs bin/app (Linux /proc)"
    check "6h. automatic rollback leaves no temp in bin" rollback_bin_clean
    stop_venue
    check "6h. no fake app child left behind" ab_wait_until 10 rollback_children_gone
    [ "$ROLL_EXE_SKIPPED" = 0 ] ||
        result SKIP "6h. process runs bin/app ($ROLL_EXE_SKIPPED checks; needs /proc, Linux only)"
fi

log "6h2. first run checks and backup failures"
if [ "$ROLL_PROBE" != 0 ]; then
    result SKIP "6h2. first run checks (a copied bash does not run here, exit $ROLL_PROBE)"
else
    cp "$VENUE_APP" "$ROLL_PROJECT/old-app"
    rollback_copy "$ROLL_PROJECT/good-app" '\nAB_ROLLBACK_NEW\n'
    ROLL_NEW_SUM=$(rollback_sum "$ROLL_PROJECT/good-app")
    # A fresh wrapper PID appears before health. Only new binaries use the
    # selected health mode; the old one always answers immediately.
    cp "$ROLL_PROJECT/run-child" "$ROLL_PROJECT/run-first"
    python3 -I - "$ROLL_PROJECT/run-first" <<'PYWRAP'
import sys
p = sys.argv[1]
s = open(p).read()
s = s.replace('export AB_WRAPPER_PID=$$', '''export AB_WRAPPER_PID=$$
echo $$ > "$APP_PIDFILE"
mode=$(cat "$2/health-mode")
if [ "$(tail -c 16 "$2/bin/app")" = AB_ROLLBACK_NEW ]; then
    case "$mode" in
        delayed) export AB_HEALTH_DELAY=6 ;;
        exit-after-3) sleep 3; exit 1 ;;
        none) export AB_NO_HEALTH=1 ;;
        stubborn) trap '' TERM; while :; do sleep 0.2; done ;;
        gives-up) while [ ! -e "$2/cut-go" ]; do sleep 0.2; done; exit 127 ;;
        exit-after-restart)
            if [ -e "$2/new-ran" ]; then exit 1; fi
            touch "$2/new-ran"
            export AB_HEALTH_DELAY=6 ;;
    esac
fi''')
open(p, 'w').write(s)
PYWRAP
    cat > "$ROLL_PROJECT/install-first" <<'INSTALLFIRST'
#!/bin/sh
set -eu
touch step-ran
rm -f bin/app
cp next-app bin/app
case "$(cat install-mode)" in
    noexec) chmod 644 bin/app ;;
    readonly) chmod 644 bin/app; chmod a-w bin ;;
    *) chmod +x bin/app ;;
esac
INSTALLFIRST
    chmod +x "$ROLL_PROJECT/install-first"
    first_config() {
        jq -n --arg wrapper "$ROLL_PROJECT/run-first" --arg fake "$T/app/mcpapp" \
            --arg project "$ROLL_PROJECT" \
            '{args:["--noprofile","--norc",$wrapper,$fake,$project],update:["./install-first"]}' \
            > "$ROLL_PROJECT/anchorbolt.json"
    }
    first_reset() {  # new binary health mode, optional reboot hook and grace
        cp "$ROLL_PROJECT/old-app" "$VENUE_APP"
        cp "$ROLL_PROJECT/good-app" "$ROLL_PROJECT/next-app"
        rm -f "$VENUE_APP.prev" "$ROLL_PROJECT/new-ran" "$ROLL_PROJECT/step-ran"
        printf '%s\n' "$1" > "$ROLL_PROJECT/health-mode"
        echo exec > "$ROLL_PROJECT/install-mode"
        first_config
        FIRST_LOG_FROM=$(($(venue_log | wc -l) + 1))
        : > "$T/start.log"
        mark_events
        if [ "$1" = delayed ]; then start_venue "${2:-$T/reboot-ok}" --grace "${3:-12}"
        else start_venue "${2:-$T/reboot-ok}" --grace "${3:-4}"; fi
    }
    first_log_count() {  # lines with this text in the supervisor log since first_reset
        venue_log | tail -n "+$FIRST_LOG_FROM" | grep -Fc "$1"
    }
    first_pid_changed() {
        local pid; pid=$(app_pid)
        [ -n "$pid" ] && [ "$pid" != "$1" ] && kill -0 "$pid" 2>/dev/null
    }
    first_events_exact() {  # update prefix, count, rolling-back count, down count
        rollback_events | jq -e --arg text "$1" --argjson count "$2" --argjson rolls "$3" --argjson down "$4" \
            '([.alerts[] | select(.event == "update" and (.text | startswith($text)))] | length) == $count and
             ([.alerts[] | select(.text | startswith("rolling back:"))] | length) == $rolls and
             ([.alerts[] | select(.event == "down")] | length) == $down' >/dev/null
    }
    first_action() {  # old pid, seconds from the next pid appearing, action
        ab_wait_until 17 first_pid_changed "$1" || return 1
        app_pid > "$ROLL_PROJECT/new-pid"
        sleep "$2"
        cmd "{\"action\":\"$3\"}" > "$ROLL_PROJECT/action-reply"
        jq -e '.ok == true' "$ROLL_PROJECT/action-reply" >/dev/null
    }
    first_exe() {
        if [ "$(ab_os)" = linux ]; then check "$1" rollback_exe
        else result SKIP "$1 (needs /proc, Linux only)"; fi
    }
    # The running executable can be unlinked while its process keeps running.
    # An old .prev belongs to an earlier update, never to this missing binary.
    for next in good bad; do
        first_reset immediate
        cp "$ROLL_PROJECT/old-app" "$VENUE_APP.prev"
        prev_sum=$(rollback_sum "$VENUE_APP.prev")
        if [ "$next" = bad ]; then cp "$ROLL_PROJECT/bad-app" "$ROLL_PROJECT/next-app"; fi
        old=$(app_pid)
        rm "$VENUE_APP"
        check "6h2. missing/$next old process still runs" kill -0 "$old"
        r=$(cmd '{"action":"update"}')
        check "6h2. missing/$next update accepted" jq -e '.ok == true' <<<"$r"
        check "6h2. missing/$next update runs its step" ab_wait_until 10 test -e "$ROLL_PROJECT/step-ran"
        check "6h2. missing/$next binary comes back" ab_wait_until 10 test -x "$VENUE_APP"
        if [ "$next" = good ]; then
            check "6h2. missing/good verified" ab_wait_until 12 rollback_event update 'update verified:' 1
            check "6h2. missing/good new binary healthy" ab_wait_until 8 rollback_healthy
            check "6h2. missing/good new checksum" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_NEW_SUM" ]
        else
            no_backup='the new binary did not pass its first run and there is no previous binary from this update; it is not rolled back'
            check "6h2. missing/bad has no backup from this update" ab_wait_until 12 rollback_event alert "$no_backup" 1
            check "6h2. missing/bad is not replaced by older prev" \
                [ "$(rollback_sum "$VENUE_APP")" = "$(rollback_sum "$ROLL_PROJECT/bad-app")" ]
        fi
        check "6h2. missing/$next existing prev unchanged" [ "$(rollback_sum "$VENUE_APP.prev")" = "$prev_sum" ]
        check "6h2. missing/$next logged once" \
            [ "$(first_log_count '[update] there is no current binary to keep; an existing previous one stays')" = 1 ]
        stop_venue
        check "6h2. missing/$next no automatic rollback" first_events_exact 'rolling back:' 0 0 0
    done

    CANNOT_START='rolling back: the new binary could not be started; previous binary restored'
    EXITED_EARLY='rolling back: the new binary exited before passing the boot grace; previous binary restored'
    for broken in empty zeros truncated noexec; do
        first_reset immediate
        case "$broken" in
            empty) : > "$ROLL_PROJECT/next-app" ;;
            zeros) dd if=/dev/zero of="$ROLL_PROJECT/next-app" bs=16384 count=1 2>/dev/null ;;
            truncated) dd if="$ROLL_PROJECT/good-app" of="$ROLL_PROJECT/next-app" bs=3000 count=1 2>/dev/null ;;
            noexec) echo noexec > "$ROLL_PROJECT/install-mode" ;;
        esac
        old=$(app_pid)
        r=$(cmd '{"action":"update"}')
        check "6h2. $broken update accepted" jq -e '.ok == true' <<<"$r"
        check "6h2. $broken rolls back" ab_wait_until 17 rollback_event update 'rolling back:' 1
        check "6h2. $broken start stays up" kill -0 "$START_PID"
        check "6h2. $broken old binary has a new pid" ab_wait_until 8 first_pid_changed "$old"
        check "6h2. $broken old binary answers health" ab_wait_until 8 rollback_healthy
        check "6h2. $broken restores checksum" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
        first_exe "6h2. $broken process runs restored binary"
        expected=$CANNOT_START
        # A truncated native image can exec and then fault in its loader.
        if grep -q 'app killed by signal' "$T/start.log"; then expected=$EXITED_EARLY; fi
        stop_venue
        check "6h2. $broken exactly one rollback, right cause, no down" first_events_exact "$expected" 1 1 0
        check "6h2. $broken never verified" first_events_exact 'update verified:' 0 1 0
    done
    # Each start has its own remote-restart rate limit. The watcher runs before
    # Update so command delivery time cannot hide the new process appearing.
    for health in immediate delayed none; do
        for delay in 0.3 1 2; do
            first_reset "$health"
            old=$(app_pid)
            first_action "$old" "$delay" restart & watcher=$!; ab_track_pid "$watcher"
            r=$(cmd '{"action":"update"}')
            check "6h2. $health/$delay update accepted" jq -e '.ok == true' <<<"$r"
            wait "$watcher"; action_ok=$?
            check "6h2. $health/$delay restart accepted" [ "$action_ok" = 0 ]
            new=$(cat "$ROLL_PROJECT/new-pid")
            check "6h2. $health/$delay restarted new binary" ab_wait_until 8 first_pid_changed "$new"
            check "6h2. $health/$delay verified" ab_wait_until 12 rollback_event update 'update verified:' 1
            check "6h2. $health/$delay new checksum stays" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_NEW_SUM" ]
            if [ "$health" != none ]; then
                check "6h2. $health/$delay health after restart" ab_wait_until 8 rollback_healthy
            fi
            first_exe "6h2. $health/$delay process runs new binary"
            stop_venue
            check "6h2. $health/$delay verified once, no rollback or down" first_events_exact 'update verified:' 1 0 0
        done
    done
    first_reset exit-after-restart
    old=$(app_pid)
    first_action "$old" 0.3 restart & watcher=$!; ab_track_pid "$watcher"
    r=$(cmd '{"action":"update"}')
    check "6h2. exit after restart update accepted" jq -e '.ok == true' <<<"$r"
    wait "$watcher"; action_ok=$?
    check "6h2. exit after restart request accepted" [ "$action_ok" = 0 ]
    check "6h2. exit after restart rolls back" ab_wait_until 12 rollback_event update "$EXITED_EARLY" 1
    check "6h2. exit after restart restores checksum" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
    check "6h2. exit after restart old binary healthy" ab_wait_until 8 rollback_healthy
    stop_venue
    check "6h2. exit after restart exactly one rollback, no down" first_events_exact "$EXITED_EARLY" 1 1 0

    first_reset delayed
    old=$(app_pid)
    first_action "$old" 0.3 rollback & watcher=$!; ab_track_pid "$watcher"
    r=$(cmd '{"action":"update"}')
    check "6h2. manual rollback update accepted" jq -e '.ok == true' <<<"$r"
    wait "$watcher"; action_ok=$?
    check "6h2. manual rollback accepted" [ "$action_ok" = 0 ]
    new=$(cat "$ROLL_PROJECT/new-pid")
    check "6h2. manual rollback old binary has a new pid" ab_wait_until 8 first_pid_changed "$new"
    check "6h2. manual rollback restores checksum" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
    check "6h2. manual rollback old binary healthy" ab_wait_until 8 rollback_healthy
    stop_venue
    check "6h2. manual rollback neither verifies nor rolls back old binary" first_events_exact 'update verified:' 0 0 0

    if [ "$(id -u)" = 0 ]; then
        result SKIP "6h2. restore and backup failures in read-only bin (root bypasses directory permissions)"
    else
        why=$(python3 -I -c 'import os,errno; print(os.strerror(errno.EACCES))')
        first_reset immediate
        old=$(app_pid)
        echo readonly > "$ROLL_PROJECT/install-mode"
        r=$(cmd '{"action":"update"}')
        check "6h2. restore failure update accepted" jq -e '.ok == true' <<<"$r"
        first_restore_retried() { [ "$(first_log_count '[update] rollback FAILED:')" -ge 3 ]; }
        check "6h2. restore fails at least three times" ab_wait_until 30 first_restore_retried
        check "6h2. start stays up after failed restores" kill -0 "$START_PID"
        check "6h2. restore failure event delivered" ab_wait_until 8 rollback_event update 'rollback FAILED:' 1
        check "6h2. restore failure once, no rollback or down yet" first_events_exact 'rollback FAILED:' 1 0 0
        check "6h2. restore failure event has fixed path-free text" jq -e \
            --arg text "rollback FAILED: the previous binary could not be restored; the reason is in the venue's log" \
            '[.alerts[] | select(.event == "update" and (.text | startswith("rollback FAILED:"))) | .text] |
             length == 1 and all(.[]; . == $text and
                 (contains("/") | not) and (contains("\\") | not) and (test("[A-Za-z]:\\\\") | not))' \
            <<<"$(rollback_events)"
        check "6h2. restore failure log includes path and reason" \
            sh -c 'grep -F "[update] rollback FAILED:" | grep -F "$1" | grep -F "$2"' \
            sh "$VENUE_APP" "$why" <<<"$(venue_log | tail -n "+$FIRST_LOG_FROM")"
        chmod u+w "$ROLL_PROJECT/bin"
        check "6h2. writable directory allows restore" ab_wait_until 30 rollback_event update "$CANNOT_START" 1
        check "6h2. restore retry brings old checksum back" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
        check "6h2. restore retry starts old binary" ab_wait_until 15 first_pid_changed "$old"
        check "6h2. restore retry old binary healthy" ab_wait_until 8 rollback_healthy
        stop_venue
        check "6h2. restore failure still once, one rollback, no down" first_events_exact 'rollback FAILED:' 1 1 0
        check "6h2. restore retry reports the usual cause once" first_events_exact "$CANNOT_START" 1 1 0

        first_reset immediate
        stop_venue
        # A real sink accepts every event; a stop event proves it was connected
        # and flushes pending notifications before the count.
        python3 -I - "$OTHER_MCP_PORT" "$ROLL_PROJECT/webhooks" <<'WEBHOOK' &
import http.server, sys
class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args): pass
    def do_POST(self):
        data = self.rfile.read(int(self.headers.get('Content-Length', 0)))
        with open(sys.argv[2], 'ab') as f: f.write(data + b'\n')
        self.send_response(200)
        self.send_header('Content-Length', '0')
        self.end_headers()
http.server.HTTPServer(('127.0.0.1', int(sys.argv[1])), Handler).serve_forever()
WEBHOOK
        hook_pid=$!; ab_track_pid "$hook_pid"
        jq --arg url "http://127.0.0.1:$OTHER_MCP_PORT" \
            '.sinks=[{url:$url,body:"{\"event\":\"{{event}}\",\"text\":\"{{msg}}\"}"}]' \
            "$ROLL_PROJECT/anchorbolt.json" > "$ROLL_PROJECT/config-next"
        mv "$ROLL_PROJECT/config-next" "$ROLL_PROJECT/anchorbolt.json"
        mark_events
        : > "$T/start.log"
        start_venue "$T/reboot-ok" --grace 4
        cp "$ROLL_PROJECT/bad-app" "$VENUE_APP.prev"
        prev_sum=$(rollback_sum "$VENUE_APP.prev")
        old=$(app_pid)
        chmod a-w "$ROLL_PROJECT/bin"
        r=$(cmd '{"action":"update"}')
        chmod u+w "$ROLL_PROJECT/bin"
        failure="update not started: the current binary could not be kept ($why). Nothing was changed."
        check "6h2. backup failure answer" jq -e --arg text "$failure" '.ok == false and .error == $text' <<<"$r"
        check "6h2. backup failure ran no step" test ! -e "$ROLL_PROJECT/step-ran"
        check "6h2. backup failure binary unchanged" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
        check "6h2. backup failure older prev unchanged" [ "$(rollback_sum "$VENUE_APP.prev")" = "$prev_sum" ]
        check "6h2. backup failure same live pid" [ "$(app_pid)" = "$old" ]
        check "6h2. backup failure still healthy" rollback_healthy
        check "6h2. backup failure alert delivered" ab_wait_until 8 rollback_event alert "$failure" 1
        check "6h2. backup failure logged once" [ "$(first_log_count "$failure")" = 1 ]
        r=$(cmd '{"action":"update"}')
        check "6h2. writable directory accepts later update" jq -e '.ok == true' <<<"$r"
        check "6h2. later update runs its step" ab_wait_until 10 test -e "$ROLL_PROJECT/step-ran"
        check "6h2. later update verified" ab_wait_until 12 rollback_event update 'update verified:' 1
        stop_venue
        check "6h2. exactly one backup failure alert, no note" jq -e --arg text "$failure" \
            '([.alerts[] | select(.event == "alert" and .text == $text)] | length) == 1 and
             ([.alerts[] | select(.event == "note" and (.text | startswith("update not started:")))] | length) == 0' \
            <<<"$(rollback_events)"
        check "6h2. webhook sink received stop" grep -q '"event":"stop"' "$ROLL_PROJECT/webhooks"
        check "6h2. backup failure sent to local webhook once" \
            [ "$(grep -F '"event":"alert"' "$ROLL_PROJECT/webhooks" | grep -Fc "$failure")" = 1 ]
        kill -TERM "$hook_pid"; wait "$hook_pid" 2>/dev/null

        ANCHORBOLT_TEST_BACKUP_DELAY_MS=11000 first_reset immediate
        chmod a-w "$ROLL_PROJECT/bin"
        r=$(cmd '{"action":"update"}')
        check "6h2. delayed backup answer says keeping binary first" jq -e \
            '.ok == true and .result.message == "update started: keeping the current binary first - progress streams into the log"' <<<"$r"
        check "6h2. delayed backup failure alert delivered" ab_wait_until 8 rollback_event alert "$failure" 1
        chmod u+w "$ROLL_PROJECT/bin"
        check "6h2. delayed backup failure ran no step" test ! -e "$ROLL_PROJECT/step-ran"
        check "6h2. delayed backup failure binary unchanged" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
        stop_venue
        check "6h2. exactly one delayed backup alert, no note" jq -e --arg text "$failure" \
            '([.alerts[] | select(.event == "alert" and .text == $text)] | length) == 1 and
             ([.alerts[] | select(.event == "note" and (.text | startswith("update not started:")))] | length) == 0' \
            <<<"$(rollback_events)"
    fi
fi

mkdir -p "$T/plain-exit127"
cat > "$T/plain-exit127/app" <<'EXIT127'
#!/bin/sh
exit 127
EXIT127
chmod +x "$T/plain-exit127/app"
use_app smoke-exit127
mark_events
FIRST_LOG_FROM=$(($(venue_log | wc -l) + 1))
(
    cd "$T/plain-exit127" || exit 1
    exec "$BIN" start -p "$T/plain-exit127/app" --log-dir "$VLOG" \
        --port "$MCP_PORT" --server "$URL" --token "$TOKEN" --no-screenshots
) > "$T/start.log" 2>&1 &
START_PID=$!; ab_track_pid "$START_PID"
check "6h2. plain exit 127 ends start" ab_wait_pid "$START_PID" 20
ab_wait_or_fail "$START_PID" 20
wait "$START_PID"; status=$?; START_PID=
check "6h2. plain exit 127 returns 1" [ "$status" = 1 ]
check "6h2. plain exit 127 logs giving up" grep -Fq 'app failed to exec (bad path?); giving up' \
    <<<"$(venue_log | tail -n "+$FIRST_LOG_FROM")"
check "6h2. plain exit 127 sends down" jq -e \
    '[.alerts[] | select(.event == "down" and (.text | contains("giving up")))] | length == 1' \
    <<<"$(rollback_events)"

if [ "$ROLL_PROBE" = 0 ]; then
    log "6h2. an update waits for the last update's first-run check"
    use_app smoke-rollback "$ROLL_TOKEN"
    rollback_copy "$ROLL_PROJECT/second-app" '\nAB_WAIT_SECOND\n'
    ROLL_SECOND_SUM=$(rollback_sum "$ROLL_PROJECT/second-app")
    check "6h2. the two updates install different files" [ "$ROLL_SECOND_SUM" != "$ROLL_NEW_SUM" ]
    mv "$ROLL_PROJECT/install-first" "$ROLL_PROJECT/install-first-once"
    cat > "$ROLL_PROJECT/install-first" <<'INSTALLSECOND'
#!/bin/sh
set -eu
if [ ! -e step-ran ]; then exec ./install-first-once; fi
touch second-step
echo second-update-step
cksum < bin/app > second-base-sum
chmod u+w bin
rm -f bin/app
cp second-app bin/app
chmod +x bin/app
[ ! -e fail-second ] || exit 1
INSTALLSECOND
    chmod +x "$ROLL_PROJECT/install-first"
    WAIT_BEGIN='[update] waiting for the first-run check of the last update'
    WAIT_END='[update] the check of the last update is over; going on'
    WAIT_STOP='[update] stopped while waiting for the first-run check of the last update'
    KEEP_PREV='[update] the previous binary is kept as it is: the current one did not pass its first run'
    second_reset() {
        rm -f "$ROLL_PROJECT/second-step" "$ROLL_PROJECT/second-base-sum"
        first_reset "$@"
    }
    second_ask() {
        local before=$SECONDS r
        r=$(cmd '{"action":"update"}')
        check "6h2. waiting update answered within 3 s" [ "$((SECONDS - before))" -lt 3 ]
        check "6h2. waiting update answer" jq -e \
            '.ok == true and .result.message == "update started: it waits for the first-run check of the last update - progress streams into the log"' <<<"$r"
        check "6h2. waiting update has run no step" test ! -e "$ROLL_PROJECT/second-step"
    }
    second_during_check() {
        local old r
        old=$(app_pid)
        r=$(cmd '{"action":"update"}')
        check "6h2. first update accepted" jq -e '.ok == true' <<<"$r"
        check "6h2. first new binary starts" ab_wait_until 12 first_pid_changed "$old"
        second_ask
    }
    second_order() {  # result text precedes wait end, then the second pipeline and its step
        venue_log | tail -n "+$FIRST_LOG_FROM" | python3 -I -c '
import sys
lines = sys.stdin.read().splitlines()
def at(text):
    return next(i for i, line in enumerate(lines) if text in line)
try:
    result, begin, end = (at(s) for s in sys.argv[1:])
    starts = [i for i, line in enumerate(lines) if "[update] started (" in line]
    assert len(starts) == 2 and begin < result < end < starts[1] < at("[update] second-update-step")
except (StopIteration, AssertionError):
    sys.exit(1)
' "$1" "$WAIT_BEGIN" "$WAIT_END"
    }
    second_finished() {  # expected previous checksum, verified event count
        check "6h2. second update verified" ab_wait_until 20 rollback_event update 'update verified:' "$2"
        check "6h2. second binary runs healthy" ab_wait_until 8 rollback_healthy
        check "6h2. second binary checksum" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_SECOND_SUM" ]
        check "6h2. previous binary checksum" [ "$(rollback_sum "$VENUE_APP.prev")" = "$1" ]
        first_exe "6h2. process runs second binary"
    }

    second_reset delayed
    second_during_check
    r=$(cmd '{"action":"update"}')
    check "6h2. another update while waiting reports running" jq -e \
        '.ok == false and .error == "an update is already running"' <<<"$r"
    second_finished "$ROLL_NEW_SUM" 2
    check "6h2. verified, wait ends, second steps in order" second_order 'update verified:'
    check "6h2. one wait begins" [ "$(first_log_count "$WAIT_BEGIN")" = 1 ]
    check "6h2. one wait ends" [ "$(first_log_count "$WAIT_END")" = 1 ]
    stop_venue

    second_reset exit-after-3
    second_during_check
    second_finished "$ROLL_OLD_SUM" 1
    check "6h2. automatic rollback, wait ends, second steps in order" second_order "$EXITED_EARLY"
    check "6h2. second update starts from restored binary" [ "$(cat "$ROLL_PROJECT/second-base-sum")" = "$ROLL_OLD_SUM" ]
    stop_venue

    second_reset delayed
    second_during_check
    r=$(cmd '{"action":"rollback"}')
    check "6h2. manual rollback during wait accepted" jq -e \
        '.ok == true and .result.message == "previous binary restored; restarting. The waiting update was cancelled."' <<<"$r"
    rollback_cancelled() { [ "$(first_log_count '[update] cancelled by a Roll back before it began')" = 1 ]; }
    check "6h2. manual rollback cancels the waiting update" ab_wait_until 5 rollback_cancelled
    check "6h2. manual rollback old binary healthy after cancelling" ab_wait_until 12 rollback_healthy
    check "6h2. cancelled update ran no step" test ! -e "$ROLL_PROJECT/second-step"
    check "6h2. cancelled update sends a note" ab_wait_until 8 rollback_event note \
        'the waiting update was cancelled by a Roll back before it began' 1
    check "6h2. manual rollback leaves the old binary" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
    r=$(cmd '{"action":"update"}')
    check "6h2. an update after the cancelled one is accepted" jq -e '.ok == true' <<<"$r"
    second_finished "$ROLL_OLD_SUM" 1
    stop_venue

    second_reset delayed
    second_during_check
    rm -f "$MARK"
    r=$(cmd '{"action":"reboot"}')
    check "6h2. reboot during wait accepted" jq -e '.ok == true' <<<"$r"
    check "6h2. reboot hook ran" test -e "$MARK"
    check "6h2. reboot ends start promptly" ab_wait_pid "$START_PID" 6
    ab_wait_or_fail "$START_PID" 6; wait "$START_PID" 2>/dev/null; START_PID=
    check "6h2. reboot runs no second step" test ! -e "$ROLL_PROJECT/second-step"
    check "6h2. reboot leaves previous binary" [ "$(rollback_sum "$VENUE_APP.prev")" = "$ROLL_OLD_SUM" ]

    second_reset delayed "$T/reboot-fail"
    second_during_check
    old=$(app_pid)
    r=$(cmd '{"action":"reboot"}')
    check "6h2. reboot during wait reaches failing command" jq -e \
        '.ok == false and (.error | startswith("reboot failed:"))' <<<"$r"
    check "6h2. failed reboot runs no second step yet" test ! -e "$ROLL_PROJECT/second-step"
    check "6h2. failed reboot starts app again" ab_wait_until 8 first_pid_changed "$old"
    second_finished "$ROLL_NEW_SUM" 2
    check "6h2. failed reboot preserves check before second steps" second_order 'update verified:'
    stop_venue

    for bound in restarts time time-exit time-fail; do
        if [ "$bound" = restarts ]; then
            second_reset none "$T/reboot-fail" 20
            wait_text='the update went on without a new backup: the first-run check of the last update was still open after 3 restarts'
        else
            ANCHORBOLT_TEST_UPDATE_WAIT_SEC=3 second_reset none "$T/reboot-fail" 20
            wait_text='the update went on without a new backup: the first-run check of the last update was still open after 3 seconds'
        fi
        if [ "$bound" = time-exit ]; then cp "$ROLL_PROJECT/bad-app" "$ROLL_PROJECT/second-app"; fi
        if [ "$bound" = time-fail ]; then touch "$ROLL_PROJECT/fail-second"; fi
        second_during_check
        if [ "$bound" = restarts ]; then
            for handoff in 1 2 3; do
                old=$(app_pid)
                r=$(cmd '{"action":"reboot"}')
                check "6h2. bounded wait reboot $handoff fails" jq -e \
                    '.ok == false and (.error | startswith("reboot failed:"))' <<<"$r"
                check "6h2. bounded wait reboot $handoff starts app again" ab_wait_until 12 first_pid_changed "$old"
                if [ "$handoff" != 3 ]; then
                    check "6h2. bounded wait after $handoff restarts runs no step" test ! -e "$ROLL_PROJECT/second-step"
                fi
            done
        fi
        check "6h2. $bound wait sends note" ab_wait_until 8 rollback_event note "$wait_text" 1
        if [ "$bound" = time-exit ]; then
            check "6h2. bounded update that exits rolls back" ab_wait_until 12 rollback_event update "$EXITED_EARLY" 1
            check "6h2. bounded update restores first old binary" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
            check "6h2. bounded update keeps first old backup" [ "$(rollback_sum "$VENUE_APP.prev")" = "$ROLL_OLD_SUM" ]
            check "6h2. bounded update restored binary healthy" ab_wait_until 8 rollback_healthy
            first_exe "6h2. bounded update process runs restored binary"
        elif [ "$bound" = time-fail ]; then
            put_back() { [ "$(first_log_count '[update] the previous binary was put back')" = 1 ]; }
            check "6h2. bounded update that fails puts the backup back" ab_wait_until 12 put_back
            rm -f "$ROLL_PROJECT/fail-second"
            check "6h2. bounded failed update restores first old binary" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
            check "6h2. bounded failed update old binary healthy" ab_wait_until 12 rollback_healthy
        else
            second_finished "$ROLL_OLD_SUM" 1
        fi
        check "6h2. $bound builds from intermediate binary" [ "$(cat "$ROLL_PROJECT/second-base-sum")" = "$ROLL_NEW_SUM" ]
        check "6h2. $bound limit logged once" [ "$(first_log_count "$wait_text")" = 1 ]
        check "6h2. $bound does not report a failed first run or a closed check" \
            [ "$(first_log_count "$KEEP_PREV")/$(first_log_count "$WAIT_END")" = 0/0 ]
        stop_venue
        check "6h2. $bound exactly one note with exact text, no alert" jq -e --arg text "$wait_text" \
            '[.alerts[] | select(.text | startswith("the update went on without a new backup:"))] |
             length == 1 and .[0].event == "note" and .[0].text == $text' <<<"$(rollback_events)"
        if [ "$bound" = time-exit ]; then
            check "6h2. bounded failed update never verified" first_events_exact 'update verified:' 0 1 0
        elif [ "$bound" = time-fail ]; then
            check "6h2. the put back binary has no first-run check" first_events_exact 'update verified:' 0 0 0
        fi
    done

    # The first update finds no binary to back up: the older .prev is not its backup.
    ANCHORBOLT_TEST_UPDATE_WAIT_SEC=3 second_reset none "$T/reboot-fail" 20
    cp "$ROLL_PROJECT/old-app" "$VENUE_APP.prev"
    rm "$VENUE_APP"
    second_during_check
    check "6h2. bounded wait without a backup: no rollback" ab_wait_until 20 rollback_event alert "$no_backup" 1
    check "6h2. bounded wait without a backup keeps the new binary" \
        [ "$(rollback_sum "$VENUE_APP")" = "$(rollback_sum "$ROLL_PROJECT/bad-app")" ]
    check "6h2. bounded wait without a backup leaves the older prev" [ "$(rollback_sum "$VENUE_APP.prev")" = "$ROLL_OLD_SUM" ]
    stop_venue
    rollback_copy "$ROLL_PROJECT/second-app" '\nAB_WAIT_SECOND\n'

    second_reset delayed
    second_during_check
    kill -TERM "$START_PID"
    check "6h2. SIGTERM during wait ends start promptly" ab_wait_pid "$START_PID" 6
    ab_wait_or_fail "$START_PID" 6; wait "$START_PID" 2>/dev/null; START_PID=
    check "6h2. SIGTERM runs no second step" test ! -e "$ROLL_PROJECT/second-step"
    check "6h2. SIGTERM logs wait stopped once" [ "$(first_log_count "$WAIT_STOP")" = 1 ]
    check "6h2. SIGTERM leaves previous binary" [ "$(rollback_sum "$VENUE_APP.prev")" = "$ROLL_OLD_SUM" ]

    if [ "$(id -u)" = 0 ]; then
        result SKIP "6h2. backup after wait and update after failed restore (root bypasses directory permissions)"
    else
        second_reset delayed
        second_during_check
        chmod a-w "$ROLL_PROJECT/bin"
        check "6h2. backup failure after wait is an alert" ab_wait_until 12 rollback_event alert 'update not started:' 1
        chmod u+w "$ROLL_PROJECT/bin"
        check "6h2. backup failure after wait runs no second step" test ! -e "$ROLL_PROJECT/second-step"
        check "6h2. backup failure after wait keeps previous binary" [ "$(rollback_sum "$VENUE_APP.prev")" = "$ROLL_OLD_SUM" ]
        stop_venue
        check "6h2. backup failure after wait sends no note" jq -e \
            '[.alerts[] | select(.event == "note" and (.text | startswith("update not started:")))] | length == 0' \
            <<<"$(rollback_events)"

        second_reset immediate
        echo readonly > "$ROLL_PROJECT/install-mode"
        r=$(cmd '{"action":"update"}')
        check "6h2. read-only update accepted" jq -e '.ok == true' <<<"$r"
        check "6h2. restore fails before next update" ab_wait_until 17 rollback_event update 'rollback FAILED:' 1
        r=$(cmd '{"action":"update"}')
        check "6h2. update after failed restore accepted without waiting" jq -e \
            '.ok == true and (.result.message | contains("it waits") | not)' <<<"$r"
        second_finished "$ROLL_OLD_SUM" 1
        check "6h2. failed restore keeps previous binary once" [ "$(first_log_count "$KEEP_PREV")" = 1 ]
        check "6h2. failed restore does not wait" [ "$(first_log_count "$WAIT_BEGIN")" = 0 ]
        chmod u+w "$ROLL_PROJECT/bin"
        stop_venue
    fi
fi

log "6h2. default pipeline keeps the older backup when the pull changes nothing"
if ! command -v git >/dev/null; then
    result SKIP "6h2. default pipeline (git is not installed)"
elif [ "$ROLL_PROBE" != 0 ]; then
    result SKIP "6h2. default pipeline (a copied bash does not run here, exit $ROLL_PROBE)"
else
    DEFAULT_SOURCE=$ROLL_PROJECT
    ROLL_PROJECT=$T/default-project
    DEFAULT_REMOTE=$T/default-remote.git
    DEFAULT_SEED=$T/default-seed
    default_git() {
        GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null GIT_ALLOW_PROTOCOL=file \
            git -c user.name=Smoke -c user.email=smoke@example.invalid -c commit.gpgSign=false "$@"
    }
    default_setup() {
        default_git init "$DEFAULT_SEED" &&
        echo initial > "$DEFAULT_SEED/revision" &&
        default_git -C "$DEFAULT_SEED" add revision &&
        default_git -C "$DEFAULT_SEED" commit -m initial &&
        default_git clone --bare "$DEFAULT_SEED" "$DEFAULT_REMOTE" &&
        default_git -C "$DEFAULT_SEED" remote add origin "$DEFAULT_REMOTE" &&
        default_git clone "$DEFAULT_REMOTE" "$ROLL_PROJECT"
    }
    if ! default_setup > "$T/default-git.log" 2>&1; then
        result FAIL "6h2. default pipeline local git setup; see default-git.log"
        exit 1
    fi
    default_advance() {  # a new commit in the local bare remote
        echo "$1" > "$DEFAULT_SEED/revision" &&
        default_git -C "$DEFAULT_SEED" commit -am "$1" >> "$T/default-git.log" 2>&1 &&
        default_git -C "$DEFAULT_SEED" push origin HEAD >> "$T/default-git.log" 2>&1
    }
    mkdir -p "$ROLL_PROJECT/bin" "$T/default-tools"
    cp "$DEFAULT_SOURCE/good-app" "$ROLL_PROJECT/bin/app"
    cp "$DEFAULT_SOURCE/old-app" "$ROLL_PROJECT/bin/app.prev"
    cp "$DEFAULT_SOURCE/good-app" "$ROLL_PROJECT/next-app"
    cp "$DEFAULT_SOURCE/run-child" "$ROLL_PROJECT/run-child"
    cat > "$T/default-tools/trusscli" <<'DEFAULTCLI'
#!/bin/sh
set -eu
printf '%s\n' "$*" >> trusscli-ran
if [ "$1" = update ]; then
    if kill -0 "$(cat "$APP_PIDFILE")" 2>/dev/null; then echo alive; else echo gone; fi > update-app-state
fi
if [ "$1" = build ] && [ -e "$FAIL_BUILD" ]; then touch "$HIDE_COMMIT"; exit 1; fi
if [ "$1" = build ]; then
    if [ -e "$INCREMENTAL_BUILD" ]; then
        if [ ! -e object ] || [ revision -nt object ]; then cp next-app object; fi
        if [ ! -e bin/app ] || [ object -nt bin/app ]; then
            rm -f bin/app
            cp object bin/app
            chmod +x bin/app
            echo linked >> linked
        fi
    else
        rm -f bin/app
        cp next-app bin/app
        chmod +x bin/app
    fi
    touch build-ran
fi
DEFAULTCLI
    # Hold only pull; hide rev-parse while the failed-build marker is there.
    cat > "$T/default-tools/git" <<'DEFAULTGIT'
#!/bin/sh
case " $* " in
    *" rev-parse "*) [ ! -e "$HIDE_COMMIT" ] || exit 1 ;;
    *" pull "*)
        if [ -e "$WAIT_PULL" ]; then
            touch pull-waiting
            left=60
            while [ -e "$WAIT_PULL" ]; do
                [ "$left" -gt 0 ] || exit 1
                sleep 1
                left=$((left - 1))
            done
        fi ;;
esac
DEFAULTGIT
    printf 'exec "%s" "$@"\n' "$(command -v git)" >> "$T/default-tools/git"
    chmod +x "$T/default-tools/trusscli" "$T/default-tools/git"
    export FAIL_BUILD=$T/fail-build HIDE_COMMIT=$T/hide-commit
    export WAIT_PULL=$T/wait-pull INCREMENTAL_BUILD=$T/incremental-build
    jq -n --arg wrapper "$ROLL_PROJECT/run-child" --arg fake "$T/app/mcpapp" \
        --arg project "$ROLL_PROJECT" \
        '{args:["--noprofile","--norc",$wrapper,$fake,$project]}' > "$ROLL_PROJECT/anchorbolt.json"
    use_app smoke-default
    VENUE_APP=$ROLL_PROJECT/bin/app
    VENUE_START_DIR=$ROLL_PROJECT
    FIRST_LOG_FROM=$(($(venue_log | wc -l) + 1))
    mark_events
    : > "$T/start.log"
    PATH="$T/default-tools:$PATH" GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null GIT_ALLOW_PROTOCOL=file \
        start_venue "$T/reboot-ok" --grace 4
    default_skipped() { [ "$(first_log_count '[update] already up to date (')" = 1 ]; }
    old=$(app_pid)
    r=$(cmd '{"action":"update"}')
    check "6h2. unchanged default update accepted" jq -e \
        '.ok == true and .result.message == "update started - progress streams into the log; the app is stopped only if there is something to build"' <<<"$r"
    check "6h2. unchanged default logs already up to date" ab_wait_until 8 default_skipped
    check "6h2. unchanged default drops stage" ab_wait_until 3 test ! -e "$VENUE_APP.prev.new"
    check "6h2. unchanged default keeps binary" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_NEW_SUM" ]
    check "6h2. unchanged default keeps older prev" [ "$(rollback_sum "$VENUE_APP.prev")" = "$ROLL_OLD_SUM" ]
    check "6h2. unchanged default keeps pid" [ "$(app_pid)" = "$old" ]
    check "6h2. unchanged default runs no trusscli step" test ! -e "$ROLL_PROJECT/trusscli-ran"
    r=$(cmd '{"action":"rollback"}')
    check "6h2. rollback after unchanged default accepted" jq -e '.ok == true' <<<"$r"
    check "6h2. rollback after unchanged default restarts" ab_wait_until 8 first_pid_changed "$old"
    check "6h2. rollback after unchanged default restores older binary" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
    check "6h2. rollback after unchanged default healthy" ab_wait_until 8 rollback_healthy

    check "6h2. default remote advances" default_advance newer
    old=$(app_pid)
    touch "$WAIT_PULL"
    r=$(cmd '{"action":"update"}')
    check "6h2. changed default update accepted" jq -e '.ok == true' <<<"$r"
    check "6h2. default pull waits" ab_wait_until 10 test -e "$ROLL_PROJECT/pull-waiting"
    check "6h2. default pull keeps pid" [ "$(app_pid)" = "$old" ]
    check "6h2. default pull keeps app healthy" rollback_healthy
    check "6h2. default pull runs no trusscli yet" test ! -e "$ROLL_PROJECT/trusscli-ran"
    rm -f "$WAIT_PULL"
    check "6h2. changed default runs build" ab_wait_until 12 test -e "$ROLL_PROJECT/build-ran"
    check "6h2. default first trusscli step is update" [ "$(head -n 1 "$ROLL_PROJECT/trusscli-ran")" = update ]
    check "6h2. default trusscli update finds old pid gone" [ "$(cat "$ROLL_PROJECT/update-app-state")" = gone ]
    check "6h2. changed default verified" ab_wait_until 15 rollback_event update 'update verified:' 1
    check "6h2. changed default installs binary" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_NEW_SUM" ]
    check "6h2. changed default keeps preceding binary" [ "$(rollback_sum "$VENUE_APP.prev")" = "$ROLL_OLD_SUM" ]
    check "6h2. changed default leaves no stage" test ! -e "$VENUE_APP.prev.new"
    check "6h2. changed default healthy" ab_wait_until 8 rollback_healthy

    rm -f "$ROLL_PROJECT/build-ran" "$ROLL_PROJECT/trusscli-ran" "$VENUE_APP.prev"
    mkdir "$VENUE_APP.prev"
    cp "$DEFAULT_SOURCE/old-app" "$VENUE_APP.prev/older"
    cp "$DEFAULT_SOURCE/old-app" "$ROLL_PROJECT/next-app"
    check "6h2. default remote advances before backup failure" default_advance newest
    old=$(app_pid)
    r=$(cmd '{"action":"update"}')
    check "6h2. default commit failure follows accepted answer" jq -e '.ok == true' <<<"$r"
    check "6h2. default commit failure alert delivered" ab_wait_until 12 rollback_event alert 'update stopped:' 1
    failure=$(rollback_events | jq -r '.alerts[] | select(.event == "alert" and (.text | startswith("update stopped:"))) | .text')
    check "6h2. default commit failure text and exactly one alert, no note" jq -e \
        '([.alerts[] | select(.text | startswith("update stopped:"))]) as $events |
         ($events | length) == 1 and $events[0].event == "alert" and
         ($events[0].text | test("^update stopped: the current binary could not be kept \\(.+\\)\\. The build did not run\\.$"))' \
        <<<"$(rollback_events)"
    check "6h2. default commit failure logged once" [ "$(first_log_count "$failure")" = 1 ]
    check "6h2. default commit failure pulled new commit" \
        [ "$(default_git -C "$ROLL_PROJECT" rev-parse HEAD)" = "$(default_git -C "$DEFAULT_SEED" rev-parse HEAD)" ]
    check "6h2. default commit failure runs no trusscli step" test ! -e "$ROLL_PROJECT/trusscli-ran"
    check "6h2. default commit failure keeps binary" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_NEW_SUM" ]
    check "6h2. default commit failure keeps older prev" [ "$(rollback_sum "$VENUE_APP.prev/older")" = "$ROLL_OLD_SUM" ]
    check "6h2. default commit failure restarts app" ab_wait_until 12 first_pid_changed "$old"
    check "6h2. default commit failure healthy again" ab_wait_until 8 rollback_healthy
    check "6h2. default commit failure drops stage" ab_wait_until 3 test ! -e "$VENUE_APP.prev.new"
    rm "$VENUE_APP.prev/older"
    rmdir "$VENUE_APP.prev"
    r=$(cmd '{"action":"update"}')
    check "6h2. default retry on same commit accepted" jq -e '.ok == true' <<<"$r"
    check "6h2. default retry on same commit builds" ab_wait_until 12 test -e "$ROLL_PROJECT/build-ran"
    check "6h2. default retry on same commit verified" ab_wait_until 15 rollback_event update 'update verified:' 2
    check "6h2. default retry installs binary" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
    check "6h2. default retry keeps preceding binary" [ "$(rollback_sum "$VENUE_APP.prev")" = "$ROLL_NEW_SUM" ]
    check "6h2. default retry leaves no stage" test ! -e "$VENUE_APP.prev.new"

    # After a rollback the binary is not the one the project builds.
    AGAIN='but the binary was rolled back: building again'
    default_skips=$(first_log_count '[update] already up to date (')
    rm -f "$ROLL_PROJECT/build-ran"
    old=$(app_pid)
    r=$(cmd '{"action":"rollback"}')
    check "6h2. default rollback accepted" jq -e '.ok == true' <<<"$r"
    check "6h2. default rollback restarts" ab_wait_until 8 first_pid_changed "$old"
    check "6h2. default rollback restores binary" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_NEW_SUM" ]
    r=$(cmd '{"action":"update"}')
    check "6h2. update after a rollback builds with nothing new" ab_wait_until 12 test -e "$ROLL_PROJECT/build-ran"
    check "6h2. update after a rollback verified" ab_wait_until 15 rollback_event update 'update verified:' 3
    check "6h2. update after a rollback runs the project's binary" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
    check "6h2. update after a rollback says why" [ "$(first_log_count "$AGAIN")" = 1 ]
    cp "$DEFAULT_SOURCE/bad-app" "$ROLL_PROJECT/next-app"
    check "6h2. default remote advances to a bad binary" default_advance bad
    for round in 1 2; do
        rm -f "$ROLL_PROJECT/build-ran"
        r=$(cmd '{"action":"update"}')
        check "6h2. bad default update $round builds" ab_wait_until 12 test -e "$ROLL_PROJECT/build-ran"
        check "6h2. bad default update $round rolls back" ab_wait_until 12 rollback_event update "$EXITED_EARLY" "$round"
        check "6h2. bad default update $round restores binary" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
        check "6h2. bad default update $round old binary healthy" ab_wait_until 8 rollback_healthy
    done
    check "6h2. second bad update says why it builds" [ "$(first_log_count "$AGAIN")" = 2 ]
    cp "$DEFAULT_SOURCE/good-app" "$ROLL_PROJECT/next-app"
    r=$(cmd '{"action":"update"}')
    check "6h2. good update after rollbacks verified" ab_wait_until 15 rollback_event update 'update verified:' 4
    rm -f "$ROLL_PROJECT/build-ran"
    old=$(app_pid)
    r=$(cmd '{"action":"update"}')
    default_skipped_again() { [ "$(first_log_count '[update] already up to date (')" = $((default_skips + 1)) ]; }
    check "6h2. a finished update ends the rebuilding" ab_wait_until 8 default_skipped_again
    check "6h2. already up to date again builds nothing" test ! -e "$ROLL_PROJECT/build-ran"
    check "6h2. already up to date again keeps pid" [ "$(app_pid)" = "$old" ]

    # A build that failed is tried again, also when its commit is not known.
    check "6h2. default remote advances to a failing build" default_advance failing
    : > "$FAIL_BUILD"
    r=$(cmd '{"action":"update"}')
    default_failed() { [ "$(first_log_count '[update] update FAILED (exit 1): trusscli build')" = 1 ]; }
    check "6h2. failing default build fails" ab_wait_until 12 default_failed
    check "6h2. the commit was hidden when it failed" test -e "$HIDE_COMMIT"
    sleep 1
    rm -f "$FAIL_BUILD" "$HIDE_COMMIT"
    FAILED_AGAIN='but the last update failed: building again'
    again_before=$(first_log_count "$FAILED_AGAIN")
    r=$(cmd '{"action":"update"}')
    check "6h2. update after a failed one builds with nothing new" ab_wait_until 12 test -e "$ROLL_PROJECT/build-ran"
    check "6h2. it says why" [ "$(first_log_count "$FAILED_AGAIN")" = "$((again_before + 1))" ]
    check "6h2. update after a failed one verified" ab_wait_until 15 rollback_event update 'update verified:' 5

    log "6h2. put back, then Update builds and links again"
    touch "$INCREMENTAL_BUILD"
    cp "$ROLL_PROJECT/next-app" "$ROLL_PROJECT/object"
    touch -t 202001010000 "$ROLL_PROJECT/revision"
    touch -t 202001010001 "$ROLL_PROJECT/object"
    touch -t 202001010002 "$VENUE_APP"
    : > "$ROLL_PROJECT/linked"
    check "6h2. incremental build is up to date" \
        sh -c 'cd "$1" && "$2" build' sh "$ROLL_PROJECT" "$T/default-tools/trusscli"
    check "6h2. up-to-date build does not link" [ "$(wc -l < "$ROLL_PROJECT/linked")" -eq 0 ]
    cp "$DEFAULT_SOURCE/bad-app" "$ROLL_PROJECT/next-app"
    check "6h2. incremental remote advances to a bad binary" default_advance incremental-bad
    for round in 1 2; do
        rm -f "$ROLL_PROJECT/build-ran"
        r=$(cmd '{"action":"update"}')
        check "6h2. incremental bad update $round accepted" jq -e '.ok == true' <<<"$r"
        check "6h2. incremental bad update $round builds" ab_wait_until 12 test -e "$ROLL_PROJECT/build-ran"
        check "6h2. incremental bad update $round links again" [ "$(wc -l < "$ROLL_PROJECT/linked")" -eq "$round" ]
        check "6h2. incremental bad update $round rolls back" ab_wait_until 12 rollback_event update "$EXITED_EARLY" "$((round + 2))"
        check "6h2. incremental bad update $round restores binary" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_NEW_SUM" ]
        check "6h2. incremental bad update $round old binary healthy" ab_wait_until 8 rollback_healthy
    done
    check "6h2. incremental rollbacks occur exactly once per update" first_events_exact "$EXITED_EARLY" 4 4 0
    rm -f "$INCREMENTAL_BUILD"
    unset WAIT_PULL INCREMENTAL_BUILD
    stop_venue
    ROLL_PROJECT=$DEFAULT_SOURCE
fi

log "6h3. the app is down while an update builds"
if [ "$ROLL_PROBE" != 0 ]; then
    result SKIP "6h3. app down during builds (a copied bash does not run here, exit $ROLL_PROBE)"
else
    use_app smoke-rollback "$ROLL_TOKEN"
    VENUE_APP=$ROLL_PROJECT/bin/app
    VENUE_START_DIR=$ROLL_PROJECT
    cat > "$ROLL_PROJECT/install-first" <<'INSTALLHELD'
#!/bin/sh
set -eu
echo $$ > step.pid
echo update-build-waiting
touch step-ran
left=60
while [ ! -e go ]; do
    [ "$left" -gt 0 ] || exit 1
    sleep 1
    left=$((left - 1))
done
[ ! -e fail ] || exit 1
rm -f bin/app
cp next-app bin/app
chmod +x bin/app
INSTALLHELD
    chmod +x "$ROLL_PROJECT/install-first"
    hold_step() {
        [ -e "$ROLL_PROJECT/step-ran" ] && [ ! -e "$ROLL_PROJECT/go" ] &&
            kill -0 "$(cat "$ROLL_PROJECT/step.pid")" 2>/dev/null
    }
    hold_down() {
        ! kill -0 "$(app_pid)" 2>/dev/null && rollback_children_gone &&
            [ "$(wc -l < "$ROLL_PROJECT/child-pids")" -eq "$HOLD_CHILDREN" ] &&
            [ "$(first_log_count 'app launched (pid ')" -eq "$HOLD_LAUNCHES" ]
    }
    hold_quiet() {
        local tick
        for tick in 1 2 3 4; do
            sleep 1
            hold_step && hold_down || return 1
        done
    }
    hold_heartbeat() {
        app_state | jq -e '.live == true and (.health.venue | has("pid") | not) and
            (.health | has("app") | not) and .health.venue.caps.update == true' >/dev/null
    }
    hold_restarts() {
        rollback_events | jq -e '[.alerts[] | select(.event == "restart")] |
            length == 1 and (.[0].text | startswith("update over"))' >/dev/null
    }
    hold_looping() {
        [ "$(first_log_count 'app launched (pid ')" -ge 2 ] &&
            app_state | jq -e '.live == true' >/dev/null
    }
    for outcome in good fail exits term; do
        rm -f "$ROLL_PROJECT/go" "$ROLL_PROJECT/fail" "$ROLL_PROJECT/step.pid"
        first_reset immediate
        if [ "$outcome" = exits ]; then
            stop_venue
            rm -f "$VENUE_APP"
            cp "$ROLL_PROJECT/bad-app" "$VENUE_APP"
            FIRST_LOG_FROM=$(($(venue_log | wc -l) + 1))
            (
                cd "$ROLL_PROJECT" || exit 1
                ANCHORBOLT_REBOOT_CMD="$T/reboot-ok" exec "$BIN" start -p "$VENUE_APP" --log-dir "$VLOG" \
                    --watchdog-timeout 3 --grace 4 --port "$MCP_PORT" --server "$URL" --token "$TOKEN" --no-screenshots
            ) >> "$T/start.log" 2>&1 &
            START_PID=$!; ab_track_pid "$START_PID"
            echo "$START_PID" > "$T/start.pid"
            check "6h3. exiting app keeps starting" ab_wait_until 12 hold_looping
            check "6h3. exiting app has the bad binary" \
                [ "$(rollback_sum "$VENUE_APP")" = "$(rollback_sum "$ROLL_PROJECT/bad-app")" ]
        fi
        mark_events
        ROLL_LOG_AFTER=$(curl -sf --max-time 2 "$URL/api/log/$APP_ID" | jq -er '.next')
        old=$(app_pid)
        held_sum=$(rollback_sum "$VENUE_APP")
        HOLD_CHILDREN=$(wc -l < "$ROLL_PROJECT/child-pids")
        [ "$outcome" != fail ] || touch "$ROLL_PROJECT/fail"
        r=$(cmd '{"action":"update"}')
        check "6h3. $outcome: update accepted" jq -e '.ok == true' <<<"$r"
        check "6h3. $outcome: step waits" ab_wait_until 10 hold_step
        HOLD_LAUNCHES=$(first_log_count 'app launched (pid ')
        check "6h3. $outcome: old pid is gone" ab_wait_pid "$old" 1
        check "6h3. $outcome: no app starts for at least 4 seconds" hold_quiet
        check "6h3. $outcome: live heartbeat has update but no app or pid" ab_wait_until 12 hold_heartbeat
        check "6h3. $outcome: step output reaches server while waiting" ab_wait_until 12 rollback_log '[update] update-build-waiting' 1
        check "6h3. $outcome: step still waits" hold_step
        check "6h3. $outcome: app is still down" hold_down
        check "6h3. $outcome: binary stays in place" [ "$(rollback_sum "$VENUE_APP")" = "$held_sum" ]
        if [ "$outcome" = good ]; then
            r=$(cmd '{"action":"update"}')
            check "6h3. second update refused" jq -e '.ok == false and .error == "an update is already running"' <<<"$r"
            for action in rollback reboot; do
                r=$(cmd "{\"action\":\"$action\"}")
                check "6h3. $action refused" jq -e '.ok == false and .error == "an update is running; wait for it to finish"' <<<"$r"
            done
            check "6h3. the refusals start nothing while step waits" hold_quiet
        fi
        if [ "$outcome" = term ]; then
            kill -TERM "$START_PID"
            check "6h3. SIGTERM ends start within 8 seconds" ab_wait_pid "$START_PID" 8
            ab_wait_or_fail "$START_PID" 20; wait "$START_PID"; status=$?; START_PID=
            check "6h3. SIGTERM returns status 0" [ "$status" = 0 ]
            check "6h3. SIGTERM starts no app" hold_down
            check "6h3. SIGTERM keeps old binary" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
            continue
        fi
        touch "$ROLL_PROJECT/go"
        check "6h3. $outcome: app comes back with a new pid" wait_app "$old"
        check "6h3. $outcome: app healthy" ab_wait_until 12 rollback_healthy
        if [ "$outcome" = fail ]; then
            check "6h3. failed step keeps old binary" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_OLD_SUM" ]
            check "6h3. failed step logged" ab_wait_until 12 rollback_log 'update FAILED (exit 1)' 1
        else
            check "6h3. $outcome: new binary verified" ab_wait_until 12 rollback_event update 'update verified:' 1
            check "6h3. $outcome: new checksum" [ "$(rollback_sum "$VENUE_APP")" = "$ROLL_NEW_SUM" ]
        fi
        if [ "$outcome" = good ]; then
            check "6h3. exactly one update over restart" ab_wait_until 8 hold_restarts
            new=$(app_pid)
            sleep 5
            check "6h3. same pid after five more seconds" [ "$(app_pid)" = "$new" ]
            check "6h3. still healthy after five more seconds" rollback_healthy
            check "6h3. exactly one new app process" [ "$(wc -l < "$ROLL_PROJECT/child-pids")" -eq "$((HOLD_CHILDREN + 1))" ]
            check "6h3. exactly one new launch" [ "$(first_log_count 'app launched (pid ')" -eq "$((HOLD_LAUNCHES + 1))" ]
            check "6h3. still exactly one update over restart" hold_restarts
            r=$(cmd '{"action":"restart"}')
            check "6h3. restart right after the update is not refused" jq -e '.result.message == "restart initiated"' <<<"$r"
            check "6h3. no offline or down event" jq -e \
                '[.alerts[] | select(.event == "offline" or .event == "down")] | length == 0' <<<"$(rollback_events)"
        fi
        stop_venue
        [ "$outcome" != fail ] ||
            check "6h3. failed step does not roll back" first_events_exact 'rolling back:' 0 0 0
    done
fi

log "6h4. an update that is cut off: what the next start does"
if ! command -v git >/dev/null; then
    result SKIP "6h4. cut off updates (git is not installed)"
elif [ "$ROLL_PROBE" != 0 ]; then
    result SKIP "6h4. cut off updates (a copied bash does not run here, exit $ROLL_PROBE)"
else
    CUT_SOURCE=$ROLL_PROJECT
    ROLL_PROJECT=$T/default-project
    VENUE_APP=$ROLL_PROJECT/bin/app
    VENUE_START_DIR=$ROLL_PROJECT
    use_app smoke-cut
    CUT_MARKER=$(dirname "$(ab_log_folder "$(ab_state_base)" "$VENUE_APP")")/update.json
    cp "$CUT_SOURCE/run-first" "$ROLL_PROJECT/run-first"
    rm -rf "$VENUE_APP.prev" "$ROLL_PROJECT/build-linux"
    mkdir -p "$T/cut-tools" "$ROLL_PROJECT/build-linux"
    # With this file the project folder names bin/app, also while it is missing.
    echo 'TC_APP_OUTPUT_NAME:STRING=app' > "$ROLL_PROJECT/build-linux/CMakeCache.txt"
    # A build that leaves nothing, half a file or a whole one, and then fails,
    # waits as long as cut-hold is there, or ends.
    cat > "$T/cut-tools/trusscli" <<'CUTCLI'
#!/bin/sh
set -eu
echo "$1" >> trusscli-ran
[ "$1" = build ] || exit 0
case "$(cat cut-mode)" in
    untouched) ;;
    missing) rm -f bin/app ;;
    half) rm -f bin/app; dd if=next-app of=bin/app bs=3000 count=1 2>/dev/null; chmod +x bin/app ;;
    whole) rm -f bin/app; cp next-app bin/app; chmod +x bin/app ;;
esac
[ ! -e cut-fail ] || exit 7
. "$CUT_TOOLS/hold"
CUTCLI
    cat > "$T/cut-tools/hold" <<'CUTHOLD'
if [ -e cut-hold ]; then
    printf '%s %s\n' "$$" "$(LC_ALL=C ps -o lstart= -p $$)" >> "$AB_CHILDREN"
    echo $$ > step.pid
    left=60
    while [ -e cut-hold ] && [ "$left" -gt 0 ]; do sleep 1; left=$((left - 1)); done
fi
CUTHOLD
    # pull-hold holds before the pull, pulled-hold after it.
    cat > "$T/cut-tools/git" <<CUTGIT
#!/bin/sh
real="$(command -v git)"
case " \$* " in
    *" pull "*)
        if [ -e pull-hold ]; then rm pull-hold; . "\$CUT_TOOLS/hold"; fi
        "\$real" "\$@" || exit
        if [ -e pulled-hold ]; then rm pulled-hold; . "\$CUT_TOOLS/hold"; fi
        exit 0 ;;
esac
exec "\$real" "\$@"
CUTGIT
    chmod +x "$T/cut-tools/trusscli" "$T/cut-tools/git"
    export CUT_TOOLS=$T/cut-tools
    jq -n --arg wrapper "$ROLL_PROJECT/run-first" --arg fake "$T/app/mcpapp" --arg project "$ROLL_PROJECT" \
        '{args:["--noprofile","--norc",$wrapper,$fake,$project]}' > "$ROLL_PROJECT/anchorbolt.json"
    cut_start() {  # extra args of start
        : > "$T/start.log"
        PATH="$T/cut-tools:$PATH" GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null GIT_ALLOW_PROTOCOL=file \
            start_venue "$T/reboot-ok" --grace "${CUT_GRACE:-4}" "$@"
    }
    CUT_ROUND=0
    cut_reset() {  # health mode of the new binary, extra args: the old binary runs, a new commit waits
        rm -f "$VENUE_APP" "$VENUE_APP.prev" "$CUT_MARKER" "$ROLL_PROJECT"/cut-* "$ROLL_PROJECT/step.pid" \
            "$ROLL_PROJECT/trusscli-ran" "$ROLL_PROJECT/new-ran" "$ROLL_PROJECT/next-app" \
            "$ROLL_PROJECT/pull-hold" "$ROLL_PROJECT/pulled-hold"
        cp "$CUT_SOURCE/old-app" "$VENUE_APP"
        # The backup of an update before this one: another file.
        cp "$CUT_SOURCE/bad-app" "$VENUE_APP.prev"
        cp "$CUT_SOURCE/good-app" "$ROLL_PROJECT/next-app"
        echo "$1" > "$ROLL_PROJECT/health-mode"; shift
        echo whole > "$ROLL_PROJECT/cut-mode"
        CUT_ROUND=$((CUT_ROUND + 1))
        default_advance "cut $CUT_ROUND" || result FAIL "6h4. the remote does not advance"
        FIRST_LOG_FROM=$(($(venue_log | wc -l) + 1))
        mark_events
        cut_start "$@"
    }
    cut_phase() {  # the phase in the marker, "none" without one
        if [ -e "$CUT_MARKER" ]; then jq -r .phase "$CUT_MARKER"; else echo none; fi
    }
    cut_is() { [ "$(cut_phase)" = "$1" ]; }
    cut_held() { [ -s "$ROLL_PROJECT/step.pid" ] && kill -0 "$(cat "$ROLL_PROJECT/step.pid")" 2>/dev/null; }
    cut_update() {  # label
        local r; r=$(cmd '{"action":"update"}')
        check "6h4. $1: update accepted" jq -e '.ok == true' <<<"$r"
    }
    cut_kill() {  # start | tree: SIGKILL for start and the app, with tree for the step as well
        local step group
        ab_kill_pid KILL "$START_PID"; wait "$START_PID" 2>/dev/null; START_PID=
        if [ "$1" = tree ] && cut_held; then
            step=$(cat "$ROLL_PROJECT/step.pid")
            group=$(ps -o pgid= -p "$step" | tr -d ' ')
            [ "$group" != "$(ps -o pgid= -p $$ | tr -d ' ')" ] && kill -KILL "-$group"
            ab_wait_pid "$step" 5 || result FAIL "6h4. the step survived the cut"
        fi
        kill -KILL "$(app_pid)" "$(tail -1 "$ROLL_PROJECT/child-pids")" 2>/dev/null
        ab_wait_pid "$(tail -1 "$ROLL_PROJECT/child-pids")" 5
        rm -f "$ROLL_PROJECT/cut-hold"
    }
    cut_alert() { rollback_event alert "$1" 1; }
    cut_no_alert() { rollback_events | jq -e '[.alerts[] | select(.event == "alert")] | length == 0' >/dev/null; }
    cut_sum() { [ "$(rollback_sum "$1")" = "$2" ]; }
    # With nothing new to pull, Update still builds, and the new binary runs.
    cut_builds_again() {  # label
        rm -f "$ROLL_PROJECT/step.pid" "$ROLL_PROJECT/cut-fail"
        echo whole > "$ROLL_PROJECT/cut-mode"; echo immediate > "$ROLL_PROJECT/health-mode"
        cp "$CUT_SOURCE/good-app" "$ROLL_PROJECT/next-app"
        mark_events
        cut_update "$1, next Update"
        check "6h4. $1: the next Update builds and is verified" ab_wait_until 25 rollback_event update 'update verified:' 1
        check "6h4. $1: the new binary is in place" cut_sum "$VENUE_APP" "$ROLL_NEW_SUM"
        check "6h4. $1: no marker is left" ab_wait_until 5 cut_is none
    }
    CUT_BACK='an update was interrupted; the previous binary was put back. The next Update builds it again'
    CUT_KEPT='an update was interrupted; the previous binary is in place. The next Update builds it again'
    CUT_NONE='an update was interrupted and there is no previous binary; the app may not run until the next Update'
    CUT_CHECK='the first-run check of the last update did not finish; the new binary is started. Roll back is available'
    CUT_LAUNCH='the new binary could not be started and its first-run check had not finished; the previous binary was put back; starting it. The next Update builds the new one again'

    # In the pull, before and after the commit arrived.
    for when in pull pulled; do
        cut_reset immediate
        touch "$ROLL_PROJECT/$when-hold" "$ROLL_PROJECT/cut-hold"
        cut_update "$when"
        check "6h4. $when: the pull waits" ab_wait_until 10 cut_held
        check "6h4. $when: phase pulling" cut_is pulling
        check "6h4. $when: the app runs" kill -0 "$(app_pid)"
        check "6h4. $when: the copy is there" test -e "$VENUE_APP.prev.new"
        cut_kill tree
        cut_start
        check "6h4. $when: the next start says it" ab_wait_until 10 cut_alert "$CUT_KEPT"
        check "6h4. $when: the binary stays, the older backup is not used" cut_sum "$VENUE_APP" "$ROLL_OLD_SUM"
        check "6h4. $when: no copy is left" test ! -e "$VENUE_APP.prev.new"
        check "6h4. $when: phase failed" cut_is failed
        check "6h4. $when: healthy" ab_wait_until 10 rollback_healthy
        cut_builds_again "$when"
        stop_venue
    done

    # In the pull, and the binary is gone: the copy beside it is the one that ran.
    for older in yes no; do
        cut_reset immediate
        [ "$older" = yes ] || rm "$VENUE_APP.prev"
        touch "$ROLL_PROJECT/pull-hold" "$ROLL_PROJECT/cut-hold"
        cut_update "pull, missing, older backup $older"
        check "6h4. pull, missing, older backup $older: the pull waits" ab_wait_until 10 cut_held
        cut_kill tree
        rm "$VENUE_APP"
        cut_start
        check "6h4. pull, missing, older backup $older: said" ab_wait_until 10 cut_alert "$CUT_BACK"
        check "6h4. pull, missing, older backup $older: the binary that ran is back" cut_sum "$VENUE_APP" "$ROLL_OLD_SUM"
        check "6h4. pull, missing, older backup $older: no copy is left" test ! -e "$VENUE_APP.prev.new"
        if [ "$older" = yes ]; then
            check "6h4. pull, missing, older backup $older: that one stays" \
                cut_sum "$VENUE_APP.prev" "$(rollback_sum "$CUT_SOURCE/bad-app")"
        fi
        check "6h4. pull, missing, older backup $older: phase failed" cut_is failed
        check "6h4. pull, missing, older backup $older: healthy" ab_wait_until 10 rollback_healthy
        stop_venue
    done

    # In the build: the step and start are cut, or only start and the step goes on to its end.
    for round in tree/untouched tree/missing tree/half tree/whole start/whole; do
        how=${round%/*} mode=${round#*/}
        cut_reset immediate
        echo "$mode" > "$ROLL_PROJECT/cut-mode"
        touch "$ROLL_PROJECT/cut-hold"
        cut_update "build $round"
        check "6h4. build $round: the build waits" ab_wait_until 15 cut_held
        check "6h4. build $round: phase building" cut_is building
        check "6h4. build $round: the marker holds no command" sh -c '! grep -q trusscli "$1"' sh "$CUT_MARKER"
        step=$(cat "$ROLL_PROJECT/step.pid")
        cut_kill "$how"
        [ "$how" = tree ] || check "6h4. build $round: the step ends by itself" ab_wait_pid "$step" 10
        steps_before=$(wc -l < "$ROLL_PROJECT/trusscli-ran")
        app=$VENUE_APP
        # By the project folder, and with the remote update refused: a repair is no command.
        case $round in
            tree/missing) VENUE_APP=$ROLL_PROJECT; cut_start --deny-update ;;
            tree/whole) cut_start --monitor-only ;;
            *) cut_start ;;
        esac
        VENUE_APP=$app
        text=$CUT_BACK; [ "$mode" != untouched ] || text=$CUT_KEPT
        check "6h4. build $round: the next start says it" ab_wait_until 10 cut_alert "$text"
        check "6h4. build $round: the previous binary is in place" cut_sum "$VENUE_APP" "$ROLL_OLD_SUM"
        check "6h4. build $round: the backup stays" cut_sum "$VENUE_APP.prev" "$ROLL_OLD_SUM"
        check "6h4. build $round: phase failed" cut_is failed
        check "6h4. build $round: healthy" ab_wait_until 10 rollback_healthy
        check "6h4. build $round: the repair runs no step" [ "$(wc -l < "$ROLL_PROJECT/trusscli-ran")" -eq "$steps_before" ]
        if [ "$mode" = missing ] || [ "$mode" = whole ]; then
            stop_venue
            cut_start
            check "6h4. build $round: still failed after another start" cut_is failed
        fi
        cut_builds_again "build $round"
        stop_venue
    done

    # No binary before the update, half of one after the cut: the older backup is not used.
    cut_reset immediate
    rm "$VENUE_APP"
    echo half > "$ROLL_PROJECT/cut-mode"
    touch "$ROLL_PROJECT/cut-hold"
    cut_update "no backup"
    check "6h4. no backup: the build waits" ab_wait_until 15 cut_held
    cut_kill tree
    PATH="$T/cut-tools:$PATH" "$BIN" start -p "$VENUE_APP" --log-dir "$VLOG" --grace 4 --port "$MCP_PORT" \
        --server "$URL" --token "$TOKEN" --no-screenshots >> "$T/start.log" 2>&1 & START_PID=$!; ab_track_pid "$START_PID"
    check "6h4. no backup: said" ab_wait_until 15 cut_alert "$CUT_NONE"
    check "6h4. no backup: the older backup is not put back" \
        sh -c '[ "$(cksum < "$1")" != "$(cksum < "$1.prev")" ]' sh "$VENUE_APP"
    check "6h4. no backup: phase failed" cut_is failed
    ab_kill_pid TERM "$START_PID"; ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=

    # An ordered stop in the build and in the pull repairs by itself; the next start has nothing to say.
    for when in build pull pulled; do
        cut_reset immediate
        echo half > "$ROLL_PROJECT/cut-mode"
        touch "$ROLL_PROJECT/cut-hold"
        phase=failed
        [ "$when" = build ] || touch "$ROLL_PROJECT/$when-hold"
        [ "$when" != pull ] || phase=none
        cut_update "stop in $when"
        check "6h4. stop in $when: the step waits" ab_wait_until 15 cut_held
        stop_venue
        check "6h4. stop in $when: the old binary is in place" cut_sum "$VENUE_APP" "$ROLL_OLD_SUM"
        check "6h4. stop in $when: phase $phase" cut_is "$phase"
        rm -f "$ROLL_PROJECT/cut-hold"
        cut_start
        check "6h4. stop in $when: healthy" ab_wait_until 10 rollback_healthy
        check "6h4. stop in $when: no alert" cut_no_alert
        cut_builds_again "stop in $when"
        stop_venue
    done

    # A failed build is said without its command and remembered by the next start.
    cut_reset immediate
    echo half > "$ROLL_PROJECT/cut-mode"
    touch "$ROLL_PROJECT/cut-fail"
    old=$(app_pid)
    cut_update "failed build"
    check "6h4. failed build: said with step and exit code" ab_wait_until 15 cut_alert \
        'update failed at step 3 (exit 7); the previous binary was put back and the app is started again. The output is in the log'
    check "6h4. failed build: no event holds a command" jq -e '[.alerts[] | select(.text | contains("trusscli"))] | length == 0' <<<"$(rollback_events)"
    check "6h4. failed build: the stop for the build is said" rollback_event update "update to $(default_git -C "$ROLL_PROJECT" rev-parse --short HEAD): app stopped for the build" 1
    check "6h4. failed build: the app is back" wait_app "$old"
    check "6h4. failed build: phase failed" cut_is failed
    stop_venue
    cut_start
    check "6h4. failed build: no alert at the next start" [ "$(rollback_events | jq '[.alerts[] | select(.event == "alert")] | length')" = 1 ]

    # A pull that fails changes nothing: neither what is remembered nor the app.
    mv "$DEFAULT_REMOTE" "$DEFAULT_REMOTE.away"
    mark_events
    cut_update "failed pull after a failed build"
    CUT_PULL='update failed at step 1 (exit 1); the app keeps running. The output is in the log'
    check "6h4. failed pull after a failed build: said" ab_wait_until 10 cut_alert "$CUT_PULL"
    check "6h4. failed pull after a failed build: still failed" cut_is failed
    mv "$DEFAULT_REMOTE.away" "$DEFAULT_REMOTE"
    cut_builds_again "failed build"
    mv "$DEFAULT_REMOTE" "$DEFAULT_REMOTE.away"
    mark_events
    ran=$(wc -l < "$ROLL_PROJECT/trusscli-ran"); old=$(app_pid)
    cut_update "failed pull"
    check "6h4. failed pull: said" ab_wait_until 10 cut_alert "$CUT_PULL"
    check "6h4. failed pull: no marker is left" ab_wait_until 3 cut_is none
    mv "$DEFAULT_REMOTE.away" "$DEFAULT_REMOTE"
    skips=$(first_log_count '[update] already up to date (')
    cut_update "after a failed pull"
    cut_skipped() { [ "$(first_log_count '[update] already up to date (')" -gt "$skips" ]; }
    check "6h4. after a failed pull: nothing new is nothing to do" ab_wait_until 10 cut_skipped
    check "6h4. after a failed pull: no build" [ "$(wc -l < "$ROLL_PROJECT/trusscli-ran")" -eq "$ran" ]
    check "6h4. after a failed pull: same pid" [ "$(app_pid)" = "$old" ]
    stop_venue

    # During the first-run check.
    for how in kill stop; do
        CUT_GRACE=12 cut_reset delayed
        old=$(app_pid)
        cut_update "check, $how"
        check "6h4. check, $how: the new binary starts" ab_wait_until 15 first_pid_changed "$old"
        check "6h4. check, $how: phase checking" cut_is checking
        if [ "$how" = kill ]; then cut_kill tree; else stop_venue; fi
        check "6h4. check, $how: the phase stays" cut_is checking
        echo immediate > "$ROLL_PROJECT/health-mode"
        cut_start
        check "6h4. check, $how: the next start says it" ab_wait_until 10 cut_alert "$CUT_CHECK"
        check "6h4. check, $how: the new binary runs" ab_wait_until 10 rollback_healthy
        check "6h4. check, $how: and is in place" cut_sum "$VENUE_APP" "$ROLL_NEW_SUM"
        check "6h4. check, $how: no marker is left" cut_is none
        old=$(app_pid)
        r=$(cmd '{"action":"rollback"}')
        check "6h4. check, $how: Roll back works" jq -e '.ok == true' <<<"$r"
        check "6h4. check, $how: Roll back restarts" wait_app "$old"
        check "6h4. check, $how: Roll back brings the previous binary" cut_sum "$VENUE_APP" "$ROLL_OLD_SUM"
        stop_venue
        cut_start
        cut_builds_again "check, $how, Roll back and another start"
        stop_venue
    done

    # Cut again before the new binary answered: found again, said once per start.
    CUT_GRACE=12 cut_reset delayed
    old=$(app_pid)
    cut_update "check, cut twice"
    check "6h4. check, cut twice: the new binary starts" ab_wait_until 15 first_pid_changed "$old"
    cut_kill tree
    CUT_GRACE=12 cut_start
    check "6h4. check, cut twice: said" ab_wait_until 5 cut_alert "$CUT_CHECK"
    check "6h4. check, cut twice: still checking before the first answer" cut_is checking
    cut_kill tree
    CUT_GRACE=12 cut_start
    check "6h4. check, cut twice: said again" ab_wait_until 5 rollback_event alert "$CUT_CHECK" 2
    check "6h4. check, cut twice: healthy" ab_wait_until 15 rollback_healthy
    check "6h4. check, cut twice: no marker is left" cut_is none
    check "6h4. check, cut twice: one alert per start" [ "$(rollback_events | jq '[.alerts[] | select(.event == "alert")] | length')" = 2 ]
    stop_venue

    # While the previous binary is put back after a failed first-run check, before and after the rename.
    # Ask for what is used below: -D and a changed rename. The probe's rename only
    # says that it succeeded, so the file is still there.
    echo probe > "$T/cut-probe"
    if strace -D -q -o "$T/cut-trace" -P "$T/cut-probe" -e trace=rename,renameat,renameat2 \
        -e inject=rename,renameat,renameat2:retval=0 mv "$T/cut-probe" "$T/cut-probe-moved" >/dev/null 2>&1 &&
        [ -e "$T/cut-probe" ]; then
        cut_new_launched() { [ "$(first_log_count 'app launched (pid ')" -ge 2 ]; }
        cut_restore_waiting() {
            if [ "$1" = delay_enter ]; then
                [ -f "$VENUE_APP.rollback" ] &&
                    [ "$(wc -c < "$VENUE_APP.rollback")" -eq "$(wc -c < "$VENUE_APP.prev")" ]
            else
                [ ! -e "$VENUE_APP.rollback" ] && cut_sum "$VENUE_APP" "$ROLL_OLD_SUM"
            fi
        }
        for when in delay_enter delay_exit; do
            # The supervisor runs on the main thread; -D keeps start as our child.
            VENUE_PREFIX=(strace -D -q -o "$T/cut-trace" -P "$VENUE_APP.rollback"
                -e trace=rename,renameat,renameat2 -e "inject=rename,renameat,renameat2:$when=30000000")
            CUT_GRACE=12 cut_reset delayed
            VENUE_PREFIX=()
            cp "$CUT_SOURCE/bad-app" "$ROLL_PROJECT/next-app"
            cut_update "restore cut, $when"
            check "6h4. restore cut, $when: the new binary starts" ab_wait_until 15 cut_new_launched
            check "6h4. restore cut, $when: phase building" ab_wait_until 5 cut_is building
            check "6h4. restore cut, $when: the rename waits" ab_wait_until 5 cut_restore_waiting "$when"
            check "6h4. restore cut, $when: still building" cut_is building
            cut_kill start
            CUT_GRACE=4 cut_start
            check "6h4. restore cut, $when: said once" ab_wait_until 10 cut_alert "$CUT_BACK"
            check "6h4. restore cut, $when: the previous binary is back" cut_sum "$VENUE_APP" "$ROLL_OLD_SUM"
            check "6h4. restore cut, $when: phase failed" cut_is failed
            check "6h4. restore cut, $when: healthy" ab_wait_until 10 rollback_healthy
            cut_builds_again "restore cut, $when"
            stop_venue
        done
    else
        result SKIP "6h4. cut in the restore (needs strace with -D and inject)"
    fi

    # The new binary gives up while a later update pulls, and that pull fails.
    CUT_GRACE=12 cut_reset delayed
    old=$(app_pid)
    cut_update "put back in a pull"
    check "6h4. put back in a pull: the new binary starts" ab_wait_until 15 first_pid_changed "$old"
    cut_kill tree
    echo gives-up > "$ROLL_PROJECT/health-mode"
    CUT_GRACE=60 cut_start
    touch "$ROLL_PROJECT/pull-hold" "$ROLL_PROJECT/cut-hold"
    rm -f "$ROLL_PROJECT/step.pid"
    cut_update "put back in a pull, second"
    check "6h4. put back in a pull: the pull waits" ab_wait_until 10 cut_held
    touch "$ROLL_PROJECT/cut-go"
    check "6h4. put back in a pull: put back" ab_wait_until 15 cut_alert "$CUT_LAUNCH"
    mv "$DEFAULT_REMOTE" "$DEFAULT_REMOTE.away"
    rm "$ROLL_PROJECT/cut-hold"
    check "6h4. put back in a pull: the pull fails" ab_wait_until 10 cut_alert "$CUT_PULL"
    mv "$DEFAULT_REMOTE.away" "$DEFAULT_REMOTE"
    check "6h4. put back in a pull: phase failed" cut_is failed
    check "6h4. put back in a pull: healthy" ab_wait_until 10 rollback_healthy
    cut_builds_again "put back in a pull"
    stop_venue

    # The first launch after an unfinished check. A file that cannot be launched at
    # all is replaced once; one that ends by itself is not.
    # empty-older: the update found no binary to keep, .prev is from an earlier one.
    # empty-blocked: the backup cannot be put back at first.
    for broken in empty empty-both empty-alone empty-older empty-blocked crash; do
        CUT_GRACE=12 cut_reset delayed
        [ "$broken" != empty-older ] || rm "$VENUE_APP"
        old=$(app_pid)
        cut_update "launch $broken"
        check "6h4. launch $broken: the new binary starts" ab_wait_until 15 first_pid_changed "$old"
        cut_kill tree
        rm -f "$VENUE_APP"
        case $broken in
            crash) cp "$CUT_SOURCE/bad-app" "$VENUE_APP" ;;
            *) : > "$VENUE_APP"; chmod +x "$VENUE_APP" ;;
        esac
        [ "$broken" != empty-both ] || : > "$VENUE_APP.prev"
        [ "$broken" != empty-alone ] || rm "$VENUE_APP.prev"
        [ "$broken" != empty-blocked ] || mkdir -p "$VENUE_APP.rollback/in-the-way"
        if [ "$broken" = empty ]; then
            cut_start
            check "6h4. launch $broken: said" ab_wait_until 10 cut_alert "$CUT_LAUNCH"
            check "6h4. launch $broken: the previous binary is back" cut_sum "$VENUE_APP" "$ROLL_OLD_SUM"
            check "6h4. launch $broken: healthy" ab_wait_until 10 rollback_healthy
            check "6h4. launch $broken: phase failed" cut_is failed
            stop_venue
            check "6h4. launch $broken: never down" first_events_exact 'update verified:' 0 0 0
            continue
        fi
        (
            cd "$ROLL_PROJECT" || exit 1
            exec "$BIN" start -p "$VENUE_APP" --log-dir "$VLOG" --watchdog-timeout 3 --grace 4 --port "$MCP_PORT" \
                --server "$URL" --token "$TOKEN" --no-screenshots
        ) >> "$T/start.log" 2>&1 &
        START_PID=$!; ab_track_pid "$START_PID"; echo "$START_PID" > "$T/start.pid"
        if [ "$broken" = crash ]; then
            cut_looping() { [ "$(first_log_count 'app exited (code 1)')" -ge 2 ]; }
            check "6h4. launch $broken: the app is started again and again" ab_wait_until 20 cut_looping
            check "6h4. launch $broken: nothing is put back" cut_sum "$VENUE_APP" "$(rollback_sum "$CUT_SOURCE/bad-app")"
            r=$(cmd '{"action":"rollback"}')
            check "6h4. launch $broken: Roll back works" jq -e '.ok == true' <<<"$r"
            check "6h4. launch $broken: healthy" ab_wait_until 15 rollback_healthy
            stop_venue
            continue
        fi
        ab_wait_or_fail "$START_PID" 30; wait "$START_PID"; status=$?; START_PID=
        check "6h4. launch $broken: start gives up with status 1" [ "$status" = 1 ]
        check "6h4. launch $broken: down is said" ab_wait_until 10 rollback_event down 'app failed to' 1
        times=0; [ "$broken" != empty-both ] || times=1
        check "6h4. launch $broken: the backup is put back $times times" jq -e --arg text "$CUT_LAUNCH" --argjson n "$times" \
            '[.alerts[] | select(.text == $text)] | length == $n' <<<"$(rollback_events)"
        case $broken in empty-older|empty-blocked) ;; *) continue ;; esac
        kept=true; [ "$broken" != empty-older ] || kept=false
        check "6h4. launch $broken: the record stays, with its backup $kept" \
            jq -e --argjson kept "$kept" '.phase == "checking" and .backup == $kept' "$CUT_MARKER"
        check "6h4. launch $broken: the new binary stays" test ! -s "$VENUE_APP"
        if [ "$broken" = empty-older ]; then
            check "6h4. launch $broken: the older backup stays" \
                cut_sum "$VENUE_APP.prev" "$(rollback_sum "$CUT_SOURCE/bad-app")"
            continue
        fi
        rm -rf "$VENUE_APP.rollback"
        cut_start
        check "6h4. launch $broken: put back at the next start" ab_wait_until 10 cut_alert "$CUT_LAUNCH"
        check "6h4. launch $broken: the previous binary is back" cut_sum "$VENUE_APP" "$ROLL_OLD_SUM"
        check "6h4. launch $broken: phase failed" cut_is failed
        stop_venue
    done

    # An update that ran without a new backup: .prev is from before the update before it.
    for mode in untouched half; do
        echo > "$T/start.log"
        CUT_GRACE=30 ANCHORBOLT_TEST_UPDATE_WAIT_SEC=3 cut_reset none
        old=$(app_pid)
        cut_update "older backup, $mode"
        check "6h4. older backup, $mode: the first update runs" ab_wait_until 15 first_pid_changed "$old"
        check "6h4. older backup, $mode: its check is open" cut_is checking
        cp "$CUT_SOURCE/good-app" "$ROLL_PROJECT/next-app"; printf 'x' >> "$ROLL_PROJECT/next-app"
        default_advance "cut $CUT_ROUND again"
        echo "$mode" > "$ROLL_PROJECT/cut-mode"
        touch "$ROLL_PROJECT/cut-hold"
        cut_update "older backup, $mode, second"
        check "6h4. older backup, $mode: the second build waits" ab_wait_until 20 cut_held
        cut_kill tree
        echo immediate > "$ROLL_PROJECT/health-mode"
        cut_start
        if [ "$mode" = untouched ]; then
            check "6h4. older backup, $mode: the binary before the build stays" cut_sum "$VENUE_APP" "$ROLL_NEW_SUM"
            check "6h4. older backup, $mode: said" ab_wait_until 10 cut_alert "$CUT_KEPT"
        else
            check "6h4. older backup, $mode: the backup is put back" cut_sum "$VENUE_APP" "$ROLL_OLD_SUM"
            check "6h4. older backup, $mode: said" ab_wait_until 10 cut_alert "$CUT_BACK"
        fi
        check "6h4. older backup, $mode: healthy" ab_wait_until 10 rollback_healthy
        stop_venue
    done

    # An error in the update itself, after the build.
    ANCHORBOLT_TEST_UPDATE_THROW=3 cut_reset immediate
    old=$(app_pid)
    cut_update "error"
    check "6h4. error: said" ab_wait_until 15 cut_alert \
        'update failed: an error in the update itself; the previous binary was put back and the app is started again. The reason is in the log'
    check "6h4. error: the app is back" wait_app "$old"
    check "6h4. error: the previous binary is in place" cut_sum "$VENUE_APP" "$ROLL_OLD_SUM"
    check "6h4. error: phase failed" cut_is failed
    stop_venue

    # The time limit: a step that never ends, several steps, a pull; 0 = none.
    cut_reset immediate --update-timeout 6
    echo half > "$ROLL_PROJECT/cut-mode"
    touch "$ROLL_PROJECT/cut-hold"
    old=$(app_pid); began=$SECONDS
    cut_update "limit"
    check "6h4. limit: said" ab_wait_until 20 cut_alert \
        'update stopped after 6 s; the previous binary was put back and the app is started again. The output is in the log'
    check "6h4. limit: the app is back" wait_app "$old"
    check "6h4. limit: within 20 s" [ $((SECONDS - began)) -le 20 ]
    check "6h4. limit: the step is gone" ab_wait_pid "$(cat "$ROLL_PROJECT/step.pid")" 3
    check "6h4. limit: the previous binary is in place" cut_sum "$VENUE_APP" "$ROLL_OLD_SUM"
    check "6h4. limit: healthy" ab_wait_until 10 rollback_healthy
    rm -f "$ROLL_PROJECT/cut-hold"
    cut_builds_again "limit"
    default_advance "cut $CUT_ROUND limit"
    touch "$ROLL_PROJECT/pull-hold" "$ROLL_PROJECT/cut-hold"
    mark_events; old=$(app_pid)
    cut_update "limit in the pull"
    check "6h4. limit in the pull: said" ab_wait_until 20 cut_alert \
        'update stopped after 6 s; the app keeps running. The output is in the log'
    check "6h4. limit in the pull: same pid" [ "$(app_pid)" = "$old" ]
    check "6h4. limit in the pull: no marker is left" ab_wait_until 3 cut_is none
    stop_venue
    rm -f "$ROLL_PROJECT/cut-hold"
    jq '.update = ["sleep 3; echo 1 >> cut-steps", "sleep 3; echo 2 >> cut-steps", "sleep 3; echo 3 >> cut-steps", "sleep 3; echo 4 >> cut-steps"]' \
        "$ROLL_PROJECT/anchorbolt.json" > "$ROLL_PROJECT/cut-config"
    cp "$ROLL_PROJECT/cut-config" "$T/cut-config"
    cp "$ROLL_PROJECT/anchorbolt.json" "$T/cut-default-config"
    for limit in 7 0; do
        cp "$T/cut-config" "$ROLL_PROJECT/anchorbolt.json"
        cut_reset immediate --update-timeout "$limit"
        old=$(app_pid)
        cut_update "limit $limit, four steps"
        if [ "$limit" = 0 ]; then
            check "6h4. no limit, four steps: verified" ab_wait_until 30 rollback_event update 'update verified:' 1
            check "6h4. no limit, four steps: all ran" [ "$(tr -d '\n' < "$ROLL_PROJECT/cut-steps")" = 1234 ]
        else
            check "6h4. limit $limit, four steps: said" ab_wait_until 20 cut_alert 'update stopped after 7 s; '
            check "6h4. limit $limit, four steps: counted together" [ "$(tr -d '\n' < "$ROLL_PROJECT/cut-steps")" = 12 ]
            check "6h4. limit $limit, four steps: the app is back" wait_app "$old"
            check "6h4. limit $limit, four steps: the log says that the binary is the same" ab_wait_until 12 \
                eval '[ "$(first_log_count "[update] the binary is still the one from before the update")" = 1 ]'
        fi
        stop_venue
    done

    # A remote restart ends the update: in a step of the build, in a custom step,
    # in the pull before and after the commit arrived, and while the app is stopped.
    CUT_ASKED='remote restart requested - restarting (#'
    CUT_DOWN='restart initiated: the running update is ended and the app is started on the previous binary'
    CUT_UP='restart initiated: the running update is ended, then the app is restarted'
    CUT_ENDED='update ended by a restart request; '
    for when in build custom pull pulled stopping; do
        name="6h4. restart in $when"
        if [ "$when" = custom ]; then
            jq '.update = ["echo 1 >> cut-steps", ". \"$CUT_TOOLS/hold\"", "echo 3 >> cut-steps"]' \
                "$T/cut-default-config" > "$ROLL_PROJECT/anchorbolt.json"
        else cp "$T/cut-default-config" "$ROLL_PROJECT/anchorbolt.json"; fi
        cut_reset immediate
        echo half > "$ROLL_PROJECT/cut-mode"
        answer=$CUT_DOWN phase=failed sum=$ROLL_OLD_SUM
        ended='the previous binary was put back and the app is started again. The output'
        case $when in
            custom) ended='the app is started again on the previous binary' ;;
            pull|pulled)
                touch "$ROLL_PROJECT/$when-hold"
                answer=$CUT_UP ended='the app is restarted'
                [ "$when" = pulled ] || phase=none ;;
            stopping)   # an app that does not end when asked
                stop_venue
                cp "$CUT_SOURCE/good-app" "$VENUE_APP"
                echo stubborn > "$ROLL_PROJECT/health-mode"
                sum=$ROLL_NEW_SUM ended='the app is started again on the previous binary'
                CUT_GRACE=60 cut_start ;;
        esac
        ended=${ended%. The output}
        touch "$ROLL_PROJECT/cut-hold"
        old=$(app_pid)
        cut_update "restart in $when"
        if [ "$when" = stopping ]; then
            cut_stopping() { [ "$(first_log_count 'stopping the app for an update')" -ge 1 ]; }
            check "$name: the app is being stopped" ab_wait_until 10 cut_stopping
            check "$name: and still runs" kill -0 "$old"
            echo immediate > "$ROLL_PROJECT/health-mode"
        else
            check "$name: the step waits" ab_wait_until 15 cut_held
            step=$(cat "$ROLL_PROJECT/step.pid")
        fi
        r=$(cmd '{"action":"restart"}')
        check "$name: the answer says it" jq -e --arg text "$answer" '.ok == true and .result.message == $text' <<<"$r"
        r=$(cmd '{"action":"restart"}')
        check "$name: a second one is refused" jq -e '.ok == false and (.error | startswith("restart refused: "))' <<<"$r"
        check "$name: the event says it" ab_wait_until 15 rollback_event update "$CUT_ENDED$ended" 1
        [ "$when" = stopping ] || check "$name: the step is gone" ab_wait_pid "$step" 5
        check "$name: the app is started" ab_wait_until 15 first_pid_changed "$old"
        check "$name: as a restart that was asked for" ab_wait_until 5 rollback_event restart "$CUT_ASKED" 1
        check "$name: healthy" ab_wait_until 15 rollback_healthy
        check "$name: the same binary" cut_sum "$VENUE_APP" "$sum"
        check "$name: phase $phase" cut_is "$phase"
        check "$name: no copy is left" test ! -e "$VENUE_APP.prev.new"
        check "$name: one restart, no alert" jq -e '([.alerts[] | select(.event == "restart")] | length) == 1 and
            ([.alerts[] | select(.event == "alert" or .event == "down")] | length) == 0' <<<"$(rollback_events)"
        case $when in
            custom) check "$name: no step after it" [ "$(tr -d '\n' < "$ROLL_PROJECT/cut-steps")" = 1 ] ;;
            stopping) check "$name: no build ran" test ! -e "$ROLL_PROJECT/trusscli-ran" ;;
        esac
        rm -f "$ROLL_PROJECT/cut-hold"
        stop_venue
        cp "$T/cut-default-config" "$ROLL_PROJECT/anchorbolt.json"
        cut_start
        check "$name: nothing to say at the next start" cut_no_alert
        cut_builds_again "restart in $when"
        stop_venue
    done

    # A record that cannot be read is set aside, one of another binary is ignored.
    for kind in broken future other; do
        cut_reset immediate
        stop_venue
        # Nothing new for the next Update.
        default_git -C "$ROLL_PROJECT" pull --ff-only >> "$T/default-git.log" 2>&1
        case $kind in
            broken) echo '{' > "$CUT_MARKER" ;;
            future) jq -n --arg b "$VENUE_APP" '{format:1,binary:$b,phase:"resting",backup:true}' > "$CUT_MARKER" ;;
            other) jq -n '{format:1,binary:"/elsewhere/app",phase:"building",backup:true}' > "$CUT_MARKER" ;;
        esac
        mark_events
        cut_start
        check "6h4. $kind record: the binary is left as it is" cut_sum "$VENUE_APP" "$ROLL_OLD_SUM"
        if [ "$kind" = other ]; then
            check "6h4. $kind record: no alert" cut_no_alert
        else
            check "6h4. $kind record: said" ab_wait_until 10 cut_alert 'the record of the last update could not be read; the binary was left as it is'
            check "6h4. $kind record: kept aside" sh -c 'ls "$1"/update.unreadable-*.json >/dev/null' sh "$(dirname "$CUT_MARKER")"
            rm -f "$(dirname "$CUT_MARKER")"/update.unreadable-*.json
            check "6h4. $kind record: phase failed" cut_is failed
            cut_builds_again "$kind record"
        fi
        stop_venue
    done
    unset CUT_TOOLS
    ROLL_PROJECT=$CUT_SOURCE
fi

log "6i. tokens reach only the app, including during failed updates"
ENV_PROJECT=$T/environment-project
mkdir -p "$ENV_PROJECT/bin"
cp "$T/app/mcpapp" "$ENV_PROJECT/bin/mcpapp"
cat > "$ENV_PROJECT/check-environment" <<'ENVSTEP'
#!/bin/sh
if [ "${ANCHORBOLT_TOKEN+x}" = x ]; then printf 'ANCHORBOLT_TOKEN=%s\n' "$ANCHORBOLT_TOKEN"; fi
if [ "${TRUSSC_MCP_TOKEN+x}" = x ]; then printf 'TRUSSC_MCP_TOKEN=%s\n' "$TRUSSC_MCP_TOKEN"; fi
printf 'environment-step-%s\n' "$1"
exit 1
ENVSTEP
chmod +x "$ENV_PROJECT/check-environment"
cat > "$T/reboot-environment-hook" <<EOF
#!/bin/sh
env > "$T/reboot-environment"
exec "$T/reboot-ok"
EOF
chmod +x "$T/reboot-environment-hook"
use_app smoke-env
VENUE_APP=$ENV_PROJECT/bin/mcpapp
VENUE_START_DIR=$ENV_PROJECT
export APP_ENV_REPORT=$T/app-environment.json APP_AUTH_REPORT=$T/app-authentication

# Read every server data file (including binary files), never print its contents.
environment_stored_marker() {
    python3 -I - "$DATA" "$ENV_MARKER" <<'PYMARKER'
import pathlib, sys
needle = ("[update] " + sys.argv[2]).encode()
sys.exit(0 if any(needle in p.read_bytes() for p in pathlib.Path(sys.argv[1]).rglob("*") if p.is_file()) else 1)
PYMARKER
}
environment_logs_clean() {
    python3 -I - "$VLOG" "$T/start.log" "$DATA" "$FLOG" <<'PYCLEAN'
import pathlib, sys
needles = (b"smoke-environment-dummy-A", b"smoke-environment-dummy-B")
# The disk round precedes the memory round, so the folder must exist in both.
assert list(pathlib.Path(sys.argv[4]).glob("anchorbolt-*.log")), "missing supervisor logs"
assert all(pathlib.Path(p).exists() for p in sys.argv[1:]), "missing log/data input"
for root in map(pathlib.Path, sys.argv[1:4]):
    files = [root] if root.is_file() else (p for p in root.rglob("*") if p.is_file())
    for p in files:
        data = p.read_bytes()
        if any(needle in data for needle in needles):
            sys.exit("unexpected dummy token in " + str(p))
PYCLEAN
}
environment_app_ok() {
    jq -e '.anchorbolt_absent == "yes" and .mcp_matches == "yes"' "$APP_ENV_REPORT" >/dev/null
}
environment_auth_ok() {
    [ -s "$APP_AUTH_REPORT" ] && ! grep -qv '^yes$' "$APP_AUTH_REPORT"
}
environment_proc_clean() {
    # Readable, and really the environment of start, before looking for the values.
    grep -aq "ANCHORBOLT_REBOOT_CMD=" "/proc/$START_PID/environ" &&
        ! grep -aqE "smoke-environment-dummy-(A|B)" "/proc/$START_PID/environ"
}
environment_reboot_clean() {
    [ -s "$T/reboot-environment" ] &&
        ! grep -qE '^(ANCHORBOLT_TOKEN|TRUSSC_MCP_TOKEN)=' "$T/reboot-environment"
}
environment_update_finished() {
    # Wait for the failed step to finish before asking for a reboot.
    curl -sf --max-time 2 "$URL/api/log/$APP_ID?after=$ENV_LOG_AFTER" |
        jq -e '[.lines[] | select(.text | contains("update FAILED (exit 1)"))] | length > 0' >/dev/null
}
for env_mode in disk no-disk; do
    ENV_MARKER=environment-step-$env_mode
    jq -n --arg step "./check-environment $env_mode" '{update:[$step]}' > "$ENV_PROJECT/anchorbolt.json"
    rm -f "$APP_ENV_REPORT" "$APP_AUTH_REPORT" "$T/reboot-environment"
    ENV_LOG_AFTER=$(curl -sf --max-time 2 "$URL/api/log/$APP_ID" | jq -er '.next')
    ENV_NO_DISK=0
    [ "$env_mode" != no-disk ] || ENV_NO_DISK=1
    ANCHORBOLT_TOKEN=smoke-environment-dummy-A TRUSSC_MCP_TOKEN=smoke-environment-dummy-B \
        VENUE_NO_DISK=$ENV_NO_DISK start_venue "$T/reboot-environment-hook"
    check "6i. $env_mode: --token wins and venue connects" app_state >/dev/null
    check "6i. $env_mode: only the app's MCP token is present" environment_app_ok
    check "6i. $env_mode: start authenticates to the app" environment_auth_ok
    if [ "$(ab_os)" = linux ]; then
        check "6i. $env_mode: /proc shows neither dummy for start" environment_proc_clean
    fi
    r=$(cmd '{"action":"update"}')
    check "6i. $env_mode: update accepted" jq -e '.ok == true' <<<"$r"
    check "6i. $env_mode: failed step finishes" ab_wait_until 30 environment_update_finished
    if [ "$env_mode" = disk ]; then
        check "6i. disk: marker in venue log" sh -c 'cat "$1"/anchorbolt-*.log | grep -Fq "[update] $2"' sh "$FLOG" "$ENV_MARKER"
    else
        check "6i. no-disk: marker in venue stdout" grep -Fq "[update] $ENV_MARKER" "$T/start.log"
    fi
    check "6i. $env_mode: marker stored by server" ab_wait_until 30 environment_stored_marker
    r=$(cmd '{"action":"reboot"}')
    check "6i. $env_mode: reboot accepted" jq -e '.ok == true' <<<"$r"
    check "6i. $env_mode: reboot environment has neither token name" environment_reboot_clean
    stop_venue
    check "6i. $env_mode: every app request carried its token" environment_auth_ok
    check "6i. $env_mode: neither dummy in venue/start logs or server data" environment_logs_clean
done

# A fresh executable path has no saved identity to mask a lost environment token.
mkdir -p "$ENV_PROJECT/env-only"
cp "$T/app/mcpapp" "$ENV_PROJECT/env-only/mcpapp"
use_app smoke-env-only
VENUE_APP=$ENV_PROJECT/env-only/mcpapp
rm -f "$APP_ENV_REPORT" "$APP_AUTH_REPORT"
ANCHORBOLT_TOKEN=$TOKEN TRUSSC_MCP_TOKEN=smoke-environment-dummy-B \
    VENUE_TOKEN_ENV=1 start_venue "$T/reboot-ok"
check "6i. real ANCHORBOLT_TOKEN connects without --token or a saved identity" app_state >/dev/null
check "6i. environment-only auth still hides the fleet token from the app" environment_app_ok
stop_venue
check "6i. environment-only start authenticates to the app" environment_auth_ok
check "6i. environment-only start keeps dummy tokens off logs and server data" environment_logs_clean
unset APP_ENV_REPORT APP_AUTH_REPORT

log "6j. an empty ANCHORBOLT_TOKEN counts as not set"
EMPTY_DIR=$ENV_PROJECT/empty-token
mkdir -p "$EMPTY_DIR"
cp "$T/app/mcpapp" "$EMPTY_DIR/mcpapp"
use_app smoke-empty
VENUE_APP=$EMPTY_DIR/mcpapp
VENUE_START_DIR=$EMPTY_DIR
printf '%s\n' '{}' > "$EMPTY_DIR/anchorbolt.json"
token_venue_live() {  # the server has health from the app of this start
    app_state | jq -e --argjson pid "$(app_pid)" '.live == true and .health.app.pid == $pid' >/dev/null
}
# Without any token both ways of not giving one end the same way.
empty_token_start() {  # $1 = output file; the environment is the caller's
    (cd "$EMPTY_DIR" && "$BIN" start -p "$VENUE_APP" --port "$MCP_PORT" --server "$URL" --log-dir "$VLOG") \
        > "$1" 2>&1 < /dev/null
    echo "exit $?" >> "$1"
}
(unset ANCHORBOLT_TOKEN; empty_token_start "$T/token-unset.out")
(export ANCHORBOLT_TOKEN=; empty_token_start "$T/token-empty.out")
check "6j. nothing else: ends with status 1 and says that a token is needed" \
    eval 'grep -Fq "needs a token" "$T/token-empty.out" && grep -Fxq "exit 1" "$T/token-empty.out"'
# The lines of the logger begin with a time.
check "6j. nothing else: the same output as without the variable" \
    eval '[ "$(grep -v "^\[" "$T/token-unset.out")" = "$(grep -v "^\[" "$T/token-empty.out")" ]'
printf '%s\n' "$TOKEN" > "$EMPTY_DIR/smoke.token"
chmod 600 "$EMPTY_DIR/smoke.token"
printf '%s\n' '{"tokenFile":"smoke.token"}' > "$EMPTY_DIR/anchorbolt.json"
ANCHORBOLT_TOKEN= VENUE_TOKEN_ENV=1 start_venue "$T/reboot-ok"
check "6j. tokenFile: its token is used" token_venue_live
stop_venue
rm -f "$EMPTY_DIR/smoke.token"
printf '%s\n' '{}' > "$EMPTY_DIR/anchorbolt.json"
ANCHORBOLT_TOKEN= VENUE_TOKEN_ENV=1 start_venue "$T/reboot-ok"
check "6j. saved identity: its token is used" token_venue_live
stop_venue

log "7. a reboot command that hangs or is not permitted"
use_app smoke "$SMOKE_TOKEN"
VENUE_APP=$T/app/mcpapp
VENUE_START_DIR=$T/app
ENTRY_CONFIG=$T/app/anchorbolt.json
printf '%s\n' '{"noScreenshots":true,"update":["true"]}' > "$ENTRY_CONFIG"
if ! command -v timeout >/dev/null; then
    result SKIP "7a. reboot command limit (needs timeout)"
else
    ANCHORBOLT_TEST_REBOOT_LIMIT_SEC=2 start_venue 'sleep 60'
    old=$(app_pid)
    before=$SECONDS
    r=$(cmd '{"action":"reboot"}')
    check "7a. hanging command reports limit" jq -e '.ok == false and (.error | contains("the reboot command did not finish within 2 s"))' <<<"$r"
    check "7a. app returns after command limit" wait_app "$old"
    check "7a. recovery bounded" [ "$((SECONDS - before))" -lt 20 ]
    r=$(cmd '{"action":"update"}')
    check "7a. timed-out reboot allows update" jq -e '.ok == true' <<<"$r"
    stop_venue
fi

start_venue "$T/reboot-fail"
old=$(app_pid)
r=$(cmd '{"action":"reboot"}')
check "7b. Access denied uses the platform's failure text" jq -e --arg text "$reboot_failure_expected" '.ok == false and .error == $text' <<<"$r"
check "7b. app returns after permission failure" wait_app "$old"
stop_venue
# An event sent again could pass for a new one in the checks above.
check "no venue sent its records again since 6h" [ "$(resend_count)" = "$RESENDS_BEFORE" ]
stop_serve


echo
echo "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
[ $FAILS -eq 0 ]
