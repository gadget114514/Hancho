---
name: hancho
description: Use Hancho (hancho-cli.exe / MCP) as the foreman between a supervisor LLM and worker CLIs: create a task, split work into directions/cards, delegate long or noisy commands, hand one job to a worker LLM, queue steps with dependencies and retries, branch on results with behavior trees (wait on many at once), and read jobs, logs, triage, memory and usage. Read this skill before submitting work.
---

# Hancho — the "foreman" between supervisor and workers

Hancho (班長, "squad leader") is the on-site foreman for AI agents on Windows. You, the supervisor LLM, declare the plan, and Hancho runs and monitors it as real terminal processes. It takes care of timeouts, killing the process tree, logs, success checks, retries, dependencies, and the dashboard.

Run `hancho-cli.exe help --json` first: it always reflects the installed version, while this skill can lag behind it.

## The cast in 30 seconds

```text
User
  │ talks
  ▼
Supervisor LLM (you)        … decides the plan, registers work, decides the next step from results
  │ hands work over via hancho-cli / MCP
  ▼
Hancho (foreman)            … starts, monitors, timeouts, logs, success checks, retries, records
  │ 1 job = 1 command
  ▼
worker                      … the child process that does the actual work
                              (claude / opencode / codex / agy / builds / tests / scripts)
```

| Role | Who | What it does |
| :--- | :--- | :--- |
| **supervisor** | The LLM talking with the user (you) | Decides the steps and success criteria, registers jobs, and decides the next step from results. Does not do the work itself |
| **Hancho** | `hancho-cli.exe` / `Hancho.exe` | Owns the processes. Timeouts, tree kill, logs, success checks, retries, dependencies, dashboard |
| **worker** | Another LLM CLI, a build, or a test | Runs one command per job and leaves artifacts and logs |

**Benefits of putting Hancho in between**

- The worker's long logs do not enter the supervisor's context (only the result comes back)
- Work continues even if the chat is cut off (Hancho owns the processes)
- Hancho verifies whether it succeeded (it does not rely on the LLM's self-report)
- Failures are recorded and lead to re-runs, triage, and learning (memory)

## Which one to use (when in doubt, go from the top)

| What you want | Use |
| :--- | :--- |
| One command only (build, test, install, dev server) | `start` / MCP `start_process` |
| A one-character fix or a simple string replacement | `quickfix` (does not use an LLM) |
| Split a large request into cards and advance them in order | `task create` → `direction add` (or `direction import`) → `direction run --ready` |
| Start a task only after other tasks succeeded | `task create --title "..." --after <task1,task2>` (its cards start by themselves; `--after-planned` waits for `direction run`) |
| Run whole tasks as steps, and branch when one fails | A BT with `task` nodes: start from `bt template task-orchestrator --json` ([04-behavior-tree](reference/04-behavior-tree.md)) |
| Reload cards or tasks after an external edit or review | Re-import the revised Markdown (`direction import`) or read them back with `direction list/show` / `task show/list`; the running core picks up changed `<data-dir>/directions/*.json` and `<data-dir>/tasks/*.json` automatically. Never restart the core just to reload cards or tasks. |
| Do a planned card yourself instead of running its BT | `direction takeover <num\|dir_id> --reason "..."` → do the work → `direction close <num\|dir_id> --result succeeded\|failed --reason "..."` (the card shows running, not planned) |
| Do the work of a started card yourself (its step failed) | At its gate: `bt resume --id <btid> --node <gate> --answer takeover --rationale "..."` → do the work → `direction close`. No gate waiting: `bt cancel --id <btid>` → `taskqueue takeover --id <failedJobId> --reason "..."` → do the work → `taskqueue complete` → `direction close`. Record it before you start: see "When you do the work yourself" in `reference/02-supervisor-rules.md` |
| A card shows the wrong state (old job / leftover BT row hides the real result) | `direction force-state <num\|dir_id> --state succeeded\|failed\|... [--result ...] [--reason "..."]` (add `--clear` to return to the computed state) |
| Start a task / register work as a task | Create the task first with `task create --title "..." --intent "..."`, then attach that id to every submission: `routine run --task <id>`, `bt start --task <id>`, `taskqueue add --task <id>` (MCP: `task`). Never submit without a task. |
| Multiple steps with order and dependencies | `taskqueue add` + `taskqueue wait` |
| Run a step only when the previous one passed / failed its checks | `dependsOn: [{"id": "<job>", "on": "checkPassed"}]` (default) / `"checkFailed"`; `"done"` = either way. Passed checks do not prove the work is right: you decide whether to look closer ([03-commands](reference/03-commands.md)) |
| The next step changes based on the previous result (branching, fix loops, if/else) | `bt start` + `bt wait` / `bt resume`; for several trees, one `bt wait --all` (MCP `bt_wait_many`) instead of one wait per tree |
| Wait for a server or REPL to print a ready line | `wait --wait-for <regex>` / `send --input "..." --wait-for <regex>` (MCP `wait_process` / `send_process_input` with `wait_for`) |
| Several small independent commands in one job | `batch` in a job or `exec` node (parallel inside one job/attempt) |
| Read a huge log without flooding the context | `logs --id <n> --digest` / `taskqueue get <id> --digest` (or `--lines A-B`) |
| The same routine work every time (build plus full smoke test, etc.) | `routine run <name>` (no need to rewrite the BT). It becomes one direction under `--task <id>`, or under a new task created automatically when omitted (MCP `routine_run`: `task`). |
| Start a routine periodically / see its past runs and logs | `routine schedule <name> --daily 02:00` (or `--every <min>`, `--weekly mon,fri --at HH:MM`) → `routine schedules`; `routine history <name>` / `routine log <name>`. Only when the user asks for a schedule. |
| Have an LLM create a routine from words / have an outdated routine fixed | `routine ask "..."` → `routine show` → `routine approve` (a proposal cannot run until approved) |
| Temporarily stop execution (without fixing the cause) | `taskqueue pause-job <id>` / `taskqueue pause <name>` / `bt pause --id <id>` (resume with resume) |
| Something does not start, or you want to know what it waits for | `task show <id> --why` / `taskqueue get <id>` (`hold_reason`) / `bt get --id <id> --compact` (`waiting:` line) |
| Repeat only the failed step of a card | `bt retry --id <id> --from build\|test` (the agent's finished work is kept) |
| Have a worker LLM do one task and get only the final result | MCP `run_agent` |
| An interactive TUI (opencode / claude without `run`) | `WinConsoleServer.exe` (`--headless` / `--gui`) + `HanchoTerm.exe` / `wct.exe` (`start --pty` was removed) |
| Sleep / shut down the PC after a night batch | `power suspend` / `power shutdown --after-job <id>` |

**When in doubt**: start with `start` for one command. When order matters, use a queue. If the result decides the branch, use a BT. Do not add jobs one by one by hand to watch how they go; that is what BTs are for.


## Before you submit any work

Read `reference/02-supervisor-rules.md`. It holds the contract: 1 job = 1 command, the required fields, English summaries and cards, the result-file format, real success checks, and no polling.

Validate before you register:

- `taskqueue add --file jobs.json --dry-run --json` for queues, and `bt validate --strict` for trees. Start new trees from `bt template resilient-agent --json` so the hang guards are built in.
- Create the task first (`task create`), then pass `--task <id>` to every `taskqueue add` / `bt start` / `routine run`.
- Read results with `--digest` / `--summary`, and wait with `wait` / `wait_for`; never poll.

## Reference files (read only what you need)

| File | Contents |
|---|---|
| `reference/01-getting-started.md` | Five worked examples: one command, MCP agent, queue, BT, suspend/shutdown |
| `reference/02-supervisor-rules.md` | The rules, when a worker fails or hangs, tips for the supervisor, how to write a worker |
| `reference/03-commands.md` | `start`, quickfix, tasks, directions and cards, translation, task queue, power |
| `reference/04-behavior-tree.md` | BT definition and node types, routines, `escalate`, `run_agent` |
| `reference/05-operations.md` | Triage, chat, investigation/memory/usage/export, MCP setup |
| `reference/06-mistakes-ci-aliases.md` | Common mistakes, running in CI, aliases |
