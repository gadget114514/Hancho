# Hancho メモリリークレビューレポート（2026-11-29）

- **レビュー日**: 2026-11-29
- **対象範囲**:
  - メモリリーク（ヒープ / スタック / スレッド / ハンドル / コンテナ / キャッシュ）の観点でのソースコードレビュー
  - **CLI 層**: `src/cli_main.cpp` / `src/cli_main_posix.cpp` / `src/cli.h` / `src/cli.cpp`（`RunCli` 配下の各ディスパッチ） / `src/memory_cli.cpp` / `src/main.cpp`（`RunCli` 分岐）
  - **CORE 層**: `src/taskqueue.{h,cpp}` / `src/bt_manager.{h,cpp}` / `src/process_manager.{h,cpp}` / `src/llm_stream.{h,cpp}` / `src/memory_*.cpp`・`src/memory_*.h` / `src/ipc_server.{h,cpp}` / `src/ipc_client.{h,cpp}` / `src/ephemeral_core.{h,cpp}`
  - **参考（重点外）**: `src/gui_dashboard.cpp` / `src/gui_ipmsg.cpp`（C++ raw `new` のダイアログ状態）
  - **対象コミット**: `v0.10.5..HEAD` + 未コミットの `src/gui_dashboard.cpp` / `src/gui_ipmsg.cpp` / `src/ipc_server.cpp` および関連テスト

---

## 1. レビュー方法

- **リソース管理パターンの静的レビュー**:
  - raw `new` / `delete` / `malloc` / `free` / `strdup` の存在と対応関係
  - RAII（`std::unique_ptr` / `std::shared_ptr` / `std::thread` メンバー）の使用状況
  - thread / timer / file handle / named pipe / process handle / job object の生成と解放タイミング
  - `nlohmann::json` 等のコンテナの寿命、in-memory cache の解放条件
- **対象**: CLI（`hancho-cli.exe` / `Hancho.exe` CLI 分岐）と CORE（TaskQueue / BT / Memory / Process / LLM stream / IPC host）の主要経路。

## 2. 全体的な所見

- CLI 層と CORE 層の主要実装は、**raw pointer + manual `delete` を排した RAII / value type ベース** になっている。
- CLI / CORE の実体コードで C++ object の raw `new` / `delete`（`new Foo` / `delete this`）を呼ぶ箇所は、ほぼ **GUI ダイアログ状態** と third-party（libsixel / msgpack / nlohmann は header-only）に限定される。taskqueue / memory / bt / common / cli 周辺では `std::unique_ptr` / value type / `std::string` で管理されている。
- したがって「new 忘れ」レベルの典型的なヒープリークは CLI / CORE では構造的に起きにくい土壌にある、という結論（要検証）。

## 3. CLI 層のレビュー

### 3.1 エントリとディスパッチ

- `src/cli_main.cpp` / `src/cli_main_posix.cpp` → `pc::RunCli`（`src/cli.cpp` L7471）→ 各 `Run*Command`（taskqueue / memory / usage / llm / permit / power / chat / ipmsg / hosts / web / dashboard / top / export / reset / run / start / bt / routine / worker 等）。
- CLI プロセス自体は **TaskQueueManager / BtManager / ProcessManager を所有しない**。実処理は IPC（名前付きパイプ / WebSocket）経由の core（`HanchoCore.exe --headless`）または `run --file` 時の ephemeral core（子プロセス）に委譲。
- → CLI プロセス側の長寿命アロケーションが増える経路が少ない。

### 3.2 `RunTaskQueueFileCommand` / `run --file`

- ephemeral core 時は `EphemeralCoreGuard`（`src/ephemeral_core.{h,cpp}`）で後始末:
  - Win32: Job Object（`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`）+ `TerminateProcess` / `CloseHandle`。
  - POSIX: `setpgid` + `PR_SET_PDEATHSIG` + SIGTERM → SIGKILL。
- → OK（リーク対策として適切）。

### 3.3 `RunMemoryCli`

- `src/memory_cli.cpp` L496-499: `std::unique_ptr<memory::IMemoryRanker> customRanker; ... std::make_unique<memory::ProcessRanker>(rankerPlugin);` → ランクャは RAII で破棄。`Print*` 系はローカル `nlohmann::json` / `std::string` のみで長寿命なし。

### 3.4 IPC クライアント（CLI → core）

- `src/ipc_client.cpp` の `SendIpcRequest`（L344-455）: overlapped I/O、event 生成、`CloseHandle` を全パスで実施、timeout 時は `CancelIoEx` + `GetOverlappedResult` 後に close。OK。

### 3.5 CLI 層の判定

- **CLI 層はメモリリークの観点で問題なし**（static 確認ベース）。CLI プロセスは core 側 / 子プロセスにリソースを委譲しており、CLI 自身の leak 面は薄い。

## 4. CORE 層のレビュー

### 4.1 TaskQueueManager（`src/taskqueue.{h,cpp}`）

- `~TaskQueueManager` → `ShutdownTaskQueueManager`（taskqueue.cpp L2642-2672）:
  - scheduler: `schedulerRunning_.exchange(false)` → `cv_.notify_all` → `schedulerThread_.join()`。
  - client watch: 同 stop → `WakeClientWatchLocked()` → join、`clientWatches_` の pidfd / Win32 handle close、`clientWatchWakeEvent_` close、clear。
- `SetJobFinishedCallback(nullptr)` は `jobFinishedCbInFlight_ == 0` を待ってから clear（taskqueue.cpp L2684-2694）。OK。

### 4.2 BtManager（`src/bt_manager.{h,cpp}`）

- `BtManager::Shutdown()`（bt_manager.cpp L170-180）: `timerThread_.join()`。OK。

### 4.3 ProcessManager（`src/process_manager.{h,cpp}`）

- monitor / reader / event-pipe threads は managed process 寿命に紐づき、`KillAllRunning`（shutdown 経路）で stop / join される設計。shutdown フロー（`src/main.cpp` RunCoreHost）で解放順序を確認済み。

### 4.4 LlmStreamTracker（`src/llm_stream.{h,cpp}`）

- `AdapterProcess` は `std::unique_ptr` で reader thread + Win32 pipe / process を所有。
- `StopAdapterProcess`（llm_stream.cpp L2182-2229）: stop flag → CloseHandle(stdin) → terminate → reader join → CloseHandle(stdout) → CloseHandle(process) → `adapterProcess_.reset()`。POSIX でも同様に close / kill / join 完了。OK。

### 4.5 Memory / BT サブシステム

- task summary cache: `taskSummaryCache_` は `taskSummaryCacheRev_ != currentRev_` のとき clear（taskqueue.cpp L3850-3852）。OK。
- L1 run records / L2 notes / L3 knowledge はファイルベース（JSONL / index）で、プロセス内メモリは query ごとのローカルオブジェクト。OK。

### 4.6 IPC host / ephemeral core

- `IpcServer::Stop`（ipc_server.cpp L263-292）: triage / restart workers / webui / term / ipmsg / ipmsgHandler stop、retired handlers 待機、`remoteListener_` stop、dummy pipe wake-up、acceptThread join。OK。
- `EphemeralCoreGuard::Stop`（ephemeral_core.cpp L289-...）: IPC quit → wait → job close（KILL_ON_JOB_CLOSE）/ process close。OK。

### 4.7 CORE 層の判定

- **CORE 層はメモリリークの観点で static 確認ベースでは問題なし**。thread / handle / cache の解放タイミングが shutdown 経路で明示的になっている箇所が多い。

## 5. 発見事項

### 5.1 【低】IPC client handler thread の detach 設計（CORE）

- `src/ipc_server.cpp` L317-329: accept loop の client handler を `std::thread(...).detach()` で起動。config change 時の restart で handler を detach し、retired server 経由で shutdown 時に待機する設計（`ipc_server.h` L166-168）。
- `Stop()` は `acceptThread_` を join するが、**detach 済み handler thread** の終了を Stop が待機することを保証する明示条件は設計コメント上は「retired server 経由」に依存。core shutdown 中に detached handler が `this`（`IpcServer`）を参照し続けると、破棄後の利用につながる theoretical risk が残る → shutdown 待機フローでの保証条件の明文化を推奨。

### 5.2 【低】GUI（未コミット分）の raw `new` ダイアログ状態

- `src/gui_dashboard.cpp` L5358 等に `auto* ds = new ...DlgState();` + `delete ds;`、`src/gui_ipmsg.cpp` L1675 等に `delete this;`。
- CLI / CORE は重点外だが、**未コミットの GUI 差分** はビルド・スモーク未検証のため、メモリリーク観点での確認は未実施。

### 5.3 【低】タスクサマリキャッシュのサイズ

- `taskSummaryCache_` は rev 変化時に clear される設計（taskqueue.cpp L3850-3852）だが、同一 rev 内で task 数が増えると map サイズが task 数分だけ grow しうる。実態上の leak ではないが、無制限成長の cap 検討余地あり。

## 6. 総合判定

| 層 | 判定 | 根拠 |
| :--- | :--- | :--- |
| CLI | **問題なし** | CLI プロセスが core / 子プロセスにリソースを委譲、RAII 徹底、`SendIpcRequest` の handle 解放 OK |
| CORE | **問題なし（static 確認）** | TaskQueue / Bt / Process / LlmStream / Memory の thread・handle・cache 解放が shutdown 経路で明示的 |
| IPC host / ephemeral | **問題なし（static 確認）** | Job Object / PDEATHSIG / shutdown join 設計 OK |
| GUI | **重点外・未検証** | raw `new` ダイアログ状態、未コミット WIP |

## 7. 次回以降のアクション

1. ASAN / LeakSanitizer ベースのスモーク実行（CLI → ephemeral core → exit 時 leak check）で実機確認。
2. `IpcServer` の detached handler thread が core shutdown 時に必ず終了することを shutdown 待機フローで保証する設計の明確化。
3. 未コミットの GUI 差分（`src/gui_dashboard.cpp` / `src/gui_ipmsg.cpp`）のビルド・検証とメモリリーク確認。
4. task summary cache の無制限成長対策（必要に応じ cap）の検討。
