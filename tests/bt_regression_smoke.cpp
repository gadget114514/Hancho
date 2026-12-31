// Regression tests for the behavior tree's failure boundaries: retry (attempt budget, delay,
// reset on Retry), escalation answers (expect list, takeover), LLM proxy fallback (consult
// candidates, engine health), and state save/restore while a node is waiting on an LLM.

#include "behavior_tree_smoke_common.h"
#include "bt_templates.h"
#include "workspace_manager.h"

#include <set>

namespace bt_test {
int g_failures = 0;
int g_passes = 0;
} // namespace bt_test

using namespace bt_test;
using namespace pc;

namespace {

// Engine health double: a set of engines marked down and a fixed consult candidate list.
class FakeHealth : public IBtEngineHealth {
public:
    std::set<std::string> down;  // "engine/model"
    std::vector<std::pair<std::string, std::string>> consult;

    bool IsDown(const std::string& engine, const std::string& model) const override {
        return down.count(engine + "/" + model) > 0;
    }
    void MarkDown(const std::string& engine, const std::string& model, const std::string&,
                  const std::string&, int64_t) override {
        down.insert(engine + "/" + model);
    }
    std::vector<std::pair<std::string, std::string>> Candidates(const std::string& list) const override {
        return list == "consult" ? consult : std::vector<std::pair<std::string, std::string>>{};
    }
};

// prep job -> escalate(ask) with a proxy fallback. Used by the LLM-boundary tests.
std::string EscalateDef(const std::string& id, const std::string& extra = "") {
    return R"({"id":")" + id + R"(","root":{"type":"sequence","children":[)"
        R"({"type":"job","id":"prep","summary":"prep","command":"prep","timeoutSec":30},)"
        R"({"type":"escalate","id":"ask","question":"Ship?","expect":["approve","reject"],)"
        R"("timeoutSec":500,"fallback":{"afterSec":10}}]}})" + extra;
}

// After Auto gave up, a core restart must keep the tree in waitForLLM(SV): no revived Auto job,
// no new Auto launch and no timeout.
void CheckSvWaitSurvivesRestore(const BehaviorTree& bt, FakeJobRunner& runner,
                                FakeEngineCatalog* catalog, int64_t nowMs, const std::string& tag) {
    const size_t workersBefore = runner.startedWorkers.size();
    FakeHealth health;
    health.consult = {{"claude", "opus"}};
    BehaviorTree restored;
    std::string err;
    Check(restored.LoadFromStateJson(bt.ToStateJson(), catalog, nowMs, err), tag + " restore: " + err);
    restored.SetJobRunner(&runner);
    restored.SetEngineHealth(&health);
    Check(restored.State() == "waitForLLM(SV)",
          tag + " restored tree waits in waitForLLM(SV), got " + restored.State());
    // The only deadline allowed is the tree's own wall limit (maxWallSec, counted from restore).
    const int64_t wallLimitMs = nowMs + 86400LL * 1000;
    Check(restored.NextWakeMs() == 0 || restored.NextWakeMs() == wallLimitMs,
          tag + " restored tree has no Auto or timeout deadline, got " +
              std::to_string(restored.NextWakeMs()));
    restored.OnTimer(nowMs + 11000);
    // Check before the timeout too: a revived Auto wait returns to waitForLLM(SV) once it expires.
    Check(restored.State() == "waitForLLM(SV)",
          tag + " restored tree does not revive the Auto wait, got " + restored.State());
    restored.OnTimer(nowMs + 1000000);
    Check(restored.State() == "waitForLLM(SV)" && runner.startedWorkers.size() == workersBefore,
          tag + " restored tree neither relaunches Auto nor times out, got " + restored.State());
}

// Collects every catch handler object whose class is rate_limited, at any depth.
void CollectRateLimitHandlers(const nlohmann::json& j, std::vector<nlohmann::json>& out) {
    if (j.is_object()) {
        if (j.contains("class") && j["class"].is_string() && j["class"].get<std::string>() == "rate_limited") {
            out.push_back(j);
        }
        for (auto it = j.begin(); it != j.end(); ++it) CollectRateLimitHandlers(it.value(), out);
    } else if (j.is_array()) {
        for (const auto& e : j) CollectRateLimitHandlers(e, out);
    }
}

} // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    FakeEngineCatalog catalog;

    // R1. Retry-with-reset after exhaustion must not reuse a job id that already finished.
    {
        const std::string def = R"({"id":"rg-reuse","root":{"type":"retry","id":"r","max":2,)"
            R"("child":{"type":"job","id":"flaky","summary":"f","command":"f","timeoutSec":60}}})";
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, &catalog, err), "R1 load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("rg-reuse-flaky-1", false, 1, "", "", 1100);
        bt.OnJobFinished("rg-reuse-flaky-2", false, 1, "", "", 1200);
        Check(bt.State() == "failed" && runner.startedJobs.size() == 2, "R1 exhausted after 2 attempts");

        Check(bt.Retry("", true, 5000, err), "R1 retry with reset: " + err);
        Check(runner.startedJobs.size() == 3, "R1 retry launched a fresh attempt");
        const std::string newId = runner.startedJobs.back().proposedJobId;
        Check(newId != "rg-reuse-flaky-1" && newId != "rg-reuse-flaky-2",
              "R1 fresh attempt has a job id distinct from finished attempts: " + newId);
    }

    // R2. A retry delay holds the next attempt until its deadline, and NextWakeMs reports it.
    {
        const std::string def = R"({"id":"rg-delay","root":{"type":"retry","id":"r","max":3,"delaySec":5,)"
            R"("child":{"type":"job","id":"flaky","summary":"f","command":"f","timeoutSec":60}}})";
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, &catalog, err), "R2 load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("rg-delay-flaky-1", false, 1, "", "", 1100);
        Check(runner.startedJobs.size() == 1, "R2 attempt 2 is not launched during the delay");
        Check(bt.NextWakeMs() == 6100, "R2 NextWakeMs is the retry deadline (6100)");
        bt.OnTimer(3000);
        Check(runner.startedJobs.size() == 1, "R2 OnTimer before the deadline does not launch");
        bt.OnTimer(6100);
        Check(runner.startedJobs.size() == 2 && bt.NodeRunCount("r") == 2,
              "R2 attempt 2 launches at the deadline");
    }

    // R3. Retry from a failed attempt with resetCounters=false must not add attempts beyond max.
    {
        const std::string def = R"({"id":"rg-budget","root":{"type":"retry","id":"r","max":2,)"
            R"("child":{"type":"job","id":"flaky","summary":"f","command":"f","timeoutSec":60}}})";
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, &catalog, err), "R3 load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("rg-budget-flaky-1", false, 1, "", "", 1100);
        bt.OnJobFinished("rg-budget-flaky-2", false, 1, "", "", 1200);
        Check(bt.State() == "failed", "R3 exhausted before retry");
        Check(!bt.Retry("", false, 5000, err) && !err.empty() && bt.State() == "failed",
              "R3 retry without reset is refused under a spent budget: " + err);
        Check(runner.startedJobs.size() == 2,
              "R3 refused retry launches no attempt past max (launched " +
              std::to_string(runner.startedJobs.size()) + ")");
        Check(bt.Retry("", true, 5000, err) && runner.startedJobs.size() == 3,
              "R3 resetCounters=true still starts a fresh attempt: " + err);
    }

    // R4. "takeover" is always a legal answer, even when expect does not list it.
    {
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(EscalateDef("rg-takeover"), &catalog, err), "R4 load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("rg-takeover-prep-1", true, 0, "", "ok", 1100);
        Check(bt.State() == "waitForLLM(SV)", "R4 waits at escalate");
        Check(bt.Resume("ask", "takeover", "operator handles it", {}, 2000, err),
              "R4 takeover accepted despite expect list: " + err);
        Check(bt.GetVar("ask.answer") == "takeover", "R4 takeover recorded as the answer");
        Check(bt.NodeState("ask") != "running", "R4 escalate is no longer waiting after takeover");
    }

    // R5. An answer outside expect is rejected and the escalation keeps waiting.
    {
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(EscalateDef("rg-badans"), &catalog, err), "R5 load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("rg-badans-prep-1", true, 0, "", "ok", 1100);
        Check(!bt.Resume("ask", "maybe", "unsure", {}, 2000, err) && !err.empty(),
              "R5 unlisted answer rejected: " + err);
        Check(bt.State() == "waitForLLM(SV)" && bt.NodeState("ask") == "running" &&
              bt.GetVar("ask.answer").empty(),
              "R5 rejected answer leaves the gate waiting with no answer set");
    }

    // R6. A consult candidate that is marked down is skipped; the first healthy one is used.
    {
        FakeHealth health;
        health.consult = {{"claude", "opus"}, {"codex", "gpt"}};
        health.down.insert("claude/opus");
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(EscalateDef("rg-skip"), &catalog, err), "R6 load: " + err);
        bt.SetJobRunner(&runner);
        bt.SetEngineHealth(&health);
        bt.Start(1000);
        bt.OnJobFinished("rg-skip-prep-1", true, 0, "", "ok", 1100);
        bt.OnTimer(11100);
        Check(runner.startedWorkers.size() == 1 && runner.startedWorkers[0].engine == "codex",
              "R6 fallback skips the down engine and uses codex");
    }

    // R7. A failed consult candidate advances to the next one; when none remain, it falls back
    // to waitForLLM(SV) so the supervisor can intervene (while unattended trees still fail).
    {
        FakeHealth health;
        health.consult = {{"claude", "opus"}, {"codex", "gpt"}};
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(EscalateDef("rg-chain"), &catalog, err), "R7 load: " + err);
        bt.SetJobRunner(&runner);
        bt.SetEngineHealth(&health);
        bt.Start(1000);
        bt.OnJobFinished("rg-chain-prep-1", true, 0, "", "ok", 1100);
        Check(bt.State() == "waitForLLM(SV)",
              "R7 waits in waitForLLM(SV) before the fallback timer fires");
        bt.OnTimer(11100);
        Check(runner.startedWorkers.size() == 1 && runner.startedWorkers[0].engine == "claude",
              "R7 first candidate launched");
        Check(bt.State() == "waitForLLM(Auto)",
              "R7 enters waitForLLM(Auto) after launching the fallback LLM");
        bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, false, 1, "", "boom", 11200);
        Check(bt.State() == "waitForLLM(Auto)",
              "R7 stays waitForLLM(Auto) while switching to the next fallback candidate");
        bt.OnTimer(12200);
        Check(runner.startedWorkers.size() == 2 && runner.startedWorkers[1].engine == "codex",
              "R7 failed candidate advances to codex");
        Check(bt.State() == "waitForLLM(Auto)",
              "R7 remains waitForLLM(Auto) with the second fallback candidate running");
        bt.OnJobFinished(runner.startedWorkers[1].proposedJobId, false, 1, "", "boom", 12300);
        Check(bt.State() == "waitForLLM(SV)" && bt.NodeState("ask") == "running",
              "R7 last candidate failing falls back to waitForLLM(SV)");
        Check(bt.Resume("ask", "approve", "SV intervened after Auto fallback failed", {}, 12400, err),
              "R7 supervisor Resume succeeds after Auto fallback exhaustion: " + err);
        bt.OnJobFinished("rg-chain-deploy-1", true, 0, "", "ok", 12500);
        Check(bt.State() == "succeeded", "R7 succeeds after SV Resume");

        // Also verify invalid output from Auto fallback falls back to waitForLLM(SV).
        FakeHealth healthInv;
        healthInv.consult = {{"claude", "opus"}};
        FakeJobRunner runnerInv;
        BehaviorTree btInv;
        Check(btInv.LoadDefinition(EscalateDef("rg-inv"), &catalog, err), "R7-inv load: " + err);
        btInv.SetJobRunner(&runnerInv);
        btInv.SetEngineHealth(&healthInv);
        btInv.Start(1000);
        btInv.OnJobFinished("rg-inv-prep-1", true, 0, "", "ok", 1100);
        btInv.OnTimer(11100);
        Check(btInv.State() == "waitForLLM(Auto)", "R7-inv enters waitForLLM(Auto)");
        btInv.OnJobFinished(runnerInv.startedWorkers[0].proposedJobId, true, 0, "", "not-json", 11200);
        Check(btInv.State() == "waitForLLM(SV)" && btInv.NodeState("ask") == "running",
              "R7-inv invalid Auto output falls back to waitForLLM(SV)");
    }

    // R8. When every consult candidate is down and no fallback engine is authored, the gate
    // launches no down proxy and stays waitForLLM(SV).
    {
        FakeHealth health;
        health.consult = {{"claude", "opus"}};
        health.down.insert("claude/opus");
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(EscalateDef("rg-alldown"), &catalog, err), "R8 load: " + err);
        bt.SetJobRunner(&runner);
        bt.SetEngineHealth(&health);
        bt.Start(1000);
        bt.OnJobFinished("rg-alldown-prep-1", true, 0, "", "ok", 1100);
        bt.OnTimer(11100);
        Check(runner.startedWorkers.empty() && bt.State() == "waitForLLM(SV)",
              "R8 all consult candidates down: no down proxy launched, stays waitForLLM(SV)");
    }

    // R9. Retrying an exhausted unattended escalation must start its proxy chain from the first candidate.
    {
        FakeHealth health;
        health.consult = {{"claude", "opus"}, {"codex", "gpt"}};
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        const std::string unattendedDef =
            R"({"id":"rg-reesc","vars":{"bt.unattended":"1"},"root":{"type":"sequence","children":[)"
            R"({"type":"job","id":"prep","summary":"prep","command":"prep","timeoutSec":30},)"
            R"({"type":"escalate","id":"ask","question":"Ship?","expect":["approve","reject"],)"
            R"("timeoutSec":500,"fallback":{"afterSec":10}}]}})";
        Check(bt.LoadDefinition(unattendedDef, &catalog, err), "R9 load: " + err);
        bt.SetJobRunner(&runner);
        bt.SetEngineHealth(&health);
        bt.Start(1000);
        bt.OnJobFinished("rg-reesc-prep-1", true, 0, "", "ok", 1100);
        bt.OnTimer(11100);
        bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, false, 1, "", "boom", 11200);
        bt.OnTimer(12200);
        bt.OnJobFinished(runner.startedWorkers[1].proposedJobId, false, 1, "", "boom", 12300);
        Check(bt.State() == "failed", "R9 unattended chain exhausted fails");

        Check(bt.Retry("", true, 20000, err), "R9 retry: " + err);
        bt.OnTimer(30000);
        const size_t before = runner.startedWorkers.size();
        Check(before >= 3, "R9 proxy launched after retry");
        Check(runner.startedWorkers.back().engine == "claude",
              "R9 retried escalation starts from the first candidate (got '" +
              runner.startedWorkers.back().engine + "')");
    }

    // R10. Save and restore while waiting on the LLM: the gate still accepts an answer and
    // cancels its proxy worker.
    {
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(EscalateDef("rg-persist"), &catalog, err), "R10 load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("rg-persist-prep-1", true, 0, "", "ok", 1100);
        const std::string saved = bt.ToStateJson();

        FakeJobRunner runner2;
        BehaviorTree restored;
        Check(restored.LoadFromStateJson(saved, &catalog, 1500, err), "R10 restore: " + err);
        restored.SetJobRunner(&runner2);
        Check(restored.State() == "waitForLLM(SV)" && restored.NodeState("ask") == "running",
              "R10 restored tree is still waiting on the escalate gate");
        Check(restored.Resume("ask", "approve", "checks green", {}, 2000, err),
              "R10 answer accepted after restore: " + err);
        Check(restored.GetVar("ask.answer") == "approve", "R10 answer variable set after restore");
    }

    // R11. Retry is refused while the tree waits for an LLM answer.
    {
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(EscalateDef("rg-retrywait"), &catalog, err), "R11 load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("rg-retrywait-prep-1", true, 0, "", "ok", 1100);
        Check(!bt.Retry("", false, 2000, err) && !err.empty() && bt.State() == "waitForLLM(SV)",
              "R11 retry refused while waitForLLM(SV): " + err);
    }

    // R12. Structural editing APIs (AppendNode, InsertNodeAfter, ReplaceNode, PruneNode):
    // mutate a live sequence safely, reject running-node / duplicate-id edits, and execute to completion.
    {
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        const char* def = R"JSON({"id":"rg-struct","root":{"type":"sequence","id":"seq","children":[
            {"type":"worker","id":"step1","summary":"s1","prompt":"p1","timeoutSec":60,"engine":"claude","model":"m"},
            {"type":"worker","id":"step2","summary":"s2","prompt":"p2","timeoutSec":60,"engine":"claude","model":"m"}
        ]}})JSON";
        Check(bt.LoadDefinition(def, &catalog, err), "R12 load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        Check(runner.startedWorkers.size() == 1 && runner.startedWorkers[0].proposedJobId == "rg-struct-step1-1",
              "R12 step1 started");

        // Running node cannot be replaced or pruned.
        Check(!bt.ReplaceNode("step1",
                              R"JSON({"type":"worker","id":"step1","summary":"s1","prompt":"changed","timeoutSec":60,"engine":"claude","model":"m"})JSON",
                              1050, err),
              "R12 ReplaceNode rejects running node");
        Check(!bt.PruneNode("step1", 1051, err), "R12 PruneNode rejects running node");

        // Appending / inserting after step1 / replacing step2 / pruning unwanted node while step1 runs:
        Check(bt.AppendNode("seq",
                            R"JSON({"type":"worker","id":"step3","summary":"s3","prompt":"p3","timeoutSec":60,"engine":"claude","model":"m"})JSON",
                            1100, err),
              "R12 AppendNode succeeds: " + err);
        Check(bt.InsertNodeAfter("step1",
                                 R"JSON({"type":"worker","id":"step1b","summary":"s1b","prompt":"p1b","timeoutSec":60,"engine":"claude","model":"m"})JSON",
                                 1101, err),
              "R12 InsertNodeAfter succeeds: " + err);
        Check(bt.ReplaceNode("step2",
                             R"JSON({"type":"sequence","id":"step2","children":[{"type":"worker","id":"step2a","summary":"s2a","prompt":"p2a","timeoutSec":60,"engine":"claude","model":"m"}]})JSON",
                             1102, err),
              "R12 ReplaceNode changes leaf to sequence: " + err);
        Check(bt.PruneNode("step3", 1103, err), "R12 PruneNode removes unstarted step3: " + err);

        // Execute through step1 -> step1b -> step2a and verify completion.
        bt.OnJobFinished("rg-struct-step1-1", true, 0, "", "ok1", 1200);
        Check(runner.startedWorkers.size() == 2 && runner.startedWorkers[1].proposedJobId == "rg-struct-step1b-1",
              "R12 inserted step1b runs next");
        bt.OnJobFinished("rg-struct-step1b-1", true, 0, "", "ok1b", 1300);
        Check(runner.startedWorkers.size() == 3 && runner.startedWorkers[2].proposedJobId == "rg-struct-step2a-1",
              "R12 replaced step2a runs after step1b");
        bt.OnJobFinished("rg-struct-step2a-1", true, 0, "", "ok2a", 1400);
        Check(bt.State() == "succeeded", "R12 edited sequence finishes as succeeded");
    }

    // R13. Phase 1 forEach failFast cancels active sibling items and skips unstarted items,
    // plus emptyBehavior="fail" vs "succeed".
    {
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        const char* def = R"JSON({"id":"rg-fe-ff","cwd":".","root":{
            "type":"forEach","id":"fe","items":[{"id":"a"},{"id":"b"},{"id":"c"}],
            "keyExpr":"${item.id}","concurrency":2,"onItemFailure":"failFast",
            "body":{"type":"job","id":"w","summary":"W ${item.id}","command":"c ${item.id}","timeoutSec":30,"maxAttempts":1}
        }})JSON";
        Check(bt.LoadDefinition(def, &catalog, err), "R13 load failFast forEach: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        Check(runner.startedJobs.size() == 2, "R13 concurrency=2 starts 2 items");
        bt.OnJobFinished(runner.startedJobs[0].proposedJobId, false, 1, "", "err", 1100);
        Check(bt.State() == "failed", "R13 failFast fails parent immediately on first item failure");
        Check(runner.cancelledJobs.size() == 1 && runner.cancelledJobs[0] == runner.startedJobs[1].proposedJobId,
              "R13 failFast cancels active sibling job and never starts 3rd item");

        BehaviorTree btEmptyFail;
        Check(btEmptyFail.LoadDefinition(
            R"JSON({"id":"rg-fe-ef","cwd":".","root":{"type":"forEach","id":"fe","items":[],"emptyBehavior":"fail","body":{"type":"job","id":"w","summary":"s","command":"c","timeoutSec":10}}})JSON",
            &catalog, err), "R13 load emptyBehavior=fail");
        btEmptyFail.SetJobRunner(&runner);
        btEmptyFail.Start(1000);
        Check(btEmptyFail.State() == "failed", "R13 emptyBehavior=fail fails on empty array");
    }

    // R14. Phase 1 implement-review-land macro template expands, namespaces internal refs, and validates cleanly.
    {
        nlohmann::json doc = {
            {"id", "rg-tmpl-land"},
            {"cwd", "."},
            {"root", {
                {"type", "template"},
                {"id", "item1"},
                {"template", "implement-review-land"},
                {"with", {
                    {"taskPrompt", "Implement X"},
                    {"testCommand", "ctest"},
                    {"landCommand", "land.ps1"},
                    {"postLandCommand", "verify.ps1"}
                }}
            }}
        };
        nlohmann::json expanded;
        std::string expErr;
        Check(ExpandBtTemplates(doc, L"", expanded, expErr), "R14 expand implement-review-land: " + expErr);
        std::vector<std::string> errs;
        Check(BehaviorTree::ValidateJson(expanded.dump(), &catalog, errs),
              "R14 expanded implement-review-land passes ValidateJson");
        const std::string dumped = expanded.dump();
        Check(dumped.find("\"item1/land\"") != std::string::npos &&
              dumped.find("\"item1/resolve_conflict\"") != std::string::npos &&
              dumped.find("--ours") != std::string::npos,
              "R14 namespaced land/resolve_conflict and conflict guard prompt preserved");
    }

    // R15. Phase 2 workspace policy validation
    {
        std::vector<std::string> errs;
        std::string good = R"({"id":"ws-ok","cwd":".","root":{"type":"sequence","workspace":{"mode":"worktree","baseRef":"origin/main","cleanup":"onSuccess","sharedLinks":[".cache"]},"children":[{"type":"job","id":"j","summary":"s","command":"c","timeoutSec":10}]}})";
        Check(BehaviorTree::ValidateJson(good, &catalog, errs), "R15 valid workspace policy accepted");

        errs.clear();
        std::string badMode = R"({"id":"ws-bad","cwd":".","root":{"type":"job","id":"j","summary":"s","command":"c","timeoutSec":10,"workspace":{"mode":"invalid"}}})";
        Check(!BehaviorTree::ValidateJson(badMode, &catalog, errs), "R15 invalid workspace mode rejected");
    }

    // R16. Phase 2 Windows locked worktree -> pending-prune fallback -> workspace prune recovery
    {
        std::wstring baseW = PathJoinWide(std::filesystem::temp_directory_path().wstring(), L"hancho_p2_ws_lock_test");
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(baseW), ec);
        std::wstring dataW = PathJoinWide(baseW, L"data");
        std::wstring wtW = PathJoinWide(PathJoinWide(PathJoinWide(dataW, L"worktrees"), L"bt1"), L"node1");
        EnsureDirectoryWide(wtW);
        std::wstring lockFileW = PathJoinWide(wtW, L"locked.txt");
        WriteFileAtomicWide(lockFileW, "busy");

        AcquiredWorkspace ws;
        ws.mode = "copy";
        ws.repoRoot = WideToUtf8(baseW);
        ws.worktreePath = WideToUtf8(wtW);

#ifdef _WIN32
        HANDLE hLock = CreateFileW(lockFileW.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        Check(hLock != INVALID_HANDLE_VALUE, "R16 locked file handle opened");
#endif
        std::string relStatus, relWarn;
        bool relOk = ReleaseWorkspace(ws, "onSuccess", true, "bt1", "node1", WideToUtf8(dataW),
                                      relStatus, relWarn, {10, 10, 10});
#ifdef _WIN32
        Check(relOk && relStatus == "pending-prune" && !relWarn.empty(),
              "R16 locked workspace falls back to pending-prune without failing job: " + relStatus);
        if (hLock != INVALID_HANDLE_VALUE) CloseHandle(hLock);
#else
        (void)relOk;
#endif
        const nlohmann::json list1 = ListWorkspacesJson(WideToUtf8(dataW), WideToUtf8(baseW));
        Check(list1["pendingPrune"].size() == 1, "R16 pending-prune recorded in list");

        const nlohmann::json pruneRes = PruneWorkspacesJson(WideToUtf8(dataW), 0, false, WideToUtf8(baseW));
        Check(pruneRes.value("pruned", 0) >= 1 && pruneRes.value("remainingPendingPrune", 1) == 0,
              "R16 workspace prune recovers locked directory after lock release");
        std::filesystem::remove_all(std::filesystem::path(baseW), ec);
    }

    // R17. Phase 3 forEach allowPartial + minSuccessRatio + rampUpSec
    {
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        const char* def = R"JSON({"id":"rg-fe-ap","cwd":".","root":{
            "type":"forEach","id":"fe","items":[{"id":"1"},{"id":"2"},{"id":"3"},{"id":"4"}],
            "keyExpr":"${item.id}","concurrency":4,"onItemFailure":"allowPartial","minSuccessRatio":0.75,
            "body":{"type":"job","id":"w","summary":"W ${item.id}","command":"c ${item.id}","timeoutSec":30,"maxAttempts":1}
        }})JSON";
        Check(bt.LoadDefinition(def, &catalog, err), "R17 load allowPartial: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        Check(runner.startedJobs.size() == 4, "R17 all 4 items started");
        bt.OnJobFinished(runner.startedJobs[0].proposedJobId, true, 0, "", "ok", 1100);
        bt.OnJobFinished(runner.startedJobs[1].proposedJobId, false, 1, "", "err", 1100);
        bt.OnJobFinished(runner.startedJobs[2].proposedJobId, true, 0, "", "ok", 1100);
        bt.OnJobFinished(runner.startedJobs[3].proposedJobId, true, 0, "", "ok", 1100);
        Check(bt.State() == "succeeded", "R17 3/4 (0.75) succeeds with minSuccessRatio=0.75");

        FakeJobRunner r2;
        BehaviorTree btRamp;
        const char* rampDef = R"JSON({"id":"rg-fe-ramp","cwd":".","root":{
            "type":"forEach","id":"fe","items":[{"id":"1"},{"id":"2"}],
            "keyExpr":"${item.id}","concurrency":2,"rampUpSec":5,
            "body":{"type":"job","id":"w","summary":"W ${item.id}","command":"c ${item.id}","timeoutSec":30,"maxAttempts":1}
        }})JSON";
        Check(btRamp.LoadDefinition(rampDef, &catalog, err), "R17 load rampUpSec: " + err);
        btRamp.SetJobRunner(&r2);
        btRamp.Start(1000);
        Check(r2.startedJobs.size() == 1, "R17 rampUpSec=5 starts only 1 item at t=1000");
        btRamp.Tick(2000);
        Check(r2.startedJobs.size() == 1, "R17 rampUpSec=5 holds 2nd item at t=2000");
        btRamp.Tick(6000);
        Check(r2.startedJobs.size() == 2, "R17 rampUpSec=5 starts 2nd item at t=6000");
    }

    // R18. Phase 3 builtin templates: live-service-check & sweep-and-report
    {
        nlohmann::json liveDoc = {
            {"id", "rg-live"},
            {"cwd", "."},
            {"root", {
                {"type", "template"},
                {"id", "lc"},
                {"template", "live-service-check"},
                {"with", {{"casesFile", "cases.json"}, {"checkCommand", "probe.ps1 ${item.id}"}, {"minSuccessRatio", 0.8}, {"concurrency", 2}}}
            }}
        };
        nlohmann::json exp1;
        std::string expErr;
        Check(ExpandBtTemplates(liveDoc, L"", exp1, expErr), "R18 expand live-service-check: " + expErr);
        std::vector<std::string> errs;
        Check(BehaviorTree::ValidateJson(exp1.dump(), &catalog, errs), "R18 live-service-check passes ValidateJson");

        nlohmann::json sweepDoc = {
            {"id", "rg-sweep"},
            {"cwd", "."},
            {"root", {
                {"type", "template"},
                {"id", "sw"},
                {"template", "sweep-and-report"},
                {"with", {{"prepareCommand", "prep.ps1"}, {"probeCommand", "probe.ps1"}}}
            }}
        };
        nlohmann::json exp2;
        Check(ExpandBtTemplates(sweepDoc, L"", exp2, expErr), "R18 expand sweep-and-report: " + expErr);
        errs.clear();
        Check(BehaviorTree::ValidateJson(exp2.dump(), &catalog, errs), "R18 sweep-and-report passes ValidateJson");
    }

    // R19. When catch exceeds maxRetries and enters otherwise(escalate), it goes straight to
    // waitForLLM(SV) without launching Auto fallback (and preserves this across save/restore).
    {
        const std::string catchEscDef = R"({
            "id": "rg-catch-sv",
            "root": {
                "type": "catch",
                "id": "guard",
                "maxRetries": 1,
                "child": { "type": "job", "id": "work", "summary": "work", "command": "work", "timeoutSec": 60 },
                "handlers": [
                    { "class": "startup_hang", "do": { "type": "set", "id": "mark", "var": "retried", "value": "1" }, "thenRetry": true }
                ],
                "otherwise": {
                    "type": "escalate",
                    "id": "gate",
                    "question": "Retries exhausted. Decide.",
                    "expect": ["continue", "stop"],
                    "timeoutSec": 500,
                    "fallback": { "afterSec": 10 }
                }
            }
        })";

        FakeHealth health;
        health.consult = {{"claude", "opus"}};
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(catchEscDef, &catalog, err), "R19 load: " + err);
        bt.SetJobRunner(&runner);
        bt.SetEngineHealth(&health);
        bt.Start(1000);
        Check(runner.startedJobs.size() == 1, "R19 attempt 1 started");

        // 1st startup_hang -> catch retries (catchRetries becomes 1)
        bt.OnJobFinished("rg-catch-sv-work-1", false, -1, "", "", 1100, "", "", "hang",
                         R"({"class":"startup_hang"})");
        Check(bt.State() == "running" && runner.startedJobs.size() == 2,
              "R19 1st startup_hang triggers catch retry");

        // 2nd startup_hang -> maxRetries exceeded -> otherwise(escalate) straight to waitForLLM(SV)
        bt.OnJobFinished("rg-catch-sv-work-2", false, -1, "", "", 1200, "", "", "hang2",
                         R"({"class":"startup_hang"})");
        Check(bt.State() == "waitForLLM(SV)" && bt.NodeState("gate") == "running",
              "R19 catch maxRetries exceeded enters waitForLLM(SV)");
        bt.OnTimer(100000);
        Check(runner.startedWorkers.empty() && bt.State() == "waitForLLM(SV)",
              "R19 OnTimer does not launch Auto fallback or timeout after catch maxRetries exceeded");

        // Save and restore preserves direct waitForLLM(SV) without scheduling Auto fallback.
        const std::string saved = bt.ToStateJson();
        FakeJobRunner runner2;
        BehaviorTree restored;
        Check(restored.LoadFromStateJson(saved, &catalog, 100500, err), "R19 restore: " + err);
        restored.SetJobRunner(&runner2);
        restored.SetEngineHealth(&health);
        restored.OnTimer(200000);
        Check(runner2.startedWorkers.empty() && restored.State() == "waitForLLM(SV)",
              "R19 restored tree stays waitForLLM(SV) without launching Auto fallback");
        Check(restored.Resume("gate", "stop", "SV handled maxRetries exhaustion", {}, 200100, err),
              "R19 SV Resume succeeds: " + err);
    }

    // R19b (card-task_38-GC-04). A build_collision retries only the build, once; impl is not run
    // again. A second collision ends the build guard, so the failure reaches the gate (otherwise).
    {
        const std::string collideDef = R"({
            "id": "rg-collide",
            "root": {
                "type": "catch",
                "id": "impl_guard",
                "maxRetries": 8,
                "handlers": [
                    { "class": "startup_hang", "do": { "type": "set", "id": "mark", "var": "hang", "value": "1" }, "thenRetry": false }
                ],
                "child": {
                    "type": "sequence",
                    "id": "impl_build_test",
                    "children": [
                        { "type": "job", "id": "impl", "summary": "impl", "command": "impl", "timeoutSec": 60 },
                        {
                            "type": "catch",
                            "id": "build_guard",
                            "child": { "type": "job", "id": "build", "summary": "build", "command": "build", "timeoutSec": 60 },
                            "handlers": [
                                { "class": "build_collision", "do": { "type": "wait", "sec": 60 }, "thenRetry": true, "maxRetries": 1 }
                            ],
                            "otherwise": "fail"
                        },
                        { "type": "job", "id": "test", "summary": "test", "command": "test", "timeoutSec": 60 }
                    ]
                },
                "otherwise": {
                    "type": "escalate",
                    "id": "gate",
                    "question": "Build failed again. Decide.",
                    "expect": ["continue", "stop"],
                    "timeoutSec": 500,
                    "fallback": { "afterSec": 10 }
                }
            }
        })";

        FakeHealth health;
        health.consult = {{"claude", "opus"}};
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(collideDef, &catalog, err), "R19b load: " + err);
        bt.SetJobRunner(&runner);
        bt.SetEngineHealth(&health);
        bt.Start(1000);
        Check(runner.startedJobs.size() == 1, "R19b impl started");

        // impl succeeds -> build starts (2nd job)
        bt.OnJobFinished("rg-collide-impl-1", true, 0, "", "ok", 1100);
        Check(runner.startedJobs.size() == 2, "R19b build started after impl");

        // 1st collision -> build guard waits 60 s, then retries the build only
        bt.OnJobFinished("rg-collide-build-1", false, 2, "", "", 1200, "", "", "collide1",
                         R"({"class":"build_collision"})");
        Check(bt.State() == "running" && runner.startedJobs.size() == 2,
              "R19b collision waits before the build retry");
        bt.OnTimer(61300);
        Check(runner.startedJobs.size() == 3, "R19b collision retries the build (no second impl run)");

        // 2nd collision -> no retry left in the build guard -> gate (waitForLLM(SV))
        bt.OnJobFinished("rg-collide-build-2", false, 2, "", "", 61400, "", "", "collide2",
                         R"({"class":"build_collision"})");
        Check(bt.State() == "waitForLLM(SV)" && bt.NodeState("gate") == "running" &&
                  runner.startedJobs.size() == 3,
              "R19b second collision reaches the gate without another impl or test run");
    }

    // R20. When Auto fallback times out (escalateDeadlineMs expires while Auto is running),
    // it falls back to waitForLLM(SV) instead of failing/stopping the tree.
    {
        FakeHealth health;
        health.consult = {{"claude", "opus"}};
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(EscalateDef("rg-autoto"), &catalog, err), "R20 load: " + err);
        bt.SetJobRunner(&runner);
        bt.SetEngineHealth(&health);
        bt.Start(1000);
        bt.OnJobFinished("rg-autoto-prep-1", true, 0, "", "ok", 1100);
        bt.OnTimer(11100);
        Check(bt.State() == "waitForLLM(Auto)" && runner.startedWorkers.size() == 1,
              "R20 Auto fallback launched");
        // Timeout expires at 1100 + 500*1000 = 501100 while Auto is still running.
        bt.OnTimer(501100);
        Check(bt.State() == "waitForLLM(SV)" && bt.NodeState("ask") == "running",
              "R20 Auto timeout falls back to waitForLLM(SV) instead of stopping");
        Check(runner.WasCancelled(runner.startedWorkers[0].proposedJobId),
              "R20 timed-out Auto fallback worker is cancelled");
        CheckSvWaitSurvivesRestore(bt, runner, &catalog, 501200, "R20");
    }

    // R21. When a catch handler's `do` node fails and `otherwise` is an escalate node,
    // it goes straight to waitForLLM(SV) without launching Auto fallback.
    {
        const std::string doFailDef = R"({
            "id": "rg-do-fail",
            "root": {
                "type": "catch",
                "id": "guard",
                "maxRetries": 1,
                "child": { "type": "job", "id": "work", "summary": "work", "command": "work", "timeoutSec": 60 },
                "handlers": [
                    { "class": "startup_hang", "do": { "type": "fail", "id": "bad_fix", "detail": "fix_broken" }, "thenRetry": true }
                ],
                "otherwise": {
                    "type": "escalate",
                    "id": "gate",
                    "question": "Handler failed. Decide.",
                    "expect": ["continue", "stop"],
                    "timeoutSec": 500,
                    "fallback": { "afterSec": 10 }
                }
            }
        })";

        FakeHealth health;
        health.consult = {{"claude", "opus"}};
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(doFailDef, &catalog, err), "R21 load: " + err);
        bt.SetJobRunner(&runner);
        bt.SetEngineHealth(&health);
        bt.Start(1000);
        bt.OnJobFinished("rg-do-fail-work-1", false, -1, "", "", 1100, "", "", "hang",
                         R"({"class":"startup_hang"})");
        Check(bt.State() == "waitForLLM(SV)" && bt.NodeState("gate") == "running",
              "R21 handler do failure enters waitForLLM(SV)");
        bt.OnTimer(50000);
        Check(runner.startedWorkers.empty() && bt.State() == "waitForLLM(SV)",
              "R21 OnTimer does not launch Auto fallback after handler do failure");
    }

    // R22. When StartWorker refuses (returns empty jobId) for Auto fallback,
    // the escalation returns to waitForLLM(SV) rather than sticking in waitForLLM(Auto).
    {
        class RefusingWorkerRunner : public FakeJobRunner {
        public:
            std::string StartWorker(const BtWorkerSpec&) override { return ""; }
        };
        FakeHealth health;
        health.consult = {{"claude", "opus"}};
        RefusingWorkerRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(EscalateDef("rg-refuse"), &catalog, err), "R22 load: " + err);
        bt.SetJobRunner(&runner);
        bt.SetEngineHealth(&health);
        bt.Start(1000);
        bt.OnJobFinished("rg-refuse-prep-1", true, 0, "", "ok", 1100);
        Check(bt.State() == "waitForLLM(SV)", "R22 waits in waitForLLM(SV) initially");
        bt.OnTimer(11100);
        Check(bt.State() == "waitForLLM(SV)" && bt.NodeState("ask") == "running",
              "R22 StartWorker refusal returns straight to waitForLLM(SV)");
        // Restore with a runner that would accept a worker, so a re-armed Auto is visible.
        FakeJobRunner acceptingRunner;
        CheckSvWaitSurvivesRestore(bt, acceptingRunner, &catalog, 11150, "R22");
        Check(bt.Resume("ask", "approve", "SV answered after StartWorker refusal", {}, 11200, err),
              "R22 SV Resume succeeds: " + err);
    }

    // R23. When catch exceeds maxRetries under bt.unattended == "1", it fails with escalationUnattended
    // instead of waiting in waitForLLM(SV).
    {
        const std::string unattendedCatchDef = R"({
            "id": "rg-catch-unatt",
            "vars": { "bt.unattended": "1" },
            "root": {
                "type": "catch",
                "id": "guard",
                "maxRetries": 1,
                "child": { "type": "job", "id": "work", "summary": "work", "command": "work", "timeoutSec": 60 },
                "handlers": [
                    { "class": "startup_hang", "do": { "type": "set", "id": "mark", "var": "retried", "value": "1" }, "thenRetry": true }
                ],
                "otherwise": {
                    "type": "escalate",
                    "id": "gate",
                    "question": "Retries exhausted.",
                    "expect": ["continue", "stop"],
                    "timeoutSec": 500,
                    "fallback": { "afterSec": 10 }
                }
            }
        })";

        FakeHealth health;
        health.consult = {{"claude", "opus"}};
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(unattendedCatchDef, &catalog, err), "R23 load: " + err);
        bt.SetJobRunner(&runner);
        bt.SetEngineHealth(&health);
        bt.Start(1000);
        bt.OnJobFinished("rg-catch-unatt-work-1", false, -1, "", "", 1100, "", "", "hang",
                         R"({"class":"startup_hang"})");
        Check(bt.State() == "running", "R23 1st startup_hang retries");
        bt.OnJobFinished("rg-catch-unatt-work-2", false, -1, "", "", 1200, "", "", "hang2",
                         R"({"class":"startup_hang"})");
        Check(bt.State() == "failed" && bt.NodeDetail("gate").find("escalationUnattended") != std::string::npos,
              "R23 unattended catch maxRetries exceeded fails with escalationUnattended");
    }

    // R24. When catch has an unmatched failure (maxRetries not exceeded), otherwise(escalate)
    // still uses Auto fallback after afterSec, and falls back to waitForLLM(SV) if Auto fails.
    {
        const std::string unmatchedDef = R"({
            "id": "rg-unmatched",
            "root": {
                "type": "catch",
                "id": "guard",
                "maxRetries": 1,
                "child": { "type": "job", "id": "work", "summary": "work", "command": "work", "timeoutSec": 60 },
                "handlers": [
                    { "class": "startup_hang", "do": { "type": "set", "id": "mark", "var": "retried", "value": "1" }, "thenRetry": true }
                ],
                "otherwise": {
                    "type": "escalate",
                    "id": "gate",
                    "question": "Unmatched failure. Decide.",
                    "expect": ["continue", "stop"],
                    "timeoutSec": 500,
                    "fallback": { "afterSec": 10 }
                }
            }
        })";

        FakeHealth health;
        health.consult = {{"claude", "opus"}};
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(unmatchedDef, &catalog, err), "R24 load: " + err);
        bt.SetJobRunner(&runner);
        bt.SetEngineHealth(&health);
        bt.Start(1000);
        bt.OnJobFinished("rg-unmatched-work-1", false, 1, "", "compile error", 1100, "", "", "exit 1",
                         R"({"class":"exit_nonzero"})");
        Check(bt.State() == "waitForLLM(SV)", "R24 unmatched failure starts in waitForLLM(SV)");
        bt.OnTimer(11100);
        Check(bt.State() == "waitForLLM(Auto)" && runner.startedWorkers.size() == 1,
              "R24 unmatched failure triggers Auto fallback after afterSec");
        bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, false, 1, "", "boom", 11200);
        Check(bt.State() == "waitForLLM(SV)" && bt.NodeState("gate") == "running",
              "R24 Auto fallback failure returns to waitForLLM(SV)");
        CheckSvWaitSurvivesRestore(bt, runner, &catalog, 11300, "R24");
    }

    // R25. The card template's gate sends the failed build's log, not the impl log, and
    // bt.failedLogTail holds the last real output line instead of Hancho's exit banner.
    {
        nlohmann::json card = BtTemplateDefinition("card");
        auto& steps = card["root"]["child"]["children"];
        steps[0] = nlohmann::json{{"type", "job"}, {"id", "impl"}, {"summary", "impl"},
                                  {"command", "impl"}, {"timeoutSec", 60}};
        steps[1]["child"]["command"] = "cmake --build build";
        steps[2]["command"] = "build\\Release\\card_smoke.exe";
        steps[1]["child"].erase("blame");  // blame must name an agent node; impl is a plain job here
        steps[2].erase("blame");
        card["id"] = "rg-card";

        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        const bool loaded = bt.LoadDefinition(card.dump(), &catalog, err);
        Check(loaded, "R25 load card template: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("rg-card-impl-1", true, 0, "", "impl done", 1100);
        const std::string buildLog =
            "Compiling src/a.cpp\r\n"
            "src/a.cpp(12): error C2065: 'foo': undeclared identifier\r\n"
            "build failed with 1 error\r\n"
            "\r\n"
            "================================================================================\r\n"
            "[Hancho] Process Exited (Failed)\r\n"
            "Exit Code   : 2\r\n"
            "End Time    : 2026-12-25 10:00:00\r\n"
            "Uptime      : 0:00:03 (3s)\r\n"
            "Done File   : x.done\r\n"
            "================================================================================\r\n";
        bt.OnJobFinished("rg-card-build-1", false, 2, "", buildLog, 1200, "", "", "exit 2");
        Check(bt.NodeState("gate") == "running", "R25 failed build reaches the gate escalation");

        BtEscalationPacket pkt;
        Check(bt.GetEscalationPacket("gate", pkt), "R25 gate packet is available");
        const nlohmann::json pj = nlohmann::json::parse(pkt.json, nullptr, false);
        const nlohmann::json logs = pj.is_object() && pj.contains("include")
            ? pj["include"].value("logs", nlohmann::json::object()) : nlohmann::json::object();
        Check(logs.is_object() && logs.contains("build") &&
              logs["build"].get<std::string>().find("error C2065") != std::string::npos,
              "R25 packet carries the compiler error line from the failed build log");
        Check(logs.is_object() && !logs.contains("impl"),
              "R25 packet omits the impl log when build failed");
        Check(bt.GetVar("bt.failedStep") == "build", "R25 bt.failedStep names the build node");
        Check(bt.GetVar("bt.failedLogTail") ==
              "Compiling src/a.cpp\nsrc/a.cpp(12): error C2065: 'foo': undeclared identifier\n"
              "build failed with 1 error",
              "R25 bt.failedLogTail holds the last real output lines, not the exit banner: " +
                  bt.GetVar("bt.failedLogTail"));
    }

    // R39 (card-task_39-TO-01). With the real card template, a timed-out build or test, a hung impl
    // and a denied permission never end the card as succeeded; the test does not run after a failed
    // build. Build/test time limits come from card params: positive integers, unset keeps 900 s.
    {
        auto cardDef = []() {
            nlohmann::json card = BtTemplateDefinition("card");
            auto& steps = card["root"]["child"]["children"];
            steps[0] = nlohmann::json{{"type", "job"}, {"id", "impl"}, {"summary", "impl"},
                                      {"command", "impl"}, {"timeoutSec", 60}};
            steps[1]["child"]["command"] = "cmake --build build";
            steps[2]["command"] = "build\\Release\\card_smoke.exe";
            steps[1]["child"].erase("blame");
            steps[2].erase("blame");
            card["id"] = "rg-card39";
            return card;
        };
        auto startCard = [&](BehaviorTree& bt, FakeJobRunner& runner, const std::string& label) {
            std::string err;
            Check(bt.LoadDefinition(cardDef().dump(), &catalog, err), label + " load: " + err);
            bt.SetJobRunner(&runner);
            bt.Start(1000);
        };
        {
            // Control: a clean run succeeds, so the harness itself is sound.
            FakeJobRunner runner;
            BehaviorTree bt;
            startCard(bt, runner, "R39 control");
            bt.OnJobFinished("rg-card39-impl-1", true, 0, "", "impl done", 1100);
            bt.OnJobFinished("rg-card39-build-1", true, 0, "", "build done", 1200);
            bt.OnJobFinished("rg-card39-test-1", true, 0, "", "test done", 1300);
            Check(bt.State() == "succeeded", "R39 control: a clean card succeeds");
        }
        {
            // A plain build that times out is a timeout: the gate takes it and the test never runs.
            FakeJobRunner runner;
            BehaviorTree bt;
            startCard(bt, runner, "R39 build");
            bt.OnJobFinished("rg-card39-impl-1", true, 0, "", "impl done", 1100);
            bt.OnJobFinished("rg-card39-build-1", false, -1, "", "", 1200, "", "", "build timed out",
                             R"({"class":"timeout"})");
            Check(bt.State() != "succeeded", "R39 timed-out build never ends the card as succeeded");
            Check(bt.NodeState("gate") == "running", "R39 timed-out build reaches the gate");
            Check(runner.startedJobs.size() == 2, "R39 test does not run after a timed-out build");
        }
        {
            // A timed-out test is not success either.
            FakeJobRunner runner;
            BehaviorTree bt;
            startCard(bt, runner, "R39 test");
            bt.OnJobFinished("rg-card39-impl-1", true, 0, "", "impl done", 1100);
            bt.OnJobFinished("rg-card39-build-1", true, 0, "", "build done", 1200);
            bt.OnJobFinished("rg-card39-test-1", false, -1, "", "", 1300, "", "", "test timed out",
                             R"({"class":"timeout"})");
            Check(bt.State() != "succeeded", "R39 timed-out test never ends the card as succeeded");
            Check(bt.NodeState("gate") == "running", "R39 timed-out test reaches the gate");
        }
        {
            // A hung impl (startup_hang after its engines) goes to the gate, not to success; no build runs.
            FakeJobRunner runner;
            BehaviorTree bt;
            startCard(bt, runner, "R39 hang");
            bt.OnJobFinished("rg-card39-impl-1", false, -1, "", "", 1100, "", "", "hang",
                             R"({"class":"startup_hang"})");
            Check(bt.State() != "succeeded", "R39 hung impl never ends the card as succeeded");
            Check(bt.NodeState("gate") == "running", "R39 hung impl reaches the gate");
            Check(runner.startedJobs.size() == 1, "R39 build does not run after a hung impl");
        }
        {
            // A denied permission goes to the gate, not to success.
            FakeJobRunner runner;
            BehaviorTree bt;
            startCard(bt, runner, "R39 permit");
            bt.OnJobFinished("rg-card39-impl-1", false, -1, "", "", 1100, "", "", "denied",
                             R"({"class":"permission_denied"})");
            Check(bt.State() != "succeeded", "R39 denied permission never ends the card as succeeded");
            Check(bt.NodeState("gate") == "running", "R39 denied permission reaches the gate");
            Check(runner.startedJobs.size() == 1, "R39 build does not run after a denied permission");
        }
        {
            // Time limit params: set, unset and invalid.
            std::string err;
            Check(ValidateCardStepTimeouts(nlohmann::json::object(), err), "R39 unset time limits are valid");
            Check(ValidateCardStepTimeouts({{"buildTimeoutSec", 1800}, {"testTimeoutSec", 1200}}, err),
                  "R39 set time limits are valid");
            Check(!ValidateCardStepTimeouts({{"buildTimeoutSec", 0}}, err), "R39 zero build limit is invalid");
            Check(!ValidateCardStepTimeouts({{"testTimeoutSec", -5}}, err), "R39 negative test limit is invalid");
            Check(!ValidateCardStepTimeouts({{"buildTimeoutSec", "900"}}, err), "R39 string limit is invalid");
            Check(!ValidateCardStepTimeouts({{"testTimeoutSec", 1.5}}, err), "R39 fractional limit is invalid");

            nlohmann::json card = BtTemplateDefinition("card");
            auto& steps = card["root"]["child"]["children"];
            ApplyCardStepTimeout(steps[1]["child"], "build", {{"buildTimeoutSec", 1800}});
            ApplyCardStepTimeout(steps[2], "test", {{"testTimeoutSec", 1200}});
            Check(steps[1]["child"]["timeoutSec"] == 1800, "R39 buildTimeoutSec sets the build limit");
            Check(steps[2]["timeoutSec"] == 1200, "R39 testTimeoutSec sets the test limit");

            nlohmann::json unset = BtTemplateDefinition("card");
            auto& usteps = unset["root"]["child"]["children"];
            ApplyCardStepTimeout(usteps[1]["child"], "build", nlohmann::json::object());
            ApplyCardStepTimeout(usteps[2], "test", nlohmann::json::object());
            Check(usteps[1]["child"]["timeoutSec"] == 900 && usteps[2]["timeoutSec"] == 900,
                  "R39 unset time limits keep 900 s");
        }
    }

    // R26. When impl itself fails, the card gate still gets the impl log (as the failed step).
    {
        nlohmann::json card = BtTemplateDefinition("card");
        auto& steps = card["root"]["child"]["children"];
        steps[0] = nlohmann::json{{"type", "job"}, {"id", "impl"}, {"summary", "impl"},
                                  {"command", "impl"}, {"timeoutSec", 60}};
        steps[1]["child"]["command"] = "cmake --build build";
        steps[2]["command"] = "build\\Release\\card_smoke.exe";
        steps[1]["child"].erase("blame");  // blame must name an agent node; impl is a plain job here
        steps[2].erase("blame");
        card["id"] = "rg-card";

        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        const bool loaded = bt.LoadDefinition(card.dump(), &catalog, err);
        Check(loaded, "R26 load card template: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("rg-card-impl-1", false, 1, "", "agent gave up\nno changes", 1100, "", "", "exit 1");
        Check(bt.NodeState("gate") == "running", "R26 impl failure reaches the gate escalation");

        BtEscalationPacket pkt;
        Check(bt.GetEscalationPacket("gate", pkt), "R26 gate packet is available");
        const nlohmann::json pj = nlohmann::json::parse(pkt.json, nullptr, false);
        const nlohmann::json logs = pj.is_object() && pj.contains("include")
            ? pj["include"].value("logs", nlohmann::json::object()) : nlohmann::json::object();
        Check(logs.is_object() && logs.contains("impl") &&
              logs["impl"].get<std::string>().find("no changes") != std::string::npos,
              "R26 packet carries the impl log when impl failed");
    }

    // R27. buildResource: the task's cardDefaults supply the write lock for the card's build/test
    // steps, a card's own params override it, an unset value leaves the steps unchanged, and a value
    // of any other type is rejected.
    {
        auto writeOf = [](const nlohmann::json& step) {
            return step.contains("resources") ? step["resources"]["write"] : nlohmann::json();
        };
        const nlohmann::json taskDefaults = {{"buildResource", "repo:main"}};
        const nlohmann::json emptyParams = nlohmann::json::object();

        // Value from cardDefaults.
        nlohmann::json card = BtTemplateDefinition("card");
        auto& steps = card["root"]["child"]["children"];
        const nlohmann::json fromDefaults = MergeCardParams(taskDefaults, emptyParams);
        ApplyBuildResourceWriteToStep(steps[1]["child"], fromDefaults);
        ApplyBuildResourceWriteToStep(steps[2], fromDefaults);
        Check(writeOf(steps[1]["child"]) == nlohmann::json::array({"repo:main"}),
              "R27 cardDefaults buildResource sets resources.write on the build step");
        Check(writeOf(steps[2]) == nlohmann::json::array({"repo:main"}),
              "R27 cardDefaults buildResource sets resources.write on the test step");
        Check(!steps[0].contains("resources"), "R27 impl step gets no resources");

        // Override from the card's params (the card's value wins, string form).
        const nlohmann::json cardParams = {{"buildResource", "repo:other"}};
        const nlohmann::json overridden = MergeCardParams(taskDefaults, cardParams);
        nlohmann::json card2 = BtTemplateDefinition("card");
        auto& steps2 = card2["root"]["child"]["children"];
        ApplyBuildResourceWriteToStep(steps2[1]["child"], overridden);
        Check(writeOf(steps2[1]["child"]) == nlohmann::json::array({"repo:other"}),
              "R27 card params buildResource overrides cardDefaults");

        // Array form is kept as a list.
        const nlohmann::json arrParams = {{"buildResource", nlohmann::json::array({"a", "b"})}};
        const nlohmann::json arr = MergeCardParams(taskDefaults, arrParams);
        nlohmann::json card3 = BtTemplateDefinition("card");
        auto& steps3 = card3["root"]["child"]["children"];
        ApplyBuildResourceWriteToStep(steps3[2], arr);
        Check(writeOf(steps3[2]) == nlohmann::json::array({"a", "b"}), "R27 array buildResource is kept as a list");

        // No value: expansion unchanged.
        nlohmann::json card4 = BtTemplateDefinition("card");
        auto& steps4 = card4["root"]["child"]["children"];
        const nlohmann::json none = MergeCardParams(nlohmann::json::object(), emptyParams);
        ApplyBuildResourceWriteToStep(steps4[1]["child"], none);
        ApplyBuildResourceWriteToStep(steps4[2], none);
        Check(!steps4[1]["child"].contains("resources") && !steps4[2].contains("resources"),
              "R27 unset buildResource leaves build/test unchanged");
        std::string err;
        Check(ValidateBuildResource(none, err), "R27 unset buildResource validates");

        // Invalid types are rejected with a clear error.
        err.clear();
        Check(!ValidateBuildResource(nlohmann::json{{"buildResource", 5}}, err) &&
                  err.find("buildResource") != std::string::npos,
              "R27 numeric buildResource is rejected: " + err);
        err.clear();
        Check(!ValidateBuildResource(nlohmann::json{{"buildResource", nullptr}}, err),
              "R27 null buildResource is rejected");
        err.clear();
        Check(!ValidateBuildResource(nlohmann::json{{"buildResource", nlohmann::json::array({"ok", 3})}}, err),
              "R27 array with a non-string item is rejected: " + err);
        err.clear();
        Check(!ValidateBuildResource(nlohmann::json{{"buildResource", ""}}, err),
              "R27 empty buildResource string is rejected");
        err.clear();
        Check(ValidateBuildResource(nlohmann::json{{"buildResource", nlohmann::json::array({"a", "b"})}}, err),
              "R27 array of strings is accepted");
    }

    // R28. Card template with a blamed agent: a failed build's error is fed back into the impl
    // prompt on one re-run; the feedback survives save/load and is cleared once build succeeds.
    // A second failure with the same signature fails the card without another impl run or gate.
    // A different signature after the feedback run reaches the gate.
    const std::string compileLog =
        "Compiling src/a.cpp\r\n"
        "src/a.cpp(12): error C2065: 'foo': undeclared identifier\r\n"
        "build failed with 1 error\r\n";
    const std::string otherCompileLog =
        "Compiling src/b.cpp\r\n"
        "src/b.cpp(7): error C2660: 'bar': function does not take 1 arguments\r\n"
        "build failed with 1 error\r\n";
    auto makeCardWithAgent = [](const std::string& id) {
        nlohmann::json card = BtTemplateDefinition("card");
        auto& steps = card["root"]["child"]["children"];
        steps[0]["prompt"] = "Implement the card.";
        steps[0]["engines"] = nlohmann::json::array();
        steps[0]["engines"].push_back({{"engine", "agy"}, {"model", "m1"}});
        steps[0]["engines"].push_back({{"engine", "opencode"}, {"model", "m2"}});
        steps[1]["child"]["command"] = "cmake --build build";
        steps[2]["command"] = "build\\Release\\card_smoke.exe";
        card["id"] = id;
        return card;
    };
    const std::string classExit = R"({"class":"exit_nonzero"})";
    {
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(makeCardWithAgent("rg-fb").dump(), &catalog, err), "R28 load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        Check(runner.startedWorkers.size() == 1 &&
                  runner.startedWorkers[0].prompt.find("Previous attempt failed") == std::string::npos,
              "R28 first impl prompt has no feedback");
        bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, true, 0, "", "impl done", 1100);
        Check(runner.startedJobs.size() == 1, "R28 build starts after impl");
        bt.OnJobFinished(runner.startedJobs[0].proposedJobId, false, 2, "", compileLog, 1200, "", "",
                         "exit 2", classExit);
        Check(runner.startedWorkers.size() == 2, "R28 impl runs once more after a compile error");
        const std::string& rerunPrompt = runner.startedWorkers[1].prompt;
        Check(rerunPrompt.rfind("Implement the card.", 0) == 0 &&
                  rerunPrompt.find("Previous attempt failed") != std::string::npos &&
                  rerunPrompt.find("src/a.cpp(12): error C2065") != std::string::npos &&
                  rerunPrompt.find("already present") != std::string::npos,
              "R28 second impl prompt carries the compiler error and the fix instruction");
        Check(bt.NodeState("gate") != "running", "R28 compile error does not reach the gate before the feedback run");

        const std::string saved = bt.ToStateJson();
        BehaviorTree restored;
        Check(restored.LoadFromStateJson(saved, &catalog, 1150, err), "R28 restore: " + err);
        Check(restored.ToStateJson().find("error C2065") != std::string::npos,
              "R28 feedback survives save and load");

        bt.OnJobFinished(runner.startedWorkers[1].proposedJobId, true, 0, "", "impl done again", 1300);
        Check(runner.startedJobs.size() == 2, "R28 build runs after the feedback run");
        bt.OnJobFinished(runner.startedJobs[1].proposedJobId, true, 0, "", "build ok", 1400);
        Check(bt.ToStateJson().find("Previous attempt failed") == std::string::npos,
              "R28 feedback is cleared once the build succeeds");
        Check(runner.startedJobs.size() == 3, "R28 test starts after build succeeds");
        bt.OnJobFinished(runner.startedJobs[2].proposedJobId, true, 0, "", "tests ok", 1500);
        Check(bt.State() == "succeeded" && runner.startedWorkers.size() == 2,
              "R28 card succeeds after one feedback run");
    }
    {
        // Same signature after the feedback run: the card fails, impl is not run again, no gate.
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(makeCardWithAgent("rg-fb-same").dump(), &catalog, err), "R28b load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, true, 0, "", "impl done", 1100);
        bt.OnJobFinished(runner.startedJobs[0].proposedJobId, false, 2, "", compileLog, 1200, "", "",
                         "exit 2", classExit);
        Check(runner.startedWorkers.size() == 2, "R28b feedback run starts");
        bt.OnJobFinished(runner.startedWorkers[1].proposedJobId, true, 0, "", "impl done again", 1300);
        bt.OnJobFinished(runner.startedJobs[1].proposedJobId, false, 2, "", compileLog, 1400, "", "",
                         "exit 2", classExit);
        Check(runner.startedWorkers.size() == 2, "R28b same signature does not run impl a third time");
        Check(bt.State() == "failed", "R28b same signature fails the card, got " + bt.State());
        Check(bt.NodeState("gate") != "running", "R28b same signature does not call the gate");
        Check(bt.NodeDetail("build").find("repeatedFailure: build") != std::string::npos,
              "R28b build detail names the repeated failure: " + bt.NodeDetail("build"));
    }
    {
        // A different signature after the feedback run is not a repeat: it reaches the gate.
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(makeCardWithAgent("rg-fb-diff").dump(), &catalog, err), "R28c load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, true, 0, "", "impl done", 1100);
        bt.OnJobFinished(runner.startedJobs[0].proposedJobId, false, 2, "", compileLog, 1200, "", "",
                         "exit 2", classExit);
        bt.OnJobFinished(runner.startedWorkers[1].proposedJobId, true, 0, "", "impl done again", 1300);
        bt.OnJobFinished(runner.startedJobs[1].proposedJobId, false, 2, "", otherCompileLog, 1400, "", "",
                         "exit 2", classExit);
        Check(bt.NodeState("gate") == "running" && runner.startedWorkers.size() == 2,
              "R28c a different signature after the feedback run reaches the gate");
    }

    // R29. Output that is not UTF-8 (Japanese tools write Shift-JIS) must not reach variables, events
    // or the feedback prompt as invalid UTF-8: JSON dump() throws on it.
    {
        const std::string sjisLog = "src/a.cpp(12): error C2065: \x92\xE8\x8B\x60\x82\xB3\x82\xEA\r\nplain line\r\n";
        auto dumps = [](const std::string& s) {
            try { return !nlohmann::json(s).dump().empty(); } catch (const std::exception&) { return false; }
        };
        Check(!dumps(sjisLog), "R29 the sample log is not valid UTF-8");
        Check(ToValidUtf8("ok \xE5\xAE\x9A\n") == "ok \xE5\xAE\x9A\n", "R29 valid UTF-8 is unchanged");
        const std::string cut = ToValidUtf8("ok\n\xE5\xAE");
        Check(dumps(cut) && cut.rfind("ok\n", 0) == 0, "R29 a cut character becomes valid text");
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        const bool loaded = bt.LoadDefinition(makeCardWithAgent("rg-sjis").dump(), &catalog, err);
        Check(loaded, "R29 load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, true, 0, "", "impl done", 1100);
        bt.OnJobFinished(runner.startedJobs[0].proposedJobId, false, 2, "", sjisLog, 1200, "", "",
                         "exit 2 \x92\xE8", classExit);
        const std::string tail = bt.GetVar("bt.failedLogTail");
        Check(dumps(tail) && tail.find("error C2065") != std::string::npos && tail.find("plain line") != std::string::npos,
              "R29 bt.failedLogTail is valid UTF-8 and keeps the lines");
#ifdef _WIN32
        if (GetACP() == 932) {
            Check(tail.find("\xE5\xAE\x9A\xE7\xBE\xA9") != std::string::npos, "R29 Shift-JIS text is readable");
        }
#endif
        Check(dumps(bt.NodeDetail("build")), "R29 the failure detail is valid UTF-8");
        Check(runner.startedWorkers.size() == 2 && dumps(runner.startedWorkers[1].prompt) &&
                  runner.startedWorkers[1].prompt.find("error C2065") != std::string::npos,
              "R29 the feedback prompt is valid UTF-8 and carries the error");
    }

    // R30. A retry from a step after a failed earlier step of the same sequence is refused, and
    // changes nothing. The error names the failed step. Retrying the failed step still works.
    {
        const std::string def = R"({"id":"rg-seq","root":{"type":"sequence","id":"seq","children":[
            {"type":"job","id":"build","summary":"b","command":"b","timeoutSec":60},
            {"type":"job","id":"test","summary":"t","command":"t","timeoutSec":60}]}})";
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, &catalog, err), "R30 load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("rg-seq-build-1", false, 1, "", "", 1100);
        Check(bt.State() == "failed" && runner.startedJobs.size() == 1, "R30 build failed");

        const size_t startedBefore = runner.startedJobs.size();
        const int testRunsBefore = bt.NodeRunCount("test");
        Check(!bt.CheckRetryFrom("test", false, err) &&
                  err.find("step 'build' before 'test' failed") != std::string::npos &&
                  err.find("bt retry --id rg-seq --from build") != std::string::npos,
              "R30 error names the failed step and the command to use: " + err);
        Check(!bt.Retry("test", false, 1200, err) && bt.State() == "failed" &&
                  runner.startedJobs.size() == startedBefore && bt.NodeRunCount("test") == testRunsBefore,
              "R30 refused retry changes neither state nor counters");
        Check(bt.Retry("build", false, 1300, err) && runner.startedJobs.size() == startedBefore + 1,
              "R30 retry from the failed step itself runs: " + err);
    }

    // R31. The same rule in a nested sequence: a failed branch is named by its failed step.
    {
        const std::string def = R"({"id":"rg-nest","root":{"type":"sequence","id":"outer","children":[
            {"type":"sequence","id":"inner","children":[
                {"type":"job","id":"build","summary":"b","command":"b","timeoutSec":60},
                {"type":"job","id":"lint","summary":"l","command":"l","timeoutSec":60}]},
            {"type":"job","id":"test","summary":"t","command":"t","timeoutSec":60}]}})";
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, &catalog, err), "R31 load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("rg-nest-build-1", false, 1, "", "", 1100);
        const size_t startedBefore = runner.startedJobs.size();
        Check(!bt.Retry("test", false, 1200, err) && err.find("step 'build' before 'test' failed") != std::string::npos,
              "R31 nested failed step is named, not the branch: " + err);
        Check(!bt.Retry("lint", false, 1210, err) && err.find("step 'build' before 'lint' failed") != std::string::npos,
              "R31 a sibling of the failed step inside the branch is refused: " + err);
        Check(runner.startedJobs.size() == startedBefore, "R31 refused retries start no job");
    }

    // R31b. A failed step without an id is named by its node key, which `--from` accepts.
    {
        const std::string def = R"({"id":"rg-noid","root":{"type":"sequence","id":"seq","children":[
            {"type":"job","summary":"b","command":"b","timeoutSec":60},
            {"type":"job","id":"test","summary":"t","command":"t","timeoutSec":60}]}})";
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, &catalog, err), "R31b load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished(runner.startedJobs[0].proposedJobId, false, 1, "", "", 1100);
        Check(!bt.Retry("test", false, 1200, err), "R31b retry after a failed step without an id is refused");
        const std::string flag = "--from ";
        const size_t at = err.rfind(flag);
        const std::string key = at == std::string::npos ? std::string() : err.substr(at + flag.size());
        Check(!key.empty() && bt.Retry(key, false, 1300, err) && runner.startedJobs.size() == 2,
              "R31b the command in the error works, key '" + key + "': " + err);
    }

    // R32. A failed step inside a catch: the catch's handler must not run again because of a
    // refused retry.
    {
        const std::string def = R"({"id":"rg-cat","root":{"type":"catch","id":"guard",
            "child":{"type":"sequence","id":"seq","children":[
                {"type":"job","id":"build","summary":"b","command":"b","timeoutSec":60},
                {"type":"job","id":"test","summary":"t","command":"t","timeoutSec":60}]},
            "handlers":[{"class":"startup_hang","do":{"type":"set","id":"mark","var":"retried","value":"1"},"thenRetry":false}]}})";
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, &catalog, err), "R32 load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("rg-cat-build-1", false, -1, "", "", 1100, "", "", "hang",
                         R"({"class":"startup_hang"})");
        const int marksBefore = bt.NodeRunCount("mark");
        const std::string stateBefore = bt.State();
        const size_t startedBefore = runner.startedJobs.size();
        Check(marksBefore >= 1, "R32 handler ran once for the failed build");
        Check(!bt.Retry("test", false, 1200, err) && err.find("step 'build' before 'test' failed") != std::string::npos,
              "R32 retry after a failed step inside catch is refused: " + err);
        Check(bt.NodeRunCount("mark") == marksBefore && bt.State() == stateBefore &&
                  runner.startedJobs.size() == startedBefore,
              "R32 refused retry does not run the handler again");
    }

    // R33. Allowed retries keep working: an earlier failed child of a fallback does not block a
    // retry of a later child.
    {
        const std::string def = R"({"id":"rg-fb","root":{"type":"fallback","id":"fb","children":[
            {"type":"job","id":"a","summary":"a","command":"a","timeoutSec":60},
            {"type":"job","id":"b","summary":"b","command":"b","timeoutSec":60}]}})";
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, &catalog, err), "R33 load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("rg-fb-a-1", false, 1, "", "", 1100);
        bt.OnJobFinished("rg-fb-b-1", false, 1, "", "", 1200);
        Check(bt.State() == "failed", "R33 fallback failed");
        const size_t startedBefore = runner.startedJobs.size();
        Check(bt.Retry("b", false, 1300, err) && runner.startedJobs.size() == startedBefore + 1,
              "R33 retry of a fallback child after a failed sibling runs: " + err);
    }

    // R40. Rate limits (doc/bt-spec.md "Rate limits"). A known reset at most 60 s away keeps the
    // engine and retries at most 3 times; any other rate limit switches engine at once (another
    // provider first); with no candidate left the step stops and reports. An explicit user `wait`
    // node keeps its length.
    {
        Check(kBtShortRateLimitWaitSec == 60 && kBtShortRateLimitMaxRetries == 3,
              "R40 shared limits are 60 s and 3 retries");
        const int64_t nowMs = 1000000000000LL;
        Check(IsShortRateLimitReset(1000000060LL, nowMs), "R40 a reset 60 s away is short");
        Check(!IsShortRateLimitReset(1000000061LL, nowMs), "R40 a reset 61 s away is not short");
        Check(!IsShortRateLimitReset(0, nowMs), "R40 an unknown reset is not short");
        const nlohmann::json withReset = {{"class", "rate_limited"}, {"detail", {{"resetsAtEpochSec", 1000000060}}}};
        Check(BtRateLimitResetEpochSec(withReset) == 1000000060, "R40 reset is read from detail.resetsAtEpochSec");
        Check(BtRateLimitResetEpochSec(nlohmann::json{{"class", "rate_limited"}}) == 0,
              "R40 a diagnostic without a reset reads as unknown");

        // The built-in templates wait the shared short limit, with the shared retry cap, and have no
        // 600 s wait left.
        for (const char* name : {"resilient-agent", "card", "card-sequence"}) {
            const nlohmann::json def = BtTemplateDefinition(name);
            std::vector<nlohmann::json> handlers;
            CollectRateLimitHandlers(def, handlers);
            bool ok = !handlers.empty();
            for (const auto& h : handlers) {
                ok = ok && h["do"].value("type", "") == "wait" &&
                     h["do"].value("sec", 0) == kBtShortRateLimitWaitSec &&
                     h.value("maxRetries", 0) == kBtShortRateLimitMaxRetries;
            }
            Check(ok, std::string("R40 ") + name + " rate_limited handler waits the short limit with the retry cap");
            Check(def.dump().find("\"sec\":600") == std::string::npos,
                  std::string("R40 ") + name + " template has no 600 s wait");
        }

        auto eng = [](const char* e, const char* m) { return nlohmann::json{{"engine", e}, {"model", m}}; };
        const nlohmann::json threeCandidates = nlohmann::json::array(
            {eng("agy", "m1"), eng("agy", "m2"), eng("opencode", "m3")});
        const nlohmann::json oneCandidate = nlohmann::json::array({eng("agy", "m1")});
        const int64_t nowSec = (BtWallClockEpochMs() + 999) / 1000;  // ceil: the reset is never early
        auto resetClass = [](int64_t resetSec) {
            return nlohmann::json{{"class", "rate_limited"}, {"detail", {{"resetsAtEpochSec", resetSec}}}}.dump();
        };
        auto startCard = [&](BehaviorTree& bt, FakeJobRunner& runner, const std::string& id,
                             const nlohmann::json& engines, const std::string& label) {
            auto card = makeCardWithAgent(id);
            card["root"]["child"]["children"][0]["engines"] = engines;
            std::string err;
            Check(bt.LoadDefinition(card.dump(), &catalog, err), label + " load: " + err);
            bt.SetJobRunner(&runner);
            bt.Start(1000);
        };

        {
            // A short reset waits and keeps the same model.
            FakeJobRunner runner;
            BehaviorTree bt;
            startCard(bt, runner, "rg-r40a", threeCandidates, "R40a");
            bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, false, -1, "", "", 2000, "", "",
                             "rate limited", resetClass(nowSec + 30));
            Check(runner.startedWorkers.size() == 1, "R40a a short reset waits before the retry");
            bt.OnTimer(62500);
            Check(runner.startedWorkers.size() == 2 && runner.startedWorkers[1].engine == "agy" &&
                      runner.startedWorkers[1].model == "m1",
                  "R40a a short reset retries the same model");
        }
        {
            // A reset 61 s away switches at once, to another provider before the same one.
            FakeJobRunner runner;
            BehaviorTree bt;
            startCard(bt, runner, "rg-r40b", threeCandidates, "R40b");
            bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, false, -1, "", "", 2000, "", "",
                             "rate limited", resetClass(nowSec + 61));
            bt.OnTimer(2100);
            Check(runner.startedWorkers.size() == 2 && runner.startedWorkers[1].engine == "opencode",
                  "R40b a reset 61 s away switches to another provider first");
        }
        {
            // A 5-hour plan limit switches at once.
            FakeJobRunner runner;
            BehaviorTree bt;
            startCard(bt, runner, "rg-r40c", threeCandidates, "R40c");
            bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, false, -1, "", "", 2000, "", "",
                             "rate limited", resetClass(nowSec + 18000));
            bt.OnTimer(2100);
            Check(runner.startedWorkers.size() == 2 && runner.startedWorkers[1].engine == "opencode",
                  "R40c a 5-hour limit switches at once");
        }
        {
            // An unknown reset switches at once.
            FakeJobRunner runner;
            BehaviorTree bt;
            startCard(bt, runner, "rg-r40d", threeCandidates, "R40d");
            bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, false, -1, "", "", 2000, "", "",
                             "rate limited", R"({"class":"rate_limited"})");
            bt.OnTimer(2100);
            Check(runner.startedWorkers.size() == 2 && runner.startedWorkers[1].engine == "opencode",
                  "R40d an unknown reset switches at once");
        }
        {
            // The fourth short limit in a row switches; the first three retried the same model.
            FakeJobRunner runner;
            BehaviorTree bt;
            startCard(bt, runner, "rg-r40e", threeCandidates, "R40e");
            const std::string shortLimit = resetClass(nowSec + 30);
            bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, false, -1, "", "", 2000, "", "", "rl", shortLimit);
            bt.OnTimer(62500);
            bt.OnJobFinished(runner.startedWorkers[1].proposedJobId, false, -1, "", "", 63000, "", "", "rl", shortLimit);
            bt.OnTimer(125500);
            bt.OnJobFinished(runner.startedWorkers[2].proposedJobId, false, -1, "", "", 126000, "", "", "rl", shortLimit);
            bt.OnTimer(188500);
            Check(runner.startedWorkers.size() == 4 && runner.startedWorkers[3].engine == "agy",
                  "R40e three short limits keep the model");
            bt.OnJobFinished(runner.startedWorkers[3].proposedJobId, false, -1, "", "", 189000, "", "", "rl", shortLimit);
            bt.OnTimer(189500);
            Check(runner.startedWorkers.size() == 5 && runner.startedWorkers[4].engine == "opencode",
                  "R40e the fourth short limit in a row switches engine");
        }
        {
            // No candidate left: the step stops and reports, and is not waited out.
            FakeJobRunner runner;
            BehaviorTree bt;
            startCard(bt, runner, "rg-r40f", oneCandidate, "R40f");
            bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, false, -1, "", "", 2000, "", "",
                             "rate limited", resetClass(nowSec + 18000));
            Check(bt.State() == "failed" && runner.startedWorkers.size() == 1,
                  "R40f with no candidate left the card fails without a retry, got " + bt.State());
            Check(bt.NodeDetail("impl_guard").find("stop and report") != std::string::npos,
                  "R40f the failure report says stop and report: " + bt.NodeDetail("impl_guard"));
        }
        {
            // No handler waits for the limit: a short reset must not keep the engine, or the step
            // would fail although a candidate is left.
            FakeJobRunner runner;
            BehaviorTree bt;
            std::string err;
            const nlohmann::json def = {{"id", "rg-r40h"},
                {"root", {{"type", "agent"}, {"id", "impl"}, {"summary", "impl"}, {"prompt", "p"},
                          {"timeoutSec", 60}, {"engines", threeCandidates},
                          {"switchEngineOn", {"rate_limited"}}}}};
            Check(bt.LoadDefinition(def.dump(), &catalog, err), "R40h load: " + err);
            bt.SetJobRunner(&runner);
            bt.Start(1000);
            bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, false, -1, "", "", 2000, "", "",
                             "rate limited", resetClass(nowSec + 30));
            bt.OnTimer(2100);
            Check(runner.startedWorkers.size() == 2 && runner.startedWorkers[1].engine == "opencode",
                  "R40h without a waiting handler a short reset switches engine, state " + bt.State());
        }
        {
            // A handler wait longer than the short limit was written by a user: it is kept.
            FakeJobRunner runner;
            BehaviorTree bt;
            std::string err;
            auto card = makeCardWithAgent("rg-r40i");
            card["root"]["child"]["children"][0]["engines"] = oneCandidate;
            for (auto& h : card["root"]["handlers"]) {
                if (h.value("class", nlohmann::json()) == "rate_limited") h["do"]["sec"] = 900;
            }
            Check(bt.LoadDefinition(card.dump(), &catalog, err), "R40i load: " + err);
            bt.SetJobRunner(&runner);
            bt.Start(1000);
            bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, false, -1, "", "", 2000, "", "",
                             "rate limited", resetClass(nowSec + 18000));
            Check(bt.State() == "running" && runner.startedWorkers.size() == 1,
                  "R40i a user's 900 s handler wait is kept, got " + bt.State());
        }
        {
            // An explicit wait node the user wrote keeps its length.
            FakeJobRunner runner;
            BehaviorTree bt;
            std::string err;
            const char* def = R"JSON({"id":"rg-r40g","root":{"type":"sequence","children":[
                {"type":"wait","id":"w","sec":600},
                {"type":"job","id":"after","summary":"after","command":"after","timeoutSec":60}
            ]}})JSON";
            Check(bt.LoadDefinition(def, &catalog, err), "R40g load: " + err);
            bt.SetJobRunner(&runner);
            bt.Start(1000);
            bt.OnTimer(600999);
            Check(runner.startedJobs.empty(), "R40g explicit 600 s wait still holds the job");
            bt.OnTimer(601000);
            Check(runner.startedJobs.size() == 1, "R40g explicit 600 s wait releases the job at its deadline");
        }
    }

    std::printf("%s (%d passed, %d failures)\n", g_failures ? "FAILED" : "ALL PASSED", g_passes, g_failures);
    return g_failures ? 1 : 0;
}
