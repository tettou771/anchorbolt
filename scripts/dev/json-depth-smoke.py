#!/usr/bin/env python3
"""JSON from outside is limited in nesting depth; deeper input is treated as malformed."""
import http.client
import json
import os
import pathlib
import struct
import sys
import time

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
mcp(operator)
if mode == "open":
    print(f"  j. open mode: all {checks} checks passed")
    sys.exit(0)

agent = {"Authorization": "Bearer " + (scratch / "agent.token").read_text()}
cookie = {"Cookie": (scratch / "cookie").read_text()}
proto = b'"proto":0,"version":' + json.dumps(version).encode()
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


def heartbeat(body):
    global serial
    serial += 1
    now = time.time_ns() // 1000000
    header = {"proto": 0, "version": version, "spool": f"depth-{serial}", "from": 1, "sentAt": now}
    record = {"seq": 1, "at": now, "kind": "heartbeat"}
    return frame(json.dumps(header).encode()) + frame(json.dumps(record).encode(), body)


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
for shape in ("array", "object"):
    value = b'[' * 500 + b'0' + b']' * 500 if shape == "array" else b'{"x":' * 500 + b'0' + b'}' * 500
    body = b'{' + proto + b',"run":"depth","results":[{"id":"legitimate","ok":true,"result":' + value + b'}]}'
    reply = request("/api/v/smk/control", body, agent)
    assert reply[0] == 200, "accepted app content"
    alive()
    checks += 1
print(f"  j. all {checks} checks passed", flush=True)
