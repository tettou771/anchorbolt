"""Stdlib-only assertions for ../real-app-smoke.sh; always run with python3 -I.

HTTP addresses are server routes from Serve.cpp, not app-side test endpoints.
The only app stimuli outside fleet MCP are the fixtures' atomic control files.
No listener or fake app lives here. Replies/artifacts are retained with KEEP=1.

Route provenance (server/src/Serve.cpp, at authoring): /api/login:3889,
/mcp:3958 (app_list_tools:3543, app_call:3549), /api/approvals:4250,
/api/approvals/decide:4269, /api/command/<app>:4556, /:4587,
/api/image/<app>/<name>:4769, /api/logdownload/<app>:4938,
/api/alert/<app>:5042, /api/history/<app>:5089, /api/apps:5134,
/api/thumb/<app>:5238. MCP envelope: command-http-smoke.sh:531.
"""

import base64
import collections
import concurrent.futures
import datetime
import io
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
import zipfile
import zlib


WATCHDOG = 6
# venue/src/Start.cpp StartOptions::pollSec(): clamp(timeout / 3, 1, 5).
HEALTH_INTERVAL = max(1, min(5, WATCHDOG // 3))
# Restart deadlines from the venue's constants (venue/src/StartSupervise.cpp,
# AppMcp.h and StartProcess.cpp): the
# health call's read timeout (pollLink.cli(2)) and connect timeout
# (AppLink::open, 2 s), terminateApp's grace before a forced kill (SIGTERM or
# WM_CLOSE, 5 s) and the pause before a respawn ("restarting app in 2s").
HEALTH_READ_TIMEOUT = 2
HEALTH_CONNECT_TIMEOUT = 2
TERM_GRACE = 5
RESTART_PAUSE = 2
# Hang: silence is noticed by the first failed poll at or after WATCHDOG,
# at most one interval plus a read timeout late; a hung main thread ignores
# the polite close, so the full grace passes. 5 s margin for slow PCs.
HANG_RESTART_BOUND = WATCHDOG + HEALTH_INTERVAL + HEALTH_READ_TIMEOUT + TERM_GRACE + RESTART_PAUSE + 5
# Crash / exit: the supervise loop checks the child (waitpid WNOHANG /
# WaitForSingleObject(0)) only between polls, so an exit waits out the
# interval and a health poll that fails to connect, then the pause. 6 s
# margin: the OS crash reporter can hold a crashed process (macOS).
EXIT_RESTART_BOUND = HEALTH_INTERVAL + HEALTH_CONNECT_TIMEOUT + RESTART_PAUSE + 6


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def read_text(path):
    try:
        return Path(path).read_text(encoding="utf-8", errors="replace")
    except FileNotFoundError:
        return ""


def app_pid(log):
    matches = re.findall(r"app launched \(pid (\d+)\)", read_text(log))
    return int(matches[-1]) if matches else None


def alive(pid):
    if not pid:
        return False
    if os.name == "nt":
        # os.kill(pid, 0) on Windows is NOT the POSIX existence probe.
        import ctypes
        from ctypes import wintypes
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        kernel.OpenProcess.restype = wintypes.HANDLE
        kernel.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
        kernel.CloseHandle.argtypes = [wintypes.HANDLE]
        handle = kernel.OpenProcess(0x1000, False, pid)
        if not handle:
            return False
        code = wintypes.DWORD()
        try:
            return bool(kernel.GetExitCodeProcess(handle, ctypes.byref(code))) and code.value == 259
        finally:
            kernel.CloseHandle(handle)
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False


def wait_for(description, action, seconds=20, interval=0.25):
    deadline = time.monotonic() + seconds
    last = None
    while time.monotonic() < deadline:
        try:
            value = action()
            if value:
                return value
        except (urllib.error.URLError, TimeoutError, OSError, ValueError) as error:
            last = error
        time.sleep(min(interval, max(0, deadline - time.monotonic())))
    raise AssertionError(f"timeout waiting for {description}" + (f": {last}" if last else ""))


def ctl(directory, name, content=""):
    target = Path(directory) / name
    temporary = target.with_name("." + name + ".tmp")
    temporary.write_text(str(content), encoding="utf-8")
    os.replace(temporary, target)


def image_size(data, kind):
    """Read real JPEG SOF / PNG IHDR dimensions, without Pillow or shell tools."""
    if kind == "png":
        require(data[:8] == b"\x89PNG\r\n\x1a\n" and data[12:16] == b"IHDR", "not a PNG")
        width, height = struct.unpack(">II", data[16:24])
    else:
        require(data[:2] == b"\xff\xd8", "JPEG magic FF D8 missing")
        pos = 2
        width = height = 0
        while pos < len(data):
            require(data[pos] == 255, "invalid JPEG marker")
            while pos < len(data) and data[pos] == 255:
                pos += 1
            marker = data[pos]
            pos += 1
            if marker in (0xD9, 0xDA):
                break
            if marker == 0x01 or 0xD0 <= marker <= 0xD7:
                continue
            length = struct.unpack(">H", data[pos:pos + 2])[0]
            require(length >= 2 and pos + length <= len(data), "truncated JPEG segment")
            if marker in (0xC0, 0xC1, 0xC2, 0xC3, 0xC5, 0xC6, 0xC7,
                          0xC9, 0xCA, 0xCB, 0xCD, 0xCE, 0xCF):
                height, width = struct.unpack(">HH", data[pos + 3:pos + 7])
                break
            pos += length
    require(width > 0 and height > 0, "image has no positive dimensions")
    return width, height


def png_mean(data):
    """Decode non-interlaced 8-bit RGB/RGBA PNGs; return size and mean RGB."""
    require(data[:8] == b"\x89PNG\r\n\x1a\n", "not a PNG")
    pos, header, compressed, ended = 8, None, bytearray(), False
    while pos < len(data):
        require(pos + 12 <= len(data), "truncated PNG chunk")
        length = struct.unpack_from(">I", data, pos)[0]
        kind = data[pos + 4:pos + 8]
        end = pos + 8 + length
        require(end + 4 <= len(data), "truncated PNG chunk data")
        payload = data[pos + 8:end]
        require(zlib.crc32(kind + payload) == struct.unpack_from(">I", data, end)[0],
                f"PNG {kind!r} CRC mismatch")
        require(header is not None or kind == b"IHDR", "PNG IHDR must be first")
        if kind == b"IHDR":
            require(header is None and length == 13, "invalid PNG IHDR")
            header = struct.unpack(">IIBBBBB", payload)
            width, height, depth, colour, compression, filtering, interlace = header
            require(width > 0 and height > 0, "PNG has no positive dimensions")
            require(depth == 8 and colour in (2, 6) and compression == filtering == interlace == 0,
                    "unsupported PNG format: need 8-bit RGB/RGBA, non-interlaced "
                    f"(depth={depth}, colour={colour}, compression={compression}, "
                    f"filter={filtering}, interlace={interlace})")
        elif kind == b"IDAT":
            compressed.extend(payload)
        elif kind == b"IEND":
            require(length == 0, "invalid PNG IEND")
            ended = True
            pos = end + 4
            break
        else:
            require(kind == b"PLTE" or kind[0] & 0x20, f"unsupported PNG chunk {kind!r}")
        pos = end + 4
    require(header is not None and ended and pos == len(data) and compressed,
            "incomplete PNG or trailing data")
    try:
        decoder = zlib.decompressobj()
        raw = decoder.decompress(compressed) + decoder.flush()
        require(decoder.eof and not decoder.unused_data, "incomplete PNG zlib stream or trailing data")
    except zlib.error as error:
        raise AssertionError(f"invalid PNG zlib stream: {error}") from None
    channels = 3 if colour == 2 else 4
    stride = width * channels
    require(len(raw) == height * (stride + 1), "PNG decompressed size mismatch")
    previous = bytearray(stride)
    totals = [0, 0, 0]
    for y in range(height):
        offset = y * (stride + 1)
        filter_type = raw[offset]
        require(filter_type <= 4, f"unsupported PNG row filter {filter_type}")
        row = bytearray(raw[offset + 1:offset + 1 + stride])
        for x in range(stride):
            left = row[x - channels] if x >= channels else 0
            up = previous[x]
            upper_left = previous[x - channels] if x >= channels else 0
            if filter_type == 0:
                predictor = 0
            elif filter_type == 1:
                predictor = left
            elif filter_type == 2:
                predictor = up
            elif filter_type == 3:
                predictor = (left + up) // 2
            else:
                p = left + up - upper_left
                distances = (abs(p - left), abs(p - up), abs(p - upper_left))
                predictor = (left, up, upper_left)[distances.index(min(distances))]
            row[x] = (row[x] + predictor) & 255
        for channel in range(3):
            totals[channel] += sum(row[channel::channels])
        previous = row
    return width, height, tuple(total / (width * height) for total in totals)


def pixel_size(expected, window):
    scale = window.get("dpiScale")
    require(type(scale) in (int, float) and math.isfinite(scale) and scale > 0,
            f"window has no positive finite dpiScale: {window}")
    # Match positive pixel-size rounding in the framework (half up).
    return tuple(math.floor(dimension * scale + 0.5) for dimension in expected)


def app_part(row):
    # The app's own health reply: health.app (absent while it does not answer).
    return (row.get("health") or {}).get("app") or {}


def venue_part(row):
    # What the venue supervisor adds: health.venue.
    return (row.get("health") or {}).get("venue") or {}


def healthy_reply(row, pid):
    app, venue = app_part(row), venue_part(row)
    # /api/apps exposes the last heartbeat in health. Successful framework
    # replies have app.status=ok; misses drop app and put pid,
    # responding=false and silentSec under venue.
    return (bool(pid) and app.get("status") == "ok"
            and venue.get("responding", True) is True
            and row.get("responding", True) is True
            and app.get("pid") == pid and app.get("fps", 0) > 0)


def live_row(row, pid):
    return (healthy_reply(row, pid) and row.get("live") is True
            and row.get("offline") is False and row.get("ageSec", 99) <= WATCHDOG + HEALTH_INTERVAL + HEALTH_READ_TIMEOUT)


def silent_below_watchdog(row, pid):
    # A tool that blocks the app's main thread also blocks its health reply:
    # the venue reports the same PID as not responding, short of a restart.
    venue = venue_part(row)
    return (bool(pid) and not app_part(row) and venue.get("pid") == pid
            and venue.get("responding") is False
            and type(venue.get("silentSec")) in (int, float) and venue["silentSec"] < WATCHDOG
            and row.get("live") is True and row.get("offline") is False
            and row.get("ageSec", 99) <= WATCHDOG + HEALTH_INTERVAL + HEALTH_READ_TIMEOUT)


def is_error(reply):
    require(isinstance(reply, dict), "MCP reply is not an object; raw reply: " + reply_text(reply))
    result = reply.get("result")
    return "error" in reply or (isinstance(result, dict) and result.get("isError") is True)


def reply_text(reply):
    text = reply if isinstance(reply, str) else json.dumps(reply, ensure_ascii=False)
    return text[:600] + ("..." if len(text) > 600 else "")


def reply_content(reply):
    require(isinstance(reply, dict) and isinstance(reply.get("result"), dict),
            "MCP reply has no result object; raw reply: " + reply_text(reply))
    content = reply["result"].get("content")
    require(isinstance(content, list) and all(isinstance(block, dict) for block in content),
            "MCP reply has no valid content list; raw reply: " + reply_text(reply))
    return content


def require_no_approval_ticket(reply):
    for block in reply.get("result", {}).get("content", []):
        if block.get("type") != "text":
            continue
        try:
            value = json.loads(block.get("text", ""))
        except (TypeError, ValueError):
            continue
        require(not (isinstance(value, dict) and value.get("status") == "pending"),
                "precondition: MCP returned an approval ticket; the ~20 s approval window expired")


def text_result(reply):
    require(not is_error(reply), "unexpected fleet MCP error; raw reply: " + reply_text(reply))
    for block in reply_content(reply):
        if block.get("type") == "text":
            try:
                data = json.loads(block.get("text"))
                require(isinstance(data, dict), "tool JSON text is not an object")
                return data
            except (AssertionError, TypeError, ValueError) as error:
                raise AssertionError(f"invalid MCP JSON text: {error}; raw reply: {reply_text(reply)}") from None
    raise AssertionError("MCP reply has no JSON text block; raw reply: " + reply_text(reply))


class Smoke:
    def __init__(self, url, directory, system):
        self.url = url
        self.tmp = Path(directory)
        self.system = system
        self.cookie = read_text(self.tmp / "session.cookie").strip()
        self.caller = os.environ["CALLER_TOKEN"]
        self.control = self.tmp / "ctl-a"
        # Preserve response text before decoding, including replies consumed by
        # polling/approval threads. Any unexpected lookup/shape error below is
        # reported at the check boundary with these raw response excerpts.
        self.replies = collections.deque(maxlen=6)
        self.last_mcp_reply = None

    def request(self, path, body=None, mcp=False, raw=False, timeout=5):
        headers = {"Content-Type": "application/json"}
        if mcp:
            headers["Authorization"] = "Bearer " + self.caller
        elif self.cookie:
            headers["Cookie"] = self.cookie
        data = None if body is None else json.dumps(body, ensure_ascii=False).encode("utf-8")
        req = urllib.request.Request(self.url + path, data=data, headers=headers)
        # Local traffic must not escape through the caller's HTTP proxy.
        try:
            with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(req, timeout=timeout) as response:
                data = response.read()
        except urllib.error.HTTPError as error:
            text = error.read().decode("utf-8", errors="replace")
            self.replies.append((path, reply_text(text)))
            if mcp:
                self.last_mcp_reply = reply_text(text)
            raise
        if raw:
            return data
        text = data.decode("utf-8", errors="replace")
        self.replies.append((path, reply_text(text)))
        if mcp:
            self.last_mcp_reply = reply_text(text)
        return json.loads(text)

    def field(self, app, expression, timeout=5):
        """The house-style field <app> <jq> helper, over /api/apps."""
        rows = self.request("/api/apps", timeout=timeout)
        data = next((row for row in rows if row["id"] == app), {})
        return json.loads(subprocess.check_output(
            ["jq", "-c", expression], input=json.dumps(data).encode("utf-8")))

    def app(self, app="probe", timeout=5):
        return self.field(app, ".", timeout=timeout)

    def venue_log(self, app="probe"):
        return self.tmp / ("start-a.log" if app == "probe" else "start-b.log")

    def pid(self, app="probe"):
        return app_pid(self.venue_log(app))

    def live(self, app="probe", pid=None):
        row = self.app(app)
        expected = pid if pid is not None else self.pid(app)
        return row if live_row(row, expected) else None

    def wait_live(self, app="probe", pid=None, seconds=25):
        return wait_for(f"{app} live with its real app PID {pid or ''}",
                        lambda: self.live(app, pid), seconds)

    def wait_new_pid(self, old, deadline, app="probe"):
        def new():
            pid = self.pid(app)
            return pid if pid and pid != old and alive(pid) else None
        return wait_for(f"{app} PID different from {old}", new,
                        max(0, deadline - time.monotonic()), 0.1)

    def mcp(self, method, params):
        return self.request("/mcp", {"jsonrpc": "2.0", "id": 1, "method": method, "params": params},
                            mcp=True, timeout=25)

    def call(self, app, tool, args=None):
        params = {"name": "app_call", "arguments": {"app": app, "tool": tool, "args": args or {}}}
        if tool.startswith("tc_get_"):
            reply = self.mcp("tools/call", params)
        else:
            # A background request holds /mcp open while the independent
            # dashboard session finds and approves this particular tool call.
            previous = {row["id"] for row in self.request("/api/approvals")}
            with concurrent.futures.ThreadPoolExecutor(max_workers=1) as executor:
                pending = executor.submit(self.mcp, "tools/call", params)

                def find_approval():
                    rows = self.request("/api/approvals")
                    for row in rows:
                        if (row["id"] not in previous and row.get("status") == "pending"
                                and row.get("app") == app and row.get("tool") == tool):
                            return row
                    if pending.done():
                        require_no_approval_ticket(pending.result())
                        raise AssertionError(f"{tool} returned without a pending approval; raw reply: "
                                             + reply_text(pending.result()))
                    return None

                approval = wait_for(f"pending approval for {app}/{tool}", find_approval, 20, 0.1)
                decision = self.request("/api/approvals/decide",
                                        {"id": approval["id"], "approve": True}, timeout=20)
                require(decision.get("ok") is True, "approval failed; raw reply: " + reply_text(decision))
                require(decision.get("approval", {}).get("decidedBy") != approval.get("requestedBy"),
                        "approval must use a different identity")
                reply = pending.result(timeout=25)
                require_no_approval_ticket(reply)
        path = self.tmp / f"reply-{app}-{tool}-{time.monotonic_ns()}.json"
        path.write_text(json.dumps(reply, ensure_ascii=False, indent=2), encoding="utf-8")
        return reply

    def values(self, row):
        return {v["name"]: v for v in venue_part(row).get("custom", {}).get("values", [])}

    def history(self, app="probe"):
        # Fetch current and previous local day so a midnight run has its
        # baseline. API dates use the server's local clock (same host).
        today = datetime.date.today()
        rows = []
        for day in (today - datetime.timedelta(days=1), today):
            rows.extend(self.request(f"/api/history/{app}?date={day.isoformat()}"))
        return sorted(rows, key=lambda row: row["at"])

    def download_logs(self, app="probe"):
        data = self.request(f"/api/logdownload/{app}?range=all", raw=True, timeout=8)
        (self.tmp / f"{app}-logs.zip").write_bytes(data)
        with zipfile.ZipFile(io.BytesIO(data)) as archive:
            return archive.read("logs.txt")

    def alerts(self, app="probe", after=0):
        return self.request(f"/api/alert/{app}?after={after}")

    def event(self, after, predicate, seconds=20):
        def find():
            return next((row for row in self.alerts(after=after)["alerts"] if predicate(row)), None)
        row = wait_for("server event", find, seconds)
        print("  server event:", json.dumps(row, ensure_ascii=False))
        return row

    def thumbnail(self, app="probe"):
        row = wait_for(f"{app} fresh thumbnail", lambda: self.fresh_thumb(app))
        data = self.request(f"/api/thumb/{app}", raw=True)
        self.validate_thumbnail(app, row, data)
        return row, data

    def validate_thumbnail(self, app, row, data):
        width, height = image_size(data, "jpg")
        app_health = app_part(row)
        w, h = app_health.get("width", 0), app_health.get("height", 0)
        require(w > 0 and h > 0, "no window dimensions for thumbnail aspect check")
        require(width <= 512 and height <= 512, f"thumbnail exceeds 512: {width}x{height}")
        require(abs(height - width * h / w) <= 2 and abs(width - height * w / h) <= 2,
                f"thumbnail {width}x{height} does not match window aspect {w}x{h} within 2 px")
        (self.tmp / f"{app}-thumb-{row['thumbSeq']}.jpg").write_bytes(data)
        print(f"  {app} thumbnail {width}x{height}, age {row['thumbAgeSec']:.2f}s")

    def continuing_thumbnails(self, app):
        row, first = self.thumbnail(app)
        # Read the sequence again AFTER fetching the first bytes: a race between
        # the metadata and image endpoints must not count as a later delivery.
        sequence = max(row["thumbSeq"], self.app(app).get("thumbSeq", 0))
        def changed():
            current = self.fresh_thumb(app)
            if not current or current["thumbSeq"] <= sequence:
                return None
            data = self.request(f"/api/thumb/{app}", raw=True)
            return (current, data) if data != first else None
        later, data = wait_for(f"{app} distinct JPEG received after the first thumbnail", changed)
        self.validate_thumbnail(app, later, data)
        print(f"  {app} distinct thumbnails at sequences {row['thumbSeq']} -> {later['thumbSeq']}")

    def fresh_thumb(self, app):
        row = self.app(app)
        return row if row.get("thumbSeq", 0) > 0 and row.get("thumbAgeSec", 99) <= 6 else None

    def windows(self, report=False, app="multi"):
        reply = self.call(app, "tc_list_windows")
        data = text_result(reply)
        windows = data.get("windows")
        require(isinstance(windows, list) and all(isinstance(w, dict) for w in windows),
                "tc_list_windows has no valid windows list; raw reply: " + reply_text(reply))
        if report:
            print("  tc_list_windows (including occluded):", json.dumps(windows, ensure_ascii=False))
        return windows

    def require_unoccluded(self, windows):
        messages = [f"window {w.get('id', '?')} reported occluded by the OS; "
                    "screenshots of hidden windows are refused by TrussC"
                    for w in windows if w.get("occluded") is True]
        require(not messages, "; ".join(messages))

    def require_two_windows(self):
        windows = self.windows(report=True)
        self.require_unoccluded(windows)
        require(len(windows) == 2, f"expected 2 windows: {windows}")
        require({w.get("title") for w in windows} == {"multiwinapp main", "multiwinapp second"},
                f"wrong window titles: {windows}")
        require(all(isinstance(w.get("id"), int) and w["id"] > 0 for w in windows)
                and len({w["id"] for w in windows}) == 2, "window IDs not distinct positive integers")
        return windows

    def setup(self):
        body = json.dumps({"token": os.environ["DECIDER_TOKEN"]}).encode()
        req = urllib.request.Request(self.url + "/api/login", data=body,
                                     headers={"Content-Type": "application/json"})
        with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(req, timeout=5) as response:
            cookies = response.headers.get_all("Set-Cookie") or []
        self.cookie = next((c.split(";", 1)[0] for c in cookies if "=os-" in c), "")
        require(self.cookie, "login did not mint an os- dashboard session")
        (self.tmp / "session.cookie").write_text(self.cookie, encoding="utf-8")
        errors = []
        for app, required in (("probe", {"probe_echo", "probe_fail", "probe_throw", "probe_slow"}),
                              ("multi", {"tc_list_windows", "multi_close_second", "multi_open_second"})):
            try:
                self.wait_live(app, seconds=60)
                tools = text_result(self.mcp("tools/call", {"name": "app_list_tools", "arguments": {"app": app}}))
                names = {tool["name"] for tool in tools["tools"]}
                require(required <= names, f"{app} missing tools: {required - names}")
                print(f"  {app}: launched PID {self.pid(app)}, {len(names)} real app tools")
            except Exception as error:
                errors.append(f"{app}: {error}")
        require(not errors, "; ".join(errors))

    def health_row(self):
        def complete():
            row = self.live()
            if row and "cpuPercent" in venue_part(row):
                return row
            return None
        return wait_for("health including second-poll CPU reading", complete)

    def check_1a(self):
        row = self.health_row()
        print("  health:", json.dumps(row["health"], ensure_ascii=False, sort_keys=True))
        health = app_part(row)
        require(health.get("pid") == self.pid(), "health PID differs from venue launch")
        require(health.get("fps", 0) > 5, "fps <=5")

    def check_1b(self):
        # tc_get_health reports the size in App coordinates: framebuffer pixels
        # divided by dpiScale (tcStandardTools.cpp framebufferResizeArgs with
        # appSizeDpi), so 640x360 points on a 2x display too. In pixel-perfect
        # mode appSizeDpi() is 1 and the same fields are framebuffer pixels.
        health = app_part(self.health_row())
        windows = self.windows(report=True, app="probe")
        require(len(windows) == 1, f"expected one probe window: {windows}")
        actual = health.get("width", 0), health.get("height", 0)
        print(f"  health size {actual[0]}x{actual[1]} points, window dpiScale {windows[0].get('dpiScale')}")
        require(actual == (640, 360), f"health size {actual} != 640x360 points")

    def check_1c(self):
        health = app_part(self.health_row())
        require(health.get("rssBytes", 0) > 1024 * 1024, "RSS <=1 MiB")
        require(health.get("toolLevel") == "Control", f"toolLevel is {health.get('toolLevel')!r}, not Control")

    def check_1d(self):
        row = self.health_row()
        # cpuSeconds is the app's reply; cpuPercent the venue's reading.
        for metric, part in (("cpuSeconds", app_part(row)), ("cpuPercent", venue_part(row))):
            value = part.get(metric)
            require(type(value) in (int, float) and math.isfinite(value) and value >= 0,
                    f"{metric} missing or not finite/nonnegative on {self.system}")

    def check_2(self):
        row = wait_for("all custom status values", lambda: self.custom_ready())
        values = self.values(row)
        print("  custom:", json.dumps(values, ensure_ascii=False))
        require(values["scene"]["mode"] == "status" and values["scene"]["value"] in ("idle", "attract", "play"),
                "scene value/mode wrong")
        for name in ("frames", "visitors", "leakKiB"):
            require(values[name]["mode"] == "graph" and isinstance(values[name]["value"], (int, float))
                    and values[name]["value"] >= 0, f"{name} value/mode wrong")
        old = values["frames"]["value"]
        pid = self.pid()
        wait_for("frames advancing in a later heartbeat", lambda:
                 self.values(self.app()).get("frames", {}).get("value", 0) > old)
        require(self.pid() == pid, "app restarted during status check")

    def custom_ready(self):
        row = self.live()
        return row if row and {"scene", "frames", "visitors", "leakKiB"} <= self.values(row).keys() else None

    def check_3(self):
        wait_for("gradient image entry", lambda: self.app().get("images", {}).get("gradient"))
        data = self.request("/api/image/probe/gradient", raw=True)
        (self.tmp / "gradient.jpg").write_bytes(data)
        width, height = image_size(data, "jpg")
        print(f"  gradient: JPEG {width}x{height}")
        require((width, height) == (160, 90), f"gradient must be exactly 160x90, got {width}x{height}")

    def check_4(self):
        self.continuing_thumbnails("probe")

    def check_5(self):
        for via in ("file", "tool"):
            text = f"real-app-{via}-{time.monotonic_ns()} 日本"
            cursor = self.alerts()["next"]
            if via == "file":
                ctl(self.control, "alert", text)
            else:
                require(text_result(self.call("probe", "probe_alert", {"text": text})).get("status") == "ok",
                        "probe_alert did not succeed")
            self.event(cursor, lambda row: row["event"] == "alert" and row["text"] == text)
            def warning():
                logs = self.download_logs()
                return any(b"[WARNING]" in line and text.encode("utf-8") in line for line in logs.splitlines())
            wait_for(f"{via} alert WARNING in server log download", warning)

    def check_6(self):
        reply = text_result(self.call("probe", "probe_echo", {"text": "héllo 日本", "repeat": 3}))
        print("  echo:", json.dumps(reply, ensure_ascii=False))
        require(reply.get("echo") == "héllo 日本 héllo 日本 héllo 日本" and reply.get("repeat") == 3,
                "echo does not preserve the exact Unicode arguments")

    def check_tool_error(self, tool, expected_text=None):
        self.wait_live()
        pid = self.pid()
        reply = self.call("probe", tool)
        raw = reply_text(reply)
        print(f"  {tool} raw fleet reply: {raw}")
        content = reply_content(reply)
        require(reply["result"].get("isError") is True,
                f"{tool}: fleet result must contain isError: true; raw reply: {raw}")
        if expected_text is not None:
            require(any(block.get("type") == "text" and isinstance(block.get("text"), str)
                        and expected_text in block["text"] for block in content),
                    f"{tool}: fleet error text lost {expected_text!r}; raw reply: {raw}")
        self.wait_live(pid=pid)
        require(self.pid() == pid, f"{tool} restarted the app instead of returning an error; raw reply: {raw}")

    def check_7a(self):
        self.check_tool_error("probe_fail", "probe_fail: deliberate failure")

    def check_7b(self):
        self.check_tool_error("probe_throw", "probe_throw: deliberate exception")

    def check_8(self):
        pid = self.pid()
        cursor = self.alerts()["next"]
        before = read_text(self.venue_log())
        start = time.monotonic()
        with Monitor(self) as monitor:
            reply = self.call("probe", "probe_slow", {"ms": 3000})
        elapsed = time.monotonic() - start
        print(f"  slow tool including approval/relay: {elapsed:.3f}s")
        require(text_result(reply).get("sleptMs") == 3000 and 3 <= elapsed <= 20,
                "slow result/timing wrong")
        # The sleep runs on the app's main thread, so a health poll during it
        # may miss; that is fine while the silence stays below the watchdog.
        monitor.same_live_pid(pid, allow_silent=True)
        self.wait_live(pid=pid, seconds=20)
        require(self.pid() == pid and "app unresponsive" not in read_text(self.venue_log())[len(before):],
                "slow tool caused restart")
        require(not [row for row in self.alerts(after=cursor)["alerts"] if row.get("event") == "restart"],
                "slow tool recorded a restart event")

    def check_9(self):
        old = self.pid()
        deadline = time.monotonic() + 25
        reply = self.request("/api/command/probe", {"action": "restart"}, timeout=15)
        require(reply.get("ok") is True, "restart command failed; raw reply: " + reply_text(reply))
        new = self.wait_new_pid(old, deadline)
        self.wait_live(pid=new)
        print(f"  remote restart: {old} -> {new}")

    def check_10(self):
        self.wait_live()
        pid = self.pid()
        baseline = wait_for("baseline heartbeat history", lambda: self.history())[-1]
        log_before = read_text(self.venue_log())
        deadline = time.monotonic() + 60
        logs = b""
        delivered = False
        found = []
        with Monitor(self) as monitor:
            ctl(self.control, "burst", 20000)
            while time.monotonic() < deadline:
                try:
                    logs = self.download_logs()
                except (urllib.error.URLError, TimeoutError, OSError):
                    time.sleep(min(1, max(0, deadline - time.monotonic())))
                    continue
                found = re.findall(rb"\bburst (\d+)/20000(?: |\r?$)", logs, re.MULTILINE)
                if len(found) >= 20000 and b"burst done 20000 lines" in logs:
                    delivered = True
                    break
                time.sleep(1)
            require(delivered, "burst did not reach server within 60 seconds")
            counts = collections.Counter(int(value) for value in found)
            require(counts == collections.Counter(range(1, 20001)),
                    f"burst: {len(found)} lines, {len(counts)} unique indices; expected each 1..20000 once")
            long_line = b"burst 100/20000 " + b"x" * 4000
            unicode_line = "burst 7/20000 日本語のログ行 🚀".encode("utf-8")
            require(any(line.endswith(long_line) for line in logs.splitlines()), "4000-byte long payload truncated")
            require(any(line.endswith(unicode_line) for line in logs.splitlines()), "Unicode log line changed bytes")
            # Bracket the burst with later heartbeats, even when the worker
            # writes the entire burst between two health polls (~1 second).
            completed_frame = app_part(self.app()).get("frameCount", -1)
            wait_for("fresh healthy heartbeat after burst delivery",
                     lambda: app_part(self.app()).get("frameCount", -1) > completed_frame, 15)
        monitor.same_live_pid(pid)
        rows = [row for row in self.history() if row["at"] >= baseline["at"]]
        (self.tmp / "burst-history.json").write_text(json.dumps(rows, indent=2), encoding="utf-8")
        healthy = [row for row in rows if healthy_reply(row, pid)]
        stamps = sorted(set(datetime.datetime.fromisoformat(row["at"]).timestamp() for row in healthy))
        require(len(stamps) >= 3, "not enough successful health history to bracket the burst")
        gaps = [b - a for a, b in zip(stamps, stamps[1:])]
        require(max(gaps) <= 2 * HEALTH_INTERVAL, f"healthy heartbeat gap {max(gaps)}s > {2 * HEALTH_INTERVAL}s")
        require(len(healthy) == len(rows), "a heartbeat reports unhealthy/wrong PID/zero FPS during burst")
        require(self.pid() == pid and "app unresponsive" not in read_text(self.venue_log())[len(log_before):],
                "hang/restart during burst")
        print(f"  20000 unique lines; long payload 4000 bytes; exact UTF-8; worst health gap {max(gaps):.1f}s"
              f" (health interval {HEALTH_INTERVAL}s)")

    def check_11(self):
        row = self.wait_live()
        pid = self.pid()
        health = app_part(row)
        metric = "privateBytes"
        require(metric in health, f"privateBytes missing on {self.system}")
        before = health[metric]
        leak_before = self.values(row)["leakKiB"]["value"]
        try:
            ctl(self.control, "leak", 8192)
            time.sleep(12)
        finally:
            ctl(self.control, "leak", 0)
        def increased():
            current = self.live(pid=pid)
            if current:
                require(metric in app_part(current), f"privateBytes disappeared on {self.system}")
                delta = app_part(current)[metric] - before
                leak = self.values(current).get("leakKiB", {}).get("value", 0) - leak_before
                if delta >= 40 * 1024 * 1024 and leak >= 40 * 1024:
                    return delta, leak
            return None
        delta, leak = wait_for(">=40 MiB in memory and leakKiB heartbeats", increased, 30)
        require(self.pid() == pid, "leak caused a restart")
        print(f"  {metric} +{delta / 1048576:.1f} MiB; leakKiB +{leak}")

    def restart_fault(self, action, bound, value=""):
        self.wait_live()
        old = self.pid()
        cursor = self.alerts()["next"]
        before = read_text(self.venue_log())
        start = time.monotonic()
        ctl(self.control, action, value)
        new = self.wait_new_pid(old, start + bound)
        elapsed = time.monotonic() - start
        require(elapsed <= bound, f"{action} restart late: {elapsed:.2f}s (bound {bound}s)")
        self.wait_live(pid=new)
        print(f"  {action}: PID {old} -> {new} in {elapsed:.2f}s")
        return cursor, read_text(self.venue_log())[len(before):]

    def check_12(self):
        cursor, log = self.restart_fault("hang", HANG_RESTART_BOUND)
        require("app unresponsive" in log, "venue did not report unresponsive")
        self.event(cursor, lambda row: "unresponsive" in row["text"])

    def check_13(self):
        cursor, _ = self.restart_fault("crash", EXIT_RESTART_BOUND)
        def abnormal(row):
            text = row["text"]
            code = re.search(r"app exited \(code (\d+)\)", text)
            return "app killed by signal" in text or bool(code and int(code[1]) != 0)
        self.event(cursor, abnormal)

    def check_14(self):
        self.wait_live()
        old = self.pid()
        cursor = self.alerts()["next"]
        reply = text_result(self.call("probe", "probe_exit", {"code": 7}))
        require(reply.get("status") == "ok" and reply.get("scheduled") == "exit",
                "approved probe_exit did not schedule exit")
        new = self.wait_new_pid(old, time.monotonic() + EXIT_RESTART_BOUND)
        self.wait_live(pid=new)
        self.event(cursor, lambda row: row.get("event") == "restart"
                   and "app exited (code 7)" in row["text"])
        print(f"  approved MCP exit 7: PID {old} -> {new}; server preserved exit code")

    def check_15(self):
        self.wait_live()
        old = self.pid()
        cursor = self.alerts()["next"]
        before = read_text(self.venue_log())
        app_before = self.local_app_logs("probe")
        start = time.monotonic()
        ctl(self.control, "mcp-off")
        wait_for("app confirms MCP stopped", lambda:
                 "mcp server stopped; still drawing" in self.local_app_logs("probe")[len(app_before):], 15, 0.1)
        hold = time.monotonic() + 3
        missed = False
        while time.monotonic() < hold:
            require(self.pid() == old and alive(old), "process did not survive MCP stop for 3 seconds")
            venue = venue_part(self.app())
            missed |= venue.get("pid") == old and venue.get("responding") is False
            time.sleep(0.25)
        def ticks_after_stop():
            tail = self.local_app_logs("probe")[len(app_before):]
            after_stop = tail.split("mcp server stopped; still drawing", 1)[1]
            return len(re.findall(r"\btick \d+", after_stop)) >= 2
        wait_for("at least two ticks after MCP stop", ticks_after_stop, 10)
        while time.monotonic() < start + HANG_RESTART_BOUND and self.pid() == old:
            venue = venue_part(self.app())
            missed |= venue.get("pid") == old and venue.get("responding") is False
            time.sleep(0.2)
        new = self.wait_new_pid(old, start + HANG_RESTART_BOUND)
        elapsed = time.monotonic() - start
        require(missed, "server never observed old PID's stopped health")
        require(elapsed <= HANG_RESTART_BOUND, f"MCP-off restart exceeded {HANG_RESTART_BOUND} seconds")
        require("app unresponsive" in read_text(self.venue_log())[len(before):], "MCP-off restart was not watchdog")
        self.wait_live(pid=new)
        self.event(cursor, lambda row: row.get("event") == "restart" and "unresponsive" in row["text"])
        print(f"  same PID ticked for >=3s without MCP; watchdog {old} -> {new} in {elapsed:.2f}s")

    def check_16(self):
        self.require_two_windows()
        self.wait_live("multi")
        lines = [line for line in read_text(self.venue_log("multi")).splitlines() if "multi-window app" in line]
        print("  window selection:", "\n".join(lines) if lines else "no selection warning logged")
        require(self.values(self.app("multi")).get("windows", {}).get("value") == 2,
                "health custom status does not confirm two open windows")

    def check_17(self):
        self.continuing_thumbnails("multi")

    def check_18(self):
        images = []
        for window in self.require_two_windows():
            reply = self.call("multi", "tc_get_screenshot", {"window": window["id"], "format": "png"})
            require(not is_error(reply), "screenshot error; raw reply: " + reply_text(reply))
            block = next((block for block in reply_content(reply) if block.get("type") == "image"), None)
            require(block is not None, "screenshot reply has no image; raw reply: " + reply_text(reply))
            require(block.get("mimeType") == "image/png", "screenshot MIME type is not PNG; raw reply: "
                    + reply_text(reply))
            try:
                data = base64.b64decode(block.get("data"), validate=True)
                width, height, mean = png_mean(data)
            except (AssertionError, TypeError, ValueError, struct.error) as error:
                raise AssertionError(f"invalid screenshot image: {error}; raw reply: {reply_text(reply)}") from None
            main = window["title"] == "multiwinapp main"
            expected = pixel_size((480, 320) if main else (360, 240), window)
            require((width, height) == expected,
                    f"{window['title']} size {width}x{height} != expected pixels {expected}")
            red, green, blue = mean
            require(blue > red if main else red > blue,
                    f"{window['title']} mean RGB {mean} is not {'blue-ish (B > R)' if main else 'orange (R > B)'}")
            print(f"  window {window['id']} {window['title']}: PNG {width}x{height}, mean RGB {mean}")
            (self.tmp / f"window-{window['id']}.png").write_bytes(data)
            images.append(data)
        require(images[0] != images[1], "the two explicit window screenshots are identical")

    def check_19(self):
        self.require_two_windows()
        pid = self.pid("multi")
        for tool, count in (("multi_close_second", 1), ("multi_open_second", 2)):
            baseline = self.wait_live("multi", pid)
            old_frame = self.values(baseline)["frames"]["value"]
            old_thumb = baseline["thumbSeq"]
            with Monitor(self, "multi") as monitor:
                require(text_result(self.call("multi", tool)).get("status") == "ok", f"{tool} failed")
                # Check the actual list, not just the tool's optimistic reply.
                def window_count():
                    windows = self.windows()
                    return windows if len(windows) == count else None

                windows = wait_for(f"actual window count {count} after {tool}", window_count)
                print("  tc_list_windows (including occluded):", json.dumps(windows, ensure_ascii=False))
                self.require_unoccluded(windows)

                def advanced():
                    row = self.live("multi", pid)
                    values = self.values(row) if row else {}
                    return (row and values.get("windows", {}).get("value") == count
                            and values.get("frames", {}).get("value", 0) > old_frame
                            and row.get("thumbSeq", 0) > old_thumb and row.get("thumbAgeSec", 99) <= 6
                            and row)

                baseline = wait_for(f"health and thumbnails advancing with {count} window(s)", advanced)
                # Rebase AFTER the transition: one advance followed by a stall
                # must not satisfy both observations of this phase.
                old_frame = self.values(baseline)["frames"]["value"]
                old_thumb = baseline["thumbSeq"]
                wait_for(f"health/thumbnails advancing again after {tool}", advanced, 15)
            monitor.same_live_pid(pid, allow_silent=True)
            require(self.pid("multi") == pid, "window change caused restart")
            self.thumbnail("multi")
        self.require_two_windows()
        print("  no-window fallback is not observable via fleet API; current venue may retain the valid main ID")

    def local_app_logs(self, app, required=True):
        directory = Path(os.environ["AB_PROBE_LOG_FOLDER" if app == "probe" else "AB_MULTI_LOG_FOLDER"])
        if required:
            require(list(directory.glob("app-*.log")), "app log file missing: " + str(directory))
        return "".join(read_text(path) for path in sorted(directory.glob("app-*.log")))

    def diagnostics(self):
        for app in ("probe", "multi"):
            print(f"  --- {app} app log tail ---")
            print("\n".join(self.local_app_logs(app, required=False).splitlines()[-18:]))
            print(f"  --- {app} venue log tail ---")
            print("\n".join(read_text(self.venue_log(app)).splitlines()[-25:]))
    def startup_hint(self):
        print("  Hint: on a host without OpenGL drivers, a TrussC app cannot create a window.")

    def report_failure(self, number, error):
        print(f"  FAIL {number}: {type(error).__name__}: {error}", flush=True)
        # Print raw responses even for unexpected KeyError/TypeError/decoding
        # failures, instead of losing context or leaking a Python traceback.
        for path, text in list(self.replies):
            print(f"  {path} raw reply: {text}")
        if self.last_mcp_reply is not None:
            print("  last raw fleet reply:", self.last_mcp_reply)
        try:
            if number in ("16", "18", "19"):
                # Visibility can change after the pre-check window listing.
                self.require_unoccluded(self.windows(report=True))
        except Exception as detail:
            print(f"  FAIL {number} window diagnostics: {detail}")
        try:
            self.diagnostics()
            if number == "setup":
                self.startup_hint()
        except Exception as detail:
            print(f"  diagnostics unavailable: {type(detail).__name__}: {detail}")


class Monitor:
    """Poll server state once a second while the main thread waits for a call/logs."""
    def __init__(self, smoke, app="probe"):
        self.smoke, self.app = smoke, app
        self.samples, self.errors = [], []
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self.run)

    def run(self):
        consecutive_errors = 0
        while not self.stop.is_set():
            try:
                self.samples.append({"at": time.time(), "pid": self.smoke.pid(self.app),
                                     "app": self.smoke.app(self.app, timeout=10)})
                consecutive_errors = 0
            except Exception as error:
                consecutive_errors += 1
                if consecutive_errors >= 2:
                    self.errors.append(str(error))
            self.stop.wait(1)

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *args):
        self.stop.set()
        self.thread.join()
        path = self.smoke.tmp / f"polls-{self.app}-{time.monotonic_ns()}.json"
        path.write_text(json.dumps({"samples": self.samples, "errors": self.errors}, indent=2), encoding="utf-8")

    def same_live_pid(self, pid, allow_silent=False):
        require(not self.errors and self.samples, f"state polling failed: {self.errors}")
        silent = [s["at"] for s in self.samples if allow_silent and s["pid"] == pid
                  and silent_below_watchdog(s["app"], pid)]
        if silent:
            print(f"  not responding below the watchdog at: {silent}")
        gaps = [s["at"] for s in self.samples if s["pid"] != pid
                or not (live_row(s["app"], pid) or s["at"] in silent)]
        require(not gaps, f"liveness gaps (unhealthy reply, FPS <=0, stale/offline, or PID changed): {gaps}")


def tc_root(project, system, explicit):
    if explicit:
        return explicit
    build = {"Linux": "linux", "Darwin": "macos", "Windows": "windows"}[system]
    cache = read_text(Path(project) / f"build-{build}" / "CMakeCache.txt")
    match = re.search(r"^TRUSSC_DIR:[^=]+=(.+)$", cache, re.MULTILINE)
    if match:
        return str(Path(match[1].strip()).parent)
    presets = read_text(Path(project) / "CMakePresets.json")
    if presets:
        return json.loads(presets).get("vendor", {}).get("trussc", {}).get("localPath", "")
    return ""


def main():
    mode = sys.argv[1]
    if mode == "pid":
        pid = app_pid(sys.argv[2])
        if pid:
            print(pid)
    elif mode == "tc-root":
        print(tc_root(*sys.argv[2:5]))
    elif mode == "selection":
        selection = sys.argv[2]
        require(not selection or all(re.fullmatch(r"[1-9]|1[0-9]", n) for n in selection.split(",")),
                "ONLY must be a comma-separated list of check numbers 1..19")
    elif mode == "run":
        number, url, directory, system = sys.argv[2:6]
        smoke = Smoke(url, directory, system)
        try:
            getattr(smoke, "setup" if number == "setup" else "check_" + number)()
        except Exception as error:
            smoke.report_failure(number, error)
            return 1
    else:
        raise ValueError(f"unknown helper mode {mode}")
    return 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    try:
        sys.exit(main())
    except Exception as error:
        print(f"FAIL: {type(error).__name__}: {error}", file=sys.stderr)
        sys.exit(2)
