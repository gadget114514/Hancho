# 2026-12-03 レビュー修正カード一覧

参照元: [20261203-review.md](20261203-review.md)

| ID | タイトル | 優先度 | 対象ファイル | 状態 |
|---|---|---|---|---|
| REV-01 | `cli.cpp` 早期 `--help` 横取り撤去・`help <cmd>` 統一・未知コマンド短文エラー化 | High | `src/cli.cpp` | Done |
| REV-02 | `main.cpp` 起動時 detached `RunDueHealthProbes` 削除と `IsRateLimitedClass` 統一 | High | `src/main.cpp`, `src/engine_health.cpp` | Done |
| REV-03 | `ipc_client.cpp` 待機時間統一・`WaitForCorePing` タイムアウト・SEH 非ヒープ化・ローディング DPI 対応 | Medium-High | `src/main.cpp`, `src/ipc_client.cpp` | Done |
| REV-04 | `CancelSubtreeJobs` での `waitingForEngine` クリア | Medium | `src/behavior_tree.cpp` | Done |
| REV-05 | `gui_dashboard.cpp` 重複削除・`DataDirDlg` 修正・`nul` ファイル削除 | Medium | `src/gui_dashboard.cpp`, `nul` | Done |
| REV-06 | 修正箇所のユニットテスト追加・ビルド・テスト検証 | Medium | `tests/`, `build-verify` | Done |
| REV-07 | `hancho-cli` 残りコマンド (`start`, `run`, `list`, `taskqueue`, `memory`, `llm`, `permit` 等) の個別 `--help` 対応 | Medium | `src/cli.cpp` | Done |
| REV-08 | `CORE_HEARTBEAT` への `jobs=... bts=...` 出力追加 (B1-2) | Low | `src/main.cpp` | Done |
| REV-09 | IPC パイプ先行オープンによる `starting` 応答とクライアント側進捗待機 (B1-3) | High | `src/main.cpp`, `src/ipc_server.cpp`, `src/ipc_client.cpp` | Done |
| REV-10 | 別 `--data-dir` 同時起動時の IPMSG UDP 2426 衝突回避 (B1-4) | Medium | `src/ipmsg.cpp`, `src/ipc_server_remote.cpp` | Done |
| REV-11 | トレイ監視による Core 自動再起動・`core status/restart`・タイムアウトエラー詳細化 (B1-5, B1-6) | Medium | `src/main.cpp`, `src/gui_dashboard.cpp`, `src/cli.cpp` | Done |
| REV-12 | 割り当て時に `nextProbeAt <= now` なら待たずにその場で probe (B2-2) | High | `src/behavior_tree_exec.cpp`, `src/taskqueue.cpp` | Done |
| REV-13 | `engineRecovered` 即時起床・`bt wake`・`bt restart` / `bt start --replace` (B4-1, B4-3, B4-5) | Medium | `src/behavior_tree_runtime.cpp`, `src/bt_manager.cpp`, `src/ipc_server.cpp`, `src/cli.cpp` | Done |
| REV-14 | 日次ログのサイズローテートと `IPC_SUMMARY` 終了時フラッシュ (B7) | Low | `src/common.cpp`, `src/ipc_server.cpp` | Done |
| REV-15 | `DataDirDlg` 表示中のテーマ・言語リアルタイム追従 (§3.3) | Low | `src/gui_dashboard.cpp` | Done |

---

## REV-01: `cli.cpp` 早期 `--help` 横取り撤去・`help <cmd>` 統一・未知コマンド短文エラー化
- **根拠**: §2.1, B6-1, B6-3
- **受入条件**:
  - `RunCli()` の早期 `--help`/`-h` 横取りループを削除し、`agent`/`worker` (`probe`, `health` 等) のハンドラで `--help`/`-h` を処理する。
  - `bt --help`, `task --help`, `direction --help --json`, `usage --help` 等の既存詳細ヘルプが破壊されない。
  - `hancho-cli help <cmd> [<sub>]` は `<cmd> [<sub>] --help` としてディスパッチし、個別ヘルプを表示する。
  - 未知コマンド直接実行時は `PrintCliUsage()` 全文を出さず 1〜2 行のエラー案内を出力して終了コード 1 を返す。

## REV-02: `main.cpp` 起動時 detached `RunDueHealthProbes` 削除と `IsRateLimitedClass` 統一
- **根拠**: §2.2, §3.4
- **受入条件**:
  - `main.cpp` の起動時 detached `RunDueHealthProbes` スレッドを削除し、`TaskQueueManager::SchedulerLoop` に一本化する。
  - `engine_health.cpp` の `RecordFailedProbe` で `IsRateLimitedClass(e->reason)` を使用する。

## REV-03: `ipc_client.cpp` 待機時間統一・`WaitForCorePing` タイムアウト・SEH 非ヒープ化・ローディング DPI 対応
- **根拠**: §2.3, §3.1
- **受入条件**:
  - `src/ipc_client.cpp` の `kCoreStartWaitMs` を `120000` に引き上げ、`main.cpp` と揃える。
  - `WaitForCorePing` 内の `SendIpcRequest` に短いタイムアウト (`1500ms`) を指定する。
  - `CoreUnhandledExceptionFilter` は事前確保した固定長パスに対し `CreateFileW` / `WriteFile` / `CloseHandle` のみで書き込み、`EXCEPTION_CONTINUE_SEARCH` を返す。
  - ローディングダイアログの寸法・フォント・描画座標を DPI スケーリングする。

## REV-04: `CancelSubtreeJobs` での `waitingForEngine` クリア
- **根拠**: §3.5
- **受入条件**:
  - `BehaviorTree::Impl::CancelSubtreeJobs` で `node.waitingForEngine = false; node.engineWaitUntilMs = 0;` を設定する。

## REV-05: `gui_dashboard.cpp` 重複削除・`DataDirDlg` 修正・`nul` ファイル削除
- **根拠**: §3.2, §3.3, §4
- **受入条件**:
  - `MemoryListWndProc` の重複 `NM_CUSTOMDRAW` を削除する。
  - `LaunchHanchoWithDataDir` はディレクトリ存在確認を行い、`CreateProcessW` 成功後にのみ `RecordDataDirHistory` を呼ぶ。
  - `DataDirDlgWndProc` で `if (!ds) return -1;` とし、`LVN_ITEMACTIVATE` でクリック・Enter 両対応し、`IDC_DATADIR_CLEAR` に確認ダイアログを入れる。
  - ルートの未追跡ファイル `nul` を削除する。

## REV-06: 修正箇所のユニットテスト追加・ビルド・テスト検証
- **根拠**: §4
- **受入条件**:
  - `engine_health` / `behavior_tree` / `cli` の修正箇所に対するユニットテストを追加し、テストがパスする。

---

## REV-07: `hancho-cli` 残りコマンドの個別 `--help` 対応
- **根拠**: §2.1, B6-2
- **受入条件**:
  - `start`, `run`, `list`, `logs`, `send`, `wait`, `kill`, `taskqueue` (`tq`), `memory`, `llm`, `permit`, `routine`, `dashboard`, `top`, `mcp`, `reset`, `quit` で `--help` / `-h` を処理し、各コマンドの専用ヘルプを出力して終了コード 0 を返す。
  - `hancho-cli help <cmd>` で上記すべてのコマンドが実行に進まずヘルプを表示する。

## REV-08: `CORE_HEARTBEAT` への `jobs=... bts=...` 出力追加
- **根拠**: B1-2
- **受入条件**:
  - 5 分ごとの `CORE_HEARTBEAT` ログに `uptimeSec`, `pid` に加えて稼働中のジョブ数 (`jobs=...`) と実行中 BT 数 (`bts=...`) を出力する。

## REV-09: IPC パイプ先行オープンによる `starting` 応答と進捗待機
- **根拠**: §3.1, B1-3
- **受入条件**:
  - `RunCoreHost` で重い状態復元（`TaskQueueManager` / `BtManager` 等）の前に IPC パイプを開き、初期化完了前は `ping` に対して `{"ok":true,"status":"starting","phase":"...","elapsedMs":...}` を返す。
  - CLI / MCP / GUI は `status == "starting"` を受け取ったらエラー終了せず待機を継続し、段階・経過時間を表示できる。

## REV-10: 別 `--data-dir` 同時起動時の IPMSG UDP 2426 衝突回避
- **根拠**: B1-4
- **受入条件**:
  - 複数のデータディレクトリで同時に Core が起動しても、`CHAT_START_FAILED (error 10048)` を出さず適切にポート共有または無効化/フォールバックする。

## REV-11: トレイ監視による Core 自動再起動・`core status/restart`・タイムアウトエラー詳細化
- **根拠**: B1-5, B1-6
- **受入条件**:
  - `Hancho.exe`（トレイ/ダッシュボード）が Core へ定期 ping し、連続失敗時に Core を再起動して監査ログへ記録する。
  - `hancho-cli core status` および `hancho-cli core restart` を実装する。
  - `core-autostart-failed.marker` 検出時やタイムアウト時は PID・経過時間・対処法を含めたエラー文を返す。

## REV-12: 割り当て時の期限切れ DOWN エンジン即時 probe
- **根拠**: B2-2
- **受入条件**:
  - BT の `exec` / `agent` ノードやタスクキューがエンジンを割り当てる際、対象エンジンが `down` であっても `nextProbeAt <= now`（かつ `retryAt <= now`）であれば待たずにその場で probe を実行し、成功したら即座に健康状態へ戻してジョブを起動する。

## REV-13: `engineRecovered` 即時起床・`bt wake`・`bt restart` / `bt start --replace`
- **根拠**: B4-1, B4-3, B4-5
- **受入条件**:
  - `engineRecovered` 発生時（または `agent health --reset` / `agent probe` 成功時）に、待機中の BT ノードを 30 秒待ちではなく即座に（10 秒以内）起床させる。
  - `hancho-cli bt wake --id <bt> [--node <node>]` で待機中ノードを即座に再評価させる。
  - `hancho-cli bt restart --id <bt>` または `hancho-cli bt start --replace` で同 ID のキャンセル済み/完了済み BT を再実行できる。

## REV-14: 日次ログのサイズローテートと `IPC_SUMMARY` 終了時フラッシュ
- **根拠**: §4, B7
- **受入条件**:
  - 日次ログ (`hancho_YYYY-MM-DD.log`) が上限サイズ（例: 10MB）に達したら世代ローテートする。
  - Core 終了時に未出力の `IPC_SUMMARY` カウンタをフラッシュする。

## REV-15: `DataDirDlg` 表示中のテーマ・言語リアルタイム追従
- **根拠**: §3.3
- **受入条件**:
  - データフォルダ切り替えダイアログを表示したまま設定画面でテーマまたは言語を変更した際、ダイアログの配色・ListView・ラベル文言を動的に再適用する。
