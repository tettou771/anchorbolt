#!/usr/bin/env bash
# Ingest position recovery smoke test (Linux/macOS).
#
# The server fsyncs the rows of a request but not its position files
# (recpos.json / logpos.json); after a crash it reads back the rows past the
# position it finds. Simulated venues (a small Python client sending records
# and chained log batches with the checkout protocol range and this AnchorBolt version, resending
# what is not acknowledged) keep sending while the test:
#   1. kills serve -9 mid-ingest, twice, and restarts it;
#   2. with serve killed, puts back an older position file, empties one and
#      tears the last row of a data file (what a power loss can leave of
#      writes that were never fsynced);
#   3. has a venue resend a backlog into a day that retention has compressed
#      (a late-row plain file next to the .lz4), then loses the position
#      again;
#   4. position files without a generation, as a serve before the
#      generations wrote them ({"spool", "have"} / {"app", "sup"}, every
#      request, fsynced): put in by hand over a newer checkpoint, they are
#      taken as complete and newest, and delivery continues from them; with
#      an older server binary given (one without /api/v, e.g. 0.11.0 from
#      before the venue endpoints moved), that serve also runs on the data
#      dir and answers this version's requests 404, storing nothing;
#   5. switches a venue to a new spool, then loses the position files' sizes
#      for the day files (rows of the old spool must not count for the new);
#   6. makes a day file unreadable with a torn last line (neither cut nor
#      taken as read), then readable again;
#   7. leaves two log batch rows with the same generation (the later wins);
# and after each step checks that the positions the server reports match the
# stored rows, and that every record and log line the venues made is stored
# exactly once.
#
#   scripts/dev/ingest-recovery-smoke.sh <path to anchorbolt binary> [<older binary with `serve`: anchorbolt-server, or a single-binary anchorbolt>]
#
# Everything lives in a temp dir (honors TMPDIR); the server binds 127.0.0.1
# on a free port. Needs python3, curl, jq; liblz4 is required on Linux (optional decode checks elsewhere).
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
OLDBIN=${2:-}
[ -n "$OLDBIN" ] && OLDBIN=$(cd "$(dirname "$OLDBIN")" && pwd)/$(basename "$OLDBIN")
HERE=$(cd "$(dirname "$0")" && pwd)   # abwire.py
for t in python3 curl jq; do
    command -v $t >/dev/null || { echo "needs $t" >&2; exit 2; }
done
LZ4_LIB=$(ab_lz4_lib) || LZ4_LIB=
if [ "$(ab_os)" = linux ] && [ -z "$LZ4_LIB" ]; then
    echo "needs liblz4 (liblz4.so.1)" >&2
    exit 2
fi
export LZ4_LIB

source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-ingrec.XXXXXX") || exit 2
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
APPS="v1 v2 v3"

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

start_serve() {  # [binary]
    local binary=${1:-$SBIN}
    set --
    # The unpaced alert stream tests recovery; older servers have no message cap.
    [ "$binary" = "$SBIN" ] && set -- --messages-per-min 0
    ab_serve_open_args "$binary" || { echo "cannot read serve help" >&2; exit 1; }
    "$binary" serve ${AB_SERVE_OPEN[@]+"${AB_SERVE_OPEN[@]}"} --data "$DATA" --port "$PORT" --bind 127.0.0.1 "$@" >> "$T/serve.log" 2>&1 &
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
kill_serve() { kill -9 "$SERVE_PID" 2>/dev/null; ab_wait_or_fail "$SERVE_PID" 20; wait "$SERVE_PID" 2>/dev/null; SERVE_PID=; }

# ---- the simulated venue -----------------------------------------------------
# venue.py <url> <token> <app> <state.json> run <seconds> [late-day]
#   Sends heartbeats (2 per request), an event now and then, and log batches,
#   back to back, for <seconds>; then keeps going until everything it made
#   is acknowledged. Connection errors (serve killed) are retried. With
#   late-day, the records it makes are dated noon of that day.
# venue.py ... check <app dir>
#   Exit 0 when the stored rows hold every record seq and every log line the
#   venue made exactly once, and the positions the server reports now (one
#   empty records request, one empty-handed log batch probe) match them.
cat > "$T/venue.py" <<'EOF'
import ctypes, glob, http.client, json, os, struct, sys, time

url, token, app, statef, cmd = sys.argv[1:6]
VER = os.environ["AB_VER"]   # every request carries the checkout protocol range and this version
PROTO = json.loads("{" + os.environ["AB_PROTO_JSON"] + "}")
host, port = url.split("//")[1].split(":")
port = int(port)
st = {"spool": "sp-" + app + "-" + os.urandom(4).hex(), "next": 1, "pending": [],
      "lines": 0, "pos": None, "file": "app-venue.log", "sent_to": 0, "batch": None}
if os.path.exists(statef):
    st = json.load(open(statef))


def save():
    json.dump(st, open(statef + ".tmp", "w"))
    os.replace(statef + ".tmp", statef)


def frame(items):   # [(header dict, body bytes)] -> a framed body (docs/PROTOCOL.md)
    out = b""
    for h, b in items:
        hb = json.dumps(h, separators=(",", ":")).encode()
        out += struct.pack(">I", len(hb)) + hb + struct.pack(">I", len(b)) + b
    return out


def post_records(head, recs, timeout=60):
    """The batch header and spooled records {seq, at, kind, data} as one
    framed records request."""
    items = [(head, b"")]
    for r in recs:
        h = {"seq": r["seq"], "at": r["at"], "kind": r["kind"]}
        if r["kind"] == "event":
            h["event"] = r["data"].get("event", "alert")
            b = {"text": r["data"]["text"]}
        else:
            b = r["data"]
        items.append((h, json.dumps(b).encode()))
    return post("/api/v/%s/records" % app, frame(items), "application/vnd.anchorbolt.frames", timeout=timeout)


def post(path, body, ctype="application/json", timeout=60):
    """(status, json) or None when the server is unreachable."""
    try:
        c = http.client.HTTPConnection(host, port, timeout=timeout)
        c.request("POST", path, body if isinstance(body, bytes) else json.dumps(body),
                  {"Authorization": "Bearer " + token, "Content-Type": ctype})
        r = c.getresponse()
        data = r.read()
        c.close()
        try:
            return r.status, json.loads(data)
        except ValueError:
            return r.status, {}
    except (OSError, http.client.HTTPException):
        time.sleep(0.1)
        return None


def line_text(k):
    return "venue %s line %d" % (app, k)


OFFS = [0]
def off(k):   # byte offset of line k in the venue's log file
    while len(OFFS) <= k:
        OFFS.append(OFFS[-1] + len(line_text(len(OFFS) - 1)) + 1)
    return OFFS[k]


def line_at(end):
    k = 0
    while off(k) < end:
        k += 1
    if off(k) != end:
        sys.exit("server position %d is not a line boundary" % end)
    return k


def records_round(late_ms=None, make=True):
    now = int(time.time() * 1000)
    if make and len(st["pending"]) < 40:
        for _ in range(2):
            s = st["next"]; st["next"] += 1
            kind = "event" if s % 7 == 0 else "heartbeat"
            data = {"event": "alert", "text": "event %d" % s} if kind == "event" else {"app": {"fps": 60, "mark": s}}
            st["pending"].append({"seq": s, "at": late_ms or now, "kind": kind, "data": data})
    frm = st["pending"][0]["seq"] if st["pending"] else st["next"]
    r = post_records({**PROTO, "version": VER, "spool": st["spool"], "from": frm,
                      "sentAt": int(time.time() * 1000)}, st["pending"][:20])
    if r is None or r[0] not in (200, 507):
        return False
    have = [[1, r[1]["seq"]]] + r[1].get("ahead", [])
    st["pending"] = [p for p in st["pending"]
                     if not any(a <= p["seq"] <= b for a, b in have)]
    return True


def logs_round(add=True):
    if st["batch"] is None:
        k0 = st["sent_to"]
        n = 3 if add else 0
        if n == 0:
            return True
        lines = [line_text(k) for k in range(k0, k0 + n)]
        st["batch"] = {**PROTO, "version": VER, "src": "app", "file": st["file"],
                       "end": off(k0 + n), "lines": lines, "prev": st["pos"], "k1": k0 + n}
    b = dict(st["batch"]); k1 = b.pop("k1")
    b.pop("start", None)   # a batch saved by an earlier build of this script
    r = post("/api/v/%s/log" % app, b)
    if r is None:
        return False
    status, j = r
    if status == 200:
        st["pos"] = j["pos"]; st["sent_to"] = k1; st["batch"] = None
        st["lines"] = max(st["lines"], k1)
    elif status == 409 and j.get("error") == "log_moved":
        p = j.get("pos")
        k = line_at(p["end"]) if p else 0
        st["pos"] = p; st["sent_to"] = k; st["batch"] = None
        print("%s: log rewound to line %d (was %d)" % (app, k, k1), flush=True)
    else:
        return False
    return True


def spool_tag(sp):   # as the server tags record rows ("sp")
    h = 2166136261
    for c in sp.encode():
        h = ((h ^ c) * 16777619) & 0xFFFFFFFF
    return "%08x" % h


def retry_transport(call):
    deadline = time.monotonic() + 60
    while True:
        reply = call(max(0.001, deadline - time.monotonic()))
        if reply is not None or time.monotonic() >= deadline:
            return reply


def probe(bad):
    """What the server reports now against what the venue made."""
    made = st["next"] - 1
    r = retry_transport(lambda timeout: post_records({**PROTO, "version": VER, "spool": st["spool"], "from": 1,
                      "sentAt": int(time.time() * 1000)}, [], timeout=timeout))
    if r is None or r[0] != 200 or r[1].get("seq") != made or r[1].get("ahead"):
        bad.append("server reports records %s, stored up to %d" % (r and r[1], made))
    # A batch that claims a wrong prev gets the server's position back (409).
    r = retry_transport(lambda timeout: post("/api/v/%s/log" % app, {**PROTO, "version": VER, "src": "app", "file": st["file"], "end": 0,
                                     "lines": [], "prev": {"file": "probe", "end": 1}}, timeout=timeout))
    want_pos = {"file": st["file"], "end": off(st["lines"])} if st["lines"] else None
    if r is None or r[0] != 409 or r[1].get("error") != "log_moved" or r[1].get("pos") != want_pos:
        bad.append("server reports log position %s, stored %s" % (r and r[1], want_pos))


if cmd == "newspool":   # the venue's spool starts over (a reinstalled machine)
    st["spool"] = "sp-" + app + "-" + os.urandom(4).hex()
    st["next"], st["pending"] = 1, []
    save()
    sys.exit(0)

if cmd == "probe":
    bad = []
    probe(bad)
    for b in bad:
        print("  %s: %s" % (app, b))
    sys.exit(1 if bad else 0)

if cmd == "run":
    secs = float(sys.argv[6])
    late_ms = None
    if len(sys.argv) > 7:
        late_ms = int(time.mktime(time.strptime(sys.argv[7] + " 12:00:00", "%Y-%m-%d %H:%M:%S")) * 1000)
    end = time.time() + secs
    while time.time() < end or os.path.exists(statef + ".keep-running"):
        records_round(late_ms)
        if late_ms is None:
            logs_round()
        save()
    deadline = time.time() + 60
    while (st["pending"] or st["batch"]) and time.time() < deadline:
        if st["pending"]:
            records_round(make=False)
        if st["batch"]:
            logs_round(add=False)
        save()
    sys.exit(0 if not st["pending"] and not st["batch"] else 1)


def read_day(plain):
    """Plain rows of a day: <plain>.lz4 (all frames) then <plain>."""
    out = b""
    if os.path.exists(plain + ".lz4") and os.environ["LZ4_LIB"]:
        L = ctypes.CDLL(os.environ["LZ4_LIB"])
        L.LZ4F_decompress.restype = ctypes.c_size_t
        L.LZ4F_isError.argtypes = [ctypes.c_size_t]
        ctx = ctypes.c_void_p()
        L.LZ4F_createDecompressionContext(ctypes.byref(ctx), 100)
        src = open(plain + ".lz4", "rb").read()
        dst = ctypes.create_string_buffer(1 << 22)
        pos = 0
        while pos < len(src):
            ss = ctypes.c_size_t(len(src) - pos); ds = ctypes.c_size_t(len(dst))
            ret = L.LZ4F_decompress(ctx, dst, ctypes.byref(ds), ctypes.c_char_p(src[pos:]),
                                    ctypes.byref(ss), None)
            if L.LZ4F_isError(ret):
                sys.exit("bad lz4 " + plain)
            out += dst.raw[:ds.value]; pos += ss.value
    if os.path.exists(plain):
        out += open(plain, "rb").read()
    return [json.loads(l) for l in out.decode().splitlines() if l.strip()]


def days(d, prefix):
    names = set()
    for p in glob.glob(os.path.join(d, prefix + "*.jsonl*")):
        names.add(p[:-4] if p.endswith(".lz4") else p)
    return sorted(names)


if cmd == "check":
    d = sys.argv[6]
    bad = []
    made = st["next"] - 1
    # What the server reports now (its first contact after a restart reads
    # the rows back), then what the files hold.
    probe(bad)
    tag = spool_tag(st["spool"])
    record_days = days(d, "heartbeat-") + days(d, "alert-")
    log_days = days(d, "log-")
    skip_records = not os.environ["LZ4_LIB"] and any(os.path.exists(f + ".lz4") for f in record_days)
    skip_logs = not os.environ["LZ4_LIB"] and any(os.path.exists(f + ".lz4") for f in log_days)
    # Without liblz4 still parse every plain file, including late rows next
    # to a compressed file. Only completeness across compressed rows is unknown.
    seqs = [r["seq"] for f in record_days for r in read_day(f)
            if "seq" in r and r.get("sp", tag) == tag]   # this spool's rows
    dup = len(seqs) - len(set(seqs))
    missing = sorted(set(range(1, made + 1)) - set(seqs))
    if dup:
        bad.append("%d record row(s) stored twice" % dup)
    if any(s < 1 or s > made for s in seqs):
        bad.append("record sequence outside the generated range")
    if missing and not skip_records:
        bad.append("records missing: %s" % missing[:10])
    texts = [r["text"] for f in log_days for r in read_day(f) if r.get("src") == "app"]
    want = [line_text(k) for k in range(st["lines"])]
    if skip_logs:
        # Plain rows must remain an ordered subset, with no corrupt or
        # duplicated text; missing compressed rows cannot be checked.
        positions = {text: i for i, text in enumerate(want)}
        indices = [positions.get(text, -1) for text in texts]
        if any(i < 0 for i in indices) or any(a >= b for a, b in zip(indices, indices[1:])):
            bad.append("plain log lines corrupt, duplicated or out of order")
    if texts != want and not skip_logs:
        bad.append("log lines: stored %d, made %d, first difference at %s" % (
            len(texts), len(want), next((i for i, (a, b) in enumerate(zip(texts, want)) if a != b),
                                       min(len(texts), len(want)))))
    for b in bad:
        print("  %s: %s" % (app, b))
    for kind, skipped in (("records", skip_records), ("logs", skip_logs)):
        if skipped:
            print("  %s: plain %s rows checked" % (app, kind))
            print("SKIP %s compressed %s decode/completeness: liblz4 not found (install lz4)" % (app, kind))
        else:
            print("  %s: %s rows checked" % (app, kind))
    sys.exit(1 if bad else 0)
EOF

run_venues() {  # <seconds> [late-day]: all venues ($APPS) in parallel; wait_venues waits
    local pids=()
    for a in $APPS; do
        python3 -I "$T/venue.py" "$URL" "$(cat "$T/tokens/$a")" "$a" "$T/state-$a.json" run "$@" >> "$T/venue.log" 2>&1 &
        pids+=($!); ab_track_child "$!"
    done
    VENUE_PIDS=(${pids[@]+"${pids[@]}"})
}
wait_venues() {
    local ok=0
    for p in ${VENUE_PIDS[@]+"${VENUE_PIDS[@]}"}; do ab_wait_or_fail "$p" 180; wait "$p" || ok=1; done
    return $ok
}
venue() {  # <app> <command> [args]: one venue, in the foreground
    local a=$1; shift
    python3 -I "$T/venue.py" "$URL" "$(cat "$T/tokens/$a")" "$a" "$T/state-$a.json" "$@" >> "$T/venue.log" 2>&1
}
check_all() {  # <label>; report decode skips separately from performed checks
    local ok=0 a line
    for a in $APPS; do
        python3 -I "$T/venue.py" "$URL" "$(cat "$T/tokens/$a")" "$a" "$T/state-$a.json" check "$AD/$a" > "$T/check-$a.out" || ok=1
        while IFS= read -r line; do
            case $line in
                SKIP\ *) result SKIP "$1 / ${line#SKIP }" ;;
                *) echo "$line" ;;
            esac
        done < "$T/check-$a.out"
    done
    check "$1 (server positions and available row checks)" test $ok = 0
}

log "temp dir $T, serve port $PORT, binary $BIN"
AB_VER=$("$SBIN" --version | awk '{print $2}'); export AB_VER
start_serve
kill_serve
mkdir -p "$T/tokens"
for a in $APPS v4 v5; do
    token=$("$SBIN" token agent new "$a" --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1)
    printf '%s\n' "$token" > "$T/tokens/$a"
    [ -n "$token" ] || { echo "token minting failed" >&2; exit 1; }
done
if [ -d "$DATA/config" ]; then AD=$DATA/apps; else AD=$DATA; fi

log "1. kill -9 mid-ingest"
start_serve
snapshot_next() {
    for a in $APPS; do
        jq -r '.next' "$T/state-$a.json" 2>/dev/null > "$T/previous-$a" || echo 1 > "$T/previous-$a"
    done
}
venues_advanced() {
    local a p n
    for p in "${VENUE_PIDS[@]}"; do kill -0 "$p" 2>/dev/null || return 1; done
    for a in $APPS; do
        n=$(jq -r '.next' "$T/state-$a.json" 2>/dev/null)
        [ -n "$n" ] && [ "$n" -gt "$(cat "$T/previous-$a")" ] || return 1
    done
}
wait_ingesting() {
    local deadline=$((SECONDS + 30)) p
    while [ "$SECONDS" -lt "$deadline" ]; do
        for p in "${VENUE_PIDS[@]}"; do
            kill -0 "$p" 2>/dev/null || { result FAIL "precondition: fake venue exited before mid-ingest kill; see $T/venue.log"; exit 1; }
        done
        venues_advanced && return 0
        sleep 0.1
    done
    result FAIL "precondition: every venue must advance next before mid-ingest kill within 30 s; see $T/venue.log"; exit 1
}
for a in $APPS; do touch "$T/state-$a.json.keep-running"; done
snapshot_next
run_venues 6
wait_ingesting; kill_serve
start_serve
snapshot_next
wait_ingesting; kill_serve; start_serve
for a in $APPS; do rm "$T/state-$a.json.keep-running"; done
check "venues delivered everything after two kills" wait_venues
check_all "after kill -9: positions match the rows, every record and line stored once"

log "2. lost position writes and a torn row"
run_venues 2; wait_venues
for a in $APPS; do cp "$AD/$a/recpos.json" "$T/old-recpos-$a.json"; cp "$AD/$a/logpos.json" "$T/old-logpos-$a.json"; done
run_venues 3; wait_venues
kill_serve
cp "$T/old-recpos-v1.json" "$AD/v1/recpos.json"; cp "$T/old-logpos-v1.json" "$AD/v1/logpos.json"   # older copy
: > "$AD/v2/recpos.json"; : > "$AD/v2/logpos.json"                                                # emptied
rm -f "$AD/v3/recpos.json" "$AD/v3/logpos.json"                                                    # gone
printf '{"at":"x","seq":999999,"hea' >> "$(ls "$AD"/v3/heartbeat-*.jsonl | tail -1)"                # torn row
printf '{"at":"x","src":"app","te' >> "$(ls "$AD"/v3/log-*.jsonl | tail -1)"
start_serve
check_all "after lost position writes: positions rebuilt from the rows"
check "recovery read rows back" grep -q 'recovered from the data files' "$T/serve.log"
check "torn rows cut off" sh -c "test \$(grep -c 'torn last line' '$T/serve.log') -ge 2"
run_venues 3; wait_venues
check_all "after resuming: every record and line stored once"

log "3. a backlog into a compressed day, then lost position writes"
OLD=$(ab_date days-ago 3)
run_venues 1 "$OLD"; wait_venues
kill_serve; start_serve          # the startup retention pass packs $OLD
compressed() { [ -e "$AD/v1/heartbeat-$OLD.jsonl.lz4" ] && [ ! -e "$AD/v1/heartbeat-$OLD.jsonl" ]; }
DEADLINE=$((SECONDS + 60))
while [ "$SECONDS" -lt "$DEADLINE" ]; do
    kill -0 "$SERVE_PID" 2>/dev/null || break
    compressed && break
    sleep 0.1
done
compressed || { result FAIL "precondition: retention did not finish compressing the old day within 60 s; see $T/serve.log"; exit 1; }
check "old day compressed" sh -c "test -e '$AD/v1/heartbeat-$OLD.jsonl.lz4' -a ! -e '$AD/v1/heartbeat-$OLD.jsonl'"
for a in $APPS; do cp "$AD/$a/recpos.json" "$T/old-recpos-$a.json"; done
run_venues 1 "$OLD"; wait_venues
check "late rows in a plain file next to the .lz4" test -e "$AD/v1/heartbeat-$OLD.jsonl"
run_venues 1; wait_venues
kill_serve
for a in $APPS; do cp "$T/old-recpos-$a.json" "$AD/$a/recpos.json"; done
start_serve
check_all "after a compressed day and lost position writes: positions match the rows"
run_venues 2; wait_venues
check_all "after resuming: every record and line stored once"

log "4. position files without a generation (a serve before the generations)"
run_venues 2; wait_venues
kill_serve
for a in $APPS; do
    for f in recpos logpos; do
        jq -c 'del(.gen, .sizes)' "$AD/$a/$f.json" > "$T/$f-$a.nogen" && mv "$T/$f-$a.nogen" "$AD/$a/$f.json"
    done
done
check "fixture: no generation in the plain copies, the checkpoints keep theirs" \
    sh -c "! grep -q '\"gen\"' '$AD/v1/recpos.json' '$AD/v1/logpos.json' && grep -q '\"gen\"' '$AD/v1/recpos.checkpoint.json'"
start_serve
check_all "generation-less positions: taken as they are, positions match the rows"
run_venues 2; wait_venues
check_all "...and delivery continues from them: every record and line stored once"
check "...this serve writes generations again" grep -q '"gen"' "$AD/v1/recpos.json"

if [ -n "$OLDBIN" ]; then
    log "4b. an older serve ($("$OLDBIN" --version | awk '{print $2}')) on the same data dir, then this one again"
    OLDSERVE=$(dirname "$OLDBIN")/anchorbolt-server
    [ -x "$OLDSERVE" ] || OLDSERVE=$OLDBIN
    kill_serve; start_serve "$OLDSERVE"
    OLD_KIND=$(ab_old_proto_kind "$URL" "$(cat "$T/tokens/v1")" "$T/old-probe.json") || exit 1
    ROWS0=$(cat "$AD"/v1/heartbeat-*.jsonl "$AD"/v1/log-*.jsonl 2>/dev/null | ab_count)
    NOWMS=$(ab_date now ms)
    python3 -I "$HERE/abwire.py" frames "$T/probe.frames" \
        '{'"$AB_PROTO_JSON"',"version":"'$AB_VER'","spool":"probe","from":1,"sentAt":'$NOWMS'}' \
        '{"seq":1,"at":'$NOWMS',"kind":"heartbeat"}' 'json:{"app":{}}'
    R=$(curl -s --max-time 5 -o "$T/old-records.json" -w '%{http_code}' -X POST "$URL/api/v/v1/records" -H "Authorization: Bearer $(cat "$T/tokens/v1")" \
        -H 'Content-Type: application/vnd.anchorbolt.frames' --data-binary @"$T/probe.frames")
    echo "  older serve: HTTP $R"
    if [ "$OLD_KIND" = no-api ]; then
        check "the older serve has no /api/v: records get 404" test "$R" = 404
    elif [ "$OLD_KIND" = range ]; then
        OLD_PROTO=$(jq -r '.proto' "$T/old-probe.json")
        check "the older serve speaks protocol $OLD_PROTO: records get 400" test "$R" = 400
        check "the refusal is version_mismatch with the older string protocol" \
            jq -e --arg proto "$OLD_PROTO" '.error == "version_mismatch" and .proto == $proto' "$T/old-records.json"
    else
        check "the older serve speaks development protocol 0: records get 400" test "$R" = 400
        check "the refusal is version_mismatch, development protocol 0" \
            jq -e '.error == "version_mismatch" and .proto == 0' "$T/old-records.json"
    fi
    check "...and stores nothing" test "$(cat "$AD"/v1/heartbeat-*.jsonl "$AD"/v1/log-*.jsonl 2>/dev/null | ab_count)" = "$ROWS0"
    kill_serve; start_serve
    check_all "after a downgrade and back: positions match the rows"
    run_venues 1; wait_venues
    check_all "after resuming: every record and line stored once"
else
    result SKIP "4b. downgrade compatibility: no older binary given"
fi

log "5. a new spool, then the copies lose the sizes of the day files"
venue v4 run 2
venue v4 newspool
venue v4 run 1
kill_serve
python3 - "$AD/v4" <<'EOF'
import json, os, sys
for f in ("recpos.json", "recpos.checkpoint.json"):
    p = os.path.join(sys.argv[1], f)
    j = json.load(open(p))
    j["have"] = []
    j["sizes"] = {}          # every day file read from its start
    open(p, "w").write(json.dumps(j))
EOF
start_serve
check "after a spool switch and lost sizes: only the new spool's rows count" venue v4 check "$AD/v4"
grep -h "v4:" "$T/venue.log" | tail -2

log "6. an unreadable day file is neither cut nor taken as read"
run_venues 1; wait_venues
cp "$AD/v3/recpos.json" "$T/old-recpos-v3.json"
run_venues 1; wait_venues
kill_serve
cp "$T/old-recpos-v3.json" "$AD/v3/recpos.json"
HB=$(ls "$AD"/v3/heartbeat-*.jsonl | tail -1)
printf '{"at":"x","seq":999999,"hea' >> "$HB"
SIZE=$(ab_stat "$HB" size)
chmod 000 "$HB"
start_serve
python3 -I "$T/venue.py" "$URL" "$(cat "$T/tokens/v3")" v3 "$T/state-v3.json" probe >> "$T/venue.log" 2>&1
chmod 644 "$HB"
check "unreadable file left as it was" test "$(ab_stat "$HB" size)" = "$SIZE"
check "unreadable file reported" grep -q "cannot read $HB back" "$T/serve.log"
kill_serve; start_serve
check_all "readable again: positions rebuilt, every record and line stored once"

log "7. two log batch rows with the same generation: the later one wins"
venue v5 run 2
cp "$AD/v5/logpos.json" "$T/old-logpos-v5.json"
venue v5 run 1
kill_serve
cp "$T/old-logpos-v5.json" "$AD/v5/logpos.json"
python3 - "$(ls "$AD"/v5/log-*.jsonl | tail -1)" <<'EOF'
import json, sys
p = sys.argv[1]
rows = open(p).read().splitlines()
last = max(i for i, l in enumerate(rows) if '"pos"' in l)
j = json.loads(rows[last])
lines = j["pos"]["lines"]
fake = dict(j, text="leftover", pos=dict(j["pos"], end=1, lines=1))
rows.insert(last - lines + 1, json.dumps(fake))   # just before the real batch
open(p, "w").write("\n".join(rows) + "\n")
EOF
start_serve
check "same generation twice: the later batch's position is reported" \
    python3 -I "$T/venue.py" "$URL" "$(cat "$T/tokens/v5")" v5 "$T/state-v5.json" probe
kill_serve

echo
echo "summary:"
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped"
[ $FAILS -eq 0 ]
