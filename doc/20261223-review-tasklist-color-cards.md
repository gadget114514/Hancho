# タスクキューリスト行色更新バグ修正 — タスクカード CL-01〜CL-05（詳細実装ガイド付き）

- 参照元: [20261223-review-tasklist-color.md](20261223-review-tasklist-color.md)
- 対象ブランチ: `main`（0.12 系。`stable` / 0.11 系にはバックポートしない）
- ゴール: 「タスク・指示・ジョブの状態遷移、テーマ／色／彩度設定の変更、表示モード切替、終了点滅のすべてにおいて、タスクキューリスト（およびプロセスリスト）の行色が 1 フレームの取りこぼしもなく正確かつ即時に更新される」状態にする。

---

## 1. 仮の決定（実装前に合意すべき仕様判断）

| # | 論点 | 仮の決定 |
|---|---|---|
| 1 | `TaskList` / `DirectionList` の `since_version` プロトコル互換性 | 既存の整数 `since_version` / `version` フィールドを維持する。Core 側で `taskStore_.Version() + directionStore_.Version() + static_cast<int64_t>(currentRev_) + static_cast<int64_t>(btStateRev)` を返すことで、ジョブ・BT・ディレクション・タスクのいずれが変わっても単調非減少で必ず増加させ、クライアントのプロトコル破壊を避ける。 |
| 2 | `TaskStateIndexedLocked` の戻り値（`waitingForLlm` 時のタスク状態） | 既存の CLI / MCP / スモークテストとの後方互換を保つため、`TaskStateIndexedLocked` の `"running"` / `"paused"` 契約自体は変更しない。 |
| 3 | `TaskHeading` / `DirectionHeading` の完了系・待機系行色 | 設定ダイアログ「色詳細」の説明（`src/gui_dashboard.cpp:19563`）に合わせ、`succeeded` / `failed` / `blocked` / `cancelled` / `closed` / `takenOver` / `waitingForPermit` / `waitingForUser` / `waitingForLlm` / `paused` / `running` の各状態色をタスク見出し・指示見出しにも統一適用する（見出しの色の強さは既存の `RowSatKind::Task` / `RowSatKind::Direction` 彩度設定で調整される）。`DirectionHeading` の `continued`（`supersededBy` あり）は `"taskHeading"` + `faded=true` とする。 |
| 4 | `Job` の `waiting` 状態の色キー | 依存待ちジョブ（`state == "waiting"`）は `"planned"`（`ListRowKey::JobPlanned`）にマップする（`"pending"` / `"planned"` と同じ未着手系）。 |
| 5 | 折りたたみ時の終了点滅 | `TaskHeading` / `DirectionHeading` も `running` → 完了遷移を `nowRunning` で追跡し、終了点滅の対象に含める（`row.id` = `"task:..."` / `"direction:..."`）。 |
| 6 | 既存 `task_25` / `task_26` との整合 | 本カード群は `task_26` 完了後に実行する。`src/gui_dashboard.cpp` の行番号は `task_26` の変更で若干ずれ得るため、各カードでは関数名・コンテキスト文字列を基準にパッチを当てること。 |

---

## 2. カード一覧と依存関係

| ID | Phase | タイトル | 優先度 | 見積 | 依存 (`--after`) | 主な対象ファイル |
|---|---|---|---|---|---|---|
| **CL-01** | 1 | Core `TaskList` / `DirectionList` の実効バージョン修正＆回帰テスト | Critical | 45m | — | `src/taskqueue.h`, `src/taskqueue.cpp`, `src/ipc_server.cpp`, `tests/taskqueue_smoke.cpp` |
| **CL-02** | 1 | GUI スナップショット合体修正＆`ProcessOnly` キャッシュ更新・復帰同期 | Critical | 45m | `CL-01` | `src/gui_dashboard.cpp` |
| **CL-03** | 1 | 行 `kind` マッピング一元化（`TaskListRowKindFor`）・デッドコード削除＆単体テスト | High | 45m | `CL-02` | `src/task_lineage_view.h`, `src/gui_dashboard.cpp`, `tests/taskqueue_smoke.cpp` |
| **CL-04** | 2 | `LVS_OWNERDATA` / `NM_CUSTOMDRAW` 再描画・色リビジョン・`procRowColors`・EndBlink 修正 | High | 60m | `CL-03` | `src/gui_dashboard.cpp` |
| **CL-05** | 3 | Release 一括ビルド・全スモークテスト検証 | High | 25m | `CL-01`..`CL-04` | ビルド・テスト実行のみ |

> **直列実行の理由**: `CL-02` → `CL-03` → `CL-04` は `src/gui_dashboard.cpp` を共有するため直列（`--after`）で実行する。

---

## 3. 共通の約束（全カード共通）

- **Authorised edits 外のファイルは触らない**。やむを得ず触った場合は結果レポートに理由を書く。
- 各ファイルの既存改行コード（LF / CRLF）を保つ。
- 既存の有効なテストを弱めたり消したりしない。
- 動いているダッシュボードや Hancho のプロセスを起動・終了しない。
- コミットは別指示があるまで行わない。
- 行番号は `task_26` 完了後の最新ソースで関数名・周辺コードを照合して適用すること。

---

## 4. 各タスクカード詳細実装ガイド

---

### CL-01: Core `TaskList` / `DirectionList` の実効バージョン修正＆回帰テスト

- **優先度**: Critical / **見積**: 45 min / **前提**: なし
- **Authorised edits**: `src/taskqueue.h`, `src/taskqueue.cpp`, `src/ipc_server.cpp`, `tests/taskqueue_smoke.cpp`
- **対応レビュー項目**: R1

#### 変更 1: `TaskList` / `DirectionList` シグネチャに `uint64_t btStateRev = 0` を追加（`src/taskqueue.h`）

`TaskQueueManager` の宣言（`DirectionList` と `TaskList`）に末尾デフォルト引数 `uint64_t btStateRev = 0` を追加する（既存呼び出し元のソース互換性を保つ）：

```cpp
std::string DirectionList(const std::string& taskIdFilter, const std::string& stateFilter,
                          int64_t limit, std::string& outError, int64_t sinceVersion = -1,
                          uint64_t btStateRev = 0);

std::string TaskList(const std::string& stateFilter, int64_t limit, std::string& outError,
                     int64_t sinceVersion = -1, int64_t finishedLimit = -1,
                     const std::string& before = "", const std::string& query = "",
                     uint64_t btStateRev = 0);
```

また、両メソッドで共有する実効バージョン計算ヘルパー（`private` メンバ関数、要 `mutex_` 保持）を `TaskQueueManager` に追加する：

```cpp
int64_t EffectiveListVersionLocked(uint64_t btStateRev) const;
```

#### 変更 2: 実効バージョン計算と `sinceVersion` 判定（`src/taskqueue.cpp`）

```cpp
int64_t TaskQueueManager::EffectiveListVersionLocked(uint64_t btStateRev) const {
    // 4 要素すべて同一 core 起動内では非負かつ単調非減少（再起動時は bootId_ が変わる）。
    // ジョブ状態遷移 (currentRev_)、BT 状態遷移 (btStateRev)、ディレクション/タスク編集
    // のいずれが起きても version が必ず進むため、動的計算 state/waitingFor の更新を取りこぼさない。
    return taskStore_.Version() + directionStore_.Version() +
           static_cast<int64_t>(currentRev_) + static_cast<int64_t>(btStateRev);
}
```

1. **`DirectionList`**（`src/taskqueue.cpp`、`DirectionList` 定義）:
   - `SyncExternalDirectionChangesLocked();` に加えて `SyncExternalTaskChangesLocked();` も呼ぶか、`const bool dirsChanged = SyncExternalDirectionChangesLocked();` を受け取り：
   ```cpp
   const bool dirsChanged = SyncExternalDirectionChangesLocked();
   const int64_t version = EffectiveListVersionLocked(btStateRev);
   if (!dirsChanged && sinceVersion >= 0 && sinceVersion == version && taskIdFilter.empty() &&
       stateFilter.empty() && limit <= 0) {
       return nlohmann::json{{"ok", true}, {"version", version}, {"unchanged", true},
                             {"boot", bootId_}}.dump();
   }
   ```
   - 末尾の返却 JSON でも同じ `version` を返す（`{"ok", true}, {"version", version}, {"boot", bootId_}, {"directions", directions}`）。

2. **`TaskList`**（`src/taskqueue.cpp`、`TaskList` 定義）:
   ```cpp
   const bool dirsChanged = SyncExternalDirectionChangesLocked();
   const bool tasksChanged = SyncExternalTaskChangesLocked();
   const int64_t version = EffectiveListVersionLocked(btStateRev);
   if (!dirsChanged && !tasksChanged && sinceVersion >= 0 && sinceVersion == version &&
       stateFilter.empty() && limit <= 0 && finishedLimit == 0 && before.empty() && query.empty()) {
       return nlohmann::json{{"ok", true}, {"version", version}, {"unchanged", true},
                             {"boot", bootId_}}.dump();
   }
   ```
   - 末尾の返却 JSON でも同じ `version` を返す。

#### 変更 3: `IpcServer` から `btm_->StateRevision()` を渡す（`src/ipc_server.cpp`）

1. `action == "task_list"`（`src/ipc_server.cpp:3107` 付近）:
   ```cpp
   const uint64_t btRev = btm_ ? btm_->StateRevision() : 0;
   resp = tqm_.TaskList(JsonGetString(reqJson, "state", ""),
                        req.value("limit", int64_t(0)), err, sinceVer,
                        finishedLimit,
                        JsonGetString(reqJson, "before", ""),
                        JsonGetString(reqJson, "query", ""),
                        btRev);
   ```
2. `dirAction == "direction_list"`（`src/ipc_server.cpp:3286` 付近）:
   ```cpp
   const uint64_t btRev = btm_ ? btm_->StateRevision() : 0;
   resp = tqm_.DirectionList(taskId, JsonGetString(reqJson, "state", ""),
                             req.value("limit", int64_t(0)), err, sinceVer,
                             btRev);
   ```

#### 変更 4: 回帰テスト追加（`tests/taskqueue_smoke.cpp`）

以下を検証するテストケースを追加する：
1. タスク＋ディレクション（またはカード）＋ジョブを作成し、`TaskList("", 0, err, -1, 0, "", "", 0)` と `DirectionList("", "", 0, err, -1, 0)` を呼んで初期 `vTask0` / `vDir0` を取得する。
2. 何も変更せず `sinceVersion = vTask0` / `vDir0` で再呼び出し → 両方 `unchanged == true` を確認。
3. 同じ `btStateRev = 0` のままジョブ状態を変更（例: `TaskQueueAdd` やキャンセル/状態更新で `currentRev_` を進める）→ `TaskList(..., vTask0, 0, "", "", 0)` と `DirectionList(..., vDir0, 0)` の両方が `unchanged == false` かつ `version > vTask0` / `version > vDir0` で最新 `state` を返すことを確認。
4. ジョブ変更なしで `btStateRev` を `0 -> 1` に増やして呼び出し → 両方 `unchanged == false` かつ `version` が増加することを確認。
5. 再び同じ `version` と `btStateRev = 1` で呼び出し → 両方 `unchanged == true` に戻ることを確認。

#### 完了条件
- `taskqueue_smoke` と `bt_ipc_smoke` がビルド＆全件 PASS すること。

---

### CL-02: GUI スナップショット合体修正＆`ProcessOnly` キャッシュ更新・復帰同期

- **優先度**: Critical / **見積**: 45 min / **前提**: `CL-01`
- **Authorised edits**: `src/gui_dashboard.cpp`
- **対応レビュー項目**: R1（クライアント互換保険）, R2, R3

#### 変更 1: `DashboardDataFetchThread` の `task_list` / `direction_list` ポーリング補強（`src/gui_dashboard.cpp:2960-3025` 付近）

1. `task_list` の `sinceTasks` 判定で、`(lastWasLive && !liveNow)` に加えて `jobsChanged || republishJobs` も含める：
   ```cpp
   const bool forceTaskRefresh = (lastWasLive && !liveNow) || jobsChanged || republishJobs;
   const int64_t sinceTasks = forceTaskRefresh ? -1 : workerTasksVersion;
   ```
2. `direction_list` の `sinceDirs` 判定にも同様に適用する：
   ```cpp
   const bool forceDirRefresh = (lastWasLive && !liveNow) || jobsChanged || republishJobs;
   const int64_t sinceDirs = forceDirRefresh ? -1 : workerDirectionsVersion;
   nlohmann::json req = {{"action", "direction_list"}, {"since_version", sinceDirs}};
   ```
   - これにより `CL-01` 適用済みの Core では高速な `version` 比較と完全同期し、仮に古い Core と接続した場合でもジョブ／仮想行変化のたびにタスク・ディレクション状態が必ず最新化される。

#### 変更 2: スナップショット合体（coalescing）で変更フラグを必ず引き継ぐ（`src/gui_dashboard.cpp:3515-3585` 付近）

`if (st->fetchedSnapshot.seq != 0 && st->fetchedSnapshot.seq != st->dataFetchConsumedSeq)` ブロックの先頭に以下を追加する：

```cpp
if (prev.jobsChanged) snapshot.jobsChanged = true;
if (prev.tasksChanged) snapshot.tasksChanged = true;
if (prev.directionsChanged) snapshot.directionsChanged = true;
if (prev.usageChanged) snapshot.usageChanged = true;
```

※ `snapshot.tasks` / `snapshot.directions` / `snapshot.jobs` / `snapshot.jobUsageByKey` 自体は最新ワーカー状態（`st->fetchedTasks` / `st->fetchedDirections` / `lastPublishedJobs` / `lastPublishedUsage`）が既に入っているため、フラグを OR 継承すれば UI スレッドが `cachedTasks` / `cachedDirections` / `cachedParsedJobs` / `cachedJobUsage` を必ず取り込む。

#### 変更 3: `ProcessOnly` モード中もキャッシュを更新し、復帰時に即時再描画（`src/gui_dashboard.cpp:10770-10810`, `28700-28725` 付近）

1. **`RefreshTaskQueueData`**（`L10773-10804` 付近）:
   - `if (st->listDisplayMode == ListDisplayMode::ProcessOnly) return;` を **`if (haveSnapshot) { ... }` によるキャッシュ更新の直後** へ移動する：
   ```cpp
   bool jobsChanged = false;
   bool tasksChanged = false;
   bool dirsChanged = false;
   bool usageChanged = false;
   if (haveSnapshot) {
       if (snapshot.jobs && (snapshot.jobsChanged || st->cachedParsedJobs != snapshot.jobs)) {
           st->cachedParsedJobs = snapshot.jobs;
           ++st->cachedParsedJobsSeq;
           jobsChanged = true;
       }
       st->taskListHasLiveState = snapshot.hasLiveState;
       if (snapshot.jobUsageByKey &&
           (snapshot.usageChanged || st->cachedJobUsage != snapshot.jobUsageByKey)) {
           st->cachedJobUsage = snapshot.jobUsageByKey;
           usageChanged = true;
       }
       if (snapshot.tasksChanged || snapshot.tasksVersion != st->lastTasksVersion) {
           st->cachedTasks = std::move(snapshot.tasks);
           st->lastTasksVersion = snapshot.tasksVersion;
           tasksChanged = true;
       }
       if (snapshot.directionsChanged || snapshot.directionsVersion != st->lastDirectionsVersion) {
           st->cachedDirections = std::move(snapshot.directions);
           st->lastDirectionsVersion = snapshot.directionsVersion;
           dirsChanged = true;
       }
   }
   if (!st->hwndTaskList) return;
   if (st->listDisplayMode == ListDisplayMode::ProcessOnly) return;
   ```
   - ※ `if (!useCachedList && !haveSnapshot && st->cachedParsedJobs)` の `WakeDashboardDataFetch(st)` は `ProcessOnly` の後に残す。
2. **`IDC_BTN_VIEW_TASKS`**（`L28703-28722` 付近）:
   - `listDisplayMode` を切り替えたあと、`LayoutControls` の直後に、新しいモードが `ProcessOnly` でなければ `RefreshTaskQueueData(st, /*force=*/true, /*useCachedList=*/true);` を即時呼び出し、その後 `RefreshDashboardData(st);` を呼ぶ。
   - さらに `WM_SIZE`（最小化からの復帰 `SIZE_RESTORED` / `SIZE_MAXIMIZED`）やトレイ復帰でウィンドウが再表示される箇所でもキャッシュ済みタスクリストが未描画のままにならないよう、`st->listDisplayMode != ListDisplayMode::ProcessOnly` 時に `RefreshTaskQueueData(st, false, true)` が動く経路を確認・補強する。

#### 完了条件
- `Hancho` ターゲットが警告なく Release ビルドできること。

---

### CL-03: 行 `kind` マッピング一元化（`TaskListRowKindFor`）・デッドコード削除＆単体テスト

- **優先度**: High / **見積**: 45 min / **前提**: `CL-02`
- **Authorised edits**: `src/task_lineage_view.h`, `src/gui_dashboard.cpp`, `tests/taskqueue_smoke.cpp`
- **対応レビュー項目**: R4, R8

#### 変更 1: 純粋関数 `TaskListRowKindFor` を `src/task_lineage_view.h` に追加

`DirectionDisplayState` の直後（`src/task_lineage_view.h:1365` 付近）に追加する：

```cpp
// Maps a TaskDisplayRow to the row-color kind key consumed by JobKindBaseColor in the GUI.
// Keeps TaskHeading, DirectionHeading and Job rows consistent with Settings -> Color details.
inline std::string TaskListRowKindFor(const TaskDisplayRow& row,
                                      const std::string& lastAttemptReason = "",
                                      bool jobPaused = false) {
    auto mapCommonState = [](const std::string& state, const char* fallback) -> std::string {
        if (state == "running") return "running";
        if (state == "paused") return "paused";
        if (IsWaitForLlmState(state)) return "waitingForLlm";
        if (state == "waitingForUser") return "waitingForUser";
        if (state == "waitingForPermit") return "waitingForPermit";
        if (state == "failed") return "failed";
        if (state == "blocked") return "blocked";
        if (state == "succeeded") return "succeeded";
        if (state == "cancelled") return "cancelled";
        if (state == "closed") return "closed";
        if (state == "takenOver") return "takenOver";
        if (state == "standby") return "standby";
        if (state == "planned" || state == "pending" || state == "waiting") return "planned";
        return fallback;
    };

    if (row.kind == TaskDisplayRowKind::TaskHeading) {
        if (row.taskState == "open") return "taskOpen";
        return mapCommonState(row.taskState, "taskHeading");
    }
    if (row.kind == TaskDisplayRowKind::DirectionHeading) {
        const std::string disp = DirectionDisplayState(row);
        if (disp == "continued") return "taskHeading";
        if (disp == "open") return "taskOpen";
        return mapCommonState(disp, "taskHeading");
    }
    if (row.kind == TaskDisplayRowKind::Job) {
        const std::string state = row.jobJson.is_object()
            ? row.jobJson.value("state", std::string())
            : std::string();
        if (jobPaused || state == "paused") return "paused";
        if (state == "failed") {
            if (lastAttemptReason == "timed_out" || lastAttemptReason == "idle_timed_out" ||
                lastAttemptReason == "startup_timed_out") {
                return "timeout";
            }
            return "failed";
        }
        return mapCommonState(state, "other");
    }
    return "other";
}
```

#### 変更 2: `src/gui_dashboard.cpp` の 3 箇所を `pc::TaskListRowKindFor` に置換

1. **`TaskHeading`**（`L10965-10971` 付近）:
   ```cpp
   row.kind = pc::TaskListRowKindFor(drow);
   ```
2. **`DirectionHeading`**（`L11031-11040` 付近）:
   ```cpp
   row.kind = pc::TaskListRowKindFor(drow);
   ```
   （不要になった `isBtStandby` ローカル変数を削除する。）
3. **`Job`**（`L11183-11195` 付近）:
   ```cpp
   row.kind = pc::TaskListRowKindFor(drow, lastReason, jobPaused);
   ```
4. **デッドコード `TaskRowPaintFor` の削除**（`L10483-10516` 付近）:
   - 呼び出し元がないことを確認の上、`TaskRowPaintFor` を削除し、`RebuildTaskRowColors` に一本化する（`struct TaskRowPaint` と `TaskRowTextFor` は `RebuildTaskRowColors` が使用するため残す）。

#### 変更 3: `TaskListRowKindFor` 単体テスト追加（`tests/taskqueue_smoke.cpp`）

以下を全件テストする：
- `Job`: `waiting` → `"planned"`, `pending` → `"planned"`, `planned` → `"planned"`, `running` → `"running"`, `paused`（または `jobPaused=true`）→ `"paused"`, `failed` + `timed_out`/`idle_timed_out`/`startup_timed_out` → `"timeout"`, `failed` + `nonzero_exit` → `"failed"`, `succeeded`/`blocked`/`cancelled`/`closed`/`takenOver`/`waitingForPermit`/`waitingForUser` → 各同名キー, `waitForLLM(SV)` / `waitForLLM(Auto)` → `"waitingForLlm"`.
- `DirectionHeading`:
  - `closed` + `directionResult="failed"` → `"failed"`
  - `closed` + `directionResult="succeeded"` → `"succeeded"`
  - `closed` + `directionResult="cancelled"` → `"cancelled"`
  - `supersededBy="dir_2"` + `directionState="failed"` → `"taskHeading"`
  - `!isCard && directionKind="bt" && directionState="planned"` → `"standby"`
  - `isCard && directionState="planned" && waitingFor={"C-1"}` → `"planned"`
  - `running` / `succeeded` / `failed` / `paused` / `takenOver` → 各対応キー
- `TaskHeading`:
  - `open` → `"taskOpen"`
  - `running` / `paused` / `failed` / `succeeded` / `cancelled` / `closed` → 各対応キー

#### 完了条件
- `Hancho` と `taskqueue_smoke` がビルドでき、`taskqueue_smoke.exe` が全件 PASS すること。

---

### CL-04: `LVS_OWNERDATA` / `NM_CUSTOMDRAW` 再描画・色リビジョン・`procRowColors`・EndBlink 修正

- **優先度**: High / **見積**: 60 min / **前提**: `CL-03`
- **Authorised edits**: `src/gui_dashboard.cpp`
- **対応レビュー項目**: R5, R6, R7

#### 変更 1: グローバル色設定リビジョン `g_listColorRevision` と `DashboardState` フィールド追加

1. `g_listRowBg` 定義付近（`L4055` 付近）に単調カウンタを追加：
   ```cpp
   static uint64_t g_listColorRevision = 1;
   static void BumpListColorRevision() { ++g_listColorRevision; }
   ```
2. 以下の全箇所で `BumpListColorRevision()` を呼ぶ：
   - `ApplyTheme()` の末尾（システムダーク切替 `WM_SETTINGCHANGE` 含む全テーマ変更を網羅）
   - `ApplyListRowBgChange()` の先頭（個別色変更・彩度変更・既定に戻すを網羅）
   - 設定読込（`LoadShellConfig` 等で `g_listRowBg` / `g_rowSatPercent` を読み込んだ直後）
3. `DashboardState`（`L1330` 付近）に `uint64_t taskRowColorRev = 0;` を追加する。

#### 変更 2: `RebuildTaskRowColors` と `RebuildProcRowColors`（`L10525` 付近）

1. **`RebuildTaskRowColors(DashboardState* st)`**:
   - 先頭で `st->customDrawTaskRowIdx = -1;` をリセット。
   - 末尾で `st->taskRowColorRev = g_listColorRevision;` を記録。
2. **`RebuildProcRowColors(DashboardState* st)`** を新設：
   ```cpp
   static void RebuildProcRowColors(DashboardState* st) {
       if (!st) return;
       st->customDrawProcRowIdx = -1;
       std::unordered_map<int, const ProcessSnapshot*> snapById;
       snapById.reserve(st->cachedSnapshots.size());
       for (const auto& s : st->cachedSnapshots) snapById[s.id] = &s;
       st->procRowColors.resize(st->procDisplayIds.size());
       st->procRowHasCustom.resize(st->procDisplayIds.size());
       st->procRowIsRunning.resize(st->procDisplayIds.size());
       for (size_t i = 0; i < st->procDisplayIds.size(); ++i) {
           auto it = snapById.find(st->procDisplayIds[i]);
           if (it == snapById.end()) {
               st->procRowColors[i] = {g_theme.panel, g_theme.listText};
               st->procRowHasCustom[i] = false;
               st->procRowIsRunning[i] = false;
               continue;
           }
           const ProcessSnapshot& s = *it->second;
           COLORREF customBg = 0;
           const bool hasCustom = ProcessRowCustomBg(s, customBg);
           st->procRowColors[i] = {GetStateRowBgColor(s),
                                   hasCustom ? ListRowTextFor(customBg) : g_theme.listText};
           st->procRowHasCustom[i] = hasCustom;
           st->procRowIsRunning[i] = (s.state == ProcState::Running);
       }
   }
   ```
3. **`ApplyListTheme(st)`**（`L17663` 付近）と **`RecolorDashboardLists(st)`**（`L11690` 付近）で、`RebuildTaskRowColors(st)` に加えて **`RebuildProcRowColors(st)`** も呼ぶ。さらに両リストに対して `RedrawWindow(..., RDW_FRAME | RDW_INVALIDATE | RDW_ERASE)`（必要に応じて `ListView_RedrawItems(hwnd, 0, count - 1)`）を呼ぶ。

#### 変更 3: `RefreshTaskQueueData` の早期 return ガードと変更行単位 `ListView_RedrawItems`（`L11610-11685` 付近）

1. **折りたたみ時も含めた `nowRunning` 追跡**:
   - `TaskHeading`（`L10965` 付近）で `if (drow.taskState == "running") nowRunning.insert(row.id);`
   - `DirectionHeading`（`L11033` 付近）で `if (drow.directionState == "running") nowRunning.insert(row.id);`
2. **早期 return 条件の強化（`L11626` 付近）**:
   ```cpp
   const bool colorThemeChanged = (st->taskRowColorRev != g_listColorRevision) ||
                                  (st->taskRowColors.size() != newJobIds.size());
   if (newRows == st->lastTaskRows && sameOrder && sameCount &&
       !jobStatesChanged && !rowPaintChanged && !colorThemeChanged) {
       st->taskDisplayRows = std::move(keptDisplayRows);
       st->taskJobStates = std::move(newJobStates);
       st->taskRowPaintKeys = std::move(newRowPaintKeys);
       st->liveTaskCountdownRows = std::move(newLiveRows);
       return;
   }
   ```
3. **確実な再描画パス（`L11655-11685` 付近）**:
   - `sameCount && sameOrder && !colorThemeChanged` の場合：
     - 変更前後のセル文字列（`newRows` vs `st->lastTaskRows`）、`newJobStates` vs `st->taskJobStates`、`newRowPaintKeys` vs `st->taskRowPaintKeys`、および再構築後の `taskRowColors`（旧 `prevColors` との比較）を比較して `changedRows` を収集する。
     - 配列をムーブ＆`RebuildTaskRowColors(st)` したあと、**`WM_SETREDRAW` ロックなしで** 変更行のみ `ListView_RedrawItems(st->hwndTaskList, row, row)` を呼ぶ（`RefreshProcessListUi` と同じ方式。行テキストや行色が 1 行だけ変わったときのチラつきを防ぎつつ、ダブルバッファ ListView へ確実に再描画を通知する）。
   - `!sameCount || !sameOrder || colorThemeChanged` の場合：
     - 既存どおり `WM_SETREDRAW FALSE` → 配列ムーブ → `RebuildTaskRowColors(st)` → `ListView_SetItemCountEx` / 選択復元 / スクロール復元 → `WM_SETREDRAW TRUE` のあと、
     - `RedrawWindow(st->hwndTaskList, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);` を呼ぶ（行数減少時の下余白残りやテーマ一括切替時の残像を防ぐ）。

#### 変更 4: `NM_CUSTOMDRAW` 共通色解決と選択・点滅整合（`L29110-29158` 付近）

1. 小ヘルパー関数を追加：
   ```cpp
   static void ResolveTaskRowDrawColor(const DashboardState* st, HWND hwndList, int idx,
                                       UINT uItemState, COLORREF& outBg, COLORREF& outFg) {
       const bool selected = ((uItemState & CDIS_SELECTED) != 0) ||
                             (idx >= 0 && (ListView_GetItemState(hwndList, idx, LVIS_SELECTED) & LVIS_SELECTED) != 0);
       outBg = g_theme.panel;
       outFg = g_theme.listText;
       if (selected) {
           outBg = g_theme.rowSelected;
           outFg = ListRowTextFor(outBg);
           return;
       }
       if (st && idx >= 0 && idx < static_cast<int>(st->taskRowColors.size())) {
           outBg = st->taskRowColors[static_cast<size_t>(idx)].bg;
           outFg = st->taskRowColors[static_cast<size_t>(idx)].text;
           if (!st->taskEndBlinkUntil.empty() &&
               idx < static_cast<int>(st->taskJobIds.size()) &&
               IsEndBlinkOn(st, st->taskEndBlinkUntil, st->taskJobIds[static_cast<size_t>(idx)])) {
               outBg = BlendColor(outBg, g_theme.accent, 0.6f);
               outFg = ListRowTextFor(outBg);
           }
       }
   }
   ```
2. `IDC_LIST_TASKS` の `CDDS_ITEMPREPAINT` と `CDDS_ITEMPREPAINT | CDDS_SUBITEM` フォールバックの両方で `ResolveTaskRowDrawColor` を呼ぶ（`CDDS_ITEMPREPAINT` でキャッシュした `customDrawTaskRowIdx/Bg/Text` はそのまま使い、キャッシュミス時にも点滅・選択色が完全一致するようにする）。

#### 変更 5: `TickEndBlink` の確実な行再描画（`L5888-5911` 付近）

- `TickEndBlink(DashboardState* st)` で、点滅中および今フレームで期限切れになった ID（`dirtyProcIds` / `dirtyTaskIds`）を集め：
  - `st->customDrawTaskRowIdx = -1;` / `st->customDrawProcRowIdx = -1;` をリセット。
  - `st->hwndTaskList` では `st->taskJobIds` の一致行に対して `ListView_RedrawItems(st->hwndTaskList, row, row)` を呼ぶ（`st->hwndList` でも `st->procDisplayIds` の一致行に対して `ListView_RedrawItems(st->hwndList, row, row)` を呼ぶ）。

#### 完了条件
- `Hancho` ターゲットが警告なく Release ビルドできること。

---

### CL-05: Release 一括ビルド・全スモークテスト検証

- **優先度**: High / **見積**: 25 min / **前提**: `CL-01`, `CL-02`, `CL-03`, `CL-04`
- **Authorised edits**: なし（ビルド・テスト実行および最小限のコンパイル/テスト修正のみ）

#### 検証手順
1. 一括ビルド：
   ```powershell
   cmake --build build-verify --config Release --parallel --target Hancho HanchoCore hancho-cli taskqueue_smoke bt_ipc_smoke gui_platform_smoke
   ```
2. 自動テスト全件実行：
   - `build-verify\Release\taskqueue_smoke.exe`
   - `build-verify\Release\bt_ipc_smoke.exe`
   - `build-verify\Release\gui_platform_smoke.exe`
3. 結果確認：
   - `TaskList` / `DirectionList` 実効バージョン回帰テスト PASS
   - `TaskListRowKindFor` 全状態単体テスト PASS
   - 既存テストすべて退行なし
   - `git diff --stat` で変更ファイルが想定範囲内であることを確認（コミットはしない）
