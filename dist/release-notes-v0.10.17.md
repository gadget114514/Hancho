## Hancho v0.10.17

### Changes
- **Escalate `stop` takes effect immediately and finishes the tree once (H1)**:
  - Answering `stop` now cancels the remaining running jobs and finishes the tree in the same step, so `retry` / `forceSuccess` wrappers can no longer put it back into `waitingForLlm` or turn it into a success.
  - An already finished tree rejects a late `bt_resume`, and timers no longer emit a second `btFinished` for the same tree.
  - A direction reused by a rebuilt tree is rebound to the new BT id instead of keeping the previous run's cached state, so it no longer stays `waitingForLlm` after the live tree has finished.
- **Engine permission environment no longer leaks to jobs (H2)**:
  - `OPENCODE_PERMISSION` is applied only to a direct opencode launch. Wrapper jobs such as `ww-run` (which build their own permission block from `HANCHO_WORKER_PERMITS`) no longer receive the deny-all block.
  - An `OPENCODE_PERMISSION` inherited from the core's own environment is dropped from job launches unless the job sets it explicitly (`StartProcessRequest::envUnset`).
  - Added `DetectDirectAgentType` and regression coverage in `bt_regression_smoke` (R16), `taskqueue_smoke` (103-1 direction rebind), `llm_stream_smoke` and `data_dir_smoke`.
- Based on the Hancho 0.11.0–0.11.2 incident report `doc/HanchoIncident_20261209-10.md` (H1/H2).

### 変更（日本語）
- **escalate の `stop` 即時反映とツリー終了の一本化（H1）**:
  - `stop` 回答時に残りの実行中ジョブをキャンセルし、同じ処理でツリーを終了させるようにしました。`retry` / `forceSuccess` の wrapper が `waitingForLlm` に戻したり、成功に化けたりしません。
  - 終了済みのツリーは遅れて届いた `bt_resume` を拒否し、タイマーで同じツリーの `btFinished` が二重に出ることもなくなりました。
  - 再構築した BT が既存 direction を再利用するときは新しい BT id に rebind し、前回実行のキャッシュ状態（`waitingForLlm`）を引きずらないようにしました。
- **エンジン権限の環境変数がジョブへ漏れないように修正（H2）**:
  - `OPENCODE_PERMISSION` は直接 opencode を起動するジョブにだけ設定します。`ww-run` のような wrapper ジョブ（`HANCHO_WORKER_PERMITS` から自前の権限ブロックを作る）には deny-all のブロックを渡しません。
  - Core の環境から継承した `OPENCODE_PERMISSION` も、ジョブが明示的に設定しない限りジョブ起動時に除外します（`StartProcessRequest::envUnset`）。
  - `DetectDirectAgentType` と回帰テスト（`bt_regression_smoke` R16、`taskqueue_smoke` 103-1 の direction rebind、`llm_stream_smoke`、`data_dir_smoke`）を追加しました。
- Hancho 0.11.0〜0.11.2 の障害レポート `doc/HanchoIncident_20261209-10.md`（H1/H2）への対応です。
