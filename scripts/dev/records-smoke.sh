#!/usr/bin/env bash
# Record delivery smoke test (Linux/macOS): a venue (`anchorbolt start`) supervises
# a tiny fake TrussC app (health, screenshots, alerts over MCP) and sends its
# records (heartbeats, events, thumbnails) to a local fleet server
# (`anchorbolt-server serve`), while the test kills, restores and blocks things.
# After each scenario it waits for delivery to settle and checks that every
# record the venue made is stored exactly once, with the time it was made,
# and that notifications behave (no offline/online flapping from a resend,
# old events summarized instead of sent one by one). Then the wire itself
# (docs/PROTOCOL.md) by hand: overlapping protocol ranges, JSON errors,
# malformed frames, JSON records and images mixed in one request, a record
# kind the server does not know, and a venue against a server without /api/v;
# thumbnail timing in /api/apps (thumbAgeSec, thumbEverySec) and
# Cache-Control: no-store on API replies. Also: a second serve on the same
# port refuses to start. Last, the Host names serve answers in open mode,
# and that an operator turns that check off.
# d2. cuts the last spool rows the server holds (and any it never got) to
# simulate power loss, then restarts.
# d3. a clean TERM restart skips no seq.
# d4. restart declarations avoid missing-record notes; real loss and cap drops still make them.
# Notification sinks (n., through the catcher on HOOK_PORT, which it stops and
# restarts) retry 429s, pace delivery, and collapse full queues into one summary.
# o. unreadable rosters keep live health, bound cached access, refuse startup without
# changing health, and recover after repair; bad health is set aside. Flat
# registries, unfinished migrations and app files in config/ refuse serve and
# commands unchanged.
# An optional 0.15.0 binary exercises the upgrade through its migration.
# p. gone ranges settle holes, preserve stored rows, reject whole bad batches,
# survive restarts and make no note; seqs below from that never came do, once,
# without notifying; /api/apps counts both and the received ranges. Range caps
# preserve gap filling, over-full positions and a real venue's backlog delivery.
#
#   scripts/dev/records-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports (SMOKE_PORT, SMOKE_MCP_PORT, SMOKE_HOOK_PORT, SMOKE_DEAD_PORT, SMOKE_LIMIT_PORT=<n> pick
# them; SMOKE_SECOND_MCP_PORT for the other venues). Needs python3, curl, jq.
# Takes several minutes.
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
PROTO_REPLY='"proto":"'"${AB_PROTO_MAX//./\\.}"'","protoMax":"'"${AB_PROTO_MAX//./\\.}"'","protoMin":"'"${AB_PROTO_MIN//./\\.}"'"'

SBIN=${ANCHORBOLT_SERVER:-$(ab_bin "$(cd "$(dirname "$0")/../.." && pwd)/server" anchorbolt-server)}
if [ ! -x "$SBIN" ]; then
    echo "no $SBIN: build server/ first, or set ANCHORBOLT_SERVER" >&2
    exit 2
fi
for t in python3 curl jq; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done

# Every request carries the checkout protocol range and AnchorBolt version (common/Proto.h).
VER=$("$SBIN" --version | awk '{print $2}')
# Framed request bodies (records, live) are built with this.
WIRE=$(cd "$(dirname "$0")" && pwd)/abwire.py
FRAMES=application/vnd.anchorbolt.frames

source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT MCP_PORT HOOK_PORT DEAD_PORT LIMIT_PORT SECOND_MCP_PORT D4_UPGRADE_PORT D4_REFUSE_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-recsmoke.XXXXXX") || exit 2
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
FLOG=$(ab_log_folder "$VLOG" "$T/app/smokeapp")
URL=http://127.0.0.1:$PORT
NOTIFY_WITHIN=20                      # serve --notify-within for this test
LATE_QUIET_SEC=10                     # kLateQuietSec in server/src/Serve.cpp
LATE_WATCHER_SEC=10                   # offlineWatcher: 100 sleeps of 100 ms there
SINK_MARGIN_SEC=5

SERVE_PID=
SERVE2_PID=
START_PID=
HOOK_PID=
STUB_PID=
LIMIT_PID=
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

app_pid() { cat "$T/app.pid" 2>/dev/null; }

cleanup() {
    ab_cleanup_children || return 1
    chmod -R u+rwX "$T" 2>/dev/null
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}

trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

# The app: answers tc_get_health (with its own wall clock as "now"),
# tc_get_screenshot (a unique fake JPEG each time) and tc_get_alerts (the
# text of $T/alert, once), and writes a log line every 100 ms.
cat > "$T/app/smokeapp" <<'EOF'
#!/usr/bin/env -S python3 -I
import base64, http.server, json, os, threading, time
port = int(os.environ["TRUSSC_MCP_PORT"])
logf = os.environ["TRUSSC_LOG_FILE"]
alertf = os.environ["APP_ALERTFILE"]
open(os.environ["APP_PIDFILE"], "w").write(str(os.getpid()))
import subprocess
with open(os.environ["AB_CHILDREN"], "a") as f:
    f.write("%d %s\n" % (os.getpid(), subprocess.check_output(["ps", "-o", "lstart=", "-p", str(os.getpid())], env=dict(os.environ, LC_ALL="C")).decode().strip()))
t0 = time.time()
shot = [0]
def logger():
    i = 0
    while True:
        i += 1
        with open(logf, "a") as f:
            f.write("line %d\n" % i)
        time.sleep(0.1)
threading.Thread(target=logger, daemon=True).start()
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        m, p = req.get("method"), req.get("params", {})
        if m == "tools/list":
            res = {"tools": [{"name": n} for n in ("tc_get_health", "tc_get_screenshot", "tc_get_alerts")]}
        elif p.get("name") == "tc_get_health":
            res = {"content": [{"type": "text", "text": json.dumps(
                {"pid": os.getpid(), "fps": 60, "width": 640, "height": 480,
                 "uptimeSec": time.time() - t0, "now": time.time()})}]}
        elif p.get("name") == "tc_get_screenshot":
            shot[0] += 1
            jpg = b"\xff\xd8" + ("shot %d %f" % (shot[0], time.time())).encode() + b"\xff\xd9"
            if os.path.exists(os.environ.get("APP_BIGSHOT", "/nonexistent")):
                jpg = jpg[:-2] + b"\0" * (1536 * 1024 - len(jpg)) + b"\xff\xd9"   # 1.5 MiB
            res = {"content": [{"type": "image", "mimeType": "image/jpeg",
                                "data": base64.b64encode(jpg).decode()},
                               {"type": "text", "text": json.dumps({"width": 64, "height": 48})}]}
        elif p.get("name") == "tc_get_alerts":
            alerts = []
            try:
                alerts = [{"text": open(alertf).read().strip()}]
                os.remove(alertf)
            except OSError:
                pass
            res = {"content": [{"type": "text", "text": json.dumps({"alerts": alerts})}]}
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
export APP_PIDFILE=$T/app.pid APP_ALERTFILE=$T/alert APP_BIGSHOT=$T/bigshot

# Notification catcher: every webhook body, one per line.
cat > "$T/hook.py" <<'EOF'
import http.server, pathlib, sys
out = sys.argv[2]
limited = pathlib.Path(out).with_name("hook-429")
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        b = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        n = int(limited.read_text()) if limited.exists() else 0
        if n > 0:
            limited.write_text(str(n - 1))
            self.send_response(429); self.send_header("Retry-After", "1"); self.end_headers()
            return
        with open(out, "ab") as f:
            f.write(b.replace(b"\n", b" ") + b"\n")
        self.send_response(200); self.end_headers()
http.server.HTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
EOF
python3 -I "$T/hook.py" "$HOOK_PORT" "$T/notify.jsonl" &
HOOK_PID=$!; ab_track_pid "$HOOK_PID"
touch "$T/notify.jsonl"

# Remote desktop links off: the venue then sends no remote-desktop records
# (stored in memory only, no row), so every seq is a row or an image file.
start_serve() {   # SBIN is an older binary in one section
    ab_serve_open_args "$SBIN"
    "$SBIN" serve ${AB_SERVE_OPEN[@]+"${AB_SERVE_OPEN[@]}"} --data "$DATA" --port "$PORT" --bind 127.0.0.1 --remote-desktop-links off \
        --notify-within "$NOTIFY_WITHIN" >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!; ab_track_pid "$SERVE_PID"
    local end=$((SECONDS + 60))
    while kill -0 "$SERVE_PID" 2>/dev/null && [ "$SECONDS" -lt "$end" ]; do
        if curl -s --max-time 2 -o /dev/null "$URL/"; then
            kill -0 "$SERVE_PID" 2>/dev/null && return 0
            break
        fi
        sleep "${AB_WAIT_STEP:-0.2}"
    done
    echo "serve did not come up; see $T/serve.log" >&2
    exit 1
}

stop_serve() {  # $1 = signal
    kill "-$1" "$SERVE_PID" 2>/dev/null
    ab_wait_or_fail "$SERVE_PID" 20; wait "$SERVE_PID" 2>/dev/null
    SERVE_PID=
}

start_venue() {
    "$BIN" start -p "$T/app/smokeapp" --server "$URL" --token "$TOKEN" \
        --thumb-interval 2 --watchdog-timeout 3 --port "$MCP_PORT" \
        --log-dir "$VLOG" >> "$T/start.log" 2>&1 &
    START_PID=$!; ab_track_pid "$START_PID"
}

kill_venue_hard() {
    kill -9 "$START_PID" 2>/dev/null
    ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null
    START_PID=
    local a; a=$(app_pid)
    [ -n "$a" ] && ab_kill_pid KILL "$a" 2>/dev/null
    rm -f "$T/app.pid"
}

notified() {  # $1 = regex over the notify lines; prints the count
    grep -cE "$1" "$T/notify.jsonl"
}

# Server side vs venue side. The venue's spool keeps the newest segment, so
# its last seq is the newest record made; JSON rows on the server carry
# their seq, image files do not, so: every seq up to the last one is either a
# stored row (exactly once), an image, or one the venue skipped at a restart
# (its start log says which), and the images stored match the gap.
# Heartbeat times must match the app's own clock ("now" in its health).
verify() {  # $1 = wait|check
    python3 -I - "$1" "$DATA" "$FLOG" "$T/start.log" <<'PY'
import glob, json, os, re, sys, time, datetime
mode, data, vlog, startlog = sys.argv[1:5]
# Restart queueing can add seconds to honest arrivals; 10 s still catches
# backlog stamped at arrival instead of creation (at least 20 s off in b).
heartbeat_tolerance = 10
app = os.path.join(data, "apps", "smoke")
def spool_last():
    segs = sorted(glob.glob(os.path.join(vlog, "spool", "rec-*.jsonl")))
    last = 0
    for ln in open(segs[-1]) if segs else []:
        try:
            last = max(last, json.loads(ln)["seq"])
        except ValueError:
            if ln.endswith("\n"):
                raise
    return last
last = spool_last()
rows, dups, skew = {}, [], []
for f in sorted(glob.glob(os.path.join(app, "heartbeat-*.jsonl")) +
                glob.glob(os.path.join(app, "alert-*.jsonl"))):
    for ln in open(f, encoding="utf-8", errors="replace"):
        try:
            j = json.loads(ln)
        except ValueError:
            if not ln.endswith("\n"):
                continue                # final line caught mid-append
            raise
        s = j.get("seq")
        if s is None:
            continue
        if s in rows:
            dups.append(s)
        rows[s] = j
        now = ((j.get("health") or {}).get("app") or {}).get("now")
        if now is not None:
            at = datetime.datetime.strptime(j["at"], "%Y-%m-%dT%H:%M:%S").timestamp()
            skew.append((s, at - now))
skipped = []
for line in open(startlog, encoding="utf-8", errors="replace"):
    m = re.search(r"\[records\] spool continues at seq (\d+); seqs (\d+)\.\.(\d+) were reserved before the restart and are skipped", line)
    if m:
        skipped.append((int(m[2]), int(m[3])))
missing = [s for s in range(1, last + 1) if s not in rows and
           not any(a <= s <= b for a, b in skipped)]
thumbs = len(glob.glob(os.path.join(app, "thumbs", "*.jpg")))
# Thumbnails the server stored before d2 cut their rows: their seqs are
# skipped now. A cut thumbnail the server never got is not stored at all.
cutfile = os.path.join(os.path.dirname(startlog), "d2-cut.json")
if os.path.exists(cutfile):
    thumbs -= sum(1 for r in json.load(open(cutfile))
                  if r.get("kind") == "thumb" and r.get("held", True))
have = json.load(open(os.path.join(app, "recpos.json")))["have"] if os.path.exists(os.path.join(app, "recpos.json")) else []
last_after = spool_last()
if last != last_after:
    print("  inconsistent snapshot: venue last seq moved from %d to %d" % (last, last_after))
    sys.exit(3 if mode == "wait" else 4)
settled = len(have) == 1 and have[0][0] == 1 and have[0][1] >= last
if mode == "wait":
    sys.exit(0 if settled and len(missing) == thumbs else 3)
ok, permanent = True, False
if dups:
    print("  duplicated rows: %d (e.g. seq %s)" % (len(dups), dups[:5])); ok = False; permanent = True
if len(missing) != thumbs:
    print("  %d seqs without a row but %d thumbnails stored (first missing %s)" %
          (len(missing), thumbs, missing[:5])); ok = False
if not settled:
    print("  server position %s does not cover the venue's last seq %d" % (have, last)); ok = False
worst = max((abs(offset) for _, offset in skew), default=0)
bad = [(seq, offset) for seq, offset in skew if abs(offset) > heartbeat_tolerance]
if bad:
    print("  %d of %d heartbeats stored more than %d s off the app's clock "
          "(worst %.1f s; first offending seq %d, offset %+.1f s)" %
          (len(bad), len(skew), heartbeat_tolerance, worst, bad[0][0], bad[0][1]))
    ok = False; permanent = True
print("  %d records: %d rows exactly once, %d thumbnails; heartbeat time within %.1f s of the venue clock"
      % (last, len(rows), thumbs, worst))
sys.exit(0 if ok else 1 if permanent else 4)
PY
}

settle_and_check() {  # $1 = scenario name
    local rc=3 out end
    if ! ab_wait_until 90 verify wait; then
        out=$(verify check 2>&1)
        result FAIL "$1: delivery did not settle within 90 s"
        echo "$out"
        return
    fi
    # Retry inconsistent snapshots and delivery gaps, never duplicates or
    # bad heartbeat times. Command runtime counts toward the deadline too.
    end=$((SECONDS + 60))
    while :; do
        out=$(verify check 2>&1); rc=$?
        [ $rc -eq 4 ] && [ "$SECONDS" -lt "$end" ] || break
        sleep "${AB_WAIT_STEP:-0.2}"
    done
    if [ $rc -eq 0 ]; then
        result PASS "$1"
    elif [ $rc -eq 4 ]; then
        result FAIL "$1: no consistent, settled snapshot within 60 s"
    else
        result FAIL "$1"
    fi
    echo "$out"
}

# ---------------------------------------------------------------------------
log "temp dir $T, serve port $PORT"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
STOKEN=$("$SBIN" token agent new skew --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
CTOKEN=$("$SBIN" token agent new capapp --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
SBTOKEN=$("$SBIN" token agent new sinkburst --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] && [ -n "$STOKEN" ] && [ -n "$CTOKEN" ] && [ -n "$SBTOKEN" ] \
    || { echo "token minting failed" >&2; exit 1; }
# Fleet-wide notifications.
echo '[{"url": "http://127.0.0.1:'$HOOK_PORT'/hook"}]' > "$DATA/config/notify.json"
start_serve

# A second serve on the same port must refuse to start, not listen beside the
# first and take half its requests. (A serve stopped and started again at
# once on the same port, over TIME_WAIT leftovers, is c. and e. below.)
log "0. a second serve on the same port is refused"
"$SBIN" serve --open --data "$T/data-second" --port "$PORT" --bind 127.0.0.1 --remote-desktop-links off \
    > "$T/serve2.log" 2>&1 &
SERVE2_PID=$!; ab_track_pid "$SERVE2_PID"
if ! ab_wait_pid "$SERVE2_PID" 30; then
    kill -9 "$SERVE2_PID"; ab_wait_or_fail "$SERVE2_PID" 20; wait "$SERVE2_PID" 2>/dev/null; RC2="still running after 30 s"
else
    ab_wait_or_fail "$SERVE2_PID" 20; wait "$SERVE2_PID"; RC2=$?
fi
SERVE2_PID=
grep -h 'already listening' "$T/serve2.log" | sed 's/^/  second serve: /'
UP=$(curl -s -o /dev/null -w '%{http_code}' "$URL/")
if [[ "$RC2" =~ ^[1-9][0-9]*$ ]] && grep -q "already listening on 127.0.0.1:$PORT" "$T/serve2.log" \
        && [ "$UP" = 200 ] && kill -0 "$SERVE_PID" 2>/dev/null; then
    result PASS "0. second serve on port $PORT exits $RC2 with the message; the first still answers"
else
    result FAIL "0. second serve: exit $RC2, first serve HTTP $UP (see $T/serve2.log)"
fi

start_venue

log "a. baseline (20 s)"
sleep 20
settle_and_check "a. baseline"

log "b. serve down 50 s (venue restarted meanwhile), alerts old and new, then back"
: > "$T/notify.jsonl"
stop_serve 9
sleep 2
echo "smoke alert OLD" > "$T/alert"     # happens now, arrives > NOTIFY_WITHIN later
sleep 20
kill_venue_hard                         # this session's records become a backlog
start_venue
sleep 23
echo "smoke alert NEW" > "$T/alert"     # happens shortly before serve returns
sleep 5
start_serve
sleep 5
settle_and_check "b. records resent after serve was down"
# Once the backlog has settled: kLateQuietSec + one offlineWatcher period
# (server/src/Serve.cpp), plus a small allowance for sink delivery.
OBSERVE_START=$(ab_date now ms)
SUMMARY_DEADLINE=$(( $(date +%s) + LATE_QUIET_SEC + LATE_WATCHER_SEC + SINK_MARGIN_SEC ))
while [ "$(notified 'arrived late')" -eq 0 ] && [ "$(date +%s)" -lt "$SUMMARY_DEADLINE" ]; do
    sleep 0.2
done
# A duplicate can arrive on the next watcher pass. Keep at least the
# original 15 s window, even when the first summary arrives immediately.
OBSERVE_END=$((OBSERVE_START + 15000))
if [ "$(notified 'arrived late')" -gt 0 ]; then
    AFTER_SUMMARY=$(( $(ab_date now ms) + LATE_WATCHER_SEC * 1000 ))
    [ "$OBSERVE_END" -ge "$AFTER_SUMMARY" ] || OBSERVE_END=$AFTER_SUMMARY
fi
while [ "$(ab_date now ms)" -lt "$OBSERVE_END" ]; do sleep 0.2; done
echo "  notifications:"; sed 's/^/    /' "$T/notify.jsonl"
OLD=$(notified '"msg":"smoke alert OLD"'); NEW=$(notified '"msg":"smoke alert NEW"')
LATE=$(notified 'arrived late'); FLAP=$(notified '"event":"(offline|online)"')
if [ "$OLD" = 0 ] && [ "$NEW" = 1 ] && [ "$LATE" = 1 ] && [ "$FLAP" = 0 ]; then
    result PASS "b. notifications: new alert sent, old one summarized once, no offline/online"
else
    result FAIL "b. notifications (old $OLD, new $NEW, summaries $LATE, offline/online $FLAP)"
fi
AGE=$(curl -s "$URL/api/apps" | jq -r '.[] | select(.id=="smoke") | "\(.offline) \(.ageSec|floor)"')
[ "${AGE%% *}" = false ] && result PASS "b. app online, last record ${AGE#* }s ago" \
                         || result FAIL "b. app state after resend: $AGE"

log "c. kill -9 serve repeatedly while records flow"
stop_serve 9
sleep 15
for i in 1 2 3 4 5; do
    start_serve; sleep 0.$((RANDOM % 9 + 1)); stop_serve 9
done
start_serve
sleep 3
settle_and_check "c. serve killed mid-send"

log "d. kill -9 start mid-send, restart"
stop_serve 9
sleep 10
start_serve
sleep 0.3
kill_venue_hard
start_venue
sleep 5
settle_and_check "d. start killed mid-send"

log "d2. power loss: spool rows the server holds are cut, venue restarted"
kill_venue_hard
# A row written just before the kill may never have been sent, and a dead
# venue cannot send it. So the cut starts from what the server holds once its
# position stops moving: every row past the server's end (never sent) plus the
# last few rows it holds. Each cut row records whether the server held it.
D2_CUT=0
if python3 -I - "$FLOG/spool" "$T/d2-cut.json" "$DATA/apps/smoke/recpos.json" <<'PY'
import json, pathlib, sys, time
path = sorted(pathlib.Path(sys.argv[1]).glob("rec-*.jsonl"))[-1]
lines = path.read_bytes().splitlines(keepends=True)
rows = []
for line in lines:
    try:
        rows.append(json.loads(line))
    except ValueError:
        break                           # a torn last line: the cut drops it too
torn = len(lines) - len(rows)
if len(rows) < 2:
    raise SystemExit("not enough spool rows to simulate power loss")
def read_have():
    try:
        return json.loads(pathlib.Path(sys.argv[3]).read_text())["have"]
    except (OSError, ValueError, KeyError):
        return None
# Wait for the server to finish what was in flight: its position unchanged
# for 1.5 s (at most 30 s in all).
deadline = time.monotonic() + 30
have, stable_since = read_have(), time.monotonic()
while time.monotonic() < deadline and time.monotonic() - stable_since < 1.5:
    time.sleep(0.2)
    now = read_have()
    if now != have:
        have, stable_since = now, time.monotonic()
if time.monotonic() - stable_since < 1.5:
    raise SystemExit("server position kept moving")
have = have or []
end = max((b for a, b in have), default=0)
held = lambda seq: any(a <= seq <= b for a, b in have)
n = beyond = inside = 0
for row in reversed(rows[1:]):
    if row["seq"] > end:
        beyond += 1
    elif held(row["seq"]) and inside < 5:
        inside += 1
    else:
        break
    n += 1
if inside < 1:
    raise SystemExit("no trailing spool row is held by the server (have %s, spool last seq %d)"
                     % (have, rows[-1]["seq"]))
cut = [dict(row, held=held(row["seq"])) for row in rows[len(rows) - n:]]
pathlib.Path(sys.argv[2]).write_text(json.dumps(cut))
path.write_bytes(b"".join(lines[:len(rows) - n]))
print("  cut seqs %s from %s: server have end %d, %d rows held, %d beyond the end, %d torn"
      % ([row["seq"] for row in cut], path.name, end, inside, beyond, torn))
PY
then
    D2_CUT=1
else
    result FAIL "d2. cannot cut at least one trailing spool row confirmed in the server's have ranges"
fi
start_venue
sleep 12
settle_and_check "d2. power loss: spool rows the server holds are cut, venue restarted"
d2_check() {  # bound|wait|heartbeat|first|position [last seq]
    python3 -I - "$1" "$DATA" "$FLOG" "$T/d2-cut.json" "${2:-0}" <<'PY'
import json, pathlib, sys
check, data, vlog, cutfile = sys.argv[1:5]
bound = int(sys.argv[5])
app = pathlib.Path(data) / "apps" / "smoke"
def read_rows(path):
    rows = []
    for line in path.read_bytes().splitlines(keepends=True):
        try:
            rows.append(json.loads(line))
        except ValueError:
            if line.endswith(b"\n"):
                raise
    return rows
if check == "wait":
    path = app / "recpos.json"
    have = json.loads(path.read_text())["have"] if path.exists() else []
    sys.exit(0 if any(a <= bound <= b for a, b in have) else 1)
newest = sorted((pathlib.Path(vlog) / "spool").glob("rec-*.jsonl"))[-1]
rows = read_rows(newest)
if check == "bound":
    print(max(r["seq"] for r in rows))
    sys.exit(0)
rows = [r for r in rows if r["seq"] <= bound]
if check == "heartbeat":
    server = {}
    for path in app.glob("heartbeat-*.jsonl"):
        for row in read_rows(path):
            if row["seq"] <= bound:
                server[row["seq"]] = row
    heartbeats = [r for r in rows if r["kind"] == "heartbeat"]
    ok = bool(heartbeats) and all(r["seq"] in server and
        r["data"].get("now") == (server[r["seq"]].get("health") or {}).get("now")
        for r in heartbeats)
elif check == "first":
    cut = json.loads(pathlib.Path(cutfile).read_text())
    ok = bool(rows) and rows[0]["seq"] > max(r["seq"] for r in cut)
else:
    have = json.loads((app / "recpos.json").read_text())["have"]
    ok = bool(rows) and len(have) == 1 and have[0][0] == 1 and have[0][1] >= bound
sys.exit(0 if ok else 1)
PY
}
D2_BOUND=$(d2_check bound)
if ! ab_wait_until 60 d2_check wait "$D2_BOUND"; then
    result FAIL "d2. server position did not cover seq $D2_BOUND within 60 s"
fi
for check in heartbeat first position; do
    case "$check" in
        heartbeat) label="every new heartbeat through seq $D2_BOUND has the same health now on the server" ;;
        first) label="the first new seq is greater than every cut seq" ;;
        position) label="the server position is one range from 1 through seq $D2_BOUND" ;;
    esac
    if [ "$check" = first ] && [ "$D2_CUT" = 0 ]; then
        result SKIP "d2. $label: nothing was cut"
        continue
    fi
    d2_check "$check" "$D2_BOUND" && result PASS "d2. $label" || result FAIL "d2. $label"
done

log "d3. clean restart skips no seq"
settle_and_check "d3. before clean stop"
D3_START_LINES=$(wc -l < "$T/start.log")
D3_SERVE_LINES=$(wc -l < "$T/serve.log")
kill -TERM "$START_PID" 2>/dev/null
ab_wait_or_fail "$START_PID" 30
wait "$START_PID" 2>/dev/null
START_PID=
D3_APP_PID=$(app_pid)
[ -n "$D3_APP_PID" ] && kill -9 "$D3_APP_PID" 2>/dev/null
rm -f "$T/app.pid"
# The clean stop wrote the exact next seq as the bound.
D3_STOP=$(python3 -I - "$FLOG/spool" <<'PY'
import json, pathlib, sys
d = pathlib.Path(sys.argv[1])
newest = sorted(d.glob("rec-*.jsonl"))[-1]
last = json.loads(newest.read_bytes().splitlines()[-1])["seq"]
r = json.loads((d / "spool.json").read_text())["reserved"]
print("ok" if r == last + 1 else "bad", r, newest.name, last)
PY
)
read -r D3_CHECK D3_BOUND D3_SEGMENT D3_LAST <<< "$D3_STOP"
[ "$D3_CHECK" = ok ] && result PASS "d3. clean stop set reserved to the next seq" \
                     || result FAIL "d3. clean stop: reserved $D3_BOUND, last row $D3_LAST, segment $D3_SEGMENT"
start_venue
sleep 8
settle_and_check "d3. clean restart skips no seq"
D3_ROWS=$(python3 -I - "$FLOG/spool" "$D3_BOUND" "$D3_SEGMENT" <<'PY'
import json, pathlib, sys
d, bound, saved = pathlib.Path(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
paths = sorted(d.glob("rec-*.jsonl"))
newest = paths[-1] if paths else None
seqs = [json.loads(line)["seq"] for line in newest.read_bytes().splitlines()] if newest else []
same = newest is not None and newest.name == saved
found = bound in seqs
print("saved bound %s, saved segment %s, newest %s, bound row found %s" %
      (bound, saved, newest.name if newest else "none", found))
sys.exit(0 if same and found else 1)
PY
)
D3_ROWS_OK=$?
if [ "$D3_ROWS_OK" -ne 0 ]; then
    result FAIL "d3. clean restart: $D3_ROWS (saved stop: $D3_STOP)"
elif tail -n +"$((D3_START_LINES + 1))" "$T/start.log" | grep -qF "[records] spool continues at seq"; then
    result FAIL "d3. clean restart logged skipped seqs: $D3_ROWS"
elif tail -n +"$((D3_SERVE_LINES + 1))" "$T/serve.log" | grep -qE "'smoke': records .* are not counted as received here, and the venue does not send them any more"; then
    result FAIL "d3. clean restart left records not counted as received and no longer sent: $D3_ROWS"
else
    result PASS "d3. clean restart keeps $D3_SEGMENT, writes seq $D3_BOUND, and loses no records"
fi

log "d4. restarts leave no missing-record note"
# Separate apps keep the main venue's delivery accounting unchanged.
D4_BIN=$BIN D4_TOKEN_BIN=$SBIN D4_DATA=$DATA D4_URL=$URL D4_PID=
D4_START_URL=$D4_URL
cat > "$T/d4-check.py" <<'PY'
import json, os, pathlib, re, sys, time, urllib.request
mode, case, data, url, app = sys.argv[1:6]
case, data = pathlib.Path(case), pathlib.Path(data)
spool = pathlib.Path(sys.argv[7]) / 'spool'

def rows(path):
    out = []
    for line in path.read_bytes().splitlines(keepends=True):
        try:
            out.append(json.loads(line))
        except ValueError:
            if line.endswith(b'\n'):
                raise
    return out

def snapshot():
    paths = sorted(spool.glob('rec-*.jsonl'))
    records = [r for p in paths for r in rows(p)]
    assert records, 'no spool rows'
    return paths, max(r['seq'] for r in records)

def get(path):
    with urllib.request.urlopen(url + path, timeout=3) as response:
        return json.load(response)

def position():
    directory = data / 'apps' / app
    if not directory.exists():
        directory = data / app  # older server
    return json.loads((directory / 'recpos.json').read_text()), directory

def refusal(kind):
    requests = rows(case / 'requests.jsonl')
    refused = [i for i, r in enumerate(requests) if r['gone'] and r['status'] == 400]
    assert len(refused) == 1, requests
    i = refused[0]
    assert len(requests) > i + 1, requests
    first, retry = requests[i:i + 2]
    assert retry['gone'] is None and retry['seqs'] == first['seqs'], requests
    assert retry['status'] == (200 if kind == 'refused' else 400), requests
    return requests, i

paths, last = snapshot()
if mode == 'rows':
    assert last >= int(sys.argv[6])
elif mode == 'snapshot':
    (case / 'before.json').write_text(json.dumps(dict(last=last, old=[p.name for p in paths])))
    print(last)
elif mode == 'age':
    # A clean restart keeps its segment; age it by one hour to exercise rotation.
    for p in paths:
        os.utime(p, (time.time() - 3605, time.time() - 3605))
elif mode == 'loss':
    p = spool / 'spool.json'
    meta = json.loads(p.read_text())
    meta['reserved'] += 1200
    (case / 'declared-first').write_text(str(meta['reserved'] - 1000))
    p.write_text(json.dumps(meta))
elif mode == 'cap':
    # Split the real unsent rows into two segments, as an hourly roll would.
    p = paths[-1]
    saved = rows(p)
    assert len(saved) >= 2
    p.write_text(''.join(json.dumps(r) + '\n' for r in saved[:-1]))
    (spool / ('rec-%016d.jsonl' % saved[-1]['seq'])).write_text(json.dumps(saved[-1]) + '\n')
    for p in paths:
        os.utime(p, (time.time() - 4 * 86400, time.time() - 4 * 86400))
elif mode == 'refused-pair':
    refusal('refused-all')
    meta = json.loads((spool / 'spool.json').read_text())
    assert meta.get('skipped'), meta
elif mode == 'upgraded':
    pos, directory = position()
    meta = json.loads((spool / 'spool.json').read_text())
    old = json.loads((case / 'logs/spool/spool.json').read_text())
    assert meta['id'] != old['id'], 'new folder reused the old spool identity'
    assert pos['spool'] == meta['id'], 'server did not accept the new spool'
    h = 2166136261
    for byte in meta['id'].encode():
        h = ((h ^ byte) * 16777619) & 0xffffffff
    tag = '%08x' % h
    received = [r for p in list(directory.glob('heartbeat-*.jsonl')) + list(directory.glob('alert-*.jsonl')) for r in rows(p)]
    seqs = [r['seq'] for r in received if r.get('sp') == tag]
    expected = [r['seq'] for p in paths for r in rows(p) if r['kind'] in ('heartbeat', 'event')]
    assert expected and sorted(seqs) == sorted(expected) and len(set(seqs)) == len(seqs)
    assert not any(r.get('event') == 'note' and 'not counted as received here' in r.get('text', '') for r in received)
elif mode in ('baseline', 'ready'):
    pos, directory = position()
    have = pos.get('have', [])
    assert len(have) == 1 and have[0][0] == 1 and have[0][1] >= last, (have, last)
    assert any(rows(p) for p in directory.glob('heartbeat-*.jsonl')), 'no server rows'
    if mode == 'ready':
        before = json.loads((case / 'before.json').read_text())
        first = int(paths[0].stem[4:])
        assert first > before['last'] and not any((spool / name).exists() for name in before['old']), (first, before)
        # Require a row made after we observed the drop, hence a request with the new from.
        observed = case / 'dropped-at'
        if not observed.exists():
            observed.write_text(str(last))
        assert last > int(observed.read_text())
        state = next(a for a in get('/api/apps') if a['id'] == app)
        settled = state.get('settled', {})
        notes = [r for p in directory.glob('alert-*.jsonl') for r in rows(p)
                 if r.get('event') == 'note' and 'not counted as received here' in r.get('text', '')]
        api_notes = [r for r in get('/api/alert/' + app)['alerts']
                     if r.get('event') == 'note' and 'not counted as received here' in r.get('text', '')]
        kind = sys.argv[6]
        if kind in ('loss', 'cap', 'refused'):
            assert settled.get('from', 0) > 0 and notes and api_notes, (settled, notes, api_notes)
            if kind == 'refused':
                assert settled.get('gone', 0) == 0, settled
            if kind == 'loss':
                assert settled.get('gone', 0) > 0, settled
                declared = int((case / 'declared-first').read_text())
                for r in notes:
                    match = re.search(r'\(seq (\d+)\.\.(\d+)\)', r['text'])
                    assert match and int(match[2]) < declared, (declared, r)
        else:
            assert settled.get('from', 0) == 0 and not notes and not api_notes, (settled, notes, api_notes)
            if kind != 'clean':
                assert settled.get('gone', 0) > 0, settled
        if kind in ('refused', 'refused-all'):
            requests, i = refusal(kind)
            log = (case / 'venue.log').read_text()
            accepted = '[records] the fleet server rejected the skipped record numbers this venue declared '
            accepted += '(bad_request: test refusal): accepted without them'
            if kind == 'refused':
                assert sum(r['status'] == 400 for r in requests) == 1, requests
                assert all(r['gone'] is None for r in requests[i + 1:]), requests
                assert log.count(accepted) == 1 and log.count('accepted without them') == 1, log
                # Metadata is saved lazily; keep polling after the segment drops.
                meta = json.loads((spool / 'spool.json').read_text())
                assert 'skipped' not in meta, meta
            else:
                assert any(r['gone'] == requests[i]['gone'] and r['status'] == 200
                           for r in requests[i + 2:]), requests
                assert 'accepted without them' not in log, log
        report = '%s from %s newest %s have %s settled %s' % (app, first, last, have, settled)
        (case / 'ready.txt').write_text(report + '\n')
        print(report)
else:
    raise AssertionError(mode)
PY

d4_check() {
    python3 -I "$T/d4-check.py" "$1" "$D4_CASE" "$D4_DATA" "$D4_URL" "$D4_APP" "${2:-}" "$D4_FOLDER"
}
d4_new() {
    D4_APP=d4-$1 D4_CASE=$T/d4-$1
    mkdir -p "$D4_CASE/app"
    cp "$T/app/smokeapp" "$D4_CASE/app/smokeapp"
    D4_TOKEN=$("$D4_TOKEN_BIN" token agent new "$D4_APP" --data "$D4_DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
    [ -n "$D4_TOKEN" ] || { result FAIL "d4. $1: no token"; return 1; }
}
d4_start() {
    D4_FOLDER=$D4_CASE/logs
    if [ "$D4_BIN" = "$BIN" ]; then D4_FOLDER=$(ab_log_folder "$D4_CASE/logs" "$D4_CASE/app/smokeapp"); fi
    APP_PIDFILE=$D4_CASE/app.pid APP_ALERTFILE=$D4_CASE/alert APP_BIGSHOT=$D4_CASE/bigshot \
        "$D4_BIN" start -p "$D4_CASE/app/smokeapp" --server "$D4_START_URL" --token "$D4_TOKEN" \
        --thumb-interval 0 --watchdog-timeout 3 --port "$SECOND_MCP_PORT" --log-dir "$D4_CASE/logs" \
        >> "$D4_CASE/venue.log" 2>&1 &
    D4_PID=$!; ab_track_pid "$D4_PID"
}
d4_stop() {
    kill "-$1" "$D4_PID" 2>/dev/null
    ab_wait_or_fail "$D4_PID" 30; wait "$D4_PID" 2>/dev/null; D4_PID=
    local a
    a=$(cat "$D4_CASE/app.pid" 2>/dev/null)
    if [ -n "$a" ]; then ab_kill_pid KILL "$a" 2>/dev/null; ab_wait_or_fail "$a" 10; fi
    rm -f "$D4_CASE/app.pid"
}
d4_require() {
    local what=$1; shift
    "$@" && return 0
    result FAIL "d4. $what (see $D4_CASE)"
    exit 1
}
d4_finish() {
    if ab_wait_until 90 d4_check ready "$1"; then
        cat "$D4_CASE/ready.txt"
        result PASS "d4. $1: position covers the newest row, old segment dropped, notes and settled counts match"
    else
        d4_check ready "$1"
        result FAIL "d4. $1: delivery, segment drop or notes did not match within 90 s (see $D4_CASE)"
    fi
    d4_stop TERM
}
for D4_KIND in clean kill offline twice loss cap; do
    d4_require "$D4_KIND token" d4_new "$D4_KIND"
    d4_start
    d4_require "$D4_KIND baseline delivery" ab_wait_until 45 d4_check baseline
    if [ "$D4_KIND" = clean ]; then
        d4_stop TERM
        d4_require "snapshot $D4_KIND spool" d4_check snapshot > "$D4_CASE/last"
        d4_require "age the clean segment" d4_check age
        d4_start
    elif [ "$D4_KIND" = kill ]; then
        d4_stop 9
        d4_require "snapshot $D4_KIND spool" d4_check snapshot > "$D4_CASE/last"
        d4_start
    else
        stop_serve TERM
        D4_LAST=$(d4_check snapshot)
        d4_require "$D4_KIND rows while offline" ab_wait_until 30 d4_check rows "$((D4_LAST + 4))"
        d4_stop 9
        d4_require "snapshot $D4_KIND spool" d4_check snapshot > "$D4_CASE/last"
        case $D4_KIND in
            loss) d4_require "raise reservation for real loss" d4_check loss ;;
            cap) d4_require "age unsent rows for the cap" d4_check cap ;;
        esac
        d4_start
        D4_RESTART=$SECONDS
        D4_LAST=$(cat "$D4_CASE/last")
        if [ "$D4_KIND" = twice ]; then
            d4_require "$D4_KIND restarted rows" ab_wait_until 30 d4_check rows "$((D4_LAST + 1))"
            # No request gets through between these crashes; the second has new rows.
            D4_LAST=$(d4_check snapshot)
            d4_require "rows between crashes" ab_wait_until 30 d4_check rows "$((D4_LAST + 3))"
            d4_stop 9
            d4_require "snapshot $D4_KIND spool" d4_check snapshot > "$D4_CASE/last"
            d4_start
        elif [ "$D4_KIND" = offline ]; then
            # Start serve six seconds after the venue; other waits poll state.
            while [ "$SECONDS" -lt "$((D4_RESTART + 6))" ]; do sleep 0.2; done
        else
            d4_require "$D4_KIND restarted rows" ab_wait_until 30 d4_check rows "$((D4_LAST + 1))"
        fi
        start_serve
    fi
    d4_finish "$D4_KIND"
done
# Section p covers backlog delivery at the range cap, not unsent spool eviction;
# the cap case above checks the latter after the server has seen this spool.

cat > "$T/d4-refuse.py" <<'PY'
import http.client, http.server, json, pathlib, struct, sys
listen, target = map(int, sys.argv[1:3])
modefile, out = map(pathlib.Path, sys.argv[3:5])

def headers(body):
    offset = 0
    while offset < len(body):
        size, = struct.unpack_from('>I', body, offset)
        offset += 4
        header = json.loads(body[offset:offset + size])
        offset += size
        size, = struct.unpack_from('>I', body, offset)
        offset += 4 + size
        assert offset <= len(body)
        yield header

class H(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, *a): pass
    def request(self):
        body = self.rfile.read(int(self.headers.get('Content-Length', 0)))
        mode = modefile.read_text().strip()
        record = None
        if self.command == 'POST' and self.path.split('?', 1)[0].endswith('/records'):
            frames = list(headers(body))
            record = dict(gone=frames[0].get('gone'), seqs=[frames[1]['seq'], frames[-1]['seq']])
        if record is not None and (mode == 'all' or (mode == 'gone' and record['gone'])):
            status = 400
            data = b'{"error":"bad_request","message":"test refusal"}'
            response_headers = [('Content-Type', 'application/json')]
        else:
            # Control requests are long polls.
            c = http.client.HTTPConnection('127.0.0.1', target, timeout=None)
            try:
                hd = {k: v for k, v in self.headers.items() if k.lower() not in ('host', 'connection')}
                c.request(self.command, self.path, body, hd)
                r = c.getresponse()
                status, data, response_headers = r.status, r.read(), r.getheaders()
            finally:
                c.close()
        if record is not None:
            record['status'] = status
            with out.open('a') as f:
                f.write(json.dumps(record) + '\n')
        self.send_response(status)
        for k, v in response_headers:
            if k.lower() not in ('connection', 'keep-alive', 'transfer-encoding', 'content-length'):
                self.send_header(k, v)
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)
    do_GET = do_POST = request

http.server.ThreadingHTTPServer(('127.0.0.1', listen), H).serve_forever()
PY
for D4_KIND in refused refused-all; do
    D4_START_URL=http://127.0.0.1:$D4_REFUSE_PORT
    d4_require "$D4_KIND token" d4_new "$D4_KIND"
    echo none > "$D4_CASE/mode"
    : > "$D4_CASE/requests.jsonl"
    python3 -I "$T/d4-refuse.py" "$D4_REFUSE_PORT" "$PORT" "$D4_CASE/mode" "$D4_CASE/requests.jsonl" \
        > "$D4_CASE/proxy.log" 2>&1 &
    D4_REFUSE_PID=$!; ab_track_pid "$D4_REFUSE_PID"
    D4_START_URL=http://127.0.0.1:$D4_REFUSE_PORT
    d4_require "$D4_KIND proxy ready" ab_wait_until 30 curl -sf --max-time 2 -o /dev/null "$D4_START_URL/"
    d4_start
    d4_require "$D4_KIND baseline delivery" ab_wait_until 45 d4_check baseline
    d4_stop 9
    d4_require "snapshot $D4_KIND spool" d4_check snapshot > "$D4_CASE/last"
    : > "$D4_CASE/requests.jsonl"
    case $D4_KIND in
        refused) echo gone > "$D4_CASE/mode" ;;
        refused-all) echo all > "$D4_CASE/mode" ;;
    esac
    d4_start
    if [ "$D4_KIND" = refused-all ]; then
        d4_require "$D4_KIND keeps skipped after both refusals" ab_wait_until 30 d4_check refused-pair
        echo none > "$D4_CASE/mode"
    fi
    d4_finish "$D4_KIND"
    kill -TERM "$D4_REFUSE_PID"
    ab_wait_or_fail "$D4_REFUSE_PID" 10; wait "$D4_REFUSE_PID" 2>/dev/null
done
D4_START_URL=$D4_URL

if [ -z "${ANCHORBOLT_0_13_0:-}" ] || [ ! -x "$ANCHORBOLT_0_13_0" ]; then
    result SKIP "d4. upgrade: set ANCHORBOLT_0_13_0 to an executable 0.13.0 anchorbolt"
else
    D4_OLD=$(cd "$(dirname "$ANCHORBOLT_0_13_0")" && pwd)/$(basename "$ANCHORBOLT_0_13_0")
    D4_OLD_SERVER=$(dirname "$D4_OLD")/anchorbolt-server
    if [ ! -x "$D4_OLD_SERVER" ]; then
        result FAIL "d4. ANCHORBOLT_0_13_0 needs anchorbolt-server beside it"
    else
        D4_BIN=$D4_OLD D4_TOKEN_BIN=$D4_OLD_SERVER D4_DATA=$T/d4-upgrade-data D4_URL=http://127.0.0.1:$D4_UPGRADE_PORT
        D4_START_URL=$D4_URL
        d4_require "upgrade token" d4_new upgrade
        # Let 0.13.0 create and migrate its own data layout first.
        "$D4_OLD_SERVER" serve --data "$D4_DATA" --port "$D4_UPGRADE_PORT" --bind 127.0.0.1 \
            >> "$D4_CASE/serve.log" 2>&1 &
        D4_SERVE_PID=$!; ab_track_pid "$D4_SERVE_PID"
        d4_require "0.13.0 serve ready" ab_wait_until 30 curl -sf --max-time 2 -o /dev/null "$D4_URL/"
        d4_start
        d4_require "0.13.0 spool and server rows" ab_wait_until 45 d4_check baseline
        d4_stop TERM
        kill -TERM "$D4_SERVE_PID"; ab_wait_or_fail "$D4_SERVE_PID" 20; wait "$D4_SERVE_PID" 2>/dev/null
        D4_NEW=$(ab_log_folder "$D4_CASE/logs" "$D4_CASE/app/smokeapp")
        python3 -I "$(dirname "$0")/apps/log_folders.py" inventory "$D4_CASE/logs" "$(dirname "$D4_NEW")" "$D4_CASE/old-files.json"
        D4_BIN=$BIN
        ab_serve_open_args "$SBIN"
        "$SBIN" serve ${AB_SERVE_OPEN[@]+"${AB_SERVE_OPEN[@]}"} --data "$D4_DATA" --port "$D4_UPGRADE_PORT" \
            --bind 127.0.0.1 --remote-desktop-links off \
            >> "$D4_CASE/serve.log" 2>&1 &
        D4_SERVE_PID=$!; ab_track_pid "$D4_SERVE_PID"
        d4_require "upgraded serve ready" ab_wait_until 30 curl -sf --max-time 2 -o /dev/null "$D4_URL/"
        d4_start
        d4_require "new spool accepted after upgrade" ab_wait_until 45 d4_check baseline
        d4_stop TERM
        if python3 -I "$(dirname "$0")/apps/log_folders.py" unchanged "$D4_CASE/logs" "$(dirname "$D4_NEW")" "$D4_CASE/old-files.json" &&
            d4_check upgraded; then
            result PASS "d4. upgrade: old spool unchanged, new records delivered once without a loss note"
        else
            result FAIL "d4. upgrade: old files changed or new spool delivery failed"
        fi
        kill -TERM "$D4_SERVE_PID"; ab_wait_or_fail "$D4_SERVE_PID" 20; wait "$D4_SERVE_PID" 2>/dev/null
    fi
fi

log "e. restore serve's data dir from a copy taken 15 s earlier"
stop_serve TERM
rm -rf "$T/data-snap"; cp -a "$DATA" "$T/data-snap"
start_serve
sleep 15
stop_serve TERM
rm -rf "$DATA"; mv "$T/data-snap" "$DATA"
start_serve
sleep 8
grep -h '\[records\] the fleet server holds' "$FLOG"/anchorbolt-*.log | tail -1 | sed 's/^/  venue: /'
settle_and_check "e. data dir restored from an older copy"

if [ "$(id -u)" = 0 ]; then
    result SKIP "f. write failure: running as root, chmod does not block"
else
    log "f. app content dir unwritable for 10 s"
    CDIR=$DATA/apps/smoke
    chmod a-w "$CDIR" "$CDIR"/*.jsonl "$CDIR/thumbs"
    sleep 10
    chmod u+w "$CDIR" "$CDIR"/*.jsonl "$CDIR/thumbs"
    grep -h "NOT stored" "$T/serve.log" | tail -1 | sed 's/^/  serve: /'
    sleep 5
    settle_and_check "f. write failure on the server"
fi

log "g. venue clock 5 min ahead (simulated with curl)"
NOWMS=$(ab_date now ms)
SENT=$((NOWMS + 300000))
python3 -I "$WIRE" frames "$T/g.bin" '{'"$AB_PROTO_JSON"',"version":"'$VER'","spool":"skewtest","from":1,"sentAt":'$SENT'}' \
    '{"seq":1,"at":'$((SENT - 120000))',"kind":"heartbeat","responding":true,"screenshots":true}' 'json:{"app":{"fps":1}}'
R=$(curl -s -w ' %{http_code}' -X POST "$URL/api/v/skew/records" -H "Authorization: Bearer $STOKEN" \
    -H "Content-Type: $FRAMES" --data-binary @"$T/g.bin")
echo "  reply: $R"
AT=$(jq -r .at "$DATA"/apps/skew/heartbeat-*.jsonl)
GOT=$(ab_date iso-epoch "$AT")
DIFF=$(( (NOWMS / 1000 - 120) - GOT )); DIFF=${DIFF#-}
SK=$(curl -s "$URL/api/apps" | jq -r '.[] | select(.id=="skew") | .clockSkewSec')
echo "  stored at $AT (expected about 2 min before now, off by ${DIFF}s); clockSkewSec $SK"
if [ "$DIFF" -le 2 ] && [ "$SK" -ge 295 ] && [ "$SK" -le 305 ]; then
    result PASS "g. skewed clock: time corrected, skew reported"
else
    result FAIL "g. skewed clock (off ${DIFF}s, skew $SK)"
fi

# The remaining venues get their own copy of the app (an identity is kept
# per app binary) and run one at a time.
kill -TERM "$START_PID"; ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
rm -f "$T/app.pid"
mkdir -p "$T/app2" "$T/app3"
cp "$T/app/smokeapp" "$T/app2/smokeapp"; cp "$T/app/smokeapp" "$T/app3/smokeapp"

log "h. spool cap: 4-day-old and oversized segments are thinned"
CLOG=$T/cap-logs
CLOG_FOLDER=$(ab_log_folder "$CLOG" "$T/app2/smokeapp")
ab_log_folder_mark "$CLOG_FOLDER" "$URL" "$CTOKEN" || exit 1
mkdir -p "$CLOG_FOLDER/spool"
python3 -I - "$CLOG_FOLDER/spool" <<'PY'
import json, os, sys, time
d = sys.argv[1]
now = int(time.time() * 1000)
# "reserved" just past the last row: numbering goes on in the newest segment
# (no seqs skipped), so that segment stays as the newest one.
json.dump({"id": "captest", "acked": 0, "reserved": 301}, open(os.path.join(d, "spool.json"), "w"))
def seg(first, n, at, blob):
    name = os.path.join(d, "rec-%016d.jsonl" % first)
    with open(name, "w") as f:
        for s in range(first, first + n):
            if blob and s % 10 == 0:
                open(os.path.join(d, "img-%d.jpg" % s), "wb").write(b"\xff" * 200000)
                f.write(json.dumps({"seq": s, "at": at, "kind": "thumb", "bytes": 200000}) + "\n")
            else:
                f.write(json.dumps({"seq": s, "at": at, "kind": "heartbeat", "data": {"app": {"old": True}}}) + "\n")
    os.utime(name, (at / 1000, at / 1000))
seg(1, 100, now - 4 * 86400000, False)      # older than --spool-keep 3
seg(101, 100, now - 3600000, True)          # 2 MB of images: over --spool-max-mb 1
seg(201, 100, now - 600000, False)          # recent, small
PY
# Sent to the real server: the cap applies at startup, before anything goes out.
"$BIN" start -p "$T/app2/smokeapp" --server "$URL" --token "$CTOKEN" \
    --no-screenshots --watchdog-timeout 0 --port "$SECOND_MCP_PORT" --log-dir "$CLOG" \
    --spool-max-mb 1 >> "$T/cap.log" 2>&1 &
CAP_PID=$!; ab_track_pid "$CAP_PID"
ab_wait_until 30 test -f "$DATA/apps/capapp/recpos.json" \
    || result FAIL "h. capapp server position never appeared within 30 s"
kill -TERM $CAP_PID; ab_wait_or_fail $CAP_PID 20; wait $CAP_PID 2>/dev/null
a=$(app_pid); [ -n "$a" ] && ab_kill_pid KILL "$a" 2>/dev/null; rm -f "$T/app.pid"
LEFT=$(ls "$CLOG_FOLDER/spool" | tr '\n' ' ')
echo "  left: $LEFT"
grep -h 'spool over its cap' "$CLOG_FOLDER"/anchorbolt-*.log | sed 's/^/  venue: /'
HAVE=$(cat "$DATA/apps/capapp/recpos.json" 2>/dev/null)
echo "  server: $HAVE"
if [[ "$HAVE" == *'"have":[[1,'* && "$LEFT" != *rec-0000000000000001.jsonl* && "$LEFT" != *rec-0000000000000101.jsonl* &&
      "$LEFT" == *rec-0000000000000201.jsonl* && "$LEFT" != *img-* ]] &&
   grep -q 'dropped 200 records' "$CLOG_FOLDER"/anchorbolt-*.log; then
    result PASS "h. spool cap drops the oldest (age and size)"
else
    result FAIL "h. spool cap"
fi

log "i. the venue wire by hand: versions, JSON errors, frames, mixed records, unknown kinds; a server without /api/v"
FF=0
expect() {  # $1 = description, $2 = got, $3 = regex
    if [[ "$2" =~ $3 ]]; then echo "  ok   $1: ${2:0:300}"; else echo "  FAIL $1: ${2:0:600} (want /$3/)"; FF=$((FF + 1)); fi
}
NOWMS=$(ab_date now ms)
# $1 = body file; the reply body and the status
post_frames() {
    curl -s -w ' %{http_code}' -X POST "$URL/api/v/skew/records" -H "Authorization: Bearer $STOKEN" \
        -H "Content-Type: $FRAMES" --data-binary @"$1"
}
post_json() {  # $1 = path under /api/v/, $2 = JSON body
    curl -s -w ' %{http_code}' -X POST "$URL/api/v/$1" -H "Authorization: Bearer $STOKEN" \
        -H 'Content-Type: application/json' -d "$2"
}
# A records request whose batch header is $1 (one heartbeat after it).
batch_with() {
    python3 -I "$WIRE" frames "$T/i.bin" "$1" '{"seq":9,"at":'$NOWMS',"kind":"heartbeat"}' 'json:{"app":{}}'
    post_frames "$T/i.bin"
}
# The error shape (Proto.h): ok false, code, message, three protocol fields
# and the server's version. $1 = reply (body + status), $2 = code, $3 = status.
err_shape() {
    local body=${1% *} st=${1##* }
    [ "$st" = "$3" ] && jq -e --arg c "$2" --arg v "$VER" --arg p "$AB_PROTO_MAX" --arg lo "$AB_PROTO_MIN" --arg hi "$AB_PROTO_MAX" \
        '.ok == false and .error == $c and .proto == $p and .protoMin == $lo and .protoMax == $hi and .version == $v and (.message | type == "string" and length > 0)
         and (keys == ["error", "message", "ok", "proto", "protoMax", "protoMin", "version"] or has("pos") or has("spool"))' <<<"$body" >/dev/null &&
        echo "$st $(jq -r .message <<<"$body")"
}

# The paths of before /api/v are gone: 404, whatever the body.
for p in /api/records/skew /api/thumb/skew /api/image/skew/cam /api/log/skew /api/control/skew \
         /api/liveframe/skew /api/pair /api/whoami /api/heartbeat /api/alert/skew; do
    expect "old venue path $p" "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$URL$p" \
        -H "Authorization: Bearer $STOKEN" -H 'Content-Type: application/json' -d '{'"$AB_PROTO_JSON"',"version":"'$VER'"}')" '^404$'
done

# Versions: range validation and version independence on all six endpoints.
# A separate identity leaves the record/log fixtures below untouched.
PTOKEN=$("$SBIN" token agent new protoranges --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
if python3 -I "$(dirname "$0")/proto-wire-check.py" "$URL" protoranges "$PTOKEN" "$VER" "$T/serve.log"; then
    expect "protocol ranges on every endpoint" yes '^yes$'
else
    expect "protocol ranges on every endpoint" no '^yes$'
fi

# Live keeps the frame and crop and ignores items after them.
post_live() {
    curl -s -w ' %{http_code}' -X POST "$URL/api/v/skew/live" -H "Authorization: Bearer $STOKEN" \
        -H "Content-Type: $FRAMES" --data-binary @"$T/live.bin"
}
LIVEHDR='{'"$AB_PROTO_JSON"',"version":"'$VER'","run":"r1","uptime":1,"ack":[]}'
printf '\xff\xd8live\xff\xd9' > "$T/live.jpg"
python3 -I "$WIRE" frames "$T/live.bin" "$LIVEHDR" \
    '{"frame":1,"at":'$NOWMS',"step":0}' "@$T/live.jpg" \
    '{"crop":{"x":0,"y":0,"w":1,"h":1,"sourceWidth":1,"sourceHeight":1}}' "@$T/live.jpg" \
    '{"extra":1}' 'text:ignored' '{"extra":2}' 'text:ignored too'
expect "live with five items" "$(post_live)" ' 200$'
python3 -I "$WIRE" frames "$T/live.bin" "$LIVEHDR" 'not JSON' "@$T/live.jpg"
expect "live frame header not JSON" "$(err_shape "$(post_live)" bad_request 400)" '^400 malformed frames: '
python3 -I "$WIRE" frames "$T/live.bin" "$LIVEHDR" \
    '{"frame":2,"at":'$NOWMS',"step":"wrong"}' "@$T/live.jpg"
expect "live with a string step" "$(post_live)" ' 200$'

# Other errors, all in the same JSON shape.
# Prepare a readable framed body even though authorization rejects it first.
python3 -I "$WIRE" frames "$T/i.bin" '{'"$AB_PROTO_JSON"',"version":"'$VER'","spool":"skewtest","from":1,"sentAt":'$NOWMS'}'
expect "unauthorized" "$(err_shape "$(curl -s -w ' %{http_code}' -X POST "$URL/api/v/skew/records" \
    -H "Authorization: Bearer tc-nope" -H "Content-Type: $FRAMES" --data-binary @"$T/i.bin")" unauthorized 401)" '^401 '
expect "records as JSON: wrong content type" "$(err_shape "$(curl -s -w ' %{http_code}' -X POST "$URL/api/v/skew/records" \
    -H "Authorization: Bearer $STOKEN" -H 'Content-Type: application/json' -d '{}')" unsupported_media_type 415)" "^415 .*$FRAMES"
expect "control as text: wrong content type" "$(err_shape "$(curl -s -w ' %{http_code}' -X POST "$URL/api/v/skew/control" \
    -H "Authorization: Bearer $STOKEN" -H 'Content-Type: text/plain' -d '{}')" unsupported_media_type 415)" "^415 "
expect "control without a run" "$(err_shape "$(post_json skew/control '{'"$AB_PROTO_JSON"',"version":"'$VER'"}')" bad_request 400)" '^400 .*run id'
expect "log: unknown source" "$(err_shape "$(post_json skew/log '{'"$AB_PROTO_JSON"',"version":"'$VER'","src":"gpu","file":"app-x.log","end":1,"lines":["x"],"prev":null}')" unknown_log_source 400)" '^400 '
expect "an unknown venue path" "$(err_shape "$(post_json skew/nothing '{}')" not_found 404)" '^404 '
head -c $((16 * 1024 * 1024 + 10)) /dev/zero > "$T/big.bin"
expect "a body over the 16 MiB cap (httplib's 413, our shape)" "$(err_shape "$(post_frames "$T/big.bin")" too_large 413)" '^413 '
rm -f "$T/big.bin"

# Malformed frames: 400 bad_request, and serve keeps running.
malformed() {  # $1 = description, rest = abwire raw pieces
    local d=$1; shift
    python3 -I "$WIRE" raw "$T/bad.bin" "$@"
    expect "malformed: $d" "$(err_shape "$(post_frames "$T/bad.bin")" bad_request 400)" '^400 malformed frames: '
}
HDR='{'"$AB_PROTO_JSON"',"version":"'$VER'","spool":"skewtest","from":1,"sentAt":'$NOWMS'}'
malformed "empty body"
malformed "two bytes" hex:0001
malformed "header length past the end" u32:500 "text:$HDR"
malformed "header length 0" u32:0 u32:0
malformed "header not JSON" u32:5 text:hello u32:0
malformed "truncated body length" u32:${#HDR} "text:$HDR" hex:0000
malformed "body length past the end" u32:${#HDR} "text:$HDR" u32:0 u32:2 text:{} u32:99 text:short
malformed "a record header that is an array" u32:${#HDR} "text:$HDR" u32:0 u32:2 'text:[]' u32:0
expect "serve still up after the malformed frames" "$(curl -s -o /dev/null -w '%{http_code}' "$URL/")" '^200$'
# A batch header that is not UTF-8 is not a JSON object either.
python3 -I "$WIRE" raw "$T/bad.bin" u32:11 hex:7b227370223a22fffe227d u32:0
expect "batch header not UTF-8" "$(err_shape "$(post_frames "$T/bad.bin")" bad_request 400)" '^400 '
expect "the batch header needs spool and sentAt" "$(err_shape "$(batch_with '{'"$AB_PROTO_JSON"',"version":"'$VER'","from":1}')" bad_request 400)" '^400 '
expect "recpos.json still valid JSON" \
    "$(python3 -I -c 'import json, sys; json.load(open(sys.argv[1], encoding="utf-8")); print("ok")' \
        "$DATA/apps/skew/recpos.json" 2>&1)" '^ok$'

# Dedup by (spool, seq): seq 1 is held (g), 3 is new.
python3 -I "$WIRE" frames "$T/i.bin" "$HDR" \
    '{"seq":1,"at":'$NOWMS',"kind":"heartbeat"}' 'json:{"app":{}}' '{"seq":3,"at":'$NOWMS',"kind":"heartbeat"}' 'json:{"app":{}}'
expect "dedup by seq" "$(post_frames "$T/i.bin")" '^\{"ahead":\[\[3,3\]\],"ok":true,'"$PROTO_REPLY"',"seq":1,"spool":"skewtest"\} 200$'
expect "rows for skew" "$(cat "$DATA"/apps/skew/heartbeat-*.jsonl | ab_count)" '^2$'

# JSON records and images mixed in one request: two heartbeats, an event, a
# thumbnail and two named status images, one new spool.
printf '\xff\xd8mixed thumb\xff\xd9' > "$T/m-thumb.jpg"
printf '\xff\xd8mixed cam one\xff\xd9' > "$T/m-cam1.jpg"
printf '\xff\xd8mixed cam two\xff\xd9' > "$T/m-cam2.jpg"
python3 -I "$WIRE" frames "$T/mix.bin" '{'"$AB_PROTO_JSON"',"version":"'$VER'","spool":"mixtest","from":1,"sentAt":'$NOWMS'}' \
    '{"seq":1,"at":'$NOWMS',"kind":"heartbeat","responding":true,"screenshots":true}' 'json:{"app":{"mark":"mix-hb-1"}}' \
    '{"seq":2,"at":'$NOWMS',"kind":"thumb"}' "@$T/m-thumb.jpg" \
    '{"seq":3,"at":'$NOWMS',"kind":"event","event":"up"}' 'json:{"text":"mix event"}' \
    '{"seq":4,"at":'$NOWMS',"kind":"image","name":"cam1"}' "@$T/m-cam1.jpg" \
    '{"seq":5,"at":'$NOWMS',"kind":"image","name":"cam2"}' "@$T/m-cam2.jpg" \
    '{"seq":6,"at":'$NOWMS',"kind":"heartbeat","responding":true,"screenshots":true}' 'json:{"app":{"mark":"mix-hb-6"}}'
expect "mixed request" "$(post_frames "$T/mix.bin")" '^\{"ahead":\[\],"ok":true,'"$PROTO_REPLY"',"seq":6,"spool":"mixtest"\} 200$'
same() { cmp -s "$1" "$2" && echo same || echo differs; }
expect "mixed: heartbeat rows 1 and 6" \
    "$(jq -c 'select(.health.app.mark) | [.seq, .health.app.mark]' "$DATA"/apps/skew/heartbeat-*.jsonl | tr '\n' ' ')" \
    '^\[1,"mix-hb-1"\] \[6,"mix-hb-6"\] $'
expect "mixed: event row 3" "$(jq -c 'select(.text == "mix event") | [.seq, .event]' "$DATA"/apps/skew/alert-*.jsonl)" '^\[3,"up"\]$'
expect "mixed: the thumbnail" "$(same "$T/m-thumb.jpg" "$(ls "$DATA"/apps/skew/thumbs/*.jpg | tail -1)")" '^same$'
expect "mixed: status image cam1" "$(same "$T/m-cam1.jpg" "$(ls "$DATA"/apps/skew/images/cam1/*.jpg | tail -1)")" '^same$'
expect "mixed: status image cam2" "$(same "$T/m-cam2.jpg" "$(ls "$DATA"/apps/skew/images/cam2/*.jpg | tail -1)")" '^same$'
expect "mixed: the dashboard has both images" \
    "$(curl -s "$URL/api/apps" | jq -c '.[] | select(.id == "skew") | .images | keys')" '^\["cam1","cam2"\]$'
expect "mixed: GET /api/image serves cam2" \
    "$(curl -s "$URL/api/image/skew/cam2" -o "$T/got.jpg" -w '%{http_code}'; echo " $(same "$T/m-cam2.jpg" "$T/got.jpg")")" '^200 same$'

# A heartbeat that carries a remote desktop report inside its body (a row an
# older venue build spooled): the server drops it at the top level and under
# venue, so it is in neither /api/apps nor the history. An app of its own:
# a new spool would reset skew's.
RTOKEN=$("$SBIN" token agent new rdstrip --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
RDMS=$(ab_date now ms)
python3 -I "$WIRE" frames "$T/rd.bin" '{'"$AB_PROTO_JSON"',"version":"'$VER'","spool":"rdstrip","from":1,"sentAt":'$RDMS'}' \
    '{"seq":1,"at":'$RDMS',"kind":"heartbeat","responding":true,"screenshots":true}' \
    'json:{"remoteDesktop":[{"tool":"x","id":"111222333"}],"app":{"mark":"rd-strip"},"venue":{"remoteDesktop":[{"tool":"x","id":"444555666"}]}}'
expect "heartbeat with a remote desktop report" \
    "$(curl -s -w ' %{http_code}' -X POST "$URL/api/v/rdstrip/records" -H "Authorization: Bearer $RTOKEN" \
        -H "Content-Type: $FRAMES" --data-binary @"$T/rd.bin")" '"ok":true.* 200$'
expect "remote desktop report not in /api/apps health" \
    "$(curl -s "$URL/api/apps" | jq -c '.[] | select(.id == "rdstrip") | .health | [.app.mark, has("remoteDesktop"), (.venue | has("remoteDesktop"))]')" \
    '^\["rd-strip",false,false\]$'
expect "remote desktop report not in the history" \
    "$(echo "$(curl -s "$URL/api/history/rdstrip" | jq -c '[.[] | select(.health.app.mark == "rd-strip")] | length')" \
            "$(curl -s "$URL/api/history/rdstrip" | grep -c -e 111222333 -e 444555666)")" \
    '^1 0$'

# Thumbnail timing in /api/apps (app "pace", by hand, sentAt = at so the
# server's own arrival time counts): thumbAgeSec after the first thumbnail,
# thumbEverySec once two arrived; a duplicate frame (not stored again)
# resets the age all the same.
PTOKEN=$("$SBIN" token agent new pace --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
P_BEFORE=(); P_AFTER=()
post_thumb() {  # $1 = seq, $2 = JPEG file; retain stamps in the calling shell.
    local now=$(ab_date now ms)
    python3 -I "$WIRE" frames "$T/p.bin" '{'"$AB_PROTO_JSON"',"version":"'$VER'","spool":"pacetest","from":1,"sentAt":'$now'}' \
        '{"seq":'$1',"at":'$now',"kind":"thumb"}' "@$2"
    P_BEFORE[$1]=$(ab_date now ms)
    P_STATUS=$(curl -s -o /dev/null -w '%{http_code}' -X POST "$URL/api/v/pace/records" -H "Authorization: Bearer $PTOKEN" \
        -H "Content-Type: $FRAMES" --data-binary @"$T/p.bin")
    P_AFTER[$1]=$(ab_date now ms)
}
pace() {
    P_READ=$(ab_date now ms)
    P=$(curl -s --max-time 2 "$URL/api/apps" | jq -c '.[] | select(.id == "pace") | {thumbAgeSec, thumbEverySec, thumbSeq}')
}
thumb_timing() {  # mode, label; bracket arrivals by the client post stamps.
    local measured
    measured=$(python3 -I - "$1" "$P" "$P_READ" \
        "${P_BEFORE[1]}" "${P_AFTER[1]}" "${P_BEFORE[2]:-0}" "${P_AFTER[2]:-0}" \
        "${P_BEFORE[3]:-0}" "${P_AFTER[3]:-0}" <<'PY'
import json, statistics, sys
mode = sys.argv[1]
try:
    row = json.loads(sys.argv[2])
    read, b1, a1, b2, a2, b3, a3 = [int(x) / 1000 for x in sys.argv[3:]]
    age, interval = row["thumbAgeSec"], row["thumbEverySec"]
    if mode == "grows":
        ok = age is not None and age >= 2
        detail = "age %s s, expected >= 2 s" % age
    else:
        before = {"first": b1, "interval": b2, "median": b3}[mode]
        age_max = read - before + 0.5
        ok = age is not None and 0 <= age <= age_max
        detail = "age %s s, allowed 0..%.3f s" % (age, age_max)
        if mode == "first":
            ok = ok and interval is None and row["thumbSeq"] == 1
            detail += "; interval %s, expected none; seq %s, expected 1" % (interval, row["thumbSeq"])
        else:
            lows, highs = [b2 - a1], [a2 - b1]
            if mode == "median":
                lows.append(b3 - a2); highs.append(a3 - b2)
                ok = ok and row["thumbSeq"] == 2
                detail += "; seq %s, expected 2" % row["thumbSeq"]
            low = statistics.median(lows) - 0.5
            high = statistics.median(highs) + 0.5
            ok = ok and interval is not None and low <= interval <= high
            detail += "; gaps %s s; %s %s s, allowed %.3f..%.3f s" % (
                ", ".join("%.3f..%.3f" % pair for pair in zip(lows, highs)),
                mode, interval, low, high)
    print("yes" if ok else "no", detail)
except (ValueError, KeyError, TypeError) as e:
    print("no invalid thumbnail timing:", e)
PY
)
    expect "$2 (${measured#* })" "${measured%% *}: $P" '^yes:'
}
printf '\xff\xd8pace one\xff\xd9' > "$T/p1.jpg"
printf '\xff\xd8pace two\xff\xd9' > "$T/p2.jpg"
post_thumb 1 "$T/p1.jpg"
expect "thumb timing: first thumbnail" "$P_STATUS" '^200$'
pace
thumb_timing first "thumb timing: age after one thumbnail, no interval yet"
sleep 1
post_thumb 2 "$T/p2.jpg"
pace
thumb_timing interval "thumb timing: the interval after two"
sleep 2
pace
thumb_timing grows "thumb timing: the age grows"
NTH=$(ls "$DATA"/apps/pace/thumbs | ab_count)
post_thumb 3 "$T/p2.jpg"
pace
thumb_timing median "thumb timing: a duplicate frame resets the age, the picture stays (seq 2)"
expect "thumb timing: the duplicate is not stored again" "$(ls "$DATA"/apps/pace/thumbs | ab_count)" "^$NTH\$"
expect "thumb timing: named images do not count" \
    "$(curl -s "$URL/api/apps" | jq -c '.[] | select(.id == "skew") | [has("thumbAgeSec"), has("thumbEverySec")]')" \
    '^\[true,false\]$'

# Cache-Control: no-store on API replies, errors included; the dashboard
# page keeps no-cache.
cc() { curl -s -o /dev/null -D - "$@" | tr -d '\r' | grep -i '^cache-control:' | cut -d' ' -f2-; }
expect "Cache-Control on /api/apps" "$(cc "$URL/api/apps")" '^no-store$'
expect "Cache-Control on a 404 under /api/" "$(cc "$URL/api/nothing-here")" '^no-store$'
expect "Cache-Control on a venue error (401)" "$(cc -X POST "$URL/api/v/skew/records" -H "Authorization: Bearer tc-nope" \
    -H "Content-Type: $FRAMES" --data-binary @"$T/p.bin")" '^no-store$'
expect "Cache-Control on a thumbnail" "$(cc "$URL/api/thumb/pace")" '^no-store$'
expect "Cache-Control on the dashboard page (unchanged)" "$(cc "$URL/")" '^no-cache$'

# Limits: an image over 4 MiB is refused by seq (settled); more than 500
# records in one request is too_large.
head -c $((4 * 1024 * 1024 + 1)) /dev/zero > "$T/huge.jpg"
python3 -I "$WIRE" frames "$T/i.bin" '{'"$AB_PROTO_JSON"',"version":"'$VER'","spool":"mixtest","from":1,"sentAt":'$NOWMS'}' \
    '{"seq":7,"at":'$NOWMS',"kind":"thumb"}' "@$T/huge.jpg"
expect "an image over 4 MiB is refused" "$(post_frames "$T/i.bin")" '"refused":\[7\].*"seq":7.* 200$'
rm -f "$T/huge.jpg"
python3 -I - "$T/i.bin" "$VER" "$NOWMS" "$(dirname "$WIRE")" <<'PY'
import sys; sys.dont_write_bytecode = True; sys.path.insert(0, sys.argv[4])
from abwire import frame, proto_fields
items = [({**proto_fields(), "version": sys.argv[2], "spool": "mixtest", "from": 1, "sentAt": int(sys.argv[3])}, b"")]
items += [({"seq": 100 + i, "at": int(sys.argv[3]), "kind": "heartbeat"}, b'{"app":{}}') for i in range(501)]
open(sys.argv[1], "wb").write(frame(items))
PY
expect "501 records in one request" "$(err_shape "$(post_frames "$T/i.bin")" too_large 413)" '^413 '

# A kind this server does not know: stored as an opaque file, shown to the
# dashboard as unknown, never notified (even when it looks like an alert).
N0=$(ab_count < "$T/notify.jsonl")
printf 'opaque\x00future bytes' > "$T/future.bin"
python3 -I "$WIRE" frames "$T/i.bin" '{'"$AB_PROTO_JSON"',"version":"'$VER'","spool":"mixtest","from":1,"sentAt":'$NOWMS'}' \
    '{"seq":8,"at":'$NOWMS',"kind":"future-kind","event":"alert"}' "@$T/future.bin" \
    '{"seq":9,"at":'$NOWMS',"kind":"future-kind","event":"alert"}' 'json:{"text":"unknown kind must not notify"}'
expect "unknown kind accepted" "$(post_frames "$T/i.bin")" '"ok":true,'"$PROTO_REPLY"',"seq":9,.* 200$'
expect "unknown kind: stored as files" "$(ls "$DATA"/apps/skew/other/future-kind/ | ab_count)" '^2$'
expect "unknown kind: the bytes as sent" \
    "$(same "$T/future.bin" "$(ls "$DATA"/apps/skew/other/future-kind/*-8.bin)")" '^same$'
expect "unknown kind: the dashboard sees it as unknown" \
    "$(curl -s "$URL/api/apps" | jq -c '.[] | select(.id == "skew") | .unknown["future-kind"].count')" '^2$'
expect "unknown kind: not in the event list" \
    "$(curl -s "$URL/api/alert/skew" | grep -c 'unknown kind must not notify')" '^0$'
sleep 3
expect "unknown kind: not notified" \
    "$(( $(ab_count < "$T/notify.jsonl") - N0 )) $(grep -c 'must not notify' "$T/notify.jsonl")" '^0 0$'
expect "serve still up" "$(curl -s -o /dev/null -w '%{http_code}' "$URL/")" '^200$'

# The per-app caps count what one request adds: 40 new image names when
# the app has 2 (cap 32), 20 new unknown kinds when it has 1 (cap 16).
python3 -I - "$T/i.bin" "$VER" "$NOWMS" "$(dirname "$WIRE")" <<'PY'
import sys; sys.dont_write_bytecode = True; sys.path.insert(0, sys.argv[4])
from abwire import frame, proto_fields
now = int(sys.argv[3])
items = [({**proto_fields(), "version": sys.argv[2], "spool": "mixtest", "from": 1, "sentAt": now}, b"")]
items += [({"seq": 20 + i, "at": now, "kind": "image", "name": "n%02d" % i}, b"\xff\xd8img %d\xff\xd9" % i) for i in range(40)]
items += [({"seq": 60 + i, "at": now, "kind": "k%02d" % i}, b"x") for i in range(20)]
open(sys.argv[1], "wb").write(frame(items))
PY
CAPS=$(post_frames "$T/i.bin")
expect "caps within one request: 10 names and 5 kinds refused" \
    "$(jq -c '.refused | length' <<<"${CAPS% *}")" '^15$'
expect "caps within one request: 32 image names, 16 unknown kinds" \
    "$(curl -s "$URL/api/apps" | jq -c '.[] | select(.id == "skew") | [(.images | length), (.unknown | length)]')" '^\[32,16\]$'

# A server without /api/v (an older serve, or not a fleet server): a stub
# that answers 404 to everything except whoami (so start gets its id). The
# venue says it once, in those words, and keeps its records spooled.
cat > "$T/stub.py" <<'EOF'
import http.server, json, os, sys
whoami = sys.argv[2] == "whoami"
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        self.rfile.read(int(self.headers.get("Content-Length", 0)))
        if whoami and self.path == "/api/v/whoami":
            b = json.dumps({"ok": True, "proto": os.environ['AB_PROTO'],
                            "protoMin": os.environ['AB_PROTO_MIN'],
                            "protoMax": os.environ['AB_PROTO_MAX'], "app": "capapp"}).encode()
            self.send_response(200); self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(b))); self.end_headers()
            self.wfile.write(b); return
        self.send_response(404); self.send_header("Content-Length", "0"); self.end_headers()
http.server.HTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
EOF
python3 -I "$T/stub.py" "$DEAD_PORT" whoami &
STUB_PID=$!; ab_track_pid "$STUB_PID"
sleep 1
"$BIN" start -p "$T/app3/smokeapp" --server "http://127.0.0.1:$DEAD_PORT" --token "$CTOKEN" \
    --no-screenshots --watchdog-timeout 0 --port "$SECOND_MCP_PORT" --log-dir "$T/old-logs" \
    >> "$T/old.log" 2>&1 &
OLD_PID=$!; ab_track_pid "$OLD_PID"
OLD_FOLDER=$(ab_log_folder "$T/old-logs" "$T/app3/smokeapp")
old_spooled() {  # the refusal is logged and a heartbeat is spooled
    grep -q 'the fleet server does not take this venue' "$T/old.log" &&
        cat "$OLD_FOLDER"/spool/rec-*.jsonl 2>/dev/null | grep -q '"kind":"heartbeat"'
}
ab_wait_until 30 old_spooled \
    || result FAIL "i. no /api/v: no refusal logged and heartbeat spooled within 30 s"
kill -TERM $OLD_PID; ab_wait_or_fail $OLD_PID 20; wait $OLD_PID 2>/dev/null
a=$(app_pid); [ -n "$a" ] && ab_kill_pid KILL "$a" 2>/dev/null; rm -f "$T/app.pid"
kill $STUB_PID; ab_wait_or_fail $STUB_PID 20; wait $STUB_PID 2>/dev/null; STUB_PID=
L=$(grep -c 'the fleet server does not take this venue' "$T/old.log")
grep -h 'the fleet server does not take this venue' "$T/old.log" | head -1 | sed 's/^/  venue: /'
expect "no /api/v: said once" "$L" '^1$'
expect "no /api/v: in those words" \
    "$(grep -h 'the fleet server does not take this venue' "$T/old.log" | head -1)" \
    'HTTP 404\): this server has no /api/v venue endpoints: it runs an older AnchorBolt, or --server is not a fleet server'
expect "no /api/v: the records stay spooled (heartbeats in the spool, nothing confirmed)" \
    "$(cat "$OLD_FOLDER"/spool/rec-*.jsonl 2>/dev/null | grep -c '"kind":"heartbeat"') $(jq .acked "$OLD_FOLDER/spool/spool.json")" \
    '^[1-9][0-9]* 0$'
# Without whoami either: supervision continues, says why once and keeps records.
python3 -I "$T/stub.py" "$DEAD_PORT" none &
STUB_PID=$!; ab_track_pid "$STUB_PID"
sleep 1
mkdir -p "$T/app4"; cp "$T/app/smokeapp" "$T/app4/smokeapp"
ANCHORBOLT_TEST_WHOAMI_SEC=2 "$BIN" start -p "$T/app4/smokeapp" --server "http://127.0.0.1:$DEAD_PORT" --token "$CTOKEN" \
    --no-screenshots --watchdog-timeout 0 --port "$SECOND_MCP_PORT" --log-dir "$T/old-logs2" \
    > "$T/old2.log" 2>&1 &
OLD_PID=$!; ab_track_pid "$OLD_PID"
OLD2_FOLDER=$(ab_log_folder "$T/old-logs2" "$T/app4/smokeapp")
old2_waiting() {
    kill -0 "$OLD_PID" 2>/dev/null &&
        grep -q 'no app id from the fleet server yet: whoami failed (HTTP 404)' "$T/old2.log" &&
        cat "$OLD2_FOLDER"/spool/rec-*.jsonl 2>/dev/null | grep -q '"kind":"heartbeat"'
}
if ab_wait_until 30 old2_waiting; then
    result PASS 'i. no whoami: start stays up, says why and spools a heartbeat'
else
    result FAIL 'i. no whoami: missing waiting reason, live supervisor or spooled heartbeat'
fi
kill -TERM "$OLD_PID"; ab_wait_or_fail "$OLD_PID" 20; wait "$OLD_PID" 2>/dev/null
RC=$?
a=$(app_pid); [ -n "$a" ] && ab_kill_pid KILL "$a" 2>/dev/null; rm -f "$T/app.pid"
kill $STUB_PID; ab_wait_or_fail $STUB_PID 20; wait $STUB_PID 2>/dev/null; STUB_PID=
expect 'no whoami: stopped cleanly' "$RC" '^0$'
expect 'no whoami: waiting reason said once' \
    "$(grep -c 'no app id from the fleet server yet:' "$T/old2.log")" '^1$'
expect 'no whoami: reason identifies missing venue endpoints' \
    "$(grep 'no app id from the fleet server yet:' "$T/old2.log")" \
    'whoami failed \(HTTP 404\): this server has no /api/v venue endpoints.*the app runs, records and logs are kept here, asking again'
expect 'no whoami: records stay spooled and unconfirmed' \
    "$(cat "$OLD2_FOLDER"/spool/rec-*.jsonl 2>/dev/null | grep -c '"kind":"heartbeat"') $(jq .acked "$OLD2_FOLDER/spool/spool.json")" \
    '^[1-9][0-9]* 0$'

# Empty image omissions settle without files or names; other fields are ignored.
OTOKEN=$("$SBIN" token agent new omitted --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
python3 -I "$WIRE" frames "$T/omitted.bin" '{'"$AB_PROTO_JSON"',"version":"'$VER'","spool":"omitted","from":1,"sentAt":'$NOWMS'}' \
    '{"seq":1,"at":'$NOWMS',"kind":"thumb","omitted":"too_large","size":1572864}' - \
    '{"seq":2,"at":'$NOWMS',"kind":"image","name":"absent","omitted":"unknown","size":1572864}' - \
    '{"seq":3,"at":'$NOWMS',"kind":"image","name":"present","omitted":"too_large","size":1572864}' "@$T/m-cam1.jpg"
OMITTED_REPLY=$(curl -s -w ' %{http_code}' -H "Authorization: Bearer $OTOKEN" \
    -H 'Content-Type: application/vnd.anchorbolt.frames' --data-binary "@$T/omitted.bin" "$URL/api/v/omitted/records")
expect "omitted and unknown empty images settled and refused" "$OMITTED_REPLY" '"refused":\[1,2\].*"seq":3.* 200$'
expect "only known empty omission counted, only nonempty name created" \
    "$(curl -s "$URL/api/apps" | jq -c '.[] | select(.id == "omitted") | [.settled, (.images | keys)]')" \
    '^\[\{"from":0,"gone":0,"omitted":1,"ranges":1\},\["present"\]\]$'
expect "omitted thumb has no file" "$(find "$DATA/apps/omitted/thumbs" -name '*.jpg' 2>/dev/null | ab_count)" '^0$'
expect "omitted produces one aggregate line" \
    "$(grep -c "'omitted': the venue did not deliver 1 image(s), too large for the path to this server (largest 1572864 bytes)" "$T/serve.log")" '^1$'
expect "unknown omission still reports empty image" \
    "$(grep -c "record 2 .*from 'omitted' refused: empty image" "$T/serve.log")" '^1$'
expect "known omission has no per-record empty-image line" \
    "$(grep -c "record 1 .*from 'omitted' refused: empty image" "$T/serve.log")" '^0$'
[ $FF -eq 0 ] && result PASS "i. the venue wire by hand" || result FAIL "i. the venue wire by hand ($FF)"


log "j. behind a proxy with a 1 MiB body limit, every thumbnail 1.5 MiB: heartbeats and events go on, the images wait"
FF=0
BTOKEN=$("$SBIN" token agent new big --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
# Like nginx's default client_max_body_size: a body over 1 MiB gets 413 (an
# HTML page); the rest is passed on. The limit is read from $T/limit (bytes)
# on every request when that file exists (l lowers it while running).
cat > "$T/limit.py" <<'EOF'
import http.client, http.server, sys
listen, target, limitf = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
def limit():
    try:
        return int(open(limitf).read().strip())
    except Exception:
        return 1024 * 1024
class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def do_POST(self):
        n = int(self.headers.get("Content-Length", 0))
        body = self.rfile.read(n)
        if n > limit():
            b = b"<html><body><h1>413 Request Entity Too Large</h1></body></html>"
            self.send_response(413); self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", str(len(b))); self.end_headers(); self.wfile.write(b)
            return
        c = http.client.HTTPConnection("127.0.0.1", target, timeout=30)
        hd = {k: v for k, v in self.headers.items() if k.lower() not in ("host", "connection")}
        c.request("POST", self.path, body, hd)
        r = c.getresponse(); data = r.read()
        self.send_response(r.status)
        for k, v in r.getheaders():
            if k.lower() not in ("connection", "keep-alive", "transfer-encoding", "content-length"):
                self.send_header(k, v)
        self.send_header("Content-Length", str(len(data))); self.end_headers(); self.wfile.write(data)
        c.close()
http.server.ThreadingHTTPServer(("127.0.0.1", listen), H).serve_forever()
EOF
python3 -I "$T/limit.py" "$LIMIT_PORT" "$PORT" "$T/limit" &
LIMIT_PID=$!; ab_track_pid "$LIMIT_PID"
sleep 1
mkdir -p "$T/app5"; cp "$T/app/smokeapp" "$T/app5/smokeapp"
touch "$T/bigshot"
BLOG=$T/big-logs
BLOG_FOLDER=$(ab_log_folder "$BLOG" "$T/app5/smokeapp")
big_rows() { cat "$DATA"/apps/big/heartbeat-*.jsonl 2>/dev/null | ab_count; }
big_rows_at_least() { BIG_ROWS=$(big_rows); [ "$BIG_ROWS" -ge "$1" ]; }
app_fresh() {  # app id; keep the successful age sample for the assertion.
    AGE=$(curl -s --max-time 2 "$URL/api/apps" | jq -r --arg id "$1" '.[] | select(.id == $id) | .ageSec | floor')
    [[ "$AGE" =~ ^[0-5]$ ]]
}
big_alert_arrived() {
    BIG_ALERTS=$(cat "$DATA"/apps/big/alert-*.jsonl 2>/dev/null | grep -c 'smoke alert BIG')
    [ "$BIG_ALERTS" -ge 1 ]
}
"$BIN" start -p "$T/app5/smokeapp" --server "http://127.0.0.1:$LIMIT_PORT" --token "$BTOKEN" \
    --thumb-interval 2 --watchdog-timeout 3 --port "$SECOND_MCP_PORT" --log-dir "$BLOG" \
    >> "$T/big.log" 2>&1 &
BIG_PID=$!; ab_track_pid "$BIG_PID"
ab_wait_until 90 big_rows_at_least 5 \
    || result FAIL "j. fewer than 5 heartbeats arrived within 90 s ($BIG_ROWS rows)"
H1=$BIG_ROWS
echo "smoke alert BIG" > "$T/alert"
ab_wait_until 90 big_rows_at_least "$((H1 + 5))" \
    || result FAIL "j. five more heartbeats did not arrive within 90 s ($H1 -> $BIG_ROWS rows)"
H2=$BIG_ROWS
ab_wait_until 30 app_fresh big \
    || result FAIL "j. no heartbeat age sample <= 5 s within 30 s (last ${AGE:-missing})"
expect "heartbeats keep arriving ($H1 -> $H2 rows, last ${AGE}s ago)" \
    "$([ "$H1" -ge 5 ] && [ "$H2" -ge $((H1 + 5)) ] && [ "${AGE:-99}" -le 5 ] && echo yes)" '^yes$'
ab_wait_until 30 big_alert_arrived \
    || result FAIL "j. the BIG alert never arrived within 30 s"
expect "the event arrives" "$BIG_ALERTS" '^1$'
expect "no thumbnail got through" "$(ls "$DATA"/apps/big/thumbs 2>/dev/null | ab_count)" '^0$'
SAID=$(grep -c 'on its own as too large (HTTP 413' "$T/big.log")
BIGIMG=$(find "$BLOG_FOLDER/spool" -name 'img-*.jpg' -size +1024k | ab_count)
expect "the thumbnails stay in the spool (over 1 MiB each)" "$BIGIMG" '^[1-9][0-9]*$'
grep -h 'on its own as too large' "$T/big.log" | head -1 | sed 's/^/  venue: /'
expect "the venue says it, at most once per record ($SAID lines, $BIGIMG held)" \
    "$([ "$SAID" -ge 1 ] && [ "$SAID" -le "$BIGIMG" ] && echo yes)" '^yes$'
kill -TERM $BIG_PID; ab_wait_or_fail $BIG_PID 20; wait $BIG_PID 2>/dev/null
a=$(app_pid); [ -n "$a" ] && ab_kill_pid KILL "$a" 2>/dev/null; rm -f "$T/app.pid"
# The same address with room for them (another one would be another log
# folder): the held thumbnails arrive, none was dropped (the spool keeps its
# newest segment and its images either way).
rm -f "$T/bigshot"
echo $((8 * 1024 * 1024)) > "$T/limit"
"$BIN" start -p "$T/app5/smokeapp" --server "http://127.0.0.1:$LIMIT_PORT" --token "$BTOKEN" \
    --thumb-interval 0 --watchdog-timeout 3 --port "$SECOND_MCP_PORT" --log-dir "$BLOG" \
    >> "$T/big.log" 2>&1 &
BIG_PID=$!; ab_track_pid "$BIG_PID"
big_thumbs() { find "$DATA"/apps/big/thumbs -name '*.jpg' -size +1024k 2>/dev/null | ab_count; }
for _ in $(seq 60); do [ "$(big_thumbs)" -ge "$BIGIMG" ] && break; sleep 1; done
GOT=$(big_thumbs)
expect "without the limit every held thumbnail arrives ($GOT stored, $BIGIMG were held)" \
    "$([ "$GOT" -ge "$BIGIMG" ] && echo yes)" '^yes$'
kill -TERM $BIG_PID; ab_wait_or_fail $BIG_PID 20; wait $BIG_PID 2>/dev/null
a=$(app_pid); [ -n "$a" ] && ab_kill_pid KILL "$a" 2>/dev/null; rm -f "$T/app.pid"
rm -f "$T/limit"
[ $FF -eq 0 ] && result PASS "j. one record too large for a proxy does not hold up the others" \
              || result FAIL "j. one record too large for a proxy does not hold up the others ($FF)"

log "k. the same proxy, the big image at the head of an old backlog with records behind it"
FF=0
# A spool from half an hour ago (outside the 10 min live window, so it goes
# as backlog): heartbeats 1-4, a 1.5 MiB thumbnail 5, heartbeats 6-40. The
# venue's live heartbeats go through meanwhile (their own cap), so the
# backlog's cap keeps halving until 5 goes alone and is held.
KTOKEN=$("$SBIN" token agent new back --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
KLOG=$T/back-logs
KLOG_FOLDER=$(ab_log_folder "$KLOG" "$T/app6/smokeapp")
ab_log_folder_mark "$KLOG_FOLDER" "http://127.0.0.1:$LIMIT_PORT" "$KTOKEN" || exit 1
mkdir -p "$KLOG_FOLDER/spool"
python3 -I - "$KLOG_FOLDER/spool" <<'PY'
import json, os, sys, time
d = sys.argv[1]
at = int(time.time() * 1000) - 30 * 60 * 1000
json.dump({"id": "backtest", "acked": 0}, open(os.path.join(d, "spool.json"), "w"))
name = os.path.join(d, "rec-%016d.jsonl" % 1)
with open(name, "w") as f:
    for s in range(1, 41):
        if s == 5:
            open(os.path.join(d, "img-5.jpg"), "wb").write(b"\xff\xd8" + b"\0" * (1536 * 1024) + b"\xff\xd9")
            f.write(json.dumps({"seq": s, "at": at + s, "kind": "thumb", "bytes": 1536 * 1024 + 4}) + "\n")
        else:
            f.write(json.dumps({"seq": s, "at": at + s, "kind": "heartbeat", "data": {"app": {"backlog": s}}}) + "\n")
os.utime(name, (at / 1000, at / 1000))
PY
mkdir -p "$T/app6"; cp "$T/app/smokeapp" "$T/app6/smokeapp"
"$BIN" start -p "$T/app6/smokeapp" --server "http://127.0.0.1:$LIMIT_PORT" --token "$KTOKEN" \
    --thumb-interval 0 --watchdog-timeout 3 --port "$SECOND_MCP_PORT" --log-dir "$KLOG" \
    >> "$T/back.log" 2>&1 &
K_PID=$!; ab_track_pid "$K_PID"
back_rows() { jq -r 'select(.health.app.backlog) | .seq' "$DATA"/apps/back/heartbeat-*.jsonl 2>/dev/null | sort -n | tr '\n' ' '; }
WANT="1 2 3 4 $(seq 6 40 | tr '\n' ' ')"
back_delivered() { BACK_ROWS=$(back_rows); [ "$BACK_ROWS" = "$WANT" ]; }
ab_wait_until 180 back_delivered \
    || result FAIL "k. backlog seqs 1-4, 6-40 did not arrive within 180 s"
expect "the records behind the big one reach the server (1-4, 6-40)" "$BACK_ROWS" "^${WANT}\$"
expect "the big one is not on the server" "$(ls "$DATA"/apps/back/thumbs 2>/dev/null | ab_count)" '^0$'
# The rows can be on the server just before the venue logs the refusal.
K_SAID='server refused record 5 (thumb, .*on its own as too large (HTTP 413'
ab_wait_until 30 grep -q "$K_SAID" "$T/back.log" \
    || result FAIL "k. the venue did not log the refused record 5 within 30 s"
expect "the big one is held, said once" "$(grep -c "$K_SAID" "$T/back.log")" '^1$'
sleep 2
expect "2 s later it is still said once" "$(grep -c "$K_SAID" "$T/back.log")" '^1$'
expect "the big one stays in the spool" "$(find "$KLOG_FOLDER/spool" -name 'img-5.jpg' -size +1024k | ab_count)" '^1$'
ab_wait_until 30 app_fresh back \
    || result FAIL "k. no live heartbeat age sample <= 5 s within 30 s (last ${AGE:-missing})"
expect "live heartbeats keep arriving" "$AGE" '^[0-5]$'
kill -TERM $K_PID; ab_wait_or_fail $K_PID 20; wait $K_PID 2>/dev/null
a=$(app_pid); [ -n "$a" ] && ab_kill_pid KILL "$a" 2>/dev/null; rm -f "$T/app.pid"
[ $FF -eq 0 ] && result PASS "k. a big record at the backlog's head is held, the backlog behind it goes on" \
              || result FAIL "k. a big record at the backlog's head is held, the backlog behind it goes on ($FF)"

log "l. the proxy's limit is lowered while 1.5 MiB thumbnails flow: after one minute's wait they are held, heartbeats go on"
FF=0
# 8 MiB first: the big thumbnails go through, so the venue has seen 1.5 MiB
# requests taken. Then 1 MiB: a thumbnail alone is refused though bigger ones
# went through before; the venue waits a minute once, forgets that measure,
# and holds the thumbnail on the next try while the heartbeats go on.
LTOKEN=$("$SBIN" token agent new lower --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
echo $((8 * 1024 * 1024)) > "$T/limit"
touch "$T/bigshot"
mkdir -p "$T/app7"; cp "$T/app/smokeapp" "$T/app7/smokeapp"
"$BIN" start -p "$T/app7/smokeapp" --server "http://127.0.0.1:$LIMIT_PORT" --token "$LTOKEN" \
    --thumb-interval 2 --watchdog-timeout 3 --port "$SECOND_MCP_PORT" --log-dir "$T/lower-logs" \
    >> "$T/lower.log" 2>&1 &
L_PID=$!; ab_track_pid "$L_PID"
low_thumbs() { find "$DATA"/apps/lower/thumbs -name '*.jpg' -size +1024k 2>/dev/null | ab_count; }
low_thumbs_arrived() { LOW_THUMBS=$(low_thumbs); [ "$LOW_THUMBS" -ge 2 ]; }
ab_wait_until 90 low_thumbs_arrived \
    || result FAIL "l. fewer than two big thumbnails arrived under 8 MiB within 90 s"
expect "under 8 MiB the big thumbnails arrive" "$LOW_THUMBS" '^([2-9]|[1-9][0-9]+)$'
echo $((1024 * 1024)) > "$T/limit"
ab_wait_until 240 grep -q 'on its own as too large (HTTP 413' "$T/lower.log" \
    || result FAIL "l. the venue never held the big thumbnail within 240 s"
grep -h 'though it took none or ones at least this big' "$T/lower.log" | head -1 | sed 's/^/  venue: /'
grep -h 'on its own as too large' "$T/lower.log" | head -1 | sed 's/^/  venue: /'
expect "after the wait a thumbnail is held" "$(grep -c 'on its own as too large (HTTP 413' "$T/lower.log")" '^[1-9][0-9]*$'
ab_wait_until 60 app_fresh lower \
    || result FAIL "l. no heartbeat age sample <= 5 s within 60 s (last ${AGE:-missing})"
expect "heartbeats keep arriving after that (last ${AGE}s ago)" "$AGE" '^[0-5]$'
kill -TERM $L_PID; ab_wait_or_fail $L_PID 20; wait $L_PID 2>/dev/null
a=$(app_pid); [ -n "$a" ] && ab_kill_pid KILL "$a" 2>/dev/null; rm -f "$T/app.pid"
rm -f "$T/bigshot" "$T/limit"
kill $LIMIT_PID; ab_wait_or_fail $LIMIT_PID 20; wait $LIMIT_PID 2>/dev/null; LIMIT_PID=
[ $FF -eq 0 ] && result PASS "l. a lowered proxy limit: the measure is taken again, the big record held" \
              || result FAIL "l. a lowered proxy limit: the measure is taken again, the big record held ($FF)"

log "q. oversize images give up without delaying heartbeats, survive restart, and recover"
FF=0
QCASE=$T/oversize
QFOLDER=$(ab_log_folder "$QCASE/logs" "$QCASE/app/smokeapp")
mkdir -p "$QCASE/app"
cp "$T/app/smokeapp" "$QCASE/app/smokeapp"
QTOKEN=$("$SBIN" token agent new oversize --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
echo $((1024 * 1024)) > "$T/limit"
touch "$T/bigshot"
python3 -I "$T/limit.py" "$LIMIT_PORT" "$PORT" "$T/limit" &
LIMIT_PID=$!; ab_track_pid "$LIMIT_PID"
sleep 1
cat > "$QCASE/check.py" <<'PY'
import datetime, hashlib, json, os, pathlib, sys, time, urllib.request
mode, root, data, url = sys.argv[1:5]
root, data = pathlib.Path(root), pathlib.Path(data)
folder = pathlib.Path(sys.argv[5])
spool = folder / 'spool'
app = 'oversize-cap' if mode.startswith('cap') else 'oversize'
server = data / 'apps' / app

def rows(path):
    try:
        raw = path.read_bytes()
    except FileNotFoundError:
        return []
    return [json.loads(line) for line in raw.splitlines(keepends=True) if line.endswith(b'\n')]

def events(text):
    return [r for p in server.glob('alert-*.jsonl') for r in rows(p) if r.get('text', '').startswith(text)]

def state():
    with urllib.request.urlopen(url + '/api/apps', timeout=3) as response:
        return next(a for a in json.load(response) if a['id'] == app)

def images():
    return sorted((spool / 'undelivered').glob('*.jpg'))

def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def healthy():
    samples = rows(root / 'observed.jsonl')
    # An image waits 20 s (the test hour) and for its last try, one comes every
    # 1 s: about two dozen are held at a time; 96 leaves room for slow polls.
    sizes = [r['ranges'] for r in samples if 'ranges' in r and r['phase'] in ('initial', 'resumed')]
    assert sizes and max(sizes) <= 96, sizes
    for phase in ('initial', 'resumed'):
        stamps = [r['arrival'] for r in samples if r.get('phase') == phase and 'seq' in r]
        if len(stamps) > 1:
            assert max(b - a for a, b in zip(stamps, stamps[1:])) <= 15, (phase, stamps)
    assert any('seq' in r and r['phase'] == 'initial' for r in samples)
    phase = (root / 'phase').read_text().strip()
    if phase in ('initial', 'resumed'):
        stamps = [r['arrival'] for r in samples if r.get('phase') == phase and 'seq' in r]
        assert stamps and time.time() - stamps[-1] <= 15, (phase, stamps)

if mode == 'watch':
    seen = set()
    next_api = 0
    while not (root / 'stop-watch').exists():
        phase = (root / 'phase').read_text().strip()
        now = time.monotonic()
        new = []
        for p in server.glob('heartbeat-*.jsonl'):
            for row in rows(p):
                if row['seq'] not in seen:
                    seen.add(row['seq'])
                    new.append(dict(phase=phase, seq=row['seq'], arrival=time.time()))   # read by another process
        if now >= next_api:
            next_api = now + 1
            try:
                settled = state().get('settled', {})
                new.append(dict(phase=phase, ranges=settled.get('ranges', 1), omitted=settled.get('omitted', 0)))
            except (OSError, StopIteration, ValueError):
                pass
        with (root / 'observed.jsonl').open('a') as out:
            for row in new:
                out.write(json.dumps(row) + '\n')
        time.sleep(0.25)
    sys.exit(0)

alerts = events('images are not reaching the server: ')
notes = events('images are reaching the server again')
if mode in ('cap', 'cap-again'):
    assert len(alerts) == 1 and alerts[0]['event'] == 'alert', alerts
    text = alerts[0]['text']
    assert text.startswith('images are not reaching the server: 1.5 MB is larger than the path accepts (largest request taken: '), text
    assert text.endswith('The spool limit is removing them before they are given up, so no file is kept'), text
    assert not notes and not list((server / 'thumbs').glob('*.jpg'))
    beats = [r for p in server.glob('heartbeat-*.jsonl') for r in rows(p)]
    assert len(beats) >= 2
    stamps = sorted(datetime.datetime.strptime(r['at'], '%Y-%m-%dT%H:%M:%S').timestamp() for r in beats)
    assert time.time() - stamps[-1] <= 15 and max(b - a for a, b in zip(stamps, stamps[1:])) <= 15, stamps
    latest = max(r['seq'] for r in beats)
    if mode == 'cap':
        (root / 'heartbeat.txt').write_text(str(latest))
    else:
        assert latest > int((root / 'heartbeat.txt').read_text()), latest
elif mode == 'blocked':
    kept = images()
    assert len(kept) + len(list(spool.glob('img-*.jpg'))) > 64
    assert len(kept) >= 65 and state()['settled']['omitted'] >= 65
    assert len(alerts) == 1 and alerts[0]['event'] == 'alert', alerts
    text = alerts[0]['text']
    assert text.startswith('images are not reaching the server: 1.5 MB is larger than the path accepts (largest request taken: '), text
    assert '); check the body limit of the proxy in front of it' in text, text
    assert not list((server / 'thumbs').glob('*.jpg'))
    assert all(p.stat().st_size == 1536 * 1024 for p in kept)
    seqs = [int(p.stem.rsplit('-', 1)[1]) for p in kept]
    pos = json.loads((server / 'recpos.json').read_text())
    assert pos['have'][0][0] == 1 and pos['have'][0][1] >= min(seqs), pos
    healthy()
elif mode == 'age':
    old = list(spool.glob('rec-*.jsonl'))
    assert old
    kept = {p.name: digest(p) for p in images()}
    assert kept
    (root / 'before.json').write_text(json.dumps(dict(segments=[p.name for p in old], kept=kept)))
    for p in old:
        os.utime(p, (time.time() - 3605, time.time() - 3605))
elif mode in ('restarted', 'recovered', 'again'):
    before = json.loads((root / 'before.json').read_text())
    assert not any((spool / name).exists() for name in before['segments'])
    for name, value in before['kept'].items():
        p = spool / 'undelivered' / name
        assert p.stat().st_size == 1536 * 1024 and digest(p) == value, p
    if mode == 'restarted':
        assert len(alerts) == 1 and not notes
        cursor = json.loads((folder / 'push-cursor.json').read_text())
        assert cursor['oversize']['size'] == 1536 * 1024, cursor
        held = list(spool.glob('img-*.jpg'))
        assert held
        (root / 'held.json').write_text(json.dumps([digest(p) for p in held]))
        healthy()
    elif mode == 'recovered':
        assert len(alerts) == 1 and len(notes) == 1 and notes[0]['event'] == 'note'
        received = {digest(p) for p in (server / 'thumbs').glob('*.jpg')}
        held = set(json.loads((root / 'held.json').read_text()))
        given_up = {digest(p) for p in images()}
        # A probe can reach its give-up deadline while the limit file changes.
        assert held - given_up <= received and held & received
        assert not given_up & received
        cursor = json.loads((folder / 'push-cursor.json').read_text())
        assert 'oversize' not in cursor, cursor
        healthy()
    else:
        assert len(alerts) == 2 and all(r['event'] == 'alert' for r in alerts), alerts
        assert len(notes) == 1
else:
    raise AssertionError(mode)
PY
q_check() { python3 -I "$QCASE/check.py" "$1" "$QCASE" "$DATA" "$URL" "$QFOLDER"; }
q_start() {
    ANCHORBOLT_TEST_OVERSIZE_SEC=20 "$BIN" start -p "$QCASE/app/smokeapp" \
        --server "http://127.0.0.1:$LIMIT_PORT" --token "$QTOKEN" \
        --thumb-interval 1 --watchdog-timeout 3 --port "$SECOND_MCP_PORT" --log-dir "$QCASE/logs" \
        >> "$QCASE/venue.log" 2>&1 &
    Q_PID=$!; ab_track_pid "$Q_PID"
}
q_stop() {
    kill -TERM "$Q_PID"; ab_wait_or_fail "$Q_PID" 20; wait "$Q_PID" 2>/dev/null
    a=$(app_pid); [ -n "$a" ] && ab_kill_pid KILL "$a" 2>/dev/null; rm -f "$T/app.pid"
}
q_expect() {
    if ab_wait_until "$1" q_check "$2" > "$QCASE/check.out" 2>&1; then
        result PASS "q. $3"
    else
        cat "$QCASE/check.out"
        FF=$((FF + 1)); result FAIL "q. $3 (see $QCASE)"
    fi
}
echo initial > "$QCASE/phase"
q_check watch > "$QCASE/watch.log" 2>&1 &
Q_WATCH=$!; ab_track_pid "$Q_WATCH"
q_start
# 65 images at 1 s each, plus the 20 s before the first is given up.
q_expect 180 blocked "over 64 images kept and omitted, one alert, heartbeats within 15 s and at most 96 settled ranges"
echo stopped > "$QCASE/phase"
q_stop
q_check age || { FF=$((FF + 1)); result FAIL "q. snapshot and age segment"; }
echo resumed > "$QCASE/phase"
q_start
q_expect 180 restarted "restart keeps one alert and undelivered JPEGs after their segment is removed"
echo recovered > "$QCASE/phase"
echo $((8 * 1024 * 1024)) > "$T/limit"
q_expect 120 recovered "held images arrive, one recovery note, omitted JPEGs stay only on disk"
# Restart after restoring the limit; l covers the lowered-limit pause.
echo recurrence > "$QCASE/phase"
echo $((1024 * 1024)) > "$T/limit"
q_stop
q_start
q_expect 90 again "a later recurrence alerts again"
q_stop
touch "$QCASE/stop-watch"
ab_wait_or_fail "$Q_WATCH" 10; wait "$Q_WATCH" 2>/dev/null

# The memory cap removes held images before the production give-up hour.
QCAP=$T/oversize-cap
mkdir -p "$QCAP/app"
cp "$T/app/smokeapp" "$QCAP/app/smokeapp"
QCAP_TOKEN=$("$SBIN" token agent new oversize-cap --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
q_cap_check() { python3 -I "$QCASE/check.py" "$1" "$QCAP" "$DATA" "$URL" "$QCAP/logs"; }
ANCHORBOLT_TEST_OVERSIZE_SEC=3600 "$BIN" start -p "$QCAP/app/smokeapp" \
    --server "http://127.0.0.1:$LIMIT_PORT" --token "$QCAP_TOKEN" \
    --thumb-interval 1 --watchdog-timeout 3 --port "$SECOND_MCP_PORT" --no-disk --spool-max-mb 6 \
    > "$QCAP/venue.log" 2>&1 &
Q_PID=$!; ab_track_pid "$Q_PID"
if ab_wait_until 60 q_cap_check cap > "$QCAP/check.out" 2>&1; then
    result PASS "q. spool cap alerts before give-up, no file is kept, heartbeats continue"
    sleep 10
    if q_cap_check cap-again > "$QCAP/check.out" 2>&1; then
        result PASS "q. spool cap still has one alert and newer heartbeats after 10 s"
    else
        cat "$QCAP/check.out"
        FF=$((FF + 1)); result FAIL "q. spool cap repeated alert or stopped heartbeats (see $QCAP)"
    fi
else
    cat "$QCAP/check.out"
    FF=$((FF + 1)); result FAIL "q. spool cap alert within 60 s (see $QCAP)"
fi
q_stop
rm -f "$T/bigshot" "$T/limit"
kill "$LIMIT_PID"; ab_wait_or_fail "$LIMIT_PID" 20; wait "$LIMIT_PID" 2>/dev/null; LIMIT_PID=
[ $FF -eq 0 ] && result PASS "q. oversize image lifecycle" || result FAIL "q. oversize image lifecycle ($FF)"

log "m. open mode answers only to its own names; venue endpoints and a server with operators are not affected"
FF=0
# $1 = Host header ("" = curl's own), rest = curl arguments; the status.
st() { local h=$1; shift; curl -s -o /dev/null -w '%{http_code}' ${h:+-H "Host: $h"} "$@"; }
MCP_INIT='{"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}'
mcp() { st "$1" -X POST "$URL/mcp" -H 'Content-Type: application/json' -d "$MCP_INIT"; }
for h in "" "localhost:$PORT" "LOCALHOST" "[::1]:$PORT" "$(hostname)"; do
    expect "open, Host '${h:-127.0.0.1:$PORT}': / /api/apps /mcp" \
        "$(st "$h" "$URL/") $(st "$h" "$URL/api/apps") $(mcp "$h")" '^200 200 200$'
done
for h in other.example "localhost.example.com:$PORT" "127.0.0.1.example.com" "2130706433"; do
    expect "open, Host '$h': / /api/apps /mcp refused" \
        "$(st "$h" "$URL/") $(st "$h" "$URL/api/apps") $(mcp "$h")" '^421 421 421$'
done
R=$(curl -s -D - -H 'Host: other.example' "$URL/api/apps" | tr -d '\r')
echo "$R" | sed -n '/^$/,$p' | sed '/^$/d; s/^/  reply: /'
expect "the refusal is plain text with the common headers" \
    "$(echo "$R" | grep -ci -e '^content-type: text/plain' -e '^cache-control: no-store' \
        -e '^content-security-policy: default-src' -e '^connection: close')" '^4$'
expect "the refusal names the ways in" "$R" 'IP address, localhost or this machine.s name.*--public-url <url>'
desc() { st "$1" -X POST "$URL/api/app/description" -H 'Content-Type: application/json' \
    -d '{"app":"skew","text":"'"$2"'"}'; }
skew_desc() { curl -s --max-time 2 "$URL/api/apps" | jq -r '.[] | select(.id == "skew") | .description'; }
expect "open, a description saved through 127.0.0.1" "$(desc "" "saved by address") $(skew_desc)" '^200 saved by address$'
expect "open, the same save with Host 'other.example' is refused, nothing changes" \
    "$(desc other.example "saved by name") $(skew_desc)" '^421 saved by address$'
expect "a refused name is logged once" \
    "$(grep -c "refused requests for Host 'other.example'" "$T/serve.log")" '^1$'
expect "venue whoami with another Host is answered" \
    "$(curl -s -w ' %{http_code}' -X POST "$URL/api/v/whoami" -H 'Host: other.example' \
        -H "Authorization: Bearer $STOKEN" -H 'Content-Type: application/json' \
        -d '{'"$AB_PROTO_JSON"',"version":"'$VER'"}')" '"ok":true.* 200$'
"$SBIN" token operator new hostcheck --role viewer --data "$DATA" > /dev/null
expect "with an operator, another Host gets the login's 401 (/ is the page: 200)" \
    "$(st other.example "$URL/") $(st other.example "$URL/api/apps") $(mcp other.example)" '^200 401 401$'
[ $FF -eq 0 ] && result PASS "m. Host names in open mode" || result FAIL "m. Host names in open mode ($FF)"

log "n. notification rate limits, pacing and queue collapse"
FF=0
CAP=$(grep -oE 'kQueueCap = [0-9]+' "$(cd "$(dirname "$0")/../.." && pwd)/common/Sink.cpp" | grep -oE '[0-9]+$')
if [ -z "$CAP" ]; then
    result FAIL "n. could not read kQueueCap from common/Sink.cpp"
else
# $1 = app, $2 = token, $3 = first seq, $4 = count, $5 = message prefix.
sink_events() {
    python3 -I - "$T/n.bin" "$VER" "$(dirname "$WIRE")" "$1" "$3" "$4" "$5" <<'PY'
import json, sys, time
sys.dont_write_bytecode = True; sys.path.insert(0, sys.argv[3])
from abwire import frame, proto_fields
now = time.time_ns() // 1000000
items = [({**proto_fields(), "version": sys.argv[2], "spool": sys.argv[4] + "test", "from": 1, "sentAt": now}, b"")]
for i in range(int(sys.argv[6])):
    items.append(({"seq": int(sys.argv[5]) + i, "at": now, "kind": "event", "event": "alert"},
                  json.dumps({"event": "alert", "text": sys.argv[7] + str(i + 1)}).encode()))
open(sys.argv[1], "wb").write(frame(items))
PY
    curl -s -w ' %{http_code}' -X POST "$URL/api/v/$1/records" -H "Authorization: Bearer $2" \
        -H "Content-Type: $FRAMES" --data-binary @"$T/n.bin"
}

log "n.1 two 429s keep all five events in order"
echo 2 > "$T/hook-429"
expect "rate-limit events accepted" "$(sink_events sinkburst "$SBTOKEN" 1 5 rl-)" '"seq":5.* 200$'
for _ in $(seq 60); do
    [ "$(jq -r 'select(.app == "sinkburst" and (.msg | test("^rl-[1-5]$"))) | .msg' "$T/notify.jsonl" | ab_count)" -ge 5 ] && break
    sleep 1
done
expect "rl-1..rl-5 delivered exactly once, in order" \
    "$(jq -r 'select(.app == "sinkburst" and (.msg | startswith("rl-"))) | .msg' "$T/notify.jsonl" | tr '\n' ' ')" \
    '^rl-1 rl-2 rl-3 rl-4 rl-5 $'
expect "rate limit logged once" "$(grep -c "sink '127.0.0.1' rate-limited (429)" "$T/serve.log")" '^1$'
expect "rate limit recovery logged once" "$(grep -c "sink '127.0.0.1' no longer rate-limited" "$T/serve.log")" '^1$'

log "n.2 two overflows collapse into one summary before the newest events"
NLOG0=$(ab_count < "$T/serve.log")
kill "$HOOK_PID"; ab_wait_or_fail "$HOOK_PID" 20; wait "$HOOK_PID" 2>/dev/null; HOOK_PID=
# A collapses once, then leaves nine events behind its summary. B fills
# that queue and collapses again, folding in the first summary, with four
# newest events left. Other apps may also notify during this section.
expect "burst A accepted" "$(sink_events sinkburst "$SBTOKEN" 6 "$((CAP + 10))" a-)" \
    "\"seq\":$((CAP + 15)).* 200$"
expect "burst B accepted" "$(sink_events sinkburst "$SBTOKEN" "$((CAP + 16))" "$((CAP - 5))" b-)" \
    "\"seq\":$((2 * CAP + 10)).* 200$"
sleep 3
expect "exactly two queue collapses logged in this section" \
    "$(tail -n +"$((NLOG0 + 1))" "$T/serve.log" | grep -c 'collapsed into one summary')" '^2$'
N0=$(ab_count < "$T/notify.jsonl")
python3 -I "$T/hook.py" "$HOOK_PORT" "$T/notify.jsonl" &
HOOK_PID=$!; ab_track_pid "$HOOK_PID"
LAST=$N0
QUIET=0
for _ in $(seq 60); do
    sleep 1
    N=$(ab_count < "$T/notify.jsonl")
    if [ "$N" -eq "$LAST" ]; then QUIET=$((QUIET + 1)); else QUIET=0; fi
    LAST=$N
    # Do not mistake the initial retry backoff for a settled queue.
    [ "$N" -gt "$N0" ] && [ "$QUIET" -ge 5 ] && break
done
expect "catcher received notifications and settled for five seconds" \
    "$([ "$LAST" -gt "$N0" ] && [ "$QUIET" -ge 5 ] && echo yes)" '^yes$'
R=$(python3 -I - "$T/notify.jsonl" "$N0" "$CAP" <<'PYTEST'
import json, re, sys
rows = [json.loads(line) for line in open(sys.argv[1]).readlines()[int(sys.argv[2]):]]
cap = int(sys.argv[3])
errors = []
def check(ok, what):
    if not ok: errors.append(what)
summaries = [(i, r) for i, r in enumerate(rows) if "were not sent" in r.get("msg", "")]
burst = [(i, r) for i, r in enumerate(rows) if re.fullmatch(r"b-\d+", r.get("msg", ""))]
check(len(summaries) == 1, "exactly one not-sent summary")
check(not any(re.fullmatch(r"a-\d+", r.get("msg", "")) for r in rows), "no A events delivered")
k = len(burst)
end = cap - 5
check(0 < k <= end and [r["msg"] for _, r in burst] == [f"b-{i}" for i in range(end - k + 1, end + 1)] and
      all(r.get("app") == "sinkburst" for _, r in burst), "newest contiguous B range in order")
for _, summary in summaries:
    print("  summary: " + summary["msg"], file=sys.stderr)
if len(summaries) == 1:
    index, summary = summaries[0]
    check(all(index < i for i, _ in burst), "summary precedes every B event")
    check(re.fullmatch(r"[0-9]+ notifications were not sent \(this sink's queue was full\): .*; see the event list",
                       summary["msg"]) is not None, "summary wording")
    count = re.search(r"(?:full\): |, )(\d+) alert(?:, |;)", summary["msg"])
    check(count is not None and int(count[1]) == (2 * cap + 5) - k, "summary alert count equals missing test events")
for r in rows:
    if "were not sent" not in r.get("msg", "") and not (
            r.get("app") == "sinkburst" and re.fullmatch(r"[ab]-\d+", r.get("msg", ""))):
        print("  non-test: " + json.dumps(r), file=sys.stderr)
print("; ".join(errors) if errors else "ok")
PYTEST
)
expect "overflow summary counts and delivery order" "$R" '^ok$'
[ $FF -eq 0 ] && result PASS "n. notification retries, pacing and queue collapse" \
              || result FAIL "n. notification retries, pacing and queue collapse ($FF)"
fi

log "o. unreadable registries: live cache, startup refusal, repair and first start"
FF=0
# Earlier sections may have registered operators. Use a real admin session.
O_OP=$("$SBIN" token operator new registrycheck --role admin --data "$DATA" | grep -o 'op-[0-9a-f]*' | head -1)
expect "registry admin login" \
    "$(curl -s --max-time 5 -o /dev/null -w '%{http_code}' -c "$T/o.cookies" \
        -H 'Content-Type: application/json' -d '{"token":"'"$O_OP"'"}' "$URL/api/login")" '^200$'
o_get() { curl -s --max-time 5 -b "$T/o.cookies" "$@"; }
o_health() { o_get "$URL/api/apps" | jq -cS '.[] | select(.id == "smoke") | .health'; }
o_ready() { o_health | jq -e '.app.now > 0 and .app.fps == 60'; }
# Line by line: serve may be appending a row right now.
o_seq() { cat "$DATA"/apps/smoke/heartbeat-*.jsonl | jq -nR '[inputs | fromjson? | .seq] | max // 0'; }
o_delivered() { [ "$(o_seq)" -gt "$O_SEQ" ] && o_ready; }
o_refuse() {  # data dir, expected text on the first error line; bound startup to five seconds
    local rc
    rc=$(python3 -I - "$SBIN" "$1" "$PORT" "$T/o-start.err" <<'PY'
import subprocess, sys
with open(sys.argv[4], "wb") as err:
    try:
        p = subprocess.run([sys.argv[1], "serve", "--data", sys.argv[2], "--port", sys.argv[3],
                            "--bind", "127.0.0.1", "--remote-desktop-links", "off"],
                           stdout=subprocess.DEVNULL, stderr=err, timeout=5)
        print(p.returncode)
    except subprocess.TimeoutExpired:
        print("timeout")
PY
)
    expect "refused startup exits 1 within five seconds" "$rc" '^1$'
    expect "startup names $2 and says not starting" \
        "$(grep -F "$2" "$T/o-start.err" | grep -c 'not starting')" '^1$'
}
O_ROSTER=$DATA/config/apps.json
O_HEALTH=$DATA/state/apps-health.json
cp "$O_ROSTER" "$T/o-roster.json"
for O_MODE in garbage permissions; do
    if [ "$O_MODE" = permissions ] && [ "$(id -u)" = 0 ]; then
        result SKIP "o. chmod 000 roster (root ignores permissions)"
        continue
    fi
    log "o. $O_MODE roster"
    start_venue
    ab_wait_until 45 o_ready || { result FAIL "o. venue health did not arrive"; exit 1; }
    # Ensure the initial health is on disk, even if the timer has not fired.
    stop_serve TERM
    start_serve
    o_health > "$T/o-health-before.json"
    cp "$O_HEALTH" "$T/o-state-before.json"
    expect "health exists in the API before $O_MODE" \
        "$(jq -r '.app.fps' "$T/o-health-before.json")" '^60$'
    expect "health exists on disk before $O_MODE" \
        "$(jq -r '.smoke.health.app.fps' "$T/o-state-before.json")" '^60$'
    O_LINES=$(wc -l < "$T/serve.log")
    if [ "$O_MODE" = garbage ]; then printf 'broken roster\n' > "$O_ROSTER"; else chmod 000 "$O_ROSTER"; fi
    expect "apps API stays available" \
        "$(o_get -o "$T/o-apps.json" -w '%{http_code}' "$URL/api/apps")" '^200$'
    expect "app keeps its health" \
        "$(jq -r '.[] | select(.id == "smoke") | .health.app.fps' "$T/o-apps.json")" '^60$'
    expect "admin agents answers from memory" \
        "$(o_get -o "$T/o-agents.json" -w '%{http_code}' "$URL/api/admin/agents")" '^200$'
    expect "admin agents still lists the app" "$(jq '[.[] | select(.id == "smoke")] | length' "$T/o-agents.json")" '^1$'
    O_SEQ=$(o_seq)
    ab_wait_until 30 o_delivered || result FAIL "o. venue records stopped with $O_MODE roster"
    # Stop the venue so the repaired server must restore health before any report.
    kill_venue_hard
    stop_serve TERM                    # final flush, instead of waiting 31 seconds
    expect "flushed health still has the app" "$(jq -r '.smoke.health.app.fps' "$O_HEALTH")" '^60$'
    expect "last flushed health is at least the initial health" \
        "$(jq -r --slurpfile before "$T/o-health-before.json" '.smoke.health.app.now >= $before[0].app.now' "$O_HEALTH")" '^true$'
    expect "unreadable roster is logged only a few times" \
        "$(tail -n +$((O_LINES + 1)) "$T/serve.log" | grep -Fc "$O_ROSTER")" '^[1-4]$'
    cp "$O_HEALTH" "$T/o-health-saved.json"
    o_refuse "$DATA" "$O_ROSTER"
    expect "refused startup leaves health byte-identical" "$(cmp -s "$O_HEALTH" "$T/o-health-saved.json"; echo $?)" '^0$'
    chmod 600 "$O_ROSTER"
    cp "$T/o-roster.json" "$O_ROSTER"
    start_serve
    o_health > "$T/o-health-repaired.json"
    expect "repair restores last health before the venue reports" \
        "$(jq -r --slurpfile got "$T/o-health-repaired.json" '.smoke.health == $got[0]' "$T/o-health-saved.json")" '^true$'
done

log "o. cached roster access expires, queued records survive repair"
stop_serve TERM
O_LINES=$(wc -l < "$T/serve.log")
ANCHORBOLT_TEST_ROSTER_LIMIT_SEC=8 start_serve
expect "startup warns about the roster test switch" \
    "$(tail -n +$((O_LINES + 1)) "$T/serve.log" | grep 'test switches' | grep -c 'ANCHORBOLT_TEST_ROSTER_LIMIT_SEC')" '^1$'
O_SEQ=$(o_seq)
start_venue
ab_wait_until 45 o_delivered || { result FAIL "o. venue records did not arrive"; exit 1; }
O_SEQ=$(o_seq)
printf 'broken roster\n' > "$O_ROSTER"
# A real venue batch must still arrive in the initial grace period.
ab_wait_until 6 o_delivered || result FAIL "o. no venue delivery during roster grace"
sleep 9
# Auth runs before decoding the body. Check the venue error envelope as well
# as HTTP status, so an accidental 401 cannot pass as a temporary refusal.
o_probe() {
    curl -s --max-time 5 -w ' %{http_code}' -X POST "$URL/api/v/smoke/records" \
        -H "Authorization: Bearer $TOKEN" -H "Content-Type: $FRAMES" -d ''
}
expect "expired roster returns 500 server_error, not 401" "$(err_shape "$(o_probe)" server_error 500)" '^500 '
expect "expired admin agents returns 500" \
    "$(o_get -o /dev/null -w '%{http_code}' "$URL/api/admin/agents")" '^500$'
O_SEQ=$(o_seq)
sleep 2
expect "venue records stop while roster access is expired" "$(o_seq)" "^$O_SEQ$"
expect "roster limit is logged once in this failure run" \
    "$(tail -n +$((O_LINES + 1)) "$T/serve.log" | grep -F "$O_ROSTER" | grep -c 'the app registry has been unreadable for more than 8 s: venue requests are refused until it can be read')" '^1$'
cp "$T/o-roster.json" "$O_ROSTER"
ab_wait_until 45 o_delivered || result FAIL "o. venue did not resume after roster repair"
settle_and_check "o. roster repair delivers every queued record"
expect "roster recovery is logged once" \
    "$(tail -n +$((O_LINES + 1)) "$T/serve.log" | grep -F "$O_ROSTER" | grep -c 'the app registry can be read again')" '^1$'
# Another failure run must expire independently; a readable revocation then
# changes the temporary server error to a definite invalid credential.
printf 'broken roster again\n' > "$O_ROSTER"
o_probe > /dev/null
sleep 9
expect "second roster failure returns 500" "$(err_shape "$(o_probe)" server_error 500)" '^500 '
expect "second failure run has its own single limit log" \
    "$(tail -n +$((O_LINES + 1)) "$T/serve.log" | grep -F "$O_ROSTER" | grep -c 'the app registry has been unreadable for more than 8 s:')" '^2$'
jq 'del(.smoke.token)' "$T/o-roster.json" > "$T/o-revoked.json"
mv "$T/o-revoked.json" "$O_ROSTER"
expect "repaired roster without the token returns 401" "$(err_shape "$(o_probe)" unauthorized 401)" '^401 '
O_SEQ=$(o_seq)
cp "$T/o-roster.json" "$O_ROSTER"
# A venue that saw the brief 401 retries credentials after 60 seconds.
ab_wait_until 90 o_delivered || result FAIL "o. venue did not resume after token restore"
settle_and_check "o. token restore delivers every queued record"
kill_venue_hard

stop_serve TERM                      # later scenarios use the normal limit
cp "$O_HEALTH" "$T/o-health-saved.json"
printf 'broken health\n' > "$O_HEALTH"
cp "$O_HEALTH" "$T/o-health-bad"
printf 'older unreadable health\n' > "$O_HEALTH.unreadable"
O_LINES=$(wc -l < "$T/serve.log")
start_serve
expect "bad health is renamed, replacing the older copy" \
    "$(cmp -s "$O_HEALTH.unreadable" "$T/o-health-bad"; echo $?)" '^0$'
expect "bad health has one warning naming the file" \
    "$(tail -n +$((O_LINES + 1)) "$T/serve.log" | grep -Fc "cannot read $O_HEALTH")" '^1$'
stop_serve TERM
cp "$T/o-health-saved.json" "$O_HEALTH"

O_DATA=$DATA
O_LOG=log-$(date +%Y-%m-%d).jsonl
o_command_refuse() {  # data dir, expected text, command and arguments
    local dir=$1 message=$2 rc
    shift 2
    rc=$(python3 -I - "$SBIN" "$dir" "$T/o-command.err" "$@" <<'PYCOMMAND'
import subprocess, sys
with open(sys.argv[3], "wb") as err:
    try:
        p = subprocess.run([sys.argv[1], *sys.argv[4:], "--data", sys.argv[2]],
                           stdout=subprocess.DEVNULL, stderr=err, timeout=5)
        print(p.returncode)
    except subprocess.TimeoutExpired:
        print("timeout")
PYCOMMAND
)
    expect "$* refuses within five seconds" "$rc" '^1$'
    expect "$* explains the layout problem" "$(grep -Fc "$message" "$T/o-command.err")" '^1$'
    expect "$* leaves the tree unchanged" \
        "$(diff -r "$dir-before" "$dir" >/dev/null; echo $?)" '^0$'
}
for O_CASE in flat mixed config-app marker; do
    DATA=$T/o-$O_CASE
    mkdir -p "$DATA"
    if [ "$O_CASE" = marker ]; then
        "$SBIN" token operator new migrationadmin --role admin --data "$DATA" > "$T/o-marker-operator.token"
        expect "operator created for unfinished migration" "$?" '^0$'
        O_MARKER_OPERATOR=$(grep -o 'op-[0-9a-f]*' "$T/o-marker-operator.token" | head -1)
        expect "unfinished migration has an operator token" "$(test -n "$O_MARKER_OPERATOR"; echo $?)" '^0$'
        mkdir -p "$DATA/state" "$DATA/apps"
        touch "$DATA/config/migrating"
        mkdir "$DATA/unfinished"
        printf '{"at":"%s","src":"app","text":"kept through migration"}\n' "$(date +%Y-%m-%dT%H:%M:%S)" > "$DATA/unfinished/$O_LOG"
        O_PROBLEM='has a migration of the layout before AnchorBolt 0.8.1 that did not finish: config/migrating'
    elif [ "$O_CASE" = config-app ]; then
        mkdir "$DATA/config"
        printf 'app log\n' > "$DATA/config/$O_LOG"
        O_PROBLEM="holds files of an app's folder"
    else
        [ "$O_CASE" = mixed ] && mkdir "$DATA/config"
        printf '{"smoke":"hash"}\n' > "$DATA/tokens.json"
        printf '{"smoke":"east"}\n' > "$DATA/groups.json"
        printf '{}\n' > "$DATA/operators.json"
        O_PROBLEM='has registry files of the layout before AnchorBolt 0.8.1'
    fi
    cp -R "$DATA" "$DATA-before"
    o_refuse "$DATA" "$O_PROBLEM"
    expect "$O_CASE startup leaves every file and directory unchanged" \
        "$(diff -r "$DATA-before" "$DATA" >/dev/null; echo $?)" '^0$'
    o_command_refuse "$DATA" "$O_PROBLEM" token list
    o_command_refuse "$DATA" "$O_PROBLEM" token agent new otheragent
    o_command_refuse "$DATA" "$O_PROBLEM" token operator revoke somebody
    o_command_refuse "$DATA" "$O_PROBLEM" approvals list
    o_command_refuse "$DATA" "$O_PROBLEM" approvals deny ap-test
done

DATA=$T/o-broken-operator
mkdir -p "$DATA/config"
if ln -s missing "$DATA/config/operators.json"; then
    o_refuse "$DATA" "cannot read $DATA/config/operators.json"
    expect "broken operator link remains unchanged" "$(readlink "$DATA/config/operators.json")" '^missing$'
else
    result SKIP "o. broken operator registry (symbolic links unavailable)"
fi

if [ -n "${ANCHORBOLT_SERVER_0_15_0:-}" ]; then
    DATA=$T/o-upgrade
    "$ANCHORBOLT_SERVER_0_15_0" token agent new upgraded --data "$DATA" > "$T/o-old-agent.token"
    expect "0.15.0 creates a flat agent" "$?" '^0$'
    "$ANCHORBOLT_SERVER_0_15_0" token operator new upgradeadmin --role admin --data "$DATA" > "$T/o-old-operator.token"
    expect "0.15.0 creates a flat operator" "$?" '^0$'
    O_OPERATOR=$(grep -o 'op-[0-9a-f]*' "$T/o-old-operator.token" | head -1)
    expect "0.15.0 provides an operator token" "$(test -n "$O_OPERATOR"; echo $?)" '^0$'
    printf '{"upgraded":"east"}\n' > "$DATA/groups.json"
    python3 -I - "$DATA/shares.json" <<'PYSHARE'
import hashlib, json, sys, time
with open(sys.argv[1], "w") as f:
    json.dump({hashlib.sha256(b"sh-upgrade-smoke").hexdigest():
               {"scope": ["east"], "created": time.strftime("%Y-%m-%d"), "expires": int(time.time()) + 3600}}, f)
PYSHARE
    mkdir "$DATA/upgraded"
    printf '{"at":"%s","src":"app","text":"kept through upgrade"}\n' "$(date +%Y-%m-%dT%H:%M:%S)" > "$DATA/upgraded/$O_LOG"
    cp -R "$DATA" "$DATA-before"
    o_refuse "$DATA" 'has registry files of the layout before AnchorBolt 0.8.1'
    expect "new serve leaves the 0.15.0 flat directory unchanged" \
        "$(diff -r "$DATA-before" "$DATA" >/dev/null; echo $?)" '^0$'
    O_SBIN=$SBIN
    SBIN=$ANCHORBOLT_SERVER_0_15_0
    start_serve
    stop_serve TERM
    SBIN=$O_SBIN
    start_serve
    expect "upgraded directory requires login" \
        "$(curl -s --max-time 5 -o /dev/null -w '%{http_code}' "$URL/api/apps")" '^401$'
    expect "original operator token logs in after upgrade" \
        "$(curl -s --max-time 5 -o /dev/null -w '%{http_code}' -c "$T/o-upgrade.cookies" \
            -H 'Content-Type: application/json' -d '{"token":"'"$O_OPERATOR"'"}' "$URL/api/login")" '^200$'
    expect "upgraded app retains its group" \
        "$(curl -s --max-time 5 -b "$T/o-upgrade.cookies" "$URL/api/apps" | jq -r '.[] | select(.id == "upgraded") | .group')" '^east$'
    expect "upgraded app retains its day file" \
        "$(cmp -s "$DATA-before/upgraded/$O_LOG" "$DATA/apps/upgraded/$O_LOG"; echo $?)" '^0$'
    expect "upgraded directory retains its shares" \
        "$(cmp -s "$DATA-before/shares.json" "$DATA/config/shares.json"; echo $?)" '^0$'
    stop_serve TERM

    DATA=$T/o-marker
    SBIN=$ANCHORBOLT_SERVER_0_15_0
    start_serve
    stop_serve TERM
    SBIN=$O_SBIN
    expect "0.15.0 removes the unfinished migration marker" "$(test ! -e "$DATA/config/migrating"; echo $?)" '^0$'
    expect "0.15.0 moves the remaining app folder" \
        "$(test ! -e "$DATA/unfinished" && cmp -s "$DATA-before/unfinished/$O_LOG" "$DATA/apps/unfinished/$O_LOG"; echo $?)" '^0$'
    start_serve
    expect "finished migration requires login" \
        "$(curl -s --max-time 5 -o /dev/null -w '%{http_code}' "$URL/api/apps")" '^401$'
    expect "original operator token logs in after finishing migration" \
        "$(curl -s --max-time 5 -o /dev/null -w '%{http_code}' \
            -H 'Content-Type: application/json' -d '{"token":"'"$O_MARKER_OPERATOR"'"}' "$URL/api/login")" '^200$'
    stop_serve TERM
else
    result SKIP "o. upgrade through 0.15.0 (set ANCHORBOLT_SERVER_0_15_0 to its server binary)"
fi
DATA=$T/o-empty
mkdir "$DATA"
start_serve
expect "empty data dir starts with an empty app list" "$(curl -s --max-time 5 "$URL/api/apps")" '^\[\]$'
stop_serve TERM
DATA=$O_DATA
start_serve
"$SBIN" token operator revoke registrycheck --data "$DATA" > /dev/null
[ $FF -eq 0 ] && result PASS "o. unreadable registries and recovery" \
              || result FAIL "o. unreadable registries and recovery ($FF)"


log "p. gone ranges and missing-record notes"
FF=0
stop_serve TERM
P_DATA=$DATA
DATA=$T/p-data
mkdir -p "$DATA"
P_TOKEN=$("$SBIN" token agent new gaps --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
P_OTHER=$("$SBIN" token agent new gapother --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
P_FIRST=$("$SBIN" token agent new gapfirst --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
P_RANGES=$("$SBIN" token agent new gapranges --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
P_LOADED=$("$SBIN" token agent new gaploaded --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
P_LIVE=$("$SBIN" token agent new gaplive --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
echo '[{"url": "http://127.0.0.1:'$HOOK_PORT'/hook"}]' > "$DATA/config/notify.json"
cat > "$T/p-gone.py" <<'PYGONE'
import collections
import json
import pathlib
import sys
import time
import urllib.error
import urllib.request

sys.dont_write_bytecode = True
mode, url, root, wire, version, token, other, first, ranges, loaded, live_folder = sys.argv[1:]
sys.path.insert(0, wire)
from abwire import frame, proto_fields
root = pathlib.Path(root)
spool = "gone-test"
plural = " are not counted as received here, and the venue does not send them any more"
notes = ["up to 7 records (2 ranges in seq 26..34)" + plural,
         "up to 2 records (seq 36..37)" + plural]


def get(path):
    with urllib.request.urlopen(url + path, timeout=5) as res:
        return json.load(res)


def post(seqs=(), header=None, app="gaps", credential=token, status=200, skipped=(), heartbeats=False):
    now = time.time_ns() // 1000000
    batch = {**proto_fields(), "version": version, "spool": spool, "sentAt": now}
    batch.update(header or {})
    items = [(batch, b"")]
    for seq in seqs:
        mark = f"gone-{app}-{seq}"
        h = {"seq": seq, "at": now, "kind": "heartbeat" if heartbeats or seq % 2 else "event"}
        if heartbeats or seq % 2:
            body = {"app": {"mark": mark}}
        else:
            h["event"] = "note"
            body = {"text": mark}
        items.append((h, json.dumps(body).encode()))
    for seq in skipped:
        items.append(({"seq": seq, "at": 0, "kind": "heartbeat"}, b"{}"))
    req = urllib.request.Request(url + f"/api/v/{app}/records", data=frame(items),
                                 headers={"Authorization": "Bearer " + credential,
                                          "Content-Type": "application/vnd.anchorbolt.frames"})
    try:
        response = urllib.request.urlopen(req, timeout=5)
    except urllib.error.HTTPError as e:
        response = e
    with response:
        body = json.load(response)
        assert response.code == status, (response.code, body, status)
    if status != 200:
        error = {400: "bad_request", 401: "unauthorized", 507: "storage_full"}[status]
        assert body["ok"] is False and body["error"] == error, body
        assert isinstance(body.get("message"), str) and body["message"], body
        assert body.get("version") == version, body
    else:
        assert body["ok"] is True, body
    return body


def position(seq, ahead=(), **kw):
    reply = post(**kw)
    assert reply["seq"] == seq and reply["ahead"] == list(ahead), reply
    assert reply["spool"] == kw.get("header", {}).get("spool", spool), reply


def rows(app, prefix):
    return [json.loads(line) for p in sorted((root / "apps" / app).glob(prefix + "-*.jsonl"))
            for line in p.read_text().splitlines()]


def snapshot(app="gaps"):
    return {p.name: p.read_bytes() for p in (root / "apps" / app).glob("recpos*.json")}


def content(app="gaps"):
    return {p.name: p.read_bytes() for p in (root / "apps" / app).glob("*-*.jsonl")}


def range_position(seq, ahead=(), **kw):
    position(seq, ahead, app="gapranges", credential=ranges, heartbeats=True, **kw)


def range_count(app, count):
    state = next(a for a in get("/api/apps") if a["id"] == app)
    assert state.get("settled", {}).get("ranges") == count, state


def range_rows(app, expected):
    actual = [r["seq"] for r in rows(app, "heartbeat")]
    assert collections.Counter(actual) == collections.Counter(expected), actual


def verify(expected, count, api_events=None, api_notes=None, settled=None):
    disk_hb = rows("gaps", "heartbeat")
    api_hb = []
    for day in sorted({r["at"][:10] for r in disk_hb}):
        api_hb += get("/api/history/gaps?date=" + day)
    disk_ev = rows("gaps", "alert")
    api_ev = get("/api/alert/gaps")["alerts"]
    # History reads the files; /api/alert is the current serve session's ring.
    if api_events is None:
        api_events = expected
    if api_notes is None:
        api_notes = notes[:count]
    for hb in (disk_hb, api_hb):
        actual = [r["health"]["app"]["mark"] for r in hb]
        assert collections.Counter(actual) == collections.Counter(f"gone-gaps-{s}" for s in expected if s % 2), actual
    for ev, seqs, wanted_notes in ((disk_ev, expected, notes[:count]), (api_ev, api_events, api_notes)):
        actual = [r["text"] for r in ev if r["text"].startswith("gone-gaps-")]
        assert collections.Counter(actual) == collections.Counter(f"gone-gaps-{s}" for s in seqs if s % 2 == 0), actual
        missing = [r for r in ev if "not counted as received here" in r["text"]]
        assert collections.Counter(r["text"] for r in missing) == collections.Counter(wanted_notes), missing
        assert all(r["event"] == "note" and r.get("origin") == "server" for r in missing), missing
    app = next(a for a in get("/api/apps") if a["id"] == "gaps")
    if settled is not None:
        settled = dict(settled, omitted=0)
    assert app["alerts"] == 0 and app.get("settled") == settled, app


base = [1, 2, 3, 10, 11, 12, 13, 14, 15]
held = base + [20, 22, 25]
if mode == "seed":
    position(1, [[3, 3]], seqs=[1, 3], app="gapother", credential=other)
    position(3, [[10, 12]], seqs=[1, 2, 3, 10, 11, 12])
    position(13, seqs=[13], header={"gone": [[4, 9]], "from": 1})
    position(15, seqs=[14, 15])
    verify(base, 0, settled={"from": 0, "gone": 6, "ranges": 1})
    before = snapshot()
    position(15, header={"gone": [[4, 9]]})
    assert snapshot() == before, "resend changed positions"
    position(15, [[20, 20], [22, 22], [25, 25]], seqs=[20, 22, 25])
    position(25, header={"gone": [[16, 24]]})
    before = snapshot()
    position(25, seqs=[20])
    position(25, header={"gone": [[16, 24]]})
    assert snapshot() == before, "held-record resend changed positions"
    verify(held, 0, settled={"from": 0, "gone": 13, "ranges": 1})
elif mode == "replay":
    position(25)
    before = snapshot()
    position(25, header={"gone": [[4, 9], [16, 24]]})
    assert snapshot() == before, "restarted declaration changed positions"
    verify(held, 0, [], [])
    # This declaration has no clean stop before the crash.
    position(10, seqs=[1, 10], header={"gone": [[2, 9]]}, app="gapfirst", credential=first)
elif mode == "recovered":
    # Refused as the first request after a start: the positions stay.
    post([3], {"spool": "replacement", "gone": [[4, 9]]}, status=400)
    position(25)
    position(10, app="gapfirst", credential=first)
    position(25, header={"gone": [[4, 9], [16, 24]]})
    verify(held, 0, [], [])
    malformed = [None, {}, "ranges", 3, [[1]], [[1, 2, 3]], [[1.5, 2]], [[-1, 2]],
                 [[0, 2]], [["1", 2]], [[4, 3]], [[4, 5], [2, 3]], [[2, 4], [4, 6]],
                 [[i, i] for i in range(1, 66)]]
    for gone in malformed:
        before, data = snapshot(), content()
        post([40], {"gone": gone}, status=400)
        assert snapshot() == before and content() == data, ("malformed changed files", gone)
        position(25)
        assert snapshot() == before, "probe changed positions"
    for header, seqs, skipped in [({"gone": [[4, 5]], "from": 4}, [40], []),
                                  ({"gone": [[3, 5]], "from": 4}, [40], []),
                                  ({"gone": [[39, 41]]}, [40], []),
                                  ({"gone": [[39, 41]]}, [], [40]),
                                  ({"gone": [[41, 42]]}, [40], []),
                                  ({"gone": [[25, 25]]}, [], []),
                                  ({"spool": "replacement", "gone": [[4, 9]]}, [3], [])]:
        before, data = snapshot(), content()
        post(seqs, header, skipped=skipped, status=400)
        assert snapshot() == before and content() == data, ("rule rejection changed files", header)
        position(25)
        assert snapshot() == before, "rejected batch changed position"
    before, data, other_before = snapshot(), content(), snapshot("gapother")
    post([40], {"gone": [[26, 30]]}, credential=other, status=401)
    assert snapshot() == before and content() == data and snapshot("gapother") == other_before
    position(1, [[3, 3]], app="gapother", credential=other)
    assert snapshot("gapother") == other_before, "other app's same spool changed"
    position(25, [[28, 29], [35, 35]], seqs=[35], header={"gone": [[28, 29]]})
    position(35, header={"from": 35})   # 28 and 29 were declared
    verify(held + [35], 1, [], settled={"from": 7, "gone": 2, "ranges": 1})
    position(35, header={"from": 35})
    # A second note within ten minutes waits (the clean stop writes it).
    position(37, [[40, 40]], seqs=[40], header={"from": 38})
    verify(held + [35, 40], 1, [40], settled={"from": 9, "gone": 2, "ranges": 2})
    # A replacement spool also settles its first holes silently.
    position(10, seqs=[1, 10], header={"spool": "new-first", "gone": [[2, 9]]},
             app="gapfirst", credential=first)
elif mode == "final":
    position(37, [[40, 40]])
    before = snapshot()
    position(37, [[40, 40]], header={"gone": [[4, 9], [16, 24], [28, 29]]})
    assert snapshot() == before, "final resend changed positions"
    verify(held + [35, 40], 2, [], [], settled={"from": 0, "gone": 0, "ranges": 2})
    for ev in (rows("gapfirst", "alert"), get("/api/alert/gapfirst")["alerts"]):
        assert not any("not counted as received here" in r["text"] for r in ev), ev
    position(1, [[3, 3]], app="gapother", credential=other)
elif mode == "ranges":
    evens = list(range(2, 8193, 2))
    for start in range(0, len(evens), 500):
        seqs = evens[start:start + 500]
        range_position(0, [[s, s] for s in evens[:start + len(seqs)]], seqs=seqs)
    ahead = [[s, s] for s in evens]
    range_count("gapranges", 4096)
    before, data = snapshot("gapranges"), content("gapranges")
    range_position(0, ahead, seqs=[8196], status=507)
    assert snapshot("gapranges") == before and content("gapranges") == data
    reply = post([8196], app="gapranges", credential=ranges, heartbeats=True, status=507)
    assert reply["seq"] == 0 and reply["ahead"] == ahead and reply["spool"] == spool, reply
    assert reply["message"] == ("1 record(s) not stored: this server keeps at most 4096 separate ranges "
                                "of received numbers per app; send the records that fill the gaps, from seq 1"), reply
    assert "refused" not in reply, reply
    # Filling the leading gap and extending the last range do not free a range.
    ahead = [[s, s] for s in range(4, 8192, 2)] + [[8192, 8193]]
    range_position(2, ahead, seqs=[1, 8193, 8196], status=507)
    range_position(2, ahead, seqs=[1, 8193, 8196], status=507)
    range_rows("gapranges", evens + [1, 8193])
    # An interior gap merges two ranges, making room for the rejected record.
    ahead = [[s, s] for s in range(6, 8192, 2)] + [[8192, 8193], [8196, 8196]]
    range_position(4, ahead, seqs=[8196, 3])
    range_position(4, ahead, seqs=[8196, 3])
    range_rows("gapranges", evens + [1, 3, 8193, 8196])
    range_count("gapranges", 4096)
    before, data = snapshot("gapranges"), content("gapranges")
    post([8202], {"gone": [[8199, 8199]]}, app="gapranges", credential=ranges,
         heartbeats=True, status=400)
    assert snapshot("gapranges") == before and content("gapranges") == data
    range_position(4, ahead)
    ahead = [[s, s] for s in range(10, 8192, 2)] + [[8192, 8193], [8196, 8196]]
    range_position(8, ahead, header={"gone": [[5, 7]]})
    range_count("gapranges", 4094)
    range_rows("gapranges", evens + [1, 3, 8193, 8196])
elif mode == "large-seed":
    position(0, [[2, 2]], seqs=[2], app="gaploaded", credential=loaded, heartbeats=True)
elif mode == "large-file":
    # Serve is stopped. Preserve the generation and row offsets it wrote.
    directory = root / "apps" / "gaploaded"
    saved = json.loads((directory / "recpos.json").read_text())
    saved["have"] = [[s, s] for s in range(2, 10001, 2)]
    saved["gen"] += 1
    for name in ("recpos.json", "recpos.checkpoint.json"):
        (directory / name).write_text(json.dumps(saved) + "\n")
elif mode == "large-replay":
    kw = {"app": "gaploaded", "credential": loaded, "heartbeats": True}
    ahead = [[s, s] for s in range(2, 10001, 2)]
    position(0, ahead, **kw)
    range_count("gaploaded", 5000)
    ahead = [[2, 4]] + [[s, s] for s in range(6, 10001, 2)]
    position(0, ahead, seqs=[3], **kw)
    position(0, ahead, seqs=[3], **kw)
    before, data = snapshot("gaploaded"), content("gaploaded")
    position(0, ahead, seqs=[10002], status=507, **kw)
    assert snapshot("gaploaded") == before and content("gaploaded") == data
    range_count("gaploaded", 4999)
    range_rows("gaploaded", [2, 3])
elif mode == "live-target":
    seqs = []
    for path in (pathlib.Path(live_folder) / "spool").glob("rec-*.jsonl"):
        for line in path.read_bytes().splitlines(keepends=True):
            if line.endswith(b"\n"):
                seqs.append(json.loads(line)["seq"])
    assert seqs, "venue made no records"
    (root.parent / "p-live-target").write_text(str(max(seqs)))
elif mode == "live-ready":
    target = int((root.parent / "p-live-target").read_text())
    saved = json.loads((root / "apps" / "gaplive" / "recpos.json").read_text())
    assert len(saved["have"]) == 1 and saved["have"][0][0] == 1 and saved["have"][0][1] >= target, saved
elif mode == "live-unique":
    heartbeats = rows("gaplive", "heartbeat")
    seqs = [r["seq"] for r in heartbeats]
    assert len(seqs) >= 5 and len(set(seqs)) == len(seqs), seqs
else:
    raise AssertionError(mode)
print("ok")
PYGONE
p_gone_run() {
    python3 -I "$T/p-gone.py" "$1" "$URL" "$DATA" "$(dirname "$WIRE")" \
        "$VER" "$P_TOKEN" "$P_OTHER" "$P_FIRST" "$P_RANGES" "$P_LOADED" "$(ab_log_folder "$T/p-live-logs" "$T/p-app/smokeapp")"
}
p_gone() {
    local output rc
    output=$(p_gone_run "$1" 2>&1)
    rc=$?
    expect "gone $1" "$rc $output" '^0 ok$'
}
P_LOG=$(wc -l < "$T/serve.log")
start_serve
p_gone seed
expect "a second declaration within the minute is not logged yet" \
    "$(tail -n +"$((P_LOG + 1))" "$T/serve.log" | grep -cF "'gaps': the venue declared")" '^1$'
stop_serve TERM
for want in '6 seq(s) in 4..9' '7 seq(s) in 16..24'; do   # the stop writes the second
    expect "one log line: $want" \
        "$(tail -n +"$((P_LOG + 1))" "$T/serve.log" | grep -cF "'gaps': the venue declared $want as gone")" '^1$'
done
start_serve
p_gone replay
stop_serve 9                        # declarations must already be durable
start_serve
p_gone recovered
stop_serve TERM                     # writes the waiting note
start_serve
p_gone final
p_gone ranges
p_gone large-seed
stop_serve TERM                     # drain the sink before checking it
expect "missing-record notes never reach the notification sink" \
    "$(grep -c 'not counted as received here' "$T/notify.jsonl")" '^0$'
expect "one warning above half the range cap" \
    "$(grep -cF "'gapranges': received records are in " "$T/serve.log")" '^1$'
expect "one warning for records left out" \
    "$(grep -cE "'gapranges': [0-9]+ record\(s\) not stored: the limit of 4096 separate ranges is reached; the lowest missing seq is " "$T/serve.log")" '^1$'
p_gone large-file
start_serve
p_gone large-replay
stop_serve TERM

# The earlier venues and proxy have stopped; the second MCP port is free.
log "p. real venue fills gaps after reaching the range cap"
ANCHORBOLT_TEST_MAX_RANGES=10 start_serve
mkdir -p "$T/p-app"
cp "$T/app/smokeapp" "$T/p-app/smokeapp"
touch "$T/bigshot"
"$BIN" start -p "$T/p-app/smokeapp" --server "$URL" --token "$P_LIVE" \
    --watchdog-timeout 3 --thumb-interval 1 --port "$SECOND_MCP_PORT" --log-dir "$T/p-live-logs" \
    >> "$T/p-live.log" 2>&1 &
P_LIVE_PID=$!; ab_track_pid "$P_LIVE_PID"
p_live_rows() { cat "$DATA"/apps/gaplive/heartbeat-*.jsonl 2>/dev/null | ab_count; }
p_live_rows_at_least() { [ "$(p_live_rows)" -ge "$1" ]; }
ab_wait_until 30 p_live_rows_at_least 2 || result FAIL "p. real venue did not start heartbeats"
stop_serve TERM
sleep 40
p_gone live-target
ANCHORBOLT_TEST_MAX_RANGES=10 start_serve
# Once is enough: with the venue running, a later look can meet a new gap.
expect "real venue delivers the backlog as one range within 60 s" \
    "$(ab_wait_until 60 p_gone_run live-ready > /dev/null 2>&1 && echo yes)" '^yes$'
expect "real venue reached the range cap" \
    "$(grep -cE "'gaplive': [0-9]+ record\(s\) not stored: the limit of 10 separate ranges is reached" "$T/serve.log")" '^[1-9][0-9]*$'
P_H1=$(p_live_rows)
ab_wait_until 20 p_live_rows_at_least "$((P_H1 + 3))" \
    || result FAIL "p. heartbeats did not continue after filling the gaps"
expect "heartbeats continue after filling the gaps" \
    "$([ "$(p_live_rows)" -ge "$((P_H1 + 3))" ] && echo yes)" '^yes$'
kill -TERM "$P_LIVE_PID"; ab_wait_or_fail "$P_LIVE_PID" 20; wait "$P_LIVE_PID" 2>/dev/null
a=$(app_pid); [ -n "$a" ] && ab_kill_pid KILL "$a" 2>/dev/null; rm -f "$T/app.pid"
rm -f "$T/bigshot"
p_gone live-unique
stop_serve TERM
DATA=$P_DATA
start_serve
[ $FF -eq 0 ] && result PASS "p. gone ranges, range caps and missing-record notes" \
              || result FAIL "p. gone ranges, range caps and missing-record notes ($FF)"

echo
echo "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
[ $FAILS -eq 0 ]
