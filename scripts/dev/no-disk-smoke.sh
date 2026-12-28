#!/usr/bin/env bash
# No-disk smoke test (Linux/macOS): `anchorbolt start --no-disk` supervises a tiny
# fake TrussC app (health, screenshots, alerts over MCP; its log goes to
# stdout, since in this mode it gets no TRUSSC_LOG_FILE) and sends to a local
# fleet server (`anchorbolt-server serve`). Checks:
#   a. the venue writes nothing but the allowed one-time files (lock files,
#      the paired identity), and nothing at all once it runs
#   b. heartbeats, app and supervisor log lines, an event and thumbnails
#      reach the server
#   c. serve down for 20 s: what was made meanwhile is kept in memory and
#      arrives afterwards (no gap in seq, every log line exactly once)
#   d. a 1 MB budget and a 30 s outage with a chatty app: the oldest go,
#      the drop is reported, memory stays bounded, the server's position is
#      whole again afterwards
#      and every app line that does arrive is whole, as printed, once, in order
#   e. --no-disk with --log-dir / --spool-max-mb 0 is refused at startup
#   f. --no-disk --no-server: logs on stdout only, nothing written
#   g. normal mode (no flag) still writes its log files, cursor and spool
#   h. kill -9 start: the app (output captured) keeps running and printing
#
#   scripts/dev/no-disk-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports. Needs python3, curl, jq. Takes about two minutes.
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
for t in python3 curl jq; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done

source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT MCP_PORT TINY_MCP_PORT LOCAL_MCP_PORT NORMAL_MCP_PORT ORPHAN_MCP_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-nodisk.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
# The venue's whole world: state, config, home, its cwd and its temp dir
# (where the port lock files go). Everything start writes lands in one of these.
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
# start looks for remote desktop tools under this (empty) root instead of the
# real install paths and PATH (a test hook), so a RustDesk / AnyDesk /
# TeamViewer installed on this machine is never run.
export ANCHORBOLT_TEST_RD_ROOT=$T/no-rdesk
mkdir -p "$ANCHORBOLT_TEST_RD_ROOT"
VCWD=$T/vcwd
VTMP=$T/vtmp
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME" "$VCWD" "$VTMP" \
         "$T/app" "$T/app2" "$T/app3" "$T/app4" "$T/app5"
STATE_BASE=$(ab_state_base)
STATE_REL=${STATE_BASE#"$T/"}
DATA=$T/data
URL=http://127.0.0.1:$PORT

SERVE_PID=
START_PID=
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

# The app: answers tc_get_health, tc_get_screenshot (a unique fake JPEG,
# padded to APP_SHOT_BYTES) and tc_get_alerts (the text of $T/alert, once),
# and logs "run <pid> line <n>" every 100 ms (APP_SPAM: that many 200-byte
# lines more each time) — to TRUSSC_LOG_FILE when it has one, else stdout,
# like a TrussC app.
cat > "$T/app/smokeapp" <<'EOF'
#!/usr/bin/env -S python3 -I
import base64, http.server, json, os, sys, threading, time
port = int(os.environ["TRUSSC_MCP_PORT"])
logf = os.environ.get("TRUSSC_LOG_FILE", "")
alertf = os.environ["APP_ALERTFILE"]
spam = int(os.environ.get("APP_SPAM", "0"))
shotpad = int(os.environ.get("APP_SHOT_BYTES", "0"))
open(os.environ["APP_PIDFILE"], "w").write(str(os.getpid()))
import subprocess
with open(os.environ["AB_CHILDREN"], "a") as f:
    f.write("%d %s\n" % (os.getpid(), subprocess.check_output(["ps", "-o", "lstart=", "-p", str(os.getpid())], env=dict(os.environ, LC_ALL="C")).decode().strip()))
t0 = time.time()
shot = [0]
def logger():
    out = open(logf, "a") if logf else sys.stdout
    i = 0
    while True:
        i += 1
        out.write("run %d line %d\n" % (os.getpid(), i))
        for k in range(spam):
            out.write("run %d spam %d.%d %s\n" % (os.getpid(), i, k, "x" * 180))
        out.flush()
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
            jpg = b"\xff\xd8" + ("shot %d %f" % (shot[0], time.time())).encode() + b"\0" * shotpad + b"\xff\xd9"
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
for d in app2 app3 app4; do cp "$T/app/smokeapp" "$T/$d/smokeapp"; done
export APP_PIDFILE=$T/app.pid APP_ALERTFILE=$T/alert

start_serve() {
    # Its own state dir: serve's pointer file must not count as a venue write.
    HOME=$T/serve-home XDG_CONFIG_HOME=$T/serve-config XDG_STATE_HOME=$T/serve-state "$SBIN" serve --open --data "$DATA" --port "$PORT" \
        --bind 127.0.0.1 >> "$T/serve.log" 2>&1 &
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

stop_serve() {
    kill -TERM "$SERVE_PID" 2>/dev/null
    ab_wait_or_fail "$SERVE_PID" 20; wait "$SERVE_PID" 2>/dev/null
    SERVE_PID=
}

start_venue() {  # $1 = app dir, $2 = output file, rest = start options
    local dir=$1 out=$2; shift 2
    (cd "$VCWD" && TMPDIR=$VTMP exec "$BIN" start -p "$dir/smokeapp" --watchdog-timeout 3 \
        --port "$MCP_PORT" "$@" >> "$out" 2>&1) &
    START_PID=$!; ab_track_pid "$START_PID"
}

stop_venue() {
    kill -TERM "$START_PID" 2>/dev/null
    ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null
    START_PID=
    local a; a=$(app_pid)
    [ -n "$a" ] && ab_kill_pid KILL "$a" 2>/dev/null
    rm -f "$T/app.pid"
}

# Every file the venue could have written: path, size, mtime.
venue_files() {
    (cd "$T" && ab_files xdg-state xdg-config home vcwd vtmp)
}

# Files allowed with --no-disk: the per-port and per-app lock files and the
# refusal record (written once per start) and paired identity (written when it changes).
# $1 = file list from venue_files.
only_allowed() {
    local bad
    bad=$(awk '{print $1}' <<<"$1" | grep -vE \
        "^(vtmp/anchorbolt-port-[0-9]+\.lock|$STATE_REL/smokeapp-[0-9a-f]{16}/(supervisor\.lock|refusals\.json|anchorbolt\.token\.json))$")
    if [ -n "$bad" ]; then
        echo "  not allowed:"; sed 's/^/    /' <<<"$bad"
        return 1
    fi
    return 0
}

# Server-side record check for app $1: every seq from 1 to the newest is a
# stored row or an image, rows exactly once, the server's position one range
# from 1, and no gap longer than 5 s between heartbeats (they were made during
# the outage too). Prints a summary; exit 0 when all holds.
verify_records() {  # $1 = app id
    python3 -I - "$DATA/apps/$1" <<'PY'
import glob, json, os, sys, datetime
app = sys.argv[1]
rows, dups, hb = {}, [], []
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
        if "health" in j:
            hb.append(datetime.datetime.strptime(j["at"], "%Y-%m-%dT%H:%M:%S").timestamp())
thumbs = len(glob.glob(os.path.join(app, "thumbs", "*.jpg")))
have = []
try:
    have = json.load(open(os.path.join(app, "recpos.json")))["have"]
except Exception:
    pass
last = have[-1][1] if have else 0
missing = [s for s in range(1, last + 1) if s not in rows]
hb.sort()
gap = max((b - a for a, b in zip(hb, hb[1:])), default=0)
ok = True
if dups:
    print("  duplicated rows: %d (e.g. seq %s)" % (len(dups), dups[:5])); ok = False
if len(have) != 1 or have[0][0] != 1:
    print("  server position is not one range from 1: %s" % have); ok = False
if len(missing) != thumbs:
    print("  %d seqs without a row but %d thumbnails stored (first missing %s)" %
          (len(missing), thumbs, missing[:5])); ok = False
if gap > 5:
    print("  heartbeats missing for %.0f s" % gap); ok = False
print("  %d records: %d rows exactly once, %d thumbnails, longest heartbeat gap %.0f s"
      % (last, len(rows), thumbs, gap))
sys.exit(0 if ok else 1)
PY
}

# Server-side log check for app $1: per app run, "line <n>" from its first to
# its last stored line with none missing and none twice. $2 = text that must
# be in the supervisor log exactly once.
verify_logs() {  # $1 = app id, $2 = supervisor line
    python3 -I - "$DATA/apps/$1" "$2" <<'PY'
import glob, json, os, re, sys
app, supline = sys.argv[1:3]
runs, sup = {}, []
for f in sorted(glob.glob(os.path.join(app, "log-*.jsonl"))):
    for ln in open(f, encoding="utf-8", errors="replace"):
        j = json.loads(ln)
        if j.get("src") == "sup":
            sup.append(j["text"])
            continue
        m = re.match(r"run (\d+) line (\d+)$", j.get("text", ""))
        if m:
            runs.setdefault(m.group(1), []).append(int(m.group(2)))
ok = True
total = 0
for pid, ns in runs.items():
    total += len(ns)
    want = list(range(min(ns), max(ns) + 1))
    if sorted(ns) != want:
        dup = len(ns) - len(set(ns))
        miss = len(set(want) - set(ns))
        print("  run %s: %d lines, %d missing, %d twice" % (pid, len(ns), miss, dup)); ok = False
n = sum(1 for t in sup if supline in t)
if n != 1:
    print("  supervisor line '%s' stored %d times" % (supline, n)); ok = False
print("  %d app lines over %d run(s), %d supervisor lines" % (total, len(runs), len(sup)))
sys.exit(0 if ok else 1)
PY
}

# Every app line stored for app $1 is one the app printed, whole: "run <pid>
# line <n>" or "run <pid> spam <n>.<k> x{180}", each once, in the order printed.
verify_whole_lines() {  # $1 = app id
    python3 -I - "$DATA/apps/$1" <<'PY'
import glob, json, os, re, sys
app = sys.argv[1]
pat = re.compile(r"run (\d+) (?:line (\d+)|spam (\d+)\.(\d+) x{180})$")
bad, back, seen, last, n = [], 0, set(), {}, 0
for f in sorted(glob.glob(os.path.join(app, "log-*.jsonl"))):
    for ln in open(f, encoding="utf-8", errors="replace"):
        j = json.loads(ln)
        if j.get("src") != "app":
            continue
        t = j.get("text", "")
        m = pat.match(t)
        if not m:
            bad.append(t[:60]); continue
        n += 1
        key = (int(m.group(2) or m.group(3)), -1 if m.group(2) else int(m.group(4)))
        pid = m.group(1)
        if (pid, key) in seen or (pid in last and key <= last[pid]):
            back += 1
        seen.add((pid, key)); last[pid] = key
ok = not bad and back == 0 and n > 0
if bad:
    print("  %d lines not as printed, e.g. %r" % (len(bad), bad[:3]))
if back:
    print("  %d lines twice or out of order" % back)
print(("  %d app lines, all whole and in order" if ok else "  %d app lines checked") % n)
sys.exit(0 if ok else 1)
PY
}

settle() {  # $1 = check command...; retries for up to 30 s
    settle_for 30 "$@"
}
settle_for() {  # $1 = seconds, rest = check command
    local n=$1; shift
    ab_wait_until "$n" "$@"
}


# Startup preconditions also stop promptly if the venue died.
wait_venue() {  # seconds, condition command...
    local deadline=$((SECONDS + $1)); shift
    while kill -0 "$START_PID" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do
        "$@" >/dev/null 2>&1 && return 0
        sleep 0.2
    done
    return 1
}
identity_live() {
    local ids=("$STATE_BASE"/smokeapp-*/anchorbolt.token.json)
    [ -s "${ids[0]}" ] && curl -s --max-time 2 "$URL/api/apps" | jq -e '.[] | select(.id == "smoke" and .live == true)' >/dev/null
}
local_ready() { grep -q 'app healthy' "$T/start-local.log" && grep -q '^run [0-9]* line 3$' "$T/start-local.log"; }
normal_ready() {
    grep -q 'supervisor started' "$DATA"/apps/normal/log-*.jsonl 2>/dev/null &&
        grep -q 'line 3' "$ND"/app-*.log 2>/dev/null
}

# ---------------------------------------------------------------------------
log "temp dir $T, serve port $PORT"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
TTOKEN=$("$SBIN" token agent new tiny --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
NTOKEN=$("$SBIN" token agent new normal --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
OTOKEN=$("$SBIN" token agent new orphan --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] && [ -n "$TTOKEN" ] && [ -n "$NTOKEN" ] || { echo "token minting failed" >&2; exit 1; }
start_serve

log "a/b. --no-disk venue, ready then 10 s"
start_venue "$T/app" "$T/start.log" --server "$URL" --token "$TOKEN" --no-disk --thumb-interval 2
wait_venue 60 identity_live || { result FAIL "venue identity/live report never arrived; see $T/start.log"; exit 1; }
SNAP1=$(venue_files) || { result FAIL "venue file inventory unavailable"; exit 1; }
echo "smoke alert one" > "$T/alert"
sleep 10
echo "  venue files:"; sed 's/^/    /' <<<"$SNAP1"
check "a. only lock files, refusal record and paired identity written" only_allowed "$SNAP1"
check "a. startup line states the mode" \
    grep -q "no-disk mode: logs and records are kept in memory only (up to 32 MB) and are lost on power-off" "$T/start.log"
check "b. records arrive (heartbeats, event, thumbnails)" settle verify_records smoke
check "b. app and supervisor log lines arrive" settle verify_logs smoke "supervisor started"
check "b. the alert event arrived" settle sh -c "grep -q 'smoke alert one' '$DATA'/apps/smoke/alert-*.jsonl"
THUMBS=$(ls "$DATA/apps/smoke/thumbs" 2>/dev/null | ab_count)
check "b. thumbnails arrived ($THUMBS)" [ "$THUMBS" -gt 0 ]

log "c. serve down 20 s, then back"
stop_serve
sleep 2
echo "smoke alert during outage" > "$T/alert"
sleep 18
start_serve
sleep 3
OUT=$(settle verify_records smoke; verify_records smoke); RC=$?
echo "$OUT" | tail -n +1
[ $RC -eq 0 ] && result PASS "c. records made during the outage arrived, no gap in seq" \
              || result FAIL "c. records after the outage"
OUT=$(settle verify_logs smoke "supervisor started"; verify_logs smoke "supervisor started"); RC=$?
echo "$OUT"
[ $RC -eq 0 ] && result PASS "c. log lines made during the outage arrived exactly once" \
              || result FAIL "c. log lines after the outage"
check "c. the outage alert arrived" settle sh -c "grep -q 'smoke alert during outage' '$DATA'/apps/smoke/alert-*.jsonl"
SNAP2=$(venue_files) || { result FAIL "venue file inventory unavailable"; exit 1; }
if [ "$SNAP1" = "$SNAP2" ]; then
    result PASS "a. nothing written while running (file list, sizes and times unchanged)"
else
    result FAIL "a. venue files changed while running"
    diff <(echo "$SNAP1") <(echo "$SNAP2") | sed 's/^/    /'
fi
stop_venue
SNAP3=$(venue_files) || { result FAIL "venue file inventory unavailable"; exit 1; }
check "a. nothing written at exit either" [ "$SNAP1" = "$SNAP3" ]

log "d. 1 MB budget, chatty app (~300 KB/s of log, 200 KB thumbnails), serve down 30 s"
APP_SPAM=150 APP_SHOT_BYTES=200000 start_venue "$T/app2" "$T/start-tiny.log" \
    --server "$URL" --token "$TTOKEN" --no-disk --spool-max-mb 1 --thumb-interval 1 --port "$TINY_MCP_PORT"
sleep 6
SPID=$START_PID
RSS_FIRST_OK=1 RSS_ERROR=
BASE=$(ab_rss_kb "$SPID") || { RSS_FIRST_OK=0; RSS_ERROR="first RSS sample unavailable for PID $SPID"; }
stop_serve
MAX=${BASE:-0}
for rss_sample in $(seq 30); do
    sleep 1
    if r=$(ab_rss_kb "$SPID"); then
        [ "$r" -gt "$MAX" ] && MAX=$r
    else
        RSS_ERROR=${RSS_ERROR:-"RSS sample $rss_sample unavailable for PID $SPID during the outage"}
    fi
done
start_serve
sleep 8
echo "  start RSS: ${BASE:-unavailable} kB before the outage, maximum observed ${MAX} kB"
if [ -z "$RSS_ERROR" ]; then
    check "d. memory stays bounded (RSS grew by $(( (MAX - BASE) / 1024 )) MB, limit 24)" \
        [ $((MAX - BASE)) -lt $((24 * 1024)) ]
elif [ "$(ab_os)" != linux ] && [ "$RSS_FIRST_OK" = 0 ]; then
    result SKIP "d. memory stays bounded: $RSS_ERROR"
else
    result FAIL "d. memory stays bounded: $RSS_ERROR (maximum observed ${MAX} kB)"
fi
# Reports go out at most once a minute: the records one may come second.
check "d. dropped records reported" settle_for 75 grep -q "\[records\] memory buffer over its cap (3 days / 1 MB): dropped" "$T/start-tiny.log"
check "d. dropped log lines reported" settle grep -q "\[log\] memory buffer over its cap (1 MB): dropped .* of the app log" "$T/start-tiny.log"
grep -h "WARNING.*memory buffer over its cap" "$T/start-tiny.log" | head -3 | sed 's/^/  venue: /'
check "d. the drop report reached the server's supervisor log" \
    settle sh -c "grep -q 'memory buffer over its cap' '$DATA'/apps/tiny/log-*.jsonl"
OUT=$(verify_whole_lines tiny); RC=$?
echo "$OUT"
[ $RC -eq 0 ] && result PASS "d. app lines after the drop: whole, as printed, once, in order" \
              || result FAIL "d. app lines after the drop"
check "d. server position whole again after the drop" settle sh -c \
    "jq -e '.have | length == 1 and .[0][0] == 1' '$DATA/apps/tiny/recpos.json' >/dev/null"
stop_venue

log "e. refused combinations"
OUT=$(cd "$VCWD" && TMPDIR=$VTMP "$BIN" start -p "$T/app3/smokeapp" --no-disk --no-server --log-dir "$T/x" 2>&1); RC=$?
echo "$OUT" | head -2 | sed 's/^/  /'
check "e. --no-disk --log-dir refused" sh -c "[ $RC -eq 1 ] && grep -q 'writes no log files' <<'X'
$OUT
X"
OUT=$(cd "$VCWD" && TMPDIR=$VTMP "$BIN" start -p "$T/app3/smokeapp" --no-disk --no-server --spool-max-mb 0 2>&1); RC=$?
echo "$OUT" | head -2 | sed 's/^/  /'
check "e. --no-disk --spool-max-mb 0 refused" sh -c "[ $RC -eq 1 ] && grep -q 'must be 1 or more' <<'X'
$OUT
X"

log "f. --no-disk --no-server"
BEFORE=$(venue_files) || { result FAIL "venue file inventory unavailable"; exit 1; }
start_venue "$T/app3" "$T/start-local.log" --no-disk --no-server --port "$LOCAL_MCP_PORT"
wait_venue 30 local_ready || { result FAIL "local app never became healthy/printed line 3; see $T/start-local.log"; exit 1; }
stop_venue
AFTER=$(venue_files) || { result FAIL "venue file inventory unavailable"; exit 1; }
check "f. startup line: logs go to stdout only" grep -q "no-disk mode: nothing is written to disk and, without a fleet server, nothing is kept: logs go to stdout only" "$T/start-local.log"
check "f. app log on stdout" grep -q "^run [0-9]* line 3$" "$T/start-local.log"
check "f. supervisor events on stdout" grep -q "\[event\] app healthy" "$T/start-local.log"
check "f. an event that is also logged is printed once" \
    [ "$(grep -c "app launched (pid" "$T/start-local.log")" = 1 ]
NEW=$(comm -13 <(awk '{print $1}' <<<"$BEFORE") <(awk '{print $1}' <<<"$AFTER"))
echo "  new files: ${NEW:-(none)}"
check "f. only lock files and refusal record written" only_allowed "$NEW"

ND=$(ab_log_folder "$STATE_BASE" "$T/app4/smokeapp")
log "g. normal mode (no --no-disk)"
start_venue "$T/app4" "$T/start-normal.log" --server "$URL" --token "$NTOKEN" --thumb-interval 2 --port "$NORMAL_MCP_PORT"
wait_venue 30 normal_ready || { result FAIL "normal venue supervisor log/app line 3 never arrived; see $T/start-normal.log and $T/serve.log"; exit 1; }
stop_venue
ND=$(ab_log_folder "$STATE_BASE" "$T/app4/smokeapp")
ls -R "$ND" 2>/dev/null | sed 's/^/  /' | head -20
check "g. app and supervisor log files" sh -c "ls '$ND'/app-*.log '$ND'/anchorbolt-*.log >/dev/null 2>&1 && grep -q 'line 3' '$ND'/app-*.log"
check "g. push cursor saved" [ -s "$ND/push-cursor.json" ]
check "g. record spool on disk" sh -c "[ -s '$ND/spool/spool.json' ] && ls '$ND'/spool/rec-*.jsonl >/dev/null 2>&1"
check "g. logs and records still arrive" settle verify_logs normal "supervisor started"

log "h. kill -9 start: the app keeps running"
# A shell app: with SIGPIPE at its default, its next echo into the pipe that
# lost its reader would kill it.
cat > "$T/app5/smokeapp" <<'EOF'
#!/bin/sh
echo $$ > "$APP_PIDFILE"
printf '%s %s\n' "$$" "$(LC_ALL=C ps -o lstart= -p $$)" >> "$AB_CHILDREN"
i=0
while :; do i=$((i + 1)); echo "run $$ line $i"; sleep 0.1; done
EOF
chmod +x "$T/app5/smokeapp"
start_venue "$T/app5" "$T/start-orphan.log" --server "$URL" --token "$OTOKEN" --no-disk \
    --watchdog-timeout 0 --port "$ORPHAN_MCP_PORT"
wait_venue 30 test -s "$T/app.pid" || { result FAIL "orphan app pidfile never appeared; see $T/start-orphan.log"; exit 1; }
A=$(app_pid)
kill -9 "$START_PID"; ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
sleep 3
check "h. app $A still running 3 s after start was killed" sh -c "[ -n '$A' ] && kill -0 '$A' 2>/dev/null"
[ -n "$A" ] && ab_kill_pid KILL "$A" 2>/dev/null
rm -f "$T/app.pid"

stop_serve
echo
echo "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
[ $FAILS -eq 0 ]
