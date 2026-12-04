## Hancho v0.10.13

### Changes
- **Strict `Status: DONE` report regex**:
  - Fixed `^Status:\s*DONE\b` in `tools/ww-unity/ww-enqueue.ps1` and CLI/BT examples so partial statuses such as `Status: DONE (partly: ...)` no longer match. `Status: CORRECT` in `ww-enqueue.ps1` was tightened the same way, and `ww-run.ps1` prompts now explicitly forbid extra text on line 1.
- **Required tool enforcement (`requiredTools` / `required_tools`) & tool call counts**:
  - `LlmAgentState` and `TaskQueueAttempt` (`tool_counts`) now record per-tool call counts parsed from worker stream events.
  - Jobs and BT nodes accept `required_tools` / `requiredTools` (e.g., `["bash"]`). When a required tool is never called, `EvaluateSuccess` fails the attempt and `ClassifyTaskQueueFailure` classifies it as `missing_required_tool` (`suggestedAction: "fix_spec"`).
- **BT template defaults & consecutive same-reason failure stop**:
  - `card-sequence` (`src/bt_templates.h`) now includes `estimateSec`, `requiredTools: ["bash"]`, `success.contentFile` with the strict `contentRegex`, `engineResult: true`, and `maxConsecutiveSameFailures: 2`.
  - `BehaviorTree` supports `maxConsecutiveSameFailures` to cancel remaining nodes and fail the tree when consecutive failures share the same reason.
- **Fallback report status & under-estimate guidance**:
  - `ReadReportStatusLine` falls back to `.md` files in `files_newer` (with attempt start-time freshness check) so failed `files_newer`-only jobs still report `reportStatus` in failure diagnostics.
  - `diverged_under` timing feedback now advises checking output/reports for skipped work or missing tools.

### 変更（日本語）
- **レポート 1 行目 `Status: DONE` の厳格化**:
  - `tools/ww-unity/ww-enqueue.ps1` や CLI / BT 例示の正規表現（`^Status:\s*DONE\b`）において、単語境界 `\b` により `Status: DONE (partly: ...)` が通過してしまう不具合を修正しました（`Status: CORRECT` も同様に厳格化）。`ww-run.ps1` のプロンプトでも 1 行目への括弧書き・補足を明示的に禁止しました。
- **必須ツール検証（`requiredTools` / `required_tools`）とツール呼び出し回数記録**:
  - `LlmAgentState` および `TaskQueueAttempt`（`tool_counts`）に、ワーカーのイベントログから集計したツール別の呼び出し回数を記録するようにしました。
  - ジョブと BT ノードに `required_tools` / `requiredTools`（例: `["bash"]`）を指定でき、必須ツールが 0 回の場合は `EvaluateSuccess` で失敗とし、`missing_required_tool`（`suggestedAction: "fix_spec"`）として分類します。
- **BT テンプレート改善と連続同一失敗での停止**:
  - `card-sequence` テンプレート（`src/bt_templates.h`）に `estimateSec`、`requiredTools: ["bash"]`、`success.contentFile` + 厳格 `contentRegex`、`engineResult: true`、`maxConsecutiveSameFailures: 2` を標準で組み込みました。
  - `BehaviorTree` で `maxConsecutiveSameFailures` を設定した場合、同じ失敗理由が連続した時点で残りのノードをキャンセルしてツリーを停止します。
- **失敗診断のレポート状態フォールバックと早期終了警告**:
  - `ReadReportStatusLine` が `content_file` 未設定時でも `files_newer` 内の `.md` ファイルを鮮度チェック付きで参照し、`reportStatus` を診断に含めるようにしました。
  - `diverged_under` のタイミング診断アドバイスに、極端な早期終了時は作業未実施やツール欠如の可能性を確認するよう案内を追加しました。
