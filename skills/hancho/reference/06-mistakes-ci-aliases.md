## Common mistakes

- Chaining commands (`cmd1 && cmd2`) → rejected. Split into jobs and connect with `dependsOn`.
- Forgetting `summary` or `timeoutSec`.
- Polling in a loop → use the `* wait` commands.
- Using `start` for work that needs retries or success checks → use a queue.
- Different data-dir on each call → pass the same `--data-dir` every time.
- Deciding that exit 0 alone means the artifact exists → add `success.filesNewer`.
- Using `kill_process` to stop a queue run → use `taskqueue_cancel`.
- Trying to fix an LLM response wait with pause → pause only stops execution. For an escalate, answer it or use `bt retry`; for an LLM-side failure, fix the cause and use `taskqueue retry`, or cancel if that is not possible. Resuming continues the same request.
- Adding a job or card again because it does not start → read `hold_reason` (`taskqueue get <id>`) or `task show <taskId> --why` first. Usually a queue is paused or full.
- Running the whole card again after a build or test timeout → raise `buildTimeoutSec` / `testTimeoutSec`, then `bt retry --id <btid> --from build` (or `test`).
- Calling `bt retry` on a tree that waits for an answer → refused. Answer with `bt resume`.
- Using `start` for `opencode run` that never finishes → add `--close-stdin`.
- Starting a coding agent and waiting tens of minutes for a one-character fix → use `quickfix`.
- Having the supervisor edit files directly → have it issue replacements, patches, or jobs, and leave application to Hancho.
- Changing models on your own → record the human approval with `taskqueue update --approve-model-change --reason "..."`.
- Forgetting hang guards when writing a BT → start from `bt template resilient-agent`, make `bt validate --strict` report zero warnings, then `bt start` (choose agent / consult candidates from `llm list --list agent`; get approval if not yet approved).
- Giving up on delegation after a worker hangs and writing the code yourself → record it first with `taskqueue takeover --id <id> --reason "..."` (for a BT, `bt resume --answer takeover --rationale "..."`), then implement.
- Doing a planned card yourself instead of running it → record it first with `direction takeover <number|dir_id> --reason "..."`, then `direction close <number|dir_id> --result succeeded|failed --reason "..."` when done.
- Restarting the core to reload cards or tasks after an external edit or review → unnecessary. Re-import the Markdown with `direction import` or read them with `direction list/show` / `task show/list`; direction records edited under `<data-dir>/directions/` and task records under `<data-dir>/tasks/` are reloaded while the core runs.
- A card that is really done still shows failed because an old job or leftover BT row wins → `direction force-state <number|dir_id> --state succeeded --reason "..."` (use `--clear` to return to the computed state).
- The only exception to "the supervisor does not write code itself" is this recorded takeover (`takenOver` / `direction takeover`). Doing it quietly is forbidden.

## Running in CI (all opt-in)

Unless you pass the CI options or environment variables, the default behavior (automatic GUI start, waiting for the whole queue, and jobs continuing after `hancho-cli` exits) does not change. For details see `doc/ci.md` / `doc/ci-ja.md`.

- **Disposable core (recommended)**: `hancho-cli run --ephemeral --file jobs.json` (or `--bt plan.json`). `--seed-from <dir>` carries over settings, and triage is disabled without `--triage`. Because it is wrapped in a Job Object, the core and its jobs end immediately when CI is aborted.
- **Shared core**: `HANCHO_AUTOSTART=off` (or `--no-autostart`), `HANCHO_NO_DIALOGS=1`, and `--wait-scope direction --cancel-on-exit`.
- **Progress, logs, reports, and time limits**: `--follow` (one line of progress at a time, plus the last 20 lines on failure), `--logs-dir <dir>`, `--report <junit.xml>` + `--report-output` (`<system-out>` output), `--timeout <seconds>` (cancels and exits with code 2 when exceeded), `--task <id>`.
- **Headless auto start**: `HANCHO_AUTOSTART=headless` (or `off` / `gui`).
- **Remote core (`--host <name>`)**: `run --file` / `run --bt` go to that remote core, and `--logs-dir`, `--report-output` and `--follow` read the job logs from it (`taskqueue_log_read`). A log that cannot be read gives a warning on stderr. Commands that wait (`wait`, `taskqueue wait`, `bt wait`, `start --wait`) wait as long as they ask for; only the connection itself is limited to 15 s. If the connection is lost after a request was sent, Hancho does not send it again, because it may have been carried out. `--ephemeral`, `--seed-from`, `--triage` and `--cancel-on-exit` are local-core only and are rejected together with `--host`.

## Aliases (up to 0.9.x)

For backward compatibility, the following old names are still accepted as aliases:

- BT node `type`: `exec` ← `job`, `agent` ← `worker` (`defaults.exec` / `defaults.agent` ← `defaults.job` / `defaults.worker`; template `resilient-agent` ← `resilient-worker`)
- LLM list: `--list agent` ← `--list worker`
- List virtual rows: `direction:<id>` ← `group:<id>`
- CLI / MCP: `run_agent` ← `run_worker`, `agent stream/probe/health` ← `worker stream/probe/health`, argument `engine` ← `agent_type`
- Chat: `chat hosts` ← `chat peers`, `--from-peer` / `--to-peer` / `--audience peer` ← `--from-agent` / `--to-agent` / `--audience agent`, JSON `flow` ← `direction`
