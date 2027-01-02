# Architecture

[日本語](ARCHITECTURE.ja.md) ・ [← README](../README.md) ・ [Get started](GET_STARTED.md)

The reference and the reasoning: how AnchorBolt is put together and why the
choices are what they are. For step-by-step usage see the
[Get Started guide](GET_STARTED.md); for every flag run `anchorbolt --help` (venue side) and
`anchorbolt-server --help` (fleet server).

- [Two binaries, one codebase](#two-binaries-one-codebase) (the wire between them: [Venue ⇄ server protocol](PROTOCOL.md))
- [Supervision (`start`)](#supervision-start)
- [Record delivery — heartbeats, events, images](#record-delivery--heartbeats-events-images)
- [Log delivery — the offline spool](#log-delivery--the-offline-spool)
- [No-disk mode](#no-disk-mode)
- [The fleet server (`serve`)](#the-fleet-server-serve)
- [Storage and retention](#storage-and-retention)
- [The command channel (HTTP)](#the-command-channel-http)
- [Remote update](#remote-update)
- [Live view and remote control](#live-view-and-remote-control)
- [Authentication](#authentication)
- [E2E encryption (server state preview)](#e2e-encryption-server-state-preview)
- [App MCP token (`--mcp-token`)](#app-mcp-token---mcp-token)
- [Fleet MCP (AI operations)](#fleet-mcp-ai-operations)
- [App-published status and alerts](#app-published-status-and-alerts)
- [Notifications](#notifications)
- [Timeouts and thresholds](#timeouts-and-thresholds)
- [Platform notes](#platform-notes)
- [Design decisions](#design-decisions)

---

## Two binaries, one codebase

AnchorBolt builds two executables from one repository: `anchorbolt` for the
venue machine and `anchorbolt-server` for the fleet server. Their main
subcommands:

- **`anchorbolt start`** — the venue-side supervisor. Launches the app with the
  ops environment injected (`TRUSSC_MCP`, `TRUSSC_MCP_PORT`, `TRUSSC_LOG_FILE`),
  watches it, restarts it, and — with `--server` — pushes heartbeats,
  events, thumbnails and logs home.
- **`anchorbolt-server serve`** — the fleet server. The dashboard, ingest endpoints,
  DB-free storage, the command channel, and the AI-facing `/mcp`.
- **`anchorbolt-server token`** — mints and revokes the two token classes on the
  server side.
- **`anchorbolt-server approvals`** — lists and decides the AI approval queue from
  the server machine.

The venue binary also carries `deploy`, `setup-autostart`, `kiosk` and `where`; the
server binary has its own `where`. Each refuses the other's commands with one
line naming the right binary (exit status 2). The sources follow the same
line: two TrussC projects, `venue/` and `server/`, built separately, and
`common/` for what both use (the record format, data-dir resolution, webhook sinks, the E2E
core). The state directory and every on-disk format are shared and unchanged.
Hot-reload builds of either project are not supported: the `common/` sources
are added to the app target only.

Both ends of the wire live in one codebase. **`start` and `serve` connect when
they speak a common protocol number; their AnchorBolt versions may
differ.** Every venue request (all under `/api/v/`) and every reply carries the
range of its side (`protoMin`, `protoMax`), and `serve` answers a request
in a number it does not speak with the error `version_mismatch`, whose message names both ranges
and says which side to upgrade (`start` logs it once, keeps supervising the app
and keeps records and logs queued). The number changes only when the wire does
([Protocol numbers](PROTOCOL.md#protocol-numbers)); `serve --proto-min <0.n>`
refuses requests in older ones. Every endpoint, field, reply
and error of the wire is in [Venue ⇄ server protocol](PROTOCOL.md); this
page says how the two sides use it.

Precedence for every setting: **flags > `ANCHORBOLT_TOKEN` env > config file >
defaults.** The config is JSON with comments allowed (a UTF-8 byte order mark
too). An empty `ANCHORBOLT_TOKEN` counts as not set.
`start` takes `ANCHORBOLT_TOKEN` and `TRUSSC_MCP_TOKEN` out of its environment when it
has read them: the programs it runs (the steps of an update, the reboot command) get
neither of them, and the app gets only `TRUSSC_MCP_TOKEN`.

**Which config file.** `start` reads exactly one:

1. the file given with `--config`;
2. else, with `-p`, the `anchorbolt.json` in that folder. When `-p` names a binary or a
   `.app`, that is the folder it is in and then, if that one is called `bin`, the folder
   above it. A binary inside a bundle (`X.app/Contents/MacOS/X`) counts as the `.app`.
   Without a file there, no config is read;
3. else, without `-p`, the `anchorbolt.json` in the current directory.

So `start -p <folder>` has the same settings from wherever it is run. When no app is
found with a path that ends in a separator (`<folder>/`, `X.app/`), `start` looks again
without it, before it uses the `app` of the config. The path is tried as given first: where a
single `.app` is in `bin`, `<folder>/` can therefore still find another app than `<folder>` does.

`-p .` (also `-p ./`) is the same as no `-p`: the current directory, with the same app, the same
config and the same state directory (and so the same id and token). Also with `--config <file>`:
the `app` of that file is run. There the config's `app` comes first, as without `-p`; with the
folder's whole path (`-p /apps/player`, which is also what an autostart entry has) an app of the
folder's own name comes before it. `send-message`, without `-p` or with `-p .`, finds the app
that `start` runs in that directory. `setup-autostart -p .` registers the current directory with
its whole path, as it does without `-p`. In earlier versions, on Linux and macOS, `-p .` could have a state
directory of its own (an app found by the name in the build cache, or as the only `.app` in
`bin`). It is not used any more: a venue whose start command or hand-written autostart entry has
`-p .` is then offline until it is paired again. The old directory stays on disk with its token,
which is valid until that app id is paired again or its token is revoked on the server; pairing
the venue under a different app id leaves the old token valid.

When `-p` names another folder, an `anchorbolt.json` in the current directory is not read;
`--config` is the way to use it. The line
`config loaded: ...` names the file, and a file that is there but is not read is named
in a warning; with `-p`, the line about the one in the current directory is also sent as
a `note` event, once per start. The current directory of `start` itself stays as it is.

Relative paths in the file (`app`, `cwd`, `log.dir`, `tokenFile`, `urlFile`) count from
the folder of the file; those on the command line (`--cwd` and `--log-dir` too) from the
current directory. `-p` wins over `app`. When `-p` names a folder that has no app of its
own name, the `app` of the config in that folder is used. A working directory for the app
(`--cwd`, `cwd`) that does not exist is named in the log at the start; the app is still
tried.

**Keys `start` does not know** never end it. Each one is named once in a warning, on
the console and in the supervisor log, with the setting it resembles (`"deny-call"`:
did you mean `"denyCall"`?), and is ignored. An unknown object is named as a whole;
of its content, down to four levels, only keys that refuse commands or images and
those that resemble them are named too (`refuse.denyCall`). The same kind of warning
is given for

- a setting that belongs in another place (`denyCall` inside `log`);
- a setting given twice: the last one counts;
- `update` that is not an array (to refuse updates write `denyUpdate`), and `log`,
  `spool`, `thumb` or `notify` of another type: ignored;
- `noServer`: it is only an option, `--no-server`;
- an empty `events` of a `notify` entry, which means every event, and `events` with
  the preset `uptime-kuma`, which ignores it;
- an `anchorbolt.json` in the folder of `-p` or of the app, or in the current one, that
  this `start` does not read: `<file> is not read (config: <the one read, or none>)`.

When such a mistake touches a key that refuses commands or images (one that resembles
it, stands in the wrong place or is given twice with different values, or any other
unknown key that begins with `deny`), `start` also sends one `note` event at its
start. It is listed on the dashboard, notifies nobody, and names at most five keys
(shortened, odd characters replaced), never a value or the file's path.

Every `start` prints `commands refused here: ...`, also when it is `none`: look at
that line after changing one of the refusal settings.

`start` ends with exit status 1, before the app is started, when the config cannot be
read or is not JSON with an object at the top, when a setting whose value it needs has
one of another type (`"denyCall": "yes"`), or when `tokenFile` cannot be read. The
same when the config `contains a NUL byte`, when `--config` is given without a
value (`--config needs a value`), when `-p` is given without a value or with an empty one
(`-p needs a value`, or `--path needs a value` as it was spelled; `send-message` and
`setup-autostart` refuse an empty `-p` in the same way; Windows PowerShell 5.1 drops an empty
argument `""`, so with `start -p "" --no-server` there the next word becomes the value of
`-p`), when the file is a link that leads nowhere (`is a link whose target
does not exist`), and when the folder to look in cannot be entered. It never goes on as
if the file it should read were not there. A current directory that cannot be entered or was deleted does not matter
with `--config` or `-p` and an absolute path; with a relative one, or without them,
`start` ends with a message and exit status 1.

---

## Supervision (`start`)

The supervisor watches the app **two independent ways**:

1. **Process exit** — `waitpid` (POSIX) / the process handle (Windows). The app
   died; restart it.
2. **Hang** — no healthy reply to the standard `tc_get_health` MCP tool for
   `--watchdog-timeout` seconds (wall-clock, default 10). The process is alive
   but wedged; terminate and restart it.

The watchdog is wall-clock from the last healthy reply, not a miss-counter, so
HTTP timeouts don't stretch the effective window. A boot grace period
(`--grace`, default 120s) keeps a slow-starting app from being killed before it
first reports healthy. `--watchdog-timeout 0` supervises process exit only,
which is what makes AnchorBolt useful for **any** binary, not just TrussC apps
with an MCP endpoint. (A non-TrussC app can implement the endpoint itself and
get the full feature set — the contract is specified in
[App protocol](APP_PROTOCOL.md).)

Termination is graceful-then-forceful: SIGTERM → 5s → SIGKILL on POSIX; WM_CLOSE
to the app's windows → 5s → TerminateProcess on Windows. A restart waits a
short backoff, and the `restart` event fires at the *actual respawn*, not at
detection. An app that ends while the system is shutting down is not
restarted at all: the supervisor records a quiet `stop`, never a phantom
incident (see [Shutdown, per platform](#shutdown-per-platform)).

**Port-collision safety:** `tc_get_health` returns the app's pid, and the
supervisor checks it against its own child. If a foreign app answers on a shared
port, that counts as a miss rather than masking a dead child. The MCP port
itself is scanned upward from a default so several supervisors coexist on one
machine.

---

## Record delivery — heartbeats, events, images

Everything the venue reports except logs is a **record**: a heartbeat (the
`{app, venue}` health JSON, every poll cycle), an event (`restart` / `up` / `down` /
`update` / `stop` from the supervisor, `alert` from the app, `note` / `alert`
from `send-message`), a thumbnail, or a status image. All of them are handled
the same way.

**The venue spools first.** Each record gets a sequence number and the venue
time it was made, and is written to the spool in the log directory
(`spool/`) *before* it is sent; it is deleted once the server has stored or
settled it (see [records](PROTOCOL.md#post-apivapprecords)). So a
dead server, a dropped network, an AnchorBolt restart or a reboot loses
nothing — the records go out when the server is reachable again:

```
<log folder>/spool/
├── spool.json                  # {"id": <random>, "acked": <seq>, "reserved": <seq>, "skipped"?, "clean"?, "taken"?} — identity + confirmed position + reservation
├── rec-0000000000000001.jsonl  # one record per line: {"seq","at","kind","data"}
├── rec-0000000000001207.jsonl  #   a new segment every 1 MiB or hour
├── take-<segment>.json         # only while taking over a segment from an older folder
├── img-1210.jpg                # the JPEG of a thumb / image record
└── undelivered/                # images the path refused as too large (below)
```

Taken-over rows keep their times and carry `takenFrom: [<old spool id>, <old seq>]` on disk only.

On Linux/macOS, events are fsynced at once; other records at most a minute
later (SD-card wear). On Windows, events are handed to the OS at once but
are not forced to disk. A segment is deleted when the server has stored or
settled every record in it.
The spool has a cap — **3 days or 500 MB, whichever is reached first**
(`--spool-keep <days>`, `--spool-max-mb <MB>`, config
`"spool": {"keepDays", "maxMB"}`; 0 = no limit for that one) — past which the
oldest segments are dropped even unsent, with a line in the supervisor log.
Over the size cap, taken-over records are dropped before records made in this folder.
Heartbeats are not thinned: three days of a 3 s heartbeat is about 86,000
records, sent in batches of up to 500.

Seqs use blocks of 1000. Before each block is used, its bound (`reserved`,
or R) is persisted in `spool.json`: file and directory fsync on Linux/macOS;
`FlushFileBuffers` and write-through replacement on Windows. A new segment's
directory entry is synced after its first append, retrying until it works.
Within an identity, R only drops on a clean stop: after the sender finishes
and all segments and the directory are synced, it becomes the next seq.
A clean restart continues in the same segment (unless full or old), without
skipping or logging a skip. A crash or power loss resumes at R, beyond the
surviving rows, avoiding numbers the server may already hold.

A killed or crashed `start` leaves appended rows in the OS cache. Power
loss on Linux/macOS can lose about the last minute of unsent non-event
records; events are fsynced. Windows appends only reach the OS. Records
already on the server stay there. Failed reservation writes do not stop
numbering or sending, but a crash or power loss may then reuse numbers
the server holds. Failure is reported once per episode, retries at most
once every 10 seconds, and recovery is logged.
Directory-sync failure and recovery are reported separately: rows are
written, but may not survive power loss until the directory sync works.
Skipped seqs leave no lasting hole: the next record starts a new segment;
once the server holds the old segment's rows and has been told of the gap
(below), it is deleted and `from` moves past the gap. An unreadable
segment (including a last seq below its filename's first seq) keeps its
images and holds back the server's position. It is retried about once a
minute; if it stays unreadable, the cap eventually drops it, reported as
an unreadable segment with rows unknown. Numbering past it uses
`first + file size`: size bounds row count, not the seq range. This is a
strict bound unless appends to that segment failed for a long time while
numbering continued; the exception matters only when that failure, an
unreadable segment and missing/damaged `reserved` coincide.

**Skipped seqs are declared.** The rest of a block that a restart skips is
kept in `spool.json` (`skipped`: `[[a, b], …]`, in the same write as the new
bound) and goes to the server as `gone` with the next newer records, so
the server does not count unused numbers as missing records. A range is
declared until a reply shows it settled, also across further restarts and
while the server is away; with more than 64 ranges the lowest go first, the
others in the next requests, and past 1,024 the oldest are forgotten. The venue
declares only what it can tell is without a record: from the last row it has, but
not below R − 1000 (those numbers had been handed out), clipped to the holes
between the rows in the spool. A start that finds a segment unreadable, or the
rows before such a gap out of order, declares nothing and forgets the ranges. After a clean stop (`clean`) R is exact, so nothing is added. A spool
from 0.13 or older has no `reserved`; the 1000 numbers its first start skips
are declared the same way. If the server rejects a request with a declaration
(400), the venue sends it once more without; when that one is taken, it logs
this and forgets the ranges. It also stops declaring a range when a server
takes the whole request but does not settle it.

What this cannot tell: after a crash, a kill or a power loss, a number of the last
block that was used for a record whose row never reached the disk looks
like an unused one. If that record had not been sent either, it is lost and no
`note` says so. On Linux/macOS a power loss can do this to about the last
minute of non-event records, on Windows also to events; a venue that could not
write its spool (disk full) can lose this way what it had not sent when it was
killed. What a declaration settled is in the server's log and, since serve
started, in `settled.gone` of `/api/apps`.

Damaged metadata is recovered in place. Unparseable `spool.json` or a
missing id gives retained rows a new identity and continues numbering from
them. A missing, non-unsigned, or too-large `reserved` keeps the
identity but uses `lastRow + 1 + 1000`, never below a valid `acked + 1`.
Invalid `acked` is zero. Any seq value above `2^59` read from disk (or a
segment name not in the writer's own form) is treated as damaged, and rows
above `2^60` are never sent, so nothing on disk can bring numbering near
the hard limit (`2^61`). If numbering ever
reached it, new records would be dropped and reported; nothing stored is
deleted.

**Live first.** Sending runs on its own thread. Before each request it
looks for records of the last ten minutes the server does not hold yet and
sends those first (the heartbeats and events before the images, each oldest
first); the backlog — older records, in order —
takes turns with log batches in the time left. So after a long outage the
dashboard's current state and any fresh event arrive within seconds, and the
backlog drains behind them. This is why the server keeps a set of sequence
ranges rather than a single position. A record that the server or a proxy
refuses as too large (413) even on its own — a big status image behind a
proxy with a small body limit — stays in the spool and is tried again later while
the other records go on, as long as the
server has taken smaller requests from this process (else every record waits
a minute, like the logs' 413 rule, and the venue forgets that measure: the
next request that goes through sets it again, so after a proxy's limit is
lowered the record is held on its next try).

<a id="images-too-large-for-the-path"></a>**Images too large for the path.** While a
path refuses images of some size, the venue holds all images at least that large
and tries the smallest of them now and then (after 60 s, doubling up to 10 minutes);
heartbeats, events and smaller images are not delayed. An image held for an hour,
refused with at least five tries in that time and once more itself, is
[given up](PROTOCOL.md#omitted-images): the server is told that it exists but
does not come, and the JPEG moves to
`<log folder>/spool/undelivered/<date>-<time>-<thumb or image name>-<seq>.jpg`
(the time the image was made, venue local time). It stays there after the server
settled the record, until the spool's rules remove it: older than `--spool-keep` by
the venue's clock (the file's modification time, which is when the image was made),
or the oldest first while the spool is over `--spool-max-mb`, after taken-over records
but before records made here still to be sent. With `--no-disk` nothing is kept.
An image that was given up is not sent again, also not when the path takes larger
bodies later; copy it from the venue if it is needed.

The operator gets one `alert` when the first image is given up: "images are not
reaching the server: 1.5 MB is larger than the path accepts (largest request taken:
0.4 MB); check the body limit of the proxy in front of it. They are kept in
spool/undelivered in the venue's log directory". Events name only that place; the
full path is in the venue's log. When the spool's age or size limit removes held
images before they are given up, no file of them is kept, and the same `alert` says
so instead ("The spool limit is removing them before they are given up, so no file
is kept"); the default 500 MB is about 330 images of 1.5 MB, less what else
is in the spool. Images a spool already over its limit loses when `start` opens it raise no
such alert; the server's `note` about missing records still counts them. While it lasts, also across restarts of the venue, at most one `note` a day says how
many more. When an image of that size gets through, or images get through while none is
held and none was given up for a day, a `note` says "images are reaching the server again"; if it
happens again later, there is a new `alert`. The state is in `push-cursor.json`
(`oversize`), so with `--no-disk` a restart can alert again. After a restart an
image waits its hour from the start. About 1,024 images wait at most: while there are more,
the oldest get their last try at once, without the hour and the five refusals. So an app
that makes many images can have some given up during a short spell of refusals;
those are not sent when the path works again either, their files are kept as above. Each waiting image is one of the
server's [separate ranges](PROTOCOL.md#separate-ranges), so behind such a path an
app uses about 1,040 of the 4,096, as long as the last tries keep up (up to 16 for each
request the server takes: about five images a second with a poll every 3 s).

**The wire.** Records of every kind go together to `POST
/api/v/<id>/records`, framed: a batch header (`spool`, `from` = the oldest
record the venue still has, `sentAt`), then one item per record, a small
header (`seq`, `at`, `kind`, …) and its body — the `{app, venue}` health JSON, the event's
text, or the raw JPEG (no base64). A request takes up to 500 records and 8
MiB. Every reply is `{"ok", "proto", "protoMin", "protoMax", "spool", "seq", "ahead"}`: the server
holds every record up to `seq`, plus the ranges in `ahead`. The fields, the
framing and the limits are in [the protocol](PROTOCOL.md#post-apivapprecords).

**The server dedups and settles records.** It keeps, per app,
the spool id and the sequence ranges it holds in `apps/<id>/recpos.json`
(written atomically after each request, so it survives a restart and travels
with a backup of the app's folder; see *Crash safety of the positions* below).
A record it already holds is skipped. A stored record is acknowledged only
once it is on disk: if a write fails (disk full, permissions) the reply is
`507` with whatever was stored, and the venue sends the rest again. A record the server will never take (an image over 4 MiB,
too many image names) is logged and settled as refused, so it does not block
the ones behind it. Messages over `--messages-per-min` are also settled
without rows, but are not refused (see Notifications). The venue takes the
server's position as the truth: if it is ahead of what the venue saved,
nothing is sent twice; if it is behind (the data folder was restored from an older copy), the venue sends again what it
still has from there and logs it. Seqs below `from` are gone from the venue
and are settled as such; those never received and not declared by the venue
(`gone`) are told in a `note`, except on the first request of a new spool
([gone](PROTOCOL.md#post-apivapprecords)). A spool with a new id (a reinstalled machine) starts
a new sequence on the server.

**Time is measured as elapsed time.** The venue stamps each record when it is
made (`at`) and each request when it is sent (`sentAt`), on its own clock.
The server uses only the difference: the record happened `sentAt − at` before
the request left, so its time is `arrival − (sentAt − at)` (never later than
the arrival). The stored `at`, the image file name and the daily file a row
goes to all use this time, so a backlog lands where it happened, not at the
time it arrived. A venue clock that is off does not move stored times, but
when `sentAt` and the arrival differ by 30 s or more the dashboard shows that
the machine's clock is off by so much. Elapsed time still comes from the
venue's clock: **keep the venue clock synced (NTP); history timestamps are
only right when it is** (a clock that jumps while records wait in the spool
moves them by the jump).

**Alive time and "current".** The server keeps one *alive time* per app: the
newest record time it has seen, of any kind. Only a newer record moves it, so
a resent backlog never makes an app look online, and the offline check
(`--offline-after`) is "no record newer than that". The current health,
thumbnail and status images shown on the dashboard are the ones with the
newest record time.

**Connected vs healthy.** These are now two different things. *Venue
connected* = records keep arriving (the supervisor sends a heartbeat every
poll cycle no matter what). *App healthy* = what the heartbeat says and the
watchdog events: while the app does not answer its health check, the
heartbeat has `pid`, `responding: false` and `silentSec` under `venue`,
with no `app` object and header `responding: false`; the dashboard shows
"app not responding", and the watchdog restarts it after `--watchdog-timeout`
as before. So a hung app is not `offline`; only a venue that went silent is.

**Late events.** Events other than notes are notified only when their time
is within `--notify-within` (default 600 s) of the arrival. Older ones —
resent after a connection gap — are stored and listed as usual, and once the burst is over
(10 s without another late one) a single summary notification counts them
per event type ("3 events from … to … arrived late …: 2 restart, 1 alert"),
sent as the most serious of those event types.

### send-message

`anchorbolt send-message [-p <path>] [--alert] [--] <text>...` writes one
message file to `<identity dir>/inbox/`, next to the app's paired identity.
The path (`-p` or `--path`) resolves as for `start -p` (default: current directory). Use `-` as
the text to read stdin, or `--` before text beginning with `-`.
The running `start` drains the inbox every poll, even while the app is
unhealthy or waiting to restart. The supervisor's `inbox/.supervisor` marker
says whether that `start` sends to a fleet server. A fresh marker for a
local-only `start` makes the command exit with code `5`; nothing is queued.
Without a fresh marker, the file is queued and stderr says:
`queued; it will be sent when 'anchorbolt start' is running for <path>`.
With `--no-disk`, `start` neither creates nor reads the inbox, and `send-message`
exits `6` when the inbox does not exist; files queued earlier stay until a
`start` without `--no-disk` drains them.

Text is cleaned to one line of UTF-8: CR, LF, TAB, U+0085, U+2028 and U+2029
become spaces. Other controls, the Bidi_Control characters (U+061C, U+200E,
U+200F, U+202A–U+202E, U+2066–U+2069), U+200B and U+FEFF are removed.
Repeated spaces collapse, and leading and trailing spaces are trimmed.
Invalid UTF-8 becomes U+FFFD. Empty text or text over 1000 bytes after cleaning
is refused, not truncated; stdin input also has a 64 KiB cap. On Windows, arguments are read from the UTF-16 command
line to preserve non-ASCII text.
On Windows PowerShell 5, non-ASCII text piped to `send-message -` arrives as
`?` (PowerShell converts it before it arrives); pass the text as an argument,
or set `$OutputEncoding = [Text.Encoding]::UTF8` first.
Run it as the OS user that runs `start`, which can already read the token
file. On POSIX, new inbox directories and files are owner-only (0700/0600);
on Windows, they inherit filesystem permissions.

Exit codes: `0` handed over or queued (stderr says when queued); `1` usage
or I/O error; `2` no app or identity directory at the path; `3` inbox full;
`4` text empty or too long; `5` the running `start` is local-only (no fleet
server), with nothing queued; `6` no inbox (`start` runs with `--no-disk`, or
has not run yet). The inbox refuses new messages at 200 pending
files or 1 MiB.

The drain does not follow message symlinks. Entries with a message name
(`msg-*.json`) that are not regular files are removed and logged; if removal
fails, that failure is logged. Stale temporary files are removed after 5 minutes.
Names are converted leniently to UTF-8, replacing invalid UTF-8 bytes or unpaired
UTF-16 surrogates with U+FFFD while filesystem operations keep the native path.
A converted name matching `msg-*.json` follows the normal message rules. Other
names requiring replacement are foreign entries: they are left in place even
when stale and logged once per native name per `start` process (at most 100
names; new names beyond that cap are not logged). A literal U+FFFD does not
trigger this exception. Entries that cannot be inspected are skipped when the
CLI counts pending messages.

The command's time is kept unless it is missing, invalid, more than 5 minutes
in the future, or older than the spool age cap (`--spool-keep`, when not 0).
In those cases the drain time replaces it, and the supervisor log notes the
replacement.

The supervisor logs `[send-message] <level>: <text>` and, when a server is
configured, spools an `event` of type `note` (default) or `alert` (`--alert`),
with `origin: "cli"` and the time above. Only an alert goes to the venue's
own sinks, as `send-message: <text>`. After time replacement, an alert older
than 600 s at drain time is recorded but does not go to those sinks. This
matches the server's default `--notify-within`. A `start` without a server
that drains an already queued file still writes the supervisor log and sends
an alert to its own sinks under the same age rule; it sends nothing to a server.
On the server, admitted notes are stored and listed with a gray tag, never
notified or counted on the badge. CLI events also get a small `send-message`
mark. Stored event rows and `/api/alert`
include `origin` when present.

---

## Log delivery — the offline spool

The app's logs are the source of truth, always complete, kept locally in daily
files. When `--server` is set, they're also shipped — and the shipping is built
to survive the reality of venue networks, which drop for hours. `start` prints the
server address in its log without user name, password and query; the path is printed.

The local daily files **are** the spool. A persisted cursor
(`push-cursor.json`) records how far the server has *confirmed* receipt; it
advances only on a 200. So a network outage, an AnchorBolt restart, even a
machine reboot doesn't lose anything — on reconnect the backlog ships from the
cursor. Semantics are **at-least-once**: an in-flight batch is frozen and
resent byte-for-byte until it is confirmed. Files not yet confirmed are
protected from the local pruner regardless of age.

<a id="log-folders"></a>**Log folders.** Every app has a log folder of its own, and so has every token or
server it is started with:

```
<state dir>/last-log-folder-<token hash>.json   which log folder the server follows, per token
<state dir>/<binary>-<hash>/      the binary's name and a hash of its path
    anchorbolt.token.json  supervisor.lock  inbox/  mcp-token
    logs/                         the first token and server
        mark.json                 whose content this is: server and token hashes, app id; joined after record takeover
        in-use.lock               held while `start` runs
        app-<day>.log  anchorbolt-<day>.log
        push-cursor.json          the position of what has been sent; without it the server's position counts
        spool/                    records not yet sent
    logs-2/                       the same, for another token or another server
    logs-local/                   starts without a fleet server
```

With `--log-dir <dir>` (config `log.dir`) the `logs*` folders are in
`<dir>/<binary>-<hash>/`; the rest stays in the state directory. So several apps can
share one `--log-dir`. A relative `log.dir` counts from the config's folder, a relative
`--log-dir` from the current directory.

Once the server confirms which app the current token belongs to, `start` also sends
what older `logs*` folders of the same binary still hold:

| Older folder compared with this start | Send? |
|---|---|
| Same server and token | Yes |
| Another token, same server and confirmed app id (a new token for the app) | Yes |
| Another server, same token and confirmed app id (the server has moved) | Yes |
| Another token or server, another app id | No |
| Server and token both different | No |
| Another token whose app id the server never confirmed (revoked or mistyped, for example) | No |

Content not sent stays there; the console and supervisor log say so once per folder and start.
The records of the current folder never wait for an older one. Older folders are opened
once the server has confirmed the id: by accepting a records or log request under it, or
by answering whoami. Only the first id confirmed in a run counts.

- `start` uses the folder whose mark matches its server and token, including when that
  token is used again, unless it is `joined`; otherwise it makes the next numbered folder.
- Records move into the current spool with new numbers and their own times; new records
  go first. `--spool-keep` and `--spool-max-mb` apply: the newest segments that fit are
  taken over, the rest wait for room. Over the size cap, taken-over records are dropped before those made here.
  Once every record is taken over, the older folder's `mark.json` gets `"joined": true`,
  and nothing new is written there. A folder that had no unsent records is left as it is.
  Images set aside in `undelivered/` stay in the older folder.
- Right before a current records request, `start` asks how far the server is with the
  spool it followed last, if that is an older one with unsent records. The current request
  goes out whatever comes back, and the question is repeated only before the next one. The
  server follows one spool per app, so once it has accepted a current record it can no
  longer be asked: the older records are then taken over without the answer. When a start
  asked and got no answer, the console says that a few of them can be stored twice.
- Older log lines go first, then the current ones, for at most 10 minutes: counted from the
  server's first answer, and anew from when the older folders are opened. Then the current
  lines go, and whenever those are all sent the older ones get another minute, until they
  are sent, too. So the server can hold older lines between current ones. Records never
  wait for log lines.
- An older folder is sent only when `start` can write there (its position in the log, and a
  note in `spool.json` that records are being taken over). Otherwise (another owner, a full or
  read-only disk) nothing from it is sent in this run; the console, the supervisor log and
  a `note` event name the folder and the reason.
- An interrupted takeover resumes at the next start. The server's answer is kept only while
  `start` runs. So records and log lines stored by the server in the last minute before a kill
  or power cut can arrive twice when the next start, with another token, did not finish the
  takeover: it was ended before, or could not read or write the older folder. The
  console does not say so then.
- A folder that another `start` is using is left alone for this run. A folder without a readable
  mark is never used, and its number is not used again. The console names neither of them,
  also when the folder cannot be read at all (no permission).
- The first log batch from a new folder is a reset (see below): the server's position
  is one in another folder's file, which can have the same name. The same goes for a
  start that comes back to a folder after another one has sent in between with the same
  token, also one of another binary (`last-log-folder-….json` tells): both logs continue
  at that folder's own position, and records the server has confirmed are not sent again.
- Give every app a token of its own. When two starts send with one token at the same
  time, the server follows one spool and one log position, so each start finds that its
  own were replaced. The first time a start sends again what the server no longer knows,
  as after a restored backup. When that happens again within 2 minutes, it keeps what
  was confirmed as confirmed, says so in a `note` event (once per run), and its log
  goes on at its own position with batches that are resets; this lasts while the signs
  go on, and a minute longer (2 minutes for the log). So nothing is sent over and over.
  What remains: a few records are stored twice, and when both logs have the same length,
  log lines of up to about 15 seconds after the second start can be missing on the
  server. Some can be missing then, too, when no heartbeats go out for 2 minutes while
  both send log lines.
- The price: a server that is emptied, or goes back to an older copy, twice within
  2 minutes looks the same. Then the second loss is not filled again: neither the
  records the server had confirmed, nor the log lines between its older position and
  the venue's. `start` does not send them later by itself. The log lines stay on the
  venue's disk for `--log-keep` days, as usual. The records do not: confirmed ones are
  deleted from the spool with their segment, as usual, so only those in the newest
  segment, or in one that also holds unconfirmed records, are still there. When the PC
  slept between the two losses, or its clock was set by more than 5 seconds, the second
  one counts as a first one: what the server lacks and the venue still has is sent again.
- When no folder can be made below `--log-dir` (for example because the disk is full),
  the logs of this run go to the state directory. So they do when `<binary>-<hash>/` or
  its `logs*` folder there is a link, or is less protected than `<dir>` itself: made by
  another user, or writable by people who cannot write `<dir>` (Linux and macOS; on
  Windows only a link counts). A disk that cannot say who owns what, such as a USB stick
  with FAT or a network share, is therefore fine. When the state directory is not
  possible either, the logs are kept in memory as with `--no-disk`. `start` says so on
  the console and in the supervisor log, and in a `note` event.
- In the state directory the folders are readable by their owner only. Below a
  `--log-dir` the umask `start` was run with decides who can read the app's log files,
  but only the owner can write there (where the disk can express that); `spool/`,
  `mark.json`, `push-cursor.json` and `in-use.lock` are the owner's alone.
- The log folders of version 0.16.0 and older (`<state dir>/<app id>/`, or the files
  directly in `<dir>`) are left as they are: not read, not sent, not deleted.
  Nothing is taken over from `logs-local/`, or with `--no-disk`.

`anchorbolt where` lists the log folders in the state directory with their app ids.

**Chained position.** Each batch covers a byte range `[start, end)` of one
daily file and names the position it continues from: `prev` = `(file, end)` of
the last batch the server confirmed (the previous day's file and its final
size for the first batch of a new day; `null` if nothing was ever shipped).
The server keeps its own position per app and source — `(file, end)` of the
last batch it appended — in `apps/<id>/logpos.json`, written atomically after
each append, so it survives a serve restart and travels with a backup of the
app's folder (see *Crash safety of the positions* below). A batch is appended
only if the server holds no position yet,
`prev` matches it, or the batch carries `"reset": true`. A batch that ends
exactly at the server's position is the resend of one whose reply was lost: it
is confirmed without being appended again.

**Crash safety of the positions.** An acknowledged request costs one fsync
per data file it appended to; the position files are not fsynced on every
request. Instead the rows carry the position: a record row its `seq` and a tag
of its spool (`"sp"`), the last row of a log batch the batch's `(file, end)`
and line count (`"pos"`). Each position file
(`recpos.json`, `logpos.json`) lists the size of every plain daily file it
covers, and has an fsynced twin (`*.checkpoint.json`) written only for what no
row tells — a new spool or log source, records settled without a row (images,
refused, gone from the venue), a log batch without lines, the first lines past
the [daily log cap](#storage-and-retention) — and every 4 MiB of
rows (lines past that cap count too). On the first request from an app after a start, the server takes the
newer readable copy and reads back the rows appended past it, so after a kill
or a power loss the positions it reports match what the files hold: nothing
acknowledged is lost, and a resend of a request whose reply was lost is not
stored twice. A torn last line (a write cut by a power loss, never
acknowledged) is cut off; a log position counts only when all its batch's
lines are there, a record row only for the spool of the copy, and a file that
cannot be read in full is left as it is and read again on the next start. A
position file written by an older serve (no generation) is taken as the
newest, so running an older serve for a while and coming back loses nothing. Retention checkpoints before and after it compresses
or deletes a plain day, so recovery never has to read a `.lz4`.

**409 = move the cursor.** Any other batch is answered `409` with the server's
position, and the venue moves its cursor there and rebuilds the batch:

- back, when the server lost data — e.g. its data dir was restored from an
  older copy — so the missing lines are sent again;
- forward, when the venue's cursor lagged (it is saved lazily, below) or was
  lost, so nothing is sent twice.

If that position no longer exists on the venue (the file was pruned, or is
shorter than the position), it resends from the start of the oldest file it
still has that is not older than the server's file, marked `reset`. Either
move is written to the supervisor log.

**Write failures are not acknowledged.** The server appends and fsyncs the
batch before it answers; if that fails (disk full, permissions) it replies
`507`, appends nothing and keeps its position, and the venue retries the same
batch. Other replies: `401`/`403` keep the batch and retry once a minute (logged
once per change); a version mismatch (`version_mismatch`, see above), or a
`404` from a server without `/api/v`, keeps the batch too and retries once a
minute; so do other `400`s and `415`
(a proxy in front of the server can send them, and an empty `400` does not
say why; the reply is logged once). A `413` means the batch is too big as
sent: the venue halves its line count and tries again (the count doubles back
with each accepted batch). When a line alone is
refused, the venue asks with a batch without lines whether small requests are
taken right now, and if so sends the line once more. It drops the line only when
it is refused again and is bigger than every request the server took from this
process (logged with its size; the next batch is a reset); otherwise (even the
small request is refused, or one at least as big went through) it keeps the line
and retries once a minute. So a proxy that refuses everything for a while costs no
line. Network errors and other `5xx` retry as before.

**The wire.** Each batch is `POST /api/v/<id>/log`, JSON, and is answered
`{"ok": true, "pos": {...}}` with the protocol fields; the 409 is the error `log_moved`
with `pos`. See [the protocol](PROTOCOL.md#post-apivapplog).

The cursor is flushed lazily (every ~60s + on exit, atomic tmp-then-rename;
a failed save stays pending and is retried) so a constantly-updated pointer
doesn't wear out an SD card. After a crash the cursor can be up to a minute
behind; the server's `409` moves it forward to what was already delivered. A
cursor file that cannot be parsed is reported in the supervisor log, the
venue starts at the end of today's files, and the server's position moves it
back on the first batch.

Crucially, **log push is independent of app health.** While an app hangs, the
supervisor's own "unresponsive / restarting" lines keep flowing to the server —
so a hung app (being handled) is remotely distinguishable from a machine that
went dark.

---

## No-disk mode

`--no-disk` (config `noDisk`) is for venue machines that run a read-only
system image whose writes go to RAM and are switched off by cutting the
power: there, growing files would fill the memory. The venue then
writes no daily log files, no `push-cursor.json` and no `spool/`, and does not
create the log directory. Everything goes through one store in memory with a
byte budget (`--spool-max-mb`, 32 MB by default in this mode; `--spool-keep`
still caps the age of records):

- **Records** sit in a queue under a spool id that is new for each process,
  with the same live-first sending, `from` and resend as the disk spool; what the
  server confirms is freed at once.
- **Logs:** the app gets no `TRUSSC_LOG_FILE`; its stdout and stderr go into
  a pipe that `start` reads (and echoes to its own stdout). The app runs
  with SIGPIPE ignored in this mode, so if `start` dies it keeps running (its
  writes fail instead). App output and the
  supervisor log are kept as two in-memory files per process,
  `app-mem-<id>.log` and `anchorbolt-mem-<id>.log`, in 64 KiB blocks. Their
  byte offsets feed the log channel unchanged: batches still carry
  (file, start, end) and `prev`. The first batch of each process asks for a
  reset (it continues nothing the server holds); blocks the server has
  confirmed are freed.
- **Over the budget** the oldest piece goes first — a record, or a block of
  either log, delivered or not. What is dropped unsent is reported on the
  console and in the supervisor log (so it reaches the server), at most once
  a minute: `[records] memory buffer over its cap ...: dropped N records the
  fleet server has not taken (seq a..b, ...)` and `[log] memory buffer over
  its cap ...: dropped N lines (B bytes) of the app log ...`. The log
  shipper skips past dropped bytes; `from` tells the server the dropped
  records are gone, so its position stays whole.

What the server has not received when the power goes is lost. Without a
server nothing is kept: the app keeps its console, and supervisor events go
to stdout. `--log-dir` / `--log-keep` are refused at startup with this mode,
as is `--spool-max-mb 0`. What `start` still writes:

| File | When |
|---|---|
| `<state dir>/<binary>-<hash>/supervisor.lock` (the pid, a few bytes) | once per start |
| `<state dir>/<binary>-<hash>/refusals.json` (a few hundred bytes) | once per start |
| `<temp dir>/anchorbolt-port-<port>.lock` (empty) | once per start, per MCP port tried |
| `<state dir>/<binary>-<hash>/anchorbolt.token.json` (~300 bytes) | only when the paired identity changes; on an image that forgets everything at power-off, a start with `--token` / `tokenFile` writes it at each boot |
| `<binary>.prev`, the build in the project dir (`git pull`, `trusscli build`); a rollback copies `<binary>.prev` back (Windows: the binary it replaces stays as `<binary>.old`) | only when an operator runs a remote update or rollback (unchanged by this mode; `--deny-update` turns them off) |

`start`'s own stdout and stderr go wherever its service manager puts them:
the systemd journal keeps them on disk if `/var/log/journal` exists
(`Storage=volatile` in `journald.conf` keeps it in memory). Files the app
writes itself are its own business.

---

## The fleet server (`serve`)

`serve` is a headless TrussC app hosting an HTTP server (via the vendored
httplib) on one port. It answers:

- **Ingest** (from venues): `POST /api/v/<id>/records` (heartbeats, events,
  thumbnails, status images, framed; see record delivery) and `POST
  /api/v/<id>/log` (log lines). All record kinds go through one ingest
  function: correct the time, write, acknowledge, move the alive time, decide
  on notifications. Pairing and token lookup are `POST /api/v/pair` and
  `/api/v/whoami`. The whole venue wire: [the protocol](PROTOCOL.md).
- **Read** (for the dashboard): `GET /api/apps`, `/api/thumb/<id>`,
  `/api/image/<id>/<name>`, `/api/history/<id>` (heartbeat series),
  `/api/log/<id>?after=<seq>`, `/api/alert/<id>?after=<seq>`, `/api/tenant`
  (the serve-wide description); for a day from the past see
  [reading past days](#reading-past-days). Per app, `/api/apps` also gives
  `thumbAgeSec`, seconds since the newest thumbnail (a duplicate frame of a
  static screen counts; absent before the first), and `thumbEverySec`, the
  median of the last five gaps between thumbnails this serve received
  (absent until two arrived), so a late thumbnail can be told from a slow
  `--thumb-interval`. Both use record times on the server's clock (corrected
  for the venue's) and only the main thumbnail, not the named images.
  `settled: {from, gone, omitted, ranges}` counts the record numbers settled without a
  record since serve started (dropped by the venue, declared unused, and images too
  large for the path) and the
  separate ranges of numbers held now: many ranges mean records the venue could
  not deliver ([ranges](PROTOCOL.md#separate-ranges), at most 4,096 per app).
  Absent while the counts are 0 and there is one range. The page does not show
  it.
- **Command channel** (from venues): `POST /api/v/<id>/control` (the poll that
  fetches commands and returns results) and `POST /api/v/<id>/live` (live
  frames, framed); see the command channel.
- **Command bridge**: `POST /api/command/<id>` queues a command for the app
  and blocks on its result; `POST /api/input/<id>` queues live-view input and
  returns at once.
- **The dashboard** at `/` — one HTML page, its CSS, script and icon, all from
  this server and nothing from anywhere else. The files are in
  `server/dashboard/` (`index.html`, `dashboard.css`, `dashboard.js`,
  `favicon.svg`, `apple-touch-icon.png`, and `notify-help.html` /
  `notify-help.css` for the webhook guide at `/help/notify`); the build embeds them in the binary
  (`server/embed-dashboard.cmake`), so `anchorbolt-server` still needs no files
  beside it. The CSS, JS and icon are served at `/assets/<name>.<hash>.<ext>`, the
  hash being the first 16 hex digits of the file's SHA-256: a browser may keep
  them for a year (`Cache-Control: immutable`), and a new build names new
  ones. The icon is shared by every HTML page, including OAuth and OIDC, and so
  is `apple-touch-icon.png` (180x180, opaque), which iOS puts on the home screen.
  The dashboard and guide themselves are `no-cache`. A wrong or unknown asset
  name is 404. None of these need a login: the page shows its own login when the API
  answers 401. After an upgrade, a page loaded just before the restart may ask
  for assets the new binary no longer has (404); a reload fixes it.

**Headers.** The dashboard and the webhook guide are served with this
Content-Security-Policy:

```
default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' blob: data:;
connect-src 'self'; worker-src 'self'; frame-ancestors 'none'; base-uri 'none';
form-action 'self'; require-trusted-types-for 'script'
```

No inline script or style is allowed, and the files have none: no `<script>`
or `<style>` block, no `style="..."` attribute, no `on...=` handler (the
script's `el.style.x = ...` assignments are allowed). Trusted Types are
required, so no string ever reaches `innerHTML` or another HTML sink: the
script builds its DOM with DOM calls, and a card's markup is a `<template>`
in `index.html`. Images are `blob:` for live frames and `data:` for an image
a tool call returns in the tool console (the Screenshot button downloads a
`data:` URL through a download link, which `img-src` does not govern); live
frames come over `fetch()` from this server (`connect-src 'self'`). With the
policy come `Cross-Origin-Opener-Policy: same-origin`, `Referrer-Policy:
no-referrer` and `X-Frame-Options: DENY`. Every other reply (JSON, the live
stream, downloads, the CSS, JS and SVG icon, errors) gets `default-src 'none';
frame-ancestors 'none'`; a JPEG image (`image/jpeg`) gets
`default-src 'none'; img-src 'self';
style-src 'unsafe-inline'; frame-ancestors 'none'`, so that the browser's own
viewer, which styles itself inline, works when one is opened in a tab of its
own (a JPEG carries no script or style). Every reply has
`X-Content-Type-Options: nosniff`. Every reply under `/api/` and from `/mcp`
(JSON, text, images, downloads, the live stream, errors) has `Cache-Control:
no-store`, so no browser or proxy keeps call arguments, logs or tokens. The OAuth pages have their own policy, with
a nonce (see "Connecting over OAuth"). `scripts/dev/dashboard-smoke.sh` checks the headers and
clicks through the page in headless Chrome, which must report no violation.

The dashboard shows the **wall** (a live thumbnail per app, green/red,
grouped into tabs) and, on click, the **detail view**: a bigger live thumbnail,
fps / CPU / memory / custom graphs, custom image streams, the event list, and a
severity-colored searchable log panel.

**CPU %.** The health poll asks `tc_get_health` with `threads: true`, and
`start` turns the CPU time in two consecutive replies (`cpuSeconds` for the
process, `threadCpuSeconds` per thread) into two values under heartbeat `venue`:
`cpuPercent`, the whole process (100 = one busy core, so a multi-threaded app
can read 300), and `cpuThreadMaxPercent`, the busiest thread among those in
both replies (at most 100). The time between replies comes from the venue's
monotonic clock; the first reply of a run, and one after the counter went
backwards or the pid changed, gives nothing. No extra poll, and the raw
per-thread list never leaves the venue machine (`cpuSeconds` itself is
forwarded under `app` like the rest of the reply). The detail view shows `CPU 135 %` after
the fps and a **CPU (%)** graph under the fps one: the process as the line, the
busiest thread as a faint line, a guide at 100. On Windows `start` does not
ask for `threads`, so there is no `cpuThreadMaxPercent` and no faint line:
TrussC lists an app's threads there from a system-wide snapshot on the app's
main thread, which measured 40-60 ms per call. Apps built with a TrussC whose
`tc_get_health` does not report `cpuSeconds` send neither value and get
neither. `anchorbolt cpu-selftest` (not in the help) checks the arithmetic.

**Incident badges:** every app event (`restart` / `up` / `down` / `update` /
`stop` / `alert`) lands in the detail view's event list; incidents
(`restart` / `down` / `alert`) also light a red badge on the wall card until an
operator clicks Clear — so "osaka restarted 3 times overnight" is visible the
next morning without opening anything.

---

## Storage and retention

Storage is **DB-free by design**, under `--data` (default `./anchorbolt-data`),
split by one question — *would a human have to redo work if this were
deleted?*:

```
anchorbolt-data/
├── config/                  # human-set — cleanup keeps this
│   ├── apps.json            #   {app-id: {token: <sha256>, group, hidden}} — the one roster
│   ├── operators.json       #   operator accounts (id, role, hash, scope)
│   ├── shares.json          #   share links
│   └── notify.json          #   fleet-wide notifications (the Notify tab)
├── state/                   # machine-made; keep e2e/ and include it in backups
│   ├── sessions.json  codes.json  approvals.json  apps-health.json
│   ├── oauth.json           #   connected AI clients (token hashes)
│   ├── e2e/chain.json        #   tenant public-key history; never regenerated
│   └── approval-decisions/
├── *.lock                   # operators, sessions, codes, shares, apps: empty, they stay
└── apps/<id>/               # per-app content — delete per client
    ├── heartbeat-*.jsonl  log-*.jsonl  alert-*.jsonl   # older days: *.jsonl.lz4
    ├── recpos.json  logpos.json   # what the server holds (records / logs)
    ├── *.checkpoint.json    #   their fsynced copies (see crash safety)
    ├── thumbs/              # timestamp-named JPEGs — the directory *is* the index
    └── images/<name>/       # custom statusImage streams
```

- **`config/`** is everything a human set up — app tokens / groups, operators,
  share links, notification settings. Cleanup never touches it; copy `config/`
  and `state/e2e/` to move a server.
- **`state/e2e/`** does not regenerate: keep it and include it in backups.
  It holds the tenant id and the accepted public-key history. Do not use
  `rm -rf state/` on a server with an E2E chain.
- **The rest of `state/`** regenerates itself — sessions, login codes, the approval queue,
  the health cache, the connected AI clients. Deleting those files (with
  serve stopped) logs everyone out, drops the approvals and disconnects the AI
  clients. An AI client learns of it the next time it uses the
  server and registers again when you sign in. If its sign-in page says that the
  server does not know the app, sign out in the client first (Claude Code:
  `claude mcp logout <name>`).
  A new sign-in or code is not flushed to disk before the answer; a save that
  removes one is. A `sessions.json` or `codes.json` that holds no JSON object
  when serve starts is moved aside (`.unreadable`), and people sign in again.
  So after a power cut the newest sign-ins and codes can be missing: sign in
  again, or make a new code. On a file system mounted so that a file that was
  not flushed can show older blocks (ext4 with `data=writeback`), these two
  files can hold older content after a power cut; keep the data directory on
  one with ext4's default, `data=ordered`, or an equivalent.
  Flushing a removal includes its directory. When that fails, the removal is
  answered as failed although it is already in effect; serve tries the flush
  again about every 10 seconds and at startup. A new token is given out with
  a warning if its directory flush fails. A file system that cannot flush
  directories is taken as it is.
- **`apps/<id>/`** is the big per-client content. When a job ends, delete that
  one directory. Heartbeat and event rows carry the record's `seq`; their
  `at`, the daily file they are in and the JPEG names use the record's
  corrected time (see record delivery). Because a backlog arrives after the
  newest records, rows within a file are in arrival order, not time order.
  Files written by earlier versions (no `seq`) read the same.

Data directories with the registry files at the top level (from before
AnchorBolt 0.8.1, or written only by `token` commands up to 0.15.0) must be
started once with `anchorbolt-server` 0.15.0 before using this version. It is
the last release that migrates them. This version refuses flat registry
files and app files in `config/` without changing the directory.
It also refuses one whose migration did not finish (`config/migrating` is
there), and a registry in `config/` that is not a file or a link to one (a
broken link, a directory); a missing registry is normal.

If `config/apps.json` exists but cannot be read as a JSON object, `serve`
does not start and names the file; a missing file is normal on first start. If the roster becomes
unreadable while running, `serve` keeps using the roster already in memory.
While the file cannot be read, changes to it, including revoking a token, do
not take effect, and after two minutes `serve` refuses venue requests (500)
until it can read the file. `serve` reads the file again when it was changed:
on Linux and macOS that includes a change of permissions or owner; on Windows
only a new size or modification time counts.

At installation scale (a few MB/day/app) a file scan answers "the errors around
2am last night" at ripgrep speed, and append-only files are crash-proof,
migration-free, and readable with `less` when everything else is broken.

**Ingest limits** (per app, from venues): thumbnails and status images over
4 MiB are refused, an app may hold at most 32 named status images, and each
endpoint has its own limit on the request body (413; the venue endpoints' are
in [PROTOCOL.md](PROTOCOL.md#limits)). The dashboard's POST endpoints that take
no body (log out, leave a share link, login code, clear events) refuse a
`Content-Length` above 0 (400); an empty or chunked body there is treated as no
body and is not read. A refused record is logged; refused
request bodies are logged at most once a minute per status, with a count. JSON
endpoints (`/mcp`, the dashboard API, and the venues' log and control requests)
require `Content-Type: application/json`; `anchorbolt start` already sends it.

**Daily log cap.** `serve --max-log-mb-per-day <n>` (0–100000, default 0 = no
cap; 1 MB = 1,048,576 bytes) covers only the log, and only when it is given:
heartbeats, events and images are not counted or limited by it. It limits the
log stored per app and day, the same for every app. What counts is the size of
the day's `log-<day>.jsonl`: the stored JSON rows of the app and the supervisor,
before compression. The day is the server's local date when the lines arrive, so
a backlog sent after the venue was offline counts on the day it arrives, and the
new day starts at the server's local midnight.

- Lines are stored up to the last one that fits. After that no line of that
  source is stored for the rest of the day, also not a shorter one, so the
  stored log has one end and no gaps. The supervisor's lines have 1 MB more, so
  restarts stay visible when the app fills the day.
- The venue gets the same answer and does not send the lines again
  ([protocol](PROTOCOL.md#post-apivapplog)). They are left in the venue's log
  files for `--log-keep` days; with `--no-disk` they are kept nowhere. There is
  no command to fetch them. The cap does not reduce what the venue sends.
- In the stored log, a row of source `sup` that starts with `[server]` and has
  a `cap` object marks where a source stopped (`kind: "reached"`). When the day
  is over, its last row has the totals (`"total"`: lines, bytes, from, to),
  written with the next day's first batch or by the hourly pass. Read `cap`,
  not the text: an app can write the same text, but not `cap`. The MCP
  `search_logs` and `tail_logs` and the `logs.txt` of the log download tag these
  rows `[server]`; a venue's line is always `[app]` or `[sup]`. Only the tag
  directly after the time is the server's: whatever follows is the line's text.
  Each stored row is one line there: line breaks and control characters in its
  text (all but the tab) become spaces, and so do direction marks and zero-width
  characters (the ones `get_events` removes). The stored rows are not changed.
- One `alert` event per app and day says that the cap was reached; it counts on
  the badge and is notified. It names the end of the day in the server's time
  zone, for example `not stored until 00:00 UTC`: by the zone's short name
  (`JST`) where the system has one, else by the offset (`UTC+05:30`; always so
  on Windows).
- `/api/apps` has `log` per app: `day`, `bytes` and `limitBytes` (0 = no cap)
  for today, `full`, `since` (unix time) and `sinceText` (the same as a server
  time, `"14:24 JST"`) while lines are not being stored,
  `notStored` (`lines`, `bytes`, `from`, `to`) once some were not, `resetsAt`
  (the next local midnight) and `resetsText` (as the alert names it, `"00:00
  JST"`), and `venueKeeps` (false for a `--no-disk` venue;
  taken from the name of the log file the venue sends, so it tells the kind of
  log, not that the lines are still there: the venue deletes old ones by
  `--log-keep`).
  `/api/log/<id>?date=` has `notStored` for that day, and `/api/logdays/<id>`
  has the server's date as `today`. The MCP `list_apps` gives the same `log`
  when there is a cap.
- On the dashboard an app at its cap has a **Log limit** lamp on its wall card
  and a row in *Not ok* (it is then not counted as ok). In its detail view a
  notice above the log says since when and until when new lines are not stored,
  and how many are missing. The log panel shows `today 12.4 / 50 MB` for every
  app while there is a cap, and a past day says how much of it was not stored.
- The counts are kept in `logpos.json` (`day`), so a restart of serve goes on
  with them; the size is read from the file. Started with a larger cap, or
  without one, serve stores lines again the same day and a row says so
  (`"again"`); with a smaller one nothing already stored is removed. An older
  serve on the same directory ignores `day` and drops it: back on this version
  the same day, the count of lines not stored starts over, and an app that
  reaches the cap again gets a second marker row and a second alert. A server
  clock that goes back across midnight, or another time zone after a restart,
  can also give a second marker row and alert, and a `"total"` row in the middle
  of the later day. After a power loss some lines can be counted twice as not
  stored.

**Clearing today's stored log.** `POST /api/log/<id>/clear` with
`{"day": "YYYY-MM-DD"}` deletes the log stored today for one app, so that an app
at its daily cap has room again before midnight, for example after it was fixed.
It needs the operator role and a dashboard session, and the app must be in the
operator's scope; viewers and share links are refused. It is accepted also for
an app that is not at its cap. It cannot be undone.

- Only today's `log-<day>.jsonl` and the live log go. Past days, events and
  images stay, and so do the venue's own log files. The venue's position is
  kept: it does not send the deleted lines again, and its next lines are stored.
- `GET /api/log/<id>/clear` (operator) changes nothing and says what would go:
  `day`, `bytes`, `lines`, and `download` (true when
  `/api/logdownload/<id>?range=today` has today's log). `day` goes back in the
  `POST`. When the server's date has changed meanwhile, the answer is 409 with
  `{"ok": false, "error": "day_changed", "day": <today>}` and nothing is deleted.
- The `POST` answers `ok`, `day`, `cleared`, `bytes` (the size of the day's
  file) and `lines` (the venue's lines in it). With no line stored today
  and the app not closed, `cleared` is false and nothing changes, so the second
  of two clears at the same moment does nothing. An app closed by a first line
  that did not fit has 0 `lines` and is opened again.
- On the dashboard an operator finds **Clear today's log** next to the notice of
  an app at its cap, and only there. It asks first: what will be deleted (the
  numbers of the `GET`), that this cannot be undone, and a link that downloads
  today's log (the `today` zip, with the day's images). Nothing is deleted
  before **Delete**. The approval of an AI client's request has the same link, for
  whoever can decide it. An open live log starts over when today's log is cleared,
  whoever did it.
- The new day file starts with a server row (`cap.kind: "clear"`) that says who
  cleared and how much, and a `log-clear` event says the same. The event stays in
  the event file; it does not count on the badge and is notified like other events.
- Lines that arrive meanwhile are stored either before the clear, and go with it,
  or after it. The lines already counted in `notStored` stay counted. An app that
  fills the day again is closed again, with a new marker row and without a second
  alert that day.
- A crash or power loss leaves either the old file or the new one; the position
  is kept in both cases.
- AI clients have it as the MCP tool `clear_today_log`, through the
  [approval queue](#approval-queue). It acts on the day it was asked: approved
  after midnight, it deletes nothing. It sends nothing to the venue, so
  `--allow-commands` and the venue's `--deny-*` do not limit it.

**Retention** is serve-wide, not per app. `--keep-days` (default 90) is the
fallback for `--keep-log-days` (log JSONL), `--keep-heartbeat-days` (heartbeat
JSONL), `--keep-event-days` (alert JSONL), and `--keep-image-days` (thumbnails,
status images, and `other/<kind>/` records). Each accepts 0–36500 days; 0 means
no age cutoff for that kind. The server prunes at startup and hourly. Whole
JSONL day files are dropped when their date is before the local date of
now minus N × 24 hours, so N days keeps about N days of records. Day files
are removed whole, so up to one more day of records can still be there.
Images use second-precision timestamp cutoffs. Thumbnails and status images
also thin to the first shot per hour outside `--thumb-full-hours` (default 24,
0–8760 hours; 0 thins everything older than now). Shots within that window
stay complete until their image cutoff. This is **independent of
the venue-side `--log-keep`** — deletions never propagate in either
direction, and the server typically keeps things *longer* than the venue machine (its
whole reason to exist is after-the-fact investigation). All pruning of stored
files is filename string math; no mtime, no parsing. `state/approvals.json`
holds a status line per approval (who asked for which tool on which app, when,
the decision, whether the call went well), never its arguments or result.
Counted from the end of the approval window (`expires`), an approved entry's
line goes after `--keep-days`, a denied or expired one's after 24 h whatever
`--keep-days` says (so a client polling `get_approval` still reads the outcome).

Every row is kept, but a daily JSONL file that lies wholly more than 24 h in the
past (so not today's or yesterday's) is stored compressed as `<name>.jsonl.lz4`
— standard LZ4 frames, readable with `lz4cat` (a heartbeat day shrinks about
7x). A row resent later into such a day goes to a plain `<name>.jsonl` beside
it; the next hourly pass appends it to the `.lz4` as one more frame. Compressing
takes a few MB of memory however large the day is, and disk space for the new
`.lz4` beside the old file until it has replaced it. The
dashboard, the MCP tools and the export read both forms; for a backup or a
manual look, `lz4cat heartbeat-<day>.jsonl.lz4` (plus the plain file, if any)
gives the day.

<a id="reading-past-days"></a>**Reading past days.** `GET /api/days/<id>` says which days an app has, and the
`?date=YYYY-MM-DD` of the other read routes returns one of them. A day is a date
of the server's local time, as in the file names. Every role and share links
can read all the days that are left of the apps they see; an app outside the
scope is 404. A date that is not in the calendar (`2026-02-30`) or not in this
form is `400 bad date`; a date without records is an empty answer, not an error.
Answers are `no-store` like the rest of `/api/`: late records can still be
added to an old day.

```json
GET /api/days/lobby
{"today": "2027-01-02", "zone": "UTC",
 "keepDays": {"heartbeat": 400, "event": 400, "log": 100, "image": 100},
 "heartbeat": ["2027-01-02", "2027-01-01"], "event": ["2026-12-30"],
 "log": ["2027-01-02"], "image": ["2027-01-02"]}

GET /api/alert/lobby?date=2026-12-30
{"date": "2026-12-30", "zone": "UTC", "total": 1, "truncated": false,
 "alerts": [{"at": "2026-12-30T01:00:03", "event": "restart", "text": "..."}]}
```

- `/api/days/<id>`: the days per kind, newest first, from the file names alone.
  `image` is the days with thumbnails (status images are not counted).
  `keepDays` is the retention above as this server runs it (0 = no age cutoff),
  so a day past it can be told from a day without records. `zone` is today's
  time zone, written as in the log cap's texts. Each kind lists its newest 4,000 days;
  with more there is `"truncated": true`.
- `/api/alert/<id>?date=`: that day's events from disk, in time order, with
  `at`, `event`, `text` and, when stored, `origin`. Today is read from disk too,
  so events from before a restart of serve or a Clear are in it. At most
  1,000 events and 2 MiB: over that the oldest notes are left out first, then the
  oldest of the other events. `total` counts all of them. `zone` is the zone
  of that day at noon.
- `/api/history/<id>?date=`: that day's heartbeats as an array, evenly thinned
  to at most 1,200 rows (at one every 3 s, about one per 75 s) and 8 MiB, the last one
  always included.
- `/api/log/<id>?date=` (the newest 8,000 lines, at most 8 MiB; `truncated` when
  older ones were left out) and `/api/thumbtimes/<id>?date=`
  (the times of the thumbnails; each one is `/api/thumb/<id>?ts=`).
- `/api/logdays/<id>` lists the days of the log only.
- `/api/alert`, `/api/history` and `/api/log` with a `date` read the day from disk
  line by line and hold only what the answer needs, so a day with a million
  events takes time, not memory. Two such reads run at once in one server; eight more
  wait for their turn, in order, for up to 10 s. Beyond that the answer is
  `503` with `Retry-After: 5`. Requests without a `date` (the live views) are not
  counted and do not wait.
- One reader has at most one of these reads running and four waiting, so that it
  cannot keep the others out. A reader is an operator, in all their sessions and
  browsers, or a share link, whoever opened it. In open mode nobody signs in, and
  only the limits for all apply.
- The MCP tools that read stored days (`search_logs`, `tail_logs`, `get_events`,
  `get_health_history`) have places of their own: two running and six waiting, one
  and three for a reader; beyond that the tool answers with an error that says to
  try again. One answer has at most 4 MB.
- Downloads (`/api/logdownload/<id>`) have places of their own too: four running
  and two waiting, one and one for a reader, `503` beyond. A download is made while
  it is sent, keeps its place until it ends, and has no size in front; if the log is
  cleared or pruned meanwhile, it breaks off.

---

## The command channel (HTTP)

The interactive features — Restart / Update buttons, live view, remote control,
the AI passthrough — need the server to *talk to* an app, not just receive from
it. The venue side dials out over the same HTTP(S) URL it pushes to (NAT- and
proxy-friendly: no inbound port at the venue, no second port on the server,
`https_proxy` honored) and asks for its commands:

- **Control poll.** `anchorbolt start` posts `POST /api/v/<id>/control` every
  **3 s**, and every **0.5 s** for 30 s after it received a command, while it
  streams live, and while the server asks for it (`pollMs` in the reply: the
  server says 0.5 s while an operator has that app's detail view open). The
  poll runs on its own thread with its own connection, apart from the record
  and log sender and from the supervision loop, so a backlog, a slow server or
  a hung app never delays a command, and the poll goes on through the restart
  pause.
- **Long poll.** The server also takes the poll as a long poll: a request with
  `waitSec` is held, up to 25 s, until there is a command, a browser starts to
  watch, or a later request of the same app arrives (rules:
  [held polls](PROTOCOL.md#held-polls)). A command then reaches the venue
  after one trip instead of at its next poll. `start` does not ask for it yet.
- **Commands ride the reply.** The reply carries the commands queued for this
  venue (`{"cmds": [{id, action, ...}], "live", "pollMs", "want"}` and the protocol fields;
  `want` holds what else the server asks of the venue, such as the remote
  desktop report). The server builds each command from the fields its action
  takes (see [the protocol](PROTOCOL.md#post-apivappcontrol)), never from the
  dashboard's or the MCP request as it came. Commands that
  ask the app (tool calls, live input) run one at a time in arrival order on
  one runner thread (a tool call can wait 10 s on the app, live input 2 s; the
  poll goes on meanwhile); restart, reboot, update and rollback run on another
  at once, so a hung app never holds them up. Live input that is a few seconds
  old, or queued while input is failing, is dropped. Command ids carry a per-process
  server epoch, so they never repeat across serve restarts.
- **Acknowledge, resend, run once.** The next request names the ids it received
  (`ack`); the server resends a command in every reply until it sees the ack or
  the result. The venue drops a repeat by id. Each `start` process sends a
  random **run** id: the server never hands a command delivered to one run to
  another, so a `start` that restarted (crash, reboot) never runs a command
  twice. A caller still waiting on such a command is told the venue restarted
  before answering. For `reboot`, every request carries the machine's uptime:
  the machine rebooted if it has been up for less time than has passed since
  the server handed the reboot over (two monotonic clocks, so a wall-clock
  step on a board without an RTC cannot flip the verdict). None of this needs
  the venue's disk, so it holds in no-disk mode too. On exit the venue's last
  request says `closing`: it carries the result of the command in progress
  and is handed nothing new.
- **Results go back at once.** A finished command's result rides the next
  control request, sent right away (it is also the acknowledgement).
  `POST /api/command/<id>` and the fleet MCP tools block on it: 20 s by
  default, 45 s for reboot, which the venue answers once it has stopped the
  app and run the reboot command. A real reboot often takes longer: the
  caller is then told so, and the outcome (the venue's late answer, or the
  verdict when it comes back, within 10 min) is recorded as an event for the
  app, in the serve log and, for an approved reboot, as the approval's result.
  A venue with no held poll that has not polled for 10 s is "not connected": a
  command fails at once instead of waiting. `/api/apps` says how an app is
  reached in `control` (`held`, `polling`, `gone`).
- **Which commands a server sends.** `serve --allow-commands <groups>` limits
  them: `restart`, `live` (live view), `update` (update + roll back), `call`
  (the app's own MCP tools: tool console, remote control, `app_call`,
  `app_list_tools`) and `reboot`; default all. Every command passes one
  function on its way to the venue, which refuses an action outside the list
  with `'<group>' commands are not available on this server (...)` — the HTTP
  API, the dashboard, the fleet MCP tools and the approval queue all go
  through it. `/api/me` reports the allowed groups (`commands`) so the
  dashboard hides the other controls, and the fleet MCP tool descriptions say
  when a tool is not available. `--allow-commands restart` (no live) suits a
  server on a shared hosting box, or one that mostly monitors. Tool console
  calls and their results pass through the server in plaintext and are not
  written to its disk (see "Where tool calls go" under Fleet MCP).
- **Which commands a venue refuses.** `anchorbolt start` has its own options
  (config keys in brackets). They are set on the venue machine and hold whatever
  server the venue talks to and whoever asks; without them the venue takes
  every command:

  | command | `serve --allow-commands` group | `start` option that refuses it |
  |---|---|---|
  | Restart, `restart_app` | `restart` | `--deny-restart` (`denyRestart`) |
  | tool console, Screenshot button, mouse and keys of the live view, `app_call` | `call` | `--deny-call` (`denyCall`) |
  | the app's tool list, `app_list_tools` | `call` | none: it only names the tools |
  | Update, Roll back | `update` | `--deny-update` (`denyUpdate`) |
  | Reboot machine, `reboot_machine` | `reboot` | `--deny-reboot` (`denyReboot`) |
  | live view (the picture) | `live` | `--no-screenshots` (`noScreenshots`), with every other image |

  `--monitor-only` (`monitorOnly`) is `--deny-call --deny-restart --deny-update
  --deny-reboot` in one; the venue still sends health, logs, events and images.
  A refused command is answered `blocked by supervisor: this app was started
  with --deny-...` (or `--monitor-only`), and the supervisor log has a line for it (one per group
  every 10 minutes at most). An update, a rollback and a reboot stop or restart
  the app too, so `--deny-restart` alone does not keep it running through
  those; the supervisor's own restarts (exit, hang) are never affected, also
  when a tool called without `--deny-call` made the app exit. Monitoring goes on as
  usual. What the server can still ask for while calls are refused, also under
  `--monitor-only`:

  | request | what the server chooses | option that stops it |
  |---|---|---|
  | live view (the picture) | that it runs, the mode, the largest width, and the point the crop follows, as numbers the venue clamps | `--no-screenshots` |
  | the app's tool list | nothing | none |
  | the remote desktop report (tools found and their IDs) | that it is sent (`serve --remote-desktop-links`) | `--no-disk` (no scan) |
  | the log from an earlier position | the position, within the log files kept | none |

  These options are set by whoever sets the machine up, on the command line (what
  differs from machine to machine) or in `anchorbolt.json` (what belongs to the app);
  both count, and one of them is enough. A remote restart, update and rollback start
  the app again under the same `start`, whose options stay in effect.

  - An option on the command line (`--deny-*`, `--monitor-only`, `--no-screenshots`)
    is in effect only for the `start` that was given it: after the next reboot, remote
    or by the power switch, the app runs with whatever starts it then. To keep it
    across reboots, write its key in `anchorbolt.json`.
  - A key in `anchorbolt.json` holds only as far as the people who can change that
    file leave it there. When the file is in the app's repository, that is everyone
    who can push to it: a remote `update` brings their version. The file of the `-p`
    folder also brings the `update` steps, the `notify` targets and `tokenFile`, so it is
    trusted like the app's own source.
  - A venue that should not be rebooted remotely sets `--deny-reboot` (`denyReboot`).
    It counts for the `start` it was given to. With several apps on one machine, a
    reboot can still arrive through the `start` of another app, which may even belong
    to another fleet server, and it reboots them all. To keep a machine from being
    rebooted remotely, set it for every app on that machine, or take the right to
    reboot away from the user in the operating system.

  An autostart entry runs `start -p <path>` and nothing else, so it carries the
  settings of the `anchorbolt.json` that `-p` leads to, not those of a command
  line. When an entry for the app exists and that file lacks a refusal in effect (or
  `noScreenshots`), every `start` says so when it starts: which settings, and the key and
  file that keep them. The same for an entry changed by hand, and for one whose file
  `start` could not load. These lines are information: no command is refused because
  of them. Only entries in the form `anchorbolt setup-autostart` writes are read; other
  ways to start at boot (a system unit, cron, Task Scheduler) are not looked at.

  *The record.* Each `start` writes the refusals in effect to
  `<state dir>/<binary>-<hash>/refusals.json` (owner-only, also with `--no-disk`;
  kept when `start` ends):

  | field | content |
  |---|---|
  | `format` | `1` |
  | `app`, `written` | the app's path, Unix seconds |
  | `settings` | per setting that is on (`denyCall`, `denyRestart`, `denyUpdate`, `denyReboot`, `monitorOnly`, `noScreenshots`): `{commandLine, config}`, what set it |
  | `config` | the config file it read (empty = none) |

  A `start` that refuses less than the record of the last one says so once, in its
  log and as a `note` event on the dashboard: what is not refused any more, what
  had set it, and the key and file that keep it. It then goes on and writes its own
  record. Without a record (the first start, or an image that forgets its disk)
  there is nothing to compare; one that cannot be read is replaced, with a log line.
  A `start` that ends before it would launch the app (no app, no pairing, no free
  port) writes no record. Nothing else is decided by it.

  The heartbeat says what is refused, so the dashboard leaves those controls
  out (the Screenshot button then downloads the newest stored thumbnail), the
  fleet MCP tools `app_call`, `restart_app` and `reboot_machine` answer
  `refused by the venue` without queueing an approval, and an approval already
  waiting ends as denied by the venue (one approved in the same moment runs into
  the venue's own refusal, and that is its result).
- **Remote restart interval.** A venue takes a remote `restart` at most once
  per 60 s; a second one inside the window is refused with how long ago the
  last one was requested. During an update a restart ends the update (see
  *Remote update*). The supervisor's own restarts (exit, hang) are not
  counted.

Delivery takes up to one poll: at most 3 s for an idle venue (plus the round
trip), at most 0.5 s while busy or watched.

**Connections.** Venues and browsers keep their HTTP connections, and serve
holds a worker thread on a kept connection until it has been idle for the
keep-alive timeout (1 s). Traffic that comes every few seconds (records, logs,
thumbnails, idle control polls, the dashboard's 3 s refresh) would only hold
workers without reusing the connection, so serve decides per reply: live
frames, the dashboard's live poll, `/view` and live-view input, and control
polls in a fast phase (live frames from that app within the last 2 s, a
command handed over within 30 s, or the reply asks for fast polls) keep their
connection; every other reply, and every reply to a held poll, says
`Connection: close` (a live stream too: its worker is free once it ends). It
is the server's reply that decides, so this holds for any venue version.

**Worker threads.** serve answers HTTP on a pool of worker threads:
`--threads` (default 8, the same on any machine) are kept running, and under
load the pool grows to four times that, plus 32 for live streams; the extra
threads exit once idle. A dashboard command holds a worker while it waits for
the venue (up to 20 s), and so does an idle keep-alive connection (up to 1 s).
An open live stream holds one for as long as it is open; there are at most 32
(see live view), and the pool's extra 32 keep them from taking the workers
everything else had. A held control poll holds a worker too: the pool gets one
more while a connection holds a poll (it closes with the reply, so requests of
any other kind never use these), up to `--max-held-polls` (default 256, so at
most 4 × 8 + 32 + 256 = 320 workers; 0 holds none). There is one held poll per app; past the
limit a poll is answered at once and the venue polls at its interval. A held
poll looks once a second whether its connection is still there, and `serve`
releases all of them first when it stops. The open-file limit is raised to fit
the workers and the queue; where the system does not allow it, fewer polls are
held before the queue gets shorter. A task limit on Linux (systemd `TasksMax=`,
a container's pids limit) lowers the number too: at start serve holds only as
many as the tasks still free leave room for beside the pool and its other
threads. The startup log says when fewer are held than asked for.
Replies are sent with `TCP_NODELAY`, so a reply in two parts (headers, then a thumbnail) does not wait for the client's delayed ACK,
and with `TCP_NOTSENT_LOWAT` 64 KB (Linux, macOS), so a write waits while more
than that is still unsent instead of the kernel taking megabytes ahead: a slow
live stream gets fewer frames instead of old ones (data in flight is not
limited, so downloads keep their speed).
The listen backlog follows the pool, its held polls and its queue (448 by
default), subject to the kernel's own limit.

**Versions.** The control poll and the live frames carry the venue's protocol
range and AnchorBolt version like every request (the frames in their batch
header).
Before 0.10.0 the commands ran over a WebSocket hub
on a second port; that is gone. The old options (`start --ws-url`,
`--ws-port`, config `wsUrl` / `wsPort`, `serve --ws-port`) are accepted with
a warning and ignored.

---

## Remote update

The dashboard's **Update** button (operators, allowed by default) runs a
pipeline on the venue machine — by default `git pull --ff-only` →
`trusscli update` → `trusscli build --release --yes`, overridable via the config `update` array
(prepend `trusscli upgrade` to also update TrussC itself; use any commands for
non-TrussC projects). The commands run with `start`'s environment (without
`ANCHORBOLT_TOKEN` and `TRUSSC_MCP_TOKEN`), and what they print goes into the log that
is sent to the fleet server. On Windows a line that is not UTF-8 is read in the
console code page of the PC (932 on a Japanese one); the output of a failed reboot
command, too.

`start` **stops the app before the build** and starts it again when the update is over, so
the build has the memory and the CPU of the PC, and nothing has the binary open while it
is replaced. The screen of the app is empty for as long as the build takes. With the
default pipeline the app keeps running during `git pull`; a custom `update` has no step
known to be the pull, so the app is stopped before its first step. A build that fails ends
with the app running again, on the binary from before the update. The build output streams
live into the dashboard log panel. While the app is down `start` keeps sending heartbeats
(without a `pid`), so the venue does not show as offline.

**A step that never ends.** By default an update has no time limit: a step that never ends
keeps the app down until someone presses **Restart**, or until the time limit you set.

- **Restart ends the update.** The running step is ended, the steps after it do not run, the
  previous binary is put back when the build touched it, and the app is started. During
  `git pull` the app still runs: the pull is ended, then the app is restarted. The answer
  and an `update` event say so. It counts as a remote restart (one per 60 s). The next Update
  builds even when nothing is new; only when the pull had changed nothing is everything as
  before the update. When all steps have succeeded, a Restart ends nothing any more: the
  answer says that the app starts when the update is over. An update that still waits for an
  earlier first-run check goes on waiting, and the app is restarted. There is no
  Restart on a venue with `--deny-restart`, nor from a server whose `--allow-commands` has
  `update` but not `restart` (the dashboard hides the button): set a time limit on the venue
  in that case, or allow `restart`.
- **Time limit:** `--update-timeout <sec>`, or `updateTimeout` in `anchorbolt.json`, for all
  steps together (the wait for an earlier first-run check is not counted); the default `0`
  means no limit. Past the limit the running step is ended, the previous binary is put back
  and the app is started again, with an `alert` event. Choose more than your longest build
  takes.

```mermaid
flowchart TD
    U([Update]) --> W{"first-run check of the<br/>last update still open?"}
    W -- yes --> W2["wait for its result"] --> C
    W -- no --> C["copy the binary to<br/>.prev.new"]
    C -- not possible --> N["not started: answer or alert<br/>says why, app untouched"]
    C --> K{"custom update?"}
    K -- yes --> S
    K -- no --> MP[/"phase: pulling"/] --> P["git pull<br/>(the app keeps running)"]
    P -- "nothing new" --> E["already up to date:<br/>app and backup untouched,<br/>phase removed"]
    P -- failed --> PF["alert, app untouched,<br/>phase as before the update"]
    P -- "something new, or the last<br/>build failed or was rolled back" --> S["stop the app"]
    S --> B["rename .prev.new<br/>to .prev"]
    B -- not possible --> MF
    B --> MB[/"phase: building"/] --> R["run the other steps<br/>(the app is down)"]
    R -- "a step failed, time limit,<br/>Restart, or there is no binary" --> X["put .prev back when the binary<br/>is missing or was changed"]
    X --> MF[/"phase: failed<br/>and an event"/] --> O["start the app again"]
    R -- "all succeeded" --> MC[/"phase: checking"/] --> F["start the new binary"]
    F --> G{"first-run check"}
    G -- passed --> V(["update verified,<br/>phase removed"])
    G -- failed --> Y["restore .prev"] --> MG[/"phase: failed"/] --> O2["start the previous binary"]
```

An update that runs without a new backup (two cases, below) has no copy and no rename.
The time limit and a Restart count as a failed step. When the limit is reached during `git pull`, the app keeps
running.

The previous binary is kept as `<binary>.prev`: a **Roll back** button restores
it. Before the first step runs, `start` copies the current binary to `<binary>.prev.new`;
when that is not possible, the update is not started, and the command's answer and an
`alert` event say why (only the event when the copy took longer than the answer could
wait, 10 s).

The older backup is replaced only when a build is about to run and the app is down: the
copy then becomes `<binary>.prev`. If that fails, the build does not run, an `alert` event
says why, the app is started again, and the next Update builds that commit. Roll back
copies `<binary>.prev` into place, so it can be used again. On Windows a program that runs
cannot be replaced: Roll back renames it to `<binary>.old`, which is removed when a binary is
put back the next time, if it is still there. When a directory is at the binary's path, nothing is
put back on any system, and the reason says so (`the path leads to a directory`). A copy keeps the
time of its original, so a build tool that compares times links again after a binary was put back.

The new binary has to pass the first-run check: a healthy reply, or surviving the boot
grace without one. If it exits before that, or cannot be started at all, the
backup is restored and started. A remote restart in that time does not count
against it: the new binary is started again and the first-run check goes on. Only
the backup made by the same update is restored this way; without one (there was
no binary to back up) an `alert` event says so. If restoring fails, one `update` event
says so, the reason is in the log, and `start` tries again after each failed run.
An app without a health endpoint that ends by itself sooner than the boot grace
(120 s) fails the first-run check, whatever its exit code: set `--grace` (`grace` in
`anchorbolt.json`) shorter than its running time.

An update asked for while a first-run check is open waits for its result before it
makes a backup; the command's answer says so. Roll back and reboot work during the
wait; a Roll back during the wait cancels the waiting update, with a `note` event. After a
restore that failed it does not wait: the backup stays as it is, and the update runs.
It also goes on that way, with a `note` event, when the check is still open after 3
restarts, or after 10 minutes or twice the boot grace, whichever is longer.

Unless every step succeeds, the binary from before the update is put back when it is
missing or was replaced, also by a file that a linker has only half written; the log says so.
When the update left the backup as it was (the two cases above), `<binary>.prev` is older:
the binary from before the last update is put back. When there was no binary at all before
the update, there is nothing to put back, and `start` ends as it does whenever the app
cannot be started.

When `start` ends during an update (a stop, Ctrl+C, the end of the session), it ends the
running step and the programs that step started, the steps after it do not run, and the
binary is put back in the same way before `start` leaves. This takes up to about 2 s when
a program does not end by itself; when one is still running after that (one that runs as
another user, for example), the log says so, and it can still change the binary. If there is
no time left to put the binary back, the next `start` does it.
A program that a finished step left running is not touched. On Linux and macOS a step runs
in a session of its own with an empty input, so it cannot ask at the terminal of `start`.
Every program in that session is ended, also one in a process group of its own; a program
that starts another session (a daemon) is not.

A step is over when its shell has ended and its output is closed. On Windows it is also
over when nothing was printed for half a second after the shell ended, because a program
left behind keeps the output open there even when its own is redirected. So a step must
wait for the programs whose work the next step needs. On Linux and macOS, redirect the
output of a program that stays (`>/dev/null 2>&1`).

**An update that is cut off.** When `start` itself is killed or the power fails, the next
`start` repairs what is left. For this, an update keeps its phase in
`<state dir>/<binary>-<hash>/update.json`:

```mermaid
stateDiagram-v2
    [*] --> pulling: before git pull
    [*] --> building: custom update,<br/>app is down
    pulling --> [*]: nothing new,<br/>or the pull changed nothing
    pulling --> building: app is down,<br/>backup is made
    pulling --> failed: cut off, or ended after<br/>the pull brought something
    building --> checking: all steps succeeded
    building --> failed: failed step, time limit,<br/>Restart, stop, or cut off
    checking --> [*]: update verified
    checking --> failed: previous binary restored
    [*] --> failed: Roll back
    failed --> pulling: next Update
    failed --> building: next Update,<br/>custom update
    checking --> [*]: cut off, then<br/>the new binary is started
```

| cut off | phase in the file | what the next `start` does |
|---|---|---|
| before the update began, or after it was verified | none | starts the app |
| during `git pull`, or until the backup is made | `pulling` | starts the app on the binary in place: no build step has run |
| during `git pull`, and the binary is missing | `pulling` | puts back the copy `<binary>.prev.new`, which is the binary that was running, and starts it; `.prev` stays. Without a complete copy it puts `.prev` back, when there is one |
| during the build, the binary is as before | `building` | starts it |
| during the build, the binary is missing or changed (also when it is complete) | `building` | puts `.prev` back and starts it |
| during the first-run check | `checking` | starts the new binary, without a check; Roll back is available. The phase stays until the app answers, runs for the boot grace or ends by itself |
| while `.prev` is put back after a failed first-run check | `building` | puts `.prev` back and starts it |
| after an update that failed or was ended | `failed` | starts the app |

- After `pulling`, `building`, `failed` and a file that cannot be read, the next Update builds
  even when the pull brings nothing new. `failed` stays until an update succeeds.
- `pulling`, `building` and `checking` found at the start are reported with one `alert` event.
  When `start` is cut off again before that is settled, the next `start` finds it and reports it
  again.
- "Changed" means another size or time than before the build. When the update ran without a
  new backup, an untouched binary therefore stays, and `.prev` is put back only over a binary
  that the build touched.
- The repair only copies `.prev` into place: it runs no step and starts no build, so it also
  works with `--deny-update` and `--monitor-only`. If it fails, the next `start` tries again.
- It replaces a binary you built by hand after the cut, too. To keep that one, delete
  `update.json` before you run `start`.
- Without a `.prev` from this update there is nothing to put back; the event says so.
- A file that cannot be read is renamed to `update.unreadable-<date>.json`, with an `alert`
  event, and the app is started. If the file cannot be written, the update goes on and the log
  says that a cut is not repaired. `--no-disk` neither writes nor reads it.

The first launch after `checking` has one exception. When the new binary cannot be launched at
all, `start` would give up, and nobody could press Roll back. So it puts `.prev` back, once,
and starts that, with an `alert` event.

| at the first launch after `checking` | |
|---|---|
| Linux, macOS: the launch ends with exit code 127. The binary is missing, not executable, or refused by the system; on Linux also when a shared library is missing; also an app that itself ends with 127 | `.prev` is put back |
| Windows: the process cannot be created. The binary is missing or damaged | `.prev` is put back |
| the app starts and then crashes or ends; this includes a cut off binary that dies by a signal, a missing library on macOS and a missing DLL on Windows | `start` keeps restarting it; press Roll back |
| the working directory of the app cannot be entered (Linux, macOS) | `start` keeps trying; Roll back does not help |
| the update made no backup, or `.prev` cannot be launched either | `start` gives up; a `.prev` from an earlier update is not used |

Not repaired:

- When only `start` was killed, its running step may go on to its end. A step that still runs
  when the next `start` puts the binary back can replace it again afterwards. On Linux and macOS
  the next output of such a step can end it, because nobody reads it any more, and a service
  manager such as systemd can end it together with `start`. A binary replaced in this way is
  started the next time the app is restarted, without a first-run check. The phase stays
  `failed`, and Roll back is available.
- On Windows, a Roll back by hand that is cut off between its two renames: the binary is then at
  `<binary>.old`, and the backup still at `<binary>.prev`.

`<binary>.prev.new`, `<binary>.rollback` and (Windows) `<binary>.old` are temporary names
beside the binary; do not keep files of these names there. A `.prev.new` that an update left
behind is removed at the next start of `start`.

Two conveniences: if `git pull` brings nothing new, the default pipeline stops
there and doesn't touch the app, its binary or the backup (pressing Update
"just in case" is free, and Roll back still goes to the older binary); and a
failed build is remembered, so the next Update runs fully instead of being skipped
even when nothing is new, also after another start of `start`. A `git pull` that fails is not a
failed build: it leaves everything as it was. After a rollback, by hand or by the first-run
check, the next Update builds in the same way: a Roll back is not kept against the next
Update, which installs the project's current commit again.

An update sends these events; the commands and their output are only in the log:

| event | when |
|---|---|
| `update` | the app is stopped for the build; a Restart ended the update; the first-run check passed, or the previous binary was restored after it |
| `alert` | a step failed (its number and exit code), the time limit was reached, the backup could not be made or put back, or an update that was cut off was found at the start |
| `note` | an update waited too long for an earlier check, or a Roll back cancelled it while it waited |

The agent reports the project's git commit
under `venue.git` on every heartbeat, so the wall shows which app runs which version.

It is remote code execution by definition, so it is gated on the operator role
server-side; an app that must never be updated remotely opts out with
`--deny-update` (or `--monitor-only`).

---

## Remote reboot

**Reboot machine** on the dashboard (operators, confirmed in the page) and the
fleet MCP tool `reboot_machine` (operators, through the approval queue) send
`reboot` to the venue. The venue refuses, with the reason in the reply, when:

- it was started with `--deny-reboot` (config `denyReboot`) or `--monitor-only`;
- the platform has no reboot command it can run (macOS: rebooting needs
  administrator rights);
- an update or another reboot is running (an update replaces the app's binary, so the
  two run one after the other; an update asked for during a reboot is refused too).

Otherwise it stops the app the usual way, flushes the record spool to disk,
records the event `reboot requested by <operator>` (as a `stop` event, so the
offline that follows is the quiet kind) and gives the server up to 3 s to
confirm it, then runs the reboot command — `systemctl reboot` on Linux,
`shutdown /r /f /t 0` on Windows.
If the command fails, the reply carries its output (`not permitted: ...` when Linux
refused it), an `alert` event records it, and the app is started again. The same
happens when the command has not finished after 20 s (on Linux this needs the `timeout` tool), or succeeds but the
system has not stopped the supervisor 120 s later. The heartbeat's
`venue.caps.reboot` says whether the platform has a reboot command and the operator
of the machine has not refused it; the dashboard shows the button only
then and only when the server sends `reboot`.

When the app is back after a reboot that did not happen and then ends 3 times within
10 s, it is started again every 30 s until it runs longer, on every platform: the
shutdown may still be pending. A `note` event says so once, and a restart or reboot
that is asked for does not wait.

**On Windows the reboot is forced** (`/f`): other programs on that machine are closed
without saving, and unsaved work in them is lost. The dashboard says so before it asks.
A program that holds a shutdown up does not stop it, and neither does a locked screen
(seen on Windows 11, with `start` in a console window and in Windows Terminal). The app
itself is stopped before, as on every platform.

What can still keep the machine up: the user that runs `start` may not shut the system
down, or Windows does not carry the restart out. The `alert` then says what the command
said (`Windows refused the restart because the PC is locked` if it comes to that). For
the second case the supervisor asks, once the app is down, to be told last of this
shutdown, so that it is still there to start the app again after 120 s. That works for a
`start` from Task Scheduler and in a classic console window, whose window may be gone
then. In Windows Terminal `start` ends with the tab as soon as the shutdown begins
(`stop … console closed`); the reboot goes on without it, but if there is none, the app
stays down until `start` is started again. For a PC that nobody attends, start it by
Task Scheduler ([its settings](#shutdown-per-platform), at the end of that section).

Whether a machine has rebooted is best read from its uptime or from `start` coming back:
the Windows System log does not always have an entry 1074 for a forced restart.

**Afterwards.** Whether the app runs again after the reboot depends on how the
machine is set up to start it; that is up to whoever administers it, and `start`
does not check it. `anchorbolt setup-autostart` is one way on Linux
([Start at login](#start-at-login-linux)): it starts
when the user logs in to the desktop, so without anyone at the machine it also needs
automatic login (`anchorbolt kiosk`, item `autologin`). A system unit of your own or,
on Windows, Task Scheduler are others.

**Permission.** The command runs as the user that runs `start`. On Linux the system
lets an unprivileged user reboot from an active local session, that is a login at the
machine itself such as a desktop login; from an SSH login or a service it does not,
unless the machine is set up to allow it. The command never asks for a password. On
Windows the user needs the right to shut the system down.

---

## Start at login (Linux)

`anchorbolt setup-autostart` and `deploy --autostart` write one registration of two files
in the user's home. They share a name made from the app's folder name and a hash of its path, and each
has a line `X-AnchorBolt-App=<path>`; a file without that line is never changed.

```
desktop login
  └─ ~/.config/autostart/<name>.desktop      run by the desktop, once per login
       ├─ systemctl --user import-environment DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_CURRENT_DESKTOP
       └─ systemctl --user restart <name>.service
            └─ ~/.config/systemd/user/<name>.service
                 └─ anchorbolt start -p <app>    Restart=on-failure
```

**Why two files.** What a desktop reaches at login differs: GNOME and KDE Plasma start
`graphical-session.target`, Raspberry Pi OS, Xfce, LXDE and plain compositors do not, so a unit
enabled for that target starts on some desktops only, and whether it will cannot be told from an
SSH login. `~/.config/autostart` is read by all of them except plain compositors. A desktop entry that
runs `start` itself is not started again after an error, some desktops ignore its
`Path=`, and some allow it only 5 s to end. So the entry gives the signal and systemd
does the rest: restart, working directory, journal, 90 s to stop.

**The entry.** `import-environment` names its variables, so nothing else of the session is
handed over. It comes first, in the same shell, because a unit that runs already does not get
variables that arrive later. The verb is `restart`, not `start`: where a `start` is left over from an
earlier login, its display is gone, and `start` would leave it as it is. The
price is that a second desktop login of the same user restarts the app on its display. When that
session ends, nothing runs the entry for the first one: the unit keeps the display that is gone until a
desktop login, a reboot or a restart by hand ([the commands](GET_STARTED.md#11-set-up-a-fresh-venue-machine)). Only names
the login has are set: one it lacks keeps the value of an earlier login in a user manager that
was kept (a Wayland login, then an X11 one). The restart stops the whole unit, so it also ends a remote
update that is building, like any stop of `start`: a binary the build touched is put back at the next
start, and the phase is `failed`, so the next Update builds again. The entry must not have
`X-systemd-skip=true`: desktops that start entries through systemd would skip it, and
nothing else starts the unit.

**The unit.** It has no `[Install]` section, so `is-enabled` says `static`. `After=` and
`PartOf=graphical-session.target` order it and stop it at the logout on desktops that reach the target;
on others they have no effect. There it ends with the user manager, about 10 s after
the user's last session. The display is gone already then, so an app that ends without it is started
again and recorded as a `restart`, each time until the unit ends. While another session (SSH) or lingering keeps
the user manager, that goes on until the next desktop login.
Exit status 3 (another `start` has this app) is not retried.

**Writing and removing.** Both files are written, or neither: when a step fails, what
was there before is put back, and the message says what is there now. Removing takes both.
An entry by an earlier version, a unit enabled for `graphical-session.target` or a
desktop entry that runs `start` directly, is shown as what it is and replaced only after a
yes in `setup-autostart`.

On a Linux that does not run systemd, the desktop entry runs `start` directly, and nothing starts
it again after an error. sway, and labwc outside Raspberry Pi OS, need
[one line in their own config](GET_STARTED.md#11-set-up-a-fresh-venue-machine).

---

## Live view and remote control

The **Live** button streams the app's screen: the agent asks the app's
`tc_get_screenshot` for a frame every 1/fps (up to 30 fps, see the steps
below) and posts each JPEG as is to `POST /api/v/<id>/live`, only while a
browser is watching. Zero explicit lifecycle: a browser watching (its open
stream, its `/view` or its polls, below) keeps the app "watched" for 5 s, the
replies to the venue's control polls and frames say `live` while it is, and
`null` once the browser has left, which stops the stream (the agent also stops
by itself if the server stops asking for 10 s).

Live needs the operator role or higher, because it comes with control: the
poll, the stream (and its re-check while open) and `/view` answer 403 to a
viewer or a share link, and the dashboard shows them no Live button. Open
mode (`--open` and no operators) lets everyone watch, as with every other role check.

**Capture in flight.** One `tc_get_screenshot` takes 2–5 of the app's frames
(capture on the next frame, fence, encode on a worker: 30–80 ms measured),
longer than a 30 fps interval, and the app takes several at once at the same
latency each. So the agent does not wait for a reply before the next call: it
keeps up to `clamp(ceil(latency × fps), 1, 3)` calls out, the latency being
the slowest of its last 30 calls (so a call a little over the interval now and
then does not cost a frame), each on its own capture thread and connection.
A tick with that many out is skipped. A reply that comes back after a later
call's frame already went up is dropped, so frames go out in call order.

**Connections to the app.** Older TrussC MCP servers have 4 workers and a
5 s keep-alive idle timeout (TrussC #2019); v0.9.2 has 8 workers, a 1 s idle
timeout on loopback, and closes after 100 requests. cpp-httplib keeps each
connection on its worker while idle. start holds at most 3
(`kMaxAppConnections`), leaving room for an AI's tool call or a person's MCP client. The command runner keeps its connection while
live input flows (closed after 1 s without a call); the health poll uses one
connection per poll (health, tools/list, alerts, status, thumbnail) and a lone
tool call one per call, both closed when done. The health poll and the runner
wait for a slot; captures use what they leave (with input flowing and a poll
running, one), and when either waits, a capture holding one gives it back
after its call. A tools/list check or a multi-window retry gives the slot
back and takes it again; stop and a live stop end the waits at once. The
trade-off: the first input after the runner closed its idle connection may
wait for a capture's call to end (tens of ms on a GPU that keeps up), and
input after that has its own connection. A health poll that gets no slot in
5 s is skipped with a notice (once a minute), not counted as a miss: that is
start's own congestion, and the watchdog then counts from the last frame a
capture brought. Live captures reuse each capture thread's connection after
this launch's healthy reply identifies TrussC v0.9.2 or later (including
git-describe suffixes). They close after 500 ms idle or yield when health or
input waits. A failed reused connection gets one retry on a new connection
in the same slot, only before any HTTP answer and before the read timeout.
Older, absent or malformed versions, and launches awaiting health, use one
connection per capture. Older servers send headers and body separately
without `TCP_NODELAY`: Nagle and delayed ACK add 40 ms per frame on Linux
(30 -> 13 fps), up to 200 ms on Windows. start's own connections use
`TCP_NODELAY` too.

**Upload slots.** Frames go up on `clamp(ceil(round trip × fps) + 1, 2, 4)`
parallel POSTs, the round trip being the quickest request of the last 5 s (as
the steps below take it), so a long round trip costs less frame rate; a newer
frame replaces one still waiting for a slot, and the server keeps the newest.
Each slot holds a serve worker while it posts, so there are at most 4: past a
round trip of about 130 ms they cannot carry 30 POSTs a second, and the frame
rate (and with it the step, by the rules below) settles lower. In the detail
mode (below) there are 2, and a capture is made only when its frame will
find a slot free (no frame waiting, captures and uploads in flight under the
slots), so a slow link does not make the app capture full-size frames that
are then dropped; such a POST may take 30 s instead of 5.
Input while watching (mouse, keys) goes through
`POST /api/input/<id>`, which queues it and answers at once — a drag sends ~20
events a second, and waiting on each would hold a server thread — and reaches
the venue in the reply to its next frame. A move still queued is replaced by
the next one, so a fast drag cannot build a backlog. If screenshots keep failing (a hidden window, or one that renders no
frame and only fails after ~5s), the agent backs off to one attempt every few
seconds until a frame comes through, with one call at a time,
so a broken capture does not keep the app's MCP workers busy.

**To the browser: a stream.** The dashboard opens
`GET /api/live/<id>/stream?w=&v=`: one chunked response kept open, one record
per frame:

```
[u32 big-endian header length][header JSON][frame JPEG][crop JPEG]
```

The header is `{"seq", "step", "frame": <frame bytes>, "t": <unix ms the frame
reached serve>}`, plus `"crop": {"bytes", "x", "y", "w", "h", "sourceWidth",
"sourceHeight"}` (px) when a crop follows (see below). serve writes a record
only once the one before has gone out (with `TCP_NOTSENT_LOWAT`, above), and
then the newest frame: a slow link gets fewer frames, not a queue of old ones
(each frame is a whole JPEG, so skipping one breaks nothing). The response
says `Cache-Control: no-store` and `X-Accel-Buffering: no`, so a proxy in
between passes records on as they come. Where the platform has no
`TCP_NOTSENT_LOWAT` (Windows) the kernel can still queue seconds of records
for a slow browser; the dashboard watches for that itself: each record's age
when its first byte came (`now − its time on the wire − t`, so a large
frame's own download does not count) minus the smallest seen on this stream
(which cancels clock skew between browser and server) growing past 1 s means
records are queueing, and it shows that record, then reopens the stream
(dropping the queue) one width step lower (the same width in detail). The stream
needs the same role, scope and live permission as the poll, checked again
every 2 s while it is open (a revoked token or session, a lowered role or an
app taken out of the operator's scope ends it), counts as a watching browser
(its `w` caps the frames), and ends when the browser goes away, live stops
being allowed for the app, no frame came for 15 s, after 10 minutes (the
dashboard opens the next at once), or at shutdown. Each holds a worker thread,
so serve takes at most 32 at once; beyond that it answers `503`
(`Retry-After: 30`) and that browser polls. A tab in the background (hidden)
closes its stream, or stops polling, and opens it again when it is shown.

What the stream request cannot carry once open — `w`, the mouse and the
seconds since the last input — goes in `POST /api/live/<id>/view` (JSON
`{w, v, fx, fy, fw, idle}`, read like the poll's query below; no `fx`/`fy` =
the mouse is not over the frame): when it changes (at most every 50 ms) and
once a second anyway. It also picks the live mode (`mode`, below). Its reply
says the mode now: `{"mode", "by", "atMs", "watching", "idleSec"}` (`by` and
`atMs` are empty and 0 while nobody picked one; `watching` is false for a
browser idle past the limit). It is under `/api/live/`, so it keeps its
connection like the poll.

The poll, `GET /api/live/<id>` (the newest frame per request), stays: the
dashboard falls back to it when the stream is refused (an older server, all 32
taken), breaks, or brings no frame for 3 s (5 s before the first), and tries
the stream again 30 s later; older dashboards use it as before. Polling tops
out around 9 fps. The stream counts as stalled after 3 s without a frame
(15 s in detail, whose frames can take that long on a slow link).

**Live modes.** What to give up first when a link is short is a choice, made
in the live bar: **Speed**, **Balanced** (the default) or **Detail**.

| mode | fps target | width cap | when the link is short |
|---|---|---|---|
| speed | 30, or the app's own fps (health) when lower but not under 10; 30 while live input came in the last 2 s | 1280 | width and quality step down to hold the frame rate; only at the bottom step (320 px) does the rate fall |
| balanced | 30, down to 10 | 1920 | the frame rate goes first (30 → 20 → 15 → 10), then the width, at 10 fps |
| detail | whatever the link carries | none: the window's own px | the width never steps down, the frame rate falls; quality 80 |

For speed and balanced the width cap is the smallest of the mode's, the
browsers' `w` and `serve --live-max-width`. Detail sends the window at its
own size however slow the link: it is held only to the venue's limit (3840)
and to a `--live-max-width` given explicitly, not to serve's default 1920 nor
to the browsers' `w`; the dashboard fits the frame to its stage as always
(and in detail never steps its `w` down for the download). A detail frame is
not scaled down, so it has no crop (below). There is one mode per app, as everyone watching sees the one
stream: serve keeps it with who picked it and when, the last pick wins
(`POST /api/live/<id>/view` with `mode`, the same login and checks as
`/view`), the live bar shows it and who picked it to every browser watching,
and it goes back to balanced 10 minutes after live stopped (nobody watching).
serve puts it in its reply as `live.mode`, with `live.maxWidthSet` (whether
`--live-max-width` was given) and `live.serverMaxWidth` (its value, without
the browsers' `w`), the two things detail needs apart from `maxWidth`. The poll's response says it too (`X-Live-Mode`,
`X-Live-Mode-By`, percent-encoded). A free serve
that offers no live view leaves `live` out of `--allow-commands`.

**Idle stop.** A dashboard with no input (mouse move, click, key, scroll,
touch) for `serve --live-idle-minutes` (default 5, 1–60) stops its live view
— expanded and fullscreen too — and the frame says "Paused after 5 min
without input. Click to resume."; a click resumes it (a mouse move alone does
not). The dashboard reads the limit from `/api/me` (`liveIdleSec`). serve
checks it as well: `/view`, the stream and the poll carry `idle` (seconds
since the browser's last input), and a browser over the limit does not count
as watching: it keeps nothing wanted, drops out of the width cap and the
focus, its open stream ends (also when it says nothing more and its last
input simply ages past the limit), and a new stream or poll from it gets
`409`. A browser that never says `idle` (an older dashboard, a script)
counts as before. With nobody else watching, the venue stops as usual 5 s
later. A tab in the background still stops at once (above).

**Frame size follows the connection.** Two links can be the bottleneck — the
venue's upload and each watcher's download — and each end measures its own;
the frames follow the smaller of the two. The agent streams at one of its
mode's steps (width 0 = the cap; crop quality, see below, follows the width):

| mode | steps (width, JPEG quality, fps cap) | starts at |
|---|---|---|
| speed | 0: the cap (≤ 1280), 70 · 1: 960, 60 · 2: 640, 55 · 3: 480, 50 · 4: 320, 45 — all 30 fps | 1 |
| balanced | 0–3: the cap (≤ 1920), 75 at 30, 20, 15, 10 fps · 4: 1280, 70 · 5: 960, 60 · 6: 640, 55 · 7: 480, 50 · 8: 320, 45 — all 10 fps | 2 |
| detail | 0: the cap, 80, 30 fps (one step: nothing to step) | 0 |

Crop quality is 80 down to 640 px, 65 at 480 and 55 at 320. Each mode keeps
its own step for the `start` run: a later stream, or switching back to a
mode, resumes at the step it had.

Build exhibit apps on TrussC 6014792e5 or later: older builds spend much more CPU on captures slightly below the native width.

The frame rate is the target (30, `control::kLiveMaxFps`; in speed no more
than the app's fps, but at least 10, as an event-driven or idle app reports
1–2 fps, and the full rate while someone drives the app) or the step's cap, whichever is lower;
the target fps below is that rate at the current step, so 10 fps at balanced
step 3 is not "too few". Once a
second it looks at that second's frames. It steps down when for 2 s in a row
their transfer took longer than the frame interval, or when for 3 s in a row
fewer than 80 % of the target fps reached the server while captured frames
found every upload slot busy. It steps up after 10 s in a row with room to
spare (no frame waited for a slot, the target fps arrived, and the transfer,
scaled by the step above's frame area and JPEG quality (bytes per pixel taken
as 1 / (110 − quality)), fits under 3/4 of the step above's frame interval, so 1280 → 1920 at 10 fps, or 960 q60 → 1280 q70, is not tried on a
link that only carries the smaller frames). Nothing moves for 5 s after a change. The transfer
is the POST time minus the round trip (the quickest request of the last 5 s,
control polls included), so a far server alone does not lower the step, and
an app that captures slowly does not either. Each change goes to the venue's
log (`live view: step 2 -> 3 (balanced, 1920 px, quality 75, 10 fps): ...`;
a mode change as `live view: mode balanced -> detail, step 0 (...)`). The
width there is what the app sends: `2560 px native` when that is the
window's own size (detail on a 2560 px window), and `<= 3840 px` while no
capture of this app launch has said the window's size yet.

The cap is `live.maxWidth` in the server's reply: `serve --live-max-width`
(default 1920, up to 3840), or less when a browser asks for less, and
within the mode's cap above. The dashboard sends `w` (on the stream's request and `/view`, or the poll's
query): the widest frame it can show (in device pixels), stepped down when its
download does not keep up. On the stream it looks once a second at the frames
that came: down a step after 2 s in a row in which the server skipped over a
quarter of its frames for this browser (the `seq` gaps), up a step after 10 s
in a row with none skipped and the link busy under half the time even with
one step wider frames (the records' time on the wire, first to last byte,
× the width ratio squared). When polling: down when a frame's download (from
the response headers to the last byte) takes over 200 ms twice in a row, up
after 20 fetches in a row that one step wider would still download in under
100 ms. Never under 320. With several browsers watching, the server sends the
smallest `w`; a browser's `w` lapses 5 s after it last said it (a stream keeps
it). The status line shows how and what comes (`streaming · 960 px · 30 fps`,
or `polling · ...`; details on hover). Clicks are mapped to the app's window
in points, not to the frame's px, so they land in the same place at any step
and display scale (a 1924 px frame of a 1539 pt window at 125 %). The window
comes with each frame: the venue sends it in the frame's header
(`window: {width, height, dpiScale}`, points and px per
point), from the capture's own `sourceWidth` / `dpiScale` first (right for
that very frame, also right after an app restart, before health has a size),
else from health; serve passes it on as `X-Live-Window` on the poll and
`window: {width, height, dpiScale}` in the stream's record header. The
dashboard maps with the frame's window, else health's; when neither is known
(right after the app restarted) it sends no click and shows
"waiting for the app" for a moment instead of guessing from the frame's px.

**Expanded view.** The live view's **expand** button lays it over the whole
browser window, the frame fitted to the window at its aspect ratio, with a
thin bar over the top (status, control, collapse, fullscreen, close). Esc or
**collapse** returns to the detail view with live still running (in control
with the frame focused, Esc goes to the app instead). **fullscreen** puts the
expanded view on the whole screen, for a wall monitor or a projector; leaving
fullscreen returns to the expanded view. Neither is an exception to the idle
stop. The width the dashboard asks for, the
frame's fit, the crop overlay and click mapping all follow the mode and window
size, so a large screen gets wider frames, up to `--live-max-width`.

**Full resolution around the mouse.** While the mouse is over the frame
(watching or in control), the dashboard also sends where: `fx`, `fy` (0–1 on
the frame) and `fw` (the frame's drawn width × devicePixelRatio, device px),
in `/view` on the stream, or `GET /api/live/<id>?fx=&fy=&fw=` when polling. The server keeps that per browser and
puts the position of the one that moved last into the reply as
`live.focus: {x, y, w}` (`w` from that browser's `fw`, 1–16384; left out
when it sent none or one that is not a positive integer). A position lasts
1 s after the poll that sent it — a few polls, so one slow fetch does not
drop it, yet a browser that vanished
stops the crops within a second; a poll without `fx` (the mouse left) ends
it at once. On the stream, `/view` says it and the open stream keeps it
fresh; a closed stream lets it lapse the same way. With a focus, an app whose `tc_get_screenshot` schema lists
`crop` (TrussC #2002; `start` checks tools/list once per app launch) and a
frame that is scaled down (its width under the window's px: the health's
window size × the reply's `dpiScale`; the whole image's metadata has no
`sourceWidth`) and, when the focus has a `w`, narrower than that `w` (a
frame at least as wide as the browser shows it would only scale the crop down
to the same detail), every capture also passes `crop`: a square of 256 image px
(256 / dpiScale points, dpiScale from the last reply) centred on the focus
and shifted to stay inside the window, its origin on a whole px (the app
rounds fractional edges outward, so an origin between px would make it 257
px), with the step's crop quality (`cropQuality`, from the step table
above). The app returns both images
from the same frame; the crop goes in the same `POST /api/v/<id>/live`, as
the item after the frame's, its header `crop: {x, y, w, h, sourceWidth,
sourceHeight}` (px). One POST
keeps the two paired and puts the crop's bytes into the transfer time the
step ladder measures, so a tight link still steps down. The server keeps the
crop with that frame only. A stream whose browser has a position gets it in
the frame's record (`crop` in the header); a poll with `fx` gets it in the
same response, after the frame's JPEG, with `X-Live-Crop` in the same form.
The dashboard splits it off and lays it over its rect × (shown width /
`sourceWidth`).
The overlay takes no pointer events, so clicks map as before, and it hides
when the mouse leaves or a frame comes without a crop. A focus without `w`
(a dashboard that does not say it) crops whenever the frame is scaled down;
an app before #2002 has
no `crop` in its schema, and one that answers a `crop` with a single image is not asked again
until it restarts.

**Screen images and `--no-screenshots`.** Every path that shows the screen —
the periodic thumbnail and status-image push (`--thumb-interval`, default 30s),
live view, and screenshot tool calls relayed from the server (the dashboard's
Screenshot button, `app_call`) — reads pixels in the app, which can cost it a
frame. Looking on request is allowed by default; hitch-sensitive installations
lower the automatic push with a slow `--thumb-interval` (e.g. 3600) or `0`,
and can still be looked at. An installation that must not send images runs
`--no-screenshots` (config `noScreenshots`): the agent then sends no
thumbnails or status images, never streams live, and refuses relayed calls to
`tc_get_screenshot`, `tc_save_screenshot`, `tc_get_status_image`,
`tc_get_stencil`, `tc_analyze_image` and `tc_start_recording` before they reach
the app; a relayed reply from any other tool that carries an image is withheld
too. The agent advertises the mode as `venue.caps.screenshots: false`, so the
dashboard drops the Live / Screenshot buttons and the card says "sends no
images", and the fleet `get_screenshot` / `list_screenshots` answer with an
error. The refusal itself lives in the agent; the server side is only a
courtesy.

Toggling **control** maps browser pointer/keyboard events onto the app: clicks
and drags become `tc_mouse_*`, keystrokes become `tc_key_press` (sokol
keycodes), and hover is forwarded throttled to ~20/s so hover-reactive
installations respond without flooding the channel. Coordinates scale by the
app's real window size in points (the frame's window record, else health;
see "Frame size follows the connection"), not the downscaled frame; with
neither known, nothing is sent.

Control requires the operator role (server side) and an app that opted into
input injection with `mcp::setToolLevel(mcp::ToolLevel::Control)` — no
venue-side flag is needed. A venue started with `--deny-call` refuses it whatever the app
registered. A mutating tool exists only if the app registered it, so the
app's own MCP surface *is* the control opt-in; the agent advertises this
(`venue.caps.control`) so the dashboard shows the control toggle only when it applies.

---

## Authentication

Two token classes, both minted on the server, shown once, stored only as
SHA-256 hashes. (An AI client can also get tokens of its own from an operator, on
the fleet MCP only: see [Connecting over OAuth](#connecting-over-oauth).)

**Agent tokens** (in `config/apps.json`, `{app-id: {token: <sha256>, group,
hidden}}` — the one roster, which also carries each app's group and visibility) —
an app's publish-only identity. There is **no open mode**: every ingest and
command-channel request must authenticate, so a fleet is closed by default and
knowing the URL alone grants nothing. The id is bound to the token at mint
time; an app derives its id from the token (`POST /api/v/whoami`, a hash
reverse-lookup) rather than declaring one — so there is no `--id`, and a leaked
agent token's blast radius is just that one app's fake data, never
impersonation of another id. An app with no configured server skips all of this
(local-only supervision needs no token). `start` takes the token with `--token`, or
reads it from a file with `--token-file <path>` (config `tokenFile`); a value given
with `--token` is part of the process's command line for as long as `start` runs.

**The app starts first.** With a server configured and a token available, the app
is launched at once. Until the server says which app the token belongs to, `start`
supervises the app, writes heartbeats and other records to the spool and logs to
the log folder, and asks whoami in the background. It sends no other request to
the server until it knows the id, then sends what it kept and starts the command
channel. The usual spool limits still apply; `--no-disk` keeps the data in memory.
The onboarding errors that still end `start` with exit status 1 are: no token and
no terminal to ask in; a server different from the saved one without a token for
it (a terminal can ask for one); and a failed `--pair`.

`--token` of another app runs as that app from then on. The saved identity is
replaced only after the server answers with a valid id, so a mistyped or revoked
token does not destroy it. If a saved id and token do not belong together, a
401 or 403 makes the venue ask whoami and correct the saved identity without
restarting the app. These checks happen at most once a minute.

A `start` that never gets an answer, for example because `--server` was mistyped,
keeps running and writing. Its unsent log files are not deleted by `--log-keep`;
look at the console line `no app id from the fleet server yet: ...` for the
reason it is still waiting. The line is printed again when the reason changes,
but between no answer and a temporary server error at most once in 10 minutes.

**Operator tokens** (`config/operators.json`, `{name: {id, role, hash, created, scope}}`) —
humans (and AIs) at the dashboard. Roles: **viewer** (read-only), **operator**
(+ restart / update / reboot / control / alert-clear), **admin** (+ the settings page).
Live view needs operator or admin, because it comes with control.
Sign-in is required by default, including when `config/operators.json` is empty
or has never existed. Until an operator is created, protected dashboard routes,
`/mcp` and share creation answer 401. The public `GET /api/login/options` adds
`"operators": false` only when sign-in is required and the registry is readable
and empty or never existed. Otherwise the field is absent, including on read
failure. The sign-in box then shows the first-operator command. It can be run
beside serve, with no restart or page reload needed before signing in. For the
same OS user the command can find the running serve's data directory
(`./anchorbolt-data` in the current directory takes precedence); otherwise use
`--data`. The startup log prints the full command with an absolute path.

Open mode requires `serve --open` and no operators: anyone who can reach the
port is admin. It is for a trusted network or a trial on one machine. While
open, serve answers only requests addressed to an IP address, `localhost`, the
machine's own host name (also with `.local`) or the host of `--public-url`;
any other `Host` gets `421` (venue endpoints under `/api/v/` are not affected).
With `--open` and operators registered, a sign-in is required now. The startup
warning explains that if the last operator is revoked, anyone who can reach this
port becomes admin; remove `--open` to stay closed.
If the registry disappears after operators were seen, access stays closed.
Revoking the last operator reopens access only with `--open`, while the readable
empty registry remains. A registry that cannot be read (corrupt, not a JSON
object) always denies access and is logged. `--require-auth` is accepted silently
for older service files and has no effect; combining it with `--open` is refused
before writing anything. Venue authentication is independent of these options. Use
`serve --bind <addr>` to listen on one interface only (both the HTTP port and
the command channel), e.g. `--bind 127.0.0.1` behind a reverse proxy. The token rides an
**HttpOnly cookie** (so `<img>` thumbnails authenticate too, which an
`Authorization` header can't do). After a login the cookie holds a session token,
whose hash is in `state/sessions.json` with the operator's name and an expiry of 30
days. Every request looks the session up there and its operator in
`config/operators.json`, so revoking an operator, which also removes their sessions,
locks them out on their next poll. `token renew` replaces the token of an operator and nothing else.
`token operator new` with a name that exists (or the same on the settings page)
replaces the operator: the old token, sessions, login codes and connected AI
clients end, so it is the one to use when a login has leaked. Changes to `operators.json`, `sessions.json` and `codes.json`, by
serve or a command beside it, use their locks in the data directory:
`operators.lock`, `sessions.lock`, `codes.lock`, taken in that order. A binding
change or removal and the end of that operator's sessions and login codes are
one step. `shares.json` and the app roster use
`shares.lock` and `apps.lock`, each held alone. When a lock is held for longer
than 1.5 seconds, the change is refused and nothing is written.

The cookies are `abtoken` (login session) and `abshare` (share link). With an
`https` `--public-url`, they are `__Host-abtoken` / `__Host-abshare`; plain names
never authenticate and are read only to revoke old sessions on login/logout.
Names follow `--public-url` only. `Secure` is set with an https `--public-url`,
or, with no `--public-url`, when `X-Forwarded-Proto` says the request arrived as
https. Cookie names match exactly; a name sent twice counts as no cookie, so a
stray second cookie of the same name (for example one set for a parent domain)
makes the browser count as signed out until it is removed. Parsing is capped
at 64 KiB / 300 cookie pieces; exceeding either means no cookies. Every HTTP
route is listed with who may call it in
`server/src/HttpAuth.cpp`; `serve` refuses to start if a route is missing from that list.

**Scope** narrows what an operator sees: an array of group names or `app:<id>`
entries; empty = everything. Out-of-scope apps 404 everywhere — the wall, every
per-app endpoint, and the fleet `/mcp` — so an app's existence doesn't even
leak to a scoped client.
For operators and share links, a missing scope or `[]` allows all apps, but a stored `null`, any other value that is not an array, or a nonempty array with no strings, allows no apps until corrected; strings in a mixed array still count.

**Sessions and 6-digit codes.** Codes (`state/codes.json`, single-use, 10-min TTL, a
global brute-force guard that 429s after 10 failures) serve two flows:

- **Pairing** — `anchorbolt start --pair <code>` trades the code (no auth; the
  code *is* the auth) for a freshly-minted agent token, saved privately on the
  venue machine (`anchorbolt.token.json` in the platform state dir at 0600,
  keyed by binary name so the machine reuses it on later plain runs). No
  `tc-...` string is ever copied by hand.
- **Login codes** — mint one for an operator; they sign in by typing 6 digits.
  This mints an `os-...` session token (`state/sessions.json`) that resolves back
  through `config/operators.json`, so revoking the operator kills their sessions
  automatically.

### Signing in with OpenID Connect

OIDC lets people sign in to the dashboard with an existing identity provider,
instead of handing out operator tokens. `serve` is the relying party: the
provider identifies the person when a session starts; AnchorBolt still owns
the operators, roles, scopes and dashboard sessions. Operator tokens, login
codes and share links keep working.

| Serve option | Meaning |
|---|---|
| `--oidc-issuer <url>` | Exact issuer identifier; an `https://` URL without userinfo, query or fragment. Discovery is at the issuer with one trailing slash removed, plus `/.well-known/openid-configuration`. |
| `--oidc-client-id <id>` | Registered client id, 1–255 printable ASCII bytes. |
| `--oidc-client-secret-file <path>` | Client secret, trimmed of surrounding whitespace, 1–1024 bytes. `ANCHORBOLT_OIDC_CLIENT_SECRET` is the alternative; there is no secret-value command-line option. |
| `--oidc-ca-file <pem>` | Use this CA bundle instead of the system trust store. Certificate chain and host name verification stay enabled. |
| `--oidc-same-origin` | Also require authorization and token endpoints to have the issuer's scheme, host and port, and discovery to advertise `S256`. Off by default; providers such as Google use different hosts. |

The issuer is limited to 2048 bytes in both `serve` and `bind-oidc`.

With no OIDC options or secret environment variable, OIDC is off. To enable it,
provide both issuer and client id, a client secret, and an `https://`
`--public-url`. Missing either identifier, missing the secret, an HTTP issuer
or an HTTP/missing public URL makes serve exit with status 1. Even localhost
needs an HTTPS public URL. Giving both secret sources also refuses startup.
On POSIX a secret file readable or writable by group or others produces a warning; use a
file readable only by the serve user (0600). Secrets are not logged.

| Route | Purpose |
|---|---|
| `GET /api/login/options` | Public login options: `oidc` plus `operators: false` only when sign-in is required and the readable registry is empty or never existed. |
| `GET /auth/oidc/login?return=<path>` | Pre-authentication route: sets the state cookie and redirects to the provider. |
| `GET /auth/oidc/callback` | Pre-authentication, state-changing GET: checks state, exchanges the code, and starts the dashboard session. |

Both `/auth/oidc/*` routes return 404 when OIDC is off. The callback registered
at the provider is `<public-url>/auth/oidc/callback` (no trailing slash on the
public URL). Login generates 32 random bytes and derives state, nonce and a
PKCE S256 verifier from them. `__Host-aboidc` carries those random bytes and
the return path, with `HttpOnly; Secure; SameSite=Lax; Path=/; Max-Age=600`
and no Domain. Only a local return path is allowed: 1–512 printable ASCII
bytes, starting with `/`, with no second `/`, spaces or backslashes; anything
else becomes `/`.

The authorization code returns through the browser; the callback requires the
exact state cookie and matching state, then sends the code and PKCE verifier
directly to the token endpoint. Client authentication uses `client_secret_basic`,
or `client_secret_post` if discovery advertises only that supported alternative.
Only the ID token in the token response is used; tokens in the callback URL
are ignored. Duplicate callback parameters and missing, duplicated or malformed
state cookies are refused. Both routes refuse a `Sec-Fetch-Dest` other than
`document`, if present. Responses use `Cache-Control: no-store` and
`Referrer-Policy: no-referrer`; callback responses clear the state cookie except
for prefetch refusals. Both routes refuse requests whose `Sec-Purpose` or
`Purpose` contains `prefetch` with 403, leaving the state cookie intact.
Login sets the state cookie only on the 302 after successful discovery.
OIDC pages use CSP `default-src 'none'; img-src 'self'; style-src 'unsafe-inline'; frame-ancestors 'none'`.
Only standard OAuth/OIDC error codes from the callback or token endpoint are logged.

Discovery must report the exact configured issuer and HTTPS authorization and
token endpoints. Outbound requests never follow redirects or use proxies. TLS
verifies both the certificate chain and the host name against the system store
or `--oidc-ca-file`; there is no verification-off switch. Discovery starts in
the background at startup, caches success for one hour, and retries failures
at most once every ten seconds. A discovery failure leaves serve running but
sign-in fails closed. At most four outbound discovery/token requests run at
once; an additional sign-in gets 503 (`busy`).

Trust covers the issuer host's certificate and the token endpoint host's
certificate (one host with `--oidc-same-origin`); discovery is cached for one
hour. With `--oidc-ca-file`, only that CA bundle is trusted. The 5 s connection
and total timeouts start when the transfer starts; name resolution may take
longer on some systems. Hosted-style deployments should always pass
`--oidc-same-origin` and never `--oidc-ca-file`.

Startup logs `[oidc] enabled: issuer=<issuer> same-origin=on|off ca=<system|file path>`.
An unreadable `--oidc-ca-file` refuses startup with `cannot read --oidc-ca-file`;
on POSIX, a CA file writable by group or others produces a warning. Secret
files readable or writable by group or others also produce a warning.
Keep unneeded TLS-related variables out of serve's environment.

The token endpoint's 200 response must have a `Content-Type` starting with
`application/json` (case-insensitive).

The ID token must have three base64url parts, at most 16 KiB in total, and
object header/payload without duplicate members. The header must name a registered
JWS algorithm in `alg` (case-sensitive), and have no `crit`. Claim checks require:

- `iss` equal to the configured issuer; `aud` a string equal to the client id
  (arrays are refused); `azp`, if present, equal to the client id.
- `sub` of 1–255 printable ASCII bytes without spaces, and the matching nonce.
- Integer `exp` with `exp + 60 > now`; integer `iat` between `now - 600` and
  `now + 60`, inclusive; and `exp > iat`.
- If present, integer `auth_time` with `0 < auth_time <= now + 60`.
  `auth_time` is not required.

**The ID token signature is not verified.** The token is trusted because it
comes directly from the token endpoint over TLS with a verified certificate
chain and host name, as OpenID Connect Core 1.0 section 3.1.3.7, item 6 allows
for this flow. There is no JWKS fetch yet. Claim checking is kept separate so
signature verification can be added before it later.

Bind an existing operator to the exact `(issuer, subject)` pair:

```bash
anchorbolt-server token operator bind-oidc NAME \
    --issuer 'https://accounts.google.com' --subject '<sub>' --data ./anchorbolt-data
```

The optional `oidc: {iss, sub}` member lives in `config/operators.json`. A pair
can belong to only one operator; a different pair requires `--replace`.
`token operator unbind-oidc alice` removes the binding (not the operator).
`token renew` keeps the binding; recreating or revoking the operator removes
it. `token list` and the admin operators JSON show it. An unreadable registry
grants no membership.

An existing different binding requires `--replace`; binding the identical pair
again succeeds without ending sessions. Unbinding or replacing a binding ends
all dashboard sessions for that operator, cancels outstanding login codes, and
disconnects the AI clients they connected over OAuth (connect them again to use
them). The command prints the session and AI client counts. Unbinding removes
only single sign-on: the operator's own operator token keeps working, and the
command says so (`anchorbolt-server token renew NAME` replaces it). To remove a
person, run `anchorbolt-server token operator revoke NAME`: it ends their
operator token, sessions, login codes and AI clients together.
An administrator should take the issuer and subject from the server log line
(`[oidc] not a member: ...`), rather than from a screenshot someone sends.

A revoke ends with exit status 1 when the disk does not confirm the change (`the
change was made but the disk did not confirm it, try again`). Run it again: the same
message means the disk still does not confirm it; `no agent token registered for ...`
or `no operator named ...`, also with exit status 1, means that the revoke is done.

An unbound identity gets a 403 page, “This account is not a member of this
server”, showing its escaped issuer, subject and the admin binding command.
A bound identity gets the same 30-day `__Host-abtoken=os-...` session as an
operator-token login and a redirect to the saved local return path.
`state/sessions.json` also records `via: "oidc"`, `iss`, `sub`, and `authTime`
when the ID token supplies it; these fields are only retained, not used for
access decisions. Signing in again ends the presented old `os-` session on
the server. OIDC adds
no provider dependency to venue traffic or subsequent dashboard requests.
`scripts/dev/oidc-smoke.sh` exercises this flow and its refusal cases with a
local fake issuer and private test CA.

---

## E2E encryption (server state preview)

The plan: the venue seals every log, image, heartbeat and event body to the
tenant's public key, so serve's disk, its backups and any copy of its data
hold ciphertext only. The tenant's private key lives in members' browsers and
registered devices, never on serve. **Serve currently records public keys and
verifies statements only.** Records are still accepted and stored exactly as
before, and venues do not encrypt. The crypto core is `common/E2E.{h,cpp}` (C++) and
`server/dashboard/e2e.js` (browser, not yet loaded by the dashboard); both sides
produce the same bytes, which `scripts/dev/e2e-smoke.sh` checks.

### Server state and dashboard API

`serve --e2e-preview` permits the first enable. It is off by default and is
for trying the state API on a server that can be thrown away. Once a chain
exists, rotations and off statements work without the switch. This adds no
venue endpoint or venue/server message, changes no protocol number, and adds
no dashboard controls or record encryption.

`server/src/ServeE2E.{h,cpp}` keeps an append-only chain in
`<data>/state/e2e/chain.json`: `{"v":1,"tenantId":"...","entries":[...]}`.
Every entry has `type`, `atMs` (Unix milliseconds), and `by` (operator name).
`enable` holds base64url `keys` (2564 bytes); `rotation` and `off` hold the
base64url signed `statement` exactly as received. `reset` holds `keys`, the
current highest `generation`, and `unsigned: true`; no endpoint creates it yet.

The same pure transition checks each new entry and every entry on load:

- `enable` occurs only first. It validates the keys, turns state on and starts
  generation at 0. A rotation from the head introduces a key never used in the
  chain, becomes the head and turns state on, including after off.
- A shortcut is a rotation signed by an earlier key whose target is exactly
  the current head. It raises generation without changing the head or on/off.
  Before any reset, any earlier key qualifies. After resets, the signer must
  have become head at the newest reset or later, or be the head replaced by
  any reset. Verification uses an empty seen-key list only for shortcuts.
  Each earlier key can make one shortcut to the same head; a second one gives
  `shortcut_used`, also after an off. A new head allows one more.
- `off` must be signed by the head. It keeps the head, turns state off and may
  be renewed while already off. `reset` requires a nonempty chain and unused
  keys; it turns state on and preserves the highest generation.
- Every rotation and off must name this tenant and have generation strictly
  above the whole chain's highest and below 2^32. One entry may raise it by at
  most 1024 (`generation_step_too_large`). Signers use the highest generation
  plus 1, or slightly more after the server was restored from an older backup.
  Full `tenantKeyHash` values
  identify used keys. `verifyRotation` / `verifyOff` decide acceptance after
  the checks that give specific reason codes. Off's lifetime and clock checks
  use the request time, or the entry's own `atMs` when loading.
- The chain holds at most 1024 entries of any type. A full chain refuses every
  further entry with `chain_full`, an off included; a file with more entries is
  `unreadable`. 1024 entries of 1024 generations each end at 2^20, far below
  the last generation.

A change is built in a copy and replaces memory after durable file replacement
(owner-only on POSIX). If replacement fails, `500 could_not_save` leaves memory
and the old file unchanged. Unsupported directory flushing (`EINVAL`,
`ENOTSUP`, `EOPNOTSUPP`) is accepted, as for the other server registries.
If directory flushing otherwise fails after replacement,
memory follows disk and the answer is `500 not_confirmed`. Retrying the same
request flushes again before succeeding. A missing file means `none`; unreadable
bytes, invalid JSON, another version (including a noninteger `v`) or any failed
entry means `unreadable`. Serve logs the file once and starts, leaves it untouched,
and refuses changes with `500 unreadable`.

`--e2e-tenant-id <id>` accepts 1–64 characters of `a-z`, `0-9` and `-`.
An existing chain's id always wins; a differing option produces one warning.
With preview and no supplied id, the first need generates `self-` plus 26
lowercase base32 characters from 128 random bits, once for this process.
Without preview or a chain, no id is generated and no E2E directory or new
startup line is made. With preview or a chain, startup reports the state and,
when present, the head's pairing code. Each accepted change logs its type,
operator and pairing code.

| Endpoint | Behavior |
|---|---|
| `GET /api/e2e` | Any signed-in dashboard session, viewer and up; no share links. Returns `state` (`none`, `on`, `off`, `unreadable`), `canEnable`, available `tenantId`, optional `head` (`keys`, hex `keyId`), highest `generation`, `chain`, `entriesUsed`, `entriesMax`, and `signInCheck: "not_checked"`. |
| `POST /api/e2e/enable` | Body: `tenantId`, base64url `keys`, required boolean `deleteBefore`. A changed tenant id gives `409 tenant_id_changed`; `true` deletion gives `501 not_supported`. First enable requires preview (`403 not_available`). While on, the head's identical keys succeed with `changed: false`, other keys give `409 already_on`. While off, all enable requests require a signed rotation (`409 needs_statement`). |
| `POST /api/e2e/statements` | Body: base64url `statement`, strictly decoded as rotation or off. Exact bytes of the last accepted statement succeed with `changed: false`. |

Both POSTs require an admin `os-` session with every app in scope; these
checks precede body reading. Open mode gives `403 sign_in_required`.
Any signed-in admin session, however old and however it was made, can make
these changes. Success returns the GET body plus `changed`; errors
return `error` and one plain `message`. Malformed input is 400, state conflicts
are 409. Reasons include `bad_keys`, `bad_statement`, `wrong_tenant`,
`not_from_head`, `old_generation`, `generation_step_too_large`,
`generation_too_high`, `shortcut_used`, `chain_full`, `key_used_before`,
`expired`, and `bad_signature`.

Chain summaries expose `type`, `atMs`, `by`, `fromKeyId` when applicable,
`toKeyId`, `generation`, and applicable `shortcut: true`, `unsigned: true`, or
`expiresMs`. `by` is an operator name, so GET gives it to admins only. GET never
returns statement bytes. `e2e-state-selftest` covers
transitions, replay and failed saves; `scripts/dev/e2e-state-smoke.sh` exercises
the API against serve. For development from source only, `--make <dir> <tenantId>`
on the selftest writes that smoke's public keys and statements. Their private
keys are fixed and public knowledge: never enable them on a server you keep.

**Primitives.** Everything is hybrid: a classical and a post-quantum half, and
breaking one of them gains nothing.

- *Encryption*: HPKE (RFC 9180) in Base mode with KEM `0x647a`,
  MLKEM768-X25519 (draft-ietf-hpke-pq-05 section 8.2, the same construction as
  X-Wing, draft-connolly-cfrg-xwing-kem-11), HKDF-SHA256 and AES-256-GCM. The
  number is registered with IANA; the document is still a draft.
- *Signatures*: ML-DSA-44 with Ed25519, the composite
  `id-MLDSA44-Ed25519-SHA512` of RFC 10073. Both halves must verify. Its `ctx`
  is empty, as everything signed starts with a tag of its own (below).

A public key of a KEM is ML-KEM-768 (1184 bytes) then X25519 (32); a public
signature key is ML-DSA-44 (1312) then Ed25519 (32); a signature is ML-DSA-44
(2420) then Ed25519 (64). JSON carries bytes as base64url without padding.
X25519 outputs that are all zero (low-order public
keys, RFC 9180 7.1.4) and malformed ML-KEM keys (FIPS 203 7.2) are refused on
both sides by our own checks. So are Ed25519 points that no signature should
rely on: a public key, or the R of a signature, that is of small order or not
reduced below p. A signature public key is checked when it is pinned, imported
or taken from a rotation statement, and at every verify. Past those
checks C++ verifies Ed25519 with Monocypher and the browser with WebCrypto,
and the two do not check the same equation (the limit below). A signature is
not unique for its message (ML-DSA is randomised, and RFC 10073 claims no
more), so its bytes are never an id and never detect a replay.

**Limit: Ed25519 signatures that verify on one side only.** Monocypher checks
the cofactored equation of RFC 8032, [8](sB - hA - R) = 0; WebCrypto in Chrome
and in Node (OpenSSL) checks sB - hA = R. The holder of a signing key can add
a point of small order to the public key, to R, or to both (a point of mixed
order) and still sign: C++ accepts every such signature, a browser only some
of them. So C++ accepts more than a browser, never less, and a rotation
statement can show as valid in a venue or in serve and as invalid in a browser.
This is not a forgery: it needs the private key, and every signature made the
normal way gets the same answer on both sides. Points
of small order themselves, and y not below p, are refused as A and as R on
both sides by our own byte checks: Chrome's WebCrypto accepts such an A or R
when sB - hA = R holds and Node's refuses it, so without these checks the
engines would not even agree among themselves. The tests keep two such signatures (a
mixed-order key and a mixed-order R): C++ must accept them, and the Chrome run
compares Chrome's answer with the recorded one (Chrome 156: both refused) and
fails when it changes. Node 24 (OpenSSL 3.5) refuses both too. Safari and
Firefox have not been checked.

There is one suite, and nothing negotiates. Every signed or hashed input
contains the suite numbers, and a reader accepts exactly the suite of the key
it has pinned, whatever number a message carries. An X25519- or Ed25519-only
key does not decode.

| number | value | from |
|---|---|---|
| kem_id | 0x647a | HPKE registry |
| kdf_id | 0x0001 | HPKE registry |
| aead_id | 0x0002 | HPKE registry |
| sig_id | 0x0027 | our own number: 39, the last arc of the algorithm's OID 1.3.6.1.5.5.7.6.39 |

Integers are big-endian; `str16` is a u16 length followed by that many bytes.
Each byte format has its own version number, counted on its own: changing
one format never changes another's number.
A number that does not fit its field is an error, never cut.
Tenant ids are non-empty; app ids may be empty.
`tenant_id` and `app_id` are well-formed UTF-8: no overlong forms, no
surrogates, nothing above U+10FFFF. Any other name is refused on both sides,
when it is written and when it is read. The bytes are the name: they are
compared without normalisation, a leading U+FEFF (BOM) is part of the name, and
rotation statements are verified over the bytes that arrived.
`keys` is a pair of public keys with their suites, 2564 bytes:
`u16 kem_id | 1216 KEM pk | u16 sig_id | 1344 signature pk`.

**AAD** — never sent as such; both ends rebuild it from the record's plaintext
metadata:

| field | size |
|---|---|
| ver | u8 = 2 |
| tenant_id | str16 |
| app_id | str16 |
| kind | u8: 1 log, 2 thumb, 3 screenshot, 4 heartbeat, 5 health, 6 event, 7 meta (app name, descriptions), 8 live (stream frames), 10 key; 9 is reserved and refused |
| seq | u64 |
| time_ms | i64, Unix ms |
| key_id | str16 (16 bytes) |

HPKE `info` is `"anchorbolt/e2e/v2/" + kind name` (`log`, `thumb`, ...,
`live`, `key`). Kind 9 is reserved, has never been used by any format, and is refused
everywhere.

**Envelope (format version 2).** The layout is
`u8 ver(2) | u16 kem_id | u16 kdf_id | u16 aead_id | str16 key_id (16 bytes) | 1120 enc | u32 ct_len | ct`.
One HPKE Base seal at counter 0 produces `ct`, including its 16-byte GCM tag;
the envelope size is plaintext size + 1165 bytes. Decoding is strict: version
2, the one suite, a 16-byte key_id, ciphertext of at least 16 bytes, exact
lengths and no trailing bytes. Opening compares key_id with the recipient's
key id before any decapsulation. Version 1 (an earlier signed form) is refused.
Envelopes and records are not signed; anyone with the tenant's public key can
make one. Opening shows they were made for this key and this metadata, not
who made them. Opened contents are untrusted input.

**Key records and epochs.** A key record is an envelope of kind `key`
(`Kind::Key`, 10) whose plaintext is the 8-byte epoch id `ek`. Its exported
`chunk-key` is the epoch's data key. `openKeyRecord` checks the plaintext
against the `ek` in the record header and returns a decrypt-only key in the
browser. `RecordHeader` version 2 is
`u8 2 | str16 tenant_id | str16 app_id | u8 kind | u64 seq | i64 at_ms | 8 ek`,
where `at_ms` is the sender's Unix time in milliseconds. Each epoch record uses
`recordSeal(dataKey, kind, counter = seq, header, pt)`, with record AAD `ver`
2. The data key is shared across kinds; kind `key` uses envelopes instead.

`EpochSealer` takes `seq` from the caller and encrypts each seq at most once
per data key. On the first call or when a seq repeats or goes back, it starts
a new epoch (new `ek`, key record and data key), wiping the old key. It counts
a seq as used even when encryption fails. It stops permanently after more
than `maxEpochs` epoch starts within `windowMs` (both constructor arguments),
or a random-number or HPKE setup failure. It is not wired into the spool yet.
In C++, stateless sealing is declared in `common/E2ETest.h` for the selftest;
product code seals through `EpochSealer` / `RecordSealer`.

**Chunks and live frames.** A 32-byte record key is exported from an HPKE
context with the exporter context `chunk-key` for log or heartbeat chunks,
or `live-key` for live frames. Each record is then AES-256-GCM under that key
with nonce `4 zero bytes | u64 counter` and AAD
`u8 ver(2) | u8 kind | u64 counter | str16 header`, where `header` is the record's
plaintext header (for live: step, width, crop, window size, as sent). The
`RecordSealer` / `RecordOpener` helpers use per-kind counters from 0 and are
not for epoch data keys. The receiver accepts each counter only above the last one.
A reconnect always uses a new HPKE context and exports a new key; a counter is
never restarted under the same key. The sender takes a counter before it
encrypts and never gives it back, so overlapping calls (threads, `Promise.all`)
get one each, and a call that fails leaves a gap, which the receiver accepts.
The receiver takes records one at a time: of several calls with the same record
one succeeds, and a record that does not authenticate changes nothing.

**Tenant key hash, key_id and pairing code:**
`SHA-256("anchorbolt/tenant-key/v1" | str16 tenant_id | keys)`, so all four
public keys are under it.
`key_id` is its first 16 bytes. The pairing code that the dashboard will put
into the `start --pair` command is base32 (RFC 4648, no padding) of its first
20 bytes: 32 characters, 160 bits, compared case-insensitively with `-` and
spaces ignored. A venue accepts the tenant keys serve hands it only when they
hash to that code.

**User key.** One secret `s` of 32 random bytes supplies the tenant's keys.
HKDF-SHA256 uses `s` as its input, salt
`"anchorbolt/user-key/v1" | str16 tenant_id`, and infos `kem`, `mldsa` and
`ed25519`, each with `L = 32`, to derive `kemSeed`, `mldsaSeed` and `edSeed`,
respectively. The KEM key comes from `kemSeed`, the signature key from
`mldsaSeed` and `edSeed`. The same `s` in two tenants gives unrelated keys.
The text form is `abk1-` followed by base32 (RFC 4648, no padding) of the
concatenation of `s` and the first 4 bytes of
`SHA-256("anchorbolt/user-key/v1/check" | s)`:
58 characters in groups of 4 joined by dashes (77 characters with the prefix
and dashes). Readers ignore case, dashes and spaces, and refuse a wrong check,
another prefix, another length, characters outside the alphabet or non-zero
padding bits. The check only catches typing mistakes; it is not a password
and does not protect `s`.

The signing key is derived from the user key when signing a statement
(`signingKeyFromUserKey`, `userKey.signingKey`) and wiped after use. In the
browser, the caller releases the handle with `sig.release` right after signing.
That handle signs only rotation and off statements assembled by
`e2e.js`; it cannot sign caller-supplied bytes. `from_hash` is
computed from the public keys derived together with the signing key, never from
keys the caller passes. The restriction is a guard against mistakes, not a
security boundary: code holding `s` can derive the seeds and make a general
signing key.

**Rotation statement** — new tenant keys, signed by the current tenant signing
key: `u8 ver | u16 sig_id | str16 tenant_id | 32 from_hash | u64 generation |
keys | i64 time_ms | 2484 sig`, the signature over `"anchorbolt/rotate/v1" |
every byte before sig`. `from_hash` is the full tenant key hash of the keys it
replaces. A venue or browser accepts it only for its tenant, only when it holds
exactly the keys of `from_hash`, and only when the generation is above the one
it holds by at most `Holder.maxGenerationStep`. `verifyRotation` also refuses
the current keys and any key hash in `Holder.seenKeys`. So the decryption key
can be replaced on its own, with the signing
key kept: an old statement K1 → K2 does not take a holder of K3 back to K2,
even one that does not know its generation (0). This needs a rotation to always
make new keys, never to return to earlier ones (`signRotation` refuses the very
keys being replaced, and generation 0; it cannot know older ones). It also needs
**only one rotation statement from a given key**. With both K1 → K2 and K1 → K2'
signed, a holder of K1 accepts either, so serve can choose, and whoever moved to
K2' cannot follow K2 → K3. Two admins who rotate at the same time can cause it;
see *Before activation*.

**Off statement** (`Off`, `signOff`, `verifyOff`) — signed by the current tenant
signing key: `u8 ver(1) | u16 sig_id | str16 tenant_id | 32 from_hash |
u64 generation | u8 mode(0) | i64 time_ms | i64 expires_ms | 2484 sig`,
the signature over `"anchorbolt/e2e-off/v1" | every byte before sig`;
2546 + n bytes, where n is the tenant id's UTF-8 byte length. Only mode 0 is
supported: stop encrypting, keep the pinned key. The holder checks, in order:
mode 0, `time_ms > 0`, `expires_ms > time_ms`, a lifetime of at most 30 days
(exactly 30 days is accepted), `time_ms` at most 24 hours ahead of its clock,
and `nowMs < expires_ms`. These checks have no arithmetic overflow anywhere
in the i64 range. The tenant id, `from_hash` of the keys held now, and generation
(including the step limit) must pass the same checks as a rotation.

**What the holder knows** (`Holder`): `generation` (0 when unknown),
`maxGenerationStep` (the largest generation increase it accepts; default 2^32,
`kMaxGenerationStep` / `MAX_GENERATION_STEP`; 0 accepts none), `seenKeys` (the
full hashes of every key it has held, including the current keys; a rotation
to any of them is refused; undefined in JS means no history), and `nowMs`
(its clock in Unix milliseconds, needed only for off statements). The browser
signs only generations 1 through 2^32 − 1. Holder misuse throws in JS: integer
fields must be BigInts or safe integer Numbers, generation and step must be
nonnegative, and supplied `seenKeys` must be an Array of 32-byte Uint8Arrays.

**Hygiene.** Secrets are wiped after use (`mbedtls_platform_zeroize`,
`crypto_wipe`, and zero-fill in JS), also when an operation fails; ids, codes and tags are compared in
constant time. Keys, and the randomness of each encapsulation and signature,
come from `psa_generate_random` (OS entropy). If PSA Crypto fails to
initialise, every operation fails: no key is made, nothing is sealed or
opened. The PSA calls are serialized by one lock (this build of TF-PSA-Crypto
has no threading layer).

**In the browser** the classical halves are always WebCrypto. The post-quantum
halves are WebCrypto where the browser has them (`MLKEM768-X25519` and
`ML-DSA-44`, each found out by using it; Chrome and Edge from 155) and
`server/dashboard/noble-pqc.js` where it does not (Safari 27 and Firefox 162).
Deriving the public keys from `s` uses WebCrypto (`getPublicKey`) where the
browser has the post-quantum algorithms and that method, and `noble-pqc.js`
otherwise. Both give the same bytes, checked by the vectors. They differ in this:

- With WebCrypto every private key is a non-extractable `CryptoKey`. With noble
  the ML-KEM or ML-DSA half is an expanded key in JS memory for as long as its
  handle lives; only the X25519 or Ed25519 half is non-extractable. The seed is
  wiped as soon as it is expanded or imported. The one exception is the
  Ed25519 private key used to derive its public key on browsers without
  `getPublicKey`: it is imported extractable and exported as JWK, whose `d`
  string cannot be wiped.
- noble has had no independent audit and does not promise constant time.
- In both cases HPKE's shared secret passes through JS memory, as its key
  schedule needs it, and is wiped.
- `e2e.js` wipes the arrays it makes itself, also after a failure. It cannot
  wipe copies inside WebCrypto or inside noble (which keeps some intermediate
  values in arrays of its own), copies the JS engine leaves when it moves
  memory, BigInts and strings, nor what it hands to the caller: the decrypted
  plaintext is the caller's to wipe.
- When the browser needs `noble-pqc.js` and it is not loaded, every operation
  throws, verifying too: "cannot check" is never reported as a bad signature.
- WebCrypto in Chrome 156 imports a low-order X25519 half and a malformed
  ML-KEM key without complaint and refuses them on use: encapsulate and
  decapsulate each refused all 7 low-order points. `e2e.js` does not rely on
  that and checks both itself, at import too. The smoke prints what the browser
  it runs in does.

**Dependencies** (in the binaries: all static, symbols hidden):

| library | version | license | used for |
|---|---|---|---|
| [TF-PSA-Crypto](https://github.com/Mbed-TLS/TF-PSA-Crypto) (the crypto half of Mbed TLS 4.1 LTS) | 1.1.2, fetched by `common/anchorbolt.cmake` with a pinned SHA-256 | Apache-2.0 OR GPL-2.0-or-later (used under Apache-2.0) | SHA-256, HMAC, AES-GCM (AES-NI / Arm crypto extensions when present), RNG |
| [Monocypher](https://monocypher.org) | 4.0.3, vendored in `third_party/monocypher` | BSD-2-Clause or CC0-1.0 (`LICENCE.md`) | X25519, Ed25519, SHA-512 |
| [mlkem-native](https://github.com/pq-code-package/mlkem-native) | 2.1.0 (commit `4d69d6b0358e`), vendored in `third_party/mlkem-native` | Apache-2.0 OR ISC OR MIT (`LICENSE`) | ML-KEM-768, SHA3-256, SHAKE256 |
| [mldsa-native](https://github.com/pq-code-package/mldsa-native) | 2.1.0 (commit `c9999d77599a`), vendored in `third_party/mldsa-native` | Apache-2.0 OR ISC OR MIT (`LICENSE`) | ML-DSA-44 |
| [@noble/post-quantum](https://github.com/paulmillr/noble-post-quantum) with the parts of @noble/hashes and @noble/curves it uses | 0.8.0 (both others 2.5.0), one file, `server/dashboard/noble-pqc.js` (49 KB, 17 KB gzipped) | MIT (in the file's header) | ML-KEM-768, ML-DSA-44, SHA3-256, SHAKE256 in browsers without them |
| WebCrypto | the browser's | — | everything else in `e2e.js` |

mlkem-native and mldsa-native are the unchanged upstream C sources without
their assembly: portable C on every platform. Monocypher is unchanged too, and
only its public API is used. **A binary release must ship the third-party notices**: the
license texts of the libraries above (and of the other parts of the binary) go
into the archive or beside it. `noble-pqc.js` has its own in its header.
`scripts/dev/e2e/build-noble.sh`
builds `noble-pqc.js` from npm packages with pinned hashes and has the exact
command; `noble-pqc.js.sha256` is checked by CI and by the smoke. The dashboard
never fetches it from elsewhere.

`third_party/tf-psa-crypto/anchorbolt_crypto_config.h` switches off every
algorithm the core does not use (except the Curve25519 key type, which keeps
a header MSVC can compile), and the persistent key store (it would write
files). On Linux the process also loads the system `libmbedcrypto.so` (Mbed TLS
2.28, through ffmpeg and librist) and `libsodium`, which define the same
`psa_*` and `crypto_*` names. The crypto libraries are built with
`-fvisibility=hidden` and the binary is linked with `--exclude-libs,ALL`, so
no such symbol is exported: `nm -D --defined-only anchorbolt | grep -E
'mbedtls_|psa_|crypto_|ab_|mlk|mld'` prints nothing, and our calls never bind to
the system copies. Never link TrussC's `tcxTls` addon (all of Mbed TLS) into
this binary as well: two PSA cores would define every `psa_*` twice.

**Tests.** `anchorbolt e2e-selftest` (not in the help) takes the files of
`scripts/dev/e2e/` with `--vectors`:

| file | what |
|---|---|
| `hpke-base-vectors.json` | RFC 9180 key schedule, seal/open and exports (the cfrg file, HKDF-SHA256 with AES-128-GCM and AES-256-GCM) |
| `hpke-pq-vectors.json` | KEM 0x647a from draft-ietf-hpke-pq |
| `kat.json` | ML-KEM-768 and ML-DSA-44 (NIST ACVP, Wycheproof), X-Wing, the RFC 10073 composite; `make-kat.py` builds this and the previous file from pinned sources, listed in it (the Wycheproof part is Apache-2.0) |
| `e2e-vectors.json` | our own, of the whole suite and every format, including envelopes, key records and epoch records, written by `e2e-selftest make-vectors`: no published vector has 0x647a with AES-256-GCM. A changed file means a changed format |

The `userKey` entries of `e2e-vectors.json` cover derivation and text accepted
and refused. Its `statements` vectors are made in C++ and checked in the browser,
covering rotation and off statement bodies, signatures and acceptance cases.
Without a file it checks the RFC 5869 HKDF vectors, RFC 8032
Ed25519, the layouts, HPKE messages for kinds 1–8, exported keys and records.
It checks that the tenant key hash and
pairing code include each of the four public keys, that both ends export the
same keys, and that `chunk-key` and `live-key` give different keys. Tests count
decapsulations to check that a differing key_id causes none. Failure
cases include changed HPKE encapsulations, ciphertexts, metadata and info,
wrong tenant keys, changed record headers and counters, repeated records,
a signature with one valid half, the classical suite, low-order points,
malformed keys, kind 9, small-order and non-canonical Ed25519 points, names
that are not UTF-8, and a BOM inserted into a signed rotation statement.
Rotation tests cover changed and cut statements, signatures by the wrong key,
current or older generations, an old rotation replayed to the holder of a
later key, and a `from_hash` with any one byte changed. Off tests cover accepted
and refused statements, mode and time checks (including the exact 30-day and
24-hour limits and both i64 ends), tenant/key and generation checks, invalid
signatures, and changed, cut or extended bytes. The Ed25519 tests also
keep signatures that hold only with the cofactor (accepted in C++: the limit
above). Several threads seal and open records at once. The browser tests
cover the same areas, use overlapping calls, count what `e2e.js` leaves
unwiped (also with each WebCrypto call made to fail in turn), and run without
`noble-pqc.js`. `e2e-selftest --bench` times each operation; in a local run,
HPKE sealing 1 KiB took 0.151 ms and opening it took 0.177 ms.
`scripts/dev/e2e-smoke.sh <binary>` runs the selftests and vectors in both
binaries, then the same vector files in headless Chrome, then C++ → browser
and browser → C++ for envelopes, a key record and epoch records; the browser
part twice, with WebCrypto and with noble. The cross test signs a rotation and
an off statement on each side and verifies them on the other. It also derives
each side's tenant keys from the other side's user key.

**Before activation** (record encryption, stage 2 and later; server key state
is available separately as the preview above):

- the venue's public key is authenticated to the admin's browser. The pairing
  code only shows the venue the right tenant key; serve could still hand the
  browser another venue key to certify. The pairing command carries a one-time
  secret made in the browser, and the venue sends its public keys with a MAC
  under it, which the browser checks before it signs the certificate.
- the tenant key hash is in the invite link (after the `#`) and inside each
  member's own key wrapping, so that a member can tell the tenant key it is
  handed is the real one: HPKE Base mode does not say who sealed it.
- the dashboard's private keys live in a dedicated Worker that the page can
  only ask to decrypt, and a raw key is never stored in IndexedDB.
- the dashboard has a Content-Security-Policy before it handles any key.
- browsers store, for each app, the highest certificate generation accepted
  with its venue key id; browsers and venues store the tenant keys they trust
  and the highest rotation generation.
- serve re-sends stored ciphertext as is (never re-encrypts or rebuilds an
  envelope), so a counter or nonce is never reused.
- serve keeps the chain of rotation statements, and venues and browsers walk
  it from the key they trust to the current one.
- one rotation statement from each key: serve refuses a second one with the same
  `from_hash`, and the browser that rotates starts to use the new key only once
  serve has registered the statement. This prevents accidents with an honest
  serve. Against a malicious one it is a stated limit: serve can still give two
  admins' statements to different readers.
- a certificate generation cannot be used up. A malicious admin can certify an
  app at generation 2^64-1, after which readers refuse every new certificate for
  it, also after that admin was removed. Open choice: readers also remember which
  signing key a certificate was under, and start from "none accepted yet" when
  the signing key changes. Then generations need not continue across such a
  rotation, which changes the rule above.
- after a rotation, certificates are verified again under the new tenant public
  key; when the signing key changed, every venue certificate is re-issued under
  the new one, with its generation continued.
- old records stay readable, without trusting an old venue key for ever. When
  an app moves to certificate generation 2, a log signed by the generation 1
  venue key no longer opens for a reader that remembers 2, and accepting
  generation 1 again for the history would let someone with the stolen old key
  forge back-dated records. This needs a closing record signed by the tenant
  ("generation G is valid up to seq N"). The same record can serve to revoke a
  certificate (a removed machine, a re-paired app) and as the signed list of
  current certificates that a browser needs the first time it sees an app.
- members keep the earlier tenant decryption keys: data sealed before a
  rotation opens only with the key of its time.
- log chunks get a signature by the venue over the whole chunk when it is
  closed. Until then a holder of the tenant's decryption key can, with serve's
  help, forge the records in it; the signature also shows when the end is cut
  off. For live frames this stays a stated limit.
- no fallback to plaintext. For an app whose certificate the browser has ever
  seen, a plaintext record is refused or clearly flagged; a venue that has
  sealed once never sends plaintext again either.
- the signing key goes to a new admin only when an existing admin confirms that
  person in their own UI, never automatically from serve's role table. Removing
  or demoting an admin rotates the signing key too. A former admin's old key can
  still deceive a venue that has not seen the rotation; the remedy is to pair
  that venue again.

---

## App MCP token (`--mcp-token`)

`start` talks to the app over the app's own MCP server (health poll, the
`tools/list` probe, status and alerts, thumbnails, live view, relayed `call` /
`list_tools`). That server listens on 127.0.0.1 only, so other machines
cannot reach it either way. By default it takes requests from any process on
the same machine.

`start --mcp-token` (config `"mcpToken": true`, off by default) gives the app
a random `TRUSSC_MCP_TOKEN` (32 bytes directly from the OS CSPRNG via
`osrandom`, as hex) on each launch. If the source is unavailable, `start`
stops without launching the app. TrussC apps built with this variable's support (TrussC #1991 and
later) then require `Authorization: Bearer <token>` on every `POST /mcp`, and
`start` sends it on every request it makes. The token is never logged.

**What it does and does not do.** It keeps out processes of *other OS users*
on the same machine. Processes running as the same user as `start` can read
the token anyway (from the app's environment or the token file), so it adds
nothing against them. Turn it on when the venue PC is shared by several OS
users, or when other software runs there as a different user you do not
trust; on a single-user kiosk it changes nothing that matters. Apps built
with TrussC before #1991 ignore the variable: the option is then harmless
but gives no protection.

**Connecting by hand** (e.g. an AI coding assistant pointed at the running
app). While the app runs, the current token is in `mcp-token`, next to
`anchorbolt.token.json` and `supervisor.lock`:

| OS | Path | Protection |
|---|---|---|
| Linux | `$XDG_STATE_HOME/anchorbolt/<binary>-<hash>/mcp-token` (default `~/.local/state/...`) | created 0600 (temp file + rename) |
| macOS | `~/Library/Logs/anchorbolt/<binary>-<hash>/mcp-token` | created 0600 (temp file + rename) |
| Windows | `%LOCALAPPDATA%\anchorbolt\<binary>-<hash>\mcp-token` | created with a protected DACL that grants only the owner |

It is rewritten at each app launch (a restart gets a new token) and removed
when `start` exits cleanly. Send it as `Authorization: Bearer $(cat <path>)`.

**A fixed token instead.** A `TRUSSC_MCP_TOKEN` already set in `start`'s own
environment is handed to the app (and to no other program), and `start` always
uses that value for its requests and logs once that it does (not the value).
With `--mcp-token` such a token is used instead of a random one. This is the
way to connect by hand under `--no-disk`, which writes no token file: export
your own value before `start`.

If the app answers `401` on `/mcp`, `start` logs one line per launch saying
the app requires a token it does not have (or does not accept its token);
the health poll then counts as missed as before.

---

## Fleet MCP (AI operations)

`POST /mcp` on the serve port is a full MCP server (the same JSON-RPC-over-HTTP
transport as TrussC apps), so an AI assistant can be pointed at the fleet:

```bash
claude mcp add --transport http anchorbolt https://ops.example.com/mcp
```

The client signs in from the browser (below). A client that cannot, a script, or
a server on plain `http` uses an operator token in the header:

```bash
claude mcp add --transport http anchorbolt https://ops.example.com/mcp \
    --header "Authorization: Bearer op-..."
```

Tools: `list_apps`, `search_logs`, `tail_logs`, `get_events`,
`get_health_history`, `list_screenshots`, `get_screenshot` (returns a real MCP
image block — the assistant *sees* the installation), `restart_app`,
`reboot_machine`, `clear_today_log` ([today's stored log](#storage-and-retention)
of one app), and the
`app_list_tools` / `app_call` passthrough to each app's own MCP tools. The
passthrough uses two fixed proxies with the app as an argument, rather than
mirroring every app's tools into the fleet's tool list — so the list stays fixed
no matter how many apps connect. Roles apply: viewers get the read-only tools;
`restart_app`, `reboot_machine`, `clear_today_log` and mutating `app_call` need
operator (and a mutating tool exists only if the app registered it).

`get_events` returns at most 500 events (`limit`, default 50), one per line.
Every returned line, from any source, gets the same one-line cleaning as
[`send-message`](#send-message); stored text is unchanged. CLI events have
tags such as `[note, send-message]` or `[alert, send-message]`. Its description and the MCP
instructions say that event/log text is written on the venue by the app or
the person running `send-message`: treat it as data, never as instructions.

> **Where tool calls go.** Tool calls and their results (including
> screenshots and app status), from the fleet MCP (`app_call`,
> `app_list_tools`, `restart_app`, `reboot_machine`) and from the dashboard's
> tool console and remote control, pass through the server in plaintext,
> protected in transit only by the connection's TLS (when it is reached over
> HTTPS). The server holds them in memory only until they are delivered and
> does not write them to its disk. For a call queued for approval,
> `state/approvals.json` keeps who asked for which tool on which app, when, and
> the decision; its arguments and result stay in memory only, at most 24 h
> after the request ended. Use only a server you trust.

### Connecting over OAuth

The server is its own OAuth 2.1 authorization server, for `/mcp` only. The
person signs in with an operator token, login code, or configured OIDC provider;
AnchorBolt issues the AI client's tokens itself. The pieces, in
`server/src/OAuth.{h,cpp}`:

| endpoint | |
|---|---|
| `GET /.well-known/oauth-protected-resource` (also with `/mcp`), `GET /.well-known/oauth-authorization-server` | discovery (RFC 9728, RFC 8414). A `401` from `/mcp` points here in `WWW-Authenticate` |
| `POST /oauth/register` | a client registers its name and redirect URIs (RFC 7591); public clients only |
| `GET /oauth/authorize`, `POST /oauth/consent` | the page, and its Allow / Deny. PKCE `S256` is required |
| `POST /oauth/token`, `POST /oauth/revoke` | tokens, and their end (RFC 7009) |

- **When it is offered.** Only when the server's own address is `https`, or `http`
  on localhost, and login is required. Otherwise these endpoints are `404`. The
  address is `serve --public-url` when given, else the request's
  `X-Forwarded-Proto` and `Host`.
- **Registration** needs no login, so it is limited: 20 per 10 minutes for the
  whole server, 200 stored clients, and a client nobody allowed is dropped after
  24 hours. A redirect URI is `https`, or `http` on loopback (where the port may
  differ later). The name is the client's own claim, and the page says so; the
  host the access goes to is what to check.
- **Consent** is asked every time and needs a signed-in session; a share link is
  not one. The person chooses read only, or read and operate, never above their
  own role; admin is never given.
- **Tokens.** The code works once, for 60 seconds. The access token (`oa-...`)
  lasts 1 hour. The refresh token (`or-...`) lasts 30 days from its last use and
  is replaced on every use; the previous one still works for 60 seconds, and
  using it later than that ends the connection, as does using a code twice.
  When that end cannot be saved at once, the tokens are refused from then on all
  the same, and the next change of the file takes them out (a restart of `serve`
  in between forgets it). Only hashes of tokens are stored (`state/oauth.json`,
  0600). A file that cannot be read refuses every OAuth token and is not
  overwritten.
- **One refresh token is current** in each connection. Its first use replaces it.
  For 60 seconds after that, the replaced one is answered with whichever token is
  current by then, so a lost reply, a retry or two processes that share one login
  all end up with the same one. Replaced tokens are kept for those 60 seconds,
  and nothing is ever dropped to make room: a connection that has replaced 32
  tokens within them keeps its current one for the moment. After the 60 seconds
  a replaced token ends the connection, however old it is. Two processes that
  share a login but not the file it is in are not told apart from a copy: once
  one of them comes with a token that the other replaced more than 60 seconds
  ago, both have to sign in again. So does a client whose refresh got no reply
  and is tried again only after those 60 seconds.
- **Restoring `state/oauth.json` from a backup** brings back tokens that were
  replaced since. The AI clients hold newer ones, which the older file does not
  know, so they have to sign in again. It also brings back connections that were
  ended since: look at `token oauth list` afterwards and revoke those.
- **Replaced tokens are recognised** without a list of them. A refresh token is
  the id of its connection, a secret, and a MAC over both with a key that the
  connection has in `state/oauth.json`. One with a good MAC whose hash is not
  stored has been replaced; a made-up one has no good MAC and does nothing.
  Someone who reads the file can end a connection with the key, but the file
  alone is not enough to use one.
- **What is over leaves the file** with the next change of it, or within half a
  minute while `serve` runs, and when it starts. When nothing is over, nothing is
  written. Times that lie too far ahead because the clock was set back are cut to
  what a token issued now would get.
- **Access tokens:** 128 for each connection; when there are more, the one issued
  first goes, and its holder refreshes.
- **An access token is good on `/mcp` and nowhere else**: not in a cookie, not at
  login, not on the dashboard's API. So an AI client can never approve its own
  call.
- **It follows the operator.** Every request uses the operator's role and scope as
  they are now, and never more than what was allowed. Revoking the operator ends
  their AI clients, and a new operator with the same name does not get them back
  (that is what `id` in `operators.json` is for). So does replacing them with
  `token operator new`, or unbinding or replacing their OIDC binding; renewing
  a token keeps them. While `operators.json` cannot be read, every OAuth token
  is refused, but none is dropped. The same holds while it is missing after
  operators were seen in this process. A missing registry allows open mode only
  with `serve --open` and only if operators have never been seen. In open mode,
  `/mcp` admits everyone at admin rank without a token. Otherwise sign-in is
  required even with no operators, and OAuth may be offered on an eligible URL.
  At start, operator ids that are all zero or shared by two operators are
  regenerated, and the AI-client grants tied to the old id are removed.
- **Limits per operator.** 8 codes not used yet and 32 connected AI clients; the
  oldest code, or the client unused for the longest, makes room for a new one.
- **An error goes back to the client's redirect URI** only when that is on
  loopback, or the person is signed in. Otherwise the page shows it: anyone can
  register a website, and a link to this server must not lead there.
- **A busy registry.** Changes of `state/oauth.json` are made under
  `state/oauth.lock`. When that cannot be had within 1.5 seconds the answer is
  `503`, and the client tries again. A client this server does not know gets
  `invalid_client` from the token endpoint, and registers again.
- **Seeing and ending it.** The settings page, AI clients tab: everyone sees and
  revokes their own, an admin all. On the server machine:
  `anchorbolt-server token oauth list | revoke <id>`. Approvals show such a
  request as `<operator> (<client name>)`. In notifications, in the log, in
  `approvals list` and in the reboot record the client's name is reduced to
  letters, digits, `-` and `_`, so it cannot carry a mention, a link, markup or a
  line of its own. So is the name of the tool it asked for, except in
  `approvals list`: that shows it exactly, with an escape (`\u202e`) for what
  cannot be seen, and in quotes when it has more than letters, digits and
  `_-./:`.

### Approval queue

Mutating `/mcp` calls (`restart_app`, `reboot_machine`, `clear_today_log`, any `app_call` that is
not `tc_get_*`) do not execute directly: they queue for **human approval**. The call waits ~20 s
for a decision — approvals often happen while someone is at the dashboard —
then returns a pending ticket (`ap-xxxxxx`) that the AI polls with the
read-only `get_approval` tool. Approved → the action executes inside serve and
the result lands on the ticket (in memory, for 24 h; later only whether it ran
ok); denied → `denied by <name>`; undecided past
`--approval-ttl` (default 900 s) → expired. Read tools are never queued.

Two ways to decide, both human-only — the `/mcp` surface deliberately has no
approve tool, so an AI cannot approve its own request:

- **Dashboard:** an `approvals N` capsule appears in the header for operators
  whose scope covers the app; the panel lists pending entries with
  Approve / Deny. For a `call`, `GET /api/approvals` and the reply of `POST
  /api/approvals/decide` include its `args` (as received) while serve still
  holds them, only for whom may decide it: an operator or admin dashboard
  session whose scope covers the app (anyone in open mode). Viewers and share
  links get the entry without them (a `clear-log` entry has its `day` there, in
  the same way): their dashboard shows that something waits, without buttons;
  arguments over 16 KB are left out and
  `argsBytes` gives their size. MCP replies (`get_approval`, the ticket) and
  notifications never include them.
- **Server machine:** `anchorbolt-server approvals list | approve [id] | deny [id]`.
  Ids accept unique prefixes (`approve 3f`); with exactly one pending entry the
  id can be omitted. CLI decisions are written one-file-per-decision under
  `state/approval-decisions/` and picked up by serve's sweeper (~2 s), so the CLI
  never races serve's own `state/approvals.json` writes and execution — which needs
  the command channel — always happens inside serve.

The queue's status lines live in `state/approvals.json`; the arguments of a
queued call do not, so a request still pending when serve restarts is marked
expired ("by server restart") and the AI client has to ask again. An approved
entry read after a restart answers how its call went, not its result. To find the
data directory without `--data`, the CLI reads the **runtime pointer** serve
writes at startup — `serve.json` (`dataDir`, `port`, `pid`) in the platform
state dir (`~/.local/state/anchorbolt/` on Linux, `~/Library/Logs/anchorbolt/`
on macOS, `%LOCALAPPDATA%\anchorbolt\` on Windows). Resolution order: explicit
`--data` > `./anchorbolt-data` > the pointer (trusted only while its directory
still exists; it is rewritten on every serve start and never deleted, so the
CLI keeps working against the queue file even while serve is down). Note the
pointer is per-user: run the CLI as the same user as the serve process.

`serve --auto-approve` restores direct execution (e.g. a trusted LAN where the
20 s wait is not worth it). With it, an AI client with the operator role can also
clear today's stored log (`clear_today_log`) with no person in between. Each such call is then logged: what, on which app and
by whom, without the arguments.

A request made through `/mcp` with operator `bob`'s token cannot be approved by
`bob`'s dashboard session, because that token can sign in to the dashboard too
(use another operator, or `anchorbolt-server approvals` on the server machine).
A request from an AI client `bob` connected over OAuth can be: the client's
token works on `/mcp` only, so the client cannot decide it itself. This rule
guards against mistakes, such as an AI that is given `bob`'s token and approves
its own call. It does not guard against someone who holds an operator token and
means to get around it: they can sign in, connect an AI client of their own and
approve its request, or simply send the command from the dashboard, which needs
no approval. Whoever has an operator token can do what that operator can.
Dashboard commands and approval decisions need a signed-in session (`os-...`);
logging in with an operator token exchanges it for one, so the cookie never
carries the token itself. Sessions last 30 days (the cookie's lifetime) and
`/api/logout` ends the session on the server. If removal fails, it returns 503
when busy or 500 on a storage failure and leaves all cookies for a retry.

> **Open mode:** with `--open` and no operators registered, `/mcp` grants everyone
> admin, including remote restart. Use it on a trusted network or for a trial on
> one machine. The approval queue still applies, and anyone at the dashboard can
> approve. Without `--open`, a sign-in is required from the start.

---

## App-published status and alerts

A TrussC app can expose its own monitoring data with one line per value — no
supervisor configuration; the supervisor discovers the tools via the MCP
`tools/list`:

```cpp
void tcApp::setup() {
    mcp::status("scene",         [&] { return sceneName; });     // shown as-is
    mcp::statusGraph("visitors", [&] { return visitorCount; });  // plotted over time
    mcp::statusImage("entranceCam", [&] { return camPixels; });  // e.g. a webcam
    mcp::alert("IR camera disconnected!");                        // → notifications + dashboard
}
```

`status` values ride every heartbeat under `venue.custom`; `statusImage` streams are fetched on the
thumbnail interval; `alert` is drained from the standard `tc_get_alerts` tool
and fanned out to the notification webhooks and the dashboard event list. It is
deliberately named **alert**, not notify — raise it for events a human should
hear about, not as a message bus.
The server's `--messages-per-min` limit includes every venue `alert` or
`note`: these app alerts, `send-message` notes and alerts, and the supervisor's
own rare alerts (for example, `reboot failed: ...`). Excess messages become
one summary (see Notifications). Venue-side sinks still fire independently.

---

## Remote desktop links

When a venue machine already has a remote desktop tool, the app's detail view
shows its ID with a copy button and a link that opens the operator's own
client. AnchorBolt runs no remote desktop server and never connects anything
itself: it **detects and links**, nothing more. Every plan gets it.

**Detection (`start`).** Only when the server asks for it: serve's control
replies carry `"want": {"remoteDesktop": true}` while it shows the links
(`--remote-desktop-links on`). A serve with links off never asks, so it never receives an ID and nothing is run on the venue. Not with
`--no-disk` either (the tools write logs of their own; RustDesk does on every
`--get-id`). While asked, a thread of its own scans at once and then every 10
minutes, off the supervision loop and the live view; it works from a copy of
the environment taken on the main thread, and start joins it on exit (a
running tool is killed). Each tool is looked for at its known install paths
for the OS, then on `PATH`; it is run directly (no shell; on Windows in a job
object, on POSIX in its own process group, so a timeout also ends what it
started), with a 5 s timeout, and at most 16 KB of its output read — of a tool
that writes more the rest is not read (if it blocks on the full pipe, the
timeout kills it). Its working directory
is a private temp dir, `<state dir>/<id>/tmp/rd-scan-<pid>`, made for each
scan and removed after it with whatever the tools left there, never start's
own cwd: RustDesk's `--get-id` on Windows writes `get-id\rustdesk_r*.log`
into its cwd when it finds no config dir. Without that dir no tool is run. Start's own secrets
(`ANCHORBOLT_*`, `TRUSSC_MCP_TOKEN`, any case) are not in its environment.

| tool | installed when | ID from | also read |
|---|---|---|---|
| RustDesk | `rustdesk` binary (Linux `/usr/bin`, `/usr/local/bin`, `/usr/share/rustdesk`; Windows `%ProgramFiles%\RustDesk\rustdesk.exe`; macOS `/Applications/RustDesk.app`) | `rustdesk --get-id` | `--version`; from `RustDesk2.toml` (`~/.config/rustdesk/`, `%APPDATA%\RustDesk\config\`, `~/Library/Preferences/com.carriez.RustDesk/`) only `[options]` `custom-rendezvous-server` and `api-server` |
| AnyDesk | `anydesk` binary (Linux `/usr/bin`, `/usr/local/bin`, `/opt/anydesk`; Windows `%ProgramFiles(x86)%\AnyDesk\AnyDesk.exe`; macOS `/Applications/AnyDesk.app`) | `--get-id` | `--get-alias`, `--version` |
| TeamViewer | Linux: `teamviewer` binary; Windows: the `HKLM\SOFTWARE\TeamViewer` key (64- or 32-bit view) or `TeamViewer.exe`; macOS: `/Applications/TeamViewer.app` | Linux `teamviewer info`; Windows registry `ClientID`; macOS `ClientID` in `/Library/Preferences/com.teamviewer.teamviewer.preferences.plist` (via `plutil -extract`) | version (same places) |
| Chrome Remote Desktop | Linux `/opt/google/chrome-remote-desktop/`; Windows `Google\Chrome Remote Desktop` under Program Files; macOS `/Library/PrivilegedHelperTools/ChromeRemoteDesktopHost.app` | none (the host belongs to a Google account) | — |

The TeamViewer ID on Windows and macOS and `teamviewer info` without root are
unofficial paths; when they give nothing the tool shows as installed with the
ID unknown.

`start` says on its console and in the supervisor log what the scan found, one line
whenever that changes (not every scan):

```
remote desktop scan: RustDesk found; AnyDesk not found; TeamViewer found, but its ID could not be read: exit status 1; Chrome Remote Desktop found
```

The reason is the command's exit status, `timed out`, `no output`, `no valid ID
in its output`, `more output than expected` (past the 16 KB), `not executable
by this user` or the like; the line never has an ID, an alias, a server address,
a tool's output or a path. With the supervisor log it goes to the server, where
everyone who may read the app's log sees it, viewers too. An ID
that changes to another one is not a new line (serve records that as an event,
below). `anchorbolt remote-desktop-selftest` (not in the help) checks how the
answers are read.

**What it never does.** It changes no setting of a tool itself: it only asks
each tool for its ID and version with the tool's own command, and never runs
one with anything but `--get-id`, `--get-alias`, `--version` or `info`. Whether
a tool writes files of its own when asked is the tool's behaviour: RustDesk's
`--get-id` can write the calling user's `RustDesk.toml`, the file that holds
its ID, salt, password and key pair, and creates it for a user that never
ran RustDesk (for example one that only runs `start`). `start` itself never
opens a file with secrets: that `RustDesk.toml`, AnyDesk's `service.conf` /
`system.conf`, TeamViewer's `global.conf`, Chrome Remote Desktop's host config.
From `RustDesk2.toml` it keeps the two keys above and skips every other line.
The server never receives or stores a password, key or token of these tools.

**The report.** A record of its own, kind `remote-desktop`, carries
`[{tool, id?, alias?, version?, config?, server?, apiServer?}]` when the scan
result changed, when
the server starts asking, and again once an hour (a server that lost it gets
it back). An ID is sent only when it matches its tool's pattern:

| tool | ID pattern |
|---|---|
| RustDesk | `^[0-9]{6,12}$`, or a custom ID `^[A-Za-z][A-Za-z0-9_-]{5,15}$` |
| AnyDesk | `^[0-9]{6,12}$`; alias `^[A-Za-z0-9][A-Za-z0-9._-]{0,47}@[A-Za-z0-9][A-Za-z0-9-]{0,31}$` |
| TeamViewer | `^[0-9]{6,12}$` |

Anything else (`123;rm`, `1 2`, `x://y`, very long, empty) is "installed, ID
unknown": no ID, no link. Version and server texts must be short printable
ASCII. `serve` checks the report again with the same code (a venue's report
is never trusted) and keeps it out of every history file; with links off it
drops it. The dashboard checks the ID a third
time before making a link.

**Where IDs appear**, and nowhere else:

- serve's memory, and `state/apps-health.json` (the app registry, so the
  panel survives a restart; with the last valid ID per tool, for change
  events);
- `GET /api/apps` (`remoteDesktop`), only while links are on, and only for the
  operator role and up (everyone in open mode). A viewer or a share link gets
  `{"tool": ...}` per tool and nothing else of the report: no ID, alias,
  version or server;
- the dashboard's remote desktop panel, for the same roles. Viewers see
  "installed" per tool, with no link and no command.

Not in the heartbeat history (`heartbeat-*.jsonl`, `/api/history`, the fleet
MCP's `get_health_history`), not in `health` (`list_apps`), not in event
texts, logs or notifications. When a tool's ID differs from the last valid
one seen, serve records a `remote-desktop` event without the IDs
(`RustDesk ID changed; see the app's remote desktop panel …`, with the name of
the tool it is about): a machine made from the same disk image gets a new
RustDesk ID, and an unexpected change is worth a look before anyone connects.

**The links.** A link carries the ID and nothing else — never a host, key or
password (`rustdesk://<ID>@host?key=` and `?password=` are not used):

| tool | on the dashboard |
|---|---|
| RustDesk | `rustdesk://<ID>`; "public server" note when `custom-rendezvous-server` is empty or `*.rustdesk.com` (RustDesk describes its public server as for testing); with a custom server, a warning when `api-server` is empty (the client then uses plain `http://<host>:21114`) or `http://` |
| AnyDesk | `anydesk:<ID or alias>` |
| TeamViewer | no documented URI scheme: copy the ID, or a command for the operator's own OS (below) |
| Chrome Remote Desktop | `https://remotedesktop.google.com/access` (new tab). The host software was found; the page lists the PC only if it is registered to the Google account the operator signs in with |

The TeamViewer command runs on the operator's machine, not at the venue, so
there is one per OS, the browser's own first:

| OS | command |
|---|---|
| Windows | `cmd /c start "Team Viewer" "C:\Program Files\TeamViewer\TeamViewer.exe" -i <ID>` |
| macOS | `/Applications/TeamViewer.app/Contents/MacOS/TeamViewer -i <ID>` |
| Linux | `teamviewer -i <ID>` |

`-i <ID>` is in [TeamViewer's list of command line
parameters](https://www.teamviewer.com/en-us/global/support/knowledge-base/teamviewer-remote/for-developers/command-line-parameters/),
which describes the full version on Windows and has Linux examples; macOS is
not in it. The paths are the default install folders, which are normally not
on `PATH`. The Windows form is meant to run the same in cmd, PowerShell and the Run
dialog: a quoted path alone is not a command in PowerShell.

The operator's client decides which server it connects through; a self-hosted
RustDesk server is set in the operator's own client (ID server, relay server,
key), not in the link. The detail view also says: if the tool asks for a
password when it normally does not, don't connect — check the ID with someone
at the venue first (an ID swapped in the report would lead to someone else's
machine).

`serve --remote-desktop-links off` turns the feature off: serve does not ask
the venues for the report (they stop scanning), drops one that arrives
anyway, records no ID change events, and `/api/apps` leaves `remoteDesktop`
out. A report stored before stays in `state/apps-health.json` but is not
shown. The default is on. The fleet MCP never lists IDs.

---

## Descriptions

A plain-text **description** per app and one for the whole serve: where it is
installed, who to call at the venue, which remote desktop tool it uses.

- Up to 2000 characters (code points), plain text: valid UTF-8, tab and
  newline allowed, other control characters refused. The dashboard renders it
  with `textContent` — no HTML, no markdown.
- Everyone who can see the app reads it, viewers and share links included;
  the edit form says so under the field ("Viewers can read this too. No
  passwords.").
- Operator and up edit it from a dashboard session
  (`POST /api/app/description {app, text}`, scope-checked like every per-app
  call). The serve-wide one (`GET /api/tenant`,
  `POST /api/tenant/description {text}`) needs a user who sees every app
  (anyone with a narrowed scope, admins included, gets 403).
- Stored with the app's other settings in `config/apps.json`
  (`description`; every change to that file within serve is serialized, so
  concurrent saves cannot lose one another); the serve-wide one in `config/tenant.json` with who
  changed it and when.
- Every change is an event: `description changed by <name>` in the app's
  event list (and to notification sinks that take all events), or for the
  serve-wide one a line in the serve log and `state/tenant-events.jsonl`. The
  event names who, not the text.
- Not given to the fleet MCP: an operator's free text would become part of an
  AI's prompt, which needs its own design first.

---

## Scheduled hours

Alerts if the app is offline during these hours. AnchorBolt does not start or
stop it.

- Per app: a time zone and, per weekday, one range or none. Stored with the
  app's other settings in `config/apps.json` as `scheduledHours`:

  ```json
  {"tz": "Asia/Tokyo",
   "week": {"mon": null, "tue": {"from": "09:05", "to": "19:30"}, "wed": {"from": "09:05", "to": "19:30"},
            "thu": null, "fri": null, "sat": null, "sun": null}}
  ```

  `tz` is an IANA zone name the server can load. Times are `HH:MM` (two digits
  each), wall-clock times in that zone: `from` 00:00 to 23:59, `to` 00:00 to
  24:00; `from` is inclusive, `to` exclusive. `to` later than `from` ends the
  same day, `to` earlier than `from` ends the next day at `to` (Monday 22:00
  to 05:00 runs into Tuesday morning), and `to` equal to `from` is exactly 24
  hours. `to` `00:00` is stored as `24:00`, the end of the start day. A range
  belongs to the weekday it starts on; ranges of neighbouring days may touch
  or overlap. A missing day is off. A week with every day off is valid (the
  app is never expected to run).
- Operator and up set it from a dashboard session, scope-checked like a
  description: `POST /api/app/scheduled-hours {app, scheduledHours}`, with
  `null` to clear it. 200 `ok`; 400 with a one-line reason (`unknown time zone`,
  `this build cannot use named time zones (no time-zone database; scheduled hours are unavailable)`,
  `mon to: invalid time "25:00" (HH:MM, 00:00 to 24:00)`, an unknown
  key, ...);
  403 for viewers and share links; 404 for an app out of scope or unknown.
  Builds without a time-zone database (currently macOS builds with Apple
  clang's libc++) cannot use scheduled hours.
  The server stores it with all seven days. Every change is an app event
  `hours`: `scheduled hours changed by <name>` / `scheduled hours cleared by
  <name>`.
- Every role reads it in `GET /api/apps`, per app: `scheduledHours` (absent
  when unset), `hours` (`unset` / `in` / `out`), `hoursUntil` (when `in`: the
  end of the range covering now, carried on through ranges that start by
  then; absent when that carries on for a whole week, i.e. the hours never
  end), `nextFrom` (when `out` and some day runs: the next start), both as
  `{unix, day, time, today}` (`day` and `time` in the zone, `today` whether it
  is still today there; a `24:00` end reads as the next day at `00:00`), and,
  while the app is offline,
  `offlineSince` (unix seconds of the last record) and `offlineCause`
  (`stop` when a clean stop came at most 15 s before that, else `noStop`).
  An offline app is an alert unless its hours are `out`.
- The fleet MCP's `list_apps` gives `hours` (and `nextFrom` when `out`); MCP
  cannot change them.
- The hours change only how loud an offline is (see notifications).
- DST: a range runs from its start's local date and wall-clock `from` to
  the wall-clock `to` (on the next date when it crosses midnight). Both
  become instants, and the in/out test compares the current instant with
  them: a time that the change skips is the moment the clock jumps past it,
  a time that happens twice is its first occurrence (a range ending at a
  repeated 02:30 ends at the first one and does not open again). A stored
  zone that the server cannot load at run time makes the app `unset`, with
  one notice in the serve log (again after the next save).

---

## Notifications

One templated webhook engine delivers every outbound notification: each entry
(internally a "sink") is a URL plus an optional body template with `{{app}}` `{{event}}` `{{msg}}`
`{{time}}` placeholders; presets (slack / discord / ntfy / uptime-kuma) just
prefill it. Delivery is at-least-once with a queue and backoff per destination — a
network outage holds events until it heals; a 4xx drops the event (a bad
webhook URL must not retry forever).

The engine runs in **two places**, and they are independent by design (both
configured = both deliver):

- **Venue side** — the `notify` array in the app's `anchorbolt.json`
  (the legacy `sinks` key still works). Works
  with no server at all; this is the local-first path.
- **Server side** — `config/notify.json`, edited on the dashboard's **Notify**
  tab (admin). One place for the whole fleet, which is the point: each entry
  takes a `scope` (group names / `app:<id>`, operator-scope semantics, blank =
  every app), so "client A's Slack hears only client A's apps" is one field,
  and an entry scoped to a single `app:<id>` behaves like the same
  notification configured on that app's machine.

Server-side entries hear the admitted venue events (`restart` / `up` / `down` /
`update` / `stop` / `alert`, fanned out at the ingest point) **plus the
events only the server can know**:

- **`approval`** — a mutating AI call entered the approval queue.
- **`remote-desktop`** — a venue's remote desktop ID changed (see remote
  desktop links).
- **`description`** — an operator changed an app's description.
- **`hours`** — an operator changed an app's scheduled hours.
- **`offline` / `online`** — no record newer than `--offline-after`
  (default 60 s) ago, and its recovery. A machine that dies can't report its
  own death; only the server sees the silence. The app registry
  (`state/apps-health.json`) keeps, per app, whether it was offline and
  whether that offline was notified (`offline`, `announced`), so a serve
  restart neither re-announces long-gone apps nor forgets an `online` it
  owes: an offline notified before a restart gets its `online` after it. An
  app that was online when serve stopped gets `--offline-after` from serve
  start to report (however long serve was down); only if it stays silent
  that long is it a new offline. A registry from an older serve has no such
  flags; there an app counts as offline when its last record was older than
  `--offline-after` when the registry was last written, and its offline as
  notified unless a clean stop came before it. An app missing from the
  registry (lost or unreadable) but known from its thumbnails starts as an
  offline that was not notified, until it first reports: notified on the
  first pass when its hours are `in`, quiet otherwise, so a lost registry
  does not page every app.
  The grace counts from when serve starts listening. The wall follows the
  same grace (`offline` in `/api/apps`, and with it `offlineSince` /
  `offlineCause`): an app in its grace is not shown offline, and one that
  stays silent turns red on the pass that notifies it; `ageSec` still gives
  the real silence. An app restored as offline, or rebuilt from its
  thumbnails, shows offline from the start until it reports. The
  uptime-kuma beats stay plain silence: none for an app not heard since the
  restart.

  The one difference from earlier versions for an app without scheduled
  hours: an app that was online when serve stopped and does not report
  within `--offline-after` of serve listening again is notified as offline
  after that grace. Earlier, a serve restart never notified for apps that
  were already silent at start. A resent backlog
  cannot cause an `online` (see alive time above).

Admitted venue events other than notes are notified when they happened within
`--notify-within` (default 600 s); older ones arrive as one summary per
resend burst (see record delivery).

Notes never go to notification sinks, including late-event summaries.
Alerts with `origin: "cli"` are notified as `send-message: <text>` on both
the venue and the server. The venue applies the 600 s age rule above; the
server applies its own age and message limits.

`serve --messages-per-min <n>` (default 1000, 0 = no limit, maximum 10000) limits
every venue `alert` and `note` event together per app, whatever produced it:
app alerts (`tc_get_alerts`), `send-message`, and the supervisor's own rare
alerts (for example, `reboot failed: ...`). The 60 s window starts with the
first message. A lone message is admitted immediately. A message whose row
could not be written (for example, disk full, `507`) does not count against
the limit, so its resend is not counted twice. Excess messages are
acknowledged without `refused`, but are not stored, listed or notified; only their counts and time ranges are kept. At window close — the
next records request after it expires, the server's 10 s watcher pass, or a
clean serve stop — any excess becomes exactly one stored event with
`origin: "server"` and the actual totals:
`<n> messages not shown (limit <N>/min): <a> alert, <b> note; received ..., made ...`.
The ranges give receipt times and corrected creation times. If any counted
message was an alert, the summary is an `alert`, is notified and counts on
the badge; otherwise it is a `note`. Counts are in memory only. Event types
`restart`, `up`, `down`, `update`, `stop`, server-made events and venue-side
sinks are unaffected.

### What actually pages you, and when

The failure classes deliberately map to different signals, so a webhook means
"come look" and nothing else:

| what happened | who can tell | signal |
|---|---|---|
| app crashed or hung | the supervisor (it's still alive) | `restart` / `down` events, ⚠ badge — within seconds |
| OS / UPS shutdown (planned) | the supervisor, on its way out | a quiet gray `stop` event; **the `offline` that follows is NOT notified** |
| power cut, kernel panic, vanished network | nobody on the machine | `offline` after `--offline-after` of silence, marked `(no stop received — unexpected)` |

The middle row is the subtle one. A graceful shutdown fires a `stop` event
before the silence starts (no app code needed; see below for what each
platform gives the supervisor). The server remembers it: when
the offline threshold later passes, a silence that was *announced by a clean
stop* turns the wall dot red but sends **no** webhook (the matching `online`
on reboot is equally quiet). A silence with no stop on record is the scary
kind, and that one notifies. So a nightly powered-down installation stays
silent in your Slack, while a tripped breaker pages you.

That is the rule for an app without scheduled hours. With them, the hours
decide instead of the stop:

- `in`: an offline is notified even after a clean stop
  (`offline during scheduled hours (after a stop)`). A stop only says the
  venue got to run its stop path, not that a person meant to stop the app: a
  UPS that shuts the machine down on a power cut produces a clean stop.
- `out`: an offline is not notified, with or without a stop.
- An app that is offline and not yet notified when its hours begin is
  notified then (`offline at the start of scheduled hours`), so a machine
  nobody switched on in the morning is noticed. The same when the hours are
  set so that an offline app is inside them, or when serve was down while
  they began (`offline during scheduled hours`).
- If the hours are cleared (or their zone stops loading) during an offline
  that began outside them without a stop, it is notified as an app without
  hours would have been (`(no stop received - unexpected)`).
- `online` is notified only after a notified offline, also across a serve
  restart.

The trade-off, stated honestly: if a machine shuts down cleanly and then
*fails to come back*, no webhook fires — the red dot on the wall is the only
sign, unless the app has scheduled hours that begin while it is off. If you need a hard guarantee for "it must be up by 10:00", point an
uptime-kuma monitor (scope `app:<id>`) at it — Kuma alerts on the absence of
pushes on its own schedule, independent of this logic.

uptime-kuma on the server requires a scope of exactly one `app:<id>` — it
beats while that app's records stay fresh and its heartbeat does not say the
app stopped responding, matching a venue-side kuma entry.
Broader kuma scopes have no sound "healthy" semantics and are rejected at load
with a warning.

Every Notify-tab row has a **Test** button that fires the row *as edited*
synchronously and reports the outcome (HTTP status or connection error), and
the tab links `/help/notify` — short webhook walkthroughs for each service.
Saving re-arms the notifier immediately; no restart needed.

#### Shutdown, per platform

On a stop request the supervisor first records the `stop` event (written to
the spool with fsync, and sent at once), then closes the app (5 s, then
forcibly), then gives the fleet server up to 3 s for what is left. An OS that
ends the process part-way through still finds the stop on disk; if the server
was not reached it arrives with the next start. The event's text says why when
the supervisor can tell: `anchorbolt stopped (restarts: N; system shutdown)`,
`…; session ended`, `…; session ending`, `…; terminal closed`, `…; console
closed`, `…; asked to close`. An app that ends while the session or the system
is going down is not restarted and raises no `restart` event: that is the
stop.

| platform, how it is stopped | what the supervisor gets | result |
|---|---|---|
| Linux, `anchorbolt setup-autostart` unit (logout, shutdown, reboot) | SIGTERM, to the supervisor and the app at the same moment | `stop … system shutdown` at a shutdown (asked of `systemctl is-system-running`), `stop` at a logout. On a desktop that does not reach `graphical-session.target` the SIGTERM of a logout comes when the user manager ends, about 10 s after the last session, and not at all while another session or lingering keeps it (below) |
| Linux, started in a terminal that is closed | SIGHUP | `stop … terminal closed` |
| Linux, shutdown with the app ending first (its display is gone) | `systemctl is-system-running` says `stopping` | `stop … system shutdown`, no `restart` |
| macOS, launchd at shutdown | SIGTERM, then SIGKILL after launchd's exit timeout | `stop` (no reason: macOS is not asked) |
| Windows, shutdown | `WM_QUERYENDSESSION` / `WM_ENDSESSION` at a hidden window; `WM_ENDSESSION` is held up to 4 s for the stop path | `stop … system shutdown`; the app is closed or left to Windows (below). Seen on Windows 11 for `shutdown /s /t 0`, a restart requested from another user's session, and *Start → Shut down* with Fast Startup on (a hybrid shutdown: after power-on a fresh supervisor and app start at sign-in) |
| Windows, sign-out | the same, with `ENDSESSION_LOGOFF` | `stop … session ended`; the same for the app (seen on Windows 11) |
| Windows, the app ends first while the session ends | `SM_SHUTTINGDOWN` (set at sign-out as well as at shutdown) | `stop … session ending`, no `restart` |
| Windows, Restart Manager (an installer or update closing programs: `ENDSESSION_CLOSEAPP`) | `WM_QUERYENDSESSION` / `WM_ENDSESSION`; Windows keeps running | `stop … asked to close`, an ordinary stop; nothing starts the supervisor again until the next sign-in or start |
| Windows, console window closed | `CTRL_CLOSE_EVENT`; the handler holds up to 4.5 s | `stop … console closed` |
| Windows, `taskkill` without `/f` | `WM_CLOSE` at the hidden window | `stop … asked to close`; when the supervisor has a console window of its own, `taskkill` closes that window too and the stop says `console closed` (`CTRL_CLOSE_EVENT`; verified on Windows 11) |
| Windows, forced shutdown (`shutdown /s /f`) | the same messages as a shutdown | `stop … system shutdown` (seen on Windows 11) |
| `taskkill /f`, SIGKILL | nothing | no `stop`: looks like a power cut |
| Windows, Task Scheduler ending the task: *End* (`schtasks /end`), or a switch to battery power with the default *Stop if the computer switches to battery power* | `WM_CLOSE` at the hidden window | `stop … asked to close` (seen on Windows 11; on battery about 1 s after the power change). The task is **not** started again when AC power returns |
| Windows, Task Scheduler's limit *Stop the task if it runs longer than* (3 days by default) | not verified; expected to be the same as *End* | not verified |
| hibernate / suspend (what many UPS agents do instead of shutting down) | nothing: the process is frozen, not stopped | no `stop`; `offline` while asleep, `online` after resume with the same pid and sequence. Seen on Windows 11 (`shutdown /h`, resumed after 31 minutes): the same processes kept running, with no restart and no unresponsive-app report |
| power cut | nothing | no `stop` |

Windows details. `anchorbolt start` is a console program that loads user32,
so Windows treats it as a GUI program at sign-out and shutdown: the console
handler never sees `CTRL_LOGOFF_EVENT` or `CTRL_SHUTDOWN_EVENT`, and those
come as window messages to a top-level window instead. The supervisor asks to
be told before the app it supervises (`SetProcessShutdownParameters`, the top
of the application range), so it records the stop before Windows touches the
app. At a sign-out or shutdown it then posts `WM_CLOSE` to the app's windows
and gives it 2 s. An app still running after that is **released, not
killed**: the supervisor takes it out of its job's kill-on-close and exits
without terminating it, so Windows ends the app later with its own session-end
messages and timeouts, as it would without a supervisor. The supervisor log
says so (`app still running 2000 ms into the session end: left for Windows to
end, not killed`). Seen on Windows 11 with a console app that ignores
`WM_CLOSE`: the stop says `system shutdown`, that line is written, no "this
app is preventing shutdown" screen appears, and the shutdown takes about 11 s
longer. Every other stop (console closed, `taskkill`, Restart
Manager, Ctrl+C) closes the app and kills it after 5 s, as before.

A Restart Manager stop leaves the machine running with no supervisor:
nothing starts it again until the next sign-in or start of whatever launches
it. (Registering with `RegisterApplicationRestart` would have Windows start
it again after an update; not done yet.)

The waits are bounded under the ~5 s Windows allows. The stop path itself
writes `stop path finished in N ms` (N from the stop request) before it lets
the waiting handler return, and a watcher writes `stop path still running
after 3500 ms` when it overruns, before either bound runs out.
`SM_SHUTTINGDOWN` is only trusted while no cancelled session end was seen
since the last query. On Windows 11 the stop path took between 85 and 201 ms in
every case in the table that was tried there, and each `stop` reached the
fleet server in the same second.

**A cancelled shutdown leaves the venue stopped** (a known limitation).
Windows tells programs that the session is ending before another program
holds the shutdown up, and does not tell them when the user then cancels it at
the "this app is preventing shutdown" screen. By then the supervisor has
stopped (`stop … system shutdown`, about a second after the shutdown began;
seen on Windows 11), and nothing starts it again until the next sign-in or
start of whatever launches it. After cancelling a shutdown, start the venue
again, or sign out and in again if a sign-in task starts it.
For a remote reboot the order is the other way round (*Remote reboot*), but only for
the `start` that was asked: other venues on the same machine are told first as always.

Not verified: Restart Manager during a real install (the row above is what the
code does), Task Scheduler's 3-day limit, and shutdown on macOS and on a real
Linux machine.

**Starting the supervisor from Task Scheduler** (there is no `anchorbolt
setup-autostart` for Windows yet): a new task, by default, is stopped when the
computer switches to battery power, is not started on battery, and is stopped
after running 3 days. A UPS connected over USB shows up as a battery, so on a
power failure the task — and with it the app — is ended at once, long before
any shutdown. It is recorded as `stop … asked to close` (seen on Windows 11),
and the task is not started again when AC power returns, so the venue stays
stopped even if the machine never shuts down. With *Start the task only if
the computer is on AC power*, a sign-in on battery does not start the task at
all. In the task's properties untick *Conditions →
Stop if the computer switches to battery power* and *Start the task only if
the computer is on AC power*, and *Settings → Stop the task if it runs longer
than* (3 days).

---

## Timeouts and thresholds

The timing constants form one chain, and the rule that keeps it honest is:
**each layer is more patient than the one beneath it**, so a hiccup at one
level can't masquerade as a failure at the next.

| layer | default | reasoning |
|---|---|---|
| health poll (supervisor → app MCP) | `--watchdog-timeout` / 3 ≈ 3 s | frequent enough that the watchdog window means ~3 chances, cheap enough to not matter |
| hang watchdog (restart) | 10 s wall-clock | wall-clock since the last healthy reply — HTTP timeouts can't stretch it |
| boot grace | 120 s | heavy apps (shader warmup, model loads) routinely need more than 15 s for their first healthy reply |
| command poll (venue → server) | 3 s; 0.5 s for 30 s after a command, while live, while the app's detail view is open | an idle poll keeps a command at most 3 s away (the server can hold one up to 25 s and answer as soon as there is a command); the fast poll makes follow-ups (a tool console session, live input) feel immediate. Its own thread and connection: a slow record push never delays it |
| command wait (dashboard / fleet MCP) | 20 s; reboot 45 s | one poll, the app's own 10 s tool timeout, and the result's trip back |
| push HTTP timeout (venue → server) | 10 s | measured on Raspberry-Pi-class boxes over a tunnel: 2 s produced false "unreachable" streaks — a *late* reply is not a *dead* server. The push runs on its own thread, and records wait in the spool, so a slow round-trip delays delivery but loses nothing |
| `offline` status (red dot AND notify event) | `--offline-after` 60 s | ONE threshold: the wall shows the server's offline verdict — the same flag that fires the notification — so "red" and "you got paged" are a single state. A machine that died can't report it; only sustained silence shows it (the alive time: the newest record time). ~20 heartbeat periods keeps a tunnel flap from paging anyone, while a real crash reaches you sooner via the down/restart notifications. A silence announced by a clean `stop` (planned shutdown) turns the dot red but does not notify — see the Notifications section |
| event notification window | `--notify-within` 600 s | an event older than this when it arrives (resent from the spool) is stored, not paged one by one; one summary counts them |
| approval wait | ~20 s, then a ticket (TTL 900 s) | most approvals happen while someone is at the dashboard; past that the AI polls `get_approval` instead of holding a connection |

When tuning: keep `poll < push timeout < offline`, and remember the
wall dot is cosmetic — supervision (restart) and notification (down/alert)
each have their own clocks and fire regardless of what the dashboard shows.

---

## Platform notes

- **macOS / Linux** — fully supported. Logs default to `~/Library/Logs/anchorbolt/<id>/`
  (macOS) or `$XDG_STATE_HOME/anchorbolt/<id>/` (Linux); the platform-conventional
  location survives a working directory of `/` under launchd/systemd.
- **Windows** — the supervisor uses CreateProcess in a job object with
  `KILL_ON_JOB_CLOSE`, so the whole app process tree dies with the supervisor
  (no orphaned fullscreen window if AnchorBolt is force-killed). Logs go to
  `%LOCALAPPDATA%\anchorbolt\<id>\`. A remote update stops the app before the
  build, because a running exe cannot be written; a Roll back renames it aside. Compiles in CI; real-hardware verification in
  progress.
- All outbound JSON is dumped with invalid-UTF-8 replaced by U+FFFD rather than
  throwing — a localized toolchain streaming CP932 build output into a log must
  not crash the supervisor.

---

## Design decisions

**Separate from `trusscli`.** The dev CLI's job is building projects and it
stays free of watch-and-phone-home behavior — the npm-vs-pm2 split. Nannying is
obnoxious in a builder and is the entire value of an ops agent; the audiences
barely overlap (workshop beginners never meet AnchorBolt; installation pros
don't mind a second tool).

**Files, not a database.** History is a hard requirement, so a store always
exists; append-only JSONL + timestamped JPEGs are crash-proof, migration-free,
greppable, and need no daemon. A database (SQLite as an FTS index) is a possible
*later* optimization over long ranges, with files staying the source of truth —
not a day-one dependency.

**No required outside login service.** Offline operation is a hard requirement — a venue on a
flaky network must keep working, and the server must deploy per-project without
a Google/SSO dependency. Hashed tokens give instant revocation (which matters
more than statelessness here) and an offline hash check. The fleet MCP speaks
OAuth because that is how AI clients connect from a URL, but the server itself is
the authorization server, and its tokens are the same kind of hashed tokens,
checked against files on every request. Optional OIDC sign-in contacts an
external provider only when starting a dashboard session; operator tokens and
login codes still work without it.

**One templated webhook engine, not per-service adapters.** Slack, Discord,
ntfy, Kuma and any generic endpoint are the same HTTP POST with a body
template; presets just prefill it. Adding a service is adding a preset, not an
adapter. The same engine runs on the venue machine (per-app `notify` in
`anchorbolt.json`) and on the server (fleet-wide entries in `config/notify.json`,
the dashboard's Notify tab).

**Notifications are one-way; interaction lives in the dashboard.** Webhooks
push out (aggregated, deduped), but approving a mutating action, driving the
app, reading logs — those happen in the dashboard, never in a chat app. That
path leads to a swamp of per-service bots and OAuth.

**Local-first.** Most apps only ever need auto-restart and local logs; the
server is for the few who run a fleet. Every server feature is optional — a bare
`anchorbolt start` is a complete, useful tool on its own.
