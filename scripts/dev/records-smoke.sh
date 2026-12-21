#!/usr/bin/env bash
# Record delivery smoke test (Linux): a venue (`anchorbolt start`) supervises
# a tiny fake TrussC app (health, screenshots, alerts over MCP) and sends its
# records (heartbeats, events, thumbnails) to a local fleet server
# (`anchorbolt-server serve`), while the test kills, restores and blocks things.
# After each scenario it waits for delivery to settle and checks that every
# record the venue made is stored exactly once, with the time it was made,
# and that notifications behave (no offline/online flapping from a resend,
# old events summarized instead of sent one by one).
#
#   scripts/dev/records-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# ports >= 18000. Needs python3, curl, jq. Takes about five minutes.
set -u

BIN=${1:-}
if [ -z "$BIN" ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary>" >&2
    exit 2
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
# The fleet server is its own project and binary: this repository's
# server/bin/anchorbolt-server, or the one $ANCHORBOLT_SERVER names.
SBIN=${ANCHORBOLT_SERVER:-$(cd "$(dirname "$0")/../.." && pwd)/server/bin/anchorbolt-server}
if [ ! -x "$SBIN" ]; then
    echo "no $SBIN: build server/ first, or set ANCHORBOLT_SERVER" >&2
    exit 2
fi
for t in python3 curl jq; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done

# Every request says proto 0 and the AnchorBolt version (common/Proto.h).
VER=$("$SBIN" --version | awk '{print $2}')

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-recsmoke.XXXXXX")
T=$(cd "$T" && pwd)                   # the app and the venue need absolute paths
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
# start looks for remote desktop tools under this (empty) root instead of the
# real install paths and PATH (a test hook), so a RustDesk / AnyDesk /
# TeamViewer installed on this machine is never run.
export ANCHORBOLT_TEST_RD_ROOT=$T/no-rdesk
mkdir -p "$ANCHORBOLT_TEST_RD_ROOT"
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME" "$T/app"
DATA=$T/data
VLOG=$T/venue-logs
PORT=$((18000 + RANDOM % 1000 * 2))
MCP_PORT=$((PORT + 2000))
HOOK_PORT=$((PORT + 4000))            # notification catcher
DEAD_PORT=$((PORT + 6000))            # nothing listens here
URL=http://127.0.0.1:$PORT
NOTIFY_WITHIN=20                      # serve --notify-within for this test

SERVE_PID=
START_PID=
HOOK_PID=
STUB_PID=
FAILS=0
RESULTS=()

log() { echo "[$(date +%H:%M:%S)] $*"; }
result() {  # $1 = PASS/FAIL, $2 = text
    RESULTS+=("$1 $2"); log "$1 $2"
    [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
    return 0
}

app_pid() { cat "$T/app.pid" 2>/dev/null; }

cleanup() {
    [ -n "$START_PID" ] && kill -9 "$START_PID" 2>/dev/null
    local a; a=$(app_pid); [ -n "$a" ] && kill -9 "$a" 2>/dev/null
    [ -n "$SERVE_PID" ] && kill -9 "$SERVE_PID" 2>/dev/null
    [ -n "$HOOK_PID" ] && kill -9 "$HOOK_PID" 2>/dev/null
    [ -n "$STUB_PID" ] && kill -9 "$STUB_PID" 2>/dev/null
    chmod -R u+rwX "$T" 2>/dev/null
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM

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
export APP_PIDFILE=$T/app.pid APP_ALERTFILE=$T/alert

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
http.server.HTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
EOF
python3 -I "$T/hook.py" "$HOOK_PORT" "$T/notify.jsonl" &
HOOK_PID=$!
touch "$T/notify.jsonl"

start_serve() {
    "$SBIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 \
        --notify-within "$NOTIFY_WITHIN" >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!
    for _ in $(seq 50); do
        curl -s -o /dev/null "$URL/" && return 0
        sleep 0.2
    done
    echo "serve did not come up; see $T/serve.log" >&2
    exit 1
}

stop_serve() {  # $1 = signal
    kill "-$1" "$SERVE_PID" 2>/dev/null
    wait "$SERVE_PID" 2>/dev/null
    SERVE_PID=
}

start_venue() {
    "$BIN" start -p "$T/app/smokeapp" --server "$URL" --token "$TOKEN" \
        --thumb-interval 2 --watchdog-timeout 3 --port "$MCP_PORT" \
        --log-dir "$VLOG" >> "$T/start.log" 2>&1 &
    START_PID=$!
}

kill_venue_hard() {
    kill -9 "$START_PID" 2>/dev/null
    wait "$START_PID" 2>/dev/null
    START_PID=
    local a; a=$(app_pid)
    [ -n "$a" ] && kill -9 "$a" 2>/dev/null
    rm -f "$T/app.pid"
}

notified() {  # $1 = regex over the notify lines; prints the count
    grep -cE "$1" "$T/notify.jsonl"
}

# Server side vs venue side. The venue's spool keeps the newest segment, so
# its last seq is the number of records made; JSON rows on the server carry
# their seq, image files do not, so: every seq up to the last one is either a
# stored row (exactly once) or an image, and the images stored match the gap.
# Heartbeat times must match the app's own clock ("now" in its health).
verify() {  # $1 = wait|check
    python3 -I - "$1" "$DATA" "$VLOG" <<'PY'
import glob, json, os, sys, time, datetime
mode, data, vlog = sys.argv[1:4]
app = os.path.join(data, "apps", "smoke")
rows, dups, skew = {}, [], []
for f in sorted(glob.glob(os.path.join(app, "heartbeat-*.jsonl")) +
                glob.glob(os.path.join(app, "alert-*.jsonl"))):
    for ln in open(f, encoding="utf-8", errors="replace"):
        j = json.loads(ln)
        s = j.get("seq")
        if s is None:
            continue
        if s in rows:
            dups.append(s)
        rows[s] = j
        now = (j.get("health") or {}).get("now")
        if now is not None:
            at = datetime.datetime.strptime(j["at"], "%Y-%m-%dT%H:%M:%S").timestamp()
            skew.append(at - now)
segs = sorted(glob.glob(os.path.join(vlog, "spool", "rec-*.jsonl")))
last = 0
for ln in open(segs[-1]) if segs else []:
    try:
        last = max(last, json.loads(ln)["seq"])
    except Exception:
        pass
missing = [s for s in range(1, last + 1) if s not in rows]
thumbs = len(glob.glob(os.path.join(app, "thumbs", "*.jpg")))
have = json.load(open(os.path.join(app, "recpos.json")))["have"] if os.path.exists(os.path.join(app, "recpos.json")) else []
settled = len(have) == 1 and have[0][0] == 1 and have[0][1] >= last
if mode == "wait":
    sys.exit(0 if settled and len(missing) == thumbs else 3)
ok = True
if dups:
    print("  duplicated rows: %d (e.g. seq %s)" % (len(dups), dups[:5])); ok = False
if len(missing) != thumbs:
    print("  %d seqs without a row but %d thumbnails stored (first missing %s)" %
          (len(missing), thumbs, missing[:5])); ok = False
if not settled:
    print("  server position %s does not cover the venue's last seq %d" % (have, last)); ok = False
worst = max((abs(x) for x in skew), default=0)
if worst > 3:
    bad = sum(1 for x in skew if abs(x) > 3)
    print("  %d of %d heartbeats stored more than 3 s off the app's clock (worst %.1f s)" %
          (bad, len(skew), worst)); ok = False
print("  %d records: %d rows exactly once, %d thumbnails; heartbeat time within %.1f s of the venue clock"
      % (last, len(rows), thumbs, worst))
sys.exit(0 if ok else 1)
PY
}

settle_and_check() {  # $1 = scenario name
    local rc=3
    for _ in $(seq 60); do
        verify wait >/dev/null; rc=$?
        [ $rc -eq 0 ] && break
        sleep 1
    done
    # Records keep coming while we look: a record made a moment ago may not
    # be stored yet, so a check that fails is repeated a few times.
    local out i
    for i in 1 2 3 4 5; do
        out=$(verify check); rc=$?
        [ $rc -eq 0 ] && break
        sleep 0.5
    done
    [ $rc -eq 0 ] && result PASS "$1" || result FAIL "$1"
    echo "$out"
}

# ---------------------------------------------------------------------------
log "temp dir $T, serve port $PORT"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
STOKEN=$("$SBIN" token agent new skew --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
CTOKEN=$("$SBIN" token agent new capapp --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] && [ -n "$STOKEN" ] && [ -n "$CTOKEN" ] || { echo "token minting failed" >&2; exit 1; }
# Fleet-wide notifications (serve moves this to config/notify.json).
echo '[{"url": "http://127.0.0.1:'$HOOK_PORT'/hook"}]' > "$DATA/sinks.json"
start_serve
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
sleep $((5 + 10))                       # the late summary goes out after 10 s quiet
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

log "e. restore serve's data dir from a copy taken 15 s earlier"
stop_serve TERM
rm -rf "$T/data-snap"; cp -a "$DATA" "$T/data-snap"
start_serve
sleep 15
stop_serve TERM
rm -rf "$DATA"; mv "$T/data-snap" "$DATA"
start_serve
sleep 8
grep -h '\[records\] the fleet server holds' "$VLOG"/anchorbolt-*.log | tail -1 | sed 's/^/  venue: /'
settle_and_check "e. data dir restored from an older copy"

if [ "$(id -u)" = 0 ]; then
    result SKIP "f. write failure (running as root, chmod does not block)"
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
NOWMS=$(($(date +%s%N) / 1000000))
SENT=$((NOWMS + 300000))
R=$(curl -s -w ' %{http_code}' -X POST "$URL/api/records/skew" -H "Authorization: Bearer $STOKEN" \
    -H 'Content-Type: application/json' \
    -d '{"proto":0,"version":"'$VER'","spool":"skewtest","from":1,"sentAt":'$SENT',"records":[{"seq":1,"at":'$((SENT - 120000))',"kind":"heartbeat","data":{"fps":1}}]}')
echo "  reply: $R"
AT=$(jq -r .at "$DATA"/apps/skew/heartbeat-*.jsonl)
GOT=$(date -d "${AT/T/ }" +%s)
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
kill -TERM "$START_PID"; wait "$START_PID" 2>/dev/null; START_PID=
rm -f "$T/app.pid"
mkdir -p "$T/app2" "$T/app3"
cp "$T/app/smokeapp" "$T/app2/smokeapp"; cp "$T/app/smokeapp" "$T/app3/smokeapp"

log "h. spool cap: 4-day-old and oversized segments are thinned"
CLOG=$T/cap-logs
mkdir -p "$CLOG/spool"
python3 -I - "$CLOG/spool" <<'PY'
import json, os, sys, time
d = sys.argv[1]
now = int(time.time() * 1000)
json.dump({"id": "captest", "acked": 0}, open(os.path.join(d, "spool.json"), "w"))
def seg(first, n, at, blob):
    name = os.path.join(d, "rec-%016d.jsonl" % first)
    with open(name, "w") as f:
        for s in range(first, first + n):
            if blob and s % 10 == 0:
                open(os.path.join(d, "img-%d.jpg" % s), "wb").write(b"\xff" * 200000)
                f.write(json.dumps({"seq": s, "at": at, "kind": "thumb", "bytes": 200000}) + "\n")
            else:
                f.write(json.dumps({"seq": s, "at": at, "kind": "heartbeat", "data": {"old": True}}) + "\n")
    os.utime(name, (at / 1000, at / 1000))
seg(1, 100, now - 4 * 86400000, False)      # older than --spool-keep 3
seg(101, 100, now - 3600000, True)          # 2 MB of images: over --spool-max-mb 1
seg(201, 100, now - 600000, False)          # recent, small
PY
# Sent to the real server: the cap applies at startup, before anything goes out.
"$BIN" start -p "$T/app2/smokeapp" --server "$URL" --token "$CTOKEN" \
    --no-screenshots --watchdog-timeout 0 --port $((MCP_PORT + 1)) --log-dir "$CLOG" \
    --spool-max-mb 1 >> "$T/cap.log" 2>&1 &
CAP_PID=$!
sleep 4
kill -TERM $CAP_PID; wait $CAP_PID 2>/dev/null
a=$(app_pid); [ -n "$a" ] && kill -9 "$a" 2>/dev/null; rm -f "$T/app.pid"
LEFT=$(ls "$CLOG/spool" | tr '\n' ' ')
echo "  left: $LEFT"
grep -h 'spool over its cap' "$CLOG"/anchorbolt-*.log | sed 's/^/  venue: /'
HAVE=$(cat "$DATA/apps/capapp/recpos.json" 2>/dev/null)
echo "  server: $HAVE"
if [[ "$HAVE" == *'"have":[[1,'* && "$LEFT" != *rec-0000000000000001.jsonl* && "$LEFT" != *rec-0000000000000101.jsonl* &&
      "$LEFT" == *rec-0000000000000201.jsonl* && "$LEFT" != *img-* ]] &&
   grep -q 'dropped 200 records' "$CLOG"/anchorbolt-*.log; then
    result PASS "h. spool cap drops the oldest (age and size)"
else
    result FAIL "h. spool cap"
fi

log "i. anything but proto 0 at this version gets a clear 400; new start against a server without /api/records"
FF=0
expect() {  # $1 = description, $2 = got, $3 = regex
    if [[ "$2" =~ $3 ]]; then echo "  ok   $1: $2"; else echo "  FAIL $1: $2 (want /$3/)"; FF=$((FF + 1)); fi
}
VRE=${VER//./\\.}
post_rec() {  # $1 = JSON body
    curl -s -w ' %{http_code}' -X POST "$URL/api/records/skew" -H "Authorization: Bearer $STOKEN" \
        -H 'Content-Type: application/json' -d "$1"
}
# The ingest of before the records is gone: no such endpoint.
expect "old heartbeat endpoint" "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$URL/api/heartbeat" \
    -H "Authorization: Bearer $STOKEN" -H 'Content-Type: application/json' -d '{"app":"skew"}')" '^404$'
expect "old alert endpoint" "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$URL/api/alert/skew" \
    -H "Authorization: Bearer $STOKEN" -H 'Content-Type: application/json' \
    -d '{"alerts":[{"event":"alert","text":"x"}]}')" '^404$'
expect "thumbnail without record headers" "$(curl -s -w ' %{http_code}' -X POST "$URL/api/thumb/skew" \
    -H "Authorization: Bearer $STOKEN" -H 'Content-Type: image/jpeg' --data-binary 'xx')" \
    "^AnchorBolt version mismatch: .*unknown AnchorBolt version.*runs AnchorBolt $VRE .*same AnchorBolt version on both sides.* 400$"
expect "thumbnail, proto 0 of another version" "$(curl -s -w ' %{http_code}' -X POST "$URL/api/thumb/skew" \
    -H "Authorization: Bearer $STOKEN" -H 'Content-Type: image/jpeg' -H 'X-Anchorbolt-Proto: 0' \
    -H 'X-Anchorbolt-Version: 0.10.0' -H 'X-Anchorbolt-Spool: skewtest' -H 'X-Anchorbolt-Seq: 9' \
    -H "X-Anchorbolt-At: $NOWMS" -H "X-Anchorbolt-Sent-At: $NOWMS" --data-binary 'xx')" \
    "AnchorBolt 0\\.10\\.0 .*runs AnchorBolt $VRE .* 400$"
expect "records proto 3 (0.9 / 0.10)" "$(post_rec '{"proto":3,"spool":"skewtest","from":1,"sentAt":'$NOWMS',"records":[]}')" \
    "^AnchorBolt version mismatch: .*protocol 3.*runs AnchorBolt $VRE \\(protocol 0\\).* 400$"
expect "records without proto" "$(post_rec '{"spool":"skewtest","from":1,"sentAt":'$NOWMS',"records":[]}')" \
    "AnchorBolt version mismatch: .*protocol not given.* 400$"
expect "records proto 0, another version" "$(post_rec '{"proto":0,"version":"0.10.0","spool":"skewtest","from":1,"sentAt":'$NOWMS',"records":[]}')" \
    "AnchorBolt version mismatch: this venue .* runs AnchorBolt 0\\.10\\.0 \\(protocol 0\\), .* runs AnchorBolt $VRE .* 400$"
expect "records proto 0 without a version" "$(post_rec '{"proto":0,"spool":"skewtest","from":1,"sentAt":'$NOWMS',"records":[]}')" \
    "unknown AnchorBolt version.* 400$"
# The server log says it once per app, venue version and protocol: four here
# (no headers / proto 3 / 0.10.0 / proto 0 without a version), and a repeat
# adds none.
post_rec '{"proto":3,"spool":"skewtest","from":1,"sentAt":'$NOWMS',"records":[]}' > /dev/null
expect "the mismatch in the server log, once each" \
    "$(grep -c "'skew' sent /api/[a-z]*/skew: AnchorBolt version mismatch" "$T/serve.log")" '^4$'
expect "dedup by seq" "$(curl -s -X POST "$URL/api/records/skew" -H "Authorization: Bearer $STOKEN" \
    -H 'Content-Type: application/json' \
    -d '{"proto":0,"version":"'$VER'","spool":"skewtest","from":1,"sentAt":'$NOWMS',"records":[{"seq":1,"at":'$NOWMS',"kind":"heartbeat","data":{}},{"seq":3,"at":'$NOWMS',"kind":"heartbeat","data":{}}]}')" \
    '"ahead":\[\[3,3\]\].*"proto":0.*"seq":1'
expect "rows for skew" "$(cat "$DATA"/apps/skew/heartbeat-*.jsonl | wc -l)" '^2$'
# A spool id that is not UTF-8 (only a header can carry one: a JSON body with
# it does not parse) must not turn into a 500 the venue retries forever.
bad_spool_thumb() {
    curl -s -o /dev/null -w '%{http_code}' -X POST "$URL/api/thumb/skew" \
        -H "Authorization: Bearer $STOKEN" -H 'Content-Type: image/jpeg' -H 'X-Anchorbolt-Proto: 0' \
        -H "X-Anchorbolt-Version: $VER" -H $'X-Anchorbolt-Spool: bad\xff\xfespool' -H "X-Anchorbolt-Seq: $1" \
        -H "X-Anchorbolt-At: $NOWMS" -H "X-Anchorbolt-Sent-At: $NOWMS" --data-binary $'\xff\xd8bad spool\xff\xd9'
}
expect "thumbnail, spool id not UTF-8" "$(bad_spool_thumb 1)" '^200$'
expect "thumbnail, spool id not UTF-8, again" "$(bad_spool_thumb 2)" '^200$'
expect "recpos.json still valid JSON" \
    "$(python3 -I -c 'import json, sys; json.load(open(sys.argv[1], encoding="utf-8")); print("ok")' \
        "$DATA/apps/skew/recpos.json" 2>&1)" '^ok$'
expect "records, spool id not UTF-8" "$(post_rec $'{"proto":0,"version":"'$VER$'","spool":"bad\xff\xfe","from":1,"sentAt":'$NOWMS',"records":[]}')" \
    ' 4[0-9][0-9]$'
expect "serve still up" "$(curl -s -o /dev/null -w '%{http_code}' "$URL/")" '^200$'
# A server that has no /api/records (an older serve): a stub that knows the
# token's app (whoami) and answers 404 to everything else.
python3 -I -c 'import http.server, sys
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        if self.path == "/api/whoami":
            b = b"{\"app\":\"capapp\"}"
            self.send_response(200); self.send_header("Content-Length", str(len(b))); self.end_headers()
            self.wfile.write(b); return
        self.send_response(404); self.send_header("Content-Length", "0"); self.end_headers()
http.server.HTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()' "$DEAD_PORT" &
STUB_PID=$!
sleep 1
"$BIN" start -p "$T/app3/smokeapp" --server "http://127.0.0.1:$DEAD_PORT" --token "$CTOKEN" \
    --no-screenshots --watchdog-timeout 0 --port $((MCP_PORT + 1)) --log-dir "$T/old-logs" \
    >> "$T/old.log" 2>&1 &
OLD_PID=$!
sleep 5
kill -TERM $OLD_PID; wait $OLD_PID 2>/dev/null
a=$(app_pid); [ -n "$a" ] && kill -9 "$a" 2>/dev/null; rm -f "$T/app.pid"
kill $STUB_PID; STUB_PID=
L=$(grep -c 'the fleet server does not take this venue' "$T/old.log")
grep -h 'the fleet server does not take this venue' "$T/old.log" | head -1 | sed 's/^/  venue: /'
expect "mismatch logged once" "$L" '^1$'
[ $FF -eq 0 ] && result PASS "i. protocol and version checks" || result FAIL "i. protocol and version checks ($FF)"

echo
echo "summary:"
for r in "${RESULTS[@]}"; do echo "  $r"; done
[ $FAILS -eq 0 ]
