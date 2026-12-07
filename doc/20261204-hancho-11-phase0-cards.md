# Phase 0 タスクカード（無改造 Hancho 2 並列 PoC）

出典: [doc/20261204-hancho-11.md](./20261204-hancho-11.md) 第 9 章 / [doc/20261204-hancho-11-design.md](./20261204-hancho-11-design.md) 第 3.1 節

## P0-01: PoC 用外付け PowerShell スクリプト群の作成
- **目的**: Hancho 本体を改造せず、`resources: { write: ["repo:main"] }` と組み合わせて使える 2 並列 worktree 統合スクリプト群を `scripts/poc/` に作成する。
- **成果物**:
  - `scripts/poc/setup-worktree.ps1` (`git fetch` + `git worktree add`)
  - `scripts/poc/land.ps1` (`rebase` + 高速スモーク + `push`、コンフリクト時は即 `git rebase --abort` して `exit 4`、スモーク失敗時は `exit 1`)
  - `scripts/poc/cleanup-worktree.ps1` (`git worktree remove --force` + リトライ計測 + ブランチ削除)
- **完了条件**:
  - `land.ps1` が終了コード契約 (`0`, `1`, `4`) を厳守すること。

## P0-02: テスト用ローカル Git リポジトリと 2 並列 PoC BT の構築
- 依存: P0-01
- **目的**: 本番リポジトリを汚さずに 2 並列実装・意図的コンフリクトを安全に再現できる軽量テキストプロジェクト（bare remote + 初期コミット + 単体テストスクリプト）と、無改造 Hancho で動作する PoC BT JSON を構築する。
- **成果物**:
  - テスト用 Git リポジトリ初期化スクリプトまたは作業領域
  - PoC 用 BT JSON（`parallel` 配下 2 ブランチ + `land` の `exit 4` 時ロック外解消分岐 + `post-land-verify` + `cleanup-worktree`）
- **完了条件**:
  - `hancho-cli.exe bt validate` がエラーなしで通ること。

## P0-03: 2 並列実行・意図的 exit 4 コンフリクト解消・再統合の検証
- 依存: P0-02
- **目的**: 既存 Hancho で 2 並列 BT を実行し、先行ブランチの `main` 更新後に後続ブランチで意図的に rebase コンフリクト（`exit 4`）を発生させ、ロック解放 → ロック外コンフリクト解消 → 再テスト → 再 `land`（`exit 0`）→ 反映後再検証が収束することを確認する。
- **完了条件**:
  - 意図的 `exit 4` が発生し、`repo:main` ロックを塞がずにロック外解消・再統合で `exit 0` 収束すること。
  - 結果が `post-land-verify` で機械検証されること。

## P0-04: Windows worktree remove 挙動と運用課題の実測レポート作成
- 依存: P0-03
- **目的**: Windows 上でのプロセス終了直後の `git worktree remove` 失敗頻度・ファイルロック発生条件（別プロセスでファイル保持した状態を含む）および「手書き BT JSON と外付け worktree スクリプトのどこが一番つらいか」を実測・記録し、Phase 1 への Go/No-Go 判定を行う。
- **完了条件**:
  - 実測結果と Go/No-Go 判定がタスクノートおよびレポートに記録されること。
