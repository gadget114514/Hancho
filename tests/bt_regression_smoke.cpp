// Regression tests for the behavior tree's failure boundaries: retry (attempt budget, delay,
// reset on Retry), escalation answers (expect list, takeover), LLM proxy fallback (consult
// candidates, engine health), and state save/restore while a node is waiting on an LLM.

#include "behavior_tree_smoke_common.h"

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
    std::vector<std::pair<std::string, std::string>> supervisor;

    bool IsDown(const std::string& engine, const std::string& model) const override {
        return down.count(engine + "/" + model) > 0;
    }
    void MarkDown(const std::string& engine, const std::string& model, const std::string&,
                  const std::string&, int64_t) override {
        down.insert(engine + "/" + model);
    }
    std::vector<std::pair<std::string, std::string>> Candidates(const std::string& list) const override {
        if (list == "consult") return consult;
        if (list == "supervisor") return supervisor;
        return {};
    }
};

// prep job -> escalate(ask) with a proxy fallback. Used by the LLM-boundary tests.
std::string EscalateDef(const std::string& id, const std::string& extra = "") {
    return R"({"id":")" + id + R"(","root":{"type":"sequence","children":[)"
        R"({"type":"job","id":"prep","summary":"prep","command":"prep","timeoutSec":30},)"
        R"({"type":"escalate","id":"ask","question":"Ship?","expect":["approve","reject"],)"
        R"("timeoutSec":500,"fallback":{"afterSec":10}}]}})" + extra;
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
        Check(bt.State() == "waitingForLlm", "R4 waits at escalate");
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
        Check(bt.State() == "waitingForLlm" && bt.NodeState("ask") == "running" &&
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

    // R7. A failed consult candidate advances to the next one; when none remain, the gate fails.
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
        bt.OnTimer(11100);
        Check(runner.startedWorkers.size() == 1 && runner.startedWorkers[0].engine == "claude",
              "R7 first candidate launched");
        bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, false, 1, "", "boom", 11200);
        bt.OnTimer(12200);
        Check(runner.startedWorkers.size() == 2 && runner.startedWorkers[1].engine == "codex",
              "R7 failed candidate advances to codex");
        bt.OnJobFinished(runner.startedWorkers[1].proposedJobId, false, 1, "", "boom", 12300);
        Check(bt.State() == "failed" && bt.NodeState("ask") == "failed",
              "R7 last candidate failing fails the escalation");
    }

    // R8. When every consult candidate is down, the authored/default engine answers instead of
    // the gate launching a down proxy.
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
        Check(runner.startedWorkers.size() == 1 && runner.startedWorkers[0].engine == "agy" &&
              bt.State() == "waitingForLlm",
              "R8 all consult candidates down: default engine answers, no down proxy launched");
    }

    // R9. Retrying an exhausted escalation must start its proxy chain from the first candidate.
    {
        FakeHealth health;
        health.consult = {{"claude", "opus"}, {"codex", "gpt"}};
        FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(EscalateDef("rg-reesc"), &catalog, err), "R9 load: " + err);
        bt.SetJobRunner(&runner);
        bt.SetEngineHealth(&health);
        bt.Start(1000);
        bt.OnJobFinished("rg-reesc-prep-1", true, 0, "", "ok", 1100);
        bt.OnTimer(11100);
        bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, false, 1, "", "boom", 11200);
        bt.OnTimer(12200);
        bt.OnJobFinished(runner.startedWorkers[1].proposedJobId, false, 1, "", "boom", 12300);
        Check(bt.State() == "failed", "R9 chain exhausted");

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
        Check(restored.State() == "waitingForLlm" && restored.NodeState("ask") == "running",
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
        Check(!bt.Retry("", false, 2000, err) && !err.empty() && bt.State() == "waitingForLlm",
              "R11 retry refused while waitingForLlm: " + err);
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

    // R13. An escalate without a fallback uses the configured supervisor LLM list instead of
    // waiting for bt_resume, and a "stop" answer fails the tree.
    {
        wchar_t tmpBase[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmpBase);
        const std::wstring dir =
            std::wstring(tmpBase) + L"hancho-bt-auto-" + std::to_wstring(GetCurrentProcessId());
        CreateDirectoryW(dir.c_str(), nullptr);
        WriteFileAtomicWide(PathJoinWide(dir, L"config.json"),
                            R"({"escalate_fallback_after_sec":1,"escalate_fallback_list":"supervisor"})");
        const std::wstring prevOverride = GetDataDirectoryOverride();
        SetDataDirectoryOverride(dir);

        FakeHealth health;
        health.supervisor = {{"claude", "opus"}};

        auto run = [&](const std::string& id, const std::string& answer, bool expectSucceeded) {
            FakeJobRunner runner;
            BehaviorTree bt;
            std::string err;
            const std::string def = R"({"id":")" + id + R"(","root":{"type":"sequence","children":[)"
                R"({"type":"job","id":"prep","summary":"prep","command":"prep","timeoutSec":30},)"
                R"({"type":"escalate","id":"ask","question":"Ship?","expect":["continue","stop","takeover"],"timeoutSec":500}]}})";
            Check(bt.LoadDefinition(def, &catalog, err), "R13 load " + id + ": " + err);
            bt.SetJobRunner(&runner);
            bt.SetEngineHealth(&health);
            bt.Start(1000);
            bt.OnJobFinished(id + "-prep-1", true, 0, "", "ok", 1100);
            Check(bt.State() == "waitingForLlm", "R13 " + id + " waits at escalate");
            bt.OnTimer(2500);
            Check(runner.startedWorkers.size() == 1 &&
                      runner.startedWorkers[0].engine == "claude",
                  "R13 " + id + " launches the configured supervisor fallback");
            if (!runner.startedWorkers.empty()) {
                bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, true, 0, "", "",
                                 2600, R"({"answer":")" + answer + R"(","rationale":"ok"})", "");
            }
            Check(bt.State() == (expectSucceeded ? "succeeded" : "failed"),
                  "R13 " + id + " finishes " + (expectSucceeded ? "succeeded" : "failed"));
        };
        run("rg-auto-continue", "continue", true);
        run("rg-auto-stop", "stop", false);

        SetDataDirectoryOverride(prevOverride);
        DeleteFileW(PathJoinWide(dir, L"config.json").c_str());
        RemoveDirectoryW(dir.c_str());
    }

    // R14. fallback.list is validated at parse time, list-only fallback reloads without
    // requiring defaults.worker in catalog, and unattended trees fail if all fallback
    // candidates are down when fallback fires.
    {
        BehaviorTree btBadList;
        std::string err;
        const std::string badListDef =
            R"({"id":"rg-bad-list","root":{"type":"escalate","id":"ask","question":"Ship?","fallback":{"afterSec":10,"list":"unknown"}}})";
        Check(!btBadList.LoadDefinition(badListDef, &catalog, err) &&
                  err.find("fallback.list") != std::string::npos,
              "R14 rejects unknown fallback.list: " + err);

        class RejectAllCatalog : public FakeEngineCatalog {
        public:
            bool Knows(const std::string&, const std::string&, std::string& err) const override {
                err = "not approved";
                return false;
            }
        } emptyCatalog;
        BehaviorTree btReload;
        const std::string listOnlyDef =
            R"({"id":"rg-list-only","root":{"type":"escalate","id":"ask","question":"Ship?","fallback":{"afterSec":10,"list":"supervisor"}}})";
        Check(btReload.LoadDefinition(listOnlyDef, &emptyCatalog, err),
              "R14 list-only fallback loads without defaults.worker in catalog: " + err);

        FakeJobRunner runner;
        FakeHealth downHealth;
        downHealth.supervisor = {{"claude", "opus"}};
        downHealth.down.insert("claude/opus");
        downHealth.down.insert(catalog.DefaultEngine() + "/");
        BehaviorTree btUnattended;
        const std::string unattendedDef =
            R"({"id":"rg-unattended-down","vars":{"bt.unattended":"1"},"root":{"type":"escalate","id":"ask","question":"Ship?","fallback":{"afterSec":1,"list":"supervisor"},"timeoutSec":500}})";
        Check(btUnattended.LoadDefinition(unattendedDef, &catalog, err),
              "R14 load unattended fallback-down: " + err);
        btUnattended.SetJobRunner(&runner);
        btUnattended.SetEngineHealth(&downHealth);
        btUnattended.Start(1000);
        Check(btUnattended.State() == "waitingForLlm", "R14 unattended starts waiting for fallback");
        btUnattended.OnTimer(2500);
        Check(btUnattended.State() == "failed",
              "R14 unattended fails when all fallback candidates are down at deadline");
    }

    // R15. Negative/error-path regressions for escalate & fallback:
    //  - non-string fallback.list is rejected
    //  - escalate_fallback_after_sec=0 disables default fallback
    //  - bt.unattended=1 without fallback fails immediately (escalationUnattended),
    //    while responder="user" still waits for the user
    //  - "stop" inside otherwise fails the tree and records detail="stop" on nodeFinished
    {
        std::string err;
        BehaviorTree btNonStr;
        Check(!btNonStr.LoadDefinition(
                  R"({"id":"rg-nonstr-list","root":{"type":"escalate","id":"ask","question":"Q?","fallback":{"afterSec":10,"list":123}}})",
                  &catalog, err) &&
                  err.find("fallback.list") != std::string::npos,
              "R15 non-string fallback.list is rejected: " + err);

        wchar_t tmpBase[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmpBase);
        const std::wstring dir =
            std::wstring(tmpBase) + L"hancho-bt-neg-" + std::to_wstring(GetCurrentProcessId());
        CreateDirectoryW(dir.c_str(), nullptr);
        WriteFileAtomicWide(PathJoinWide(dir, L"config.json"),
                            R"({"escalate_fallback_after_sec":0,"escalate_fallback_list":"supervisor"})");
        const std::wstring prevOverride = GetDataDirectoryOverride();
        SetDataDirectoryOverride(dir);

        FakeJobRunner runner;
        FakeHealth health;
        health.supervisor = {{"claude", "opus"}};

        BehaviorTree btDisabled;
        Check(btDisabled.LoadDefinition(
                  R"({"id":"rg-fb-disabled","root":{"type":"escalate","id":"ask","question":"Q?","timeoutSec":500}})",
                  &catalog, err),
              "R15 load disabled-fallback: " + err);
        btDisabled.SetJobRunner(&runner);
        btDisabled.SetEngineHealth(&health);
        btDisabled.Start(1000);
        btDisabled.OnTimer(100000);
        Check(btDisabled.State() == "waitingForLlm" && runner.startedWorkers.empty(),
              "R15 escalate_fallback_after_sec=0 does not launch default fallback");

        BehaviorTree btUnattendedNoFb;
        Check(btUnattendedNoFb.LoadDefinition(
                  R"({"id":"rg-unatt-nofb","vars":{"bt.unattended":"1"},"root":{"type":"escalate","id":"ask","question":"Q?","timeoutSec":500}})",
                  &catalog, err),
              "R15 load unattended without fallback: " + err);
        btUnattendedNoFb.SetJobRunner(&runner);
        btUnattendedNoFb.SetEngineHealth(&health);
        btUnattendedNoFb.Start(1000);
        Check(btUnattendedNoFb.State() == "failed" &&
                  btUnattendedNoFb.NodeState("ask") == "failed",
              "R15 unattended without fallback fails immediately instead of waiting");

        BehaviorTree btUnattendedUser;
        Check(btUnattendedUser.LoadDefinition(
                  R"({"id":"rg-unatt-user","vars":{"bt.unattended":"1"},"root":{"type":"escalate","id":"ask","question":"Q?","responder":"user","timeoutSec":500}})",
                  &catalog, err),
              "R15 load unattended responder=user: " + err);
        btUnattendedUser.Start(1000);
        Check(btUnattendedUser.State() == "waitingForUser",
              "R15 unattended responder=user still waits for user");

        BehaviorTree btStopOtherwise;
        Check(btStopOtherwise.LoadDefinition(
                  R"({"id":"rg-stop-other","root":{"type":"catch","child":{"type":"fail","detail":"boom"},"handlers":[{"class":["rate_limited"],"do":{"type":"succeed"}}],"otherwise":{"type":"escalate","id":"ask","question":"Stop?","expect":["continue","stop"]}}})",
                  &catalog, err),
              "R15 load stop-inside-otherwise: " + err);
        btStopOtherwise.Start(1000);
        Check(btStopOtherwise.State() == "waitingForLlm", "R15 otherwise escalates");
        Check(btStopOtherwise.Resume("ask", "stop", "abort", {}, 1200, err),
              "R15 resume stop accepted: " + err);
        Check(btStopOtherwise.State() == "failed" && btStopOtherwise.NodeState("ask") == "failed",
              "R15 stop inside otherwise fails the tree");
        bool sawStopDetail = false;
        for (const auto& ev : btStopOtherwise.Events()) {
            if (ev.type == "nodeFinished" && ev.nodeKey.find("ask") != std::string::npos &&
                ev.state == "failed" && ev.detail == "stop") {
                sawStopDetail = true;
            }
        }
        Check(sawStopDetail, "R15 nodeFinished event carries detail=stop");

        SetDataDirectoryOverride(prevOverride);
        DeleteFileW(PathJoinWide(dir, L"config.json").c_str());
        RemoveDirectoryW(dir.c_str());
    }

    // R16 (2026-12-10 incident H1): "stop" must end the whole tree at once, must not be
    // turned back into waiting/success by retry or forceSuccess wrappers, and a late
    // answer must not finish an already finished tree a second time.
    {
        std::string err;
        auto countEvents = [](const BehaviorTree& tree, const std::string& type) {
            int n = 0;
            for (const auto& ev : tree.Events()) {
                if (ev.type == type) ++n;
            }
            return n;
        };

        BehaviorTree btRetryStop;
        Check(btRetryStop.LoadDefinition(
                  R"({"id":"rg-stop-retry","root":{"type":"retry","id":"r","max":3,"child":{"type":"escalate","id":"ask","question":"Q?","expect":["continue","stop"],"timeoutSec":500}}})",
                  &catalog, err),
              "R16 load stop-inside-retry: " + err);
        FakeJobRunner retryRunner;
        btRetryStop.SetJobRunner(&retryRunner);
        btRetryStop.Start(1000);
        Check(btRetryStop.State() == "waitingForLlm", "R16 escalate waits");
        Check(btRetryStop.Resume("ask", "stop", "abort", {}, 1200, err),
              "R16 resume stop accepted: " + err);
        Check(btRetryStop.State() == "failed",
              "R16 stop is not swallowed by the retry wrapper");
        Check(countEvents(btRetryStop, "btFailed") == 1,
              "R16 stop emits exactly one btFailed");
        Check(!btRetryStop.Resume("ask", "stop", "abort again", {}, 1300, err),
              "R16 a finished tree rejects a late answer: " + err);
        btRetryStop.OnTimer(600000);
        Check(countEvents(btRetryStop, "btFailed") == 1 &&
                  btRetryStop.State() == "failed",
              "R16 a late timer does not finish the tree twice");

        BehaviorTree btParallelStop;
        Check(btParallelStop.LoadDefinition(
                  R"({"id":"rg-stop-parallel","root":{"type":"parallel","children":[)"
                  R"({"type":"job","id":"work","summary":"work","command":"work","timeoutSec":900},)"
                  R"({"type":"forceSuccess","id":"fs","child":{"type":"escalate","id":"ask","question":"Q?","expect":["continue","stop"],"timeoutSec":500}}]}})",
                  &catalog, err),
              "R16 load stop-inside-forceSuccess: " + err);
        FakeJobRunner parallelRunner;
        btParallelStop.SetJobRunner(&parallelRunner);
        btParallelStop.Start(1000);
        Check(parallelRunner.startedJobs.size() == 1, "R16 the parallel sibling job starts");
        const std::string workJob = parallelRunner.startedJobs.empty()
            ? std::string()
            : parallelRunner.startedJobs.back().proposedJobId;
        Check(btParallelStop.State() == "waitingForLlm", "R16 parallel waits at the escalate");
        Check(btParallelStop.Resume("ask", "stop", "abort", {}, 1200, err),
              "R16 resume stop on the forceSuccess-wrapped escalate: " + err);
        Check(btParallelStop.State() == "failed",
              "R16 stop fails the tree instead of being forced to success");
        Check(!workJob.empty() && parallelRunner.WasCancelled(workJob),
              "R16 stop cancels the remaining sibling job");
        Check(countEvents(btParallelStop, "btFailed") == 1,
              "R16 the parallel stop emits exactly one btFailed");
    }

    std::printf("%s (%d passed, %d failures)\n", g_failures ? "FAILED" : "ALL PASSED", g_passes, g_failures);
    return g_failures ? 1 : 0;
}
