#!/usr/bin/env python3
# A stand-in venue for scripts/dev/dashboard-smoke.sh (docs/PROTOCOL.md): one
# app that polls for commands (so it counts as reachable), sends heartbeats,
# thumbnails and a status image, and streams live frames all the time (the
# server keeps the newest; a dashboard that watches gets them). Its health
# has CPU % (cpuPercent, cpuThreadMaxPercent) unless --no-cpu is given, like
# an app built with a TrussC that reports no CPU time. It also has memory
# figures (the process's rssBytes, the machine's memAvailBytes) unless
# --no-memory is given. --monitor-only advertises
# refused commands while keeping images available. --remote-desktop reports
# four installed tools. --logs <file> sends log lines all the time, first (and
# again whenever <file> appears; it is removed) 1.2 MB of them. Runs until killed.
#
#   fake-venue.py <server url> <app id> <agent token> <AnchorBolt version> [--no-cpu] [--no-memory] [--monitor-only] [--remote-desktop] [--logs <file>]
import base64
import json
import math
import os
import sys
import time
import urllib.request

sys.dont_write_bytecode = True   # no __pycache__ in the repository
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from abwire import frame, proto_fields  # noqa: E402

URL, APP, TOKEN, VER = sys.argv[1:5]
CPU = "--no-cpu" not in sys.argv[5:]
MEMORY = "--no-memory" not in sys.argv[5:]
MONITOR_ONLY = "--monitor-only" in sys.argv[5:]
REMOTE_DESKTOP = "--remote-desktop" in sys.argv[5:]
FLOOD_FILE = sys.argv[sys.argv.index("--logs") + 1] if "--logs" in sys.argv[5:] else None
PROTO = proto_fields()
FRAMES = "application/vnd.anchorbolt.frames"
# A 64x36 JPEG, one colour.
JPEG = base64.b64decode(
    "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDABALDA4MChAODQ4SERATGCgaGBYWGDEjJR0oOjM9PDkzODdASFxOQERXRTc4UG1RV19iZ2hnPk1x"
    "eXBkeFxlZ2P/2wBDARESEhgVGC8aGi9jQjhCY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2P/wAAR"
    "CAAkAEADASIAAhEBAxEB/8QAHwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQAAAF9AQIDAAQRBRIhMUEG"
    "E1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWG"
    "h4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLDxMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEAAwEBAQEB"
    "AQEBAQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEEBSExBhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYk"
    "NOEl8RcYGRomJygpKjU2Nzg5OkNERUZHSElKU1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiImKkpOUlZaXmJmaoqOkpaanqKmqsrO0"
    "tba3uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9oADAMBAAIRAxEAPwCnRRRXsnkhRRRQAUUUUAFFFFABRRRQAUUU"
    "UAFFFFABRRRQAUUUUAFFFFABRRRQAUUUUAf/2Q==")
RUN = "smoke-%d" % os.getpid()
START = time.time()


def post(path, body, ctype):
    req = urllib.request.Request(URL + "/api/v/" + APP + path, data=body, method="POST",
                                 headers={"Authorization": "Bearer " + TOKEN, "Content-Type": ctype})
    try:
        with urllib.request.urlopen(req, timeout=5) as r:
            body = r.read()
            return json.loads(body) if path in ("/control", "/log") else None
    except Exception as e:  # the server may be stopping; keep going
        print("fake-venue: %s: %s" % (path, e), file=sys.stderr, flush=True)


def ms():
    return int(time.time() * 1000)


log_pos = None
log_no = 0


def send_log(count, size):
    """One batch of lines, continuing the last confirmed position."""
    global log_pos, log_no
    lines = [("line %d " % (log_no + i)).ljust(size, "x") for i in range(count)]
    end = (log_pos["end"] if log_pos else 0) + sum(len(t) + 1 for t in lines)
    reply = post("/log", json.dumps({**PROTO, "version": VER, "src": "app", "file": "venue.log",
                                     "end": end, "lines": lines, "prev": log_pos}).encode(), "application/json")
    if reply and reply.get("ok"):
        log_pos = {"file": "venue.log", "end": end}
        log_no += count


seq = 0
frame_no = 0
next_log = 0.0
flood = FLOOD_FILE is not None
next_records = 0.0
next_control = 0.0
acks = []
results = []
while True:
    now = time.time()
    if now >= next_control:
        reply = post("/control", json.dumps({**PROTO, "version": VER, "run": RUN,
                                            "uptime": int(now - START), "ack": acks,
                                            "results": results}).encode(), "application/json")
        if reply is not None:
            acks, results = [], []
            for cmd in reply.get("cmds", []):
                cid = cmd["id"]
                acks.append(cid)
                if cmd.get("action") == "call" and cmd.get("tool") == "odd_ok":
                    result = {"id": cid, "ok": "no", "result": {"x": 1}}
                elif cmd.get("action") == "call" and cmd.get("tool") == "int_ok":
                    result = {"id": cid, "ok": 1}
                else:
                    result = {"id": cid, "ok": True, "result": {"done": True}}
                results.append(result)
        next_control = now + 0.5
    if FLOOD_FILE and os.path.exists(FLOOD_FILE):
        os.remove(FLOOD_FILE)
        flood = True
    if flood:
        flood = False
        for _ in range(4):
            send_log(500, 600)
    if FLOOD_FILE and now >= next_log:
        send_log(2, 30)
        next_log = now + 1
    if now >= next_records:
        # A heartbeat, a thumbnail and a status image: two thumbnails a
        # second apart give the detail view its time slider.
        items = []
        health = {"app": {"fps": 60, "frameCount": seq}, "venue": {}}
        heartbeat = {"responding": True, "screenshots": True}
        if MONITOR_ONLY:
            # Keep control true to check that call:false hides input even if a
            # venue still advertises the presence of its mouse/keyboard tools.
            health["venue"]["caps"] = {"control": True, "call": False, "restart": False,
                                       "update": False, "reboot": False,
                                       "screenshots": True, "mcp": "Control"}
            heartbeat["refuses"] = ["restart", "update", "call", "reboot"]
        if MEMORY:
            health["app"]["rssBytes"] = int((180 + 8 * math.sin(now / 7)) * 1048576)
            health["venue"]["machine"] = {"memAvailBytes": int((6000 + 200 * math.sin(now / 11)) * 1048576)}
        if CPU:   # a multi-threaded app: more than one core in all
            health["venue"]["cpuPercent"] = round(135 + 10 * math.sin(now / 5), 1)
            health["venue"]["cpuThreadMaxPercent"] = round(80 + 10 * math.sin(now / 3), 1)
        for kind, extra, body in (("heartbeat", heartbeat, json.dumps(health).encode()),
                                  ("thumb", {}, JPEG),
                                  ("image", {"name": "cam"}, JPEG)):
            seq += 1
            items.append((dict({"seq": seq, "at": ms(), "kind": kind}, **extra), body))
        if REMOTE_DESKTOP:
            seq += 1
            report = [{"tool": "rustdesk", "id": "123456789"},
                      {"tool": "anydesk", "id": "987654321", "alias": "studio-pc@ad"},
                      {"tool": "teamviewer", "id": "1122334455"},
                      {"tool": "chrome-remote-desktop"}]
            items.append(({"seq": seq, "at": ms(), "kind": "remote-desktop"}, json.dumps(report).encode()))
        header = {**PROTO, "version": VER, "spool": RUN, "from": seq - len(items) + 1, "sentAt": ms()}
        post("/records", frame([(header, b"")] + items), FRAMES)
        next_records = now + 1.5
    frame_no += 1
    post("/live", frame([({**PROTO, "version": VER, "run": RUN, "uptime": int(now - START), "ack": []}, b""),
                         ({"frame": frame_no, "at": ms(), "step": 0,
                           "window": {"width": 64, "height": 36, "dpiScale": 1}}, JPEG)]), FRAMES)
    time.sleep(0.15)
