# Hancho 性能総合レビュー＆詳細タスクカード（ファイル I/O・重複スキャン・不要なシステム負荷）

- **作成日**: 2026-12-23
- **対象**: `main`（`5401209` + 現行ワーキングツリー一式）
- **レビュー観点**:
  1. **ファイルの繰り返し読み込み・書き込み**（キャッシュ不在の JSON 再読込、1行/1チャンク毎の open/write/close、全ファイル二重 fsync、全文ログ先頭読込、自己書込によるディレクトリ再走査）
  2. **同じデータの繰り返しスキャン・再シリアライズ**（$O(N^2)$〜$O(C^3)$ ループ、転置インデックス破綻、2MB/32MB `memmove`、JSON 往復変換・値コピー、DOM 3重全置換）
  3. **不要なシステム負荷**（アイドル時の常時タイマー／ポーリング、ビジーウェイト、`mutex_` 内スリープ／ディスク I/O、スレッドハンドルリーク、Named Pipe/TCP 毎秒開閉）
- **ゴール**: アイドル時のディスク I/O・スレッド起床・CPU 消費を限りなくゼロに近づけ、かつ大量のジョブ／タスク／指示／BT／ログ／メモリ蓄積下でも線形〜定数時間でスケールする状態にする。

---

## 1. エグゼクティブサマリー

### 1.1 既存レビュー（`doc/20261223-performance.md`）の対応状況（現行ツリー実測）

先に実施された GUI フリーズ対策（`doc/20261223-performance.md`）の多くは現行ツリーに反映済みですが、**一部に未解消・アイドル時破綻・新規リグレッション**が確認されました。本レビューでは既に解決済みの項目を除外し、**現行ツリーに残存する本質的な I/O・スキャン・負荷問題**を全サブシステム横断で洗い出しています。

| 既存項目 | 現行ツリー状況 | 実測詳細 |
|---|---|---|
| C-1 (`ListViewSubclassProc` + `DrawListRowSeparator`) | **修正済** | `ListScrollSubState`・対象メッセージ限定・ブラシ/ペンキャッシュ導入済 (`src/gui_dashboard.cpp:446-575`) |
| C-2 (`DirectionStore`/`TaskStore` 監視・`StateEvalIndex`) | **部分修正** | `FindFirstChangeNotificationW` + `FindFirstFileExW` は導入済。ただし**自前書込で自己通知発火**、かつ多数の呼び出し元が未インデックス関数を継続使用 |
| C-3 (`WM_ENTERSIZEMOVE`, `WM_PAINT` IPC 除去) | **部分修正** | メイン画面は改善。ただし**Monitor ペイン (`LlmStreamWndProc`) と `BtDebugWndProc` に UI スレッド同期 IPC＋ディスク読込が残存** |
| H-1 (`RefreshTaskQueueData` 4重 JSON 往復) | **修正済＋新規P0リグレッション** | JSON 往復は解消されたが、**`LiveEffectiveUiTerms()` が 1行あたり 3〜6回 `config.json` を UI スレッドで同期読込**（500行で最大 2,500回/更新） |
| H-2 (`TaskOwnerUsageForJob` UI スレッド I/O) | **修正済** | ワーカー移管＋`ProcLogIndex` 済（アイドル時の空ループのみ残存） |
| H-3 (`TIMER_KPI_ANIM_ID` 60ms) | **修正済** | `activeRunningCount > 0` 限定 100ms オンデマンド化済 |
| H-4 (`LVS_OWNERDATA`・`NM_CUSTOMDRAW`) | **部分修正** | メインのプロセス/タスクリストは仮想化済。**Monitor ペインの ListView (`L16420`) は未仮想化** |
| M-1 (`BuildVirtualRowsJson` キャッシュ) | **アイドル時バグ** | `VirtualRowTracker::rev == 0` 判定 (`src/ipc_server.cpp:466`) のため、**BT が 0 件のとき fast-path が永遠に発動しない** |
| M-3 (`IpcServer` スレッドプール / Pipe 再利用) | **部分修正＋新規リーク** | 8スレッド固定プール追加済だが、**動的ワーカーの `std::thread` が `workerThreads_` に永久リーク**。Pipe 毎リクエスト開閉と `task_list`/`direction_list` 重複取得も残存 |
| M-5 (`FlushLastRevLocked` 1秒バッチ) | **迂回バグ** | `SaveQueue` (`src/taskqueue.cpp:3839`) が `FlushLastRevLocked(true)` を無条件呼出しており、1秒スロットルが無効化 |
| M-6 (Web UI `renderTaskQueueTable`) | **未修正** | `document.hidden` 未停止・3重 `innerHTML` 全置換・完了件数上限なしが残存 |

---

### 1.2 「完全にアイドル状態」でも発生し続けている無駄な負荷の全体像

```
[Core プロセス（ジョブ 0 件・完全アイドル時）]
  ├─ TaskQueueManager::SchedulerLoop (300ms毎)
  │    └─ engine-health.json×2 + permits.json×1 (毎300ms) + config.json×1 (毎1s) = 10+回/秒のディスク読込+JSONパース
  ├─ BtManager::TimerLoop (500ms毎、履歴BTが1件でもあれば永久稼働)
  │    └─ config.json + engine-health.json を毎秒2回ディスク読込+JSONパース
  ├─ TriageManager::Loop (5s毎) / RefreshIfStale (UI表示中 1s毎)
  │    └─ リビジョン早期終了なし → 過去失敗ログ全文読込(上限なし) + 全履歴BTの2重シリアライズ/パース
  │       + 動的 elapsedSec により cards.json を毎1〜5sで全書換+二重fsync
  ├─ TranslationStore::WorkerLoop (1s毎、translate_mode="off"でも永久稼働)
  │    └─ config.json を毎秒1回ディスク読込+JSONパース
  ├─ ProcessManager::MonitorThreadFunc (200ms毎) → mutex_ 取得＋全履歴プロセス配列コピー×5回/秒
  ├─ IpmsgNode::UdpLoop (300ms毎) / IpmsgHandler::ThreadLoop (400ms毎、無効でも起動)
  └─ IpcServer: IsHighFreqPollingAction 漏れにより get_usage_*/config_get/logs 等で毎回監査ログをディスク追記

[GUI / WebUI / 端末クライアント（表示中・アイドル時）]
  ├─ Dashboard: 1s毎に 6〜9 本の Named Pipe 開閉＋VirtualRow fast-path不発＋10s毎に memory/ 全走査＆無条件UI起床
  ├─ Dashboard RefreshTaskQueueData: LiveEffectiveUiTerms() が UI スレッドで config.json を 1,500〜2,500 回同期読込
  ├─ UsagePanel: 1s毎の無条件全面再描画 / 実行中 2s毎に全月 usage/daily/*.jsonl を全読込
  ├─ WebUI: タブ非表示(document.hidden)でも 3s毎に全件取得＋3重 innerHTML 全置換＋config_get/get_usage_daily
  ├─ hancho-term (term_client): 2s毎に新規 TCP+WCSP 接続で UI スレッド最大3sブロック＋3s毎 config.json 読込
  ├─ gui_ipmsg: 設定適用/トグル後 TIMER_POLL が 300ms に永久劣化（毎秒3.3回 UI同期IPC）
  └─ hancho-cli top: 25ms _kbhit ループ(40回/s)＋毎フレーム config.json 読込＋毎秒 6〜8 IPC（リモート含む）
```

---

### 1.3 全指摘事項マスター一覧（優先度順）

| ID | 重要度 | 観点 | 領域 | 要約 | 主な該当箇所 | 対応カード |
|---|---|---|---|---|---|---|
| **IO-01** | **P0** | 繰返読込 | GUI | `LiveEffectiveUiTerms()` が行ループ内で `config.json` を **1,500〜2,500回/更新** 同期読込（UIスレッド） | `src/gui_dashboard.cpp:9207-9246, 10957-11487` | PF-10 |
| **IO-02** | **P0** | 繰返読込 / 負荷 | Core / TQ | 300msアイドル `SchedulerLoop` ＋ `ProcessSchedulerTick` で `engine-health.json`（$2+2P$〜$4P$回）・`permits.json`・`llms.json`・`config.json` を `mutex_` 内で無キャッシュ読込 | `src/taskqueue.cpp:9186-9359, 9662-9672`, `src/engine_health.cpp:46-133` | PF-02, PF-03 |
| **IO-03** | **P0** | 繰返読込 | Core / TQ | `JobToJson` が全ジョブ（完了済含む）で `JobHoldReasonLocked`（`engine-health.json` 読込）を実行＆キャッシュ破壊 | `src/taskqueue.cpp:3945-3949, 4058-4073, 4668-4678` | PF-03 |
| **IO-04** | **P0** | 繰返書込 | Core / Common | `WriteFileAtomicWide` の二重 fsync ＋ `SaveAllLocked()` の全キュー書換 ＋ `SaveQueue` の `FlushLastRevLocked(true)` ＋ 一括操作の $K$ 回連続保存 | `src/common.cpp:1059-1097`, `src/taskqueue.cpp:3821-3840, 8009-8014` | PF-01, PF-03 |
| **IO-05** | **P0** | 繰返書込 | Process / LLM / BT | `AppendToLogFileWide`（open/write/close）を 4KBチャンク毎・LLM JSONL 1行毎・正規化イベント毎（`mutex_`保持中）・BTイベント毎に実行 | `src/common.cpp:1043-1057`, `src/process_manager.cpp:733`, `src/llm_stream.cpp:1007, 1077, 2369, 2503`, `src/bt_manager.cpp:622` | PF-01, PF-05, PF-08 |
| **IO-06** | **P0** | 繰返読込 / 負荷 | Triage | `TriageManager::Refresh()` に早期終了がなく 1〜5s毎に無制限 `ReadLines` で失敗ログ全文を最大4回/ジョブ読込 | `src/triage_manager.cpp:365-678`, `src/triage.cpp:93-131, 277-289, 860, 1525` | PF-06 |
| **IO-07** | **P0** | 繰返書込 | Triage | 動的 `elapsedSec` / `runningSec` の永続化により毎 1〜5s `store_ != before` → `cards.json` 全書換＋二重 fsync＋キャッシュ無効化 | `src/triage.cpp:391-402, 1069-1079, 1656-1662`, `src/triage_manager.cpp:379-383, 614, 657` | PF-06 |
| **IO-08** | **P0** | 繰返読込 / 書込 | Memory | `LoadOrBuildIndex` にインメモリキャッシュ皆無（毎回 `index.json` 全読込＆1件書込で全コーパス再構築＋fsync）＋`RecordIdExists` がジョブ完了毎に全月 JSONL 全走査 | `src/memory_search.cpp:821-1152`, `src/memory_record.cpp:369-389` | PF-07 |
| **IO-09** | **P0** | 繰返読込 | Usage | `ReadDailyUsageSummary` / `QueryUsageStats` が全月 `usage/daily/*.jsonl` を月フィルタ・キャッシュなしで先頭全読込（`g_usageFileMutex` 保持）＋`ReadUsageHistoryFile` 全行再パース | `src/llm_stream.cpp:413-590, 1127-1153` | PF-08 |
| **SC-01** | **P0** | 重複スキャン | Memory | `ScoreQuery` が各ヒット文書毎に全ポスティングリストを線形走査する **$O(T \cdot D^2)$ BM25**（転置インデックス破綻） | `src/memory_search.cpp:1247-1268, 2178-2192` | PF-07 |
| **SC-02** | **P0** | 重複スキャン | Triage | `TriageManager::Refresh()` が全履歴BTへ `btm_->Get()`（2重シリアライズ＋2重パース）＆ `BuildTriageCandidates`/`UpdateOutcomesLocked`/`TriageBranch` に $O(F\cdot N\cdot A)$〜$O(C^3)$ ループ | `src/triage_manager.cpp:538-558, 1548-1695`, `src/triage.cpp:137-155, 349-554, 1027-1231, 1584-2090` | PF-06 |
| **SC-03** | **P0** | メモリシフト | WCSP / Process | `PtySessionManager::rawOutput` が 32 MiB 超過後にチャンク毎 `erase(0, drop)`（~80GB/s `memmove`）、`ProcessManager::ReaderThreadFunc` も 2 MiB 超過後に 4KB毎 `erase(0, excess)` | `src/win_console_server/pty_session_manager.cpp:314-323`, `src/process_manager.cpp:712-731` | PF-08 |
| **LD-01** | **P0** | 不要負荷 / 読込 | BT | `BtManager::TimerLoop()` が履歴BT存在だけで 500ms 毎永久起床し `config.json` + `engine-health.json` を毎秒2回読込。`HoldForEngine` は 1回で 6回読込 | `src/bt_manager.cpp:919-983`, `src/behavior_tree_exec.cpp:581-622` | PF-02, PF-05 |
| **LD-02** | **P0** | 不要負荷 / 書込 | IPC | `TryFastUnchangedVirtual` が `rev == 0` でアイドル時常時不発＋`IsHighFreqPollingAction` 漏れで毎ポーリング監査ログ書込＋動的 `workerThreads_` ハンドルリーク＋`list` 毎ポーリング3重JSON生成 | `src/ipc_server.cpp:198-246, 379, 462-479, 700-733, 2056-2070, 2633-2687` | PF-09 |
| **IO-10** | **P1** | 繰返読込 | LLM Stream | `ReadOpenCodeModelFromLog` が `LlmStreamTracker::mutex_` 保持下で 4MB `opencode.log` を 1s毎＆usageイベント毎に読込＋行コピー | `src/llm_stream.cpp:1155-1258, 2640-2675` | PF-08 |
| **IO-11** | **P1** | 繰返読込 / 走査 | Core Store | `DirectionStore`/`TaskStore` の自前書込が `changeHandle_` を自己発火→次操作で即ディレクトリ全走査、`AppendLog` 毎全走査、`All()` 二重ディープコピー、`ReadLog` 先頭全パース | `src/direction_store.cpp:190-270, 490-595`, `src/task_store.cpp:190-272, 486-615`, `src/taskqueue.cpp:6168, 11524, 13136` | PF-04 |
| **IO-12** | **P1** | 繰返読込 / 負荷 | Core / Misc | `TranslationStore::WorkerLoop` の 1s 毎アイドル `config.json` 読込、`RoutineManager::List` の全入力ファイル SHA-256 毎回再計算、`Active*IdPrefix`/`failure-rules.json`/`hosts.json`/`GetDashboardPalette` 無キャッシュ読込 | `src/translation_store.cpp:409-413, 714-729`, `src/routine.cpp:76-141, 492-548`, `src/gui_theme.cpp:303-328` | PF-01, PF-02, PF-04 |
| **SC-04** | **P1** | 重複スキャン | Core / TQ | `StatusDigest`/`CardList`/`TaskShow`/`TaskOpenWhyLocked`/`TaskQueueList`/`TaskQueueChanges` の未インデックス評価 ($O(T\cdot D\cdot N)$)、`TaskQueueGraph`/`ResourceWaitLocked` ($O(P^2)$ ディスク読込込み)、`ReevaluateDependents`、`GetJobCounts` 指数再帰 | `src/taskqueue.cpp:3201, 4267, 4791-4834, 5986-6155, 7530, 8054, 8115-8205, 10812-10960, 12782-13840` | PF-04 |
| **SC-05** | **P1** | 重複スキャン | Process / BT | `WaitForOutput` の 25ms ポーリング＋2MB コピー＋$O(N\cdot C)$ 正規表現再走査；`BtManager::StartLocked` の 5重 JSON パース＆`BuildTreeResponseJson` の `ToStateJson()`→`parse()` 往復；`toolInput` 5重パース | `src/process_manager.cpp:1966-2135`, `src/bt_manager_api.cpp:256-392, 746`, `src/event_schema.cpp:95-270` | PF-05, PF-08 |
| **LD-03** | **P1** | 不要負荷 / 読込 | GUI | Monitor ペイン (`LlmStreamWndProc`) の UI スレッド同期 IPC＋`.events.jsonl` 毎tick読込＋非仮想 ListView、`DashboardDataFetchThread` の 6–9 Pipe/秒・10s 無条件起床・値コピー、`SaveShellConfig` 二重書込、`UsagePanel` 1s 無条件再描画、15s watchdog スレッド | `src/gui_dashboard.cpp:1952-2015, 2834-3445, 10763, 15870-16556, 17496-17665, 24829` | PF-10 |
| **LD-04** | **P1** | 不要負荷 / DOM | Web UI | `document.hidden` 未停止、全件非差分ポーリング（`config_get`/`get_usage_daily` を 3s毎）、3重 `renderTaskQueueTable()` による `innerHTML` 全置換、完了件数上限なし | `src/webui/app.js:295-470, 538-571, 705-717, 915-922, 1190-1460` | PF-11 |
| **LD-05** | **P1** | 不要負荷 / 待機 | Clients / Bg | `term_client` 2s毎新規 TCP+WCSP（UI最大3sブロック）、`gui_ipmsg` `TIMER_POLL` 300ms永久劣化、`cli_top` 25ms `_kbhit`＆毎フレーム `config.json`、`ProcessManager::MonitorThreadFunc` 200ms、`Ipmsg`/`IpmsgHandler` 300–400ms、`term_server`/`wcs_server` 200ms、`BtManager::Wait/WaitMany` 100ms、`CaptureStartFiletimeWithGuard` `mutex_` 内 `SleepMs(4)` | `src/term_client.cpp:1652`, `src/gui_ipmsg.cpp:2185, 2859`, `src/cli_top.h:434, 863`, `src/process_manager.cpp:1281, 1953`, `src/ipmsg.cpp:1035`, `src/ipmsg_handler.cpp:668`, `src/behavior_tree_exec.cpp:113` | PF-05, PF-08, PF-12 |
| **LD-06** | **P2** | 不要負荷 / 読込 | Misc | `mcp_server` 2s スライス Pipe チャーン、`TaskStore::ReadLog`/`GetOutput`/`GetAgentStream`/`ReadHanchoEventsFile`/`NavigateLastJsonlValue` の先頭全読込、`card_markdown` N+1 IPC、`permit::IsApproved` ループ内環境変数展開 | `src/mcp_server.cpp:331, 426`, `src/event_schema.cpp:128`, `src/behavior_tree_cond.cpp:74`, `src/card_markdown.cpp:672`, `src/permit_config.cpp:319` | PF-02, PF-04, PF-05, PF-08, PF-09 |

---

## 2. 観点別詳細分析

### 2.1 観点 1: ファイルの繰り返し読み込み・書き込み

1. **設定・状態 JSON のキャッシュ不在（全レイヤ横断）**
   - `config.json`, `engine-health.json`, `permits.json`, `llms.json`, `engines.json`, `failure-rules.json`, `hosts.json` の読み込み関数に `(mtime, size)` キャッシュが存在せず、呼び出しごとに `CreateFileW` → `ReadFile` → `CloseHandle` → `nlohmann::json::parse` を実行しています。
   - 最も深刻なのは **`src/gui_dashboard.cpp:9207-9246` の `LiveEffectiveUiTerms()`** で、`RefreshTaskQueueData` の行生成ループ内で 1 行あたり 3〜6 回呼ばれるため、500 行表示時に **UI スレッド上で 1,500〜2,500 回の `config.json` 同期読込＋JSON パース**が発生します。
   - コア側でも **`ProcessSchedulerTick` (`src/taskqueue.cpp:9186-9359`)** が 300ms 毎に `engine-health.json`（$2 + 2P$〜$4P$ 回）・`permits.json`（毎回）・`llms.json`・`config.json` を `TaskQueueManager::mutex_` 保持下で読み込み、**`JobToJson` (`src/taskqueue.cpp:4058`)** も完了済みを含む全ジョブで `JobHoldReasonLocked` 経由のディスク読込を行い、しかもエンジン障害中は `if (hold.empty())` が偽となって自身の JSON キャッシュを永遠に無効化します。
   - `DirectionStore` / `TaskStore` の `ActiveDirectionIdPrefix` / `ActiveTaskIdPrefix` も ID 検証・保存・リロード毎に `config.json` を読み込み、`GetDashboardPalette()` (`src/gui_theme.cpp:303`) も `term_client`（3s毎）と `gui_ipmsg`（5s毎）から無キャッシュで呼び出されています。

2. **1行・1チャンク・1イベント毎の `AppendToLogFileWide`（open/write/close）＋ `mutex_` 内ディスク I/O**
   - `AppendToLogFileWide` (`src/common.cpp:1124-1138`) は毎回 `CreateFileW` + `WriteFile` + `CloseHandle` を発行します。Windows ではファイルオープン／クローズのたびに NTFS メタデータ更新と Windows Defender リアルタイムスキャンフックが走るため、連続出力時のシステム負荷が極端に高くなります。
   - 呼び出し箇所：`ProcessManager::ReaderThreadFunc`（4KB 毎）、`LlmStreamTracker::ProcessLine` / `AppendNormalizedEvent` / `AppendAdapterEvent`（JSONL 1行毎＋正規化イベント毎＋usage合成で2回目、しかも **`LlmStreamTracker::mutex_` 保持下**）、`RecordLlmUsagePoint`（usage 1点につき2ファイル）、`BtManager::PersistEntryLocked`（イベントループ内で 8〜15回/ステップ、**`BtManager::mutex_` 保持下**）、`WriteAuditLog`（高頻度ポーリング漏れ含む）、`TaskStore::AppendLog`。

3. **`WriteFileAtomicWide` の二重 fsync と過剰な全体書き換え**
   - `WriteFileAtomicWide` (`src/common.cpp:1141-1166`) は一時ファイルに対して **`FlushFileBuffers(hFile)`** を実行し、直後の `MoveFileExW` にも **`MOVEFILE_WRITE_THROUGH`** を付けており、1 回の保存で 2 回の同期ディスクフラッシュを強制します。
   - **`SaveAllLocked()` (`src/taskqueue.cpp:8009`)** は 1 ジョブの遷移（開始・終了・permit承認など）のたびに**変更のない全キューを含む `queues_` 全体**を `SaveQueue` し、さらに `SaveQueue` 末尾で `FlushLastRevLocked(true)` を呼んで `taskqueue_rev.json` も毎回二重 fsync します（`Q` キュー存在時に $2(Q+1)$ 回のディスクバリアが `TaskQueueManager::mutex_` 内で発生）。
   - **`TriageManager` (`src/triage.cpp:391-402, 1069-1079`)** は `holderRunningSec` / `waitingSince.elapsedSec` のような毎秒変化する秒数をカード JSON に直接埋め込むため、`MergeTriageCards` の比較が毎回不一致になり、**1〜5 秒毎に `cards.json` 全体を二重 fsync** しつつ `storeRev_` を進めてキャッシュを全破壊します。
   - **`SaveShellConfig` (`src/gui_dashboard.cpp:17496-17665`)** は GUI 側で `config.json` を読んで書き換えた直後に `config_set` IPC を送り、コア側でもう一度 `config.json` を読んで二重 fsync する二重書き込みを行っています。

4. **全文ログ・JSONL・インデックスの先頭からの繰り返し読込**
   - **Triage**: `ReadLines()` (`src/triage.cpp:93`) にサイズ上限がなく、`TailOutput()` も小さな `last_lines_file` ではなく巨大な `log_file` を先に全文読込するため、1〜5s 毎に過去の失敗ジョブ・失敗プロセス・失敗指示のログ全文を繰り返し読み込みます（最大 4 回/ジョブ）。
   - **Memory**: `LoadOrBuildIndex()` (`src/memory_search.cpp:1142`) にインメモリキャッシュが一切なく、検索・統計・ブリーフのたびに `memory/index/index.json` 全文を読み直して破棄します。また 1 件のジョブ完了ごとに `RecordIdExists` (`src/memory_record.cpp:369`) が全月の `memory/records/*.jsonl` を全行パースし、さらに `SameSignature` 不一致で次の検索時に全コーパスを再構築・fsync します。
   - **Usage**: `ReadDailyUsageSummary` / `QueryUsageStats` (`src/llm_stream.cpp:413-590`) は期間外の月ファイルも含め `logs/usage/daily/*.jsonl` 全ファイルをキャッシュなしで全行パースします（WebUI からは 3s 毎、GUI 実行中は 2s 毎、`g_usageFileMutex` 保持）。
   - **OpenCode / Agy モデル探索**: `ReadOpenCodeModelFromLog` (`src/llm_stream.cpp:1205-1258`) が `LlmStreamTracker::mutex_` 保持下で最大 4MB の `opencode.log` を 1s 毎＆usage イベント毎に読み込みます。
   - **Routine**: `RoutineManager::List()` (`src/routine.cpp:492`) が全ルーチンの全入力ファイルを毎回 4MB まで読んで SHA-256 を再計算します。
   - **自己書込トリガー**: `DirectionStore` / `TaskStore` の自前 `WriteRecordLocked` / `WriteSeqFile` / `AppendLog` が `FindFirstChangeNotificationW` を自己発火させ、直後の操作で毎回ディレクトリ全走査を引き起こします。

---

### 2.2 観点 2: 同じデータの繰り返しスキャン・再シリアライズ

1. **Memory BM25 の $O(T \cdot D^2)$ 走査 (`src/memory_search.cpp:1247-1268`)**
   - `ScoreQuery` がヒット文書 `docIndex` ごとに各トークンの全ポスティングリストを線形走査 (`for (const auto& p : it->second) if (p.first != docIndex) continue;`) しており、転置インデックスの効果が完全に失われています。term-at-a-time の加算方式に変えるだけで $O(T \cdot \text{avg\_df})$（数十〜数百倍高速）になります。
2. **Triage の全 BT 2 重シリアライズ＋ $O(N^2)$〜$O(C^3)$ ループ (`src/triage_manager.cpp`, `src/triage.cpp`)**
   - `TriageManager::Refresh()` は 1〜5s 毎に全履歴 BT（完了済含む）へ `btm_->Get(btId, false)` を呼び出し、`ToStateJson()` → `parse()` → `dump()` → `parse()` という 2 重往復を行っています。
   - `BuildJobFailureCard` / `ConcurrencyAtFailure` / `BuildTriageCandidates` / `MergeTriageCards` / `TriageBranch` / `UpdateOutcomesLocked` では、ジョブ配列・カード配列に対する多重線形探索が連鎖し、特に `UpdateOutcomesLocked` の不動点ループは最悪 $O(C^3)$（`cards.size()` 最大 200 で最大数百万回の JSON 参照）に達します。
3. **32 MiB / 2 MiB バッファのチャンク毎 `erase(0, drop)` メモリシフト**
   - `PtySessionManager` (`src/win_console_server/pty_session_manager.cpp:314-323`) は 32 MiB 上限到達後、毎出力チャンクで 32 MiB 全体を `memmove` します（10 MB/s 出力で ~80 GB/s のメモリコピー）。`ProcessManager::ReaderThreadFunc` (`src/process_manager.cpp:712-731`) も 2 MiB 上限到達後に 4 KB ごとに `rawOutput`/`cleanOutput` 合計 4 MiB を `memmove` します。
4. **`ProcessManager::WaitForOutput` の $O(N \cdot C)$ 正規表現再走査 (`src/process_manager.cpp:1966-2135`)**
   - 25ms ポーリングで変化のたびに 2 MiB の `cleanOutput` を丸ごとコピーし、ベースライン以降の全行に対して毎回 `std::regex_search` を先頭からやり直します。
5. **TaskQueue 未インデックス評価とグラフ／リソース競合の $O(N^2)$**
   - `StatusDigest`, `CardList`, `TaskShow`, `TaskOpenWhyLocked`, `DirectionCloseMany`, `GetAutoRunReadyCards`, および `TaskQueueList`/`TaskQueueChanges` の `TaskSummaryJson` が未インデックスの `TaskStateLocked`/`DirectionStateLocked` をループ呼び出ししています。
   - `TaskQueueGraph` は各ジョブ毎に全キュー走査で `dependents` を構築（$O(N^2)$）、`ResourceWaitLocked` は保留ジョブ同士で `IsReadyLocked` → `engine_health::Load` を呼び $O(P^2)$ の比較＋ディスク読込を発生させます。`ReevaluateDependents` は毎回 `ReevaluateAll`（最大 64 パス）を走らせます。
6. **BT・IPC・GUI・WebUI の冗長な JSON シリアライズ／コピー／DOM 再構築**
   - `BtManager::StartLocked` は 1 回の開始で定義 JSON を 5 回パース・AST を 3 回構築します。`BuildTreeResponseJson` は `Summary` ビューでも `ToStateJson()` を全ダンプ→再パースして破棄します。
   - `IpcServer` の `action == "list"` は `since_revision == 0` でも毎回全プロセスに対して 3 つの `nlohmann::json` マップを生成・比較します。
   - `DashboardDataFetchThread` は未変更でも `tasks`/`directions` ベクタを値コピーし、`RefreshTaskQueueData` でも `*preConsumed` を値コピーします。
   - `src/webui/app.js` は 3s 毎に `taskqueue_list` / `task_list` / `direction_list` の応答ごとに計 3 回 `renderTaskQueueTable()` で `innerHTML` を全置換します。

---

### 2.3 観点 3: 不要なシステム負荷（タイマー・ポーリング・待機・リーク）

1. **イベント駆動化できる常時バックグラウンドポーリング群**
   - `TaskQueueManager::SchedulerLoop` (300ms)、`BtManager::TimerLoop` (500ms)、`TriageManager::Loop` (5s)、`TranslationStore::WorkerLoop` (1s)、`ProcessManager::MonitorThreadFunc` (200ms)、`IpmsgNode::UdpLoop` (300ms)、`IpmsgHandler::ThreadLoop` (400ms)、`term_server`/`wcs_server` (`SO_RCVTIMEO = 200ms`)。
   - いずれも「次のデッドライン（リトライ時刻・プローブ時刻・タイマー満了）まで条件変数または OS イベントで待機し、状態変更時に `notify` する」構造へ移行することで、アイドル時の起床を **毎秒数十回 → ほぼ 0 回** に削減できます。
2. **ビジーウェイト・`mutex_` 内スリープ・スレッドリーク**
   - `CaptureStartFiletimeWithGuard` (`src/behavior_tree_exec.cpp:113`) が **`BtManager::mutex_` を保持したまま `SleepMs(2)` × 2**（Windows 既定 15.6ms タイマー粒度で実測 ~31ms/ノード）を実行しており、`parallel`/`foreach` 起動時に BT ロックを数百 ms 占有します。
   - `BtManager::Wait`/`WaitMany` (100ms 毎起床)、`ProcessManager::WaitForExit` (100ms 毎起床)、`cli_top` `PollKey` (25ms `_kbhit` ループ = 40回/秒)。
   - `IpcServer` の動的ワーカー (`src/ipc_server.cpp:700-733`) は終了後も `workerThreads_` に残存し続け、負荷スパイクのたびに OS スレッドハンドルをリークします。
3. **クライアント／UI 側の過剰ポーリング**
   - `DashboardDataFetchThread`: ウインドウ表示中はアイドルでも 1s 毎に 6〜9 本の Named Pipe を開閉（`TIMER_REFRESH_ID` との二重発火、`memory_storage_stats` の 10s 無条件 UI 起床、`StartCoreWatchdogTick` の 15s 毎スレッド生成、`UsagePanel` の 1s 毎無条件 `InvalidateRect`）。
   - `term_client`: 2s 毎に UI スレッドで新規 TCP+WCSP 接続＋最大 3s ブロック。
   - `gui_ipmsg`: 設定適用・有効切替で `TIMER_POLL` が 1000ms → 300ms に永久上書きされ、最小化中でも毎秒 3.3 回の UI スレッド同期 IPC が止まらない。
   - `webui/app.js`: `document.hidden` を無視し、バックグラウンドタブでも 3s 毎に全件取得＋1.5s 毎に終了済みプロセスのログ取得を継続。

---

## 3. 仮の決定（実装前に合意すべき設計判断）

| # | 論点 | 仮の決定 |
|---|---|---|
| 1 | JSON 設定・状態ファイルのキャッシュ鮮度保証 | `GetFileAttributesExW`（1 syscall）で `(ftLastWriteTime, nFileSizeHigh, nFileSizeLow)` を照合する汎用 `CachedJsonFile<T>` を導入する。プロセス内 `Save()` 成功時は即座にキャッシュも更新し、外部編集（別プロセス・手動編集）も次回の 1-syscall stat で遅延なく検知する。 |
| 2 | `WriteFileAtomicWide` の fsync 方針 | `WriteFileAtomicWide(path, data, bool durable = false)` とする。`durable = false`（既定）は `.tmp` 書込→`CloseHandle`→`MoveFileExW(MOVEFILE_REPLACE_EXISTING)` の原子リネーム（プロセス異常終了に対して安全、OS ページキャッシュ活用で 10〜50 倍高速）。`config.json` / `llms.json` / `permits.json` 等のユーザー設定変更時や明示フラッシュ時のみ `durable = true`（`FlushFileBuffers` + `MOVEFILE_WRITE_THROUGH`）を使用する。 |
| 3 | 永続追記ハンドル（`BufferedLogAppender`）の共有・安全削除 | 常に `FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE` で `FILE_APPEND_DATA` オープンし、他プロセス／GUI／CLI からの閲覧やログローテーションを妨げない。チャンク・ステップ単位で一括 `WriteFile` し、プロセス終了・日次ローテーション・シャットダウン時に確実にクローズする。 |
| 4 | Triage カードの動的経過時間 (`elapsedSec` / `runningSec`) | 永続 JSON (`cards.json`) には開始時刻（`startedAt` / `waitingSince.at`）のみ保存し、毎秒変わる経過秒数は永続化・差分比較から除外する（表示側・API レスポンス生成時に現在時刻から算出）。 |
| 5 | `TaskQueue` 保存の粒度 | キュー単位の `dirty` フラグを導入し、`SaveAllLocked()` を `SaveDirtyQueuesLocked()` へ置換する。`taskqueue_rev.json` は `SaveQueue` での強制書込をやめ、既存の 1 秒スロットル（`FlushLastRevLocked(false)`）＋シャットダウン時強制フラッシュに一本化する。 |
| 6 | Memory インデックスの永続化タイミング | インメモリに `std::shared_ptr<const Index>` を常駐させ、Hancho 自身の追記（L1/L2/L3）はインメモリキャッシュも増分更新（または遅延再構築）する。`index.json` のディスク書出はデバウンス（例: 最低 10 秒間隔またはシャットダウン時）とし、検索リクエストのレイテンシ経路で fsync しない。 |
| 7 | `WebUI` 静的アセット更新 | `src/webui/app.js` を変更したカードでは、既存の生成手順（`src/webui_assets.cpp` 同期）まで同一カード内で完結させる。 |

---

## 4. タスクカード一覧・依存関係・並列実行ガイド

### 4.1 カード一覧（PF-01 〜 PF-14）

| ID | Phase | タイトル | 優先度 | 見積 | 依存 (`--after`) | 主な対象ファイル |
|---|---|---|---|---|---|---|
| **PF-01** | 1 | 共通ファイル I/O 基盤最適化（`CachedJsonFile`・`durable`制御・永続追記・末尾読込・1-syscall stat） | **P0** | 60m | — | `src/common.h`, `src/common.cpp`, `src/gui_theme.cpp` |
| **PF-02** | 1 | 設定・ヘルス・LLM・権限・ホストファイルの mtime+size キャッシュ化＆`permit`ループ最適化 | **P0** | 60m | `PF-01` | `src/engine_health.*`, `src/llm_config.*`, `src/permit_config.*`, `src/remote_hosts.*` |
| **PF-03** | 1 | `TaskQueueManager` スケジューラ I/O 削減・`JobToJson` キャッシュ修復・ダーティ保存・アイドル待機化 | **P0** | 90m | `PF-01`, `PF-02` | `src/taskqueue.h`, `src/taskqueue.cpp` |
| **PF-04** | 2 | `DirectionStore`/`TaskStore` 自己通知抑制＆`TaskQueue`/`Routine`/`Translation`/`CardMd` $O(N^2)$ 解消 | **P1** | 90m | `PF-03` | `src/direction_store.*`, `src/task_store.*`, `src/taskqueue.*`, `src/routine.cpp`, `src/translation_store.*`, `src/card_markdown.cpp` |
| **PF-05** | 1 | `BtManager`/`BehaviorTree` アイドル500ms廃止・イベント一括追記・`SleepMs(4)` 除去・多重パース解消 | **P0** | 90m | `PF-01`, `PF-02` | `src/bt_manager.*`, `src/bt_manager_api.cpp`, `src/behavior_tree*.{h,cpp}` |
| **PF-06** | 1 | `TriageManager`/`triage` リビジョン早期終了・全文ログ読込廃止・動的秒数除外・$O(C^3)$ 解消＆BT直接参照 | **P0** | 120m | `PF-01`, `PF-05` | `src/triage.{h,cpp}`, `src/triage_manager.{h,cpp}`, `src/bt_manager.h`, `src/bt_manager_api.cpp` |
| **PF-07** | 1 | `Memory` インデックス常駐キャッシュ・$O(T\cdot D^2)$ BM25 解消・`RecordIdExists` 全月走査廃止 | **P0** | 90m | `PF-01` | `src/memory_search.{h,cpp}`, `src/memory_record.{h,cpp}` |
| **PF-08** | 1 | `Process`/`LlmStream`/`Usage`/`WCSP` 永続追記ハンドル化・2MB/32MB `memmove` 解消・Usage集計キャッシュ | **P0** | 120m | `PF-01` | `src/process_manager.*`, `src/llm_stream.*`, `src/llm_stream_claude.cpp`, `src/event_schema.cpp`, `src/event_adapter.cpp`, `src/output_digest.cpp`, `src/win_console_server/pty_session_manager.*` |
| **PF-09** | 1 | `IpcServer` 仮想行アイドルバグ修正・監査ログ除外補完・スレッドリーク修正・`list`最適化・Pipe再利用 | **P0** | 90m | `PF-01`, `PF-02`, `PF-07`, `PF-08` | `src/ipc_server.*`, `src/ipc_client.*`, `src/mcp_server.cpp` |
| **PF-10** | 1 | GUI ダッシュボード `LiveEffectiveUiTerms()` キャッシュ化・Monitor ペイン非同期＆仮想化・ポーリング整理 | **P0** | 90m | `PF-01`, `PF-09` | `src/gui_dashboard.cpp` |
| **PF-11** | 2 | Web UI (`app.js`) `document.hidden` 停止・差分ポーリング・3重 `innerHTML` 統合＆完了件数上限 | **P1** | 60m | `PF-09` | `src/webui/app.js`, `src/webui_assets.cpp` |
| **PF-12** | 2 | 周辺クライアント／サーバのアイドル負荷削減（`gui_ipmsg`, `ipmsg`, `term_client`, `term_server`, `wcs_server`, `cli_top`） | **P1** | 90m | `PF-01` | `src/gui_ipmsg.cpp`, `src/ipmsg.cpp`, `src/ipmsg_handler.cpp`, `src/term_client.cpp`, `src/term_server.cpp`, `src/win_console_server/wcs_server.cpp`, `src/cli_top.h` |
| **PF-13** | 3 | 性能回帰テスト・I/O カウンタ・大規模データ単体ベンチマーク追加 | **P1** | 60m | `PF-01`..`PF-12` | `tests/taskqueue_smoke.cpp`, `tests/bt_ipc_smoke.cpp`, `tests/triage_smoke.cpp`, `tests/memory_search_smoke.cpp`, `tests/llm_stream_smoke.cpp`, `tests/win_console_server_test.cpp` |
| **PF-14** | 3 | Release 一括ビルド・全スモークテスト・アイドル／高負荷プロファイル計測検証 | **P1** | 40m | `PF-01`..`PF-13` | ビルド・テスト・計測のみ |

### 4.2 並列実行マップ（ファイル競合なし）

```mermaid
flowchart LR
  PF01[PF-01 共通I/O基盤] --> PF02[PF-02 設定/ヘルスキャッシュ]
  PF01 --> PF07[PF-07 Memory高速化]
  PF01 --> PF08[PF-08 Process/Stream/Usage/WCSP]
  PF01 --> PF12[PF-12 周辺Client/Server]

  PF02 --> PF03[PF-03 TQスケジューラ/保存]
  PF03 --> PF04[PF-04 Store/TQ/Routine O(N^2)]

  PF02 --> PF05[PF-05 BTアイドル/一括追記]
  PF05 --> PF06[PF-06 Triage早期終了/O(C^3)]

  PF02 --> PF09[PF-09 IPC Server/Client]
  PF07 --> PF09
  PF08 --> PF09

  PF09 --> PF10[PF-10 GUI Dashboard]
  PF09 --> PF11[PF-11 Web UI]

  PF04 --> PF13[PF-13 性能回帰テスト]
  PF06 --> PF13
  PF10 --> PF13
  PF11 --> PF13
  PF12 --> PF13
  PF13 --> PF14[PF-14 Release検証]
```

> **並列化のポイント**: `PF-01` 完了後、`{PF-02 → PF-03 → PF-04}`, `{PF-05 → PF-06}`, `{PF-07}`, `{PF-08}`, `{PF-12}` の **最大 5 トラック**を互いにファイル競合ゼロで並列実行可能。

---

## 5. 共通の約束（全カード共通）

- **Authorised edits 外のファイルは触らない**。やむを得ず変更した場合は結果レポートに理由を明記する。
- 各ファイルの既存改行コード（LF / CRLF）を維持する。
- Windows だけでなく POSIX ビルドファイル（`common_posix.cpp` 等）のシグネチャ互換を壊さない（ヘッダでデフォルト引数を使う等）。
- 既存の有効なテストを弱めたり削除したりしない。
- 動作中の Hancho コアやダッシュボードプロセスを終了・再起動しない。
- コミットは別指示があるまで行わない。

---

## 6. 詳細タスクカード実装ガイド（PF-01 〜 PF-14）

---

### PF-01: 共通ファイル I/O 基盤の最適化

- **優先度**: P0 / **見積**: 60 min / **依存**: なし
- **Authorised edits**: `src/common.h`, `src/common.cpp`, `src/gui_theme.cpp`
- **対応レビュー項目**: IO-04, IO-05, IO-12, LD-06

#### 背景・問題
- `GetFileMtimeWide` (`src/common.cpp:982-992`) が `CreateFileW` + `GetFileTime` + `CloseHandle`（3 syscall + Defender フック）を使っている。
- `GetEffectiveDataDirectoryWide` / `GetLogsDirectoryWide` (`src/common.cpp:752-841`) が呼び出しごとに `CreateDirectoryW` や環境変数参照を行う。
- `WriteFileAtomicWide` (`src/common.cpp:1141-1166`) が毎回 `FlushFileBuffers` + `MOVEFILE_WRITE_THROUGH` の二重 fsync を強制する。
- `WriteAuditLog` (`src/common.cpp:1161-1174`) が毎行 `AppendToLogFileWide`（open/write/close）＋ `GetFileAttributesExW` を呼ぶ。
- `ReadFileUtf8Wide` しか末尾読込手段がなく、ログ末尾 50 行のために最大 4MB（あるいは `std::ifstream` 無制限）を毎回全文読込している。
- `GetDashboardPalette()` (`src/gui_theme.cpp:303-328`) が `config.json` を無キャッシュで毎回読込している。

#### 具体的変更内容
1. **1-syscall ファイルスタンプ取得（`src/common.h`, `src/common.cpp`）**:
   ```cpp
   struct FileStamp {
       uint64_t mtime100ns = 0;
       uint64_t sizeBytes = 0;
       bool exists = false;
       bool operator==(const FileStamp& o) const {
           return exists == o.exists && mtime100ns == o.mtime100ns && sizeBytes == o.sizeBytes;
       }
       bool operator!=(const FileStamp& o) const { return !(*this == o); }
   };
   FileStamp GetFileStampWide(const std::wstring& path);
   ```
   - Windows 実装は `GetFileAttributesExW` の 1 syscall のみで `ftLastWriteTime` と `(nFileSizeHigh << 32 | nFileSizeLow)` を返す。
   - `GetFileMtimeWide` も `GetFileStampWide` を呼ぶ実装に置き換え、`CreateFileW` を廃止する。
2. **汎用 mtime+size キャッシュヘルパー `CachedJsonFile<T>`（`src/common.h`）**:
   - `(path, FileStamp)` をキーにパース済み値 `T` と `std::mutex` を保持するヘッダオンリーテンプレートを提供（`Load(path, parser, out, err)` および書き込み後の `Update(path, value)` / `Invalidate(path)` メソッド）。
   - 存在しないファイルも `exists == false` として負キャッシュ（存在しない `config.json` や `engine-health.json` を毎回 open 試行しない）。
3. **データディレクトリ／ログディレクトリのパス＆作成キャッシュ（`src/common.cpp`）**:
   - `GetEffectiveDataDirectoryWide()` と `GetLogsDirectoryWide()` で、計算済みパスと `CreateDirectoryW` 実施済みフラグを `mutex`（または `SetDataDirectoryOverride` でインクリメントする世代カウンタ）でキャッシュする。
4. **`WriteFileAtomicWide` に `bool durable = false` 引数を追加（`src/common.h`, `src/common.cpp`, `src/common_posix.cpp` 互換維持）**:
   - `void WriteFileAtomicWide(const std::wstring& filePath, const std::string& data, bool durable = false);`
   - `durable == false` のときは `FlushFileBuffers` を省略し、`MoveFileExW(tmpPath, filePath, MOVEFILE_REPLACE_EXISTING)` のみ行う。`durable == true` のときだけ従来通り `FlushFileBuffers` + `MOVEFILE_WRITE_THROUGH` を実行する。
5. **永続追記クラス `BufferedLogAppender`（`src/common.h`, `src/common.cpp`）**:
   - 任意のログ／JSONL ファイルに対して `HANDLE`（`FILE_APPEND_DATA`, `FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE`, `OPEN_ALWAYS`）を保持し、`Append(std::string_view)` / `Flush()` / `Close()` を提供。パス変更時・デストラクタで安全にクローズ。
   - `WriteAuditLog` も当日ファイル用の永続 `HANDLE` と現在サイズカウンタを保持し、ローテーション判定の `GetFileAttributesExW` と毎行 open/close を廃止（日付変更またはサイズ上限到達時のみローテーション＋再オープン）。
6. **後方シーク末尾読込ユーティリティ（`src/common.h`, `src/common.cpp`）**:
   - `std::string ReadFileTailLinesWide(const std::wstring& filePath, size_t maxLines, size_t maxBytes = 256 * 1024);`
   - ファイル末尾から 64 KB チャンクで後方シークして改行を数え、必要な `maxLines` 行分（最大 `maxBytes`）だけ読み込む。
7. **`LoadAppConfig` & `GetDashboardPalette` のキャッシュ化（`src/common.cpp`, `src/gui_theme.cpp`）**:
   - `LoadAppConfig()` (`src/common.cpp:1638`) を `CachedJsonFile<nlohmann::json>` ベースに変更。
   - `GetDashboardPalette()` (`src/gui_theme.cpp:303`) も `LoadAppConfig()`（または `FileStamp` 検証キャッシュ）経由にし、未変更時のディスク読込をゼロにする。

#### 完了条件・検証
- `GetFileStampWide` / `CachedJsonFile` / `BufferedLogAppender` / `ReadFileTailLinesWide` が単体動作し、外部からファイルを書き換えた場合に `CachedJsonFile` が即座に再読込すること。
- `data_dir_smoke`・`taskqueue_smoke` が全パスすること。

---

### PF-02: 設定・ヘルス・LLM・権限・ホストファイルの mtime+size キャッシュ化

- **優先度**: P0 / **見積**: 60 min / **依存**: `PF-01`
- **Authorised edits**: `src/engine_health.h`, `src/engine_health.cpp`, `src/llm_config.h`, `src/llm_config.cpp`, `src/permit_config.h`, `src/permit_config.cpp`, `src/remote_hosts.h`, `src/remote_hosts.cpp`
- **対応レビュー項目**: IO-02, IO-12, LD-01, LD-06

#### 具体的変更内容
1. **`src/engine_health.cpp`**:
   - `Load()` (`L223`) に `path` キーの `(FileStamp, Store)` インメモリキャッシュを追加。`SaveUnlocked()` 成功時は新しい `FileStamp` と `Store` をキャッシュへ書き戻す。
   - `LoadSettings()` (`L110`) を `LoadAppConfig()`（`PF-01` のキャッシュ）経由に変更。
   - `HasAnyDownOrDueLocked` 等の軽量ヘルパー（`bool HasAnyDown(const std::wstring& path)` / `int64_t EarliestProbeAtMs(const std::wstring& path)`）を追加し、ダウン中エンジンが 0 件のときに `RunDueHealthProbes` を O(1) で即終了できるようにする。
   - `MarkSuccess()` (`L320-332`): 既に `status == "healthy"` かつ `zeroEventFailures == 0` かつ `nowMs - e.lastSuccessMs < 10000`（10 秒以内）ならディスク書込をスキップする。
   - 失敗時の `MarkDown` + `RecordZeroEventFailure` を 1 回の read-modify-write にまとめられるヘルパー（または `MarkDown` 内で完結するオプション）を用意し、1 回のジョブ失敗での二重書き換えを防ぐ。
   - `SaveUnlocked()` は既定 `durable = false` の `WriteFileAtomicWide` を使用。
2. **`src/llm_config.cpp`**:
   - `llm::Load()` (`L126`) に `CachedJsonFile<Config>` を導入。`llm::Save()` は `durable = true` で保存し、成功時にキャッシュ更新。
3. **`src/permit_config.cpp`**:
   - `permit::Load()` (`L155`) に `CachedJsonFile<Config>` を導入。`permit::Save()` は `durable = true` で保存し、成功時にキャッシュ更新。
   - **`permit::IsApproved()` (`L319-373`) のループ不変量ホイスト**: `const std::string expandedTarget = Slashify(ExpandTarget(target));` を `for (const auto& e : cfg.permits)` の**外**に出し、かつ `ExpandTarget()` は文字列に `'%'` が含まれない場合 `ExpandEnvironmentStringsW` をスキップする。
4. **`src/remote_hosts.cpp`**:
   - `HostRegistry::Load()` に `FileStamp` キャッシュ（静的または共有キャッシュ）を導入し、`hosts_list` / `remote_processes` / `remote_taskqueues` の毎秒呼び出しで `hosts.json` を再読込しないようにする。

#### 完了条件・検証
- `engine_health::Load`, `llm::Load`, `permit::Load`, `HostRegistry::Load` を 1,000 回連続呼び出ししてもファイル未変更時は `ReadFileUtf8Wide` が 1 回しか走らないこと。
- 既存テスト（`taskqueue_smoke`, `bt_ipc_smoke`）が全パスすること（テストが外部から JSON を上書きしても `FileStamp` 変化で即時反映されること）。

---

### PF-03: `TaskQueueManager` スケジューラ I/O 削減・`JobToJson` キャッシュ修復・ダーティ保存・アイドル待機化

- **優先度**: P0 / **見積**: 90 min / **依存**: `PF-01`, `PF-02`
- **Authorised edits**: `src/taskqueue.h`, `src/taskqueue.cpp`
- **対応レビュー項目**: IO-02, IO-03, IO-04, IO-06

#### 具体的変更内容
1. **`ProcessSchedulerTick` (`src/taskqueue.cpp:9186-9359`) の冗長 I/O 全廃**:
   - **L9205-9216 の `!runDueProbes` ブロックを削除**（1000ms スロットルを無効化していたバグ）。代わりに `engine_health::EarliestProbeAtMs()` を使い、期限到来エンジンがあるときだけ `RunDueHealthProbes()` を呼ぶ。
   - **`permit::Load` (`L9237`) の遅延化**: 先に `queues_` 内に `waitingForPermit` / `waitingForUser` 状態のジョブが存在するか O(1) カウンタ（または軽量スキャン）で確認し、0 件なら `permit::Load` を一切呼ばない。
   - **permit 遷移ループ内の `SaveAllLocked()` (`L9279, 9287, 9303`) をループ外へ移動**: ループ中は `tq.dirty = true;` を立てるだけにし、ループ終了後に 1 回だけ `SaveDirtyQueuesLocked()` を呼ぶ。
   - **`engine_health::Store` をティック内で最大 1 回だけ取得し引き回す**: `JobHoldReasonLocked(const TaskQueueJob&, int64_t now, const engine_health::Store* preloadedHealth)` と `IsReadyLocked(..., const engine_health::Store* preloadedHealth)` と `TryEngineSwitchLocked(..., const engine_health::Store& health)` にオーバーロード／引数追加し、ループ内の `P` 回 × 2〜4 回の重複 `engine_health::Load` を 0 回にする。
2. **`JobHoldReasonLocked` と `JobToJson` のキャッシュ修復 (`src/taskqueue.cpp:3945-3949, 4058-4073, 4668-4678`)**:
   - `JobHoldReasonLocked`: 先頭に `if (job.state != "pending") return "";` を追加（完了済み・実行中ジョブに対するコマンドパース＋ヘルス照会を禁止）。
   - `JobToJson`: シリアライズ関数の中からディスク読込付き `JobHoldReasonLocked()` を呼ぶのを廃止し、スケジューラが管理するインメモリの `job.holdReason` をそのまま出力する。キャッシュ無効化は `job.holdReason` 変化時の `MarkJobChangedLocked(job)` に統一し、障害中も `cachedJsonFull_` / `cachedJsonNoInstr_` が有効に効くようにする。
3. **ダーティキュー限定保存＆`FlushLastRevLocked(true)` 迂回修正 (`src/taskqueue.h`, `src/taskqueue.cpp:3821-3840, 8009-8014`)**:
   - `TaskQueue` 構造体に `bool dirty = false;` を追加。`MarkJobChangedLocked`・ジョブ追加/削除・キュー設定変更時に該当キューの `tq.dirty = true` を設定する。
   - `SaveAllLocked()` を `SaveDirtyQueuesLocked()` へ置換（`if (!tq.dirty) continue; SaveQueue(tq); tq.dirty = false;`）。
   - `SaveQueue()` 末尾の `FlushLastRevLocked(true)` (`L3839`) を削除し、`FlushLastRevLocked(false)`（1 秒スロットル）＋シャットダウン時の `FlushLastRevLocked(true)` に戻す。
   - 一括操作（`CancelAllActiveJobs` `L7179`、`DirectionCancelJobs` / `DirectionRetryJobs` / `DirectionPauseJobs` / `DirectionRemoveJobs` `L13402-13536`、`RecordRemovedJobsLocked` `L10562-10597`）で、ループ内での毎回 `SaveQueue` / `ReevaluateAll` / `taskStore_.Save()` / `directionStore_.Save()` をループ後の 1 回バッチ実行にまとめる。
4. **未キャッシュ設定・重複ログ読込の整理**:
   - `LoadTaskQueueFailureRules` (`L505-577`)・`LoadWorkerIdleDefaults` (`L4913-4940`)・`BuildLaunchRequest` (`L9092-9101` の `engines.json`) を `FileStamp` キャッシュ化。
   - `TaskQueueAdd` (`L5798`): 全ジョブの `needs` が空なら `permit::Load` をスキップ。
   - `OnProcessFinished` (`L10105`) で読み込んだ `logText` を `EvaluateSuccess` (`L8467`) へ引き渡し、同一ログファイルの二重読込を解消。`TaskQueueManager()` (`L2917, 2922`) と `ReconnectRemoteJobs` (`L9529, 9533`) の連続二重 `ReadFileUtf8Wide(logPath)` も 1 回に統合。
   - `EmitEventLocked` (`L3611-3658`): `TaskQueue` 単位の `BufferedLogAppender` を使うか、引数で `const TaskQueueJob*` を受け取って線形探索 (`L3622`) を廃止。
5. **`SchedulerLoop()` (`src/taskqueue.cpp:9662-9672`) のデッドライン待機化**:
   - `ComputeNextSchedulerWakeMsLocked(now)` を実装し、①実行中リモートジョブの次回ポーリング時刻、②最短 `retryAtMs`、③最短 `engine_health` 次回プローブ時刻、④保留 `revDirty_` フラッシュ時刻（最大 1s）、⑤電源自動休止タイマーの最短値を計算。
   - 待機すべきデッドラインが何もない完全アイドル時は `cv_.wait(lock, ...)`（または長インターバル待機）とし、`RequestSchedulerTick()` で即時起床する。`CheckSuspendWhenDone()` も `armedPowerJobs_ == 0` なら O(1) で即 return。

#### 完了条件・検証
- アイドル状態で 10 秒間の `ProcessSchedulerTick` 実行回数およびディスク読込回数が 0（または初回のみ）になること。
- 20 キュー存在時に 1 ジョブが遷移したとき、`WriteFileAtomicWide` 呼出が 1 回のみになること。
- `taskqueue_smoke`・`bt_ipc_smoke` が全パスすること。

---

### PF-04: `DirectionStore`/`TaskStore` 自己通知抑制＆`TaskQueue`/`Routine`/`Translation`/`CardMd` の $O(N^2)$ 解消

- **優先度**: P1 / **見積**: 90 min / **依存**: `PF-03`
- **Authorised edits**: `src/direction_store.h`, `src/direction_store.cpp`, `src/task_store.h`, `src/task_store.cpp`, `src/taskqueue.h`, `src/taskqueue.cpp`, `src/routine.cpp`, `src/translation_store.h`, `src/translation_store.cpp`, `src/card_markdown.cpp`
- **対応レビュー項目**: IO-11, IO-12, SC-04, LD-06

#### 具体的変更内容
1. **`DirectionStore` & `TaskStore` (`src/direction_store.cpp`, `src/task_store.cpp`)**:
   - **自己通知ドレイン**: `WriteRecordLocked`, `WriteSeqFile`, `Remove`, `TaskStore::AppendLog` の末尾（`mutex_` 保持下）で `DrainSelfNotificationLocked()`（`while (WaitForSingleObject(changeHandle_, 0) == WAIT_OBJECT_0) FindNextChangeNotification(changeHandle_);`）を呼び、自前書込直後の偽装ディレクトリ全走査を根絶する。
   - `TaskStore::AppendLog` (`L573`) から `ReloadExternalLocked()` 呼び出しを削除し、`BufferedLogAppender`（または open 削減）で追記する。
   - `TaskStore::ReadLog(id, limit)` (`L596-615`) に `ReadFileTailLinesWide` を使い、末尾 `limit` 行のみ JSON パースする。
   - `ActiveDirectionIdPrefix` / `ActiveTaskIdPrefix` を `LoadAppConfig()` キャッシュ経由にする。
   - `NextId()` (`direction_store.cpp:479`, `task_store.cpp:474`) で全件走査をやめ、`maxAutoNumber_` を O(1) で利用する。
   - `ForEach(callback)` または `AllSnapshot()`（`std::shared_ptr<const std::map<std::string, json>>`）を追加し、`DirectionList` / `TaskList` / `TaskQueueChanges` での `All()` 二重ディープコピー（`taskqueue.cpp:6168, 6188, 11524, 13136`）を解消する。
2. **`TaskQueueManager` の未インデックス評価＆$O(N^2)$ 解消 (`src/taskqueue.cpp`)**:
   - `StatusDigest` (`L7530`), `CardList` (`L13755`), `GetAutoRunReadyCards` (`L14109`), `TaskShow` (`L12954`), `TaskOpenWhyLocked` (`L12782`), `DirectionCloseMany` (`L11943`), および `TaskQueueList`/`TaskQueueChanges` の `TaskSummaryJson` (`L4267, 6086, 6152`) をすべて `BuildStateEvalIndexLocked()` + `TaskStateIndexedLocked`/`DirectionStateIndexedLocked` へ移行する。
   - `TaskQueueGraph` (`L8115-8205`): `dependentsByJobId` 逆引きマップを 1 回だけ構築し、`CollectUpstream` は `FindJobConst` を使って $O(N + E)$ 化。
   - `ResourceWaitLocked` (`L4791-4834`): リスト／グラフ／差分取得前に「リソースを持つ実行中ジョブ集合」と「準備完了ジョブ集合（`RunsBefore` 順）」を 1 回構築し、正規化済みリソースパスを `TaskQueueJob` にキャッシュして $O(P^2)$ の比較・文字列再正規化・ディスク読込を除去。
   - `TaskQueueList` (`L5987, 6024`): `ListedJob` に値コピーではなく `const TaskQueueJob*` を格納する。
   - `ReevaluateDependents(jobId)` (`L8054`): `jobId` を依存先とするジョブだけをキューイングする BFS/トポロジカル再評価に変更（全体 64 パス廃止）。
   - `GetJobCounts` (`L3201, 3205`): `isNeverRunnable` に `std::unordered_map<std::string, bool>` メモ化を導入し、1 回のみ判定。
   - `OnProcessFinished` (`L10091`): `std::unordered_map<int, std::string> processIdToJobId_` を維持して O(1) 検索にする。
3. **`RoutineManager` (`src/routine.cpp:76-141, 492-548, 612`)**:
   - `(path -> {FileStamp, sha256})` キャッシュを導入し、`BuildInputsSnapshot` で `GetFileStampWide(path)` が一致すれば `ReadFileUtf8Wide` + `Sha256Hex` をスキップする。
   - `MakeRunId` (`L259, 612`) に `const json& runs` を直接渡し、`dump()` → `parse()` 往復を削除する。
4. **`TranslationStore` (`src/translation_store.cpp:325-351, 409-413, 480-499, 672-682, 714-729`)**:
   - `WorkerLoop`: `config.json` を `LoadAppConfig()` キャッシュ経由にし、キューが空かつダーティなし（`!dirty_`）のときは `cv_.wait(lock, ...)` で無期限待機（1s 毎起床を廃止）。`dirty_` があるときのみ `kSaveIntervalMs` 待機する。
   - `Get()`: `Sha256Hex(text)` を 1 回だけ計算して `LookupLocked` / `FailedLocked` / `RequestLocked` へ引き回す。
   - `EvictLocked()`: `std::nth_element` または min-heap で $O(N \log K)$ 化。
   - `RunProcessBatch()`: `SleepMs(250)` ポーリングを `ProcessManager` の完了待機（`PF-08` の CV 待機またはイベント）へ置換。
5. **`card_markdown.cpp` (`src/card_markdown.cpp:474-510, 672-915`)**:
   - `ParseCardMarkdown`: `tableDeps` / `edges` をカード番号マップに事前グルーピングして $O(C + T + E)$ 化。
   - `ImportCardMarkdown` / `ExportCardMarkdown` / `TranslateCardsInTask`: 翻訳テキストを配列にまとめて 1 回の `translate_get` バッチ RPC で取得。

#### 完了条件・検証
- `DirectionStore::Save` 連続 100 回で `FindFirstFileExW` が 0 回（初回スキャン除く）であること。
- `TranslationStore` が `translate_mode="off"` 時にアイドル CPU / ディスク読込 0 であること。
- `taskqueue_smoke`, `routine_smoke`, `translation_smoke` 全パス。

---

### PF-05: `BtManager` / `BehaviorTree` のアイドル 500ms ループ廃止・イベント一括追記・`SleepMs(4)` 除去・多重パース解消

- **優先度**: P0 / **見積**: 90 min / **依存**: `PF-01`, `PF-02`
- **Authorised edits**: `src/bt_manager.h`, `src/bt_manager.cpp`, `src/bt_manager_api.cpp`, `src/behavior_tree.h`, `src/behavior_tree.cpp`, `src/behavior_tree_exec.cpp`, `src/behavior_tree_runtime.cpp`, `src/behavior_tree_cond.cpp`, `src/behavior_tree_escalate.cpp`, `src/behavior_tree_parse.cpp`, `src/behavior_tree_state.cpp`
- **対応レビュー項目**: IO-05, LD-01, SC-05, LD-05, LD-06

#### 具体的変更内容
1. **`BtManager::TimerLoop()` (`src/bt_manager.cpp:919-983`) の完全デッドライン駆動化**:
   - アクティブ（非終端）ツリー集合 `std::unordered_set<std::string> activeTreeIds_` を維持し、履歴（終端）ツリーしか残っていない場合はループ走査も `RunDueHealthProbes` もスキップ。
   - 次の起床時刻 = `min(アクティブBTの最短 earliestWake, engine_health::EarliestProbeAtMs(), pendingAutoRun 遅延)` を算出。
   - 起床理由が何もない場合は `timerCv_.wait(lock, ...)` で**無期限待機**し、`Start`/`Resume`/`Wake`/`OnJobFinished`/`MarkDown`/`Shutdown` で `timerCv_.notify_one()` する（500ms 毎の永久起床を根絶）。
   - `waitingForEngine` ノードがあっても `engine_health` の次回プローブ時刻または `FileStamp` 変化まで無意味な 500ms 毎の `OnEngineRecovered` を走らせない。
2. **ヘルス／LLM／権限チェックの一括化**:
   - `BtManager` に `GetEngineHealthInfo(engine, model)` を追加し、`TryRecoverDownEngine` + `HoldForEngine` (`src/behavior_tree_exec.cpp:581-622`) での 6 連続読込を 1 回のキャッシュ参照へ統合。
   - `CheckNodeWarnings` (`src/behavior_tree_parse.cpp:1244-1263`) の `permit::Load()` をノード再帰の外側（`ParseTreeDocument` 冒頭）に 1 回だけホイスト。
3. **`BtManager::PersistEntryLocked` (`src/bt_manager.cpp:577-649`) のイベント一括追記＆ロック外書出**:
   - ループ内で `AppendToLogFileWide` を 8〜15 回呼ぶのをやめ、全イベント行を 1 つの `std::string batch` に連結して `AppendToLogFileWide`（またはツリー毎 `BufferedLogAppender`）を **1 回だけ**呼ぶ。
   - `TreeEntry` に `lastFlushedState` / `lastFlushedDetail` を保持し、変化したときだけ `tqm_.SetDirectionBtState(...)` を呼ぶ。
   - `SaveStateFileLocked` は `WriteFileAtomicWide(..., /*durable=*/false)` を使用し、さらに JSON ダンプ文字列をロック内で作成した後、可能であれば書き込みをロック外（またはツリー個別直列化）で実行して `BtManager::mutex_` 保持時間を短縮する。
   - `BehaviorTree::Tick()` (`src/behavior_tree_runtime.cpp:519-522`): 状態変化も新規イベントも無いのに無条件 `BumpVersion(nowMs)` するバグを修正（`LoadPersistedTrees` 時の不要な全 BT 再書込を解消）。
4. **`CaptureStartFiletimeWithGuard` (`src/behavior_tree_exec.cpp:113-118`) の `mutex_` 内 `SleepMs(4)` 除去**:
   - ツリー内に `filesNewer` / `fileNewer` 条件を持つノードがあるかパース時に `bool usesFileNewer_` フラグを立て、未使用のツリーでは `SleepMs(2)`×2 を完全にスキップする。使用する場合も `GetSystemTimeAsFiletime100ns()` のみ取得し、必要ならロック外でガードする。
5. **冗長パース・シリアライズ・待機ポーリングの解消**:
   - `BuildTreeResponseJson` (`src/bt_manager_api.cpp:256-315`) および `BtManager::StatusDigest` (`L746-751`): `BehaviorTree::ToStateJsonObject()` / `FormatCompactText()` / `RunningNodeKeys()` を直接インメモリ実装し、`ToStateJson()` → `json::parse()` → 破棄を全廃する。
   - `StartLocked` (`src/bt_manager_api.cpp:339-392`) + `LoadDefinition` (`src/behavior_tree_parse.cpp:1738-1791`): 1 回のパース＋バリデーションで AST と警告を同時に返し、5 重パース／3 重 AST 構築を 1 回にする。`LoadFromStateJson` (`src/behavior_tree_state.cpp:477`) も同様。
   - `BtManager::Wait` / `WaitMany` (`src/bt_manager_api.cpp:817-913`): 100ms クランプを廃止し、残りタイムアウト全体（`timeoutMs < 0` なら `wait(lock)`）で待機。`Remove()` にも `waitCv_.notify_all()` を追加。
   - `BehaviorTree::GetEventsSince` (`src/behavior_tree.cpp:375`): `std::upper_bound` の二分探索に変更し、`events_` のインメモリ保持上限または巨大 `varValue` 省略を導入。
   - `BtManager::GetRemainingInfo()` (`src/bt_manager.cpp:544`): `stateRev_` キーで結果をキャッシュ。
   - `DeliverJobOutcomeLocked` (`src/bt_manager.cpp:661`) / `StartEscalateNode` (`src/behavior_tree_escalate.cpp:177`) / `NavigateLastJsonlValue` (`src/behavior_tree_cond.cpp:74`): `ReadFileTailLinesWide` や後方行スキャンを用い、巨大ログ／JSONL の先頭全文読込を廃止。

#### 完了条件・検証
- 完了済み BT が 10 件あっても、アクティブ BT が 0 件なら `TimerLoop` の起床回数が 0 回/10秒であること。
- `parallel` 10 ブランチ起動時に `BtManager::mutex_` が `SleepMs` で 300ms ブロックされないこと。
- `behavior_tree_smoke`, `bt_integration_smoke`, `bt_ipc_smoke`, `bt_regression_smoke` 全パス。

---

### PF-06: `TriageManager` / `triage` のリビジョン早期終了・全文ログ読込廃止・動的秒数除外・$O(C^3)$ 解消＆BT 直接参照

- **優先度**: P0 / **見積**: 120 min / **依存**: `PF-01`, `PF-05`
- **Authorised edits**: `src/triage.h`, `src/triage.cpp`, `src/triage_manager.h`, `src/triage_manager.cpp`, `src/bt_manager.h`, `src/bt_manager_api.cpp`
- **対応レビュー項目**: IO-06, IO-07, SC-02, LD-05

#### 具体的変更内容
1. **`TriageManager::Refresh()` (`src/triage_manager.cpp:414-678`) の O(1) リビジョン早期終了**:
   - `lastBtRev_`（`btm_->StateRevision()`）、`lastProcessRev_`（`ProcessManager` の状態世代カウンタ、なければ `PF-08` と連携または軽量スナップショット世代）、`lastConfigStamp_`（`GetFileStampWide(config.json)`）、`hasActiveAdviceOrHandoff_` を追跡。
   - `Refresh()` 冒頭で `TaskQueueChanges(lastTaskRev_, ...)` が空差分（`!reset && jobs.empty() && removed.empty() && directions.empty()`）、かつ `btRev == lastBtRev_`、かつプロセス世代・`config.json` スタンプ不変、かつ進行中の advice/handoff 無しなら、**ディスク読込もカード再構築も一切行わず即 return** する。
   - `TriageManager::Loop()` (`L365`): 変更通知（`NotifyChanged()`）で起床するか、アイドル時は 5s ごとに上記 O(1) チェックのみで即終了。
2. **BT 直接参照 API の新設 (`src/bt_manager.h`, `src/bt_manager_api.cpp`, `src/triage_manager.cpp:538-558`)**:
   - `BtManager::CollectTriageSnapshot(nlohmann::json& outBtStates, nlohmann::json& outBtFailures) const` を追加。
   - `BtManager::mutex_` 下でインメモリ `BtNode` ツリーを直接走査し、必要な `btStates` と `escalate` 失敗ノード情報だけを構築して返す（全 BT に対する `List()` → `Get()` → `ToStateJson()` → `parse()` → `dump()` → `parse()` の 2 重往復を完全撤廃。終端済み正常 BT は走査すらスキップ）。
3. **無制限全文ログ読込の撤廃 (`src/triage.cpp:93-131, 217-229, 277-289, 860, 1525`)**:
   - `TailOutput()`: **`last_lines_file` を最優先**で読む。フォールバックの `log_file` 読込は `ReadFileTailLinesWide(path, maxLines, 128 * 1024)` を使い、サイズ無制限の `std::ifstream` 全文読込を撤廃する。
   - `EvidenceAt()` / `LogExcerpt()`: ファイルサイズ上限（例: 512 KB）または `(path, FileStamp, lineNo)` の軽量キャッシュを導入し、同一ジョブ・同一ログファイルに対して 1 回の `Refresh()` で最大 4 回開いていた重複読込を 1 回以下にする。
   - 既存の `store_["cards"]` に同一 `key` かつ同一 `failureStamp` で既に存在するカードは、ログ読込自体をスキップする。
4. **動的 `elapsedSec` / `runningSec` の永続化廃止 (`src/triage.cpp:391-402, 1069-1079, 1656-1662`, `src/triage_manager.cpp:614, 657`)**:
   - `holderRunningSec` と `waitingSince.elapsedSec` を永続カード `info` から除外し、不変の開始時刻（`holderStartedAt` / `waitingSince.at`）のみ保持する（API 返却時に必要なら `List()` / `Get()` のフォーマット段で動的計算）。
   - `const json before = store_; ... if (store_ != before) SaveLocked();` の全体ディープコピー＋全体比較をやめ、変更関数から `bool changed` フラグを返して `if (changed) SaveLocked();` に変更。
   - `PumpAdvice` + `StartAdviceProcess` (`L838, 954`) の 2 連続 `SaveLocked()` を 1 回にまとめ、自動決定ループ (`L1536`) もループ終了後に 1 回だけ `SaveLocked()` する。
5. **$O(F\cdot N\cdot A)$ / $O(N^2)$ / $O(C^3)$ ループのインデックス化 (`src/triage.cpp`, `src/triage_manager.cpp`)**:
   - `Refresh` / `BuildTriageCandidates` 冒頭で 1 回だけハッシュ索引を構築：`jobById`, `supersededIds`, `dependentsByJobId`, `jobsByDirectionId`, `parsedAttemptTimeRanges`。
   - `ConcurrencyAtFailure`: 事前パース済みの `(startEpoch, endEpoch)` 配列を使い、ジョブ毎の `std::istringstream` + `std::get_time` + `std::mktime` の繰り返しを排除。
   - `MergeTriageCards` (`src/triage.cpp:1584-1715`): `key -> index` ハッシュマップで $O(F + C)$ 化。
   - `TriageBranch` (`src/triage.cpp:1899-1929`): `dependentsByJobId` を使い BFS を $O(V + E)$ 化。
   - `UpdateOutcomesLocked` (`src/triage_manager.cpp:1548-1695`): `id -> index` マップと親→子エッジマップを構築し、トポロジカル／ワークリスト処理で $O(C + E)$ 化（最悪 $O(C^3)$ 解消）。
   - `instructionsCache_` (`src/triage_manager.cpp:483`) に文字列ではなく `nlohmann::json` を直接保持し、毎回の `json::parse` を削除。
   - レガシーカード（pre-0.10）の close 移行ループ (`L513-536`) を起動時 1 回のみ実行に変更。
   - `listCache_` (`src/triage_manager.h:132-133`) を 1 スロットから `std::unordered_map<std::string, std::string>`（`storeRev_` 変更時にクリア）へ拡張し、フィルタ切替時のスラッシングを防止。

#### 完了条件・検証
- アイドル時に `TriageManager::Refresh()` を 10 回呼んでもディスク読込 0 回・`cards.json` 書込 0 回・`storeRev_` 増加 0 回であること。
- `resource_wait` 保留カードが存在する状態で 10 秒放置しても `cards.json` が再書込されないこと。
- カード 200 件・ジョブ 500 件での `Refresh()` が 5ms 未満で完了すること。
- `triage_smoke` 全パス。

---

### PF-07: `Memory` 検索インデックス常駐キャッシュ化・$O(T \cdot D^2)$ BM25 解消・`RecordIdExists` 全月走査廃止

- **優先度**: P0 / **見積**: 90 min / **依存**: `PF-01`
- **Authorised edits**: `src/memory_search.h`, `src/memory_search.cpp`, `src/memory_record.h`, `src/memory_record.cpp`
- **対応レビュー項目**: IO-08, SC-01

#### 具体的変更内容
1. **インメモリ常駐インデックスキャッシュ (`src/memory_search.cpp:821-1152`)**:
   - プロセス内キャッシュ構造体を導入：
     ```cpp
     struct CachedMemoryIndex {
         std::mutex mu;
         std::wstring rootPath;
         std::string signature;
         std::shared_ptr<const Index> index;
         uint64_t lastDiskSaveMs = 0;
         bool dirtyOnDisk = false;
     };
     ```
   - `LoadOrBuildIndex()` を `std::shared_ptr<const Index> GetOrBuildIndex()` へ変更。
   - ソースファイル一覧の `SignatureOf(ListSources())` がキャッシュと一致すれば、**ディスク読込・JSON パース一切ゼロ**で `shared_ptr<const Index>` を即返却する（データディレクトリ切替時は `rootPath` 不一致で自動無効化）。
   - `SaveIndex()` は `WriteFileAtomicWide(..., /*durable=*/false)` を使用し、連続更新時は最低 10 秒デバウンス（またはバックグラウンド/シャットダウン時保存）として検索レイテンシ経路から同期 fsync を外す。
   - `Doc` 内の `sourcesJson` / `dataJson` を毎回 `dump()` ↔ `parse()` せず、ヒット返却時だけ必要フィールドを取り出す。
2. **$O(T \cdot D^2)$ BM25 を term-at-a-time $O(T \cdot \text{avg\_df})$ へ修正 (`src/memory_search.cpp:1247-1268, 2178-2192`)**:
   - `SearchJson` でヒット候補集合（`std::vector<int32_t> docToMatched(idx.docs.size(), -1)`）を作成。
   - クエリ内の各ユニークトークンについて `idf` を 1 回だけ計算し、`it->second`（ポスティングリスト）を 1 回走査して `int32_t slot = docToMatched[p.first]; if (slot >= 0) baseScores[slot] += ...;` と直接加算する。
   - 従来の文書ごとの全ポスティング線形走査を完全削除する。
3. **`RecordIdExists` 全月 JSONL 走査の廃止 (`src/memory_record.cpp:369-389, 772`)**:
   - `memory/records/` 用の `std::unordered_set<std::string> seenRecordIds_`（`rootPath` 別に遅延初期化：初回のみ全月ファイルを文字列行スキャンで読み込み、以後は `AppendRunRecordJson` 成功時に ID を追加）を導入し、ジョブ完了毎の重複チェックを **O(1)・0 ディスク I/O** にする。
4. **その他の不要なメモリ読込・設定読込削減**:
   - `GetConfiguredMemoryLimitBytes` (`src/memory_record.cpp:1027`)・`GetConfiguredRankerPluginPath` / `GetConfiguredRankerTimeoutMs` (`src/memory_search.cpp:1606-1700`) を `LoadAppConfig()` キャッシュ経由にする。
   - `ReadSourceObject` (`src/memory_search.cpp:1331-1366`): `lineNo < d.sourceLine` の行は `nlohmann::json::parse` をスキップして読み飛ばし、`d.sourceLine` 行目だけをパース（不一致時のみフォールバック走査）。
   - `CountAgentNotesForAttempt` (`src/memory_search.cpp:1472-1493`): `notes.jsonl` 再読込をやめ、取得済みの `Index`（`idx->docs`）からカウントする。
   - `BuildRunRecord` (`src/memory_record.cpp:224-279, 485-491, 600`): `.events.jsonl` を 1 行ずつストリーミング集計し、ログ末尾 50 行は `ReadFileTailLinesWide` を使う。

#### 完了条件・検証
- 5,000 文書に対する BM25 検索が 10ms 未満（従来比 50〜100 倍以上高速）であること。
- 2 回目以降の `memory_search` / `memory_stats` / `memory_brief` が `index.json` ディスク読込 0 回であること。
- `AppendRunRecordJson` が全月 JSONL を再走査しないこと。
- `memory_record_smoke`, `memory_search_smoke` 全パス。

---

### PF-08: `ProcessManager`・`LlmStream`・Usage 集計・`PtySessionManager` の I/O＆メモリシフト解消

- **優先度**: P0 / **見積**: 120 min / **依存**: `PF-01`
- **Authorised edits**: `src/process_manager.h`, `src/process_manager.cpp`, `src/llm_stream.h`, `src/llm_stream.cpp`, `src/llm_stream_claude.cpp`, `src/event_schema.cpp`, `src/event_adapter.cpp`, `src/output_digest.cpp`, `src/win_console_server/pty_session_manager.h`, `src/win_console_server/pty_session_manager.cpp`
- **対応レビュー項目**: IO-05, IO-09, IO-10, SC-03, SC-05, LD-05, LD-06

#### 具体的変更内容
1. **永続追記ハンドル化＆`mutex_` 外書き込み**:
   - `ManagedProcess` (`src/process_manager.h/.cpp:733`): `BufferedLogAppender logAppender;` を保持し、`ReaderThreadFunc` の 4KB 毎 `AppendToLogFileWide`（open/write/close）を `logAppender.Append(chunk)` へ置換。終了時にクローズ。
   - `LlmStreamTracker` (`src/llm_stream.h/.cpp:2303-2519`): `streamAppender_` と `eventsAppender_` を保持。`IngestChunk` のロック内では `std::string pendingStreamBytes, pendingEventBytes;` に追記文字列を蓄積するだけとし、**`mutex_` を解放した後**に 1 回の `WriteFile` で一括書き出しする。
   - `RecordLlmUsagePoint` (`src/llm_stream.cpp:959-1079`): `usage_history.jsonl` と当月 `usage/daily/<YYYY-MM>.jsonl` 用の永続 `BufferedLogAppender` を `g_usageFileMutex` 下で保持（月替わり時に自動ローテート）。`PruneUsageHistory` と `CompactDailyUsage` はリーダー直列実行を避け、非同期または低頻度メンテナンスに移す。
2. **32 MiB / 2 MiB `erase(0, drop)` メモリシフト解消**:
   - `PtySessionManager` (`src/win_console_server/pty_session_manager.h/.cpp:314-339`): `std::string rawOutput` を `std::deque<std::string> rawChunks; size_t rawTotalBytes = 0;`（または固定リングバッファ）に置換。上限 32 MiB 超過時は先頭チャンクを O(1) で `pop_front()`（必要なら先頭チャンクのみトリム）し、32 MiB 全体の `memmove` を完全消滅させる。リプレイ時はチャンクを順次送信。
   - `ProcessManager::ReaderThreadFunc` (`src/process_manager.cpp:712-731`): `kMaxLogBytes` (2 MiB) に対するヒステリシス（例: 2.5 MiB 超過時に 2.0 MiB へ一括トリム）を導入し、4 KB 毎の 4 MiB `memmove` を約 1/128 に削減（またはチャンク deque 化）。
3. **Usage インメモリ集計キャッシュ＆月ファイル剪定 (`src/llm_stream.cpp:413-590, 1127-1153`)**:
   - `ReadDailyUsageSummary` / `QueryUsageStats`:
     - まずファイル名 `YYYY-MM.jsonl` を `sinceDate.substr(0,7)`〜`untilDate.substr(0,7)` で剪定し、範囲外の過去月ファイルを一切開かない。
     - 各月ファイル毎に `(FileStamp, 月内集計マップ<(date, engine, model) -> LlmDailyUsageRecord>)` をキャッシュし、当月分は `RecordLlmUsagePoint` でインメモリ増分更新する。これにより定常ポーリング時のディスク読込・JSON パースを **0 回**にする。
   - `ReadUsageHistoryFile`: `(FileStamp, キャッシュ済みポイント列, 読み込み済みバイトオフセット)` を保持し、追記分だけをオフセットから増分読み込み（`PruneUsageHistory` 時はリセット）。
4. **`LlmStreamTracker::mutex_` 内の 4MB モデルファイル読込解消 (`src/llm_stream.cpp:1155-1258, 2640-2675`)**:
   - `ReadOpenCodeModelFromLog` と `ReadAgyModelFromTranscript` を `mutex_` の外（`IngestChunk` のロック解放後）で実行するよう変更。
   - `opencode.log` 探索に `(FileStamp, lastOffset)` と失敗時の指数バックオフ（1s → 2s → 4s → 最大 30s、最大試行回数上限）を導入し、行走査を `std::string_view` でゼロアロケーション化。
5. **`ProcessManager` の待機・出力・ストリーム最適化 (`src/process_manager.cpp`)**:
   - `MonitorThreadFunc` (`L1281-1430`): `activeProcessIds_` を別管理し、実行中プロセス 0 件のときは `monitorCv_.wait(lock, ...)` で完全待機（200ms 毎の全プロセス配列コピーを廃止）。また `ProcessManager` に状態変更世代 `std::atomic<uint64_t> stateRev_{1}` を公開（`PF-06` の Triage 早期終了に活用）。
   - `WaitForOutput` (`L1966-2135`): `Sleep(25)` を `outputCv_.wait_for` に置換し、ベースライン以降の走査済みバイト位置＋行番号を保持して新規完了行だけを 1 回ずつ `std::regex_search`（$O(N \cdot C) \to O(N)$、2MB 全コピー廃止）。
   - `WaitForExit` (`L1953-1964`) & `ExtractAgentResult` (`L2293-2351`): 100ms ポーリングと盲目的 `3 * settleWaitMs` スリープをプロセス終了／`readerFinished` CV 待機へ置換。
   - `GetOutput` (`L1870`) / `GetAgentStream` (`L1901`) / `ReadHanchoEventsFile` (`src/event_schema.cpp:128`): `tail > 0` 時は `ReadFileTailLinesWide` を使用し、完了済みファイルのパース結果を小規模 LRU キャッシュ。
6. **イベント処理・ダイジェストの重複パース削減**:
   - `src/event_schema.cpp:95-270` & `src/llm_stream.cpp:2393`: `toolInput` JSON を 1 回だけパースして `DescribeLlmActivity` / `HanchoEventKindFor` / `BuildHanchoEventV1` へ渡す（5 重パース廃止）。
   - `LlmStreamTracker::GetEvents` (`L2928-2943`): `tail > 0` のときは `rbegin()` から後ろ向きに `tail` 件集めて `reverse`（全 10 万件コピー廃止）。
   - `LlmEventsToJson` (`L2112`): `LlmSubagentsToJsonObject()` を直接使い、`dump()`→`parse()` 往復を除去。
   - `ParseClaudeMessageLine` (`src/llm_stream_claude.cpp:32-99`): `rawJson` のマルチ MB 複製を上限カット（または `std::shared_ptr<const std::string>` 共有）。
   - `ResolveJsonPointer` (`src/event_adapter.cpp:103-130, 329`): ポインタセグメントをロード時に事前分割し、`event["data"]` を `const nlohmann::json&` 参照に変更。
   - `ExtractLineRange` (`src/output_digest.cpp:547-564`): `SplitLines` の全行コピーをやめ、改行オフセットを直接走査して対象範囲 `[start, end]` のみ切り出す。

#### 完了条件・検証
- `PtySessionManager` で 64 MiB 連続出力を流しても CPU 詰まり・遅延スパイクが発生しないこと。
- `QueryUsageStats` / `ReadDailyUsageSummary` を 100 回連続呼び出ししても 2 回目以降のディスク読込が 0 回であること。
- `llm_stream_smoke`, `event_schema_smoke`, `event_adapter_smoke`, `output_digest_smoke`, `wait_for_smoke`, `win_console_server_test` 全パス。

---

### PF-09: `IpcServer` の仮想行アイドルバグ修正・監査ログ除外補完・スレッドリーク修正・`list` 最適化・Pipe 再利用

- **優先度**: P0 / **見積**: 90 min / **依存**: `PF-01`, `PF-02`, `PF-07`, `PF-08`
- **Authorised edits**: `src/ipc_server.h`, `src/ipc_server.cpp`, `src/ipc_client.h`, `src/ipc_client.cpp`, `src/mcp_server.cpp`
- **対応レビュー項目**: LD-02, IO-12, LD-06

#### 具体的変更内容
1. **`VirtualRowTracker` アイドル時バグ修正 (`src/ipc_server.cpp:379, 421-479, 3954-3960`)**:
   - `VirtualRowTracker` に `bool initialized = false;` を追加（または `rev` の初期値を `1` に変更）。
   - `TryFastUnchangedVirtual` の条件を `if (!t.initialized || since != t.rev || t.lastBtStateRev != btRev || t.lastDirVersion != dirVer)` に修正し、BT が 0 件でも 2 回目以降の `taskqueue_changes` で即座に fast-path が発動するようにする。
   - `AttachVirtualChanges` でも `t.initialized = true;` を設定し、`upserts.empty() && removed.empty()` かつ変更なしなら `changesJson` の全体 `json::parse` を回避する。
2. **`IsHighFreqPollingAction` の漏れ補完 (`src/ipc_server.cpp:2056-2070`)**:
   - 以下の高頻度ポーリングアクションを追加し、毎秒〜毎 3 秒の監査ログディスク書込を停止：
     `"get_usage_history"`, `"get_usage_daily"`, `"config_get"`, `"output"`, `"logs"`, `"translate_get"`, `"remote_processes"`, `"remote_taskqueues"`, `"power_status"`, `"taskqueue_resource_locks"`, `"engine_health"`（さらに `mcp_server.cpp` の長時間待機スライス用フラグまたは `bt_wait`/`taskqueue_wait`/`chat_wait` のポーリング抑制）。
3. **動的ワーカーの `std::thread` ハンドルリーク修正 (`src/ipc_server.cpp:700-733`)**:
   - 固定プール（8本）とは別に動的ワーカーを起動する際は `std::atomic<int> activeDynamicWorkers_` をインクリメントして `detach()` し、終了時にデクリメント＋`dynamicDoneCv_.notify_all()` する（`Stop()` で `activeDynamicWorkers_ == 0` まで待機）。これにより `workerThreads_` への死んだ `std::thread` 蓄積・OS ハンドルリークを完全に解消。
4. **`action == "list"` の 3 重 JSON 生成廃止 (`src/ipc_server.cpp:198-246, 2633-2687`)**:
   - `sinceRev == 0`（全件要求）のときは `ListRecordsUpdate` を呼ばず直接 JSON を出力。
   - `ListRecord` に `nlohmann::json` ではなくネイティブ C++ フィールド比較用構造体（安定フィールド／揮発フィールド）を保持し、差分があったプロセスだけ JSON 化する。また `SnapshotFullValue` で直後に `erase` している 4 つの `_str` フィールドの無駄な文字列フォーマットを削除。
5. **`config_get` / `memory_storage_stats` のキャッシュ化 (`src/ipc_server.cpp:4800-4814, 4849-4931`)**:
   - `config_get` を `LoadAppConfig()` キャッシュ経由に変更。
   - `memory_storage_stats` に 5〜10 秒の TTL キャッシュ（`memory` 書込アクション実行時は即時無効化）を追加し、GUI/WebUI/`cli top` からの頻繁な `memory/` ディレクトリ走査を削減。
6. **Persistent Keep-Alive Named Pipe モード＆`mcp_server` スライス延長 (`src/ipc_client.h/.cpp`, `src/ipc_server.cpp`, `src/mcp_server.cpp:331`)**:
   - `IpcServer::HandleClient` を、1 リクエスト送信後にクライアントが EOF/切断するまでループで複数リクエストを処理できるよう拡張（既存単発クライアントと 100% 後方互換：単発クライアントは応答受信後すぐ閉じるため従来通り 1 往復で終了）。
   - `IpcClient` にスレッド／ワーカー用の永続接続ヘルパー `IpcPersistentClient`（切断時自動再接続）を追加し、`DashboardDataFetchThread` と `cli top` の毎秒 6〜9 回の Pipe/Event 生成破棄を 0 にする。
   - `src/mcp_server.cpp:331` の `kSliceMs` を `2000` → `5000`（または `10000`）に延長し、長時間待機中の Pipe チャーンを削減。

#### 完了条件・検証
- BT 0 件のアイドル状態で `taskqueue_changes` を連続実行したとき、2 回目以降 `TryFastUnchangedVirtual` が毎回 `true` を返すこと。
- 負荷スパイク後に `workerThreads_.size()` が固定プールサイズ（8）を超えないこと。
- `get_usage_history` / `get_usage_daily` / `config_get` 連続呼び出しで監査ログファイルサイズが増えないこと。
- `bt_ipc_smoke`, `taskqueue_smoke` 全パス。

---

### PF-10: GUI ダッシュボード `LiveEffectiveUiTerms()` キャッシュ化・Monitor ペイン非同期＆仮想化・ポーリング最適化

- **優先度**: P0 / **見積**: 90 min / **依存**: `PF-01`, `PF-09`
- **Authorised edits**: `src/gui_dashboard.cpp`
- **対応レビュー項目**: IO-01, LD-03

#### 具体的変更内容
1. **`LiveEffectiveUiTerms()` の `config.json` 毎行読込を根絶 (`src/gui_dashboard.cpp:9207-9246, 10957-11487`)**:
   - `DashboardState` に `pc::FileStamp uiTermsConfigStamp;` と `pc::UiTerms cachedEffectiveUiTerms;` を追加。
   - `RefreshUiTermsCacheIfChanged(st)` を `DashboardDataFetchThread` または `RefreshTaskQueueData` の**ループ外で 1 回だけ**実行（`GetFileStampWide(config.json)` が変化したときのみ `LoadAppConfig()` から更新）。
   - `LiveEffectiveUiTerms(st)` はキャッシュ済み `st->cachedEffectiveUiTerms` を O(1) で返すだけにし、ディスク I/O を完全に削除する（1 更新あたり 1,500〜2,500 回の `CreateFileW`+`json::parse` → **0〜1 回**）。
2. **Monitor ペイン (`LlmStreamWndProc`) の UI スレッド I/O 廃止＆`LVS_OWNERDATA` 化 (`src/gui_dashboard.cpp:14699-14709, 15870-16556`)**:
   - `LlmStreamDlgState` に `(eventsPath, pc::FileStamp)` キャッシュを持たせ、ファイル未変更時（およびプロセス終了・安定後）は `ReadHanchoEventsFile` の再読込・再パースをスキップする。
   - 終了済みプロセスのモニター中はタイマー間隔を停止（または大幅延長）し、実行中も IPC／ファイル読込をバックグラウンドスレッド（または `DashboardDataFetchThread` の選択中対象フェッチ）へ移管して UI スレッドへ `PostMessageW` で渡す。
   - `ds->hwndList` (`L16420`) に `LVS_OWNERDATA` を付与し、`ListView_DeleteAllItems` + 全件 `InsertItem` (`L16093-16127, 16210-16236`) を仮想リスト (`LVN_GETDISPINFOW` + `ListView_SetItemCountEx`) へ置換する。
   - `TTM_UPDATETIPTEXT` (`L16533-16550`) はテキストが前回値と変わったときのみ送信する。
3. **`DashboardDataFetchThread` & `TIMER_REFRESH_ID` の無駄排除 (`src/gui_dashboard.cpp:2834-3445, 10763, 12083-12116, 28289`)**:
   - `IpcPersistentClient` (`PF-09`) を `DashboardDataFetchThread` で再利用し、毎秒 6〜9 回の Pipe 生成破棄を 0 にする。
   - アイドル判定を修正：`!lastWasLive && !lastProcLive` のときはウインドウ表示中でもバックオフ間隔（例: `idleMs` または 2〜3s）でポーリングし、ユーザー操作や変更通知時に即時起床。
   - `taskqueue_changes` レスポンスに含まれる `tasks` / `directions` 差分を活用し、変更がないときの毎秒 `task_list` / `direction_list` 重複 IPC を削除する（`removed` 検知が必要なときのみ `since_version` 付き取得）。
   - `snapshot.tasks` / `snapshot.directions` を `std::shared_ptr<const std::vector<nlohmann::json>>` 化し、`RefreshTaskQueueData` (`L10763`) の `*preConsumed` も値コピーではなく `const` 参照／`std::move` に変更。
   - `memory_storage_stats` (`L3181`): トレイ非表示＆アイドル時はスキップし、取得時も前回 `StorageStats` と同値なら `memoryUpdated = false` にして 10 秒毎の無条件 UI 起床を止める。
   - H-2 ループ (`L3366-3423`): `!jobsChanged && !isLive && workerSettleUntil.empty()` なら即スキップ。
   - 7d/30d モードの `ReadDailyUsageSummary` (`L3242`): `PF-08` のキャッシュ＋最小間隔 15〜30s とする。
   - `TIMER_REFRESH_ID` (`L28289`) から `WakeDashboardDataFetch(st)` の二重トリガを除去。
4. **残存 GUI 負荷の解消**:
   - **`SaveShellConfig` (`L17496-17665`)**: シャットダウン以外の全呼び出し（`L17071, 28716` 等）を `ScheduleSaveShellConfig`（500ms デバウンス）へ統一し、`config_set` IPC が成功した場合はローカルでの冗長な直接ファイル書込を省略する（二重書込＋二重 fsync 解消）。
   - **`UsagePanelWndProc` (`L24829, 24854`)**: 1 秒毎の無条件 `InvalidateRect` タイマーを廃止し、Usage スナップショット更新時・サイズ変更時・ホバー操作時のみ再描画する。
   - **`StartCoreWatchdogTick` (`L1952-2015, 28286`)**: 15 秒毎の `std::thread` 新規生成を廃止し、`DashboardDataFetchThread` の最終成功時刻が 15 秒以上古い場合のみ死活チェックする。
   - **`BtDebugWndProc` (`L14121-14130`)**: `BtDebugReload` を非同期フェッチ化。
   - **`LoadMemoryNoteAuthors` (`L7770-7813`)**: `FileStamp` キャッシュを追加し、メモリタブ更新毎の `notes.jsonl` / `knowledge.jsonl` 全文再パースを廃止。

#### 完了条件・検証
- `HANCHO_PERF_OUT` で 500 行表示時の `RefreshTaskQueueData` が **< 3 ms**（UI スレッド上の `config.json` 読込 0 回）であること。
- ダッシュボード表示中・完全アイドル時の CPU 使用率が **< 0.3%**、10 秒間の UI スレッド起床・再描画がほぼゼロであること。
- `gui_platform_smoke` および Release ビルドが通ること。

---

### PF-11: Web UI (`app.js`) の `document.hidden` 停止・差分ポーリング・3 重 `innerHTML` 統合

- **優先度**: P1 / **見積**: 60 min / **依存**: `PF-09`
- **Authorised edits**: `src/webui/app.js`, `src/webui_assets.cpp`
- **対応レビュー項目**: LD-04（旧 M-6 含む）

#### 具体的変更内容
1. **バックグラウンドタブ時の完全一時停止 (`src/webui/app.js:705-717, 915-922`)**:
   - `document.addEventListener('visibilitychange', ...)` を導入し、`document.hidden === true` の間は `refreshTimer` と `procLogsInterval` を停止、可視復帰時に 1 回だけ即時更新して再開する。
   - `procLogsInterval` (`L917`): 対象プロセスの状態が終端（`exited`/`killed`/`failed`/`succeeded` 等）になった時点で `clearInterval` して自動停止する。
2. **差分ポーリング化＆不要 3s リクエストの削減 (`src/webui/app.js:538-571`)**:
   - `config_get` を 3s 毎のポーリングから外し、WebSocket 接続初回と設定保存後のみ取得する。
   - `taskqueue` タブは `taskqueue_changes`（`since`, `virtual_since`）・`task_list`（`since_version`）・`direction_list`（`since_version`）の差分取得へ移行（未変更応答ならクライアント側状態を触らない）。
   - `monitor` タブの `get_usage_daily` は 3s 毎ではなく 30s 毎（または期間切替時）にスロットル。
   - `memory` タブの `memory_storage_stats` は 15〜30s 毎にスロットル。
3. **`renderTaskQueueTable()` の 1 フレーム集約＋差分スキップ＋完了件数上限 (`src/webui/app.js:295-470, 1190-1460`)**:
   - `taskqueue_list` / `task_list` / `direction_list` 応答で個別に 3 回呼んでいた `renderTaskQueueTable()` を `scheduleRenderTaskQueue()`（`requestAnimationFrame` デバウンス）に統合し、1 サイクル最大 1 回にする。
   - データリビジョン＋展開状態＋検索クエリ＋フィルタの署名文字列が前回と一致する場合は早期 return して `innerHTML` 置換をスキップする。
   - 完了済みタスク／ジョブの表示件数上限（既定 30 件 + 「さらに 20 件表示」ボタン）を導入。
   - 行・ボタンごとの大量 `addEventListener` を廃止し、`elTqTbody` へのイベント委譲（1 リスナー）へ統一。
4. **`src/webui_assets.cpp` の再生成**:
   - リポジトリの埋め込み手順に従って `src/webui_assets.cpp` を更新し、`webui_smoke` / `webui_config_smoke` で整合を検証。

#### 完了条件・検証
- 非表示タブで WebSocket トラフィックが 0 になること。
- アイドル時に `renderTaskQueueTable()` の DOM 書換回数が 0 回/3秒になること。
- `webui_smoke`, `webui_config_smoke` 全パス。

---

### PF-12: 周辺クライアント／サーバのアイドル負荷削減

- **優先度**: P1 / **見積**: 90 min / **依存**: `PF-01`
- **Authorised edits**: `src/gui_ipmsg.cpp`, `src/ipmsg.cpp`, `src/ipmsg_handler.cpp`, `src/term_client.cpp`, `src/term_server.cpp`, `src/win_console_server/wcs_server.cpp`, `src/cli_top.h`
- **対応レビュー項目**: LD-05, IO-12

#### 具体的変更内容
1. **`src/gui_ipmsg.cpp` (`L2185, 2606-2645, 2859`)**:
   - `DoApplySettings` (`L2185`) と `IDC_SET_ENABLED` (`L2859`) で `TIMER_POLL` を 300ms に上書きしているバグを修正し、ワンショット用 `TIMER_RELOAD`（発火時に `KillTimer`）へ分離する。
   - 最小化中 (`IsIconic(hwnd)`) は `PollStatus` をスキップ（または 10s に延長）。
   - `UpdateTitle` / `UpdatePeerCount` / `SetWindowTextW(st->composeHint, ...)` は文字列変化時のみ呼ぶ。
   - 5s 毎の `ApplyDialogTheme` は `PF-01` でキャッシュ済みの `GetDashboardPalette()` を使う。
2. **`src/ipmsg.cpp` & `src/ipmsg_handler.cpp`**:
   - `IpmsgHandler::ThreadLoop` (`src/ipmsg_handler.cpp:311, 668-690`): `cfg.enabled == false` ならスレッドを起動しない。起動中も `tracked_.empty()` なら `cv_.wait(lock, ...)` で無期限待機し、`tracked_` 非空時のみ 1000ms 待機（400ms 永久起床を廃止）。
   - `IpmsgNode::UdpLoop` (`src/ipmsg.cpp:1035-1097`): `Maintenance()` の次回実行時刻（未達リトライ・期限切れ・ダーティ保存）を計算し、予定が無ければ `WaitSock` タイムアウトを 2000〜5000ms に延長してアイドル時の毎秒 3.3 回ロック＋全マップ走査を削減。
   - `IpmsgNode::SaveLocked` (`L750-760`): `WriteFileAtomicWide(..., /*durable=*/false)` を使用し、連続変更は最小 1〜2 秒デバウンス。
   - `IpmsgNode::Log` (`L2017-2110`): 新しい日付ファイルから逆順に走査し、`limit` 件到達時点で古い日次ファイルの読込を打ち切る。
3. **`src/term_client.cpp` (`L898-1010, 1652-1699, 2521-2535`)**:
   - `AutoAttachLocalJobs` / `QuerySessions` の 2s 毎新規 TCP 接続＋UI スレッド最大 3s ブロックを廃止：専用バックグラウンドスレッドで 1 本の永続制御接続を保持（切断時のみバックオフ再接続）するか、最小化時は停止して結果を `PostMessageW` で UI へ通知。
   - `UpdateStatus(st)` (`L2521`) はステータス文字列変化時のみ `SB_SETTEXTW` を送る。
4. **`src/term_server.cpp` & `src/win_console_server/wcs_server.cpp`**:
   - `kPollTimeoutMs = 200` の `SO_RCVTIMEO` ループ（毎秒 5 回 `WSAETIMEDOUT` → `GetSnapshot`/`GetSession` ロック取得）を、`WSAEventSelect` + `WSAWaitForMultipleEvents`（ソケットイベント + セッション終了／停止イベント）へ変更し、通信も終了も無い間の起床を 0 にする。
5. **`src/cli_top.h` (`L434-461, 863-868, 1780-1908`)**:
   - `RenderScreen` (`L863`) の毎フレーム `config.json` 読込を `LoadAppConfig()` キャッシュへ変更。
   - `PollKey` (`L438-461`) の `SleepMs(25)` + `_kbhit()`（40 回/秒）を `WaitForSingleObject(GetStdHandle(STD_INPUT_HANDLE), timeoutMs)` + `PeekConsoleInputW` へ置換し、キー入力なし時の起床を 0 にする。
   - `fetchState` (`L1780-1908`): `IpcPersistentClient` 再利用、`list`/`taskqueue_changes`/`task_list`/`direction_list` の差分カーソル利用、`remote_processes`/`remote_taskqueues`/`memory_storage_stats` の 5〜10s スロットルを導入。

#### 完了条件・検証
- `hancho-cli top` アイドル時の CPU 消費・コンテキストスイッチが大幅に減少すること。
- `gui_ipmsg` で設定保存後も `TIMER_POLL` が 1000ms のまま維持されること。
- `cli_top_smoke`, `term_server_smoke`, `win_console_server_test` 全パス。

---

### PF-13: 性能回帰テスト・I/O カウンタ・大規模データ検証テストの整備

- **優先度**: P1 / **見積**: 60 min / **依存**: `PF-01`..`PF-12`
- **Authorised edits**: `tests/taskqueue_smoke.cpp`, `tests/bt_ipc_smoke.cpp`, `tests/triage_smoke.cpp`, `tests/memory_search_smoke.cpp`, `tests/llm_stream_smoke.cpp`, `tests/win_console_server_test.cpp`
- **対応レビュー項目**: 全項目（回帰防止）

#### 追加すべきテストケース
1. **`tests/taskqueue_smoke.cpp`**:
   - `CachedJsonFile` / `engine_health::Load` / `permit::Load` / `llm::Load` が未変更時キャッシュヒットし、外部書換で即更新されること。
   - 複数キュー存在時に 1 ジョブ遷移で他キューファイルが書き換えられないこと（mtime 不変検証）。
   - `JobToJson` がエンジン障害中でもキャッシュを有効利用し、完了済みジョブに `hold_reason` を付けないこと。
   - `DirectionStore` / `TaskStore` 自前書込後に外部変更なしリロードが走らないこと。
2. **`tests/bt_ipc_smoke.cpp`**:
   - BT 0 件のアイドル状態で `taskqueue_changes` 2 回目以降 `TryFastUnchangedVirtual` fast-path が成立すること。
   - `IsHighFreqPollingAction` 対象（`get_usage_history`, `get_usage_daily`, `config_get` 等）が監査ログを肥大化させないこと。
   - 完了済み BT のみ存在時に `TimerLoop` が不要なディスク読込を繰り返さないこと。
3. **`tests/triage_smoke.cpp`**:
   - 変更なし連続 `Refresh()` で `storeRev_` が増加せず `cards.json` の mtime が変わらないこと（`resource_wait` カード存在時含む）。
   - 100 カード・200 ジョブでの `Refresh()` 所要時間上限アサート。
4. **`tests/memory_search_smoke.cpp`**:
   - 2,000 文書インデックスに対する BM25 検索の結果一致（従来スコアと等価）と所要時間上限アサート（例: < 50ms）。
   - 連続 `SearchJson` / `StatsJson` で `index.json` 再読込が走らないこと。
5. **`tests/llm_stream_smoke.cpp`**:
   - 複数月ダミー `usage/daily/*.jsonl` で期間外月ファイルがスキップされ、連続 `QueryUsageStats` が高速かつ一致結果を返すこと。
   - 3 MiB 連続出力時の `ProcessManager` バッファリング正常性・高速性。
6. **`tests/win_console_server_test.cpp`**:
   - `PtySessionManager` へ上限（テスト用に小上限または 32 MiB 超過相当）を超える大量出力を投入しても欠損なく末尾履歴が保持され高速完了すること。

#### 完了条件・検証
- 追加した全テストが Debug / Release 双方で安定パスすること。

---

### PF-14: Release 一括ビルド・全スモークテスト・アイドル／高負荷プロファイル検証

- **優先度**: P1 / **見積**: 40 min / **依存**: `PF-01`..`PF-13`
- **Authorised edits**: なし（ビルド・テスト・計測のみ）

#### 検証チェックリスト
1. **Release 一括ビルド＆全 ctest 実行**（`cmake --build build --config Release` & `ctest --test-dir build -C Release --output-on-failure`）。
2. **アイドル時システム負荷計測**（専用一時データディレクトリで Core + Dashboard を起動し 60 秒間計測。既存稼働中の Hancho インスタンスには触れないこと）:
   - `HANCHO_PERF_OUT` / `HANCHO_IPC_TRAFFIC_LOG` / Process Monitor（または `GetProcessIoCounters` / `TotalProcessorTime`）で以下を確認：

| 指標 | 改修前（実測・推定） | 合格目標値 |
|---|---|---|
| Core アイドル時ディスク Read 回数（60秒間） | 1,000+ 回（`config`/`health`/`permits`/`triage`） | **< 5 回**（ほぼ 0） |
| Core アイドル時ディスク Write 回数（60秒間） | 12〜60+ 回（`cards.json`・監査ログ） | **0 回** |
| Core アイドル時 CPU 使用率 | 1〜5%（履歴 BT/失敗ログ増加で悪化） | **< 0.1%** |
| Dashboard 500行更新時 `RefreshTaskQueueData` (P99) | 数十〜数百 ms（`config.json` 2,000回読込） | **< 3 ms** |
| Dashboard 表示中アイドル CPU 使用率 | 1〜3%（1s×6–9 Pipe・1s Usage 再描画） | **< 0.3%** |
| Memory 5,000文書 BM25 検索 (P99) | 数百 ms〜数秒（$O(T \cdot D^2)$ + 全読込） | **< 10 ms** |
| Usage 30日集計クエリ（キャッシュ後） | 数十〜数百 ms（全月 JSONL パース） | **< 1 ms** |
| `PtySessionManager` 10 MB/s 連続出力時 CPU | 100% 張り付き（32 MiB `memmove`） | **< 5%** |
| `IpcServer` 負荷スパイク後スレッド数 | 単調増加（ハンドルリーク） | **8（固定プール値へ復帰）** |
