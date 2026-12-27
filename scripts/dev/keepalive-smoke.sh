#!/usr/bin/env bash
# Keep-alive capacity smoke test (Linux/macOS): one `anchorbolt-server serve`, 60 emulated
# venues that keep their HTTP connections like `start` built with TrussC main
# (tcxCurl): per venue a records/log client (heartbeat every 3 s, a log line
# every 10 s), a thumbnail client (every 30 s) and a control client (poll
# every 3 s, 0.5 s while live or after a command). Checks:
#   a. serve keeps up: no errors or timeouts, heartbeat / control / log p99
#      under 500 ms; median open connections need no more than the base pool,
#      threads stay within the maximum, and extra workers end after the load.
#      A heartbeat or log is answered once its rows are flushed, so the data
#      directory is in memory (Linux, /dev/shm): the limit is for serve, not
#      for the disk. On a disk the heartbeat and log limits are skipped.
#   b. idle venue traffic is told to close: records, logs, thumbnails and
#      idle control polls answer Connection: close; so does the dashboard's
#      3 s refresh (/api/apps)
#   c. live view (a browser polls /api/live): the venue's frames reuse one
#      connection, and so do its fast control polls and the browser's polls
#   d. after a command: the venue's fast control polls reuse their connection
#   e. once live and the command are over, control polls close again
#
#   scripts/dev/keepalive-smoke.sh <path to anchorbolt binary>
#
# Everything else lives in a temp dir (honors TMPDIR); serve binds 127.0.0.1 on a
# free port. Needs python3, curl. Runs 75 s of load, then up to 20 s to settle.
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
source "$(cd "$(dirname "$0")" && pwd)/lib/proto.sh"

SBIN=${ANCHORBOLT_SERVER:-$(ab_bin "$(cd "$(dirname "$0")/../.." && pwd)/server" anchorbolt-server)}
if [ ! -x "$SBIN" ]; then
    echo "no $SBIN: build server/ first, or set ANCHORBOLT_SERVER" >&2
    exit 2
fi
for t in python3 curl; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done

source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-keepalive.XXXXXX") || exit 2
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
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME"
DATA=$T/data
MEMORY=   # the data directory's parent when it is in memory
if [ "$(uname -s)" = Linux ] && [ "$(stat -f -c %T /dev/shm 2>/dev/null)" = tmpfs ] &&
    [ "$(df -Pk /dev/shm | awk 'NR == 2 {print $4}')" -ge 204800 ]; then
    MEMORY=$(mktemp -d /dev/shm/ab-keepalive.XXXXXX) || exit 2
    DATA=$MEMORY/data
fi
URL=http://127.0.0.1:$PORT
SLOTS=60
BASE_WORKERS=8
OTHER_THREADS=6
# Maximum: 4 * 8 + 32 = 64 workers, plus 6 other threads = 70.
MAX_WORKERS=$((4 * BASE_WORKERS + 32))
MAX_THREADS=$((MAX_WORKERS + OTHER_THREADS))
# After load: 8 + 6 + 2 = 16; spare threads allow a reply or a platform thread.
SPARE_THREADS=2
IDLE_THREADS=$((BASE_WORKERS + OTHER_THREADS + SPARE_THREADS))

SERVE_PID=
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

cleanup() {
    ab_cleanup_children || return 1
    if [ -n "$MEMORY" ]; then
        if [ "${KEEP:-0}" = 1 ] && [ -d "$DATA" ]; then cp -R "$DATA" "$T/data"; fi
        rm -rf "${MEMORY:?}"
    fi
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}

trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

: > "$T/slots.txt"
for i in $(seq 0 $((SLOTS - 1))); do
    id=$(printf 'slot%03d' "$i")
    tok=$("$SBIN" token agent new "$id" --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
    [ -n "$tok" ] || { echo "could not mint a token for $id" >&2; exit 1; }
    echo "$id $tok" >> "$T/slots.txt"
done

"$SBIN" serve --open --data "$DATA" --port "$PORT" --bind 127.0.0.1 >> "$T/serve.log" 2>&1 &
SERVE_PID=$!; ab_track_pid "$SERVE_PID"
ready=0
deadline=$((SECONDS + 30))
while [ "$SECONDS" -lt "$deadline" ]; do
    kill -0 "$SERVE_PID" 2>/dev/null || break
    curl -s --max-time 2 -o /dev/null "$URL/" && { ready=1; break; }
    sleep 0.2
done
[ "$ready" = 1 ] || { echo "serve did not come up; see $T/serve.log" >&2; exit 1; }

# The venues, the browser and the command. Timeline (seconds): 0-10 warmup,
# 10-50 measured; live view on slot000 from 20 to 30, a command to slot001
# at 20; 50-75 nothing special; at 75 the last control replies of slot000
# and slot001 are looked at.
cat > "$T/gen.py" <<'EOF'
import asyncio, json, os, random, struct, subprocess, sys, time, threading, urllib.request
port, serve_pid = int(sys.argv[1]), int(sys.argv[2])
slots = [l.split() for l in open(sys.argv[3]) if l.strip()]
ver = sys.argv[4]   # every venue request carries the checkout protocol range and this version
PROTO = json.loads("{" + os.environ["AB_PROTO_JSON"] + "}")
H = "127.0.0.1"
T0 = time.monotonic()
JPEG = b"\xff\xd8" + os.urandom(20000) + b"\xff\xd9"
stats = {}        # kind -> {"lat": [], "err": 0, "new": 0, "reused": 0, "close": 0, "n": 0}
last_close = {}   # control lane id -> whether its last reply said close
threads_max = [0]
clients = []
open_connections = []
refused = {}      # status -> replies >= 400, in any phase (but the browser's 404s before the first frame)

FT = "application/vnd.anchorbolt.frames"
def frame(items):   # [(header dict, body bytes)] -> a framed body (docs/PROTOCOL.md)
    out = b""
    for h, b in items:
        hb = json.dumps(h, separators=(",", ":")).encode()
        out += struct.pack(">I", len(hb)) + hb + struct.pack(">I", len(b)) + b
    return out

def el(): return time.monotonic() - T0
def measuring(): return 10 <= el() < 50
def st(k): return stats.setdefault(k, {"lat": [], "err": 0, "new": 0, "reused": 0, "close": 0, "n": 0})

class Client:
    """One kept-alive connection, like a tcxCurl HttpClient."""
    def __init__(self):
        self.r = self.w = None
        clients.append(self)
    def drop(self):
        if self.w: self.w.close()
        self.r = self.w = None
    async def req(self, kind, method, path, body=b"", hdr=None, count=True):
        t = time.perf_counter()
        for attempt in (0, 1):
            reused = self.w is not None and not self.r.at_eof() and not self.w.is_closing()
            if self.w is not None and not reused: self.drop()
            try:
                if self.w is None:
                    self.r, self.w = await asyncio.wait_for(asyncio.open_connection(H, port), 10)
                h = {"Host": "%s:%d" % (H, port)}
                h.update(hdr or {})
                if method == "POST": h["Content-Length"] = str(len(body))
                self.w.write(("%s %s HTTP/1.1\r\n" % (method, path) + "".join(
                    "%s: %s\r\n" % kv for kv in h.items()) + "\r\n").encode() + body)
                await self.w.drain()
                head = await asyncio.wait_for(self.r.readuntil(b"\r\n\r\n"), 10)
                lines = head.decode("latin-1").split("\r\n")
                status = int(lines[0].split()[1])
                bad = status >= 400 and (kind, status) != ("browser-wait", 404)
                if bad: refused[status] = refused.get(status, 0) + 1
                rh = {}
                for l in lines[1:]:
                    if ":" in l:
                        k, v = l.split(":", 1); rh[k.strip().lower()] = v.strip()
                n = int(rh.get("content-length", "0"))
                rb = await asyncio.wait_for(self.r.readexactly(n), 10) if n else b""
                close = rh.get("connection", "").lower() == "close"
                if count:
                    s = st(kind)
                    s["n"] += 1
                    if bad: s["err"] += 1
                    s["reused" if reused else "new"] += 1
                    s["close"] += close
                    s["lat"].append(time.perf_counter() - t)
                if close: self.drop()
                return status, rb, close
            except (asyncio.IncompleteReadError, ConnectionError):
                self.drop()
                if not reused or attempt:
                    if count: st(kind)["err"] += 1
                    return None, b"", True
            except Exception:
                self.drop()
                if count: st(kind)["err"] += 1
                return None, b"", True
        return None, b"", True

async def records(sid, tok):
    jh = {"Authorization": "Bearer " + tok, "Content-Type": "application/json"}
    fh = {"Authorization": "Bearer " + tok, "Content-Type": FT}
    rec, img = Client(), Client()
    spool, seq, logend, prev = os.urandom(8).hex(), 0, 0, None
    lf = "app-%s.log" % time.strftime("%Y-%m-%d")
    await asyncio.sleep(random.uniform(0, 3))
    nthumb, nlog = el() + random.uniform(0, 30), el() + random.uniform(0, 10)
    while True:
        c = time.monotonic()
        seq += 1
        now = int(time.time() * 1000)
        bh = {**PROTO, "version": ver, "spool": spool, "from": 1, "sentAt": now}
        body = frame([(bh, b""), ({"seq": seq, "at": now, "kind": "heartbeat", "responding": True,
                                   "screenshots": True},
                                  json.dumps({"app": {"status": "ok", "fps": 60, "pid": 1}}).encode())])
        await rec.req("heartbeat" if measuring() else "", "POST", "/api/v/%s/records" % sid, body, fh, measuring())
        if el() >= nthumb:
            nthumb = el() + 30
            seq += 1
            now = int(time.time() * 1000)
            body = frame([(dict(bh, sentAt=now), b""), ({"seq": seq, "at": now, "kind": "thumb"}, JPEG)])
            await img.req("thumb", "POST", "/api/v/%s/records" % sid, body, fh, measuring())
        if el() >= nlog:
            nlog = el() + 10
            line = "[%s] [NOTICE] [scene] tick" % time.strftime("%H:%M:%S")
            end = logend + len(line) + 1
            b = {"src": "app", "file": lf, "end": end, "lines": [line], **PROTO,
                 "version": ver, "prev": prev}
            s, _, _ = await rec.req("log", "POST", "/api/v/%s/log" % sid, json.dumps(b).encode(), jh, measuring())
            if s == 200: logend, prev = end, {"file": lf, "end": end}
        await asyncio.sleep(max(0.0, 3.0 - (time.monotonic() - c)))

async def control(sid, tok, kind):
    hd = {"Authorization": "Bearer " + tok, "Content-Type": "application/json"}
    ctl, frames = Client(), Client()
    run = os.urandom(8).hex()
    acks, results, fast_until, live = [], [], 0.0, None
    frame_task = [None]
    async def stream():
        no = 0
        while live:
            t = time.monotonic()
            no += 1
            fh = {"Authorization": "Bearer " + tok, "Content-Type": FT}
            body = frame([({**PROTO, "version": ver, "run": run, "uptime": 1000, "ack": []}, b""),
                          ({"frame": no, "at": int(time.time() * 1000), "step": 0}, JPEG)])
            await frames.req("liveframe", "POST", "/api/v/%s/live" % sid, body, fh)
            await asyncio.sleep(max(0.0, 0.1 - (time.monotonic() - t)))
    await asyncio.sleep(random.uniform(0, 3))
    while True:
        t = time.monotonic()
        body = json.dumps({**PROTO, "version": ver, "run": run, "uptime": 1000, "ack": acks,
                           "results": results}).encode()
        k = kind if kind != "control" or measuring() else ""
        status, rb, close = await ctl.req(k, "POST", "/api/v/%s/control" % sid, body, hd, bool(k))
        last_close[sid] = close
        acks, results, wait = [], [], 3.0
        if status == 200:
            j = json.loads(rb)
            for c in j.get("cmds") or []:
                acks.append(c["id"])
                results.append({"id": c["id"], "ok": True, "result": {"tools": []}})
                fast_until = time.monotonic() + 30
            live = j.get("live")
            if live and (frame_task[0] is None or frame_task[0].done()):
                frame_task[0] = asyncio.create_task(stream())
            ms = int(j.get("pollMs") or 0)
            if time.monotonic() < fast_until or live: wait = 0.5
            if ms > 0: wait = min(wait, max(0.5, ms / 1000))
        await asyncio.sleep(max(0.0, (0.0 if results else wait) - (time.monotonic() - t)))

async def browser(sid):
    # Polls before the venue's first frame get 404, and httplib closes the
    # connection after an error reply; those count apart ("browser-wait") so
    # check c only judges polls once frames flow.
    b = Client()
    waiting = True
    while el() < 30:
        t = time.monotonic()
        status, _, _ = await b.req("browser-wait" if waiting else "browser-live", "GET", "/api/live/" + sid)
        if status == 200: waiting = False
        await asyncio.sleep(max(0.0, 0.11 - (time.monotonic() - t)))

def command(sid):
    rq = urllib.request.Request("http://%s:%d/api/command/%s" % (H, port, sid), method="POST",
                                data=b'{"action":"list_tools"}', headers={"Content-Type": "application/json"})
    try: stats["command-reply"] = urllib.request.urlopen(rq, timeout=20).status
    except Exception as e: stats["command-reply"] = str(e)

async def sample_threads():
    while el() < 50:
        try:
            if sys.platform == "darwin":
                out = subprocess.check_output(["ps", "-M", "-p", str(serve_pid)], stderr=subprocess.DEVNULL)
                n = len(out.splitlines()) - 1
                if measuring(): threads_max[0] = max(threads_max[0], n)
            else:
                for l in open("/proc/%d/status" % serve_pid):
                    if l.startswith("Threads:"):
                        if measuring(): threads_max[0] = max(threads_max[0], int(l.split()[1]))
        except (OSError, subprocess.SubprocessError): pass
        await asyncio.sleep(1)

async def sample_connections():
    while el() < 50:
        if measuring():
            open_connections.append(sum(c.w is not None and not c.r.at_eof() and not c.w.is_closing()
                                        for c in clients))
        await asyncio.sleep(0.25)

async def main():
    tasks = []
    for i, (sid, tok) in enumerate(slots):
        tasks.append(asyncio.create_task(records(sid, tok)))
        kind = {0: "control-live", 1: "control-cmd"}.get(i, "control")
        tasks.append(asyncio.create_task(control(sid, tok, kind)))
    tasks.append(asyncio.create_task(sample_threads()))
    tasks.append(asyncio.create_task(sample_connections()))
    await asyncio.sleep(20 - el())
    tasks.append(asyncio.create_task(browser(slots[0][0])))
    threading.Thread(target=command, args=(slots[1][0],), daemon=True).start()
    # Count the fast-phase control polls only while they are fast.
    await asyncio.sleep(28 - el())
    for k in ("control-live", "control-cmd"): stats.pop(k, None)
    await asyncio.sleep(38 - el())
    snap = {k: dict(stats[k], lat=list(stats[k]["lat"])) for k in ("control-live", "control-cmd") if k in stats}
    await asyncio.sleep(75 - el())
    out = {"threads_max": threads_max[0], "open_connections": open_connections, "refused": refused,
           "last_close": {s: last_close.get(s) for s in (slots[0][0], slots[1][0])},
           "command_reply": stats.get("command-reply"), "kinds": {}}
    for k, s in stats.items():
        if not isinstance(s, dict): continue
        if k in snap: s = snap[k]
        lat = sorted(s["lat"])
        n = len(lat)
        out["kinds"][k] = {"n": s["n"], "err": s["err"], "new": s["new"], "reused": s["reused"],
                           "close": s["close"],
                           "p50_ms": round(lat[n // 2] * 1000, 1) if n else None,
                           "p99_ms": round(lat[min(n - 1, int(0.99 * n))] * 1000, 1) if n else None}
    print(json.dumps(out))
    for t in tasks: t.cancel()

asyncio.run(main())
EOF

log "running $SLOTS keep-alive venues for 75 s, then up to 20 s for extra workers to end"
python3 -I "$T/gen.py" "$PORT" "$SERVE_PID" "$T/slots.txt" "$("$SBIN" --version | awk '{print $2}')" > "$T/out.json" 2> "$T/gen.err"
# The generator has exited; poll the process only, without HTTP traffic.
serve_pool_idle() {
    # Stop polling if the count is unavailable; report SKIP below.
    SERVE_THREADS=$(ab_threads "$SERVE_PID") || { SERVE_THREADS=; return 0; }
    [ "$SERVE_THREADS" -le "$IDLE_THREADS" ]
}
settled=0
ab_wait_until 20 serve_pool_idle && settled=1
if [ -z "$SERVE_THREADS" ]; then
    result SKIP "a. extra workers end after the load: thread count unavailable from /proc or ps"
elif [ "$settled" = 1 ]; then
    result PASS "a. extra workers end after the load ($SERVE_THREADS threads <= $IDLE_THREADS)"
else
    result FAIL "a. extra workers end after the load ($SERVE_THREADS threads > $IDLE_THREADS after 20 s)"
fi
if ! [ -s "$T/out.json" ]; then
    cat "$T/gen.err" >&2
    result FAIL "load generator ran"
else
    python3 -I - "$T/out.json" "$BASE_WORKERS" "$MAX_THREADS" "$MEMORY" > "$T/report.txt" <<'EOF'
import json, statistics, sys
o = json.load(open(sys.argv[1]))
base_workers, max_threads = map(int, sys.argv[2:4])
in_memory = bool(sys.argv[4])
k = o["kinds"]
for name, v in sorted(k.items()):
    print("info %-13s n=%-5d err=%d new=%d reused=%d close=%d p50=%s p99=%s ms" % (
        name, v["n"], v["err"], v["new"], v["reused"], v["close"], v["p50_ms"], v["p99_ms"]))
connections = o["open_connections"]
median = statistics.median(connections) if connections else None
median_text = "%g" % median if median is not None else "unavailable"
print("info while measured: serve threads max=%d, open connections median=%s max=%s (%d samples)" % (
    o["threads_max"], median_text, max(connections) if connections else "unavailable", len(connections)))
def chk(ok, what): print(("PASS " if ok else "FAIL ") + what)
g = lambda n: k.get(n, {"n": 0, "err": 1, "new": 0, "reused": 0, "close": 0, "p99_ms": None})
for n in ("heartbeat", "control", "log"):
    v = g(n)
    if n != "control" and not in_memory:   # these wait for the disk
        chk(v["n"] > 0 and v["err"] == 0, "a. %s: no errors" % n)
        print("SKIP a. %s: p99 < 500 ms (%s ms; the data directory is on a disk)" % (n, v["p99_ms"]))
        continue
    chk(v["n"] > 0 and v["err"] == 0 and v["p99_ms"] is not None and v["p99_ms"] < 500,
        "a. %s: no errors, p99 %s ms < 500" % (n, v["p99_ms"]))
chk(g("thumb")["err"] == 0, "a. thumb: no errors")
chk(not o["refused"], "a. no request got an error status in the whole run (%s)" % (o["refused"] or "none"))
chk(len(connections) >= 100 and median is not None and median <= base_workers,
    "a. the venues' connections need no more than the base pool (median %s open at once <= %d workers; %d samples >= 100)" % (
        median_text, base_workers, len(connections)))
if o["threads_max"] <= 0 and sys.platform != "linux":
    print("SKIP a. serve threads stay within the maximum: thread count unavailable from ps")
else:
    chk(0 < o["threads_max"] <= max_threads,
        "a. serve threads stay within the maximum (%d <= %d)" % (o["threads_max"], max_threads))
for n in ("heartbeat", "log", "thumb", "control"):
    v = g(n)
    chk(v["n"] > 0 and v["close"] == v["n"], "b. idle %s replies say close (%d of %d)" % (n, v["close"], v["n"]))
bl = g("browser-live")
chk(bl["n"] >= 30 and bl["reused"] >= bl["n"] - 3,
    "c. the browser's live polls reuse their connection (%d polls, %d connections)" % (bl["n"], bl["new"]))
lf, cl = g("liveframe"), g("control-live")
# httplib ends a connection after 100 requests (keep-alive max count): a
# new one per 100 frames is expected.
chk(lf["n"] >= 30 and lf["err"] == 0 and lf["new"] <= 1 + lf["n"] // 100 and lf["reused"] >= lf["n"] - 3,
    "c. live frames reuse their connection (%d frames, %d connections)" % (lf["n"], lf["new"]))
chk(cl["n"] >= 10 and cl["close"] == 0 and cl["new"] <= 1,
    "c. control polls while live keep the connection (%d polls, %d close)" % (cl["n"], cl["close"]))
cc = g("control-cmd")
chk(o["command_reply"] == 200, "d. the command was answered (%s)" % o["command_reply"])
chk(cc["n"] >= 10 and cc["close"] == 0 and cc["new"] <= 1,
    "d. control polls after a command keep the connection (%d polls, %d close)" % (cc["n"], cc["close"]))
chk(all(v is True for v in o["last_close"].values()),
    "e. control polls close again afterwards (%s)" % o["last_close"])
EOF
    if curl -s -D - -o /dev/null "$URL/api/apps" | tr -d '\r' | grep -qi '^connection: close$'; then
        result PASS "b. the dashboard's /api/apps reply says close"
    else
        result FAIL "b. the dashboard's /api/apps reply says close"
    fi
    while read -r verdict text; do
        case $verdict in
            PASS|FAIL|SKIP) result "$verdict" "$text" ;;
            *) log "$verdict $text" ;;
        esac
    done < "$T/report.txt"
fi

echo
echo "== summary =="
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
if [ "$FAILS" -gt 0 ]; then
    echo "$FAILS check(s) failed, $SKIPS skipped (KEEP=1 keeps $T)"
    exit 1
fi
echo "$((${#RESULTS[@]} - SKIPS)) checks passed, $SKIPS skipped"
