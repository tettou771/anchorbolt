#!/usr/bin/env bash
# Shared smoke helpers for bash 3.2, BSD userland and Linux.
if [ "${_AB_PORTABLE_LOADED:-}" = 1 ]; then return 0; fi
_AB_PORTABLE_LOADED=1
_AB_PORTABLE_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)

ab_log_folder() {  # DIR APP [local|N]; works before the app or folder exists.
    python3 -I "$_AB_PORTABLE_DIR/log-folder.py" folder "$@"
}

ab_log_folder_mark() {  # FOLDER URL TOKEN; adopt a spool prepared before start.
    python3 -I "$_AB_PORTABLE_DIR/log-folder.py" mark "$@"
}

ab_os() {
    case $(uname -s) in
        Linux) echo linux ;;
        Darwin) echo macos ;;
        *) echo other ;;
    esac
}

ab_count() {
    python3 -I -c 'import sys
print(sum(chunk.count(b"\n") for chunk in iter(lambda: sys.stdin.buffer.read(65536), b"")))'
}

ab_stat() {  # FILE size|mode|inode|mtime|mtime_ns|atime ...
    python3 -I - "$@" <<'PY'
import os, stat, sys
try:
    s = os.lstat(sys.argv[1])
    fields = dict(size=s.st_size, mode=format(stat.S_IMODE(s.st_mode), "o"),
                  inode=s.st_ino, mtime=s.st_mtime_ns // 1000000000,
                  mtime_ns=s.st_mtime_ns, atime=s.st_atime_ns // 1000000000)
    print(" ".join(str(fields[f]) for f in sys.argv[2:]))
except (OSError, KeyError, IndexError) as e:
    sys.exit("ab_stat: " + str(e))
PY
}

# epoch @SECONDS FORMAT; days-ago N; weekday tomorrow|yesterday;
# local-epoch today|tomorrow|YYYY-MM-DD HH:MM[:SS]; iso-epoch TIMESTAMP;
# now seconds|ms (fractional seconds, or integer milliseconds).
ab_date() {
    python3 -I - "$@" <<'PY'
import datetime as dt, math, re, time, sys
if hasattr(time, "tzset"):
    time.tzset()
def epoch(value):
    seconds = math.floor(value.timestamp())
    if value.tzinfo is None and dt.datetime.fromtimestamp(seconds) != value.replace(microsecond=0):
        raise ValueError("nonexistent local time")
    return seconds

a = sys.argv[1:]
try:
    cmd = a[0]
    if cmd == "epoch" and len(a) == 3:
        print(time.strftime(a[2].lstrip("+"), time.localtime(float(a[1].lstrip("@")))))
    elif cmd == "days-ago" and len(a) == 2:
        print((dt.date.today() - dt.timedelta(days=int(a[1]))).isoformat())
    elif cmd == "weekday" and len(a) == 2:
        day = dt.date.today() + dt.timedelta(days={"tomorrow": 1, "yesterday": -1}[a[1]])
        print(day.strftime("%a"))
    elif cmd == "local-epoch" and len(a) == 3:
        day = (dt.date.today() + dt.timedelta(days={"today": 0, "tomorrow": 1}[a[1]])
               if a[1] in ("today", "tomorrow") else dt.date.fromisoformat(a[1]))
        value = dt.datetime.combine(day, dt.time.fromisoformat(a[2]))
        print(epoch(value))
    elif cmd == "iso-epoch" and len(a) == 2:
        # Python 3.9 fromisoformat cannot read arbitrary fractional precision or Z.
        m = re.fullmatch(r"(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2}):(\d{2})(?:\.(\d+))?(Z|[+-]\d{2}:\d{2})?", a[1])
        if not m:
            raise ValueError("invalid ISO timestamp")
        zone = m[8]
        tz = None
        if zone:
            offset = 0
            if zone != "Z":
                hh, mm = int(zone[1:3]), int(zone[4:6])
                if hh > 23 or mm > 59:
                    raise ValueError("invalid UTC offset")
                offset = (hh * 60 + mm) * (1 if zone[0] == "+" else -1)
            tz = dt.timezone(dt.timedelta(minutes=offset))
        value = dt.datetime(*(int(m[i]) for i in range(1, 7)),
                            microsecond=int(((m[7] or "") + "000000")[:6]), tzinfo=tz)
        print(epoch(value))
    elif cmd == "now" and len(a) == 2 and a[1] in ("seconds", "ms"):
        ns = time.time_ns()
        print(ns // 1000000 if a[1] == "ms" else "%d.%09d" % divmod(ns, 1000000000))
    else:
        raise ValueError("unknown command or arguments")
except (ValueError, KeyError, IndexError, OverflowError) as e:
    sys.exit("ab_date: " + str(e))
PY
}

ab_files() {  # DIR ...; paths keep the supplied directory prefixes.
    python3 -I - "$@" <<'PY'
import os, stat, sys
rows = []
def error(e):
    raise e
try:
    for top in sys.argv[1:]:
        if os.path.islink(top):
            continue
        for root, dirs, files in os.walk(top, followlinks=False, onerror=error):
            for name in files:
                path = os.path.join(root, name)
                s = os.lstat(path)
                if stat.S_ISREG(s.st_mode):
                    sec, ns = divmod(s.st_mtime_ns, 1000000000)
                    rows.append((path, "%s %d %d.%09d" % (path, s.st_size, sec, ns)))
    for _, row in sorted(rows):
        print(row)
except OSError as e:
    sys.exit("ab_files: " + str(e))
PY
}

ab_state_base() {
    if [ "$(ab_os)" = macos ]; then
        printf '%s/Library/Logs/anchorbolt\n' "$HOME"
    else
        printf '%s/anchorbolt\n' "${XDG_STATE_HOME:-$HOME/.local/state}"
    fi
}

ab_bin() {  # PROJECT_DIR NAME; prefer a plain executable over an app bundle.
    local plain="$1/bin/$2" bundle="$1/bin/$2.app/Contents/MacOS/$2"
    if [ -f "$plain" ] && [ -x "$plain" ]; then printf '%s\n' "$plain"
    elif [ -f "$bundle" ]; then printf '%s\n' "$bundle"
    else printf '%s\n' "$plain"; fi
}

ab_threads() {
    python3 -I - "$(ab_os)" "$1" <<'PY'
import subprocess, sys
try:
    if sys.argv[1] == "linux":
        with open("/proc/%s/status" % int(sys.argv[2])) as f:
            n = next(int(line.split()[1]) for line in f if line.startswith("Threads:"))
    elif sys.argv[1] == "macos":
        out = subprocess.check_output(["ps", "-M", "-p", sys.argv[2]], stderr=subprocess.DEVNULL)
        n = len(out.splitlines()) - 1
    else:
        sys.exit(2)
    if n <= 0:
        sys.exit(2)
    print(n)
except (OSError, ValueError, StopIteration, subprocess.SubprocessError):
    sys.exit(2)
PY
}

ab_rss_kb() {
    python3 -I - "$(ab_os)" "$1" <<'PY'
import subprocess, sys
try:
    if sys.argv[1] == "linux":
        with open("/proc/%s/status" % int(sys.argv[2])) as f:
            n = next(int(line.split()[1]) for line in f if line.startswith("VmRSS:"))
    elif sys.argv[1] == "macos":
        n = int(subprocess.check_output(["ps", "-o", "rss=", "-p", sys.argv[2]],
                                        stderr=subprocess.DEVNULL).strip())
    else:
        sys.exit(2)
    if n < 0:
        sys.exit(2)
    print(n)
except (OSError, ValueError, StopIteration, subprocess.SubprocessError):
    sys.exit(2)
PY
}

# Established: PID's sockets to dport PORT. Listen: PID's local PORT.
# time-wait: all sockets with either port (no PID owner), Linux only.
ab_tcp_count() {
    python3 -I - "$(ab_os)" "$@" <<'PY'
import subprocess, sys
try:
    host, pid, port, state = sys.argv[1:]
    pid, port = str(int(pid)), str(int(port))
    if state not in ("established", "listen", "time-wait"):
        sys.exit(2)
    if host == "linux":
        filt = "( dport = :%s )" % port if state == "established" else "( sport = :%s )" % port
        if state == "time-wait":
            filt = "( dport = :%s or sport = :%s )" % (port, port)
        out = subprocess.check_output(["ss", "-Htnp", "state", "listening" if state == "listen" else state, filt], stderr=subprocess.DEVNULL)
        lines = out.decode().splitlines()
        print(sum(state == "time-wait" or ("pid=" + pid + ",") in line for line in lines))
    elif host == "macos" and state != "time-wait":
        tcpstate = {"established": "ESTABLISHED", "listen": "LISTEN"}[state]
        r = subprocess.run(["lsof", "-nP", "-a", "-p", pid, "-iTCP:" + port,
                            "-sTCP:" + tcpstate, "-FfnT"], stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, universal_newlines=True)
        # lsof returns 1 for an empty selection, too.
        if r.returncode not in (0, 1) or r.stderr or (r.returncode == 1 and r.stdout):
            sys.exit(2)
        n = 0
        for line in r.stdout.splitlines():
            if not line.startswith("n"):
                continue
            name = line[1:]
            if state == "established":
                n += "->" in name and name.rsplit("->", 1)[1].endswith(":" + port)
            else:
                n += "->" not in name and name.endswith(":" + port)
        print(n)
    else:
        sys.exit(2)
except (OSError, ValueError, subprocess.SubprocessError):
    sys.exit(2)
PY
}

ab_lz4_lib() {
    python3 -I - <<'PY'
import ctypes, ctypes.util, sys
names = ["liblz4.so.1", ctypes.util.find_library("lz4"),
         "/opt/homebrew/lib/liblz4.1.dylib", "/opt/homebrew/lib/liblz4.dylib",
         "/usr/local/lib/liblz4.1.dylib", "/usr/local/lib/liblz4.dylib"]
for name in names:
    if name:
        try:
            ctypes.CDLL(name)
        except OSError:
            continue
        print(name)
        sys.exit(0)
sys.exit(1)
PY
}

ab_wait_until() {  # SECONDS CMD...; run CMD until it succeeds or SECONDS of elapsed time pass.
    local end=$((SECONDS + $1))
    shift
    while :; do
        "$@" >/dev/null 2>&1 && return 0
        [ "$SECONDS" -lt "$end" ] || return 1
        sleep "${AB_WAIT_STEP:-0.2}" >/dev/null 2>&1 || return 1
        [ "$SECONDS" -lt "$end" ] || return 1
    done
}

ab_wait_http() {  # URL SECONDS; any HTTP status means the listener is ready.
    python3 -I - "$@" <<'PY'
import subprocess, sys, time
end = time.monotonic() + float(sys.argv[2])
while time.monotonic() < end:
    left = end - time.monotonic()
    try:
        r = subprocess.run(["curl", "--head", "-s", "-o", "/dev/null", "-w", "%{http_code}",
                            "--max-time", str(min(1, left)), sys.argv[1]],
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=left)
        if r.stdout.strip().isdigit() and int(r.stdout.strip()) >= 100:
            sys.exit(0)
    except subprocess.TimeoutExpired:
        break
    except OSError:
        sys.exit(1)
    time.sleep(min(0.1, max(0, end - time.monotonic())))
sys.exit(1)
PY
}

ab_timeout() (  # Allow at most ten seconds after TERM, including stubborn descendants.
    # The caller's own --kill-after/-k wins; some timeout implementations
    # (uutils coreutils) refuse the option twice.
    k="-k 10"
    case ${1:-} in --kill-after=*|-k|--kill-after) k= ;; esac
    if command -v timeout >/dev/null 2>&1; then
        timeout $k "$@"
        rc=$?
        # GNU timeout itself can be killed with the group during escalation.
        [ "$rc" = 137 ] && rc=124
        exit "$rc"
    elif command -v gtimeout >/dev/null 2>&1; then
        gtimeout $k "$@"
        rc=$?
        [ "$rc" = 137 ] && rc=124
        exit "$rc"
    else
        # -c preserves the command's stdin. A separate session owns its whole tree.
        exec python3 -I -c '
import os, signal, subprocess, sys, time
args = sys.argv[1:]
def seconds(s):
    units = {"s": 1, "m": 60, "h": 3600, "d": 86400}
    return float(s[:-1]) * units[s[-1]] if s[-1:] in units else float(s)
kill_after = 10
if args and args[0].startswith("--kill-after="):
    kill_after = seconds(args.pop(0).split("=", 1)[1])
elif args and args[0] in ("-k", "--kill-after"):
    args.pop(0)
    kill_after = seconds(args.pop(0))
limit = seconds(args.pop(0))
try:
    child = subprocess.Popen(args, start_new_session=True)
except OSError as e:
    print("ab_timeout: " + str(e), file=sys.stderr)
    sys.exit(127 if isinstance(e, FileNotFoundError) else 126)
def send(sig):
    try:
        os.killpg(child.pid, sig)
    except ProcessLookupError:
        pass
def forward(sig, frame):
    send(sig)
for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
    signal.signal(sig, forward)
try:
    rc = child.wait(timeout=limit if limit else None)
except subprocess.TimeoutExpired:
    send(signal.SIGTERM)
    end = time.monotonic() + kill_after
    while time.monotonic() < end:
        child.poll()  # reap the leader, but also wait for its descendants
        try:
            os.killpg(child.pid, 0)
        except ProcessLookupError:
            break
        time.sleep(min(0.1, max(0, end - time.monotonic())))
    send(signal.SIGKILL)
    child.wait()
    sys.exit(124)
sys.exit(rc if rc >= 0 else 128 - rc)
' "$@"
    fi
)

ab_no_remote_desktop() {
    if [ -z "${ANCHORBOLT_TEST_RD_ROOT:-}" ]; then
        mkdir -p "$1/no-remote-desktop" || return 1
        export ANCHORBOLT_TEST_RD_ROOT="$1/no-remote-desktop"
    fi
}

# Keep a registry on disk so background shell functions can record children too.
# Start time guards against recycled PIDs. Fixtures also register their own PID.
ab_track_pid() {  # [--parent PID] PID ...; default parent is the main shell.
    local p row parent stamp expected=$$
    if [ "${1:-}" = --parent ]; then expected=$2; shift 2; fi
    for p in "$@"; do
        case $p in ""|*[!0-9]*) continue ;; esac
        # Read parent and start time together; never adopt a recycled $! PID.
        row=$(LC_ALL=C ps -o ppid= -o lstart= -p "$p" 2>/dev/null) || row=
        read -r parent stamp <<< "$row"
        if [ "$parent" != "$expected" ] || [ -z "$stamp" ]; then
            echo "ab_track_pid: not registering $p: parent ${parent:-unavailable}, expected $expected" >&2
            continue
        fi
        printf '%s %s\n' "$p" "$stamp" >> "$AB_CHILDREN"
    done
    return 0
}

# Same registration-time parent check for concurrent launch loops.
ab_track_child() {
    ab_track_pid "$@"
}

ab_kill_pid() {  # SIGNAL PID ...; only signal identities already in the registry.
    python3 -I - "$AB_CHILDREN" "$@" <<'PY'
import os, signal, subprocess, sys
registry, sig = sys.argv[1:3]
sig = int(sig) if sig.isdigit() else getattr(signal, "SIG" + sig.removeprefix("SIG"))
with open(registry) as f:
    identities = {tuple(line.strip().split(None, 1)) for line in f}
failed = False
def exists(pid):
    try:
        os.kill(int(pid), 0)
        return True
    except ProcessLookupError:
        return False
    except OSError:
        return True
for pid in sys.argv[3:]:
    if not pid.isdigit() or int(pid) <= 0:
        continue
    stamp = None
    for attempt in range(2):
        try:
            stamp = subprocess.check_output(["ps", "-o", "lstart=", "-p", pid],
                env=dict(os.environ, LC_ALL="C"), stderr=subprocess.DEVNULL,
                universal_newlines=True, timeout=10).strip()
            break
        except subprocess.TimeoutExpired:
            if attempt == 0:
                continue
        except (OSError, subprocess.SubprocessError):
            pass
        break
    if not exists(pid):
        continue
    if not stamp or (pid, stamp) not in identities:
        reason = "identity could not be checked" if not stamp else "identity not registered"
        print("ab_kill_pid: not signalling %s: %s" % (pid, reason), file=sys.stderr)
        failed = True
        continue
    try:
        os.kill(int(pid), sig)
    except ProcessLookupError:
        pass
    except OSError as e:
        print("ab_kill_pid: not signalling %s: %s" % (pid, e), file=sys.stderr)
        failed = True
sys.exit(1 if failed else 0)
PY
}

ab_cleanup_children() {
    [ -f "${AB_CHILDREN:-}" ] || return 0
    python3 -I -c '
import os, signal, subprocess, sys, time
registry = sys.argv[1]
def snapshot():
    out = subprocess.check_output(["ps", "-axo", "pid=,ppid=,stat=,lstart="],
                                  env=dict(os.environ, LC_ALL="C"), universal_newlines=True)
    rows = {}
    for line in out.splitlines():
        fields = line.split(None, 3)
        if len(fields) == 4:
            rows[int(fields[0])] = (int(fields[1]), fields[2], fields[3].strip())
    return rows
owned = {}
signalled = set()
def alive():
    rows = snapshot()
    # Re-read registrations during the grace period too: a watchdog can race
    # TERM and start one last app. Verify every PID before adopting it.
    with open(registry) as f:
        for line in f:
            fields = line.split(None, 1)
            if len(fields) != 2 or not fields[0].isdigit():
                continue
            p, stamp = int(fields[0]), fields[1].strip()
            if p in rows and stamp in (rows[p][2], "child:%d" % rows[p][0]):
                owned[p] = rows[p][2]
    # Record descendants before stopping parents: watcher curl/sleep children,
    # supervised apps, and browser subprocesses belong to recorded launches.
    while True:
        added = {p: row[2] for p, row in rows.items()
                 if row[0] in owned and row[0] in rows
                 and rows[row[0]][2] == owned[row[0]] and p not in owned}
        if not added:
            break
        owned.update(added)
    live = [p for p, stamp in owned.items()
            if p in rows and rows[p][2] == stamp and not rows[p][1].startswith("Z")]
    with open(registry, "a") as f:
        for p in live:
            identity = (p, owned[p])
            if identity not in signalled:
                f.write("%d %s\n" % identity)
                signalled.add(identity)
                send(p, signal.SIGTERM)
                send(p, signal.SIGCONT)  # let a SIGSTOPped fixture handle TERM
    return live
def send(p, sig):
    try:
        os.kill(p, sig)
    except ProcessLookupError:
        pass
alive()
end = time.monotonic() + 3
# Keep observing for the full grace period, even if a parent has just exited:
# its last child may still be starting up and registering its own identity.
while time.monotonic() < end:
    alive()
    time.sleep(0.1)
for p in alive():
    send(p, signal.SIGKILL)
end = time.monotonic() + 2
while alive() and time.monotonic() < end:
    time.sleep(0.1)
if alive():
    sys.exit("cleanup: recorded children did not stop")
' "$AB_CHILDREN"
}

ab_wait_pid() {  # PID SECONDS; leave exit status collection to the shell wait.
    local end=$((SECONDS + $2)) state
    while kill -0 "$1" 2>/dev/null; do
        # Local ps normally cannot hang; a read failure is not proof of exit.
        state=$(ps -o stat= -p "$1" 2>/dev/null) || state=
        case $state in *Z*) return 0 ;; esac
        [ "$SECONDS" -lt "$end" ] || return 1
        sleep 0.1
    done
}

ab_wait_or_fail() {  # Never block a smoke indefinitely, even after a failed stop check.
    if ! ab_wait_pid "$1" "${2:-20}"; then
        echo "FAIL process $1 did not stop within ${2:-20}s" >&2
        exit 1  # EXIT cleanup sends TERM, then KILL if needed.
    fi
}

ab_track_browser() {  # run.mjs records /proc start ticks on Linux, ps on macOS.
    local pid stamp registered_stamp
    pid=$(cat "$1/chrome.pid")
    case $pid in ""|*[!0-9]*) return 0 ;; esac
    # This is not a $! child: the browser runner supplied its identity.
    registered_stamp=$(LC_ALL=C ps -o lstart= -p "$pid" 2>/dev/null) || return 0
    [ -n "$registered_stamp" ] || return 0
    if [ ! -f "$1/chrome.start" ]; then
        # The e2e runner records only the PID. Its unique scratch profile
        # identifies the recorded launch before we save its start time.
        case $(ps -o command= -p "$pid" 2>/dev/null) in
            *"--user-data-dir=$1/chrome-profile"*) printf '%s %s\n' "$pid" "$registered_stamp" >> "$AB_CHILDREN" ;;
        esac
        return 0
    fi
    if [ "$(ab_os)" = linux ]; then
        stamp=$(sed 's/^.*) //' "/proc/$pid/stat" 2>/dev/null | awk '{print $20}')
    else
        stamp=$(LC_ALL=C ps -o lstart= -p "$pid" 2>/dev/null | sed 's/^ *//; s/ *$//')
    fi
    [ -n "$stamp" ] && [ "$stamp" = "$(cat "$1/chrome.start")" ] &&
        printf '%s %s\n' "$pid" "$registered_stamp" >> "$AB_CHILDREN"
    return 0
}

# An older server may not have --open. Call before launches that need anonymous access.
ab_serve_open_args() {  # BINARY; fills AB_SERVE_OPEN, possibly empty on older versions.
    AB_SERVE_OPEN=()
    local help
    help=$("$1" serve --help) || return 1
    if printf '%s\n' "$help" | grep -Eq '^[[:space:]]*--open[[:space:]]'; then
        AB_SERVE_OPEN=(--open)
    fi
}

# For a smoke that puts a time limit on requests serve answers only once their
# rows are flushed. The limit is for serve, not for the disk, so on Linux the
# data goes to a new directory in memory (/dev/shm, a tmpfs with 200 MB free).
# Elsewhere it stays in DISK_DIR and the smoke skips those limits. Sets AB_DATA
# (not created in memory yet) and AB_DATA_MEMORY (empty on a disk), and says
# where the data is. Call it after the trap that runs ab_data_cleanup.
ab_data_dir() {  # NAME DISK_DIR
    AB_DATA=$2 AB_DATA_DISK=$2 AB_DATA_MEMORY=
    if [ "$(ab_os)" = linux ] && [ "$(stat -f -c %T /dev/shm 2>/dev/null)" = tmpfs ] &&
        [ "$(df -Pk /dev/shm | awk 'NR == 2 {print $4}')" -ge 204800 ]; then
        AB_DATA_MEMORY=$(mktemp -d "/dev/shm/ab-$1.XXXXXX") || return 1
        AB_DATA=$AB_DATA_MEMORY/data
        echo "data directory: $AB_DATA (in memory)"
    else
        echo "data directory: $AB_DATA (on a disk: no time limits on requests that wait for a flush)"
    fi
}
ab_data_cleanup() {  # with KEEP=1 the data moves to DISK_DIR, beside what is kept
    [ -n "${AB_DATA_MEMORY:-}" ] || return 0
    if [ "${KEEP:-0}" = 1 ] && [ -d "$AB_DATA" ]; then cp -R "$AB_DATA" "$AB_DATA_DISK"; fi
    rm -rf "${AB_DATA_MEMORY:?}"
    AB_DATA_MEMORY=
}
