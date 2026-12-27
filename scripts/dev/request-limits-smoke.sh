#!/usr/bin/env bash
# Request body limits smoke test over real HTTP. Checks:
#   a. missing/wrong credentials refused within 2 s, without 100 Continue
#   b. pre-sign-in trickles cut in 8-17 s; venue 408 has the JSON error shape
#   b2. a first-byte stall gets 408 in 4-17 s
#   c. body-less routes reject Content-Length; GET rejects chunked bodies (400)
#   c2. timed routes reject chunked bodies (411) within 2 s
#   c3. body-less POSTs answer without reading chunks, close promptly, and work under load
#   d. login's 16 KiB limit (413), then a working login and session cookie
#   e. 80 anonymous tricklers: ten signed-in requests, each within 1 s
#   f. an unfinished request header is cut in 3-9 s
#   g. an authenticated heartbeat frame is acknowledged
#   h. Linux FD exhaustion: operator/apps/MCP return 5xx, records/pair never 401;
#      registry read logs are throttled, registries and acknowledged records survive
#   i. a slow dashboard script reply ends by 60 s (except macOS); normal curl gets the complete script
#   j. deeply nested JSON is answered as malformed
#   k. Linux listener Send-Q fits the pool burst, subject to somaxconn
#
#   scripts/dev/request-limits-smoke.sh [path to anchorbolt-server binary]
#
# Everything lives in a temp dir (honors TMPDIR); servers bind 127.0.0.1 on
# free ports. Needs python3, curl, jq. Never prints token values.
# SMOKE_PORT / SMOKE_FD_PORT / SMOKE_SLOW_PORT / SMOKE_OPEN_PORT override ports; SMOKE_PORT_MIN / SMOKE_PORT_MAX
# set the range (lib/ports.sh).
set +x
set -u

source "$(cd "$(dirname "$0")" && pwd)/lib/portable.sh"
source "$(cd "$(dirname "$0")" && pwd)/lib/proto.sh"

SBIN=${1:-${ANCHORBOLT_SERVER:-$(ab_bin "$(cd "$(dirname "$0")/../.." && pwd)/server" anchorbolt-server)}}
if [ ! -x "$SBIN" ]; then
    echo "no $SBIN: build server/ first, or give the path" >&2
    exit 2
fi
SBIN=$(cd "$(dirname "$SBIN")" && pwd)/$(basename "$SBIN")
for t in python3 curl jq; do
    command -v "$t" >/dev/null || { echo "needs $t" >&2; exit 2; }
done
source "$(cd "$(dirname "$0")" && pwd)/lib/ports.sh"
pick_port PORT FD_PORT SLOW_PORT OPEN_PORT

T=$(mktemp -d "${TMPDIR:-/tmp}/ab-request-limits.XXXXXX") || exit 2
T=$(cd "$T" && pwd -P) || exit 2
export AB_CHILDREN=$T/children.pids
: > "$AB_CHILDREN"
ab_no_remote_desktop "$T" || exit 2
export XDG_STATE_HOME=$T/xdg-state XDG_CONFIG_HOME=$T/xdg-config HOME=$T/home
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME" "$HOME"
DATA=$T/data
URL=http://127.0.0.1:$PORT
SERVE_PID=
FD_PID=
FAILS=0
SKIPS=0
RESULTS=()
VER=$("$SBIN" --version | awk '{print $2}')
WIRE=$(cd "$(dirname "$0")" && pwd)/abwire.py
FRAMES=application/vnd.anchorbolt.frames

log() { echo "[$(date +%H:%M:%S)] $*"; }
result() {  # $1 = PASS/FAIL/SKIP, $2 = text
    RESULTS+=("$1 $2"); log "$1 $2"
    if [ "$1" = FAIL ]; then
        FAILS=$((FAILS + 1))
        # The log written last.
        local serve_log
        serve_log=$(ls -t "$T"/*serve.log 2>/dev/null | head -n 1)
        if [ -s "$serve_log" ]; then
            echo "  last lines of ${serve_log##*/}:"
            tail -n 15 "$serve_log" | sed 's/^/  | /'
        fi
    fi
    [ "$1" = SKIP ] && SKIPS=$((SKIPS + 1))
    return 0
}
check() {  # $1 = text, rest = command; PASS when it succeeds
    local what=$1; shift
    if "$@"; then result PASS "$what"; else result FAIL "$what"; fi
}
cleanup() {
    ab_cleanup_children || return 1
    rm -rf "$T"
}
trap 'rc=$?; cleanup || rc=1; exit "$rc"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
finish() {
    echo "$((${#RESULTS[@]} - FAILS - SKIPS)) passed, $FAILS failed"
    [ "$SKIPS" -eq 0 ] || echo "$SKIPS skipped"
    [ "$FAILS" -eq 0 ] && exit 0
    exit 1
}
ready() { kill -0 "$1" 2>/dev/null && [ "$(curl -s --max-time 1 -o /dev/null -w '%{http_code}' "$2/")" = 200 ]; }
listen_backlog() {  # port, requested minimum
    local port=$1 minimum=$2 cap listeners
    if [ "$(uname -s)" = Darwin ]; then
        # netstat -L prints qlen/incqlen/maxqlen for each listener. Under some
        # parents (seen: Homebrew python) it prints nothing and still exits 0.
        if ! cap=$(sysctl -n kern.ipc.somaxconn) || ! listeners=$(netstat -anL -p tcp) || [ -z "$listeners" ]; then
            result SKIP "k. listen backlog: netstat or sysctl shows nothing here"
            return
        fi
        [ "$cap" -ge "$minimum" ] || minimum=$cap
        listeners=$(awk -v a="127.0.0.1.$port" '$2 == a {split($1, q, "/"); print q[3]}' <<< "$listeners")
        if [[ $listeners =~ ^[0-9]+$ ]] && [ "$listeners" -ge "$minimum" ]; then
            result PASS "k. port $port listener queue limit $listeners, at least $minimum"
        else
            result FAIL "k. port $port listener missing or queue limit below $minimum (got '$listeners')"
        fi
        return
    fi
    if [ "$(uname -s)" != Linux ]; then
        result SKIP "k. listen backlog: effective Send-Q check needs Linux ss or macOS netstat"
        return
    fi
    if ! command -v ss >/dev/null; then
        result SKIP "k. listen backlog: ss is missing"
        return
    fi
    if ! read -r cap < /proc/sys/net/core/somaxconn || [[ ! $cap =~ ^[0-9]+$ ]]; then
        result SKIP "k. listen backlog: cannot read net.core.somaxconn"
        return
    fi
    [ "$cap" -ge "$minimum" ] || minimum=$cap
    # Without socket diagnostics (some containers) ss fails, or shows 0.
    if ! listeners=$(ss -Hltn "src 127.0.0.1:$port") ||
        [ "$(awk '{print $3}' <<< "$listeners")" = 0 ]; then
        result SKIP "k. listen backlog: ss cannot read it here"
        return
    fi
    if awk -v minimum="$minimum" '
        NF < 3 || $3 !~ /^[0-9]+$/ || $3 < minimum { bad = 1 }
        END { exit (NR == 0 || bad) }
    ' <<< "$listeners"; then
        result PASS "k. port $port listener Send-Q at least $minimum"
    else
        result FAIL "k. port $port listener missing or Send-Q below $minimum"
    fi
}
req() { CODE=$(curl -s --max-time 5 -o "$T/body" -D "$T/head" -w '%{http_code}' "$@"); }
login() {  # URL, operator token, cookie jar, raw Cookie header file
    req -c "$3" -H 'Content-Type: application/json' \
        -d "$(jq -nc --arg token "$2" '{token:$token}')" "$1/api/login"
    [ "$CODE" = 200 ] || return 1
    python3 -I - "$3" "$4" <<'PY'
import http.cookiejar, pathlib, sys
jar = http.cookiejar.MozillaCookieJar(sys.argv[1])
jar.load(ignore_discard=True, ignore_expires=True)
cookies = [c for c in jar if c.name == "abtoken" and c.value.startswith("os-")]
if len(cookies) != 1:
    sys.exit(1)
pathlib.Path(sys.argv[2]).write_text("abtoken=" + cookies[0].value)
PY
}

# A single slow sender. Read readiness wins over the next trickle; a failed
# send is NOT proof of a refusal (drain the socket and inspect the response).
trickle() {  # auth|body|first|header, path, method, content-type, token file or -, Expect or -
    python3 -I - "$PORT" "$VER" "$@" <<'PY'
import io, http.client, json, os, pathlib, select, socket, sys, time
port, version, mode, path, method, content_type, token_file, expect = sys.argv[1:]
limit = {"auth": 2, "body": 17, "first": 17, "header": 9}[mode]
interval = 0.2 if mode == "auth" else 0.5
headers = f"{method} {path} HTTP/1.1\r\nHost: 127.0.0.1\r\n"
if mode == "header":
    headers += "X-Slow: "
else:
    headers += f"Content-Type: {content_type}\r\nConnection: close\r\n"
    length = 100 if mode == "first" else 1000 if mode == "body" else 1000000
    headers += f"Content-Length: {length}\r\n"
    if token_file != "-":
        headers += "Authorization: Bearer " + pathlib.Path(token_file).read_text().strip() + "\r\n"
    if expect != "-":
        headers += "Expect: 100-continue\r\n"
    headers += "\r\n"
data, status, closed, elapsed = b"", None, False, 0.0
with socket.create_connection(("127.0.0.1", int(port)), timeout=2) as sock:
    start = time.monotonic()
    sock.sendall(headers.encode())
    end, next_byte = start + limit, start + interval
    if mode == "first":
        next_byte = end + 1  # never send a body byte
    while time.monotonic() < end:
        now = time.monotonic()
        readable, _, _ = select.select([sock], [], [], max(0, min(end, next_byte) - now))
        if readable:
            try:
                chunk = sock.recv(65536)
            except ConnectionResetError:
                chunk = b""
            if not chunk:
                closed = True
                break
            data += chunk
            if b"\r\n" in data:
                status = int(data.split(b"\r\n", 1)[0].split()[1])
                break  # the FIRST status, including any forbidden 100
        if time.monotonic() >= next_byte:
            try:
                sock.sendall(b"x")
            except OSError:
                pass
            next_byte = time.monotonic() + interval
    elapsed = time.monotonic() - start
    # Only the venue timeout needs a complete response body. A separate 2 s
    # drain deadline cannot turn a late status into an on-time one.
    if mode == "body" and path.startswith("/api/v/") and status == 408:
        drain_end = time.monotonic() + 2
        while time.monotonic() < drain_end:
            if not select.select([sock], [], [], max(0, drain_end - time.monotonic()))[0]:
                break
            try:
                chunk = sock.recv(65536)
            except ConnectionResetError:
                chunk = b""
            if not chunk:
                break
            data += chunk
print(f"  {method} {path}: {elapsed:.3f}s, {status if status is not None else 'closed' if closed else 'deadline'}", flush=True)
ok = ((status == 401 and elapsed <= 2) if mode == "auth" else
      (8 <= elapsed <= 17 and status == 408) if mode == "body" else
      (4 <= elapsed <= 17 and status == 408) if mode == "first" else
      (3 <= elapsed <= 9 and ((closed and not data) or (status is not None and 400 <= status < 500))))
if mode == "body" and path.startswith("/api/v/"):
    class BufferedSocket:
        def makefile(self, *args): return io.BytesIO(data)
    response = http.client.HTTPResponse(BufferedSocket())
    response.begin()
    body = json.loads(response.read())
    ok = (ok and response.getheader("Content-Type", "").startswith("application/json")
          and body.get("ok") is False and body.get("error") == "bad_request"
          and all(body.get(k) == os.environ[v] for k, v in
                  (("proto", "AB_PROTO_MAX"), ("protoMin", "AB_PROTO_MIN"), ("protoMax", "AB_PROTO_MAX"))) and body.get("version") == version
          and isinstance(body.get("message"), str) and bool(body["message"]))
sys.exit(0 if ok else 1)
PY
}

# Complete small bodies, oversized headers alone, or one oversized chunk.
immediate() {  # method, path, Content-Length number|chunked, body, status, seconds
    python3 -I - "$PORT" "$T/cookie" "$@" <<'PY'
import pathlib, select, socket, sys, time
port, cookie_file, method, path, framing, body, expected, bound = sys.argv[1:]
body = (b"x" * 20000) if body == "oversized" else body.encode()
headers = (f"{method} {path} HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n"
           "Content-Type: application/json\r\nCookie: " + pathlib.Path(cookie_file).read_text() + "\r\n")
if framing == "chunked":
    headers += "Transfer-Encoding: chunked\r\n"
    body = f"{len(body):x}\r\n".encode() + body + b"\r\n0\r\n\r\n"
else:
    headers += f"Content-Length: {framing}\r\n"
data = b""
with socket.create_connection(("127.0.0.1", int(port)), timeout=2) as sock:
    start = time.monotonic()
    sock.sendall(headers.encode() + b"\r\n")
    if body:
        try:
            sock.sendall(body)
        except OSError:
            pass  # an early 400/413 can race the upload
    end = start + float(bound)
    while b"\r\n" not in data and time.monotonic() < end:
        if not select.select([sock], [], [], max(0, end - time.monotonic()))[0]:
            break
        try:
            chunk = sock.recv(65536)
        except ConnectionResetError:
            chunk = b""
        if not chunk:
            break
        data += chunk
    elapsed = time.monotonic() - start
status = data.split(b"\r\n", 1)[0].split()[1:2] if b"\r\n" in data else []
print(f"  {method} {path} ({framing}): {elapsed:.3f}s, status {status[0].decode() if status else 'none'}")
sys.exit(0 if status == [expected.encode()] and elapsed <= float(bound) else 1)
PY
}

bodyless() {  # slow|hold|reuse|effects, port, serve PID, cookie file or -
    python3 -I - "$@" "$T/operator.token" <<'PY'
import asyncio, http.cookies, json, pathlib, re, sys, time
mode, port, pid, cookie_file, token_file = sys.argv[1:]
port = int(port)
cookie = pathlib.Path(cookie_file).read_text() if cookie_file != "-" else ""
token = pathlib.Path(token_file).read_text() if cookie else ""
paths = ["/api/logout", "/api/share/exit", "/api/my/login-code", "/api/alert/smk/clear"]
framing = [("zeros", b"", b"0"), ("extension", b"0;", b"x"),
           ("trailer", b"0\r\n", b"X-A: b"), ("silence", b"", b"")]

def headers(path, credential, method="POST", framing="Transfer-Encoding: chunked\r\n"):
    return (f"{method} {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n" +
            (f"Cookie: {credential}\r\n" if credential else "") + framing + "\r\n").encode()

async def response(reader):
    head = await reader.readuntil(b"\r\n\r\n")
    lines = head.decode().split("\r\n")
    status = int(lines[0].split()[1])
    fields = [line.split(":", 1) for line in lines[1:] if line]
    fields = [(k.lower(), v.strip()) for k, v in fields]
    length = int(next(v for k, v in fields if k == "content-length"))
    return status, fields, await reader.readexactly(length)

async def dispose(writer):
    writer.close()
    try:
        await asyncio.wait_for(writer.wait_closed(), 1)
    except (OSError, asyncio.TimeoutError):
        pass

async def normal(path, credential="", method="GET", body=b"", limit=2):
    start, phase = time.monotonic(), "connect"
    async def exchange():
        nonlocal phase
        reader, writer = await asyncio.open_connection("127.0.0.1", port)
        phase = f"reply (connected after {time.monotonic() - start:.3f}s)"
        try:
            writer.write(headers(path, credential, method,
                         f"Content-Length: {len(body)}\r\nContent-Type: application/json\r\nConnection: close\r\n") + body)
            await writer.drain()
            return await response(reader)
        finally:
            await dispose(writer)
    try:
        return await asyncio.wait_for(exchange(), limit)
    except (OSError, EOFError, asyncio.TimeoutError) as error:
        raise AssertionError(f"{method} {path}: {type(error).__name__} after "
                             f"{time.monotonic() - start:.3f}s, waiting for {phase}") from error

def session(reply):
    # An error's body says why; a 200 is never printed.
    assert reply[0] == 200, f"login failed: status {reply[0]}, {reply[2][:120]!r}"
    jar = http.cookies.SimpleCookie()
    for key, value in reply[1]:
        if key == "set-cookie": jar.load(value)
    value = jar["abtoken"].value
    assert value.startswith("os-"), "login did not mint a session"
    return "abtoken=" + value

async def credential(path):
    # Keep logout probes independent of the session used by /api/apps.
    if cookie and path == "/api/logout":
        start = time.monotonic()
        reply = await normal("/api/login", method="POST", body=json.dumps({"token": token}).encode())
        if reply[0] != 200: print(f"  c3 login: status {reply[0]} after {time.monotonic() - start:.3f}s", flush=True)
        return session(reply)
    return cookie

def validate(reply, expected, path):
    assert reply[0] == expected and expected not in (400, 408, 411, 500), "unexpected POST status"
    if path == "/api/my/login-code" and cookie:
        assert re.fullmatch(r"[0-9]{6}", json.loads(reply[2]).get("code", "")), "missing six digit code"

async def probe(path, expected, pattern=None, body=b"", credential_value=None, reuse=False, peers=None, quiet=False):
    auth = await credential(path) if credential_value is None else credential_value
    want = await normal("/api/me", cookie) if reuse else None
    start = time.monotonic()
    reader, writer = await asyncio.wait_for(asyncio.open_connection("127.0.0.1", port), 2)
    if peers is not None: peers.add(writer.get_extra_info("sockname")[1])
    async def trickle():
        prefix, repeat = pattern[1:]
        index = 0
        while repeat:
            byte = prefix[index:index+1] if index < len(prefix) else repeat[(index-len(prefix)) % len(repeat):][:1]
            writer.write(byte)
            await writer.drain()
            index += 1
            await asyncio.sleep(0.3)
    sender = None
    try:
        writer.write(headers(path, auth) + body)
        await writer.drain()
        if pattern: sender = asyncio.create_task(trickle())
        reply = await asyncio.wait_for(response(reader), max(0, start + 6 - time.monotonic()))
        replied = time.monotonic() - start
        validate(reply, expected, path)
        assert ("connection", "close") in reply[1], "missing Connection: close"
        if reuse:
            try:
                writer.write(headers("/api/me", cookie, "GET", "Content-Length: 0\r\nConnection: close\r\n"))
                await writer.drain()
            except (BrokenPipeError, ConnectionResetError):
                pass  # A failed write alone is not proof of a clean close.
            try:
                second = await asyncio.wait_for(reader.read(), max(0, start + 6 - time.monotonic()))
            except ConnectionResetError:
                second = b""
            if second:
                buffered = asyncio.StreamReader()
                buffered.feed_data(second)
                buffered.feed_eof()
                actual = await response(buffered)
                assert actual[0] == want[0] and actual[2] == want[2], "incorrect second reply"
                assert not await buffered.read(), "extra response to chunk data"
        else:
            assert not await asyncio.wait_for(reader.read(), max(0, start + 6 - time.monotonic())), "extra HTTP response"
        lived = time.monotonic() - start
        assert lived < 6, "connection lived at least 6 s"
        if not quiet:
            print(f"  {path} ({pattern[0] if pattern else 'reuse' if reuse else 'empty'}): status={reply[0]}, reply={replied:.3f}s close={lived:.3f}s", flush=True)
        return reply, lived
    finally:
        if sender:
            sender.cancel()
            await asyncio.gather(sender, return_exceptions=True)
        await dispose(writer)

async def hold(expected):
    peers, counts, lives = set(), [0] * 40, []
    end = time.monotonic() + 5
    maxima = [0, 0]
    def connections():
        rows = [line.split() for line in pathlib.Path("/proc/net/tcp").read_text().splitlines()[1:]]
        return [row for row in rows if int(row[1].split(":")[1], 16) == port]
    async def client(index):
        path = paths[index % len(paths)]
        while time.monotonic() < end:
            _, lived = await probe(path, expected[path], framing[index % 3], peers=peers, quiet=True)
            counts[index] += 1
            lives.append(lived)
            await asyncio.sleep(0.05)  # a load of clients, not a flood that uses up local ports
    async def sample():
        next_sample = time.monotonic()
        while time.monotonic() < end:
            status = pathlib.Path(f"/proc/{pid}/status").read_text().splitlines()
            threads = int(next(line.split()[1] for line in status if line.startswith("Threads:")))
            maxima[0] = max(maxima[0], threads)
            maxima[1] = max(maxima[1], sum(row[3] == "01" for row in connections()))
            next_sample += 0.1
            await asyncio.sleep(max(0, next_sample - time.monotonic()))
    async def apps():
        while time.monotonic() < end:
            start = time.monotonic()
            reply = await normal("/api/apps", cookie, limit=1)
            elapsed = time.monotonic() - start
            print(f"  hold GET /api/apps: status={reply[0]}, {elapsed:.3f}s", flush=True)
            assert reply[0] == 200 and elapsed < 1, "apps stalled under load"
            await asyncio.sleep(0.4)
    tasks = [asyncio.create_task(client(i)) for i in range(40)]
    tasks += [asyncio.create_task(sample()), asyncio.create_task(apps())]
    try:
        # Clients stop reconnecting at 5 s; let the server close their last sockets.
        await asyncio.wait_for(asyncio.gather(*tasks), 8)
        remaining = True
        while time.monotonic() < end + 3:
            remaining = any(int(row[2].split(":")[1], 16) in peers and row[3] not in ("06", "0A")
                            for row in connections())
            if not remaining: break
            await asyncio.sleep(0.1)
        assert all(counts) and lives and max(lives) < 6, "load clients did not all complete promptly"
        assert not remaining and time.monotonic() < end + 3, "load connections remain after 3 s"
    finally:
        print(f"  hold: max Threads={maxima[0]}, established={maxima[1]}, connections={sum(counts)}, max lifetime={max(lives, default=0):.3f}s, drain={max(0, time.monotonic()-end):.3f}s", flush=True)
        for task in tasks: task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)

async def main():
    expected = {}
    for path in paths:
        reply = await normal(path, await credential(path), "POST")
        validate(reply, reply[0], path)
        expected[path] = reply[0]
    if mode == "slow":
        for path in paths:
            for pattern in framing:
                await probe(path, expected[path], pattern)
    elif mode == "hold":
        await hold(expected)
    elif mode == "reuse":
        data = headers("/api/me", cookie, "GET", "Content-Length: 0\r\n")
        for path in paths:
            for body in (b"0\r\n\r\n", f"{len(data):x}\r\n".encode() + data + b"\r\n0\r\n\r\n"):
                # Also drain without a real second request: an injected reply
                # must not masquerade as the legitimate GET's response.
                await probe(path, expected[path], body=body)
                await probe(path, expected[path], body=body, reuse=True)
    else:
        if cookie:
            reply, _ = await probe("/api/my/login-code", 200, body=b"0\r\n\r\n")
            code = json.loads(reply[2])["code"]
            signed_in = session(await normal("/api/login/code", method="POST", body=json.dumps({"code": code}).encode()))
            assert (await normal("/api/apps", signed_in))[0] == 200, "code session unusable"
            await probe("/api/logout", 200, body=b"0\r\n\r\n", credential_value=signed_in)
            assert (await normal("/api/apps", signed_in))[0] == 401, "logout did not revoke session"
            print("  login code redeemed (200); logout revoked that session (401)", flush=True)
        reply, _ = await probe("/api/share/exit", 200, body=b"0\r\n\r\n", credential_value=(cookie + "; " if cookie else "") + "abshare=old")
        assert any(k == "set-cookie" and v.startswith("abshare=") and "; Max-Age=0" in v
                   for k, v in reply[1]), "share cookie not cleared"
        print("  share/exit clears abshare with Max-Age=0", flush=True)

try:
    asyncio.run(main())
except Exception as error:
    detail = str(error) if isinstance(error, AssertionError) else type(error).__name__
    print(f"  c3 {mode}: {detail}", flush=True)  # Never print credentials or codes.
    sys.exit(1)
PY
}

batch() {  # output file, spool, first seq, last seq
    python3 -I - "$WIRE" "$VER" "$@" <<'PY'
import json, pathlib, sys, time
sys.dont_write_bytecode = True
sys.path.insert(0, str(pathlib.Path(sys.argv[1]).parent))
from abwire import frame, proto_fields
version, output, spool, first, last = sys.argv[2:]
now = time.time_ns() // 1000000
items = [({**proto_fields(), "version": version, "spool": spool, "from": 1, "sentAt": now}, b"")]
for seq in range(int(first), int(last) + 1):
    items.append(({"seq": seq, "at": now, "kind": "heartbeat"},
                  json.dumps({"app": {"mark": f"limits-{seq}"}}).encode()))
pathlib.Path(output).write_bytes(frame(items))
PY
}
records() {  # URL, app, token, frames file
    req -H "Authorization: Bearer $3" -H "Content-Type: $FRAMES" \
        --data-binary "@$4" "$1/api/v/$2/records"
}
ack() {  # spool, contiguous seq
    [ "$CODE" = 200 ] && jq -e --arg spool "$1" --argjson seq "$2" --arg p "$AB_PROTO_MAX" --arg lo "$AB_PROTO_MIN" --arg hi "$AB_PROTO_MAX" \
        '.ok == true and .proto == $p and .protoMin == $lo and .protoMax == $hi and .spool == $spool and .seq == $seq and .ahead == []' "$T/body" >/dev/null
}

OP=$("$SBIN" token operator new smoke --role admin --data "$DATA" 2> "$T/operator.err" | grep -o 'op-[0-9a-f]*' | head -1)
TOKEN=$("$SBIN" token agent new smk --data "$DATA" 2> "$T/agent.err" | grep -o 'tc-[0-9a-f]*' | head -1)
check "admin operator token captured" test -n "$OP"
check "smk agent token captured" test -n "$TOKEN"
[ -n "$OP" ] && [ -n "$TOKEN" ] || finish
printf '%s' "$TOKEN" > "$T/agent.token"
(umask 077; printf '%s' "$OP" > "$T/operator.token")
"$SBIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 --threads 2 > "$T/serve.log" 2>&1 &
SERVE_PID=$!; ab_track_pid "$SERVE_PID"
if ! ab_wait_until 30 ready "$SERVE_PID" "$URL"; then result FAIL "serve did not start within 30 s"; finish; fi
listen_backlog "$PORT" 128

check "a. anonymous records, no 100 Continue, within 2 s" trickle auth /api/v/smk/records POST "$FRAMES" - expect
check "a. anonymous control within 2 s" trickle auth /api/v/smk/control POST application/json - -
check "a. anonymous MCP within 2 s" trickle auth /mcp POST application/json - -
check "a. anonymous command within 2 s" trickle auth /api/command/smk POST application/json - -
check "a. anonymous apps within 2 s" trickle auth /api/apps GET application/json - -
check "a. smk token cannot send other app's records" trickle auth /api/v/other/records POST "$FRAMES" "$T/agent.token" -

trickle body /api/login POST application/json - - > "$T/login-time.out" 2>&1 &
LOGIN_PID=$!; ab_track_pid "$LOGIN_PID"
trickle body /api/v/pair POST application/json - - > "$T/pair-time.out" 2>&1 &
PAIR_PID=$!; ab_track_pid "$PAIR_PID"
ab_wait_or_fail "$LOGIN_PID" 22
check "b. login body cut in 8-17 s" wait "$LOGIN_PID"
cat "$T/login-time.out"
ab_wait_or_fail "$PAIR_PID" 22
check "b. pair body cut in 8-17 s with venue JSON on 408" wait "$PAIR_PID"
cat "$T/pair-time.out"
check "b2. login first-byte stall -> 408 in 4-17 s" trickle first /api/login POST application/json - -

if login "$URL" "$OP" "$T/cookies" "$T/cookie"; then
    result PASS "session established for body-less route checks"
else
    result FAIL "could not establish dashboard session"
    finish
fi
check "c. GET me with hello -> 400" immediate GET /api/me 5 hello 400 2
check "c. GET / with 16 MB declared, no upload -> 400 within 2 s" immediate GET / 16000000 '' 400 2
check "c. logout with {} -> 400" immediate POST /api/logout 2 '{}' 400 2
check "c. GET me with a chunk -> 400" immediate GET /api/me chunked hello 400 2
check "c2. login with a small chunk -> 411 within 2 s" immediate POST /api/login chunked '{}' 411 2

# c3. Run the same probes against signed-in and operator-free servers.
(umask 077; printf '%s' "$OP" > "$T/operator.token")
OPEN_URL=http://127.0.0.1:$OPEN_PORT
"$SBIN" serve --open --data "$T/c3-data" --port "$OPEN_PORT" --bind 127.0.0.1 --threads 2 > "$T/c3-serve.log" 2>&1 &
OPEN_PID=$!; ab_track_pid "$OPEN_PID"
if ! ab_wait_until 30 ready "$OPEN_PID" "$OPEN_URL"; then result FAIL "c3. open serve did not start within 30 s"; finish; fi
listen_backlog "$OPEN_PORT" 128
for mode in closed open; do
    if [ "$mode" = closed ]; then
        C3_PORT=$PORT C3_PID=$SERVE_PID C3_COOKIE=$T/cookie
    else
        C3_PORT=$OPEN_PORT C3_PID=$OPEN_PID C3_COOKIE=-
    fi
    check "c3. $mode slow chunk framing and silence: normal reply and close within 6 s" \
        bodyless slow "$C3_PORT" "$C3_PID" "$C3_COOKIE"
    if [ -r /proc/net/tcp ] && [ -r "/proc/$C3_PID/status" ]; then
        check "c3. $mode 40 reconnecting clients: prompt apps and no lingering connections" \
            bodyless hold "$C3_PORT" "$C3_PID" "$C3_COOKIE"
    else
        result SKIP "c3. $mode hold needs /proc (Linux)"
    fi
    check "c3. $mode reuse after reply; chunk data never becomes a request" \
        bodyless reuse "$C3_PORT" "$C3_PID" "$C3_COOKIE"
    check "c3. $mode empty chunked POST effects" bodyless effects "$C3_PORT" "$C3_PID" "$C3_COOKIE"
done
kill "$OPEN_PID" 2>/dev/null
ab_wait_or_fail "$OPEN_PID" 20; wait "$OPEN_PID" 2>/dev/null
check "c3. fresh session for later sections" login "$URL" "$OP" "$T/cookies" "$T/cookie"

check "d. login with 20000 declared, no upload -> 413 within 2 s" immediate POST /api/login 20000 '' 413 2
check "c2. authenticated live view with a chunk -> 411 within 2 s" immediate POST /api/live/smk/view chunked '{}' 411 2
check "d. authenticated live view with 20000 declared -> 413" immediate POST /api/live/smk/view 20000 '' 413 2
check "d. valid login still returns 200 and sets session cookie" login "$URL" "$OP" "$T/cookies" "$T/cookie"
req -b "$T/cookies" "$URL/api/apps"
check "d. signed-in apps returns 200" test "$CODE" = 200

prompt_under_load() {
    python3 -I - "$PORT" "$T/cookie" <<'PY'
import asyncio, pathlib, statistics, sys, time
port = int(sys.argv[1])
cookie = pathlib.Path(sys.argv[2]).read_text()
headers = ("POST /api/v/smk/records HTTP/1.1\r\nHost: 127.0.0.1\r\n"
           "Content-Type: application/vnd.anchorbolt.frames\r\n"
           "Content-Length: 1000000\r\nConnection: close\r\n\r\n").encode()

async def main():
    stop = asyncio.Event()
    connected = [asyncio.Event() for _ in range(80)]
    async def client(index):
        while not stop.is_set():
            writer = None
            try:
                reader, writer = await asyncio.wait_for(asyncio.open_connection("127.0.0.1", port), 2)
                writer.write(headers)
                await asyncio.wait_for(writer.drain(), 1)
                connected[index].set()
                next_byte = time.monotonic() + 0.5
                while not stop.is_set():
                    left = max(0.001, next_byte - time.monotonic())
                    try:
                        if not await asyncio.wait_for(reader.read(4096), left):
                            break
                    except asyncio.TimeoutError:
                        writer.write(b"x")
                        await asyncio.wait_for(writer.drain(), 1)
                        next_byte = time.monotonic() + 0.5
            except (OSError, asyncio.TimeoutError):
                pass
            finally:
                if writer is not None:
                    writer.close()
                    try:
                        await asyncio.wait_for(writer.wait_closed(), 1)
                    except (OSError, asyncio.TimeoutError):
                        pass
            # Refused at once: pace the reconnects so the load stays N
            # clients, not a connection flood that depends on the runner.
            if not stop.is_set():
                await asyncio.sleep(0.2)
    async def apps():
        start = time.monotonic()
        writer, status = None, None
        async def exchange():
            nonlocal writer
            reader, writer = await asyncio.open_connection("127.0.0.1", port)
            writer.write(("GET /api/apps HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                          f"Cookie: {cookie}\r\nConnection: close\r\n\r\n").encode())
            await writer.drain()
            reply = await reader.read()  # Connection: close; include the full reply
            return int(reply.split(b"\r\n", 1)[0].split()[1])
        try:
            status = await asyncio.wait_for(exchange(), 1)  # total, not per read
        except (OSError, asyncio.TimeoutError, ValueError, IndexError):
            pass
        finally:
            if writer is not None:
                writer.close()
                try:
                    await asyncio.wait_for(writer.wait_closed(), 1)
                except (OSError, asyncio.TimeoutError):
                    pass
        return status, time.monotonic() - start
    tasks = [asyncio.create_task(client(i)) for i in range(80)]
    samples, ok = [], True
    try:
        start = time.monotonic()
        await asyncio.wait_for(asyncio.gather(*(e.wait() for e in connected)), 20)
        print(f"  80 clients connected in {time.monotonic() - start:.3f}s")
        for i in range(10):
            status, elapsed = await apps()
            samples.append(elapsed)
            print(f"  apps {i + 1}: {status}, {elapsed:.3f}s")
            ok = ok and status == 200 and elapsed <= 1
        print(f"  apps median={statistics.median(samples):.3f}s max={max(samples):.3f}s")
    finally:
        stop.set()
        start = time.monotonic()
        try:
            await asyncio.wait_for(asyncio.gather(*tasks), 5)
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)
        print(f"  all load clients stopped in {time.monotonic() - start:.3f}s")
    return ok
sys.exit(0 if asyncio.run(main()) else 1)
PY
}
check "e. ten signed-in requests each within 1 s under 80-client load" prompt_under_load
check "f. unfinished header cut in 3-9 s" trickle header /api/me GET application/json - -
if batch "$T/g.bin" smoketest 1 1; then
    records "$URL" smk "$TOKEN" "$T/g.bin"
    check "g. framed heartbeat -> 200, ack smoketest/1" ack smoketest 1
else
    result FAIL "g. could not build frames"
fi

if [ ! -d /proc/self/fd ]; then
    result SKIP "h. needs /proc (Linux)"
else

# h. Only this second server inherits the low limit; CLI and clients do not.
FD_DATA=$T/fd-data
FD_URL=http://127.0.0.1:$FD_PORT
FD_OP=$("$SBIN" token operator new fdadmin --role admin --data "$FD_DATA" 2> "$T/fd-operator.err" | grep -o 'op-[0-9a-f]*' | head -1)
FD_TOKEN=$("$SBIN" token agent new fdapp --data "$FD_DATA" 2> "$T/fd-agent.err" | grep -o 'tc-[0-9a-f]*' | head -1)
if [ -z "$FD_OP" ] || [ -z "$FD_TOKEN" ]; then result FAIL "h. CLI credentials missing"; finish; fi
(
    umask 077
    printf '%s' "$FD_TOKEN" > "$T/fd-agent.token"
    printf '%s' "$FD_OP" > "$T/fd-operator.token"
)
(
    # Fix both limits so serve cannot raise the soft limit for this exhaustion probe.
    ulimit -Sn 32 || exit 1
    ulimit -Hn 32 || exit 1
    exec "$SBIN" serve --data "$FD_DATA" --port "$FD_PORT" --bind 127.0.0.1 --threads 1
) > "$T/fd-serve.log" 2>&1 &
FD_PID=$!; ab_track_pid "$FD_PID"
if ! ab_wait_until 30 ready "$FD_PID" "$FD_URL"; then result FAIL "h. serve did not start within 30 s"; finish; fi
listen_backlog "$FD_PORT" 128
if ! login "$FD_URL" "$FD_OP" "$T/fd-cookies" "$T/fd-cookie"; then result FAIL "h. login failed"; finish; fi
req -b "$T/fd-cookies" -H 'Content-Type: application/json' \
    -d '{"app":"fdpair"}' "$FD_URL/api/admin/pair-code"
if [ "$CODE" != 200 ] || ! jq -e '.code | type == "string" and length > 0' "$T/body" >/dev/null; then
    result FAIL "h. could not mint pairing code before exhaustion"
    finish
fi
jq --arg version "$VER" --argjson protocol "{$AB_PROTO_JSON}" '{code, version:$version} + $protocol' "$T/body" > "$T/h-pair-request.json"
result PASS "h. pairing code minted for fdpair before exhaustion"
batch "$T/h-first.bin" fdtest 1 3 && batch "$T/h-next.bin" fdtest 4 6 && batch "$T/h-all.bin" fdtest 1 6 \
    || { result FAIL "h. could not build frames"; finish; }
records "$FD_URL" fdapp "$FD_TOKEN" "$T/h-first.bin"
check "h. initial records -> 200, ack fdtest/3" ack fdtest 3
ack fdtest 3 || finish
cp "$T/body" "$T/h-first-ack.json"
python3 -I - "$FD_DATA/config/operators.json" "$T" <<'PY'
import hashlib, json, pathlib, sys
source, scratch = map(pathlib.Path, sys.argv[1:])
data = source.read_bytes()
assert json.loads(data) and "fdtest" not in json.loads(data)
(scratch / "operators.before").write_bytes(data)
digest = hashlib.sha256(data).hexdigest()
(scratch / "operators.sha256").write_text(digest)
print(f"  h. operators before: SHA-256 {digest}")
PY
if [ "$?" -ne 0 ]; then result FAIL "h. registry snapshot failed"; finish; fi

# A separate, tracked holder process keeps trickling while curl makes the
# exhaustion probes. Ready/failed/stop files are polled with deadlines.
python3 -I - "$FD_PORT" "$FD_PID" "$T" <<'PY' > "$T/holders.out" 2>&1 &
import pathlib, select, socket, sys, time
port, pid, scratch = int(sys.argv[1]), int(sys.argv[2]), pathlib.Path(sys.argv[3])
token = (scratch / "fd-agent.token").read_text()
headers = ("POST /api/v/fdapp/records HTTP/1.1\r\nHost: 127.0.0.1\r\n"
           f"Authorization: Bearer {token}\r\nContent-Type: application/vnd.anchorbolt.frames\r\n"
           "Content-Length: 1000000\r\nConnection: close\r\n\r\n").encode()
holders, next_byte = [], {}
def count_limit():
    # The limit is on descriptor numbers: one inherited above it takes no slot.
    count = sum(int(f.name) < 32 for f in pathlib.Path(f"/proc/{pid}/fd").iterdir())
    lines = pathlib.Path(f"/proc/{pid}/limits").read_text().splitlines()
    limit = int(next(line for line in lines if line.startswith("Max open files")).split()[3])
    if limit != 32:
        raise RuntimeError("server did not inherit soft limit 32")
    return count, limit
def settled():
    # serve also opens files for a moment (its watchers every 2 s; glibc reads
    # the CPU count once while the worker pool grows): the smallest of a few
    # samples counts only the descriptors that stay.
    samples = []
    for _ in range(5):
        samples.append(count_limit())
        time.sleep(0.004)
    return min(samples)
def is_accepted(sock):
    # The server's end of this very connection has an inode only once accept()
    # returned it. (Any new descriptor would do for a count, also one of those above.)
    peer = sock.getsockname()[1]
    for line in pathlib.Path("/proc/net/tcp").read_text().splitlines()[1:]:
        row = line.split()
        if int(row[1].split(":")[1], 16) == port and int(row[2].split(":")[1], 16) == peer:
            return row[9] != "0"
    return False
def pump(deadline):
    now = time.monotonic()
    for sock in holders:
        if now >= next_byte[sock]:
            sock.sendall(b"x")
            next_byte[sock] = now + 1
    delay = max(0, min(deadline, now + 0.05, min(next_byte.values(), default=deadline)) - time.monotonic())
    if select.select(holders, [], [], delay)[0]:
        raise RuntimeError("a holder was answered or closed before release")
start = time.monotonic()
deadline, opened = start + 30, 0
print(f"  h. server descriptors before holders: {count_limit()[0]}/32", flush=True)
try:
    while True:
        if time.monotonic() >= deadline:
            raise RuntimeError("FD target not reached within 30 s")
        count, limit = settled()
        if count == limit - 1:
            break
        if count >= limit:
            if not holders:
                raise RuntimeError("server is full without holders")
            sock = holders.pop()
            del next_byte[sock]
            sock.close()
            while settled()[0] >= limit and time.monotonic() < deadline:
                pump(deadline)
            continue
        if opened >= 30:
            raise RuntimeError("30 holders did not reach limit - 1")
        sock = socket.create_connection(("127.0.0.1", port), timeout=min(2, deadline - time.monotonic()))
        holders.append(sock)
        opened += 1
        sock.sendall(headers)
        next_byte[sock] = time.monotonic() + 1
        # Do not mistake completion of the TCP handshake for accept().
        accepted = min(deadline, time.monotonic() + 2)
        while not is_accepted(sock) and time.monotonic() < accepted:
            pump(accepted)
        if not is_accepted(sock):
            raise RuntimeError("holder was not accepted within 2 s")
    print(f"  h. {len(holders)} holders, fd={count}/{limit}, reached in {time.monotonic() - start:.3f}s", flush=True)
    (scratch / "holders.ready").touch()
    deadline = time.monotonic() + 60
    while not (scratch / "holders.stop").exists():
        if time.monotonic() >= deadline:
            raise RuntimeError("holders not released within 60 s")
        pump(deadline)
except Exception as error:
    print(f"  h. holders: {type(error).__name__}: {error}", flush=True)
    (scratch / "holders.failed").touch()
    sys.exit(1)
finally:
    for sock in holders:
        sock.close()
PY
HOLD_PID=$!; ab_track_pid "$HOLD_PID"
holders_ready() { [ -f "$T/holders.ready" ] || [ -f "$T/holders.failed" ] || ! kill -0 "$HOLD_PID" 2>/dev/null; }
if ! ab_wait_until 32 holders_ready || [ ! -f "$T/holders.ready" ] || [ -f "$T/holders.failed" ]; then
    cat "$T/holders.out"
    result FAIL "h. could not establish FD exhaustion"
    finish
fi
cat "$T/holders.out"

exhaust_request() {  # operator|apps|mcp|records|pair; save raw response, print one redacted line
    python3 -I - "$FD_URL" "$T" "$1" "$FD_PID" <<'PY'
import json, pathlib, re, subprocess, sys, time
url, scratch, kind = sys.argv[1], pathlib.Path(sys.argv[2]), sys.argv[3]
output = scratch / ("h-" + kind)
deadline = time.monotonic() + 5
while True:
    count = sum(int(f.name) < 32 for f in pathlib.Path(f"/proc/{int(sys.argv[4])}/fd").iterdir())
    if count == 31 or time.monotonic() >= deadline: break
    time.sleep(0.05)
args = ["curl", "-s", "--max-time", "10", "-o", str(output) + ".body", "-w", "%{http_code}"]
if kind == "operator":
    args += ["-b", str(scratch / "fd-cookies"), "-H", "Content-Type: application/json",
             "-d", '{"name":"fdtest","role":"viewer"}', url + "/api/admin/operator/new"]
elif kind == "apps":
    args += ["-b", str(scratch / "fd-cookies"), url + "/api/apps"]
elif kind == "mcp":
    args += ["-H", "Authorization: Bearer " + (scratch / "fd-operator.token").read_text(),
             "-H", "Content-Type: application/json",
             "-d", '{"jsonrpc":"2.0","id":1,"method":"ping"}', url + "/mcp"]
elif kind == "records":
    args += ["-H", "Authorization: Bearer " + (scratch / "fd-agent.token").read_text(),
             "-H", "Content-Type: application/vnd.anchorbolt.frames",
             "--data-binary", "@" + str(scratch / "h-next.bin"), url + "/api/v/fdapp/records"]
else:
    args += ["-H", "Content-Type: application/json",
             "--data-binary", "@" + str(scratch / "h-pair-request.json"), url + "/api/v/pair"]
start, status, rc = time.monotonic(), "000", "client failed"
try:
    run = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=11)
    status, rc = run.stdout.decode().strip() or "000", run.returncode
except (OSError, subprocess.TimeoutExpired) as error:
    rc = type(error).__name__  # never print an exception containing secret argv
elapsed = time.monotonic() - start
pathlib.Path(str(output) + ".status").write_text(status)
body_file = pathlib.Path(str(output) + ".body")
body = body_file.read_text(errors="replace") if body_file.exists() else ""
# A successful operator creation returns its new secret. Even partial JSON
# must be safe to print; token prefixes are redacted before formatting.
body = re.sub(r"\b(?:op|tc|os|sh)-[0-9a-f]+", "[redacted]", body)
code = json.loads((scratch / "h-pair-request.json").read_text())["code"]
body = body.replace(code, "[redacted]")
print(f"  h. exhausted {kind}: status={status} curl={rc} fd={count}/32 elapsed={elapsed:.3f}s body={json.dumps(body)}", flush=True)
expected = re.fullmatch(r"5[0-9]{2}", status) if kind in ("operator", "apps", "mcp") else status != "401"
sys.exit(0 if rc == 0 and status != "000" and count == 31 and expected else 1)
PY
}
check "h. operator during exhaustion returns 5xx" exhaust_request operator
check "h. signed-in apps during exhaustion returns 5xx" exhaust_request apps
check "h. operator MCP during exhaustion returns 5xx" exhaust_request mcp
check "h. records during exhaustion is not 401" exhaust_request records
check "h. pairing during exhaustion is not 401" exhaust_request pair
check "h. at most two cannot-read operators.json log lines" python3 -I - "$T/fd-serve.log" <<'PY'
import pathlib, sys
lines = pathlib.Path(sys.argv[1]).read_text(errors="replace").splitlines()
count = sum("cannot read" in line and "operators.json" in line for line in lines)
print(f"  h. operators.json cannot-read lines: {count}")
sys.exit(0 if count <= 2 else 1)
PY
: > "$T/holders.stop"
ab_wait_or_fail "$HOLD_PID" 5
check "h. all holders stayed open until release and stopped" wait "$HOLD_PID"

fd_apps() {
    kill -0 "$FD_PID" 2>/dev/null &&
        [ "$(curl -s --max-time 1 -b "$T/fd-cookies" -o /dev/null -w '%{http_code}' "$FD_URL/api/apps")" = 200 ]
}
check "h. signed-in apps recovers within 20 s" ab_wait_until 20 fd_apps
registry_intact() {
    python3 -I - "$FD_DATA/config/operators.json" "$T" <<'PY'
import hashlib, json, pathlib, sys
path, scratch = map(pathlib.Path, sys.argv[1:])
before = (scratch / "operators.before").read_bytes()
assert hashlib.sha256(before).hexdigest() == (scratch / "operators.sha256").read_text()
data = path.read_bytes()
old, new = json.loads(before), json.loads(data)
assert isinstance(new, dict) and new, "registry empty or not an object"
if data == before:
    assert "fdtest" not in new
    outcome = "byte-identical, fdtest absent"
else:
    assert "fdtest" in new and new["fdtest"]["role"] == "viewer", "fdtest missing or wrong role"
    assert {k: v for k, v in new.items() if k != "fdtest"} == old, "other operators changed"
    outcome = "fdtest added, other operators unchanged"
assert not list(path.parent.glob("operators.json.tmp*")), "operator temp file left behind"
print(f"  h. registry {outcome}; SHA-256 {hashlib.sha256(data).hexdigest()}")
PY
}
check "h. operator registry is intact, with no leftover temp file" registry_intact

# Token.cpp stores agent tokens in config/apps.json in the current layout.
# Inspect it read-only before any recovery request could hide a failed write.
token_registry_intact() {
    python3 -I - "$FD_DATA/config/apps.json" <<'PY'
import json, pathlib, sys
path = pathlib.Path(sys.argv[1])
data = json.loads(path.read_bytes())
assert isinstance(data, dict) and data, "token registry empty or not an object"
assert isinstance(data.get("fdapp"), dict) and data["fdapp"].get("token"), "fdapp token missing"
assert not list(path.parent.glob("apps.json.tmp*")), "token temp file left behind"
print("  h. token registry is nonempty JSON, fdapp token present, no leftover temp file")
PY
}
check "h. token registry is intact, with no leftover temp file" token_registry_intact
if [ "$(cat "$T/h-pair.status")" = 200 ]; then
    FD_PAIR_TOKEN=$(jq -er 'select(.ok == true and .app == "fdpair") | .token | select(type == "string" and startswith("tc-"))' \
        "$T/h-pair.body" 2>/dev/null) || FD_PAIR_TOKEN=
    if [ -n "$FD_PAIR_TOKEN" ] && batch "$T/h-pair.bin" fdpair 1 1; then
        records "$FD_URL" fdpair "$FD_PAIR_TOKEN" "$T/h-pair.bin"
        check "h. redeemed fdpair token works after recovery, ack fdpair/1" ack fdpair 1
    else
        result FAIL "h. successful pairing did not return a usable fdpair token"
    fi
fi

# Check acknowledged rows BEFORE retrying as well: a resend must not hide
# data loss behind a successful final count. Then demand exactly 1..6 once.
stored_records() {  # acknowledged|all
    python3 -I - "$FD_DATA" "$T" "$1" <<'PY'
import collections, json, pathlib, sys
data, scratch, mode = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), sys.argv[3]
counts = collections.Counter()
for path in (data / "apps" / "fdapp").glob("heartbeat-*.jsonl"):
    for line in path.read_text().splitlines():
        row = json.loads(line)
        counts[row["seq"]] += 1
required = set(range(1, 7)) if mode == "all" else set()
if mode == "acknowledged":
    for path in (scratch / "h-first-ack.json", scratch / "h-records.body"):
        if not path.exists() or not path.read_bytes():
            continue
        try:
            reply = json.loads(path.read_bytes())
        except ValueError:
            continue  # a failed transport can leave an incomplete error reply
        position = reply.get("pos", reply)
        if not isinstance(position, dict) or position.get("spool") != "fdtest":
            continue
        seq = position.get("seq", 0)
        assert isinstance(seq, int) and 0 <= seq <= 6, "invalid ack position"
        required.update(range(1, seq + 1))
        for first, last in position.get("ahead", []):
            assert 1 <= first <= last <= 6, "invalid ack range"
            required.update(range(first, last + 1))
    assert {1, 2, 3} <= required, "initial ack missing"
assert all(counts[s] == 1 for s in required), "missing or duplicate acknowledged rows"
assert all(n == 1 for n in counts.values()), "duplicate rows"
if mode == "all":
    assert set(counts) == required, "unexpected record sequences"
print(f"  h. {mode}: required={sorted(required)}, stored={sorted(counts.items())}")
PY
}
check "h. every acknowledged seq is already stored exactly once" stored_records acknowledged
records "$FD_URL" fdapp "$FD_TOKEN" "$T/h-all.bin"
check "h. resend 1..6 -> 200, ack fdtest/6" ack fdtest 6
check "h. after resend all six seqs appear exactly once" stored_records all
check "h. serve is still running and answers signed-in apps" fd_apps
kill "$FD_PID" 2>/dev/null
ab_wait_or_fail "$FD_PID" 20; wait "$FD_PID" 2>/dev/null
FD_PID=
fi

# i. A third server models a small kernel send queue on Linux and macOS.
SLOW_URL=http://127.0.0.1:$SLOW_PORT
ANCHORBOLT_TEST_SNDBUF=4096 "$SBIN" serve --open --data "$T/slow-data" --port "$SLOW_PORT" \
    --bind 127.0.0.1 --threads 2 > "$T/slow-serve.log" 2>&1 &
SLOW_PID=$!; ab_track_pid "$SLOW_PID"
if ! ab_wait_until 30 ready "$SLOW_PID" "$SLOW_URL"; then
    result FAIL "i. serve did not start within 30 s"
    finish
fi
listen_backlog "$SLOW_PORT" 128
public_reply() {
    python3 -I - "$SLOW_PORT" "$T" "$1" <<'PYTHON'
import pathlib, re, socket, subprocess, sys, time
port, scratch = int(sys.argv[1]), pathlib.Path(sys.argv[2])
base = f"http://127.0.0.1:{port}"
page = subprocess.check_output(["curl", "-fsS", "--max-time", "5", base + "/"], timeout=6)
path = re.search(rb"/assets/dashboard\.[0-9a-f]+\.js", page).group().decode()
if sys.argv[3] == "normal":
    # A normal curl on this same small-buffer serve must get every byte.
    head, output = scratch / "i-head", scratch / "i-script"
    run = subprocess.run(["curl", "-fsS", "--max-time", "10", "-D", str(head), "-o", str(output), base + path], timeout=11)
    normal_length = int(re.search(rb"(?im)^Content-Length: (\d+)\r?$", head.read_bytes()).group(1))
    actual = output.stat().st_size
    print(f"  i. normal curl: body={actual}/{normal_length} bytes", flush=True)
    assert run.returncode == 0 and actual == normal_length, "normal download incomplete"
    slow_length = scratch / "i-slow-length"
    if slow_length.exists():
        assert actual == int(slow_length.read_text()), "slow and normal reply lengths differ"
    sys.exit(0)
reply, eof = bytearray(), False
with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
    sock.settimeout(2)
    sock.connect(("127.0.0.1", port))
    start = time.monotonic()
    sock.sendall((f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
                  "Connection: close\r\n\r\n").encode())
    next_read = start
    # Read slowly for 36 s (past the 30 s reply deadline plus one write
    # wait), then drain at full speed: a server that stopped the reply gives
    # EOF with a partial body at once; one still writing would now deliver
    # the whole script, which fails the check below.
    while time.monotonic() - start < 36:
        time.sleep(max(0, next_read - time.monotonic()))
        # recv may return less than requested; consume exactly one 512-byte
        # budget per second, including when TCP splits it into small pieces.
        budget = 512
        while budget:
            chunk = sock.recv(budget)
            if not chunk:
                eof = True
                break
            reply.extend(chunk)
            budget -= len(chunk)
        if eof:
            break
        next_read += 1
    while not eof and time.monotonic() - start < 60:
        try:
            chunk = sock.recv(65536)
        except socket.timeout:
            continue
        if not chunk:
            eof = True
        reply.extend(chunk)
    elapsed = time.monotonic() - start
headers, separator, body = reply.partition(b"\r\n\r\n")
assert separator and headers.startswith(b"HTTP/1.1 200 "), "missing 200 response"
full_length = int(re.search(rb"(?im)^Content-Length: (\d+)\r?$", headers).group(1))
(scratch / "i-slow-length").write_text(str(full_length))
print(f"  i. slow reader: EOF={eof}, elapsed={elapsed:.3f}s, body={len(body)}/{full_length} bytes, wire={len(reply)} bytes", flush=True)
assert eof and 30 <= elapsed <= 60 and len(body) < full_length, "slow reader did not end within 60 s with a partial reply"
PYTHON
}
if [ "$(ab_os)" = macos ]; then
    result SKIP "i. slow public reply ends by 60 s (partial): the whole script (~115 KB) fits the macOS receive buffer; serve has nothing left to stop"
else
    check "i. slow public reply ends by 60 s (partial)" public_reply slow
fi
check "i. normal curl receives the complete script" public_reply normal
# j. JSON from outside is limited in nesting depth; deeper input is treated as malformed.
DEPTH_HELPER=$(cd "$(dirname "$0")" && pwd)/json-depth-smoke.py
check "j. deeply nested JSON is answered as malformed" \
    python3 -I "$DEPTH_HELPER" "$PORT" "$SERVE_PID" "$T" "$VER" authenticated
kill -TERM "$SERVE_PID"
ab_wait_or_fail "$SERVE_PID" 20
check "j. server stopped" wait "$SERVE_PID"
"$SBIN" serve --data "$DATA" --port "$PORT" --bind 127.0.0.1 --threads 2 \
    > "$T/depth-restart.log" 2>&1 &
SERVE_PID=$!; ab_track_pid "$SERVE_PID"
if ab_wait_until 30 ready "$SERVE_PID" "$URL"; then
    listen_backlog "$PORT" 128
    check "j. session after restart" login "$URL" "$OP" "$T/cookies" "$T/cookie"
    check "j. app health unchanged after restart" \
        python3 -I "$DEPTH_HELPER" "$PORT" "$SERVE_PID" "$T" "$VER" restored
else
    result FAIL "j. serve did not restart within 30 s"
fi
OPEN_URL=http://127.0.0.1:$OPEN_PORT
"$SBIN" serve --open --data "$T/open-data" --port "$OPEN_PORT" --bind 127.0.0.1 --threads 2 \
    > "$T/open-serve.log" 2>&1 &
OPEN_PID=$!; ab_track_pid "$OPEN_PID"
if ab_wait_until 30 ready "$OPEN_PID" "$OPEN_URL"; then
    listen_backlog "$OPEN_PORT" 128
    check "j. open MCP deeply nested JSON is answered as malformed" \
        python3 -I "$DEPTH_HELPER" "$OPEN_PORT" "$OPEN_PID" "$T" "$VER" open
else
    result FAIL "j. open serve did not start within 30 s"
fi

finish
