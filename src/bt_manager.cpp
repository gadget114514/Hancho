#include "bt_manager.h"
#include "behavior_tree_internal.h"
#include "common.h"
#include "llm_config.h"
#include "worker_probe.h"
#include "engine_health.h"
#include "nlohmann/json.hpp"

#ifdef _WIN32
#include <windows.h>
#endif
#include <algorithm>
#include <chrono>

namespace pc {

namespace {

thread_local bool t_inBtRunnerCancel = false;

struct ScopedCancelGuard {
    bool prev;
    ScopedCancelGuard() : prev(t_inBtRunnerCancel) { t_inBtRunnerCancel = true; }
    ~ScopedCancelGuard() { t_inBtRunnerCancel = prev; }
};

std::string TrimTrailingCrLf(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) {
        s.pop_back();
    }
    return s;
}

std::string ShortNodeName(const std::string& btId, const std::string& nodeKey) {
    std::string prefix = btId + "/";
    if (nodeKey.rfind(prefix, 0) == 0) {
        return nodeKey.substr(prefix.size());
    }
    return nodeKey;
}

std::string GroupStartTimestamp(const std::string& createdAt) {
    const int64_t epoch = memory_inject_detail::ParseIsoEpoch(createdAt);
    if (epoch <= 0) return std::string();
    time_t t = static_cast<time_t>(epoch);
    std::tm tmLocal = {};
    if (!LocalTimeFromSec(&t, &tmLocal)) return std::string();
    char buf[64] = {};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                  tmLocal.tm_year + 1900, tmLocal.tm_mon + 1, tmLocal.tm_mday,
                  tmLocal.tm_hour, tmLocal.tm_min, tmLocal.tm_sec);
    return buf;
}

nlohmann::json BuildAddBtJobJson(const std::string& jobId,
                                 const std::string& summary,
                                 const std::string& command,
                                 const std::string& cwd,
                                 const std::string& instructionsText,
                                 int timeoutSec,
                                 int estimateSec,
                                 int maxAttempts,
                                 const std::map<std::string, std::string>& env,
                                 const BtJobResources& resources,
                                 const BtJobSuccess& success,
                                 const BtJobIdle& idle) {
    nlohmann::json j;
    j["id"] = jobId;
    j["summary"] = summary.empty() ? jobId : summary;
    j["command"] = command;
    if (!cwd.empty()) j["cwd"] = cwd;
    if (!instructionsText.empty()) j["instructions_text"] = instructionsText;
    j["timeout_sec"] = timeoutSec > 0 ? timeoutSec : 1800;
    if (estimateSec > 0) j["estimate_sec"] = estimateSec;
    j["max_attempts"] = maxAttempts >= 1 ? maxAttempts : 1;
    if (!env.empty()) j["env"] = env;
    if (!resources.write.empty() || !resources.read.empty()) {
        j["resources"] = {
            {"write", resources.write},
            {"read", resources.read}
        };
    }
    nlohmann::json succObj;
    succObj["exit_code"] = success.exitCode;
    if (!success.filesNewer.empty()) succObj["files_newer"] = success.filesNewer;
    if (!success.outputRegex.empty()) succObj["output_regex"] = success.outputRegex;
    if (!success.testReport.empty()) succObj["test_report"] = success.testReport;
    if (!success.contentFile.empty()) succObj["content_file"] = success.contentFile;
    if (success.minBytes > 0) succObj["min_bytes"] = success.minBytes;
    if (!success.contentRegex.empty()) succObj["content_regex"] = success.contentRegex;
    if (success.contentFileOnly) succObj["content_file_only"] = true;
    if (success.engineResult) succObj["engine_result"] = true;
    j["success"] = std::move(succObj);
    if (idle.configured || idle.outputSec > 0 || idle.cpuSec > 0 || idle.firstEventSec > 0) {
        j["idle"] = {
            {"output_sec", idle.outputSec},
            {"cpu_sec", idle.cpuSec},
            {"first_event_sec", idle.firstEventSec}
        };
    }
    return j;
}

} // namespace

int64_t BtManager::NowEpochMs() {
    auto now = std::chrono::system_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
}

std::wstring BtManager::GetBtDirectoryWide() {
    std::wstring dir = PathJoinWide(GetLogsDirectoryWide(), L"behaviortrees");
    EnsureDirectoryWide(dir);
    return dir;
}

std::wstring BtManager::GetBtStateFileWide(const std::string& btId) {
    return PathJoinWide(GetBtDirectoryWide(), Utf8ToWide(SanitizeFileNameComponent(btId))) + L".json";
}

std::wstring BtManager::GetBtEventsFileWide(const std::string& btId) {
    return PathJoinWide(GetLogsDirectoryWide(), L"bt-" + Utf8ToWide(SanitizeFileNameComponent(btId)) + L".events.jsonl");
}

std::wstring BtManager::GetBtResultFileWide(const std::string& btId, const std::string& jobId) {
    std::wstring btDir = PathJoinWide(GetBtDirectoryWide(), Utf8ToWide(SanitizeFileNameComponent(btId)));
    EnsureDirectoryWide(btDir);
    std::wstring resDir = PathJoinWide(btDir, L"results");
    EnsureDirectoryWide(resDir);
    return PathJoinWide(resDir, Utf8ToWide(SanitizeFileNameComponent(jobId))) + L".json";
}

std::wstring BtManager::GetBtEscalationFileWide(const std::string& btId,
                                                const std::string& nodeKey,
                                                int run,
                                                const std::wstring& ext) {
    std::wstring btDir = PathJoinWide(GetBtDirectoryWide(), Utf8ToWide(SanitizeFileNameComponent(btId)));
    EnsureDirectoryWide(btDir);
    std::wstring escDir = PathJoinWide(btDir, L"escalations");
    EnsureDirectoryWide(escDir);
    std::string shortNode = ShortNodeName(btId, nodeKey);
    return PathJoinWide(escDir, Utf8ToWide(SanitizeFileNameComponent(shortNode))) +
           L"." + std::to_wstring(run > 0 ? run : 1) + ext;
}

BtManager::BtManager(ProcessManager& pm, TaskQueueManager& tqm)
    : pm_(pm), tqm_(tqm) {
    std::string engErr;
    ReloadEngines(engErr);

    tqm_.SetJobFinishedCallback([this](const TaskQueueJob& job, const std::string& finalState) {
        OnTaskQueueJobFinished(job, finalState);
    });
    tqm_.SetBtRetryCallback([this](const TaskQueueBtRef& ref, bool resetCounters, std::string& outError) {
        return OnTaskQueueBtRetry(ref, resetCounters, outError);
    });
    tqm_.SetBtCancelCallback([this](const std::string& btId) {
        Cancel(btId);
    });

    LoadPersistedTrees();
    tqm_.ReconcileDirectionClientWatches();
    timerThread_ = std::thread(&BtManager::TimerLoop, this);
}

BtManager::~BtManager() {
    Shutdown();
}

void BtManager::Shutdown() {
    if (stopped_.exchange(true)) return;

    tqm_.SetJobFinishedCallback(nullptr);
    tqm_.SetBtRetryCallback(nullptr);
    tqm_.SetBtCancelCallback(nullptr);

    timerCv_.notify_all();
    waitCv_.notify_all();
    if (timerThread_.joinable()) {
        timerThread_.join();
    }

    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [id, entry] : trees_) {
        (void)id;
        if (entry && entry->tree) {
            SaveStateFileLocked(*entry);
        }
    }
}

bool BtManager::ReloadEngines(std::string& outError) {
    outError.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    engines_.ResetToBuiltins();
    std::wstring enginesPath = PathJoinWide(GetLogsDirectoryWide(), L"engines.json");
    bool ok = true;
    if (PathExistsWide(enginesPath)) {
        std::string text = ReadFileUtf8Wide(enginesPath);
        if (!engines_.LoadFromJson(text, outError)) {
            WriteAuditLog("BT_ENGINES_LOAD", "Failed to load engines.json: " + outError);
            engines_.ResetToBuiltins();
            ok = false;
        }
    }
    for (const auto& [name, def] : engines_.Engines()) {
        tqm_.SetEngineMaxConcurrent(name, def.maxConcurrent);
    }
    return ok;
}

std::string BtManager::DefaultEngine() const {
    return engines_.DefaultEngine();
}

bool BtManager::Knows(const std::string& engine, const std::string& model, std::string& err) const {
    return engines_.Knows(engine, model, err);
}

bool BtManager::IsApprovedForList(const std::string& list, const std::string& engine,
                                  const std::string& model) const {
    llm::Config cfg;
    std::string err;
    if (!llm::Load(llm::DefaultPath(), cfg, err)) return false;
    const bool anyConfigured = !cfg.worker.empty() || !cfg.consult.empty() || !cfg.supervisor.empty();
    // With no lists configured at all, keep the legacy behaviour: the registry is the
    // only gate and a single `engines` candidate is allowed.
    if (!anyConfigured) return true;
    return llm::HasUsable(cfg, list, engine, model);
}

BtProbeResult BtManager::Probe(const std::string& engine, const std::string& model,
                               int timeoutSec) {
    ProbeOptions opts;
    opts.timeoutSec = timeoutSec > 0 ? timeoutSec : 60;
    ProbeOutcome out = ProbeEngine(engines_, engine, model, opts);
    BtProbeResult result;
    result.ok = out.ok;
    result.elapsedMs = out.elapsedMs;
    result.failureClass = out.failureClass;
    result.detail = out.detail;
    result.cached = out.cached;
    return result;
}

BtProbeResult BtManager::ProbeUncached(const std::string& engine, const std::string& model,
                                       int timeoutSec) {
    engine_health::ScopedProbeGuard guard(engine, model);
    if (!guard.Acquired()) {
        BtProbeResult result;
        result.ok = false;
        result.failureClass = "probe_in_flight";
        result.detail = "health probe already in flight";
        return result;
    }
    // Re-check engine-health.json after acquiring the in-flight guard: another thread
    // (or our own pre-lock RunDueHealthProbes pass) may have just finished probing.
    {
        engine_health::Store store;
        std::string err;
        if (engine_health::Load(engine_health::DefaultPath(), store, err)) {
            const engine_health::Entry* e = engine_health::Find(store, engine, model);
            if (e && e->status == "unusable") {
                BtProbeResult result;
                result.ok = false;
                result.failureClass = "engine_unusable";
                result.detail = "engine is unusable (probe limit reached); reset with 'hancho-cli agent health --reset " +
                                engine_health::Key(engine, model) + "'";
                return result;
            }
            if (!e || e->status != "down") {
                BtProbeResult result;
                result.ok = true;
                result.detail = "engine already healthy";
                return result;
            }
            if (!engine_health::ProbeDue(*e, engine_health::NowEpochMs())) {
                BtProbeResult result;
                result.ok = false;
                result.failureClass = "probe_not_due";
                result.detail = "health probe already ran";
                return result;
            }
        }
    }
    ProbeOptions opts;
    opts.timeoutSec = timeoutSec > 0 ? timeoutSec : engine_health::LoadSettings().probeTimeoutSec;
    opts.noCache = true;
    opts.ttlSuccessSec = 0;
    opts.ttlFailureSec = 0;
    ProbeOutcome out = ProbeEngine(engines_, engine, model, opts);
    BtProbeResult result;
    result.ok = out.ok;
    result.elapsedMs = out.elapsedMs;
    result.failureClass = out.failureClass;
    result.detail = out.detail;
    result.cached = out.cached;
    return result;
}

bool BtManager::IsDown(const std::string& engine, const std::string& model) const {
    return GetEngineHealthInfo(engine, model).isDown;
}

BtEngineHealthInfo BtManager::GetEngineHealthInfo(const std::string& engine,
                                                  const std::string& model) const {
    BtEngineHealthInfo info;
    engine_health::Store store;
    std::string err;
    if (!engine_health::Load(engine_health::DefaultPath(), store, err)) return info;
    const engine_health::Entry* e = engine_health::Find(store, engine, model);
    if (!e) return info;
    info.isDown = e->status == "down" || e->status == "unusable";
    info.nextProbeAtMs = e->nextProbeAtMs;
    info.retryAtMs = e->retryAtMs;
    return info;
}

void BtManager::MarkDown(const std::string& engine, const std::string& model,
                         const std::string& failureClass, const std::string& detail,
                         int64_t nowMs) {
    engine_health::MarkDown(engine_health::DefaultPath(), engine, model, failureClass, detail,
                            nowMs, 0, engine_health::LoadSettings());
    timerCv_.notify_all();
}

void BtManager::MarkHealthy(const std::string& engine, const std::string& model,
                            const std::string& reason, int64_t nowMs) {
    engine_health::MarkHealthy(engine_health::DefaultPath(), engine, model, reason, nowMs);
    timerCv_.notify_all();
}

void BtManager::RecordFailedProbe(const std::string& engine, const std::string& model,
                                  const std::string& failureClass, const std::string& detail,
                                  int64_t nowMs) {
    engine_health::RecordFailedProbe(engine_health::DefaultPath(), engine, model, failureClass,
                                     detail, nowMs, engine_health::LoadSettings());
    timerCv_.notify_all();
}

int64_t BtManager::NextProbeAtMs(const std::string& engine, const std::string& model) const {
    engine_health::Store store;
    std::string err;
    if (!engine_health::Load(engine_health::DefaultPath(), store, err)) return 0;
    const engine_health::Entry* e = engine_health::Find(store, engine, model);
    return e ? e->nextProbeAtMs : 0;
}

int64_t BtManager::RetryAtMs(const std::string& engine, const std::string& model) const {
    engine_health::Store store;
    std::string err;
    if (!engine_health::Load(engine_health::DefaultPath(), store, err)) return 0;
    const engine_health::Entry* e = engine_health::Find(store, engine, model);
    return e ? e->retryAtMs : 0;
}

bool BtManager::IsDownWorthy(const std::string& failureClass) const {
    return engine_health::IsDownWorthyFailure(failureClass);
}

std::vector<std::pair<std::string, std::string>> BtManager::Candidates(
    const std::string& list) const {
    std::vector<std::pair<std::string, std::string>> out;
    llm::Config cfg;
    std::string err;
    if (!llm::Load(llm::DefaultPath(), cfg, err)) return out;
    for (const auto& e : llm::Usable(cfg, list)) out.push_back({e.engine, e.model});
    return out;
}

std::string BtManager::LookupQueueNameForBtLocked(const std::string& btId) const {
    auto it = trees_.find(btId);
    if (it != trees_.end() && it->second && it->second->tree) {
        return it->second->tree->TaskQueueName();
    }
    if (!activeLaunchingQueueName_.empty()) {
        return activeLaunchingQueueName_;
    }
    return "bt-" + btId;
}

std::string BtManager::LookupTaskIdForBtLocked(const std::string& btId) const {
    auto it = trees_.find(btId);
    if (it != trees_.end() && it->second && it->second->tree) {
        return it->second->tree->TaskId();
    }
    return "";
}

std::string BtManager::LookupDirectionIdForBtLocked(const std::string& btId) const {
    auto it = trees_.find(btId);
    if (it != trees_.end() && it->second && it->second->tree) {
        return it->second->tree->DirectionId();
    }
    return "";
}

std::string BtManager::UniqueJobId(const std::string& proposedId) const {
    TaskQueueJob existing;
    if (!tqm_.GetJobSnapshot(proposedId, existing)) return proposedId;
    for (int k = 2; k < 10000; ++k) {
        std::string candidate = proposedId + "-r" + std::to_string(k);
        if (!tqm_.GetJobSnapshot(candidate, existing)) return candidate;
    }
    return proposedId;  // give up; AddBtJob reports the clash and the node fails
}

std::string BtManager::StartJob(const BtJobSpec& spec) {
    std::string queueName = !spec.queueName.empty() ? spec.queueName
                                                    : LookupQueueNameForBtLocked(spec.btId);
    const std::string jobId = UniqueJobId(spec.proposedJobId);

    nlohmann::json jobJson = BuildAddBtJobJson(
        jobId,
        spec.summary,
        spec.command,
        spec.cwd,
        spec.instructionsText,
        spec.timeoutSec,
        spec.estimateSec,
        spec.maxAttempts,
        spec.env,
        spec.resources,
        spec.success,
        spec.idle);
    const std::string taskId = LookupTaskIdForBtLocked(spec.btId);
    if (!taskId.empty()) jobJson["task_id"] = taskId;
    const std::string directionId = LookupDirectionIdForBtLocked(spec.btId);
    if (!directionId.empty()) jobJson["direction_id"] = directionId;
    if (!spec.requiredTools.empty()) jobJson["required_tools"] = spec.requiredTools;
    if (!spec.batch.empty()) {
        jobJson.erase("command");
        nlohmann::json batchArr = nlohmann::json::array();
        for (const auto& item : spec.batch) {
            batchArr.push_back({{"id", item.id}, {"command", item.command}});
        }
        jobJson["batch"] = std::move(batchArr);
        jobJson["max_concurrency"] = spec.maxConcurrency > 0 ? spec.maxConcurrency : 4;
        jobJson["fail_fast"] = spec.failFast;
    }

    TaskQueueBtRef ref;
    ref.id = spec.btId;
    ref.node = spec.nodeKey;
    ref.run = spec.run;

    std::string err;
    tqm_.AddBtJob(queueName, jobJson.dump(), ref, err);
    if (!err.empty()) {
        WriteAuditLog("BT_JOB_ERR", "StartJob '" + jobId + "' failed: " + err);
        return "";
    }
    return jobId;
}

std::string BtManager::StartWorker(const BtWorkerSpec& spec) {
    std::string queueName = !spec.queueName.empty() ? spec.queueName
                                                    : LookupQueueNameForBtLocked(spec.btId);
    const std::string jobId = UniqueJobId(spec.proposedJobId);

    std::wstring resultFileW = GetBtResultFileWide(spec.btId, jobId);
    RemoveFileWide(resultFileW);
    const std::string resultPathUtf8 = WideToUtf8(resultFileW);

    const WorkerEngineDef* engDef = engines_.Find(spec.engine);
    int effTimeout = spec.timeoutSec > 0
        ? spec.timeoutSec
        : (engDef && engDef->defaultTimeoutSec > 0 ? engDef->defaultTimeoutSec : 1800);
    BtJobIdle effIdle = spec.idle;
    if (engDef && engDef->idleTimeoutSec > 0 && !effIdle.configured) {
        effIdle.configured = true;
        effIdle.outputSec = engDef->idleTimeoutSec;
        effIdle.cpuSec = 1;
    }
    std::string effOutputSchema = spec.outputSchema;
    std::string instructions = spec.prompt;
    if (engDef && engDef->resultContract == "bounded-swarm-v1") {
        const int softSec = engDef->softTimeoutRatio > 0.0
            ? static_cast<int>(effTimeout * engDef->softTimeoutRatio)
            : static_cast<int>(effTimeout * 0.8);
        instructions +=
            "\n\n---\n## Bounded Swarm Contract\n"
            "1. Complete ONLY the bounded scope above; do not run open-ended sweeps after tasks finish. Close all workers and exit immediately.\n"
            "2. Soft timeout budget: " + std::to_string(softSec) + "s. Stop starting new tasks after this budget, land in-flight work, and exit.\n"
            "3. Never pause for interactive user confirmation. If blocked by ambiguity, write status=\"blocked\" and blockedQuestion to PC_BT_RESULT_FILE and exit immediately.\n";
        if (effOutputSchema.empty()) {
            effOutputSchema =
                R"({"type":"object","properties":{"status":{"type":"string","enum":["completed","partial","blocked"]},"completedItems":{"type":"array","items":{"type":"string"}},"failedItems":{"type":"array","items":{"type":"object","properties":{"id":{"type":"string"},"reason":{"type":"string"},"branch":{"type":"string"}},"required":["id","reason"]}},"blockedQuestion":{"type":"string"},"touchedFiles":{"type":"array","items":{"type":"string"}},"summary":{"type":"string"}},"required":["status","completedItems","failedItems","summary"]})";
        }
    }
    if (!effOutputSchema.empty()) {
        instructions +=
            "\n\n---\n## Required result file\n"
            "When you finish, write your result as a JSON value to the file named by the "
            "PC_BT_RESULT_FILE environment variable (" + resultPathUtf8 + "). "
            "It must match this JSON Schema:\n```json\n" + effOutputSchema + "\n```\n";
    }

    std::wstring instrFileW = TaskQueueManager::GetInstructionsFileWide(queueName, jobId, 1);
    WriteFileAtomicWide(instrFileW, instructions);
    std::string instrPathUtf8 = WideToUtf8(instrFileW);

    std::string launchPrompt =
        "Read the instructions file " + instrPathUtf8 +
        " and carry them out. If asked for structured output, write it as JSON to the file named by the PC_BT_RESULT_FILE environment variable.";

    std::string cmd;
    std::string streamType;
    std::string adapterName;
    std::string err;
    if (!engines_.BuildCommand(spec.engine, spec.model, launchPrompt, effTimeout, cmd, streamType, err, &adapterName)) {
        WriteAuditLog("BT_WORKER_ERR", "BuildCommand for '" + jobId + "' failed: " + err);
        return "";
    }

    std::map<std::string, std::string> env = spec.env;
    env["PC_BT_RESULT_FILE"] = resultPathUtf8;
    if (!adapterName.empty()) env["HANCHO_ADAPTER"] = adapterName;

    nlohmann::json jobJson = BuildAddBtJobJson(
        jobId,
        spec.summary,
        cmd,
        spec.cwd,
        instructions,
        effTimeout,
         spec.estimateSec,
         spec.maxAttempts,
         env,
        spec.resources,
        spec.success,
        effIdle);
    const std::string taskId = LookupTaskIdForBtLocked(spec.btId);
    if (!taskId.empty()) jobJson["task_id"] = taskId;
    const std::string directionId = LookupDirectionIdForBtLocked(spec.btId);
    if (!directionId.empty()) jobJson["direction_id"] = directionId;
    if (!spec.requiredTools.empty()) jobJson["required_tools"] = spec.requiredTools;
    if (!spec.role.empty()) jobJson["role"] = spec.role;
    // card_id is "<taskId>/<card number>" (e.g. task_38/GC-06). The number repeats across tasks,
    // so the task id is part of it. Filled from the direction record when the caller did not set it.
    std::string cardId = spec.cardId;
    if (cardId.empty() && !taskId.empty() && !directionId.empty()) {
        nlohmann::json dirRecord;
        if (tqm_.DirectionGet(directionId, dirRecord) && dirRecord.is_object() &&
            dirRecord.contains("card") && dirRecord["card"].is_object()) {
            const std::string cardNum = dirRecord["card"].value("number", std::string());
            if (!cardNum.empty()) cardId = taskId + "/" + cardNum;
        }
    }
    if (!cardId.empty()) jobJson["card_id"] = cardId;

    TaskQueueBtRef ref;
    ref.id = spec.btId;
    ref.node = spec.nodeKey;
    ref.run = spec.run;

    tqm_.AddBtJob(queueName, jobJson.dump(), ref, err);
    if (!err.empty()) {
        WriteAuditLog("BT_WORKER_ERR", "StartWorker '" + jobId + "' failed: " + err);
        return "";
    }
    return jobId;
}

BtRemainingInfo BtManager::GetRemainingInfo() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t rev = stateRev_.load(std::memory_order_acquire);
    if (remainingCacheValid_ && remainingCacheRev_ == rev) {
        return remainingCache_;
    }
    BtRemainingInfo out;
    for (const auto& [id, entry] : trees_) {
        (void)id;
        if (!entry || !entry->tree) continue;
        const std::string& state = entry->tree->State();
        // A failed tree is not over yet: it waits for bt_retry or for the user to close it
        // (bt_cancel / bt_remove), so its group row stays reachable from the task list.
        // Only succeeded and cancelled (closed) trees drop out.
        const bool active = state == "running" || IsWaitDecisionState(state) || state == "paused";
        if (!active && state != "failed") continue;
        TaskGroupInfo group;
        group.id = entry->tree->Id();
        group.directionId = entry->tree->DirectionId();
        group.taskId = entry->tree->TaskId();
        group.state = state;
        group.summary = entry->tree->Summary();
        group.detail = entry->tree->Detail();
        group.taskqueue = entry->tree->TaskQueueName();
        group.startTime = GroupStartTimestamp(entry->tree->CreatedAt());
        out.groups.push_back(std::move(group));
        if (!active) continue;  // nothing will start until it is retried
        out.pendingSec += entry->tree->PendingEstimateSec();
        std::vector<BtPlannedTask> planned = entry->tree->PlannedTasks();
        out.planned.insert(out.planned.end(), planned.begin(), planned.end());
    }
    remainingCache_ = out;
    remainingCacheRev_ = rev;
    remainingCacheValid_ = true;
    return out;
}

void BtManager::CancelJob(const std::string& jobId) {
    ScopedCancelGuard guard;
    std::string err;
    tqm_.TaskQueueCancel(jobId, err);
}

bool BtManager::IsTerminalTreeState(const std::string& state) {
    return state == "succeeded" || state == "failed" || state == "cancelled";
}

void BtManager::RefreshActiveTreeIdsLocked() {
    activeTreeIds_.clear();
    for (const auto& [id, entry] : trees_) {
        if (!entry || !entry->tree) continue;
        if (!IsTerminalTreeState(entry->tree->State())) activeTreeIds_.insert(id);
    }
}

void BtManager::SaveStateFileLocked(TreeEntry& entry) {
    if (!entry.tree) return;
    WriteFileAtomicWide(GetBtStateFileWide(entry.tree->Id()), entry.tree->ToStateJson(),
                        /*durable=*/false);
    const std::string& state = entry.tree->State();
    const std::string& detail = entry.tree->Detail();
    if (state != entry.lastFlushedState || detail != entry.lastFlushedDetail) {
        tqm_.SetDirectionBtState(entry.tree->Id(), state, detail, entry.tree->DirectionId());
        entry.lastFlushedState = state;
        entry.lastFlushedDetail = detail;
    }
}

void BtManager::PersistEntryLocked(TreeEntry& entry) {
    if (!entry.tree) return;
    const auto& events = entry.tree->Events();
    if (events.size() > entry.lastFlushedEventCount) {
        std::wstring evFileW = GetBtEventsFileWide(entry.tree->Id());
        std::string batch;
        for (size_t i = entry.lastFlushedEventCount; i < events.size(); ++i) {
            const BtEvent& ev = events[i];
            nlohmann::json ej;
            ej["seq"] = ev.seq;
            ej["version"] = entry.tree->Version();
            ej["type"] = ev.type;
            ej["btId"] = ev.btId;
            if (!ev.nodeKey.empty()) ej["node"] = ev.nodeKey;
            if (!ev.state.empty()) ej["state"] = ev.state;
            if (!ev.detail.empty()) ej["detail"] = ev.detail;
            if (ev.run > 0) ej["run"] = ev.run;
            if (!ev.varName.empty()) {
                ej["var"] = ev.varName;
                ej["value"] = ev.varValue;
            }
            ej["timestamp"] = FormatEpochMsIso(ev.timestampMs);

            // Task log (100-2b): a BT that belongs to a task records its start and end there.
            // TaskLog does nothing when the task has no record.
            if (!entry.tree->TaskId().empty() &&
                (ev.type == "btStarted" || ev.type == "btSucceeded" ||
                 ev.type == "btFailed" || ev.type == "btCancelled")) {
                tqm_.TaskLog(entry.tree->TaskId(), ev.type == "btStarted" ? "bt_started" : "bt_finished",
                             "", entry.tree->Id(), ev.state, "");
            }
            if ((ev.type == "btSucceeded" || ev.type == "btFailed" || ev.type == "btCancelled") &&
                !entry.tree->DirectionId().empty()) {
                tqm_.UnwatchDirectionClient(entry.tree->DirectionId());
            }
            if (ev.type == "btSucceeded" || ev.type == "btFailed" || ev.type == "btCancelled" ||
                ev.type == "nodeStarted") {
                taskNodesDirty_ = true;
                timerCv_.notify_all();
            }
            if (ev.type == "btSucceeded" && !entry.tree->TaskId().empty()) {
                pendingAutoRunTasks_.insert(entry.tree->TaskId());
                timerCv_.notify_all();
            }
            if (!entry.tree->TaskId().empty() && ev.type == "engineSwitched") {
                tqm_.TaskLog(entry.tree->TaskId(), "engine_switched", "", entry.tree->Id(),
                             ev.detail, "");
            }
            // Task history: a failed exec / agent node (one that ran jobs) is recorded with its run
            // number, so retries and fix loops inside the BT show up even though they are not a
            // lineage. Failures of composite and condition nodes are left out (they only repeat it).
            if (!entry.tree->TaskId().empty() && ev.type == "nodeFinished" && ev.state == "failed" &&
                !ev.nodeKey.empty()) {
                const std::vector<std::string> nodeJobs = entry.tree->NodeJobs(ev.nodeKey);
                if (!nodeJobs.empty()) {
                    nlohmann::json extra = nlohmann::json::object();
                    extra["node"] = ev.nodeKey;
                    if (ev.run > 0) extra["run"] = ev.run;
                    std::string text = ev.nodeKey + (ev.run > 0 ? " run " + std::to_string(ev.run) : "");
                    if (!ev.detail.empty()) text += ": " + ev.detail;
                    tqm_.TaskLog(entry.tree->TaskId(), "bt_node_failed", nodeJobs.back(), entry.tree->Id(),
                                 text, "", &extra);
                }
            }

            // An event must never stop the core because of one bad byte in a value.
            std::string line = ej.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            batch += line;
            batch += "\r\n";

            if (ev.type == "escalated" && !ev.nodeKey.empty()) {
                int run = ev.run > 0 ? ev.run : 1;
                std::string pktJson = entry.tree->GetEscalationPacketJson(ev.nodeKey);
                std::string pktMd = entry.tree->GetEscalationPacketMarkdown(ev.nodeKey);
                if (!pktJson.empty()) {
                    WriteFileAtomicWide(GetBtEscalationFileWide(entry.tree->Id(), ev.nodeKey, run, L".json"), pktJson);
                }
                if (!pktMd.empty()) {
                    WriteFileAtomicWide(GetBtEscalationFileWide(entry.tree->Id(), ev.nodeKey, run, L".md"), pktMd);
                }
            }

            if (!entry.tree->NotifyFile().empty() &&
                (ev.type == "escalated" || ev.type == "btFailed" || ev.type == "btSucceeded")) {
                std::wstring notifyPathW = ResolveBtPathWide(entry.tree->Cwd(), entry.tree->NotifyFile());
                WriteFileAtomicWide(notifyPathW, line);
            }
        }
        if (!batch.empty()) AppendToLogFileWide(evFileW, batch);
        entry.lastFlushedEventCount = events.size();
    }

    const std::string treeId = entry.tree->Id();
    if (IsTerminalTreeState(entry.tree->State())) activeTreeIds_.erase(treeId);
    else activeTreeIds_.insert(treeId);

    if (entry.tree->Version() != entry.lastFlushedVersion) {
        SaveStateFileLocked(entry);
        entry.lastFlushedVersion = entry.tree->Version();
        BumpStateRev();
        waitCv_.notify_all();
        timerCv_.notify_all();
    }
}

void BtManager::DeliverJobOutcomeLocked(TreeEntry& entry,
                                        const TaskQueueJob& job,
                                        const std::string& finalState,
                                        int64_t nowMs,
                                        const AgentExtractedResult* preExtracted) {
    if (!entry.tree || !entry.tree->IsJobRunning(job.id)) return;

    const bool succeeded = (finalState == "succeeded");
    const int exitCode = job.attempts.empty() ? -1 : job.attempts.back().exitCode;
    const int attemptN = job.attempts.empty() ? 1 : job.attempts.back().n;
    const std::string logFile = WideToUtf8(TaskQueueManager::GetAttemptLogFileWide(job.id, attemptN));

    std::string lastLines;
    if (!job.attempts.empty() && !job.attempts.back().lastLinesFile.empty()) {
        lastLines = ReadFileUtf8Wide(Utf8ToWide(job.attempts.back().lastLinesFile));
    }
    if (lastLines.empty() && !logFile.empty()) {
        lastLines = ReadFileTailLinesWide(Utf8ToWide(logFile), 50);
    }

    std::string resultFile;
    std::wstring resFileW = GetBtResultFileWide(entry.tree->Id(), job.id);
    if (PathExistsWide(resFileW)) {
        resultFile = WideToUtf8(resFileW);
    }

    std::string resultText;
    if (!job.batch.empty() && !job.attempts.empty() && !job.attempts.back().batchResults.empty()) {
        nlohmann::json batchArr = nlohmann::json::array();
        for (const auto& r : job.attempts.back().batchResults) {
            nlohmann::json item = {
                {"id", r.id},
                {"exitCode", r.exitCode},
                {"elapsedMs", r.elapsedMs},
                {"tail", r.tail}
            };
            if (r.skipped) item["skipped"] = true;
            batchArr.push_back(std::move(item));
        }
        resultText = nlohmann::json({{"batch", std::move(batchArr)}}).dump();
    } else if (preExtracted && preExtracted->found && !preExtracted->result.empty()) {
        resultText = TrimTrailingCrLf(preExtracted->result);
    } else if (!lastLines.empty()) {
        resultText = TrimTrailingCrLf(lastLines);
    }

    std::string failDetail;
    if (finalState == "cancelled") {
        failDetail = "cancelled";
    } else if (finalState == "closed") {
        failDetail = "closed";
    } else if (!succeeded && !job.attempts.empty() && !job.attempts.back().checkDetail.empty()) {
        failDetail = job.attempts.back().checkDetail;
    }

    std::string failureDiagnosticJson;
    if (!succeeded && !job.attempts.empty() && !job.attempts.back().failure.Empty()) {
        failureDiagnosticJson = TaskQueueFailureDiagnosticToJson(job.attempts.back().failure);
    }

    activeLaunchingQueueName_ = entry.tree->TaskQueueName();
    entry.tree->OnJobFinished(job.id,
                              succeeded,
                              exitCode,
                              logFile,
                              lastLines,
                              nowMs,
                              resultText,
                              resultFile,
                              failDetail,
                              failureDiagnosticJson);
    activeLaunchingQueueName_.clear();
}

void BtManager::OnTaskQueueJobFinished(const TaskQueueJob& job, const std::string& finalState) {
    if (t_inBtRunnerCancel || stopped_.load()) return;
    if (job.bt.id.empty()) {
        // A job outside any tree can be the last work of its task. Checked on the timer thread, after
        // the queue has stored the job's result.
        if (!job.taskId.empty()) {
            std::lock_guard<std::mutex> lock(mutex_);
            pendingFinishedTasks_.insert(job.taskId);
            timerCv_.notify_all();
        }
        return;
    }

    AgentExtractedResult extracted;
    const AgentExtractedResult* extractedPtr = nullptr;
    if (!job.attempts.empty() && job.attempts.back().processId > 0) {
        extracted = ExtractAgentResult(pm_, job.attempts.back().processId, true, 15);
        extractedPtr = &extracted;
    }

    // Run any due health probes outside mutex_ so DeliverJobOutcomeLocked never blocks IPC.
    engine_health::RunDueHealthProbes(engine_health::DefaultPath(),
                                      engine_health::NowEpochMs(),
                                      engine_health::LoadSettings());

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(job.bt.id);
    if (it == trees_.end() || !it->second || !it->second->tree) return;

    if (finalState != "succeeded" && !job.cwd.empty() &&
        job.command.find("agy-swarm") != std::string::npos) {
        std::wstring indexLockW = PathJoinWide(PathJoinWide(Utf8ToWide(job.cwd), L".git"), L"index.lock");
        if (PathExistsWide(indexLockW)) {
            WriteAuditLog("SWARM_INDEX_LOCK_LEFT",
                          "agy-swarm job '" + job.id + "' ended (" + finalState +
                          ") with leftover .git/index.lock at " + WideToUtf8(indexLockW));
        }
    }

    DeliverJobOutcomeLocked(*it->second, job, finalState, NowEpochMs(), extractedPtr);
    PersistEntryLocked(*it->second);
    BumpStateRev();
}

void BtManager::CancelQueuedJobsForTree(const std::string& btId) {
    if (btId.empty()) return;
    // Called while the tree mutex is held. The cancel callbacks must not re-enter the
    // manager, so suppress them exactly like CancelJob does for the active processes.
    ScopedCancelGuard guard;
    std::string err;
    std::string listJson = tqm_.TaskQueueList("", "", 0, err, "", btId, true);
    if (!err.empty()) {
        WriteAuditLog("BT_CANCEL_ERR", "list jobs for '" + btId + "' failed: " + err);
        return;
    }
    nlohmann::json doc = nlohmann::json::parse(listJson, nullptr, false);
    if (doc.is_discarded() || !doc.is_object() || !doc.contains("jobs") ||
        !doc["jobs"].is_array()) {
        return;
    }
    int cancelled = 0;
    for (const auto& j : doc["jobs"]) {
        if (!j.is_object()) continue;
        const std::string id = j.value("id", "");
        const std::string state = j.value("state", "");
        if (id.empty()) continue;
        if (state == "succeeded" || state == "failed" || state == "cancelled" ||
            state == "takenOver" || state == "closed") continue;
        std::string cancelErr;
        tqm_.TaskQueueCancel(id, cancelErr);
        if (cancelErr.empty()) {
            ++cancelled;
        } else {
            WriteAuditLog("BT_CANCEL_ERR", id + ": " + cancelErr);
        }
    }
    if (cancelled > 0) {
        WriteAuditLog("BT_CANCEL", "cancelled " + std::to_string(cancelled) +
                                       " queued job(s) for '" + btId + "'");
    }
}

bool BtManager::OnTaskQueueBtRetry(const TaskQueueBtRef& ref, bool resetCounters, std::string& outError) {
    outError.clear();
    if (ref.id.empty()) {
        outError = "invalid behavior tree reference";
        return false;
    }
    engine_health::RunDueHealthProbes(engine_health::DefaultPath(),
                                      engine_health::NowEpochMs(),
                                      engine_health::LoadSettings());
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(ref.id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        outError = "behavior tree not found: " + ref.id;
        return false;
    }
    TreeEntry& entry = *it->second;
    if (const std::string refusal = RestartRefusalLocked(entry); !refusal.empty()) {
        const nlohmann::json doc = nlohmann::json::parse(refusal, nullptr, false);
        outError = doc.is_object() ? doc.value("error", refusal) : refusal;
        return false;
    }
    activeLaunchingQueueName_ = entry.tree->TaskQueueName();
    bool ok = entry.tree->Retry(ref.node, resetCounters, NowEpochMs(), outError);
    activeLaunchingQueueName_.clear();
    if (ok) {
        PersistEntryLocked(entry);
        BumpStateRev();
    }
    return ok;
}

void BtManager::LoadPersistedTrees() {
    std::lock_guard<std::mutex> lock(mutex_);
    int64_t nowMs = NowEpochMs();
    for (const std::wstring& filePath : ListDirectoryWide(GetBtDirectoryWide(), L"*.json")) {
        std::string text = ReadFileUtf8Wide(filePath);
        if (text.empty()) continue;

        auto tree = std::make_unique<BehaviorTree>();
        std::string err;
        if (!tree->LoadFromStateJson(text, this, nowMs, err)) {
            WriteAuditLog("BT_LOAD_ERR", WideToUtf8(filePath) + ": " + err);
            continue;
        }
        tree->SetJobRunner(this);
        tree->SetProber(this);
        tree->SetEngineHealth(this);
        BumpStateRev();

        auto entry = std::make_unique<TreeEntry>();
        entry->lastFlushedVersion = tree->Version();
        entry->lastFlushedEventCount = tree->Events().size();
        std::string btId = tree->Id();
        entry->tree = std::move(tree);
        TreeEntry* entryPtr = entry.get();
        trees_[btId] = std::move(entry);

        const std::string loadedState = entryPtr->tree->State();
        if (entryPtr->tree->DirectionId().empty() &&
            (loadedState == "running" || IsWaitDecisionState(loadedState) || loadedState == "paused")) {
            std::string dirId;
            std::string dirErr;
            const std::string btTitle =
                entryPtr->tree->Summary().empty() ? btId : entryPtr->tree->Summary();
            if (tqm_.EnsureBtDirection(btId, "", entryPtr->tree->TaskId(), btTitle,
                                       tqm_.BtOriginJson(btId), dirId, dirErr)) {
                entryPtr->tree->SetDirectionId(dirId);
            }
        }
        // A stop between the two saves of a takeover leaves the card taken over and its tree still
        // waiting. The tree must not go on then: a proxy LLM could answer it and start a worker.
        // The same holds for a closed card (EndTreeOfClosedCard).
        const bool endTree = !IsTerminalTreeState(entryPtr->tree->State()) &&
                             entryPtr->tree->State() != "planned" &&
                             (!tqm_.DirectionTakenOverBy(entryPtr->tree->DirectionId()).empty() ||
                              IsClosedCard(entryPtr->tree->DirectionId()));
        const std::string stateBeforeEnd = entryPtr->tree->State();
        if (endTree) entryPtr->tree->Cancel(nowMs);
        const std::string st = entryPtr->tree->State();
        // The direction caches the tree's state. Refresh (and rebind) it on load so a direction
        // that was left on an earlier attempt's state does not stay stuck after a core restart.
        if (!entryPtr->tree->DirectionId().empty()) {
            tqm_.SetDirectionBtState(btId, st, entryPtr->tree->Detail(),
                                     entryPtr->tree->DirectionId());
        }
        entryPtr->lastFlushedState = st;
        entryPtr->lastFlushedDetail = entryPtr->tree->Detail();
        if (endTree) {
            PersistEntryLocked(*entryPtr);
            if (IsClosedCard(entryPtr->tree->DirectionId())) {
                LogClosedCardLocked(*entryPtr, "closed_card_tree_ended",
                                    "ended the tree when the core loaded it; it was " + stateBeforeEnd);
            }
        }
        if (st == "running" || IsWaitDecisionState(st)) {
            auto runningIds = entryPtr->tree->RunningJobIds();
            for (const auto& jobId : runningIds) {
                TaskQueueJob snap;
                if (!tqm_.GetJobSnapshot(jobId, snap)) {
                    activeLaunchingQueueName_ = entryPtr->tree->TaskQueueName();
                    entryPtr->tree->OnJobFinished(jobId, false, -1, "", "", "", "", nowMs, "jobMissing");
                    activeLaunchingQueueName_.clear();
                } else if (snap.state == "succeeded" || snap.state == "failed" || snap.state == "cancelled") {
                    DeliverJobOutcomeLocked(*entryPtr, snap, snap.state, nowMs, nullptr);
                }
            }
            activeLaunchingQueueName_ = entryPtr->tree->TaskQueueName();
            entryPtr->tree->Tick(nowMs);
            activeLaunchingQueueName_.clear();
            PersistEntryLocked(*entryPtr);
        }
        BumpStateRev();
    }
    RefreshActiveTreeIdsLocked();

    const std::vector<std::string> readyDependentTasks = tqm_.GetDependentAutoRunTasks("");
    if (!readyDependentTasks.empty()) {
        for (const std::string& depTask : readyDependentTasks) {
            pendingAutoRunTasks_.insert(depTask);
        }
        timerCv_.notify_all();
    }
}

void BtManager::TriggerAutoRun(const std::string& taskId) {
    if (taskId.empty()) return;
    std::vector<std::string> queue = {taskId};
    std::set<std::string> visited;
    for (size_t i = 0; i < queue.size(); ++i) {
        if (stopped_.load()) break;
        const std::string cur = queue[i];
        if (!visited.insert(cur).second) continue;
        const std::vector<std::string> readyCards = tqm_.GetAutoRunReadyCards(cur);
        for (const std::string& cardNum : readyCards) {
            CardRun(cur, cardNum, false, 0, false, "", true);
        }
        if (tqm_.IsTaskSatisfiedForDep(cur)) {
            for (const std::string& depTask : tqm_.GetDependentAutoRunTasks(cur)) {
                queue.push_back(depTask);
            }
        }
    }
}

void BtManager::OnTaskMayHaveFinished(const std::string& taskId) {
    if (taskId.empty() || stopped_.load()) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        taskNodesDirty_ = true;
        timerCv_.notify_all();
    }
    if (!tqm_.IsTaskSatisfiedForDep(taskId)) return;
    for (const std::string& depTask : tqm_.GetDependentAutoRunTasks(taskId)) TriggerAutoRun(depTask);
}

std::string BtManager::TaskWaitKey(const std::string& btId, const BtTaskWait& wait) {
    return btId + "\n" + wait.nodeKey + "\n" + std::to_string(wait.run);
}

bool BtManager::TaskWaitActive(const std::string& btId, const BtTaskWait& wait) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(btId);
    if (it == trees_.end() || !it->second || !it->second->tree) return false;
    const BehaviorTree& tree = *it->second->tree;
    if (tree.State() != "running" && !IsWaitDecisionState(tree.State())) return false;
    for (const BtTaskWait& w : tree.TaskWaits()) {
        if (w.nodeKey == wait.nodeKey && w.run == wait.run) return true;
    }
    return false;
}

bool BtManager::TaskWaitsFor(const std::string& taskId, const std::string& targetTaskId) const {
    if (taskId.empty() || targetTaskId.empty()) return false;
    std::map<std::string, std::vector<std::string>> waitsByTask;  // task -> tasks its trees wait for
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const std::string& id : activeTreeIds_) {
            auto it = trees_.find(id);
            if (it == trees_.end() || !it->second || !it->second->tree) continue;
            const BehaviorTree& tree = *it->second->tree;
            if (tree.TaskId().empty()) continue;
            for (const BtTaskWait& w : tree.TaskWaits()) waitsByTask[tree.TaskId()].push_back(w.taskId);
        }
    }
    std::vector<std::string> work = {taskId};
    std::set<std::string> seen;
    while (!work.empty()) {
        const std::string cur = work.back();
        work.pop_back();
        if (cur == targetTaskId) return true;
        if (!seen.insert(cur).second) continue;
        for (const std::string& next : waitsByTask[cur]) work.push_back(next);
        for (const std::string& next : tqm_.GetTaskWaitingFor(cur)) work.push_back(next);
    }
    return false;
}

BtManager::TaskWaitOutcome BtManager::EvaluateTaskWait(const std::string& btId,
                                                       const std::string& ownTaskId,
                                                       const BtTaskWait& wait) {
    using Kind = TaskWaitOutcome::Kind;
    const std::string& task = wait.taskId;
    TaskWaitOutcome out;
    auto finish = [&out](bool ok, const std::string& cls, const std::string& detail) {
        out.kind = Kind::Finish;
        out.succeeded = ok;
        out.failureClass = cls;
        out.detail = detail;
        return out;
    };
    auto hold = [&out](Kind kind, const std::string& detail) {
        out.kind = kind;
        out.detail = detail;
        return out;
    };

    nlohmann::json rec;
    if (!tqm_.TaskGet(task, rec)) return finish(false, "task_error", "task not found: " + task);
    if (!ownTaskId.empty() && TaskWaitsFor(task, ownTaskId)) {
        return finish(false, "task_error",
                      "task " + task + " waits for task " + ownTaskId + ", which this tree belongs to");
    }

    // The end of a task is decided the same way as for `after`: its own state, or the result it
    // was closed with.
    const nlohmann::json st = tqm_.TaskState(task);
    out.state = st.value("state", std::string("open"));
    if (out.state == "closed") {
        const std::string result = st.value("result", std::string());
        if (result == "succeeded") return finish(true, "", "");
        return finish(false, "task_failed", "task " + task + " was closed as " + result + ": " +
                                                st.value("reason", std::string()));
    }
    if (out.state == "succeeded") return finish(true, "", "");
    if (out.state == "failed") return finish(false, "task_failed", "task " + task + " failed");
    if (out.state == "cancelled") return finish(false, "cancelled", "task " + task + " was cancelled");
    if (wait.deadlineMs > 0 && NowEpochMs() >= wait.deadlineMs) {
        return finish(false, "timed_out", "timeout: task " + task + " did not finish within " +
                                              std::to_string(wait.timeoutSec) + " s");
    }

    const std::string waiting = "waiting for task " + task + " (" + out.state + ")";
    if (!wait.startCards || out.state != "open") return hold(Kind::Wait, waiting);

    // The task is open and nothing in it is active: start its next card.
    if (!wait.force) {
        const std::vector<std::string> prerequisites = tqm_.GetTaskWaitingFor(task);
        for (const std::string& dep : prerequisites) {
            const nlohmann::json depState = tqm_.TaskState(dep);
            const std::string s = depState.value("state", std::string());
            if (s == "failed" || s == "cancelled" || s == "closed") {
                return hold(Kind::Idle, "task " + task + " cannot start: its prerequisite task " + dep +
                                            " did not succeed (" + s + ")");
            }
        }
        if (!prerequisites.empty()) {
            return hold(Kind::Wait, waiting + ", which waits for task " + prerequisites.front());
        }
    }
    auto readCards = [this, &task]() {
        std::string err;
        const nlohmann::json doc = nlohmann::json::parse(tqm_.CardList(task, err), nullptr, false);
        return doc.is_object() ? doc.value("cards", nlohmann::json::array()) : nlohmann::json::array();
    };
    const nlohmann::json cards = readCards();
    std::string next;
    size_t planned = 0;
    for (const auto& c : cards) {
        const std::string s = c.value("state", std::string());
        const std::string number = c.value("number", std::string());
        // A failed card ends the run although other cards are still planned.
        if (s == "failed" || s == "blocked" || s == "cancelled") {
            return finish(false, s == "cancelled" ? "cancelled" : "task_failed",
                          "card " + number + " of task " + task + " ended as " + s);
        }
        if (s == "running" || s == "waiting" || s == "paused" || IsWaitDecisionState(s)) {
            return hold(Kind::Wait, waiting);
        }
        if (s != "planned") continue;
        ++planned;
        if (next.empty() && c.value("ready", false)) next = number;
    }
    if (next.empty()) {
        return hold(Kind::Idle, planned > 0
            ? "task " + task + " has planned cards, but none can start (see task show " + task + " --why)"
            : "task " + task + " has nothing to run (no planned card, no job)");
    }
    if (!TaskWaitActive(btId, wait)) return hold(Kind::Wait, waiting);
    const nlohmann::json run =
        nlohmann::json::parse(CardRun(task, next, false, 1, wait.force, "", true), nullptr, false);
    if (run.is_object() && run.value("ok", false)) {
        return hold(Kind::Wait, "running card " + next + " of task " + task);
    }
    // Somebody else may have started the card in the meantime: that is not a failure.
    for (const auto& c : readCards()) {
        if (c.value("number", std::string()) == next && c.value("state", std::string()) != "planned") {
            return hold(Kind::Wait, waiting);
        }
    }
    return finish(false, "task_error", "card " + next + " of task " + task + " could not start: " +
                                           (run.is_object() ? run.value("error", std::string()) : std::string()));
}

void BtManager::RunTaskNodePass() {
    struct Item { std::string btId; std::string ownTaskId; BtTaskWait wait; };
    std::vector<Item> items;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        taskNodesDirty_ = false;
        lastTaskNodePassTick_ = GetNowTickMs();
        for (const std::string& id : activeTreeIds_) {
            auto it = trees_.find(id);
            if (it == trees_.end() || !it->second || !it->second->tree) continue;
            const BehaviorTree& tree = *it->second->tree;
            if (tree.State() != "running" && !IsWaitDecisionState(tree.State())) continue;
            for (BtTaskWait& w : tree.TaskWaits()) items.push_back(Item{id, tree.TaskId(), std::move(w)});
        }
        std::set<std::string> live;
        for (const Item& item : items) live.insert(TaskWaitKey(item.btId, item.wait));
        for (auto it = taskNodeIdle_.begin(); it != taskNodeIdle_.end();) {
            it = live.count(it->first) ? std::next(it) : taskNodeIdle_.erase(it);
        }
    }
    for (const Item& item : items) {
        if (stopped_.load()) return;
        const TaskWaitOutcome o = EvaluateTaskWait(item.btId, item.ownTaskId, item.wait);
        std::lock_guard<std::mutex> lock(mutex_);
        const std::string key = TaskWaitKey(item.btId, item.wait);
        if (o.kind == TaskWaitOutcome::Kind::Idle) taskNodeIdle_[key] = o.detail;
        else taskNodeIdle_.erase(key);
        auto it = trees_.find(item.btId);
        if (it == trees_.end() || !it->second || !it->second->tree) continue;
        TreeEntry& entry = *it->second;
        const int64_t nowMs = NowEpochMs();
        bool changed = false;
        if (o.kind == TaskWaitOutcome::Kind::Finish) {
            activeLaunchingQueueName_ = entry.tree->TaskQueueName();
            changed = entry.tree->FinishTaskWait(item.wait.nodeKey, item.wait.run, o.succeeded, o.state,
                                                 o.failureClass, o.detail, nowMs);
            activeLaunchingQueueName_.clear();
        } else {
            changed = entry.tree->NoteTaskWait(item.wait.nodeKey, item.wait.run, o.detail, nowMs);
        }
        if (changed) {
            PersistEntryLocked(entry);
            BumpStateRev();
        }
    }
}

std::string BtManager::CloseDirection(const std::string& id, const std::string& result,
                                      const std::string& reason, std::string& outError,
                                      const std::string& taskId) {
    const std::string resp = tqm_.DirectionClose(id, result, reason, outError, nullptr, taskId);
    const nlohmann::json doc = nlohmann::json::parse(resp, nullptr, false);
    if (doc.is_object() && doc.value("ok", false)) {
        NotifyDirectionClosed(doc.value("id", std::string()), result);
    }
    return resp;
}

std::string BtManager::ForceDirectionState(const std::string& id, const std::string& state,
                                           const std::string& result, const std::string& reason, bool clear,
                                           std::string& outError, const std::string& taskId,
                                           const std::string& by) {
    const std::string resp =
        tqm_.DirectionForceState(id, state, result, reason, clear, outError, taskId, by);
    const nlohmann::json doc = nlohmann::json::parse(resp, nullptr, false);
    if (!clear && doc.is_object() && doc.value("ok", false)) {
        const std::string dirId = doc.value("id", std::string());
        // A forced success starts the next cards; a forced close also ends a tree wait.
        if (state == "succeeded") {
            NotifyDirectionClosed(dirId, "succeeded");
        } else if (state == "closed") {
            NotifyDirectionClosed(dirId, result);
        }
    }
    return resp;
}

void BtManager::NotifyDirectionClosed(const std::string& dirId, const std::string& result) {
    if (dirId.empty()) return;
    EndTreeOfClosedCard(dirId);
    // A forced success and a direction without a card are not closed cards, but their wait ends too.
    // Find the trees that are waiting for an answer on this card. Cancel takes mutex_, so the
    // ids are collected first and cancelled after the lock is released.
    std::vector<std::string> waitingBtIds;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& kv : trees_) {
            if (!kv.second || !kv.second->tree) continue;
            const std::string st = kv.second->tree->State();
            const bool waiting = st.rfind("waitForLLM", 0) == 0 || st == "waitingForUser";
            if (waiting && LookupDirectionIdForBtLocked(kv.first) == dirId) waitingBtIds.push_back(kv.first);
        }
    }
    // A closed card must not go on or escalate: the wait ends here, and no new step starts.
    for (const std::string& btId : waitingBtIds) Cancel(btId);
    // Only a success starts the cards after it (rule R10: a success is required first).
    if (result == "succeeded") TriggerAutoRun(tqm_.DirectionTaskId(dirId));
}

BtStallVerdict BtManager::ClassifyTreeProgressLocked(const TreeEntry& entry, int64_t nowMs) const {
    const BehaviorTree& tree = *entry.tree;
    BtStallTree view;
    view.id = tree.Id();
    view.state = tree.State();
    view.updatedAt = tree.UpdatedAt();
    view.queueName = tree.TaskQueueName();
    tqm_.TaskQueueStallQueueInfo(view.queueName, view.queue);
    view.nextWakeMs = tree.StallWakeMs();  // real scheduled work only; time limits are not progress
    view.waitingForEngine = tree.HasWaitingForEngine();
    view.jobIds = tree.RunningJobIds();
    for (const BtTaskWait& w : tree.TaskWaits()) {
        auto idle = taskNodeIdle_.find(TaskWaitKey(tree.Id(), w));
        if (idle == taskNodeIdle_.end()) {
            view.taskWaitReason = "node " + w.nodeKey + " waits for task " + w.taskId;
        } else if (view.taskIdleReason.empty()) {
            view.taskIdleReason = idle->second;
        }
    }

    // The tree's jobs, and every job they wait for (unsatisfied dependencies, lock holders and the
    // job a ready job stands behind in the queue).
    std::map<std::string, TaskQueueStallJob> jobs;
    std::vector<std::string> work = view.jobIds;
    while (!work.empty()) {
        const std::string id = work.back();
        work.pop_back();
        if (jobs.count(id)) continue;
        TaskQueueStallJob job;
        tqm_.TaskQueueStallJobInfo(id, job);  // found=false when the queue has no such job
        for (const auto& dep : job.dependsOn) {
            if (!dep.satisfied) work.push_back(dep.id);
        }
        if (!job.blockedBy.empty()) work.push_back(job.blockedBy);
        if (!job.waitsForJobId.empty()) work.push_back(job.waitsForJobId);
        jobs.emplace(id, std::move(job));
    }
    return ClassifyBtProgress(view, jobs, nowMs);
}

bool BtManager::HandleStalledTreeLocked(TreeEntry& entry, const BtStallVerdict& verdict, int64_t nowMs) {
    BehaviorTree& tree = *entry.tree;
    if (!verdict.jobId.empty()) {
        // Cancelled only while still pending (under the queue lock): a job the scheduler started in
        // the meantime is left alone, and nothing is done in this round.
        ScopedCancelGuard guard;  // no callback to the tree: the tree gets the stalled failure below
        std::string cancelErr;
        tqm_.TaskQueueCancelIfPending(verdict.jobId, "stalled", cancelErr);
        TaskQueueStallJob now;
        if (tqm_.TaskQueueStallJobInfo(verdict.jobId, now) && now.state == "running") {
            return false;
        }
    }
    const std::string where = verdict.jobId.empty() ? std::string("no job") : "job " + verdict.jobId;
    const std::string detail =
        "stalled: " + verdict.reason + " (" + where + "). Possible actions: bt retry --id " + tree.Id() +
        " --from <node> once the cause is fixed, bt cancel --id " + tree.Id() +
        ", or taskqueue resume " + tree.TaskQueueName() + " if that queue is paused.";
    WriteAuditLog("BT_STALLED", tree.Id() + ": " + detail);
    activeLaunchingQueueName_ = tree.TaskQueueName();
    tree.FailStalled(verdict.jobId, detail, nowMs);
    activeLaunchingQueueName_.clear();
    return true;
}

void BtManager::DeliverUndeliveredOutside(std::unique_lock<std::mutex>& lock,
                                          const std::vector<PendingUndelivered>& items, int64_t nowMs) {
    for (const PendingUndelivered& p : items) {
        // The final answer is extracted outside mutex_, as the normal path does (OnTaskQueueJobFinished).
        AgentExtractedResult extracted;
        const AgentExtractedResult* extractedPtr = nullptr;
        if (!p.job.attempts.empty() && p.job.attempts.back().processId > 0) {
            lock.unlock();
            extracted = ExtractAgentResult(pm_, p.job.attempts.back().processId, true, 15);
            lock.lock();
            extractedPtr = &extracted;
        }
        auto tIt = trees_.find(p.btId);
        if (tIt == trees_.end() || !tIt->second || !tIt->second->tree) continue;
        TreeEntry& entry = *tIt->second;
        // Checked again under mutex_: the normal path may have delivered the outcome meanwhile.
        if (!entry.tree->IsJobRunning(p.job.id)) continue;
        activeLaunchingQueueName_ = entry.tree->TaskQueueName();
        DeliverJobOutcomeLocked(entry, p.job, p.finalState, nowMs, extractedPtr);
        activeLaunchingQueueName_.clear();
        PersistEntryLocked(entry);
        BumpStateRev();
    }
}

int BtManager::RunStallPassLocked(int64_t nowMs, std::set<std::string>& watched,
                                  std::vector<PendingUndelivered>& undelivered) {
    int handled = 0;
    // Without the queue scheduler or a process manager nothing can be started, so nothing may be
    // judged as stuck. Trees forgotten here start their wait again when the scheduler is back.
    if (!tqm_.TaskQueueSchedulerRunning() || !tqm_.TaskQueueHasProcessManager()) {
        stallTracker_.Retain({});
        return 0;
    }
    const std::vector<std::string> ids(activeTreeIds_.begin(), activeTreeIds_.end());
    for (const std::string& id : ids) {
        auto tIt = trees_.find(id);
        if (tIt == trees_.end() || !tIt->second || !tIt->second->tree) continue;
        TreeEntry& entry = *tIt->second;
        if (entry.tree->State() != "running") continue;
        watched.insert(id);
        const BtStallVerdict verdict = ClassifyTreeProgressLocked(entry, nowMs);
        if (!stallTracker_.Observe(id, verdict, nowMs, stallAfterMs_)) continue;
        if (verdict.kind == BtProgressKind::Undelivered) {
            // Delivered after the lock is released (DeliverUndeliveredOutside); the outcome is the
            // real one, so the tree goes on instead of failing as stalled.
            TaskQueueJob snap;
            if (tqm_.GetJobSnapshot(verdict.jobId, snap)) {
                undelivered.push_back(PendingUndelivered{id, snap, snap.state});
                ++handled;
            }
            continue;
        }
        if (HandleStalledTreeLocked(entry, verdict, nowMs)) {
            ++handled;
            PersistEntryLocked(entry);
            BumpStateRev();
        }
    }
    stallTracker_.Retain(watched);
    return handled;
}

void BtManager::SetStallForTest(int64_t afterMs, bool autoCheck) {
    std::lock_guard<std::mutex> lock(mutex_);
    stallAfterMs_ = afterMs;
    stallAutoCheck_.store(autoCheck);
}

int BtManager::RunStallPassForTest(int64_t nowMs) {
    std::set<std::string> watched;
    std::vector<PendingUndelivered> undelivered;
    std::unique_lock<std::mutex> lock(mutex_);
    const int handled = RunStallPassLocked(nowMs, watched, undelivered);
    DeliverUndeliveredOutside(lock, undelivered, nowMs);
    return handled;
}

void BtManager::TimerLoop() {
    while (!stopped_.load()) {
        // 1. Run pending auto-run requests outside mutex_.
        std::set<std::string> autoRunTasks;
        std::set<std::string> finishedTasks;
        bool taskNodesDue = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            autoRunTasks.swap(pendingAutoRunTasks_);
            finishedTasks.swap(pendingFinishedTasks_);
            taskNodesDue = taskNodesDirty_ ||
                           GetNowTickMs() - lastTaskNodePassTick_ >= static_cast<uint64_t>(kStallCheckIntervalMs);
        }
        for (const std::string& taskId : finishedTasks) {
            if (stopped_.load()) break;
            OnTaskMayHaveFinished(taskId);
        }
        for (const std::string& taskId : autoRunTasks) {
            if (stopped_.load()) break;
            TriggerAutoRun(taskId);
        }
        if (stopped_.load()) break;
        if (taskNodesDue || !finishedTasks.empty()) RunTaskNodePass();
        if (stopped_.load()) break;

        // 2. Probe due down engines OUTSIDE mutex_ (up to probeTimeoutSec), but only when an
        //    active tree is actually waiting for an engine and a probe deadline has passed.
        bool anyWaitingEngine = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const std::string& id : activeTreeIds_) {
                auto it = trees_.find(id);
                if (it != trees_.end() && it->second && it->second->tree &&
                    it->second->tree->HasWaitingForEngine()) {
                    anyWaitingEngine = true;
                    break;
                }
            }
        }
        if (anyWaitingEngine) {
            const int64_t probeAt = engine_health::EarliestProbeAtMs(engine_health::DefaultPath());
            if (probeAt > 0 && probeAt <= NowEpochMs()) {
                engine_health::RunDueHealthProbes(engine_health::DefaultPath(),
                                                  engine_health::NowEpochMs(),
                                                  engine_health::LoadSettings());
                if (stopped_.load()) break;
            }
        }

        std::unique_lock<std::mutex> lock(mutex_);
        const int64_t nowMs = NowEpochMs();
        int64_t earliestWake = 0;
        bool anyWaiting = false;
        std::set<std::string> stallWatched;  // running trees whose progress was checked this round
        // Snapshot ids: PersistEntryLocked below may insert/erase activeTreeIds_.
        std::vector<std::string> activeIds(activeTreeIds_.begin(), activeTreeIds_.end());
        for (const std::string& id : activeIds) {
            auto tIt = trees_.find(id);
            if (tIt == trees_.end() || !tIt->second || !tIt->second->tree) {
                activeTreeIds_.erase(id);
                continue;
            }
            TreeEntry& entry = *tIt->second;
            if (IsTerminalTreeState(entry.tree->State())) {
                activeTreeIds_.erase(id);
                continue;
            }
            // A task can end without an event here (a job cancelled, a card edited), so a waiting task
            // node is looked at on every interval as well.
            if ((earliestWake == 0 || nowMs + kStallCheckIntervalMs < earliestWake) &&
                !entry.tree->TaskWaits().empty()) {
                earliestWake = nowMs + kStallCheckIntervalMs;
            }
            int64_t w = entry.tree->NextWakeMs();
            const bool waitingEng = entry.tree->HasWaitingForEngine();
            if (waitingEng) {
                anyWaiting = true;
                activeLaunchingQueueName_ = entry.tree->TaskQueueName();
                const int woken = entry.tree->OnEngineRecovered("", "", nowMs);
                activeLaunchingQueueName_.clear();
                if (woken > 0) {
                    PersistEntryLocked(entry);
                    BumpStateRev();
                    w = entry.tree->NextWakeMs();
                } else if (w == 0 || w > nowMs + 2000) {
                    w = nowMs + 2000;
                }
            }
            if (w > 0 && w <= nowMs) {
                activeLaunchingQueueName_ = entry.tree->TaskQueueName();
                const uint64_t verBefore = entry.tree->Version();
                entry.tree->OnTimer(nowMs);
                activeLaunchingQueueName_.clear();
                PersistEntryLocked(entry);
                if (entry.tree->Version() != verBefore) BumpStateRev();
                w = entry.tree->NextWakeMs();
            }
            if (w > 0 && (earliestWake == 0 || w < earliestWake)) {
                earliestWake = w;
            }
        }
        // Stall check (doc/bt-spec.md "stalled"): every running tree must show progress, decided from
        // the saved state on this timer. Running trees are looked at again every kStallCheckIntervalMs,
        // so a silent stop is noticed without an event.
        if (stallAutoCheck_.load()) {
            std::vector<PendingUndelivered> undelivered;
            RunStallPassLocked(nowMs, stallWatched, undelivered);
            DeliverUndeliveredOutside(lock, undelivered, nowMs);  // releases mutex_ for the extraction
        }
        if (!stallWatched.empty() && (earliestWake == 0 || nowMs + kStallCheckIntervalMs < earliestWake)) {
            earliestWake = nowMs + kStallCheckIntervalMs;
        }
        if (anyWaiting) {
            const int64_t probeAt = engine_health::EarliestProbeAtMs(engine_health::DefaultPath());
            if (probeAt > 0 && (earliestWake == 0 || probeAt < earliestWake)) {
                earliestWake = probeAt;
            }
        }
        const bool pendingTaskWork = !pendingAutoRunTasks_.empty() || !pendingFinishedTasks_.empty() ||
                                     (taskNodesDirty_ && !activeTreeIds_.empty());
        if (pendingTaskWork &&
            (earliestWake == 0 || nowMs < earliestWake)) {
            earliestWake = nowMs;
        }
        if (stopped_.load()) break;

        const bool hasWork = !activeTreeIds_.empty() || pendingTaskWork;
        if (!hasWork) {
            // No active trees, no due health probe and no pending auto-run: sleep until an
            // external event (Start/Resume/Wake/OnJobFinished/PersistEntry/MarkDown/Shutdown).
            timerCv_.wait(lock, [this] {
                return stopped_.load() || !activeTreeIds_.empty() || !pendingAutoRunTasks_.empty() ||
                       !pendingFinishedTasks_.empty();
            });
            continue;
        }
        if (earliestWake > 0) {
            const int64_t diff = earliestWake - NowEpochMs();
            if (diff > 0) {
                timerCv_.wait_for(lock, std::chrono::milliseconds(diff));
            } else {
                // A deadline was already due but produced no new deadline: avoid a spin.
                timerCv_.wait_for(lock, std::chrono::milliseconds(10));
            }
        } else {
            // Active tree with no timer deadline (running job or waiting for a decision):
            // block indefinitely until woken by an event.
            timerCv_.wait(lock);
        }
    }
}

} // namespace pc
