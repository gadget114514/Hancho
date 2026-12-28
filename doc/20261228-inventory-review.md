# 未完了タスク棚卸しと GC-02 / term_server 削除のレビュー（2026-12-28）

## 変更

- `src/taskqueue.cpp`: `ClassifyTaskQueueFailure` のログ文言ルール（rate_limited / auth_error）を LLM worker ジョブ（`workerJob`）限定にした（GC-02）。構造化イベントによる判定は全ジョブでこれまで通り。
- `tests/taskqueue_smoke.cpp`: 非 worker ジョブのログに `rate_limit` / `authentication` の文言があっても `exit_nonzero` のままであることを確認するテストを追加。
- `src/term_server.h` / `src/term_server.cpp`: CMake からもソースからも参照されていないレガシー削除。
- `src/wcsp/README.md`: サーバの参照先を `src/win_console_server/` に更新。

## コードレビュー（CR-12〜CR-21）

差分は失敗の分類（ログ読み取り）と未使用ファイルの削除。該当しそうな CR-15 / CR-16 / CR-20 / CR-21 を中心に確認し、他は対象外とした。

| 観点 | 判定 | 根拠 |
|---|---|---|
| CR-12 | 対象外 | 状態の保存・読込、起動・終了処理、プロセスの起動回収は変更していない。 |
| CR-14 | 対象外 | 応答待ち（escalate / resume）は変更していない。 |
| CR-15 | OK | 失敗の分類のうちログ文言ルールだけを `workerJob` ガード（`src/taskqueue.cpp` の `ClassifyTaskQueueFailure`、permission ルールと同じ）にした。worker ジョブの rate_limited / auth_error 判定と、構造化イベントによる判定（`error` イベント等）は維持される。回数・待ち時間の上限計算（`ApplyAttemptOutcome` 等）は未変更。 |
| CR-16 | 対象外 | 停滞判定、スケジューラ、一時停止は変更していない。分類結果で止まる理由が増減するが、非 worker ジョブが誤って rate_limited 扱いで待たされ続けるのを防ぐ方向の修正。 |
| CR-17 | 対象外 | 資源ロック、優先順、同時実行数は変更していない。 |
| CR-18 | 対象外 | カード依存、自動開始は変更していない。 |
| CR-19 | 対象外 | やり直し、supersedes、手動クローズは変更していない。 |
| CR-20 | OK | ログ読み取りの変更は「非 worker ジョブのログ文字列で失敗種別を誤判定しない」方向。成功判定（`EvaluateSuccess`）は未変更で、exit コード 1 の非 worker ジョブは `exit_nonzero`（retry）のまま。worker ジョブのログ由来判定も維持。 |
| CR-21 | OK | 待ち時間・期限の計算は変更していない。非 worker ジョブが誤って `rate_limited`（retry_after）になる経路が減るため、期限計算への影響はない。 |

共通確認:

- 新しい状態名・終わり方は追加していない。
- `mutex_` を保持したままの I/O は追加していない（`ClassifyTaskQueueFailure` は既存の入力構造体のみ参照）。
- `term_server.{h,cpp}` の参照は `rg` でリポジトリ全体（CMakeLists.txt / src / tests）に無く、削除後も `HanchoCore` / `hancho-cli` / `taskqueue_smoke` のビルドが通る。
- 検証: `python .hancho/scripts/run_gate_smokes.py taskqueue_smoke` で `taskqueue_smoke` が全件通過（0 failures）。
