# Hancho の direction と BT / BT 仕様

この文書は v0.10.2 時点の実装を基準に、Hancho の `direction`（指示）とビヘイビアツリー（BT）の関係、および BT 定義の仕様を説明する。用語の詳細は `doc/terminology.md` / `doc/terminology-ja.md` を参照。

## 1. 階層モデル

```
task       依頼・意図・経過ログ
 └ direction  キューへの1回の登録（BT 1本、または taskqueue add 1回分）
    └ job     1プロセス=1コマンド
       └ attempt  1試行
```

- `direction` は状態を保存せず、配下の job / BT から毎回導出される（後述のキャッシュは表示・通知用）。
- BT は `direction` の「実行本体」であり、1 本の BT が 1 つの direction に対応する。

## 2. direction と BT の関係

### 2.1 登録

`BtManager::Start`（`src/bt_manager_api.cpp`）は BT 定義を受け取ると:

1. `taskId` が空なら `BT: <summary>` というタスクを自動作成して定義へ注入する（`BtManager::Start`）。
2. `BehaviorTree::LoadDefinition` で `taskId` / `directionId` を読み込む。
3. `TaskQueueManager::EnsureBtDirection(btId, directionId, taskId, title, origin, ..., triage)` を呼び、direction レコードを作成または更新する。
4. direction レコードには `kind: "bt"`、`btId`、`taskId`、`title`、`origin`、`supersedes`（ある場合）が保存される。
5. 得られた direction id を `tree->SetDirectionId()` で BT へ戻す。

`taskqueue list` は実行中の BT について仮想行 `direction:<dirId>`（旧形式 `group:<btId>`）を生成し、未開始ノードを `planned` 行として出す。これらは保存されず、BT が進むと消える。

### 2.2 状態の導出（`DirectionStateLocked`, `src/taskqueue.cpp`）

優先順位は次のとおり。

1. `closed` レコード → `closed`
2. `supersededBy` がある → 置き換え先（head）の状態を再帰的に返す
3. `btId` があり `btState` キャッシュまたは状態ファイル `<logs>/behaviortrees/<btId>.json` がある → その BT 状態
4. `direction_id` が一致する job がある → `ComputeTaskState`（最新系譜が全成功なら `succeeded`）
5. 自分を `supersedes` する子 direction がある → 子の状態を集約
6. BT 紐付きでタスク状態が参照可能なら、自分を除いたタスク状態を継承
7. 以上が無い場合 → カードは `planned`、BT 紐付きは `open`

`planned` は「未開始のカード direction」だけに使い、BT に紐づく direction には使わない。

### 2.3 状態変更の伝播

- job / attempt の状態が変わると `RefreshJobStateChainLocked` が direction 状態を再計算する。
- direction 状態が実際に変わったときだけ direction レコードの `state` と `rev` を更新し、`direction_finished` をタスクログへ書く。
- 続けて task 状態を再計算し、変更時のみ保存する。
- task 状態が変わると、その task に属する direction も再計算する（双方向伝播）。
- 状態が変わらなかった場合は rev もイベントも発行しない。

BT 側も `SaveStateFileLocked` 時に `SetDirectionBtState` で `btState` / `btDetail` を direction へ書き込むため、状態ファイルが消えても BT 状態が direction に残る。

### 2.5 手動の終わらせ方と次のカード（R7）

前のカードが成功で終わったら、終わり方（自動・手動）によらず、`--after` で待つ次のカードが始まる（`doc/core-invariants.md` の R7）。
これを `BtManager` が一括で行う。TaskQueueManager のメソッドを直接呼ぶ経路は、次のカードを始めない。

| 操作 | 入口 | 動き |
|---|---|---|
| `direction close --result succeeded` | `BtManager::CloseDirection` | 閉じた後、`NotifyDirectionClosed`。成功なら `TriggerAutoRun` |
| `direction close`（その他の結果） | `BtManager::CloseDirection` | `NotifyDirectionClosed`。待ちを終えるだけで、次のカードは始まらない |
| `direction force-state --state succeeded` / `--state closed --result succeeded` | `BtManager::ForceDirectionState` | 強制したあと、成功なら `NotifyDirectionClosed` で次のカードが始まる |
| `direction force-state --state closed`（成功以外） | `BtManager::ForceDirectionState` | 待ちを終えるだけ。次のカードは始まらない |
| 監督の triage 判断で閉じる（結果が成功） | `TriageManager::DecideInternal` → `BtManager::NotifyDirectionClosed` | 成功なら次のカードが始まる。判断の記録は今までどおり |
| `direction force-state --state failed` / `cancelled` | `BtManager::ForceDirectionState` | 何もしない（次のカードは始まらない） |

- `NotifyDirectionClosed` は、そのカードの木が `waitForLLM(...)` または `waitingForUser` で答えを待っていれば、`BtManager::Cancel` で待ちを終える。木の状態は `cancelled` になり、ジョブは作らない。カードは閉じた結果（`closed` と結果）のまま表示される。
- `NotifyDirectionClosed` は `TaskQueueManager` や `TriageManager` のロックを持ったまま呼ばない。
- `--after-planned` で追加したカードは、状態変更や閉じ方が成功でも自動では始まらない（`direction run` で始まる）。

### 2.4 系譜

- direction レコードの `supersedes` / `supersededBy` でやり直しのつながりを表す（`direction redo`）。
- 置き換えられた direction は head の状態を報告するため、古い run の `cancelled` がタスク状態を引きずらない。
- 現状の BT 定義には `supersedes` を書くフィールドが無い。系譜は direction / job の操作で表現する（今後の拡張点）。

## 3. BT 定義のトップレベル

```json
{
  "id": "my-bt",
  "summary": "説明",
  "intent": "意図（escalation packet に載る）",
  "cwd": "D:/work/proj",
  "taskId": "task_1",
  "directionId": "dir_3",
  "taskqueue": "bt-my-bt",
  "notifyFile": "notify.json",
  "limits": { "maxNodeRuns": 200, "maxWallSec": 86400 },
  "defaults": { "agent": { "idle": { "firstEventSec": 180, "outputSec": 600 }, "probe": true } },
  "vars": {},
  "root": { "type": "sequence", "children": [] }
}
```

- `cwd` を省略すると、投入者の作業ディレクトリで実行される。
- `taskqueue` 省略時は `bt-<id>`。
- `defaults.agent`（旧名 `defaults.worker`）は idle / probe の既定値。`defaults.exec` も使用可。
- `limits.maxWallSec` に達するとツリーは `limitExceeded` で失敗する。

## 4. ノード種別

| type | 用途 | 主なフィールド |
| --- | --- | --- |
| `sequence` | 子を順番に実行、最初の失敗で停止 | `children` |
| `fallback`（別名 `selector`） | 子を順番に実行、最初の成功で終了 | `children` |
| `parallel` | 子を並列実行 | `children` |
| `if` | 条件分岐 | `cond`, `then`, `else` |
| `catch` | 失敗ハンドラ | `child`, `handlers`, `otherwise`, `maxRetries` |
| `retry` / `repeat` | 繰り返し | `max`, `delaySec`, `child`, `until` |
| `foreach` | glob 展開して繰り返し | `glob`, `as`, `mode`, `do` |
| `invert` / `forceSuccess` / `forceFailure` | デコレータ | `child` |
| `timeout` | 子に制限時間（秒）。過ぎると子を止め、失敗クラス `timed_out` で失敗する。`exec` / `agent` 自身の `timeoutSec` を過ぎたときのクラスは `timeout` で、別のもの | `child`, `sec` |
| `exec`（旧 `job`） | 1コマンド | `command`, `timeoutSec`, `success`, `blame`, `engines` |
| `agent`（旧 `worker`） | LLM ワーカー | `prompt`, `model`, `timeoutSec`, `engines`, `outputSchema` |
| `task` | Hancho のタスクを丸ごと実行、または完了待ち（4.5） | `taskId`（別名 `task`）, `mode`, `force`, `timeoutSec` |
| `taskgraph` | 複数のタスクを依存関係の順に実行（4.6） | `tasks`, `goal` |
| `probe` | エンジン健全性チェック | `engine`, `model` |
| `wait` | 待機 | `sec` |
| `set` | 変数設定 | `var`, `value` |
| `escalate` | supervisor への判断依頼 | `question`, `guidance`, `expect`, `include`, `timeoutSec`, `fallback` |
| `fail` / `succeed` | 明示的な terminal | — |
| `subtree` | 別 BT の埋め込み。**未対応**（名前だけ予約。使うと `subtree is not supported yet` のエラーになり、木は開始されない） | — |

#### blame された agent へのエラー・フィードバック

- `exec` の `blame` で指定した agent が失敗したとき（失敗クラスは `exit_nonzero` / `success_check_failed` のみ。環境系と `build_collision` は対象外）、その agent の次回実行 prompt の末尾に、失敗した step 名・終了コード・ログパス・エラー抜粋（4000 バイト以内）を追記する。
- その step が成功すると追記は消える。追記は保存・復元される。
- 同じ signature（`BuildJobFailSignature`）が連続したときは `repeatedFailure: <step>` で失敗させ、agent を再実行せず gate も呼ばない。これは `cause: "impl_feedback"` の handler を持つ catch だけに適用される。
- `card` テンプレートは、この失敗を `impl_feedback` handler（`maxRetries: 1`）で 1 回だけ再実行する。その後も失敗すれば、従来どおり `otherwise`（gate）に進む。

条件として使えるノード: `fileExists`, `fileNewer`, `outputMatches`, `exitCode`, `jsonValue`, `var`, `nodeState`, `failure`。`failure` は失敗診断の `class` / `cause` で一致させる。

### 4.1 exec / agent の success 判定

`success` オブジェクトで指定する（既定は終了コード 0）。

- `exitCode`
- `outputRegex`（ログ末尾 200 行）
- `filesNewer`（試行開始時刻より新しいファイル）
- `testReport`（JUnit/NUnit XML）
- `contentFile` + `contentRegex` + `minBytes`（`contentRegex` は必須。ファイルだけで判定するなら `contentFileOnly: true`）
  - 結果ファイルの形式: 1 行目は `Status: DONE` / `Status: BLOCKED` / `Status: FAILED` のいずれか、最終行は `<!-- hancho:report-complete -->`。
- `engineResult`（LLM の最終結果がエラーでないこと）

`idle` は `outputSec` と `cpuSec` の両方を指定する。`firstEventSec` は起動直後の無出力を `startup_hang` として早期失敗にする。

### 4.2 エンジン切り替え / fallback

- `engines`: `[{"engine":"agy","model":"..."}, ...]` の承認済み候補。
- `switchEngineOn`: `startup_hang`, `auth_error`, `probe_failed`, または `{"class":"fix_no_progress","after":1}` のような閾値付きクラス。
- `escalate.fallback`: `{"afterSec": 900, "engine": "...", "model": "..."}`。`consult` リスト等の承認済み候補を順番に代理回答させ、全候補が失敗・出力不正・起動拒否・全員 down の場合は `bt.unattended == "1"` を除き `waitForLLM(SV)` へ戻って supervisor の判断を待つ。

### 4.3 escalate

`escalate` だけが判断を待つ。待つ相手は `responder` で決まる。
- `responder` 未指定、または `"llm"`: 通常は状態 `waitForLLM(SV)`。supervisor LLM が `bt resume` で回答する（旧 `waitingForLlm` は互換エイリアス）。
- 同じ `responder: "llm"` でも、Hancho が `escalateFallback` / `consult` リストの代理 LLM を起動して回答を待っている間は状態 `waitForLLM(Auto)` になる。代理 LLM が全候補失敗・出力不正・起動拒否等で完了できなかった場合は、`bt.unattended == "1"` のときだけノードを失敗させ、それ以外は `waitForLLM(SV)` にフォールバックする（`escalateDeadlineMs` は解除され、supervisor 待ちを維持する）。
- `responder: "user"`: 状態は `waitingForUser`。LLM が人の判断が必要と指定した枝だけがこの状態になる。人が承認または回答して再開する。
- どちらの状態でも、人はダッシュボードの「手動で回答」からいつでも割り込める。
- 不明な値は読み込みエラーになる。

既定の `timeoutSec` は 1200 だが、テンプレートでは 600 を明示している。期限切れ時は `expect` に `stop` があれば自動で `stop` を回答し、無ければ `escalationTimeout` で失敗する。

判断パケットには `intent` / `question` / `guidance` / `expect` / 実行経路 / `include` で指定したログ末尾・失敗診断・変数・ファイルが入る。`bt resume --answer <a> --rationale "..."` で回答する。`takeover` は常に合法。`include` は必要最小限にする。

`takeover` の動作は、BT がカード（`direction add` で作ったもの）のものかどうかで違う。

- **カードの BT**: BT はその gate で `cancelled` として終わり、残りのステップは動かない。カードは引き取り中（`running`、`takeover.state = working`）になり、`direction close` で結果を記録するまで、後ろのカードは始まらず、BT の再試行・再開始も断られる。`succeeded` で閉じると、後ろのカードが始まる。
- **カードではない BT**: gate は成功として通過し、次のステップへ進む（`<gate>.answer` は `takeover`）。
- **自動の LLM の回答が `takeover` のとき**: 自動の LLM は作業できないので、回答として受け付けず、監督 LLM の応答待ち（`waitForLLM(SV)`）に移る。`unattended` のときは失敗になる。

パケットのログ（`include.logs`）は、先頭に `bt.failedStep`（失敗した step）のログを必ず入れる。`include.logs` に書かれていなくてもよい。同じノードは 1 回だけ入る。失敗した step の診断（`include.diagnostics`）も同じ順で入る。失敗した step のログは既存のダイジェスト処理とバイト上限で切り詰める。`card` テンプレートの `include.logs` は空（以前は `["impl"]`）。impl が失敗したときは、その impl のログが先頭の失敗 step として入る。build / test が失敗したときは、impl のログは入らず、失敗した build / test のログが入る。`card-sequence` には impl の step がなく、カード step（`card_<id>`）自身が失敗 step になる。

`question` / `guidance` は `${...}` 展開される。テンプレートでは `${bt.failedStep}`, `${bt.failedExitCode}`, `${bt.failedClass}`, `${bt.failedDurationSec}`, `${bt.failedLogTail}` を使って実際の失敗を埋め込む（未設定時は空文字）。
`bt.failedLogTail` は失敗した step のログの直近 8 行（空行を除く）/ 最大 2000 バイト。Hancho の終了バナー（`=` の罫線、`[Hancho] Process Exited`、`Exit Code`、`End Time`、`Uptime`、`Done File`）は数えない。それ以外が 1 行も残らない場合は、従来どおりログ末尾 8 行を使う。

### 4.4 変数

`${name}` で展開する。主な組み込み変数:

- `bt.id`, `bt.runs`
- `${<node>.state}`, `.runs`, `.exitCode`, `.failureClass`, `.failureSummary`, `.likelyCauses`, `.suggestedAction`, `.retryAt`, `.engine`, `.model`, `.logFile`, `.jobId`, `.resultFile`, `.start`, `.answer`
- `${<node>.output.<jsonPath>}`（ワーカーの JSON 結果）
- `${foreach:...}`（起動時に展開）
- `${t.*}`（foreach の別名フィールド）

`{engine}` / `{model}` は LLM exec コマンド用のプレースホルダで、起動時に置換される。

### 4.5 task（タスクを 1 ステップにする）

| フィールド | 意味 |
| --- | --- |
| `taskId`（別名 `task`） | 対象のタスク。必須。`${var}` を展開する |
| `mode` | `"run"`（既定）: 未開始カードを番号順に 1 枚ずつ始める。`"wait"`: 何も始めず待つ |
| `force` | true なら、対象タスクの `after`（先行タスク）が未完了でも始める。カードどうしの `after` は常に守る |
| `timeoutSec` | 制限時間。省略すると、木の `maxWallSec` だけが上限 |

- BT コア（`BehaviorTree`）は待ちを記録するだけで、プロセスは起動しない（`TaskWaits`）。`BtManager::RunTaskNodePass` が `TimerLoop` から `mutex_` の外でタスクを見て、カードを始め（`CardRun`）、終わったら `FinishTaskWait` でノードを終える。木やタスクが変わったときはすぐ、それ以外は 1 秒ごとに見る。
- 成功: タスクの状態が `succeeded`、または `succeeded` で閉じられた（`after` と同じ判定）。
- 失敗クラス: `task_failed`（タスクの失敗、`succeeded` 以外で閉じた、または、動いているものがなく失敗したカードがある）、`cancelled`、`timed_out`、`task_error`（タスクがない、木自身のタスクを直接または間接に待つ循環、カードを開始できない）。
- 変数: `${<node>.taskId}`、`${<node>.state}`（終わったときのタスクの状態）。
- 停滞の判断（5.1）: 対象タスクが動ける間は「待ち」。`mode: "run"` で始められるものが何もない（カードもジョブもない、依存が満たせない、先行タスクが失敗した）ときは「止まった」とし、60 秒後に `stalled` の失敗を渡す。
- 木が一時停止中なら、カードを始めず、結果も渡さない。再開後に見直す。木の取り消しや時間切れは、すでに動いているカードを止めない。
- 始めたカードは `--after` の自動開始と同じ無人扱い（`bt.unattended`）になる。
- 待っているタスクと期限は木の状態ファイル（`waitingTaskId`、`taskDeadlineMs`）に残り、Core の再起動後も続く。期限は延びない。

### 4.6 taskgraph（依存関係のあるタスク）

| フィールド | 意味 |
| --- | --- |
| `tasks` | 必須。`{"taskId", "after": [taskId...]}` の配列。`task` の `mode` / `timeoutSec` / `force` / `summary` も書ける |
| `goal` | 代表タスク。ほかのどのタスクからも依存されていない唯一のタスク。1 つしかなければ省略できる |

- 読み込み時に、依存の順に並べた `task` ノードを子として作る。子は `after` のタスクがすべて成功すると始まるので、独立したタスクは同時に動く。同時実行数は既存のキューとエンジンの上限に従う。
- 代表タスクが最後になるので、ノードの成否は代表タスクの成否と一致する。1 つでも失敗すると代表タスクは動けないので、ノードはすぐ失敗し、新しいタスクを始めない。動いているタスクのカードは止めない。
- 開始後に `tasks` / `goal` や中のタスクを変更する操作は拒否する。
- 子ノードの id はタスク id（`${var}` を含むときは付けない）。定義は書いたままの形で木の状態ファイルに残り、Core の再起動後も同じ順番で続く。
- エラー: `tasks` が空、`taskId` の重複、1 つの木の中で同じタスクを 2 つの taskgraph に入れること、グラフにないタスクや自分自身への `after`、循環、`goal` が不正、代表の候補が複数で `goal` がない。
- 存在しないタスク id（`${var}` を含まないもの）は、Core の `bt_validate` と `bt_start` が何も始める前に拒否する。

## 5. 実行と状態

- `bt start --file <json> | --bt <json> [--paused true] [--task <id>]` で登録・開始。
- `bt wait --id <id>` は完了、または `waitForLLM(SV)` / `waitForLLM(Auto)` / `waitingForUser`（escalate）で返る。
- `bt get` は `pendingEstimateSec` と `plannedTasks` を返す。未開始ノードは provisional `planned` 行としてダッシュボード / CLI / Web UI に出る。
- `bt retry --from <node>`、`bt resume`、`bt cancel`、`bt pause` で制御する。
- `bt retry --from <node>` は、同じ sequence / parallel / foreach で `<node>` より手前にあり、実行中にキャンセルされた（`skipped`）手順も先に実行し直す。終わっていた手順はやり直さない。`skipped` の手順が残る sequence は成功にならない。
  - 同じ sequence（sequence モードの foreach を含む）で `<node>` より手前の手順が `failed` のままなら、retry は拒否する（`failed` の手順は先に実行し直されないため、retry しても手順は始まらず、木はすぐ失敗する）。エラーには失敗した手順の名前と、先にやるべき命令を入れる（例: `step 'build' before 'test' failed; use: bt retry --id <id> --from build`）。失敗した枝の中で失敗した手順は、枝の名前ではなく、その手順の名前を入れる。拒否した retry は、木の状態・カウンタ・ジョブ・`bt pause` で止めたキューを変えない（キューの再開より前に判定する）。判定は `BehaviorTree::CheckRetryFrom` の一か所にあり、`bt retry` を呼ぶすべての入口（CLI、IPC、MCP、ダッシュボード、triage）で同じ結果になる。
  - 変わらないもの: `<node>` 自身が失敗していた場合、`--from` を省いた場合、手前の手順が `skipped` や `idle` の場合、`fallback` / `parallel` の手前の `failed` の子、`catch` の中で失敗した手順があっても `catch` が成功した場合。「手で確かめたので進めたい」場合は `direction close` を使う（retry で手順を飛ばすオプションはない）。
  - 閉じたカード（`direction close` 済み）の木では、`bt retry`、`bt resume` の回答、再開始を断る。続けるときは、先に `hancho-cli direction reopen <dir_id> --reason "..."` で開き直す。
  - カードを閉じると、gate で待っている木は `cancelled` として終わる。あとから届いた回答（代理 LLM など）で、閉じたカードの作業が始まらないようにするため。Core が途中で止まった場合は、次の起動時に終わらせる。
  - 上の 2 つは、あとで監査できるように、監査ログ（`<logs>/hancho_YYYY-MM-DD.log`）とタスクの進行ログの両方に残す。木を終わらせたときは `closed_card_tree_ended`（終わらせる前の状態と、close 時か起動時か）、再開を断ったときは `closed_card_restart_refused`。どちらにも木、direction、閉じた結果と時刻が入る（監査ログでは大文字の名前）。
- `bt pause` は木の実行キュー（taskqueue）も止める。止めたのが `bt pause` で、かつ止める前は動いていた場合だけ、キューに `pausedBy`（`bt:<btId>`）と `pausedAtMs` を記録する。この記録はキューと一緒に保存・読込するので、Core 再起動後も残る。再開すると消える。`pausedBy` の無い古いキューファイルは従来どおり読める。
  - `bt retry` は、`bt pause` が止めたキューなら、再開してから retry し、応答に `resumedQueue` と `note` を入れる。
  - `taskqueue pause` などで止められたキュー、または記録が無いキューは、retry を拒否する。エラーにはキュー名と `hancho-cli taskqueue resume <name>` を入れる（黙って再開しない）。
  - キューが止まっている間に開始できない pending の job には `hold_reason` として `queue paused: <キュー名>` が付く。キューを再開すると、この理由は消える。理由は `BtManager` でも `TaskQueueManager::JobHoldReasonLocked` の一か所で決まり、スケジューラが毎 tick 同じ値を書き直すことはない（値が変わったときだけ保存する）。
  - 同じ規則を、木の作業を再開するすべての入口で使う（`PrepareTreeQueueForRestartLocked`）: `bt retry`、`bt resume`（`--answer` を含む）、計画済みカードの `CardRun`（既存の木を開始する場合）、`direction redo --run`（`CardRun` を呼ぶ）。順序は、木に何も変える前にキューを確認し、自分の `bt pause` が止めたキューなら再開して応答に `resumedQueue` を入れる。他人（`taskqueue pause` など）が止めたキューは拒否する。途中で失敗したら、そのキューを `bt:<btId>` として止め直す。
  - `bt start --paused true` で始めた木が止めたキューは、すでに他人が止めていれば所有者を変えない（`bt pause` と同じ）。
- 木の状態の表示: `state` は機械用の値で、`running` のまま変えない。実行中の木のすべての active な job が止まっていて、どれか 1 つに `hold_reason` があるとき、木の応答に `waitingReason`（その理由）と `displayState: "waiting"` を入れ、`bt get --compact` の本文に `waiting: <理由>` の行を足す。カード（direction）の `state` は同じ条件で `waiting`（`waitingReason` 付き）になる。表示は既存の「待ち」の状態を使う。
- 待ちの理由の表示（`hold_reason`）: pending の job には、`hold_reason`（保留理由）か、スケジューラが記録した待ちの理由（`stallCause`: キューが満杯、エンジンの同時実行数上限、リソースを実行中の job が保持、先に待っている job の後ろ、依存先の完了待ち、再試行時刻待ち）のどちらかが必ず付く（規則 R3）。`stallCause` は保存しない。`taskqueue get` / `taskqueue list` / `task show`（`pending_job` の詳細）に出る。人向けの文は `TriageWaitReasonText` で ja / en / es に訳す。
- 状態ファイル: `<data-dir>/behaviortrees/<btId>.json`。イベント: `<logs>/bt-<btId>.events.jsonl`。

### 5.1 止まった作業（stalled）

- 木が `running` のとき、Hancho は保存された状態だけから、毎秒その木が進んでいるかを判断する（`ClassifyBtProgress`、`src/bt_stall.h`）。判断は次のどれか（上から順に、最初に当たったもの）:
  - **進行中（progressing）**: 木の job が 1 つ以上動いている、ノードに未来の時刻がある（`StallWakeMs`、`wait` など）、またはエンジン待ちがある。
  - **待ち（waiting）**: 待っている job が、動いている別の job（依存先、資源の保持者、先に待っている job）を待つ。鎖をたどり、鎖の終わりが止まった作業なら、その最初の原因を示す。
  - **意図的に止めた（stoppedOnPurpose）**: 鎖の終わりのキュー・木・job が一時停止中。誰が・いつから止めたかを示す。エスカレーションしない。
  - **止まった（stuck）**: 上のどれでもない。Hancho は一度だけ扱う。
  - 例外: 木が終わった job の結果を、まだ受け取っていない（キューは終えたが木は一覧に残している）場合は `Undelivered` とし、止まった作業とはしない。その結果は 60 秒後に、キューの実際の結果として木に渡す（LLM の最終回答の抽出は `mutex_` の外で行い、その後で木がまだその job を持つか確かめる）。
- 止まった（stuck）と判断されてから `kStalledAfterMs`（60 秒、テストで変更可能な `stallAfterMs_`）続いたら、一度だけ扱う。扱いは次のとおり:
  - 木の待ちの job があれば、それを `TaskQueueCancelIfPending` で取り消す（まだ pending のときだけ。開始された後なら何もしない）。
  - 木に `stalled` の失敗を渡す。失敗の詳細には理由、job の id、取れる操作（`bt retry`、`bt cancel`、キューの再開）を入れる。木の catch と gate がそのまま引き継ぐ。`stalled` は catch のハンドラで再試行しない。gate に届いた場合は `escalateDirectToSv` で監督 LLM に直接渡す（理由 `escalateDirectReason` も保存する）。無人の木は同じ理由で失敗する。
- 一度だけ: 同じ止まり方は一度しか扱わない。止まりが解けたら（進行中などに変わったら）記録を消す。止まった理由または job が変わった場合は、60 秒を数え直す。
- 計時の例外: 前回見てから 10 秒以上空いた（計算機がスリープした、など）場合は、60 秒を数え直す。
- スケジューラが動いていない、またはプロセス管理がない場合は、何も止まったとは判断しない。
- 保存と読込: 判断は保存された状態と「最初に止まったと見た時刻」だけで行う。Core の再起動後は 60 秒を数え直す。
- 作業中に job も時刻もエンジン待ちも持たないノードの確認（コードを読んで確認）: `exec` / `agent` は job を持つ。`wait` は `waitDeadlineMs` を持つ（時刻として進行中）。`task` は対象タスクが動ける間は「待ち」（4.5）。`retry` は `retryDeadlineMs` を持つ。`probe` は同じ tick で終わるか、エンジン待ちになる（`waitingForEngine`）。`escalate` は `waitForLLM` / `waitingUser` の状態で、`running` ではない。ワークスペースの取得も同じ tick で終わる。複合ノード（sequence、parallel など）は、動いている子の状態に従う。これらのどれも、作業中に止まったと判断されない。
- 成果物: `<data-dir>/behaviortrees/<btId>/results/`。

## 6. routine とテンプレート

- routine は名前付き BT で `<cwd>/.hancho/routines/<name>.json`（project）または `<data-dir>/routines/<name>.json`。`routine run <name>` は実行ごとに `<name>-<yyyymmdd-hhmmss>` の id を作る。
- 組込テンプレート: `resilient-agent`, `card-sequence`, `test-suite`, `card`, `task-orchestrator`。`bt template <name>` で取得できる。
- `<...>` は利用者が置換するプレースホルダ。`{engine}` / `{model}` / `${t.*}` / `${foreach:...}` / `${bt.failed*}` は実行時プレースホルダ。
- テンプレートの `catch` は `fast_exit`（30 秒以内の終了コード 1）を 1 回だけ自動再試行し、その後 `otherwise` の escalate へ入る。`maxRetries: 1`。
- `card` テンプレートの失敗処理（card-task_38-GC-04）:
  - `build_collision`（非エージェントのジョブで、コンパイラ / リンカのエラーがすべて C1083 `Permission denied`、または `.obj` / `.lib` を開けない LNK1104 / LNK1181 のときだけ）は、build を内側の `catch`（`build_guard`）で囲んで 60 秒待ち、build だけを 1 回再実行する。impl は再実行しない。2 回目の衝突は `otherwise` が `"fail"` なので外側の catch へ渡り、gate に入る。
  - `noUsableEngine`（エンジン候補が尽きた impl）は待たない。`do` の `fail` で止め、gate へ渡して報告する（detail に `noUsableEngine: no engine left; stop and report`）。以前の 600 秒 × 6 回の待ちは廃止した。
  - テンプレートの外側 `catch` の `maxRetries` は 8（rate_limited の短い待ち 3 + fast_exit 1 + impl_feedback 等）。rate_limited には `maxRetries: 3`、fast_exit には `maxRetries: 1` を個別に付けた。
- rate_limited の自動待ちと再試行（card-task_39-RL-01）。共有の上限は `src/behavior_tree.h` の `kBtShortRateLimitWaitSec`（60 秒）と `kBtShortRateLimitMaxRetries`（3 回）。テンプレートは同じ値をリテラルで書き、テストで一致を確認している:
  - 短い待ち: 制限の reset 時刻（`failureDiagnostic.detail.resetsAtEpochSec`）が分かっていて、今から 60 秒以内なら、同じエンジン・同じモデルのまま待って再試行する。1 つのステップで最大 3 回。外側の `catch` に、60 秒以内の `wait` と `thenRetry` で受けるハンドラがあるときだけ行う。受けるハンドラが無い木では、待たずに次の候補へ切り替える。4 回目の短い制限は、通常の制限と同じく次の候補へ切り替える（連続カウントは `switchFailCounts["rate_limited_short"]` で、エンジン切替で 0 に戻る）。
  - それ以外（reset が 60 秒より先、プラン上限の窓、reset 時刻が不明、種類が不明）は、すぐ次のエンジン候補へ切り替える。切替先は別プロバイダー（別のエンジン名）を先に選び、同じエンジンの候補は後回し。`switchFailCounts` / 承認済みでない候補 / down 扱いのエンジンは飛ばす。
  - 候補が残っていなければ待たずに止めて報告する（detail に試したエンジン候補と、分かっていれば reset 時刻。`rate_limited: reset is not short and no engine is left; stop and report`）。エンジンの回復は待たない。
  - 短い待ちでは、そのエンジンを down とは記録しない。
  - 対象は LLM を動かすジョブ（worker / agent）の rate_limited だけ。
  - 利用者がツリーに書いた `wait` ノード、`defer` / `retry` の設定は長さに関係なくそのまま動く。catch のハンドラに書いた 60 秒より長い `wait` も、利用者の意図とみなしてそのまま待つ。60 秒以内の `wait`（テンプレートの自動待ち）は、reset が短くなければ使わず、上の報告で止める。
  - Codex のメッセージから reset 時刻を読むことは未対応（reset は分からないものとして扱い、切り替える）。
- `card` / `card-sequence` / `resilient-agent` の失敗処理（card-task_39-TO-01）:
  - `startup_hang` / `idle_stall` と `permission_denied` のハンドラは、`do` を `sequence`（変数を立ててから `fail`）にした。ハンドラの `do` が失敗すると catch は `otherwise`（gate）へ進むので、成功として終わらない。以前は `do` が成功して `thenRetry` が無いため、catch が成功で終わっていた。
  - 分類: `startup_hang` になるのは、LLM ワーカーのジョブが `timed_out` / `idle_timed_out` でイベントを 1 件も出さなかったとき、または `startup_timed_out`。LLM ワーカーとは、`role` が `agent` / `consult` のジョブ、または role が無くてもコマンド自体が LLM を起動するもの（実行プログラムの名前が claude / opencode / codex 等の LLM CLI、または `-Engine` と `-Model` の明示指定があるラッパー）。ジョブ名やパスに単語が含まれるだけでは LLM とみなさない。ビルドやテストのような普通のジョブの時間切れは `timeout`（`idle_timed_out` は `idle_stall`）になる。
  - ユーザーが書いたツリーの catch の意味は変えていない。
  - card の `gate` の guidance: build / test が時間切れなら、終了済みの成果物は残っているので、その step だけを繰り返せば続けられる。
  - card params / cardDefaults の `buildTimeoutSec` / `testTimeoutSec`: 正の整数（秒）。build / test の step の `timeoutSec` を置き換える。未指定なら 900 秒のまま。0 以下・整数でない値は task の作成・更新（cardDefaults）、card の追加・編集、card の開始時に拒否する。
- 失敗クラスの一覧（`hancho-cli` の再試行クラス検証、表示名 ja / en / es）に `build_collision` を追加した。`noUsableEngine` は失敗クラスではなく、ノードの detail。catch ハンドラの `class` でだけ一致する。
- catch ハンドラの任意フィールド（既存のツリーは従来どおり動く）:
  - `maxRetries`（1〜10 の整数）: このハンドラ自身の再試行上限。catch の `maxRetries` とは別に、catch 1 回の実行の中で数える。catch の共有上限も引き続き効く。
  - `onExhausted`（`"otherwise"`（既定）または `"fail"`）: ハンドラの `maxRetries` を使い切ったときの動き。`"fail"` なら `otherwise` を呼ばずに catch を失敗にする。上限の判定はハンドラの `do` の前に行い、使い切っていれば `do` も待ちも実行せずに同じ扱いへ進む（`thenRetry` が true で `maxRetries` を使う場合だけ）。

## 7. 未実装 / 今後の拡張点

- BT 定義から `supersedes` を指定するフィールドは無い。direction 間の系譜は `direction redo` 等で表現する。
- direction を `sequence` / `selector` のような composite として定義する機能は未実装。子 direction の状態集約と実行制御を追加する必要がある。
- escalated の代理回答は `consult` リストに依存し、承認済み候補が無い場合は実装既定のエンジンを使う。

### 4.4 permit 承認の待ち（waitingForPermit）

権限拒否で自動申請された permit の承認を待つ job は `waitingForPermit`。LLM は `permit_approve` を必ず試す。承認ツールがエラーを返した時点で、その permit に `approveError` が記録され、対応する job は `waitingForUser` になる。人が承認すると、従来どおり job は再開する。`permit_approve` が成功すると `approveError` は消える。

- 「失敗」はツールのエラーだけを指す。LLM が承認しないと判断しただけでは失敗にならない。
