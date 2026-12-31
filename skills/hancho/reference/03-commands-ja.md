## リファレンス

### `start`（単発プロセス）

```powershell
hancho-cli.exe start --name build --cwd D:\work\proj --close-stdin --timeout 3600 `
  --wait --wait-ms 0 --json --cmd "cmake --build build --config Release"
hancho-cli.exe list --json
hancho-cli.exe logs --id 3 --tail 80
hancho-cli.exe logs --id 3 --digest --budget 8192
hancho-cli.exe logs --id 3 --lines 120-160
hancho-cli.exe wait --id 3 --wait-ms 30000
hancho-cli.exe wait --id 3 --wait-for "ready|listening" --wait-ms 30000
hancho-cli.exe send --id 3 --input "status" --wait-for "^OK$" --wait-ms 10000
hancho-cli.exe kill --id 3
```

`start` は**タスクではない**: 成功判定・リトライ・使用量集計はない。本気の仕事はキューに登録する（`--pty` は廃止。対話 TUI は `WinConsoleServer.exe` ＋ `HanchoTerm.exe` / `wct.exe` を使う）。`--wait-for <regex>`（MCP `wait_process` の `wait_for` / `send_process_input` の `waitFor`）では、既定で呼び出し開始後の新しい出力のみを対象とし（`--from-start` で既存出力も含める）、`reason`（`matched` | `exited` | `timeout`）・`matched_line`・`line_number` を返す。

### クイック修正（1文字・単純置換）

```powershell
hancho-cli.exe quickfix --file src/Foo.cs --find "Retun" --replace "Return"
hancho-cli.exe quickfix --file src/Foo.cs --find "old" --replace "new" --all --check "new"
```

`--find` が見つからない、または `--check`（正規表現）に一致しないとジョブは失敗します。`--check-literal` でリテラル一致。ローカル PowerShell で実行し、LLM は使いません。大きな変更だけ worker ジョブにしてください。

### タスク（作業単位・経過ログ）

```powershell
hancho-cli.exe task create --title "Fix auth bug" --intent "..." --card-defaults '{"build":"cmake --build build","test":"ctest --test-dir build","buildTimeoutSec":1800,"testTimeoutSec":1200}' --json
hancho-cli.exe task update <taskId> --card-defaults '{"build":"...","test":"..."}'
hancho-cli.exe task create --title "Release" --after <taskId1>,<taskId2>   # ほかのタスクの後ろにつなぐ
hancho-cli.exe taskqueue add --file jobs.json --taskqueue main --task <taskId>
hancho-cli.exe bt start --file plan.json --task <taskId>
hancho-cli.exe task note <taskId> --text "判断と理由をここに残す"
hancho-cli.exe task show <taskId> --json
hancho-cli.exe task show <taskId> --why
hancho-cli.exe task wait <taskId> --timeout-ms 300000
hancho-cli.exe task close <taskId> --result succeeded --reason "..."
```

- 作業を始める前に `task create` でタスクを作り、以降の `taskqueue add` / `bt start` には `--task <taskId>` を付ける（MCP は `task_create` / `task_note` / `task_close`、`taskqueue_add` / `bt_start` の `task`）。
- **タスクの後ろにタスクをつなぐ**: `task create` / `task update` に `--after <t1,t2>` を付ける（MCP は `after`、タスク id の配列）。指定したタスクがすべて成功するか、`--result succeeded` で閉じられると、このタスクの未開始カードが自動で始まる。`--after-planned`（MCP は `afterAutoRun: false`）なら条件は同じだが、`direction run` を待つ。`task update --clear-after` で先行タスクを外す。先行タスクが失敗・取り消しなら待ち続ける。何を待っているかは `task show <taskId>` に出る。循環は拒否される。この方法で始まるのはカードだけで、`--task` を付けて投入したジョブやツリーは待たされない。手で閉じた場合も同じで、`direction close` や `task close` を `--result succeeded` で行うか、`direction force-state --state succeeded` や triage の判断でカードを成功にすると、後ろの `--after` のカードやタスクが始まる。自分で作業したいものは先に引き取っておく。タスクの結果で分岐するときは、BT の `task` ノードを使う（`04-behavior-tree-ja.md`）。
- 方針の切り替えや調査結果など、判断と理由は `task note` に書く（セッションが消えてもタスクの経過ログに残る）。
- タスクがなぜ `open` のままかは `task show <taskId> --why` で調べる。ブロッカーを `kind` / `id` / `detail` の機械的な一覧で表示し、`task_` の id は `taskId`、それ以外は `jobId` として出す（LLM は呼ばない）。同じ一覧は `--json`、MCP `task_show`、`task_wait` の `why` 配列にも入る。状況の解釈を LLM に頼む前にまずこれを見る。
- この一覧の `pending_job` には、ジョブが始まらない理由も出る（`holdReason`: キューの一時停止・満杯、エンジンの上限、リソースの使用中、依存先、再試行の予定）。
- ほかのサブコマンド: `task list [--state ...]`、`task reopen <id> --reason "..."`、`task delete <id>`、`task purge --older-than <sec>`。`task delete` は元に戻せないので、先に `task show` で id を確かめる。
- 失敗ジョブを**同じ内容**で再実行するときは `taskqueue retry <id>`、**内容を変えて**やり直すときは `taskqueue supersede <id> --reason "..."`（MCP `taskqueue_supersede`）を使う。
- 作業が終わったら `task close` で結果（`succeeded` / `failed`）と理由を記録する。

### 指示（direction）とタスクカード（大きな依頼の分割・実行・救済）

UI の表示名は `指示`。大きな依頼を 1 本の BT に詰めず、カード（`planned` な direction）として task に登録し、依存を満たしたものから `direction run --ready` で流す。失敗したカードは `direction redo` で救済する。`card` コマンドは廃止したので、カード操作はすべて `direction` のサブコマンドを使う。

```powershell
hancho-cli.exe direction add --task <taskId> --number 102-3 --title "Add card list" --body-file card.md --after 102-2
hancho-cli.exe direction create --title "Batch build" --task <taskId>  # jobs/card 指示を作成
hancho-cli.exe direction list --task <taskId>
hancho-cli.exe direction show 102-3 --task <taskId>              # dir_<id> も指定できる
hancho-cli.exe direction update dir_12 --title "New title" --triage false  # 任意の指示を更新
hancho-cli.exe direction edit 102-3 --task <taskId> --body-file card_v2.md   # planned の間だけ
hancho-cli.exe direction run --ready --task <taskId>             # 依存を満たしたカードを流す（既定 --max 1）
hancho-cli.exe direction run 102-3 --task <taskId>               # 指定したカードだけ流す
hancho-cli.exe direction redo 102-3 --task <taskId> --reason "Fix test" --run
hancho-cli.exe direction takeover 102-3 --task <taskId> --reason "Supervisor does this card itself"  # 実行中として表示
hancho-cli.exe direction close 102-3 --task <taskId> --result succeeded --reason "Done by hand"      # dir_<id> も指定できる
hancho-cli.exe direction force-state 102-3 --task <taskId> --state succeeded --reason "old job hid it"  # 計算状態を強制（--clear で解除）
hancho-cli.exe direction move dir_12 --to <taskId>               # 指示とそのジョブを別の open タスクへ移す
hancho-cli.exe direction delete dir_12                           # 実行中でない任意の指示を単体削除
hancho-cli.exe direction remove 102-3 --task <taskId>            # planned の間だけ
hancho-cli.exe term set --task epic --direction workflow --card ticket --job step   # UI のテクニカルタームを設定（hancho-cli.exe term で現在値）
```

- カードは `card` テンプレート（`hancho-cli.exe bt template card --json`）で BT（agent → build → test → 失敗なら fix ループ）に展開される。`build` / `test` / `engines` は `--params` またはタスクの `--card-defaults` から補われる。
- `--card-defaults` または `--params` に `"escalateFallback": {"afterSec": 300, "engine": "<e>", "model": "<m>"}`（engine/model は `llm list --list consult` から）を入れると、誰も答えない escalate を時間切れの `stop` ではなくその LLM が判断する。escalate ノードのないテンプレートや、形式の誤った `escalateFallback` のカードは、add / edit / run の時点で差し戻される。
- `--card-defaults` または `--params` に `"buildResource": "<name>"`（名前の配列も可）を入れると、カードの `build` / `test` ステップに `resources.write` のロックが付き、同じビルドディレクトリを共有するカードを並列実行しても衝突しない。カードの値は task の値より優先される。未指定なら各ステップは変わらない。文字列でも配列でもない値、または配列に文字列以外が入っている場合は、add / edit の時点で差し戻される。
- `--card-defaults` または `--params` に `"buildTimeoutSec"` と `"testTimeoutSec"`（正の整数、秒）を入れると、カードの `build` / `test` ステップの制限時間を決められる。カードの値は task の値より優先される。未指定なら各ステップは 900 秒。最初からのビルドとテスト全体にかかる時間の約 2 倍を目安にする。誤った値は `task create` / `task update`、`direction add` / `edit`、カードの開始時に拒否される。ビルドやテストのコマンドがテンプレートの仮の値のままのカードも拒否される。
- `direction move` は指示（id またはカード番号）とそのジョブをすべて指定タスクへ移す。実行中のジョブも一緒に移り、BT の状態ファイルの `taskId` が更新され、両タスクに `direction_moved` ログが残る。暗黙の `job:<id>` 指示は移動できない。
- `hancho-cli.exe taskqueue move <jobId> --to <taskId>`（MCP は `taskqueue_move`、`id` と `task` を指定）は、`--task` なしで投入したジョブや別タスクに属するジョブを open なタスクへ移す。ジョブの状態・キュー・依存・系譜・試行履歴は変わらず、タスクの所属だけが変わる。BT 管理のジョブは拒否されるので、その場合は `direction move` を使う。移動先タスクには `job_moved` ログが残り、同じタスクへの移動は何もしない。
- `direction takeover <number|dir_id> [--task <id>] --reason "..."` は、BT を流さず supervisor がカードを自分でやるために引き取る。カードはダッシュボードで `running`（実行中）として見え、終わったら `direction close`（カード番号でも dir id でもよい）で実際の結果を記録し、依存するカードが先へ進める。`taskqueue takeover` のカード版。受け付けるのは未開始のカードだけ。開始済みのカードは、gate に `takeover` と答えるか、`02-supervisor-rules-ja.md` の「自分で作業するとき」を参照。
- `direction force-state <number|dir_id> [--task <id>] --state <planned|open|running|paused|failed|cancelled|succeeded|closed> [--result succeeded|failed|ignored] [--reason "..."] [--clear]` は、古いジョブや残骸の失敗 BT 行が実際の結果を隠しているときに計算状態を上書きする。閉じた／強制した direction は最終結果で表示され、`--clear` で計算状態に戻る。カードを `succeeded` に強制すると、後ろの `--after` のカードが始まる。
- MCP は `direction_create` / `direction_add` / `direction_show` / `direction_list` / `direction_update` / `direction_edit` / `direction_delete` / `direction_remove` / `direction_run` / `direction_redo` / `direction_move` / `direction_import` / `direction_export` / `direction_translate`（および `direction_takeover` / `direction_close` / `direction_reopen` / `direction_purge`）、UI 用語は独立ツール `term`。`card_*` / `ticket_*` / `issue_*` ツールはない。
- **呼称の正規化と ID 照合（Supervisor LLM の役割）**: Hancho の API / CLI / MCP は常に正規の **`task` / `direction` / `card` / `job`** と正規 ID（`task_<N>`, `dir_<N>`, `card-<taskId>-<num>`, `<jobId>`）のみを受け付ける（`ticket` や `issue` を API の `kind` 等に渡したり、UI 表示用接頭語のまま ID を渡すとエラー）。ユーザーが UI 表示名や接頭語（絵文字含む。例: 「タスク15を削除」「`📋_15` を削除」「エピック15を閉じて」「`🎫-📋_15-001` を再実行」）で指示した場合は、まず **`term`**（引数なし）や **`task_list` / `direction_list`** で現在の表示名・接頭語と正規 ID の対応を照合し、**特に削除・クローズなど破壊的操作の前は番号の推測だけで実行せず、必ず `task_show` / `direction_show` で正規 ID（`task_15` 等）とタイトルを確認してから実行すること**。必要なら **`term`** ツール（CLI: `hancho-cli.exe term set ...`）で UI 表示名や ID 接頭語（`task_prefix` / `direction_prefix` / `card_prefix` / `job_prefix`）を通知する。予約語（`task` / `direction` / `card` / `job` / `process` / `routine` / `triage` / `agent` 等）の別枠上書きや重複は拒否され、LLM からの通知は `llm_ui_terms` に保存されて設定ダイアログ（用語タブ）の `優先` に従って UI に反映される。
- Markdown からの一括取り込み・書き出し: `direction import --task <taskId> --file doc/xxx-cards.md [--dry-run]`、`direction export --task <taskId> [--file <md>] [--lang <en|ja|es>]`。`--dry-run` は書き込まずに確認だけする。
- 外部でのレビュー・編集後にカード・タスクを読み直す: `direction import` は稼働中の core を通して planned のカードを更新し、core は `<data-dir>/directions/*.json` と `<data-dir>/tasks/*.json` の変更・追加・削除も次の読み込みや一覧取得で自動的に反映する。カード・タスクの再読み込みのために `core restart` しない。書き込み途中の壊れた JSON は無視し、直前の有効なレコードを保つ。
- `direction translate --task <taskId> [--translate-cards <all|title|off>]` で、タスクのカードの英語以外のタイトル・本文を英語に訳す。`direction import` も同じ `--translate-cards` を取る。
- **Supervisor が自ら実装する場合の記録用カード**: Supervisor LLM 自身が直接コード編集や検証を行う場合でも、作業単位ごとに `direction add --after <prev>` で記録用の `direction` カードを作成し、作業前に `direction takeover <number> --task <id> --reason "..."`、完了時に `direction close <number> --result succeeded|failed --reason "..."` と `task note` で判断と結果を記録する。

### 翻訳（保存は英語、表示は好みの言語）

要約・自動メモ・カード本文は英語で保存し、元の文面も残す。翻訳は表示と書き出しの時だけ行う。

```powershell
hancho-cli.exe translate get --lang ja --field card.title "Add card list"   # キャッシュ済みの訳。無ければバックグラウンドで訳を依頼
hancho-cli.exe translate status                                             # 翻訳ワーカーの進み具合
hancho-cli.exe translate clear --lang ja                                    # 指定言語のキャッシュを捨てる
```

- 言語は `en` / `ja` / `es`。ダッシュボードと Web UI は、タイトルとジョブ要約を訳して表示する。
- CLI の `--lang` はキャッシュを読むだけ（CLI から新しい翻訳は走らない）。
- MCP は `translate_get` / `translate_status` / `translate_clear`。
- 要約とタイトルは作成時に英語で書く。英語以外の要約・タイトルが保存されると core が警告する。

### タスクキュー（順番・依存）

```powershell
hancho-cli.exe taskqueue add --file jobs.json --taskqueue main --task <taskId>
hancho-cli.exe taskqueue list main --json
hancho-cli.exe taskqueue graph main
hancho-cli.exe taskqueue wait main --since 0 --timeout-ms 300000
hancho-cli.exe taskqueue get build --json
hancho-cli.exe taskqueue get build --digest --json
hancho-cli.exe taskqueue why build
hancho-cli.exe taskqueue retry build
hancho-cli.exe taskqueue retry --failed --since 6h
hancho-cli.exe taskqueue supersede build --reason "timeout was too short" --timeout-sec 3600

# 実行を止める: pause は再開できる。停止（取り消し）は cancel。
hancho-cli.exe taskqueue pause-job build
hancho-cli.exe taskqueue resume-job build
hancho-cli.exe taskqueue cancel build
```

便利なジョブ項目: `dependsOn`、`batch`（`[{"id":"a","command":"..."}, ...]`、任意で `maxConcurrency` 既定 4・`failFast` 既定 `false` — 細かい独立コマンドを 1 ジョブ・1 試行の中で並列実行し、ログをコマンド別セクションに分け、各結果を `batch_results` に記録）、`maxAttempts`、`retryDelaySec`、`idle`、`resources`（write/read ロック。パスは書かれた名前で比べる。設定 `resource_resolve_links`（既定オフ）をオンにすると、ジャンクションやシンボリックリンクの実体のパスも比べる）、`defer`（exit 75 =「何も実行できず後で再試行」）、`priority`、`instructionsFile`、`memory`。

**後続ジョブが始まる条件**（`dependsOn: [{"id": "build", "on": "checkFailed"}]`、または `taskqueue link --on ...`）:

| `on` | 始まるとき | それ以外のとき |
|---|---|---|
| `checkPassed`（既定。旧名 `success`） | 依存先が終わり、`success` の確認に通った | `blocked`。依存先をやり直すまで待つ |
| `checkFailed` | 依存先が終わり、`success` の確認に落ちた | スキップ。`closed` になり `skipped_by` が付く。失敗には数えない |
| `done` | 依存先が終わった（結果は問わない） | - |

Hancho に分かるのは、ジョブが終わったことと確認の結果だけ。`success` を設定しなければ、確認するのは終了コード 0 だけになる。仕事の中身が正しいかは判定できない。ワーカーが `Status: FAILED` と書いて exit 0 で終わると、`contentFile` + `contentRegex` で報告を確認しない限り通ってしまう。念入りに確認するかどうかは supervisor の LLM が決める。LLM のセッションを 1 つ増やす価値があるなら、レビュー用のジョブ（報告の 1 行目が `Status: CORRECT` か `Status: INCORRECT` のレビュー LLM。`contentRegex` で確認する）を足し、後続はそのジョブに依存させる。次の手順は `checkPassed`、修正は `checkFailed` にする。`checkFailed` は自動の再試行を使い切ってから始まる。時間切れなど、ほかの理由で失敗したときにも始まる。

`dependsOn` はキューのジョブどうしをつなぐ。カードとタスクでは代わりに `after` を使う。`after` は常に前のカードやタスクの成功が条件で、`afterAutoRun` は、そのあと自動で始めるか（`--after`）、`direction run` を待つか（`--after-planned`）だけを決める。

状態: `waiting`（実行可能・空き待ち）、`pending`（まだ始められない。理由は `hold_reason`）、`blocked`（依存失敗）、`running`、`planned`（BT の暫定行）、`succeeded`、`failed`、`cancelled`。ジョブの `paused: true` は待機中なら起動しない、実行中ならプロセスツリーを suspend して timeout / idle の時計を凍結する（`taskqueue pause-job` / `resume-job`）。タスクグループは `bt pause --id <id> [--paused true|false]`（実行中の葉は止まらない）、停止は `bt cancel --id <id>`。

動ける状態のジョブがすべて待たされているカードやツリーは、実行中ではなく待ちとして表示される。カードは `state: "waiting"` と `waitingReason` になる。`bt get` は `state: "running"` のまま `displayState: "waiting"` と `waitingReason` が付き、compact の本文に `waiting: <理由>` の行が出る。待ちのカードは動いている作業として扱い、もう一度登録しない。

`taskqueue list` は既定で `planned` 行（実行中の BT が後で起動する未起動葉）と `group:<id>` のタスクグループ行を含み、`--no-planned` で両方外せます（MCP は `includePlanned: false`）。タスクグループの状態は `running` / `waitingForLlm` / `paused`。どちらも保存されたジョブではないので、`taskqueue get` せず `bt_get` / `bt_resume` を使います。待機中のグループはダッシュボードのタスク一覧で右クリック →「回答して進める」からも再開できます。

`taskqueue add` の応答には `data_dir` が入ります。登録したジョブ ID と `data_dir` をセットで報告してください。ダッシュボードにジョブが見えない場合は、まずダッシュボードのタイトルに表示されたデータディレクトリと照合します（LLM が別のコア／データディレクトリに登録した場合は、そのダッシュボードには出ません）。`hidden: true` は尊重され、既定では一覧に出ません。ただし `hidden` は Hancho 内部のジョブ用なので、外部（CLI / MCP / LLM）から登録するジョブには付けないでください。見えないときは設定の「hidden タスクも表示」を有効にするか、`hidden` を付けずに登録し直します。

### 電源（タスク終了後にサスペンド / シャットダウン）

```powershell
hancho-cli.exe power suspend  --after-job <id> [--delay-sec 30] [--hibernate] [--dry-run]
hancho-cli.exe power shutdown --after-job <id> [--delay-sec 30] [--dry-run]
hancho-cli.exe power cancel
hancho-cli.exe power status
```

- `--after-job <id>` を省くと、指定秒後にすぐ実行（既定 3 秒）。
- 対象ジョブと、他の全ジョブ（running / waiting / pending）・Hancho 管理プロセスがアイドルになってから猶予（既定 10 秒）が始まる。新しい仕事が始まるとカウントダウンは取り消される。
- `--dry-run` で実行内容だけ確認できる。
- ジョブ登録時の `"suspendWhenDone"` / `"shutdownWhenDone"` でも同じ。両方 armed なら shutdown が勝つ。`--hibernate` は suspend のみ。
- シャットダウンには OS のシャットダウン権限が要る。拒否されたら Hancho を管理者として起動する。
