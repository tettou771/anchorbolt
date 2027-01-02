#!/usr/bin/env bash
# send-message smoke test (Linux/macOS): missing identities, live note/alert delivery,
# badges and notifications, cleaned UTF-8 text through JSONL/API/MCP, stdin and
# byte limits, message throttling and settlement, offline queue timestamps,
# inbox capacity, supervisor stop events outside the limit, and --no-disk refusal.
#
#   scripts/dev/send-message-smoke.sh <path to anchorbolt binary>
#
# Needs python3, curl, jq, and server/bin/anchorbolt-server (or its .app bundle,
# or ANCHORBOLT_SERVER).
# Everything lives under TMPDIR. Listeners bind 127.0.0.1; lib/ports.sh honors
# SMOKE_PORT / SMOKE_MCP_PORT / SMOKE_HOOK_PORT / SMOKE_NODISK_PORT and SMOKE_PORT_MIN/MAX.
# KEEP=1 preserves the temp directory and logs. Takes about two minutes.
set -u
set -o pipefail

BIN=${1:-}
if [ "$#" -ne 1 ] || [ ! -x "$BIN" ]; then
    echo "usage: scripts/dev/send-message-smoke.sh <path to anchorbolt binary>" >&2
    exit 2
fi
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        echo 'SKIP: send-message-smoke.sh needs Linux/macOS (its fake app is a shebang script)'
        exit 0
        ;;
esac
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
SDIR=$(cd "$(dirname "$0")" && pwd)
source "$SDIR/lib/portable.sh"
SBIN=${ANCHORBOLT_SERVER:-$(ab_bin "$(cd "$SDIR/../.." && pwd)/server" anchorbolt-server)}
if [ ! -x "$SBIN" ]; then
    echo "no $SBIN: build server/ first, or set ANCHORBOLT_SERVER" >&2
    exit 2
fi
SBIN=$(cd "$(dirname "$SBIN")" && pwd)/$(basename "$SBIN")
for t in python3 curl jq; do
    command -v "$t" >/dev/null || { echo "needs $t" >&2; exit 2; }
done

# shellcheck source=lib/ports.sh
source "$SDIR/lib/ports.sh"
pick_port PORT MCP_PORT HOOK_PORT NODISK_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-msgsmoke.XXXXXX") || exit 1
T=$(cd "$T" && pwd)
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
export ANCHORBOLT_TEST_RD_ROOT=$T/no-rdesk
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME" "$ANCHORBOLT_TEST_RD_ROOT" "$T/app" "$T/no-app"
DATA=$T/data
VLOG=$T/venue-logs
FLOG=$(ab_log_folder "$VLOG" "$T/app/smokeapp")
URL=http://127.0.0.1:$PORT
SERVE_PID= START_PID= HOOK_PID= NODISK_PID= INBOX= NODISK_DIR=
FAILS=0
RESULTS=()

log() { echo "[$(date +%H:%M:%S)] $*"; }
result() {
    RESULTS+=("$1 $2"); log "$1 $2"
    # PASS and SKIP are both non-failures.
    [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
    return 0
}
summary() {
    printf '\n--- send-message smoke ---\n'
    printf '%s\n' ${RESULTS[@]+"${RESULTS[@]}"}
    echo "${#RESULTS[@]} checks, $FAILS failed"
    [ "$FAILS" -eq 0 ]
}
fatal() { result FAIL "$*"; summary; exit 1; }

# Every wait has a deadline; predicates must also bound their own I/O.
await() { ab_wait_until "$@"; }
elapsed() { [ "$SECONDS" -ge "$1" ]; }
# SECONDS is integral: add one so the requested quiet period is never short.
quiet_for() { await "$(($1 + 3))" elapsed "$((SECONDS + $1 + 1))"; }
exited() { ! kill -0 "$1" 2>/dev/null; }

kill_app() {
    local app
    # The app was launched by our supervisor. On a failed/hard stop, check
    # its command line before using its pidfile (never kill a recycled PID).
    app=$(cat "$1" 2>/dev/null) || app=
    if [[ "$app" =~ ^[0-9]+$ ]] && python3 -I - "$app" "$2" "$(ab_os)" <<'PY'
import pathlib, subprocess, sys
try:
    if sys.argv[3] == 'macos':
        line = subprocess.check_output(['ps', '-ww', '-o', 'command=', '-p', sys.argv[1]])
        sys.exit(0 if sys.argv[2].encode() in line else 1)
    args = pathlib.Path('/proc', sys.argv[1], 'cmdline').read_bytes().split(b'\0')
    sys.exit(0 if sys.argv[2].encode() in args else 1)
except (OSError, subprocess.SubprocessError):
    sys.exit(1)
PY
    then
        kill -KILL "$app" 2>/dev/null || true
    fi
}
cleanup() {
    local pid
    for pid in "$START_PID" "$NODISK_PID" "$SERVE_PID" "$HOOK_PID"; do
        [ -z "$pid" ] || kill -TERM "$pid" 2>/dev/null
    done
    for pid in "$START_PID" "$NODISK_PID" "$SERVE_PID" "$HOOK_PID"; do
        if [ -n "$pid" ]; then
            await 5 exited "$pid" || kill -KILL "$pid" 2>/dev/null
            wait "$pid" 2>/dev/null || true
        fi
    done
    kill_app "$T/app.pid" "$T/app/smokeapp"
    kill_app "$T/nodisk.pid" "$T/nodisk/smokeapp"
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

STATE_DIR=$("$BIN" where | awk '/^anchorbolt state directory:$/ { if (getline > 0 && /^  /) print substr($0, 3); exit }')
case "$STATE_DIR" in
    /*) ;;
    *) echo 'anchorbolt where did not return an absolute state directory' >&2; exit 2 ;;
esac

# records-smoke's fake app, without screenshots or app-generated alerts.
cat > "$T/app/smokeapp" <<'PY'
#!/usr/bin/env -S python3 -I
import http.server, json, os, threading, time
port = int(os.environ['TRUSSC_MCP_PORT'])
logf = os.environ['TRUSSC_LOG_FILE']
with open(os.environ['APP_PIDFILE'], 'w') as f:
    f.write(str(os.getpid()))
t0 = time.time()
def logger():
    i = 0
    while True:
        i += 1
        with open(logf, 'a') as f:
            f.write('line %d\n' % i)
        time.sleep(0.1)
if logf:
    threading.Thread(target=logger, daemon=True).start()
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args): pass
    def do_POST(self):
        req = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        if req.get('method') == 'tools/list':
            res = {'tools': [{'name': 'tc_get_health'}]}
        elif req.get('params', {}).get('name') == 'tc_get_health':
            res = {'content': [{'type': 'text', 'text': json.dumps({
                'pid': os.getpid(), 'fps': 60, 'width': 640, 'height': 480,
                'uptimeSec': time.time() - t0, 'now': time.time()})}]}
        else:
            res = {'content': [{'type': 'text', 'text': '{}'}]}
        body = json.dumps({'jsonrpc': '2.0', 'id': req.get('id'), 'result': res}).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)
http.server.HTTPServer(('127.0.0.1', port), H).serve_forever()
PY
chmod +x "$T/app/smokeapp"
export APP_PIDFILE=$T/app.pid

cat > "$T/hook.py" <<'PY'
import http.server, sys
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args): pass
    def do_GET(self):
        self.send_response(200); self.end_headers()
    def do_POST(self):
        body = self.rfile.read(int(self.headers.get('Content-Length', 0)))
        with open(sys.argv[2], 'ab') as f:
            f.write(body.replace(b'\n', b' ') + b'\n')
        self.send_response(200); self.end_headers()
http.server.HTTPServer(('127.0.0.1', int(sys.argv[1])), H).serve_forever()
PY

# Small read-only probes: discover the hashed identity instead of duplicating
# pairTokenFile's path hash; compare the live spool with the durable recpos.
cat > "$T/probe.py" <<'PY'
import datetime, glob, json, pathlib, sys, time
state, root, folder, mode, *args = sys.argv[1:]
state = pathlib.Path(state)
root = pathlib.Path(root)
def rows():
    out = []
    for name in sorted(glob.glob(str(root / 'data/apps/smoke/alert-*.jsonl'))):
        with open(name, encoding='utf-8') as f:
            out.extend(json.loads(line) for line in f if line.strip())
    return out
try:
    if mode == 'identity':
        matches = []
        for p in state.rglob('anchorbolt.token.json'):
            j = json.loads(p.read_text())
            if j.get('id') == 'smoke' and j.get('path') == str(root / 'app/smokeapp'):
                matches.append(p.parent / 'inbox')
        assert len(matches) == 1
        print(matches[0])
    elif mode == 'nodisk-identity':
        # A local-only start creates the lock directory, but no token file.
        matches = [p.parent for p in state.rglob('supervisor.lock')
                   if p.read_text().strip() == args[0]]
        assert len(matches) == 1
        print(matches[0])
    elif mode == 'marker':
        j = json.loads((pathlib.Path(args[0]) / '.supervisor').read_text())
        age = time.time() * 1000 - j['at']
        assert j['pid'] == int(args[1]) and -15000 <= age <= 15000
    elif mode == 'stale':
        p = pathlib.Path(args[0]) / '.supervisor'
        assert not p.exists() or time.time() * 1000 - json.loads(p.read_text())['at'] > 15000
    elif mode == 'rows':
        print(json.dumps(rows(), ensure_ascii=False))
    elif mode == 'target':
        segs = sorted((pathlib.Path(folder) / 'spool').glob('rec-*.jsonl'))
        assert segs
        last = 0
        for seg in reversed(segs):
            # Snapshot complete records only; the producer may be appending
            # a line or may just have opened a new, still-empty segment.
            for line in seg.read_bytes().splitlines(keepends=True):
                if line.endswith(b'\n'):
                    last = max(last, json.loads(line)['seq'])
            if last:
                break
        assert last > 0
        print(last)
    elif mode == 'settled':
        last = int(args[0])
        have = json.loads((root / 'data/apps/smoke/recpos.json').read_text())['have']
        assert last > 0 and len(have) == 1 and have[0][0] == 1 and have[0][1] >= last
    elif mode == 'queued-made':
        messages = [json.loads(p.read_text()) for p in pathlib.Path(args[0]).glob('msg-*.json')]
        matches = [m for m in messages if m.get('text') == 'queued one']
        assert len(matches) == 1
        print(matches[0]['at'] / 1000)
    elif mode == 'queued-time':
        matches = [r for r in rows() if r.get('text') == 'queued one']
        assert len(matches) == 1
        before, after, made, restarted = map(float, args)
        at = datetime.datetime.strptime(matches[0]['at'], '%Y-%m-%dT%H:%M:%S').timestamp()
        assert before - 1 <= made <= after + 1
        assert abs(at - made) <= 3 and restarted - at >= 4
    elif mode == 'count-inbox':
        print(sum(p.is_file() for p in pathlib.Path(args[0]).glob('msg-*.json')))
    else:
        raise ValueError('unknown probe: ' + mode)
except (AssertionError, OSError, ValueError, KeyError, TypeError, IndexError) as e:
    print('probe %s not ready: %s' % (mode, e), file=sys.stderr)
    sys.exit(1)
PY
probe() { python3 -I "$T/probe.py" "$STATE_DIR" "$T" "$FLOG" "$@"; }
records_settled() {
    local target
    target=$(probe target) || return 1
    await 45 probe settled "$target"
}
http() { curl --noproxy '*' -fsS --connect-timeout 1 --max-time 3 "$@"; }
api() { http "$URL$1"; }
sm() { "$BIN" send-message -p "$T/app/smokeapp" "$@"; }
send() { sm "$@" > "$T/message.out" 2> "$T/message.err"; }
mcp_call() {
    http -X POST -H 'Content-Type: application/json' \
        -d "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"$1\",\"arguments\":$2}}" "$URL/mcp"
}
disk_has() {
    probe rows | jq -e --arg text "$1" --arg event "${2:-note}" \
        '[.[] | select(.text == $text and .event == $event and .origin == "cli")] | length == 1' >/dev/null
}
api_has() {
    api /api/alert/smoke | jq -e --arg text "$1" --arg event "${2:-note}" \
        '[.alerts[] | select(.text == $text and .event == $event and .origin == "cli")] | length == 1' >/dev/null
}
stored() { disk_has "$@" && api_has "$@"; }
badge() { api /api/apps | jq -er '.[] | select(.id == "smoke") | .alerts'; }
notified() { grep -Fq -- "$1" "$T/notify.jsonl"; }
venue_has() { grep -Fq -- "$1" "$FLOG"/anchorbolt-*.log; }
# Every start prints "commands refused here: ..."; any other "refused" is an upload the server refused.
venue_upload_refused() { cat "$FLOG"/anchorbolt-*.log | grep -vF 'commands refused here: ' | grep -Fq refused; }
supervisor_ready() {
    INBOX=$(probe identity 2>/dev/null) && probe marker "$INBOX" "$START_PID" 2>/dev/null
}
app_ready() {
    local pid
    pid=$(cat "$T/app.pid" 2>/dev/null) || return 1
    [[ "$pid" =~ ^[0-9]+$ ]] || return 1
    api /api/apps | jq -e --argjson pid "$pid" \
        '.[] | select(.id == "smoke") | .live == true and .health.app.fps == 60 and .health.app.pid == $pid' >/dev/null
}
start_venue() {
    rm -f "$T/app.pid"
    "$BIN" start -p "$T/app/smokeapp" --server "$URL" --token "$TOKEN" \
        --thumb-interval 0 --watchdog-timeout 3 --port "$MCP_PORT" \
        --log-dir "$VLOG" >> "$T/start.log" 2>&1 &
    START_PID=$!
}
stop_venue() {
    local rc
    [ -n "$START_PID" ] && kill -TERM "$START_PID" 2>/dev/null || return 1
    await 45 exited "$START_PID" || return 1
    wait "$START_PID"; rc=$?
    START_PID=
    [ "$rc" -eq 0 ]
}
no_summary() {
    probe rows | jq -e '[.[] | select(.origin == "server" and (.text | contains("messages not shown")))] | length == 0' >/dev/null
}
has_summary() {
    probe rows | jq -e '[.[] | select(.origin == "server" and (.text | contains("messages not shown")))] | length > 0' >/dev/null
}
cli_count() { probe rows | jq '[.[] | select(.origin == "cli")] | length'; }

log "temp dir $T, serve port $PORT"
"$BIN" send-message -p "$T/no-app" x > "$T/no-app.out" 2> "$T/no-app.err"; RC=$?
[ "$RC" -eq 2 ] && result PASS '1a. no app exits 2' || result FAIL "1a. no app exits $RC, expected 2"
send x; RC=$?
[ "$RC" -eq 2 ] && result PASS '1b. app before first start exits 2' || result FAIL "1b. unpaired app exits $RC, expected 2"

for flag in -p --path; do
    "$BIN" send-message "$flag" '' x > "$T/empty.out" 2> "$T/empty.err"; RC=$?
    if [ "$RC" -eq 1 ] && [ "$(cat "$T/empty.err")" = "anchorbolt send-message: $flag needs a value" ]; then
        result PASS "1c. empty $flag exits 1"
    else
        result FAIL "1c. empty $flag exits $RC, expected 1, or another message"
    fi
done
mkdir -p "$T/dot/bin" && cp "$T/app/smokeapp" "$T/dot/bin/dot" || fatal '1d. cannot create the app folder'
(cd "$T/dot" && "$BIN" send-message x > /dev/null 2> "$T/dot-none.err"); RC=$?
for dot in . ./; do
    (cd "$T/dot" && "$BIN" send-message -p "$dot" x > /dev/null 2> "$T/dot.err"); DOT_RC=$?
    if [ "$DOT_RC" -eq 2 ] && [ "$RC" -eq 2 ] && grep -q 'no anchorbolt identity for .*/dot/bin/dot;' "$T/dot.err" &&
       cmp -s "$T/dot.err" "$T/dot-none.err"; then
        result PASS "1d. -p $dot finds the app that is found without -p"
    else
        result FAIL "1d. -p $dot finds another app than no -p (exit $DOT_RC and $RC)"
    fi
done

# start in the app's folder, without -p and with -p .: the same app and the same state directory,
# and send-message finds that start. An app is found as the only .app in bin, by the name in the
# build cache, or as the config's "app" next to one of the folder's name.
mkdir -p "$T/single/bin/N.app/Contents/MacOS" "$T/cached/bin" "$T/cached/build-linux" "$T/two/bin"
cp "$T/app/smokeapp" "$T/single/bin/N.app/Contents/MacOS/N"
cp "$T/app/smokeapp" "$T/cached/bin/player"
echo 'TC_APP_OUTPUT_NAME:INTERNAL=player' > "$T/cached/build-linux/CMakeCache.txt"
cp "$T/app/smokeapp" "$T/two/bin/two"
cp "$T/app/smokeapp" "$T/two/bin/player"
echo '{"app":"bin/player"}' > "$T/two/anchorbolt.json"
state_dirs() { ls "$STATE_DIR" 2>/dev/null | grep -E -- '-[0-9a-f]{16}$' | sort; }
local_ready() { grep -Fq "supervising $LOCAL_APP (" "$T/start-local.log" && [ -s "$T/app.pid" ]; }
for layout in single/bin/N.app/Contents/MacOS/N cached/bin/player two/bin/player; do
    folder=$T/${layout%%/*} LOCAL_APP=$(cd "$T" && pwd -P)/$layout
    for start_path in '' . ./; do
        rm -f "$T/app.pid"
        : > "$T/start-local.log"
        before=$(state_dirs)
        (cd "$folder" && exec "$BIN" start ${start_path:+-p "$start_path"} --no-server --port "$NODISK_PORT" \
            --log-dir "$T/local-logs") > "$T/start-local.log" 2>&1 &
        NODISK_PID=$!
        name="1e. ${layout%%/*}: start ${start_path:+-p }${start_path:-without -p}"
        await 45 local_ready && result PASS "$name runs $layout" || result FAIL "$name does not run $layout"
        new=$(comm -13 <(printf '%s\n' "$before") <(state_dirs) | wc -l | tr -d ' ')
        # The first start makes the state directory, the others use it.
        [ "$new" = "$([ -n "$start_path" ] && echo 0 || echo 1)" ] && result PASS "$name: its state directory" ||
            result FAIL "$name: $new new state directories"
        for args in '' '-p .' '--path ./'; do
            # shellcheck disable=SC2086
            (cd "$folder" && "$BIN" send-message $args x > /dev/null 2> "$T/local.err"); RC=$?
            # 5: it found that start, which has no fleet server.
            [ "$RC" -eq 5 ] && result PASS "$name: send-message ${args:-without -p} finds it" ||
                result FAIL "$name: send-message ${args:-without -p} exits $RC, expected 5"
        done
        kill -TERM "$NODISK_PID" 2>/dev/null
        await 45 exited "$NODISK_PID" || fatal "$name: does not stop"
        wait "$NODISK_PID"
        NODISK_PID=
        kill_app "$T/app.pid" "$LOCAL_APP"
    done
done
rm -f "$T/app.pid"

TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] || fatal 'setup: token minting failed'
printf '[{"url":"http://127.0.0.1:%s/hook"}]\n' "$HOOK_PORT" > "$DATA/config/notify.json"
: > "$T/notify.jsonl"
python3 -I "$T/hook.py" "$HOOK_PORT" "$T/notify.jsonl" > "$T/hook.log" 2>&1 &
HOOK_PID=$!
await 45 http "http://127.0.0.1:$HOOK_PORT/" >/dev/null 2>&1 || fatal 'setup: hook did not start'
ANCHORBOLT_TEST_MSG_WINDOW_SEC=10 "$SBIN" serve --open --data "$DATA" --port "$PORT" \
    --bind 127.0.0.1 --remote-desktop-links off --messages-per-min 5 >> "$T/serve.log" 2>&1 &
SERVE_PID=$!
await 45 api /api/apps >/dev/null 2>&1 || fatal 'setup: server did not start'
start_venue
await 45 supervisor_ready || fatal 'setup: identity/fresh supervisor marker missing'
await 45 app_ready >/dev/null 2>&1 || fatal 'setup: app did not become healthy'
BASE_BADGE=$(badge) || fatal 'setup: missing badge'

note_ready() {
    stored 'hello note' && [ "$(badge)" = "$BASE_BADGE" ] && venue_has '[send-message] note: hello note'
}
if send 'hello note' && grep -q '^sent to ' "$T/message.out" && await 45 note_ready && ! notified 'hello note'; then
    result PASS '2. live note stored/logged with cli origin; badge unchanged and no hook'
else
    result FAIL '2. live note delivery, badge, log or notification'
fi
alert_ready() {
    stored 'hello alert' alert && [ "$(badge)" = "$((BASE_BADGE + 1))" ] && notified 'send-message: hello alert'
}
if send --alert 'hello alert' && await 45 alert_ready; then
    result PASS '3. alert stored with cli origin, badge +1 and hook delivered'
else
    result FAIL '3. alert delivery, badge or notification'
fi

TEXT='line one line two 日本語 ✓'
roundtrip_ready() {
    stored "$TEXT" || return 1
    mcp_call get_events '{"app":"smoke","limit":100}' > "$T/mcp.json" || return 1
    jq -er '.result.content[] | select(.type == "text") | .text' "$T/mcp.json" > "$T/mcp.txt" || return 1
    grep -Eq '^.+ \[note, send-message\] line one line two 日本語 ✓$' "$T/mcp.txt" &&
        ! grep -q '^line two' "$T/mcp.txt"
}
if send $'line one\nline two\t日本語 ✓' && await 45 roundtrip_ready; then
    result PASS '4a. cleaned UTF-8 text exact in JSONL/API and one MCP event line'
else
    result FAIL '4a. cleaned UTF-8 JSONL/API/MCP round-trip'
fi
if printf 'from\nstdin ✓\n' | sm - > "$T/stdin.out" 2> "$T/stdin.err" && await 45 stored 'from stdin ✓'; then
    result PASS '4b. stdin cleaned to from stdin ✓'
else
    result FAIL '4b. stdin delivery'
fi
if send -- '-dash text' && await 45 stored '-dash text'; then
    result PASS '4c. -- preserves leading dash text'
else
    result FAIL '4c. leading dash delivery'
fi

# Five successful messages so far. Wait from confirmed storage, not CLI time:
# admission uses server receipt time. A sixth in this window would be limited.
records_settled || fatal '4. precondition: records did not settle within 45 s before byte-limit checks'
BEFORE=$(cli_count) || fatal '4. cannot read stored message count'
LONG=$(python3 -I -c 'print("x" * 1001)')
send "$LONG"; LONG_RC=$?
LONG_INBOX=$(probe count-inbox "$INBOX")
send; RC=$?
[ "$RC" -eq 1 ] && result PASS '4e. no text exits 1' || result FAIL "4e. no text exits $RC, expected 1"
log '4f. allowing the first five-message window to expire'
quiet_for 11
# Check again after polling/delivery had time to expose any erroneous write.
if [ "$LONG_RC" -eq 4 ] && [ "$LONG_INBOX" = 0 ] &&
        [ "$(cli_count)" = "$BEFORE" ] && [ "$(probe count-inbox "$INBOX")" = 0 ]; then
    result PASS '4d. 1001 ASCII bytes exit 4 with no queued/stored message'
else
    result FAIL '4d. overlong text exit or side effects'
fi
EXACT=${LONG:0:1000}
if send "$EXACT" && await 45 stored "$EXACT"; then
    result PASS '4f. exactly 1000 ASCII bytes accepted and stored'
else
    result FAIL '4f. exactly 1000 bytes rejected or not stored'
fi

# There should be no earlier summary. Give the 10 s window and watcher time
# to close; stop waiting early only if a summary actually appears (a failure).
log '5. waiting for the previous message window and summary watcher'
records_settled || fatal '5. precondition: earlier records did not settle within 45 s'
QUIET_START=$SECONDS
quiet_for 11
REMAIN=$((25 - (SECONDS - QUIET_START)))
if [ "$REMAIN" -gt 0 ]; then await "$REMAIN" has_summary >/dev/null 2>&1 || true; fi
no_summary && result PASS '5a. no summary before burst' || result FAIL '5a. unexpected pre-burst summary'

# The burst must reach the server inside one message window (10 s here),
# which opens at the server's receipt of its first message: the first five
# are stored, the other seven counted into one summary. start drains the
# inbox once per poll (1 s with --watchdog-timeout 3) and then ships the
# records, so the last message reaches the server up to about 1 s after it
# was written, plus the push latency. BURST_MAX_SEC leaves 1 s for the poll
# and 2 s for that latency on a loaded host; a slower burst could spill
# into a second window, so it is a precondition failure, not a result.
BURST_WINDOW_SEC=10
BURST_MAX_SEC=7
BURST_OK=1
BURST_START=$(python3 -I -c 'import time; print(time.time())')   # monotonic() is per process on some Pythons
for i in 1 2 3 4 5; do send "burst n$i" || BURST_OK=0; sleep 0.05; done
for i in 1 2 3 4; do send --alert "burst a$i" || BURST_OK=0; sleep 0.05; done
for i in 6 7 8; do send "burst n$i" || BURST_OK=0; sleep 0.05; done
BURST_SEC=$(python3 -I -c 'import sys, time; print("%.3f" % (time.time() - float(sys.argv[1])))' "$BURST_START")
log "5b. burst took ${BURST_SEC}s (at most ${BURST_MAX_SEC} s to fit the ${BURST_WINDOW_SEC} s window)"
SUMMARY='7 messages not shown (limit 5/min): 4 alert, 3 note'
burst_rows() {
    jq -e --arg summary "$SUMMARY" '
        [.[] | select(.text | startswith("burst "))] as $b |
        [.[] | select(.origin == "server" and (.text | contains("messages not shown")))] as $s |
        ($b | length) == 5 and
        ([$b[].text] | sort) == ["burst n1","burst n2","burst n3","burst n4","burst n5"] and
        all($b[]; .event == "note" and .origin == "cli") and
        ($s | length) == 1 and $s[0].event == "alert" and
        ($s[0].text | startswith($summary + "; received ")) and ($s[0].text | contains(", made "))' >/dev/null
}
burst_ready() {
    probe rows | burst_rows || return 1
    api /api/alert/smoke | jq '.alerts' | burst_rows || return 1
    notified "$SUMMARY" && probe settled "$BURST_TARGET" 2>/dev/null
}
if ! python3 -I -c 'import sys; sys.exit(0 if float(sys.argv[1]) <= float(sys.argv[2]) else 1)' "$BURST_SEC" "$BURST_MAX_SEC"; then
    result FAIL "5b: precondition: the burst took ${BURST_SEC}s, over ${BURST_MAX_SEC} s (it must reach the server inside the ${BURST_WINDOW_SEC} s window)"
elif ! BURST_TARGET=$(probe target); then
    result FAIL '5b: precondition: cannot read burst record target'
elif [ "$BURST_OK" -eq 1 ] && await 45 burst_ready &&
        ! grep -Eq 'burst a[1-4]' "$T/notify.jsonl" && ! venue_upload_refused; then
    result PASS '5b. five notes, one 7-message alert summary/hook, no suppressed hooks; all seqs settled, no refused'
else
    result FAIL '5b. burst rows, summary, hooks or record settlement'
fi
log '5c. leaving the burst quiet for 12 seconds'
quiet_for 12
if send 'after burst' && await 45 stored 'after burst' && probe rows | burst_rows; then
    result PASS '5c. after burst stored in fresh window; summary remains unique'
else
    result FAIL '5c. fresh-window delivery or duplicate summary'
fi

# The fresh window contains only 'after burst', leaving room for both notes.
ODD_MESSAGE=$INBOX/$'msg-0000000000001-1-ab\xffc.json'
ODD_FOREIGN=$INBOX/$'zz-odd\xff.txt'
python3 -I - "$ODD_MESSAGE" "$ODD_FOREIGN" <<'PY'
import errno, json, os, sys, time
# Only rejection of the first filename is a skip; later I/O errors fail.
try:
    foreign = open(sys.argv[2], 'w')
except OSError as e:
    if e.errno in (errno.EILSEQ, errno.EINVAL):
        sys.exit(77)
    raise
with foreign as f:
    f.write('foreign file\n')
old = time.time() - 600
os.utime(sys.argv[2], (old, old))
# Publish complete JSON atomically so the live drain cannot read a partial file.
tmp = sys.argv[1] + '.tmp'
with open(tmp, 'w') as f:
    json.dump({'v': 1, 'at': int(time.time() * 1000), 'level': 'note', 'text': 'odd name'}, f)
os.replace(tmp, sys.argv[1])
PY
ODD_RC=$?
odd_names_ready() {
    stored 'odd name' && stored 'after odd names' &&
        [ ! -e "$ODD_MESSAGE" ] && [ -f "$ODD_FOREIGN" ]
}
odd_name_logged_once() {
    python3 -I - "$FLOG" <<'PY'
import pathlib, sys
needle = '[send-message] leaving foreign inbox entry with invalid name zz-odd\ufffd.txt'
lines = [line for p in pathlib.Path(sys.argv[1]).glob('anchorbolt-*.log')
         for line in p.read_text(encoding='utf-8').splitlines() if needle in line]
sys.exit(0 if len(lines) == 1 else 1)
PY
}
if [ "$ODD_RC" -eq 77 ]; then
    result SKIP '5d. odd-name checks (this filesystem refuses non-UTF-8 file names)'
elif [ "$ODD_RC" -ne 0 ]; then
    fatal '5d. cannot create odd-name fixtures'
elif send 'after odd names' && await 45 odd_names_ready; then
    # Leave it through subsequent inbox polls to catch repeated warnings.
    quiet_for 6
    if [ -f "$ODD_FOREIGN" ] && odd_name_logged_once; then
        result PASS '5d. odd-name message and later CLI note stored; foreign file kept and logged once'
    else
        result FAIL '5d. foreign odd-name file removed or not logged exactly once'
    fi
else
    result FAIL '5d. odd names blocked CLI delivery or message drain'
fi
if [ "$ODD_RC" -eq 0 ]; then rm -f "$ODD_FOREIGN"; fi

STOP_BASE=$(api /api/alert/smoke | jq '[.alerts[] | select(.event == "stop")] | length') || fatal '6. cannot read stop baseline'
stop_venue || fatal '6. venue did not stop cleanly on SIGTERM'
STOPPED_AT=$SECONDS
first_stop_stored() {
    api /api/alert/smoke | jq -e --argjson before "$STOP_BASE" \
        '[.alerts[] | select(.event == "stop")] | length > $before' >/dev/null
}
if await 45 first_stop_stored; then
    result PASS '6a. clean SIGTERM stop event delivered'
else
    result FAIL '6a. clean stop event missing'
fi
# These are intentional age/offline intervals, awaited against deadlines.
await 18 elapsed "$((STOPPED_AT + 17))"
probe stale "$INBOX" || fatal '6. supervisor marker is still fresh after stop'
QUEUED_AT=$(python3 -I -c 'import time; print(time.time())')
send 'queued one'; RC=$?
QUEUED_END=$(python3 -I -c 'import time; print(time.time())')
QUEUED_MADE=$(probe queued-made "$INBOX") || fatal '6b. precondition: queued message timestamp missing'
QUEUED_OK=1
if [ "$RC" -ne 0 ] || ! grep -q 'queued' "$T/message.err"; then QUEUED_OK=0; fi
quiet_for 5
RESTARTED_AT=$(python3 -I -c 'import time; print(time.time())')
start_venue
queued_ready() {
    supervisor_ready && stored 'queued one' &&
        probe queued-time "$QUEUED_AT" "$QUEUED_END" "$QUEUED_MADE" "$RESTARTED_AT"
}
if await 45 queued_ready && [ "$QUEUED_OK" -eq 1 ]; then
    result PASS '6b. queued exit 0, stderr queued; original command time preserved across restart'
else
    result FAIL '6b. offline queue delivery or original timestamp'
fi

records_settled || fatal '7. precondition: queued records did not settle within 45 s'
await 45 app_ready >/dev/null 2>&1 || fatal '7. restarted app did not become healthy'
stop_venue || fatal '7. venue did not stop cleanly before inbox capacity test'
[ "$(probe count-inbox "$INBOX")" = 0 ] || fatal '7. inbox not empty before filling'
for ((i=0; i<200; i++)); do
    printf -v NAME 'msg-0000000000000-1-%04d.json' "$i"
    printf '{}\n' > "$INBOX/$NAME" || fatal '7. cannot fill inbox'
done
send x; RC=$?
COUNT=$(probe count-inbox "$INBOX")
if [ "$RC" -eq 3 ] && [ "$COUNT" = 200 ]; then
    result PASS '7. 200-file inbox exits 3 and stays at 200 files'
else
    result FAIL "7. full inbox exit $RC, files $COUNT (expected 3, 200)"
fi
# Remove exactly our fixtures, even when KEEP=1; never restart with them.
for ((i=0; i<200; i++)); do
    printf -v NAME 'msg-0000000000000-1-%04d.json' "$i"
    rm -f "$INBOX/$NAME"
done

regression_ready() {
    # Both clean stops (scenarios 6 and 7) are stored: supervisor events
    # bypass the message limit. (`up` is sent only after a restart, so a
    # clean launch adds none.)
    api /api/alert/smoke | jq -e --argjson before "$STOP_BASE" '
        ([.alerts[] | select(.event == "stop")] | length) >= ($before + 2)' >/dev/null
}
if await 45 regression_ready && ! notified 'hello note' && ! grep -Eq 'burst a[1-4]' "$T/notify.jsonl"; then
    result PASS '8. supervisor stop events survive limiting, including scenario 6 stop; no delayed note/suppressed hooks'
else
    result FAIL '8. supervisor event regression or delayed unwanted notification'
fi
mkdir -p "$T/nodisk" || fatal '9. cannot create second app directory'
cp "$T/app/smokeapp" "$T/nodisk/smokeapp" || fatal '9. cannot copy fake app'
APP_PIDFILE="$T/nodisk.pid" "$BIN" start -p "$T/nodisk/smokeapp" \
    --no-disk --no-server --watchdog-timeout 3 --port "$NODISK_PORT" > "$T/start-nodisk.log" 2>&1 &
NODISK_PID=$!
nodisk_ready() {
    NODISK_DIR=$(probe nodisk-identity "$NODISK_PID" 2>/dev/null) &&
        grep -Fq 'app launched (pid ' "$T/start-nodisk.log" && [ -s "$T/nodisk.pid" ]
}
await 45 nodisk_ready || fatal '9. no-disk supervisor did not launch app or create identity directory'
"$BIN" send-message -p "$T/nodisk/smokeapp" "nodisk" > "$T/nodisk.out" 2> "$T/nodisk.err"; RC=$?
if [ "$RC" -eq 6 ] && grep -Fq -- '--no-disk' "$T/nodisk.err" && [ ! -e "$NODISK_DIR/inbox" ]; then
    result PASS '9. no-disk start: send-message exits 6, explains --no-disk, and creates no inbox'
else
    result FAIL "9. no-disk refusal or inbox side effects (exit $RC, expected 6)"
fi
kill -TERM "$NODISK_PID" 2>/dev/null || fatal '9. cannot stop no-disk supervisor'
await 45 exited "$NODISK_PID" || fatal '9. no-disk supervisor did not stop'
wait "$NODISK_PID"; RC=$?
NODISK_PID=
kill_app "$T/nodisk.pid" "$T/nodisk/smokeapp"
[ "$RC" -eq 0 ] || fatal "9. no-disk supervisor exited $RC on SIGTERM"
summary
exit $?
