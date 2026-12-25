#pragma once

#include "common.h"
#include "nlohmann/json.hpp"
#include <string>
#include <vector>
#include <deque>
#include <memory>
#include <mutex>
#include <functional>
#include <unordered_map>
#include <map>
#include <cstdint>

namespace pc {

struct HanchoAdapter;

// Structured representation of a single streamed JSON event from Claude, agy, or OpenCode.
struct LlmStreamEvent {
    uint64_t seq = 0;
    std::string timestamp;
    std::string rawJson;
    std::string type;          // "tool_call", "tool_result", "thinking", "message", "status", "step", "error", "usage", "other"
    std::string agentType;     // "claude", "agy", "opencode", "generic"
    std::string model;         // model name/id if present in stream
    std::string toolName;      // e.g. "view_file", "edit_file", "Bash"
    std::string toolAction;    // e.g. "Viewing file", "Editing src/gui_dashboard.cpp"
    std::string toolInput;     // arguments or parameters
    std::string content;       // thinking reasoning or assistant message text
    std::string status;        // "thinking", "calling_tool", "generating", "idle", "completed", "error"
    std::string messageId;     // Claude message.id; usage is per message, not cumulative
    std::string sessionId;     // Claude session_id / OpenCode sessionID
    std::string stopReason;    // Claude stop_reason, OpenCode step_finish reason
    std::string cwd;           // Claude system init working directory
    std::string rateLimitType; // Claude rate_limit_event: "five_hour", "seven_day", ...
    std::string rateLimitStatus; // "allowed", "rejected", ...
    double rateLimitUtilization = -1.0; // share of that window used, 0..1; -1 if unknown
    int64_t rateLimitResetsAtSec = 0;
    std::string errorClass;    // 102-1: structured class from the error object ("auth_error", "rate_limited", "provider_down"); empty if unknown
    std::string errorCode;     // error code or type from the error object (e.g. "authentication_error")
    int httpStatus = 0;        // HTTP status from the error object; 0 if absent
    uint64_t apiDurationMs = 0;   // Claude result duration_api_ms
    uint64_t numTurns = 0;        // Claude result num_turns
    uint64_t permissionDenials = 0; // Claude result permission_denials count
    uint64_t toolsOffered = 0;    // Claude system init tools count
    bool toolError = false;       // a tool_result reported an error
    bool transient = false;       // Claude partial-message chunk: updates the live state only, never stored or saved
    bool runTotal = false;        // Claude result line: its usage is the run total, not one message's
    int64_t recvEpochMs = 0;   // wall clock when the line was received (for activity durations)
    int stepIndex = 0;
    uint64_t totalTokens = 0;
    uint64_t inputTokens = 0;
    uint64_t outputTokens = 0;
    uint64_t thinkingTokens = 0;
    uint64_t cacheReadTokens = 0;
    uint64_t cacheWriteTokens = 0;
    double costUsd = 0.0;
    // Claude sub-agents (Agent tool). A sub-agent line carries parentToolUseId and agentId.
    std::string toolUseId;       // tool_use id of a tool_call, or the tool_use a tool_result answers
    std::string parentToolUseId; // tool_use id of the Agent call that a sub-agent line belongs to
    std::string agentId;         // sub-agent id (task_id), on sub-agent lines and task events
    std::string subagentType;    // e.g. "general-purpose"
    std::string taskDescription; // sub-agent description
    std::string taskStatus;      // task_notification status: "completed", "failed", "killed", ...
    uint64_t taskTokens = 0;     // task_notification usage.total_tokens
    uint64_t taskToolUses = 0;   // task_notification usage.tool_uses
    uint64_t taskDurationMs = 0; // task_notification usage.duration_ms
    // Lazily parsed toolInput JSON shared by DescribeLlmActivity / event normalization.
    mutable std::shared_ptr<const nlohmann::json> parsedToolInput_;
};

// One sub-agent of a Claude run, started by an Agent tool call (task_started) and ended by
// task_notification. Lines it emits (parent_tool_use_id set) update this entry only.
struct LlmSubagentState {
    std::string id;                  // task_id (same as agent_id)
    std::string toolUseId;           // the Agent tool_use that started it
    std::string parentAgentId;       // agent whose line held that Agent tool_use; empty for the root agent
    std::string subagentType;
    std::string description;
    std::string status = "running";  // "running", then task_notification status ("completed", ...)
    int64_t startedEpochMs = 0;
    int64_t endedEpochMs = 0;
    uint64_t totalTokens = 0;
    int toolUses = 0;
    std::string activity;            // same kinds as LlmAgentState::activity
    std::string activityTarget;
};

// Summary state of an LLM agent process
struct LlmAgentState {
    std::string agentType;      // "claude", "agy", "opencode", or empty
    std::string model;          // model name/id if present in stream
    std::string status = "idle"; // "idle", "thinking", "calling_tool", "generating", "completed", "error"
    std::string currentTool;
    std::string currentToolAction;
    std::string lastThought;
    std::string lastMessage;
    std::string lastError;
    std::string sessionId;
    std::string stopReason;
    std::string cwd;
    int toolCalls = 0;
    int toolErrors = 0;
    std::map<std::string, int> toolCounts;
    uint64_t toolsOffered = 0;
    uint64_t numTurns = 0;
    uint64_t apiDurationMs = 0;
    uint64_t permissionDenials = 0;
    std::string rateLimitType;
    std::string rateLimitStatus;
    double rateLimitUtilization = -1.0;
    int64_t rateLimitResetsAtSec = 0;
    // What the agent is doing now, in plain terms (see DescribeLlmActivity).
    std::string activity;          // "read", "edit", "search", "command", "web", "subagent", "plan", "tool",
                                   // "thinking", "replying", "waiting_model", "done", "error", or empty
    std::string activityTarget;    // file, command, pattern, URL, ...
    int64_t activitySinceEpochMs = 0;
    std::vector<LlmSubagentState> subagents;  // Claude sub-agents, oldest first
    int stepCount = 0;
    int eventCount = 0;
    uint64_t totalTokens = 0;
    double costUsd = 0.0;
    std::string streamFilePath;
    std::string supervisorNotes;
    std::string supervisorGoal;
    std::string updatedAt;
};

// Auto-detect agent type ("claude", "agy", "opencode") from command line or process name.
std::string DetectAgentType(const std::string& commandLine, const std::string& name = "");

// Parse a single raw JSON line emitted by claude, agy, or opencode.
// Returns true if successfully parsed as a JSON event.
// 102-1: maps a structured HTTP status / error code to a failure class. Returns "" when unknown.
std::string ClassifyLlmErrorStructured(int httpStatus, const std::string& errorCode);

bool ParseLlmStreamLine(const std::string& line, const std::string& defaultAgentType, LlmStreamEvent& outEvent);

// Parse a raw JSON line into events. Per agent, the line is split into events by its own format:
//  - "claude": "assistant" / "user" lines carry several content blocks, one event per block.
//  - "opencode": one tool_use line gives a tool_call and, once finished, a tool_result.
// All other lines and agents yield at most one event via ParseLlmStreamLine.
// Returns false if the line is not a JSON object.
bool ParseLlmStreamLines(const std::string& line, const std::string& defaultAgentType, std::vector<LlmStreamEvent>& outEvents);

// Format events as JSON array or human-readable summary
std::string LlmEventsToJson(const std::vector<LlmStreamEvent>& events, const LlmAgentState& state);
nlohmann::json LlmSubagentsToJsonObject(const std::vector<LlmSubagentState>& subagents);
// The sub-agent list as a JSON array (used by LlmEventsToJson and the IPC agent state).
std::string LlmSubagentsToJson(const std::vector<LlmSubagentState>& subagents);

std::string LlmEventsToSummary(const std::vector<LlmStreamEvent>& events, const LlmAgentState& state);

// Classify an event into a plain activity kind (see LlmAgentState::activity) and its target
// (file path, command line, search pattern, URL, ...). Returns false for events that do not
// start an activity (usage, status, step, other).
bool DescribeLlmActivity(const LlmStreamEvent& ev, std::string& kind, std::string& target);

// Parsed view of LlmStreamEvent::toolInput, parsed at most once per event.
const nlohmann::json& ParsedLlmToolInput(const LlmStreamEvent& ev);

// The "description" the agent gave for a tool call, e.g. why a Bash command runs. Empty when none,
// and for subagents (their target already is the description).
std::string DescribeLlmNote(const LlmStreamEvent& ev);

// Human-readable usage summary (tokens / cache / cost) for one event. Empty if no usage data.
std::string LlmEventUsageText(const LlmStreamEvent& ev);

// Process-wide token usage history used for dashboard graphs.
struct LlmUsagePoint {
    int64_t epochSec = 0;
    uint64_t inputTokens = 0;
    uint64_t outputTokens = 0;
    uint64_t thinkingTokens = 0;
    uint64_t cacheReadTokens = 0;
    uint64_t cacheWriteTokens = 0;
    uint64_t totalTokens = 0;
    double costUsd = 0.0;
    std::string agentType;
    std::string model;
    // Who ran the job: "agent", "consult" (escalate proxy answer), or "" when not known.
    std::string role;
    // Card the job belongs to, or "" when none.
    std::string cardId;
};

// OpenCode's JSON stream has no model. Its log (opencode.log) has one line per model call:
//   message=stream providerID=P modelID=M session.id=S small=false agent=build ...
// Returns "P/M" from the last such line of sessionId (any session when empty), or "".
// small=true lines (the title model) are skipped.
std::string FindOpenCodeModelInLog(const std::string& logText, const std::string& sessionId);

void RecordLlmUsagePoint(int64_t epochSec, const LlmUsagePoint& point);
std::vector<LlmUsagePoint> GetLlmUsageHistory(int64_t sinceEpochSec);
// Points from usage_history.jsonl with sinceEpochSec <= epochSec < untilEpochSec (file, not memory).
std::vector<LlmUsagePoint> ReadUsageHistoryFile(int64_t sinceEpochSec, int64_t untilEpochSec);
void SetUsageHistoryPersistence(bool enabled);
bool IsUsageHistoryPersistence();

constexpr int64_t kUsageDiskRetentionSec = 30 * 24 * 60 * 60; // 30 days (U0 on disk; older than the round time is per-day)

// Long-term daily LLM usage aggregation record (U1, schema: hancho.usage.day/1).
// Persisted in usage/daily/<YYYY-MM>.jsonl as an append-log of deltas.
struct LlmDailyUsageRecord {
    std::string schema = "hancho.usage.day/1";
    std::string date;        // "YYYY-MM-DD" local date
    int tzOffsetMin = 0;     // local timezone offset in minutes from UTC
    std::string engine;      // agentType ("claude", "agy", "opencode", etc.)
    std::string model;
    std::string role;        // "agent", "consult", or "" (unknown; records written before role existed)
    std::string cardId;      // card the job belongs to, or "" (none / unknown)
    uint64_t inputTokens = 0;
    uint64_t outputTokens = 0;
    uint64_t thinkingTokens = 0;
    uint64_t cacheReadTokens = 0;
    uint64_t cacheWriteTokens = 0;
    uint64_t totalTokens = 0;
    double costUsd = 0.0;
    bool costKnown = true;
    uint64_t runs = 0;
    int64_t firstEpochSec = 0;
    int64_t lastEpochSec = 0;
};

// Serialization / parsing helpers for U1 records.
nlohmann::json DailyUsageRecordToJson(const LlmDailyUsageRecord& rec);
bool ParseDailyUsageRecordJson(const nlohmann::json& j, LlmDailyUsageRecord& out);

// Prune logs/usage_history.jsonl dropping lines older than retentionSec (default 7 days).
void PruneUsageHistory(int64_t retentionSec = kUsageDiskRetentionSec, int64_t nowSec = 0);

// Local time "HH:MM" at which disk usage history older than that point is rounded to whole days.
// Default "05:00". SetUsageRoundTime returns false (and keeps the current value) for invalid input.
bool SetUsageRoundTime(const std::string& hhmm);
std::string GetUsageRoundTime();

// Persistence of daily delta logs (usage/daily/<YYYY-MM>.jsonl). On by default.
void SetDailyUsagePersistence(bool enabled);
bool IsDailyUsagePersistence();

// Directory and path helpers for daily usage logs.
std::wstring GetDailyUsageDirWide();
std::wstring GetDailyUsagePathWide(const std::string& yearMonth);

// Query options for daily LLM usage stats (U1).
struct LlmUsageStatsOptions {
    std::string since;   // "YYYY-MM-DD", "YYYY-MM", "today", "24h", "7d", "30d", etc.
    std::string until;   // "YYYY-MM-DD", "YYYY-MM", "today", etc.
    std::string groupBy; // "day", "month", "engine", "model", "role", or "" (default: date x engine x model x role x card)
};

struct LlmUsageStatsGroup {
    std::string key;     // the grouping key value (date, month, engine, model, or role)
    std::string date;    // set if grouped by day
    std::string month;   // set if grouped by month
    std::string engine;  // set if grouped by engine
    std::string model;   // set if grouped by model
    std::string role;    // set if grouped by role ("(unknown)" for records without one)
    uint64_t inputTokens = 0;
    uint64_t outputTokens = 0;
    uint64_t thinkingTokens = 0;
    uint64_t cacheReadTokens = 0;
    uint64_t cacheWriteTokens = 0;
    uint64_t totalTokens = 0;
    double costUsd = 0.0;
    bool costKnown = true;
    uint64_t runs = 0;
    int64_t firstEpochSec = 0;
    int64_t lastEpochSec = 0;
};

struct LlmUsageStatsResult {
    bool ok = true;
    std::string error;
    std::string since;
    std::string until;
    std::string groupBy;
    std::vector<LlmDailyUsageRecord> records; // hancho.usage.day/1 (when groupBy is empty or date x engine x model)
    std::vector<LlmUsageStatsGroup> groups;   // when groupBy is "day", "month", "engine", "model"
    // Grand totals:
    uint64_t totalInputTokens = 0;
    uint64_t totalOutputTokens = 0;
    uint64_t totalThinkingTokens = 0;
    uint64_t totalCacheReadTokens = 0;
    uint64_t totalCacheWriteTokens = 0;
    uint64_t totalTokens = 0;
    double totalCostUsd = 0.0;
    bool costKnown = true;
    uint64_t totalRuns = 0;
    int64_t firstEpochSec = 0;
    int64_t lastEpochSec = 0;
};

// Reads usage/daily/<YYYY-MM>.jsonl files, sums deltas with the same (date, engine, model),
// and returns unified hancho.usage.day/1 records.
std::vector<LlmDailyUsageRecord> ReadDailyUsageSummary(const std::string& since = "", const std::string& until = "");

// Evaluates usage stats with filtering and optional grouping (day, month, engine, model).
LlmUsageStatsResult QueryUsageStats(const LlmUsageStatsOptions& options);

// Serializes LlmUsageStatsResult into JSON (matching doc/obsoleted/design-v3.md 3.6.1).
nlohmann::json UsageStatsResultToJson(const LlmUsageStatsResult& res);

// Formats LlmUsageStatsResult as human-readable table for CLI stdout.
std::string FormatUsageStatsTable(const LlmUsageStatsResult& res);

// Formats LlmUsageStatsResult as CSV text.
std::string FormatUsageStatsCsv(const LlmUsageStatsResult& res);

// Result of compacting monthly daily usage logs.
struct LlmUsageCompactResult {
    bool ok = true;
    std::string error;
    int filesProcessed = 0;
    int filesCompacted = 0;
    uint64_t linesBefore = 0;
    uint64_t linesAfter = 0;
    uint64_t bytesSaved = 0;
};

// Compacts usage/daily/<yearMonth>.jsonl (or all months if yearMonth is empty).
// Aggregates deltas within each month into 1 line per (date x engine x model),
// writing to a temp file and replacing atomically.
LlmUsageCompactResult CompactDailyUsage(const std::string& yearMonth = "");

// Events kept per stream tracker. -1 keeps them all (until memory runs out); otherwise the value
// is kept within [kMinLlmMaxEvents, kMaxLlmMaxEvents], and any other value (0, other negatives)
// becomes kMinLlmMaxEvents. Applies to every running process at its next event.
constexpr int64_t kDefaultLlmMaxEvents = 2000;
constexpr int64_t kMinLlmMaxEvents = 100;
constexpr int64_t kMaxLlmMaxEvents = 100000;
int64_t ClampLlmMaxEvents(int64_t requested);
void SetLlmMaxEvents(int64_t requested);
int64_t GetLlmMaxEvents();
uint64_t GetLlmUsageRecordCalls();

// Thread-safe tracker that ingests raw output chunks, extracts JSONL lines,
// persists them to logs/proc_<id>_<name>_stream.jsonl, and maintains the current state.
class LlmStreamTracker {
public:
    LlmStreamTracker();
    ~LlmStreamTracker();

    void Init(int processId, const std::string& agentType, const std::string& streamFilePath,
              const std::string& supervisorNotes = "", const std::string& supervisorGoal = "",
              const std::string& defaultModel = "", const std::string& jobId = "", int attempt = 0);

    // Ingests raw chunks from process stdout (pipe or ConPTY)
    void IngestChunk(const char* data, size_t len);

    // Ingests one already-normalized hancho.event/1 line (HANCHO_EVENT_PIPE). Missing outer fields
    // are filled in and the event is appended to <log>.events.jsonl.
    void IngestExternalEventLine(const std::string& line);

    // Update supervisor context
    void UpdateSupervisorInfo(const std::string& notes, const std::string& goal);

    // Usage attribution for the records this job writes (role / cardId; see LlmUsagePoint).
    void SetUsageContext(const std::string& role, const std::string& cardId);

    // Query state and events
    LlmAgentState GetState() const;
    std::vector<LlmStreamEvent> GetEvents(int tail = 20, const std::string& typeFilter = "", uint64_t sinceSeq = 0) const;
    std::string GetEventsJson(int tail = 20, const std::string& typeFilter = "", uint64_t sinceSeq = 0) const;
    std::string GetEventsSummary(int tail = 20, const std::string& typeFilter = "") const;
    std::string GetEventsRawJsonl(int tail = 20) const;

    bool HasEvents() const;
    uint64_t EventCount() const;

    using OnNormalizedEventCallback = std::function<void()>;
    void SetOnNormalizedEventCallback(OnNormalizedEventCallback cb);

private:
    // Token counts of one usage object, used as the baseline for the next delta.
    struct UsageBaseline {
        uint64_t total = 0;
        uint64_t input = 0;
        uint64_t output = 0;
        uint64_t thinking = 0;
        uint64_t cacheRead = 0;
        uint64_t cacheWrite = 0;
    };

    void ProcessLine(const std::string& line);
    void AppendNormalizedEvent(const LlmStreamEvent& ev);
    void AppendAdapterEvent(const LlmStreamEvent& ev, const std::string& kind, nlohmann::json data,
                            uint64_t rawLine);
    void IngestAdapterLine(const std::string& line, uint64_t rawLine);
    void WriteAdapterLine(const std::string& line);
    struct AdapterProcess;
    bool StartAdapterProcess();
    void StopAdapterProcess();
    void ApplyEvent(LlmStreamEvent& ev, const std::string& line);
    void ApplyPartialEvent(LlmStreamEvent& ev);
    void ApplyActivity(const LlmStreamEvent& ev);
    // Claude baseline for one message id (created on first use, bounded by kMaxTrackedMessages).
    UsageBaseline& MessageBaselineLocked(const std::string& messageId);
    // The sub-agent entry for an id or tool_use id, created when missing (bounded by kMaxSubagents).
    LlmSubagentState& SubagentEntryLocked(const std::string& agentId, const std::string& toolUseId, int64_t nowMs);
    bool AnySubagentRunningLocked() const;
    // Which agent issued a tool_use (its agent id, empty for the root agent). An Agent call's owner
    // is the parent of the sub-agent it starts. Bounded by kMaxToolUseOwners.
    void RecordToolUseOwnerLocked(const std::string& toolUseId, const std::string& agentId);
    std::string ParentAgentIdLocked(const std::string& toolUseId) const;

    mutable std::mutex mutex_;
    OnNormalizedEventCallback onNormalizedEvent_;
    int processId_ = 0;
    std::string agentType_;
    std::string jobId_;
    std::string usageRole_;
    std::string usageCardId_;
    int attempt_ = 0;
    std::string conversationId_;
    uint64_t lastAgyModelProbeMs_ = 0;
    uint64_t lastOpenCodeModelProbeMs_ = 0;
    bool wantAgyModelProbe_ = false;
    bool wantOpenCodeModelProbe_ = false;
    std::string openCodeProbeSessionId_;
    uint64_t agyProbeNotBeforeMs_ = 0;
    uint64_t openCodeProbeNotBeforeMs_ = 0;
    uint32_t agyProbeBackoffMs_ = 1000;
    uint32_t openCodeProbeBackoffMs_ = 1000;
    int agyProbeAttempts_ = 0;
    int openCodeProbeAttempts_ = 0;
    std::string lastOpenCodeProbeSid_;
    std::vector<LlmUsagePoint> pendingUsage_;  // recorded by IngestChunk after releasing mutex_
    std::string streamFilePath_;
    std::wstring streamFilePathWide_;
    std::wstring eventsFilePathWide_;
    BufferedLogAppender streamAppender_;
    BufferedLogAppender eventsAppender_;
    std::mutex ioMutex_;
    std::string pendingStreamBytes_;
    std::string pendingEventsBytes_;
    uint64_t streamLineNo_ = 0;
    std::shared_ptr<HanchoAdapter> adapter_;
    std::unique_ptr<AdapterProcess> adapterProcess_;
    bool suppressNormalizedWrite_ = false;
    std::string lineBuffer_;
    bool discardingLine_ = false;
    std::deque<LlmStreamEvent> events_;
    LlmAgentState state_;
    uint64_t nextSeq_ = 1;
    // Claude usage is per message: each message id keeps its own baseline, so lines of other
    // messages (sub-agents) in between do not reset it and the same usage is not counted twice.
    std::unordered_map<std::string, UsageBaseline> messageBaselines_;
    std::deque<std::string> messageBaselineOrder_;  // insertion order, for the size cap
    std::unordered_map<std::string, std::string> toolUseOwners_;  // tool_use id -> issuing agent id
    std::deque<std::string> toolUseOwnerOrder_;                   // insertion order, for the size cap
    UsageBaseline lastUsage_;                       // baseline for the other agents' usage
    double lastUsageCost_ = 0.0;
    std::string partialTextType_;   // "thinking" or "message": the block whose chunks are in partialText_
    std::string partialText_;       // head of the streamed text of the current block (only the head is shown)
    // Claude usage already counted, per message, compared with the run total of the result line.
    uint64_t countedInput_ = 0;
    uint64_t countedOutput_ = 0;
    uint64_t countedThinking_ = 0;
    uint64_t countedCacheRead_ = 0;
    uint64_t countedCacheWrite_ = 0;
    static constexpr size_t kMaxPartialTextBytes = 1024;
    // A result arrived while a sub-agent was still running: the run ends with that sub-agent.
    bool resultPending_ = false;
    bool loggedAllocFailure_ = false;  // the bad_alloc note is written once per tracker
    static constexpr size_t kMaxTrackedMessages = 1024;
    // Large on purpose: a finished branch's summary row must survive in the monitor. Only past this
    // count is the oldest finished sub-agent dropped.
    static constexpr size_t kMaxSubagents = 4096;
    static constexpr size_t kMaxToolUseOwners = 4096;
    static constexpr uint64_t kAgyModelProbeIntervalMs = 5000;
    static constexpr uint64_t kOpenCodeModelProbeIntervalMs = 1000;
    static constexpr uint32_t kModelProbeMaxBackoffMs = 30000;
    static constexpr int kModelProbeMaxAttempts = 20;
    // Claude tool_result lines (file contents etc.) routinely exceed 64KB.
    static constexpr size_t kMaxLineBytes = 16 * 1024 * 1024;
};

} // namespace pc
