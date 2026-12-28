#!/usr/bin/env bash
# App MCP token smoke test (Linux/macOS): `anchorbolt start --mcp-token` supervises
# a tiny fake TrussC app that, like TrussC since #1991, requires
# `Authorization: Bearer $TRUSSC_MCP_TOKEN` on POST /mcp when that variable is
# set (401 otherwise). Checks:
#   a. --mcp-token with a fleet server: the app gets a 64-hex token; every
#      request start makes (health, tools/list, status, alerts, thumbnails,
#      status images, live view, relayed call / list_tools) carries it; a
#      request without it or with a wrong one gets 401; the token file holds
#      it, mode 0600, and is never in a log; a restart gets a new token and
#      rewrites the file; a clean exit removes it
#   b. no flag: the app gets no TRUSSC_MCP_TOKEN, requests carry no header,
#      no token file
#   c. TRUSSC_MCP_TOKEN in start's environment: used as the Bearer (with and
#      without --mcp-token), logged once without the value
#   d. --no-disk --mcp-token: works, writes no token file, says how to connect
#      by hand
#   e. an app that wants a token start does not have: one clear 401 line
#
#   scripts/dev/mcp-token-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports. Needs python3, curl, jq. Takes about a minute and a half.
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
pick_port PORT MCP_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-mcptoken.XXXXXX") || exit 2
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
unset TRUSSC_MCP_TOKEN
STATE_BASE=$(ab_state_base)
DATA=$T/data
VLOG=$T/venue-logs
FLOG=$(ab_log_folder "$VLOG" "$T/app/smokeapp")
URL=http://127.0.0.1:$PORT

SERVE_PID=
START_PID=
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
    ab_cleanup_children || return 1
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}

trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

# The app. Its token is TRUSSC_MCP_TOKEN, or APP_FORCE_TOKEN (a token set in
# the app's code, which wins, as in TrussC). With a token, POST /mcp needs
# "Authorization: Bearer <token>" or gets 401. Every request is logged to
# APP_REQS: {pid, method, tool, auth (the header was right), header (sent at all), status}.
# APP_ENV gets {pid, token} at startup ("token": null = no TRUSSC_MCP_TOKEN).
cat > "$T/app/smokeapp" <<'EOF'
#!/usr/bin/env -S python3 -I
import base64, http.server, json, os, threading, time
port = int(os.environ["TRUSSC_MCP_PORT"])
envtok = os.environ.get("TRUSSC_MCP_TOKEN")
token = os.environ.get("APP_FORCE_TOKEN") or envtok or ""
pid = os.getpid()
with open(os.environ["APP_ENV"], "a") as f:
    f.write(json.dumps({"pid": pid, "token": envtok}) + "\n")
open(os.environ["APP_PIDFILE"], "w").write(str(pid))
import subprocess
with open(os.environ["AB_CHILDREN"], "a") as f:
    f.write("%d %s\n" % (os.getpid(), subprocess.check_output(["ps", "-o", "lstart=", "-p", str(os.getpid())], env=dict(os.environ, LC_ALL="C")).decode().strip()))
reqs = os.environ["APP_REQS"]
lock = threading.Lock()
t0 = time.time()
alerted = [False]
TOOLS = ("tc_get_health", "tc_get_screenshot", "tc_get_alerts", "tc_get_status",
         "tc_get_status_image", "tc_count")
def jpeg(tag):
    jpg = b"\xff\xd8" + ("%s %f" % (tag, time.time())).encode() + b"\xff\xd9"
    return {"content": [{"type": "image", "mimeType": "image/jpeg",
                         "data": base64.b64encode(jpg).decode()},
                        {"type": "text", "text": json.dumps({"width": 64, "height": 48})}]}
def text(obj):
    return {"content": [{"type": "text", "text": json.dumps(obj)}]}
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def reply(self, status, obj):
        body = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
    def do_POST(self):
        req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        m, p = req.get("method"), req.get("params", {})
        name = p.get("name")
        hdr = self.headers.get("Authorization")
        ok = not token or hdr == "Bearer " + token
        with lock, open(reqs, "a") as f:
            f.write(json.dumps({"pid": pid, "method": m, "tool": name, "auth": ok,
                                "header": hdr is not None, "status": 200 if ok else 401}) + "\n")
        if not ok:
            return self.reply(401, {"error": "unauthorized"})
        if m == "tools/list":
            res = {"tools": [{"name": n} for n in TOOLS]}
        elif name == "tc_get_health":
            res = text({"pid": pid, "fps": 60, "width": 640, "height": 480,
                        "uptimeSec": time.time() - t0})
        elif name == "tc_get_screenshot":
            res = jpeg("shot")
        elif name == "tc_get_status_image":
            res = jpeg("cam")
        elif name == "tc_get_status":
            res = text({"values": [{"name": "n", "value": 1}], "images": ["cam"]})
        elif name == "tc_get_alerts":
            res = text({"alerts": [] if alerted[0] else [{"text": "smoke alert"}]})
            alerted[0] = True
        else:
            res = text({"done": name})
        self.reply(200, {"jsonrpc": "2.0", "id": req.get("id"), "result": res})
http.server.ThreadingHTTPServer(("127.0.0.1", port), H).serve_forever()
EOF
chmod +x "$T/app/smokeapp"
export APP_PIDFILE=$T/app.pid APP_REQS=$T/reqs.jsonl APP_ENV=$T/env.jsonl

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
stop_serve() { kill -TERM "$SERVE_PID" 2>/dev/null; ab_wait_or_fail "$SERVE_PID" 20; wait "$SERVE_PID" 2>/dev/null; SERVE_PID=; }
field() { curl -s --max-time 2 "$URL/api/apps" | jq -r ".[] | select(.id == \"smoke\") | $1"; }

# $1 = log file, rest = extra start args. Clears the app's request and env logs.
launch() {
    local lf=$1; shift
    START_LOG=$lf
    rm -f "$T/app.pid"
    : > "$T/reqs.jsonl"
    : > "$T/env.jsonl"
    "$BIN" start -p "$T/app/smokeapp" --port "$MCP_PORT" --watchdog-timeout 30 "$@" >> "$lf" 2>&1 &
    START_PID=$!; ab_track_pid "$START_PID"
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
wait_venue() {  # seconds, condition command...
    local deadline=$((SECONDS + $1)); shift
    while kill -0 "$START_PID" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do
        "$@" >/dev/null 2>&1 && return 0
        sleep 0.2
    done
    return 1
}
wait_log() {  # $1 = file, $2 = fixed string; up to 30 s
    wait_venue 30 grep -qF -- "$2" "$1" || {
        result FAIL "venue never logged '$2'; see $1"; exit 1;
    }
}
req_at_least() { [ "$(nreq "$1")" -ge "$2" ]; }
wait_requests() {
    wait_venue 15 req_at_least "$1" "$2" || {
        result FAIL "app requests never reached $2 for $1; see $START_LOG and $T/reqs.jsonl"; exit 1;
    }
}
stop_start() {
    [ -n "$START_PID" ] || return 0
    kill -TERM "$START_PID" 2>/dev/null; ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
    rm -f "$T/app.pid"
}
env_token() {  # $1 = app pid; prints its TRUSSC_MCP_TOKEN ("null" = none)
    jq -r "select(.pid == $1) | .token" "$T/env.jsonl" | tail -1
}
nreq() {  # jq filter over the request log; prints the count of matches
    jq -c "select($1)" "$T/reqs.jsonl" 2>/dev/null | ab_count
}
token_file() { ls "$STATE_BASE"/smokeapp-*/mcp-token 2>/dev/null | head -1; }
any_token_file() { ls "$STATE_BASE"/smokeapp-*/mcp-token >/dev/null 2>&1; }
mcp_status() {  # $@ = extra curl args; prints the HTTP status of a tools/list
    curl -s --max-time 30 -o /dev/null -w '%{http_code}' -X POST -H 'Content-Type: application/json' "$@" \
        -d '{"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}}' "http://127.0.0.1:$MCP_PORT/mcp"
}
cmd() {  # $1 = JSON body; prints the reply
    curl -s --max-time 30 -X POST -H 'Content-Type: application/json' -d "$1" "$URL/api/command/smoke"
}

# ---------------------------------------------------------------------------
log "temp dir $T, serve port $PORT, mcp port $MCP_PORT, binary $BIN"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] || { echo "token minting failed" >&2; exit 1; }
start_serve

log "a. --mcp-token with a fleet server"
A_LOG=$T/start-a.log
launch "$A_LOG" --mcp-token --server "$URL" --token "$TOKEN" --log-dir "$VLOG" --thumb-interval 1
A=$(wait_app) || { echo "app never started; see $A_LOG" >&2; exit 1; }
wait_log "$A_LOG" "app healthy"
TOK=$(env_token "$A")
check "a. the app got a 64-hex TRUSSC_MCP_TOKEN" eval '[[ "$TOK" =~ ^[0-9a-f]{64}$ ]]'
reported() { [ "$(field .live)" = true ] && [ "$(field '.health.app.pid // .health.venue.pid // empty')" = "$A" ]; }
wait_venue 60 reported || { result FAIL "server never saw this venue/app; see $A_LOG and $T/serve.log"; exit 1; }
R1=$(cmd '{"action":"call","tool":"tc_count"}')
R2=$(cmd '{"action":"list_tools"}')
check "a. relayed call answered" [ "$(jq -r .ok <<<"$R1")" = true ]
check "a. relayed list_tools answered" [ "$(jq -r '.result.tools | length' <<<"$R2" 2>/dev/null)" = 6 ]
SEQ=
live_frame() {
    SEQ=$(curl -s --max-time 2 -o /dev/null -D - "$URL/api/live/smoke" | tr -d '\r' | awk -F': ' 'tolower($1) == "x-live-seq" {print $2}')
    [ -n "$SEQ" ]
}
wait_venue 30 live_frame || { result FAIL "live frames never arrived; see $A_LOG and $T/serve.log"; exit 1; }
check "a. live view delivers frames (seq ${SEQ:-none})" [ -n "$SEQ" ]
for what in 'tools/list' tc_get_health tc_get_status tc_get_status_image tc_get_alerts tc_get_screenshot tc_count; do
    if [ "$what" = tools/list ]; then f='.method == "tools/list"'; else f=".tool == \"$what\""; fi
    wait_requests "$f and .auth" 1
    check "a. $what reached the app with the right Bearer" [ "$(nreq "$f and .auth")" -ge 1 ]
done
check "a. no request from start without the right Bearer ($(nreq '.auth | not') rejected)" \
    [ "$(nreq '.auth | not')" = 0 ]
check "a. no Authorization header -> 401" [ "$(mcp_status)" = 401 ]
check "a. wrong token -> 401" [ "$(mcp_status -H 'Authorization: Bearer nope')" = 401 ]
check "a. the token from the file -> 200" \
    [ "$(mcp_status -H "Authorization: Bearer $(cat "$(token_file)")")" = 200 ]
TF=$(token_file)
check "a. token file next to the supervisor lock" [ -e "$(dirname "$TF")/supervisor.lock" ]
check "a. token file holds the app's token" [ "$(cat "$TF")" = "$TOK" ]
check "a. token file mode 600 (got $(ab_stat "$TF" mode))" [ "$(ab_stat "$TF" mode)" = 600 ]
check "a. start logs where the token file is" grep -qF "read it from $TF" "$A_LOG"
ab_kill_pid KILL "$A" || { result FAIL "app could not be killed for token restart; see $A_LOG"; exit 1; }
B=$(wait_app "$A") || { echo "no restart; see $A_LOG" >&2; exit 1; }
# The restarted app's first healthy poll: a second "app healthy" line.
healthy_twice() { [ "$(grep -cF -- '] app healthy (' "$A_LOG")" -ge 2 ]; }
wait_venue 30 healthy_twice || { result FAIL "restarted app never logged healthy; see $A_LOG"; exit 1; }
TOK2=$(env_token "$B")
check "a. a restart gets a new token" eval '[[ "$TOK2" =~ ^[0-9a-f]{64}$ ]] && [ "$TOK2" != "$TOK" ]'
check "a. the token file follows it" [ "$(cat "$(token_file)")" = "$TOK2" ]
wait_requests ".pid == $B and .tool == \"tc_get_health\" and .auth" 1
check "a. after the restart start still gets through ($(nreq ".pid == $B and (.auth | not)") rejected)" \
    eval '[ "$(nreq ".pid == $B and .tool == \"tc_get_health\" and .auth")" -ge 1 ] && [ "$(nreq ".pid == $B and (.auth | not)")" = 0 ]'
stop_start
check "a. clean exit removes the token file" eval '! any_token_file'
check "a. the token is in no log (start, venue logs, server)" \
    eval 'ls "$FLOG"/anchorbolt-*.log >/dev/null 2>&1 && ! grep -rqF -e "$TOK" -e "$TOK2" "$A_LOG" "$VLOG" "$T/serve.log" "$DATA"'
stop_serve

log "b. no flag"
B_LOG=$T/start-b.log
launch "$B_LOG" --no-server
A=$(wait_app) || { echo "app never started; see $B_LOG" >&2; exit 1; }
wait_log "$B_LOG" "app healthy"
check "b. app healthy" grep -q "app healthy" "$B_LOG"
check "b. the app has no TRUSSC_MCP_TOKEN" [ "$(env_token "$A")" = null ]
check "b. start sends no Authorization header" \
    eval '[ "$(nreq ".header")" = 0 ] && [ "$(nreq "true")" -ge 1 ]'
check "b. no token file" eval '! any_token_file'
check "b. no token notice" eval '! grep -qF -e "mcp-token: the app'"'"'s MCP server requires a token;" -e "using the TRUSSC_MCP_TOKEN from start'"'"'s environment for the app'"'"'s MCP server" "$B_LOG"'
check "b. no Authorization header -> 200 (no token)" [ "$(mcp_status)" = 200 ]
stop_start

FIXED=fixed-smoke-token-0123456789
log "c. TRUSSC_MCP_TOKEN in start's environment, no flag"
C_LOG=$T/start-c.log
TRUSSC_MCP_TOKEN=$FIXED launch "$C_LOG" --no-server
A=$(wait_app) || { echo "app never started; see $C_LOG" >&2; exit 1; }
wait_log "$C_LOG" "app healthy"
check "c. app healthy" grep -q "app healthy" "$C_LOG"
check "c. the app inherited the token" [ "$(env_token "$A")" = "$FIXED" ]
check "c. every request carries it" eval '[ "$(nreq ".auth | not")" = 0 ] && [ "$(nreq ".auth and .header")" -ge 1 ]'
check "c. logged once that an inherited token is used" \
    [ "$(grep -c "using the TRUSSC_MCP_TOKEN from start's environment" "$C_LOG")" = 1 ]
check "c. the value is not logged" eval '! grep -qF "$FIXED" "$C_LOG"'
check "c. no token file without the flag" eval '! any_token_file'
stop_start

log "c. TRUSSC_MCP_TOKEN in start's environment with --mcp-token"
C2_LOG=$T/start-c2.log
TRUSSC_MCP_TOKEN=$FIXED launch "$C2_LOG" --no-server --mcp-token
A=$(wait_app) || { echo "app never started; see $C2_LOG" >&2; exit 1; }
wait_log "$C2_LOG" "app healthy"
check "c. app healthy" grep -q "app healthy" "$C2_LOG"
check "c. the inherited token is used, not a random one" [ "$(env_token "$A")" = "$FIXED" ]
check "c. every request carries it" eval '[ "$(nreq ".auth | not")" = 0 ] && [ "$(nreq ".auth and .header")" -ge 1 ]'
check "c. the token file holds it" [ "$(cat "$(token_file)" 2>/dev/null)" = "$FIXED" ]
stop_start
check "c. clean exit removes the token file" eval '! any_token_file'

log "d. --no-disk --mcp-token"
D_LOG=$T/start-d.log
launch "$D_LOG" --no-server --no-disk --mcp-token
A=$(wait_app) || { echo "app never started; see $D_LOG" >&2; exit 1; }
wait_log "$D_LOG" "app healthy"
TOK=$(env_token "$A")
check "d. app healthy with a random token" eval 'grep -q "app healthy" "$D_LOG" && [[ "$TOK" =~ ^[0-9a-f]{64}$ ]]'
check "d. every request carries it" eval '[ "$(nreq ".auth | not")" = 0 ] && [ "$(nreq ".auth and .header")" -ge 1 ]'
check "d. no token file" eval '! any_token_file'
check "d. says how to connect by hand" grep -q "no-disk mode writes no token file" "$D_LOG"
check "d. the token is not logged" eval '! grep -qF "$TOK" "$D_LOG"'
stop_start

log "e. the app wants a token start does not have"
E_LOG=$T/start-e.log
APP_FORCE_TOKEN=set-in-code launch "$E_LOG" --no-server
A=$(wait_app) || { echo "app never started; see $E_LOG" >&2; exit 1; }
wait_log "$E_LOG" "answered 401"
wait_requests '.status == 401' 2
check "e. one clear 401 line" \
    [ "$(grep -c "the app's MCP server answered 401: it requires a token start does not have" "$E_LOG")" = 1 ]
check "e. requests were refused" [ "$(nreq '.status == 401')" -ge 2 ]
stop_start

log "e. the app does not accept start's token"
E2_LOG=$T/start-e2.log
APP_FORCE_TOKEN=set-in-code launch "$E2_LOG" --no-server --mcp-token
A=$(wait_app) || { echo "app never started; see $E2_LOG" >&2; exit 1; }
wait_log "$E2_LOG" "answered 401"
wait_requests '.status == 401' 2
check "e. one 401 line naming a rejected token" \
    [ "$(grep -c "answered 401: it does not accept start's token" "$E2_LOG")" = 1 ]
stop_start

echo
echo "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
[ $FAILS -eq 0 ]
