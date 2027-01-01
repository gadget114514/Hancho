// Headless integration smoke test for BtManager + TaskQueueManager + ProcessManager (Part 1).

#include "bt_integration_smoke_common.h"
#include "bt_templates.h"
#include "behavior_tree_smoke_common.h"
#include "bt_stall.h"
#include "triage_text.h"
#include "triage_manager.h"
#include <chrono>
#include <fstream>
#include <functional>
#include <thread>

using namespace bt_int_test;

// Stall check (doc/bt-spec.md, "stalled"): the decision, the once-per-stop tracker, and the tree
// side that delivers the stalled failure. The decision and tracker take the time as an argument,
// so no test waits.
namespace stall_checks {

TaskQueueStallJob Job(const std::string& id, const std::string& state) {
    TaskQueueStallJob j;
    j.found = true;
    j.id = id;
    j.state = state;
    j.taskqueue = "q";
    j.updatedAt = "2026-12-25T10:00:00";
    return j;
}

// A dependency that exists (found) and is or is not satisfied yet.
TaskQueueStallDep Dep(const std::string& id, bool satisfied) {
    TaskQueueStallDep d;
    d.id = id;
    d.found = true;
    d.satisfied = satisfied;
    return d;
}

BtStallTree Tree(const std::string& id, const std::vector<std::string>& jobIds) {
    BtStallTree t;
    t.id = id;
    t.state = "running";
    t.queueName = "q";
    t.queue.found = true;
    t.jobIds = jobIds;
    return t;
}

void ExpectKind(const BtStallVerdict& v, BtProgressKind kind, const std::string& label) {
    Check(v.kind == kind, label + " (reason: " + v.reason + ")");
}

void RunDecisionChecks() {
    using M = std::map<std::string, TaskQueueStallJob>;
    const int64_t now = 100000;

    {
        M jobs = {{"j1", Job("j1", "running")}};
        ExpectKind(ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now), BtProgressKind::Progressing,
                   "stall decision: a running job is progressing");
    }
    {
        BtStallTree t = Tree("bt1", {});
        t.nextWakeMs = now + 5000;
        ExpectKind(ClassifyBtProgress(t, {}, now), BtProgressKind::Progressing,
                   "stall decision: a timer in the future is progressing");
        t.nextWakeMs = now - 1;
        ExpectKind(ClassifyBtProgress(t, {}, now), BtProgressKind::Stuck,
                   "stall decision: a timer already past is not progress");
    }
    {
        BtStallTree t = Tree("bt1", {"j1"});
        t.waitingForEngine = true;
        M jobs = {{"j1", Job("j1", "pending")}};
        jobs["j1"].holdReason = "engine down: agy/m1";
        ExpectKind(ClassifyBtProgress(t, jobs, now), BtProgressKind::Progressing,
                   "stall decision: a job held by an engine is progressing");
    }
    {
        M jobs = {{"j1", Job("j1", "pending")}, {"d1", Job("d1", "running")}};
        jobs["j1"].dependsOn = {Dep("d1", false)};
        ExpectKind(ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now), BtProgressKind::Waiting,
                   "stall decision: waits for a dependency that is running");
    }
    {
        M jobs = {{"j1", Job("j1", "pending")}, {"h1", Job("h1", "running")}};
        jobs["j1"].blockedBy = "h1";
        ExpectKind(ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now), BtProgressKind::Waiting,
                   "stall decision: waits for a lock held by a running job");
    }
    {
        M jobs = {{"j1", Job("j1", "pending")}, {"x9", Job("x9", "running")}};
        jobs["j1"].waitsForJobId = "x9";
        jobs["j1"].waitCause = "queue q is full (concurrency 1)";
        ExpectKind(ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now), BtProgressKind::Waiting,
                   "stall decision: waits for capacity held by a running job");
    }
    {
        // Behind an earlier waiter that is itself waiting for a running job: the chain is waiting.
        M jobs = {{"j1", Job("j1", "pending")}, {"w1", Job("w1", "pending")}, {"r1", Job("r1", "running")}};
        jobs["j1"].waitsForJobId = "w1";
        jobs["j1"].waitCause = "resource res1 is wanted by earlier waiting job w1";
        jobs["w1"].waitsForJobId = "r1";
        jobs["w1"].waitCause = "resource res1 is held by running job r1";
        const BtStallVerdict v = ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now);
        ExpectKind(v, BtProgressKind::Waiting, "stall decision: a job behind a waiter follows the chain");
        Check(v.reason.find("w1") != std::string::npos, "stall decision: the waiter is named in the reason");
    }
    {
        // Behind a waiter that is stuck: the waiter's stuck verdict is the first cause.
        M jobs = {{"j1", Job("j1", "pending")}, {"w1", Job("w1", "pending")}};
        jobs["j1"].waitsForJobId = "w1";
        ExpectKind(ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now), BtProgressKind::Stuck,
                   "stall decision: a job behind a stuck waiter is stuck");
    }
    {
        // The scheduler's retry is judged from the flag the queue computed on its own clock, never
        // from a timestamp the classifier would compare with epoch ms.
        M jobs = {{"j1", Job("j1", "pending")}};
        jobs["j1"].retryScheduled = true;
        ExpectKind(ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now), BtProgressKind::Progressing,
                   "stall decision: a job with a retry scheduled is progressing");
        jobs["j1"].retryScheduled = false;
        ExpectKind(ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now), BtProgressKind::Stuck,
                   "stall decision: a job with no retry scheduled is not judged by its clock");
    }
    {
        // A paused queue of the tree explains a job that does not run, even when the job looks stuck.
        M jobs = {{"j1", Job("j1", "pending")}};
        BtStallTree t = Tree("bt1", {"j1"});
        t.queue.found = true;
        t.queue.paused = true;
        t.queue.pausedBy = "user";
        t.queue.pausedAtMs = 1000;
        const BtStallVerdict v = ClassifyBtProgress(t, jobs, now);
        ExpectKind(v, BtProgressKind::StoppedOnPurpose, "stall decision: a paused queue is never stuck");
        Check(v.stoppedBy == "user" && v.stoppedSinceMs == 1000, "stall decision: a paused queue names who and since when");
    }
    {
        M jobs = {{"j1", Job("j1", "pending")}, {"d1", Job("d1", "pending")}};
        jobs["d1"].queue.found = true;
        jobs["d1"].queue.paused = true;
        jobs["d1"].queue.pausedBy = "user";
        jobs["d1"].queue.pausedAtMs = 1000;
        jobs["j1"].dependsOn = {Dep("d1", false)};
        const BtStallVerdict v = ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now);
        ExpectKind(v, BtProgressKind::StoppedOnPurpose,
                   "stall decision: a dependency in a paused queue stops the chain (first cause)");
        Check(v.stoppedBy == "user" && v.stoppedSinceMs == 1000,
              "stall decision: the stop names who and since when");
    }
    {
        M jobs = {{"j1", Job("j1", "pending")}};
        jobs["j1"].queue.found = true;
        jobs["j1"].queue.paused = true;
        jobs["j1"].queue.pausedBy = "bt:bt1";
        jobs["j1"].queue.pausedAtMs = 2000;
        const BtStallVerdict v = ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now);
        ExpectKind(v, BtProgressKind::StoppedOnPurpose, "stall decision: a paused queue stops its job");
        Check(v.stoppedBy == "bt:bt1", "stall decision: a bt pause is named as bt:<id>");
    }
    {
        M jobs = {{"j1", Job("j1", "pending")}};
        jobs["j1"].jobPaused = true;
        ExpectKind(ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now), BtProgressKind::StoppedOnPurpose,
                   "stall decision: a paused job is stopped on purpose");
    }
    {
        BtStallTree t = Tree("bt1", {});
        t.state = "paused";
        t.updatedAt = "2026-12-25T10:00:00";
        ExpectKind(ClassifyBtProgress(t, {}, now), BtProgressKind::StoppedOnPurpose,
                   "stall decision: a paused tree is stopped on purpose");
    }
    {
        BtStallTree t = Tree("bt1", {});
        t.queue.paused = true;
        t.queue.pausedBy = "bt:bt1";
        ExpectKind(ClassifyBtProgress(t, {}, now), BtProgressKind::StoppedOnPurpose,
                   "stall decision: a running tree with no job in a paused queue is stopped");
    }
    {
        M jobs = {{"j1", Job("j1", "pending")}};
        const BtStallVerdict v = ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now);
        ExpectKind(v, BtProgressKind::Stuck, "stall decision: a pending job with no reason is stuck");
        Check(v.jobId == "j1", "stall decision: the stuck job is the tree's own job");
    }
    {
        M jobs = {{"j1", Job("j1", "pending")}, {"d1", Job("d1", "failed")}};
        jobs["j1"].dependsOn = {Dep("d1", false)};
        const BtStallVerdict v = ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now);
        ExpectKind(v, BtProgressKind::Stuck, "stall decision: a failed dependency leaves the job stuck");
        Check(v.reason.find("failed") != std::string::npos && v.jobId == "j1",
              "stall decision: the first cause (failed dependency) is reported for the tree's job");
    }
    {
        M jobs = {{"j1", Job("j1", "pending")}, {"d1", Job("d1", "pending")}};
        jobs["j1"].dependsOn = {Dep("d1", false)};
        ExpectKind(ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now), BtProgressKind::Stuck,
                   "stall decision: a dependency that is itself stuck makes the chain stuck");
    }
    {
        // Diamond: A waits for B and C, both wait for running D. Shared D is not a loop.
        M jobs = {{"a", Job("a", "pending")}, {"b", Job("b", "pending")},
                  {"c", Job("c", "pending")}, {"d", Job("d", "running")}};
        jobs["a"].dependsOn = {Dep("b", false), Dep("c", false)};
        jobs["b"].dependsOn = {Dep("d", false)};
        jobs["c"].dependsOn = {Dep("d", false)};
        ExpectKind(ClassifyBtProgress(Tree("bt1", {"a"}), jobs, now), BtProgressKind::Waiting,
                   "stall decision: a shared dependency is not a loop");
    }
    {
        BtStallTree t = Tree("bt1", {"gone"});
        const BtStallVerdict v = ClassifyBtProgress(t, {}, now);
        ExpectKind(v, BtProgressKind::Stuck, "stall decision: a job missing from its queue is stuck");
        Check(v.jobId == "gone", "stall decision: the missing job is the one to fail");
    }
    {
        M jobs = {{"j1", Job("j1", "pending")}};
        jobs["j1"].retryScheduled = true;
        ExpectKind(ClassifyBtProgress(Tree("bt1", {"j1"}), jobs, now), BtProgressKind::Progressing,
                   "stall decision: a job scheduled to retry later is progressing");
    }
    {
        ExpectKind(ClassifyBtProgress(Tree("bt1", {}), {}, now), BtProgressKind::Stuck,
                   "stall decision: a running tree with no job, timer or engine wait is stuck");
    }
}

void RunTrackerChecks() {
    // The timer observes a stuck tree every second. Stuck from 1000 ms: not handled at 59 s,
    // handled once at 60 s, not again at 120 s.
    BtStallTracker t;
    const BtStallVerdict stuck = [] {
        BtStallVerdict v;
        v.kind = BtProgressKind::Stuck;
        v.reason = "x";
        return v;
    }();
    // Observes `v` every 1 s over [from, to]; returns how many times it was handled, and the time.
    auto observeEverySecond = [](BtStallTracker& tr, const std::string& id, const BtStallVerdict& v,
                                 int64_t from, int64_t to, int64_t& handledAt) {
        int count = 0;
        for (int64_t ms = from; ms <= to; ms += 1000) {
            if (tr.Observe(id, v, ms)) {
                ++count;
                handledAt = ms;
            }
        }
        return count;
    };
    int64_t handledAt = -1;
    Check(observeEverySecond(t, "bt1", stuck, 1000, 59000, handledAt) == 0,
          "stall tracker: stuck is not handled before 60 s (not at 59 s)");
    Check(t.FirstSeenMs("bt1") == 1000, "stall tracker: keeps the time when the stop was first seen");
    Check(observeEverySecond(t, "bt1", stuck, 60000, 120000, handledAt) == 1 && handledAt == 61000,
          "stall tracker: stuck is handled once, at 60 s after the first sight, and not again at 120 s");

    // Work moves again: the escalation closes; a new stop starts a new 60 s.
    BtStallVerdict progressing;
    progressing.kind = BtProgressKind::Progressing;
    Check(!t.Observe("bt1", progressing, 130000), "stall tracker: progress is never handled");
    Check(!t.Handled("bt1") && t.FirstSeenMs("bt1") == 0, "stall tracker: progress closes the stop");
    Check(observeEverySecond(t, "bt1", stuck, 131000, 190000, handledAt) == 0,
          "stall tracker: a new stop is not handled before 60 s");
    Check(observeEverySecond(t, "bt1", stuck, 191000, 191000, handledAt) == 1,
          "stall tracker: a new stop is handled at 60 s");

    // A stop changes its reason: the wait starts again.
    BtStallTracker changed;
    BtStallVerdict other = stuck;
    other.reason = "y";
    Check(observeEverySecond(changed, "bt1", stuck, 0, 50000, handledAt) == 0, "stall tracker: reason x, not yet");
    Check(observeEverySecond(changed, "bt1", other, 51000, 110000, handledAt) == 0 &&
              observeEverySecond(changed, "bt1", other, 111000, 111000, handledAt) == 1,
          "stall tracker: a changed stuck reason starts the 60 s again");

    // A stuck job id that changes starts the wait again too.
    BtStallTracker jobChanged;
    BtStallVerdict jobA = stuck;
    jobA.jobId = "a";
    BtStallVerdict jobB = stuck;
    jobB.jobId = "b";
    Check(observeEverySecond(jobChanged, "bt1", jobA, 0, 50000, handledAt) == 0 &&
              observeEverySecond(jobChanged, "bt1", jobB, 51000, 110000, handledAt) == 0,
          "stall tracker: a different stuck job starts the 60 s again");

    // The computer slept (no observation for more than 10 s): the 60 s start again.
    BtStallTracker slept;
    Check(observeEverySecond(slept, "bt1", stuck, 0, 30000, handledAt) == 0, "stall tracker: before the sleep");
    Check(observeEverySecond(slept, "bt1", stuck, 90000, 149000, handledAt) == 0,
          "stall tracker: after a sleep the 60 s start again (not at 90 s or 149 s)");
    Check(observeEverySecond(slept, "bt1", stuck, 150000, 150000, handledAt) == 1,
          "stall tracker: after a sleep the stop is handled 60 s after the wake");

    // A purposely stopped tree never escalates.
    BtStallTracker paused;
    BtStallVerdict stopped;
    stopped.kind = BtProgressKind::StoppedOnPurpose;
    stopped.stoppedBy = "user";
    bool anyHandled = false;
    for (int64_t ms : {0LL, 60000LL, 600000LL, 3600000LL}) {
        anyHandled = anyHandled || paused.Observe("bt2", stopped, ms);
    }
    Check(!anyHandled, "stall tracker: a stop on purpose never escalates");

    // A queue paused on purpose: the decision reads it as stopped, so it never escalates, even
    // after many minutes, and whether the pause came from bt pause or from a person.
    BtStallTracker pausedQueue;
    std::map<std::string, TaskQueueStallJob> pausedJobs = {{"j1", Job("j1", "pending")}};
    pausedJobs["j1"].queue.found = true;
    pausedJobs["j1"].queue.paused = true;
    pausedJobs["j1"].queue.pausedBy = "user";
    pausedJobs["j1"].queue.pausedAtMs = 1000;
    const BtStallVerdict pausedVerdict = ClassifyBtProgress(Tree("bt4", {"j1"}), pausedJobs, 1000);
    bool pausedHandled = false;
    for (int64_t ms : {1000LL, 61000LL, 600000LL, 3600000LL}) {
        pausedHandled = pausedHandled || pausedQueue.Observe("bt4", pausedVerdict, ms);
    }
    Check(pausedVerdict.kind == BtProgressKind::StoppedOnPurpose && !pausedHandled,
          "stall tracker: a paused queue never escalates");

    // Waiting and progress are never handled either.
    BtStallTracker waiting;
    BtStallVerdict wait;
    wait.kind = BtProgressKind::Waiting;
    Check(!waiting.Observe("bt3", wait, 0) && !waiting.Observe("bt3", wait, 600000),
          "stall tracker: waiting is never handled");

    // A core restart starts the 60 s again (the tracker is in memory only).
    BtStallTracker restarted;
    Check(observeEverySecond(restarted, "bt1", stuck, 500000, 559000, handledAt) == 0 &&
              observeEverySecond(restarted, "bt1", stuck, 560000, 560000, handledAt) == 1,
          "stall tracker: after a restart the 60 s start again (handled 60 s after the first sight)");

    // Trees that are no longer observed are forgotten.
    BtStallTracker retain;
    retain.Observe("gone", stuck, 0);
    retain.Retain({"alive"});
    Check(retain.Size() == 0, "stall tracker: a tree not observed any more is forgotten");
}

// Saved state and a fresh load give the same verdict.
void RunSaveLoadCheck(const bt_test::FakeEngineCatalog& catalog) {
    const std::string def = R"({"id":"stall-save","root":{"type":"job","id":"step","summary":"s","command":"step","timeoutSec":60}})";
    bt_test::FakeJobRunner runner;
    BehaviorTree bt;
    std::string err;
    Check(bt.LoadDefinition(def, &catalog, err), "stall save/load: load: " + err);
    bt.SetJobRunner(&runner);
    bt.Start(1000);
    Check(runner.startedJobs.size() == 1, "stall save/load: the job started");
    if (runner.startedJobs.size() != 1) return;
    const std::string jobId = runner.startedJobs[0].proposedJobId;

    auto view = [](const BehaviorTree& tree) {
        BtStallTree t = Tree(tree.Id(), tree.RunningJobIds());
        t.state = tree.State();
        t.nextWakeMs = tree.StallWakeMs();  // as BtManager does
        t.waitingForEngine = tree.HasWaitingForEngine();
        return t;
    };
    // The queue says the job is pending with no reason: the tree must read the same after a restart.
    std::map<std::string, TaskQueueStallJob> jobs = {{jobId, Job(jobId, "pending")}};
    const BtStallVerdict before = ClassifyBtProgress(view(bt), jobs, 5000);

    BehaviorTree reloaded;
    Check(reloaded.LoadFromStateJson(bt.ToStateJson(), &catalog, 5000, err), "stall save/load: reload: " + err);
    const BtStallVerdict after = ClassifyBtProgress(view(reloaded), jobs, 5000);
    Check(before.kind == after.kind && before.jobId == after.jobId && before.reason == after.reason,
          "stall save/load: the same verdict after save and load");
    ExpectKind(after, BtProgressKind::Stuck, "stall save/load: the reloaded job is still stuck");
}

// The tree side: the stalled failure goes through the tree's own catch and gate.
void RunTreeDeliveryChecks(const bt_test::FakeEngineCatalog& catalog) {
    const std::string reason = "stalled: job waits with no reason";

    {
        // No gate: the tree fails with the reason.
        const std::string def = R"({"id":"stall-nogate","root":{"type":"job","id":"step","summary":"s","command":"step","timeoutSec":60}})";
        bt_test::FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, &catalog, err), "stall tree no gate: load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        const std::string jobId = runner.startedJobs.empty() ? "" : runner.startedJobs[0].proposedJobId;
        Check(!jobId.empty() && bt.FailStalled(jobId, reason, 5000), "stall tree no gate: delivered to the running job");
        Check(bt.State() == "failed" && bt.NodeDetail("step").find(reason) != std::string::npos,
              "stall tree no gate: the tree fails with the reason");
        Check(!bt.FailStalled(jobId, reason, 6000), "stall tree no gate: a job that is not running is not failed again");
    }
    {
        // Unattended gate behind a catch whose `*` handler would otherwise retry: no retry, and the
        // tree fails with the stalled reason.
        const std::string def = R"({
            "id": "stall-unatt",
            "vars": { "bt.unattended": "1" },
            "root": {
                "type": "catch",
                "id": "guard",
                "maxRetries": 1,
                "child": { "type": "job", "id": "work", "summary": "work", "command": "work", "timeoutSec": 60 },
                "handlers": [
                    { "class": "*", "do": { "type": "set", "id": "mark", "var": "retried", "value": "1" }, "thenRetry": true }
                ],
                "otherwise": { "type": "escalate", "id": "gate", "question": "Stalled.", "expect": ["continue", "stop"], "timeoutSec": 500 }
            }
        })";
        bt_test::FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, &catalog, err), "stall unattended: load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        Check(runner.startedJobs.size() == 1, "stall unattended: the work job started once");
        bt.FailStalled(runner.startedJobs.empty() ? "" : runner.startedJobs[0].proposedJobId, reason, 5000);
        Check(runner.startedJobs.size() == 1 && bt.GetVar("retried").empty(),
              "stall unattended: a catch handler never retries a stalled failure");
        Check(bt.State() == "failed" && bt.NodeDetail("gate").find(reason) != std::string::npos,
              "stall unattended: the unattended tree fails with the stalled reason");
    }
    {
        // Same catch, attended: the gate goes straight to the supervisor, no retry.
        const std::string def = R"({
            "id": "stall-att",
            "root": {
                "type": "catch",
                "id": "guard",
                "maxRetries": 1,
                "child": { "type": "job", "id": "work", "summary": "work", "command": "work", "timeoutSec": 60 },
                "handlers": [
                    { "class": "*", "do": { "type": "set", "id": "mark", "var": "retried", "value": "1" }, "thenRetry": true }
                ],
                "otherwise": { "type": "escalate", "id": "gate", "question": "Stalled.", "expect": ["continue", "stop"], "timeoutSec": 500 }
            }
        })";
        bt_test::FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, &catalog, err), "stall attended: load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.FailStalled(runner.startedJobs.empty() ? "" : runner.startedJobs[0].proposedJobId, reason, 5000);
        Check(runner.startedJobs.size() == 1 && bt.GetVar("retried").empty(),
              "stall attended: no retry before the supervisor");
        Check(bt.State().find("waitForLLM") != std::string::npos,
              "stall attended: the gate waits for the supervisor, state " + bt.State());
    }
    {
        // Nothing has a job id: the deepest running node fails with the same reason.
        const std::string def = R"({"id":"stall-nojob","root":{"type":"job","id":"step","summary":"s","command":"step","timeoutSec":60}})";
        bt_test::FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, &catalog, err), "stall no job id: load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        Check(bt.FailStalled("", reason, 5000) && bt.State() == "failed" &&
                  bt.NodeDetail("step").find(reason) != std::string::npos,
              "stall no job id: the running node fails with the reason");
    }
}

// The stall check reads the tree's own time limits and scheduled work: a wait is progress, a
// timeout limit (and maxWallSec, which is on by default) is not.
void RunStallWakeChecks(const bt_test::FakeEngineCatalog& catalog) {
    {
        const std::string def = R"({"id":"stall-wait-10m","root":{"type":"wait","id":"w","sec":600}})";
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, &catalog, err), "stall wake wait: load: " + err);
        bt.Start(1000);
        Check(bt.StallWakeMs() == 1000 + 600000, "stall wake: a wait of 10 minutes is scheduled work");
    }
    {
        const std::string def = R"({"id":"stall-timeout","limits":{"maxWallSec":3600},
            "root":{"type":"timeout","id":"lim","sec":600,
                    "child":{"type":"job","id":"step","summary":"s","command":"step","timeoutSec":60}}})";
        bt_test::FakeJobRunner runner;
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, &catalog, err), "stall wake timeout: load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        Check(runner.startedJobs.size() == 1, "stall wake timeout: the job started");
        Check(bt.NextWakeMs() > 0, "stall wake timeout: the tree's own limits are still timers");
        Check(bt.StallWakeMs() == 0, "stall wake timeout: a time limit is not progress");
    }
}

// The escalation that a stalled failure sends straight to the supervisor keeps its reason in the
// saved state, so the reason survives a restart.
void RunEscalateReasonSaveCheck(const bt_test::FakeEngineCatalog& catalog) {
    const std::string reason = "stalled: job waits with no reason";
    const std::string def = R"({
        "id": "stall-reason-save",
        "root": {
            "type": "catch", "id": "guard", "maxRetries": 1,
            "child": { "type": "job", "id": "work", "summary": "work", "command": "work", "timeoutSec": 60 },
            "handlers": [ { "class": "*", "do": { "type": "set", "id": "mark", "var": "retried", "value": "1" }, "thenRetry": true } ],
            "otherwise": { "type": "escalate", "id": "gate", "question": "Stalled.", "expect": ["continue", "stop"], "timeoutSec": 500 }
        }
    })";
    bt_test::FakeJobRunner runner;
    BehaviorTree bt;
    std::string err;
    Check(bt.LoadDefinition(def, &catalog, err), "stall reason save: load: " + err);
    bt.SetJobRunner(&runner);
    bt.Start(1000);
    bt.FailStalled(runner.startedJobs.empty() ? "" : runner.startedJobs[0].proposedJobId, reason, 5000);
    const std::string saved = bt.ToStateJson();
    Check(saved.find("escalateDirectReason") != std::string::npos && saved.find(reason) != std::string::npos,
          "stall reason save: the reason is saved with the escalation");
    BehaviorTree reloaded;
    Check(reloaded.LoadFromStateJson(saved, &catalog, 5000, err), "stall reason save: reload: " + err);
    Check(reloaded.ToStateJson().find(reason) != std::string::npos,
          "stall reason save: the reason is there after a load");
}

// --- real queues: why the scheduler holds a job back (the stall check reads it) ---

int64_t WallMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

// Polls pred for up to timeoutMs (the scheduler runs on its own thread).
template <typename Pred>
bool PollUntil(Pred pred, int timeoutMs) {
    for (int waited = 0; waited <= timeoutMs; waited += 50) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return pred();
}

// A job that keeps running for about a minute, with optional resources.
std::string LongJob(const std::string& id, const std::string& resourcesJson) {
    std::string j = R"({"id":")" + id +
                    R"(","command":"cmd /c ping -n 60 127.0.0.1 > nul","summary":"hold","timeout_sec":120)";
    if (!resourcesJson.empty()) j += R"(,"resources":)" + resourcesJson;
    return j + "}";
}

void RunWaitCauseChecks() {
    TestHarness h;
    std::string err;
    auto info = [&h](const std::string& id) {
        TaskQueueStallJob j;
        h.tqm.TaskQueueStallJobInfo(id, j);
        return j;
    };

    {
        // Queue full (concurrency 1): the second job stands behind the running one.
        const std::string jobs = "[" + LongJob("wc-run", "") + "," + LongJob("wc-full", "") + "]";
        const json added = json::parse(h.tqm.TaskQueueAdd("wc-full-q", jobs, 1, "", err), nullptr, false);
        Check(added.value("ok", false), "wait cause queue: add ok: " + err);
        Check(PollUntil([&] { return info("wc-run").state == "running"; }, 20000), "wait cause queue: the first job runs");
        Check(PollUntil([&] { return !info("wc-full").waitCause.empty(); }, 5000),
              "wait cause queue: the scheduler records why the second job waits");
        const TaskQueueStallJob w = info("wc-full");
        Check(w.waitsForJobId == "wc-run" && w.waitCause.find("full") != std::string::npos,
              "wait cause queue: the second job stands behind the running job of its full queue");
    }
    {
        // Resource held by a running job: the second job waits for that job.
        const std::string jobs = "[" + LongJob("wr-hold", R"({"write":["@res-a"]})") + "," +
                                 LongJob("wr-want", R"({"write":["@res-a"]})") + "]";
        const json added = json::parse(h.tqm.TaskQueueAdd("wc-res-q", jobs, 3, "", err), nullptr, false);
        Check(added.value("ok", false), "wait cause resource: add ok: " + err);
        Check(PollUntil([&] { return info("wr-hold").state == "running"; }, 20000), "wait cause resource: the holder runs");
        Check(PollUntil([&] { return !info("wr-want").waitCause.empty(); }, 5000),
              "wait cause resource: the scheduler records why the second job waits");
        const TaskQueueStallJob w = info("wr-want");
        Check(w.waitsForJobId == "wr-hold" && w.waitCause.find("res-a") != std::string::npos,
              "wait cause resource: a resource held by a running job names the holder");
    }
    {
        // Resource wanted by an earlier waiter: "wq-l" needs only "x", which no running job holds,
        // but "wq-w" (an earlier waiter, held back by "wq-run" on "r3") wants "x" too.
        const std::string jobs = "[" + LongJob("wq-run", R"({"write":["@r3"]})") + "," +
                                 LongJob("wq-w", R"({"write":["@x","@r3"]})") + "," +
                                 LongJob("wq-l", R"({"write":["@x"]})") + "]";
        const json added = json::parse(h.tqm.TaskQueueAdd("wc-wait-q", jobs, 3, "", err), nullptr, false);
        Check(added.value("ok", false), "wait cause waiter: add ok: " + err);
        Check(PollUntil([&] { return info("wq-run").state == "running"; }, 20000), "wait cause waiter: the holder runs (state " + info("wq-run").state + ", waits: " + info("wq-run").waitCause + ")");
        Check(PollUntil([&] { return !info("wq-l").waitCause.empty(); }, 5000),
              "wait cause waiter: the scheduler records why the third job waits");
        const TaskQueueStallJob w = info("wq-l");
        Check(w.waitsForJobId == "wq-w" && w.waitCause.find("earlier waiting job") != std::string::npos,
              "wait cause waiter: a job that conflicts with an earlier waiter stands behind it");
        const TaskQueueStallJob first = info("wq-w");
        Check(first.waitsForJobId == "wq-run", "wait cause waiter: the earlier waiter names the holder it waits for");
    }
    // Cancel-if-pending: a pending job is cancelled; a job that is already running is not touched.
    {
        const json added = json::parse(h.tqm.TaskQueueAdd("wp-pause-q", "[" + LongJob("wp-held", "") + "]", 0, "", err),
                                       nullptr, false);
        Check(added.value("ok", false), "cancel if pending: add ok: " + err);
        Check(PollUntil([&] { return info("wp-held").state == "running"; }, 20000), "cancel if pending: the holder runs");
        h.tqm.TaskQueuePause("wp-pause-q", true, err);
        const json queued = json::parse(h.tqm.TaskQueueAdd("wp-pause-q", "[" + LongJob("wp-pending", "") + "]", 0, "", err),
                                        nullptr, false);
        Check(queued.value("ok", false), "cancel if pending: second add ok: " + err);
        Check(PollUntil([&] { return info("wp-pending").state == "pending"; }, 5000), "cancel if pending: the job waits");
        Check(h.tqm.TaskQueueCancelIfPending("wp-pending", "stalled", err) && info("wp-pending").state == "cancelled",
              "cancel if pending: a pending job is cancelled");
        Check(!h.tqm.TaskQueueCancelIfPending("wp-held", "stalled", err) && info("wp-held").state == "running",
              "cancel if pending: a running job is not cancelled");
        Check(!h.tqm.TaskQueueCancelIfPending("no-such-job", "stalled", err),
              "cancel if pending: an unknown job is not cancelled");
        h.tqm.TaskQueuePause("wp-pause-q", false, err);
    }
    // Engine limit: the scheduler's engine rule is covered by its own queue tests (not here).
    h.tqm.CancelAllActiveJobs("stall wait cause test");
}

// --- the manager: one stall pass per simulated second, on the real BtManager ---

std::string StuckBtDef(const std::string& btId, const std::string& queue, bool gate) {
    const std::string root = gate
        ? R"({"type":"catch","id":"guard","maxRetries":1,
              "child":{"type":"job","id":"step","summary":"s","command":"cmd /c exit 0","timeoutSec":60},
              "handlers":[{"class":"*","do":{"type":"set","id":"mark","var":"retried","value":"1"},"thenRetry":true}],
              "otherwise":{"type":"escalate","id":"gate","question":"Stalled.","expect":["continue","stop"],"timeoutSec":500}})"
        : R"({"type":"job","id":"step","summary":"s","command":"cmd /c exit 0","timeoutSec":60})";
    return R"({"id":")" + btId + R"(","taskqueue":")" + queue + R"(","root":)" + root + "}";
}

// Creates the queue (a dummy job, removed at once) and pauses it when `pause` is set.
void PrepareStallQueue(TestHarness& h, const std::string& queue, bool pause) {
    std::string err;
    const std::string dummy = "dummy-" + queue;
    h.tqm.TaskQueueAdd(queue, R"([{"id":")" + dummy +
                              R"(","command":"cmd /c exit 0","summary":"dummy","timeout_sec":30}])", 1, "", err);
    h.tqm.TaskQueueRemove(dummy, true, err);
    if (pause) h.tqm.TaskQueuePause(queue, true, err);
}

// A tree whose job is stuck for real: it was started while its queue was paused, its job was
// removed from the queue, and the queue was resumed. The tree still lists the job as running and
// nothing can start it.
void MakeStuckTree(TestHarness& h, const std::string& btId, const std::string& queue, bool gate) {
    std::string err;
    PrepareStallQueue(h, queue, true);
    const json started = json::parse(h.btm->Start(StuckBtDef(btId, queue, gate)), nullptr, false);
    Check(started.value("ok", false), "stall manager " + btId + ": start ok: " + started.dump());
    h.tqm.RemoveJobsForTree(btId, err);
    h.tqm.TaskQueuePause(queue, false, err);
}

std::string BtStateOf(TestHarness& h, const std::string& btId) {
    const json got = json::parse(h.btm->Get(btId, false), nullptr, false);
    if (got.contains("tree") && got["tree"].is_object()) return got["tree"].value("state", std::string());
    return got.value("state", std::string());
}

// "id=state" of every tree that has not succeeded or been cancelled, for a failure message.
std::string OpenTrees(TestHarness& h) {
    std::string out;
    const json list = json::parse(h.btm->List(), nullptr, false);
    for (const auto& t : list.value("trees", json::array())) {
        const std::string st = t.value("state", std::string());
        if (st == "succeeded" || st == "cancelled") continue;
        out += t.value("id", std::string()) + "=" + st + " [" + t.value("detail", std::string()) + "] ";
    }
    return out;
}

void RunManagerStallChecks() {
    {
        // These checks move the clock 10 minutes ahead, so the 60 s wait of a tree that an earlier
        // test left open would look overdue. Close every open tree first.
        TestHarness h;
        const json list = json::parse(h.btm->List(), nullptr, false);
        for (const auto& t : list.value("trees", json::array())) {
            const std::string st = t.value("state", std::string());
            if (st != "succeeded" && st != "cancelled") h.btm->Cancel(t.value("id", std::string()));
        }
    }
    {
        // Stuck and gated: nothing before 60 s, handled once at 60 s, and the tree then waits for
        // the supervisor (the gate), not for a retry.
        TestHarness h;
        h.btm->SetStallForTest(kStalledAfterMs, false);
        MakeStuckTree(h, "stall-gate", "stall-gate-q", true);
        const int64_t t0 = WallMs();
        int handled = 0;
        int64_t handledAt = -1;
        bool notYetAt59 = false;
        for (int64_t ms = 0; ms <= 60000; ms += 1000) {
            const int n = h.btm->RunStallPassForTest(t0 + ms);
            handled += n;
            if (n > 0) handledAt = ms;
            if (ms == 59000) notYetAt59 = (handled == 0);
        }
        Check(notYetAt59, "stall manager: a stuck tree is not handled at 59 s");
        Check(handled == 1 && handledAt == 60000, "stall manager: a stuck tree is handled once, at 60 s");
        const std::string state = BtStateOf(h, "stall-gate");
        Check(state.find("waitForLLM") != std::string::npos,
              "stall manager: the stuck tree ends at the gate for the supervisor, state " + state);
    }
    {
        // A paused queue never escalates, however long it stays paused.
        TestHarness h;
        h.btm->SetStallForTest(kStalledAfterMs, false);
        PrepareStallQueue(h, "stall-paused-q", true);
        const json started = json::parse(
            h.btm->Start(StuckBtDef("stall-paused", "stall-paused-q", false)), nullptr, false);
        Check(started.value("ok", false), "stall paused: start ok: " + started.dump());
        const int64_t t0 = WallMs();
        int handled = 0;
        for (int64_t ms = 0; ms <= 600000; ms += 1000) handled += h.btm->RunStallPassForTest(t0 + ms);
        Check(handled == 0, "stall paused: a paused queue never escalates (handled " + std::to_string(handled) +
                                "; open trees " + OpenTrees(h) + ")");
        Check(BtStateOf(h, "stall-paused") == "running", "stall paused: the tree stays running, not failed");
    }
    {
        // The queue scheduler is not running: nothing can be judged stuck.
        TestHarness h;
        h.btm->SetStallForTest(kStalledAfterMs, false);
        MakeStuckTree(h, "stall-off", "stall-off-q", false);
        h.tqm.ShutdownTaskQueueManager();
        const int64_t t0 = WallMs();
        int handled = 0;
        for (int64_t ms = 0; ms <= 61000; ms += 1000) handled += h.btm->RunStallPassForTest(t0 + ms);
        Check(handled == 0, "stall scheduler off: nothing is judged stuck while the scheduler is not running");
    }
}

// --- round 4: the hold reason, the queue rule at each restart, undelivered outcomes ---

// The job as TaskQueueList shows it (hold_reason, rev, state), or an empty object.
json JobRecord(TestHarness& h, const std::string& id) {
    std::string err;
    const json list = json::parse(h.tqm.TaskQueueList("", "", 0, err, "", "", true), nullptr, false);
    if (list.is_object() && list.contains("jobs") && list["jobs"].is_array()) {
        for (const auto& j : list["jobs"]) {
            if (j.is_object() && j.value("id", std::string()) == id) return j;
        }
    }
    return json::object();
}

std::string JobHold(TestHarness& h, const std::string& id) {
    return JobRecord(h, id).value("hold_reason", std::string());
}

// A job that runs about a minute on engine r4-eng (the engine comes from -Engine in the command).
// The script ignores its arguments; it is written to the data directory of this test.
std::string EngineJob(const std::string& id) {
    wchar_t tempBase[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempBase);
    const std::wstring script = std::wstring(tempBase) + L"pc_bt_int_smoke_" +
                                std::to_wstring(GetCurrentProcessId()) + L"\\r4_hold.bat";
    WriteFileAtomicWide(script, "@ping -n 60 127.0.0.1 >nul\r\n");
    const json job = {{"id", id},
                      {"command", QuoteCommandArg(WideToUtf8(script)) + " -Engine r4-eng -Model r4-m"},
                      {"summary", "engine hold"},
                      {"timeout_sec", 120}};
    return job.dump();
}

// A one-job tree that succeeds at once.
std::string QuickTree(const std::string& btId, const std::string& queue) {
    return R"({"id":")" + btId + R"(","taskqueue":")" + queue +
           R"(","root":{"type":"job","id":"step","summary":"s","command":"cmd.exe /c exit 0","timeoutSec":30}})";
}

json TreeNow(TestHarness& h, const std::string& btId) {
    return json::parse(h.btm->Get(btId, false), nullptr, false);
}

// A pending job of a paused queue says why it waits; the reason is set once, not rewritten on every
// tick, and goes when the queue is resumed.
void RunQueuePauseReasonCheck() {
    TestHarness h;
    std::string err;
    PrepareStallQueue(h, "r4-pause-q", true);
    const json added = json::parse(h.tqm.TaskQueueAdd("r4-pause-q",
        R"([{"id":"r4-p1","command":"cmd /c exit 0","summary":"paused","timeout_sec":30}])", 1, "", err),
        nullptr, false);
    Check(added.value("ok", false), "round4 pause reason: add ok: " + err);
    Check(PollUntil([&] { return JobHold(h, "r4-p1") == "queue paused: r4-pause-q"; }, 5000),
          "round4 pause reason: a pending job of a paused queue says why it waits");
    const json before = JobRecord(h, "r4-p1");
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));  // several scheduler ticks
    const json after = JobRecord(h, "r4-p1");
    Check(before.value("rev", int64_t(-1)) == after.value("rev", int64_t(-2)),
          "round4 pause reason: the job is not saved again on every tick");
    h.tqm.TaskQueuePause("r4-pause-q", false, err);
    Check(PollUntil([&] { return JobHold(h, "r4-p1").empty(); }, 5000),
          "round4 pause reason: the reason goes when the queue is resumed");
}

// Engine concurrency limit: the second job waits behind the first on the same engine, and says so.
void RunEngineLimitWaitCheck() {
    TestHarness h;
    std::string err;
    h.tqm.SetEngineMaxConcurrent("r4-eng", 1);
    const std::string jobs = "[" + EngineJob("r4-e-a") + "," + EngineJob("r4-e-b") + "]";
    const json added = json::parse(h.tqm.TaskQueueAdd("r4-eng-q", jobs, 4, "", err), nullptr, false);
    Check(added.value("ok", false), "round4 engine limit: add ok: " + err);
    Check(PollUntil([&] { return JobRecord(h, "r4-e-a").value("state", std::string()) == "running"; }, 20000),
          "round4 engine limit: the first job runs");
    Check(PollUntil([&] { return JobHold(h, "r4-e-b").find("concurrency limit") != std::string::npos; }, 5000),
          "round4 engine limit: the second job says its engine is at the limit (hold_reason: " +
              JobHold(h, "r4-e-b") + ")");
    TaskQueueStallJob w;
    h.tqm.TaskQueueStallJobInfo("r4-e-b", w);
    Check(w.waitsForJobId == "r4-e-a" && w.waitCause.find("r4-eng") != std::string::npos,
          "round4 engine limit: the second job stands behind the running job of that engine");
    h.tqm.CancelAllActiveJobs("round 4 engine limit");
}

// A running tree whose only job is held shows as waiting with the reason; its own state stays running.
void RunTreeWaitingCheck() {
    TestHarness h;
    std::string err;
    PrepareStallQueue(h, "r4-wait-q", true);  // paused by a person
    const json started = json::parse(h.btm->Start(QuickTree("r4-wait", "r4-wait-q")), nullptr, false);
    Check(started.value("ok", false), "round4 tree waiting: start ok: " + started.dump());
    Check(PollUntil([&] {
              return TreeNow(h, "r4-wait").value("waitingReason", std::string()) == "queue paused: r4-wait-q";
          }, 5000),
          "round4 tree waiting: a held tree names the reason");
    const json held = TreeNow(h, "r4-wait");
    Check(held.value("state", std::string()) == "running" && held.value("displayState", std::string()) == "waiting",
          "round4 tree waiting: the state stays running and the display says waiting");
    h.tqm.TaskQueuePause("r4-wait-q", false, err);
    Check(PollUntil([&] { return !TreeNow(h, "r4-wait").contains("waitingReason"); }, 15000),
          "round4 tree waiting: the reason goes when the queue is resumed");
}

// Every entry point that restarts work in a tree (Retry here; Resume, CardRun and the redo path use
// the same helper, PrepareTreeQueueForRestartLocked): own pause resumed and reported, a person's
// pause refused, and a failed restart pauses the queue again.
void RunRestartQueueRuleChecks() {
    {
        TestHarness h;
        PrepareStallQueue(h, "r4-own-q", false);  // a pause needs a queue that exists
        const json started = json::parse(h.btm->Start(QuickTree("r4-own", "r4-own-q"), true), nullptr, false);
        Check(started.value("ok", false), "round4 retry own: start paused ok: " + started.dump());
        Check(h.tqm.TaskQueueIsPaused("r4-own-q") && h.tqm.TaskQueuePausedBy("r4-own-q") == "bt:r4-own",
              "round4 retry own: the tree's own pause holds the queue, recorded as bt:<id>");
        const json retried = json::parse(h.btm->Retry("r4-own", "", false), nullptr, false);
        Check(retried.value("ok", false), "round4 retry own: retry ok: " + retried.dump());
        Check(retried.value("resumedQueue", std::string()) == "r4-own-q",
              "round4 retry own: the reply says the queue was resumed");
        Check(!h.tqm.TaskQueueIsPaused("r4-own-q"), "round4 retry own: the queue runs again");
        const json done = json::parse(h.btm->Wait("r4-own", 0, 15000), nullptr, false);
        Check(done.value("state", std::string()) == "succeeded",
              "round4 retry own: the retried job starts and the tree succeeds: " + done.dump());
    }
    {
        // RT-01: a refused retry must not resume a queue that `bt pause` stopped.
        TestHarness h;
        std::string err;
        const char* def = R"JSON({"id":"rt01-q","taskqueue":"rt01-own-q","root":{"type":"sequence","children":[
            {"type":"job","id":"build","summary":"fails","command":"cmd.exe /c exit 1","timeoutSec":30},
            {"type":"job","id":"test","summary":"never starts","command":"cmd.exe /c echo ok","timeoutSec":30}]}})JSON";
        const json started = json::parse(h.btm->Start(def, false), nullptr, false);
        Check(started.value("ok", false), "RT-01 queue: start ok: " + started.dump());
        const json ended = json::parse(h.btm->Wait("rt01-q", 0, 15000), nullptr, false);
        Check(ended.value("state", std::string()) == "failed", "RT-01 queue: the build fails: " + ended.dump());
        h.tqm.TaskQueuePauseBy("rt01-own-q", true, "bt:rt01-q", err);
        const json refused = json::parse(h.btm->Retry("rt01-q", "test", false), nullptr, false);
        Check(!refused.value("ok", true) &&
                  refused.dump().find("step 'build' before 'test' failed") != std::string::npos,
              "RT-01 queue: the retry is refused with the failed step: " + refused.dump());
        Check(h.tqm.TaskQueueIsPaused("rt01-own-q") && h.tqm.TaskQueuePausedBy("rt01-own-q") == "bt:rt01-q",
              "RT-01 queue: a refused retry leaves the queue paused by the tree");
    }
    {
        TestHarness h;
        std::string err;
        PrepareStallQueue(h, "r4-foreign-q", true);  // paused by a person
        const json started = json::parse(h.btm->Start(QuickTree("r4-foreign", "r4-foreign-q"), true), nullptr, false);
        Check(started.value("ok", false), "round4 retry foreign: start paused ok: " + started.dump());
        Check(h.tqm.TaskQueuePausedBy("r4-foreign-q") == "user",
              "round4 retry foreign: starting a paused tree keeps the owner of a queue someone else paused");
        const json refused = json::parse(h.btm->Retry("r4-foreign", "", false), nullptr, false);
        Check(!refused.value("ok", true) && refused.dump().find("paused by user") != std::string::npos &&
                  refused.dump().find("taskqueue resume r4-foreign-q") != std::string::npos,
              "round4 retry foreign: the retry is refused, naming the queue and the resume command: " + refused.dump());
        Check(h.tqm.TaskQueueIsPaused("r4-foreign-q") && h.tqm.TaskQueuePausedBy("r4-foreign-q") == "user",
              "round4 retry foreign: the person's pause is left alone");
    }
    {
        TestHarness h;
        PrepareStallQueue(h, "r4-fail-q", false);
        const json started = json::parse(h.btm->Start(QuickTree("r4-fail", "r4-fail-q"), true), nullptr, false);
        Check(started.value("ok", false), "round4 retry fails: start paused ok: " + started.dump());
        const json failed = json::parse(h.btm->Retry("r4-fail", "no-such-node", false), nullptr, false);
        Check(!failed.value("ok", true), "round4 retry fails: a retry from a missing node is refused");
        Check(h.tqm.TaskQueueIsPaused("r4-fail-q") && h.tqm.TaskQueuePausedBy("r4-fail-q") == "bt:r4-fail",
              "round4 retry fails: the queue is paused again by the tree, as before the retry");
    }
}

// Stopped-work rule, pure part: a job the queue ended but the tree still lists is delivered, never
// judged stuck; it is due once it has lasted kStalledAfterMs, and a paused queue does not hold it back.
void RunUndeliveredChecks() {
    std::map<std::string, TaskQueueStallJob> jobs;
    jobs["u1"] = Job("u1", "succeeded");
    BtStallVerdict v = ClassifyBtProgress(Tree("bt-u", {"u1"}), jobs, 1000);
    Check(v.kind == BtProgressKind::Undelivered && v.jobId == "u1",
          "undelivered: a job the queue ended is delivered, not judged stuck (reason: " + v.reason + ")");
    BtStallTree paused = Tree("bt-u", {"u1"});
    paused.queue.paused = true;
    v = ClassifyBtProgress(paused, jobs, 1000);
    Check(v.kind == BtProgressKind::Undelivered, "undelivered: a paused queue does not hold back the delivery");

    const BtStallVerdict due = ClassifyBtProgress(Tree("bt-u", {"u1"}), jobs, 0);
    BtStallTracker tracker;
    int handled = 0;
    int64_t handledAt = -1;
    for (int64_t ms = 0; ms <= 120000; ms += 1000) {
        if (tracker.Observe("bt-u", due, ms, kStalledAfterMs)) {
            ++handled;
            handledAt = ms;
        }
    }
    Check(handled == 1 && handledAt == 60000, "undelivered: due once, at 60 s (handled " + std::to_string(handled) +
                                                  " times, at " + std::to_string(handledAt) + " ms)");
}

// --- round 5: every restart entry point, a restart on the same data directory, and the wait text ---

// A tree that waits at its gate (an escalation), then runs one quick job once answered.
std::string GateTreeDef(const std::string& btId, const std::string& queue) {
    return R"({"id":")" + btId + R"(","taskqueue":")" + queue +
           R"(","root":{"type":"sequence","children":[)"
           R"({"type":"escalate","id":"gate","question":"Proceed?","expect":["ship","abort"],"timeoutSec":500},)"
           R"({"type":"job","id":"after","summary":"s","command":"cmd.exe /c exit 0","timeoutSec":30}]}})";
}

bool WaitsAtGate(TestHarness& h, const std::string& btId) {
    return PollUntil([&] { return BtStateOf(h, btId).find("waitForLLM") != std::string::npos; }, 15000);
}

// Resume with an answer: the tree's own pause holds the queue and is resumed by the answer; a
// pause by someone else is refused and nothing in the tree or the queue changes.
void RunResumeAnswerChecks() {
    {
        TestHarness h;
        std::string err;
        PrepareStallQueue(h, "r5-res-own-q", false);
        const json started = json::parse(h.btm->Start(GateTreeDef("r5-res-own", "r5-res-own-q")), nullptr, false);
        Check(started.value("ok", false), "round5 resume own: start ok: " + started.dump());
        Check(WaitsAtGate(h, "r5-res-own"), "round5 resume own: the tree waits at its gate");
        h.tqm.TaskQueuePauseBy("r5-res-own-q", true, "bt:r5-res-own", err);
        const json resumed = json::parse(h.btm->Resume("r5-res-own", "gate", "ship", "go", ""), nullptr, false);
        Check(resumed.value("ok", false), "round5 resume own: the answer is accepted: " + resumed.dump());
        Check(resumed.value("resumedQueue", std::string()) == "r5-res-own-q",
              "round5 resume own: the reply says the queue was resumed");
        Check(!h.tqm.TaskQueueIsPaused("r5-res-own-q"), "round5 resume own: the queue runs again");
        const json done = json::parse(h.btm->Wait("r5-res-own", 0, 15000), nullptr, false);
        Check(done.value("state", std::string()) == "succeeded",
              "round5 resume own: the tree goes on to its job and succeeds: " + done.dump());
    }
    {
        TestHarness h;
        std::string err;
        PrepareStallQueue(h, "r5-res-foreign-q", false);
        const json started = json::parse(h.btm->Start(GateTreeDef("r5-res-foreign", "r5-res-foreign-q")), nullptr, false);
        Check(started.value("ok", false), "round5 resume foreign: start ok: " + started.dump());
        Check(WaitsAtGate(h, "r5-res-foreign"), "round5 resume foreign: the tree waits at its gate");
        h.tqm.TaskQueuePause("r5-res-foreign-q", true, err);  // paused by a person
        const json refused = json::parse(h.btm->Resume("r5-res-foreign", "gate", "ship", "go", ""), nullptr, false);
        Check(!refused.value("ok", true) && refused.dump().find("paused by user") != std::string::npos &&
                  refused.dump().find("taskqueue resume r5-res-foreign-q") != std::string::npos,
              "round5 resume foreign: the answer is refused, naming the queue and the resume command: " + refused.dump());
        Check(h.tqm.TaskQueueIsPaused("r5-res-foreign-q") && h.tqm.TaskQueuePausedBy("r5-res-foreign-q") == "user",
              "round5 resume foreign: the person's pause is left alone");
        Check(BtStateOf(h, "r5-res-foreign").find("waitForLLM") != std::string::npos,
              "round5 resume foreign: the tree still waits at its gate");
    }
}

// A planned tree (registered, not started) is the path CardRun takes for a planned card: CardRun
// builds the card's BT and calls Start, and Start checks the queue before anything changes.
void RunPlannedRestartChecks() {
    {
        TestHarness h;
        std::string err;
        const json tc = json::parse(h.tqm.TaskCreate("Round5 planned own", "", "", "", err, "{}"), nullptr, false);
        const std::string taskId = tc.value("id", std::string());
        PrepareStallQueue(h, "r5-plan-own-q", false);
        const json reg = json::parse(h.btm->Register(QuickTree("r5-plan-own", "r5-plan-own-q"), taskId), nullptr, false);
        Check(reg.value("ok", false) && reg.value("state", std::string()) == "planned",
              "round5 planned own: the tree is registered as planned: " + reg.dump());
        h.tqm.TaskQueuePauseBy("r5-plan-own-q", true, "bt:r5-plan-own", err);
        const json started = json::parse(h.btm->Start(QuickTree("r5-plan-own", "r5-plan-own-q")), nullptr, false);
        Check(started.value("ok", false), "round5 planned own: start of the planned tree ok: " + started.dump());
        Check(started.value("resumedQueue", std::string()) == "r5-plan-own-q",
              "round5 planned own: the reply says the queue was resumed");
        Check(!h.tqm.TaskQueueIsPaused("r5-plan-own-q"), "round5 planned own: the queue runs again");
        const json done = json::parse(h.btm->Wait("r5-plan-own", 0, 15000), nullptr, false);
        Check(done.value("state", std::string()) == "succeeded", "round5 planned own: the tree succeeds: " + done.dump());
    }
    {
        TestHarness h;
        std::string err;
        const json tc = json::parse(h.tqm.TaskCreate("Round5 planned foreign", "", "", "", err, "{}"), nullptr, false);
        const std::string taskId = tc.value("id", std::string());
        PrepareStallQueue(h, "r5-plan-foreign-q", false);
        const json reg = json::parse(h.btm->Register(QuickTree("r5-plan-foreign", "r5-plan-foreign-q"), taskId),
                                     nullptr, false);
        Check(reg.value("ok", false), "round5 planned foreign: register ok: " + reg.dump());
        h.tqm.TaskQueuePause("r5-plan-foreign-q", true, err);  // paused by a person
        const json refused = json::parse(h.btm->Start(QuickTree("r5-plan-foreign", "r5-plan-foreign-q")), nullptr, false);
        Check(!refused.value("ok", true) && refused.dump().find("paused by user") != std::string::npos,
              "round5 planned foreign: starting it is refused, naming the pause owner: " + refused.dump());
        Check(h.tqm.TaskQueuePausedBy("r5-plan-foreign-q") == "user",
              "round5 planned foreign: the person's pause is left alone");
        Check(TreeNow(h, "r5-plan-foreign").value("state", std::string()) == "planned",
              "round5 planned foreign: the tree stays planned");
    }
}

// CardRun on a planned card: the card's BT is registered (planned) under its card id, so CardRun
// reuses that tree and the shared queue check runs before anything changes. The queue is the
// card's default one, "bt-card-<task>-<number>".
void RunCardRunPlannedChecks() {
    const json cardDefaults = {
        {"build", "cmd.exe /c echo BUILD_OK"},
        {"test", "cmd.exe /c echo TEST_OK"},
        {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
        {"escalateFallback", {{"afterSec", 300}}}
    };
    const auto cardBtDef = [](const std::string& taskId, const std::string& queue) {
        return R"({"id":"card-)" + taskId + R"(-a1","taskqueue":")" + queue +
               R"(","root":{"type":"job","id":"step","summary":"s","command":"cmd.exe /c exit 0","timeoutSec":30}})";
    };
    {
        TestHarness h;
        std::string err;
        const json tc = json::parse(h.tqm.TaskCreate("Round5 card own", "", "", "", err, cardDefaults.dump()),
                                    nullptr, false);
        const std::string taskId = tc.value("id", std::string());
        const json ca = json::parse(h.tqm.CardAdd(taskId, "a1", "Card A1", "Body A1", {}, "card", "", "", err),
                                    nullptr, false);
        Check(ca.value("ok", false), "round5 card run own: card added: " + err);
        const std::string queue = "bt-card-" + taskId + "-a1";
        PrepareStallQueue(h, queue, false);
        const json reg = json::parse(h.btm->Register(cardBtDef(taskId, queue), taskId), nullptr, false);
        Check(reg.value("ok", false) && reg.value("state", std::string()) == "planned",
              "round5 card run own: the card's tree is planned: " + reg.dump());
        h.tqm.TaskQueuePauseBy(queue, true, "bt:card-" + taskId + "-a1", err);  // own bt pause
        const json run = json::parse(h.btm->CardRun(taskId, "a1", false, 1, false), nullptr, false);
        Check(run.value("ok", false) && run.value("resumedQueue", std::string()) == queue,
              "round5 card run own: the card starts and the reply says its queue was resumed: " + run.dump());
        Check(!h.tqm.TaskQueueIsPaused(queue), "round5 card run own: the queue runs again");
    }
    {
        TestHarness h;
        std::string err;
        const json tc = json::parse(h.tqm.TaskCreate("Round5 card foreign", "", "", "", err, cardDefaults.dump()),
                                    nullptr, false);
        const std::string taskId = tc.value("id", std::string());
        const json ca = json::parse(h.tqm.CardAdd(taskId, "a1", "Card A1", "Body A1", {}, "card", "", "", err),
                                    nullptr, false);
        Check(ca.value("ok", false), "round5 card run foreign: card added: " + err);
        const std::string queue = "bt-card-" + taskId + "-a1";
        PrepareStallQueue(h, queue, false);
        const json reg = json::parse(h.btm->Register(cardBtDef(taskId, queue), taskId), nullptr, false);
        Check(reg.value("ok", false), "round5 card run foreign: the card's tree is planned: " + reg.dump());
        h.tqm.TaskQueuePause(queue, true, err);  // paused by a person
        const json refused = json::parse(h.btm->CardRun(taskId, "a1", false, 1, false), nullptr, false);
        Check(!refused.value("ok", true) && refused.dump().find("paused by user") != std::string::npos &&
                  refused.dump().find("taskqueue resume " + queue) != std::string::npos,
              "round5 card run foreign: a card whose queue a person paused is refused: " + refused.dump());
        Check(h.tqm.TaskQueuePausedBy(queue) == "user", "round5 card run foreign: the person's pause is left alone");
        Check(TreeNow(h, "card-" + taskId + "-a1").value("state", std::string()) == "planned",
              "round5 card run foreign: the card stays planned");
    }
}

// Restart: a pause made by `bt pause` is kept by the saved files; a new core (new managers on the
// same data directory) can still retry the tree, and the retry resumes the queue.
void RunRestartRetryCheck() {
    const std::string q = "r5-restart-q";
    {
        TestHarness h;
        PrepareStallQueue(h, q, false);
        const json started = json::parse(h.btm->Start(QuickTree("r5-restart", q), true), nullptr, false);
        Check(started.value("ok", false), "round5 restart: start paused ok: " + started.dump());
        Check(h.tqm.TaskQueuePausedBy(q) == "bt:r5-restart", "round5 restart: the tree's pause is recorded before the restart");
    }  // the managers are destroyed here
    {
        TestHarness h;
        Check(h.tqm.TaskQueueIsPaused(q) && h.tqm.TaskQueuePausedBy(q) == "bt:r5-restart",
              "round5 restart: the queue pause and its owner are loaded after the restart");
        Check(TreeNow(h, "r5-restart").value("state", std::string()) == "paused",
              "round5 restart: the tree is still paused after the restart");
        const json retried = json::parse(h.btm->Retry("r5-restart", "", false), nullptr, false);
        Check(retried.value("ok", false) && retried.value("resumedQueue", std::string()) == q,
              "round5 restart: the retry after the restart resumes the queue and says so: " + retried.dump());
        const json done = json::parse(h.btm->Wait("r5-restart", 0, 15000), nullptr, false);
        Check(done.value("state", std::string()) == "succeeded",
              "round5 restart: the retried tree succeeds after the restart: " + done.dump());
    }
}

// The wait text in ja / en / es for each kind of reason the queue records.
void RunWaitReasonTextChecks() {
    struct Case {
        const char* reason;
        const char* ja;
        const char* en;
        const char* es;
    };
    const Case cases[] = {
        {"queue paused: q-one", "キュー q-one は一時停止中", "queue paused: q-one", "cola q-one en pausa"},
        {"retry scheduled", "再試行の時刻を待機中", "retry scheduled", "reintento programado"},
        {"waits for job-x", "job-x の完了待ち", "waits for job-x", "espera a job-x"},
        {"queue q-two is full", "キュー q-two は満杯", "queue q-two is full", "cola q-two llena"},
        {"engine e-one is at its concurrency limit", "エンジン e-one は同時実行数の上限", "engine e-one is at its concurrency limit",
         "motor e-one al límite de concurrencia"},
        {"resource r-one is held by running job j-one", "リソース r-one は実行中のジョブ j-one が使用中",
         "resource r-one is held by running job j-one", "recurso r-one en uso por el trabajo j-one"},
        {"resource r-one is wanted by earlier waiting job j-zero",
         "リソース r-one は先に待機中のジョブ j-zero が必要", "resource r-one is wanted by earlier waiting job j-zero",
         "recurso r-one lo necesita el trabajo j-zero que espera antes"},
    };
    for (const Case& c : cases) {
        const std::string reason = c.reason;
        Check(TriageWaitReasonText("ja", reason) == c.ja, "round5 wait text ja: " + reason + " -> " + TriageWaitReasonText("ja", reason));
        Check(TriageWaitReasonText("en", reason) == c.en, "round5 wait text en: " + reason + " -> " + TriageWaitReasonText("en", reason));
        Check(TriageWaitReasonText("es", reason) == c.es, "round5 wait text es: " + reason + " -> " + TriageWaitReasonText("es", reason));
    }
    Check(TriageWaitReasonText("ja", "something new") == "something new" &&
              TriageWaitReasonText("es", "something new") == "something new",
          "round5 wait text: an unknown reason is returned unchanged");
}

// Rule R7 (doc/core-invariants.md): the card after a card that ends as a success starts, however
// that happened. Covers a forced success, a forced failure, and a card closed while its tree waits.
int CountLinesWith(const std::wstring& path, const std::string& needle) {
    std::ifstream f(path);
    std::string line;
    int n = 0;
    while (std::getline(f, line)) {
        if (line.find(needle) != std::string::npos) ++n;
    }
    return n;
}

void RunAfterCardStartChecks() {
    // A task must set cardDefaults.escalateFallback, or its cards are sent back.
    const std::string r7Defaults = json{{"escalateFallback", {{"afterSec", 300}}}}.dump();
    wchar_t tempBase[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempBase);
    const std::wstring base = std::wstring(tempBase) + L"pc_r7_" + std::to_wstring(GetCurrentProcessId());
    RemoveDirRecursive(base);
    CreateDirectoryW(base.c_str(), nullptr);
    auto cardParams = [&](const std::string& sub, const std::string& build) {
        const std::wstring dir = base + L"\\" + Utf8ToWide(sub);
        CreateDirectoryW(dir.c_str(), nullptr);
        return json{{"build", build}, {"test", "cmd /c exit 0"}, {"cwd", WideToUtf8(dir)}}.dump();
    };
    auto stateOf = [](TaskQueueManager& tqm, const std::string& dirId) {
        return tqm.DirectionState(dirId).value("state", std::string());
    };

    // 1. A forced success starts the card after it exactly once; a forced failure starts nothing.
    {
        TestHarness h;
        std::string err;
        const json t = json::parse(h.tqm.TaskCreate("R7 force", "check", "", "", err, r7Defaults), nullptr, false);
        const std::string tid = t.value("id", std::string());
        const json a = json::parse(h.tqm.CardAdd(tid, "a", "A", "body", {}, "card",
                                                 cardParams("a", "cmd /c exit 0"), "", err), nullptr, false);
        const json b = json::parse(h.tqm.CardAdd(tid, "b", "B", "body", {"a"}, "card",
                                                 cardParams("b", "cmd /c echo b-build>>b.txt"), "", err),
                                   nullptr, false);
        const json c = json::parse(h.tqm.CardAdd(tid, "c", "C", "body", {}, "card",
                                                 cardParams("c", "cmd /c exit 0"), "", err), nullptr, false);
        const json d = json::parse(h.tqm.CardAdd(tid, "d", "D", "body", {"c"}, "card",
                                                 cardParams("d", "cmd /c echo d-build>>d.txt"), "", err),
                                   nullptr, false);
        const std::string dirA = a.value("directionId", std::string());
        const std::string dirB = b.value("directionId", std::string());
        const std::string dirC = c.value("directionId", std::string());
        const std::string dirD = d.value("directionId", std::string());
        Check(!tid.empty() && !dirA.empty() && !dirB.empty() && !dirC.empty() && !dirD.empty(),
              "R7 force: task and cards created: " + err);

        const json fa = json::parse(h.btm->ForceDirectionState(dirA, "succeeded", "", "test", false, err, tid,
                                                               "test"), nullptr, false);
        Check(fa.value("ok", false), "R7 force: forcing a to succeeded is accepted: " + err);
        const int64_t end = GetTickCount64() + 20000;
        while (GetTickCount64() < end && stateOf(h.tqm, dirB) != "succeeded") Sleep(100);
        Check(stateOf(h.tqm, dirB) == "succeeded",
              "R7 force: card b starts and succeeds after a is forced to succeeded (state=" +
                  stateOf(h.tqm, dirB) + ")");
        Check(CountLinesWith(base + L"\\b\\b.txt", "b-build") == 1,
              "R7 force: card b starts exactly once after the forced success");

        const json fc = json::parse(h.btm->ForceDirectionState(dirC, "failed", "", "test", false, err, tid,
                                                               "test"), nullptr, false);
        Check(fc.value("ok", false), "R7 force: forcing c to failed is accepted: " + err);
        Sleep(3000);
        Check(stateOf(h.tqm, dirD) == "planned",
              "R7 force: a forced failure starts nothing (card d state=" + stateOf(h.tqm, dirD) + ")");
        Check(CountLinesWith(base + L"\\d\\d.txt", "d-build") == 0,
              "R7 force: card d did not run after the forced failure");
    }

    // 1b. A triage decision that closes a card as a success starts the card after it exactly once.
    {
        TestHarness h;
        std::string err;
        const json t = json::parse(h.tqm.TaskCreate("R7 triage ack", "check", "", "", err, r7Defaults), nullptr, false);
        const std::string tid = t.value("id", std::string());
        const json a = json::parse(h.tqm.CardAdd(tid, "a", "A", "body", {}, "card",
                                                 cardParams("t1a", "cmd /c exit 0"), "", err), nullptr, false);
        const json b = json::parse(h.tqm.CardAdd(tid, "b", "B", "body", {"a"}, "card",
                                                 cardParams("t1b", "cmd /c echo t1b-build>>t1b.txt"), "", err),
                                   nullptr, false);
        const std::string dirA = a.value("directionId", std::string());
        const std::string dirB = b.value("directionId", std::string());
        Check(!tid.empty() && !dirA.empty() && !dirB.empty(), "R7 triage ack: task and cards created: " + err);

        TriageManager tm(h.pm, h.tqm, h.btm.get());
        json triageCard = {
            {"key", "dir:" + dirA},
            {"id", "card-r7-triage-ack"},
            {"kind", "direction_failure"},
            {"state", "pending"},
            {"target", {{"directionId", dirA}, {"taskId", tid}}},
            {"candidates", json::array({
                {{"id", "ack"}, {"name", "Acknowledge"}, {"safe", true}},
                {{"id", "ignore"}, {"name", "Ignore"}, {"safe", true}}
            })}
        };
        const std::string cardId = tm.AddCard(triageCard);
        Check(!cardId.empty(), "R7 triage ack: AddCard succeeded: " + cardId);
        const json decided = json::parse(tm.Decide(cardId, "ack", "closed by triage", json::object(), "human"),
                                         nullptr, false);
        Check(decided.value("ok", false), "R7 triage ack: the ack decision is accepted");

        const int64_t end = GetTickCount64() + 20000;
        while (GetTickCount64() < end && stateOf(h.tqm, dirB) != "succeeded") Sleep(100);
        Check(stateOf(h.tqm, dirA) == "closed", "R7 triage ack: card a is closed (state=" + stateOf(h.tqm, dirA) + ")");
        Check(stateOf(h.tqm, dirB) == "succeeded",
              "R7 triage ack: card b starts and succeeds after the triage success (state=" +
                  stateOf(h.tqm, dirB) + ")");
        Check(CountLinesWith(base + L"\\t1b\\t1b.txt", "t1b-build") == 1,
              "R7 triage ack: card b starts exactly once after the triage success");
    }

    // 1c. --after-planned cards stay planned after a forced success and after a triage success.
    {
        TestHarness h;
        std::string err;
        const json t = json::parse(h.tqm.TaskCreate("R7 planned", "check", "", "", err, r7Defaults), nullptr, false);
        const std::string tid = t.value("id", std::string());
        const json a = json::parse(h.tqm.CardAdd(tid, "a", "A", "body", {}, "card",
                                                 cardParams("p1a", "cmd /c exit 0"), "", err), nullptr, false);
        const json p = json::parse(h.tqm.CardAdd(tid, "p", "P", "body", {"a"}, "card",
                                                 cardParams("p1p", "cmd /c echo p1p-build>>p1p.txt"), "", err, false),
                                   nullptr, false);
        const json c = json::parse(h.tqm.CardAdd(tid, "c", "C", "body", {}, "card",
                                                 cardParams("p1c", "cmd /c exit 0"), "", err), nullptr, false);
        const json q = json::parse(h.tqm.CardAdd(tid, "q", "Q", "body", {"c"}, "card",
                                                 cardParams("p1q", "cmd /c echo p1q-build>>p1q.txt"), "", err, false),
                                   nullptr, false);
        const std::string dirA = a.value("directionId", std::string());
        const std::string dirP = p.value("directionId", std::string());
        const std::string dirC = c.value("directionId", std::string());
        const std::string dirQ = q.value("directionId", std::string());
        Check(!tid.empty() && !dirA.empty() && !dirP.empty() && !dirC.empty() && !dirQ.empty(),
              "R7 planned: task and cards created: " + err);

        const json fa = json::parse(h.btm->ForceDirectionState(dirA, "succeeded", "", "test", false, err, tid,
                                                               "test"), nullptr, false);
        Check(fa.value("ok", false), "R7 planned: forcing a to succeeded is accepted: " + err);
        Sleep(3000);
        Check(stateOf(h.tqm, dirP) == "planned",
              "R7 planned: after a forced success the --after-planned card stays planned (state=" +
                  stateOf(h.tqm, dirP) + ")");
        Check(CountLinesWith(base + L"\\p1p\\p1p.txt", "p1p-build") == 0,
              "R7 planned: the --after-planned card did not run after a forced success");

        TriageManager tm(h.pm, h.tqm, h.btm.get());
        json triageCard = {
            {"key", "dir:" + dirC},
            {"id", "card-r7-planned-ack"},
            {"kind", "direction_failure"},
            {"state", "pending"},
            {"target", {{"directionId", dirC}, {"taskId", tid}}},
            {"candidates", json::array({
                {{"id", "ack"}, {"name", "Acknowledge"}, {"safe", true}},
                {{"id", "ignore"}, {"name", "Ignore"}, {"safe", true}}
            })}
        };
        const std::string cardId = tm.AddCard(triageCard);
        Check(!cardId.empty(), "R7 planned: AddCard succeeded: " + cardId);
        const json decided = json::parse(tm.Decide(cardId, "ack", "closed by triage", json::object(), "human"),
                                         nullptr, false);
        Check(decided.value("ok", false), "R7 planned: the ack decision is accepted");
        Sleep(3000);
        Check(stateOf(h.tqm, dirQ) == "planned",
              "R7 planned: after a triage success the --after-planned card stays planned (state=" +
                  stateOf(h.tqm, dirQ) + ")");
        Check(CountLinesWith(base + L"\\p1q\\p1q.txt", "p1q-build") == 0,
              "R7 planned: the --after-planned card did not run after a triage success");
    }

    // 1d. A card forced to closed with result succeeded starts the card after it exactly once.
    {
        TestHarness h;
        std::string err;
        const json t = json::parse(h.tqm.TaskCreate("R7 forced closed", "check", "", "", err, r7Defaults), nullptr, false);
        const std::string tid = t.value("id", std::string());
        const json a = json::parse(h.tqm.CardAdd(tid, "a", "A", "body", {}, "card",
                                                 cardParams("fc1a", "cmd /c exit 0"), "", err), nullptr, false);
        const json b = json::parse(h.tqm.CardAdd(tid, "b", "B", "body", {"a"}, "card",
                                                 cardParams("fc1b", "cmd /c echo fc1b-build>>fc1b.txt"), "", err),
                                   nullptr, false);
        const std::string dirA = a.value("directionId", std::string());
        const std::string dirB = b.value("directionId", std::string());
        Check(!tid.empty() && !dirA.empty() && !dirB.empty(), "R7 forced closed: task and cards created: " + err);

        const json fa = json::parse(h.btm->ForceDirectionState(dirA, "closed", "succeeded", "test", false, err, tid,
                                                               "test"), nullptr, false);
        Check(fa.value("ok", false), "R7 forced closed: forcing a to closed/succeeded is accepted: " + err);
        const int64_t end = GetTickCount64() + 20000;
        while (GetTickCount64() < end && stateOf(h.tqm, dirB) != "succeeded") Sleep(100);
        Check(stateOf(h.tqm, dirB) == "succeeded",
              "R7 forced closed: card b starts and succeeds after a is closed as succeeded (state=" +
                  stateOf(h.tqm, dirB) + ")");
        Check(CountLinesWith(base + L"\\fc1b\\fc1b.txt", "fc1b-build") == 1,
              "R7 forced closed: card b starts exactly once");
    }

    // 2. A card closed while its tree waits for an answer does not go on, stays closed with the
    //    given result, and stays closed after a restart of the core.
    {
        std::string tid, dirE, btE;
        {
            TestHarness h;
            std::string err;
            const json t = json::parse(h.tqm.TaskCreate("R7 waiting close", "check", "", "", err, r7Defaults),
                                       nullptr, false);
            tid = t.value("id", std::string());
            const json e = json::parse(h.tqm.CardAdd(tid, "e", "E", "body", {}, "card",
                                                     cardParams("e", "cmd /c exit 1"), "", err), nullptr, false);
            dirE = e.value("directionId", std::string());
            btE = "card-" + tid + "-e";
            Check(!tid.empty() && !dirE.empty(), "R7 waiting close: task and card created: " + err);
            h.btm->CardRun(tid, "e", false, 1, false);
            bool waiting = false;
            const int64_t end = GetTickCount64() + 30000;
            while (GetTickCount64() < end) {
                const json tree = json::parse(h.btm->Get(btE), nullptr, false);
                if (tree.is_object() && tree.value("state", std::string()) == "waitForLLM(SV)") {
                    waiting = true;
                    break;
                }
                Sleep(100);
            }
            Check(waiting, "R7 waiting close: the failed card waits for the supervisor");
            err.clear();
            const json cl = json::parse(h.btm->CloseDirection(dirE, "failed", "closed by hand", err, tid),
                                        nullptr, false);
            Check(cl.value("ok", false), "R7 waiting close: the card is closed while it waits: " + err);
            Sleep(3000);
            const json tree = json::parse(h.btm->Get(btE), nullptr, false);
            Check(tree.value("state", std::string()) == "cancelled",
                  "R7 waiting close: the tree wait ends with the close (state=" +
                      tree.value("state", std::string()) + ")");
            Check(stateOf(h.tqm, dirE) == "closed",
                  "R7 waiting close: the card stays closed (state=" + stateOf(h.tqm, dirE) + ")");
            Check(h.tqm.DirectionState(dirE).value("result", std::string()) == "failed",
                  "R7 waiting close: the card is closed with the given result failed");
        }
        {
            TestHarness h2;
            Sleep(1000);
            const json tree = json::parse(h2.btm->Get(btE), nullptr, false);
            Check(tree.value("state", std::string()) == "cancelled",
                  "R7 waiting close: after a restart the closed card does not wait or escalate again");
            Check(stateOf(h2.tqm, dirE) == "closed",
                  "R7 waiting close: after a restart the card is still closed (state=" + stateOf(h2.tqm, dirE) + ")");
            Check(h2.tqm.DirectionState(dirE).value("result", std::string()) == "failed",
                  "R7 waiting close: after a restart the card is still closed with result failed");
        }
    }
    RemoveDirRecursive(base);
}

void RunAll() {
    bt_test::FakeEngineCatalog catalog;
    RunAfterCardStartChecks();
    RunDecisionChecks();
    RunTrackerChecks();
    RunSaveLoadCheck(catalog);
    RunTreeDeliveryChecks(catalog);
    RunStallWakeChecks(catalog);
    RunEscalateReasonSaveCheck(catalog);
    RunWaitCauseChecks();
    RunManagerStallChecks();
    RunUndeliveredChecks();
    RunQueuePauseReasonCheck();
    RunEngineLimitWaitCheck();
    RunTreeWaitingCheck();
    RunRestartQueueRuleChecks();
    RunResumeAnswerChecks();
    RunPlannedRestartChecks();
    RunCardRunPlannedChecks();
    RunRestartRetryCheck();
    RunWaitReasonTextChecks();
}

} // namespace stall_checks

static const std::string kCardFallbackParams = R"({"escalateFallback":{"afterSec":300}})";

int main() {
    wchar_t tempBase[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempBase);
    std::wstring tempDirW = std::wstring(tempBase) + L"pc_bt_int_smoke_" + std::to_wstring(GetCurrentProcessId());
    RemoveDirRecursive(tempDirW);
    CreateDirectoryW(tempDirW.c_str(), nullptr);
    SetDataDirectoryOverride(tempDirW);
    std::string tempDirUtf8 = WideToUtf8(tempDirW);

    // Prepare custom worker script and engines.json in the data directory.
    std::wstring workerBatW = tempDirW + L"\\mock_worker.bat";
    std::string workerBatContent =
        "@echo off\r\n"
        "if \"%MOCK_WORKER_BAD_SCHEMA%\"==\"1\" (\r\n"
        "    echo {\"wrong_key\":\"nope\"} > \"%PC_BT_RESULT_FILE%\"\r\n"
        "    echo Worker produced invalid schema\r\n"
        "    exit /b 0\r\n"
        ")\r\n"
        "echo {\"target\":\"module_alpha\",\"count\":7} > \"%PC_BT_RESULT_FILE%\"\r\n"
        "echo Worker analyzed module_alpha\r\n"
        "exit /b 0\r\n";
    WriteFileAtomicWide(workerBatW, workerBatContent);

    std::string workerCmd = QuoteCommandArg(WideToUtf8(workerBatW)) + " --model {model} --prompt {prompt}";
    json enginesJson = {
        {"default", "test-worker"},
        {"engines", {
            {"test-worker", {
                {"command", workerCmd},
                {"models", json::array({"test-m1"})},
                {"defaultModel", "test-m1"}
            }}
        }}
    };
    WriteFileAtomicWide(tempDirW + L"\\engines.json", enginesJson.dump(2));

    {
        TestHarness h;

        // 1. Action happy path: sequence of two cmd /c jobs + fileNewer condition
        {
            std::wstring step1OutW = tempDirW + L"\\step1_out.txt";
            std::wstring step2OutW = tempDirW + L"\\step2_out.txt";
            DeleteFileW(step1OutW.c_str());
            DeleteFileW(step2OutW.c_str());

            json btDef = {
                {"id", "bt-action-happy"},
                {"summary", "Action happy path"},
                {"cwd", tempDirUtf8},
                {"notifyFile", "notify_happy.json"},
                {"root", {
                    {"type", "sequence"},
                    {"children", json::array({
                        {
                            {"type", "job"},
                            {"id", "step1"},
                            {"summary", "Create step1_out.txt"},
                            {"command", "cmd.exe /c echo HELLO_STEP1 > step1_out.txt"},
                            {"timeoutSec", 30}
                        },
                        {
                            {"type", "fileNewer"},
                            {"id", "check_step1"},
                            {"path", "step1_out.txt"},
                            {"than", "${step1.start}"}
                        },
                        {
                            {"type", "job"},
                            {"id", "step2"},
                            {"summary", "Create step2_out.txt"},
                            {"command", "cmd.exe /c echo HELLO_STEP2 > step2_out.txt"},
                            {"timeoutSec", 30}
                        }
                    })}
                }}
            };

            json valResp = json::parse(h.btm->Validate(btDef.dump()), nullptr, false);
            Check(valResp.value("ok", false) && valResp.value("valid", false),
                  "Validate accepts bt-action-happy");

            json startResp = json::parse(h.btm->Start(btDef.dump()), nullptr, false);
            Check(startResp.value("ok", false), "Start bt-action-happy ok");

            json waitShort = json::parse(h.btm->Wait("bt-action-happy", 0, 0), nullptr, false);
            if (waitShort.value("state", "") == "running") {
                Check(waitShort.value("timedOut", false) && !waitShort.contains("tree") &&
                          !waitShort.contains("compact") && waitShort.contains("version"),
                      "Wait timeout while running returns a light reply: " + waitShort.dump());
            }

            json waitResp = json::parse(h.btm->Wait("bt-action-happy", 0, 15000), nullptr, false);
            Check(waitResp.value("ok", false) && waitResp.value("state", "") == "succeeded",
                  "Wait bt-action-happy reached succeeded (got " + waitResp.value("state", "") + ")");

            Check(FileExistsW(step1OutW) && FileExistsW(step2OutW),
                  "both step1_out.txt and step2_out.txt created");
            Check(FileExistsW(BtManager::GetBtStateFileWide("bt-action-happy")),
                  "state file exists on disk for bt-action-happy");
            Check(FileExistsW(BtManager::GetBtEventsFileWide("bt-action-happy")),
                  "events jsonl exists on disk for bt-action-happy");
            std::string eventsContent = ReadFileUtf8Wide(BtManager::GetBtEventsFileWide("bt-action-happy"));
            Check(eventsContent.find("btSucceeded") != std::string::npos,
                  "bt-action-happy events file contains btSucceeded");
            Check(FileExistsW(tempDirW + L"\\notify_happy.json"),
                  "notifyFile written on btSucceeded");
        }

        // 2. Failure + Retry: job exits non-zero, fix file created, Retry(id, fromNode) re-runs only failed node
        {
            std::wstring count1FileW = tempDirW + L"\\run_first.txt";
            std::wstring fixFileW = tempDirW + L"\\fix_ready.flag";
            DeleteFileW(count1FileW.c_str());
            DeleteFileW(fixFileW.c_str());

            json btDef = {
                {"id", "bt-fail-retry"},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "sequence"},
                    {"children", json::array({
                        {
                            {"type", "job"},
                            {"id", "first"},
                            {"summary", "First step"},
                            {"command", "cmd.exe /c echo FIRST >> run_first.txt"},
                            {"timeoutSec", 30}
                        },
                        {
                            {"type", "job"},
                            {"id", "flaky"},
                            {"summary", "Needs fix_ready.flag"},
                            {"command", "cmd.exe /c if exist fix_ready.flag (exit 0) else (exit 1)"},
                            {"timeoutSec", 30}
                        }
                    })}
                }}
            };

            h.btm->Start(btDef.dump());
            json waitFail = json::parse(h.btm->Wait("bt-fail-retry", 0, 15000), nullptr, false);
            Check(waitFail.value("state", "") == "failed",
                  "bt-fail-retry failed when fix_ready.flag missing");

            // Create the fix file and retry from 'flaky'
            WriteFileAtomicWide(fixFileW, "fixed");
            json retryResp = json::parse(h.btm->Retry("bt-fail-retry", "flaky", false), nullptr, false);
            Check(retryResp.value("ok", false), "Retry bt-fail-retry from flaky ok");

            json waitOk = json::parse(h.btm->Wait("bt-fail-retry", 0, 15000), nullptr, false);
            Check(waitOk.value("state", "") == "succeeded",
                  "bt-fail-retry reached succeeded after Retry");

            // Verify 'first' only ran once
            int firstRuns = waitOk["tree"]["root"]["children"][0]["status"].value("runs", 0);
            int flakyRuns = waitOk["tree"]["root"]["children"][1]["status"].value("runs", 0);
            Check(firstRuns == 1 && flakyRuns == 2,
                  "first ran once (1) and flaky ran twice (2) after Retry");
        }

        // 3. Worker node with custom engine: outputSchema passes, <node>.output.* and <node>.result populated
        {
            std::wstring verifyOutW = tempDirW + L"\\worker_verify.txt";
            DeleteFileW(verifyOutW.c_str());

            json btDef = {
                {"id", "bt-worker-ok"},
                {"cwd", tempDirUtf8},
                {"vars", {{"long_note", std::string(300, 'x')}}},
                {"root", {
                    {"type", "sequence"},
                    {"children", json::array({
                        {
                            {"type", "worker"},
                            {"id", "w1"},
                            {"engine", "test-worker"},
                            {"model", "test-m1"},
                            {"summary", "Analyze target"},
                            {"prompt", "Analyze the codebase and write structured output."},
                            {"timeoutSec", 60},
                            {"outputSchema", {
                                {"type", "object"},
                                {"required", json::array({"target", "count"})},
                                {"properties", {
                                    {"target", {{"type", "string"}}},
                                    {"count", {{"type", "integer"}}}
                                }}
                            }}
                        },
                        {
                            {"type", "job"},
                            {"id", "use_out"},
                            {"summary", "Use ${w1.output.target}:${w1.output.count}"},
                            {"command", "cmd.exe /c echo TARGET=${w1.output.target} COUNT=${w1.output.count} > worker_verify.txt"},
                            {"timeoutSec", 30}
                        }
                    })}
                }}
            };

            json startW = json::parse(h.btm->Start(btDef.dump()), nullptr, false);
            Check(startW.value("ok", false), "Start bt-worker-ok ok");

            json waitW = json::parse(h.btm->Wait("bt-worker-ok", 0, 15000), nullptr, false);
            Check(waitW.value("state", "") == "succeeded",
                  "bt-worker-ok succeeded (got " + waitW.value("state", "") + ", detail=" + waitW.value("detail", "") + ")");

            const json& vars = waitW["tree"]["vars"];
            Check(vars.value("w1.output.target", "") == "module_alpha" &&
                  vars.value("w1.output.count", "") == "7",
                  "w1.output.target and w1.output.count populated in vars");
            Check(vars.value("w1.result", "").find("Worker analyzed module_alpha") != std::string::npos,
                  "w1.result populated from worker output");

            // bt_wait cuts long variable values; bt_get returns them in full.
            const std::string trimmed = vars.value("long_note", "");
            Check(trimmed.size() < 300 && trimmed.find("truncated, 300 bytes") != std::string::npos,
                  "bt_wait trims long variable values: " + trimmed);
            json getW = json::parse(h.btm->Get("bt-worker-ok", false), nullptr, false);
            Check(getW["tree"]["vars"].value("long_note", "") == std::string(300, 'x'),
                  "bt_get returns full variable values");

            // The worker sees the node's outputSchema in its instructions file.
            std::string w1Job;
            const json& w1Jobs = getW["tree"]["root"]["children"][0]["status"]["jobs"];
            if (w1Jobs.is_array() && !w1Jobs.empty()) w1Job = w1Jobs.back().get<std::string>();
            std::string instr = ReadFileUtf8Wide(
                TaskQueueManager::GetInstructionsFileWide(getW.value("taskqueue", ""), w1Job, 1));
            Check(instr.find("Required result file") != std::string::npos &&
                      instr.find("PC_BT_RESULT_FILE") != std::string::npos &&
                      instr.find("\"count\"") != std::string::npos,
                  "worker instructions include the outputSchema: " + instr);
            std::string verifyContent = ReadFileUtf8Wide(verifyOutW);
            Check(verifyContent.find("module_alpha") != std::string::npos &&
                  verifyContent.find("7") != std::string::npos,
                  "next node expanded ${w1.output.target} and ${w1.output.count}");
        }

        // 4. Worker outputSchema failure: worker exits 0 with missing required fields -> outputInvalid
        {
            json btDef = {
                {"id", "bt-worker-bad-schema"},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "worker"},
                    {"id", "wbad"},
                    {"engine", "test-worker"},
                    {"model", "test-m1"},
                    {"summary", "Bad schema worker"},
                    {"prompt", "Produce bad schema."},
                    {"timeoutSec", 60},
                    {"env", {{"MOCK_WORKER_BAD_SCHEMA", "1"}}},
                    {"outputSchema", {
                        {"type", "object"},
                        {"required", json::array({"target", "count"})},
                        {"properties", {
                            {"target", {{"type", "string"}}},
                            {"count", {{"type", "integer"}}}
                        }}
                    }}
                }}
            };

            h.btm->Start(btDef.dump());
            json waitBad = json::parse(h.btm->Wait("bt-worker-bad-schema", 0, 15000), nullptr, false);
            Check(waitBad.value("state", "") == "failed" && waitBad.value("detail", "").rfind("outputInvalid: ", 0) == 0,
                  "worker with invalid schema fails with outputInvalid (got state=" +
                  waitBad.value("state", "") + ", detail=" + waitBad.value("detail", "") + ")");
        }

        // 5. Escalation round-trip: writes <node>.1.json and <node>.1.md, Wait returns immediately, Resume completes
        {
            json btDef = {
                {"id", "bt-esc-roundtrip"},
                {"intent", "Test escalation lifecycle"},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "sequence"},
                    {"children", json::array({
                        {
                            {"type", "escalate"},
                            {"id", "gate"},
                            {"question", "Proceed with deployment?"},
                            {"guidance", "Choose ship or abort"},
                            {"expect", json::array({"ship", "abort"})},
                            {"timeoutSec", 300}
                        },
                        {
                            {"type", "job"},
                            {"id", "after_gate"},
                            {"summary", "Decision was ${gate.answer} via ${chosen_env}"},
                            {"command", "cmd.exe /c echo DECIDED_${gate.answer}_${chosen_env}"},
                            {"timeoutSec", 30}
                        }
                    })}
                }}
            };

            h.btm->Start(btDef.dump());
            json waitEsc = json::parse(h.btm->Wait("bt-esc-roundtrip", 0, 5000), nullptr, false);
            Check(waitEsc.value("state", "") == "waitForLLM(SV)",
                  "Wait returned immediately with state waitForLLM(SV)");
            Check(waitEsc.contains("escalation") &&
                  waitEsc["escalation"].value("question", "") == "Proceed with deployment?",
                  "Wait response includes escalation packet");

            std::wstring escJsonW = BtManager::GetBtEscalationFileWide("bt-esc-roundtrip", "gate", 1, L".json");
            std::wstring escMdW = BtManager::GetBtEscalationFileWide("bt-esc-roundtrip", "gate", 1, L".md");
            Check(FileExistsW(escJsonW) && FileExistsW(escMdW),
                  "escalation packet files gate.1.json and gate.1.md written to disk");

            json resumeResp = json::parse(
                h.btm->Resume("bt-esc-roundtrip", "gate", "ship", "All checks green", R"({"chosen_env":"prod"})"),
                nullptr, false);
            Check(resumeResp.value("ok", false), "Resume bt-esc-roundtrip ok");

            json waitDone = json::parse(h.btm->Wait("bt-esc-roundtrip", 0, 15000), nullptr, false);
            Check(waitDone.value("state", "") == "succeeded",
                  "bt-esc-roundtrip reached succeeded after Resume");
            Check(waitDone["tree"]["vars"].value("gate.answer", "") == "ship" &&
                  waitDone["tree"]["vars"].value("chosen_env", "") == "prod",
                  "gate.answer and extra vars set by Resume");
        }

        // 6. WaitMany: one call reports every ready tree; seen versions do not return again.
        {
            auto escTree = [&](const std::string& id) {
                return json{
                    {"id", id},
                    {"intent", "WaitMany test"},
                    {"cwd", tempDirUtf8},
                    {"root", {
                        {"type", "sequence"},
                        {"children", json::array({
                            {{"type", "escalate"}, {"id", "gate"}, {"question", "Go?"},
                             {"expect", json::array({"go"})}, {"timeoutSec", 300}},
                            {{"type", "job"}, {"id", "after"}, {"summary", "after gate"},
                             {"command", "cmd.exe /c echo WM_DONE"}, {"timeoutSec", 30}}
                        })}
                    }}
                };
            };
            h.btm->Start(escTree("bt-wm-a").dump());
            h.btm->Start(escTree("bt-wm-b").dump());
            const std::vector<std::string> ids = {"bt-wm-a", "bt-wm-b", "bt-wm-missing"};

            // Both trees escalate; one call must list both (polling until both have reached it).
            json r1;
            for (int i = 0; i < 50; ++i) {
                r1 = json::parse(h.btm->WaitMany(ids, "", {}, 5000), nullptr, false);
                if (r1.value("ready", json::array()).size() == 2) break;
                Sleep(100);
            }
            Check(r1.value("ok", false) && r1["ready"].size() == 2,
                  "WaitMany lists both escalated trees in ready");
            Check(r1["ready"].size() == 2 && r1["ready"][0].contains("escalation") &&
                  r1["ready"][0].value("reason", "") == "waitForLLM(SV)",
                  "WaitMany ready entries carry reason and escalation packet");
            Check(r1["missing"].size() == 1 && r1["missing"][0] == "bt-wm-missing",
                  "WaitMany reports unknown ids in missing");

            std::map<std::string, uint64_t> since;
            for (const auto& e : r1["ready"]) since[e.value("id", "")] = e.value("version", 0ull);

            // Nothing changed: times out with a small reply.
            json r2 = json::parse(h.btm->WaitMany(ids, "", since, 200), nullptr, false);
            Check(r2.value("timedOut", false) && r2["ready"].empty() && r2["others"].size() == 2,
                  "WaitMany times out when every tree is at a seen version");

            // Resume a; it finishes and is reported once.
            h.btm->Resume("bt-wm-a", "gate", "go", "test", "");
            bool aDone = false;
            bool bReturned = false;
            for (int i = 0; i < 50 && !aDone; ++i) {
                json r3 = json::parse(h.btm->WaitMany(ids, "", since, 15000), nullptr, false);
                for (const auto& e : r3.value("ready", json::array())) {
                    const std::string rid = e.value("id", "");
                    if (rid == "bt-wm-b") bReturned = true;
                    if (rid != "bt-wm-a") continue;
                    since["bt-wm-a"] = e.value("version", 0ull);
                    if (e.value("state", "") == "succeeded") aDone = true;
                }
            }
            Check(aDone, "WaitMany returns the resumed tree once it succeeds");
            Check(!bReturned, "WaitMany does not return the still-waiting tree at a seen version");

            json r4 = json::parse(h.btm->WaitMany(ids, "", since, 200), nullptr, false);
            Check(r4.value("timedOut", false) && r4["ready"].empty(),
                  "WaitMany does not return a finished tree whose version was seen");

            // ids omitted: only trees not yet finished (b) are waited on, a is not reported.
            json r5 = json::parse(h.btm->WaitMany({}, "", since, 200), nullptr, false);
            bool hasA = false, hasB = false;
            for (const auto& k : {"ready", "others"}) {
                for (const auto& e : r5.value(k, json::array())) {
                    if (e.value("id", "") == "bt-wm-a") hasA = true;
                    if (e.value("id", "") == "bt-wm-b") hasB = true;
                }
            }
            Check(hasB && !hasA, "WaitMany without ids waits on live trees only");
        }
    }

    // 091-1: a timed-out dummy job with no events yields startup_hang and its diagnostic is
    // exposed as ${<node>.failureClass} and the other variables.
    {
        struct SimpleRunner : IBtJobRunner {
            std::string StartJob(const BtJobSpec& spec) override { return spec.proposedJobId; }
            void CancelJob(const std::string&) override {}
        } runner;

        TaskQueueFailureInput in;
        in.jobId = "hang-job";
        in.endKind = "timed_out";
        in.timeoutSec = 3600;
        in.elapsedSec = 3600;
        in.attempt = 1;
        in.maxAttempts = 3;
        in.command = "mock_worker";
        in.engine = "opencode";
        in.nowEpochSec = 1000;
        // events intentionally left empty: 0 events -> startup_hang
        TaskQueueFailureDiagnostic diag = ClassifyTaskQueueFailure(in);
        Check(diag.failureClass == "startup_hang", "091-1: 0-event timeout classifies as startup_hang");
        std::string diagJson = TaskQueueFailureDiagnosticToJson(diag);

        std::string def = R"({
            "id": "bt-fail-vars",
            "root": { "type": "job", "id": "x", "summary": "hang", "command": "hang", "timeoutSec": 3600 }
        })";
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, nullptr, err), "091-1: load BT: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("bt-fail-vars-x-1", false, -1, "", "", 2000, "", "", "timedOut", diagJson);

        Check(bt.GetVar("x.failureClass") == "startup_hang", "091-1: ${x.failureClass} is startup_hang");
        Check(bt.GetVar("x.failureSummary") == diag.summary, "091-1: ${x.failureSummary} from diagnostic");
        Check(bt.GetVar("x.likelyCauses") == "no_model,waiting_for_input",
              "091-1: ${x.likelyCauses} is the comma-separated cause ids");
        Check(bt.GetVar("x.suggestedAction") == diag.suggestedAction, "091-1: ${x.suggestedAction} from diagnostic");
        Check(bt.GetVar("x.engine").empty() && bt.GetVar("x.model").empty(),
              "091-1: plain job leaves ${x.engine}/${x.model} empty");

        // bt_get's compact tree text renders a failure condition's node/class/cause.
        TestHarness displayHarness;
        json dispDef = {
            {"id", "bt-fail-display"},
            {"root", {{"type", "sequence"}, {"children", json::array({
                {{"type", "failure"}, {"id", "fc"}, {"node", "never"},
                 {"class", "startup_hang"}, {"cause", "no_model"}},
                {{"type", "job"}, {"id", "never"}, {"summary", "n"},
                 {"command", "cmd.exe /c echo hi"}, {"timeoutSec", 30}}
            })}}}
        };
        displayHarness.btm->Start(dispDef.dump());
        json getResp = json::parse(displayHarness.btm->Get("bt-fail-display", false), nullptr, false);
        std::string compact = getResp.value("compact", "");
        Check(compact.find("startup_hang") != std::string::npos &&
              compact.find("no_model") != std::string::npos,
              "091-1: bt_get compact text shows failure class/cause");
    }

    // 103-1: BT direction record, job direction_id, and reuse of existing directionId.
    {
        TestHarness h;
        json btDef = {
            {"id", "bt-dir-103"},
            {"summary", "BT direction test"},
            {"root", {
                {"type", "job"},
                {"id", "step1"},
                {"summary", "echo step1"},
                {"command", "cmd.exe /c echo ok"},
                {"timeoutSec", 30}
            }}
        };
        json startResp = json::parse(h.btm->Start(btDef.dump()), nullptr, false);
        Check(startResp.value("ok", false), "103-1: BT starts");
        const std::string btDirId = startResp.value("directionId", std::string());
        Check(!btDirId.empty() && btDirId.rfind("dir_", 0) == 0,
              "103-1: BT gets a dir_ directionId");

        nlohmann::json dirRec;
        Check(h.tqm.DirectionGet(btDirId, dirRec) &&
                  dirRec.value("kind", std::string()) == "bt" &&
                  dirRec.value("btId", std::string()) == "bt-dir-103",
              "103-1: BT direction record stored with kind=bt and btId");

        json waitResp1 = json::parse(h.btm->Wait("bt-dir-103", 0, 8000), nullptr, false);
        Check(waitResp1.value("ok", false) && waitResp1.value("state", "") == "succeeded",
              "103-1: bt-dir-103 succeeds");
        std::string qErr;
        json listResp = json::parse(h.tqm.TaskQueueList("", "", 0, qErr, "", "bt-dir-103", true),
                                    nullptr, false);
        Check(listResp.value("ok", false) && listResp["jobs"].size() == 1 &&
                  listResp["jobs"][0].value("direction_id", std::string()) == btDirId,
              "103-1: BT job carries BT's direction_id");

        nlohmann::json dirWithBtState;
        Check(h.tqm.DirectionGet(btDirId, dirWithBtState) &&
                  dirWithBtState.value("btState", std::string()) == "succeeded" &&
                  dirWithBtState.value("state", std::string()) == "succeeded",
              "BT state is cached and the recomputed direction state is stored");
        Check(h.tqm.DirectionState(btDirId).value("state", std::string()) == "succeeded",
              "direction state reflects the BT state");
        DeleteFileW(BtManager::GetBtStateFileWide("bt-dir-103").c_str());
        Check(h.tqm.DirectionState(btDirId).value("state", std::string()) == "succeeded",
              "direction keeps the BT state after the state file is removed");

        // Reusing an explicit directionId in BT definition preserves it.
        json btDef2 = {
            {"id", "bt-dir-103-reuse"},
            {"directionId", btDirId},
            {"summary", "reused dir"},
            {"root", {
                {"type", "job"},
                {"id", "step2"},
                {"summary", "echo step2"},
                {"command", "cmd.exe /c echo ok"},
                {"timeoutSec", 30}
            }}
        };
        json startResp2 = json::parse(h.btm->Start(btDef2.dump()), nullptr, false);
        Check(startResp2.value("ok", false) &&
                  startResp2.value("directionId", std::string()) == btDirId,
              "103-1: BT reuses existing directionId");
        json waitResp2 = json::parse(h.btm->Wait("bt-dir-103-reuse", 0, 8000), nullptr, false);
        Check(waitResp2.value("ok", false) && waitResp2.value("state", "") == "succeeded",
              "103-1: bt-dir-103-reuse succeeds");
    }

    // 104-2: direction run, --ready, --max, dependency check, and task cardDefaults
    {
        TestHarness h;
        std::string tErr;
        const json initDefaults = {
            {"build", "cmd.exe /c echo BUILD_OLD"},
            {"test", "cmd.exe /c echo TEST_OLD"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };
        const json tcResp = json::parse(
            h.tqm.TaskCreate("Card run task", "Test 104-2", "", "", tErr, initDefaults.dump()),
            nullptr, false);
        Check(tcResp.value("ok", false), "104-2: TaskCreate with cardDefaults succeeds");
        const std::string taskId = tcResp.value("id", std::string());

        const json newDefaults = {
            {"build", "cmd.exe /c echo BUILD_OK > card_build_ok.flag"},
            {"test", "cmd.exe /c echo TEST_OK > card_test_ok.flag"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };
        const json tuResp = json::parse(
            h.tqm.TaskUpdate(taskId, true, "Card run task updated", false, "",
                             true, newDefaults.dump(), "", tErr),
            nullptr, false);
        Check(tuResp.value("ok", false) && tuResp["task"]["cardDefaults"]["build"].get<std::string>().find("BUILD_OK") != std::string::npos,
              "104-2: TaskUpdate updates cardDefaults");

        const json caResp = json::parse(
            h.tqm.CardAdd(taskId, "104-a", "Card A", "Implement A", {}, "card", "", "", tErr),
            nullptr, false);
        const json cbResp = json::parse(
            h.tqm.CardAdd(taskId, "104-b", "Card B", "Implement B", {"104-a"}, "card", "", "", tErr, false),
            nullptr, false);
        const json ccResp = json::parse(
            h.tqm.CardAdd(taskId, "104-c", "Card C", "Implement C", {}, "card", "", "", tErr),
            nullptr, false);
        Check(caResp.value("ok", false) && cbResp.value("ok", false) && ccResp.value("ok", false),
              "104-2: added 3 cards (104-b depends on 104-a)");
        const std::string dirA = caResp.value("directionId", std::string());

        // Waiting dependency must fail without --force
        const json blockedRun = json::parse(
            h.btm->CardRun(taskId, "104-b", false, 1, false), nullptr, false);
        Check(!blockedRun.value("ok", true) &&
                  blockedRun.value("error", std::string()).find("waiting") != std::string::npos,
              "104-2: running card with unsatisfied dependency fails");

        // --ready with default max=1 starts only 104-a
        const json ready1 = json::parse(
            h.btm->CardRun(taskId, "", true, 1, false), nullptr, false);
        Check(ready1.value("ok", false) && ready1["started"].is_array() &&
                  ready1["started"].size() == 1 &&
                  ready1["started"][0].value("number", std::string()) == "104-a" &&
                  ready1["started"][0].value("directionId", std::string()) == dirA,
              "104-2: direction run --ready --max 1 starts only 104-a");

        const std::string btA = ready1["started"][0].value("btId", std::string());
        nlohmann::json dirARec;
        Check(h.tqm.DirectionGet(dirA, dirARec) &&
                  dirARec.value("kind", std::string()) == "bt" &&
                  dirARec.value("btId", std::string()) == btA,
              "104-2: planned direction promoted to kind=bt with btId");

        const json dirAState = h.tqm.DirectionState(dirA);
        const std::string stA = dirAState.value("state", std::string());
        Check(stA == "running" || stA == "succeeded",
              "104-2: direction state after CardRun is running/succeeded (got " + stA + ")");

        const json waitA = json::parse(h.btm->Wait(btA, 0, 15000), nullptr, false);
        Check(waitA.value("ok", false) && waitA.value("state", std::string()) == "succeeded",
              "104-2: 104-a BT succeeds");
        Check(FileExistsW(tempDirW + L"\\card_build_ok.flag") &&
                  FileExistsW(tempDirW + L"\\card_test_ok.flag"),
              "104-2: task cardDefaults build & test commands executed");

        std::string qErr;
        const json qList = json::parse(
            h.tqm.TaskQueueList("", "", 0, qErr, "", btA, true), nullptr, false);
        Check(qList.value("ok", false) && qList["jobs"].is_array() && !qList["jobs"].empty(),
              "104-2: 104-a BT spawned jobs");
        bool allJobsHaveDirA = true;
        for (const auto& j : qList["jobs"]) {
            if (j.value("direction_id", std::string()) != dirA) allJobsHaveDirA = false;
        }
        Check(allJobsHaveDirA, "104-2: all jobs of 104-a BT belong to dirA");

        // Now 104-b and 104-c are both ready; --ready --max 2 starts both
        const json ready2 = json::parse(
            h.btm->CardRun(taskId, "", true, 2, false), nullptr, false);
        Check(ready2.value("ok", false) && ready2["started"].is_array() &&
                  ready2["started"].size() == 2,
              "104-2: direction run --ready --max 2 starts remaining 2 ready cards");
        for (const auto& s : ready2["started"]) {
            const std::string btId = s.value("btId", std::string());
            const json w = json::parse(h.btm->Wait(btId, 0, 15000), nullptr, false);
            Check(w.value("ok", false) && w.value("state", std::string()) == "succeeded",
                  "104-2: ready card " + s.value("number", std::string()) + " succeeds");
        }
    }

    // TK-01: "takeover" at a card's gate. The card stays running in the supervisor's hands, nothing of
    // it runs again, and the card behind it starts only when the card is closed as succeeded.
    {
        const json defaults = {
            {"build", "cmd.exe /c echo BUILD_OK"}, {"test", "cmd.exe /c echo TEST_OK"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };
        std::string taskId, btId, dir1, dir2;
        const auto state = [](TestHarness& h, const std::string& dir) {
            return h.tqm.DirectionState(dir).value("state", std::string());
        };
        const auto dir2Started = [&](TestHarness& h) {
            json rec;
            return h.tqm.DirectionGet(dir2, rec) && !rec.value("btId", std::string()).empty();
        };
        std::string def;
        {
            TestHarness h;
            std::string err;
            taskId = json::parse(h.tqm.TaskCreate("Takeover task", "", "", "", err, defaults.dump()), nullptr, false)
                         .value("id", std::string());
            dir1 = json::parse(h.tqm.CardAdd(taskId, "t1", "Card 1", "Body", {}, "card", "", "", err), nullptr, false)
                       .value("directionId", std::string());
            dir2 = json::parse(h.tqm.CardAdd(taskId, "t2", "Card 2", "Body", {"t1"}, "card", "", "", err), nullptr, false)
                       .value("directionId", std::string());
            btId = "card-" + taskId + "-t1";
            def = R"({"id":")" + btId + R"(","taskId":")" + taskId + R"(","directionId":")" + dir1 +
                  R"(","taskqueue":"bt-)" + btId + R"(","root":{"type":"sequence","children":[)"
                  R"({"type":"escalate","id":"gate","question":"Go on?","expect":["continue","stop","takeover"],"timeoutSec":600},)"
                  R"({"type":"job","id":"after_gate","summary":"s","command":"cmd.exe /c exit 0","timeoutSec":30}]}})";
            const json started = json::parse(h.btm->Start(def), nullptr, false);
            Check(started.value("ok", false) && started.value("directionId", std::string()) == dir1,
                  "TK-01: the tree runs on the card: " + started.dump());

            const std::string longText(DirectionStore::kReasonMaxBytes + 1, 'x');
            const json tooLong = json::parse(h.btm->Resume(btId, "gate", "takeover", longText, ""), nullptr, false);
            Check(!tooLong.value("ok", true) && state(h, dir1) != "running",
                  "TK-01: a rationale that cannot be recorded is refused and the gate still waits");

            const json taken = json::parse(h.btm->Resume(btId, "gate", "takeover", "I fix it myself", ""), nullptr, false);
            Check(taken.value("ok", false) && taken.value("takenOver", false) &&
                      taken.value("state", std::string()) == "cancelled",
                  "TK-01: the takeover answer ends the tree, not as succeeded: " + taken.dump());
            Check(state(h, dir1) == "running", "TK-01: the card shows running (" + state(h, dir1) + ")");
            h.btm->TriggerAutoRun(taskId);
            Check(!dir2Started(h) && state(h, dir2) == "planned", "TK-01: the next card does not start");
            const json jobs = json::parse(h.tqm.TaskQueueList("", "", 0, err, "", btId, true), nullptr, false);
            Check(jobs["jobs"].empty(), "TK-01: the step behind the gate did not run");
            Check(!json::parse(h.btm->Resume(btId, "gate", "takeover", "again", ""), nullptr, false).value("ok", true),
                  "TK-01: the same answer a second time is refused");
        }
        {
            // Core stopped between the two saves of a takeover: the card is marked, its tree still waits.
            std::string lateDir, lateBt;
            {
                TestHarness h;
                std::string err;
                lateDir = json::parse(h.tqm.CardAdd(taskId, "t9", "Card 9", "Body", {}, "card", "", "", err), nullptr, false)
                              .value("directionId", std::string());
                lateBt = "card-" + taskId + "-t9";
                const json started = json::parse(h.btm->Start(
                    R"({"id":")" + lateBt + R"(","taskId":")" + taskId + R"(","directionId":")" + lateDir +
                    R"(","root":{"type":"escalate","id":"gate","question":"Go on?","expect":["continue","stop"],"timeoutSec":600}})"),
                    nullptr, false);
                bool isCard = false;
                Check(started.value("ok", false) &&
                          h.tqm.DirectionTakeOverStarted(lateDir, "mine", "supervisor", isCard, err) && isCard,
                      "TK-01: half a takeover is on disk: " + err);
            }
            TestHarness h;
            const json tree = json::parse(h.btm->Get(lateBt, false), nullptr, false);
            Check(tree.value("state", std::string()) == "cancelled" && state(h, lateDir) == "running",
                  "TK-01: after a restart its tree has ended and the card is still taken over (" +
                      tree.value("state", std::string()) + ", " + state(h, lateDir) + ")");
        }
        {
            // A new core on the same files.
            TestHarness h;
            std::string err;
            Check(state(h, dir1) == "running", "TK-01: still running in the supervisor's hands after a restart");
            h.btm->TriggerAutoRun(taskId);
            Check(!dir2Started(h), "TK-01: the next card does not start after a restart either");
            for (const std::string& resp : {h.btm->Retry(btId, "", true), h.btm->Restart(btId),
                                            h.btm->Start(def), h.btm->CardRun(taskId, "t1", false, 1, true)}) {
                Check(!json::parse(resp, nullptr, false).value("ok", true) && state(h, dir1) == "running",
                      "TK-01: the worker cannot start again on the card: " + resp);
            }
            const json closed = json::parse(h.btm->CloseDirection(dir1, "succeeded", "done by hand", err, ""), nullptr, false);
            Check(closed.value("ok", false), "TK-01: the card can be closed: " + closed.dump());
            json rec;
            Check(h.tqm.DirectionGet(dir1, rec) && rec["takeover"].value("state", std::string()) == "done" &&
                      rec["takeover"].value("result", std::string()) == "succeeded",
                  "TK-01: the takeover record holds the result");
            Check(dir2Started(h), "TK-01: closing the card as succeeded starts the next card");
        }
    }
    // TK-01: `bt cancel` leaves a taken-over job and its record alone.
    {
        TestHarness h;
        std::string err;
        const std::string longRun = "cmd.exe /c ping -n 30 127.0.0.1 > nul";
        const json started = json::parse(h.btm->Start(
            R"({"id":"tk-job-bt","taskqueue":"tk-job-q","root":{"type":"parallel","children":[)"
            R"({"type":"job","id":"one","summary":"s","command":")" + longRun + R"(","timeoutSec":60},)"
            R"({"type":"job","id":"two","summary":"s","command":")" + longRun + R"(","timeoutSec":60}]}})"), nullptr, false);
        const auto jobs = [&] {
            return json::parse(h.tqm.TaskQueueList("", "", 0, err, "", "tk-job-bt", true), nullptr, false)["jobs"];
        };
        const auto jobNow = [&](const std::string& id) {
            const json doc = json::parse(h.tqm.TaskQueueGet(id, false, 0, err), nullptr, false);
            return doc.contains("job") ? doc["job"] : doc;
        };
        json list = jobs();
        Check(started.value("ok", false) && list.size() == 2, "TK-01: two jobs: " + list.dump());
        if (list.size() == 2) {
            const std::string mine = list[0].value("id", std::string());
            const std::string other = list[1].value("id", std::string());
            const auto hasPid = [&] {
                const json j = jobNow(mine);
                return j.value("state", std::string()) == "running" && j["attempts"].size() == 1 &&
                       j["attempts"][0].value("process_id", 0) > 0;
            };
            Check(stall_checks::PollUntil(hasPid, 8000), "TK-01: the job runs before it is taken over");
            h.tqm.TaskQueueTakeover(mine, "supervisor", "mine now", err);
            Check(err.empty(), "TK-01: a running job is taken over: " + err);
            // The end of the stopped process arrives later. It must not make a second job with this id.
            Check(stall_checks::PollUntil([&] {
                      const json j = jobNow(mine);
                      return j["attempts"].size() == 1 && !j["attempts"][0].value("end", std::string()).empty();
                  }, 8000) && jobNow(mine).value("state", std::string()) == "takenOver",
                  "TK-01: when its process has ended the job is still taken over: " + jobNow(mine).dump());
            h.btm->Cancel("tk-job-bt");
            Check(jobNow(mine).value("state", std::string()) == "takenOver" &&
                      jobNow(other).value("state", std::string()) == "cancelled",
                  "TK-01: bt cancel leaves the taken-over job alone and cancels the other");
            const json refused = json::parse(h.tqm.TaskQueueCancel(mine, err), nullptr, false);
            Check(!refused.value("ok", true) && refused.dump().find("taskqueue complete") != std::string::npos,
                  "TK-01: cancelling a taken-over job is refused with the way out: " + refused.dump());
            h.tqm.TaskQueueComplete(mine, "", "succeeded", "done", err);
            Check(err.empty(), "TK-01: the job can still be completed: " + err);
        }
    }

    // 104-3 (GC-05): a card whose build parameter is empty drops the build step (and its
    // catch wrapper), so only impl and test run and the card still succeeds. The literal
    // "<build command>" placeholder must never reach a process.
    {
        TestHarness h;
        std::string tErr;
        const json nbDefaults = {
            {"build", ""},
            {"test", "cmd.exe /c echo TEST_NOBUILD > card_nobuild_test.flag"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };
        const json tcResp = json::parse(
            h.tqm.TaskCreate("Card no-build task", "Test 104-3", "", "", tErr, nbDefaults.dump()),
            nullptr, false);
        Check(tcResp.value("ok", false), "104-3: TaskCreate with empty build parameter succeeds");
        const std::string taskId = tcResp.value("id", std::string());

        const json cResp = json::parse(
            h.tqm.CardAdd(taskId, "104-n", "Card N", "Implement N", {}, "card", "", "", tErr),
            nullptr, false);
        Check(cResp.value("ok", false), "104-3: added the card");

        const json readyResp = json::parse(
            h.btm->CardRun(taskId, "", true, 1, false), nullptr, false);
        Check(readyResp.value("ok", false) && readyResp["started"].is_array() &&
                  readyResp["started"].size() == 1,
              "104-3: the no-build card starts");
        const std::string btId = readyResp["started"][0].value("btId", std::string());

        const json w = json::parse(h.btm->Wait(btId, 0, 15000), nullptr, false);
        Check(w.value("ok", false) && w.value("state", std::string()) == "succeeded",
              "104-3: the card with an empty build parameter succeeds");
        Check(FileExistsW(tempDirW + L"\\card_nobuild_test.flag"),
              "104-3: the test step runs when build is empty");

        std::string qErr;
        const json qList = json::parse(
            h.tqm.TaskQueueList("", "", 0, qErr, "", btId, true), nullptr, false);
        bool sawPlaceholder = false;
        if (qList.value("ok", false) && qList["jobs"].is_array()) {
            for (const auto& j : qList["jobs"]) {
                const std::string cmd = j.value("command", std::string());
                if (cmd.find("<build command>") != std::string::npos ||
                    cmd.find("<test command>") != std::string::npos) {
                    sawPlaceholder = true;
                }
            }
        }
        Check(!sawPlaceholder, "104-3: no job runs a literal <build command>/<test command> placeholder");
    }

    // 104-5 (task_39 review 2): card time limits (buildTimeoutSec / testTimeoutSec) are validated
    // at every API entry point, and a valid value ends up as timeoutSec of the started card's step.
    {
        TestHarness h;
        std::string tErr;
        const json badTaskDefaults = json::parse(
            h.tqm.TaskCreate("Bad limit task", "Test 104-5", "", "", tErr, json{{"testTimeoutSec", "900"}}.dump()),
            nullptr, false);
        Check(!badTaskDefaults.value("ok", true),
              "104-5: TaskCreate rejects a string testTimeoutSec in cardDefaults");

        const json taskDefaults = {
            {"build", "cmd.exe /c echo BUILD_T > card_timeout_build.flag"},
            {"test", "cmd.exe /c echo TEST_T > card_timeout_test.flag"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };
        const json tcResp = json::parse(
            h.tqm.TaskCreate("Limit task", "Test 104-5", "", "", tErr, taskDefaults.dump()),
            nullptr, false);
        Check(tcResp.value("ok", false), "104-5: TaskCreate with valid cardDefaults succeeds");
        const std::string taskId = tcResp.value("id", std::string());

        const json tuBad = json::parse(
            h.tqm.TaskUpdate(taskId, false, "", false, "", true, json{{"buildTimeoutSec", 0}}.dump(), "", tErr),
            nullptr, false);
        Check(!tuBad.value("ok", true), "104-5: TaskUpdate rejects buildTimeoutSec 0 in cardDefaults");

        const json badCard = json::parse(
            h.tqm.CardAdd(taskId, "104-t0", "Bad card", "Body", {}, "card", R"({"buildTimeoutSec":0})", "", tErr),
            nullptr, false);
        Check(!badCard.value("ok", true), "104-5: CardAdd rejects buildTimeoutSec 0");

        const json goodCard = json::parse(
            h.tqm.CardAdd(taskId, "104-t1", "Good card", "Body", {}, "card",
                          R"({"buildTimeoutSec":1234,"testTimeoutSec":567})", "", tErr),
            nullptr, false);
        Check(goodCard.value("ok", false), "104-5: CardAdd accepts valid time limits");

        const json readyResp = json::parse(
            h.btm->CardRun(taskId, "", true, 1, false), nullptr, false);
        Check(readyResp.value("ok", false) && readyResp["started"].is_array() &&
                  readyResp["started"].size() == 1,
              "104-5: the card with time limits starts");
        const std::string btId = readyResp["started"][0].value("btId", std::string());

        // Finds the first object with the given id anywhere in the tree JSON.
        std::function<const json*(const json&, const std::string&)> findNode =
            [&](const json& n, const std::string& id) -> const json* {
            if (n.is_object()) {
                if (n.value("id", std::string()) == id) return &n;
                for (auto it = n.begin(); it != n.end(); ++it) {
                    if (const json* f = findNode(*it, id)) return f;
                }
            } else if (n.is_array()) {
                for (const auto& c : n) {
                    if (const json* f = findNode(c, id)) return f;
                }
            }
            return nullptr;
        };
        const json treeResp = json::parse(h.btm->Get(btId, false), nullptr, false);
        const json* buildNode = findNode(treeResp, "build");
        const json* testNode = findNode(treeResp, "test");
        Check(buildNode && buildNode->value("timeoutSec", 0) == 1234,
              "104-5: build step timeoutSec is the card's buildTimeoutSec");
        Check(testNode && testNode->value("timeoutSec", 0) == 567,
              "104-5: test step timeoutSec is the card's testTimeoutSec");

        const json w = json::parse(h.btm->Wait(btId, 0, 15000), nullptr, false);
        (void)w;
    }

    // 104-4 (GC-06): a card run stamps role=agent and card_id=<taskId>/<number> on its agent jobs
    // (read back from the job itself), while a job of a plain tree (no card) has no card_id.
    {
        TestHarness h;
        std::string tErr;
        const json cdDefaults = {
            {"build", ""},
            {"test", "cmd.exe /c echo TEST_CARDID > card_id_test.flag"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };
        const json tcResp = json::parse(
            h.tqm.TaskCreate("Card id task", "Test 104-4", "", "", tErr, cdDefaults.dump()),
            nullptr, false);
        Check(tcResp.value("ok", false), "104-4: TaskCreate succeeds");
        const std::string taskId = tcResp.value("id", std::string());

        const json cResp = json::parse(
            h.tqm.CardAdd(taskId, "GC-06", "Card G", "Implement G", {}, "card", "", "", tErr),
            nullptr, false);
        Check(cResp.value("ok", false), "104-4: added card GC-06");

        const json readyResp = json::parse(
            h.btm->CardRun(taskId, "", true, 1, false), nullptr, false);
        Check(readyResp.value("ok", false) && readyResp["started"].is_array() &&
                  readyResp["started"].size() == 1,
              "104-4: the card starts");
        const std::string cardBtId = readyResp["started"][0].value("btId", std::string());

        const json cw = json::parse(h.btm->Wait(cardBtId, 0, 15000), nullptr, false);
        Check(cw.value("ok", false) && cw.value("state", std::string()) == "succeeded",
              "104-4: the card BT succeeds");

        const std::string expectedCardId = taskId + "/GC-06";
        std::string qErr;
        const json cardJobs = json::parse(
            h.tqm.TaskQueueList("", "", 0, qErr, "", cardBtId, true), nullptr, false);
        int agentJobs = 0;
        int agentJobsWithCardId = 0;
        bool sawImplAgent = false;
        if (cardJobs.value("ok", false) && cardJobs["jobs"].is_array()) {
            for (const auto& j : cardJobs["jobs"]) {
                TaskQueueJob job;
                if (!h.tqm.GetJobSnapshot(j.value("id", std::string()), job)) continue;
                if (job.role != "agent") continue;
                ++agentJobs;
                if (job.cardId == expectedCardId) ++agentJobsWithCardId;
                if (j.contains("bt") && j["bt"].value("node", std::string()) == "impl") sawImplAgent = true;
            }
        }
        Check(agentJobs > 0 && agentJobsWithCardId == agentJobs,
              "104-4: every agent job of a card has card_id " + expectedCardId +
              " (agent jobs " + std::to_string(agentJobs) + ", with card_id " +
              std::to_string(agentJobsWithCardId) + ")");
        Check(sawImplAgent, "104-4: the impl job has role=agent");

        // A plain tree (no direction card) keeps card_id empty on its agent job.
        const json plainDef = {
            {"id", "bt-plain-worker"},
            {"cwd", tempDirUtf8},
            {"root", {
                {"type", "worker"},
                {"id", "pw1"},
                {"engine", "test-worker"},
                {"model", "test-m1"},
                {"summary", "Plain analyze"},
                {"prompt", "Analyze the codebase."},
                {"timeoutSec", 60}
            }}
        };
        const json plainStart = json::parse(h.btm->Start(plainDef.dump()), nullptr, false);
        Check(plainStart.value("ok", false), "104-4: plain tree starts");
        const json pw = json::parse(h.btm->Wait("bt-plain-worker", 0, 15000), nullptr, false);
        Check(pw.value("state", std::string()) == "succeeded",
              "104-4: plain tree succeeds (got " + pw.value("state", std::string()) + ")");

        const json plainJobs = json::parse(
            h.tqm.TaskQueueList("", "", 0, qErr, "", "bt-plain-worker", true), nullptr, false);
        int plainAgentJobs = 0;
        bool plainHasCardId = false;
        if (plainJobs.value("ok", false) && plainJobs["jobs"].is_array()) {
            for (const auto& j : plainJobs["jobs"]) {
                TaskQueueJob job;
                if (!h.tqm.GetJobSnapshot(j.value("id", std::string()), job)) continue;
                if (job.role != "agent") continue;
                ++plainAgentJobs;
                if (!job.cardId.empty()) plainHasCardId = true;
            }
        }
        Check(plainAgentJobs > 0 && !plainHasCardId,
              "104-4: a plain tree's agent job has no card_id (agent jobs " +
              std::to_string(plainAgentJobs) + ")");
    }

    RunPart2IntegrationTests(tempDirW, tempDirUtf8);

    // Card 105-4: BT direction cancelled when watched client process exits.
    {
        TestHarness h;
        const json btDef = {
            {"id", "bt-watch-cancel"},
            {"taskqueue", "main"},
            {"root", {
                {"type", "exec"},
                {"id", "sleep_step"},
                {"command", "cmd /c ping -n 30 127.0.0.1 >nul"},
                {"summary", "long step"},
                {"timeoutSec", 60}
            }}
        };
        const json started = json::parse(h.btm->Start(btDef.dump(), false), nullptr, false);
        Check(started.value("ok", false), "105-4 BT: started bt-watch-cancel");
        const std::string dirId = started.value("directionId", std::string());
        Check(!dirId.empty(), "105-4 BT: bt_start returned directionId");

#ifdef _WIN32
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"cmd.exe /c ping -n 30 127.0.0.1 >nul";
        BOOL spawned = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE,
                                      CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        Check(spawned != FALSE, "105-4 BT: spawned dummy client process");
        if (spawned) {
            CloseHandle(pi.hThread);
            std::string wErr;
            Check(h.tqm.WatchDirectionClient(dirId, static_cast<uint32_t>(pi.dwProcessId), wErr),
                  "105-4 BT: WatchDirectionClient registered");
            Sleep(150);
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 3000);
            CloseHandle(pi.hProcess);

            const json waited = json::parse(h.btm->Wait("bt-watch-cancel", 0, 10000), nullptr, false);
            Check(waited.value("ok", false) && waited.value("state", std::string()) == "cancelled",
                  "105-4 BT: BT cancelled when watched client exited (got " +
                  waited.value("state", std::string()) + ")");
        }
#endif

        // Card 103-8: Verify exec/agent BT example validates cleanly with no deprecation warnings.
        const json newNamesBt = {
            {"id", "skill-example-bt"},
            {"taskqueue", "main"},
            {"root", {
                {"type", "sequence"},
                {"children", {
                    {{"type", "exec"}, {"id", "build"}, {"command", "cmake --build build"},
                     {"summary", "Build"}, {"timeoutSec", 1800}},
                    {{"type", "agent"}, {"id", "fix"}, {"engine", "claude"}, {"model", "sonnet"},
                     {"prompt", "Fix errors"}, {"summary", "Fix"}, {"timeoutSec", 900}}
                }}
            }}
        };
        const json val = json::parse(h.btm->Validate(newNamesBt.dump(), false), nullptr, false);
        Check(val.value("ok", false) && val.value("valid", false),
              "103-8: exec+agent BT example passes bt validate");

        // Card 103-8: resilient-agent template validates cleanly under strict=true.
        const json tplRes = BtTemplateResult("resilient-agent");
        Check(tplRes.value("ok", false) && tplRes.contains("bt"),
              "103-8: bt template resilient-agent returns template");
        if (tplRes.contains("bt")) {
            const json tplVal = json::parse(h.btm->Validate(tplRes["bt"].dump(), true), nullptr, false);
            Check(tplVal.value("ok", false) && tplVal.value("valid", false) &&
                      (!tplVal.contains("warnings") || tplVal["warnings"].empty()),
                  "103-8: resilient-agent template passes bt validate --strict with zero warnings");
        }
    }

    // Card 105-3: run --bt flow (start, wait, direction-filtered jobs, JUnit outcome for success & failure).
    {
        TestHarness h;
        const json okBt = {
            {"id", "bt-ci-ok"},
            {"taskqueue", "main"},
            {"root", {
                {"type", "exec"},
                {"id", "ok_step"},
                {"command", "cmd /c echo CI_OK"},
                {"summary", "ok step"},
                {"timeoutSec", 30}
            }}
        };
        const json okStart = json::parse(h.btm->Start(okBt.dump(), false), nullptr, false);
        Check(okStart.value("ok", false) && !okStart.value("directionId", std::string()).empty(),
              "105-3: bt-ci-ok started with directionId");
        const json okWait = json::parse(h.btm->Wait("bt-ci-ok", 0, 10000), nullptr, false);
        Check(okWait.value("ok", false) && okWait.value("state", std::string()) == "succeeded",
              "105-3: bt-ci-ok succeeded");
        std::string lErr;
        const json okList = json::parse(h.tqm.TaskQueueList("main", "", 0, lErr, "", "bt-ci-ok", true),
                                        nullptr, false);
        std::vector<TaskQueueRunJob> okJobs;
        if (okList.contains("jobs") && okList["jobs"].is_array()) {
            for (const auto& j : okList["jobs"]) okJobs.push_back(TaskQueueRunJobFromJson(j));
        }
        TaskQueueRunJob okOutcome;
        okOutcome.id = "bt-ci-ok";
        okOutcome.name = "bt-ci-ok";
        okOutcome.state = okWait.value("state", std::string());
        const std::string okXml = TaskQueueRunJUnitXml("main", okJobs, false, false, &okOutcome);
        Check(okXml.find("tests=\"2\"") != std::string::npos &&
                  okXml.find("failures=\"0\"") != std::string::npos,
              "105-3: succeeded --bt JUnit report has job testcase + BT outcome testcase");

        const json failBt = {
            {"id", "bt-ci-fail"},
            {"taskqueue", "main"},
            {"root", {
                {"type", "exec"},
                {"id", "fail_step"},
                {"command", "cmd /c exit 3"},
                {"summary", "fail step"},
                {"timeoutSec", 30}
            }}
        };
        const json failStart = json::parse(h.btm->Start(failBt.dump(), false), nullptr, false);
        Check(failStart.value("ok", false), "105-3: bt-ci-fail started");
        const json failWait = json::parse(h.btm->Wait("bt-ci-fail", 0, 10000), nullptr, false);
        Check(failWait.value("ok", false) && failWait.value("state", std::string()) == "failed",
              "105-3: bt-ci-fail failed");
        const json failList = json::parse(h.tqm.TaskQueueList("main", "", 0, lErr, "", "bt-ci-fail", true),
                                          nullptr, false);
        std::vector<TaskQueueRunJob> failJobs;
        if (failList.contains("jobs") && failList["jobs"].is_array()) {
            for (const auto& j : failList["jobs"]) failJobs.push_back(TaskQueueRunJobFromJson(j));
        }
        TaskQueueRunJob failOutcome;
        failOutcome.id = "bt-ci-fail";
        failOutcome.name = "bt-ci-fail";
        failOutcome.state = failWait.value("state", std::string());
        const std::string failXml = TaskQueueRunJUnitXml("main", failJobs, false, false, &failOutcome);
        Check(failXml.find("tests=\"2\"") != std::string::npos &&
                  failXml.find("failures=\"2\"") != std::string::npos,
              "105-3: failed --bt JUnit report records both failed job and failed BT outcome");
    }

    // Direction state follows the direction that replaced it, not the cancelled/failed run it
    // superseded (the task state must not be dragged down by an older direction).
    {
        TestHarness h;
        std::string err;
        const json tc = json::parse(h.tqm.TaskCreate("lineage task", "", "", "", err, kCardFallbackParams), nullptr, false);
        const std::string taskId = tc.value("id", std::string());
        const json a = json::parse(h.tqm.CardAdd(taskId, "st-a", "A", "body", {}, "", kCardFallbackParams, "", err), nullptr, false);
        const json b = json::parse(h.tqm.CardAdd(taskId, "st-b", "B", "body", {}, "", kCardFallbackParams, "", err), nullptr, false);
        const std::string aId = a.value("directionId", std::string());
        const std::string bId = b.value("directionId", std::string());
        Check(!aId.empty() && !bId.empty(), "lineage: two card directions created");
        Check(h.tqm.DirectionSetRedo(aId, bId, "retry with another model", err),
              "lineage: redo link created");
        Check(h.tqm.DirectionState(aId).value("state", std::string()) ==
                  h.tqm.DirectionState(bId).value("state", std::string()),
              "lineage: superseded direction follows its replacement's state");
        Check(h.tqm.TaskState(taskId).value("state", std::string()) == "open",
              "lineage: task state follows the planned head direction (open)");
    }

    // bt_register: a standalone BT becomes a planned direction of an open task; nothing runs.
    {
        TestHarness h;
        std::string err;
        const json tc = json::parse(h.tqm.TaskCreate("register task", "", "", "", err, "{}"), nullptr, false);
        Check(tc.value("ok", false), "register: TaskCreate succeeds");
        const std::string taskId = tc.value("id", std::string());

        json btDef = {
            {"id", "bt-register-smoke"},
            {"summary", "Register smoke"},
            {"root", {
                {"type", "job"},
                {"id", "step1"},
                {"summary", "echo step1"},
                {"command", "cmd.exe /c echo REGISTER_SMOKE"},
                {"timeoutSec", 30}
            }}
        };

        const json reg = json::parse(h.btm->Register(btDef.dump(), taskId), nullptr, false);
        Check(reg.value("ok", false) && reg.value("state", std::string()) == "planned" &&
                  reg.value("taskId", std::string()) == taskId,
              "register: returns ok with state=planned and the requested task id: " + reg.dump());
        const std::string regDirId = reg.value("directionId", std::string());
        Check(!regDirId.empty(), "register: returns a direction id");

        nlohmann::json dirRec;
        Check(h.tqm.DirectionGet(regDirId, dirRec) && dirRec.value("kind", std::string()) == "bt" &&
                  dirRec.value("btId", std::string()) == "bt-register-smoke" &&
                  dirRec.value("taskId", std::string()) == taskId,
              "register: direction record carries btId and the task's id");
        Check(h.tqm.DirectionState(regDirId).value("state", std::string()) == "planned",
              "register: direction state is planned");
        json persisted = json::parse(
            ReadFileUtf8Wide(BtManager::GetBtStateFileWide("bt-register-smoke")), nullptr, false);
        Check(!persisted.is_discarded() && persisted.value("state", std::string()) == "planned",
              "register: persisted BT state file says planned");
        json listed = json::parse(
            h.tqm.TaskQueueList("", "", 0, err, "", "bt-register-smoke", true), nullptr, false);
        Check(listed.value("ok", false) && listed.value("jobs", json::array()).empty(),
              "register: no jobs were created");
        Check(json::parse(h.btm->Get("bt-register-smoke"), nullptr, false)
                  .value("state", std::string()) == "planned",
              "register: bt_get reports the tree as planned");

        json started = json::parse(h.btm->Start(btDef.dump()), nullptr, false);
        Check(started.value("ok", false) && started.value("directionId", std::string()) == regDirId,
              "register: starting the same tree reuses the planned direction");
        Check(nlohmann::json::parse(h.btm->Wait("bt-register-smoke", 0, 15000), nullptr, false)
                  .value("state", std::string()) == "succeeded",
              "register: the reused direction runs to success");
    }

    // Cross-task auto-chaining: taskB(after=[taskA], afterAutoRun=true) is blocked while taskA is open,
    // and automatically launches and succeeds via BtManager::TriggerAutoRun when taskA succeeds.
    {
        TestHarness h;
        std::string err;
        const json cardDefaults = {
            {"build", "cmd.exe /c echo BUILD_OK"},
            {"test", "cmd.exe /c echo TEST_OK"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };

        const json tcA = json::parse(
            h.tqm.TaskCreate("Cross-task A", "Task A", "", "", err, cardDefaults.dump()),
            nullptr, false);
        Check(tcA.value("ok", false), "cross-task auto-chain: TaskCreate A succeeds");
        const std::string taskA = tcA.value("id", std::string());

        const json tcB = json::parse(
            h.tqm.TaskCreate("Cross-task B", "Task B", "", "", err, cardDefaults.dump(), {taskA}, true),
            nullptr, false);
        Check(tcB.value("ok", false), "cross-task auto-chain: TaskCreate B with after=[taskA] succeeds");
        const std::string taskB = tcB.value("id", std::string());

        const json ca = json::parse(
            h.tqm.CardAdd(taskA, "a1", "Card A1", "Body A1", {}, "card", "", "", err),
            nullptr, false);
        const json cb = json::parse(
            h.tqm.CardAdd(taskB, "b1", "Card B1", "Body B1", {}, "card", "", "", err),
            nullptr, false);
        Check(ca.value("ok", false) && cb.value("ok", false), "cross-task auto-chain: cards added");

        // CardRun on taskB while taskA is open must be refused when force=false.
        const json blockedB = json::parse(
            h.btm->CardRun(taskB, "", true, 1, false), nullptr, false);
        Check(!blockedB.value("ok", true) &&
                  blockedB.value("error", std::string()).find("waiting for prerequisite task(s)") != std::string::npos,
              "cross-task auto-chain: CardRun(taskB, ready=true, force=false) refused while taskA is open: " +
                  blockedB.dump());

        // Run taskA's card; when taskA succeeds, taskB's card must be auto-launched.
        const json runA = json::parse(
            h.btm->CardRun(taskA, "a1", false, 1, false), nullptr, false);
        Check(runA.value("ok", false), "cross-task auto-chain: taskA card started: " + runA.dump());
        const std::string btA = runA.value("btId", std::string());

        const json waitA = json::parse(h.btm->Wait(btA, 0, 15000), nullptr, false);
        Check(waitA.value("ok", false) && waitA.value("state", std::string()) == "succeeded",
              "cross-task auto-chain: taskA card succeeded: " + waitA.dump());

        const std::string btB = "card-" + taskB + "-b1";
        bool bLaunched = false;
        for (int i = 0; i < 250; ++i) {
            const json getB = json::parse(h.btm->Get(btB), nullptr, false);
            if (getB.value("ok", false)) {
                bLaunched = true;
                break;
            }
            Sleep(20);
        }
        Check(bLaunched, "cross-task auto-chain: taskB card automatically launched via TriggerAutoRun");
        if (bLaunched) {
            const json waitB = json::parse(h.btm->Wait(btB, 0, 15000), nullptr, false);
            Check(waitB.value("ok", false) && waitB.value("state", std::string()) == "succeeded",
                  "cross-task auto-chain: taskB card succeeded: " + waitB.dump());
        }
    }

    // Cross-task failure isolation: when taskA fails, taskB(after=[taskA], afterAutoRun=true) is NOT started.
    {
        TestHarness h;
        std::string err;
        const json failDefaults = {
            {"build", "cmd.exe /c exit 1"},
            {"test", "cmd.exe /c echo TEST_OK"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };
        const json okDefaults = {
            {"build", "cmd.exe /c echo BUILD_OK"},
            {"test", "cmd.exe /c echo TEST_OK"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };

        const json tcA = json::parse(
            h.tqm.TaskCreate("Fail A", "Task A fails", "", "", err, failDefaults.dump()),
            nullptr, false);
        const std::string taskA = tcA.value("id", std::string());
        const json tcB = json::parse(
            h.tqm.TaskCreate("Wait B", "Task B waits", "", "", err, okDefaults.dump(), {taskA}, true),
            nullptr, false);
        const std::string taskB = tcB.value("id", std::string());

        const json ca = json::parse(
            h.tqm.CardAdd(taskA, "a1", "Card A1", "Body A1", {}, "card", "", "", err),
            nullptr, false);
        const json cb = json::parse(
            h.tqm.CardAdd(taskB, "b1", "Card B1", "Body B1", {}, "card", "", "", err),
            nullptr, false);
        Check(ca.value("ok", false) && cb.value("ok", false), "cross-task failure isolation: cards added");
        const std::string dirB = cb.value("directionId", std::string());

        const json runA = json::parse(
            h.btm->CardRun(taskA, "a1", false, 1, false), nullptr, false);
        Check(runA.value("ok", false), "cross-task failure isolation: taskA card started");
        const std::string btA = runA.value("btId", std::string());

        // The failed build reaches the card's gate; the supervisor answers stop, which fails the card.
        const json gateA = json::parse(h.btm->Wait(btA, 0, 15000), nullptr, false);
        Check(gateA.value("ok", false) && gateA.contains("escalation") &&
                  gateA["escalation"].is_object(),
              "cross-task failure isolation: taskA card waits at its gate: " + gateA.dump());
        const json stopA = json::parse(
            h.btm->Resume(btA, "gate", "stop", "The build failed", ""), nullptr, false);
        Check(stopA.value("ok", false),
              "cross-task failure isolation: stop is accepted at the gate: " + stopA.dump());
        const json waitA = json::parse(h.btm->Wait(btA, 0, 15000), nullptr, false);
        Check(waitA.value("ok", false) && waitA.value("state", std::string()) == "failed",
              "cross-task failure isolation: taskA card failed: " + waitA.dump());

        Sleep(200);
        Check(h.tqm.DirectionState(dirB).value("state", std::string()) == "planned",
              "cross-task failure isolation: taskB direction remains planned");
        Check(!json::parse(h.btm->Get("card-" + taskB + "-b1"), nullptr, false).value("ok", false),
              "cross-task failure isolation: taskB BT was never started");
    }

    // Cross-task afterAutoRun=false (--after-planned): taskB is NOT auto-started when taskA succeeds,
    // and CardRun(taskB, ready=true) succeeds manually afterwards.
    {
        TestHarness h;
        std::string err;
        const json cardDefaults = {
            {"build", "cmd.exe /c echo BUILD_OK"},
            {"test", "cmd.exe /c echo TEST_OK"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };

        const json tcA = json::parse(
            h.tqm.TaskCreate("Planned A", "Task A", "", "", err, cardDefaults.dump()),
            nullptr, false);
        const std::string taskA = tcA.value("id", std::string());
        const json tcB = json::parse(
            h.tqm.TaskCreate("Planned B", "Task B", "", "", err, cardDefaults.dump(), {taskA}, false),
            nullptr, false);
        const std::string taskB = tcB.value("id", std::string());

        const json ca = json::parse(
            h.tqm.CardAdd(taskA, "a1", "Card A1", "Body A1", {}, "card", "", "", err),
            nullptr, false);
        const json cb = json::parse(
            h.tqm.CardAdd(taskB, "b1", "Card B1", "Body B1", {}, "card", "", "", err),
            nullptr, false);
        Check(ca.value("ok", false) && cb.value("ok", false), "cross-task after-planned: cards added");
        const std::string dirB = cb.value("directionId", std::string());

        const json runA = json::parse(
            h.btm->CardRun(taskA, "a1", false, 1, false), nullptr, false);
        Check(runA.value("ok", false), "cross-task after-planned: taskA card started");
        const json waitA = json::parse(h.btm->Wait(runA.value("btId", std::string()), 0, 15000), nullptr, false);
        Check(waitA.value("ok", false) && waitA.value("state", std::string()) == "succeeded",
              "cross-task after-planned: taskA card succeeded");

        Sleep(200);
        Check(h.tqm.DirectionState(dirB).value("state", std::string()) == "planned",
              "cross-task after-planned: taskB direction stays planned (not auto-started)");

        const json manualB = json::parse(
            h.btm->CardRun(taskB, "", true, 1, false), nullptr, false);
        Check(manualB.value("ok", false) && manualB["started"].is_array() && manualB["started"].size() == 1,
              "cross-task after-planned: manual CardRun(taskB, ready=true) succeeds: " + manualB.dump());
        if (manualB.value("ok", false) && manualB["started"].is_array() && !manualB["started"].empty()) {
            const std::string btB = manualB["started"][0].value("btId", std::string());
            const json waitB = json::parse(h.btm->Wait(btB, 0, 15000), nullptr, false);
            Check(waitB.value("ok", false) && waitB.value("state", std::string()) == "succeeded",
                  "cross-task after-planned: manually started taskB card succeeded");
        }
    }

    // `task` nodes (TD-05): whole tasks as steps of one tree.
    {
        TestHarness h;
        std::string err;
        auto makeTask = [&](const std::string& title, const std::string& build, int cards) {
            const json defaults = {
                {"build", build}, {"test", "cmd.exe /c echo TEST_OK"}, {"cwd", tempDirUtf8},
                {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
                {"escalateFallback", {{"afterSec", 300}}}};
            const std::string id = json::parse(h.tqm.TaskCreate(title, "", "", "", err, defaults.dump()),
                                               nullptr, false).value("id", std::string());
            for (int i = 1; i <= cards; ++i) {
                h.tqm.CardAdd(id, "c" + std::to_string(i), "Card", "Body", {}, "card", "", "", err);
            }
            return id;
        };
        auto taskNode = [](const std::string& id, const std::string& task) {
            return json{{"type", "task"}, {"id", id}, {"taskId", task}};
        };
        auto start = [&](const std::string& id, const json& root, const std::string& own = "") {
            json def = {{"id", id}, {"cwd", tempDirUtf8}, {"root", root}};
            if (!own.empty()) def["taskId"] = own;
            const json r = json::parse(h.btm->Start(def.dump()), nullptr, false);
            Check(r.value("ok", false), "TD-05: start " + id + ": " + r.dump());
        };
        auto waitEnd = [&](const std::string& id, int ms) {
            return json::parse(h.btm->Wait(id, 0, ms), nullptr, false);
        };
        auto cardState = [&](const std::string& task, const std::string& number) {
            for (const auto& c : json::parse(h.tqm.CardList(task, err), nullptr, false).value("cards", json::array())) {
                if (c.value("number", std::string()) == number) return c.value("state", std::string());
            }
            return std::string();
        };
        const std::string ok = "cmd.exe /c echo BUILD_OK";

        // Two cards without `after` in the first task: both run, one at a time, before the second task.
        const std::string a = makeTask("Node A", ok, 2), b = makeTask("Node B", ok, 1);
        start("tn-seq", {{"type", "sequence"}, {"children", json::array({taskNode("a", a), taskNode("b", b)})}});
        json r = waitEnd("tn-seq", 60000);
        Check(r.value("state", std::string()) == "succeeded", "TD-05: sequence of two tasks succeeds: " + r.dump());
        Check(cardState(a, "c1") == "succeeded" && cardState(a, "c2") == "succeeded" &&
                  cardState(b, "c1") == "succeeded", "TD-05: every card of both tasks ran");

        // A failed card fails the node although another card is still planned; the next task never starts.
        const std::string f = makeTask("Node F", "cmd.exe /c exit 1", 2), n = makeTask("Node N", ok, 1);
        start("tn-fail", {{"type", "sequence"}, {"children", json::array({taskNode("f", f), taskNode("n", n)})}});
        r = waitEnd("tn-fail", 60000);
        const json got = json::parse(h.btm->Get("tn-fail"), nullptr, false);
        Check(r.value("state", std::string()) == "failed" && got.dump().find("task_failed") != std::string::npos,
              "TD-05: a failed card fails the tree with class task_failed: " + r.dump());
        Check(cardState(f, "c2") == "planned" && cardState(n, "c1") == "planned",
              "TD-05: nothing after the failed card started");

        // taskgraph: dependencies decide the order, and the result of the goal is the result of the tree.
        const std::string g1 = makeTask("Graph first", ok, 1), g2 = makeTask("Graph goal", ok, 1);
        start("tg-ok", {{"type", "taskgraph"}, {"goal", g2}, {"tasks", json::array({
            {{"taskId", g2}, {"after", json::array({g1})}}, {{"taskId", g1}}})}});
        r = waitEnd("tg-ok", 60000);
        Check(r.value("state", std::string()) == "succeeded" && cardState(g1, "c1") == "succeeded" &&
                  cardState(g2, "c1") == "succeeded", "taskgraph: both tasks ran and the graph succeeded: " + r.dump());
        const std::string g3 = makeTask("Graph bad", "cmd.exe /c exit 1", 1), g4 = makeTask("Graph goal 2", ok, 1);
        start("tg-fail", {{"type", "taskgraph"}, {"tasks", json::array({
            {{"taskId", g4}, {"after", json::array({g3})}}, {{"taskId", g3}}})}});
        r = waitEnd("tg-fail", 60000);
        Check(r.value("state", std::string()) == "failed" && cardState(g4, "c1") == "planned",
              "taskgraph: a failed prerequisite fails the graph and the goal stays planned: " + r.dump());
        const json unknown = {{"id", "tg-unknown"}, {"cwd", tempDirUtf8}, {"root", {{"type", "sequence"},
            {"children", json::array({{{"type", "taskgraph"}, {"tasks", json::array({
                {{"taskId", "task_no_such"}, {"after", json::array({g1})}}, {{"taskId", g1}}})}}})}}}};
        for (const std::string& resp : {h.btm->Validate(unknown.dump()), h.btm->Start(unknown.dump())}) {
            const json refused = json::parse(resp, nullptr, false);
            Check(!refused.value("ok", true) && refused.value("error", std::string()).find("task_no_such") != std::string::npos,
                  "taskgraph: an unknown task is refused before anything runs: " + resp);
        }

        // mode wait starts nothing; closing the task by hand ends the node.
        const std::string m = makeTask("Node M", ok, 1);
        json waitNode = taskNode("m", m);
        waitNode["mode"] = "wait";
        start("tn-wait", waitNode);
        Sleep(1500);
        Check(cardState(m, "c1") == "planned" &&
                  json::parse(h.btm->Get("tn-wait"), nullptr, false).dump().find("waiting for task " + m) != std::string::npos,
              "TD-05: mode wait leaves the card planned and says what it waits for");
        h.tqm.TaskClose(m, "succeeded", "by hand", err);
        h.btm->OnTaskMayHaveFinished(m);
        r = waitEnd("tn-wait", 10000);
        Check(r.value("state", std::string()) == "succeeded", "TD-05: closing the task ends the node: " + r.dump());

        // Errors that waiting cannot fix end the node at once.
        start("tn-missing", taskNode("x", "task_no_such"));
        r = waitEnd("tn-missing", 10000);
        Check(r.value("state", std::string()) == "failed", "TD-05: an unknown task fails the node");
        const std::string own = makeTask("Own", ok, 0);
        start("tn-self", taskNode("x", own), own);
        r = waitEnd("tn-self", 10000);
        Check(r.value("state", std::string()) == "failed", "TD-05: a tree cannot wait for its own task");
        const std::string later = json::parse(h.tqm.TaskCreate("Later", "", "", "", err, "", {own}, true),
                                              nullptr, false).value("id", std::string());
        start("tn-cycle", taskNode("x", later), own);
        r = waitEnd("tn-cycle", 10000);
        Check(r.value("state", std::string()) == "failed", "TD-05: a wait that would close a loop fails: " + r.dump());

        // The time limit ends a wait, and a paused tree starts no card.
        const std::string t = makeTask("Node T", ok, 1);
        json limited = taskNode("t", t);
        limited["mode"] = "wait";
        limited["timeoutSec"] = 1;
        start("tn-limit", limited);
        r = waitEnd("tn-limit", 10000);
        Check(r.value("state", std::string()) == "failed" &&
                  json::parse(h.btm->Get("tn-limit"), nullptr, false).dump().find("timed_out") != std::string::npos,
              "TD-05: timeoutSec fails the node with class timed_out: " + r.dump());

        // A task with nothing to run is a stop, not an endless wait: the stall check fails the node.
        h.btm->SetStallForTest(1000, true);
        const std::string e = makeTask("Empty", ok, 0);
        start("tn-empty", taskNode("e", e));
        r = waitEnd("tn-empty", 20000);
        Check(r.value("state", std::string()) == "failed" &&
                  json::parse(h.btm->Get("tn-empty"), nullptr, false).dump().find("nothing to run") != std::string::npos,
              "TD-05: an empty task fails as stalled with the reason: " + r.dump());
        const std::string slow = makeTask("Slow", ok, 1);
        json slowWait = taskNode("s", slow);
        slowWait["mode"] = "wait";
        start("tn-slow", slowWait);
        Sleep(3000);
        Check(json::parse(h.btm->Get("tn-slow"), nullptr, false).value("state", std::string()) == "running",
              "TD-05: waiting for a task somebody else runs is not a stall");
        h.btm->Cancel("tn-slow");
    }

    // EF-01: Auto-expand card BT engines with approved+enabled llms.json agent list entries
    // and include "rate_limited" in switchEngineOn.
    {
        auto containsRateLimited = [](const json& arr) {
            if (!arr.is_array()) return false;
            for (const auto& item : arr) {
                if (item.is_string() && item.get<std::string>() == "rate_limited") return true;
            }
            return false;
        };

        const json llmsDoc = {
            {"worker", json::array({
                {{"engine", "agy"}, {"model", "m2"}, {"rank", 2}, {"enabled", true}, {"status", "approved"}},
                {{"engine", "opencode"}, {"model", "m1"}, {"rank", 1}, {"enabled", true}, {"status", "approved"}},
                {{"engine", "claude"}, {"model", "m3"}, {"rank", 3}, {"enabled", false}, {"status", "approved"}},
                {{"engine", "codex"}, {"model", "m4"}, {"rank", 4}, {"enabled", true}, {"status", "proposed"}}
            })}
        };
        const json showDoc = {
            {"direction", {{"id", "dir_ef01"}, {"title", "EF-01 card"}}},
            {"card", {{"number", "EF-01-1"}, {"title", "EF-01 card"}, {"body", "Implement EF-01"}, {"template", "card"}}}
        };

        // Test 1: cardDefaults.engines has 1 primary (opencode/m1), llms.json has 2 approved + 1 disabled + 1 proposed.
        {
            const std::wstring subDirW = tempDirW + L"\\ef01_t1";
            CreateDirectoryW(subDirW.c_str(), nullptr);
            SetDataDirectoryOverride(subDirW);
            WriteFileAtomicWide(subDirW + L"\\llms.json", llmsDoc.dump(2));

            const json cardDefaults = {
                {"build", "cmd.exe /c echo ok"},
                {"test", "cmd.exe /c echo ok"},
                {"cwd", tempDirUtf8},
                {"engines", json::array({{{"engine", "opencode"}, {"model", "m1"}}})},
                {"escalateFallback", {{"afterSec", 300}}}
            };
            json btDef;
            std::string btId, dirId, err;
            const bool ok = BuildCardBtDefinition("task_ef01", cardDefaults, showDoc, btDef, btId, dirId, err);
            Check(ok, "EF-01 Test 1: BuildCardBtDefinition succeeds: " + err);
            if (ok) {
                const json& impl = btDef["root"]["child"]["children"][0];
                Check(impl["engines"].is_array() && impl["engines"].size() == 2 &&
                          impl["engines"][0]["engine"] == "opencode" && impl["engines"][0]["model"] == "m1" &&
                          impl["engines"][1]["engine"] == "agy" && impl["engines"][1]["model"] == "m2",
                      "EF-01 Test 1: engines expanded to [opencode/m1, agy/m2] excluding disabled/proposed: " +
                          impl.value("engines", json()).dump());
                Check(impl.contains("switchEngineOn") && containsRateLimited(impl["switchEngineOn"]),
                      "EF-01 Test 1: switchEngineOn kept and includes rate_limited");
                Check(impl.value("fallbackToAgentList", false) == true,
                      "EF-01 Test 1: fallbackToAgentList is true");
            }
        }

        // Test 2a: cardDefaults.fallbackToAgentList = false keeps only [opencode/m1] and erases switchEngineOn.
        {
            const std::wstring subDirW = tempDirW + L"\\ef01_t2a";
            CreateDirectoryW(subDirW.c_str(), nullptr);
            SetDataDirectoryOverride(subDirW);
            WriteFileAtomicWide(subDirW + L"\\llms.json", llmsDoc.dump(2));

            const json cardDefaults = {
                {"build", "cmd.exe /c echo ok"},
                {"test", "cmd.exe /c echo ok"},
                {"cwd", tempDirUtf8},
                {"engines", json::array({{{"engine", "opencode"}, {"model", "m1"}}})},
                {"fallbackToAgentList", false},
                {"escalateFallback", {{"afterSec", 300}}}
            };
            json btDef;
            std::string btId, dirId, err;
            const bool ok = BuildCardBtDefinition("task_ef01", cardDefaults, showDoc, btDef, btId, dirId, err);
            Check(ok, "EF-01 Test 2a: BuildCardBtDefinition succeeds: " + err);
            if (ok) {
                const json& impl = btDef["root"]["child"]["children"][0];
                Check(impl["engines"].is_array() && impl["engines"].size() == 1 &&
                          impl["engines"][0]["engine"] == "opencode" && impl["engines"][0]["model"] == "m1",
                      "EF-01 Test 2a: engines kept as [opencode/m1] only");
                Check(!impl.contains("switchEngineOn"),
                      "EF-01 Test 2a: switchEngineOn erased when fallbackToAgentList=false and <2 engines");
                Check(impl.value("fallbackToAgentList", true) == false,
                      "EF-01 Test 2a: fallbackToAgentList is false");
            }
        }

        // Test 2b: config.json "auto_fallback_agent_list": false keeps only [opencode/m1] and erases switchEngineOn.
        {
            const std::wstring subDirW = tempDirW + L"\\ef01_t2b";
            CreateDirectoryW(subDirW.c_str(), nullptr);
            SetDataDirectoryOverride(subDirW);
            WriteFileAtomicWide(subDirW + L"\\llms.json", llmsDoc.dump(2));
            WriteFileAtomicWide(subDirW + L"\\config.json", json{{"auto_fallback_agent_list", false}}.dump(2));

            const json cardDefaults = {
                {"build", "cmd.exe /c echo ok"},
                {"test", "cmd.exe /c echo ok"},
                {"cwd", tempDirUtf8},
                {"engines", json::array({{{"engine", "opencode"}, {"model", "m1"}}})},
                {"escalateFallback", {{"afterSec", 300}}}
            };
            json btDef;
            std::string btId, dirId, err;
            const bool ok = BuildCardBtDefinition("task_ef01", cardDefaults, showDoc, btDef, btId, dirId, err);
            Check(ok, "EF-01 Test 2b: BuildCardBtDefinition succeeds: " + err);
            if (ok) {
                const json& impl = btDef["root"]["child"]["children"][0];
                Check(impl["engines"].is_array() && impl["engines"].size() == 1 &&
                          impl["engines"][0]["engine"] == "opencode" && impl["engines"][0]["model"] == "m1",
                      "EF-01 Test 2b: engines kept as [opencode/m1] only");
                Check(!impl.contains("switchEngineOn"),
                      "EF-01 Test 2b: switchEngineOn erased when auto_fallback_agent_list=false and <2 engines");
                Check(impl.value("fallbackToAgentList", true) == false,
                      "EF-01 Test 2b: fallbackToAgentList is false");
            }
        }

        // Test 3: cardDefaults.engines omitted -> populated from llms.json in rank order.
        {
            const std::wstring subDirW = tempDirW + L"\\ef01_t3";
            CreateDirectoryW(subDirW.c_str(), nullptr);
            SetDataDirectoryOverride(subDirW);
            WriteFileAtomicWide(subDirW + L"\\llms.json", llmsDoc.dump(2));

            const json cardDefaults = {
                {"build", "cmd.exe /c echo ok"},
                {"test", "cmd.exe /c echo ok"},
                {"cwd", tempDirUtf8},
                {"escalateFallback", {{"afterSec", 300}}}
            };
            json btDef;
            std::string btId, dirId, err;
            const bool ok = BuildCardBtDefinition("task_ef01", cardDefaults, showDoc, btDef, btId, dirId, err);
            Check(ok, "EF-01 Test 3: BuildCardBtDefinition succeeds: " + err);
            if (ok) {
                const json& impl = btDef["root"]["child"]["children"][0];
                Check(impl["engines"].is_array() && impl["engines"].size() == 2 &&
                          impl["engines"][0]["engine"] == "opencode" && impl["engines"][0]["model"] == "m1" &&
                          impl["engines"][1]["engine"] == "agy" && impl["engines"][1]["model"] == "m2",
                      "EF-01 Test 3: engines populated in rank order [opencode/m1 (rank 1), agy/m2 (rank 2)]: " +
                          impl.value("engines", json()).dump());
                Check(impl.contains("switchEngineOn") && containsRateLimited(impl["switchEngineOn"]),
                      "EF-01 Test 3: switchEngineOn kept and includes rate_limited");
            }
        }

        SetDataDirectoryOverride(tempDirW);
    }

    stall_checks::RunAll();

    RemoveDirRecursive(tempDirW);
    std::printf("%s (%d passed, %d failures)\n", g_failures ? "FAILED" : "ALL PASSED", g_passes, g_failures);
    return g_failures ? 1 : 0;
}
