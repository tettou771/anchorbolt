#!/usr/bin/env bash
# History compression smoke test (Linux/macOS).
#
# Fabricates daily heartbeat / log / alert files in a fresh server data dir
# and lets the retention pass that `anchorbolt-server serve` runs at startup
# compress the old ones to <name>.jsonl.lz4:
#   1. Days older than yesterday become .lz4 (plain removed); today's and
#      yesterday's files are untouched; liblz4's frame decoder (python ctypes,
#      the library behind the `lz4` CLI) gives back the original bytes; the
#      history, log, log-days, export, and MCP log/event tools read the old day.
#   2. A second pass leaves compressed days alone (same inode and mtime) and
#      removes a temp file left by an interrupted pass.
#   3. Late records (a heartbeat and an event resent into a compressed day)
#      are stored next to the .lz4, readable at once, and folded into the
#      .lz4 by the next pass. A plain file left by a crash between writing the
#      .lz4 and removing the plain file is not counted twice.
#   4. --keep-days deletes old .lz4 files.
#   5. Per-kind cutoffs keep different JSONL days, expire images/other kinds,
#      and keep both shots in an hour inside --thumb-full-hours 48.
#   5b. The same tree with only --keep-days 5 uses the old shared cutoff and
#       24h complete thumbnail/status-image window.
#   5c. Invalid retention counts fail quickly with one diagnostic line.
#
#   scripts/dev/history-compression-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); the server binds 127.0.0.1
# on a free port. Needs python3, curl, jq; liblz4 is required on Linux (optional decode checks elsewhere).
# Takes about twenty seconds.
# Checked SMOKE_<NAME> overrides (empty = unset); plain PORT etc. ignored; SMOKE_PORT_MIN / SMOKE_PORT_MAX set the range (lib/ports.sh).
set -u

BIN=${1:-}
if [ -z "$BIN" ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary>" >&2
    exit 2
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
HERE=$(cd "$(dirname "$0")" && pwd)   # abwire.py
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
LZ4_LIB=$(ab_lz4_lib) || LZ4_LIB=
if [ "$(ab_os)" = linux ] && [ -z "$LZ4_LIB" ]; then
    echo "needs liblz4 (liblz4.so.1)" >&2
    exit 2
fi


VER=$("$SBIN" --version | awk '{print $2}')   # requests carry the checkout protocol range and this version
source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT BAD_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-hcomp.XXXXXX") || exit 2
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
URL=http://127.0.0.1:$PORT
APP=cmp

SERVE_PID=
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

cleanup() {
    ab_cleanup_children || return 1
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}

trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP

start_serve() {  # extra args
    "$SBIN" serve --open --data "$DATA" --port "$PORT" --bind 127.0.0.1 "$@" >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!; ab_track_pid "$SERVE_PID"
    # Up to 30 s by the clock (a loaded host can take a while), but give up
    # at once when serve exits (a port taken since pick_port, say).
    local until=$((SECONDS + 30))
    while [ $SECONDS -lt $until ]; do
        curl -s -o /dev/null --max-time 2 "$URL/" && return 0
        if ! kill -0 "$SERVE_PID" 2>/dev/null; then
            echo "serve exited before it came up; see $T/serve.log:" >&2
            tail -5 "$T/serve.log" >&2
            exit 1
        fi
        sleep 0.2
    done
    echo "serve did not come up within 30 s; see $T/serve.log:" >&2
    tail -5 "$T/serve.log" >&2
    exit 1
}
stop_serve() { kill -TERM "$SERVE_PID" 2>/dev/null; ab_wait_or_fail "$SERVE_PID" 20; wait "$SERVE_PID" 2>/dev/null; SERVE_PID=; }

# Wait until the serve log has $2 lines matching $1 (the startup pass ran).
wait_lines() {
    local deadline=$((SECONDS + 60))
    while [ "$SECONDS" -lt "$deadline" ]; do
        kill -0 "$SERVE_PID" 2>/dev/null || break
        [ "$(grep -c "$1" "$T/serve.log")" -ge "$2" ] && return 0
        sleep 0.1
    done
    result FAIL "startup retention pass never produced $2 '$1' lines; see $T/serve.log"
    tail -20 "$T/serve.log" >&2
    exit 1
}
packed_lines() { grep -c 'retention: compressed' "$T/serve.log"; }

day_ago() { ab_date days-ago "$1"; }
OLD=$(day_ago 3)
OLDER=$(day_ago 4)
OLDEST=$(day_ago 5)
YDAY=$(day_ago 1)
TODAY=$(date +%Y-%m-%d)

# lz4dec <file.lz4> <out>: decode with liblz4's frame API (all frames).
lz4dec() {
    python3 - "$1" "$2" "$LZ4_LIB" <<'EOF'
import ctypes, sys
L = ctypes.CDLL(sys.argv[3])
L.LZ4F_decompress.restype = ctypes.c_size_t
L.LZ4F_isError.argtypes = [ctypes.c_size_t]
ctx = ctypes.c_void_p()
assert L.LZ4F_createDecompressionContext(ctypes.byref(ctx), 100) == 0
src = open(sys.argv[1], "rb").read()
out = bytearray()
dst = ctypes.create_string_buffer(1 << 22)
pos, frames, ret = 0, 0, 0
while pos < len(src):
    ss = ctypes.c_size_t(len(src) - pos)
    ds = ctypes.c_size_t(len(dst))
    buf = ctypes.c_char_p(src[pos:])
    ret = L.LZ4F_decompress(ctx, dst, ctypes.byref(ds), buf, ctypes.byref(ss), None)
    if L.LZ4F_isError(ret):
        sys.exit("liblz4 error at byte %d" % pos)
    out += dst.raw[:ds.value]
    pos += ss.value
    if ret == 0: frames += 1
if ret != 0: sys.exit("truncated frame")
open(sys.argv[2], "wb").write(out)
print("  liblz4: %s -> %d bytes, %d frame(s)" % (sys.argv[1].rsplit("/", 1)[-1], len(out), frames))
EOF
}

# fab_hb <file> <day> <rows> <first seq>: a day of heartbeats every 86400/rows s
# shaped like a real venue's (fps, rssBytes, uptimeSec, frameCount, cpuPercent,
# cpuThreadMaxPercent vary).
fab_hb() {
    python3 - "$@" <<'EOF'
import json, random, sys
path, day, n, seq = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
rnd = random.Random(day)
step = 86400 / n
rss, frames = 412_000_000, 0
with open(path, "w") as f:
    for i in range(n):
        s = int(i * step)
        at = "%sT%02d:%02d:%02d" % (day, s // 3600, s // 60 % 60, s % 60)
        fps = round(60 - abs(rnd.gauss(0, 0.6)), 2)
        frames += int(fps * step)
        rss += rnd.randint(-40000, 48000)
        h = {"app": {"fps": fps, "frameCount": frames, "uptimeSec": round(s + 812.4 + rnd.random(), 1),
                     "rssBytes": rss, "privateBytes": rss - 61_000_000 + rnd.randint(0, 9000),
                     "cpuSeconds": round(s * 1.31 + 1060.5, 3),
                     "pid": 48213, "version": "1.4.2"},
             "venue": {"cpuPercent": round(rnd.uniform(118, 145), 1),
                       "cpuThreadMaxPercent": round(rnd.uniform(70, 99), 1),
                       "git": "3f9c2a1d7e8b6c5a4f3e2d1c0b9a8f7e6d5c4b3a",
                       "machine": {"memTotalBytes": 34_359_738_368,
                                   "memAvailBytes": 21_000_000_000 + rnd.randint(-80_000_000, 80_000_000)},
                       "caps": {"control": True, "update": True, "reboot": True,
                                "screenshots": True, "mcp": "ReadOnly"}}}
        f.write(json.dumps({"at": at, "seq": seq + i, "health": h}, separators=(",", ":")) + "\n")
EOF
}
fab_log() {  # <file> <day> <rows> <tag>
    python3 - "$@" <<'EOF'
import json, sys
path, day, n, tag = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]
with open(path, "w") as f:
    for i in range(n):
        s = i * 86400 // n
        at = "%02d:%02d:%02d" % (s // 3600, s // 60 % 60, s % 60)
        f.write(json.dumps({"at": at, "src": "app",
                            "text": "%s line %d: scene %d loaded" % (tag, i, i % 7)}) + "\n")
EOF
}
fab_alert() {  # <file> <day> <tag>
    python3 - "$@" <<'EOF'
import json, sys
path, day, tag = sys.argv[1], sys.argv[2], sys.argv[3]
with open(path, "w") as f:
    for i, ev in enumerate(["down", "restart", "up"]):
        f.write(json.dumps({"at": "%sT0%d:00:00" % (day, i + 1), "seq": 70000 + i,
                            "event": ev, "text": "%s %s" % (tag, ev)}) + "\n")
EOF
}
mcp_call() {  # $1 = tool, $2 = arguments JSON; prints the text result
    curl -s --max-time 30 -X POST -H 'Content-Type: application/json' \
        -d "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"$1\",\"arguments\":$2}}" \
        "$URL/mcp" | jq -r '.result.content[0].text'
}
# post_late <kind> <day> <seq> <body JSON> [<event type>]: a record whose
# corrected time is noon of <day> (a venue resending an old backlog), as a
# framed records request (docs/PROTOCOL.md).
post_late() {
    local now; now=$(ab_date now ms)
    local at=$(( $(ab_date local-epoch "$2" 12:00:00) * 1000 ))
    local ev=""; [ -n "${5:-}" ] && ev=',"event":"'$5'"'
    python3 -I "$HERE/abwire.py" frames "$T/late.frames" \
        '{'"$AB_PROTO_JSON"',"version":"'$VER'","spool":"late","from":1,"sentAt":'$now'}' \
        '{"seq":'$3',"at":'$at',"kind":"'$1'"'"$ev"'}' "json:$4"
    curl -s --max-time 30 -o /dev/null -w '%{http_code}' -X POST "$URL/api/v/$APP/records" \
        -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/vnd.anchorbolt.frames' \
        --data-binary @"$T/late.frames"
}
same() { cmp -s "$1" "$2"; }
has() { grep -q -- "$2" <<<"$1"; }   # $1 = text, $2 = pattern
stamp() { ab_stat "$1" inode mtime size; }

log "temp dir $T, serve port $PORT, binary $BIN"

# First start on an empty data dir lays it out; then find the app's folder.
start_serve
stop_serve
TOKEN=$("$SBIN" token agent new $APP --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
[ -n "$TOKEN" ] || { echo "token minting failed" >&2; exit 1; }
if [ -d "$DATA/config" ]; then AD=$DATA/apps/$APP; else AD=$DATA/$APP; fi
mkdir -p "$AD" "$T/orig"

fab_hb "$AD/heartbeat-$OLD.jsonl" "$OLD" 28800 1
fab_hb "$AD/heartbeat-$OLDER.jsonl" "$OLDER" 100 500000
fab_hb "$AD/heartbeat-$YDAY.jsonl" "$YDAY" 2000 600000
fab_hb "$AD/heartbeat-$TODAY.jsonl" "$TODAY" 2000 700000
fab_log "$AD/log-$OLD.jsonl" "$OLD" 3000 oldlog
fab_log "$AD/log-$YDAY.jsonl" "$YDAY" 50 ydaylog
fab_log "$AD/log-$TODAY.jsonl" "$TODAY" 50 todaylog
fab_alert "$AD/alert-$OLD.jsonl" "$OLD" oldalert
fab_alert "$AD/alert-$TODAY.jsonl" "$TODAY" todayalert
cp "$AD"/*.jsonl "$T/orig/"

log "1. first pass"
start_serve
check "startup pass compressed" wait_lines 'retention: compressed' 1
grep 'retention: compressed' "$T/serve.log" | sed 's/^/  /'
for f in heartbeat-$OLD log-$OLD alert-$OLD heartbeat-$OLDER; do
    check "$f: .lz4 written, plain removed" test -s "$AD/$f.jsonl.lz4" -a ! -e "$AD/$f.jsonl"
    if [ -z "$LZ4_LIB" ]; then
        result SKIP "$f: liblz4 decodes to the original bytes: liblz4 not found (install lz4)"
    elif lz4dec "$AD/$f.jsonl.lz4" "$T/$f.dec"; then
        check "$f: liblz4 decodes to the original bytes" same "$T/$f.dec" "$T/orig/$f.jsonl"
    else
        result FAIL "$f: liblz4 decodes to the original bytes"
    fi
done
log "  heartbeat-$OLD: $(ab_stat "$T/orig/heartbeat-$OLD.jsonl" size) bytes plain -> $(ab_stat "$AD/heartbeat-$OLD.jsonl.lz4" size) bytes .lz4"
for f in heartbeat-$YDAY heartbeat-$TODAY log-$YDAY log-$TODAY alert-$TODAY; do
    check "$f untouched" sh -c "cmp -s '$AD/$f.jsonl' '$T/orig/$f.jsonl' && test ! -e '$AD/$f.jsonl.lz4'"
done

curl -s --max-time 30 "$URL/api/history/$APP?date=$OLD" > "$T/hist.json"
check "history API returns the compressed day" \
    jq -e --arg d "$OLD" 'length > 1100 and length <= 1200
        and (.[0].at | startswith($d)) and (.[-1].at == $d + "T23:59:57")
        and ([.[].at] == ([.[].at] | sort))' "$T/hist.json" >/dev/null
check "history API: the compressed day keeps cpuPercent and cpuThreadMaxPercent" \
    jq -e 'all(.[]; (.health.venue.cpuPercent | type) == "number" and (.health.venue.cpuThreadMaxPercent | type) == "number")' \
    "$T/hist.json" >/dev/null
check "history API (today) unchanged" \
    sh -c "curl -s --max-time 30 '$URL/api/history/$APP' | jq -e 'length == 1200' >/dev/null"
check "history API refuses a bad date" \
    test "$(curl -s --max-time 30 -o /dev/null -w '%{http_code}' "$URL/api/history/$APP?date=../x")" = 400
check "log API returns the compressed day" \
    sh -c "curl -s --max-time 30 '$URL/api/log/$APP?date=$OLD' | jq -e '(.lines | length) == 3000 and .lines[-1].text == \"oldlog line 2999: scene 3 loaded\"' >/dev/null"
check "log days list the compressed day once" \
    sh -c "curl -s --max-time 30 '$URL/api/logdays/$APP' | jq -e --arg d '$OLD' '[.dates[] | select(. == \$d)] | length == 1' >/dev/null"
curl -s --max-time 30 -o "$T/export.zip" "$URL/api/logdownload/$APP?range=all"
check "export ZIP has the compressed day's log" python3 - "$T/export.zip" "$OLD" <<'EOF'
import sys, zipfile
t = zipfile.ZipFile(sys.argv[1]).read("logs.txt").decode()
sys.exit(0 if t.count(sys.argv[2] + " ") == 3000 and "oldlog line 1234:" in t else 1)
EOF
for n in 1 5 1500 5000; do
    H=$(mcp_call get_health_history '{"app":"'$APP'","entries":'$n'}')
    check "get_health_history entries $n: at most that many, ending with the newest, times with a UTC offset" \
        jq -e --argjson n "$n" 'length == ([$n, 2000] | min) and .[-1].seq == 701999
            and all(.[]; .at | test("[+-][0-9]{2}:[0-9]{2}$"))' <<<"$H"
done
check "get_health_history has cpuPercent and cpuThreadMaxPercent" \
    jq -e 'all(.[]; (.health.venue.cpuPercent | type) == "number" and (.health.venue.cpuThreadMaxPercent | type) == "number")' <<<"$H"
SL=$(mcp_call search_logs '{"app":"'$APP'","query":"oldlog line 2345:"}')
check "search_logs finds a line in the compressed day" has "$SL" "$OLD .*oldlog line 2345:"
EV=$(mcp_call get_events '{"app":"'$APP'"}')
check "get_events lists the compressed day's events" \
    sh -c 'echo "$1" | grep -q "oldalert restart" && echo "$1" | grep -q "todayalert up"' _ "$EV"
stop_serve

log "2. second pass: compressed days are not rewritten"
fab_hb "$AD/heartbeat-$OLDEST.jsonl" "$OLDEST" 100 800000
echo junk > "$AD/heartbeat-$OLD.jsonl.lz4.tmp12345"
S_HB=$(stamp "$AD/heartbeat-$OLD.jsonl.lz4")
S_LOG=$(stamp "$AD/log-$OLD.jsonl.lz4")
S_AL=$(stamp "$AD/alert-$OLD.jsonl.lz4")
start_serve
check "second pass ran" wait_lines 'retention: compressed' 2
check "second pass compressed exactly the new old day" \
    sh -c "grep 'retention: compressed' '$T/serve.log' | tail -1 | grep -q 'compressed 1 day'"
check "compressed days untouched (inode, mtime, size)" \
    test "$(stamp "$AD/heartbeat-$OLD.jsonl.lz4")|$(stamp "$AD/log-$OLD.jsonl.lz4")|$(stamp "$AD/alert-$OLD.jsonl.lz4")" = "$S_HB|$S_LOG|$S_AL"
check "interrupted pass's temp file removed" test ! -e "$AD/heartbeat-$OLD.jsonl.lz4.tmp12345"

log "3. late records for a compressed day"
check "late heartbeat accepted" test "$(post_late heartbeat "$OLDER" 1 '{"app":{"fps":12.5,"lateMark":"hb-late-1"}}')" = 200
check "late event accepted" test "$(post_late event "$OLD" 2 '{"text":"late-event-2"}' alert)" = 200
check "late rows go to a plain file next to the .lz4" \
    test -s "$AD/heartbeat-$OLDER.jsonl" -a -s "$AD/heartbeat-$OLDER.jsonl.lz4" -a -s "$AD/alert-$OLD.jsonl"
check "history API shows the late heartbeat with the packed rows" \
    sh -c "curl -s --max-time 30 '$URL/api/history/$APP?date=$OLDER' | jq -e 'length == 101 and ([.[] | select(.health.app.lateMark == \"hb-late-1\")] | length) == 1' >/dev/null"
check "get_events shows the late event" has "$(mcp_call get_events '{"app":"'$APP'"}')" late-event-2
cp "$AD/heartbeat-$OLDER.jsonl" "$T/late-row.jsonl"
stop_serve
start_serve
check "third pass ran" wait_lines 'retention: compressed' 3
check "late rows folded into the .lz4, plain removed" \
    test ! -e "$AD/heartbeat-$OLDER.jsonl" -a ! -e "$AD/alert-$OLD.jsonl"
if [ -n "$LZ4_LIB" ]; then
    check "late heartbeat decodes" lz4dec "$AD/heartbeat-$OLDER.jsonl.lz4" "$T/older.dec"
    check "packed day = original rows + the late row, each once" \
        eval 'head -c "$(ab_stat "$T/orig/heartbeat-$OLDER.jsonl" size)" "$T/older.dec" | cmp -s - "$T/orig/heartbeat-$OLDER.jsonl" && [ "$(ab_count < "$T/older.dec")" -eq 101 ] && tail -1 "$T/older.dec" | grep -q hb-late-1'
    check "late event decodes" lz4dec "$AD/alert-$OLD.jsonl.lz4" "$T/alert.dec"
    check "packed event day has the late event once" test "$(grep -c late-event-2 "$T/alert.dec")" = 1
else
    result SKIP "packed heartbeat day contains original and late rows once: liblz4 not found (install lz4)"
    result SKIP "packed event day contains the late event once: liblz4 not found (install lz4)"
fi

# A crash between renaming the new .lz4 into place and removing the plain
# file leaves the plain file whose rows already are the .lz4's last frame;
# a row appended after the restart follows them.
tail -1 "$T/late-row.jsonl" > "$AD/heartbeat-$OLDER.jsonl"
python3 - "$AD/heartbeat-$OLDER.jsonl" "$OLDER" <<'EOF'
import json, sys
with open(sys.argv[1], "a") as f:
    f.write(json.dumps({"at": sys.argv[2] + "T13:00:00", "seq": 3,
                        "health": {"app": {"fps": 1.0, "lateMark": "hb-late-3"}}}, separators=(",", ":")) + "\n")
EOF
check "after a crash, readers count the leftover rows once" \
    sh -c "curl -s --max-time 30 '$URL/api/history/$APP?date=$OLDER' | jq -e 'length == 102 and ([.[] | select(.health.app.lateMark == \"hb-late-1\")] | length) == 1' >/dev/null"
stop_serve
start_serve
check "fourth pass ran" wait_lines 'retention: compressed' 4
check "after a crash, the next pass removed the plain file" test ! -e "$AD/heartbeat-$OLDER.jsonl"
if [ -n "$LZ4_LIB" ]; then
    check "crash recovery packed day decodes" lz4dec "$AD/heartbeat-$OLDER.jsonl.lz4" "$T/older2.dec"
    check "after a crash, the next pass stores the leftover rows once" \
        eval '[ "$(ab_count < "$T/older2.dec")" -eq 102 ] && [ "$(grep -c hb-late-1 "$T/older2.dec")" -eq 1 ] && grep -q hb-late-3 "$T/older2.dec"'
else
    result SKIP "after a crash, packed rows stored once: liblz4 not found (install lz4)"
fi
stop_serve

log "4. --keep-days deletes old .lz4 files"
start_serve --keep-days 2
check "keep-days pass ran" wait_lines 'retention: removed' 1
check "old .lz4 files deleted" sh -c "! ls '$AD'/*-$OLD.jsonl.lz4 '$AD'/*-$OLDER.jsonl.lz4 '$AD'/*-$OLDEST.jsonl.lz4 2>/dev/null | grep -q ."
check "yesterday and today kept" test -e "$AD/heartbeat-$YDAY.jsonl" -a -e "$AD/heartbeat-$TODAY.jsonl"
stop_serve

log "5. per-kind retention and the complete image window"
# Copy the same fixture for both passes. Dates are local, and the older
# days (3, 6, 11) are away from each cutoff (2, 5, 10).
FIXTURE=$T/retention-fixture
FAD=$FIXTURE/apps/retention
mkdir -p "$FIXTURE/config" "$FIXTURE/state" "$FAD"
for age in 0 1 3 6 11; do
    day=$(day_ago "$age")
    fab_hb "$FAD/heartbeat-$day.jsonl" "$day" 2 1
    fab_log "$FAD/log-$day.jsonl" "$day" 2 retention
    fab_alert "$FAD/alert-$day.jsonl" "$day" retention
    printf '%s %s\n' "$age" "$day" >> "$T/retention-days"
done
python3 - "$FAD" "$T/retention-images.json" <<'EOF'
import datetime as dt, json, pathlib, sys, time
app = pathlib.Path(sys.argv[1])
now = time.time()
stamp = lambda seconds: dt.datetime.fromtimestamp(seconds).strftime("%Y%m%d-%H%M%S")
hour30 = dt.datetime.fromtimestamp(now - 30 * 3600).replace(minute=0, second=0, microsecond=0)
names = [stamp(now - 3600) + ".jpg",
         (hour30 + dt.timedelta(minutes=10)).strftime("%Y%m%d-%H%M%S.jpg"),
         (hour30 + dt.timedelta(minutes=20)).strftime("%Y%m%d-%H%M%S.jpg"),
         stamp(now - 84 * 3600) + ".jpg"]
for directory in (app / "thumbs", app / "images" / "status"):
    directory.mkdir(parents=True)
    for name in names:
        (directory / name).write_bytes(b"jpeg fixture: retention uses only the name")
other = app / "other" / "sensor"
other.mkdir(parents=True)
bin_name = stamp(now - 96 * 3600) + "-00001.bin"
(other / bin_name).write_bytes(b"opaque fixture")
pathlib.Path(sys.argv[2]).write_text(json.dumps({"images": names, "bin": bin_name}))
EOF

check_retained_days() {  # prefix, days; either storage form counts as present
    local prefix=$1 days=$2 age day present
    while read -r age day; do
        present=0
        if [ -e "$DATA/apps/retention/$prefix-$day.jsonl" ] || \
           [ -e "$DATA/apps/retention/$prefix-$day.jsonl.lz4" ]; then present=1; fi
        if { [ "$age" -le "$days" ] && [ "$present" -ne 1 ]; } || \
           { [ "$age" -gt "$days" ] && [ "$present" -ne 0 ]; }; then
            echo "  $prefix age $age: present=$present, keep=$days" >&2
            return 1
        fi
    done < "$T/retention-days"
}
check_retained_images() {  # per-kind or shared
    python3 - "$DATA/apps/retention" "$T/retention-images.json" "$1" <<'EOF'
import json, pathlib, sys
app = pathlib.Path(sys.argv[1])
fixture = json.loads(pathlib.Path(sys.argv[2]).read_text())
names = fixture["images"]
per_kind = sys.argv[3] == "per-kind"
expected = set(names[:3] if per_kind else [names[0], names[1], names[3]])
for directory in (app / "thumbs", app / "images" / "status"):
    actual = {p.name for p in directory.glob("*.jpg")}
    assert actual == expected, (str(directory), actual, expected)
other = app / "other" / "sensor"
assert (other / fixture["bin"]).exists() == (not per_kind), "4-day opaque record"
assert other.exists() == (not per_kind), "empty other-kind directory removed"
EOF
}

DATA=$T/retention-per-kind
cp -R "$FIXTURE" "$DATA"
passes=$(grep -c 'retention: removed' "$T/serve.log")
start_serve --keep-log-days 2 --keep-heartbeat-days 5 --keep-event-days 10 \
    --keep-image-days 3 --thumb-full-hours 48
check "per-kind startup pass ran" wait_lines 'retention: removed' "$((passes + 1))"
check "logs keep only days up to age 2" check_retained_days log 2
check "heartbeats keep only days up to age 5" check_retained_days heartbeat 5
check "alerts keep only days up to age 10" check_retained_days alert 10
check "3.5-day images and 4-day bin gone; both 30h shots kept" check_retained_images per-kind
stop_serve

log "5b. --keep-days alone preserves the shared cutoff and 24h thinning"
DATA=$T/retention-shared
cp -R "$FIXTURE" "$DATA"
passes=$(grep -c 'retention: removed' "$T/serve.log")
start_serve --keep-days 5
check "shared-cutoff startup pass ran" wait_lines 'retention: removed' "$((passes + 1))"
for prefix in log heartbeat alert; do
    check "$prefix keeps only days up to age 5" check_retained_days "$prefix" 5
done
check "3.5-day images and 4-day bin kept; 30h shots thin to first" check_retained_images shared
stop_serve

log "5c. bad retention options fail before listening"
reject_count() {  # option, bad value
    local rc
    ab_timeout --kill-after=1s 30s "$SBIN" serve --data "$T/invalid-retention" --port "$BAD_PORT" \
        --bind 127.0.0.1 "$1" "$2" \
        > "$T/invalid.out" 2> "$T/invalid.err"
    rc=$?
    # 124: still running after 30 s; 125-127: timeout itself failed or the
    # binary could not run. None of these says what serve thinks of $1.
    case $rc in
        124) echo "reject $1 $2: serve was still running after 30 s" >&2 ;;
        125|126|127) echo "reject $1 $2: serve did not run (timeout exit $rc)" >&2 ;;
    esac
    [ "$rc" -eq 1 ] && [ ! -s "$T/invalid.out" ] && \
        [ "$(ab_count < "$T/invalid.err")" -eq 1 ] && \
        grep -Fq -- "anchorbolt-server serve: $1 needs a number of " "$T/invalid.err" && return 0
    echo "reject $1 $2: rc=$rc; stdout ($T/invalid.out), stderr ($T/invalid.err):" >&2
    cat "$T/invalid.out" "$T/invalid.err" >&2
    return 1
}
check "--keep-log-days rejects -1" reject_count --keep-log-days -1
check "--keep-log-days rejects abc" reject_count --keep-log-days abc
check "--keep-days rejects abc" reject_count --keep-days abc
check "--thumb-full-hours rejects 9000" reject_count --thumb-full-hours 9000

echo
echo "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
[ $FAILS -eq 0 ]
