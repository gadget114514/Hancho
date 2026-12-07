## Short glossary

- **job**: one command's worth of work. Required: `id` / `command` / `summary` / `timeoutSec`
- **direction / card**: one registration on the queue (one BT, or one `taskqueue add`). The virtual row in the list is `direction:<id>`. A task card is saved inside a task as a `planned` direction before it runs
- **exec / agent (BT node types)**: `exec` is a node where you write the command yourself; `agent` is a node that starts an LLM with `engine` + `model` (0.9.x aliases: `job` / `worker`)
- **agent / agent list**: a pair of `engine` + `model`. `llm list --list agent` shows the approved list (alias: `worker`)
- **peer / host (Chat)**: `peer` is a message counterpart; `host` is a Hancho on the LAN (`chat hosts`)
- **taskqueue**: a queue that arranges jobs in order, with dependencies
- **behavior tree (BT)**: a flow that changes its next step based on the previous result, written as one JSON
- **escalate**: the only point in a BT where the supervisor is asked to decide
- **triage**: a failed direction turned into one triage card, with the cause, candidates, and a recommendation
- **engine**: how an agent LLM is started (`claude` / `opencode` / `codex` / `agy`; more can be added in `engines.json`)
- **data-dir**: where logs, state, queues, and settings are kept. Choose one per project and keep it fixed

## Getting started in 5 minutes (this is enough to use it)

```powershell
hancho-cli.exe --version
hancho-cli.exe help --json      # when in doubt, start here. All commands and usage are output as JSON
```

### 1. Hand off one command and wait until it finishes

```powershell
hancho-cli.exe start --name build --cwd D:\work\proj --close-stdin --timeout 3600 `
  --wait --wait-ms 0 --json --cmd "cmake --build build --config Release"
hancho-cli.exe logs --id 1 --tail 80
```

### 2. Give one task to another LLM and receive only the result (MCP)

```json
{
  "name": "run_agent",
  "arguments": {
    "cmd": "opencode run --format json --model <provider/model> \"Summarize the test failures\"",
    "name": "summarize-failures",
    "cwd": "D:/work/proj",
    "timeout_sec": 1800
  }
}
```

The worker's raw log is kept in `stream_file`, and the supervisor receives only `result`.

### 3. Put ordered work into a queue

`jobs.json`:

```json
{
  "taskqueue": "main",
  "concurrency": 1,
  "jobs": [
    { "id": "build", "command": "cmake --build build --config Release",
      "summary": "Build Release binaries", "timeoutSec": 3600,
      "success": { "filesNewer": ["build/Release/app.exe"] } },
    { "id": "test", "command": "ctest --test-dir build -C Release --output-on-failure",
      "summary": "Run the test suite", "timeoutSec": 1800,
      "dependsOn": ["build"] }
  ]
}
```

```powershell
hancho-cli.exe taskqueue add --file jobs.json --taskqueue main
hancho-cli.exe taskqueue wait main --since 0 --timeout-ms 300000
hancho-cli.exe taskqueue list main --json
```

### 4. Work whose next step depends on the result goes in a BT

Examples: build fails → fix → rebuild; test fails → fix → re-test. Pass the whole plan in one go and Hancho runs it, so the supervisor does not have to wake up at every step.

```powershell
hancho-cli.exe bt validate --file plan.json
hancho-cli.exe bt start --file plan.json
hancho-cli.exe bt wait --id <btid> --timeout-ms 600000
```

To prepare a direction without running it, register the standalone BT under an already open task: `hancho-cli.exe bt register --file plan.json --task <taskId>` (MCP `bt_register` with `bt` or `file`, plus `task`). This creates a planned direction on the task and no jobs; a later `bt start` with the same definition reuses that direction.

### 5. Suspend / shut down at night when finished

```powershell
hancho-cli.exe power suspend  --after-job final-build --delay-sec 30   # sleep
hancho-cli.exe power shutdown --after-job final-build --delay-sec 30   # power off
hancho-cli.exe power status
```

When registering a job you can also add `"suspendWhenDone": true` / `"shutdownWhenDone": true` (with `suspendDelaySec` / `shutdownDelaySec`). If both are armed, shutdown takes priority.
