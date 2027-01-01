# Hancho

**[English](README.md) | [Japanese](README-ja.md)**

**Hancho** (班長, "foreman") is a dashboard for llm task management; thus a job foreman for AI coding agents on Windows: your LLM, or you, hands it work, and Hancho runs that work as real terminal processes, in order, with retries, on a dashboard you can watch.

Built around that one idea: a multi-agent process dashboard, a task queue with dependencies, timeouts and retries, behavior trees for multi-step plans, control from both **MCP** and the **CLI**, plus a standalone `WinConsoleServer` (`HanchoTerm` / `wct`) for interactive terminals. It treats `claude`, `opencode`, `codex`, build scripts and interactive shells alike.

The full MCP tool list is in [doc/mcp-tools.md](doc/mcp-tools.md).

Check the version with `hancho-cli.exe --version` (current: 0.12.12).

### Who is this for?

- **Windows developers who use LLM coding agents** (Claude Code, opencode, Codex, etc.) and want one supervising LLM to delegate work to other CLI agents running as worker processes.
- **People running long, parallel, or interactive jobs** — builds, test suites, dev servers, TUI agents — that must outlive the chat session, follow a fixed plan with dependencies and retries, or mix in non-Claude workers.
- **Anyone who wants to watch and steer** many agent terminals live on one dashboard, with timeouts, retries, dependencies, and logs that survive restarts.

**Probably not for you if** your tasks are short reasoning or code edits that LLM sub-agents already handle well. Token cost is now about the same either way; Hancho is designed for durability, deterministic control, and live visibility across long-running or multi-step jobs.

![Hancho Dashboard](doc/images/dashboardgraph.jpg)
![Hancho Dashboard](doc/images/dashboard.jpg)

The dashboard has an **execution monitor pane** below the process and task lists. It follows the selected process and shows its goal, what it is doing now, its TODO progress, job success condition, attempts and time limits, plus a plain-language activity history with elapsed times. JSON-streaming processes are marked `{}` in the process list.

![Architecture](doc/images/archimage.jpg)

---

## What it does

Hand Hancho one command, a queue of ordered jobs, or a whole behavior tree. It runs each step as a real terminal process with its own timeout, success check, retries, resource locks and logs, and reports the result back to your LLM. The supervisor LLM stays in charge of the plan; Hancho owns the processes.

### Execution Model: task → direction (指示) → job → attempt

Work is organized in four distinct hierarchical layers:
1. **`task`**: High-level goal or user request grouping multiple directions, jobs, and execution logs (`task create/update/show/list/note/close/reopen/delete/purge/wait`, MCP `task_*`).
2. **`direction` (`指示`)**: Work packages within a task, including behavior trees and planned task cards (`direction create/add/list/show/update/edit/delete/remove/move/run/redo/import/export/translate/takeover/force-state/close/reopen/purge`, MCP `direction_*`). All CRUD mutations are recorded in both the task log and audit log, and automatic IDs (`task_<N>`, `dir_<N>`) are persisted monotonically so deleted IDs are never reused. UI display labels and ID prefixes are configurable with `term`.
3. **`job`**: A concrete, single command queued in a task queue with strict timeouts, retry limits, success checks, and resource locks (`taskqueue add/list/get/retry/supersede/cancel/takeover/complete/pause/resume/graph/wait/purge/update`, MCP `taskqueue_*`). Validate a queue without registering it with `taskqueue add --dry-run`.
4. **`attempt`**: A single runtime execution of a job with isolated logs, events, and failure analysis records.

---

## Quick Start


1. Install hancho package. add the executable in your PATH.
2. Ask LLM, "you are supervisor LLM. define 'something' as task, execute the task by worker LLM via Hancho"


---
## Descriptions

### Supervisor status digest

`hancho-cli status --brief --json` gives a supervising LLM one compact block instead of four separate list calls:

```text
{
  "counts": {"tasks_open": 1, "jobs_running": 1, "jobs_failed": 1, "triage_pending": 1},
  "tasks": [{"id": "task_...", "state": "running", "title": "...", "jobs": {"total": 3, "running": 1, "failed": 1, "blocked": 0}}],
  "jobs": {"running": [...], "blocked": [...], "failed": [...], "waiting": [...]},
  "trees": [{"id": "bt-...", "state": "waitingForLlm", "current_node": "ask-user", "summary": "..."}],
  "triage": {"counts": {"pendingTask": 1}, "cards": [...]},
  "last_failure": {"job": "...", "failure_class": "exit_nonzero", "summary": "...", "suggested_action": "retry"}
}
```

- `--limit <n>` caps each list (default 20, or 5 with `--brief`). `--brief` keeps ids, states and one-line summaries; the full form also carries timestamps, detail and estimates. `truncated` reports how many items were left out.
- `--fields counts,jobs.running,last_failure` keeps only the JSON fields you need (dot paths work; `ok`, `error` and `hint` are always kept).
- `status` is its own command; `list` remains the process list.
- Long polls report what changed. `taskqueue wait` adds `timedOut`, `rev` and `changes` (changed jobs and removed ids since the wait started). `bt wait` adds `eventSeq` and `changes` (recent tree events); pass `--since-event-seq <n>` to continue from the previous reply.
- One wait can watch several behavior trees. `bt wait --all` (or `--ids a,b`, `--taskqueue <q>`; MCP/IPC `bt_wait_many`) returns as soon as any tree finishes or waits for a decision: `ready` lists every such tree (with its escalation packet) and `others` gives the rest as id/state/version. Pass both back as `--since-map '{"<id>": <version>}'` and a tree you have already seen does not return again. `--follow` keeps waiting and prints one JSON line per change until every tree has finished, for a line monitor such as Claude Code's Monitor; without it the command exits on the first change, which suits a background shell that wakes you when it ends.

### Direction & Task Card Workflow

Large tasks are split into cards (planned directions) inside a task:
- **Add / Import**: Add individual cards via `hancho-cli direction add --task <id> --number <num> --title "..." [--after <n1,n2> | --after-planned <n1,n2>]` (`--after` auto-runs independent cards once all dependencies succeed; `--after-planned` waits for an explicit `direction run`) or batch import from Markdown files via `direction import --task <id> --file <md> [--translate-cards <all|title|off>]`.
- **Run Ready Cards**: Advance dependency-satisfied cards with `hancho-cli direction run --ready --task <id> [--max <n>]` (or run a specific card with `direction run <num>`).
- **Rescue & Redo**: Rescue failed, cancelled, or closed cards with `hancho-cli direction redo <num> --task <id> [--run] [--force]`, creating an explicit superseding `<number>-r<n>` card.
- **Supervisor Takeover**: When the supervisor does a planned card itself instead of running its BT, call `hancho-cli direction takeover <num|dir_id> [--task <id>] --reason "..."`; the card shows running in the dashboard, and `direction close <num|dir_id> --result succeeded|failed --reason "..."` records the result so dependent cards can proceed. MCP: `direction_takeover`.
  - For a card that waits at its gate, answer `bt resume --id <btid> --node <gate> --answer takeover --rationale "..."`: its tree ends, the card stays running in your hands, and the cards behind it start only after `direction close --result succeeded`.
  - For a card that has started but waits at no gate, cancel its tree (`bt cancel --id <btid>`), take the failed job over (`taskqueue takeover --id <jobId> --reason "..."`), and finish with `taskqueue complete` and `direction close`. Record the takeover before the work starts, so that the dashboard shows who does it.
- **Force State / Fix a Wrong Result**: `hancho-cli direction force-state <num|dir_id> [--task <id>] --state <state> [--result succeeded|failed|ignored] [--reason "..."] [--clear]` overrides a direction's computed state when an old job or a leftover failed BT row hides the real outcome. Closed directions show their final result, and a closed or forced direction no longer exposes the leftover BT row; `--clear` returns to the computed state.
- **Export & Translate**: Export task cards back to Markdown with `direction export --task <id> [--lang <en|ja|es>]`, and translate stored non-English cards with `direction translate --task <id>`.
- **UI Technical Terms (`term`) & Authoritative ID Prefixes**: Display labels and optional UI ID prefixes (any JSON-safe UTF-8 including emojis) for `task`, `direction`, `card`, and `job` can be customized on the UI only via Settings → Terms, `hancho-cli term [show|set|reset]`, or MCP `term` (detail views always show both the display ID and canonical ID). Separately, Settings → ID Prefixes (`config.json` `id_prefixes`) lets you configure the authoritative stored ASCII prefixes (`task_` / `dir_` / `card-` / `job_`) for newly created records without affecting existing IDs. All APIs stay strictly canonical, reserved Hancho terms cannot override a different slot, and Supervisor LLM notifications (`llm_ui_terms`) are preserved separately from manual Settings (`ui_terms`) with configurable priority (`hancho` / `manual` / `llm`).

- **Chain whole tasks**: `task create` / `task update --after <task1,task2>` starts a task's planned cards by themselves once every listed task has succeeded (`--after-planned` waits for `direction run`; `--clear-after` removes the prerequisites). `task show <id>` shows what a task still waits for.
- **Closing by hand moves the work on**: A card or task closed as `succeeded` (`direction close`, `task close`, `direction force-state`, or a triage decision) starts the `--after` cards and tasks behind it. Take those over first if you want to do them yourself.

### Recovery: What Hancho Decides and What It Asks

Hancho handles what it can decide from its own records. The supervisor LLM decides what needs the goal.

- **Every waiting job has a reason.** A job that cannot start shows `hold_reason` (paused or full queue, engine limit, held resource, dependency, scheduled retry) in `taskqueue get` / `list`, `task show <id> --why`, `bt get --compact`, the dashboard and the Web UI. A card whose jobs are all held shows `waiting`, not `running`.
- **Stopped work does not stay "running".** When a running tree cannot move for 60 seconds, Hancho fails the step once as `stalled` with the reason, and the card's gate asks the supervisor. Work that somebody paused is never escalated.
- **A timeout is not a success.** A build or test that runs out of time is `timeout`, and the card goes to its gate. Set the limits with `buildTimeoutSec` / `testTimeoutSec` in `task create --card-defaults` or in a card's `--params`, and repeat only that step with `bt retry --id <id> --from build|test`.
- **Bounded automatic retries.** A locked build output repeats only the build, once. A build or test error goes back to the agent once; the same failure twice ends the card.
- **Pause and resume match.** `bt pause` also pauses the tree's queue. `bt retry`, `bt resume` and `direction run` resume it only when that tree's own pause stopped it; otherwise they are refused with the command to use.
- **Start conditions say what Hancho really knows.** A dependency (`dependsOn: [{"id": "build", "on": "checkFailed"}]`, `taskqueue link --on ...`) starts the next job on `checkPassed` (default; older name `success`), `checkFailed` or `done` (either way). "Check" means the job's `success` settings: exit code, files, tests, the report's `Status` line. Hancho does not judge whether the work itself is right; the supervisor LLM decides whether a closer look, such as a review job, is worth its cost. A `checkFailed` job that is not needed is shown as skipped, not as failed.

### Modernized Behavior Tree Nodes (exec & agent)

Behavior tree leaf types are aligned around modern terminology:
- **`exec`**: Runs a single OS command (alias: `job`).
- **`agent`**: Delegates work to an LLM agent with engine, model, and automatic engine switching (alias: `worker`).
- **`task`**: Runs a whole Hancho task as one step, card by card, or only waits for it (`mode: "wait"`). Start from `bt template task-orchestrator` to run several tasks in order with a gate when one fails.
- **`taskgraph`**: Runs several Hancho tasks by their dependencies (`after`) and takes the result of the last one (`goal`). The dependencies are saved with the tree and survive a Core restart.
- Saved workflows can be registered as named **routines** (`routine list/show/run/save/check/ask/approve/reject`) and executed repeatedly with unique run IDs without LLM intervention. Each run is one direction under a task: pass `--task <id>` (`routine_run` MCP: `task`) to attach it to an existing open task, or omit it to have Hancho create a task automatically. A routine can also start **periodically** (at an interval, every day, or on chosen weekdays): `routine schedule <name> --daily 09:00`. `routine history` and `routine log` show past runs and their job logs. See [Behavior Trees & Routines](skills/hancho/reference/04-behavior-tree.md).
- A standalone BT definition can be registered without starting it: `hancho-cli bt register --file plan.json --task <id>` (MCP `bt_register`). No jobs are created, and the UI displays it as **Standby** (`待機`, with its own color slot in Settings → Colors) to distinguish it from unstarted task cards (**Planned** / `予定`). A later `bt start` with the same definition reuses the direction.
- Running or planned trees can be structurally edited node-by-node without rewriting the entire JSON:
  - `hancho-cli bt append --id <id> [--node <parent>] --bt '<node_json>'` (MCP `bt_append`): append a child node to a composite (defaults to `root`).
  - `hancho-cli bt insert --id <id> --after <node> --bt '<node_json>'` (MCP `bt_insert`): insert a sibling node immediately after `<node>` in its parent composite.
  - `hancho-cli bt replace --id <id> --node <node> --bt '<node_json>'` (MCP `bt_replace`): replace a non-running node (node `type` and subtree structure may change).
  - `hancho-cli bt prune --id <id> --node <node>` (MCP `bt_prune`): remove a single non-running child node from a composite without deleting the whole tree (distinct from `bt remove --id <id>`, which removes the entire tree).

### Dashboard & UI Highlights

- **3-Row KPI Cards & Settings KPI Tab**: The dashboard features dedicated KPI rows for Processes, Tasks, and Jobs. Each row can be shown or hidden independently via the **KPI** tab in the Settings dialog (`Show Process KPI row`, `Show Task KPI row`, `Show Job KPI row`).
- **Routine Management Dialog**: The `Routines` (`ルーチン`) button on the toolbar opens the Routine Management dialog (`IDC_BTN_ROUTINES`) to inspect definitions, view run history, check stale inputs, and trigger runs.
- **Settings > Routines tab**: Manage routines and their periodic start in one place. The top half lists the routines with the next start and the last result, and edits the schedule (interval, every day, chosen days, and an option to run once after a missed time). The bottom half shows the run history (manual or scheduled) and the steps and job logs of the selected run. Schedules work while the Core is running.
- **Task List Collapse All (`全部閉じる`) & Stable Expand State**: The `Collapse All` (`全部閉じる`, `IDC_BTN_COLLAPSE_ALL_TASKS`) button on the toolbar collapses all task and direction groups. Expanding or collapsing groups is preserved stably across background refresh ticks and queue updates (`taskExpandedOverrides`).
- **Chat peer filter & reply header**: The Chat window has a peer filter above the message list, so messages can be shown for one peer at a time. A reply's header also shows the peer's host when the nickname differs from the host name. Jobs that answer chat messages are shown in the task and job lists; `chat handler --hidden-jobs on` hides them.
- **Resource locks through junctions**: Lock paths are compared as written. Turn on `resource_resolve_links` in Settings (off by default) to compare the real path behind a junction or symlink too.
- **WinConsoleServer connect address**: When the remote listener is enabled, the WinConsoleServer GUI shows the host:port addresses clients can connect to (the machine's LAN IPv4 addresses when listening on a wildcard address), updating as the port or the remote checkbox changes.

For CI pipelines (Jenkins, GitHub Actions self-hosted runners), see [CI Guide](doc/ci.md): opt-in `run --ephemeral`, `run --bt`, `--wait-scope direction`, `--cancel-on-exit`, `--follow`, `--logs-dir`, `--report-output`, `--timeout`, `HANCHO_AUTOSTART`, and `HANCHO_NO_DIALOGS`. Without those flags, interactive defaults remain unchanged. With `--host <name>`, `run --file` and `run --bt` go to that remote core and `--logs-dir` fetches the job logs from it; `--ephemeral`, `--seed-from`, `--triage` and `--cancel-on-exit` are local-core only and are rejected together with `--host`.

In v0.10.0, terminology was aligned around `task` → `direction` → `job` → `attempt`, `exec` / `agent` BT nodes, `agent` lists, `peer` / `host` in Chat, and `run_agent` / `agent stream|probe|health` (with all 0.9.x names kept as aliases; see [doc/terminology.md](doc/terminology.md)). Note: rolling back to 0.9.x drops lineage/task/direction links and 0.9.x cannot run BTs written with `exec`/`agent`.

### Executables

| File | Description |
| :--- | :--- |
| `Hancho.exe` | Main entry point. With no arguments (or `gui`) it starts or attaches to the core and opens the dashboard; it also hosts the CLI and MCP commands. |
| `HanchoDashboard.exe` | Dashboard role process. Created next to `Hancho.exe` on first launch so Task Manager shows it separately; it uses the app icon and keeps the classic tray icon. |
| `HanchoCore.exe` | Standalone headless core executable (process manager, task queue, behavior trees, IPC, WebUI, IPMsg; no PTY/terminal dependencies). |
| `HanchoChat.exe` | Chat (IPMsg) dialog, built as its own binary with the chat icon. Open it with `Hancho.exe chat` (or `ipmsg`). |
| `WinConsoleServer.exe` | Standalone WCSP terminal server (ConPTY sessions, replay, remote terminal listening). Runs in the system tray with a management GUI (connections, active PTY sessions, `config.json` settings; `--gui` opens the window, `--headless` skips tray/GUI). Launch or focus it from the dashboard's `WCS` button. |
| `HanchoTerm.exe` | Standalone tabbed WinConsoleServer (WCSP) terminal client. The dashboard's `[>_]` button auto-starts `WinConsoleServer.exe` if needed and launches it; connects directly via `%LOCALAPPDATA%\WinConsoleServer\endpoint.json` or `--host/--port/--token`. |
| `hancho-cli.exe` | Console CLI for scripts and MCP clients: task queue, behavior trees, triage, memory, worker engines, exports and more. (`start --pty` / `--mode pty` were removed; use `WinConsoleServer.exe` + `HanchoTerm.exe` or `wct.exe`.) |
| `wct.exe` | Console WCSP terminal client for the current terminal window. `wct` opens a local shell on `WinConsoleServer.exe`; `wct <session-id>` reattaches to a retained WCSP session; `--remote <name>` reads `%LOCALAPPDATA%\WinConsoleServer\remotes.json`. |
| `OpenConsole.exe` | ConPTY support host shipped next to `WinConsoleServer.exe`; it is not launched by hand. |

`conpty.dll` is the matching ConPTY library for `WinConsoleServer.exe`; keep it next to `WinConsoleServer.exe`.

### Network ports
- **WebUI (browser dashboard)**: TCP **9138** by default. It listens on `127.0.0.1` unless the exposure scope is LAN, in which case it binds `0.0.0.0`; token authentication is always required.
- **WinConsoleServer (WCSP)**: TCP **9139** by default when `WinConsoleServer.exe --remote` is used (standalone server, independent of `HanchoCore.exe`). The local listener uses an ephemeral loopback port published in `%LOCALAPPDATA%\WinConsoleServer\endpoint.json`.
- **Chat (IPMsg)**: UDP and TCP **2426**, off by default.

## Using the Hancho skill

`skills/hancho/SKILL.md` teaches an AI agent how to drive Hancho well: the supervisor / Hancho / worker model, the one-command-per-job rule, `start` vs. task queues vs. behavior trees, `run_worker`, triage, Chat, memory and the common mistakes. It is a normal agent skill (Markdown only), so no build step is needed.

**1. Install Hancho first.** Install the release, then make `hancho-cli.exe` reachable on `PATH`. Optionally register the MCP server once per project:

```powershell
hancho-cli.exe --version
hancho-cli.exe mcp install --client opencode   # or --client claude
```

**Data directory per project.** Hancho picks its data directory (logs, state, task queues, BTs) in this order: `--data-dir`, then the `HANCHO_LOG_DIR` environment variable, then `<folder of the exe>\logs`. It does not look for `.hancho` in the current folder by itself. So an MCP server registered for all projects without `--data-dir` (for example in the user scope of Claude Code) makes every project share `%LOCALAPPDATA%\Programs\Hancho\logs`.

To give one project its own data directory, register the server for that project under the same name `hancho`. Claude Code uses the narrowest scope that has the name (local > project > user), so the user-scope entry stays for other projects:

```powershell
# project scope: writes .mcp.json in the current folder (shared through git)
hancho-cli.exe mcp install --client claude --data-dir .hancho

# local scope: only you, only this project (kept in ~/.claude.json)
claude mcp add hancho --scope local -- "$env:LOCALAPPDATA\Programs\Hancho\Hancho.exe" mcp --data-dir D:\path\to\project\.hancho
```

- In `.mcp.json`, which goes into git, keep the relative `.hancho` so the file works on every clone. A relative path resolves against the folder the MCP client starts the server in, which is normally the project root; start the agent there. In the local scope, which is per machine and not in git, an absolute path is safe.
- `.hancho/` holds logs and state, so keep it out of git (this repository ignores `.hancho/*` and only keeps `.hancho/routines/`).
- Restart the agent session after changing the registration. Claude Code asks once before it uses a server from `.mcp.json`.
- Pass the same `--data-dir` to direct `hancho-cli` calls in that project.
- A different data directory is a separate Hancho: its own task queues, BTs, history and dashboard. Jobs in the old directory are not moved, so switch when nothing is running there.

**2. Put the skill where your agent looks for skills.** From this repository (after the setup, the same folder is at `%LOCALAPPDATA%\Programs\Hancho\skills\hancho`):

```powershell
# opencode: project scope
New-Item -ItemType Directory -Force .opencode\skills | Out-Null
New-Item -ItemType Junction -Path .opencode\skills\hancho -Target (Resolve-Path skills\hancho)

# opencode: global scope (all projects)
New-Item -ItemType Directory -Force "$env:USERPROFILE\.config\opencode\skills" | Out-Null
New-Item -ItemType Junction -Path "$env:USERPROFILE\.config\opencode\skills\hancho" -Target "D:\path\to\Hancho\skills\hancho"

# Claude Code: project scope
New-Item -ItemType Directory -Force .claude\skills | Out-Null
New-Item -ItemType Junction -Path .claude\skills\hancho -Target (Resolve-Path skills\hancho)

# FreeHand: project scope (.agents\skills is one of the folders FreeHand reads)
Remove-Item -Recurse -Force .agents\skills\hancho -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force .agents\skills | Out-Null
New-Item -ItemType Junction -Path .agents\skills\hancho -Target (Resolve-Path skills\hancho)
```

FreeHand reads skills from `~/.freehand/skills` and, in a trusted repository, `.agents/skills` and `.freehand/skills`. This repository ships a small pointer at `.agents/skills/hancho/SKILL.md`; the junction above replaces it when you want a single source of truth.

A plain copy of the `hancho` folder works too; a junction keeps one source of truth. On opencode, adding `"skills": ["./skills"]` to `opencode.json` is an alternative to linking.

**3. Restart or reload your agent, then just ask.** The skill is advertised by its description, so requests like "build this with Hancho", "run these steps as a queue", or "delegate this to a worker LLM" load it automatically. In opencode you can also name it directly with `@hancho`.

The skill starts with `hancho-cli.exe help --json`, so the commands it shows always come from the installed version rather than a stale list.


## Documentation

| Document | Contents |
| :--- | :--- |
| [Docs index](doc/README.md) | Index of the documents under `doc/` |
| [Behavior Tree & Direction Spec](doc/bt-spec.md) | Authoritative specification of `direction` and Behavior Tree definitions |
| [Terminology](doc/terminology.md) | Glossary: `task`, `direction`, `job`, `attempt`, `exec` / `agent` (Japanese: [terminology-ja.md](doc/terminology-ja.md)) |
| [MCP Tools](doc/mcp-tools.md) | Full MCP tool list, default advertised starter set, and `HANCHO_MCP_TOOLS` |
| [CI Guide](doc/ci.md) | Opt-in CI flags and environment variables for Jenkins / GitHub Actions (Japanese: [ci-ja.md](doc/ci-ja.md)) |
| [Event Schema](doc/schema/README.md) | `hancho.event/1` JSON Schema and normalized stream events (Japanese: [README-ja.md](doc/schema/README-ja.md)) |
| [Task Lifecycle](doc/task-lifecycle.txt) | State lifecycle diagram for `task` / `direction` / `job` / `attempt` |
| [Demo / Deterministic Mode](doc/demo.md) | Fixed-time deterministic mode for regression tests and screenshots |
| [Hancho skill](skills/hancho/SKILL.md) | Agent skill and reference guides for CLI, queues, BTs, routines, triage, memory, and Chat (Japanese: [SKILL-ja.md](skills/hancho/SKILL-ja.md)) |
| [tools/ww](tools/ww/README-ww.md) | Optional, independent task-card runner template (not part of Hancho) |

---

## Icons

The application icons are modeled on the character "Telephone Cat" (電話猫, Denwa Neko) by Kumamine. The face portion uses Kumamine's character "Telephone Cat".

## Release Notes

- **v0.11.0 and later**: [GitHub Releases](https://github.com/gadget114514/Hancho/releases)
- **v0.10.15 and earlier**: [doc/release-notes.md](doc/release-notes.md)
