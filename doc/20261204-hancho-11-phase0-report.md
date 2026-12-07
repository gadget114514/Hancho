# Phase 0 PoC 実測レポート（無改造 Hancho 2 並列検証）

- **実施日**: 2026-12-04
- **対象タスク**: `task_17`（[20261204-hancho-11-phase0-cards.md](./20261204-hancho-11-phase0-cards.md): `P0-01`〜`P0-04`）
- **使用 Hancho**: `hancho-cli 0.11.0`（無改造、`--data-dir D:\wsgit\Hancho\.hancho`）
- **判定**: **Go（Phase 1 へ進行可）**

---

## 1. Go / No-Go 判定チェックリスト

- [x] **意図的 rebase コンフリクト（`exit 4`）の収束**: `poc-phase0-2parallel` にて `land_b` が `exit 4` で `repo:main` ロックを解放 → ロック外 `resolve_b` で両側保持統合 → `retest_b` → `land_b_retry` (`exit 0`) → `post_land_verify` (`feature_a`, `feature_b` 両方存在確認) が 14 秒で完了。
- [x] **Windows `git worktree remove` の失敗挙動と回避策の実測**: 別プロセスがディレクトリ／ファイルをロックしている状態での挙動を再現し、致命的な落とし穴と回避策を特定。
- [x] **手書き BT JSON と外付けスクリプトのつらい箇所の特定**: 以下の実体験に基づく課題を抽出。

---

## 2. 実測結果の詳細

### 2.1 2 並列 Git 統合フロー（`P0-03`）
- 実行 BT: `poc-phase0-2parallel` (`directionId: dir_77`)
- `branch_a` (`poc/feature-a`) が先に `land_a`（`resources: { write: ["repo:main"] }`）で `main` を更新（`exit 0`）。
- `branch_b` (`poc/feature-b`) は `land_b` で rebase コンフリクトを検知し、`git rebase --abort` 後に `exit 4` でロック解放（所要 0.7s）。
- `fallback` 配下の `if check_exit4_b` (`cond: { type: "exitCode", node: "land_b", eq: 4 }`) が発火し、ロック外で `resolve_b` → `retest_b` → `land_b_retry` を実行して `exit 0` で統合完了。
- `post_land_verify` で `registry.txt` が `items=core,feature_a,feature_b` であることを機械検証。

### 2.2 Windows `git worktree remove` ファイルロック実験（`P0-04`）
別プロセスで worktree をカレントディレクトリにし、`registry.txt` を `FileShare.None` でオープンした状態で `cleanup-worktree.ps1` を実行して以下を観測：
1. **1 回目 (`git worktree remove --force`)**: ロックにより `error: failed to delete '.../wt_lock_test': Invalid argument`（exit 255）で失敗。
2. **重大な副作用**: 1 回目の失敗時に **Git が `.git/worktrees/<name>` の管理登録だけを削除**してしまい、ディレクトリ本体は残存する。
3. **2 回目以降**: ロック解放後であっても `git worktree remove --force` は `fatal: '...' is not a working tree`（exit 128）を返し続け、**`git worktree remove` 単独では永久に回収不能**になる。
4. **回避策の検証**: `git worktree remove` 失敗後にディレクトリが残存している場合、リトライ／`pending-prune` 回収時に **`Remove-Item -Recurse -Force`（C++ 実装では `std::filesystem::remove_all`）＋ `git worktree prune`** へフォールバックすることで、`exit 0` でクリーン回収できることを確認した。

---

## 3. 実体験から特定された「つらい箇所」（Phase 1〜2 設計へのフィードバック）

1. **手書き BT JSON の冗長性と記述ミス**:
   - わずか 2 並列で 15 ノード・140 行超の JSON になり、`if` の `cond` と `condition` の書き間違いや各ブランチへの同一構造コピペが発生する → Phase 1 の `type: "forEach"` と `type: "template"` が最優先で有効。
2. **PowerShell スクリプト呼び出しの ExecutionPolicy 制約**:
   - Windows 環境では `.ps1` 直接実行が ExecutionPolicy で拒否されるため、`powershell -NoProfile -ExecutionPolicy Bypass -File ...` のラップが毎回必要。
3. **`job` (`exec`) ノードに対する誤検知警告**:
   - `bt validate` 時、パスに特定文字列を含む `job` に対して `no_hang_watch` / `unswitchable_command` 等の LLM `worker` 向け警告が出力された。
4. **worktree 削除の二段階フォールバック必須**:
   - Phase 2 の `workspace_manager` では `git worktree remove` 失敗時の `.git/worktrees` 登録消失に備え、`std::filesystem::remove_all` + `git worktree prune` の組み合わせを最初から組み込む必要がある。
