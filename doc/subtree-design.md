# subtree: a routine as one step of a tree

Design proposal written on 2026-12-31. **Not implemented.** Today a `subtree` node is refused with `subtree is not supported yet`.
Japanese version: [subtree-design-ja.md](subtree-design-ja.md). Once this is implemented, the usage moves to section 4 of [bt-spec.md](bt-spec.md) and this document keeps only the reasons.

## Goal

A routine can only run on its own, by name or on a schedule. This makes it a part that other trees can call.
Write "build and test" once, use it from any tree as one node, and fix it in one place.

## Decisions

| Item | Decision | Reason |
|---|---|---|
| What can be embedded | Approved routines only, by name | Same rule as today: a proposal cannot run. A tree file named directly would have no approval and no history |
| How it runs | As a separate child tree that the parent waits for | Node names and variables cannot clash. Run history and logs keep working as they are |
| Arguments | They override the `vars` of the child tree | A routine definition already has `vars`, which serve as defaults. No new format is needed |
| When the definition is read | When the node starts | A fix approved while the parent runs is used. The child tree keeps the definition it ran with |
| Running again | Every start creates a new child | `retry` and `repeat` really run it again, unlike a `task` node, which does not rerun a finished task |
| When the parent stops waiting | The child is stopped too | The child runs only for its parent. A task is work of its own, so a `task` node still leaves its cards running |

Expanding the routine into the parent at start was rejected: node names and variables would have to be renamed, and the run would not appear in the routine's history.

## Definition

```json
{
  "type": "subtree",
  "id": "build",
  "routine": "build-and-test",
  "vars": { "config": "Release", "target": "${chosen}" },
  "timeoutSec": 1800
}
```

| Field | Meaning |
|---|---|
| `routine` | Name of the routine. Required. `${var}` is expanded |
| `vars` | Values for the child. `${var}` inside a value is expanded with the **parent's** variables |
| `timeoutSec` | Time limit. Without it, only `maxWallSec` of the parent and of the child apply |

The routine is looked up from the `cwd` of the parent tree (project first, then data), as `routine run` does today.

### Rules for arguments

- Only names listed in the routine's `vars` can be passed. Any other name fails with `subtree_error`, so a typing mistake is noticed.
- A value that must be passed has the default `null` in the routine. Starting without it fails with `subtree_error`. `routine run` and scheduled runs refuse it for the same reason.
- Names starting with `bt.` cannot be passed. `bt.unattended` is inherited from the parent automatically.
- The child sees no other variable of the parent.

### Result

| How the child ends | Node | Failure class |
|---|---|---|
| `succeeded` | Succeeds | — |
| `failed` | Fails | `subtree_failed` |
| `cancelled` (somebody stopped the child) | Fails | `cancelled` |
| Past `timeoutSec` | Fails, and the child is stopped | `timed_out` |
| Cannot start (see below) | Fails | `subtree_error` |

`subtree_error` covers: no such routine, not approved, wrong arguments, a loop, too deep, an invalid child definition.

The failure summary names the node that failed in the child and its class (for example `build-and-test: test failed (exit_nonzero)`).
The child's class is not passed on as it is, so that a `catch` in the parent can tell it from a failure of the parent's own command.

Variables for the parent:

- `${<node>.btId}`: id of the child tree
- `${<node>.state}`: end state of the child
- `${<node>.output.<name>}`: a variable of the child. Only names listed in `outputs` of the routine definition (a new array of names)

## Loops and depth

- The parents are followed upwards. If the same routine (compared by the path of its definition file) is found, the child does not start. This refuses both A → B → A and A → A.
- At most 5 levels.
- Saving a definition does not check this. The called routine can change later, so only the check at start is reliable.

## How it works

It has the same shape as the `task` node: `BehaviorTree` only records the wait, and `BtManager` acts outside `mutex_`.

1. When the node starts, `launchSeq` goes up by 1, and the child id is fixed and saved as `<parent id>-<node>-<launchSeq>`.
2. A pass of `BtManager` (at the interval of `RunTaskNodePass`) looks for the child with that id. It starts the child if there is none, and reads its state otherwise.
3. When the child has ended, its result is given to the node.

Because the id is saved first, a Core that stops right after the start finds the same child after a restart. The child never starts twice.
`launchSeq` is not reset by a retry, so ids do not repeat.

Reading a routine and recording its history is in `HandleRoutineRun` in `ipc_server.cpp`, which `BtManager` cannot use.
Preparing, starting and recording move into shared functions, and `BtManager` gets a handler to call. Scheduled runs already work this way.

The child tree stores `parent` (parent id, node, `launchSeq`, level).

### Stopping the child

`CancelSubtreeJobs` is called inside `mutex_`, so the child is not stopped there.
Instead, on each pass, **a tree that has a `parent` is cancelled when that node of the parent is not waiting for it**.

This one rule covers all of these:

- cancelling or removing the parent
- the end of a `timeout`
- a `parallel` that ends early
- `maxWallSec` of the parent
- a parent that had already ended when the Core came back

A grandchild stops on the pass after the child stopped.

### Pause

Pausing the parent pauses a running child. Resuming the parent resumes only a child that the parent paused.
The child records who paused it, like `bt:<id>` on a queue. A child that somebody had already paused stays paused.

### A child that waits for a decision

- An `escalate` in the child is shown as a wait of the child, as today, and is answered with `bt resume --id <child id>`.
- The parent stays `running`. `bt get` and `bt wait` of the parent report `waitingChild` (child id, node, who is asked), so whoever watches the parent notices.
- `bt wait` also returns when a child starts to wait for an answer.

### Queue

The child runs in the queue `routine-<name>`, as today. One job runs at a time, so two calls of the same routine in a `parallel` run one after the other.
The parent's node waits without taking a slot of a queue, so the two cannot block each other.

## Display and records

| Place | Behavior |
|---|---|
| History of the routine | One record, as today, with `"trigger":"subtree"` and the parent id |
| Task | The child belongs to the task of the parent. No new task is created |
| State of the task | **The child does not count.** Only the parent tree decides it |
| Dashboard | The child is shown one level below the parent's node, with a way to open it |
| Triage | A failed child creates no card. When the parent fails, its card leads to the log of the child |
| `bt list` | Children are hidden by default and shown with `--all` |

Leaving the child out of the task state is required. `TaskStateLocked` takes the state of the newest direction as the state of the task.
Without this change, a task would be "failed" although the parent caught the child's failure and succeeded.
The child's direction gets a `parentDirectionId`, and is left out both of the task state and of the decision to start the next card.

## Safety

- Changed input files (stale) are handled as in any routine run: the run is not stopped, and the history records it.
- A routine written by an LLM (`routine ask`) cannot use `subtree`, because the approval screen cannot show what the called routine contains.
- A routine saved by hand can use it. `routine show` lists the routines it calls.

## Fixed first

A `timeout` node did not record a failure class when its time ran out, so a `catch` with `class: "timed_out"` could not match it, also around a `subtree`. This was fixed beforehand (2026-12-31).

## Steps

Each step can be committed on its own.

| Number | Content | Done when |
|---|---|---|
| ST-01 | Move preparing, starting and recording a routine run into shared functions | Nothing changes and `routine_smoke` passes |
| ST-02 | Parse and start `subtree`, pass on the result, check loops, leave the direction out of the task state | Success and failure reach the parent. A failure that the parent handled does not fail the task |
| ST-03 | Arguments and `outputs` | The checks for overriding, required values and unknown names pass |
| ST-04 | Stopping the child, pause, and recovery after a restart | Tests 4 to 6 below pass |
| ST-05 | Showing a waiting child, dashboard, `bt list` | The child can be opened from the parent |
| ST-06 | `bt-spec.md`, skill, help | No text says "not supported" |

With ST-02 alone, a child would go on after its parent is cancelled. Merge into `main` only when everything up to ST-04 is ready.

## Tests

The tree checks in `tests/headless_features_smoke.cpp` run twice, with commands and with tasks as steps.
`subtree` becomes the third kind, which covers its combinations with `sequence`, `selector`, `catch`, `retry` and the others.

In addition:

1. `retry` and `repeat` run a new child every time.
2. A → A, A → B → A and a sixth level are refused, and nothing starts.
3. A routine that is not approved, an unknown argument and a missing argument give `subtree_error`.
4. After cancelling the parent, a `timeout`, or a `parallel` that ends early, no job of the child or grandchild is left.
5. The Core is killed while the child runs. After the restart there is still one child, and its result reaches the parent.
6. Pause and resume of the parent. A child that somebody had paused does not start.
7. Answering an `escalate` of the child lets the parent go on.
8. The child fails and the parent handles it with `catch`: the task succeeds.

R4 (no live job left in a finished card) and R11 (the same step never runs twice at once) in `core-invariants.md` must hold with children included.

## Confirmed by the user

Confirmed on 2026-12-31.

- **Retrying a child by hand**: fixing a failed child with `bt retry` does not change a parent that has already failed. Use `bt retry --from <node>` on the parent, which runs the child from its beginning.
- **Concurrency of `routine-<name>`**: stays 1 by default. Some routines, such as builds, must not overlap.
