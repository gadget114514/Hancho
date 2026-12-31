#include "routine_run.h"

#include "bt_manager.h"
#include "common.h"
#include "routine.h"
#include "taskqueue.h"
#include "triage.h"
#include "triage_manager.h"

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace pc {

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

nlohmann::json RoutineNodeResults(BtManager* btm, TaskQueueManager& tqm, const std::string& runId) {
    using json = nlohmann::json;
    json rows = json::array();
    if (!btm) return rows;
    json tree = json::parse(btm->Get(runId, false), nullptr, false);
    if (tree.is_discarded() || !tree.value("ok", false) || !tree.contains("tree")) return rows;
    CollectRoutineNodes(tree["tree"], "", tqm, rows);
    return rows;
}

void AddRoutineNodeDiff(nlohmann::json& resp, BtManager* btm, TaskQueueManager& tqm,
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

void FinalizeRoutineRun(RoutineManager& routines, TriageManager* triage, BtManager* btm,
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

void RefreshRoutineRun(RoutineManager& routines, TriageManager* triage, BtManager* btm,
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

nlohmann::json RefreshRoutineLastRun(RoutineManager& routines, TriageManager* triage, BtManager* btm,
                                     TaskQueueManager& tqm, const std::string& name,
                                     const std::string& cwd) {
    const nlohmann::json runs = RoutineManager::ReadRuns(name);
    if (runs.empty() || !runs.back().is_object()) return nlohmann::json();
    nlohmann::json last = runs.back();
    RefreshRoutineRun(routines, triage, btm, tqm, name, cwd, last);
    return last;
}

nlohmann::json RoutineHistory(RoutineManager& routines, TriageManager* triage, BtManager* btm,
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

nlohmann::json RoutineRunLog(BtManager* btm, TaskQueueManager& tqm, const std::string& name,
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

bool PrepareRoutineRun(const RoutineManager& routines, const std::string& name, const std::string& cwd,
                       RoutineRunPlan& outPlan, std::string& outError) {
    using json = nlohmann::json;
    json resp = json::parse(routines.PrepareRun(name, cwd), nullptr, false);
    if (resp.is_discarded() || !resp.value("ok", false)) {
        outError = resp.is_discarded() ? "{\"ok\":false,\"error\":\"invalid routine response\"}" : resp.dump();
        return false;
    }
    outPlan = RoutineRunPlan();
    outPlan.name = name;
    outPlan.runId = resp["runId"].get<std::string>();
    outPlan.taskqueue = resp["taskqueue"].get<std::string>();
    outPlan.wasStale = resp.value("state", std::string()) == "stale";
    for (const char* key : {"state", "added", "removed", "changed", "absorbed"}) {
        if (resp.contains(key)) outPlan.inputDiff[key] = resp[key];
    }
    json btDef = json::parse(resp["bt"].get<std::string>(), nullptr, false);
    if (btDef.is_object()) outPlan.btDef = std::move(btDef);
    return true;
}

bool StartRoutineRun(const RoutineManager& routines, BtManager& btm, TaskQueueManager& tqm,
                     const RoutineRunPlan& plan, const std::string& taskId,
                     const std::string& originJson, const std::string& trigger,
                     nlohmann::json& outStart, std::string& outError) {
    using json = nlohmann::json;
    json btDef = plan.btDef;
    btDef["taskId"] = taskId;
    if (!originJson.empty()) tqm.SetBtOrigin(plan.runId, originJson);
    outStart = json::parse(btm.Start(btDef.dump(), false), nullptr, false);
    if (outStart.is_discarded() || !outStart.value("ok", false)) {
        outError = outStart.is_discarded() ? "{\"ok\":false,\"error\":\"BT start failed\"}" : outStart.dump();
        return false;
    }
    json runRecord;
    runRecord["runId"] = plan.runId;
    runRecord["taskId"] = taskId;
    runRecord["name"] = plan.name;
    runRecord["state"] = "running";
    runRecord["startedAt"] = GetCurrentTimestampStr();
    runRecord["finishedAt"] = "";
    runRecord["taskqueue"] = plan.taskqueue;
    runRecord["staleAtStart"] = plan.wasStale;
    runRecord["inputDiff"] = plan.inputDiff;
    if (!trigger.empty()) runRecord["trigger"] = trigger;
    std::string err;
    routines.AppendRun(plan.name, runRecord, err);
    return true;
}

std::string HandleRoutineRun(RoutineManager& routines, BtManager* btm,
                             TaskQueueManager& tqm, TriageManager* triage,
                             const std::string& name, const std::string& cwd,
                             const std::string& taskIdIn, const std::string& originRaw,
                             const std::string& originJson, bool wait, int timeoutMs,
                             const std::string& trigger) {
    using json = nlohmann::json;
    if (name.empty()) return "{\"ok\":false,\"error\":\"name is required\"}";
    if (!btm) return "{\"ok\":false,\"error\":\"behavior trees are not available\"}";
    RoutineRunPlan plan;
    std::string failure;
    if (!PrepareRoutineRun(routines, name, cwd, plan, failure)) return failure;
    std::string err;
    std::string taskId = taskIdIn;
    bool createdTask = false;
    if (!taskId.empty()) {
        if (!tqm.ValidateTaskActive(taskId, err)) {
            return "{\"ok\":false,\"error\":\"" + JsonEscape(err) + "\"}";
        }
    } else {
        const json created = json::parse(tqm.TaskCreate("Routine: " + name,
                            plan.btDef.value("summary", std::string()), "",
                            originRaw, err), nullptr, false);
        if (created.is_discarded() || !created.value("ok", false) ||
            created.value("id", std::string()).empty()) {
            return "{\"ok\":false,\"error\":\"failed to create task for routine run: " +
                   JsonEscape(err.empty() ? "unknown error" : err) + "\"}";
        }
        taskId = created.value("id", "");
        createdTask = true;
    }
    json start;
    if (!StartRoutineRun(routines, *btm, tqm, plan, taskId, originJson, trigger, start, failure)) {
        if (createdTask) {
            std::string closeErr;
            tqm.TaskClose(taskId, "failed", "routine BT start failed", closeErr);
        }
        return failure;
    }

    json out;
    out["ok"] = true;
    out["name"] = name;
    out["runId"] = plan.runId;
    out["taskId"] = taskId;
    out["taskqueue"] = plan.taskqueue;
    out["state"] = "running";
    out["waited"] = false;
    out["inputsState"] = plan.wasStale ? "stale" : "ok";
    out["inputDiff"] = plan.inputDiff;

    if (wait) {
        json waited = json::parse(btm->Wait(plan.runId, 0, timeoutMs, false), nullptr, false);
        const bool timedOut = waited.value("timedOut", false);
        const std::string finalState = waited.value("state", "running");
        out["waited"] = true;
        out["timedOut"] = timedOut;
        out["state"] = finalState;
        if (!timedOut) {
            FinalizeRoutineRun(routines, triage, btm, tqm, name, cwd, plan.runId, finalState,
                               plan.wasStale, plan.inputDiff);
        }
        out["nodes"] = RoutineNodeResults(btm, tqm, plan.runId);
        AddRoutineNodeDiff(out, btm, tqm, RoutineManager::ReadRuns(name), out["nodes"]);
        out["bt"] = std::move(waited);
    } else {
        out["bt"] = std::move(start);
    }
    return out.dump();
}

} // namespace pc
