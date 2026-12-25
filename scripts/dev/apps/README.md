# Real TrussC smoke apps

`probeapp` animates a 640×360 window and publishes scene, frame, visitor,
retained-memory and gradient-image status. `multiwinapp` opens two differently
colored, animated windows: `multiwinapp main` (480×320) and `multiwinapp second`
(360×240). Both grant MCP `Control` and log `tick N` once a second.
The windows start apart (probe at (40, 60), multi main at (40, 460), multi
second at (560, 460)): a window the OS reports fully covered renders no
frames, and TrussC refuses to screenshot it.

| App/tool | Arguments and effect |
|---|---|
| probe: `probe_echo` | `text`, `repeat` (0–100): repeat text separated by spaces |
| probe: `probe_state` | Read scene, frames, leakKiB, bursting and PID |
| probe: `probe_fail` / `probe_throw` | Return an intentional error / throw an intentional exception |
| probe: `probe_slow` | `ms` (0–5000): block the main thread, return `sleptMs` |
| probe: `probe_alert` | `text`: raise an alert and write a WARNING log |
| probe: `probe_hang` / `probe_crash` | After replying, hang the main thread / crash |
| probe: `probe_exit` | `code`: exit after replying |
| probe: `probe_leak` | `kibPerSec`: retain touched memory each second; 0 stops allocating |
| probe: `probe_mcp_off` | Stop MCP after replying; keep the frame loop running |
| probe: `probe_burst` | `lines`: start a worker writing `burst i/n`, then `burst done N lines` |
| multi: `multi_close_second` / `multi_open_second` | Close / reopen the second window |
| both: `tc_get_health`, `tc_get_status`, `tc_get_alerts` | Standard TrussC health, custom status and draining alerts |
| both: `tc_list_windows`, `tc_get_screenshot` | List IDs/titles; screenshot arguments include `window`, `format`, `width` |
| probe: `tc_get_status_image` | `name: "gradient"`, optional `width`: animated 160×90 JPEG |

Both apps consume and delete these files in `$PROBE_CTL_DIR`. Write to a
temporary file and rename it to avoid reading partial content. Tool faults
wait for a reply boundary; file faults act at the next poll (~100 ms).

| File | Content/effect |
|---|---|
| `hang` | Any/empty: hang the main thread |
| `crash` | Any/empty: deliberately crash |
| `exit` | Integer exit code (default 3) |
| `leak` | KiB per second (default 512); 0 stops, already allocated memory stays |
| `mcp-off` | Any/empty: stop MCP while continuing to draw and log ticks |
| `alert` | Alert text (surrounding whitespace trimmed) |
| `burst` | Number of lines (default 20000); every 7th has Japanese/emoji, every 100th a 4000-byte payload |

Build from the repository root with a configured `trusscli` and native TrussC
build dependencies. Linux and macOS:

```bash
trusscli build -p scripts/dev/apps/probeapp --release
trusscli build -p scripts/dev/apps/multiwinapp --release
# To select a local TrussC checkout, append --tc-root /path/to/TrussC.
```

Windows PowerShell (native Windows toolchain):

```powershell
trusscli build -p scripts\dev\apps\probeapp --release
trusscli build -p scripts\dev\apps\multiwinapp --release
```

Executables are `bin/probeapp` and `bin/multiwinapp` on Linux,
`bin/<name>.app/Contents/MacOS/<name>` on macOS, and `bin/<name>.exe` on Windows.
To run probe by hand, open a terminal in its project directory:

```bash
# Linux; on macOS replace ./bin/probeapp with ./bin/probeapp.app/Contents/MacOS/probeapp.
TRUSSC_MCP_PORT=47777 ./bin/probeapp
```

In Windows PowerShell use `$env:TRUSSC_MCP_PORT='47777'; .\bin\probeapp.exe`.
From another Bash terminal (Git Bash on Windows), call its MCP endpoint:

```bash
curl -s http://127.0.0.1:47777/mcp -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"tc_get_health","arguments":{}}}'
```

For multi, call `tc_list_windows`, then pass a positive `window` ID to health
or screenshot calls while both windows are open. To use control files, create
a directory and set `PROBE_CTL_DIR` when launching the app; for example,
`printf 'hello\n' > /tmp/probe-ctl/.alert.tmp && mv /tmp/probe-ctl/.alert.tmp /tmp/probe-ctl/alert`.

Run the smoke from the repository root; it needs `python3`, `curl`, `jq`, and
the venue/server binaries from the same AnchorBolt version:

```bash
# Linux: one private Xvfb per venue is used automatically when installed.
scripts/dev/real-app-smoke.sh /path/to/anchorbolt
# macOS: run in Terminal within a logged-in desktop session.
scripts/dev/real-app-smoke.sh /path/to/anchorbolt
# Windows: run this Bash script from Git Bash in a logged-in desktop session.
scripts/dev/real-app-smoke.sh /c/path/to/anchorbolt.exe
```

WSL is **not** the Windows target: the apps must be native Windows binaries.
Runs so far: Linux (private Xvfb, dpiScale 1) and macOS (built-in 2x
display at 120 Hz); Windows is untested. On macOS, before health size was
checked in points, 20 of 21 checks passed: the old check 1 expected
1280x720 from `tc_get_health`, which reports 640x360 points. The other numbers
from that run: fps about 120, thumbnails 512x288 (probe) and 512x341 (multi),
the status image 160x90, window PNGs 960x640 and 720x480 (2x), all 20000
burst lines intact with a largest health gap of 2.0 s, and a hang restart
after 14.7 s.

On Windows 11 (D3D11, dpiScale 1, Git Bash) the unchanged script passed
21 of 21 on its first run: fps about 60, health 640x360, thumbnail and status
image sizes as expected, all 20000 burst lines intact including the 4000-byte
and Japanese lines with a largest health gap of 3.0 s, the crash reported as
code 0xC0000005, the apps built without warnings, and a hang restart after
14.7 s (8 s to detect, 5 s for WM_CLOSE, 2 s pause).

Other windows must not cover the test apps: on some desktops a fully covered
window renders no frames and cannot be captured, so its screenshot and
thumbnail checks fail. The apps place their windows at (40, 60), (40, 460)
and (560, 460); keep terminals and other windows away from those areas.

The crash check (13) crashes probeapp on purpose. On macOS each run leaves a
crash report `~/Library/Logs/DiagnosticReports/probeapp-*.ips`; it is written
outside the smoke's temp dir and cannot be redirected. Delete it if unwanted.

`ANCHORBOLT_SERVER` overrides `server/bin/anchorbolt-server`. Set `PROBEAPP`
and/or `MULTIWINAPP` to prebuilt executables to skip their builds; otherwise
the smoke invokes `trusscli build --release`. `TRUSSC_ROOT` adds `--tc-root`.
It prints the configured TrussC root/version when discoverable and the real
probe health JSON in check 1. `REAL_APP_DISPLAY=current` opts into the existing
Linux display, relying on the separated window positions; `xvfb` requires
Xvfb on PATH (otherwise configuration error, exit 2). Private Xvfb mode gives
probe and multi separate displays allocated with `-displayfd`, and cleans up
both Xvfb PIDs. Only absence of a display in `auto`/`current` mode is a SKIP;
startup, graphics-driver and build failures are FAILs. Captured tool/Python
output is stripped of CR in this script, including ports from the shared port
helper, for Git Bash with native Windows Python.

`ONLY=1,7,18` selects checks (both apps still start; `ONLY=7` runs both 7a
and 7b). `KEEP=1` keeps logs,
raw tool replies, images and burst/poll evidence. `SMOKE_PORT_MIN` and
`SMOKE_PORT_MAX` select the free-port range. Example:

```bash
KEEP=1 ONLY=1,7,18 PROBEAPP="$PWD/scripts/dev/apps/probeapp/bin/probeapp" \
  MULTIWINAPP="$PWD/scripts/dev/apps/multiwinapp/bin/multiwinapp" \
  scripts/dev/real-app-smoke.sh /path/to/anchorbolt
```

Check 1 is four results (`ONLY=1` runs all): 1a PID and fps, 1b the health
size, 1c RSS and toolLevel, 1d CPU time and percentage on all three platforms.
`tc_get_health` reports the size in App coordinates (points: framebuffer
pixels divided by dpiScale), so 1b expects 640×360 at any dpiScale; window
screenshots (check 18) are pixels, points × dpiScale. Check 3 requires JPEG SOF dimensions of exactly 160×90.
Checks 4 and 17 require two distinct JPEG thumbnails delivered over time;
both dimensions must be ≤512 and match the window aspect within 2 px.

Check 7a requires `isError: true` and the app text
`probe_fail: deliberate failure`; 7b requires `isError: true` and
`probe_throw: deliberate exception`. Failures print the raw fleet reply.
The liveness monitor in checks 8, 10 and 19 requires a successful last health
reply (`status: "ok"`, no `responding: false`), positive FPS and the same PID;
any failing sample is a liveness gap and fails the check. Check 11 requires
`privateBytes` on Linux/macOS/Windows, with no RSS fallback.

Check 14 invokes `app_call probe_exit {"code":7}` through fleet MCP with an
independent approver, then requires a healthy new PID and a **server restart
event** carrying exit code 7. Check 15 also requires a server watchdog restart
event, in addition to local ticking, missed health and restart evidence.
Restart deadlines come from the venue's constants: a hang or MCP stop must
restart within watchdog (6) + poll interval (2) + health read timeout (2) +
grace before a forced kill (SIGTERM or WM_CLOSE, 5) + respawn pause (2) + 5 s
margin = 22 s; a crash or exit within poll interval (2) + health connect
timeout (2) + respawn pause (2) + 6 s margin = 12 s (the venue looks at the
child's exit between health polls).

Checks 16, 18 and 19 print `tc_list_windows`, including `occluded`.
Check 18 decodes both PNGs using stdlib zlib and PNG filters (8-bit RGB/RGBA,
non-interlaced only). Each must have its exact expected size × its reported
`dpiScale`, rounded: main 480×320, second 360×240. Mean RGB must be blue-ish
(B > R) for main and orange (R > B) for second.
Check 19 proves health and thumbnails continue across closing and reopening
the second window, resetting the frame/thumbnail baseline after each
transition and requiring another advance. It cannot see whether the venue
sent `window` internally.

Expected last line on success: `ok: <N> passed` (24 including setup for a full
run). A failure ends with `FAILED: N of M` and exits 1. Elapsed time includes
builds and cleanup. Missing prerequisites or invalid options exit 2.
