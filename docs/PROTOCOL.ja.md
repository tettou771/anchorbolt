# venue ⇄ server の protocol

[English](PROTOCOL.md) ・ [← Architecture](ARCHITECTURE.ja.md)

> **これは protocol `"0.16"` です。** venue（`anchorbolt start`）と fleet
> server（`anchorbolt-server serve`）は、話せる protocol の番号の範囲を互いに
> 知らせ、両方が話せる番号で話します。AnchorBolt の version は違ってもかまいません。
> そういう番号が無ければ、server は venue を `version_mismatch` で断ります。番号が `0.x`
> の間は wire がまだ変わり得ます。変わるたびに番号が上がります
> （[protocol の番号](#protocol-の番号)）。古い build の venue が spool に残した
> record は、upgrade の後もそのまま送られ、header の項目は今の body の形から
> 作られます。

このページは、`anchorbolt start`（venue の側）と `anchorbolt-server serve` の間を
通る物の完全な reference です：venue が出す request の全部、枠（framing）、
全部の項目、返事、error、それぞれに venue が何をするか。dashboard と fleet MCP
の endpoint（`GET /api/...`、`POST /api/command/...`、`/mcp`）は含みません。
定数を持つ code：`common/Proto.h`（proto、error の code）、`common/Frames.h`
（枠）、`common/Records.h`（record、上限）、`common/Control.h`（control と
live）。

- [Endpoint](#endpoint)
- [protocol の番号](#protocol-の番号)
- [どの request にも共通](#どの-request-にも共通)
- [枠（framing）](#枠framing)
- [Error](#error)
- [互換の決まり](#互換の決まり)
- [pair](#post-apivpair)
- [whoami](#post-apivwhoami)
- [records](#post-apivapprecords)
- [log](#post-apivapplog)
- [control](#post-apivappcontrol)
- [live](#post-apivapplive)
- [返事ごとに venue がする事](#返事ごとに-venue-がする事)
- [上限](#上限)
- [id と時刻](#id-と時刻)

---

## Endpoint

venue の request は全部 `/api/v/`（`v` は venue）の下への `POST` です。proxy は
path で venue の traffic と browser の traffic を見分けられます。

| path | 認証 | body | 中身 |
|---|---|---|---|
| `POST /api/v/pair` | 無し：code が credential | JSON | pairing の code → app id とその agent token |
| `POST /api/v/whoami` | agent token | JSON | agent token → その app id |
| `POST /api/v/<app>/records` | agent token | 枠 | heartbeat、event、thumbnail、status image、remote desktop の報告 |
| `POST /api/v/<app>/log` | agent token | JSON | log の行の batch |
| `POST /api/v/<app>/control` | agent token | JSON | command の poll：ack と結果を上げ、command を受け取る |
| `POST /api/v/<app>/live` | agent token | 枠 | live の frame 1枚（と crop） |

`/api/v/` の下のそれ以外の path は `404 not_found` です。`/api/v/` を持たない
server（古い AnchorBolt、または fleet server ではない URL）も 404 を返します。
venue はこれらの path の 404 を、そのままその意味に読みます
（[下](#返事ごとに-venue-がする事)）。

## protocol の番号

protocol の番号は、`"0.16"` のような文字列 `"<major>.<minor>"` です：10進の数字
（それぞれ5桁まで）と点が1つ。符号、空白、先頭の余分な 0 は付けません。major と
minor は整数として比べるので、`"0.10"` は `"0.9"` より新しい番号です。

どの request も、error を含むどの返事も、番号を3つ持ちます：

| 項目 | request では | 返事では |
|---|---|---|
| `proto` | この request を書いた番号。venue 自身の範囲の中 | 両者が話す番号。request の範囲を読まなかった時と重ならない時は server の `protoMax` |
| `protoMin`、`protoMax` | この venue が話せる一番古い番号と一番新しい番号 | server の同じ物 |

- **この項目の形は変わらない。** `proto`、`protoMin`、`protoMax`、`error`、
  `message`、`version` の形は、protocol の番号が変わっても変わりません。どの側も
  どの相手のこの項目を読めるので、繋がらない理由をいつでも言えます。
- **受け付け。** server が処理するのは、`proto` が自分の範囲（返事の `protoMin` から
  `protoMax`）の中にある request だけです。3つとも正しい番号で、
  `protoMin` ≤ `proto` ≤ `protoMax` でなければなりません。それ以外は
  `400 version_mismatch` で、request の中身は保存も実行もしません。範囲は重なるのに
  `proto` が server の範囲の外にある request も同じです。request の AnchorBolt の
  `version` は dashboard と log のためだけの物で、どんな値でも、無くても受け取ります
  （`start` はいつも自分の version を送ります）。server が持つのは先頭の 32 bytes で、
  表示できる ASCII 以外は `?` になります。
- **どの番号で話すか。** 両方の範囲に入る一番新しい番号、つまり2つの
  `protoMax` の低い方です。venue は、返事で番号を知るまで `proto` を自分の
  `protoMin` で書き、知った後はその番号で書きます。後の返事が別の番号を言えば
  （server が入れ替わった）、error の返事でも、それに合わせます。
  `version_mismatch` の後は `protoMin` に戻ります。そのため venue が最初に
  繋がれるのは、自分の `protoMin` を受け取る server だけです。
- **server の下限。** `serve --proto-min <0.n>` は、venue がどんな範囲を言っても、
  それより古い protocol の request を断ります。server の `protoMin` が上がり、返事の
  `protoMin` もその値になります。値は server が話せる範囲の中でなければなりません。
- **番号の付け方。** その wire を最初に話す AnchorBolt の version の
  `0.<minor>` です。wire を変えない version は、最後に変えた version の番号の
  ままです。そのため protocol の番号は AnchorBolt の version より小さい事が
  あります。
- **番号が `0.x` の間は、** wire を変えるたびに `protoMin` と `protoMax` を一緒に
  上げます。1つの build が話す番号は1つで、venue と server はその番号が同じ時に
  繋がります。

| protocol | 最初の AnchorBolt の version | 変わった事 | 話せる番号 |
|---|---|---|---|
| `0`（整数） | 0.12.0 | `/api/v/` の endpoint。server は自分と同じ AnchorBolt の version の venue だけを受け取る | `0` |
| `"0.15"` | 0.15.0 | `proto` が文字列に。どの request と返事にも `protoMin` と `protoMax`。AnchorBolt の version が同じでなくてもよい | `"0.15"` |
| `"0.16"` | 0.16.0 | venue が断る command を heartbeat が言う：header の `refuses`、body の `caps.call` と `caps.restart`。渡す物が出るまで control の返事を待たせられる：request の `waitSec`、返事の `waitSec` と `superseded`。records の batch の header の `gone`。空の `thumb` / `image` の `omitted` と `size` | `"0.16"` |

この表の違う番号を話す venue と server は、どちら向きにも繋がりません：
server は `version_mismatch` を返し、venue は古い側が upgrade されるまで data を
持ち続けます。

## どの request にも共通

- **JSON の入れ子。** 外部からの JSON は64段まで（control body と JSON record body は528段）。それより深い入力は不正な JSON（`400 bad_request`）として扱います。
- **protocol と version。** どの request も `proto`、`protoMin`、`protoMax`
  （[protocol の番号](#protocol-の番号)）と `version`（venue の AnchorBolt の
  version、例 `"0.19.0"`）を持ちます：JSON の body なら一番上の階層、枠の body
  なら1つ目の item の header。server は `proto` が自分の範囲の中にある時だけ受け取り
  ます。pair は code を見る前に確かめるので、server が受け取らない venue が code を
  使い切る事はありません。
- **認証。** `Authorization: Bearer <agent token>`。path の app id に発行した
  agent token（`anchorbolt-server token agent new <app>` か pairing の code）
  です。server は SHA-256 を `config/apps.json` と比べます。venue 向けの open
  mode はありません。operator の token、session、share link はここでは受け
  付けず、agent token は dashboard の endpoint では受け付けません。
- **app id**（`<app>`。status image の `name` と record の `kind` も同じ決まり）：
  `[A-Za-z0-9._-]{1,64}`、`.` と `..` は不可。directory の名前になります。
- **Content-Type。** JSON の body は `application/json`、枠の body は
  `application/vnd.anchorbolt.frames`。それ以外は `415 unsupported_media_type`。
- **返事**はいつも JSON（`application/json`）で、いつも `proto`、
  `protoMin`、`protoMax` を持ちます。
- **項目の型。** 受け手は、表の型と違う JSON の型が入った項目（bool の所に
  文字列、整数の所に小数など）を、無いものとして扱います：表に書いた「無い時」の
  扱いになり、request や返事のほかの所は変わりません。
- **body の大きさ。** 上限は endpoint ごとに違います。超えると `413 too_large`
  で、`Content-Length` で超えると分かる時は body を読む前に返します：

  | endpoint | body の上限 |
  |---|---|
  | `/api/v/pair`、`/api/v/whoami` | 16 KiB（16,384 byte） |
  | `/api/v/<app>/log` | 2 MiB（2,097,152 byte） |
  | `/api/v/<app>/live` | 10 MiB（10,485,760 byte） |
  | `/api/v/<app>/records`、`/api/v/<app>/control` | 16 MiB（16,777,216 byte） |

- **body の送り方と時間。** pair と whoami は `Content-Length` 付きの body だけを
  受け取り（chunked は `411 bad_request`）、body は10秒以内に届く必要があります
  （`408 bad_request`）。app ごとの endpoint は chunked の body も受け取り、この
  時間の上限はありません。server が最後まで読めなかった body は
  `400 bad_request` です。
- **接続。** server が接続を残す（keep-alive 1秒）のは `/api/v/<app>/live` と、
  速い段階の control の poll だけです。それ以外の返事は `Connection: close`。

app ごとの endpoint での確かめる順：app id（`400 bad_request`）、token
（`401 unauthorized`、app の registry が読めない時は `500 server_error`）、
Content-Type（`415`）、body の大きさ（`413`）、body の形（`400 bad_request`）、
protocol（`400 version_mismatch`）、その後で endpoint ごとの項目。最初の3つは
body を読む前に答えます。

## 枠（framing）

`records` と `live` の body は item を並べた物です：

```
[u32 header 長][header JSON][u32 body 長][body bytes]
[u32 header 長][header JSON][u32 body 長][body bytes]
...
```

- 2つの長さは、符号なし 32 bit **big-endian** の byte 数です。
- header は JSON の object 1つ、UTF-8、1〜65,536 byte。
- body は任意の byte 列、0 byte 以上（JPEG、JSON の文、中身を問わない byte）。
- 1つ目の item は **batch の header** で、body 長は 0 です。
- item で body をちょうど埋めます：詰め物も、最後の item の後ろの余りもありません。

browser への live の stream（`GET /api/live/<id>/stream`）の決まりに body 長を
足した物です。この形に読めない body（長さが終わりを越える、長さが途中で切れて
いる、header が JSON の object でない、空の body）は `400 bad_request` で、
`message` に場所を書きます（`malformed frames: item 2: body length 99 runs past
the end`）。その request の物は何も保存しません。

後で E2E の暗号化が入ると、body が暗号文になり、header が平文の部分として残り
ます。枠は変わりません。

## Error

venue の endpoint の error の返事は、どれもこの形です：

```json
{"ok": false, "error": "version_mismatch",
 "message": "AnchorBolt version mismatch: this venue (`anchorbolt start`, AnchorBolt 0.19.0) speaks protocol 0.16, this fleet server (`anchorbolt-server serve`, AnchorBolt 0.15.0) speaks protocol 0.15. Upgrade AnchorBolt on the fleet server.",
 "proto": "0.15", "protoMin": "0.15", "protoMax": "0.15", "version": "0.15.0"}
```

| 項目 | 型 | 中身 |
|---|---|---|
| `ok` | bool | いつも `false` |
| `error` | string | 下の code。program はこれで判断します |
| `message` | string | 人向け。どの release でも変わり得ます |
| `proto`、`protoMin`、`protoMax` | string | [protocol の番号](#protocol-の番号) を参照 |
| `version` | string | server の AnchorBolt の version |

項目が増える error もあります（`log_moved` に `pos`、records の
`storage_full` に `spool`、`seq`、`ahead`）。

| code | status | いつ |
|---|---|---|
| `version_mismatch` | 400 | request の `proto` が server の範囲の外、または `proto`、`protoMin`、`protoMax` のどれかが無いか正しくない。`message` に両方の範囲と、どちらを upgrade するかを書きます |
| `unauthorized` | 401 | token が無い、違う、別の app の物。pair：無効か期限切れの code |
| `bad_request` | 400 | 不正な app id、JSON の object でない body、壊れた枠、要る項目（`spool`、`sentAt`、`run`）が無い、最後まで読めなかった body |
| `bad_request` | 408 | pair、whoami：body が10秒以内に届かなかった |
| `bad_request` | 411 | pair、whoami：chunked の body（`Content-Length` 無し） |
| `unsupported_media_type` | 415 | Content-Type が違う |
| `too_large` | 413 | endpoint の上限を超える body（[どの request にも共通](#どの-request-にも共通)を参照）、1 request に 500 を超える record、4 MiB を超える live の frame か crop |
| `storage_full` | 507 | server が全部は受け取れなかった：書けなかった（disk が一杯、権限）、または records で、この app の順番の飛んだ番号をこれ以上受け取れない（[範囲](#separate-ranges)）。受け取らなかった物は確認しません。venue は持ったまま送り直します |
| `unknown_log_source` | 400 | `src` が `app` でも `sup` でもない log の batch |
| `log_moved` | 409 | server の位置の続きでない log の batch。`pos` が server の位置 |
| `rate_limited` | 429 | pair：10分に10回 code を間違えると、その間は code の引き換えを全部止めます |
| `not_found` | 404 | `/api/v/` の下の、無い path |
| `server_error` | 500 | app の registry が読めず token を確かめられない（server が前に読んだ registry にある token は使えます）。pair：code の registry が使用中か、読み書きできない。それ以外の server の失敗（token を作れなかった等） |

5xx は server の側の問題で、token や data が悪いという意味ではありません。venue は
手元の物を残して後でもう一度試します（[下](#返事ごとに-venue-がする事)）。pair は
venue が自分では試し直しません。起動し直すか、code をもう一度入れます。

venue は version の不一致を **`error == "version_mismatch"` だけ**で判断します。
status や message からは推測しません。

## 互換の決まり

このページのどの request と返事でも、両側がこの決まりに従います。相手がまだ知らない
項目、値、kind を足しても、相手を壊さないための決まりです。

- **知らない項目は無視します。** 受け手は知っている項目を名前で読み、それ以外は
  全部無視します：JSON の body、batch header と item の header、返事、command、
  `want`、`live` のどれでも。余分な項目があっても、request も返事も断りません。
- **知らない kind の record は保存するだけです。** server は知らない kind の
  record を中身を読まずに byte のまま、既定の上限と保存期間で保存します
  （[records](#post-apivapprecords) を参照）。通知はせず、dashboard は無視します。
  kind は venue から server への向きにだけあります。
- **知らない event の種類は保存し、数えません。** server は知らない `event` の
  event も、ほかの event と同じく保存して一覧に出します。wall の incident の
  badge には数えず（数えるのは `restart`、`down`、`alert` だけ）、通知先には、
  その通知先が全部の event を受ける設定か、その種類を名指ししている時だけ渡します。
- **知らない error の code で data を失いません。** venue は error の返事を
  HTTP の status で扱います（[下](#返事ごとに-venue-がする事)）。venue が自分で
  読む code は `version_mismatch` と、log の endpoint の `log_moved`（`pos` 付き）
  だけです。知らない code を受けても record、log の行、command の結果を捨てず、
  持ったまま送り直します。
- **知らない action には答えます。** venue は知らない `action` の command に
  `{"id", "ok": false, "error": "unknown action"}` を返します（`reply: false` の
  command にはいつもどおり結果を返しません）。
- **整数は JSON の整数です。** 型が int、i64、u64 の項目は、小数点も指数も無い
  JSON の整数で書きます（`3000`。`3000.0` や `3e3` ではない）。受け手は、整数の
  項目にそれ以外が入っていれば、その項目が無いものとして、表に書いた「無い時」の
  扱いをします（正しい `seq` か `at` の無い record は済みにせず飛ばし、正しい
  `sentAt` の無い batch header は `bad_request`）。
- **protocol の番号は文字列です。** JSON の数では書きません
  （[上](#protocol-の番号)）。
- **計測の値はどんな数でも読みます。** heartbeat の body の数（app の health と
  venue の計測）は、送り手が桁を決めて書きます。受け手はそこでどんな JSON の数も
  読みます。
- **単位は変わりません。** 項目ごとに単位は 1 つで、その項目の表と
  [id と時刻](#id-と時刻) に書いたまま変わりません。後から足す項目は、名前の最後に
  単位を付けます（`...Ms`、`...Sec`、`...Bytes`）。時刻は venue の Unix ms です。
- **文字は UTF-8 です。** JSON の body と枠の header は BOM の無い UTF-8 で、
  1 つの object に同じ key を 2 回書きません。app、その log、マシンから来た文字が
  UTF-8 として正しくない時は、その byte を U+FFFD に置き換えて送ります。解釈できない
  JSON の body や枠の header は `400 bad_request` です。
- **名前。** app id、status image の名前、record の kind は
  `[A-Za-z0-9._-]{1,64}` で、`.` と `..` は除きます。

---

## POST /api/v/pair

6桁の pairing の code を、app の id と新しい agent token に替えます。admin が
dashboard で code を作り（`POST /api/admin/pair-code`）、`start --pair <code>`
（または最初の問い合わせ）が引き換えます。認証は無し。

request（JSON）：

| 項目 | 型 | 必須 | 中身 |
|---|---|---|---|
| `proto`、`protoMin`、`protoMax` | string | yes | [protocol の番号](#protocol-の番号) を参照 |
| `version` | string | no | venue の AnchorBolt の version |
| `code` | string | yes | 6桁の code。1回限り、600秒有効 |

返事 `200`：

| 項目 | 型 | 中身 |
|---|---|---|
| `ok` | bool | true |
| `proto`、`protoMin`、`protoMax` | string | [protocol の番号](#protocol-の番号) を参照 |
| `app` | string | app id |
| `token` | string | agent token、`tc-` + 16進64桁。見せるのはこの1回だけ |

error：`version_mismatch`（code は使われない）、`unauthorized`（無効、期限切れ、
pairing 用でない code。制限の回数に数えます）、`rate_limited`、`bad_request`、
`too_large`、`unsupported_media_type`、`server_error`、上の 408 と 411。
引き換えると、期限切れでも code は消えます。pair し直すと app の token が替わり、古い token は使えなくなります。

venue は id と token を保存して続けます。error なら `pairing failed (HTTP
<status>): <理由>` を出して終わる（`start --pair`）か、もう一度聞きます（問い
合わせ）。

## POST /api/v/whoami

agent token から app id を引きます。venue は、token があって id がまだ分からない時、
保存した物と token が違う時、分かっている id で 401 か 403 を受けた時に尋ねます。
分かっている id は、records か log の request が受け入れられた時にも確認できた事になります。
拒否の後に尋ねるのは多くて1分に1回です。whoami が同じ id を返し、拒否が続く時も
この間隔を守ります。

id がまだ分からない間は、返事が無い時や 5xx、429、408 なら 5、10、20、40、以後60秒
待ってまた尋ね、それ以外は60秒ごとに尋ねます。その間もアプリは動き、record は spool、
log は log folder に残し、venue は server に他の request を送りません。
正しい答えを受け取ってから、id、token、server の組を保存します。

request：`Authorization: Bearer <agent token>`、JSON：

| 項目 | 型 | 必須 | 中身 |
|---|---|---|---|
| `proto`、`protoMin`、`protoMax` | string | yes | [protocol の番号](#protocol-の番号) を参照 |
| `version` | string | no | venue の version |

返事 `200`：`{"ok": true, "proto": "0.16", "protoMin": "0.16",
"protoMax": "0.16", "app": "<id>"}`。

error：`version_mismatch`（token より先に確かめる）、`unauthorized`（知らない
token か取り消された token）、`bad_request`、`too_large`、
`unsupported_media_type`、`server_error`（app の registry が読めない）、上の 408 と 411。

## POST /api/v/&lt;app&gt;/records

log と live の frame 以外に venue が報告する物は全部 **record** です：venue の
spool の通し番号、venue が作った時刻、kind、body。venue は record を送る前に
spool に書き、server が保存したか済みにしたら消します
（[記録の配送](ARCHITECTURE.ja.md#記録の配送--ハートビートイベント画像)）。1つの
request に、どの kind でも混ぜられます。
batch の header だけの request（`from: 1`、`gone` なし）で、record を送らずに spool の位置を尋ねます。

request：枠、`Content-Type: application/vnd.anchorbolt.frames`。

**item 0、batch の header**（body 長 0）：

| 項目 | 型 | 単位 | 必須 | 中身 |
|---|---|---|---|---|
| `proto`、`protoMin`、`protoMax` | string | — | yes | [protocol の番号](#protocol-の番号) を参照 |
| `version` | string | — | no | venue の version |
| `spool` | string | — | yes、1〜64文字 | spool の id：16進16桁の乱数。spool を作り直すと替わる |
| `from` | u64 | seq | no（0） | venue にまだ残っている一番古い seq。server はそれより前の seq を全部済みとします |
| `sentAt` | i64 | venue の Unix ms | yes、> 0 | この request を送った時刻 |
| `gone` | `[[a, b], …]` | seq | no | `from` より先で、venue が持っておらず、これからも送らない範囲（両端を含む）。64個まで、下 |

**`gone`：並びの穴。** `from` は venue の record がどこから始まるかを、`gone` は
その先の穴（例えば crash で飛んだ番号）を言います。server はどちらも同じように
済みにします：まだ持っていない seq を済みに数えるので、返事の `seq` がそこを越えて
進めます。保存した物は、その範囲の中でも残り、読めます。何も消さず、`seq` が戻る
事もありません。どちらかがもう一方の代わりになる事もありません：`from` はそれより
前の全部、`gone` は挙げた範囲だけです。こうして済みになった seq の record が後から
来ても、送り直しと同じく飛ばします。venue は送らない物だけを挙げてください。同じ
範囲を送り直しても何も変わりません。

この項目がある時は、次の全部を満たす必要があります。外れると request の全体が
`400 bad_request` で、何も保存せず、済みにもしません（他の項目と違い、型が違っても
「無い」とは読みません）：

- JSON の整数2つの組の配列、64個まで。`1` ≤ `a` ≤ `b`、小さい順で重ならない
  （`[]` はよい）
- どの `a` も `from` より大きい
- どの範囲も、同じ request の record の seq を含まない
- どの `b` も、venue が見せた seq より小さい：この `spool` で server が持つ
  （または済みにした）一番大きい seq か、この request の一番大きい record

`from` より前で、server が受信済みに数えておらず、`gone` で宣言もされていない seq は、venue
がもう送らない record です。server が書く `note` の event として1回だけ app の一覧に出します
（`origin: "server"`、通知と badge は無し）：`up to 1049 records (seq 51..1099) are
not counted as received here, and the venue does not send them any more`。
同じ app の別の spool に置き換わって venue の spool を忘れる前に、server が受け取った
record も含むことがあります。「up to」と書くのは、宣言されて
いない飛んだ番号が混ざる事があるからです。宣言された seq は note になりません。spool の
最初の request でも出しません。app ごとに10分に1回までで、その間の分は次の
1件に足すか、serve が止まる時に書きます。どちらも server の log に行が出ます（`gone` は
app ごとに1分に1行まで、同じように足して）。待っている間に serve が kill されると、その
note や行は書かれません。`/api/apps` が serve の起動からの数を app ごとに出します：`settled: {from,
gone, omitted, ranges}`。`omitted` は[届けなかった画像](#omitted-images)の数です。`from` には spool の最初の request の分を入れません。`ranges` は今の
[離れた範囲](#separate-ranges)の数です。数がどれも 0 で範囲が1つの間は項目が
ありません。

**item 1〜n、record 1件ずつ。** header：

| 項目 | 型 | 単位 | 必須 | 中身 |
|---|---|---|---|---|
| `seq` | u64 | — | yes、≥ 1 | spool の中の record の番号、1から |
| `at` | i64 | venue の Unix ms | yes、> 0 | venue が作った時刻 |
| `kind` | string | — | yes | 下を参照。server の知らない kind は `[A-Za-z0-9._-]{1,64}` |
| `name` | string | — | `image` | status image の名前（app id と同じ決まり） |
| `event` | string | — | `event` | event の種類：`restart`、`up`、`down`、`update`、`stop`、`alert`、`note`（無いか string でなければ `alert`）。string は `[A-Za-z0-9._-]{1,32}`（`.` と `..` は除く）に合わなければ `invalid event type` として断る |
| `origin` | string | — | no | event の出所（任意）：`send-message` は `cli`、他の venue の event では省略 |
| `responding` | bool | — | `heartbeat` | app が health の確認に答えている（無ければ true） |
| `screenshots` | bool | — | `heartbeat` | 画像をこの venue から出してよい。`--no-screenshots` なら false（無ければ true） |
| `refuses` | string[] | — | no（`heartbeat`） | この venue が起動の option によって断る command のグループ：`restart`、`update`（update と rollback）、`call`、`reboot`。無ければ断る物は無い。知らない名前は無視 |
| `omitted` | string | — | no（body が空の `thumb`、`image`） | 画像がここに無い理由：`too_large` = server までの通り道が断った（[下](#omitted-images)）。他の値は無視 |
| `size` | u64 | byte | `omitted` と一緒に | JPEG の大きさ。server の log 用 |

任意の header 項目 `origin` を足しても、event の body は変わりません。

`seq` が 0、または `at` が 0 以下の record は、済みにせずに飛ばします。

kind ごとの body：

| kind | body | server |
|---|---|---|
| `heartbeat` | JSON の object `{app, venue}`：`app` は app の `tc_get_health` の返事をそのまま（未知のキーも含め、`threadCpuSeconds` だけ除く）。`venue` は venue の項目：`cpuPercent` と `cpuThreadMaxPercent`（続く2回の返事から計算した CPU %。`cpuSeconds` を返す app だけ）、`machine {memTotalBytes, memAvailBytes}`（byte）、`caps {control, update, reboot, call, restart, screenshots, mcp}`（`call` と `restart` の false = この venue が断る。無ければ true）、`git`、`custom`（`tc_get_status` の返事、空でない時）。`venue.custom` は app 自身の status の返事をそのまま運び、`venue` のそれ以外の key はすべて supervisor が書く。app がまだ答えていない時や答えない間、それと返事が JSON の object でない時（答えたとみなし、問題は venue の log にだけ出す）は `app` が無く、`venue` に `pid`（アップデートがアプリを止めている間は無い）、一度答えた後の miss では `responding: false` と `silentSec` も入る。`machine`、`caps`、`git` はいつもどおり `venue` に入る。venue は `venue.responding`（無ければ true）と `venue.caps.screenshots` から、`refuses` は自分の起動の option から、header の項目を作る | `heartbeat-<日>.jsonl` に1行足し、一番新しい物を app の health にします。`responding`、`screenshots`、`refuses` は **header** から読み、body からは読みません |
| `event` | JSON `{"text": "<文>"}` | `alert-<日>.jsonl` に1行足します。`note` は一覧に載せますが、通知も badge の加算もしません（他の種類は遅れて来た event の扱いあり）。上限を超えた `alert` / `note` は行も通知も作らずに済みにします（上限を参照）。`text` が空、または event の種類が不正なら断ります |
| `thumb` | JPEG、1 byte〜4 MiB | `thumbs/<stamp>.jpg` に書きます。一番新しい物と byte まで同じで、それより新しい frame は、新しい file を作らずに確認します |
| `image` | JPEG、1 byte〜4 MiB | `images/<name>/<stamp>.jpg` に書きます。名前は app ごとに32まで（同じ request の新しい名前も数える。serve は名前ごとに一番新しい JPEG を memory に持つので、app ごとに最大 32 × 4 MiB） |
| `remote-desktop` | JSON の配列：報告 `[{tool, id?, alias?, version?, config?, server?, apiServer?}]`（8件まで） | もう一度検査し（`rdesk::sanitize`）、memory と app の registry にだけ持ち、履歴には書きません。`--remote-desktop-links off` なら捨てます。ID が変われば ID を書かない `remote-desktop` event を残します |
| それ以外の kind | 任意の byte、4 MiB まで | 中身を見ずに `other/<kind>/<stamp>-<seq>.bin` に置き（app ごとに16種類まで。`other/` にすでにある kind と、同じ request の新しい kind も数える。kind ごとに新しい1000個まで、`--keep-image-days`（省略時は `--keep-days`）を過ぎたら消し、空になった kind の dir も消す）、数え、通知はせず、`/api/apps` の `unknown: {<kind>: {atMs, count}}` で dashboard に渡します（`count` はその kind の分かっている file の数、disk で見つけただけの kind の `atMs` は 0。dashboard は無視します） |

server がずっと受け取れない record（空か大きすぎる画像、33個目の画像の名前、
text の無い event や種類が不正な event、object でない heartbeat の body、決まりに合わない kind の
名前）は server の log に書いて**断り**（refused）、済みにして `refused` に
並べます。後ろの record を止めません。venue から JPEG が消えた thumb や image は
空の body で送り、こうして断られます。

<a id="omitted-images"></a>**通り道に大きすぎる画像。** server なら受け取る大きさの
画像を、venue と server の間にある物（多くは reverse proxy の body の上限）が断る事が
あります。venue はその画像と、同じ大きさ以上の画像を全部、送らずに保留し、一番小さい
1枚をときどき試します（60秒後、10分まで倍々）。1枚通れば、残りも続けて送ります。
諦めるのは、1時間以上保留していて、その間に、他の record は通っているのに、その画像
以下の大きさの画像が5回以上断られ、最後にその画像自身を試しても断られた時です。1,024枚より多く待っている間は、
一番古い物からすぐ最後の試しをします。その
record は、空の body に `omitted: "too_large"` と `size` を付けて送ります。「venue には
在るが、届けない」という意味です。server は空の画像と同じように済みにし（`refused` に
並べ、行も file も作らず、timeline にも出しません）、`/api/apps` の `settled.omitted` で
数え、log には app ごとに1分に1回まで書きます。これは取り消せません：後で通り道が
大きい body を通すようになっても、もう送りません。JPEG は venue に残ります
（[アーキテクチャ](ARCHITECTURE.ja.md#images-too-large-for-the-path)）。event と
heartbeat を諦める事はありません。この項目を知らない server は、空の画像として
済みにします。

返事（`200`。書けない物か受け取れない物があった時は `507`）：

| 項目 | 型 | 中身 |
|---|---|---|
| `ok` | bool | 書けなかった物か、受け取らなかった record（[範囲](#separate-ranges)）があれば false |
| `proto`、`protoMin`、`protoMax` | string | [protocol の番号](#protocol-の番号) を参照 |
| `spool` | string | server が追っている spool（venue は別の spool の返事を無視します） |
| `seq` | u64 | この seq までは全部、保存したか済み |
| `ahead` | `[[a, b], …]` | `seq` より先の、保存したか済みの範囲（両端を含む） |
| `refused` | `[seq, …]` | ある時だけ：この request で断って済みにした物 |
| `error`、`message`、`version` | | 507 の時だけ：`storage_full` |

server は（`spool`、`seq`）で重複を除きます：送り直しても害はなく、持っている
seq は飛ばします。新しい `spool` は新しい通し番号を始めます。record は、server が上の表の
その kind の扱いを終えた時（ほとんどの kind では disk に書いた時）に**保存した**
ことになり、server が断った時（`refused` に載せます）、`--messages-per-min` を超えた
`alert` / `note` の event の時（`refused` には載せません。上限を参照）、seq が batch header の
`from` より前か、`gone` の中の時に、保存せずに**済み**になります。`seq` と `ahead` はこの両方を
含み、それ以外は確認しません。

<a id="separate-ranges"></a>**離れた範囲。** server が app ごとに持つ、受け取った番号の
離れた範囲は 4,096 個までです（`seq` の分と `ahead` の分を合わせて。並びの先頭はいつも入り、位置の file に既にある分は
残します）。上限でも、穴を
埋める record と範囲を伸ばす record はいつも通り保存します。新しい範囲を始める record は
保存せず、いつもの `spool`、`seq`、`ahead` を付けた `507 storage_full` を返し、`message`
で一番小さい足りない seq を言います。venue は record を持ったまま、穴を埋める物を
送ります。範囲がつながれば、残りもまた入ります。穴が埋まらない間（server までの道が
ずっと通さない record がある時など）は、新しい範囲を始める新しい record を受け取らず、
一番新しい保存済みの record が十分古くなると、その app は offline になります。上限を
超える `gone` は `400 bad_request` です。今の数は `/api/apps` の `settled.ranges` に出ます。
app が上限の半分を超えると、server の log が一番小さい足りない seq と一緒に、1時間に1回
まで書きます。

**時刻。** server は record を `到着 − max(0, sentAt − at)` で保存します。
venue の時計で測った経過時間を、server の時計に当てる形です。`sentAt − 到着`
が30秒以上ずれていれば、dashboard に venue の時計のずれとして出します。

## POST /api/v/&lt;app&gt;/log

app の log と supervisor の event log を、venue の日ごとの file から送ります。
位置は source ごとの、venue の file の名前と byte の位置です。（log は後で
record になります。それまではこの endpoint のままです。）

request（JSON）：

| 項目 | 型 | 単位 | 必須 | 中身 |
|---|---|---|---|---|
| `proto`、`protoMin`、`protoMax` | string | — | yes | [protocol の番号](#protocol-の番号) を参照 |
| `version` | string | — | no | venue の version |
| `src` | string | — | no（`app`） | `app`（app の `TRUSSC_LOG_FILE`）か `sup`（supervisor の log） |
| `file` | string | — | yes | venue の日ごとの file の名前、例 `app-2026-12-22.log`。`--no-disk` では `app-mem-<id>.log` |
| `end` | i64 | byte の位置 | yes | batch は `file` のここで終わる |
| `lines` | string[] | — | yes | 書かれた通りの、完全な行（改行無し）。時刻は文の中にあればそれ。`lines` も `file` も空、`end` が 0 の時、server は何も保存せず、位置も変えない（小さい request が通るかを venue が尋ねる形） |
| `prev` | `{file, end}` か `null` | byte の位置 | yes | この batch が続くと venue が思っている server の位置（null = 無し） |
| `reset` | bool | — | no | `prev` に関わらず受け取る（`--no-disk` の新しい store、行を捨てた後、server の位置が手元に無い時の送り直し） |

server が batch を足すのは、`src` の位置をまだ持っていない時、`prev` が自分の
位置と同じ時、`reset` が true の時です。自分の位置でちょうど終わる batch（同じ
`file` と `end`）は、返事が失われた batch の送り直しなので、足さずに確認します。
行は server の現地時刻（`HH:MM:SS`）を付けて `log-<server の日>.jsonl` に保存
します。

**1日の上限がある時、`200` は全部の行を保存したという意味ではありません。**
server は、保存する log の量を app ごと・1日ごとに制限できます
（`serve --max-log-mb-per-day`、[上限](#上限) を参照）。上限を超える batch も
いつも通り受け取ります：返事は同じ `200`、`pos` は batch 全体の終わりで、venue は
そこから続け、行を送り直しません。保存するのは入る最後の行までで、その source の
行は、その日はもう保存しません（operator が server でその日の log を clear すると、
その後の行からまた保存します。位置は変わりません）。返事にその印はありません。server の側で分かります：
その日の log に残る marker の行（止まった所と、その日の最後の行にある、保存しなかった
行の合計）、`/api/log/<app>?date=` と `/api/apps` の `notStored`、1日1回の `alert`
event です。venue の log の file には何もしません。

返事 `200`：

| 項目 | 型 | 中身 |
|---|---|---|
| `ok` | bool | true |
| `proto`、`protoMin`、`protoMax` | string | [protocol の番号](#protocol-の番号) を参照 |
| `pos` | `{file, end}` か `null` | `src` の、今の server の位置：保存した分も、1日の上限を超えた分も含めて、受け取った所 |

error：`log_moved`（409、`pos` 付き：venue は cursor をそこへ動かします）、
`storage_full`（507：何も足さず、位置もそのまま）、`unknown_log_source`、
共通の物。

## POST /api/v/&lt;app&gt;/control

command の channel の poll です。venue は3秒ごと、command を受けてから30秒間と
live の間と返事の `pollMs` が求める間は0.5秒ごとに送ります。command は live の
frame への返事でも届きます。

request（JSON）：

| 項目 | 型 | 単位 | 必須 | 中身 |
|---|---|---|---|---|
| `proto`、`protoMin`、`protoMax` | string | — | yes | [protocol の番号](#protocol-の番号) を参照 |
| `version` | string | — | no | venue の version。server は dashboard 向けに持ちます（`/api/apps` の `agent`） |
| `run` | string | — | yes、1〜64文字 | この `start` の process：16進16桁の乱数、起動ごとに新しい |
| `uptime` | i64 | 秒 | no（−1） | venue のマシンの起動からの時間（単調）、−1 = 不明。reboot したかの判断に使います |
| `ack` | string[] | — | no | 受け取った command の id（server は256まで読む） |
| `results` | object[] | — | no | 終わった command（server は64まで読む）、下 |
| `closing` | bool | — | no | 終わる前の最後の poll：新しい物は渡さず、返事も待たせない |
| `waitSec` | int | 秒 | no（0） | 渡す物が無ければ、この秒数まで返事を待たせてよい。0 以下 = すぐ返す |

結果：`{"id": "<command の id>", "ok": true, "result": {...}}` か `{"id", "ok":
false, "error": "<文>"}`。`result` は restart、update、rollback、reboot では
`{message}`、`list_tools` では MCP の `tools/list` の結果、`call` では tool の
返事そのまま（画像の tool なら base64 の JPEG を含む）。app の tool が
error を返した時、`call` の結果には `isError: true` が付きます。`ok: true`
なら tool の内容が `result` に、`ok: false` なら tool の文が `error` に入ります。
live の入力（`reply: false`）には結果がありません。tool の呼び出しとその結果は平文で
server を通り、server の disk には書きません。JSON で 8 MiB を超える結果は、
代わりに `{"id", "ok": false, "error": "result too large (<n> bytes)"}` として
送ります。413 の後は結果を1回の poll に1つずつ送り、1つだけで断られた結果も
同じように置き換えます。

返事 `200`：

| 項目 | 型 | 単位 | 中身 |
|---|---|---|---|
| `proto`、`protoMin`、`protoMax` | string | — | [protocol の番号](#protocol-の番号) を参照 |
| `cmds` | object[] | — | この run への command、32まで |
| `live` | object か `null` | — | `null` = stream しない。object = stream する、下 |
| `pollMs` | int | ms | operator がその app の詳細ビューを開いている間 500、それ以外 3000。venue は 500〜3000 に収めます |
| `want` | object | — | server が venue に頼む他の事。`{}` = 何も無し |
| `waitSec` | int | 秒 | request が待ちを頼んだ時だけ：この request に与えた待ち、25 まで。0 = 待たせなかった |
| `superseded` | string | — | 待たせていた poll を、同じ app の後の request が返させた時だけ：`run` = 同じ run の request、`other` = 別の run の request（2つの `start` が1つの app id を使っている） |

`want`：

| 項目 | 型 | 中身 |
|---|---|---|
| `remoteDesktop` | bool | `remote-desktop` の record を送る（`serve --remote-desktop-links on` の間、true で入る）。無ければ調べない |

`live`（venue が読む項目）：

| 項目 | 型 | 単位 | 中身 |
|---|---|---|---|
| `maxWidth` | int | px | frame の幅の上限：`--live-max-width`（既定 1920）、または見ている browser が求めた一番小さい幅。venue は 320〜3840 に収めます |
| `mode` | string | — | `speed`、`balanced`、`detail`（それ以外は balanced） |
| `maxWidthSet` | bool | — | `--live-max-width` が指定された（detail はその上限だけ守る） |
| `serverMaxWidth` | int | px | browser の幅を含まない `--live-max-width` |
| `focus` | `{x, y, w?}` | x, y：画像の 0〜1、w：device px | browser の mouse が frame の上にある：その周りを 256 px の crop で送る。`w` はその browser が表示している幅 |

venue が送る frame は毎秒30枚まで（`control::kLiveMaxFps`）で、mode の段が
それより下げる事があります。`live` の object を持った最後の返事から10秒で、
venue は自分で止めます。

**command。** どの command も `id`（`"<serve の epoch、16進8桁>-<n>"`、serve を
再起動しても重ならない）と `action` を持ちます。server は command をこの項目
だけから作り、呼び出し側の request をそのまま渡す事はありません：

| action | 他の項目 | venue がする事 |
|---|---|---|
| `restart` | — | app を再起動。60秒に1回まで（`--deny-restart` なら断る） |
| `reboot` | `by`（string：頼んだ人。venue は120文字で切る） | app を止めてマシンを reboot、またはできない理由で断る。監視の loop が答える |
| `update` | — | update の pipeline を動かす（`--deny-update` や実行中は断る） |
| `rollback` | — | `<binary>.prev` に戻す（`--deny-update` なら断る） |
| `list_tools` | — | app に MCP の `tools/list` |
| `call` | `tool`（string）、`args`（object）、`reply`（bool、無くてもよい） | app の MCP tool を呼ぶ（`--deny-call` なら live の入力も断る）。`reply: false` = live の入力：結果無し、venue で3秒より古ければ捨てる、server で5秒で期限切れ、64件まで、`tc_mouse_move` はまとめる |

渡し方：run に渡した command は、ack か答えが来るまでその run への返事に毎回
入れ直します。別の run には渡しません。新しい run が来たら、server が呼び出し
側に答えます（`the venue's anchorbolt restarted before answering`、reboot なら
`uptime` による判定）。venue は id で重複を捨てます（最後の1024件を覚えて
いる）。[届く状態](#待たせた-poll)でない venue への command はすぐに失敗します。
呼び出し側は結果を20秒（reboot は45秒）待ちます。

keep-alive：poll が速い段階（返事に `live` の object か command がある、`pollMs`
が 3000 未満、request に ack か結果がある、30秒以内に command を渡した、2秒
以内にこの app から live の frame が来た）の間は接続を残し、それ以外と、待たせた
poll の後はいつも `Connection: close` で返します。

### 待たせた poll

`waitSec` が 0 より大きい control request は long poll です。ack と結果は、どの
request とも同じく届いた時に片付けます。その時点で venue に渡す command か `live`
の object があれば、すぐ返します（`waitSec: 0`）。無ければ、与えた秒数まで返事を
待たせます：request が頼んだ秒数、上限は25秒。`--offline-after` が55秒より短い時は
（`--offline-after` − 5）/ 2 まで下げ、その間に request が2本は着くようにします。
次のどれかが起きるとすぐ返します：

- この app への command か live の入力が入った
- browser が app の live か詳細ビューを見始めた
- 同じ app の後の control request（run は問わない）か、別の run の live の frame が
  着いた：待たせていた方は
  `superseded` 付き、command 無しで返り、後の control request が代わりに待ちます。待たせる poll は
  app ごとに1本です
- server が止まる、または app の token が dashboard で取り消し・差し替えになった
- 与えた秒数が尽きた

返事の中身は、その時に着いた request が受け取る物と同じです。返す前に agent token
をもう一度確かめます：通らなくなった token には `401 unauthorized` を返し、command は
渡しません（app の registry が読めない時は、どの request とも同じ決まりで
`500 server_error`）。

待ちを頼んだ request への `waitSec: 0` は、待たせなかったという意味です：渡す物が
あった、`closing` だった、request（header と body）が 64 KiB を超えていた、または server が持てる本数
（`serve --max-held-polls <n>`、既定 256、0 = 持たない）に達していた。返事を済ませた
poll も接続が閉じるまで数えるので、venue はすぐに閉じます。前の2本がまだ数えられて
いる app も待たせません。venue は上の間隔で続けます。

**次の request を送るのは venue です。** 返事の外から届く物はありません。待たせた
poll の返事を受けたら、venue は次の control request を送ります。`superseded: "other"`
の時以外はすぐに送ります。request の timeout は、頼んだ秒数より長くしてください。間に
proxy がある時は、その返事待ちの timeout も同じです。

**届く状態。** server が venue を届く相手と見て command を積むのは、app の poll を
待たせている間と、最後の control request・live の frame・待たせた poll の終わりから
10秒の間です。どちらなのかは `/api/apps` の `control` に出ます：`held`、`polling`、
`gone`（`live` は前の2つで true）。接続が閉じられた poll は1秒ほどで、command を渡さずに終わります。
venue が居なくなっても proxy が接続を開けたままにする時は、待ちが尽きるまで `held` の
ままです。app が offline かどうかはこれでは決めません：一番新しい record の時刻
（`--offline-after`）で決め、待たせている poll では決めません。

## POST /api/v/&lt;app&gt;/live

browser が見ている間（返事に `live` がある間）の live の frame 1枚です。同時に
4つまで（detail mode では2つ）送り、server は run ごとに一番新しい frame だけを
持ちます。

request：枠、`Content-Type: application/vnd.anchorbolt.frames`。

**item 0、batch の header**（body 長 0）：

| 項目 | 型 | 単位 | 必須 | 中身 |
|---|---|---|---|---|
| `proto`、`protoMin`、`protoMax` | string | — | yes | [protocol の番号](#protocol-の番号) を参照 |
| `version` | string | — | no | venue の version |
| `run` | string | — | yes、1〜64 | control と同じ |
| `uptime` | i64 | 秒 | no | control と同じ |
| `ack` | string[] | — | no | control と同じ（256まで） |

**item 1、frame**（body：frame の JPEG、4 MiB まで）：

| 項目 | 型 | 単位 | 必須 | 中身 |
|---|---|---|---|---|
| `frame` | u64 | — | yes | run の中の frame の番号、1から。run で持っている一番新しい物より古い番号は保存しない |
| `at` | i64 | venue の Unix ms | yes | venue が app から frame を受け取った時刻。server は自分の受信時刻も持ちます |
| `step` | int | — | yes | venue の段（0 = 一番鮮明。意味は `live.mode` による）、0〜99 に収める |
| `window` | `{width, height, dpiScale}` | point、point、point あたりの px（0 = 不明） | no | この frame の app の window、click の位置合わせ用。不明なら無し |

**item 2、crop**（`live.focus` が求める間だけ。body：crop の JPEG、4 MiB まで）：

| 項目 | 型 | 単位 | 中身 |
|---|---|---|---|
| `crop` | `{x, y, w, h, sourceWidth, sourceHeight}` | 画像の px | window の画像の中の crop の矩形と window の大きさ、0〜100000 の整数（w、h、sourceWidth、sourceHeight は > 0）。外れた crop は捨て、frame は残します |

crop より後の item は無視します。item 1 の無い request は ack だけです（返事は来ます）。frame の幅と quality は
venue が段で決める物で、値としては送りません。

返事 `200`：control と同じ（`{proto, protoMin, protoMax, cmds, live, pollMs, want}`）なので、入力は
次の frame と一緒に届きます。live の request には `results` が無く、dashboard
向けの version も更新しません。error：共通の物と、4 MiB を超える frame か
crop の `too_large`。

---

## 返事ごとに venue がする事

「ゆっくり」= 60秒後にその request（同じ batch）をもう一度試す、の意味です。
data はその場に残ります。venue は error で data を捨てません：保存せずに済みに
するのは server が `refused` で名指しした record と `--messages-per-min` を
超えた message、log の行は下の 413 の場合だけです。server の1日の上限を超えた
log の行は、`200` が返り、server には保存されません。venue にとっては届いた行です。

返事の「正しい `proto`」とは、`proto`、`protoMin`、`protoMax` が正しい番号で、
`protoMin` ≤ `proto` ≤ `protoMax` で、`proto` が venue 自身の範囲に入る事です。

**records**（`ServerPush::reply`、`PushSender::sendBatch`）：

| 返事 | 分類 | venue |
|---|---|---|
| 200、正しい `proto` と `spool` あり | stored | `seq` と `ahead` を正として spool を片付け、`refused` を log に書く。`seq` が自分の最後の seq より先なら新しい spool の id を始める |
| 507、`spool` あり | partial | 通った分は同じ。残りは次の周期 |
| `version_mismatch`、または 404 | mismatch | 1回だけ言う（log と event log）。ゆっくり。record は spool に残る |
| 401、403 | refused | 「check the agent token」を1回。ゆっくり。whoami にも尋ねます（多くて1分に1回） |
| 413 | too large | 断られた request の半分より大きい record が1件あれば、それを次に1件だけで送り、他はそれ抜きで送り続ける。無ければ 1 request の record の数を半分にして次の周期に（成功するたびに倍に戻す。新しい分と backlog で別々に数え、新しい分は heartbeat と event を画像より先に詰める）。1件だけで断られた record は、この process から server が何か受け取っていて、そのどれよりも大きい時に**保留**する：spool に残し、他の record は送り続け、reboot もそれを待たない。そうでなければ（まだ何も受け取っていない、または同じ大きさ以上が通っている）保留せず、全部を60秒待たせ、server が受け取った大きさを忘れる（proxy の上限が下がるなど、道が狭くなったかもしれないので）。次に通った request で測り直し、その record がまだ大きすぎれば次の試しで保留する。保留した `thumb` と `image` は[通り道に大きすぎる画像](#omitted-images)へ。それ以外の保留した record は1件ずつ別に待たせ（60秒、1時間まで倍々。64件まで）、spool の上限（`--spool-keep`、`--spool-max-mb`）が落とすまで試す |
| 400（他の code）、415、この形でない 200 | rejected | 違う返事ごとに1回 log に書く。ゆっくり。batch は残す |
| 5xx（`spool` 無し）、429、返事無し | retry | 次の poll の周期 |

**log**（`ServerPush::logs`、`LogShipper::shipOne`）：

| 返事 | 分類 | venue |
|---|---|---|
| 200、`ok` と正しい `proto` | accepted | cursor を進める |
| `log_moved`（409）、`pos` あり | moved | cursor を `pos` へ動かす（前にも後ろにも）。その場所が手元に無ければ、それより古くない一番古い file から reset として送り直す |
| `version_mismatch`、または 404 | mismatch | 1回だけ言う。ゆっくり。batch は残す |
| 401、403 | refused | 1回だけ言う。ゆっくり。whoami にも尋ねます（多くて1分に1回） |
| 413 | too large | batch の行数を半分にして作り直す。1行だけで断られた時は、`lines` も `file` も空の batch で尋ね、server 自身がそれに答えたら（200、409、または server の JSON の別の error）その行をもう1回送る。また断られ、しかもその request が、この process から server が受け取ったどの request よりも大きい時だけ捨て（大きさを log に書き、次の batch は reset）、そうでなければ（小さい request も断られる、または同じ大きさ以上が通っている）残してゆっくり |
| 400（`unknown_log_source` を含む）、415、この形でない 200 | rejected | 違う返事ごとに1回 log に書く。ゆっくり。batch は残す |
| 5xx（`storage_full` を含む）、429、返事無し | retry | 次の poll の周期、同じ batch |

**control**（`CommandChannel::controlLoop`）：

| 返事 | venue |
|---|---|
| 200、正しい `proto` | 送った ack を消し、`cmds`、`live`、`want`、`pollMs` を取る |
| `version_mismatch`、または 404 | 1回だけ言う。次の poll は60秒後。結果は残してまた送る |
| 401、403 | 1回だけ言う。60秒。whoami にも尋ねます（多くて1分に1回） |
| 413 | ここから結果を1回の poll に1つずつ送る（出し切るまで）。1つだけで断られた結果は、その poll が、この process から server が受け取ったどの poll よりも大きい時（何か1つは受け取っている事）だけ `result too large` の error にし、そうでなければ残して、受け取った大きさを忘れ、次の poll は結果無しで送って測り直す（その結果がまた1つだけで断られたら error にする）。60秒 |
| 400、415、この形でない 200 | 違う返事ごとに1回 log に書く。60秒 |
| それ以外、返事無し | 「unreachable」を1回。普段の間隔 |

**live**（`CommandChannel::uploadLoop`）：200 で正しい `proto` → 送った ack を消し、
control と同じく返事を取る。`version_mismatch` か 404 → 1回だけ言う（他と同じ
1つの知らせ）。401/403 → 1回だけ言い、whoami にも尋ねます（全 channel を合わせて
多くて1分に1回）。失敗はどれも段の上げ下げにとって失敗した
post です（frame は送り直さず、次の frame が続く）。

**1つの知らせ。** どの channel が先に不一致か 404 に当たっても、venue は log と
event log に1回だけこう書きます：

```
[server] the fleet server does not take this venue (records, HTTP 404): this server has no /api/v venue endpoints: it runs an older AnchorBolt, or --server is not a fleet server (this venue runs AnchorBolt 0.19.0, protocol 0.16). Records and logs stay queued here and are retried every 60 s; the app is supervised as usual
```

（不一致なら status の後ろは server の `message`。返事が整数の `0` を言う、範囲を
持つ前の server なら venue 自身の文で、upgrade するのは fleet server の側だと
書きます）。また通った最初の request で
`[server] the fleet server takes this venue's protocol now` と書きます。

## 上限

| 何 | 値 |
|---|---|
| request の body：pair、whoami | 16 KiB（`413 too_large`）、`Content-Length` 付き（`411`）、10秒以内（`408`） |
| request の body：log | 2 MiB（`413 too_large`） |
| request の body：live | 10 MiB（`413 too_large`） |
| request の body：records、control | 16 MiB（`413 too_large`） |
| JSON の入れ子 | 64段。control body と JSON record body は528段。それより深い入力は不正な JSON（`400 bad_request`） |
| 枠の header | 64 KiB |
| 1 request の record | 500（`413 too_large`） |
| app ごとの、受け取った番号の離れた範囲 | 4,096（新しい範囲を始める record は [`507 storage_full`](#separate-ranges)） |
| 1 request の `gone` の範囲 | 64（`400 bad_request`）。note にはせず、`/api/apps` で数える |
| 1 request の JSON の record（venue） | spool の行で 512 KiB |
| 1つの records の request（venue） | 全部で 8 MiB。1件目は必ず入る |
| event の種類 | `[A-Za-z0-9._-]{1,32}`（`.` と `..` は除く）。合わなければ `invalid event type` として断る |
| app ごとの venue の `alert` / `note` | `serve --messages-per-min <n>`（0〜10000、デフォルト1000、0 = 上限なし）。最初の message から60秒の窓を共有。超えた分は行を作らずに済みにし、`refused` にも載せない |
| thumb、image、それ以外の kind の body | 4 MiB（断る） |
| app ごとの status image の名前 | 32（それを超える新しい名前は断る） |
| app ごとの知らない kind | 16（断る）。kind ごとに file は1000個まで残す |
| command の結果1つ（venue） | JSON で 8 MiB（超えたら error として送る） |
| live の frame、crop | それぞれ 4 MiB（`413 too_large`） |
| 1 request の control の ack、結果 | 256、64（それ以上は無視） |
| 1つの返事の command | 32 |
| 待たせる control の poll | app ごとに1本、全体で `serve --max-held-polls <n>`（0〜2048、既定 256、0 = 持たない）。1本は25秒まで。request（header と body）は 64 KiB まで（超えたらすぐ返す、`waitSec: 0`） |
| pairing の code | 6桁、600秒、1回限り。10分に10回の失敗で引き換えを止める |
| log の batch（venue） | 500行、file の文で 256 KiB |
| 保存する log、app ごと・server の1日ごと | `serve --max-log-mb-per-day <n>`（0〜100000、1 MB は 1,048,576 byte、デフォルト0 = 上限なし）。`sup` の行はあと 1 MB 入る。残りは `200` を返して保存しない |
| live | 毎秒30枚まで。`maxWidth` は 320〜3840 |
| venue の request の timeout | records と log 10秒（終了時の吐き出し 3秒）。control 10秒、結果付きは30秒（終了時 2秒）。live 5秒（detail 30秒）。pair と whoami 5秒 |
| venue の whoami の間隔 | id がまだ分からない間：返事無し、5xx、429、408 は 5、10、20、40、以後60秒。それ以外は60秒。分かっている id で拒否された後：全 channel を合わせて多くて1分に1回 |

`--messages-per-min` は、出所に関係なく venue の `alert` / `note` をすべて数えます：
app の alert（`tc_get_alerts`）、`send-message`、supervisor 自身のまれな alert
（例：`reboot failed: ...`）も含みます。行を書けなかった message（disk が一杯で
`507` になる場合など）は上限の件数に含めず、再送で二重に数えません。

上限を超えた message は件数だけ数え、保存・一覧表示・通知はしません。窓が
閉じると（期限後の次の records request、server の10秒ごとの watcher、または serve の
正常終了時）、数えた分があれば `origin: "server"` のまとめの event を1件残します。
alert が1件でも含まれれば `alert`、そうでなければ `note` です。event の型が
`restart`、`up`、`down`、`update`、`stop` のものと、server が作る event は
制限しません。件数は memory にだけ持ちます。

`--max-log-mb-per-day` は、2つの source の保存した行を合わせて、その日の file の
大きさで数えます。日は、行の中の時刻に関わらず、batch が届いた時の server の現地の
日付です：venue が offline だった後に届いたたまった行は、届いた日に数えます。
枠は server の現地の0時から、1日ごとに新しくなります。

## id と時刻

| 物 | 形 | 時計・範囲 |
|---|---|---|
| app id、画像の名前、record の kind | `[A-Za-z0-9._-]{1,64}` | admin や app が決める |
| agent token | `tc-` + 16進64桁 | app ごと。pair し直すと替わる |
| `spool` | 16進16桁 | venue の spool ごと（作り直すと新しい。`--no-disk` では process ごと） |
| `seq` | u64、1から | spool ごと。重複を除く key は（`spool`、`seq`） |
| `run` | 16進16桁 | `start` の process ごと |
| command の `id` | `<16進8桁>-<n>` | serve の process の epoch ごと |
| `frame` | u64、1から | run ごと |
| log の位置 | （`file`、byte の位置 `end`） | `src` ごと |
| `at`、`sentAt`（records）、`at`（live） | i64 ms | venue の Unix 時刻 |
| 保存する record の時刻 | `到着 − max(0, sentAt − at)` | server の時計（行には現地の `YYYY-MM-DDTHH:MM:SS`、file の名前には `YYYYMMDD-HHMMSS`） |
| log の行の時刻 | `HH:MM:SS` | 到着時の server の現地時刻 |
| `uptime` | i64 秒 | venue のマシン、単調 |
| `pollMs` | int ms | — |
| `venue.silentSec`（heartbeat） | 秒 | venue |
