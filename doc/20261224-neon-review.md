# 2026-12-24 コード＆設計レビュー（未コミット変更一式・詳細修正方法付き）

- **対象**: `main`（`cb6c9bc`）からの未コミット変更一式（変更 22 ファイル・`+3,877 / -1,277` 行 + 新規 `doc/20261224-usage-bug.md`）
- **レビュー観点**: 正確性、リグレッション・デッドロック・UI バグ、設計書（`doc/20261223-neon-review-2.md` PF-10〜PF-14 / `doc/20261224-usage-bug.md` UH-01）との整合性、性能退行の有無、テスト網羅性、コミット構成

---

## 1. サマリー（結論）

現在のワーキングツリーには、**性質の異なる 5 つの変更トラック**が混在しています。

1. **トラック 1（PF-10: GUI ダッシュボード性能改善）**: `src/gui_dashboard.cpp`
2. **トラック 2（PF-11: Web UI 差分ポーリング・DOM 最適化）**: `src/webui/app.js`, `src/webui_assets.cpp`
3. **トラック 3（PF-12: 周辺クライアント／サーバのアイドル負荷削減）**: `src/gui_ipmsg.cpp`, `src/ipmsg.cpp`, `src/ipmsg_handler.cpp`, `src/term_client.cpp`, `src/term_server.cpp`, `src/win_console_server/wcs_server.cpp`, `src/cli_top.h`
4. **トラック 4（UH-01: 24h 使用量グラフ 5 倍多重計上バグ修正）**: `src/llm_stream.cpp`, `tests/llm_stream_smoke.cpp`, `doc/20261224-usage-bug.md`
5. **トラック 5（TD-01: ネイティブ タスク間依存 `after` / `afterAutoRun` コア層）**: `src/taskqueue.h`, `src/taskqueue.cpp`, `src/bt_manager.cpp`, `src/bt_manager_api.cpp`, `tests/taskqueue_smoke.cpp`, `tests/bt_integration_smoke.cpp`
6. **トラック 6（PF-13: 性能回帰テスト追加）**: `tests/taskqueue_smoke.cpp`, `tests/bt_ipc_smoke.cpp`, `tests/triage_smoke.cpp`, `tests/memory_search_smoke.cpp`, `tests/llm_stream_smoke.cpp`, `tests/win_console_server_test.cpp`

全体として方向性は非常に良く、`UH-01`・`gui_ipmsg.cpp`・`ipmsg_handler.cpp`・`webui_assets.cpp` 同期（139,572 バイト完全一致）などは丁寧に実装されています。一方で、**このままコミット／リリースすると実害の大きい Critical 3 件・High 4 件のリグレッション／バグ／性能退行**が確認されました。

### 最優先で修正すべき項目（Critical / High 一覧）

| ID | 重要度 | トラック | 要約 | 主な該当箇所 |
|---|---|---|---|---|
| **GUI-01** | **Critical** | PF-10 | `SaveShellConfig` が Core 稼働時に `window_placement` / `process_list_column_widths` / `task_list_column_widths` を一切保存しなくなったリグレッション | `src/gui_dashboard.cpp:18063-18107` |
| **NET-01** | **Critical** | PF-12 | `WcsConnection` / `TermConnection` の `WSAEventSelect` 化で、ハンドシェイク時先読みフレームを `recv()` 前に処理しないため `WSA_INFINITE` 永久デッドロックする | `src/win_console_server/wcs_server.cpp:660-721, 892-976`, `src/term_server.cpp:743-825, 845-930` |
| **TERM-01** | **Critical** | PF-12 | `LocalPollWorker` が毎 2 秒 `CheckEndpointStatus()`（＝新規 TCP 接続プローブ）を呼び続けており主目的未達成＋ウインドウ終了時に UI スレッドが最大 3 秒フリーズする | `src/term_client.cpp:1755-1840, 2719-2724`, `src/wcsp/endpoint.cpp:414` |
| **CLI-01** | **High** | PF-12 | `cli_top.h` の `list` 差分要求が `"full": true` を送らないため `delta` が永久に不発し、逆に毎秒 `ListRecordsUpdate` で負荷増。`taskqueue_changes` 化も未実施 | `src/cli_top.h:1828-1830, 1899`, `src/ipc_server.cpp:2862, 2897` |
| **GUI-02** | **High** | PF-10 | Monitor ペインの仮想リスト化に伴い、タスクログ表示中の右クリック／ホバーで前回プロセスの `treeRows`/`events` を誤参照・空選択時の残骸・選択切替時の stale 適用・アイドル時ボタン無反応が発生 | `src/gui_dashboard.cpp:16322-16358, 16470-16480, 17044-17096, 17393-17401` |
| **WEBUI-01** | **High** | PF-11 | `taskqueue_changes` と `taskqueue_list`（9 箇所残存）の混在で `state.jobs` が不整合化＋空キュー時に毎 3 秒 DOM 全置換＋`waitForLLM(SV/Auto)` 判定漏れ 5 箇所が残存 | `src/webui/app.js:386, 432-441, 696, 958, 1148, 1344, 1387, 1687, 2009-2031, 2737-2793` |
| **TD-01** | **High** | TD-01 | 未完機能（IPC/CLI/MCP 未配線）が性能改善ツリーに混入＋`TaskList` 内で未インデックスの `TaskWaitingForLocked` を呼び PF-04 の $O(T \cdot D \cdot N)$ 解消を退行＋`TaskClose("succeeded")` で後続タスクが自動起動しない | `src/taskqueue.cpp:13030, 13646, 13712, 14820`, `src/ipc_server.cpp:3419-3447`, `src/bt_manager.cpp:956-983` |

---

## 2. Critical 指摘事項

### [Critical] GUI-01: `SaveShellConfig` が通常時にウインドウ位置・列幅を一切保存しなくなったリグレッション

- **箇所**: `src/gui_dashboard.cpp:18063-18107`

#### 問題の詳細
二重書き込み削減のため、`oldJson` マージとローカル `WriteFileAtomicWide` を `if (!GuiIpcCall(config_set) || !resp.value("ok", false))` のフォールバック分岐へ移動した際、**`window_placement`・`process_list_column_widths`・`task_list_column_widths` の生成処理も一緒にフォールバック分岐の中へ移動**してしまいました。

```cpp
nlohmann::json ipcJson = cfgJson;               // ← ここに window_placement / *_column_widths が入っていない
nlohmann::json req = {{"action", "config_set"}, {"config", ipcJson}};
nlohmann::json resp;
if (!GuiIpcCall(..., req, resp) || !resp.value("ok", false)) {
    // ← window_placement / process_list_column_widths / task_list_column_widths はここにしか無い！
}
```

Core が正常稼働している通常時（99.9%）は `GuiIpcCall` が成功してフォールバックを通らないため、`config.json` にウインドウ位置・サイズ・プロセスリスト列幅・タスクリスト列幅が**二度と保存されなくなります**（v0.12.1 で導入したタスクリスト列幅永続化のリグレッション）。

#### 詳細な修正方法
`window_placement`・`process_list_column_widths`・`task_list_column_widths` の生成を `nlohmann::json ipcJson = cfgJson;` の**前**に戻します。`oldJson` のマージだけはフォールバック分岐内に残すため、コメントにある「`chat` / `terminal` ブロックを送り返して再起動させてしまう問題」も起きません。

```cpp
if (!cfgJson.is_discarded()) {
    if (st->hwndMain && IsWindow(st->hwndMain)) {
        WINDOWPLACEMENT wp = {sizeof(wp)};
        if (GetWindowPlacement(st->hwndMain, &wp)) {
            cfgJson["window_placement"] = { ... };
        }
    }
    if (st->hwndList && IsWindow(st->hwndList)) {
        nlohmann::json widths = nlohmann::json::array();
        for (int i = 0; i < 14; ++i) widths.push_back(ListView_GetColumnWidth(st->hwndList, i));
        cfgJson["process_list_column_widths"] = std::move(widths);
    }
    if (st->hwndTaskList && IsWindow(st->hwndTaskList)) {
        nlohmann::json widths = nlohmann::json::array();
        for (int i = 0; i < kTaskListColumns; ++i) widths.push_back(ListView_GetColumnWidth(st->hwndTaskList, i));
        cfgJson["task_list_column_widths"] = std::move(widths);
    }
    nlohmann::json ipcJson = cfgJson;
    nlohmann::json req = {{"action", "config_set"}, {"config", ipcJson}};
    nlohmann::json resp;
    if (!GuiIpcCall(const_cast<DashboardState*>(st), req, resp) || !resp.value("ok", false)) {
        // Core 不在時のみ oldJson をマージして直接保存
        ...
    }
}
```

---

### [Critical] NET-01: `WcsConnection` / `TermConnection` の `WSAEventSelect` 移行によるパイプラインフレーム永久デッドロック

- **箇所**:
  - `src/win_console_server/wcs_server.cpp:294-340, 660-721, 892-976`
  - `src/term_server.cpp:282-328, 743-825, 845-930`

#### 問題の詳細
1. **パイプライン先読みフレームでの永久ハング**:
   ハンドシェイクで使用する `ReadFrame()` は `recv(socket_, buf.data(), 8192, 0)` でソケットからまとめて読み込み、`reader_` バッファに追記します。クライアントが `Open` / `Attach` の直後に `ListSessions` や `Input` を連続送信（同一 TCP セグメントに結合）した場合、`RunControlSession()` や `Run()` に入った時点で `reader_` 内に未処理の完全なフレームがすでに存在します。
   しかし新しいイベントループは **`recv()` が `n > 0` を返した内側にしか `reader_.Next()` が無い**ため、1 周目で `recv()` が `WSAEWOULDBLOCK` を返すと即座に `WSAWaitForMultipleEvents(..., WSA_INFINITE, FALSE)` で眠り込み、応答待ちのクライアントと**永久にデッドロック**します。
2. **`wakeEvent_` の手動リセット漏れと `sockEvent` 失敗時のビジーループ**:
   - `WSACreateEvent()` はマニュアルリセットイベントです。`WSAWaitForMultipleEvents` が `WSA_WAIT_EVENT_0 + 1`（`wakeEvent_`）で戻った際、`WSAResetEvent(wakeEvent_)` を呼ばないと、仮にループが継続するケースで即座に再復帰しビジーウェイトになります。
   - `WSACreateEvent()` が万一 `WSA_INVALID_EVENT` を返した場合、`if (sockEvent != WSA_INVALID_EVENT)` を素通りし、`WSAEventSelect` 未設定または非ブロッキング状態で待機なしループに陥ります。
3. **`TermConnection::Run()` のプロセス終了検知レイテンシ悪化**:
   `TermConnection::Run()` は `WSAWaitForMultipleEvents(..., 1000, FALSE)` の 1 秒ポーリングで `pm.GetSnapshot(jobId_, current)` を確認しているため、プロセス終了通知の最大遅延が 200ms → **1000ms** に悪化しています。

#### 詳細な修正方法
1. `RunControlSession()` および `Run()` の `while (!stopping_)` 先頭（`recv()` ループの**前**、または `recv()` の直後無条件）に、`reader_` の既存バッファをすべて消化するヘルパー `drainReader()` を実行する：
   ```cpp
   auto drainReader = [&]() -> bool {
       for (;;) {
           wcs::Frame frame;
           std::string parseError;
           wcs::ReadResult rr = reader_.Next(frame, &parseError);
           if (rr == wcs::ReadResult::NeedMore) return true;
           if (rr == wcs::ReadResult::Error) { /* error handling */ return false; }
           if (!handleFrame(frame)) return false;
       }
   };
   ```
   ループ先頭で `if (!drainReader()) break;` を呼んでから `recv()` ループに入り、読み込んだら再度 `drainReader()` を呼ぶ。
2. `WSAWaitForMultipleEvents` の戻り値処理で `if (wr == WSA_WAIT_EVENT_0 + 1 && wakeEvent_ != WSA_INVALID_EVENT) WSAResetEvent(wakeEvent_);` を追加する。
3. `sockEvent == WSA_INVALID_EVENT` の場合は `Sleep(50)` ではなくブロッキング `select()` フォールバックにする。クリーンアップ時は `WSAEventSelect(socket_, nullptr, 0);` の直後に `u_long nonBlocking = 0; ioctlsocket(socket_, FIONBIO, &nonBlocking);` でブロッキングモードへ戻す。
4. （推奨）`TermConnection::Run()` でも `ProcessManager` の終了コールバック／通知で `WSASetEvent(wakeEvent_)` するか、少なくとも `tests/win_console_server_test.cpp` に「`Open` + `ListSessions` パイプライン送信」テストを追加する。

---

### [Critical] TERM-01: `term_client.cpp` の `LocalPollWorker` が依然 2 秒毎に TCP 接続プローブを実行＋終了時最大 3 秒フリーズ

- **箇所**: `src/term_client.cpp:1755-1840, 2719-2724`, `src/wcsp/endpoint.cpp:387-424`

#### 問題の詳細
1. **PF-12 の主目的（2 秒毎の新規 TCP 接続廃止）が未達成**:
   `LocalPollWorker` は永続制御接続 `ctrl` を保持する構造に変わりましたが、毎 2 秒のループ先頭で依然として無条件に
   ```cpp
   const wcs::EndpointStatus status =
       wcs::CheckEndpointStatus(wcs::GetDefaultEndpointPath(), info, &detail);
   ```
   を呼び出しています。`wcs::CheckEndpointStatus()`（`src/wcsp/endpoint.cpp:414`）は毎回 `endpoint.json` をファイル読込 → `IsProcessAlive(pid)` → **`ProbeEndpointTcp()` で新規 TCP `socket()` + `connect()` + `closesocket()`** を実行します。
   その結果、`ctrl` が正常に張りっぱなしであるにもかかわらず、**2 秒ごとに `WinConsoleServer` へ空 TCP 接続 → `WcsConnection` スレッド生成 → ハンドシェイク失敗／切断**が止まらず発生し続けます。
2. **ウインドウ終了時の UI スレッド最大 3 秒フリーズ**:
   `WM_DESTROY` (`L2719-2724`) は `st->localPollStop = true; st->localPollCv.notify_all(); st->localPollThread.join();` を実行しますが、ワーカが `listCv.wait_for(lk, std::chrono::seconds(3), [&] { return listReady; })`（`L1798`）または `ctrl->Start()` の中でブロックしている間は `localPollCv` の通知を受け取れないため、UI スレッドの `join()` が最大 3 秒以上止まります。

#### 詳細な修正方法
1. **`endpoint.json` の `FileStamp` 監視＋`ctrl` 生存時はプローブ省略**:
   - `LocalPollWorker` に `pc::FileStamp lastEndpointStamp;` を持たせる。
   - `ctrl && ctrl->IsRunning()` かつ `GetFileStampWide(endpointPath) == lastEndpointStamp` のときは **`CheckEndpointStatus` を一切呼ばず**、そのまま `ctrl->RequestSessionList()` を実行する。
   - `ctrl` が未接続・切断済み・`RequestSessionList` タイムアウト・または `endpoint.json` の `FileStamp` が変化したときだけ `CheckEndpointStatus` を呼んで再接続する。
2. **即時終了対応**:
   - `listCv` の待機条件を `localPollMu`（または `st->localPollStop` の `std::atomic<bool>` + `WM_DESTROY` からの `listCv.notify_all()` / `ctrl->Close()`）に連動させ、終了指示から数 ms 以内に `join()` が完了するようにする。

---

## 3. High 指摘事項

### [High] CLI-01: `cli_top.h` の `list` 差分要求が `"full": true` 欠落で永久不発（逆に負荷増）＋`taskqueue_changes` 未対応

- **箇所**: `src/cli_top.h:1828-1865, 1899`, `src/ipc_server.cpp:2862, 2897`

#### 問題の詳細
1. **`delta` が絶対に返らないバグ**:
   `src/ipc_server.cpp:2862` は `const bool full = JsonGetBool(reqJson, "full", false);`（既定 `false`）であり、`L2897` の差分返却条件は
   ```cpp
   if (full && filterId == 0 && wanted.empty() && sinceRev >= g_listStructRev && sinceRev <= listRevNow)
   ```
   となっています。しかし `src/cli_top.h:1828-1830` は
   ```cpp
   nlohmann::json listReq = {{"action", "list"}};
   if (listRevision > 0) listReq["since_revision"] = listRevision;
   ```
   と `"full": true` を付けずに送っています。このため、サーバー側は毎周期 `sinceRev > 0` を受けて `ListRecordsUpdate(snaps)` を走らせた挙句 `full == false` で弾かれて毎回フル配列を返しており、**PF-12 以前より逆にサーバー負荷が増えています**。
2. **`Queue` タブの `taskqueue_changes` 化が未実施＋`"since": "24h"` の副作用**:
   - PF-12 要件の `taskqueue_changes` 差分カーソル化が行われておらず、毎周期 `taskqueue_list` を全件取得しています。
   - さらに `taskqueue_list` に `"since": "24h"` を追加したため、24 時間以上前に作成・失敗したジョブが `Queue` / `Diagnostics` タブから欠落する挙動変化が入っています（仕様上意図した変更か要確認）。

#### 詳細な修正方法
1. `cli_top.h` の `listReq` に `{"full", true}` を追加する（または `ipc_server.cpp` で brief フィールドのみの差分返却を別途サポートする。`cli_top` は `command_line` 等も使う場合があるため `full: true` + `delta` が安全かつ既存ダッシュボードと一致）。
2. `Queue` タブも `taskqueue_changes`（`since` / `virtual_since`）の差分カーソル管理に移行する。

---

### [High] GUI-02: Monitor ペイン (`LlmStreamWndProc`) 仮想リスト化に伴う UI／状態バグ

- **箇所**: `src/gui_dashboard.cpp:16322-16358, 16470-16480, 17044-17096, 17230-17238, 17393-17401`

#### 問題の詳細
1. **タスクログ表示中の右クリック／ホバーで前回プロセスのデータを誤参照**:
   `ApplyMonitorAsyncResult` で `res->isTaskLog` に入った際、`ds->showingTaskLog = true;` にしますが **`ds->treeRows` と `ds->events` をクリアしていません**。
   - `NM_RCLICK` (`L17044`) は `!ds->showingTaskLog` をチェックしないため、タスクログ行を右クリックすると前回見ていたプロセスの `ds->treeRows[rowIdx]` の詳細や対象パスをコピー／表示してしまいます。
   - `LVN_GETINFOTIPW` (`L17087`) は `if (ds->embedded && !ds->showingTaskLog) { ... } else if (rowIdx >= 0 && rowIdx < ds->events.size())` となっており、`showingTaskLog == true` のとき `else if` に落ちて前回プロセスの `ds->events[rowIdx]` をツールチップ表示します。
2. **タスクログ表示 → 非選択遷移時に仮想リストの行数が 0 にならない**:
   `L16343` の空状態クリアが `if (ds->hwndList && ds->lastEventCount != 0)` 条件付きのため、直前がタスクログ表示（`lastEventCount == 0`, `taskLogRows.size() > 0`）だと `ListView_SetItemCountEx(ds->hwndList, 0, 0)` が呼ばれず、空行がリストに残ります。
3. **素早い行切替時の stale 結果適用**:
   `SyncStreamPane` (`L17393`) が `ds->asyncSeq.fetch_add(1)` を呼ばないため、前選択の非同期フェッチ完了時に `res->seq == ds->asyncSeq` が成立してしまい、旧選択の `snap` / `events` / `cachedEventsPath` / `goalJobKey` が一瞬画面とキャッシュに書き戻されてから新選択の再フェッチが走ります。
4. **アイドル時の手動更新ボタン (`2103`) / 原文切替ボタン (`2106`) が無反応になる**:
   `WM_COMMAND` (`L17230-17238`) で `ds->idleFetchMs = 0;` をリセットせずに `ReloadStreamDialogData` を呼ぶため、アイドル時は `IdleFetchDue` に弾かれて最大 60 秒間クリックが無視されます。
5. **リモートジョブの WebSocket 接続 (`Connect`/`Subscribe` 各 5 秒タイムアウト) が UI スレッドに残存** (`L16143-16165`)。

#### 詳細な修正方法
1. `ApplyMonitorAsyncResult` の `isDirectionCard` / `isTaskLog` / 非選択の各分岐で `ds->treeRows.clear(); ds->events.clear(); ds->listSig.clear();` を行い、空状態では `lastEventCount` に関係なく `ListView_SetItemCountEx(ds->hwndList, 0, 0)` を呼ぶ。
2. `NM_RCLICK` で `if (ds->showingTaskLog) return 0;`（またはタスクログ行コピー処理）を追加し、`LVN_GETINFOTIPW` でも `if (ds->showingTaskLog)` を明示分岐して `ds->taskLogRows[rowIdx][col]` を返す。
3. `SyncStreamPane` で `ds->asyncSeq.fetch_add(1, std::memory_order_relaxed);` を呼ぶ。
4. `WM_COMMAND` の `id == 2106` と `id == 2103`（および `WM_USER + 101`）で `ds->idleFetchMs = 0;` をリセットしてから `ReloadStreamDialogData` を呼ぶ。

---

### [High] WEBUI-01: `src/webui/app.js` の増分／全件混在バグ・空キュー毎 3 秒再描画・`waitForLLM` 判定漏れ

- **箇所**: `src/webui/app.js:386, 432-441, 696, 958, 1148, 1307-1321, 1344, 1387, 1687, 2009-2031, 2737-2793`

#### 問題の詳細
1. **`taskqueue_changes` と `taskqueue_list` の混在による状態破損**:
   `diagnostics` タブ（`L696`）およびカード／ジョブ操作後コールバック（`L2009, 2013, 2019, 2025, 2031, 2737, 2749, 2757, 2793`）の計 10 箇所が依然 `taskqueue_list` を呼んでいます。しかし `taskqueue_list` 応答ハンドラ（`L432`）は `state.jobs = data.jobs;` を上書きするだけで `state.realJobsById` / `state.virtualJobsById` / `state.tqSince` / `state.tqVirtualSince` を同期しません。その結果、次回 `taskqueue_changes` で差分が 1 件でも届くと古い `realJobsById` / `virtualJobsById` から `state.jobs` が再構築されて状態が巻き戻ります。
2. **空キュー時の毎 3 秒 DOM 全置換**:
   `L386` の初回判定が
   ```js
   const wasInitial = state.tqSince === 0 && state.realJobsById.size === 0 && state.virtualJobsById.size === 0;
   ```
   になっているため、ジョブ 0 件（サーバー側 `rev === 0`）の間は `state.tqSince` が永久に `0` のままとなり、毎 3 秒 `wasInitial === true` → `state.tqDataRev++` → `renderSig` 変化 → `elTqTbody.innerHTML` 全置換が走り続けます。
3. **`waitForLLM(SV)` / `waitForLLM(Auto)` / `waitingForUser` 判定漏れ 5 箇所が残存**:
   `doc/20261223-neon-review.md` B-4 で指摘された以下の 5 箇所がまだ `'waitingforllm'` 固定のままです（`L1647` だけ修正済）：
   - `L958` (`getBadgeClass`)
   - `L1148` (`jobStateSymbol`)
   - `L1344` (`ensureTqTbodyDelegatedListeners` の `.direction-heading-row` 展開トグル `defExp`)
   - `L1387` (`filter === 'pending'`)
   - `L1687` (`dCancelBtn` の Cancel ボタン表示判定)
4. **Retry / Cancel クリック後の `direction_list` 更新漏れ** (`L1307, L1319`)。

#### 詳細な修正方法
1. `state.tqInitialized = false;` を追加し、`resetIncrementalCursors()` と `ws.onopen` で `false` に戻し、最初の `taskqueue_changes` 応答処理後に `true` にする（`wasInitial = !state.tqInitialized`）。
2. `L696` および `L2009-2031, 2737-2793` を `taskqueue_changes` へ統一する（または `taskqueue_list` 受信時に `resetIncrementalCursors()` を呼んで整合させる）。Retry/Cancel 後（`L1307, L1319`）には `direction_list`（`since_version` 付き）も送る。
3. `isWaitDecisionState(stateStr)` ヘルパーを追加して上記 5 箇所＋`L1647` をすべて統一する。
4. 修正後に `src/webui_assets.cpp` を再同期する（現在の `app.js` ↔ `webui_assets.cpp` は完全一致を確認済みなので、修正時も同じ生成手順で同期すること）。

---

### [High] TD-01: 未完のタスク間依存機能（`TD-01`）混入＋`TaskList` 性能退行＋`TaskClose` トリガ欠落

- **箇所**:
  - `src/taskqueue.h:1124-1136, 1267-1269, 1455-1456`
  - `src/taskqueue.cpp:12988-13265, 13546-13650, 13712-13742, 14741-14826`
  - `src/bt_manager.cpp:956-983`, `src/bt_manager_api.cpp:1402-1413`
  - `src/ipc_server.cpp:3419-3447`（未配線）

#### 問題の詳細
1. **PF-04 の性能最適化を破壊する $O(T \cdot D \cdot N)$ 退行**:
   `TaskQueueManager::TaskList()` (`src/taskqueue.cpp:13610`) はせっかく `BuildStateEvalIndexLocked()` でインデックスを作り `TaskStateIndexedLocked(idx, id)` を使っているのに、今回 `L13646` に追加された
   ```cpp
   for (const std::string& w : TaskWaitingForLocked(record)) waitingForArr.push_back(w);
   ```
   が `IsTaskSatisfiedForDepLocked()` 経由で**未インデックスの `TaskStateLocked(depTaskId)`** を呼んでいます。タスク間依存がある環境では `TaskList`（および `GetDependentAutoRunTasks` `L14820`）が全方向・全キューの線形走査を繰り返し、PF-04 の高速化を台無しにします。
2. **`TaskClose(id, "succeeded", ...)` / `TaskUpdate` で依存先タスクが自動起動しない**:
   `BtManager::TriggerAutoRun` が呼ばれるのは BT 完了時（`bt_manager.cpp:656`）と起動時（`LoadPersistedTrees` `L957`）だけです。そのため、
   - BT を持たないタスクや手動クローズで `TaskClose(taskA, "succeeded", ...)` したとき、
   - `TaskUpdate(taskB, after={})` で依存を外したとき
   には、後続タスク `taskB` は **HanchoCore を再起動するまで一切自動起動しません**。
3. **IPC / CLI / MCP が完全に未配線**:
   `src/ipc_server.cpp:3419-3447` の `task_create` / `task_update` は `after` / `afterAutoRun` を渡しておらず、`cli.cpp` / `mcp_server.cpp` にも対応がありません。性能改善トラック（PF-10〜PF-13）と同一ワーキングツリーに混在しているため、コミット境界も不明瞭になっています。

#### 詳細な修正方法
1. `TaskWaitingForIndexedLocked(StateEvalIndex& idx, const nlohmann::json& taskRec)` と `IsTaskSatisfiedForDepIndexedLocked(StateEvalIndex& idx, const std::string& depTaskId)` を追加し、`TaskList()`・`GetDependentAutoRunTasks()`・`TaskShow()`・`TaskOpenWhyLocked()` で `idx` を使い回す。
2. `TaskQueueManager` に「タスクが依存満足になったとき呼ぶコールバック（例: `onTaskSatisfied_`）」または `BtManager` への通知口を追加し、`TaskClose(..., "succeeded", ...)` 成功時（および `TaskUpdate` で `after` が解消されたとき）に `pendingAutoRunTasks_` へ積んで `timerCv_.notify_all()` する。
3. `TD-01`（`taskqueue.{h,cpp}`, `bt_manager*.cpp`, `tests/taskqueue_smoke.cpp` の TD-01 ブロック, `tests/bt_integration_smoke.cpp`）は PF-10〜PF-13 とは**別コミット／別ブランチに分離**し、IPC / CLI / MCP 配線（TD-02 相当）まで揃えてから統合する。

---

## 4. Medium / Low 指摘事項

### [Medium] GUI-03: `IpcPersistentClient` がパイプ名（データディレクトリ）変更を検知しない

- **箇所**: `src/gui_dashboard.cpp:2601`, `src/ipc_client.h`, `src/ipc_client.cpp:740-895`
- **内容**: `DashboardIpcJson()` が `thread_local pc::IpcPersistentClient tlsClient;` を使うようになりましたが、`IpcPersistentClient` は接続中の `GetPipeNameWide()` を記録・比較していません。現状の GUI は `SwitchDataDirectoryFromGui` で別プロセスを起動するため通常は表面化しませんが、同一プロセス内で `SetDataDirectoryOverride()` を切り替えるテストや将来のインプロセス切替時に古い Core のパイプへ送り続ける潜在バグがあります。
- **修正**: `IpcPersistentClient` に `std::wstring connectedPipeName_;` を保持し、`Send()` 冒頭で `GetPipeNameWide() != connectedPipeName_` なら `CloseLocked()` してから再接続する。

### [Medium] GUI-04: アイドル時の新規タスク反映遅延（最大 15s+）と `StartCoreWatchdogTick` の閾値不整合

- **箇所**: `src/gui_dashboard.cpp:1963-1968, 2848, 2984-3056`
- **内容**:
  1. `waitMs = (lastWasLive || lastProcLive) ? baseMs : idleMs` かつ `periodicTaskDirDue` が 15 秒のため、外部（CLI/MCP）がジョブ無しで新規タスクや計画カードを作成した場合、画面反映に最大 `max(idleMs, 15s)` かかります。`TaskCreate` / `CardAdd` は `BumpRevLocked()` で `taskqueue_changes` の `rev` を進めるため、`DashboardApplyChanges` で `resp["rev"]` が前回より増えた場合も `forceTaskRefresh` / `needTaskDirPoll` を立てれば、余計なアイドル時 IPC を増やさずに即時反映できます。
  2. `StartCoreWatchdogTick` (`L1963`) は `GetNowTickMs() - lastFetchMs <= 15000` をスキップ条件にしていますが、既定の `idleMs` が 15 秒より長い（例: 30s〜60s）と、完全アイドル中にもかかわらず 15 秒ごとに Watchdog スレッドが新規生成され続けます。閾値は `(std::max)(uint64_t{15000}, static_cast<uint64_t>(idleMs) + 5000)` とすべきです。

### [Medium] IPMSG-01: `IpmsgNode::Log` の早期打ち切りによる `matched` 変化と `truncated` 偽陽性

- **箇所**: `src/ipmsg.cpp:2137-2158`
- **内容**: 新しい日次ファイルから逆順に読んで `limit` 件到達で打ち切る最適化自体は有効ですが、`if (fi + 1 < names.size()) truncated = true;` を無条件に立てているため、`peer` / `agent` フィルタ指定時に古いファイルに一致行が 0 件でも `truncated: true` が返る偽陽性が発生します。また `matched` は「全期間の総一致件数」ではなく「読んだファイルまでの件数」に意味が変わっています。
- **修正**: フィルタ無しの場合はファイル残数（空ファイル除外）で判定し、フィルタ有りの場合は 1 件余分に確認するか、`matched` / `truncated` の近似仕様を呼び出し元・ドキュメントに明記する。

### [Medium] UH-01: 24h 使用量グラフ重複バグ修正の評価と軽微な注意点

- **箇所**: `src/llm_stream.cpp:154-200, 1222-1240`, `tests/llm_stream_smoke.cpp:752-803`, `doc/20261224-usage-bug.md`
- **評価**: 根本原因 3 点の切り分け、修正内容（`g_usageHistory.clear()`・`g_usageHistoryLoadedPath`・`cutoff` 事前除外・`outOfOrder` 時のみ `stable_sort`・`SetUsageHistoryPersistence` の no-op ガード・`shouldPrune` による不要ディスク書換防止）、および回帰テストともに非常に的確です。
- **軽微な注意点**: `SetUsageHistoryPersistence(false)` の期間中にメモリ上のみへ記録されたポイントは、後から `SetUsageHistoryPersistence(true)` へ切り替えると `LoadUsageHistoryLocked()` の `g_usageHistory.clear()` で破棄されます（永続ファイルの内容を正とする設計として妥当ですが、コメントに明記しておくと意図が明確になります）。

### [Medium] TEST-01: `PF-13` 性能回帰テストの抜け・暗黙依存

- **箇所**: `tests/*.cpp`
- **不足・改善点**:
  1. `tests/triage_smoke.cpp`: 純粋関数（`BuildTriageCandidates` / `MergeTriageCards`）のみ検証しており、PF-13 要件の **`TriageManager::Refresh()` による `storeRev_` 不変・`cards.json` mtime 不変** が未検証。
  2. `tests/bt_ipc_smoke.cpp`: PF-13 要件の「完了済み BT のみ存在時に `TimerLoop` が不要なディスク読込を繰り返さないこと」が未追加。
  3. `tests/llm_stream_smoke.cpp`: PF-13 要件の「3 MiB 連続出力時の `ProcessManager` バッファリング正常性・高速性」が未追加。
  4. `tests/taskqueue_smoke.cpp:9306`: `JobToJson` が `claude` down 中もキャッシュを壊さない検証が、**直前ブロック（`L9180`）が同じ `pfDir` に残した `engine-health.json` に暗黙依存**している（独立ブロックとして `claude` を明示的に down にすべき）。
  5. `tests/win_console_server_test.cpp`: `Open` + `ListSessions` を 1 パケットで送るパイプラインテストを追加し、**NET-01** の再発を防ぐこと。
  6. `SaveShellConfig` の `window_placement` / `*_column_widths` 永続化テスト（**GUI-01**）、`cli_top` の `list` delta テスト（**CLI-01**）を追加すること。

### [Low] その他の良好点・未完了項目

- **良好点**:
  - `src/webui/app.js` と `src/webui_assets.cpp` は現時点で **139,572 バイト完全一致**（12 チャンク）。
  - `src/gui_ipmsg.cpp` の `TIMER_RELOAD` 分離・`IsIconic` スロットル・文字列変化時のみ `SetWindowTextW` はクリーン。
  - `src/ipmsg_handler.cpp` の `cfg_.enabled == false` 時のスレッド停止＆`tracked_.empty()` 時の無期限 `cv_.wait` は安全かつ意図通り。
  - `src/gui_dashboard.cpp` の `LiveEffectiveUiTerms()` キャッシュ化、`UsagePanel` タイマー廃止、`DashboardFetchSnapshot` の `shared_ptr` 化、`LoadMemoryNoteAuthors` の `FileStamp` キャッシュは的確。
  - `src/term_client.cpp` の `UpdateStatus()` は既に `st->statusLeft != left || st->statusRight != right` で差分判定済み。
- **未完了**:
  - **PF-14**（Release 一括ビルド・全 `ctest` 実行・60 秒アイドル計測）は未実施（`build/Release/HanchoCore.exe` は 2026-12-12、`Hancho.exe` / `hancho-cli.exe` は 2026-12-23 のまま）。

---

## 5. 推奨する修正・コミット分離手順

1. **Critical 3 件を最優先修正**: `GUI-01` → `NET-01` → `TERM-01`
2. **High 3 件（性能トラック側）を修正**: `CLI-01` → `GUI-02` → `WEBUI-01`（＋ `src/webui_assets.cpp` 再同期）
3. **Medium 項目と不足テストを補完**: `GUI-03`, `GUI-04`, `IPMSG-01`, `TEST-01`
4. **コミットを 3 つに分離**:
   - **Commit 1 (`UH-01`)**: `src/llm_stream.cpp`, `tests/llm_stream_smoke.cpp`（UH-01 部分）, `doc/20261224-usage-bug.md`
   - **Commit 2 (`PF-10..PF-13`)**: `src/gui_dashboard.cpp`, `src/webui/app.js`, `src/webui_assets.cpp`, `src/gui_ipmsg.cpp`, `src/ipmsg.cpp`, `src/ipmsg_handler.cpp`, `src/term_client.cpp`, `src/term_server.cpp`, `src/win_console_server/wcs_server.cpp`, `src/cli_top.h`, `src/ipc_client.{h,cpp}`（GUI-03 修正時）, 各 PF-13 テスト
   - **Commit 3 (`TD-01` — 別ブランチ推奨)**: `TaskList` の `StateEvalIndex` 対応・`TaskClose("succeeded")` 通知・IPC/CLI/MCP 配線まで完了させてから統合
5. **PF-14 の最終検証**: Release 一括ビルド → 全 `ctest` → 60 秒アイドル計測を実施して完了とする。
