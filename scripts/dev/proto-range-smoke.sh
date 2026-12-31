#!/usr/bin/env bash
# Protocol ranges between a real venue and serve (Linux/macOS):
#   a. equal ranges: records, logs, a command round trip, live dashboard and
#      the negotiated protocol line.
#   b. unequal overlapping ranges: newer-top and wider-server are accepted;
#      an older-bottom request is refused, spools, then recovers in range.
#   c. disjoint ranges in both directions: both diagnostics, no ingestion or
#      command reachability, continued supervision/spooling, then replace
#      serve WITHOUT restarting the venue. Refused heartbeats/logs arrive once.
#   d. another AnchorBolt version on records/log/control is accepted/stored;
#      the control poll's version appears in /api/apps as agent.
#   e. --proto-min refuses older request numbers even with overlapping ranges;
#      requests at the floor work; invalid options/test ranges stop startup.
#   f. a development-protocol server stub, then this serve: venue wording,
#      spooling and recovery without restarting the venue.
#   g. optional real older binaries in both directions; classify by POST
#      /api/v/whoami (404 without /api/v, 400 with development protocol 0
#      or an older string range).
#   h. recording range stub: first request uses protoMin, later requests
#      follow chosen numbers on success and 503, then reset after a refusal
#      and wait at least 55 s before retrying control. A slow tool's
#      result survives replacement by disjoint and overlapping servers,
#      resending the same result id after refusal; the tool runs once. A real
#      serve downgrade resets the venue's number and delivers records once.
#   i. a real pairing code survives a disjoint-range request, then redeems.
#   j. bootstrap refusal logs have their own 256-entry cap; flooding whoami
#      and pair cannot suppress the next authenticated app refusal.
#
#   scripts/dev/proto-range-smoke.sh <anchorbolt> [<older binary> ...]
# Older builds may be one binary or have anchorbolt-server next to anchorbolt.
# Scratch HOME/XDG/data, loopback ports, KEEP=1 preserves diagnostics. Needs
# python3, curl, jq. No builds. Refusal recovery waits up to 90 s (60 s retry).
# SMOKE_<NAME> overrides and SMOKE_PORT_MIN/MAX follow lib/ports.sh.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
source "$HERE/lib/portable.sh"
source "$HERE/lib/proto.sh"
source "$HERE/lib/ports.sh"
BIN=${1:-}
if [ -z "$BIN" ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary> [<older binary> ...]" >&2
    exit 2
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
SBIN=${ANCHORBOLT_SERVER:-$(ab_bin "$HERE/../../server" anchorbolt-server)}
[ -x "$SBIN" ] || { echo "no server binary: $SBIN (set ANCHORBOLT_SERVER)" >&2; exit 2; }
SBIN=$(cd "$(dirname "$SBIN")" && pwd)/$(basename "$SBIN")
OLDS=()
for b in "${@:2}"; do
    [ -x "$b" ] || { echo "no older binary: $b" >&2; exit 2; }
    OLDS+=("$(cd "$(dirname "$b")" && pwd)/$(basename "$b")")
done
for t in python3 curl jq; do command -v "$t" >/dev/null || { echo "needs $t" >&2; exit 2; }; done
pick_port PORT MCP_PORT STUB_PORT
T=$(mktemp -d "${TMPDIR:-/tmp}/ab-protorange.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
# Ambient test hooks must not change the baseline in this smoke.
unset ANCHORBOLT_TEST_PROTO_RANGE
SERVE_PID= START_PID=
FAILS=0 SKIPS=0 RESULTS=()
log() { echo "[$(date +%H:%M:%S)] $*"; }
result() {
    RESULTS+=("$1 $2"); log "$1 $2"
    [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
    [ "$1" = SKIP ] && SKIPS=$((SKIPS + 1))
    return 0
}
check() { local what=$1; shift; if "$@"; then result PASS "$what"; else result FAIL "$what"; fi; }
summary() {
    echo 'summary:'
    for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
    echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
}
require() { local what=$1; shift; "$@" && return 0; result FAIL "$what"; summary; exit 1; }
cleanup() {
    ab_cleanup_children || return 1
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}
trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
URL=http://127.0.0.1:$PORT
P=${AB_PROTO#0.}
[ "$P" -ge 1 ] || { echo 'needs a protocol minor >= 1 for older-range cases' >&2; exit 2; }
PREV=0.$((P - 1)) NEXT=0.$((P + 1)) NEXT2=0.$((P + 2))
DEFAULT=$AB_PROTO_MIN-$AB_PROTO_MAX
VER=$("$BIN" --version | awk '{print $2}')
SVER=$("$SBIN" --version | awk '{print $2}')
WIRE=$HERE/abwire.py
FRAMES=application/vnd.anchorbolt.frames
MISMATCH='the fleet server does not take this venue'
RECOVERED="[server] the fleet server takes this venue's protocol now"
NOAPI='HTTP 404): this server has no /api/v venue endpoints'

# Minimal MCP app: health and a slow tool for result retries; no screenshots.
cat > "$T/fake-app" <<'PY'
#!/usr/bin/env -S python3 -I
import http.server, json, os, pathlib, subprocess, threading, time
pid = os.getpid()
pathlib.Path(os.environ['APP_PIDFILE']).write_text(str(pid))
with open(os.environ['AB_CHILDREN'], 'a') as f:
    stamp = subprocess.check_output(['ps', '-o', 'lstart=', '-p', str(pid)],
                                    env=dict(os.environ, LC_ALL='C')).decode().strip()
    f.write('%d %s\n' % (pid, stamp))
start = time.time()
def logger():
    number = 0
    while True:
        number += 1
        with open(os.environ['TRUSSC_LOG_FILE'], 'a') as f:
            f.write('proto-line %d %d\n' % (pid, number))
        time.sleep(0.2)
threading.Thread(target=logger, daemon=True).start()
class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args): pass
    def do_POST(self):
        req = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        if req.get('method') == 'tools/list':
            res = {'tools': [{'name': 'tc_get_health'}, {'name': 'tc_get_alerts'}, {'name': 'proto_slow'}]}
        else:
            name = req.get('params', {}).get('name')
            if name == 'proto_slow':
                with open(os.environ['APP_SLOW_MARKER'], 'a') as f:
                    f.write('ran\n')
                deadline = time.monotonic() + 60
                while not pathlib.Path(os.environ['APP_SLOW_RELEASE']).exists():
                    if time.monotonic() >= deadline:
                        raise TimeoutError('slow tool was not released within 60 seconds')
                    time.sleep(0.02)
                pathlib.Path(os.environ['APP_SLOW_MARKER'] + '.done').touch()
            value = {'alerts': []} if name == 'tc_get_alerts' else {
                'pid': pid, 'fps': 60, 'uptimeSec': time.time() - start, 'marker': 'proto-round-trip'}
            if name == 'proto_slow':
                value['marker'] = 'proto-slow-result'
            res = {'content': [{'type': 'text', 'text': json.dumps(value)}]}
        body = json.dumps({'jsonrpc': '2.0', 'id': req.get('id'), 'result': res}).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)
http.server.ThreadingHTTPServer(('127.0.0.1', int(os.environ['TRUSSC_MCP_PORT'])), Handler).serve_forever()
PY
chmod +x "$T/fake-app"

new_case() {
    CASE=$T/$1 APP=$1
    DATA=$CASE/data VLOG=$CASE/logs
    mkdir -p "$CASE/app" "$DATA"
    cp "$T/fake-app" "$CASE/app/smokeapp"
    export HOME=$CASE/home XDG_STATE_HOME=$CASE/state XDG_CONFIG_HOME=$CASE/config APP_PIDFILE=$CASE/app.pid
    export APP_SLOW_MARKER=$CASE/slow-ran APP_SLOW_RELEASE=$CASE/slow-release
    mkdir -p "$HOME" "$XDG_STATE_HOME" "$XDG_CONFIG_HOME"
    : > "$CASE/serve.log"; : > "$CASE/venue.log"
    TOKEN=$("$SBIN" token agent new "$APP" --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
    require "$APP: token minted" test -n "$TOKEN"
    # There is no --id. Seed the saved server-assigned identity, exactly as
    # start writes it, so even a refused whoami cannot block supervision.
    python3 -I - "$(ab_state_base)" "$CASE/app/smokeapp" "$APP" "$TOKEN" "$URL" <<'PY'
import json, os, pathlib, sys
base, app, identity, token, url = sys.argv[1:]
h = 1469598103934665603
for byte in os.fsencode(app):
    h = ((h ^ byte) * 1099511628211) & ((1 << 64) - 1)
p = pathlib.Path(base) / ('smokeapp-%016x' % h) / 'anchorbolt.token.json'
p.parent.mkdir(parents=True, exist_ok=True)
p.write_text(json.dumps(dict(id=identity, token=token, server=url, path=app)))
p.chmod(0o600)
PY
}
start_serve() {  # binary, range (empty for old binary), extra arguments
    local b=$1 range=$2; shift 2
    ab_serve_open_args "$b" || { echo "cannot read serve help" >&2; exit 1; }
    (
        if [ -n "$range" ]; then export ANCHORBOLT_TEST_PROTO_RANGE=$range
        else unset ANCHORBOLT_TEST_PROTO_RANGE; fi
        exec "$b" serve ${AB_SERVE_OPEN[@]+"${AB_SERVE_OPEN[@]}"} --data "$DATA" --port "$PORT" --bind 127.0.0.1 "$@"
    ) >> "$CASE/serve.log" 2>&1 &
    SERVE_PID=$!; ab_track_pid "$SERVE_PID"
    require "$APP: serve ready (see $CASE/serve.log)" ab_wait_until 30 server_ready
}
server_ready() { kill -0 "$SERVE_PID" 2>/dev/null && curl -sf --max-time 2 -o /dev/null "$URL/"; }
stop_serve() {
    [ -n "$SERVE_PID" ] || return 0
    kill -TERM "$SERVE_PID" 2>/dev/null
    ab_wait_or_fail "$SERVE_PID" 20; wait "$SERVE_PID" 2>/dev/null; SERVE_PID=
}
start_venue() {  # binary, range (empty for old binary)
    FLOG=$VLOG
    if [ "$1" = "$BIN" ]; then FLOG=$(ab_log_folder "$VLOG" "$CASE/app/smokeapp"); fi
    rm -f "$APP_PIDFILE"
    (
        if [ -n "$2" ]; then export ANCHORBOLT_TEST_PROTO_RANGE=$2
        else unset ANCHORBOLT_TEST_PROTO_RANGE; fi
        exec "$1" start -p "$CASE/app/smokeapp" --server "$URL" --token "$TOKEN" \
            --watchdog-timeout 3 --port "$MCP_PORT" --thumb-interval 0 --log-dir "$VLOG"
    ) >> "$CASE/venue.log" 2>&1 &
    START_PID=$!; ab_track_pid "$START_PID"
    require "$APP: supervised app started (see $CASE/venue.log)" ab_wait_until 30 supervised
}
supervised() {
    kill -0 "$START_PID" 2>/dev/null && [ -s "$APP_PIDFILE" ] && kill -0 "$(cat "$APP_PIDFILE")" 2>/dev/null
}
stop_venue() {
    [ -n "$START_PID" ] || return 0
    kill -TERM "$START_PID" 2>/dev/null
    ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
    if [ -s "$APP_PIDFILE" ]; then
        local app_pid; app_pid=$(cat "$APP_PIDFILE")
        if kill -0 "$app_pid" 2>/dev/null; then
            ab_kill_pid TERM "$app_pid"
            ab_wait_or_fail "$app_pid" 10
        fi
    fi
}
field() { curl -sf --max-time 3 "$URL/api/apps" | jq -r --arg id "$APP" ".[] | select(.id == \$id) | $1"; }
live() { [ "$(field .live)" = true ]; }
not_live() {
    curl -sf --max-time 3 "$URL/api/apps" |
        jq -e --arg id "$APP" '[.[] | select(.id == $id and .live == true)] | length == 0' >/dev/null
}
records_stored() { cat "$DATA/apps/$APP"/heartbeat-*.jsonl "$DATA/$APP"/heartbeat-*.jsonl 2>/dev/null | grep -q 'proto-round-trip'; }
logs_stored() { cat "$DATA/apps/$APP"/log-*.jsonl "$DATA/$APP"/log-*.jsonl 2>/dev/null | grep -q 'proto-line'; }
hb_count() { cat "$DATA/apps/$APP"/heartbeat-*.jsonl "$DATA/$APP"/heartbeat-*.jsonl 2>/dev/null | ab_count; }
hb_present() { [ "$(hb_count)" -gt 0 ]; }
log_count() { cat "$DATA/apps/$APP"/log-*.jsonl "$DATA/$APP"/log-*.jsonl 2>/dev/null | ab_count; }
spooled() { python3 -I "$HERE/proto-spool-check.py" snapshot "$FLOG" "$CASE/refused.json" "$@"; }
refused() { grep -qF "$MISMATCH" "$CASE/venue.log" && spooled; }
negotiated() { grep -qF "fleet server protocol: $1 (this venue $2, server $3)" "$CASE/venue.log"; }
range_text() { if [ "$1" = "$2" ]; then echo "$1"; else echo "$1 to $2"; fi; }
connected() {
    check "$APP: dashboard live" ab_wait_until 30 live
    check "$APP: records stored" ab_wait_until 30 records_stored
    check "$APP: negotiated $1" ab_wait_until 30 negotiated "$1" "$2" "$3"
}
refusal_text() {  # server log and venue log must name both sides/ranges/advice
    local vr=$1 sr=$2 advice=$3 f
    for f in "$CASE/serve.log" "$CASE/venue.log"; do
        grep -F 'AnchorBolt version mismatch:' "$f" | grep -F "this venue (\`anchorbolt start\`, AnchorBolt $VER) speaks protocol $vr" |
            grep -F "this fleet server (\`anchorbolt-server serve\`, AnchorBolt $SVER) speaks protocol $sr" | grep -qF "$advice" || return 1
    done
}
recover() {  # replacement range; capture identities before stopping the server
    local pid=$START_PID app_pid; app_pid=$(cat "$APP_PIDFILE")
    stop_serve
    start_serve "$SBIN" "$1"
    check "$APP: refused heartbeat seqs and logs delivered exactly once" \
        ab_wait_until 90 python3 -I "$HERE/proto-spool-check.py" verify "$DATA/apps/$APP" "$CASE/refused.json"
    python3 -I "$HERE/proto-spool-check.py" verify "$DATA/apps/$APP" "$CASE/refused.json"
    check "$APP: protocol recovery line" ab_wait_until 10 grep -qF "$RECOVERED" "$CASE/venue.log"
    check "$APP: same venue and app survived recovery" eval '[ "$START_PID" = "$pid" ] && kill -0 "$pid" && [ "$(cat "$APP_PIDFILE")" = "$app_pid" ] && supervised'
    check "$APP: dashboard live after recovery" ab_wait_until 15 live
    check "$APP: snapshot of all retained records after recovery" \
        python3 -I "$HERE/proto-spool-check.py" snapshot "$FLOG" "$CASE/recovered.json"
    check "$APP: full recovered spool has no missing or duplicate rows" \
        ab_wait_until 20 python3 -I "$HERE/proto-spool-check.py" verify "$DATA/apps/$APP" "$CASE/recovered.json"
    check "$APP: refusal logged once" test "$(grep -cF "$MISMATCH" "$CASE/venue.log")" = 1
}

log "temp dir $T, protocol $DEFAULT, serve port $PORT"
log 'a. same range'
new_case a
start_serve "$SBIN" "$DEFAULT"
start_venue "$BIN" "$DEFAULT"
RANGE=$(range_text "$AB_PROTO_MIN" "$AB_PROTO_MAX")
connected "$AB_PROTO_MAX" "$RANGE" "$RANGE"
check 'a. logs stored' ab_wait_until 30 logs_stored
for f in serve venue; do
    check "a. $f warns about the test range environment" \
        eval 'grep -F "test switches are set in the environment" "$CASE/$f.log" | grep -qF ANCHORBOLT_TEST_PROTO_RANGE'
done
curl -sS --max-time 30 -H 'Content-Type: application/json' \
    -d '{"action":"call","tool":"tc_get_health"}' "$URL/api/command/$APP" > "$CASE/command.json"
check 'a. control command round trip contains the app result' jq -e '.ok == true and (.result | tostring | contains("proto-round-trip"))' "$CASE/command.json"
stop_venue; stop_serve

log 'b. unequal overlapping ranges'
for variant in newer-top wider-server; do
    new_case "b-$variant"
    case $variant in
        newer-top) VRANGE=$AB_PROTO_MIN-$NEXT; SRANGE=$DEFAULT; VT=$(range_text "$AB_PROTO_MIN" "$NEXT"); ST=$RANGE ;;
        wider-server) VRANGE=$DEFAULT; SRANGE=$PREV-$NEXT; VT=$RANGE; ST=$(range_text "$PREV" "$NEXT") ;;
    esac
    start_serve "$SBIN" "$SRANGE"
    start_venue "$BIN" "$VRANGE"
    connected "$AB_PROTO_MAX" "$VT" "$ST"
    stop_venue; stop_serve
done

new_case b-older-bottom
start_serve "$SBIN" "$AB_PROTO-$AB_PROTO"
start_venue "$BIN" "$PREV-$AB_PROTO"
require 'b. older-bottom refused with records and logs spooled' ab_wait_until 30 refused
check 'b. older-bottom names the request number in both logs' \
    refusal_text "$(range_text "$PREV" "$AB_PROTO") and wrote this request in protocol $PREV" \
    "$AB_PROTO" 'Upgrade AnchorBolt on the venue.'
check 'b. older-bottom stores nothing and remains supervised' \
    eval '[ "$(hb_count)" = 0 ] && [ "$(log_count)" = 0 ] && supervised && not_live'
recover "$PREV-$AB_PROTO"
check 'b. older-bottom negotiates the upper overlap after recovery' \
    negotiated "$AB_PROTO" "$(range_text "$PREV" "$AB_PROTO")" "$(range_text "$PREV" "$AB_PROTO")"
stop_venue; stop_serve

log 'c. disjoint ranges, then recover without restarting the venue'
for direction in newer older; do
    new_case "c-$direction"
    if [ "$direction" = newer ]; then NUMBER=$NEXT; SIDE='fleet server'; else NUMBER=$PREV; SIDE=venue; fi
    start_serve "$SBIN" "$DEFAULT"
    start_venue "$BIN" "$NUMBER-$NUMBER"
    require "$APP: refused with records and logs spooled" ab_wait_until 30 refused
    check "$APP: both sides name ranges and upgrade side" refusal_text "$NUMBER" "$RANGE" "Upgrade AnchorBolt on the $SIDE."
    check "$APP: nothing stored" eval '[ "$(hb_count)" = 0 ] && [ "$(log_count)" = 0 ]'
    check "$APP: refused app is not reachable for commands" not_live
    check "$APP: app remains supervised" supervised
    check "$APP: refused heartbeat seq snapshot" spooled
    recover "$NUMBER-$NUMBER"
    stop_venue; stop_serve
done

log 'd. another AnchorBolt version, equal protocol'
new_case d
start_serve "$SBIN" "$DEFAULT"
OTHER=99.0.0-proto-smoke
NOW=$(ab_date now ms)
python3 -I "$WIRE" frames "$CASE/d.frames" \
    '{'"$AB_PROTO_JSON"',"version":"'$OTHER'","spool":"version-wire","from":1,"sentAt":'$NOW'}' \
    '{"seq":1,"at":'$NOW',"kind":"heartbeat"}' 'json:{"app":{"marker":"other-version"}}'
CODE=$(curl -sS --max-time 5 -o "$CASE/records.json" -w '%{http_code}' -H "Authorization: Bearer $TOKEN" \
    -H "Content-Type: $FRAMES" --data-binary @"$CASE/d.frames" "$URL/api/v/$APP/records")
check 'd. records with another version accepted' test "$CODE" = 200
CODE=$(curl -sS --max-time 5 -o "$CASE/log.json" -w '%{http_code}' -H "Authorization: Bearer $TOKEN" \
    -H 'Content-Type: application/json' -d '{'"$AB_PROTO_JSON"',"version":"'$OTHER'","src":"app","file":"app-other.log","end":1,"prev":null,"lines":["other-version-log"]}' "$URL/api/v/$APP/log")
check 'd. log with another version accepted' test "$CODE" = 200
CODE=$(curl -sS --max-time 5 -o "$CASE/control.json" -w '%{http_code}' -H "Authorization: Bearer $TOKEN" \
    -H 'Content-Type: application/json' -d '{'"$AB_PROTO_JSON"',"version":"'$OTHER'","run":"other-version","uptime":1,"ack":[],"results":[]}' "$URL/api/v/$APP/control")
check 'd. control with another version accepted' test "$CODE" = 200
check 'd. heartbeat stored' eval 'cat "$DATA/apps/$APP"/heartbeat-*.jsonl | jq -e "select(.seq == 1 and .health.app.marker == \"other-version\")" >/dev/null'
check 'd. log stored' eval 'cat "$DATA/apps/$APP"/log-*.jsonl | jq -e "select(.src == \"app\" and .text == \"other-version-log\")" >/dev/null'
check 'd. dashboard agent is the control poll version' test "$(field .agent)" = "$OTHER"
check 'd. control version is bounded printable ASCII in the dashboard' \
    python3 -I "$HERE/proto-range-check.py" agent "$URL" "$APP" "$TOKEN" "$DATA" "$CASE/serve.log" "$AB_PROTO_MIN" "$AB_PROTO_MAX"
stop_serve

log 'e. raised minimum, request numbers, invalid options and test ranges'
new_case e-refused
start_serve "$SBIN" "$AB_PROTO-$NEXT2" --proto-min "$NEXT"
check 'e. raised-minimum startup line' grep -qF "venues older than protocol $NEXT are refused (--proto-min)" "$CASE/serve.log"
start_venue "$BIN" "$AB_PROTO-$NEXT"
require 'e. overlapping venue written below the floor is refused and spools' ab_wait_until 30 refused
check 'e. both sides name --proto-min, range and request number' \
    refusal_text "$(range_text "$AB_PROTO" "$NEXT") and wrote this request in protocol $AB_PROTO" "$(range_text "$NEXT" "$NEXT2")" \
    "This server refuses protocols older than $NEXT (--proto-min): upgrade AnchorBolt on the venue, or lower --proto-min."
check 'e. refusal stores nothing' eval '[ "$(hb_count)" = 0 ] && [ "$(log_count)" = 0 ]'
stop_venue; stop_serve
new_case e-overlap
start_serve "$SBIN" "$AB_PROTO-$NEXT2" --proto-min "$NEXT"
start_venue "$BIN" "$NEXT-$NEXT2"
connected "$NEXT2" "$(range_text "$NEXT" "$NEXT2")" "$(range_text "$NEXT" "$NEXT2")"
stop_venue; stop_serve
new_case e-wire
start_serve "$SBIN" "$AB_PROTO-$NEXT2" --proto-min "$NEXT"
check 'e. wide wire range: below floor refused without storage, at floor accepted and stored' \
    python3 -I "$HERE/proto-range-check.py" floor "$URL" "$APP" "$TOKEN" "$DATA" "$CASE/serve.log" "$AB_PROTO" "$NEXT2"
stop_serve
for value in "$PREV" "0.$((P + 3))" 1 0.015 abc 0 missing; do
    if [ "$value" = missing ]; then ARGS=(); else ARGS=("$value"); fi
    ANCHORBOLT_TEST_PROTO_RANGE=$AB_PROTO-$NEXT2 ab_timeout 10 "$SBIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 \
        --proto-min ${ARGS[@]+"${ARGS[@]}"} > "$CASE/bad-$value.log" 2>&1
    RC=$?
    check "e. --proto-min $value exits nonzero naming option" \
        eval '[ "$RC" != 0 ] && [ "$RC" != 124 ] && grep -qF -- "--proto-min" "$CASE/bad-$value.log"'
    case $value in
        "$PREV"|"0.$((P + 3))") check "e. outside minimum names supported range" grep -qF "$(range_text "$AB_PROTO" "$NEXT2")" "$CASE/bad-$value.log" ;;
    esac
done

not_listening() { ! curl -s --max-time 2 -o /dev/null "$URL/"; }
INDEX=0
for value in "$AB_PROTO" "$NEXT-$AB_PROTO" abc ''; do
    INDEX=$((INDEX + 1))
    for command in serve start; do
        OUT=$CASE/bad-range-$INDEX-$command.log
        if [ "$command" = serve ]; then
            ANCHORBOLT_TEST_PROTO_RANGE=$value ab_timeout 10 "$SBIN" serve \
                --data "$CASE/bad-data-$INDEX" --port "$PORT" --bind 127.0.0.1 > "$OUT" 2>&1
        else
            rm -f "$APP_PIDFILE"
            ANCHORBOLT_TEST_PROTO_RANGE=$value ab_timeout 10 "$BIN" start \
                -p "$CASE/app/smokeapp" --server "$URL" --token "$TOKEN" \
                --port "$MCP_PORT" --log-dir "$VLOG" > "$OUT" 2>&1
        fi
        RC=$?
        check "e. malformed test range '$value': $command exits with bad-option status" test "$RC" = 1
        check "e. malformed test range '$value': $command names the variable and value" \
            grep -qF "ANCHORBOLT_TEST_PROTO_RANGE must be <min>-<max>, such as 0.15-0.16, got '$value'" "$OUT"
        check "e. malformed test range: $command did not start the app" test ! -e "$APP_PIDFILE"
        check "e. malformed test range: $command left the serve port closed" not_listening
        check "e. malformed test range: $command did not create server data" test ! -e "$CASE/bad-data-$INDEX"
    done
done

log 'f. pre-range server stub, then real serve'
# A port of its own: serve's closed connections can keep PORT from a listener
# with other socket options for a minute.
PORT=$STUB_PORT URL=http://127.0.0.1:$STUB_PORT
new_case f
cat > "$CASE/old-server.py" <<'PY'
import http.server, json, socket, sys
class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args): pass
    def do_GET(self):
        self.send_response(200); self.end_headers()
    def do_POST(self):
        self.rfile.read(int(self.headers.get('Content-Length', '0')))
        body = json.dumps({'error': 'version_mismatch', 'message':
            'AnchorBolt version mismatch: ... Run the same AnchorBolt version on both sides.',
            'ok': False, 'proto': 0, 'version': '0.13.0'}).encode()
        self.send_response(400 if self.path.startswith('/api/v/') else 404)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers(); self.wfile.write(body)
class Server(http.server.ThreadingHTTPServer):   # reuse options as serve sets them, so that serve can take the port over
    def server_bind(self):
        for name in ('SO_REUSEADDR', 'SO_REUSEPORT'):
            if hasattr(socket, name):
                self.socket.setsockopt(socket.SOL_SOCKET, getattr(socket, name), 1)
        super().server_bind()
Server(('127.0.0.1', int(sys.argv[1])), Handler).serve_forever()
PY
start_venue "$BIN" "$DEFAULT"
f_push_unreachable() { grep 'fleet server unreachable' "$CASE/venue.log" | grep -qv 'command channel:'; }
require 'f. sender observes an outage before the refusing server starts' \
    ab_wait_until 30 f_push_unreachable
python3 -I "$CASE/old-server.py" "$PORT" > "$CASE/stub.log" 2>&1 &
SERVE_PID=$!; ab_track_pid "$SERVE_PID"
require "f. stub ready (see $CASE/stub.log)" ab_wait_until 15 server_ready
require 'f. stub refusal, records and logs spooled' ab_wait_until 90 refused
check 'f. outage ends with a protocol refusal' ab_wait_until 30 grep -qF \
    'fleet server reached again, but it refuses this venue (protocol version)' "$CASE/venue.log"
check 'f. refusal is not logged as reachable again' \
    test "$(grep -c 'fleet server reachable again' "$CASE/venue.log")" = 0
OLDTEXT="AnchorBolt version mismatch: this fleet server (\`anchorbolt-server serve\`, AnchorBolt 0.13.0) speaks the development protocol 0, this venue (\`anchorbolt start\`, AnchorBolt $VER) speaks protocol $RANGE. Upgrade AnchorBolt on the fleet server."
check 'f. venue supplies its own complete upgrade message' grep -qF "$OLDTEXT" "$CASE/venue.log"
check 'f. nothing stored, app supervised' eval '[ "$(hb_count)" = 0 ] && [ "$(log_count)" = 0 ] && supervised'
check 'f. refused heartbeat seq snapshot' spooled
recover "$DEFAULT"
stop_venue; stop_serve

log 'g. real older binaries'
INDEX=0
for OLD in ${OLDS[@]+"${OLDS[@]}"}; do
    INDEX=$((INDEX + 1))
    OLDSERVE=$(dirname "$OLD")/anchorbolt-server
    [ -x "$OLDSERVE" ] || OLDSERVE=$OLD
    OLDVER=$("$OLD" --version | awk '{print $2}')
    OLDSVER=$("$OLDSERVE" --version | awk '{print $2}')
    new_case "g-$INDEX-old-venue"
    start_serve "$OLDSERVE" ''
    OLD_KIND=$(ab_old_proto_kind "$URL" "$TOKEN" "$CASE/old-probe.json") || { result FAIL 'g. cannot classify older serve'; summary; exit 1; }
    OLD_PROTO=$(jq -r '.proto // empty' "$CASE/old-probe.json" 2>/dev/null) || OLD_PROTO=
    # Prime the old binary's own saved identity against its own serve. This
    # also supports versions whose identity path predates the current one.
    start_venue "$OLD" ''
    require 'g. old pair works before cross-version test' ab_wait_until 30 hb_present
    stop_venue
    python3 -I "$HERE/proto-spool-check.py" snapshot "$FLOG" "$CASE/baseline.json" >/dev/null
    H0=$(hb_count); N0=$(log_count)
    stop_serve
    : > "$CASE/venue.log"; : > "$CASE/serve.log"
    start_serve "$SBIN" "$DEFAULT"
    start_venue "$OLD" ''
    old_refused() {
        grep -qiE '404|version mismatch|does not take' "$CASE/venue.log" && spooled "$CASE/baseline.json"
    }
    require "g. $OLDVER old venue refuses and spools ($OLD_KIND)" ab_wait_until 30 old_refused
    if [ "$OLD_KIND" = no-api ]; then
        check 'g. old venue gets 404' grep -q '404' "$CASE/venue.log"
    elif [ "$OLD_KIND" = range ]; then
        OLDTEXT="AnchorBolt version mismatch: this venue (\`anchorbolt start\`, AnchorBolt $OLDVER) speaks protocol $OLD_PROTO, this fleet server (\`anchorbolt-server serve\`, AnchorBolt $SVER) speaks protocol $RANGE. Upgrade AnchorBolt on the venue."
        check 'g. old range venue prints the complete upgrade message' grep -qF "$OLDTEXT" "$CASE/venue.log"
        check 'g. this serve logs the same old-range refusal' grep -qF "$OLDTEXT" "$CASE/serve.log"
    else
        OLDTEXT="AnchorBolt version mismatch: this venue (\`anchorbolt start\`, AnchorBolt $OLDVER) speaks the development protocol 0, this fleet server (\`anchorbolt-server serve\`, AnchorBolt $SVER) speaks protocol $RANGE. Upgrade AnchorBolt on the venue."
        check 'g. old venue prints this server message naming both sides' grep -qF "$OLDTEXT" "$CASE/venue.log"
        check 'g. server logged development mismatch' grep -qF 'speaks the development protocol 0' "$CASE/serve.log"
    fi
    check 'g. old venue still supervised; nothing added to storage' eval 'supervised && [ "$(hb_count)" = "$H0" ] && [ "$(log_count)" = "$N0" ]'
    check 'g. old venue refused heartbeat seq snapshot' spooled "$CASE/baseline.json"
    stop_venue
    cp "$CASE/refused.json" "$CASE/old-refused.json"
    # Upgrade just the venue. Its old folder is preserved; the new folder
    # starts a separate spool and must deliver even with old server positions.
    NEW_FOLDER=$(ab_log_folder "$VLOG" "$CASE/app/smokeapp")
    require 'g. inventory old files' python3 -I "$HERE/apps/log_folders.py" inventory "$VLOG" "$(dirname "$NEW_FOLDER")" "$CASE/old-files.json"
    start_venue "$BIN" "$DEFAULT"
    check 'g. new venue snapshot after upgrade' ab_wait_until 30 spooled
    # Keep the old refused snapshot separate from the new generation.
    stop_venue
    check 'g. new venue content delivered exactly once' \
        ab_wait_until 90 python3 -I "$HERE/proto-spool-check.py" verify "$DATA/apps/$APP" "$CASE/refused.json"
    check 'g. old folder unchanged after upgrade' python3 -I "$HERE/apps/log_folders.py" unchanged "$VLOG" "$(dirname "$NEW_FOLDER")" "$CASE/old-files.json"
    check 'g. old unsent content was not adopted' python3 -I "$HERE/proto-spool-check.py" absent "$DATA/apps/$APP" "$CASE/old-refused.json"
    stop_serve

    new_case "g-$INDEX-old-server"
    start_serve "$OLDSERVE" ''
    start_venue "$BIN" "$DEFAULT"
    require "g. this venue vs $OLDVER refuses and spools" ab_wait_until 30 refused
    if [ "$OLD_KIND" = no-api ]; then
        check 'g. this venue identifies missing /api/v' grep -qF "$NOAPI" "$CASE/venue.log"
    elif [ "$OLD_KIND" = range ]; then
        OLDTEXT="AnchorBolt version mismatch: this venue (\`anchorbolt start\`, AnchorBolt $VER) speaks protocol $RANGE, this fleet server (\`anchorbolt-server serve\`, AnchorBolt $OLDSVER) speaks protocol $OLD_PROTO. Upgrade AnchorBolt on the fleet server."
        check 'g. this venue prints the older server upgrade message' grep -qF "$OLDTEXT" "$CASE/venue.log"
        check 'g. old serve logs the same range refusal' grep -qF "$OLDTEXT" "$CASE/serve.log"
    else
        OLDTEXT="AnchorBolt version mismatch: this fleet server (\`anchorbolt-server serve\`, AnchorBolt $OLDVER) speaks the development protocol 0, this venue (\`anchorbolt start\`, AnchorBolt $VER) speaks protocol $RANGE. Upgrade AnchorBolt on the fleet server."
        check 'g. this venue supplies its own old-server message' grep -qF "$OLDTEXT" "$CASE/venue.log"
    fi
    check 'g. current venue supervised, nothing stored on old serve' eval 'supervised && [ "$(hb_count)" = 0 ] && [ "$(log_count)" = 0 ]'
    check 'g. refused heartbeat seq snapshot' spooled
    recover "$DEFAULT"
    stop_venue; stop_serve
done
[ ${#OLDS[@]} = 0 ] && result SKIP 'g. older binaries: none given'

log 'h. request numbers and a pending command result across server replacements'
new_case h
# This stub keeps raw /control bodies and a request/reply journal across
# replacements. Other upload lanes get proxy-like 503 replies without
# protocol fields, so only control changes the negotiated number after
# bootstrap. Its JSON configuration is replaced atomically below.
# It supplies its own replies, independently of the real server's range check.
cat > "$CASE/range-server.py" <<'PY'
import http.server, json, pathlib, socket, struct, sys, threading, time
port, directory, app = sys.argv[1:]
directory = pathlib.Path(directory)
lock = threading.Lock()
class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args): pass
    def do_GET(self):
        self.send_response(200); self.end_headers()
    def do_POST(self):
        # Compared across stub restarts below. time.monotonic() starts near 0 in
        # every process on macOS with Python 3.9; this clock does not.
        monotonic = time.clock_gettime(time.CLOCK_MONOTONIC)
        raw = self.rfile.read(int(self.headers.get('Content-Length', '0')))
        if self.headers.get('Content-Type') == 'application/vnd.anchorbolt.frames':
            size = struct.unpack('>I', raw[:4])[0]
            request = json.loads(raw[4:4 + size])
        else:
            request = json.loads(raw)
        endpoint = self.path.rsplit('/', 1)[-1]
        with lock:
            config = json.loads((directory / 'range.json').read_text())
            reply = {k: config[k] for k in ('proto', 'protoMin', 'protoMax')}
            refuse_result = (config.get('refuse') and endpoint == 'control' and
                             any(r.get('id') == 'range-slow-once'
                                 for r in request.get('results', [])))
            # Keep empty polls compatible until the pending result arrives,
            # so only that result triggers the 60-second refusal retry.
            if config.get('refuse') and not refuse_result:
                reply = {k: request[k] for k in ('proto', 'protoMin', 'protoMax')}
            status = 200
            if endpoint not in ('whoami', 'control'):
                status = 503
                reply = dict(ok=False, error='server_error', message='upload lane paused')
            elif refuse_result:
                status = 400
                reply.update(ok=False, error='version_mismatch', message='recording stub refuses this range')
            elif endpoint == 'whoami':
                reply.update(ok=True, app=app)
            elif config['phase'] == 'server-error':
                status = 503
                reply.update(ok=False, error='server_error', message='control temporarily unavailable')
            else:
                commands = []
                command = config.get('command')
                sent = directory / 'command-sent'
                if command and not sent.exists():
                    sent.write_text(command['id'])
                    commands.append(command)
                reply.update(cmds=commands, live=None, pollMs=500, want={})
            if endpoint == 'control':
                with (directory / 'control.jsonl').open('a') as f:
                    f.write(json.dumps(request) + '\n')
            with (directory / 'wire.jsonl').open('a') as f:
                f.write(json.dumps(dict(endpoint=endpoint, request=request, status=status,
                                       phase=config['phase'], reply=reply, monotonic=monotonic)) + '\n')
        body = json.dumps(reply).encode()
        self.send_response(status)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)
class Server(http.server.ThreadingHTTPServer):
    def server_bind(self):
        for name in ('SO_REUSEADDR', 'SO_REUSEPORT'):
            if hasattr(socket, name):
                self.socket.setsockopt(socket.SOL_SOCKET, getattr(socket, name), 1)
        super().server_bind()
server = Server(('127.0.0.1', int(port)), Handler)
(directory / 'stub-started').touch()
server.serve_forever()
PY
range_config() {  # phase, chosen number, min, max, refuse, optional command
    jq -n --arg phase "$1" --arg proto "$2" --arg lo "$3" --arg hi "$4" \
        --argjson refuse "$5" --argjson command "${6:-null}" \
        '{phase:$phase, proto:$proto, protoMin:$lo, protoMax:$hi, refuse:$refuse, command:$command}' \
        > "$CASE/range.next" && mv "$CASE/range.next" "$CASE/range.json"
}
start_range_stub() {
    rm -f "$CASE/stub-started"
    python3 -I "$CASE/range-server.py" "$PORT" "$CASE" "$APP" >> "$CASE/stub.log" 2>&1 &
    SERVE_PID=$!; ab_track_pid "$SERVE_PID"
    require 'h. replacement process started' ab_wait_until 5 test -f "$CASE/stub-started"
}
wire_has() { jq -es "$1" "$CASE/wire.jsonl" >/dev/null 2>&1; }
range_config initial "$NEXT2" "$AB_PROTO" "$NEXT2" false
start_range_stub
require 'h. range stub ready' ab_wait_until 15 server_ready
start_venue "$BIN" "$AB_PROTO-$NEXT2"
H_VENUE_PID=$START_PID H_APP_PID=$(cat "$APP_PIDFILE")
check 'h. first request uses protoMin' wire_has \
    ".[0].request | .proto == \"$AB_PROTO\" and .protoMin == \"$AB_PROTO\" and .protoMax == \"$NEXT2\""
require 'h. later control uses the first chosen number' ab_wait_until 15 wire_has \
    "any(.[]; .endpoint == \"control\" and .phase == \"initial\" and .request.proto == \"$NEXT2\")"
range_config changed "$NEXT" "$AB_PROTO" "$NEXT2" false
require 'h. control follows a different chosen number' ab_wait_until 15 wire_has \
    "any(.[]; .endpoint == \"control\" and .phase == \"changed\" and .request.proto == \"$NEXT\")"
range_config server-error "$NEXT2" "$AB_PROTO" "$NEXT2" false
require 'h. control follows the number chosen by a 503 reply' ab_wait_until 20 wire_has \
    "any(.[]; .endpoint == \"control\" and .phase == \"server-error\" and .status == 503 and .request.proto == \"$NEXT2\")"
range_config restored "$NEXT" "$AB_PROTO" "$NEXT2" false
require 'h. control returns to the command phase number' ab_wait_until 20 wire_has \
    "any(.[]; .endpoint == \"control\" and .phase == \"restored\" and .request.proto == \"$NEXT\")"
SLOW_COMMAND='{"id":"range-slow-once","action":"call","tool":"proto_slow","args":{},"reply":true}'
range_config command "$NEXT" "$AB_PROTO" "$NEXT2" false "$SLOW_COMMAND"
require 'h. slow tool started' ab_wait_until 15 test -s "$APP_SLOW_MARKER"
check 'h. command request uses the restored number' wire_has \
    "[.[] | select(.endpoint == \"control\" and .phase == \"command\")][0].request.proto == \"$NEXT\""
stop_serve
range_config refused "$PREV" "$PREV" "$PREV" true
start_range_stub
check 'h. disjoint replacement starts before result is ready' test ! -e "$APP_SLOW_MARKER.done"
require 'h. disjoint replacement ready' ab_wait_until 15 server_ready
touch "$APP_SLOW_RELEASE"
require 'h. pending result reaches the refusing server' ab_wait_until 20 wire_has \
    'any(.[]; .endpoint == "control" and .status == 400 and any(.request.results[]?; .id == "range-slow-once"))'
require 'h. venue processed the refusal' ab_wait_until 5 grep -qF "$MISMATCH" "$CASE/venue.log"
stop_serve
range_config recovered "$NEXT" "$AB_PROTO" "$NEXT" false
start_range_stub
require 'h. overlapping replacement ready' ab_wait_until 15 server_ready
require 'h. same result id resent after refusal' ab_wait_until 90 wire_has \
    'any(.[]; .endpoint == "control" and .phase == "recovered" and any(.request.results[]?; .id == "range-slow-once"))'
check 'h. result retained intact, reset to protoMin, then taken after the retry delay' python3 -I - "$CASE" "$AB_PROTO" <<'PY'
import json, pathlib, sys
directory = pathlib.Path(sys.argv[1])
rows = [json.loads(line) for line in (directory / 'wire.jsonl').read_text().splitlines()]
controls = [r for r in rows if r['endpoint'] == 'control']
refused = [r for r in controls if r['status'] == 400]
recovered = [r for r in controls if r['phase'] == 'recovered']
assert len(refused) == 1, refused
following = controls[controls.index(refused[0]) + 1:]
assert following, controls
assert following[0]['monotonic'] - refused[0]['monotonic'] >= 55, (refused[0], following[0])
assert recovered and recovered[0]['request']['proto'] == sys.argv[2], recovered
def result(row):
    return next(r for r in row['request']['results'] if r['id'] == 'range-slow-once')
before, after = result(refused[0]), result(recovered[0])
assert before == after and after['ok'] is True, (before, after)
assert 'proto-slow-result' in json.dumps(after['result']), after
assert recovered[0]['status'] == 200, recovered[0]
assert (directory / 'slow-ran').read_text().splitlines() == ['ran']
assert sum(len(r['reply'].get('cmds', [])) for r in controls) == 1
assert len((directory / 'control.jsonl').read_text().splitlines()) == len(controls)
PY
check 'h. accepted result is removed from later polls' ab_wait_until 15 wire_has \
    'any(.[]; .endpoint == "control" and .phase == "recovered" and .request.results == [])'
check 'h. venue and app survived all replacements' \
    eval '[ "$START_PID" = "$H_VENUE_PID" ] && [ "$(cat "$APP_PIDFILE")" = "$H_APP_PID" ] && supervised'
stop_venue; stop_serve

log 'h. real serve shrinks its range while the venue keeps running'
new_case h-real
start_serve "$SBIN" "$AB_PROTO-$NEXT2"
start_venue "$BIN" "$AB_PROTO-$NEXT2"
connected "$NEXT2" "$(range_text "$AB_PROTO" "$NEXT2")" "$(range_text "$AB_PROTO" "$NEXT2")"
H_VENUE_PID=$START_PID H_APP_PID=$(cat "$APP_PIDFILE")
stop_serve
start_serve "$SBIN" "$AB_PROTO-$NEXT"
require 'h. real downgrade refuses the previously negotiated number' \
    ab_wait_until 30 grep -qF "wrote this request in protocol $NEXT2" "$CASE/venue.log"
check 'h. real downgrade names the rejected number in both logs' \
    refusal_text "$(range_text "$AB_PROTO" "$NEXT2") and wrote this request in protocol $NEXT2" \
    "$(range_text "$AB_PROTO" "$NEXT")" 'Upgrade AnchorBolt on the fleet server.'
check 'h. real downgrade negotiates again without a venue restart' \
    ab_wait_until 90 negotiated "$NEXT" "$(range_text "$AB_PROTO" "$NEXT2")" "$(range_text "$AB_PROTO" "$NEXT")"
check 'h. real downgrade reports recovery' ab_wait_until 10 grep -qF "$RECOVERED" "$CASE/venue.log"
check 'h. real downgrade snapshot' python3 -I "$HERE/proto-spool-check.py" snapshot "$FLOG" "$CASE/recovered.json"
check 'h. real downgrade delivers every captured record and line exactly once' \
    ab_wait_until 90 python3 -I "$HERE/proto-spool-check.py" verify "$DATA/apps/$APP" "$CASE/recovered.json"
check 'h. real downgrade refusal logged once by venue' test "$(grep -cF "$MISMATCH" "$CASE/venue.log")" = 1
check 'h. real downgrade refusal logged once by serve' \
    test "$(grep -cF "wrote this request in protocol $NEXT2" "$CASE/serve.log")" = 1
check 'h. real downgrade keeps venue and app running' \
    eval '[ "$START_PID" = "$H_VENUE_PID" ] && [ "$(cat "$APP_PIDFILE")" = "$H_APP_PID" ] && supervised'
check 'h. real downgrade dashboard live' ab_wait_until 15 live
stop_venue; stop_serve

log 'i. a mismatch does not consume a real pairing code'
new_case i
start_serve "$SBIN" "$DEFAULT"
require 'i. mint pairing code in open mode' curl -sf --max-time 5 \
    -H 'Content-Type: application/json' -d '{"app":"range-paired"}' \
    -o "$CASE/code.json" "$URL/api/admin/pair-code"
require 'i. pairing code returned' jq -e '.code | type == "string" and length > 0' "$CASE/code.json"
jq --arg n "$NEXT" '{code, proto:$n, protoMin:$n, protoMax:$n}' "$CASE/code.json" > "$CASE/pair.json"
CODE=$(curl -sS --max-time 5 -o "$CASE/refused-pair.json" -w '%{http_code}' \
    -H 'Content-Type: application/json' --data-binary @"$CASE/pair.json" "$URL/api/v/pair")
check 'i. disjoint pair returns 400 version_mismatch' \
    eval '[ "$CODE" = 400 ] && jq -e '\''.error == "version_mismatch" and .ok == false'\'' "$CASE/refused-pair.json"'
jq --argjson protocol "{$AB_PROTO_JSON}" '{code} + $protocol' "$CASE/code.json" > "$CASE/pair.json"
CODE=$(curl -sS --max-time 5 -o "$CASE/paired.json" -w '%{http_code}' \
    -H 'Content-Type: application/json' --data-binary @"$CASE/pair.json" "$URL/api/v/pair")
check 'i. same code redeems with app and token' \
    eval '[ "$CODE" = 200 ] && jq -e '\''.ok == true and .app == "range-paired" and (.token | type == "string" and length > 0)'\'' "$CASE/paired.json"'
stop_serve

log 'j. bootstrap refusal log cap leaves room for authenticated apps'
new_case j
start_serve "$SBIN" "$DEFAULT"
check 'j. whoami and pair share 256 reports; app refusal is still logged' \
    python3 -I "$HERE/proto-range-check.py" refusal-log "$URL" "$APP" "$TOKEN" "$DATA" "$CASE/serve.log" "$AB_PROTO_MIN" "$AB_PROTO_MAX"
stop_serve
summary
[ "$FAILS" = 0 ]
