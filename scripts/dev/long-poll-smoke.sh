#!/usr/bin/env bash
# Held control polls over real HTTP (Linux/macOS). Checks:
#   a. missing, zero and invalid waitSec keep the immediate reply shape
#   b. commands (20 rounds), input, live view and detail view wake held polls
#   c. wait expiry, connection close and default/offline-after wait caps
#   d. same/other run supersession and immediate result settlement
#   e. held-poll capacity, one warning, zero capacity and bad option values
#   f. dashboard/CLI revocation and CLI token replacement before hand-over
#   g. unreadable registry grace, refusal after its limit and recovery
#   h. held/polling/gone, live agreement and prompt command refusal when gone
#   i. socket departure, sending-side shutdown, a silent relay and records-only offline detection
#   j. SIGTERM completes 50 held replies and exits within 3 s
#   k. apps/records latency (10-50 rounds, 10 s) under 100 held polls and 30 unfinished login bodies;
#      60 ordinary connections, thread bound and recovery after polls end
#      (records are answered once flushed, so in k and l the data directories
#      are in memory on Linux, /dev/shm; on a disk the records limit is skipped)
#   l. one app's requests on fresh connections that stay open after the reply,
#      with every slot in use (--threads 4 --max-held-polls 32)
#
#   scripts/dev/long-poll-smoke.sh [path to anchorbolt-server]
#
# Scratch HOME/XDG/data, loopback ports, tracked children; KEEP=1 keeps results.
# Needs python3 and curl. No builds. Tokens are minted with token agent new and
# never printed. Independent sections run concurrently, with an 89 s overall
# budget including timeout escalation and child cleanup. SMOKE_HELD raises the shutdown count (50-2048).
# SMOKE_{PORT,CAP_PORT,ZERO_PORT,SHORT_PORT,ROSTER_PORT,PEER_PORT,STOP_PORT,
# LOAD_PORT,CLOSING_PORT,RELAY_PORT} and SMOKE_PORT_MIN/MAX follow lib/ports.sh.
# SMOKE_SEND_DELAY_MS delays requests sent beside a check (300: the server reads
# them well after the check went on); every check passes with it.
set +x
set -u
umask 077
HERE=$(cd "$(dirname "$0")" && pwd)
source "$HERE/lib/portable.sh"
source "$HERE/lib/proto.sh"
SBIN=${1:-${ANCHORBOLT_SERVER:-$(ab_bin "$HERE/../../server" anchorbolt-server)}}
[ -x "$SBIN" ] || { echo "no $SBIN: build server/ first, or give the path" >&2; exit 2; }
SBIN=$(cd "$(dirname "$SBIN")" && pwd)/$(basename "$SBIN")
for t in python3 curl; do
    command -v "$t" >/dev/null || { echo "needs $t" >&2; exit 2; }
done
HELD=$(python3 -I - "${SMOKE_HELD:-50}" <<'PY'
import sys
s = sys.argv[1]
if not s.isascii() or not s.isdecimal() or not 50 <= int(s) <= 2048:
    sys.exit('SMOKE_HELD must be an integer from 50 to 2048')
print(int(s))
PY
) || exit 2
source "$HERE/lib/ports.sh"
pick_port PORT CAP_PORT ZERO_PORT SHORT_PORT ROSTER_PORT PEER_PORT STOP_PORT LOAD_PORT CLOSING_PORT RELAY_PORT
T=$(mktemp -d "${TMPDIR:-/tmp}/ab-long-poll.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
export HOME=$T/home XDG_STATE_HOME=$T/state XDG_CONFIG_HOME=$T/config
mkdir -p "$HOME" "$XDG_STATE_HOME" "$XDG_CONFIG_HOME"
unset ANCHORBOLT_TEST_PROTO_RANGE ANCHORBOLT_TEST_ROSTER_LIMIT_SEC
FAILS=0 SKIPS=0 RESULTS=()
log() { echo "[$(date +%H:%M:%S)] $*"; }
result() {
    RESULTS+=("$1 $2"); log "$1 $2"
    [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
    [ "$1" = SKIP ] && SKIPS=$((SKIPS + 1))
    return 0
}
cleanup() {
    ab_cleanup_children || return 1
    ab_data_cleanup
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}
trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
ab_data_dir long-poll "$T/data" || exit 2
START=$SECONDS
VER=$("$SBIN" --version | awk '{print $2}')
: > "$T/servers.tsv"
start_serve() {  # name, port, extra serve options
    local name=$1 port=$2 pid roster_limit=120
    shift 2
    mkdir -p "$T/$name"
    # Initialize the registry before serve; the helper provisions test apps.
    "$SBIN" token agent new seed --data "$AB_DATA/$name" > "$T/$name/seed.token" 2> "$T/$name/token.err" || return 1
    [ "$name" != roster ] || roster_limit=4
    ANCHORBOLT_TEST_ROSTER_LIMIT_SEC=$roster_limit "$SBIN" serve --open --data "$AB_DATA/$name" \
        --bind 127.0.0.1 --port "$port" "$@" > "$T/$name/serve.log" 2>&1 &
    pid=$!; ab_track_pid "$pid" || return 1
    printf '%s\t%s\t%s\n' "$name" "$port" "$pid" >> "$T/servers.tsv"
}
start_serve main "$PORT" &&
start_serve cap "$CAP_PORT" --max-held-polls 3 &&
start_serve zero "$ZERO_PORT" --max-held-polls 0 &&
start_serve short "$SHORT_PORT" --offline-after 15 &&
start_serve roster "$ROSTER_PORT" &&
start_serve peer "$PEER_PORT" --max-held-polls 1 &&
start_serve stop "$STOP_PORT" --max-held-polls "$HELD" &&
start_serve load "$LOAD_PORT" --max-held-polls 100 --threads 2 &&
start_serve closing "$CLOSING_PORT" --max-held-polls 32 --threads 4 || {
    result FAIL 'server setup'; exit 1;
}
log 'running held-poll sections concurrently (overall deadline 89 s)'
# A FIFO keeps reports visible while the helper works and result counters in
# this shell. The helper has its own deadline; the timeout also bounds startup.
mkfifo "$T/report.pipe" || exit 1
BUDGET=$((80 - (SECONDS - START)))
[ "$BUDGET" -gt 0 ] || { result FAIL 'server setup exceeded the overall deadline'; exit 1; }
ab_timeout -k 2 "$BUDGET" python3 -I "$HERE/long-poll-check.py" \
    "$SBIN" "$T" "$VER" "$HELD" "$RELAY_PORT" "$AB_DATA" "$AB_DATA_MEMORY" > "$T/report.pipe" 2> "$T/check.err" &
CHECK_PID=$!; ab_track_pid "$CHECK_PID"
while read -r verdict message; do
    printf '%s %s\n' "$verdict" "$message" >> "$T/report.txt"
    case $verdict in
        PASS|FAIL|SKIP) result "$verdict" "$message" ;;
        *) log "$verdict $message" ;;
    esac
done < "$T/report.pipe"
wait "$CHECK_PID"; RC=$?
[ "$RC" = 0 ] || result FAIL "Python checks exited $RC (see $T/check.err)"
echo 'summary:'
for r in ${RESULTS[@]+"${RESULTS[@]}"}; do echo "  $r"; done
echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed, $SKIPS skipped; $((SECONDS - START)) s"
[ "$FAILS" = 0 ]
