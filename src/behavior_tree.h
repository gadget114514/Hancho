#pragma once

// Core Behavior Tree (BT) engine for Hancho (doc/obsoleted/behavior-tree-plan.md).
// Pure logic only: no GUI, no IPC, no process launching, no dependency on TaskQueueManager.

#include "worker_engines.h"
#include "bt_state.h"
#include "nlohmann/json.hpp"

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace pc {

// Variable values shown to an LLM (tool replies, escalation packets) are cut to this
// many bytes; a worker's ${<id>.result} alone can be 64 KB. bt_get returns them in full.
constexpr size_t kBtVarPreviewBytes = 200;

// Returns v unchanged when it fits in maxBytes; otherwise a UTF-8-safe prefix followed
// by " ...[truncated, N bytes]".
std::string BtVarPreview(const std::string& v, size_t maxBytes = kBtVarPreviewBytes);

// Automatic wait-and-retry on a rate limit (doc/bt-spec.md "Rate limits"). Hancho waits and
// retries on the same engine only when the reset is known and at most kBtShortRateLimitWaitSec
// away, and at most kBtShortRateLimitMaxRetries times for one step. Every other rate limit
// switches engine at once, or stops and reports when no candidate is left. The built-in
// templates write these two numbers as literals; tests check that they match.
constexpr int kBtShortRateLimitWaitSec = 60;
constexpr int kBtShortRateLimitMaxRetries = 3;

// Wall clock in epoch milliseconds (the reset time from a rate_limit event is epoch seconds).
inline int64_t BtWallClockEpochMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

// True when the reset time is known (> 0) and is at most kBtShortRateLimitWaitSec after
// nowEpochMs. An unknown reset (0 or negative) is never short, so it switches engine.
inline bool IsShortRateLimitReset(int64_t resetsAtEpochSec, int64_t nowEpochMs) {
    if (resetsAtEpochSec <= 0) return false;
    const int64_t remainMs = resetsAtEpochSec * 1000 - nowEpochMs;
    return remainMs <= static_cast<int64_t>(kBtShortRateLimitWaitSec) * 1000;
}

// Reset time (epoch seconds) from a failure diagnostic (detail.resetsAtEpochSec); 0 when absent.
inline int64_t BtRateLimitResetEpochSec(const nlohmann::json& diagnostic) {
    if (!diagnostic.is_object() || !diagnostic.contains("detail") || !diagnostic["detail"].is_object()) {
        return 0;
    }
    const auto& detail = diagnostic["detail"];
    if (!detail.contains("resetsAtEpochSec") || !detail["resetsAtEpochSec"].is_number_integer()) return 0;
    return detail["resetsAtEpochSec"].get<int64_t>();
}

struct BtJobIdle {
    int outputSec = 0;
    int cpuSec = 0;
    int firstEventSec = 0;
    bool configured = false;
};

struct BtJobSuccess {
    int exitCode = 0;
    std::vector<std::string> filesNewer;
    std::string outputRegex;
    std::string testReport;
    std::string contentFile;
    long long minBytes = 0;
    std::string contentRegex;
    bool contentFileOnly = false;
    bool engineResult = false;
};

struct BtJobResources {
    std::vector<std::string> write;
    std::vector<std::string> read;
    bool empty() const { return write.empty() && read.empty(); }
};

struct BtBatchItem {
    std::string id;
    std::string command;
};

struct BtJobSpec {
    std::string btId;
    std::string nodeId;
    std::string nodeKey;
    int run = 1;
    std::string proposedJobId;
    std::string queueName;  // empty: the tree's queue
    std::string command;
    std::string summary;
    std::string cwd;
    int timeoutSec = 0;
    int estimateSec = 0;  // optional expected duration for ETA display (0 = use timeoutSec)
    std::map<std::string, std::string> env;
    BtJobSuccess success;
    BtJobIdle idle;
    BtJobResources resources;
    std::string instructionsText;
    int maxAttempts = 1;
    std::vector<std::string> requiredTools;
    std::vector<BtBatchItem> batch;
    int maxConcurrency = 4;
    bool failFast = false;
};

struct BtWorkerSpec {
    std::string btId;
    std::string nodeId;
    std::string nodeKey;
    int run = 1;
    std::string proposedJobId;
    std::string queueName;  // empty: the tree's queue
    std::string engine;
    std::string model;
    std::string prompt;
    std::string summary;
    std::string cwd;
    int timeoutSec = 0;
    int estimateSec = 0;  // optional expected duration for ETA display (0 = use timeoutSec)
    std::map<std::string, std::string> env;
    BtJobSuccess success;
    BtJobIdle idle;
    BtJobResources resources;
    std::string outputSchema;
    int maxAttempts = 1;
    std::vector<std::string> requiredTools;
    // Usage attribution (kept last: BtWorkerSpec is initialized positionally).
    std::string role;    // "agent" (agent node), "consult" (escalate proxy answer), or "" (unknown)
    std::string cardId;  // card the job belongs to, or ""
};

class IBtJobRunner {
public:
    virtual ~IBtJobRunner() = default;
    // Returns the assigned job id (typically spec.proposedJobId), or "" when launch failed.
    virtual std::string StartJob(const BtJobSpec& spec) = 0;
    virtual std::string StartWorker(const BtWorkerSpec& spec) {
        (void)spec;
        return "";
    }
    virtual void CancelJob(const std::string& jobId) = 0;
};

// Result of a health probe (091-3). A failed probe carries a failure class that can be
// handled by `switchEngineOn` ("probe_failed", "startup_hang", "auth_error").
struct BtProbeResult {
    bool ok = false;
    int elapsedMs = 0;
    std::string failureClass;
    std::string detail;
    bool cached = false;
};

// Injected health prober. The BT core stays process-agnostic; BtManager wires the real
// engine-registry based prober and tests use a fake.
class IBtProber {
public:
    virtual ~IBtProber() = default;
    virtual BtProbeResult Probe(const std::string& engine, const std::string& model,
                                int timeoutSec) = 0;
    virtual BtProbeResult ProbeUncached(const std::string& engine, const std::string& model,
                                        int timeoutSec) {
        return Probe(engine, model, timeoutSec);
    }
};

struct BtEngineHealthInfo {
    bool isDown = false;
    int64_t nextProbeAtMs = 0;
    int64_t retryAtMs = 0;
};

// Shared engine health (091-6). The BT core stays storage-agnostic: BtManager wires the
// file-backed registry and tests use a fake.
class IBtEngineHealth {
public:
    virtual ~IBtEngineHealth() = default;
    virtual bool IsDown(const std::string& /*engine*/, const std::string& /*model*/) const { return false; }
    // Single-lookup coalesced health query. The default keeps older fakes working by
    // falling back to the three individual virtual calls.
    virtual BtEngineHealthInfo GetEngineHealthInfo(const std::string& engine, const std::string& model) const {
        BtEngineHealthInfo info;
        info.isDown = IsDown(engine, model);
        if (info.isDown) {
            info.nextProbeAtMs = NextProbeAtMs(engine, model);
            info.retryAtMs = RetryAtMs(engine, model);
        }
        return info;
    }
    virtual void MarkDown(const std::string& /*engine*/, const std::string& /*model*/,
                          const std::string& /*failureClass*/, const std::string& /*detail*/,
                          int64_t /*nowMs*/) {}
    virtual void MarkHealthy(const std::string& /*engine*/, const std::string& /*model*/,
                             const std::string& /*reason*/, int64_t /*nowMs*/) {}
    virtual void RecordFailedProbe(const std::string& /*engine*/, const std::string& /*model*/,
                                   const std::string& /*failureClass*/, const std::string& /*detail*/,
                                   int64_t /*nowMs*/) {}
    virtual int64_t NextProbeAtMs(const std::string& /*engine*/, const std::string& /*model*/) const { return 0; }
    virtual int64_t RetryAtMs(const std::string& /*engine*/, const std::string& /*model*/) const { return 0; }
    virtual bool IsDownWorthy(const std::string& failureClass) const {
        return failureClass == "startup_hang" || failureClass == "probe_failed" ||
               failureClass == "startup_timed_out" ||
               failureClass == "rate_limited" || failureClass == "quota";
    }
    // Approved candidates for a role, sorted by rank (consult / supervisor fallbacks).
    virtual std::vector<std::pair<std::string, std::string>> Candidates(
        const std::string& /*list*/) const { return {}; }
};

// A job/worker leaf that is still idle and will start later if the tree keeps its current
// branch. The task queue treats these as provisional rows; they are re-derived from the tree
// state on every query, so a branch change (retry, fallback, if, cancel) drops stale rows
// without any explicit unregister step.
struct BtPlannedTask {
    std::string btId;
    std::string nodeKey;
    std::string type;       // "exec" or "agent"
    std::string summary;
    std::string queueName;
    std::string proposedJobId;  // job id the leaf will get when it starts
    int estimateSec = 0;    // estimateSec when set, otherwise timeoutSec
};

// A running `task` node: it waits for another Hancho task. The BT core only records the wait.
// BtManager starts the task's cards and reports the end with FinishTaskWait.
struct BtTaskWait {
    std::string nodeKey;
    int run = 0;             // the node's run this wait belongs to
    std::string taskId;      // with variables expanded
    bool startCards = true;  // mode "run"; false for mode "wait"
    bool force = false;      // start although the task's own prerequisites have not succeeded
    int timeoutSec = 0;      // 0 = no limit
    int64_t deadlineMs = 0;  // epoch ms, 0 = no limit
};

struct BtLimits {
    int maxNodeRuns = 200;
    int maxWallSec = 86400;
};

struct BtSwitchRule {
    std::string failureClass;
    int after = 1;
};

struct BtSwitchLimits {
    int maxCandidates = 3;
    int maxSec = 0;
    bool stopOnSameSymptom = true;
    bool configured = false;
};

struct BtWorkerDefaults {
    std::string engine;
    std::string model;
};

// Tree-level defaults (doc/obsoleted/HanchoExpectations.md 8.2). A node's explicit values always win,
// including an explicit 0. `configured` on the idle fields means the default block was present.
struct BtDefaults {
    BtWorkerDefaults worker;       // engine/model from the top-level "worker" block
    BtJobIdle workerIdle;
    int workerMaxAttempts = 0;     // 0 = not specified
    bool workerProbe = false;
    bool hasWorkerProbe = false;
    std::vector<BtSwitchRule> workerSwitchEngineOn;
    BtSwitchLimits workerSwitchLimits;
    BtJobIdle jobIdle;

    bool hasWorkerIdle() const { return workerIdle.configured; }
    bool hasJobIdle() const { return jobIdle.configured; }
};

// A non-fatal lint finding from `bt validate` (doc/obsoleted/HanchoExpectations.md 8.4). Warnings never
// fail validation; --strict turns them into errors.
struct BtWarning {
    std::string path;
    std::string code;
    std::string alias;
    std::string message;
    std::string suggestion;
};

struct BtEvent {
    uint64_t seq = 0;
    int64_t timestampMs = 0;
    std::string type;      // "nodeStarted", "nodeFinished", "varSet", "escalated", "btFinished"
    std::string btId;
    std::string nodeKey;
    std::string state;
    std::string detail;
    std::string varName;
    std::string varValue;
    int run = 0;
};

struct BtEscalationPacket {
    std::string btId;
    std::string nodeKey;
    int run = 0;
    std::string intent;
    std::string question;
    std::string guidance;
    std::vector<std::string> expect;
    std::string json;
    std::string markdown;
};

class BehaviorTree {
public:
    BehaviorTree();
    ~BehaviorTree();

    BehaviorTree(BehaviorTree&&) noexcept;
    BehaviorTree& operator=(BehaviorTree&&) noexcept;
    BehaviorTree(const BehaviorTree&) = delete;
    BehaviorTree& operator=(const BehaviorTree&) = delete;

    // Validates a BT JSON definition without running it. All errors include the offending JSON path.
    static bool ValidateJson(const std::string& jsonText,
                             const IBtEngineCatalog* catalog,
                             std::vector<std::string>& outErrors);
    static bool ValidateJson(const std::string& jsonText,
                             const IBtEngineCatalog* catalog,
                             std::string& outError);
    // Same validation plus the hang-protection lint warnings. Errors and warnings are
    // independent: a tree can be valid (no errors) but still carry warnings.
    static bool ValidateJson(const std::string& jsonText,
                             const IBtEngineCatalog* catalog,
                             std::vector<std::string>& outErrors,
                             std::vector<BtWarning>& outWarnings);

    // JSON response shared by the CLI/IPC/MCP `bt validate` entry points. With strict=true,
    // warnings become errors and the response reports ok=false / valid=false.
    static std::string ValidateResponse(const std::string& jsonText,
                                        const IBtEngineCatalog* catalog,
                                        bool strict);

    // Parses and validates a fresh BT definition in one pass. The overload with
    // outWarnings also returns the lint warnings collected during the same parse.
    bool LoadDefinition(const std::string& jsonText,
                        const IBtEngineCatalog* catalog,
                        std::string& err);
    bool LoadDefinition(const std::string& jsonText,
                        const IBtEngineCatalog* catalog,
                        std::string& err,
                        std::vector<BtWarning>* outWarnings);
    // Same as LoadDefinition(jsonText, ...) when the caller already parsed the document.
    bool LoadDefinitionJson(const nlohmann::json& doc,
                            const IBtEngineCatalog* catalog,
                            std::string& err,
                            std::vector<BtWarning>* outWarnings = nullptr);

    // Restores a tree from its persisted state JSON (section 7) so ticking can continue after restart.
    bool LoadFromStateJson(const std::string& jsonText,
                           const IBtEngineCatalog* catalog,
                           int64_t nowMs,
                           std::string& err);
    bool LoadFromStateJson(const std::string& jsonText,
                           const IBtEngineCatalog* catalog,
                           std::string& err);

    void SetJobRunner(IBtJobRunner* runner) { runner_ = runner; }
    void SetEngineCatalog(const IBtEngineCatalog* catalog) { catalog_ = catalog; }
    void SetProber(IBtProber* prober) { prober_ = prober; }
    void SetEngineHealth(IBtEngineHealth* health) { health_ = health; }

    // Execution entry points (event-driven tick, section 5.2).
    void Start(int64_t nowMs, bool paused = false);

    void OnJobFinished(const std::string& jobId,
                       bool succeeded,
                       int exitCode,
                       const std::string& logFile,
                       const std::string& logTail,
                       int64_t nowMs);

    void OnJobFinished(const std::string& jobId,
                       bool succeeded,
                       int exitCode,
                       const std::string& logFile,
                       const std::string& logTail,
                       int64_t nowMs,
                       const std::string& finalResponse,
                       const std::string& resultFileJson,
                       const std::string& failDetail = "");

    void OnJobFinished(const std::string& jobId,
                       bool succeeded,
                       int exitCode,
                       const std::string& logFile,
                       const std::string& logTail,
                       const std::string& finalResponse,
                       const std::string& resultFileJson,
                       int64_t nowMs,
                       const std::string& failDetail = "");

    // As above, with the taskqueue failure diagnostic JSON for the finished attempt. The
    // diagnostic fields become ${<node>.failureClass} etc. (doc/obsoleted/HanchoExpectations.md 8.1).
    void OnJobFinished(const std::string& jobId,
                       bool succeeded,
                       int exitCode,
                       const std::string& logFile,
                       const std::string& logTail,
                       int64_t nowMs,
                       const std::string& finalResponse,
                       const std::string& resultFileJson,
                       const std::string& failDetail,
                       const std::string& failureDiagnosticJson);

    void OnTimer(int64_t nowMs);
    void Tick(int64_t nowMs);

    // Earliest active timer deadline in ms (wait, timeout, escalate fallback/timeout), or 0 when none.
    int64_t NextWakeMs() const;
    // The stall check's view of NextWakeMs (doc/bt-spec.md "stalled"): only real scheduled work
    // (wait, retry, escalate fallback/answer deadlines). A time limit (timeout node, maxWallSec)
    // is not progress, so it is left out. 0 when none.
    int64_t StallWakeMs() const;
    bool HasWaitingForEngine() const;
    int OnEngineRecovered(const std::string& engine, const std::string& model, int64_t nowMs);
    bool Wake(const std::string& nodeKey, int64_t nowMs, int& outWoken, std::string& err);

    // The supervisor takes the work over at an escalate node: the answer "takeover" is recorded there
    // and the rest of the tree is cancelled, so nothing runs or succeeds in the supervisor's place.
    bool TakeOver(const std::string& nodeKey, const std::string& rationale,
                  const std::map<std::string, std::string>& vars, int64_t nowMs, std::string& err);
    bool Resume(const std::string& nodeKey,
                const std::string& answer,
                const std::string& rationale,
                const std::map<std::string, std::string>& vars,
                int64_t nowMs,
                std::string& err);

    void Cancel(int64_t nowMs);

    // Checks a retry without changing anything: the tree must be loaded and not running, the
    // target must exist, no sequence before the target may hold a failed step, and the attempt
    // budget must allow it (see Retry). Callers that must not touch other state (a paused task
    // queue) call this first; Retry runs it too.
    bool CheckRetryFrom(const std::string& fromNodeKey,
                        bool resetCounters,
                        std::string& err) const;

    bool Retry(const std::string& fromNodeKey,
               bool resetCounters,
               int64_t nowMs,
               std::string& err);

    bool UpdateNode(const std::string& nodeKey,
                    const std::string& nodeJsonText,
                    int64_t nowMs,
                    std::string& err);

    bool UpdateDefinition(const std::string& jsonText,
                          const std::string& targetNodeKey,
                          int64_t nowMs,
                          std::string& err);

    bool UpdateDefinition(const std::string& jsonText,
                          int64_t nowMs,
                          std::string& err);

    bool AppendNode(const std::string& parentNodeKey,
                    const std::string& nodeJsonText,
                    int64_t nowMs,
                    std::string& err);

    bool InsertNodeAfter(const std::string& afterNodeKey,
                         const std::string& nodeJsonText,
                         int64_t nowMs,
                         std::string& err);

    bool ReplaceNode(const std::string& targetNodeKey,
                     const std::string& nodeJsonText,
                     int64_t nowMs,
                     std::string& err);

    bool PruneNode(const std::string& targetNodeKey,
                   int64_t nowMs,
                   std::string& err);

    bool SetPaused(bool paused, int64_t nowMs, std::string& err);

    // Stall check (doc/bt-spec.md, "stalled"): delivers a failure of class "stalled" with `detail`
    // to the running job `jobId`, or, when jobId is empty, to the deepest running node. The
    // tree's catch and gate take over; a catch handler never retries a stalled failure, and the
    // gate goes straight to the supervisor. Returns false when there is nothing to fail.
    bool FailStalled(const std::string& jobId, const std::string& detail, int64_t nowMs);

    // `task` nodes that are running now, in tree order.
    std::vector<BtTaskWait> TaskWaits() const;
    // Shows what a running `task` node waits for. Returns true when the text changed.
    bool NoteTaskWait(const std::string& nodeKey, int run, const std::string& detail, int64_t nowMs);
    // Ends a running `task` node. taskState becomes ${<node>.state}; a failure carries failureClass,
    // so catch handlers and gates see it like a failed job. Returns false when that run of the node
    // no longer waits (cancelled, retried or already ended).
    bool FinishTaskWait(const std::string& nodeKey, int run, bool succeeded, const std::string& taskState,
                        const std::string& failureClass, const std::string& detail, int64_t nowMs);

    // State and getters
    const std::string& Id() const { return id_; }
    const std::string& Summary() const { return summary_; }
    const std::string& Intent() const { return intent_; }
    // Task (lineage) this BT belongs to. Empty when the BT was started without --task.
    const std::string& TaskId() const { return taskId_; }
    const std::string& DirectionId() const { return directionId_; }
    void SetDirectionId(const std::string& id) { directionId_ = id; }
    bool Triage() const { return triage_; }
    void SetTriage(bool triage) { triage_ = triage; hasTriage_ = true; }
    // Marks a freshly registered tree as planned: it is persisted and visible, but no
    // jobs are created until Start/Tick runs it.
    void MarkPlanned(int64_t nowMs);
    const std::string& TaskQueueName() const { return taskqueue_; }
    const std::string& Cwd() const { return cwd_; }
    const std::string& ResultsDir() const { return resultsDir_; }
    void SetResultsDir(const std::string& dir) { resultsDir_ = dir; }
    const std::string& DataDir() const { return dataDir_; }
    void SetDataDir(const std::string& dir) { dataDir_ = dir; }
    const std::string& NotifyFile() const { return notifyFile_; }
    const std::string& State() const { return state_; }
    const std::string& Detail() const { return detail_; }
    const std::string& CreatedAt() const { return createdAt_; }
    const std::string& UpdatedAt() const { return updatedAt_; }
    int NodeRuns() const { return nodeRuns_; }
    const BtLimits& Limits() const { return limits_; }
    const BtDefaults& Defaults() const { return defaults_; }
    const std::map<std::string, std::string>& Vars() const { return vars_; }

    std::vector<std::string> RunningJobIds() const;
    bool IsJobRunning(const std::string& jobId) const;

    std::string GetVar(const std::string& name, bool* outFound = nullptr) const;
    std::string NodeState(const std::string& nodeKey) const;
    std::string NodeDetail(const std::string& nodeKey) const;
    int NodeRunCount(const std::string& nodeKey) const;
    std::vector<std::string> NodeJobs(const std::string& nodeKey) const;

    // Estimated seconds of work left in job/worker leaves that have not started yet. Jobs that
    // are already running are counted by the task queue, so they contribute 0 here. The value
    // follows the current branch of the tree (retry/repeat multiply future attempts, parallel
    // takes the longest child, sequence sums, fallback/if take the active path).
    int64_t PendingEstimateSec() const;
    // Job/worker leaves still idle on the current execution path, in the order they will start.
    std::vector<BtPlannedTask> PlannedTasks() const;

    bool GetEscalationPacket(const std::string& nodeKey, BtEscalationPacket& out) const;
    BtEscalationPacket GetCurrentEscalationPacket() const;
    std::string GetEscalationPacketJson(const std::string& nodeKey = "") const;
    std::string GetEscalationPacketMarkdown(const std::string& nodeKey = "") const;

    // Persisted state format (section 7), compatible with ParseBtDebugTree.
    std::string ToStateJson() const;
    // Same document built directly in memory (no serialize/parse round-trip).
    nlohmann::json ToStateJsonObject() const;
    // Triage's failed-escalation entries for this tree, appended to outFailures. Walks the in-memory
    // nodes directly (no state document is built or parsed). Entries and field order match the
    // state-document walk. Read-only, touches no lock of its own: the caller must hold the lock that
    // guards this tree (BtManager::mutex_). Does not call back into BtManager or TriageManager.
    void CollectFailedEscalations(nlohmann::json& outFailures) const;
    // Compact one-line-per-node text view used by bt_wait / bt_get summaries.
    std::string FormatCompactText() const;
    // Running node ids (current deepest node + all running ids), derived from the live nodes.
    void RunningNodeKeys(std::string& outCurrentNode,
                         std::vector<std::string>& outRunningNodes) const;
    // True when any node has success.filesNewer or a fileNewer condition.
    bool UsesFileNewer() const { return usesFileNewer_; }
    // Original definition JSON (preserving top-level initial vars and definition structure,
    // without runtime state fields). Suitable for restarting the tree from scratch.
    std::string DefinitionJson() const;

    const std::vector<BtEvent>& Events() const { return events_; }
    std::vector<BtEvent> GetEventsSince(uint64_t sinceSeq) const;
    // Highest event sequence emitted so far (0 when nothing has been emitted yet).
    uint64_t LastEventSeq() const { return nextEventSeq_ == 0 ? 0 : nextEventSeq_ - 1; }
    uint64_t Version() const { return version_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    IBtJobRunner* runner_ = nullptr;
    const IBtEngineCatalog* catalog_ = nullptr;
    IBtProber* prober_ = nullptr;
    IBtEngineHealth* health_ = nullptr;

    std::string id_;
    std::string summary_;
    std::string intent_;
    std::string taskId_;
    std::string directionId_;
    bool triage_ = true;
    bool hasTriage_ = false;
    std::string taskqueue_;
    std::string cwd_;
    std::string resultsDir_;
    std::string dataDir_;
    std::string notifyFile_;
    BtLimits limits_;
    BtDefaults defaults_;
    BtWorkerDefaults workerDefaults_;
    std::string state_ = "idle";
    std::string detail_;
    int nodeRuns_ = 0;
    int nextJobSeq_ = 1;
    int maxConsecutiveSameFailures_ = 0;
    int consecutiveSameFailures_ = 0;
    std::string lastFailureReason_;
    int64_t startMs_ = 0;
    std::string createdAt_;
    std::string updatedAt_;
    std::map<std::string, std::string> vars_;
    std::vector<BtEvent> events_;
    uint64_t nextEventSeq_ = 1;
    uint64_t version_ = 0;
    bool usesFileNewer_ = false;

    void EmitEvent(int64_t nowMs,
                   const std::string& type,
                   const std::string& nodeKey = "",
                   const std::string& state = "",
                   const std::string& detail = "",
                   int run = 0,
                   const std::string& varName = "",
                   const std::string& varValue = "");
    void BumpVersion(int64_t nowMs);
};

} // namespace pc
