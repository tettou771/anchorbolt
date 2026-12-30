#!/usr/bin/env bash
# Scheduled hours smoke test (Linux/macOS): a fleet server (`anchorbolt-server
# serve`) and a venue (`anchorbolt start`) with a tiny fake app, a local
# webhook catcher as the notify sink. Checks:
#   a. POST /api/app/scheduled-hours: viewer refused (403), operator out of
#      scope (404), unknown app (404), session required (401), malformed
#      bodies (400 with the reason), save and clear as events naming who,
#      no event when nothing changed
#   b. /api/apps for unset / in / out: hours, hoursUntil, nextFrom,
#      scheduledHours (normalised, all seven days, to 00:00 stored as
#      24:00); a range across midnight (yesterday's, still running) is
#      saved, read back and "in"; list_apps carries hours
#   c. notifications:
#      c0 serve down longer than --offline-after while the venue keeps
#         running -> nothing at all once serve is back, and /api/apps never
#         shows the app offline
#      c0b the venue gone while serve is down, never back -> shown offline
#         only after the grace, on the pass that sends the notification;
#         ageSec gives the real silence meanwhile
#      c1 in hours, offline after a clean stop -> announced; online after it;
#         offlineSince / offlineCause "stop" while offline
#      c2 unset, after a clean stop -> quiet (today's rule), also when serve
#         restarts and the venue comes back; hours set to "in" while that
#         offline lasts -> announced then
#      c3 unset, no stop -> announced with the old text
#      c4 out of hours, no stop -> quiet (offlineCause "noStop"); hours
#         cleared meanwhile -> announced with the unset text
#      c5 out of hours, offline and back while out -> nothing at all
#      c6 serve restarted meanwhile, then the hours begin (a minute boundary,
#         real clock) -> "offline at the start of scheduled hours"
#      c7 serve down while the hours begin -> announced after the restart
#      c8 in hours, no stop -> announced; serve restarted -> not announced
#         again; online after it (the flag is kept in the registry)
#      c9 registry lost while serve was down and the venue gone: the app is
#         rebuilt from its thumbnail; unset -> no offline, no online
#      c10 rebuilt from a thumbnail of the current second, then restarted
#          with its registry entry: no page, no online
# "In" and "out" are built around the real clock, in an Etc/GMT zone where
# it is about noon (far from a day change).
#
#   scripts/dev/scheduled-hours-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports (SMOKE_PORT, SMOKE_MCP_PORT, SMOKE_HOOK_PORT=<n> pick them). Needs
# python3, curl, jq. Takes about nine minutes.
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
export LC_ALL=C

# Capability detection must not save hours or create an event.
HOURS_SELFTEST=$("$SBIN" hours-selftest) || {
    echo "FAIL hours-selftest: $HOURS_SELFTEST" >&2
    exit 1
}
TZ_AVAILABLE=1
if grep -qE '^SKIP [0-9]+ time-zone checks: this build has no time-zone database$' <<< "$HOURS_SELFTEST"; then
    if [ "$(ab_os)" = linux ]; then
        echo "FAIL scheduled hours: Linux build has no time-zone database" >&2
        exit 1
    fi
    TZ_AVAILABLE=0
fi

source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT MCP_PORT HOOK_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-hours.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
# start looks for remote desktop tools under this (empty) root (a test hook),
# so a remote desktop tool installed on this machine is never run.
export ANCHORBOLT_TEST_RD_ROOT=$T/no-rdesk
mkdir -p "$ANCHORBOLT_TEST_RD_ROOT" "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME" "$T/app"
DATA=$T/data
VLOG=$T/venue-logs
URL=http://127.0.0.1:$PORT
OFFLINE_AFTER=5                       # serve --offline-after

SERVE_PID=
START_PID=
HOOK_PID=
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
check() {  # $1 = text, rest = command
    local what=$1; shift
    if "$@"; then result PASS "$what"; else result FAIL "$what"; fi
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

# The app: answers tc_get_health and tc_get_screenshot (a tiny fake JPEG,
# so serve keeps thumbnails: c9 rebuilds the app from them).
cat > "$T/app/smokeapp" <<'EOF'
#!/usr/bin/env -S python3 -I
import base64, http.server, json, os, time
port = int(os.environ["TRUSSC_MCP_PORT"])
open(os.environ["APP_PIDFILE"], "w").write(str(os.getpid()))
import subprocess
with open(os.environ["AB_CHILDREN"], "a") as f:
    f.write("%d %s\n" % (os.getpid(), subprocess.check_output(["ps", "-o", "lstart=", "-p", str(os.getpid())], env=dict(os.environ, LC_ALL="C")).decode().strip()))
t0 = time.time()
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        m, p = req.get("method"), req.get("params", {})
        if m == "tools/list":
            res = {"tools": [{"name": "tc_get_health"}, {"name": "tc_get_screenshot"}]}
        elif p.get("name") == "tc_get_screenshot":
            jpg = b"\xff\xd8" + ("shot %f" % time.time()).encode() + b"\xff\xd9"
            res = {"content": [{"type": "image", "mimeType": "image/jpeg",
                                "data": base64.b64encode(jpg).decode()},
                               {"type": "text", "text": json.dumps({"width": 64, "height": 48})}]}
        elif p.get("name") == "tc_get_health":
            res = {"content": [{"type": "text", "text": json.dumps(
                {"pid": os.getpid(), "fps": 60, "width": 640, "height": 480,
                 "uptimeSec": time.time() - t0})}]}
        else:
            res = {"content": [{"type": "text", "text": "{}"}]}
        body = json.dumps({"jsonrpc": "2.0", "id": req.get("id"), "result": res}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
http.server.HTTPServer(("127.0.0.1", port), H).serve_forever()
EOF
chmod +x "$T/app/smokeapp"
export APP_PIDFILE=$T/app.pid

# Notification catcher: every webhook body, one per line.
cat > "$T/hook.py" <<'EOF'
import http.server, sys
out = sys.argv[2]
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        b = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        with open(out, "ab") as f:
            f.write(b.replace(b"\n", b" ") + b"\n")
        self.send_response(200); self.end_headers()
server = http.server.HTTPServer(("127.0.0.1", int(sys.argv[1])), H)
print("ready", flush=True)
server.serve_forever()
EOF
touch "$T/notify.jsonl"
python3 -I "$T/hook.py" "$HOOK_PORT" "$T/notify.jsonl" > "$T/hook.log" 2>&1 &
HOOK_PID=$!; ab_track_pid "$HOOK_PID"
DEADLINE=$((SECONDS + 30))
while [ "$SECONDS" -lt "$DEADLINE" ]; do
    kill -0 "$HOOK_PID" 2>/dev/null || break
    grep -qx ready "$T/hook.log" && break
    sleep 0.1
done
grep -qx ready "$T/hook.log" || { result FAIL "precondition: notification catcher did not start within 30 s; see $T/hook.log"; exit 1; }

start_serve() {
    "$SBIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 --remote-desktop-links off \
        --offline-after "$OFFLINE_AFTER" >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!; ab_track_pid "$SERVE_PID"
    local deadline=$((SECONDS + 30))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$SERVE_PID" 2>/dev/null || break
        curl -s --max-time 2 -o /dev/null "$URL/" && return 0
        sleep 0.2
    done
    echo "serve did not come up; see $T/serve.log" >&2
    exit 1
}
stop_serve() { kill -TERM "$SERVE_PID" 2>/dev/null; ab_wait_or_fail "$SERVE_PID" 20; wait "$SERVE_PID" 2>/dev/null; SERVE_PID=; }
# Restart serve and wait for the watcher's first pass (its log line: /api/apps
# shows the restored state before it already). The app is offline whenever
# this is called, so /api/apps shows it offline from the start.
FIRST_PASS_RE='offline watcher: first pass done'
restart_serve() {
    local n; n=$(grep -c "$FIRST_PASS_RE" "$T/serve.log")
    stop_serve
    start_serve
    login "$JAR_OP" "$OP"; login "$JAR_VW" "$VW"
    local deadline=$((SECONDS + 30))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$SERVE_PID" 2>/dev/null || break
        [ "$(grep -c "$FIRST_PASS_RE" "$T/serve.log")" -gt "$n" ] && break
        sleep 0.5
    done
    [ "$(grep -c "$FIRST_PASS_RE" "$T/serve.log")" -gt "$n" ] || {
        result FAIL "precondition: restart_serve first watcher pass missing within 30 s; see $T/serve.log"; exit 1;
    }
    wait_app '.offline' "restart_serve app offline"
}

start_venue() {
    QUIET_ON_BEFORE=$(grep -c "$QUIET_ON_RE" "$T/serve.log")
    "$BIN" start -p "$T/app/smokeapp" --server "$URL" --token "$TOKEN" \
        --watchdog-timeout 3 --thumb-interval 2 --port "$MCP_PORT" --log-dir "$VLOG" >> "$T/start.log" 2>&1 &
    START_PID=$!; ab_track_pid "$START_PID"
}
stop_venue_clean() {   # SIGTERM: the venue sends its 'stop' event first
    kill -TERM "$START_PID" 2>/dev/null
    ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null
    START_PID=
    local a; a=$(app_pid); [ -n "$a" ] && ab_kill_pid KILL "$a" 2>/dev/null
    rm -f "$T/app.pid"
}
kill_venue_hard() {    # no stop event: a power cut as far as serve can tell
    kill -9 "$START_PID" 2>/dev/null
    ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null
    START_PID=
    local a; a=$(app_pid); [ -n "$a" ] && ab_kill_pid KILL "$a" 2>/dev/null
    rm -f "$T/app.pid"
}

login() {  # $1 = jar, $2 = operator token
    curl -s -o /dev/null -c "$1" -X POST -H 'Content-Type: application/json' \
        -d "{\"token\":\"$2\"}" "$URL/api/login"
}
post_hours() {  # $1 = jar, $2 = JSON body; prints the HTTP status, body in $T/post.out
    curl -s -o "$T/post.out" -w '%{http_code}' -b "$1" -X POST -H 'Content-Type: application/json' \
        -d "$2" "$URL/api/app/scheduled-hours"
}
set_hours() {  # $1 = scheduledHours JSON (or null), as operator opa
    local c; c=$(post_hours "$JAR_OP" "$(jq -nc --argjson h "$1" '{app:"smoke",scheduledHours:$h}')")
    [ "$c" = 200 ] || { log "set_hours: HTTP $c $(cat "$T/post.out")"; return 1; }
}
app_json() { curl -s --max-time 2 -b "$JAR_VW" "$URL/api/apps" | jq -c '.[] | select(.id=="smoke")'; }
wait_app() {  # $1 = jq condition, $2 = step; up to 60 s
    local deadline=$((SECONDS + 60))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$SERVE_PID" 2>/dev/null || break
        if [ -n "$START_PID" ]; then kill -0 "$START_PID" 2>/dev/null || break; fi
        [ "$(app_json | jq -r "$1" 2>/dev/null)" = true ] && return 0
        sleep 0.5
    done
    result FAIL "precondition: ${2:-app state} ($1) not reached within 60 s; see $T/serve.log and $T/start.log"
    exit 1
}
notified() { grep -cE "$1" "$T/notify.jsonl"; }
wait_notified() {  # $1 = regex, $2 = seconds
    local deadline=$((SECONDS + $2))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$SERVE_PID" 2>/dev/null || break
        [ "$(notified "$1")" -gt 0 ] && return 0
        sleep 0.5
    done
    result FAIL "precondition: notification $1 missing within $2 s; see $T/serve.log and $T/notify.jsonl"
    exit 1
}
QUIET_ON_RE='smoke online again after an offline that was not announced; not notifying'
quiet_returned() { [ "$(grep -c "$QUIET_ON_RE" "$T/serve.log")" -gt "$QUIET_ON_BEFORE" ]; }
wait_quiet_return() {
    ab_wait_until 30 quiet_returned || { result FAIL "precondition: watcher did not log online again within 30 s; see $T/serve.log"; exit 1; }
}
OFF_RE='"event":"offline"'
ON_RE='"event":"online"'

# A zone where it is about noon now: Etc/GMT-N is UTC+N.
H=$(date -u +%H); H=$((10#$H)); OFF=$((12 - H)); [ $OFF -gt 12 ] && OFF=$((OFF - 24))
if [ $OFF = 0 ]; then ZONE=Etc/GMT; elif [ $OFF -gt 0 ]; then ZONE=Etc/GMT-$OFF; else ZONE=Etc/GMT+$((-OFF)); fi
TODAY=$(TZ=$ZONE date +%a | tr 'A-Z' 'a-z')
TOMORROW=$(TZ=$ZONE ab_date weekday tomorrow | tr 'A-Z' 'a-z')
YESTERDAY=$(TZ=$ZONE ab_date weekday yesterday | tr 'A-Z' 'a-z')
TOMORROW0=$(TZ=$ZONE ab_date local-epoch tomorrow 00:00)
IN=$(jq -nc --arg z "$ZONE" --arg d "$TODAY" '{tz:$z, week:{($d):{from:"00:00",to:"24:00"}}}')
OUT=$(jq -nc --arg z "$ZONE" --arg d "$TOMORROW" '{tz:$z, week:{($d):{from:"00:00",to:"24:00"}}}')

# ---------------------------------------------------------------------------
log "temp dir $T, serve port $PORT, zone $ZONE (today $TODAY, local $(TZ=$ZONE date +%H:%M))"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
"$SBIN" token agent new other --data "$DATA" > /dev/null
"$SBIN" token operator new keeper --role admin --data "$DATA" > /dev/null
OP=$("$SBIN" token operator new opa --role operator --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1)
VW=$("$SBIN" token operator new vw --role viewer --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1)
SC=$("$SBIN" token operator new narrow --role operator --scope app:other --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1)
[ -n "$TOKEN" ] && [ -n "$OP" ] && [ -n "$VW" ] && [ -n "$SC" ] || { echo "token minting failed" >&2; exit 1; }
echo '[{"url": "http://127.0.0.1:'$HOOK_PORT'/hook"}]' > "$DATA/config/notify.json"
JAR_OP=$T/jar-op JAR_VW=$T/jar-vw JAR_SC=$T/jar-sc
start_serve
login "$JAR_OP" "$OP"; login "$JAR_VW" "$VW"; login "$JAR_SC" "$SC"
start_venue
wait_app '.reported and (.offline | not)' "setup venue reporting"

log "a. saving: roles, scope, validation, events"
BODY_IN=$(jq -nc --argjson h "$IN" '{app:"smoke",scheduledHours:$h}')
check "a. viewer -> 403" [ "$(post_hours "$JAR_VW" "$BODY_IN")" = 403 ]
check "a. operator out of scope -> 404" [ "$(post_hours "$JAR_SC" "$BODY_IN")" = 404 ]
# The known-app check comes after validation: a build without a time-zone
# database rejects $IN first (400), so it asks with null (clear) instead.
UNKNOWN_HOURS=$IN
[ "$TZ_AVAILABLE" = 1 ] || UNKNOWN_HOURS=null
check "a. unknown app -> 404" \
    [ "$(post_hours "$JAR_OP" "$(jq -nc --argjson h "$UNKNOWN_HOURS" '{app:"nosuch",scheduledHours:$h}')")" = 404 ]
check "a. operator token in the cookie by hand (no session) -> 401" \
    [ "$(curl -s -o /dev/null -w '%{http_code}' -H "Cookie: abtoken=$OP" -X POST -H 'Content-Type: application/json' -d "$BODY_IN" "$URL/api/app/scheduled-hours")" = 401 ]
bad() {  # $1 = text, $2 = scheduledHours JSON, $3 = expected reply text ("" = any)
    local c; c=$(post_hours "$JAR_OP" "$(jq -nc --argjson h "$2" '{app:"smoke",scheduledHours:$h}')")
    if [ "$c" = 400 ] && { [ -z "$3" ] || [ "$(cat "$T/post.out")" = "$3" ]; }; then
        result PASS "a. $1 -> 400 ($(cat "$T/post.out"))"
    else
        result FAIL "a. $1 -> $c $(cat "$T/post.out")"
    fi
}
# Authorization has been checked without any successful save. A 400 must
# leave both stored hours and the full event list untouched below.
NO_TZ_REASON='this build cannot use named time zones (no time-zone database; scheduled hours are unavailable)'
if [ "$TZ_AVAILABLE" = 1 ]; then
bad "unknown time zone" '{"tz":"Nowhere/City","week":{}}' "unknown time zone"
else
    bad "valid UTC week without a time-zone database" '{"tz":"UTC","week":{"mon":{"from":"09:00","to":"10:00"}}}' "$NO_TZ_REASON"
    result SKIP "a. unknown named zone: no time-zone database in this build"
fi
bad "from 24:00" '{"tz":"UTC","week":{"mon":{"from":"24:00","to":"02:00"}}}' 'mon from: invalid time "24:00" (a start is 00:00 to 23:59)'
bad "to 25:00" '{"tz":"UTC","week":{"mon":{"from":"09:00","to":"25:00"}}}' 'mon to: invalid time "25:00" (HH:MM, 00:00 to 24:00)'
bad "from 9:05" '{"tz":"UTC","week":{"mon":{"from":"9:05","to":"10:00"}}}' 'mon from: invalid time "9:05" (HH:MM, 00:00 to 23:59)'
bad "unknown key" '{"tz":"UTC","week":{},"closed":[]}' 'unknown key '"'"'closed'"'"' in scheduledHours'
bad "unknown day key" '{"tz":"UTC","week":{"monday":null}}' 'unknown day '"'"'monday'"'"' (use mon tue wed thu fri sat sun)'
bad "unknown key in a day" '{"tz":"UTC","week":{"mon":{"from":"09:00","to":"10:00","x":1}}}' 'unknown key '"'"'x'"'"' in mon'
check "a. no scheduledHours key -> 400" [ "$(post_hours "$JAR_OP" '{"app":"smoke"}')" = 400 ]
events() { curl -s -b "$JAR_OP" "$URL/api/alert/smoke" | jq -c '[.alerts[] | select(.event == "hours") | .text]'; }
check "a. rejected requests saved no scheduledHours" \
    eval '[ "$(app_json | jq -r '\''has("scheduledHours")'\'')" = false ] && { [ ! -e "$DATA/config/apps.json" ] || jq -e '\''.smoke.scheduledHours == null'\'' "$DATA/config/apps.json" >/dev/null; }'
check "a. nothing saved, no event yet" [ "$(events)" = '[]' ]
if [ "$TZ_AVAILABLE" = 1 ]; then
check "a. operator saves -> 200" set_hours "$IN"
set_hours "$IN"     # the same again: no event
check "a. one event naming who (none for an unchanged save)" [ "$(events)" = '["scheduled hours changed by opa"]' ]
check "a. stored normalised in config/apps.json" \
    [ "$(jq -c '.smoke.scheduledHours.week | keys | length' "$DATA/config/apps.json")" = 7 ]
check "a. null clears -> event" eval 'set_hours null && [ "$(events)" = "[\"scheduled hours changed by opa\",\"scheduled hours cleared by opa\"]" ]'

else
    result SKIP "a. save, unchanged save, normalisation and clear events: no time-zone database in this build"
fi

log "b. /api/apps fields"
A=$(app_json)
check "b. unset: hours unset, no scheduledHours / hoursUntil / nextFrom / offline fields" \
    [ "$(jq -c '[.hours, has("scheduledHours"), has("hoursUntil"), has("nextFrom"), has("offlineSince"), has("offlineCause")]' <<<"$A")" = '["unset",false,false,false,false,false]' ]
if [ "$TZ_AVAILABLE" = 1 ]; then
set_hours "$IN"
A=$(app_json)
check "b. in: hours in until tomorrow 00:00, all seven days stored" \
    [ "$(jq -c --arg d "$TODAY" '[.hours, .hoursUntil, has("nextFrom"), (.scheduledHours.week | length), .scheduledHours.week[$d].to, .scheduledHours.tz]' <<<"$A")" = "[\"in\",{\"day\":\"$TOMORROW\",\"time\":\"00:00\",\"today\":false,\"unix\":$TOMORROW0},false,7,\"24:00\",\"$ZONE\"]" ]
set_hours "$(jq -nc --arg z "$ZONE" --arg d "$TODAY" '{tz:$z, week:{($d):{from:"00:00",to:"00:00"}}}')"
check "b. to 00:00 is stored as 24:00" \
    [ "$(app_json | jq -c --arg d "$TODAY" '.scheduledHours.week[$d]')" = '{"from":"00:00","to":"24:00"}' ]
# Across midnight: yesterday 23:00 until two hours from now (today).
TO=$(printf '%02d:00' $(( 10#$(TZ=$ZONE date +%H) + 2 )))
TO_UNIX=$(TZ=$ZONE ab_date local-epoch today "$TO")
set_hours "$(jq -nc --arg z "$ZONE" --arg d "$YESTERDAY" --arg t "$TO" '{tz:$z, week:{($d):{from:"23:00",to:$t}}}')"
A=$(app_json)
check "b. across midnight: saved, read back, in until today $TO (yesterday's range)" \
    [ "$(jq -c --arg d "$YESTERDAY" '[.scheduledHours.week[$d], .hours, .hoursUntil]' <<<"$A")" = "[{\"from\":\"23:00\",\"to\":\"$TO\"},\"in\",{\"day\":\"$TODAY\",\"time\":\"$TO\",\"today\":true,\"unix\":$TO_UNIX}]" ]
set_hours "$OUT"
A=$(app_json)
check "b. out: nextFrom is tomorrow 00:00 (unix, day, time, today=false)" \
    [ "$(jq -c '[.hours, has("hoursUntil"), .nextFrom]' <<<"$A")" = "[\"out\",false,{\"day\":\"$TOMORROW\",\"time\":\"00:00\",\"today\":false,\"unix\":$TOMORROW0}]" ]
set_hours "$(jq -nc --arg z "$ZONE" '{tz:$z, week:{}}')"
check "b. a week with every day null: out, no nextFrom" \
    [ "$(app_json | jq -c '[.hours, has("nextFrom")]')" = '["out",false]' ]
ML=$(curl -s -H "Authorization: Bearer $OP" -X POST -H 'Content-Type: application/json' \
    -d '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"list_apps","arguments":{}}}' "$URL/mcp" |
     jq -r '.result.content[0].text' | jq -c '.[] | select(.id=="smoke") | .hours')
check "b. list_apps carries hours" [ "$ML" = '"out"' ]

else
    result SKIP "b. in/out hours, midnight range, nextFrom, normalisation and list_apps: no time-zone database in this build"
fi

if [ "$TZ_AVAILABLE" = 1 ]; then
log "c0. serve down longer than --offline-after while the venue runs: nothing"
set_hours "$IN"
: > "$T/notify.jsonl"
stop_serve
sleep $((OFFLINE_AFTER * 2))
start_serve
login "$JAR_OP" "$OP"; login "$JAR_VW" "$VW"
# Poll from right after the start until a watcher pass after the grace (12 s):
# never shown offline. (The venue usually reports before the first poll; c0b
# checks that ageSec gives the real silence meanwhile.)
SHOWN=; MAXAGE=0
END=$(( $(date +%s) + 12 ))
while [ "$(date +%s)" -lt "$END" ]; do
    A=$(app_json)
    SHOWN="$SHOWN$(jq -r 'if .offline then 1 else 0 end' <<<"$A")"
    MAXAGE=$(jq -r --argjson m "$MAXAGE" '[.ageSec, $m] | max | floor' <<<"$A")
    sleep 0.3
done
log "  c0: offline per poll $SHOWN, largest ageSec $MAXAGE"
check "c0. /api/apps never shows the app offline after the restart" [ "${SHOWN//0/}" = "" ]
check "c0. no notification at all, app online" \
    eval '[ "$(notified "$OFF_RE|$ON_RE")" = 0 ] && [ "$(app_json | jq -r .offline)" = false ]'

log "c0b. venue gone while serve is down: shown offline after the grace, with the notification"
: > "$T/notify.jsonl"
stop_serve
kill_venue_hard
sleep $((OFFLINE_AFTER * 2))
T0=$(ab_date now ms)
start_serve
login "$JAR_OP" "$OP"; login "$JAR_VW" "$VW"
# Times (ms since the start) when /api/apps first shows it offline and when the
# notification first is there; polled every 0.3 s for up to 25 s.
python3 -I "$(cd "$(dirname "$0")" && pwd)/lib/cookie-jar.py" "$JAR_VW" abtoken > "$T/c0b-cookie" || {
    result FAIL "precondition: c0b cookie helper failed; see $T/serve.log"; exit 1;
}
python3 -I - "$URL" "$T/c0b-cookie" "$T/notify.jsonl" "$T0" > "$T/c0b-observations" <<'PYOBS'
import json, pathlib, sys, time, urllib.error, urllib.request
url, cookiepath, notes, origin = sys.argv[1:]
request = urllib.request.Request(url + "/api/apps", headers={"Cookie": pathlib.Path(cookiepath).read_text()})
opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
def ms():
    return time.time_ns() // 1_000_000 - int(origin)
shown = note = first_age = shown_start = shown_end = None
deadline = time.monotonic() + 25
while time.monotonic() < deadline and (shown is None or note is None):
    start = ms()
    try:
        with opener.open(request, timeout=2) as r:
            body = r.read()
        observed = ms()
        app = next(a for a in json.loads(body) if a["id"] == "smoke")
        with open(notes) as f:
            notified = any('"event":"offline"' in line for line in f)
        note_observed = ms()
        if first_age is None:
            first_age = int(app["ageSec"])
        if shown is None and app["offline"]:
            shown, shown_start, shown_end = observed, start, note_observed
        if note is None and notified:
            note = note_observed
    except (OSError, urllib.error.URLError, ValueError, StopIteration):
        pass
    time.sleep(0.1)
print(*(v if v is not None else "missing" for v in (shown, note, first_age, shown_start, shown_end)))
PYOBS
[ "$?" = 0 ] || { result FAIL "precondition: c0b observation helper failed; see $T/serve.log"; exit 1; }
read -r T_SHOWN T_NOTE FIRSTAGE SHOWN_START SHOWN_END < "$T/c0b-observations"
[ "$T_SHOWN" != missing ] && [ "$T_NOTE" != missing ] || {
    result FAIL "precondition: c0b offline state or notification not observed within 25 s; see $T/serve.log and $T/notify.jsonl"; exit 1;
}
log "  c0b: ageSec at the first poll $FIRSTAGE, shown offline at +${T_SHOWN:-never} ms, notified at +${T_NOTE:-never} ms"
check "c0b. not shown offline during the grace (first poll: ageSec $FIRSTAGE, not offline yet)" \
    eval '[ -n "$T_SHOWN" ] && [ "$T_SHOWN" -ge $((OFFLINE_AFTER * 1000)) ] && [ "$FIRSTAGE" -gt "$OFFLINE_AFTER" ]'
check "c0b. offline notification after the grace" \
    eval '[ -n "$T_NOTE" ] && grep -qE "$OFF_RE.*offline during scheduled hours \\(no stop received\\)" "$T/notify.jsonl"'
check "c0b. shown offline on the same watcher pass as the notification (within 2 s)" \
    eval '[ -n "$T_SHOWN" ] && [ -n "$T_NOTE" ] && [ "$T_NOTE" -ge $((SHOWN_START - 2000)) ] && [ "$T_NOTE" -le $((SHOWN_END + 2000)) ]'
start_venue
wait_notified "$ON_RE" 40

log "c1. in hours, offline after a clean stop: announced"
set_hours "$IN"
: > "$T/notify.jsonl"
stop_venue_clean
check "c1. offline notification: during scheduled hours (after a stop)" \
    wait_notified "$OFF_RE.*offline during scheduled hours \\(after a stop\\)" 40
A=$(app_json)
NOW=$(date +%s)
check "c1. /api/apps: offline, offlineCause stop, offlineSince a few seconds back" \
    [ "$(jq -c --argjson n "$NOW" '[.offline, .offlineCause, (.offlineSince > $n - 60 and .offlineSince <= $n)]' <<<"$A")" = '[true,"stop",true]' ]
start_venue
check "c1. online notification after the announced offline" wait_notified "$ON_RE" 40

else
    result SKIP "c0. restart while venue runs during scheduled hours: no time-zone database in this build"
    result SKIP "c0b. grace and offline notification during scheduled hours: no time-zone database in this build"
    result SKIP "c1. clean stop and return during scheduled hours: no time-zone database in this build"
fi

log "c2. unset, offline after a clean stop: quiet, also across a serve restart; then set to in: announced"
set_hours null
wait_app '.offline | not' "c2 app state"
: > "$T/notify.jsonl"
stop_venue_clean
wait_app '.offline' "c2 app state"
check "c2. no notification (unset + clean stop)" [ "$(notified "$OFF_RE|$ON_RE")" = 0 ]
check "c2. logged as quiet" grep -q "smoke offline after a clean stop; not notifying" "$T/serve.log"
restart_serve
start_venue
wait_app '.offline | not' "c2 app state"
wait_quiet_return
check "c2. serve restarted, venue back: no notification at all" [ "$(notified "$OFF_RE|$ON_RE")" = 0 ]
check "c2. its return logged as quiet" \
    grep -q "smoke online again after an offline that was not announced; not notifying" "$T/serve.log"
if [ "$TZ_AVAILABLE" = 1 ]; then
stop_venue_clean
wait_app '.offline' "c2 app state"
set_hours "$IN"
check "c2. hours set to in while offline -> announced on the next pass" \
    wait_notified "$OFF_RE.*offline during scheduled hours: nothing heard" 25
start_venue
check "c2. online notification after it" wait_notified "$ON_RE" 40

else
    result SKIP "c2. set hours to in while offline and announce return: no time-zone database in this build"
fi

log "c3. unset, offline without a stop: announced as before"
set_hours null
wait_app '.offline | not' "c3 app state"
: > "$T/notify.jsonl"
kill_venue_hard
check "c3. offline notification with the old text" \
    wait_notified "$OFF_RE.*nothing heard from the venue for ${OFFLINE_AFTER}s \\(no stop received - unexpected\\)" 40
start_venue
check "c3. online notification" wait_notified "$ON_RE" 40

if [ "$TZ_AVAILABLE" = 1 ]; then
log "c4. out of hours: offline without a stop is quiet; clearing the hours announces it"
set_hours "$OUT"
wait_app '.offline | not' "c4 app state"
: > "$T/notify.jsonl"
kill_venue_hard
wait_app '.offline' "c4 app state"
check "c4. no notification (out of hours)" [ "$(notified "$OFF_RE|$ON_RE")" = 0 ]
check "c4. /api/apps: offlineCause noStop, hours out" \
    [ "$(app_json | jq -c '[.offline, .offlineCause, .hours]')" = '[true,"noStop","out"]' ]
set_hours null
check "c4. hours cleared -> announced with the unset text" \
    wait_notified "$OFF_RE.*nothing heard from the venue for [0-9]+s \\(no stop received - unexpected\\)" 25
start_venue
check "c4. online notification after it" wait_notified "$ON_RE" 40

log "c5. out of hours: offline and back while still out -> nothing"
set_hours "$OUT"
wait_app '.offline | not' "c5 app state"
: > "$T/notify.jsonl"
kill_venue_hard
wait_app '.offline' "c5 app state"
start_venue
wait_app '.offline | not' "c5 app state"
wait_quiet_return
check "c5. no notification at all" [ "$(notified "$OFF_RE|$ON_RE")" = 0 ]

# Hours today from the minute after next until 24:00 (in the zone).
hours_from_soon() {
    START_AT=$(( ($(date +%s) / 60 + 2) * 60 ))
    FROM=$(TZ=$ZONE ab_date epoch "@$START_AT" +%H:%M)
    set_hours "$(jq -nc --arg z "$ZONE" --arg d "$TODAY" --arg f "$FROM" '{tz:$z, week:{($d):{from:$f,to:"24:00"}}}')"
}

log "c6. out of hours, offline without a stop; serve restart; then the hours begin"
: > "$T/notify.jsonl"
kill_venue_hard
wait_app '.offline' "c6 app state"
restart_serve
hours_from_soon
check "c6. before the start: out, nextFrom today at $FROM" \
    [ "$(app_json | jq -c '[.hours, .nextFrom.time, .nextFrom.today, .nextFrom.unix]')" = "[\"out\",\"$FROM\",true,$START_AT]" ]
log "  waiting for $FROM ($(( START_AT - $(date +%s) )) s)"
# Retain a sample completed strictly before START_AT. Never read the
# notification file for this assertion after the boundary has passed.
python3 -I - "$T/notify.jsonl" "$START_AT" > "$T/before-start" <<'PYSAMPLE'
import sys, time
path, start = sys.argv[1], int(sys.argv[2]) * 1000
note, at = "", 0
while True:
    with open(path) as f:
        sample = sum('"event":"offline"' in line for line in f)
    now = time.time_ns() // 1_000_000
    if now >= start:
        break
    note, at = sample, now
    if note or at >= start - 1000:
        break
    time.sleep(0.02)
print(note if note != "" else "missing", at)
PYSAMPLE
[ "$?" = 0 ] || { result FAIL "precondition: c6 final-second sampling failed"; exit 1; }
read -r BEFORE_NOTE BEFORE_AT < "$T/before-start"
check "c6. nothing announced before the start (sample in the final second)" \
    eval '[ "$BEFORE_NOTE" = 0 ] && [ "$BEFORE_AT" -ge "$((START_AT * 1000 - 1000))" ] && [ "$BEFORE_AT" -lt "$((START_AT * 1000))" ]'
while [ "$(date +%s)" -lt "$START_AT" ]; do sleep 0.1; done
check "c6. offline at the start of scheduled hours -> announced" \
    wait_notified "$OFF_RE.*offline at the start of scheduled hours: nothing heard from the venue for" 25
check "c6. /api/apps: in until tomorrow 00:00" \
    [ "$(app_json | jq -c '[.hours, .hoursUntil.time, .hoursUntil.today]')" = '["in","00:00",false]' ]
start_venue
check "c6. online notification after it" wait_notified "$ON_RE" 40

log "c7. serve down while the hours begin: announced after the restart"
set_hours "$OUT"
wait_app '.offline | not' "c7 app state"
: > "$T/notify.jsonl"
kill_venue_hard
wait_app '.offline' "c7 app state"
hours_from_soon
stop_serve
log "  serve down until after $FROM ($(( START_AT - $(date +%s) )) s)"
while [ "$(date +%s)" -le "$START_AT" ]; do sleep 1; done
start_serve
login "$JAR_OP" "$OP"; login "$JAR_VW" "$VW"
check "c7. announced on the first pass after the restart" \
    wait_notified "$OFF_RE.*offline during scheduled hours: nothing heard from the venue for" 40
start_venue
check "c7. online notification after it" wait_notified "$ON_RE" 40

log "c8. in hours, offline without a stop: announced once, not again after a serve restart"
set_hours "$IN"
wait_app '.offline | not' "c8 app state"
: > "$T/notify.jsonl"
kill_venue_hard
check "c8. offline notification: during scheduled hours (no stop received)" \
    wait_notified "$OFF_RE.*offline during scheduled hours \\(no stop received\\)" 40
restart_serve
sleep 21            # one more watcher pass after the first one
check "c8. not announced again after the restart" [ "$(notified "$OFF_RE")" = 1 ]
start_venue
check "c8. online notification after it (the flag survived the restart)" wait_notified "$ON_RE" 40

else
    result SKIP "c4. out-of-hours stop and clearing hours: no time-zone database in this build"
    result SKIP "c5. offline and return outside hours: no time-zone database in this build"
    result SKIP "c6. scheduled hours begin across restart: no time-zone database in this build"
    result SKIP "c7. server down when scheduled hours begin: no time-zone database in this build"
    result SKIP "c8. in-hours notification persists across restart: no time-zone database in this build"
fi

log "c9. registry lost while serve is down (venue gone too): no page, no online"
set_hours null
wait_app '.offline | not' "c9 app state"
thumbnail_stored() { find "$DATA/apps/smoke/thumbs" -name '*.jpg' 2>/dev/null | grep -q .; }
ab_wait_until 60 thumbnail_stored || { result FAIL "precondition: thumbnail missing before rebuild; see $T/start.log"; exit 1; }
: > "$T/notify.jsonl"
stop_serve
kill_venue_hard     # serve never hears a stop
rm -f "$DATA/state/apps-health.json"
start_serve
login "$JAR_OP" "$OP"; login "$JAR_VW" "$VW"
check "c9. rebuilt from its thumbnail: reported, offline" wait_app '.reported and .offline'
sleep 21            # a watcher pass after the first one
check "c9. no notification (unset, unknown start)" [ "$(notified "$OFF_RE|$ON_RE")" = 0 ]
start_venue
wait_app '.offline | not' "c9 app state"
wait_quiet_return
check "c9. venue back: no online either" [ "$(notified "$OFF_RE|$ON_RE")" = 0 ]

log "c10. rebuilt from a thumbnail of the current second, then restarted with its registry entry: no page, no online"
C10_QUIET_ON_BEFORE=$(grep -c "$QUIET_ON_RE" "$T/serve.log")
stop_serve
kill_venue_hard
: > "$T/notify.jsonl"
rm -f "$DATA/state/apps-health.json"
C10_FIRST_PASS_BEFORE=$(grep -c "$FIRST_PASS_RE" "$T/serve.log")
# The first start makes the thumbnail second equal the load second most of
# the time. The restart tests the flushed state whenever it happens within
# --offline-after of the thumbnail; both must stay quiet.
mkdir -p "$DATA/apps/smoke/thumbs"
read -r C10_STAMP C10_UNIX < <(python3 -I -c 'import time; now = time.time(); time.sleep(int(now) + 1.02 - now); t = int(time.time()); print(time.strftime("%Y%m%d-%H%M%S", time.localtime(t)), t)')
printf 'thumbnail\n' > "$DATA/apps/smoke/thumbs/$C10_STAMP.jpg"
start_serve
login "$JAR_OP" "$OP"; login "$JAR_VW" "$VW"
DEADLINE=$((SECONDS + 30))
while [ "$SECONDS" -lt "$DEADLINE" ]; do
    kill -0 "$SERVE_PID" 2>/dev/null || break
    [ "$(grep -c "$FIRST_PASS_RE" "$T/serve.log")" -gt "$C10_FIRST_PASS_BEFORE" ] && break
    sleep 0.5
done
[ "$(grep -c "$FIRST_PASS_RE" "$T/serve.log")" -gt "$C10_FIRST_PASS_BEFORE" ] || {
    result FAIL "precondition: c10 first watcher pass missing within 30 s; see $T/serve.log"; exit 1;
}
check "c10. rebuilt from the current second: reported, offline" \
    [ "$(app_json | jq -c '[.reported, .offline]')" = '[true,true]' ]
restart_serve
log "c10. restarted $(( $(date +%s) - C10_UNIX )) s after the thumbnail (the flushed-state case needs less than $OFFLINE_AFTER s)"
sleep 21            # two more watcher passes
check "c10. restarted with its registry entry: still offline" [ "$(app_json | jq -r .offline)" = true ]
check "c10. no offline or online notification" [ "$(notified "$OFF_RE|$ON_RE")" = 0 ]
check "c10. no quiet online log since the scenario began" \
    [ "$(grep -c "$QUIET_ON_RE" "$T/serve.log")" = "$C10_QUIET_ON_BEFORE" ]

echo
echo "notifications of the last scenario:"; sed 's/^/  /' "$T/notify.jsonl"
echo
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "$r"; done
if [ $FAILS -gt 0 ]; then
    echo "FAILED: $FAILS check(s), $SKIPS skipped; serve log: $T/serve.log (KEEP=1 keeps the temp dir)"
    exit 1
fi
echo "$((${#RESULTS[@]} - SKIPS)) checks passed, $SKIPS skipped"
