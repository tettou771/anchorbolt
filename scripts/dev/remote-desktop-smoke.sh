#!/usr/bin/env bash
# Remote desktop links + descriptions smoke test (Linux/macOS). `anchorbolt start`
# finds fake RustDesk / AnyDesk / TeamViewer / Chrome Remote Desktop installs
# (ANCHORBOLT_TEST_RD_ROOT: the known install paths and PATH are looked up
# under a temp dir, so the real tools on this machine are never run).
# Checks:
#   a. detection: the report reaches serve with the IDs, the alias, versions
#      and RustDesk's server settings; the tools are run only with read-only
#      arguments and without start's secrets in their environment. The
#      report is a record of its own (kind remote-desktop), never inside a
#      heartbeat; serve asks for it in the control reply (want.remoteDesktop),
#      not in the records reply
#   a/g. viewer and share sessions see only tool names; whole API replies,
#      unpacked log exports and viewer fleet MCP replies contain no fixture
#      IDs, alias, server or links (nor versions in /api/apps). Operator and
#      scoped operator reports keep IDs, before and after ID-change events
#   b. secret files: RustDesk.toml is never opened (inotify + atime), while
#      RustDesk2.toml is (the positive control)
#   c. hostile IDs (`123;rm`, `1 2`, `x://y`, very long, empty, an HTML
#      alias) give "ID unknown" and are not stored; a real ID change is an
#      event
#   a/c. start logs what a scan found: one line per change, why an ID could
#      not be read, never the ID or the tool's output
#   d. serve --remote-desktop-links off: no IDs reach the dashboard, and the
#      control reply no longer asks for the report (want.remoteDesktop)
#   e. descriptions: save, 2000-character limit, plain text only, viewer and
#      scoped operator refused, events, not in the fleet MCP
#   f. start --no-disk runs no tool
#   h. the tools run in a private temp dir under the venue's state dir,
#      never in start's cwd: a fake RustDesk that writes get-id/*.log into
#      its cwd (as the real one does on Windows) leaves nothing in start's
#      cwd, and the temp dir is gone once start stops
#   g. IDs stay in the panel: not in the heartbeat history, the fleet MCP or
#      event texts; a tool that floods its output is killed at the timeout
#      and the scan goes on; concurrent description saves keep both
#   i. a separate --open server with no operators shows the reported ID
#      without a cookie
#
#   scripts/dev/remote-desktop-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports. Needs python3, curl, jq; inotifywait is used when present.
# Takes about a minute.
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
for t in python3 curl jq; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done

source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT MCP_PORT BAD_PORT NO_DISK_MCP_PORT OPEN_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-rdesk.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME" "$T/app"
DATA=$T/data
URL=http://127.0.0.1:$PORT

SERVE_PID=
START_PID=
INOTIFY_PID=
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

# A minimal app: answers tc_get_health so start sends full heartbeats.
cat > "$T/app/smokeapp" <<'EOF'
#!/usr/bin/env -S python3 -I
import http.server, json, os, time
port = int(os.environ["TRUSSC_MCP_PORT"])
open(os.environ["APP_PIDFILE"], "w").write(str(os.getpid()))
import subprocess
with open(os.environ["AB_CHILDREN"], "a") as f:
    f.write("%d %s\n" % (os.getpid(), subprocess.check_output(["ps", "-o", "lstart=", "-p", str(os.getpid())], env=dict(os.environ, LC_ALL="C")).decode().strip()))
t0 = time.time()
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        req = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        m, p = req.get("method"), req.get("params", {})
        if m == "tools/list":
            res = {"tools": [{"name": "tc_get_health"}]}
        else:
            res = {"content": [{"type": "text", "text": json.dumps(
                {"pid": os.getpid(), "fps": 60, "uptimeSec": time.time() - t0})}]}
        body = json.dumps({"jsonrpc": "2.0", "id": req.get("id"), "result": res}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
http.server.ThreadingHTTPServer(("127.0.0.1", port), H).serve_forever()
EOF
chmod +x "$T/app/smokeapp"
export APP_PIDFILE=$T/app.pid

# --- the fake tools ---------------------------------------------------------
# Each logs its arguments (and whether start's secrets leaked into its
# environment) to $RD_FAKE/calls.log and prints what $RD_FAKE/<tool>.* holds.
R=$T/rdroot
export RD_FAKE=$T/fake
mkdir -p "$R/usr/bin" "$R/path" "$R/opt/google/chrome-remote-desktop" "$RD_FAKE"
fake_head='#!/bin/sh
printf "%s %s\n" "$$" "$(LC_ALL=C ps -o lstart= -p $$)" >> "$AB_CHILDREN"
tool=$(basename "$0" | tr 'A-Z' 'a-z')
leak=
[ -n "${ANCHORBOLT_TEST_RD_ROOT:-}${ANCHORBOLT_TOKEN:-}${TRUSSC_MCP_TOKEN:-}" ] && leak=" LEAK"
echo "$tool $*$leak" >> "$RD_FAKE/calls.log"'
cat > "$R/usr/bin/rustdesk" <<EOF
$fake_head
case "\$*" in
  --get-id)  mkdir -p get-id && echo log > get-id/rustdesk_rfake.log; pwd >> "\$RD_FAKE/cwd.log"
             cat "\$RD_FAKE/rustdesk.id" || exit 1
             [ ! -e "\$RD_FAKE/hang" ] || exec sleep 30 ;;
  --version) echo 1.4.6 ;;
  *) exit 3 ;;
esac
EOF
FLOOD=RDFLOOD-$(basename "$T")   # marks the flooding child (checked to be gone)
cat > "$R/path/anydesk" <<EOF
$fake_head
case "\$*" in
  --get-id)    cat "\$RD_FAKE/anydesk.id" ;;
  --get-alias) if [ -e "\$RD_FAKE/flood" ]; then
                  yes $FLOOD & flood_pid=\$!
                  printf '%s %s\n' "\$flood_pid" "\$(LC_ALL=C ps -o lstart= -p "\$flood_pid")" >> "\$AB_CHILDREN"
                  wait "\$flood_pid"
              else cat "\$RD_FAKE/anydesk.alias"; fi ;;
  --version)   echo 7.0.2 ;;
  *) exit 3 ;;
esac
EOF
cat > "$R/usr/bin/teamviewer" <<EOF
$fake_head
case "\$*" in
  info) printf '\033[1mTeamViewer                           15.60.3  (DEB)\033[0m\n\n \033[1mTeamViewer ID:\033[0m       1122334455\n' ;;
  *) exit 3 ;;
esac
EOF
echo '#!/bin/sh' > "$R/opt/google/chrome-remote-desktop/chrome-remote-desktop"
chmod +x "$R/usr/bin/rustdesk" "$R/path/anydesk" "$R/usr/bin/teamviewer" \
         "$R/opt/google/chrome-remote-desktop/chrome-remote-desktop"
if [ "$(ab_os)" = macos ]; then
    mkdir -p "$R/Applications/RustDesk.app/Contents/MacOS" \
        "$R/Applications/AnyDesk.app/Contents/MacOS" \
        "$R/Applications/TeamViewer.app/Contents" "$R/Library/Preferences" \
        "$R/Library/PrivilegedHelperTools/ChromeRemoteDesktopHost.app"
    mv "$R/usr/bin/rustdesk" "$R/Applications/RustDesk.app/Contents/MacOS/RustDesk"
    cp "$R/path/anydesk" "$R/Applications/AnyDesk.app/Contents/MacOS/AnyDesk"
    echo ClientID=1122334455 > "$R/Library/Preferences/com.teamviewer.teamviewer.preferences.plist"
    echo CFBundleShortVersionString=15.60.3 > "$R/Applications/TeamViewer.app/Contents/Info.plist"
    cat > "$R/usr/bin/plutil" <<EOF
$fake_head
[ "\$#" = 6 ] && [ "\$1" = -extract ] && [ "\$3 \$4 \$5" = 'raw -o -' ] || exit 3
case "\$2:\$6" in
    ClientID:*/Library/Preferences/com.teamviewer.teamviewer.preferences.plist|\\
    CFBundleShortVersionString:*/Applications/TeamViewer.app/Contents/Info.plist)
        sed -n "s/^\$2=//p" "\$6" ;;
    *) exit 3 ;;
esac
EOF
    chmod +x "$R/usr/bin/plutil"
fi
echo 123456789 > "$RD_FAKE/rustdesk.id"
echo 987654321 > "$RD_FAKE/anydesk.id"
echo studio-pc@ad > "$RD_FAKE/anydesk.alias"

# RustDesk's config: RustDesk2.toml may be read ([options] only); RustDesk.toml
# holds secrets and must never be opened.
RDC=$XDG_CONFIG_HOME/rustdesk
if [ "$(ab_os)" = macos ]; then RDC=$HOME/Library/Preferences/com.carriez.RustDesk; fi
mkdir -p "$RDC"
cat > "$RDC/RustDesk2.toml" <<'EOF'
rendezvous_server = 'rd.example.net:21116'
unlock_pin = 'sentinel-pin'

[options]
custom-rendezvous-server = 'rd.example.net'
api-server = 'http://rd.example.net:21114'
key = 'sentinel-key'
EOF
cat > "$RDC/RustDesk.toml" <<'EOF'
enc_id = 'sentinel'
password = 'sentinel-password'
key_pair = 'sentinel-keypair'
EOF
chmod 600 "$RDC/RustDesk.toml"
# Probe the same filesystem with a sacrificial file; APFS/noatime may not
# update access times at all. Never read the secret file to test the probe.
python3 -I - "$RDC" <<'PYAT'
import os, sys
root = sys.argv[1]
probe = os.path.join(root, "atime-control")
with open(probe, "w") as f: f.write("read control")
for name in ("RustDesk.toml", "RustDesk2.toml", "atime-control"):
    os.utime(os.path.join(root, name), (978307200, 978307200))
PYAT
CONTROL0=$(ab_stat "$RDC/atime-control" atime)
cat "$RDC/atime-control" >/dev/null
ATIME_WORKS=1
[ "$(ab_stat "$RDC/atime-control" atime)" != "$CONTROL0" ] || ATIME_WORKS=0
rm -f "$RDC/atime-control"
ATIME0=$(ab_stat "$RDC/RustDesk.toml" atime)
if command -v inotifywait >/dev/null; then
    LC_ALL=C inotifywait -m -e open -e access --format '%f %e' "$RDC" > "$T/inotify.log" 2> "$T/inotify-ready.log" &
    INOTIFY_PID=$!; ab_track_pid "$INOTIFY_PID"
    DEADLINE=$((SECONDS + 30))
    while [ "$SECONDS" -lt "$DEADLINE" ]; do
        kill -0 "$INOTIFY_PID" 2>/dev/null || break
        grep -q 'Watches established' "$T/inotify-ready.log" && break
        sleep 0.1
    done
    grep -q 'Watches established' "$T/inotify-ready.log" || {
        result FAIL "precondition: inotify monitor did not become ready within 30 s; see $T/inotify-ready.log"; exit 1;
    }
fi

start_serve() {  # extra serve args
    "$SBIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 "$@" >> "$T/serve.log" 2>&1 &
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
stop_start() {
    [ -n "$START_PID" ] || return 0
    kill -TERM "$START_PID" 2>/dev/null; ab_wait_or_fail "$START_PID" 20; wait "$START_PID" 2>/dev/null; START_PID=
    rm -f "$T/app.pid"
}

JAR_OP=$T/op.cookies JAR_VW=$T/viewer.cookies JAR_SC=$T/scoped.cookies
JAR_AD=$T/admin.cookies JAR_SH=$T/share.cookies
apps() { curl -s --max-time 2 -b "$JAR_OP" "$URL/api/apps"; }
rd_events() {
    curl -s --max-time 2 -b "$JAR_OP" "$URL/api/alert/smoke" | jq '[.alerts[] | select(.event == "remote-desktop")] | length'
}
rd() {  # $1 = tool; prints its report entry as JSON ("null" when absent)
    apps | jq -c ".[] | select(.id == \"smoke\") | (.remoteDesktop // []) | map(select(.tool == \"$1\")) | .[0]"
}
wait_rd() {  # $1 = tool, $2 = jq condition on the entry; up to 60 s
    local deadline=$((SECONDS + 60))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$SERVE_PID" 2>/dev/null && kill -0 "$START_PID" 2>/dev/null || break
        [ "$(rd "$1" | jq -r "$2" 2>/dev/null)" = true ] && return 0
        sleep 0.2
    done
    log "precondition: remote desktop report did not arrive; see $T/serve.log and $S_LOG"
    return 1
}
scan_reason() {  # $1 = the current RustDesk failure reason
    grep 'remote desktop scan: ' "$S_LOG" | tail -1 | \
        grep -qF "RustDesk found, but its ID could not be read: $1;"
}
# The scan lines in the order they came, without what stands before each: start's console,
# and the supervisor log as the server gives it to a viewer.
scan_lines() { grep -o 'remote desktop scan: .*' "$S_LOG"; }
server_scan_lines() {
    curl -sf --max-time 5 -b "$JAR_VW" "$URL/api/log/smoke" | jq -r '.lines[].text' | grep -o 'remote desktop scan: .*'
}
server_has_scan_lines() { [ "$(server_scan_lines)" = "$(scan_lines)" ]; }
scan_count() { grep -c '^rustdesk --get-id' "$RD_FAKE/calls.log"; }
scanned_twice() { [ "$(scan_count)" -ge "$1" ]; }
require_scans() {
    ab_wait_until 30 scanned_twice "$1" || {
        result FAIL "precondition: hostile ID was not scanned twice within 30 s; see $S_LOG"; exit 1;
    }
}
venue_live() {
    apps | jq -e --arg pid "$(app_pid)" '.[] | select(.id == "smoke") | .live and ((.health.app.pid | tostring) == $pid)' >/dev/null
}
require_live() {
    local deadline=$((SECONDS + 30))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$START_PID" 2>/dev/null && kill -0 "$SERVE_PID" 2>/dev/null || break
        venue_live && return 0
        sleep 0.2
    done
    result FAIL "precondition: venue did not report live within 30 s; see $S_LOG and $T/serve.log"; exit 1
}
scans_quiet() {
    local count now; count=$(ab_count < "$RD_FAKE/calls.log"); now=$(ab_date now ms)
    if [ "$count" != "$C1" ]; then C1=$count; QUIET_SINCE=$now; fi
    [ $((now - QUIET_SINCE)) -ge 6000 ]
}
no_flood() { ! pgrep -f "$FLOOD" >/dev/null; }
post() {  # $1 = cookie jar, $2 = path, $3 = JSON; prints the HTTP status
    curl -s -o "$T/post.out" -w '%{http_code}' -b "$1" -X POST -H 'Content-Type: application/json' \
        -d "$3" "$URL$2"
}
login() {  # $1 = jar, $2 = operator token
    curl -s -o /dev/null -c "$1" -X POST -H 'Content-Type: application/json' \
        -d "{\"token\":\"$2\"}" "$URL/api/login"
}

mcp() {  # $1 = tool, $2 = arguments JSON, $3 = token (optional), rest = curl options
    curl -s --max-time 10 -H "Authorization: Bearer ${3:-$OP}" -X POST -H 'Content-Type: application/json' \
        -d "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"$1\",\"arguments\":$2}}" \
        ${4+"${@:4}"} "$URL/mcp"
}

rd_search() {  # file, format (apps/json/zip), absent/present, current RustDesk ID
    python3 -I - "$@" <<'PYSEARCH'
import sys, zipfile
path, kind, mode, current = sys.argv[1:]
fixtures = ["123456789", current, "998877665", "555666777", "987654321",
            "1122334455", "studio-pc@ad", "rd.example.net", "rustdesk://", "anydesk:"]
versions = ["1.4.6", "7.0.2", "15.60.3"] if kind == "apps" else []
if kind == "zip":
    with zipfile.ZipFile(path) as archive:
        entries = archive.infolist()
        assert entries, "empty export"
        bodies = [entry.filename.encode() + b"\n" + archive.read(entry) for entry in entries]
else:
    with open(path, "rb") as f:
        bodies = [f.read()]
def found(value):
    return any(value.encode() in body for body in bodies)
if mode == "present":
    assert all(found(value) for value in [current, "987654321", "1122334455",
                                         "studio-pc@ad", "rd.example.net"] + versions)
else:
    assert not any(found(value) for value in fixtures + versions)
PYSEARCH
}

rd_json() { jq -e "$@" > /dev/null; }

rd_visibility() {  # section, current RustDesk ID
    local section=$1 current=$2 who jar path code kind today tool args searched
    today=$(date '+%Y-%m-%d')
    for who in operator scoped-operator; do
        jar=$JAR_OP; [ "$who" != scoped-operator ] || jar=$JAR_SC
        code=$(curl -s --max-time 10 -b "$jar" -o "$T/rd-apps.json" -w '%{http_code}' "$URL/api/apps")
        check "$section. $who /api/apps: HTTP 200" [ "$code" = 200 ]
        check "$section. $who /api/apps: smoke is present with its current IDs" \
            rd_json --arg id "$current" 'any(.[]; .id == "smoke" and
                any(.remoteDesktop[]; .tool == "rustdesk" and .id == $id) and
                any(.remoteDesktop[]; .tool == "anydesk" and .id == "987654321") and
                any(.remoteDesktop[]; .tool == "teamviewer" and .id == "1122334455"))' "$T/rd-apps.json"
        check "$section. $who whole /api/apps: fixture IDs, alias, server and versions found (positive control)" \
            rd_search "$T/rd-apps.json" apps present "$current"
    done
    for who in viewer share; do
        jar=$JAR_VW; [ "$who" != share ] || jar=$JAR_SH
        for path in /api/apps /api/me /api/tenant /api/alert/smoke /api/history/smoke \
                    /api/log/smoke "/api/log/smoke?date=$today" /api/logdays/smoke \
                    /api/days/smoke "/api/alert/smoke?date=$today" "/api/history/smoke?date=$today" \
                    /api/thumbtimes/smoke '/api/logdownload/smoke?range=all'; do
            code=$(curl -s --max-time 10 -b "$jar" -o "$T/rd-answer" -w '%{http_code}' "$URL$path")
            check "$section. $who $path: HTTP 200" [ "$code" = 200 ]
            kind=json
            searched="whole $path"
            if [ "$path" = /api/apps ]; then
                kind=apps
                searched="whole $path (including fixture versions)"
                check "$section. $who /api/apps: smoke has exactly four tool-only entries" \
                    rd_json '[.[] | select(.id == "smoke")] | length == 1 and
                        (.[0].remoteDesktop | sort_by(.tool)) ==
                        (["rustdesk", "anydesk", "teamviewer", "chrome-remote-desktop"] |
                         map({tool:.}) | sort_by(.tool))' "$T/rd-answer"
            fi
            case "$path" in /api/logdownload/*) kind=zip; searched="$path unpacked ZIP entries" ;; esac
            check "$section. $who $searched: no fixture IDs, alias, server or links" \
                rd_search "$T/rd-answer" "$kind" absent "$current"
        done
    done
    for tool in list_apps get_events get_health_history tail_logs search_logs; do
        case "$tool" in
            list_apps) args='{}' ;;
            get_events) args='{"app":"smoke","limit":500}' ;;
            get_health_history) args='{"app":"smoke","entries":60}' ;;
            tail_logs) args='{"app":"smoke","lines":500}' ;;
            search_logs) args='{"app":"smoke","query":"","days":7,"limit":500}' ;;
        esac
        code=$(mcp "$tool" "$args" "$VW" -o "$T/rd-mcp.json" -w '%{http_code}')
        check "$section. viewer MCP $tool: HTTP 200" [ "$code" = 200 ]
        check "$section. viewer MCP $tool: nonempty answer without an error" \
            rd_json '(has("error") | not) and
                (.result | .isError != true and (.content | length > 0))' "$T/rd-mcp.json"
        check "$section. viewer whole MCP $tool reply: no fixture IDs, alias, server or links" \
            rd_search "$T/rd-mcp.json" json absent "$current"
    done
}

# ---------------------------------------------------------------------------
log "temp dir $T, serve port $PORT, binary $BIN"
TOKEN=$("$SBIN" token agent new smoke --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] || { echo "token minting failed" >&2; exit 1; }
OTOKEN=$("$SBIN" token agent new other --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
VER=$("$SBIN" --version | awk '{print $2}')
# Direct venue requests as app "other" (docs/PROTOCOL.md): a control poll's
# want, and a records request's reply.
want() {
    curl -s -X POST -H "Authorization: Bearer $OTOKEN" -H 'Content-Type: application/json' \
        -d '{'"$AB_PROTO_JSON"',"version":"'"$VER"'","run":"rdprobe","uptime":5,"ack":[],"results":[]}' \
        "$URL/api/v/other/control" | jq -c '.want'
}
records_reply() {
    local now; now=$(ab_date now ms)
    python3 -I "$(dirname "$0")/abwire.py" frames "$T/rec.bin" \
        '{'"$AB_PROTO_JSON"',"version":"'"$VER"'","spool":"rdprobe","from":1,"sentAt":'$now'}' \
        '{"seq":1,"at":'$now',"kind":"heartbeat","responding":true,"screenshots":true}' 'json:{"app":{"fps":1}}'
    curl -s -X POST -H "Authorization: Bearer $OTOKEN" -H 'Content-Type: application/vnd.anchorbolt.frames' \
        --data-binary @"$T/rec.bin" "$URL/api/v/other/records"
}
OP=$("$SBIN" token operator new opa --role operator --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1)
VW=$("$SBIN" token operator new vw --role viewer --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1)
SC=$("$SBIN" token operator new narrow --role operator --scope app:smoke --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1)
AD=$("$SBIN" token operator new rdadmin --role admin --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1)
start_serve
login "$JAR_OP" "$OP"; login "$JAR_VW" "$VW"; login "$JAR_SC" "$SC"
login "$JAR_AD" "$AD"
check "a. admin creates a share link" \
    [ "$(post "$JAR_AD" /api/admin/share/new '{"scope":["app:smoke"]}')" = 200 ]
SH=$(jq -er '.token | select(type == "string" and startswith("sh-"))' "$T/post.out") || exit 1
login "$JAR_SH" "$SH"
check "a. share login sets its own abshare cookie" \
    awk '$6 == "abshare" && $7 != "" { found = 1 } END { exit !found }' "$JAR_SH"

log "a. detection"
FLOG=$(ab_log_folder "$T/venue-logs" "$T/app/smokeapp")
S_LOG=$T/start.log
VCWD=$T/venue-cwd   # start's cwd: the tools must not write here (h)
mkdir -p "$VCWD"
(cd "$VCWD" && ANCHORBOLT_TEST_RD_ROOT=$R ANCHORBOLT_TEST_RD_INTERVAL_SEC=2 \
    exec "$BIN" start -p "$T/app/smokeapp" --port "$MCP_PORT" --server "$URL" --token "$TOKEN" \
    --log-dir "$T/venue-logs" --thumb-interval 0 >> "$S_LOG" 2>&1) &
START_PID=$!; ab_track_pid "$START_PID"
check "a. RustDesk ID reaches serve" wait_rd rustdesk '.id == "123456789"'
E=$(rd rustdesk)
check "a. RustDesk version" [ "$(jq -r .version <<<"$E")" = 1.4.6 ]
check "a. RustDesk server settings from RustDesk2.toml" \
    [ "$(jq -r '[.config, .server, .apiServer] | join(" ")' <<<"$E")" = "true rd.example.net http://rd.example.net:21114" ]
check "a. no other RustDesk2.toml value reaches serve" \
    eval '! apps | grep -q -e sentinel -e "21116"'
E=$(rd anydesk)
check "a. AnyDesk: ID, alias, version" \
    [ "$(jq -r '[.id, .alias, .version] | join(" ")' <<<"$E")" = "987654321 studio-pc@ad 7.0.2" ]
if [ "$(ab_os)" = macos ]; then
    rm "$R/Applications/AnyDesk.app/Contents/MacOS/AnyDesk"
    echo 998877665 > "$RD_FAKE/anydesk.id"
    check "a. AnyDesk PATH fallback after removing the app bundle" wait_rd anydesk '.id == "998877665" and .version == "7.0.2" and .alias == "studio-pc@ad"'
    echo 987654321 > "$RD_FAKE/anydesk.id"
    check "a. AnyDesk PATH ID restored" wait_rd anydesk '.id == "987654321"'
    two_events() { [ "$(rd_events)" = 2 ]; }
    check "a. AnyDesk ID change and restore: two events" ab_wait_until 10 two_events
fi
E=$(rd teamviewer)
TV_SOURCE="'info' (colour codes stripped)"
[ "$(ab_os)" != macos ] || TV_SOURCE="plutil (preferences and app Info.plist)"
check "a. TeamViewer from $TV_SOURCE: ID and version" \
    [ "$(jq -r '[.id, .version] | join(" ")' <<<"$E")" = "1122334455 15.60.3" ]
check "a. Chrome Remote Desktop: installed, no ID" \
    [ "$(rd chrome-remote-desktop | jq -c .)" = '{"tool":"chrome-remote-desktop"}' ]
check "a. remoteDesktop is kept out of health" \
    [ "$(apps | jq '.[] | select(.id == "smoke") | .health | has("remoteDesktop")')" = false ]
SPOOL=$(cat "$FLOG"/spool/rec-*.jsonl 2>/dev/null)
check "a. the report is spooled as its own record (kind remote-desktop), no heartbeat carries it" \
    eval 'grep -q "\"kind\":\"remote-desktop\"" <<<"$SPOOL" && ! grep "\"kind\":\"heartbeat\"" <<<"$SPOOL" | grep -q -e remoteDesktop -e 123456789'
W=$(want)
check "a. the control reply asks for the report (want $W)" [ "$(jq -r '.remoteDesktop' <<<"$W")" = true ]
RR=$(records_reply)
check "a. the records reply does not ask (stored, no remoteDesktop: $RR)" \
    eval '[ "$(jq -r ".ok" <<<"$RR")" = true ] && [ "$(jq "has(\"remoteDesktop\")" <<<"$RR")" = false ]'

check "a. at least three RustDesk scans" ab_wait_until 30 scanned_twice 3
check "a. one unchanged scan summary, with all four tools" \
    eval '[ "$(grep -c "remote desktop scan: " "$S_LOG")" = 1 ] && grep -q "remote desktop scan: RustDesk found; AnyDesk found; TeamViewer found; Chrome Remote Desktop found$" "$S_LOG"'

check "a. the scan summary is in the supervisor log on the server, once" ab_wait_until 30 server_has_scan_lines
check "a. the scan summary is not an event" \
    eval '! curl -sf --max-time 2 -b "$JAR_OP" "$URL/api/alert/smoke" | grep -qF "remote desktop scan: "'

rd_visibility a 123456789

log "c. hostile IDs"
RD_EVENTS=$(rd_events)
N_BEFORE=$(grep -c 'remote desktop\|remote-desktop' "$T/serve.log")
for bad in '123;rm' '1 2' 'x://y' "$(printf '9%.0s' $(seq 2000))" '' '12345678901234567890' \
           'abc"><img src=x onerror=alert(1)>' "\$(touch $T/pwned)" '1234567;'; do
    printf '%s\n' "$bad" > "$RD_FAKE/rustdesk.id"
    SCAN_TARGET=$(( $(scan_count) + 2 ))
    require_scans "$SCAN_TARGET"
    short=${bad:0:20}
    check "c. RustDesk ID '$short' (${#bad} chars) -> ID unknown" \
        wait_rd rustdesk '(has("id") | not) and .tool == "rustdesk"'
    REASON="no valid ID in its output"
    [ -n "$bad" ] || REASON="no output"
    check "c. RustDesk scan explains $REASON" ab_wait_until 30 scan_reason "$REASON"
    # Two get-id calls ensure a full scan saw this value.
done
# A 100 KB answer: the output cap holds and nothing breaks.
python3 -I -c 'print("7" * 100000)' > "$RD_FAKE/rustdesk.id"
SCAN_TARGET=$(( $(scan_count) + 2 ))
require_scans "$SCAN_TARGET"
check "c. a 100 KB answer -> ID unknown, start still running" \
    eval 'wait_rd rustdesk "has(\"id\") | not" && kill -0 $START_PID'
# Whether the tool ends or blocks on the full pipe depends on the pipe's size
# and the cat installed; the reason is the same.
check "c. 100 KB scan explains the output cap" ab_wait_until 30 scan_reason "more output than expected"
# A tool that answers but never ends: killed at the timeout, its answer dropped.
touch "$RD_FAKE/hang"
echo 222333444 > "$RD_FAKE/rustdesk.id"
check "c. a tool that never ends: the scan explains the timeout" ab_wait_until 30 scan_reason "timed out"
check "c. a tool that never ends -> ID unknown" wait_rd rustdesk 'has("id") | not'
rm "$RD_FAKE/rustdesk.id"
rm "$RD_FAKE/hang"
check "c. missing ID file explains the failed cat" ab_wait_until 30 scan_reason "exit status 1"
echo 'bad alias"><b>x</b>@ad' > "$RD_FAKE/anydesk.alias"
echo '1 2' > "$RD_FAKE/anydesk.id"
check "c. AnyDesk: hostile ID and alias -> neither shown" \
    wait_rd anydesk '(has("id") | not) and (has("alias") | not)'
check "c. hostile values are not stored anywhere in the data dir" \
    eval '! grep -rqaF -e "123;rm" -e "x://y" -e "onerror" -e "pwned" -e "bad alias" "$DATA"'
check "c. nothing was run through a shell" [ ! -e "$T/pwned" ]
check "c. no hostile value in a log" \
    eval '! grep -qF -e "123;rm" -e "onerror" "$T/serve.log" "$S_LOG"'
echo 222333444 > "$RD_FAKE/rustdesk.id"
check "c. a new valid ID shows" wait_rd rustdesk '.id == "222333444"'
EV=$(curl -s -b "$JAR_OP" "$URL/api/alert/smoke")
check "c. the ID change is one event (across reports without an ID)" \
    eval 'jq -e "[.alerts[] | select(.event == \"remote-desktop\" and (.text | startswith(\"RustDesk ID changed; see the app\")))] | length == 1" <<<"$EV" > /dev/null'
check "g. the event text names no ID" eval '! grep -q -e 123456789 -e 222333444 <<<"$EV"'
echo studio-pc@ad > "$RD_FAKE/anydesk.alias"
echo 987654321 > "$RD_FAKE/anydesk.id"
wait_rd anydesk '.id == "987654321"' || { result FAIL "precondition: AnyDesk ID not restored"; exit 1; }
# Up to here, only the RustDesk change above is an event of this section.
check "c. AnyDesk back to its ID: no event (same ID as before)" \
    eval '[ -n "$RD_EVENTS" ] && [ "$(rd_events)" = "$((RD_EVENTS + 1))" ]'

ANYDESK_TEXT="AnyDesk ID changed; see the app's remote desktop panel (if nobody expected this, check the machine before connecting)"
ANYDESK_BEFORE=$(curl -s --max-time 2 -b "$JAR_OP" "$URL/api/alert/smoke" | \
    jq '[.alerts[] | select(.event == "remote-desktop" and (.text | startswith("AnyDesk ID changed;")))] | length')
anydesk_changed() {
    local events
    events=$(curl -s --max-time 2 -b "$JAR_OP" "$URL/api/alert/smoke") || return 1
    jq -e --arg text "$ANYDESK_TEXT" --argjson count "$((ANYDESK_BEFORE + 1))" \
        --argjson total "$((RD_EVENTS + 2))" '
        [.alerts[] | select(.event == "remote-desktop")] as $rd |
        ($rd | length) == $total and
        ([$rd[] | select(.text | startswith("AnyDesk ID changed;"))] |
         length == $count and all(.[]; .text == $text and
             (.text | contains("RustDesk") or contains("555666777") or contains("987654321") | not)))
    ' <<<"$events" >/dev/null
}
echo 555666777 > "$RD_FAKE/anydesk.id"
check "c. a new AnyDesk ID shows" wait_rd anydesk '.id == "555666777"'
check "c. AnyDesk ID change: one event, exact text without RustDesk or IDs" \
    ab_wait_until 30 anydesk_changed
echo 987654321 > "$RD_FAKE/anydesk.id"
check "c. AnyDesk ID restored after the change" wait_rd anydesk '.id == "987654321"'
check "c. scan log contains no ID or long digit run" \
    eval '! grep -qE "123456789|987654321|1122334455|998877665|222333444|555666777|9{10}|7{10}" "$S_LOG"'

check "c. every change of the scan summary is on the server, once each" \
    eval '[ "$(scan_lines | wc -l)" -gt 5 ] && ab_wait_until 30 server_has_scan_lines'

log "g. IDs stay in the panel"
rd_visibility g 222333444
HIST=$(curl -s -b "$JAR_OP" "$URL/api/history/smoke")
check "g. heartbeat history has entries but no report" \
    eval '[ "$(jq length <<<"$HIST")" -gt 0 ] && ! grep -q -e remoteDesktop -e 222333444 -e 987654321 -e rd.example.net <<<"$HIST"'
check "g. no heartbeat file holds an ID" \
    eval '! grep -rqa -e remoteDesktop -e 222333444 -e rd.example.net "$DATA"/apps/smoke/heartbeat-* 2>/dev/null && ls "$DATA"/apps/smoke/heartbeat-* > /dev/null 2>&1'
MH=$(mcp get_health_history '{"app":"smoke"}'); ME=$(mcp get_events '{"app":"smoke"}'); ML=$(mcp list_apps '{}')
check "g. fleet MCP (health history, events, list_apps) answers without IDs" \
    eval 'grep -q "RustDesk ID changed" <<<"$ME" && grep -q fps <<<"$MH" && ! grep -q -e 222333444 -e 123456789 -e 987654321 -e 1122334455 -e rd.example.net <<<"$MH$ME$ML"'

touch "$RD_FAKE/flood"
N0=$(grep -c '^rustdesk --get-id' "$RD_FAKE/calls.log")
check "g. a flooding --get-alias: AnyDesk loses its alias (killed), ID still read" \
    wait_rd anydesk '(has("alias") | not) and .id == "987654321"'
check "g. the scan goes on after the flood (more RustDesk scans)" \
    ab_wait_until 60 scanned_twice "$((N0 + 2))"
rm -f "$RD_FAKE/flood"
check "g. no flooding child left behind" ab_wait_until 30 no_flood
check "g. start still running" kill -0 "$START_PID"

log "a. what the tools were run with"
if [ "$(ab_os)" = macos ]; then
    check "a. only read-only tool and plutil arguments, with the exact plist paths" \
        python3 -I - "$RD_FAKE/calls.log" "$R" <<'PYARGS'
import sys
root = sys.argv[2]
allowed = {"%s %s" % (tool, arg) for tool in ("rustdesk", "anydesk")
           for arg in ("--get-id", "--get-alias", "--version")}
plist = {"plutil -extract ClientID raw -o - " + root + "/Library/Preferences/com.teamviewer.teamviewer.preferences.plist",
         "plutil -extract CFBundleShortVersionString raw -o - " + root + "/Applications/TeamViewer.app/Contents/Info.plist"}
lines = set(open(sys.argv[1]).read().splitlines())
assert lines <= allowed | plist
assert plist <= lines and {"rustdesk --get-id", "anydesk --get-alias"} <= lines
PYARGS
else
check "a. only read-only arguments (--get-id, --get-alias, --version, info)" \
    eval '! grep -vE "^(rustdesk|anydesk) (--get-id|--get-alias|--version)\$|^teamviewer info\$" "$RD_FAKE/calls.log"'
check "a. every tool was run" \
    eval 'grep -q "^rustdesk --get-id" "$RD_FAKE/calls.log" && grep -q "^anydesk --get-alias" "$RD_FAKE/calls.log" && grep -q "^teamviewer info" "$RD_FAKE/calls.log"'
fi
check "a. start's secrets are not in the tools' environment" eval '! grep -q LEAK "$RD_FAKE/calls.log"'

log "b. secret files"
if [ "$(ab_os)" = macos ] && [ "$ATIME_WORKS" = 0 ]; then
    result SKIP "b. RustDesk.toml never read (atime): this filesystem does not update atime on read (APFS/noatime)"
    result SKIP "b. RustDesk2.toml positive atime control: this filesystem does not update atime on read (APFS/noatime)"
else
    check "b. RustDesk.toml atime unchanged (never read)" [ "$(ab_stat "$RDC/RustDesk.toml" atime)" = "$ATIME0" ]
    check "b. RustDesk2.toml atime advanced (positive read control)" \
        [ "$(ab_stat "$RDC/RustDesk2.toml" atime)" -gt 978307200 ]
fi
if [ -n "$INOTIFY_PID" ]; then
    check "b. inotify: RustDesk2.toml opened (control)" grep -q '^RustDesk2.toml OPEN' "$T/inotify.log"
    check "b. inotify: RustDesk.toml never opened" eval '! grep -q "^RustDesk.toml " "$T/inotify.log"'
else
    result SKIP "b. inotify RustDesk2.toml opened: inotifywait unavailable on this platform"
    result SKIP "b. inotify RustDesk.toml never opened: inotifywait unavailable on this platform"
fi

log "e. descriptions"
check "e. unauthenticated save -> 401" [ "$(post /dev/null /api/app/description '{"app":"smoke","text":"x"}')" = 401 ]
check "e. viewer save -> 403" [ "$(post "$JAR_VW" /api/app/description '{"app":"smoke","text":"x"}')" = 403 ]
DESC='Lobby, 2F. Call Sato 090-0000-0000. <img src=x onerror=alert(1)>'
check "e. operator save -> 200" \
    [ "$(post "$JAR_OP" /api/app/description "$(jq -nc --arg t "$DESC" '{app:"smoke",text:$t}')")" = 200 ]
check "e. viewer reads it back unchanged (plain text)" \
    [ "$(curl -s -b "$JAR_VW" "$URL/api/apps" | jq -r '.[] | select(.id == "smoke") | .description')" = "$DESC" ]
check "e. stored in the roster (config/apps.json)" \
    [ "$(jq -r .smoke.description "$DATA/config/apps.json")" = "$DESC" ]
T2000=$(python3 -c 'print("あ" * 2000, end="")')
T2001=$(python3 -c 'print("あ" * 2001, end="")')
check "e. 2000 characters (6000 bytes) -> 200" \
    [ "$(post "$JAR_OP" /api/app/description "$(jq -nc --arg t "$T2000" '{app:"smoke",text:$t}')")" = 200 ]
check "e. 2001 characters -> 400" \
    [ "$(post "$JAR_OP" /api/app/description "$(jq -nc --arg t "$T2001" '{app:"smoke",text:$t}')")" = 400 ]
check "e. a control character -> 400" \
    [ "$(post "$JAR_OP" /api/app/description '{"app":"smoke","text":"a\u0007b"}')" = 400 ]
check "e. unknown app -> 404" [ "$(post "$JAR_OP" /api/app/description '{"app":"nosuch","text":"x"}')" = 404 ]
check "e. operator token in the cookie by hand (no session) -> 401" \
    [ "$(curl -s -o /dev/null -w '%{http_code}' -H "Cookie: abtoken=$OP" -X POST -H 'Content-Type: application/json' -d '{"app":"smoke","text":"x"}' "$URL/api/app/description")" = 401 ]
post "$JAR_OP" /api/app/description "$(jq -nc --arg t "$DESC" '{app:"smoke",text:$t}')" > /dev/null
EV=$(curl -s -b "$JAR_OP" "$URL/api/alert/smoke")
check "e. each change is an event naming who (3 changes)" \
    [ "$(jq '[.alerts[] | select(.event == "description" and .text == "description changed by opa")] | length' <<<"$EV")" = 3 ]
check "e. the event does not carry the text" eval '! grep -q "Sato" <<<"$EV"'
SAVERS=()
for i in $(seq 12); do
    for a in smoke other; do
        curl -s -o /dev/null -b "$JAR_OP" -X POST -H 'Content-Type: application/json' \
            -d "{\"app\":\"$a\",\"text\":\"$a $i\"}" "$URL/api/app/description" &
        SAVERS+=($!); ab_track_child "$!"
    done
done
for saver in ${SAVERS[@]+"${SAVERS[@]}"}; do ab_wait_or_fail "$saver" 20; wait "$saver"; done
check "g. concurrent saves to two apps keep both descriptions" \
    eval '[ -n "$(jq -r ".smoke.description // empty" "$DATA/config/apps.json")" ] && [ -n "$(jq -r ".other.description // empty" "$DATA/config/apps.json")" ] && [ -n "$(jq -r ".other.token // empty" "$DATA/config/apps.json")" ]'
post "$JAR_OP" /api/app/description "$(jq -nc --arg t "$DESC" '{app:"smoke",text:$t}')" > /dev/null
check "e. tenant: viewer save -> 403" [ "$(post "$JAR_VW" /api/tenant/description '{"text":"x"}')" = 403 ]
check "e. tenant: operator with a narrow scope -> 403" [ "$(post "$JAR_SC" /api/tenant/description '{"text":"x"}')" = 403 ]
TD='Fleet of the spring show. Ask the front desk for keys.'
check "e. tenant: operator save -> 200" [ "$(post "$JAR_OP" /api/tenant/description "$(jq -nc --arg t "$TD" '{text:$t}')")" = 200 ]
TJ=$(curl -s -b "$JAR_VW" "$URL/api/tenant")
check "e. tenant: viewer reads it, with who and when" \
    [ "$(jq -r '[.description, .editedBy, (.editedAt | length > 0)] | join("|")' <<<"$TJ")" = "$TD|opa|true" ]
check "e. tenant: 2001 characters -> 400" \
    [ "$(post "$JAR_OP" /api/tenant/description "$(jq -nc --arg t "$T2001" '{text:$t}')")" = 400 ]
check "e. tenant: the change is an event (state/tenant-events.jsonl, serve log)" \
    eval 'grep -q "serve description changed by opa" "$DATA/state/tenant-events.jsonl" && grep -q "serve description changed by opa" "$T/serve.log"'
MCP=$(curl -s -H "Authorization: Bearer $OP" -X POST -H 'Content-Type: application/json' \
    -d '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"list_apps","arguments":{}}}' "$URL/mcp")
MCPT=$(curl -s -H "Authorization: Bearer $OP" -X POST -H 'Content-Type: application/json' \
    -d '{"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}}' "$URL/mcp")
check "e. fleet MCP: list_apps answers without the description or IDs" \
    eval 'grep -q smoke <<<"$MCP" && ! grep -q -e Sato -e "spring show" -e 222333444 <<<"$MCP"'
check "e. fleet MCP: no description tool" \
    eval '[ "$(jq ".result.tools | length" <<<"$MCPT")" -gt 0 ] && ! jq -r ".result.tools[].name" <<<"$MCPT" | grep -qi desc'

log "d. --remote-desktop-links off"
stop_serve
start_serve --remote-desktop-links off
login "$JAR_OP" "$OP"
require_live
check "d. app still reporting" [ "$(apps | jq -r '.[] | select(.id == "smoke") | .offline')" = false ]
check "d. no remoteDesktop in /api/apps" \
    [ "$(apps | jq '.[] | select(.id == "smoke") | has("remoteDesktop")')" = false ]
check "d. said so at startup" grep -q 'remote-desktop-links off' "$T/serve.log"
W=$(want)
check "d. the control reply does not ask for the report (want $W)" \
    [ "$(jq 'type == "object" and (has("remoteDesktop") | not)' <<<"$W")" = true ]
C1=$(ab_count < "$RD_FAKE/calls.log"); QUIET_SINCE=$(ab_date now ms)
check "d. the venue stops scanning (serve does not ask for the report): quiet for 6 s" ab_wait_until 60 scans_quiet
check "d. descriptions still there" \
    [ "$(apps | jq -r '.[] | select(.id == "smoke") | .description')" = "$DESC" ]
stop_serve
start_serve
login "$JAR_OP" "$OP"
check "d. back on: the report (kept across the restart) shows again" wait_rd rustdesk '.id == "222333444"'
check "d. bad --remote-desktop-links value is refused" \
    eval '! ab_timeout 20 "$SBIN" serve --data "$T/other" --port "$BAD_PORT" --bind 127.0.0.1 --remote-desktop-links maybe > "$T/bad.log" 2>&1 && grep -q "needs on or off" "$T/bad.log"'

log "h. the tools' cwd"
SCANTMP=$(dirname "$(ab_log_folder "$(ab_state_base)" "$T/app/smokeapp")")/tmp
check "h. the tools ran in <state>/<binary>-<hash>/tmp/rd-scan-<pid> ($(sort -u "$RD_FAKE/cwd.log" | tr '\n' ' '))" \
    eval '[ -s "$RD_FAKE/cwd.log" ] && [ "$(sort -u "$RD_FAKE/cwd.log")" = "$SCANTMP/rd-scan-$START_PID" ]'
check "h. nothing written into start's cwd ($(ls -A "$VCWD" | tr '\n' ' '))" [ -z "$(ls -A "$VCWD")" ]
check "h. the scan dir is emptied after each scan (no log piles up)" \
    eval '[ "$(find "$SCANTMP" -name "rustdesk_r*.log" 2>/dev/null | ab_count)" -le 1 ]'
stop_start
check "h. the scan dir is gone once start stops" [ ! -e "$SCANTMP" ]

log "f. --no-disk: no scan (the tools write logs of their own)"
CALLS0=$(ab_count < "$RD_FAKE/calls.log")
ANCHORBOLT_TEST_RD_ROOT=$R ANCHORBOLT_TEST_RD_INTERVAL_SEC=1 \
    "$BIN" start -p "$T/app/smokeapp" --port "$NO_DISK_MCP_PORT" --server "$URL" --token "$TOKEN" \
    --no-disk --thumb-interval 0 >> "$T/start-nodisk.log" 2>&1 &
START_PID=$!; ab_track_pid "$START_PID"
S_LOG=$T/start-nodisk.log
require_live
sleep 5
check "f. no tool was run" [ "$(ab_count < "$RD_FAKE/calls.log")" = "$CALLS0" ]
stop_start
stop_serve

log "i. open mode without operators"
OPEN_DATA=$T/open-data
OPEN_URL=http://127.0.0.1:$OPEN_PORT
OPEN_TOKEN=$("$SBIN" token agent new smoke --data "$OPEN_DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$OPEN_TOKEN" ] || { result FAIL "i. open-mode agent token minted"; exit 1; }
"$SBIN" serve --open --data "$OPEN_DATA" --port "$OPEN_PORT" --bind 127.0.0.1 > "$T/open-serve.log" 2>&1 &
OPEN_PID=$!; ab_track_pid "$OPEN_PID"
open_ready() {
    kill -0 "$OPEN_PID" 2>/dev/null && curl -sf --max-time 2 -o /dev/null "$OPEN_URL/"
}
ab_wait_until 30 open_ready || { result FAIL "i. open server ready"; exit 1; }
NOW=$(ab_date now ms)
python3 -I "$(dirname "$0")/abwire.py" frames "$T/open-rec.bin" \
    '{'"$AB_PROTO_JSON"',"version":"'"$VER"'","spool":"rdopen","from":1,"sentAt":'$NOW'}' \
    '{"seq":1,"at":'$NOW',"kind":"remote-desktop"}' 'json:[{"tool":"rustdesk","id":"123456789"}]'
CODE=$(curl -s --max-time 10 -o "$T/open-reply.json" -w '%{http_code}' -X POST \
    -H "Authorization: Bearer $OPEN_TOKEN" -H 'Content-Type: application/vnd.anchorbolt.frames' \
    --data-binary @"$T/open-rec.bin" "$OPEN_URL/api/v/smoke/records")
check "i. open server accepts a remote-desktop record: HTTP 200" [ "$CODE" = 200 ]
check "i. open server stores the remote-desktop record" rd_json '.ok == true' "$T/open-reply.json"
CODE=$(curl -s --max-time 10 -o "$T/open-apps.json" -w '%{http_code}' "$OPEN_URL/api/apps")
check "i. open /api/apps without a cookie: HTTP 200" [ "$CODE" = 200 ]
check "i. open /api/apps without a cookie shows the RustDesk ID" \
    rd_json 'any(.[]; .id == "smoke" and .remoteDesktop == [{tool:"rustdesk", id:"123456789"}])' "$T/open-apps.json"
kill -TERM "$OPEN_PID" 2>/dev/null
ab_wait_or_fail "$OPEN_PID" 20; wait "$OPEN_PID" 2>/dev/null

echo
echo "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
[ $FAILS -eq 0 ]
