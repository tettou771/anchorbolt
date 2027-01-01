#!/usr/bin/env bash
# Daily log cap smoke test (Linux/macOS): `serve --max-log-mb-per-day`.
#
# A simulated venue (a small Python client) sends chained log batches past a
# small cap (a test hook sets it in bytes). The test checks that
#   1. every batch is answered 200 with the batch's position; what is stored is
#      the lines in order up to the cap, then one marker row and nothing more;
#      the supervisor's lines still fit; another app is not affected; the
#      counts in /api/apps, /api/log and list_apps match what was sent; one
#      alert; dropped batches do not rewrite the checkpoint;
#   2. a clean restart and a kill -9 keep the state and the position, also
#      when the position files are older than the batch that reached the cap;
#      a batch that cannot be written is refused and changes nothing;
#   3. the supervisor's own room ends too;
#   4. a larger cap after a restart stores lines again, and says so;
#   5. an older serve runs on the same data dir, and this one after it
#      (needs an older anchorbolt-server of the same protocol; else skipped);
#   6. at midnight the next day has its own room and the ended day gets its
#      totals row, by the next batch or at a start of serve. Needs no clock
#      change: TZ with an offset in seconds puts local midnight a few seconds
#      ahead (skipped where the C library does not take such an offset);
#   7. --max-log-mb-per-day takes MB, refuses other values, and without it
#      nothing is dropped and logpos.json has no new key;
#   8. a real `anchorbolt start` with a flooding app: no delivery error, and
#      the venue's own log file keeps every line.
#
#   scripts/dev/log-day-cap-smoke.sh <path to anchorbolt binary> [<older anchorbolt-server>]
#
# Everything lives in a temp dir (honors TMPDIR); the server binds 127.0.0.1
# on a free port. Needs python3, curl, jq. Takes about a minute.
# Checked SMOKE_<NAME> overrides (empty = unset); plain PORT etc. ignored; SMOKE_PORT_MIN / SMOKE_PORT_MAX set the range (lib/ports.sh).
set -u

BIN=${1:-}
if [ -z "$BIN" ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary> [<older anchorbolt-server>]" >&2
    exit 2
fi
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
OLDBIN=${2:-}
[ -n "$OLDBIN" ] && OLDBIN=$(cd "$(dirname "$OLDBIN")" && pwd)/$(basename "$OLDBIN")
source "$(cd "$(dirname "$0")" && pwd)/lib/portable.sh"
source "$(cd "$(dirname "$0")" && pwd)/lib/proto.sh"
# The fleet server is its own project and binary: this repository's
# server/bin/anchorbolt-server (or its .app bundle), or $ANCHORBOLT_SERVER.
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

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-logcap.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
# start looks for remote desktop tools under this (empty) root instead of the
# real install paths and PATH (a test hook).
export ANCHORBOLT_TEST_RD_ROOT=$T/no-rdesk
unset ANCHORBOLT_TOKEN ANCHORBOLT_SERVER ANCHORBOLT_TEST_MAX_LOG_BYTES_PER_DAY
mkdir -p "$ANCHORBOLT_TEST_RD_ROOT" "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME" "$T/app" "$T/tokens"
DATA=$T/data
URL=http://127.0.0.1:$PORT
CAP=20000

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

# start_serve <binary> <cap in bytes, or "" for none> [serve options]; $SERVE_TZ
# is its time zone.
start_serve() {
    local binary=$1 cap=$2
    shift 2
    (
        [ -n "$cap" ] && export ANCHORBOLT_TEST_MAX_LOG_BYTES_PER_DAY=$cap
        [ -n "${SERVE_TZ:-}" ] && export TZ=$SERVE_TZ
        exec "$binary" serve --open --data "$DATA" --port "$PORT" --bind 127.0.0.1 "$@" >> "$T/serve.log" 2>&1
    ) &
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

# ---- the simulated venue ----------------------------------------------------
# venue.py <url> <dir> <data> <app> send <src> <batches> <lines> <text length>
#   Sends batches that continue the last confirmed position; every one must be
#   answered 200 with its own end. The next batches of a later call continue.
# venue.py ... refused <src> <lines> <text length>
#   The same batch as `send` would send now; it must be answered 507.
# venue.py ... mcp
#   Sends supervisor lines that look like marker rows, then reads them and the
#   real one back with search_logs and tail_logs.
# venue.py ... check [key=value ...]
#   Compares the app's day files and API with what was sent:
#   cap=<bytes>      lines are stored in order, without gaps, up to the cap
#   dropped=0        every line is stored
#   markers=a,b      the kinds of the marker rows of all days, in order
#   quiet=1          prints nothing
cat > "$T/venue.py" <<'EOF'
import glob, http.client, json, os, sys

url, tmp, data, app, cmd = sys.argv[1:6]
host, port = url.split("//")[1].split(":")
statef = os.path.join(tmp, "state-%s.json" % app)
token = open(os.path.join(tmp, "tokens", app)).read().strip()
proto = json.loads("{" + os.environ["AB_PROTO_JSON"] + "}")
st = {}
if os.path.exists(statef):
    st = json.load(open(statef))
ROOM = 1048576


def call(method, path, body=None, auth=False):
    c = http.client.HTTPConnection(host, int(port), timeout=30)
    headers = {"Content-Type": "application/json"}
    if auth:
        headers["Authorization"] = "Bearer " + token
    c.request(method, path, None if body is None else json.dumps(body), headers)
    r = c.getresponse()
    out = r.status, r.read()
    c.close()
    return out


def text_of(src, k, size):
    return ("%s %s line %d " % (app, src, k)).ljust(size, "x")


def row_bytes(src, text):   # the stored row: {"at":"HH:MM:SS","src":..,"text":..} and a newline
    return len(json.dumps({"at": "00:00:00", "src": src, "text": text}, separators=(",", ":"))) + 1


if cmd in ("send", "refused"):
    src, lines, size = sys.argv[6], int(sys.argv[-2]), int(sys.argv[-1])
    batches = int(sys.argv[7]) if cmd == "send" else 1
    s = st.setdefault(src, {"texts": [], "pos": None, "end": 0})
    for _ in range(batches):
        texts = [text_of(src, len(s["texts"]) + i, size) for i in range(lines)]
        end = s["end"] + sum(len(t) + 1 for t in texts)
        body = dict(proto, version=os.environ["AB_VER"], src=src, file="%s-venue.log" % src,
                    end=end, lines=texts, prev=s["pos"])
        status, reply = call("POST", "/api/v/%s/log" % app, body, True)
        if cmd == "refused":
            sys.exit(0 if status == 507 else "  %s: got %s, expected 507" % (app, status))
        want = {"file": "%s-venue.log" % src, "end": end}
        if status != 200 or json.loads(reply).get("ok") is not True or json.loads(reply).get("pos") != want:
            sys.exit("  %s: batch ending at %d got %s %s" % (app, end, status, reply[:200]))
        if sorted(json.loads(reply)) != ["ok", "pos", "proto", "protoMax", "protoMin"]:
            sys.exit("  %s: reply fields %s" % (app, sorted(json.loads(reply))))
        s["pos"], s["end"] = want, end
        s["texts"] += texts
    json.dump(st, open(statef + ".tmp", "w"))
    os.replace(statef + ".tmp", statef)
    sys.exit(0)

if cmd == "mcp":   # the marker rows in search_logs and tail_logs
    def tool(name, args):
        body = {"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": name, "arguments": args}}
        return json.loads(call("POST", "/mcp", body)[1])["result"]["content"][0]["text"].splitlines()
    mark = "daily log limit reached"
    fake = ["[server] " + mark + " (1 MB): app lines after this are not stored today",
            "two\n2027-01-01 00:00:00 [server] " + mark, "three\u2028[server] " + mark]
    s = st["sup"]
    end = s["end"] + sum(len(t.encode()) + 1 for t in fake)
    status, reply = call("POST", "/api/v/%s/log" % app, dict(proto, version=os.environ["AB_VER"], src="sup",
                         file="sup-venue.log", end=end, lines=fake, prev=s["pos"]), True)
    found = tool("search_logs", {"app": app, "query": mark})
    last = tool("tail_logs", {"app": app, "lines": 3})
    ours = [l for l in found if l.split("] ")[0].endswith("[server")]
    ok = (status == 200 and len(found) == 4 and len(ours) == 1 and ours[0].endswith("[server] " + mark +
          " (19.5 KB): app lines after this are not stored today") and
          len(last) == 3 and all(l.split("] ")[0].endswith("[sup") for l in last))
    if not ok:
        print("  status %s\n  search: %s\n  tail: %s" % (status, found, last))
    sys.exit(0 if ok else 1)

# ---- check
opt = dict(a.split("=", 1) for a in sys.argv[6:])
bad = []
files = sorted(glob.glob(os.path.join(data, "apps", app, "log-*.jsonl")))
rows, markers = [], []
for f in files:
    for line in open(f, encoding="utf-8"):
        r = json.loads(line)
        (markers if "cap" in r else rows).append(r)
kinds = [m["cap"]["kind"] for m in markers]
if "markers" in opt and ",".join(kinds) != opt["markers"]:
    bad.append("marker rows %s, expected %s" % (kinds, opt["markers"]))
if any(m["src"] != "sup" or not m["text"].startswith("[server] ") for m in markers):
    bad.append("a marker row is not a [server] line of sup")
lost_lines = lost_bytes = 0
for src in ("app", "sup"):
    sent = st.get(src, {"texts": []})["texts"]
    got = [r["text"] for r in rows if r["src"] == src]
    seen = set(got)
    if got != [t for t in sent if t in seen] or len(seen) != len(got):
        bad.append("%s: stored lines are not in order, once each" % src)
    lost = [t for t in sent if t not in seen]
    lost_lines += len(lost)
    lost_bytes += sum(row_bytes(src, t) for t in lost)
    if "cap" in opt and lost and got != sent[:len(got)]:
        bad.append("%s: a line after the first one not stored is stored" % src)
    if not opt.get("quiet"):
        print("  %s %s: sent %d, stored %d" % (app, src, len(sent), len(got)))
if opt.get("dropped") == "0" and lost_lines:
    bad.append("%d lines not stored" % lost_lines)
size = os.path.getsize(files[-1])
if "cap" in opt:
    cap = int(opt["cap"])
    app_only = sum(row_bytes(r["src"], r["text"]) for r in rows if r["src"] == "app")
    extra = sum(len(json.dumps(m, separators=(",", ":"), ensure_ascii=False)) + 1 for m in markers)
    if app_only > cap or size > cap + ROOM + extra:
        bad.append("size %d (app rows %d) is over the cap %d" % (size, app_only, cap))
    if lost_lines and app_only < cap - 2000 and not opt.get("loose"):
        bad.append("app rows %d: far below the cap %d" % (app_only, cap))
entry = [a for a in json.loads(call("GET", "/api/apps")[1]) if a["id"] == app][0]["log"]
ns = entry.get("notStored", {"lines": 0, "bytes": 0})
if "day" not in opt:    # a day that is not over: everything lost was lost today
    if (ns["lines"], ns["bytes"]) != (lost_lines, lost_bytes):
        bad.append("/api/apps notStored %s, sent minus stored is %d lines, %d bytes" % (ns, lost_lines, lost_bytes))
    if entry["bytes"] != size:
        bad.append("/api/apps bytes %d, the file has %d" % (entry["bytes"], size))
if "full" in opt and entry["full"] != (opt["full"] == "1"):
    bad.append("/api/apps full is %s" % entry["full"])
if "full" in opt and ("since" in entry) != entry["full"]:
    bad.append("since is %s" % entry.get("since"))
if "limit" in opt and entry["limitBytes"] != int(opt["limit"]):
    bad.append("limitBytes is %d" % entry["limitBytes"])
if entry["resetsAt"] <= 0 or not entry["day"]:
    bad.append("resetsAt or day missing: %s" % entry)
date = opt.get("day") or os.path.basename(files[-1])[4:14]
page = json.loads(call("GET", "/api/log/%s?date=%s" % (app, date))[1])
dn = page.get("notStored")
if (dn or {"lines": 0})["lines"] != (lost_lines if "day" not in opt else int(opt["daylost"])):
    bad.append("/api/log?date=%s notStored is %s" % (date, dn))
if dn and not (len(dn["from"]) == 8 and dn["from"] <= dn["to"] and dn["bytes"] > 0 and "limitBytes" in dn):
    bad.append("/api/log?date notStored is incomplete: %s" % dn)
day_kinds = [m["cap"]["kind"] for m in markers if m["cap"]["day"] == date]
if [l["cap"]["kind"] for l in page["lines"] if "cap" in l] != day_kinds and not page["truncated"]:
    bad.append("/api/log?date does not carry the cap of the marker rows")
ring = json.loads(call("GET", "/api/log/%s?after=0" % app)[1])["lines"]
ring_texts = [(l["src"], l["text"]) for l in ring]
stored = [(r["src"], r["text"]) for f in files for r in map(json.loads, open(f, encoding="utf-8"))]
if ring_texts and ring_texts != stored[-len(ring_texts):]:   # empty until the app sends
    bad.append("the live log is not the end of what is stored")
for b in bad:
    print("  %s: %s" % (app, b))
sys.exit(1 if bad else 0)
EOF
jqe() { jq -e "$@" > /dev/null; }
venue() { python3 -I "$T/venue.py" "$URL" "$T" "$DATA" "$@"; }
apps_log() { curl -s "$URL/api/apps" | jq -c --arg a "$1" '.[] | select(.id == $a) | .log'; }
cap_alerts() { cat "$DATA/apps/$1"/alert-*.jsonl 2>/dev/null | jq -c 'select(.event == "alert" and (.text | startswith("daily log limit reached")))' | ab_count; }
one_alert() { [ "$(cap_alerts "$1")" = 1 ]; }
mint() {  # app ...
    local a
    for a in "$@"; do
        "$SBIN" token agent new "$a" --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1 > "$T/tokens/$a"
        [ -s "$T/tokens/$a" ] || { echo "token minting failed" >&2; exit 1; }
        rm -f "$T/state-$a.json"
    done
}
next_day_near() {  # true while local midnight is less than 3 minutes away
    [ $(( $(ab_date local-epoch tomorrow 00:00) - $(date +%s) )) -lt 180 ]
}
if next_day_near; then
    log "waiting for local midnight to pass (the parts before 6 must stay in one day)"
    while next_day_near; do sleep 5; done
fi

AB_VER=$("$SBIN" --version | awk '{print $2}'); export AB_VER
log "temp dir $T, serve port $PORT, binary $SBIN"
start_serve "$SBIN" "$CAP"
mint flood quiet

log "1. one app past a cap of $CAP bytes"
venue quiet send app 2 10 40 || exit 1
check "1. batches up to and past the cap are all accepted" venue flood send app 12 30 60
check "1. stored up to the cap, then one marker row, counts match" \
    venue flood check cap=$CAP markers=reached full=1 limit=$CAP
CKPT=$(ab_stat "$DATA/apps/flood/logpos.checkpoint.json" mtime_ns inode)
SIZE=$(ab_stat "$DATA/apps/flood/$(ls "$DATA/apps/flood" | grep '^log-2')" size)
check "1. 200 more batches, and one short line, are accepted" venue flood send app 200 30 60
venue flood send app 1 1 20 || result FAIL "1. a short line is accepted"
check "1. none of it is stored" test "$(ab_stat "$DATA/apps/flood/$(ls "$DATA/apps/flood" | grep '^log-2')" size)" = "$SIZE"
check "1. batches without stored lines do not rewrite the checkpoint" \
    test "$(ab_stat "$DATA/apps/flood/logpos.checkpoint.json" mtime_ns inode)" = "$CKPT"
check "1. the supervisor's lines are still accepted" venue flood send sup 1 3 60
check "1. ...and stored, and the counts still match" venue flood check cap=$CAP markers=reached full=1
check "1. one alert, with the badge" one_alert flood
check "1. the alert is the server's" sh -c 'cat "$1"/alert-*.jsonl | jq -se "map(select(.event == \"alert\")) | length == 1 and .[0].origin == \"server\"" > /dev/null' sh "$DATA/apps/flood"
curl -s "$URL/api/apps" > "$T/apps.json"
check "1. the badge counts it once" jqe '(.[] | select(.id == "flood") | .alerts) == 1 and (.[] | select(.id == "quiet") | .alerts) == 0' "$T/apps.json"
venue quiet send app 3 10 40 || result FAIL "1. the other app is accepted"
check "1. the other app stores everything" venue quiet check dropped=0 markers= full=0
check "1. ...and has no alert" test "$(cap_alerts quiet)" = 0
check "1. ...and its logpos.json has no day" jqe 'has("day") | not' "$DATA/apps/quiet/logpos.json"
curl -s -H 'Content-Type: application/json' \
    -d '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"list_apps","arguments":{}}}' "$URL/mcp" > "$T/mcp.json"
check "1. list_apps says which app is at its cap" \
    jqe '.result.content[0].text | fromjson | (.[] | select(.id == "flood") | .log.full) and (.[] | select(.id == "quiet") | .log.full | not)' "$T/mcp.json"
mint marks
venue marks send sup 1 1 60 || result FAIL "1. supervisor lines are accepted"
venue marks send app 8 30 60 || result FAIL "1. past the cap is accepted"
check "1. search_logs and tail_logs tag the server's rows [server], never a venue's line" venue marks mcp
check "1. /api/logdays names today" \
    test "$(curl -s "$URL/api/logdays/flood" | jq -r .today)" = "$(date +%Y-%m-%d)"
apps_log flood | sed 's/^/  \/api\/apps log: /'

log "2. restarts"
BEFORE=$(apps_log flood)
stop_serve TERM; start_serve "$SBIN" "$CAP"
check "2. right after a clean restart /api/apps says the same" test "$(apps_log flood)" = "$BEFORE"
check "2. the venue goes on from its position" venue flood send app 5 30 60
check "2. still nothing stored, the counts go on" venue flood check cap=$CAP markers=reached full=1
stop_serve KILL; start_serve "$SBIN" "$CAP"
check "2. after kill -9 the venue goes on from its position" venue flood send app 5 30 60
check "2. ...and the counts go on" venue flood check cap=$CAP markers=reached full=1
check "2. no second alert" one_alert flood

# Position files from before the batch that reaches the cap: its rows tell.
mint older
venue older send app 6 30 60 || result FAIL "2. up to the cap is accepted"
cp -p "$DATA/apps/older/logpos.json" "$T/older.json"
cp -p "$DATA/apps/older/logpos.checkpoint.json" "$T/older.checkpoint.json"
venue older send app 1 30 60 || result FAIL "2. the batch that reaches the cap is accepted"
venue older check cap=$CAP markers=reached full=1 > /dev/null || result FAIL "2. the cap is reached"
stop_serve KILL
cp -p "$T/older.json" "$DATA/apps/older/logpos.json"
cp -p "$T/older.checkpoint.json" "$DATA/apps/older/logpos.checkpoint.json"
start_serve "$SBIN" "$CAP"
check "2. older position files: the venue goes on after the batch that reached the cap" venue older send app 2 30 60
check "2. ...closed, and the counts are complete" venue older check cap=$CAP markers=reached full=1
check "2. ...one alert" one_alert older
if [ "$(id -u)" = 0 ]; then
    result SKIP "2. a batch that cannot be written: running as root, chmod does not block"
else
    mint ro
    venue ro send app 6 30 60 || result FAIL "2. up to the cap is accepted"
    chmod a-w "$DATA"/apps/ro/log-*.jsonl
    check "2. a batch past the cap that cannot be written is refused" venue ro refused app 30 60
    check "2. ...and nothing is counted" test "$(apps_log ro | jq -c '[.full, has("notStored")]')" = '[false,false]'
    chmod u+w "$DATA"/apps/ro/log-*.jsonl
    check "2. ...sent again it is accepted" venue ro send app 1 30 60
    check "2. ...and counted once" venue ro check cap=$CAP markers=reached full=1
fi

log "3. the supervisor's own room"
check "3. more than 1 MiB of supervisor lines is accepted" venue flood send sup 30 400 100
check "3. stored up to 1 MiB past the cap, then its marker row" venue flood check cap=$CAP markers=reached,reached full=1
check "3. no second alert" one_alert flood

log "4. a larger cap"
stop_serve TERM; start_serve "$SBIN" 3000000
check "4. open again right after the start" test "$(apps_log flood | jq -c '[.full, .limitBytes]')" = '[false,3000000]'
check "4. lines are accepted" venue flood send app 2 10 60
check "4. stored, after a row that says so, and the counts stay" venue flood check markers=reached,reached,again full=0 limit=3000000
check "4. nothing stored was lost by the restart" venue quiet check dropped=0 markers=

log "5. an older serve on the same data directory"
OLD_RUNS=
if [ -n "$OLDBIN" ]; then
    stop_serve TERM
    start_serve "$OLDBIN" ""
    curl -s -o "$T/old-whoami.json" -H "Authorization: Bearer $(cat "$T/tokens/flood")" -H 'Content-Type: application/json' \
        -d "{$AB_PROTO_JSON}" "$URL/api/v/whoami"
    jq -e '.ok' "$T/old-whoami.json" > /dev/null && OLD_RUNS=1
fi
if [ -n "$OLD_RUNS" ]; then
    log "older serve: $("$OLDBIN" --version)"
    check "5. it goes on from this serve's position and stores" venue flood send app 2 10 60
    stop_serve TERM; start_serve "$SBIN" "$CAP"
    check "5. this serve goes on after it" venue flood send app 2 10 60
    check "5. the cap holds again" test "$(apps_log flood | jq -c '[.full, .notStored.lines]')" = '[true,20]'
    check "5. one more marker row" test "$(cat "$DATA"/apps/flood/log-*.jsonl | jq -r 'select(.cap) | .cap.kind' | tr '\n' ,)" = reached,reached,again,reached,
else
    result SKIP "5. older serve: needs an anchorbolt-server of an older version with protocol $AB_PROTO as the second argument"
fi
stop_serve TERM

log "6. midnight"
# A zone whose clock shows 23:59:40 now; POSIX takes offsets up to 24 h.
# The times in it come from python3, which uses the C library's zones as serve
# does; not every date(1) takes such a TZ.
zdate() {  # strftime format
    TZ=$SERVE_TZ python3 -I -c 'import sys, time; print(time.strftime(sys.argv[1]))' "$1"
}
cat > "$T/zone.py" <<'EOF'
import os, sys, time
ahead = int(sys.argv[1])
off = (int(time.time()) - (86400 - ahead)) % 86400   # local = UTC - off
zone = "ABT%02d:%02d:%02d" % (off // 3600, off // 60 % 60, off % 60)
os.environ["TZ"] = zone
time.tzset()
print(zone if time.strftime("%H:%M") == "23:59" else "")
EOF
SERVE_TZ=$(python3 -I "$T/zone.py" 20)
if [ -z "$SERVE_TZ" ]; then
    result SKIP "6. midnight: the C library does not take a TZ offset in seconds"
else
    DATA=$T/data-midnight
    DAY1=$(zdate %Y-%m-%d)
    start_serve "$SBIN" "$CAP"
    mint night idle
    check "6. before midnight: past the cap" venue night send app 12 30 60
    venue idle send app 12 30 60 || result FAIL "6. before midnight: the second app is accepted"
    check "6. ...closed" venue night check cap=$CAP markers=reached full=1
    LOST=$(apps_log night | jq .notStored.lines)
    RESET=$(apps_log night | jq .resetsAt)
    check "6. still $DAY1" test "$(zdate %Y-%m-%d)" = "$DAY1"
    while [ "$(zdate %Y-%m-%d)" = "$DAY1" ]; do sleep 0.2; done
    MIDNIGHT=$(TZ=$SERVE_TZ python3 -I -c 'import time; t = int(time.time()); n = time.localtime(t); print(t - n.tm_hour * 3600 - n.tm_min * 60 - n.tm_sec)')
    check "6. resetsAt was this midnight" test "$RESET" = "$MIDNIGHT"
    DAY2=$(zdate %Y-%m-%d)
    check "6. after midnight, before any line: $DAY2 is empty and open" \
        test "$(apps_log night | jq -c '[.day, .bytes, .full, has("notStored")]')" = "[\"$DAY2\",0,false,false]"
    check "6. ...and $DAY1 still shows what was not stored" \
        test "$(curl -s "$URL/api/log/night?date=$DAY1" | jq .notStored.lines)" = "$LOST"
    check "6. the next lines are accepted" venue night send app 1 10 60
    check "6. ...and stored in the new day" test "$(jq -c 'select(.src == "app")' "$DATA/apps/night/log-$DAY2.jsonl" | ab_count)" = 10
    check "6. the ended day's last row is its totals" \
        test "$(tail -n 1 "$DATA/apps/night/log-$DAY1.jsonl" | jq -c '[.cap.kind, .cap.lines, .cap.day]')" = "[\"total\",$LOST,\"$DAY1\"]"
    tail -n 1 "$DATA/apps/night/log-$DAY1.jsonl" | jq -r '"  " + .at + " " + .text'
    check "6. totals over both days match" venue night check day="$DAY1" daylost="$LOST" markers=reached,total full=0
    check "6. past the cap on the new day" venue night send app 12 30 60
    check "6. ...one alert each day" test "$(cap_alerts night)" = 2
    check "6. an app without new lines has no totals row yet" test "$(grep -c '"total"' "$DATA/apps/idle/log-$DAY1.jsonl")" = 0
    stop_serve TERM; start_serve "$SBIN" "$CAP"
    check "6. ...a start of serve writes it" ab_wait_until 15 grep -q '"kind":"total"' "$DATA/apps/idle/log-$DAY1.jsonl"
    stop_serve TERM; start_serve "$SBIN" "$CAP"
    sleep 1
    check "6. ...once" test "$(grep -c '"total"' "$DATA/apps/idle/log-$DAY1.jsonl")" = 1
    stop_serve TERM
fi
SERVE_TZ=

log "7. the option"
DATA=$T/data-option
for v in -1 1.5 x 100001 ""; do
    "$SBIN" serve --open --data "$DATA" --port "$PORT" --bind 127.0.0.1 --max-log-mb-per-day "$v" > "$T/option.out" 2>&1 && rc=0 || rc=$?
    check "7. --max-log-mb-per-day '$v' is refused" grep -q -- '--max-log-mb-per-day needs a number' "$T/option.out"
    [ "$rc" != 0 ] || result FAIL "7. exit code for '$v'"
done
start_serve "$SBIN" "" --max-log-mb-per-day 1
mint mb
check "7. 1.5 MB is accepted" venue mb send app 30 500 100
check "7. 1 MB of it is stored" venue mb check cap=1048576 markers=reached full=1 limit=1048576
stop_serve TERM; start_serve "$SBIN" ""
check "7. without the option: open again" venue mb send app 1 10 60
check "7. ...no limit, and the row says so" venue mb check markers=reached,again full=0 limit=0
mint nocap
check "7. without the option 1.5 MB is accepted" venue nocap send app 30 500 100
check "7. ...and all of it stored" venue nocap check dropped=0 markers= full=0 limit=0
check "7. logpos.json has the keys it always had" \
    jqe 'keys == ["app", "gen", "sizes"]' "$DATA/apps/nocap/logpos.json"
stop_serve TERM

log "8. a real venue with a flooding app"
DATA=$T/data-real
start_serve "$SBIN" "$CAP"
mint real
cat > "$T/app/floodapp" <<'EOF'
#!/bin/sh
echo $$ > "$APP_PIDFILE"
printf '%s %s\n' "$$" "$(LC_ALL=C ps -o lstart= -p $$)" >> "$AB_CHILDREN"
i=0
while [ $i -lt 5000 ]; do
    i=$((i + 1))
    echo "flood line $i of the app"
done >> "$TRUSSC_LOG_FILE"
while :; do sleep 1; done
EOF
chmod +x "$T/app/floodapp"
export APP_PIDFILE=$T/app.pid
"$BIN" start -p "$T/app/floodapp" --server "$URL" --token "$(cat "$T/tokens/real")" \
    --no-screenshots --watchdog-timeout 60 --port "$MCP_PORT" --log-dir "$T/venue-logs" >> "$T/start.log" 2>&1 &
START_PID=$!; ab_track_pid "$START_PID"
FLOG=$(ab_log_folder "$T/venue-logs" "$T/app/floodapp")
venue_done() {  # the server's position is the end of the venue's file
    local f
    f=$(ls "$FLOG"/app-*.log 2>/dev/null | tail -1)
    [ -n "$f" ] && [ "$(grep -c '^flood line' "$f")" = 5000 ] &&
        [ "$(jq .app.end "$DATA/apps/real/logpos.json" 2>/dev/null)" = "$(ab_stat "$f" size)" ]
}
check "8. the venue delivers its whole log file" ab_wait_until 60 venue_done
check "8. the server stored the start of it, one marker row" \
    test "$(cat "$DATA"/apps/real/log-*.jsonl | jq -r 'select(.cap) | .cap.kind')" = reached
STORED=$(cat "$DATA"/apps/real/log-*.jsonl | jq -c 'select(.src == "app" and (.text | startswith("flood line")))' | ab_count)
check "8. stored and not stored lines add up" \
    test $((STORED + $(apps_log real | jq .notStored.lines))) = "$(cat "$FLOG"/app-*.log | ab_count)"
check "8. the supervisor's log is stored" \
    test "$(cat "$DATA"/apps/real/log-*.jsonl | jq -c 'select(.src == "sup" and (.cap | not))' | ab_count)" -gt 0
check "8. /api/apps says that this venue keeps its log files" test "$(apps_log real | jq .venueKeeps)" = true
check "8. the venue reports no delivery problem" \
    sh -c '! grep -hiE "log (batch|line|delivery).*(refused|dropped|fail)|\[log\]|HTTP [45]" "$@"' sh "$T/start.log" "$FLOG"/anchorbolt-*.log

echo
echo "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
[ "$FAILS" = 0 ]
