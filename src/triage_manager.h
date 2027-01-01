#pragma once

#include "nlohmann/json.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pc {

class BtManager;
class ProcessManager;
class TaskQueueManager;

// 102-7: an ignore/ack decision closes its direction; every other decision leaves it open.
inline bool TriageDecisionClosesDirection(const std::string& candidateId) {
    return candidateId == "ignore" || candidateId == "ack";
}

// DirectionClose keeps its small result vocabulary; a decision is mapped onto it here so the
// closed record can still say what the person chose.
inline std::string TriageDecisionCloseResult(const std::string& candidateId) {
    return candidateId == "ack" ? "succeeded" : "ignored";
}

// Legacy (pre-0.10) failures whose triage decision was already recorded count as closed.
inline bool TriageLegacyDecisionIsClosed(const std::string& state) {
    return state == "ignored" || state == "resolved" || state == "acted";
}

class TriageManager {
public:
    TriageManager(ProcessManager& pm, TaskQueueManager& tqm, BtManager* btm);
    ~TriageManager();

    TriageManager(const TriageManager&) = delete;
    TriageManager& operator=(const TriageManager&) = delete;

    void Start();
    void Stop();
    std::string List(const std::string& state = "pending", int64_t sinceVersion = -1,
                     bool includeVersion = false);
    std::string Get(const std::string& id);
    // Insert (or reopen) one externally produced card without touching the other cards.
    // Returns the card id, or an empty string when the card has no key.
    std::string AddCard(const nlohmann::json& card);
    std::string RequestAdvice(const std::string& id);
    std::string Decide(const std::string& id, const std::string& candidateId,
                       const std::string& reason, const nlohmann::json& params,
                       const std::string& by = "human");
    std::string Acknowledge(const std::string& id, bool allAuto = false);
    // 093-5: lets the IPC layer implement the `update_routine` candidate as a routine ask
    // (the triage manager itself owns no RoutineManager). Returns the routine_ask JSON.
    using RoutineAskHandler = std::function<std::string(const std::string& name,
                                                        const std::string& cwd,
                                                        const std::string& request)>;
    void SetRoutineAskHandler(RoutineAskHandler handler) { routineAskHandler_ = std::move(handler); }
    using RoutineRunHandler = std::function<std::string(const std::string& name, const std::string& cwd)>;
    void SetRoutineRunHandler(RoutineRunHandler handler) { routineRunHandler_ = std::move(handler); }
    // Hands pending cards (the given ids, or every pending card when allPending) to a non-interactive
    // supervisor worker, run as a hidden job in queue `_supervisor` with a timeout. The cards stay pending;
    // the worker records its decisions with `hancho-cli triage decide`.
    std::string Handoff(const std::vector<std::string>& ids, bool allPending);
    // A person takes the card over by hand (e.g. in the Claude desktop app): marks it "manual, working",
    // notes it on the job, and returns a prompt for that conversation.
    std::string MarkManual(const std::string& id);
    // Test hook (PF-06b): how many refreshes took the full path, i.e. were not stopped by the early exit.
    uint64_t FullRefreshCountForTest() const { return fullRefreshes_.load(); }

private:
    void Refresh();
    void RefreshGuarded();
    void RefreshIfStale();
    void Loop();
    void SaveLocked();
    void PumpAdvice();
    // Runs the advice engine as an ordinary worker process (not a queue job) so an answer
    // starts immediately instead of waiting behind the task queue.
    void StartAdviceProcess(const nlohmann::json& card, const std::string& adviceId,
                            const std::string& engineName, const std::string& modelName);
    // Both return true when they changed the store (the caller saves it).
    bool UpdateHandoffsLocked(const nlohmann::json& supervisorJobs);
    // Follows each handled card's job to the end of its lifecycle (rerunning, succeeded, failed again,
    // cancelled, not rerun) and links a card to the card that follows it.
    bool UpdateOutcomesLocked(const nlohmann::json& jobs, const nlohmann::json& btStates,
                              const nlohmann::json& btFailures);
    std::string DecideInternal(const std::string& id, const std::string& candidateId,
                               const std::string& reason, const nlohmann::json& params,
                               const std::string& by);
    // True while a card has an advice run or a supervisor handoff in flight (both need the
    // periodic refresh to finish them). Caller holds mutex_.
    bool AdviceOrHandoffActiveLocked() const;

    ProcessManager& pm_;
    TaskQueueManager& tqm_;
    BtManager* btm_ = nullptr;
    std::mutex mutex_;
    std::mutex refreshMutex_;
    std::mutex adviceMutex_;
    std::mutex stopMutex_;
    std::condition_variable stopCv_;
    nlohmann::json store_;
    std::string mode_ = "semi";
    std::string llmMode_ = "uncertain";
    std::string llmEngine_;
    std::string llmModel_;
    // Actions the triage advisor may take. Default is read-only; "run_commands",
    // "write_files" or "use_worker_permissions" opt into the engine's worker permission args.
    RoutineAskHandler routineAskHandler_;
    RoutineRunHandler routineRunHandler_;
    std::vector<std::string> llmPermissions_{"read_files"};
    // The batch supervisor must act, so it defaults to the worker permissions. A person can
    // restrict it to the read-only advice flags when they only want proposals.
    std::vector<std::string> supervisorPermissions_{"use_worker_permissions"};
    // How many advice engines may run at once. The runs are independent processes, but
    // bounding them keeps a burst of new cards from starting one engine per card.
    int llmConcurrency_ = 2;
    std::string supervisorEngine_;
    std::string supervisorModel_;
    int supervisorTimeoutSec_ = 1800;
    std::string language_ = "en";
    // Captured instructions per "jobId#rev", so the once-a-second refresh does not re-fetch them from
    // the task queue for every failed job. Null when the job has no instructions text.
    // Owned by Refresh (refreshMutex_).
    std::unordered_map<std::string, nlohmann::json> instructionsCache_;
    // The pre-0.10 legacy direction-close migration runs once, on the first refresh.
    bool legacyMigrationDone_ = false;
    // 102-8: only jobs/directions reported by taskqueue_changes are inspected; these maps keep
    // the last known snapshot for everything else.
    std::unordered_map<std::string, nlohmann::json> jobsById_;
    std::unordered_map<std::string, nlohmann::json> directionsById_;
    uint64_t lastTaskRev_ = 0;
    // Refreshes that ran the full path (see FullRefreshCountForTest). Atomic: read without refreshMutex_.
    std::atomic<uint64_t> fullRefreshes_{0};
    // PF-06b: the revisions and config file stamp that the last full refresh read, and whether it
    // saw anything that moves with the clock (a running process, an unfinished tree or job). Refresh
    // returns early when no revision or stamp moved and nothing is time-sensitive. Owned by Refresh
    // (refreshMutex_). The stamp is kept as its parts (mtime, size, exists) to keep this header light.
    bool initialized_ = false;
    bool timeSensitive_ = true;
    uint64_t lastBtRev_ = 0;
    uint64_t lastProcessRev_ = 0;
    uint64_t lastConfigMtime_ = 0;
    uint64_t lastConfigSize_ = 0;
    bool lastConfigExists_ = false;
    // triage_list output per request key. Guarded by mutex_. Cleared whenever storeRev_ changes, so it is
    // only reused while the card store (and mode) are unchanged.
    uint64_t storeRev_ = 1;
    std::unordered_map<std::string, std::string> listCache_;
    uint64_t listCacheRev_ = 0;
    // Cards whose decision is in progress (action running, not yet recorded). A second decision for
    // the same card is refused, so a person's click and an automatic decision cannot both act on it.
    std::unordered_set<std::string> deciding_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> lastRefreshTickMs_{0};
    std::thread thread_;
};

} // namespace pc
