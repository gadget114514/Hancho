#include "../framework/test_registry.h"
#include "../behavior_tree_smoke_common.h"

#include <set>
#include <string>

using namespace bt_test;
using namespace pc;

namespace {

class BoundaryHealth : public IBtEngineHealth {
public:
    std::set<std::string> down;
    int64_t nextProbeAt = 0;

    bool IsDown(const std::string& engine, const std::string& model) const override {
        return down.count(engine + "/" + model) != 0;
    }
    void MarkDown(const std::string& engine, const std::string& model, const std::string&,
                  const std::string&, int64_t) override {
        down.insert(engine + "/" + model);
    }
    void MarkHealthy(const std::string& engine, const std::string& model,
                     const std::string&, int64_t) override {
        down.erase(engine + "/" + model);
    }
    int64_t NextProbeAtMs(const std::string&, const std::string&) const override {
        return nextProbeAt;
    }
    bool IsDownWorthy(const std::string& cls) const override {
        return cls == "startup_hang" || cls == "probe_failed";
    }
};

const char* const kDiagnostics = R"JSON({"class":"startup_hang","summary":"No events from worker.",)JSON"
    R"JSON("suggestedAction":"retry_with_change",)JSON"
    R"JSON("likelyCauses":[{"id":"no_model"}],)JSON"
    R"JSON("nextSteps":[{"text":"do not take over"}],)JSON"
    R"JSON("supervisorNote":"ask the operator"})JSON";

} // namespace

HANCHO_TEST("bt.worker.max_attempts", [](htest::TestContext& ctx) {
    FakeEngineCatalog catalog;
    const char* def = R"JSON({"id":"rgw-attempts","root":{"type":"worker","id":"impl",)JSON"
        R"JSON("prompt":"do work","summary":"s","timeoutSec":60,)JSON"
        R"JSON("engine":"agy","model":"m","maxAttempts":3}})JSON";
    FakeJobRunner runner;
    BehaviorTree bt;
    std::string err;
    const bool loaded = bt.LoadDefinition(def, &catalog, err);
    HT_CHECK(ctx, loaded, std::string("load: ") + err);
    bt.SetJobRunner(&runner);
    bt.Start(1000);
    HT_CHECK(ctx, runner.startedWorkers.size() == 1, "worker launched");
    if (!runner.startedWorkers.empty()) {
        HT_CHECK_D(ctx, runner.startedWorkers[0].maxAttempts == 3,
                   "BT maxAttempts reaches the LLM worker job spec",
                   "got " + std::to_string(runner.startedWorkers[0].maxAttempts));
    }
});

HANCHO_TEST("bt.retry.spent_budget", [](htest::TestContext& ctx) {
    FakeEngineCatalog catalog;
    const char* def = R"JSON({"id":"rgw-budget","root":{"type":"retry","id":"r","max":2,)JSON"
        R"JSON("child":{"type":"job","id":"flaky","summary":"f","command":"f",)JSON"
        R"JSON("timeoutSec":60}}})JSON";
    FakeJobRunner runner;
    BehaviorTree bt;
    std::string err;
    const bool loaded = bt.LoadDefinition(def, &catalog, err);
    HT_CHECK(ctx, loaded, std::string("load: ") + err);
    bt.SetJobRunner(&runner);
    bt.Start(1000);
    bt.OnJobFinished("rgw-budget-flaky-1", false, 1, "", "", 1100);
    bt.OnJobFinished("rgw-budget-flaky-2", false, 1, "", "", 1200);
    HT_CHECK(ctx, bt.State() == "failed" && runner.startedJobs.size() == 2,
             "retry exhausted after max=2 attempts");
    HT_CHECK(ctx, !bt.Retry("", false, 5000, err) && !err.empty(),
             std::string("spent retry without reset refused: ") + err);
    HT_CHECK(ctx, runner.startedJobs.size() == 2,
             "refused retry launches no attempt past max");
    HT_CHECK(ctx, bt.Retry("", true, 5000, err) && runner.startedJobs.size() == 3,
             std::string("retry with resetCounters starts a fresh attempt: ") + err);
});

HANCHO_TEST("bt.escalate.diagnostics_in_packet", [](htest::TestContext& ctx) {
    FakeEngineCatalog catalog;
    const char* def = R"JSON({"id":"rgw-esc-diag","root":{"type":"fallback","children":[)JSON"
        R"JSON({"type":"job","id":"impl","summary":"s","command":"c","timeoutSec":60},)JSON"
        R"JSON({"type":"escalate","id":"gate","question":"What now?",)JSON"
        R"JSON("include":{"logs":["impl"]}}]}})JSON";
    FakeJobRunner runner;
    BehaviorTree bt;
    std::string err;
    const bool loaded = bt.LoadDefinition(def, &catalog, err);
    HT_CHECK(ctx, loaded, std::string("load: ") + err);
    bt.SetJobRunner(&runner);
    bt.Start(1000);
    bt.OnJobFinished("rgw-esc-diag-impl-1", false, -1, "", "", 1100, "", "", "timedOut",
                     kDiagnostics);
    const std::string pkt = bt.GetEscalationPacketJson("gate");
    HT_CHECK(ctx, pkt.find("\"diagnostics\"") != std::string::npos,
             "escalation packet has include.diagnostics");
    HT_CHECK(ctx, pkt.find("startup_hang") != std::string::npos &&
                  pkt.find("no_model") != std::string::npos &&
                  pkt.find("retry_with_change") != std::string::npos,
             "packet carries failure class, cause and suggested action for the LLM");
    HT_CHECK(ctx, bt.GetEscalationPacketMarkdown("gate").find("Included Failure Diagnostics") !=
                      std::string::npos,
             "markdown packet has the failure diagnostics section");
});

HANCHO_TEST("bt.escalate.takeover_persisted", [](htest::TestContext& ctx) {
    FakeEngineCatalog catalog;
    const char* def = R"JSON({"id":"rgw-takeover","root":{"type":"sequence","children":[)JSON"
        R"JSON({"type":"job","id":"prep","summary":"prep","command":"p","timeoutSec":30},)JSON"
        R"JSON({"type":"escalate","id":"ask","question":"Ship?","expect":["approve","reject"],)JSON"
        R"JSON("timeoutSec":500}]}})JSON";
    FakeJobRunner runner;
    BehaviorTree bt;
    std::string err;
    const bool loaded = bt.LoadDefinition(def, &catalog, err);
    HT_CHECK(ctx, loaded, std::string("load: ") + err);
    bt.SetJobRunner(&runner);
    bt.Start(1000);
    bt.OnJobFinished("rgw-takeover-prep-1", true, 0, "", "ok", 1100);
    HT_CHECK(ctx, bt.State() == "waitForLLM(SV)", "tree waits at the escalation gate");
    HT_CHECK(ctx, bt.Resume("ask", "takeover", "operator handles it", {}, 2000, err),
             std::string("takeover accepted outside expect: ") + err);
    const std::string state = bt.ToStateJson();
    HT_CHECK(ctx, bt.GetVar("ask.answer") == "takeover", "answer variable is takeover");
    HT_CHECK(ctx, state.find("\"takenOver\"") != std::string::npos &&
                  state.find("mcp") != std::string::npos,
             "takeover is persisted in the saved state");
});

HANCHO_TEST("bt.engine.down_hold_recovery", [](htest::TestContext& ctx) {
    FakeEngineCatalog catalog;
    const char* def = R"JSON({"id":"rgw-hold","root":{"type":"worker","id":"impl",)JSON"
        R"JSON("prompt":"do work","summary":"held","timeoutSec":60,)JSON"
        R"JSON("engine":"opencode","model":"m1"}})JSON";
    BoundaryHealth health;
    health.down.insert("opencode/m1");
    health.nextProbeAt = 2500;
    FakeJobRunner runner;
    BehaviorTree bt;
    std::string err;
    const bool loaded = bt.LoadDefinition(def, &catalog, err);
    HT_CHECK(ctx, loaded, std::string("load: ") + err);
    bt.SetJobRunner(&runner);
    bt.SetEngineHealth(&health);
    bt.Start(1000);
    HT_CHECK(ctx, runner.startedWorkers.empty() && bt.State() == "running",
             "down LLM engine holds the worker instead of failing it");
    bool sawHold = false;
    for (const auto& ev : bt.Events()) {
        if (ev.type == "nodeHeldForEngine") sawHold = true;
    }
    HT_CHECK(ctx, sawHold, "nodeHeldForEngine event emitted");
    bt.OnTimer(2400);
    HT_CHECK(ctx, runner.startedWorkers.empty(), "worker stays held before nextProbeAt");
    health.down.clear();
    bt.OnTimer(2600);
    bool sawRecovered = false;
    for (const auto& ev : bt.Events()) {
        if (ev.type == "engineRecovered") sawRecovered = true;
    }
    HT_CHECK(ctx, sawRecovered, "engineRecovered event emitted after recovery");
    bt.Tick(2700);
    HT_CHECK(ctx, runner.startedWorkers.size() == 1 &&
                  runner.startedWorkers[0].engine == "opencode",
             "held LLM worker starts after the engine recovers");
});

HANCHO_TEST("bt.engine.down_hold_capped_and_cancel_retry", [](htest::TestContext& ctx) {
    FakeEngineCatalog catalog;
    const char* def = R"JSON({"id":"rgw-cap","root":{"type":"fallback","id":"gate","children":[)JSON"
        R"JSON({"type":"worker","id":"impl","prompt":"do work","summary":"held","timeoutSec":60,)JSON"
        R"JSON("engine":"opencode","model":"m1"},)JSON"
        R"JSON({"type":"escalate","id":"esc","question":"ask","expect":["continue","stop"]}]}})JSON";
    BoundaryHealth health;
    health.down.insert("opencode/m1");
    health.nextProbeAt = 500000;
    FakeJobRunner runner;
    BehaviorTree bt;
    std::string err;
    HT_CHECK(ctx, bt.LoadDefinition(def, &catalog, err), std::string("load: ") + err);
    bt.SetJobRunner(&runner);
    bt.SetEngineHealth(&health);
    bt.Start(1000);
    HT_CHECK(ctx, bt.NextWakeMs() == 3000, "engineWaitUntilMs is capped at now + 2s");

    bt.Cancel(2000);
    HT_CHECK(ctx, bt.NextWakeMs() == 0, "NextWakeMs is 0 after cancel");
    HT_CHECK(ctx, bt.ToStateJson().find("\"waitingForEngine\":true") == std::string::npos,
             "CancelSubtreeJobs clears waitingForEngine");

    health.down.clear();
    HT_CHECK(ctx, bt.Retry("impl", true, 3000, err), std::string("retry: ") + err);
    HT_CHECK(ctx, runner.startedWorkers.size() == 1 && runner.startedWorkers[0].nodeId == "impl",
             "retry from held worker starts impl instead of jumping to escalate");
});

HANCHO_TEST("bt.restart.definition_preserves_initial_vars", [](htest::TestContext& ctx) {
    FakeEngineCatalog catalog;
    const char* def = R"JSON({"id":"rgw-def-vars","vars":{"target":"alpha","mode":"fast"},)JSON"
        R"JSON("root":{"type":"worker","id":"impl","summary":"build ${target}",)JSON"
        R"JSON("prompt":"build ${target} (${mode})","timeoutSec":60,"engine":"agy","model":"m"}})JSON";
    FakeJobRunner runner;
    BehaviorTree bt;
    std::string err;
    HT_CHECK(ctx, bt.LoadDefinition(def, &catalog, err), std::string("load: ") + err);
    bt.SetJobRunner(&runner);
    bt.Start(1000);
    HT_CHECK(ctx, runner.startedWorkers.size() == 1 &&
                  runner.startedWorkers[0].prompt == "build alpha (fast)",
             "initial run expands top-level initial vars");
    bt.OnJobFinished("rgw-def-vars-impl-1", true, 0, "impl.log", "done",
                     1100, "worker-output", "");
    HT_CHECK(ctx, bt.State() == "succeeded", "tree completes cleanly");
    HT_CHECK(ctx, bt.GetVar("impl.result") == "worker-output", "runtime var recorded");

    const std::string defDirect = bt.DefinitionJson();
    HT_CHECK(ctx, defDirect.find("\"target\"") != std::string::npos &&
                  defDirect.find("\"alpha\"") != std::string::npos &&
                  defDirect.find("\"mode\"") != std::string::npos &&
                  defDirect.find("\"fast\"") != std::string::npos,
             "DefinitionJson preserves initial vars after execution");
    HT_CHECK(ctx, defDirect.find("\"impl.result\"") == std::string::npos &&
                  defDirect.find("\"initialVars\"") == std::string::npos &&
                  defDirect.find("\"state\"") == std::string::npos,
             "DefinitionJson strips runtime vars and state fields");

    const std::string stateJson = bt.ToStateJson();
    BehaviorTree reloaded;
    HT_CHECK(ctx, reloaded.LoadFromStateJson(stateJson, &catalog, 2000, err),
             std::string("reload state: ") + err);
    const std::string defAfterReload = reloaded.DefinitionJson();
    HT_CHECK(ctx, defAfterReload.find("\"target\"") != std::string::npos &&
                  defAfterReload.find("\"alpha\"") != std::string::npos &&
                  defAfterReload.find("\"impl.result\"") == std::string::npos,
             "DefinitionJson preserves initial vars after state reload");

    FakeJobRunner restartRunner;
    BehaviorTree restarted;
    HT_CHECK(ctx, restarted.LoadDefinition(defAfterReload, &catalog, err),
             std::string("load restarted definition: ") + err);
    restarted.SetJobRunner(&restartRunner);
    restarted.Start(3000);
    HT_CHECK(ctx, restarted.State() == "running" &&
                  restartRunner.startedWorkers.size() == 1 &&
                  restartRunner.startedWorkers[0].prompt == "build alpha (fast)",
             "restarted tree from DefinitionJson expands preserved initial vars");
    HT_CHECK(ctx, restarted.GetVar("target") == "alpha" &&
                  restarted.GetVar("impl.result").empty(),
             "restarted tree has initial vars without stale runtime vars");
});

HANCHO_TEST("bt.structure.append_insert_replace", [](htest::TestContext& ctx) {
    FakeEngineCatalog catalog;
    const char* def = R"JSON({"id":"bt-struct-edit","root":{"type":"sequence","id":"seq","children":[
        {"type":"exec","id":"s1","summary":"s1","command":"echo 1","timeoutSec":10},
        {"type":"exec","id":"s2","summary":"s2","command":"echo 2","timeoutSec":10}
    ]}})JSON";
    BehaviorTree bt;
    std::string err;
    HT_CHECK(ctx, bt.LoadDefinition(def, &catalog, err), std::string("load: ") + err);

    HT_CHECK(ctx, bt.AppendNode("", R"JSON({"type":"exec","id":"s3","summary":"s3","command":"echo 3","timeoutSec":10})JSON",
                                1001, err),
             std::string("append: ") + err);
    HT_CHECK(ctx, bt.InsertNodeAfter("s1", R"JSON({"type":"exec","id":"s1b","summary":"s1b","command":"echo 1b","timeoutSec":10})JSON",
                                     1002, err),
             std::string("insert: ") + err);
    HT_CHECK(ctx, bt.ReplaceNode("s2", R"JSON({"type":"worker","id":"s2","summary":"check","prompt":"check","timeoutSec":30,"engine":"agy","model":"m"})JSON",
                                 1003, err),
             std::string("replace: ") + err);

    const std::string defAfter = bt.DefinitionJson();
    const size_t p1 = defAfter.find("\"s1\"");
    const size_t p1b = defAfter.find("\"s1b\"");
    const size_t p2 = defAfter.find("\"s2\"");
    const size_t p3 = defAfter.find("\"s3\"");
    HT_CHECK(ctx, p1 != std::string::npos && p1b != std::string::npos &&
                  p2 != std::string::npos && p3 != std::string::npos &&
                  p1 < p1b && p1b < p2 && p2 < p3,
             "DefinitionJson reflects order s1 -> s1b -> s2 -> s3");
    HT_CHECK(ctx, defAfter.find("\"worker\"") != std::string::npos,
             "ReplaceNode updated node type to worker");

    // Duplicate id rejected
    HT_CHECK(ctx, !bt.AppendNode("seq", R"JSON({"type":"exec","id":"s1","summary":"dup","command":"echo dup","timeoutSec":10})JSON",
                                 1004, err),
             "AppendNode rejects duplicate node id");

    HT_CHECK(ctx, bt.PruneNode("s1b", 1005, err), std::string("prune node: ") + err);
    const std::string defAfterRm = bt.DefinitionJson();
    HT_CHECK(ctx, defAfterRm.find("\"s1b\"") == std::string::npos &&
                  defAfterRm.find("\"s1\"") != std::string::npos &&
                  defAfterRm.find("\"s2\"") != std::string::npos &&
                  defAfterRm.find("\"s3\"") != std::string::npos,
             "PruneNode removes s1b while preserving siblings");
});
