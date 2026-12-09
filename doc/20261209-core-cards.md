# コア PTY/端末の WinConsoleServer 分離 タスクカード

出典: [doc/20261209-core.md](./20261209-core.md) 第 11 節（段階計画）

- 依存: 201-1 → 201-2 → 201-3 → 201-4 → 201-5

## 201-1: 契約固定（フェーズ 0）
- **目的**: 分離に必要な仕様を確定し、影響範囲を一覧にする。
- **作業**:
  - `term_*` action・`mode=pty`/`pty=true`・MCP の端末関連記述を棚卸しし、移行表を作る（`src/ipc_server.cpp:1850,1943-2010`、`src/ipc_server_remote.cpp`、CLI/MCP）。
  - 第 10 節の未確定 1〜6 を確定する（`ExecMode::Console` の採否、`HanchoCore.exe`/`Hancho.exe` のターゲット分離方式、WCSP 専用設定、`wct` のセッション指定、POSIX `forkpty`、WCSP 後方互換）。
  - WCSP のセッション管理メッセージ（一覧・kill・生成）とエンドポイント方式（`endpoint.json`、単一インスタンス、stale 対策）の仕様を書く。
- **完了条件**: 確定事項を `doc/20261209-core.md` に反映し、影響箇所の一覧と移行表がある。

## 201-2: WinConsoleServer.exe の独立実装（フェーズ 1）
- **目的**: コアに依存しない端末サーバを新規 exe として作る。
- **作業**: 新規 CMake ターゲット `WinConsoleServer`。自前 PTY プロセス管理（ConPTY・Job Object・ツリー kill・入力/リサイズ・保持/リプレイ）、WCSP 拡張メッセージ、エンドポイント公開、単一インスタンス、stale 対策、リモート待受とトークン。描画（TerminalView/libsixel）は含めない。
- **完了条件**: 単独で起動し、セッションの一覧/kill/生成・再アタッチ・リモート接続が動く。新規テストが green。

## 201-3: クライアントを WCSP 直結へ（フェーズ 2）
- **目的**: HanchoTerm / wct / GUI 端末ページがコアの `term_*` なしで動くようにする。
- **作業**: `term_endpoint`/`term_remote_endpoint`/`list` 依存をエンドポイントファイルと WCSP セッション一覧に置換。GUI は WinConsoleServer 未起動時に案内表示（自動起動しない）。HanchoTerm のローカル ConPTY 依存を削除。`term_server_smoke`/`wct_smoke` を新サーバ向けに改修。
- **完了条件**: コアの `term_*` を使わずに端末 UX が成立する。

## 201-4: コアから PTY/term を削除（フェーズ 3）
- **目的**: コアを pipe 実行＋ジョブ/キュー/BT/IPC に純化する。
- **作業**: 第 5 節の削除対象を除去。`mode=pty`/`pty=true`/永続化済み `conpty` ジョブ/旧ローカルからの RemoteStart `mode=conpty` を明示エラーにする。`ExecMode` を確定内容どおり縮小。コアのビルドから `src/Terminal/*`・`src/wcsp/*`・`conpty`・`libsixel` を外す。
- **完了条件**: PTY 参照なしでコアがビルドでき、`tests/regression` と追加の negative テストが green（Rust 着手ゲート）。

## 201-5: パッケージ・インストーラー・ドキュメント更新（フェーズ 4）
- **目的**: 配布物と起動手順を新構成にする。
- **作業**: `installer/Hancho.iss`・`installer/build_installer.cmd` に `WinConsoleServer.exe` と `conpty.dll`/`OpenConsole.exe` の同梱を移す。`CLAUDE.md` のリリース手順（ビルド対象・コピー対象）を更新。README/README-ja と skill に起動手順と `--pty` 廃止の案内を追記。
- **完了条件**: 配布物と起動手順が新構成になっている。
