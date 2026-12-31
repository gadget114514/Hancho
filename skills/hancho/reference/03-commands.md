## Reference

### `start` (a single process)

```powershell
hancho-cli.exe start --name build --cwd D:\work\proj --close-stdin --timeout 3600 `
  --wait --wait-ms 0 --json --cmd "cmake --build build --config Release"
hancho-cli.exe list --json
hancho-cli.exe logs --id 3 --tail 80
hancho-cli.exe logs --id 3 --digest --budget 8192
hancho-cli.exe logs --id 3 --lines 120-160
hancho-cli.exe wait --id 3 --wait-ms 30000
hancho-cli.exe wait --id 3 --wait-for "ready|listening" --wait-ms 30000
hancho-cli.exe send --id 3 --input "status" --wait-for "^OK$" --wait-ms 10000
hancho-cli.exe kill --id 3
```

`start` is **not a task**: there are no success checks, retries, or usage aggregation. Put serious work in the queue. (`--pty` was removed; use `WinConsoleServer.exe` + `HanchoTerm.exe` / `wct.exe` for interactive TUIs.) With `--wait-for <regex>` (MCP `wait_process` `wait_for` / `send_process_input` `waitFor`), only output written after the call starts counts unless `--from-start` is passed; the response reports `reason` (`matched` | `exited` | `timeout`), `matched_line`, and `line_number`.

### Quick fix (one character / simple replacement)

```powershell
hancho-cli.exe quickfix --file src/Foo.cs --find "Retun" --replace "Return"
hancho-cli.exe quickfix --file src/Foo.cs --find "old" --replace "new" --all --check "new"
```

If `--find` is not found, or if the result does not match `--check` (a regex), the job fails. Use `--check-literal` for a literal match. It runs in local PowerShell and does not use an LLM. Use a worker job only for large changes.

### Tasks (units of work and progress log)

```powershell
hancho-cli.exe task create --title "Fix auth bug" --intent "..." --card-defaults '{"build":"cmake --build build","test":"ctest --test-dir build","buildTimeoutSec":1800,"testTimeoutSec":1200}' --json
hancho-cli.exe task update <taskId> --card-defaults '{"build":"...","test":"..."}'
hancho-cli.exe task create --title "Release" --after <taskId1>,<taskId2>   # chain a task behind other tasks
hancho-cli.exe taskqueue add --file jobs.json --taskqueue main --task <taskId>
hancho-cli.exe bt start --file plan.json --task <taskId>
hancho-cli.exe task note <taskId> --text "Record decisions and reasons here"
hancho-cli.exe task show <taskId> --json
hancho-cli.exe task show <taskId> --why
hancho-cli.exe task wait <taskId> --timeout-ms 300000
hancho-cli.exe task close <taskId> --result succeeded --reason "..."
```

- Before starting work, create a task with `task create`, and add `--task <taskId>` to later `taskqueue add` / `bt start` calls (MCP: `task_create` / `task_note` / `task_close`, and the `task` argument of `taskqueue_add` / `bt_start`).
- **A task after a task**: `task create` / `task update` take `--after <t1,t2>` (MCP: `after`, an array of task ids). Once every listed task has succeeded, or was closed with `--result succeeded`, this task's planned cards start by themselves. With `--after-planned` (MCP: `afterAutoRun: false`) the condition is the same, but the cards wait for `direction run`. `task update --clear-after` removes the prerequisites. A failed or cancelled prerequisite keeps the task waiting; `task show <taskId>` shows what it waits for, and loops are refused. Only cards start this way: jobs and trees you submit with `--task` are not held back. Closing by hand counts too: `direction close` or `task close` with `--result succeeded`, `direction force-state --state succeeded`, and a triage decision that closes a card as a success start the `--after` cards and tasks behind it, so take those over first if you want to do them yourself. To branch on a task's result, use the BT `task` node (`04-behavior-tree.md`).
- Write decisions and reasons, such as a change of direction or research findings, in `task note` (they stay in the task's progress log even if the session ends).
- To see **why a task is still open**, run `task show <taskId> --why`. It prints a deterministic list of blockers (`kind` / `id` / `detail`); a `task_` blocker is reported as `taskId`, otherwise `jobId`. No LLM is called. The same list is in the `why` array of `--json`, MCP `task_show` and `task_wait`. Use it before asking a supervisor LLM to interpret the situation.
- A `pending_job` entry in that list also says why the job does not start (`holdReason`: a paused queue, a full queue, an engine limit, a held resource, a dependency, or a scheduled retry).
- Other subcommands: `task list [--state ...]`, `task reopen <id> --reason "..."`, `task delete <id>`, `task purge --older-than <sec>`. `task delete` cannot be undone: check the id with `task show` first.
- To re-run a failed job with the **same** content, use `taskqueue retry <id>`. To redo it with **changed** content, use `taskqueue supersede <id> --reason "..."` (MCP `taskqueue_supersede`).
- When the work is done, record the result (`succeeded` / `failed`) and the reason with `task close`.

### Directions and task cards (指示; splitting, running, and rescuing large requests)

Do not pack a large request into one BT. Register it as cards (planned directions, shown as `指示` in the Japanese UI) on a task, and run whichever cards have their dependencies met with `direction run --ready`. Rescue a failed card with `direction redo`. There is no `card` command; every card operation is a `direction` subcommand.

```powershell
hancho-cli.exe direction add --task <taskId> --number 102-3 --title "Add card list" --body-file card.md --after 102-2
hancho-cli.exe direction create --title "Batch build" --task <taskId>  # create a jobs/card direction
hancho-cli.exe direction list --task <taskId>
hancho-cli.exe direction show 102-3 --task <taskId>              # also accepts dir_<id>
hancho-cli.exe direction update dir_12 --title "New title" --triage false  # update any direction
hancho-cli.exe direction edit 102-3 --task <taskId> --body-file card_v2.md   # only while planned
hancho-cli.exe direction run --ready --task <taskId>             # run cards whose dependencies are met (default --max 1)
hancho-cli.exe direction run 102-3 --task <taskId>               # run only the specified card
hancho-cli.exe direction redo 102-3 --task <taskId> --reason "Fix test" --run
hancho-cli.exe direction takeover 102-3 --task <taskId> --reason "Supervisor does this card itself"  # card shows running
hancho-cli.exe direction close 102-3 --task <taskId> --result succeeded --reason "Done by hand"      # also accepts dir_<id>
hancho-cli.exe direction force-state 102-3 --task <taskId> --state succeeded --reason "old job hid it"  # override the computed state (--clear to undo)
hancho-cli.exe direction move dir_12 --to <taskId>               # move a direction and its jobs to another open task
hancho-cli.exe direction delete dir_12                           # delete any non-active direction
hancho-cli.exe direction remove 102-3 --task <taskId>            # only while planned
hancho-cli.exe term set --task epic --direction workflow --card ticket --job step   # set UI technical terms (hancho-cli.exe term to read)
```

- `direction move` reassigns a direction (by id or card number) and every job in it to the target task. Running jobs move with it, the BT state file's `taskId` is updated, and both tasks log `direction_moved`. Implicit `job:<id>` directions cannot be moved.
- `hancho-cli.exe taskqueue move <jobId> --to <taskId>` (MCP: `taskqueue_move` with `id` and `task`) puts a standalone job — one added without `--task`, or belonging to a different task — into an open task. The job's state, queue, dependencies, lineage and attempts are unchanged; only its task assignment changes. BT-managed jobs are rejected: use `direction move` for those. The target task logs `job_moved`; moving to the same task is a no-op.
- A card is expanded into a BT (agent → build → test → fix loop on failure) by the `card` template (`hancho-cli.exe bt template card --json`). `build` / `test` / `engines` are filled in from `--params` or the task's `--card-defaults`.
- Add `"escalateFallback": {"afterSec": 300, "engine": "<e>", "model": "<m>"}` (engine/model from `llm list --list consult`) to `--card-defaults` or `--params` so an escalate that nobody answers is decided by that LLM instead of timing out to `stop`. Cards are sent back at add/edit/run when their template has no escalate node or `escalateFallback` is malformed.
- Add `"buildResource": "<name>"` (or an array of names) to `--card-defaults` or `--params` to give the card's `build` and `test` steps `resources.write` locks, so cards that share one build directory do not collide when run in parallel. A card's value overrides the task's. Unset, the steps are unchanged. A non-string, non-array value, or an array with non-string items, is sent back at add/edit.
- Add `"buildTimeoutSec"` and `"testTimeoutSec"` (positive integers, in seconds) to `--card-defaults` or `--params` to set the time limits of the card's `build` and `test` steps. A card's value overrides the task's. Unset, each step has 900 s. Set them to about twice the time a clean build and a full test run take. A bad value is refused at `task create` / `task update`, at `direction add` / `edit`, and when the card starts. A card whose build or test command is still the template placeholder is refused too.
- `direction takeover <number|dir_id> [--task <id>] --reason "..."` takes a planned card over so the supervisor does the work itself instead of running its BT. The card reports `running` in the dashboard, and `direction close` (which accepts a card number as well as a direction id) closes it with the real result so dependent cards can proceed. This is the card-level counterpart of `taskqueue takeover`. It accepts only planned cards: for a card that has already started, answer its gate with `takeover`, or see "When you do the work yourself" in `02-supervisor-rules.md`.
- `direction force-state <number|dir_id> [--task <id>] --state <planned|open|running|paused|failed|cancelled|succeeded|closed> [--result succeeded|failed|ignored] [--reason "..."] [--clear]` overrides the computed state when an old job or a leftover failed BT row hides the real result. Closed and forced directions show their final result; `--clear` returns to the computed state. Forcing a card to `succeeded` starts the `--after` cards behind it.
- MCP: `direction_create` / `direction_add` / `direction_show` / `direction_list` / `direction_update` / `direction_edit` / `direction_delete` / `direction_remove` / `direction_run` / `direction_redo` / `direction_move` / `direction_import` / `direction_export` / `direction_translate` (plus `direction_takeover` / `direction_close` / `direction_reopen` / `direction_purge`), and standalone `term` for UI technical terms. There are no `card_*`, `ticket_*`, or `issue_*` tools.
- **Terminology normalization & ID mapping (Supervisor LLM role)**: All Hancho APIs, CLI commands, and MCP tools strictly require canonical **`task` / `direction` / `card` / `job`** and canonical stored IDs (`task_<N>`, `dir_<N>`, `card-<taskId>-<num>`, `<jobId>`). Passing `ticket` or `issue` as an API kind or a display-only prefix as a raw ID is an error. When the human refers to items using customized UI labels or prefixes (including emojis, e.g. `"delete task 15"`, `"delete 📋_15"`, `"close epic 15"`, `"rerun 🎫-📋_15-001"`), call **`term`** (no arguments) and/or **`task_list` / `direction_list`** to resolve the active display-to-canonical mapping, and **always confirm the target canonical ID and title via `task_show` / `direction_show` before destructive operations (`delete` / `remove` / `close`)**. You may optionally notify Hancho's UI display labels and ID prefixes (`task_prefix`, `direction_prefix`, `card_prefix`, `job_prefix`) via the **`term`** tool. Reserved words (`task`, `direction`, `card`, `job`, `process`, `routine`, `triage`, `agent`, etc.) cannot override a different slot, and duplicate terms are rejected. LLM notifications are preserved in `llm_ui_terms` and applied according to Settings → Terms `priority`.
- Batch import / export of Markdown card files: `direction import --task <taskId> --file doc/xxx-cards.md [--dry-run]`, `direction export --task <taskId> [--file <md>] [--lang <en|ja|es>]`. `--dry-run` checks the file without writing.
- Re-reading cards or tasks after an external review or edit: `direction import` updates the planned cards through the running core, and the core also picks up changes, additions and deletions in `<data-dir>/directions/*.json` and `<data-dir>/tasks/*.json` on the next read/list without a restart. Do not run `core restart` to reload cards or tasks. A partially written or invalid direction/task file is ignored and the last good record is kept until the file is valid again.
- `direction translate --task <taskId> [--translate-cards <all|title|off>]` translates the non-English titles and bodies of the task's cards to English. `direction import` takes the same `--translate-cards` option.
- **Recording cards when the Supervisor implements directly**: Even when the Supervisor LLM edits files or verifies work directly without delegating to worker agents, create a tracking `direction` card per unit of work using `direction add --after <prev>`, then call `direction takeover <number> --task <id> --reason "..."` before doing the work and `direction close <number> --result succeeded|failed --reason "..."` when it is done, with `task note` for the decision.

### Translation (stored in English, shown in your language)

Stored data (summaries, auto-notes, card text) is kept in English, and the original text is kept too. Translation happens only for display or export.

```powershell
hancho-cli.exe translate get --lang ja --field card.title "Add card list"   # cached translation; queues a miss in the background
hancho-cli.exe translate status                                             # progress of the translation worker
hancho-cli.exe translate clear --lang ja                                    # drop the cached translations for one language
```

- Languages are `en`, `ja`, `es`. The dashboard and Web UI show translated titles and job summaries.
- The CLI `--lang` option only reads the cache (no new translation runs in the CLI).
- MCP: `translate_get` / `translate_status` / `translate_clear`.
- Write summaries and titles in English when you create them. The core warns when a non-English summary or title is stored.

### Task queue (order and dependencies)

```powershell
hancho-cli.exe taskqueue add --file jobs.json --taskqueue main --task <taskId>
hancho-cli.exe taskqueue list main --json
hancho-cli.exe taskqueue graph main
hancho-cli.exe taskqueue wait main --since 0 --timeout-ms 300000
hancho-cli.exe taskqueue get build --json
hancho-cli.exe taskqueue get build --digest --json
hancho-cli.exe taskqueue why build
hancho-cli.exe taskqueue retry build
hancho-cli.exe taskqueue retry --failed --since 6h
hancho-cli.exe taskqueue supersede build --reason "timeout was too short" --timeout-sec 3600

# Stopping execution: pause can be resumed. cancel stops it for good.
hancho-cli.exe taskqueue pause-job build
hancho-cli.exe taskqueue resume-job build
hancho-cli.exe taskqueue cancel build
```

Useful job fields: `dependsOn`, `batch` (`[{"id":"a","command":"..."}, ...]` with optional `maxConcurrency` default 4 and `failFast` default `false` — runs several small independent commands in parallel inside one job/attempt with separate labelled log sections and per-command `batch_results`), `maxAttempts`, `retryDelaySec`, `idle`, `resources` (write/read locks; paths are compared as written, and with the setting `resource_resolve_links` — off by default — the real path behind a junction or symlink is compared too), `defer` (exit 75 = "nothing could run; retry later"), `priority`, `instructionsFile`, `memory`.

**When a dependent job starts** (`dependsOn: [{"id": "build", "on": "checkFailed"}]`, or `taskqueue link --on ...`):

| `on` | Starts when the dependency... | Otherwise |
|---|---|---|
| `checkPassed` (default; older name `success`) | ended and its `success` checks passed | `blocked` until the dependency is retried |
| `checkFailed` | ended and its `success` checks did not pass | skipped: `closed` with `skipped_by`, not counted as a failure |
| `done` | ended, either way | - |

Hancho only knows that a job ended and what its checks found; with no `success` setting that is just exit code 0. It cannot tell whether the work is right. A worker that writes `Status: FAILED` and exits 0 passes unless `contentFile` + `contentRegex` check the report. Whether to look closer is up to the supervisor LLM. If it is worth another LLM session, add a review job (a reviewer LLM whose report starts with `Status: CORRECT` or `Status: INCORRECT`, checked with `contentRegex`) and make the next jobs depend on that job: `checkPassed` for the next step, `checkFailed` for the fix. `checkFailed` waits until all automatic attempts are used up. It also starts when the job failed for another reason, such as a timeout.

`dependsOn` links queue jobs. Cards and tasks use `after` instead: it always needs the earlier card or task to succeed, and `afterAutoRun` only says whether the work then starts by itself (`--after`) or waits for `direction run` (`--after-planned`).

States: `waiting` (can run, waiting for a free slot), `pending` (cannot start yet; `hold_reason` says why), `blocked` (a dependency failed), `running`, `planned` (a placeholder row for a BT that has not started yet), `succeeded`, `failed`, `cancelled`. A job's `paused: true` means: if waiting, it does not start; if running, its process tree is suspended and the timeout / idle clocks are frozen (`taskqueue pause-job` / `resume-job`). A task group is paused with `bt pause --id <id> [--paused true|false]` (running leaves do not stop), and stopped with `bt cancel --id <id>`.

A card or tree whose only active jobs are held shows as waiting, not running: a card has `state: "waiting"` and `waitingReason`; `bt get` keeps `state: "running"` and adds `displayState: "waiting"` and `waitingReason`, and the compact text has a `waiting: <reason>` line. Treat a waiting card as active work. Do not register it again.

`taskqueue list` includes `planned` rows by default (unstarted leaves of a running BT that will start later) and `group:<id>` task group rows. `--no-planned` removes both (MCP: `includePlanned: false`). Task group states are `running` / `waitingForLlm` / `paused`. Neither is a saved job, so do not use `taskqueue get` on them; use `bt_get` / `bt_resume`. A waiting group can also be resumed from the dashboard's task list by right-clicking → "Answer and continue".

The response of `taskqueue add` includes `data_dir`. Report the registered job ID together with `data_dir`. If a job is not visible on the dashboard, first compare with the data directory shown in the dashboard title (if the LLM registered it with a different core / data directory, it will not appear on that dashboard). `hidden: true` is respected and by default is not listed. However, `hidden` is for Hancho's internal jobs, so do not attach it to jobs registered from outside (CLI / MCP / LLM). If a job is invisible, enable "Show hidden tasks" in settings, or register it again without `hidden`.

### Power (suspend or shut down after the task ends)

```powershell
hancho-cli.exe power suspend  --after-job <id> [--delay-sec 30] [--hibernate] [--dry-run]
hancho-cli.exe power shutdown --after-job <id> [--delay-sec 30] [--dry-run]
hancho-cli.exe power cancel
hancho-cli.exe power status
```

- If `--after-job <id>` is omitted, it runs after the given seconds (default 3 seconds).
- The target job and all other jobs (running / waiting / pending) and Hancho-managed processes must be idle, and then the grace period (default 10 seconds) starts. If new work starts, the countdown is cancelled.
- `--dry-run` shows what would be done without doing it.
- The same applies to `"suspendWhenDone"` / `"shutdownWhenDone"` at job registration. If both are armed, shutdown wins. `--hibernate` applies to suspend only.
- Shutdown requires the OS shutdown privilege. If it is refused, start Hancho as administrator.
