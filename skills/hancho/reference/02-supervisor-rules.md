## The first rules to learn (keep these)

- **1 job = 1 command.** `&&`, `||`, `&`, PowerShell `;`, joining with newlines, and polling loops are forbidden (ChainGuard rejects them). Split them into separate jobs and connect them with `dependsOn`.
- **`id` / `command` / `summary` (within 200 characters) / `timeoutSec` are required.** Timeouts are per job and are not added together.
- **Write `summary` / `title` / cards / reasons in English (do not match the language of the conversation with the user).** Hancho translates them for display. A `summary` written in a language other than English gets a warning in the result.
- **Result file format.** Result file format (use for every report or result file that a job checks): the first line is exactly `Status: DONE`, `Status: BLOCKED` or `Status: FAILED` (DONE only when every requirement is met and verified); the last line is `<!-- hancho:report-complete -->`. Example success: `contentFile` = the report, `contentRegex` = `^Status:\s*DONE[\s\S]*<!--\s*hancho:report-complete\s*-->\s*(?![\s\S])`.
- **Do not fake success.** Hancho verifies with `success.exitCode` (default 0) and `filesNewer` / `outputRegex` / `testReport` / `contentFile` + `contentRegex`. For a report, `contentFile` requires `contentRegex` (for example a completion marker); `contentFile` without `contentRegex` is refused unless `content_file_only: true`, which judges by the file alone. When exit 0 alone cannot guarantee the artifact, add `filesNewer`.
- **Decide how closely to verify.** Hancho only reports that a job ended and whether its checks passed (`checkPassed` / `checkFailed`). Whether the work is right is your judgement. Rely on mechanical checks (build, tests, the `Status` line) for ordinary work; when a mistake would be costly, read the result yourself or add a review job. A review job starts another LLM session and uses its tokens. `taskqueue add` returns a `worker_result_unchecked` warning when a job starts on the outcome of an LLM worker that is judged by its exit code only; it returns `status_check_job` when a job only searches a report for its `Status` line (`findstr`, `grep`), because `contentFile` + `contentRegex` on the job that wrote the report does the same without an extra job. Follow the `fix` in the warning.
- **Wait; do not poll.** Use `taskqueue wait` / `bt wait` / `wait_process`.
- **Make routine work a routine. Do not write a BT every time.** Run a named BT with `routine run <name>`. A run is one direction under a task: pass `--task <id>` (MCP `routine_run`: `task`) to add it to an existing open task, or omit it and Hancho creates a new task (`Routine: <name>`) automatically. Only when it fails with `stale`, look at `routine show` and the differences, then fix it. If an LLM created it, always check the `routine ask` result with `routine show`, then approve it with the user's words via `routine approve` before running (a proposal is not executed until approved). If a person fixes it by hand, use `routine save --reason "..."` (saving without a reason is not allowed).
- **Pausing does not fix the cause.** `taskqueue pause-job` / `taskqueue pause` / `bt pause` only stop execution (and the clock of locally running jobs). LLM response waits (`waitingForLlm`, rate limits, auth, provider outages, hangs) are not resolved by pausing. For an escalate, answer with `bt resume` or use `bt retry`. For an LLM-side failure, fix the cause and use `taskqueue retry`. If that is not possible, use `taskqueue cancel` / `bt cancel`. Resuming a paused running job continues the same request. `bt pause` also pauses the tree's queue. `bt retry`, `bt resume`, `direction run` and `direction redo --run` resume that queue themselves when the tree's own `bt pause` stopped it (the reply has `resumedQueue`). A queue that somebody else paused is left alone: the command is refused, and the error names the queue and the `taskqueue resume <name>` command.
- **Keep the supervisor's context small.** Pass the detailed instructions to the worker, and read only the artifacts and the end of the log.
- **Do not start a coding agent for a one-character fix.** Use `quickfix --file <path> --find <text> --replace <text>`. It is deterministic and finishes in seconds to tens of seconds.
- **The supervisor does not write code itself.** The supervisor issues patches, replacements, or jobs. Application is done by `quickfix` or a worker job.
- **Group work into tasks and cards.** For a large request: `task create` → add cards with `direction add` (or `direction import`) → `direction run --ready` → after each finishes, the next `--ready`. Record decisions and reasons with `task note <id> --text "..."`, and do not pack cards into one BT (a failed card can be rescued with `direction redo`). When finished, close with `task close <id> --result succeeded|failed --reason "..."`. Attach single jobs and BTs to a task with `--task <id>`, and for a redo with changed content use `taskqueue supersede <jobId> --reason "..."`.
- **Never run cards in parallel when they share an unguarded mutable directory or artifact.** The `card` template's `build` step does not automatically attach `resources.write` (Hancho stays tool-agnostic). If multiple cards share the same working directory and mutate a common directory or output target, running them concurrently with `--max > 1` will collide on file locks or partial writes. It is the supervisor's responsibility to run them serially (`direction run --ready --max 1` or `--after` chains), or isolate them via `workspace` (`share` / `branch`) or custom BT `exec` nodes with `resources.write`. For cards that share one build directory, set the card parameter `buildResource` (a string or an array of strings) in the task's `cardDefaults` or in a card's `params`; the card's value wins. The card's `build` and `test` steps then take those names as `resources.write`, so parallel cards with the same value do not overlap. Unset, the steps are unchanged and Hancho does not guess a lock.
- **When asked to "start a task", create the task first and then submit. Never submit without a task.** Get an id with `task create --title "..." --intent "..."`, then attach it to every submission: `routine run <name> --task <id>`, `bt start --file <bt> --task <id>`, `taskqueue add --file <jobs> --task <id>` (MCP: `task`). Calling `taskqueue add` without `--task` creates an implicit task: no task record, no direction, and the list shows the rows as "Job". Finish with `task close <id> --result succeeded|failed --reason "..."`.
- **Do not change the model / provider on your own.** To change `--model` with `taskqueue update`, `--approve-model-change --reason "..."` is required. The supervisor does not change it; it leaves the card waiting for a decision.
- **Fix one data-dir.** For example, `<project>/.hancho`. Pass `--data-dir` every time, or embed it with `hancho-cli.exe mcp install --data-dir .hancho`. Without an explicit `--data-dir` or `HANCHO_LOG_DIR`, Hancho uses `.hancho` in the current (project) folder only; parent folders are not searched. A running core publishes its data directory; a later CLI or dashboard adopts it, so a headless core started by an LLM and a dashboard opened later stay on the same instance. Use `hancho-cli dashboard [show|status]` to ask the core to open its own dashboard; when several cores are running, pass `--data-dir` explicitly.

## What Hancho recovers by itself, and what it asks you

Hancho decides everything it can decide from its own records. You decide what needs the goal: go on, stop, change the model, or take the work over.

| What happened | What Hancho does | What you do |
| :--- | :--- | :--- |
| A job cannot start yet | Shows why: `hold_reason` on the job (`queue paused: <name>`, queue full, engine limit, resource held by a job, `waits for <job>`, `retry scheduled`) | Nothing, unless the reason is a pause: resume it |
| A running tree cannot move at all (no running job, no timer, no reason to wait) for 60 s | Fails that step once with class `stalled` and the reason. It is not retried; the gate asks you | Fix the cause it names, then answer the gate |
| Work is paused on purpose | Leaves it alone, and never escalates it | Resume it when you want |
| A build or test runs out of time | Class `timeout` (not `startup_hang`), and the card goes to its gate. It never ends as succeeded | Raise the step limit if it was simply too short, then repeat only that step |
| An LLM worker prints nothing at the start | Class `startup_hang`, for LLM jobs only | Follow `nextSteps` in `taskqueue why <id>` |
| An LLM hits a rate limit | Waits only when the reset is known and at most 60 s away, and at most 3 times. Otherwise it switches at once to the next engine of the step, another provider first. With no engine left, the step stops and reports | Nothing. If every engine is used up, name another one or run it later: a longer wait is your decision |
| A queue job has no `cwd` | Runs it in the folder of whoever added it, and not in the Core's own folder | Set `cwd` when the job belongs to another folder |
| A build output is locked by another process (`build_collision`) | Waits 60 s and repeats only the build, once | Set `buildResource` so that it cannot happen again |
| A build or test finds an error in the code | Gives the error to the `impl` agent once and runs it again. The same failure twice ends the card as failed | Read the error, then `direction redo` with better instructions |

- **Repeat only the step that failed.** `bt retry --id <btid> --from build` (or `test`) keeps the finished work of the agent. Without `--from`, the tree continues from the failed leaf.
- **A tree that waits for your answer refuses `bt retry`.** Answer it with `bt resume`. An unanswered gate ends by itself (600 s in the `card` template), so read `bt wait` in time.
- **Check that a retry really started.** `ok` means that the request was accepted. `bt get --id <btid> --compact` shows either a running step or a `waiting: <reason>` line.

## When a worker fails or hangs

**This is an after-the-fact procedure.** It is for handling a case where the hang guard could not be set up in advance. For the steps that should be built in when writing the BT, see "Build in hang guards from the start when writing a BT" below.

A hang before the first normalized event is stopped early by the worker job's first-event watch (`idle.firstEventSec`, default 180 seconds) and the idle watch, and remains on the job as `class: "startup_hang"` (end reason `startup_timed_out`). `startup_hang` is only for jobs that run an LLM: a job with `role` `agent` or `consult`, a command that starts an LLM CLI directly, or a wrapper with explicit `-Engine` and `-Model`. For your own wrapper script, set `"role": "agent"` on the job. A process tree snapshot taken just before the kill is in `detail.processTree`. Handle it in this order:

1. **Do not kill it with your own shell timeout.** Leave it to Hancho's first-event watch and idle watch.
2. Read `taskqueue why <id>` and check `likelyCauses` (`[{id, why}]`; for example `no_model`, `same_engine_nesting`, `waiting_for_input`) and `nextSteps` (`[{action, change?, needsApproval?, question?}]`). The same failure record is also in `failure` in `taskqueue get --json`.
3. Try the `nextSteps` in order. First attempt: `taskqueue retry` with the same settings. Second attempt: add `change` to change the settings (a model or engine change needs the approval `taskqueue update --approve-model-change --reason "..."`). Third attempt: escalate. Candidates in a triage card can also include `retry_with_change`.
4. **If you implement it yourself, record it first.** See "When you do the work yourself" below for cards. For a single job, take it over with `taskqueue takeover --id <id> --reason "..."` (this leaves `takenOver` and `takeover` records). When finished, return the result with `taskqueue complete --id <id> --reason "..." [--report <path>] [--result succeeded|failed]`. For a BT that is not a card, record it on the escalate node with `bt resume --id <btid> --node <node> --answer takeover --rationale "..."` (accepted even if it is not in `expect`). For a planned task card, take it over with `direction takeover <number|dir_id> [--task <id>] --reason "..."`; the card shows running on the dashboard instead of staying planned. Finish it with `direction close <number|dir_id> --result succeeded|failed --reason "..."` so dependents see the real result.
5. **Do not quietly give up on delegation.** A report in chat is supplementary. The primary record stays in the job.

## When you do the work yourself (takeover)

This is not only for hangs. Whenever you fix, rebuild or test something that belongs to a card or job instead of its worker, record it in Hancho **before you start**. The user follows the dashboard: without the record, a card stays failed or paused although the work is done.

| State of the work | Before you start | When you have finished |
| :--- | :--- | :--- |
| A planned card | `direction takeover <number> --task <id> --reason "..."` | `direction close <number> --task <id> --result succeeded\|failed --reason "..."` |
| A started card whose tree waits for you at its gate | `bt resume --id <btid> --node <gate> --answer takeover --rationale "..."`: the tree ends and the card shows running in your hands | `direction close <number> --task <id> --result succeeded\|failed --reason "..."` |
| A started card whose step failed, with no gate waiting (it waits for a retry, or is paused) | `bt cancel --id <btid>`, then `taskqueue takeover --id <failedJobId> --reason "..."` | `taskqueue complete --id <failedJobId> --result succeeded\|failed --reason "..." --report <path>`, then `direction close` |
| A started card whose job still runs | `bt cancel --id <btid>` (this stops the worker) | `direction close`, with what you did in `--reason` |
| A job without a card or tree | `taskqueue takeover --id <id> --reason "..."` | `taskqueue complete --id <id> --reason "..." --report <path>` |

- **Nothing goes on until you close it.** While a card is taken over, its tree cannot be retried or restarted, and the cards behind it wait. Closing it as `succeeded` starts them.
- A cancel does not touch a taken-over job: `bt cancel` leaves its state and record as they are, and `taskqueue cancel` refuses it. Only `taskqueue complete` finishes it.
- **Do not only pause.** A paused tree goes on when somebody resumes it, and its worker then edits the files you are working on.
- **In a tree that is not a card, answer `takeover` only when the work is done.** There the gate counts as passed at once, and the next step runs.
- Write the cause, the change, the test results and the commit in the reason or the report. Say so if a test did not pass or was not run. Close the card as soon as the work is committed.

## Tips for the supervisor

- Decide the success condition first ("`build/Release/app.exe` is updated", not "the build passes").
- Be specific in instructions to a worker. Put long instructions in `instructionsFile` and pass only the file path in the job.
- Read results with `taskqueue get --digest` / `logs --id <n> --digest` (and `logs --id <n> --lines A-B` for exact ranges) / `agent stream --summary`. Do not paste the full text into the supervisor.
- When something fails, fix the cause before `taskqueue retry`. Fixing a dependency automatically re-queues the blocked downstream jobs.
- Leave the mechanical judgments in a BT (exit code, file existence, regex) to conditions. Only `escalate` wakes the supervisor.
- Keep the `include` of `escalate` to a minimum (`logs`, `vars`, `files`, `lines`, `maxBytes`). Pass only what is needed for the decision.

## How to write a worker

Hancho auto-detects `claude` / `opencode` / `codex` / `agy` and parses their JSON streams. In a BT `agent` node, specifying the engine name is enough (do not hand-write the command).

```json
{ "type": "agent", "id": "fixer", "engine": "claude", "model": "sonnet",
  "prompt": "Fix the build error using ${build.logFile}. Write JSON to PC_BT_RESULT_FILE.",
  "summary": "Fix compiler errors", "timeoutSec": 900 }
```

- The launch command of a built-in engine can be overridden or added in `<data-dir>/engines.json` (example: `claude -p {prompt} --output-format stream-json --verbose --model {model} {permissionArgs}`).
- Permission flags (such as `--dangerously-skip-permissions`) go in **`permissionArgs` in `engines.json`**. Do not put them in the node's `prompt`.
- If you add `outputSchema`, Hancho validates the JSON the worker writes to `PC_BT_RESULT_FILE`, and fails the node if it is invalid. You can extract values with `${<agent>.output.<path>}`.
- When running a worker CLI directly with `start`, do not forget `--close-stdin` (`opencode run` and similar wait for EOF and stop otherwise). Interactive TUIs are hosted via `WinConsoleServer.exe` + `HanchoTerm.exe` / `wct.exe` (`--pty` was removed).
- For the stream, use `hancho-cli agent stream <id> --tail 50 --summary`; for probes, `agent probe`; for health, `agent health`; for state, `worker status <id>`.
