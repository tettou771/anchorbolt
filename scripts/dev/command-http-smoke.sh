#!/usr/bin/env bash
# HTTP command channel smoke test (Linux): `anchorbolt start` supervises a tiny
# fake TrussC app (MCP tools that log what they were asked) and talks to a
# local `anchorbolt serve` through a small proxy that can delay paths, add
# round-trip time and drop chosen requests or replies. Checks:
#   a. a command reaches the venue while the app is down (crash loop)
#   b. ... and while the app hangs (SIGSTOP): a tool call answers with the
#      app's timeout; restart answers at once, even behind queued live input
#   c. delivery time: an idle venue gets a command within the 3 s poll, a
#      busy one (fast poll after a command) within a second
#   d. a reply carrying a command is lost: resent, run once
#   e. a request carrying the acknowledgement is lost: run once
#   f. reboot whose own answer is lost, then `start` comes back: never run
#      again; the answer says rebooted / not rebooted by the machine uptime;
#      when the caller's wait ran out first, the outcome becomes an app event
#   g. `start` dies after the command was handed over: the new run does not
#      run it, the caller is told
#   h. live view: frames while a browser polls, the stream stops soon after
#   i. live input via /api/input: answered at once, lands in order
#   j. an input storm does not hold up the dashboard
#   k. records and logs slowed down by 8 s do not delay commands
#   l. --no-screenshots: live refused by the server, image calls by the venue
#   m. old WebSocket options (start --ws-url/--ws-port, config wsUrl/wsPort,
#      serve --ws-port) warn and are ignored
#   n. adaptive live view: with room the venue steps up to the top step at
#      the 1920 px default cap; a tight upload limit steps it down until the
#      frame rate recovers, and removing the limit steps it back up; a
#      browser's ?w= caps the frames (and stops capping once it leaves);
#      serve --live-max-width raises the cap; a 150 ms round trip alone
#      costs at most one step (the step trace is printed)
#   o. (with an 0.9.x binary as the second argument) new start against an old
#      serve: one warning, records still arrive; old start against the new
#      serve: records arrive, serve says once that it has no commands
# Then it measures the live frame rate through the proxy at 0, 80 and 150 ms
# round-trip time (printed, not judged).
#
#   scripts/dev/command-http-smoke.sh <path to anchorbolt binary> [<0.9.x binary>]
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# ports >= 18000. The machine is never rebooted (ANCHORBOLT_REBOOT_CMD is a
# script that leaves a marker). Needs python3, curl, jq. Takes about eight minutes.
set -u

BIN=${1:-}
OLD=${2:-}
if [ -z "$BIN" ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary> [<0.9.x binary>]" >&2
    exit 2
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
[ -n "$OLD" ] && OLD=$(cd "$(dirname "$OLD")" && pwd)/$(basename "$OLD")
for t in python3 curl jq; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-httpcmd.XXXXXX")
T=$(cd "$T" && pwd)
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME" "$T/app"
DATA=$T/data
VLOG=$T/venue-logs
PORT=$((18000 + RANDOM % 1000 * 2))
MCP_PORT=$((PORT + 2000))
PROXY_PORT=$((PORT + 4000))
URL=http://127.0.0.1:$PORT          # the dashboard side: straight to serve
VURL=http://127.0.0.1:$PROXY_PORT   # the venue side: through the proxy
MARK=$T/reboot-marker
PCONF=$T/proxy.json

SERVE_PID=
START_PID=
PROXY_PID=
WATCH_PIDS=()
FAILS=0
RESULTS=()

log() { echo "[$(date +%H:%M:%S)] $*"; }
result() {  # $1 = PASS/FAIL, $2 = text
    RESULTS+=("$1 $2"); log "$1 $2"
    [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
    return 0
}
check() {  # $1 = text, rest = command; PASS when it succeeds
    local what=$1; shift
    if "$@"; then result PASS "$what"; else result FAIL "$what"; fi
}

app_pid() { cat "$T/app.pid" 2>/dev/null; }

cleanup() {
    for w in "${WATCH_PIDS[@]}"; do kill -9 "$w" 2>/dev/null; done
    [ -n "$START_PID" ] && kill -9 "$START_PID" 2>/dev/null
    local a; a=$(app_pid); [ -n "$a" ] && { kill -CONT "$a"; kill -9 "$a"; } 2>/dev/null
    [ -n "$SERVE_PID" ] && kill -9 "$SERVE_PID" 2>/dev/null
    [ -n "$PROXY_PID" ] && kill -9 "$PROXY_PID" 2>/dev/null
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM

# The app: health, a fake JPEG screenshot, input tools and a counter tool
# that log each call, a slow tool. With $T/crash present it exits at once.
# The screenshot's size follows the asked width (never wider than the 2560 px
# source, like TrussC) and quality, about like a real JPEG: 40 KB at 960 px
# and quality 60, 200 KB at 1920 / 75. Its text says "w<width> q<quality>".
cat > "$T/app/smokeapp" <<'EOF'
#!/usr/bin/env -S python3 -I
import base64, http.server, json, os, sys, time
if os.path.exists(os.environ["APP_CRASHFILE"]):
    sys.exit(1)
port = int(os.environ["TRUSSC_MCP_PORT"])
open(os.environ["APP_PIDFILE"], "w").write(str(os.getpid()))
calls = os.environ["APP_CALLS"]
t0 = time.time()
shot = [0]
SRC_W, SRC_H = 2560, 1440
TOOLS = ("tc_get_health", "tc_get_screenshot", "tc_mouse_move", "tc_mouse_press",
         "tc_mouse_release", "tc_mouse_click", "tc_key_press", "tc_key_release",
         "tc_count", "tc_slow")
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        m, p = req.get("method"), req.get("params", {})
        name, args = p.get("name"), p.get("arguments", {})
        text = "{}"
        if m == "tools/list":
            res = {"tools": [{"name": n} for n in TOOLS]}
        elif name == "tc_get_health":
            res = {"content": [{"type": "text", "text": json.dumps(
                {"pid": os.getpid(), "fps": 60, "width": 640, "height": 480,
                 "uptimeSec": time.time() - t0, "toolLevel": "Control"})}]}
        elif name == "tc_get_screenshot":
            shot[0] += 1
            w = min(int(args.get("width", SRC_W)), SRC_W)
            h = SRC_H * w // SRC_W
            q = int(args.get("quality", 75))
            tag = "shot %d %f w%d q%d " % (shot[0], time.time(), w, q)
            jpg = b"\xff\xd8" + tag.encode() + os.urandom(w * h * q // 780) + b"\xff\xd9"
            res = {"content": [{"type": "image", "mimeType": "image/jpeg",
                                "data": base64.b64encode(jpg).decode()},
                               {"type": "text", "text": json.dumps({"width": w, "height": h})}]}
        else:
            if name == "tc_slow":
                time.sleep(float(args.get("sec", 3)))
            with open(calls, "a") as f:
                f.write(json.dumps({"tool": name, "args": args}) + "\n")
            res = {"content": [{"type": "text", "text": json.dumps({"done": name})}]}
        body = json.dumps({"jsonrpc": "2.0", "id": req.get("id"), "result": res}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
http.server.ThreadingHTTPServer(("127.0.0.1", port), H).serve_forever()
EOF
chmod +x "$T/app/smokeapp"
export APP_PIDFILE=$T/app.pid APP_CALLS=$T/calls.jsonl APP_CRASHFILE=$T/crash

# The proxy between venue and serve. Its settings file is read per request:
#   rtt        ms of round trip; a request pays 1 of them, plus 2 more on the
#              first request of a connection (TCP and TLS handshakes)
#   delay      {path prefix: ms} added before forwarding
#   drop_cmds  drop this many /api/control replies that carry commands
#   drop_acks  drop this many /api/control requests that carry acks
#   drop_res   drop this many /api/control requests that carry results
#   hold_cmds  hold /api/control replies that carry commands this many ms
#   up_bps     bytes/s venue -> serve (request bodies), shared by every
#              connection like one link; 0 or unset = unlimited
#   down_bps   the same for serve -> venue (response bodies)
cat > "$T/proxy.py" <<'EOF'
import http.client, http.server, json, sys, threading, time
listen, target, conf = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
lock = threading.Lock()
def settings():
    try:
        return json.load(open(conf))
    except Exception:
        return {}
def take(key):  # one use of a drop counter
    with lock:
        c = settings()
        if c.get(key, 0) > 0:
            c[key] -= 1
            json.dump(c, open(conf, "w"))
            return True
    return False
class Link:  # one direction of a link: bodies queue behind each other
    def __init__(self, key):
        self.key, self.free_at, self.lock = key, 0.0, threading.Lock()
    def send(self, n):
        bps = settings().get(self.key, 0)
        if not bps or not n:
            return
        with self.lock:
            now = time.monotonic()
            self.free_at = max(self.free_at, now) + n / float(bps)
            until = self.free_at
        time.sleep(max(0.0, until - time.monotonic()))
up, down = Link("up_bps"), Link("down_bps")
class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def setup(self):
        super().setup()
        self.fresh = True   # no request on this connection yet
    def fail(self):
        self.send_response(502)
        self.send_header("Content-Length", "0")
        self.send_header("Connection", "close")
        self.end_headers()
        self.close_connection = True
    def relay(self, method):
        n = int(self.headers.get("Content-Length", 0) or 0)
        body = self.rfile.read(n) if n else None
        c = settings()
        rtt = c.get("rtt", 0) / 1000.0
        time.sleep(rtt * (2.5 if self.fresh else 0.5))
        self.fresh = False
        for prefix, ms in c.get("delay", {}).items():
            if self.path.startswith(prefix):
                time.sleep(ms / 1000.0)
        up.send(len(body or b""))
        control = self.path.startswith("/api/control/")
        if control and body:
            j = json.loads(body)
            if j.get("ack") and take("drop_acks"):
                return self.fail()
            if j.get("results") and take("drop_res"):
                return self.fail()
        conn = http.client.HTTPConnection("127.0.0.1", target, timeout=60)
        hdrs = {k: v for k, v in self.headers.items() if k.lower() not in ("host", "connection")}
        conn.request(method, self.path, body=body, headers=hdrs)
        r = conn.getresponse()
        data = r.read()
        if control and r.status == 200:
            try:
                cmds = json.loads(data).get("cmds")
            except Exception:
                cmds = None
            if cmds:
                if take("drop_cmds"):
                    return self.fail()
                time.sleep(settings().get("hold_cmds", 0) / 1000.0)
        down.send(len(data))
        time.sleep(rtt * 0.5)
        self.send_response(r.status)
        for k, v in r.getheaders():
            if k.lower() not in ("content-length", "connection", "transfer-encoding"):
                self.send_header(k, v)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)
    def do_POST(self): self.relay("POST")
    def do_GET(self): self.relay("GET")
http.server.ThreadingHTTPServer(("127.0.0.1", listen), H).serve_forever()
EOF
proxy() { echo "$1" > "$PCONF"; }
proxy '{}'
python3 -I "$T/proxy.py" "$PROXY_PORT" "$PORT" "$PCONF" &
PROXY_PID=$!

cat > "$T/reboot-hook" <<EOF
#!/bin/sh
touch "$MARK"
kill -TERM \$(cat "$T/start.pid")
EOF
chmod +x "$T/reboot-hook"
mkdir -p "$XDG_CONFIG_HOME/autostart"
printf '[Desktop Entry]\nType=Application\nX-AnchorBolt-App=%s\n' "$T/app/smokeapp" \
    > "$XDG_CONFIG_HOME/autostart/anchorbolt-smokeapp-test.desktop"

start_serve() {  # $1 = binary, rest = extra args
    local b=$1; shift
    "$b" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 "$@" >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!
    for _ in $(seq 50); do
        curl -s -o /dev/null "$URL/" && return 0
        sleep 0.2
    done
    echo "serve did not come up; see $T/serve.log" >&2
    exit 1
}
stop_serve() { kill -TERM "$SERVE_PID" 2>/dev/null; wait "$SERVE_PID" 2>/dev/null; SERVE_PID=; }

field() { curl -s "$URL/api/apps" | jq -r ".[] | select(.id == \"smoke\") | $1"; }

# $1 = binary, rest = extra args. Env UPTIME sets the venue's uptime hook.
launch_venue() {
    local b=$1; shift
    rm -f "$T/app.pid"
    ANCHORBOLT_REBOOT_CMD=$T/reboot-hook ANCHORBOLT_UPTIME_SEC=${UPTIME:-} \
        "$b" start -p "$T/app/smokeapp" --watchdog-timeout 0 --port "$MCP_PORT" \
        --log-dir "$VLOG" --thumb-interval 0 --server "$VURL" --token "$TOKEN" "$@" >> "$T/start.log" 2>&1 &
    START_PID=$!
    echo "$START_PID" > "$T/start.pid"
}
start_venue() {  # waits until the server sees it (reachable, this run's health)
    launch_venue "$BIN" "$@"
    local pid
    pid=$(wait_app) || { echo "app never started; see $T/start.log" >&2; exit 1; }
    for _ in $(seq 100); do
        [ "$(field .live)" = true ] && [ "$(field '.health.pid // empty')" = "$pid" ] && return 0
        sleep 0.2
    done
    echo "venue never reachable; see $T/start.log" >&2
    exit 1
}
stop_venue() {
    [ -n "$START_PID" ] || return 0
    local a; a=$(app_pid); [ -n "$a" ] && kill -CONT "$a" 2>/dev/null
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
    curl -s --max-time 90 -X POST -H 'Content-Type: application/json' -d "$1" "$URL/api/command/smoke"
}
timed() {  # $1 = JSON body; prints "<seconds> <reply>"
    local t0 t1 r
    t0=$(date +%s.%N); r=$(cmd "$1"); t1=$(date +%s.%N)
    echo "$(python3 -c "print('%.2f' % ($t1 - $t0))") $r"
}
le() { python3 -c "import sys; sys.exit(0 if float('${1:-99}') <= float('$2') else 1)"; }
okr() { [ "$(jq -r .ok <<<"$1" 2>/dev/null)" = true ]; }
ncalls() { grep -c "\"tool\": \"$1\"" "$T/calls.jsonl" 2>/dev/null || true; }
venue_log() { cat "$VLOG"/anchorbolt-*.log 2>/dev/null; }
quiet() { sleep 32; }   # past the venue's fast poll and the server's watched hint

# ---------------------------------------------------------------------------
log "temp dir $T, serve port $PORT, proxy $PROXY_PORT, binary $BIN"
TOKEN=$("$BIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] || { echo "token minting failed" >&2; exit 1; }

log "m. old WebSocket options"
start_serve "$BIN" --ws-port $((PORT + 1))
check "serve --ws-port warns and is ignored" grep -q -- '--ws-port is ignored' "$T/serve.log"
echo '{"wsUrl": "ws://127.0.0.1:1/", "wsPort": 1}' > "$T/old.json"
start_venue --ws-url ws://127.0.0.1:1/ --ws-port 1 --config "$T/old.json"
check "start --ws-url / --ws-port warn and are ignored" \
    sh -c "grep -q -- '--ws-url is ignored' '$T/start.log' && grep -q -- '--ws-port is ignored' '$T/start.log'"
check "config wsUrl / wsPort warn and are ignored" \
    sh -c "grep -q \"config key 'wsUrl' is ignored\" '$T/start.log' && grep -q \"config key 'wsPort' is ignored\" '$T/start.log'"
check "the venue reports its version" [ "$(field .agent)" = "$("$BIN" --version | awk '{print $2}')" ]

log "c. delivery time"
quiet
read -r S1 R1 <<<"$(timed '{"action":"call","tool":"tc_count"}')"
read -r S2 R2 <<<"$(timed '{"action":"call","tool":"tc_count"}')"
echo "  idle: ${S1}s, fast: ${S2}s"
check "idle venue: call answered within 3.5 s (${S1}s)" eval 'le $S1 3.5 && okr "$R1"'
check "fast poll: next call answered within 1 s (${S2}s)" le "$S2" 1.0

log "i. live input"
: > "$T/calls.jsonl"
BAD=0
for b in '{"tool":"tc_mouse_press","args":{"x":1,"y":1,"button":0}}' \
         $(for i in $(seq 20); do echo "{\"tool\":\"tc_mouse_move\",\"args\":{\"x\":$i,\"y\":$i,\"button\":0}}"; done) \
         '{"tool":"tc_mouse_release","args":{"x":20,"y":20,"button":0}}' \
         '{"tool":"tc_key_press","args":{"key":65}}'; do
    out=$(curl -s -o /dev/null -w '%{http_code} %{time_total}' -X POST -H 'Content-Type: application/json' \
          -d "$b" "$URL/api/input/smoke")
    read -r code tt <<<"$out"
    [ "$code" = 202 ] && le "$tt" 0.2 || { BAD=$((BAD + 1)); echo "  slow or refused: $b -> $out"; }
done
check "every /api/input answered 202 within 200 ms" [ $BAD = 0 ]
for _ in $(seq 50); do grep -q tc_key_press "$T/calls.jsonl" && break; sleep 0.1; done
ORDER=$(jq -r .tool "$T/calls.jsonl" | uniq | tr '\n' ' ')
MOVES=$(ncalls tc_mouse_move)
echo "  arrived: $ORDER($MOVES moves)"
check "input landed in order (press, moves, release, key)" \
    [ "$ORDER" = "tc_mouse_press tc_mouse_move tc_mouse_release tc_key_press " ]
check "last move is the last position" \
    [ "$(grep tc_mouse_move "$T/calls.jsonl" | tail -1 | jq -c '[.args.x, .args.y, .args.button]')" = '[20,20,0]' ]
r=$(curl -s -o /dev/null -w '%{http_code}' -X POST -H 'Content-Type: application/json' \
    -d '{"tool":"tc_count"}' "$URL/api/input/smoke")
check "/api/input takes input tools only (got $r)" [ "$r" = 400 ]

log "j. input storm"
seq 200 | xargs -P 50 -I{} curl -s -o /dev/null -X POST -H 'Content-Type: application/json' \
    -d '{"tool":"tc_mouse_move","args":{"x":{},"y":1}}' "$URL/api/input/smoke" &
STORM=$!
sleep 0.2
TT=$(curl -s -o /dev/null -w '%{time_total}' "$URL/api/apps")
wait $STORM
echo "  /api/apps during the storm: ${TT}s"
check "/api/apps answers within 1 s during an input storm" le "$TT" 1.0

log "d. a reply carrying the command is lost"
: > "$T/calls.jsonl"
proxy '{"drop_cmds": 1}'
r=$(cmd '{"action":"call","tool":"tc_count"}')
check "call answered after the resend" [ "$(jq -r .ok <<<"$r")" = true ]
sleep 2
check "run exactly once (calls: $(ncalls tc_count))" [ "$(ncalls tc_count)" = 1 ]
check "the proxy did drop it" [ "$(jq -r .drop_cmds "$PCONF")" = 0 ]

log "e. a request carrying the acknowledgement is lost"
: > "$T/calls.jsonl"
proxy '{"drop_acks": 1}'
r=$(cmd '{"action":"call","tool":"tc_count"}')
check "call answered" [ "$(jq -r .ok <<<"$r")" = true ]
sleep 2
check "run exactly once (calls: $(ncalls tc_count))" [ "$(ncalls tc_count)" = 1 ]
check "the proxy did drop it" [ "$(jq -r .drop_acks "$PCONF")" = 0 ]
proxy '{}'

log "k. records and logs slowed by 8 s"
proxy '{"delay": {"/api/records/": 8000, "/api/log/": 8000, "/api/thumb/": 8000}}'
sleep 10
read -r S3 R3 <<<"$(timed '{"action":"call","tool":"tc_count"}')"
read -r S4 R4 <<<"$(timed '{"action":"call","tool":"tc_count"}')"
echo "  calls with slow records: ${S3}s, ${S4}s"
check "commands not held up by slow records (${S3}s, ${S4}s)" eval 'le $S3 3.5 && le $S4 1.0'
proxy '{}'

log "h. live view"
LIVE_T0=$(date +%s.%N)
FIRST=
SEQ0=
for i in $(seq 90); do
    s=$(curl -s -o /dev/null -D - "$URL/api/live/smoke" | tr -d '\r' | awk -F': ' 'tolower($1) == "x-live-seq" {print $2}')
    if [ -n "$s" ] && [ -z "$FIRST" ]; then FIRST=$(python3 -c "print('%.2f' % ($(date +%s.%N) - $LIVE_T0))"); SEQ0=$s; fi
    LAST=$s
    sleep 0.11
done
echo "  first frame after ${FIRST:-never}s, seq ${SEQ0:-?} -> ${LAST:-?}"
check "first frame within 4 s" eval '[ -n "$FIRST" ] && le "$FIRST" 4'
check "frames keep coming (seq ${SEQ0:-0} -> ${LAST:-0})" [ $((${LAST:-0} - ${SEQ0:-0})) -ge 20 ]
STOP_T0=$(date +%s)
STOPPED=
for _ in $(seq 100); do
    venue_log | grep -q 'live stream stopped (nobody watching)' && { STOPPED=$(( $(date +%s) - STOP_T0 )); break; }
    sleep 0.1
done
check "stream stops within 8 s of the last poll (${STOPPED:-never} s)" [ "${STOPPED:-99}" -le 8 ]

log "b. app hangs"
APP=$(app_pid)
kill -STOP "$APP"
read -r S5 R5 <<<"$(timed '{"action":"call","tool":"tc_count"}')"
echo "  call to the hung app: ${S5}s: $(jq -r '.error // .ok' <<<"$R5")"
check "call to a hung app answers with the app timeout within 20 s" \
    eval 'le $S5 20 && [ "$(jq -r .error <<<"$R5")" = "tool call failed or app unresponsive" ]'
for i in $(seq 12); do
    curl -s -o /dev/null -X POST -H 'Content-Type: application/json' \
        -d "{\"tool\":\"tc_key_press\",\"args\":{\"key\":$((64 + i))}}" "$URL/api/input/smoke"
done
sleep 1
read -r S6 R6 <<<"$(timed '{"action":"restart"}')"
echo "  restart of the hung app behind 12 queued inputs: ${S6}s: $(jq -c . <<<"$R6")"
check "restart of a hung app answered within 5 s, behind queued input" eval 'le $S6 5 && okr "$R6"'
kill -CONT "$APP" 2>/dev/null
NEW=$(wait_app "$APP") && result PASS "hung app restarted ($APP -> $NEW)" || result FAIL "hung app not restarted"
stop_venue

log "a. app down (crash loop)"
start_venue
touch "$T/crash"
kill -9 "$(app_pid)"
sleep 3
read -r S7 R7 <<<"$(timed '{"action":"restart"}')"
echo "  restart while the app is down: ${S7}s: $(jq -c . <<<"$R7")"
check "restart answered within 5 s while the app is down" eval 'le $S7 5 && okr "$R7"'
rm -f "$T/crash"
stop_venue

log "g. start dies after the command was handed over"
start_venue
: > "$T/calls.jsonl"
proxy '{"hold_cmds": 4000}'
cmd '{"action":"call","tool":"tc_count"}' > "$T/g.out" &
CMDPID=$!
sleep 2
kill -9 "$START_PID"; wait "$START_PID" 2>/dev/null; START_PID=
kill -9 "$(app_pid)" 2>/dev/null
proxy '{}'
start_venue
wait $CMDPID
R=$(cat "$T/g.out")
echo "  answer: $(jq -c . <<<"$R")"
check "caller told the venue restarted" eval 'jq -r .error <<<"$R" | grep -q "restarted before answering"'
sleep 4
check "the new run did not run it (calls: $(ncalls tc_count))" [ "$(ncalls tc_count)" = 0 ]
stop_venue

log "f. reboot whose answer is lost"
for case in rebooted same; do
    rm -f "$MARK"
    UPTIME=100000 start_venue
    proxy '{"drop_res": 10}'
    cmd '{"action":"reboot"}' > "$T/f.out" &
    CMDPID=$!
    for _ in $(seq 200); do [ -e "$MARK" ] && break; sleep 0.1; done
    for _ in $(seq 100); do kill -0 "$START_PID" 2>/dev/null || break; sleep 0.1; done
    wait "$START_PID" 2>/dev/null; START_PID=
    proxy '{}'
    rm -f "$MARK"
    # A reboot: the machine has been up for less time than passed since the
    # hand-over. Not one: it has been up all along.
    if [ $case = rebooted ]; then sleep 3; UPTIME=0 start_venue; else UPTIME=100100 start_venue; fi
    wait $CMDPID
    R=$(cat "$T/f.out")
    echo "  $case: $(jq -c . <<<"$R")"
    if [ $case = rebooted ]; then
        check "short uptime: ok, rebooted" eval 'okr "$R" && jq -r .result.message <<<"$R" | grep -q "the machine rebooted"'
    else
        check "long uptime: not ok, the machine did not reboot" eval '! okr "$R" && jq -r .error <<<"$R" | grep -q "did not reboot"'
    fi
    sleep 4
    check "reboot not run again by the new run ($case)" [ ! -e "$MARK" ]
    stop_venue
done

log "f2. reboot whose caller stopped waiting (serve waits 4 s)"
stop_serve
ANCHORBOLT_REBOOT_WAIT_SEC=4 start_serve "$BIN"
rm -f "$MARK"
UPTIME=100000 start_venue
proxy '{"drop_res": 10}'
R=$(cmd '{"action":"reboot"}')
echo "  answer: $(jq -c . <<<"$R")"
check "caller told the outcome comes as an event" eval 'jq -r .error <<<"$R" | grep -q "recorded as an event"'
for _ in $(seq 200); do [ -e "$MARK" ] && break; sleep 0.1; done
for _ in $(seq 100); do kill -0 "$START_PID" 2>/dev/null || break; sleep 0.1; done
wait "$START_PID" 2>/dev/null; START_PID=
proxy '{}'
rm -f "$MARK"
sleep 3
UPTIME=0 start_venue
EV=
for _ in $(seq 50); do
    EV=$(curl -s "$URL/api/alert/smoke?after=0" | jq -r '.. | .text? // empty' | grep 'reboot: ' | tail -1)
    [ -n "$EV" ] && break
    sleep 0.2
done
echo "  event: ${EV:-none}"
check "outcome recorded as an app event" eval 'grep -q "the machine rebooted" <<<"$EV"'
check "outcome in the serve log" grep -q "'smoke' reboot: the machine rebooted" "$T/serve.log"
check "reboot not run again by the new run" [ ! -e "$MARK" ]
stop_venue
stop_serve
start_serve "$BIN"

log "l. --no-screenshots"
start_venue --no-screenshots
check "live view refused by the server" \
    [ "$(curl -s -o /dev/null -w '%{http_code}' "$URL/api/live/smoke")" = 403 ]
r=$(cmd '{"action":"call","tool":"tc_get_screenshot"}')
check "screenshot call refused by the venue" eval 'jq -r .error <<<"$r" | grep -q "does not send screenshots"'
stop_venue

log "live frame rate through the proxy (1 round trip per request, 2 more per new connection)"
start_venue
FPS_OUT=""
for rtt in 0 80 150; do
    proxy "{\"rtt\": $rtt}"
    S0=; SN=
    for i in $(seq 140); do
        s=$(curl -s -o /dev/null -D - "$URL/api/live/smoke" | tr -d '\r' | awk -F': ' 'tolower($1) == "x-live-seq" {print $2}')
        [ $i = 50 ] && { S0=$s; T0=$(date +%s.%N); }
        SN=$s
        sleep 0.11
    done
    T1=$(date +%s.%N)
    F=$(python3 -c "print('%.1f' % ((${SN:-0} - ${S0:-0}) / ($T1 - $T0)))")
    echo "  rtt ${rtt} ms: ${F} frames/s stored at the server"
    FPS_OUT="$FPS_OUT rtt${rtt}=${F}"
done
proxy '{}'
stop_venue

log "n. adaptive live view"
# A browser in the background: polls /api/live like the dashboard (~9 fps).
# $1 = viewer id, $2 = the width it asks for (empty = none). Sets WATCH.
watch_live() {
    local q="v=$1"; [ -n "${2:-}" ] && q="$q&w=$2"
    ( while :; do curl -s -o /dev/null --max-time 5 "$URL/api/live/smoke?$q"; sleep 0.11; done ) >/dev/null 2>&1 &
    WATCH=$!
    WATCH_PIDS+=("$WATCH")
}
unwatch() { kill "$1" 2>/dev/null; wait "$1" 2>/dev/null; }
# The newest frame's width at the server (from the fake JPEG's text).
frame_w() { curl -s --max-time 5 "$URL/api/live/smoke" | grep -ao ' w[0-9]* q[0-9]* ' | head -1 | tr -dc '0-9 ' | awk '{print $1}'; }
# Frames/s stored at the server over $1 seconds.
server_fps() {
    local s0 s1 t0 t1
    s0=$(curl -s -o /dev/null -D - "$URL/api/live/smoke" | tr -d '\r' | awk -F': ' 'tolower($1) == "x-live-seq" {print $2}')
    t0=$(date +%s.%N); sleep "$1"
    s1=$(curl -s -o /dev/null -D - "$URL/api/live/smoke" | tr -d '\r' | awk -F': ' 'tolower($1) == "x-live-seq" {print $2}')
    t1=$(date +%s.%N)
    python3 -c "print('%.1f' % ((${s1:-0} - ${s0:-0}) / ($t1 - $t0)))"
}
# Step changes are logged to start's output.
steps() { grep 'live view: step' "$T/start.log" | tail -n +$((STEP_BASE + 1)); }
STEP_BASE=$(grep -c 'live view: step' "$T/start.log")
# The venue's step now: its last change since STEP_BASE (a run starts at 2).
cur_step() {
    local l; l=$(steps | tail -1)
    if [ -n "$l" ]; then sed -E 's/.*live view: step [0-9] -> ([0-9]).*/\1/' <<<"$l"; else echo 2; fi
}
wait_step() {  # $1 = step, $2 = seconds; prints the seconds it took
    local t0; t0=$(date +%s)
    for _ in $(seq $(($2 * 5))); do
        [ "$(cur_step)" = "$1" ] && { echo $(( $(date +%s) - t0 )); return 0; }
        sleep 0.2
    done
    echo never; return 1
}
wait_w() {  # $1 = frame width, $2 = seconds
    for _ in $(seq $(($2 * 5))); do [ "$(frame_w)" = "$1" ] && return 0; sleep 0.2; done
    return 1
}
start_venue
watch_live b1; W1=$WATCH
UP=$(wait_step 0 50)
echo "  no limit: step 0 after ${UP}s, frame $(frame_w) px"
check "room to spare: steps up to step 0 (${UP}s)" [ "$UP" != never ]
wait_w 1920 5
check "top step at the default cap: 1920 px frames of a 2560 px window (got $(frame_w))" [ "$(frame_w)" = 1920 ]
proxy '{"up_bps": 250000}'
F_TIGHT=$(server_fps 4)
DOWN=$(wait_step 3 60)
echo "  250 KB/s up: ${F_TIGHT} frames/s at first; step 3 after ${DOWN}s"
check "tight upload: steps down to step 3 (${DOWN}s)" [ "$DOWN" != never ]
sleep 3
F_REC=$(server_fps 5)
echo "  250 KB/s up at step 3: ${F_REC} frames/s, frame $(frame_w) px"
check "tight upload: frame rate recovers at step 3 (${F_REC}/s, ${F_TIGHT}/s at step 0)" le 8 "$F_REC"
sleep 8
check "tight upload: stays at step 3 (step $(cur_step))" [ "$(cur_step)" = 3 ]
proxy '{}'
UP2=$(wait_step 0 70)
echo "  limit removed: step 0 after ${UP2}s"
check "limit removed: steps back up to step 0 (${UP2}s)" [ "$UP2" != never ]
watch_live b2 640; W2=$WATCH
wait_w 640 5
check "a browser asking for 640 px caps the frames (got $(frame_w))" [ "$(frame_w)" = 640 ]
check "the venue stays at step 0 meanwhile (step $(cur_step))" [ "$(cur_step)" = 0 ]
unwatch "$W2"
wait_w 1920 10
check "...and the cap goes once that browser leaves (got $(frame_w))" [ "$(frame_w)" = 1920 ]
stop_serve
start_serve "$BIN" --live-max-width 2560
wait_w 2560 15
check "serve --live-max-width 2560: 2560 px frames (got $(frame_w))" [ "$(frame_w)" = 2560 ]
check "serve logs the cap" grep -q 'live view frames at most 2560 px wide' "$T/serve.log"
# A far server is no reason to step down: the round trip is not transfer.
N0=$(steps | wc -l)
proxy '{"rtt": 150}'
sleep 25
proxy '{}'
DOWNS=$(steps | tail -n +$((N0 + 1)) | sed -E 's/.*step ([0-9]) -> ([0-9]).*/\1 \2/' | awk '$2 > $1' | wc -l)
echo "  150 ms round trip for 25 s: $DOWNS steps down, now step $(cur_step)"
check "150 ms round trip, no bandwidth limit: at most one step down ($DOWNS)" [ "$DOWNS" -le 1 ]
unwatch "$W1"
stop_venue
stop_serve
timeout 10 "$BIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 --live-max-width 100 > "$T/badcap.out" 2>&1
BADRC=$?
check "serve --live-max-width 100 refused (exit $BADRC: $(head -1 "$T/badcap.out"))" \
    eval '[ $BADRC != 0 ] && [ $BADRC != 124 ] && grep -q "live-max-width needs a width" "$T/badcap.out"'
start_serve "$BIN"
echo "  step trace:"
steps | sed 's/^/    /'

if [ -n "$OLD" ]; then
    log "o. mixed versions ($("$OLD" --version | awk '{print $2}'))"
    stop_serve
    start_serve "$OLD"
    launch_venue "$BIN"
    for _ in $(seq 100); do venue_log | grep -q 'no HTTP command channel' && break; sleep 0.2; done
    check "new start vs old serve: warning in the venue log" sh -c "cat '$VLOG'/anchorbolt-*.log | grep -q 'no HTTP command channel (HTTP 404'"
    N0=$(find "$DATA" -name 'heartbeat-*.jsonl' -path '*smoke*' -exec cat {} + 2>/dev/null | wc -l)
    sleep 8
    N1=$(find "$DATA" -name 'heartbeat-*.jsonl' -path '*smoke*' -exec cat {} + 2>/dev/null | wc -l)
    check "new start vs old serve: heartbeats still stored ($N0 -> $N1)" [ "$N1" -gt "$N0" ]
    check "new start vs old serve: warned once" [ "$(venue_log | grep -c 'no HTTP command channel')" = 1 ]
    stop_venue
    stop_serve
    start_serve "$BIN"
    launch_venue "$OLD"
    for _ in $(seq 250); do grep -q 'never polls the command channel' "$T/serve.log" && break; sleep 0.2; done
    check "old start vs new serve: serve says it once" [ "$(grep -c "'smoke' sends records but never polls" "$T/serve.log")" = 1 ]
    check "old start vs new serve: not reachable for commands" [ "$(field .live)" = false ]
    stop_venue
else
    log "o. skipped (no 0.9.x binary given)"
fi
stop_serve

echo
echo "live frames/s at the server:$FPS_OUT"
echo "summary:"
for r in "${RESULTS[@]}"; do echo "  $r"; done
[ $FAILS -eq 0 ]
