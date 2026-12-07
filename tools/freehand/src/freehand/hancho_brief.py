"""A compact Hancho state digest and the event-driven `supervise` loop.

Everything in this module is FreeHand-side. It calls the existing hancho-cli
commands (`task list`, `taskqueue list`, `bt list`, `triage list`, `usage stats`,
`taskqueue wait`, `bt wait`) and squeezes their JSON into one small block. No
Hancho command or output format is added or changed.

The digest is what a supervisor turn starts from, so it is kept under a few
kilobytes even for a task with many jobs.
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

DEFAULT_MAX_BYTES = 4096
DEFAULT_USAGE_PERIOD = "1d"
CLI_NAMES = ("hancho-cli.exe", "hancho-cli")

# A job in one of these states can still move on its own.
ACTIVE_JOB_STATES = frozenset({"waiting", "pending", "running", "planned"})
# States worth a supervisor turn even though the job itself is done.
ATTENTION_JOB_STATES = frozenset({"failed", "blocked", "cancelled", "closed", "takenOver"})
# A finished job wakes the supervisor too: the result has to be reported and the next step chosen.
WAKE_JOB_STATES = ATTENTION_JOB_STATES | frozenset({"succeeded"})
SHOWN_JOB_STATES = ACTIVE_JOB_STATES | ATTENTION_JOB_STATES
# A tree in one of these states still has work or needs a decision.
ACTIVE_BT_STATES = frozenset({"running", "waitingForLlm", "waitingForUser"})
WAITING_BT_STATES = frozenset({"waitingForLlm", "waitingForUser"})
FINISHED_TASK_STATES = frozenset({"closed", "succeeded", "cancelled"})

_JOB_TAGS = {"running": "RUN", "waiting": "WAIT", "pending": "PEND", "blocked": "BLOCK",
             "failed": "FAIL", "planned": "PLAN", "cancelled": "CANC", "takenOver": "TAKEN",
             "closed": "CLOSED", "succeeded": "OK"}
_LEVELS = ("running", "waiting", "pending", "blocked", "failed", "planned", "cancelled",
           "takenOver", "closed", "succeeded")

SUPERVISE_PROMPT = """You are FreeHand in supervise mode for Hancho. Hancho runs the jobs, queues and behavior \
trees; you decide what to do next. This session stays alive: a new message will arrive whenever Hancho changes.

- The data directory is `{data_dir}`. Pass `--data-dir "{data_dir}"` to every `hancho-cli.exe` call.
- Wait; do not poll. Use `hancho-cli.exe --data-dir "{data_dir}" taskqueue wait ...` and `bt wait ...` when you \
need to wait for the next event. The digest below is the current state; re-read only what you need with \
`taskqueue get`, `task show`, `bt get`, `triage show` or the end of a log.
- Act on what the digest shows: inspect failures, retry/repair or escalate, answer an escalate node with \
`bt resume`, decide a pending triage card, close a finished task, or queue the next jobs.
- Keep summaries, titles and reasons in English. Do not fake success.
- Finish the turn with a short report: what changed, what you did, and what is still pending.
{directive}"""

SUPERVISE_TURN = ("Take the next step now. If Hancho needs no more work, say so in one short paragraph and this "
                  "session will end.")


class HanchoError(RuntimeError):
    """What went wrong with one Hancho command, in words for the person."""


# ---- running hancho-cli ----------------------------------------------------------------------------------------- #
def find_cli(explicit: str | None = None) -> str | None:
    """The hancho-cli to run: --hancho, HANCHO_CLI, then PATH."""
    seen: list[str] = []
    if explicit:
        seen.append(str(explicit))
    env = os.environ.get("HANCHO_CLI")
    if env:
        seen.append(env)
    for name in CLI_NAMES:
        found = shutil.which(name)
        if found:
            seen.append(found)
    for item in seen:
        path = Path(item).expanduser()
        if path.is_file():
            return str(path)
        found = shutil.which(item)
        if found:
            return found
    return None


def _loads(text: str) -> Any:
    try:
        return json.loads(text)
    except ValueError:
        pass
    for line in reversed(text.splitlines()):
        line = line.strip()
        if not line:
            continue
        try:
            value = json.loads(line)
        except ValueError:
            continue
        if isinstance(value, (dict, list)):
            return value
    return None


def run_json(cli: str, data_dir: Path | str | None, args: list[str], timeout: float = 30.0) -> Any:
    """Run one hancho-cli command with --json and return its object. Raises HanchoError with the reason."""
    argv = [str(cli)]
    if data_dir:
        argv.extend(["--data-dir", str(data_dir)])
    argv.append("--json")
    argv.extend(str(a) for a in args)
    try:
        proc = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)
    except FileNotFoundError:
        raise HanchoError(f"hancho-cli not found: {cli}") from None
    except subprocess.TimeoutExpired:
        raise HanchoError(f"`{' '.join(args)}` did not answer in {timeout:g}s") from None
    except OSError as exc:
        raise HanchoError(f"could not run {cli}: {exc}") from None
    text = proc.stdout.decode("utf-8-sig", "replace").strip()
    if not text:
        err = proc.stderr.decode("utf-8", "replace").strip()
        raise HanchoError(err or f"`{' '.join(args)}` printed nothing (exit {proc.returncode})")
    data = _loads(text)
    if data is None:
        raise HanchoError(f"`{' '.join(args)}` did not print JSON: {text[:200]}")
    if isinstance(data, dict) and data.get("ok") is False:
        raise HanchoError(str(data.get("error") or f"`{' '.join(args)}` reported ok=false"))
    return data


# ---- small readers for the JSON shapes hancho-cli already prints ------------------------------------------------- #
def _objects(container: Any, key: str) -> list[dict[str, Any]]:
    if not isinstance(container, dict):
        return []
    value = container.get(key)
    return [v for v in value if isinstance(v, dict)] if isinstance(value, list) else []


def job_state(job: dict[str, Any]) -> str:
    return str(job.get("state") or "")


def tree_state(tree: dict[str, Any]) -> str:
    return str(tree.get("state") or "")


def job_task_id(job: dict[str, Any]) -> str:
    tid = job.get("task_id")
    if tid:
        return str(tid)
    task = job.get("task")
    if isinstance(task, dict) and task.get("id"):
        return str(task["id"])
    return str(job.get("id") or "")


def job_bt_id(job: dict[str, Any]) -> str | None:
    bt = job.get("bt")
    return str(bt["id"]) if isinstance(bt, dict) and bt.get("id") else None


def job_bt_node(job: dict[str, Any]) -> str | None:
    bt = job.get("bt")
    return str(bt["node"]) if isinstance(bt, dict) and bt.get("node") else None


def _attempts(job: dict[str, Any]) -> list[dict[str, Any]]:
    value = job.get("attempts")
    return [a for a in value if isinstance(a, dict)] if isinstance(value, list) else []


def job_failure(job: dict[str, Any]) -> dict[str, Any] | None:
    for attempt in reversed(_attempts(job)):
        failure = attempt.get("failure")
        if isinstance(failure, dict) and failure:
            return failure
    failure = job.get("failure")
    return failure if isinstance(failure, dict) and failure else None


def _failure_class(job: dict[str, Any]) -> str:
    failure = job_failure(job)
    return str(failure.get("class") or "") if failure else ""


def _failure_summary(job: dict[str, Any]) -> str:
    failure = job_failure(job)
    return str(failure.get("summary") or "") if failure else ""


def _failure_action(job: dict[str, Any]) -> str:
    failure = job_failure(job)
    return str(failure.get("suggestedAction") or "") if failure else ""


def _clip(value: Any, limit: int) -> str:
    text = " ".join(str(value or "").split())
    return text if len(text) <= limit else text[: max(0, limit - 3)] + "..."


def _card_summary(card: dict[str, Any]) -> str:
    target = card.get("target")
    if isinstance(target, dict) and target.get("name"):
        return str(target["name"])
    if card.get("summary"):
        return str(card["summary"])
    info = card.get("info")
    if isinstance(info, dict):
        for key in ("summary", "reason", "cause"):
            value = info.get(key)
            if isinstance(value, str) and value.strip():
                return value
            if isinstance(value, list):
                parts = []
                for item in value:
                    if isinstance(item, str):
                        parts.append(item)
                    elif isinstance(item, dict):
                        parts.append(str(item.get("text") or item.get("v") or ""))
                text = " ".join(p for p in parts if p)
                if text.strip():
                    return text
    return ""


def triage_cards(state: dict[str, Any]) -> list[dict[str, Any]]:
    return _objects(state.get("triage") or {}, "cards")


def pending_triage(state: dict[str, Any]) -> list[dict[str, Any]]:
    return [c for c in triage_cards(state) if str(c.get("state") or "pending") == "pending"]


# ---- collect ---------------------------------------------------------------------------------------------------- #
def collect(cli: str, data_dir: Path | str, task: str | None = None, *, usage: bool = True,
            usage_period: str = DEFAULT_USAGE_PERIOD, timeout: float = 30.0) -> dict[str, Any]:
    """Read all the pieces of the digest through the existing CLI. A failed piece is noted, not fatal."""
    errors: dict[str, str] = {}

    def get(name: str, args: list[str], empty: Any) -> Any:
        try:
            return run_json(cli, data_dir, args, timeout=timeout)
        except HanchoError as exc:
            errors[name] = str(exc)
            return empty

    raw_tasks = get("tasks", ["task", "list"], {})
    job_args = ["taskqueue", "list"]
    if task:
        job_args += ["--task", str(task)]
    raw_jobs = get("jobs", job_args, {})
    raw_trees = get("trees", ["bt", "list"], {})
    raw_triage = get("triage", ["triage", "list"], {})
    raw_usage = get("usage", ["usage", "stats", "--since", usage_period], {}) if usage else {}

    tasks = _objects(raw_tasks, "tasks")
    jobs = _objects(raw_jobs, "jobs")
    trees = _objects(raw_trees, "trees")
    triage = raw_triage if isinstance(raw_triage, dict) else {}

    if task:
        tid = str(task)
        jobs = [j for j in jobs if job_task_id(j) == tid]
        tasks = [t for t in tasks if str(t.get("id")) == tid]
        known_trees = {job_bt_id(j) for j in jobs}
        known_trees.discard(None)
        trees = [t for t in trees if str(t.get("id")) in known_trees]

    return {
        "data_dir": str(data_dir),
        "task": str(task) if task else None,
        "tasks": tasks,
        "jobs": jobs,
        "trees": trees,
        "triage": triage,
        "usage": raw_usage if isinstance(raw_usage, dict) else {},
        "usage_period": usage_period,
        "errors": errors,
        "collected_at": time.time(),
    }


# ---- what changed and what still counts as work ------------------------------------------------------------------ #
def _job_map(state: dict[str, Any]) -> dict[str, dict[str, Any]]:
    return {str(j.get("id")): j for j in state.get("jobs") or [] if j.get("id")}


def _tree_map(state: dict[str, Any]) -> dict[str, dict[str, Any]]:
    return {str(t.get("id")): t for t in state.get("trees") or [] if t.get("id")}


def _card_map(state: dict[str, Any]) -> dict[str, dict[str, Any]]:
    return {str(c.get("id")): c for c in triage_cards(state) if c.get("id")}


def events(previous: dict[str, Any], current: dict[str, Any]) -> list[str]:
    """The changes a supervisor should wake for: finished/failed jobs, retries, BT decisions, triage, task state."""
    found: list[str] = []

    old_jobs, new_jobs = _job_map(previous), _job_map(current)
    for jid in sorted(set(old_jobs) | set(new_jobs)):
        old, new = old_jobs.get(jid), new_jobs.get(jid)
        if old is None and new is not None:
            found.append(f"job added: {jid} [{job_state(new)}]")
        elif new is None:
            found.append(f"job removed: {jid}")
        else:
            assert old is not None and new is not None
            before, after = job_state(old), job_state(new)
            if before != after and after in WAKE_JOB_STATES:
                found.append(f"job {jid}: {before} -> {after}")
            elif len(_attempts(new)) > len(_attempts(old)):
                found.append(f"job {jid}: attempt {len(_attempts(new))} [{after}]")

    old_trees, new_trees = _tree_map(previous), _tree_map(current)
    for bid in sorted(set(old_trees) | set(new_trees)):
        old, new = old_trees.get(bid), new_trees.get(bid)
        if new is None:
            if old is not None and tree_state(old) not in ("succeeded", "failed", "cancelled"):
                found.append(f"bt removed: {bid}")
        elif old is None:
            if tree_state(new) in WAITING_BT_STATES or tree_state(new) in ("succeeded", "failed", "cancelled"):
                found.append(f"bt added: {bid} [{tree_state(new)}]")
        else:
            before, after = tree_state(old), tree_state(new)
            if before != after and (after in WAITING_BT_STATES or after in ("succeeded", "failed", "cancelled")):
                found.append(f"bt {bid}: {before} -> {after}")

    old_cards, new_cards = _card_map(previous), _card_map(current)
    for cid in sorted(set(old_cards) | set(new_cards)):
        old, new = old_cards.get(cid), new_cards.get(cid)
        if old is None and new is not None:
            found.append(f"triage added: {cid} [{new.get('kind') or 'card'}]")
        elif new is None:
            found.append(f"triage cleared: {cid}")
        else:
            assert old is not None and new is not None
            if str(old.get("state") or "") != str(new.get("state") or ""):
                found.append(f"triage {cid}: {old.get('state')} -> {new.get('state')}")

    old_tasks = {str(t.get("id")): t for t in previous.get("tasks") or [] if t.get("id")}
    new_tasks = {str(t.get("id")): t for t in current.get("tasks") or [] if t.get("id")}
    for tid in sorted(set(old_tasks) | set(new_tasks)):
        old, new = old_tasks.get(tid), new_tasks.get(tid)
        if old is None and new is not None:
            found.append(f"task added: {tid} [{new.get('state') or ''}]")
        elif new is None:
            found.append(f"task removed: {tid}")
        else:
            assert old is not None and new is not None
            if str(old.get("state") or "") != str(new.get("state") or ""):
                found.append(f"task {tid}: {old.get('state')} -> {new.get('state')}")

    return found[:24]


def has_work(state: dict[str, Any]) -> bool:
    """Whether Hancho can still make progress without a supervisor decision."""
    for job in state.get("jobs") or []:
        if job_state(job) in ACTIVE_JOB_STATES:
            return True
    for tree in state.get("trees") or []:
        if tree_state(tree) in ACTIVE_BT_STATES:
            return True
    return bool(pending_triage(state))


def actionable(state: dict[str, Any]) -> bool:
    """Whether the current state already needs a supervisor turn (as opposed to only being watched)."""
    for job in state.get("jobs") or []:
        if job_state(job) in ("failed", "blocked"):
            return True
    for tree in state.get("trees") or []:
        if tree_state(tree) in WAITING_BT_STATES:
            return True
    return bool(pending_triage(state))


# ---- the digest ------------------------------------------------------------------------------------------------- #
def _job_counts(jobs: list[dict[str, Any]]) -> dict[str, int]:
    counts: dict[str, int] = {}
    for job in jobs:
        state = job_state(job)
        if state:
            counts[state] = counts.get(state, 0) + 1
    return counts


def _last_failure(state: dict[str, Any]) -> tuple[str, str, str] | None:
    best: tuple[str, dict[str, Any]] | None = None
    for job in state.get("jobs") or []:
        if job_state(job) not in ("failed", "blocked"):
            continue
        if job_failure(job) is None:
            continue
        stamp = str(job.get("updated_at") or job.get("created_at") or "")
        if best is None or stamp > best[0]:
            best = (stamp, job)
    if best is None:
        return None
    job = best[1]
    return str(job.get("id") or ""), _failure_class(job), _failure_summary(job)


def _usage_line(state: dict[str, Any]) -> str | None:
    usage = state.get("usage") or {}
    totals = usage.get("totals") if isinstance(usage, dict) else None
    if not isinstance(totals, dict):
        return None
    runs = int(totals.get("runs") or 0)
    total_tokens = int(totals.get("totalTokens") or 0)
    if runs == 0 and total_tokens == 0:
        return None
    cost = totals.get("costUsd")
    cost_text = f"${float(cost):.2f}" if isinstance(cost, (int, float)) else "?"
    period = str(state.get("usage_period") or DEFAULT_USAGE_PERIOD)
    return (f"usage({period}): runs={runs} in={int(totals.get('inputTokens') or 0)} "
            f"out={int(totals.get('outputTokens') or 0)} cost={cost_text}")


def _job_line(job: dict[str, Any]) -> str:
    state = job_state(job)
    parts = [f"- {_JOB_TAGS.get(state, state.upper()[:5] or '?')} {job.get('id')}"]
    queue = job.get("taskqueue")
    if queue:
        parts.append(f"@{queue}")
    summary = _clip(job.get("summary"), 70)
    if summary:
        parts.append(f'"{summary}"')
    deps = job.get("depends_on") or job.get("dependsOn")
    if isinstance(deps, list) and deps:
        names: list[str] = []
        for dep in deps:
            if isinstance(dep, dict) and dep.get("id"):
                names.append(str(dep["id"]))
            elif isinstance(dep, str):
                names.append(dep)
        if names:
            parts.append("deps=" + ",".join(names[:4]))
    bt_id, bt_node = job_bt_id(job), job_bt_node(job)
    if bt_id:
        parts.append(f"bt={bt_id}" + (f"/{bt_node}" if bt_node else ""))
    if state in ("failed", "blocked"):
        cls, text, action = _failure_class(job), _failure_summary(job), _failure_action(job)
        if cls:
            parts.append(f"class={cls}")
        if text:
            parts.append(f'"{_clip(text, 80)}"')
        if action:
            parts.append(f"action={action}")
    return " ".join(parts)


def _task_line(task: dict[str, Any], jobs: list[dict[str, Any]]) -> str:
    tid = str(task.get("id") or "")
    mine = [j for j in jobs if job_task_id(j) == tid]
    counts = _job_counts(mine)
    bits = [f"- {tid} [{task.get('state') or 'open'}]"]
    title = _clip(task.get("title"), 70)
    if title:
        bits.append(f'"{title}"')
    bits.append("jobs=" + str(len(mine)))
    for state in ("running", "waiting", "pending", "blocked", "failed", "planned"):
        if counts.get(state):
            bits.append(f"{state}={counts[state]}")
    return " ".join(bits)


def _tree_line(tree: dict[str, Any], jobs: list[dict[str, Any]]) -> str:
    bid = str(tree.get("id") or "")
    parts = [f"- {bid} [{tree_state(tree)}]", f"v={tree.get('version', '?')}"]
    nodes = []
    for job in jobs:
        if job_bt_id(job) != bid:
            continue
        if job_state(job) not in ("running", "waiting", "pending"):
            continue
        node = job_bt_node(job)
        if node and node not in nodes:
            nodes.append(node)
    if nodes:
        parts.append("cur=" + ",".join(nodes[:3]))
    elif tree_state(tree) in WAITING_BT_STATES:
        detail = _clip(tree.get("detail"), 70)
        if detail:
            parts.append(f'"{detail}"')
    summary = _clip(tree.get("summary"), 70)
    if summary and not nodes:
        parts.append(f'"{summary}"')
    return " ".join(parts)


def _triage_line(card: dict[str, Any]) -> str:
    cid = str(card.get("id") or "")
    kind = str(card.get("kind") or "card")
    target = card.get("target")
    job = target.get("jobId") if isinstance(target, dict) else None
    parts = [f"- {cid} [{kind}]"]
    if job:
        parts.append(f"job={job}")
    summary = _clip(_card_summary(card), 90)
    if summary:
        parts.append(f'"{summary}"')
    return " ".join(parts)


def _attr(value: Any) -> str:
    return str(value or "").replace("&", "&amp;").replace('"', "&quot;").replace("<", "&lt;")


def _render(header: str, head: list[str], sections: list[tuple[str, list[str]]], footer: str) -> str:
    lines = [header, *head]
    for _, body in sections:
        lines.extend(body)
    lines.append(footer)
    return "\n".join(lines) + "\n"


def _truncate_block(header: str, head: list[str], footer: str, max_bytes: int) -> str:
    opening = "\n".join([header, *head]) + "\n"
    budget = max(0, max_bytes - len(footer) - 2)
    cut = opening.encode("utf-8")[:budget].decode("utf-8", "ignore").rstrip()
    return cut + "\n" + footer + "\n"


def digest(state: dict[str, Any], max_bytes: int = DEFAULT_MAX_BYTES) -> str:
    """One compact block: open tasks, active/attention jobs, BT state, unhandled triage, usage, last failure."""
    jobs = list(state.get("jobs") or [])
    tasks = [t for t in state.get("tasks") or [] if str(t.get("state") or "") not in FINISHED_TASK_STATES]
    trees = [t for t in state.get("trees") or [] if tree_state(t) in ACTIVE_BT_STATES]
    cards = pending_triage(state)

    counts = _job_counts(jobs)
    shown_jobs = [j for j in jobs if job_state(j) in SHOWN_JOB_STATES]
    jobs_by_state = {s: [j for j in shown_jobs if job_state(j) == s] for s in _LEVELS}
    shown_jobs = [j for s in _LEVELS for j in jobs_by_state[s]]
    shown_jobs.sort(key=lambda j: (0 if job_state(j) in ("failed", "blocked") else 1,
                                   str(j.get("updated_at") or ""), str(j.get("id") or "")), reverse=False)

    head: list[str] = []
    head.append(f"tasks: open={len(tasks)}")
    job_bits = [f"{s}={counts[s]}" for s in _LEVELS if counts.get(s)]
    head.append("jobs: total=" + str(len(jobs)) + ((" " + " ".join(job_bits)) if job_bits else ""))
    head.append("bt: " + (" ".join(f"{t.get('id')}={tree_state(t)}" for t in trees[:8]) or "none"))
    head.append(f"triage: pending={len(cards)}")
    last = _last_failure(state)
    if last:
        jid, cls, summary = last
        head.append(f"last-failure: job={jid} class={cls or '?'}" + (f' "{_clip(summary, 100)}"' if summary else ""))
    usage = _usage_line(state)
    if usage:
        head.append(usage)
    if state.get("errors"):
        notes = "; ".join(f"{k}: {v}" for k, v in state["errors"].items())
        head.append("notes: " + _clip(notes, 200))

    sections: list[tuple[str, list[str]]] = [
        ("tasks", [_task_line(t, jobs) for t in tasks[:12]]),
        ("jobs", [_job_line(j) for j in shown_jobs[:32]]),
        ("bt", [_tree_line(t, jobs) for t in trees[:8]]),
        ("triage", [_triage_line(c) for c in cards[:8]]),
    ]

    header = f'<hancho-digest data-dir="{_attr(state.get("data_dir"))}">'
    footer = "</hancho-digest>"
    current = [(name, list(lines)) for name, lines in sections if lines]

    def size() -> int:
        return len(_render(header, head, current, footer).encode("utf-8"))

    if size() > max_bytes:
        for drop in ("triage", "bt", "tasks"):
            if size() <= max_bytes:
                break
            current = [(name, lines) for name, lines in current if name != drop]
    if size() > max_bytes:
        for index, (name, lines) in enumerate(current):
            if name != "jobs":
                continue
            total = len(lines)
            while lines and size() > max_bytes:
                lines.pop()
            if lines and len(lines) < total:
                lines.append(f"- ... {total - len(lines)} more jobs")
            current[index] = (name, lines)
            break
    text = _render(header, head, current, footer)
    if len(text.encode("utf-8")) <= max_bytes:
        return text
    return _truncate_block(header, head, footer, max_bytes)


# ---- the supervise loop ----------------------------------------------------------------------------------------- #
class Supervisor:
    """Wait for Hancho changes with taskqueue wait / bt wait and start a FreeHand turn on each one."""

    def __init__(self, cli: str, data_dir: Path | str, task: str | None, *, cwd: Path, session_dir: Path,
                 wait_ms: int = 2000, poll_seconds: float = 1.0, max_digest_bytes: int = DEFAULT_MAX_BYTES,
                 usage_period: str = DEFAULT_USAGE_PERIOD) -> None:
        self.cli = cli
        self.data_dir = Path(data_dir)
        self.task = str(task) if task else None
        self.cwd = cwd
        self.session_dir = session_dir
        self.wait_ms = max(0, int(wait_ms))
        self.poll_seconds = max(0.1, float(poll_seconds))
        self.max_digest_bytes = max(512, int(max_digest_bytes))
        self.usage_period = usage_period
        self.queue_versions: dict[str, int] = {}
        self.bt_versions: dict[str, int] = {}
        self.queue_cursor = 0
        self.bt_cursor = 0
        self.turns = 0
        self.first_turn = True

    # -- state ---------------------------------------------------------------------------------------------------- #
    def snapshot(self, *, usage: bool = False) -> dict[str, Any]:
        state = collect(self.cli, self.data_dir, self.task, usage=usage, usage_period=self.usage_period)
        for tree in state.get("trees") or []:
            bid = tree.get("id")
            version = tree.get("version")
            if bid and isinstance(version, int):
                self.bt_versions[str(bid)] = version
        return state

    def _fatal(self, state: dict[str, Any]) -> bool:
        errors = state.get("errors") or {}
        return bool(errors.get("jobs") or errors.get("tasks")) and not (
            state.get("jobs") or state.get("tasks") or state.get("trees"))

    @staticmethod
    def _active_queues(state: dict[str, Any]) -> list[str]:
        names: list[str] = []
        for job in state.get("jobs") or []:
            if job_state(job) not in ACTIVE_JOB_STATES:
                continue
            queue = job.get("taskqueue")
            if queue and str(queue) not in names:
                names.append(str(queue))
        return names

    # -- waiting -------------------------------------------------------------------------------------------------- #
    def wait(self, state: dict[str, Any], timeout_ms: int) -> None:
        """Block until a queue or tree changes, or until the timeout, using Hancho's own wait commands."""
        queues = self._active_queues(state)
        if queues:
            offset = self.queue_cursor % len(queues)
            ordered = queues[offset:] + queues[:offset]
            self.queue_cursor = (self.queue_cursor + 1) % len(queues)
            for name in ordered:
                if name not in self.queue_versions:
                    try:
                        data = run_json(self.cli, self.data_dir,
                                        ["taskqueue", "wait", name, "--since", "0", "--timeout-ms", "0"],
                                        timeout=20.0)
                    except HanchoError:
                        continue
                    version = data.get("version") if isinstance(data, dict) else None
                    if isinstance(version, int):
                        self.queue_versions[name] = version
                    continue
                try:
                    data = run_json(self.cli, self.data_dir,
                                    ["taskqueue", "wait", name, "--since", str(self.queue_versions[name]),
                                     "--timeout-ms", str(timeout_ms)],
                                    timeout=max(20.0, timeout_ms / 1000.0 + 15.0))
                except HanchoError:
                    continue
                version = data.get("version") if isinstance(data, dict) else None
                if isinstance(version, int):
                    self.queue_versions[name] = version
                return

        trees = [t for t in state.get("trees") or [] if t.get("id") and tree_state(t) in ACTIVE_BT_STATES]
        if trees:
            offset = self.bt_cursor % len(trees)
            ordered_trees = trees[offset:] + trees[:offset]
            self.bt_cursor = (self.bt_cursor + 1) % len(trees)
            for tree in ordered_trees:
                bid = str(tree["id"])
                since = self.bt_versions.get(bid, tree.get("version") if isinstance(tree.get("version"), int) else -1)
                try:
                    data = run_json(self.cli, self.data_dir,
                                    ["bt", "wait", "--id", bid, "--since-version", str(since),
                                     "--timeout-ms", str(timeout_ms)],
                                    timeout=max(20.0, timeout_ms / 1000.0 + 15.0))
                except HanchoError:
                    continue
                version = data.get("version") if isinstance(data, dict) else None
                if isinstance(version, int):
                    self.bt_versions[bid] = version
                return

        time.sleep(max(0.1, min(self.poll_seconds, timeout_ms / 1000.0 or self.poll_seconds)))

    # -- turns ---------------------------------------------------------------------------------------------------- #
    def _message(self, state: dict[str, Any], changes: list[str]) -> str:
        from freehand import session
        parts: list[str] = []
        if self.first_turn:
            trusted = session.trust(self.cwd) is True
            context = session.context_block(self.cwd, project=trusted)
            if context.strip():
                parts.append(context.rstrip())
            directive = ""
            if self.task:
                directive = f"\n- Watch only task `{self.task}`."
            parts.append(SUPERVISE_PROMPT.format(data_dir=str(self.data_dir), directive=directive))
            self.first_turn = False
        if changes:
            parts.append("<changes>\n" + "\n".join(f"- {c}" for c in changes[:24]) + "\n</changes>")
        parts.append(digest(state, self.max_digest_bytes))
        parts.append(SUPERVISE_TURN)
        return "\n\n".join(parts)

    def _turn(self, state: dict[str, Any], changes: list[str]) -> tuple[int, str]:
        from rich.console import Console
        from freehand import ui
        message = self._message(state, changes)
        console = Console(stderr=True, highlight=False)
        rc, summary = ui.run_headless(self.session_dir, console=console, message=message)
        self.turns += 1
        if summary:
            print(summary, file=sys.stdout if rc == 0 else sys.stderr)
        return rc, summary

    def run(self, *, once: bool = False, max_turns: int = 100) -> int:
        state = self.snapshot(usage=True)
        if self._fatal(state):
            print(f"supervise: {state['errors'].get('jobs') or state['errors'].get('tasks')}", file=sys.stderr)
            return 2
        print(f"supervise: data-dir {self.data_dir} · session {self.session_dir.name}", file=sys.stderr)

        if actionable(state):
            rc, _ = self._turn(state, [])
            if rc != 0:
                return rc
            state = self.snapshot(usage=True)

        if once:
            if self.turns == 0:
                rc, _ = self._turn(state, [])
                if rc != 0:
                    return rc
            print("supervise: --once done.", file=sys.stderr)
            return 0

        while True:
            if not has_work(state):
                print(f"supervise: no work remains after {self.turns} turn(s).", file=sys.stderr)
                return 0
            if self.turns >= max_turns:
                print(f"supervise: stopping after {self.turns} turns (--max-turns).", file=sys.stderr)
                return 0
            self.wait(state, self.wait_ms)
            current = self.snapshot(usage=False)
            changes = events(state, current)
            if not changes:
                state = current
                continue
            current = self.snapshot(usage=True)
            changes = events(state, current) or changes
            rc, _ = self._turn(current, changes)
            if rc != 0:
                return rc
            state = self.snapshot(usage=True)
