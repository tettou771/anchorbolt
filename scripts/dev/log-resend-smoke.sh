#!/usr/bin/env bash
# Log delivery smoke test (Linux/macOS): a venue (`anchorbolt start`) ships the log
# of a tiny app that writes numbered lines to a local fleet server
# (`anchorbolt-server serve`), while the test kills, restores and blocks things.
# After each scenario it waits for delivery to settle and checks that the
# server's stored app log holds every venue line exactly once, in order.
#
#   scripts/dev/log-resend-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports. Needs python3, curl, jq. Takes about seven minutes.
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

source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT MCP_PORT PROXY_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-logsmoke.XXXXXX") || exit 2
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
VURL=$URL            # what the venue is pointed at (h/i: the fault proxy)

SERVE_PID=
START_PID=
PROXY_PID=
FAILS=0
SKIPS=0
RESULTS=()

log() { echo "[$(date +%H:%M:%S)] $*"; }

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

# The app: one numbered line every 50 ms into $TRUSSC_LOG_FILE (start sets
# it), tagged with a per-run id so each run's numbering can be checked.
cat > "$T/app/smokeapp" <<'EOF'
#!/bin/sh
run=$(python3 -I -c 'import time; print(time.time_ns() // 1000000)')-$$
echo $$ > "$APP_PIDFILE"
printf '%s %s\n' "$$" "$(LC_ALL=C ps -o lstart= -p $$)" >> "$AB_CHILDREN"
i=0
while :; do
    i=$((i + 1))
    echo "run=$run line $i" >> "$TRUSSC_LOG_FILE"
    sleep 0.05
done
EOF
chmod +x "$T/app/smokeapp"
export APP_PIDFILE=$T/app.pid

start_serve() {
    "$SBIN" serve --open --data "$DATA" --port "$PORT" --bind 127.0.0.1 >> "$T/serve.log" 2>&1 &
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

stop_serve() {  # $1 = signal
    kill "-$1" "$SERVE_PID" 2>/dev/null
    ab_wait_or_fail "$SERVE_PID" 20; wait "$SERVE_PID" 2>/dev/null
    SERVE_PID=
}

start_venue() {
    rm -f "$T/app.pid"
    "$BIN" start -p "$T/app/smokeapp" --server "$VURL" --token "$TOKEN" \
        --no-screenshots --watchdog-timeout 3 --port "$MCP_PORT" \
        --log-dir "$VLOG" >> "$T/start.log" 2>&1 &
    START_PID=$!; ab_track_pid "$START_PID"
    wait_venue 30 app_wrote || { log "FAIL venue/app did not start writing; see $T/start.log and $FLOG"; exit 1; }
    wait_venue 60 verify wait "$(verify count)" || { log "FAIL venue's first log never reached serve; see $T/start.log and $T/serve.log"; exit 1; }
}
wait_venue() {  # seconds, condition command...
    local deadline=$((SECONDS + $1)); shift
    while kill -0 "$START_PID" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do
        "$@" >/dev/null 2>&1 && return 0
        sleep 0.2
    done
    return 1
}
app_wrote() {
    local pid; pid=$(app_pid)
    [ -n "$pid" ] && grep -q "run=[0-9]*-$pid line " "$FLOG"/app-*.log 2>/dev/null
}

kill_venue_hard() {
    kill -9 "$START_PID" 2>/dev/null
    ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null
    START_PID=
}

kill_app() {
    local a; a=$(app_pid)
    [ -n "$a" ] && ab_kill_pid KILL "$a" 2>/dev/null
    rm -f "$T/app.pid"
}

# Compare the server's stored "app" rows with the venue's app log files.
# mode "wait": succeed once the server holds everything the venue had when
# the call began (exit 3 = not yet). mode "check": full verification.
verify() {
    python3 -I - "$1" "$DATA" "$VLOG" "${2:-0}" <<'PY'
import glob, json, os, re, sys
mode, data, vlog, target = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
srv = []
for f in sorted(glob.glob(os.path.join(data, "**", "smoke", "log-*.jsonl"), recursive=True)):
    for ln in open(f, encoding="utf-8", errors="replace"):
        try:
            j = json.loads(ln)
        except Exception:
            print("  torn row in %s: %r" % (f, ln[:80])); sys.exit(1)
        if j.get("src") == "app":
            srv.append(j.get("text", ""))
ven = []
paths = glob.glob(os.path.join(vlog, "*", "logs*", "app-*.log"))
# The direct URL precedes the proxy URL. Lexical path order puts logs-2/
# before logs/, so order the generations explicitly, then their day files.
paths.sort(key=lambda p: (os.path.basename(os.path.dirname(p)) != "logs", p))
for f in paths:
    # "drop-me" lines are refused on their own (413) and dropped by design (i).
    ven += [l for l in open(f, encoding="utf-8", errors="replace").read().split("\n")
            if l and not l.startswith("drop-me ")]
if mode == "count":
    print(len(ven)); sys.exit(0)
if not srv:
    sys.exit(3 if mode == "wait" else 1)
try:
    k = ven.index(srv[0])
except ValueError:
    print("  first server row not found on the venue: %r" % srv[0]); sys.exit(1)
covered = k + len(srv)
if mode == "wait":
    sys.exit(0 if covered >= target else 3)
bad = None
for i, s in enumerate(srv):
    if k + i >= len(ven) or ven[k + i] != s:
        bad = i; break
if bad is not None:
    exp = ven[k + bad] if k + bad < len(ven) else None
    print("  mismatch at server row %d: got %r, venue has %r" % (bad, srv[bad], exp))
    seen = {}
    for s in srv:
        seen[s] = seen.get(s, 0) + 1
    dups = [s for s, n in seen.items() if n > 1]
    missing = [v for v in ven[k:covered] if v not in seen]
    print("  duplicates: %d (e.g. %r), missing: %d (e.g. %r)" %
          (len(dups), dups[:2], len(missing), missing[:2]))
    sys.exit(1)
# Per run: numbers start at 1 (or continue from the anchor) with no gap/dup.
runs = {}
for s in srv:
    m = re.match(r"run=(\S+) line (\d+)$", s)
    if m:
        runs.setdefault(m.group(1), []).append(int(m.group(2)))
for r, nums in runs.items():
    if nums != list(range(nums[0], nums[0] + len(nums))):
        print("  run %s not contiguous" % r); sys.exit(1)
print("  %d rows, %d runs, exactly once and in order (venue has %d lines from the first shipped one)"
      % (len(srv), len(runs), len(ven) - k))
PY
}

settle_and_check() {  # $1 = scenario name
    local target rc=3
    target=$(verify count)
    ab_wait_until 90 verify wait "$target"; rc=$?
    local out
    if [ $rc -ne 0 ]; then
        out="  server did not catch up with the venue's $target lines within 90 s"
        verify check >/dev/null
    else
        out=$(verify check); rc=$?
    fi
    if [ $rc -eq 0 ]; then
        RESULTS+=("PASS $1"); log "PASS $1"
    else
        RESULTS+=("FAIL $1"); log "FAIL $1"; FAILS=$((FAILS + 1))
    fi
    echo "$out"
}

# ---------------------------------------------------------------------------
log "temp dir $T, serve port $PORT"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
LTOKEN=$("$SBIN" token agent new logcheck --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] && [ -n "$LTOKEN" ] || { echo "token minting failed" >&2; exit 1; }
start_serve
start_venue

# a. baseline. Runs past the venue's first lazy cursor save (60 s), so the
# restart in (c) resumes from a saved, lagging cursor.
log "a. baseline: waiting for the lazy cursor save"
deadline=$((SECONDS + 120))
while kill -0 "$START_PID" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do
    [ -s "$FLOG/push-cursor.json" ] && break
    sleep 0.2
done
[ -s "$FLOG/push-cursor.json" ] || { log "FAIL push-cursor.json never appeared; see $T/start.log"; exit 1; }
settle_and_check "a. baseline"

log "b. kill -9 serve, 10 s down, restart"
stop_serve 9
sleep 10
start_serve
settle_and_check "b. serve killed and restarted"

log "c. kill -9 start and its app, restart with the same state"
[ -f "$FLOG/push-cursor.json" ] && echo "  saved cursor: $(cat "$FLOG/push-cursor.json")"
kill_venue_hard
sleep 2            # the orphaned app writes lines past the server's position
kill_app
start_venue
settle_and_check "c. start killed and restarted (lagging cursor)"
grep -h '\[log\] server holds' "$FLOG"/anchorbolt-*.log | tail -1 | sed 's/^/  venue: /'

log "d. restore serve's data dir from a copy taken 10 s earlier"
stop_serve TERM
rm -rf "$T/data-snap"; cp -a "$DATA" "$T/data-snap"
start_serve
sleep 10
stop_serve TERM
rm -rf "$DATA"; mv "$T/data-snap" "$DATA"
start_serve
settle_and_check "d. data dir restored from an older copy"
grep -h '\[log\] server holds' "$FLOG"/anchorbolt-*.log | tail -1 | sed 's/^/  venue: /'

if [ "$(id -u)" = 0 ]; then
    SKIPS=$((SKIPS + 1))
    RESULTS+=("SKIP e. write failure: running as root, chmod does not block")
    log "SKIP e. write failure: running as root"
else
    log "e. app content dir and log file unwritable for 10 s"
    CDIR=$(dirname "$(ls "$DATA"/apps/smoke/log-*.jsonl "$DATA"/smoke/log-*.jsonl 2>/dev/null | head -1)")
    chmod a-w "$CDIR"/log-*.jsonl "$CDIR"
    sleep 10
    chmod u+w "$CDIR" "$CDIR"/log-*.jsonl
    grep -h "NOT stored" "$T/serve.log" | tail -1 | sed 's/^/  serve: /'
    settle_and_check "e. write failure on the server"
fi

log "g. venue cursor file corrupted (unsent lines behind it)"
kill_venue_hard
sleep 3            # the orphaned app keeps writing lines nobody shipped
kill_app
echo '{"app": {"file": ' > "$FLOG/push-cursor.json"
start_venue
settle_and_check "g. corrupt venue cursor repaired by the server position"
grep -h 'push cursor .* unreadable' "$FLOG"/anchorbolt-*.log | tail -1 | sed 's/^/  venue: /'

# A fault-injecting proxy in front of serve for h to k. $T/proxy.mode says
# what it does to POST /api/v/<app>/log: "pass", "400" (a plain, empty 400, as
# a proxy or a bad app id gives), "503", or "413 <bytes>" (bodies over that
# size). "413first <src>" passes until that log had one request accepted and
# then answers 413 to every log request of any app. Everything else is passed
# through.
cat > "$T/proxy.py" <<'PY'
import http.client, http.server, json, sys
port, upstream, modefile = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
taken = set()
HOP = {"connection", "keep-alive", "expect", "transfer-encoding", "host", "content-length"}
class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def reply(self, status, body=b"", ctype=None):
        self.send_response(status)
        if ctype: self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.close_connection = True
    def handle_any(self):
        n = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(n) if n else b""
        try: mode = open(modefile).read().split()
        except OSError: mode = ["pass"]
        first = mode[:1] == ["413first"] and self.path.endswith("/log")
        if first and mode[1] in taken:
            return self.reply(413, b"<html>413 Request Entity Too Large " + b"." * 150 + b"</html>", "text/html")
        if self.command == "POST" and self.path.endswith("/log") and mode:
            if mode[0] == "400": return self.reply(400)
            if mode[0] == "503": return self.reply(503, b"down", "text/plain")
            if mode[0] == "413" and len(body) > int(mode[1]):
                return self.reply(413, b"<html>413 Request Entity Too Large</html>", "text/html")
        try:
            c = http.client.HTTPConnection("127.0.0.1", upstream, timeout=30)
            hdrs = {k: v for k, v in self.headers.items() if k.lower() not in HOP}
            c.request(self.command, self.path, body=body, headers=hdrs)
            r = c.getresponse()
            data = r.read()
            if first and r.status == 200: taken.add(json.loads(body).get("src"))
            self.reply(r.status, data, r.getheader("Content-Type"))
            c.close()
        except Exception:
            self.reply(502, b"bad gateway", "text/plain")
    do_GET = do_POST = handle_any
http.server.ThreadingHTTPServer.daemon_threads = True
http.server.ThreadingHTTPServer(("127.0.0.1", port), H).serve_forever()
PY
proxy_mode() { echo "$*" > "$T/proxy.mode"; }

proxy_mode pass
python3 -I "$T/proxy.py" "$PROXY_PORT" "$PORT" "$T/proxy.mode" >> "$T/proxy.log" 2>&1 &
PROXY_PID=$!; ab_track_pid "$PROXY_PID"
proxy_ready=0
deadline=$((SECONDS + 30))
while kill -0 "$PROXY_PID" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do
    curl -s --max-time 2 -o /dev/null "http://127.0.0.1:$PROXY_PORT/" && { proxy_ready=1; break; }
    sleep 0.2
done
[ "$proxy_ready" = 1 ] || { log "FAIL proxy did not start; see $T/proxy.log"; exit 1; }
log "h. a plain 400 on the log endpoint (a proxy) for 10 s: lines kept and resent"
# A different URL owns a different folder. Drain this one before switching;
# the fault-injection checks still account for every line from both folders.
kill -TERM "$START_PID"
ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
settle_and_check "h. direct connection drained before the URL changes"
FLOG=$(ab_log_folder "$VLOG" "$T/app/smokeapp" 2)
VURL=http://127.0.0.1:$PROXY_PORT
start_venue
proxy_mode 400
wait_venue 30 grep -q 'server rejected app log batch .*HTTP 400, empty body' "$T/start.log" || {
    log "FAIL proxy's HTTP 400 never reached the venue; see $T/proxy.log and $T/start.log"; exit 1;
}
sleep 10
proxy_mode pass
settle_and_check "h. plain 400 from a proxy: no lines lost"
N400=$(cat "$FLOG"/anchorbolt-*.log | grep -c 'server rejected app log batch .*HTTP 400, empty body')
grep -h 'server rejected app log batch' "$FLOG"/anchorbolt-*.log | head -1 | sed 's/^/  venue: /'
if [ "$N400" = 1 ]; then RESULTS+=("PASS h. the 400 said once"); log "PASS h. the 400 said once"
else RESULTS+=("FAIL h. the 400 said $N400 times"); log "FAIL h. the 400 said $N400 times"; FAILS=$((FAILS + 1)); fi

# The oversized line is refused while the same log takes small requests (the
# venue drops a line only then).
log "i. 413 for log bodies over 3000 bytes: batches split, one oversized line dropped"
proxy_mode 503     # build a backlog bigger than one full batch (500 lines)
BACKLOG_TARGET=$(( $(verify count) + 501 ))
backlog_ready() { [ "$(verify count)" -ge "$BACKLOG_TARGET" ]; }
wait_venue 120 backlog_ready || { log "FAIL app never built a 501-line backlog; see $T/start.log and $FLOG"; exit 1; }
python3 -I -c 'import glob, sys
f = sorted(glob.glob(sys.argv[1] + "/app-*.log"))[-1]
with open(f, "a") as o: o.write("drop-me " + "x" * 60000 + "\n")' "$FLOG"
proxy_mode 413 3000
wait_venue 90 grep -q 'server refused a single app log line of 600[0-9][0-9] bytes as too large' "$T/start.log" || {
    log "FAIL oversized app log line was never refused; see $T/start.log"; exit 1;
}
settle_and_check "i. 413: batches split, every line arrives"
NSPLIT=$(grep -c 'server refused app log batch .* as too large (HTTP 413' "$T/start.log")
NDROP=$(cat "$FLOG"/anchorbolt-*.log | grep -c 'server refused a single app log line of 600[0-9][0-9] bytes as too large')
grep -h 'app log .* as too large' "$T/start.log" | head -2 | sed 's/^/  venue: /'
if [ "$NSPLIT" -ge 1 ] && [ "$NDROP" = 1 ]; then
    RESULTS+=("PASS i. split $NSPLIT times, the oversized line dropped once"); log "PASS i. split and drop said"
else
    RESULTS+=("FAIL i. splits $NSPLIT, drops $NDROP"); log "FAIL i. splits $NSPLIT, drops $NDROP"; FAILS=$((FAILS + 1))
fi
proxy_mode pass

log "j. 413 for every log body for 15 s (a proxy that refuses even one line): nothing dropped"
# Count, inject the fault and time in the same helper, so its startup is not
# in the 15-second refusal window.
SUPS=$(python3 -I - "$FLOG" "$T/proxy.mode" <<'PYWAIT'
import pathlib, sys, time
root = pathlib.Path(sys.argv[1])
def count():
    return sum(f.read_bytes().count(b"\n") for f in root.glob("anchorbolt-*.log"))
first = count()
pathlib.Path(sys.argv[2]).write_text("413 0\n")
end = time.monotonic() + 15
while time.monotonic() < end:
    time.sleep(max(0, end - time.monotonic()))
last = count()
pathlib.Path(sys.argv[2]).write_text("pass\n")
print(first, last)
PYWAIT
)
read -r SUP0 SUP1 <<<"$SUPS"
proxy_mode pass
settle_and_check "j. 413 on every body: no lines lost"
NDROPJ=$(cat "$FLOG"/anchorbolt-*.log "$T/start.log" | grep -c 'server refused a single .* log line .*HTTP 413')
grep -h 'rejected app log batch .*HTTP 413' "$FLOG"/anchorbolt-*.log | head -1 | sed 's/^/  venue: /'
echo "  supervisor log grew by $((SUP1 - SUP0)) lines during the 15 s; drop notes since i: $((NDROPJ - 2 * NDROP))"
if [ $((SUP1 - SUP0)) -le 5 ] && [ "$NDROPJ" = $((2 * NDROP)) ]; then
    RESULTS+=("PASS j. nothing dropped, supervisor log quiet"); log "PASS j. nothing dropped, supervisor log quiet"
else
    RESULTS+=("FAIL j. supervisor log +$((SUP1 - SUP0)), drop notes $NDROPJ"); log "FAIL j"; FAILS=$((FAILS + 1))
fi

log "k. every log request refused right after the first one of a new app; then a line too large as the first one of a start"
kill -TERM "$START_PID"; ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
STOKEN=$("$SBIN" token agent new small --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
mkdir -p "$T/app-small"; cp "$T/app/smokeapp" "$T/app-small/smokeapp"
SLOG=$(ab_log_folder "$VLOG" "$T/app-small/smokeapp")
start_small() {
    rm -f "$T/app.pid"
    "$BIN" start -p "$T/app-small/smokeapp" --server "$VURL" --token "$STOKEN" --no-screenshots \
        --watchdog-timeout 3 --port "$MCP_PORT" --log-dir "$VLOG" >> "$T/small.log" 2>&1 &
    START_PID=$!; ab_track_pid "$START_PID"
}
# Lines of one log on the venue against the server's: "all" (each stored once,
# except drop-me and the last ones, still under way), "has TEXT" (stored once),
# "after" (a line written after drop-me is stored).
small() {
    python3 -I - "$SLOG" "$DATA/apps/small" "$@" <<'PY'
import collections, glob, json, sys
folder, app, src, what = sys.argv[1:5]
rows = collections.Counter(json.loads(l)["text"] for f in glob.glob(app + "/log-*.jsonl")
                           for l in open(f) if json.loads(l)["src"] == src)
if what == "has":
    sys.exit(0 if sum(n for t, n in rows.items() if sys.argv[5] in t) == 1 else 1)
if what == "after":
    text = "".join(open(f).read() for f in sorted(glob.glob(folder + "/app-*.log")))
    sys.exit(0 if any(rows[l] for l in text.rpartition("drop-me ")[2].split("\n")[1:] if l) else 1)
mine = [l for f in sorted(glob.glob(folder + ("/app-*.log" if src == "app" else "/anchorbolt-*.log")))
        for l in open(f).read().split("\n") if l and not l.startswith("drop-me")]
last = max((i for i, l in enumerate(mine) if rows[l]), default=-1)
bad = [l for l in mine[:last + 1] if rows[l] != 1]
print("  %s: %d of %d lines on the server, %d missing or twice before the last one" % (src, last + 1, len(mine), len(bad)))
for l in bad[:3]: print("    " + l[:150])
sys.exit(1 if bad or last < 0 else 0)
PY
}
small_check() {  # text, command...
    local what=$1; shift
    if "$@"; then RESULTS+=("PASS $what"); log "PASS $what"
    else RESULTS+=("FAIL $what"); log "FAIL $what (see $T/small.log)"; FAILS=$((FAILS + 1)); fi
}
proxy_mode 413first sup
start_small
# The note about the refused app log is longer than all the supervisor sent so far.
wait_venue 60 grep -q 'server rejected app log batch .*HTTP 413' "$T/small.log" || { log "FAIL no refusal reached the venue; see $T/small.log"; exit 1; }
sleep 5   # the supervisor log has been refused, too
proxy_mode pass
small_check "k. the supervisor's note about the refusal arrives" wait_venue 90 small sup has 'server rejected app log batch'
small_check "k. the app log goes on" wait_venue 90 small sup has 'server takes app log batches again'
small_check "k. nothing dropped" eval '! grep -q "server refused a single" "$T/small.log"'
kill -TERM "$START_PID"; ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null
small_check "k. every supervisor line stored once" small sup all
python3 -I -c 'import glob, sys
f = sorted(glob.glob(sys.argv[1] + "/app-*.log"))[-1]
with open(f, "a") as o: o.write("drop-me " + "y" * 60000 + "\n")' "$SLOG"
proxy_mode 413 3000
start_small
small_check "k. a line too large at the head of the log is dropped" \
    wait_venue 90 grep -q 'server refused a single app log line of 600[0-9][0-9] bytes as too large' "$T/small.log"
small_check "k. the lines after it arrive" wait_venue 90 small app after
proxy_mode pass
kill -TERM "$START_PID"; ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
small_check "k. one line dropped in all" [ "$(grep -c 'server refused a single' "$T/small.log")" = 1 ]
small_check "k. every app line but that one stored once" small app all

# f. Protocol checks with curl against a second app id ("logcheck").
log "f. protocol ranges and version independence; chained batches"
VER=$("$SBIN" --version | awk '{print $2}')
post() {  # $1 = JSON body; prints "<status> <body>"
    curl -s -o "$T/resp" -w '%{http_code}' -X POST "$URL/api/v/logcheck/log" \
        -H "Authorization: Bearer $LTOKEN" -H 'Content-Type: application/json' -d "$1"
    echo " $(cat "$T/resp")"
}
FIELDS=$AB_PROTO_JSON',"version":"'$VER'"'
FF=0
expect() {  # $1 = description, $2 = got, $3 = regex
    if [[ "$2" =~ $3 ]]; then echo "  ok   $1: $2"; else echo "  FAIL $1: $2 (want /$3/)"; FF=$((FF + 1)); fi
}
F=app-2026-01-01.log
# Exercise all six endpoints with an independent app, including log range
# validation, versions that differ/are absent, reply fields and log dedup.
PTOKEN=$("$SBIN" token agent new protoranges --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
if ! python3 -I "$(dirname "$0")/proto-wire-check.py" "$URL" protoranges "$PTOKEN" "$VER" "$T/serve.log"; then
    FF=$((FF + 1))
fi
expect "unknown source" "$(post '{'"$FIELDS"',"prev":null,"src":"gpu","file":"'$F'","end":10,"lines":["X"]}')" \
    '^400 \{"error":"unknown_log_source",.*"ok":false,'"$PROTO_REPLY"
expect "not JSON" "$(post 'not json')" '^400 \{"error":"bad_request",.*"ok":false,'"$PROTO_REPLY"
expect "first batch" "$(post '{'"$FIELDS"',"prev":null,"src":"app","file":"'$F'","end":10,"lines":["L1"]}')" '^200 \{"ok":true,"pos":\{"end":10,"file":"'$F'"\},'"$PROTO_REPLY"'\}$'
expect "resend, reply lost" "$(post '{'"$FIELDS"',"prev":null,"src":"app","file":"'$F'","end":10,"lines":["L1"]}')" '^200 .*"pos":\{"end":10'
expect "next batch" "$(post '{'"$FIELDS"',"prev":{"file":"'$F'","end":10},"src":"app","file":"'$F'","end":20,"lines":["L2"]}')" '^200 .*"pos":\{"end":20'
expect "wrong prev" "$(post '{'"$FIELDS"',"prev":{"file":"'$F'","end":5},"src":"app","file":"'$F'","end":30,"lines":["L3"]}')" '^409 \{"error":"log_moved",.*"ok":false,"pos":\{"end":20,"file":"'$F'"\},'"$PROTO_REPLY"
expect "chained" "$(post '{'"$FIELDS"',"prev":{"file":"'$F'","end":20},"src":"app","file":"'$F'","end":30,"lines":["L3"]}')" '^200 \{"ok":true,"pos":\{"end":30,"file":"'$F'"\},'"$PROTO_REPLY"'\}$'
expect "resend of the last" "$(post '{'"$FIELDS"',"prev":{"file":"'$F'","end":20},"src":"app","file":"'$F'","end":30,"lines":["L3"]}')" '^200 .*"pos":\{"end":30'
expect "null prev" "$(post '{'"$FIELDS"',"prev":null,"src":"app","file":"'$F'","end":40,"lines":["L4"]}')" '^409 .*"error":"log_moved".*"pos":\{"end":30'
expect "reset" "$(post '{'"$FIELDS"',"reset":true,"prev":null,"src":"app","file":"'$F'","end":40,"lines":["L4"]}')" '^200 .*"pos":\{"end":40'
expect "the old log path is gone" "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$URL/api/log/logcheck" \
    -H "Authorization: Bearer $LTOKEN" -H 'Content-Type: application/json' -d '{'"$FIELDS"',"src":"app"}')" '^404$'
LDIR=$(dirname "$(ls "$DATA"/apps/logcheck/log-*.jsonl "$DATA"/logcheck/log-*.jsonl 2>/dev/null | head -1)")
ROWS=$(jq -r 'select(.src=="app") | .text' "$LDIR"/log-*.jsonl | tr '\n' ' ')
expect "stored rows (nothing from the refused ones)" "$ROWS" '^L1 L2 L3 L4 $'
expect "stored position" "$(cat "$LDIR/logpos.json")" '"app":\{"end":40,"file":"'$F'"\}'
if [ "$(id -u)" != 0 ]; then
    chmod a-w "$LDIR"/log-*.jsonl
    expect "write failure" "$(post '{'"$FIELDS"',"prev":{"file":"'$F'","end":40},"src":"app","file":"'$F'","end":50,"lines":["L5"]}')" '^507 \{"error":"storage_full",.*"ok":false'
    chmod u+w "$LDIR"/log-*.jsonl
    expect "after recovery" "$(post '{'"$FIELDS"',"prev":{"file":"'$F'","end":40},"src":"app","file":"'$F'","end":50,"lines":["L5"]}')" '^200 .*"pos":\{"end":50'
else
    SKIPS=$((SKIPS + 1))
    RESULTS+=("SKIP f. write failure and recovery: running as root, chmod does not block")
fi
python3 -I "$(dirname "$0")/abwire.py" frames "$T/rec.frames" \
    '{'"$FIELDS"',"spool":"logsmoke","from":1,"sentAt":'$(($(date +%s) * 1000))'}'
REC=$(curl -s -X POST "$URL/api/v/logcheck/records" -H "Authorization: Bearer $LTOKEN" \
    -H 'Content-Type: application/vnd.anchorbolt.frames' --data-binary @"$T/rec.frames")
expect "records reply carries the protocol range" "$REC" "$PROTO_REPLY"
if [ $FF -eq 0 ]; then RESULTS+=("PASS f. protocol checks"); log "PASS f. protocol checks"
else RESULTS+=("FAIL f. protocol checks ($FF)"); log "FAIL f. protocol checks"; FAILS=$((FAILS + 1)); fi

echo
echo "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
[ $FAILS -eq 0 ]
