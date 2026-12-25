# 2026-12-25 コード＆設計レビュー（`a9bc619` + `41b92d4` 検証＆残存／新規指摘）

- **対象**: `main` ブランチ `cb6c9bc..41b92d4`（最新 2 コミット）
  - `a9bc619`: *Land PF-10..PF-13, UH-01, TD-01, task_36 fixes, and escalate(Auto)->escalate(SV) fallback*（33 ファイル、`+4,996 / -1,333` 行）
  - `41b92d4`: *Land BT escalate(SV) routes, supervisor build-isolation docs, TD-01 state index, and task_36 fixes*（22 ファイル、`+948 / -122` 行）
- **レビュー観点**:
  1. 前回レビュー（`doc/20261224-neon-review.md`）全 11 件の修正妥当性・完了状況の実コード検証
  2. 新規追加された BT `escalate(Auto)` → `waitForLLM(SV)` / `catch` 超過直行 SV ルート・永続化復元の正確性
  3. `TD-01`（タスク間依存・`StateEvalIndex`）のスレッド安全性・機能完結性
  4. `CMakeLists.txt`・テスト網羅性・仕様書（`doc/bt-spec.md` / `skills/hancho/`）との整合性

---

## 1. サマリー（結論）

前回レビュー（`doc/20261224-neon-review.md`）で指摘した **Critical 3 件（`GUI-01`, `NET-01`, `TERM-01`）、High 3 件（`CLI-01`, `GUI-02`, `WEBUI-01`）、Medium 3 件（`GUI-03`, `GUI-04`, `IPMSG-01`）はすべて丁寧に解消**され、対応する自動テスト（`gui_platform_smoke`, `cli_top_smoke`, `win_console_server_test`, `bt_ipc_smoke`, `triage_smoke`, `llm_stream_smoke`）も充実しました。`src/webui/app.js` と `src/webui_assets.cpp` も 140,734 バイト（12 チャンク）完全一致しています。

一方で、今回マージされた **`41b92d4`（TD-01 `StateEvalIndex`・BT `escalateDirectToSv`）および `a9bc619`（`Auto` → `SV` フォールバック）の中に、Critical 2 件・High 3 件・Medium 3 件のバグ／未完項目**が確認されました。

### 最優先で修正すべき項目一覧

| ID | 重要度 | 領域 | 要約 | 主な該当箇所 |
|---|---|---|---|---|
| **TQ-01** | **Critical** | TD-01 / スレッド安全 | `TaskQueueManager::TaskWait()` が `mutex_` を取得せずに `BuildStateEvalIndexLocked()` を呼ぶデータレース（かつ戻り値未使用） | `src/taskqueue.cpp:13874-13885` |
| **BT-01** | **Critical** | BT 永続化／復元 | `FallbackToSupervisorOrFail()` が `escalateDirectToSv = true` を立てないため、Core 再起動で `waitForLLM(SV)` がゾンビ `waitForLLM(Auto)` 化・Auto 再起動する | `src/behavior_tree_escalate.cpp:89-103`, `src/behavior_tree_state.cpp:382-395` |
| **BT-02** | **High** | BT `escalate` | `escalateDirectToSv`＋`bt.unattended == "1"` で決定パケット生成前に早期リターンし、事後調査パケットが空＆`do` 失敗理由も誤記される | `src/behavior_tree_escalate.cpp:132-139, 424-431` |
| **BT-03** | **High** | BT `escalate` | `StartWorker` 拒否時に残りの `fallbackCandidates` を試さず即 SV へ戻る＋候補切替 1 秒ギャップでのタイムアウト誤判定 | `src/behavior_tree_escalate.cpp:544-559`, `src/behavior_tree_runtime.cpp:414, 604-614` |
| **TD-02** | **High** | TD-01（前回残存） | `TaskClose("succeeded")` / `TaskUpdate` での後続タスク自動起動トリガ欠落、および IPC (`task_create`/`task_update`)・CLI・MCP 未配線が残存 | `src/taskqueue.cpp:13749-13777`, `src/ipc_server.cpp:3415-3447`, `src/bt_manager.cpp:956-983` |
| **BT-04** | **Medium** | BT `catch` / 仕様 | `catch` の `otherwise` 直行 SV 化が直下 `escalate` のみ対象＋`doc/bt-spec.md` に旧仕様矛盾とセクション重複が残存 | `src/behavior_tree_exec.cpp:1462-1470, 1505-1508`, `doc/bt-spec.md:127-134, 175-183` |
| **BUILD-01** | **Medium** | ビルド構成 | `llm_stream_smoke` / `triage_smoke` が `Terminal`・`WCSP`・Direct2D・`libsixel.lib` まで丸ごとリンクするよう肥大化 | `CMakeLists.txt:579-629, 928-1005` |
| **NET-02** | **Medium** | 端末サーバ | `TermConnection::Run()` は `ProcessManager` 終了イベント通知を持たず `kPollTimeoutMs` ポーリング頼みのまま | `src/term_server.cpp:818-824` |

---

## 2. 前回レビュー（`doc/20261224-neon-review.md`）の対応状況

| 旧 ID | 旧重要度 | 判定 | 検証結果（`41b92d4` 時点） |
|---|---|---|---|
| **GUI-01** | Critical | **解決済** | `src/gui_shell_config.h` へ抽出し、`SaveShellConfig` の `config_set` 送信前に `ApplyShellLayoutToConfig` を適用。`tests/gui_platform_smoke.cpp` と `tests/bt_ipc_smoke.cpp` に回帰テスト追加済。 |
| **NET-01** | Critical | **解決済** | `WcsConnection` / `TermConnection` の `RunControlSession()` / `Run()` すべてに `drainReader()` 先行消化、`WSAResetEvent(wakeEvent_)`、`sockEvent` 失敗時 `select()` フォールバック、ブロッキング復帰を追加。`tests/win_console_server_test.cpp` の `4b` で `Hello`+`ListSessions` 1 パケット検証済（`TermConnection::Run()` のポーリング待ちのみ `NET-02` として残存）。 |
| **TERM-01** | Critical | **解決済** | `LocalPollWorker` が `FileStamp` 比較で `ctrl->IsRunning()` 中は `CheckEndpointStatus` を省略。`Start()` を別スレッド分離＋`localPollCv` 統合し `WM_DESTROY` 時の 3 秒ブロックも解消済。 |
| **CLI-01** | High | **解決済** | `src/cli_top.h:1989` に `{"full", true}` 追加、Queue タブを `taskqueue_changes` 差分カーソル化、`since: "24h"` 副作用除去、`tests/cli_top_smoke.cpp` に `TestProcessListDelta` / `TestTaskQueueChangesDelta` 追加済。 |
| **GUI-02** | High | **解決済** | `isDirectionCard` / `isTaskLog` / 非選択で `treeRows` / `events` / `listSig` クリア＋無条件 `ListView_SetItemCountEx(hwndList, 0, 0)`、`NM_RCLICK` / `LVN_KEYDOWN` / `LVN_GETINFOTIPW` の `showingTaskLog` 分岐、`SyncStreamPane` の `asyncSeq.fetch_add(1)`、`WM_COMMAND` 2103/2106/`WM_USER+101` の `idleFetchMs = 0`、リモート WS 接続のワーカスレッド移設、デストラクタ `~LlmStreamDlgState()` での `closing`＋`asyncThread.join()` まで確認済。 |
| **WEBUI-01** | High | **解決済** | `state.tqInitialized` 導入で空キュー毎 3 秒再描画を解消、全操作ハンドラを `taskqueue_changes` 統一＋`direction_list` 追従、`isWaitDecisionState()` で 6 箇所統一。`src/webui/app.js` ↔ `src/webui_assets.cpp` は **140,734 バイト完全一致**。 |
| **TD-01** | High | **一部解決** | `TaskList` / `TaskShow` / `TaskOpenWhy` / `GetDependentAutoRunTasks` の `StateEvalIndex` 化は実施済。しかし `TaskWait` へ無ロック混入（**TQ-01**）、および `TaskClose`/`TaskUpdate` 自動起動トリガ・IPC/CLI/MCP 未配線（**TD-02**）が残存。 |
| **GUI-03** | Medium | **解決済** | `IpcPersistentClient::connectedPipeName_` を保持し、`Send()` 冒頭でパイプ名変化時に `CloseLocked()` → 再接続。 |
| **GUI-04** | Medium | **解決済** | `DashboardApplyChanges` の `revIncreased` で `forceTaskRefresh` / `forceDirRefresh` を発火。`StartCoreWatchdogTick` も `EffectiveIdleRefreshIntervalMs` に統一済。 |
| **IPMSG-01** | Medium | **解決済** | フィルタ無し時は後続ファイルサイズ確認、フィルタ有り時は `probingMore` で 1 件先読みして `truncated` 偽陽性を解消。`matched` の意味もコメント明記済。 |
| **TEST-01** | Medium | **概ね解決** | `triage_smoke` (`TriageManager::Refresh`)、`bt_ipc_smoke` (`TimerLoop` アイドル・`config_set`)、`llm_stream_smoke` (3 MiB 連続出力)、`taskqueue_smoke` (`claude` 明示 down)、`win_console_server_test` (4b パイプライン＆履歴上限)、`gui_platform_smoke`、`cli_top_smoke` を網羅。ただし `CMakeLists.txt` の依存肥大化あり（**BUILD-01**）。 |

---

## 3. Critical 指摘事項

### [Critical] TQ-01: `TaskQueueManager::TaskWait()` の無ロック `BuildStateEvalIndexLocked()` 呼び出しによるデータレース

- **箇所**: `src/taskqueue.cpp:13874-13885`

#### 問題の詳細
`41b92d4` で `StateEvalIndex` 化を適用した際、`TaskQueueManager::TaskWait()` の冒頭（`std::unique_lock<std::mutex> lock(mutex_);` の**外側**）に `BuildStateEvalIndexLocked()` が追加されています。

```cpp
std::string TaskQueueManager::TaskWait(const std::string& id, int timeoutMs, int64_t logLimit,
                                       std::string& outError) {
    outError.clear();
    nlohmann::json record;
    if (id.empty() || !taskStore_.Get(id, record)) {
        outError = "task not found: " + id;
        return BuildError(outError);
    }
    StateEvalIndex idx = BuildStateEvalIndexLocked();  // ← mutex_ 未取得で呼び出し＆未使用！
    uint64_t start = GetNowTickMs();
    bool timedOut = false;
    {
        std::unique_lock<std::mutex> lock(mutex_);
```

1. **データレース／クラッシュ（UB）**: `BuildStateEvalIndexLocked()` は `mutex_` 保持を前提として `queues_`（`std::map`）・各キューの `jobs`（`std::vector`）・`taskStore_`・`directionStore_` を走査します。無ロック呼び出し中に別スレッド（IPC・スケジューラ・BT 完了コールバック）がジョブを追加／更新すると `std::vector` 再確保や `std::map` 変更と競合し、メモリ破損やクラッシュを引き起こします。
2. **完全な無駄コスト**: 構築した `idx` は `TaskWait()` 内で一度も参照されていません（末尾の `TaskShow()` が改めてロック内で `BuildStateEvalIndexLocked()` を構築するため不要）。`StateEvalIndex` が非トリビアル型のため MSVC `/W4` の C4189（未使用ローカル変数警告）にも引っかからずすり抜けています。

#### 詳細な修正方法
`src/taskqueue.cpp:13882` の `StateEvalIndex idx = BuildStateEvalIndexLocked();` を削除します。

```cpp
    if (id.empty() || !taskStore_.Get(id, record)) {
        outError = "task not found: " + id;
        return BuildError(outError);
    }
    uint64_t start = GetNowTickMs();
```

---

### [Critical] BT-01: `waitForLLM(Auto)` → `waitForLLM(SV)` フォールバックが永続化・復元で破綻する

- **箇所**:
  - `src/behavior_tree_escalate.cpp:89-103` (`FallbackToSupervisorOrFail`)
  - `src/behavior_tree_state.cpp:97-99, 290-292, 382-395` (`NodeToJson` / `RestoreNodeStatus`)

#### 問題の詳細
`FallbackToSupervisorOrFail()` は、代理 LLM が全候補失敗・出力不正・起動拒否・タイムアウトしたときにツリーを `waitForLLM(SV)` へ戻し、`escalateDeadlineMs = 0`・`fallbackDeadlineMs = 0` に解除します。

```cpp
void BehaviorTree::Impl::FallbackToSupervisorOrFail(BehaviorTree& bt, BtNode& node, int64_t nowMs,
                                                    const std::string& reason,
                                                    const std::string& eventName) {
    node.fallbackJobId.clear();
    node.fallbackLaunched = false;
    node.fallbackDeadlineMs = 0;
    node.fallbackCandidates.clear();
    node.fallbackCandidateIndex = 0;
    if (FailIfUnattended(bt, node, nowMs, "escalationUnattended: " + reason)) {
        return;
    }
    node.escalateDeadlineMs = 0;
    bt.EmitEvent(nowMs, eventName, node.nodeKey, kBtWaitLlmSupervisor, reason, node.runs);
    bt.BumpVersion(nowMs);
}
```

しかし **`node.escalateDirectToSv = true;` を立てていない**（かつ失敗済みの代理ジョブ ID が `node.jobs` に残存している）ため、フォールバック後に HanchoCore を再起動して `RestoreNodeStatus()` を通ると、`src/behavior_tree_state.cpp:382-395` の `else` 分岐が実行されます：

```cpp
} else if (node.type == "escalate") {
    if (node.escalateDirectToSv) {
        node.escalateDeadlineMs = 0;
        node.fallbackDeadlineMs = 0;
    } else {
        node.escalateDeadlineMs = baseMs + static_cast<int64_t>(node.escalateTimeoutSec) * 1000;
        if (!node.jobs.empty()) {
            node.fallbackJobId = node.jobs.back();
            node.fallbackLaunched = true;
            runningJobs[node.fallbackJobId] = RunningJobInfo{&node, true, true};
        } else if (node.fallback.enabled && node.fallback.afterSec > 0) {
            node.fallbackDeadlineMs = baseMs + static_cast<int64_t>(node.fallback.afterSec) * 1000;
        }
    }
```

その結果、次の 2 パターンで状態が壊れます：
1. **代理ジョブが 1 回以上起動されて失敗／出力不正／タイムアウトした場合（`!node.jobs.empty()`）**:
   再起動後に終了済みジョブ ID が `node.fallbackJobId` へ復元され、`node.fallbackLaunched = true` かつ `escalateDeadlineMs` 再武装となって **ゾンビ `waitForLLM(Auto)` 状態に巻き戻ります**。
2. **全員 down や `StartWorker` 拒否でジョブ未起動のまま SV へ戻った場合（`node.jobs.empty()`）**:
   再起動後に `fallbackDeadlineMs` と `escalateDeadlineMs` の両方が再武装され、`afterSec` 経過後に再び Auto を起動するか、`timeoutSec` 経過後に自動で `"stop"` してしまいます。

#### 詳細な修正方法
1. `FallbackToSupervisorOrFail()`（`src/behavior_tree_escalate.cpp:100`）で `node.escalateDeadlineMs = 0;` と同時に **`node.escalateDirectToSv = true;`** を設定する（意味を明確にするならフィールド名を `escalateWaitSvOnly` にするかコメントで「catch 超過および Auto 失敗後の SV 専念フラグ」と明記する）。
2. `tests/bt_regression_smoke.cpp` の R20（Auto タイムアウト）・R22（StartWorker 拒否）・R24（Auto 失敗）それぞれについて、`ToStateJson()` → `LoadFromStateJson()` → `OnTimer(future)` の後も `State() == "waitForLLM(SV)"` を維持し、新規ワーカー起動も自動タイムアウトも起きないことを検証するテストを追加する。

---

## 4. High 指摘事項

### [High] BT-02: `escalateDirectToSv`＋`bt.unattended == "1"` で決定パケット未生成のまま即リターン＋理由誤記

- **箇所**: `src/behavior_tree_escalate.cpp:132-139, 424-431`, `src/behavior_tree_exec.cpp:1462-1470, 1505-1508`

#### 問題の詳細
通常の `unattended` 失敗（`src/behavior_tree_escalate.cpp:424-431`）は、事後分析できるよう決定パケット（`node.currentPacket`: ログ末尾・失敗診断・`engineAttempts`・変数・質問文）を構築し `nodeStarted` / `escalated` を発行した**後で** `FailIfUnattended()` を呼び出しています。

しかし `41b92d4` で追加された `if (node.escalateDirectToSv)` 分岐（`L132-139`）は、決定パケット構築より前で早期リターンしています：

```cpp
    if (node.escalateDirectToSv) {
        if (FailIfUnattended(bt, node, nowMs,
                             "escalationUnattended: catch maxRetries exceeded")) {
            return;  // ← node.currentPacket が空のまま返ってしまう！
        }
        node.fallbackDeadlineMs = 0;
        node.escalateDeadlineMs = 0;
    }
```

1. **事後調査不能**: 自動実行カードで `catch` 超過が起きた際、`GetEscalationPacket()` が `false`（空）となり、失敗診断・ログ抜粋・`engineAttempts` が残らない。
2. **エラー詳細の不正確さ**: `src/behavior_tree_exec.cpp:1506`（`catch` ハンドラの `do` ノード失敗時）から入った場合でも、理由が `"escalationUnattended: catch maxRetries exceeded"` に固定されてしまう。

#### 詳細な修正方法
1. `L132-139` の早期 `FailIfUnattended` を削除して `node.fallbackDeadlineMs = 0; node.escalateDeadlineMs = 0;` のみにする。
2. パケット生成・イベント発行後の `L428` を次のように統合する（`BtNode` に `std::string escalateDirectToSvReason;` を持たせると `maxRetries exceeded` / `handler do failed` も正確に記録可能）：
   ```cpp
   if (!node.responderUser && (node.escalateDirectToSv || !node.fallback.enabled)) {
       const std::string reason = node.escalateDirectToSv
           ? (!node.escalateDirectToSvReason.empty()
                  ? "escalationUnattended: " + node.escalateDirectToSvReason
                  : "escalationUnattended: catch escalated directly to supervisor")
           : "escalationUnattended: auto-run card has no supervisor to answer";
       FailIfUnattended(bt, node, nowMs, reason);
   }
   ```
3. `tests/bt_regression_smoke.cpp` の R23 に `!bt.GetEscalationPacketJson("gate").empty()` のアサーションを追加する。

---

### [High] BT-03: `LaunchEscalateFallback` の `StartWorker` 拒否時に次候補をスキップ＋切替 1 秒ギャップでのタイムアウト誤動作

- **箇所**:
  - `src/behavior_tree_escalate.cpp:544-559`
  - `src/behavior_tree_runtime.cpp:414, 604-614`

#### 問題の詳細
1. **残候補の未使用**:
   `LaunchEscalateFallback()` で `bt.runner_->StartWorker(wspec)` が空文字を返した（起動拒否された）とき、`fallbackCandidates` に未試行の候補が残っていても即座に `FallbackToSupervisorOrFail()` を呼んで打ち切っています。`consult` リストに複数エンジン（例: `claude` → `codex` → `agy`）が承認されている場合、1 件目の起動拒否で 2 件目以降が試されません。
2. **候補切替 1 秒ギャップ中のタイムアウト誤動作**:
   `OnJobFinished()`（`src/behavior_tree_runtime.cpp:604-614`）で第 1 候補失敗→第 2 候補待機（`nowMs + 1000`）へ移る間は、`node.fallbackLaunched = false` かつ `node.fallbackJobId` が空になります。この 1 秒間に `escalateDeadlineMs` が満了すると、`CheckTimers()`（`L414`）の
   ```cpp
   const bool waitingOnAuto = node.fallbackLaunched || !node.fallbackJobId.empty();
   ```
   が **`false`** と判定され、仕様通りの `waitForLLM(SV)` フォールバックではなく自動 `"stop"` 経路へ落ちてしまいます。

#### 詳細な修正方法
1. `LaunchEscalateFallback()` の `StartWorker` 部分を候補ループに変更し、拒否されたら `node.fallbackCandidateIndex++` して次の候補を試す。全候補で起動できなかったときに初めて `FallbackToSupervisorOrFail()` を呼ぶ。
2. `src/behavior_tree_runtime.cpp:414` を
   ```cpp
   const bool waitingOnAuto =
       node.fallbackLaunched || !node.fallbackJobId.empty() || node.fallbackCandidateIndex > 0;
   ```
   に変更する。

---

### [High] TD-02: タスク間依存（`TD-01`）の `TaskClose` / `TaskUpdate` トリガ欠落および IPC / CLI / MCP 未配線が残存

- **箇所**:
  - `src/taskqueue.cpp:13749-13777` (`TaskClose`), `13180-13245` (`TaskUpdate`)
  - `src/ipc_server.cpp:3415-3447` (`task_create` / `task_update`)
  - `src/bt_manager.cpp:956-983` (`LoadPersistedTrees` / `TriggerAutoRun`)
  - `src/cli.cpp`, `src/mcp_server.cpp`

#### 問題の詳細
前回レビュー（`TD-01`）で指摘した 3 点のうち `StateEvalIndex` 化のみ実施され、以下の 2 点は未解決のまま `main` に入っています：
1. **`TaskClose(id, "succeeded", ...)` / `TaskUpdate` で後続タスクが自動起動しない**:
   `BtManager::TriggerAutoRun` が呼ばれるのは BT 完了時と `LoadPersistedTrees()`（起動時）のみです。BT を伴わないタスクを手動で `task close --result succeeded` した場合や、`task update` で `after` を解除した場合、依存先タスク（`afterAutoRun: true`）は **HanchoCore を再起動するまで一切起動しません**。
2. **IPC / CLI / MCP 未配線**:
   `src/ipc_server.cpp:3415-3447` の `task_create` / `task_update` は `after` / `afterAutoRun` 引数を `TaskQueueManager` に渡しておらず、CLI・MCP からも設定できません（C++ 層＋単体テストのみの半完成状態）。

#### 詳細な修正方法
1. `src/ipc_server.cpp` の `task_close`（`result == "succeeded"` 成功時）および `task_update`（`after` 変更成功時）から `btm_->TriggerAutoRun(taskId)`（または `TaskQueueManager` のコールバック経由で `BtManager::pendingAutoRunTasks_` へ登録して `timerCv_.notify_all()`）を呼ぶ。
2. `src/ipc_server.cpp` の `task_create` / `task_update` に `after` / `afterAutoRun`（`after_auto_run` 互換含む）を配線し、`cli.cpp` / `mcp_server.cpp` および関連ドキュメントを揃えて機能を完結させる。

---

## 5. Medium / Low 指摘事項

### [Medium] BT-04: `catch` の `otherwise` 直接 SV 化が直下 `escalate` のみ対象＋`doc/bt-spec.md` の矛盾

- **箇所**: `src/behavior_tree_exec.cpp:1462-1470, 1505-1508`, `doc/bt-spec.md:127-134, 175-183`
- **問題詳細**:
  1. `startOtherwise(bool maxRetriesExceeded)` は `node.otherwiseChild->type == "escalate"` のみ判定しているため、`otherwise` が `sequence`（例: `set` + `escalate`）でラップされていると `escalateDirectToSv` が効かない。
  2. `src/behavior_tree_exec.cpp:1506` で `catch` ハンドラの `do` 失敗時に `startOtherwise(true)` へ遷移する仕様（R21）および `maxRetries` 超過時の直行 `waitForLLM(SV)`（R19）が `doc/bt-spec.md` に記載されていない。
  3. `doc/bt-spec.md:175` に旧仕様の記述（*「承認済み候補が無い場合は実装既定のエンジンを使う」*）が残っており、`4.2` / `4.3` の新仕様（`waitForLLM(SV)` へフォールバック）と矛盾している。また `L177` の `### 4.4 permit 承認の待ち（waitingForPermit）` が `## 7.` の末尾にありセクション番号 `4.4` が重複している。
- **修正方法**:
  - `otherwiseChild` 配下の `escalate`（`!responderUser`）へ再帰的に `escalateDirectToSv = true` を設定するヘルパーを導入する（または直下のみ仕様として `doc/bt-spec.md` に明記）。
  - `doc/bt-spec.md` の `4.3` に `catch` 超過／`do` 失敗時の直行 `waitForLLM(SV)` を追記し、`L175` の矛盾記述と `L177` のセクション配置を修正する。

### [Medium] BUILD-01: `CMakeLists.txt` のスモークテスト依存肥大化

- **箇所**: `CMakeLists.txt:579-629` (`llm_stream_smoke`), `928-1005` (`triage_smoke`)
- **問題詳細**:
  `41b92d4` で `ProcessManager` 3 MiB 出力テストと `TriageManager::Refresh()` テストを既存スモークテストへ追加した際、両ターゲットに `src/Terminal/src/*.cpp`・`${WCSP_SOURCES}`・`d2d1`/`dwrite`/`dwmapi`/`windowscodecs`/`libsixel.lib` が丸ごと重複追加されました。軽量だった 2 つのテストの再ビルド時間が増大し、ソース列挙の保守負荷も上がっています。
- **修正方法**:
  共通ランタイム（`ProcessManager` + `Terminal` + `WCSP` 等）を CMake の `OBJECT` / `STATIC` ライブラリに括り出して複数テストターゲット間でコンパイル結果を共有するか、重量級統合テストを `bt_ipc_smoke` 等へ寄せてビルド時間を短縮する。

### [Medium] NET-02: `TermConnection::Run()` のプロセス終了検知がポーリングのまま

- **箇所**: `src/term_server.cpp:818-824`
- **問題詳細**:
  `WcsConnection::Run()` はセッション終了コールバックで `WSASetEvent(wakeEvent_)` して `WSA_INFINITE` 待機から即座に起きる設計になった一方、`TermConnection::Run()` は `WSAWaitForMultipleEvents(..., kPollTimeoutMs, FALSE)` で定期的に `pm.GetSnapshot(jobId_, current)` を確認するポーリング方式のままです（機能破綻はないが、終了通知遅延とアイドル時起床が残る）。
- **修正方法**:
  `ProcessManager` に軽量な終了通知コールバック／イベント購読を設け、`TermConnection::Run()` でも `WSASetEvent(wakeEvent_)` で即時起床＋`WSA_INFINITE` 待機に統一する。

### [Low] 良好点および PF-14 最終検証メモ

- **良好点**:
  - `src/gui_shell_config.h` へのレイアウト永続化分離と `tests/gui_platform_smoke.cpp` のラウンドトリップ／エッジケース検証が簡潔で再利用性が高い。
  - `tests/bt_regression_smoke.cpp`（R19〜R24）は `catch` / `escalate` の複雑な分岐を非常に明快に網羅している。
  - `skills/hancho/reference/02-supervisor-rules{,-ja}.md` の共有ディレクトリ並列実行禁止ルールは実運用上のビルド衝突防止として的確（`.agents/skills/hancho/SKILL.md` は `skills/hancho/` へのポインタ構成であり乖離なし）。
  - `src/webui/app.js` ↔ `src/webui_assets.cpp` の同期（140,734 バイト完全一致）および `IpcPersistentClient` / `LocalPollWorker` / `WcsConnection` の修正は堅実。
- **PF-14（最終ビルド＆計測）状況**:
  - 本レビュー時点（2026-12-25 01:12）で `build/` 配下は 12/23〜12/24 の旧バイナリのまま、`build-verify/` で Release ビルドが実行中です。上記 **TQ-01 / BT-01（Critical）および BT-02 / BT-03（High）** を修正後に最終 Release ビルド → 全 `ctest` → 60 秒アイドル計測を完了させることを推奨します。

---

## 6. 推奨する修正順序

1. **即時修正（Critical 2 件）**:
   - `TQ-01`: `src/taskqueue.cpp:13882` の無ロック・未使用 `BuildStateEvalIndexLocked()` を削除
   - `BT-01`: `FallbackToSupervisorOrFail()` に `node.escalateDirectToSv = true;` を追加＋save/restore 回帰テストを `tests/bt_regression_smoke.cpp` に追加
2. **優先修正（High 3 件）**:
   - `BT-02`: `StartEscalateNode()` の `escalateDirectToSv` 時 `FailIfUnattended` を決定パケット生成後へ移動＋理由文を正確に分離
   - `BT-03`: `LaunchEscalateFallback()` の `StartWorker` 拒否時次候補リトライ＋`CheckTimers()` の `waitingOnAuto` に `fallbackCandidateIndex > 0` を追加
   - `TD-02`: `TaskClose("succeeded")` / `TaskUpdate` の後続自動起動トリガ追加＋IPC/CLI/MCP 配線
3. **整理・ドキュメント（Medium 3 件）**:
   - `BT-04`: `doc/bt-spec.md` の矛盾・重複整理＋`otherwise` ラッパー対応検討
   - `BUILD-01`: `CMakeLists.txt` の共通ライブラリ化でビルド時間短縮
   - `NET-02`: `TermConnection::Run()` の完全イベント駆動化
4. **最終検証（PF-14）**: Release 一括ビルド → 全 `ctest` パス → 60 秒アイドル計測を実施。
