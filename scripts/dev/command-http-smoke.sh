#!/usr/bin/env bash
# HTTP command channel smoke test (Linux/macOS): `anchorbolt start` supervises a tiny
# fake TrussC app (MCP tools that log what they were asked) and talks to a
# local `anchorbolt-server serve` through a small proxy that can delay paths, add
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
#   r. live input while the app is down: the failure is logged once; once
#      the app is back, input reaches it again within ~2 s ("live input
#      works again"); input queued longer than 3 s (behind a slow call)
#      is still dropped
#   k. records and logs slowed down by 8 s do not delay commands
#   l. --no-screenshots: live refused by the server, image calls by the venue
#   m. old WebSocket options (start --ws-url/--ws-port, config wsUrl/wsPort,
#      serve --ws-port) warn and are ignored
#   n. adaptive live view (balanced, the default mode): with room the venue
#      steps up to the top step at the 1920 px default cap; a tight upload
#      limit steps it down (frame rate first, then width) until the frame
#      rate recovers, and removing the limit steps it back up; a browser's
#      ?w= caps the frames (and stops capping once it leaves); serve
#      --live-max-width lowers the cap; a 150 ms round trip alone costs at
#      most one step (the step trace is printed)
#   p. full-resolution crop (TrussC #2002 `crop`, emulated by the app): only
#      while a browser's mouse is over the frame, only when the frame is
#      scaled down and narrower than the browser's shown width (fw; garbage
#      or none = crop as before), only for an app whose schema has crop; then with every
#      capture; rect math at the centre, the edges, dpiScale 1 and 2, a window
#      lower than the crop; crop and frame paired in one response; the browser
#      that moved last wins; an app that ignores crop is asked once; the
#      ladder still steps down under a 250 KB/s upload limit with crops on
#   q. 30 fps (speed mode): the app asked ~30 times a second, also when a
#      capture takes 80 ms (calls overlap, at most 3); the stream (GET /api/live/<id>/stream): its
#      headers and record form, ~30 frames a second, the crop in the record
#      for a browser whose /view says its mouse is over the frame; /view sets
#      the width cap and the focus, and lapses; a slow reader gets frames
#      skipped, not a backlog; 32 streams at once, the 33rd refused with 503
#      while other requests still answer; a stream alone keeps the venue
#      streaming (live.fps is gone from the wire: the venue targets 30); serve stops promptly with a stream open; a stream whose operator
#      token is revoked ends within a few seconds. A serve started with
#      ANCHORBOLT_TEST_NO_NOTSENT_LOWAT=1 (test only: leaves TCP_NOTSENT_LOWAT
#      off, standing in for a platform without it, e.g. Windows) queues
#      records for a slow reader; the dashboard detects that by the records'
#      age and reopens the stream (checked in the browser, not here)
#   o. versions: proto 0 means both sides run the same AnchorBolt version.
#      A venue that says another version (ANCHORBOLT_TEST_VERSION, a test
#      hook) gets a 400 version_mismatch naming both versions: it says so
#      once, keeps supervising the app and keeps its records spooled;
#      started again at this version, the spool drains. With older binaries
#      as the second and third arguments (a single 0.9.0 binary with start
#      and serve, or a split build whose venue binary has anchorbolt-server
#      next to it): they have no /api/v, so an old start against this serve
#      gets 404 and nothing of it is stored; this start against an old serve
#      gets 404, says once that the server has no /api/v and keeps its
#      records spooled, which arrive once it is back on this serve
#   t. the command schema: a call and a reboot sent with extra fields reach
#      the venue with only the fields of their action (seen at the proxy)
#   s. fleet MCP: initialize carries instructions with the notice on where
#      tool calls go; an app_call and a tool console call with distinctive
#      args and results: neither is found under the data dir or in serve's
#      log; nor are a call's args that was queued for approval (denied): only
#      its status line is written, to state/approvals.json
# Then it measures the live frame rate through the proxy at 0, 80 and 150 ms
# round-trip time (printed, not judged).
#
#   scripts/dev/command-http-smoke.sh <path to anchorbolt binary> [<older binary> [<another older binary>]]
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports. The machine is never rebooted (ANCHORBOLT_REBOOT_CMD is a
# script that leaves a marker). Needs python3, curl, jq. Takes about thirteen minutes.
# Checked SMOKE_<NAME> overrides (empty = unset); plain PORT etc. ignored; SMOKE_PORT_MIN / SMOKE_PORT_MAX set the range (lib/ports.sh).
set -u

BIN=${1:-}
OLDS=()
for b in "${@:2}"; do OLDS+=("$(cd "$(dirname "$b")" && pwd)/$(basename "$b")"); done
if [ -z "$BIN" ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary> [<older binary> ...]" >&2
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
pick_port PORT MCP_PORT PROXY_PORT WS_PORT DEAD_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-httpcmd.XXXXXX") || exit 2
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
URL=http://127.0.0.1:$PORT          # the dashboard side: straight to serve
VURL=http://127.0.0.1:$PROXY_PORT   # the venue side: through the proxy
MARK=$T/reboot-marker
PCONF=$T/proxy.json

SERVE_PID=
START_PID=
PROXY_PID=
WATCH_PIDS=()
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

require() {  # precondition description, command...
    local what=$1; shift
    "$@" && return 0
    result FAIL "$what"
    exit 1
}
wait_running() {  # seconds, pid, condition command...
    local deadline=$((SECONDS + $1)) pid=$2; shift 2
    while kill -0 "$pid" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do
        "$@" >/dev/null 2>&1 && return 0
        sleep 0.1
    done
    return 1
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

# The app: health, a fake JPEG screenshot, input tools and a counter tool
# that log each call, a slow tool. With $T/crash present it exits at once.
# It serves MCP like TrussC: 4 worker threads, each holding its connection
# while keep-alive lasts (5 s idle); more connections wait for a worker
# (scripts/dev/app-connections-smoke.sh checks start stays within them).
# The screenshot's size follows the asked width (never wider than the source,
# like TrussC) and quality, about like a real JPEG: 40 KB at 960 px and
# quality 60, 200 KB at 1920 / 75. Its text says "shot <n> ... w<width>
# q<quality>"; its metadata, like TrussC's, has width, height and dpiScale
# but no sourceWidth. It speaks tc_get_screenshot's `crop` (TrussC #2002): a
# second image, at native px, clipped to the window and rounded outward like
# TrussC (floor(x * dpi) .. ceil((x + w) * dpi)), its text "crop <x> <y> <w>
# <h> cq<cropQuality> frame <n>". $T/appmode (JSON, read per request) changes it:
#   src   [w, h] the window in px (default [2560, 1440])
#   dpi   px per point (default 2): health says the window in points
#   crop  "new" (default); "old" = an app before #2002 (no crop in its
#         schema); "ignore" = crop in its schema but ignored
#   delay ms a screenshot call takes (default 0), like a real app's capture
#         pipeline; calls at once each take that long
# Each screenshot call's width and crop arguments, when it came in and when
# it was answered go to $APP_SHOTS.
cat > "$T/app/smokeapp" <<'EOF'
#!/usr/bin/env -S python3 -I
import base64, http.server, json, queue, threading, math, os, sys, time
if os.path.exists(os.environ["APP_CRASHFILE"]):
    sys.exit(1)
port = int(os.environ["TRUSSC_MCP_PORT"])
open(os.environ["APP_PIDFILE"], "w").write(str(os.getpid()))
import subprocess
with open(os.environ["AB_CHILDREN"], "a") as f:
    f.write("%d %s\n" % (os.getpid(), subprocess.check_output(["ps", "-o", "lstart=", "-p", str(os.getpid())], env=dict(os.environ, LC_ALL="C")).decode().strip()))
calls = os.environ["APP_CALLS"]
t0 = time.time()
shot = [0]
TOOLS = ("tc_get_health", "tc_get_screenshot", "tc_mouse_move", "tc_mouse_press",
         "tc_mouse_release", "tc_mouse_click", "tc_key_press", "tc_key_release",
         "tc_count", "tc_slow", "tc_get_fails", "tc_get_fails_text", "tc_fail")
def mode():
    try:
        m = json.load(open(os.environ["APP_MODE"]))
    except Exception:
        m = {}
    src = m.get("src", [2560, 1440])
    return int(src[0]), int(src[1]), float(m.get("dpi", 2)), m.get("crop", "new"), float(m.get("delay", 0))
def schema(n, crop):
    props = {}
    if n == "tc_get_screenshot":
        props = {k: {"type": t} for k, t in (("format", "string"), ("width", "integer"),
                                             ("quality", "integer"), ("window", "integer"))}
        if crop != "old":
            props["crop"] = {"type": "array", "items": {"type": "number"}}
            props["cropQuality"] = {"type": "integer"}
    return {"name": n, "inputSchema": {"type": "object", "properties": props}}
def fake_jpg(tag, n):
    return b"\xff\xd8" + tag.encode() + os.urandom(n) + b"\xff\xd9"
class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"   # keep-alive, like cpp-httplib
    timeout = 5                     # ...for 5 s idle
    def log_message(self, *a): pass
    def do_POST(self):
        req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        m, p = req.get("method"), req.get("params", {})
        name, args = p.get("name"), p.get("arguments", {})
        SRC_W, SRC_H, DPI, CROP, DELAY = mode()
        text = "{}"
        if m == "tools/list":
            res = {"tools": [schema(n, CROP) for n in TOOLS]}
        elif name in ("tc_get_fails", "tc_get_fails_text", "tc_fail"):
            text = ("broken on purpose (text)" if name == "tc_get_fails_text"
                    else json.dumps({"reason": "broken on purpose"}))
            res = {"content": [{"type": "text", "text": text}], "isError": True}
        elif name == "tc_get_health":
            res = {"content": [{"type": "text", "text": json.dumps(
                {"pid": os.getpid(), "fps": 60, "width": round(SRC_W / DPI), "height": round(SRC_H / DPI),
                 "uptimeSec": time.time() - t0, "toolLevel": "Control"})}]}
        elif name == "tc_get_screenshot":
            t_in = time.time()
            time.sleep(DELAY / 1000.0)
            shot[0] += 1
            w = min(int(args.get("width", SRC_W)), SRC_W)
            h = SRC_H * w // SRC_W
            q = int(args.get("quality", 75))
            tag = "shot %d %f w%d q%d " % (shot[0], time.time(), w, q)
            meta = {"width": w, "height": h, "dpiScale": DPI}
            jpg = fake_jpg(tag, w * h * q // 780)
            content = [{"type": "image", "mimeType": "image/jpeg", "data": base64.b64encode(jpg).decode()},
                       {"type": "text", "text": json.dumps(meta)}]
            crop = args.get("crop")
            cbytes = 0
            if crop is not None and CROP == "new":
                x, y, cw, ch = (float(v) for v in crop)
                clip = lambda v, n: min(max(v, 0.0), n / DPI) * DPI
                x0, y0 = math.floor(clip(x, SRC_W)), math.floor(clip(y, SRC_H))
                x1, y1 = math.ceil(clip(x + cw, SRC_W)), math.ceil(clip(y + ch, SRC_H))
                if x1 <= x0 or y1 <= y0:
                    content = [{"type": "text", "text": "crop is outside the window"}]
                else:
                    cq = int(args.get("cropQuality", q))
                    ctag = "crop %d %d %d %d cq%d frame %d " % (x0, y0, x1 - x0, y1 - y0, cq, shot[0])
                    cjpg = fake_jpg(ctag, (x1 - x0) * (y1 - y0) * cq // 780)
                    cbytes = len(cjpg)
                    content += [{"type": "image", "mimeType": "image/jpeg",
                                 "data": base64.b64encode(cjpg).decode()},
                                {"type": "text", "text": json.dumps(
                                    {"x": x0, "y": y0, "width": x1 - x0, "height": y1 - y0,
                                     "sourceWidth": SRC_W, "sourceHeight": SRC_H, "dpiScale": DPI})}]
            with open(os.environ["APP_SHOTS"], "a") as f:
                f.write(json.dumps({"n": shot[0], "w": w, "q": q, "bytes": len(jpg), "crop": crop,
                                    "cq": args.get("cropQuality"), "cbytes": cbytes,
                                    "in": t_in, "out": time.time()}) + "\n")
            res = {"content": content, "isError": content[0]["type"] == "text"}
        else:
            if name == "tc_slow":
                with open(calls + ".started", "a") as f:
                    f.write(json.dumps({"tool": name, "args": args}) + "\n")
                time.sleep(float(args.get("sec", 3)))
            with open(calls, "a") as f:
                f.write(json.dumps({"tool": name, "args": args}) + "\n")
            out = {"done": name}
            if "echo" in args:   # a result of its own, made from the args
                out["said"] = "said-" + str(args["echo"])[::-1]
            res = {"content": [{"type": "text", "text": json.dumps(out)}]}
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
export APP_PIDFILE=$T/app.pid APP_CALLS=$T/calls.jsonl APP_CRASHFILE=$T/crash
export APP_MODE=$T/appmode APP_SHOTS=$T/shots.jsonl

# The proxy between venue and serve. Its settings file is read per request:
#   rtt        ms of round trip; a request pays 1 of them, plus 2 more on the
#              first request of a connection (TCP and TLS handshakes)
#   delay      {path prefix: ms} added before forwarding
#   drop_cmds  drop this many control replies that carry commands
#   drop_acks  drop this many control requests that carry acks
#   drop_res   drop this many control requests that carry results
#   hold_cmds  hold control replies that carry commands this many ms
#   up_bps     bytes/s venue -> serve (request bodies), shared by every
#              connection like one link; 0 or unset = unlimited
#   down_bps   the same for serve -> venue (response bodies)
# Every command in a control or live reply is appended to $T/wirecmds.jsonl
# as the venue gets it (the command schema check).
# Venue paths: /api/v/<app>/{records,log,control,live} (docs/PROTOCOL.md).
cat > "$T/proxy.py" <<'EOF'
import http.client, http.server, json, socket, sys, threading, time
listen, target, conf, wire = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3], sys.argv[4]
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
        # Headers and body go out as two writes: without this the body waits
        # for the venue's delayed ACK (~40 ms), more than half a 30 fps
        # frame interval, and the venue would never see room to step up.
        self.request.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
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
                with lock, open(conf + ".delayed", "a") as f:
                    f.write(self.path + "\n")
                time.sleep(ms / 1000.0)
        up.send(len(body or b""))
        venue = self.path.startswith("/api/v/")
        control = venue and self.path.endswith("/control")
        if control and body:
            j = json.loads(body)
            if j.get("ack") and take("drop_acks"):
                return self.fail()
            if j.get("results") and take("drop_res"):
                return self.fail()
        conn = http.client.HTTPConnection("127.0.0.1", target, timeout=60)
        conn.connect()
        conn.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        hdrs = {k: v for k, v in self.headers.items() if k.lower() not in ("host", "connection")}
        conn.request(method, self.path, body=body, headers=hdrs)
        r = conn.getresponse()
        data = r.read()
        if venue and r.status == 200 and self.path.endswith(("/control", "/live")):
            try:
                got = json.loads(data).get("cmds") or []
            except Exception:
                got = []
            if got:
                with lock:
                    with open(wire, "a") as f:
                        for x in got:
                            f.write(json.dumps(x) + "\n")
        if control and r.status == 200:
            try:
                cmds = json.loads(data).get("cmds")
            except Exception:
                cmds = None
            if cmds:
                if take("drop_cmds"):
                    return self.fail()
                time.sleep(settings().get("hold_cmds", 0) / 1000.0)
        if control and r.status == 200:
            if take("deep_reply"):
                data = data[:-1] + b',"deep":' + b'[' * 100000 + b'0' + b']' * 100000 + b'}'
                with open(conf + ".deep", "a") as f:
                    f.write("deep\n")
            elif c.get("observe_deep"):
                with open(conf + ".deep", "a") as f:
                    f.write("next\n")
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
proxy() { jq -c . <<<"$1" > "$PCONF"; }
proxy '{}'
python3 -I "$T/proxy.py" "$PROXY_PORT" "$PORT" "$PCONF" "$T/wirecmds.jsonl" > "$T/proxy.log" 2>&1 &
PROXY_PID=$!; ab_track_pid "$PROXY_PID"
require "proxy did not accept HTTP within 30 s; see $T/proxy.log" wait_running 30 "$PROXY_PID" curl --head -s --max-time 2 -o /dev/null "$VURL/"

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
    ANCHORBOLT_REBOOT_WAIT_SEC=${ANCHORBOLT_REBOOT_WAIT_SEC:-120} "$b" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 "$@" >> "$T/serve.log" 2>&1 &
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

field() { curl -s --max-time 2 "$URL/api/apps" | jq -r ".[] | select(.id == \"smoke\") | $1"; }

# $1 = binary, rest = extra args. Env UPTIME sets the venue's uptime hook.
launch_venue() {
    local b=$1; shift
    rm -f "$T/app.pid"
    ANCHORBOLT_REBOOT_CMD=$T/reboot-hook ANCHORBOLT_UPTIME_SEC=${UPTIME:-} \
        "$b" start -p "$T/app/smokeapp" --watchdog-timeout 0 --port "$MCP_PORT" \
        --log-dir "$VLOG" --thumb-interval 0 --server "$VURL" --token "$TOKEN" "$@" >> "$T/start.log" 2>&1 &
    START_PID=$!; ab_track_pid "$START_PID"
    echo "$START_PID" > "$T/start.pid"
}
start_venue() {  # waits until the server sees it (reachable, this run's health)
    launch_venue "$BIN" "$@"
    local pid
    pid=$(wait_app) || { echo "app never started; see $T/start.log" >&2; exit 1; }
    require "venue never reachable with this app; see $T/start.log and $T/serve.log" \
        wait_running 60 "$START_PID" venue_reported "$pid"
}
venue_reported() {
    [ "$(field .live)" = true ] && [ "$(field '.health.app.pid // .health.venue.pid // empty')" = "$1" ]
}
stop_venue() {
    [ -n "$START_PID" ] || return 0
    local a; a=$(app_pid); [ -n "$a" ] && ab_kill_pid CONT "$a" 2>/dev/null
    kill -TERM "$START_PID" 2>/dev/null; ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
}
wait_app() {  # wait for an app pid other than $1; prints it
    local deadline=$((SECONDS + 30))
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

cmd() {  # $1 = JSON body; prints the reply
    curl -s --max-time 180 -X POST -H 'Content-Type: application/json' -d "$1" "$URL/api/command/smoke"
}
timed() {  # $1 = JSON body; prints "<seconds> <reply>"
    local body elapsed rc
    body=$(mktemp "$T/timed.XXXXXX") || return 1
    elapsed=$(curl -s --max-time 180 -o "$body" -w '%{time_total}' -X POST \
        -H 'Content-Type: application/json' -d "$1" "$URL/api/command/smoke"); rc=$?
    printf '%s %s\n' "$elapsed" "$(cat "$body")"
    rm -f "$body"
    return "$rc"
}
le() { python3 -c "import sys; sys.exit(0 if float('${1:-99}') <= float('$2') else 1)"; }
okr() { [ "$(jq -r .ok <<<"$1" 2>/dev/null)" = true ]; }
ncalls() { grep -c "\"tool\": \"$1\"" "$T/calls.jsonl" 2>/dev/null || true; }
venue_log() { cat "$VLOG"/anchorbolt-*.log 2>/dev/null; }
quiet() { sleep 32; }   # past the venue's fast poll and the server's watched hint

# ---------------------------------------------------------------------------
log "temp dir $T, serve port $PORT, proxy $PROXY_PORT, binary $BIN"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] || { echo "token minting failed" >&2; exit 1; }

log "m. old WebSocket options"
start_serve "$SBIN" --ws-port "$WS_PORT"
check "serve --ws-port warns and is ignored" grep -q -- '--ws-port is ignored' "$T/serve.log"
echo '{"wsUrl": "ws://127.0.0.1:'$DEAD_PORT'/", "wsPort": '$DEAD_PORT'}' > "$T/old.json"
start_venue --ws-url "ws://127.0.0.1:$DEAD_PORT/" --ws-port "$DEAD_PORT" --config "$T/old.json"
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
# For the command schema check (t, after f): extra fields on a call.
R=$(cmd '{"action":"call","tool":"tc_count","args":{"note":"schema-check"},"reply":true,"extra":"x","evil":{"a":1},"by":"mallory"}')
check "a call with extra fields is answered" okr "$R"

log "s. fleet MCP: instructions, and tool calls are not stored"
mcp() {  # $1 = JSON-RPC method, $2 = params JSON; prints the reply
    curl -s --max-time 60 -X POST -H 'Content-Type: application/json' \
        -d "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"$1\",\"params\":$2}" "$URL/mcp"
}
r=$(mcp initialize '{"protocolVersion":"2025-03-26"}')
INSTR=$(jq -r '.result.instructions // empty' <<<"$r")
echo "$INSTR" | sed 's/^/  | /'
check "initialize returns instructions" [ -n "$INSTR" ]
says() { local p; for p; do grep -qF -- "$p" <<<"$INSTR" || return 1; done; }
check "the instructions carry the notice (plaintext, memory only, not on disk, approvals the exception)" \
    says 'pass through this AnchorBolt server in plaintext' \
         "held in memory only until delivered, and are not written to the server's disk" \
         'state/approvals.json' 'Use only with a server you trust.'
for tool in tc_get_fails tc_get_fails_text; do
    r=$(mcp tools/call "{\"name\":\"app_call\",\"arguments\":{\"app\":\"smoke\",\"tool\":\"$tool\"}}")
    check "fleet MCP $tool keeps the tool error and text" \
        jq -e '.result.isError == true and any(.result.content[]; .type == "text" and (.text | contains("broken on purpose")))' <<<"$r"
done
r=$(cmd '{"action":"call","tool":"tc_get_fails"}')
check "tool console reports the app's tool error" \
    jq -e '.ok == false and .isError == true and .result.reason == "broken on purpose"' <<<"$r"
# Distinctive strings: an argument, and the app's result made from another
# one (reversed, so it appears in the result only). Through the fleet MCP
# (app_call of a tc_get_* tool runs directly) and the dashboard's tool console.
ARG1=argsecret-$RANDOM$RANDOM; ECHO1=resecret-$RANDOM$RANDOM; RES1=said-$(rev <<<"$ECHO1")
ARG2=argsecret-$RANDOM$RANDOM; ECHO2=resecret-$RANDOM$RANDOM; RES2=said-$(rev <<<"$ECHO2")
r=$(mcp tools/call "{\"name\":\"app_call\",\"arguments\":{\"app\":\"smoke\",\"tool\":\"tc_get_echo\",\"args\":{\"note\":\"$ARG1\",\"echo\":\"$ECHO1\"}}}")
check "fleet MCP app_call answered with the app's result" \
    sh -c "jq -r '.result.content[0].text' <<'J' | grep -q '$RES1'
$r
J"
r=$(cmd "{\"action\":\"call\",\"tool\":\"tc_count\",\"args\":{\"note\":\"$ARG2\",\"echo\":\"$ECHO2\"}}")
check "tool console call answered with the app's result" \
    eval 'okr "$r" && grep -qF -- "$RES2" <<<"$r"'
check "the app got both calls' args" \
    sh -c "grep -q '$ARG1' '$T/calls.jsonl' && grep -q '$ARG2' '$T/calls.jsonl'"
# A mutating call queues for approval: its status line is written, its args
# are not. Denied here.
ARG3=argsecret-$RANDOM$RANDOM
mcp tools/call "{\"name\":\"app_call\",\"arguments\":{\"app\":\"smoke\",\"tool\":\"tc_count\",\"args\":{\"note\":\"$ARG3\"}}}" \
    > "$T/queued.json" &
QPID=$!; ab_track_pid "$QPID"
approval_id() {
    AP=$(curl -s --max-time 2 "$URL/api/approvals" | jq -r --arg tool "${1:-}" '.[] | select(.status == "pending" and ($tool == "" or .tool == $tool)) | .id' | head -1)
    [ -n "$AP" ]
}
AP=
require "pending approval id never appeared; see $T/queued.json and $T/serve.log" wait_running 30 "$SERVE_PID" approval_id
curl -s -o /dev/null -X POST -H 'Content-Type: application/json' \
    -d "{\"id\":\"$AP\",\"approve\":false}" "$URL/api/approvals/decide"
ab_wait_or_fail $QPID 180; wait $QPID
check "the queued call was denied ($AP)" grep -q 'denied by' "$T/queued.json"
# Freeze the venue positions now; absence is meaningful only after these
# bytes/records have reached the server (new output may continue meanwhile).
python3 -I - "$VLOG" "$T/positions.json" <<'PYPOS'
import json, pathlib, sys
vlog = pathlib.Path(sys.argv[1])
logs = {}
for src, pattern in (("app", "app-*.log"), ("sup", "anchorbolt-*.log")):
    files = sorted(vlog.glob(pattern))
    if files:
        f = files[-1]
        data = f.read_bytes()
        end = data.rfind(b"\n") + 1
        if end:
            logs[src] = {"file": f.name, "end": end}
spool = json.loads((vlog / "spool/spool.json").read_text())
seqs = []
for f in (vlog / "spool").glob("rec-*.jsonl"):
    for line in f.read_bytes().splitlines(keepends=True):
        if line.endswith(b"\n"):
            seqs.append(json.loads(line)["seq"])
json.dump({"logs": logs, "spool": spool["id"], "seqs": seqs}, open(sys.argv[2], "w"))
PYPOS
require "could not snapshot venue log/record positions; see $VLOG" test -s "$T/positions.json"
positions_covered() {
    python3 -I - "$T/positions.json" "$DATA/apps/smoke" <<'PYCOVER'
import json, pathlib, sys
target = json.load(open(sys.argv[1]))
app = pathlib.Path(sys.argv[2])
try:
    logs = json.loads((app / "logpos.json").read_text())
    rec = json.loads((app / "recpos.json").read_text())
    for src, pos in target["logs"].items():
        got = logs[src]
        assert (got["file"], got["end"]) >= (pos["file"], pos["end"])
    assert rec["spool"] == target["spool"]
    assert all(any(lo <= seq <= hi for lo, hi in rec["have"]) for seq in target["seqs"])
except (OSError, ValueError, KeyError, AssertionError):
    sys.exit(1)
PYCOVER
}
require "server logpos/recpos never covered venue snapshot; see $T/positions.json, $T/start.log and $T/serve.log" \
    wait_running 30 "$SERVE_PID" positions_covered
for s in "$ARG1" "$ECHO1" "$RES1" "$ARG2" "$ECHO2" "$RES2"; do
    hits=$(grep -rl -- "$s" "$DATA" "$T/serve.log" 2>/dev/null)
    check "'$s' is nowhere under the data dir nor in serve's log" [ -z "$hits" ]
    [ -n "$hits" ] && echo "  found in: $hits"
done
hits=$(grep -rl -- "$ARG3" "$DATA" "$T/serve.log" 2>/dev/null)
[ -n "$hits" ] && echo "  queued call's args found in: $hits"
check "a queued call's args are nowhere under the data dir nor in serve's log" [ -z "$hits" ]
check "...while its status line is in state/approvals.json" \
    [ "$(jq -r --arg i "$AP" '.[$i] | "\(.tool) \(.status)"' "$DATA/state/approvals.json")" = "tc_count denied" ]

# Reuse the approval flow for a mutating tool that fails at the app.
mcp tools/call '{"name":"app_call","arguments":{"app":"smoke","tool":"tc_fail"}}' \
    > "$T/failed-call.json" &
QPID=$!; ab_track_pid "$QPID"
AP=
require "tc_fail approval id never appeared; see $T/failed-call.json and $T/serve.log" wait_running 30 "$SERVE_PID" approval_id tc_fail
curl -s -o /dev/null -X POST -H 'Content-Type: application/json' \
    -d "{\"id\":\"$AP\",\"approve\":true}" "$URL/api/approvals/decide"
ab_wait_or_fail $QPID 180; wait $QPID
approval_failed() {
    OUTCOME=$(curl -s --max-time 2 "$URL/api/approvals" | jq -r --arg id "$AP" '.[] | select(.id == $id) | .outcome')
    [ "$OUTCOME" = failed ]
}
OUTCOME=
require "approved tc_fail outcome never arrived; see $T/failed-call.json and $T/serve.log" wait_running 30 "$SERVE_PID" approval_failed
check "an approved tool error records outcome failed ($AP)" [ "$OUTCOME" = failed ]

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
require "inputs never arrived; see $T/calls.jsonl and $T/start.log" ab_wait_until 20 grep -q tc_key_press "$T/calls.jsonl"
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
STORM=$!; ab_track_pid "$STORM"
sleep 0.2
TT=$(curl -s -o /dev/null -w '%{time_total}' "$URL/api/apps")
ab_wait_or_fail $STORM 180; wait $STORM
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
: > "$PCONF.delayed"
proxy '{"delay": {"/api/v/smoke/records": 8000, "/api/v/smoke/log": 8000}}'
delayed_records() { grep -q '/records$' "$PCONF.delayed"; }
require "proxy never entered the records delay; see $PCONF.delayed and $T/proxy.log" wait_running 30 "$PROXY_PID" delayed_records
read -r S3 R3 <<<"$(timed '{"action":"call","tool":"tc_count"}')"
read -r S4 R4 <<<"$(timed '{"action":"call","tool":"tc_count"}')"
echo "  calls with slow records: ${S3}s, ${S4}s"
check "commands not held up by slow records (${S3}s, ${S4}s)" eval 'le $S3 3.5 && le $S4 1.0'
proxy '{}'

log "h. live view"
H_STOP_BASE=$(venue_log | grep -c 'live stream stopped (nobody watching)')
FIRST=
SEQ0=
LIVE_T0=$(ab_date now ms)
LAST_POLL=$LIVE_T0
LIVE_DEADLINE=$((LIVE_T0 + 10000))
while [ "$(ab_date now ms)" -lt "$LIVE_DEADLINE" ]; do
    s=$(curl -s --max-time 2 -o /dev/null -D - "$URL/api/live/smoke" | tr -d '\r' | awk -F': ' 'tolower($1) == "x-live-seq" {print $2}')
    LAST_POLL=$(ab_date now ms)
    if [ -n "$s" ] && [ -z "$FIRST" ]; then FIRST=$(python3 -I -c "print('%.3f' % (($LAST_POLL - $LIVE_T0) / 1000))"); SEQ0=$s; fi
    LAST=$s
    sleep 0.11
done
echo "  first frame after ${FIRST:-never}s, seq ${SEQ0:-?} -> ${LAST:-?}"
check "first frame within 4 s" eval '[ -n "$FIRST" ] && le "$FIRST" 4'
check "frames keep coming (seq ${SEQ0:-0} -> ${LAST:-0})" [ $((${LAST:-0} - ${SEQ0:-0})) -ge 20 ]
STOP_T0=$LAST_POLL
STOPPED=
while [ "$(( $(ab_date now ms) - STOP_T0 ))" -lt 30000 ]; do
    if [ "$(venue_log | grep -c 'live stream stopped (nobody watching)')" -gt "$H_STOP_BASE" ]; then
        STOPPED=$(( $(ab_date now ms) - STOP_T0 )); break
    fi
    sleep 0.1
done
require "live stream never stopped; see $T/start.log and $VLOG" test -n "$STOPPED"
check "stream stops within 8 s of the last poll (${STOPPED} ms)" [ "$STOPPED" -le 8000 ]

# JSON from outside is limited in nesting depth; deeper input is treated as malformed.
proxy '{"deep_reply": 1, "observe_deep": true}'
check "deep control reply is malformed" wait_running 30 "$START_PID" \
    grep -q 'fleet server rejected a poll (HTTP 200)' "$T/start.log"
check "deep control reply: next poll" wait_running 75 "$START_PID" \
    grep -q '^next$' "$PCONF.deep"
check "deep control reply: same start" kill -0 "$START_PID"
proxy '{}'

log "b. app hangs"
APP=$(app_pid)
require "app could not be stopped; see $T/start.log" ab_kill_pid STOP "$APP"
read -r S5 R5 <<<"$(timed '{"action":"call","tool":"tc_count"}')"
echo "  call to the hung app: ${S5}s: $(jq -r '.error // .ok' <<<"$R5")"
check "call to a hung app answers with the app timeout within 20 s" \
    eval 'le $S5 20 && [ "$(jq -r .error <<<"$R5")" = "tool call failed or app unresponsive" ]'
for i in $(seq 12); do
    curl -s --max-time 5 -o /dev/null -X POST -H 'Content-Type: application/json' \
        -d "{\"tool\":\"tc_key_press\",\"args\":{\"key\":$((64 + i))}}" "$URL/api/input/smoke"
done
sleep 1
read -r S6 R6 <<<"$(timed '{"action":"restart"}')"
echo "  restart of the hung app behind 12 queued inputs: ${S6}s: $(jq -c . <<<"$R6")"
check "restart of a hung app answered within 5 s, behind queued input" eval 'le $S6 5 && okr "$R6"'
ab_kill_pid CONT "$APP" 2>/dev/null
NEW=$(wait_app "$APP") && result PASS "hung app restarted ($APP -> $NEW)" || result FAIL "hung app not restarted"
stop_venue

log "a. app down (crash loop)"
start_venue
touch "$T/crash"
APP=$(app_pid)
require "crash-loop app could not be killed; see $T/start.log" ab_kill_pid KILL "$APP"
require "crash-loop app never exited; see $T/start.log" ab_wait_pid "$APP" 30
read -r S7 R7 <<<"$(timed '{"action":"restart"}')"
echo "  restart while the app is down: ${S7}s: $(jq -c . <<<"$R7")"
check "restart answered within 5 s while the app is down" eval 'le $S7 5 && okr "$R7"'
rm -f "$T/crash"
stop_venue

log "r. live input recovers after the app was down"
start_venue
input() {  # $1 = key
    curl -s --max-time 5 -o /dev/null -X POST -H 'Content-Type: application/json' \
        -d "{\"tool\":\"tc_key_press\",\"args\":{\"key\":$1}}" "$URL/api/input/smoke"
}
landed() { grep -q "\"key\": $1}" "$T/calls.jsonl" 2>/dev/null; }
LOG0=$(ab_count < "$T/start.log")
newlog() { tail -n +$((LOG0 + 1)) "$T/start.log"; }
: > "$T/calls.jsonl"
input 300
require "initial live input never landed; see $T/calls.jsonl and $T/start.log" ab_wait_until 15 landed 300
check "input lands before the app goes down" landed 300
touch "$T/crash"
APP=$(app_pid)
require "app could not be killed for input recovery; see $T/start.log" ab_kill_pid KILL "$APP"
# Keep clicking while the app is down (it exits at once on each launch).
for i in $(seq 20); do input $((400 + i)); sleep 0.2; done
input_failed() {
    NFAIL=$(newlog | grep -c 'live input .* failed: .*dropping queued input')
    [ "$NFAIL" -ge 1 ]
}
require "live-input failure was never logged; see $T/start.log" ab_wait_until 15 input_failed
check "failure while the app is down logged once ($NFAIL)" [ "$NFAIL" = 1 ]
rm -f "$T/crash"
NEW=$(wait_app "$APP") || { result FAIL "app never relaunched; see $T/start.log"; exit 1; }
require "relaunched app never answered on MCP_PORT; see $T/start.log" \
    wait_running 30 "$START_PID" curl -s --max-time 2 -o /dev/null "http://127.0.0.1:$MCP_PORT/"
BACK_T0=$(ab_date now seconds)
REACHED=
BACK_DEADLINE=$((SECONDS + 15))
i=0
while [ "$SECONDS" -lt "$BACK_DEADLINE" ]; do
    i=$((i % 99 + 1))
    input $((500 + i))
    if grep -q '"key": 5[0-9][0-9]}' "$T/calls.jsonl"; then
        REACHED=$(python3 -c "print('%.2f' % ($(ab_date now seconds) - $BACK_T0))"); break
    fi
    sleep 0.1
done
echo "  app back (pid ${NEW:-?}); input reached it after ${REACHED:-never}s"
check "input reaches the app again within 2.5 s of its MCP listener answering (${REACHED:-never}s)" \
    eval '[ -n "$REACHED" ] && le "$REACHED" 2.5'
input_recovered() { newlog | grep -q "live input works again"; }
require "live-input recovery never logged; see $T/start.log" ab_wait_until 15 input_recovered
check "\"live input works again\" logged" eval 'newlog | grep -q "live input works again"'
# Stale input: queued after a 7 s call has started, it is older than
# 3 s when its turn comes.
: > "$T/calls.jsonl"
: > "$T/calls.jsonl.started"
cmd '{"action":"call","tool":"tc_slow","args":{"sec":7}}' > "$T/r.out" &
SLOWPID=$!; ab_track_pid "$SLOWPID"
require "tc_slow never started; see $T/calls.jsonl.started and $T/start.log" ab_wait_until 15 grep -q tc_slow "$T/calls.jsonl.started"
input 600
ab_wait_or_fail $SLOWPID 180; wait $SLOWPID
input 601
require "fresh input after tc_slow never landed; see $T/calls.jsonl and $T/start.log" ab_wait_until 15 landed 601
check "the slow call ran (got $(jq -c . "$T/r.out" 2>/dev/null))" grep -q tc_slow "$T/calls.jsonl"
check "input queued over 3 s is dropped" eval '! landed 600'
check "fresh input after it still lands" landed 601
stop_venue

log "g. start dies after the command was handed over"
start_venue
: > "$T/calls.jsonl"
proxy '{"hold_cmds": 30000}'
G_NOTE=held-$RANDOM-$RANDOM
cmd "{\"action\":\"call\",\"tool\":\"tc_count\",\"args\":{\"note\":\"$G_NOTE\"}}" > "$T/g.out" &
CMDPID=$!; ab_track_pid "$CMDPID"
require "held command never reached proxy; see $T/wirecmds.jsonl and $T/proxy.log" wait_running 20 "$PROXY_PID" grep -qF "$G_NOTE" "$T/wirecmds.jsonl"
kill -9 "$START_PID"; ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
ab_kill_pid KILL "$(app_pid)" 2>/dev/null
proxy '{}'
start_venue
ab_wait_or_fail $CMDPID 180; wait $CMDPID
R=$(cat "$T/g.out")
echo "  answer: $(jq -c . <<<"$R")"
check "caller told the venue restarted" eval 'jq -r .error <<<"$R" | grep -q "restarted before answering"'
sleep 4
check "the new run did not run it (calls: $(ncalls tc_count))" [ "$(ncalls tc_count)" = 0 ]
stop_venue

log "f. reboot whose answer is lost"
start_venue
REBOOT_CAP=$(field .health.venue.caps.reboot)
if [ "$(ab_os)" != linux ] && [ "$REBOOT_CAP" = false ]; then
    R=$(cmd '{"action":"reboot"}')
    check "unsupported reboot returns the autostart refusal" \
        [ "$(jq -r .error <<<"$R")" = "refused: autostart is not available on this platform, so nothing would start the app again after the reboot" ]
    check "unsupported reboot runs no hook and leaves the app running" \
        eval '[ ! -e "$MARK" ] && kill -0 "$(app_pid)"'
fi
stop_venue
if [ "$(ab_os)" != linux ] && [ "$REBOOT_CAP" = false ]; then
    result SKIP "f. lost reboot answer, rebooted and unchanged uptime: reboot not supported on this platform (caps.reboot false)"
else
    check "caps.reboot advertised" [ "$REBOOT_CAP" = true ]
for case in rebooted same; do
    rm -f "$MARK"
    UPTIME=100000 start_venue
    proxy '{"drop_res": 10}'
    # Extra fields (and a "by" of the caller's) never reach the venue.
    cmd '{"action":"reboot","by":"mallory","extra":"x","tool":"tc_count"}' > "$T/f.out" &
    CMDPID=$!; ab_track_pid "$CMDPID"
    require "reboot hook never ran; see $T/start.log and $T/serve.log" ab_wait_until 30 test -e "$MARK"
    require "venue never exited after reboot hook; see $T/start.log" ab_wait_pid "$START_PID" 30
    ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
    proxy '{}'
    rm -f "$MARK"
    # A reboot: the machine has been up for less time than passed since the
    # hand-over. Not one: it has been up all along.
    if [ $case = rebooted ]; then sleep 3; UPTIME=0 start_venue; else UPTIME=100100 start_venue; fi
    ab_wait_or_fail $CMDPID 180; wait $CMDPID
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
fi
# The command schema: only the fields the action takes travel (the proxy
# logs every command in the venue's replies).
WIREBOOT=$(jq -c 'select(.action == "reboot")' "$T/wirecmds.jsonl" | tail -1)
WIRECALL=$(jq -c 'select(.action == "call" and .args.note == "schema-check")' "$T/wirecmds.jsonl" | tail -1)
echo "  on the wire: $WIRECALL"
echo "  on the wire: $WIREBOOT"
check "t. a call with extra fields reaches the venue as id/action/tool/args/reply only" \
    eval '[ "$(jq -c "keys" <<<"$WIRECALL")" = "[\"action\",\"args\",\"id\",\"reply\",\"tool\"]" ] && [ "$(jq -c .args <<<"$WIRECALL")" = "{\"note\":\"schema-check\"}" ]'
if [ "$(ab_os)" != linux ] && [ "$REBOOT_CAP" = false ]; then
    result SKIP "t. reboot wire schema: reboot not supported on this platform (caps.reboot false)"
else
check "t. a reboot with extra fields reaches the venue as id/action/by only, by set by serve" \
    eval '[ "$(jq -c "keys" <<<"$WIREBOOT")" = "[\"action\",\"by\",\"id\"]" ] && ! grep -q mallory <<<"$WIREBOOT"'

fi

log "f2. reboot whose caller stopped waiting (serve waits 4 s)"
if [ "$(ab_os)" != linux ] && [ "$REBOOT_CAP" = false ]; then
    result SKIP "f2. reboot outcome event after caller timeout: reboot not supported on this platform (caps.reboot false)"
else
stop_serve
ANCHORBOLT_REBOOT_WAIT_SEC=4 start_serve "$SBIN"
rm -f "$MARK"
UPTIME=100000 start_venue
proxy '{"drop_res": 10}'
R=$(cmd '{"action":"reboot"}')
echo "  answer: $(jq -c . <<<"$R")"
check "caller told the outcome comes as an event" eval 'jq -r .error <<<"$R" | grep -q "recorded as an event"'
require "reboot hook never ran; see $T/start.log and $T/serve.log" ab_wait_until 30 test -e "$MARK"
require "venue never exited after reboot hook; see $T/start.log" ab_wait_pid "$START_PID" 30
ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
proxy '{}'
rm -f "$MARK"
sleep 3
UPTIME=0 start_venue
reboot_event() {
    EV=$(curl -s --max-time 2 "$URL/api/alert/smoke?after=0" | jq -r '.. | .text? // empty' | grep 'reboot: ' | tail -1)
    [ -n "$EV" ]
}
EV=
require "reboot outcome event never arrived; see $T/start.log and $T/serve.log" wait_running 60 "$START_PID" reboot_event
echo "  event: ${EV:-none}"
check "outcome recorded as an app event" eval 'grep -q "the machine rebooted" <<<"$EV"'
check "outcome in the serve log" grep -q "'smoke' reboot: the machine rebooted" "$T/serve.log"
check "reboot not run again by the new run" [ ! -e "$MARK" ]
stop_venue
stop_serve
start_serve "$SBIN"

fi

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
        [ $i = 50 ] && { S0=$s; T0=$(ab_date now seconds); }
        SN=$s
        sleep 0.11
    done
    T1=$(ab_date now seconds)
    F=$(python3 -c "print('%.1f' % ((${SN:-0} - ${S0:-0}) / ($T1 - $T0)))")
    echo "  rtt ${rtt} ms: ${F} frames/s stored at the server"
    FPS_OUT="$FPS_OUT rtt${rtt}=${F}"
done
proxy '{}'
stop_venue

log "n. adaptive live view"
# n and p run in balanced, the default mode: steps 0-3 at the cap (1920 px)
# with 30, 20, 15 and 10 fps, then 1280, 960, 640, 480 and 320 px at 10 fps.
# A run starts at step 2. (q picks speed; the modes are
# scripts/dev/live-modes-smoke.sh's.)
# A browser in the background: polls /api/live like the dashboard (~9 fps).
# $1 = viewer id, $2 = the width it asks for (empty = none). Sets WATCH.
watch_live() {
    local q="v=$1"; [ -n "${2:-}" ] && q="$q&w=$2"
    ( while :; do curl -s -o /dev/null --max-time 5 "$URL/api/live/smoke?$q"; sleep 0.11; done ) >/dev/null 2>&1 &
    WATCH=$!; ab_track_pid "$WATCH"
    WATCH_PIDS+=("$WATCH")
}
unwatch() { kill "$1" 2>/dev/null; ab_wait_or_fail "$1" 10; wait "$1" 2>/dev/null; }
# The newest frame's width at the server (from the fake JPEG's text).
frame_w() { curl -s --max-time 5 "$URL/api/live/smoke" | grep -ao ' w[0-9]* q[0-9]* ' | head -1 | tr -dc '0-9 ' | awk '{print $1}'; }
# Frames/s stored at the server over $1 seconds.
server_fps() {
    local s0 s1 t0 t1
    s0=$(curl -s -o /dev/null -D - "$URL/api/live/smoke" | tr -d '\r' | awk -F': ' 'tolower($1) == "x-live-seq" {print $2}')
    t0=$(ab_date now seconds); sleep "$1"
    s1=$(curl -s -o /dev/null -D - "$URL/api/live/smoke" | tr -d '\r' | awk -F': ' 'tolower($1) == "x-live-seq" {print $2}')
    t1=$(ab_date now seconds)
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
    local deadline=$((SECONDS + $2))
    while [ "$SECONDS" -lt "$deadline" ]; do
        [ "$(cur_step)" = "$1" ] && { echo $(( $(date +%s) - t0 )); return 0; }
        sleep 0.2
    done
    echo never; return 1
}
frame_is() { FRAME_W=$(frame_w); [ "$FRAME_W" = "$1" ]; }
wait_w() {  # $1 = frame width, $2 = seconds; retains the observed value
    FRAME_W=
    ab_wait_until "$2" frame_is "$1" && return 0
    result FAIL "frame width $1 never observed (last ${FRAME_W:-none}); see $T/start.log and $T/shots.jsonl"
    exit 1
}
start_venue
watch_live b1; W1=$WATCH
UP=$(wait_step 0 50)
echo "  no limit: step 0 after ${UP}s, frame $(frame_w) px"
check "room to spare: steps up to step 0 (${UP}s)" [ "$UP" != never ]
wait_w 1920 15
check "top step at the default cap: 1920 px frames of a 2560 px window (got $FRAME_W)" [ "$FRAME_W" = 1920 ]
# 320 KB/s carries 640 px at 10 fps (step 6), not 960 px.
proxy '{"up_bps": 320000}'
F_TIGHT=$(server_fps 4)
DOWN=$(wait_step 6 100)
echo "  320 KB/s up: ${F_TIGHT} frames/s at first; step 6 after ${DOWN}s"
check "tight upload: steps down to step 6, 640 px (${DOWN}s)" [ "$DOWN" != never ]
sleep 3
F_REC=$(server_fps 5)
echo "  320 KB/s up at step 6: ${F_REC} frames/s, frame $(frame_w) px"
check "tight upload: frame rate recovers at step 6 (${F_REC}/s, ${F_TIGHT}/s at step 0)" le 8 "$F_REC"
sleep 8
check "tight upload: stays at step 6 (step $(cur_step))" [ "$(cur_step)" = 6 ]
proxy '{}'
UP2=$(wait_step 0 130)
echo "  limit removed: step 0 after ${UP2}s"
check "limit removed: steps back up to step 0 (${UP2}s)" [ "$UP2" != never ]
watch_live b2 640; W2=$WATCH
wait_w 640 15
check "a browser asking for 640 px caps the frames (got $FRAME_W)" [ "$FRAME_W" = 640 ]
check "the venue stays at step 0 meanwhile (step $(cur_step))" [ "$(cur_step)" = 0 ]
unwatch "$W2"
wait_w 1920 20
check "...and the cap goes once that browser leaves (got $FRAME_W)" [ "$FRAME_W" = 1920 ]
stop_serve
start_serve "$SBIN" --live-max-width 1600
wait_w 1600 30
check "serve --live-max-width 1600: 1600 px frames (got $FRAME_W)" [ "$FRAME_W" = 1600 ]
check "serve logs the cap" grep -q 'live view frames at most 1600 px wide' "$T/serve.log"
# A far server is no reason to step down: the round trip is not transfer.
N0=$(steps | ab_count)
proxy '{"rtt": 150}'
sleep 25
proxy '{}'
DOWNS=$(steps | tail -n +$((N0 + 1)) | sed -E 's/.*step ([0-9]) -> ([0-9]).*/\1 \2/' | awk '$2 > $1' | ab_count)
echo "  150 ms round trip for 25 s: $DOWNS steps down, now step $(cur_step)"
check "150 ms round trip, no bandwidth limit: at most one step down ($DOWNS)" [ "$DOWNS" -le 1 ]
unwatch "$W1"
stop_venue
stop_serve
ab_timeout 10 "$SBIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 --live-max-width 100 > "$T/badcap.out" 2>&1
BADRC=$?
check "serve --live-max-width 100 refused (exit $BADRC: $(head -1 "$T/badcap.out"))" \
    eval '[ $BADRC != 0 ] && [ $BADRC != 124 ] && grep -q "live-max-width needs a width" "$T/badcap.out"'
start_serve "$SBIN"
echo "  step trace:"
steps | sed 's/^/    /'

log "p. full-resolution crop around the mouse"
appmode() { echo "$1" > "$APP_MODE"; }
# A new launch of the app (start checks its schema for crop once per launch).
relaunch_app() {
    local a; a=$(app_pid)
    require "app could not be killed for relaunch; see $T/start.log" ab_kill_pid KILL "$a"
    wait_app "$a" >/dev/null || { echo "app not relaunched" >&2; exit 1; }
    local relaunched
    relaunched=$(ab_date now seconds)
    require "no capture after app relaunch; see $T/start.log and $T/shots.jsonl" \
        wait_running 30 "$START_PID" capture_after "$relaunched"
}
capture_after() {
    tail -1 "$T/shots.jsonl" | jq -e --argjson t "$1" '.in > $t' >/dev/null
}
# A browser whose mouse is over the frame at $2,$3 (0-1), showing the frame
# $4 device px wide (fw; sent as is, none when absent). Sets WATCH.
watch_hover() {
    local q="v=$1&fx=$2&fy=$3"; [ -n "${4:-}" ] && q="$q&fw=$4"
    # hover_fw calls this from a command substitution. $$ still names the
    # main shell in bash 3.2; exec makes Python's parent this actual shell.
    local parent=$$
    if [ "${BASH_SUBSHELL:-0}" -gt 0 ]; then
        parent=$(exec python3 -I -c 'import os; print(os.getppid())')
    fi
    ( while :; do curl -s -o /dev/null --max-time 5 "$URL/api/live/smoke?$q"; sleep 0.11; done ) >/dev/null 2>&1 &
    WATCH=$!; ab_track_pid --parent "$parent" "$WATCH"
    WATCH_PIDS+=("$WATCH")
}
shots_mark() { ab_count < "$T/shots.jsonl" 2>/dev/null || echo 0; }
# Screenshot calls after line $1 of the app's log: "<calls> <calls with crop>".
shots_since() { tail -n +$(($1 + 1)) "$T/shots.jsonl" | jq -rs '"\(length) \(map(select(.crop != null)) | length)"'; }
# The last crop asked for: "x,y,w,h q<cropQuality>" (points).
last_crop() {
    tail -n +$((${1:-0} + 1)) "$T/shots.jsonl" | grep -v '"crop": null' | tail -1 | python3 -Ic 'import json, sys
j = json.loads(sys.stdin.read() or "null")
print(",".join("%g" % v for v in j["crop"]) + " q%s" % j["cq"] if j else "none")'
}
crop_is() { LC=$(last_crop "$CROP_MARK"); [ "$LC" = "$1" ]; }
wait_crop() {
    local CROP_MARK; CROP_MARK=$(shots_mark)
    LC=none
    ab_wait_until 15 crop_is "$1" && return 0
    result FAIL "crop never became $1 (last $LC); see $T/shots.jsonl and $T/start.log" >&2
    exit 1
}
crop_state_is() {
    tail -n +$((CROP_MARK + 1)) "$T/shots.jsonl" | tail -1 | \
        jq -e --arg state "$1" 'if $state == "present" then .crop != null else .crop == null end' >/dev/null
}
wait_crop_state() {
    local CROP_MARK; CROP_MARK=$(shots_mark)
    ab_wait_until 15 crop_state_is "$1" && return 0
    result FAIL "fresh capture with crop $1 never arrived (last $(last_crop)); see $T/shots.jsonl and $T/start.log" >&2
    exit 1
}
# One dashboard poll by viewer $1 with the mouse at $2,$3 ("" = not over the
# frame): "rect=<X-Live-Crop rect> frame=<n> crop=<x,y,w,h of the crop's
# own tag> cq=<q> of=<frame n the crop was cut from> split=<ok|bad>", or
# "none" without a crop.
live_get() {
    local q="v=$1"; [ -n "$2" ] && q="$q&fx=$2&fy=$3"
    curl -s -D "$T/p.hdr" -o "$T/p.body" "$URL/api/live/smoke?$q"
    python3 -I - "$T/p.hdr" "$T/p.body" <<'PY'
import re, sys
hdr = open(sys.argv[1], errors="replace").read()
body = open(sys.argv[2], "rb").read()
m = re.search(r"(?im)^x-live-crop: *([^\r\n]*)", hdr)
if not m:
    print("none" + (" (crop bytes in the body)" if b"crop " in body else ""))
    sys.exit()
v = m.group(1).split(",")
n = int(v[0])
frame, crop = body[:-n], body[-n:]
fm = re.search(rb"shot (\d+) ", frame)
cm = re.search(rb"crop (\d+) (\d+) (\d+) (\d+) cq(\d+) frame (\d+) ", crop)
ok = frame.endswith(b"\xff\xd9") and crop.startswith(b"\xff\xd8") and fm and cm and b"crop " not in frame
g = [x.decode() for x in cm.groups()] if cm else ["?"] * 6
print("rect=%s frame=%s crop=%s cq=%s of=%s split=%s" % (",".join(v[1:]), fm.group(1).decode() if fm else "?",
      ",".join(g[:4]), g[4], g[5], "ok" if ok else "bad"))
PY
}
field_of() { sed -E "s/.*$1=([^ ]*).*/\1/" <<<"$2"; }
# Five polls while hovering at $1,$2 as h1: each crop was cut from the very
# frame it came with and sits where the header says.
paired() {
    local i r bad=0
    for i in 1 2 3 4 5; do
        r=$(live_get h1 "$1" "$2")
        [ "$(field_of split "$r")" = ok ] && [ "$(field_of frame "$r")" = "$(field_of of "$r")" ] &&
            [ "$(field_of rect "$r" | cut -d, -f1-4)" = "$(field_of crop "$r")" ] || { bad=1; echo "  unpaired: $r"; }
        sleep 0.15
    done
    return $bad
}
appmode '{}'
: > "$T/shots.jsonl"
STEP_BASE=$(grep -c 'live view: step' "$T/start.log")   # a new run starts at step 2
start_venue
watch_live p1; WP=$WATCH
sleep 5
M=$(shots_mark); sleep 3; read -r N C <<<"$(shots_since "$M")"
check "nobody's mouse over the frame: no crop ($C of $N captures)" eval '[ "$N" -ge 10 ] && [ "$C" = 0 ]'
watch_hover h1 0.5 0.5; WH=$WATCH
wait_crop "576,296,128,128 q80"
M=$(shots_mark); sleep 3; read -r N C <<<"$(shots_since "$M")"
check "mouse over the frame: a crop with every capture ($C of $N)" eval '[ "$N" -ge 10 ] && [ "$C" = "$N" ]'
check "centre, dpiScale 2: crop 256 px = 128 pt around the focus, cropQuality 80 (got $LC)" \
    [ "$LC" = "576,296,128,128 q80" ]
R=$(live_get h1 0.5 0.5); echo "  $R"
check "the poll gets the crop: px rect and window size (got $(field_of rect "$R"))" \
    [ "$(field_of rect "$R")" = "1152,592,256,256,2560,1440" ]
check "crop and frame paired in one response (5 polls)" paired 0.5 0.5
# A focus between px: the app rounds fractional edges outward, so the
# origin must sit on a whole px or the crop comes back 257 px wide.
unwatch "$WH"; watch_hover h1 0.4506 0.5; WH=$WATCH; wait_crop "513,296,128,128 q80"
R=$(live_get h1 0.4506 0.5)
check "focus between px: origin on a whole px, 256 px (asked $LC, got $(field_of rect "$R"))" \
    eval '[ "$LC" = "513,296,128,128 q80" ] && [ "$(field_of rect "$R")" = "1026,592,256,256,2560,1440" ]'
unwatch "$WH"; watch_hover h1 0.5 0.5; WH=$WATCH; wait_crop "576,296,128,128 q80"
R=$(live_get p1 "")
check "a poll without fx gets the frame alone ($R)" [ "$R" = none ]
unwatch "$WH"; watch_hover h1 0 0; WH=$WATCH; wait_crop "0,0,128,128 q80"
check "top-left edge: crop stays inside (got $LC)" [ "$LC" = "0,0,128,128 q80" ]
unwatch "$WH"; watch_hover h1 1 1; WH=$WATCH; wait_crop "1152,592,128,128 q80"
check "bottom-right edge: crop stays inside (got $LC)" [ "$LC" = "1152,592,128,128 q80" ]
R=$(live_get h1 1 1)
check "bottom-right edge: px rect (got $(field_of rect "$R"))" [ "$(field_of rect "$R")" = "2304,1184,256,256,2560,1440" ]
watch_hover h2 0.25 0.25; WH2=$WATCH; wait_crop "256,116,128,128 q80"
check "two browsers: the one that moved last has the focus (got $LC)" [ "$LC" = "256,116,128,128 q80" ]
unwatch "$WH2"; curl -s --max-time 5 -o /dev/null "$URL/api/live/smoke?v=h2"; wait_crop "1152,592,128,128 q80"
check "...and when it leaves, the other still over the frame gets it (got $LC)" \
    [ "$LC" = "1152,592,128,128 q80" ]
unwatch "$WH"; curl -s -o /dev/null "$URL/api/live/smoke?v=h1"   # the mouse left
sleep 1
M=$(shots_mark); sleep 3; read -r N C <<<"$(shots_since "$M")"
check "mouse left the frame: crops stop within 1 s ($C of $N)" eval '[ "$N" -ge 10 ] && [ "$C" = 0 ]'
watch_hover h1 0.5 0.5; WH=$WATCH; wait_crop "576,296,128,128 q80"
unwatch "$WH"   # gone without a word (tab closed)
sleep 2
M=$(shots_mark); sleep 3; read -r N C <<<"$(shots_since "$M")"
check "browser gone: its focus lapses, crops stop ($C of $N)" eval '[ "$N" -ge 10 ] && [ "$C" = 0 ]'

# fw: the browser's shown width. A frame at least that wide needs no crop.
FWD=$(tail -1 "$T/shots.jsonl" | jq -r .w)   # the venue's frame width now
# Captures over 3 s while h1 hovers at the centre sending fw=$1: "<N> <C>".
hover_fw() {
    local m; watch_hover h1 0.5 0.5 "$1"; WH=$WATCH
    case "$1" in
        "$FWD"|320) wait_crop_state absent ;;
        *) wait_crop "576,296,128,128 q80" ;;
    esac
    m=$(shots_mark); sleep 3; shots_since "$m"; unwatch "$WH"
}
read -r N C <<<"$(hover_fw $((FWD + 1)))"
check "fw $((FWD + 1)) wider than the ${FWD} px frame: a crop with every capture ($C of $N)" eval '[ "$N" -ge 10 ] && [ "$C" = "$N" ]'
read -r N C <<<"$(hover_fw "$FWD")"
check "fw ${FWD} = the frame's width: no crop ($C of $N)" eval '[ "$N" -ge 10 ] && [ "$C" = 0 ]'
read -r N C <<<"$(hover_fw 320)"
check "fw 320 under the frame's width: no crop ($C of $N)" eval '[ "$N" -ge 10 ] && [ "$C" = 0 ]'
read -r N C <<<"$(hover_fw "")"
check "no fw (an older dashboard): a crop with every capture ($C of $N)" eval '[ "$N" -ge 10 ] && [ "$C" = "$N" ]'
for g in -5 abc 0 1.5e3; do
    read -r N C <<<"$(hover_fw "$g")"
    check "fw '$g' ignored, as if none: a crop with every capture ($C of $N)" eval '[ "$N" -ge 10 ] && [ "$C" = "$N" ]'
done
curl -s --max-time 5 -o /dev/null "$URL/api/live/smoke?v=h1"; wait_crop_state absent   # the mouse left

appmode '{"src": [800, 450], "dpi": 1}'; relaunch_app
watch_hover h1 0.5 0.5; WH=$WATCH; wait_crop_state absent
M=$(shots_mark); sleep 3; read -r N C <<<"$(shots_since "$M")"
FW=$(tail -1 "$T/shots.jsonl" | jq -r .w)
check "frame not scaled down (${FW} px of 800): no crop ($C of $N)" eval '[ "$N" -ge 10 ] && [ "$C" = 0 ] && [ "$FW" = 800 ]'
unwatch "$WH"

# Wider than the 1920 px top step, so every step scales it down.
appmode '{"src": [2400, 1350], "dpi": 1}'; relaunch_app
watch_hover h1 0.5 0.5; WH=$WATCH; wait_crop "1072,547,256,256 q80"
check "dpiScale 1: crop 256 pt (got $LC)" [ "$LC" = "1072,547,256,256 q80" ]
R=$(live_get h1 0.5 0.5)
check "dpiScale 1: px rect (got $(field_of rect "$R"))" [ "$(field_of rect "$R")" = "1072,547,256,256,2400,1350" ]
unwatch "$WH"

# dpiScale 1.5: p / 1.5 * 1.5 is not always p again in floating point.
appmode '{"src": [2400, 1350], "dpi": 1.5}'; relaunch_app
watch_hover h1 0.4506 0.5; WH=$WATCH; wait_crop "635.333,364.667,170.667,170.667 q80"
R=$(live_get h1 0.4506 0.5)
check "dpiScale 1.5: still 256 px on a whole px (asked $LC, got $(field_of rect "$R"))" \
    [ "$(field_of rect "$R")" = "953,547,256,256,2400,1350" ]
unwatch "$WH"

appmode '{"src": [2400, 200], "dpi": 1}'; relaunch_app
watch_hover h1 0.5 0.5; WH=$WATCH; wait_crop "1072,0,256,256 q80"
check "window lower than the crop: asked from the top (got $LC)" [ "$LC" = "1072,0,256,256 q80" ]
R=$(live_get h1 0.5 0.5)
check "...and the app's clipped rect comes through (got $(field_of rect "$R"))" \
    [ "$(field_of rect "$R")" = "1072,0,256,200,2400,200" ]
unwatch "$WH"

appmode '{"crop": "old"}'; relaunch_app
watch_hover h1 0.5 0.5; WH=$WATCH; wait_crop_state absent
M=$(shots_mark); sleep 3; read -r N C <<<"$(shots_since "$M")"
check "app before #2002 (no crop in its schema): frames, no crop ($C of $N)" eval '[ "$N" -ge 10 ] && [ "$C" = 0 ]'
check "...said once in start's log" grep -q 'tc_get_screenshot has no crop' "$T/start.log"
check "...the poll gets the frame alone" [ "$(live_get h1 0.5 0.5)" = none ]
unwatch "$WH"

appmode '{"crop": "ignore"}'; relaunch_app
M=$(shots_mark)
watch_hover h1 0.5 0.5; WH=$WATCH; sleep 5
read -r N C <<<"$(shots_since "$M")"
check "app that answers a crop with one image: asked once, then no more ($C of $N)" eval '[ "$N" -ge 20 ] && [ "$C" = 1 ]'
check "...said in start's log" grep -q 'returned one image for a crop' "$T/start.log"
unwatch "$WH"

appmode '{}'; relaunch_app
M_LADDER=$(shots_mark)
watch_hover h1 0.5 0.5; WH=$WATCH
UPC=$(wait_step 0 70)
echo "  crops on, no limit: step 0 after ${UPC}s"
proxy '{"up_bps": 250000}'
DN=never
T0=$(date +%s)
LADDER_DEADLINE=$((SECONDS + 120))
while [ "$SECONDS" -lt "$LADDER_DEADLINE" ]; do [ "$(cur_step)" -ge 6 ] && { DN=$(( $(date +%s) - T0 )); break; }; sleep 0.2; done
echo "  crops on, 250 KB/s up: step $(cur_step) after ${DN}s"
check "crops on, tight upload: steps down to step 6 (640 px) or lower ($(cur_step), ${DN}s)" [ "$DN" != never ]
sleep 8
F_CROP=$(server_fps 5)
M=$(shots_mark); sleep 2; read -r N C <<<"$(shots_since "$M")"
echo "  crops on, 250 KB/s up at step $(cur_step): ${F_CROP} frames/s, crops $C of $N"
check "crops on, tight upload: frame rate recovers (${F_CROP}/s at step $(cur_step))" le 8 "$F_CROP"
check "crops on, tight upload: still a crop with every capture ($C of $N)" eval '[ "$N" -ge 10 ] && [ "$C" = "$N" ]'
# Tighter still, down to the bottom step, so the per-step report has them all.
proxy '{"up_bps": 80000}'
B8=$(wait_step 8 90)
echo "  crops on, 80 KB/s up: step 8 after ${B8}s"
sleep 4
# Per frame width: frame and crop bytes, and the crop quality, which follows
# the step (80 down to 640 px, 65 at 480, 55 at 320).
echo "  crops on, bytes per capture by step (frame / crop, crop quality):"
tail -n +$((M_LADDER + 1)) "$T/shots.jsonl" | jq -rs '
    map(select(.crop != null)) | group_by(.w) | reverse | .[] |
    "    \(.[0].w) px q\(.[0].q): frame \(map(.bytes) | add / length / 1024 | floor) KB, crop \(map(.cbytes) | add / length / 1024 | floor) KB, cropQuality \(map(.cq) | unique | join("/")), \(length) captures"'
BADCQ=$(jq -s 'map(select(.crop != null and .cq != (if .w <= 320 then 55 elif .w <= 480 then 65 else 80 end))) | length' "$T/shots.jsonl")
check "crop quality follows the step: 80 at 640 px and up, 65 at 480, 55 at 320 ($BADCQ off)" [ "$BADCQ" = 0 ]
proxy '{}'
unwatch "$WH"; unwatch "$WP"
stop_venue
rm -f "$APP_MODE"

log "q. 30 fps, capture in flight, the stream"
# The stream's reader (GET /api/live/smoke/stream), one mode per call:
#   fmt   <secs>          records for <secs>: their form, fps, steps, and
#                         whether each frame/crop split cleanly
#   slow  <secs> <delay>  a browser that takes <delay> s per record (small
#                         receive buffer): records read, frames skipped, the
#                         last records' age
#   cap   <n>             <n> streams open at once, then one more: statuses
#   life  <secs>          records until the stream ends: count, end time
# STREAM_COOKIE (env) goes with the request as its Cookie header.
# Prints one JSON line. $1 = mode, $2 = query, rest = the mode's numbers.
cat > "$T/stream.py" <<'PY'
import http.client, json, os, socket, struct, sys, time
port, mode, query = int(sys.argv[1]), sys.argv[2], sys.argv[3]
args = [float(a) for a in sys.argv[4:]]
def opn(q, rcv=0):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=2 if mode == "open" else 10)
    c.connect()
    if rcv:
        c.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcv)
    cookie = os.environ.get("STREAM_COOKIE")
    c.request("GET", "/api/live/smoke/stream?" + q, headers={"Cookie": cookie} if cookie else {})
    return c, c.getresponse()
def record(r):
    n = struct.unpack(">I", r.read(4))[0]
    h = json.loads(r.read(n))
    frame = r.read(h["frame"])
    crop = r.read(h["crop"]["bytes"]) if "crop" in h else b""
    ready = os.environ.get("STREAM_READY")
    if ready and mode == "fmt":
        open(ready, "w").close()
    return h, frame, crop
if mode == "open":
    c, r = opn(query)
    out = {"status": r.status}
    r.close(); c.close()
elif mode == "fmt":
    c, r = opn(query)
    out = {"status": r.status, "type": r.getheader("Content-Type"), "cache": r.getheader("Cache-Control"),
           "accel": r.getheader("X-Accel-Buffering"), "chunked": r.getheader("Transfer-Encoding")}
    t0, n, steps, bad, keys, seqs, ages = time.time(), 0, set(), 0, set(), [], []
    while time.time() - t0 < args[0]:
        h, frame, crop = record(r)
        n += 1
        steps.add(h.get("step"))
        keys |= set(h)
        seqs.append(h["seq"])
        ages.append(time.time() * 1000 - h["t"])
        ok = frame.startswith(b"\xff\xd8") and frame.endswith(b"\xff\xd9") and b"crop " not in frame
        if crop:
            ok = ok and crop.startswith(b"\xff\xd8") and crop.endswith(b"\xff\xd9") and b"crop " in crop
        bad += 0 if ok else 1
    span = time.time() - t0
    out.update(n=n, fps=round(n / span, 1), steps=sorted(s for s in steps if s is not None), bad=bad,
               keys=sorted(keys), increasing=all(b > a for a, b in zip(seqs, seqs[1:])),
               age_ms=round(sum(ages) / len(ages)))
    r.close(); c.close()
    out["ended"] = time.time()
elif mode == "slow":
    c, r = opn(query, 32768)
    t0, n, skipped, last, ages = time.time(), 0, 0, None, []
    while time.time() - t0 < args[0]:
        h, _, _ = record(r)
        n += 1
        if last is not None:
            skipped += h["seq"] - last - 1
        last = h["seq"]
        ages.append(time.time() * 1000 - h["t"])
        time.sleep(args[1])
    out = {"n": n, "skipped": skipped, "last_age_ms": round(max(ages[-3:]))}
elif mode == "life":
    # Records until the stream ends (or <secs>): how many, and when it ended.
    c, r = opn(query)
    n, t0 = 0, time.time()
    try:
        while time.time() - t0 < args[0]:
            record(r)
            n += 1
            if n > 20 and os.environ.get("STREAM_READY"):
                open(os.environ["STREAM_READY"], "w").close()
    except Exception:
        pass
    out = {"status": r.status, "n": n, "ended": round(time.time(), 2)}
elif mode == "cap":
    held = [opn(query + "&v=cap%d" % i) for i in range(int(args[0]))]
    c, r = opn(query + "&v=over")
    t0 = time.time()
    a = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    a.request("GET", "/api/apps")
    ar = a.getresponse(); ar.read()
    p = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    p.request("GET", "/api/live/smoke?v=poller")
    pr = p.getresponse(); pr.read()
    out = {"held": sum(1 for _, h in held if h.status == 200), "over": r.status,
           "retry": r.getheader("Retry-After"), "apps": ar.status, "apps_s": round(time.time() - t0, 3),
           "poll": pr.status}
    for hc, hr in held:
        hr.close(); hc.close()
print(json.dumps(out))
PY
stream() { python3 -I "$T/stream.py" "$PORT" "$@"; }
# Captures the app made in the last $1 s (from its log): "<calls/s> <most at once>
# <widths>", calls at or under width $2 only when given.
cap_rate() {
    python3 -I - "$T/shots.jsonl" "$1" "${2:-0}" <<'PY'
import json, sys, time
secs, maxw = float(sys.argv[2]), int(sys.argv[3])
now = time.time()
L = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]
L = [x for x in L if "in" in x and x["out"] >= now - secs and (not maxw or x["w"] <= maxw)]
ev = sorted([(x["in"], 1) for x in L] + [(x["out"], -1) for x in L])
cur = most = 0
for _, d in ev:
    cur += d
    most = max(most, cur)
print("%.1f %d %s" % (len(L) / secs, most, ",".join(str(w) for w in sorted({x["w"] for x in L})) or "-"))
PY
}
view() {  # $1 = JSON body for POST /api/live/smoke/view; prints the status
    curl -s --max-time 5 -o /dev/null -w '%{http_code}' -X POST -H 'Content-Type: application/json' -d "$1" "$URL/api/live/smoke/view"
}
appmode '{}'
: > "$T/shots.jsonl"
start_venue
# Speed: every step at 30 fps (the server keeps the pick for this app).
check "the live mode set to speed" [ "$(view '{"v":"q0","mode":"speed"}')" = 200 ]
watch_live q1; WQ=$WATCH
sleep 8
read -r R MOST WS <<<"$(cap_rate 4)"
echo "  speed, no app latency: $R captures/s, at most $MOST at once ($WS px)"
check "speed at 30 fps: the app is asked ~30 times a second ($R/s, $WS px)" le 26 "$R"
appmode '{"delay": 80}'
sleep 4
read -r R MOST WS <<<"$(cap_rate 5)"
echo "  app takes 80 ms a capture: $R captures/s, at most $MOST at once"
check "80 ms a capture: still ~30 a second ($R/s), calls overlap ($MOST at once, at most 3)" \
    eval 'le 26 "$R" && [ "$MOST" -ge 2 ] && [ "$MOST" -le 3 ]'
S=$(stream fmt "w=1920&v=s1" 4)
echo "  stream: $S"
check "the stream: 200, chunked octet-stream, no-store, X-Accel-Buffering: no" \
    eval '[ "$(jq -r "[.status, .type, .cache, .accel, .chunked] | join(\" \")" <<<"$S")" = "200 application/octet-stream no-store no chunked" ]'
check "the stream's records: header {frame, seq, step, t, window}, frame JPEG whole, seq rising" \
    eval '[ "$(jq -c .keys <<<"$S")" = "[\"frame\",\"seq\",\"step\",\"t\",\"window\"]" ] && [ "$(jq .bad <<<"$S")" = 0 ] && [ "$(jq .increasing <<<"$S")" = true ]'
check "the stream brings ~30 frames a second ($(jq .fps <<<"$S")/s)" le 26 "$(jq .fps <<<"$S")"
appmode '{}'
# The crop rides in the record when this browser's mouse is over the frame (/view).
( while :; do view '{"v":"s2","w":1920,"fx":0.5,"fy":0.5}' >/dev/null; sleep 0.5; done ) &
VP=$!; ab_track_pid "$VP"; WATCH_PIDS+=("$VP")
wait_crop "576,296,128,128 q80"
S=$(stream fmt "w=1920&v=s2" 3)
check "a stream whose browser hovers (/view) gets the crop in each record, split cleanly ($(jq -c .keys <<<"$S"), bad $(jq .bad <<<"$S"))" \
    eval '[ "$(jq -c .keys <<<"$S")" = "[\"crop\",\"frame\",\"seq\",\"step\",\"t\",\"window\"]" ] && [ "$(jq .bad <<<"$S")" = 0 ]'
check "/view sets the focus: the venue crops there (got $(last_crop))" [ "$(last_crop)" = "576,296,128,128 q80" ]
unwatch "$VP"
check "/view without fx/fy: the mouse left, crops stop" eval '[ "$(view "{\"v\":\"s2\",\"w\":1920}")" = 200 ] && sleep 1.5 && M=$(shots_mark) && sleep 2 && [ "$(shots_since "$M" | cut -d" " -f2)" = 0 ]'
check "/view takes JSON only ($(curl -s -o /dev/null -w '%{http_code}' -X POST -d 'w=640' "$URL/api/live/smoke/view"))" \
    [ "$(curl -s -o /dev/null -w '%{http_code}' -X POST -d 'w=640' "$URL/api/live/smoke/view")" = 415 ]
check "/view for an unknown app: 404" \
    [ "$(curl -s -o /dev/null -w '%{http_code}' -X POST -H 'Content-Type: application/json' -d '{}' "$URL/api/live/nosuchapp/view")" = 404 ]
( while :; do view '{"v":"s3","w":640}' >/dev/null; sleep 0.5; done ) &
VP=$!; ab_track_pid "$VP"; WATCH_PIDS+=("$VP")
wait_w 640 15
check "/view w=640 caps the frames (got $FRAME_W)" [ "$FRAME_W" = 640 ]
unwatch "$VP"
cap_gone() { FRAME_W=$(frame_w); [ "$FRAME_W" -gt 640 ] 2>/dev/null; }
require "viewer width cap never lapsed; see $T/start.log" ab_wait_until 10 cap_gone
check "...and the cap goes 5 s after its last /view (got $FRAME_W)" [ "$FRAME_W" -gt 640 ]
S=$(stream slow "w=1920&v=s4" 8 0.3)
echo "  slow reader: $S"
check "a slow reader gets frames skipped, not a backlog ($(jq .skipped <<<"$S") skipped, last ones $(jq .last_age_ms <<<"$S") ms old)" \
    eval '[ "$(jq .skipped <<<"$S")" -gt 20 ] && [ "$(jq .last_age_ms <<<"$S")" -lt 1500 ]'
S=$(stream cap "w=640" 32)
echo "  32 streams open: $S"
check "32 streams open at once; the 33rd gets 503 (Retry-After 30)" \
    eval '[ "$(jq .held <<<"$S")" = 32 ] && [ "$(jq .over <<<"$S")" = 503 ] && [ "$(jq -r .retry <<<"$S")" = 30 ]'
check "...meanwhile /api/apps answers at once ($(jq .apps_s <<<"$S") s) and the poll works ($(jq .poll <<<"$S"))" \
    eval '[ "$(jq .apps <<<"$S")" = 200 ] && le "$(jq .apps_s <<<"$S")" 0.5 && [ "$(jq .poll <<<"$S")" = 200 ]'
stream_opens() { [ "$(stream open "w=640&v=s5" | jq .status)" = 200 ]; }
check "...and once they close a stream opens again" ab_wait_until 10 stream_opens
Q_STOP_BASE=$(grep -c 'live stream stopped' "$T/start.log")
unwatch "$WQ"
# A stream alone keeps the venue streaming; it ends within the stop delay
# once the stream closes.
q_stopped() { [ "$(grep -c 'live stream stopped' "$T/start.log")" -gt "$Q_STOP_BASE" ]; }
require "previous viewers never stopped streaming; see $T/start.log" wait_running 30 "$START_PID" q_stopped
Q_STOP_BASE=$(grep -c 'live stream stopped' "$T/start.log")
S=$(stream fmt "w=1920&v=s6" 10)
Q_STOP_T0=$(jq -r '.ended * 1000 | floor' <<<"$S")
check "a stream alone keeps the venue streaming for 10 s ($(jq .n <<<"$S") frames, $(jq .fps <<<"$S")/s)" le 26 "$(jq .fps <<<"$S")"
STOPPED=
while [ "$(( $(ab_date now ms) - Q_STOP_T0 ))" -lt 30000 ]; do
    if [ "$(grep -c 'live stream stopped' "$T/start.log")" -gt "$Q_STOP_BASE" ]; then
        STOPPED=$(( $(ab_date now ms) - Q_STOP_T0 )); break
    fi
    sleep 0.1
done
require "stream never stopped after closing; see $T/start.log" test -n "$STOPPED"
check "...and stops within 10 s once it closes (${STOPPED} ms)" [ "$STOPPED" -le 10000 ]
unwatch "$WQ"
stop_venue
# Live needs the operator role (it comes with control): viewers and share
# links get 403 on the poll, the stream and /view; operators get them.
start_venue
KT=$("$SBIN" token operator new keeper --role admin --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1)
VT=$("$SBIN" token operator new looker --role viewer --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1)
OT=$("$SBIN" token operator new driver --role operator --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1)
SH=$(curl -s -X POST -H 'Content-Type: application/json' -H "Cookie: abtoken=$KT" -d '{}' \
     "$URL/api/admin/share/new" | jq -r .token)
# $1 = Cookie header; prints "<poll> <stream> <view>" HTTP codes.
live_codes() {
    local p st v
    p=$(curl -s -o /dev/null -w '%{http_code}' --max-time 5 -H "Cookie: $1" "$URL/api/live/smoke?v=role")
    st=$(curl -s -o /dev/null -w '%{http_code}' --max-time 2 -H "Cookie: $1" "$URL/api/live/smoke/stream?v=role&w=320")
    v=$(curl -s -o /dev/null -w '%{http_code}' --max-time 5 -X POST -H 'Content-Type: application/json' \
        -H "Cookie: $1" -d '{"v":"role"}' "$URL/api/live/smoke/view")
    echo "$p $st $v"
}
C=$(live_codes "abtoken=$VT")
check "a viewer gets no live: 403 on poll, stream and /view (got $C)" [ "$C" = "403 403 403" ]
check "a share link gets no live: 403 on poll, stream and /view (got $(live_codes "abshare=$SH"))" \
    [ "$(live_codes "abshare=$SH")" = "403 403 403" ]
check "...while a share link still sees the app list (got $(curl -s -o /dev/null -w '%{http_code}' -H "Cookie: abshare=$SH" "$URL/api/apps"))" \
    [ "$(curl -s -o /dev/null -w '%{http_code}' -H "Cookie: abshare=$SH" "$URL/api/apps")" = 200 ]
operator_frame() {
    [ "$(curl -s -o /dev/null -w '%{http_code}' --max-time 2 -H "Cookie: abtoken=$OT" "$URL/api/live/smoke?v=role")" = 200 ]
}
require "operator live frame never arrived; see $T/start.log and $T/serve.log" wait_running 30 "$START_PID" operator_frame
C=$(live_codes "abtoken=$OT")
check "an operator watches: 200 on poll, stream and /view (got $C)" [ "$C" = "200 200 200" ]
C=$(live_codes "abtoken=$KT")
check "an admin watches: 200 on poll, stream and /view (got $C)" [ "$C" = "200 200 200" ]
# An open stream of a dashboard session whose role is lowered to viewer ends.
OS=$(curl -s -D - -o /dev/null -X POST -H 'Content-Type: application/json' -d "{\"token\":\"$OT\"}" \
     "$URL/api/login" | tr -d '\r' | grep -io 'abtoken=os-[0-9a-zA-Z_-]*' | head -1)
STREAM_READY="$T/lower.ready" STREAM_COOKIE="$OS" python3 -I "$T/stream.py" "$PORT" life "w=640&v=s10" 30 > "$T/lower.json" 2>&1 &
LP=$!; ab_track_pid "$LP"; WATCH_PIDS+=("$LP")
require "session stream never delivered 21 frames; see $T/lower.json and $T/serve.log" wait_running 30 "$LP" test -e "$T/lower.ready"
"$SBIN" token operator new driver --role viewer --data "$DATA" > /dev/null   # same name: the session's role drops
RT=$(ab_date now seconds)
ab_wait_or_fail "$LP" 180; wait "$LP"
S=$(cat "$T/lower.json")
EA=$(python3 -c "print('%.1f' % ($(jq .ended <<<"$S" 2>/dev/null || echo 0) - $RT))")
echo "  stream of a session lowered to viewer: $S, ended ${EA}s after the change"
check "a session's stream ends within 4 s once its role is lowered to viewer (${OS:+session ok}, $(jq .n <<<"$S") frames before, ended after ${EA}s)" \
    eval '[ -n "$OS" ] && [ "$(jq .status <<<"$S")" = 200 ] && [ "$(jq .n <<<"$S")" -gt 20 ] && le "$EA" 4 && le 0 "$EA"'
"$SBIN" token operator revoke looker --data "$DATA" > /dev/null
"$SBIN" token operator revoke driver --data "$DATA" > /dev/null
# A stream is checked again while open: its operator token revoked, it ends.
WT=$("$SBIN" token operator new watcher --role operator --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1)
STREAM_READY="$T/life.ready" STREAM_COOKIE="abtoken=$WT" python3 -I "$T/stream.py" "$PORT" life "w=640&v=s8" 30 > "$T/life.json" 2>&1 &
LP=$!; ab_track_pid "$LP"; WATCH_PIDS+=("$LP")
require "token stream never delivered 21 frames; see $T/life.json and $T/serve.log" wait_running 30 "$LP" test -e "$T/life.ready"
"$SBIN" token operator revoke watcher --data "$DATA" > /dev/null
RT=$(ab_date now seconds)
ab_wait_or_fail "$LP" 180; wait "$LP"
S=$(cat "$T/life.json")
EA=$(python3 -c "print('%.1f' % ($(jq .ended <<<"$S" 2>/dev/null || echo 0) - $RT))")
echo "  stream of a revoked token: $S, ended ${EA}s after the revoke"
check "a stream whose token is revoked ends within 4 s ($(jq .n <<<"$S") frames before, ended after ${EA}s)" \
    eval '[ "$(jq .status <<<"$S")" = 200 ] && [ "$(jq .n <<<"$S")" -gt 20 ] && le "$EA" 4 && le 0 "$EA"'
"$SBIN" token operator revoke keeper --data "$DATA" > /dev/null   # open mode again
stop_venue
# A serve without TCP_NOTSENT_LOWAT queues seconds of records for a slow
# reader (what the dashboard's backlog check is for).
stop_serve
ANCHORBOLT_TEST_NO_NOTSENT_LOWAT=1 start_serve "$SBIN"
start_venue
watch_live q6; WQ=$WATCH
sleep 3
S=$(stream slow "w=1920&v=s9" 8 0.3)
echo "  slow reader, TCP_NOTSENT_LOWAT off: $S"
check "TCP_NOTSENT_LOWAT off (test stand-in for Windows): a slow reader's records queue ($(jq .last_age_ms <<<"$S") ms old)" \
    eval '[ "$(jq .last_age_ms <<<"$S")" -gt 1500 ]'
unwatch "$WQ"
stop_venue
stop_serve
start_serve "$SBIN"
# A stream open at shutdown does not hold serve up.
start_venue
( STREAM_READY="$T/stop-stream.ready" python3 -I "$T/stream.py" "$PORT" fmt "w=640&v=s7" 30 >"$T/stop-stream.log" 2>&1 ) &
SP7=$!; ab_track_pid "$SP7"; WATCH_PIDS+=("$SP7")
require "shutdown stream never opened; see $T/stop-stream.log and $T/serve.log" wait_running 30 "$SP7" test -e "$T/stop-stream.ready"
T0=$(ab_date now seconds)
stop_serve
SD=$(python3 -c "print('%.1f' % ($(ab_date now seconds) - $T0))")
check "serve stops within 3 s with a stream open (${SD}s)" le "$SD" 3
unwatch "$SP7"
start_serve "$SBIN"
stop_venue
rm -f "$APP_MODE"
proxy '{}'

log "o. versions: proto 0 needs the same AnchorBolt version on both sides"
VER=$("$SBIN" --version | awk '{print $2}')
VRE=${VER//./\\.}
MISMATCH='the fleet server does not take this venue'
hb_count() { find "$DATA" -name 'heartbeat-*.jsonl' -path '*smoke*' -exec cat {} + 2>/dev/null | ab_count; }
spooled() { cat "$VLOG"/spool/rec-*.jsonl 2>/dev/null | grep -c '"kind":"heartbeat"'; }
mismatch_lines() { grep -c "$MISMATCH" "$T/start.log"; }
offline() { [ "$(field .live)" = false ]; }
not_reachable() {
    require "venue never became not reachable; see $T/serve.log" wait_running 30 "$SERVE_PID" offline
}
mismatch_spooled() { [ "$(mismatch_lines)" -gt "$L0" ] && [ "$(spooled)" -gt "$S0" ]; }
old_spooled() {
    tail -n +$((OLD_LOG0 + 1)) "$T/start.log" | grep -qi -e mismatch -e 404 -e 'does not take' && [ "$(spooled)" -gt "$S0" ]
}
spool_drained() { [ "$(hb_count)" -ge "$((H0 + S1))" ] && [ "$(field .live)" = true ]; }
# This start, saying another version (test hook), against this serve.
not_reachable
H0=$(hb_count); L0=$(mismatch_lines); S0=$(spooled)
ANCHORBOLT_TEST_VERSION=0.0.0-test launch_venue "$BIN"
AP=$(wait_app) || { result FAIL "mismatched app never started; see $T/start.log"; exit 1; }
require "version mismatch and spool growth never observed; see $T/start.log and $T/serve.log" wait_running 30 "$START_PID" mismatch_spooled
grep "'smoke' sent .*AnchorBolt version mismatch" "$T/serve.log" | tail -1 | sed 's/^/  serve: /'
grep "$MISMATCH" "$T/start.log" | tail -1 | sed 's/^/  venue: /'
check "another version: serve answers 400 version_mismatch naming both versions, and logs it" \
    grep -q "'smoke' sent /api/v/smoke/[a-z]*: AnchorBolt version mismatch: this venue (\`anchorbolt start\`) runs AnchorBolt 0\\.0\\.0-test (protocol 0), this fleet server (\`anchorbolt-server serve\`) runs AnchorBolt $VRE (protocol 0)\\. Run the same AnchorBolt version on both sides\\." "$T/serve.log"
check "another version: the venue says it once ($(( $(mismatch_lines) - L0 )) lines), with the 400 and both versions" \
    eval '[ $(( $(mismatch_lines) - L0 )) = 1 ] && grep "$MISMATCH" "$T/start.log" | tail -1 | grep -q "HTTP 400): AnchorBolt version mismatch: .*0\.0\.0-test.*runs AnchorBolt $VRE"'
check "another version: the app is still supervised (pid ${AP:-none})" eval '[ -n "$AP" ] && kill -0 "$AP" 2>/dev/null'
check "another version: nothing stored ($H0 -> $(hb_count)), the records wait in the spool ($S0 -> $(spooled) heartbeats)" \
    eval '[ "$(hb_count)" = "$H0" ] && [ "$(spooled)" -gt "$S0" ]'
check "another version: not reachable for commands" [ "$(field .live)" = false ]
S1=$(( $(spooled) - S0 ))   # made while refused
stop_venue
# The same version again: the spool drains.
launch_venue "$BIN"
require "compatible venue never reported/drained spool; see $T/start.log and $T/serve.log" wait_running 60 "$START_PID" spool_drained
check "same version: the spooled records arrive ($H0 -> $(hb_count), $S1 were waiting) and the venue is reachable" \
    eval '[ "$(hb_count)" -ge $((H0 + S1)) ] && [ "$(field .live)" = true ]'
stop_venue

# An older build has no /api/v: each side gets 404 from the other. Its serve
# is the old binary's sibling anchorbolt-server (split builds), else
# `<old> serve` (one binary).
NOAPI='HTTP 404): this server has no /api/v venue endpoints: it runs an older AnchorBolt, or --server is not a fleet server'
for O in ${OLDS[@]+"${OLDS[@]}"}; do
    OV=$("$O" --version | awk '{print $2}')
    OS=$(dirname "$O")/anchorbolt-server
    [ -x "$OS" ] || OS=$O
    log "o. $OV binaries ($O, serve $OS) against this version"
    # An old start against this serve: 404 on its old paths, nothing stored.
    not_reachable
    H0=$(hb_count); S0=$(spooled); OLD_LOG0=$(ab_count < "$T/start.log")
    launch_venue "$O"
    AP=$(wait_app) || { result FAIL "old app never started; see $T/start.log"; exit 1; }
    require "old venue mismatch/404 and spool growth never observed; see $T/start.log and $T/serve.log" wait_running 30 "$START_PID" old_spooled
    grep -i -e 'mismatch' -e '404' -e 'does not take' "$T/start.log" | tail -1 | sed 's/^/  old venue: /'
    check "$OV start vs this serve: its old paths get 404" \
        sh -c "code=\$(curl -s -o /dev/null -w '%{http_code}' -X POST -H 'Authorization: Bearer $TOKEN' -H 'Content-Type: application/json' -d '{}' '$URL/api/records/smoke'); [ \"\$code\" = 404 ]"
    check "$OV start vs this serve: nothing stored ($H0 -> $(hb_count)), not reachable" \
        eval '[ "$(hb_count)" = "$H0" ] && [ "$(field .live)" = false ]'
    stop_venue
    # This start against an old serve: 404, said once, records spooled.
    stop_serve
    start_serve "$OS"
    H0=$(hb_count); L0=$(mismatch_lines); S0=$(spooled)
    launch_venue "$BIN"
    AP=$(wait_app) || { result FAIL "app against old serve never started; see $T/start.log"; exit 1; }
    require "old-server mismatch/404 and spool growth never observed; see $T/start.log and $T/serve.log" wait_running 30 "$START_PID" mismatch_spooled
    grep "$MISMATCH" "$T/start.log" | tail -1 | sed 's/^/  venue: /'
    check "this start vs $OV serve: the venue says it once ($(( $(mismatch_lines) - L0 )) lines), as no /api/v (404)" \
        eval '[ $(( $(mismatch_lines) - L0 )) = 1 ] && grep "$MISMATCH" "$T/start.log" | tail -1 | grep -qF "$NOAPI"'
    check "this start vs $OV serve: the app is still supervised (pid ${AP:-none})" eval '[ -n "$AP" ] && kill -0 "$AP" 2>/dev/null'
    check "this start vs $OV serve: nothing stored ($H0 -> $(hb_count)), records spooled ($S0 -> $(spooled) heartbeats)" \
        eval '[ "$(hb_count)" = "$H0" ] && [ "$(spooled)" -gt "$S0" ]'
    S1=$(( $(spooled) - S0 ))   # made while refused
    stop_venue
    stop_serve
    start_serve "$SBIN"
    launch_venue "$BIN"
    require "compatible venue never drained spool; see $T/start.log and $T/serve.log" wait_running 60 "$START_PID" spool_drained
    check "...back on this serve: the spooled records arrive ($H0 -> $(hb_count), $S1 were waiting)" \
        eval '[ "$(hb_count)" -ge $((H0 + S1)) ]'
    stop_venue
done
[ ${#OLDS[@]} = 0 ] && result SKIP "o. older binary compatibility: no older binaries given"
stop_serve

echo
echo "live frames/s at the server:$FPS_OUT"
echo "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
[ $FAILS -eq 0 ]
