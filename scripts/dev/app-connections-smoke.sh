#!/usr/bin/env bash
# start's connections to the app's MCP server (Linux/macOS). The fake app serves
# MCP like TrussC v0.9.1: 4 worker threads, each holding its connection
# while keep-alive lasts (5 s idle), so a 5th
# connection waits until a worker is free (TrussC #2019). `anchorbolt start`
# supervises it and streams live view to a local `anchorbolt-server serve` while a
# browser stream watches at 30 fps and live input flows (moves at ~20/s, a
# click a second). For 20 s, every 200 ms, start's connections to the app
# are counted (ss; longer, up to 60 s, until there are 20 samples), and a
# separate client asks the app for health every 0.5 s. Checks:
#   a. start never holds more than 3 connections to the app, so one worker
#      stays free for others, and does hold 2 or more at once (live captures
#      overlap): counted both by ss samples of start's ESTABLISHED sockets and
#      by the app (each connection's open and close), since ss misses most
#      40 ms capture connections on a busy host (see held.py)
#   b. the health poll and live input reuse their connections: their new
#      ones (the app counts them by User-Agent and first tool) come at under
#      1 a second. Live captures open one per call, since the app reports
#      TrussC v0.9.1; their rate and TIME_WAIT growth are printed
#   d. live view keeps 30 fps: also catches captures kept on a connection
#      while the app's replies wait for a delayed ACK (~13 fps)
#   c. the separate client is always answered within 1 s
#   e. every click arrives (each by its x; the last ones sent get up to
#      5 s, as the app sees them after start's next poll), none refused;
#      more than 10 sent (it waits up to 60 s more for them)
#   k. restart as v0.9.2 (TCP_NODELAY, 1 s idle, 100 requests, 8 workers):
#      at 30 fps, at least 100 captures and at most one new connection per
#      20 calls, at most 3 held, health and the separate client answered.
#      Drop 5 kept capture calls without an answer: each is resent on a new
#      connection, frames continue, no screenshot failure notice. Restart
#      as v0.9.1: one connection per capture again, with a change notice.
#      This section adds about 40 s (under 90 s including bounded waits).
#   h. a slower capture (90 ms, so live would want 3 calls at once): still
#      at most 3 connections, the separate client still answered within 1 s
#   i. captures of 6.5 s each, so start's slots stay busy longer than the
#      health poll waits for one (1 s here, a test hook; 5 s for real): the
#      poll is skipped with a notice, not counted as a miss: no "health
#      poll miss", never responding:false, the app is not restarted; the
#      separate client is still answered within 1 s
#   f. live stops: start's connections close (none left within 3 s, apart
#      from a health poll's)
#   j. live again: the first frame within 3 s, then no gap over 1 s
#   g. tool calls without live (once j's live run has stopped): answered,
#      and no connection left open between them
#
#   scripts/dev/app-connections-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports. Needs python3, curl, jq, and ss (Linux) or lsof (macOS). Takes about four minutes.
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
SOCKET_TOOL=ss
[ "$(ab_os)" != macos ] || SOCKET_TOOL=lsof
for t in python3 curl jq "$SOCKET_TOOL"; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done

source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT MCP_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-conns.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
# start looks for remote desktop tools under this (empty) root instead of the
# real install paths and PATH (a test hook), so none installed here is run.
export ANCHORBOLT_TEST_RD_ROOT=$T/no-rdesk
mkdir -p "$ANCHORBOLT_TEST_RD_ROOT" "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME" "$T/app"
DATA=$T/data
VLOG=$T/venue-logs
URL=http://127.0.0.1:$PORT

SERVE_PID=
START_PID=
BG_PIDS=()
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
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}

trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

# The app: MCP on a pool of 4 workers like TrussC v0.9.1. A worker serves one
# connection until it closes or sits idle for 5 s (keep-alive); connections
# beyond 4 wait in the accept queue. Like cpp-httplib (no TCP_NODELAY), a
# reply under 16 KB goes out in one send, a larger one as headers, then body.
# APP_VERSION_FILE (or APP_VERSION) selects the reported version at launch;
# v0.9.2 uses 8 workers, TCP_NODELAY, 1 s idle and 100 requests per connection.
# APP_DROP enables five unanswered kept captures, with matching retries logged.
# Tools: health, a fake JPEG screenshot of ~38 KB (a 960 px frame's size: its
# reply is two sends) that takes 40 ms (two calls overlap at 30 fps, like a
# real GPU's capture), input tools that log each call. $APP_DELAY (a file,
# read per call) sets the screenshot's ms instead. Each new connection's
# first request goes to $APP_CONNS with its User-Agent (start's:
# cpp-httplib) and tool; it also goes to $APP_HELD (an id, User-Agent, the
# time), and so does its close (the id, the time): when its worker sees it
# end, or earlier, when a new connection of start's finds its FIN queued.
cat > "$T/app/smokeapp" <<'EOF'
#!/usr/bin/env -S python3 -I
import base64, http.server, itertools, json, os, queue, socket, threading, time
try:
    VERSION = open(os.environ["APP_VERSION_FILE"]).read().strip()
except (KeyError, OSError):
    VERSION = os.environ.get("APP_VERSION", "v0.9.1")
MODERN = VERSION == "v0.9.2"
WORKERS = 8 if MODERN else 4
KEEPALIVE = 1 if MODERN else 5
port = int(os.environ["TRUSSC_MCP_PORT"])
open(os.environ["APP_PIDFILE"], "w").write(str(os.getpid()))
import subprocess
with open(os.environ["AB_CHILDREN"], "a") as f:
    f.write("%d %s\n" % (os.getpid(), subprocess.check_output(["ps", "-o", "lstart=", "-p", str(os.getpid())], env=dict(os.environ, LC_ALL="C")).decode().strip()))
calls, conns, held = os.environ["APP_CALLS"], os.environ["APP_CONNS"], os.environ["APP_HELD"]
lock = threading.Lock()
ids = itertools.count()
TOOLS = ("tc_get_health", "tc_get_screenshot", "tc_mouse_move", "tc_mouse_click", "tc_count")
socks = {}       # start's open connections by id (under lock)
pending = None   # one injected drop at a time: (body, connection id)
dropped = 0
def append(path, rec):
    with lock, open(path, "a") as f:
        f.write(json.dumps(rec) + "\n")
def peer_closed(s):   # the peer's FIN is queued (a read would return EOF)
    try:
        d = socket.socket(fileno=os.dup(s.fileno()))   # nonblocking peek, owner untouched
    except OSError:
        return False
    try:
        d.setblocking(False)
        return d.recv(1, socket.MSG_PEEK) == b""
    except OSError:   # no data yet (BlockingIOError), or the socket is gone
        return False
    finally:
        d.close()
class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"   # keep-alive unless the client says close
    timeout = KEEPALIVE             # an idle connection closes after this
    def log_message(self, *a): pass
    def setup(self):
        super().setup()
        self.first = True
        self.requests = 0
        if MODERN:
            self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    def finish(self):
        super().finish()
        t = time.time()   # before it leaves socks: a later open finds it there or opens after t
        with lock:
            socks.pop(getattr(self, "id", None), None)
        if not self.first:
            append(held, {"id": self.id, "close": t})
    def do_POST(self):
        global pending, dropped
        raw = self.rfile.read(int(self.headers["Content-Length"]))
        req = json.loads(raw)
        first = self.first
        self.requests += 1
        ua = self.headers.get("User-Agent", "")
        m, p = req.get("method"), req.get("params", {})
        name, args = p.get("name"), p.get("arguments", {})
        if self.first:
            self.first = False
            self.id = "%d:%d" % (os.getpid(), next(ids))
            self.capture = name == "tc_get_screenshot" and ua.startswith("cpp-httplib")
            append(conns, {"t": time.time(), "ua": ua, "tool": name or m})
            # start closes a connection before it opens another, but the
            # worker that served it may not have read the FIN yet: one whose
            # FIN is already queued here is closed as of now. Under the lock,
            # so no worker closes a socket while it is looked at (one that
            # left socks before has its close recorded before now).
            with lock:
                now = time.time()
                ended = [j for j, s in socks.items() if peer_closed(s)]
                if ua.startswith("cpp-httplib"):
                    socks[self.id] = self.connection
            append(held, {"id": self.id, "ua": ua, "open": now})
            for j in ended:
                append(held, {"id": j, "close": now})
        drop, retry = False, None
        if self.capture and name == "tc_get_screenshot" and MODERN:
            with lock:
                if first and pending and raw == pending[0]:
                    retry = pending[1]
                    pending = None
                elif not first and pending is None and dropped < 5 and os.path.exists(os.environ["APP_DROP"]):
                    dropped += 1
                    pending = (raw, self.id)
                    drop = True
        append(calls, {"tool": name or m, "args": args, "t": time.time(), "ua": ua,
                       "pid": os.getpid(), "conn": self.id, "first": first,
                       "capture": self.capture, "drop": drop, "retry": retry,
                       "request": raw.decode() if self.capture else ""})
        if drop:
            self.close_connection = True
            return
        if m == "tools/list":
            res = {"tools": [{"name": n, "inputSchema": {"type": "object", "properties": {}}} for n in TOOLS]}
        elif name == "tc_get_health":
            res = {"content": [{"type": "text", "text": json.dumps(
                {"pid": os.getpid(), "fps": 60, "width": 1280, "height": 720, "toolLevel": "Control", "version": VERSION})}]}
        elif name == "tc_get_screenshot":
            try:
                time.sleep(float(open(os.environ["APP_DELAY"]).read()) / 1000)
            except Exception:
                time.sleep(0.04)
            w = min(int(args.get("width", 1280)), 1280)
            jpg = b"\xff\xd8" + ("shot %f w%d " % (time.time(), w)).encode() + os.urandom(w * 30) + b"\xff\xd9"
            res = {"content": [{"type": "image", "mimeType": "image/jpeg", "data": base64.b64encode(jpg).decode()},
                               {"type": "text", "text": json.dumps({"width": w, "height": w * 9 // 16, "dpiScale": 1})}]}
        else:
            res = {"content": [{"type": "text", "text": json.dumps({"done": name})}]}
        body = json.dumps({"jsonrpc": "2.0", "id": req.get("id"), "result": res}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        if MODERN and self.requests >= 100:
            self.send_header("Connection", "close")
            self.close_connection = True
        # Like cpp-httplib (no TCP_NODELAY before v0.9.2): a body under 16 KB leaves with
        # the headers in one send, a larger one in a send of its own.
        if len(body) < 16384:
            self._headers_buffer.append(b"\r\n")
            self.wfile.write(b"".join(self._headers_buffer) + body)
            self._headers_buffer = []
        else:
            self.end_headers()
            self.wfile.write(body)
class Pool(http.server.HTTPServer):
    request_queue_size = 64
    def __init__(self, *a):
        super().__init__(*a)
        self.q = queue.Queue()
        for _ in range(WORKERS):
            threading.Thread(target=self.work, daemon=True).start()
    def process_request(self, req, addr):   # accept thread: queue it for a worker
        self.q.put((req, addr))
    def work(self):
        while True:
            req, addr = self.q.get()
            try:
                self.finish_request(req, addr)
            except Exception:
                pass
            self.shutdown_request(req)
append(held, {"launch": os.getpid(), "t": time.time()})
Pool(("127.0.0.1", port), H).serve_forever()
EOF
chmod +x "$T/app/smokeapp"
export APP_PIDFILE=$T/app.pid APP_CALLS=$T/calls.jsonl APP_CONNS=$T/conns.jsonl APP_DELAY=$T/appdelay
export APP_HELD=$T/held.jsonl APP_VERSION_FILE=$T/appversion APP_DROP=$T/drop-captures
echo v0.9.1 > "$APP_VERSION_FILE"

# The stream reader (GET /api/live/smoke/stream): reads records for <secs>,
# writing each one's arrival time to <file>; prints {status, n}.
cat > "$T/stream.py" <<'PY'
import http.client, json, struct, sys, time
port, query, secs, out = int(sys.argv[1]), sys.argv[2], float(sys.argv[3]), sys.argv[4]
c = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
c.request("GET", "/api/live/smoke/stream?" + query)
r = c.getresponse()
n, t0 = 0, time.time()
with open(out + ".opened", "w") as stamp:
    stamp.write("%.9f\n" % t0)
with open(out, "w") as f:
    try:
        while r.status == 200 and time.time() - t0 < secs:
            k = struct.unpack(">I", r.read(4))[0]
            h = json.loads(r.read(k))
            r.read(h["frame"] + (h["crop"]["bytes"] if "crop" in h else 0))
            n += 1
            f.write("%f\n" % time.time())
            f.flush()
    except Exception:
        pass
print(json.dumps({"status": r.status, "n": n}))
PY

# The other client: health from the app every 0.5 s on a connection of its
# own (closed after each call), for <secs>; with [min calls], on past <secs>
# until it has made them (a loaded host may fit fewer in <secs>), up to
# 3 x <secs>. Prints {n, fails, max_ms}.
cat > "$T/probe.py" <<'PY'
import http.client, json, sys, time
port, secs = int(sys.argv[1]), float(sys.argv[2])
need = int(sys.argv[3]) if len(sys.argv) > 3 else 0
body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                   "params": {"name": "tc_get_health", "arguments": {}}})
n, fails, worst, start = 0, 0, 0.0, time.time()
while time.time() < start + secs or (n < need and time.time() < start + 3 * secs):
    t0 = time.time()
    try:
        c = http.client.HTTPConnection("127.0.0.1", port, timeout=6)
        c.request("POST", "/mcp", body=body, headers={"Content-Type": "application/json",
                  "Connection": "close", "User-Agent": "probe"})
        ok = c.getresponse().status == 200
        c.close()
    except Exception:
        ok = False
    worst = max(worst, time.time() - t0)
    n += 1
    fails += 0 if ok else 1
    time.sleep(max(0.0, 0.5 - (time.time() - t0)))
print(json.dumps({"n": n, "fails": fails, "max_ms": round(worst * 1000)}))
PY

# start's connections as the app saw them between <from> and <to> (epoch s),
# from $APP_HELD: the most open at once, then the share of the window at each
# count ("max 1:0.00 2:0.75 3:0.25"). Exact, where ss samples miss short ones:
# a live capture's connection lasts ~40 ms, and on a host with many processes
# ss -p takes longer than that to read /proc before it lists the sockets, so
# it finds the capture's socket without a pid (or gone) and only start's
# kept connection is counted. A connection counts from its first request
# to its close at the app (not while it waits for a worker), so this never
# counts more than start held. Its close is the earlier of: its worker saw
# it end, or a new connection of start's found its FIN already queued (on
# a busy host the worker can notice a few ms after start's next connection
# began).
cat > "$T/held.py" <<'PY'
import json, sys
path, a, b = sys.argv[1], float(sys.argv[2]), float(sys.argv[3])
opened, closed = {}, {}
for line in open(path):
    r = json.loads(line)
    if "launch" in r:
        for i in opened:
            closed[i] = min(r["t"], closed.get(i, r["t"]))
    elif "open" in r:
        if r["ua"].startswith("cpp-httplib"):
            opened[r["id"]] = r["open"]
    else:   # an id may have two closes (FIN seen, worker done): the earlier
        closed[r["id"]] = min(r["close"], closed.get(r["id"], r["close"]))
ev = [(t, 1) for t in opened.values()]   # a close sorts before an open at the same time
ev += [(closed[i], -1) for i in opened if i in closed]
ev.sort()
n, at, last = 0, {}, a   # open now; seconds at each count; time counted up to
for t, d in ev:
    if t >= b:
        break
    if t > a:
        at[n] = at.get(n, 0) + t - last
        last = t
    n += d
at[n] = at.get(n, 0) + b - last
at = {k: v for k, v in at.items() if v > 0}
print(max(at), " ".join("%d:%.2f" % (k, v / (b - a)) for k, v in sorted(at.items())))
PY

# Every 200 ms (plus the time a sample takes) for <secs> seconds: start's
# ESTABLISHED connections to the app (its own sockets, by pid) and TIME_WAIT
# sockets on the app's port. One line per sample: "<established> <time_wait>".
# The pid only shows for a socket older than ss's read of /proc, so short
# connections may be missed (held.py has the app's exact count). It needs
# one sample per second of <secs>: on a loaded host a sample can take well
# over 200 ms, so it goes on past <secs> until it has them, up to 3 x <secs>
# (so a stuck socket tool cannot stretch the sections after it much), and
# fails only when that cap passes first.
sample_conns() {  # $1 = secs, $2 = out file
    local soft=$((SECONDS + $1)) cap=$((SECONDS + 3 * $1)) need=$1 n=0 failed=0
    while [ "$SECONDS" -lt "$soft" ] || { [ "$n" -lt "$need" ] && [ "$SECONDS" -lt "$cap" ]; }; do
        local est tw
        est=$(ab_tcp_count "$START_PID" "$MCP_PORT" established) || { est=9999; failed=1; }
        tw=unavailable
        if [ "$(ab_os)" = linux ]; then
            tw=$(ab_tcp_count "$START_PID" "$MCP_PORT" time-wait) || return 1
        fi
        echo "$est $tw"
        n=$((n + 1))
        sleep 0.2
    done > "$2"
    if [ "$n" -lt "$need" ]; then
        echo "  socket samples: only $n of $need by the cap of $((3 * $1)) s"
        return 1
    fi
    echo "  socket samples: $n (needed $need, nominal $1 s, took $((SECONDS - soft + $1)) s)"
    return "$failed"
}
start_conns() { ab_tcp_count "$START_PID" "$MCP_PORT" established || echo 9999; }
# start's new connections: $1 = "shots" (live captures) or "other".
start_new_conns() {
    jq -s --arg k "$1" '[.[] | select((.ua | startswith("cpp-httplib")) and
        ((.tool == "tc_get_screenshot") == ($k == "shots")))] | length' "$T/conns.jsonl" 2>/dev/null || echo 0
}

input() {  # $1 = JSON body for /api/input/smoke; prints the HTTP status
    curl -s -o /dev/null -w '%{http_code}' --max-time 10 -X POST -H 'Content-Type: application/json' -d "$1" "$URL/api/input/smoke"
}
# Clicks in $1 (lines "<x> <status>") that have not reached the app.
clicks_missing() {
    comm -23 <(awk '{print $1}' "$1" | sort -u) \
        <(jq -r 'select(.tool == "tc_mouse_click") | .args.x' "$T/calls.jsonl" 2>/dev/null | sort -u) | ab_count
}
cmd() {  # $1 = JSON body for /api/command/smoke; prints the reply
    curl -s --max-time 30 -X POST -H 'Content-Type: application/json' -d "$1" "$URL/api/command/smoke"
}
field() { curl -s --max-time 2 "$URL/api/apps" | jq -r ".[] | select(.id == \"smoke\") | $1"; }

# ---------------------------------------------------------------------------
log "temp dir $T, serve port $PORT, app MCP port $MCP_PORT, binary $BIN"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] || { echo "token minting failed" >&2; exit 1; }
"$SBIN" serve --open --data "$DATA" --port "$PORT" --bind 127.0.0.1 >> "$T/serve.log" 2>&1 &
SERVE_PID=$!; ab_track_pid "$SERVE_PID"
READY=
DEADLINE=$((SECONDS + 30))
while [ "$SECONDS" -lt "$DEADLINE" ]; do
    kill -0 "$SERVE_PID" 2>/dev/null || break
    curl -s --max-time 2 -o /dev/null "$URL/" && { READY=1; break; }
    sleep 0.2
done
[ -n "$READY" ] || { result FAIL "serve did not come up within 30 s; see $T/serve.log"; exit 1; }
# The default watchdog (10 s: a health poll every 3 s). A health poll waits
# 1 s for a slot instead of 5 (a test hook), so section i's slow captures
# make it skip.
ANCHORBOLT_TEST_HEALTH_SLOT_WAIT_MS=1000 "$BIN" start -p "$T/app/smokeapp" --port "$MCP_PORT" --log-dir "$VLOG" --thumb-interval 0 \
    --server "$URL" --token "$TOKEN" >> "$T/start.log" 2>&1 &
START_PID=$!; ab_track_pid "$START_PID"
UP=
DEADLINE=$((SECONDS + 60))
while [ "$SECONDS" -lt "$DEADLINE" ]; do
    kill -0 "$SERVE_PID" 2>/dev/null && kill -0 "$START_PID" 2>/dev/null || break
    a=$(app_pid)
    [ -n "$a" ] && [ "$(field .live)" = true ] && [ "$(field '.health.app.pid // .health.venue.pid // empty')" = "$a" ] && { UP=1; break; }
    sleep 0.2
done
[ -n "$UP" ] || { echo "venue never reachable; see $T/start.log" >&2; exit 1; }

jq_ok() { jq -e "$@" > /dev/null; }

log "live at 30 fps with input flowing, 20 s"
# The live client outlives every section that needs live (it is stopped
# after section i); 600 s is far beyond them.
python3 -I "$T/stream.py" "$PORT" "w=1280&v=c1&idle=0" 600 "$T/frames.txt" > "$T/stream.json" &
STREAM=$!; ab_track_pid "$STREAM"; BG_PIDS+=("$STREAM")
# The ladder starts at 10 fps and steps up every 10 s or so with room.
ab_wait_until 90 grep -q 'quality [0-9]*, 30 fps): room' "$T/start.log" || {
    result FAIL "precondition: live ladder never reached 30 fps within 90 s"; exit 1;
}
# Input like a hand on the mouse: a move every 50 ms, a click every second.
( i=0; while :; do
    i=$((i + 1))
    input "{\"tool\":\"tc_mouse_move\",\"args\":{\"x\":$((i % 1000)),\"y\":10}}"
    # A click: its x (unique) and the server's HTTP status (202 = queued).
    CLICK="{\"tool\":\"tc_mouse_click\",\"args\":{\"x\":$i,\"y\":20,\"button\":0}}"
    [ $((i % 20)) = 0 ] && echo "$i $(input "$CLICK")" >> "$T/clicks.sent"
    sleep 0.05
  done ) >/dev/null 2>&1 &
INPUT=$!; ab_track_pid "$INPUT"; BG_PIDS+=("$INPUT")
input_arrived() { jq -e 'select(.tool == "tc_mouse_move")' "$T/calls.jsonl" >/dev/null 2>&1; }
ab_wait_until 30 input_arrived || { result FAIL "precondition: live input never reached the app within 30 s; see $T/start.log"; exit 1; }
python3 -I "$T/probe.py" "$MCP_PORT" 20 30 > "$T/probe.json" &
PROBE=$!; ab_track_pid "$PROBE"; BG_PIDS+=("$PROBE")
N0=$(start_new_conns other); S0=$(start_new_conns shots); T0=$(ab_date now seconds)
check "a. socket samples available (at least 20, over 20 s or up to 60 s)" sample_conns 20 "$T/samples.txt"
N1=$(start_new_conns other); S1=$(start_new_conns shots); T1=$(ab_date now seconds)
ab_wait_or_fail "$PROBE" 180; wait "$PROBE"
FPS=$(awk -v a="$T0" -v b="$T1" '$1 >= a && $1 <= b {n++} END {printf "%.1f", n / (b - a)}' "$T/frames.txt")

MAXEST=$(awk 'BEGIN{m=0} $1>m{m=$1} END{print m}' "$T/samples.txt")
read -r MAXAPP HELDAT <<<"$(python3 -I "$T/held.py" "$APP_HELD" "$T0" "$T1")"
HIST=$(awk '{c[$1]++} END{for (k in c) printf "%s:%d ", k, c[k]}' "$T/samples.txt")
TW0=$(head -1 "$T/samples.txt" | awk '{print $2}'); TW1=$(tail -1 "$T/samples.txt" | awk '{print $2}')
RATE=$(python3 -c "print('%.2f' % ((${N1:-0} - ${N0:-0}) / ($T1 - $T0)))")
SRATE=$(python3 -c "print('%.1f' % ((${S1:-0} - ${S0:-0}) / ($T1 - $T0)))")
NP=$(jq .n "$T/probe.json")   # the probe's connections, one per call
if [ "$(ab_os)" = linux ]; then
TWR=$(python3 -c "print('%.1f' % ((${TW1:-0} - ${TW0:-0} - ${NP:-0}) / ($T1 - $T0)))")
else
    TWR=unavailable
    result SKIP "b. TIME-WAIT growth figure: lsof cannot observe ownerless TIME-WAIT sockets on this platform"
fi
echo "  ESTABLISHED samples (count:samples): $HIST"
echo "  start's connections as the app saw them (count:share of the window): $HELDAT"
echo "  start's new connections in $(python3 -c "print('%.1f' % ($T1 - $T0))") s: $((N1 - N0)) for health and" \
     "input ($RATE/s), $((S1 - S0)) for live captures ($SRATE/s, one per call with v0.9.1);" \
     "TIME_WAIT on the app port $TW0 -> $TW1 (less the probe's $NP: $TWR/s)"
echo "  probe: $(cat "$T/probe.json"), stream: $FPS fps"
check "a. start held at most 3 connections to the app (max $MAXEST sampled, $MAXAPP at the app)" \
    eval '[ "$MAXEST" -le 3 ] && [ "${MAXAPP:-9}" -le 3 ]'
check "a. ...and used them (max ${MAXAPP:-0} at the app >= 2)" [ "${MAXAPP:-0}" -ge 2 ]
check "b. v0.9.1 captures each open a connection" \
    jq_ok -s --argjson a "$T0" --argjson b "$T1" \
    '[.[] | select(.capture and .tool == "tc_get_screenshot" and .t >= $a and .t < $b)] |
     length >= 100 and all(.first)' "$APP_CALLS"
check "b. health and input reuse their connections: new ones under 1 a second ($RATE/s)" \
    python3 -c "import sys; sys.exit(0 if $RATE < 1 else 1)"
check "c. the other client always answered within 1 s ($(jq -c . "$T/probe.json"))" \
    eval '[ "$(jq .fails "$T/probe.json")" = 0 ] && [ "$(jq .max_ms "$T/probe.json")" -lt 1000 ] && [ "$(jq .n "$T/probe.json")" -ge 30 ]'
check "d. live kept 30 fps ($FPS at the stream)" python3 -c "import sys; sys.exit(0 if $FPS >= 24 else 1)"
# The server answers a click once it is queued; start fetches it on its
# next poll, so the app sees it a little later (up to ~0.5 s here, more on
# a busy host). Take the clicks sent so far and wait for each of them, by
# its x, until 6 s have passed: by then the server has expired anything
# undelivered (kInputExpireSec) and start drops input older than 3 s
# (kInputStaleSec), so a click still missing is lost, not late. A click
# the server refused (not 202) is lost too. The check wants more than 10
# clicks; the input loop sends one per 20 inputs, each a curl, so on a
# loaded host 20 s may hold fewer: let it run until 11 are sent (up to 60 s
# more; the loop goes on until after section i).
clicks_sent_enough() { [ "$(ab_count 2>/dev/null < "$T/clicks.sent")" -gt 10 ]; }
ab_wait_until 60 clicks_sent_enough ||
    echo "  only $(ab_count 2>/dev/null < "$T/clicks.sent") clicks sent within 60 s more (11 needed)"
cp "$T/clicks.sent" "$T/clicks.e" 2>/dev/null || : > "$T/clicks.e"
SENT=$(ab_count < "$T/clicks.e")
REFUSED=$(awk '$2 != 202 && $2 != "000"' "$T/clicks.e" | ab_count)
NOT_SENT=$(awk '$2 == "000"' "$T/clicks.e" | ab_count)
E_UNTIL=$(( $(ab_date now ms) + 6000 ))
while MISSING=$(clicks_missing "$T/clicks.e"); [ "$MISSING" -gt 0 ] && [ "$(ab_date now ms)" -lt "$E_UNTIL" ]; do sleep 0.1; done
check "e. every click arrived ($((SENT - MISSING)) of $SENT sent, more than 10 needed; $REFUSED refused, $NOT_SENT not sent)" \
    eval '[ "$SENT" -gt 10 ] && [ "$MISSING" = 0 ] && [ "$REFUSED" = 0 ] && [ "$NOT_SENT" = 0 ]'

log "v0.9.2: kept live captures, then dropped connections, then v0.9.1 again"
# Keep the existing 30 fps viewer and input. Launch changes are recognized
# by pid and health version, not by a line from an earlier launch.
version_ready() {
    [ "$(app_pid)" != "$PREV_APP" ] &&
    [ "$(field '.health.app.version')" = "$WANT_VERSION" ] &&
    [ "$(field '.health.app.pid')" = "$(app_pid)" ]
}
PREV_APP=$(app_pid); WANT_VERSION=v0.9.2
echo "$WANT_VERSION" > "$APP_VERSION_FILE"
# Exit the fake app: start supervises the next launch, without the remote
# restart command's 60 s rate limit stretching this section.
kill -TERM "$PREV_APP"
ab_wait_until 15 version_ready || { result FAIL "k. v0.9.2 did not become healthy"; exit 1; }
check "k. reuse notice names v0.9.2" grep -q 'live captures reuse their connections (v0.9.2)' "$T/start.log"
KREADY=$(ab_date now seconds)
steady_new() {
    python3 -I - "$T/frames.txt" "$KREADY" <<'PY'
import sys, time
now = time.time()
frames = [float(s) for s in open(sys.argv[1]) if now - 3 <= float(s) <= now]
sys.exit(0 if now - float(sys.argv[2]) >= 3 and len(frames) >= 72 else 1)
PY
}
ab_wait_until 20 steady_new || { result FAIL "k. new app did not resume 30 fps"; exit 1; }
K0=$(ab_date now seconds)
python3 -I "$T/probe.py" "$MCP_PORT" 6 10 > "$T/probe-new.json" &
PROBE=$!; ab_track_pid "$PROBE"; BG_PIDS+=("$PROBE")
check "k. new-app socket samples available" sample_conns 6 "$T/samples-new.txt"
K1=$(ab_date now seconds)
ab_wait_or_fail "$PROBE" 60; wait "$PROBE"
read -r KMAX KHELD <<<"$(python3 -I "$T/held.py" "$APP_HELD" "$K0" "$K1")"
KSOCK=$(awk 'BEGIN{m=0} $1>m{m=$1} END{print m}' "$T/samples-new.txt")
check "k. at most 3 connections with reuse (sampled $KSOCK, app $KMAX; $KHELD)" \
    eval '[ "$KSOCK" -le 3 ] && [ "$KMAX" -le 3 ]'
check "k. separate client answered with reuse ($(cat "$T/probe-new.json"))" \
    jq_ok '.n >= 10 and .fails == 0 and .max_ms < 1000' "$T/probe-new.json"
check "k. captures reuse at 30 fps, and health keeps arriving" python3 -I - "$APP_CALLS" "$T/frames.txt" "$K0" "$K1" <<'PY'
import json, sys
path, frames, a, b = sys.argv[1], sys.argv[2], float(sys.argv[3]), float(sys.argv[4])
rows = [json.loads(s) for s in open(path)]
rows = [r for r in rows if a <= r["t"] < b and r["ua"].startswith("cpp-httplib")]
shots = [r for r in rows if r["tool"] == "tc_get_screenshot" and r["capture"]]
connections = sum(r["first"] for r in shots)
health = sum(r["tool"] == "tc_get_health" for r in rows)
f = [float(s) for s in open(frames) if a <= float(s) < b]
fps = len(f) / (b - a)
gap = max(y - x for x, y in zip([a] + f, f + [b]))
print("  v0.9.2: %d capture calls, %d new capture connections, %d health calls, %.1f fps, %.2f s max gap" %
      (len(shots), connections, health, fps, gap))
assert len(shots) >= 100 and connections * 20 <= len(shots)
# A poll every 3 s and a little: one at least in the ~6 s here.
assert health >= 1 and fps >= 24 and gap < 1
PY
KFAIL=$(grep -c 'screenshot failures' "$T/start.log")
KD0=$(ab_date now seconds)
: > "$APP_DROP"
sleep 5
rm -f "$APP_DROP"
KD1=$(ab_date now seconds)
check "k. each dropped call resent once on a new connection; frames continue" \
    python3 -I - "$APP_CALLS" "$T/frames.txt" "$KD0" "$KD1" <<'PY'
import json, sys
path, frames, a, b = sys.argv[1], sys.argv[2], float(sys.argv[3]), float(sys.argv[4])
rows = [json.loads(s) for s in open(path)]
rows = [r for r in rows if a <= r["t"] < b]
drops = [r for r in rows if r["drop"]]
retries = [r for r in rows if r["retry"] is not None]
f = [float(s) for s in open(frames) if a <= float(s) < b]
gap = max(y - x for x, y in zip([a] + f, f + [b]))
late = sorted(r["t"] - d["t"] for d in drops for r in retries if r["retry"] == d["conn"])
print("  dropped %d, resent %d after %s ms; %d frames, %.2f s max gap" %
      (len(drops), len(retries), " ".join("%.1f" % (x * 1000) for x in late), len(f), gap))
assert len(drops) == len(retries) == 5
# At once: the next capture, a frame interval (33 ms) later, sends the same body.
assert late[2] < 0.020
for d in drops:
    matches = [r for r in retries if r["retry"] == d["conn"]]
    assert len(matches) == 1
    r = matches[0]
    assert r["first"] and r["conn"] != d["conn"] and r["request"] == d["request"]
    assert 0 <= r["t"] - d["t"] < 1
assert len(f) >= 100 and gap < 1
PY
check "k. no screenshot failures after injected disconnects" \
    [ "$(grep -c 'screenshot failures' "$T/start.log")" = "$KFAIL" ]
PREV_APP=$(app_pid); WANT_VERSION=v0.9.1
KNOTICE=$(grep -c 'live captures open one connection per call (v0.9.1)' "$T/start.log")
echo "$WANT_VERSION" > "$APP_VERSION_FILE"
kill -TERM "$PREV_APP"
ab_wait_until 15 version_ready || { result FAIL "k. v0.9.1 did not become healthy again"; exit 1; }
KO0=$(ab_date now seconds)
sleep 5
KO1=$(ab_date now seconds)
check "k. downgrade notice once" \
    [ "$(grep -c 'live captures open one connection per call (v0.9.1)' "$T/start.log")" -eq "$((KNOTICE + 1))" ]
check "k. v0.9.1 opens one connection per capture again" python3 -I - "$APP_CALLS" "$KO0" "$KO1" <<'PY'
import json, sys
path, a, b = sys.argv[1], float(sys.argv[2]), float(sys.argv[3])
shots = [json.loads(s) for s in open(path)]
shots = [r for r in shots if a <= r["t"] < b and r["capture"] and r["tool"] == "tc_get_screenshot"]
connections = sum(r["first"] for r in shots)
print("  v0.9.1 again: %d capture calls, %d new capture connections" % (len(shots), connections))
assert len(shots) >= 20 and connections == len(shots)
PY

log "a slow capture (90 ms: live would want 3 at once), 10 s"
echo 90 > "$T/appdelay"
sleep 2
python3 -I "$T/probe.py" "$MCP_PORT" 10 > "$T/probe2.json" &
PROBE=$!; ab_track_pid "$PROBE"; BG_PIDS+=("$PROBE")
T2=$(ab_date now seconds)
check "h. socket samples available (at least 10, over 10 s or up to 30 s)" sample_conns 10 "$T/samples2.txt"
T3=$(ab_date now seconds)
ab_wait_or_fail "$PROBE" 180; wait "$PROBE"
FPS2=$(awk -v a="$T2" -v b="$T3" '$1 >= a && $1 <= b {n++} END {printf "%.1f", n / (b - a)}' "$T/frames.txt")
MAX2=$(awk 'BEGIN{m=0} $1>m{m=$1} END{print m}' "$T/samples2.txt")
read -r MAXAPP2 HELDAT2 <<<"$(python3 -I "$T/held.py" "$APP_HELD" "$T2" "$T3")"
echo "  ESTABLISHED samples: $(awk '{c[$1]++} END{for (k in c) printf "%s:%d ", k, c[k]}' "$T/samples2.txt")," \
     "at the app: $HELDAT2," \
     "probe: $(cat "$T/probe2.json"), stream: $FPS2 fps (not judged: 2 calls at once give ~20)"
check "h. still at most 3 connections (max $MAX2 sampled, $MAXAPP2 at the app) and the other client answered within 1 s" \
    eval '[ "$MAX2" -le 3 ] && [ "${MAXAPP2:-9}" -le 3 ] && [ "$(jq .fails "$T/probe2.json")" = 0 ] && [ "$(jq .max_ms "$T/probe2.json")" -lt 1000 ]'

log "captures of 6.5 s (longer than the health poll's wait for a slot), 30 s"
# Section i needs live captures in flight: without the live client there is
# nothing for the health poll to wait behind, and no skip to count.
kill -0 "$STREAM" 2>/dev/null || { result FAIL "precondition: live client ended before section i"; exit 1; }
I_FRAMES=$(ab_count < "$T/frames.txt")
APP0=$(app_pid)
MISS0=$(grep -c 'health poll miss' "$T/start.log")
SKIP0=$(grep -c 'health poll skipped' "$T/start.log")
echo 6500 > "$T/appdelay"
python3 -I "$T/probe.py" "$MCP_PORT" 30 > "$T/probe3.json" &
PROBE=$!; ab_track_pid "$PROBE"; BG_PIDS+=("$PROBE")
NOTRESP=0
I_END=$((SECONDS + 30))
while [ "$SECONDS" -lt "$I_END" ]; do
    [ "$(field '.health.venue.responding')" = false ] && NOTRESP=$((NOTRESP + 1))
    sleep 1
done
ab_wait_or_fail "$PROBE" 180; wait "$PROBE"
if ! kill -0 "$STREAM" 2>/dev/null || [ "$(ab_count < "$T/frames.txt")" -le "$I_FRAMES" ]; then
    result FAIL "live ended during section i"; exit 1
fi
echo 40 > "$T/appdelay"
MISS=$(( $(grep -c 'health poll miss' "$T/start.log") - MISS0 ))
SKIP=$(( $(grep -c 'health poll skipped' "$T/start.log") - SKIP0 ))
echo "  'health poll skipped' notices: $SKIP, misses: $MISS," \
     "responding:false seen $NOTRESP times, probe: $(cat "$T/probe3.json")"
check "i. slow captures: health polls skipped (a notice), no miss, never responding:false, app not restarted" \
    eval '[ "$SKIP" -ge 1 ] && [ "$MISS" = 0 ] && [ "$NOTRESP" = 0 ] && [ "$(app_pid)" = "$APP0" ]'
check "i. ...and the other client answered within 1 s" \
    eval '[ "$(jq .fails "$T/probe3.json")" = 0 ] && [ "$(jq .max_ms "$T/probe3.json")" -lt 1000 ]'
kill "$INPUT" 2>/dev/null; ab_wait_or_fail "$INPUT" 180; wait "$INPUT" 2>/dev/null
kill "$STREAM" 2>/dev/null; ab_wait_or_fail "$STREAM" 180; wait "$STREAM" 2>/dev/null

log "live stops"
LEFT=99
ab_wait_until 30 grep -q 'live stream stopped' "$T/start.log" || {
    result FAIL "precondition: live stream did not stop within 30 s; see $T/start.log"; exit 1;
}
connections_idle() { LEFT=$(start_conns); [ "$LEFT" -le 1 ]; }
ab_wait_until 30 connections_idle || { result FAIL "precondition: live connections did not drain within 30 s; see $T/start.log"; exit 1; }
check "f. after live stopped start keeps at most a health poll's connection (left: $LEFT)" [ "$LEFT" -le 1 ]

log "live again"
STOPS0=$(grep -c 'live stream stopped' "$T/start.log")
python3 -I "$T/stream.py" "$PORT" "w=1280&v=c2&idle=0" 8 "$T/frames2.txt" > /dev/null
[ -s "$T/frames2.txt.opened" ] || { result FAIL "precondition: second stream never connected"; exit 1; }
R0=$(cat "$T/frames2.txt.opened")
GAPS=$(awk -v r="$R0" 'NR == 1 {first = $1 - r} NR > 1 && $1 - p > m {m = $1 - p} {p = $1}
    END {printf "%.2f %.2f %d", first, m, NR}' "$T/frames2.txt")
read -r FIRST GAP NF <<<"$GAPS"
echo "  first frame after ${FIRST}s, longest gap ${GAP}s, $NF frames in 8 s"
check "j. live restarts at once: first frame within 3 s, no gap over 1 s" \
    python3 -c "import sys; sys.exit(0 if $NF > 10 and $FIRST < 3 and $GAP < 1 else 1)"

log "tool calls without live"
# j's live run goes on until the server lets its viewer go (about 5 s after
# the stream reader left), each capture on a connection of its own: with a
# health poll that is 2. Wait for it to stop, so only a held connection or a
# health poll can be counted here.
live_stopped_again() { [ "$(grep -c 'live stream stopped' "$T/start.log")" -gt "$STOPS0" ]; }
ab_wait_until 30 live_stopped_again || { result FAIL "precondition: live stream did not stop again within 30 s; see $T/start.log"; exit 1; }
ab_wait_until 30 connections_idle || { result FAIL "precondition: live connections did not drain before tool calls; see $T/start.log"; exit 1; }
# A health poll's connection lasts a few ms: it may show in one sample of a
# gap, never in all 5. A connection start holds shows in every one (HELD).
OK=0; IDLE_MAX=0; HELD=0
for i in 1 2 3; do
    r=$(cmd '{"action":"call","tool":"tc_count"}')
    [ "$(jq -r .ok <<<"$r")" = true ] && OK=$((OK + 1))
    sleep 0.5
    low=99
    for _ in 1 2 3 4 5; do
        c=$(start_conns); [ "$c" -gt "$IDLE_MAX" ] && IDLE_MAX=$c; [ "$c" -lt "$low" ] && low=$c
        sleep 0.1
    done
    [ "$low" -gt "$HELD" ] && HELD=$low
done
check "g. tool calls answered ($OK of 3); between them at most a health poll's connection (max $IDLE_MAX), none held (held $HELD)" \
    eval '[ $OK = 3 ] && [ $IDLE_MAX -le 1 ] && [ $HELD = 0 ]'

kill -TERM "$START_PID" 2>/dev/null; ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
kill -TERM "$SERVE_PID" 2>/dev/null; ab_wait_or_fail "$SERVE_PID" 20; wait "$SERVE_PID" 2>/dev/null; SERVE_PID=

echo
echo "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
[ $FAILS = 0 ]
