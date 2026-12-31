#ifndef HANCHO_TEST_VIRTUAL_CHANGES_ONLY
#include "ipc_server.h"
#include "ipc_framing.h"
#include "bt_manager.h"
#include "bt_templates.h"
#include "behavior_tree_internal.h"
#include "chain_guard.h"
#include "llm_config.h"
#include "common.h"
#include "event_schema.h"
#include "ipmsg.h"
#include "ipmsg_handler.h"
#include "llm_stream.h"
#include "memory_record.h"
#include "memory_search.h"
#include "output_digest.h"
#include "power.h"
#include "remote_hosts.h"
#include "routine.h"
#include "routine_schedule.h"
#include "task_lineage_view.h"
#include "triage.h"
#include "triage_manager.h"
#include "translation_store.h"
#include "permit_draft.h"
#include "webui_server.h"
#include "nlohmann/json.hpp"
#include <atomic>
#include <chrono>
#include <ctime>
#include <functional>
#include <fstream>
#include <regex>
#include <sstream>
#include <cctype>
#include <map>
#include <set>
#include <unordered_map>
#include <cstddef>

namespace pc {

constexpr UINT WM_PC_IPC_EVENT = WM_APP + 101;

// 093-5 (defined below): shared by routine_ask and triage's update_routine handler.
static std::string HandleRoutineAsk(RoutineManager& routines, BtManager* btm,
                                    TaskQueueManager* tqm, const std::string& requestText,
                                    const std::string& requestedName, const std::string& cwd,
                                    const std::string& scope, const std::string& by,
                                    int timeoutMs);

// Shared by the routine_run IPC action and triage's routine_stale_failure retry handler.
static std::string HandleRoutineRun(RoutineManager& routines, BtManager* btm,
                                    TaskQueueManager& tqm, TriageManager* triage,
                                    const std::string& name, const std::string& cwd,
                                    const std::string& taskId, const std::string& originRaw,
                                    const std::string& originJson, bool wait, int timeoutMs,
                                    const std::string& trigger = std::string());

// Returns the newest run record with its live BT state and finalizes it when the BT has ended.
static nlohmann::json RefreshRoutineLastRun(RoutineManager& routines, TriageManager* triage, BtManager* btm,
                                            TaskQueueManager& tqm, const std::string& name,
                                            const std::string& cwd);

std::string SnapshotToJson(const ProcessSnapshot& s, bool full) {
    std::vector<std::string> fields;
    auto add = [&fields](const std::string& field) { fields.push_back(field); };
    auto str = [](const char* key, const std::string& value) {
        return std::string("\"") + key + "\":\"" + JsonEscape(value) + "\"";
    };
    auto num = [](const char* key, auto value) {
        return std::string("\"") + key + "\":" + std::to_string(value);
    };
    add(num("id", s.id));
    add(str("name", s.name));
    if (full) add(str("command", s.commandLine));
    add(str("cwd", s.workingDir));
    add(str("mode", ExecModeToString(s.mode)));
    add(str("state", ProcStateToString(s.state)));
    add(num("pid", s.rootPid));
    add(num("exit_code", s.exitCode));
    add(str("start_time", s.startTimeStr));
    add(str("end_time", s.endTimeStr));
    add(str("estimated_end_time", s.estimatedEndTimeStr));
    add(num("elapsed_ms", s.elapsedMs));
    add(str("elapsed_str", FormatDurationSec(s.elapsedMs)));
    add(num("cpu_time_ms", s.cpuTimeMs));
    add(str("cpu_time_str", FormatUptimeHMS(s.cpuTimeMs)));
    add(str("uptime_str", FormatUptimeHMS(s.elapsedMs)));
    add(num("idle_ms", s.idleMs));
    add(num("timeout_sec", s.timeoutSec));
    add(num("idle_timeout_sec", s.idleTimeoutSec));
    add(num("idle_first_event_sec", s.idleFirstEventSec));
    add(num("tree_procs", s.treeProcessCount));
    add(num("memory_bytes", s.treeMemoryBytes));
    add(str("memory_str", FormatBytes(s.treeMemoryBytes)));
    add(num("total_bytes_read", s.totalBytesRead));
    if (full) {
        add(str("log_file", s.logFilePath));
        add(str("done_file", s.doneFilePath));
        add(str("last_line", s.lastLinePreview));
    }
    add(str("job_key", s.jobKey));
    add(num("job_id", s.jobId));
    add(num("attempt", s.attemptN));
    add(str("engine", s.agentType));
    add(str("agent_type", s.agentType));
    if (full) {
        add(str("agent_status", s.agentStatus));
        add(str("current_tool", s.currentTool));
        add(str("current_tool_action", s.currentToolAction));
        add(str("last_thought", s.lastThought));
        add(str("last_message", s.lastMessage));
    }
    add(num("step_count", s.stepCount));
    add(num("stream_event_count", s.streamEventCount));
    if (full) {
        add(str("stream_file", s.streamFilePath));
        add(str("supervisor_notes", s.supervisorNotes));
        add(str("supervisor_goal", s.supervisorGoal));
    }
    std::string out = "{";
    for (size_t i = 0; i < fields.size(); ++i) {
        if (i) out += ",";
        out += fields[i];
    }
    out += "}";
    return out;
}

// --- list revisions --------------------------------------------------------------
// The dashboard asks `list` with since_revision. Fields that change while a process runs
// (times, CPU, memory, counters) are sent as a field delta per process. Any other change
// (process added or removed, state, name, paths, ...) makes the answer a full list.
// Values only: the core sends numbers and states, and clients format them for display. Keys
// ending in "_str" are display text, so they are never recorded or sent as deltas.
// Native copies of the fields compared by the list revision check (every field of
// SnapshotFullValue except the volatile ones and the display-only *_str keys).
struct ListStableFields {
    int id = 0;
    std::string name;
    std::string commandLine;
    std::string workingDir;
    ExecMode mode = ExecMode::Pipe;
    ProcState state = ProcState::Running;
    DWORD rootPid = 0;
    DWORD exitCode = STILL_ACTIVE;
    std::string startTimeStr;
    std::string endTimeStr;
    std::string estimatedEndTimeStr;
    int timeoutSec = 0;
    int idleTimeoutSec = 0;
    int idleFirstEventSec = 0;
    std::string logFilePath;
    std::string doneFilePath;
    std::string jobKey;
    int jobId = 0;
    int attemptN = 0;
    std::string agentType;
    std::string streamFilePath;
    std::string supervisorNotes;
    std::string supervisorGoal;

    bool operator==(const ListStableFields& o) const {
        return id == o.id && name == o.name && commandLine == o.commandLine &&
               workingDir == o.workingDir && mode == o.mode && state == o.state &&
               rootPid == o.rootPid && exitCode == o.exitCode &&
               startTimeStr == o.startTimeStr && endTimeStr == o.endTimeStr &&
               estimatedEndTimeStr == o.estimatedEndTimeStr && timeoutSec == o.timeoutSec &&
               idleTimeoutSec == o.idleTimeoutSec && idleFirstEventSec == o.idleFirstEventSec &&
               logFilePath == o.logFilePath && doneFilePath == o.doneFilePath &&
               jobKey == o.jobKey && jobId == o.jobId && attemptN == o.attemptN &&
               agentType == o.agentType && streamFilePath == o.streamFilePath &&
               supervisorNotes == o.supervisorNotes && supervisorGoal == o.supervisorGoal;
    }
};

struct ListVolatileFieldsSnapshot {
    uint64_t elapsedMs = 0;
    uint64_t cpuTimeMs = 0;
    uint64_t idleMs = 0;
    uint64_t treeMemoryBytes = 0;
    uint64_t totalBytesRead = 0;
    int streamEventCount = 0;
    int stepCount = 0;
    uint32_t treeProcessCount = 0;
    std::string lastLinePreview;
    std::string lastThought;
    std::string lastMessage;
    std::string currentTool;
    std::string currentToolAction;
    std::string agentStatus;

    bool operator==(const ListVolatileFieldsSnapshot& o) const {
        return elapsedMs == o.elapsedMs && cpuTimeMs == o.cpuTimeMs && idleMs == o.idleMs &&
               treeMemoryBytes == o.treeMemoryBytes && totalBytesRead == o.totalBytesRead &&
               streamEventCount == o.streamEventCount && stepCount == o.stepCount &&
               treeProcessCount == o.treeProcessCount && lastLinePreview == o.lastLinePreview &&
               lastThought == o.lastThought && lastMessage == o.lastMessage &&
               currentTool == o.currentTool && currentToolAction == o.currentToolAction &&
               agentStatus == o.agentStatus;
    }
};

static ListStableFields MakeListStable(const ProcessSnapshot& s) {
    ListStableFields f;
    f.id = s.id;
    f.name = s.name;
    f.commandLine = s.commandLine;
    f.workingDir = s.workingDir;
    f.mode = s.mode;
    f.state = s.state;
    f.rootPid = s.rootPid;
    f.exitCode = s.exitCode;
    f.startTimeStr = s.startTimeStr;
    f.endTimeStr = s.endTimeStr;
    f.estimatedEndTimeStr = s.estimatedEndTimeStr;
    f.timeoutSec = s.timeoutSec;
    f.idleTimeoutSec = s.idleTimeoutSec;
    f.idleFirstEventSec = s.idleFirstEventSec;
    f.logFilePath = s.logFilePath;
    f.doneFilePath = s.doneFilePath;
    f.jobKey = s.jobKey;
    f.jobId = s.jobId;
    f.attemptN = s.attemptN;
    f.agentType = s.agentType;
    f.streamFilePath = s.streamFilePath;
    f.supervisorNotes = s.supervisorNotes;
    f.supervisorGoal = s.supervisorGoal;
    return f;
}

static ListVolatileFieldsSnapshot MakeListVolatile(const ProcessSnapshot& s) {
    ListVolatileFieldsSnapshot f;
    f.elapsedMs = s.elapsedMs;
    f.cpuTimeMs = s.cpuTimeMs;
    f.idleMs = s.idleMs;
    f.treeMemoryBytes = s.treeMemoryBytes;
    f.totalBytesRead = s.totalBytesRead;
    f.streamEventCount = s.streamEventCount;
    f.stepCount = s.stepCount;
    f.treeProcessCount = s.treeProcessCount;
    f.lastLinePreview = s.lastLinePreview;
    f.lastThought = s.lastThought;
    f.lastMessage = s.lastMessage;
    f.currentTool = s.currentTool;
    f.currentToolAction = s.currentToolAction;
    f.agentStatus = s.agentStatus;
    return f;
}

static nlohmann::json ListVolatileJson(const ListVolatileFieldsSnapshot& f) {
    nlohmann::json j = nlohmann::json::object();
    j["elapsed_ms"] = f.elapsedMs;
    j["cpu_time_ms"] = f.cpuTimeMs;
    j["idle_ms"] = f.idleMs;
    j["memory_bytes"] = f.treeMemoryBytes;
    j["total_bytes_read"] = f.totalBytesRead;
    j["stream_event_count"] = f.streamEventCount;
    j["step_count"] = f.stepCount;
    j["tree_procs"] = f.treeProcessCount;
    j["last_line"] = f.lastLinePreview;
    j["last_thought"] = f.lastThought;
    j["last_message"] = f.lastMessage;
    j["current_tool"] = f.currentTool;
    j["current_tool_action"] = f.currentToolAction;
    j["agent_status"] = f.agentStatus;
    return j;
}

struct ListRecord {
    ListStableFields stable;
    ListVolatileFieldsSnapshot vol;
    uint64_t volRev = 0;    // revision at which vol last changed
};

static std::mutex g_listMutex;                    // guards the three values below
static std::map<int, ListRecord> g_listRecords;
static uint64_t g_listRev = 0;                    // bumped on every change
static uint64_t g_listStructRev = 0;              // last change that was not volatile

// Same fields and values as SnapshotToJson(s, true), built as a json object directly.
// Keep this field list in step with SnapshotToJson. The display-only *_str fields are not
// recorded by the revision check and are no longer formatted here.
[[maybe_unused]] static nlohmann::json SnapshotFullValue(const ProcessSnapshot& s) {
    nlohmann::json j = nlohmann::json::object();
    j["id"] = s.id;
    j["name"] = s.name;
    j["command"] = s.commandLine;
    j["cwd"] = s.workingDir;
    j["mode"] = ExecModeToString(s.mode);
    j["state"] = ProcStateToString(s.state);
    j["pid"] = s.rootPid;
    j["exit_code"] = s.exitCode;
    j["start_time"] = s.startTimeStr;
    j["end_time"] = s.endTimeStr;
    j["estimated_end_time"] = s.estimatedEndTimeStr;
    j["elapsed_ms"] = s.elapsedMs;
    j["cpu_time_ms"] = s.cpuTimeMs;
    j["idle_ms"] = s.idleMs;
    j["timeout_sec"] = s.timeoutSec;
    j["idle_timeout_sec"] = s.idleTimeoutSec;
    j["idle_first_event_sec"] = s.idleFirstEventSec;
    j["tree_procs"] = s.treeProcessCount;
    j["memory_bytes"] = s.treeMemoryBytes;
    j["total_bytes_read"] = s.totalBytesRead;
    j["log_file"] = s.logFilePath;
    j["done_file"] = s.doneFilePath;
    j["last_line"] = s.lastLinePreview;
    j["job_key"] = s.jobKey;
    j["job_id"] = s.jobId;
    j["attempt"] = s.attemptN;
    j["engine"] = s.agentType;
    j["agent_type"] = s.agentType;
    j["agent_status"] = s.agentStatus;
    j["current_tool"] = s.currentTool;
    j["current_tool_action"] = s.currentToolAction;
    j["last_thought"] = s.lastThought;
    j["last_message"] = s.lastMessage;
    j["step_count"] = s.stepCount;
    j["stream_event_count"] = s.streamEventCount;
    j["stream_file"] = s.streamFilePath;
    j["supervisor_notes"] = s.supervisorNotes;
    j["supervisor_goal"] = s.supervisorGoal;
    return j;
}

// Compares the current processes with the stored records and bumps the revisions.
// Caller holds g_listMutex.
static void ListRecordsUpdate(const std::vector<ProcessSnapshot>& snaps) {
    std::set<int> present;
    for (const auto& s : snaps) {
        present.insert(s.id);
        ListStableFields stable = MakeListStable(s);
        ListVolatileFieldsSnapshot vol = MakeListVolatile(s);
        auto found = g_listRecords.find(s.id);
        if (found == g_listRecords.end()) {
            ListRecord rec;
            rec.stable = std::move(stable);
            rec.vol = std::move(vol);
            rec.volRev = ++g_listRev;
            g_listStructRev = g_listRev;
            g_listRecords.emplace(s.id, std::move(rec));
            continue;
        }
        ListRecord& rec = found->second;
        if (!(rec.stable == stable)) {
            rec.stable = std::move(stable);
            rec.vol = std::move(vol);
            rec.volRev = ++g_listRev;
            g_listStructRev = g_listRev;
        } else if (!(rec.vol == vol)) {
            rec.vol = std::move(vol);
            rec.volRev = ++g_listRev;
        }
    }
    for (auto it = g_listRecords.begin(); it != g_listRecords.end();) {
        if (present.count(it->first) == 0) {
            it = g_listRecords.erase(it);
            g_listStructRev = ++g_listRev;
        } else {
            ++it;
        }
    }
}


// Task-group / direction rows in the task list have ids "direction:<dirId>" or legacy "group:<treeId>";
// the behavior tree manager keys trees by the bare btId, so strip prefixes or resolve direction->btId.
static std::string StripGroupRowPrefix(const std::string& id) {
    return id.rfind("group:", 0) == 0 ? id.substr(6) : id;
}

static std::string StripDirectionRowPrefix(const std::string& id) {
    return id.rfind("direction:", 0) == 0 ? id.substr(10) : id;
}

static bool IsDirectionOrDirId(const std::string& id) {
    return id.rfind("direction:", 0) == 0 || id.rfind("dir_", 0) == 0;
}

static std::string AsciiLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// A task group waiting for a decision is reported as "waitForLLM(SV)", "waitForLLM(Auto)"
// or "waitingForUser". "waiting" and the legacy "waitingForLlm" filter match both LLM wait
// states so old queries keep finding the escalation rows.
static bool TaskGroupStateMatches(const std::string& filter, const std::string& state) {
    if (filter.empty()) return true;
    const std::string f = AsciiLower(filter);
    const std::string s = AsciiLower(state);
    if (f == s) return true;
    const bool llmWait = s == "waitforllm(sv)" || s == "waitforllm(auto)" || s == "waitingforllm";
    if (f == "waitingforllm") return llmWait;
    if (f == "waiting" || f == "awaiting" || f == "awaiting_decision" || f == "awaitingdecision") {
        return llmWait || s == "waitingforuser" || s == "paused";
    }
    return false;
}

// Virtual rows: behavior-tree group/direction rows and provisional planned rows. They are derived
// from the live trees on each query and are not stored queue jobs, so taskqueue_list builds them
// here, and taskqueue_changes ships them as versioned upserts plus tombstones (see below).
static nlohmann::json BuildVirtualRowsJson(BtManager* btm, TaskQueueManager& tqm,
                                           const std::string& tqFilter, const std::string& stateFilter,
                                           const std::string& btFilter) {
    nlohmann::json rows = nlohmann::json::array();
    if (!btm) return rows;
    BtRemainingInfo info = btm->GetRemainingInfo();
    std::unordered_map<std::string, const TaskGroupInfo*> groupByBt;
    for (const auto& g : info.groups) {
        groupByBt[g.id] = &g;
        // A closed or explicitly forced direction is terminal: a failed BT it belonged to is
        // only a leftover, so do not publish a live virtual row over the recorded state.
        if (!g.directionId.empty()) {
            nlohmann::json dirRecord;
            if (tqm.DirectionGet(g.directionId, dirRecord) && dirRecord.is_object() &&
                ((dirRecord.contains("closed") && dirRecord["closed"].is_object()) ||
                 (dirRecord.contains("forcedState") && dirRecord["forcedState"].is_object()))) {
                continue;
            }
        }
        if (!tqFilter.empty() && g.taskqueue != tqFilter) continue;
        if (!btFilter.empty() && g.id != btFilter) continue;
        if (!TaskGroupStateMatches(stateFilter, g.state)) continue;
        nlohmann::json job;
        job["id"] = g.directionId.empty() ? ("group:" + g.id) : ("direction:" + g.directionId);
        job["summary"] = g.summary.empty() ? g.id : g.summary;
        job["state"] = g.state;
        job["virtual"] = true;
        job["taskqueue"] = g.taskqueue;
        job["created_at"] = "";
        job["start_time"] = g.startTime;
        if (!g.directionId.empty()) {
            job["direction_id"] = g.directionId;
            job["direction"] = {{"id", g.directionId}, {"kind", "bt"}, {"bt_id", g.id}, {"detail", g.detail}};
        }
        if (!g.taskId.empty()) job["task_id"] = g.taskId;
        job["group"] = {{"id", g.id}, {"detail", g.detail}};
        // Group rows show the origin of the tree, like the jobs it adds.
        const std::string groupOrigin = tqm.BtOriginJson(g.id);
        if (!groupOrigin.empty()) {
            nlohmann::json origin = nlohmann::json::parse(groupOrigin, nullptr, false);
            if (origin.is_object()) job["origin"] = std::move(origin);
        }
        rows.push_back(std::move(job));
    }
    if (stateFilter.empty() || stateFilter == "pending" || stateFilter == "planned") {
        for (const auto& t : info.planned) {
            if (!tqFilter.empty() && t.queueName != tqFilter) continue;
            if (!btFilter.empty() && t.btId != btFilter) continue;
            nlohmann::json job;
            job["id"] = "btplan:" + t.proposedJobId;
            job["summary"] = t.summary.empty() ? t.nodeKey : t.summary;
            job["state"] = "planned";
            job["virtual"] = true;
            job["taskqueue"] = t.queueName;
            job["timeout_sec"] = t.estimateSec;
            job["estimate_sec"] = t.estimateSec;
            job["created_at"] = "";
            job["bt"] = {{"id", t.btId}, {"node", t.nodeKey}, {"planned", true}};
            auto git = groupByBt.find(t.btId);
            if (git != groupByBt.end() && git->second) {
                if (!git->second->directionId.empty()) job["direction_id"] = git->second->directionId;
                if (!git->second->taskId.empty()) job["task_id"] = git->second->taskId;
            }
            rows.push_back(std::move(job));
        }
    }
    return rows;
}
#endif // !HANCHO_TEST_VIRTUAL_CHANGES_ONLY

#ifdef HANCHO_TEST_VIRTUAL_CHANGES_ONLY
#include "nlohmann/json.hpp"
#include <mutex>
#include <map>
#include <vector>
#include <set>
#include <string>
#include <cstdint>
#include <cstddef>
namespace pc {
#endif

// Revision tracking for virtual rows, shared by every taskqueue_changes caller. A row carries the
// revision it last changed at; a row that disappears leaves a tombstone at the revision it went.
namespace {
struct VirtualRowTracker {
    std::mutex mutex;
    bool initialized = false;
    uint64_t rev = 0;
    uint64_t floor = 0;  // a since below this can no longer be answered as a delta
    std::map<std::string, std::pair<uint64_t, std::string>> rows;  // id -> (rev, row JSON)
    std::vector<std::pair<std::string, uint64_t>> tombstones;     // id -> rev removed at
    uint64_t lastBtStateRev = 0;
    int64_t lastDirVersion = -1;
};
VirtualRowTracker g_virtualRows;
constexpr size_t kVirtualTombstoneLimit = 512;
static size_t g_virtualTombstoneLimit = kVirtualTombstoneLimit;
}  // namespace

[[maybe_unused]] static void ResetVirtualRowsForTest() {
    std::lock_guard<std::mutex> lock(g_virtualRows.mutex);
    g_virtualRows.initialized = false;
    g_virtualRows.rev = 0;
    g_virtualRows.floor = 0;
    g_virtualRows.rows.clear();
    g_virtualRows.tombstones.clear();
    g_virtualRows.lastBtStateRev = 0;
    g_virtualRows.lastDirVersion = -1;
    g_virtualTombstoneLimit = kVirtualTombstoneLimit;
}

[[maybe_unused]] static void SetVirtualTombstoneLimitForTest(size_t limit) {
    std::lock_guard<std::mutex> lock(g_virtualRows.mutex);
    g_virtualTombstoneLimit = limit;
}

// Adds a "virtual" block to a taskqueue_changes response: the rows changed since `since`, the ids
// removed since `since`, and the revision to send back next time. since == 0 (or older than the
// pruned tombstones) asks for every row.
static std::string AttachVirtualChanges(const std::string& changesJson, uint64_t since,
                                        const nlohmann::json& currentRows) {
    nlohmann::json doc = nlohmann::json::parse(changesJson, nullptr, false);
    if (!doc.is_object() || !doc.value("ok", false)) return changesJson;
    if (!currentRows.is_array()) return changesJson;
    std::lock_guard<std::mutex> lock(g_virtualRows.mutex);
    VirtualRowTracker& t = g_virtualRows;
    std::set<std::string> present;
    for (const auto& row : currentRows) {
        if (!row.is_object()) continue;
        const std::string id = row.value("id", std::string());
        if (id.empty()) continue;
        present.insert(id);
        const std::string dumped = row.dump();
        auto it = t.rows.find(id);
        if (it == t.rows.end() || it->second.second != dumped) {
            t.rows[id] = {++t.rev, dumped};
        }
    }
    for (auto it = t.rows.begin(); it != t.rows.end();) {
        if (present.count(it->first) > 0) {
            ++it;
            continue;
        }
        t.tombstones.push_back({it->first, ++t.rev});
        it = t.rows.erase(it);
    }
    const size_t tombstoneLimit = g_virtualTombstoneLimit > 0 ? g_virtualTombstoneLimit : kVirtualTombstoneLimit;
    if (t.tombstones.size() > tombstoneLimit) {
        const size_t drop = t.tombstones.size() - tombstoneLimit;
        t.floor = t.tombstones[drop - 1].second;
        t.tombstones.erase(t.tombstones.begin(), t.tombstones.begin() + static_cast<std::ptrdiff_t>(drop));
    }
    const bool reset = (since == 0 || since < t.floor || since > t.rev);
    nlohmann::json upserts = nlohmann::json::array();
    nlohmann::json removed = nlohmann::json::array();
    for (const auto& [id, entry] : t.rows) {
        (void)id;
        if (reset || entry.first > since) upserts.push_back(nlohmann::json::parse(entry.second, nullptr, false));
    }
    if (!reset) {
        for (const auto& [id, r] : t.tombstones) {
            if (r > since) removed.push_back(id);
        }
    }
    doc["virtual"] = {{"rev", t.rev}, {"reset", reset}, {"rows", upserts}, {"removed", removed}};
    t.initialized = true;
    return doc.dump();
}

// Fast path for repeated taskqueue_changes polls when neither the BT state nor the direction
// store has changed and the caller already has the current virtual revision. Avoids rebuilding
// and comparing every virtual row (and parsing the whole changes response).
[[maybe_unused]] static bool TryFastUnchangedVirtual(const std::string& changesJson, uint64_t since,
                                                     uint64_t btRev, int64_t dirVer,
                                                     std::string& outJson) {
    std::lock_guard<std::mutex> lock(g_virtualRows.mutex);
    VirtualRowTracker& t = g_virtualRows;
    if (!t.initialized || since != t.rev || t.lastBtStateRev != btRev ||
        t.lastDirVersion != dirVer) {
        return false;
    }
    const size_t end = changesJson.find_last_not_of(" \t\r\n");
    if (end == std::string::npos || changesJson[end] != '}') return false;
    outJson.clear();
    outJson.reserve(changesJson.size() + 64);
    outJson.append(changesJson, 0, end);
    outJson += ",\"virtual\":{\"rev\":";
    outJson += std::to_string(t.rev);
    outJson += ",\"reset\":false,\"rows\":[],\"removed\":[]}";
    outJson += changesJson[end];
    return true;
}

#ifdef HANCHO_TEST_VIRTUAL_CHANGES_ONLY
} // namespace pc
#endif

#ifndef HANCHO_TEST_VIRTUAL_CHANGES_ONLY

static std::string ExtractRawJsonValue(const std::string& json, const std::string& key) {
    std::string pattern = "\"" + key + "\"";
    size_t keyPos = json.find(pattern);
    if (keyPos == std::string::npos) return "";
    size_t colon = json.find(':', keyPos + pattern.size());
    if (colon == std::string::npos) return "";
    size_t p = colon + 1;
    while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) p++;
    if (p >= json.size()) return "";
    char open = json[p];
    if (open == '[' || open == '{') {
        char close = (open == '[') ? ']' : '}';
        int depth = 0;
        bool inStr = false;
        bool escaped = false;
        for (size_t i = p; i < json.size(); ++i) {
            char c = json[i];
            if (inStr) {
                if (escaped) escaped = false;
                else if (c == '\\') escaped = true;
                else if (c == '"') inStr = false;
                continue;
            }
            if (c == '"') { inStr = true; continue; }
            if (c == open) depth++;
            else if (c == close) { depth--; if (depth == 0) return json.substr(p, i - p + 1); }
        }
        return "";
    }
    size_t end = p;
    if (open == '"') {
        end = p + 1;
        while (end < json.size()) {
            if (json[end] == '"' && json[end - 1] != '\\') { end++; break; }
            end++;
        }
        return json.substr(p, end - p);
    }
    while (end < json.size() && json[end] != ',' && json[end] != '}' && json[end] != ']' &&
           !std::isspace(static_cast<unsigned char>(json[end]))) end++;
    return json.substr(p, end - p);
}

void IpcServer::InstallRoutineValidator() {
    if (!routineManager_) return;
    if (!btm_) {
        routineManager_->SetValidator(nullptr);
        return;
    }
    routineManager_->SetValidator([this](const std::string& btJson, std::string& outError) -> bool {
        nlohmann::json result = nlohmann::json::parse(btm_->Validate(btJson, false), nullptr, false);
        if (result.is_discarded() || !result.is_object()) {
            outError = "invalid validation response";
            return false;
        }
        if (result.value("ok", false) && result.value("valid", false)) return true;
        outError = result.value("error", std::string("invalid definition"));
        if (outError.empty() && result.contains("errors") && result["errors"].is_array()) {
            outError = result["errors"].dump();
        }
        return false;
    });
}

void IpcServer::InstallRoutineScheduler() {
    routineScheduler_ = std::make_unique<RoutineScheduler>(
        [this](const std::string& name, const std::string& cwd, const std::string& taskId) {
            // Runs of one schedule share a task; a closed or removed task is replaced by a new one.
            std::string err;
            const std::string task = !taskId.empty() && tqm_.ValidateTaskActive(taskId, err) ? taskId : "";
            nlohmann::json resp = nlohmann::json::parse(
                HandleRoutineRun(*routineManager_, btm_, tqm_, triageManager_.get(), name, cwd, task,
                                 "", "", false, 60000, "schedule"), nullptr, false);
            HWND hwnd = notifyHwnd_.load();
            if (hwnd) PostMessageW(hwnd, WM_PC_IPC_EVENT, 0, 0);
            return resp;
        },
        [this](const std::string& name, const std::string& cwd) {
            return RefreshRoutineLastRun(*routineManager_, triageManager_.get(), btm_, tqm_, name, cwd);
        });
}

IpcServer::IpcServer(ProcessManager& pm, TaskQueueManager& tqm, HWND notifyHwnd)
    : pm_(pm), tqm_(tqm), btm_(nullptr), notifyHwnd_(notifyHwnd),
      webuiRestart_([this]() { RestartWebUi(); }),
      ipmsgRestart_([this]() { RestartIpmsg(); }) {
    routineManager_ = std::make_unique<RoutineManager>();
    InstallRoutineValidator();
    triageManager_ = std::make_unique<TriageManager>(pm_, tqm_, btm_);
    permitDraft_ = std::make_unique<PermitDraftManager>(pm_, btm_);
    triageManager_->SetRoutineAskHandler([this](const std::string& name, const std::string& cwd,
                                                const std::string& request) {
        return HandleRoutineAsk(*routineManager_, btm_, &tqm_, request, name,
                                cwd.empty() ? WideToUtf8(GetCurrentDirectoryWide()) : cwd,
                                "project", "triage", 600000);
    });
    triageManager_->SetRoutineRunHandler([this](const std::string& name, const std::string& cwd) {
        return HandleRoutineRun(*routineManager_, btm_, tqm_, triageManager_.get(), name,
                                cwd.empty() ? WideToUtf8(GetCurrentDirectoryWide()) : cwd,
                                "", "", "", false, 60000);
    });
    InstallRoutineScheduler();
    ipmsg_ = std::make_unique<IpmsgNode>();
    ipmsgHandler_ = std::make_unique<IpmsgHandler>(tqm_, pm_, ipmsg_.get());
    InstallRemoteCallbacks();
}

IpcServer::IpcServer(ProcessManager& pm, TaskQueueManager& tqm, BtManager* btm, HWND notifyHwnd)
    : pm_(pm), tqm_(tqm), btm_(btm), notifyHwnd_(notifyHwnd),
      webuiRestart_([this]() { RestartWebUi(); }),
      ipmsgRestart_([this]() { RestartIpmsg(); }) {
    routineManager_ = std::make_unique<RoutineManager>();
    InstallRoutineValidator();
    triageManager_ = std::make_unique<TriageManager>(pm_, tqm_, btm_);
    permitDraft_ = std::make_unique<PermitDraftManager>(pm_, btm_);
    triageManager_->SetRoutineAskHandler([this](const std::string& name, const std::string& cwd,
                                                const std::string& request) {
        return HandleRoutineAsk(*routineManager_, btm_, &tqm_, request, name,
                                cwd.empty() ? WideToUtf8(GetCurrentDirectoryWide()) : cwd,
                                "project", "triage", 600000);
    });
    triageManager_->SetRoutineRunHandler([this](const std::string& name, const std::string& cwd) {
        return HandleRoutineRun(*routineManager_, btm_, tqm_, triageManager_.get(), name,
                                cwd.empty() ? WideToUtf8(GetCurrentDirectoryWide()) : cwd,
                                "", "", "", false, 60000);
    });
    InstallRoutineScheduler();
    ipmsg_ = std::make_unique<IpmsgNode>();
    ipmsgHandler_ = std::make_unique<IpmsgHandler>(tqm_, pm_, ipmsg_.get());
    InstallRemoteCallbacks();
}

IpcServer::~IpcServer() {
    Stop();
}

static void FlushPollingIpcSummary();

#ifdef _WIN32
namespace {

// Waits for an overlapped pipe operation that was just issued. `started` and `startError` are the
// result of the call. Returns false with ERROR_OPERATION_ABORTED when stopEvent is signaled first;
// the operation is always complete on return, so `ov` and the buffer may go out of scope.
bool FinishPipeIo(HANDLE hPipe, OVERLAPPED& ov, HANDLE stopEvent, bool started, DWORD startError,
                  DWORD& transferred, DWORD& error) {
    transferred = 0;
    if (!started && startError == ERROR_IO_PENDING) {
        HANDLE handles[2] = {ov.hEvent, stopEvent};
        if (WaitForMultipleObjects(2, handles, FALSE, INFINITE) != WAIT_OBJECT_0) {
            CancelIoEx(hPipe, &ov);
            GetOverlappedResult(hPipe, &ov, &transferred, TRUE);
            error = ERROR_OPERATION_ABORTED;
            return false;
        }
    } else if (!started && startError != ERROR_MORE_DATA) {
        error = startError;
        return false;
    }
    const bool ok = GetOverlappedResult(hPipe, &ov, &transferred, FALSE) != FALSE;
    error = ok ? ERROR_SUCCESS : GetLastError();
    return ok;
}

} // namespace

bool IpcServer::Start() {
    if (!ioStopEvent_) ioStopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ioStopEvent_) return false;
    ResetEvent(ioStopEvent_);
    stop_ = false;
    if (triageManager_) triageManager_->Start();
    if (routineScheduler_) routineScheduler_->Start();
    {
        std::lock_guard<std::mutex> lock(pipeQueueMutex_);
        for (int i = 0; i < 8; ++i) {
            workerThreads_.emplace_back(&IpcServer::WorkerLoop, this, false);
            ++totalWorkers_;
        }
    }
    acceptThread_ = std::thread(&IpcServer::AcceptLoop, this);
    StartRemoteListener();
    StartWebUiServer();
    StartIpmsg();
    return true;
}

void IpcServer::Stop() {
    if (stop_.exchange(true)) return;
    if (routineScheduler_) routineScheduler_->Stop();
    if (triageManager_) triageManager_->Stop();
    // Stop the restart workers first: they must not touch the servers while
    // they are being closed.
    webuiRestart_.Stop();
    ipmsgRestart_.Stop();
    StopWebUiServer(true);
    StopIpmsg();
    if (ipmsgHandler_) ipmsgHandler_->Stop();
    // Wait for the handlers that were detached by a config change.
    {
        std::lock_guard<std::mutex> lock(webuiMutex_);
        for (auto& retired : retiredWebUiServers_) {
            if (retired) retired->Stop(true);
        }
        retiredWebUiServers_.clear();
    }
    StopRemoteListener();
    // Wake the accept loop and every handler that waits on a keep-alive connection.
    if (ioStopEvent_) SetEvent(ioStopEvent_);
    if (acceptThread_.joinable()) {
        acceptThread_.join();
    }
    // Also disconnect them: FlushFileBuffers has no event and waits until the client reads.
    // The pipes are overlapped, so this does not wait for I/O pending on another thread.
    {
        std::lock_guard<std::mutex> lock(activeClientsMu_);
        for (HANDLE hPipe : activeClients_) {
            DisconnectNamedPipe(hPipe);
        }
    }
    pipeQueueCv_.notify_all();
    for (auto& t : workerThreads_) {
        if (t.joinable()) t.join();
    }
    workerThreads_.clear();
    {
        std::unique_lock<std::mutex> lock(dynamicMu_);
        dynamicCv_.wait(lock, [this]() { return activeDynamicWorkers_.load() == 0; });
    }
    {
        std::lock_guard<std::mutex> lock(pipeQueueMutex_);
        while (!pipeQueue_.empty()) {
            HANDLE hPipe = pipeQueue_.front();
            pipeQueue_.pop();
            DisconnectNamedPipe(hPipe);
            CloseHandle(hPipe);
        }
        totalWorkers_ = 0;
        idleWorkers_ = 0;
    }
    if (ioStopEvent_) {
        CloseHandle(ioStopEvent_);
        ioStopEvent_ = nullptr;
    }
    FlushPollingIpcSummary();
}

void IpcServer::AcceptLoop() {
    HANDLE connectEvent = nullptr;
    while (!stop_) {
        if (!connectEvent) connectEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!connectEvent) {
            SleepMs(100);
            continue;
        }
        // Overlapped, because Windows serializes all calls on a synchronous pipe handle: Stop()
        // could then not disconnect a pipe while a handler waits in ReadFile on it.
        HANDLE hPipe = CreateNamedPipeW(
            GetPipeNameWide().c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            PIPE_UNLIMITED_INSTANCES,
            256 * 1024,
            64 * 1024,
            0,
            nullptr
        );
        if (hPipe == INVALID_HANDLE_VALUE) {
            SleepMs(100);
            continue;
        }

        OVERLAPPED ov = {};
        ov.hEvent = connectEvent;
        const bool started = ConnectNamedPipe(hPipe, &ov) != FALSE;
        const DWORD startError = started ? ERROR_SUCCESS : GetLastError();
        bool connected = startError == ERROR_PIPE_CONNECTED;
        if (!connected) {
            DWORD ignored = 0;
            DWORD error = ERROR_SUCCESS;
            connected = FinishPipeIo(hPipe, ov, ioStopEvent_, started, startError, ignored, error);
        }
        if (stop_) {
            CloseHandle(hPipe);
            break;
        }
        if (connected) {
            {
                std::lock_guard<std::mutex> lock(pipeQueueMutex_);
                pipeQueue_.push(hPipe);
                // Core workers (8) serve steady-state polling; if every worker is busy with a
                // blocking call (bt_wait / taskqueue_wait / wait), add a temporary worker so
                // short requests are never starved. Bounded at 64 active workers.
                if (pipeQueue_.size() > static_cast<size_t>(idleWorkers_) && totalWorkers_ < 64) {
                    ++totalWorkers_;
                    activeDynamicWorkers_.fetch_add(1);
                    try {
                        std::thread(&IpcServer::WorkerLoop, this, true).detach();
                    } catch (...) {
                        --totalWorkers_;
                        {
                            std::lock_guard<std::mutex> dynamicLock(dynamicMu_);
                            activeDynamicWorkers_.fetch_sub(1);
                        }
                        dynamicCv_.notify_all();
                        // Keep the handle queued for an existing worker.
                    }
                }
            }
            pipeQueueCv_.notify_one();
        } else {
            CloseHandle(hPipe);
        }
    }
    if (connectEvent) CloseHandle(connectEvent);
}

void IpcServer::WorkerLoop(bool dynamicWorker) {
    for (;;) {
        HANDLE hPipe = nullptr;
        {
            std::unique_lock<std::mutex> lock(pipeQueueMutex_);
            ++idleWorkers_;
            const auto ready = [this]() { return stop_.load() || !pipeQueue_.empty(); };
            bool woke = true;
            if (dynamicWorker) {
                woke = pipeQueueCv_.wait_for(lock, std::chrono::seconds(30), ready);
            } else {
                pipeQueueCv_.wait(lock, ready);
            }
            --idleWorkers_;
            if (!woke || stop_.load()) {
                if (dynamicWorker) {
                    --totalWorkers_;
                    {
                        std::lock_guard<std::mutex> dynamicLock(dynamicMu_);
                        activeDynamicWorkers_.fetch_sub(1);
                    }
                    dynamicCv_.notify_all();
                }
                return;
            }
            hPipe = pipeQueue_.front();
            pipeQueue_.pop();
        }
        {
            std::lock_guard<std::mutex> lock(activeClientsMu_);
            activeClients_.insert(hPipe);
        }
        try {
            HandleClient(hPipe);
        } catch (const std::exception& e) {
            WriteAuditLog("CRASH_GUARD", std::string("IPC client exception: ") + e.what());
            {
                std::lock_guard<std::mutex> lock(activeClientsMu_);
                activeClients_.erase(hPipe);
            }
            DisconnectNamedPipe(hPipe);
            CloseHandle(hPipe);
        } catch (...) {
            WriteAuditLog("CRASH_GUARD", "IPC client exception: unknown");
            {
                std::lock_guard<std::mutex> lock(activeClientsMu_);
                activeClients_.erase(hPipe);
            }
            DisconnectNamedPipe(hPipe);
            CloseHandle(hPipe);
        }
    }
}

void IpcServer::HandleClient(HANDLE hPipe) {
    std::string pending;
    char buf[16384];
    std::unique_ptr<void, decltype(&CloseHandle)> ioEvent(
        CreateEventW(nullptr, TRUE, FALSE, nullptr), &CloseHandle);

    const auto processLine = [&](const std::string& line, bool newlineTerminated) -> bool {
        if (line.empty()) return true;
        std::string resp = HandleRequestJson(line);
        const std::string encoding = JsonGetString(line, "encoding", "json");
        const std::string compression = JsonGetString(line, "compression", "");
        if (encoding != "json" || !compression.empty()) {
            resp = IpcEncodeResponse(resp, encoding, compression);
        } else if (newlineTerminated) {
            // Line-oriented clients get one response per line; old single-request clients do
            // not send a trailing newline and keep receiving the exact JSON message as before.
            resp.push_back('\n');
        }
        OVERLAPPED ov = {};
        ov.hEvent = ioEvent.get();
        const bool started =
            WriteFile(hPipe, resp.data(), static_cast<DWORD>(resp.size()), nullptr, &ov) != FALSE;
        const DWORD startError = started ? ERROR_SUCCESS : GetLastError();
        DWORD written = 0;
        DWORD error = ERROR_SUCCESS;
        if (!FinishPipeIo(hPipe, ov, ioStopEvent_, started, startError, written, error)) {
            return false;
        }
        FlushFileBuffers(hPipe);
        return true;
    };

    while (ioEvent && !stop_.load()) {
        OVERLAPPED ov = {};
        ov.hEvent = ioEvent.get();
        const bool started = ReadFile(hPipe, buf, sizeof(buf), nullptr, &ov) != FALSE;
        const DWORD startError = started ? ERROR_SUCCESS : GetLastError();
        DWORD bytesRead = 0;
        DWORD err = ERROR_SUCCESS;
        const bool ok = FinishPipeIo(hPipe, ov, ioStopEvent_, started, startError, bytesRead, err);
        if (bytesRead > 0) {
            pending.append(buf, bytesRead);
        }
        if (!ok && err == ERROR_MORE_DATA) {
            continue; // Message complete in PIPE_READMODE_MESSAGE
        }
        if (!ok) {
            break; // Client closed the pipe (or the connection was broken).
        }

        size_t start = 0;
        bool connectionOk = true;
        while (true) {
            const size_t nl = FindRequestEnd(pending, start);
            if (nl == std::string::npos) break;
            std::string line = pending.substr(start, nl - start);
            start = nl + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty() && !processLine(line, true)) {
                connectionOk = false;
                break;
            }
        }
        if (!connectionOk) break;
        if (start > 0) pending.erase(0, start);
        if (!pending.empty()) {
            // Message-mode clients may send one JSON request without a trailing newline.
            std::string line = pending;
            pending.clear();
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty() && !processLine(line, false)) break;
        }
    }

    {
        std::lock_guard<std::mutex> lock(activeClientsMu_);
        activeClients_.erase(hPipe);
    }
    DisconnectNamedPipe(hPipe);
    CloseHandle(hPipe);
}

struct StartupIpcPipe::State {
    std::mutex mu;
    std::string phase = "starting";
    uint64_t startTickMs = 0;
    std::atomic<bool> stop{false};
    HANDLE stopEvent = nullptr;

    ~State() {
        if (stopEvent) {
            CloseHandle(stopEvent);
            stopEvent = nullptr;
        }
    }

    std::string BuildResponse(const std::string& reqJson) {
        std::string phaseCopy;
        uint64_t startTick = 0;
        {
            std::lock_guard<std::mutex> lock(mu);
            phaseCopy = phase;
            startTick = startTickMs;
        }
        const uint64_t now = GetTickCount64();
        const uint64_t elapsedMs = (now >= startTick) ? (now - startTick) : 0;
        const std::string action = JsonGetString(reqJson, "action", "");
        if (action == "ping") {
            return "{\"ok\":true,\"status\":\"starting\",\"phase\":\"" +
                   JsonEscape(phaseCopy) + "\",\"elapsedMs\":" +
                   std::to_string(elapsedMs) + ",\"pid\":" +
                   std::to_string(GetCurrentProcessId()) + ",\"headless\":true}";
        }
        return "{\"ok\":false,\"status\":\"starting\",\"error\":\"Hancho core is starting\",\"phase\":\"" +
               JsonEscape(phaseCopy) + "\",\"elapsedMs\":" +
               std::to_string(elapsedMs) + "}";
    }

    void HandleClient(HANDLE hPipe) {
        HANDLE ioEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ioEvent) {
            DisconnectNamedPipe(hPipe);
            CloseHandle(hPipe);
            return;
        }

        std::string req;
        char buf[4096];
        while (true) {
            ResetEvent(ioEvent);
            OVERLAPPED ov = {};
            ov.hEvent = ioEvent;
            DWORD bytesRead = 0;
            BOOL ok = ReadFile(hPipe, buf, sizeof(buf), &bytesRead, &ov);
            DWORD err = ok ? ERROR_SUCCESS : GetLastError();
            if (!ok && err == ERROR_IO_PENDING) {
                if (WaitForSingleObject(ioEvent, 2000) != WAIT_OBJECT_0) {
                    CancelIoEx(hPipe, &ov);
                    GetOverlappedResult(hPipe, &ov, &bytesRead, TRUE);
                    break;
                }
                ok = GetOverlappedResult(hPipe, &ov, &bytesRead, FALSE);
                err = ok ? ERROR_SUCCESS : GetLastError();
            } else if (!ok && err == ERROR_MORE_DATA) {
                ok = GetOverlappedResult(hPipe, &ov, &bytesRead, FALSE);
                err = ok ? ERROR_SUCCESS : GetLastError();
            }
            if (bytesRead > 0) {
                req.append(buf, bytesRead);
            }
            if (ok) break;
            if (err != ERROR_MORE_DATA) break;
            if (req.size() > 256 * 1024) break;
        }

        if (!req.empty()) {
            std::string resp = BuildResponse(req);
            const std::string encoding = JsonGetString(req, "encoding", "json");
            const std::string compression = JsonGetString(req, "compression", "");
            if (encoding != "json" || !compression.empty()) {
                resp = IpcEncodeResponse(resp, encoding, compression);
            }
            ResetEvent(ioEvent);
            OVERLAPPED ov = {};
            ov.hEvent = ioEvent;
            DWORD written = 0;
            BOOL writeOk = WriteFile(hPipe, resp.data(), static_cast<DWORD>(resp.size()), &written, &ov);
            if (!writeOk && GetLastError() == ERROR_IO_PENDING) {
                if (WaitForSingleObject(ioEvent, 2000) == WAIT_OBJECT_0) {
                    GetOverlappedResult(hPipe, &ov, &written, FALSE);
                } else {
                    CancelIoEx(hPipe, &ov);
                    GetOverlappedResult(hPipe, &ov, &written, TRUE);
                }
            }
            FlushFileBuffers(hPipe);
        }

        CloseHandle(ioEvent);
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
    }
};

static HANDLE CreateStartupPipeInstance() {
    return CreateNamedPipeW(
        GetPipeNameWide().c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES,
        256 * 1024,
        64 * 1024,
        0,
        nullptr
    );
}

StartupIpcPipe::StartupIpcPipe() = default;

StartupIpcPipe::~StartupIpcPipe() {
    Stop();
}

bool StartupIpcPipe::Start(const std::string& initialPhase, uint64_t startTickMs) {
    Stop();
    auto st = std::make_shared<State>();
    st->phase = initialPhase.empty() ? "starting" : initialPhase;
    st->startTickMs = startTickMs ? startTickMs : GetTickCount64();
    st->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!st->stopEvent) return false;

    // Create the first pipe instance synchronously so clients can connect immediately.
    HANDLE firstPipe = CreateStartupPipeInstance();
    state_ = st;
    acceptThread_ = std::thread([st, firstPipe]() mutable {
        HANDLE ovEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ovEvent) {
            if (firstPipe != INVALID_HANDLE_VALUE) CloseHandle(firstPipe);
            return;
        }
        HANDLE hPipe = firstPipe;
        firstPipe = INVALID_HANDLE_VALUE;
        while (!st->stop.load()) {
            if (hPipe == INVALID_HANDLE_VALUE) {
                hPipe = CreateStartupPipeInstance();
                if (hPipe == INVALID_HANDLE_VALUE) {
                    WaitForSingleObject(st->stopEvent, 100);
                    continue;
                }
            }

            ResetEvent(ovEvent);
            OVERLAPPED ov = {};
            ov.hEvent = ovEvent;
            BOOL connected = ConnectNamedPipe(hPipe, &ov);
            if (!connected) {
                DWORD err = GetLastError();
                if (err == ERROR_PIPE_CONNECTED) {
                    connected = TRUE;
                } else if (err == ERROR_IO_PENDING) {
                    HANDLE handles[2] = { ovEvent, st->stopEvent };
                    DWORD waitRes = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
                    if (waitRes == WAIT_OBJECT_0) {
                        DWORD dummy = 0;
                        connected = GetOverlappedResult(hPipe, &ov, &dummy, FALSE);
                    } else {
                        CancelIoEx(hPipe, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                        CloseHandle(hPipe);
                        hPipe = INVALID_HANDLE_VALUE;
                        break;
                    }
                } else {
                    CloseHandle(hPipe);
                    hPipe = INVALID_HANDLE_VALUE;
                    continue;
                }
            }

            if (st->stop.load()) {
                if (connected) DisconnectNamedPipe(hPipe);
                CloseHandle(hPipe);
                hPipe = INVALID_HANDLE_VALUE;
                break;
            }

            if (connected) {
                HANDLE clientPipe = hPipe;
                hPipe = INVALID_HANDLE_VALUE;
                std::thread([st, clientPipe] {
                    try {
                        st->HandleClient(clientPipe);
                    } catch (...) {
                        DisconnectNamedPipe(clientPipe);
                        CloseHandle(clientPipe);
                    }
                }).detach();
            } else {
                CloseHandle(hPipe);
                hPipe = INVALID_HANDLE_VALUE;
            }
        }
        if (hPipe != INVALID_HANDLE_VALUE) CloseHandle(hPipe);
        CloseHandle(ovEvent);
    });
    return true;
}

void StartupIpcPipe::SetPhase(const std::string& phase) {
    if (!state_) return;
    std::lock_guard<std::mutex> lock(state_->mu);
    state_->phase = phase;
}

void StartupIpcPipe::Stop() {
    if (state_) {
        state_->stop.store(true);
        if (state_->stopEvent) SetEvent(state_->stopEvent);
    }
    if (acceptThread_.joinable()) {
        acceptThread_.join();
    }
    state_.reset();
}

#endif

// The worker's final report for run_worker / wait_worker: only this reaches the supervisor's context,
// the raw stream stays in stream_file. Size-capped so one run cannot flood that context.
static std::string AgentResultToJson(ProcessManager& pm, int id, bool finished) {
    AgentExtractedResult ex = ExtractAgentResult(pm, id, finished);
    if (!ex.found) {
        return "{\"ok\":false,\"error\":\"Process ID not found.\"}";
    }

    std::ostringstream oss;
    oss << "{\"ok\":true,\"id\":" << id
        << ",\"finished\":" << (finished ? "true" : "false")
        << ",\"success\":" << ((finished && ex.snap.state == ProcState::Completed && !ex.isError) ? "true" : "false")
        << ",\"state\":\"" << ProcStateToString(ex.snap.state) << "\""
        << ",\"exit_code\":" << ex.snap.exitCode
        << ",\"elapsed_ms\":" << ex.snap.elapsedMs
        << ",\"engine\":\"" << JsonEscape(ex.agentState.agentType) << "\""
        << ",\"agent_type\":\"" << JsonEscape(ex.agentState.agentType) << "\""
        << ",\"model\":\"" << JsonEscape(ex.agentState.model) << "\""
        << ",\"result\":\"" << JsonEscape(ex.result) << "\""
        << ",\"result_source\":\"" << ex.source << "\""
        << ",\"result_truncated\":" << (ex.truncated ? "true" : "false")
        << ",\"tool_calls\":" << ex.agentState.toolCalls
        << ",\"tool_errors\":" << ex.agentState.toolErrors
        << ",\"num_turns\":" << ex.agentState.numTurns
        << ",\"permission_denials\":" << ex.agentState.permissionDenials
        << ",\"total_tokens\":" << ex.agentState.totalTokens
        << ",\"cost_usd\":" << ex.agentState.costUsd;
    if (!finished) {
        oss << ",\"activity\":\"" << JsonEscape(ex.agentState.activity) << "\""
            << ",\"activity_target\":\"" << JsonEscape(ex.agentState.activityTarget) << "\"";
    }
    oss << ",\"log_file\":\"" << JsonEscape(ex.snap.logFilePath) << "\""
        << ",\"stream_file\":\"" << JsonEscape(ex.agentState.streamFilePath) << "\"}";
    return oss.str();
}

static std::string RedactIpcToken(const std::string& json) {
    nlohmann::json doc = nlohmann::json::parse(json, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) return json;
    auto it = doc.find("token");
    if (it == doc.end()) return json;
    doc["token"] = "<redacted>";
    return doc.dump();
}

static std::string IpmsgReqString(const nlohmann::json& req, const char* key,
                                  const std::string& def = std::string()) {
    auto it = req.find(key);
    if (it != req.end() && it->is_string()) return it->get<std::string>();
    return def;
}

static bool IpmsgReqBool(const nlohmann::json& req, const char* key, bool def) {
    auto it = req.find(key);
    if (it != req.end() && it->is_boolean()) return it->get<bool>();
    return def;
}

static int64_t IpmsgReqInt(const nlohmann::json& req, const char* key, int64_t def) {
    auto it = req.find(key);
    if (it == req.end()) return def;
    if (it->is_number_unsigned()) return static_cast<int64_t>(it->get<uint64_t>());
    if (it->is_number_integer()) return it->get<int64_t>();
    if (it->is_number_float()) return static_cast<int64_t>(it->get<double>());
    if (it->is_string()) {
        try {
            return std::stoll(it->get<std::string>());
        } catch (...) {
            return def;
        }
    }
    return def;
}

static uint64_t IpmsgReqUint(const nlohmann::json& req, const char* key, uint64_t def) {
    auto it = req.find(key);
    if (it == req.end()) return def;
    if (it->is_number_unsigned()) return it->get<uint64_t>();
    if (it->is_number_integer()) {
        int64_t v = it->get<int64_t>();
        return v < 0 ? def : static_cast<uint64_t>(v);
    }
    if (it->is_number_float()) {
        double d = it->get<double>();
        return d < 0 ? def : static_cast<uint64_t>(d);
    }
    if (it->is_string()) {
        try {
            return std::stoull(it->get<std::string>());
        } catch (...) {
            return def;
        }
    }
    return def;
}

static nlohmann::json& EnsureChatBlock(nlohmann::json& cfg) {
    if (!cfg.contains("chat") || !cfg["chat"].is_object()) {
        if (cfg.contains("ipmsg") && cfg["ipmsg"].is_object()) {
            // Migrate the pre-Chat key transparently.
            cfg["chat"] = cfg["ipmsg"];
        } else {
            cfg["chat"] = nlohmann::json::object();
        }
    }
    cfg.erase("ipmsg");
    return cfg["chat"];
}

static void PatchChatHandlerConfig(nlohmann::json& handler, const nlohmann::json& req) {
    auto str = [&](const char* snake, const char* camel) {
        auto it = req.find(snake);
        if (it == req.end() && camel) it = req.find(camel);
        if (it != req.end() && it->is_string()) handler[snake] = it->get<std::string>();
    };
    auto boolean = [&](const char* snake, const char* camel) {
        auto it = req.find(snake);
        if (it == req.end() && camel) it = req.find(camel);
        if (it != req.end() && it->is_boolean()) handler[snake] = it->get<bool>();
    };
    auto integer = [&](const char* snake, const char* camel) {
        auto it = req.find(snake);
        if (it == req.end() && camel) it = req.find(camel);
        if (it == req.end()) return;
        if (it->is_number_integer()) handler[snake] = it->get<int64_t>();
        else if (it->is_number_unsigned()) handler[snake] = static_cast<int64_t>(it->get<uint64_t>());
        else if (it->is_string()) {
            try { handler[snake] = std::stoll(it->get<std::string>()); } catch (...) {}
        }
    };
    boolean("enabled", nullptr);
    str("engine", nullptr);
    str("model", nullptr);
    str("agent", nullptr);
    str("cwd", nullptr);
    str("instructions", nullptr);
    str("taskqueue", "taskQueue");
    boolean("auto_reply", "autoReply");
    boolean("skip_permissions", "skipPermissions");
    boolean("hidden_jobs", "hiddenJobs");
    integer("timeout_sec", "timeoutSec");
    integer("max_hops", "maxHops");
    integer("concurrency", nullptr);
}

std::string IpcServer::HandleChatAction(const std::string& action, const std::string& reqJson) {
    nlohmann::json req = nlohmann::json::parse(reqJson, nullptr, false);
    if (req.is_discarded() || !req.is_object()) {
        return "{\"ok\":false,\"error\":\"invalid JSON request\"}";
    }
    // Old ipmsg_* calls keep working without advertising the old name.
    std::string act = action;
    if (act.rfind("ipmsg_", 0) == 0) act = "chat_" + act.substr(6);
    if (!ipmsg_) ipmsg_ = std::make_unique<IpmsgNode>();

    if (act == "chat_status") {
        nlohmann::json status = ipmsg_->Status();
        if (ipmsgHandler_) status["handler"] = ipmsgHandler_->StatusJson();
        return status.dump();
    }
    if (act == "chat_enable") {
        auto it = req.find("enabled");
        if (it == req.end() || !it->is_boolean()) {
            return "{\"ok\":false,\"error\":\"enabled (bool) is required for chat_enable\"}";
        }
        const bool enabled = it->get<bool>();
        std::wstring configPath = PathJoinWide(GetEffectiveDataDirectoryWide(), L"config.json");
        nlohmann::json cfg = nlohmann::json::object();
        std::string content = ReadFileUtf8Wide(configPath);
        if (!content.empty()) {
            nlohmann::json parsed = nlohmann::json::parse(content, nullptr, false);
            if (parsed.is_object()) cfg = parsed;
        }
        nlohmann::json& chat = EnsureChatBlock(cfg);
        chat["enabled"] = enabled;
        WriteFileAtomicWide(configPath, cfg.dump(2));
        WriteAuditLog("CHAT_ENABLE", enabled ? "enabled" : "disabled");
        // Synchronous so the reply reflects the new state (and a freed port).
        StartIpmsg();
        nlohmann::json status = ipmsg_->Status();
        if (ipmsgHandler_) status["handler"] = ipmsgHandler_->StatusJson();
        return status.dump();
    }
    if (act == "chat_handler") {
        std::wstring configPath = PathJoinWide(GetEffectiveDataDirectoryWide(), L"config.json");
        nlohmann::json cfg = nlohmann::json::object();
        std::string content = ReadFileUtf8Wide(configPath);
        if (!content.empty()) {
            nlohmann::json parsed = nlohmann::json::parse(content, nullptr, false);
            if (parsed.is_object()) cfg = parsed;
        }
        nlohmann::json& chat = EnsureChatBlock(cfg);
        if (!chat.contains("handler") || !chat["handler"].is_object()) {
            chat["handler"] = nlohmann::json::object();
        }
        nlohmann::json& handler = chat["handler"];
        PatchChatHandlerConfig(handler, req);
        // Return (and persist) the effective values, not only the patched keys.
        nlohmann::json handlerDefaults = IpmsgHandlerConfig().ToJson();
        for (auto it = handlerDefaults.begin(); it != handlerDefaults.end(); ++it) {
            if (!handler.contains(it.key())) handler[it.key()] = it.value();
        }
        WriteFileAtomicWide(configPath, cfg.dump(2));
        ScheduleIpmsgRestart();
        nlohmann::json out;
        out["ok"] = true;
        out["handler"] = handler;
        out["restarting"] = true;
        return out.dump();
    }
    if (act == "chat_peers" || act == "chat_hosts") {
        return ipmsg_->Peers().dump();
    }
    if (act == "chat_refresh") {
        return ipmsg_->Refresh().dump();
    }
    if (act == "chat_send") {
        std::vector<std::string> files;
        if (req.contains("files") && req["files"].is_array()) {
            for (const auto& f : req["files"]) {
                if (f.is_string()) files.push_back(f.get<std::string>());
            }
        }
        std::string fromPeer = IpmsgReqString(req, "from_peer");
        if (fromPeer.empty()) fromPeer = IpmsgReqString(req, "from_agent");
        std::string toPeer = IpmsgReqString(req, "to_peer");
        if (toPeer.empty()) toPeer = IpmsgReqString(req, "to_agent");
        return ipmsg_->Send(IpmsgReqString(req, "to"), IpmsgReqString(req, "text"),
                            fromPeer, toPeer,
                            IpmsgReqUint(req, "reply_to", 0), files,
                            IpmsgReqString(req, "audience"),
                            static_cast<int>(IpmsgReqInt(req, "hops", 0)))
            .dump();
    }
    if (act == "chat_get") {
        return ipmsg_->Get(IpmsgReqUint(req, "id", 0)).dump();
    }
    if (act == "chat_inbox") {
        return ipmsg_->Inbox(IpmsgReqUint(req, "since_id", 0), IpmsgReqString(req, "agent"),
                             IpmsgReqBool(req, "include_unaddressed", true),
                             IpmsgReqBool(req, "unread_only", false),
                             IpmsgReqBool(req, "include_outgoing", false),
                             static_cast<size_t>(IpmsgReqUint(req, "limit", 50)),
                             IpmsgReqBool(req, "mark_read", false))
            .dump();
    }
    if (act == "chat_wait") {
        int timeoutMs = static_cast<int>(IpmsgReqInt(req, "timeout_ms", 60000));
        if (timeoutMs < 0) timeoutMs = 0;
        if (timeoutMs > 600000) timeoutMs = 600000;
        return ipmsg_->Wait(IpmsgReqUint(req, "since_id", 0), IpmsgReqString(req, "agent"),
                            IpmsgReqBool(req, "include_unaddressed", true), timeoutMs,
                            IpmsgReqBool(req, "mark_read", true))
            .dump();
    }
    if (act == "chat_read") {
        std::vector<uint64_t> ids;
        if (req.contains("ids") && req["ids"].is_array()) {
            for (const auto& id : req["ids"]) {
                if (id.is_number_unsigned()) ids.push_back(id.get<uint64_t>());
                else if (id.is_number_integer()) {
                    int64_t v = id.get<int64_t>();
                    if (v >= 0) ids.push_back(static_cast<uint64_t>(v));
                } else if (id.is_string()) {
                    try {
                        ids.push_back(std::stoull(id.get<std::string>()));
                    } catch (...) {
                    }
                }
            }
        }
        return ipmsg_->MarkRead(ids, IpmsgReqBool(req, "all", false)).dump();
    }
    if (act == "chat_download") {
        int timeoutMs = static_cast<int>(IpmsgReqInt(req, "timeout_ms", 300000));
        return ipmsg_->Download(IpmsgReqUint(req, "message_id", 0),
                                IpmsgReqInt(req, "file_id", -1), IpmsgReqString(req, "dir"),
                                IpmsgReqBool(req, "wait", false), timeoutMs)
            .dump();
    }
    if (act == "chat_log") {
        return ipmsg_->Log(IpmsgReqString(req, "since", "7d"), IpmsgReqString(req, "until"),
                           IpmsgReqString(req, "query"), IpmsgReqString(req, "peer"),
                           IpmsgReqString(req, "agent"), IpmsgReqString(req, "event"),
                           static_cast<size_t>(IpmsgReqUint(req, "limit", 200)))
            .dump();
    }
    if (act == "chat_clear") {
        return ipmsg_->Clear().dump();
    }
    return "{\"ok\":false,\"error\":\"Unknown chat action: " + JsonEscape(action) + "\"}";
}

static void CollectRoutineNodes(const nlohmann::json& node, const std::string& prefix,
                                TaskQueueManager& tqm, nlohmann::json& rows) {
    using json = nlohmann::json;
    if (node.is_array()) {
        int index = 0;
        for (const auto& child : node) {
            CollectRoutineNodes(child, prefix + "/" + std::to_string(index++), tqm, rows);
        }
        return;
    }
    if (!node.is_object()) return;

    std::string key;
    if (node.contains("id") && node["id"].is_string()) {
        key = node["id"].get<std::string>();
    } else if (prefix.empty()) {
        key = node.value("type", std::string("root"));
    } else {
        key = prefix;
    }

    if (node.contains("status") && node["status"].is_object()) {
        const json& status = node["status"];
        json row;
        row["node"] = key;
        row["type"] = node.value("type", std::string());
        row["summary"] = node.value("summary", std::string());
        row["state"] = status.value("state", std::string("idle"));
        row["runs"] = status.value("runs", 0);

        json jobResults = json::array();
        int64_t totalMs = 0;
        if (status.contains("jobs") && status["jobs"].is_array()) {
            for (const auto& jobIdValue : status["jobs"]) {
                if (!jobIdValue.is_string()) continue;
                const std::string jobId = jobIdValue.get<std::string>();
                TaskQueueJob job;
                json jobRow;
                jobRow["id"] = jobId;
                if (!tqm.GetJobSnapshot(jobId, job)) {
                    jobRow["state"] = "missing";
                    jobResults.push_back(std::move(jobRow));
                    continue;
                }
                jobRow["state"] = job.state;
                if (!job.attempts.empty()) {
                    const TaskQueueAttempt& attempt = job.attempts.back();
                    jobRow["attempt"] = attempt.n;
                    jobRow["exit_code"] = attempt.exitCode;
                    jobRow["check_detail"] = attempt.checkDetail;
                    const int64_t started = ParseTimestampStrToEpoch(attempt.start);
                    const int64_t ended = ParseTimestampStrToEpoch(attempt.end);
                    const int64_t durationMs = (started > 0 && ended >= started) ? (ended - started) * 1000 : 0;
                    jobRow["duration_ms"] = durationMs;
                    totalMs += durationMs;
                    if (attempt.testReportSummary.total > 0) {
                        json summary;
                        summary["total"] = attempt.testReportSummary.total;
                        summary["failed"] = attempt.testReportSummary.failed;
                        summary["skipped"] = attempt.testReportSummary.skipped;
                        summary["failed_names"] = attempt.testReportSummary.failedNames;
                        jobRow["test_report_summary"] = std::move(summary);
                    }
                }
                jobResults.push_back(std::move(jobRow));
            }
        }
        row["jobs"] = jobResults;
        row["duration_ms"] = totalMs;
        rows.push_back(std::move(row));
    }

    for (const char* childKey : {"root", "children", "cond", "then", "else", "child", "until", "handlers"}) {
        auto it = node.find(childKey);
        if (it != node.end()) CollectRoutineNodes(*it, key, tqm, rows);
    }
}

static nlohmann::json RoutineNodeResults(BtManager* btm, TaskQueueManager& tqm, const std::string& runId) {
    using json = nlohmann::json;
    json rows = json::array();
    if (!btm) return rows;
    json tree = json::parse(btm->Get(runId, false), nullptr, false);
    if (tree.is_discarded() || !tree.value("ok", false) || !tree.contains("tree")) return rows;
    CollectRoutineNodes(tree["tree"], "", tqm, rows);
    return rows;
}

// 093-3: compare a run's node results with the previous run and report newly failed / fixed nodes.
static void AddRoutineNodeDiff(nlohmann::json& resp, BtManager* btm, TaskQueueManager& tqm,
                               const nlohmann::json& runs, const nlohmann::json& nodes) {
    if (!btm || !runs.is_array() || runs.size() < 2) return;
    const auto failedNodes = [](const nlohmann::json& list) {
        std::set<std::string> out;
        for (const auto& node : list) {
            if (!node.is_object()) continue;
            const std::string state = node.value("state", std::string());
            if (state != "succeeded" && state != "skipped") out.insert(node.value("node", std::string()));
        }
        return out;
    };
    const auto previousRun = runs[runs.size() - 2];
    if (!previousRun.is_object()) return;
    const std::string previousId = previousRun.value("runId", std::string());
    if (previousId.empty()) return;
    const std::set<std::string> before = failedNodes(RoutineNodeResults(btm, tqm, previousId));
    const std::set<std::string> after = failedNodes(nodes.is_array() ? nodes : nlohmann::json::array());
    std::vector<std::string> newlyFailed, fixed;
    for (const auto& name : after) if (!before.count(name)) newlyFailed.push_back(name);
    for (const auto& name : before) if (!after.count(name)) fixed.push_back(name);
    resp["newlyFailed"] = nlohmann::json::array();
    for (const auto& name : newlyFailed) resp["newlyFailed"].push_back(name);
    resp["fixed"] = nlohmann::json::array();
    for (const auto& name : fixed) resp["fixed"].push_back(name);
}

static nlohmann::json RoutineFailedNodes(BtManager* btm, TaskQueueManager& tqm, const std::string& runId) {
    nlohmann::json failed = nlohmann::json::array();
    for (const auto& node : RoutineNodeResults(btm, tqm, runId)) {
        if (!node.is_object()) continue;
        const std::string state = node.value("state", std::string());
        if (state != "succeeded" && state != "skipped" && state != "cancelled") {
            failed.push_back(node.value("node", std::string()));
        }
    }
    return failed;
}

// Captures the final state of a routine run: advances the snapshot on success and opens a
// `routine_stale_failure` triage card on failure when the routine was stale at start.
static void FinalizeRoutineRun(RoutineManager& routines, TriageManager* triage, BtManager* btm,
                               TaskQueueManager& tqm, const std::string& name, const std::string& cwd,
                               const std::string& runId, const std::string& state,
                               bool wasStale, const nlohmann::json& diff) {
    if (state != "succeeded" && state != "failed") return;
    std::string err;
    bool alreadyFinal = false;
    routines.UpdateRun(name, runId, {{"state", state}, {"finishedAt", GetCurrentTimestampStr()}},
                       alreadyFinal, err);
    if (alreadyFinal) return;  // another caller finalized this run
    if (!wasStale) return;
    if (state == "succeeded") {
        routines.RefreshInputsSnapshot(name, cwd, "routine-run", err);
    } else if (triage) {
        triage->AddCard(BuildRoutineStaleFailureCard(
            name, runId, diff, RoutineFailedNodes(btm, tqm, runId), GetCurrentTimestampStr()));
    }
}

static bool IsFinalRoutineRunState(const std::string& state) {
    return state == "succeeded" || state == "failed" || state == "cancelled";
}

// Replaces the recorded state of an unfinished run with the live one. A run whose BT no longer
// exists is reported as "lost"; that state is never written, because the BT may only be unloaded.
static void RefreshRoutineRun(RoutineManager& routines, TriageManager* triage, BtManager* btm,
                              TaskQueueManager& tqm, const std::string& name, const std::string& cwd,
                              nlohmann::json& run) {
    using json = nlohmann::json;
    if (!run.is_object() || !btm) return;
    const std::string runId = run.value("runId", std::string());
    const std::string state = run.value("state", std::string());
    if (runId.empty() || IsFinalRoutineRunState(state)) return;
    const json tree = json::parse(btm->Get(runId, true), nullptr, false);
    if (!tree.is_object() || !tree.value("ok", false)) {
        run["state"] = "lost";
        return;
    }
    const std::string liveState = tree.value("state", state);
    if (liveState == state) return;
    std::string err;
    if (liveState == "succeeded" || liveState == "failed") {
        FinalizeRoutineRun(routines, triage, btm, tqm, name, cwd, runId, liveState,
                           run.value("staleAtStart", false), run.value("inputDiff", json::object()));
    } else {
        json patch = {{"state", liveState}};
        if (liveState == "cancelled") patch["finishedAt"] = GetCurrentTimestampStr();
        bool alreadyFinal = false;
        routines.UpdateRun(name, runId, patch, alreadyFinal, err);
    }
    run["state"] = liveState;
    if (IsFinalRoutineRunState(liveState)) run["finishedAt"] = GetCurrentTimestampStr();
}

static nlohmann::json RefreshRoutineLastRun(RoutineManager& routines, TriageManager* triage, BtManager* btm,
                                            TaskQueueManager& tqm, const std::string& name,
                                            const std::string& cwd) {
    const nlohmann::json runs = RoutineManager::ReadRuns(name);
    if (runs.empty() || !runs.back().is_object()) return nlohmann::json();
    nlohmann::json last = runs.back();
    RefreshRoutineRun(routines, triage, btm, tqm, name, cwd, last);
    return last;
}

// Run history, newest first, with live states and what started each run.
static nlohmann::json RoutineHistory(RoutineManager& routines, TriageManager* triage, BtManager* btm,
                                     TaskQueueManager& tqm, const std::string& name,
                                     const std::string& cwd) {
    using json = nlohmann::json;
    json runs = RoutineManager::ReadRuns(name);
    json rows = json::array();
    for (auto it = runs.rbegin(); it != runs.rend(); ++it) {
        if (!it->is_object()) continue;
        RefreshRoutineRun(routines, triage, btm, tqm, name, cwd, *it);
        if (!it->contains("trigger")) (*it)["trigger"] = "manual";
        rows.push_back(std::move(*it));
    }
    return json{{"ok", true}, {"name", name}, {"runs", std::move(rows)}};
}

// The steps of one run with the end of each job's log.
static nlohmann::json RoutineRunLog(BtManager* btm, TaskQueueManager& tqm, const std::string& name,
                                    std::string runId, size_t maxLines) {
    using json = nlohmann::json;
    const json runs = RoutineManager::ReadRuns(name);
    if (runId.empty() && !runs.empty() && runs.back().is_object()) {
        runId = runs.back().value("runId", std::string());
    }
    if (runId.empty()) return json{{"ok", false}, {"error", "routine '" + name + "' has not run yet"}};
    const bool known = std::any_of(runs.begin(), runs.end(), [&](const json& run) {
        return run.is_object() && run.value("runId", std::string()) == runId;
    });
    if (!known) return json{{"ok", false}, {"error", "run not found in the history of this routine: " + runId}};
    json nodes = RoutineNodeResults(btm, tqm, runId);
    for (auto& node : nodes) {
        if (!node.contains("jobs")) continue;
        for (auto& row : node["jobs"]) {
            TaskQueueJob job;
            if (!tqm.GetJobSnapshot(row.value("id", std::string()), job) || job.attempts.empty()) continue;
            const TaskQueueAttempt& attempt = job.attempts.back();
            // Most attempts do not record the path; it follows from the job id and attempt number.
            const std::wstring path =
                !attempt.logFile.empty()
                    ? Utf8ToWide(attempt.logFile)
                    : PathJoinWide(PathJoinWide(GetLogsDirectoryWide(), L"taskqueue"),
                                   Utf8ToWide(SanitizeFileNameComponent(job.id)) + L"." +
                                       std::to_wstring(attempt.n) + L".log");
            row["command"] = job.command;
            row["log_file"] = WideToUtf8(path);
            row["log_exists"] = PathExistsWide(path);
            row["log_tail"] = ToValidUtf8(StripAnsiCodes(ReadFileTailLinesWide(path, maxLines)));
        }
    }
    return json{{"ok", true}, {"name", name}, {"runId", runId}, {"nodes", std::move(nodes)}};
}

static std::string HandleRoutineRun(RoutineManager& routines, BtManager* btm,
                                    TaskQueueManager& tqm, TriageManager* triage,
                                    const std::string& name, const std::string& cwd,
                                    const std::string& taskIdIn, const std::string& originRaw,
                                    const std::string& originJson, bool wait, int timeoutMs,
                                    const std::string& trigger) {
    using json = nlohmann::json;
    if (name.empty()) return "{\"ok\":false,\"error\":\"name is required\"}";
    if (!btm) return "{\"ok\":false,\"error\":\"behavior trees are not available\"}";
    std::string err;
    json resp = json::parse(routines.PrepareRun(name, cwd), nullptr, false);
    if (resp.is_discarded() || !resp.value("ok", false)) {
        return resp.is_discarded() ? "{\"ok\":false,\"error\":\"invalid routine response\"}" : resp.dump();
    }
    const std::string runId = resp["runId"].get<std::string>();
    std::string btText = resp["bt"].get<std::string>();
    const std::string taskqueue = resp["taskqueue"].get<std::string>();
    const bool wasStale = resp.value("state", std::string()) == "stale";
    json inputDiff = json::object();
    for (const char* key : {"state", "added", "removed", "changed", "absorbed"}) {
        if (resp.contains(key)) inputDiff[key] = resp[key];
    }
    json btDef = json::parse(btText, nullptr, false);
    if (!btDef.is_object()) btDef = json::object();
    std::string taskId = taskIdIn;
    bool createdTask = false;
    if (!taskId.empty()) {
        if (!tqm.ValidateTaskActive(taskId, err)) {
            return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
        }
    } else {
        const json created = json::parse(tqm.TaskCreate("Routine: " + name,
                            btDef.value("summary", std::string()), "",
                            originRaw, err), nullptr, false);
        if (created.is_discarded() || !created.value("ok", false) ||
            created.value("id", std::string()).empty()) {
            return "{\"ok\":false,\"error\":\"failed to create task for routine run: " +
                   JsonEscape(err.empty() ? "unknown error" : err) + "\"}";
        }
        taskId = created.value("id", "");
        createdTask = true;
    }
    btDef["taskId"] = taskId;
    btText = btDef.dump();
    if (!originJson.empty()) tqm.SetBtOrigin(runId, originJson);
    json start = json::parse(btm->Start(btText, false), nullptr, false);
    if (start.is_discarded() || !start.value("ok", false)) {
        if (createdTask) {
            std::string closeErr;
            tqm.TaskClose(taskId, "failed", "routine BT start failed", closeErr);
        }
        return start.is_discarded() ? "{\"ok\":false,\"error\":\"BT start failed\"}" : start.dump();
    }
    json runRecord;
    runRecord["runId"] = runId;
    runRecord["taskId"] = taskId;
    runRecord["name"] = name;
    runRecord["state"] = "running";
    runRecord["startedAt"] = GetCurrentTimestampStr();
    runRecord["finishedAt"] = "";
    runRecord["taskqueue"] = taskqueue;
    runRecord["staleAtStart"] = wasStale;
    runRecord["inputDiff"] = inputDiff;
    if (!trigger.empty()) runRecord["trigger"] = trigger;
    routines.AppendRun(name, runRecord, err);

    json out;
    out["ok"] = true;
    out["name"] = name;
    out["runId"] = runId;
    out["taskId"] = taskId;
    out["taskqueue"] = taskqueue;
    out["state"] = "running";
    out["waited"] = false;
    out["inputsState"] = wasStale ? "stale" : "ok";
    out["inputDiff"] = inputDiff;

    if (wait) {
        json waited = json::parse(btm->Wait(runId, 0, timeoutMs, false), nullptr, false);
        const bool timedOut = waited.value("timedOut", false);
        const std::string finalState = waited.value("state", "running");
        out["waited"] = true;
        out["timedOut"] = timedOut;
        out["state"] = finalState;
        if (!timedOut) {
            FinalizeRoutineRun(routines, triage, btm, tqm, name, cwd, runId, finalState, wasStale, inputDiff);
        }
        out["nodes"] = RoutineNodeResults(btm, tqm, runId);
        AddRoutineNodeDiff(out, btm, tqm, RoutineManager::ReadRuns(name), out["nodes"]);
        out["bt"] = std::move(waited);
    } else {
        out["bt"] = std::move(start);
    }
    return out.dump();
}

// --------------------------------------------------------------------------------------------
// 093-5: routine ask. A worker LLM writes a routine definition; Hancho validates it and stores
// it as a proposal. All of this runs synchronously so `--wait` always returns the final result.
// --------------------------------------------------------------------------------------------

static std::string AskReplaceAll(std::string text, const std::string& from, const std::string& to) {
    if (from.empty()) return text;
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

static std::string AskGlobField(const std::string& rel, const std::string& field) {
    if (field == "stem") return BtPathStem(rel);
    if (field == "name" || field == "filename") return BtPathName(rel);
    if (field == "base") {
        const std::string name = BtPathName(rel);
        const size_t dot = name.find_last_of('.');
        return dot == std::string::npos ? name : name.substr(0, dot);
    }
    return rel;
}

// Expands ${foreach:<glob>:<field>:<separator>} placeholders used by the test-suite template.
static std::string AskExpandForeachTokens(const std::string& text, const std::string& cwd) {
    std::string out = text;
    const std::string prefix = "${foreach:";
    size_t pos = 0;
    while ((pos = out.find(prefix, pos)) != std::string::npos) {
        const size_t end = out.find('}', pos);
        if (end == std::string::npos) break;
        const std::string inner = out.substr(pos + prefix.size(), end - pos - prefix.size());
        const size_t first = inner.find(':');
        const std::string glob = first == std::string::npos ? inner : inner.substr(0, first);
        std::string field = "path";
        std::string separator = " ";
        if (first != std::string::npos) {
            const std::string rest = inner.substr(first + 1);
            const size_t second = rest.find(':');
            field = second == std::string::npos ? rest : rest.substr(0, second);
            if (second != std::string::npos) separator = rest.substr(second + 1);
        }
        std::vector<std::string> matches;
        ExpandBtGlob(cwd, glob, {}, matches);
        std::string joined;
        for (size_t i = 0; i < matches.size(); ++i) {
            if (i) joined += separator;
            joined += AskGlobField(matches[i], field);
        }
        out.replace(pos, end - pos + 1, joined);
        pos += joined.size();
    }
    return out;
}

static std::string AskReplaceVarTokens(std::string text, const std::string& var,
                                       const std::string& rel) {
    const std::string prefix = "${" + var + ".";
    size_t pos = 0;
    while ((pos = text.find(prefix, pos)) != std::string::npos) {
        const size_t end = text.find('}', pos);
        if (end == std::string::npos) break;
        const std::string field = text.substr(pos + prefix.size(), end - pos - prefix.size());
        const std::string value = AskGlobField(rel, field);
        text.replace(pos, end - pos + 1, value);
        pos += value.size();
    }
    return text;
}

static json AskExpandJson(const json& node, const std::string& var, const std::string& rel) {
    if (node.is_array()) {
        json out = json::array();
        for (const auto& child : node) out.push_back(AskExpandJson(child, var, rel));
        return out;
    }
    if (node.is_object()) {
        json out = json::object();
        for (auto it = node.begin(); it != node.end(); ++it) {
            if (it.value().is_string()) {
                out[it.key()] = AskReplaceVarTokens(AskExpandForeachTokens(it.value().get<std::string>(), ""), var, rel);
            } else {
                out[it.key()] = AskExpandJson(it.value(), var, rel);
            }
        }
        return out;
    }
    return node;
}

// Dry-run: expand foreach globs into the concrete list of jobs that would run, and reject
// definitions that contain unattended-hostile nodes or chained commands.
static json AskDryRun(const json& bt, const std::string& cwd, std::string& outError) {
    json jobs = json::array();
    std::function<void(const json&, const std::string&)> walk = [&](const json& node,
                                                                    const std::string& key) {
        if (!outError.empty()) return;
        if (node.is_array()) {
            int index = 0;
            for (const auto& child : node) walk(child, key + "/" + std::to_string(index++));
            return;
        }
        if (!node.is_object()) return;
        const std::string type = node.value("type", std::string());
        if (type == "worker" || type == "escalate") {
            outError = "routine must not contain '" + type +
                       "' nodes (it has to run unattended without a worker or escalation)";
            return;
        }
        if (type == "job" || type == "exec") {
            if (node.contains("batch") && node["batch"].is_array()) {
                for (const auto& item : node["batch"]) {
                    if (!item.is_object()) continue;
                    std::string command = AskExpandForeachTokens(item.value("command", std::string()), cwd);
                    std::string chainError;
                    if (!CheckChainGuard(command, chainError)) {
                        outError = "ChainGuard: " + chainError;
                        return;
                    }
                    json row;
                    row["node"] = node.value("id", key) + ":" + item.value("id", std::string());
                    row["command"] = command;
                    row["summary"] = node.value("summary", std::string());
                    jobs.push_back(std::move(row));
                }
            } else {
                std::string command = AskExpandForeachTokens(node.value("command", std::string()), cwd);
                std::string chainError;
                if (!CheckChainGuard(command, chainError)) {
                    outError = "ChainGuard: " + chainError;
                    return;
                }
                json row;
                row["node"] = node.value("id", key);
                row["command"] = command;
                row["summary"] = node.value("summary", std::string());
                jobs.push_back(std::move(row));
            }
        } else if (type == "foreach") {
            std::vector<std::string> excludes;
            if (node.contains("exclude") && node["exclude"].is_array()) {
                for (const auto& item : node["exclude"]) {
                    if (item.is_string()) excludes.push_back(item.get<std::string>());
                }
            }
            std::vector<std::string> matches;
            ExpandBtGlob(cwd, node.value("glob", std::string()), excludes, matches);
            const std::string var = node.value("as", std::string("item"));
            for (const auto& rel : matches) {
                walk(AskExpandJson(node.value("do", json::object()), var, rel), key + "[" + rel + "]");
            }
        }
        for (const char* childKey : {"root", "children", "cond", "then", "else", "child", "until", "handlers"}) {
            auto it = node.find(childKey);
            if (it != node.end()) walk(*it, key);
        }
    };
    walk(bt.value("root", json::object()), "");

    json out = json::object();
    out["jobs"] = std::move(jobs);
    out["count"] = out["jobs"].size();
    out["expanded"] = true;
    return out;
}

static json AskSelectWorkers(BtManager* btm, bool& outUsedDefault) {
    json candidates = json::array();
    llm::Config cfg;
    std::string err;
    if (llm::Load(llm::DefaultPath(), cfg, err)) {
        for (const auto& entry : llm::Usable(cfg, llm::kAgent)) {
            if (btm && btm->IsDown(entry.engine, entry.model)) continue;
            json candidate;
            candidate["engine"] = entry.engine;
            candidate["model"] = entry.model;
            candidate["rank"] = entry.rank;
            candidates.push_back(std::move(candidate));
        }
    }
    outUsedDefault = candidates.empty();
    if (outUsedDefault) {
        json candidate;
        candidate["engine"] = btm ? btm->DefaultEngine() : std::string("agy");
        candidate["model"] = "";
        candidate["rank"] = 0;
        candidates.push_back(std::move(candidate));
    }
    return candidates;
}

struct AskWorkerResult {
    bool ok = false;
    json value = json::object();
    std::string error;
    std::string engine;
    std::string model;
    bool usedDefault = false;
};

static AskWorkerResult AskRunWorker(BtManager* btm, const std::string& cwd,
                                    const std::string& prompt, const json& candidates,
                                    bool usedDefault, int timeoutMs) {
    AskWorkerResult result;
    if (!btm) {
        result.error = "behavior trees are not available";
        return result;
    }
    result.usedDefault = usedDefault;
    result.engine = candidates.empty() ? std::string() : candidates[0].value("engine", std::string());
    result.model = candidates.empty() ? std::string() : candidates[0].value("model", std::string());

    json schema = {
        {"type", "object"},
        {"required", json::array({"name", "summary", "bt", "inputs", "notes", "rationale"})},
        {"properties", {
            {"name", {{"type", "string"}}},
            {"summary", {{"type", "string"}}},
            {"bt", {{"type", "object"}}},
            {"inputs", {{"type", "array"}, {"items", {{"type", "string"}}}}},
            {"notes", {{"type", "string"}}},
            {"rationale", {{"type", "string"}}}
        }}
    };

    static std::atomic<int> sequence{0};
    const std::string stamp = SanitizeFileNameComponent(GetCurrentTimestampStr());
    const std::string btId = "routine-ask-" + stamp + "-" + std::to_string(++sequence);
    json bt = {
        {"id", btId},
        {"summary", "Generate a Hancho routine proposal"},
        {"cwd", cwd},
        {"taskqueue", "routine-ask"},
        {"vars", {{"dollar", "$"}}},
        {"root", {
            {"type", "worker"},
            {"id", "ask"},
            {"summary", "Ask an LLM for a routine definition"},
            {"prompt", prompt},
            {"timeoutSec", 900},
            {"outputSchema", schema}
        }}
    };
    if (usedDefault) {
        bt["root"]["engine"] = result.engine;
        bt["root"]["model"] = result.model;
    } else {
        bt["root"]["engines"] = candidates;
    }

    json start = json::parse(btm->Start(bt.dump(), false), nullptr, false);
    if (start.is_discarded() || !start.value("ok", false)) {
        result.error = start.is_discarded() ? "failed to start routine ask worker"
                                            : start.value("error", start.dump());
        return result;
    }
    json waited = json::parse(btm->Wait(btId, 0, timeoutMs, false), nullptr, false);
    if (waited.is_discarded()) {
        result.error = "routine ask worker did not return a state";
        return result;
    }
    const std::string state = waited.value("state", std::string());
    if (waited.value("timedOut", false) || (state != "succeeded" && state != "failed" && state != "cancelled")) {
        result.error = "routine ask worker did not finish in time (state=" + state + ")";
        return result;
    }
    if (state != "succeeded") {
        std::string detail = waited.value("detail", std::string());
        json tree = json::parse(btm->Get(btId, false), nullptr, false);
        if (!tree.is_discarded() && tree.contains("tree")) {
            std::function<void(const json&)> findDetail = [&](const json& node) {
                if (node.is_array()) { for (const auto& c : node) findDetail(c); return; }
                if (!node.is_object()) return;
                if (node.contains("status") && node["status"].is_object() &&
                    node.value("id", std::string()) == "ask") {
                    const std::string d = node["status"].value("detail", std::string());
                    if (!d.empty()) detail = d;
                }
                for (auto it = node.begin(); it != node.end(); ++it) findDetail(it.value());
            };
            findDetail(tree["tree"]);
        }
        result.error = "routine ask worker failed: " + (detail.empty() ? state : detail);
        return result;
    }

    const std::wstring resultPath = BtManager::GetBtResultFileWide(btId, btId + "-ask-1");
    if (!PathExistsWide(resultPath)) {
        result.error = "routine ask worker produced no result file";
        return result;
    }
    json value = json::parse(ReadFileUtf8Wide(resultPath), nullptr, false);
    if (value.is_discarded() || !value.is_object()) {
        result.error = "routine ask worker result is not a JSON object";
        return result;
    }
    result.ok = true;
    result.value = std::move(value);
    return result;
}

static std::string AskBuildPrompt(const std::string& requestText, const std::string& cwd,
                                  const std::string& name, bool fix,
                                  const json& existing, const json& diff,
                                  const json& lastRun, const json& nodes,
                                  const std::string& logTail, const std::string& extraError) {
    std::ostringstream oss;
    oss << "You are helping the Hancho supervisor create or update a saved routine.\n\n"
        << "Request from the user:\n" << requestText << "\n\n"
        << "Working directory (cwd): " << cwd << "\n"
        << "Routine name: " << (name.empty() ? std::string("(choose a short kebab-case name)") : name) << "\n"
        << "Mode: " << (fix ? "FIX an existing routine" : "CREATE a new routine") << "\n\n";
    if (!extraError.empty()) {
        oss << "A previous attempt was rejected. Fix these problems:\n" << extraError << "\n\n";
    }
    oss << "A routine is a JSON file with these fields: name, summary, cwd, bt, inputs, notes.\n"
        << "`bt` is the behavior-tree definition: {id, summary, root:{type, children:[...]}}.\n"
        << "Use `job` nodes with a single command and `foreach` nodes with a glob/`do` body.\n"
        << "In commands, ${foreach:<glob>:<field>:<separator>} expands to every matching file;\n"
        << "inside a foreach body, ${<as>.stem} / ${<as>.name} refer to the current match.\n"
        << "Prefer a foreach node with globs over a fixed list of files.\n"
        << "Do not use `worker` or `escalate` nodes: a routine must run unattended.\n"
        << "Do not chain commands (&&, ||, ;, newline); use separate job nodes instead.\n\n";
    oss << "Reference example (`bt template test-suite`):\n"
        << BtTemplateDefinition("test-suite").dump(2) << "\n\n";
    oss << "Existing routines in this project:\n";
    oss << "[routine names and summaries are supplied by Hancho]\n\n";
    if (fix) {
        oss << "Current definition:\n" << existing.dump(2) << "\n\n"
            << "routine check diff:\n" << diff.dump(2) << "\n\n"
            << "Last run:\n" << lastRun.dump(2) << "\n\n"
            << "Per-node results:\n" << nodes.dump(2) << "\n\n"
            << "Failed node log tail:\n" << logTail << "\n\n";
    }
    oss << "Read the repository under cwd to confirm the real build and test commands.\n"
        << "Write ONLY a JSON object with name, summary, bt, inputs, notes and rationale to the\n"
        << "file named by the PC_BT_RESULT_FILE environment variable. `rationale` explains your\n"
        << "choice to the person who will approve the proposal.\n";
    // The BT engine expands ${...} in a worker prompt; keep the literal foreach syntax intact
    // by spelling the dollar sign through a variable that is set to "$" on the ask tree.
    return AskReplaceAll(oss.str(), "${", "${dollar}{");
}

// Main entry point shared by the IPC action and the triage `update_routine` candidate.
static std::string HandleRoutineAsk(RoutineManager& routines, BtManager* btm,
                                    TaskQueueManager* tqm, const std::string& requestText,
                                    const std::string& requestedName, const std::string& cwd,
                                    const std::string& scope, const std::string& by,
                                    int timeoutMs) {
    using json = nlohmann::json;
    const std::string name = requestedName.empty() ? std::string("ask-") + SanitizeFileNameComponent(
                                  requestText.substr(0, 40)) : requestedName;
    if (!RoutineManager::ValidName(name)) {
        return json{{"ok", false}, {"error", "invalid routine name: " + name}}.dump();
    }

    bool fix = false;
    json existing = json::object();
    json diff = json::object();
    json lastRun = json::object();
    json nodes = json::array();
    std::string logTail;
    if (RoutineManager::HasProposal(name, cwd)) {
        json proposal = RoutineManager::ReadProposal(name, cwd);
        if (!proposal.is_null()) {
            fix = true;
            existing = proposal;
            diff = proposal.value("proposal", json::object()).value("diff", json::object());
        }
    } else {
        std::string foundScope;
        bool found = false;
        const std::wstring defPath = RoutineManager::DefinitionPathWide(name, "", cwd, &foundScope, &found);
        if (found) {
            fix = true;
            existing = json::parse(ReadFileUtf8Wide(defPath), nullptr, false);
            json check = json::parse(routines.Check(name, cwd), nullptr, false);
            if (!check.is_discarded() && check.value("ok", false)) diff = check;
        }
    }
    if (fix && existing.is_object()) {
        json shown = json::parse(routines.Show(name, cwd), nullptr, false);
        if (!shown.is_discarded() && shown.value("ok", false)) {
            if (shown.contains("lastRun") && shown["lastRun"].is_object()) lastRun = shown["lastRun"];
            if (shown.contains("nodes") && shown["nodes"].is_array()) nodes = shown["nodes"];
        }
        if (tqm && nodes.is_array()) {
            for (const auto& node : nodes) {
                if (!node.is_object()) continue;
                const std::string state = node.value("state", std::string());
                if (state == "succeeded" || state == "skipped") continue;
                if (!node.contains("jobs") || !node["jobs"].is_array()) continue;
                for (const auto& job : node["jobs"]) {
                    if (!job.is_object()) continue;
                    TaskQueueJob snapshot;
                    if (!tqm->GetJobSnapshot(job.value("id", std::string()), snapshot)) continue;
                    if (snapshot.attempts.empty()) continue;
                    const std::wstring log = Utf8ToWide(snapshot.attempts.back().lastLinesFile);
                    if (!log.empty() && PathExistsWide(log)) {
                        logTail = ReadFileUtf8Wide(log);
                        if (logTail.size() > 4000) logTail = logTail.substr(logTail.size() - 4000);
                        break;
                    }
                }
                if (!logTail.empty()) break;
            }
        }
    }

    bool usedDefault = false;
    const json candidates = AskSelectWorkers(btm, usedDefault);
    std::string extraError;
    AskWorkerResult worker;
    json resultValue;
    json dryRun = json::object();
    std::string validationError;
    int usedAttempts = 0;

    for (int attempt = 0; attempt < 2; ++attempt) {
        usedAttempts = attempt + 1;
        const std::string prompt = AskBuildPrompt(requestText, cwd, name, fix, existing, diff,
                                                  lastRun, nodes, logTail, extraError);
        worker = AskRunWorker(btm, cwd, prompt, candidates, usedDefault, timeoutMs);
        if (!worker.ok) {
            return json{{"ok", false}, {"error", worker.error},
                        {"engine", worker.engine}, {"model", worker.model}}.dump();
        }
        resultValue = worker.value;
        validationError.clear();
        json bt = json::parse(resultValue.value("bt", json::object()).dump(), nullptr, false);
        std::string btJson = bt.is_discarded() ? std::string() : bt.dump();
        if (btJson.empty() || !bt.is_object() || !bt.contains("root")) {
            validationError = "the proposed 'bt' must be an object with a root node";
        } else {
            if (btm) {
                json validated = json::parse(btm->Validate(btJson, true), nullptr, false);
                if (validated.is_discarded() || !validated.value("ok", false) ||
                    !validated.value("valid", false)) {
                    validationError = validated.is_discarded()
                                          ? "strict BT validation failed"
                                          : validated.value("error", validated.dump());
                }
            }
            if (validationError.empty()) {
                dryRun = AskDryRun(bt, cwd, validationError);
            }
        }
        if (validationError.empty()) break;
        if (attempt == 0) {
            extraError = validationError + "\nWrite a corrected definition now.";
            continue;
        }
        return json{{"ok", false},
                    {"error", "proposed routine failed validation after one fix: " + validationError},
                    {"engine", worker.engine}, {"model", worker.model},
                    {"dryRun", dryRun}}.dump();
    }

    const std::string resultName = resultValue.value("name", name);
    if (!RoutineManager::ValidName(resultName)) {
        return json{{"ok", false}, {"error", "worker returned an invalid routine name: " + resultName}}.dump();
    }
    std::vector<std::string> inputs;
    if (resultValue.contains("inputs") && resultValue["inputs"].is_array()) {
        for (const auto& input : resultValue["inputs"]) {
            if (input.is_string()) inputs.push_back(input.get<std::string>());
        }
    }
    const std::string effectiveScope = scope.empty() ? std::string("project") : scope;
    json meta = {
        {"request", requestText},
        {"rationale", resultValue.value("rationale", std::string())},
        {"engine", worker.engine},
        {"model", worker.model},
        {"usedDefaultEngine", usedDefault},
        {"diff", diff},
        {"dryRun", dryRun},
        {"at", GetCurrentTimestampStr()},
        {"by", by}
    };
    json saved = json::parse(routines.SaveProposal(
        resultName, resultValue.value("bt", json::object()).dump(), inputs,
        resultValue.value("summary", std::string()), resultValue.value("notes", std::string()),
        effectiveScope, cwd, by,
        "routine ask" + std::string(fix ? " (fix)" : " (create)") + ": " + requestText, meta),
        nullptr, false);
    if (saved.is_discarded() || !saved.value("ok", false)) {
        return saved.is_discarded() ? json{{"ok", false}, {"error", "failed to save proposal"}}.dump()
                                    : saved.dump();
    }

    json out = json{{"ok", true}};
    out["name"] = resultName;
    out["status"] = "proposed";
    out["scope"] = effectiveScope;
    out["engine"] = worker.engine;
    out["model"] = worker.model;
    out["usedDefaultEngine"] = usedDefault;
    out["rationale"] = resultValue.value("rationale", std::string());
    out["summary"] = resultValue.value("summary", std::string());
    out["dryRun"] = dryRun;
    out["attempts"] = usedAttempts;
    out["proposal"] = saved;
    if (usedDefault) {
        out["warning"] = "agent LLM list is empty; used the default engine";
    }
    return out.dump();
}

namespace {

bool IsHighFreqPollingAction(const std::string& action) {
    return action == "ping" ||
           action == "list" || action == "get_agent_state" || action == "get_worker_state" ||
           action == "get_process_output" || action == "get_agent_stream" || action == "get_worker_stream" ||
           action == "taskqueue_counts" || action == "taskqueue_changes" ||
           action == "taskqueue_list" || action == "taskqueue_get" ||
           action == "status" || action == "status_digest" ||
           action == "task_list" || action == "task_show" ||
           action == "direction_list" || action == "direction_show" ||
           action == "bt_list" || action == "bt_get" ||
           action == "triage_list" || action == "triage_get" ||
           action == "memory_storage_stats" || action == "memory_stats" ||
           action == "chat_status" || action == "chat_inbox" || action == "chat_peers" ||
           action == "routine_list" || action == "routine_schedule_list" ||
           action == "routine_history" || action == "usage_stats" ||
           action == "translate_status" || action == "translate_get" ||
           action == "get_usage_history" || action == "get_usage_daily" ||
           action == "config_get" || action == "output" || action == "logs" ||
           action == "remote_processes" || action == "remote_taskqueues" ||
           action == "power_status" || action == "taskqueue_resource_locks" ||
           action == "engine_health" ||
           // Long-poll slices from mcp_server wait loops must not append an IPC_REQ line each slice.
           action == "bt_wait" || action == "bt_wait_many" ||
           action == "taskqueue_wait" || action == "chat_wait";
}

struct PollingIpcSummaryState {
    std::mutex mu;
    std::map<std::string, int64_t> counts;
    uint64_t lastFlushMs = GetNowTickMs();
};

PollingIpcSummaryState& GetPollingIpcSummaryState() {
    static PollingIpcSummaryState state;
    return state;
}

void WritePollingIpcSummary(const std::map<std::string, int64_t>& flushSnapshot) {
    if (flushSnapshot.empty()) return;
    std::ostringstream oss;
    bool first = true;
    for (const auto& kv : flushSnapshot) {
        if (!first) oss << ", ";
        first = false;
        oss << kv.first << " x" << kv.second;
    }
    WriteAuditLog("IPC_SUMMARY", oss.str());
}

void RecordPollingIpcForSummary(const std::string& action) {
    if (action == "ping") return;
    auto& state = GetPollingIpcSummaryState();
    std::map<std::string, int64_t> flushSnapshot;
    {
        std::lock_guard<std::mutex> lock(state.mu);
        state.counts[action]++;
        const uint64_t now = GetNowTickMs();
        if (now - state.lastFlushMs >= 60000) {
            flushSnapshot.swap(state.counts);
            state.lastFlushMs = now;
        }
    }
    WritePollingIpcSummary(flushSnapshot);
}

} // namespace

static void FlushPollingIpcSummary() {
    auto& state = GetPollingIpcSummaryState();
    std::map<std::string, int64_t> flushSnapshot;
    {
        std::lock_guard<std::mutex> lock(state.mu);
        if (state.counts.empty()) return;
        flushSnapshot.swap(state.counts);
        state.lastFlushMs = GetNowTickMs();
    }
    WritePollingIpcSummary(flushSnapshot);
}

namespace {
constexpr uint64_t kMemoryStorageStatsCacheTtlMs = 5000;
std::mutex g_memStorageStatsCacheMutex;
bool g_memStorageStatsCacheValid = false;
uint64_t g_memStorageStatsCacheTick = 0;
std::wstring g_memStorageStatsCacheDataDir;
memory::MemoryStorageStats g_memStorageStatsCache;

void InvalidateMemoryStorageStatsCache() {
    std::lock_guard<std::mutex> lock(g_memStorageStatsCacheMutex);
    g_memStorageStatsCacheValid = false;
}

memory::MemoryStorageStats GetCachedMemoryStorageStats() {
    const std::wstring dataDir = GetEffectiveDataDirectoryWide();
    const uint64_t now = GetNowTickMs();
    std::lock_guard<std::mutex> lock(g_memStorageStatsCacheMutex);
    if (g_memStorageStatsCacheValid && g_memStorageStatsCacheDataDir == dataDir &&
        now >= g_memStorageStatsCacheTick &&
        now - g_memStorageStatsCacheTick < kMemoryStorageStatsCacheTtlMs) {
        return g_memStorageStatsCache;
    }
    g_memStorageStatsCache = memory::GetMemoryStorageStats();
    g_memStorageStatsCacheDataDir = dataDir;
    g_memStorageStatsCacheTick = now;
    g_memStorageStatsCacheValid = true;
    return g_memStorageStatsCache;
}

CachedJsonFile<nlohmann::json>& ConfigJsonCache() {
    static CachedJsonFile<nlohmann::json> cache;
    return cache;
}
} // namespace

std::string IpcServer::HandleRequestJson(const std::string& reqJson) {
    std::string action = JsonGetString(reqJson, "action", "");
    if (IsHighFreqPollingAction(action)) {
        RecordPollingIpcForSummary(action);
    } else {
        WriteAuditLog("IPC_REQ", RedactIpcToken(reqJson));
    }
    std::ostringstream oss;

    if (action == "echo_large") {
        // Used by IPC codec smoke tests: returns a payload of the requested size.
        const int size = static_cast<int>(std::max<int>(0, std::min<int>(1048576,
            static_cast<int>(JsonGetInt(reqJson, "size", 0)))));
        json out;
        out["ok"] = true;
        out["size"] = size;
        out["data"] = std::string(static_cast<size_t>(size), 'x');
        return out.dump();
    }
    if (action == "ping") {
        return "{\"ok\":true,\"status\":\"running\",\"pid\":" +
               std::to_string(GetCurrentProcessId()) + ",\"headless\":" +
               std::string(headless_ ? "true" : "false") + "}";
    }
    else if (action == "triage_list") {
        if (!triageManager_) return "{\"ok\":false,\"error\":\"triage manager is unavailable\"}";
        nlohmann::json req = nlohmann::json::parse(reqJson, nullptr, false);
        const bool hasSince = req.is_object() &&
                              (req.contains("since_version") || req.contains("sinceVersion"));
        const int64_t sinceVer = hasSince
            ? (req.contains("since_version") ? req.value("since_version", int64_t(-1))
                                             : req.value("sinceVersion", int64_t(-1)))
            : int64_t(-1);
        return triageManager_->List(JsonGetString(reqJson, "state", "pending"), sinceVer, hasSince);
    }
    else if (action == "triage_get") {
        return triageManager_ ? triageManager_->Get(JsonGetString(reqJson, "id", ""))
                              : "{\"ok\":false,\"error\":\"triage manager is unavailable\"}";
    }
    else if (action == "status" || action == "status_digest") {
        const bool brief = JsonGetBool(reqJson, "brief", false);
        int maxItems = brief ? 5 : 20;
        const int64_t requestedLimit = JsonGetInt(reqJson, "limit", 0);
        if (requestedLimit > 0) maxItems = static_cast<int>(std::min<int64_t>(requestedLimit, 100));
        nlohmann::json out = nlohmann::json::parse(tqm_.StatusDigest(maxItems, brief), nullptr, false);
        if (!out.is_object()) out = nlohmann::json{{"ok", false}, {"error", "status digest failed"}};
        out["ok"] = true;
        out["brief"] = brief;
        out["generated_at"] = GetCurrentTimestampStr();
        if (!out.contains("counts") || !out["counts"].is_object()) out["counts"] = nlohmann::json::object();
        if (!out.contains("truncated") || !out["truncated"].is_object()) out["truncated"] = nlohmann::json::object();

        if (btm_) {
            nlohmann::json bt = nlohmann::json::parse(btm_->StatusDigest(brief, maxItems), nullptr, false);
            if (bt.is_object()) {
                out["trees"] = bt.value("trees", nlohmann::json::array());
                const nlohmann::json bc = bt.value("counts", nlohmann::json::object());
                out["counts"]["trees_active"] = bc.value("active", 0);
                out["counts"]["trees_running"] = bc.value("running", 0);
                out["counts"]["trees_waiting"] = bc.value("waiting", 0);
                out["counts"]["trees_planned"] = bc.value("planned", 0);
                out["truncated"]["trees"] = bt.value("truncated", 0);
            }
        } else {
            out["trees"] = nlohmann::json::array();
            out["counts"]["trees_active"] = 0;
        }

        auto clip = [](std::string text, size_t maxChars) {
            if (text.size() <= maxChars) return text;
            size_t cut = maxChars;
            while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
            return text.substr(0, cut) + "...";
        };

        nlohmann::json triage = nlohmann::json::object();
        triage["cards"] = nlohmann::json::array();
        triage["counts"] = nlohmann::json::object();
        triage["truncated"] = 0;
        int triagePending = 0;
        if (triageManager_) {
            nlohmann::json tl = nlohmann::json::parse(triageManager_->List("pending", -1, false), nullptr, false);
            if (tl.is_object()) {
                if (tl.contains("counts") && tl["counts"].is_object()) triage["counts"] = tl["counts"];
                triage["mode"] = tl.value("mode", std::string());
                triage["llmMode"] = tl.value("llmMode", std::string());
                const nlohmann::json cards = tl.value("cards", nlohmann::json::array());
                triagePending = static_cast<int>(cards.size());
                int shown = 0;
                for (const auto& card : cards) {
                    if (!card.is_object()) continue;
                    if (shown >= maxItems) {
                        triage["truncated"] = triage["truncated"].get<int>() + 1;
                        continue;
                    }
                    ++shown;
                    nlohmann::json item;
                    item["id"] = card.value("id", std::string());
                    item["kind"] = card.value("kind", std::string());
                    item["state"] = card.value("state", std::string());
                    const nlohmann::json target = card.value("target", nlohmann::json::object());
                    if (target.is_object()) {
                        nlohmann::json t;
                        for (const char* key : {"jobId", "processId", "btId", "directionId",
                                                "taskId", "queue", "name"}) {
                            auto it = target.find(key);
                            if (it != target.end() && it->is_string() && !it->get<std::string>().empty())
                                t[key] = *it;
                        }
                        if (!t.is_null()) item["target"] = std::move(t);
                    }
                    if (card.contains("candidates") && card["candidates"].is_array())
                        item["candidates"] = static_cast<int>(card["candidates"].size());
                    std::string summary;
                    const nlohmann::json info = card.value("info", nlohmann::json::object());
                    if (info.is_object()) {
                        auto pickSummary = [&](const char* section) {
                            if (!summary.empty()) return;
                            auto sit = info.find(section);
                            if (sit == info.end() || !sit->is_array()) return;
                            for (const auto& entry : *sit) {
                                if (!entry.is_object()) continue;
                                const std::string k = entry.value("k", std::string());
                                if (k != "summary" && k != "direction") continue;
                                summary = entry.value("text", std::string());
                                if (summary.empty() && entry.contains("v") && entry["v"].is_string())
                                    summary = entry["v"].get<std::string>();
                                if (!summary.empty()) return;
                            }
                        };
                        pickSummary("intent");
                        pickSummary("cause");
                    }
                    if (!summary.empty()) item["summary"] = clip(summary, 160);
                    const nlohmann::json rec = card.value("recommendation", nlohmann::json::object());
                    if (rec.is_object()) {
                        nlohmann::json r;
                        if (rec.contains("candidateId") && rec["candidateId"].is_string())
                            r["candidate"] = rec["candidateId"];
                        if (rec.contains("confidence") && rec["confidence"].is_string())
                            r["confidence"] = rec["confidence"];
                        if (!r.is_null()) item["recommendation"] = std::move(r);
                    }
                    item["created_at"] = card.value("createdAt", std::string());
                    triage["cards"].push_back(std::move(item));
                }
            }
        }
        out["triage"] = std::move(triage);
        out["counts"]["triage_pending"] = triagePending;

        std::vector<std::string> fieldPaths;
        nlohmann::json reqObj = nlohmann::json::parse(reqJson, nullptr, false);
        if (reqObj.is_object() && reqObj.contains("fields")) {
            const nlohmann::json& fields = reqObj["fields"];
            auto addPath = [&](const std::string& text) {
                size_t pos = 0;
                while (pos <= text.size()) {
                    size_t comma = text.find(',', pos);
                    std::string item = text.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                    size_t begin = 0;
                    while (begin < item.size() && std::isspace(static_cast<unsigned char>(item[begin]))) ++begin;
                    size_t end = item.size();
                    while (end > begin && std::isspace(static_cast<unsigned char>(item[end - 1]))) --end;
                    item = item.substr(begin, end - begin);
                    if (!item.empty()) fieldPaths.push_back(item);
                    if (comma == std::string::npos) break;
                    pos = comma + 1;
                }
            };
            if (fields.is_array()) {
                for (const auto& entry : fields) {
                    if (entry.is_string()) addPath(entry.get<std::string>());
                }
            } else if (fields.is_string()) {
                addPath(fields.get<std::string>());
            }
        }
        if (!fieldPaths.empty()) {
            nlohmann::json filtered = nlohmann::json::object();
            if (out.contains("ok")) filtered["ok"] = out["ok"];
            if (out.contains("error")) filtered["error"] = out["error"];
            if (out.contains("hint")) filtered["hint"] = out["hint"];
            for (const std::string& path : fieldPaths) {
                std::vector<std::string> parts;
                size_t pos = 0;
                while (pos <= path.size()) {
                    size_t dot = path.find('.', pos);
                    std::string item = path.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
                    if (!item.empty()) parts.push_back(item);
                    if (dot == std::string::npos) break;
                    pos = dot + 1;
                }
                if (parts.empty()) continue;
                const nlohmann::json* cur = &out;
                for (const std::string& part : parts) {
                    if (!cur->is_object()) { cur = nullptr; break; }
                    auto it = cur->find(part);
                    if (it == cur->end()) { cur = nullptr; break; }
                    cur = &*it;
                }
                if (!cur) continue;
                nlohmann::json* dst = &filtered;
                for (size_t i = 0; i + 1 < parts.size(); ++i) {
                    if (!dst->contains(parts[i]) || !(*dst)[parts[i]].is_object())
                        (*dst)[parts[i]] = nlohmann::json::object();
                    dst = &(*dst)[parts[i]];
                }
                (*dst)[parts.back()] = *cur;
            }
            out = std::move(filtered);
        }
        return out.dump();
    }
    else if (action == "permit_draft") {
        return permitDraft_ ? permitDraft_->Start(JsonGetString(reqJson, "request", ""))
                            : "{\"ok\":false,\"error\":\"permit draft is unavailable\"}";
    }
    else if (action == "permit_draft_get") {
        return permitDraft_ ? permitDraft_->Get(JsonGetString(reqJson, "draftId", ""))
                            : "{\"ok\":false,\"error\":\"permit draft is unavailable\"}";
    }
    else if (action == "triage_advise") {
        return triageManager_ ? triageManager_->RequestAdvice(JsonGetString(reqJson, "id", ""))
                              : "{\"ok\":false,\"error\":\"triage manager is unavailable\"}";
    }
    else if (action == "triage_decide") {
        if (!triageManager_) return "{\"ok\":false,\"error\":\"triage manager is unavailable\"}";
        nlohmann::json request = nlohmann::json::parse(reqJson, nullptr, false);
        if (!request.is_object()) return "{\"ok\":false,\"error\":\"invalid JSON request\"}";
        nlohmann::json params = request.value("params", nlohmann::json::object());
        if (!params.is_object()) return "{\"ok\":false,\"error\":\"params must be an object\"}";
        return triageManager_->Decide(JsonGetString(reqJson, "id", ""),
                                      JsonGetString(reqJson, "candidateId", JsonGetString(reqJson, "candidate_id", "")),
                                      JsonGetString(reqJson, "reason", ""), params,
                                      JsonGetString(reqJson, "by", "human"));
    }
    else if (action == "triage_handoff") {
        if (!triageManager_) return "{\"ok\":false,\"error\":\"triage manager is unavailable\"}";
        nlohmann::json request = nlohmann::json::parse(reqJson, nullptr, false);
        if (!request.is_object()) return "{\"ok\":false,\"error\":\"invalid JSON request\"}";
        std::vector<std::string> ids;
        auto idsIt = request.find("ids");
        if (idsIt != request.end() && idsIt->is_array()) {
            for (const auto& v : *idsIt) if (v.is_string()) ids.push_back(v.get<std::string>());
        }
        const std::string single = request.value("id", std::string());
        if (!single.empty()) ids.push_back(single);
        const bool all = request.value("all", false);
        if (!all && ids.empty()) return "{\"ok\":false,\"error\":\"triage_handoff needs ids or all\"}";
        return triageManager_->Handoff(ids, all);
    }
    else if (action == "triage_manual") {
        return triageManager_ ? triageManager_->MarkManual(JsonGetString(reqJson, "id", ""))
                              : "{\"ok\":false,\"error\":\"triage manager is unavailable\"}";
    }
    else if (action == "triage_ack") {
        return triageManager_ ? triageManager_->Acknowledge(JsonGetString(reqJson, "id", ""),
                                  JsonGetBool(reqJson, "all_auto", JsonGetBool(reqJson, "allAuto", false)))
                              : "{\"ok\":false,\"error\":\"triage manager is unavailable\"}";
    }
    else if (action == "translate_get" || action == "translate_status" || action == "translate_clear") {
        TranslationStore* store = ActiveTranslationStore();
        if (!store) return "{\"ok\":false,\"error\":\"translation store is unavailable\"}";
        if (action == "translate_status") return store->Status();
        if (action == "translate_clear") return store->Clear(JsonGetString(reqJson, "lang", ""));
        nlohmann::json request = nlohmann::json::parse(reqJson, nullptr, false);
        if (!request.is_object()) return "{\"ok\":false,\"error\":\"invalid JSON request\"}";
        std::vector<std::string> texts;
        auto textsIt = request.find("texts");
        if (textsIt != request.end() && textsIt->is_array()) {
            for (const auto& v : *textsIt) if (v.is_string()) texts.push_back(v.get<std::string>());
        }
        if (request.contains("text") && request["text"].is_string()) texts.push_back(request["text"].get<std::string>());
        const std::string lang = request.value("lang", std::string());
        if (lang.empty()) return "{\"ok\":false,\"error\":\"translate_get requires lang (ja or es)\"}";
        return store->Get(texts, lang, request.value("field", std::string()));
    }
    else if (action == "gui_status") {
        // A GUI client can ask whether a dashboard is available without starting one.
        bool canShow = false;
        {
            std::lock_guard<std::mutex> lock(cbMutex_);
            canShow = !!guiShowCb_;
        }
        return "{\"ok\":true,\"headless\":" + std::string(headless_ ? "true" : "false")
               + ",\"canShowGui\":" + std::string(canShow ? "true" : "false") + "}";
    }
    else if (action == "gui_show") {
        // Ask the core host to expose the dashboard. In a --headless host this
        // starts the dashboard window in the host process; the calling GUI
        // process exits afterwards.
        std::function<void()> showCb;
        {
            std::lock_guard<std::mutex> lock(cbMutex_);
            showCb = guiShowCb_;
        }
        if (!showCb) {
            return "{\"ok\":false,\"error\":\"no dashboard host is available\"}";
        }
        showCb();
        return "{\"ok\":true,\"shown\":true}";
    }
    else if (action == "quit") {
        // Stop the core host. The response is sent before the host begins its
        // shutdown sequence, so the client always gets an answer.
        const bool cancelJobs = JsonGetBool(reqJson, "cancel_jobs", JsonGetBool(reqJson, "cancelJobs", false));
        std::function<void(bool)> stopCb;
        {
            std::lock_guard<std::mutex> lock(cbMutex_);
            stopCb = shutdownCb_;
        }
        if (!stopCb) {
            return "{\"ok\":false,\"error\":\"shutdown is not available\"}";
        }
        // Answer the client first, then let the host tear the pipe down.
        std::thread([stopCb, cancelJobs] {
            SleepMs(200);
            stopCb(cancelJobs);
        }).detach();
        return "{\"ok\":true,\"stopping\":true}";
    }
    else if (action == "power_suspend" || action == "power_shutdown") {
        const bool shutdown = action == "power_shutdown";
        const std::string powerAction = shutdown ? "shutdown"
            : (JsonGetBool(reqJson, "hibernate", false) ? "hibernate" : "sleep");
        const std::string jobId = JsonGetString(reqJson, "job_id", JsonGetString(reqJson, "jobId", ""));
        const bool dryRun = JsonGetBool(reqJson, "dry_run", JsonGetBool(reqJson, "dryRun", false));
        int delaySec = static_cast<int>(JsonGetInt(reqJson, "delay_sec", JsonGetInt(reqJson, "delaySec", 3)));
        if (delaySec < 0) delaySec = 0;
        if (delaySec > 86400) delaySec = 86400;

        if (!jobId.empty()) {
            if (dryRun) {
                TaskQueueJob job;
                if (!tqm_.GetJobSnapshot(jobId, job)) {
                    return "{\"ok\":false,\"error\":\"job not found: " + JsonEscape(jobId) + "\"}";
                }
                nlohmann::json out;
                out["ok"] = true;
                out["dry_run"] = true;
                out["armed"] = false;
                out["would_arm"] = true;
                out["id"] = job.id;
                out["state"] = job.state;
                out["terminal"] = (job.state == "succeeded" || job.state == "failed" ||
                                   job.state == "cancelled" || job.state == "blocked");
                out["delay_sec"] = delaySec;
                out["action"] = powerAction;
                out["hibernate"] = powerAction == "hibernate";
                out["shutdown"] = shutdown;
                return out.dump();
            }
            std::string err;
            return tqm_.SetJobPowerWhenDone(jobId, powerAction, delaySec, err);
        }

        if (dryRun) {
            nlohmann::json out;
            out["ok"] = true;
            out["dry_run"] = true;
            out["suspending"] = false;
            out["shutting_down"] = false;
            out["delay_sec"] = delaySec;
            out["action"] = powerAction;
            out["hibernate"] = powerAction == "hibernate";
            out["shutdown"] = shutdown;
            return out.dump();
        }

        if (delaySec < 1) delaySec = 1;
        PowerCallback cb;
        {
            std::lock_guard<std::mutex> lock(cbMutex_);
            cb = powerCb_;
        }
        if (!cb) {
            return std::string("{\"ok\":false,\"error\":\"") + (shutdown ? "shutdown" : "suspend") +
                   " is not available\"}";
        }
        WriteAuditLog(shutdown ? "POWER_SHUTDOWN" : "POWER_SUSPEND",
                      std::string("immediate delay=") + std::to_string(delaySec) + " action=" + powerAction);
        std::thread([cb, delaySec, powerAction] {
            if (delaySec > 0) SleepMs(static_cast<uint32_t>(delaySec) * 1000);
            std::string err;
            if (!cb(powerAction, err)) WriteAuditLog("POWER_FAILED", err);
        }).detach();
        nlohmann::json out;
        out["ok"] = true;
        out["suspending"] = !shutdown;
        out["shutting_down"] = shutdown;
        out["delay_sec"] = delaySec;
        out["action"] = powerAction;
        out["hibernate"] = powerAction == "hibernate";
        out["shutdown"] = shutdown;
        return out.dump();
    }
    else if (action == "power_cancel") {
        std::string err;
        return tqm_.ClearPowerWhenDone(err);
    }
    else if (action == "power_status") {
        nlohmann::json out = nlohmann::json::parse(tqm_.PowerStatusJson(), nullptr, false);
        if (!out.is_object()) out = nlohmann::json::object();
        std::string privilegeError;
        const bool canPower = pc::HasPowerPrivilege(privilegeError);
        out["can_power"] = canPower;
        out["power_privilege_error"] = privilegeError;
        return out.dump();
    }
    else if (action == "start") {
        StartProcessRequest req;
        req.name = JsonGetString(reqJson, "name", "");
        req.commandLine = JsonGetString(reqJson, "cmd", "");
        req.workingDir = JsonGetString(reqJson, "cwd", "");
        req.logFile = JsonGetString(reqJson, "log_file", "");
        req.doneFile = JsonGetString(reqJson, "done_file", "");
        if (JsonGetBool(reqJson, "pty", false)) {
            return std::string("{\"ok\":false,\"error\":\"") + kPtyRemovedError + "\"}";
        }
        {
            std::string modeErr;
            if (!TryParseExecMode(JsonGetString(reqJson, "mode", "pipe"), req.mode, modeErr)) {
                return "{\"ok\":false,\"error\":\"" + JsonEscape(modeErr) + "\"}";
            }
        }
        req.openStdin = JsonGetBool(reqJson, "open_stdin", true);
        req.timeoutSec = static_cast<int>(JsonGetInt(reqJson, "timeout_sec", 0));
        req.idleTimeoutSec = static_cast<int>(JsonGetInt(reqJson, "idle_timeout_sec", 0));
        req.idleFirstEventSec = static_cast<int>(JsonGetInt(reqJson, "idle_first_event_sec", 0));
        req.estimatedEndTimeStr = JsonGetString(reqJson, "estimate_end", "");
        req.agentType = JsonGetString(reqJson, "engine", "");
        if (req.agentType.empty()) req.agentType = JsonGetString(reqJson, "agent_type", "");
        req.jsonStream = JsonGetBool(reqJson, "json_stream", false);
        req.supervisorNotes = JsonGetString(reqJson, "supervisor_notes", "");
        req.supervisorGoal = JsonGetString(reqJson, "supervisor_goal", "");

        // A remote job sends its instruction text instead of the sender's local path.
        const std::string instructionsText = JsonGetString(reqJson, "instructions_text", "");
        if (!instructionsText.empty()) {
            std::string jobKey = req.jobKey.empty() ? req.name : req.jobKey;
            if (jobKey.empty()) jobKey = "remote";
            int rev = static_cast<int>(JsonGetInt(reqJson, "instructions_rev", 1));
            if (rev <= 0) rev = 1;
            std::wstring instrW = TaskQueueManager::GetInstructionsFileWide(jobKey, jobKey, rev);
            WriteFileAtomicWide(instrW, instructionsText);
            const std::string instrPathUtf8 = WideToUtf8(instrW);
            size_t instrPos = 0;
            while ((instrPos = req.commandLine.find("{instructions}", instrPos)) != std::string::npos) {
                req.commandLine.replace(instrPos, 14, instrPathUtf8);
                instrPos += instrPathUtf8.size();
            }
            req.env["PC_JOB_INSTRUCTIONS"] = instrPathUtf8;
            req.env["PC_JOB_INSTRUCTIONS_REV"] = std::to_string(rev);
        }
        bool waitFinish = JsonGetBool(reqJson, "wait", false);
        int waitMs = static_cast<int>(JsonGetInt(reqJson, "wait_ms", 0));

        if (!JsonGetBool(reqJson, "allow_chain", false)) {
            std::string chainErr;
            if (!CheckChainGuard(req.commandLine, chainErr)) {
                oss << "{\"ok\":false,\"error\":\"" << JsonEscape(chainErr) << "\"}";
                return oss.str();
            }
        }
        std::string guardJobId;
        if (tqm_.FindUnfinishedJobByCommand(req.commandLine, guardJobId)) {
            std::string msg = "This command belongs to unfinished taskqueue job '" + guardJobId +
                              "'. Use taskqueue_retry " + guardJobId + " instead of start_process.";
            oss << "{\"ok\":false,\"error\":\"" << JsonEscape(msg) << "\"}";
            return oss.str();
        }

        std::string err;
        int id = pm_.StartProcess(req, err);
        if (id < 0) {
            oss << "{\"ok\":false,\"error\":\"" << JsonEscape(err) << "\"}";
            return oss.str();
        }

        HWND hwnd = notifyHwnd_.load();
        if (hwnd) PostMessageW(hwnd, WM_PC_IPC_EVENT, static_cast<WPARAM>(id), 0);

        bool finished = false;
        if (waitFinish) {
            uint32_t maxWait = (waitMs > 0) ? static_cast<uint32_t>(waitMs) : 0;
            finished = pm_.WaitForExit(id, maxWait);
        } else if (waitMs > 0) {
            finished = pm_.WaitForExit(id, static_cast<uint32_t>(waitMs));
        }

        if (JsonGetBool(reqJson, "result_only", false)) {
            return AgentResultToJson(pm_, id, finished);
        }

        ProcessSnapshot snap;
        pm_.GetSnapshot(id, snap);
        std::string outLog;
        pm_.GetOutput(id, true, 200, outLog);

        oss << "{\"ok\":true,\"id\":" << id
            << ",\"log_file\":\"" << JsonEscape(snap.logFilePath) << "\""
            << ",\"done_file\":\"" << JsonEscape(snap.doneFilePath) << "\""
            << ",\"process\":" << SnapshotToJson(snap)
            << ",\"output\":\"" << JsonEscape(outLog) << "\"}";
        return oss.str();
    }
    else if (action == "list") {
        const int filterId = static_cast<int>(JsonGetInt(reqJson, "id", 0));
        // Brief is the default: large process lists no longer carry command lines, log
        // paths and supervisor notes. Callers that need details pass full=true or an id.
        const bool full = JsonGetBool(reqJson, "full", false);
        std::vector<int> wanted;
        const json reqDoc = json::parse(reqJson, nullptr, false);
        if (reqDoc.is_object() && reqDoc.contains("ids") && reqDoc["ids"].is_array()) {
            for (const auto& idValue : reqDoc["ids"]) {
                if (idValue.is_number_integer()) wanted.push_back(idValue.get<int>());
            }
        }
        const auto snaps = pm_.GetAllSnapshots();
        uint64_t rev = 1469598103934665603ull;
        for (const auto& s : snaps) {
            const std::string key = std::to_string(s.id) + ":" + ProcStateToString(s.state) + ":" +
                                    std::to_string(s.outputVersion) + ":" + std::to_string(s.endTickMs);
            for (unsigned char ch : key) {
                rev ^= ch;
                rev *= 1099511628211ull;
            }
        }
        // Revision-based answer for the dashboard: when nothing but volatile values changed since
        // since_revision, send only those values per process; otherwise send the full list.
        const uint64_t sinceRev = reqDoc.is_object() && reqDoc.contains("since_revision") &&
                                          reqDoc["since_revision"].is_number_unsigned()
                                      ? reqDoc["since_revision"].get<uint64_t>()
                                      : 0;
        uint64_t listRevNow = 0;
        {
            std::lock_guard<std::mutex> lock(g_listMutex);
            if (sinceRev == 0) {
                // Full-list callers do not use the delta cache; serialize directly. Keep the
                // returned revision non-zero so the next call can engage the revision check.
                if (g_listRev == 0) g_listRev = 1;
                listRevNow = g_listRev;
            } else {
                ListRecordsUpdate(snaps);
                listRevNow = g_listRev;
                if (full && filterId == 0 && wanted.empty() && sinceRev >= g_listStructRev &&
                    sinceRev <= listRevNow) {
                    nlohmann::json changed = nlohmann::json::array();
                    for (const auto& [id, rec] : g_listRecords) {
                        if (rec.volRev > sinceRev) {
                            changed.push_back({{"id", id}, {"fields", ListVolatileJson(rec.vol)}});
                        }
                    }
                    return nlohmann::json{{"ok", true}, {"rev", rev}, {"revision", listRevNow},
                                          {"delta", true}, {"changed", changed}}.dump();
                }
            }
        }
        oss << "{\"ok\":true,\"rev\":" << rev << ",\"revision\":" << listRevNow << ",\"full\":" << (full ? "true" : "false")
            << ",\"processes\":[";
        bool first = true;
        for (const auto& s : snaps) {
            if (filterId > 0 && s.id != filterId) continue;
            if (!wanted.empty() && std::find(wanted.begin(), wanted.end(), s.id) == wanted.end()) continue;
            if (!first) oss << ",";
            oss << SnapshotToJson(s, full || filterId > 0 || !wanted.empty());
            first = false;
        }
        oss << "]}";
        return oss.str();
    }
    else if (action == "get_done") {
        int id = static_cast<int>(JsonGetInt(reqJson, "id", 0));
        ProcessSnapshot snap;
        if (!pm_.GetSnapshot(id, snap)) {
            return "{\"ok\":false,\"error\":\"Process ID not found.\"}";
        }
        std::string content;
        if (!snap.doneFilePath.empty()) content = ReadFileUtf8Wide(Utf8ToWide(snap.doneFilePath));
        oss << "{\"ok\":true,\"id\":" << id
            << ",\"done_file\":\"" << JsonEscape(snap.doneFilePath) << "\""
            << ",\"exists\":" << (content.empty() ? "false" : "true")
            << ",\"content\":\"" << JsonEscape(content) << "\"}";
        return oss.str();
    }
    else if (action == "logs" || action == "output") {
        int id = static_cast<int>(JsonGetInt(reqJson, "id", 0));
        int tailLines = static_cast<int>(JsonGetInt(reqJson, "tail", 0));
        bool raw = JsonGetBool(reqJson, "raw", false);
        int waitMs = static_cast<int>(JsonGetInt(reqJson, "wait_ms", 0));
        bool digest = JsonGetBool(reqJson, "digest", false);
        int budget = static_cast<int>(JsonGetInt(reqJson, "budget", 0));
        std::string linesSpec = JsonGetString(reqJson, "lines", "");

        if (waitMs > 0) {
            pm_.WaitForExit(id, static_cast<uint32_t>(waitMs));
        }

        ProcessSnapshot snap;
        if (!pm_.GetSnapshot(id, snap)) {
            return "{\"ok\":false,\"error\":\"Process ID not found.\"}";
        }
        std::string text;
        if (!linesSpec.empty()) {
            LineRange range;
            std::string rangeErr;
            if (!ParseLineRange(linesSpec, range, rangeErr)) {
                return "{\"ok\":false,\"error\":\"" + JsonEscape(rangeErr) + "\"}";
            }
            std::string fullText;
            pm_.GetOutput(id, !raw, 0, fullText);
            size_t totalLines = 0;
            text = ExtractLineRange(fullText, range, &totalLines);
            oss << "{\"ok\":true,\"id\":" << id
                << ",\"process\":" << SnapshotToJson(snap)
                << ",\"lines_range\":\"" << JsonEscape(linesSpec) << "\""
                << ",\"total_lines\":" << totalLines
                << ",\"output\":\"" << JsonEscape(text) << "\"}";
            return oss.str();
        }
        if (digest) {
            std::string fullText;
            pm_.GetOutput(id, !raw, tailLines, fullText);
            OutputDigestOptions opts;
            opts.budgetBytes = budget > 0 ? static_cast<size_t>(budget) : kDefaultOutputDigestBudget;
            opts.hintCommand = "hancho-cli logs --id " + std::to_string(id) + " --lines A-B";
            OutputDigestResult d = BuildOutputDigest(fullText, opts);
            oss << "{\"ok\":true,\"id\":" << id
                << ",\"process\":" << SnapshotToJson(snap)
                << ",\"digest\":true"
                << ",\"total_lines\":" << d.totalLines
                << ",\"total_bytes\":" << d.totalBytes
                << ",\"budget_bytes\":" << d.budgetBytes
                << ",\"truncated\":" << (d.truncated ? "true" : "false")
                << ",\"output\":\"" << JsonEscape(d.text) << "\"}";
            return oss.str();
        }
        pm_.GetOutput(id, !raw, tailLines, text);
        oss << "{\"ok\":true,\"id\":" << id
            << ",\"process\":" << SnapshotToJson(snap)
            << ",\"output\":\"" << JsonEscape(text) << "\"}";
        return oss.str();
    }
    else if (action == "send") {
        int id = static_cast<int>(JsonGetInt(reqJson, "id", 0));
        std::string input = JsonGetString(reqJson, "input", "");
        bool newline = JsonGetBool(reqJson, "newline", true);
        std::string waitFor = JsonGetString(reqJson, "wait_for", "");
        if (waitFor.empty()) waitFor = JsonGetString(reqJson, "waitFor", "");
        bool fromStart = JsonGetBool(reqJson, "from_start", false) ||
                         JsonGetBool(reqJson, "fromStart", false);
        int defaultWaitMs = waitFor.empty() ? 300 : 30000;
        int waitMs = static_cast<int>(JsonGetInt(reqJson, "wait_ms", defaultWaitMs));

        size_t baseline = 0;
        if (!waitFor.empty()) {
            try {
                std::regex re(waitFor, std::regex_constants::ECMAScript);
                (void)re;
            } catch (const std::regex_error& e) {
                oss << "{\"ok\":false,\"error\":\""
                    << JsonEscape(std::string("Invalid wait_for regex: ") + e.what()) << "\"}";
                return oss.str();
            }
            if (!pm_.GetCleanOutputLength(id, baseline)) {
                oss << "{\"ok\":false,\"error\":\"Process ID not found.\"}";
                return oss.str();
            }
        }

        std::string err;
        if (!pm_.SendInput(id, input, newline, err)) {
            oss << "{\"ok\":false,\"error\":\"" << JsonEscape(err) << "\"}";
            return oss.str();
        }
        if (!waitFor.empty()) {
            WaitForOutputResult wres;
            if (!pm_.WaitForOutput(id, waitFor, static_cast<uint32_t>(waitMs > 0 ? waitMs : 0),
                                   fromStart, wres, baseline)) {
                oss << "{\"ok\":false,\"error\":\"" << JsonEscape(wres.error) << "\"}";
                return oss.str();
            }
            ProcessSnapshot snap;
            pm_.GetSnapshot(id, snap);
            std::string outLog = GetTailLines(wres.newOutput, 200);
            oss << "{\"ok\":true,\"id\":" << id
                << ",\"matched\":" << (wres.matched ? "true" : "false")
                << ",\"reason\":\"" << WaitForReasonToString(wres.reason) << "\""
                << ",\"finished\":" << (wres.finished ? "true" : "false")
                << ",\"wait_for\":\"" << JsonEscape(waitFor) << "\""
                << ",\"matched_line\":\"" << JsonEscape(wres.matchedLine) << "\""
                << ",\"line_number\":" << wres.lineNumber
                << ",\"process\":" << SnapshotToJson(snap)
                << ",\"recent_output\":\"" << JsonEscape(outLog) << "\"}";
            return oss.str();
        }
        if (waitMs > 0) {
            SleepMs(static_cast<DWORD>(waitMs));
        }
        ProcessSnapshot snap;
        pm_.GetSnapshot(id, snap);
        std::string outLog;
        pm_.GetOutput(id, true, 50, outLog);
        oss << "{\"ok\":true,\"id\":" << id
            << ",\"process\":" << SnapshotToJson(snap)
            << ",\"recent_output\":\"" << JsonEscape(outLog) << "\"}";
        return oss.str();
    }
    else if (action == "kill") {
        int id = static_cast<int>(JsonGetInt(reqJson, "id", 0));
        std::string err;
        if (!pm_.KillProcess(id, err)) {
            oss << "{\"ok\":false,\"error\":\"" << JsonEscape(err) << "\"}";
            return oss.str();
        }
        HWND hwnd = notifyHwnd_.load();
        if (hwnd) PostMessageW(hwnd, WM_PC_IPC_EVENT, static_cast<WPARAM>(id), 0);
        return "{\"ok\":true,\"killed_id\":" + std::to_string(id) + "}";
    }
    else if (action == "kill_all") {
        int count = pm_.KillAllRunning();
        HWND hwnd = notifyHwnd_.load();
        if (hwnd) PostMessageW(hwnd, WM_PC_IPC_EVENT, 0, 0);
        return "{\"ok\":true,\"killed_count\":" + std::to_string(count) + "}";
    }
    else if (action == "clear") {
        int count = pm_.ClearFinished();
        HWND hwnd = notifyHwnd_.load();
        if (hwnd) PostMessageW(hwnd, WM_PC_IPC_EVENT, 0, 0);
        return "{\"ok\":true,\"cleared_count\":" + std::to_string(count) + "}";
    }
    else if (action == "remove" || action == "process_remove") {
        int id = static_cast<int>(JsonGetInt(reqJson, "id", 0));
        if (id <= 0) {
            return "{\"ok\":false,\"error\":\"id is required for process removal\"}";
        }
        pm_.RemoveProcess(id);
        HWND hwnd = notifyHwnd_.load();
        if (hwnd) PostMessageW(hwnd, WM_PC_IPC_EVENT, static_cast<WPARAM>(id), 0);
        return "{\"ok\":true,\"removed_id\":" + std::to_string(id) + "}";
    }
    else if (action == "reset_ids" || action == "process_reset_ids") {
        std::string err;
        int count = pm_.ResetProcessIds(err);
        if (count < 0) {
            return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
        }
        HWND hwnd = notifyHwnd_.load();
        if (hwnd) PostMessageW(hwnd, WM_PC_IPC_EVENT, 0, 0);
        return "{\"ok\":true,\"count\":" + std::to_string(count) + "}";
    }
    else if (action == "wait") {
        int id = static_cast<int>(JsonGetInt(reqJson, "id", 0));
        int waitMs = static_cast<int>(JsonGetInt(reqJson, "wait_ms", 30000));
        std::string waitFor = JsonGetString(reqJson, "wait_for", "");
        if (waitFor.empty()) waitFor = JsonGetString(reqJson, "waitFor", "");
        bool fromStart = JsonGetBool(reqJson, "from_start", false) ||
                         JsonGetBool(reqJson, "fromStart", false);
        ProcessSnapshot snap;
        if (!pm_.GetSnapshot(id, snap)) {
            return "{\"ok\":false,\"error\":\"Process ID not found.\"}";
        }
        if (!waitFor.empty()) {
            WaitForOutputResult wres;
            if (!pm_.WaitForOutput(id, waitFor, static_cast<uint32_t>(waitMs > 0 ? waitMs : 0),
                                   fromStart, wres)) {
                return "{\"ok\":false,\"error\":\"" + JsonEscape(wres.error) + "\"}";
            }
            pm_.GetSnapshot(id, snap);
            std::string outLog = GetTailLines(wres.newOutput, 200);
            oss << "{\"ok\":true"
                << ",\"matched\":" << (wres.matched ? "true" : "false")
                << ",\"reason\":\"" << WaitForReasonToString(wres.reason) << "\""
                << ",\"finished\":" << (wres.finished ? "true" : "false")
                << ",\"wait_for\":\"" << JsonEscape(waitFor) << "\""
                << ",\"matched_line\":\"" << JsonEscape(wres.matchedLine) << "\""
                << ",\"line_number\":" << wres.lineNumber
                << ",\"process\":" << SnapshotToJson(snap)
                << ",\"output\":\"" << JsonEscape(outLog) << "\"}";
            return oss.str();
        }
        bool finished = pm_.WaitForExit(id, static_cast<uint32_t>(waitMs > 0 ? waitMs : 0));
        if (JsonGetBool(reqJson, "result_only", false)) {
            return AgentResultToJson(pm_, id, finished);
        }
        pm_.GetSnapshot(id, snap);
        std::string outLog;
        pm_.GetOutput(id, true, 200, outLog);
        oss << "{\"ok\":true,\"finished\":" << (finished ? "true" : "false")
            << ",\"process\":" << SnapshotToJson(snap)
            << ",\"output\":\"" << JsonEscape(outLog) << "\"}";
        return oss.str();
    }
    else if (action == "get_agent_stream") {
        int id = static_cast<int>(JsonGetInt(reqJson, "id", 0));
        int tail = static_cast<int>(JsonGetInt(reqJson, "tail", 50));
        std::string typeFilter = JsonGetString(reqJson, "type", "");
        if (typeFilter.empty()) typeFilter = JsonGetString(reqJson, "filter", "");
        uint64_t sinceSeq = static_cast<uint64_t>(JsonGetInt(reqJson, "since_seq", 0));
        std::string format = JsonGetString(reqJson, "format", "json");
        std::string schema = JsonGetString(reqJson, "schema", "");

        if (schema == "v1" || schema == "hancho.event/1") {
            ProcessSnapshot snap;
            if (!pm_.GetSnapshot(id, snap)) {
                return "{\"ok\":false,\"error\":\"Agent stream not found for process ID " + std::to_string(id) + "\"}";
            }
            std::string eventsPath = HanchoEventsFilePathForStream(snap.streamFilePath);
            auto normalized = ReadHanchoEventsFile(eventsPath, tail > 0 ? static_cast<size_t>(tail) : 0,
                                                   typeFilter, sinceSeq);
            oss << "{\"ok\":true,\"schema\":\"hancho.event/1\",\"id\":" << id
                << ",\"engine\":\"" << JsonEscape(snap.agentType) << "\""
                << ",\"agent_type\":\"" << JsonEscape(snap.agentType) << "\""
                << ",\"status\":\"" << JsonEscape(snap.agentStatus) << "\""
                << ",\"events_file\":\"" << JsonEscape(eventsPath) << "\""
                << ",\"events\":[";
            for (size_t i = 0; i < normalized.size(); ++i) {
                if (i) oss << ",";
                oss << normalized[i].dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            }
            oss << "]}";
            return oss.str();
        }

        std::vector<LlmStreamEvent> events;
        LlmAgentState state;
        if (!pm_.GetAgentStream(id, tail, typeFilter, sinceSeq, events, state)) {
            return "{\"ok\":false,\"error\":\"Agent stream not found for process ID " + std::to_string(id) + "\"}";
        }

        if (format == "summary") {
            std::string summary = LlmEventsToSummary(events, state);
            oss << "{\"ok\":true,\"id\":" << id
                << ",\"engine\":\"" << JsonEscape(state.agentType) << "\""
                << ",\"agent_type\":\"" << JsonEscape(state.agentType)
                << "\",\"status\":\"" << JsonEscape(state.status)
                << "\",\"summary\":\"" << JsonEscape(summary) << "\"}";
            return oss.str();
        }

        std::string jsonEvents = LlmEventsToJson(events, state);
        return jsonEvents;
    }
    else if (action == "get_usage_history") {
        int sinceSec = static_cast<int>(JsonGetInt(reqJson, "since_sec", 86400));
        int64_t since = GetNowEpochSec() - sinceSec;
        std::vector<LlmUsagePoint> pts = GetLlmUsageHistory(since);
        oss << "{\"ok\":true,\"record_calls\":" << GetLlmUsageRecordCalls()
            << ",\"count\":" << pts.size() << ",\"points\":[";
        for (size_t i = 0; i < pts.size(); ++i) {
            if (i) oss << ",";
            oss << "{\"epoch\":" << pts[i].epochSec
                << ",\"input\":" << pts[i].inputTokens
                << ",\"output\":" << pts[i].outputTokens
                << ",\"thinking\":" << pts[i].thinkingTokens
                << ",\"cache\":" << (pts[i].cacheReadTokens + pts[i].cacheWriteTokens)
                << ",\"total\":" << pts[i].totalTokens
                << ",\"cost\":" << pts[i].costUsd
                << ",\"agent\":\"" << JsonEscape(pts[i].agentType) << "\""
                << ",\"model\":\"" << JsonEscape(pts[i].model) << "\"}";
        }
        oss << "]}";
        return oss.str();
    }
    else if (action == "get_usage_daily") {
        LlmUsageStatsOptions opts;
        std::string date = JsonGetString(reqJson, "date", "");
        if (!date.empty()) {
            opts.since = date;
            opts.until = date;
        }
        if (opts.since.empty()) {
            opts.since = JsonGetString(reqJson, "since", "");
        }
        if (opts.until.empty()) {
            opts.until = JsonGetString(reqJson, "until", "");
        }
        if (opts.since.empty()) {
            int64_t sinceSec = JsonGetInt(reqJson, "since_sec", 0);
            if (sinceSec > 0) {
                opts.since = std::to_string(sinceSec) + "s";
            }
        }
        opts.groupBy = JsonGetString(reqJson, "groupBy", "");
        if (opts.groupBy.empty()) {
            opts.groupBy = JsonGetString(reqJson, "group_by", "");
        }
        LlmUsageStatsResult res = QueryUsageStats(opts);
        nlohmann::json jres = UsageStatsResultToJson(res);
        return jres.dump();
    }
    else if (action == "get_agent_state") {
        int id = static_cast<int>(JsonGetInt(reqJson, "id", 0));
        std::vector<LlmStreamEvent> events;
        LlmAgentState st;
        if (!pm_.GetAgentStream(id, 1, "", 0, events, st)) {
            ProcessSnapshot snap;
            if (pm_.GetSnapshot(id, snap)) {
                st.agentType = snap.agentType;
                st.status = snap.agentStatus;
                st.currentTool = snap.currentTool;
                st.currentToolAction = snap.currentToolAction;
                st.lastThought = snap.lastThought;
                st.lastMessage = snap.lastMessage;
                st.activity = snap.activity;
                st.activityTarget = snap.activityTarget;
                st.activitySinceEpochMs = snap.activitySinceEpochMs;
                st.stepCount = snap.stepCount;
                st.eventCount = snap.streamEventCount;
                st.streamFilePath = snap.streamFilePath;
                st.supervisorNotes = snap.supervisorNotes;
                st.supervisorGoal = snap.supervisorGoal;
            } else {
                return "{\"ok\":false,\"error\":\"Process ID " + std::to_string(id) + " not found\"}";
            }
        }
        oss << "{\"ok\":true,\"id\":" << id
            << ",\"engine\":\"" << JsonEscape(st.agentType) << "\""
            << ",\"agent_type\":\"" << JsonEscape(st.agentType) << "\""
            << ",\"status\":\"" << JsonEscape(st.status) << "\""
            << ",\"current_tool\":\"" << JsonEscape(st.currentTool) << "\""
            << ",\"current_tool_action\":\"" << JsonEscape(st.currentToolAction) << "\""
            << ",\"last_thought\":\"" << JsonEscape(st.lastThought) << "\""
            << ",\"last_message\":\"" << JsonEscape(st.lastMessage) << "\""
            << ",\"last_error\":\"" << JsonEscape(st.lastError) << "\""
            << ",\"stop_reason\":\"" << JsonEscape(st.stopReason) << "\""
            << ",\"model\":\"" << JsonEscape(st.model) << "\""
            << ",\"activity\":\"" << JsonEscape(st.activity) << "\""
            << ",\"activity_target\":\"" << JsonEscape(st.activityTarget) << "\""
            << ",\"activity_since_epoch_ms\":" << st.activitySinceEpochMs
            << ",\"permission_denials\":" << st.permissionDenials
            << ",\"tool_errors\":" << st.toolErrors
            << ",\"step_count\":" << st.stepCount
            << ",\"event_count\":" << st.eventCount
            << ",\"total_tokens\":" << st.totalTokens
            << ",\"cost_usd\":" << st.costUsd
            << ",\"stream_file\":\"" << JsonEscape(st.streamFilePath) << "\""
            << ",\"supervisor_notes\":\"" << JsonEscape(st.supervisorNotes) << "\""
            << ",\"supervisor_goal\":\"" << JsonEscape(st.supervisorGoal) << "\"";
        if (!st.rateLimitType.empty()) {
            oss << ",\"rate_limit\":{\"type\":\"" << JsonEscape(st.rateLimitType)
                << "\",\"status\":\"" << JsonEscape(st.rateLimitStatus)
                << "\",\"utilization\":" << st.rateLimitUtilization
                << ",\"resets_at_epoch_sec\":" << st.rateLimitResetsAtSec << "}";
        }
        if (!st.subagents.empty()) oss << ",\"subagents\":" << LlmSubagentsToJson(st.subagents);
        oss << ",\"updated_at\":\"" << JsonEscape(st.updatedAt) << "\"}";
        return oss.str();
    }
    else if (action == "update_agent_info") {
        int id = static_cast<int>(JsonGetInt(reqJson, "id", 0));
        std::string notes = JsonGetString(reqJson, "supervisor_notes", "");
        if (notes.empty()) notes = JsonGetString(reqJson, "notes", "");
        std::string goal = JsonGetString(reqJson, "supervisor_goal", "");
        if (goal.empty()) goal = JsonGetString(reqJson, "goal", "");
        if (!pm_.UpdateAgentInfo(id, notes, goal)) {
            return "{\"ok\":false,\"error\":\"Failed to update agent info for process ID " + std::to_string(id) + "\"}";
        }
        return "{\"ok\":true,\"id\":" + std::to_string(id) + "}";
    }

    else if (action == "hosts_list" || action == "hosts_reload") {
        HostRegistry registry;
        std::string err;
        if (!registry.Load(err)) {
            return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
        }
        return registry.ToJson(JsonGetBool(reqJson, "token_presence", true));
    }
    else if (action == "hosts_add") {
        RemoteHost host;
        host.name = JsonGetString(reqJson, "name", "");
        host.address = JsonGetString(reqJson, "address", "");
        host.tokenEnv = JsonGetString(reqJson, "token_env", "");
        host.tokenCredential = JsonGetString(reqJson, "token_credential", "");
        host.enabled = JsonGetBool(reqJson, "enabled", true);
        HostRegistry registry;
        std::string err;
        if (!registry.Load(err)) {
            return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
        }
        if (!registry.Add(host, err)) {
            return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
        }
        return "{\"ok\":true,\"host\":\"" + JsonEscape(host.name) + "\"}";
    }
    else if (action == "hosts_remove") {
        HostRegistry registry;
        std::string err;
        if (!registry.Load(err)) {
            return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
        }
        if (!registry.Remove(JsonGetString(reqJson, "name", ""), err)) {
            return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
        }
        return "{\"ok\":true}";
    }
    else if (action == "hosts_ping") {
        const std::string name = JsonGetString(reqJson, "name", "");
        HostRegistry registry;
        std::string err;
        if (!registry.Load(err)) {
            return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
        }
        RemoteHost host;
        if (!registry.Get(name, host)) {
            return "{\"ok\":false,\"error\":\"" + JsonEscape("host not registered: " + name) + "\"}";
        }
        uint64_t started = GetNowTickMs();
        std::string response;
        if (!remote::CallHost(host, "{\"action\":\"ping\"}", response, err)) {
            return "{\"ok\":false,\"host\":\"" + JsonEscape(name) +
                   "\",\"error\":\"" + JsonEscape(err) + "\"}";
        }
        nlohmann::json reply = nlohmann::json::parse(response, nullptr, false);
        nlohmann::json out;
        out["ok"] = true;
        out["host"] = name;
        out["latency_ms"] = GetNowTickMs() - started;
        out["response"] = reply.is_discarded() ? nlohmann::json(response) : reply;
        return out.dump();
    }
    else if (action == "remote_taskqueues" || action == "remote_processes") {
        HostRegistry registry;
        std::string err;
        if (!registry.Load(err)) {
            return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
        }
        nlohmann::json out;
        out["ok"] = true;
        out["hosts"] = nlohmann::json::array();
        for (const auto& host : registry.List()) {
            nlohmann::json item;
            item["host"] = host.name;
            item["address"] = host.address;
            if (!host.enabled) {
                item["error"] = "host is disabled";
                out["hosts"].push_back(std::move(item));
                continue;
            }
            nlohmann::json request;
            std::string response;
            if (action == "remote_taskqueues") {
                request["action"] = "taskqueue_list";
                request["taskqueue"] = JsonGetString(reqJson, "taskqueue", "");
                request["state"] = JsonGetString(reqJson, "state", "");
                request["since"] = JsonGetString(reqJson, "since", "");
            } else {
                request["action"] = "list";
            }
            if (!remote::CallHost(host, request.dump(), response, err)) {
                item["error"] = err;
            } else {
                nlohmann::json reply = nlohmann::json::parse(response, nullptr, false);
                if (reply.is_discarded()) item["error"] = "invalid JSON from remote host";
                else item["response"] = reply;
            }
            out["hosts"].push_back(std::move(item));
        }
        return out.dump();
    }
    else if (action.rfind("task_", 0) == 0) {
        nlohmann::json req = nlohmann::json::parse(reqJson, nullptr, false);
        if (!req.is_object()) req = nlohmann::json::object();
        std::string err;
        std::string resp;
        // Prerequisite tasks: "after" is an array of task ids or a comma-separated string. Returns
        // false (with `err`) for any other shape, so a dependency is never dropped silently.
        std::vector<std::string> taskAfter;
        bool hasTaskAfter = false;
        bool hasTaskAutoRun = false;
        bool taskAutoRun = true;
        auto parseTaskAfter = [&]() -> bool {
            for (const char* key : {"after", "afterAutoRun", "afterPlanned", "clearAfter"}) {
                if (req.contains(key) && req[key].is_null()) req.erase(key);
            }
            for (const char* key : {"afterAutoRun", "afterPlanned", "clearAfter"}) {
                if (req.contains(key) && !req[key].is_boolean()) {
                    err = std::string(key) + " must be a boolean";
                    return false;
                }
            }
            if (req.contains("after")) {
                hasTaskAfter = true;
                const nlohmann::json& a = req["after"];
                if (a.is_array()) {
                    for (const auto& item : a) {
                        if (!item.is_string()) { err = "after must be an array of task ids"; return false; }
                        taskAfter.push_back(Trim(item.get<std::string>()));
                    }
                } else if (a.is_string()) {
                    std::istringstream iss(a.get<std::string>());
                    std::string tok;
                    while (std::getline(iss, tok, ',')) {
                        tok = Trim(tok);
                        if (!tok.empty()) taskAfter.push_back(tok);
                    }
                } else {
                    err = "after must be an array of task ids";
                    return false;
                }
            }
            if (req.value("clearAfter", false)) {
                if (!taskAfter.empty()) { err = "clearAfter cannot be combined with after"; return false; }
                hasTaskAfter = true;
            }
            if (req.contains("afterAutoRun")) {
                hasTaskAutoRun = true;
                taskAutoRun = req["afterAutoRun"].get<bool>();
            } else if (req.contains("afterPlanned")) {
                hasTaskAutoRun = true;
                taskAutoRun = !req["afterPlanned"].get<bool>();
            }
            return true;
        };
        auto respOk = [&resp]() {
            const nlohmann::json d = nlohmann::json::parse(resp, nullptr, false);
            return d.is_object() && d.value("ok", false);
        };
        if (action == "task_create") {
            if (!parseTaskAfter()) return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
            std::string cardDefaultsJson;
            if (req.contains("cardDefaults") && !req["cardDefaults"].is_null()) {
                cardDefaultsJson = req["cardDefaults"].is_string()
                    ? req["cardDefaults"].get<std::string>()
                    : req["cardDefaults"].dump();
            }
            resp = tqm_.TaskCreate(JsonGetString(reqJson, "title", ""),
                                   JsonGetString(reqJson, "intent", ""),
                                   JsonGetString(reqJson, "id", ""),
                                   ExtractRawJsonValue(reqJson, "origin"), err,
                                   cardDefaultsJson, taskAfter, taskAutoRun);
        } else if (action == "task_update") {
            if (!parseTaskAfter()) return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
            std::string session = JsonGetString(reqJson, "session", "");
            if (session.empty() && req.contains("origin") && req["origin"].is_object()) {
                session = req["origin"].value("session", std::string());
            }
            std::string cardDefaultsJson;
            const bool hasCardDefaults = req.contains("cardDefaults");
            if (hasCardDefaults && !req["cardDefaults"].is_null()) {
                cardDefaultsJson = req["cardDefaults"].is_string()
                    ? req["cardDefaults"].get<std::string>()
                    : req["cardDefaults"].dump();
            }
            resp = tqm_.TaskUpdate(JsonGetString(reqJson, "id", ""),
                                   req.contains("title") && req["title"].is_string(),
                                   req.value("title", std::string()),
                                   req.contains("intent") && req["intent"].is_string(),
                                   req.value("intent", std::string()),
                                   hasCardDefaults, cardDefaultsJson, session, err,
                                   hasTaskAfter, taskAfter, hasTaskAutoRun, taskAutoRun);
            // The new prerequisites may already have succeeded: start the task now in that case.
            if (btm_ && (hasTaskAfter || hasTaskAutoRun) && respOk()) {
                btm_->TriggerAutoRun(JsonGetString(reqJson, "id", ""));
            }
        } else if (action == "task_show") {
            const int64_t logLimit = req.contains("logLimit") ? req.value("logLimit", int64_t(200))
                                                              : req.value("log_limit", int64_t(200));
            resp = tqm_.TaskShow(JsonGetString(reqJson, "id", ""), logLimit, err);
        } else if (action == "task_list") {
            const int64_t sinceVer = req.contains("since_version") ? req.value("since_version", int64_t(-1))
                                                                 : req.value("sinceVersion", int64_t(-1));
            int64_t finishedLimit = -1;
            if (req.contains("finished_limit") && req["finished_limit"].is_number_integer()) {
                finishedLimit = req["finished_limit"].get<int64_t>();
            } else if (req.contains("finishedLimit") && req["finishedLimit"].is_number_integer()) {
                finishedLimit = req["finishedLimit"].get<int64_t>();
            }
            const uint64_t btRev = btm_ ? btm_->StateRevision() : 0;
            resp = tqm_.TaskList(JsonGetString(reqJson, "state", ""),
                                 req.value("limit", int64_t(0)), err, sinceVer,
                                 finishedLimit,
                                 JsonGetString(reqJson, "before", ""),
                                 JsonGetString(reqJson, "query", ""),
                                 btRev);
        } else if (action == "task_note") {
            std::string session = JsonGetString(reqJson, "session", "");
            if (session.empty() && req.contains("origin") && req["origin"].is_object()) {
                session = req["origin"].value("session", std::string());
            }
            resp = tqm_.TaskNote(JsonGetString(reqJson, "id", ""),
                                 JsonGetString(reqJson, "text", ""),
                                 session, err);
        } else if (action == "task_close") {
            resp = tqm_.TaskClose(JsonGetString(reqJson, "id", ""),
                                  JsonGetString(reqJson, "result", ""),
                                  JsonGetString(reqJson, "reason", ""), err);
            // Closing a task by hand starts the tasks that wait for it, as its own success does.
            if (btm_ && respOk()) btm_->OnTaskMayHaveFinished(JsonGetString(reqJson, "id", ""));
        } else if (action == "task_reopen") {
            resp = tqm_.TaskReopen(JsonGetString(reqJson, "id", ""),
                                   JsonGetString(reqJson, "reason", ""), err);
        } else if (action == "task_delete") {
            resp = tqm_.TaskDelete(JsonGetString(reqJson, "id", ""), err);
        } else if (action == "task_purge") {
            const int64_t olderThanSec = req.contains("older_than_sec")
                ? req.value("older_than_sec", int64_t(-1))
                : req.value("olderThanSec", int64_t(-1));
            resp = tqm_.TaskPurgeOlderThan(olderThanSec, err);
        } else if (action == "task_wait") {
            const int timeoutMs = req.contains("timeout_ms") ? req.value("timeout_ms", 30000)
                                                             : req.value("timeoutMs", 30000);
            const int64_t logLimit = req.contains("logLimit") ? req.value("logLimit", int64_t(200))
                                                              : req.value("log_limit", int64_t(200));
            resp = tqm_.TaskWait(JsonGetString(reqJson, "id", ""), timeoutMs, logLimit, err);
        } else {
            return "{\"ok\":false,\"error\":\"unknown task action: " + JsonEscape(action) + "\"}";
        }
        return resp;
    }
    else if (action == "term") {
        nlohmann::json req = nlohmann::json::parse(reqJson, nullptr, false);
        if (!req.is_object()) req = nlohmann::json::object();
        const std::wstring configPath = PathJoinWide(GetEffectiveDataDirectoryWide(), L"config.json");
        std::string content = ReadFileUtf8Wide(configPath);
        nlohmann::json cfg = nlohmann::json::object();
        if (!content.empty()) {
            nlohmann::json parsed = nlohmann::json::parse(content, nullptr, false);
            if (parsed.is_object()) cfg = parsed;
        }
        UiTerms cur = ParseUiTermsFromConfigJson(cfg);
        UiTerms curLlm = ParseLlmUiTermsFromConfigJson(cfg);
        const bool doReset = req.value("reset", false);
        const bool hasTask = req.contains("task") && req["task"].is_string();
        const bool hasDirection = req.contains("direction") && req["direction"].is_string();
        const bool hasCard = (req.contains("card") && req["card"].is_string()) ||
                             (req.contains("term") && req["term"].is_string());
        const bool hasJob = req.contains("job") && req["job"].is_string();
        const bool hasTaskPrefix = req.contains("task_prefix") && req["task_prefix"].is_string();
        const bool hasDirectionPrefix = req.contains("direction_prefix") && req["direction_prefix"].is_string();
        const bool hasCardPrefix = req.contains("card_prefix") && req["card_prefix"].is_string();
        const bool hasJobPrefix = req.contains("job_prefix") && req["job_prefix"].is_string();
        const bool hasPriority = req.contains("priority") && req["priority"].is_string();
        const bool isWrite = doReset || hasTask || hasDirection || hasCard || hasJob ||
                             hasTaskPrefix || hasDirectionPrefix || hasCardPrefix || hasJobPrefix || hasPriority;
        const std::string source = req.value("source", std::string());
        auto toJsonObj = [](const UiTerms& u) {
            return nlohmann::json{
                {"task", u.task}, {"direction", u.direction}, {"card", u.card}, {"job", u.job},
                {"task_prefix", u.taskPrefix}, {"direction_prefix", u.directionPrefix},
                {"card_prefix", u.cardPrefix}, {"job_prefix", u.jobPrefix}
            };
        };
        if (!isWrite) {
            const UiTerms eff = EffectiveUiTerms(cur, curLlm);
            return nlohmann::json{
                {"ok", true},
                {"term", eff.card},
                {"priority", cur.priority},
                {"terms", toJsonObj(cur)},
                {"llmTerms", toJsonObj(curLlm)},
                {"effective", toJsonObj(eff)}
            }.dump();
        }
        UiTerms nextManual = cur;
        UiTerms nextLlm = curLlm;
        UiTerms& target = (source == "llm") ? nextLlm : nextManual;
        if (doReset) {
            const std::string savedPrio = target.priority;
            target = UiTerms{};
            target.priority = savedPrio;
        }
        if (hasTask) target.task = req["task"].get<std::string>();
        if (hasDirection) target.direction = req["direction"].get<std::string>();
        if (req.contains("card") && req["card"].is_string()) target.card = req["card"].get<std::string>();
        else if (req.contains("term") && req["term"].is_string()) target.card = req["term"].get<std::string>();
        if (hasJob) target.job = req["job"].get<std::string>();
        if (hasTaskPrefix) target.taskPrefix = req["task_prefix"].get<std::string>();
        if (hasDirectionPrefix) target.directionPrefix = req["direction_prefix"].get<std::string>();
        if (hasCardPrefix) target.cardPrefix = req["card_prefix"].get<std::string>();
        if (hasJobPrefix) target.jobPrefix = req["job_prefix"].get<std::string>();
        if (hasPriority && source != "llm") {
            const std::string p = req["priority"].get<std::string>();
            if (p != "hancho" && p != "manual" && p != "llm") {
                return nlohmann::json{
                    {"ok", false},
                    {"error", "priority must be 'hancho', 'manual', or 'llm'"}
                }.dump();
            }
            nextManual.priority = p;
        }
        UiTerms validated;
        std::string vErr;
        if (!ValidateUiTerms(target, validated, vErr)) {
            return nlohmann::json{{"ok", false}, {"error", vErr}}.dump();
        }
        if (source == "llm") {
            nextLlm = validated;
            cfg["llm_ui_terms"] = toJsonObj(nextLlm);
        } else {
            nextManual = validated;
            cfg["ui_terms"] = toJsonObj(nextManual);
            cfg["ui_term_priority"] = nextManual.priority;
        }
        const UiTerms eff = EffectiveUiTerms(nextManual, nextLlm);
        cfg["card_term"] = eff.card;
        WriteFileAtomicWide(configPath, cfg.dump(2) + "\n");
        WriteAuditLog(source == "llm" ? "UI_TERMS_LLM" : "UI_TERMS_SET",
                      "priority=" + nextManual.priority +
                      " task=" + validated.task +
                      " direction=" + validated.direction +
                      " card=" + validated.card +
                      " job=" + validated.job +
                      (doReset ? " reset=true" : "") +
                      (source.empty() ? "" : (" source=" + source)));
        return nlohmann::json{
            {"ok", true},
            {"updated", true},
            {"applied", (source != "llm") || (nextManual.priority == "llm")},
            {"term", eff.card},
            {"priority", nextManual.priority},
            {"terms", toJsonObj(nextManual)},
            {"llmTerms", toJsonObj(nextLlm)},
            {"effective", toJsonObj(eff)}
        }.dump();
    }
    else if (action.rfind("direction_", 0) == 0 || action.rfind("card_", 0) == 0) {
        nlohmann::json req = nlohmann::json::parse(reqJson, nullptr, false);
        if (!req.is_object()) req = nlohmann::json::object();
        // `card_*` requests remain accepted internally (card Markdown import/export still uses
        // them); every direction_* and card_* tool maps onto the same handlers here.
        const std::string dirAction = action.rfind("card_", 0) == 0
            ? "direction_" + action.substr(5) : action;
        std::string err;
        std::string resp;
        if (dirAction == "direction_show") {
            std::string id = JsonGetString(reqJson, "id", "");
            if (id.empty()) id = JsonGetString(reqJson, "number", "");
            std::string taskId = JsonGetString(reqJson, "taskId", "");
            if (taskId.empty()) taskId = JsonGetString(reqJson, "task_id", "");
            if (id.rfind("job:", 0) == 0) {
                resp = tqm_.DirectionShow(id, err);
            } else {
                // CardShow accepts both a direction id and a card number and includes the
                // card body; DirectionShow remains the fallback for non-card directions.
                resp = tqm_.CardShow(id, taskId, err);
                nlohmann::json shown = nlohmann::json::parse(resp, nullptr, false);
                if (!shown.is_object() || !shown.value("ok", false)) {
                    err.clear();
                    resp = tqm_.DirectionShow(id, err);
                }
            }
        } else if (action == "card_list") {
            // Card Markdown import, export and translate read the "cards" array of this answer.
            std::string taskId = JsonGetString(reqJson, "taskId", "");
            if (taskId.empty()) taskId = JsonGetString(reqJson, "task_id", "");
            if (taskId.empty()) taskId = JsonGetString(reqJson, "task", "");
            resp = tqm_.CardList(taskId, err);
        } else if (dirAction == "direction_list") {
            const int64_t sinceVer = req.contains("since_version") ? req.value("since_version", int64_t(-1))
                                                                 : req.value("sinceVersion", int64_t(-1));
            std::string taskId = JsonGetString(reqJson, "taskId", "");
            if (taskId.empty()) taskId = JsonGetString(reqJson, "task_id", "");
            if (taskId.empty()) taskId = JsonGetString(reqJson, "task", "");
            const uint64_t btRev = btm_ ? btm_->StateRevision() : 0;
            resp = tqm_.DirectionList(taskId, JsonGetString(reqJson, "state", ""),
                                      req.value("limit", int64_t(0)), err, sinceVer,
                                      btRev);
        } else if (dirAction == "direction_close") {
            const std::string id = JsonGetString(reqJson, "id", "");
            if (id.empty() && !JsonGetString(reqJson, "state", "").empty()) {
                // 102-7: bulk migration of legacy failures (no id, state plus before).
                resp = tqm_.DirectionCloseMany(JsonGetString(reqJson, "state", ""),
                                               JsonGetString(reqJson, "before", ""),
                                               JsonGetString(reqJson, "reason", ""), err);
            } else {
                std::string closeTaskId = JsonGetString(reqJson, "taskId", "");
                if (closeTaskId.empty()) closeTaskId = JsonGetString(reqJson, "task_id", "");
                const std::string closeResult = JsonGetString(reqJson, "result", "");
                const std::string closeReason = JsonGetString(reqJson, "reason", "");
                resp = btm_ ? btm_->CloseDirection(id, closeResult, closeReason, err, closeTaskId)
                            : tqm_.DirectionClose(id, closeResult, closeReason, err, nullptr, closeTaskId);
                if (btm_) {
                    const nlohmann::json d = nlohmann::json::parse(resp, nullptr, false);
                    if (d.is_object() && d.value("ok", false)) {
                        btm_->OnTaskMayHaveFinished(tqm_.DirectionTaskId(d.value("id", std::string())));
                    }
                }
            }
        } else if (dirAction == "direction_takeover") {
            std::string takeTaskId = JsonGetString(reqJson, "taskId", "");
            if (takeTaskId.empty()) takeTaskId = JsonGetString(reqJson, "task_id", "");
            resp = tqm_.DirectionTakeover(JsonGetString(reqJson, "id", ""),
                                          JsonGetString(reqJson, "reason", ""),
                                          JsonGetString(reqJson, "by", ""), err, takeTaskId);
        } else if (dirAction == "direction_force_state") {
            std::string forceTaskId = JsonGetString(reqJson, "taskId", "");
            if (forceTaskId.empty()) forceTaskId = JsonGetString(reqJson, "task_id", "");
            const bool clear = req.value("clear", false);
            // BtManager starts the next cards after a forced success and ends a tree wait on a
            // forced close (rule R7). The TaskQueueManager call alone starts neither.
            resp = btm_ ? btm_->ForceDirectionState(JsonGetString(reqJson, "id", ""),
                                                    JsonGetString(reqJson, "state", ""),
                                                    JsonGetString(reqJson, "result", ""),
                                                    JsonGetString(reqJson, "reason", ""),
                                                    clear, err, forceTaskId,
                                                    JsonGetString(reqJson, "by", ""))
                        : tqm_.DirectionForceState(JsonGetString(reqJson, "id", ""),
                                                   JsonGetString(reqJson, "state", ""),
                                                   JsonGetString(reqJson, "result", ""),
                                                   JsonGetString(reqJson, "reason", ""),
                                                   clear, err, forceTaskId,
                                                   JsonGetString(reqJson, "by", ""));
            if (btm_) {
                const nlohmann::json d = nlohmann::json::parse(resp, nullptr, false);
                if (d.is_object() && d.value("ok", false)) {
                    btm_->OnTaskMayHaveFinished(tqm_.DirectionTaskId(d.value("id", std::string())));
                }
            }
        } else if (dirAction == "direction_reopen") {
            resp = tqm_.DirectionReopen(JsonGetString(reqJson, "id", ""),
                                        JsonGetString(reqJson, "reason", ""), err);
        } else if (dirAction == "direction_move") {
            std::string toTaskId = JsonGetString(reqJson, "taskId", "");
            if (toTaskId.empty()) toTaskId = JsonGetString(reqJson, "task_id", "");
            if (toTaskId.empty()) toTaskId = JsonGetString(reqJson, "task", "");
            resp = tqm_.DirectionMove(JsonGetString(reqJson, "id", ""), toTaskId, err);
        } else if (dirAction == "direction_purge") {
            const int64_t olderThanSec = req.contains("older_than_sec")
                ? req.value("older_than_sec", int64_t(-1))
                : req.value("olderThanSec", int64_t(-1));
            resp = tqm_.DirectionPurgeOlderThan(olderThanSec, err);
        } else if (dirAction == "direction_create" || dirAction == "direction_update" ||
                   dirAction == "direction_delete" ||
                   dirAction == "direction_add" || dirAction == "direction_edit" ||
                   dirAction == "direction_remove" || dirAction == "direction_run" ||
                   dirAction == "direction_redo" || dirAction == "direction_list") {
            auto getTaskId = [&]() -> std::string {
                std::string t = JsonGetString(reqJson, "taskId", "");
                if (t.empty()) t = JsonGetString(reqJson, "task_id", "");
                if (t.empty()) t = JsonGetString(reqJson, "task", "");
                return t;
            };
            auto parseAfter = [&]() -> std::vector<std::string> {
                std::vector<std::string> out;
                if (!req.contains("after")) return out;
                if (req["after"].is_array()) {
                    for (const auto& item : req["after"]) {
                        if (item.is_string() && !item.get<std::string>().empty()) {
                            out.push_back(item.get<std::string>());
                        }
                    }
                } else if (req["after"].is_string()) {
                    std::istringstream iss(req["after"].get<std::string>());
                    std::string tok;
                    while (std::getline(iss, tok, ',')) {
                        const size_t s = tok.find_first_not_of(" \t\r\n");
                        if (s == std::string::npos) continue;
                        const size_t e = tok.find_last_not_of(" \t\r\n");
                        out.push_back(tok.substr(s, e - s + 1));
                    }
                }
                return out;
            };
            auto getParamsJson = [&]() -> std::string {
                if (!req.contains("params") || req["params"].is_null()) return "";
                if (req["params"].is_string()) return req["params"].get<std::string>();
                return req["params"].dump();
            };
            auto getSession = [&]() -> std::string {
                std::string session = JsonGetString(reqJson, "session", "");
                if (session.empty() && req.contains("origin") && req["origin"].is_object()) {
                    session = req["origin"].value("session", std::string());
                }
                return session;
            };
            auto parseOptionalBool = [&](const char* key, bool& outHas, bool& outVal) {
                outHas = false;
                outVal = true;
                if (!req.contains(key) || req[key].is_null()) return;
                if (req[key].is_boolean()) {
                    outHas = true;
                    outVal = req[key].get<bool>();
                } else if (req[key].is_string()) {
                    const std::string s = req[key].get<std::string>();
                    if (s == "true" || s == "1" || s == "yes" || s == "on") {
                        outHas = true;
                        outVal = true;
                    } else if (s == "false" || s == "0" || s == "no" || s == "off") {
                        outHas = true;
                        outVal = false;
                    }
                }
            };
            if (dirAction == "direction_create") {
                const bool afterAutoRun = req.contains("afterAutoRun")
                    ? req.value("afterAutoRun", true)
                    : !req.value("afterPlanned", false);
                bool hasTriage = false, triage = true;
                parseOptionalBool("triage", hasTriage, triage);
                resp = tqm_.DirectionCreate(getTaskId(),
                                            JsonGetString(reqJson, "title", ""),
                                            JsonGetString(reqJson, "kind", ""),
                                            JsonGetString(reqJson, "number", ""),
                                            JsonGetString(reqJson, "body", ""),
                                            parseAfter(),
                                            JsonGetString(reqJson, "template", ""),
                                            getParamsJson(),
                                            hasTriage, triage,
                                            ExtractRawJsonValue(reqJson, "origin"), err,
                                            afterAutoRun);
                if (btm_) {
                    nlohmann::json d = nlohmann::json::parse(resp, nullptr, false);
                    if (d.is_object() && d.value("ok", false) && !getTaskId().empty() &&
                        d.value("state", std::string()) == "planned") {
                        btm_->TriggerAutoRun(getTaskId());
                    }
                }
            } else if (dirAction == "direction_update") {
                std::string id = JsonGetString(reqJson, "id", "");
                if (id.empty()) id = JsonGetString(reqJson, "number", "");
                bool hasTriage = false, triage = true;
                parseOptionalBool("triage", hasTriage, triage);
                resp = tqm_.DirectionUpdate(id,
                                            getTaskId(),
                                            req.contains("title") && req["title"].is_string(),
                                            req.value("title", std::string()),
                                            hasTriage, triage,
                                            req.contains("body") && req["body"].is_string(),
                                            req.value("body", std::string()),
                                            getSession(), err);
            } else if (dirAction == "direction_delete") {
                std::string id = JsonGetString(reqJson, "id", "");
                if (id.empty()) id = JsonGetString(reqJson, "number", "");
                resp = tqm_.DirectionDelete(id, getTaskId(), getSession(), err);
                if (btm_) {
                    nlohmann::json d = nlohmann::json::parse(resp, nullptr, false);
                    if (d.is_object() && d.value("ok", false)) {
                        const std::string delBtId = d.value("btId", std::string());
                        if (!delBtId.empty()) {
                            (void)btm_->Remove(delBtId);
                        }
                    }
                }
            } else if (dirAction == "direction_add") {
                const bool afterAutoRun = req.contains("afterAutoRun")
                    ? req.value("afterAutoRun", true)
                    : !req.value("afterPlanned", false);
                resp = tqm_.CardAdd(getTaskId(),
                                    JsonGetString(reqJson, "number", ""),
                                    JsonGetString(reqJson, "title", ""),
                                    JsonGetString(reqJson, "body", ""),
                                    parseAfter(),
                                    JsonGetString(reqJson, "template", ""),
                                    getParamsJson(),
                                    ExtractRawJsonValue(reqJson, "origin"), err,
                                    afterAutoRun);
                if (btm_) {
                    nlohmann::json d = nlohmann::json::parse(resp, nullptr, false);
                    if (d.is_object() && d.value("ok", false)) btm_->TriggerAutoRun(getTaskId());
                }
            } else if (dirAction == "direction_edit") {
                const bool hasAfterAutoRun = req.contains("afterAutoRun") || req.contains("afterPlanned");
                const bool afterAutoRun = req.contains("afterAutoRun")
                    ? req.value("afterAutoRun", true)
                    : !req.value("afterPlanned", false);
                resp = tqm_.CardEdit(getTaskId(),
                                     JsonGetString(reqJson, "number", ""),
                                     req.contains("title") && req["title"].is_string(),
                                     req.value("title", std::string()),
                                     req.contains("body") && req["body"].is_string(),
                                     req.value("body", std::string()),
                                     req.contains("after"),
                                     parseAfter(),
                                     req.contains("template") && req["template"].is_string(),
                                     req.value("template", std::string()),
                                     req.contains("params"),
                                     getParamsJson(),
                                     getSession(), err,
                                     hasAfterAutoRun, afterAutoRun);
                if (btm_) {
                    nlohmann::json d = nlohmann::json::parse(resp, nullptr, false);
                    if (d.is_object() && d.value("ok", false)) btm_->TriggerAutoRun(getTaskId());
                }
            } else if (dirAction == "direction_remove") {
                resp = tqm_.CardRemove(getTaskId(),
                                       JsonGetString(reqJson, "number", ""),
                                       getSession(), err);
            } else if (dirAction == "direction_run") {
                if (!btm_) {
                    return "{\"ok\":false,\"error\":\"behavior trees are not available\"}";
                }
                const bool ready = JsonGetBool(reqJson, "ready", false);
                int maxConcurrent = 1;
                if (req.contains("max") && req["max"].is_number_integer()) {
                    maxConcurrent = req["max"].get<int>();
                }
                const bool force = JsonGetBool(reqJson, "force", false);
                std::string originJson;
                if (req.contains("origin") && req["origin"].is_object()) {
                    originJson = req["origin"].dump();
                }
                resp = btm_->CardRun(getTaskId(),
                                     JsonGetString(reqJson, "number", ""),
                                     ready, maxConcurrent, force, originJson);
            } else if (dirAction == "direction_redo") {
                const bool run = JsonGetBool(reqJson, "run", false);
                if (run && !btm_) {
                    return "{\"ok\":false,\"error\":\"behavior trees are not available\"}";
                }
                const bool force = JsonGetBool(reqJson, "force", false);
                std::string idOrNum = JsonGetString(reqJson, "id", "");
                if (idOrNum.empty()) idOrNum = JsonGetString(reqJson, "number", "");
                std::string originJson;
                if (req.contains("origin") && req["origin"].is_object()) {
                    originJson = req["origin"].dump();
                }
                resp = tqm_.CardRedo(getTaskId(),
                                     idOrNum,
                                     req.contains("body") && req["body"].is_string(),
                                     req.value("body", std::string()),
                                     req.contains("params"),
                                     getParamsJson(),
                                     JsonGetString(reqJson, "reason", ""),
                                     force,
                                     originJson, err);
                if (run) {
                    nlohmann::json redoDoc = nlohmann::json::parse(resp, nullptr, false);
                    if (redoDoc.is_object() && redoDoc.value("ok", false)) {
                        const std::string newNum = redoDoc.value("number", std::string());
                        const std::string runResp = btm_->CardRun(getTaskId(), newNum, false, 1, force, originJson);
                        nlohmann::json runDoc = nlohmann::json::parse(runResp, nullptr, false);
                        if (!runDoc.is_object() || !runDoc.value("ok", false)) {
                            return runResp.empty() ? "{\"ok\":false,\"error\":\"failed to run rescue card\"}" : runResp;
                        }
                        redoDoc["btId"] = runDoc.value("btId", std::string());
                        redoDoc["state"] = runDoc.value("state", std::string("running"));
                        redoDoc["started"] = true;
                        resp = redoDoc.dump();
                    }
                }
            } else {
                resp = tqm_.CardList(getTaskId(), err);
            }
        } else {
            return "{\"ok\":false,\"error\":\"unknown direction action: " + JsonEscape(action) + "\"}";
        }
        return resp;
    }
    else if (action.rfind("card_", 0) == 0) {
        nlohmann::json req = nlohmann::json::parse(reqJson, nullptr, false);
        if (!req.is_object()) req = nlohmann::json::object();
        auto getTaskId = [&]() -> std::string {
            std::string t = JsonGetString(reqJson, "taskId", "");
            if (t.empty()) t = JsonGetString(reqJson, "task_id", "");
            if (t.empty()) t = JsonGetString(reqJson, "task", "");
            return t;
        };
        auto parseAfter = [&]() -> std::vector<std::string> {
            std::vector<std::string> out;
            if (!req.contains("after")) return out;
            if (req["after"].is_array()) {
                for (const auto& item : req["after"]) {
                    if (item.is_string() && !item.get<std::string>().empty()) {
                        out.push_back(item.get<std::string>());
                    }
                }
            } else if (req["after"].is_string()) {
                std::istringstream iss(req["after"].get<std::string>());
                std::string tok;
                while (std::getline(iss, tok, ',')) {
                    const size_t s = tok.find_first_not_of(" \t\r\n");
                    if (s == std::string::npos) continue;
                    const size_t e = tok.find_last_not_of(" \t\r\n");
                    out.push_back(tok.substr(s, e - s + 1));
                }
            }
            return out;
        };
        auto getParamsJson = [&]() -> std::string {
            if (!req.contains("params") || req["params"].is_null()) return "";
            if (req["params"].is_string()) return req["params"].get<std::string>();
            return req["params"].dump();
        };
        auto getSession = [&]() -> std::string {
            std::string session = JsonGetString(reqJson, "session", "");
            if (session.empty() && req.contains("origin") && req["origin"].is_object()) {
                session = req["origin"].value("session", std::string());
            }
            return session;
        };
        std::string err;
        std::string resp;
        if (action == "card_add") {
            const bool afterAutoRun = req.contains("afterAutoRun")
                ? req.value("afterAutoRun", true)
                : !req.value("afterPlanned", false);
            resp = tqm_.CardAdd(getTaskId(),
                                JsonGetString(reqJson, "number", ""),
                                JsonGetString(reqJson, "title", ""),
                                JsonGetString(reqJson, "body", ""),
                                parseAfter(),
                                JsonGetString(reqJson, "template", ""),
                                getParamsJson(),
                                ExtractRawJsonValue(reqJson, "origin"), err,
                                afterAutoRun);
            if (btm_) {
                nlohmann::json d = nlohmann::json::parse(resp, nullptr, false);
                if (d.is_object() && d.value("ok", false)) btm_->TriggerAutoRun(getTaskId());
            }
        } else if (action == "card_list") {
            resp = tqm_.CardList(getTaskId(), err);
        } else if (action == "card_show") {
            std::string idOrNum = JsonGetString(reqJson, "id", "");
            if (idOrNum.empty()) idOrNum = JsonGetString(reqJson, "number", "");
            resp = tqm_.CardShow(idOrNum, getTaskId(), err);
        } else if (action == "card_edit") {
            const bool hasAfterAutoRun = req.contains("afterAutoRun") || req.contains("afterPlanned");
            const bool afterAutoRun = req.contains("afterAutoRun")
                ? req.value("afterAutoRun", true)
                : !req.value("afterPlanned", false);
            resp = tqm_.CardEdit(getTaskId(),
                                 JsonGetString(reqJson, "number", ""),
                                 req.contains("title") && req["title"].is_string(),
                                 req.value("title", std::string()),
                                 req.contains("body") && req["body"].is_string(),
                                 req.value("body", std::string()),
                                 req.contains("after"),
                                 parseAfter(),
                                 req.contains("template") && req["template"].is_string(),
                                 req.value("template", std::string()),
                                 req.contains("params"),
                                 getParamsJson(),
                                 getSession(), err,
                                 hasAfterAutoRun, afterAutoRun);
            if (btm_) {
                nlohmann::json d = nlohmann::json::parse(resp, nullptr, false);
                if (d.is_object() && d.value("ok", false)) btm_->TriggerAutoRun(getTaskId());
            }
        } else if (action == "card_remove") {
            resp = tqm_.CardRemove(getTaskId(),
                                   JsonGetString(reqJson, "number", ""),
                                   getSession(), err);
        } else if (action == "card_run") {
            if (!btm_) {
                return "{\"ok\":false,\"error\":\"behavior trees are not available\"}";
            }
            const bool ready = JsonGetBool(reqJson, "ready", false);
            int maxConcurrent = 1;
            if (req.contains("max") && req["max"].is_number_integer()) {
                maxConcurrent = req["max"].get<int>();
            }
            const bool force = JsonGetBool(reqJson, "force", false);
            std::string originJson;
            if (req.contains("origin") && req["origin"].is_object()) {
                originJson = req["origin"].dump();
            }
            resp = btm_->CardRun(getTaskId(),
                                 JsonGetString(reqJson, "number", ""),
                                 ready, maxConcurrent, force, originJson);
        } else if (action == "card_redo") {
            const bool run = JsonGetBool(reqJson, "run", false);
            if (run && !btm_) {
                return "{\"ok\":false,\"error\":\"behavior trees are not available\"}";
            }
            const bool force = JsonGetBool(reqJson, "force", false);
            std::string idOrNum = JsonGetString(reqJson, "id", "");
            if (idOrNum.empty()) idOrNum = JsonGetString(reqJson, "number", "");
            std::string originJson;
            if (req.contains("origin") && req["origin"].is_object()) {
                originJson = req["origin"].dump();
            }
            resp = tqm_.CardRedo(getTaskId(),
                                 idOrNum,
                                 req.contains("body") && req["body"].is_string(),
                                 req.value("body", std::string()),
                                 req.contains("params"),
                                 getParamsJson(),
                                 JsonGetString(reqJson, "reason", ""),
                                 force,
                                 originJson, err);
            if (run) {
                nlohmann::json redoDoc = nlohmann::json::parse(resp, nullptr, false);
                if (redoDoc.is_object() && redoDoc.value("ok", false)) {
                    const std::string newNum = redoDoc.value("number", std::string());
                    const std::string runResp = btm_->CardRun(getTaskId(), newNum, false, 1, force, originJson);
                    nlohmann::json runDoc = nlohmann::json::parse(runResp, nullptr, false);
                    if (!runDoc.is_object() || !runDoc.value("ok", false)) {
                        return runResp.empty() ? "{\"ok\":false,\"error\":\"failed to run rescue card\"}" : runResp;
                    }
                    redoDoc["btId"] = runDoc.value("btId", std::string());
                    redoDoc["state"] = runDoc.value("state", std::string("running"));
                    redoDoc["started"] = true;
                    resp = redoDoc.dump();
                }
            }
        } else {
            return "{\"ok\":false,\"error\":\"unknown card action: " + JsonEscape(action) + "\"}";
        }
        return resp;
    }
    else if (action == "failure_diagnose" || action.rfind("taskqueue_", 0) == 0) {
        std::string err;
        std::string resp;
        if (action == "taskqueue_add") {
            const std::string jobsRaw = ExtractRawJsonValue(reqJson, "jobs");
            // A job that names a host must reference a registered, enabled host.
            nlohmann::json jobsDoc = nlohmann::json::parse(jobsRaw, nullptr, false);
            if (jobsDoc.is_array()) {
                std::vector<std::string> wantedHosts;
                for (const auto& job : jobsDoc) {
                    if (!job.is_object()) continue;
                    auto it = job.find("host");
                    if (it != job.end() && it->is_string() && !it->get<std::string>().empty()) {
                        wantedHosts.push_back(it->get<std::string>());
                    }
                }
                if (!wantedHosts.empty()) {
                    HostRegistry registry;
                    std::string hostErr;
                    if (!registry.Load(hostErr)) {
                        err = hostErr;
                        return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
                    }
                    for (const auto& name : wantedHosts) {
                        RemoteHost host;
                        if (!registry.Get(name, host)) {
                            err = "host not registered: " + name + " (add it to hosts.json)";
                            return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
                        }
                        if (!host.enabled) {
                            err = "host is disabled: " + name;
                            return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
                        }
                    }
                }
            }
            resp = tqm_.TaskQueueAdd(JsonGetString(reqJson, "taskqueue", ""),
                                     jobsRaw,
                                     JsonGetInt(reqJson, "concurrency", 0),
                                     JsonGetString(reqJson, "notify_file", ""), err,
                                     ExtractRawJsonValue(reqJson, "origin"),
                                     JsonGetString(reqJson, "task", ""),
                                     JsonGetBool(reqJson, "triage", true),
                                     JsonGetBool(reqJson, "dryRun",
                                                 JsonGetBool(reqJson, "dry_run", false)));
            if (err.empty() && JsonGetBool(reqJson, "cancel_on_client_exit", false)) {
                const uint32_t clientPid = static_cast<uint32_t>(JsonGetInt(reqJson, "client_pid", 0));
                if (clientPid > 0) {
                    nlohmann::json addedDoc = nlohmann::json::parse(resp, nullptr, false);
                    const std::string dirId = addedDoc.is_object()
                                                ? addedDoc.value("direction_id", std::string())
                                                : std::string();
                    if (!dirId.empty()) {
                        std::string watchErr;
                        tqm_.WatchDirectionClient(dirId, clientPid, watchErr);
                    }
                }
            }
        } else if (action == "taskqueue_list") {
            int64_t sinceSec = 0;
            const std::string sinceStr = JsonGetString(reqJson, "since", "");
            if (!sinceStr.empty() && !ParseDurationToSec(sinceStr, sinceSec)) {
                err = "invalid since '" + sinceStr + "' (use a number followed by m, h or d, e.g. 6h)";
            } else {
                const std::string tqFilter = JsonGetString(reqJson, "taskqueue", "");
                const std::string stateFilter = JsonGetString(reqJson, "state", "");
                const std::string btFilter = JsonGetString(reqJson, "bt", "");
                const std::string taskFilter = JsonGetString(reqJson, "task", "");
                const std::string beforeFilter = JsonGetString(reqJson, "before", "");
                const std::string queryFilter = JsonGetString(reqJson, "query", "");
                int64_t finishedLimit = -1;
                {
                    nlohmann::json reqObj = nlohmann::json::parse(reqJson, nullptr, false);
                    if (reqObj.is_object()) {
                        if (reqObj.contains("finished_limit") && reqObj["finished_limit"].is_number_integer()) {
                            finishedLimit = reqObj["finished_limit"].get<int64_t>();
                        } else if (reqObj.contains("finishedLimit") && reqObj["finishedLimit"].is_number_integer()) {
                            finishedLimit = reqObj["finishedLimit"].get<int64_t>();
                        }
                    }
                }
                resp = tqm_.TaskQueueList(tqFilter, stateFilter, sinceSec, err,
                                          JsonGetString(reqJson, "origin", ""), btFilter,
                                          JsonGetBool(reqJson, "include_hidden", false), taskFilter,
                                          finishedLimit, beforeFilter, queryFilter);
                // Virtual task-group rows and their provisional leaves, derived from the live
                // state on every query. Nothing is stored, so a finished group drops both rows.
                if (err.empty() && btm_ && taskFilter.empty() && beforeFilter.empty() && queryFilter.empty() &&
                    JsonGetBool(reqJson, "include_planned", false)) {
                    nlohmann::json doc = nlohmann::json::parse(resp, nullptr, false);
                    if (doc.is_object() && doc.contains("jobs") && doc["jobs"].is_array()) {
                        for (auto& row : BuildVirtualRowsJson(btm_, tqm_, tqFilter, stateFilter, btFilter)) {
                            doc["jobs"].push_back(std::move(row));
                        }
                        resp = doc.dump();
                    }
                }
            }
        } else if (action == "taskqueue_changes") {
            uint64_t since = 0;
            nlohmann::json req = nlohmann::json::parse(reqJson, nullptr, false);
            if (req.is_object() && req.contains("since")) {
                if (req["since"].is_number_unsigned()) {
                    since = req["since"].get<uint64_t>();
                } else if (req["since"].is_number_integer()) {
                    const int64_t v = req["since"].get<int64_t>();
                    since = v > 0 ? static_cast<uint64_t>(v) : 0;
                } else if (req["since"].is_string()) {
                    try {
                        since = std::stoull(req["since"].get<std::string>());
                    } catch (...) {
                        err = "invalid since";
                    }
                } else if (!req["since"].is_null()) {
                    err = "invalid since";
                }
            }
            if (err.empty()) {
                resp = tqm_.TaskQueueChanges(since, JsonGetBool(reqJson, "include_hidden", false), err);
                // Callers that send virtual_since also get the virtual rows (planned, group and
                // direction rows) as changes against that revision.
                if (err.empty() && req.is_object() && req.contains("virtual_since")) {
                    uint64_t virtualSince = 0;
                    if (req["virtual_since"].is_number_unsigned()) {
                        virtualSince = req["virtual_since"].get<uint64_t>();
                    } else if (req["virtual_since"].is_number_integer()) {
                        const int64_t v = req["virtual_since"].get<int64_t>();
                        virtualSince = v > 0 ? static_cast<uint64_t>(v) : 0;
                    } else if (req["virtual_since"].is_string()) {
                        try {
                            virtualSince = std::stoull(req["virtual_since"].get<std::string>());
                        } catch (...) {
                            virtualSince = 0;
                        }
                    }
                    const uint64_t btRev = btm_ ? btm_->StateRevision() : 0;
                    const int64_t dirVer = tqm_.DirectionVersion();
                    std::string fastJson;
                    if (TryFastUnchangedVirtual(resp, virtualSince, btRev, dirVer, fastJson)) {
                        resp = std::move(fastJson);
                    } else {
                        const nlohmann::json rows = BuildVirtualRowsJson(btm_, tqm_, "", "", "");
                        resp = AttachVirtualChanges(resp, virtualSince, rows);
                        std::lock_guard<std::mutex> lock(g_virtualRows.mutex);
                        g_virtualRows.lastBtStateRev = btRev;
                        g_virtualRows.lastDirVersion = dirVer;
                    }
                }
            }
        } else if (action == "taskqueue_get") {
            const std::string id = JsonGetString(reqJson, "id", "");
            const bool wantDigest = JsonGetBool(reqJson, "digest", false);
            const int digestBudget = static_cast<int>(JsonGetInt(reqJson, "budget", 0));
            resp = tqm_.TaskQueueGet(id,
                                     JsonGetBool(reqJson, "include_instructions", true),
                                     static_cast<int>(JsonGetInt(reqJson, "rev", 0)), err);
            // The id may be a direction or task group rather than a job; return the direction/tree instead.
            if (!err.empty() && err.find("job not found") != std::string::npos) {
                if (IsDirectionOrDirId(id)) {
                    const std::string dirId = StripDirectionRowPrefix(id);
                    nlohmann::json dirRec;
                    if (tqm_.DirectionGet(dirId, dirRec)) {
                        const std::string kind = dirRec.value("kind", "");
                        const std::string btId = dirRec.value("btId", "");
                        if (kind == "bt" && btm_ && !btId.empty()) {
                            nlohmann::json btDoc = nlohmann::json::parse(btm_->Get(btId, false), nullptr, false);
                            if (btDoc.is_object() && btDoc.value("ok", false)) {
                                btDoc["kind"] = "taskGroup";
                                btDoc["direction_id"] = dirId;
                                resp = btDoc.dump();
                                err.clear();
                            }
                        } else {
                            std::string dirErr;
                            std::string dirResp = tqm_.DirectionShow(dirId, dirErr);
                            if (dirErr.empty()) {
                                resp = dirResp;
                                err.clear();
                            }
                        }
                    }
                } else if (btm_) {
                    // Task-group rows carry a "group:" prefix that the behavior tree manager does not know.
                    nlohmann::json btDoc = nlohmann::json::parse(btm_->Get(StripGroupRowPrefix(id), false), nullptr, false);
                    if (btDoc.is_object() && btDoc.value("ok", false)) {
                        btDoc["kind"] = "taskGroup";
                        resp = btDoc.dump();
                        err.clear();
                    }
                }
            }
            if (wantDigest && err.empty()) {
                nlohmann::json doc = nlohmann::json::parse(resp, nullptr, false);
                if (doc.is_object() && doc.value("ok", false) && doc.contains("job") && doc["job"].is_object()) {
                    const auto& jobObj = doc["job"];
                    std::string logText;
                    int procId = 0;
                    std::string logFile;
                    if (jobObj.contains("attempts") && jobObj["attempts"].is_array() && !jobObj["attempts"].empty()) {
                        const auto& last = jobObj["attempts"].back();
                        if (last.is_object()) {
                            procId = last.value("process_id", 0);
                            logFile = last.value("log_file", std::string());
                        }
                    }
                    if (!logFile.empty()) {
                        logText = StripAnsiCodes(ReadFileUtf8Wide(Utf8ToWide(logFile)));
                    }
                    if (logText.empty() && procId > 0) {
                        pm_.GetOutput(procId, true, 0, logText);
                    }
                    OutputDigestOptions opts;
                    opts.budgetBytes = digestBudget > 0 ? static_cast<size_t>(digestBudget) : kDefaultOutputDigestBudget;
                    if (procId > 0) {
                        opts.hintCommand = "hancho-cli logs --id " + std::to_string(procId) + " --lines A-B";
                    } else if (!logFile.empty()) {
                        opts.hintCommand = "read " + logFile;
                    }
                    OutputDigestResult d = BuildOutputDigest(logText, opts);
                    doc["output_digest"] = d.text;
                    doc["digest_meta"] = {
                        {"total_lines", d.totalLines},
                        {"total_bytes", d.totalBytes},
                        {"budget_bytes", d.budgetBytes},
                        {"error_matches", d.errorMatchCount},
                        {"warnings", d.warningCount},
                        {"unique_warnings", d.uniqueWarningCount},
                        {"truncated", d.truncated}
                    };
                    resp = doc.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                }
            }
        } else if (action == "taskqueue_retry") {
            const std::string retryId = JsonGetString(reqJson, "id", "");
            const bool resetAttempts = JsonGetBool(reqJson, "reset_attempts", true);
            const bool refreshInstr = JsonGetBool(reqJson, "refresh_instructions", true);
            int64_t sinceSec = 0;
            const std::string sinceStr = JsonGetString(reqJson, "since", "");
            if (!sinceStr.empty() && !ParseDurationToSec(sinceStr, sinceSec)) {
                err = "invalid since '" + sinceStr + "' (use a number followed by m, h or d, e.g. 6h)";
            } else if (!retryId.empty()) {
                resp = tqm_.TaskQueueRetry(retryId, resetAttempts, refreshInstr, TaskQueueCaller::External, err);
                if (!err.empty()) {
                    if (err.find("managed by a behavior tree") != std::string::npos && btm_) {
                        // A tree-owned job: retry the tree's branch instead.
                        TaskQueueJob job;
                        if (tqm_.GetJobSnapshot(retryId, job) && !job.bt.id.empty()) {
                            resp = btm_->Retry(job.bt.id, job.bt.node, resetAttempts);
                            err.clear();
                        }
                    } else if (err.find("job not found") != std::string::npos) {
                        if (IsDirectionOrDirId(retryId)) {
                            const std::string dirId = StripDirectionRowPrefix(retryId);
                            nlohmann::json dirRec;
                            if (tqm_.DirectionGet(dirId, dirRec)) {
                                if (dirRec.value("kind", "") == "bt" && btm_ && !dirRec.value("btId", "").empty()) {
                                    resp = btm_->Retry(dirRec.value("btId", ""), "", resetAttempts);
                                    err.clear();
                                } else {
                                    std::string dirErr;
                                    resp = tqm_.DirectionRetryJobs(dirId, resetAttempts, refreshInstr,
                                                                   TaskQueueCaller::External, dirErr);
                                    if (dirErr.empty()) err.clear();
                                    else err = dirErr;
                                }
                            }
                        } else if (btm_) {
                            // The id may be a task group rather than a job.
                            resp = btm_->Retry(StripGroupRowPrefix(retryId), "", resetAttempts);
                            err.clear();
                        }
                    }
                }
            } else if (JsonGetBool(reqJson, "failed", false)) {
                // Bulk retry: every failed job, optionally limited to one queue and a time window.
                resp = tqm_.TaskQueueRetryFailed(JsonGetString(reqJson, "taskqueue", ""),
                                                 sinceSec, resetAttempts, refreshInstr, TaskQueueCaller::External, err);
            } else {
                err = "taskqueue_retry requires an id, or failed=true for bulk retry";
            }
        } else if (action == "taskqueue_supersede") {
            const std::string id = JsonGetString(reqJson, "id", "");
            const std::string reason = JsonGetString(reqJson, "reason", "");
            std::string newId = JsonGetString(reqJson, "new_id", "");
            if (newId.empty()) newId = JsonGetString(reqJson, "newId", "");
            const std::string patch = ExtractRawJsonValue(reqJson, "patch");
            const std::string origin = ExtractRawJsonValue(reqJson, "origin");
            resp = tqm_.TaskQueueSupersede(id, reason, newId, patch, origin, err);
        } else if (action == "taskqueue_update") {
            resp = tqm_.TaskQueueUpdate(JsonGetString(reqJson, "id", ""),
                                        ExtractRawJsonValue(reqJson, "patch"), TaskQueueCaller::External, err);
        } else if (action == "taskqueue_move") {
            std::string id = JsonGetString(reqJson, "id", "");
            if (id.empty()) id = JsonGetString(reqJson, "job", "");
            std::string taskId = JsonGetString(reqJson, "task", "");
            if (taskId.empty()) taskId = JsonGetString(reqJson, "taskId", "");
            if (taskId.empty()) taskId = JsonGetString(reqJson, "task_id", "");
            resp = tqm_.TaskQueueMoveToTask(id, taskId, err);
        } else if (action == "taskqueue_cancel") {
            const std::string id = JsonGetString(reqJson, "id", "");
            resp = tqm_.TaskQueueCancel(id, err);
            // The id may be a direction or task group rather than a job; cancel it instead.
            if (!err.empty() && err.find("job not found") != std::string::npos) {
                if (IsDirectionOrDirId(id)) {
                    const std::string dirId = StripDirectionRowPrefix(id);
                    nlohmann::json dirRec;
                    if (tqm_.DirectionGet(dirId, dirRec)) {
                        if (dirRec.value("kind", "") == "bt" && btm_ && !dirRec.value("btId", "").empty()) {
                            resp = btm_->Cancel(dirRec.value("btId", ""));
                            err.clear();
                        } else {
                            std::string dirErr;
                            resp = tqm_.DirectionCancelJobs(dirId, dirErr);
                            if (dirErr.empty()) err.clear();
                            else err = dirErr;
                        }
                    }
                } else if (btm_) {
                    resp = btm_->Cancel(StripGroupRowPrefix(id));
                    err.clear();
                }
            }
        } else if (action == "taskqueue_close") {
            const std::string id = JsonGetString(reqJson, "id", "");
            resp = tqm_.TaskQueueClose(id, err);
            // A direction/task group has no job to close; stop the tree or jobs.
            if (!err.empty() && err.find("job not found") != std::string::npos) {
                if (IsDirectionOrDirId(id)) {
                    const std::string dirId = StripDirectionRowPrefix(id);
                    nlohmann::json dirRec;
                    if (tqm_.DirectionGet(dirId, dirRec)) {
                        if (dirRec.value("kind", "") == "bt" && btm_ && !dirRec.value("btId", "").empty()) {
                            resp = btm_->Cancel(dirRec.value("btId", ""));
                            err.clear();
                        } else {
                            std::string dirErr;
                            resp = tqm_.DirectionCancelJobs(dirId, dirErr);
                            if (dirErr.empty()) err.clear();
                            else err = dirErr;
                        }
                    }
                } else if (btm_) {
                    resp = btm_->Cancel(StripGroupRowPrefix(id));
                    err.clear();
                }
            }
        } else if (action == "taskqueue_takeover") {
            resp = tqm_.TaskQueueTakeover(JsonGetString(reqJson, "id", ""),
                                          JsonGetString(reqJson, "by", "cli"),
                                          JsonGetString(reqJson, "reason", ""), err);
        } else if (action == "taskqueue_complete") {
            resp = tqm_.TaskQueueComplete(JsonGetString(reqJson, "id", ""),
                                          JsonGetString(reqJson, "report", ""),
                                          JsonGetString(reqJson, "result", "succeeded"),
                                          JsonGetString(reqJson, "reason", ""), err);
        } else if (action == "taskqueue_record_plain") {
            PlainRunState run;
            run.jobId = JsonGetString(reqJson, "job_id", "");
            run.name = JsonGetString(reqJson, "name", "");
            run.summary = JsonGetString(reqJson, "summary", "");
            run.command = JsonGetString(reqJson, "command", "");
            run.cwd = JsonGetString(reqJson, "cwd", "");
            run.logFile = JsonGetString(reqJson, "log_file", "");
            run.start = JsonGetString(reqJson, "start", "");
            run.end = JsonGetString(reqJson, "end", "");
            run.exitCode = static_cast<int>(JsonGetInt(reqJson, "exit_code", 0));
            if (run.jobId.empty()) {
                err = "job_id is required";
            } else if (tqm_.RecordPlainRun(run, err)) {
                resp = nlohmann::json{{"ok", true}, {"job_id", run.jobId}, {"taskqueue", "plain"}}.dump();
            }
        } else if (action == "taskqueue_pause" || action == "taskqueue_resume") {
            const bool paused = (action == "taskqueue_pause");
            const std::string name = JsonGetString(reqJson, "taskqueue", "");
            resp = tqm_.TaskQueuePause(name, paused, err);
            // The name may be a direction or task group rather than a queue.
            if (!err.empty() && err.find("task queue not found") != std::string::npos) {
                if (IsDirectionOrDirId(name)) {
                    const std::string dirId = StripDirectionRowPrefix(name);
                    nlohmann::json dirRec;
                    if (tqm_.DirectionGet(dirId, dirRec)) {
                        if (dirRec.value("kind", "") == "bt" && btm_ && !dirRec.value("btId", "").empty()) {
                            std::string btResp = btm_->Pause(dirRec.value("btId", ""), paused);
                            if (btResp.find("\"ok\":true") != std::string::npos) {
                                resp = btResp;
                                err.clear();
                            }
                        } else {
                            std::string dirErr;
                            resp = tqm_.DirectionPauseJobs(dirId, paused, dirErr);
                            if (dirErr.empty()) err.clear();
                            else err = dirErr;
                        }
                    }
                } else if (btm_) {
                    std::string btResp = btm_->Pause(StripGroupRowPrefix(name), paused);
                    if (btResp.find("\"ok\":true") != std::string::npos) {
                        resp = btResp;
                        err.clear();
                    }
                }
            }
        } else if (action == "taskqueue_pause_job") {
            const std::string id = JsonGetString(reqJson, "id", "");
            resp = tqm_.TaskQueuePauseJob(id, true, err);
            if (!err.empty() && err.find("job not found") != std::string::npos) {
                if (IsDirectionOrDirId(id)) {
                    const std::string dirId = StripDirectionRowPrefix(id);
                    nlohmann::json dirRec;
                    if (tqm_.DirectionGet(dirId, dirRec)) {
                        if (dirRec.value("kind", "") == "bt" && btm_ && !dirRec.value("btId", "").empty()) {
                            resp = btm_->Pause(dirRec.value("btId", ""), true);
                            err.clear();
                        } else {
                            std::string dirErr;
                            resp = tqm_.DirectionPauseJobs(dirId, true, dirErr);
                            if (dirErr.empty()) err.clear();
                            else err = dirErr;
                        }
                    }
                } else if (id.rfind("group:", 0) == 0 && btm_) {
                    resp = btm_->Pause(StripGroupRowPrefix(id), true);
                    err.clear();
                }
            }
        } else if (action == "taskqueue_resume_job") {
            const std::string id = JsonGetString(reqJson, "id", "");
            resp = tqm_.TaskQueuePauseJob(id, false, err);
            if (!err.empty() && err.find("job not found") != std::string::npos) {
                if (IsDirectionOrDirId(id)) {
                    const std::string dirId = StripDirectionRowPrefix(id);
                    nlohmann::json dirRec;
                    if (tqm_.DirectionGet(dirId, dirRec)) {
                        if (dirRec.value("kind", "") == "bt" && btm_ && !dirRec.value("btId", "").empty()) {
                            resp = btm_->Pause(dirRec.value("btId", ""), false);
                            err.clear();
                        } else {
                            std::string dirErr;
                            resp = tqm_.DirectionPauseJobs(dirId, false, dirErr);
                            if (dirErr.empty()) err.clear();
                            else err = dirErr;
                        }
                    }
                } else if (id.rfind("group:", 0) == 0 && btm_) {
                    resp = btm_->Pause(StripGroupRowPrefix(id), false);
                    err.clear();
                }
            }
        } else if (action == "taskqueue_wait") {
            resp = tqm_.TaskQueueWait(JsonGetString(reqJson, "taskqueue", ""),
                                      static_cast<int>(JsonGetInt(reqJson, "since_version", 0)),
                                      static_cast<int>(JsonGetInt(reqJson, "timeout_ms", 30000)), err);
        } else if (action == "taskqueue_purge") {
            if (reqJson.find("\"older_than_sec\"") != std::string::npos) {
                resp = tqm_.TaskQueuePurgeOlderThan(JsonGetString(reqJson, "taskqueue", ""),
                                                    JsonGetInt(reqJson, "older_than_sec", 0), err);
            } else {
                resp = tqm_.TaskQueuePurge(JsonGetString(reqJson, "taskqueue", ""),
                                           ExtractRawJsonValue(reqJson, "states"), err);
            }
        } else if (action == "taskqueue_remove") {
            const std::string id = JsonGetString(reqJson, "id", "");
            const bool force = JsonGetBool(reqJson, "force", false);
            resp = tqm_.TaskQueueRemove(id, force, err);
            // The id may be a direction or task group rather than a job; remove the tree/jobs instead.
            if (!err.empty() &&
                (err.find("job not found") != std::string::npos || err.find("virtual") != std::string::npos)) {
                if (IsDirectionOrDirId(id)) {
                    const std::string dirId = StripDirectionRowPrefix(id);
                    nlohmann::json dirRec;
                    if (tqm_.DirectionGet(dirId, dirRec)) {
                        if (dirRec.value("kind", "") == "bt" && btm_ && !dirRec.value("btId", "").empty()) {
                            resp = btm_->Remove(dirRec.value("btId", ""));
                            err.clear();
                        } else {
                            std::string dirErr;
                            resp = tqm_.DirectionRemoveJobs(dirId, force, dirErr);
                            if (dirErr.empty()) err.clear();
                            else err = dirErr;
                        }
                    }
                } else if (btm_) {
                    resp = btm_->Remove(StripGroupRowPrefix(id));
                    err.clear();
                }
            }
        } else if (action == "taskqueue_link") {
            resp = tqm_.TaskQueueLink(JsonGetString(reqJson, "job", ""),
                                      JsonGetString(reqJson, "depends_on", ""),
                                      JsonGetString(reqJson, "on", ""), err);
        } else if (action == "taskqueue_unlink") {
            resp = tqm_.TaskQueueUnlink(JsonGetString(reqJson, "job", ""),
                                        JsonGetString(reqJson, "depends_on", ""), err);
        } else if (action == "taskqueue_graph") {
            resp = tqm_.TaskQueueGraph(JsonGetString(reqJson, "taskqueue", ""),
                                       JsonGetString(reqJson, "root", ""), err);
        } else if (action == "taskqueue_counts") {
            TaskQueueCounts c = tqm_.GetJobCounts();
            int64_t btPendingSec = 0;
            int btPlanned = 0;
            if (btm_) {
                BtRemainingInfo info = btm_->GetRemainingInfo();
                btPendingSec = info.pendingSec;
                btPlanned = static_cast<int>(info.planned.size());
            }
            int64_t sumRemainingSec = c.sumRemainingSec;
            if (btPendingSec > 0) {
                sumRemainingSec = (sumRemainingSec < 0) ? btPendingSec : sumRemainingSec + btPendingSec;
            }
            const int pendingWithPlanned = c.pending + btPlanned;
            const int totalWithPlanned = c.total + btPlanned;
            nlohmann::json counts;
            counts["running"] = c.running;
            counts["waiting"] = c.waiting;
            counts["pending"] = pendingWithPlanned;
            counts["blocked"] = c.blocked;
            counts["succeeded"] = c.succeeded;
            counts["failed"] = c.failed;
            counts["cancelled"] = c.cancelled;
            counts["closed"] = c.closed;
            counts["takenOver"] = c.takenOver;
            counts["waitingForPermit"] = c.waitingForPermit;
            counts["total"] = totalWithPlanned;
            counts["bt_planned"] = btPlanned;
            counts["bt_remaining_sec"] = btPendingSec;
            counts["min_remaining_sec"] = c.minRemainingSec;
            counts["sum_remaining_sec"] = sumRemainingSec;
            nlohmann::json out;
            out["ok"] = true;
            out["counts"] = counts;
            out["running"] = c.running;
            out["waiting"] = c.waiting;
            out["pending"] = pendingWithPlanned;
            out["blocked"] = c.blocked;
            out["succeeded"] = c.succeeded;
            out["failed"] = c.failed;
            out["cancelled"] = c.cancelled;
            out["closed"] = c.closed;
            out["takenOver"] = c.takenOver;
            out["waitingForPermit"] = c.waitingForPermit;
            out["total"] = totalWithPlanned;
            out["bt_planned"] = btPlanned;
            out["bt_remaining_sec"] = btPendingSec;
            out["min_remaining_sec"] = c.minRemainingSec;
            out["sum_remaining_sec"] = sumRemainingSec;
            return out.dump();
        } else if (action == "taskqueue_resource_locks") {
            if (reqJson.find("\"enabled\"") != std::string::npos) {
                bool enabled = JsonGetBool(reqJson, "enabled", true);
                tqm_.SetResourceLocksEnabled(enabled);
            }
            nlohmann::json out;
            out["ok"] = true;
            out["enabled"] = tqm_.GetResourceLocksEnabled();
            return out.dump();
        } else if (action == "taskqueue_diagnose" || action == "failure_diagnose") {
            int procId = static_cast<int>(JsonGetInt(reqJson, "process_id", 0));
            if (procId <= 0) procId = static_cast<int>(JsonGetInt(reqJson, "proc_id", 0));
            std::string jobId = JsonGetString(reqJson, "job_id", "");
            if (jobId.empty()) jobId = JsonGetString(reqJson, "id", "");
            std::string tqName = JsonGetString(reqJson, "taskqueue", "");
            bool breakdown = JsonGetBool(reqJson, "breakdown", false);
            auto diagStr = [](const nlohmann::json& j, const char* key, const std::string& fallback = std::string()) {
                if (!j.is_object()) return fallback;
                auto it = j.find(key);
                return (it != j.end() && it->is_string()) ? it->get<std::string>() : fallback;
            };
            auto diagInt = [](const nlohmann::json& j, const char* key, int fallback = 0) {
                if (!j.is_object()) return fallback;
                auto it = j.find(key);
                return (it != j.end() && it->is_number_integer()) ? static_cast<int>(it->get<int64_t>()) : fallback;
            };

            if (breakdown || (!tqName.empty() && procId <= 0 && jobId.empty())) {
                std::string listErr;
                std::string listResp = tqm_.TaskQueueList(tqName, "failed", 0, listErr);
                nlohmann::json root = nlohmann::json::parse(listResp, nullptr, false);
                std::map<std::string, int> classCounts;
                if (root.is_object() && root.contains("jobs") && root["jobs"].is_array()) {
                    for (const auto& job : root["jobs"]) {
                        if (!job.is_object()) continue;
                        auto attempts = job.find("attempts");
                        if (attempts != job.end() && attempts->is_array()) {
                            for (const auto& att : *attempts) {
                                if (!att.is_object()) continue;
                                auto f = att.find("failure");
                                if (f != att.end() && f->is_object() && !f->empty()) {
                                    std::string c = diagStr(*f, "class", "unknown");
                                    classCounts[c]++;
                                }
                            }
                        }
                    }
                }
                nlohmann::json classesObj = nlohmann::json::object();
                std::ostringstream summary;
                bool first = true;
                for (const auto& kv : classCounts) {
                    classesObj[kv.first] = kv.second;
                    if (!first) summary << ", ";
                    summary << kv.first << " x" << kv.second;
                    first = false;
                }
                nlohmann::json out;
                out["ok"] = true;
                out["taskqueue"] = tqName;
                out["classes"] = classesObj;
                out["summary"] = summary.str();
                return out.dump();
            }

            if (procId > 0) {
                std::string listErr;
                std::string listResp = tqm_.TaskQueueList("", "", 0, listErr);
                nlohmann::json root = nlohmann::json::parse(listResp, nullptr, false);
                if (root.is_object() && root.contains("jobs") && root["jobs"].is_array()) {
                    for (const auto& job : root["jobs"]) {
                        if (!job.is_object()) continue;
                        auto attempts = job.find("attempts");
                        if (attempts == job.end() || !attempts->is_array()) continue;
                        for (const auto& attempt : *attempts) {
                            if (!attempt.is_object()) continue;
                            if (diagInt(attempt, "process_id") == procId) {
                                auto f = attempt.find("failure");
                                nlohmann::json out;
                                out["ok"] = true;
                                out["found"] = true;
                                out["process_id"] = procId;
                                out["job_id"] = diagStr(job, "id");
                                out["taskqueue"] = diagStr(job, "taskqueue");
                                out["attempt"] = diagInt(attempt, "attempt", 1);
                                out["failure"] = (f != attempt.end() && f->is_object()) ? *f : nlohmann::json::object();
                                return out.dump();
                            }
                        }
                    }
                }
                ProcessSnapshot snap;
                if (pm_.GetSnapshot(procId, snap)) {
                    nlohmann::json out;
                    out["ok"] = true;
                    out["found"] = true;
                    out["process_id"] = procId;
                    out["state"] = ProcStateToString(snap.state);
                    out["exit_code"] = snap.exitCode;
                    nlohmann::json fail;
                    fail["class"] = (snap.state == ProcState::TimedOut || snap.state == ProcState::IdleTimedOut || snap.state == ProcState::StartupTimedOut) ? "timeout" : (snap.exitCode != 0 ? "exit_nonzero" : "none");
                    fail["summary"] = snap.lastLinePreview;
                    out["failure"] = fail;
                    return out.dump();
                }
                return "{\"ok\":false,\"error\":\"process not found: " + std::to_string(procId) + "\"}";
            }

            if (!jobId.empty()) {
                std::string getErr;
                std::string getResp = tqm_.TaskQueueGet(jobId, false, 0, getErr);
                nlohmann::json root = nlohmann::json::parse(getResp, nullptr, false);
                nlohmann::json job = (root.is_object() && root.contains("job") && root["job"].is_object()) ? root["job"] : root;
                if (job.is_object() && job.contains("attempts") && job["attempts"].is_array()) {
                    nlohmann::json lastFailure = nlohmann::json::object();
                    int lastAttempt = 0;
                    for (const auto& att : job["attempts"]) {
                        if (!att.is_object()) continue;
                        lastAttempt = diagInt(att, "attempt", lastAttempt);
                        auto f = att.find("failure");
                        if (f != att.end() && f->is_object() && !f->empty()) {
                            lastFailure = *f;
                        }
                    }
                    nlohmann::json out;
                    out["ok"] = true;
                    out["found"] = true;
                    out["job_id"] = jobId;
                    out["attempt"] = lastAttempt;
                    out["failure"] = lastFailure;
                    return out.dump();
                }
                return "{\"ok\":false,\"error\":\"job not found or has no attempts: " + JsonEscape(jobId) + "\"}";
            }
            return "{\"ok\":false,\"error\":\"taskqueue_diagnose requires process_id, job_id, or taskqueue\"}";
        }
        if (!resp.empty()) {
            HWND hwnd = notifyHwnd_.load();
            if (hwnd) PostMessageW(hwnd, WM_PC_IPC_EVENT, 0, 0);
            return resp;
        }
        return "{\"ok\":false,\"error\":\"" + JsonEscape(err.empty() ? "unknown taskqueue action" : err) + "\"}";
    }
    else if (action.rfind("bt_", 0) == 0) {
        if (!btm_) {
            return "{\"ok\":false,\"error\":\"behavior trees are not available\"}";
        }
        using json = nlohmann::json;
        json req = json::parse(reqJson, nullptr, false);
        if (req.is_discarded() || !req.is_object()) {
            return "{\"ok\":false,\"error\":\"invalid JSON request\"}";
        }

        auto extractBtPayload = [&](std::string& outJsonText, std::string& outErr) -> bool {
            for (const char* k : {"bt", "patch", "nodeDef", "def", "json"}) {
                if (req.contains(k) && !req[k].is_null()) {
                    if (req[k].is_object() || req[k].is_array()) {
                        outJsonText = req[k].dump();
                        return true;
                    }
                    if (req[k].is_string()) {
                        outJsonText = req[k].get<std::string>();
                        return !outJsonText.empty();
                    }
                }
            }
            if (req.contains("file") && req["file"].is_string()) {
                std::string fileUtf8 = req["file"].get<std::string>();
                if (fileUtf8.empty()) {
                    outErr = "file path cannot be empty";
                    return false;
                }
                std::wstring absPath = ResolveAbsolutePathWide(Utf8ToWide(fileUtf8));
                std::ifstream ifs(absPath, std::ios::binary);
                if (!ifs) {
                    outErr = "cannot open file: " + fileUtf8;
                    return false;
                }
                std::ostringstream ss;
                ss << ifs.rdbuf();
                outJsonText = ss.str();
                return true;
            }
            if (action == "bt_update") {
                json patch = req;
                patch.erase("action");
                patch.erase("id");
                patch.erase("node");
                if (!patch.empty()) {
                    outJsonText = patch.dump();
                    return true;
                }
            }
            outErr = action + " requires 'bt' (JSON) or 'file'";
            return false;
        };

        std::string resp;
        if (action == "bt_validate") {
            std::string btJson, err;
            if (!extractBtPayload(btJson, err)) {
                return "{\"ok\":false,\"valid\":false,\"error\":\"" + JsonEscape(err) + "\"}";
            }
            resp = btm_->Validate(btJson, JsonGetBool(reqJson, "strict", false));
        } else if (action == "bt_start") {
            std::string btJson, err;
            if (!extractBtPayload(btJson, err)) {
                return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
            }
            const std::string taskId = JsonGetString(reqJson, "task", "");
            if (!taskId.empty()) {
                if (!tqm_.ValidateTaskActive(taskId, err)) {
                    return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
                }
                auto btDef = json::parse(btJson, nullptr, false);
                if (btDef.is_object()) {
                    btDef["taskId"] = taskId;
                    btJson = btDef.dump();
                }
            }
            // Jobs the tree adds carry the origin of whoever started it; set it before
            // Start, which may already add the first jobs.
            if (req.contains("origin") && req["origin"].is_object()) {
                auto btDef = json::parse(btJson, nullptr, false);
                if (btDef.is_object() && btDef.contains("id") && btDef["id"].is_string()) {
                    tqm_.SetBtOrigin(btDef["id"].get<std::string>(), req["origin"].dump());
                }
            }
            bool triage = JsonGetBool(reqJson, "triage", true);
            {
                auto btDef = json::parse(btJson, nullptr, false);
                if (btDef.is_object() && btDef.contains("triage") && btDef["triage"].is_boolean()) {
                    triage = btDef["triage"].get<bool>();
                }
            }
            bool replace = JsonGetBool(reqJson, "replace", false);
            resp = btm_->Start(btJson, JsonGetBool(reqJson, "paused", false), triage, replace);
            if (JsonGetBool(reqJson, "cancel_on_client_exit", false)) {
                const uint32_t clientPid = static_cast<uint32_t>(JsonGetInt(reqJson, "client_pid", 0));
                if (clientPid > 0) {
                    nlohmann::json startedDoc = nlohmann::json::parse(resp, nullptr, false);
                    if (startedDoc.is_object() && startedDoc.value("ok", false)) {
                        const std::string dirId = startedDoc.value("directionId", std::string());
                        if (!dirId.empty()) {
                            std::string watchErr;
                            tqm_.WatchDirectionClient(dirId, clientPid, watchErr);
                        }
                    }
                }
            }
        } else if (action == "bt_register") {
            std::string btJson, err;
            if (!extractBtPayload(btJson, err)) {
                return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
            }
            std::string taskId = JsonGetString(reqJson, "task", "");
            if (taskId.empty()) taskId = JsonGetString(reqJson, "taskId", "");
            if (taskId.empty()) taskId = JsonGetString(reqJson, "task_id", "");
            if (taskId.empty()) {
                return "{\"ok\":false,\"error\":\"bt_register requires 'task' (task id)\"}";
            }
            auto btDef = json::parse(btJson, nullptr, false);
            if (btDef.is_object()) {
                btDef["taskId"] = taskId;
                btJson = btDef.dump();
            }
            if (req.contains("origin") && req["origin"].is_object() &&
                btDef.is_object() && btDef.contains("id") && btDef["id"].is_string()) {
                tqm_.SetBtOrigin(btDef["id"].get<std::string>(), req["origin"].dump());
            }
            bool triage = JsonGetBool(reqJson, "triage", true);
            if (btDef.is_object() && btDef.contains("triage") && btDef["triage"].is_boolean()) {
                triage = btDef["triage"].get<bool>();
            }
            resp = btm_->Register(btJson, taskId, triage);
        } else if (action == "bt_get") {
            std::string id = req.value("id", std::string());
            bool compact = req.value("compact", false);
            resp = btm_->Get(id, compact);
        } else if (action == "bt_list") {
            resp = btm_->List();
        } else if (action == "bt_wait") {
            std::string id = req.value("id", std::string());
            uint64_t sinceVer = 0;
            if (req.contains("sinceVersion") && req["sinceVersion"].is_number()) {
                sinceVer = req["sinceVersion"].get<uint64_t>();
            } else if (req.contains("since_version") && req["since_version"].is_number()) {
                sinceVer = req["since_version"].get<uint64_t>();
            }
            int timeoutMs = 60000;
            if (req.contains("timeoutMs") && req["timeoutMs"].is_number_integer()) {
                timeoutMs = req["timeoutMs"].get<int>();
            } else if (req.contains("timeout_ms") && req["timeout_ms"].is_number_integer()) {
                timeoutMs = req["timeout_ms"].get<int>();
            }
            bool compact = req.value("compact", false);
            int64_t sinceEventSeq = -1;
            if (req.contains("sinceEventSeq") && req["sinceEventSeq"].is_number_integer()) {
                sinceEventSeq = req["sinceEventSeq"].get<int64_t>();
            } else if (req.contains("since_event_seq") && req["since_event_seq"].is_number_integer()) {
                sinceEventSeq = req["since_event_seq"].get<int64_t>();
            }
            resp = btm_->Wait(id, sinceVer, timeoutMs, compact, sinceEventSeq);
        } else if (action == "bt_wait_many") {
            std::vector<std::string> ids;
            if (req.contains("ids")) {
                const auto& v = req["ids"];
                if (v.is_array()) {
                    for (const auto& x : v) if (x.is_string()) ids.push_back(x.get<std::string>());
                } else if (v.is_string()) {
                    std::string cur;
                    for (char c : v.get<std::string>() + ",") {
                        if (c == ',') { if (!cur.empty()) ids.push_back(cur); cur.clear(); }
                        else if (c != ' ') cur += c;
                    }
                }
            }
            std::map<std::string, uint64_t> since;
            if (req.contains("since") && req["since"].is_object()) {
                for (auto it = req["since"].begin(); it != req["since"].end(); ++it) {
                    if (it.value().is_number_unsigned() || it.value().is_number_integer()) {
                        since[it.key()] = it.value().get<uint64_t>();
                    }
                }
            }
            int timeoutMs = 60000;
            if (req.contains("timeoutMs") && req["timeoutMs"].is_number_integer()) {
                timeoutMs = req["timeoutMs"].get<int>();
            } else if (req.contains("timeout_ms") && req["timeout_ms"].is_number_integer()) {
                timeoutMs = req["timeout_ms"].get<int>();
            }
            resp = btm_->WaitMany(ids, req.value("taskqueue", std::string()), since, timeoutMs,
                                  req.value("compact", true));
        } else if (action == "bt_resume") {
            std::string id = req.value("id", std::string());
            std::string node = req.value("node", std::string());
            std::string answer = req.value("answer", std::string());
            std::string rationale = req.value("rationale", std::string());
            std::string varsJson;
            if (req.contains("vars") && !req["vars"].is_null()) {
                if (req["vars"].is_object()) varsJson = req["vars"].dump();
                else if (req["vars"].is_string()) varsJson = req["vars"].get<std::string>();
                else varsJson = req["vars"].dump();
            }
            resp = btm_->Resume(id, node, answer, rationale, varsJson);
        } else if (action == "bt_retry") {
            std::string id = req.value("id", std::string());
            std::string from = req.value("from", req.value("fromNode", req.value("from_node", req.value("node", std::string()))));
            bool resetCounters = false;
            if (req.contains("resetCounters") && req["resetCounters"].is_boolean()) {
                resetCounters = req["resetCounters"].get<bool>();
            } else if (req.contains("reset_counters") && req["reset_counters"].is_boolean()) {
                resetCounters = req["reset_counters"].get<bool>();
            }
            resp = btm_->Retry(id, from, resetCounters);
        } else if (action == "bt_update") {
            std::string id = req.value("id", std::string());
            std::string node = req.value("node", std::string());
            std::string btJson, err;
            if (!extractBtPayload(btJson, err)) {
                return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
            }
            resp = btm_->Update(id, node, btJson);
        } else if (action == "bt_append") {
            std::string id = req.value("id", std::string());
            std::string node = req.value("node", std::string());
            std::string btJson, err;
            if (!extractBtPayload(btJson, err)) {
                return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
            }
            resp = btm_->Append(id, node, btJson);
        } else if (action == "bt_insert") {
            std::string id = req.value("id", std::string());
            std::string after = req.value("after", req.value("node", std::string()));
            std::string btJson, err;
            if (!extractBtPayload(btJson, err)) {
                return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
            }
            resp = btm_->InsertAfter(id, after, btJson);
        } else if (action == "bt_replace") {
            std::string id = req.value("id", std::string());
            std::string node = req.value("node", std::string());
            std::string btJson, err;
            if (!extractBtPayload(btJson, err)) {
                return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
            }
            resp = btm_->ReplaceNode(id, node, btJson);
        } else if (action == "bt_cancel") {
            std::string id = req.value("id", std::string());
            resp = btm_->Cancel(id);
        } else if (action == "bt_prune") {
            std::string id = req.value("id", std::string());
            std::string node = req.value("node", std::string());
            resp = btm_->Prune(id, node);
        } else if (action == "bt_remove") {
            std::string id = req.value("id", std::string());
            resp = btm_->Remove(id);
        } else if (action == "bt_pause") {
            std::string id = req.value("id", std::string());
            bool paused = true;
            if (req.contains("paused")) {
                if (req["paused"].is_boolean()) paused = req["paused"].get<bool>();
                else if (req["paused"].is_string()) paused = (req["paused"].get<std::string>() != "false" && req["paused"].get<std::string>() != "0");
            }
            resp = btm_->Pause(id, paused);
        } else if (action == "bt_restart") {
            std::string id = req.value("id", std::string());
            bool paused = JsonGetBool(reqJson, "paused", false);
            resp = btm_->Restart(id, paused);
        } else if (action == "bt_wake") {
            std::string id = req.value("id", std::string());
            std::string node = req.value("node", std::string());
            std::string engine = req.value("engine", std::string());
            std::string model = req.value("model", std::string());
            if (id.empty() && !engine.empty()) {
                int woken = btm_->WakeForEngine(engine, model);
                nlohmann::json out = {{"ok", true}, {"woken", woken}};
                resp = out.dump();
            } else {
                resp = btm_->Wake(id, node);
            }
        } else {
            return "{\"ok\":false,\"error\":\"Unknown BT IPC action: " + JsonEscape(action) + "\"}";
        }

        HWND hwnd = notifyHwnd_.load();
        if (hwnd) PostMessageW(hwnd, WM_PC_IPC_EVENT, 0, 0);
        return resp;
    }
    else if (action.rfind("memory_", 0) == 0) {
        if (action == "memory_note" || action == "memory_approve" || action == "memory_promote" ||
            action == "memory_retract" || action == "memory_prune") {
            InvalidateMemoryStorageStatsCache();
        }
        if (action == "memory_search") {
            memory::Query q;
            std::string qErr;
            memory::ParseQueryJson(reqJson, q, qErr);
            if (q.text.empty()) {
                q.text = JsonGetString(reqJson, "query", "");
            }
            if (q.text.empty()) {
                q.text = JsonGetString(reqJson, "text", "");
            }
            return memory::SearchJson(q);
        } else if (action == "memory_get") {
            std::string id = JsonGetString(reqJson, "id", "");
            std::string kind = JsonGetString(reqJson, "kind", "");
            if (id.empty()) {
                return "{\"ok\":false,\"error\":\"id is required for memory_get\"}";
            }
            return memory::GetJson(id, kind);
        } else if (action == "memory_stats") {
            memory::Query q;
            std::string qErr;
            memory::ParseQueryJson(reqJson, q, qErr);
            return memory::StatsJson(q);
        } else if (action == "memory_storage_stats") {
            auto stats = GetCachedMemoryStorageStats();
            nlohmann::json out;
            out["ok"] = true;
            out["total_bytes"] = stats.totalBytes;
            out["limit_bytes"] = stats.limitBytes;
            out["l1_bytes"] = stats.l1Bytes;
            out["l2_bytes"] = stats.l2Bytes;
            out["l3_bytes"] = stats.l3Bytes;
            out["index_bytes"] = stats.indexBytes;
            out["other_bytes"] = stats.otherBytes;
            out["near_limit"] = stats.nearLimit;
            out["exceeded"] = stats.exceeded;
            out["warning"] = stats.warning;
            return out.dump();
        } else if (action == "memory_retract") {
            std::string id = JsonGetString(reqJson, "id", "");
            if (id.empty()) {
                return "{\"ok\":false,\"error\":\"id is required for memory_retract\"}";
            }
            std::string reason = JsonGetString(reqJson, "reason", "");
            std::string who = JsonGetString(reqJson, "retracted_by", "gui");
            return memory::RetractJson(id, who, reason);
        } else if (action == "memory_promote") {
            std::string id = JsonGetString(reqJson, "id", "");
            if (id.empty()) {
                return "{\"ok\":false,\"error\":\"id is required for memory_promote\"}";
            }
            std::string approvedBy = JsonGetString(reqJson, "approved_by", "gui:human");
            return memory::ApproveJson(id, approvedBy);
        } else if (action == "memory_compare" || action == "memory_inject_compare") {
            std::string job = JsonGetString(reqJson, "job", "");
            if (job.empty()) job = JsonGetString(reqJson, "job_name", "");
            std::string tq = JsonGetString(reqJson, "taskqueue", "");
            std::string since = JsonGetString(reqJson, "since", "");
            return MemoryInjectCompareJson(job, tq, since);
        } else if (action == "memory_prune") {
            memory::PruneOptions opts;
            opts.dryRun = JsonGetBool(reqJson, "dry_run", false);
            opts.retentionDays = static_cast<int>(JsonGetInt(reqJson, "retention_days", 90));
            return memory::PruneRunRecordsJson(opts);
        }
        return "{\"ok\":false,\"error\":\"Unknown memory action: " + JsonEscape(action) + "\"}";
    }
    else if (action.rfind("chat_", 0) == 0 || action.rfind("ipmsg_", 0) == 0) {
        return HandleChatAction(action, reqJson);
    }
    else if (action.rfind("config_", 0) == 0) {
        std::wstring configPath = PathJoinWide(GetEffectiveDataDirectoryWide(), L"config.json");
        if (action == "config_get") {
            nlohmann::json cfg = nlohmann::json::object();
            const auto configParser = [](const std::string& content, nlohmann::json& out,
                                         std::string& outErr) -> bool {
                out = nlohmann::json::object();
                if (content.empty()) return true;
                nlohmann::json parsed = nlohmann::json::parse(content, nullptr, false);
                if (parsed.is_discarded()) {
                    outErr = "invalid json";
                    return true;
                }
                if (parsed.is_object()) out = std::move(parsed);
                return true;
            };
            nlohmann::json cachedCfg;
            std::string cacheErr;
            if (ConfigJsonCache().GetOrLoad(configPath, configParser, cachedCfg, cacheErr) &&
                cachedCfg.is_object()) {
                cfg = std::move(cachedCfg);
            }
            // Warm the shared AppConfig cache used by theme/escalation readers as well.
            (void)LoadAppConfig();
            if (!cfg.contains("resource_locks")) {
                cfg["resource_locks"] = tqm_.GetResourceLocksEnabled();
            }
            if (!cfg.contains("resource_resolve_links")) {
                cfg["resource_resolve_links"] = tqm_.GetResourceResolveLinks();
            }
            if (!cfg.contains("llm_max_events")) {
                cfg["llm_max_events"] = GetLlmMaxEvents();
            }
            if (!cfg.contains("restore_usage_graph")) {
                cfg["restore_usage_graph"] = IsUsageHistoryPersistence();
            }
            if (!cfg.contains("usage_round_time")) {
                cfg["usage_round_time"] = GetUsageRoundTime();
            }
            if (!cfg.contains("webui") || !cfg["webui"].is_object()) {
                cfg["webui"] = nlohmann::json::object();
            }
            {
                nlohmann::json& w = cfg["webui"];
                if (!w.contains("enabled")) w["enabled"] = true;
                if (!w.contains("scope")) w["scope"] = "loopback";
                if (!w.contains("host")) w["host"] = "0.0.0.0";
                if (!w.contains("port")) w["port"] = 9138;
                if (!w.contains("allowed_hosts")) w["allowed_hosts"] = nlohmann::json::array();
                if (!w.contains("allowed_origins")) w["allowed_origins"] = nlohmann::json::array();
            }
            if (!cfg.contains("terminal") || !cfg["terminal"].is_object()) {
                cfg["terminal"] = nlohmann::json::object();
            }
            {
                nlohmann::json& t = cfg["terminal"];
                if (!t.contains("local")) t["local"] = true;
                if (!t.contains("remote")) t["remote"] = false;
                if (!t.contains("host")) t["host"] = "0.0.0.0";
                if (!t.contains("port")) t["port"] = 9139;
                if (!t.contains("token")) t["token"] = "";
                if (!t.contains("history_bytes")) t["history_bytes"] = 32 * 1024 * 1024;
            }
            {
                nlohmann::json& m = EnsureChatBlock(cfg);
                nlohmann::json defaults = IpmsgConfig().ToJson();
                for (auto it = defaults.begin(); it != defaults.end(); ++it) {
                    if (!m.contains(it.key())) m[it.key()] = it.value();
                }
                if (!m.contains("handler") || !m["handler"].is_object()) {
                    m["handler"] = nlohmann::json::object();
                }
                nlohmann::json handlerDefaults = IpmsgHandlerConfig().ToJson();
                for (auto it = handlerDefaults.begin(); it != handlerDefaults.end(); ++it) {
                    if (!m["handler"].contains(it.key())) m["handler"][it.key()] = it.value();
                }
            }
            const UiTerms curTerms = ParseUiTermsFromConfigJson(cfg);
            const UiTerms curLlmTerms = ParseLlmUiTermsFromConfigJson(cfg);
            const UiTerms effTerms = EffectiveUiTerms(curTerms, curLlmTerms);
            cfg["ui_terms"] = {
                {"task", curTerms.task}, {"direction", curTerms.direction},
                {"card", curTerms.card}, {"job", curTerms.job},
                {"task_prefix", curTerms.taskPrefix}, {"direction_prefix", curTerms.directionPrefix},
                {"card_prefix", curTerms.cardPrefix}, {"job_prefix", curTerms.jobPrefix}
            };
            cfg["llm_ui_terms"] = {
                {"task", curLlmTerms.task}, {"direction", curLlmTerms.direction},
                {"card", curLlmTerms.card}, {"job", curLlmTerms.job},
                {"task_prefix", curLlmTerms.taskPrefix}, {"direction_prefix", curLlmTerms.directionPrefix},
                {"card_prefix", curLlmTerms.cardPrefix}, {"job_prefix", curLlmTerms.jobPrefix}
            };
            const IdPrefixes curIdPrefs = ParseIdPrefixesFromConfigJson(cfg);
            cfg["id_prefixes"] = {
                {"task", curIdPrefs.task}, {"direction", curIdPrefs.direction},
                {"card", curIdPrefs.card}, {"job", curIdPrefs.job}
            };
            cfg["card_term"] = effTerms.card;
            cfg["ui_term_priority"] = curTerms.priority;
            nlohmann::json out;
            out["ok"] = true;
            out["config"] = cfg;
            return out.dump();
        } else if (action == "config_set") {
            nlohmann::json req = nlohmann::json::parse(reqJson, nullptr, false);
            if (req.is_discarded() || !req.is_object()) {
                return "{\"ok\":false,\"error\":\"invalid JSON request\"}";
            }
            nlohmann::json patch = nlohmann::json::object();
            if (req.contains("config") && req["config"].is_object()) {
                patch = req["config"];
            } else if (req.contains("patch") && req["patch"].is_object()) {
                patch = req["patch"];
            } else {
                patch = req;
                patch.erase("action");
            }
            std::string content = ReadFileUtf8Wide(configPath);
            nlohmann::json cfg = nlohmann::json::object();
            if (!content.empty()) {
                nlohmann::json parsed = nlohmann::json::parse(content, nullptr, false);
                if (parsed.is_object()) cfg = parsed;
            }
            EnsureChatBlock(cfg);
            const nlohmann::json before = cfg;
            if (patch.contains("ipmsg") && !patch.contains("chat")) {
                patch["chat"] = patch["ipmsg"];
            }
            patch.erase("ipmsg");
            for (auto it = patch.begin(); it != patch.end(); ++it) {
                if (it.key() == "chat" && it.value().is_object()) {
                    nlohmann::json& chat = EnsureChatBlock(cfg);
                    for (auto cit = it.value().begin(); cit != it.value().end(); ++cit) {
                        if (cit.key() == "handler" && cit.value().is_object() &&
                            chat.contains("handler") && chat["handler"].is_object()) {
                            for (auto hit = cit.value().begin(); hit != cit.value().end(); ++hit) {
                                chat["handler"][hit.key()] = hit.value();
                            }
                        } else {
                            chat[cit.key()] = cit.value();
                        }
                    }
                } else {
                    cfg[it.key()] = it.value();
                }
            }
            if (patch.contains("ui_terms") || patch.contains("llm_ui_terms") ||
                patch.contains("card_term") || patch.contains("ui_term_priority")) {
                UiTerms cand = ParseUiTermsFromConfigJson(before);
                UiTerms candLlm = ParseLlmUiTermsFromConfigJson(before);
                if (patch.contains("card_term") && patch["card_term"].is_string()) {
                    cand.card = patch["card_term"].get<std::string>();
                }
                if (patch.contains("ui_terms") && patch["ui_terms"].is_object()) {
                    const auto& u = patch["ui_terms"];
                    if (u.contains("task") && u["task"].is_string()) cand.task = u["task"].get<std::string>();
                    if (u.contains("direction") && u["direction"].is_string()) cand.direction = u["direction"].get<std::string>();
                    if (u.contains("card") && u["card"].is_string()) cand.card = u["card"].get<std::string>();
                    if (u.contains("job") && u["job"].is_string()) cand.job = u["job"].get<std::string>();
                    if (u.contains("task_prefix") && u["task_prefix"].is_string()) cand.taskPrefix = u["task_prefix"].get<std::string>();
                    if (u.contains("direction_prefix") && u["direction_prefix"].is_string()) cand.directionPrefix = u["direction_prefix"].get<std::string>();
                    if (u.contains("card_prefix") && u["card_prefix"].is_string()) cand.cardPrefix = u["card_prefix"].get<std::string>();
                    if (u.contains("job_prefix") && u["job_prefix"].is_string()) cand.jobPrefix = u["job_prefix"].get<std::string>();
                }
                if (patch.contains("llm_ui_terms") && patch["llm_ui_terms"].is_object()) {
                    const auto& u = patch["llm_ui_terms"];
                    if (u.contains("task") && u["task"].is_string()) candLlm.task = u["task"].get<std::string>();
                    if (u.contains("direction") && u["direction"].is_string()) candLlm.direction = u["direction"].get<std::string>();
                    if (u.contains("card") && u["card"].is_string()) candLlm.card = u["card"].get<std::string>();
                    if (u.contains("job") && u["job"].is_string()) candLlm.job = u["job"].get<std::string>();
                    if (u.contains("task_prefix") && u["task_prefix"].is_string()) candLlm.taskPrefix = u["task_prefix"].get<std::string>();
                    if (u.contains("direction_prefix") && u["direction_prefix"].is_string()) candLlm.directionPrefix = u["direction_prefix"].get<std::string>();
                    if (u.contains("card_prefix") && u["card_prefix"].is_string()) candLlm.cardPrefix = u["card_prefix"].get<std::string>();
                    if (u.contains("job_prefix") && u["job_prefix"].is_string()) candLlm.jobPrefix = u["job_prefix"].get<std::string>();
                }
                if (patch.contains("ui_term_priority") && patch["ui_term_priority"].is_string()) {
                    const std::string p = patch["ui_term_priority"].get<std::string>();
                    if (p != "hancho" && p != "manual" && p != "llm") {
                        return "{\"ok\":false,\"error\":\"ui_term_priority must be 'hancho', 'manual', or 'llm'\"}";
                    }
                    cand.priority = p;
                }
                UiTerms validated, validatedLlm;
                std::string vErr;
                if (!ValidateUiTerms(cand, validated, vErr)) {
                    return nlohmann::json{{"ok", false}, {"error", vErr}}.dump();
                }
                if (!ValidateUiTerms(candLlm, validatedLlm, vErr)) {
                    return nlohmann::json{{"ok", false}, {"error", vErr}}.dump();
                }
                const UiTerms eff = EffectiveUiTerms(validated, validatedLlm);
                cfg["ui_terms"] = {
                    {"task", validated.task}, {"direction", validated.direction},
                    {"card", validated.card}, {"job", validated.job},
                    {"task_prefix", validated.taskPrefix}, {"direction_prefix", validated.directionPrefix},
                    {"card_prefix", validated.cardPrefix}, {"job_prefix", validated.jobPrefix}
                };
                cfg["llm_ui_terms"] = {
                    {"task", validatedLlm.task}, {"direction", validatedLlm.direction},
                    {"card", validatedLlm.card}, {"job", validatedLlm.job},
                    {"task_prefix", validatedLlm.taskPrefix}, {"direction_prefix", validatedLlm.directionPrefix},
                    {"card_prefix", validatedLlm.cardPrefix}, {"job_prefix", validatedLlm.jobPrefix}
                };
                cfg["card_term"] = eff.card;
                cfg["ui_term_priority"] = validated.priority;
                WriteAuditLog("UI_TERMS_SET",
                              "priority=" + validated.priority +
                              " task=" + validated.task +
                              " direction=" + validated.direction +
                              " card=" + validated.card +
                              " job=" + validated.job);
            }
            if (patch.contains("id_prefixes") && patch["id_prefixes"].is_object()) {
                IdPrefixes candId = ParseIdPrefixesFromConfigJson(before);
                const auto& u = patch["id_prefixes"];
                if (u.contains("task") && u["task"].is_string()) candId.task = u["task"].get<std::string>();
                if (u.contains("direction") && u["direction"].is_string()) candId.direction = u["direction"].get<std::string>();
                if (u.contains("card") && u["card"].is_string()) candId.card = u["card"].get<std::string>();
                if (u.contains("job") && u["job"].is_string()) candId.job = u["job"].get<std::string>();
                IdPrefixes validId;
                std::string idErr;
                if (!ValidateIdPrefixes(candId, validId, idErr)) {
                    return nlohmann::json{{"ok", false}, {"error", idErr}}.dump();
                }
                cfg["id_prefixes"] = {
                    {"task", validId.task}, {"direction", validId.direction},
                    {"card", validId.card}, {"job", validId.job}
                };
                WriteAuditLog("ID_PREFIXES_SET",
                              "task=" + validId.task +
                              " direction=" + validId.direction +
                              " card=" + validId.card +
                              " job=" + validId.job);
            }
            if (cfg.contains("resource_locks") && cfg["resource_locks"].is_boolean()) {
                tqm_.SetResourceLocksEnabled(cfg["resource_locks"].get<bool>());
            }
            if (cfg.contains("resource_resolve_links") && cfg["resource_resolve_links"].is_boolean()) {
                tqm_.SetResourceResolveLinks(cfg["resource_resolve_links"].get<bool>());
            }
            if (cfg.contains("llm_max_events") && cfg["llm_max_events"].is_number()) {
                SetLlmMaxEvents(cfg["llm_max_events"].get<int64_t>());
            }
            if (cfg.contains("process_metrics_interval_ms") &&
                cfg["process_metrics_interval_ms"].is_number_integer()) {
                pm_.SetMetricsIntervalMs(static_cast<int>(cfg["process_metrics_interval_ms"].get<int64_t>()));
            }
            if (cfg.contains("restore_usage_graph") && cfg["restore_usage_graph"].is_boolean()) {
                SetUsageHistoryPersistence(cfg["restore_usage_graph"].get<bool>());
            }
            if (cfg.contains("usage_round_time") && cfg["usage_round_time"].is_string()) {
                SetUsageRoundTime(cfg["usage_round_time"].get<std::string>());
            }
            // Restart a listener only when its block actually changed. A caller that
            // sends the whole config back (dashboard settings save, CLI) used to
            // restart the terminal server and Chat on every unrelated change, and the
            // GUI blocked on the restart chain while closing its Settings dialog.
            auto blockOf = [](const nlohmann::json& j, const char* key) {
                return j.is_object() && j.contains(key) ? j[key] : nlohmann::json();
            };
            auto blockChanged = [&](const char* key) {
                return patch.contains(key) && blockOf(before, key) != blockOf(cfg, key);
            };
            const bool webuiChanged = blockChanged("webui");
            const bool chatChanged = blockChanged("chat");
            WriteFileAtomicWide(configPath, cfg.dump(2));
            ConfigJsonCache().Invalidate(configPath);
            if (webuiChanged) ScheduleWebUiRestart();
            if (chatChanged) ScheduleIpmsgRestart();
            const UiTerms curTerms = ParseUiTermsFromConfigJson(cfg);
            const UiTerms curLlmTerms = ParseLlmUiTermsFromConfigJson(cfg);
            const UiTerms effTerms = EffectiveUiTerms(curTerms, curLlmTerms);
            cfg["ui_terms"] = {
                {"task", curTerms.task}, {"direction", curTerms.direction},
                {"card", curTerms.card}, {"job", curTerms.job},
                {"task_prefix", curTerms.taskPrefix}, {"direction_prefix", curTerms.directionPrefix},
                {"card_prefix", curTerms.cardPrefix}, {"job_prefix", curTerms.jobPrefix}
            };
            cfg["llm_ui_terms"] = {
                {"task", curLlmTerms.task}, {"direction", curLlmTerms.direction},
                {"card", curLlmTerms.card}, {"job", curLlmTerms.job},
                {"task_prefix", curLlmTerms.taskPrefix}, {"direction_prefix", curLlmTerms.directionPrefix},
                {"card_prefix", curLlmTerms.cardPrefix}, {"job_prefix", curLlmTerms.jobPrefix}
            };
            const IdPrefixes curIdPrefs = ParseIdPrefixesFromConfigJson(cfg);
            cfg["id_prefixes"] = {
                {"task", curIdPrefs.task}, {"direction", curIdPrefs.direction},
                {"card", curIdPrefs.card}, {"job", curIdPrefs.job}
            };
            cfg["card_term"] = effTerms.card;
            cfg["ui_term_priority"] = curTerms.priority;
            nlohmann::json out;
            out["ok"] = true;
            out["config"] = cfg;
            return out.dump();
        }
        return "{\"ok\":false,\"error\":\"Unknown config action: " + JsonEscape(action) + "\"}";
    }
    else if (action.rfind("routine_", 0) == 0) {
        using json = nlohmann::json;
        json req = json::parse(reqJson, nullptr, false);
        if (req.is_discarded() || !req.is_object()) {
            return "{\"ok\":false,\"error\":\"invalid JSON request\"}";
        }
        if (!routineManager_) {
            return "{\"ok\":false,\"error\":\"routines are not available\"}";
        }
        const std::string name = req.value("name", std::string());
        std::string cwd = req.value("cwd", std::string());
        if (cwd.empty()) cwd = WideToUtf8(GetCurrentDirectoryWide());

        json resp;
        std::string err;
        if (action == "routine_list") {
            resp = json::parse(routineManager_->List(cwd), nullptr, false);
        } else if (action == "routine_show") {
            if (name.empty()) return "{\"ok\":false,\"error\":\"name is required\"}";
            resp = json::parse(routineManager_->Show(name, cwd), nullptr, false);
            if (!resp.is_discarded() && resp.value("ok", false) && resp.contains("lastRun") &&
                resp["lastRun"].is_object()) {
                json last = resp["lastRun"];
                RefreshRoutineRun(*routineManager_, triageManager_.get(), btm_, tqm_, name, cwd, last);
                if (last.value("state", std::string()) != "lost" && last != resp["lastRun"]) {
                    resp["lastRun"] = last;
                    if (resp.contains("runs") && resp["runs"].is_array() && !resp["runs"].empty()) {
                        resp["runs"].back() = last;
                    }
                }
            }
            if (!resp.is_discarded() && resp.value("ok", false) && resp.contains("lastRun") &&
                resp["lastRun"].is_object()) {
                const std::string runId = resp["lastRun"].value("runId", std::string());
                resp["nodes"] = runId.empty() ? json::array() : RoutineNodeResults(btm_, tqm_, runId);
                AddRoutineNodeDiff(resp, btm_, tqm_, resp.value("runs", json::array()), resp["nodes"]);
            }
        } else if (action == "routine_check") {
            if (name.empty()) return "{\"ok\":false,\"error\":\"name is required\"}";
            resp = json::parse(routineManager_->Check(name, cwd), nullptr, false);
        } else if (action == "routine_save") {
            if (name.empty()) return "{\"ok\":false,\"error\":\"name is required\"}";
            std::string btText;
            if (req.contains("bt") && !req["bt"].is_null()) {
                if (req["bt"].is_string()) btText = req["bt"].get<std::string>();
                else btText = req["bt"].dump();
            } else if (req.contains("file") && req["file"].is_string()) {
                const std::wstring absPath = ResolveAbsolutePathWide(Utf8ToWide(req["file"].get<std::string>()));
                std::ifstream ifs(absPath, std::ios::binary);
                if (!ifs) return "{\"ok\":false,\"error\":\"cannot read BT file\"}";
                std::ostringstream ss;
                ss << ifs.rdbuf();
                btText = ss.str();
            } else {
                return "{\"ok\":false,\"error\":\"routine_save requires 'bt' or 'file'\"}";
            }
            std::vector<std::string> inputs;
            if (req.contains("inputs") && req["inputs"].is_array()) {
                for (const auto& item : req["inputs"]) {
                    if (item.is_string()) inputs.push_back(item.get<std::string>());
                }
            }
            const std::string by = req.value("by", std::string("hancho-cli"));
            bool fromMcp = false;
            if (req.contains("origin") && req["origin"].is_object()) {
                const std::string client = req["origin"].value("client", std::string());
                fromMcp = !client.empty() && client.find("hancho-cli") == std::string::npos;
            }
            if (fromMcp) {
                json meta = {{"request", "routine_save via MCP"},
                             {"rationale", req.value("reason", std::string())},
                             {"by", by}};
                resp = json::parse(routineManager_->SaveProposal(
                    name, btText, inputs,
                    req.value("summary", std::string()),
                    req.value("notes", std::string()),
                    req.value("scope", std::string("project")),
                    cwd, by,
                    req.value("reason", std::string()), meta), nullptr, false);
            } else {
                resp = json::parse(routineManager_->Save(
                    name, btText, inputs,
                    req.value("summary", std::string()),
                    req.value("notes", std::string()),
                    req.value("scope", std::string("project")),
                    cwd, by,
                    req.value("reason", std::string())), nullptr, false);
            }
        } else if (action == "routine_save_from_bt") {
            if (name.empty()) return "{\"ok\":false,\"error\":\"name is required\"}";
            resp = json::parse(routineManager_->SaveFromBt(
                name, req.value("btId", req.value("fromBt", std::string())),
                req.value("scope", std::string("project")), cwd,
                req.value("by", std::string("hancho-cli")),
                req.value("proposed", false),
                req.value("reason", std::string())), nullptr, false);
        } else if (action == "routine_ask") {
            const std::string requestText = req.value("request", req.value("text", std::string()));
            if (requestText.empty()) return "{\"ok\":false,\"error\":\"request text is required\"}";
            const int timeoutMs = static_cast<int>(JsonGetInt(reqJson, "timeout_ms", 600000));
            resp = json::parse(HandleRoutineAsk(*routineManager_, btm_, &tqm_, requestText,
                                                name, cwd,
                                                req.value("scope", std::string("project")),
                                                req.value("by", std::string("chat")), timeoutMs),
                               nullptr, false);
        } else if (action == "routine_approve") {
            if (name.empty()) return "{\"ok\":false,\"error\":\"name is required\"}";
            resp = json::parse(routineManager_->Approve(
                name, cwd, req.value("userSaid", std::string()),
                req.value("by", std::string("user")),
                req.value("via", std::string("chat"))), nullptr, false);
        } else if (action == "routine_reject") {
            if (name.empty()) return "{\"ok\":false,\"error\":\"name is required\"}";
            resp = json::parse(routineManager_->Reject(
                name, cwd, req.value("reason", std::string()),
                req.value("by", std::string("user"))), nullptr, false);
        } else if (action == "routine_run") {
            const std::string taskId = JsonGetString(reqJson, "task", "");
            const std::string originRaw = ExtractRawJsonValue(reqJson, "origin");
            const std::string originJson =
                (req.contains("origin") && req["origin"].is_object()) ? req["origin"].dump() : "";
            const bool wait = req.value("wait", false);
            const int timeoutMs = static_cast<int>(JsonGetInt(reqJson, "timeout_ms", 60000));
            resp = json::parse(HandleRoutineRun(*routineManager_, btm_, tqm_, triageManager_.get(),
                                                name, cwd, taskId, originRaw, originJson,
                                                wait, timeoutMs), nullptr, false);
        } else if (action == "routine_schedule_list") {
            resp = routineScheduler_->List();
        } else if (action == "routine_schedule_set") {
            resp = routineScheduler_->Set(req, cwd);
        } else if (action == "routine_schedule_remove") {
            if (name.empty()) return "{\"ok\":false,\"error\":\"name is required\"}";
            resp = routineScheduler_->Remove(name, cwd);
        } else if (action == "routine_delete") {
            if (name.empty()) return "{\"ok\":false,\"error\":\"name is required\"}";
            resp = json::parse(routineManager_->Remove(name, cwd), nullptr, false);
            if (resp.is_object() && resp.value("ok", false)) {
                resp["scheduleRemoved"] = routineScheduler_->Remove(name, cwd).value("ok", false);
                WriteAuditLog("ROUTINE_DELETE", "name=" + name + " movedTo=" + resp["movedTo"].dump());
            }
        } else if (action == "routine_history") {
            if (!RoutineManager::ValidName(name)) return "{\"ok\":false,\"error\":\"invalid routine name\"}";
            resp = RoutineHistory(*routineManager_, triageManager_.get(), btm_, tqm_, name, cwd);
        } else if (action == "routine_run_log") {
            if (!RoutineManager::ValidName(name)) return "{\"ok\":false,\"error\":\"invalid routine name\"}";
            const int64_t lines = JsonGetInt(reqJson, "lines", 200);
            resp = RoutineRunLog(btm_, tqm_, name, req.value("runId", std::string()),
                                 static_cast<size_t>((std::max)(int64_t{1}, (std::min)(lines, int64_t{2000}))));
        } else {
            return "{\"ok\":false,\"error\":\"Unknown routine IPC action: " + JsonEscape(action) + "\"}";
        }

        HWND hwnd = notifyHwnd_.load();
        if (hwnd) PostMessageW(hwnd, WM_PC_IPC_EVENT, 0, 0);
        // Job logs can hold bytes that are not valid UTF-8; replace them instead of throwing.
        return resp.is_discarded() ? "{\"ok\":false,\"error\":\"invalid routine response\"}"
                                   : resp.dump(-1, ' ', false, json::error_handler_t::replace);
    }
    return "{\"ok\":false,\"error\":\"Unknown IPC action: " + JsonEscape(action) + "\"}";
}

} // namespace pc
#endif // !HANCHO_TEST_VIRTUAL_CHANGES_ONLY
