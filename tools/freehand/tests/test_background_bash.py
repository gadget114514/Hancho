"""bash with run_in_background returns at once; the model hears of the exit in a later harness note."""
from __future__ import annotations

import json
import sys
import threading

from fake_providers import FakeChat
from fakes import load_runtime, make_session, meta

SLOW = "sleep a little, then print a marker"


def agent_for(tmp_path, srv):
    h = make_session(tmp_path, srv.url, auth="none", provider="openai-chat")
    mod = load_runtime(h)
    # No dependence on the shell installed here: every command is a short Python sleep.
    mod._wincompat.shell_argv = lambda cmd: [sys.executable, "-c",
                                             "import time; time.sleep(1.5); print('bg-finished')"]
    return h, mod.Agent(h)


def test_headless_run_waits_for_the_background_job_and_reports_it(tmp_path):
    srv = FakeChat([{"tool_calls": [("bash", {"command": SLOW, "run_in_background": True})]},
                    {"content": "Started it."},
                    {"content": "Finished."}])
    try:
        h, agent = agent_for(tmp_path, srv)
        assert agent.run() == 0
    finally:
        srv.close()
    assert len(srv.requests) == 3
    started = json.dumps(srv.requests[1]["messages"])
    assert "started in the background as bg1" in started and "bg-finished" not in started
    last = json.dumps(srv.requests[2]["messages"])
    assert "background job bg1 finished (exit 0" in last and "bg-finished" in last
    assert meta(h)["finish_summary"] == "Finished."


def test_interactive_turn_ends_and_the_notice_goes_out_with_the_next_turn(tmp_path):
    srv = FakeChat([{"tool_calls": [("bash", {"command": SLOW, "run_in_background": True})]},
                    {"content": "Started it."},
                    {"content": "Saw it."}])
    woke = threading.Event()
    try:
        h, agent = agent_for(tmp_path, srv)
        agent.start()
        agent.on_background_done = woke.set
        assert agent.submit("run it") == ("replied", "Started it.")
        assert agent.background_running() == ["bg1"]
        assert woke.wait(30)
        assert agent.submit("[harness] a background command finished") == ("replied", "Saw it.")
    finally:
        srv.close()
    last = json.dumps(srv.requests[2]["messages"])
    assert "background job bg1 finished (exit 0" in last and "bg-finished" in last
    assert agent.background_running() == [] and not agent.has_background_notices()


def test_background_timeout_kills_the_job(tmp_path):
    srv = FakeChat([])
    try:
        h, agent = agent_for(tmp_path, srv)
        agent.start()
        agent.meta["turn"] = 1
        out = agent.tool_bash({"command": SLOW, "run_in_background": True, "timeout_s": 1}, 1)
        assert "bg1" in out
        agent.wait_background()
        notes = agent.take_background_notices()
    finally:
        srv.close()
    assert len(notes) == 1 and "killed after 1s timeout" in notes[0]
