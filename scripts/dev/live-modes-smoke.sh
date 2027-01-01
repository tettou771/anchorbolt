#!/usr/bin/env bash
# Live view modes and the idle stop (Linux/macOS): `anchorbolt start` supervises a
# tiny fake TrussC app and streams through a small proxy that can limit the
# venue's upload to a local `anchorbolt-server serve`. Checks:
#   a. the mode: balanced when nobody picked one (/view reply, poll
#      headers); a pick through /view applies to the app, the last pick wins
#      and names who picked it; a bad mode is refused; the pick goes back to
#      balanced a while after live stopped (test hook: seconds, not 10 min)
#   b. speed: at most 1280 px; the fps target is 30, or the app's fps
#      (health) when lower but not under 10, and 30 while live input
#      comes; a tight upload steps the width down and holds the frame rate
#   c. balanced: at most 1920 px at 30 fps with room; a tight upload takes
#      the frame rate down to 10 first (30 -> 20 -> 15 -> 10, from the
#      venue's step trace), then the width, and 10 fps holds
#   d. detail: the window's own px (2560) past serve's default 1920 cap;
#      a browser asking for w=1200 still gets 2560; on a tight upload the width stays and
#      the app captures only what the link carries; an explicit
#      --live-max-width caps detail and balanced, and balanced stays within
#      1920 under a larger one
#   e. idle: a stream whose browser says idle past the limit closes within a
#      second and the venue stops; a stream whose browser stops sending
#      /view closes once its last input is past the limit; an idle poll is
#      refused (409) and keeps nothing wanted; fresh input resumes; a browser
#      that never says idle (an older dashboard) still counts; /api/me says
#      the limit (test hook: seconds)
#   f. --live-idle-minutes: 1 and 60 accepted, 0, 61 and garbage refused
#   h. the window size: the log says what the app sends (detail on a 2560
#      px window: "2560 px native"). The window in points rides with each frame (poll
#      X-Live-Window, the stream's "window"): from health, from the
#      capture's own metadata when health has no size yet (1924 px at 1.25
#      -> 1539 pt), and not at all when neither says
#   g. (with an older anchorbolt binary as the second argument: one binary
#      with start and serve, or a split build's venue binary with
#      anchorbolt-server next to it): probe /api/v/whoami to distinguish
#      a server without /api/v (404), development protocol 0 or older ranges (400).
#      Both directions refuse, stream nothing and keep supervising the app
#
#   scripts/dev/live-modes-smoke.sh <path to anchorbolt binary> [<older anchorbolt binary>]
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports. Needs python3, curl, jq. Takes about eight minutes.
# Checked SMOKE_<NAME> overrides (empty = unset); plain PORT etc. ignored; SMOKE_PORT_MIN / SMOKE_PORT_MAX set the range (lib/ports.sh).
set -u

BIN=${1:-}
PREV=${2:-}
if [ -z "$BIN" ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary> [<previous anchorbolt binary>]" >&2
    exit 2
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
# The fleet server is its own project and binary: this repository's
# server/bin/anchorbolt-server (or its .app bundle), or $ANCHORBOLT_SERVER.
source "$(cd "$(dirname "$0")" && pwd)/lib/portable.sh"
source "$(cd "$(dirname "$0")" && pwd)/lib/proto.sh"

SBIN=${ANCHORBOLT_SERVER:-$(ab_bin "$(cd "$(dirname "$0")/../.." && pwd)/server" anchorbolt-server)}
if [ ! -x "$SBIN" ]; then
    echo "no $SBIN: build server/ first, or set ANCHORBOLT_SERVER" >&2
    exit 2
fi
[ -n "$PREV" ] && PREV=$(cd "$(dirname "$PREV")" && pwd)/$(basename "$PREV")
for t in python3 curl jq; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done

source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT MCP_PORT PROXY_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-livemodes.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
# start looks for remote desktop tools under this (empty) root instead of the
# real install paths and PATH (a test hook), so a RustDesk / AnyDesk /
# TeamViewer installed on this machine is never run.
export ANCHORBOLT_TEST_RD_ROOT=$T/no-rdesk
mkdir -p "$ANCHORBOLT_TEST_RD_ROOT" "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME" "$T/app"
DATA=$T/data
VLOG=$T/venue-logs
URL=http://127.0.0.1:$PORT          # the dashboard side: straight to serve
VURL=http://127.0.0.1:$PROXY_PORT   # the venue side: through the proxy
PCONF=$T/proxy.json

SERVE_PID=
START_PID=
PROXY_PID=
WATCH_PIDS=()
FAILS=0
SKIPS=0
RESULTS=()

log() { echo "[$(date +%H:%M:%S)] $*"; }
result() {  # $1 = PASS/FAIL/SKIP, $2 = text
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
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}

trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

# The app: health and a fake JPEG screenshot whose size follows the asked
# width (never wider than the window, like TrussC) and quality, about like a
# real JPEG (200 KB at 1920 px and quality 75). Its text says "shot <n> ...
# w<width> q<quality>". $T/appmode (JSON, read per request): src [w, h] the
# window in px (default [2560, 1440]), fps the app's frame rate in health
# (default 60), delay ms a screenshot takes (default 0; calls at once each
# take that long, like a real app's capture pipeline), dpi the screenshot's
# dpiScale (default 2), srcmeta true: the screenshot also says sourceWidth /
# sourceHeight, nosize true: health says no width / height. Each screenshot
# call goes to $APP_SHOTS.
# It serves MCP like TrussC: 4 worker threads, each holding its connection
# while keep-alive lasts (5 s idle); more connections wait for a worker
# (scripts/dev/app-connections-smoke.sh checks start stays within them).
cat > "$T/app/smokeapp" <<'EOF'
#!/usr/bin/env -S python3 -I
import base64, http.server, json, queue, threading, os, time
port = int(os.environ["TRUSSC_MCP_PORT"])
open(os.environ["APP_PIDFILE"], "w").write(str(os.getpid()))
import subprocess
with open(os.environ["AB_CHILDREN"], "a") as f:
    f.write("%d %s\n" % (os.getpid(), subprocess.check_output(["ps", "-o", "lstart=", "-p", str(os.getpid())], env=dict(os.environ, LC_ALL="C")).decode().strip()))
t0 = time.time()
shot = [0]
TOOLS = ("tc_get_health", "tc_get_screenshot", "tc_mouse_click")
def mode():
    try:
        m = json.load(open(os.environ["APP_MODE"]))
    except Exception:
        m = {}
    src = m.get("src", [2560, 1440])
    return int(src[0]), int(src[1]), float(m.get("fps", 60)), float(m.get("delay", 0)), m
class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"   # keep-alive, like cpp-httplib
    timeout = 5                     # ...for 5 s idle
    def log_message(self, *a): pass
    def do_POST(self):
        req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        m, p = req.get("method"), req.get("params", {})
        name, args = p.get("name"), p.get("arguments", {})
        SRC_W, SRC_H, FPS, DELAY, M = mode()
        if m == "tools/list":
            res = {"tools": [{"name": n, "inputSchema": {"type": "object", "properties": {}}} for n in TOOLS]}
        elif name == "tc_get_health":
            hl = {"pid": os.getpid(), "fps": FPS, "width": SRC_W // 2, "height": SRC_H // 2,
                  "uptimeSec": time.time() - t0, "toolLevel": "Control"}
            if M.get("nosize"):
                del hl["width"], hl["height"]
            res = {"content": [{"type": "text", "text": json.dumps(hl)}]}
        elif name == "tc_get_screenshot":
            t_in = time.time()
            time.sleep(DELAY / 1000.0)
            shot[0] += 1
            w = min(int(args.get("width", SRC_W)), SRC_W)
            h = SRC_H * w // SRC_W
            q = int(args.get("quality", 75))
            tag = "shot %d %f w%d q%d " % (shot[0], time.time(), w, q)
            jpg = b"\xff\xd8" + tag.encode() + os.urandom(w * h * q // 780) + b"\xff\xd9"
            meta = {"width": w, "height": h, "dpiScale": M.get("dpi", 2)}
            if M.get("srcmeta"):
                meta.update(sourceWidth=SRC_W, sourceHeight=SRC_H)
            content = [{"type": "image", "mimeType": "image/jpeg", "data": base64.b64encode(jpg).decode()},
                       {"type": "text", "text": json.dumps(meta)}]
            with open(os.environ["APP_SHOTS"], "a") as f:
                f.write(json.dumps({"n": shot[0], "w": w, "q": q, "in": t_in, "out": time.time()}) + "\n")
            res = {"content": content}
        else:
            res = {"content": [{"type": "text", "text": "{}"}]}
        body = json.dumps({"jsonrpc": "2.0", "id": req.get("id"), "result": res}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        # Like cpp-httplib (no TCP_NODELAY): a body under 16 KB leaves with
        # the headers in one send, a larger one in a send of its own.
        if len(body) < 16384:
            self._headers_buffer.append(b"\r\n")
            self.wfile.write(b"".join(self._headers_buffer) + body)
            self._headers_buffer = []
        else:
            self.end_headers()
            self.wfile.write(body)
class Pool(http.server.HTTPServer):   # TrussC's MCP server: 4 workers
    request_queue_size = 64
    def __init__(self, *a):
        super().__init__(*a)
        self.q = queue.Queue()
        for _ in range(4):
            threading.Thread(target=self.work, daemon=True).start()
    def process_request(self, req, addr):
        self.q.put((req, addr))
    def work(self):
        while True:
            req, addr = self.q.get()
            try:
                self.finish_request(req, addr)
            except Exception:
                pass
            self.shutdown_request(req)
Pool(("127.0.0.1", port), H).serve_forever()
EOF
chmod +x "$T/app/smokeapp"
export APP_PIDFILE=$T/app.pid APP_MODE=$T/appmode APP_SHOTS=$T/shots.jsonl
appmode() { echo "$1" > "$APP_MODE"; }

# The proxy between venue and serve (settings read per request):
#   up_bps  bytes/s venue -> serve (request bodies), shared by every
#           connection like one link; 0 or unset = unlimited
# It also writes each live object of serve's replies to $T/live.jsonl
# (the newest last), so the checks can see what the venue was told.
cat > "$T/proxy.py" <<'EOF'
import http.client, http.server, json, socket, sys, threading, time
listen, target, conf, livelog = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3], sys.argv[4]
def settings():
    try:
        return json.load(open(conf))
    except Exception:
        return {}
class Link:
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
up = Link("up_bps")
seen = {"last": None}
class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def setup(self):
        super().setup()
        self.request.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    def relay(self, method):
        n = int(self.headers.get("Content-Length", 0) or 0)
        body = self.rfile.read(n) if n else None
        up.send(len(body or b""))
        conn = http.client.HTTPConnection("127.0.0.1", target, timeout=60)
        conn.connect()
        conn.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        hdrs = {k: v for k, v in self.headers.items() if k.lower() not in ("host", "connection")}
        conn.request(method, self.path, body=body, headers=hdrs)
        r = conn.getresponse()
        data = r.read()
        if r.status == 200 and self.path.startswith("/api/v/") and \
                self.path.endswith(("/control", "/live")):
            try:
                live = json.loads(data).get("live")
                key = json.dumps(live, sort_keys=True)
                if isinstance(live, dict) and key != seen["last"]:
                    seen["last"] = key
                    with open(livelog, "a") as f:
                        f.write(key + "\n")
            except Exception:
                pass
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
python3 -I "$T/proxy.py" "$PROXY_PORT" "$PORT" "$PCONF" "$T/live.jsonl" > "$T/proxy.log" 2>&1 &
PROXY_PID=$!; ab_track_pid "$PROXY_PID"
last_live() { tail -1 "$T/live.jsonl" 2>/dev/null; }

start_serve() {  # $1 = binary, rest = extra args; env passes through
    local b=$1; shift
    ab_serve_open_args "$b" || { echo "cannot read serve help" >&2; exit 1; }
    "$b" serve ${AB_SERVE_OPEN[@]+"${AB_SERVE_OPEN[@]}"} --data "$DATA" --port "$PORT" --bind 127.0.0.1 "$@" >> "$T/serve.log" 2>&1 &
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
field() { curl -s --max-time 2 "$URL/api/apps" | jq -r ".[] | select(.id == \"smoke\") | $1"; }
launch_venue() {  # $1 = binary
    rm -f "$T/app.pid"
    "$1" start -p "$T/app/smokeapp" --watchdog-timeout 0 --port "$MCP_PORT" \
        --log-dir "$VLOG" --thumb-interval 0 --server "$VURL" --token "$TOKEN" >> "$T/start.log" 2>&1 &
    START_PID=$!; ab_track_pid "$START_PID"
}
start_venue() {  # $1 = binary (default this one); waits until the server sees it
    launch_venue "${1:-$BIN}"
    local deadline=$((SECONDS + 60))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$START_PID" 2>/dev/null && kill -0 "$SERVE_PID" 2>/dev/null && kill -0 "$PROXY_PID" 2>/dev/null || break
        local a; a=$(app_pid)
        [ -n "$a" ] && [ "$(field .live)" = true ] && [ "$(field '.health.app.pid // .health.venue.pid // empty')" = "$a" ] && return 0
        sleep 0.2
    done
    echo "venue never reachable within 60 s; see $T/start.log, $T/serve.log and $T/proxy.log" >&2
    exit 1
}
stop_venue() {
    [ -n "$START_PID" ] || return 0
    kill -TERM "$START_PID" 2>/dev/null; ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
}
le() { python3 -c "import sys; sys.exit(0 if float('${1:-99}') <= float('$2') else 1)"; }

# A browser in the background: polls /api/live like the dashboard (~9 fps).
# $1 = viewer id, $2 = extra query (w=..., idle=...); WCOOKIE (env) = an
# operator token to send. Sets WATCH.
watch_live() {
    local q="v=$1"; [ -n "${2:-}" ] && q="$q&$2"
    local ck=${WCOOKIE:-}
    ( while :; do curl -s -o /dev/null --max-time 5 ${ck:+-H "Cookie: abtoken=$ck"} "$URL/api/live/smoke?$q"; sleep 0.11; done ) >/dev/null 2>&1 &
    WATCH=$!; ab_track_pid "$WATCH"
    WATCH_PIDS+=("$WATCH")
}
unwatch() { kill "$1" 2>/dev/null; ab_wait_or_fail "$1" 10; wait "$1" 2>/dev/null; }
frame_w() { curl -s --max-time 5 "$URL/api/live/smoke?v=probe" | grep -ao ' w[0-9]* q[0-9]* ' | head -1 | tr -dc '0-9 ' | awk '{print $1}'; }
seq_now() { curl -s --max-time 5 -o /dev/null -D - "$URL/api/live/smoke?v=probe" | tr -d '\r' | awk -F': ' 'tolower($1) == "x-live-seq" {print $2}'; }
server_fps() {  # frames/s stored at the server over $1 seconds
    local s0 s1 t0 t1
    s0=$(seq_now); t0=$(ab_date now seconds); sleep "$1"
    s1=$(seq_now); t1=$(ab_date now seconds)
    python3 -c "print('%.1f' % ((${s1:-0} - ${s0:-0}) / ($t1 - $t0)))"
}
await_condition() {  # seconds, precondition description, command...
    local seconds=$1 what=$2 deadline; shift 2
    deadline=$((SECONDS + seconds))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$SERVE_PID" 2>/dev/null && kill -0 "$PROXY_PID" 2>/dev/null || break
        if [ -n "$START_PID" ]; then kill -0 "$START_PID" 2>/dev/null || break; fi
        "$@" && return 0
        sleep 0.2
    done
    result FAIL "precondition: $what within $seconds s; see $T/start.log, $T/serve.log and $T/proxy.log"
    exit 1
}
frame_is() { [ "$(frame_w)" = "$1" ]; }
wait_w() { await_condition "$2" "ladder never reached $1 px" frame_is "$1"; }
live_field_is() { [ "$(last_live | jq -r "$1")" = "$2" ]; }
health_fps_is() { [ "$(field "(.health.app.fps // 0) == $1")" = true ]; }  # 20 and 20.0 alike
cap_rate() {  # captures/s the app made in the last $1 s; with $2 = most: the most at once
    python3 -I - "$T/shots.jsonl" "$1" "${2:-}" <<'PY'
import json, sys, time
secs = float(sys.argv[2])
now = time.time()
L = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]
L = [x for x in L if x["out"] >= now - secs]
if sys.argv[3] == "most":
    ev = sorted([(x["in"], 1) for x in L] + [(x["out"], -1) for x in L])
    cur = most = 0
    for _, d in ev:
        cur += d
        most = max(most, cur)
    print(most)
else:
    print("%.1f" % (len(L) / secs))
PY
}
# The app takes 80 ms a capture: still ~30 a second, calls overlapping (2-3
# at once). $1 = the mode's name for the message.
in_flight() {
    appmode '{"delay": 80}'
    sleep 4
    local r m; r=$(cap_rate 5); m=$(cap_rate 5 most)
    check "$1, 80 ms a capture: still ~30 a second ($r/s), calls overlap ($m at once, at most 3)" \
        eval 'le 26 "$r" && [ "$m" -ge 2 ] && [ "$m" -le 3 ]'
    appmode '{}'
}
# The venue's step changes since STEP_BASE: "<from> <to> <px> <fps>" per line.
step_mark() { STEP_BASE=$(grep -c 'live view: step' "$T/start.log"); }
steps() {
    grep 'live view: step' "$T/start.log" | tail -n +$((STEP_BASE + 1)) |
        sed -E 's/.*step ([0-9]+) -> ([0-9]+) \((.*, )?(<= )?([0-9]+) px( native)?, quality [0-9]+, ([0-9]+) fps\).*/\1 \2 \5 \7/'
}
step_is() {
    local l; l=$(steps | tail -1)
    [ -n "$l" ] && awk "{ exit !($1) }" <<<"$l"
}
wait_steps() { await_condition "$2" "ladder never reached $1" step_is "$1"; }
view() {  # $1 = JSON body for POST /api/live/smoke/view; $2 = cookie; prints the reply body
    curl -s --max-time 30 -X POST -H 'Content-Type: application/json' ${2:+-H "Cookie: abtoken=$2"} -d "$1" "$URL/api/live/smoke/view"
}
view_code() {
    curl -s -o /dev/null -w '%{http_code}' -X POST -H 'Content-Type: application/json' -d "$1" "$URL/api/live/smoke/view"
}
set_mode() { view "{\"v\":\"setter\",\"idle\":0,\"mode\":\"$1\"}" > /dev/null; }

# The stream reader: records until the stream ends or <secs> pass.
cat > "$T/stream.py" <<'PY'
import http.client, json, os, struct, sys, time
port, query, secs = int(sys.argv[1]), sys.argv[2], float(sys.argv[3])
c = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
c.request("GET", "/api/live/smoke/stream?" + query)
r = c.getresponse()
n, t0, win = 0, time.time(), None
progress = sys.argv[4] if len(sys.argv) > 4 else None
try:
    while r.status == 200 and time.time() - t0 < secs:
        k = struct.unpack(">I", r.read(4))[0]
        h = json.loads(r.read(k))
        r.read(h["frame"] + (h["crop"]["bytes"] if "crop" in h else 0))
        win = h.get("window")
        n += 1
        if progress:
            # Renamed into place: a reader never finds the file empty.
            with open(progress + ".tmp", "w") as f:
                f.write(str(n))
            os.replace(progress + ".tmp", progress)
except Exception:
    pass
print(json.dumps({"status": r.status, "n": n, "opened": t0, "ended": time.time(), "window": win}))
PY
stream() { python3 -I "$T/stream.py" "$PORT" "$@"; }

# ---------------------------------------------------------------------------
log "temp dir $T, serve port $PORT, proxy $PROXY_PORT, binary $BIN"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] || { echo "token minting failed" >&2; exit 1; }

log "a. the mode: default, last pick wins, reset"
ANCHORBOLT_TEST_LIVE_MODE_RESET_SEC=6 start_serve "$SBIN"
await_condition 30 'proxy did not start' curl -s --max-time 2 -o /dev/null "$VURL/"
appmode '{}'
start_venue
R=$(view '{"v":"a0","idle":0}')
check "nobody picked a mode: /view says balanced, by nobody ($R)" \
    eval '[ "$(jq -r "[.mode, .by, .atMs, .watching] | join(\" \")" <<<"$R")" = "balanced  0 true" ]'
watch_live a1 "idle=0"; W=$WATCH
await_condition 30 'venue never received balanced mode' live_field_is '.mode // empty' balanced
check "the venue is told live.mode balanced, maxWidthSet false ($(last_live))" \
    eval '[ "$(last_live | jq -r "[.mode, .maxWidthSet] | join(\" \")")" = "balanced false" ]'
H=$(curl -s -o /dev/null -D - "$URL/api/live/smoke?v=a2&idle=0" | tr -d '\r' | awk -F': ' 'tolower($1) == "x-live-mode" {print $2}')
check "the poll says X-Live-Mode: balanced (got $H)" [ "$H" = balanced ]
"$SBIN" token operator new keeper --role admin --data "$DATA" > /dev/null
ALICE=$("$SBIN" token operator new alice --role operator --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1)
BOB=$("$SBIN" token operator new bob --role operator --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1)
WCOOKIE=$ALICE watch_live a4 "idle=0"; WA=$WATCH   # with operators, the first watcher needs a login
RA=$(view '{"v":"alice","idle":0,"mode":"speed"}' "$ALICE")
check "an operator picks speed: the reply says speed by alice ($RA)" \
    eval '[ "$(jq -r "[.mode, .by] | join(\" \")" <<<"$RA")" = "speed alice" ] && [ "$(jq .atMs <<<"$RA")" -gt 0 ]'
RB=$(view '{"v":"bob","idle":0,"mode":"detail"}' "$BOB")
RA2=$(view '{"v":"alice","idle":0}' "$ALICE")
check "then bob picks detail: the last pick wins, for alice too ($RA2)" \
    eval '[ "$(jq -r "[.mode, .by] | join(\" \")" <<<"$RB")" = "detail bob" ] && [ "$(jq -r "[.mode, .by] | join(\" \")" <<<"$RA2")" = "detail bob" ]'
H=$(curl -s -o /dev/null -D - -H "Cookie: abtoken=$ALICE" "$URL/api/live/smoke?v=alice&idle=0" | tr -d '\r' |
    awk -F': ' 'tolower($1) == "x-live-mode" || tolower($1) == "x-live-mode-by" {printf "%s ", $2}')
check "the poll says X-Live-Mode: detail, X-Live-Mode-By: bob (got $H)" [ "$H" = "detail bob " ]
check "a mode that does not exist is refused (400)" \
    [ "$(curl -s -o /dev/null -w '%{http_code}' -X POST -H 'Content-Type: application/json' -H "Cookie: abtoken=$ALICE" \
         -d '{"v":"alice","mode":"turbo"}' "$URL/api/live/smoke/view")" = 400 ]
check "...and so is one with no login (401)" \
    [ "$(view_code '{"v":"x","mode":"speed"}')" = 401 ]
await_condition 30 'venue never received detail mode' live_field_is .mode detail
check "the venue is told live.mode detail ($(last_live | jq -c .))" [ "$(last_live | jq -r .mode)" = detail ]
check "serve logs the pick" grep -q 'live view of smoke: mode detail (by bob)' "$T/serve.log"
"$SBIN" token operator revoke alice --data "$DATA" > /dev/null
"$SBIN" token operator revoke bob --data "$DATA" > /dev/null
"$SBIN" token operator revoke keeper --data "$DATA" > /dev/null   # open mode again
check "open mode: the pick is by 'open' ($(view '{"v":"o","idle":0,"mode":"speed"}' | jq -c .))" \
    [ "$(view '{"v":"o","idle":0}' | jq -r .by)" = open ]
unwatch "$W"
unwatch "$WA"
# Nobody watching: live stops 5 s later, the pick lapses 6 s after that (test hook).
sleep 13
R=$(view '{"v":"a3","idle":0}')
check "after live stopped (and the reset time passed): balanced again ($R)" \
    eval '[ "$(jq -r "[.mode, .by] | join(\" \")" <<<"$R")" = "balanced " ]'
set_mode detail
sleep 3
check "within the reset time the pick stays ($(view '{"v":"a3","idle":0}' | jq -r .mode))" \
    [ "$(view '{"v":"a3","idle":0}' | jq -r .mode)" = detail ]
stop_venue
stop_serve

log "b. speed"
start_serve "$SBIN"
appmode '{}'
: > "$T/shots.jsonl"
start_venue
set_mode speed
watch_live b1 "idle=0"; W=$WATCH
step_mark
wait_w 1280 90
check "speed with room: 1280 px frames of a 2560 px window (got $(frame_w))" [ "$(frame_w)" = 1280 ]
R=$(cap_rate 4)
check "speed, app at 60 fps: ~30 captures a second ($R/s)" eval 'le 26 "$R" && le "$R" 32'
in_flight speed
appmode '{"fps": 20}'
await_condition 15 'health never reported 20 fps' health_fps_is 20
sleep 1
sleep 4  # collect a full four-second capture sample after the health transition
R=$(cap_rate 4)
check "speed, app at 20 fps (health): ~20 captures a second ($R/s)" eval 'le 17 "$R" && le "$R" 22'
appmode '{"fps": 2}'
await_condition 15 'health never reported 2 fps' health_fps_is 2
sleep 1
sleep 4  # collect a full four-second capture sample after the health transition
R=$(cap_rate 4)
check "speed, an idle app at 2 fps (health): not under 10 captures a second ($R/s)" eval 'le 8.5 "$R" && le "$R" 12.5'
# Someone drives the app (live input): the full 30 again.
( while :; do
    code=$(curl -s --max-time 10 -o /dev/null -w '%{http_code}' -X POST -H 'Content-Type: application/json' \
      -d '{"tool":"tc_mouse_move","args":{"x":1,"y":1}}' "$URL/api/input/smoke")
    [ "$code" != 202 ] || touch "$T/input-started"
    sleep 0.25
  done ) &
IP=$!; ab_track_pid "$IP"; WATCH_PIDS+=("$IP")
await_condition 30 'live input was never queued' test -e "$T/input-started"
sleep 3  # sample 2.5 s with input flowing, including one control poll to deliver it
R=$(cap_rate 2.5)
unwatch "$IP"
check "speed, app at 2 fps but live input coming: ~30 captures a second ($R/s)" le 25 "$R"
appmode '{}'
await_condition 15 'health never restored 60 fps' health_fps_is 60
proxy '{"up_bps": 300000}'
wait_steps '$3 <= 480' 70
sleep 6
F=$(server_fps 5)
echo "  speed, 300 KB/s up: steps $(steps | tr '\n' ';'), now $(frame_w) px at $F frames/s"
check "speed, tight upload: the width goes down (now $(frame_w) px)" eval '[ "$(frame_w)" -le 480 ]'
check "speed, tight upload: every step keeps 30 fps ($(steps | awk '{print $4}' | sort -u | tr '\n' ' '))" \
    eval '[ "$(steps | awk "\$4 != 30" | ab_count)" = 0 ]'
check "speed, tight upload: the frame rate holds ($F frames/s at the server)" le 24 "$F"
proxy '{}'
unwatch "$W"
stop_venue

log "c. balanced"
: > "$T/shots.jsonl"
start_venue
set_mode balanced
watch_live c1 "idle=0"; W=$WATCH
step_mark
wait_w 1920 30
check "balanced with room: 1920 px frames (got $(frame_w))" [ "$(frame_w)" = 1920 ]
wait_steps '$2 == 0' 90
sleep 4
R=$(cap_rate 4)
check "balanced at the top step: ~30 captures a second ($R/s)" le 26 "$R"
in_flight balanced
step_mark
proxy '{"up_bps": 300000}'
wait_steps '$3 <= 640' 100
sleep 8
F=$(server_fps 5)
TR=$(steps | tr '\n' ';')
echo "  balanced, 300 KB/s up: steps $TR now $(frame_w) px at $F frames/s"
# The trace: fps down to 10 while at 1920 px, only then the width.
ORDER=$(steps | awk 'BEGIN { bad = 0; seen10 = 0 } { if ($3 < 1920 && !seen10) bad = 1; if ($4 == 10) seen10 = 1 } END { print bad }')
check "balanced, tight upload: the fps goes 30 -> 20 -> 15 -> 10 before the width ($TR)" \
    eval '[ "$ORDER" = 0 ] && [ "$(steps | head -3 | awk "{print \$4}" | tr "\n" " ")" = "20 15 10 " ]'
check "balanced, tight upload: then the width goes down, at 10 fps (now $(frame_w) px)" \
    eval '[ "$(frame_w)" -le 960 ] && [ "$(steps | tail -1 | awk "{print \$4}")" = 10 ]'
check "balanced, tight upload: 10 fps holds ($F frames/s at the server)" eval 'le 8 "$F" && le "$F" 11.5'
proxy '{}'
unwatch "$W"
stop_venue

log "d. detail"
: > "$T/shots.jsonl"
start_venue
set_mode detail
watch_live d1 "idle=0"; W=$WATCH
wait_w 2560 30
check "detail: the window's own 2560 px, past serve's default 1920 cap (got $(frame_w))" [ "$(frame_w)" = 2560 ]
check "detail: the venue is told maxWidthSet false, serverMaxWidth 1920 ($(last_live | jq -c .))" \
    eval '[ "$(last_live | jq -r "[.maxWidth, .maxWidthSet, .serverMaxWidth] | join(\" \")")" = "1920 false 1920" ]'
watch_live d2 "idle=0&w=1200"; W2=$WATCH
await_condition 30 'venue never received maxWidth 1200' live_field_is .maxWidth 1200
wait_w 2560 30
check "detail: a browser at w=1200 still gets the full 2560 px (got $(frame_w), told $(last_live | jq -c '[.maxWidth, .serverMaxWidth]'))" \
    eval '[ "$(frame_w)" = 2560 ] && [ "$(last_live | jq -r .maxWidth)" = 1200 ]'
unwatch "$W2"
proxy '{"up_bps": 1000000}'
sleep 12
F=$(server_fps 6)
R=$(cap_rate 6)
echo "  detail, 1 MB/s up: $(frame_w) px, $F frames/s at the server, $R captures/s"
check "detail, tight upload: the width stays (got $(frame_w))" [ "$(frame_w)" = 2560 ]
check "detail, tight upload: the frame rate is what the link carries ($F frames/s; 2560 px frames are ~380 KB)" \
    eval 'le 1.2 "$F" && le "$F" 4'
check "detail, tight upload: the app captures only that ($R captures/s for $F frames/s)" \
    le "$R" "$(python3 -c "print($F * 1.5 + 1)")"
check "detail: no step changes ($(grep -c 'live view: step .*detail' "$T/start.log"))" \
    [ "$(grep -c 'live view: step .*detail' "$T/start.log")" = 0 ]
proxy '{}'
unwatch "$W"
stop_venue
stop_serve
start_serve "$SBIN" --live-max-width 1600
start_venue
watch_live d3 "idle=0"; W=$WATCH
set_mode detail
wait_w 1600 30
check "--live-max-width 1600 set explicitly: detail keeps it (got $(frame_w))" [ "$(frame_w)" = 1600 ]
check "...the venue is told maxWidthSet true" [ "$(last_live | jq -r .maxWidthSet)" = true ]
set_mode balanced
await_condition 30 'venue never received capped balanced mode' live_field_is .mode balanced
frame_at_most() { local w; w=$(frame_w); [ -n "$w" ] && [ "$w" -le "$1" ]; }
await_condition 30 'balanced frame did not respect width cap 1600' frame_at_most 1600
check "...and balanced is capped by it too (got $(frame_w))" eval '[ "$(frame_w)" -le 1600 ]'
unwatch "$W"
stop_venue
stop_serve
start_serve "$SBIN" --live-max-width 2560
start_venue
watch_live d4 "idle=0"; W=$WATCH
set_mode detail
wait_w 2560 30
check "--live-max-width 2560: detail 2560 (got $(frame_w))" [ "$(frame_w)" = 2560 ]
set_mode balanced
wait_w 1920 30
check "--live-max-width 2560: balanced stays within 1920 (got $(frame_w))" [ "$(frame_w)" = 1920 ]
set_mode speed
wait_w 1280 30
check "--live-max-width 2560: speed stays within 1280 (got $(frame_w))" [ "$(frame_w)" = 1280 ]
unwatch "$W"
stop_venue
stop_serve

log "h. the window size"
win_hdr() {
    local headers
    headers=$(curl -sf --max-time 2 -o /dev/null -D - "$URL/api/live/smoke?v=probe") || return 1
    tr -d '\r' <<<"$headers" | awk -F': ' 'tolower($1) == "x-live-window" {print $2}'
}
window_is() { local header; header=$(win_hdr) || return 1; [ "$header" = "$1" ]; }
wait_win() { await_condition "$2" "window metadata never became '$1'" window_is "$1"; }
appmode '{}'
start_serve "$SBIN"
start_venue
watch_live h1 "idle=0"; W=$WATCH
wait_w 1920 30
ML=$(grep -c 'live view: mode' "$T/start.log")
set_mode detail
wait_w 2560 30
check "detail: the window's own 2560 px (got $(frame_w))" [ "$(frame_w)" = 2560 ]
check "...and the log says the native width ($(grep 'live view: mode' "$T/start.log" | tail -1 | sed 's/.*live view/live view/'))" \
    eval 'grep "live view: mode" "$T/start.log" | tail -n +$((ML + 1)) | grep -q "detail, step 0 (2560 px native, "'
wait_win "1280,720,2" 30
check "poll: X-Live-Window from health, points (got $(win_hdr))" [ "$(win_hdr)" = "1280,720,2" ]
stream "w=1920&v=h2&idle=0" 3 > "$T/h2.json"
check "stream: the record header's window ($(jq -c .window "$T/h2.json"))" \
    jq -e '.window == {"width": 1280, "height": 720, "dpiScale": 2}' "$T/h2.json" > /dev/null
appmode '{"src": [1924, 1082], "dpi": 1.25, "srcmeta": true, "nosize": true}'
wait_win "1539,866,1.25" 30
check "no size in health: from the capture's own px / dpiScale, 1924 px at 1.25 -> 1539 pt (got $(win_hdr))" \
    [ "$(win_hdr)" = "1539,866,1.25" ]
appmode '{"src": [1924, 1082], "dpi": 1.25, "nosize": true}'
wait_win "" 30
check "neither says: no X-Live-Window (got '$(win_hdr)')" [ -z "$(win_hdr)" ]
appmode '{}'
unwatch "$W"
stop_venue
stop_serve

log "e. idle"
ANCHORBOLT_TEST_LIVE_IDLE_SEC=6 start_serve "$SBIN"
check "/api/me says the idle limit ($(curl -s "$URL/api/me" | jq -c .liveIdleSec))" \
    [ "$(curl -s "$URL/api/me" | jq .liveIdleSec)" = 6 ]
start_venue
set_mode balanced
STOPS=$(grep -c 'live stream stopped' "$T/start.log")
stream "w=960&v=e1&idle=0" 60 "$T/e1.progress" > "$T/e1.json" &
SP1=$!; ab_track_pid "$SP1"; WATCH_PIDS+=("$SP1")
stream_has_frames() { [ "$(cat "$T/e1.progress" 2>/dev/null)" -gt 5 ] 2>/dev/null; }
E1_READY= E1_STATE="still open" E1_T0=$SECONDS
DEADLINE=$((SECONDS + 30))
while [ "$SECONDS" -lt "$DEADLINE" ]; do
    kill -0 "$SP1" 2>/dev/null || { E1_STATE=ended; break; }
    stream_has_frames && { E1_READY=1; break; }
    sleep 0.1
done
[ -n "$E1_READY" ] || {
    result FAIL "precondition: idle-test stream $E1_STATE after about $((SECONDS - E1_T0)) s with $(cat "$T/e1.progress" 2>/dev/null || echo 0) frames, more than 5 wanted; see $T/e1.json and $T/start.log"
    exit 1
}
python3 -I - "$PORT" > "$T/e1-view.json" <<'PYVIEW'
import http.client, json, sys, time
c = http.client.HTTPConnection("127.0.0.1", int(sys.argv[1]), timeout=30)
sent = time.time()
c.request("POST", "/api/live/smoke/view", '{"v":"e1","w":960,"idle":30}',
          {"Content-Type": "application/json"})
r = c.getresponse()
body = r.read()
received = time.time()
print(json.dumps({"reply": json.loads(body), "sent": sent, "received": received}))
PYVIEW
[ "$?" = 0 ] || { result FAIL "precondition: idle view request failed"; exit 1; }
R=$(jq -c .reply "$T/e1-view.json")
RT=$(jq .received "$T/e1-view.json")
ab_wait_or_fail "$SP1" 180; wait "$SP1"
python3 -I - "$T/e1.json" "$T/e1-view.json" <<'PYORDER'
import json, sys
stream, view = (json.load(open(p)) for p in sys.argv[1:])
sys.exit(0 if stream["ended"] >= view["sent"] else 1)
PYORDER
[ "$?" = 0 ] || { result FAIL "precondition: stream ended before the idle view request"; exit 1; }
EA=$(python3 -c "print('%.1f' % ($(jq .ended "$T/e1.json") - $RT))")
check "/view says idle past the limit: not watching ($R), its stream closes within 1 s (${EA}s, $(jq .n "$T/e1.json") frames)" \
    eval '[ "$(jq .watching <<<"$R")" = false ] && le "$EA" 1 && [ "$(jq .n "$T/e1.json")" -gt 5 ]'
stream_stopped() { [ "$(grep -c 'live stream stopped' "$T/start.log")" -gt "$STOPS" ]; }
await_condition 30 'venue did not stop its live stream' stream_stopped
check "...and the venue stops (nobody else watching)" [ "$(grep -c 'live stream stopped' "$T/start.log")" -gt "$STOPS" ]
C=$(curl -s -o /dev/null -w '%{http_code}' "$URL/api/live/smoke/stream?v=e1&idle=30")
check "an idle browser's stream is refused (409, got $C)" [ "$C" = 409 ]
STOPS=$(grep -c 'live stream started' "$T/start.log")
watch_live e2 "idle=30"; W=$WATCH
sleep 4
C=$(curl -s -o /dev/null -w '%{http_code}' "$URL/api/live/smoke?v=e2&idle=30")
check "an idle poll is refused (409, got $C) and starts nothing" \
    eval '[ "$C" = 409 ] && [ "$(grep -c "live stream started" "$T/start.log")" = "$STOPS" ]'
unwatch "$W"
R=$(view '{"v":"e1","w":960,"idle":0}')
S=$(stream "w=960&v=e1&idle=0" 20)
check "fresh input resumes: watching again ($(jq .watching <<<"$R")), the stream brings frames ($(jq -c . <<<"$S"))" \
    eval '[ "$(jq .watching <<<"$R")" = true ] && [ "$(jq .status <<<"$S")" = 200 ] && [ "$(jq .n <<<"$S")" -gt 5 ]'
# No /view at all after the open: the last input ages past the limit on its own.
S=$(stream "w=960&v=e3&idle=2" 20)
EA=$(python3 -I -c "print('%.1f' % ($(jq .ended <<<"$S") - $(jq .opened <<<"$S")))")
check "a stream whose browser says nothing more closes once its last input is past the limit (${EA}s, input 2 s old at the open, limit 6 s)" \
    eval 'le 3 "$EA" && le "$EA" 5.5'
# An older dashboard never says idle: it counts as before.
watch_live e4 ""; W=$WATCH
sleep 12
S1=$(curl -s -o /dev/null -D - "$URL/api/live/smoke?v=e4" | tr -d '\r' | awk -F': ' 'tolower($1) == "x-live-seq" {print $2}')
sleep 1
S2=$(curl -s -o /dev/null -D - "$URL/api/live/smoke?v=e4" | tr -d '\r' | awk -F': ' 'tolower($1) == "x-live-seq" {print $2}')
check "a poll without idle (an older dashboard) still gets frames past the limit (seq $S1 -> $S2)" \
    eval '[ -n "$S1" ] && [ -n "$S2" ] && [ "$S2" -gt "$S1" ]'
unwatch "$W"
S=$(stream "w=960&v=e5" 10)
check "...and so does a stream without idle ($(jq .n <<<"$S") frames in 10 s)" le 100 "$(jq .n <<<"$S")"
stop_venue
stop_serve

log "f. --live-idle-minutes"
for v in 0 61 abc; do
    ab_timeout 10 "$SBIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 --live-idle-minutes "$v" > "$T/bad.out" 2>&1
    RC=$?
    check "--live-idle-minutes $v refused (exit $RC: $(head -1 "$T/bad.out"))" \
        eval '[ $RC != 0 ] && [ $RC != 124 ] && grep -q "live-idle-minutes needs a number of minutes from 1 to 60" "$T/bad.out"'
done
for v in 1 60; do
    : > "$T/serve.log"
    start_serve "$SBIN" --live-idle-minutes "$v"
    check "--live-idle-minutes $v accepted (/api/me $(curl -s "$URL/api/me" | jq .liveIdleSec))" \
        eval '[ "$(curl -s "$URL/api/me" | jq .liveIdleSec)" = $((v * 60)) ] && grep -q "after $((v * 60)) s without input" "$T/serve.log"'
    stop_serve
done
start_serve "$SBIN"
check "default: 5 minutes ($(curl -s "$URL/api/me" | jq .liveIdleSec))" [ "$(curl -s "$URL/api/me" | jq .liveIdleSec)" = 300 ]
stop_serve

if [ -n "$PREV" ]; then
    log "g. an older version ($("$PREV" --version | awk '{print $2}')) on either side"
    PREVS=$(dirname "$PREV")/anchorbolt-server
    [ -x "$PREVS" ] || PREVS=$PREV
    MISMATCH='the fleet server does not take this venue'
    NOAPI='HTTP 404): this server has no /api/v venue endpoints: it runs an older AnchorBolt, or --server is not a fleet server'
    L0=$(grep -c "$MISMATCH" "$T/start.log")
    start_serve "$PREVS"
    OLD_KIND=$(ab_old_proto_kind "$URL" "$TOKEN" "$T/old-probe.json") || exit 1
    if [ "$OLD_KIND" != no-api ]; then
        NOAPI='Upgrade AnchorBolt on the fleet server.'
    fi
    launch_venue "$BIN"
    watch_live g1 "idle=0"; W=$WATCH
    mismatch_seen() { [ "$(grep -c "$MISMATCH" "$T/start.log")" -gt "$L0" ]; }
    await_condition 30 'venue mismatch diagnostic never appeared' mismatch_seen
    sleep 60  # one full refused-control retry interval before checking it was said only once
    grep "$MISMATCH" "$T/start.log" | tail -1 | sed 's/^/  venue: /'
    check "this venue vs an older serve ($OLD_KIND): refusal said once ($(( $(grep -c "$MISMATCH" "$T/start.log") - L0 )))" \
        eval '[ $(( $(grep -c "$MISMATCH" "$T/start.log") - L0 )) = 1 ] && grep "$MISMATCH" "$T/start.log" | tail -1 | grep -qF "$NOAPI"'
    check "...no live frames (got '$(frame_w)'), the app still supervised" \
        eval '[ -z "$(frame_w)" ] && [ -n "$(app_pid)" ] && kill -0 "$(app_pid)" 2>/dev/null'
    unwatch "$W"
    stop_venue
    stop_serve
    start_serve "$SBIN"
    OLD_LOG0=$(ab_count < "$T/start.log")
    launch_venue "$PREV"
    watch_live g2 "idle=0"; W=$WATCH
    sleep 12
    if [ "$OLD_KIND" = no-api ]; then
        check "an older venue vs this serve: its old paths get 404" \
            eval '[ "$(curl -s --max-time 5 -o /dev/null -w "%{http_code}" -X POST -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" -d "{}" "$URL/api/control/smoke")" = 404 ]'
    else
        old_mismatch() { tail -n +"$((OLD_LOG0 + 1))" "$T/start.log" | grep -qF 'Upgrade AnchorBolt on the venue.'; }
        check "older venue ($OLD_KIND) receives this server's mismatch message" ab_wait_until 30 old_mismatch
    fi
    check "...no live frames (got '$(frame_w)'), not reachable for commands" \
        eval '[ -z "$(frame_w)" ] && [ "$(field .live)" = false ]'
    unwatch "$W"
    stop_venue
    stop_serve
else
    result SKIP "g. older-version compatibility: no older binary given"
fi

echo
echo "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
[ $FAILS = 0 ]
