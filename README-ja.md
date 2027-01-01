# Hancho

**[English](README.md) | [日本語 (Japanese)](README-ja.md)**

**Hancho**（班長）は、Windows で AI コーディングエージェントの作業を仕切る「現場の班長」です。LLM やあなたが仕事を渡すと、Hancho はそれを実際の端末プロセスとして順番どおりに、失敗すればリトライしながら走らせ、その様子をダッシュボードで見せます。

この考えを軸に、マルチエージェントのプロセス管理ダッシュボード、依存関係・タイムアウト・リトライ付きのタスクキュー、複数手順の計画を任せられるビヘイビアツリー、**MCP** と **CLI** の両方からの操作、さらに独立した対話端末サーバ `WinConsoleServer`（`HanchoTerm` / `wct`）を備えています。`claude`、`opencode`、`codex`、ビルドスクリプト、対話シェル（PowerShell、cmd、Git Bash）を同じように扱えます。

MCP ツールの一覧は [doc/mcp-tools.md](doc/mcp-tools.md) を参照してください。

バージョンは `hancho-cli.exe --version` で確認できます（現在: 0.12.12）。

### 対象ユーザー

- **LLM コーディングエージェント（Claude Code、opencode、Codex など）を使う Windows 開発者**で、監督役の LLM から別の CLI エージェントをワーカープロセスとして動かし、作業を任せたい人。
- **長時間・並列・対話型のジョブ**（ビルド、テスト、開発サーバー、TUI エージェント）を扱う人。チャットのセッションより長く動かしたい作業、依存関係やリトライのある決まった計画で進めたい作業、Claude 以外のワーカーが混ざる作業向けです。
- **多数のエージェント端末を 1 つのダッシュボードで見ながら操作したい人**。タイムアウト、リトライ、依存関係を設定でき、ログは再起動後も残ります。

**向いていないケース**: 短い推論やコード修正だけで、LLM のサブエージェントで足りている場合。トークンコストはどちらを使ってもほぼ同じですが、Hancho は長時間・複数手順ジョブの耐久性、決定的な制御、リアルタイムな可視性に焦点を当てています。

![Hancho Dashboard](doc/images/dashboard.jpg)

ダッシュボードのプロセス一覧・タスクキュー一覧の下には **実行状態監視ペイン** があります。選択中のプロセスに追従し、目標、今何をしているか、TODO の進捗、ジョブの成功条件・試行回数・制限時間、経過時間付きの平易な活動履歴を表示します。JSON ストリーミング中のプロセスはプロセス一覧で `{}` が付きます。

---

## Hancho の概要

Hancho には、1 コマンドだけ、順番のあるジョブのキュー、あるいはビヘイビアツリー全体を渡せます。各ステップは専用のタイムアウト・成功判定・リトライ・リソースロック・ログを持つ実際の端末プロセスとして実行され、結果だけが LLM に返ります。計画を決めるのは supervisor LLM、プロセスを所有するのは Hancho です。

### 実行モデル: task → direction (指示) → job → attempt

作業は 4 つの明確な階層で管理されます:
1. **`task`**: 複数の direction、ジョブ、進捗ログを束ねる上位の依頼・目標（`task create/update/show/list/note/close/reopen/delete/purge/wait`、MCP `task_*`）。
2. **`direction`（`指示`）**: タスク内の作業パッケージ、ビヘイビアツリー計画、またはタスクカード（`direction create/add/list/show/update/edit/delete/remove/move/run/redo/import/export/translate/takeover/force-state/close/reopen/purge`、MCP `direction_*`）。全 CRUD 操作はタスクログ・監査ログの両方に記録され、自動採番 ID（`task_<N>` / `dir_<N>`）は永続カウンタで単調増加するため削除済み ID は再利用されません。UI 表示名や ID 接頭語は `term` で設定できます。
3. **`job`**: 依存関係・タイムアウト・リトライ上限・成功判定・リソースロックを持つキュー内の個別のコマンド（`taskqueue add/list/get/retry/supersede/cancel/takeover/complete/pause/resume/graph/wait/purge/update`、MCP `taskqueue_*`）。登録せずに検証するときは `taskqueue add --dry-run` を使います。
4. **`attempt`**: 独立したログ、イベント、失敗診断を持つジョブの 1 回の実行試行。

### Supervisor 向けステータスダイジェスト

`hancho-cli status --brief --json` は、監督役の LLM が 4 つの一覧を毎回読む代わりに使える 1 ブロックの要約です:

```text
{
  "counts": {"tasks_open": 1, "jobs_running": 1, "jobs_failed": 1, "triage_pending": 1},
  "tasks": [{"id": "task_...", "state": "running", "title": "...", "jobs": {"total": 3, "running": 1, "failed": 1, "blocked": 0}}],
  "jobs": {"running": [...], "blocked": [...], "failed": [...], "waiting": [...]},
  "trees": [{"id": "bt-...", "state": "waitingForLlm", "current_node": "ask-user", "summary": "..."}],
  "triage": {"counts": {"pendingTask": 1}, "cards": [...]},
  "last_failure": {"job": "...", "failure_class": "exit_nonzero", "summary": "...", "suggested_action": "retry"}
}
```

- `--limit <n>` は各一覧の件数上限（既定 20、`--brief` では 5）。`--brief` は ID・状態・1 行要約だけを残し、通常版は日時・詳細・見積もりも含みます。省略した件数は `truncated` で分かります。
- `--fields counts,jobs.running,last_failure` は必要な JSON 項目だけを残します（ドットパス可。`ok`・`error`・`hint` は常に残ります）。
- `status` は独立したコマンドで、`list` は従来どおりプロセス一覧です。
- 長い待機は変更内容も返します。`taskqueue wait` は `timedOut`・`rev`・待機開始後に変わったジョブと削除 ID（`changes`）を追加。`bt wait` は `eventSeq` と直近のツリーイベント（`changes`）を追加し、`--since-event-seq <n>` で前回の続きから取得できます。
- 1 回の待機で複数のビヘイビアツリーを見張れます。`bt wait --all`（または `--ids a,b`、`--taskqueue <q>`。MCP/IPC は `bt_wait_many`）は、どれかのツリーが終わるか判断待ちになるとすぐ返ります。`ready` にはそうなったツリーをすべて（escalation の packet 付きで）入れ、`others` には残りを id・state・version で入れます。両方を `--since-map '{"<id>": <version>}'` で渡すと、すでに見たツリーではもう返りません。`--follow` を付けると、すべてのツリーが終わるまで待ち続け、変化のたびに JSON を 1 行出します（Claude Code の Monitor のように行を読む見張り役向け）。付けなければ最初の変化で終了するので、終了で起こしてくれるバックグラウンドのシェルに向きます。

### Direction とタスクカードのワークフロー

大きな依頼は、タスク内のカード（planned な direction）に分割して進めます:
- **追加とインポート**: `hancho-cli direction add --task <id> --number <num> --title "..." [--after <n1,n2> | --after-planned <n1,n2>]` で個別に追加（`--after` は依存カードの全完了時に独立カードを自動起動、`--after-planned` は `direction run` まで待機）するか、`direction import --task <id> --file <md> [--translate-cards <all|title|off>]` で Markdown から一括取り込み。
- **依存を満たしたカードの一括実行**: `hancho-cli direction run --ready --task <id> [--max <n>]` で依存が満たされたカードを順に実行（`direction run <num>` で単体実行も可能）。
- **救済とやり直し**: 失敗・キャンセル・クローズされたカードは `hancho-cli direction redo <num> --task <id> [--run] [--force]` で救済カード（`<number>-r<n>`）を作成して再試行。
- **Supervisor の引き取り**: supervisor がカードの BT を流さず自分で作業するときは `hancho-cli direction takeover <num|dir_id> [--task <id>] --reason "..."` で引き取ると、ダッシュボードでは「予定」ではなく実行中として表示されます。終わったら `direction close <num|dir_id> --result succeeded|failed --reason "..."` で結果を記録し、依存するカードが先へ進めるようにします。MCP は `direction_takeover`。
  - gate で応答を待っているカードは、`bt resume --id <btid> --node <gate> --answer takeover --rationale "..."` で引き取ります。BT はそこで終わり、カードは実行中のまま残り、後ろのカードは `direction close --result succeeded` の後に始まります。
  - 開始済みで gate の応答待ちではないカードは、先に BT を取り消し（`bt cancel --id <btid>`）、失敗したジョブを引き取り（`taskqueue takeover --id <jobId> --reason "..."`）、終わったら `taskqueue complete` と `direction close` で閉じます。誰が作業しているかがダッシュボードでわかるように、始める前に記録します。
- **状態の強制 / 誤表示の修正**: `hancho-cli direction force-state <num|dir_id> [--task <id>] --state <state> [--result succeeded|failed|ignored] [--reason "..."] [--clear]` で、古いジョブや残骸の失敗 BT 行が実際の結果を隠しているときの計算状態を上書きできます。閉じた direction は最終結果で表示され、閉じた／強制した direction では残骸の BT 行を出しません。`--clear` で計算状態に戻ります。
- **エクスポートと翻訳**: `direction export --task <id> [--lang <en|ja|es>]` で Markdown に書き出し、`direction translate --task <id>` で非英語カードを英語に翻訳。
- **UI テクニカルターム（`term`）＆ 正の ID 接頭語**: `task` / `direction` / `card` / `job` の UI 表示名と UI 表示用 ID 接頭語（絵文字含む UTF-8 可）は、設定ダイアログ（用語タブ）、`hancho-cli term [show|set|reset]`、または MCP `term` で UI 上だけ差し替え可能（各詳細画面には表示名と本名の両方を表示）。これとは別に、設定ダイアログ（ID接頭語タブ / `config.json` の `id_prefixes`）では新規作成される「正の ID」の ASCII 接頭語（`task_` / `dir_` / `card-` / `job_`）自体を変更できます（既存 ID は維持）。API は常に正規語固定で、Hancho 予約語のクロス上書きや重複は拒否され、Supervisor LLM からの通知（`llm_ui_terms`）と手動設定（`ui_terms`）は独立して保存されます。

- **タスクどうしをつなぐ**: `task create` / `task update --after <task1,task2>` を付けると、指定したタスクがすべて成功した時点で、そのタスクの未開始カードが自動で始まります（`--after-planned` は `direction run` を待ち、`--clear-after` は先行タスクを外します）。何を待っているかは `task show <id>` に出ます。
- **手で閉じても先へ進む**: カードやタスクを `succeeded` で閉じると（`direction close`、`task close`、`direction force-state`、triage の判断）、後ろの `--after` のカードやタスクが始まります。自分で作業したいものは先に引き取ってください。

### リカバリ: Hancho が決めること、supervisor に聞くこと

自分の記録だけで判断できることは Hancho が処理し、目的に照らした判断は supervisor LLM が行います。

- **待っているジョブには必ず理由が付きます。** 始められないジョブは `hold_reason`（キューの一時停止・満杯、エンジンの上限、リソースの使用中、依存先、再試行の予定）を、`taskqueue get` / `list`、`task show <id> --why`、`bt get --compact`、ダッシュボード、Web UI に表示します。ジョブがすべて待たされているカードは、`running` ではなく `waiting` と表示します。
- **止まった作業を「実行中」のままにしません。** 実行中のツリーが 60 秒間進めないときは、そのステップを理由付きの `stalled` で一度だけ失敗させ、カードの gate が supervisor に聞きます。誰かが一時停止した作業はエスカレーションしません。
- **時間切れは成功になりません。** ビルドやテストの時間切れは `timeout` となり、カードは gate に進みます。制限時間は `task create --card-defaults` かカードの `--params` の `buildTimeoutSec` / `testTimeoutSec` で決め、`bt retry --id <id> --from build|test` でそのステップだけをやり直せます。
- **自動の再試行には上限があります。** ビルド出力のロックでは、ビルドだけを 1 回やり直します。ビルドやテストの誤りは agent に 1 回だけ戻し、同じ失敗が 2 回続くとカードは失敗で終わります。
- **一時停止と再開が対応します。** `bt pause` はツリーのキューも止めます。`bt retry`・`bt resume`・`direction run` は、そのツリー自身が止めたキューだけを再開し、それ以外は使うべきコマンドを示して拒否します。
- **開始条件の名前は、Hancho に分かることだけを表します。** 依存関係（`dependsOn: [{"id": "build", "on": "checkFailed"}]`、`taskqueue link --on ...`）で次のジョブが始まる条件は、`checkPassed`（既定。旧名 `success`）、`checkFailed`、`done`（結果は問わない）の 3 つです。ここでの確認とは、ジョブの `success` の設定（終了コード、ファイル、テスト、報告の `Status` 行）のことです。仕事の中身が正しいかは Hancho には判定できません。レビュー用のジョブなどで念入りに確認するかどうかは、費用と見合うかを supervisor の LLM が決めます。必要なくなった `checkFailed` のジョブは、失敗ではなくスキップと表示します。

### 刷新されたビヘイビアツリーノード（exec / agent）

BT の末端ノード名を用語刷新に揃えました:
- **`exec`**: 1 つの OS コマンドを実行（旧名・別名: `job`）。
- **`agent`**: エンジン・モデル・自動切り替えを持つ LLM エージェントにタスクを委託（旧名・別名: `worker`）。
- **`task`**: Hancho のタスクを丸ごと 1 ステップとして、カードを順に実行（`mode: "wait"` なら完了を待つだけ）。複数のタスクを順に実行し、失敗したら判断を仰ぐひな形は `bt template task-orchestrator`。
- **`taskgraph`**: 複数の Hancho タスクを依存関係（`after`）の順に実行し、最後のタスク（`goal`）の結果をノードの結果にする。依存関係はツリーと一緒に保存され、Core を再起動しても残る。
- 決まった定型作業は名前付き**ルーチン**（`routine list/show/run/save/check/ask/approve/reject`）として保存し、LLM なしで一意の実行 ID で繰り返し実行できます。実行は必ず 1 つのタスクの下に 1 つの direction として載ります。`--task <id>`（MCP `routine_run` の `task`）を渡すと既存のオープンタスクに追加し、省略すると Hancho がタスクを自動生成します。一定間隔・毎日・曜日指定で**定期起動**もできます（`routine schedule <name> --daily 09:00`）。過去の実行とジョブのログは `routine history` / `routine log` で見られます。詳しくは [ビヘイビアツリーとルーチン](skills/hancho/reference/04-behavior-tree-ja.md)。
- 単体の BT 定義は、実行せずに既存タスクへ未実行登録できます: `hancho-cli bt register --file plan.json --task <id>`（MCP `bt_register`）。ジョブは作られず、UI 上では未実行カード（**予定**）と区別するため **待機**（色詳細タブで独立して背景色変更可能）として表示されます。後で同じ定義で `bt start` すると同じ direction を再利用します。
- 実行中または planned のツリーは、JSON 全体を書き直さずにノード単位で構造編集できます:
  - `hancho-cli bt append --id <id> [--node <parent>] --bt '<node_json>'`（MCP `bt_append`）: 複合ノード（省略時は `root`）の末尾に子ノードを追加。
  - `hancho-cli bt insert --id <id> --after <node> --bt '<node_json>'`（MCP `bt_insert`）: 親複合ノード内で `<node>` の直後に兄弟ノードを挿入。
  - `hancho-cli bt replace --id <id> --node <node> --bt '<node_json>'`（MCP `bt_replace`）: 非実行中ノードを別定義に置換（ノード `type` や部分構造の変更も可）。
  - `hancho-cli bt prune --id <id> --node <node>`（MCP `bt_prune`）: 複合ノードから非実行中の単一子ノードだけを削除（ツリー全体を削除する `bt remove --id <id>` と分離して誤操作を防止）。

### ダッシュボードと UI の強化

- **3 行 KPI カードと設定の KPI タブ**: プロセス、タスク、ジョブの各 KPI 行を独立して表示。設定ダイアログの「KPI」タブから各行の表示／非表示を個別に切り替えられます（「プロセス KPI 行を表示」「タスク KPI 行を表示」「ジョブ KPI 行を表示」）。
- **ルーチン管理ダイアログ**: ツールバーの「ルーチン」ボタン（`IDC_BTN_ROUTINES`）からルーチン管理ダイアログを開き、定義確認、実行履歴、入力鮮度チェック、実行を行えます。
- **設定の「ルーチン」タブ**: ルーチンと定期起動をまとめて管理します。上半分には次回の起動と前回の結果が付いた一覧があり、定期起動（一定間隔・毎日・曜日指定、過ぎた分を後で 1 回実行するオプション）を設定できます。下半分には実行履歴（手動か定期か）と、選んだ実行の手順ごとの結果とジョブのログが出ます。定期起動は Core が動いている間だけ働きます。
- **タスク一覧の「全部閉じる」と展開状態の保持**: ツールバーの「全部閉じる」（`IDC_BTN_COLLAPSE_ALL_TASKS`）ボタンで、すべてのタスク・direction グループを一括で折りたためます。展開／折りたたみ状態は一覧の定期更新後も安定して保持されます（`taskExpandedOverrides`）。
- **チャットの相手フィルタと返信見出し**: チャットウィンドウのメッセージ一覧の上に相手フィルタを付け、1 人の相手のメッセージだけを表示できます。返信の見出しには、ニックネームとホスト名が違うとき相手のホストも表示します。チャットに答えるジョブはタスクやジョブの一覧に出ます。隠すには `chat handler --hidden-jobs on` を使います。
- **ジャンクション越しの資源ロック**: ロックのパスは書かれた名前で比べます。設定の `resource_resolve_links`（既定オフ）をオンにすると、ジャンクションやシンボリックリンクの実体のパスも比べます。
- **WinConsoleServer の接続先表示**: リモート待ち受けを有効にすると、WinConsoleServer の GUI がクライアントから接続できる host:port を表示します（ワイルドカード待ち受けのときはこのマシンの LAN IPv4 アドレス）。ポートやリモートのチェックを変えると表示が更新されます。

CI（Jenkins や GitHub Actions のセルフホストランナー）での利用は [CI ガイド](doc/ci-ja.md)（[English](doc/ci.md)）を参照してください。`run --ephemeral`、`run --bt`、`--wait-scope direction`、`--cancel-on-exit`、`--follow`、`--logs-dir`、`--report-output`、`--timeout`、`HANCHO_AUTOSTART`、`HANCHO_NO_DIALOGS` はすべてオプトインで、付けなければ従来の既定動作のままです。`--host <name>` を付けると `run --file` / `run --bt` はそのリモートコアに送られ、`--logs-dir` はリモートコアからジョブのログを取得します。`--ephemeral`、`--seed-from`、`--triage`、`--cancel-on-exit` はローカルコア専用で、`--host` と併用するとエラーになります。

0.10.0 では用語を `task` → `direction` → `job` → `attempt`、BT ノード `exec` / `agent`、`agent` リスト、Chat の `peer` / `host`、`run_agent` / `agent stream|probe|health` に揃えました（0.9.x の旧名も別名として引き続き利用できます。詳しくは [doc/terminology.md](doc/terminology.md)）。注意: 0.9.x に戻すと系譜・タスク・direction のつながりは消え、`exec`/`agent` で書いた BT は 0.9.x では動きません。

### 実行ファイル

| ファイル | 説明 |
| :--- | :--- |
| `Hancho.exe` | メインの入口。引数なし（または `gui`）でコアを起動／接続してダッシュボードを開きます。CLI と MCP のコマンドもここから実行できます。 |
| `HanchoDashboard.exe` | ダッシュボード用のプロセス。初回起動時に `Hancho.exe` の隣に作られ、タスクマネージャで区別できます。アプリアイコンを使用し、トレイアイコンは従来のままです。 |
| `HanchoCore.exe` | 独立したヘッドレスのコアバイナリ（プロセス管理、タスクキュー、ビヘイビアツリー、IPC、WebUI、IPMsg。PTY/端末非依存）。 |
| `HanchoChat.exe` | チャット（IPMsg）ダイアログ。チャットアイコンを持つ専用バイナリです。`Hancho.exe chat`（または `ipmsg`）で開きます。 |
| `WinConsoleServer.exe` | 独立した WCSP 端末サーバ（ConPTY セッション管理、リプレイ、リモート端末待受）。システムトレイ常駐＋管理 GUI（接続情報、稼働中の PTY セッション一覧/終了、`config.json` 設定）を備え、`--gui` でウィンドウ表示、`--headless` でトレイ/GUI なし起動が可能です。ダッシュボードの `WCS` ボタンから起動・表示できます。 |
| `HanchoTerm.exe` | タブ式の WinConsoleServer（WCSP）ターミナルクライアント。ダッシュボードの `[>_]` から起動でき（`WinConsoleServer.exe` 未起動時は自動起動）、`%LOCALAPPDATA%\WinConsoleServer\endpoint.json` または `--host/--port/--token` で `WinConsoleServer.exe` に直結します。 |
| `hancho-cli.exe` | スクリプトや MCP 向けのコンソール CLI。タスクキュー、ビヘイビアツリー、トリアージ、メモリ、ワーカーエンジン、エクスポートなどを操作します。（`start --pty` / `--mode pty` は廃止。対話端末には `WinConsoleServer.exe` ＋ `HanchoTerm.exe` / `wct.exe` を使用してください。） |
| `wct.exe` | 現在のコンソールで動く WCSP ターミナルクライアント。`wct` で `WinConsoleServer.exe` にローカルシェルを開き、`wct <セッションID>` で保持中のセッションに再接続します。`--remote <名前>` は `%LOCALAPPDATA%\WinConsoleServer\remotes.json` を参照します。 |
| `OpenConsole.exe` | `WinConsoleServer.exe` に同梱される ConPTY サポート用のホスト。直接起動するものではありません。 |

`conpty.dll` は `WinConsoleServer.exe` 用の ConPTY ライブラリです。`WinConsoleServer.exe` と同じフォルダに置いてください。

### ネットワークポート
- **WebUI（ブラウザダッシュボード）**: 既定は TCP **9138**。公開範囲がループバックのときは `127.0.0.1`、LAN のときは `0.0.0.0` で待ち受け、いずれもトークン認証が必要です。
- **WinConsoleServer (WCSP)**: `WinConsoleServer.exe --remote` 指定時の既定は TCP **9139**（`HanchoCore.exe` から独立したサーバ）。ローカルリスナーはループバックの一時ポートを使い、`%LOCALAPPDATA%\WinConsoleServer\endpoint.json` に公開します。
- **Chat（IPMsg）**: UDP / TCP **2426**。既定では無効です。

## Hancho スキルを使う

`skills/hancho/SKILL.md` は、AI エージェントが Hancho をうまく使うためのスキルです。supervisor / Hancho / worker の役割、1 ジョブ = 1 コマンドの原則、`start` とタスクキューとビヘイビアツリーの使い分け、`run_worker`、トリアージ、Chat、メモリ、よくある失敗をまとめています。Markdown だけなのでビルドは不要です。

**1. 先に Hancho を用意する。** リリースをインストールし、`hancho-cli.exe` に `PATH` を通します。必要ならプロジェクトごとに MCP を一度だけ登録します。

```powershell
hancho-cli.exe --version
hancho-cli.exe mcp install --client opencode   # Claude なら --client claude
```

**プロジェクトごとのデータディレクトリ。** Hancho のデータディレクトリ（ログ、状態、タスクキュー、BT）は、`--data-dir`、環境変数 `HANCHO_LOG_DIR`、`<exe のフォルダ>\logs` の順に決まります。カレントフォルダの `.hancho` を自分で探すことはありません。そのため、すべてのプロジェクト向けに `--data-dir` なしで MCP を登録すると（たとえば Claude Code の user スコープ）、どのプロジェクトも `%LOCALAPPDATA%\Programs\Hancho\logs` を共有します。

プロジェクトごとに分けるには、そのプロジェクトに同じ名前 `hancho` で登録します。Claude Code は名前が見つかったいちばん狭いスコープを使う（local > project > user）ので、user スコープの登録はほかのプロジェクトのために残せます。

```powershell
# project スコープ: カレントフォルダの .mcp.json に書く（git で共有される）
hancho-cli.exe mcp install --client claude --data-dir .hancho

# local スコープ: 自分だけ、このプロジェクトだけ（~/.claude.json に入る）
claude mcp add hancho --scope local -- "$env:LOCALAPPDATA\Programs\Hancho\Hancho.exe" mcp --data-dir D:\path\to\project\.hancho
```

- git に入る `.mcp.json` では、相対パスの `.hancho` のままにしてください。どこに clone しても使えます。相対パスは MCP クライアントがサーバーを起動したフォルダから解決され、ふつうはプロジェクトのルートです。エージェントはプロジェクトのルートで起動してください。git に入らない local スコープなら、絶対パスでもかまいません。
- `.hancho/` にはログや状態が入るので、git には入れないでください（このリポジトリは `.hancho/*` を無視し、`.hancho/routines/` だけを残しています）。
- 登録を変えたら、エージェントのセッションを開き直してください。`.mcp.json` のサーバーは、Claude Code が最初に一度使ってよいか確認します。
- そのプロジェクトで `hancho-cli` を直接呼ぶときも、同じ `--data-dir` を付けます。
- データディレクトリが違えば別の Hancho です。タスクキュー、BT、履歴、ダッシュボードはそれぞれ別になります。古いディレクトリのジョブは移らないので、そこで何も動いていないときに切り替えてください。

**2. エージェントがスキルを探す場所に置く。** このリポジトリからなら（セットアップ後は同じものが `%LOCALAPPDATA%\Programs\Hancho\skills\hancho` にあります）:

```powershell
# opencode: プロジェクト単位
New-Item -ItemType Directory -Force .opencode\skills | Out-Null
New-Item -ItemType Junction -Path .opencode\skills\hancho -Target (Resolve-Path skills\hancho)

# opencode: 全体（すべてのプロジェクト）
New-Item -ItemType Directory -Force "$env:USERPROFILE\.config\opencode\skills" | Out-Null
New-Item -ItemType Junction -Path "$env:USERPROFILE\.config\opencode\skills\hancho" -Target "D:\path\to\Hancho\skills\hancho"

# Claude Code: プロジェクト単位
New-Item -ItemType Directory -Force .claude\skills | Out-Null
New-Item -ItemType Junction -Path .claude\skills\hancho -Target (Resolve-Path skills\hancho)

# FreeHand: プロジェクト単位（.agents\skills は FreeHand が読む場所のひとつ）
Remove-Item -Recurse -Force .agents\skills\hancho -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force .agents\skills | Out-Null
New-Item -ItemType Junction -Path .agents\skills\hancho -Target (Resolve-Path skills\hancho)
```

FreeHand は `~/.freehand/skills` と、信頼したリポジトリの `.agents/skills` / `.freehand/skills` を読みます。このリポジトリには `.agents/skills/hancho/SKILL.md` の案内が入っているので、実体を 1 つにしたい場合は上のジャンクションで置き換えてください。

`hancho` フォルダをそのままコピーしてもかまいません（ジャンクションなら実体を 1 つに保てます）。opencode では `opencode.json` に `"skills": ["./skills"]` を追加する方法もあります。

**3. エージェントを再起動または再読み込みして、普通に頼む。** スキルは説明文をもとに自動で提示されるので、「Hancho でビルドして」「この手順をキューにして」「worker LLM に任せて」のような依頼で読み込まれます。opencode では `@hancho` と名前で指定することもできます。

スキルは最初に `hancho-cli.exe help --json` を実行するため、表示されるコマンドは古い一覧ではなく、インストール済みバージョンのものになります。


## ドキュメント

| ドキュメント | 内容 |
| :--- | :--- |
| [doc/ の文書一覧](doc/README.md) | `doc/` の文書の一覧 |
| [direction と BT 仕様](doc/bt-spec.md) | `direction` とビヘイビアツリー定義の仕様 |
| [用語集](doc/terminology-ja.md) | `task` / `direction` / `job` / `attempt` / `exec` / `agent` の用語定義（英語: [terminology.md](doc/terminology.md)） |
| [MCP ツール一覧](doc/mcp-tools.md) | MCP ツール一覧、既定広告セット、`HANCHO_MCP_TOOLS` |
| [CI ガイド](doc/ci-ja.md) | Jenkins / GitHub Actions 向けオプトインフラグ・環境変数（英語: [ci.md](doc/ci.md)） |
| [イベントスキーマ](doc/schema/README-ja.md) | `hancho.event/1` JSON スキーマと正規化ストリームイベント（英語: [README.md](doc/schema/README.md)） |
| [タスクライフサイクル](doc/task-lifecycle.txt) | `task` / `direction` / `job` / `attempt` の状態遷移図 |
| [デモ／決定的実行モード](doc/demo.md) | 回帰テスト・スクリーンショット向けの固定時刻モード |
| [Hancho スキル](skills/hancho/SKILL-ja.md) | CLI・タスクキュー・BT・ルーチン・トリアージ・メモリ・Chat のエージェントスキルおよびリファレンス（英語版: [SKILL.md](skills/hancho/SKILL.md)） |
| [tools/ww](tools/ww/README-ww.md) | 任意・独立のタスクカード実行テンプレート（Hancho の一部ではない） |

---

## アイコン

アプリアイコンには、くまみねのキャラクター「電話猫」をモデルに用いました。くまみねのキャラクター「電話猫」を顔部分に使っています。

## リリースノート

- **v0.11.0 以降**: [GitHub Releases](https://github.com/gadget114514/Hancho/releases)
- **v0.10.15 以前**: [doc/release-notes-ja.md](doc/release-notes-ja.md)
