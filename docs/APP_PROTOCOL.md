# App protocol — supervising any app

[日本語](APP_PROTOCOL.ja.md) ・ [← README](../README.md) ・ [Architecture](ARCHITECTURE.md)

TrussC ships the MCP endpoint AnchorBolt expects for health, thumbnails,
status and remote control. The app decides which tools it grants. But nothing
in that contract actually requires TrussC. This page is the contract itself:
what a Unity, Electron, Processing, openFrameworks or plain-anything app must
implement to be supervised like a native.

> **About the `tc_` prefix:** the protocol originated in
> [TrussC](https://github.com/TrussC-org/TrussC), and the tool names keep its
> prefix the way LSP methods keep `textDocument/`. Implementing it requires
> no TrussC code whatsoever.

- [Levels of integration](#levels-of-integration)
- [What the supervisor hands your app](#what-the-supervisor-hands-your-app)
- [The transport](#the-transport)
- [Tool contracts](#tool-contracts)
- [Timing](#timing)
- [Testing your implementation](#testing-your-implementation)

---

## Levels of integration

Each level is independent bang for buck — stop wherever the effort stops
being worth it. Level 0 costs nothing and is already useful.

| level | you implement | you get |
|---|---|---|
| **0 — launchable** | nothing | crash detection + auto-restart, supervisor events on the dashboard, remote restart/update |
| **1 — logs** | append your log lines to the file named by `TRUSSC_LOG_FILE` | log collection, shipping to the server, `search_logs` / dashboard log view |
| **2 — health** | an HTTP JSON-RPC endpoint with `tc_get_health` | hang detection (not just crash), fps/CPU/memory graphs, green/red on the wall |
| **3 — screenshots** | `tc_get_screenshot` | live thumbnails on the wall, the live view |
| **4 — extras** | any of `tc_get_status`, `tc_get_alerts`, input tools | custom graphs & status values, phone-reaching alerts, remote control from the browser |

Level 0 deserves emphasis: `anchorbolt start -p anything`
already restarts a crashed binary and records the events. Everything below is
about the levels above it.

---

## What the supervisor hands your app

`anchorbolt start` launches your app as a child process with three
environment variables set:

| variable | meaning |
|---|---|
| `TRUSSC_MCP=1` | request to open MCP for older apps; in TrussC ≥ 0.8, may open only a loopback health-only endpoint (`tc_get_health` only) without an app grant or dev build |
| `TRUSSC_MCP_PORT` | the local TCP port to serve it on (default 47777, scanned upward so several supervisors coexist) |
| `TRUSSC_LOG_FILE` | the file to **append** your log lines to |

For TrussC ≥ 0.8, environment variables configure or close MCP, or open a
loopback health-only endpoint (`tc_get_health` only; see the final addendum to
[TrussC-org/TrussC#242](https://github.com/TrussC-org/TrussC/issues/242)).
All other MCP access requires an app grant or a dev build. Levels 0–2 need
no code change: with `TRUSSC_MCP_PORT` set, a TrussC ≥ 0.8 app answers health
there. For screenshots and up (level 3+), add this line in `setup()`:

```cpp
mcp::setToolLevel(mcp::ToolLevel::ReadOnly);
```

Remote input requires Control. `TRUSSC_MCP=1` remains set for older apps that
rely on it to open their endpoint.

Two things people trip over:

- **stdout is not captured.** The supervisor collects logs from
  `TRUSSC_LOG_FILE` only. If your app logs to stdout, tee those lines into the
  file yourself (open in append mode — the same file is reused across
  restarts within a day).
- **Shut down on the platform's polite signal.** When the supervisor restarts
  or stops your app it sends SIGTERM (POSIX) / WM_CLOSE (Windows) and waits
  **5 seconds** before force-killing. Exit cleanly within that window.

---

## The transport

The endpoint is a plain HTTP server on `localhost:$TRUSSC_MCP_PORT` answering
JSON-RPC 2.0 on `POST /mcp`. It is a genuine
[MCP](https://modelcontextprotocol.io) server — any MCP client can talk to
your app directly, which is also how you debug it — but the supervisor only
ever uses a fixed subset, and the contract is pinned to that subset so MCP
spec evolution can't break you:

| method | required | used for |
|---|---|---|
| `tools/list` | yes | discovering which optional conventions you speak |
| `tools/call` | yes | everything else |
| `initialize`, `ping` | recommended | not used by the supervisor, but MCP clients (Claude, inspectors) need them |

One request per POST, `Content-Type: application/json`, response is the
JSON-RPC reply. No sessions, no streaming, no notifications.

### Result format

A `tools/call` reply carries MCP **content blocks** in
`result.content`:

- A **data tool** (health, status, alerts) returns one `text` block whose
  `text` is a JSON **object**, serialized:

```json
{"jsonrpc": "2.0", "id": 1,
 "result": {"content": [
   {"type": "text", "text": "{\"status\":\"ok\",\"fps\":60.0,\"pid\":4242}"}
 ]}}
```

- An **image tool** (screenshot, status image) returns one `image` block —
  base64 data plus `mimeType` — optionally followed by a `text` block of JSON
  metadata (the supervisor merges the two):

```json
{"jsonrpc": "2.0", "id": 1,
 "result": {"content": [
   {"type": "image", "data": "<base64 jpeg>", "mimeType": "image/jpeg"},
   {"type": "text", "text": "{\"width\":512,\"height\":288}"}
 ]}}
```

A transport failure, a non-200, or a reply that doesn't parse all count the
same way: as a **miss** on the watchdog clock.

**Multi-window apps.** TrussC answers a window-scoped tool called without a
`window` argument, while more than one window is open, with an MCP error
(`isError: true`). The supervisor retries only when the error is about the
window argument (it lists window IDs or mentions a window), or when its
remembered window is no longer listed. It asks `tc_list_windows` for the IDs
when the app has it, and falls back to the IDs listed in the error otherwise.
It retries with `window` set to the first listed ID and remembers a successful
choice for later calls (it logs a warning when the choice changes). If the
remembered window is gone, it chooses again; with one window left, it goes
back to calls without `window`. A `window` you pass yourself is never overridden.

---

## Tool contracts

### `tc_get_health` — required for level 2

Polled on the health cadence (see [Timing](#timing)). Must be cheap — read
counters, touch nothing heavy. A field with an unexpected type is ignored as
if absent (the reply still counts as an answer), and each distinct problem is
logged once per app run. A reply that is not valid JSON counts as a miss;
this includes numbers JSON parsers cannot hold (`NaN`, `Infinity`, or a value
beyond double range such as `1e400` or a very long integer). Fields nested
deeper than 512 levels are dropped as a whole top-level field, with at most
one warning in the log per hour.

The supervisor calls it with `{"threads": true}` (for the per-thread CPU
times below), except on Windows, where it sends no arguments; an app that has
no use for the argument ignores it. Return a
JSON object; two rules and the rest is yours:

- **`pid` is mandatory** — your process id, as a number. The supervisor
  checks it against its own child, and a mismatch counts as a miss. This is
  what keeps a stale or foreign app on a shared port from masking a dead
  child.
- The whole object (except `threadCpuSeconds`) is forwarded to the fleet
  server under `app` in the heartbeat body `{app, venue}`. Fields
  the dashboard already knows how to graph: `fps`, `rssBytes` (process RSS),
  optional `privateBytes` (private memory in bytes, graphed as **private MB**
  only when present), `uptimeSec`. Omit `privateBytes` when unavailable.
  `version`, `width`, `height`
  are displayed where relevant. Extra fields are harmless.
- **CPU** (optional): `cpuSeconds`, the user + system CPU time of the whole
  process so far, and, when asked with `threads: true`, `threadCpuSeconds`:
  `[{"id": <OS thread id>, "cpuSeconds": <n>}, ...]`. The supervisor turns
  two consecutive polls into `cpuPercent` (the whole process; 100 = one busy
  core, so a multi-threaded app can read 300) and `cpuThreadMaxPercent` (the
  busiest thread, at most 100), sends those two under `venue`, and does not forward
  `threadCpuSeconds`. The dashboard shows CPU only for apps built with a
  TrussC whose `tc_get_health` reports `cpuSeconds`; older apps simply show
  no CPU.

```json
{"status": "ok", "fps": 60.0, "frameCount": 86400, "uptimeSec": 1440.5,
 "width": 1920, "height": 1080, "version": "myapp 2.1", "pid": 4242,
 "rssBytes": 268435456, "privateBytes": 201326592}
```

Optional **`toolLevel`** is `"Public"`, `"ReadOnly"`, or `"Control"`. AnchorBolt
uses it for the per-run MCP state beside the dashboard's control capability
and forwards the state as heartbeat `venue.caps.mcp`. Without it, a healthy reply
means ReadOnly, or Control if `tools/list` includes input tools. Public is
health-only when the framework permits that reply. A live process that has
never replied shows `closed` (an older TrussC or a non-TrussC app), with the
hint: "no health reply; logs and restart only. A TrussC ≥ 0.8 app answers health when `TRUSSC_MCP_PORT` is set; for screenshots and status add `mcp::setToolLevel(ReadOnly)` in setup()". The fully qualified C++ line is shown above.

Answer it from a thread that proves your app is *alive*, not just that a
socket is open — if your render loop can hang while an HTTP thread keeps
answering, you've built a watchdog that watches nothing. (Have the main loop
bump a counter; refuse to answer, or answer stale, when it stops moving.)

### `tc_get_screenshot` — required for level 3

| argument | meaning |
|---|---|
| `format` | `"png"` (default) or `"jpg"` |
| `width` | target width, aspect preserved, never upscale; omit = full resolution |
| `quality` | JPEG quality 1–100 (default 75) |

Return an `image` content block. The supervisor calls it three ways:

- **Thumbnails:** `{format:"jpg", width:512, quality:75}` (the `--thumb-*`
  flags) every `--thumb-interval` (default 30 s).
- **Live view:** the same JPEG call at 1–15 fps while someone watches.
- **Detail view:** `{format:"png"}` — full resolution, on demand.

Grab pixels on your frame loop, but encode off it — at live-view rates an
on-loop encoder becomes visible stutter in the installation.

### Optional conventions — level 4

The supervisor asks `tools/list` until it gets an answer, retrying with
back-off (5 s, 10 s, 20 s, 40 s, then every 60 s), and does not ask again
during that app run. It enables each of these only if the name is present.
Absence is fine; there is no registration anywhere else.

**`tc_get_status`** — app-published ops values. No arguments; return:

```json
{"values": [
   {"name": "scene",    "value": "idle",  "mode": "status"},
   {"name": "visitors", "value": 132,     "mode": "graph"}
 ],
 "images": ["entranceCam"]}
```

`mode:"graph"` means "plot me over time"; `"status"` means "show the current
value". `images` lists names fetchable via `tc_get_status_image`. The payload
rides the heartbeat under `venue.custom` to the dashboard.

**`tc_get_status_image`** — arguments `{name, width?, quality?}`; return an
`image` block, JPEG, like the screenshot tool. Polled on the thumbnail
cadence for every name listed by `tc_get_status` — a webcam, a debug view,
whatever pixels you want on the dashboard.

**`tc_get_alerts`** — "a human should hear about this". No arguments; return
pending alerts **and clear them** (drain semantics — exactly one consumer
receives each alert):

```json
{"alerts": [{"at": "2026-07-22T03:12:44", "text": "IR camera disconnected!"}]}
```

Drained on the health cadence; each entry fires the notification sinks
(Slack / Discord / ntfy / …), so this can literally end up on someone's
phone. Also write the message to your own log — it should survive locally
even with no supervisor attached.
A server limits all venue `alert` / `note` events per app per minute
(`--messages-per-min`, default 1000, 0 = no limit), whatever produced them:
these app alerts (`tc_get_alerts`), `send-message`, and the supervisor's own rare alerts
(for example, `reboot failed: ...`). It stores one summary of the excess
when the window closes. Event types `restart`, `up`, `down`, `update`, `stop`
and server-made events are not limited. Venue-side sinks fire independently.

**Input tools — the remote-control opt-in.** If `tools/list` contains
`tc_mouse_move` or `tc_key_press`, the app has opted into remote control and
the dashboard shows the control UI (operator role required server-side).
The conventional set:

| tool | arguments |
|---|---|
| `tc_mouse_move` | `x`, `y` (window points, i.e. logical coordinates) |
| `tc_mouse_click` | `x`, `y`, `button` (integer: `0` left, `1` right, `2` middle) |
| `tc_key_press` | `key` (integer sokol keycode: `65` = A, `257` = Enter, `32` = Space, `263` = Left) |
| `tc_key_release` | `key` (same code as the corresponding press) |

The dashboard sends a press on keydown and a release on keyup, so held-key
state follows the operator's keyboard.

Don't expose these unless you mean it: listing them *is* the consent switch.

---

## Timing

The numbers your implementation lives against (defaults; see
[Architecture — timeouts](ARCHITECTURE.md#timeouts-and-thresholds) for the
reasoning):

| what | default | contract for your app |
|---|---|---|
| health poll | `--watchdog-timeout` / 3 ≈ every 3 s | answer fast and cheap, every time |
| hang watchdog | after the first healthy reply, 10 s wall-clock without another → restart | never-healthy runs use process-exit supervision only |
| boot grace | 120 s (`--grace`) | no reply by then logs one Notice; a never-healthy update passes if still alive |
| thumbnail poll | every 30 s | plus 1–15 fps bursts during live view |
| termination | SIGTERM / WM_CLOSE, then 5 s, then force kill | exit cleanly within 5 s |

The watchdog arms only after a run's first healthy reply (even if it arrives
after the grace). Until then, no hang restart occurs. When the grace ends
without a reply, AnchorBolt logs once:
`no health endpoint: supervising by process exit only`.
An update passes the first-run check on the first healthy reply or by surviving the
boot grace without health. Exiting before either rolls back to the previous
binary; a remote restart does not, the first-run check goes on with the next run.
An app without health that ends by itself sooner than `--grace` needs a shorter one.
`--watchdog-timeout 0` disables hang restarts even after health replies.

---

## Testing your implementation

Talk to your endpoint directly first — no AnchorBolt needed:

```bash
TRUSSC_MCP=1 TRUSSC_MCP_PORT=47777 TRUSSC_LOG_FILE=/tmp/app.log ./myapp &

curl -s localhost:47777/mcp -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}}'

curl -s localhost:47777/mcp -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":1,"method":"tools/call",
       "params":{"name":"tc_get_health","arguments":{}}}'
```

Check: the health reply is a `text` block of JSON, the `pid` matches your
process, and a screenshot call returns an `image` block that decodes to an
actual picture. If you implemented `initialize`, any MCP client works too:
`claude mcp add --transport http myapp http://localhost:47777/mcp`.

Then the real thing:

```bash
anchorbolt start -p ./myapp
```

For a health-enabled app you should see `app healthy (fps ...)` in the
supervisor output. Kill your render loop (keep the process alive) and the
watchdog should restart it — that's the test that matters. Add `--server` and
the app appears on the wall, thumbnail and all.

---

## Pointers

- [Architecture](ARCHITECTURE.md) — how supervision, the spool, and the fleet
  server fit together; the reasoning behind every timeout.
- [Get started](GET_STARTED.md) — deploying for real: tokens, groups,
  notifications, tunnels.
- TrussC's [AI_AUTOMATION.md](https://github.com/TrussC-org/TrussC/blob/main/docs/guides/AI_AUTOMATION.md)
  — the reference implementation of this protocol, including the app-side API
  (`mcp::status`, `mcp::alert`, custom tools).
