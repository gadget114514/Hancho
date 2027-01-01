#pragma once

#include "behavior_tree.h"
#include "bt_stall.h"
#include "process_manager.h"
#include "taskqueue.h"
#include "worker_engines.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace pc {

struct TaskGroupInfo {
    std::string id;
    std::string directionId;
    std::string taskId;
    std::string state;
    std::string summary;
    std::string detail;
    std::string taskqueue;
    std::string startTime;
};

struct BtRemainingInfo {
    int64_t pendingSec = 0;
    std::vector<BtPlannedTask> planned;  // provisional rows, derived from the current tree state
    std::vector<TaskGroupInfo> groups;   // active task groups, shown as virtual rows in the task list
};

class BtManager : public IBtJobRunner, public IBtEngineCatalog, public IBtProber,
                  public IBtEngineHealth {
public:
    BtManager(ProcessManager& pm, TaskQueueManager& tqm);
    ~BtManager() override;

    BtManager(const BtManager&) = delete;
    BtManager& operator=(const BtManager&) = delete;

    void Shutdown();

    // Test seams for the stall check (doc/bt-spec.md "stalled"). SetStallForTest lowers the
    // threshold (kStalledAfterMs by default) and, with autoCheck=false, leaves the timer out of
    // it so the test decides the time. RunStallPassForTest runs one pass at nowMs and returns the
    // number of trees it handled.
    void SetStallForTest(int64_t afterMs, bool autoCheck);
    int RunStallPassForTest(int64_t nowMs);

    uint64_t StateRevision() const { return stateRev_.load(std::memory_order_acquire); }

    bool ReloadEngines(std::string& outError);
    const WorkerEngineRegistry& Engines() const { return engines_; }

    // IBtEngineCatalog
    std::string DefaultEngine() const override;
    bool Knows(const std::string& engine, const std::string& model, std::string& err) const override;
    bool IsApprovedForList(const std::string& list, const std::string& engine,
                           const std::string& model) const override;

    // IBtProber
    BtProbeResult Probe(const std::string& engine, const std::string& model,
                         int timeoutSec) override;
    BtProbeResult ProbeUncached(const std::string& engine, const std::string& model,
                                int timeoutSec) override;

    // IBtEngineHealth (091-6)
    bool IsDown(const std::string& engine, const std::string& model) const override;
    BtEngineHealthInfo GetEngineHealthInfo(const std::string& engine,
                                           const std::string& model) const override;
    void MarkDown(const std::string& engine, const std::string& model,
                  const std::string& failureClass, const std::string& detail,
                  int64_t nowMs) override;
    void MarkHealthy(const std::string& engine, const std::string& model,
                     const std::string& reason, int64_t nowMs) override;
    void RecordFailedProbe(const std::string& engine, const std::string& model,
                           const std::string& failureClass, const std::string& detail,
                           int64_t nowMs) override;
    int64_t NextProbeAtMs(const std::string& engine, const std::string& model) const override;
    int64_t RetryAtMs(const std::string& engine, const std::string& model) const override;
    bool IsDownWorthy(const std::string& failureClass) const override;
    std::vector<std::pair<std::string, std::string>> Candidates(
        const std::string& list) const override;

    // IBtJobRunner
    std::string StartJob(const BtJobSpec& spec) override;
    std::string StartWorker(const BtWorkerSpec& spec) override;
    void CancelJob(const std::string& jobId) override;

    // Estimated work left in active BTs plus every idle job/worker leaf. Recomputed from the
    // tree state on each call, so rows for branches that will not run are simply absent.
    BtRemainingInfo GetRemainingInfo() const;

    // JSON API (stage 2 & stage 3)
    // strict=true promotes 091-4 lint warnings to errors.
    std::string Validate(const std::string& json, bool strict = false);
    std::string Start(const std::string& json, bool paused = false, bool triage = true,
                      bool replace = false);
    std::string Restart(const std::string& id, bool paused = false);
    std::string Wake(const std::string& id, const std::string& node = "");
    int WakeForEngine(const std::string& engine, const std::string& model);
    // Registers a standalone BT as a planned direction under an existing open task.
    // No tree execution and no jobs are created; a later Start reuses the direction.
    std::string Register(const std::string& json, const std::string& taskId, bool triage = true);
    std::string Get(const std::string& id, bool compact = false);
    std::string List();
    // Triage's snapshot of every tree, taken under one lock: outBtStates maps tree id to state, and
    // outBtFailures lists the failed escalations (same entries as triage's per-tree walk). Terminal
    // succeeded trees are not walked. Does not call TriageManager, so it is safe to call without
    // TriageManager's mutex_ held.
    void CollectTriageSnapshot(nlohmann::json& outBtStates, nlohmann::json& outBtFailures) const;
    // Compact supervisor digest of non-terminal trees: state, current node and counts.
    std::string StatusDigest(bool brief, int maxItems);
    std::string Wait(const std::string& id, uint64_t sinceVersion, int timeoutMs, bool compact = false,
                     int64_t sinceEventSeq = -1);
    // Wait on several trees at once (see doc/20261208-bt-wait-many-plan.md). ids empty:
    // every tree that is not finished when the call starts (narrowed by taskqueue if set).
    // Returns when any tree is finished or waiting at a version other than since[id];
    // a finished tree whose version equals since[id] has been seen and does not return.
    std::string WaitMany(const std::vector<std::string>& ids, const std::string& taskqueue,
                         const std::map<std::string, uint64_t>& since, int timeoutMs,
                         bool compact = true);
    std::string Resume(const std::string& id,
                       const std::string& node,
                       const std::string& answer,
                       const std::string& rationale,
                       const std::string& varsJson = "");
    std::string Retry(const std::string& id,
                      const std::string& fromNode = "",
                      bool resetCounters = false);
    std::string Update(const std::string& id,
                       const std::string& node,
                       const std::string& jsonText);
    std::string Update(const std::string& id,
                       const std::string& jsonText);
    std::string Append(const std::string& id,
                       const std::string& parentNode,
                       const std::string& nodeJsonText);
    std::string InsertAfter(const std::string& id,
                            const std::string& afterNode,
                            const std::string& nodeJsonText);
    std::string ReplaceNode(const std::string& id,
                            const std::string& node,
                            const std::string& nodeJsonText);
    std::string Prune(const std::string& id,
                      const std::string& node);
    std::string Cancel(const std::string& id);
    // Stops the tree, then drops it from the manager and deletes its state/events files so
    // its virtual rows (task group and planned leaves) disappear for good.
    std::string Remove(const std::string& id);
    std::string Pause(const std::string& id, bool paused);
    std::string CardRun(const std::string& taskId,
                        const std::string& number,
                        bool ready,
                        int maxConcurrent,
                        bool force,
                        const std::string& originJson = "",
                        bool autoRun = false);
    void TriggerAutoRun(const std::string& taskId);
    // Call after something may have ended a task (closed by hand, last job done). When the task has
    // succeeded, the tasks waiting for it (`after`) start; `task` nodes look at it again at once.
    void OnTaskMayHaveFinished(const std::string& taskId);
    // Closes a direction. When it is closed as succeeded, the cards waiting for it start, as they do
    // when a card's own tree succeeds (rule R7 in doc/core-invariants.md).
    std::string CloseDirection(const std::string& id, const std::string& result, const std::string& reason,
                               std::string& outError, const std::string& taskId);
    // Sets or clears a direction's forced state (`direction force-state`). A forced success starts
    // the cards after it, the same as a success that ended on its own (rule R7).
    std::string ForceDirectionState(const std::string& id, const std::string& state, const std::string& result,
                                    const std::string& reason, bool clear, std::string& outError,
                                    const std::string& taskId, const std::string& by);
    // Call after a card was closed by a path other than CloseDirection (e.g. a triage decision).
    // Ends the card's tree wait and, for a success, starts the cards after it. Must not be called
    // while the TaskQueueManager or TriageManager mutex is held.
    void NotifyDirectionClosed(const std::string& dirId, const std::string& result);

    static int64_t NowEpochMs();
    static std::wstring GetBtDirectoryWide();
    static std::wstring GetBtStateFileWide(const std::string& btId);
    static std::wstring GetBtEventsFileWide(const std::string& btId);
    static std::wstring GetBtResultFileWide(const std::string& btId, const std::string& jobId);
    static std::wstring GetBtEscalationFileWide(const std::string& btId,
                                                const std::string& nodeKey,
                                                int run,
                                                const std::wstring& ext);

private:
    struct TreeEntry {
        std::unique_ptr<BehaviorTree> tree;
        uint64_t lastFlushedVersion = 0;
        size_t lastFlushedEventCount = 0;
        std::string lastFlushedState;
        std::string lastFlushedDetail;
    };

    // The answer "takeover" at the gate of a task card: the tree ends as cancelled and the card stays
    // running, taken over, until direction close. Returns false when the tree is not an open card's
    // (the answer is then an ordinary one); otherwise `out` is the reply.
    bool TakeOverCardLocked(TreeEntry& entry, const std::string& node, const std::string& rationale,
                            const std::map<std::string, std::string>& extraVars, nlohmann::json& out);
    bool IsClosedCard(const std::string& directionId) const;
    // Ends the tree of a closed card when it still waits (at a gate): an answer that came later, from
    // a proxy LLM for example, would start work on the closed card. Does nothing for an open card.
    void EndTreeOfClosedCard(const std::string& directionId);
    void CancelTreeLocked(TreeEntry& entry);
    // Records what Hancho did to the tree of a closed card in the audit log and in the task's log.
    void LogClosedCardLocked(const TreeEntry& entry, const std::string& kind, const std::string& what) const;
    // Error JSON when no work may start again in the tree, "" otherwise: its card is closed (a closed
    // card must not have a live job, rule R4), or taken over and not closed yet.
    std::string RestartRefusalLocked(const TreeEntry& entry) const;
    // Shared guard for every call that restarts work in a tree (retry, resume, start of a
    // planned card). Call it before the tree changes. A queue paused by this tree's own
    // `bt pause` is resumed (resumed=true). A queue paused by anyone else is refused with an
    // error JSON that names the queue and the resume command. Returns "" when the work may go on.
    std::string PrepareTreeQueueForRestartLocked(TreeEntry& entry, bool& resumed);

    // Stall check (doc/bt-spec.md, "stalled"): the tree's progress now, decided from its saved
    // state and the queue. Pure decision in bt_stall.h; this only gathers the inputs.
    BtStallVerdict ClassifyTreeProgressLocked(const TreeEntry& entry, int64_t nowMs) const;
    // Handles a stuck stop once: cancels the tree's own queued job (only if still pending), then
    // delivers a failure of class "stalled" to the tree, so its catch and gate take over. Returns
    // false, and does nothing, when the job has started in the meantime.
    bool HandleStalledTreeLocked(TreeEntry& entry, const BtStallVerdict& verdict, int64_t nowMs);
    // A job the queue already ended but its tree still lists, due for delivery (kStalledAfterMs).
    struct PendingUndelivered {
        std::string btId;
        TaskQueueJob job;       // snapshot taken under mutex_
        std::string finalState;
    };
    // One stall pass over the active trees (TimerLoop runs it; tests run it through RunStallPassForTest).
    // Adds the running trees it looked at to `watched`, and the undelivered outcomes that are due to
    // `undelivered`; returns how many trees it handled.
    int RunStallPassLocked(int64_t nowMs, std::set<std::string>& watched,
                           std::vector<PendingUndelivered>& undelivered);
    // Delivers the due undelivered outcomes. Called with `lock` held; releases it while the agent's
    // final answer is extracted (up to 15 s, as on the normal path), then checks again that the tree
    // still lists the job before it delivers.
    void DeliverUndeliveredOutside(std::unique_lock<std::mutex>& lock,
                                   const std::vector<PendingUndelivered>& items, int64_t nowMs);

    void LoadPersistedTrees();
    void TimerLoop();

    // `task` nodes (doc/bt-spec.md 4.5). One pass looks at every running task node: it starts the
    // next card of the task (one at a time), and ends the node when the task has ended. TimerLoop
    // runs it without mutex_, because starting a card takes mutex_ again.
    struct TaskWaitOutcome {
        enum class Kind { Wait, Idle, Finish } kind = Kind::Wait;  // Idle: nothing can start the task
        bool succeeded = false;
        std::string state;         // the task's state
        std::string failureClass;  // Finish without success
        std::string detail;
    };
    void RunTaskNodePass();
    TaskWaitOutcome EvaluateTaskWait(const std::string& btId, const std::string& ownTaskId,
                                     const BtTaskWait& wait);
    // True while that run of the node still waits and its tree is not paused.
    bool TaskWaitActive(const std::string& btId, const BtTaskWait& wait) const;
    // True when `taskId` waits, through task nodes or `after`, for `targetTaskId`.
    bool TaskWaitsFor(const std::string& taskId, const std::string& targetTaskId) const;
    // The task ids in `taskgraph` nodes below `node` that have no task record, joined by ", ".
    std::string UnknownTaskGraphTasks(const nlohmann::json& node) const;
    static std::string TaskWaitKey(const std::string& btId, const BtTaskWait& wait);
    void OnTaskQueueJobFinished(const TaskQueueJob& job, const std::string& finalState);
    bool OnTaskQueueBtRetry(const TaskQueueBtRef& ref, bool resetCounters, std::string& outError);
    // Cancels queue jobs that still belong to a BT after the tree itself was cancelled.
    // Pending/waiting leaves would otherwise stay registered and never run.
    void CancelQueuedJobsForTree(const std::string& btId);
    void DeliverJobOutcomeLocked(TreeEntry& entry,
                                 const TaskQueueJob& job,
                                 const std::string& finalState,
                                 int64_t nowMs,
                                 const AgentExtractedResult* preExtracted);
    void PersistEntryLocked(TreeEntry& entry);
    void SaveStateFileLocked(TreeEntry& entry);
    void RefreshActiveTreeIdsLocked();
    static bool IsTerminalTreeState(const std::string& state);
    std::string StartLocked(const std::string& jsonTextIn, bool paused, bool triage, bool replace);
    std::string LookupQueueNameForBtLocked(const std::string& btId) const;
    std::string LookupTaskIdForBtLocked(const std::string& btId) const;
    std::string LookupDirectionIdForBtLocked(const std::string& btId) const;
    // proposedId, or proposedId-r2, -r3, ... when a job with that id is still in the queue
    // (a BT started again under an id used before).
    std::string UniqueJobId(const std::string& proposedId) const;
    void BumpStateRev() { stateRev_.fetch_add(1, std::memory_order_release); }

    ProcessManager& pm_;
    TaskQueueManager& tqm_;
    WorkerEngineRegistry engines_;

    mutable std::mutex mutex_;
    std::condition_variable waitCv_;
    std::condition_variable timerCv_;
    std::map<std::string, std::unique_ptr<TreeEntry>> trees_;
    std::unordered_set<std::string> activeTreeIds_;
    std::set<std::string> pendingAutoRunTasks_;
    std::set<std::string> pendingFinishedTasks_;    // OnTaskMayHaveFinished calls to run on the timer
    bool taskNodesDirty_ = false;                   // look at the task nodes without waiting for the interval
    uint64_t lastTaskNodePassTick_ = 0;             // GetNowTickMs of the last pass
    std::map<std::string, std::string> taskNodeIdle_;  // TaskWaitKey -> why nothing can start the task
    std::string activeLaunchingQueueName_;
    BtStallTracker stallTracker_;  // first-seen times of stuck stops (in memory; a restart starts over)
    int64_t stallAfterMs_ = kStalledAfterMs;     // how long work may stay stuck (tests lower it)
    std::atomic<bool> stallAutoCheck_{true};     // false: TimerLoop leaves the stall pass to the tests

    mutable uint64_t remainingCacheRev_ = 0;
    mutable bool remainingCacheValid_ = false;
    mutable BtRemainingInfo remainingCache_;

    std::atomic<uint64_t> stateRev_{1};
    std::atomic<bool> stopped_{false};
    std::thread timerThread_;
};

bool BuildCardBtDefinition(const std::string& taskId,
                           const nlohmann::json& taskCardDefaults,
                           const nlohmann::json& showDoc,
                           nlohmann::json& outBtDef,
                           std::string& outBtId,
                           std::string& outDirId,
                           std::string& outError);

} // namespace pc
