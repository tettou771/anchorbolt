# Get Started

[English](GET_STARTED.md) ・ [← README](../README.ja.md) ・ [Architecture →](ARCHITECTURE.ja.md)

このガイドは、30秒のローカルお試しから実運用デプロイまでを、一歩ずつ進めていきます。すべてのコマンドはコピー＆ペーストで実行でき、必要が満たされたところで止めて構いません。

- [1. ローカルで試す（30秒）](#1-ローカルで試す30秒)
- [2. ダッシュボードを足す](#2-ダッシュボードを足す)
- [3. サインインと公開範囲](#3-サインインと公開範囲)
- [4. アプリをグループ化し、クライアントの表示範囲を絞る](#4-アプリをグループ化しクライアントの表示範囲を絞る)
- [5. 通知を受け取る（Slack、ntfy など）](#5-通知を受け取るslackntfy-など)
- [6. フリート全体の通知 — Notify タブ](#6-フリート全体の通知--notify-タブ)
- [7. トンネル越しのリモートコントロール](#7-トンネル越しのリモートコントロール)
- [8. 6桁のコードでアプリをペアリングする](#8-6桁のコードでアプリをペアリングする)
- [9. AI オペレーションと承認キュー](#9-ai-オペレーションと承認キュー)
- [10. サービスとして常駐させる](#10-サービスとして常駐させる)
  - [serve を専用のシステムユーザーで動かす（systemd）](#serve-を専用のシステムユーザーで動かすsystemd)
- [11. 新しい venue のマシンをセットアップする](#11-新しい-venue-のマシンをセットアップする)
- [12. Remote desktop の link と description](#12-remote-desktop-の-link-と-description)

以降、`myApp` はあなたの TrussC アプリを指します——プロジェクトディレクトリ、`.app` バンドル、あるいは素のバイナリのいずれでも構いません。

> **macOS。** バイナリは app bundle です。
> `venue/bin/anchorbolt.app/Contents/MacOS/anchorbolt` と
> `server/bin/anchorbolt-server.app/Contents/MacOS/anchorbolt-server` を実行してください。
> ユーザーごとの state とログは `~/Library/Logs/anchorbolt` に置かれます。macOS では
> `XDG_STATE_HOME` は使いません。`reboot` と `setup-autostart` は未対応です（venue は
> `caps.reboot` を false として報告し、reboot を拒否します）。Apple の libc++ に
> time-zone database がないため、macOS ビルドでは scheduled hours も使えません。

---

## 1. ローカルで試す（30秒）

アプリ——プロジェクトディレクトリ、`.app` バンドル、あるいは素のバイナリ——を AnchorBolt に指定すると、それを監視します：

```bash
anchorbolt start -p myApp
```

アプリを落としてみましょう（ウィンドウを閉じるか `kill -9` で）。数秒のうちに AnchorBolt が再起動します。これがコアループです：**設定ゼロで自動再起動**——サーバーもアカウントも不要で、アプリは一行も変わっていません。ログはプラットフォーム慣例のログディレクトリにローカル収集されます。

以降はこの上にダッシュボード、リモートコントロール、通知を重ねていきます。必要なものだけ足してください。

---

## 2. ダッシュボードを足す

到達できるマシン（同じマシン、自宅サーバー、VPS）で `anchorbolt-server serve` を動かします。フリートサーバーは別のバイナリ `anchorbolt-server` で、リポジトリの `server/` プロジェクトからビルドします（`cd server && trusscli update && trusscli build` で `server/bin/` にできます）。ステップ 11 の venue 用インストーラーがビルドするのは `venue/` プロジェクト（`anchorbolt`）だけです：

```bash
anchorbolt-server token operator new toru --role admin --data ./anchorbolt-data
anchorbolt-server serve --data ./anchorbolt-data
```

最初のコマンドで `op-...` トークンが一度だけ表示されます。<http://localhost:54722/> を開き、サインイン欄に貼り付けてください。

fleet への参加にはトークンが要ります——open mode は無いので、URL を知っているだけでは誰も入れません。このアプリ用に1つ発行します（id はここ＝サーバー側で決まります。アプリが自分で名乗ることはありません）：

```bash
anchorbolt-server token agent new osaka-entrance --data ./anchorbolt-data
# → tc-... が一度だけ表示される
```

そしてアプリをサーバーに向けます。トークンは一度渡せば、次回以降は再利用されます：

```bash
anchorbolt start -p myApp --server http://192.168.1.10:54722 --token tc-...
```

id はトークンから決まります——`--id` はありません。ターミナルでなら `--token` すら省けます：初回はトークンか6桁のペアリングコード（ステップ8）を尋ね、サーバーが答えてから id と一緒に記憶するので、次回は `--server` だけで済みます。`start` のログに出るサーバーのアドレスには、ユーザー名、パスワード、クエリは含まれません。パスは出ます。

token があれば、初回に server に届かなくてもアプリはすぐに起動します。app id を待つ間も `start` は監視と record、log の書き込みを続け、server にまた尋ねます。id が分かったら残していた物を送ります。`--server` を打ち間違えると、答えが来ないまま待ち続けることがあります。未送信の log file は `--log-keep` でも消えないので、console の `no app id from the fleet server yet: ...` の行を確かめてください。`--pair` が失敗した時は今も終了します。

`--token-file <path>`（設定ファイルでは `tokenFile`）は、トークンをファイルから読みます。`--token` で渡した値は、`start` が動いている間ずっと、プロセスのコマンドラインに含まれます。

両側の AnchorBolt は同じバージョンでなくてもかまいません。両方が話せる protocol の番号があればつながります（[番号の決まり](PROTOCOL.ja.md#protocol-の番号)）。protocol が `0.x` の間は、protocol を変えたバージョンは古いバージョンとつながりません。そういう `serve` につないだ `start` は、そのことをログに1回出し（アプリの監視は続け、記録も手元に残します）、`serve` も同じことをログに出します。どちらを upgrade するかは両方のログに書いてあります。`serve --proto-min <0.n>` は、それより古い protocol のリクエストを断ります。

**http://localhost:54722/** を開くと、アプリがライブサムネイル付きでウォールに現れ、ハートビート、30秒ごとのサムネイル、ログを送信します。カードをクリックすると**詳細ビュー**が開きます：より大きなサムネイル、fps／CPU／メモリのグラフ、イベント履歴、検索可能なログパネル。CPU %（100 で core 1つが埋まった状態なので、multi-thread のアプリは 100 を超える）は、`tc_get_health` で `cpuSeconds` を返す version の TrussC でビルドしたアプリでだけ出ます。古いアプリでは CPU が出ないだけです。

サーバーやネットワークが落ちている間も、venue のマシンはハートビート、イベント、サムネイルをすべて spool に残し、サーバーが戻ったら、起きた時刻を付けて送ります。上限は3日または 500 MB の小さいほうです（`--spool-keep <日数>`、`--spool-max-mb <MB>`。設定では `"spool": {"keepDays": 3, "maxMB": 500}`）。この時刻が正しいのは、venue のマシンの時計が合っている（NTP）場合です。時計が30秒以上ずれているマシンは、ダッシュボードにそう表示されます。

> **disk に書いてはいけないマシン。** venue のマシンには、読み取り専用のシステムイメージで動き、書き込みがすべて RAM に行き、毎晩電源を切って止めるものがあります。そこではログファイルや spool が少しずつ RAM を埋めていきます。そういうマシンは `--no-disk`（設定ファイルでは `"noDisk": true`）で起動します。venue 側はログファイルも push cursor も spool も書きません。アプリの出力（stdout／stderr から受け取ります。アプリにはログファイルを渡しません）、スーパーバイザーログ、記録はメモリに置き、上限は `--spool-max-mb`（このモードのデフォルトは 32 MB。超えたら古いものから捨て、そのことをログに出します）で、サーバーに送ります。短い断ならこれまでどおり後から届きます。**電源が切れた時点でサーバーに届いていないものは失われます**——これがトレードオフです。`--log-dir`／`--log-keep` と一緒には使えません（起動時にそう言って止まります）。サーバーなしなら、ログは stdout に出るだけです。それでも起動時に1回だけ書く小さなファイルは [アーキテクチャ](ARCHITECTURE.ja.md#no-disk-モード) に一覧があります。

![アプリが1つだけのウォール](images/wall-single.png)

![詳細ビュー — グラフとログ](images/detail.png)

> **画面の画像について。** 画面の読み取りは、サムネイルを撮るときや誰かが見るとき（ライブビュー、**Screenshot** ボタン、AI によるスクリーンショット取得）に、アプリの1フレームぶんのコストになることがあります。それが気になるインスタレーションでは、自動送信の間隔を延ばしてください——`--thumb-interval 3600`（1時間に1回）がおすすめです——または `0` にすればタイマーでは一切送りません。どちらの場合も、見たいときにはウォールから見に行けます。
>
> 画像をまったく送ってはいけないインスタレーションは `--no-screenshots`（設定ファイルでは `"noScreenshots": true`）で起動します。venue 側はサムネイルもステータス画像も送らず、サーバーからのライブビューとスクリーンショット系のツール呼び出しをすべて断ります。ダッシュボードはカードに「sends no images」と表示し、Live／Screenshot ボタンを出しません。ヘルス、ログ、グラフ、通知、再起動、アップデートはそのまま動きます。
>
> **複数の OS ユーザーで使う venue の PC。** アプリの MCP サーバーは 127.0.0.1 だけで待ち受けますが、そのマシンのどのプロセスからも話しかけられます。`--mcp-token`（設定ファイルでは `"mcpToken": true`）は、起動のたびにアプリへランダムな token を渡し、別の OS ユーザーのプロセスを締め出します（同じユーザーのプロセスは防げません）。`TRUSSC_MCP_TOKEN` に対応した TrussC でビルドしたアプリが必要です。オンのときに手でつなぐ方法は [アーキテクチャ](ARCHITECTURE.ja.md#アプリの-mcp-token--mcp-token) にあります。

---

## 3. サインインと公開範囲

公開鍵の状態 API を試すには `serve --e2e-preview` で最初の有効化を許可します。`--e2e-tenant-id <id>` は最初の id（英小文字、数字、`-` の1〜64文字）で、保存済みの chain があればそちらを使います。破棄できるテスト用サーバー向けです。venue は暗号化せず、記録は従来どおり保存します。`state/e2e/` はバックアップに含めてください。詳しくは [E2E のサーバー状態](ARCHITECTURE.ja.md#サーバーの状態と-dashboard-api) を参照してください。

ダッシュボードとその API、`/mcp` は、標準でサインインが必要です。ステップ2で作った admin のトークンでログインできます。まだオペレーターがいなければ、保護されたルートは作成されるまで 401 を返します。作成コマンドはログイン画面とサーバーログに表示されます。作成後にサーバーを再起動したり、ログイン前にページを読み込み直したりする必要はありません。venue のトークンは別なので、記録の送信やコマンドのポーリングはその間も続きます。

信頼できるネットワーク内や1台のマシンで試すときは、`serve --open` で、オペレーターが未登録の間だけサインインなしで使えます。そのポートに接続できる人は全員 admin です。1台で試すなら `--open --bind 127.0.0.1` とします。オープンモードで応答するのは、IP アドレス、`localhost`、マシン自身の名前、または `--public-url` のホスト名へのアクセスだけです。ほかの Host 名には 421 を返します。`--open` を指定していても、オペレーターが登録済みの今はサインインが必要です。ただし、最後のオペレーターを失効させると、ポートに接続できる人は全員 admin になります。未登録になっても閉じたままにするには `--open` を外してください。起動時にもこの警告を表示します。`--require-auth` は既存のサービス設定をそのまま使えるよう、何も表示せず受け付けます。サインインは既定で必要なので動作は変わりません。`--open` との併用はエラーです。

インターネットに出すときは、serve をリバースプロキシかトンネルの背後に置き、`--bind 127.0.0.1` で起動してください（ステップ7）。serve は接続ごとに、上限のあるワーカースレッドのプール（`--threads`）の1本で答えます。前段のプロキシは遅いクライアントや idle のクライアントを serve の代わりに抱え、リクエストの body をバッファし、アドレスごとの接続数を制限できます。

![ログイン画面](images/login.png)

ロールは3種類：**viewer**（読み取り専用）、**operator**（＋再起動／アップデート／コントロール）、そして **admin**（＋設定ページのすべて）。いずれも歯車アイコン →**Operators** タブから管理できます。live view はコントロールとセットなので operator 以上だけが使えます。viewer と share link はサムネイル、スクリーンショット、履歴までです。

![設定 — Operators タブ](images/settings-operators.png)

### アップグレード時

このバージョンから、オペレーターを登録せずに使う運用では、サービスの unit に `--open` を追加してください。登録済みのサーバーは変更不要です。未登録のまま設定を変えずに更新しても、venue の記録・サムネイルの送信、コマンドのポーリング、アプリの監視、通知の送信は続きます。ダッシュボードと保護された API、`/mcp`、共有リンクの作成は 401 を返します。サーバーログのコマンドでオペレーターを作成し、そのトークンを画面に貼り付ければ使えます。再起動は不要です。

0.18.0 からは、Linux と macOS で、リモートアップデートのステップは自分のセッションで、空の入力で動きます。`update` に書いたコマンドが、`anchorbolt start` の端末でパスワードやパスフレーズを聞くことはできなくなります。

0.18.0 からのリモートアップデートは、ビルドの前にアプリを止めます（0.17.0 までは、ビルドが成功するまで動き続けていました）。ビルドの間、画面は空になります。デフォルトでは時間の上限はありません：終わらないステップがあると、誰かが Restart を押すまでアプリは止まったままです（Restart がアップデートを終わらせます）。自動で終わらせるには、`anchorbolt.json` の `updateTimeout`（秒）を設定してください。Restart を押せない時も設定してください：`--deny-restart` の venue と、`--allow-commands` に `update` があって `restart` が無いサーバーの時です。または、`restart` を許可してください。

### Google でサインインする（セルフホスト）

**Google との接続はまだ未検証です。** Google Cloud Console で種類が **Web application** の OAuth client を作り、authorized redirect URI に `https://<your server>/auth/oidc/callback` を登録します。client secret は serve の実行ユーザーだけが読めるファイルに保存し（`chmod 600 <file>`）、serve を起動します。

```bash
anchorbolt-server serve --public-url https://<your server> \
    --oidc-issuer https://accounts.google.com \
    --oidc-client-id <id>.apps.googleusercontent.com \
    --oidc-client-secret-file <file>
```

`--data` は既存のサーバーと同じディレクトリにしてください。ダッシュボードから OIDC のサインインを選んで一度ログインすると、“not a member” のページに自分の subject（`sub`）が表示されます。サーバー上で、既存のオペレーターと結び付けます。

```bash
anchorbolt-server token operator bind-oidc NAME \
    --issuer 'https://accounts.google.com' --subject '<sub>'
```

別のペアに変更するには `--replace` が必要です。同じペアの再設定は成功し、セッションは終了しません。紐付けの解除や置き換えでは、そのオペレーターのダッシュボードの全セッションを終了し、未使用のログインコードを取り消し、OAuth でつないだ AI クライアントも切断します（再接続が必要です）。セッションと AI クライアントの件数を表示します。紐付けの解除で外れるのはシングルサインオンだけで、そのオペレーターのオペレータートークンは使えるままです（コマンドがそう表示します。`anchorbolt-server token renew NAME` で取り替えられます）。人を外すときは `anchorbolt-server token operator revoke NAME` を実行してください。オペレータートークン、セッション、ログインコード、AI クライアントがまとめて終わります。管理者は、送られてきたスクリーンショットではなく、サーバーログの行（`[oidc] not a member: ...`）から issuer と subject を取得してください。

失効のコマンドは、ディスクが変更を確認しなかった時、終了ステータス 1 で終わります（`the change was made but the disk did not confirm it, try again`）。もう一度実行してください。同じメッセージが出れば、ディスクはまだ確認していません。`no agent token registered for ...` や `no operator named ...`（これも終了ステータス 1）が出れば、失効は済んでいます。

信頼するのは issuer のホストの証明書と token endpoint のホストの証明書です（`--oidc-same-origin` なら1ホスト）。discovery は1時間キャッシュします。`--oidc-ca-file` を指定すると、その CA bundle だけを信頼します。接続と全体の5秒のタイムアウトは転送開始時から数えます。システムによっては名前解決にそれ以上かかる場合があります。ホスティング型の構成では、常に `--oidc-same-origin` を指定し、`--oidc-ca-file` は指定しないでください。

起動時に `[oidc] enabled: issuer=<issuer> same-origin=on|off ca=<system|file path>` を記録します。`--oidc-ca-file` を読めない場合は `cannot read --oidc-ca-file` で起動を拒否し、POSIX では group や others が書き込める場合に警告します。secret のファイルも group や others が読み書きのいずれかをできる場合に警告します。serve の環境には不要な TLS 関連の環境変数を残さないでください。

もう一度サインインすると、そのオペレーターのロールとスコープで使えます。この構成では Google の redirect URI に HTTPS が必要なので、plain HTTP の LAN サーバーでは引き続きオペレータートークンを使ってください。ほかのサインイン方法もそのまま使えます。検証方針とオプションは [OpenID Connect でサインインする](ARCHITECTURE.ja.md#openid-connect-でサインインする)を参照してください。

---

## 4. アプリをグループ化し、クライアントの表示範囲を絞る

アプリが数個を超えたら、グループにまとめましょう。歯車アイコン →**Apps** タブを開き、各アプリの隣にグループ名を入力して Save します。

![設定 — グループ付きの Apps タブ](images/settings-apps.png)

ウォールにはグループごとのタブが増えていくので、「osaka」だけ、あるいは「tokyo」だけを見ることができます。

![グループタブ付きのウォール](images/wall.png)

クライアントに、**そのクライアントの**アプリだけが見えるログインを渡すには、**スコープ**を指定してオペレーターを作成します——グループ名または `app:<id>` エントリをカンマ区切りで並べたものです：

```bash
anchorbolt-server token operator new gallery-client --role viewer --scope tokyo
```

これで `gallery-client` には tokyo グループだけが見え、それ以外のアプリはすべて（AI エンドポイント経由も含めて）404 になります。スコープを持たないオペレーターはすべてを見られます。

---

## 5. 通知を受け取る（Slack、ntfy など）

venue のマシン上のアプリの設定ファイルに `notify` 配列を追加します。プリセットがテンプレートを埋めてくれます：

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

これで、クラッシュ、ハング、アップデートの失敗、あるいはアプリが上げたアラートがチャンネルに届きます：

> `[osaka-entrance] restart: app killed by signal 9; restarting`
> `[osaka-entrance] up: app healthy again (restart #1)`

Webhook の URL は秘密情報なので、gitignore したファイル（`urlFile`）か環境変数（`urlEnv`）に保管し、コミットされうる設定にインラインで書かないでください。リモートアップデートのコマンドは `start` の環境変数を受け取り、その出力はフリートサーバーに送るログに入ります。`urlFile` で渡したアドレスは、その環境変数には入りません。`uptime-kuma` は特別なプリセットで、*正常な間だけ ping を送る*ため、無音になったときに Kuma が知らせてくれます。

アプリは、たった1行で自前のアラートを上げられます——センサーが抜けた、ヘルプボタンが押された、など：

```cpp
mcp::alert("IR camera disconnected!");
```

このメッセージは同じ通知先と、ダッシュボードのイベント一覧の両方へ流れます。

---

## 6. フリート全体の通知 — Notify タブ

ステップ5では、1台のマシンに通知を設定しました。サーバー側でフリート全体の通知を設定することもできます：歯車アイコン →**Notify** タブを開いてください。ここで追加した通知先はサーバーの `config/notify.json` に保存され、すべてのアプリに対して発火します——マシンごとに設定を同期して回る必要はありません。

プリセットは同じものが使えます——**slack**、**discord**、**ntfy**、**uptime-kuma**——それに加えて **generic** があり、これを選ぶと `{{app}}`、`{{event}}`、`{{msg}}`、`{{time}}` のプレースホルダを持つ JSON ボディテンプレートが現れるので、他のどんなサービスにも対応できます。各エントリには2つのフィルタがあります：

- **events** — `restart`、`up`、`down`、`update`、`stop`、`alert` のうちどれを送るか。さらに、サーバーだけが生成できる3つがあります：`approval`（キューに入った AI のアクション——ステップ9）、そして `offline` / `online`——venue のマシンから何も届かなくなった／また届き始めたことにサーバーが気づいたイベントです（`--offline-after`、デフォルト60秒）。この最後のペアは、死んだマシンが自分では報告できない唯一のものです。接続が切れていた後に遅れて届いたイベントは、起きてから `--notify-within`（デフォルト600秒）以内のものだけを1件ずつ通知します。それより古いものは保存だけして、件数をまとめた通知を1通送ります。
- **scope** — グループ名または `app:<id>` エントリ。空欄はすべてのアプリを意味します。`app:<id>` を1つだけ指定したエントリは、そのアプリのマシン側に同じ通知を設定したのと同じように振る舞います。

すべての行に **Test** ボタンがあり、押すと即座に Webhook を発火して成功／失敗を報告します——URL のタイポを見つけるために本物のクラッシュを待つ必要はありません。「How to get a webhook URL」のリンクは `/help/notify` を開き、サービスごとに3ステップの手順を案内します。

---

## 7. トンネル越しのリモートコントロール

どこからでもアプリに到達できるようにするには、`serve` をリバースプロキシか Cloudflare トンネルの背後に置きます。ダッシュボードも、venue からの送信も、インタラクティブな機能（Restart／Update ボタン、ライブビュー、リモートコントロール）も、すべて1つのポート（54722）の素の HTTP なので、ルートは1本で足ります。serve をインターネットに出すこと自体も、この形を勧めます：遅いクライアントはプロキシが抱えるので、serve のワーカースレッドには揃ったリクエストだけが届きます。リクエストの body はプロキシにバッファさせ（nginx は既定でそうします）、アドレスごとの接続数の上限を置くなら serve のワーカーのプールより小さくしてください。

`--threads` がそのプールの大きさです：serve はその数のスレッドを常に動かし、負荷がかかると 4 × `--threads` + 32 まで増やします（既定の 8 なら 64）。1台のサーバーに venue や開いたダッシュボードが多いなら上げてください。これとは別に、venue の待たせている control の poll がワーカーを1本ずつ使います（`--max-held-polls` まで、既定 256）。その poll には最大25秒返事をしないので、プロキシのレスポンス待ちのタイムアウトはそれより長くし、アドレスごとの接続数の上限を置くなら、そのアドレスの先にいる venue 1台につき1本を数に入れてください。serve はシステムが許す範囲で、プールとその待ち行列に足りるだけ開けるファイルの上限を上げます。systemd で大きな `--threads` を使うときは、unit にも見合った `LimitNOFILE=` を書いてください。listen backlog もプール、待たせる poll、待ち行列に合わせた値（デフォルト448）になり、カーネル自身の上限が適用されます。

`serve` の `--public-url` には、利用者がアクセスする https のアドレスを指定して起動してください：

```bash
anchorbolt-server serve --bind 127.0.0.1 --public-url https://ops.example.com
```

https の `--public-url` を指定したら、ダッシュボードもそのアドレスで開いてください。LAN のアドレスで平文の http を使うと、ログイン状態を保てません。ログインクッキーに `Secure` と `__Host-` 接頭辞が付くためです。すでに https の `--public-url` で動かしているサーバーでは、このバージョンへの更新後、一度だけ全員がダッシュボードからログアウトされます。AI クライアントと venue には影響しません。

**cloudflared ingress**：

```yaml
ingress:
  - hostname: ops.example.com
    service: http://localhost:54722
```

**venue 側** — 追加は何も要りません：

```bash
anchorbolt start -p myApp --server https://ops.example.com
```

venue は記録を送るのと同じ URL でコマンドを取りに行くので、記録がサーバーに届く経路（`https_proxy` のプロキシも含む）ならコマンドも届きます。（0.10.0 より前は、コマンドは `/ws` のルートの先にあるポート 54723 の別の WebSocket ハブを使っていました。0.10.0 のサーバーにはハブが無いので、そのルートは消して構いません。）

これで詳細ビューに **Live** ボタンが現れます。クリックすると画面を見られ、**control** をオンにすればアプリを操作できます——クリック、ドラッグ、キー入力がそのままアプリへ届きます。（`--no-screenshots` で起動したアプリには出ません。ステップ2を参照。live はコントロールとセットなので operator 以上だけで、viewer と share link には出ません。）

![リモートコントロール付きのライブビュー](images/live.png)

live の bar の **Speed / Balanced / Detail** で、回線が遅い時に何を先に諦めるかを選べます。Speed は fps を保ち（30 fps まで、幅は1280 px まで）、Balanced（既定）は幅を保ち（1920 px まで、fps は10まで下げる）、Detail は app の window をそのままの大きさで、回線が運べるだけの fps で送ります。mode は app ごとに1つで、見ている全員に同じです。最後に選んだ人が勝ち、bar に選んだ人が出ます。帯域を守るため、dashboard の上で5分操作が無ければ live は止まります（「Paused ... Click to resume.」）。

> live の serve の flag：`serve --live-max-width <px>`（320〜3840、既定1920）は frame の幅の上限。Detail はここで指定した幅だけを守ります。`serve --live-idle-minutes <n>`（1〜60、既定5）は止まるまでの時間。

リモートコントロールに必要なのは、operator ロール（サーバー側）と、アプリが `mcp::setToolLevel(mcp::ToolLevel::Control)` でオプトインしていること——`start` 側のフラグは不要です（断るのは下の `--deny-call`）。control トグルはアプリが入力ツールを出しているときだけ現れます。監視だけなら HTTP のルートだけで足ります。

> リモートアップデートはデフォルトで operator に許可されています——詳細ビューの **Update** ボタンが、venue のマシン上で `git pull` ＋リビルドを実行します。ビルドする物があれば、ビルドの間はアプリを止め、終わるとまた起動します。ビルドが失敗した時は前のバイナリで起動します。絶対に遠隔更新されたくないアプリは `--deny-update` でオプトアウトします。
>
> **Reboot machine** は venue のマシンそのものをリブートします（Linux：`systemctl reboot`。Windows：`shutdown /r /f /t 0`。macOS は対応していません）。アプリが `--deny-reboot` か `--monitor-only`（後述）で起動されていなければ、頼まれたとおりに実行します。先にアプリを止めてからマシンをリブートします。Windows ではリブートは強制で、そのマシンの他のプログラムは保存せずに閉じられます。リブートのコマンドが失敗したら失敗内容を表示してアプリを起動し直します。**リブートの後にアプリがまた動くかどうかは、そのマシンがアプリをどう起動するように設定したかで決まります。** `anchorbolt setup-autostart` は1つの方法で、そのユーザーのデスクトップへのログインが要り、誰もいないなら自動ログインも要ります（ステップ11）。`start` を動かすユーザーにリブートをシステムが許す事も必要です：マシンのデスクトップにログインしていればできますが、SSH のログインやサービスからはふつうできません。
>
> venue 側はリモートの **Restart** を60秒に1回までしか受け付けません。ダブルクリックしてもアプリの再起動は1回です。クラッシュやハングによる自前の再起動は制限されません。
>
> サーバーから送るコマンドを絞ることもできます：`serve --allow-commands restart` なら再起動だけを送り、ライブビューは出しません（共用ホスティング上のサーバーなど）。グループは `restart`、`live`、`update`（アップデートとロールバック）、`call`（アプリ自身のツール。ツールコンソールとリモートコントロールを含む）、`reboot` で、デフォルトはすべてです。ダッシュボードはそれ以外を表示せず、それ以外のコマンドは venue に届く前にサーバーが断ります。
>
> **venue が断る物。** サーバーが何を送っても、venue のマシンの側でコマンドを断れます。`anchorbolt start` にオプションを足すか、`anchorbolt.json` にキーを書きます：
>
> | オプション | 設定ファイル | 断る物 |
> |---|---|---|
> | `--deny-call` | `"denyCall": true` | アプリのツールの呼び出しすべて：ツールコンソール、Screenshot ボタン、ライブビューのマウスとキー、AI の `app_call` |
> | `--deny-restart` | `"denyRestart": true` | リモートの Restart（クラッシュやハングの後の自前の再起動は続く） |
> | `--deny-update` | `"denyUpdate": true` | Update と Roll back |
> | `--deny-reboot` | `"denyReboot": true` | Reboot machine |
> | `--monitor-only` | `"monitorOnly": true` | 上の4つ全部 |
>
> `denyCall`、`denyRestart`、`monitorOnly`（とそのオプション）は 0.16.0 からあります。それより古い `anchorbolt` は、これらのキーを何も言わずに無視します。0.16.0 からの `start` は、設定ファイルの知らないキーを1つずつ警告し（`"deny-call"`：did you mean `"denyCall"`?）、それを無視して動きます。本当に何を断るかは、起動のたびに出る `commands refused here: ...` の行で分かります。何も断らない時は `none` と出ます。これらのキーの書き間違いは、ダッシュボードのイベント一覧にも出ます（通知はしません）。
>
> マシンごとに違う設定はコマンドラインに、アプリに付ける設定は `anchorbolt.json` に書きます。コマンドラインのオプション（`--no-screenshots` も）が効くのは、それを渡した `start` の間だけです。次の再起動（リモートでも電源ボタンでも）の後は、その時にアプリを起動する物の設定で動くので、残すには `anchorbolt.json` にキーを書いてください。そのキーは、ファイルを変えられる人なら誰でも変えられます。ファイルがアプリのリポジトリにあれば、それは push できる全員です（リモートの Update がその人たちの内容を持ってくるため）。リモートで再起動させたくなければ `--deny-reboot` / `denyReboot` を設定します。
>
> 1台のマシンに複数のアプリがある時は、全部のアプリに設定してください。1つのアプリで断っても、別のアプリの `start`（別のフリートサーバーにつながっている事もあります）を通してリブートが届き、全部のアプリが一緒に再起動します。または、OS の側でそのユーザーから再起動の権限を外してください。
>
> `anchorbolt setup-autostart` が書いたエントリが引き継ぐのはファイルの設定だけです（`-p` に渡したフォルダの物。バイナリを渡したなら、それがあるフォルダか、それが `bin` なら1つ上のフォルダの物）。今効いている設定がそこに無ければ、`start` が起動するたびに、書くキーを添えて知らせます。前回より断る物が減った `start` は、それをログとダッシュボードのイベント一覧で知らせます。どちらも知らせるだけで、これを理由に何かを断る事はありません。
>
> ヘルス、ログ、グラフ、サムネイル、ライブの画像はそのまま動きます（画像は `--no-screenshots`、ステップ2）。ダッシュボードは venue が断る操作のボタンを出しません。`start` は、何を断るかと、それを決めているオプションやキーをログに書きます。
>
> ツールコンソールの呼び出しとその結果は平文のままサーバーを通り、サーバーのディスクには書かれません（9 章の「ツール呼び出しの行き先」を参照）。

---

## 8. 6桁のコードでアプリをペアリングする

`tc-...` の文字列を venue のマシンへコピーするのは間違いのもとです。代わりに、設定ページ（**Apps** タブ →*Pairing code*）で**ペアリングコード**を発行し、その6桁を現地にいる人へ読み上げます：

```bash
anchorbolt start -p myApp --server https://ops.example.com --pair 483201
```

このコード（有効期限10分、使い切り）はアプリの本物のトークンと引き換えられ、そのトークンはマシン上に非公開で保存されます——だから次回以降の実行では `--pair` も `--token` も要りません。ターミナルでなら `--pair` すら省けます：`--server` だけで起動すると AnchorBolt がコードを尋ねてきます。同じ仕組みが**ログインコード**にもなります：オペレーター用に1つ発行すれば、長いトークンを貼り付ける代わりに、6桁を入力するだけでサインインできます。

---

## 9. AI オペレーションと承認キュー

サーバー自体が MCP エンドポイントなので、AI アシスタントにフリートの運用を任せられます——昨夜のログを検索し、スクリーンショットを取得し、ヘルス履歴を確認する、など：

```bash
claude mcp add --transport http anchorbolt https://ops.example.com/mcp
```

あとはブラウザからサインインします：AI クライアントがサーバーのページを開くので（Claude Code なら `claude mcp login anchorbolt`、またはセッションの中で `/mcp`）、オペレータートークンかログインコードでサインインし、**Read only**（読み取りだけ）か **Read and operate**（読み取りと操作）を選んで **Allow** を押します。OAuth に対応した MCP クライアントなら、どれも同じように URL だけでつながります。つないだクライアントはダッシュボードの設定の **AI clients** タブに並び、そこで失効できます。同じ名前でオペレーターを作り直したとき（`token operator new`）や、OIDC の紐付けを解除・置き換えたときも接続は切れます。`token renew` なら残ります。

これには `https`（または localhost の `http`）と、1人以上のオペレーターが必要です。LAN で素の `http` のまま使うサーバーや、スクリプトからは、代わりにオペレータートークンをヘッダーに入れます：

```bash
claude mcp add --transport http anchorbolt https://ops.example.com/mcp \
    --header "Authorization: Bearer op-..."
```

元の `Host` と `X-Forwarded-Proto` を渡さないプロキシの背後では、サーバーが自分のアドレスを知ることができるように `--public-url https://ops.example.com` を付けて起動してください。

> **ツール呼び出しの行き先。** フリート MCP（`app_call`、`app_list_tools`、`restart_app`、`reboot_machine`）や、ダッシュボードのツールコンソールとリモートコントロールからのツール呼び出しとその結果（スクリーンショットやアプリのステータスを含む）は、平文のままサーバーを通ります。通信路で守っているのは接続の TLS（HTTPS で接続している場合）だけです。サーバーはそれらを届けるまでメモリに置くだけで、ディスクには書きません。承認キューに入った呼び出しは、誰が、どの app の、どのツールを、いつ求めたかと決定が `state/approvals.json` に残ります。引数と結果はメモリにだけ置き、リクエストが終わってから長くて24時間です。信頼できるサーバーでだけ使ってください。

読み取りツールは直接実行されます。**変更を伴う呼び出し**——`restart_app`、`reboot_machine`、`clear_today_log`、および `tc_get_*` 以外への `app_call`——はそうではなく、人間の承認を待つキューに入ります。承認／拒否は、ダッシュボードのヘッダーに現れる黄色い **`approvals N`** カプセルから、あるいはサーバーマシン上で行えます：

```bash
anchorbolt-server approvals list
anchorbolt-server approvals approve 3f      # id は一意なプレフィックスで十分
anchorbolt-server approvals deny            # pending が1件だけなら id は省略可能
```

`--data` は不要です——CLI が実行中の serve のデータディレクトリを自分で見つけます。pending のエントリは `--approval-ttl`（デフォルト 900 秒）を過ぎると失効します。待ち時間が割に合わない信頼できる LAN では、`serve --auto-approve` で従来の直接実行に戻せます。その場合、operator の role を持つ AI クライアントは、app の restart や今日保存した log の clear を、人を挟まずに実行できます。

---

## 10. サービスとして常駐させる

恒久的なインストールでは、すべてを設定ファイルにまとめ、OS に起動させます。`anchorbolt start --generate-config` でコメント付きのテンプレートを出力できます。それをアプリのフォルダに `anchorbolt.json` として保存すると、そのフォルダでの `anchorbolt start` も、どこで実行した `anchorbolt start -p <folder>` も、それを読み込みます：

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

`id` と `server` のキーはありません——id はトークンから決まり、URL は一度 `--server` で渡せばトークンと一緒に保存されます。`tokenFile` は `tc-...` トークンを収めた gitignore 済みファイルを指します。あるいは一度ペアリング（ステップ8）すれば省略できます。ファイルの中の相対パスは、そのファイルのフォルダから数えます。

`-p` がある時は、そのフォルダの `anchorbolt.json` だけを見ます。`start` を実行したディレクトリにある物は読みません（警告に名前が出ます）。別の場所のファイルを使うには `--config <file>` で渡してください。どれを読んだかは `config loaded: ...` の行に出ます（[どの設定ファイルを読むか](ARCHITECTURE.ja.md#2つのバイナリ1つのコードベース)）。

ログはデフォルトでプラットフォーム慣例の場所に出力されます（macOS では `~/Library/Logs/anchorbolt/<binary>-<hash>/logs/`、Linux では `$XDG_STATE_HOME/anchorbolt/<binary>-<hash>/logs/`、Windows では `%LOCALAPPDATA%\anchorbolt\<binary>-<hash>\logs\`）——これは launchd/systemd 下で作業ディレクトリが `/` になっても問題ありません。`--log-dir <dir>`（設定では `"log": {"dir": "..."}`）を渡すと `<dir>/<binary>-<hash>/logs/` に出力されるので、1つのディレクトリを複数のアプリで使えます。別の token か server で起動すると folder は `logs-2/`、フリートサーバーを使わない時は `logs-local/` で、起動のたびに `supervising …` の行に path が出ます（[log folder](ARCHITECTURE.ja.md#log-folders)）。`anchorbolt start` を launchd の plist か systemd のユニットで包めば完成です。AnchorBolt がアプリの面倒を見て、launchd/systemd が AnchorBolt の面倒を見ます。Linux のデスクトップなら、`anchorbolt setup-autostart` がそのユニットを書いてくれます（ステップ11）。

Windows にはまだ `setup-autostart` がありません。タスク スケジューラから `anchorbolt start` を起動する場合は、新しいタスクの既定の設定を 3 つ外してください。外さないと、何も問題が無いのにタスクが（そしてアプリも）終わらされます（`stop … asked to close` イベントとして残ります）：*Conditions → Stop if the computer switches to battery power*（USB でつないだ UPS はバッテリとして見えるので、停電した瞬間に終わり、電源が戻っても起動し直されません）、*Conditions → Start the task only if the computer is on AC power*（バッテリ電源でサインインすると起動されません）、*Settings → Stop the task if it runs longer than*（3 days）。表記は英語版 Windows のもので、日本語版では同じ位置にある同じ意味の項目です。始まった後で取り消したシャットダウンでも venue は止まったままになるので、起動し直してください。シャットダウンのとき各プラットフォームがスーパーバイザーに何を伝えるか、休止状態や強制シャットダウンが dashboard でどう見えるかは [アーキテクチャ](ARCHITECTURE.ja.md#プラットフォームごとのシャットダウン) を見てください。

### serve を専用のシステムユーザーで動かす（systemd）

ここまでは venue マシン上の `anchorbolt start` の話でした。反対側の `anchorbolt-server serve` は、すべてのトークンと承認キューを抱えています。インターネットに面した Linux ホストでは、ログインユーザーで動かすのではなく、serve 専用のシステムユーザーを用意してください。そうすれば、serve が乗っ取られてもホームディレクトリには手が届かず、あなたとして動くシェル（やその中の AI エージェント）は serve のトークンを読むことも、キューを承認することもできません。

| 何 | 場所 | 所有者、モード |
|---|---|---|
| バイナリ | `/opt/anchorbolt/bin/anchorbolt-server` | root、755 |
| データ | `/var/lib/anchorbolt` | anchorbolt、700 |
| `serve.json` | `/run/anchorbolt/anchorbolt` | anchorbolt、700 |
| 管理用ラッパー | `/usr/local/bin/anchorbolt-admin` | root、755 |

**ユーザーとバイナリ：** ステップ2のとおり `server/` プロジェクトをビルドしてから、リポジトリのルートで：

```bash
sudo useradd --system --user-group --no-create-home --home-dir /nonexistent \
    --shell /usr/sbin/nologin anchorbolt
sudo install -D -m 755 -o root -g root server/bin/anchorbolt-server \
    /opt/anchorbolt/bin/anchorbolt-server
```

`ExecStart` は、このように root が所有するコピー（`/opt` か `/usr/local`）を指してください。`server/bin/anchorbolt-server` のようなビルド出力や作業ツリーを指してはいけません。`ExecStart` のファイルに書き込める人は、サービスのコードを書き換えられます。そこにはサービスユーザー自身も、あなたのログインユーザーも含まれます。更新するときは、新しいビルドで同じ `install` の行を実行し、`sudo systemctl restart anchorbolt` してください。

台帳ファイルがトップレベルにあるデータディレクトリ（AnchorBolt 0.8.1 より前のもの、または 0.15.0 までの `token` コマンドだけが書いたもの）は、このバージョンを使う前に `anchorbolt-server` 0.15.0 で一度起動してください。0.15.0 が移行を行う最後のリリースです。

> **Security:** GCC でビルドした 0.13.0 より古い version の `anchorbolt-server` を AMD の「Zen 5」CPU で動かしたことがある場合は、[GHSA-882q-cv7c-4xmw](https://github.com/tettou771/anchorbolt/security/advisories/GHSA-882q-cv7c-4xmw) を読んで、token を作り直してください。

**ユニット：** `/etc/systemd/system/anchorbolt.service` として保存します：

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

ポイントは次のとおりです：

- **`serve.json`。** serve は小さなポインタファイル `serve.json` を `$XDG_STATE_HOME/anchorbolt/`（`XDG_STATE_HOME` が未設定なら `$HOME/.local/state/anchorbolt/`）に書きます。`anchorbolt-server approvals` が `--data` なしでデータを見つけられるのはこのためです。システムユーザーにはホームがないので、`RuntimeDirectory=anchorbolt` と `XDG_STATE_HOME=/run/anchorbolt` がないと、`ProtectHome` で書き込みに失敗するか、おかしな場所に書かれます。
- **データは `StateDirectory` に。** systemd が `/var/lib/anchorbolt` をサービスユーザーの所有、モード 0700 で作ります。`UMask=0077` で、serve が書くファイルもすべて非公開になります。`/home` 以下は何も要らないので、`ProtectHome=yes` で丸ごと隠せます。
- **`SystemCallFilter=@system-service` と `SystemCallErrorNumber=EPERM`。** 2行目がないと、セット外の syscall で serve が SIGSYS で落ちます。2行目があれば、その呼び出しが失敗するだけで serve は動き続けます。`MemoryDenyWriteExecute=yes` も問題ありません——anchorbolt-server に JIT はありません。

既存のデータディレクトリから移すときは、古い serve を止めてから、最初の起動の前に `sudo rsync -a --chown=anchorbolt:anchorbolt ./anchorbolt-data/ /var/lib/anchorbolt/` を実行します。

**管理用ラッパー：** `anchorbolt-server token ...` と `anchorbolt-server approvals ...` はデータに直接書き込むので、サービスユーザーとして実行する必要があります。root で実行すると、serve が読めない root 所有のファイルが残ります。かといって、動かすためにデータをログインユーザーに開放してはいけません。代わりに、次を `/usr/local/bin/anchorbolt-admin` として保存します：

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

ラッパーは root が所有するので、他の誰も中身を書き換えられません。通すのは決まった verb の `token` と `approvals` だけです。最初に `cd /` するので、呼び出した人のディレクトリでコマンドが動いたり、そこから何かを拾ったりすることはありません。一般形は `runuser -u <service-user> -- anchorbolt-server <verb> ... --data <dir>` です。

つまり、設計上、**sudo を持たないエージェントは CLI から承認できません。** ログインシェルで動く AI エージェントは MCP 経由で再起動をキューに積めますが、承認はできません。承認するのは、sudo を持つ人間か、ダッシュボードの前にいる人間です。

**確認する：**

```bash
systemd-analyze security anchorbolt          # this unit: 1.5 "OK" on systemd 255
ps -o user= -p $(systemctl show -p MainPID --value anchorbolt)   # → anchorbolt
ls /var/lib/anchorbolt                       # as your login user → Permission denied
```

#### 1台のホストで serve を複数動かす（テナントごとのテンプレート）

1台のマシンでテナントごとに serve を1つずつ動かすには、テンプレートユニットを使います。`/etc/systemd/system/anchorbolt-serve@.service` として保存します：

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

テナントごとに env ファイルでポートと公開先の https URL を指定してから起動します：

```bash
sudo mkdir -p /etc/anchorbolt
printf '%s\n' 'AB_PORT=18101' 'AB_PUBLIC_URL=https://t1.example.com' | sudo tee /etc/anchorbolt/tenant-1.env
sudo systemctl daemon-reload
sudo systemctl enable --now anchorbolt-serve@1
```

- **`DynamicUser=yes` に `User=ab-t%i` を添える。** `DynamicUser=yes` だけだとユーザー名がテンプレート名から決まり、全インスタンスが同じ uid で動きます——同じ uid のプロセス同士はシグナルを送り合えます。テナントごとにユーザーを分ければ互いに手が届きません。
- **インスタンスごとの `StateDirectory`。** 各テナントのデータは `/var/lib/private/anchorbolt-<n>`（0700、`/var/lib/anchorbolt-<n>` のリンク経由）に置かれ、他のテナントからは届きません。
- **`MemoryHigh`／`MemoryMax` と `TasksMax`。** 1つのテナントがホスト全体を食い潰してはいけないからです。アイドルの serve は 10 MB を大きく下回りますが、ライブビューで 25〜35 MB 増え、それは返ってきません。128 MB ならその分の余裕があります。`--threads 4` の serve のスレッドは idle なら 10 本ほどですが、負荷がかかるとワーカーのプールが 4 × 4 + 32 = 48 本まで増え、待たせている control の poll（`--max-held-polls 32`）が1本ずつ足されて 80 本になります。`TasksMax=96` でプールと serve の他のスレッドの分を残します。venue が32台を超えるテナントもそのまま動きます（残りは3秒ごとに poll します）。もっと待たせるなら、`--max-held-polls` と `TasksMax` を同じ数だけ上げてください（serve が待たせるのは `TasksMax` に収まる数までです）。どれもホストに合わせて調整してください。

**トークンのコマンド：** `token` は、そのテナント自身の dynamic user として、transient unit で実行します：

```bash
sudo systemd-run --pipe --wait -q -p DynamicUser=yes -p User=ab-t1 \
    -p StateDirectory=anchorbolt-1 -p StateDirectoryMode=0700 -p UMask=0077 \
    /opt/anchorbolt/bin/anchorbolt-server token operator new alice --role admin --data /var/lib/anchorbolt-1
```

同じ名前の dynamic user はユニットをまたいで共有され、uid も同じになります。なので、インスタンスが動いていても止まっていてもこのまま使え、書かれたファイルは最初からそのテナントのものです。`StateDirectoryMode=0700` は外さないでください：これがないと、transient unit がディレクトリを systemd の既定の 0755 に戻してしまいます。代わりに root でテナントのディレクトリに `token` を実行してはいけません。そのディレクトリにはテナントの serve が書き込めます。serve が乗っ取られていれば、そこで作業する root のプロセスは、仕込まれた symlink で別の場所に誘導されかねません。

**確認する：**

```bash
ps -o user=,uid= -p $(systemctl show -p MainPID --value anchorbolt-serve@1)   # → ab-t1, a uid of its own
sudo ls -l /var/lib/private                  # one anchorbolt-<n> per tenant, drwx------
# tenant 2's user can't reach tenant 1's data → Permission denied
sudo systemd-run --pipe --wait -p DynamicUser=yes -p User=ab-t2 ls /var/lib/private/anchorbolt-1
systemctl show -p MemoryMax -p TasksMax anchorbolt-serve@1   # → 134217728, 96
```

**127.0.0.1 に bind し、前段にレスポンスをバッファしないリバースプロキシを置く：** 各インスタンスはループバックだけで待ち受け、プロキシが TLS を終端して、テナントのホスト名をそれぞれのポートに振り分けます。このプロキシは**レスポンスをバッファしてはいけません**：ライブビューなどのストリームは長いレスポンスで、バッファするプロキシは serve が送る速さで読み込み、遅いクライアントはそれをゆっくり吸い出します。差分はプロキシのメモリに溜まり続け、尽きたところで——1つのテナントの遅い viewer が、全テナントへの DoS になります。（serve は遅い reader に対してフレームを落としますが、それは reader が見えている場合だけで、バッファするプロキシはそれを隠してしまいます。）serve はストリームに `X-Accel-Buffering: no` を付けていて nginx はこれに従いますが、nginx では念のため明示し、制限も加えてください。リクエストは逆です：リクエストの body はプロキシにバッファさせ（nginx の既定）、リクエストが揃ってから serve に届くようにします。アドレスごとの接続数の上限は、普通のリクエストが使えるワーカーの数（`--threads 4` なら 48）より小さくしてください。待たせている control の poll も venue 1台につき1本に数えられるので、1つのアドレスの先に venue が多いときは `--threads` と上限を一緒に上げてください：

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

プロキシ自体にもメモリの上限を設けてください（nginx なら `nginx.service` の drop-in で `MemoryMax=`）。何かが溜まっても、再起動されるのがホストではなくプロキシで済みます。他のプロキシを使う場合は、頼る前にストリーミングのレスポンスをどう扱うかを確認してください。

すべてのフラグについては `anchorbolt --help`（サーバー側は `anchorbolt-server --help`）を実行してください。この裏側の設計については、[Architecture ドキュメント](ARCHITECTURE.ja.md)を読んでください。

---

## 11. 新しい venue のマシンをセットアップする

ここまでのステップは、アプリがすでに venue のマシンにある前提でした。まっさらな Linux マシン（Debian/Ubuntu）——新しいミニ PC、レンタルのマシンなど——なら、2つのコマンドでそこまで持っていけます。

**AnchorBolt をインストールする：**

```bash
curl -fsSL https://raw.githubusercontent.com/tettou771/anchorbolt/main/scripts/install.sh | bash

# curl が入っていないマシンでは wget でも同じです：
wget -qO- https://raw.githubusercontent.com/tettou771/anchorbolt/main/scripts/install.sh | bash
```

すべてホームディレクトリ内でソースからビルドされます：TrussC と `trusscli`（PATH 上にすでに `trusscli` があればスキップ）、そして AnchorBolt の venue 側のバイナリ `anchorbolt`（フリートサーバーの `anchorbolt-server` はビルドしません）を `~/.local/share/anchorbolt` に置き、`anchorbolt` と `trusscli` を `~/.local/bin` にリンクします。sudo は足りないシステムパッケージ（git、コンパイラ、`ssh-keygen`、TrussC の開発用ライブラリ）のインストールにだけ使われ、その前にスクリプトが確認を求めます。質問と sudo のパスワード入力はターミナルから読むので、上のようにパイプで渡す形でも使えます。すべての質問に yes で答えるには、`bash` の代わりに `bash -s -- -y` で実行します。

最後に、スクリプトを起動したシェルの `PATH` を確認します。そこに `~/.local/bin` が無ければ——ログイン時にそのディレクトリが無かったユーザー、たとえば作ったばかりのユーザー——そう表示し、`Next:` の行の先頭にそのシェル用の `export PATH="$HOME/.local/bin:$PATH"` を入れます。Ubuntu では、ディレクトリができていれば次のログインから `~/.profile` が `~/.local/bin` を PATH に加えます。ターミナルのウィンドウを新しく開くだけでは新しいログインになりません。

作ったばかりの Ubuntu ユーザーでは、最初にデスクトップにログインしたときに Ubuntu の Welcome ウィザードが出ます。展示の準備の前に一度最後まで進める（または閉じる）ようにしてください。そうしないと、最初の自動ログインでアプリの上に出てきます。

**Windows 10 / 11 の場合**（新規追加）は PowerShell で（起動に管理者権限は要りません）：

```powershell
irm https://raw.githubusercontent.com/tettou771/anchorbolt/main/scripts/install.ps1 | iex

# ダウンロードしたファイルから実行する場合（既定の実行ポリシーでは .ps1 が実行されないため）：
powershell -ExecutionPolicy Bypass -File install.ps1
```

手順は Linux と同じで、置き場所は `%USERPROFILE%\anchorbolt` です（`ANCHORBOLT_HOME` で別のフォルダーを指定できます。`C:\ab` のような短い ASCII のパスが確実です）。スクリプトは足りないもの——git、C++ ワークロード・CMake ツール・Windows SDK 入りの Visual Studio 2022 Build Tools（数 GB のインストール）、OpenSSH クライアント——を、実行する `winget` コマンドそのものと一緒に一覧表示し、一度だけ確認します。管理者権限が要るのはこれらのインストールだけで、それぞれに UAC プロンプトが出ます。C++ ワークロード入りの Visual Studio 2022 / 2026 がすでにあれば、それをそのまま使います。続いて `trusscli` と AnchorBolt をビルドし、2つのフォルダーを表示したうえでユーザーの `Path` に追加します。`irm` の行の前に `$env:ANCHORBOLT_YES = '1'` を実行しておくと、すべての質問に yes で答えます。

Windows 11 で Smart App Control がオンの場合、ビルドしたばかりの署名なしの `anchorbolt.exe` やアプリの実行ファイルが Windows にブロックされることがあります。インストーラーは最後にその状態を表示します。

**アプリをデプロイする：**

```bash
anchorbolt deploy git@github.com:you/myApp.git
```

アプリを `./myApp` にクローンし、プロジェクトが固定している TrussC のバージョンとアドオンを取得して、`trusscli build --release --yes` でビルドします——後でダッシュボードの **Update** ボタンが実行するのと同じビルドです（ステップ7）。`--ref <ref>` でブランチ・タグ・コミットをチェックアウトでき、`--no-build` ならクローンだけ行います。

SSH の URL の場合、`deploy` はこのマシン上にこのリポジトリ用の鍵ペアを作り、公開鍵を表示します。それをリポジトリの **Deploy key** として登録し（GitHub なら *Settings → Deploy keys → Add deploy key*、*Allow write access* はオフのまま）、Enter を押します。この鍵は読み取り専用で、このマシンだけのものです：リポジトリから削除すれば、このマシンだけが切り離され、他には影響しません。クローンはこの鍵を使い続けるよう設定されるので、リモートアップデートの pull もこの鍵で行われます。ターミナルが無い場合（スクリプトから実行した場合など）、`deploy` は鍵を表示して終了ステータス 2 で終わります——鍵を登録して、同じコマンドをもう一度実行してください。HTTPS の公開リポジトリなら鍵は要りません。

クローンの後で `deploy` が止まった場合（ビルドエラー、Ctrl+C など）は、原因を直して同じコマンドをもう一度実行します。既存のクローンで続きを行います：fetch し、fast-forward して、ビルドします。

Windows では、古い AnchorBolt が作ったクローンで、`git status` が ` M addons.make` だけを示したまま `cannot fast-forward the existing clone` で止まることがあります。古い trusscli がこのファイルを別の改行コードで書き直したためで、中身は同じです。クローンの中で `git checkout -- addons.make` を一度実行してから、`deploy` をもう一度実行してください。現在のバージョンではこの状態になりません。

**最後に2つの質問。** ビルドの後、`deploy` は次の2つを聞きます：

1. `Set up this Ubuntu machine for exhibition use? [y/n]` — GNOME の Ubuntu の場合のみ。yes なら `anchorbolt kiosk`（後述）を実行します。
2. `Start this app automatically at login? [y/n]` — その直前に、yes で書き込まれる内容（2つのファイルのパスと、その `Exec`、`ExecStart`、`WorkingDirectory` の行）が表示されます。yes なら登録します。後から見る・変える・削除するのは `anchorbolt setup-autostart`（後述）です。

どちらにもデフォルトはありません：Enter だけでは同じ質問がもう一度出ます。`--kiosk` / `--no-kiosk`（`--kiosk` は自動ログイン以外の全項目を聞かずに適用）と `--autostart` / `--no-autostart` で先に答えておくこともできます。ターミナルが無く、これらのフラグも無い場合、`deploy` は何も聞かず、何も変えず、後で実行するコマンドを表示します。どちらのコマンドも、いつでも単独で使えます。

**アプリのビルド対象を固定する。** 次の2つのファイルをアプリと一緒にコミットしておけば、どのマシンでも同じものがビルドされます：

- `.trussc-version` — TrussC のバージョンを書いた1行、例：`v0.9.2`
- `addons.make` — 1行に1アドオン。別リポジトリのアドオンは `owner/name@ref` と書きます

```
# addons.make
tcxOsc
someone/tcxSomething@v1.2.0
```

**起動する**には、ダッシュボードで発行したペアリングコード（ステップ8）を使います：

```bash
cd myApp && anchorbolt start --server https://ops.example.com --pair 483201
```

**ログイン時に起動する：`anchorbolt setup-autostart`。**

```bash
anchorbolt setup-autostart -p myApp          # 状態を表示して、何をするか聞く
anchorbolt setup-autostart status -p myApp   # 状態を表示するだけ
```

`-p` は `start -p` と同じものを受け付けます（デフォルトはカレントディレクトリ）。まず、このアプリの登録——ファイル、コマンドライン、作業ディレクトリ、`PATH`、`start` が読む config、動いているか——を表示し、何をするかを聞きます：登録、削除、ファイルの表示、終了。登録なら、書き込む内容を全部表示して、それでよいかを1回だけ聞きます。その `[y/n]` に yes と答えるまで、何も書き込みません。どの質問にもデフォルトは無く、Enter だけでは同じ質問がもう一度出ます。

登録するのは、このユーザーがデスクトップにログインしたときの `anchorbolt start -p <app>` です。サーバーの URL とトークンは手動でペアリングしたときに保存された ID から取られるので、先にペアリングしておきます。その場では**何も起動しません**：今回は手で起動してください。同じアプリに対する2つ目の `anchorbolt start` は起動を拒否する（終了ステータス 3）ので、ログイン時のエントリが手で起動したものと二重になることはありません。登録を削除しても、動いている `start` は止まりません。止めるコマンドを表示します。

他の OS にはまだ対応していません。Linux では、どのデスクトップでも同じ、2つで1組のファイルを書きます。root は不要です：

| ファイル | 役割 |
|---|---|
| `~/.config/autostart/<name>.desktop` | ログイン時にデスクトップが実行する。このログインのディスプレイの環境変数を systemd のユーザーマネージャーに渡し、ユニットを起動する |
| `~/.config/systemd/user/<name>.service` | systemd のユーザーユニット。`anchorbolt start -p <app>` を動かし、エラーで終了したら起動し直す |

ユニットはどの target にも enable しません。`systemctl --user is-enabled` は `static` と答えますが、起動するのはデスクトップのエントリなので、それで正しい状態です。2つのうち片方が無いと、`setup-autostart` は *half registered* と表示します。もう一度登録すればそろいます。

```bash
systemctl --user status anchorbolt-myApp-1a2b3c4d.service       # 動いているか
journalctl --user -u anchorbolt-myApp-1a2b3c4d.service          # start の出力
systemctl --user stop anchorbolt-myApp-1a2b3c4d.service         # 次のログインまで止める
```

エラーで終了した後——たとえばアップデート中でアプリのバイナリが無いとき——ユニットは最初は 5 秒待ち、待ち時間は 6 回の再起動で 5 分まで伸び（`RestartSec=5`、`RestartSteps=6`、`RestartMaxDelaySec=300`）、その後は 5 分ごとに試し続けて諦めません。原因が無くなればマシンはひとりでに戻ります。回数はログインのたびに数え直しです。`RestartSteps=` は systemd 254 以降が必要で（Ubuntu 24.04 は 255）、それより古い systemd ではユニットは 30 秒ごとに再試行します。

**ログアウトと、2つ目のログイン。** ログアウトすると `start` は終わり、アプリも一緒に終わります。`graphical-session.target` を止めるデスクトップ（GNOME、KDE Plasma）ではすぐに、それ以外では約 10 秒後、ユーザーマネージャーが終わる時です。後者では、そのユーザーの別のログイン（SSH）が残っているか、lingering が有効（`loginctl show-user $USER -p Linger`）だと、ログアウトの後も動き続けます。その間、アプリはディスプレイが無いまま何度も起動し直され、そのたびに `restart` イベントが出ます。次にデスクトップにログインするか、ユニットを止めるまで続きます。デスクトップにログインするたびに、エントリはユニットを *restart* します。残っていた `start` は、新しいログインのディスプレイで起動し直されます。

同じユーザーが2つ目のデスクトップにログインした時も、アプリは再起動してそちらに移ります。**2つ目のセッションが終わっても、ひとりでには戻りません**：次にデスクトップにログインするか、マシンをリブートするまで、`start` は無くなったディスプレイでアプリを起動しようとし続けます。ユーザーのために別のセッションを作るリモートデスクトップ（xrdp、x2go、仮想ディスプレイを使う一部の製品）も、このログインに当たります。今ある画面を映すだけの物は当たりません。戻すには、そのマシンでログインし直すか、アプリを出したいセッションのターミナルで次を実行します：

```bash
systemctl --user unset-environment DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_CURRENT_DESKTOP
systemctl --user import-environment DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_CURRENT_DESKTOP
systemctl --user restart anchorbolt-myApp-1a2b3c4d.service
```

この restart は、ビルド中のリモートアップデートも終わらせます。ビルドがバイナリに触っていれば、次の `start` が前のバイナリに戻します。アップデートはもう一度送る必要があります。

**1行足す必要があるデスクトップ。** このエントリが動くのは、デスクトップが `~/.config/autostart` のファイルを実行する所です：GNOME、KDE Plasma、Xfce、LXDE、Raspberry Pi OS は実行します。コンポジターだけの環境——sway と、Raspberry Pi OS 以外の labwc——は読みません。ふつうに登録してから、コンポジター自身の設定に起動の行を足します。ユニットの名前は `setup-autostart status` が表示します：

```bash
# sway：~/.config/sway/config（1行）
exec systemctl --user import-environment DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_CURRENT_DESKTOP && systemctl --user restart anchorbolt-myApp-1a2b3c4d.service

# labwc：~/.config/labwc/autostart（1行）
systemctl --user import-environment DISPLAY WAYLAND_DISPLAY XAUTHORITY XDG_CURRENT_DESKTOP; systemctl --user restart anchorbolt-myApp-1a2b3c4d.service
```

デスクトップが `~/.config/autostart` を読む所（自分でそう設定した sway や labwc も）では、この行を足さないでください。ログインのたびに、アプリが1回よけいに再起動します。

**systemd が無い時。** systemd で動いていない Linux では、デスクトップのエントリだけを書き、それが `anchorbolt start` を直接動かします。起動はログインごとに1回で、エラーの後に起動し直すものはありません。コマンドの画面にもそう出ます。

**以前のバージョンで登録した物。** 0.19.0 までは、次のどちらかを書いていました：`graphical-session.target` が起動するユニット（Raspberry Pi OS など、この target に達しないデスクトップがあります）か、`start` を直接動かすデスクトップのエントリ（エラーの後に起動し直されません）。どちらも今まで通りに動きます。`setup-autostart status` は *registered the old way* と表示し、このデスクトップで起動するかも、分かる時は表示します。`setup-autostart` は新しい形への置き換えを、書く物・disable する物・削除する物を見せてから聞きます。そこで yes と答えない限り置き換えません。`deploy --autostart` も置き換えません。

ファイルが手で編集されていたり、別の場所の `anchorbolt` を指していたりする時は、違う行ごとに、今の内容と新しく書く内容を並べて表示します。ユニットの `PATH`（登録した時のシェルの値）だけが違う時は、状態には違いとして出さず、登録し直す時に質問の前で表示します。見るのはこのコマンドが書いた物だけです：自分で用意した別の起動方法は、探しも変えもしません。`--token` と `--pair` の後の値と、`PATH` 以外の `Environment=` の値は `***` と表示します。ファイルをそのまま表示するのは「ファイルの表示」だけです。ユニットと、それに効いている drop-in のファイルを全部まとめて見るには `systemctl --user cat <unit>` を実行します。

ターミナルが無い時は、状態を表示し、何も書き込まずに終了ステータス 1 で終わります。質問なしで登録するには `anchorbolt deploy <repo-url> --autostart` でデプロイします：同じファイルを書きます。`systemctl --user` に問い合わせられなかったと表示された時は、そのユーザーのログインで `systemctl --user daemon-reload` を実行するか、マシンをリブートしてください。すでに動いているユーザーマネージャーには、古いユニットが読み込まれたままの事があります。削除は必ず確認するので、ターミナルが必要です。スクリプトから削除するには、`setup-autostart status` が表示するファイル名で、このコマンドと同じ事をします：

```bash
rm ~/.config/autostart/anchorbolt-myApp-1a2b3c4d.desktop
rm ~/.config/systemd/user/anchorbolt-myApp-1a2b3c4d.service
systemctl --user daemon-reload

# 以前のバージョンで登録したユニットは、rm の前に
systemctl --user disable anchorbolt-myApp-1a2b3c4d.service
```

以前のバージョンでは `anchorbolt autostart on|off|status` でした。その名前は今は新しい名前を案内して終了ステータス 1 で終わるだけなので、`autostart off` を実行するスクリプトではエントリが残ります。それで書いたエントリはそのまま使えます。

このエントリが動くのはログイン時で、電源投入時ではありません。ひとりでに立ち上がってほしいマシンでは、このユーザーの自動ログインも有効にします：`anchorbolt kiosk` の `autologin` 項目（後述）、または *設定 → システム → ユーザー → 自動ログイン*。`setup-autostart` は `/etc/gdm3/custom.conf` を読んで、すでに有効かどうかを表示します。

**デスクトップを展示用に整える：`anchorbolt kiosk`。** すべての項目を、その仕組みと一緒に一覧表示します——キーごとに、スキーマまたはファイル、今の値、変更後の値。例：

```
   4. Screen blanking, dimming and lock when idle  [not set]
      screen-blank: the screen stays on and unlocked however long nobody touches it
        org.gnome.desktop.session idle-delay:                  uint32 300 -> uint32 0
        org.gnome.settings-daemon.plugins.power idle-dim:      true -> false
        org.gnome.desktop.screensaver idle-activation-enabled: true -> false
        org.gnome.desktop.screensaver lock-enabled:            true -> false
```

そのうえで1回だけ聞きます：`Apply all [a] / choose one by one [c] / quit [q]`（デフォルトなし。`c` なら各項目をもう一度表示して `[Y/n]` で聞きます）。設定済みの項目はそう表示され、もう聞かれません。

設定が効くのはこれから起きることに対してです：すでに開いているソフトウェアの更新のウィンドウは開いたまま（手で閉じてください）、すでに消えた・ロックされた画面は誰かが起こす・ロックを解除するまでそのままです。この2項目を適用するとき、`kiosk` はそう表示します。

| キー | 何をするか | 設定 |
|---|---|---|
| `updates` | ソフトウェアの更新が自分から開いたり通知したりしなくなる（次のログインから） | このユーザーの `update-notifier` を隠す（`~/.config/autostart/update-notifier.desktop`、`Hidden=true`）、`com.ubuntu.update-notifier` の `no-show-notifications`・`regular-auto-launch-interval` |
| `release-upgrade` | 新しい Ubuntu リリースへのアップグレードを勧めなくなる（sudo が必要） | `/etc/update-manager/release-upgrades` の `Prompt=never` |
| `notifications` | 通知バナーを出さない。通知はトレイには溜まる | `org.gnome.desktop.notifications show-banners` |
| `screen-blank` | 放置しても画面が消えない・暗くならない・ロックされない | `org.gnome.desktop.session idle-delay`、`…power idle-dim`、`org.gnome.desktop.screensaver idle-activation-enabled`・`lock-enabled` |
| `suspend` | 放置してもサスペンドしない | `org.gnome.settings-daemon.plugins.power sleep-inactive-ac-type`・`sleep-inactive-battery-type` |
| `crash-dialog` | クラッシュ後の「問題が検出されました」ダイアログを出さない | `com.ubuntu.update-notifier show-apport-crashes` |
| `apport` | クラッシュしたプログラムを apport に渡さなくなり、`/var/crash` に新しいレポートができない。すぐに効く（sudo が必要） | `sudo systemctl disable --now apport.service`（止めると `apport --stop` が動き、`/proc/sys/kernel/core_pattern` を `core` にする）、`/etc/default/apport` の `enabled=0` |
| `not-responding` | 処理中のアプリに「応答していません」ダイアログを出さない（ハングはウォッチドッグが扱う） | `org.gnome.mutter check-alive-timeout` |
| `hot-corner` | 左上の角でアクティビティ画面が開かなくなる | `org.gnome.desktop.interface enable-hot-corners` |
| `autologin` | 電源を入れると、パスワードなしで今のユーザーのデスクトップが立ち上がる（sudo が必要。GDM のみ） | `/etc/gdm3/custom.conf` の `[daemon]` の `AutomaticLoginEnable=true`、`AutomaticLogin=<user>` |

**自動ログインだけは別に聞きます。** 「全部適用」にも `--yes` にも含まれません。a/c の手順の後で、`kiosk` はその2行を表示し、電源を入れた人は誰でもこのユーザーのデスクトップをパスワードなしで使えるようになることを示してから、デフォルトなしの `[y/n]` で聞きます。ターミナルが無い場合は、`--items autologin` と名指ししたときだけ適用されます。`/etc/gdm3/custom.conf` が無い（別のディスプレイマネージャー）場合は、使えない項目として表示されます。自動ログインでは、ログインパスワードで保護されたログインキーリングはロックされたままになるので、そこから保存済みの秘密情報を読むアプリは、画面上でそのパスワードを求めることがあります。

設定はユーザーごとで、実行したユーザーのものが変わります——展示画面にログインしているユーザーで実行してください。`/etc` 以下のファイルやシステムのサービスを変える項目は、選んだときだけ `sudo` を実行します。sudo が使えなければその項目はスキップされ、そう表示されます。`--yes` なら聞かずに `autologin` 以外の全項目を、`--items screen-blank,suspend` ならその項目だけを適用します。ターミナルが無い場合はどちらかが必要です。

変更する前に、元の値が state ディレクトリに記録されます（ファイルの場所は `anchorbolt where` が表示します）。`anchorbolt kiosk status` は項目と記録を表示し、`anchorbolt kiosk undo` は記録した値に、設定ごとに戻します。ファイルではそのキーの行だけを、元のとおり（コメントアウトされていた、行が無かった、も含めて）に戻すので、同じファイルへの他の編集は残ります——たとえば `/etc/gdm3/custom.conf` の自動ログインの隣の `WaylandEnable=false`。`kiosk` が設定した値ではなくなっている設定はそのままにして、今の値と一緒に表示し、記録に残します。`kiosk` を2回実行しても安全です：記録には最初の実行前の値が残ります。

**このマシンに AnchorBolt が置いたものを見る：** `anchorbolt where` は、このマシン上で書き込んだ場所をすべて一覧表示します——ペアリング済みの ID（トークンファイル）、ログディレクトリ、Deploy key、自動起動のエントリ、`kiosk` の記録、そしてサーバーなら serve のポインタ。

### レンタルしたマシンを返却する

1. AnchorBolt を止め、自動起動のエントリを削除し（`anchorbolt setup-autostart -p myApp` で `d`。自分で作った systemd のユニットがあればそれも）、アプリのフォルダを削除する。
2. `anchorbolt kiosk undo` でデスクトップの設定を元に戻す（`kiosk` で有効にした自動ログインもこれで無効になる。設定画面で有効にした場合は手で無効にする）。
3. リポジトリの設定から Deploy key を削除する。
4. ダッシュボード（歯車アイコン →**Apps** タブ → その行の revoke ボタン）、またはサーバー上で `anchorbolt-server token agent revoke <app-id>` を実行して、アプリのトークンを失効させる（ディスクが変更を確認しなかったために終了ステータス 1 で終わったら、もう一度実行する。そこで `no agent token registered for ...` と出れば、失効は済んでいる）。
5. `anchorbolt where` が表示する state ディレクトリ（デフォルトは `~/.local/state/anchorbolt`）を削除する。インストーラーを使った場合は、`~/.local/share/anchorbolt`、`~/.local/bin` 内の `anchorbolt` と `trusscli` のリンク、TrussC のキャッシュ `~/.trussc` と `~/.cache/trusscli` も削除する。最初の SSH クローンでリポジトリのホストが `~/.ssh/known_hosts` に追加されている点にも注意。 Windows では、インストーラーが置いたものは `%USERPROFILE%\anchorbolt`、ユーザーの `Path` に追加した2つのエントリー、`%USERPROFILE%\.trussc` です。

これらの手順で消えるのは、AnchorBolt と deploy が決まった場所に置いたものです。アプリが別の場所に書いたファイル、シェルの履歴、システムログは対象外です。完全に保証するには OS の再インストールが必要です。

---

## 12. Remote desktop の link と description

**Remote desktop。** venue のマシンに RustDesk、AnyDesk、TeamViewer、Chrome Remote Desktop のどれかが入っていれば、`anchorbolt start` が見つけて（起動時と10分ごと）、アプリの詳細ビューに **remote desktop** の欄を出します：ID と **Copy ID**、手元の client を開く button（`rustdesk://<ID>`、`anydesk:<ID>`、Chrome Remote Desktop の page）。TeamViewer は Windows、macOS、Linux 用の **Copy command** があり、手元のマシンで貼り付けて実行します（手元の TeamViewer が既定の folder に入っている事が前提です。違う場所なら path を直してください）。設定は要りません。ID、link、command が出るのは operator と admin だけで、viewer と share link には、どの tool が入っているかだけが見えます。AnchorBolt は tool に（command があれば tool 自身の command で）ID を聞くだけで、自分では設定を変えず、password は読まず送らず、link には ID しか入れません（聞かれた tool が自分の file に書くかどうかは tool しだいで、RustDesk は `start` を動かす user の `RustDesk.toml`（ID、password、key pair の入った file）に書く事があり、RustDesk を使った事のない user ならその file を作ります。`start` はその file を開きません）。ID が読めない（または形がおかしい）tool は「installed, ID unknown」と出て、link は出ません。理由は `start` の console とアプリのログの `remote desktop scan:` の行に出ます。

使う前に：

- **RustDesk の public server。** venue で server を設定していなければ、RustDesk は public server を使います。RustDesk は試験用と案内しているので、欄に「public server」と出します。展示では自前の server（`hbbs`/`hbbr`）を立てて venue に設定してください。
- **自前の server を使うなら、** *手元の* RustDesk の client にも同じ server を設定します（Settings → Network → ID server、Relay server、Key）。link には ID しか入らないので、手元の client は自分に設定された server で繋ぎます。自前の server では venue の `api-server` も設定してください。空か平文の `http://` なら欄に注意が出ます。
- **いつもと違って password を聞かれたら、繋がずに確かめる。** 普段は聞かれない password を聞かれたら、まず venue の人と ID を確かめてください。ID は変わる事があり（同じ disk image から作ったマシンは RustDesk の ID が変わる）、変わるたびにアプリの event 一覧に `remote-desktop` として残ります。

dashboard に ID と link を出したくなければ `anchorbolt-server serve --remote-desktop-links off`（既定は `on`）。

**Description。** アプリの詳細ビューに **description** が、wall には server 全体の1つ（「about this server」）があります。平文で2000文字まで。マシンの場所、venue の連絡先、使っている remote desktop の tool などを書きます。operator と admin が **Edit** で書き換えられ、そのアプリが見える人は全員（viewer と share link を含む）読めるので、**password は書かないでください**。viewer に見せたくない remote desktop の ID も書かないでください。変更は誰が変えたかと一緒に event 一覧に残ります。
