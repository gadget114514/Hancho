# 2026-12-03 第2回レビュー修正カード一覧

参照元: [20261203-review2.md](20261203-review2.md)

| ID | タイトル | 優先度 | 依存 (`--after`) | 対象ファイル | 状態 |
|---|---|---|---|---|---|
| R2-01 | `active-cores` PID 読み取り・起動冒頭登録・SEH 日時/PID・ログローテート排他 | High | - | `src/common.h`, `src/common.cpp`, `src/main.cpp` | Done |
| R2-02 | Core Watchdog 安全性修正（正常 `quit` 抑止・PID 検証・Quit 時 join・末尾 `\` 対策） | High | - | `src/gui_dashboard.cpp` | Done |
| R2-03 | `BtManager::Restart` 初期 `vars` 消失修正 (`DefinitionJson()`) | High | - | `src/behavior_tree.h`, `src/behavior_tree_state.cpp`, `src/bt_manager_api.cpp` | Done |
| R2-04 | `engine_health` `in-flight` 排他と `BtManager` / `TaskQueueManager` ロック外プローブ化 | High | `R2-03` | `src/engine_health.h`, `src/engine_health.cpp`, `src/bt_manager.cpp`, `src/bt_manager_api.cpp`, `src/behavior_tree_exec.cpp`, `src/taskqueue.cpp` | Done |
| R2-05 | `web`/`hosts`/`event`/`adapter`/`agent help` `--help` 対応・`core restart` PID フォールバック | High | `R2-01` | `src/cli.cpp` | Done |
| R2-06 | `WaitForCoreReady` 失敗時 `MarkAutoStartFailed()`・MCP `bt_wake`・MCP エラー詳細化 | Medium | `R2-01` | `src/ipc_client.cpp`, `src/mcp_server.cpp` | Done |
| R2-07 | テスト定義サマリ (`2s`) 修正と `web --help` 等テスト追加 | Low | `R2-05` | `tests/definitions/bt-boundary.json`, `tests/api_tests/bt_boundary_tests.cpp` | Done |
| R2-08 | 全カード統合後の Release 一括ビルド＆テスト検証 | High | `R2-01..R2-07` | `build/` | Done |
