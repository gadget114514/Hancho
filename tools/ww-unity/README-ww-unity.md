# ww-unity: ww with Unity support

`tools/ww-unity` is the `tools/ww` task-card runner plus the Unity additions used in the
Survivors project. Everything in `tools/ww/README-ww.md` still applies; this file lists only
what is different.

## Setup

- Task cards: `ww-data\tasks\<id>-*.md`, reports in `ww-data\reports`, as in `tools/ww`.
- Optional `ww-data\config.json`:

  ```json
  {
    "watch": ["Assets", "Tools"],
    "unity": { "editor": "C:\Program Files\Unity\Hub\Editor\<version>\Editor\Unity.exe", "startTimeoutSec": 300 }
  }
  ```

  - `watch`: folders whose git changes count as run progress.
  - `unity.editor`: if no Unity.exe is running before a main-checkout run, it is started with
    `-projectPath <root>` and the run waits for its window. Without it, a missing editor is only
    reported.

## What is added

- **`-QueueLocked`** (`ww-run`): for hancho-cli task-queue jobs whose `resources` already keep
  overlapping jobs apart. Only the same card blocks the run.
- **`ww-enqueue` success check**: the job is successful only when the report's first line is
  `Status: DONE`, the completion marker `<!-- hancho:report-complete -->` is the last line (checked
  as `contentFile` + `contentRegex`, which is required with `contentFile`), and the engine's final
  result did not report an error (`engineResult`). A first line of `Status: BLOCKED` or
  `Status: FAILED` is a failure even if the worker exited 0; so is a headings-only report.
  Cards chained in one `ww-enqueue` call (and `-After`) wait with `on: success`, so a failed card
  does not start the next one.
- Every card also gets an LLM review job (`<card>-review`, `ww-review.ps1`) that depends on the card job
  with `on: success`. The reviewer reads the card and the report and writes
  `ww-data/reviews/<report>.review.md` ending in `<!-- hancho:review-complete: CORRECT|INCORRECT -->`.
  Only CORRECT passes; INCORRECT or a missing verdict fails the review job, so a card whose report
  claims more than it did is caught after the fact. `ww-enqueue -ReviewEngine <engine>` picks the
  reviewer (default `claude`; use a different engine from the worker). `-NoReview` turns it off.
- **`ww-enqueue`**: registers cards as hancho-cli jobs, locking `@unity-editor` for Unity cards.
  Card `Mode:` lines `static` and `tools` skip the Unity lock. A card with no `Mode:` line and no
  `Assets/` path still takes the Unity lock (the safe default); ww-enqueue warns and marks the job
  summary so the author can add `Mode: tools` when the card does not drive the editor. The card path prefixes it accepts
  (`Assets/`, `Tools/`, `data/`) are fixed in `Get-CardPaths`; change them for another project.
  Pass `-HanchoDataDir <dir>` (or set `HANCHO_LOG_DIR`) when the dashboard uses `--data-dir`, so the
  jobs land in the core the dashboard is watching. `taskqueue add` reports the `data_dir` it used.
- **`ww-wait`**: blocks until named hancho-cli jobs finish.
- **Unity CPU progress** (`ww-watch`): Unity.exe CPU counts as progress with its own threshold,
  `-MinUnityCpuDelta` (default 30 s), so an idle editor does not hide a stall.
- **Unity Editor check** before every main-checkout run (see `unity.editor` above).
- **uloop**: shared and worktree runs are told not to run `uloop`, because the Unity Editor is
  one instance that the other runs share.
- **Claude default model**: `claude-haiku-5-5` when `-Engine claude` has no `-Model` or `WW_MODEL`.

## Self tests

```
powershell -NoProfile -ExecutionPolicy Bypass -File tools\ww-unity\ww-run.selftest.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File tools\ww-unity\ww-watch.selftest.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File tools\ww-unity\ww-wait.selftest.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File tools\ww-unity\tests\ww-watch.tests.ps1
```
