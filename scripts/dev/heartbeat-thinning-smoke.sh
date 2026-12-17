#!/usr/bin/env bash
# Heartbeat history thinning smoke test (Linux).
#
# Fabricates heartbeat day files in a fresh server data dir and lets the
# retention pass that `anchorbolt serve` runs at startup thin them:
#   1. A day three days back (a 3 s heartbeat, a restart with a new pid, a
#      two-minute hang, a one-row hang, a resent block out of order) shrinks
#      to the first row of each minute plus the rows on both sides of each
#      change, sorted by time; today's and yesterday's files are untouched;
#      /api/history?date= still returns the old day.
#   2. A restart thins only a newly added old day; the thinned day is not
#      rewritten.
#   3. Rows resent into a thinned day are thinned again on the next pass.
#
#   scripts/dev/heartbeat-thinning-smoke.sh <path to anchorbolt binary>
#
# Everything lives in a temp dir (honors TMPDIR); the server binds 127.0.0.1
# on a port >= 18000. Needs python3, curl, jq. Takes about ten seconds.
set -u

BIN=${1:-}
if [ -z "$BIN" ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary>" >&2
    exit 2
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
for t in python3 curl jq; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-hbthin.XXXXXX")
T=$(cd "$T" && pwd)
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME"
DATA=$T/data
PORT=$((18000 + RANDOM % 1000 * 2))   # serve uses PORT and PORT+1 (ws hub)
URL=http://127.0.0.1:$PORT
APP=thinapp

SERVE_PID=
FAILS=0
RESULTS=()

log() { echo "[$(date +%H:%M:%S)] $*"; }
result() {  # $1 = PASS/FAIL, $2 = text
    RESULTS+=("$1 $2"); log "$1 $2"
    [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
}
check() {  # $1 = text, rest = command; PASS when it succeeds
    local what=$1; shift
    if "$@"; then result PASS "$what"; else result FAIL "$what"; fi
}

cleanup() {
    [ -n "$SERVE_PID" ] && kill -9 "$SERVE_PID" 2>/dev/null
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM

start_serve() {
    "$BIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 >> "$T/serve.log" 2>&1 &
    SERVE_PID=$!
    for _ in $(seq 50); do
        curl -s -o /dev/null "$URL/" && return 0
        sleep 0.2
    done
    echo "serve did not come up; see $T/serve.log" >&2
    exit 1
}
stop_serve() { kill -TERM "$SERVE_PID" 2>/dev/null; wait "$SERVE_PID" 2>/dev/null; SERVE_PID=; }

thinned_lines() { grep -c 'retention: thinned' "$T/serve.log"; }
# Wait until the serve log has $1 "thinned" lines (the startup pass ran).
wait_thinned() {
    for _ in $(seq 100); do
        [ "$(thinned_lines)" -ge "$1" ] && return 0
        sleep 0.1
    done
    return 1
}

day_ago() { date -d "-$1 day" +%Y-%m-%d; }
OLD=$(day_ago 3)
OLDER=$(day_ago 4)
YDAY=$(day_ago 1)
TODAY=$(date +%Y-%m-%d)

# fab <file> <day> [full]: a day of 3 s heartbeats. "full" adds the changes:
# pid 1000 -> 2000 at 10:00:01, a hang 15:00:00..15:01:57, a one-row hang at
# 18:30:31, and the 05:00..05:09 rows moved to the end (a resent block).
fab() {
    python3 - "$1" "$2" "${3:-}" <<'EOF'
import json, sys
path, day, full = sys.argv[1], sys.argv[2], sys.argv[3] == "full"
rows, tail = [], []
seq = 0
for s in range(0, 86400, 3):
    seq += 1
    hh, mm, ss = s // 3600, s // 60 % 60, s % 60
    at = "%sT%02d:%02d:%02d" % (day, hh, mm, ss)
    pid = 2000 if full and s >= 10 * 3600 + 1 else 1000
    h = {"pid": pid, "fps": 60.0, "rssBytes": 123456789,
         "machine": {"memTotalBytes": 16000000000, "memAvailBytes": 9000000000},
         "caps": {"control": True, "update": True, "reboot": True,
                  "screenshots": True, "mcp": "ReadOnly"},
         "git": "0123456789abcdef0123456789abcdef01234567",
         "pad": "x" * 160}
    if full and (15 * 3600 <= s < 15 * 3600 + 120 or s == 18 * 3600 + 30 * 60 + 30):
        h = {"pid": pid, "responding": False, "silentSec": 10}
    line = json.dumps({"at": at, "seq": seq, "health": h}, separators=(",", ":"))
    (tail if full and 5 * 3600 <= s < 5 * 3600 + 600 else rows).append(line)
with open(path, "w") as f:
    for l in rows + tail:
        f.write(l + "\n")
EOF
}

# Check a thinned file against its original: every row kept as it was,
# sorted, every minute present, at most one row per minute besides the rows
# around a change, and the change rows themselves.
verify() {  # <thinned> <original> <expected extra rows beyond 1440>
    python3 - "$1" "$2" "$3" <<'EOF'
import json, sys
thin = open(sys.argv[1]).read().splitlines()
orig = open(sys.argv[2]).read().splitlines()
extra = int(sys.argv[3])
ok = True
def bad(msg):
    global ok
    ok = False
    print("  verify:", msg)
if not set(thin) <= set(orig): bad("rows that were not in the original")
ats = [json.loads(l)["at"] for l in thin]
if ats != sorted(ats): bad("not sorted by at")
minutes = {a[:16] for a in ats}
if len(minutes) != 1440: bad("%d minutes present, want 1440" % len(minutes))
if len(thin) != 1440 + extra: bad("%d rows, want %d" % (len(thin), 1440 + extra))
day = ats[0][:10]
for t in ["10:00:00", "10:00:03",                      # last old pid, first new
          "14:59:57", "15:00:00", "15:01:57", "15:02:00",  # hang run edges
          "18:30:27", "18:30:30", "18:30:33"]:         # one-row hang
    if day + "T" + t not in ats: bad("change row %s missing" % t)
print("  rows: original %d, thinned %d" % (len(orig), len(thin)))
sys.exit(0 if ok else 1)
EOF
}

log "temp dir $T, serve port $PORT, binary $BIN"

# First start on an empty data dir lays it out; then find the app's folder.
start_serve
stop_serve
if [ -d "$DATA/config" ]; then AD=$DATA/apps/$APP; else AD=$DATA/$APP; fi
mkdir -p "$AD"

fab "$AD/heartbeat-$OLD.jsonl" "$OLD" full
fab "$AD/heartbeat-$YDAY.jsonl" "$YDAY"
fab "$AD/heartbeat-$TODAY.jsonl" "$TODAY"
cp "$AD/heartbeat-$OLD.jsonl" "$T/orig-old.jsonl"
BEFORE=$(stat -c %s "$AD/heartbeat-$OLD.jsonl")
YSUM=$(md5sum < "$AD/heartbeat-$YDAY.jsonl")
TSUM=$(md5sum < "$AD/heartbeat-$TODAY.jsonl")

log "1. first pass"
start_serve
check "startup pass thinned the old day" wait_thinned 1
AFTER=$(stat -c %s "$AD/heartbeat-$OLD.jsonl")
log "  $OLD: $BEFORE bytes -> $AFTER bytes"
# Change rows beyond the first of their minute: 10:00:03 (new pid);
# 14:59:57, 15:01:57 (hang edges); 18:30:27, 18:30:30, 18:30:33 (one-row hang).
check "old day: 1 row per minute + change rows, sorted, unaltered" \
    verify "$AD/heartbeat-$OLD.jsonl" "$T/orig-old.jsonl" 6
check "yesterday's file untouched" test "$(md5sum < "$AD/heartbeat-$YDAY.jsonl")" = "$YSUM"
check "today's file untouched" test "$(md5sum < "$AD/heartbeat-$TODAY.jsonl")" = "$TSUM"
check "thinned.json records the old day" \
    sh -c "jq -e --arg d '$OLD' '.[\$d] == $AFTER' '$AD/thinned.json' >/dev/null"
# 1446 rows are spread over at most 1200 (every second row + the last).
curl -s "$URL/api/history/$APP?date=$OLD" > "$T/hist.json"
check "history API returns the old day" \
    jq -e --arg d "$OLD" 'length > 700 and length <= 1200
        and (.[0].at | startswith($d)) and (.[-1].at | startswith($d))
        and ([.[].at] == ([.[].at] | sort))' "$T/hist.json" >/dev/null
check "history API (today) still works" \
    sh -c "curl -s '$URL/api/history/$APP' | jq -e 'length == 1200' >/dev/null"
check "history API refuses a bad date" \
    test "$(curl -s -o /dev/null -w '%{http_code}' "$URL/api/history/$APP?date=../x")" = 400
stop_serve

log "2. second pass: only a new old day is thinned"
OSTAT=$(stat -c '%i %s %Y' "$AD/heartbeat-$OLD.jsonl")
fab "$AD/heartbeat-$OLDER.jsonl" "$OLDER"
start_serve
check "second pass ran" wait_thinned 2
check "second pass thinned exactly one file" \
    sh -c "grep 'retention: thinned' '$T/serve.log' | tail -1 | grep -q 'thinned 1 heartbeat'"
check "already thinned day not rewritten" test "$(stat -c '%i %s %Y' "$AD/heartbeat-$OLD.jsonl")" = "$OSTAT"
check "new old day thinned to 1440 rows" test "$(wc -l < "$AD/heartbeat-$OLDER.jsonl")" -eq 1440
stop_serve

log "3. rows resent into a thinned day"
# A hang row inside 12:00 and a plain row inside 12:05, appended out of order.
python3 - "$AD/heartbeat-$OLD.jsonl" "$OLD" <<'EOF'
import json, sys
path, day = sys.argv[1], sys.argv[2]
with open(path, "a") as f:
    f.write(json.dumps({"at": day + "T12:00:31", "seq": 900001,
                        "health": {"pid": 2000, "responding": False, "silentSec": 10}},
                       separators=(",", ":")) + "\n")
    f.write(json.dumps({"at": day + "T12:05:20", "seq": 900002,
                        "health": {"pid": 2000, "fps": 60.0}},
                       separators=(",", ":")) + "\n")
EOF
start_serve
check "third pass ran" wait_thinned 3
check "resent hang row kept, resent plain row dropped, still sorted" python3 - "$AD/heartbeat-$OLD.jsonl" "$OLD" <<'EOF'
import json, sys
ats = [json.loads(l)["at"] for l in open(sys.argv[1])]
d = sys.argv[2]
sys.exit(0 if (d + "T12:00:31" in ats and d + "T12:05:20" not in ats
               and ats == sorted(ats) and len(ats) == 1440 + 6 + 1) else 1)
EOF
stop_serve

echo
echo "summary:"
for r in "${RESULTS[@]}"; do echo "  $r"; done
[ $FAILS -eq 0 ]
