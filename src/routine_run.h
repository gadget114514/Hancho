#pragma once

#include <cstddef>
#include <string>

#include "nlohmann/json.hpp"

namespace pc {

class BtManager;
class RoutineManager;
class TaskQueueManager;
class TriageManager;

// One run of a routine that is ready to start.
struct RoutineRunPlan {
    std::string name;
    std::string runId;
    std::string taskqueue;
    bool wasStale = false;
    nlohmann::json inputDiff = nlohmann::json::object();
    nlohmann::json btDef = nlohmann::json::object();
};

// Reads the approved definition and chooses the run id. Starts and records nothing.
// On failure outError is the JSON response for the caller.
bool PrepareRoutineRun(const RoutineManager& routines, const std::string& name, const std::string& cwd,
                       RoutineRunPlan& outPlan, std::string& outError);

// Starts the tree of a prepared run in an existing task and adds the run to the history.
// On failure nothing is recorded and outError is the JSON response for the caller.
bool StartRoutineRun(const RoutineManager& routines, BtManager& btm, TaskQueueManager& tqm,
                     const RoutineRunPlan& plan, const std::string& taskId,
                     const std::string& originJson, const std::string& trigger,
                     nlohmann::json& outStart, std::string& outError);

// Captures the final state of a routine run: advances the snapshot on success and opens a
// `routine_stale_failure` triage card on failure when the routine was stale at start.
void FinalizeRoutineRun(RoutineManager& routines, TriageManager* triage, BtManager* btm,
                        TaskQueueManager& tqm, const std::string& name, const std::string& cwd,
                        const std::string& runId, const std::string& state,
                        bool wasStale, const nlohmann::json& diff);

// Prepares, starts and, with `wait`, finalizes a run. Shared by the routine_run IPC action, the
// scheduler and triage's routine_stale_failure retry handler.
std::string HandleRoutineRun(RoutineManager& routines, BtManager* btm,
                             TaskQueueManager& tqm, TriageManager* triage,
                             const std::string& name, const std::string& cwd,
                             const std::string& taskId, const std::string& originRaw,
                             const std::string& originJson, bool wait, int timeoutMs,
                             const std::string& trigger = std::string());

// Replaces the recorded state of an unfinished run with the live one. A run whose BT no longer
// exists is reported as "lost"; that state is never written, because the BT may only be unloaded.
void RefreshRoutineRun(RoutineManager& routines, TriageManager* triage, BtManager* btm,
                       TaskQueueManager& tqm, const std::string& name, const std::string& cwd,
                       nlohmann::json& run);

// Returns the newest run record with its live BT state and finalizes it when the BT has ended.
nlohmann::json RefreshRoutineLastRun(RoutineManager& routines, TriageManager* triage, BtManager* btm,
                                     TaskQueueManager& tqm, const std::string& name,
                                     const std::string& cwd);

nlohmann::json RoutineNodeResults(BtManager* btm, TaskQueueManager& tqm, const std::string& runId);

// 093-3: compare a run's node results with the previous run and report newly failed / fixed nodes.
void AddRoutineNodeDiff(nlohmann::json& resp, BtManager* btm, TaskQueueManager& tqm,
                        const nlohmann::json& runs, const nlohmann::json& nodes);

// Run history, newest first, with live states and what started each run.
nlohmann::json RoutineHistory(RoutineManager& routines, TriageManager* triage, BtManager* btm,
                              TaskQueueManager& tqm, const std::string& name,
                              const std::string& cwd);

// The steps of one run with the end of each job's log.
nlohmann::json RoutineRunLog(BtManager* btm, TaskQueueManager& tqm, const std::string& name,
                             std::string runId, size_t maxLines);

} // namespace pc
