# 2026-12-25 パフォーマンス観点コードレビュー（`cb6c9bc`〜`41b92d4` 修正後監査）

- **対象リビジョン**: `HEAD` = `41b92d4`（`cb6c9bc`, `a9bc619`, `41b92d4` で反映された `PF-01`〜`PF-13`、`UH-01`、`TD-01`、`task_36` 修正一式および現行コードベース全体）
- **基準ドキュメント**: `doc/20261223-neon-review-2.md`、`doc/20261224-neon-review.md`、`doc/20261224-usage-bug.md`
- **レビュー観点**: 繰り返しファイル I/O、同一データ再スキャン・計算量 ($O(N^2)$ / $O(C^3)$)、アイドル時 CPU・タイマー・IPC 負荷、ロック競合（mutex 内 I/O・外部起動）、メモリ／ハンドルリーク、キャッシュ整合性、新規リグレッション、回帰テストの有効性

---

## 1. エグゼクティブサマリー

`PF-01`〜`PF-03`・`PF-05`・`PF-07`〜`PF-13`・`UH-01` および `task_36`（`GUI-01`/`GUI-02`/`NET-01`/`TERM-01`/`CLI-01`/`WEBUI-01`/`IPMSG-01`）の大部分は適切に実装されており、BM25 改善、WCSP 32 MiB `memmove` 解消、`LiveEffectiveUiTerms` キャッシュ、`UsagePanel` タイマー廃止、WebUI TaskQueue タブ最適化、`WinConsoleServer` パイプライン修正、24h 使用量グラフ 5 倍重複バグ修正（`UH-01`）などは確実に効果が出ています。

一方で、**直ちに修正すべき P0（クリティカル）5 件**、および **P1（高優先度）18 件・P2（中〜軽微）14 件** が判明しました。

> **最重要の気づき（`PF-04`・`PF-06` の丸ごと未反映）**  
> `task_28` 上では `PF-04`（`dir_155`）・`PF-06`（`dir_163`）が `succeeded` 扱いになっていますが、実際には **`direction_store.cpp` / `task_store.cpp` / `routine.cpp` / `translation_store.cpp` / `card_markdown.cpp` / `triage_manager.cpp` / `triage.cpp` に PF-04・PF-06 の変更が一切入っていません**（12/24 05:00 台の `opencode` レート制限時に `gate` が `continue` を返し、未変更コードでビルド・テストが通って疑似成功したため）。

### カード別 実装・性能スコアカード

| カード / 領域 | 状態 | 概要 |
|---|---|---|
| **PF-01** (`common.{h,cpp}`, `gui_theme.cpp`) | 実装済（P1/P2 課題あり） | `FileStamp` / `CachedJsonFile` / `durable=false` / `BufferedLogAppender` / `ReadFileTailLinesWide` 反映済。`WriteAuditLog` の別プロセスローテーション追従漏れ、`CachedJsonFile` の同一 15.6ms ティック同サイズ書換、`HasCustomDataDirectory` 非キャッシュが残存。 |
| **PF-02** (`engine_health`, `llm_config`, `permit_config`, `remote_hosts`) | **検証 OK** | 4 モジュールとも `CachedJsonFile<T>`＋保存時 `Update()` 済。軽微な重複キャッシュ／値コピーのみ（P2）。 |
| **PF-03** (`taskqueue.{h,cpp}`) | 実装済（P1/P2 課題あり） | スケジューラ I/O 嵐解消・ダーティキュー限定保存・イベント `BufferedLogAppender`・deadline 待機は反映済。`TaskSummaryJsonCachedLocked` の不整合、ロック内 RPC、`LoadTimingThresholds` 非キャッシュが残存。 |
| **PF-04** (`direction_store`, `task_store`, `routine`, `translation_store`, `card_markdown`, `taskqueue` $O(N^2)$) | **未実装（P0/P1）** | `TranslationStore` 毎秒 `config.json` ポーリング、`DirectionStore`/`TaskStore` 自己通知スキャン嵐・非キャッシュ設定読込、`RoutineManager` 毎回全ファイル SHA-256、`TaskQueueManager` の残存 $O(N^2)$ がそのまま残存。 |
| **PF-05** (`bt_manager*`, `behavior_tree*.cpp`) | 大半実装済（P1/P2 課題あり） | アイドル `TimerLoop` 停止・イベント一括追記・`GetRemainingInfo` キャッシュ等は反映済。`BtManager::mutex_` 内での同期 `ProbeUncached`（最大 60 秒フリーズ）、`BuildCardBtDefinition` 非キャッシュ設定読込が残存。 |
| **PF-06** (`triage_manager*`, `triage.cpp`) | **未実装（P0）** | `Refresh()` のリビジョン早期終了なし、全 BT の毎秒 JSON 再シリアライズ、無制限ログ読込、`resource_wait` 毎秒 `cards.json` 書き換え、$O(C^3)$ ループが丸ごと残存。 |
| **PF-07** (`memory_search.cpp`, `memory_record.cpp`) | 大半実装済（P1 課題あり） | メモリ内インデックスキャッシュと term-at-a-time BM25 は良好。ただし `ReadFileUtf8Wide` 4 MiB 制限によるサイレントデータ欠損、毎書き込みでの全コーパス再構築、`cache.mu` 保持下での `SaveIndex` が残存。 |
| **PF-08** (`process_manager*`, `llm_stream*`, `pty_session_manager`) | 大半実装済（**P0/P1 あり**） | WCSP `deque` 化、2 MiB ヒステリシス、月別キャッシュは良好。一方 **`MonitorThreadFunc` 反転 CV ビジースピン（P0）**、`LlmStreamTracker` ハンドルリーク（2 本/プロセス）、ログプローブ無制限読込・マップ肥大、`WaitForOutput` ロック保持 I/O+regex、`process_manager_posix.cpp` 未移植が残存。 |
| **UH-01** (`llm_stream.cpp` 24h 多重計上) | **検証 OK**（軽微な P2） | `g_usageHistory.clear()`・パス追跡・冪等化ともに機能。ロック整合（`g_usageFileMutex`）と無効化時ハンドルクローズのみ軽微な改善余地。 |
| **PF-09** (`ipc_server*`, `ipc_client*`) | 大半実装済（**P0/P1 あり**） | `VirtualRowTracker`・動的ワーカーリーク・ローカルポーリング除外は解決。一方 **同期キープアライブパイプによる `IpcServer::Stop()` デッドロック（P0）**、ワーカープール枯渇リスク、キープアライブ経路での `msgpack+deflate` 圧縮喪失が発生。 |
| **PF-10 / GUI-01..04** (`gui_dashboard.cpp`, `gui_shell_config.h`) | 大半実装済（P1/P2 課題あり） | `LiveEffectiveUiTerms` キャッシュ・Monitor 仮想リスト・`UsagePanel`・`SaveShellConfig` 修正は良好。`TIMER_REFRESH_ID` の二重起床、`DashFlushTranslations` UI スレッド同期 IPC、最小化／トレイ収納中タイマー＆再構築、`triageResponse.value("cards")` の毎行ディープコピーが残存。 |
| **PF-11 / WEBUI-01** (`webui/app.js`, `webui_assets.cpp`) | TaskQueue タブ完了（P1 課題あり） | `webui_assets.cpp` は完全同期（0 差分）。TaskQueue タブは完璧だが、他タブ（`processes`/`monitor`/`diagnosis`/`memory`）が毎 3 秒全量取得＋DOM 全置換＋監査ログ追記のまま。 |
| **PF-12 / task_36** (周辺クライアント／サーバ) | 大半実装済（P1/P2 課題あり） | `WinConsoleServer`・`term_client`・`cli_top`・`ipmsg*`・`gui_ipmsg` の主要修正は反映済。`TermConnection::Run()` の 200 ms ポーリング（5 回/秒）が残存。 |
| **TD-01 / `41b92d4`** (`taskqueue.cpp`) | **P0 リグレッション** | `TaskWait` が `mutex_` 未取得のまま `BuildStateEvalIndexLocked()` を呼び出し（戻り値未使用）。 |
| **PF-13 / TEST-01** (`tests/*`) | 一部弱いアサーション（P1/P2） | WCSP パイプライン・`cli_top`・`gui_shell_config`・`UH-01`・3 MiB ヒステリシスは良好。`TimerLoop` テストの `Sleep(400)` (< 旧 500ms) やキャッシュヒット未検証が要強化。 |

---

## 2. P0 — 即時対応が必要なクリティカル問題（5 件）

### [PERF-P0-01] `TaskQueueManager::TaskWait` の無ロック `BuildStateEvalIndexLocked()` データ競合＆無駄な全ストアコピー（`41b92d4` リグレッション）
- **箇所**: `src/taskqueue.cpp:13874-13887` (`TaskQueueManager::TaskWait`)
- **原因**: コミット `41b92d4` で追加された `StateEvalIndex idx = BuildStateEvalIndexLocked();`（L13882）が、`std::unique_lock<std::mutex> lock(mutex_);`（L13886）の**前**に置かれており、しかも `idx` は関数内で一切参照されていない。
- **影響**: `SchedulerLoop` や他 IPC スレッドが `queues_` を更新中にロックなしで全キュー・全ジョブを走査するデータ競合（未定義動作／クラッシュ危険）＋ `task_wait` のたびに $O(J + D + T)$ の全ストアディープコピーが発生。さらに L13906 は `cv_.wait_for(lock, 100ms)` の固定 100ms ポーリングのまま。
- **修正**: L13882 の `StateEvalIndex idx = BuildStateEvalIndexLocked();` を即削除し、L13906 は残り時間までの `cv_.wait_for`（またはジョブ完了通知付き条件待機）へ変更する。

### [PERF-P0-02] `ProcessManager::MonitorThreadFunc` の反転 CV 述語による 100% CPU ビジースピン
- **箇所**: `src/process_manager.cpp:1318-1337` (`ProcessManager::MonitorThreadFunc`)
- **原因**:
  ```cpp
  monitorCv_.wait(lock, [this] { return stopMonitor_.load() || !activeProcessIds_.empty(); });
  ...
  if (copy.empty()) {
      std::unique_lock<std::mutex> lock(mutex_);
      monitorCv_.wait_for(lock, kPollInterval,
                          [this] { return stopMonitor_.load() || !activeProcessIds_.empty(); });
      continue;
  }
  ```
  `copy.empty()` に到達するのは、`!activeProcessIds_.empty()` が **true なのに `Running` 状態のプロセスが 0 件** のときだけ（例: `BatchThreadFunc` L1061-1105 や `TerminateJobInternal` L1135-1190 で `proc->state` を終了へ変えた後、`WriteDoneFile` / `WriteAuditLog` のディスク I/O 中に `NotifyProcessFinished` で `activeProcessIds_` から消すまでの間、または例外等で不整合が起きた場合）。この瞬間に `wait_for` の述語が即 `true` を返すため **0 ns で復帰し、`mutex_` を奪い合いながら 100% CPU でビジースピン**する。
- **影響**: プロセス終了・強制終了のたびにディスク I/O 中 100% CPU スパイクが発生。万一 `activeProcessIds_` がズレた場合はコア終了まで永久 100% CPU ロックアップ。
- **修正**: 最初のロック内で `activeProcessIds_` を `processes_`（`state == Running`）と整合させ、`copy.empty()` なら無条件に先頭の `monitorCv_.wait` へ戻るか、`wait_for` 述語を `[this] { return stopMonitor_.load(); }` にする。

### [PERF-P0-03] 同期 Named Pipe キープアライブによる `IpcServer::Stop()` シャットダウンデッドロック
- **箇所**: `src/ipc_server.cpp:760-764` (`Stop`), `L791-800` (`AcceptLoop`), `L921-922` (`HandleClient`)
- **原因**: `AcceptLoop` は `FILE_FLAG_OVERLAPPED` なしの同期パイプ（`PIPE_ACCESS_DUPLEX`）を生成している。一方 PF-09 で `HandleClient` がキープアライブ接続を維持し続け、ブロッキング `ReadFile(hPipe, ...)` で常時待機するようになった。Windows の同期ファイル／パイプハンドルはハンドル単位で I/O を直列化するため、`Stop()` が別スレッドから `DisconnectNamedPipe(hPipe)` を呼ぶと、**ワーカースレッドの `ReadFile` が終わるまで `DisconnectNamedPipe` 自体がブロックされ相互デッドロック**する。
- **影響**: ダッシュボード（`IpcPersistentClient`）や `hancho-cli top` が接続したまま `HanchoCore` を終了すると停止完了できず、10 秒後の強制 `TerminateProcess` フォールバックまでハングする。
- **修正**: `CreateNamedPipeW` に `FILE_FLAG_OVERLAPPED` を付与し、`HandleClient` の `ReadFile`/`WriteFile` をオーバーラップ I/O ＋ `{ioEvent, stopEvent_}` 待機（＋アイドルタイムアウト）に統一し、`Stop()` では `stopEvent_` シグナルと `CancelIoEx` で安全に解除する（`StartupIpcPipe` L1003-1055 と同方式）。

### [PERF-P0-04] `PF-06` 丸ごと未実装 — `TriageManager::Refresh()` の無条件実行・全 BT 再シリアライズ・無制限ログ読込・毎秒 `cards.json` 書き換え・$O(C^3)$
- **箇所**: `src/triage_manager.cpp:365-696, 842, 959, 978-987, 1580-1695`、`src/triage.cpp:93-155, 182-231, 378-406, 1136-1149, 1498-1511, 1580-1715, 1958-1993`、`src/bt_manager_api.cpp`
- **原因**: `PF-06` が一切適用されていない。
  1. `Loop()`（5 秒毎）および `List()`/`Get()` → `RefreshIfStale()`（1 秒毎）で変化ゼロでも `Refresh()` がフル実行され、`ReadConfig()` で毎回 `config.json` を生読込＆パース。
  2. 全 BT（完了済みの過去履歴含む）に対して `json::parse(btm_->Get(btId, false))` を毎 1〜5 秒実行（`ToStateJsonObject` → `dump` → `parse` の往復）。`BtManager::CollectTriageSnapshot()` 未実装。
  3. `triage.cpp:93` `ReadLines()` がファイルサイズ無制限でログ全文を読み、`TailOutput()` も `last_lines_file` より先に巨大 `log_file` 本体を読み込む。
  4. `holderRunningSec` / `runningSec` / `waitingSince.elapsedSec` の現在時刻差分を永続 JSON に書き込むため、`resource_wait` 等がある間は `store_ != before` が毎秒成立し、**1〜5 秒ごとに `cards.json` を全量書き換え＆`storeRev_` インクリメント（`listCache_` 無効化）**し続ける。
  5. `ConcurrencyAtFailure`（毎回 `istringstream`/`get_time`/`mktime`）、`SupersededJob` 線形走査、`MergeTriageCards` 線形走査、`TriageBranch` 全ジョブ走査、`UpdateOutcomesLocked` の $O(C^3)$ 固定点ループ、1 スロット `listCache_`、`instructionsCache_` の毎回 JSON 再パース、レガシー移行の毎回実行がすべて残存。
- **修正**: `doc/20261223-neon-review-2.md` PF-06 仕様をそのまま実装する（`lastTaskRev_` / `btm_->StateRevision()` / `ProcessManager::StateRevision()` / `config.json` `FileStamp` による O(1) 早期終了、`BtManager::CollectTriageSnapshot()`、`last_lines_file` 優先＋`ReadFileTailLinesWide`、動的経過秒数の永続化廃止、ハッシュインデックス化）。

### [PERF-P0-05] `PF-04` 丸ごと未実装 — `TranslationStore` 毎秒 `config.json` ポーリング、`DirectionStore`/`TaskStore` 自己通知スキャン嵐、`Routine`/`TaskQueue` 残存 $O(N^2)$
- **箇所**:
  - `src/translation_store.cpp:265-296, 403-407, 474-495, 696-729`
  - `src/direction_store.cpp:42-53, 190-270, 481-593`
  - `src/task_store.cpp:46-57, 192-272, 476-615`
  - `src/routine.cpp:76-89, 259, 614`
  - `src/card_markdown.cpp:515-530, 661-880`
  - `src/taskqueue.cpp:3161-3252, 4895-4932, 6106, 7711, 8265-8268, 8334-8390, 10396-10404, 12281-12289, 13301-13339, 14451-14824`
- **原因**: `PF-04` が一切適用されていない（`taskqueue.cpp` に `TD-01` 由来の部分的な `StateEvalIndex` が入ったのみ）。
  - `TranslationStore::WorkerLoop()` は `translate_mode == "off"` かつキュー空でも **毎秒 1 回起床して `config.json` を生読込＆パース**し続ける。
  - `DirectionStore` / `TaskStore` は自己書き込み後に `changeHandle_` をドレインしないため、保存直後に毎回 `FindFirstFileExW` 全件走査が発生。さらに `ActiveDirectionIdPrefix` / `ActiveTaskIdPrefix` が毎回 `config.json` をキャッシュなしで読み込み、`TaskStore::ReadLog` は `.log.jsonl` 全行をパースして末尾だけ残す。
  - `TaskQueueManager` に `isNeverRunnable` 非メモ化（DAG で指数時間）、`ResourceWaitLocked` $O(P^2)$＋毎回 `engine_health::Load()`、`ListedJob` 値コピー、`ReevaluateDependents` の全再評価、`TaskQueueGraph` $O(N^2)$、`OnProcessFinished` 全ジョブ線形探索、`TaskOpenWhyIndexedLocked` 内部の未インデックス走査が残存。
  - `RoutineManager::BuildInputsSnapshot` が毎回全入力ファイルの SHA-256 を再計算。`card_markdown.cpp` が N+1 回翻訳 IPC。
- **修正**: `doc/20261223-neon-review-2.md` PF-04 仕様を実装する（加えて `TaskOpenWhyIndexedLocked`・`StatusDigest`・`CardList`・`GetAutoRunReadyCards`・`DirectionCloseMany` も `StateEvalIndex` 経由へ統一）。

---

## 3. P1 — 高優先度の性能バグ・リーク・ロック競合・リグレッション（18 件）

### 3.1 IPC・通信・ターミナルサーバ

| ID | 箇所 | 問題と影響 | 修正方針 |
|---|---|---|---|
| **PERF-P1-01** | `src/ipc_server.cpp:817-953` | **キープアライブ接続が固定ワーカープール（8 スレッド）を永久占有**。アイドル状態の `IpcPersistentClient`（GUI の各スレッド等）が 8 本接続すると固定プールが枯渇し、以降のリクエスト毎に動的スレッドを生成。64 本に達すると全 IPC が永久詰まり。 | P0-03 のオーバーラップ化と併せ、アイドル読込タイムアウト（90〜120 秒）で休止パイプを切断（クライアント自動再接続）、または IOCP / 専用待機スレッドでアイドル接続を多重化。 |
| **PERF-P1-02** | `src/ipc_client.cpp:780-782, 845-850` | **`IpcPersistentClient` が `msgpack`＋`deflate` 圧縮ヘッダを付与しない**（`SendIpcRequestOnPipe` L477-483 との差分）。ダッシュボードの全定期 IPC（`list`, `taskqueue_changes`, `get_usage_history` 等）が非圧縮 JSON 転送へ退行。 | `SendOnPipeLocked` でも `"encoding":"msgpack","compression":"deflate"` を注入し、`HPC2` ヘッダ以外のみ末尾 `\r\n` をトリムする。 |
| **PERF-P1-03** | `src/term_server.cpp:42, 770-835` | **`TermConnection::Run()` が 200 ms ポーリングのまま**（`WcsConnection::Run()` は `WSA_INFINITE` 化済）。接続中ターミナルごとに毎秒 5 回起床し `ProcessManager::GetSnapshot()` のロック＋コピーを永続実行。 | `ProcessManager::AddTerminalSubscriber` に `onExit` コールバックを追加して `WSASetEvent(wakeEvent_)` を発火させ、`WSAWaitForMultipleEvents` を `WSA_INFINITE` に変更。 |

### 3.2 GUI ダッシュボード・WebUI

| ID | 箇所 | 問題と影響 | 修正方針 |
|---|---|---|---|
| **PERF-P1-04** | `src/gui_dashboard.cpp:10949-10951, 12286, 29009` | **`TIMER_REFRESH_ID` の二重起床が未解消**。`RefreshDashboardData(st, /*wakeFetch=*/false)` が `RefreshTaskQueueData(st, false)` をデフォルト `useCachedList=false` で呼ぶため、L10949 で結局 `WakeDashboardDataFetch(st)` が発火し、`wait_for` 周期と位相ズレして最大 2 倍のポーリング頻度になる。 | L12286 を `RefreshTaskQueueData(st, false, /*useCachedList=*/!wakeFetch)` に修正。 |
| **PERF-P1-05** | `src/gui_dashboard.cpp:1719-1790, 11697, 16233, 16248` | **`DashFlushTranslations` / `DashDisplayNow` が UI スレッドで同期 IPC**（5 秒タイムアウト・毎回新規 Named Pipe 開閉）を実行。未翻訳カード・ジョブ到着時や Monitor 選択時に UI がフリーズ。 | 翻訳ミスをキューに積み、`DashboardDataFetchThread` 側で非同期に `translate_get` を取得してスナップショットで返す。 |
| **PERF-P1-06** | `src/gui_dashboard.cpp:2847-3400, 18152-18181, 28996-28998, 29089-29106` | **最小化／トレイ収納中の無駄な起床と再構築**: (1) `TIMER_CLOCK_ID`（1 秒毎）が非表示時も毎秒 `SetWindowTextW`＋`InvalidateRect` を実行、(2) `WM_PC_DASH_SNAPSHOT` が `!windowVisible` でも `RefreshTaskQueueData`・`RefreshKpiStrip` を実行、(3) `DashboardDataFetchThread` が非表示＋ジョブ稼働中も `usage` と H-2 ディスク走査を継続。 | 非表示時は `TIMER_CLOCK_ID` を停止（または早期 return）、`WM_PC_DASH_SNAPSHOT` では dirty フラグのみ立てて復帰時に 1 回再描画、`usage` / H-2 走査も `windowVisible` でゲート。 |
| **PERF-P1-07** | `src/gui_dashboard.cpp:3662, 11022-11044, 11505`, `src/task_lineage_view.h:762, 1085, 1134, 2108, 2152` | **タスクリスト再構築ごとの過剰な `nlohmann::json` ディープコピー**: (1) L11505 `st->triageResponse.value("cards", ...)` が **値返し** のためトリアージ対象ジョブ行ごとに全カード配列（最大 200 件）を丸ごとディープコピー、(2) 1 回の再構築で各ジョブ JSON を 4〜5 回ディープコピー、(3) L3662 `st->fetchedSnapshot = snapshot;` が `std::move` 未使用。 | `cardsPtr`（または `id -> const json*` マップ）をループ外へ巻き上げ、`TaskDisplayRow::jobJson` を `shared_ptr<const json>` / ポインタ化、`FilterTaskDisplayRows` と L3662 に `std::move` を適用。 |
| **PERF-P1-08** | `src/webui/app.js:354-368, 684-712, 1014-1091, 2136-2263, 2334-2437, 2460-2532`, `src/ipc_server.cpp:2239-2263` | **WebUI の非 TaskQueue タブで毎 3 秒の全量取得・DOM 全置換・監査ログ肥大化が残存**。`processes`（`since_revision` なし＋非表示の Monitor プルダウンまで毎 3 秒書換）、`memory`（毎 3 秒 `memory_search`）、`diagnosis`（毎 3 秒＋`checkFailuresFromJobs` の重複 `taskqueue_diagnose`）、`monitor`（終了済でも毎 3 秒取得＆再描画）。さらに `memory_search` / `taskqueue_diagnose` が `IsHighFreqPollingAction` 対象外で 3 秒ごとに監査ログへディスク追記。 | `list` の `since_revision` 対応、各タブへの軽量署名 diff-gate＋イベント委譲、`memory_search` のアイドル抑止、`checkFailuresFromJobs` 重複送信除去、`IsHighFreqPollingAction` へ `memory_search` / `taskqueue_diagnose` 追加。 |

### 3.3 ProcessManager・LLM Stream・Memory・Usage

| ID | 箇所 | 問題と影響 | 修正方針 |
|---|---|---|---|
| **PERF-P1-09** | `src/llm_stream.h:428-430`, `src/llm_stream.cpp:2585-2593`, `src/process_manager.cpp:757` | **`LlmStreamTracker` の OS ファイルハンドルリーク（完了プロセス毎に 2 本）**。`ReaderThreadFunc` 終了時に `proc->logAppender.Close()` は呼ぶが、`streamAppender_`・`eventsAppender_` を閉じる手段がなく、`ClearFinished()` まで永久に開いたまま（500 ジョブで 1,000 ハンドル滞留）。 | `LlmStreamTracker::CloseLogs()` を追加し、`ReaderThreadFunc` / `TerminateJobInternal` / `EventPipeThreadFunc` の終了時に確実にクローズする。 |
| **PERF-P1-10** | `src/llm_stream.cpp:1330-1391, 1456-1534` | **`ReadAgyModelFromTranscript` / `ReadOpenCodeModelFromLog` の無制限全量読込（退行）＋マップ無制限肥大**。4 MiB 上限の `ReadFileUtf8Wide` から無制限 `istreambuf_iterator` 全量読込へ置き換わっており（100 MB の `opencode.log` 初回読込で約 200 MB 確保＋`cacheMutex` 保持のまま数秒停止）、`ReadAgyModelFromTranscript` の `caches` マップも上限・破棄なし。 | 初回読込は `max(0, size - 4 MiB)` へシーク＋64 KiB `f.read()`、`cache.pending` に 1 MiB 上限、`caches` に LRU 64 件上限を設ける。 |
| **PERF-P1-11** | `src/memory_record.cpp:181-202, 404, 459`, `src/common.cpp:1360` | **`ReadFileUtf8Wide` の 4 MiB 末尾切り捨てによるサイレントデータ欠損・重複判定漏れ**。`ForEachEventsLine`・`ReloadRecordIdCacheLocked`・`LoadExistingRecords` が 4 MiB 上限の `ReadFileUtf8Wide` を使っており、`.events.jsonl` や月次 `YYYY-MM.jsonl` が 4 MiB を超えると先頭レコードのツール履歴・トークン・ID が欠落し、`RebuildRunRecordsJson` 実行時に過去レコードが**永久消失**する。 | 3 箇所すべてを `std::ifstream`＋`std::getline`（1 行上限付き）のストリーミング読込へ変更する。 |
| **PERF-P1-12** | `src/memory_search.cpp:824-948, 1199-1255, 2408-2700` | **`Memory` インデックスが L1/L2/L3 書き込み毎に全コーパス再構築＋`cache.mu` 保持下で `SaveIndex`**。(1) ノート 5 件投稿で 5 回全件再読込・再トークナイズ、(2) `SaveIndex`（JSON ダンプ＋書込）が `cache.mu` 内、`GetOrBuildIndex` と `BuildIndex` で `ListSources`/`SignatureOf` を 2 重実行、(3) `SaveIndex` 失敗で `indexFileExists==false` のままだと以後毎回キャッシュ全ミス。 | `sources`/`sig` を引数渡し、`dirtyOnDisk` 管理で `SaveIndex` を `cache.mu` 外へ移動、追記時の差分インデックス更新（incremental add）を導入。 |
| **PERF-P1-13** | `src/llm_stream.cpp:104-111, 364-417, 1264-1324` | **`ReadUsageHistoryFile` キャッシュの無制限成長・同サイズ以上書換の未検知・`PruneUsageHistory` の無駄なキャッシュ破棄**。(1) `g_historyFileCache.points` に上限なし、(2) `stamp.sizeBytes < cache.consumedOffset` のみリセット判定するため同サイズ以上の外部書き換えを検知できず陳腐化、(3) `PruneUsageHistory` が `if (changed)` の**前**に毎回 appender クローズ＆キャッシュ全破棄を実行。 | appender クローズとキャッシュ破棄を `if (changed)` 内へ移動、先頭フィンガープリント／書換検知の追加、`points` の 30 日上限トリム。 |
| **PERF-P1-14** | `src/process_manager.cpp:2158-2315` | **`ProcessManager::WaitForOutput` が `proc->outputMutex` を保持したまま最大 4 MiB ディスク読込＋`std::regex_search` を実行**し、パイプ読取・スナップショットを全停止させる。さらに `stopMonitor_` で起床してもループ内で `stopMonitor_` をチェックしないため `maxWaitMs == 0` 時にシャットダウン中無限スピン。 | `stopMonitor_` チェックをループに追加し、`outputMutex` 内では差分スライスのコピーのみ行い、`ReadFileUtf8Wide` と `regex_search` はロック外で実行。 |
| **PERF-P1-15** | `src/process_manager.cpp:483-647` | **`ProcessManager::StartProcess` がグローバル `mutex_` 保持下で `DeleteFileW`・アダプタ `CreateProcessW`・ログ追記・監査ログを実行**。プロセス起動のたびに全 `GetAllSnapshots` / IPC `list` が停止。 | `mutex_` は ID 採番とマップ登録時のみ短時間取得し、ファイル I/O と `LlmStreamTracker::Init` はロック外へ移動。 |
| **PERF-P1-16** | `src/process_manager_posix.cpp:365-406, 424-525, 820-1010, 1196-1240` | **POSIX 実装への PF-08 未移植＋ヘッダ宣言メソッド欠落（リンクエラー）**。`WaitForReaderFinished` / `NotifyStateCv` 未定義、`MonitorThreadFunc` 毎 200ms `SleepMs`、4 KiB 毎 open/close ＆毎回 2 MiB `erase`、`WaitForOutput` 25ms ポーリング＆全量再スキャンが残存。 | Win32 版 PF-08 の実装を `process_manager_posix.cpp` へ水平展開。 |

### 3.4 Core ロック競合・キャッシュ不整合・テストの穴

| ID | 箇所 | 問題と影響 | 修正方針 |
|---|---|---|---|
| **PERF-P1-17** | `src/behavior_tree_exec.cpp:582-620`, `src/taskqueue.cpp:4367-4376, 9607-9656, 9929`, `src/common.cpp:1441-1474`, `src/bt_manager_api.cpp:1330-1336`, `src/taskqueue.cpp:3933-3968` | **Core 層のロック競合・キャッシュ不整合群**: (1) `BtManager::mutex_` 保持下で `ProbeUncached`（最大 60 秒子プロセス実行）を同期呼び出しし全 BT IPC を凍結、(2) `TaskSummaryJsonCachedLocked` が `currentRev_` のみキーにしており `taskStore_`/`directionStore_` 更新で陳腐化、(3) `WriteAuditLog` の永続ハンドルが別プロセスによる 10 MB ローテーション後も旧 `.1` ファイルへ追記し続ける、(4) `BuildCardBtDefinition` が `config.json` 非キャッシュ読込、`LoadTimingThresholds` が 5 秒 TTL かつデータディレクトリ切替未対応、(5) `ProcessSchedulerTick` が `TaskQueueManager::mutex_` 保持下で `remoteStartCb_`（ネットワーク RPC）を実行。 | (1) `TickNode` 内での同期プローブを禁止し `waitingForEngine` → `TimerLoop` ロック外プローブへ一本化、(2) `TaskSummaryJsonCachedLocked` に `taskStore_.Version()` / `directionStore_.Version()` を含める、(3) 監査ログハンドルのファイル ID 検証、(4) 共有 `LoadConfigJson()` キャッシュ経由へ統一、(5) `remoteStartCb_` をロック外へ移動。 |
| **PERF-P1-18** | `tests/bt_ipc_smoke.cpp:1939-1976`, `tests/taskqueue_smoke.cpp:9195-9253`, `tests/memory_search_smoke.cpp:1049-1065` | **PF-13 回帰テストの検証不足（リグレッションを素通りする穴）**: (1) `TimerLoop` アイドルテストが `Sleep(400)` で旧 500 ms ポーリングより短く退行を検知できない、(2) `engine_health`/`permit`/`llm` の `Load()` テストが値の一致のみでキャッシュヒット（読込回数＝1）を未検証、(3) `memory_search_smoke` の `!indexRebuilt` はディスク `index.json` 再読込でも `false` のためインメモリキャッシュヒットを証明できていない。 | `Sleep(1100)` への延長、`CachedJsonFile` 読込回数カウンタ検証、検索 1 回目後に `index.json` を削除／破損させても 2 回目がヒットする検証を追加。 |

---

## 4. P2 — 中・軽微な改善点とキャッシュ整合性エッジケース（14 件）

| ID | 箇所 | 要約 |
|---|---|---|
| **PERF-P2-01** | `src/common.h:269-310` | `CachedJsonFile<T>` がミス時に `mutex_` 保持下でディスク読込・JSON パース、`entries_` 上限なし。また Windows 15.6ms ティック内の同サイズ `config_set` 書換で `FileStamp` 衝突し陳腐化する恐れ（`config_set` から共通 `config.json` キャッシュを直接無効化／更新すべき）。 |
| **PERF-P2-02** | `src/common.cpp:855-880, 1330-1370` | `ReadFileTailLinesWide` が `buffer.insert(0, chunk)`＋毎回全改行再カウント ($O(K^2)$)。`HasCustomDataDirectory` が毎回 `GetEnvironmentVariableW`＋`GetModuleFileNameW` を実行（世代キャッシュ化すべき）。 |
| **PERF-P2-03** | `src/engine_health.cpp:116, 216`, `src/ipc_server.cpp:5108-5113` | `config.json` 用 `CachedJsonFile` が `common.cpp` / `engine_health.cpp` / `taskqueue.cpp` / `ipc_server.cpp` に 4 重乱立。`engine_health::Load()` 系が毎回 `Store` マップを値コピー。 |
| **PERF-P2-04** | `src/taskqueue.cpp:4033`, `src/behavior_tree.cpp:307-327`, `src/behavior_tree_exec.cpp:109-117, 626-628`, `src/bt_manager_api.cpp:536-556` | `JobToJson` の `hasCountdown` がシリアライズ対象外の `retryAtMs` でキャッシュを迂回。`BehaviorTree::events_` にメモリ上限なし。`fileNewer` 付きツリーで `BtManager::mutex_` 下 `SleepMs(4)` 残存。`waitingForEngine` 中の 2 秒固定起床。`BtManager::Register` の 3 重パース。 |
| **PERF-P2-05** | `src/llm_stream.cpp:102, 150-198, 1194-1240` | `LoadUsageHistoryLocked` が `g_usageFileMutex` 未取得で読込。`SetUsageHistoryPersistence(false)` / `SetDailyUsagePersistence(false)` で appender 未クローズ。`RecordLlmUsagePoint` で毎イベント `EnsureDirectoryWide`＋2×`GetFileStampWide`、`g_dailyMonthCache` 上限なし。 |
| **PERF-P2-06** | `src/memory_record.cpp:399-449, 832-855`, `src/memory_search.cpp:589-600, 950-1046, 1309, 1422-1474, 2772` | `AppendRunRecordJson` の `RecordIdExists`〜追記間 TOCTOU 競合、`EnforceMemoryLimits` 毎追記ディレクトリ走査、`DocToJson` の `dataJson` 欠落、`SignatureOf` の 2 syscall、`ReadSourceObject` の全量読込。 |
| **PERF-P2-07** | `src/process_manager.cpp:1049-1052, 1735-1884`, `src/event_schema.cpp:178-205`, `src/event_adapter.cpp:95-122`, `src/llm_stream_claude.cpp:19-24` | `BuildSnapshot` が不要な `subagents`/`toolCounts` まで毎回ディープコピー。`GetOutput` 二重ロック。`GetAgentStream` の `tail > 0` ディスクキャッシュミス。`ReadHanchoEventsFile` の 1 スロットスラッシング。`SplitJsonPointerCached` の毎呼び出しグローバル `mutex`。`BoundedRawJson` の UTF-8 分断リスク。 |
| **PERF-P2-08** | `src/gui_dashboard.cpp:14344-14353, 14862-14868, 15298-15510, 16489-16665, 9347` | Monitor ペインの毎ティック新規スレッド＋単発パイプ開閉・`DrawUsageGraph` 内 GDI 毎フレーム生成・閉じる際の最大 10 秒 UI ブロック。`BtDebugWndProc` の最小化中 2 秒毎全ファイル読込。`LiveEffectiveUiTerms` の値返し（`const pc::UiTerms&` 化可）。 |
| **PERF-P2-09** | `src/ipc_server.cpp:322-354, 2889-2898`, `src/ipc_server_remote.cpp:573` | `action=="list"` の `full==false` 時無駄な `ListRecordsUpdate`＋22 文字列コピー。`RemoteListener` が全リモート IPC（200ms `wait` 含む）を無条件に監査ログ追記。 |
| **PERF-P2-10** | `src/gui_dashboard.cpp:17961-18120`, `src/gui_shell_config.h:97-100`, `src/ipc_server.cpp:5292, 5315` | `SaveShellConfig` の UI スレッド同期 `config_set`＋未変更 `UI_TERMS_SET`/`ID_PREFIXES_SET` 監査ログ追記。`gui_shell_config.h:97` で空配列／`null` の `task_list_column_widths` でも `outTaskWidthsCustomized = true` になるエッジケース。 |
| **PERF-P2-11** | `src/cli_top.h:1774, 1817, 1923, 2075-2142` | `cli_top` の Diagnostics / Memory タブ毎秒全量取得（＋監査ログ毎秒追記）、Monitor 終了後ポーリング継続、変化なし時の配列ディープコピー、`FetchDisplayTranslations` 単発パイプ。 |
| **PERF-P2-12** | `src/gui_ipmsg.cpp:96-102, 1358-1388`, `src/term_client.cpp:1750, 1875-1934` | `gui_ipmsg` の UI スレッド毎秒単発 Named Pipe 開閉（`thread_local IpcPersistentClient` 化可）。`term_client` 表示中 2 秒毎 `ListSessions`（最小化時は 0）。 |
| **PERF-P2-13** | `src/webui/app.js:1641, 1692, 1705, 1881, 1966, 1984, 3316-3330` | 未宣言 `uiLang` 参照 6 箇所（`'use strict'` 下で `ReferenceError`、`uiState.lang` の誤記）。`flushTranslate` リトライタイマーが `document.hidden` 未確認。 |
| **PERF-P2-14** | `tests/triage_smoke.cpp:1395-1456`, `tests/llm_stream_smoke.cpp:715-751`, `tests/term_server_smoke.cpp` | `TriageManager::Refresh()` テストが `resource_wait` ではなく `job_failure` を投入、`QueryUsageStats` キャッシュテストにディスク未読込証明なし、`TermServer` パイプラインテスト欠落。 |

---

## 5. アイドル時システム負荷マトリクス（現行 `41b92d4`）

| コンポーネント | アイドル起床 / CPU | アイドル ディスク I/O | アイドル IPC / ネットワーク | メモリ・ハンドル健全性 |
|---|---|---|---|---|
| **Core: `TaskQueueManager` (`SchedulerLoop`)** | **0/s**（deadline 待機） | **0** | 0 | 良好（`TaskWait` P0-01 修正要） |
| **Core: `BtManager` (`TimerLoop`)** | **0/s**（`activeTreeIds_` 空で停止） | **0** | 0 | `events_` 上限なし（P2-04） |
| **Core: `ProcessManager` (Win32)** | **0/s**（ただし **P0-02 スピン危険**） | **0** | 0 | **`LlmStreamTracker` 2 ハンドル/完了プロセス リーク（P1-09）** |
| **Core: `TriageManager`** | **0.2/s（5 秒毎）** | **毎 5 秒 `config.json` 読込＋全 BT 走査＋`resource_wait` 時は `cards.json` 毎秒書換（P0-04）** | 0 | **P0-04 未実装** |
| **Core: `TranslationStore`** | **1/s（1 秒毎、`off` でも永続）** | **毎秒 `config.json` 読込＆パース（P0-05）** | 0 | **P0-05 未実装** |
| **Core: `IpcServer`** | **0/s** | ローカルポーリング 0（WebUI/CLI の `memory_search`/`diagnose` とリモートは毎秒追記） | キープアライブ接続がワーカー枠占有（P1-01） | **終了時デッドロック（P0-03）** |
| **GUI Dashboard（表示・アイドル）** | 1/s（時計）＋ `idleMs`（**二重起床 P1-04**） | **0**（`LiveEffectiveUiTerms`・`Usage`・`Notes` キャッシュ済） | 1 持続パイプ（ただし非圧縮 P1-02） | 良好 |
| **GUI Dashboard（最小化・トレイ）** | **1/s（時計停止漏れ P1-06）** | **0**（ジョブ稼働時は H-2/usage 継続 P1-06） | `idleMs`（ジョブ稼働時は 5 秒毎） | 良好 |
| **WebUI（非表示タブ）** | **0/s** | **0** | **0** | 良好 |
| **WebUI（TaskQueue 表示）** | 0.33/s・**DOM 書換 0** | **0** | 差分 WS のみ | 良好 |
| **WebUI（他タブ表示）** | 0.33/s・**毎回 `innerHTML` 全置換（P1-08）** | Diagnosis/Memory で 3 秒毎監査ログ追記 | 毎 3 秒全量取得 | 要改善（P1-08） |
| **`WinConsoleServer` / `IpmsgHandler`** | **0/s** | **0** | **0** | 良好 |
| **`TermServer`（接続中）** | **5/s（200ms ポーリング P1-03）** | **0** | 0 | 要イベント駆動化（P1-03） |
| **`hancho-cli top`** | 0/s（キー待機）、1/s（画面更新） | Diagnostics/Memory のみ 1/s 監査ログ | 持続パイプ＋差分取得 | 良好（P2-11 でさらに改善可） |

---

## 6. 修正効果が確認できた項目（Verified）

- **PF-01 / PF-02**: `GetFileStampWide`（1 syscall）、`durable=false`、`BufferedLogAppender`、`engine_health` / `llm_config` / `permit_config` / `remote_hosts` の `CachedJsonFile<T>` 化、`permit::IsApproved` の不要 `ExpandEnvironmentStringsW` 回避、`engine_health::RecordFailure` 統合＆ 10 秒デバウンス。
- **PF-03**: `ProcessSchedulerTick` の `EarliestProbeAtMs` / `permit::Load` ゲート、`JobToJson` ディスク読込排除、`SaveDirtyQueuesLocked`、イベント `BufferedLogAppender`、`SchedulerLoop` deadline 待機、`armedPowerJobs_` O(1) 判定。
- **PF-05**: `BtManager::TimerLoop` アイドル停止、`PersistEntryLocked` 一括追記、`StartLocked` 単一パース、`GetEventsSince` 二分探索、`GetRemainingInfo` キャッシュ、`Tick()` no-op バージョン抑止。
- **PF-07 / PF-08 / UH-01**: BM25 の term-at-a-time 化 ($O(D + T \cdot \overline{df})$)、WCSP `std::deque` による 32 MiB `memmove` 解消、Win32 2 MiB ヒステリシストリム、`WaitForExit` / `ExtractAgentResult` CV 待機化、`ReadDailyUsageSummary` 月別プルーニング＆キャッシュ、**`UH-01`（`LoadUsageHistoryLocked` クリア＋`SetUsageHistoryPersistence` 冪等化による 24h グラフ 5 倍膨張解消）**。
- **PF-09 / PF-10 / GUI-01..04**: `VirtualRowTracker` アイドル修正、動的ワーカースレッドリーク解消、`LiveEffectiveUiTerms` O(1) 化、Monitor ペイン仮想リスト＆`GUI-02` 5 件修正、`UsagePanelWndProc` 1 秒タイマー撤去、`StartCoreWatchdogTick` スレッド生成削減、`gui_shell_config.h` による `GUI-01` レイアウト永続化復旧。
- **PF-11 / PF-12 / task_36**: `src/webui_assets.cpp` と `src/webui/app.js` の 100% バイト一致、WebUI `visibilitychange` 停止・TaskQueue 差分カーソル＋rAF＋署名 diff-gate＋イベント委譲、`WinConsoleServer` `NET-01` パイプライン修正、`term_client` `TERM-01` TCP プローブ廃止＆終了フリーズ解消、`cli_top` `CLI-01` 差分修正、`gui_ipmsg` / `ipmsg_handler` / `ipmsg` 改善。

---

## 7. 推奨する修正フェーズ（優先順）

1. **Phase 1（即時ホットフィックス・P0 安全性＆スピン解消）**
   - `PERF-P0-01`（`TaskWait` 無ロック行削除）
   - `PERF-P0-02`（`MonitorThreadFunc` CV 述語修正）
   - `PERF-P0-03`＋`PERF-P1-01`＋`PERF-P1-02`（`IpcServer` オーバーラップパイプ化＋アイドル切断＋`IpcPersistentClient` 圧縮復旧）
2. **Phase 2（未反映だった P0 アイドル負荷の根絶）**
   - `PERF-P0-04`（`PF-06` `TriageManager` / `triage.cpp` / `CollectTriageSnapshot` の本実装）
   - `PERF-P0-05`（`PF-04` `TranslationStore` / `DirectionStore` / `TaskStore` / `RoutineManager` / `TaskQueueManager` 残存 $O(N^2)$ の本実装）
3. **Phase 3（P1 リソースリーク・ロック競合・GUI/WebUI 残課題）**
   - `PERF-P1-09`〜`P1-15`（`LlmStreamTracker` ハンドルクローズ、ログプローブ 4 MiB 上限＆LRU、`memory_record.cpp` ストリーミング化、`Memory` インデックス非ロック保存＆差分更新、`ReadUsageHistoryFile` 修正、`WaitForOutput` / `StartProcess` ロック短縮）
   - `PERF-P1-03`〜`P1-08`、`P1-17`（`TermConnection` イベント駆動化、GUI 二重起床・最小化タイマー・ディープコピー・翻訳非同期化、WebUI 他タブ最適化＋`IsHighFreqPollingAction` 追加、`BtManager` ロック外プローブ）
   - `PERF-P1-16`（`process_manager_posix.cpp` 同期）＋ `PERF-P1-18`（PF-13 回帰テスト強化）
