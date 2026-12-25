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

    std::printf("%s (%d passed, %d failures)\n", g_failures ? "FAILED" : "ALL PASSED", g_passes, g_failures);
    return g_failures ? 1 : 0;
}
