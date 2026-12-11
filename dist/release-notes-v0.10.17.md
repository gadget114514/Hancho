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
- **`llm list --list worker --json` keeps the `worker` key (H4)**:
  - Rows are still emitted under the canonical `agent` key, and `--list worker` now also returns the same rows under `worker`, so `ww-enqueue` and older scripts that read the alias keep finding worker candidates.
- **Shared ww runs commit their own work (W3)**:
  - The shared-run prompt now tells the worker to commit only its Authorised edits and report with a narrow `git add` (never `git add -A`; retry once on a concurrent index lock), instead of forbidding commits and leaving the supervisor to commit.
- **Unity lock only for Unity cards (W4)**:
  - `@unity-editor` is added only for `Mode: unity`/`editor` cards or cards whose scope writes an `Assets/` path. `Mode: none` and a mere mention of `uloop.cmd` in the body no longer park non-Unity cards behind the editor.
- Based on the Hancho 0.11.0–0.11.2 incident report `doc/HanchoIncident_20261209-10.md` (H1/H2/H4/W3/W4).

### 変更（日本語）
- **escalate の `stop` 即時反映とツリー終了の一本化（H1）**:
  - `stop` 回答時に残りの実行中ジョブをキャンセルし、同じ処理でツリーを終了させるようにしました。`retry` / `forceSuccess` の wrapper が `waitingForLlm` に戻したり、成功に化けたりしません。
  - 終了済みのツリーは遅れて届いた `bt_resume` を拒否し、タイマーで同じツリーの `btFinished` が二重に出ることもなくなりました。
  - 再構築した BT が既存 direction を再利用するときは新しい BT id に rebind し、前回実行のキャッシュ状態（`waitingForLlm`）を引きずらないようにしました。
- **エンジン権限の環境変数がジョブへ漏れないように修正（H2）**:
  - `OPENCODE_PERMISSION` は直接 opencode を起動するジョブにだけ設定します。`ww-run` のような wrapper ジョブ（`HANCHO_WORKER_PERMITS` から自前の権限ブロックを作る）には deny-all のブロックを渡しません。
  - Core の環境から継承した `OPENCODE_PERMISSION` も、ジョブが明示的に設定しない限りジョブ起動時に除外します（`StartProcessRequest::envUnset`）。
  - `DetectDirectAgentType` と回帰テスト（`bt_regression_smoke` R16、`taskqueue_smoke` 103-1 の direction rebind、`llm_stream_smoke`、`data_dir_smoke`）を追加しました。
- **`llm list --list worker --json` が `worker` キーも返すように修正（H4）**:
  - 行は引き続き正規名 `agent` の下に出しつつ、`--list worker` では同じ行を `worker` キーにも入れます。`ww-enqueue` など旧来の `worker` キーを読むスクリプトがワーカー候補を拾えるようになります。
- **Shared 実行でワーカー自身がコミットするように修正（W3）**:
  - Shared 実行のプロンプトを「コミットするな」から「Authorised edits とレポートだけを狭い `git add` でコミット（`git add -A` 禁止、index lock 時は少し待って再試行）」に変更し、監督役が手でコミットする必要をなくしました。
- **Unity カードだけが Unity ロックを取るように修正（W4）**:
  - `@unity-editor` は `Mode: unity` / `editor`、またはスコープが `Assets/` を書くカードだけに付けます。`Mode: none` や、本文に `uloop.cmd` が出てくるだけの非 Unity カードは Unity 待ちになりません。
- Hancho 0.11.0〜0.11.2 の障害レポート `doc/HanchoIncident_20261209-10.md`（H1/H2/H4/W3/W4）への対応です。
