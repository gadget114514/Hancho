#pragma once

#include "process_manager.h"
#include "parse_util.h"
#include "engine_health.h"
#include "task_store.h"
#include "direction_store.h"
#include "nlohmann/json.hpp"
#include <string>
#include <vector>
#include <deque>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <functional>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <time.h>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace pc {

// ---------------------------------------------------------------------------
// TaskQueue state machine
// ---------------------------------------------------------------------------

enum class TaskQueueState {
    Pending = 0,
    Running = 1,
    Succeeded = 2,
    Failed = 3,
    Blocked = 4,
    Cancelled = 5,
    Closed = 6,
    TakenOver = 7,
    WaitingForPermit = 8, // 091-7: stopped until the user approves an auto-requested permit
    WaitingForUser = 9,   // permit approve failed (tool error): a human must approve or answer
};

std::string TaskQueueStateToString(TaskQueueState state);
TaskQueueState TaskQueueStateFromString(const std::string& s);

struct TaskQueueCounts {
    int running = 0;
    int waiting = 0;   // Ready to run (state == "pending", dependencies satisfied)
    int pending = 0;   // Waiting for dependencies (state == "pending", dependencies not satisfied)
    int neverRunnablePending = 0; // Pending, but a dependency can never be satisfied
    int blocked = 0;
    int succeeded = 0;
    int failed = 0;
    int cancelled = 0;
    int closed = 0;
    int takenOver = 0;
    int waitingForPermit = 0; // 091-7
    int total = 0;
    int64_t minRemainingSec = -1;
    int64_t sumRemainingSec = -1;
};

// ---------------------------------------------------------------------------
// TaskQueue data model
// ---------------------------------------------------------------------------

struct TaskQueueInstructions {
    std::string source;
    int rev = 1;
    std::string sha256;
    std::string text;
    std::string capturedAt;
};

struct TaskQueueIdle {
    int outputSec = 0;
    int cpuSec = 0;
    int firstEventSec = 0;
    bool explicitZero = false;
};

// Returns an error message when success names a contentFile but no contentRegex and did not opt
// into file-only judgement (contentFileOnly). Empty when the spec is acceptable.
inline std::string ContentFileSuccessError(const std::string& contentFile,
                                           const std::string& contentRegex,
                                           bool contentFileOnly) {
    if (contentFile.empty() || !contentRegex.empty() || contentFileOnly) return std::string();
    return "success.content_file requires success.content_regex "
           "(or set success.content_file_only to true to judge by the file alone)";
}

struct TaskQueueSuccess {
    int exitCode = 0;
    std::vector<std::string> filesNewer;
    std::string outputRegex;
    // JUnit or NUnit XML written by the job (relative to cwd). It must be newer than the
    // attempt start, contain at least one test case, and have no failed ones.
    std::string testReport;
    // Optional content check on one produced file (usually a report). The file must exist and
    // be newer than the attempt start, be at least minBytes bytes, and match contentRegex.
    // A worker that only wrote headings and stopped therefore fails even though the mtime moved.
    // contentRegex is required with contentFile unless contentFileOnly is set (see
    // ContentFileSuccessError).
    std::string contentFile;
    long long minBytes = 0;
    std::string contentRegex;
    bool contentFileOnly = false;
    // When true, the LLM engine's own terminal result must be a success. An engine that
    // reports an error (e.g. an auth/API failure in its JSON stream) fails the job even if
    // the process still exited 0.
    bool engineResult = false;
};

// Result of reading a test report (JUnit <testcase>, NUnit 2/3 <test-case>).
struct TestReportSummary {
    int total = 0;
    int failed = 0;
    int skipped = 0;
    std::vector<std::string> failedNames; // first few failed test names
};
// Pure parser, exposed for tests. False when the text has no recognizable test cases.
bool ParseTestReport(const std::string& xml, TestReportSummary& out);

struct TaskQueueDependency {
    std::string id;
    // "success" (default; public name checkPassed), "checkFailed" or "done" (either).
    std::string on;
};

// Public start conditions: checkPassed, checkFailed, done. Hancho only knows whether the job's
// success checks (exit code, files, report status, ...) passed, not whether the work is right, so the
// names say "check". "success" is the older name of checkPassed and stays the stored form, because
// saved queues and existing readers use it. Returns "" for an unknown condition.
inline std::string NormalizeDependencyOn(const std::string& on) {
    if (on.empty() || on == "success" || on == "checkPassed") return "success";
    if (on == "checkFailed" || on == "done") return on;
    return "";
}

// Whether a dependency in this state lets its dependent start. A taken-over job is not covered:
// its recorded result decides (TaskQueueManager::IsDepSatisfied).
inline bool DependencyStateSatisfies(const std::string& depState, const std::string& on) {
    if (on == "done") {
        return depState == "succeeded" || depState == "failed" || depState == "cancelled" ||
               depState == "closed";
    }
    if (on == "checkFailed") return depState == "failed";
    return depState == "succeeded";
}

// Declared resources (doc/obsoleted/resource-locks.md). "@name" is a named lock; anything else is a
// path or glob, resolved against the job's cwd when relative. Jobs whose resources conflict
// (write/write or write/read) never run at the same time.
struct TaskQueueResources {
    std::vector<std::string> write;
    std::vector<std::string> read;
    bool empty() const { return write.empty() && read.empty(); }
};

// Resource helpers, exposed for tests.
// A named lock may contain {cwd} (the job's cwd) or {root} (the git top level above cwd,
// found by walking up to a .git dir or file; cwd itself when there is none, or for a
// remote host). "@editor:{root}" is then one lock per checkout or worktree.
std::string NormalizeResource(const std::string& resource, const std::string& cwd);
std::string NormalizeResource(const std::string& resource, const std::string& cwd,
                              const std::string& host);
bool ResourcesOverlap(const std::string& a, const std::string& b); // both normalized
// Setting resource_resolve_links (off by default). When on, FindResourceConflict and the resource
// waits compare the real path behind a junction or symlink in addition to the path as written, so
// two names of one folder conflict. Jobs keep their cwd and paths; remote hosts are not resolved.
void SetResourceLinkResolution(bool enabled);
bool ResourceLinkResolutionEnabled();
bool FindResourceConflict(const TaskQueueResources& a, const std::string& cwdA,
                          const TaskQueueResources& b, const std::string& cwdB,
                          std::string& outResource);
// Same, but a resource on hostA never conflicts with the same path on hostB
// (doc/obsoleted/design-v3.md 2.5: locks are per host).
bool FindResourceConflict(const TaskQueueResources& a, const std::string& cwdA,
                          const std::string& hostA,
                          const TaskQueueResources& b, const std::string& cwdB,
                          const std::string& hostB,
                          std::string& outResource);

// ---------------------------------------------------------------------------
// Failure diagnostics (doc/obsoleted/design-v3.md 4.2-4.4)
//
// One record per attempt. The classifier is an ordered rule chain evaluated from
// the top: the first matching rule wins, so the same input always yields the same
// record. Every record carries evidence that points back at an original normalized
// event (events + seq) or an attempt log line (log + line).
// ---------------------------------------------------------------------------

struct TaskQueueFailureEvidence {
    std::string events; // normalized .events.jsonl the seq belongs to
    uint64_t seq = 0;
    std::string log;    // attempt log file
    int line = 0;       // 1-based line in that log
    // 091-7: a denied tool call records what was denied (read: filePath, bash: command).
    std::string tool;
    std::string target;
    std::string engine;
    bool IsEvent() const { return !events.empty(); }
    bool IsLog() const { return !log.empty(); }
};

struct TaskQueueFailureActivity {
    std::string activity; // read, edit, search, command, web, subagent, plan, tool
    std::string target;
    int64_t sinceSec = -1;
    bool Present() const { return !activity.empty() || !target.empty(); }
};

// An LLM guess is advisory only (doc/obsoleted/design-v3.md 4.4). It is kept apart from the
// deterministic fields and is never consulted by DecideTaskQueueRetry.
struct TaskQueueFailureLlmGuess {
    std::string failureClass;
    std::string confidence; // always "low"
    std::string summary;
    std::string suggestedAction;
    std::string rationale;
    std::string source; // "escalate"
    bool Present() const { return !failureClass.empty(); }
};

struct TaskQueueFailureLikelyCause {
    std::string id;
    std::string why;
};

struct TaskQueueFailureNextStep {
    std::string action;
    nlohmann::json change = nullptr;
    bool needsApproval = false;
    std::string question;
};

struct TaskQueueFailureDiagnostic {
    std::string failureClass; // one of the 4.2 classes, "unknown" when nothing matched
    std::string confidence;   // high / medium / low
    std::string summary;
    nlohmann::json detail = nlohmann::json::object();
    std::vector<TaskQueueFailureEvidence> evidence;
    TaskQueueFailureActivity lastActivity;
    std::string suggestedAction; // retry / retry_after / raise_timeout / fix_spec / escalate / human / retry_with_change
    std::string retryAt;         // ISO 8601 local time, empty when not applicable
    TaskQueueFailureLlmGuess llmGuess; // reference only; empty unless an escalate answered
    std::vector<TaskQueueFailureLikelyCause> likelyCauses;
    std::vector<TaskQueueFailureNextStep> nextSteps;
    std::string supervisorNote;
    bool Empty() const { return failureClass.empty(); }
};

// One rule from <data-dir>/failure-rules.json (doc/obsoleted/design-v3.md 4.4). Rules are evaluated
// in file order before the built-in chain, so an external rule can add a class or take
// precedence over a built-in one with the same class. Every condition in `when` must hold.
struct TaskQueueFailureRule {
    std::string failureClass;
    std::string confidence = "high";
    std::string summary;
    std::string suggestedAction;
    nlohmann::json detail = nlohmann::json::object();
    std::vector<int> exitCodes;
    std::vector<std::string> jobNames;   // case-insensitive exact match
    std::vector<std::string> taskqueues; // case-insensitive exact match
    std::vector<std::string> endKinds;
    std::string logRegex;   // last matching log line becomes the evidence
    std::string eventRegex; // matched against normalized event data (or its message)
    std::string eventKind;  // restrict eventRegex (or use alone) to this kind
    bool launchFailedSet = false;
    bool launchFailed = false;
    bool cancelledSet = false;
    bool cancelled = false;
    bool interruptedSet = false;
    bool interrupted = false;
    bool HasConditions() const {
        return !exitCodes.empty() || !jobNames.empty() || !taskqueues.empty() ||
               !endKinds.empty() || !logRegex.empty() || !eventRegex.empty() ||
               !eventKind.empty() || launchFailedSet || cancelledSet || interruptedSet;
    }
};

// Everything the classifier may consult. Keeping the inputs explicit makes the rules
// deterministic and lets tests reproduce a diagnostic without running a process.
struct TaskQueueFailureInput {
    std::string jobId;
    std::string jobName;
    std::string taskqueue;
    int attempt = 1;
    int maxAttempts = 1;
    bool launchFailed = false; // the process could not be started
    bool interrupted = false;  // Hancho restarted while the attempt was running
    bool cancelled = false;    // a caller stopped the job
    std::string endKind;       // completed, failed, timed_out, idle_timed_out, killed
    int exitCode = 0;
    int expectedExitCode = 0;
    bool success = false;      // EvaluateSuccess result
    std::string checkDetail;   // EvaluateSuccess detail
    std::string reportStatus;  // Status: line of success.contentFile (DONE / BLOCKED / FAILED)
    bool filesNewerConfigured = false;
    bool outputRegexConfigured = false;
    int timeoutSec = 0;
    int idleOutputSec = 0;
    int idleCpuSec = 0;
    int idleFirstEventSec = 0;
    int64_t elapsedSec = 0;
    // True when the job runs an LLM worker (role agent/consult). A plain build or test job that
    // times out with no worker events is a plain timeout, not a startup_hang.
    bool llmWorker = true;
    std::string blockedBy;     // dependency job id or resource holder
    std::string blockKind;     // "dependency" or "resource" ("" for an attempt failure)
    std::string blockedResource;
    std::string lastActivity;  // activity from the process snapshot when there are no events
    std::string lastActivityTarget;
    int64_t lastActivitySinceSec = -1;
    std::string eventsFile;    // normalized proc events file
    std::vector<nlohmann::json> events;
    std::string logFile;       // attempt log file
    std::string logText;       // tail of the attempt log
    int logFirstLine = 1;      // 1-based number of logText's first line
    int logLastLine = 0;       // 1-based number of the log's last line
    std::string fallbackEventsFile; // task queue events file used when no log/event exists
    uint64_t fallbackEventSeq = 0;
    int64_t nowEpochSec = 0;   // clocks are an input too, so tests stay deterministic
    // Rules loaded from <data-dir>/failure-rules.json. Kept as an explicit input so the
    // classifier itself stays pure and deterministic.
    std::vector<TaskQueueFailureRule> externalRules;
    // Optional answer already returned by an escalate node. It is applied only when the
    // deterministic rules leave the failure undecided and is stored as advisory only.
    std::string llmGuessJson;
    // Context for startup_hang and likelyCauses mechanical diagnosis (090-1)
    std::string command;
    std::string engine;
    std::string model;
    std::string client;
    std::string stderrText;
    double cpuSec = -1.0;
    nlohmann::json processTree = nullptr;
    // 091-6 quota diagnosis context (filled from the shared engine-health registry).
    bool recentSuccess = false;
    bool otherZeroEventFailure = false;
    bool engineDown = false;
};

// 091-7: pure decision helper for a permission denial. `resume` means continue the same
// engine session; `wait` means auto-request a permit and hold the job in waitingForPermit.
struct PermissionHoldPlan {
    bool resume = false;
    bool wait = false;
    std::string kind;
    std::string target;
    std::string engine;
    std::string scope;
    std::string permitId;
};
PermissionHoldPlan PlanPermissionHandling(const TaskQueueFailureDiagnostic& diagnostic,
                                          const std::string& sessionId, int resumeCount,
                                          int resumeLimit, const std::string& taskqueue,
                                          const std::string& onPermissionDenied);

// <data-dir>/failure-rules.json. A missing or malformed file yields no rules.
std::string TaskQueueFailureRulesPath();
std::vector<TaskQueueFailureRule> LoadTaskQueueFailureRules(const std::string& path);

// Deterministic, ordered rules. Returns a record with suggestedAction and evidence filled in.
TaskQueueFailureDiagnostic ClassifyTaskQueueFailure(const TaskQueueFailureInput& input);
// The JSON shape stored on an attempt and attached to job events (doc/obsoleted/design-v3.md 4.3).
std::string TaskQueueFailureDiagnosticToJson(const TaskQueueFailureDiagnostic& diagnostic);

// True when the deterministic rules left the failure undecided (unknown / low confidence).
bool TaskQueueFailureNeedsLlmGuess(const TaskQueueFailureDiagnostic& diagnostic);
// Builds the evidence-only packet handed to an existing `escalate` node. Returns "" when
// the deterministic rules already decided. The packet never includes instructions, env,
// command text or anything else the LLM should not see (doc/obsoleted/design-v3.md 4.4).
std::string BuildTaskQueueFailureEscalationPacket(const TaskQueueFailureInput& input,
                                                  const TaskQueueFailureDiagnostic& diagnostic);
// Stores an escalate answer in the advisory `llmGuess` field with confidence "low".
// It never changes failureClass, confidence, suggestedAction or retryAt. Invalid or
// inapplicable answers leave the diagnostic untouched and return false.
bool ApplyTaskQueueFailureLlmGuess(TaskQueueFailureDiagnostic& diagnostic,
                                   const std::string& answerJson, std::string* outError = nullptr);

struct TaskQueueAttempt {
    int n = 1;
    int processId = 0;
    // Set for a job dispatched to a remote host. processId is then unused and
    // remoteProcessId is the process id on that host.
    std::string remoteHost;
    int remoteProcessId = 0;
    // Remote job tracking (doc/obsoleted/design-v3.md 2.5, 056-1).
    std::string remoteJobId;
    int remoteAttempt = 0;
    std::string start;
    std::string end;
    std::string reason;
    int exitCode = -1;
    int instructionsRev = 1;
    std::string logFile;
    std::string lastLinesFile;
    std::string checkDetail;
    // Populated on success when the job declares success.testReport (093-1).
    TestReportSummary testReportSummary;
    // Memory ids handed to this attempt (memory_brief). Empty when injection is off.
    std::vector<std::string> memoryRefs;
    // Per-tool call counts parsed from the worker's stream events (populated on completion).
    std::map<std::string, int> toolCounts;
    // Per-command results for a batch job (empty for non-batch jobs).
    std::vector<BatchCommandResult> batchResults;
    // Per-attempt diagnosis (doc/obsoleted/design-v3.md 4.3). Empty for a succeeded attempt.
    TaskQueueFailureDiagnostic failure;
    // Resource lock wait/hold durations (doc/20261204-hancho-11-design.md 3.5).
    int64_t lockWaitMs = 0;
    int64_t lockHeldMs = 0;
    // Transient (not persisted): launch tick clock used to compute lockHeldMs.
    int64_t startTickMs = 0;
    // Transient (not persisted): launch wall clock used by filesNewer checks.
    uint64_t startFiletime = 0;
    // Transient (not persisted): seq of the jobStarted event, used as launch_error evidence.
    uint64_t startEventSeq = 0;
    // Transient (not persisted): last time a remote host was polled.
    uint64_t lastRemotePollMs = 0;
    // Transient (not persisted): set to true when loaded on restart while running,
    // indicating reconnect is pending.
    bool needsRemoteReconnect = false;
};

// An attempt that ends with one of exitCodes means "nothing ran, try again later" (75 =
// EX_TEMPFAIL, e.g. ww-run refusing an overlapping card): the job goes back to pending and
// starts again after delaySec, without using up maxAttempts. After limit deferrals (0 = no
// limit) the exit code counts as an ordinary failure.
struct TaskQueueDefer {
    std::vector<int> exitCodes{75};
    int delaySec = 60;
    int limit = 60;
};

// Retry policy by failure class (doc/obsoleted/design-v3.md 4.5). When the job omits "retry",
// configured stays false and every failure retries up to maxAttempts (legacy behaviour).
// With "retry", "never" wins over "on"; an empty "on" allows every class that is not in
// "never". rate_limited waits for the reset like TaskQueueDefer and does not use up
// maxAttempts while waitForRateLimit is on.
struct TaskQueueRetry {
    bool configured = false;
    std::vector<std::string> on;
    std::vector<std::string> never;
    bool waitForRateLimit = true;
};

enum class TaskQueueRetryAction {
    Retry,            // start the next attempt after retryDelaySec
    WaitForRateLimit, // back to pending until the rate-limit reset, without using an attempt
    GiveUp,           // the job is failed
};

struct TaskQueueRetryDecision {
    TaskQueueRetryAction action = TaskQueueRetryAction::GiveUp;
    bool consumesAttempt = true;
};

// Memory injection (doc/obsoleted/design-v3.md 3.9). Off unless inject is true.
struct TaskQueueMemory {
    bool inject = false;
    int budgetChars = 1500;
    std::vector<std::string> scopes;
    bool includeAgentNotes = true;
    bool empty() const { return !inject; }
};

struct TaskQueueBtRef {
    std::string id;
    std::string node;
    int run = 0;
};

// Who added a job, so jobs from several agent sessions can be told apart.
// Filled by hancho-cli (MCP server or CLI) from its environment and the MCP clientInfo.
struct TaskQueueOrigin {
    std::string label;        // free text from the caller (taskqueue_add originLabel)
    std::string client;       // MCP clientInfo "name version", "hancho-cli-cli" or "gui"
    std::string session;      // agent session id (e.g. CLAUDE_CODE_SESSION_ID)
    std::string hostSession;  // host app session id (e.g. CLAUDE_CODE_HOST_SESSION_ID)
    std::string cwd;          // working folder of the caller
    int64_t pid = 0;          // agent process that started hancho-cli
    bool empty() const {
        return label.empty() && client.empty() && session.empty() && hostSession.empty() && cwd.empty() && pid == 0;
    }
};

enum TaskQueueCaller {
    Gui = 0,
    External = 1,
};

// Minimal state of an execution outside a task queue (doc/obsoleted/design-v3.md §7, card 072-1).
struct PlainRunState {
    std::string jobId;
    int attempt = 1;
    std::string taskqueue = "plain";
    std::string name;
    std::string summary;
    std::string command;
    std::string cwd;
    std::string start;
    std::string end;
    int exitCode = -1;
    std::string reason;
    int processId = 0;
    std::string logFile;
    std::string lastLinesFile;
    std::string checkDetail;
};

// Generates a unique jobId for a standalone run (e.g. "j_plain_<name>_<pid>_<seq>").
inline std::string IssuePlainJobId(int processId = 0, const std::string& name = "") {
    static std::atomic<uint64_t> s_plainSeq{1};
    uint64_t seq = s_plainSeq.fetch_add(1);
    std::string base = "j_plain_";
    if (!name.empty() && name != "plain") {
        base += SanitizeFileNameComponent(name) + "_";
    }
    if (processId > 0) {
        base += std::to_string(processId) + "_";
    }
    base += std::to_string(seq);
    return base;
}

// Persists a plain run's state directly into logs/taskqueues/<taskqueue>.json without
// requiring an active TaskQueueManager instance.
inline bool SavePlainRunStateDirect(const PlainRunState& state, std::string& outError) {
    outError.clear();
    std::string qName = state.taskqueue.empty() ? "plain" : state.taskqueue;
    std::wstring tqDir = PathJoinWide(GetLogsDirectoryWide(), L"taskqueues");
    EnsureDirectoryWide(tqDir);
    std::wstring filePath = PathJoinWide(tqDir, Utf8ToWide(SanitizeFileNameComponent(qName)) + L".json");

    nlohmann::json root;
    std::string existing = ReadFileUtf8Wide(filePath);
    if (!existing.empty()) {
        root = nlohmann::json::parse(existing, nullptr, false);
    }
    if (root.is_discarded() || !root.is_object()) {
        root = nlohmann::json::object();
        root["name"] = qName;
        root["concurrency"] = 0;
        root["paused"] = false;
        root["version"] = 1;
        root["notify_file"] = "";
        root["max_timeout_sec"] = 0;
        root["default_max_attempts"] = 1;
        root["jobs"] = nlohmann::json::array();
    }

    std::string jobId = state.jobId;
    if (jobId.empty()) {
        jobId = IssuePlainJobId(state.processId, state.name);
    }

    std::string startTs = !state.start.empty() ? state.start : GetCurrentTimestampStr();
    std::string endTs = !state.end.empty() ? state.end : GetCurrentTimestampStr();
    bool ok = (state.exitCode == 0);

    nlohmann::json attObj;
    attObj["n"] = state.attempt <= 0 ? 1 : state.attempt;
    attObj["process_id"] = state.processId;
    attObj["start"] = startTs;
    attObj["end"] = endTs;
    attObj["reason"] = !state.reason.empty() ? state.reason : (ok ? "ok" : "failed");
    attObj["exit_code"] = state.exitCode;
    attObj["instructions_rev"] = 1;
    if (!state.logFile.empty()) attObj["log_file"] = state.logFile;
    attObj["last_lines_file"] = state.lastLinesFile;
    attObj["check_detail"] = state.checkDetail;

    if (!root.contains("jobs") || !root["jobs"].is_array()) {
        root["jobs"] = nlohmann::json::array();
    }
    bool found = false;
    for (auto& j : root["jobs"]) {
        if (j.is_object() && j.value("id", "") == jobId) {
            found = true;
            j["state"] = ok ? "succeeded" : "failed";
            j["updated_at"] = endTs;
            if (!state.command.empty()) j["command"] = state.command;
            if (!state.cwd.empty()) j["cwd"] = state.cwd;
            if (!state.summary.empty()) j["summary"] = state.summary;
            if (!j.contains("attempts") || !j["attempts"].is_array()) {
                j["attempts"] = nlohmann::json::array();
            }
            j["attempts"].push_back(attObj);
            break;
        }
    }
    if (!found) {
        nlohmann::json jobObj;
        jobObj["id"] = jobId;
        jobObj["taskqueue"] = qName;
        jobObj["name"] = !state.name.empty() ? state.name : "plain";
        jobObj["summary"] = state.summary;
        jobObj["instructions"] = {{"source", ""}, {"rev", 1}, {"sha256", ""}, {"text", ""}, {"captured_at", ""}};
        jobObj["command"] = state.command;
        jobObj["cwd"] = state.cwd;
        jobObj["host"] = "";
        jobObj["env"] = nlohmann::json::object();
        jobObj["depends_on"] = nlohmann::json::array();
        jobObj["timeout_sec"] = 0;
        jobObj["estimate_sec"] = 0;
        jobObj["idle"] = {{"output_sec", 0}, {"cpu_sec", 0}, {"first_event_sec", 0}};
        jobObj["max_attempts"] = 1;
        jobObj["retry_delay_sec"] = 0;
        jobObj["defer"] = {{"exit_codes", nlohmann::json::array()}, {"delay_sec", 60}, {"limit", 60}};
        jobObj["success"] = {{"exit_code", 0}, {"files_newer", nlohmann::json::array()}, {"output_regex", ""}, {"test_report", ""}};
        jobObj["kill_exclude"] = nlohmann::json::array();
        jobObj["resources"] = {{"write", nlohmann::json::array()}, {"read", nlohmann::json::array()}};
        jobObj["memory"] = {{"inject", false}, {"budget_chars", 1500}, {"scopes", nlohmann::json::array()}, {"include_agent_notes", true}};
        jobObj["priority"] = 0;
        jobObj["state"] = ok ? "succeeded" : "failed";
        jobObj["blocked_by"] = nullptr;
        jobObj["created_at"] = startTs;
        jobObj["updated_at"] = endTs;
        jobObj["notes"] = "";
        jobObj["attempts"] = nlohmann::json::array({attObj});
        root["jobs"].push_back(std::move(jobObj));
    }

    int version = root.value("version", 0) + 1;
    root["version"] = version;

    std::string text = root.dump(2) + "\r\n";
    WriteFileAtomicWide(filePath, text);

    if (!state.logFile.empty()) {
        std::wstring dstLog = PathJoinWide(GetLogsDirectoryWide(), L"taskqueue");
        EnsureDirectoryWide(dstLog);
        dstLog = PathJoinWide(dstLog, Utf8ToWide(SanitizeFileNameComponent(jobId)) + L"." +
                                      std::to_wstring(attObj["n"].get<int>()) + L".log");
        std::error_code ec;
        if (!std::filesystem::exists(std::filesystem::path(dstLog), ec) &&
            std::filesystem::exists(std::filesystem::path(Utf8ToWide(state.logFile)), ec)) {
            std::filesystem::copy_file(std::filesystem::path(Utf8ToWide(state.logFile)),
                                       std::filesystem::path(dstLog),
                                       std::filesystem::copy_options::overwrite_existing, ec);
        }
    }
    return true;
}

// Decision record written when a supervisor takes a job over (doc/obsoleted/HanchoExpectations.md 7.5 D2).
// `reason` is why the job was taken over; `completionReason` is the reason given to taskqueue_complete.
struct TaskQueueTakeoverInfo {
    bool present = false;
    std::string by;
    std::string reason;
    std::string at;
    std::string completedAt;
    std::string report;
    std::string result;
    std::string completionReason;
};

// 091-7: a job declares the permissions it needs before it is run.
struct TaskQueueNeed {
    std::string kind;
    std::string target;
};

// 2026-12-23: a job switched off a down engine remembers where it came from so an
// unstarted pending job can return to the original engine/model once it recovers.
struct TaskQueueEngineSwitchState {
    bool active = false;
    std::string fromEngine;
    std::string fromModel;
    std::string toEngine;
    std::string toModel;
    int attemptsAtSwitch = 0;
};

struct TaskQueueJob {
    std::string id;
    std::string taskqueue;
    // Stall check (bt_stall.h). Set by ProcessSchedulerTick when a ready job is held back, cleared
    // on every tick and when the job starts. Not saved: a restart recomputes them on the next tick.
    std::string stallCause;     // why it did not start, in words ("" = not held back)
    std::string stallWaitsFor;  // the job it waits for (a running holder or an earlier waiter)
    int num = 0; // transient numeric id (process correlation)
    std::string name;
    std::string summary;
    // Card 106-5: summaryLang is the language of summary while it is not English yet, and "en" once
    // an English translation has replaced it. summarySource / summarySourceLang keep the original
    // text after that. All empty for a summary that was English from the start.
    std::string summaryLang;
    std::string summarySourceLang;
    std::string summarySource;
    TaskQueueInstructions instructions;
    std::string command;
    std::vector<BatchCommandSpec> batch;
    int maxConcurrency = 4;
    bool failFast = false;
    std::string cwd;
    // Optional remote host name from <data-dir>/hosts.json. Empty runs locally.
    std::string host;
    std::map<std::string, std::string> env;
    // Usage attribution (hancho.usage.day/1 role / cardId). role: "agent", "consult", or "" (unknown).
    // cardId: the card the job belongs to, or "". Set by the BT runner or by taskqueue add (card_id).
    std::string role;
    std::string cardId;
    std::vector<TaskQueueDependency> dependsOn;
    int timeoutSec = 0;
    int estimateSec = 0;  // optional expected duration, used for ETA display (0 = use timeoutSec)
    TaskQueueIdle idle;
    int maxAttempts = 2;
    int retryDelaySec = 0;
    TaskQueueRetry retry;
    TaskQueueDefer defer;
    TaskQueueMemory memory;
    TaskQueueSuccess success;
    // Optional list of tool names (case-insensitive, e.g. ["bash"]) that must be called at least
    // once during an attempt for the job to succeed.
    std::vector<std::string> requiredTools;
    std::vector<std::string> killExclude;
    TaskQueueResources resources;
    int priority = 0;
    // Internal jobs (for example triage advice, or Chat jobs with hidden_jobs) stay in the queue but are hidden from lists.
    bool hidden = false;
    // User pause. A paused pending job is not scheduled; a paused running job has
    // its process tree suspended and its timeout/idle clocks frozen.
    bool paused = false;
    // Armed by `hancho-cli power suspend --after-job <id>` or a job's suspendWhenDone.
    // The core suspends after this job finishes and all other work becomes idle.
    bool suspendWhenDone = false;
    int suspendDelaySec = 0;       // 0 = default grace period
    bool suspendHibernate = false; // false = sleep
    // Armed by `hancho-cli power shutdown --after-job <id>` or a job's shutdownWhenDone.
    // A shutdown request wins over a suspend request when both are armed.
    bool shutdownWhenDone = false;
    int shutdownDelaySec = 0;      // 0 = default grace period
    std::string state;
    TaskQueueTakeoverInfo takeover;
    std::vector<TaskQueueAttempt> attempts;
    std::string blockedBy;
    // Set only while state is "closed" because a dependency ended the other way (for example
    // on "checkFailed" and its checks passed): the id of that dependency. Not a failure, and undone when
    // the dependency's outcome changes.
    std::string skippedBy;
    std::string createdAt;
    std::string updatedAt;
    std::string notes;
    bool engineSwitch = true;       // false keeps a job on its down engine (091-6)
    TaskQueueEngineSwitchState engineSwitchState; // original engine/model while switched
    std::string holdReason;         // "engine down: ..." shown while the job is held
    int64_t retryAtMs = 0;
    bool engineWaitRetry = false;   // retryAtMs came from engineWaiting; cleared on recovery
    // 091-7 worker permissions.
    std::vector<TaskQueueNeed> needs;
    std::string onPermissionDenied; // "fail" stops immediately instead of waitingForPermit
    std::vector<std::string> waitPermits; // permit ids auto-requested on a denial
    std::string resumeSession;      // opencode/claude session to continue after a denial
    int permissionResumeCount = 0;
    int permissionResumeLimit = 2;
    TaskQueueBtRef bt;
    TaskQueueOrigin origin;
    std::string callerId; // Optional caller tag (e.g. swarm worker name)
    int64_t resourceWaitStartMs = 0; // Transient: tick ms when ready job started waiting for a resource lock
    // Task lineage (doc/task-lineage-plan.md). A job added to redo a failed job names it in
    // `supersedes`; every job of one lineage shares `taskId` (the first job's id). The redone
    // job records the job that took over in `supersededBy`. Empty taskId = the job is its own task.
    std::string supersedes;
    std::string taskId;
    std::string directionId;
    std::string supersededBy;
    // Why this job redoes `supersedes` (JSON `supersede_reason`, at most 2000 bytes). Kept on the
    // job that took over, so the reason stays readable after the session that wrote it is gone.
    std::string supersedeReason;
    // Monotonic revision number assigned on creation and on every change (card 102-2).
    uint64_t rev = 0;
    // Transient serialized JSON cache (not persisted), invalidated when the job changes.
    mutable std::string cachedJsonFull_;
    mutable std::string cachedJsonNoInstr_;
};

// Fills the classifier input's job-derived fields (timeouts, llmWorker, engine/model, ...) from a
// job and one of its attempts. Exposed so tests can check what the classifier is given.
void FillFailureInputBase(TaskQueueFailureInput& in, const TaskQueueJob& job,
                          const TaskQueueAttempt& attempt);

// ---------------------------------------------------------------------------
// One-shot CI runs (doc/obsoleted/design-v3.md 2.3)
//
// `hancho-cli run --file queue.json --exit-on-drain --report junit.xml` waits until the
// queue has no pending/running jobs, then maps the final states to one exit code and a
// JUnit report. These helpers are pure so the mapping can be tested without a server.
// ---------------------------------------------------------------------------

struct TaskQueueRunJob {
    std::string id;
    std::string name;
    std::string summary;
    std::string state; // succeeded, failed, cancelled, blocked, pending, running
    std::string reason; // last attempt reason (failed, timed_out, interrupted, ...)
    int exitCode = -1;
    int attempt = 0;
    std::string failureClass;
    std::string failureSummary;
    std::string blockedBy;
    std::string skippedBy;
    bool interrupted = false;
    std::string supersededBy;
    std::string directionId;
    std::string logFile;
    std::string lastLinesFile;
    std::string startTime;
    std::string endTime;
    std::string outputTail;

    bool Unfinished() const {
        return state.empty() || state == "pending" || state == "running" ||
               state == "waitingForPermit" || state == "waitingForUser";
    }
    bool Cancelled() const {
        return state == "cancelled" || (interrupted && state != "failed" && state != "succeeded");
    }
    bool Failed() const { return state == "failed" || state == "blocked"; }
    bool ConditionSkipped() const { return state == "closed" && !skippedBy.empty(); }
};

inline bool TaskQueueRunDrained(const std::vector<TaskQueueRunJob>& jobs) {
    for (const auto& job : jobs) {
        if (job.Unfinished()) return false;
    }
    return true;
}

inline std::vector<TaskQueueRunJob> TaskQueueRunCountedJobs(const std::vector<TaskQueueRunJob>& jobs,
                                                            bool countSuperseded = false) {
    if (countSuperseded) return jobs;
    std::vector<TaskQueueRunJob> out;
    out.reserve(jobs.size());
    for (const auto& job : jobs) {
        if (job.supersededBy.empty()) out.push_back(job);
    }
    return out;
}

// 0 = every job succeeded (an empty queue counts as success)
// 1 = at least one job failed or was blocked
// 2 = a job was cancelled, or an interrupted attempt left it unfinished
// By default, superseded jobs (those with non-empty supersededBy) are excluded so
// only the latest job of each lineage determines the outcome.
inline int TaskQueueRunExitCode(const std::vector<TaskQueueRunJob>& jobs,
                                bool countSuperseded = false) {
    bool failure = false;
    for (const auto& job : jobs) {
        if (!countSuperseded && !job.supersededBy.empty()) continue;
        if (job.Cancelled()) return 2;
        if (job.Failed() || job.Unfinished()) failure = true;
    }
    return failure ? 1 : 0;
}

inline std::string TaskQueueRunXmlEscape(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default: out += c; break;
        }
    }
    return out;
}

inline std::string TaskQueueRunXmlSanitize(const std::string& text) {
    std::string filtered;
    filtered.reserve(text.size());
    for (unsigned char c : text) {
        if (c >= 0x20 || c == '\t' || c == '\n' || c == '\r') {
            filtered += static_cast<char>(c);
        }
    }
    return TaskQueueRunXmlEscape(filtered);
}

inline std::string TaskQueueRunFailureMessage(const TaskQueueRunJob& job) {
    std::ostringstream oss;
    if (job.ConditionSkipped()) {
        oss << "skipped: dependency condition not met by " << job.skippedBy;
    } else if (job.state == "blocked") {
        oss << "blocked";
        if (!job.blockedBy.empty()) oss << " by " << job.blockedBy;
    } else {
        oss << (job.state.empty() ? "unfinished" : job.state);
        if (!job.reason.empty()) oss << ": reason=" << job.reason;
    }
    if (job.exitCode != -1) oss << " exitCode=" << job.exitCode;
    if (!job.failureClass.empty()) oss << " class=" << job.failureClass;
    if (!job.failureSummary.empty()) oss << ": " << job.failureSummary;
    return oss.str();
}

// Minimal JUnit XML: one testcase per job (excluding superseded jobs unless countSuperseded).
// Failed/blocked jobs get <failure message>, cancelled or unfinished jobs get <skipped message>.
// Everything is escaped. When includeOutput is true, non-empty outputTail is written to <system-out>.
// When btOutcome is non-null, one additional testcase is appended for the behavior tree result.
inline std::string TaskQueueRunJUnitXml(const std::string& suiteName,
                                        const std::vector<TaskQueueRunJob>& jobs,
                                        bool countSuperseded = false,
                                        bool includeOutput = false,
                                        const TaskQueueRunJob* btOutcome = nullptr) {
    std::vector<TaskQueueRunJob> counted = TaskQueueRunCountedJobs(jobs, countSuperseded);
    if (btOutcome) counted.push_back(*btOutcome);
    size_t failures = 0;
    size_t skipped = 0;
    for (const auto& job : counted) {
        if (job.Cancelled() || job.Unfinished() || job.ConditionSkipped()) ++skipped;
        else if (job.Failed()) ++failures;
    }
    std::ostringstream oss;
    oss << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    oss << "<testsuites name=\"" << TaskQueueRunXmlEscape(suiteName) << "\""
        << " tests=\"" << counted.size() << "\" failures=\"" << failures << "\""
        << " errors=\"0\" skipped=\"" << skipped << "\" time=\"0.000\">\n";
    oss << "  <testsuite name=\"" << TaskQueueRunXmlEscape(suiteName) << "\""
        << " tests=\"" << counted.size() << "\" failures=\"" << failures << "\""
        << " errors=\"0\" skipped=\"" << skipped << "\" time=\"0.000\">\n";
    for (const auto& job : counted) {
        const std::string name = job.id.empty() ? job.name : job.id;
        oss << "    <testcase classname=\"" << TaskQueueRunXmlEscape(suiteName) << "\""
            << " name=\"" << TaskQueueRunXmlEscape(name) << "\" time=\"0.000\"";
        const bool hasSysOut = includeOutput && !job.outputTail.empty();
        if (job.state == "succeeded") {
            if (!hasSysOut) {
                oss << "/>\n";
            } else {
                oss << ">\n      <system-out>" << TaskQueueRunXmlSanitize(job.outputTail)
                    << "</system-out>\n    </testcase>\n";
            }
            continue;
        }
        const std::string message = TaskQueueRunXmlEscape(TaskQueueRunFailureMessage(job));
        oss << ">\n";
        if (job.Cancelled() || job.Unfinished() || job.ConditionSkipped()) {
            oss << "      <skipped message=\"" << message << "\"/>\n";
        } else {
            oss << "      <failure message=\"" << message << "\">" << message << "</failure>\n";
        }
        if (hasSysOut) {
            oss << "      <system-out>" << TaskQueueRunXmlSanitize(job.outputTail)
                << "</system-out>\n";
        }
        oss << "    </testcase>\n";
    }
    oss << "  </testsuite>\n</testsuites>\n";
    return oss.str();
}

inline TaskQueueRunJob TaskQueueRunJobFromJson(const nlohmann::json& job) {
    TaskQueueRunJob out;
    if (!job.is_object()) return out;
    out.id = job.value("id", std::string());
    out.name = job.value("name", out.id);
    out.summary = job.value("summary", std::string());
    out.state = job.value("state", std::string());
    if (job.contains("direction_id") && job["direction_id"].is_string()) {
        out.directionId = job["direction_id"].get<std::string>();
    }
    if (job.contains("blocked_by") && job["blocked_by"].is_string()) {
        out.blockedBy = job["blocked_by"].get<std::string>();
    }
    if (job.contains("skipped_by") && job["skipped_by"].is_string()) {
        out.skippedBy = job["skipped_by"].get<std::string>();
    }
    if (job.contains("superseded_by") && job["superseded_by"].is_string()) {
        out.supersededBy = job["superseded_by"].get<std::string>();
    }
    if (job.contains("attempts") && job["attempts"].is_array() && !job["attempts"].empty()) {
        const auto& attempt = job["attempts"].back();
        if (attempt.is_object()) {
            out.reason = attempt.value("reason", std::string());
            if (attempt.contains("exit_code") && attempt["exit_code"].is_number()) {
                out.exitCode = attempt["exit_code"].get<int>();
            }
            out.attempt = attempt.value("n", 0);
            out.logFile = attempt.value("log_file", std::string());
            out.lastLinesFile = attempt.value("last_lines_file", std::string());
            out.startTime = attempt.value("start", std::string());
            out.endTime = attempt.value("end", std::string());
            const auto failure = attempt.find("failure");
            if (failure != attempt.end() && failure->is_object()) {
                out.failureClass = failure->value("class", std::string());
                out.failureSummary = failure->value("summary", std::string());
            }
        }
    }
    // An interrupted attempt is re-queued. Only surface it as an interruption when it
    // did not later become a normal success or failure.
    out.interrupted = out.reason == "interrupted" && out.state != "succeeded" && out.state != "failed";
    return out;
}

// Deterministic retry decision for one classified failure (doc/obsoleted/design-v3.md 4.5).
// countedAttempts excludes interrupted/deferred attempts. allowRateLimitWait=false is
// used once defer.limit has been reached, so the class counts as an ordinary failure.
TaskQueueRetryDecision DecideTaskQueueRetry(const TaskQueueJob& job, const std::string& failureClass,
                                            int countedAttempts, bool allowRateLimitWait = true);

// retryAtMs on the tick clock (GetNowTickMs) for a job deferred by a rate limit. resetsAtEpochSec
// is wall-clock seconds (the provider's reset time, 30 s margin added); it is converted with
// nowEpochMs, never compared with the tick clock directly. A reset time already past gives nowTickMs.
// Unknown reset (resetsAtEpochSec <= 0) waits delaySec.
int64_t RateLimitRetryAtTickMs(int64_t nowTickMs, int64_t nowEpochMs, int64_t resetsAtEpochSec,
                               int delaySec);

// The reason a job is not running, as shown everywhere (rule R3: every job that does not start
// has a reason). holdReason (engine down, paused queue, permit, ...) wins; otherwise the scheduler's
// wait cause (queue full, engine limit, resource held, behind an earlier waiter). Empty = none.
inline std::string JobShownHoldReason(const TaskQueueJob& job) {
    return job.holdReason.empty() ? job.stallCause : job.holdReason;
}

// Read-only view used by the stall check (BtManager::TimerLoop, doc/bt-spec.md "stalled").
// Copied under the queue lock, so the check never holds it while it decides.
struct TaskQueueStallQueue {
    bool found = false;
    bool paused = false;
    std::string pausedBy;   // "bt:<btId>", "user", ... (empty when not paused)
    int64_t pausedAtMs = 0;
};

struct TaskQueueStallDep {
    std::string id;
    bool found = false;      // the dependency job exists (after lineage)
    bool satisfied = false;  // the dependency already satisfies this link
};

struct TaskQueueStallJob {
    bool found = false;
    std::string id;
    std::string taskqueue;
    std::string state;
    bool jobPaused = false;
    std::string updatedAt;   // when the job last changed (text)
    TaskQueueStallQueue queue;
    std::string blockedBy;   // resource holder job id, empty when none
    std::string holdReason;  // engine hold text, empty when none
    bool retryScheduled = false;  // retryAtMs is still in the future (worked out on the tick clock)
    std::string waitCause;        // why the scheduler holds the ready job back (TaskQueueJob::stallCause)
    std::string waitsForJobId;    // the running job or earlier waiter it stands behind, empty when none
    std::vector<TaskQueueStallDep> dependsOn;
};

struct TaskQueue {
    std::string name;
    int concurrency = 1;
    bool paused = false;
    // Who paused the queue while paused: "bt:<btId>" (the tree's own `bt pause`) or "user"
    // (`taskqueue pause` and others). Empty when not paused. Saved with the queue.
    std::string pausedBy;
    int64_t pausedAtMs = 0;
    int version = 0;
    std::string notifyFile;
    int maxTimeoutSec = 7200;
    int defaultMaxAttempts = 2;
    std::vector<TaskQueueJob> jobs;
    // Transient: set when a job/field in this queue changed and not yet persisted.
    bool dirty = false;
};

// Remote dispatch (doc/obsoleted/design-v3.md 2.5). The IPC layer installs these; the task
// queue itself stays free of networking so it can be tested headlessly and the
// same scheduler works on Windows and POSIX. Without callbacks a job with a
// host fails to launch instead of silently running locally.
struct RemotePollResult {
    bool finished = false;
    int exitCode = -1;
    std::string endKind = "completed";
    std::string output;      // mirrored into the local attempt log
    std::string eventsJsonl; // mirrored into <attempt>.events.jsonl
    std::string doneContent; // mirrored into the local .done file
};

using RemoteStartCallback = std::function<int(const std::string& host,
                                              const StartProcessRequest& request,
                                              std::string& outError)>;
using RemotePollCallback = std::function<bool(const std::string& host, int remoteProcessId,
                                              RemotePollResult& outResult, std::string& outError)>;
using RemoteKillCallback = std::function<bool(const std::string& host, int remoteProcessId,
                                              std::string& outError)>;

// ---------------------------------------------------------------------------
// TaskQueueManager: task queue store + scheduler + notifier
//
// The TaskQueue layer never touches OS processes directly; it always goes
// through ProcessManager (which reports completion via the finished callback).
// ---------------------------------------------------------------------------

class TaskQueueManager {
public:
    TaskQueueManager();
    ~TaskQueueManager();

    using ProcessFinishedCallback = std::function<void(int processId, int exitCode, const std::string& endKind)>;
    using JobFinishedCallback = std::function<void(const TaskQueueJob& snapshot, const std::string& finalState)>;
    using BtRetryCallback = std::function<bool(const TaskQueueBtRef& ref, bool resetCounters, std::string& outError)>;
    using BtCancelCallback = std::function<void(const std::string& btId)>;
    // Invoked on the scheduler thread when a flagged job and all other work are idle.
    // action is "sleep", "hibernate" or "shutdown".
    using SuspendCallback = std::function<void(const std::string& jobId, const std::string& state,
                                               const std::string& action)>;

    void SetProcessFinishedCallback(ProcessFinishedCallback cb);
    void SetJobFinishedCallback(JobFinishedCallback cb);
    void SetBtRetryCallback(BtRetryCallback cb);
    void SetBtCancelCallback(BtCancelCallback cb);
    void SetSuspendCallback(SuspendCallback cb);
    void SetProcessManager(ProcessManager* pm);
    void SetEngineMaxConcurrent(const std::string& engine, int maxConcurrent);
    void OnEngineRateLimited(const std::string& engine);
    void OnEngineSucceeded(const std::string& engine);
    int EffectiveEngineMaxConcurrent(const std::string& engine) const;
    // Installed by IpcServer. Passing empty callbacks makes remote jobs fail to launch.
    void SetRemoteCallbacks(RemoteStartCallback start, RemotePollCallback poll,
                            RemoteKillCallback kill);
    // Reconnect to remote jobs that were running when Hancho restarted (doc/obsoleted/design-v3.md 2.5).
    void ReconnectRemoteJobs();

    // Task queue operations. Each returns a complete JSON response string
    // ({"ok":true,...} or {"ok":false,"error":"..."}).
    // originJson: optional {"label","client","session","hostSession","cwd","pid"} recorded on every added job.
    // dryRun validates the request and returns a preview (jobs, errors, warnings,
    // estimateSec) without registering jobs, creating a direction or writing events.
    std::string TaskQueueAdd(const std::string& taskqueue, const std::string& jobsJson, int64_t concurrency, const std::string& notifyFile, std::string& outError,
                             const std::string& originJson = "", const std::string& taskId = "", bool triage = true,
                             bool dryRun = false);
    // Internal entry point used only by the BT layer to add a BT-managed job.
    // The job inherits the origin recorded for its tree with SetBtOrigin.
    std::string AddBtJob(const std::string& taskqueue, const std::string& jobJson, const TaskQueueBtRef& ref, std::string& outError);
    // Remember who started a behavior tree, so the jobs it adds carry the same origin.
    void SetBtOrigin(const std::string& btId, const std::string& originJson);
    // The origin recorded for a behavior tree as JSON, or "" when none was recorded.
    std::string BtOriginJson(const std::string& btId);
    // sinceSec > 0 keeps only jobs whose updatedAt is within the last sinceSec seconds.
    // origin (optional) keeps only jobs whose origin label, session or host session matches
    // (session ids also match by prefix); "pid:<n>" matches the origin process id.
    std::string TaskQueueList(const std::string& taskqueue, const std::string& state, int64_t sinceSec, std::string& outError,
                              const std::string& origin = "", const std::string& btId = "",
                              bool includeHidden = false, const std::string& taskId = "",
                              int64_t finishedLimit = 0, const std::string& before = "",
                              const std::string& query = "");
    std::string TaskQueueChanges(uint64_t since, bool includeHidden, std::string& outError);
    // Identifies this manager's run. The incremental cursors (task_list / direction_list
    // since_version, taskqueue_changes since, virtual_since) are counters that start over with
    // every core start, so a cursor a client kept from a previous run can equal the new run's
    // counter and make the core answer "unchanged" forever. Responses carry this id; a client
    // that sees it change drops its cursors and asks for a full list. See doc/20261213-hancho-bt.md (B8).
    const std::string& BootId() const { return bootId_; }
    // Compact supervisor digest: open tasks, running/blocked/failed jobs, counts and the
    // latest failure. maxItems caps each list; brief keeps only ids, states and one-line
    // summaries. Built under one lock so the sections describe the same moment.
    std::string StatusDigest(int maxItems, bool brief) const;
    uint64_t GetCurrentRev() const;
    void SetMaxTombstonesForTest(size_t maxTombstones);
    static TaskQueueOrigin ParseOriginJson(const std::string& json);
    static std::string OriginToJson(const TaskQueueOrigin& origin);
    static bool OriginMatches(const TaskQueueOrigin& origin, const std::string& filter);
    std::string TaskQueueGet(const std::string& id, bool includeInstructions, int rev, std::string& outError);
    bool GetJobSnapshot(const std::string& id, TaskQueueJob& outJob) const;
    std::string TaskQueueRetry(const std::string& id, bool resetAttempts, bool refreshInstructions, std::string& outError);
    std::string TaskQueueRetry(const std::string& id, bool resetAttempts, bool refreshInstructions, TaskQueueCaller caller, std::string& outError);
    // Retries every failed job (optionally limited to one queue and to jobs whose updatedAt is
    // within the last sinceSec seconds; sinceSec <= 0 means no time limit). Returns the retried ids.
    std::string TaskQueueRetryFailed(const std::string& taskqueue, int64_t sinceSec, bool resetAttempts, bool refreshInstructions, std::string& outError);
    std::string TaskQueueRetryFailed(const std::string& taskqueue, int64_t sinceSec, bool resetAttempts, bool refreshInstructions, TaskQueueCaller caller, std::string& outError);
    // Clone a finished, unsuccessful non-BT job into a new job with optional changes,
    // linking it via `supersedes` and `supersedeReason` on the same queue and task.
    std::string TaskQueueSupersede(const std::string& id, const std::string& reason,
                                   const std::string& newId, const std::string& patchJson,
                                   const std::string& originJson, std::string& outError);
    std::string TaskQueueUpdate(const std::string& id, const std::string& patchJson, std::string& outError);
    std::string TaskQueueUpdate(const std::string& id, const std::string& patchJson, TaskQueueCaller caller, std::string& outError);
    std::string TaskQueueCancel(const std::string& id, std::string& outError,
                                const std::string& reason = "");
    // TaskQueueCancel shared body. onlyPending=true refuses (outCancelled=false) a job that is not pending.
    std::string TaskQueueCancelImpl(const std::string& id, std::string& outError,
                                    const std::string& reason, bool onlyPending, bool* outCancelled);
    // Cancels all unfinished jobs (queued, pending, running, waiting_retry, paused).
    // Returns the number of jobs cancelled.
    int CancelAllActiveJobs(const std::string& reason);
    // Force-closes a job: stops any running process and sets the state to "closed", a terminal
    // state (like succeeded/failed/cancelled) that the scheduler never picks up again.
    std::string TaskQueueClose(const std::string& id, std::string& outError);
    // Supervisor takes a job over: stops a running attempt and records a `takeover` decision
    // (who/why/when). The job becomes the terminal state "takenOver" and never runs again.
    std::string TaskQueueTakeover(const std::string& id, const std::string& by,
                                  const std::string& reason, std::string& outError);
    // Records the result of a taken-over job. result is "succeeded" (default) or "failed";
    // dependents advance as a satisfied success dependency only for "succeeded".
    std::string TaskQueueComplete(const std::string& id, const std::string& report,
                                  const std::string& result, const std::string& reason,
                                  std::string& outError);
    // Per-job pause. A pending job stops being scheduled; a running local job has
    // its process tree suspended and its timeout/idle clocks frozen.
    std::string TaskQueuePauseJob(const std::string& id, bool paused, std::string& outError);
    std::string TaskQueuePause(const std::string& taskqueue, bool paused, std::string& outError);
    // Same as TaskQueuePause, but records who paused the queue (e.g. "bt:<btId>").
    std::string TaskQueuePauseBy(const std::string& taskqueue, bool paused, const std::string& pausedBy,
                                 std::string& outError);
    // True when the queue exists and is paused. A missing queue is not paused.
    bool TaskQueueIsPaused(const std::string& taskqueue) const;
    // Who paused the queue ("" when not paused or the queue is missing).
    std::string TaskQueuePausedBy(const std::string& taskqueue) const;
    // Stall check: one job (found=false when the id is unknown) and one queue (found=false when missing).
    bool TaskQueueStallJobInfo(const std::string& jobId, TaskQueueStallJob& out) const;
    // Why a tree whose jobs are all held is waiting: the shown hold reason of its first held pending
    // job. "" when one of its jobs runs, or when none is held (waiting/working is then not this).
    std::string BtHeldReason(const std::string& btId) const;
    std::string BtHeldReasonLocked(const std::string& btId) const;  // mutex_ held by the caller
    bool TaskQueueStallQueueInfo(const std::string& taskqueue, TaskQueueStallQueue& out) const;
    // Stall check: true while the scheduler thread runs and a process manager is set. Without
    // them nothing is started, so the stall check must not judge work as stuck.
    bool TaskQueueSchedulerRunning() const;
    bool TaskQueueHasProcessManager() const;
    // Cancels the job only while it is still pending, under the queue lock, so a job the scheduler
    // started a moment ago is never killed. Returns false (and does nothing) otherwise.
    bool TaskQueueCancelIfPending(const std::string& id, const std::string& reason, std::string& outError);
    std::string TaskQueueWait(const std::string& taskqueue, int sinceVersion, int timeoutMs, std::string& outError);
    std::string TaskQueuePurge(const std::string& taskqueue, const std::string& statesJson, std::string& outError);
    // Removes one job from its queue. force=false only removes finished jobs; force=true also
    // removes a job whose state looks active (for example a stuck "running" row with no live
    // process), which is meant for manual cleanup behind a user confirmation.
    std::string TaskQueueRemove(const std::string& id, bool force, std::string& outError);
    // Removes every job that belongs to a behavior tree (job.bt.id == btId) from its queue.
    std::string RemoveJobsForTree(const std::string& btId, std::string& outError);
    // Removes finished jobs (succeeded/failed/cancelled) whose updatedAt is older than maxAgeSec.
    // Empty taskqueue applies to all queues.
    std::string TaskQueuePurgeOlderThan(const std::string& taskqueue, int64_t maxAgeSec, std::string& outError);
    std::string TaskQueueLink(const std::string& job, const std::string& dependsOn, const std::string& on, std::string& outError);
    std::string TaskQueueUnlink(const std::string& job, const std::string& dependsOn, std::string& outError);
    // Reassign one non-BT job to another open task without changing its state, queue or lineage.
    std::string TaskQueueMoveToTask(const std::string& jobId, const std::string& toTaskId, std::string& outError);
    std::string TaskQueueGraph(const std::string& taskqueue, const std::string& root, std::string& outError);

    // Task records (doc/task-lineage-plan.md, card 100-2a). The string results use the same
    // {"ok":...} shape as the job calls. A task's state is computed from its jobs (TaskState).
    // An empty result or a non-positive limit means the default.
    std::string TaskCreate(const std::string& title, const std::string& intent, const std::string& id,
                           const std::string& originJson, std::string& outError,
                           const std::string& cardDefaultsJson = "",
                           const std::vector<std::string>& after = {},
                           bool afterAutoRun = true);
    std::string TaskUpdate(const std::string& id,
                           bool hasTitle, const std::string& title,
                           bool hasIntent, const std::string& intent,
                           bool hasCardDefaults, const std::string& cardDefaultsJson,
                           const std::string& session, std::string& outError,
                           bool hasAfter = false, const std::vector<std::string>& after = {},
                           bool hasAfterAutoRun = false, bool afterAutoRun = true);
    bool TaskGet(const std::string& id, nlohmann::json& outRecord) const;
    std::string TaskShow(const std::string& id, int64_t logLimit, std::string& outError);
    // Deterministic, read-only reasons why a task is still open. Each entry has kind, id,
    // detail and source, plus fields specific to the cause (state, blockedBy, waitingFor, ...).
    nlohmann::json TaskOpenWhy(const std::string& taskId) const;
    std::string TaskList(const std::string& stateFilter, int64_t limit, std::string& outError,
                         int64_t sinceVersion = -1, int64_t finishedLimit = 0,
                         const std::string& before = "", const std::string& query = "",
                         uint64_t btStateRev = 0);
    std::string TaskNote(const std::string& id, const std::string& text, const std::string& session,
                         std::string& outError);
    std::string TaskClose(const std::string& id, const std::string& result, const std::string& reason,
                          std::string& outError);
    std::string TaskReopen(const std::string& id, const std::string& reason, std::string& outError);
    std::string TaskPurgeOlderThan(int64_t olderThanSec, std::string& outError);
    // Removes one task record by id (any state). Refused while the task still has
    // active jobs (pending/waiting/running/planned/waitingForPermit/waitingForUser)
    // so running work is never orphaned.
    std::string TaskDelete(const std::string& id, std::string& outError);
    std::string TaskWait(const std::string& id, int timeoutMs, int64_t logLimit, std::string& outError);
    // Returns true if task id exists and is not closed; otherwise sets outError.
    bool ValidateTaskActive(const std::string& id, std::string& outError) const;
    // {"state":..., "paused":true when a latest job is paused, "result"/"reason" when closed}.
    // Works for a task without a record too (the implicit task of a lineage's first job).
    nlohmann::json TaskState(const std::string& taskId) const;
    // Task a direction record belongs to, or "" (unknown direction, or no task).
    std::string DirectionTaskId(const std::string& directionId) const;
    // Appends one entry to a task's log. Does nothing when taskId has no record. Takes only the
    // task store's lock, so it is safe to call with or without mutex_ held. The fields of `extra`
    // (an object) are added to the entry as they are.
    void TaskLog(const std::string& taskId, const std::string& kind, const std::string& jobId,
                 const std::string& btId, const std::string& text, const std::string& session,
                 const nlohmann::json* extra = nullptr);

    // Direction records (doc/direction-cards.md, card 103-1).
    // Ensures a direction record exists for a behavior tree: uses existingDirectionId when
    // non-empty, otherwise allocates a new dir_<N> id. Logs direction_started when taskId is set.
    bool EnsureBtDirection(const std::string& btId, const std::string& existingDirectionId,
                           const std::string& taskId, const std::string& title,
                           const std::string& originJson, std::string& outDirectionId,
                           std::string& outError, bool triage = true);
    bool DirectionGet(const std::string& id, nlohmann::json& outRecord) const;
    std::vector<nlohmann::json> DirectionAll() const;
    int64_t DirectionVersion() const;
    // Cache the BT's own state on every direction bound to btId, so the direction keeps
    // reflecting the tree even after its live group row is gone or its state file is removed.
    // When directionId is given it is authoritative: that record is updated (and rebound to
    // btId) even if its cached btId went stale. Retries create a new tree for the same card
    // direction, so a btId-only lookup would leave the direction stuck at the old tree's state.
    void SetDirectionBtState(const std::string& btId, const std::string& btState,
                             const std::string& btDetail,
                             const std::string& directionId = "");
    // 102-10: triage: false on a direction suppresses its triage card.
    bool SetDirectionTriage(const std::string& id, bool triage, std::string& outError);
    // 102-10: links a rescue direction to the direction it supersedes.
    bool DirectionSetRedo(const std::string& oldId, const std::string& newId,
                          const std::string& reason, std::string& outError);
    // Direction state & operations (doc/direction-cards.md, card 103-2).
    nlohmann::json DirectionState(const std::string& id) const;
    std::string DirectionCreate(const std::string& taskId, const std::string& title,
                                const std::string& kind, const std::string& number,
                                const std::string& body, const std::vector<std::string>& after,
                                const std::string& tmpl, const std::string& paramsJson,
                                bool hasTriage, bool triage, const std::string& originJson,
                                std::string& outError, bool afterAutoRun = true);
    std::string DirectionShow(const std::string& id, std::string& outError);
    std::string DirectionList(const std::string& taskIdFilter, const std::string& stateFilter,
                              int64_t limit, std::string& outError, int64_t sinceVersion = -1,
                              uint64_t btStateRev = 0);
    std::string DirectionUpdate(const std::string& id, const std::string& taskId,
                                bool hasTitle, const std::string& title,
                                bool hasTriage, bool triage,
                                bool hasBody, const std::string& body,
                                const std::string& session, std::string& outError);
    std::string DirectionDelete(const std::string& id, const std::string& taskId,
                                const std::string& session, std::string& outError);
    std::string DirectionClose(const std::string& id, const std::string& result,
                               const std::string& reason, std::string& outError,
                               const nlohmann::json& decision = nullptr,
                               const std::string& taskId = "");
    // A supervisor takes a planned card over and does the work itself instead of running the
    // card's BT. The direction reports "running" while the takeover is working; `DirectionClose`
    // finishes it. This is the card-level counterpart of `taskqueue takeover`.
    // Marks a card whose tree has started as taken over (the answer "takeover" at its gate): it shows
    // running until DirectionClose, and no dependent card starts before that. outIsCard is false, and
    // nothing changes, when the direction is not an open task card.
    bool DirectionTakeOverStarted(const std::string& directionId, const std::string& reason,
                                  const std::string& by, bool& outIsCard, std::string& outError);
    // Who works on a taken-over card that is not closed yet; "" when nobody does.
    std::string DirectionTakenOverBy(const std::string& directionId) const;
    std::string DirectionTakeover(const std::string& id, const std::string& reason,
                                  const std::string& by, std::string& outError,
                                  const std::string& taskId = "");
    // Force the computed state of a direction. Normal state is derived from its jobs / BT, so
    // this writes an explicit override that wins until `clear` removes it.
    std::string DirectionForceState(const std::string& id, const std::string& state,
                                    const std::string& result, const std::string& reason,
                                    bool clear, std::string& outError,
                                    const std::string& taskId = "", const std::string& by = "");
    // 102-7: bulk-close legacy failed directions (implicit "job:<id>" directions included).
    // `before` limits the operation to failures at or before that timestamp; empty means all.
    std::string DirectionCloseMany(const std::string& state, const std::string& before,
                                   const std::string& reason, std::string& outError);
    std::string DirectionReopen(const std::string& id, const std::string& reason,
                                std::string& outError);
    std::string DirectionMove(const std::string& id, const std::string& toTaskId,
                              std::string& outError);
    std::string DirectionPurgeOlderThan(int64_t olderThanSec, std::string& outError);
    // Bulk operations on all jobs belonging to a kind="jobs" direction (card 103-3).
    std::string DirectionCancelJobs(const std::string& id, std::string& outError,
                                      const std::string& reason = "");
    std::string DirectionRetryJobs(const std::string& id, bool resetAttempts, bool refreshInstructions,
                                   TaskQueueCaller caller, std::string& outError);
    std::string DirectionPauseJobs(const std::string& id, bool paused, std::string& outError);
    std::string DirectionRemoveJobs(const std::string& id, bool force, std::string& outError);

    // Client-exit watch for --cancel-on-exit (card 105-4).
    bool WatchDirectionClient(const std::string& directionId, uint32_t clientPid, std::string& outError);
    void UnwatchDirectionClient(const std::string& directionId);
    void ReconcileDirectionClientWatches();

    // Task card operations (doc/task-card-store-cards.md, cards 104-1, 104-3).
    std::string CardAdd(const std::string& taskId, const std::string& number,
                        const std::string& title, const std::string& body,
                        const std::vector<std::string>& after, const std::string& tmpl,
                        const std::string& paramsJson, const std::string& originJson,
                        std::string& outError, bool afterAutoRun = true);
    std::string CardList(const std::string& taskId, std::string& outError);
    std::string CardShow(const std::string& idOrNumber, const std::string& taskId,
                         std::string& outError);
    std::string CardEdit(const std::string& taskId, const std::string& number,
                         bool hasTitle, const std::string& title,
                         bool hasBody, const std::string& body,
                         bool hasAfter, const std::vector<std::string>& after,
                         bool hasTemplate, const std::string& tmpl,
                         bool hasParams, const std::string& paramsJson,
                         const std::string& session, std::string& outError,
                         bool hasAfterAutoRun = false, bool afterAutoRun = true);
    std::vector<std::string> GetAutoRunReadyCards(const std::string& taskId);
    bool IsTaskSatisfiedForDep(const std::string& taskId) const;
    std::vector<std::string> GetTaskWaitingFor(const std::string& taskId) const;
    std::vector<std::string> GetDependentAutoRunTasks(const std::string& completedTaskId) const;
    std::string CardRemove(const std::string& taskId, const std::string& number,
                           const std::string& session, std::string& outError);
    std::string CardRedo(const std::string& taskId, const std::string& idOrNumber,
                         bool hasBody, const std::string& body,
                         bool hasParams, const std::string& paramsJson,
                         const std::string& reason, bool force,
                         const std::string& originJson, std::string& outError);

    // Scheduler hooks
    void OnProcessFinished(int processId, int exitCode, const std::string& endKind);
    void RequestSchedulerTick();
    void ShutdownTaskQueueManager();

    int64_t GetTaskQueueVersion(const std::string& taskqueue) const;

    // Resource locks (doc/obsoleted/resource-locks.md). On by default; when off, declared resources are
    // kept but ignored by the scheduler.
    void SetResourceLocksEnabled(bool enabled);
    bool GetResourceLocksEnabled() const { return resourceLocksEnabled_.load(); }
    // Setting resource_resolve_links, read from config.json at start (see SetResourceLinkResolution).
    void SetResourceResolveLinks(bool enabled);
    bool GetResourceResolveLinks() const { return ResourceLinkResolutionEnabled(); }

    TaskQueueCounts GetJobCounts() const;

    // Power-after-job support (hancho-cli power suspend|shutdown / MCP power_suspend, power_shutdown).
    // action is "sleep", "hibernate" or "shutdown". Arming a terminal job starts the countdown
    // as soon as all other work is idle; a shutdown request wins over a suspend request.
    std::string SetJobPowerWhenDone(const std::string& id, const std::string& action, int delaySec,
                                    std::string& outError);
    std::string ClearPowerWhenDone(std::string& outError);
    std::string PowerStatusJson() const;

    // Plain runs outside a taskqueue (doc/obsoleted/design-v3.md §7, card 072-1).
    static std::string IssuePlainJobId(int processId = 0, const std::string& name = "") {
        return pc::IssuePlainJobId(processId, name);
    }
    bool RecordPlainRun(const PlainRunState& state, std::string& outError);
    bool RecordPlainRunLocked(const PlainRunState& state, std::string& outError);

    // Returns true and fills outJobId when an unfinished job (pending/running/
    // blocked/failed) uses exactly the given command.
    bool FindUnfinishedJobByCommand(const std::string& command, std::string& outJobId) const;

    static std::wstring GetTaskQueuesDirWide();
    static std::wstring GetTaskQueueFileWide(const std::string& name);
    static std::wstring GetInstructionsDirWide(const std::string& name);
    static std::wstring GetInstructionsFileWide(const std::string& name, const std::string& jobId, int rev);
    static std::wstring GetTaskEventsFileWide(const std::string& name);
    static std::wstring GetAttemptLogFileWide(const std::string& jobId, int n);

    // Event notification (events.jsonl + notifyFile). Public for the GUI layer.
    void EmitTaskQueueEvent(const std::string& taskqueue, const std::string& type, const std::string& jobId, int64_t attempt);

    // Polls running jobs on remote hosts (network I/O happens without mutex_) and
    // finishes the attempts whose remote process is done.
    void PollRemoteJobs();

    std::string JobToJson(const TaskQueueJob& job, bool includeInstructions = true) const;

private:
    struct LaunchItem {
        std::string taskqueue;
        std::string jobId;
        int attemptN = 0;
        std::vector<std::string> memoryRefs;
        StartProcessRequest req;
    };

    void LoadQueues();
    void SaveQueue(TaskQueue& tq);
    void SaveDirtyQueuesLocked();
    void SchedulerLoop();
    void ProcessSchedulerTick();
    int64_t ComputeNextSchedulerWakeMsLocked(int64_t nowMs) const;
    void NotifySchedulerLocked();
    void RecountArmedPowerJobsLocked();
    void FlushFinishedCallbacks();
    void CheckSuspendWhenDone();
    bool HasActiveOtherWork();

    // id -> (queue name, index in that queue's jobs vector). Rebuilt lazily after any
    // structural change (add/purge), so lookups stay O(1) instead of scanning every job.
    struct JobIndexEntry {
        std::string queue;
        size_t index = 0;
    };
    void RebuildJobIndexLocked() const;
    // Refills processIdToJobId_ from every job's latest attempt (after the queues are loaded).
    void RebuildProcessIdIndexLocked();
    TaskQueueJob* FindJob(const std::string& id, TaskQueue** outQueue);
    const TaskQueueJob* FindJobConst(const std::string& id) const;
    // Follow supersededBy links to the newest existing job in the dependency's lineage.
    const TaskQueueJob* ResolveDepJobLocked(const std::string& depId, const TaskQueue* extraQueue = nullptr) const;
    // Monotonic revision and tombstones (card 102-2).
    void InitRevLocked();
    uint64_t BumpRevLocked();
    void PersistLastRevLocked();
    // Writes the revision file only when dirty, throttled unless forced.
    void FlushLastRevLocked(bool force = false);
    // Picks up direction records edited/added/deleted outside the core and assigns a fresh rev
    // to changed ones so incremental clients see them without a core restart.
    bool SyncExternalDirectionChangesLocked();
    // Same for task records under <data-dir>/tasks.
    bool SyncExternalTaskChangesLocked();
    // Effective monotonic version shared by DirectionList / TaskList (caller holds mutex_).
    int64_t EffectiveListVersionLocked(uint64_t btStateRev) const;
    void MarkJobChangedLocked(TaskQueueJob& job);
    void RecordJobTombstoneLocked(const std::string& jobId, const std::string& taskqueue = "");
    // Requeues one job (caller holds mutex_, has validated the state, and saves the queue).
    void RequeueJobLocked(TaskQueue& tq, TaskQueueJob& job, bool resetAttempts, bool refreshInstructions);

    void ApplyAttemptOutcome(TaskQueue& tq, TaskQueueJob& job, bool success,
                             const std::string& reason, int exitCode, const std::string& checkDetail,
                             const TaskQueueFailureInput* failureInput = nullptr);
    void ReevaluateAll();
    bool ReevaluateJob(TaskQueue& tq, TaskQueueJob& job);
    void ReevaluateDependents(const std::string& jobId);
    void CheckQueueNotices(TaskQueue& tq);

    static bool IsDepSatisfied(const TaskQueueJob& dep, const std::string& on);
    // Adds advice about these new jobs to a warnings array. extraQueue holds jobs not registered yet.
    void AppendUsageWarningsLocked(const std::vector<TaskQueueJob>& jobs, const TaskQueue* extraQueue,
                                   nlohmann::json& warnings) const;
    // True when the dependency ended the other way, so a dependent with this condition is
    // skipped. A failed "success" dependency is not a skip: it blocks the dependent.
    static bool IsDepConditionMissed(const TaskQueueJob& dep, const std::string& on);
    // A running job (any queue) whose resources conflict with job's; fills holder and resource.
    bool FindRunningResourceConflictLocked(const TaskQueueJob& job, std::string& outHolder,
                                           std::string& outResource) const;
    // A ready job that starts before job (RunsBefore) and conflicts with it: job waits behind it.
    bool FindQueuedResourceConflictLocked(const TaskQueueJob& job, int64_t nowMs, std::string& outHolder,
                                          std::string& outResource) const;
    bool IsReadyLocked(const TaskQueueJob& job, int64_t nowMs,
                       const engine_health::Store* preloadedHealth = nullptr) const;
    static bool RunsBefore(const TaskQueueJob& a, const TaskQueueJob& b);
    // 091-6 engine health. All helpers are called with mutex_ held.
    static bool JobEngineModel(const TaskQueueJob& job, std::string& engine, std::string& model);
    // The one place that decides why a pending job is held: a down engine first, then a paused
    // queue ("queue paused: <name>"). `queue` is the job's queue (nullptr: no queue check).
    std::string JobHoldReasonLocked(const TaskQueueJob& job, int64_t nowMs,
                                    const engine_health::Store* preloadedHealth = nullptr,
                                    const TaskQueue* queue = nullptr) const;
    bool TryEngineSwitchLocked(TaskQueueJob& job, const std::string& engine,
                               const std::string& model, int64_t nowMs,
                               const engine_health::Store* preloadedHealth = nullptr);
    bool TryRestoreEngineSwitchLocked(TaskQueueJob& job, const engine_health::Store& health);
    void RefreshEngineHealthLocked(int64_t nowMs);
    bool HasDependencyCycle(const TaskQueue& tq, const std::string& jobId,
                            const std::vector<TaskQueueDependency>& deps,
                            const std::string& ignoreDependency);
    bool BuildLaunchRequest(TaskQueue& tq, TaskQueueJob& job, int attemptN, LaunchItem& out);
    bool FinishRemoteAttemptLocked(TaskQueue& tq, TaskQueueJob& job, const RemotePollResult& result);
    bool EvaluateSuccess(const TaskQueueJob& job, TaskQueueAttempt& attempt,
                         const std::string& endKind, int exitCode,
                         const std::string& logFile, std::string& detail,
                         const std::string* preloadedLog = nullptr);

    void EmitEventLocked(TaskQueue& tq, const std::string& type, const std::string& jobId, int64_t attempt,
                         const TaskQueueJob* job = nullptr,
                         const TaskQueueFailureDiagnostic* failure = nullptr);
    // Task history: records how an attempt of a task's job ended (attempt_finished) and when the
    // job gives up (job_failed), so retries that do not start a new lineage entry stay visible.
    void LogAttemptToTaskLocked(const TaskQueueJob& job, const std::string& eventType, int64_t attempt);
    static std::string BuildError(const std::string& msg);
    // Task records. Callers hold mutex_ (lock order: mutex_ -> the store's own lock).
    // Before jobs leave a queue, their ids, states and lineage are kept on the task record.
    void RecordRemovedJobsLocked(const std::vector<TaskQueueJob>& gone);
    // Bulk state evaluation index: one pass over jobs, directions and tasks replaces repeated
    // full-store scans inside DirectionList / TaskList / TaskQueueChanges (O(J + D + T)).
    struct StateEvalIndex {
        std::unordered_map<std::string, nlohmann::json> dirById;
        std::unordered_map<std::string, nlohmann::json> taskById;
        std::unordered_map<std::string, std::vector<const TaskQueueJob*>> jobsByDir;
        std::unordered_map<std::string, const TaskQueueJob*> implicitJobById; // "job:" + id -> job
        std::unordered_map<std::string, std::vector<const TaskQueueJob*>> jobsByTask;
        std::unordered_map<std::string, std::vector<std::string>> dirsByTask;
        std::unordered_map<std::string, std::vector<std::string>> childDirsBySupersedes;
        std::unordered_set<std::string> liveOrRemovedJobIds;
        std::unordered_map<std::string, nlohmann::json> dirStateCache;
        std::unordered_map<std::string, nlohmann::json> taskStateCache;
        std::unordered_map<std::string, std::string> btStateFileCache;
        uint64_t cycleCount = 0;
    };
    StateEvalIndex BuildStateEvalIndexLocked() const;
    // Compact {"id","title","state"} summary for TaskQueueList / TaskQueueGet (no "title" for implicit tasks).
    // The index variants use the caller's StateEvalIndex (one build per list call, not one per job).
    std::string TaskSummaryJsonLocked(const TaskQueueJob& job, StateEvalIndex& idx) const;
    std::string TaskSummaryJsonCachedLocked(const TaskQueueJob& job, StateEvalIndex& idx) const;

    // Resource paths of one job, normalized once per list/graph call. NormalizeResource can read the
    // disk (it walks up to the git root), so the per-pair comparison must not repeat it.
    struct ResourceNorm {
        std::vector<std::string> write, read;          // normalized
        std::vector<std::string> writeRaw, readRaw;    // as declared (reported as the conflicting resource)
    };
    struct ResourceWaitIndex {
        struct Entry {
            const TaskQueueJob* job = nullptr;
            std::string host;
            ResourceNorm norm;
        };
        std::vector<Entry> running;  // state "running", any queue, in queues_ order
        std::vector<Entry> queued;   // ready pending jobs of unpaused queues, in queues_ order
    };
    // Builds the candidate lists once for a call at nowMs. Caller holds mutex_.
    ResourceWaitIndex BuildResourceWaitIndexLocked(int64_t nowMs) const;
    // resource_wait text for a job ("holder: resource" or "holder (queued ahead): resource"); empty when none.
    // Only pending jobs can wait. allSat: all dependencies are satisfied. Caller holds mutex_.
    std::string ResourceWaitLocked(const TaskQueueJob& job, bool allSat, const ResourceWaitIndex& rw) const;

    nlohmann::json TaskStateLocked(const std::string& taskId) const;
    nlohmann::json TaskStateLocked(const std::string& taskId, const std::string& excludeDirectionId,
                                   std::set<std::string>& visiting) const;
    nlohmann::json TaskStateIndexedLocked(StateEvalIndex& idx, const std::string& taskId) const;
    nlohmann::json TaskStateIndexedLocked(StateEvalIndex& idx, const std::string& taskId,
                                          const std::string& excludeDirectionId,
                                          std::set<std::string>& visiting) const;
    nlohmann::json TaskOpenWhyLocked(const std::string& taskId) const;
    nlohmann::json TaskOpenWhyIndexedLocked(StateEvalIndex& idx, const std::string& taskId) const;
    bool IsTaskSatisfiedForDepLocked(const std::string& depTaskId) const;
    bool IsTaskSatisfiedForDepIndexedLocked(StateEvalIndex& idx, const std::string& depTaskId) const;
    std::vector<std::string> TaskWaitingForLocked(const nlohmann::json& taskRec) const;
    std::vector<std::string> TaskWaitingForIndexedLocked(StateEvalIndex& idx,
                                                         const nlohmann::json& taskRec) const;
    nlohmann::json DirectionStateLocked(const std::string& id) const;
    nlohmann::json DirectionStateLocked(const std::string& id, std::set<std::string>& visiting) const;
    nlohmann::json DirectionStateIndexedLocked(StateEvalIndex& idx, const std::string& id) const;
    nlohmann::json DirectionStateIndexedLocked(StateEvalIndex& idx, const std::string& id,
                                               std::set<std::string>& visiting) const;
    // Caller holds mutex_. Creates a record for an implicit "job:<id>" direction when needed.
    // Shared by both ways to take a card over: saves the working takeover, the task log and the audit log.
    bool MarkDirectionTakenOverLocked(nlohmann::json& record, const std::string& targetId,
                                      const std::string& reason, const std::string& by,
                                      std::string& outError);
    std::string DirectionCloseUnlocked(const std::string& id, const std::string& result,
                                       const std::string& reason, const nlohmann::json& decision,
                                       std::string& outError, const std::string& taskId = "");
    // Recompute on every job/attempt state change: direction first, then the task only when
    // the direction state actually changed. Caller holds mutex_.
    void RefreshJobStateChainLocked(const std::string& directionId, const std::string& taskId);

    struct ClientWatchEntry {
        std::string directionId;
        uint32_t pid = 0;
        uint64_t startTime = 0;
#ifdef _WIN32
        void* handle = nullptr;
#else
        int pidfd = -1;
#endif
    };
    void ClientWatchLoop();
    void WakeClientWatchLocked();
    void UnwatchDirectionClientLocked(const std::string& directionId);
    void CancelDirectionOnClientExit(const std::string& directionId);
    static bool QueryProcessStartTimePortable(uint32_t pid, uint64_t& outStartTime);
    static bool IsWatchedProcessAlive(uint32_t pid, uint64_t expectedStartTime);

    TaskStore taskStore_;
    DirectionStore directionStore_;
    ProcessManager* pm_ = nullptr;
    RemoteStartCallback remoteStartCb_;
    RemotePollCallback remotePollCb_;
    RemoteKillCallback remoteKillCb_;
    ProcessFinishedCallback finishedCb_;
    JobFinishedCallback jobFinishedCb_;
    // Job-finished callbacks running right now (guarded by mutex_). SetJobFinishedCallback(nullptr)
    // waits for this to reach 0 so the callback's owner can be destroyed safely afterwards.
    int jobFinishedCbInFlight_ = 0;
    std::condition_variable jobFinishedCbIdleCv_;
    BtRetryCallback btRetryCb_;
    BtCancelCallback btCancelCb_;
    SuspendCallback suspendCb_;
    std::vector<ClientWatchEntry> clientWatches_;
    std::atomic<bool> clientWatchRunning_{false};
    std::thread clientWatchThread_;
#ifdef _WIN32
    void* clientWatchWakeEvent_ = nullptr;
#endif
    struct EngineConcurrencyState {
        int configuredMax = 0;
        int effectiveMax = 0;
        int consecutiveSuccesses = 0;
    };
    std::map<std::string, EngineConcurrencyState> engineConcurrency_;
    void OnEngineRateLimitedLocked(const std::string& engine);
    void OnEngineSucceededLocked(const std::string& engine);
    int EffectiveEngineMaxConcurrentLocked(const std::string& engine) const;

    // Power monitor state, guarded by mutex_.
    std::string powerPhase_; // empty/idle, waiting_target, waiting_others, countdown
    int64_t powerDueMs_ = 0;
    int powerDelaySec_ = 0;
    std::string powerAction_; // sleep, hibernate, shutdown
    std::vector<std::pair<TaskQueueJob, std::string>> pendingFinished_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    uint64_t schedulerWakeSeq_ = 0;
    std::map<std::string, TaskQueue> queues_;
    // One persistent append handle per queue for events.jsonl (guarded by mutex_).
    std::map<std::string, BufferedLogAppender> eventAppenders_;
    int armedPowerJobs_ = 0;
    mutable std::unordered_map<std::string, JobIndexEntry> jobIndex_;
    mutable bool jobIndexDirty_ = true;
    // OS process id -> id of the job whose latest attempt runs that process (guarded by mutex_).
    // A hint only: OnProcessFinished checks the job's last attempt and falls back to a full scan.
    std::unordered_map<int, std::string> processIdToJobId_;
    std::map<std::string, TaskQueueOrigin> btOrigins_; // behavior tree id -> who started it
    std::map<std::string, std::string> lastNotice_; // taskqueue -> last emitted notice type
    int nextJobNum_ = 1;
    uint64_t currentRev_ = 0;
    bool revDirty_ = false;
    uint64_t lastRevPersistTickMs_ = 0;
    std::string bootId_;  // identifies this manager's run (see BootId())
    struct JobTombstone {
        std::string id;
        std::string taskqueue;
        uint64_t rev = 0;
    };
    std::deque<JobTombstone> tombstones_;
    uint64_t evictedBeforeRev_ = 0;
    size_t maxTombstones_ = 10000;
    mutable uint64_t taskSummaryCacheRev_ = 0;
    mutable std::unordered_map<std::string, std::string> taskSummaryCache_;
    int64_t lastHealthCheckTickMs_ = 0;  // auto-probe at most once per second
    std::atomic<bool> schedulerRunning_{false};
    std::atomic<bool> resourceLocksEnabled_{true};
    std::thread schedulerThread_;
};

// ---------------------------------------------------------------------------
// Automatic L2 notes written by Hancho (doc/obsoleted/design-v3.md 3.4)
//
// Evaluates 3 deterministic rules after each attempt finishes:
// 1. Same job name failed 3 times consecutively with the same failure classification.
// 2. Duration exceeds 80% of timeoutSec across consecutive attempts.
// 3. Success after failure: records diff of filesEdited as candidate fix files.
// Returns the number of new notes written to memory/notes.jsonl.
// ---------------------------------------------------------------------------
int CheckAndRecordAutoNotes(const TaskQueueJob& job, const TaskQueueAttempt& attempt,
                           const TaskQueueFailureInput& fin);
int CheckAndRecordAutoNotes(const std::string& jobName, int timeoutSec = 0);

// ---------------------------------------------------------------------------
// Memory injection effect (doc/obsoleted/design-v3.md 3.12)
//
// Joins L1 run records (memory/records/*.jsonl) with the memoryRefs recorded on
// task queue attempts, then compares runs with and without injected memory:
// success rate, retry success rate, failure-class recurrence and token/cost deltas.
// Header-only on purpose: hancho-cli does not link taskqueue.cpp, and the GUI
// needs the same numbers. Filters are optional; empty means "all".
// ---------------------------------------------------------------------------
namespace memory_inject_detail {

inline std::string LowerAsciiCopy(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

inline bool IEquals(const std::string& a, const std::string& b) {
    return LowerAsciiCopy(a) == LowerAsciiCopy(b);
}

inline int64_t ParseIsoEpoch(const std::string& s) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    if (!ParseDateTimeFields(s, y, mo, d, h, mi, se)) return 0;
    std::tm tmv = {};
    tmv.tm_year = y - 1900;
    tmv.tm_mon = mo - 1;
    tmv.tm_mday = d;
    tmv.tm_hour = h;
    tmv.tm_min = mi;
    tmv.tm_sec = se;
    return static_cast<int64_t>(_mkgmtime64(&tmv));
}

inline int64_t SinceEpoch(const std::string& since) {
    if (since.empty()) return 0;
    int64_t secs = 0;
    if (ParseDurationToSec(since, secs)) {
        return GetNowEpochSec() - secs;
    }
    int y = 0, mo = 0, d = 0;
    if (ParseDateFields(since, y, mo, d)) {
        std::tm tmv = {};
        tmv.tm_year = y - 1900;
        tmv.tm_mon = mo - 1;
        tmv.tm_mday = d;
        return static_cast<int64_t>(_mkgmtime64(&tmv));
    }
    return 0;
}

inline std::string DumpBucket(const std::string& name, int64_t runs, int64_t successes,
                              int64_t retries, int64_t retrySuccesses,
                              int64_t repeatOpps, int64_t repeats,
                              int64_t tokens, double cost) {
    nlohmann::json o;
    o["runs"] = runs;
    o["successes"] = successes;
    o["successRate"] = runs > 0 ? std::round((static_cast<double>(successes) / runs) * 10000.0) / 10000.0 : 0.0;
    o["retries"] = retries;
    o["retrySuccesses"] = retrySuccesses;
    o["retrySuccessRate"] = retries > 0 ? std::round((static_cast<double>(retrySuccesses) / retries) * 10000.0) / 10000.0 : 0.0;
    o["failureRepeats"] = repeats;
    o["failureRepeatOpportunities"] = repeatOpps;
    o["failureRepeatRate"] = repeatOpps > 0 ? std::round((static_cast<double>(repeats) / repeatOpps) * 10000.0) / 10000.0 : 0.0;
    o["totalTokens"] = tokens;
    o["avgTokensPerRun"] = runs > 0 ? std::round((static_cast<double>(tokens) / runs) * 100.0) / 100.0 : 0.0;
    o["costUsd"] = std::round(cost * 10000.0) / 10000.0;
    o["avgCostPerRun"] = runs > 0 ? std::round((cost / runs) * 10000.0) / 10000.0 : 0.0;
    o["name"] = name;
    return o.dump();
}

} // namespace memory_inject_detail

inline std::string MemoryInjectCompareJson(const std::string& jobName,
                                           const std::string& taskqueue,
                                           const std::string& since) {
    using json = nlohmann::json;
    namespace fs = std::filesystem;
    using memory_inject_detail::IEquals;
    using memory_inject_detail::ParseIsoEpoch;
    using memory_inject_detail::SinceEpoch;

    try {
        const int64_t sinceEpoch = SinceEpoch(since);
        std::error_code ec;

        // jobId|attempt -> whether that attempt carried injected memory ids.
        std::map<std::string, bool> refByAttempt;
        fs::path tqDir = fs::path(GetEffectiveDataDirectoryWide()) / L"taskqueues";
        if (fs::is_directory(tqDir, ec)) {
            for (const auto& ent : fs::directory_iterator(tqDir, ec)) {
                if (ec) break;
                if (!ent.is_regular_file(ec)) continue;
                if (ent.path().extension() != L".json") continue;
                json tq = json::parse(ReadFileUtf8Wide(ent.path().wstring()), nullptr, false);
                if (tq.is_discarded() || !tq.is_object()) continue;
                auto jobs = tq.find("jobs");
                if (jobs == tq.end() || !jobs->is_array()) continue;
                for (const auto& job : *jobs) {
                    if (!job.is_object()) continue;
                    std::string id = job.value("id", std::string());
                    auto attempts = job.find("attempts");
                    if (attempts == job.end() || !attempts->is_array()) continue;
                    for (const auto& a : *attempts) {
                        if (!a.is_object()) continue;
                        int n = a.value("n", 0);
                        auto refs = a.find("memory_refs");
                        bool has = refs != a.end() && refs->is_array() && !refs->empty();
                        refByAttempt[id + "|" + std::to_string(n)] = has;
                    }
                }
            }
        }

        struct Rec {
            std::string jobId;
            std::string failureClass;
            std::string outcome;
            int attempt = 0;
            bool injected = false;
            bool success = false;
            int64_t tokens = 0;
            double cost = 0.0;
            int64_t epoch = 0;
        };
        std::vector<Rec> recs;
        int64_t unmatched = 0;

        fs::path recDir = fs::path(GetEffectiveDataDirectoryWide()) / L"memory" / L"records";
        if (fs::is_directory(recDir, ec)) {
            for (const auto& ent : fs::directory_iterator(recDir, ec)) {
                if (ec) break;
                if (!ent.is_regular_file(ec)) continue;
                if (ent.path().extension() != L".jsonl") continue;
                std::ifstream in(ent.path(), std::ios::binary);
                std::string line;
                while (std::getline(in, line)) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (line.empty()) continue;
                    json j = json::parse(line, nullptr, false);
                    if (j.is_discarded() || !j.is_object()) continue;
                    if (!jobName.empty() && !IEquals(j.value("jobName", std::string()), jobName)) continue;
                    if (!taskqueue.empty() && !IEquals(j.value("taskqueue", std::string()), taskqueue)) continue;

                    Rec r;
                    r.jobId = j.value("jobId", std::string());
                    r.outcome = j.value("outcome", std::string());
                    r.attempt = j.value("attempt", 0);
                    r.epoch = ParseIsoEpoch(j.value("start", std::string()));
                    if (sinceEpoch > 0 && r.epoch > 0 && r.epoch < sinceEpoch) continue;

                    auto failure = j.find("failure");
                    if (failure != j.end() && failure->is_object()) {
                        r.failureClass = failure->value("class", std::string());
                    }
                    auto usage = j.find("usage");
                    if (usage != j.end() && usage->is_object()) {
                        r.tokens = usage->value("totalTokens", static_cast<int64_t>(0));
                        r.cost = usage->value("costUsd", 0.0);
                    }
                    if (r.tokens == 0) r.tokens = j.value("totalTokens", static_cast<int64_t>(0));

                    std::string lo = memory_inject_detail::LowerAsciiCopy(r.outcome);
                    bool hasExit = j.contains("exitCode") && j["exitCode"].is_number_integer();
                    int64_t exitCode = hasExit ? j["exitCode"].get<int64_t>() : 0;
                    r.success = lo == "success" || lo == "succeeded" || lo == "completed" ||
                                lo == "ok" || lo == "passed" ||
                                (lo.empty() && hasExit && exitCode == 0);

                    auto ref = refByAttempt.find(r.jobId + "|" + std::to_string(r.attempt));
                    if (ref == refByAttempt.end()) {
                        ++unmatched;
                    } else {
                        r.injected = ref->second;
                    }
                    recs.push_back(r);
                }
            }
        }

        std::sort(recs.begin(), recs.end(), [](const Rec& a, const Rec& b) {
            if (a.jobId != b.jobId) return a.jobId < b.jobId;
            return a.attempt < b.attempt;
        });

        struct Bucket {
            int64_t runs = 0, successes = 0, retries = 0, retrySuccesses = 0;
            int64_t repeatOpps = 0, repeats = 0, tokens = 0;
            double cost = 0.0;
        };
        Bucket injected, plain;

        for (size_t i = 0; i < recs.size(); ++i) {
            const Rec& r = recs[i];
            Bucket& b = r.injected ? injected : plain;
            ++b.runs;
            if (r.success) ++b.successes;
            b.tokens += r.tokens;
            b.cost += r.cost;
            if (r.attempt > 1) {
                ++b.retries;
                if (r.success) ++b.retrySuccesses;
                if (i > 0 && recs[i - 1].jobId == r.jobId &&
                    recs[i - 1].attempt == r.attempt - 1 && !recs[i - 1].failureClass.empty()) {
                    ++b.repeatOpps;
                    if (IEquals(recs[i - 1].failureClass, r.failureClass)) ++b.repeats;
                }
            }
        }

        json injectedJson = json::parse(memory_inject_detail::DumpBucket(
            "injected", injected.runs, injected.successes, injected.retries, injected.retrySuccesses,
            injected.repeatOpps, injected.repeats, injected.tokens, injected.cost));
        json plainJson = json::parse(memory_inject_detail::DumpBucket(
            "notInjected", plain.runs, plain.successes, plain.retries, plain.retrySuccesses,
            plain.repeatOpps, plain.repeats, plain.tokens, plain.cost));
        injectedJson.erase("name");
        plainJson.erase("name");

        double tokenDelta = 0.0;
        double costDelta = 0.0;
        double successDelta = 0.0;
        double repeatDelta = 0.0;
        if (injected.runs > 0 && plain.runs > 0) {
            tokenDelta = injectedJson.value("avgTokensPerRun", 0.0) - plainJson.value("avgTokensPerRun", 0.0);
            costDelta = injectedJson.value("avgCostPerRun", 0.0) - plainJson.value("avgCostPerRun", 0.0);
            successDelta = injectedJson.value("successRate", 0.0) - plainJson.value("successRate", 0.0);
            repeatDelta = injectedJson.value("failureRepeatRate", 0.0) - plainJson.value("failureRepeatRate", 0.0);
        }

        json out;
        out["ok"] = true;
        out["compareInject"] = true;
        out["jobName"] = jobName;
        out["taskqueue"] = taskqueue;
        out["since"] = since;
        out["injected"] = injectedJson;
        out["notInjected"] = plainJson;
        out["tokenDeltaPerRun"] = std::round(tokenDelta * 100.0) / 100.0;
        out["costDeltaPerRun"] = std::round(costDelta * 10000.0) / 10000.0;
        out["successRateDelta"] = std::round(successDelta * 10000.0) / 10000.0;
        out["failureRepeatRateDelta"] = std::round(repeatDelta * 10000.0) / 10000.0;
        out["runsWithoutAttemptMatch"] = unmatched;
        out["insufficientData"] = injected.runs == 0 || plain.runs == 0;
        out["injectionDefault"] = "off";
        out["note"] = "A run counts as injected only when the matching task queue attempt recorded memory_refs. "
                      "Injection stays off by default until this comparison shows a benefit.";
        return out.dump();
    } catch (const std::exception& e) {
        json out;
        out["ok"] = false;
        out["error"] = std::string("memory compare failed: ") + e.what();
        return out.dump();
    }
}

} // namespace pc
