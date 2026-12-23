# トリアージ仕様書（現行版）

- 対象: `src/triage.cpp` / `src/triage.h` / `src/triage_manager.cpp` / `src/triage_manager.h` / `src/triage_text.cpp` / `src/triage_text.h` / `src/gui_dashboard.cpp`（トリアージダイアログ） / `src/cli.cpp` / `src/mcp_server.cpp` / `src/ipc_server.cpp`
- 関連: [用語集](terminology.md)、レビューと修正計画は [20261223-review-triage.md](20261223-review-triage.md) / [20261223-review-triage-cards.md](20261223-review-triage-cards.md)
- この文書がトリアージの現行仕様の正本。旧仕様の `doc/obsoleted/triage.md` は履歴としてのみ残す。

---

## 1. 目的と 4 状態モデル

トリアージは、**止まった仕事に対して人間が最小の判断で次に進めるための受信箱（Inbox）** である。
カードは単なる通知ではなく、「何が起きたか」と「今なにをすれば終わるか」を示し、選んだ処置がエラーや嘘なく実行できることを保証する。

### 1.1 内部状態と人間向け 4 状態

内部には次の軸を持つ。

| フィールド | 値 |
|---|---|
| `state` | `pending`（未判断）/ `acted`（処置済み）/ `ignored`（無視）/ `resolved`（自然解消・種別オフ等） |
| `lifecycle` | `pending` / `handling` / `running` / `waiting_branch` / `waiting_next` / `follow_up` / `done` |
| `adviceState` | `none` / `requested` / `running` / `done` / `failed` / `waitingForUser` |
| `decision` | 最後の判断 `{candidateId, by, actor, actorDetail, reason, at, result, ok, reviewed?, failureStamp?, route?}` |
| `outcome` | 処置後の追跡結果 `{state, detail, complete, direction/bt/branch, nextCardId?}` |
| `handoff` / `manual` | バッチ Supervisor / 手動対話の経路情報 |

人間に見せる分類は **4 状態だけ** に圧縮する。判定は `BuildTriageActionGuide()`（`src/triage_text.cpp`）の `bucket` を単一の真実とし、GUI のガイドバナー・4 タイル・一覧フィルタ・CLI `triage show` が同じ関数を共有する。判定順は次のとおり。

| 順 | 人間向け状態 | `bucket` | 条件 | 人間がすること |
|---|---|---|---|---|
| 1 | **自動・要確認** | `auto_unreviewed` | `state == "acted"` かつ `decision.by` が `hancho-auto` / `llm-auto` かつ `decision.reviewed != true` | 結果を見て「✓ 確認OK」を押す（不服ならやり直す） |
| 2 | **進行中** | `in_progress` | `state == "pending"` かつ `handoff.state` が `queued` / `running`、または `lifecycle` が `running` / `waiting_branch` / `waiting_next` | 待つだけ（手動対応中なら作業後に「再実行」または「対応不要で閉じる」） |
| 3 | **要判断** | `action_required` | `state == "pending"`（未着手・`manual.state == "working"`・handoff 失敗/未決定を含む）、または `lifecycle == "follow_up"` | ここで 1 つ選んで実行する |
| 4 | **完了** | `done` | 上記以外（`done` / `ignored` / `resolved` / 確認済み `acted`） | なし（履歴閲覧のみ） |

補足:

- `lifecycle == "follow_up"` は「処置したが再実行されていない（`outcome.state == "not_rerun"`）」で止まっている状態。ただし `direction_failure` は再失敗を検出すると自動で `pending` にリオープンするため（第 3 章）、操作不能なフォローアップで詰まらない。
- `IsClosedCard()` は `ignored`、または outcome を追跡しない種別では `acted` / `resolved`、追跡する種別（`job_failure` / `bt_escalation_failure` / `direction_failure`）では `outcome.complete == true` を「閉じたカード」とみなす。
- 一覧の「状態」列は `TriageCardStatusLabel()` が 4 状態と内部状態をまとめたラベルを出す。

### 1.2 ガイドバナー（今あなたがすること）

`BuildTriageActionGuide(language, card)` は次を返す。

- `bucket`: 上記 4 状態
- `statusBadge`: 3 言語の短い状態名
- `whatHappened`: `info.summary` の先頭文（最大 140 文字）。無ければ種別と `info.cause` から決定論的に生成（`direction_failure` は「<title>: 失敗ジョブ N 件 (<failureClass>)」など）
- `nextAction`: 状態と推奨候補から生成する 1〜2 文の行動ガイド。3 言語（ja/en/es）。

GUI は詳細ペイン上部のガイドバナーに `[状態] 何が起きたか: ...` と `▶ 今あなたがすること: ...` を表示し、CLI `triage show` は先頭に `状況:` と `今すること:` を表示する。

---

## 2. カード種別と `triage_kinds` 既定値

`BuildTriageCandidates()`（`src/triage.cpp`）がジョブ・directions・BT・プロセスからカード候補を生成し、`MergeTriageCards()` が `key` 単位で永続ストアへ統合する。`id` は通常 `key` から決まる安定 ID、`direction_failure` は `directionId` そのもの。

### 2.1 主軸: `direction_failure`

- **1 direction につき最大 1 カード**。`key = "dir:" + directionId`、`id = directionId`。
- 生成条件: direction が `directionKind == "bt"` なら BT の状態が `failed`、jobs direction なら属する全ジョブが終了しており、未 supersede の失敗ジョブが 1 件以上あること。`quickfix` キューの失敗、`triage-llm` の失敗、`_triage` のジョブ、supersede 済みジョブは対象外。direction が `triage: false`、closed、supersededBy ありなら生成しない。
- `target`: `directionId`, `directionKind`, `failedCount`, `failedJobIds[]`, `maxHops`, `btId?`, `taskId?`, `queue?`, `failureStamp`, `repeatedFailureCount?`, `lineageRoot?`。
- `failureStamp`: 失敗ジョブごとの `id#試行番号@終了時刻` をソートして `|` で連結した決定論的な失敗世代スタンプ。
- `info`: 目的（title/direction）、原因（failedCount / failedJobs[] / failedJob / repeatedFailure）、背景（directionKind / directionTitle / behaviorTree / task / lineageRoot）、環境（queue）、条件（directionState=failed）、理由（directionFailure / recommendationRationale）。
- 推奨（`recommendation`）は失敗原因を集約して決める:
  - 系譜の繰り返し失敗バッジがある、または失敗ジョブに `auth_error` / `permission_denied` / `cancelled` / `suggestedAction` が `human` / `escalate` がある → 推奨なし、`confidence: "low"`、`flags.needsHuman = true`。
  - 全失敗ジョブが一時障害（`failureClass` が `crash` または `killed`、かつ `confidence == "high"`）→ `candidateId: "retry"`、`confidence: "high"`。
  - 全失敗ジョブが進行中タイムアウト（`timeout` または attempt reason `timed_out`、かつ `timeoutPattern == "progressing"`）→ `candidateId: "retry"`、`confidence: "medium"`。
  - それ以外（通常のビルド／テスト失敗 `nonzero_exit`・`check_failed` 等、複数原因混在など）→ 推奨なし、`confidence: "low"`（`semi` モードで勝手に自動リトライしない）。
- 候補: `retry`, `redo`, `ignore`, `ack`。
- 系譜の繰り返し失敗は、ジョブに `directionId` があれば独立カードにせず、このカードの `info.cause.repeatedFailure` / `flags.repeatedFailure` / `target.repeatedFailureCount` にバッジとして載せる。

### 2.2 補助・レガシー種別

| 種別 | 生成条件とキー | `target` の主なキー | 候補（推奨の既定） |
|---|---|---|---|
| `job_failure` | direction に属さない失敗ジョブ（レガシー／BT 外）。`key = "job:<jobId>#<attempt>"`。`killed` 終了、BT が failed でない、escalation 内、`_triage` / `quickfix` / `triage-llm` は除外 | `jobId`, `queue`, `name`, `timeoutSec`, `originalTimeoutSec` 等 | `retry`, `retry_with_change`, `retry_raise_timeout`, `fix_spec`, `cancel`, `ignore`（原因ベースで推奨を決定。高確信度でも `needsHuman` なら自動実行しない） |
| `bt_escalation_failure` | direction を持たない BT の失敗した escalate ノード。`key = "esc:<btId>/<nodeId>#<startedAt>"`。direction を持つ BT の途中失敗は direction カードに集約 | `btId`, `nodeId`, `treeName`, `startedAt` | `bt_retry`, `bt_resume`, `bt_cancel`, `fix_spec`, `ignore`（推奨なし・low） |
| `bt_foreach_failure` | direction に属さない BT forEach 内の失敗。`key = "foreach:<btId>:<parentKey>"` | `btId`, `nodeId`, `node`, `failedCount` | `bt_retry`(high), `bt_cancel` |
| `lineage_repeated_failure` | direction を持たないジョブ系譜で失敗回数が閾値（`lineage_repeat_failures`、既定 3）以上。`key = "lineage:<rootId>"` | `jobId`, `lineageRoot`, `queue`, `name`, `failedCount`, `threshold`, `taskId?` | `ignore`, `cancel`（推奨なし・low、`needsHuman = true`） |
| `routine_stale_failure` | 入力が stale なルーチン実行が失敗したとき（`persistent: true`）。`key = "routine-stale:<name>:<runId>"` | `routine`, `runId` | `update_routine`(medium), `retry` |
| `process_failure` | BT／タスクキューに紐づかない単発プロセスが `failed` / `timed_out` / `idle_timed_out` / `startup_timed_out` で終了。`killed` は対象外。`triage-llm*` は対象外。`key = "proc:<id>@<start_time>"` | `processId`, `name`, `command`, `cwd`, `mode`, `timeoutSec`, `idleTimeoutSec` | `restart`, `ack`（推奨なし・low） |
| `timing_divergence` | ジョブの `timing_feedback.accuracy` が `diverged_over` / `diverged_under`。`key = "timing:<jobId>"` | `jobId`, `queue`, `name`, `actualDurationSec` | `recalibrate`(medium), `ignore`（既定オフ） |
| `resource_wait` | ジョブに `resource_wait` がある。`key = "res:<jobId>=<resourceWait>"` | `jobId`, `queue`, `name`, `resourceWait` | `wait`(medium), `fix_spec`, `ignore`（既定オフ） |

### 2.3 `triage_kinds` 既定値

設定 `config.json` の `triage_kinds` は種別ごとの真偽値マップ。`ApplyTriageKindSettings()` は次の規則で判定する。

```cpp
if (it == kinds.end() || !it->is_boolean())
    return kind != "resource_wait" && kind != "timing_divergence";
return it->get<bool>();
```

- **既定でオンの種別**: `direction_failure`, `job_failure`, `bt_escalation_failure`, `bt_foreach_failure`, `lineage_repeated_failure`, `routine_stale_failure`, `process_failure`
- **既定でオフの種別**: `timing_divergence`, `resource_wait`（`triage_kinds` で明示的に `true` にした場合だけ生成する）
- 明示的に `false` にした種別の新規候補は生成されず、既存の `pending` カードは `state = "resolved"`, `resolvedReason = "kind_disabled"` になる。
- Settings ダイアログ（`IDC_SET_TRIAGE_KIND_BASE`）の初期チェック値も同じ既定（`timing_divergence` / `resource_wait` は未チェック）に揃える。

`triage_mode = "off"` はデータディレクトリ全体の停止スイッチで、新規カードを作らず、残っている `pending` カードを `resolved`（`resolvedReason = "triage_off"`）にする。

---

## 3. 再失敗時のリオープンと `decisionHistory`

### 3.1 `direction_failure` のリオープン

`MergeTriageCards()` は `key` が一致する既存カードが `kind == "direction_failure"` かつ `state == "acted"` の場合、`target.failureStamp` を比較する。

1. 既存カードの `decision.failureStamp`（無ければ既存 `target.failureStamp`）を「決定時点のスタンプ」とする（`DecideInternal()` が決定時に `decision.failureStamp` を記録する）。
2. 新しい候補の `failureStamp` が空でなく、決定時点と異なる場合、**同じカードを `state = "pending"` にリオープン**する。
   - 直前の `decision` を `decisionHistory[]` に退避する。`outcome` が object なら `entry.outcome` として一緒に保存する。履歴は最新 10 件を保持（古いものから削除）。
   - 候補（`candidates`, `info`, `recommendation`, `flags`, `target` など）は新しい失敗時点のものに置き換える。
   - `createdAt` は維持し、`updatedAt` を更新する。`state = "pending"`, `lifecycle = "pending"`。
   - `decision = null`, `advice = null`, `adviceState = "none"`, `outcome` / `handoff` / `manual` を削除する。
   - リオープンしたカード ID を「追加」として返す（呼び出し側のログ出力等に利用）。
3. スタンプが同じ（決定後に新しい失敗が無い）場合は再オープンしない。

これにより「リトライ → 再失敗」の後もカードは再び要判断に戻り、全操作ボタンが有効なまま人間が再判断できる。

### 3.2 `TriageOutcome()` の再失敗判定

`direction_failure` の `outcome` は、`decision.at` 以降にいずれかの `failedJobIds` の最新 attempt の `end`（または `updated_at`）が新しくなっていれば `outcome.state = "failed_again"`（`detail: "the direction failed again"`）、そうでなければ `outcome.state = "not_rerun"`（`detail: "no rerun ran after the decision"`）を返す。BT direction も同様に、`decision.at` 以降の失敗時刻を確認して `failed_again` / `not_rerun` を決める。

### 3.3 その他のカードの追跡

- `bt_escalation_failure` は、新しい run で同じ escalate ノードが再失敗すると `outcome.state = "failed_again"` と `nextKey`（新しい run キー）を返し、新しいカードへ引き継ぐ（`previousCardId` で前カードを指す）。
- `job_failure` はジョブの attempt 数とカードのキー試行番号を比較し、`rerunning` / `succeeded` / `failed_again` / `cancelled` / `gone` / `not_rerun` を判定する。依存ジョブの分岐結果は `outcome.branch` に載せる。
- `UpdateOutcomesLocked()` は `lifecycle` を更新する（`handling`, `running`, `waiting_branch`, `waiting_next`, `follow_up`, `done`, `pending`）。closed なカードの `manual.state` は `done` に終了する。
- `outcome.complete == true` でカードが閉じる。`failed_again` の場合は次のカードが閉じていることも完了条件に含む。

---

## 4. 候補アクション・必須パラメータ・安全ガード

### 4.1 候補アクション一覧

`Decide(id, candidateId, reason, params, by)` / `DecideInternal()` が実行する候補は次のとおり。候補は必ずそのカードの `candidates` に存在しなければならない（`candidate is not present on this card`）。

| 候補 ID | 対象種別の例 | 必須パラメータ / 追加入力 | 実行内容 |
|---|---|---|---|
| `retry` | `direction_failure`（jobs/BT）, `job_failure`, `routine_stale_failure` | なし。`direction_failure` は対象 direction 全体、routine は `target.routine` に `RoutineRunHandler` | direction の失敗ジョブ再実行（`DirectionRetryJobs`）または BT `Retry`、routine は `routine_run`、通常ジョブは `TaskQueueRetry`（BT ジョブも GUI 経由で再試行可） |
| `retry_raise_timeout` | `job_failure` | `params.multiplier`（任意、既定 2、1.5〜4.0）。`target.jobId` 必須 | 元タイムアウトを基準に `ceil(original * multiplier)` へ延長（上限 `min(original*4, queue.max_timeout_sec 既定 7200)`）してから再試行。延長余地が無ければエラー |
| `retry_with_change` | `job_failure` | `target.jobId` 必須。`params.engine` / `model` / `command` / `instructions` のうち少なくとも 1 つ必須 | `engine`/`model` はジョブコマンドのフラグ値・プレースホルダのみを安全に書き換え（`RewriteTriageCommandEngineModel()`。不可なら明示エラー）、`command` はコマンド全体を置換、`instructions` は `instructions_text` を更新。`by == "human"` でエンジン/モデルを変える場合は `approved_by: "human"` と `approval_reason` を付与。その後 `TaskQueueRetry` |
| `redo` | `direction_failure` | `params.instructions`（任意。修正指示）。GUI は入力欄 | 変更指示があれば rescue ジョブ／カードの指示へ `## Rescue instructions` として追記。カード付き direction は `CardRedo` で救援 direction（`<number>-r<n>`）を作成して実行、無ければ失敗ジョブを複製（`supersedes` 設定、ID `<jobId>-r<n>`）して新しい方向として追加・リンク。救援チェーンは `triage_redo_max_hops`（既定 2）で制限（自動処置時のみ強制） |
| `fix_spec` | `job_failure`, `bt_escalation_failure`, `resource_wait` | なし | `by == "human"` の場合は `Decide()` が `Handoff({id}, false)` に転送（バッチ Supervisor 起動、カードは pending のまま）。それ以外は記録のみ |
| `recover_workspace` | 旧カード互換 | なし | `by == "human"` は `fix_spec` と同じく `Handoff` に転送。それ以外は記録のみ。新規カードの候補からは除外 |
| `cancel` | `job_failure`, `lineage_repeated_failure` | `target.jobId` 必須。`by == "supervisor"` は理由必須 | `TaskQueueCancel`。direction 付きカードでは方向を閉じる処理が優先される |
| `ignore` | 全種別 | **理由必須** | `state = "ignored"` として記録。direction 付きなら direction も閉じる（`DirectionClose(..., "ignored")`） |
| `ack` | `direction_failure`, `process_failure` | **理由必須** | 確認済みとして記録（`state = "acted"`、`decision.by = by`）。direction 付きなら方向を成功として閉じる |
| `bt_retry` | `bt_escalation_failure`, `bt_foreach_failure` | `target.btId`、必要に応じ `nodeId` | `BtManager::Retry` |
| `bt_resume` | `bt_escalation_failure` | **`params.answer` と理由が必須** | `BtManager::Resume(btId, nodeId, answer, reason)` |
| `bt_cancel` | `bt_escalation_failure`, `bt_foreach_failure` | `target.btId` | `BtManager::Cancel` |
| `restart` | `process_failure` | `target` の `name` / `command` / `cwd` / `mode` / timeout | 同じ条件で `ProcessManager::StartProcess` により再起動 |
| `recalibrate` | `timing_divergence` | `target.actualDurationSec`, `name`, `queue` | 同種・同キューの未完了ジョブの `estimate_sec` を実績へ更新 |
| `wait` | `resource_wait` | なし | 待機を記録（スケジューラは継続） |
| `update_routine` | `routine_stale_failure` | `params.name` または `target.routine`。任意 `params.cwd` | `RoutineAskHandler` で LLM にルーチン修正案を作らせる（承認待ちの proposal になり、即時実行はされない） |
| `investigate`, `show_holder` | 旧カード互換のみ | なし | 記録のみ。新規カードの候補からは削除済み（閲覧は GUI の「📄 ログを開く」「🔒 保持ジョブを見る」に分離） |

### 4.2 共通ガード（`DecideInternal`）

- カードが存在し `state == "pending"` であること。同じカードを同時に決定中でないこと（`triage card is already being decided`）。
- `candidateId` がカードの `candidates` に含まれること。
- `ignore` と `ack` は常に理由必須。`cancel` は `by == "supervisor"` のとき理由必須。
- `by` は `human` / `supervisor` / `hancho-auto` / `llm-auto` のいずれか。
- **自動処置（`hancho-auto` / `llm-auto`）の安全ガード**: 候補が `safe: true` であること、かつ `card.flags.needsHuman` が `false` であること。満たさない場合は `automatic decision failed safety guards`。
- 決定後は `state = "acted"`（`ignore` のみ `"ignored"`）、`decision` を記録し、`by == "hancho-auto" || "llm-auto"` なら `decision.reviewed = false`。対象ジョブがあればノートに `[triage] <actor> (<by>) chose <candidateId>: <reason>` を追記し、タスクがあれば `triage_decided` をタスクログへ記録する。
- `manual.state == "working"` のカードを人間が決定すると `manual.state = "done"`、`decision.route = "manual"` になる。

### 4.3 自動処置の条件（`TriageAutoChoice`）

`triage_mode` は `manual` / `semi`（既定） / `auto`。

- `manual`: 自動実行しない。
- `semi`: `recommendation.confidence == "high"` かつ `flags.needsHuman == false` のカードだけ、`by = "hancho-auto"` で自動実行する。
- `auto`: LLM 助言があり `confidence` が `high` または `medium` のとき、`by = "llm-auto"` で自動実行する。
- 共通条件:
  - `state == "pending"`。
  - `adviceState == "failed"`、または `advice.error` がある場合は実行しない。`advice.confidence == "low"` も実行しない。
  - 選んだ候補がカードに存在し `safe: true` であること。
  - `retry` / `retry_raise_timeout` は **同じ対象（`jobId` または `directionId`）＋同じ失敗クラスの自動リトライを 1 回まで**。`store.autoRetries` に `"<jobId>|<failureClass>"` または `"<directionId>|<failureClass>"` が記録済みなら自動実行しない（人間の判断は妨げない）。
  - `semi` で `direction_failure` が自動リトライされるのは、全失敗ジョブが高確信度の一時障害（`crash` / `killed`）のときだけ（`confidence: "high"`）。通常のビルド失敗などは `low` のため自動実行されない。

### 4.4 LLM 自動相談の条件（`TriageNeedsLlm`）

`triage_llm_mode` は `uncertain`（既定） / `manual`（ボタンのみ） / `always`。

- `mode == "auto"` は常に対象。`llmMode` が `manual` / `always` なら対象。
- `llmMode == "uncertain"` では `process_failure` / `timing_divergence` / `resource_wait` を自動相談の対象外にする。
- それ以外は、`info.summary` が空、推奨確信度が `low`、タイムアウトが `repeated` またはパターン不明、同じ失敗クラスの再発がある場合に対象。
- `mode != "auto"` かつ `llmMode == "manual"` のときは自動リクエストせず、ユーザーが「AI に分析」を押したときだけ実行する。
- 助言は worker エンジンを通常のプロセス（`triage-llm`）として直接起動し、`_triage` キューには入れない。同時実行数は `triage_llm_concurrency`（1〜8）、短時間の連続起動は burst guard で `adviceState = "waitingForUser"` に切り替える。助言結果は `info.summary` へ即時昇格し、`advice` / `adviceState = "done"` に記録する。

---

## 5. 人間・AI 分析（読取専用）・バッチ Supervisor・手動対話の役割分担

| 経路 | 目的 | ファイル変更・コマンド実行 | カード状態 | 起動方法 |
|---|---|---|---|---|
| **人間の直接判断** | 候補を選んで実行 | 選んだ候補による（`retry` 等） | 実行後 `acted`（`ignore` は `ignored`） | GUI「▶ 実行」/ CLI `triage decide` / MCP `triage_decide` |
| **AI 分析（読取専用）** | 原因と推奨候補の助言 | **しない**（既定 `read_files` のみ。`triage_llm_permissions` で明示オプトインした場合のみ worker 権限） | `state` は変えず `advice` / `adviceState` のみ更新 | GUI「💡 AI に分析してもらう（読取専用）」/ `triage advise` / 自動相談 |
| **バッチ Supervisor** | カードを自動で調査・修正・再実行 | する（`triage_supervisor_permissions`、既定 `["use_worker_permissions"]`。`read_files` のみなら読み取り専用で提案のみ） | カードは `pending` のまま `handoff.state = queued/running` → 判断記録または `done_undecided` / `failed` | GUI「🛠 AI に修正＋再実行を任せる（バッチ）」「🛠 要判断をすべて AI に任せる（バッチ）」/ `triage handoff` / `fix_spec`・`recover_workspace`（人間） |
| **手動対話** | 自分のチャットで人間が修正 | 人間が自分の環境で行う | `manual.state = "working"`、`lifecycle = "handling"`。プロンプトをコピーし、修正後に「再実行」または「対応不要で閉じる」を押す | GUI「📋 対話用プロンプトをコピー（自分で直す）」/ `triage manual` |

### 5.1 バッチ Supervisor の詳細

- `Handoff(ids, allPending)` は `pending` かつ既に supervisor 実行中でないカードを対象にする（`allPending` なら全 pending）。
-  Supervisor のエンジン/モデルは `triage_supervisor_engine` / `triage_supervisor_model`、または `llms.json` の承認済み `supervisor` 候補をランク順に選び、ダウン中の候補はスキップする。全候補ダウン時は起動せず `{ok: true, waiting: true, reason: "all supervisor candidates are down"}` を返す。
- タイムアウトは `triage_supervisor_timeout_sec`（既定 1800、60〜7200 にクランプ）。`_supervisor` キューに隠しジョブ `supervisor-triage-<n>`（`max_attempts = 1`、idle 600 秒）として登録し、指示ファイル `triage/instructions/<jobId>.md` を読ませる。作業ディレクトリは全カードの対象ジョブが同じ cwd ならその cwd、異なればデータディレクトリ。
- 指示にはカードの `candidates`・`info`・`recommendation`・`llmAdvice` と、閾値超過ログのダイジェスト（`logDigests`、最大 3 件）を含める。Supervisor は `hancho-cli --data-dir <data> triage decide ...` で各カードを判断し、終了時に `PC_TRIAGE_RESULT_FILE` のファイルへ `{"cards":[{id, outcome: "decided"|"left_pending", note}]}` を書く。この結果は `handoff.note` / `handoff.outcome` に反映される。
- モデル / provider の変更は Supervisor には許可しない（必要な場合はカードを pending のまま残す）。人間の `taskqueue update --approve-model-change --reason ...` 等の承認が別途必要。
- `handoff.state`: `queued` → `running` → `done`（カードが判断済み）/ `done_undecided`（ジョブ成功だが未判断）/ `failed`（ジョブ失敗・キャンセル・ブロック・消失）。
- 一覧の Supervisor 系ボタンは `fix_spec` のラジオと重複させず、GUI ではラジオから `fix_spec` / `ignore` / `ack` を除外し、独立ボタンに一本化する。`ignore` ボタンは候補に `ignore` が無いプロセスカードでは `ack` として記録する。

### 5.2 GUI（ダッシュボード）の構成

- 上部は **4 状態タイル**（要判断 / 進行中 / 自動・要確認 / 完了）＋種別コンボ（すべて / タスク・指示 / プロセス / その他）。旧フィルタキー（`pendingTask` など）は 4 状態＋種別へ互換マッピングする。
- 一覧は **6 列**: 状態 / 発生 / 対象 / 何が起きたか / 推奨 / 対応状況。
- ガイドバナー: 選択カードの `BuildTriageActionGuide` を `[状態] 何が起きたか` / `▶ 今あなたがすること` として表示。複数選択時は先頭に `[N 件選択中]`。
- 個別操作ボタン: `▶ 実行: <選択中の処置>`、`🛠 AI に修正＋再実行を任せる（バッチ）`（推奨が `fix_spec` なら `★`）、`📋 対話用プロンプトをコピー（自分で直す）`、`💡 AI に分析してもらう（読取専用）`、`📄 ログを開く`（`resource_wait` では `🔒 保持ジョブを見る` も表示）、`🚫 対応不要で閉じる`、自動処置カードでは `✓ 確認OK`。
- 一覧全体ボタン: `🛠 要判断をすべて AI に任せる（バッチ）`、`✓ 自動処置をすべて確認OK`、`✔ 表示中をすべて対応不要で閉じる`、`🔄 再読み込み`、`🧹 完了を隠す` / `👁 判断待ちを再表示`（完了タブ時）。`🧹 完了を隠す` は `pending` カードを絶対に隠さない。
- 候補ごとの追加入力（選択中のラジオに応じて 1 つだけ表示）:
  - `retry_raise_timeout`: 倍率コンボ（×1.5 / ×2 / ×3 / ×4）
  - `bt_resume`: 回答コンボ（`info.background.options` または定番候補、自由入力可）＋理由必須
  - `retry_with_change`: 承認済み worker 候補（`llm::Usable(cfg, kWorker)`）の engine/model コンボ
  - `redo`: 修正指示の入力欄（空なら元の指示のまま）
- `📄 ログを開く` は `target.jobId`、無ければ `target.failedJobIds[0]` の最新ログを開き、見つからなければ `info.cause.logFile` / `lastOutput.file` / `environment.representativeLog` を開く。

### 5.3 CLI / ダッシュボード表示の要点

- `triage show` はガイド（状況 / 今すること）、情報 7 区分、Hancho 推奨、LLM 助言、候補（★ 推奨付き）、判断、手動ルート、結果、Supervisor 情報を表示する。
- `triage list` の「状態」はカードの状態・判断・結果を合成して表示し、再実行中・処置済み・判断待ち・無視等を区別する。再実行して成功したカードが判断待ちに見えることはない。

---

## 6. CLI / MCP / IPC リファレンス

### 6.1 CLI（`hancho-cli.exe`）

```powershell
hancho-cli.exe triage list [--all | --state <pending|acted|ignored|resolved|open|follow_up>]
hancho-cli.exe triage show <id>
hancho-cli.exe triage advise <id>
hancho-cli.exe triage decide <id> <candidateId> [--reason <text>] [--multiplier <n>] [--answer <text>]
        [--engine <name>] [--model <name>] [--command <cmd>] [--instructions <text>]
hancho-cli.exe triage ack <id> | --all-auto
hancho-cli.exe triage handoff <id>... | --all
hancho-cli.exe triage manual <id>
```

- `triage decide` は `params` オブジェクトに `multiplier` / `answer` / `engine` / `model` / `command` / `instructions` を詰め、`by = "human"` で `triage_decide` IPC を呼ぶ。`--multiplier` は数値でなければエラー。
- JSON ヘルプ（`--help --json`）の `triage` サブコマンド `decide` の `usage` と説明にも上記オプションを記載する。
- エラー時は JSON 出力なら `{"ok":false,"error":"..."}`、通常は stderr に `Error: ...` を出す。

### 6.2 MCP ツール

- `triage_list`（引数 `state`: `pending` / `all` / `acted` / `ignored` / `resolved`、既定 `pending`）
- `triage_get`（引数 `id` 必須）
- `triage_decide`（引数: `id*`, `candidateId*`, `reason*`, `multiplier`, `answer`, `engine`, `model`, `command`, `instructions`。`id` / `candidateId` / 非空 `reason` は必須）

`triage_decide` は MCP 側で `by = "supervisor"` を設定し、`multiplier` / `answer` / `engine` / `model` / `command` / `instructions` を `params` オブジェクトへ詰めて IPC の `triage_decide` に送る。`doc/mcp-tools.md` の一覧も同じスキーマに揃える。

### 6.3 IPC アクション

| アクション | リクエスト | レスポンス |
|---|---|---|
| `triage_list` | `state`（省略時 `pending`）、`sinceVersion` または `since_version`（省略時 -1） | `{ok, cards[], counts{...}, jobs{}, mode, llmMode, version?}`（`since` 指定時は未変更なら `{ok, version, unchanged:true}`） |
| `triage_get` | `id` | `{ok, card}` または `{ok:false, error}` |
| `triage_advise` | `id` | `triage_get` と同じ形式（助言リクエストを記録してから返す） |
| `triage_decide` | `id`, `candidateId`（`candidate_id` 可）, `reason`, `params{}`, `by`（既定 `human`） | `{ok, card, result}` または `{ok:false, error}` |
| `triage_handoff` | `ids[]` または `id`、`all`（bool） | `{ok, jobId, cards[], ...}` または `{ok:true, waiting:true, reason}` |
| `triage_manual` | `id` | `{ok, card, prompt}` |
| `triage_ack` | `id` または `all_auto`（`allAuto` 可） | `{ok, card}` または `{ok:true, acknowledged}` |

`triage_list` の `counts` には `pendingTask`（`job_failure` / `bt_escalation_failure` / `direction_failure`）、`pendingProcess`（`process_failure`）、`pendingOther`、`autoUnreviewed`、`acted`、`ignored`、`resolved`、`withSupervisor`、`handling`、`running`、`waitingBranch`、`waitingNext`、`followUp`、`done`、`open` が含まれる。GUI の 4 タイルはこの生カウンタではなく各カードの `bucket` を数えるため、`direction_failure` を含む全種別で一覧・タイル・バナーが一致する。

### 6.4 永続化

- ストアは `schema: "hancho.triage/1"`、`cards[]`、`autoRetries[]`、`originalTimeouts{}`、`nextAdvice` / `nextHandoff` 等を保持する。
- カードは最大 200 件（ソフト上限）。閉じたカード（`lifecycle == "done"` / `ignored` / `outcome.complete == true` 等）から古い順に削除し、開いているカードは削除しない。
- カードの `advice`、`decision`、`outcome`、`handoff`、`manual`、`decisionHistory` は上記のとおり時系列で追跡される。
