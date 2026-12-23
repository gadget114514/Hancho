# タスクキューリスト行色更新のコードレビュー（2026-12-23）

## 結論（エグゼクティブサマリー）

タスクキューリスト（`IDC_LIST_TASKS`）で行の背景色・文字色が正しく更新されない／古い色のまま固まる現象は、単一箇所の描画ミスではなく、**① Core 側の増分バージョン判定の穴、② GUI ワーカー〜UI スレッド間のスナップショット合体・キャッシュ破棄、③ 行種別（`kind`）への状態マッピング欠落、④ Win32 `LVS_OWNERDATA` / `NM_CUSTOMDRAW` 側のキャッシュと再描画手順の不備** の 4 層が重なって発生しています。

特に **最重大（Critical #1）** の「`task_list` / `direction_list` の `since_version` がジョブ・BT 状態遷移で一切進まない」不具合は、**複数タスクが同時に稼働している状況（例：`task_25` と `task_26` が並行存在）や、タスク開始・失敗・待機への遷移時に 100% 再現**し、見出し行の状態表示と行色を古いまま凍結させます。

---

## 重大度別・発見事項一覧

| # | 重大度 | 層 | 概要 | 主な該当箇所 |
|---|---|---|---|---|
| **R1** | **Critical** | Core / IPC / Worker | `task_list` / `direction_list` の `since_version` が `TaskStore::Version()` / `DirectionStore::Version()` しか見ず、ジョブ・BT 状態遷移で `unchanged: true` を返し続ける | `src/taskqueue.cpp:11520-11525, 13092-13097`, `src/gui_dashboard.cpp:2982-3016`, `src/task_lineage_view.h:593-600` |
| **R2** | **Critical** | GUI Worker → UI | スナップショット合体（coalescing）で `tasksChanged` / `directionsChanged` / `jobsChanged` / `usageChanged` が消失し、更新がロストする | `src/gui_dashboard.cpp:3515-3585, 10784-10804` |
| **R3** | **Critical** | GUI Display Mode | `ProcessOnly` モード中にスナップショットを消費したまま破棄し、`TaskOnly` / `TwoRows` へ戻しても再描画されない | `src/gui_dashboard.cpp:10774, 28703-28720` |
| **R4** | **High** | GUI Row Kind | `Job` の `waiting` 欠落、`DirectionHeading` の `DirectionDisplayState` 未使用、`TaskHeading` / `DirectionHeading` の完了系・待機系状態がすべて `"taskHeading"` に潰れる | `src/gui_dashboard.cpp:10965-10971, 11033-11040, 11183-11195` |
| **R5** | **High** | Win32 ListView / CustomDraw | `RebuildTaskRowColors` のキャッシュ未リセット、早期 return の色リビジョン未チェック、`sameCount` 時の `ListView_RedrawItems` 欠如、`SUBITEM` フォールバックの点滅欠落・選択文字色不整合 | `src/gui_dashboard.cpp:10525-10548, 11598, 11626-11685, 29110-29158` |
| **R6** | **Medium** | GUI Theme / Settings | `ApplyListTheme` / `RecolorDashboardLists` が `procRowColors` を再構築しないため、テーマ・色変更後もプロセスリスト色が古いまま残る | `src/gui_dashboard.cpp:11690-11703, 17663-17684` |
| **R7** | **Medium** | GUI EndBlink | 終了点滅が `Job` 行のみで折りたたみ済みタスク/指示見出しが点滅せず、`TickEndBlink` も全画面 `InvalidateRect(..., FALSE)` のみ | `src/gui_dashboard.cpp:5888-5911, 11197, 11611` |
| **R8** | **Low** | Maintainability | `TaskRowPaintFor` がデッドコードとして残存し `RebuildTaskRowColors` と二重化している | `src/gui_dashboard.cpp:10483-10548` |

---

## 詳細分析

### R1 [Critical]: `task_list` / `direction_list` の `since_version` がジョブ・BT 状態遷移で進まない

#### 原因
1. **`src/taskqueue.cpp:13092-13097` (`TaskQueueManager::TaskList`)**:
   ```cpp
   const int64_t version = taskStore_.Version();
   if (!dirsChanged && !tasksChanged && sinceVersion >= 0 && sinceVersion == version &&
       stateFilter.empty() && limit <= 0 && finishedLimit == 0 && before.empty() && query.empty()) {
       return nlohmann::json{{"ok", true}, {"version", version}, {"unchanged", true},
                             {"boot", bootId_}}.dump();
   }
   ```
2. **`src/taskqueue.cpp:11520-11525` (`TaskQueueManager::DirectionList`)**:
   ```cpp
   const int64_t version = directionStore_.Version();
   if (sinceVersion >= 0 && sinceVersion == version && taskIdFilter.empty() &&
       stateFilter.empty() && limit <= 0) {
       return nlohmann::json{{"ok", true}, {"version", version}, {"unchanged", true},
                             {"boot", bootId_}}.dump();
   }
   ```
3. `TaskStore::Version()`（`src/task_store.h:71`）と `DirectionStore::Version()`（`src/direction_store.h:72`）は、それぞれの JSON レコードファイル（`tasks/<id>.json` / `directions/<id>.json`）を `Create` / `Save` / `Remove` / 外部変更リロードしたときしかインクリメントされません。実際、`src/direction_store.h:20` のコメントにも「Its execution state is computed from its jobs / BT and is never stored here」と明記されています。
4. しかし `TaskList` の各要素の `state` は `TaskStateIndexedLocked(idx, id)` から、`DirectionList` の `state` / `result` / `waitingFor` は `DirectionStateIndexedLocked(idx, id)` から **ジョブと BT の現在状態を使って動的計算** されます。
5. 一方、GUI ワーカー（`src/gui_dashboard.cpp:2982-3016`）は次の実装になっています：
   - `task_list` で `since_version = -1` を送るのは **`lastWasLive && !liveNow`（全タスク通じて最後の 1 個の実行中ジョブが終わった瞬間）のみ**。
   - 別のタスクやジョブがまだ動いている間（`lastWasLive && liveNow`）や、`open → running` / `running → failed` / `running → paused` / `running → waitingForLlm` に変わった瞬間は `workerTasksVersion` を送り続け、Core は `unchanged: true` を返し続けます。
   - **`direction_list` (`L3004`) には `since_version = -1` にする分岐自体が存在しません**。
6. さらに `BuildTaskDisplayRows`（`src/task_lineage_view.h:593-600`）は `m.state` に `cachedTasks` から受け取った値をそのまま保持し、`if (m.state.empty())` の場合しかライブの `realJobs` から再計算しません。`DirectionHeading` も BT 仮想行（`virtualJob`）が存在する BT ディレクションだけは `L763-774` で上書きされますが、**ジョブのみのディレクション（`kind="jobs"`）やカード依存（`waitingFor`）が解消された `planned` カード** は `cachedDirections` の古い値がそのまま残ります。

#### 再現シナリオ
- `task_25` と `task_26` が両方存在し、片方が実行中のままもう片方が `running → succeeded` または `running → failed` に遷移すると、`liveNow` が `true` のままなので `task_list` が `unchanged: true` を返し、完了したタスクの見出し行が **実行中の色（および状態）のまま** 固まる。
- 待機中（`open`）のタスクに属するジョブが起動して `running` になっても、`tasks/<id>.json` が書き換わらなければ `TaskHeading` が `taskOpen` の色のまま残る。
- `kind="jobs"` のディレクション（例：`taskqueue add` で登録されたチェーン）のジョブが `pending → running → succeeded/failed` と遷移しても、`direction_list` が `unchanged: true` のままのため、`DirectionHeading` の色が変わらない。
- カード A が完了してカード B の依存（`waitingFor`）が解消されても、`direction_list` が更新されず依存待ち表示・色が残る。

#### 修正方針
- **Core 側（根本修正）**: `TaskList` と `DirectionList` に `uint64_t btStateRev = 0` 引数を追加し、`IpcServer` から `btm_ ? btm_->StateRevision() : 0` を渡す。実効バージョンを
  ```cpp
  const int64_t version = taskStore_.Version()
                        + directionStore_.Version()
                        + static_cast<int64_t>(currentRev_)
                        + static_cast<int64_t>(btStateRev);
  ```
  の単調非減少和とする（4 要素すべて非負かつ単調非減少、Core 再起動時は `bootId_` でリセットされるため既存の `since_version` プロトコルと 100% 後方互換）。
- **GUI ワーカー側（古い Core との互換保険）**: `jobsChanged`（ジョブまたは仮想行に変化があったサイクル）では `task_list` / `direction_list` の `since_version` に `-1` を送る。新しい Core ではそもそも `version` が進むため余分な負荷にならず、旧 Core でも色凍結を防げる。

---

### R2 [Critical]: スナップショット合体（coalescing）で変更フラグが消失する

#### 原因
- `src/gui_dashboard.cpp:3515-3585` のワーカースレッド側合体処理で、UI スレッドが未消費の `st->fetchedSnapshot`（`prev`）を新しい `snapshot` で上書きするとき、`hasProcesses` / `hasCounts` / `hasTriage` / `hasChatStatus` / `hasMemoryStats` / `hasUsagePoints` / `hasEngineHealth` / `hasTranslationRev` は `prev` から引き継いでいます。
- しかし **`prev.jobsChanged`、`prev.tasksChanged`、`prev.directionsChanged`、`prev.usageChanged` が一切引き継がれていません**。
- たとえばウィンドウリサイズ中（`st->inSizeMove`）や重い描画中に：
  1. 1 回目のポーリングで強制取得（`since_version = -1`）またはバージョン不変更新により `prev.tasksChanged = true` のスナップショットが生成される。
  2. UI が読む前に 2 回目のポーリングが走り、`unchanged: true` により `snapshot.tasksChanged = false` で上書きされる。
  3. UI スレッドの `RefreshTaskQueueData`（`L10794-10803`）は `if (snapshot.tasksChanged || snapshot.tasksVersion != st->lastTasksVersion)` を見て両方 `false` と判定し、`st->cachedTasks` を更新せず捨てる。

#### 修正方針
- 合体ブロックで以下を必ず OR 継承する：
  - `if (prev.jobsChanged) snapshot.jobsChanged = true;`
  - `if (prev.tasksChanged) snapshot.tasksChanged = true;`
  - `if (prev.directionsChanged) snapshot.directionsChanged = true;`
  - `if (prev.usageChanged) snapshot.usageChanged = true;`

---

### R3 [Critical]: `ProcessOnly` モード中のスナップショット破棄と復帰時の再描画欠落

#### 原因
1. `WM_PC_DASH_SNAPSHOT`（`src/gui_dashboard.cpp:28388-28396`）がスナップショットを消費して `RefreshTaskQueueData(st, triageChanged, false, &snapshot)` を呼ぶ。
2. `RefreshTaskQueueData`（`L10774`）は **`if (st->listDisplayMode == ListDisplayMode::ProcessOnly) return;` を `snapshot` のキャッシュ格納（`L10784-10804`）より前に置いている** ため、`ProcessOnly` 表示中に届いたジョブ・タスク・ディレクション更新が `st->cachedParsedJobs` / `st->cachedTasks` / `st->cachedDirections` に一切入らず捨てられる。
3. その後、ユーザーが `IDC_BTN_VIEW_TASKS`（`L28703-28720`）で `TaskOnly` または `TwoRows` に切り替えても、`RefreshDashboardData(st)` はワーカーを wake するだけ。ワーカー側で直近の変化がなければ `L3433` でスナップショット送信がスキップされ、**タスクリストは `ProcessOnly` に切り替える前の古い行と色のまま固まる**。

#### 修正方針
1. `RefreshTaskQueueData` では `snapshot` を `st->cachedParsedJobs` / `st->cachedJobUsage` / `st->cachedTasks` / `st->cachedDirections` に取り込んだ **あとで** `if (st->listDisplayMode == ListDisplayMode::ProcessOnly) return;` を判定する。
2. `IDC_BTN_VIEW_TASKS` で `ProcessOnly` から抜けるときは、`RefreshTaskQueueData(st, /*force=*/true, /*useCachedList=*/true)` を即時呼び出してから `RefreshDashboardData(st)` を呼ぶ。

---

### R4 [High]: 行 `kind`（色キー）マッピングの不整合と欠落

#### 原因
1. **`Job` 行（`src/gui_dashboard.cpp:11183-11195`）**:
   - `state == "waiting"` が `if/else` 連鎖から抜け落ちており、`kind = "other"` → `JobKindBaseColor("other")` → `g_theme.panel`（無色）になる。`"planned"` と `"pending"` は `"planned"` 色になるのに `"waiting"` だけ無色になる。
2. **`DirectionHeading` 行（`src/gui_dashboard.cpp:11033-11040`）**:
   - 状態列のラベルは `pc::DirectionDisplayState(drow)` を使っているのに、行の `kind` は生の `drow.directionState` を直接見ており、さらに `succeeded` / `cancelled` / `closed` / `blocked` / `takenOver` / `waitingForPermit` をすべて `"taskHeading"` に潰している。
   - 特に `directionState == "closed"` かつ `directionResult == "failed"` の場合、状態列には「失敗」と表示されるのに赤（`"failed"`）ではなく中立の `"taskHeading"` 色になる。
   - `waitingFor` を持つ `planned` カード（`DirectionDisplayState == "waiting"`）や `supersededBy` を持つ継続済みディレクション（`DirectionDisplayState == "continued"`）も一貫していない（失敗してやり直された継続済みディレクションが薄い赤のまま残る）。
3. **`TaskHeading` 行（`src/gui_dashboard.cpp:10965-10971`）**:
   - `succeeded` / `cancelled` / `closed` / `blocked` / `takenOver` / `waitingForPermit` がすべて `"taskHeading"` に潰されている。
   - 設定ダイアログ「色詳細」の見本説明（`L19563`）は「実際の画面では、タスク見出し・指示見出し・ジョブ行に同じ仕組みで適用されます」と明記しており、ユーザーはタスク見出しにも `succeeded` / `cancelled` / `closed` 等の状態色（×タスク彩度）が反映されることを期待している。

#### 修正方針
- `src/task_lineage_view.h` に純粋関数 `TaskListRowKindFor(const TaskDisplayRow& drow)` を抽出し、3 種別（`TaskHeading` / `DirectionHeading` / `Job`）の状態→色キー変換を一元化＆単体テスト化する：
  - `Job`: `paused` / `waitingForLlm` / `running` / `planned|pending|waiting` → `"planned"` / `failed`（タイムアウト系 reason なら `"timeout"`、それ以外は `"failed"`） / `takenOver|succeeded|blocked|cancelled|closed|waitingForPermit|waitingForUser` → 同名キー。
  - `DirectionHeading`: `pc::DirectionDisplayState(drow)` を使い、`continued` → `"taskHeading"`（`faded=true`）、`standby` → `"standby"`、`planned|waiting` → `"planned"`、`running|paused|waitingForLlm|waitingForUser|waitingForPermit|failed|blocked|succeeded|cancelled|closed|takenOver` → 対応キー。
  - `TaskHeading`: `open` → `"taskOpen"`、`running|paused|waitingForLlm|waitingForUser|waitingForPermit|failed|blocked|succeeded|cancelled|closed|takenOver` → 対応キー、それ以外は `"taskHeading"`。

---

### R5 [High]: `LVS_OWNERDATA` / `NM_CUSTOMDRAW` 側のキャッシュ不整合と再描画不足

#### 原因
1. **`RebuildTaskRowColors(st)`（`src/gui_dashboard.cpp:10525-10548`）が `st->customDrawTaskRowIdx = -1` をリセットしていない**:
   - `NM_CUSTOMDRAW` の `CDDS_ITEMPREPAINT | CDDS_SUBITEM`（`L29140`）は `idx == st->customDrawTaskRowIdx` なら直前の `customDrawTaskBg/Text` を無条件に再利用する。色再構築と部分再描画が交錯したとき古い色がセルに漏れるリスクがある。
2. **早期 return ガードが色設定変更と配列長不整合を検知しない（`L11598`, `L11626-11632`）**:
   - `newRowPaintKeys` は `r.kind | faded | satKind` しか含まず、テーマ変更・カスタム色変更・彩度変更のリビジョンを含まない。また `st->taskRowColors.size() != newJobIds.size()` もチェックしていない。
3. **`sameCount` 時の再描画が `InvalidateRect(..., FALSE)` のみ（`L11658-11685`）**:
   - `RefreshProcessListUi`（`L12066`）は `sameOrder` 時に変更行ごとに `ListView_RedrawItems` を呼んで確実に再描画しているのに対し、`RefreshTaskQueueData` は毎回 `WM_SETREDRAW FALSE/TRUE` + `InvalidateRect(..., FALSE)` のみ。
   - 行数が減少したときや色のみ変化したときに `bErase=FALSE` だと、ダブルバッファ ListView で下余白や既存セル背景が正しく塗り直されないことがある。
4. **`NM_CUSTOMDRAW` の `SUBITEM` フォールバックと選択行処理（`L29110-29158`）**:
   - `SUBITEM` のキャッシュミス時フォールバック（`L29149`）に `taskEndBlinkUntil` の点滅ブレンドが欠落している。
   - 選択行の文字色が `ListRowTextFor(g_theme.rowSelected)` ではなく `g_theme.listText` 固定。
   - `LVS_OWNERDATA` 環境では `uItemState & CDIS_SELECTED` だけでなく `ListView_GetItemState(nmhdr->hwndFrom, idx, LVIS_SELECTED)` を併用するほうが選択状態ズレを防げる。

#### 修正方針
- `g_listColorRevision` 単調カウンタを導入し、テーマ・行色・彩度・リセット時にインクリメント。
- `RebuildTaskRowColors` で `st->customDrawTaskRowIdx = -1` と `st->taskRowColorRev = g_listColorRevision` を必ず更新。
- `RefreshTaskQueueData` で `sameCount && sameOrder` かつ色リビジョン一致時は変更行（テキストまたは `taskRowColors` / `taskRowPaintKeys` が変化した行）のみ `ListView_RedrawItems(st->hwndTaskList, row, row)` を呼び、構造変更または色リビジョン変更時は `RedrawWindow(..., RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN)` で確実に全面再描画する。
- `NM_CUSTOMDRAW` の色解決を共通ヘルパー `ResolveTaskRowDrawColor(st, idx, selected, bg, fg)` に統一する。

---

### R6 [Medium]: `ApplyListTheme` / `RecolorDashboardLists` が `procRowColors` を再構築しない

#### 原因
- `perf-4b` で `IDC_LIST_PROCS` も `LVS_OWNERDATA` + `st->procRowColors` キャッシュ化されたが、`ApplyListTheme`（`src/gui_dashboard.cpp:17663`）と `RecolorDashboardLists`（`L11690`）は `RebuildTaskRowColors(st)` しか呼んでおらず、`st->procRowColors` を再構築していない。
- 設定画面でテーマやプロセス行色を変更・リセットしても、次のプロセス更新が届くまでプロセスリストの行色が古いまま残る。

#### 修正方針
- `RebuildProcRowColors(DashboardState* st)`（`st->cachedSnapshots` と `st->procDisplayIds` から `st->procRowColors` / `st->procRowHasCustom` を再計算し、`st->customDrawProcRowIdx = -1` をリセット）を追加し、`ApplyListTheme` と `RecolorDashboardLists` から呼ぶ。

---

### R7 [Medium]: 終了点滅（EndBlink）の対象漏れと再描画方式

#### 原因
- `nowRunning`（`src/gui_dashboard.cpp:11197, 11611`）は `Job` 行の `state == "running"` しか収集していないため、タスクやディレクションが折りたたまれている状態で完了しても見出し行が点滅しない。
- `TickEndBlink`（`L5888-5911`）は点滅中に毎回 `InvalidateRect(..., FALSE)` でリスト全体を再描画しており、点滅終了の最終フレームでも `customDrawTaskRowIdx` をリセットしていない。

#### 修正方針
- `TaskHeading`（`taskState == "running"`）と `DirectionHeading`（`directionState == "running"`）も `nowRunning` に `row.id`（`"task:..."` / `"direction:..."`）で記録し、折りたたみ時にも終了点滅が働くようにする。
- `TickEndBlink` では `customDrawTaskRowIdx = -1` をリセットした上で、点滅中および今フレームで期限切れになった行に `ListView_RedrawItems` を呼ぶ。

---

### R8 [Low]: `TaskRowPaintFor` デッドコードの残存

#### 原因
- `src/gui_dashboard.cpp:10483-10516` の `TaskRowPaintFor` は `perf-4b` の `RebuildTaskRowColors` 導入後に呼び出し元がなくなっているが、色・彩度・フェード計算が二重化のまま残っている。

#### 修正方針
- `TaskRowPaintFor` を削除し、`RebuildTaskRowColors` に一本化する。

---

## 検証計画

1. **Core 増分バージョン回帰テスト（`tests/taskqueue_smoke.cpp`）**:
   - ジョブ状態が `pending → running → succeeded/failed` へ遷移した直後、以前の `version` を `sinceVersion` に渡した `TaskList` / `DirectionList` が `unchanged: false` と新しい `state`・増加した `version` を返すこと。
   - `btStateRev` が増加しただけで `TaskList` / `DirectionList` が `unchanged: false` を返すこと。
   - 何も変化がない連続呼び出しでは `unchanged: true` を維持すること。
2. **行色キー計算の単体テスト（`tests/taskqueue_smoke.cpp`）**:
   - `TaskListRowKindFor` に対し、`Job(waiting)`, `DirectionHeading(closed+failed)`, `DirectionHeading(closed+succeeded)`, `DirectionHeading(superseded)`, `DirectionHeading(bt standby)`, `DirectionHeading(planned+waitingFor)`, `TaskHeading(succeeded/failed/cancelled/closed/open/running/paused)` の期待色キーを全網羅で検証する。
3. **Release ビルド＆全スモークテスト**:
   - `cmake --build build-verify --config Release --parallel --target Hancho HanchoCore hancho-cli taskqueue_smoke bt_ipc_smoke gui_platform_smoke`
   - `taskqueue_smoke.exe`, `bt_ipc_smoke.exe`, `gui_platform_smoke.exe` 全件 PASS。
