# Venue ⇄ server protocol

[日本語](PROTOCOL.ja.md) ・ [← Architecture](ARCHITECTURE.md)

> **This is protocol `"0.16"`.** A venue (`anchorbolt start`) and a fleet
> server (`anchorbolt-server serve`) say which protocol numbers they speak and
> talk in one that both speak; their AnchorBolt versions may differ. Without
> one the server refuses the venue with `version_mismatch`.
> While the number is `0.x` the wire may still change; every change raises the
> number (see [Protocol numbers](#protocol-numbers)). Records an older venue
> build left in its spool are sent as they are after an upgrade, with their
> header fields computed from the current body layout.

This page is the complete reference of what goes between `anchorbolt start`
(the venue side) and `anchorbolt-server serve`: every request the venue
makes, the framing, every field, the replies, the errors and what the venue
does on each. The dashboard's and the fleet MCP's endpoints (`GET /api/...`,
`POST /api/command/...`, `/mcp`) are not part of it. The code that holds the
constants: `common/Proto.h` (proto, error codes), `common/Frames.h`
(framing), `common/Records.h` (records, limits), `common/Control.h` (control
and live).

- [Endpoints](#endpoints)
- [Protocol numbers](#protocol-numbers)
- [Common to every request](#common-to-every-request)
- [Framing](#framing)
- [Errors](#errors)
- [Compatibility rules](#compatibility-rules)
- [pair](#post-apivpair)
- [whoami](#post-apivwhoami)
- [records](#post-apivapprecords)
- [log](#post-apivapplog)
- [control](#post-apivappcontrol)
- [live](#post-apivapplive)
- [What the venue does on each reply](#what-the-venue-does-on-each-reply)
- [Limits](#limits)
- [Ids and times](#ids-and-times)

---

## Endpoints

Every venue request is a `POST` under `/api/v/` (`v` for venue), so a proxy
can tell venue traffic from browser traffic by the path.

| path | auth | body | what |
|---|---|---|---|
| `POST /api/v/pair` | none: the code is the credential | JSON | a pairing code → the app id and its agent token |
| `POST /api/v/whoami` | agent token | JSON | the agent token → its app id |
| `POST /api/v/<app>/records` | agent token | framed | heartbeats, events, thumbnails, status images, remote desktop reports |
| `POST /api/v/<app>/log` | agent token | JSON | a batch of log lines |
| `POST /api/v/<app>/control` | agent token | JSON | the command poll: acks and results up, commands down |
| `POST /api/v/<app>/live` | agent token | framed | one live frame (and its crop) |

Any other path under `/api/v/` is a `404 not_found`. A server without
`/api/v/` at all (an older AnchorBolt, or a URL that is not a fleet server)
answers 404 too; the venue reads a 404 on any of these paths as exactly that
(see [below](#what-the-venue-does-on-each-reply)).

## Protocol numbers

A protocol number is a string `"<major>.<minor>"`, such as `"0.16"`: decimal
digits (at most 5 in each part), one dot, no sign, no space, no leading zero.
Major and minor are compared as integers, so `"0.10"` is newer than `"0.9"`.

Every request and every reply, errors included, carries three of them:

| field | in a request | in a reply |
|---|---|---|
| `proto` | the number this request is written in, within the venue's own range | the number the two speak; the server's `protoMax` when the request's range was not read or does not overlap |
| `protoMin`, `protoMax` | the oldest and the newest number this venue speaks | the same for the server |

- **These fields never change.** The shape of `proto`, `protoMin`, `protoMax`,
  `error`, `message` and `version` does not change with the protocol number:
  every side can read them from every other, and so can say why the two do not
  connect.
- **Acceptance.** The server processes only requests whose `proto` is inside
  its own range (`protoMin` to `protoMax` of its replies). All three must be
  valid numbers with `protoMin` ≤ `proto` ≤ `protoMax`. Anything else is `400
  version_mismatch`, and nothing in the request is stored or run; that includes a
  request whose range overlaps the server's but whose `proto` is outside it.
  The AnchorBolt `version` in the request is for the dashboard and the logs
  only: any value, or none, is accepted (`start` always sends its own). The
  server keeps its first 32 bytes, with `?` for anything that is not printable
  ASCII.
- **Which number they speak.** The highest one in both ranges, i.e. the lower
  of the two `protoMax`. The venue writes `proto` as its own `protoMin` until
  a reply has told it the number, then as that number. It follows any later
  reply that says another one (the server was replaced), an error too, and goes
  back to `protoMin` after a `version_mismatch`. So a venue makes its first
  connection only to a server that takes its `protoMin`.
- **A server's minimum.** `serve --proto-min <0.n>` refuses requests in older
  protocols, whatever range the venue says: it raises the server's `protoMin`,
  also in its replies.
  The value must lie within the range the server speaks.
- **How the number is chosen.** It is the `0.<minor>` of the AnchorBolt version
  that first speaks that wire. A version that does not change the wire keeps
  the number of the last one that did, so the protocol number can be lower than
  the AnchorBolt version.
- **While the number is `0.x`,** every wire change raises `protoMin` and
  `protoMax` together: a build speaks one number, and a venue and a server
  connect when that number is the same.

| protocol | first AnchorBolt version | change | speaks |
|---|---|---|---|
| `0` (the integer) | 0.12.0 | the `/api/v/` endpoints; taken only from a venue of the server's own AnchorBolt version | `0` |
| `"0.15"` | 0.15.0 | `proto` is a string; `protoMin` and `protoMax` in every request and reply; the AnchorBolt version no longer has to match | `"0.15"` |
| `"0.16"` | 0.16.0 | a heartbeat says which commands its venue refuses: `refuses` in the header, `caps.call` and `caps.restart` in the body; a control request may be held until there is something to hand over: `waitSec` in the request, `waitSec` and `superseded` in the reply; `gone` in the records batch header; `omitted` and `size` on an empty `thumb` or `image` | `"0.16"` |

A venue and a server that speak different numbers of this table do not connect,
in either direction: the server answers `version_mismatch`, and the venue keeps
its data until the older side is upgraded.

## Common to every request

- **JSON nesting.** JSON from outside is limited to 64 levels (control bodies and JSON record bodies: 528); deeper input is malformed (`400 bad_request`).
- **Protocol and version.** Every request carries `proto`, `protoMin`,
  `protoMax` (see [Protocol numbers](#protocol-numbers)) and `version` (the
  venue's AnchorBolt version, e.g. `"0.19.0"`): JSON bodies at the top level,
  framed bodies in the first item's header. The server takes a request only
  when its `proto` is inside the server's range. Pair is checked before the code is
  looked at, so a code is not used up by a venue the server does not take.
- **Auth.** `Authorization: Bearer <agent token>`, an agent token minted for
  the app id in the path (`anchorbolt-server token agent new <app>` or a
  pairing code). The server compares its SHA-256 with `config/apps.json`.
  There is no open mode for venues. Operator tokens, sessions and share links
  are never accepted here, and agent tokens never on dashboard endpoints.
- **App id** (`<app>`, also a status image `name` and a record `kind`):
  `[A-Za-z0-9._-]{1,64}`, not `.` or `..`. It becomes a directory name.
- **Content-Type.** JSON bodies: `application/json`. Framed bodies:
  `application/vnd.anchorbolt.frames`. Anything else is `415
  unsupported_media_type`.
- **Replies** are always JSON (`application/json`) and always carry
  `proto`, `protoMin` and `protoMax`.
- **Field types.** A receiver treats a field that holds another JSON type
  than its table gives (a string for a bool, a fraction for an integer) as
  missing: what the table says for a missing field applies, and nothing
  else about the request or reply changes.
- **Body size.** Each endpoint has its own limit; a larger body is `413
  too_large`, before any of it is read when `Content-Length` already says so:

  | endpoint | body limit |
  |---|---|
  | `/api/v/pair`, `/api/v/whoami` | 16 KiB (16,384 bytes) |
  | `/api/v/<app>/log` | 2 MiB (2,097,152 bytes) |
  | `/api/v/<app>/live` | 10 MiB (10,485,760 bytes) |
  | `/api/v/<app>/records`, `/api/v/<app>/control` | 16 MiB (16,777,216 bytes) |

- **Body framing and time.** Pair and whoami take a body with a
  `Content-Length` only (a chunked one is `411 bad_request`), and it has to
  arrive within 10 s (`408 bad_request`). The per-app endpoints also take
  chunked bodies and have no such time limit; a body the server cannot read to
  its end is `400 bad_request`.
- **Connections.** The server keeps a connection open (1 s keep-alive) only
  for `/api/v/<app>/live` and for control polls in a fast phase; every other
  reply says `Connection: close`.

The order of the checks on a per-app endpoint: app id (`400 bad_request`),
token (`401 unauthorized`, or `500 server_error` when the app registry cannot
be read), Content-Type (`415`), body size (`413`), body syntax (`400
bad_request`), protocol (`400 version_mismatch`), then the endpoint's own
fields. The first three are answered before the body is read.

## Framing

`records` and `live` bodies are a sequence of items:

```
[u32 header length][header JSON][u32 body length][body bytes]
[u32 header length][header JSON][u32 body length][body bytes]
...
```

- Both lengths are unsigned 32-bit **big-endian** byte counts.
- The header is one JSON object, UTF-8, 1 to 65,536 bytes.
- The body is any bytes, 0 or more (a JPEG, a JSON text, opaque bytes).
- The first item is the **batch header**; its body length is 0.
- The items fill the body exactly: no padding, nothing after the last item.

It is the browser live stream's convention (`GET /api/live/<id>/stream`)
with a body length added. A body that does not parse this way (a length past
the end, a truncated length, a header that is not a JSON object, an empty
body) is `400 bad_request` with `message` saying where (`malformed frames:
item 2: body length 99 runs past the end`). Nothing of such a request is
stored.

Later, with E2E encryption, the bodies become ciphertext and the headers stay
the plaintext part; the framing does not change.

## Errors

Every error reply on a venue endpoint has this shape:

```json
{"ok": false, "error": "version_mismatch",
 "message": "AnchorBolt version mismatch: this venue (`anchorbolt start`, AnchorBolt 0.19.0) speaks protocol 0.16, this fleet server (`anchorbolt-server serve`, AnchorBolt 0.15.0) speaks protocol 0.15. Upgrade AnchorBolt on the fleet server.",
 "proto": "0.15", "protoMin": "0.15", "protoMax": "0.15", "version": "0.15.0"}
```

| field | type | meaning |
|---|---|---|
| `ok` | bool | always `false` |
| `error` | string | the code below; programs act on this |
| `message` | string | for people; may change in any release |
| `proto`, `protoMin`, `protoMax` | string | see [Protocol numbers](#protocol-numbers) |
| `version` | string | the server's AnchorBolt version |

Some errors carry more fields (`pos` with `log_moved`; `spool`, `seq`, `ahead`
with `storage_full` on records).

| code | status | when |
|---|---|---|
| `version_mismatch` | 400 | the request's `proto` is outside the server's range, or `proto`, `protoMin` or `protoMax` is missing or not valid; `message` has both ranges and says which side to upgrade |
| `unauthorized` | 401 | no token, a wrong one, or one of another app; pair: an invalid or expired code |
| `bad_request` | 400 | an invalid app id, a body that is not a JSON object, malformed frames, a missing required field (`spool`, `sentAt`, `run`), a `gone` that breaks its rules, a body that could not be read to its end |
| `bad_request` | 408 | pair, whoami: the body did not arrive within 10 s |
| `bad_request` | 411 | pair, whoami: a chunked body (no `Content-Length`) |
| `unsupported_media_type` | 415 | the wrong Content-Type |
| `too_large` | 413 | a body over the endpoint's limit (see [Common to every request](#common-to-every-request)), more than 500 records in one request, a live frame or crop over 4 MiB |
| `storage_full` | 507 | the server could not take everything: it could not write (disk full, permissions), or, on records, it cannot take more out-of-order numbers for this app ([ranges](#separate-ranges)); nothing that was not taken is acknowledged. The venue keeps it and sends it again |
| `unknown_log_source` | 400 | a log batch whose `src` is not `app` or `sup` |
| `log_moved` | 409 | a log batch that does not continue the server's position; `pos` says where it is |
| `rate_limited` | 429 | pair: 10 failed codes within 10 minutes lock all code redemption until the window passes |
| `not_found` | 404 | a path under `/api/v/` that does not exist |
| `server_error` | 500 | the app registry cannot be read, so the token could not be checked (a token in the registry the server read before keeps working); pair: the code registry is busy or cannot be read or written; anything else that went wrong on the server (e.g. a token could not be minted) |

A 5xx is a problem on the server's side and says nothing about the token or the
data: the venue keeps what it has and tries again later
([below](#what-the-venue-does-on-each-reply)). Pair is not retried
by the venue; start it again, or enter the code again.

The venue tells a version mismatch **only** by `error == "version_mismatch"`,
never by a status or the message.

## Compatibility rules

Both sides follow these rules on every request and reply of this page. They
are what lets a field, a value or a kind be added without breaking a peer
that does not know it yet.

- **Unknown fields are ignored.** A receiver reads the fields it knows by
  name and ignores every other one: in a JSON body, in a batch header or an
  item header, in a reply, in a command, in `want` and in `live`. An extra
  field never makes it refuse a request or a reply.
- **Unknown record kinds are kept, not acted on.** The server stores a record
  of a kind it does not know as opaque bytes, with the default limits and
  retention (see [records](#post-apivapprecords)), never notifies about it,
  and the dashboard ignores it. Kinds go only from the venue to the server.
- **Unknown event types are stored, not counted.** The server stores and
  lists an event whose `event` it does not know like any other event. It
  does not count it on the wall's incident badge (only `restart`, `down` and
  `alert` count), and hands it to a notification sink only when that sink
  takes all events or names that type.
- **Unknown error codes never cost data.** The venue acts on an error reply
  by its HTTP status ([below](#what-the-venue-does-on-each-reply)); the codes
  it reads itself are `version_mismatch`, and `log_moved` with its `pos` on
  the log endpoint. A code it does not know never makes it drop records, log
  lines or command results: they stay and are sent again.
- **Unknown actions are answered.** The venue answers a command whose
  `action` it does not know with `{"id", "ok": false, "error": "unknown
  action"}` (a command with `reply: false` gets no result, as always).
- **Integers are JSON integers.** A field of type int, i64 or u64 is written
  as a JSON integer, without a fraction or an exponent (`3000`, not `3000.0`
  or `3e3`). A receiver treats an integer field that holds anything else as
  missing, with what the field's table says for a missing one (a record
  without a valid `seq` or `at` is skipped unsettled, a batch header without
  a valid `sentAt` is `bad_request`).
- **Protocol numbers are strings**, never JSON numbers
  ([above](#protocol-numbers)).
- **Measured values take any number.** The numbers in a heartbeat body (the
  app's health and the venue's measurements) are written with the precision
  the sender chooses; a receiver reads any JSON number there.
- **Units are fixed.** Every field has one unit, given in its table and in
  [Ids and times](#ids-and-times), and keeps it. A field added later ends its
  name with its unit (`...Ms`, `...Sec`, `...Bytes`). Times are the venue's
  Unix milliseconds.
- **Text is UTF-8.** JSON bodies and frame headers are UTF-8 without a byte
  order mark, and no object repeats a key. Text from the app, its log or the
  machine that is not valid UTF-8 is sent with U+FFFD in place of the bad
  bytes. A JSON body or frame header that does not parse is `400
  bad_request`.
- **Names.** An app id, a status image name and a record kind follow
  `[A-Za-z0-9._-]{1,64}`, not `.` or `..`.

---

## POST /api/v/pair

Turns a 6-digit pairing code into the app's id and a fresh agent token. An
admin makes the code on the dashboard (`POST /api/admin/pair-code`); `start
--pair <code>` (or the onboarding prompt) redeems it. No auth.

Request (JSON):

| field | type | req | meaning |
|---|---|---|---|
| `proto`, `protoMin`, `protoMax` | string | yes | see [Protocol numbers](#protocol-numbers) |
| `version` | string | no | the venue's AnchorBolt version |
| `code` | string | yes | the 6-digit code, single use, valid 600 s |

Reply `200`:

| field | type | meaning |
|---|---|---|
| `ok` | bool | true |
| `proto`, `protoMin`, `protoMax` | string | see [Protocol numbers](#protocol-numbers) |
| `app` | string | the app id |
| `token` | string | the agent token, `tc-` + 64 hex digits; shown once |

Errors: `version_mismatch` (the code is not used), `unauthorized` (an
invalid, expired or non-pairing code; counts toward the guard), `rate_limited`,
`bad_request`, `too_large`, `unsupported_media_type`, `server_error`, and the
408 and 411 above. Redeeming consumes the code even when it has expired.
Pairing again replaces the app's token: the old one stops working.

The venue saves the id and token and goes on; on any error it prints
`pairing failed (HTTP <status>): <why>` and exits (`start --pair`)
or asks again (the prompt).

## POST /api/v/whoami

Resolves the app id of an agent token. The venue asks when it has a token but
no known id, when the token differs from the saved one, or after a 401 or 403
under the known id. An accepted records or log request confirms a known id as well.
Checks after a refusal happen at most once a minute,
even when whoami confirms the same id and refusals continue.

Without a known id, the venue asks again after 5, 10, 20, 40, then 60 s when
there is no answer, a 5xx, 429 or 408; otherwise it asks every 60 s. Meanwhile
the app runs, records stay in the spool and logs in the log folder, and the
venue sends no other request to the server. The saved identity is written
only after a valid answer.

Request: `Authorization: Bearer <agent token>`, JSON:

| field | type | req | meaning |
|---|---|---|---|
| `proto`, `protoMin`, `protoMax` | string | yes | see [Protocol numbers](#protocol-numbers) |
| `version` | string | no | the venue's version |

Reply `200`: `{"ok": true, "proto": "0.16", "protoMin": "0.16",
"protoMax": "0.16", "app": "<id>"}`.

Errors: `version_mismatch` (checked before the token), `unauthorized` (an
unknown or revoked token), `bad_request`, `too_large`,
`unsupported_media_type`, `server_error` (the app registry cannot be read), and
the 408 and 411 above.

## POST /api/v/&lt;app&gt;/records

Everything the venue reports except logs and live frames is a **record**: a
sequence number in the venue's spool, the venue time it was made, a kind and
a body. The venue writes each record to its spool before sending it and
deletes it once the server has stored or settled it (see
[Record delivery](ARCHITECTURE.md#record-delivery--heartbeats-events-images)).
One request carries any mix of kinds.
A request with only the batch header (`from: 1`, no `gone`) asks for a spool's position without sending records.

Request: framed, `Content-Type: application/vnd.anchorbolt.frames`.

**Item 0, the batch header** (body length 0):

| field | type | unit | req | meaning |
|---|---|---|---|---|
| `proto`, `protoMin`, `protoMax` | string | — | yes | see [Protocol numbers](#protocol-numbers) |
| `version` | string | — | no | the venue's version |
| `spool` | string | — | yes, 1–64 chars | the spool's identity: 16 random hex digits, new when the spool is reset |
| `from` | u64 | seq | no (0) | the oldest seq the venue still has; the server counts every seq below it as settled |
| `sentAt` | i64 | venue Unix ms | yes, > 0 | when this request was sent |
| `gone` | `[[a, b], …]` | seq | no | ranges (inclusive) above `from` that the venue does not have and will never send; at most 64, below |

**`gone`: holes in the sequence.** `from` says where the venue's records begin;
`gone` names the holes behind it, for example numbers a crash skipped. The
server settles both the same way: seqs it does not hold yet count as settled, so
that `seq` in the reply can move past them. What it has stored stays stored and
readable, also inside such a range; nothing is deleted, and `seq` never goes
back. One does not replace the other: `from` covers everything below it, `gone`
only the ranges it lists. A record sent later with a seq that is settled this
way is skipped like a resend, so a venue lists only what it will not send.
Sending the same ranges again changes nothing.

When the field is there, these hold, or the whole request is `400 bad_request`
and nothing of it is stored or settled (unlike other fields, a wrong type is not
read as missing):

- an array of at most 64 pairs of JSON integers, `1` ≤ `a` ≤ `b`, ascending and
  without overlap (`[]` is allowed);
- every `a` is above `from`;
- no range contains the seq of a record in the same request;
- every `b` is below a seq the venue has shown: the highest one the server holds
  or has settled for this `spool`, or the highest record in this request.

Seqs below `from` that the server does not count as received and that no `gone`
declared are records the venue no longer sends. They are told once, as a
server-made `note` event of the app (`origin: "server"`, no notification, no
badge): `up to 1049 records (seq 51..1099) are not counted as received here, and
the venue does not send them any more`. That can include records the server had
received before another spool of the same app took this one's place. "Up to",
because a skipped number that was not declared may be among them. Declared seqs
make no note. The first request of a spool makes none either. An app gets at most
one such note per 10 minutes; what comes in between is added up into the next
one, or written when serve stops. The server's log has a line about both kinds,
for `gone` at most one per app in a minute, added up the same way. A note or line
still waiting when serve is killed is not written. `/api/apps` counts them per
app since serve started: `settled: {from, gone, omitted, ranges}` (`from` without the
first request of a spool; `omitted`: [images not delivered](#omitted-images);
`ranges`: the number of [separate
ranges](#separate-ranges) held now), absent while the counts are 0 and there is one
range.

**Items 1…n, one per record.** Header:

| field | type | unit | req | meaning |
|---|---|---|---|---|
| `seq` | u64 | — | yes, ≥ 1 | the record's number in the spool, from 1 |
| `at` | i64 | venue Unix ms | yes, > 0 | when the venue made it |
| `kind` | string | — | yes | see below; `[A-Za-z0-9._-]{1,64}` for kinds the server does not know |
| `name` | string | — | `image` | the status image's name (app id rule) |
| `event` | string | — | `event` | the event type: `restart`, `up`, `down`, `update`, `stop`, `alert`, `note` (missing or non-string = `alert`); string values must match `[A-Za-z0-9._-]{1,32}`, except `.` and `..`; otherwise refused as `invalid event type` |
| `origin` | string | — | no | optional event source: `cli` for `send-message`, absent for other venue events |
| `responding` | bool | — | `heartbeat` | the app answers its health check (missing = true) |
| `screenshots` | bool | — | `heartbeat` | images may leave this venue; false under `--no-screenshots` (missing = true) |
| `refuses` | string[] | — | no (`heartbeat`) | the command groups this venue refuses by its start options: `restart`, `update` (update and rollback), `call`, `reboot`; missing = none, unknown names are ignored |
| `omitted` | string | — | no (`thumb`, `image` with an empty body) | why the image is not here: `too_large` = the path to the server refused it (see [below](#omitted-images)); any other value is ignored |
| `size` | u64 | bytes | with `omitted` | the size of the JPEG, for the server's log |

The optional `origin` header does not change the event body.

A record with `seq` 0 or `at` ≤ 0 is skipped without being settled.

Body by kind:

| kind | body | the server |
|---|---|---|
| `heartbeat` | JSON object `{app, venue}`: `app` is the app's `tc_get_health` reply passed through (all fields, including unknown keys, except `threadCpuSeconds`); `venue` holds `cpuPercent` and `cpuThreadMaxPercent` (CPU % from two consecutive replies, only for apps that report `cpuSeconds`), `machine {memTotalBytes, memAvailBytes}` (bytes), `caps {control, update, reboot, call, restart, screenshots, mcp}` (`call` and `restart` false = refused by this venue, missing = true), `git`, `custom` (the `tc_get_status` reply, when not empty). `venue.custom` carries the app's own status reply unchanged; every other key under `venue` is written by the supervisor. `app` is absent while the app has not answered yet or does not answer, and when its reply is not a JSON object (that counts as an answer; the problem goes to the venue log only); `venue` holds `pid` (missing while an update has the app stopped), and after a missed reply `responding: false` and `silentSec`, alongside `machine`, `caps` and `git` as usual. The venue fills the header from `venue.responding` (missing = true) and `venue.caps.screenshots`, and `refuses` from its own start options | appends a row to `heartbeat-<day>.jsonl`; the newest becomes the app's health. It reads `responding`, `screenshots` and `refuses` from the **header**, never from the body |
| `event` | JSON `{"text": "<string>"}` | appends a row to `alert-<day>.jsonl`; `note` is listed but never notified or counted on the badge (see late events for other types). Over-limit `alert` / `note` events are settled without a row or notification (see Limits); an empty `text` or invalid event type is refused |
| `thumb` | the JPEG, 1 byte to 4 MiB | writes `thumbs/<stamp>.jpg`; a frame byte-identical to the newest and newer than it is acknowledged without a new file |
| `image` | the JPEG, 1 byte to 4 MiB | writes `images/<name>/<stamp>.jpg`; at most 32 names per app, counting the new names in the same request (serve keeps the newest JPEG of each name in memory, so at most 32 × 4 MiB per app) |
| `remote-desktop` | JSON array: the report `[{tool, id?, alias?, version?, config?, server?, apiServer?}]` (≤ 8 entries) | checks it again (`rdesk::sanitize`) and keeps it in memory and the app registry only, never in history; dropped when `--remote-desktop-links off`; an ID change records a `remote-desktop` event without the IDs |
| any other kind | any bytes, up to 4 MiB | stores it opaque as `other/<kind>/<stamp>-<seq>.bin` (at most 16 such kinds per app, counting the ones already in `other/` and the new ones in the same request; the newest 1000 files per kind; removed after `--keep-image-days` (defaults to `--keep-days`), and an emptied kind dir goes too), counts it, never notifies, and shows it to the dashboard as `unknown: {<kind>: {atMs, count}}` in `/api/apps` (`count`: files known for the kind; `atMs` 0 for kinds only found on disk; the dashboard ignores it) |

A record the server will never take (an empty or oversized image, a 33rd
image name, an event without text or with an invalid type, a heartbeat body
that is not an object, a kind name outside the rule) is logged on the server and **refused**: settled
and listed in `refused`, so it does not block the ones behind it. A thumb or
image whose JPEG is gone from the venue goes with an empty body and is
refused this way.

<a id="omitted-images"></a>**Images too large for the path.** Something between
the venue and the server (a reverse proxy's body limit, most often) can refuse an
image the server itself would take. The venue then holds this image and every
other one at least as large, without sending them, and tries the smallest now and then:
after 60 s, doubling up to 10 minutes. When one gets through, the others follow.
An image is given up when it has been held for at least an hour, the path
refused at least five tries of an image no larger than it in that time while
other records got through, and a last try of the image itself was refused too. While
more than 1,024 images wait, the oldest get that last try at once. It
then goes as an item with an empty body, `omitted: "too_large"` and `size`:
the record exists on the venue but will not be delivered. The server settles it
like any empty image (listed in `refused`, no row, no file, no place in the
timeline), counts it in `settled.omitted` of `/api/apps` and logs it at most once a
minute per app. It is final: the image is not sent again when the path takes
larger bodies later. The venue keeps the JPEG (see
[Architecture](ARCHITECTURE.md#images-too-large-for-the-path)). Events and
heartbeats are never given up. A server that does not know the fields settles the
item as an empty image.

Reply (`200`, or `507` when something could not be written or taken):

| field | type | meaning |
|---|---|---|
| `ok` | bool | false when a write failed or a record was left out ([ranges](#separate-ranges)) |
| `proto`, `protoMin`, `protoMax` | string | see [Protocol numbers](#protocol-numbers) |
| `spool` | string | the spool the server tracks (the venue ignores a reply for another one) |
| `seq` | u64 | every seq up to this one is stored or settled |
| `ahead` | `[[a, b], …]` | stored or settled ranges past `seq` (inclusive) |
| `refused` | `[seq, …]` | only when some were: refused and settled in this request |
| `error`, `message`, `version` | | only with 507: `storage_full` |

The server deduplicates by (`spool`, `seq`): a resend is harmless, and a seq
it holds is skipped. A new `spool` starts a new sequence. A record is
**stored** once the server has done what the table above says for its kind
(for most kinds: written it to disk), and **settled** without being stored when the server refuses
it (listed in `refused`), when it is an `alert` / `note` event over
`--messages-per-min` (not listed in `refused`; see Limits), or when its seq is
below the batch header's `from` or in its `gone`.
`seq` and `ahead` cover both; nothing else is acknowledged.

<a id="separate-ranges"></a>**Separate ranges.** The server keeps at most 4,096
separate ranges of received numbers per app, `seq`'s and those in `ahead`
together (the start of the sequence always fits, and what a position file already
holds is kept). At the limit a record that fills a gap or extends a range is
stored as always. One that would start another range is not: the reply is `507
storage_full` with the usual `spool`, `seq` and `ahead`, and `message` names the
lowest missing seq. The venue keeps its records and sends what fills the gaps;
the others fit again as ranges join. While the gaps are not filled (records the
path to the server never lets through, for example) no newer record that would
start a range is taken, and the app counts as offline once its newest stored
record is old enough. A `gone` that would pass the limit is `400 bad_request`.
`/api/apps` has the current number in `settled.ranges`, and the server's log says
at most once an hour that an app is past half the limit, with the lowest missing
seq.

**Time.** The server stores a record at `arrival − max(0, sentAt − at)`,
i.e. the elapsed time on the venue's clock applied to the server's clock;
`sentAt − arrival` is shown on the dashboard as the venue's clock skew when it
is 30 s or more.

## POST /api/v/&lt;app&gt;/log

The app's log and the supervisor's event log, shipped from the venue's daily
files. The position is the venue file's name and a byte offset, per source.
(Logs become records later; until then they keep this endpoint.)

Request (JSON):

| field | type | unit | req | meaning |
|---|---|---|---|---|
| `proto`, `protoMin`, `protoMax` | string | — | yes | see [Protocol numbers](#protocol-numbers) |
| `version` | string | — | no | the venue's version |
| `src` | string | — | no (`app`) | `app` (the app's `TRUSSC_LOG_FILE`) or `sup` (the supervisor's log) |
| `file` | string | — | yes | the venue's daily file name, e.g. `app-2026-12-22.log`; in `--no-disk` `app-mem-<id>.log` |
| `end` | i64 | byte offset | yes | the batch ends here in `file` |
| `lines` | string[] | — | yes | complete lines as written (no newline); any time stamp is inside the text. Empty together with an empty `file` and `end` 0: the server stores nothing and keeps its position (the venue asks this way whether a small request gets through) |
| `prev` | `{file, end}` or `null` | byte offset | yes | the server position the venue believes this continues (null = none) |
| `reset` | bool | — | no | take it regardless of `prev` (a fresh `--no-disk` store, after a dropped line, or a resend from a file the server's position is not in) |

The server appends a batch when it holds no position for `src`, when `prev`
equals its position, or when `reset` is true. A batch that ends exactly at its
position (same `file` and `end`) is the resend of one whose reply was lost:
confirmed, not appended again. Each line is stored with the server's local
time (`HH:MM:SS`) in `log-<server day>.jsonl`.

**With a daily cap, a `200` does not mean that every line is stored.** The
server can limit the log it stores per app and day
(`serve --max-log-mb-per-day`, see [Limits](#limits)). A batch past the cap is
received as always: the reply is the same `200`, `pos` is the end of the whole
batch, and the venue goes on from there without sending the lines again. Its
lines are stored up to the last one that fits, and no further line of that
source is stored that day, unless an operator clears the day's stored log on the
server: lines after that are stored again, and the position does not change. The
reply does not say so. It is visible at the
server: marker rows in the day's stored log (where it stops, and the totals of
the lines that were not stored as the day's last row), `notStored` in
`/api/log/<app>?date=` and in `/api/apps`, and one `alert` event a day. The
venue's own log files are not touched.

Reply `200`:

| field | type | meaning |
|---|---|---|
| `ok` | bool | true |
| `proto`, `protoMin`, `protoMax` | string | see [Protocol numbers](#protocol-numbers) |
| `pos` | `{file, end}` or `null` | the server's position for `src` now: what it has received, stored or past the daily cap |

Errors: `log_moved` (409, with `pos`: the venue moves its cursor there),
`storage_full` (507: nothing appended, the position stays),
`unknown_log_source`, and the common ones.

## POST /api/v/&lt;app&gt;/control

The command channel's poll. The venue sends it every 3 s, every 0.5 s for 30
s after it received a command, while it streams live, and while the reply's
`pollMs` asks for it. Commands also arrive in the replies to live frames.
A request may ask the server to hold its reply until there is something to
hand over (`waitSec`, [below](#held-polls)); `start` does not ask for it yet.

Request (JSON):

| field | type | unit | req | meaning |
|---|---|---|---|---|
| `proto`, `protoMin`, `protoMax` | string | — | yes | see [Protocol numbers](#protocol-numbers) |
| `version` | string | — | no | the venue's version; the server keeps it for the dashboard (`agent` in `/api/apps`) |
| `run` | string | — | yes, 1–64 chars | this `start` process: 16 random hex digits, new on every start |
| `uptime` | i64 | s | no (−1) | the venue machine's uptime (monotonic), −1 = unknown; used to tell whether a reboot happened |
| `ack` | string[] | — | no | ids of commands received (the server reads up to 256) |
| `results` | object[] | — | no | finished commands (the server reads up to 64), below |
| `closing` | bool | — | no | the venue's last poll before it exits: nothing new is handed to it, and it is not held |
| `waitSec` | int | s | no (0) | the server may hold the reply for up to this long when it has nothing to hand over; 0 or less = answer at once |

A result: `{"id": "<command id>", "ok": true, "result": {...}}` or `{"id",
"ok": false, "error": "<text>"}`. `result` is `{message}` for restart, update,
rollback and reboot, the MCP `tools/list` result for `list_tools`, and the
tool's raw result for `call` (for an image tool it holds the base64 JPEG).
A `call` result carries `isError: true` when the app's tool reported an
error: with `ok: true` and the tool's content as `result`, or `ok: false`
and the tool's text as `error`. Live input (`reply: false`) gets no result.
Tool calls and their results pass through the server in plaintext and are
not written to its disk. A result whose JSON is over 8 MiB is sent as
`{"id", "ok": false, "error": "result too large (<n> bytes)"}` instead; after
a 413 the venue sends the results one per poll, and one refused alone is
replaced the same way.

Reply `200`:

| field | type | unit | meaning |
|---|---|---|---|
| `proto`, `protoMin`, `protoMax` | string | — | see [Protocol numbers](#protocol-numbers) |
| `cmds` | object[] | — | commands for this run, at most 32 |
| `live` | object or `null` | — | `null` = do not stream; an object = stream, below |
| `pollMs` | int | ms | 500 while an operator has the app's detail view open, else 3000; the venue clamps it to 500–3000 |
| `want` | object | — | what else the server asks of the venue; `{}` = nothing |
| `waitSec` | int | s | only when the request asked to wait: the wait this request was given, at most 25; 0 = it was not held |
| `superseded` | string | — | only on a held poll that a later request of the same app released: `run` = that request is from the same run, `other` = from another run (two `start` processes use one app id) |

`want`:

| field | type | meaning |
|---|---|---|
| `remoteDesktop` | bool | send `remote-desktop` records (present, true, while `serve --remote-desktop-links on`); absent = do not scan |

`live` (fields the venue reads):

| field | type | unit | meaning |
|---|---|---|---|
| `maxWidth` | int | px | the frame width cap: `--live-max-width` (default 1920), or the smallest width a watching browser asked for; the venue clamps it to 320–3840 |
| `mode` | string | — | `speed`, `balanced` or `detail` (anything else = balanced) |
| `maxWidthSet` | bool | — | `--live-max-width` was given (detail honours only that cap) |
| `serverMaxWidth` | int | px | `--live-max-width` without the browsers' widths |
| `focus` | `{x, y, w?}` | x, y: 0–1 of the image; w: device px | a browser's mouse is over the frame: send a 256 px crop around it; `w` = that browser's shown width |

The venue sends at most 30 frames a second (`control::kLiveMaxFps`); its
mode's step may cap it lower. It stops by itself 10 s after the last reply
that carried a `live` object.

**Commands.** Every command has `id` (`"<8 hex serve epoch>-<n>"`, unique
across serve restarts) and `action`. The server builds the command from
these fields only, never from the caller's request as it came:

| action | other fields | what the venue does |
|---|---|---|
| `restart` | — | restarts the app; at most one per 60 s (refused under `--deny-restart`) |
| `reboot` | `by` (string: who asked; the venue cuts it to 120 chars) | stops the app and reboots the machine, or refuses with the reason; answered by the supervision loop |
| `update` | — | runs the update pipeline (refused under `--deny-update` or while one runs) |
| `rollback` | — | restores `<binary>.prev` (refused under `--deny-update`) |
| `list_tools` | — | MCP `tools/list` against the app |
| `call` | `tool` (string), `args` (object), `reply` (bool, optional) | calls the app's MCP tool (refused under `--deny-call`, live input too); `reply: false` = live input: no result, dropped if older than 3 s at the venue, expires on the server after 5 s, at most 64 queued, `tc_mouse_move` coalesced |

Delivery: a command handed to a run is resent in every reply to that run
until it is acknowledged or answered. It is never handed to another run; a
new run makes the server answer it for the caller (`the venue's anchorbolt
restarted before answering`, or for a reboot the verdict by `uptime`). The
venue drops a repeat by id (it remembers the last 1024). A command for a venue
that is not [reachable](#held-polls) fails at once. A caller waits 20 s for the
result (45 s for reboot).

Keep-alive: the server keeps the connection while the poll is in a fast
phase (a `live` object or commands in the reply, `pollMs` < 3000, acks or
results in the request, a command handed over within 30 s, or live frames
from this app within the last 2 s); otherwise, and after every held poll, it
answers `Connection: close`.

### Held polls

A control request with `waitSec` > 0 is a long poll. The server settles its
acks and results on arrival, as for any request. If it then has commands or a
`live` object for the venue, it answers at once (`waitSec: 0`). Otherwise it
holds the reply for the wait it grants: what the request asked for, at most 25
s, and less when `--offline-after` is under 55 s ((`--offline-after` − 5) / 2,
so that at least two requests arrive within it). The reply goes out as soon as

- a command or live input for this app is queued;
- a browser starts watching the app's live view or its detail view;
- a later control request of the same app arrives, from any run, or a live
  frame of another run: the held one is answered with `superseded` and no
  commands, and a later control request takes its place. An app has at most one
  held poll;
- the server stops, or the app's token is revoked or replaced on the dashboard;
- the granted wait is over.

The reply is the one a request arriving at that moment would get, and the agent
token is checked again first: a token that no longer counts gets `401
unauthorized` and no commands (`500 server_error` when the app registry cannot
be read, by the same rule as for any request).

`waitSec: 0` in the reply of a request that asked for more says that it was not
held: something was handed over, the request was `closing` or over 64 KiB
(headers and body), or the server holds as many polls as it takes (`serve
--max-held-polls <n>`, default 256; 0 = none). An answered poll counts until its
connection is closed, so the venue closes it at once; an app whose last two held
polls still count is not held either. The venue then goes on at the interval
above.

**The next request is the venue's to send.** Nothing is pushed outside a reply:
after every reply to a held poll the venue sends its next control request, at
once unless the reply says `superseded: "other"`. Its request timeout has to be
longer than the wait it asks for, and so has the response timeout of a proxy
in between.

**Reachable.** The server takes a venue as reachable, and queues commands for
it, while a poll of the app is held and for 10 s after its last control request
or live frame, or the end of a held poll. `/api/apps` says which in `control`:
`held`, `polling` or `gone` (`live` is true for the first two). A connection
that is closed ends the held poll within about a second (without commands);
when a proxy keeps it open although the venue is gone, `held` lasts until the wait is over. Whether an app
is offline does not depend on it: that is judged by the time of its newest
record (`--offline-after`), never by a held poll.

## POST /api/v/&lt;app&gt;/live

One live frame while a browser watches (`live` in the replies). Up to 4
requests are in flight at once (2 in detail mode); the server keeps only the
newest frame of a run.

Request: framed, `Content-Type: application/vnd.anchorbolt.frames`.

**Item 0, the batch header** (body length 0):

| field | type | unit | req | meaning |
|---|---|---|---|---|
| `proto`, `protoMin`, `protoMax` | string | — | yes | see [Protocol numbers](#protocol-numbers) |
| `version` | string | — | no | the venue's version |
| `run` | string | — | yes, 1–64 | same as control |
| `uptime` | i64 | s | no | same as control |
| `ack` | string[] | — | no | same as control (up to 256) |

**Item 1, the frame** (body: the frame's JPEG, at most 4 MiB):

| field | type | unit | req | meaning |
|---|---|---|---|---|
| `frame` | u64 | — | yes | the frame's number in the run, from 1; an older number than the newest stored for the run is not stored |
| `at` | i64 | venue Unix ms | yes | when the venue got the frame from the app; the server keeps its own receive time too |
| `step` | int | — | yes | the venue's ladder step (0 = sharpest; its meaning depends on `live.mode`), clamped to 0–99 |
| `window` | `{width, height, dpiScale}` | points, points, px per point (0 = unknown) | no | the app's window for this frame, for click mapping; absent when unknown |

**Item 2, the crop** (only while `live.focus` asks for one; body: the crop's
JPEG, at most 4 MiB):

| field | type | unit | meaning |
|---|---|---|---|
| `crop` | `{x, y, w, h, sourceWidth, sourceHeight}` | image px | the crop's rect in the window's image and the window's size, integers 0–100000 (w, h, sourceWidth, sourceHeight > 0); a crop that says otherwise is dropped, the frame kept |

Items after the crop are ignored. A request without item 1 only
acknowledges (and gets a reply). The frame's
width and quality are the venue's own choice by its step; they are not sent
as values.

Reply `200`: the same as control's (`{proto, protoMin, protoMax, cmds, live, pollMs, want}`), so
input lands with the next frame. Live requests have no `results` and do not
update the version kept for the dashboard. Errors: the common ones, and
`too_large` for a frame or crop over 4 MiB.

---

## What the venue does on each reply

"Slowly" = the request (or the same batch) is tried again in 60 s; the data
stays where it is. The venue never drops data on an error: only a record the
server names in `refused`, or a message over `--messages-per-min`, is settled
without being stored, and a log line only in the 413 case below. A log line
past the server's daily cap is answered `200` and not stored there; to the
venue it is delivered.

A "valid `proto`" in a reply: `proto`, `protoMin` and `protoMax` are valid
numbers, `protoMin` ≤ `proto` ≤ `protoMax`, and `proto` is within the venue's
own range.

**Records** (`ServerPush::reply`, `PushSender::sendBatch`):

| reply | class | venue |
|---|---|---|
| 200 with a valid `proto` and `spool` | stored | takes `seq` / `ahead` as the truth, settles the spool, logs `refused`; if `seq` is past its own last seq it starts a new spool id |
| 507 with `spool` | partial | the same for what got through; the rest goes next cycle |
| `version_mismatch`, or 404 | mismatch | says it once (log and event log) and retries slowly; records stay spooled |
| 401, 403 | refused | says once "check the agent token"; slowly; also asks whoami, at most once a minute |
| 413 | too large | a record that makes up over half the refused request goes alone next while the others go on without it; otherwise halves the records per request and tries again next cycle (doubles back after each success; the live window and the backlog keep separate counts, and the live window packs heartbeats and events before images). One record refused alone is **held** when the server has taken a request from this process and every one it took was smaller: it stays in the spool while the other records go on, and a reboot does not wait for it. Otherwise (nothing taken yet, or a request at least as big went through) nothing is held, all records wait 60 s, and the venue forgets what the server took: the path may have shrunk (a proxy's limit lowered), so the next request that goes through sets the measure again and the record is held on its next try if it is still too big. A held `thumb` or `image`: see [images too large for the path](#omitted-images). Any other held record waits on its own (60 s, doubling up to 1 h; at most 64 held) until the spool cap (`--spool-keep`, `--spool-max-mb`) drops it |
| 400 (other codes), 415, a 200 that is not this shape | rejected | logs the error once per distinct reply; slowly; the batch is kept |
| 5xx (no `spool`), 429, no answer | retry | next poll cycle |

**Log** (`ServerPush::logs`, `LogShipper::shipOne`):

| reply | class | venue |
|---|---|---|
| 200 with `ok` and a valid `proto` | accepted | advances its cursor |
| `log_moved` (409) with `pos` | moved | moves its cursor to `pos` (back or forward); if that spot is gone locally, resends from the oldest file not older than it, as a reset |
| `version_mismatch`, or 404 | mismatch | says it once; slowly; the batch is kept |
| 401, 403 | refused | says once; slowly; also asks whoami, at most once a minute |
| 413 | too large | halves the lines per batch and rebuilds it; a single line refused: the venue asks with a batch that has no `lines` and an empty `file`, and if the server answers that itself (200, 409 or another error in its JSON) sends the line once more; it is dropped only when it is refused again and its request is bigger than every request the server took from this process (logged with its size; the next batch is a reset); else (the small one is refused, too, or one at least as big went through) kept and tried slowly |
| 400 (incl. `unknown_log_source`), 415, a 200 that is not this shape | rejected | logs once per distinct reply; slowly; the batch is kept |
| 5xx (incl. `storage_full`), 429, no answer | retry | next poll cycle, same batch |

**Control** (`CommandChannel::controlLoop`):

| reply | venue |
|---|---|
| 200 with a valid `proto` | clears the acks it sent, takes `cmds`, `live`, `want`, `pollMs` |
| `version_mismatch`, or 404 | says it once; next poll in 60 s; results are kept and sent again |
| 401, 403 | says once; 60 s; also asks whoami, at most once a minute |
| 413 | the results go one per poll from now on (until they are out); a result refused alone becomes the `result too large` error when its poll is bigger than every poll the server took from this process (and it took one), else it is kept, the measure is forgotten and the next poll goes without results to take it again (so the next 413 of that result alone turns it into the error); 60 s |
| 400, 415, a 200 that is not this shape | logs once per distinct reply; 60 s |
| anything else, no answer | "unreachable" once; the normal interval |

**Live** (`CommandChannel::uploadLoop`): 200 with a valid `proto` → clears the
acks it sent and takes the reply like control's; `version_mismatch` or 404 →
said once (same note as the others); 401/403 → said once, also asks whoami
(at most once a minute across all channels); any failure counts
as a failed post for the ladder (the frame is not resent: the next one
follows).

**The one note.** Whichever channel hits a mismatch or a 404 first, the venue
says it once, in its log and its event log:

```
[server] the fleet server does not take this venue (records, HTTP 404): this server has no /api/v venue endpoints: it runs an older AnchorBolt, or --server is not a fleet server (this venue runs AnchorBolt 0.19.0, protocol 0.16). Records and logs stay queued here and are retried every 60 s; the app is supervised as usual
```

(for a mismatch the text after the status is the server's `message`; for a
server from before protocol ranges, whose reply says the integer `0`, it is
the venue's own: that the fleet server is the side to upgrade). The first
request that goes through again says `[server] the fleet server takes this
venue's protocol now`.

## Limits

| what | value |
|---|---|
| request body: pair, whoami | 16 KiB (`413 too_large`), with a `Content-Length` (`411`), within 10 s (`408`) |
| request body: log | 2 MiB (`413 too_large`) |
| request body: live | 10 MiB (`413 too_large`) |
| request body: records, control | 16 MiB (`413 too_large`) |
| JSON nesting | 64 levels; control bodies and JSON record bodies: 528; deeper input is malformed (`400 bad_request`) |
| frame header | 64 KiB |
| records per request | 500 (`413 too_large`) |
| separate ranges of received numbers per app | 4,096 ([`507 storage_full`](#separate-ranges) for a record that would start another) |
| `gone` ranges per request | 64 (`400 bad_request`); no note, counted in `/api/apps` |
| JSON records per request (venue) | 512 KiB of their spooled lines |
| one records request (venue) | 8 MiB in all, the first record always fits |
| event type | `[A-Za-z0-9._-]{1,32}`, except `.` and `..` (otherwise refused: `invalid event type`) |
| venue `alert` / `note` events per app | `serve --messages-per-min <n>` (0–10000, default 1000, 0 = no limit); shared 60 s window from the first message; excess settled without rows, not listed in `refused` |
| thumb / image / other-kind body | 4 MiB (refused) |
| status image names per app | 32 (a new name past that is refused) |
| other kinds per app | 16 (refused); 1000 files per kind kept |
| one command result (venue) | 8 MiB of JSON (bigger: sent as an error) |
| live frame, crop | 4 MiB each (`413 too_large`) |
| control acks / results per request | 256 / 64 (more are ignored) |
| commands per reply | 32 |
| held control polls | one per app, `serve --max-held-polls <n>` in all (0–2048, default 256, 0 = none held); each at most 25 s; request (headers and body) at most 64 KiB (otherwise answered at once, `waitSec: 0`) |
| pairing code | 6 digits, 600 s, single use; 10 failures in 10 min lock redemption |
| log batch (venue) | 500 lines, 256 KiB of file text |
| stored log per app and server day | `serve --max-log-mb-per-day <n>` (0–100000 MB of 1,048,576 bytes, default 0 = no cap); `sup` lines have 1 MB more; the rest is answered `200` and not stored |
| live | 30 fps at most; `maxWidth` 320–3840 |
| venue request timeouts | records and log 10 s (exit drain 3 s); control 10 s, 30 s with results (exit 2 s); live 5 s (detail 30 s); pair and whoami 5 s |
| whoami retries (venue) | without a known id: 5, 10, 20, 40, then 60 s for no answer, 5xx, 429 or 408; 60 s otherwise. Checks after a refusal under a known id: at most once a minute across all channels |

`--messages-per-min` counts every venue event of type `alert` or `note`,
whatever produced it: app alerts (`tc_get_alerts`), `send-message`, and the
supervisor's own rare alerts (for example, `reboot failed: ...`). A message
whose row could not be written (for example, disk full, `507`) does not count
against the limit, so its resend is not counted twice.

Over-limit messages are counted, not stored, listed or notified. When the
window closes (the next records request after it expires, the server's 10 s
watcher pass, or
a clean serve stop), any counts become one summary event with `origin: "server"`.
It is an `alert` if any counted message was an alert, otherwise a `note`.
Event types `restart`, `up`, `down`, `update`, `stop` and server-made events
are not limited; counts stay in memory.

`--max-log-mb-per-day` counts the stored rows of both log sources together, by
the size of the day's file. The day is the server's local date when the batch
arrives, whatever times the lines contain: a backlog sent after the venue was
offline counts on the day it arrives. Each day has its own room, from the
server's local midnight.

## Ids and times

| item | form | clock / scope |
|---|---|---|
| app id, image name, record kind | `[A-Za-z0-9._-]{1,64}` | chosen by an admin / the app |
| agent token | `tc-` + 64 hex digits | per app; re-pairing replaces it |
| `spool` | 16 hex digits | per venue spool (new when reset; per process under `--no-disk`) |
| `seq` | u64 from 1 | per spool; dedup key (`spool`, `seq`) |
| `run` | 16 hex digits | per `start` process |
| command `id` | `<8 hex>-<n>` | per serve process epoch |
| `frame` | u64 from 1 | per run |
| log position | (`file`, byte offset `end`) | per `src` |
| `at`, `sentAt` (records), `at` (live) | i64 ms | venue Unix time |
| stored record time | `arrival − max(0, sentAt − at)` | server clock (local `YYYY-MM-DDTHH:MM:SS` in rows, `YYYYMMDD-HHMMSS` in file names) |
| log line time | `HH:MM:SS` | server local time at arrival |
| `uptime` | i64 s | venue machine, monotonic |
| `pollMs` | int ms | — |
| `waitSec` | int s | the server's monotonic clock, from the request's arrival |
| `venue.silentSec` (heartbeat) | s | venue |
