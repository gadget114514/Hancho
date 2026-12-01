# v0.10.6 以降の修正レビュー (2026-11-30)

対象範囲: `v0.10.6` (`976e067`) .. `HEAD` (`02c40b0`)

対象コミット:
- `04333b7` MCP: `tools/list` で既定の少数ツールだけ広告する
- `a6bacf6` Release v0.10.7: MCP ツール一覧ドキュメントと起動時の公開範囲の縮小
- `9cbbb05` ダッシュボード: 指示の詳細表示・予定行の表示安定化・トーストの右クリック対応
- `28c3cbe` ダッシュボード: 時計に日付と core との通信量 (K/s) を表示
- `02c40b0` 差分取得: `taskqueue_changes` で予定・グループ・ディレクション行も差分で受け取る

---

## 1. 重大な問題（バグ・機能破壊・設計破綻）

### 1.1 `taskqueue_changes` の仮想行トラッカーがコア再起動で壊れる
- **対象**: `src/ipc_server.cpp` (`AttachVirtualChanges`, `HandleRequestJson`)
- **症状 / 原因**:
  - `AttachVirtualChanges` のリセット判定が `const bool reset = since == 0 || since < t.floor;` のみで、`since > t.rev` の判定がない。
  - コアを再起動するとサーバー側の `g_virtualRows.rev` は `0` にリセットされるが、起動したままのダッシュボードは以前の `virtualRevSeen`（例: `42`）を送り続ける。結果 `42 < 0` は `false`、`entry.first > 42` も `false` になり、サーバー側の `rev` がクライアントの `virtualRevSeen` に追いつくまで仮想行（`planned` / `group` / `direction`）が一切返らなくなる。
  - また、`g_virtualRows` は全 `taskqueue_changes` 呼び出し元で共有される単一グローバル状態であり、毎回 `BuildVirtualRowsJson` で全仮想行を生成し `.dump()` 文字列比較を行っているため、実装の複雑さに対して差分取得のメリットも薄い。
- **対策案**:
  - `since > t.rev` の場合も `reset = true` として全件返すように修正する。あるいは仮想行の件数は限られているため、`virtual_since` によるサーバー側ステートフル差分追跡自体を廃止し、`taskqueue_changes` 内で最新の仮想行をそのまま返す形に簡素化する。

### 1.2 ダッシュボードの差分取得 (`DashboardDataFetchThread` / `RefreshTaskQueueData`) の整合性崩壊とデータ競合
- **対象**: `src/gui_dashboard.cpp` (`DashboardDataFetchThread`, `RefreshTaskQueueData`, `ApplyDashboardRefreshTimer`)
- **症状 / 原因**:
  1. **`include_hidden` (`showHiddenTasks`) が効かない**: `taskqueue_list` リクエストには `{"include_hidden", st->showHiddenTasks}` を渡しているが、`taskqueue_changes` リクエストには `include_hidden` を渡していない。また、設定ダイアログで `showHiddenTasks` を切り替えても `changesRev` をリセットしないため、非表示ジョブの表示切替が機能しない。
  2. **UI スレッドとバックグラウンドスレッドのデータ競合＆二重 IPC**: `RefreshTaskQueueData` で `haveSnapshot == false` の場合に `st->lastTaskListJson` を再利用するよう変更した一方で、直後の `task_list` / `direction_list` は依然として UI スレッドから同期 IPC（`TaskListIpc` / `DirectionListIpc`）を呼び、`st->lastTasksVersion` / `st->lastDirectionsVersion` を書き換えている。`DashboardDataFetchThread` もロックなしで同じメンバを読み書きしており、データ競合およびスナップショット側バージョンの不整合を引き起こす。
  3. **操作直後の即時更新が空振りする**: ジョブ追加・キャンセル等の操作直後に呼ばれる `RefreshTaskQueueData(st, true)` でスナップショットが無いと、古い `lastTaskListJson` を使って再描画したあとに `WakeDashboardDataFetch` が非同期で走る挙動になっている。
  4. **1回のエラーで永久にフル取得へ退行する**: `DashboardIpcJson` がタイムアウト等で 1 回でも `false` を返すと `st->changesSupported = false` になり、以後ずっと `taskqueue_list`（全件取得）へ固定される。
  5. **`kIdleRefreshMultiplier = 4` が実質無効**: `DashboardDataFetchThread` はスレッド起動時の `st->refreshIntervalMs` 固定で待機ループを回して毎回 `WM_PC_DASH_SNAPSHOT` を投げ、ハンドラが `RefreshTaskQueueData(st, /*force=*/true)` を呼ぶため、アイドル時でも `refreshIntervalMs` 間隔で描画が走り続ける（設定画面で `refreshIntervalMs` を変更してもスレッドの待機時間は変わらない）。
- **対策案**:
  - `RefreshTaskQueueData` から同期 IPC（`TaskListIpc` / `DirectionListIpc` / `TaskQueueListIpc`）を完全に排除し、スナップショット消費と描画に専念させる。
  - `DashboardDataFetchThread` に `include_hidden`、`changesRev` リセット、`refreshIntervalMs` / アイドル倍率の動的反映を集約し、共有状態には mutex またはスナップショット受け渡しのみを使う。
  - `changesSupported = false` への恒久的フォールバックは、古いコアとのプロトコル非対応（未知アクションエラー等）のときのみに限定する。

### 1.3 トースト (`HintWndProc`) の `WM_NCHITTEST` 透過処理が Win32 の仕様と噛み合っていない
- **対象**: `src/gui_dashboard.cpp` (`HintWndProc`, `EnsureHintWindow`)
- **症状 / 原因**:
  - `hwndHintWnd` は `WS_POPUP | WS_BORDER` + `WS_EX_TOPMOST` のトップレベルウィンドウ。
  - Win32 では `WM_NCHITTEST` で `HTTRANSPARENT` を返して背面のウィンドウへマウス入力を回せるのは**同一親・同一スレッドの兄弟ウィンドウ間**であり、トップレベルウィンドウから `hwndMain` 内の子ウィンドウ（`hwndTaskList` 等）へは意図通り貫通しない。
  - 不透明ウィンドウのまま余白のヒットテストだけを無効化しているため、トーストのドラッグやフォーカス操作ができなくなり、見た目と操作性が乖離している。
- **対策案**:
  - 余白透過 (`WM_NCHITTEST` -> `HTTRANSPARENT`) を削除する。トースト表示中に一覧を操作したい場合は、位置調整・自動閉じ・最小化/退避ボタン等で対処する。

---

## 2. 中程度の問題（UI 重複・レイアウト・計測不備）

### 2.1 右クリックメニューの「詳細表示」系が重複し、コメントと実装が不一致
- **対象**: `src/gui_dashboard.cpp` (`ShowTaskQueueContextMenu`)
- **症状 / 原因**:
  - カード由来の BT ディレクション行を右クリックすると、`3241`（「詳細表示 (JSON)」）、`3240`（「カードの内容を表示」）、`3111`（「詳細表示」→ 実体は `3240` と同じ `ShowCardViewDialog`）の **3 つの詳細系メニューが同時に出現**し、`3240` と `3111` が重複している。
  - `3111` のコメントには「予定の行の『詳細表示』: カードがあればカード表示」と書かれているが、`btplan:` 行では `directionRow` が `false` のため `isCardDir` が常に `false` になり、常に BT ビュー (`IDC_BT_DEBUG`) にフォールバックする。
- **対策案**:
  - 行種別（`btplan:` / `direction:` / `group:`）ごとにメニュー項目を整理し、`3240` と `3111` の重複を解消する。

### 2.2 時計＋通信量表示 (`UpdateClock` / `hwndClock`) の幅肥大化と計測の偏り
- **対象**: `src/gui_dashboard.cpp` (`LayoutControls`, `UpdateClock`, `DashboardWndProc`), `src/ipc_client.cpp` (`SendIpcRequest`, `AppendIpcTrafficLog`)
- **症状 / 原因**:
  - `hwndClock` の幅を `S(80)` から **`S(230)`**（約 3 倍）に広げたため、ツールバーの横幅を大幅に圧迫し、狭いウィンドウ幅でボタン列が折り返しやすくなっている。
  - `UpdateClock` の `lastSec` / `lastBytes` が `DashboardState` ではなく関数内 `static` 変数になっている。
  - `SendIpcRequest` は `ReadFile` 失敗やタイムアウトで途中リターンすると受信バイト数を加算しない。また `GuiIpcCall` のインプロセスフォールバック (`st->ipc->HandleRequestJson`) は計測対象外。
  - `AppendIpcTrafficLog` は環境変数 `HANCHO_IPC_TRAFFIC_LOG` 未設定時でも毎回のリクエストで `_dupenv_s` を呼んでいる。
- **対策案**:
  - 時計ボタンの幅を戻し、通信量表示は別コントロール・ステータス領域・ツールチップ等へ分離する（または表示形式を短縮する）。
  - `AppendIpcTrafficLog` の環境変数チェックは初回のみキャッシュする。

### 2.3 MCP 公開絞り込み (`HANCHO_MCP_TOOLS`) の境界条件とドキュメント不整合
- **対象**: `src/mcp_server.cpp` (`RunMcpServer`), `README.md`, `README-ja.md`
- **症状 / 原因**:
  - `HANCHO_MCP_TOOLS=""`（空文字）を指定すると `list == ",,"` となり、フィルタ条件をすり抜けて全 124 ツールが返る。また空白文字のうち半角スペースしか除去しておらず、タブや改行が混ざると一致しない。
  - `CMakeLists.txt` のバージョンは `0.10.7` に更新されたが、`README.md` / `README-ja.md` 本文のバージョン表記が古いまま（`0.10.0`）になっている。
- **対策案**:
  - 空白・タブ等のトリム処理を整理し、空指定時の挙動（既定に戻すか空配列を返すか）を明示する。
  - README 本文のバージョン表記も整合させる。
