### Behavior tree (branching on results)

```powershell
hancho-cli.exe bt validate --file plan.json
hancho-cli.exe bt start --file plan.json
hancho-cli.exe bt wait --id <btid> --timeout-ms 600000
hancho-cli.exe bt get --id <btid> --compact
hancho-cli.exe bt retry --id <btid> --from <node>
```

Several trees at once: one wait instead of one per tree.

```powershell
hancho-cli.exe bt wait --all --timeout-ms 600000                       # exits on the first change; ready[] lists every tree that finished or escalated
hancho-cli.exe bt wait --all --since-map '{"bt-a":5,"bt-b":7}'        # versions from ready/others: seen trees do not return again
hancho-cli.exe bt wait --all --follow                                    # one JSON line per change until every tree finished (for a monitor)
```

Example: test → on failure, fix → rebuild → re-test:

```json
{ "id": "test-fix-retest", "cwd": "D:/repo",
  "root": { "type": "fallback", "children": [
    { "type": "exec", "id": "initial_test", "command": "ctest --test-dir build --output-on-failure",
      "summary": "Run tests", "timeoutSec": 300 },
    { "type": "sequence", "children": [
      { "type": "agent", "id": "fix", "engine": "claude",
        "prompt": "Tests failed (exit ${initial_test.exitCode}, log ${initial_test.logFile}). Fix the bug without changing test expectations.",
        "summary": "Fix failing tests", "timeoutSec": 900 },
      { "type": "exec", "id": "rebuild", "command": "cmake --build build --config Release",
        "summary": "Rebuild after fix", "timeoutSec": 600 },
      { "type": "exec", "id": "retest", "command": "ctest --test-dir build --output-on-failure",
        "summary": "Re-run tests", "timeoutSec": 300 }
    ]}
  ]}
}
```

Nodes: `exec` (supports single `command` or `batch: [{"id":"a","command":"..."}, ...]` with optional `maxConcurrency` default 4 and `failFast` default `false`, running all commands in one job/attempt and exposing per-command results in `${<node>.result}`) / `agent` / **`task`** (runs a whole Hancho task) / **`taskgraph`** (runs several tasks by their dependencies) / `probe` / `wait` / `set` / `escalate` / `fail` / `succeed`. Composites: `sequence` / `fallback` / `parallel` / `if` / **`catch`** / **`foreach`** (expands `do` for each file matching a glob, with `exclude` support). Decorators: `retry` / `repeat` / `invert` / `forceSuccess` / `forceFailure` / `timeout`. Conditions: `fileExists` / `fileNewer` / `outputMatches` / `exitCode` / **`failure`** / `jsonValue` / `var` / `nodeState`. Variables: `${name}`, `${<node>.state|exitCode|logFile|jobId|runs}`, `${<agent>.result}`, `${<escalate>.answer}`, and the failure diagnostics `${<node>.failureClass|failureSummary|likelyCauses|suggestedAction|retryAt|engine|model}`. For details see `doc/bt-spec.md`.

#### `task`: a whole task as one step

```json
{ "type": "sequence", "children": [
  { "type": "task", "id": "impl",    "taskId": "task_12", "timeoutSec": 21600 },
  { "type": "task", "id": "release", "taskId": "task_13" }
]}
```

- `mode: "run"` (default) starts the task's planned cards one at a time, in card order, including cards without `after` and cards added with `--after-planned`. `mode: "wait"` starts nothing and only waits.
- The node succeeds when the task succeeded or was closed as `succeeded`. It fails when the task failed (`task_failed`, also as soon as one card failed and nothing else runs), was cancelled (`cancelled`), ran past `timeoutSec` (`timed_out`), or cannot be run at all (`task_error`: unknown id, a loop, a card that cannot start). Use these classes in `catch`. `${<node>.state}` and `${<node>.taskId}` are set.
- The task's own `after` still applies: the node waits for it, unless `force: true`. When nothing in the task can start, the node fails as `stalled` after 60 s.
- Cards started this way run unattended, like `--after`: give them an `escalateFallback`, or a question to the supervisor fails the card.
- Cancelling the tree, or a timeout, stops starting new cards. A card that already runs goes on.
- `bt retry --from <node>` looks at the task again, so fix or `direction redo` the failed card first. `retry` and `repeat` around a `task` node do the same: a task that has ended is not run again, its result is used.
- Start from `bt template task-orchestrator --json`.

#### `taskgraph`: several tasks with dependencies

```json
{ "type": "taskgraph", "goal": "task_70", "tasks": [
  { "taskId": "task_65" },
  { "taskId": "task_68", "after": ["task_65"] },
  { "taskId": "task_70", "after": ["task_68"], "mode": "wait" }
]}
```

- Use it when tasks depend on each other. The dependencies are saved with the tree and survive a Core restart. Text in a task's intent is not a dependency: Hancho does not act on it.
- Each task starts when all tasks in its `after` succeeded. Independent tasks run at the same time, so set `buildResource` when they build in the same folder, or add an `after`. The order in `tasks` does not matter.
- `goal` is the last task, and its result is the result of the node. It must be the only task that no other task depends on. It may be omitted when there is exactly one such task.
- When a task fails, no new task starts, and the node fails at once with the class of that task (see `task`). Tasks that already run go on. `bt retry --from <that task>` continues the graph.
- The tasks and dependencies of a started graph cannot be changed. Start a new tree instead.
- Each entry also takes the `task` options `mode`, `timeoutSec`, `force` and `summary`. A task without cards, such as one you do by hand and then close, needs `"mode": "wait"`. Otherwise the node fails as `stalled` after 60 s.
- `bt validate` and `bt start` refuse a loop, an `after` outside the graph, a task used twice, and a task id that does not exist. The step name of each task is its task id, for example `bt retry --id <bt> --from task_68`.
- It only orders the tasks inside this tree. To make a task wait for others whoever starts it, use `task update <id> --after <t1,t2>`.

#### Failures, retries and pauses in a tree

- `bt retry --id <btid> --from <node>` repeats that node and what follows it. An earlier step that a cancel stopped runs again first; with an earlier step that failed the retry is refused, and the error gives the `--from` to use. A closed card refuses it: reopen the card first with `direction reopen <dir_id> --reason "..."`. It is refused while the tree runs or waits for an answer.
- Closing a card (`direction close`) while its tree waits for an answer ends that wait: the tree does not go on or ask again.
- Each `catch` handler can have its own `maxRetries`, and `onExhausted: "fail"` to end there instead of going to `otherwise`. A handler that matches but only sets a variable ends as **succeeded**: end it with a `fail` node when the work was not recovered. The `card`, `card-sequence` and `resilient-agent` templates do this for hangs and permission failures, so check your own copies of older templates.
- Class `timed_out` is a `timeout` node that expired (or a `task` node past its `timeoutSec`). An `exec` or `agent` past its own `timeoutSec` has the class `timeout`. Name the right one in `catch`.
- Class `stalled`: Hancho sends it when a running tree could not move for 60 s. Handlers do not retry it, not even `"class": "*"`; it goes to the gate, straight to the supervisor. With `bt.unattended` set to `"1"`, or without a gate, the tree fails with the reason.
- `bt pause` stops the tree and its queue, and records who paused it. See "Pausing does not fix the cause" in `02-supervisor-rules.md` for the resume rule.

#### Build in hang guards from the start when writing a BT

Do not notice a hang only after it happens; build monitoring, fallback, and escalation into the BT when you write it. Steps:

1. **Start from `bt template resilient-agent`** (for a ww card sequence, `card-sequence`). Replace the `<...>` placeholders with real values. The template already includes `defaults.agent.idle` / `probe: true` / `engines` + `switchEngineOn` / `catch` / `escalate`. You can get the actual template with `hancho-cli.exe bt template resilient-agent --json`.
2. **Make `bt validate --strict` report zero warnings.** The `warnings[]` of `bt validate` still passes validation as is, so promote them to errors with `--strict` (MCP `bt_validate` with `strict: true`), then fix them. The main warnings are `no_hang_watch` / `opencode_without_model` / `unguarded_worker` / `engines_without_switch` / `switch_without_engines` / `engine_not_permitted` / `unswitchable_command` / `escalate_without_takeover` / `permit_not_approved` / `fix_class_without_blame` / `blame_before_worker`.
   - **Build in the switch on fix failure from the start**: put `{"class":"fix_no_progress","after":1}`, `{"class":"fix_failed","after":2}`, and `{"class":"root_cause_not_found","after":1}` in `switchEngineOn`, and add `"blame": "<agent id>"` to the test `exec` node (if `fix_*` exists without `blame`, you get the `fix_class_without_blame` warning).
   - Give the agent `switchLimits` (default `maxCandidates: 3`, `stopOnSameSymptom: true`) to cap switching, and in the prompt instruct it to answer `HANCHO-RESULT: root_cause_not_found` and to write a `handoff` to `PC_BT_RESULT_FILE` when the cause is unknown.
3. **Choose candidates from the approved list.** Agent candidates must come from `llm list --list agent`, and the escalate proxy answer (`fallback`) must come from `llm list --list consult`. If something is missing, propose it with `llm add --list <l> --engine <e> --model <m> --reason "..."`, get the user's approval before using it (either approve on the LLM page of the dashboard, or confirm in chat and record with `llm approve --list <l> --engine <e> --model <m> --user-said "<the user's words>"`). MCP: `llm_list` / `llm_add` / `llm_remove` / `llm_set_enabled` / `llm_approve`.
4. **Check in advance if needed.** `agent probe` (one line, `hancho-cli.exe agent probe --engine <e> --model <m> --json`; MCP `agent_probe`) runs a minimal prompt that returns one line. Check the shared failure state with `agent health` (MCP `agent_health`). This lets you exclude a broken engine before the real launch.
5. Then monitor with `bt start` → `bt wait --id <btid> --timeout-ms 600000` → `bt get --id <btid> --compact`.

For details on the `engines` / `switchEngineOn` of agent nodes, the `probe` leaf, the `{engine}` / `{model}` placeholders, and permission declarations with `needs`, see `doc/bt-spec.md` and `hancho-cli.exe bt template resilient-agent --json`.

Note on `wait_for`: BT `probe` checks LLM engine health and `cond` (`outputMatches`) evaluates synchronously against completed TaskQueue job logs; BT does not manage persistent interactive `start_process` sessions. To wait for a server or REPL to print a ready pattern, use `hancho-cli wait --wait-for` / `send --wait-for` (or MCP `wait_process` / `send_process_input`) from the supervisor or inside an `exec` script.

### Routines (named BTs)

```powershell
hancho-cli.exe routine list
hancho-cli.exe routine show smoke-all
hancho-cli.exe routine check smoke-all
hancho-cli.exe routine run smoke-all --wait --timeout-ms 3600000
hancho-cli.exe routine run smoke-all --task 123 --wait --timeout-ms 3600000  # existing task (without --task, a new task is created)

# Have an LLM create / fix one (the result is a proposal. It cannot run until approved)
hancho-cli.exe routine ask "Run all smoke tests" --name smoke-all
hancho-cli.exe routine show smoke-all            # check the proposal, diff, dry run, and rationale
hancho-cli.exe routine approve smoke-all --user-said "Approved"
hancho-cli.exe routine reject smoke-all --reason "No longer needed"

# Register from a past BT (manual saves are approved)
hancho-cli.exe routine save --name from-past --from-bt <btId>

# Start it periodically (local time, while the Core is running)
hancho-cli.exe routine schedule smoke-all --daily 02:00
hancho-cli.exe routine schedule smoke-all --weekly mon,wed,fri --at 09:30 --catch-up on
hancho-cli.exe routine schedule smoke-all --every 60      # minutes
hancho-cli.exe routine schedule smoke-all --off           # keep the settings, stop starting (--on resumes)
hancho-cli.exe routine schedules                          # next start and last result
hancho-cli.exe routine unschedule smoke-all

# Past runs and logs
hancho-cli.exe routine history smoke-all
hancho-cli.exe routine log smoke-all --lines 100          # newest run; --run <runId> for another
hancho-cli.exe routine delete smoke-all                   # definition moves to .removed/, schedule goes too
```

Schedules: only an approved routine can be scheduled. Add a schedule only when the user asks for one. All runs of one schedule are directions of one task. A start is skipped while the previous run is still active. A start missed by more than 2 minutes (Core stopped, PC asleep) is skipped; with `--catch-up on` it runs once later, however many were missed. Schedules are kept in `<data-dir>/routine-schedules.json` and are also edited in Settings > Routines, which shows the run history and logs too. There is no MCP tool for schedules, history, logs or deletion; use the CLI.

A definition lives at `<cwd>/.hancho/routines/<name>.json` (project) or `<data-dir>/routines/<name>.json` (data). Each run gets an ID `<name>-<yyyymmdd-hhmmss>`, so job IDs do not collide. Each run is one direction attached to the task given by `--task` / `task`, or to a new task created automatically when omitted; the response and run record carry `taskId`. MCP: `routine_list` / `routine_show` / `routine_run` / `routine_save` / `routine_check` / `routine_ask` / `routine_approve` / `routine_reject`. A change to an input file makes a routine `stale`, but execution does not stop; if it fails, a triage card `routine_stale_failure` (recommending `update_routine`) appears. Choosing `update_routine` starts `routine ask` (the fix), and the result is a proposal waiting for approval.

A `routine ask` request is registered as a worker job in the `routine-ask` queue, and runs on the `agent` LLM list (in rank order; failing ones are skipped; if empty, the default engine is used with a warning). The worker's output is checked by strict BT validation, a `foreach` dry run, and ChainGuard, and if it fails, it is asked to fix it once. An accepted definition is saved as `<dir>/.proposals/<name>.json` with `status: proposed`, and while an update is pending, `run` still uses the approved older version. A manual `routine save` (CLI / dashboard) is approved; the MCP `routine_save` becomes a proposal. Run `hancho-cli.exe help --json` or `hancho-cli.exe routine --help` for full routine options.

### `escalate` (the only place the supervisor is called)

It stops the branch, enters `waitForLLM(SV)` (or `waitForLLM(Auto)` while Hancho waits on a fallback/consult proxy LLM; legacy alias: `waitingForLlm`), and returns a self-contained decision packet (`intent`, question, guidance, expect, node position, and logs, variables, or files specified with `include`). If all `waitForLLM(Auto)` proxy candidates fail, return invalid output, or cannot be launched, the node falls back to `waitForLLM(SV)` (unless `bt.unattended` is `"1"`) so the supervisor can intervene. When you answer with `bt resume`, the answer and reason are recorded on the node.

```json
{ "type": "escalate", "id": "pick-fix",
  "question": "Build failed twice with the same error. Which recovery should I take?",
  "guidance": "Prefer the smallest change that keeps public APIs stable.",
  "expect": ["pin-dependency", "revert-last-commit", "stop"],
  "include": { "logs": ["build"], "vars": ["attempt"], "lines": 80, "maxBytes": 8192 },
  "timeoutSec": 1200,
  "fallback": { "afterSec": 900, "engine": "claude", "model": "sonnet" } }
```

```powershell
hancho-cli.exe bt wait --id <btid> --timeout-ms 600000   # waitForLLM(SV) / waitForLLM(Auto) + escalation packet
hancho-cli.exe bt resume --id <btid> --node pick-fix --answer "pin-dependency" --rationale "Keeps API, isolates the regression."
```

- Leave mechanical decisions to conditions, and use escalate only when a real judgment is needed.
- `expect` limits the allowed answers. `fallback` lets a worker decide instead if there is no answer. `timeoutSec` is the upper wait limit.
- `--rationale` is required. If you decide to stop, answer that way; do not force a success.

### `run_agent` (have an agent LLM do one task)

MCP `run_agent` (alias: `run_worker`) starts one agent, blocks until it finishes, and returns only the final result (`result`, `success`, `exit_code`, `state`, `total_tokens`, `cost_usd`, `stream_file`, `log_file`). Arguments: `cmd`, `name`, `cwd`, `timeout_sec`, `engine` (alias: `agent_type`; `claude` / `agy` / `opencode` / `auto`). If it is not done by `wait_ms`, use `wait_agent <id>` (alias: `wait_worker`) to keep waiting. For multiple steps, use a queue or a BT.
