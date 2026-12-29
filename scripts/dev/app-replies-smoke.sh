#!/usr/bin/env bash
# Odd app MCP replies (Linux/macOS). Checks:
#   a. wrong health types, huge strings/integers, deep text and non-object
#      health still feed the watchdog; each problem is logged once per run
#   b. tools/list fails twice, then status and alerts start working; discovery
#      stops after the third attempt
#   c. multi-window tools work via tc_list_windows without IDs in the error;
#      health remembers its window, command screenshots work, one choice warning
#   d. older apps without tc_list_windows still use the error's window IDs
#   e. closing the remembered window restores plain calls and periodic thumbnails;
#      the app stays healthy without restarting, one window-gone warning
#   JSON from outside is limited in nesting depth; deeper input is treated as malformed.
#   f. exits just after health relaunch within 2.8 s with the default watchdog;
#      exit code 3 is still reported exactly once (the exit is flushed before
#      the relaunch, so this venue's directory is in memory on Linux, /dev/shm;
#      on a disk the limit is skipped)
#   g. 512-level array/object health reaches the server unchanged; a heartbeat
#      spooled while serve is down reaches history, followed by shallow health
#
#   scripts/dev/app-replies-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); binds 127.0.0.1 only.
# Needs python3, curl, jq. Takes about three minutes, allow five with readiness waits.
# SMOKE_PORT_MIN / SMOKE_PORT_MAX set the range (lib/ports.sh).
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
    command -v "$t" >/dev/null || { echo "needs $t" >&2; exit 2; }
done
source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT MCP_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-replies.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
export ANCHORBOLT_TEST_RD_ROOT=$T/no-rdesk
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME" "$ANCHORBOLT_TEST_RD_ROOT" "$T/app"
DATA=$T/data
URL=http://127.0.0.1:$PORT
SERVE_PID=
START_PID=
CASE=
FAILS=0
RESULTS=()

log() { echo "[$(date +%H:%M:%S)] $*"; }
result() {
    RESULTS+=("$1 $2"); log "$1 $2"
    [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
    return 0
}
check() {
    local what=$1; shift
    if "$@"; then result PASS "$what"; else result FAIL "$what"; fi
}
app_pid() { cat "$T/$CASE.pid" 2>/dev/null; }
stop_start() {
    if [ -n "$START_PID" ]; then
        kill -TERM "$START_PID" 2>/dev/null
        ab_wait_pid "$START_PID" 30 || kill -KILL "$START_PID" 2>/dev/null
        ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null
        START_PID=
    fi
    # Only children recorded by this fake app, including any watchdog restart.
    if [ -n "$CASE" ] && [ -f "$T/$CASE.pids" ]; then
        while read -r p; do
            ab_kill_pid TERM "$p"
            ab_wait_pid "$p" 10 || {
                result FAIL "precondition: app pid $p did not exit within 10 s before the next case"
                exit 1
            }
        done < "$T/$CASE.pids"
    fi
}
cleanup() {
    ab_cleanup_children || return 1
    ab_data_cleanup
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}

trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
ab_data_dir replies "$T/logs-f" || exit 2

cat > "$T/app/smokeapp" <<'APP'
#!/bin/sh
exec python3 -I "$APP_SCRIPT"
APP
chmod +x "$T/app/smokeapp"
cat > "$T/app.py" <<'PY'
import base64, http.server, json, os, sys, threading, time

sys.setrecursionlimit(10000)

case = os.environ["APP_CASE"]
lock = threading.Lock()
list_calls = 0
health_calls = 0
alert_sent = False
with open(os.environ["APP_PIDFILE"], "w") as f:
    f.write(str(os.getpid()))
import subprocess
with open(os.environ["AB_CHILDREN"], "a") as f:
    f.write("%d %s\n" % (os.getpid(), subprocess.check_output(["ps", "-o", "lstart=", "-p", str(os.getpid())], env=dict(os.environ, LC_ALL="C")).decode().strip()))
with open(os.environ["APP_PIDS"], "a") as f:
    f.write(str(os.getpid()) + "\n")
with open(os.environ["APP_PIDS"]) as f:
    run = len(f.readlines())

def text(value):
    return {"content": [{"type": "text", "text": json.dumps(value)}]}

class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    timeout = 3
    def log_message(self, *args): pass
    def do_POST(self):
        global list_calls, health_calls, alert_sent
        req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        method = req.get("method")
        params = req.get("params", {})
        name, args = params.get("name", ""), params.get("arguments", {})
        with open(os.environ["APP_MODE"]) as f:
            mode = f.read().strip()
        code, error = 200, None
        if method == "tools/list":
            with lock:
                list_calls += 1
                count = list_calls
            if case == "b" and count == 1:
                code = 500
                res = {}
            elif case == "b" and count == 2:
                error = {"code": -32603, "message": "try again"}
                res = {}
            else:
                names = ["tc_get_health"]
                if case == "b": names += ["tc_get_status", "tc_get_alerts"]
                if case in ("c", "d", "e"): names += ["tc_get_status", "tc_get_screenshot"]
                if case in ("c", "e"): names += ["tc_list_windows"]
                scoped = {"tc_get_health", "tc_get_status", "tc_get_screenshot"}
                res = {"tools": [{"name": n, "inputSchema": {"type": "object", "properties":
                        {"window": {"type": "integer"}} if case in ("c", "d", "e") and n in scoped else {}}}
                        for n in names]}
        elif name == "tc_list_windows":
            if case in ("c", "e"):
                windows = [{"id": 3, "title": "main", "width": 640, "height": 480, "occluded": False},
                           {"id": 7, "title": "other", "width": 640, "height": 480, "occluded": False}]
                if case == "e" and mode == "one": windows = windows[1:]
                res = text({"windows": windows})
            else:
                res = {}
                error = {"code": -32601, "message": "Tool not found"}
        elif case in ("c", "d", "e") and name in ("tc_get_health", "tc_get_status", "tc_get_screenshot") and args.get("window") not in (
                (None, 7) if case == "e" and mode == "one" else (4, 9) if case == "d" else (3, 7)):
            if case == "e" and mode == "one":
                res = text({"status": "error", "message": "no Window 3"})
            elif case in ("c", "e"):
                res = text({"status": "error", "message": "Specify a window ID"})
            else:
                res = {"content": [{"type": "text", "text": "Specify a window; available IDs: [4, 9]"}]}
            res["isError"] = True
        elif name == "tc_get_health":
            health = {"pid": os.getpid(), "fps": 60, "width": 640, "height": 480, "toolLevel": "ReadOnly"}
            if case == "a":
                if mode == "pid-string": health["pid"] = "wrong"
                elif mode == "fps-string": health["fps"] = "wrong"
                elif mode == "width-array": health["width"] = []
                elif mode == "level-number": health["toolLevel"] = 42
                elif mode == "pid-big": health["pid"] = 2**70
                elif mode == "version-big": health["version"] = "v" * (1024 * 1024)
                elif mode == "level-big": health["toolLevel"] = "a" * (1024 * 1024)
                elif mode == "array": health = []
                elif mode == "null": health = None
                elif mode == "string": health = "str"
            if mode in ("limit-array", "limit-object", "backlog-object"):
                value = mode
                # The health object plus 511 containers is exactly 512 levels.
                for _ in range(511):
                    value = [value] if mode.endswith("array") else {"x": value}
                health["deep"] = value
            res = text(health)
            if mode == "deep":
                res["content"][0]["text"] = json.dumps(health)[:-1] + ',"deep":' + '[' * 100000 + '0' + ']' * 100000 + '}'
            elif mode == "content-object": res = {"content": {"type": "text", "text": "{}"}}
        elif name == "tc_get_status":
            res = text({"values": [{"label": "x", "value": 1}], "images": []})
        elif name == "tc_get_alerts":
            with lock:
                alerts = [] if alert_sent else [{"text": "smoke-alert"}]
                alert_sent = True
            res = text({"alerts": alerts})
        elif name == "tc_get_screenshot":
            # Distinct bytes per call: the server stores no repeated thumbnail.
            shot = b"\xff\xd8smoke-shot-" + str(time.time()).encode() + b"\xff\xd9"
            res = {"content": [{"type": "image", "mimeType": "image/jpeg",
                                "data": base64.b64encode(shot).decode()},
                               {"type": "text", "text": json.dumps({"width": 64, "height": 48})}]}
        else:
            res = {}
            error = {"code": -32601, "message": "Tool not found"}
        doc = {"jsonrpc": "2.0", "id": req.get("id")}
        doc["error" if error else "result"] = error if error else res
        body = json.dumps(doc).encode()
        if mode in ("deep-envelope-array", "deep-envelope-object"):
            opening, closing = (b"[", b"]") if mode.endswith("array") else (b'{"x":', b"}")
            body = body[:-1] + b',"deep":' + opening * 100000 + b'0' + closing * 100000 + b'}'

        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
        self.wfile.flush()
        # A logged request means its reply has been served, so the driver can
        # restore good health immediately after the first malformed reply.
        with lock, open(os.environ["APP_REQUESTS"], "a") as f:
            f.write(json.dumps({"method": method, "tool": name, "arguments": args,
                                "pid": os.getpid(), "mode": mode, "at": time.time()}) + "\n")
        if case == "f" and name == "tc_get_health":
            self.wfile.flush()
            with lock:
                health_calls += 1
                exiting = health_calls == 2 and run <= 4
            if exiting:
                # The second reply leaves discovery out of the measured interval.
                time.sleep(0.2)
                code = 3 if run == 4 else 1
                with open(os.environ["APP_PIDFILE"] + ".exit-" + str(os.getpid()), "w") as f:
                    json.dump({"at": time.time(), "code": code}, f)   # read by another process
                os._exit(code)

class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True
Server(("127.0.0.1", int(os.environ["TRUSSC_MCP_PORT"])), H).serve_forever()
PY
export APP_SCRIPT=$T/app.py APP_MODE=$T/mode

mode() { echo "$1" > "$T/mode.next"; mv "$T/mode.next" "$T/mode"; }
start_case() {
    CASE=$1; shift
    local watchdog=()
    [ "$CASE" != f ] && watchdog=(--watchdog-timeout 3)
    mode good
    export APP_CASE=$CASE APP_PIDFILE=$T/$CASE.pid APP_PIDS=$T/$CASE.pids APP_REQUESTS=$T/$CASE.requests
    : > "$APP_REQUESTS"
    "$BIN" start -p "$T/app/smokeapp" --port "$MCP_PORT" ${watchdog[@]+"${watchdog[@]}"} \
        --thumb-interval 0 --server "$URL" --token "$TOKEN" --log-dir "$T/logs-$CASE" "$@" \
        > "$T/start-$CASE.log" 2>&1 &
    START_PID=$!; ab_track_pid "$START_PID"
}
settle() { ab_wait_until "$@"; }
state_is() {  # jq predicate on this app's state
    curl -s --max-time 2 "$URL/api/apps" | jq -e ".[] | select(.id == \"smoke\") | $1" >/dev/null
}
alive() { [ -n "$START_PID" ] && kill -0 "$START_PID" 2>/dev/null; }
healthy() {
    local p; p=$(app_pid)
    [ -n "$p" ] && alive && state_is ".live == true and .health.venue.responding != false and .health.app.pid == $p"
}
responding() { alive && state_is '.live == true and .health.venue.responding != false'; }
unchanged() { alive && [ "$(app_pid)" = "$APP_PID" ] && kill -0 "$APP_PID" 2>/dev/null; }
nreq() { jq -s "[.[] | select($1)] | length" "$T/$CASE.requests"; }
mode_observed() {
    unchanged || stable=false
    [ "$SECONDS" -ge "$MODE_OBSERVE_UNTIL" ] &&
        [ "$(nreq ".tool == \"tc_get_health\" and .mode == \"$m\"")" -ge 2 ]
}
content_object_served() {
    [ "$(nreq '.tool == "tc_get_health" and .mode == "content-object"')" -ge 1 ]
}
window_seen() { [ "$(nreq ".tool == \"tc_get_health\" and .arguments.window == $1")" -gt 0 ]; }
alert_arrived() {
    curl -s --max-time 2 "$URL/api/alert/smoke" | jq -e '.alerts[] | select(.text == "smoke-alert")' >/dev/null
}
custom_arrived() { healthy && state_is '.health.venue.custom.values[0].label == "x"'; }
discovery_ready() { custom_arrived && alert_arrived; }
thumb_count() {
    curl -s --max-time 2 "$URL/api/thumbtimes/smoke" | jq -er '.times | length'
}
thumb_arrived() { local n; n=$(thumb_count) && [ "$n" -ge 1 ]; }
window_recovered() {
    local n
    [ "$(nreq '.tool == "tc_get_screenshot" and .mode == "one" and .arguments.window != 3')" -ge 1 ] &&
        n=$(thumb_count) && [ "$n" -ge "$((THUMBS_BEFORE + 2))" ]
}
cmd() {
    curl -s --max-time 15 -X POST -H 'Content-Type: application/json' -d "$1" "$URL/api/command/smoke"
}
start_serve() {
    "$SBIN" serve --open --data "$DATA" --port "$PORT" --bind 127.0.0.1 >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!; ab_track_pid "$SERVE_PID"
}
deep_health() {  # apps MODE; spool; history
    unchanged || return 1
    python3 -I - "$T" "$URL" "$CASE" "$APP_PID" "$@" <<'PY'
import json, pathlib, sys, time, urllib.request

sys.setrecursionlimit(10000)
root, url, case, pid, action, *args = sys.argv[1:]
root = pathlib.Path(root)
mode = args[0] if action == "apps" else "backlog-object"
expected = mode
for _ in range(511):
    expected = [expected] if mode.endswith("array") else {"x": expected}

def healthy(health):
    return health.get("app", {}).get("pid") == int(pid) and health.get("venue", {}).get("responding") is not False

def fetch(path):
    with urllib.request.urlopen(url + path, timeout=2) as response:
        return json.load(response)

try:
    if action == "apps":
        app = next(a for a in fetch("/api/apps") if a["id"] == "smoke")
        assert app["live"] and healthy(app["health"])
        assert app["health"]["app"].get("deep") == expected
    elif action == "spool":
        down_at = int((root / "g-down-at").read_text())
        for path in sorted((root / ("logs-" + case)).glob("*/logs/spool/rec-*.jsonl")):
            for line in path.read_bytes().splitlines(keepends=True):
                if not line.endswith(b"\n"):
                    continue
                row = json.loads(line)
                if row["kind"] == "heartbeat" and row["at"] >= down_at and healthy(row["data"]) and row["data"]["app"].get("deep") == expected:
                    (root / "g-spooled.json").write_text(json.dumps(row))
                    sys.exit(0)
        sys.exit(1)
    else:
        saved = json.loads((root / "g-spooled.json").read_text())
        rows = fetch("/api/history/smoke")
        deep = next(r for r in rows if r.get("seq") == saved["seq"] and healthy(r["health"]) and r["health"]["app"].get("deep") == expected)
        # The server corrects record times using batch arrival time.
        at = time.mktime(time.strptime(deep["at"], "%Y-%m-%dT%H:%M:%S"))
        assert abs(at - saved["at"] / 1000) <= 3
        assert any(r.get("seq", 0) > saved["seq"] and r["at"] > deep["at"] and healthy(r["health"]) and "deep" not in r["health"]["app"] for r in rows)
except (AssertionError, OSError, ValueError, KeyError, StopIteration):
    sys.exit(1)
PY
}

log "temp dir $T, serve port $PORT, app MCP port $MCP_PORT, binary $BIN"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] || { echo "token minting failed" >&2; exit 1; }
start_serve
if settle 30 curl -fs --max-time 1 -o /dev/null "$URL/api/apps"; then
    result PASS "serve ready"
else
    result FAIL "precondition: serve not ready within 30 s"
    exit 1
fi

log "a. malformed health, same process throughout"
start_case a
check "a. good health before malformed replies" settle 45 healthy
APP_PID=$(app_pid)
for m in pid-string fps-string width-array level-number pid-big version-big level-big deep deep-envelope-array deep-envelope-object array null string; do
    mode "$m"
    stable=true
    # SECONDS is integral; retain at least the original four-second observation.
    MODE_OBSERVE_UNTIL=$((SECONDS + 5))
    check "a. $m: precondition: two health replies within 30 s" settle 30 mode_observed
    check "a. $m: supervisor and app survived throughout" "$stable"
    check "a. $m: app live and responding" settle 15 responding
    check "a. $m: health polled more than once" [ "$(nreq ".tool == \"tc_get_health\" and .mode == \"$m\"")" -ge 2 ]
done
# One malformed reply is a miss, unlike non-object health. Restore good mode
# as soon as that reply is served, before another miss can hit the watchdog.
mode content-object
if settle 10 content_object_served; then
    mode good
    result PASS "a. malformed content: first reply served within 10 s"
else
    mode good
    result FAIL "a. precondition: no content-object reply served within 10 s"
fi
check "a. malformed content: start survives" alive
check "a. malformed content was polled" [ "$(nreq '.tool == "tc_get_health" and .mode == "content-object"')" -ge 1 ]
check "a. good health restores the real pid" settle 45 healthy
check "a. no app restart" unchanged
check "a. exactly one app launch" [ "$(grep -c 'app launched (pid' "$T/start-a.log")" -eq 1 ]
check "a. no unresponsive warning" bash -c '! grep -q unresponsive "$1"' _ "$T/start-a.log"
for problem in 'health: "pid" is not an integer' 'health: "toolLevel" is not a string' \
               'health: "toolLevel" must be 1..32 bytes' 'health: reply is not a JSON object'; do
    check "a. problem logged exactly once: $problem" \
        [ "$(grep -Fc "the app's reply is malformed, ignoring it: $problem" "$T/start-a.log")" -eq 1 ]
done
stop_start

log "b. tools/list fails twice, then answers"
start_case b
check "b. custom status and alert arrive within 60 s" settle 60 discovery_ready
check "b. custom status reached the server" custom_arrived
check "b. alert reached the server" alert_arrived
check "b. retry notice" grep -Fq 'tools/list did not answer; status, alerts and remote control stay off until it does (retrying with back-off)' "$T/start-b.log"
check "b. discovery recovered after 3 attempts" grep -Fq 'tools/list answered after 3 attempts' "$T/start-b.log"
check "b. exactly 3 tools/list calls" [ "$(nreq '.method == "tools/list"')" -eq 3 ]
sleep 10
check "b. still 3 tools/list calls 10 s later" [ "$(nreq '.method == "tools/list"')" -eq 3 ]
stop_start

log "c. window discovery without IDs in the error"
start_case c
check "c. healthy with tc_list_windows" settle 45 healthy
check "c. health uses window 3" window_seen 3
check "c. tc_list_windows called" [ "$(nreq '.tool == "tc_list_windows"')" -ge 1 ]
SHOT=$(cmd '{"action":"call","tool":"tc_get_screenshot","args":{"format":"jpg","width":64}}')
check "c. command screenshot contains image data" jq -e '.ok == true and (.result.data | type == "string" and length > 0)' <<< "$SHOT"
sleep 10
check "c. fewer than 10 window-list calls after 10 s" [ "$(nreq '.tool == "tc_list_windows"')" -lt 10 ]
check "c. app stays healthy" settle 15 healthy
check "c. window choice logged exactly once" [ "$(grep -Fc 'needs a window; using window' "$T/start-c.log")" -eq 1 ]
stop_start

log "d. old app falls back to IDs in the error"
start_case d
check "d. healthy without tc_list_windows" settle 45 healthy
check "d. fallback health uses window 4" window_seen 4
stop_start

log "e. remembered window closes, one window remains"
start_case e --thumb-interval 1
check "e. healthy with tc_list_windows" settle 45 healthy
APP_PID=$(app_pid)
check "e. health uses window 3" window_seen 3
check "e. tc_list_windows called" [ "$(nreq '.tool == "tc_list_windows"')" -ge 1 ]
check "e. thumbnail arrives" settle 45 thumb_arrived
THUMBS_BEFORE=$(thumb_count)
mode one
check "e. screenshots recover and two thumbnails arrive within 45 s" settle 45 window_recovered
OLD_WINDOW_REQUESTS=$(nreq '.mode == "one" and .arguments.window == 3')
sleep 5
check "e. no further window-3 calls for 5 s" [ "$(nreq '.mode == "one" and .arguments.window == 3')" -eq "$OLD_WINDOW_REQUESTS" ]
check "e. app stays healthy" settle 15 healthy
check "e. same app pid" unchanged
check "e. window gone logged exactly once" [ "$(grep -Fc 'window 3 is gone; choosing again' "$T/start-e.log")" -eq 1 ]
stop_start

log "f. exit during the default 3 s poll sleep (three runs, then exit code 3)"
start_case f --log-dir "$AB_DATA"
# Old code sleeps almost 3 s after the reply, then makes a failed health poll
# before noticing the exit: ~2.8 s left asleep + the 2 s restart pause > 2.8 s.
if python3 -I - "$T/start-f.log" "$T/f.pid" "$AB_DATA_MEMORY" <<'PY'
import json, pathlib, re, sys, time

log, pidfile, in_memory = pathlib.Path(sys.argv[1]), sys.argv[2], bool(sys.argv[3])
def launches():
    try:
        return re.findall(r"app launched \(pid (\d+)\)", log.read_text())
    except FileNotFoundError:
        return []

def exited(pid):
    try:
        return json.loads(pathlib.Path(pidfile + ".exit-" + pid).read_text())
    except (FileNotFoundError, json.JSONDecodeError):
        return None

def wait_for(check, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        value = check()
        if value:
            return value
        time.sleep(0.01)
    raise SystemExit("timed out waiting for the fake app's exit/relaunch")

ok = True
for repetition in range(1, 5):
    wait_for(lambda: len(launches()) >= repetition, 30)
    pid = launches()[repetition - 1]
    event = wait_for(lambda: exited(pid), 30)
    wait_for(lambda: len(launches()) > repetition, 30)
    elapsed = time.time() - event["at"]
    code = 3 if repetition == 4 else 1
    print(f"  run {repetition}, pid {pid}, exit {event['code']}: {elapsed:.3f} s to next launch", flush=True)
    ok = ok and (elapsed <= 2.8 or not in_memory) and event["code"] == code
sys.exit(0 if ok else 1)
PY
then
    if [ -n "$AB_DATA_MEMORY" ]; then result PASS "f. every exit relaunched within 2.8 s"
    else result SKIP "f. every exit relaunched, but the 2.8 s limit: the venue's directory is on a disk"; fi
else result FAIL "f. every exit relaunched within 2.8 s"
fi
check "f. exit code 3 reported exactly once" [ "$(grep -Fc 'app exited (code 3)' "$T/start-f.log")" -eq 1 ]
check "f. exactly four exit reports" [ "$(grep -Fc 'app exited (code ' "$T/start-f.log")" -eq 4 ]
check "f. no health poll miss for an exited app" bash -c '! grep -q "health poll miss" "$1"' _ "$T/start-f.log"
stop_start

log "g. 512-level health and offline backlog"
start_case g
check "g. good health before deep replies" settle 45 healthy
APP_PID=$(app_pid)
for m in limit-array limit-object; do
    mode "$m"
    check "g. $m: health reaches /api/apps unchanged, app healthy" settle 30 deep_health apps "$m"
done
kill -TERM "$SERVE_PID" 2>/dev/null
ab_wait_or_fail "$SERVE_PID" 30; wait "$SERVE_PID" 2>/dev/null
SERVE_PID=
ab_date now ms > "$T/g-down-at"
mode backlog-object
check "g. deep heartbeat spooled while serve is down" settle 30 deep_health spool
mode good
start_serve
check "g. serve ready again on the same data dir" settle 30 curl -fs --max-time 1 -o /dev/null "$URL/api/apps"
check "g. offline deep value and later shallow heartbeat reach history" settle 60 deep_health history
check "g. app still healthy" settle 15 healthy
check "g. start and original app still running" unchanged
check "g. exactly one app launch" [ "$(grep -c 'app launched (pid' "$T/start-g.log")" -eq 1 ]
check "g. no unresponsive warning" bash -c '! grep -q unresponsive "$1"' _ "$T/start-g.log"
stop_start

echo
echo "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
[ "$FAILS" -eq 0 ]
