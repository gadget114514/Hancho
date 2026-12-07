## Hancho v0.10.14

### Changes
- **Preflight validation for the task queue**:
  - `hancho-cli taskqueue add --file jobs.json --dry-run --json` (MCP `taskqueue_add` with `dryRun: true`) validates the jobs and returns the normalized plan, errors (`code` / `job` / `detail` / `fix`), warnings (`missing-success-check`, `summary-not-english`) and `estimateSec`.
  - A dry run registers no jobs, creates no direction, assigns no ids and writes no events. It exits 1 when the plan is not valid. A normal `taskqueue add` still rejects a chained command at registration.
- **Behavior-tree leaves are checked before start**:
  - `bt validate`, `bt register`, `bt start` and `routine save` apply the same one-command ChainGuard to `exec` (alias `job`) leaf commands and report the node id, so a chained leaf is rejected before a job is launched.
  - The PowerShell verify idiom `if (...) { exit 1 }; Write-Output ...` remains allowed because the trailing statements only write output.
- **Regression coverage**:
  - New `tests/regression` scenarios `taskqueue.add-dry-run` and `bt.chain-guard` run the dry run and leaf validation through core IPC, `hancho-cli` and both MCP configurations (Claude and opencode).
  - The regression runner now supports `expect: invalid` / `expect: error` with `contains`, and pins `HANCHO_MCP_TOOLS=*` so the MCP tools-list goldens cover the full advertised tool set.

### 変更（日本語）
- **タスクキューの投入前検証**:
  - `hancho-cli taskqueue add --file jobs.json --dry-run --json`（MCP の `taskqueue_add` は `dryRun: true`）で、ジョブを登録せずに正規化した計画・エラー（`code` / `job` / `detail` / `fix`）・警告（`missing-success-check`、`summary-not-english`）・`estimateSec` を返します。
  - dry-run はジョブ登録、direction の作成、ID 採番、イベント出力を行いません。計画が不正なら終了コード 1 です。通常の `taskqueue add` は従来どおり連結コマンドを登録時に拒否します。
- **ビヘイビアツリーの葉を起動前に検証**:
  - `bt validate` / `bt register` / `bt start` / `routine save` が、`exec`（別名 `job`）の `command` にタスクキューと同じ 1 ジョブ 1 コマンドの ChainGuard を適用し、ノード ID 付きで返すようになりました。連結した葉はジョブ起動前に拒否されます。
  - `if (...) { exit 1 }; Write-Output ...` のような検証イディオムは、末尾が出力だけなので引き続き許可します。
- **回帰テスト**:
  - `tests/regression` に `taskqueue.add-dry-run` と `bt.chain-guard` を追加し、コア IPC・`hancho-cli`・Claude/opencode 両方の MCP 設定で dry-run と葉の検証を確認します。
  - 回帰ランナーが `expect: invalid` / `expect: error` と `contains` に対応し、`HANCHO_MCP_TOOLS=*` を固定して MCP tools-list の golden が全ツール定義を対象にするようにしました。
