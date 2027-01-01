### ビヘイビアツリー（結果で分岐）

```powershell
hancho-cli.exe bt validate --file plan.json
hancho-cli.exe bt start --file plan.json
hancho-cli.exe bt wait --id <btid> --timeout-ms 600000
hancho-cli.exe bt get --id <btid> --compact
hancho-cli.exe bt retry --id <btid> --from <node>
```

複数のツリーを動かすときは、ツリーごとではなく 1 本の待機で見張る。

```powershell
hancho-cli.exe bt wait --all --timeout-ms 600000                       # 最初の変化で終了。終わったツリーと escalate したツリーをすべて ready[] に返す
hancho-cli.exe bt wait --all --since-map '{"bt-a":5,"bt-b":7}'        # ready/others の version を渡すと、見たツリーではもう返らない
hancho-cli.exe bt wait --all --follow                                    # すべてのツリーが終わるまで、変化のたびに JSON を 1 行出す（見張り役向け）
```

test → 失敗なら修正 → 再ビルド → 再テスト、の例:

```json
{ "id": "test-fix-retest", "cwd": "D:/repo",
  "root": { "type": "fallback", "children": [
    { "type": "job", "id": "initial_test", "command": "ctest --test-dir build --output-on-failure",
      "summary": "Run tests", "timeoutSec": 300 },
    { "type": "sequence", "children": [
      { "type": "worker", "id": "fix", "engine": "claude",
        "prompt": "Tests failed (exit ${initial_test.exitCode}, log ${initial_test.logFile}). Fix the bug without changing test expectations.",
        "summary": "Fix failing tests", "timeoutSec": 900 },
      { "type": "job", "id": "rebuild", "command": "cmake --build build --config Release",
        "summary": "Rebuild after fix", "timeoutSec": 600 },
      { "type": "job", "id": "retest", "command": "ctest --test-dir build --output-on-failure",
        "summary": "Re-run tests", "timeoutSec": 300 }
    ]}
  ]}
}
```

ノード: `exec`（旧名 `job`。単一 `command` または `batch: [{"id":"a","command":"..."}, ...]`（任意で `maxConcurrency` 既定 4・`failFast` 既定 `false`）で 1 ジョブ・1 試行の並列実行に対応し、各結果を `${<node>.result}` で参照可能） / `agent`（旧名 `worker`） / **`task`**（Hancho のタスクを丸ごと実行） / **`taskgraph`**（複数のタスクを依存関係の順に実行） / `probe` / `wait` / `set` / `escalate` / `fail` / `succeed`。複合: `sequence` / `fallback` / `parallel` / `if` / **`catch`** / **`foreach`**（glob のファイルごとに `do` を展開、`exclude` 対応）。装飾: `retry` / `repeat` / `invert` / `forceSuccess` / `forceFailure` / `timeout`。条件: `fileExists` / `fileNewer` / `outputMatches` / `exitCode` / **`failure`** / `jsonValue` / `var` / `nodeState`。変数: `${name}`、`${<node>.state|exitCode|logFile|jobId|runs}`、`${<worker>.result}`、`${<escalate>.answer}`、失敗診断の `${<node>.failureClass|failureSummary|likelyCauses|suggestedAction|retryAt|engine|model}`。詳細は `doc/bt-spec.md`。

#### `task`: タスクを丸ごと 1 ステップにする

```json
{ "type": "sequence", "children": [
  { "type": "task", "id": "impl",    "taskId": "task_12", "timeoutSec": 21600 },
  { "type": "task", "id": "release", "taskId": "task_13" }
]}
```

- `mode: "run"`（既定）は、タスクの未開始カードをカード番号順に 1 枚ずつ始める。`after` のないカードも、`--after-planned` で追加したカードも含む。`mode: "wait"` は何も始めず、終わるのを待つだけ。
- タスクが成功するか `succeeded` で閉じられると、ノードは成功する。失敗するのは、タスクが失敗した（`task_failed`。1 枚が失敗し、ほかに動くものがない時点でも）、取り消された（`cancelled`）、`timeoutSec` を過ぎた（`timed_out`）、実行できない（`task_error`: id がない、循環、カードを開始できない）とき。`catch` ではこのクラスを使う。`${<node>.state}` と `${<node>.taskId}` が入る。
- タスク自身の `after` も守られ、ノードは先行タスクを待つ（`force: true` なら待たない）。タスクの中で始められるものがなければ、60 秒後に `stalled` で失敗する。
- この方法で始めたカードは、`--after` と同じく無人で動く。`escalateFallback` を付けておかないと、supervisor への質問でカードが失敗する。
- ツリーの取り消しや時間切れの後は、新しいカードを始めない。すでに動いているカードは続く。
- `bt retry --from <node>` はタスクを見直すだけなので、先に失敗したカードを直すか `direction redo` する。`task` ノードを `retry` や `repeat` で囲んでも同じで、終わったタスクは再実行せず、その結果を使う。
- ひな形は `bt template task-orchestrator --json`。

#### `taskgraph`: 依存関係のある複数のタスク

```json
{ "type": "taskgraph", "goal": "task_70", "tasks": [
  { "taskId": "task_65" },
  { "taskId": "task_68", "after": ["task_65"] },
  { "taskId": "task_70", "after": ["task_68"], "mode": "wait" }
]}
```

- タスクどうしに依存関係があるときに使う。依存関係はツリーと一緒に保存され、Core を再起動しても残る。タスクの intent に文章で書いた前提は依存関係にならず、Hancho は守らない。
- 各タスクは、`after` のタスクがすべて成功すると始まる。独立したタスクは同時に動くので、同じフォルダでビルドするなら `buildResource` を設定するか、`after` を足す。`tasks` に書く順番は関係ない。
- `goal` は最後のタスクで、その結果がノードの結果になる。ほかのどのタスクからも依存されていない唯一のタスクでなければならない。そのようなタスクが 1 つだけなら省略できる。
- 途中のタスクが失敗すると、新しいタスクは始まらず、ノードはそのタスクの失敗クラス（`task` を参照）ですぐ失敗する。すでに動いているタスクは続く。`bt retry --from <そのタスク>` でグラフの続きを動かす。
- 始めたグラフのタスクと依存関係は変更できない。新しいツリーを始める。
- 各要素には、`task` と同じ `mode`、`timeoutSec`、`force`、`summary` も書ける。手作業で進めて閉じるタスクなど、カードのないタスクには `"mode": "wait"` が必要。付けないと、60 秒後に `stalled` で失敗する。
- 循環、グラフにないタスクへの `after`、同じタスクの重複、存在しないタスク id は、`bt validate` と `bt start` が拒否する。各タスクの手順名はタスク id になる（例: `bt retry --id <bt> --from task_68`）。
- 順番を守るのは、このツリーの中だけ。だれが始めても先行タスクを待たせたいときは、`task update <id> --after <t1,t2>` を使う。

#### ツリーの失敗・やり直し・一時停止

- `bt retry --id <btid> --from <node>` は、そのノードと後続をやり直す。前の手順に、取り消しで止まったものがあれば、先にそれを実行し直す。失敗したものがあれば拒否され、エラーに使うべき `--from` が出る。閉じたカードでは拒否されるので、先に `direction reopen <dir_id> --reason "..."` で開き直す。ツリーが実行中か回答待ちの間は拒否される。
- ツリーが回答待ちの間にカードを `direction close` で閉じると、その待ちは終わる。ツリーは先へ進まず、もう一度聞くこともない。
- `catch` の handler ごとに `maxRetries` を指定でき、`onExhausted: "fail"` を付けると `otherwise` に進まずそこで失敗する。一致した handler が変数を設定するだけだと **成功** で終わる。回復していないなら `fail` ノードで終える。`card`・`card-sequence`・`resilient-agent` テンプレートは、ハングと権限の失敗でそうしている。古いテンプレートから作った自分の BT も確認する。
- クラス `timed_out` は、`timeout` ノードの時間切れ（または `task` ノードの `timeoutSec` 超過）。`exec` や `agent` が自分の `timeoutSec` を過ぎたときは `timeout`。`catch` では正しいほうを指定する。
- クラス `stalled`: 実行中のツリーが 60 秒間進めなかったときに Hancho が送る。handler は `"class": "*"` でも再試行せず、gate から直接 supervisor に渡る。`bt.unattended` が `"1"` か、gate がないツリーは、理由付きで失敗する。
- `bt pause` はツリーとそのキューを止め、誰が止めたかを記録する。再開の規則は `02-supervisor-rules-ja.md` の「一時停止は原因を直さない」を参照。

#### BT を書くときはハング対策を最初から入れる

ハングしてから気付くのではなく、BT を書く時点で監視・退避・エスカレーションを組み込む。手順:

1. **`bt template resilient-agent` から始める**（ww カード列なら `card-sequence`）。 `<...>` プレースホルダを実値に置き換える。テンプレートには `defaults.agent.idle` / `probe: true` / `engines` + `switchEngineOn` / `catch` / `escalate` が最初から入っている。`hancho-cli.exe bt template resilient-agent --json` で実物を取得できる。
2. **`bt validate --strict` で警告ゼロにする。** `bt validate` の `warnings[]` はそのままでは検証成功なので、`--strict`（MCP `bt_validate` の `strict: true`）でエラーに昇格させてから直す。`no_hang_watch` / `opencode_without_model` / `unguarded_worker` / `engines_without_switch` / `switch_without_engines` / `engine_not_permitted` / `unswitchable_command` / `escalate_without_takeover` / `permit_not_approved` / `fix_class_without_blame` / `blame_before_worker` が主な警告。
   - **修正失敗の切り替えも最初から組む**: `switchEngineOn` に `{"class":"fix_no_progress","after":1}`・`{"class":"fix_failed","after":2}`・`{"class":"root_cause_not_found","after":1}` を入れ、テスト `job` に `"blame": "<worker id>"` を付ける（`fix_*` があるのに `blame` がないと `fix_class_without_blame` 警告になる）。
   - worker には `switchLimits`（既定 `maxCandidates: 3`, `stopOnSameSymptom: true`）で切り替え上限を設け、プロンプトには原因不明時の `HANCHO-RESULT: root_cause_not_found` と `PC_BT_RESULT_FILE` への `handoff` 出力を指示しておく。
3. **候補は承認済みのリストから選ぶ。** worker の候補は `llm list --list worker`、escalate の代理回答 (`fallback`) は `llm list --list consult` にあるものだけを使う。足りなければ `llm add --list <l> --engine <e> --model <m> --reason "..."` で提案し、ユーザーに承認をもらってから使う（ダッシュボードの LLM ページで承認してもらうか、チャットで確認して `llm approve --list <l> --engine <e> --model <m> --user-said "<ユーザーの言葉>"` で記録する）。MCP は `llm_list` / `llm_add` / `llm_remove` / `llm_set_enabled` / `llm_approve`。
4. **必要なら事前確認する。** `worker probe`（1 行、`hancho-cli.exe worker probe --engine <e> --model <m> --json`。MCP `worker_probe`）で「1 行返すだけ」の最小プロンプトを走らせ、共有の故障状態は `worker health`（MCP `worker_health`）で見る。本番起動前に壊れたエンジンを除外できる。
5. そのうえで `bt start` → `bt wait --id <btid> --timeout-ms 600000` → `bt get --id <btid> --compact` で監視する。

worker ノードの `engines` / `switchEngineOn`、`probe` 葉、`{engine}` / `{model}` プレースホルダ、`needs` による権限宣言の詳細は `doc/bt-spec.md` および `hancho-cli.exe bt template resilient-agent --json` を参照。

`wait_for` について: BT の `probe` は LLM エンジンの疎通確認、`cond`（`outputMatches`）は完了済みタスクキュージョブのログに対する同期評価であり、BT は常駐の対話プロセス（`start_process` セッション）を持たないため、ブロッキング待機は設けていません。サーバーや REPL の出力待ちには Supervisor または `exec` スクリプトから `hancho-cli wait --wait-for` / `send --wait-for`（MCP `wait_process` / `send_process_input`）を使ってください。

### ルーチン（名前付き BT）

```powershell
hancho-cli.exe routine list
hancho-cli.exe routine show smoke-all
hancho-cli.exe routine check smoke-all
hancho-cli.exe routine run smoke-all --wait --timeout-ms 3600000
hancho-cli.exe routine run smoke-all --task 123 --wait --timeout-ms 3600000  # 既存タスクに追加（--task なしなら新規タスクを作る）

# LLM に作らせる／直させる（結果は提案。承認するまで run できない）
hancho-cli.exe routine ask "全スモークを流して" --name smoke-all
hancho-cli.exe routine show smoke-all            # 提案・差分・ドライラン・rationale を確認
hancho-cli.exe routine approve smoke-all --user-said "承認する"
hancho-cli.exe routine reject smoke-all --reason "不要になった"

# 過去の BT から登録（人手は承認済み）
hancho-cli.exe routine save --name from-past --from-bt <btId>

# 定期起動する（この PC の時刻。Core が動いている間だけ）
hancho-cli.exe routine schedule smoke-all --daily 02:00
hancho-cli.exe routine schedule smoke-all --weekly mon,wed,fri --at 09:30 --catch-up on
hancho-cli.exe routine schedule smoke-all --every 60      # 分
hancho-cli.exe routine schedule smoke-all --off           # 設定は残して止める（--on で再開）
hancho-cli.exe routine schedules                          # 次回の起動と前回の結果
hancho-cli.exe routine unschedule smoke-all

# 過去の実行とログ
hancho-cli.exe routine history smoke-all
hancho-cli.exe routine log smoke-all --lines 100          # 最新の実行。別の実行は --run <runId>
hancho-cli.exe routine delete smoke-all                   # 定義は .removed/ に移り、定期起動も消える
```

定期起動: 設定できるのは承認済みのルーチンだけ。ユーザーに頼まれたときだけ設定する。1 つの定期起動の実行は、すべて 1 つのタスクの direction になる。前の実行が続いている間は、その回を見送る。2 分を超えて過ぎた回（Core の停止、PC のスリープ）は見送る。`--catch-up on` なら、何回分過ぎていても後で 1 回だけ実行する。設定は `<data-dir>/routine-schedules.json` に保存され、設定画面の「ルーチン」タブでも変更できる。同じタブで実行履歴とログも見られる。定期起動・履歴・ログ・削除の MCP ツールはないので、CLI を使う。

定義は `<cwd>/.hancho/routines/<name>.json`（project）または `<data-dir>/routines/<name>.json`（data）。実行ごとに `<name>-<yyyymmdd-hhmmss>` の ID が付き、ジョブ ID は衝突しない。実行は `--task` / `task` のタスクにぶら下がる 1 つの direction で、省略時はタスクを自動生成し、応答と実行記録に `taskId` が入る。MCP は `routine_list` / `routine_show` / `routine_run` / `routine_save` / `routine_check` / `routine_ask` / `routine_approve` / `routine_reject`。入力ファイルの変更で `stale` になっても実行は止まらないが、失敗した場合は triage の `routine_stale_failure` カード（`update_routine` 推奨）が出る。`update_routine` を選ぶと `routine ask`（直す）が起動し、結果は承認待ちの提案になる。

`routine ask` の依頼は `routine-ask` キューの worker ジョブとして登録され、`worker` LLM リスト（rank 順、故障中はスキップ、空なら既定エンジン＋警告）で実行される。 worker の出力は厳格 BT 検証・`foreach` ドライラン・ChainGuard で検査され、不合格なら 1 回だけ直させる。合格した定義は `<dir>/.proposals/<name>.json` に `status: proposed` で保存され、更新提案の間も承認済みの旧版で `run` できる。人手の `routine save`（CLI／ダッシュボード）は承認済み、MCP の `routine_save` は提案になる。ルーチンの詳細オプションは `hancho-cli.exe help --json` または `hancho-cli.exe routine --help` を参照。

### `escalate`（supervisor が呼ばれる唯一の場所）

枝を止め、`waitForLLM(SV)`（`fallback` / `consult` 代理 LLM の応答待ち中は `waitForLLM(Auto)`。旧表記 `waitingForLlm` は互換エイリアス）にして自己完結の判断パケットを返す（`intent`、question、guidance、expect、ノード位置、`include` で指定したログ・変数・ファイル）。`waitForLLM(Auto)` の代理 LLM が全候補失敗・出力不正・起動拒否等で完了できなかった場合は、`bt.unattended == "1"` でない限り `waitForLLM(SV)` にフォールバックして supervisor の介入を待つ。`bt resume` で答えると、回答と理由がノードに記録される。

```json
{ "type": "escalate", "id": "pick-fix",
  "question": "Build failed twice with the same error. Which recovery should I take?",
  "guidance": "Prefer the smallest change that keeps public APIs stable.",
  "expect": ["pin-dependency", "revert-last-commit", "stop"],
  "include": { "logs": ["build"], "vars": ["attempt"], "lines": 80, "maxBytes": 8192 },
  "timeoutSec": 1200,
  "fallback": { "afterSec": 900, "engine": "claude", "model": "sonnet" } }
```

```powershell
hancho-cli.exe bt wait --id <btid> --timeout-ms 600000   # waitForLLM(SV) / waitForLLM(Auto) + escalation packet
hancho-cli.exe bt resume --id <btid> --node pick-fix --answer "pin-dependency" --rationale "Keeps API, isolates the regression."
```

- 機械的に決まることは conditions に任せ、escalate は本当に判断が必要なときだけ使う。
- `expect` で回答を制限できる。`fallback` は無回答時に worker が代わりに決める。`timeoutSec` は待ち上限。
- `--rationale` は必須。「止める」と判断したらそう答え、無理に成功させない。

### `run_agent`（agent LLM に1件任せる）

MCP `run_agent`（別名: `run_worker`）は agent を1つ起動し、終了までブロックして最終結果だけを返す（`result`、`success`、`exit_code`、`state`、`total_tokens`、`cost_usd`、`stream_file`、`log_file`）。引数は `cmd`、`name`、`cwd`、`timeout_sec`、`engine`（別名: `agent_type`。`claude` / `agy` / `opencode` / `auto`）。`wait_ms` で待ち切れなければ `wait_agent <id>`（別名: `wait_worker`）で続きを待つ。複数ステップならキューか BT を使う。
