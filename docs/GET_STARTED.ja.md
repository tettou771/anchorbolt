# Get Started

[English](GET_STARTED.md) ・ [← README](../README.ja.md) ・ [Architecture →](ARCHITECTURE.ja.md)

このガイドは、30秒のローカルお試しから実運用デプロイまでを、一歩ずつ進めていきます。すべてのコマンドはコピー＆ペーストで実行でき、必要が満たされたところで止めて構いません。

- [1. ローカルで試す（30秒）](#1-ローカルで試す30秒)
- [2. ダッシュボードを足す](#2-ダッシュボードを足す)
- [3. 公開する前にダッシュボードに鍵をかける](#3-公開する前にダッシュボードに鍵をかける)
- [4. アプリをグループ化し、クライアントの表示範囲を絞る](#4-アプリをグループ化しクライアントの表示範囲を絞る)
- [5. 通知を受け取る（Slack、ntfy など）](#5-通知を受け取るslackntfy-など)
- [6. フリート全体の通知 — Notify タブ](#6-フリート全体の通知--notify-タブ)
- [7. トンネル越しのリモートコントロール](#7-トンネル越しのリモートコントロール)
- [8. 6桁のコードでアプリをペアリングする](#8-6桁のコードでアプリをペアリングする)
- [9. AI オペレーションと承認キュー](#9-ai-オペレーションと承認キュー)
- [10. サービスとして常駐させる](#10-サービスとして常駐させる)
- [11. 新しい会場マシンをセットアップする](#11-新しい会場マシンをセットアップする)
- [12. Remote desktop の link と description](#12-remote-desktop-の-link-と-description)

以降、`myApp` はあなたの TrussC アプリを指します——プロジェクトディレクトリ、`.app` バンドル、あるいは素のバイナリのいずれでも構いません。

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
anchorbolt-server serve --data ./anchorbolt-data
# → fleet server on http://localhost:54722
```

fleet への参加にはトークンが要ります——open mode は無いので、URL を知っているだけでは誰も入れません。このアプリ用に1つ発行します（id はここ＝サーバー側で決まります。アプリが自分で名乗ることはありません）：

```bash
anchorbolt-server token agent new osaka-entrance --data ./anchorbolt-data
# → tc-... が一度だけ表示される
```

そしてアプリをサーバーに向けます。トークンは一度渡せば、次回以降は再利用されます：

```bash
anchorbolt start -p myApp --server http://192.168.1.10:54722 --token tc-...
```

id はトークンから決まります——`--id` はありません。ターミナルでなら `--token` すら省けます：初回はトークンか6桁のペアリングコード（ステップ8）を尋ね、それを記憶するので、次回は `--server` だけで済みます。

両側で同じバージョンの AnchorBolt を動かしてください。開発中のワイヤーは proto 0 で、両者はバージョンが同じときだけつながります。別のバージョンの `serve` につないだ `start` は、そのことをログに1回出し（アプリの監視は続け、記録も手元に残します）、`serve` は両方のバージョンを書いた 400 を返します。番号とバージョンを持つプロトコルは後で決めます。

**http://localhost:54722/** を開くと、アプリがライブサムネイル付きでウォールに現れ、ハートビート、30秒ごとのサムネイル、ログを送信します。カードをクリックすると**詳細ビュー**が開きます：より大きなサムネイル、fps／メモリのグラフ、イベント履歴、検索可能なログパネル。

サーバーやネットワークが落ちている間も、会場のマシンはハートビート、イベント、サムネイルをすべて spool に残し、サーバーが戻ったら、起きた時刻を付けて送ります。上限は3日または 500 MB の小さいほうです（`--spool-keep <日数>`、`--spool-max-mb <MB>`。設定では `"spool": {"keepDays": 3, "maxMB": 500}`）。この時刻が正しいのは、会場のマシンの時計が合っている（NTP）場合です。時計が30秒以上ずれているマシンは、ダッシュボードにそう表示されます。

> **disk に書いてはいけないマシン。** 会場のマシンには、読み取り専用のシステムイメージで動き、書き込みがすべて RAM に行き、毎晩電源を切って止めるものがあります。そこではログファイルや spool が少しずつ RAM を埋めていきます。そういうマシンは `--no-disk`（設定ファイルでは `"noDisk": true`）で起動します。会場側はログファイルも push cursor も spool も書きません。アプリの出力（stdout／stderr から受け取ります。アプリにはログファイルを渡しません）、スーパーバイザーログ、記録はメモリに置き、上限は `--spool-max-mb`（このモードのデフォルトは 32 MB。超えたら古いものから捨て、そのことをログに出します）で、サーバーに送ります。短い断ならこれまでどおり後から届きます。**電源が切れた時点でサーバーに届いていないものは失われます**——これがトレードオフです。`--log-dir`／`--log-keep` と一緒には使えません（起動時にそう言って止まります）。サーバーなしなら、ログは stdout に出るだけです。それでも起動時に1回だけ書く小さなファイルは [アーキテクチャ](ARCHITECTURE.ja.md#no-disk-モード) に一覧があります。

![アプリが1つだけのウォール](images/wall-single.png)

![詳細ビュー — グラフとログ](images/detail.png)

> **画面の画像について。** 画面の読み取りは、サムネイルを撮るときや誰かが見るとき（ライブビュー、**Screenshot** ボタン、AI によるスクリーンショット取得）に、アプリの1フレームぶんのコストになることがあります。それが気になるインスタレーションでは、自動送信の間隔を延ばしてください——`--thumb-interval 3600`（1時間に1回）がおすすめです——または `0` にすればタイマーでは一切送りません。どちらの場合も、見たいときにはウォールから見に行けます。
>
> 画像をまったく送ってはいけないインスタレーションは `--no-screenshots`（設定ファイルでは `"noScreenshots": true`）で起動します。会場側はサムネイルもステータス画像も送らず、サーバーからのライブビューとスクリーンショット系のツール呼び出しをすべて断ります。ダッシュボードはカードに「sends no images」と表示し、Live／Screenshot ボタンを出しません。ヘルス、ログ、グラフ、通知、再起動、アップデートはそのまま動きます。
>
> **複数の OS ユーザーで使う会場 PC。** アプリの MCP サーバーは 127.0.0.1 だけで待ち受けますが、そのマシンのどのプロセスからも話しかけられます。`--mcp-token`（設定ファイルでは `"mcpToken": true`）は、起動のたびにアプリへランダムな token を渡し、別の OS ユーザーのプロセスを締め出します（同じユーザーのプロセスは防げません）。`TRUSSC_MCP_TOKEN` に対応した TrussC でビルドしたアプリが必要です。オンのときに手でつなぐ方法は [アーキテクチャ](ARCHITECTURE.ja.md#アプリの-mcp-token--mcp-token) にあります。

---

## 3. 公開する前にダッシュボードに鍵をかける

会場側はすでにロックされています：fleet にはトークンが要る（ステップ2）ので、トークン無しに偽のデータを POST したり接続したりはできません。もう一方の扉が**ダッシュボード**です——オペレーターが1人も登録されていないと開放状態で、AI エンドポイントも同様、つまり URL を知っている人なら誰でも全アプリを閲覧・再起動できてしまいます。インターネットに公開する前に、まず自分用の admin を作成しましょう：

```bash
# on the server
anchorbolt-server token operator new toru --role admin --data ./anchorbolt-data
# → op-... が一度だけ表示される。ダッシュボードのログインに貼り付ける。
```

これ以降、ダッシュボードはログインを求めます。その `op-...` トークン（または6桁のログインコード——ステップ8を参照）を貼り付ければログインできます。

![ログイン画面](images/login.png)

ロールは3種類：**viewer**（読み取り専用）、**operator**（＋再起動／アップデート／コントロール）、そして **admin**（＋設定ページのすべて）。いずれも歯車アイコン →**Operators** タブから管理できます。live view はコントロールとセットなので operator 以上だけが使えます。viewer と share link はサムネイル、スクリーンショット、履歴までです。

![設定 — Operators タブ](images/settings-operators.png)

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

会場マシン上のアプリの設定ファイルに `notify` 配列を追加します。プリセットがテンプレートを埋めてくれます：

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

Webhook の URL は秘密情報なので、gitignore したファイル（`urlFile`）か環境変数（`urlEnv`）に保管し、コミットされうる設定にインラインで書かないでください。`uptime-kuma` は特別なプリセットで、*正常な間だけ ping を送る*ため、無音になったときに Kuma が知らせてくれます。

アプリは、たった1行で自前のアラートを上げられます——センサーが抜けた、ヘルプボタンが押された、など：

```cpp
mcp::alert("IR camera disconnected!");
```

このメッセージは同じ通知先と、ダッシュボードのイベント一覧の両方へ流れます。

---

## 6. フリート全体の通知 — Notify タブ

ステップ5では、1台のマシンに通知を設定しました。サーバー側でフリート全体の通知を設定することもできます：歯車アイコン →**Notify** タブを開いてください。ここで追加した通知先はサーバーの `config/notify.json` に保存され、すべてのアプリに対して発火します——マシンごとに設定を同期して回る必要はありません。

プリセットは同じものが使えます——**slack**、**discord**、**ntfy**、**uptime-kuma**——それに加えて **generic** があり、これを選ぶと `{{app}}`、`{{event}}`、`{{msg}}`、`{{time}}` のプレースホルダを持つ JSON ボディテンプレートが現れるので、他のどんなサービスにも対応できます。各エントリには2つのフィルタがあります：

- **events** — `restart`、`up`、`down`、`update`、`stop`、`alert` のうちどれを送るか。さらに、サーバーだけが生成できる3つがあります：`approval`（キューに入った AI のアクション——ステップ9）、そして `offline` / `online`——会場のマシンから何も届かなくなった／また届き始めたことにサーバーが気づいたイベントです（`--offline-after`、デフォルト60秒）。この最後のペアは、死んだマシンが自分では報告できない唯一のものです。接続が切れていた後に遅れて届いたイベントは、起きてから `--notify-within`（デフォルト600秒）以内のものだけを1件ずつ通知します。それより古いものは保存だけして、件数をまとめた通知を1通送ります。
- **scope** — グループ名または `app:<id>` エントリ。空欄はすべてのアプリを意味します。`app:<id>` を1つだけ指定したエントリは、そのアプリのマシン側に同じ通知を設定したのと同じように振る舞います。

すべての行に **Test** ボタンがあり、押すと即座に Webhook を発火して成功／失敗を報告します——URL のタイポを見つけるために本物のクラッシュを待つ必要はありません。「How to get a webhook URL」のリンクは `/help/notify` を開き、サービスごとに3ステップの手順を案内します。

---

## 7. トンネル越しのリモートコントロール

どこからでもアプリに到達できるようにするには、`serve` をリバースプロキシか Cloudflare トンネルの背後に置きます。ダッシュボードも、会場からの送信も、インタラクティブな機能（Restart／Update ボタン、ライブビュー、リモートコントロール）も、すべて1つのポート（54722）の素の HTTP なので、ルートは1本で足ります。

**cloudflared ingress**：

```yaml
ingress:
  - hostname: ops.example.com
    service: http://localhost:54722
```

**会場側** — 追加は何も要りません：

```bash
anchorbolt start -p myApp --server https://ops.example.com
```

会場は記録を送るのと同じ URL でコマンドを取りに行くので、記録がサーバーに届く経路（`https_proxy` のプロキシも含む）ならコマンドも届きます。（0.10.0 より前は、コマンドは `/ws` のルートの先にあるポート 54723 の別の WebSocket ハブを使っていました。0.10.0 のサーバーにはハブが無いので、そのルートは消して構いません。）

これで詳細ビューに **Live** ボタンが現れます。クリックすると画面を見られ、**control** をオンにすればアプリを操作できます——クリック、ドラッグ、キー入力がそのままアプリへ届きます。（`--no-screenshots` で起動したアプリには出ません。ステップ2を参照。live はコントロールとセットなので operator 以上だけで、viewer と share link には出ません。）

![リモートコントロール付きのライブビュー](images/live.png)

live の bar の **Speed / Balanced / Detail** で、回線が遅い時に何を先に諦めるかを選べます。Speed は fps を保ち（30 fps まで、幅は1280 px まで）、Balanced（既定）は幅を保ち（1920 px まで、fps は10まで下げる）、Detail は app の window をそのままの大きさで、回線が運べるだけの fps で送ります。mode は app ごとに1つで、見ている全員に同じです。最後に選んだ人が勝ち、bar に選んだ人が出ます。帯域を守るため、dashboard の上で5分操作が無ければ live は止まります（「Paused ... Click to resume.」）。

> live の serve の flag：`serve --live-max-width <px>`（320〜3840、既定1920）は frame の幅の上限。Detail はここで指定した幅だけを守ります。`serve --live-idle-minutes <n>`（1〜60、既定5）は止まるまでの時間。

リモートコントロールに必要なのは、operator ロール（サーバー側）と、アプリが `mcp::setToolLevel(mcp::ToolLevel::Control)` でオプトインしていること——これがゲートのすべてで、会場側フラグは不要です。control トグルはアプリが入力ツールを出しているときだけ現れます。監視だけなら HTTP のルートだけで足ります。

> リモートアップデートはデフォルトで operator に許可されています——詳細ビューの **Update** ボタンが、アプリを動かしたまま会場マシン上で `git pull` ＋リビルドを実行し、成功したときだけ切り替えます。絶対に遠隔更新されたくないアプリは `--deny-update` でオプトアウトします。
>
> **Reboot machine** は会場マシンそのものを再起動します（Linux：`systemctl reboot`。Windows と macOS はまだ対応していません）。会場側は、そのアプリに autostart が設定されているとき（`anchorbolt autostart on`）だけ実行します——アプリが自力で戻ってこられるようにするためで、設定がなければ理由を返して断ります。先にアプリを止めてからマシンを再起動し、再起動コマンドが失敗したら（権限がないなど）失敗内容を表示してアプリを起動し直します。アプリごとに `--deny-reboot` でオプトアウトできます。
>
> 会場側はリモートの **Restart** を60秒に1回までしか受け付けません。ダブルクリックしてもアプリの再起動は1回です。クラッシュやハングによる自前の再起動は制限されません。
>
> サーバーから送るコマンドを絞ることもできます：`serve --allow-commands restart` なら再起動だけを送り、ライブビューは出しません（共用ホスティング上のサーバーなど）。グループは `restart`、`live`、`update`（アップデートとロールバック）、`call`（アプリ自身のツール。ツールコンソールとリモートコントロールを含む）、`reboot` で、デフォルトはすべてです。ダッシュボードはそれ以外を表示せず、それ以外のコマンドは会場に届く前にサーバーが断ります。

---

## 8. 6桁のコードでアプリをペアリングする

`tc-...` の文字列を会場のマシンへコピーするのは間違いのもとです。代わりに、設定ページ（**Apps** タブ →*Pairing code*）で**ペアリングコード**を発行し、その6桁を現地にいる人へ読み上げます：

```bash
anchorbolt start -p myApp --server https://ops.example.com --pair 483201
```

このコード（有効期限10分、使い切り）はアプリの本物のトークンと引き換えられ、そのトークンはマシン上に非公開で保存されます——だから次回以降の実行では `--pair` も `--token` も要りません。ターミナルでなら `--pair` すら省けます：`--server` だけで起動すると AnchorBolt がコードを尋ねてきます。同じ仕組みが**ログインコード**にもなります：オペレーター用に1つ発行すれば、長いトークンを貼り付ける代わりに、6桁を入力するだけでサインインできます。

---

## 9. AI オペレーションと承認キュー

サーバー自体が MCP エンドポイントなので、AI アシスタントにフリートの運用を任せられます——昨夜のログを検索し、スクリーンショットを取得し、ヘルス履歴を確認する、など：

```bash
claude mcp add --transport http anchorbolt https://ops.example.com/mcp \
    --header "Authorization: Bearer op-..."
```

読み取りツールは直接実行されます。**変更を伴う呼び出し**——`restart_app`、`reboot_machine`、および `tc_get_*` 以外への `app_call`——はそうではなく、人間の承認を待つキューに入ります。承認／拒否は、ダッシュボードのヘッダーに現れる黄色い **`approvals N`** カプセルから、あるいはサーバーマシン上で行えます：

```bash
anchorbolt-server approvals list
anchorbolt-server approvals approve 3f      # id は一意なプレフィックスで十分
anchorbolt-server approvals deny            # pending が1件だけなら id は省略可能
```

`--data` は不要です——CLI が実行中の serve のデータディレクトリを自分で見つけます。pending のエントリは `--approval-ttl`（デフォルト 900 秒）を過ぎると失効します。待ち時間が割に合わない信頼できる LAN では、`serve --auto-approve` で従来の直接実行に戻せます。

---

## 10. サービスとして常駐させる

恒久的なインストールでは、すべてを設定ファイルにまとめ、OS に起動させます。`anchorbolt start --generate-config` でコメント付きのテンプレートを出力できます。`anchorbolt.json` の隣で `anchorbolt start` を実行すると、自動でそれを読み込みます：

```jsonc
{
  "app": "./bin/myApp.app/Contents/MacOS/myApp",
  "args": ["--fullscreen"],
  "server": "https://ops.example.com",
  "tokenFile": "osaka.token",
  "watchdogTimeout": 10,
  "notify": [ { "preset": "slack", "urlFile": "slack.url" } ]
}
```

`id` キーはありません——id はトークンから決まります。`tokenFile` は `tc-...` トークンを収めた gitignore 済みファイルを指します。あるいは一度ペアリング（ステップ8）すれば省略できます。

ログはデフォルトでプラットフォーム慣例の場所に出力されます（macOS では `~/Library/Logs/anchorbolt/<id>/`、Linux では `$XDG_STATE_HOME/anchorbolt/<id>/`、Windows では `%LOCALAPPDATA%\anchorbolt\<id>\`）——これは launchd/systemd 下で作業ディレクトリが `/` になっても問題ありません。`anchorbolt start` を launchd の plist か systemd のユニットで包めば完成です。AnchorBolt がアプリの面倒を見て、launchd/systemd が AnchorBolt の面倒を見ます。Linux のデスクトップなら、`anchorbolt autostart on` がそのユニットを書いてくれます（ステップ11）。

すべてのフラグについては `anchorbolt --help`（サーバー側は `anchorbolt-server --help`）を実行してください。この裏側の設計については、[Architecture ドキュメント](ARCHITECTURE.ja.md)を読んでください。

---

## 11. 新しい会場マシンをセットアップする

ここまでのステップは、アプリがすでに会場マシンにある前提でした。まっさらな Linux マシン（Debian/Ubuntu）——新しいミニ PC、レンタルのマシンなど——なら、2つのコマンドでそこまで持っていけます。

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
2. `Start this app automatically at login? [y/n]` — その直前に、yes で書き込まれる内容（ユニットファイルのパス、その `ExecStart` と `WorkingDirectory` の行）が表示されます。yes なら `anchorbolt autostart on`（後述）を実行します。

どちらにもデフォルトはありません：Enter だけでは同じ質問がもう一度出ます。`--kiosk` / `--no-kiosk`（`--kiosk` は自動ログイン以外の全項目を聞かずに適用）と `--autostart` / `--no-autostart` で先に答えておくこともできます。ターミナルが無く、これらのフラグも無い場合、`deploy` は何も聞かず、何も変えず、後で実行するコマンドを表示します。どちらのコマンドも、いつでも単独で使えます。

**アプリのビルド対象を固定する。** 次の2つのファイルをアプリと一緒にコミットしておけば、どのマシンでも同じものがビルドされます：

- `.trussc-version` — TrussC のバージョンを書いた1行、例：`v0.9.1`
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

**ログイン時に起動する：`anchorbolt autostart`。**

```bash
anchorbolt autostart on -p myApp       # 登録
anchorbolt autostart status -p myApp   # 登録内容と動いているかを表示
anchorbolt autostart off -p myApp      # 削除
```

`-p` は `start -p` と同じものを受け付けます（デフォルトはカレントディレクトリ）。`on` はまず書き込む内容——ファイルのパス、コマンドライン、作業ディレクトリ——を表示し、このユーザーがデスクトップにログインしたときに `anchorbolt start -p <app>` が動くよう登録します。サーバーの URL とトークンは手動でペアリングしたときに保存された ID から取られるので、先にペアリングしておきます。`on` はその場では**何も起動しません**：今回は手で起動してください。同じアプリに対する2つ目の `anchorbolt start` は起動を拒否する（終了ステータス 3）ので、ログイン時のエントリが手で起動したものと二重になることはありません。

Linux では、エントリは systemd のユーザーユニット（`~/.config/systemd/user/`）で、グラフィカルセッションと一緒に起動し、AnchorBolt がエラーで終了すれば再起動します——たとえばアップデート中でアプリのバイナリが無いとき。最初は 5 秒待ち、待ち時間は 6 回の再起動で 5 分まで伸び（`RestartSec=5`、`RestartSteps=6`、`RestartMaxDelaySec=300`）、その後は 5 分ごとに試し続けて諦めません。原因が無くなればマシンはひとりでに戻ります。回数はログインのたびに数え直しです。`RestartSteps=` は systemd 254 以降が必要で（Ubuntu 24.04 は 255）、それより古い systemd ではユニットは 30 秒ごとに再試行します。`on` は書き込むポリシーを表示します。systemd のユーザーセッションに接続できない場合や `--desktop-file` を付けた場合は、代わりに `~/.config/autostart/` の自動起動エントリになります。root は不要です。他の OS にはまだ対応していません。

このエントリが動くのはログイン時で、電源投入時ではありません。ひとりでに立ち上がってほしいマシンでは、このユーザーの自動ログインも有効にします：`anchorbolt kiosk` の `autologin` 項目（後述）、または *設定 → システム → ユーザー → 自動ログイン*。`on` は `/etc/gdm3/custom.conf` を読んで、すでに有効かどうかを表示します。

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

1. AnchorBolt を止め、自動起動のエントリを削除し（`anchorbolt autostart off -p myApp`。自分で作った systemd のユニットがあればそれも）、アプリのフォルダを削除する。
2. `anchorbolt kiosk undo` でデスクトップの設定を元に戻す（`kiosk` で有効にした自動ログインもこれで無効になる。設定画面で有効にした場合は手で無効にする）。
3. リポジトリの設定から Deploy key を削除する。
4. ダッシュボード（歯車アイコン →**Apps** タブ → その行の revoke ボタン）、またはサーバー上で `anchorbolt-server token agent revoke <app-id>` を実行して、アプリのトークンを失効させる。
5. `anchorbolt where` が表示する state ディレクトリ（デフォルトは `~/.local/state/anchorbolt`）を削除する。インストーラーを使った場合は、`~/.local/share/anchorbolt`、`~/.local/bin` 内の `anchorbolt` と `trusscli` のリンク、TrussC のキャッシュ `~/.trussc` と `~/.cache/trusscli` も削除する。最初の SSH クローンでリポジトリのホストが `~/.ssh/known_hosts` に追加されている点にも注意。 Windows では、インストーラーが置いたものは `%USERPROFILE%\anchorbolt`、ユーザーの `Path` に追加した2つのエントリー、`%USERPROFILE%\.trussc` です。

これらの手順で消えるのは、AnchorBolt と deploy が決まった場所に置いたものです。アプリが別の場所に書いたファイル、シェルの履歴、システムログは対象外です。完全に保証するには OS の再インストールが必要です。

---

## 12. Remote desktop の link と description

**Remote desktop。** venue のマシンに RustDesk、AnyDesk、TeamViewer、Chrome Remote Desktop のどれかが入っていれば、`anchorbolt start` が見つけて（起動時と10分ごと）、アプリの詳細ビューに **remote desktop** の欄を出します：ID と **Copy ID**、手元の client を開く button（`rustdesk://<ID>`、`anydesk:<ID>`、Chrome Remote Desktop の page）。TeamViewer は **Copy command** で `TeamViewer -i <ID>` を copy できます。設定は要りません。AnchorBolt は ID を読むだけで、tool の設定は変えず、password は読まず送らず、link には ID しか入れません。ID が読めない（または形がおかしい）tool は「installed, ID unknown」と出て、link は出ません。

使う前に：

- **RustDesk の public server。** venue で server を設定していなければ、RustDesk は public server を使います。RustDesk は試験用と案内しているので、欄に「public server」と出します。展示では自前の server（`hbbs`/`hbbr`）を立てて venue に設定してください。
- **自前の server を使うなら、** *手元の* RustDesk の client にも同じ server を設定します（Settings → Network → ID server、Relay server、Key）。link には ID しか入らないので、手元の client は自分に設定された server で繋ぎます。自前の server では venue の `api-server` も設定してください。空か平文の `http://` なら欄に注意が出ます。
- **いつもと違って password を聞かれたら、繋がずに確かめる。** 普段は聞かれない password を聞かれたら、まず venue の人と ID を確かめてください。ID は変わる事があり（同じ disk image から作ったマシンは RustDesk の ID が変わる）、変わるたびにアプリの event 一覧に `remote-desktop` として残ります。

dashboard に ID と link を出したくなければ `anchorbolt-server serve --remote-desktop-links off`（既定は `on`）。

**Description。** アプリの詳細ビューに **description** が、wall には server 全体の1つ（「about this server」）があります。平文で2000文字まで。マシンの場所、venue の連絡先、使っている remote desktop の tool などを書きます。operator と admin が **Edit** で書き換えられ、そのアプリが見える人は全員（viewer と share link を含む）読めるので、**password は書かないでください**。変更は誰が変えたかと一緒に event 一覧に残ります。
