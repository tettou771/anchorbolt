#!/usr/bin/env python3
"""JSON from outside is limited in nesting depth; deeper input is treated as malformed."""
import http.client
import json
import os
import pathlib
import struct
import sys
import time
from concurrent.futures import ThreadPoolExecutor

sys.dont_write_bytecode = True
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from abwire import proto_fields

sys.setrecursionlimit(10000)
port, pid = map(int, sys.argv[1:3])
scratch, version, mode = pathlib.Path(sys.argv[3]), sys.argv[4], sys.argv[5]
checks = 0


def request(path, body=None, headers=None, content_type="application/json"):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        hdr = dict(headers or {})
        if body is not None:
            hdr["Content-Type"] = content_type
        try:
            conn.request("GET" if body is None else "POST", path, body, hdr)
        except (BrokenPipeError, ConnectionResetError):
            pass
        reply = conn.getresponse()
        return reply.status, reply.getheader("Content-Type", "").split(";")[0], reply.read()
    finally:
        conn.close()


def alive():
    os.kill(pid, 0)
    assert request("/")[0] == 200, "GET /"
    os.kill(pid, 0)


def decoded(reply):
    status, content_type, body = reply
    if content_type == "application/json":
        body = json.loads(body)
        if isinstance(body, dict) and "spool" in body:
            body["spool"] = "spool"
    return status, content_type, body


def nested(shape, budget):
    opening, closing = (b"[", b"]") if shape == "array" else (b'{"x":', b"}")
    depth = min(100000, (budget - 1) // (len(opening) + len(closing)))
    assert depth > 544
    return opening * depth + b"0" + closing * depth


def value_at_depth(shape, depth):
    value = 0
    for _ in range(depth):
        value = [value] if shape == "array" else {"x": value}
    return value


def depth(value):
    if isinstance(value, dict):
        return 1 + max(map(depth, value.values()), default=0)
    if isinstance(value, list):
        return 1 + max(map(depth, value), default=0)
    return 0


def apps_health(expected):
    reply = request("/api/apps", headers=cookie)
    assert reply[0] == 200, "GET /api/apps"
    app = next(app for app in json.loads(reply[2]) if app["id"] == "smk")
    assert app["health"] == expected, "stored app health unchanged"


def malformed(path, headers, prefix=b'', suffix=b'', cap=16 * 1024 * 1024,
              wrap=lambda x: x, content_type="application/json", expected=400, optional=False):
    global checks
    baseline = request(path, wrap(b"{"), headers, content_type)
    alive()
    if optional and baseline[0] == 404:
        print(f"  j. SKIP {path}: route absent", flush=True)
        return
    assert baseline[0] == expected, f"{path}: baseline status {baseline[0]}, expected {expected}"
    for shape in ("array", "object"):
        body = prefix + nested(shape, cap - len(prefix) - len(suffix)) + suffix
        reply = request(path, wrap(body), headers, content_type)
        assert decoded(reply) == decoded(baseline), f"{path} {shape}: differs from malformed baseline ({reply[0]} vs {baseline[0]})"
        alive()
        checks += 1
        print(f"  j. {path} {shape}: {reply[0]}, matches malformed baseline", flush=True)


def mcp(headers):
    for prefix, suffix in (
        (b'{"jsonrpc":"2.0","method":"ping","id":', b'}'),
        (b'{"jsonrpc":"2.0","method":"ping","id":1,"params":', b'}'),
        (b'{"jsonrpc":"2.0","method":"tools/call","id":1,"params":{"name":"fleet_list_apps","arguments":', b'}}'),
    ):
        malformed("/mcp", headers, prefix, suffix, cap=1024 * 1024)
    global checks
    for value in ({}, [], True, False, "id", 42, 1.5, None):
        reply = request("/mcp", json.dumps({"jsonrpc": "2.0", "method": "ping", "id": value}).encode(), headers)
        if isinstance(value, (dict, list, bool)):
            assert reply[0] == 400 and reply[2] == b"invalid JSON-RPC", "invalid JSON-RPC id"
        else:
            result = json.loads(reply[2])
            assert reply[0] == 200 and "id" in result and result["id"] == value, "JSON-RPC id echo"
        alive()
        checks += 1
    reply = request("/mcp", b'{"method":"notifications/initialized","id":{}}', headers)
    assert reply[0] == 202, "notification"
    alive()
    checks += 1
    print("  j. /mcp id types and notification: matched", flush=True)


operator = {} if mode == "open" else {"Authorization": "Bearer " + (scratch / "operator.token").read_text()}
if mode == "open":
    mcp(operator)
    print(f"  j. open mode: all {checks} checks passed")
    sys.exit(0)

agent = {"Authorization": "Bearer " + (scratch / "agent.token").read_text()}
cookie = {"Cookie": (scratch / "cookie").read_text()}
if mode == "restored":
    apps_health(json.loads((scratch / "depth-health.json").read_text()))
    alive()
    print("  j. stored app health unchanged after restart", flush=True)
    sys.exit(0)
mcp(operator)
proto = json.dumps(dict(proto_fields(), version=version))[1:-1].encode()
for path, headers in (("/api/v/pair", {}), ("/api/v/whoami", {}), ("/api/v/whoami", agent)):
    for prefix in (b'{"proto":', b'{' + proto + b',"unknown":'):
        malformed(path, headers, prefix, b'}', cap=16384)
for path in ("/api/v/smk/control", "/api/v/smk/log"):
    malformed(path, agent, b'{"proto":', b'}')
malformed("/api/v/smk/control", agent,
          b'{' + proto + b',"run":"depth","results":[{"id":"deep","result":', b'}]}')
malformed("/api/v/smk/control", {}, b'{"proto":', b'}', expected=401)


def frame(header, body=b''):
    return struct.pack('!I', len(header)) + header + struct.pack('!I', len(body)) + body


malformed("/api/v/smk/records", agent, b'{"proto":', b'}', cap=65536,
          wrap=frame, content_type="application/vnd.anchorbolt.frames")
serial = 0


def heartbeat(body, neighbour=None):
    global serial
    serial += 1
    now = time.time_ns() // 1000000
    header = {**proto_fields(), "version": version, "spool": f"depth-{serial}", "from": 1, "sentAt": now}
    bodies = [body] if neighbour is None else [json.dumps(neighbour).encode(), body]
    return frame(json.dumps(header).encode()) + b''.join(
        frame(json.dumps({"seq": seq, "at": now, "kind": "heartbeat"}).encode(), data)
        for seq, data in enumerate(bodies, 1))


malformed("/api/v/smk/records", agent, b'{"app":', b'}', wrap=heartbeat,
          content_type="application/vnd.anchorbolt.frames", expected=200)
for path, prefix, suffix, cap in (
    ("/api/login", b'{"token":', b'}', 16384),
    ("/api/command/smk", b'{"args":', b'}', 1024 * 1024),
    ("/api/input/smk", b'{"args":', b'}', 256 * 1024),
    ("/api/live/smk/view", b'{"mode":', b'}', 16384),
    ("/api/app/description", b'{"description":', b'}', 65536),
    ("/api/app/scheduled-hours", b'{"hours":', b'}', 65536),
    ("/api/admin/group", b'{"group":', b'}', 65536),
    ("/api/admin/sinks", b'{"sinks":', b'}', 16 * 1024 * 1024),
    ("/api/approvals/decide", b'{"id":', b'}', 65536),
):
    malformed(path, cookie, prefix, suffix, cap=cap, optional=path == "/api/approvals/decide")
malformed("/oauth/register", {}, b'{"client_name":', b'}', cap=16384)
malformed("/oauth/token", {}, b'unknown=', cap=16384, content_type="application/x-www-form-urlencoded")

def poll(run, **fields):
    body = {**proto_fields(), "version": version, "run": run, **fields}
    reply = request("/api/v/smk/control", json.dumps(body).encode(), agent)
    assert reply[0] == 200, "control poll"
    return json.loads(reply[2])


def stored_heartbeat(body, accepted):
    global checks
    neighbour = {"app": {"mark": f"depth-neighbour-{serial + 1}"}}
    reply = request("/api/v/smk/records", heartbeat(body, neighbour), agent,
                    "application/vnd.anchorbolt.frames")
    assert reply[0] == 200, "heartbeat batch"
    ack = json.loads(reply[2])
    assert ack["ok"] and ack["spool"] == f"depth-{serial}" and ack["seq"] == 2 and ack["ahead"] == [], "heartbeat ack"
    assert ack.get("refused", []) == ([] if accepted else [2]), "heartbeat acceptance"
    history = request("/api/history/smk", headers=cookie)
    assert history[0] == 200, "heartbeat history"
    rows = json.loads(history[2])
    assert any(row["seq"] == 1 and row["health"] == neighbour for row in rows), "neighbour stored"
    if accepted:
        health = json.loads(body)
        assert any(row["seq"] == 2 and row["health"] == health for row in rows), "heartbeat stored unchanged"
        apps_health(health)
        (scratch / "depth-health.json").write_text(json.dumps(health))
    else:
        apps_health(neighbour)
    alive()
    checks += 1
    return decoded(reply)


for shape in ("array", "object"):
    run = f"depth-{shape}-{time.time_ns()}"
    assert poll(run)["cmds"] == [], "new control run"
    args = {"nested": value_at_depth(shape, 62)}
    body = {"action": "call", "tool": "example", "args": args}
    assert depth(body) == 64, "command body depth"
    with ThreadPoolExecutor(max_workers=1) as worker:
        pending = worker.submit(request, "/api/command/smk", json.dumps(body).encode(), cookie)
        end = time.monotonic() + 5
        commands = []
        while time.monotonic() < end:
            commands = poll(run)["cmds"]
            if commands or pending.done():
                break
            time.sleep(0.02)
        assert len(commands) == 1, "pending command delivered"
        command = commands[0]
        assert command["action"] == "call" and command["tool"] == "example" and command["args"] == args, "command arguments unchanged"
        value = value_at_depth(shape, 512)
        assert depth(value) == 512, "command result depth"
        assert poll(run, ack=[command["id"]], results=[{"id": command["id"], "ok": True, "result": value}])["cmds"] == [], "command answered"
        reply = pending.result(timeout=5)
        assert reply[0] == 200 and json.loads(reply[2]) == {"ok": True, "result": value}, "command reply unchanged"
    assert poll(run)["cmds"] == [], "next control poll"
    body["args"] = {"nested": value_at_depth(shape, 63)}
    assert depth(body) == 65, "command body depth"
    assert request("/api/command/smk", json.dumps(body).encode(), cookie)[0] == 400, "command depth limit"
    alive()
    checks += 1
    print(f"  j. {shape}: command arguments and 512-level result delivered unchanged; body limit 64", flush=True)

    baseline = stored_heartbeat(b"{", False)
    health = {"app": {"custom": value_at_depth(shape, 527)}}
    assert depth(health) == 529, "heartbeat body depth"
    assert stored_heartbeat(json.dumps(health).encode(), False) == baseline, "heartbeat matches malformed baseline"
    health["app"]["custom"] = value_at_depth(shape, 526)
    assert depth(health) == 528, "heartbeat body depth"
    stored_heartbeat(json.dumps(health).encode(), True)
    print(f"  j. {shape}: heartbeat body limit 528; app health unchanged and neighbouring records stored", flush=True)
print(f"  j. all {checks} checks passed", flush=True)
