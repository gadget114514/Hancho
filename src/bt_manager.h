#pragma once

#include "behavior_tree.h"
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

    void LoadPersistedTrees();
    void TimerLoop();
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
    std::string activeLaunchingQueueName_;

    mutable uint64_t remainingCacheRev_ = 0;
    mutable bool remainingCacheValid_ = false;
    mutable BtRemainingInfo remainingCache_;

    std::atomic<uint64_t> stateRev_{1};
    std::atomic<bool> stopped_{false};
    std::thread timerThread_;
};

} // namespace pc
