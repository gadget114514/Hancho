---
name: hancho
description: Hancho（hancho-cli.exe / MCP）は supervisor LLM と worker CLI の間に立つ班長です。タスクの作成と direction／カードへの分割、長時間・大量出力のコマンドの委譲、worker LLM への1件の依頼、依存・リトライ付きのジョブ登録、結果による分岐（ビヘイビアツリー、複数 BT のまとめ待ち）、ジョブ／ログ／triage／メモリ／使用量の確認に使います。作業を投入する前にこのスキルを読むこと。
---

# Hancho — supervisor と worker の間に入る「班長」

Hancho (班長) は Windows 上の AI エージェント向けの現場監督。あなた（supervisor LLM）が段取りを宣言し、Hancho が実際のターミナルプロセスとして実行・監視する。タイムアウト、プロセスツリーの kill、ログ、成功判定、リトライ、依存関係、ダッシュボードまで面倒を見る。

まず `hancho-cli.exe help --json` を実行する。インストール済みバージョンのコマンドが出るので、このスキルが古くても実際のコマンドはそちらに従う。

## 30秒でわかる登場人物

```text
ユーザー
  │ 話す
  ▼
supervisor LLM（あなた）   … 段取りを決め、仕事を登録し、結果を見て次を決める
  │ hancho-cli / MCP で仕事を渡す
  ▼
Hancho（班長）             … 起動・監視・タイムアウト・ログ・成功判定・リトライ・記録
  │ 1ジョブ = 1コマンド
  ▼
worker                      … 実際に手を動かす子プロセス
                              （claude / opencode / codex / agy / ビルド / テスト / スクリプト）
```

| 役 | 誰 | やること |
| :--- | :--- | :--- |
| **supervisor** | ユーザーと話している LLM（あなた） | 手順と成功条件を決め、ジョブを登録し、結果を見て次を決める。作業そのものはしない |
| **Hancho** | `hancho-cli.exe` / `Hancho.exe` | プロセスを所有する。タイムアウト、tree kill、ログ、成功判定、リトライ、依存、ダッシュボード |
| **worker** | 別の LLM CLI やビルド・テスト | 1ジョブにつき1コマンドを実行し、成果物とログを残す |

**間に挟むと嬉しいこと**

- worker の長いログが supervisor の文脈に入らない（結果だけ受け取れる）
- チャットが切れても仕事は続く（Hancho がプロセスを所有する）
- 成功したかを Hancho が検証する（LLM の自己申告に頼らない）
- 失敗が記録され、再実行・トリアージ・学習（memory）につながる

## どれを使うか（迷ったら上から）

| やりたいこと | 使うもの |
| :--- | :--- |
| 1コマンドだけ（ビルド、テスト、インストール、dev サーバー） | `start` / MCP `start_process` |
| 1文字修正・単純な文字列置換 | `quickfix`（LLM を使わない） |
| 大きな依頼をカードに分割して順に進める | `task create` → `direction add`（または `direction import`）→ `direction run --ready` |
| ほかのタスクが成功してからタスクを始めたい | `task create --title "..." --after <task1,task2>`（カードは自動で始まる。`--after-planned` なら `direction run` を待つ） |
| タスクを丸ごとステップにして、失敗したら分岐したい | `task` ノードを使う BT。`bt template task-orchestrator --json` から始める（[04-behavior-tree](reference/04-behavior-tree-ja.md)） |
| 外部で編集・レビューしたカード・タスクを Hancho に読み直させる | 修正した Markdown を `direction import` で取り込み直すか、`direction list/show` / `task show/list` で読み直す。稼働中の core が `<data-dir>/directions/*.json` と `<data-dir>/tasks/*.json` の変更を自動で読み込むので、再読み込みのために core を再起動しない。 |
| カードの BT を流さず自分でやる | `direction takeover <num\|dir_id> --reason "..."` → 作業 → `direction close <num\|dir_id> --result succeeded\|failed --reason "..."`（ダッシュボードで「予定」ではなく実行中になる） |
| 開始済みのカードの作業を自分でやる（ステップが失敗した） | gate の応答待ちなら `bt resume --id <btid> --node <gate> --answer takeover --rationale "..."` → 作業 → `direction close`。応答待ちでなければ `bt cancel --id <btid>` → `taskqueue takeover --id <失敗したジョブ> --reason "..."` → 作業 → `taskqueue complete` → `direction close`。始める前に記録する。`reference/02-supervisor-rules-ja.md` の「自分で作業するとき」を参照 |
| カードの状態が実際と違う（古いジョブ／残骸の BT 行が結果を隠す） | `direction force-state <num\|dir_id> --state succeeded\|failed\|... [--result ...] [--reason "..."]`（`--clear` で計算状態に戻る） |
| タスクをはじめて／タスクとして登録して | まず `task create --title "..." --intent "..."` で id を作り、`routine run --task <id>` / `bt start --task <id>` / `taskqueue add --task <id>`（MCP は `task`）で全投入に付ける。task なしの投入は禁止。 |
| 複数ステップに順番・依存がある | `taskqueue add` + `taskqueue wait` |
| 前のステップが確認に通った／落ちたときだけ実行したい | `dependsOn: [{"id": "<job>", "on": "checkPassed"}]`（既定）／ `"checkFailed"`。`"done"` は結果を問わない。確認に通っても中身が正しいとは限らない。念入りに見るかは自分で決める（[03-commands](reference/03-commands-ja.md)） |
| 前の結果で次が変わる（分岐、修正ループ、if/else） | `bt start` + `bt wait` / `bt resume`。複数の木は `bt wait --all`（MCP `bt_wait_many`）でまとめて待ち、木ごとに wait をループしない |
| サーバーや REPL が ready 行を出すまで待つ | `wait --wait-for <regex>` / `send --input "..." --wait-for <regex>`（MCP `wait_process` / `send_process_input` の `wait_for`） |
| 小さな独立コマンドをまとめて 1 ジョブで流す | ジョブ／`exec` ノードの `batch`（1 ジョブ・1 試行の中で並列実行） |
| 巨大ログで文脈を埋めない | `logs --id <n> --digest` / `taskqueue get <id> --digest`（行指定は `--lines A-B`） |
| 毎回同じ定型作業（ビルド＋全スモークなど） | `routine run <name>`（BT を書き直さない）。実行は `--task <id>` の下に 1 つの direction として載り、省略時はタスクを自動生成する（MCP `routine_run` の `task`）。 |
| ルーチンを定期起動する／過去の実行とログを見る | `routine schedule <name> --daily 02:00`（または `--every <分>`、`--weekly mon,fri --at HH:MM`）→ `routine schedules`。`routine history <name>` / `routine log <name>`。定期起動はユーザーに頼まれたときだけ設定する。 |
| 定型作業を言葉で作らせたい／古くなったルーチンを直させたい | `routine ask "..."` → `routine show` → `routine approve`（提案は承認まで run 不可） |
| 実行を一時的に止めたい（原因は直さない） | `taskqueue pause-job <id>` / `taskqueue pause <name>` / `bt pause --id <id>`（再開は resume） |
| 始まらない、何を待っているのか知りたい | `task show <id> --why` / `taskqueue get <id>`（`hold_reason`）/ `bt get --id <id> --compact`（`waiting:` の行） |
| カードの失敗したステップだけをやり直す | `bt retry --id <id> --from build\|test`（agent が終えた作業は残る） |
| worker LLM に1件任せて最終結果だけ欲しい | MCP `run_worker` |
| 対話 TUI（opencode / claude を `run` なしで） | `WinConsoleServer.exe`（`--headless` / `--gui`）+ `HanchoTerm.exe` / `wct.exe`（`start --pty` は廃止） |
| 夜間バッチの後に PC をスリープ / シャットダウン | `power suspend` / `power shutdown --after-job <id>` |

**迷ったら**: まず `start` で1コマンド。順番が必要になったらキュー。結果で分岐するなら BT。手でジョブを1個ずつ足して様子を見るのはやめる（BT に向いている）。


## 作業を投入する前に

`reference/02-supervisor-rules-ja.md` を読むこと。1 ジョブ 1 コマンド、必須フィールド、英語での summary とカード、結果ファイルの形式、本物の成功条件、ポーリング禁止という契約が書いてある。

投入前に検証する:

- キューは `taskqueue add --file jobs.json --dry-run --json`、木は `bt validate --strict`。新しい木は `bt template resilient-agent --json` から始め、ハング対策を最初から入れる。
- 先に `task create` でタスクを作り、`taskqueue add` / `bt start` / `routine run` すべてに `--task <id>` を付ける。
- 結果は `--digest` / `--summary` で読み、待つのは `wait` / `wait_for`。ポーリングしない。

## 参照ファイル（必要なものだけ読む）

| ファイル | 内容 |
|---|---|
| `reference/01-getting-started-ja.md` | 5 つの実例: 1 コマンド、MCP でエージェント、キュー、BT、サスペンド／シャットダウン |
| `reference/02-supervisor-rules-ja.md` | ルール、失敗・ハング時の対応、supervisor のコツ、worker の書き方 |
| `reference/03-commands-ja.md` | `start`、クイック修正、タスク、指示とカード、翻訳、タスクキュー、電源 |
| `reference/04-behavior-tree-ja.md` | BT の定義とノード種別、ルーチン、`escalate`、`run_agent` |
| `reference/05-operations-ja.md` | triage、Chat、調査・メモリ・使用量・エクスポート、MCP セットアップ |
| `reference/06-mistakes-ci-aliases-ja.md` | よくある失敗、CI、別名 |
