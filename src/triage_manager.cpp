#include "triage_manager.h"

#include "bt_manager.h"
#include "common.h"
#include "process_manager.h"
#include "taskqueue.h"
#include "triage.h"
#include "worker_engines.h"
#include "llm_config.h"
#include "engine_health.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fstream>
#include <map>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pc {
namespace {

using json = nlohmann::json;

// Burst guard for triage advice runs: more than kAdviceBurstMax starts within
// kAdviceBurstWindowSec means the advice LLM is looping, so the card waits for the user.
constexpr int64_t kAdviceBurstWindowSec = 600;
constexpr int kAdviceBurstMax = 5;

std::string GetString(const json& value, const char* key, const std::string& fallback = "") {
    auto it = value.find(key);
    return it != value.end() && it->is_string() ? it->get<std::string>() : fallback;
}

long long GetNumber(const json& value, const char* key, long long fallback = 0) {
    auto it = value.find(key);
    if (it == value.end() || !it->is_number()) return fallback;
    try { return it->get<long long>(); } catch (...) { return fallback; }
}

json GetObject(const json& value, const char* key) {
    auto it = value.find(key);
    return it != value.end() && it->is_object() ? *it : json::object();
}

json Error(const std::string& message) {
    return {{"ok", false}, {"error", message}};
}

// Advice engines in a read-only mode cannot write the result file, so they reply with the JSON.
// Take the object out of the final message, tolerating prose and markdown code fences.
std::string ExtractAdviceJsonText(const std::string& text) {
    std::string body = text;
    const size_t fence = body.find("```");
    if (fence != std::string::npos) {
        const size_t lineStart = body.find('\n', fence);
        if (lineStart != std::string::npos) {
            const size_t fenceEnd = body.find("```", lineStart + 1);
            if (fenceEnd != std::string::npos)
                body = body.substr(lineStart + 1, fenceEnd - lineStart - 1);
        }
    }
    const size_t first = body.find('{');
    const size_t last = body.rfind('}');
    if (first == std::string::npos || last == std::string::npos || last < first) return "";
    return body.substr(first, last - first + 1);
}

bool ResponseOk(const std::string& response, std::string& error) {
    json parsed = json::parse(response, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        error = "invalid response from Hancho core";
        return false;
    }
    if (!parsed.value("ok", false)) {
        error = parsed.value("error", std::string("operation failed"));
        return false;
    }
    return true;
}

void TriageReplaceTextAll(std::string& text, const std::string& from, const std::string& to) {
    if (from.empty()) return;
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
}

struct TriageCommandArgSpan {
    size_t begin = 0;
    size_t end = 0;
    std::string value;
    bool quoted = false;
};

std::vector<TriageCommandArgSpan> TriageScanCommandArgs(const std::string& command) {
    std::vector<TriageCommandArgSpan> args;
    size_t i = 0;
    while (i < command.size()) {
        while (i < command.size() && (command[i] == ' ' || command[i] == '\t')) ++i;
        if (i >= command.size()) break;
        TriageCommandArgSpan arg;
        arg.begin = i;
        bool quoted = false;
        while (i < command.size()) {
            const char c = command[i];
            if (c == '"') {
                quoted = !quoted;
                arg.quoted = true;
                ++i;
                continue;
            }
            if (!quoted && (c == ' ' || c == '\t')) break;
            arg.value.push_back(c);
            ++i;
        }
        arg.end = i;
        args.push_back(std::move(arg));
    }
    return args;
}

std::string TriageFormatCommandArgValue(const std::string& value, bool quoted) {
    bool needQuote = quoted;
    if (!needQuote) {
        for (char c : value) {
            if (c == ' ' || c == '\t' || c == '"') {
                needQuote = true;
                break;
            }
        }
    }
    return needQuote ? ("\"" + value + "\"") : value;
}

// Token-aware engine/model rewrite for triage retry_with_change. Only the values of
// -Engine/-Model/--model/-m (including =value forms) and {engine}/{model} placeholders change.
bool RewriteTriageCommandEngineModel(const std::string& original, const std::string& engine,
                                     const std::string& model, std::string& updated) {
    std::string command = original;
    bool changed = false;
    if (!engine.empty() && command.find("{engine}") != std::string::npos) {
        TriageReplaceTextAll(command, "{engine}", engine);
        changed = true;
    }
    if (!model.empty() && command.find("{model}") != std::string::npos) {
        TriageReplaceTextAll(command, "{model}", model);
        changed = true;
    }
    const std::vector<TriageCommandArgSpan> args = TriageScanCommandArgs(command);
    struct Edit {
        size_t begin = 0;
        size_t end = 0;
        std::string text;
    };
    std::vector<Edit> edits;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& value = args[i].value;
        const std::string raw = command.substr(args[i].begin, args[i].end - args[i].begin);
        auto replaceEqualsForm = [&](const std::string& flag, const std::string& newValue) -> bool {
            if (newValue.empty()) return false;
            const std::string prefix = flag + "=";
            if (value.rfind(prefix, 0) != 0) return false;
            const size_t eq = raw.find('=');
            if (eq == std::string::npos) return false;
            const bool oldQuoted = eq + 1 < raw.size() && raw[eq + 1] == '"';
            edits.push_back({args[i].begin, args[i].end,
                             raw.substr(0, eq + 1) +
                                 TriageFormatCommandArgValue(newValue, oldQuoted)});
            return true;
        };
        if (replaceEqualsForm("-Engine", engine) || replaceEqualsForm("-Model", model) ||
            replaceEqualsForm("--model", model) || replaceEqualsForm("-m", model)) {
            changed = true;
            continue;
        }
        if ((value == "-Engine" || value == "-Model" || value == "--model" || value == "-m") &&
            i + 1 < args.size()) {
            const std::string& newValue = value == "-Engine" ? engine : model;
            if (!newValue.empty()) {
                edits.push_back({args[i + 1].begin, args[i + 1].end,
                                 TriageFormatCommandArgValue(newValue, args[i + 1].quoted)});
                changed = true;
            }
            ++i;
        }
    }
    if (!changed) return false;
    for (auto it = edits.rbegin(); it != edits.rend(); ++it) {
        command.replace(it->begin, it->end - it->begin, it->text);
    }
    updated = std::move(command);
    return true;
}

std::wstring TriageDirectory() {
    return PathJoinWide(GetLogsDirectoryWide(), L"triage");
}

std::wstring CardsPath() {
    return PathJoinWide(TriageDirectory(), L"cards.json");
}

std::wstring AdviceResultPath(const std::string& jobId) {
    return PathJoinWide(PathJoinWide(TriageDirectory(), L"results"),
                        Utf8ToWide(SanitizeFileNameComponent(jobId)) + L".json");
}

// The config file parsed once and reused until its stamp changes (mtime or size). Refresh runs every
// few seconds, so it must not re-read and re-parse config.json each time.
json LoadTriageConfigCached() {
    static CachedJsonFile<json> cache;
    const std::wstring path = PathJoinWide(GetEffectiveDataDirectoryWide(), L"config.json");
    const auto parser = [](const std::string& content, json& out, std::string& outErr) -> bool {
        (void)outErr;
        json parsed = json::parse(content, nullptr, false);
        out = parsed.is_object() ? std::move(parsed) : json::object();
        return true;
    };
    json doc;
    std::string parseErr;
    if (!cache.GetOrLoad(path, parser, doc, parseErr) || !doc.is_object()) return json::object();
    return doc;
}

json ProcessToJson(const ProcessSnapshot& snapshot) {
    return {{"id", snapshot.id}, {"name", snapshot.name}, {"command", snapshot.commandLine},
            {"cwd", snapshot.workingDir}, {"mode", ExecModeToString(snapshot.mode)},
            {"state", ProcStateToString(snapshot.state)}, {"exit_code", snapshot.exitCode},
            {"start_time", snapshot.startTimeStr}, {"elapsed_ms", snapshot.elapsedMs},
            {"timeout_sec", snapshot.timeoutSec}, {"idle_timeout_sec", snapshot.idleTimeoutSec},
            {"log_file", snapshot.logFilePath}, {"job_key", snapshot.jobKey},
            {"job_id", snapshot.jobId}, {"attempt", snapshot.attemptN}};
}

std::string FailureClassFor(const json& card) {
    const json info = GetObject(card, "info");
    auto cause = info.find("cause");
    if (cause == info.end() || !cause->is_array()) return "unknown";
    for (const auto& line : *cause) {
        if (line.is_object() && GetString(line, "k") == "failureClass") {
            const json value = line.value("v", json::object());
            return GetString(value, "class", "unknown");
        }
        if (!line.is_string()) continue;
        const std::string text = line.get<std::string>();
        const std::string prefix = "failure class: ";
        if (text.rfind(prefix, 0) == 0) {
            const size_t end = text.find(' ', prefix.size());
            return text.substr(prefix.size(), end == std::string::npos ? std::string::npos : end - prefix.size());
        }
    }
    return "unknown";
}

std::string CardTargetJob(const json& card) {
    return GetString(GetObject(card, "target"), "jobId");
}

std::string CardTargetQueue(const json& card) {
    return GetString(GetObject(card, "target"), "queue");
}

bool TracksOutcome(const json& card) {
    const std::string kind = GetString(card, "kind");
    return kind == "job_failure" || kind == "bt_escalation_failure" || kind == "direction_failure";
}

bool IsClosedCard(const json& card) {
    const std::string state = GetString(card, "state");
    if (state == "ignored") return true;
    if (!TracksOutcome(card)) return state == "acted" || state == "resolved";
    const json outcome = GetObject(card, "outcome");
    // Naturally resolved (the failure vanished) with nothing left to follow: nothing is pending any more.
    if (state == "resolved" && outcome.empty()) return true;
    auto complete = outcome.find("complete");
    return complete != outcome.end() && complete->is_boolean() && complete->get<bool>();
}

std::string OutcomeJobKey(const json& job) {
    const std::string id = GetString(job, "id");
    const json attempts = job.value("attempts", json::array());
    const long long count = attempts.is_array() && !attempts.empty() && attempts.back().is_object()
        ? GetNumber(attempts.back(), "n", static_cast<long long>(attempts.size()))
        : GetNumber(job, "attempt_count", attempts.is_array() ? static_cast<long long>(attempts.size()) : 0);
    return id.empty() ? std::string() : "job:" + id + "#" + std::to_string(count);
}

const json* FindCandidate(const json& card, const std::string& id) {
    auto candidates = card.find("candidates");
    if (candidates == card.end() || !candidates->is_array()) return nullptr;
    for (const auto& candidate : *candidates) {
        if (GetString(candidate, "id") == id) return &candidate;
    }
    return nullptr;
}

} // namespace

TriageManager::TriageManager(ProcessManager& pm, TaskQueueManager& tqm, BtManager* btm)
    : pm_(pm), tqm_(tqm), btm_(btm),
      store_({{"schema", "hancho.triage/1"}, {"cards", json::array()}, {"autoRetries", json::array()}}) {
    EnsureDirectoryWide(TriageDirectory());
    json loaded = json::parse(ReadFileUtf8Wide(CardsPath()), nullptr, false);
    if (loaded.is_object()) store_ = std::move(loaded);
    if (!store_.contains("cards") || !store_["cards"].is_array()) store_["cards"] = json::array();
    if (!store_.contains("autoRetries") || !store_["autoRetries"].is_array()) store_["autoRetries"] = json::array();
}

TriageManager::~TriageManager() {
    Stop();
}

void TriageManager::Start() {
    if (running_.exchange(true)) return;
    RefreshGuarded();
    thread_ = std::thread(&TriageManager::Loop, this);
}

void TriageManager::Stop() {
    if (!running_.exchange(false)) return;
    {
        std::lock_guard<std::mutex> lock(stopMutex_);
    }
    stopCv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

// A refresh that fails must not end the core, neither on start nor in the loop; the next one tries again.
void TriageManager::RefreshGuarded() {
    try { Refresh(); }
    catch (const std::exception& e) { WriteAuditLog("TRIAGE_REFRESH_ERR", e.what()); }
    catch (...) { WriteAuditLog("TRIAGE_REFRESH_ERR", "unknown exception"); }
}

void TriageManager::Loop() {
    std::unique_lock<std::mutex> lock(stopMutex_);
    while (running_) {
        if (stopCv_.wait_for(lock, std::chrono::seconds(5),
                             [this] { return !running_.load(); })) {
            break;
        }
        lock.unlock();
        RefreshGuarded();
        lock.lock();
    }
}

void TriageManager::SaveLocked() {
    EnsureDirectoryWide(TriageDirectory());
    WriteFileAtomicWide(CardsPath(), store_.dump(2));
    ++storeRev_;
}

std::string TriageManager::AddCard(const json& card) {
    if (!card.is_object()) return "";
    const std::string key = GetString(card, "key");
    if (key.empty()) return "";
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string now = GetCurrentTimestampStr();
    json& cards = store_["cards"];
    for (auto& existing : cards) {
        if (!existing.is_object() || GetString(existing, "key") != key) continue;
        if (GetString(existing, "state") == "pending") return GetString(existing, "id");
        json item = card;
        item["state"] = "pending";
        item["updatedAt"] = now;
        existing = std::move(item);
        SaveLocked();
        return GetString(existing, "id", TriageCardIdFromKey(key));
    }
    json item = card;
    if (GetString(item, "id").empty()) item["id"] = TriageCardIdFromKey(key);
    if (GetString(item, "createdAt").empty()) item["createdAt"] = now;
    item["updatedAt"] = now;
    item["state"] = "pending";
    const std::string id = GetString(item, "id");
    cards.push_back(std::move(item));
    SaveLocked();
    return id;
}

bool TriageManager::AdviceOrHandoffActiveLocked() const {
    for (const auto& card : store_["cards"]) {
        const std::string adviceState = GetString(card, "adviceState");
        if (adviceState == "requested" || adviceState == "running") return true;
        const std::string handoffState = GetString(GetObject(card, "handoff"), "state");
        if (handoffState == "queued" || handoffState == "running") return true;
    }
    return false;
}

void TriageManager::Refresh() {
    std::lock_guard<std::mutex> refreshLock(refreshMutex_);
    // Revisions and the config stamp are read before the data they guard, so a change that lands
    // during this refresh is seen by the next one.
    const uint64_t btRev = btm_ ? btm_->StateRevision() : 0;
    const uint64_t processRev = pm_.StateRevision();
    const std::wstring configPath = PathJoinWide(GetEffectiveDataDirectoryWide(), L"config.json");
    const FileStamp configStamp = GetFileStampWide(configPath);
    json config = LoadTriageConfigCached();
    const std::string mode = GetString(config, "triage_mode", "semi");
    const std::string llmMode = GetString(config, "triage_llm_mode", "uncertain");
    const std::string engine = GetString(config, "triage_llm_engine");
    const std::string model = GetString(config, "triage_llm_model");
    const std::string supervisorEngine = GetString(config, "triage_supervisor_engine");
    const std::string supervisorModel = GetString(config, "triage_supervisor_model");
    const long long supervisorTimeout = GetNumber(config, "triage_supervisor_timeout_sec", 1800);
    const std::string language = GetString(config, "language", "en");

    std::string err;
    // 102-8: ask only for what changed since the last refresh instead of rebuilding every job.
    json changes = json::parse(tqm_.TaskQueueChanges(lastTaskRev_, true, err), nullptr, false);
    if (!err.empty() || !changes.is_object() || !changes.value("ok", false) ||
        !changes.contains("rev") || !changes["rev"].is_number_unsigned()) {
        WriteAuditLog("TRIAGE_REFRESH_ERR", err.empty() ? "taskqueue changes returned an invalid response" : err);
        return;
    }
    const uint64_t rev = changes["rev"].get<uint64_t>();
    // Early exit (PF-06b): nothing in the task queue moved, no BT, process or config changed, and nothing
    // running or time-sensitive is left to watch. Then the cards are already current: no log reads, no BT
    // documents, no card store writes.
    // The revision stays 0 on an empty task queue, so "no changes" is judged by the lists alone; the
    // first refresh is excluded by initialized_.
    const bool taskDeltaEmpty = !changes.value("reset", false) &&
        changes.value("jobs", json::array()).empty() && changes.value("removed", json::array()).empty() &&
        changes.value("directions", json::array()).empty();
    const bool configUnchanged = lastConfigExists_ == configStamp.exists &&
        lastConfigMtime_ == configStamp.mtime100ns && lastConfigSize_ == configStamp.sizeBytes;
    if (initialized_ && taskDeltaEmpty && configUnchanged && btRev == lastBtRev_ &&
        processRev == lastProcessRev_ && !timeSensitive_) {
        bool activeWork = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            activeWork = AdviceOrHandoffActiveLocked();
        }
        if (!activeWork) {
            lastTaskRev_ = rev;
            return;
        }
    }
    ++fullRefreshes_;
    if (changes.value("reset", false) || lastTaskRev_ == 0) {
        jobsById_.clear();
        directionsById_.clear();
    }
    for (const auto& job : changes.value("jobs", json::array())) {
        if (!job.is_object()) continue;
        const std::string id = GetString(job, "id");
        if (!id.empty()) jobsById_[id] = job;
    }
    for (const auto& id : changes.value("removed", json::array())) {
        if (id.is_string()) jobsById_.erase(id.get<std::string>());
    }
    for (const auto& change : changes.value("directions", json::array())) {
        const std::string id = GetString(change, "id");
        if (id.empty()) continue;
        json record = change;
        json full;
        if (tqm_.DirectionGet(id, full) && full.is_object()) {
            for (auto it = full.begin(); it != full.end(); ++it) {
                if (!record.contains(it.key())) record[it.key()] = it.value();
            }
        }
        directionsById_[id] = std::move(record);
    }
    json jobs = json::array();
    for (const auto& [id, job] : jobsById_) {
        (void)id;
        jobs.push_back(job);
    }
    // The list RPC omits the instructions text to keep its payload small. For a failed job the
    // captured instructions say most clearly what it was trying to do, so fetch them (cached by
    // job id + revision) and add them to the card's intent section.
    for (auto& job : jobs) {
        if (!job.is_object() || GetString(job, "state") != "failed") continue;
        const json listedInstructions = GetObject(job, "instructions");
        const std::string cacheKey = GetString(job, "id") + "#" +
            std::to_string(GetNumber(listedInstructions, "rev", 0));
        auto cached = instructionsCache_.find(cacheKey);
        if (cached == instructionsCache_.end()) {
            std::string getErr;
            json got = json::parse(tqm_.TaskQueueGet(GetString(job, "id"), true, 0, getErr),
                                   nullptr, false);
            json instructions = json::object();
            if (getErr.empty() && got.is_object() && got.value("ok", false))
                instructions = GetObject(GetObject(got, "job"), "instructions");
            // A null entry also remembers "this job has no instructions text", so the
            // once-a-second refresh does not keep asking the task queue for it.
            cached = instructionsCache_.emplace(
                cacheKey, GetString(instructions, "text").empty() ? json() : instructions).first;
            while (instructionsCache_.size() > 500) instructionsCache_.erase(instructionsCache_.begin());
        }
        if (cached->second.is_null()) continue;
        job["instructions"] = cached->second;
    }
    TriageInputs inputs;
    inputs.jobs = jobs;
    inputs.config = config;
    inputs.now = GetCurrentTimestampStr();
    // The stored direction cards, so a card whose failure has not changed keeps its log excerpts.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        inputs.existingCards = json::array();
        for (const auto& card : store_["cards"]) {
            if (GetString(card, "kind") == "direction_failure") inputs.existingCards.push_back(card);
        }
    }
    // 102-10: direction records drive per-direction cards. DirectionState is read outside our
    // mutex, so the lock order stays TaskQueueManager -> DirectionStore.
    inputs.directions = json::array();
    for (const auto& [id, record] : directionsById_) {
        (void)id;
        inputs.directions.push_back(record);
    }
    for (const auto& dir : inputs.directions) {
        const std::string dirId = GetString(dir, "id");
        const bool disabled = dir.contains("triage") && dir["triage"].is_boolean() &&
                              !dir["triage"].get<bool>();
        if (!disabled || dirId.empty() || GetString(dir, "state") != "failed") continue;
        if (dir.contains("closed") && dir["closed"].is_object()) continue;
        std::string closeErr;
        tqm_.DirectionClose(dirId, "failed", "triage disabled for this direction", closeErr);
    }

    // 102-7: a pre-0.10 failure has no direction record; its implicit direction (job:<jobId>) is
    // considered closed when the old per-job card already carries a decision.
    // Runs once (the first refresh after start): the decisions it closes are final.
    if (!legacyMigrationDone_) {
        json legacyCards;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            legacyCards = store_["cards"];
        }
        for (const auto& card : legacyCards) {
            const std::string legacyState = GetString(card, "state");
            if (!TriageLegacyDecisionIsClosed(legacyState)) continue;
            const std::string jobId = GetString(GetObject(card, "target"), "jobId");
            if (jobId.empty()) continue;
            TaskQueueJob snapshot;
            if (!tqm_.GetJobSnapshot(jobId, snapshot) || !snapshot.directionId.empty()) continue;
            const std::string dirId = "job:" + jobId;
            json record;
            if (tqm_.DirectionGet(dirId, record) && record.is_object() &&
                record.contains("closed") && record["closed"].is_object()) continue;
            const json decision = GetObject(card, "decision");
            const std::string reason = GetString(decision, "reason", "legacy triage decision");
            json closeDecision = {{"candidateId", GetString(decision, "candidateId")},
                                  {"result", GetString(decision, "result")},
                                  {"reason", reason}, {"by", GetString(decision, "by")}};
            std::string closeErr;
            tqm_.DirectionClose(dirId, legacyState == "ignored" ? "ignored" : "succeeded",
                                reason, closeErr, closeDecision);
        }
        legacyMigrationDone_ = true;
    }

    // One locked pass over the trees (BtManager::CollectTriageSnapshot), instead of a List plus a
    // full Get (serialize and parse) for every tree. BtManager's lock is taken here, not under mutex_.
    if (btm_) btm_->CollectTriageSnapshot(inputs.btStates, inputs.btFailures);

    // Which inputs move with the clock: running processes (elapsed time), unfinished trees and jobs
    // (waits, escalation expiry). While any is present the cards are rebuilt on every refresh.
    bool timeSensitive = false;
    if (inputs.btStates.is_object()) {
        for (auto it = inputs.btStates.begin(); it != inputs.btStates.end(); ++it) {
            const std::string value = it->is_string() ? it->get<std::string>() : std::string();
            if (value != "succeeded" && value != "failed" && value != "cancelled") timeSensitive = true;
        }
    }
    // A job still waiting on a resource is not terminal, so the state check covers it. A terminal job can
    // carry a resource_wait key (even when null) and must not keep the refresh time-sensitive.
    for (const auto& job : jobs) {
        const std::string jobState = GetString(job, "state");
        if (jobState != "succeeded" && jobState != "failed" && jobState != "cancelled") timeSensitive = true;
    }

    json processes = json::array();
    for (const auto& snapshot : pm_.GetAllSnapshots()) {
        if (snapshot.state == ProcState::Running) timeSensitive = true;
        processes.push_back(ProcessToJson(snapshot));
    }
    json fresh = BuildTriageCandidates(inputs);
    json processCards = BuildProcessTriageCandidates(processes);
    for (auto& card : processCards) {
        card["createdAt"] = inputs.now;
        card["updatedAt"] = inputs.now;
        fresh.push_back(std::move(card));
    }

    struct LineageLogEntry {
        std::string taskId;
        std::string jobId;
        std::string text;
    };
    std::vector<LineageLogEntry> lineageLogs;
    std::vector<std::tuple<std::string, std::string, std::string>> automatic;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::string newMode = mode == "manual" || mode == "semi" || mode == "auto" ? mode : "semi";
        const std::string newLlmMode = llmMode == "manual" || llmMode == "always" || llmMode == "uncertain" ? llmMode : "uncertain";
        if (newMode != mode_ || newLlmMode != llmMode_) {
            mode_ = newMode;
            llmMode_ = newLlmMode;
            ++storeRev_;
        }
        llmEngine_ = engine;
        llmModel_ = model;
        llmConcurrency_ = static_cast<int>(std::clamp<long long>(
            GetNumber(config, "triage_llm_concurrency", llmConcurrency_), 1, 8));
        {
            std::vector<std::string> permissions;
            const json configured = config.value("triage_llm_permissions", json::array());
            if (configured.is_array()) {
                for (const auto& item : configured) {
                    if (!item.is_string()) continue;
                    const std::string value = item.get<std::string>();
                    if (value == "read_files" || value == "run_commands" || value == "write_files" ||
                        value == "network" || value == "use_worker_permissions")
                        permissions.push_back(value);
                }
            }
            if (std::find(permissions.begin(), permissions.end(), "read_files") == permissions.end())
                permissions.insert(permissions.begin(), "read_files");
            llmPermissions_ = std::move(permissions);
        }
        {
            std::vector<std::string> permissions;
            const json configured = config.value("triage_supervisor_permissions", json::array());
            if (configured.is_array()) {
                for (const auto& item : configured) {
                    if (!item.is_string()) continue;
                    const std::string value = item.get<std::string>();
                    if (value == "read_files" || value == "run_commands" || value == "write_files" ||
                        value == "network" || value == "use_worker_permissions")
                        permissions.push_back(value);
                }
            }
            if (permissions.empty()) permissions.push_back("use_worker_permissions");
            supervisorPermissions_ = std::move(permissions);
        }
        supervisorEngine_ = supervisorEngine;
        supervisorModel_ = supervisorModel;
        supervisorTimeoutSec_ = static_cast<int>(std::clamp<long long>(supervisorTimeout, 60, 7200));
        language_ = language.empty() ? "en" : language;
        // Set by each step that changes the store; the file is written once, at the end, only when needed.
        bool dirty = false;
        // triage_mode: off is a data-directory wide switch: no new cards, and any card left
        // pending from an earlier run is closed without a decision.
        if (mode == "off") {
            for (auto& card : store_["cards"]) {
                if (GetString(card, "state") != "pending") continue;
                card["state"] = "resolved";
                card["resolvedReason"] = "triage_off";
                card["updatedAt"] = inputs.now;
                dirty = true;
            }
        }
        dirty = ApplyTriageKindSettings(store_, fresh, config, inputs.now) || dirty;
        bool mergeChanged = false;
        const std::vector<std::string> addedCardIds = MergeTriageCards(store_, fresh, inputs.now, &mergeChanged);
        dirty = dirty || mergeChanged;
        for (const std::string& addedId : addedCardIds) {
            for (const auto& card : store_["cards"]) {
                if (GetString(card, "id") != addedId ||
                    GetString(card, "kind") != "lineage_repeated_failure") continue;
                const json target = GetObject(card, "target");
                const std::string jobId = GetString(target, "jobId");
                const std::string taskId = GetString(target, "taskId");
                const long long failedCount = GetNumber(target, "failedCount", 0);
                const std::string rootId = GetString(target, "lineageRoot");
                lineageLogs.push_back({taskId, jobId,
                    "lineage repeated failure (" + std::to_string(failedCount) +
                    " failed jobs, root: " + rootId + ")"});
                break;
            }
        }
        json supervisorJobs = json::array();
        for (const auto& job : jobs) {
            if (GetString(job, "taskqueue") == "_supervisor") supervisorJobs.push_back(job);
        }
        dirty = UpdateHandoffsLocked(supervisorJobs) || dirty;
        dirty = UpdateOutcomesLocked(jobs, inputs.btStates, inputs.btFailures) || dirty;
        for (auto& card : store_["cards"]) {
            if (GetString(card, "state") != "pending") continue;
            const std::string cardId = GetString(card, "id");
            if (GetString(card, "adviceState", "none") == "none" &&
                !(mode_ != "auto" && llmMode_ == "manual") &&
                TriageNeedsLlm(card, mode_, llmMode_)) {
                card["adviceState"] = "requested";
                card["updatedAt"] = inputs.now;
                dirty = true;
            }
            std::string by, whyNot;
            const std::string choice = TriageAutoChoice(store_, card, mode_, by, whyNot);
            if (!choice.empty()) automatic.emplace_back(cardId, choice, by);
        }
        // Refresh runs every few seconds and on every triage_list; only write when something changed.
        if (dirty) SaveLocked();
    }

    for (auto& entry : lineageLogs) {
        if (entry.taskId.empty() && !entry.jobId.empty()) {
            TaskQueueJob snapshot;
            if (tqm_.GetJobSnapshot(entry.jobId, snapshot)) entry.taskId = snapshot.taskId;
        }
        if (!entry.taskId.empty()) {
            tqm_.TaskLog(entry.taskId, "lineage_repeated_failure", entry.jobId, "", entry.text, "");
        }
    }
    for (const auto& [cardId, candidateId, by] : automatic) {
        DecideInternal(cardId, candidateId, "Automatic triage recommendation", json::object(), by);
    }
    PumpAdvice();
    // Record the revision we consumed even when nothing needed a card, otherwise the next
    // refresh would ask the task queue for the same changes again.
    lastTaskRev_ = rev;
    // What this full refresh was built from (PF-06b early exit). Captured before the reads, see the top.
    lastBtRev_ = btRev;
    lastProcessRev_ = processRev;
    lastConfigExists_ = configStamp.exists;
    lastConfigMtime_ = configStamp.mtime100ns;
    lastConfigSize_ = configStamp.sizeBytes;
    timeSensitive_ = timeSensitive;
    initialized_ = true;
}

void TriageManager::PumpAdvice() {
    std::lock_guard<std::mutex> adviceLock(adviceMutex_);

    // Advice runs are plain worker processes, not task-queue jobs: the answer must start at
    // once instead of waiting behind queued work or other cards.
    struct AdviceRun {
        std::string cardId;
        std::string adviceId;
        int processId = 0;
    };
    std::vector<AdviceRun> runs;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& card : store_["cards"]) {
            if (GetString(card, "adviceState") != "running") continue;
            const json advice = GetObject(card, "advice");
            AdviceRun run;
            run.cardId = GetString(card, "id");
            run.adviceId = GetString(advice, "adviceId", GetString(advice, "jobId"));
            run.processId = static_cast<int>(GetNumber(advice, "processId", 0));
            runs.push_back(std::move(run));
        }
    }

    struct FinishedAdvice {
        AdviceRun run;
        std::string resultText;
        std::string error;
    };
    std::vector<FinishedAdvice> finished;
    for (const auto& run : runs) {
        ProcessSnapshot snapshot;
        const bool tracked = run.processId > 0 && pm_.GetSnapshot(run.processId, snapshot);
        // A running process is still working; only its end (or a lost record) finishes the card.
        if (tracked && snapshot.state == ProcState::Running) continue;
        FinishedAdvice done;
        done.run = run;
        if (!run.adviceId.empty()) done.resultText = ReadFileUtf8Wide(AdviceResultPath(run.adviceId));
        if (done.resultText.empty() && run.processId > 0) {
            // Read-only advice engines reply with the JSON instead of writing the result file.
            const AgentExtractedResult extracted = ExtractAgentResult(pm_, run.processId, true, 0);
            if (!extracted.result.empty()) done.resultText = ExtractAdviceJsonText(extracted.result);
        }
        if (done.resultText.empty()) {
            if (run.processId <= 0) done.error = "the advice run was interrupted";
            else if (!tracked) done.error = "the advice run ended without a result file";
            else done.error = "the advice run ended in state " + ProcStateToString(snapshot.state) +
                              " without a JSON reply";
        }
        finished.push_back(std::move(done));
    }

    std::vector<std::tuple<std::string, std::string, std::string>> automatic;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& done : finished) {
            auto found = std::find_if(store_["cards"].begin(), store_["cards"].end(), [&](const json& card) {
                return GetString(card, "id") == done.run.cardId;
            });
            if (found == store_["cards"].end()) continue;
            json parsedAdvice;
            std::string adviceError;
            if (ParseTriageAdvice(done.resultText, *found, parsedAdvice, adviceError)) {
                parsedAdvice["adviceId"] = done.run.adviceId;
                parsedAdvice["at"] = GetCurrentTimestampStr();
                const std::string adviceSummary = GetString(parsedAdvice, "summary");
                if (!adviceSummary.empty()) {
                    if (!(*found).contains("info") || !(*found)["info"].is_object())
                        (*found)["info"] = json::object();
                    (*found)["info"]["summary"] = json::array({
                        json{{"k", "summary"}, {"v", adviceSummary}, {"text", adviceSummary}}
                    });
                }
                (*found)["advice"] = std::move(parsedAdvice);
                (*found)["adviceState"] = "done";
            } else {
                if (adviceError.empty())
                    adviceError = done.error.empty() ? "LLM result file is missing or invalid" : done.error;
                (*found)["advice"] = {{"source", "llm"}, {"adviceId", done.run.adviceId},
                                      {"at", GetCurrentTimestampStr()}, {"error", adviceError}};
                (*found)["adviceState"] = "failed";
            }
            (*found)["updatedAt"] = GetCurrentTimestampStr();
            std::string by, whyNot;
            const std::string choice = TriageAutoChoice(store_, *found, mode_, by, whyNot);
            if (!choice.empty()) automatic.emplace_back(done.run.cardId, choice, by);
            changed = true;
        }
        if (changed) SaveLocked();
    }
    for (const auto& [cardId, candidateId, by] : automatic) {
        DecideInternal(cardId, candidateId, "Automatic triage advice", json::object(), by);
    }

    // Start requested cards while the advice slots are free. Each run is started directly,
    // so a request never waits for other queue work to finish first.
    for (;;) {
        json cardToStart;
        std::string adviceId;
        std::string engineName;
        std::string modelName;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const int active = static_cast<int>(std::count_if(
                store_["cards"].begin(), store_["cards"].end(),
                [](const json& card) { return GetString(card, "adviceState") == "running"; }));
            if (active >= (std::max)(1, llmConcurrency_)) return;
            auto requested = std::find_if(store_["cards"].begin(), store_["cards"].end(), [](const json& card) {
                return GetString(card, "state") == "pending" && GetString(card, "adviceState") == "requested";
            });
            if (requested == store_["cards"].end()) return;

            // Burst guard: if advice runs start too often, the triage LLM is looping (for example,
            // its own failures keep creating cards). Stop spending tokens and leave the decision
            // to the user instead.
            const int64_t nowSec = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            if (!store_.contains("adviceStarts") || !store_["adviceStarts"].is_array()) store_["adviceStarts"] = json::array();
            json recent = json::array();
            for (const auto& t : store_["adviceStarts"]) {
                if (t.is_number_integer() && nowSec - t.get<int64_t>() < kAdviceBurstWindowSec) recent.push_back(t);
            }
            if (static_cast<int>(recent.size()) >= kAdviceBurstMax) {
                store_["adviceStarts"] = recent;
                (*requested)["adviceState"] = "waitingForUser";
                (*requested)["updatedAt"] = GetCurrentTimestampStr();
                WriteAuditLog("TRIAGE_ADVICE_BURST", "card " + GetString(*requested, "id") + ": " +
                    std::to_string(recent.size()) + " advice runs in " + std::to_string(kAdviceBurstWindowSec) +
                    "s; switched to waitingForUser");
                SaveLocked();
                continue;
            }
            recent.push_back(nowSec);
            store_["adviceStarts"] = recent;

            cardToStart = *requested;
            const int sequence = static_cast<int>(GetNumber(store_, "nextAdvice", 0)) + 1;
            store_["nextAdvice"] = sequence;
            adviceId = "triage-" + GetString(cardToStart, "id") + "-" + std::to_string(sequence);
            engineName = llmEngine_;
            modelName = llmModel_;
            if (engineName.empty()) engineName = btm_ ? btm_->DefaultEngine() : std::string();
            // Reserve the slot before starting, so a failed start cannot be picked up twice.
            (*requested)["adviceState"] = "running";
            (*requested)["advice"] = {{"source", "llm"}, {"adviceId", adviceId},
                                      {"at", GetCurrentTimestampStr()}, {"processId", 0}};
            (*requested)["updatedAt"] = GetCurrentTimestampStr();
            SaveLocked();
        }
        StartAdviceProcess(cardToStart, adviceId, engineName, modelName);
    }
}

void TriageManager::StartAdviceProcess(const json& cardToStart, const std::string& adviceId,
                                       const std::string& engineName, const std::string& modelName) {
    auto fail = [&](const std::string& message) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto card = std::find_if(store_["cards"].begin(), store_["cards"].end(), [&](const json& item) {
            return GetString(item, "id") == GetString(cardToStart, "id");
        });
        if (card != store_["cards"].end()) {
            (*card)["advice"] = {{"source", "llm"}, {"adviceId", adviceId},
                                  {"at", GetCurrentTimestampStr()}, {"error", message}};
            (*card)["adviceState"] = "failed";
            (*card)["updatedAt"] = GetCurrentTimestampStr();
            SaveLocked();
        }
    };

    WorkerEngineRegistry localEngines;
    const WorkerEngineRegistry* engines = nullptr;
    if (btm_) {
        engines = &btm_->Engines();
    } else {
        const std::string engineConfig = ReadFileUtf8Wide(PathJoinWide(GetLogsDirectoryWide(), L"engines.json"));
        if (!engineConfig.empty()) {
            std::string loadError;
            if (!localEngines.LoadFromJson(engineConfig, loadError)) {
                fail(loadError);
                return;
            }
        }
        engines = &localEngines;
    }
    std::string selectedEngine = engineName;
    if (selectedEngine.empty() && engines) selectedEngine = engines->DefaultEngine();
    if (!engines || selectedEngine.empty()) {
        fail("no worker engine is configured");
        return;
    }
    const WorkerEngineDef* engineDef = engines->Find(selectedEngine);
    if (!engineDef) {
        fail("unknown worker engine: " + selectedEngine);
        return;
    }
    std::vector<std::string> permissions;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        permissions = llmPermissions_;
    }
    auto allows = [&](const char* action) {
        return std::find(permissions.begin(), permissions.end(), action) != permissions.end();
    };
    // Only an explicit opt-in gives the advisor the worker's permission bypass. Everything else
    // uses the engine's read-only advice flags (plan / read-only sandbox), so it can inspect the
    // logs but cannot run commands, edit files or change jobs.
    const bool workerPermissions = allows("run_commands") || allows("write_files") ||
                                   allows("use_worker_permissions");
    const std::string* permissionOverride = workerPermissions ? nullptr : &engineDef->advicePermissionArgs;

    const std::wstring resultPath = AdviceResultPath(adviceId);
    EnsureDirectoryWide(PathJoinWide(TriageDirectory(), L"results"));
    RemoveFileWide(resultPath);
    const std::wstring instructionPath = PathJoinWide(PathJoinWide(TriageDirectory(), L"instructions"),
        Utf8ToWide(SanitizeFileNameComponent(adviceId)) + L".md");
    EnsureDirectoryWide(PathJoinWide(TriageDirectory(), L"instructions"));
    // Answer in the dashboard's UI language so the advice reads naturally next to the card.
    const json uiConfig = LoadTriageConfigCached();
    std::string language = uiConfig.is_object() ? GetString(uiConfig, "language", "en") : "en";
    if (language.empty()) language = "en";
    std::string permissionText = "Permissions: ";
    permissionText += allows("read_files") ? "read the instruction and listed log files" : "no file reads";
    permissionText += "; reply with the JSON object as your final message. ";
    permissionText += "You must not change job specifications, models, configuration, credits or queue state, "
                      "and you must not start or retry jobs. Advice is a recommendation only; a person decides. ";
    permissionText += workerPermissions ? "Command execution is allowed by configuration; still do not change anything."
                                        : "Do not run commands or write files.";
    const std::string instruction = BuildTriageAdvicePacket(cardToStart, language) +
        "\n" + permissionText + "\n\nRequired result JSON Schema:\n```json\n" +
        TriageAdviceOutputSchema() + "\n```\n";
    WriteFileAtomicWide(instructionPath, instruction);
    // Read-only modes (agy --mode plan, claude --permission-mode plan, codex --sandbox read-only)
    // cannot write the result file, so the answer is taken from the final message. Engines that
    // can still write the file keep working through the same path.
    const std::string launchPrompt = "Read the instructions file " + WideToUtf8(instructionPath) +
        ". This is a read-only advisory task: do not create a plan or ask for approval. Reply with the "
        "required JSON object as your final message. If you can write files, also write it to the file "
        "named by PC_TRIAGE_RESULT_FILE.";
    std::string command, streamType, commandError, adapter;
    if (!engines->BuildCommand(selectedEngine, modelName, launchPrompt, 300,
                               command, streamType, commandError, &adapter, permissionOverride)) {
        fail(commandError);
        return;
    }

    EnsureDirectoryWide(PathJoinWide(TriageDirectory(), L"logs"));
    StartProcessRequest req;
    req.name = "triage-llm";
    req.commandLine = command;
    req.workingDir = WideToUtf8(GetEffectiveDataDirectoryWide());
    req.mode = ExecMode::Pipe;
    req.openStdin = false;
    req.timeoutSec = 300;
    req.logFile = WideToUtf8(PathJoinWide(PathJoinWide(TriageDirectory(), L"logs"),
        Utf8ToWide(SanitizeFileNameComponent(adviceId)) + L".log"));
    req.agentType = selectedEngine;
    req.jsonStream = true;
    req.supervisorGoal = "Triage advice for " + GetString(cardToStart, "id");
    req.supervisorNotes = "Triage card " + GetString(cardToStart, "id");
    req.env["PC_TRIAGE_RESULT_FILE"] = WideToUtf8(resultPath);
    if (!adapter.empty()) {
        req.agentType = adapter;
        req.jsonStream = true;
    }
    std::string startError;
    const int processId = pm_.StartProcess(req, startError);
    if (processId <= 0) {
        fail(startError.empty() ? "failed to start the advice engine" : startError);
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto card = std::find_if(store_["cards"].begin(), store_["cards"].end(), [&](const json& item) {
        return GetString(item, "id") == GetString(cardToStart, "id");
    });
    if (card != store_["cards"].end() && GetString(*card, "state") == "pending") {
        (*card)["advice"] = {{"source", "llm"}, {"adviceId", adviceId}, {"processId", processId},
                             {"at", GetCurrentTimestampStr()}, {"logFile", req.logFile}};
        (*card)["adviceState"] = "running";
        (*card)["updatedAt"] = GetCurrentTimestampStr();
        SaveLocked();
    }
}

void TriageManager::RefreshIfStale() {
    // The dashboard asks on every refresh; rebuilding cards (all jobs, every BT) at most once a second
    // is enough, and the 5 s background loop keeps them current when nobody is asking.
    const uint64_t now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    const uint64_t last = lastRefreshTickMs_.load();
    if (last != 0 && now >= last && now - last < 1000) return;
    lastRefreshTickMs_ = now;
    Refresh();
}

std::string TriageManager::List(const std::string& requestedState, int64_t sinceVersion,
                                bool includeVersion) {
    RefreshIfStale();
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string state = requestedState.empty() ? "pending" : requestedState;
    if (state != "pending" && state != "all" && state != "acted" && state != "ignored" && state != "resolved" &&
        state != "open" && state != "follow_up")
        return Error("state must be pending, all, acted, ignored, resolved, open, or follow_up").dump();
    // A card that shows elapsed time (a resource wait, a running holder) is not in the store's version:
    // its seconds move on every second. Such a list is built on each call and never cached.
    bool live = false;
    for (const auto& card : store_["cards"]) {
        if (CardHasLiveElapsed(card)) { live = true; break; }
    }
    if (!live && sinceVersion >= 0 && static_cast<uint64_t>(sinceVersion) == storeRev_) {
        return json{{"ok", true}, {"version", storeRev_}, {"unchanged", true}}.dump();
    }
    // 102-8: a triage_list is pure output of the card store plus the current mode, so it can be
    // reused until any of those change. Every change of the store bumps storeRev_, which empties the cache.
    if (listCacheRev_ != storeRev_) {
        listCache_.clear();
        listCacheRev_ = storeRev_;
    }
    const std::string cacheKey = mode_ + "|" + llmMode_ + "|" + state + (includeVersion ? "|v" : "");
    if (!live) {
        const auto hit = listCache_.find(cacheKey);
        if (hit != listCache_.end()) return hit->second;
    }
    const std::time_t nowSec = std::time(nullptr);
    json cards = json::array();
    int pendingTask = 0;
    int pendingProcess = 0;
    int pendingOther = 0;
    int autoUnreviewed = 0;
    int acted = 0;
    int ignored = 0;
    int resolved = 0;
    int withSupervisor = 0;
    int handling = 0, running = 0, waitingBranch = 0, waitingNext = 0, followUp = 0, done = 0, open = 0;
    json jobs = json::object();
    std::vector<const json*> ordered;
    for (const auto& card : store_["cards"]) ordered.push_back(&card);
    std::stable_sort(ordered.begin(), ordered.end(), [](const json* a, const json* b) {
        return GetString(*a, "createdAt") > GetString(*b, "createdAt");
    });
    for (const json* card : ordered) {
        const std::string cardState = GetString(*card, "state");
        const std::string lifecycle = GetString(*card, "lifecycle", cardState == "pending" ? "pending" : "done");
        if (lifecycle == "handling") ++handling;
        else if (lifecycle == "running") ++running;
        else if (lifecycle == "waiting_branch") ++waitingBranch;
        else if (lifecycle == "waiting_next") ++waitingNext;
        else if (lifecycle == "follow_up") ++followUp;
        else if (lifecycle == "done") ++done;
        if (lifecycle != "done") ++open;
        if (cardState == "acted") ++acted;
        else if (cardState == "ignored") ++ignored;
        else if (cardState == "resolved") ++resolved;
        const std::string handoffState = GetString(GetObject(*card, "handoff"), "state");
        if (cardState == "pending" && (handoffState == "queued" || handoffState == "running")) ++withSupervisor;
        if (cardState == "pending") {
            const std::string kind = GetString(*card, "kind");
            if (kind == "job_failure" || kind == "bt_escalation_failure" || kind == "direction_failure") ++pendingTask;
            else if (kind == "process_failure") ++pendingProcess;
            else ++pendingOther;
        }
        const json decision = GetObject(*card, "decision");
        if (cardState == "acted" && decision.contains("reviewed") && decision["reviewed"].is_boolean() &&
            !decision["reviewed"].get<bool>()) ++autoUnreviewed;
        if (state == "all" || cardState == state || lifecycle == state || (state == "open" && lifecycle != "done")) {
            json item = *card;
            if (CardHasLiveElapsed(item)) ApplyLiveElapsed(item, nowSec);
            cards.push_back(std::move(item));
        }
        const std::string jobId = CardTargetJob(*card);
        if (!jobId.empty() && !jobs.contains(jobId)) {
            json summary = {{"cardId", GetString(*card, "id")}, {"state", cardState}, {"lifecycle", lifecycle}};
            if (!handoffState.empty()) summary["handoff"] = handoffState;
            if (!decision.is_null() && decision.is_object()) {
                summary["candidateId"] = GetString(decision, "candidateId");
                summary["by"] = GetString(decision, "by");
                summary["actor"] = GetString(decision, "actor");
                summary["reason"] = GetString(decision, "reason");
                if (decision.contains("adviceFollowed") && decision["adviceFollowed"].is_boolean())
                    summary["adviceFollowed"] = decision["adviceFollowed"];
            }
            jobs[jobId] = std::move(summary);
        }
    }
    json counts = {{"pendingTask", pendingTask}, {"pendingProcess", pendingProcess},
                   {"pendingOther", pendingOther}, {"autoUnreviewed", autoUnreviewed},
                    {"acted", acted}, {"ignored", ignored}, {"resolved", resolved},
                    {"withSupervisor", withSupervisor}, {"handling", handling}, {"running", running},
                    {"waitingBranch", waitingBranch}, {"waitingNext", waitingNext},
                    {"followUp", followUp}, {"done", done}, {"open", open}};
    json out = {{"ok", true}, {"cards", std::move(cards)}, {"counts", std::move(counts)},
                {"jobs", std::move(jobs)}, {"mode", mode_}, {"llmMode", llmMode_}};
    if (includeVersion) out["version"] = storeRev_;
    std::string text = out.dump();
    if (!live) listCache_[cacheKey] = text;
    return text;
}

std::string TriageManager::Get(const std::string& id) {
    RefreshIfStale();
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& card : store_["cards"]) {
        if (GetString(card, "id") != id) continue;
        json item = card;
        if (CardHasLiveElapsed(item)) ApplyLiveElapsed(item, std::time(nullptr));
        return json{{"ok", true}, {"card", std::move(item)}}.dump();
    }
    return Error("triage card not found: " + id).dump();
}

std::string TriageManager::RequestAdvice(const std::string& id) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto card = std::find_if(store_["cards"].begin(), store_["cards"].end(), [&](const json& item) {
            return GetString(item, "id") == id;
        });
        if (card == store_["cards"].end()) return Error("triage card not found: " + id).dump();
        if (GetString(*card, "state") != "pending") return Error("only pending cards can request advice").dump();
        if (GetString(*card, "adviceState") == "none" || GetString(*card, "adviceState") == "failed") {
            (*card)["adviceState"] = "requested";
            (*card)["advice"] = nullptr;
            (*card)["updatedAt"] = GetCurrentTimestampStr();
            SaveLocked();
        }
    }
    PumpAdvice();
    return Get(id);
}

std::string TriageManager::Acknowledge(const std::string& id, bool allAuto) {
    std::lock_guard<std::mutex> lock(mutex_);
    int changed = 0;
    json selected;
    for (auto& card : store_["cards"]) {
        if (allAuto) {
            json decision = GetObject(card, "decision");
            if (GetString(card, "state") != "acted" || !decision.is_object() ||
                (GetString(decision, "by") != "hancho-auto" && GetString(decision, "by") != "llm-auto") ||
                (decision.contains("reviewed") && decision["reviewed"].is_boolean() && decision["reviewed"].get<bool>())) continue;
            decision["reviewed"] = true;
            card["decision"] = decision;
            card["updatedAt"] = GetCurrentTimestampStr();
            ++changed;
        } else if (GetString(card, "id") == id) {
            json decision = GetObject(card, "decision");
            if (GetString(card, "state") != "acted" || !decision.is_object() ||
                (GetString(decision, "by") != "hancho-auto" && GetString(decision, "by") != "llm-auto"))
                return Error("card has no automatic decision to acknowledge").dump();
            decision["reviewed"] = true;
            card["decision"] = decision;
            card["updatedAt"] = GetCurrentTimestampStr();
            selected = card;
            ++changed;
            break;
        }
    }
    if (!changed) return Error(allAuto ? "no unreviewed automatic decisions" : "triage card not found: " + id).dump();
    SaveLocked();
    if (allAuto) return json{{"ok", true}, {"acknowledged", changed}}.dump();
    return json{{"ok", true}, {"card", std::move(selected)}}.dump();
}

std::string TriageManager::Decide(const std::string& id, const std::string& candidateId,
                                 const std::string& reason, const json& params, const std::string& by) {
    // A person choosing "ask the supervisor to fix the specification" hands the card to a batch
    // supervisor; the card stays pending until the supervisor records what it did.
    if ((candidateId == "fix_spec" || candidateId == "recover_workspace") && by == "human")
        return Handoff({id}, false);
    return DecideInternal(id, candidateId, reason, params, by);
}

std::string TriageManager::DecideInternal(const std::string& id, const std::string& candidateId,
                                          const std::string& reason, const json& params,
                                          const std::string& by) {
    json card;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = std::find_if(store_["cards"].begin(), store_["cards"].end(), [&](const json& item) {
            return GetString(item, "id") == id;
        });
        if (found == store_["cards"].end()) return Error("triage card not found: " + id).dump();
        if (GetString(*found, "state") != "pending") return Error("triage card is not pending").dump();
        if (deciding_.count(id)) return Error("triage card is already being decided").dump();
        if (!FindCandidate(*found, candidateId)) return Error("candidate is not present on this card").dump();
        if (candidateId == "ignore" && reason.empty()) return Error("ignore requires a reason").dump();
        if (candidateId == "ack" && reason.empty()) return Error("ack requires a reason").dump();
        if (candidateId == "cancel" && by == "supervisor" && reason.empty())
            return Error("supervisor cancel requires a reason").dump();
        if (by != "human" && by != "supervisor" && by != "hancho-auto" && by != "llm-auto")
            return Error("by must be human, supervisor, hancho-auto, or llm-auto").dump();
        if ((by == "hancho-auto" || by == "llm-auto") && !GetString(*found, "id").empty()) {
            const json* candidate = FindCandidate(*found, candidateId);
            if (!candidate || !candidate->value("safe", false) ||
                GetObject(*found, "flags").value("needsHuman", false))
                return Error("automatic decision failed safety guards").dump();
        }
        card = *found;
        deciding_.insert(id);
    }
    // Released on every return path (the lock is not held when the deleter runs).
    auto releaseDeciding = std::shared_ptr<void>(nullptr, [this, id](void*) {
        std::lock_guard<std::mutex> lock(mutex_);
        deciding_.erase(id);
    });

    const json target = GetObject(card, "target");
    std::string result = "Recorded " + candidateId + ".";
    std::string actionError;
    json routineAskResult;
    const std::string directionId = GetString(target, "directionId");
    if (candidateId == "retry" && !directionId.empty()) {
        // 102-10: retry applies to the failed direction, never to a single job inside it.
        const std::string btId = GetString(target, "btId");
        if (!btId.empty() && btm_) {
            const std::string response = btm_->Retry(btId, "", false);
            if (!ResponseOk(response, actionError)) return Error(actionError).dump();
            result = "Retried behavior tree " + btId + ".";
        } else {
            const std::string response = tqm_.DirectionRetryJobs(directionId, false, false,
                                                                 TaskQueueCaller::External, actionError);
            if (!actionError.empty() || !ResponseOk(response, actionError)) return Error(actionError).dump();
            result = "Retried failed jobs in direction " + directionId + ".";
        }
    } else if (candidateId == "redo" && !directionId.empty()) {
        // Rescue: a superseding direction in the same task, capped at two hops by default.
        const std::string extraInstructions = GetString(params, "instructions");
        int hops = 0;
        std::unordered_set<std::string> visited;
        std::string walk = directionId;
        while (!walk.empty() && visited.insert(walk).second) {
            json previousRecord;
            if (!tqm_.DirectionGet(walk, previousRecord)) break;
            const std::string previous = GetString(previousRecord, "supersedes");
            if (previous.empty()) break;
            ++hops;
            walk = previous;
        }
        const long long maxHops = GetNumber(target, "maxHops", 2);
        const bool automatic = by == "hancho-auto" || by == "llm-auto";
        if (automatic && hops >= maxHops)
            return Error("rescue direction chain has reached the configured limit").dump();
        const std::string taskId = GetString(target, "taskId");
        json dirRecord;
        tqm_.DirectionGet(directionId, dirRecord);
        const std::string cardNumber = (dirRecord.contains("card") && dirRecord["card"].is_object())
            ? GetString(dirRecord["card"], "number") : std::string();
        const std::string effTaskId = taskId.empty() ? GetString(dirRecord, "taskId") : taskId;

        if (!cardNumber.empty()) {
            std::string redoErr;
            const std::string redoNote = !extraInstructions.empty() ? extraInstructions : reason;
            const std::string redoResponse = tqm_.CardRedo(effTaskId, cardNumber, false, "", false, "",
                                                           redoNote, false, "", redoErr);
            if (!redoErr.empty() || !ResponseOk(redoResponse, redoErr)) return Error(redoErr).dump();
            json redone = json::parse(redoResponse, nullptr, false);
            const std::string rescueDirId = redone.value("directionId", redone.value("id", std::string()));
            const std::string newNumber = redone.value("number", std::string());
            result = "Created rescue direction " + rescueDirId + " (" + newNumber + ").";
            if (btm_) {
                std::string runErr;
                const std::string runResp = btm_->CardRun(effTaskId, newNumber, false, 1, false, "");
                if (!ResponseOk(runResp, runErr)) {
                    result += " Direction run failed: " + runErr;
                }
            }
        } else {
            std::string queue = GetString(target, "queue");
            json rescueJobs = json::array();
            const json failedIds = target.value("failedJobIds", json::array());
            for (const auto& idValue : failedIds) {
                const std::string jobId = idValue.is_string() ? idValue.get<std::string>() : std::string();
                if (jobId.empty()) continue;
                std::string getErr;
                json got = json::parse(tqm_.TaskQueueGet(jobId, true, 0, getErr), nullptr, false);
                if (!got.is_object() || !got.value("ok", false)) continue;
                json job = GetObject(got, "job");
                if (job.empty()) continue;
                job["id"] = jobId + "-r" + std::to_string(hops + 1);
                job["supersedes"] = jobId;
                if (queue.empty()) queue = GetString(job, "taskqueue");
                job.erase("taskqueue");
                if (!extraInstructions.empty()) {
                    std::string baseInstr = GetString(GetObject(job, "instructions"), "text",
                                                      GetString(job, "instructions_text"));
                    if (!baseInstr.empty()) baseInstr += "\n\n";
                    baseInstr += "## Rescue instructions\n" + extraInstructions;
                    job["instructions_text"] = baseInstr;
                    job.erase("instructions");
                }
                rescueJobs.push_back(std::move(job));
            }
            if (rescueJobs.empty()) return Error("no failed jobs left to rescue").dump();
            if (queue.empty()) queue = "main";
            // An implicit task has no task record; with no explicit task the new jobs inherit the
            // superseded job's task through `supersedes`, which keeps them in the same task.
            std::string rescueTaskId;
            std::string taskErr;
            if (!effTaskId.empty() && tqm_.ValidateTaskActive(effTaskId, taskErr)) rescueTaskId = effTaskId;
            std::string addErr;
            const std::string addResponse = tqm_.TaskQueueAdd(queue, rescueJobs.dump(), 1, "", addErr, "", rescueTaskId);
            if (!addErr.empty() || !ResponseOk(addResponse, addErr)) return Error(addErr).dump();
            json added = json::parse(addResponse, nullptr, false);
            const std::string rescueDirId = added.value("direction_id", std::string());
            if (!rescueDirId.empty()) {
                std::string linkErr;
                tqm_.DirectionSetRedo(directionId, rescueDirId, reason, linkErr);
                if (!linkErr.empty()) result += " Direction link failed: " + linkErr;
            }
            result = "Created rescue direction " + rescueDirId + " with " +
                     std::to_string(rescueJobs.size()) + " job(s).";
            if (!extraInstructions.empty()) result += " Rescue instructions were applied to the job instructions.";
        }
    } else if (TriageDecisionClosesDirection(candidateId) && !directionId.empty()) {
        // 102-7: closing the card closes only its direction, never the parent task. Retry and
        // redo deliberately take their own branches below and leave the direction open.
        result = "Closed direction " + directionId + " without rerunning it.";
        json closeDecision = {{"candidateId", candidateId}, {"result", result},
                              {"reason", reason}, {"by", by}};
        std::string closeErr;
        const std::string closeResponse = tqm_.DirectionClose(
            directionId, TriageDecisionCloseResult(candidateId),
            reason.empty() ? candidateId : reason, closeErr, closeDecision);
        if (closeErr.empty()) {
            json closed = json::parse(closeResponse, nullptr, false);
            if (closed.is_object() && !closed.value("ok", false))
                closeErr = closed.value("error", closeErr);
        }
        if (!closeErr.empty()) {
            result = "Recorded " + candidateId + "; direction close failed: " + closeErr;
        } else if (btm_) {
            // Outside every TriageManager/TaskQueueManager lock: ends the card's tree wait and starts
            // the cards after it when the decision closed the card as a success (rule R7).
            btm_->NotifyDirectionClosed(directionId, TriageDecisionCloseResult(candidateId));
        }
    } else if (candidateId == "retry" || candidateId == "retry_raise_timeout") {
        const std::string routineName = GetString(target, "routine");
        if (candidateId == "retry" && !routineName.empty()) {
            if (!routineRunHandler_) return Error("routine run handler is unavailable").dump();
            const std::string resp = routineRunHandler_(routineName, GetString(params, "cwd"));
            if (!ResponseOk(resp, actionError)) return Error(actionError).dump();
            result = "Started routine " + routineName + ".";
        } else {
            const std::string jobId = GetString(target, "jobId");
            if (jobId.empty()) return Error("job target is missing").dump();
            if (candidateId == "retry_raise_timeout") {
                TaskQueueJob snapshot;
                if (!tqm_.GetJobSnapshot(jobId, snapshot)) return Error("task queue job not found: " + jobId).dump();
                // The 4x cap is measured from the job's first timeout, not from an already raised one.
                int original = static_cast<int>(GetNumber(target, "originalTimeoutSec", snapshot.timeoutSec));
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (!store_.contains("originalTimeouts") || !store_["originalTimeouts"].is_object())
                        store_["originalTimeouts"] = json::object();
                    json& originals = store_["originalTimeouts"];
                    if (originals.contains(jobId) && originals[jobId].is_number()) original = originals[jobId].get<int>();
                    else originals[jobId] = original;
                }
                double multiplier = 2.0;
                if (params.contains("multiplier") && params["multiplier"].is_number()) multiplier = params["multiplier"].get<double>();
                if (!std::isfinite(multiplier) || multiplier < 1.5 || multiplier > 4.0)
                    return Error("multiplier must be between 1.5 and 4").dump();
                const std::wstring queuePath = TaskQueueManager::GetTaskQueueFileWide(snapshot.taskqueue);
                json queueFile = json::parse(ReadFileUtf8Wide(queuePath), nullptr, false);
                int queueMax = queueFile.is_object() ? static_cast<int>(GetNumber(queueFile, "max_timeout_sec", 7200)) : 7200;
                int newTimeout = static_cast<int>(std::ceil(original * multiplier));
                newTimeout = std::min(newTimeout, std::min(original * 4, queueMax));
                if (original <= 0 || newTimeout <= snapshot.timeoutSec)
                    return Error("timeout cannot be raised within the configured cap").dump();
                const std::string updated = tqm_.TaskQueueUpdate(jobId, json{{"timeout_sec", newTimeout}}.dump(),
                                                                  TaskQueueCaller::External, actionError);
                if (!actionError.empty() || !ResponseOk(updated, actionError)) return Error(actionError).dump();
                result = "Raised timeout to " + std::to_string(newTimeout) + " seconds.";
            }
            // The user chose retry on the card, so a behavior-tree job is retried through its tree (bt_retry)
            // instead of being refused as an external taskqueue_retry.
            const std::string response = tqm_.TaskQueueRetry(jobId, false, false, TaskQueueCaller::Gui, actionError);
            if (!actionError.empty() || !ResponseOk(response, actionError)) return Error(actionError).dump();
            result += " Retried job " + jobId + ".";
        }
    } else if (candidateId == "cancel") {
        const std::string response = tqm_.TaskQueueCancel(GetString(target, "jobId"), actionError);
        if (!actionError.empty() || !ResponseOk(response, actionError)) return Error(actionError).dump();
        result = "Cancelled job " + GetString(target, "jobId") + ".";
    } else if (candidateId == "recalibrate") {
        std::string listError;
        json listed = json::parse(tqm_.TaskQueueList("", "", 0, listError), nullptr, false);
        const int actual = static_cast<int>(GetNumber(target, "actualDurationSec", 0));
        const std::string name = GetString(target, "name");
        const std::string queueName = GetString(target, "queue");
        int updatedCount = 0;
        if (listed.is_object() && listed.contains("jobs") && listed["jobs"].is_array()) {
            for (const auto& job : listed["jobs"]) {
                const std::string jobName = GetString(job, "name");
                const std::string state = GetString(job, "state");
                if (GetString(job, "taskqueue") != queueName || name.empty() || jobName.rfind(name, 0) != 0 ||
                    state == "succeeded" || state == "failed" || state == "cancelled") continue;
                const std::string response = tqm_.TaskQueueUpdate(GetString(job, "id"),
                    json{{"estimate_sec", actual}}.dump(), TaskQueueCaller::External, actionError);
                if (!actionError.empty() || !ResponseOk(response, actionError)) break;
                ++updatedCount;
            }
        }
        if (!actionError.empty()) return Error(actionError).dump();
        result = updatedCount ? "Recalibrated " + std::to_string(updatedCount) + " unfinished job(s)."
                              : "No unfinished matching jobs; recorded the measured duration.";
    } else if (candidateId == "retry_with_change") {
        const std::string jobId = GetString(target, "jobId");
        if (jobId.empty()) return Error("job target is missing").dump();
        TaskQueueJob snapshot;
        if (!tqm_.GetJobSnapshot(jobId, snapshot)) return Error("task queue job not found: " + jobId).dump();

        const std::string newEngine = GetString(params, "engine");
        const std::string newModel = GetString(params, "model");
        const std::string newCommand = GetString(params, "command");
        const std::string newInstructions = GetString(params, "instructions");
        if (newEngine.empty() && newModel.empty() && newCommand.empty() && newInstructions.empty()) {
            return Error("retry_with_change requires params.engine/model, params.command, or params.instructions").dump();
        }

        json patch = json::object();
        if (!newCommand.empty()) {
            patch["command"] = newCommand;
        } else if (!newEngine.empty() || !newModel.empty()) {
            // Rewrite only the flag values / placeholders; never replace the old engine by substring.
            std::string updatedCmd;
            if (!RewriteTriageCommandEngineModel(snapshot.command, newEngine, newModel, updatedCmd)) {
                return Error("cannot rewrite engine/model in command; pass params.command explicitly").dump();
            }
            patch["command"] = updatedCmd;
            if (by == "human") {
                patch["approved_by"] = "human";
                patch["approval_reason"] = reason.empty() ? "triage retry_with_change" : reason;
            }
        }
        if (!newInstructions.empty()) {
            patch["instructions_text"] = newInstructions;
        }
        const std::string updResp = tqm_.TaskQueueUpdate(jobId, patch.dump(), TaskQueueCaller::Gui, actionError);
        if (!actionError.empty() || !ResponseOk(updResp, actionError)) return Error(actionError).dump();

        const std::string retryResp = tqm_.TaskQueueRetry(jobId, false, false, TaskQueueCaller::Gui, actionError);
        if (!actionError.empty() || !ResponseOk(retryResp, actionError)) return Error(actionError).dump();
        result = "Updated job " + jobId + " and retried.";
    } else if (candidateId == "bt_retry") {
        if (!btm_) return Error("behavior tree manager is unavailable").dump();
        const std::string response = btm_->Retry(GetString(target, "btId"), GetString(target, "nodeId"), false);
        if (!ResponseOk(response, actionError)) return Error(actionError).dump();
        result = "Retried behavior tree " + GetString(target, "btId") + ".";
    } else if (candidateId == "bt_cancel") {
        if (!btm_) return Error("behavior tree manager is unavailable").dump();
        const std::string response = btm_->Cancel(GetString(target, "btId"));
        if (!ResponseOk(response, actionError)) return Error(actionError).dump();
        result = "Cancelled behavior tree " + GetString(target, "btId") + ".";
    } else if (candidateId == "bt_resume") {
        if (!btm_) return Error("behavior tree manager is unavailable").dump();
        const std::string answer = GetString(params, "answer");
        if (answer.empty()) return Error("bt_resume requires params.answer").dump();
        const std::string response = btm_->Resume(GetString(target, "btId"), GetString(target, "nodeId"), answer, reason);
        if (!ResponseOk(response, actionError)) return Error(actionError).dump();
        result = "Resumed behavior tree " + GetString(target, "btId") + ".";
    } else if (candidateId == "restart") {
        StartProcessRequest request;
        request.name = GetString(target, "name");
        request.commandLine = GetString(target, "command");
        request.workingDir = GetString(target, "cwd");
        request.mode = StringToExecMode(GetString(target, "mode", "pipe"));
        request.timeoutSec = static_cast<int>(GetNumber(target, "timeoutSec", 0));
        request.idleTimeoutSec = static_cast<int>(GetNumber(target, "idleTimeoutSec", 0));
        const int processId = pm_.StartProcess(request, actionError);
        if (processId <= 0) return Error(actionError.empty() ? "failed to restart process" : actionError).dump();
        result = "Restarted process as #" + std::to_string(processId) + ".";
    } else if (candidateId == "ignore") {
        result = "Ignored: " + reason;
    } else if (candidateId == "ack") {
        result = "Acknowledged: " + reason;
    } else if (candidateId == "investigate") {
        result = reason.empty() ? "Recorded investigation request." : "Recorded investigation request: " + reason;
    } else if (candidateId == "wait") {
        result = "Recorded; the resource scheduler will continue waiting.";
    } else if (candidateId == "update_routine") {
        // 093-5: hand the stale routine to the LLM and wait for a proposal. The approved
        // version keeps running until a person approves the proposal.
        if (!routineAskHandler_) return Error("routine ask handler is unavailable").dump();
        const std::string routineName = params.value("name", GetString(target, "routine"));
        if (routineName.empty()) return Error("routine name is required for update_routine").dump();
        const std::string cwd = params.value("cwd", std::string());
        const std::string request = reason.empty()
                                        ? "Fix the stale routine " + routineName +
                                              ": compare routine show with its input diff and update the definition."
                                        : reason;
        const std::string response = routineAskHandler_(routineName, cwd, request);
        routineAskResult = json::parse(response, nullptr, false);
        if (routineAskResult.is_discarded() || !routineAskResult.value("ok", false)) {
            return Error("routine ask failed: " +
                         (routineAskResult.is_discarded() ? response
                                                          : routineAskResult.value("error", response))).dump();
        }
        result = "Asked the LLM to update routine " + routineName + "; a proposal is awaiting approval.";
    } else if (candidateId == "recover_workspace") {
        result = "Recorded recover_workspace for supervisor handling.";
    } else if (candidateId == "show_holder" || candidateId == "fix_spec") {
        result = "Recorded " + candidateId + " for the dashboard to handle.";
    } else {
        return Error("unsupported candidate: " + candidateId).dump();
    }

    std::string targetTaskId = GetString(GetObject(card, "target"), "taskId");
    const std::string jobId = CardTargetJob(card);
    if (!jobId.empty()) {
        TaskQueueJob jobSnapshot;
        if (tqm_.GetJobSnapshot(jobId, jobSnapshot)) {
            if (targetTaskId.empty()) targetTaskId = jobSnapshot.taskId;
            const std::string actor = by == "human" ? "human" : by == "hancho-auto" ? "hancho" : "llm";
            const std::string line = "[triage] " + actor + " (" + by + ") chose " + candidateId + ": " + reason;
            const std::string notes = jobSnapshot.notes.empty() ? line : jobSnapshot.notes + "\n" + line;
            const std::string noteResponse = tqm_.TaskQueueUpdate(jobId, json{{"notes", notes}}.dump(),
                                                                  TaskQueueCaller::External, actionError);
            if (!actionError.empty() || !ResponseOk(noteResponse, actionError)) result += " Notes update failed: " + actionError;
        }
    }

    json updated;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = std::find_if(store_["cards"].begin(), store_["cards"].end(), [&](const json& item) {
            return GetString(item, "id") == id;
        });
        if (found == store_["cards"].end()) return Error("triage card disappeared while deciding").dump();
        const std::string state = candidateId == "ignore" ? "ignored" : "acted";
        const std::string actor = by == "human" ? "human" : by == "hancho-auto" ? "hancho" : "llm";
        const json advice = GetObject(card, "advice");
        const std::string adviceCandidateId = GetString(advice, "candidateId");
        json decision = {{"candidateId", candidateId}, {"by", by}, {"actor", actor},
                         {"actorDetail", by}, {"reason", reason},
                         {"at", GetCurrentTimestampStr()}, {"result", result}, {"ok", true}};
        const std::string failureStamp = GetString(target, "failureStamp");
        if (!failureStamp.empty()) decision["failureStamp"] = failureStamp;
        if (!adviceCandidateId.empty()) {
            decision["adviceCandidateId"] = adviceCandidateId;
            decision["adviceConfidence"] = GetString(advice, "confidence");
            decision["adviceFollowed"] = adviceCandidateId == candidateId;
        }
        (*found)["state"] = state;
        (*found)["updatedAt"] = GetCurrentTimestampStr();
        (*found)["decision"] = std::move(decision);
        if (!routineAskResult.is_null()) {
            (*found)["routineAsk"] = routineAskResult;
            json info = GetObject(*found, "info");
            info["proposalPending"] = json::array({json{{"k", "proposalPending"},
                                                         {"v", true},
                                                         {"text", "A routine proposal is waiting for approval."}}});
            (*found)["info"] = std::move(info);
        }
        json manual = GetObject(*found, "manual");
        if (by == "human" && !manual.empty()) {
            (*found)["decision"]["route"] = "manual";
            manual["state"] = "done";
            manual["endedAt"] = GetCurrentTimestampStr();
            (*found)["manual"] = manual;
        }
        if (by == "hancho-auto" || by == "llm-auto") (*found)["decision"]["reviewed"] = false;
        if (by != "human" && (candidateId == "retry" || candidateId == "retry_raise_timeout")) {
            const bool directionRetry = CardTargetJob(*found).empty();
            const std::string retryTarget = directionRetry
                ? GetString(GetObject(*found, "target"), "directionId") : CardTargetJob(*found);
            // A direction card has no single failure class; TriageAutoChoice uses the same
            // "<directionId>|" key for its one automatic retry guard.
            const std::string retry = retryTarget + "|" +
                (directionRetry ? std::string() : FailureClassFor(*found));
            if (std::find(store_["autoRetries"].begin(), store_["autoRetries"].end(), json(retry)) == store_["autoRetries"].end())
                store_["autoRetries"].push_back(retry);
        }
        updated = *found;
        SaveLocked();
    }
    if (!targetTaskId.empty()) {
        const std::string logText = reason.empty() ? candidateId : (candidateId + ": " + reason);
        tqm_.TaskLog(targetTaskId, "triage_decided", jobId, "", logText, "");
    }
    return json{{"ok", true}, {"card", std::move(updated)}, {"result", result}}.dump();
}

bool TriageManager::UpdateOutcomesLocked(const json& jobs, const json& btStates, const json& btFailures) {
    const std::string now = GetCurrentTimestampStr();
    json& cards = store_["cards"];
    // The fields this function writes, as they were on entry (per card, in card order). Comparing them at
    // the end tells whether anything changed, without copying the whole store.
    static const char* const kOutcomeFields[] = {"outcome", "previousCardId", "manual", "lifecycle", "updatedAt"};
    auto fieldOf = [](const json& card, const char* field) {
        return card.is_object() && card.contains(field) ? card[field] : json();
    };
    std::vector<json> before;
    before.reserve(cards.size());
    for (const auto& card : cards) {
        json snapshot = json::object();
        for (const char* field : kOutcomeFields) snapshot[field] = fieldOf(card, field);
        before.push_back(std::move(snapshot));
    }

    const TriageJobIndex jobIndex = BuildTriageJobIndex(jobs);
    std::unordered_map<std::string, std::string> cardIdByKey;
    std::unordered_map<std::string, json*> cardById;
    for (auto& card : cards) {
        const std::string key = GetString(card, "key");
        const std::string id = GetString(card, "id");
        if (!key.empty()) cardIdByKey[key] = id;
        if (!id.empty()) cardById.emplace(id, &card);
    }

    std::unordered_map<std::string, std::string> previousByKey;
    for (auto& card : cards) {
        if (!TracksOutcome(card)) continue;
        json outcome = TriageOutcome(card, jobIndex, btStates, btFailures);
        if (!outcome.is_object()) {
            card.erase("outcome");
            continue;
        }
        if (outcome.contains("nextKey")) {
            const std::string nextKey = GetString(outcome, "nextKey");
            outcome["nextCardId"] = TriageCardIdFromKey(nextKey);
            previousByKey[nextKey] = GetString(card, "id");
        }
        json branch = GetObject(outcome, "branch");
        if (branch.contains("jobs") && branch["jobs"].is_array()) {
            for (auto& item : branch["jobs"]) {
                if (GetString(item, "state") != "failed") continue;
                const std::string key = GetString(item, "key");
                const auto cardId = cardIdByKey.find(key);
                if (cardId != cardIdByKey.end()) item["cardId"] = cardId->second;
            }
            outcome["branch"] = branch;
        }
        card["outcome"] = std::move(outcome);
    }

    // Closure depends on other cards (failed branches and retry successors), so recompute until stable.
    const size_t maxPasses = cards.size() + 1;
    for (size_t pass = 0; pass < maxPasses; ++pass) {
        bool changed = false;
        for (auto& card : cards) {
            if (!TracksOutcome(card)) continue;
            json outcome = GetObject(card, "outcome");
            if (outcome.empty()) continue;
            const std::string outcomeState = GetString(outcome, "state");
            bool nextClosed = true;
            if (outcomeState == "failed_again") {
                const std::string nextKey = GetString(outcome, "nextKey");
                const auto next = cardIdByKey.find(nextKey);
                outcome["nextCardId"] = TriageCardIdFromKey(nextKey);
                // A failure that was not given a card (absorbed by a tree or kind off) has nothing to close.
                if (next != cardIdByKey.end()) {
                    const auto nextCard = cardById.find(next->second);
                    nextClosed = nextCard != cardById.end() && IsClosedCard(*nextCard->second);
                }
            }
            json branch = GetObject(outcome, "branch");
            bool branchClosed = true;
            if (branch.contains("jobs") && branch["jobs"].is_array()) {
                for (auto& item : branch["jobs"]) {
                    const std::string state = GetString(item, "state");
                    if (state == "failed") {
                        const std::string key = GetString(item, "key");
                        const auto cardId = cardIdByKey.find(key);
                        // No card for a failed dependent means Hancho does not track it (its behavior
                        // tree absorbed the failure, it sits inside an escalation, or its kind is off).
                        // Waiting for a card that will never exist would keep the branch open forever.
                        if (cardId == cardIdByKey.end()) continue;
                        item["cardId"] = cardId->second;
                        const auto failedCard = cardById.find(cardId->second);
                        if (failedCard == cardById.end() || !IsClosedCard(*failedCard->second)) branchClosed = false;
                    } else if (state != "succeeded" && state != "cancelled" && state != "closed" &&
                               state != "takenOver") {
                        branchClosed = false;
                    }
                }
                branch["done"] = branchClosed;
                outcome["branch"] = branch;
            }
            // The tree the job belongs to must have finished as well (see TriageOutcome).
            const std::string treeState = GetString(GetObject(outcome, "bt"), "state");
            const bool treeFinished = treeState.empty() || treeState == "succeeded" || treeState == "cancelled";
            const bool rootTerminal = outcomeState == "succeeded" || outcomeState == "cancelled" ||
                                      outcomeState == "gone";
            // A BT escalation that failed again is followed by its successor card, which tracks the tree.
            const bool supersededByCard = GetString(card, "kind") == "bt_escalation_failure" &&
                                          outcomeState == "failed_again";
            const bool complete = (rootTerminal || (outcomeState == "failed_again" && nextClosed)) &&
                                  branchClosed && (treeFinished || outcomeState == "gone" || supersededByCard);
            outcome["complete"] = complete;
            if (card.value("outcome", json::object()) != outcome) {
                card["outcome"] = outcome;
                changed = true;
            }
        }
        if (!changed) break;
    }

    for (size_t index = 0; index < cards.size(); ++index) {
        json& card = cards[index];
        const auto previous = previousByKey.find(GetString(card, "key"));
        if (previous != previousByKey.end()) card["previousCardId"] = previous->second;

        json manual = GetObject(card, "manual");
        if (!manual.empty() && GetString(manual, "state") == "working" &&
            GetString(card, "state") != "pending") {
            manual["state"] = "done";
            manual["endedAt"] = now;
            card["manual"] = manual;
        }

        const std::string state = GetString(card, "state");
        const json outcome = GetObject(card, "outcome");
        const std::string outcomeState = GetString(outcome, "state");
        std::string lifecycle;
        if (IsClosedCard(card)) lifecycle = "done";
        else if (state == "pending") {
            const std::string handoffState = GetString(GetObject(card, "handoff"), "state");
            lifecycle = (handoffState == "queued" || handoffState == "running" ||
                         GetString(manual, "state") == "working") ? "handling" : "pending";
        } else if (outcomeState == "rerunning") lifecycle = "running";
        else if (outcomeState == "failed_again") {
            const std::string nextId = GetString(outcome, "nextCardId");
            const auto next = nextId.empty() ? cardById.end() : cardById.find(nextId);
            lifecycle = next == cardById.end() || !IsClosedCard(*next->second) ? "waiting_next" : "waiting_branch";
        } else if (outcomeState == "not_rerun") lifecycle = "follow_up";
        else if (outcome.is_object() && outcome.contains("complete") && !outcome["complete"].get<bool>())
            lifecycle = "waiting_branch";
        else lifecycle = "pending";
        if (GetString(card, "lifecycle") != lifecycle) {
            card["lifecycle"] = lifecycle;
            card["updatedAt"] = now;
        }
        if (outcome.is_object()) {
            json current = outcome;
            current.erase("at");
            json previousOutcome = before[index]["outcome"];
            if (!previousOutcome.is_object()) previousOutcome = json::object();
            json prior = previousOutcome;
            prior.erase("at");
            if (current != prior) {
                card["outcome"]["at"] = now;
                card["updatedAt"] = now;
            } else if (previousOutcome.contains("at")) {
                card["outcome"]["at"] = previousOutcome["at"];
            }
        }
    }

    bool changed = false;
    for (size_t index = 0; index < cards.size() && !changed; ++index) {
        for (const char* field : kOutcomeFields) {
            if (fieldOf(cards[index], field) != before[index][field]) {
                changed = true;
                break;
            }
        }
    }
    return changed;
}

std::string TriageManager::MarkManual(const std::string& id) {
    json card;
    std::string language;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = std::find_if(store_["cards"].begin(), store_["cards"].end(), [&](const json& item) {
            return GetString(item, "id") == id;
        });
        if (found == store_["cards"].end()) return Error("triage card not found: " + id).dump();
        if (GetString(*found, "state") != "pending") return Error("only a pending card can be taken over by hand").dump();
        (*found)["manual"] = {{"state", "working"}, {"at", GetCurrentTimestampStr()},
                              {"by", "human"}};
        (*found)["lifecycle"] = "handling";
        (*found)["updatedAt"] = GetCurrentTimestampStr();
        card = *found;
        language = language_;
        SaveLocked();
    }
    const std::string jobId = CardTargetJob(card);
    TaskQueueJob snapshot;
    if (!jobId.empty() && tqm_.GetJobSnapshot(jobId, snapshot)) {
        const std::string line = "[triage] human took card " + id + " over by hand (prompt copied)";
        std::string noteError;
        tqm_.TaskQueueUpdate(jobId, json{{"notes", snapshot.notes.empty() ? line : snapshot.notes + "\n" + line}}.dump(),
                             TaskQueueCaller::External, noteError);
    }
    std::wstring cliPath = L"hancho-cli.exe";
#ifdef _WIN32
    wchar_t self[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) > 0) {
        std::wstring dir = self;
        const size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) cliPath = dir.substr(0, slash + 1) + L"hancho-cli.exe";
    }
#endif
    const std::string cli = "\"" + WideToUtf8(cliPath) + "\" --data-dir \"" +
                            WideToUtf8(GetEffectiveDataDirectoryWide()) + "\"";
    const std::string prompt = BuildTriageHandoffInstructions(json::array({card}), cli, language, true);
    return json{{"ok", true}, {"card", card}, {"prompt", prompt}}.dump();
}

bool TriageManager::UpdateHandoffsLocked(const json& supervisorJobs) {
    // The state of each supervisor job by id (the first job with an id wins).
    std::unordered_map<std::string, std::string> stateById;
    for (const auto& job : supervisorJobs) {
        const std::string id = GetString(job, "id");
        if (!id.empty()) stateById.emplace(id, GetString(job, "state"));
    }
    bool changed = false;
    for (auto& card : store_["cards"]) {
        json handoff = GetObject(card, "handoff");
        const std::string jobId = GetString(handoff, "jobId");
        const std::string old = GetString(handoff, "state");
        if (jobId.empty() || (old != "running" && old != "queued")) continue;
        std::string state;
        if (const auto found = stateById.find(jobId); found != stateById.end()) state = found->second;
        std::string next = old;
        if (state == "running") next = "running";
        else if (state == "succeeded") next = GetString(card, "state") == "pending" ? "done_undecided" : "done";
        else if (state == "failed" || state == "cancelled" || state == "blocked") next = "failed";
        else if (state.empty()) next = "failed";  // the job is gone (purged)
        if (next != old) {
            handoff["state"] = next;
            if (next != "running") handoff["endedAt"] = GetCurrentTimestampStr();
            if (next != "running") {
                // The supervisor's per-card note (what it did, or why it left the card pending).
                json result = json::parse(ReadFileUtf8Wide(AdviceResultPath(jobId)), nullptr, false);
                if (result.is_object() && result.contains("cards") && result["cards"].is_array()) {
                    for (const auto& entry : result["cards"]) {
                        if (GetString(entry, "id") != GetString(card, "id")) continue;
                        handoff["outcome"] = GetString(entry, "outcome");
                        handoff["note"] = GetString(entry, "note");
                    }
                }
            }
            card["handoff"] = handoff;
            card["updatedAt"] = GetCurrentTimestampStr();
            changed = true;
        }
    }
    return changed;
}

std::string TriageManager::Handoff(const std::vector<std::string>& ids, bool allPending) {
    json cards = json::array();
    std::string engineName, modelName, language;
    int timeoutSec = 1800;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& card : store_["cards"]) {
            if (GetString(card, "state") != "pending") continue;
            const std::string state = GetString(GetObject(card, "handoff"), "state");
            if (state == "running" || state == "queued") continue;  // already with a supervisor
            const std::string id = GetString(card, "id");
            if (allPending || std::find(ids.begin(), ids.end(), id) != ids.end()) cards.push_back(card);
        }
        engineName = supervisorEngine_.empty() ? (btm_ ? btm_->DefaultEngine() : std::string("claude"))
                                               : supervisorEngine_;
        modelName = supervisorModel_;
        language = language_;
        timeoutSec = supervisorTimeoutSec_;
    }
    if (cards.empty()) return Error("no pending card to hand off (or it is already with a supervisor)").dump();

    // 091-6: the supervisor obeys the same health constraint. Approved rows from the
    // `supervisor` list are tried in rank order; a down engine is skipped. If all are down,
    // the hand-off waits instead of launching a supervisor that cannot answer.
    {
        llm::Config cfg;
        std::string cfgErr;
        if (llm::Load(llm::DefaultPath(), cfg, cfgErr) && !cfg.supervisor.empty()) {
            engineName.clear();
            modelName.clear();
            engine_health::Store health;
            std::string healthErr;
            if (engine_health::Load(engine_health::DefaultPath(), health, healthErr)) {
                for (const auto& e : llm::Usable(cfg, llm::kSupervisor)) {
                    if (engine_health::IsDown(health, e.engine, e.model)) continue;
                    engineName = e.engine;
                    modelName = e.model;
                    break;
                }
            }
            if (engineName.empty()) {
                return json{{"ok", true}, {"waiting", true},
                            {"reason", "all supervisor candidates are down"}}.dump();
            }
        }
    }

    // The worker must talk to this core, so give it this hancho-cli and data dir explicitly.
    std::wstring cliPath = L"hancho-cli.exe";
#ifdef _WIN32
    wchar_t self[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) > 0) {
        std::wstring dir = self;
        const size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) cliPath = dir.substr(0, slash + 1) + L"hancho-cli.exe";
    }
#endif
    const std::string cli = "\"" + WideToUtf8(cliPath) + "\" --data-dir \"" +
                            WideToUtf8(GetEffectiveDataDirectoryWide()) + "\"";

    const int sequence = [&] {
        std::lock_guard<std::mutex> lock(mutex_);
        const int next = static_cast<int>(GetNumber(store_, "nextHandoff", 0)) + 1;
        store_["nextHandoff"] = next;
        return next;
    }();
    const std::string jobId = "supervisor-triage-" + std::to_string(sequence);
    std::string instruction = BuildTriageHandoffInstructions(cards, cli, language);
    {
        std::vector<std::string> permissions;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            permissions = supervisorPermissions_;
        }
        auto allows = [&](const char* action) {
            return std::find(permissions.begin(), permissions.end(), action) != permissions.end();
        };
        instruction += "\nPermissions: ";
        if (allows("use_worker_permissions")) {
            instruction += "worker permissions are enabled";
        } else {
            instruction += allows("read_files") ? "read files" : "no file reads";
            instruction += allows("run_commands") ? "; run commands" : "; do not run commands";
            instruction += allows("write_files") ? "; write files" : "; do not write files";
        }
        instruction += ". Do not change models or providers; if that is needed, leave the card pending for a person.\n";
    }
    const std::wstring instructionDir = PathJoinWide(TriageDirectory(), L"instructions");
    EnsureDirectoryWide(instructionDir);
    const std::wstring instructionPath = PathJoinWide(instructionDir, Utf8ToWide(jobId) + L".md");
    WriteFileAtomicWide(instructionPath, instruction);
    const std::string launchPrompt = "Read the instructions file " + WideToUtf8(instructionPath) +
                                     " and carry them out. You run non-interactively; finish and exit.";

    const WorkerEngineRegistry* engines = btm_ ? &btm_->Engines() : nullptr;
    WorkerEngineRegistry localEngines;
    if (!engines) engines = &localEngines;
    const WorkerEngineDef* engineDef = engines->Find(engineName);
    if (!engineDef) return Error("unknown supervisor engine: " + engineName).dump();
    bool supervisorWorkerPermissions = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        supervisorWorkerPermissions =
            std::find(supervisorPermissions_.begin(), supervisorPermissions_.end(), "use_worker_permissions") !=
                supervisorPermissions_.end() ||
            std::find(supervisorPermissions_.begin(), supervisorPermissions_.end(), "run_commands") !=
                supervisorPermissions_.end() ||
            std::find(supervisorPermissions_.begin(), supervisorPermissions_.end(), "write_files") !=
                supervisorPermissions_.end();
    }
    const std::string* permissionOverride = supervisorWorkerPermissions ? nullptr : &engineDef->advicePermissionArgs;
    std::string command, streamType, commandError, adapter;
    if (!engines->BuildCommand(engineName, modelName, launchPrompt, timeoutSec, command, streamType,
                               commandError, &adapter, permissionOverride)) {
        return Error("cannot build the supervisor command for engine '" + engineName + "': " + commandError).dump();
    }

    // Run where the work is: the job's own cwd when every card shares one.
    std::string cwd;
    bool sameCwd = true;
    for (const auto& card : cards) {
        std::string jobCwd;
        TaskQueueJob snapshot;
        const std::string targetJob = CardTargetJob(card);
        if (!targetJob.empty() && tqm_.GetJobSnapshot(targetJob, snapshot)) jobCwd = snapshot.cwd;
        if (cwd.empty() && sameCwd) cwd = jobCwd;
        else if (jobCwd != cwd) sameCwd = false;
    }
    if (!sameCwd || cwd.empty()) cwd = WideToUtf8(GetEffectiveDataDirectoryWide());

    EnsureDirectoryWide(PathJoinWide(TriageDirectory(), L"results"));
    RemoveFileWide(AdviceResultPath(jobId));
    json env = {{"PC_TRIAGE_RESULT_FILE", WideToUtf8(AdviceResultPath(jobId))}};
    if (!adapter.empty()) env["HANCHO_ADAPTER"] = adapter;
    std::string summary = "Supervisor triage hand-off: " + std::to_string(cards.size()) + " card(s)";
    json job = {{"id", jobId}, {"name", "supervisor-triage"}, {"summary", summary},
                {"command", command}, {"cwd", cwd}, {"instructions_text", instruction},
                {"timeout_sec", timeoutSec}, {"max_attempts", 1}, {"hidden", true},
                {"idle", {{"output_sec", 600}, {"cpu_sec", 600}}},
                {"agent_type", engineName}, {"env", env}};
    std::string err;
    const std::string addResponse = tqm_.TaskQueueAdd("_supervisor", json::array({job}).dump(), 1, "", err);
    std::string addError;
    if (!err.empty() || !ResponseOk(addResponse, addError)) return Error(err.empty() ? addError : err).dump();

    // Mark every handed-off card so nobody mistakes "with the supervisor" for "not looked at".
    const std::string now = GetCurrentTimestampStr();
    json handedIds = json::array();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& card : store_["cards"]) {
            const std::string id = GetString(card, "id");
            bool selected = false;
            for (const auto& c : cards) if (GetString(c, "id") == id) { selected = true; break; }
            if (!selected) continue;
            card["handoff"] = {{"jobId", jobId}, {"at", now}, {"state", "queued"}, {"engine", engineName},
                               {"requestedBy", "human"}};
            card["updatedAt"] = now;
            handedIds.push_back(id);
        }
        SaveLocked();
    }
    for (const auto& card : cards) {
        const std::string targetJob = CardTargetJob(card);
        TaskQueueJob snapshot;
        if (targetJob.empty() || !tqm_.GetJobSnapshot(targetJob, snapshot)) continue;
        const std::string line = "[triage] handed to supervisor job " + jobId;
        std::string noteError;
        tqm_.TaskQueueUpdate(targetJob, json{{"notes", snapshot.notes.empty() ? line : snapshot.notes + "\n" + line}}.dump(),
                             TaskQueueCaller::External, noteError);
    }
    return json{{"ok", true}, {"jobId", jobId}, {"cards", handedIds}}.dump();
}

} // namespace pc
