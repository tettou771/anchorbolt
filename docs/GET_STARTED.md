# Get Started

[日本語](GET_STARTED.ja.md) ・ [← README](../README.md) ・ [Architecture →](ARCHITECTURE.md)

This guide goes from a 30-second local trial to a real deployment, one step at a
time. Every command is copy-pasteable; stop wherever your needs are met.

- [1. Try it locally (30 seconds)](#1-try-it-locally-30-seconds)
- [2. Add a dashboard](#2-add-a-dashboard)
- [3. Sign-in and network access](#3-sign-in-and-network-access)
- [4. Group apps and scope clients](#4-group-apps-and-scope-clients)
- [5. Get notified (Slack, ntfy, …)](#5-get-notified-slack-ntfy-)
- [6. Fleet-wide notifications — the Notify tab](#6-fleet-wide-notifications--the-notify-tab)
- [7. Remote control over a tunnel](#7-remote-control-over-a-tunnel)
- [8. Pair an app with a 6-digit code](#8-pair-an-app-with-a-6-digit-code)
- [9. AI operations and the approval queue](#9-ai-operations-and-the-approval-queue)
- [10. Run it as a service](#10-run-it-as-a-service)
  - [Run serve as a dedicated system user (systemd)](#run-serve-as-a-dedicated-system-user-systemd)
- [11. Set up a fresh venue machine](#11-set-up-a-fresh-venue-machine)
- [12. Remote desktop links and descriptions](#12-remote-desktop-links-and-descriptions)

Throughout, `myApp` means your TrussC app — a project directory, a `.app`
bundle, or a plain binary.

> **macOS.** The binaries are app bundles; run
> `venue/bin/anchorbolt.app/Contents/MacOS/anchorbolt` and
> `server/bin/anchorbolt-server.app/Contents/MacOS/anchorbolt-server`.
> Per-user state and logs live in `~/Library/Logs/anchorbolt`; macOS does not
> use `XDG_STATE_HOME`. `reboot` and `setup-autostart` are unsupported (the venue
> reports `caps.reboot` as false and refuses reboot). Scheduled hours are
> unavailable in macOS builds because Apple's libc++ has no time-zone database.

---

## 1. Try it locally (30 seconds)

Point AnchorBolt at your app — a project directory, a `.app` bundle, or a
plain binary — and it supervises it:

```bash
anchorbolt start -p myApp
```

Kill the app (close its window, or `kill -9` it); within a couple of seconds
AnchorBolt restarts it. That's the core loop: auto-restart with zero config —
no server, no account — and your app didn't change a line. Logs collect
locally under the platform log dir.

Everything below layers a dashboard, remote control, and notifications on top.
Add only what you need.

---

## 2. Add a dashboard

Run `anchorbolt-server serve` on a machine you can reach — the same box, a home
server, a VPS. The fleet server is its own binary, `anchorbolt-server`, from the
repository's `server/` project (`cd server && trusscli update && trusscli
build` puts it in `server/bin/`). The venue installer of step 11 builds the
`venue/` project (`anchorbolt`) only.

```bash
anchorbolt-server token operator new toru --role admin --data ./anchorbolt-data
anchorbolt-server serve --data ./anchorbolt-data
```

The first command prints an `op-...` token once. Open <http://localhost:54722/>
and paste it into the sign-in box.

Joining a fleet needs a token — there is no open mode, so knowing the URL
alone gets nobody in. Mint one for this app (its id is set here, on the
server — the app never names itself):

```bash
anchorbolt-server token agent new osaka-entrance --data ./anchorbolt-data
# → prints tc-... once
```

Then point the app at the server. Pass the token once; later runs reuse it:

```bash
anchorbolt start -p myApp --server http://192.168.1.10:54722 --token tc-...
```

The id comes from the token — there is no `--id`. In a terminal you can even
drop `--token`: the first run prompts for a token or a 6-digit pairing code
(see step 8) and remembers the identity after the server answers, so the next
run just needs `--server`. `start`
prints the server address in its log without user name, password and query; the
path is printed.

With a token, the app starts at once, even if the server cannot be reached on
the first run. While waiting for its app id, `start` keeps supervising, writing
records and logs, and asking the server again. It sends them once the id arrives.
A mistyped `--server` can leave it waiting indefinitely; unsent log files are
not deleted by `--log-keep`, so check the console line
`no app id from the fleet server yet: ...`. A failed `--pair` still exits.

`--token-file <path>` (or `tokenFile` in the config) reads the token from a file. A
value given with `--token` is part of the process's command line for as long as
`start` runs.

The two sides do not need the same AnchorBolt version, only a protocol number
they both speak ([how the numbers work](PROTOCOL.md#protocol-numbers)). While
the protocol is `0.x`, a version that changes it does not connect to an older
one: a `start` that reaches such a `serve` says so once in its log (it keeps
supervising the app and keeps its records), `serve` logs the same, and both say
which side to upgrade. `serve --proto-min <0.n>` refuses requests in
older protocols than that.

Open **http://localhost:54722/** — your app appears on the wall with a live
thumbnail, pushing a heartbeat, a thumbnail every 30s, and its logs. Click a
card for the **detail view**: a bigger thumbnail, fps / CPU / memory graphs, the
event history, and a searchable log panel. CPU % (100 = one busy core, so a
multi-threaded app can read above 100) needs an app built with a TrussC that
reports `cpuSeconds` in `tc_get_health`; an older app simply shows no CPU.

While the server or the network is away, the venue machine keeps every
heartbeat, event and thumbnail in a spool and sends it when the server is
back, stamped with when it happened — up to 3 days or 500 MB, whichever comes
first (`--spool-keep <days>`, `--spool-max-mb <MB>`; config
`"spool": {"keepDays": 3, "maxMB": 500}`). Those times are right as long as
the venue machine's clock is synced (NTP); the dashboard says so when a
machine's clock is off by 30 s or more.

> **Machines that must not write to disk.** Some venue machines run a
> read-only system image whose writes go to RAM, and are switched off by
> cutting the power. There, log files and the spool would slowly fill the
> RAM. Start those with `--no-disk` (config: `"noDisk": true`): the venue then
> writes no log files, no push cursor and no spool. The app's output (taken
> from its stdout/stderr — it gets no log file), the supervisor log and the
> records are kept in memory, at most `--spool-max-mb` (32 MB by default in
> this mode, oldest dropped first and reported) and sent to the server, so a
> short outage is still bridged. **What the server has not received when the
> power goes is lost** — that is the trade-off. `--log-dir` / `--log-keep` are
> refused with it; without a server, logs go to stdout only. The few small
> files it still writes once at startup are listed in
> [Architecture](ARCHITECTURE.md#no-disk-mode).

![The wall with one app](images/wall-single.png)

![Detail view — graphs and logs](images/detail.png)

> **Screen images.** Reading the screen can cost the app a frame each time a
> thumbnail is taken or someone looks (live view, the **Screenshot** button, an
> AI pulling a screenshot). For installations sensitive to that, slow the
> automatic push down — `--thumb-interval 3600` (once an hour) is a good
> choice — or set it to `0` to never push on a timer. Either way the wall can
> still ask for a look when someone wants one.
>
> An installation that must not send images at all runs with
> `--no-screenshots` (config: `"noScreenshots": true`). The venue then sends
> no thumbnails or status images and refuses live view and every screenshot
> tool call from the server; the dashboard shows "sends no images" on the card
> and offers no Live / Screenshot buttons. Health, logs, graphs,
> notifications, restart and update keep working.
>
> **A venue PC shared by several OS users.** The app's MCP server listens on
> 127.0.0.1 only, but any local process can talk to it. `--mcp-token` (config:
> `"mcpToken": true`) gives the app a random token on each launch, which keeps
> out processes of other OS users (not those of the same user). It needs an
> app built with a TrussC that supports `TRUSSC_MCP_TOKEN`. How to connect by
> hand while it is on: [Architecture](ARCHITECTURE.md#app-mcp-token---mcp-token).

---

## 3. Sign-in and network access

For the tenant key-state API preview, `serve --e2e-preview` allows first enable;
`--e2e-tenant-id <id>` supplies the initial id (1–64 lowercase letters, digits or
`-`). The saved chain takes precedence. This is for a disposable test server:
venues do not encrypt and records are stored as before. Keep `state/e2e/` in
backups; see [E2E server state](ARCHITECTURE.md#server-state-and-dashboard-api).

The dashboard, its API and `/mcp` require a sign-in by default. Step 2 created
your admin; with no operator yet, those protected routes answer 401 until one
is created. The page and server log show the command. Creating it needs no
restart or page reload before signing in. Venue tokens are independent: venues
keep sending records and polling for commands.

For a trusted network or a trial on one machine, `serve --open` runs without a
sign-in while no operator is registered: anyone who can reach the port is admin.
On one machine, use `--open --bind 127.0.0.1`. In open mode, requests must name
an IP address, `localhost`, the machine's own name or the host of `--public-url`;
other Host names get 421. With `--open` and operators registered, a sign-in is
required now, and serve logs a warning: if the last operator is revoked, anyone
who can reach this port becomes admin; remove `--open` to stay closed.
`--require-auth` is accepted silently for older service files; sign-in is already
the default. Combining it with `--open` is an error.

On the internet, put serve behind a reverse proxy or a tunnel and start it with
`--bind 127.0.0.1` (step 7). serve answers each connection on one thread of a
bounded worker pool (`--threads`); a proxy in front holds slow and idle
clients for it, buffers request bodies, and can limit connections per address.

![The login screen](images/login.png)

Roles: **viewer** (read-only), **operator** (+ restart / update / control), and
**admin** (+ everything in the settings page). Manage them all from the gear
icon → **Operators** tab. Live view needs operator or admin, because it comes
with control; viewers and share links keep thumbnails, screenshots and history.

![Settings — Operators tab](images/settings-operators.png)

### Upgrading

From this version on, a server intentionally run without operators needs
`--open` in its service unit. Servers with operators need no change. An unchanged
server without operators keeps accepting venue records, thumbnails and control
polls; venues remain supervised and notifications still go out. Its dashboard,
protected API, `/mcp` and share creation answer 401 until an operator is created
with the command in the server log. No restart is needed; paste the resulting
token into the page.

From 0.18.0, on Linux and macOS, the steps of a remote update run in a session of their
own with an empty input: a custom `update` step can no longer ask for a password or a
passphrase at the terminal of `anchorbolt start`.

From 0.18.0 a remote update stops the app before the build (up to 0.17.0 it kept running until
the build had succeeded): the screen is empty during the build. By default there is no
time limit: a step that never ends keeps the app down until someone presses Restart, which ends
the update. To end it by itself, set `updateTimeout` (in seconds) in `anchorbolt.json`. Set it
also when nobody can press Restart: on a venue with `--deny-restart`, or with a server whose
`--allow-commands` has `update` but not `restart`; or allow `restart`.

### Sign in with Google (self-hosted)

**Not yet tested against Google.** In Google Cloud Console, create an OAuth
client of type **Web application** with authorized redirect URI
`https://<your server>/auth/oidc/callback`. Save the client secret in a file
readable only by the serve user (`chmod 600 <file>`), then start serve:

```bash
anchorbolt-server serve --public-url https://<your server> \
    --oidc-issuer https://accounts.google.com \
    --oidc-client-id <id>.apps.googleusercontent.com \
    --oidc-client-secret-file <file>
```

Use the same `--data` directory as your existing server. Choose OIDC sign-in
on the dashboard and sign in once: the “not a member” page shows your subject
(`sub`). Bind it to an existing operator on the server:

```bash
anchorbolt-server token operator bind-oidc NAME \
    --issuer 'https://accounts.google.com' --subject '<sub>'
```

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

Sign in again to use that operator's role and scope. Google requires HTTPS
redirect URIs for this setup; a plain-HTTP LAN server keeps using operator
tokens. The other sign-in methods remain available. See
[Signing in with OpenID Connect](ARCHITECTURE.md#signing-in-with-openid-connect)
for the verification policy and options.

---

## 4. Group apps and scope clients

When you have more than a handful of apps, group them. Open the gear icon →
**Apps** tab and type a group name next to each app, then Save.

![Settings — Apps tab with groups](images/settings-apps.png)

The wall grows per-group tabs, so you can look at just "osaka" or just "tokyo".

![The wall with group tabs](images/wall.png)

To give a client a login that only shows **their** apps, create an operator
with a **scope** — a comma-separated list of group names or `app:<id>` entries:

```bash
anchorbolt-server token operator new gallery-client --role viewer --scope tokyo
```

`gallery-client` now sees only the tokyo group; every other app 404s for
them, including through the AI endpoint. An operator with no scope sees
everything.

---

## 5. Get notified (Slack, ntfy, …)

Add a `notify` array to the app's config file on the venue machine. Presets
fill in the templating for you:

```jsonc
// anchorbolt.json on the venue machine
{
  "app": "./bin/myApp.app/Contents/MacOS/myApp",
  "server": "https://ops.example.com",
  "notify": [
    { "preset": "slack", "urlFile": "slack.url" },
    { "preset": "ntfy",  "url": "https://ntfy.sh/my-app-alerts" }
  ]
}
```

Now a crash, a hang, a failed update, or an app-raised alert lands in the
channel:

> `[osaka-entrance] restart: app killed by signal 9; restarting`
> `[osaka-entrance] up: app healthy again (restart #1)`

The webhook URL is a secret, so keep it in a gitignored file (`urlFile`) or an
env var (`urlEnv`), never inline in a config that might be committed. The commands of
a remote update get `start`'s environment, and their output goes into the log sent to
the fleet server; an address given with `urlFile` is not in that environment. `uptime-kuma`
is a special preset that *pings while healthy*, so Kuma alerts you on silence.

Your app can raise its own alerts with one line — a sensor unplugged, a help
button pressed:

```cpp
mcp::alert("IR camera disconnected!");
```

That message flows to the same notification webhooks and to the dashboard's event list.

---

## 6. Fleet-wide notifications — the Notify tab

Step 5 configured notifications on one machine. The server can notify for the whole
fleet instead: open the gear icon → **Notify** tab. Sinks added here are
stored in `config/notify.json` on the server and fire for every app — no
per-machine config to keep in sync.

The same presets apply — **slack**, **discord**, **ntfy**, **uptime-kuma** —
plus **generic**, which reveals a JSON body template with `{{app}}`,
`{{event}}`, `{{msg}}` and `{{time}}` placeholders for anything else. Each
entry takes two filters:

- **events** — which of `restart`, `up`, `down`, `update`, `stop`, `alert` to
  send, plus three only the server can produce: `approval` (a queued AI
  action, step 9), and `offline` / `online` — the server noticing that
  nothing has come from a venue machine for a while and that it is back
  (`--offline-after`, default 60 s). That last pair is the one thing a dead
  machine can't report about itself. Events that reach the server late
  (sent again after a connection gap) are notified one by one only if they
  happened within `--notify-within` (default 600 s); older ones are stored,
  and one summary message counts them.
- **scope** — group names or `app:<id>` entries; blank = all apps. An entry
  scoped to a single `app:<id>` behaves like the same notification configured on that
  app's machine.

Every row has a **Test** button that fires the webhook immediately and reports
success or failure — no waiting for a real crash to find a typo in the URL.
The "How to get a webhook URL" link opens `/help/notify`, a 3-step walkthrough
per service.

---

## 7. Remote control over a tunnel

To reach apps from anywhere, put `serve` behind a reverse proxy or a
Cloudflare tunnel. Everything — the dashboard, the venues' pushes and the
interactive features (Restart / Update buttons, live view, remote control) —
is plain HTTP on one port (54722), so one route is all it takes. This is also
the recommended way to expose serve to the internet at all: the proxy holds
slow clients, so serve's worker threads only see complete requests. Let the
proxy buffer request bodies (nginx does by default) and keep any per-address
connection limit below serve's worker pool.

`--threads` sizes that pool: serve keeps that many threads and grows to
4 × `--threads` + 32 under load (the default 8 gives 64); raise it for many
venues or open dashboards per server. On top of that a venue's held control poll
takes one worker each, at most `--max-held-polls` (default 256); such a poll
stays unanswered for up to 25 s, so a proxy's response timeout has to be longer
than that, and a per-address connection limit has to count one connection per
venue behind that address. serve raises its open-file limit to fit
the pool and its queue where the system allows; with a large `--threads`
under systemd, also give the unit a matching `LimitNOFILE=`.
The listen backlog follows the pool, its held polls and its queue (448 by
default), subject to the kernel's own limit.

Start `serve` with `--public-url` set to the https address people use:

```bash
anchorbolt-server serve --bind 127.0.0.1 --public-url https://ops.example.com
```

With an https `--public-url`, open the dashboard at that address. Opening it
over plain http at a LAN address will not keep you logged in: the login cookie
is `Secure` and uses the `__Host-` prefix. Servers already running with an https
`--public-url` log everyone out of the dashboard once after upgrading to this
version; AI clients and venues are not affected.

**cloudflared ingress:**

```yaml
ingress:
  - hostname: ops.example.com
    service: http://localhost:54722
```

**venue side** — nothing extra to add:

```bash
anchorbolt start -p myApp --server https://ops.example.com
```

The venue fetches its commands over the same URL it pushes to, so whatever
reaches the server for records (a proxy via `https_proxy` included) carries
the commands too. (Before 0.10.0 the commands used a separate WebSocket hub on
port 54723 behind a `/ws` route. A 0.10.0 server has no hub, so that route can
go.)

Now the detail view has a **Live** button. Click it to watch the screen; toggle
**control** to drive it — clicks, drags and keystrokes go straight to the app.
(Not shown for an app started with `--no-screenshots`; see step 2. Live
needs the operator role or higher, because it comes with control: viewers and
share links don't get it.)

![Live view with remote control](images/live.png)

The live bar's **Speed / Balanced / Detail** switch picks what a slow link
gives up first: Speed holds the frame rate (up to 30 fps, at most 1280 px),
Balanced (the default) holds the width (up to 1920 px, down to 10 fps), and
Detail sends the app's window at its own size at whatever frame rate the link
carries. One mode per app, the same for everyone watching: the last pick wins,
and the bar says who picked it. Live view stops by itself after 5 minutes
without input on the dashboard ("Paused ... Click to resume."), to spare the
bandwidth.

> Server flags for live view: `serve --live-max-width <px>` (320–3840, default
> 1920) caps the frame width; Detail keeps only a width given here.
> `serve --live-idle-minutes <n>` (1–60, default 5) sets the idle stop.

Remote control needs the operator role (server side) and an app that opted in
with `mcp::setToolLevel(mcp::ToolLevel::Control)`; no venue-side flag is needed
(`--deny-call` refuses it, below). The control toggle only appears when the app exposes input tools.
Monitoring alone needs only the HTTP route.

> Remote update is allowed for operators by default — the detail view's
> **Update** button runs `git pull` + rebuild on the venue machine. If there is
> something to build, the app is stopped while it builds and started again afterwards; when
> the build fails, that is the previous binary. An app that must never be updated remotely
> opts out with `--deny-update`.
>
> **Reboot machine** restarts the whole venue machine (Linux: `systemctl reboot`;
> Windows: `shutdown /r /f /t 0`; macOS: not supported). It is carried out when asked,
> unless the app was started with `--deny-reboot` or `--monitor-only` (below). The app is stopped first, then the
> machine reboots. On Windows the reboot is forced: other programs on the machine are
> closed without saving. If the reboot command fails, the failure is shown and the app
> starts again. **Whether the app runs again after the reboot depends on how you set
> the machine up to start it.** `anchorbolt setup-autostart` is one way: it needs a
> desktop login of that user, and automatic login if nobody is there (step 11). The
> system must also allow the user that runs `start` to reboot: a desktop login at the
> machine may, an SSH login or a service usually may not.
>
> A venue takes at most one remote **Restart** per 60 seconds, so a double
> click restarts the app once. Its own restarts (crash, hang) are not limited.
>
> A server can send fewer commands: `serve --allow-commands restart`
> sends only restart, with no live view (e.g. a server on a shared hosting box).
> The groups are `restart`, `live`, `update` (update and roll back), `call`
> (the app's own tools, including the tool console and remote control) and
> `reboot`; the default is all of them. The dashboard hides the rest, and
> anything else is refused by the server before it reaches a venue.
>
> **What the venue refuses.** The venue machine can refuse commands itself,
> whatever the server sends. Add the option to `anchorbolt start`, or the key to
> `anchorbolt.json`:
>
> | option | config | refuses |
> |---|---|---|
> | `--deny-call` | `"denyCall": true` | every call of the app's tools: tool console, Screenshot button, mouse and keys of the live view, AI `app_call` |
> | `--deny-restart` | `"denyRestart": true` | the remote Restart (its own restarts after a crash or a hang go on) |
> | `--deny-update` | `"denyUpdate": true` | Update and Roll back |
> | `--deny-reboot` | `"denyReboot": true` | Reboot machine |
> | `--monitor-only` | `"monitorOnly": true` | all four |
>
> `denyCall`, `denyRestart` and `monitorOnly` (and their options) exist from 0.16.0:
> an older `anchorbolt` ignores the keys without a message. From 0.16.0 on, `start`
> warns about every key in the config it does not know (`"deny-call"`: did you mean
> `"denyCall"`?) and goes on without it. The line `commands refused here: ...` at each
> start says what is really refused, also when it is `none`. A mistake in one of these
> keys is also listed among the app's events on the dashboard, without a notification.
>
> Settings that differ from machine to machine go on the command line, settings that
> belong to the app into `anchorbolt.json`. An option on the command line
> (`--no-screenshots` too) is in effect only for the `start` that was given it: after
> the next reboot, remote or by the power switch, the app runs with whatever starts it
> then. To keep it across reboots, write the key in `anchorbolt.json`. A key there is
> up to everyone who can change that file; in the app's repository that is everyone
> who can push to it, because a remote Update brings their version. If you do not want
> remote reboots, set `--deny-reboot` / `denyReboot`.
>
> With several apps on one machine, set it for every one of them: refused for one app,
> a reboot can still arrive through the `start` of another, which may even belong to
> another fleet server, and it reboots them all. Or take the right to reboot away from
> the user in the operating system.
>
> An entry written by `anchorbolt setup-autostart` carries
> only the file (in the folder given to `-p`; for a binary, the folder it
> is in, or the one above a `bin` folder): `start` tells you each time it starts when a setting in effect is not in there, with the key to
> write. A `start` that refuses less than the one before says so, in its log and
> in the dashboard's event list. Both are information; nothing is refused because of
> them.
>
> Health, logs, graphs, thumbnails and the live picture keep working (images are
> `--no-screenshots`, step 2). The dashboard shows no button for what the venue
> refuses, and `start` logs what it refuses and which option or key sets it.
>
> Tool console calls and their results pass through the server in plaintext
> and are not written to its disk (see "Where tool calls go" in section 9).

---

## 8. Pair an app with a 6-digit code

Copying `tc-...` strings to venue machines is error-prone. Instead, mint a
**pairing code** in the settings page (**Apps** tab → *Pairing code*) and read
the 6 digits to whoever's at the venue:

```bash
anchorbolt start -p myApp --server https://ops.example.com --pair 483201
```

The code (valid 10 minutes, single-use) is traded for the app's real token,
which is saved privately on the machine — so later runs need neither `--pair`
nor `--token`. In a terminal you can skip `--pair` entirely: run with just
`--server` and AnchorBolt prompts for the code. The same mechanism gives
**login codes**: mint one for an operator and they sign in by typing 6 digits
instead of pasting a long token.

---

## 9. AI operations and the approval queue

The server is itself an MCP endpoint, so an AI assistant can work the fleet —
search last night's logs, pull screenshots, check health history:

```bash
claude mcp add --transport http anchorbolt https://ops.example.com/mcp
```

Then sign in from the browser: the AI client opens a page of your server (in
Claude Code, `claude mcp login anchorbolt`, or `/mcp` inside a session). Sign in with an
operator token or a login code, choose **Read only** or **Read and operate**, and
press **Allow**. Any MCP client that supports OAuth connects the same way from the
URL alone. The dashboard's settings, **AI clients** tab, lists what you connected
and revokes it. Creating your operator again under the same name
(`token operator new`), or unbinding or replacing your OIDC binding, disconnects
them too; `token renew` keeps them.

This needs `https` (or `http` on localhost) and at least one operator. For a
server reached over plain `http` on a LAN, and for scripts, put an operator token
in the header instead:

```bash
claude mcp add --transport http anchorbolt https://ops.example.com/mcp \
    --header "Authorization: Bearer op-..."
```

Behind a proxy that does not pass the original `Host` and `X-Forwarded-Proto`,
start the server with `--public-url https://ops.example.com`, so that it knows its
own address.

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

Read tools run directly. **Mutating calls** — `restart_app`, `reboot_machine`,
`clear_today_log`, or an `app_call` to anything that isn't `tc_get_*` — don't:
they queue for human approval.
Approve or deny from the dashboard's yellow **`approvals N`** capsule in the
header, or on the server machine:

```bash
anchorbolt-server approvals list
anchorbolt-server approvals approve 3f      # unique id prefixes are enough
anchorbolt-server approvals deny            # id optional when only one is pending
```

No `--data` needed — the CLI finds the running serve's data directory by
itself. A pending entry expires after `--approval-ttl` (default 900 s). On a
trusted LAN where the wait isn't worth it, `serve --auto-approve` restores
direct execution; an AI client with the operator role can then restart an app or
clear its stored log of today with no person in between.

---

## 10. Run it as a service

For a permanent install, put everything in a config file and let the OS start
it. `anchorbolt start --generate-config` prints a commented template to start
from. Save it as `anchorbolt.json` in the app's folder; `anchorbolt start` in that folder
and `anchorbolt start -p <folder>` from anywhere read it:

```jsonc
{
  "app": "./bin/myApp.app/Contents/MacOS/myApp",
  "args": ["--fullscreen"],
  "tokenFile": "osaka.token",
  "watchdogTimeout": 10,
  "updateTimeout": 0,
  "notify": [ { "preset": "slack", "urlFile": "slack.url" } ]
}
```

There's no `id` or `server` key — the id comes from the token, and the URL given
once with `--server` is remembered with it. `tokenFile` points at a
gitignored file holding the `tc-...` token; or pair once (step 8) and omit it. Relative
paths in the file count from the folder it is in.

With `-p`, only the `anchorbolt.json` of that folder counts. One in the directory you run
`start` from is not read then (a warning names it); to use a file from another place, pass
`--config <file>`. The line `config loaded: ...` says which one it is
([Which config file](ARCHITECTURE.md#two-binaries-one-codebase)).

Logs go to the platform-conventional place by default
(`~/Library/Logs/anchorbolt/<binary>-<hash>/logs/` on macOS,
`$XDG_STATE_HOME/anchorbolt/<binary>-<hash>/logs/` on Linux,
`%LOCALAPPDATA%\anchorbolt\<binary>-<hash>\logs\` on Windows) — which survives a
working directory of `/` under launchd/systemd. With `--log-dir <dir>` (config:
`"log": {"dir": "..."}`) they go to `<dir>/<binary>-<hash>/logs/`, so several apps can
share one directory. With another token or server the folder is `logs-2/`, without a
fleet server `logs-local/`; the line `supervising …` names it at each start
([Log folders](ARCHITECTURE.md#log-folders)).
Wrap `anchorbolt start` in a launchd plist or a systemd unit and you're done;
AnchorBolt handles the app, launchd/systemd handles AnchorBolt. On a Linux
desktop, `anchorbolt setup-autostart` writes that unit for you (step 11).

On Windows there is no `setup-autostart` yet. If you start `anchorbolt start` from
Task Scheduler, untick three defaults of a new task, or the task is ended, and
the app with it, while nothing is wrong (it is recorded as a
`stop … asked to close` event): *Conditions → Stop if the computer
switches to battery power* (a UPS on USB counts as a battery, so a power
failure ends it at once, and it is not started again when power returns),
*Conditions → Start the task only if the computer is on AC power* (a sign-in
on battery does not start it), and *Settings → Stop the task if it runs longer
than* (3 days). A shutdown that is cancelled after it began leaves the venue
stopped: start it again. What each platform tells the supervisor at shutdown, and what hibernation and
a forced shutdown look like on the dashboard:
[Architecture](ARCHITECTURE.md#shutdown-per-platform).

### Run serve as a dedicated system user (systemd)

Everything above is about `anchorbolt start` on a venue machine. The other
end, `anchorbolt-server serve`, holds every token and the approval queue. On a
Linux host that faces the internet, give it a system user of its own instead
of running it as your login user: a compromised serve then can't touch your home
directory, and a shell running as you (or an AI agent in it) can't read its
tokens or approve its queue.

| What | Where | Owner, mode |
|---|---|---|
| binary | `/opt/anchorbolt/bin/anchorbolt-server` | root, 755 |
| data | `/var/lib/anchorbolt` | anchorbolt, 700 |
| `serve.json` | `/run/anchorbolt/anchorbolt` | anchorbolt, 700 |
| admin wrapper | `/usr/local/bin/anchorbolt-admin` | root, 755 |

**The user and the binary.** Build the `server/` project as in step 2, then,
from the repository root:

```bash
sudo useradd --system --user-group --no-create-home --home-dir /nonexistent \
    --shell /usr/sbin/nologin anchorbolt
sudo install -D -m 755 -o root -g root server/bin/anchorbolt-server \
    /opt/anchorbolt/bin/anchorbolt-server
```

`ExecStart` must point at a root-owned copy like this one (`/opt` or
`/usr/local`), never at a build output or a working tree such as
`server/bin/anchorbolt-server`. Whoever can write the file `ExecStart` names
can change the service's code, and that includes the service user and your
login user. To update, run the same `install` line with
the new build, then `sudo systemctl restart anchorbolt`.

Data directories with the registry files at the top level (from before
AnchorBolt 0.8.1, or written only by `token` commands up to 0.15.0) must be
started once with `anchorbolt-server` 0.15.0 before using this version;
0.15.0 is the last release that migrates them.

> **Security:** if you ran `anchorbolt-server` older than 0.13.0 built with GCC on an AMD "Zen 5" CPU, read [GHSA-882q-cv7c-4xmw](https://github.com/tettou771/anchorbolt/security/advisories/GHSA-882q-cv7c-4xmw) and regenerate your tokens.

**The unit.** Save as `/etc/systemd/system/anchorbolt.service`:

```ini
[Unit]
Description=AnchorBolt fleet server
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=anchorbolt
Group=anchorbolt
# root-owned binary; add your serve flags (--port, --public-url, ...) here
# behind a proxy, bind 127.0.0.1 and set --public-url to the https address
ExecStart=/opt/anchorbolt/bin/anchorbolt-server serve --data /var/lib/anchorbolt --bind 127.0.0.1 --public-url https://ops.example.com
WorkingDirectory=/var/lib/anchorbolt
# data: /var/lib/anchorbolt, owned by anchorbolt, mode 0700
StateDirectory=anchorbolt
StateDirectoryMode=0700
# serve.json goes to $XDG_STATE_HOME/anchorbolt; keep it out of any home directory
RuntimeDirectory=anchorbolt
RuntimeDirectoryMode=0700
Environment=XDG_STATE_HOME=/run/anchorbolt
UMask=0077
Restart=always
RestartSec=3

# Sandbox
ProtectSystem=strict
ProtectHome=yes
PrivateTmp=yes
PrivateDevices=yes
NoNewPrivileges=yes
CapabilityBoundingSet=
ProtectKernelTunables=yes
ProtectKernelModules=yes
ProtectKernelLogs=yes
ProtectControlGroups=yes
ProtectClock=yes
ProtectHostname=yes
ProtectProc=invisible
ProcSubset=pid
RestrictAddressFamilies=AF_INET AF_INET6 AF_UNIX AF_NETLINK
RestrictNamespaces=yes
RestrictRealtime=yes
RestrictSUIDSGID=yes
LockPersonality=yes
MemoryDenyWriteExecute=yes
SystemCallArchitectures=native
# a syscall outside the set fails with EPERM instead of killing serve
SystemCallFilter=@system-service
SystemCallErrorNumber=EPERM

[Install]
WantedBy=multi-user.target
```

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now anchorbolt
```

What matters in it:

- **`serve.json`.** serve writes a small pointer file, `serve.json`, to
  `$XDG_STATE_HOME/anchorbolt/` (or `$HOME/.local/state/anchorbolt/` when
  `XDG_STATE_HOME` is unset); that is how `anchorbolt-server approvals` finds
  the data without `--data`. A system user has no home, so without
  `RuntimeDirectory=anchorbolt` and `XDG_STATE_HOME=/run/anchorbolt` the write
  either fails under `ProtectHome` or lands somewhere odd.
- **Data in `StateDirectory`.** systemd creates `/var/lib/anchorbolt` owned by
  the service user with mode 0700, and `UMask=0077` keeps every file serve
  writes private. Nothing under `/home` is needed, so `ProtectHome=yes` hides
  all of it.
- **`SystemCallFilter=@system-service` with `SystemCallErrorNumber=EPERM`.**
  Without the second line, a syscall outside the set kills serve with SIGSYS;
  with it, the call just fails and serve carries on.
  `MemoryDenyWriteExecute=yes` is safe: anchorbolt-server has no JIT.

Moving from an existing data directory: stop the old serve, then
`sudo rsync -a --chown=anchorbolt:anchorbolt ./anchorbolt-data/ /var/lib/anchorbolt/`
before the first start.

**The admin wrapper.** `anchorbolt-server token ...` and
`anchorbolt-server approvals ...` write the data directly, so they must run as
the service user. Run them as root and they leave root-owned files that serve
can't read; and don't open the data up to your login user to make them work. Instead, save this as
`/usr/local/bin/anchorbolt-admin`:

```bash
#!/bin/bash
# AnchorBolt verbs that write the data, run as the service user.
#   sudo anchorbolt-admin approvals [list|approve <id>|deny <id>]
#   sudo anchorbolt-admin token ...
[ "$(id -u)" -eq 0 ] || { echo "run with sudo" >&2; exit 1; }
case "${1:-}" in token|approvals) ;; *) echo "usage: sudo anchorbolt-admin token|approvals ..." >&2; exit 1 ;; esac
cd / && exec runuser -u anchorbolt -- /opt/anchorbolt/bin/anchorbolt-server "$@" --data /var/lib/anchorbolt
```

```bash
sudo install -m 755 -o root -g root anchorbolt-admin /usr/local/bin/anchorbolt-admin
sudo anchorbolt-admin token operator new alice --role admin
sudo anchorbolt-admin approvals list
```

It is root-owned, so nobody else can change what it runs; it passes only the
fixed verbs `token` and `approvals`; and it does `cd /` first, so the command
never runs in (or picks anything up from) the caller's directory. In general:
`runuser -u <service-user> -- anchorbolt-server <verb> ... --data <dir>`.

This means, by design, **an agent without sudo can't approve through the CLI.**
An AI agent working in your login shell can queue a restart over MCP, but it
can't approve it; that takes a human with sudo, or a human at the dashboard.

**Check it.**

```bash
systemd-analyze security anchorbolt          # this unit: 1.5 "OK" on systemd 255
ps -o user= -p $(systemctl show -p MainPID --value anchorbolt)   # → anchorbolt
ls /var/lib/anchorbolt                       # as your login user → Permission denied
```

#### Several serve instances on one host (per-tenant template)

To host one serve per tenant on a single machine, use a template unit. Save as
`/etc/systemd/system/anchorbolt-serve@.service`:

```ini
# One serve per tenant: %i is the tenant name (e.g. 1, 2, ...).
# Port and public URL come from /etc/anchorbolt/tenant-%i.env (AB_PORT=..., AB_PUBLIC_URL=https://...).
[Unit]
Description=AnchorBolt fleet server, tenant %i
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
EnvironmentFile=/etc/anchorbolt/tenant-%i.env
# one dynamic user per tenant; DynamicUser alone gives every instance the same uid
DynamicUser=yes
User=ab-t%i
ExecStart=/opt/anchorbolt/bin/anchorbolt-server serve --data %S/anchorbolt-%i --bind 127.0.0.1 --port ${AB_PORT} --public-url ${AB_PUBLIC_URL} --threads 4 --max-held-polls 32
WorkingDirectory=%S/anchorbolt-%i
StateDirectory=anchorbolt-%i
StateDirectoryMode=0700
RuntimeDirectory=anchorbolt-%i
RuntimeDirectoryMode=0700
Environment=XDG_STATE_HOME=%t/anchorbolt-%i
UMask=0077
Restart=on-failure
RestartSec=2

# Sandbox
ProtectSystem=strict
ProtectHome=yes
PrivateTmp=yes
PrivateDevices=yes
NoNewPrivileges=yes
CapabilityBoundingSet=
ProtectKernelTunables=yes
ProtectKernelModules=yes
ProtectKernelLogs=yes
ProtectControlGroups=yes
ProtectClock=yes
ProtectHostname=yes
ProtectProc=invisible
ProcSubset=pid
RestrictAddressFamilies=AF_INET AF_INET6 AF_UNIX AF_NETLINK
RestrictNamespaces=yes
RestrictRealtime=yes
RestrictSUIDSGID=yes
LockPersonality=yes
MemoryDenyWriteExecute=yes
SystemCallArchitectures=native
SystemCallFilter=@system-service
SystemCallErrorNumber=EPERM

# Resources: one tenant must not take the whole host
MemoryHigh=96M
MemoryMax=128M
TasksMax=96

[Install]
WantedBy=multi-user.target
```

Each tenant gets a port and its https public URL in its own env file, then starts:

```bash
sudo mkdir -p /etc/anchorbolt
printf '%s\n' 'AB_PORT=18101' 'AB_PUBLIC_URL=https://t1.example.com' | sudo tee /etc/anchorbolt/tenant-1.env
sudo systemctl daemon-reload
sudo systemctl enable --now anchorbolt-serve@1
```

- **`User=ab-t%i` next to `DynamicUser=yes`.** `DynamicUser=yes` alone names
  the user after the template, so every instance runs as the same uid — and
  processes with the same uid can signal each other. One user per tenant
  keeps them apart.
- **One `StateDirectory` per instance.** Each tenant's data lives in
  `/var/lib/private/anchorbolt-<n>` (0700, reached through the
  `/var/lib/anchorbolt-<n>` link), out of reach of the others.
- **`MemoryHigh`/`MemoryMax` and `TasksMax`.** One tenant must not take the
  whole host. An idle serve uses well under 10 MB, but live view grows it by
  25–35 MB that isn't handed back; 128 MB leaves room for that. With
  `--threads 4` serve runs about 10 threads when idle, and its worker pool
  grows to 4 × 4 + 32 = 48 under load, plus one for each held control poll
  (`--max-held-polls 32`): 80, so `TasksMax=96` leaves room for the pool and
  serve's other threads. A tenant with more than 32 venues still works (the
  others poll every 3 s); to hold more, raise `--max-held-polls` and `TasksMax`
  by the same number (serve holds only as many as fit in `TasksMax`). Tune them
  to your host.

**Token commands.** Run `token` as the tenant's own dynamic user, in a
transient unit:

```bash
sudo systemd-run --pipe --wait -q -p DynamicUser=yes -p User=ab-t1 \
    -p StateDirectory=anchorbolt-1 -p StateDirectoryMode=0700 -p UMask=0077 \
    /opt/anchorbolt/bin/anchorbolt-server token operator new alice --role admin --data /var/lib/anchorbolt-1
```

A dynamic user of the same name is shared between units and gets the same
uid, so this works whether the instance is running or stopped, and the files
it writes are already the tenant's. Keep `StateDirectoryMode=0700`: without
it, the transient unit resets the directory to systemd's default 0755. Don't
run `token` as root in a tenant's directory instead. That directory is
writable by the tenant's serve, which may be compromised, and a root process
working in it can be redirected by symlinks planted there.

**Check it.**

```bash
ps -o user=,uid= -p $(systemctl show -p MainPID --value anchorbolt-serve@1)   # → ab-t1, a uid of its own
sudo ls -l /var/lib/private                  # one anchorbolt-<n> per tenant, drwx------
# tenant 2's user can't reach tenant 1's data → Permission denied
sudo systemd-run --pipe --wait -p DynamicUser=yes -p User=ab-t2 ls /var/lib/private/anchorbolt-1
systemctl show -p MemoryMax -p TasksMax anchorbolt-serve@1   # → 134217728, 96
```

**Bind 127.0.0.1, put a reverse proxy that does not buffer responses in
front.** Every instance listens on loopback only; the proxy terminates TLS and
routes each tenant's hostname to its port. That proxy must **not buffer
responses**:
live view and other streams are long responses, and a buffering proxy reads
them as fast as serve sends while a slow client drains them slowly. The
backlog piles up in the proxy's memory until it runs out — and then one
tenant's slow viewer is a DoS for every tenant. (serve already drops frames
for a slow reader, but only when it can see the reader; a buffering proxy
hides it.) serve sends `X-Accel-Buffering: no` on its streams, which nginx
honors; for nginx, say it explicitly anyway and add limits. Requests are the
other way round: let the proxy buffer request bodies (nginx's default), so a
request reaches serve only once it has fully arrived, and keep the
per-address connection limit below the workers ordinary requests have (48 for
`--threads 4`). A venue's held poll counts as one connection there too, so with
many venues behind one address raise `--threads` and the limit together:

```nginx
limit_conn_zone $binary_remote_addr zone=ab_perip:10m;

server {
    listen 443 ssl;
    server_name t1.ops.example.com;
    # ssl_certificate / ssl_certificate_key ...

    location / {
        proxy_pass http://127.0.0.1:18101;
        proxy_http_version 1.1;
        proxy_set_header Host $host;
        proxy_set_header X-Forwarded-Proto $scheme;   # overwrites any client-sent value; keep that with any other proxy
        proxy_buffering off;            # pass each live frame on at once
        # request bodies stay buffered (the default): serve gets each request whole
        client_max_body_size 16m;       # serve accepts up to 16 MB; the 1m default 413s live frames and screenshots
        client_header_timeout 10s;
        client_body_timeout 10s;        # between two reads of a request body
        proxy_read_timeout 1h;          # live streams stay open
        limit_conn ab_perip 40;         # per client address, below serve's 48 ordinary workers (venues behind one NAT share it, a held poll each)
    }
}
```

Give the proxy itself a memory ceiling too (for nginx, a `MemoryMax=` in a
drop-in for `nginx.service`), so that if something does pile up, the proxy is
what gets restarted rather than the host. With any other proxy, check how it
handles streaming responses before you rely on it.

For every flag, run `anchorbolt --help` (and `anchorbolt-server --help` for the
server). For the design behind all this, read
the [Architecture doc](ARCHITECTURE.md).

---

## 11. Set up a fresh venue machine

The steps above assume the app is already on the venue machine. On a fresh
Linux machine (Debian/Ubuntu) — a new mini PC, a rented one — two commands
get it there.

**Install AnchorBolt:**

```bash
curl -fsSL https://raw.githubusercontent.com/tettou771/anchorbolt/main/scripts/install.sh | bash

# no curl on the machine? wget does the same:
wget -qO- https://raw.githubusercontent.com/tettou771/anchorbolt/main/scripts/install.sh | bash
```

Everything is built from source in your home directory: TrussC and `trusscli`
(skipped when a `trusscli` is already on PATH) and AnchorBolt's venue binary
`anchorbolt` (not the fleet server `anchorbolt-server`), under
`~/.local/share/anchorbolt`, with `anchorbolt` and `trusscli` linked into
`~/.local/bin`. sudo is used only to install missing system packages (git, a
compiler, `ssh-keygen`, TrussC's development libraries), and the script asks
before it does. The questions and sudo's password prompt are read from the
terminal, so they work in the piped form above too. To answer yes to every
question, run it with `bash -s -- -y` instead of `bash`.

At the end it checks the `PATH` of the shell you started it from. When
`~/.local/bin` is not on it — a user that never had that directory at login,
such as a fresh one — it says so, and the `Next:` lines start with
`export PATH="$HOME/.local/bin:$PATH"` for that shell. On Ubuntu, `~/.profile`
adds `~/.local/bin` at the next login once the directory exists; a new
terminal window alone is not a new login.

On a fresh Ubuntu user, the first desktop login shows Ubuntu's Welcome
wizard. Click through it (or close it) once before setting up the exhibit:
it would otherwise come up again over the app at the first automatic login.

**On Windows 10 / 11** (newly added), in PowerShell — no administrator
needed to start it:

```powershell
irm https://raw.githubusercontent.com/tettou771/anchorbolt/main/scripts/install.ps1 | iex

# or from a downloaded copy (the default execution policy does not run .ps1 files):
powershell -ExecutionPolicy Bypass -File install.ps1
```

The same steps as on Linux, under `%USERPROFILE%\anchorbolt` (`ANCHORBOLT_HOME`
picks another folder; a short ASCII path such as `C:\ab` is safest). The
script lists what is missing — git, Visual Studio 2022 Build Tools with the C++
workload, CMake tools and a Windows SDK (a multi-GB install), the OpenSSH
client — with the exact `winget` commands, and asks once. Only those installs
need administrator rights, each with its own UAC prompt; an existing Visual
Studio 2022 or 2026 with the C++ workload is used as is. It then builds
`trusscli` and AnchorBolt and, after showing the two folders, adds them to
your user `Path`. `$env:ANCHORBOLT_YES = '1'` before the `irm` line answers
yes to every question.

With Smart App Control on (Windows 11), Windows may block the freshly built,
unsigned `anchorbolt.exe` and app executables; the installer prints its state
at the end.

**Deploy the app:**

```bash
anchorbolt deploy git@github.com:you/myApp.git
```

This clones the app into `./myApp`, fetches the TrussC version and addons the
project pins, and builds it with `trusscli build --release --yes` — the same
build the dashboard's **Update** button runs later (step 7). `--ref <ref>`
checks out a branch, tag or commit; `--no-build` only clones.

For an SSH URL, `deploy` creates a key pair for this repository on this
machine and prints the public half. Add it to the repository as a **deploy
key** (on GitHub: *Settings → Deploy keys → Add deploy key*, with *Allow write
access* left off) and press Enter. The key is read-only and belongs to this
machine alone: removing it from the repository cuts off this machine and
nothing else. The clone is configured to keep using it, so remote updates pull
with it too. Without a terminal (from a script, say), `deploy` prints the key
and exits with status 2 — add the key and run the same command again. A
public repository over HTTPS needs no key.

If `deploy` stops after the clone — a build error, Ctrl+C — fix the cause and
run the same command again. It continues in the existing clone: fetches,
fast-forwards, and builds.

On Windows, a clone made by an older AnchorBolt can stop here with `cannot
fast-forward the existing clone` while `git status` shows only
` M addons.make`. An older trusscli rewrote that file with different line
endings; the content is the same. Run `git checkout -- addons.make` in the
clone once, then run `deploy` again. Current versions do not get into this
state.

**Two questions at the end.** After the build, `deploy` asks:

1. `Set up this Ubuntu machine for exhibition use? [y/n]` — only on Ubuntu
   with GNOME. A yes runs `anchorbolt kiosk` (below).
2. `Start this app automatically at login? [y/n]` — printed just above it is
   what a yes writes: the two files, with their `Exec`, `ExecStart` and
   `WorkingDirectory` lines. A yes registers it; `anchorbolt setup-autostart` (below) shows, changes
   or removes it later.

Neither has a default: Enter alone asks again. Answer in advance with
`--kiosk` / `--no-kiosk` (`--kiosk` applies every item except automatic login
without asking) and
`--autostart` / `--no-autostart`. Without a terminal and without these flags,
`deploy` asks nothing, changes nothing, and prints the commands to run later.
Both commands also work on their own, at any time.

**Pin what the app builds against.** Commit these two files with the app so
every machine builds the same thing:

- `.trussc-version` — one line naming the TrussC version, e.g. `v0.9.2`
- `addons.make` — one addon per line; an addon from another repository is
  written `owner/name@ref`

```
# addons.make
tcxOsc
someone/tcxSomething@v1.2.0
```

**Start it** with a pairing code from the dashboard (step 8):

```bash
cd myApp && anchorbolt start --server https://ops.example.com --pair 483201
```

**Start it at login: `anchorbolt setup-autostart`.**

```bash
anchorbolt setup-autostart -p myApp          # show the state, then ask
anchorbolt setup-autostart status -p myApp   # show the state only
```

`-p` takes what `start -p` takes (default: the current directory). The command
shows what is registered for the app — the files, the command line, the working
directory, the `PATH`, the config that `start` will read, whether it runs — and then
asks what to do: register, remove, show the files, or quit. To register, it shows the
whole content of what it is going to write and asks once whether to do it; only after
that `[y/n]` does it write anything. No question has a default: Enter alone asks again.

What it registers is `anchorbolt start -p <app>` when this user logs in to the
desktop; the server URL and token come from the identity saved when you paired
by hand, so pair first. It does **not** start anything now: start it by hand
this time. A second `anchorbolt start` for the same app refuses to run (exit
status 3), so the login entry never doubles one you started yourself. Removing the
registration does not stop a `start` that runs; the command prints how to stop it.

Other operating systems are not supported yet. On Linux it writes two files that
belong together, the same on every desktop; no root is needed:

| file | what it does |
|---|---|
| `~/.config/autostart/<name>.desktop` | the desktop runs it at login. It hands the display variables of this login to the systemd user manager and starts the unit |
| `~/.config/systemd/user/<name>.service` | a systemd user unit that runs `anchorbolt start -p <app>` and starts it again if it exits with an error |

The unit is not enabled for any target: `systemctl --user is-enabled` says `static`, and
that is how it should be, because the desktop entry starts it. If one of the two files is
missing, `setup-autostart` says *half registered*, and registering again completes it.

```bash
systemctl --user status anchorbolt-myApp-1a2b3c4d.service       # does it run
journalctl --user -u anchorbolt-myApp-1a2b3c4d.service          # what start printed
systemctl --user stop anchorbolt-myApp-1a2b3c4d.service         # stop it until the next login
```

After an error — for example while the app binary is missing during an update — the unit
waits 5 s the first time, the wait growing to 5 minutes over 6 restarts
(`RestartSec=5`, `RestartSteps=6`, `RestartMaxDelaySec=300`), then retries
every 5 minutes and never gives up, so the machine comes back by itself once
the cause is gone; the count starts over at each login. `RestartSteps=` needs
systemd 254 or newer (Ubuntu 24.04 has 255); with an older systemd the unit
retries every 30 s instead.

**Logout and a second login.** At a logout `start` ends, and the app with it: at once on
desktops that stop `graphical-session.target` (GNOME, KDE Plasma), on others about 10 s
later, when the user manager ends. On those others it keeps running after the logout if the user
still has another login (SSH) or lingering is on (`loginctl show-user $USER -p Linger`): the app is then
started again and again without a display, with a `restart` event each time, until the next desktop
login or until you stop the unit.
At each desktop login the entry *restarts* the unit, so a `start` that was left over
comes back with the display of the new login.

This also means that a second desktop login of the same user restarts the app and moves
it there, **and it does not come back by itself** when that second session ends: `start` goes
on trying the app on the display that is gone until the next desktop login or a reboot. Remote desktop
software that makes a session of its own for the user (xrdp, x2go, some products with a
virtual display) is such a login; software that shows the existing screen is not. To bring
the app back, log in at the machine again, or run this in a terminal of the session the app
belongs to:

```bash
systemctl --user unset-environment DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_CURRENT_DESKTOP
systemctl --user import-environment DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_CURRENT_DESKTOP
systemctl --user restart anchorbolt-myApp-1a2b3c4d.service
```

The restart also ends a remote update that is building: the next `start` puts the previous
binary back if the build had touched it, and the update has to be sent again.

**Desktops that need one more line.** The entry works where the desktop runs the files in
`~/.config/autostart`: GNOME, KDE Plasma, Xfce, LXDE and Raspberry Pi OS do. A compositor on its
own does not read them: sway, and labwc outside Raspberry Pi OS. Register as usual, then
put the start in the compositor's own config, with the unit's name from
`setup-autostart status`:

```bash
# sway: ~/.config/sway/config (one line)
exec systemctl --user import-environment DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_CURRENT_DESKTOP && systemctl --user restart anchorbolt-myApp-1a2b3c4d.service

# labwc: ~/.config/labwc/autostart (one line)
systemctl --user import-environment DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_CURRENT_DESKTOP; systemctl --user restart anchorbolt-myApp-1a2b3c4d.service
```

Do not add the line where the desktop reads `~/.config/autostart` (also a sway or labwc that you
set up to do so): the app would be restarted once at each login.

**Without systemd.** On a Linux that does not run systemd, only the desktop entry is
written, and it runs `anchorbolt start` itself. It is started once per login; nothing starts it
again after an error, and the command says so.

**Registered by an earlier version.** Up to 0.19.0 one of two other forms was
written: a unit that `graphical-session.target` starts (some desktops, Raspberry Pi OS
among them, never reach that target), or a desktop entry that runs `start` directly (not
started again after an error). They keep working as they did. `setup-autostart status`
says *registered the old way*, and whether it starts on this desktop if that can be told;
`setup-autostart` offers to replace it, showing what it writes, disables and removes.
Nothing is replaced without that yes, and `deploy --autostart` does not replace it either.

If a file was edited by hand, or points at an `anchorbolt` in another place, the
command shows each line that differs, as it is now and as it would be written. If only the
`PATH` in the unit differs (it is the one of the shell that registered it), that is shown
as a difference when you register again, before the question, and not in the state. Only
entries it wrote itself are looked at: another way to start the app that you set up
yourself is neither found nor changed. What follows `--token` or `--pair`, and the
values of `Environment=` other than `PATH`, appear as `***`; only *show the files* prints
them as they are. To see a unit together with every drop-in file that applies to it, run
`systemctl --user cat <unit>`.

Without a terminal it shows the state, writes nothing and exits with status 1. To
register without questions, deploy with `anchorbolt deploy <repo-url> --autostart`: it
writes the same files. When the command says that `systemctl --user` could not be asked, run
`systemctl --user daemon-reload` in a login of that user, or reboot: a user manager that is running already may still
have an older unit loaded. Removing always asks, so it needs a terminal. To remove the
registration from a script, do what the command does, with the file names that
`setup-autostart status` shows:

```bash
rm ~/.config/autostart/anchorbolt-myApp-1a2b3c4d.desktop
rm ~/.config/systemd/user/anchorbolt-myApp-1a2b3c4d.service
systemctl --user daemon-reload

# a unit registered by an earlier version: before its rm
systemctl --user disable anchorbolt-myApp-1a2b3c4d.service
```

In earlier versions this was `anchorbolt autostart on|off|status`. That name now only
points to the new one and exits with status 1, so a script that runs `autostart off`
leaves the entry in place; entries it wrote keep working.

The entry starts at login, not at power-on. For a machine that should come up
by itself, also turn on automatic login for this user: the `autologin` item of
`anchorbolt kiosk` (below), or *Settings → System → Users → Automatic Login*.
`setup-autostart` reads `/etc/gdm3/custom.conf` and says whether it is on already.

**Set the desktop up for an exhibition: `anchorbolt kiosk`.** It lists every
item with its mechanism — for each key, the schema or file, the value now and
the value it gets, e.g.

```
   4. Screen blanking, dimming and lock when idle  [not set]
      screen-blank: the screen stays on and unlocked however long nobody touches it
        org.gnome.desktop.session idle-delay:                  uint32 300 -> uint32 0
        org.gnome.settings-daemon.plugins.power idle-dim:      true -> false
        org.gnome.desktop.screensaver idle-activation-enabled: true -> false
        org.gnome.desktop.screensaver lock-enabled:            true -> false
```

then asks once: `Apply all [a] / choose one by one [c] / quit [q]` (no
default; `c` shows each item again and asks `[Y/n]`). Items already set are
shown as such and not asked again.

The settings act on what happens next: a Software Updater window that is
already open stays open (close it by hand), and a screen that is already
blank or locked stays so until someone wakes or unlocks it. `kiosk` says so
when it applies those two items.

| Key | What it does | Setting |
|---|---|---|
| `updates` | Software Updater no longer opens or notifies by itself (from the next login) | hides `update-notifier` for this user (`~/.config/autostart/update-notifier.desktop`, `Hidden=true`); `com.ubuntu.update-notifier` `no-show-notifications`, `regular-auto-launch-interval` |
| `release-upgrade` | no offers to upgrade to a new Ubuntu release (needs sudo) | `Prompt=never` in `/etc/update-manager/release-upgrades` |
| `notifications` | no notification banners; they still collect in the tray | `org.gnome.desktop.notifications show-banners` |
| `screen-blank` | the screen never blanks, dims or locks when idle | `org.gnome.desktop.session idle-delay`, `…power idle-dim`, `org.gnome.desktop.screensaver idle-activation-enabled`, `lock-enabled` |
| `suspend` | never suspends when idle | `org.gnome.settings-daemon.plugins.power sleep-inactive-ac-type`, `sleep-inactive-battery-type` |
| `crash-dialog` | no "problem detected" dialog after a crash | `com.ubuntu.update-notifier show-apport-crashes` |
| `apport` | crashed programs are no longer handed to apport, so no new reports appear in `/var/crash`, from now on (needs sudo) | `sudo systemctl disable --now apport.service` (stopping it runs `apport --stop`, which sets `/proc/sys/kernel/core_pattern` to `core`); `enabled=0` in `/etc/default/apport` |
| `not-responding` | no "not responding" dialog over a busy app (the watchdog handles hangs) | `org.gnome.mutter check-alive-timeout` |
| `hot-corner` | the top-left corner no longer opens the Activities overview | `org.gnome.desktop.interface enable-hot-corners` |
| `autologin` | the desktop of the current user starts at power-on without a password (needs sudo; GDM only) | `AutomaticLoginEnable=true`, `AutomaticLogin=<user>` in `[daemon]` of `/etc/gdm3/custom.conf` |

**Automatic login is asked on its own.** It is never part of "apply all" or
`--yes`. After the a/c step, `kiosk` shows its two lines and says that anyone
who powers on the machine then gets this user's desktop without a password,
and asks `[y/n]` with no default. Without a terminal it is applied only when
named: `--items autologin`. Without `/etc/gdm3/custom.conf` (another display
manager) it is shown as not available. With automatic login, a login keyring
protected by the login password stays locked, so an app that reads stored
secrets from it can be asked for that password on screen.

Settings are per user, for the user who runs it — run it as the user logged in
on the exhibit screen. The items that change files under `/etc` or a system
service run `sudo` only after you choose them; without sudo they are skipped
and reported. `--yes` applies every item
except `autologin` without asking, `--items screen-blank,suspend` only those;
without a terminal one of the two is required.

Before each change the previous value is recorded in the state directory
(`anchorbolt where` shows the file). `anchorbolt kiosk status` prints the items
and the record; `anchorbolt kiosk undo` puts the recorded values back, each
setting on its own. In a file it changes only the line of that key, back to
exactly what it was (including commented out, or no line at all), so other
edits to the same file stay — for example `WaylandEnable=false` in
`/etc/gdm3/custom.conf` next to automatic login. A setting that no longer
holds the value `kiosk` set is left alone, reported with its current value,
and kept in the record. Running `kiosk` twice is safe: the record keeps the
values from before the first run.

**See what AnchorBolt keeps here:** `anchorbolt where` lists every place it
has written on this machine — paired identities (token files), log
directories, deploy keys, autostart entries, the record of `kiosk`, and on a
server the serve pointer.

### Returning a rented machine

1. Stop AnchorBolt, remove its autostart entry
   (`anchorbolt setup-autostart -p myApp`, then `d`; and any systemd unit you made
   yourself), and delete the app folder.
2. Put the desktop settings back with `anchorbolt kiosk undo` (this also turns
   off automatic login if `kiosk` turned it on; turn it off by hand if you set
   it in Settings).
3. Remove the deploy key from the repository's settings.
4. Revoke the app's token on the dashboard (gear icon → **Apps** tab → the
   revoke button on its row), or on the server with
   `anchorbolt-server token agent revoke <app-id>` (if it ends with exit status 1
   because the disk did not confirm the change, run it again: `no agent token
   registered for ...` then means that it is done).
5. Delete the state directory `anchorbolt where` shows
   (`~/.local/state/anchorbolt` by default). If you used the installer, also
   delete `~/.local/share/anchorbolt`, the `anchorbolt` and `trusscli` links
   in `~/.local/bin`, and TrussC's caches in `~/.trussc` and
   `~/.cache/trusscli`. The first SSH clone also added the repository host to
   `~/.ssh/known_hosts`. On Windows the installer's files are
   `%USERPROFILE%\anchorbolt`, its two entries in the user `Path`, and
   `%USERPROFILE%\.trussc`.

These steps remove what AnchorBolt and the deploy put in known places. Files
the app wrote elsewhere, shell history and system logs are not covered; a full
guarantee needs an OS reinstall.

---

## 12. Remote desktop links and descriptions

**Remote desktop.** If the venue machine has RustDesk, AnyDesk, TeamViewer or
Chrome Remote Desktop installed, `anchorbolt start` finds it (at startup and
every 10 minutes) and the app's detail view shows a **remote desktop** box: the
ID with **Copy ID**, and a button that opens your own client —
`rustdesk://<ID>`, `anydesk:<ID>`, Chrome Remote Desktop's page; for
TeamViewer, **Copy command** for Windows, macOS or Linux: paste it on the
machine you are sitting at, where TeamViewer must be installed in its default
folder (otherwise change the path). Nothing to configure. IDs, links and
commands are for operators and admins; viewers and share links see only which
tools are installed.
AnchorBolt only asks the tool for its ID, with the tool's own command where it
has one: it changes no setting itself, never reads or sends a password, and the
links carry the ID only. (Whether a tool writes files of its own when asked is
up to the tool: RustDesk can write the `RustDesk.toml` of the user that runs
`start`, the file with its ID, password and key pair, and creates it for a
user that never ran RustDesk. `start` does not open that file.) A tool whose ID
can't be read (or looks wrong) shows as "installed, ID unknown", without a
link; the `remote desktop scan:` line on `start`'s console and in the app's log says why.

Before you rely on it:

- **RustDesk's public server.** With no server set at the venue, RustDesk uses
  its public server, which RustDesk describes as for testing; the box says
  "public server". For an installation, run your own server (`hbbs`/`hbbr`)
  and set it at the venue.
- **If you self-host,** set the same server in *your* RustDesk client too
  (Settings → Network → ID server, Relay server, Key). The link carries only
  the ID, so your client connects through whatever server it is set to. With
  your own server, also set `api-server` at the venue; the box warns when it
  is empty or plain `http://`.
- **If you're unexpectedly asked for a password, don't connect; verify.**
  When the tool asks for a password that it normally doesn't, check the ID
  with someone at the venue first. An ID can change (a machine made from the
  same disk image gets a new RustDesk ID); every change is in the app's event
  list as `remote-desktop`.

To keep the IDs and links off the dashboard: `anchorbolt-server serve
--remote-desktop-links off` (default `on`).

**Descriptions.** Each app's detail view has a **description**, and the wall
has one for the whole server ("about this server"): plain text, up to 2000
characters — where the machine is, who to call at the venue, which remote
desktop tool it uses. Operators and admins edit them (**Edit**); everyone
who can see the app reads them, viewers and share links included, so **don't
put passwords here**, nor a remote desktop ID that viewers should not see. Each change appears in the event list with who made it.
