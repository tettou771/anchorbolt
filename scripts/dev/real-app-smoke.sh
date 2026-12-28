#!/usr/bin/env bash
# Real TrussC apps -> anchorbolt start -> local anchorbolt-server serve.
# Checks (ONLY=1,7,... selects numbers; setup always runs):
#  1a PID/FPS, 1b size in points, 1c memory/toolLevel, 1d CPU (ONLY=1 selects all); 2 custom status; 3 status JPEG;
#  4 animated thumbnails; 5 file/tool alerts; 6 Unicode tool arguments;
#  7a error-result isError/text; 7b exception isError/text (ONLY=7 selects both);
#  8 slow tool without restart; 9 remote restart;
# 10 20,000 log lines, long/Unicode lines and uninterrupted heartbeats;
# 11 memory leak telemetry; 12 hang; 13 crash; 14 exit code; 15 MCP stops;
# 16 two-window health; 17 multi thumbnails; 18 per-window PNGs;
# 19 close/reopen the second window while health and thumbnails continue.
#
# Usage: scripts/dev/real-app-smoke.sh <anchorbolt binary>
# Needs python3, curl, jq; trusscli unless PROBEAPP/MULTIWINAPP are supplied.
# Linux: REAL_APP_DISPLAY=auto|xvfb|current (auto prefers private Xvfb per venue).
# macOS/Windows need a logged-in desktop; Windows uses Git Bash, not WSL.
# KEEP=1 retains artifacts. SMOKE_PORT_MIN/MAX bound lib/ports.sh's choices.
# No fake apps: real TrussC builds. Takes about two minutes after the builds.
set -u

# Native Windows tools can emit CRLF under Git Bash. Normalize captured text
# before it becomes a path, PID, token, display number or numeric argument.
capture() {
    local output status
    output=$("$@")
    status=$?
    printf '%s' "${output//$'\r'/}"
    return "$status"
}
# ports.sh captures python3 internally. Strip CR at the source here (also for
# our helper), preserving Python's status without changing the shared library.
python3() {
    command python3 "$@" | tr -d '\r'
    return "${PIPESTATUS[0]}"
}

OS=$(capture uname -s)
DISPLAY_MODE=${REAL_APP_DISPLAY:-auto}
USE_XVFB=0
case "$OS" in
    Linux)
        case "$DISPLAY_MODE" in
            auto)
                if command -v Xvfb >/dev/null 2>&1; then USE_XVFB=1
                elif [ -z "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]; then
                    echo 'SKIP: no display server available'; exit 0
                fi ;;
            xvfb)
                if command -v Xvfb >/dev/null 2>&1; then USE_XVFB=1
                else echo 'REAL_APP_DISPLAY=xvfb requires Xvfb on PATH' >&2; exit 2; fi ;;
            current)
                if [ -z "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]; then
                    echo 'SKIP: no display server available'; exit 0
                fi ;;
            *) echo 'REAL_APP_DISPLAY must be auto, xvfb or current' >&2; exit 2 ;;
        esac ;;
    Darwin) ;;
    MINGW*|MSYS*|CYGWIN*) OS=Windows ;;
    *) echo "unsupported OS: $OS" >&2; exit 2 ;;
esac

for t in python3 curl jq; do
    type -P "$t" >/dev/null 2>&1 || { echo "needs $t" >&2; exit 2; }
done
DEV=$(cd "$(capture dirname "$0")" && pwd)
ROOT=$(cd "$DEV/../.." && pwd)
source "$DEV/lib/portable.sh"
HELPER=$DEV/apps/real_app_smoke.py
BIN=${1:-}
SBIN=${ANCHORBOLT_SERVER:-$(ab_bin "$ROOT/server" anchorbolt-server)}
if [ -z "$BIN" ] || [ ! -x "$BIN" ]; then
    echo "usage: $0 <path to anchorbolt binary>" >&2; exit 2
fi
[ -x "$SBIN" ] || { echo "no $SBIN: build server/ or set ANCHORBOLT_SERVER" >&2; exit 2; }
BIN=$(cd "$(capture dirname "$BIN")" && pwd)/$(capture basename "$BIN")
SBIN=$(cd "$(capture dirname "$SBIN")" && pwd)/$(capture basename "$SBIN")
python3 -I "$HELPER" selection "${ONLY:-}" || exit 2
if [ "$OS" = Windows ]; then
    for t in cygpath taskkill; do
        command -v "$t" >/dev/null 2>&1 || { echo "needs $t (Git Bash)" >&2; exit 2; }
    done
fi

T=$(capture mktemp -d "${TMPDIR:-/tmp}/ab-real-apps.XXXXXX") || exit 2
T=$(cd "$T" && pwd)
STARTED=$(python3 -I -c 'import time; print(time.monotonic())')
SERVE_PID= START_A= START_B= XVFB_A_PID= XVFB_B_PID=
FAILS=0
RESULTS=()
log() { echo "[$(capture date +%H:%M:%S)] $*"; }
result() {
    RESULTS+=("$1 $2"); log "$1 $2"
    [ "$1" = FAIL ] && FAILS=$((FAILS + 1))
    return 0
}
check() {
    local what=$1; shift
    if "$@"; then result PASS "$what"; else result FAIL "$what"; fi
}
app_pid() { python3 -I "$HELPER" pid "$1"; }
native_path() { if [ "$OS" = Windows ]; then capture cygpath -m "$1"; else printf '%s\n' "$1"; fi; }

# Only our own bash children, or the latest app PID from our venue log.
# Native Windows PIDs from the log already ARE winpids; bash's $! is not.
stop_tree() {
    local pid=${1:-} kind=${2:-child} winpid i
    [ -n "$pid" ] || return 0
    if [ "$OS" = Windows ]; then
        if [ "$kind" = native ]; then winpid=$pid
        else
            [ -r "/proc/$pid/winpid" ] || return 0
            winpid=$(capture cat "/proc/$pid/winpid")
        fi
        taskkill //PID "$winpid" //T //F >/dev/null 2>&1 || true
    else
        kill -0 "$pid" 2>/dev/null || return 0
        kill -TERM "$pid" 2>/dev/null || true
        for ((i=0; i<120; i++)); do
            kill -0 "$pid" 2>/dev/null || break
            sleep 0.1
        done
        if kill -0 "$pid" 2>/dev/null; then kill -KILL "$pid" 2>/dev/null || true; fi
    fi
    [ "$kind" = child ] && wait "$pid" 2>/dev/null
    return 0
}
cleanup() {
    local a b
    # Stop the venue first; SIGTERM gives it time to reap its app. Read the
    # final PID afterwards as a restart may have raced the stop request.
    stop_tree "$START_A"; START_A=
    stop_tree "$START_B"; START_B=
    a=$(app_pid "$T/start-a.log"); b=$(app_pid "$T/start-b.log")
    stop_tree "$a" native; stop_tree "$b" native
    stop_tree "$SERVE_PID"; SERVE_PID=
    stop_tree "$XVFB_A_PID"; XVFB_A_PID=
    stop_tree "$XVFB_B_PID"; XVFB_B_PID=
    if [ "${KEEP:-0}" = 1 ]; then echo "kept $T"; else rm -rf "$T"; fi
}
trap cleanup EXIT
trap 'exit 130' INT TERM
finish() {
    cleanup
    trap - EXIT
    echo 'summary:'
    printf '  %s\n' ${RESULTS[@]+"${RESULTS[@]}"}
    python3 -I -c 'import sys,time; print("elapsed: %.1f s" % (time.monotonic()-float(sys.argv[1])))' "$STARTED"
    if [ "$FAILS" -gt 0 ]; then echo "FAILED: $FAILS of ${#RESULTS[@]}"; exit 1; fi
    echo "ok: ${#RESULTS[@]} passed"
    exit 0
}

# Builds use the caller's trusscli configuration. Runtime identities and all
# server/venue state below use isolated homes. A supplied binary skips building.
build_app() {
    local name=$1 supplied=$2 project path tcroot
    project=$DEV/apps/$name
    case "$OS" in
        Linux) path=$project/bin/$name ;;
        Darwin) path=$project/bin/$name.app/Contents/MacOS/$name ;;
        Windows) path=$project/bin/$name.exe ;;
    esac
    if [ -n "$supplied" ]; then
        path=$supplied
    else
        if ! command -v trusscli >/dev/null 2>&1; then
            result FAIL "setup: build $name requires trusscli (or its prebuilt override)"; return 1
        fi
        log "building $name"
        local args=(build -p "$project" --release)
        [ -n "${TRUSSC_ROOT:-}" ] && args+=(--tc-root "$TRUSSC_ROOT")
        if ! trusscli "${args[@]}" >"$T/build-$name.log" 2>&1; then
            result FAIL "setup: trusscli build $name"
            tail -n 50 "$T/build-$name.log"
            local f
            for f in "$project"/build*/build.log; do
                [ -f "$f" ] && { echo "--- $f"; tail -n 50 "$f"; }
            done
            return 1
        fi
    fi
    [ -x "$path" ] || { result FAIL "setup: executable missing: $path"; return 1; }
    path=$(cd "$(capture dirname "$path")" && pwd)/$(capture basename "$path")
    tcroot=$(python3 -I "$HELPER" tc-root "$project" "$OS" "${TRUSSC_ROOT:-}")
    if [ -n "$tcroot" ]; then
        log "$name TrussC root (build metadata): $tcroot"
        git -C "$tcroot" describe --tags --always 2>/dev/null || echo '  git version unavailable'
    else
        log "$name TrussC root unknown (health.version will identify the running build)"
    fi
    [ -n "$supplied" ] && log "$name prebuilt override: metadata may describe a different build"
    if [ "$name" = probeapp ]; then PROBE_BIN=$path; else MULTI_BIN=$path; fi
}
build_app probeapp "${PROBEAPP:-}" || finish
build_app multiwinapp "${MULTIWINAPP:-}" || finish

[ "$OS" = Windows ] || ulimit -c 0
mkdir -p "$T/home" "$T/xdg-state" "$T/xdg-config" "$T/no-rdesk" "$T/ctl-a" "$T/ctl-b"
export HOME=$(native_path "$T/home")
export XDG_STATE_HOME=$(native_path "$T/xdg-state") XDG_CONFIG_HOME=$(native_path "$T/xdg-config")
export ANCHORBOLT_TEST_RD_ROOT=$(native_path "$T/no-rdesk")
if [ "$OS" = Windows ]; then
    mkdir -p "$T/localappdata" "$T/appdata"
    export LOCALAPPDATA=$(native_path "$T/localappdata") APPDATA=$(native_path "$T/appdata")
    export USERPROFILE=$HOME
fi

start_xvfb() {
    local venue=$1 pid_var=$2 display_var=$3 pid d i
    Xvfb -displayfd 3 -screen 0 1280x800x24 -nolisten tcp \
        3>"$T/display-$venue" >"$T/xvfb-$venue.log" 2>&1 &
    pid=$!
    printf -v "$pid_var" '%s' "$pid"
    for ((i=0; i<100; i++)); do
        [ -s "$T/display-$venue" ] && break
        kill -0 "$pid" 2>/dev/null || break
        sleep 0.1
    done
    d=$(capture cat "$T/display-$venue")
    if [[ ! "$d" =~ ^[0-9]+$ ]] || ! kill -0 "$pid" 2>/dev/null; then
        result FAIL "setup: $venue private Xvfb failed to start"; cat "$T/xvfb-$venue.log"; finish
    fi
    printf -v "$display_var" '%s' ":$d"
    log "$venue private Xvfb on :$d (PID $pid)"
}
PROBE_DISPLAY=${DISPLAY:-}
MULTI_DISPLAY=${DISPLAY:-}
if [ "$USE_XVFB" = 1 ]; then
    start_xvfb probe XVFB_A_PID PROBE_DISPLAY
    start_xvfb multi XVFB_B_PID MULTI_DISPLAY
    unset WAYLAND_DISPLAY
fi

source "$DEV/lib/ports.sh"
pick_port PORT MCP_A_PORT MCP_B_PORT
DATA=$T/data
URL=http://127.0.0.1:$PORT
log "temp dir $T; serve $URL; app MCP ports $MCP_A_PORT / $MCP_B_PORT"
TOKEN_A=$(capture "$SBIN" token agent new probe --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1 | tr -d '\r')
TOKEN_B=$(capture "$SBIN" token agent new multi --data "$DATA" | grep -o 'tc-[0-9a-f]*' | head -1 | tr -d '\r')
# Serve.cpp rejects approval by the requesting operator. /api/login exchanges
# the second operator's token for the session cookie required for decisions.
export CALLER_TOKEN=$(capture "$SBIN" token operator new smoke-caller --role operator --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1 | tr -d '\r')
export DECIDER_TOKEN=$(capture "$SBIN" token operator new smoke-decider --role operator --data "$DATA" | grep -o 'op-[0-9a-zA-Z_-]*' | head -1 | tr -d '\r')
if [ -z "$TOKEN_A" ] || [ -z "$TOKEN_B" ] || [ -z "$CALLER_TOKEN" ] || [ -z "$DECIDER_TOKEN" ]; then
    result FAIL 'setup: agent and independent operator tokens minted'; finish
fi
"$SBIN" serve --open --data "$DATA" --port "$PORT" --bind 127.0.0.1 \
    --remote-desktop-links off --notify-within 20 >"$T/serve.log" 2>&1 &
SERVE_PID=$!
ready=0
for ((i=0; i<50; i++)); do
    if curl --noproxy '*' -fsS --max-time 1 "$URL/" -o /dev/null 2>/dev/null; then ready=1; break; fi
    kill -0 "$SERVE_PID" 2>/dev/null || break
    sleep 0.2
done
if [ "$ready" != 1 ]; then result FAIL 'setup: serve answers'; tail -n 50 "$T/serve.log"; finish; fi

DISPLAY="$PROBE_DISPLAY" PROBE_CTL_DIR=$(native_path "$T/ctl-a") "$BIN" start -p "$PROBE_BIN" --server "$URL" --token "$TOKEN_A" \
    --thumb-interval 2 --watchdog-timeout 6 --port "$MCP_A_PORT" --log-dir "$T/vlog-a" >"$T/start-a.log" 2>&1 &
START_A=$!
DISPLAY="$MULTI_DISPLAY" PROBE_CTL_DIR=$(native_path "$T/ctl-b") "$BIN" start -p "$MULTI_BIN" --server "$URL" --token "$TOKEN_B" \
    --thumb-interval 2 --watchdog-timeout 6 --port "$MCP_B_PORT" --log-dir "$T/vlog-b" >"$T/start-b.log" 2>&1 &
START_B=$!

export AB_PROBE_LOG_FOLDER=$(ab_log_folder "$(native_path "$T/vlog-a")" "$(native_path "$PROBE_BIN")")
export AB_MULTI_LOG_FOLDER=$(ab_log_folder "$(native_path "$T/vlog-b")" "$(native_path "$MULTI_BIN")")
run_check() { python3 -I "$HELPER" run "$1" "$URL" "$T" "$OS"; }
check 'setup: both real apps answer health through their venues; fleet tool lists arrive' run_check setup
[ "$FAILS" -eq 0 ] || finish
labels=(
    '1a. probe health comes from the launched PID with fps > 5'
    '1b. probe health size is 640x360 in points (App coordinates) at any dpiScale'
    '1c. probe health reports RSS > 1 MiB and toolLevel Control'
    '1d. probe health carries cpuSeconds and the venue-derived cpuPercent on every platform'
    '2. custom values have correct modes and frames grow between heartbeats'
    '3. gradient status image reaches the server as exactly 160x90 JPEG'
    '4. probe delivers two distinct JPEG thumbnails over time, both dimensions <=512 and window aspect within 2 px'
    '5. file and approved tool alerts reach the server, including WARNING logs'
    '6. approved probe_echo preserves Unicode arguments and repeats exactly'
    '7a. probe_fail reaches the fleet MCP caller with isError: true AND app text "probe_fail: deliberate failure"'
    "7b. probe_throw (exception) reaches the caller with isError: true AND the app's error text \"probe_throw: deliberate exception\""
    '8. approved 3000 ms tool takes 3..20 seconds while probe stays live without restart'
    '9. remote restart produces a new live PID confirmed by health'
    '10. all 20000 burst lines, full long/Unicode lines, health gaps <=2 intervals, no restart'
    '11. privateBytes and leakKiB grow by >=40 MiB during a 12 second leak'
    '12. hang logs unresponsive, restarts within the bound derived from the venue watchdog, poll, read timeout, SIGTERM grace and respawn pause (+5 s), and reaches server events'
    '13. crash restarts to healthy new PID within poll interval + connect timeout + respawn pause (+6 s) and server records abnormal termination'
    '14. approved fleet MCP probe_exit code 7 restarts to healthy new PID and server restart event carries code 7'
    '15. MCP stops while the same process ticks; watchdog restarts within the derived hang bound and server records restart'
    '16. multi is healthy with two titled windows; venue window choice is printed'
    '17. multi delivers two distinct JPEG thumbnails over time, both dimensions <=512 and window aspect within 2 px'
    '18. explicit window PNGs have exact expected*dpiScale pixel sizes and blue-ish main/orange second mean colours'
    '19. closing/reopening second window preserves PID, advancing health and thumbnails'
)
for label in "${labels[@]}"; do
    number=${label%%.*}
    n=${number%[abcd]}
    case ",${ONLY:-}," in
        ,,|*,"$n",*) check "$label" run_check "$number" ;;
    esac
done
finish
