# AnchorBolt

**どこか別の場所で動かしっぱなしのアプリを、しっかり見守る。**

[English](README.md) ・ [Get started](docs/GET_STARTED.ja.md) ・ [Architecture](docs/ARCHITECTURE.ja.md) ・ [App protocol](docs/APP_PROTOCOL.ja.md)

![フリートのウォール — すべてのアプリをひと目で](docs/images/wall.png)

## なぜ必要か

アートインスタレーション、美術館の展示、イベントブースのためにアプリを作った——そして今それは、別の建物、別の街のマシンで、何週間も無人のまま動き続けている。そんなある日、深夜2時にクラッシュする。あるいは静かにハングする。あるいはクライアントから変更を頼まれるが、現地まで足を運ぶのは気が進まない。よくある対処法といえば、シェルスクリプトの寄せ集めと cron ジョブ、そして「念のため」に誰かがスマホのカメラを画面に向けること、くらいのものです。

**AnchorBolt は、そうしたインスタレーションのための運用レイヤーです。** venue のマシン上であなたのアプリを見守り——死んだりハングしたら再起動し、ログを収集し、ライブサムネイルを手元へ送り返します。だから、自分のデスクからすべてのアプリをひと目で確認できます。人の手が必要になったときには、再起動やアップデート、さらにはブラウザからアプリを遠隔操作することもできます。レベル 0–2（終了時の再起動、ログ収集・ローテーション、supervisor イベント、health）には、アプリ側のコード変更は**一切不要**です（TrussC ≥ 0.8 では supervisor が `TRUSSC_MCP_PORT` を渡すと、アプリはループバック限定の health 専用エンドポイントで health に応答します。[TrussC-org/TrussC#242](https://github.com/TrussC-org/TrussC/issues/242) の最終追記を参照）。スクリーンショット以上（レベル 3 以上）には、`setup()` に **1行** `mcp::setToolLevel(mcp::ToolLevel::ReadOnly);` を追加します。遠隔入力にはアプリが Control を許可する必要があります。

[TrussC](https://github.com/TrussC-org/TrussC) アプリ向けに作られており（ヘルスチェックとスクリーンショットに TrussC の MCP エンドポイントを使います）、監視・ログ収集・通知の部分は、あなたが起動できるどんなプログラムに対しても機能します。

## できること

- **自動再起動** — アプリを2通りの方法で監視し（終了した／無反応になった）、復帰させます。終了の監視にはアプリ側のコードは不要で、ハング監視は最初の healthy な MCP 応答後に有効になります。
- **ウォール** — すべてのアプリのライブサムネイルを1つのブラウザページに集約。緑／赤でひと目で状態がわかり、タブごとにグループ化されます。
- **ログを、常に** — アプリのログをローカルで収集し、サーバーへ送ります。数時間のネットワーク断も乗り越え、中断したところから再接続します。
- **通知** — 意味のあるときだけ：クラッシュ、ハング、アプリが上げたアラート、そして*正常終了の予告なしに*沈黙したマシンが、Slack / Discord / ntfy / Uptime Kuma に届いたり、ウォール上に赤いバッジとして表示されたりします（計画的なシャットダウンは通知を騒がせません）。
- **リモートアップデート** — ボタンを押すだけで、venue のマシン上で `git pull` ＋リビルドを実行します。ビルドの間はアプリを止め、終わるとまた起動します。ビルドが失敗するか、新しいバイナリが起動しなければ、前のバイナリに戻ります。
- **ライブビュー ＋ リモートコントロール** — アプリの画面をライブで見られ、許可すればブラウザからクリックやキー入力もできます。
- **グラフとステータス** — fps、CPU、メモリ（アプリ自身のものとマシン全体のもの）、そしてアプリが公開することを選んだ任意の数値／画像を、時系列でプロットします。
- **AI 向け** — サーバー自体が MCP エンドポイントなので、アシスタントが昨夜のログを検索し、スクリーンショットを取得し、（人間の承認を経て）アプリを再起動できます。
- **アクセス制御** — ロール付きのオペレーターログイン、クライアントごとの表示範囲スコープ、そして長い秘密文字列を持ち回らずに済む6桁コード。

## 1つのツール、2つの役割

AnchorBolt は 1 つのリポジトリから 2 つのバイナリをビルドします。**venue のマシン**ではスーパーバイザーの `anchorbolt` を、**あなたのサーバー**ではフリートダッシュボードの `anchorbolt-server` を動かします。プロトコルの両端は同じコードベースに含まれています。両者は、共通の[プロトコルの番号](docs/PROTOCOL.ja.md#protocol-の番号)を話せればつながります。AnchorBolt のバージョンは違ってもかまいません。どちらのバイナリも相手側のコマンドは受け付けず、正しいほうの名前を表示します。

```bash
# on the venue machine — supervise the app, phone home
anchorbolt start -p myApp --server https://ops.example.com

# on your server — the dashboard everyone looks at
anchorbolt-server token operator new toru --role admin --data ./anchorbolt-data
anchorbolt-server serve

# on a fresh venue machine — clone + build the app from its repository
anchorbolt deploy git@github.com:you/myApp.git
anchorbolt where     # what AnchorBolt keeps on this machine
```

ローカルの自動再起動だけで十分なアプリは、`--server` をまるごと省略できます——スーパーバイザーは単体でも問題なく動きます。

![アプリをクリックすると詳細ビューが開く：ライブサムネイル、グラフ、イベント、ログ](docs/images/detail.png)

## はじめる

[Get Started ガイド](docs/GET_STARTED.ja.md) は、30秒のローカルお試しから、Cloudflare トンネルの背後での実運用デプロイまでを案内します——アプリのグループ化、Slack の連携、クライアントへの読み取り専用ログインの付与、リモートコントロールの有効化。どのステップもコピー＆ペーストで進められます。

```bash
# the 30-second taste (two terminals on one machine)
anchorbolt-server token operator new me --role admin --data ./anchorbolt-data
anchorbolt-server serve --data ./anchorbolt-data  # open http://localhost:54722/
anchorbolt start -p myApp --server http://localhost:54722
```

最初のコマンドで、オペレーターのトークンが一度だけ表示されます。ページに貼り付けてください。1台のマシンでサインインなしに試すときは、このコマンドを省いて `anchorbolt-server serve --open --bind 127.0.0.1` で起動します（`--open` では、オペレーターが未登録の間、ポートに接続できる人は全員 admin です）。

## どう作られているか

[Architecture ドキュメント](docs/ARCHITECTURE.ja.md) では設計を解説します：2層のスーパービジョンモデル、DB を使わないファイルストレージ、オフラインに強いログ配送カーソル、2種類のトークン、HTTP のコマンドチャンネル、フリート MCP、そしてそれぞれの選択の理由（なぜ `trusscli` と分離しているのか、なぜデータベースではなくファイルなのか、なぜ外部のログインサービスを使わないのか）。

## ステータス

**macOS と Linux** での実運用に必要な機能は揃っています。venue 側のスーパーバイザーは **Windows** 向けにもビルドできます（実機での検証は進行中）。まだ若く、速いペースで進化しているツールです——CLI とダッシュボードはデプロイできる程度に安定しており、最近の追加（AI 主導の変更に対する承認キュー、フリート全体の通知、共有可能な閲覧専用 URL）もすべて追加的なレイヤーとして実装されました。

意図的に **`trusscli` とは別のツール**にしています：開発 CLI はプロジェクトをビルドし、AnchorBolt は本番でそれらを見守ります。確定した設計の全体像は TrussC の ROADMAP（kiosk / fleet の項目）を参照してください。

## ビルド

標準的な TrussC プロジェクトです。`tc_get_health` / `tc_get_screenshot` / `TRUSSC_LOG_FILE` を備えた TrussC core（v0.7.0 以降）が必要です。

リポジトリには TrussC のプロジェクトが 2 つあり、別々にビルドします：

| プロジェクト | バイナリ | コマンド |
|---|---|---|
| `venue/` | `venue/bin/anchorbolt` | `start`、`send-message`、`deploy`、`setup-autostart`、`kiosk`、`where` |
| `server/` | `server/bin/anchorbolt-server` | `serve`、`token`、`approvals`、`where` |

```bash
cd venue                # or: cd server
trusscli update         # regenerate CMakeLists/CMakePresets (they are gitignored)
trusscli build
```

どちらも `common/`（共通のソースと、各プロジェクトの `local.cmake` が読み込む `anchorbolt.cmake`：共通のソース、E2E の暗号ライブラリ、Windows のコンソールサブシステム）と `third_party/` を使います。venue 用のインストーラー（`scripts/install.sh`、`scripts/install.ps1`）がビルドするのは `venue/` だけです。

## ライセンス

MIT License です（[LICENSE](LICENSE)）。第三者のコードはそれぞれのライセンスに従います：`third_party/*` と、`server/dashboard/noble-pqc.js` の先頭にあります。
