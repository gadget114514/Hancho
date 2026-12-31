#pragma once

#include "nlohmann/json.hpp"
#include "bt_state.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <map>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pc {

enum class TaskDisplayRowKind {
    TaskHeading,
    DirectionHeading,
    Job,
    MoreJobs,
    LoadMoreFinished
};

struct TaskDisplayRow {
    TaskDisplayRowKind kind = TaskDisplayRowKind::Job;
    std::string taskId;
    std::string directionId;
    std::string directionKind;
    std::string directionTitle;
    std::string directionState;
    std::string directionResult;   // final result when the direction is closed
    std::string directionWaitingReason;  // why a held card waits (its state is "waiting"); empty otherwise
    std::string jobId;
    int indent = 0;
    bool expanded = false;
    bool isSuperseded = false;
    bool hasTaskRecord = false;
    std::string taskTitle;
    std::string taskState;
    std::string resultsCompact;
    int jobCount = 0;
    int hiddenJobCount = 0;
    int hiddenFinishedCount = 0;
    std::string supersedes;
    std::string supersededBy;
    bool isCard = false;
    std::string cardNumber;
    std::vector<std::string> waitingFor;
    nlohmann::json jobJson;
    std::string startTime;
    std::string endTime;
    std::string runningDetail;
    bool hasTimeLeft = false;
    bool hasTimeBudget = false;
    int64_t remainingSec = 0;
    int64_t elapsedSec = 0;
};

struct TaskViewCounts {
    int totalTasks = 0;
    int runningTasks = 0;
    int waitingTasks = 0;
    int succeededTasks = 0;
    int failedTasks = 0;
    int cancelledTasks = 0;
    int closedTasks = 0;

    int totalJobs = 0;
    int runningJobs = 0;
    int waitingJobs = 0;
    int succeededJobs = 0;
    int failedJobs = 0;
    int cancelledJobs = 0;
};

inline bool IsVirtualTaskRowId(const std::string& id) {
    return id.rfind("direction:", 0) == 0 || id.rfind("group:", 0) == 0 || id.rfind("btplan:", 0) == 0;
}

inline std::string ShortJobRef(const std::string& jobId) {
    if (jobId.empty()) return "";
    std::string tail = jobId;
    if (tail.rfind("job_", 0) == 0 || tail.rfind("job-", 0) == 0) {
        tail = tail.substr(4);
    }
    bool allDigits = !tail.empty();
    for (unsigned char c : tail) {
        if (!std::isdigit(c)) {
            allDigits = false;
            break;
        }
    }
    if (allDigits) return "#" + tail;
    return jobId;
}

inline std::string JobStateSymbol(const std::string& state) {
    if (state == "succeeded") return "\xE2\x9C\x93"; // ✓
    if (state == "failed" || state == "blocked") return "\xE2\x9C\x97"; // ✗
    if (state == "running" || IsWaitDecisionState(state) || state == "paused") return "\xE2\x96\xB6"; // ▶
    if (state == "cancelled" || state == "closed" || state == "takenOver") return "\xE2\x88\x92"; // −
    return "\xC2\xB7"; // · (pending, waiting, planned, etc.)
}

// A closed or explicitly forced direction's final state decides how it reads in the compact
// result column. A card the supervisor did itself has no job states, so without this it would
// look blank/closed even though the card is done.
inline std::string DirectionCompactState(const std::string& state, const nlohmann::json& record) {
    if (record.is_object() && record.contains("forcedState") && record["forcedState"].is_object()) {
        const auto& forced = record["forcedState"];
        const std::string forcedState = forced.value("state", state);
        if (forcedState != "closed") return forcedState;
        const std::string result = record.value("result", forced.value("result", std::string()));
        if (result == "succeeded") return "succeeded";
        if (result == "failed") return "failed";
        return "cancelled";
    }
    if (state == "closed" && record.is_object()) {
        const std::string result = record.value("result", std::string());
        if (result == "succeeded") return "succeeded";
        if (result == "failed") return "failed";
        return "cancelled";
    }
    return state;
}

// Orders the rows under a direction for display. Dependencies read top-down: a step that runs
// later is above the step it depends on / replaces, and provisional planned steps (which run
// after the jobs already shown) sit at the top, last step first.
inline std::vector<const nlohmann::json*> DirectionChildrenForDisplayPtr(
    const std::vector<const nlohmann::json*>& jobs) {
    std::vector<const nlohmann::json*> planned;
    std::vector<const nlohmann::json*> real;
    planned.reserve(jobs.size());
    real.reserve(jobs.size());
    for (const auto* jp : jobs) {
        const auto& j = *jp;
        const std::string id = j.value("id", std::string());
        const std::string state = j.value("state", std::string());
        if (id.rfind("btplan:", 0) == 0 || (j.value("virtual", false) && state == "planned")) {
            planned.push_back(jp);
        } else {
            real.push_back(jp);
        }
    }
    std::unordered_map<std::string, size_t> index;
    for (size_t i = 0; i < real.size(); ++i) index[real[i]->value("id", std::string())] = i;
    std::vector<std::vector<size_t>> edges(real.size());
    auto addEdge = [&](size_t from, const std::string& depId) {
        auto it = index.find(depId);
        if (it != index.end() && it->second != from) edges[from].push_back(it->second);
    };
    for (size_t i = 0; i < real.size(); ++i) {
        const auto& job = *real[i];
        if (job.contains("depends_on") && job["depends_on"].is_array()) {
            for (const auto& dep : job["depends_on"]) {
                if (dep.is_object()) addEdge(i, dep.value("id", std::string()));
                else if (dep.is_string()) addEdge(i, dep.get<std::string>());
            }
        }
        // A superseding job runs after the job it replaces.
        const std::string supersedes = job.value("supersedes", std::string());
        if (!supersedes.empty()) addEdge(i, supersedes);
    }
    // Kahn on the "runs after" edges: output jobs nobody waits on first (the latest step),
    // then their dependencies. Later created_at breaks ties between parallel branches.
    std::vector<int> indegree(real.size(), 0);
    for (const auto& out : edges)
        for (size_t dep : out) ++indegree[dep];
    std::vector<bool> done(real.size(), false);
    std::vector<size_t> order;
    order.reserve(real.size());
    std::vector<std::string> createdAt(real.size());
    for (size_t i = 0; i < real.size(); ++i) createdAt[i] = real[i]->value("created_at", std::string());
    auto cmp = [&](size_t a, size_t b) {
        if (createdAt[a] != createdAt[b]) return createdAt[a] < createdAt[b];
        return a < b;
    };
    std::priority_queue<size_t, std::vector<size_t>, decltype(cmp)> ready(cmp);
    for (size_t i = 0; i < real.size(); ++i) {
        if (indegree[i] == 0) ready.push(i);
    }
    while (order.size() < real.size()) {
        if (ready.empty()) {
            size_t pick = static_cast<size_t>(-1);
            for (size_t i = 0; i < real.size(); ++i) {
                if (!done[i]) { pick = i; break; }
            }
            if (pick == static_cast<size_t>(-1)) break;
            ready.push(pick);
        }
        const size_t pick = ready.top();
        ready.pop();
        if (done[pick]) continue;
        done[pick] = true;
        order.push_back(pick);
        for (size_t dep : edges[pick]) {
            if (!done[dep] && indegree[dep] > 0) {
                --indegree[dep];
                if (indegree[dep] == 0) ready.push(dep);
            }
        }
    }
    std::vector<const nlohmann::json*> out;
    out.reserve(planned.size() + real.size());
    for (auto it = planned.rbegin(); it != planned.rend(); ++it) out.push_back(*it);
    for (size_t i : order) out.push_back(real[i]);
    return out;
}

inline std::vector<nlohmann::json> DirectionChildrenForDisplay(const std::vector<nlohmann::json>& jobs) {
    std::vector<const nlohmann::json*> ptrs;
    ptrs.reserve(jobs.size());
    for (const auto& j : jobs) ptrs.push_back(&j);
    const std::vector<const nlohmann::json*> ordered = DirectionChildrenForDisplayPtr(ptrs);
    std::vector<nlohmann::json> out;
    out.reserve(ordered.size());
    for (const auto* p : ordered) out.push_back(*p);
    return out;
}

// Formats chronological job states as a compact result string:
// e.g. "✗✗✓" when <= maxRawLen, or "✗×6 ✓" when longer.
inline std::string FormatTaskResultsCompact(const std::vector<std::string>& jobStates, size_t maxRawLen = 8) {
    if (jobStates.empty()) return "";
    if (jobStates.size() <= maxRawLen) {
        std::string out;
        for (const auto& s : jobStates) out += JobStateSymbol(s);
        return out;
    }
    std::string out;
    size_t i = 0;
    while (i < jobStates.size()) {
        const std::string sym = JobStateSymbol(jobStates[i]);
        size_t j = i + 1;
        while (j < jobStates.size() && JobStateSymbol(jobStates[j]) == sym) ++j;
        const size_t run = j - i;
        if (!out.empty()) out += ' ';
        out += sym;
        if (run > 1) {
            out += "\xC3\x97" + std::to_string(run); // ×N
        }
        i = j;
    }
    return out;
}

inline bool DefaultTaskExpanded(const std::string& taskState) {
    return taskState == "running" || taskState == "failed" || taskState == "open" ||
           IsWaitDecisionState(taskState) || taskState == "paused";
}

inline bool IsActiveTaskState(const std::string& state) {
    return state == "running" || state == "pending" || state == "waiting" ||
           state == "planned" || (state == "waitingForPermit" || state == "waitingForUser") || IsWaitDecisionState(state) ||
           state == "paused" || state == "idle" || state == "open" || state == "takenOver";
}

inline int64_t ParseTaskTimeEpoch(const std::string& text) {
    if (text.size() < 19) return 0;
    std::string s = text;
    if (s[10] == 'T') s[10] = ' ';
    if (s.size() > 19 && (s.back() == 'Z' || s.back() == 'z')) s.pop_back();
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
#if defined(_MSC_VER)
    if (sscanf_s(s.c_str(), "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) return 0;
#else
    if (std::sscanf(s.c_str(), "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) return 0;
#endif
    std::tm t = {};
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    t.tm_sec = se;
    t.tm_isdst = -1;
    const time_t epoch = std::mktime(&t);
    return epoch == static_cast<time_t>(-1) ? 0 : static_cast<int64_t>(epoch);
}

struct RunningTimeLeft {
    bool hasRunning = false;
    bool hasBudget = false;
    int64_t remainingSec = 0;
    int64_t elapsedSec = 0;
};

// A heading has no attempt of its own: use the shortest remaining time of its running jobs.
inline RunningTimeLeft ComputeRunningTimeLeftPtr(const std::vector<const nlohmann::json*>& jobs) {
    RunningTimeLeft out;
    const int64_t now = static_cast<int64_t>(
        std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
    for (const auto* jp : jobs) {
        const auto& j = *jp;
        if (!j.is_object() || j.value("state", std::string()) != "running") continue;
        std::string startText;
        if (j.contains("attempts") && j["attempts"].is_array() && !j["attempts"].empty()) {
            const auto& last = j["attempts"].back();
            if (last.is_object()) startText = last.value("start", std::string());
        }
        if (startText.empty()) startText = j.value("start_time", j.value("started_at", std::string()));
        const int64_t start = ParseTaskTimeEpoch(startText);
        if (start <= 0) continue;
        const int64_t elapsed = (std::max)(static_cast<int64_t>(0), now - start);
        out.hasRunning = true;
        out.elapsedSec = (std::max)(out.elapsedSec, elapsed);
        const int64_t estimate = static_cast<int64_t>(j.value("estimate_sec", j.value("estimateSec", 0)));
        const int64_t timeout = static_cast<int64_t>(j.value("timeout_sec", j.value("timeoutSec", 0)));
        const int64_t budget = estimate > 0 ? estimate : timeout;
        if (budget <= 0) continue;
        const int64_t remaining = budget - elapsed;
        if (!out.hasBudget || remaining < out.remainingSec) {
            out.hasBudget = true;
            out.remainingSec = remaining;
        }
    }
    return out;
}

inline RunningTimeLeft ComputeRunningTimeLeft(const std::vector<nlohmann::json>& jobs) {
    std::vector<const nlohmann::json*> ptrs;
    ptrs.reserve(jobs.size());
    for (const auto& j : jobs) ptrs.push_back(&j);
    return ComputeRunningTimeLeftPtr(ptrs);
}

inline std::string ComputeImplicitTaskStatePtr(const std::vector<const nlohmann::json*>& jobs) {
    if (jobs.empty()) return "open";
    std::unordered_set<std::string> byIds;
    for (const auto* jp : jobs) {
        const std::string id = jp->value("id", std::string());
        if (!id.empty()) byIds.insert(id);
    }
    bool anyRunning = false;
    bool anyFailed = false;
    bool anyCancelled = false;
    for (const auto* jp : jobs) {
        const auto& j = *jp;
        const std::string supBy = j.value("superseded_by", std::string());
        if (!supBy.empty() && byIds.count(supBy)) continue;
        const std::string st = j.value("state", std::string());
        // Skipped by a dependency condition: it never ran and is not a failure.
        if (st == "closed" && j.contains("skipped_by")) continue;
        if (st == "pending" || st == "waiting" || st == "running" || st == "planned" ||
            (st == "waitingForPermit" || st == "waitingForUser") || IsWaitDecisionState(st) || st == "paused") {
            anyRunning = true;
        } else if (st == "takenOver") {
            std::string res;
            if (j.contains("takeover") && j["takeover"].is_object()) {
                res = j["takeover"].value("result", std::string());
            }
            if (res.empty()) anyRunning = true;
            else if (res == "failed") anyFailed = true;
        } else if (st == "failed" || st == "blocked" || st == "closed") {
            anyFailed = true;
        } else if (st == "cancelled") {
            anyCancelled = true;
        }
    }
    if (anyRunning) return "running";
    if (anyFailed) return "failed";
    if (anyCancelled) return "cancelled";
    return "succeeded";
}

inline std::string ComputeImplicitTaskState(const std::vector<nlohmann::json>& jobs) {
    std::vector<const nlohmann::json*> ptrs;
    ptrs.reserve(jobs.size());
    for (const auto& j : jobs) ptrs.push_back(&j);
    return ComputeImplicitTaskStatePtr(ptrs);
}

inline int TaskStateSortRank(const std::string& state) {
    if (state == "running") return 0;
    if (state == "failed") return 1;
    if (state == "open") return 2;
    if (state == "cancelled") return 3;
    if (state == "succeeded") return 4;
    if (state == "closed") return 5;
    return 6;
}

inline bool CompareCardNumberNatural(const std::string& a, const std::string& b) {
    size_t ia = 0;
    size_t ib = 0;
    while (ia < a.size() && ib < b.size()) {
        const bool da = std::isdigit(static_cast<unsigned char>(a[ia])) != 0;
        const bool db = std::isdigit(static_cast<unsigned char>(b[ib])) != 0;
        if (da && db) {
            size_t za = ia;
            while (za < a.size() && a[za] == '0') ++za;
            size_t ea = za;
            while (ea < a.size() && std::isdigit(static_cast<unsigned char>(a[ea]))) ++ea;

            size_t zb = ib;
            while (zb < b.size() && b[zb] == '0') ++zb;
            size_t eb = zb;
            while (eb < b.size() && std::isdigit(static_cast<unsigned char>(b[eb]))) ++eb;

            const size_t la = ea - za;
            const size_t lb = eb - zb;
            if (la != lb) return la < lb;
            const int cmp = a.compare(za, la, b, zb, lb);
            if (cmp != 0) return cmp < 0;
            if ((ea - ia) != (eb - ib)) return (ea - ia) < (eb - ib);
            ia = ea;
            ib = eb;
        } else {
            if (a[ia] != b[ib]) return static_cast<unsigned char>(a[ia]) < static_cast<unsigned char>(b[ib]);
            ++ia;
            ++ib;
        }
    }
    return a.size() < b.size();
}

inline void InitializeTaskExpandedOverrides(
    std::unordered_map<std::string, bool>& expandedOverrides,
    const std::vector<nlohmann::json>& jobs,
    const std::vector<nlohmann::json>& tasks,
    const std::vector<nlohmann::json>& directions = {}) {
    for (const auto& t : tasks) {
        if (!t.is_object()) continue;
        const std::string id = t.value("id", std::string());
        if (id.empty()) continue;
        if (expandedOverrides.find(id) == expandedOverrides.end()) {
            expandedOverrides[id] = DefaultTaskExpanded(t.value("state", std::string()));
        }
    }
    for (const auto& d : directions) {
        if (!d.is_object()) continue;
        const std::string did = d.value("id", std::string());
        if (did.empty()) continue;
        const std::string key = (did.rfind("direction:", 0) == 0) ? did : ("direction:" + did);
        if (expandedOverrides.find(key) == expandedOverrides.end()) {
            expandedOverrides[key] = DefaultTaskExpanded(d.value("state", std::string()));
        }
    }

    std::unordered_map<std::string, std::string> supersedesMap;
    std::unordered_map<std::string, std::string> explicitTaskMap;
    for (const auto& j : jobs) {
        if (!j.is_object()) continue;
        const std::string jid = j.value("id", std::string());
        const std::string sup = j.value("supersedes", std::string());
        const std::string tid = j.value("task_id", std::string());
        if (!jid.empty() && !sup.empty()) supersedesMap[jid] = sup;
        if (!jid.empty() && !tid.empty()) explicitTaskMap[jid] = tid;
    }

    auto resolveEffTaskId = [&](const nlohmann::json& j) -> std::string {
        const std::string jid = j.value("id", std::string());
        const std::string tid = j.value("task_id", std::string());
        if (!tid.empty()) return tid;
        std::string cur = jid;
        for (int step = 0; step < 256; ++step) {
            auto eit = explicitTaskMap.find(cur);
            if (eit != explicitTaskMap.end()) return eit->second;
            auto sit = supersedesMap.find(cur);
            if (sit == supersedesMap.end() || sit->second.empty() || sit->second == cur) break;
            cur = sit->second;
        }
        if (j.contains("task") && j["task"].is_object()) {
            const std::string embeddedTid = j["task"].value("id", std::string());
            if (!embeddedTid.empty() && !IsVirtualTaskRowId(jid)) {
                if (cur == jid) return embeddedTid;
            }
        }
        const std::string dirId = j.value("direction_id", std::string());
        if (!dirId.empty() && cur == jid) return dirId;
        if (jid.rfind("direction:", 0) == 0 && cur == jid) return jid.substr(10);
        return cur;
    };

    std::unordered_map<std::string, std::vector<nlohmann::json>> implicitTaskJobs;
    std::unordered_map<std::string, std::string> implicitTaskState;
    std::unordered_map<std::string, std::vector<nlohmann::json>> implicitDirJobs;
    std::unordered_map<std::string, std::string> implicitDirState;

    for (const auto& j : jobs) {
        if (!j.is_object()) continue;
        const std::string jid = j.value("id", std::string());

        // Direction
        std::string did = j.value("direction_id", std::string());
        if (did.empty()) {
            if (jid.rfind("direction:", 0) == 0) did = jid.substr(10);
            else if (jid.rfind("group:", 0) == 0) did = jid;
            else did = "job:" + jid;
        }
        if (!did.empty()) {
            const std::string dirKey = (did.rfind("direction:", 0) == 0) ? did : ("direction:" + did);
            if (expandedOverrides.find(dirKey) == expandedOverrides.end()) {
                implicitDirJobs[dirKey].push_back(j);
                const std::string st = j.value("state", std::string());
                if (st == "running" || st == "failed" || IsWaitDecisionState(st) || st == "paused" || implicitDirState[dirKey].empty()) {
                    implicitDirState[dirKey] = st;
                }
            }
        }

        // Task
        const std::string effTid = resolveEffTaskId(j);
        if (!effTid.empty() && expandedOverrides.find(effTid) == expandedOverrides.end()) {
            implicitTaskJobs[effTid].push_back(j);
            std::string st;
            if (j.contains("task") && j["task"].is_object()) {
                st = j["task"].value("state", std::string());
            }
            if (st.empty()) st = j.value("state", std::string());
            if (st == "running" || st == "failed" || IsWaitDecisionState(st) || st == "paused" || implicitTaskState[effTid].empty()) {
                implicitTaskState[effTid] = st;
            }
        }
    }

    for (const auto& kv : implicitDirJobs) {
        if (expandedOverrides.find(kv.first) == expandedOverrides.end()) {
            std::string st = implicitDirState[kv.first];
            if (st.empty()) st = ComputeImplicitTaskState(kv.second);
            expandedOverrides[kv.first] = DefaultTaskExpanded(st);
        }
    }
    for (const auto& kv : implicitTaskJobs) {
        if (expandedOverrides.find(kv.first) == expandedOverrides.end()) {
            std::string st = implicitTaskState[kv.first];
            if (st.empty()) st = ComputeImplicitTaskState(kv.second);
            expandedOverrides[kv.first] = DefaultTaskExpanded(st);
        }
    }
}

inline std::vector<TaskDisplayRow> BuildTaskDisplayRows(
    const std::vector<nlohmann::json>& jobs,
    const std::vector<nlohmann::json>& tasks,
    bool taskViewMode,
    const std::unordered_map<std::string, bool>& expandedOverrides,
    const std::unordered_set<std::string>& showAllJobsTasks,
    TaskViewCounts& outCounts,
    size_t maxVisibleJobsPerTask = 8,
    const std::vector<nlohmann::json>& directions = {}) {
    outCounts = TaskViewCounts{};
    const nlohmann::json nullJson;

    // Index explicit task records from task_list.
    struct TaskMeta {
        std::string id;
        std::string title;
        std::string state;
        std::string sortTs;
        bool hasRecord = false;
        const nlohmann::json* taskRecord = nullptr;
        std::vector<const nlohmann::json*> jobs;
        std::vector<const nlohmann::json*> directions;
    };
    std::unordered_map<std::string, TaskMeta> taskMap;
    std::vector<std::string> taskOrder;

    auto ensureTask = [&](const std::string& id) -> TaskMeta& {
        auto it = taskMap.find(id);
        if (it == taskMap.end()) {
            TaskMeta m;
            m.id = id;
            auto inserted = taskMap.emplace(id, std::move(m));
            taskOrder.push_back(id);
            return inserted.first->second;
        }
        return it->second;
    };

    for (const auto& t : tasks) {
        if (!t.is_object()) continue;
        const std::string id = t.value("id", std::string());
        if (id.empty()) continue;
        TaskMeta& m = ensureTask(id);
        m.hasRecord = true;
        m.taskRecord = &t;
        m.title = t.value("title", std::string());
        m.state = t.value("state", std::string());
        m.sortTs = t.value("updatedAt", t.value("createdAt", std::string()));
    }

    // Build supersedes -> root lookup for implicit lineage grouping.
    std::unordered_map<std::string, std::string> supersedesMap;
    std::unordered_map<std::string, std::string> explicitTaskMap;
    for (const auto& j : jobs) {
        if (!j.is_object()) continue;
        const std::string jid = j.value("id", std::string());
        const std::string sup = j.value("supersedes", std::string());
        const std::string tid = j.value("task_id", std::string());
        if (!jid.empty() && !sup.empty()) supersedesMap[jid] = sup;
        if (!jid.empty() && !tid.empty()) explicitTaskMap[jid] = tid;
    }
    auto resolveEffectiveTaskId = [&](const nlohmann::json& j) -> std::string {
        const std::string jid = j.value("id", std::string());
        const std::string tid = j.value("task_id", std::string());
        if (!tid.empty()) return tid;
        std::string cur = jid;
        for (int step = 0; step < 256; ++step) {
            auto eit = explicitTaskMap.find(cur);
            if (eit != explicitTaskMap.end()) return eit->second;
            auto sit = supersedesMap.find(cur);
            if (sit == supersedesMap.end() || sit->second.empty() || sit->second == cur) break;
            cur = sit->second;
        }
        if (j.contains("task") && j["task"].is_object()) {
            const std::string embeddedTid = j["task"].value("id", std::string());
            if (!embeddedTid.empty() && !IsVirtualTaskRowId(jid)) {
                // Only use embedded task id if there was no earlier supersedes root found.
                if (cur == jid) return embeddedTid;
            }
        }
        const std::string dirId = j.value("direction_id", std::string());
        if (!dirId.empty() && cur == jid) return dirId;
        if (jid.rfind("direction:", 0) == 0 && cur == jid) return jid.substr(10);
        return cur;
    };

    // Assign jobs to tasks and compute job-level counts.
    for (const auto& j : jobs) {
        if (!j.is_object()) continue;
        const std::string jid = j.value("id", std::string());
        const bool isVirtual = IsVirtualTaskRowId(jid);
        if (!isVirtual) {
            ++outCounts.totalJobs;
            const std::string st = j.value("state", std::string());
            if (st == "running" || IsWaitDecisionState(st) || st == "paused") ++outCounts.runningJobs;
            else if (st == "pending" || st == "waiting") ++outCounts.waitingJobs;
            else if (st == "succeeded") ++outCounts.succeededJobs;
            else if (st == "failed" || st == "blocked") ++outCounts.failedJobs;
            else if (st == "cancelled") ++outCounts.cancelledJobs;
        }

        const std::string effTaskId = resolveEffectiveTaskId(j);
        TaskMeta& m = ensureTask(effTaskId);
        if (!m.hasRecord && j.contains("task") && j["task"].is_object()) {
            if (m.title.empty()) m.title = j["task"].value("title", std::string());
            if (m.state.empty()) m.state = j["task"].value("state", std::string());
        }
        const std::string jTs = j.value("updated_at", j.value("created_at", std::string()));
        if (jTs > m.sortTs) m.sortTs = jTs;
        m.jobs.push_back(&j);
    }

    // Attach explicit direction/card records to their tasks.
    for (const auto& d : directions) {
        if (!d.is_object()) continue;
        if (d.value("implicit", false)) continue;
        const std::string did = d.value("id", std::string());
        const std::string tid = d.value("taskId", std::string());
        if (did.empty() || tid.empty()) continue;
        TaskMeta& m = ensureTask(tid);
        const std::string dTs = d.value("updatedAt", d.value("createdAt", std::string()));
        if (dTs > m.sortTs) m.sortTs = dTs;
        m.directions.push_back(&d);
    }

    // Compute task-level states & counts.
    for (const auto& id : taskOrder) {
        TaskMeta& m = taskMap[id];
        std::vector<const nlohmann::json*> realJobs;
        for (const auto* jp : m.jobs) {
            if (!IsVirtualTaskRowId(jp->value("id", std::string()))) realJobs.push_back(jp);
        }
        if (m.state.empty()) {
            if (!realJobs.empty() || m.jobs.empty()) {
                m.state = ComputeImplicitTaskStatePtr(realJobs);
            } else {
                m.state = m.jobs[0]->value("state", std::string("open"));
            }
        }
        if (!m.hasRecord && realJobs.empty()) continue; // pure virtual BT/btplan row
        ++outCounts.totalTasks;
        if (m.state == "running") ++outCounts.runningTasks;
        else if (m.state == "open") ++outCounts.waitingTasks;
        else if (m.state == "succeeded") ++outCounts.succeededTasks;
        else if (m.state == "failed") ++outCounts.failedTasks;
        else if (m.state == "cancelled") ++outCounts.cancelledTasks;
        else if (m.state == "closed") ++outCounts.closedTasks;
    }

    std::vector<TaskDisplayRow> out;
    if (!taskViewMode) {
        out.reserve(jobs.size());
        for (const auto& j : jobs) {
            if (!j.is_object()) continue;
            TaskDisplayRow row;
            row.kind = TaskDisplayRowKind::Job;
            row.jobId = j.value("id", std::string());
            row.taskId = resolveEffectiveTaskId(j);
            const auto it = taskMap.find(row.taskId);
            if (it != taskMap.end()) {
                row.hasTaskRecord = it->second.hasRecord;
                row.taskTitle = it->second.title;
                row.taskState = it->second.state;
            }
            row.supersedes = j.value("supersedes", std::string());
            row.supersededBy = j.value("superseded_by", std::string());
            row.isSuperseded = !row.supersededBy.empty();
            row.jobJson = j;
            out.push_back(std::move(row));
        }
        return out;
    }

    // Sort tasks newest first; virtual BT rows still sort after real tasks.
    // Pure virtual BT/btplan rows (no task record and virtual id) sort after tasks.
    std::stable_sort(taskOrder.begin(), taskOrder.end(), [&](const std::string& aId, const std::string& bId) {
        const TaskMeta& a = taskMap[aId];
        const TaskMeta& b = taskMap[bId];
        const bool aVirt = !a.hasRecord && IsVirtualTaskRowId(a.id);
        const bool bVirt = !b.hasRecord && IsVirtualTaskRowId(b.id);
        if (aVirt != bVirt) return !aVirt;
        if (a.sortTs != b.sortTs) return a.sortTs > b.sortTs;
        return a.id < b.id;
    });

    for (const auto& id : taskOrder) {
        const TaskMeta& m = taskMap[id];

        // Group jobs in this task by direction (card 103-3: 3-level task -> direction -> job).
        struct DirMeta {
            std::string id;
            std::string kind;
            std::string title;
            std::string state;
            std::string waitingReason;
            std::string sortTs;
            bool isVirtualBt = false;
            bool isLegacyGroup = false;
            bool hasHeading = false;
            bool isCard = false;
            std::string cardNumber;
            std::string supersedes;
            std::string supersededBy;
            std::vector<std::string> waitingFor;
            const nlohmann::json* dirRecord = nullptr;
            const nlohmann::json* virtualJob = nullptr;
            std::vector<const nlohmann::json*> realJobs;
            std::vector<std::string> realStates;
            std::string startTime;
            std::string endTime;
            std::string runningDetail;
            std::string sortKey;
        };
        std::unordered_map<std::string, DirMeta> dirMap;
        std::vector<std::string> dirOrder;
        auto ensureDir = [&](const std::string& did) -> DirMeta& {
            auto it = dirMap.find(did);
            if (it == dirMap.end()) {
                DirMeta d;
                d.id = did;
                auto inserted = dirMap.emplace(did, std::move(d));
                dirOrder.push_back(did);
                return inserted.first->second;
            }
            return it->second;
        };

        for (const auto* dirRecPtr : m.directions) {
            const auto& dirRec = *dirRecPtr;
            const std::string did = dirRec.value("id", std::string());
            if (did.empty()) continue;
            DirMeta& d = ensureDir(did);
            d.dirRecord = dirRecPtr;
            const std::string k = dirRec.value("kind", std::string());
            if (!k.empty()) d.kind = k;
            const std::string t = dirRec.value("title", std::string());
            if (!t.empty()) d.title = t;
            const std::string st = dirRec.value("state", std::string());
            if (!st.empty()) d.state = st;
            d.waitingReason = st == "waiting" ? dirRec.value("waitingReason", std::string()) : std::string();
            d.supersedes = dirRec.value("supersedes", std::string());
            d.supersededBy = dirRec.value("supersededBy", std::string());
            if (dirRec.contains("card") && dirRec["card"].is_object()) {
                d.isCard = true;
                d.cardNumber = dirRec["card"].value("number", std::string());
                if (d.title.empty()) d.title = dirRec["card"].value("title", std::string());
            }
            if (dirRec.contains("waitingFor") && dirRec["waitingFor"].is_array()) {
                for (const auto& w : dirRec["waitingFor"]) {
                    if (w.is_string()) d.waitingFor.push_back(w.get<std::string>());
                }
            }
            const std::string dTs = dirRec.value("updatedAt", dirRec.value("createdAt", std::string()));
            if (dTs > d.sortTs) d.sortTs = dTs;
        }

        std::unordered_map<std::string, std::string> virtualStateByBt;
        for (const auto* jp : m.jobs) {
            const auto& j = *jp;
            const std::string jid = j.value("id", std::string());
            std::string did = j.value("direction_id", std::string());
            if (did.empty()) {
                if (jid.rfind("direction:", 0) == 0) did = jid.substr(10);
                else if (jid.rfind("group:", 0) == 0) did = jid;
                else did = "job:" + jid;
            }
            DirMeta& d = ensureDir(did);
            if (jid.rfind("direction:", 0) == 0 || jid.rfind("group:", 0) == 0) {
                d.isVirtualBt = true;
                d.isLegacyGroup = (jid.rfind("group:", 0) == 0);
                d.virtualJob = jp;
                d.kind = "bt";
                if (d.title.empty()) d.title = j.value("summary", std::string());
                // A closed or explicitly forced direction keeps its final state; the leftover
                // BT row may still say "failed" from before a person/supervisor finished it.
                const bool directionClosed = d.dirRecord && d.dirRecord->is_object() &&
                    d.dirRecord->value("state", std::string()) == "closed";
                const bool directionForced = d.dirRecord && d.dirRecord->is_object() &&
                    d.dirRecord->contains("forcedState") && (*d.dirRecord)["forcedState"].is_object();
                if (!directionClosed && !directionForced) {
                    d.state = j.value("state", std::string());
                    d.waitingReason = d.state == "waiting" ? j.value("waitingReason", std::string()) : std::string();
                }
                std::string vBtId;
                if (j.contains("group") && j["group"].is_object()) vBtId = j["group"].value("id", "");
                else if (jid.rfind("group:", 0) == 0) vBtId = jid.substr(6);
                if (!vBtId.empty()) virtualStateByBt[vBtId] = d.state;
                const std::string stTs = j.value("start_time", j.value("created_at", std::string()));
                if (stTs > d.sortTs) d.sortTs = stTs;
            } else {
                d.realJobs.push_back(jp);
                if (d.kind.empty() && j.contains("bt") && j["bt"].is_object()) d.kind = "bt";
                if (d.kind.empty() && !j.value("direction_id", std::string()).empty()) d.kind = "jobs";
                const std::string jTs = j.value("updated_at", j.value("created_at", std::string()));
                if (jTs > d.sortTs) d.sortTs = jTs;
            }
        }

        // The live BT row is the authoritative state for a direction whose direction record
        // still holds an older job-derived state (for example a planned/open direction before
        // its first job starts). A closed direction is the exception: its final result wins, so
        // a BT that failed and was then closed as succeeded still shows as done.
        for (auto& [did, d] : dirMap) {
            (void)did;
            if (!d.dirRecord || !d.dirRecord->is_object()) continue;
            if (d.state == "closed") continue;
            if (d.dirRecord->contains("forcedState") && (*d.dirRecord)["forcedState"].is_object()) continue;
            const std::string btId = d.dirRecord->value("btId", std::string());
            if (btId.empty()) continue;
            auto vit = virtualStateByBt.find(btId);
            if (vit != virtualStateByBt.end() && !vit->second.empty()) d.state = vit->second;
        }

        int totalRealJobs = 0;
        std::vector<std::string> dirStatesChrono;
        for (const auto& did : dirOrder) {
            DirMeta& d = dirMap[did];
            std::stable_sort(d.realJobs.begin(), d.realJobs.end(), [](const nlohmann::json* a, const nlohmann::json* b) {
                return a->value("created_at", std::string()) < b->value("created_at", std::string());
            });
            for (const auto* jp : d.realJobs) {
                d.realStates.push_back(jp->value("state", std::string()));
            }
            totalRealJobs += static_cast<int>(d.realJobs.size());
            if (d.title.empty() && !d.realJobs.empty()) {
                d.title = d.realJobs.front()->value("summary", std::string());
            }
            if (d.state.empty()) {
                d.state = ComputeImplicitTaskStatePtr(d.realJobs);
            }
            if (d.kind.empty()) d.kind = "jobs";
            const bool hasExplicitRecord = d.dirRecord && !d.dirRecord->empty() && !d.dirRecord->value("implicit", false);
            d.hasHeading = d.isCard || (d.state == "planned") ||
                           (d.isVirtualBt && (!d.isLegacyGroup || !d.realJobs.empty())) ||
                           hasExplicitRecord ||
                           (d.kind == "jobs" && d.realJobs.size() >= 2) ||
                           (d.kind == "bt" && d.realJobs.size() >= 2);
            dirStatesChrono.push_back(DirectionCompactState(d.state, d.dirRecord ? *d.dirRecord : nullJson));

            // Compute startTime for DirectionHeading:
            std::string dirEarliestStart;
            auto checkAttemptStart = [&](const nlohmann::json& jobObj) {
                if (!jobObj.is_object() || !jobObj.contains("attempts") || !jobObj["attempts"].is_array()) return;
                for (const auto& a : jobObj["attempts"]) {
                    if (!a.is_object()) continue;
                    const std::string st = a.value("start", std::string());
                    if (!st.empty() && (dirEarliestStart.empty() || st < dirEarliestStart)) {
                        dirEarliestStart = st;
                    }
                }
            };
            for (const auto* jp : d.realJobs) {
                checkAttemptStart(*jp);
            }
            if (d.virtualJob) checkAttemptStart(*d.virtualJob);

            if (dirEarliestStart.empty()) {
                if (d.state == "planned") {
                    std::string sAt;
                    if (d.virtualJob && d.virtualJob->is_object()) {
                        sAt = d.virtualJob->value("started_at", d.virtualJob->value("start_time", std::string()));
                    }
                    if (sAt.empty() && d.dirRecord && d.dirRecord->is_object()) {
                        sAt = d.dirRecord->value("startedAt", d.dirRecord->value("started_at", std::string()));
                    }
                    dirEarliestStart = sAt;
                } else {
                    std::string sAt;
                    if (d.virtualJob && d.virtualJob->is_object()) {
                        sAt = d.virtualJob->value("started_at", d.virtualJob->value("start_time", std::string()));
                    }
                    if (sAt.empty() && d.dirRecord && d.dirRecord->is_object()) {
                        sAt = d.dirRecord->value("startedAt", d.dirRecord->value("started_at", std::string()));
                    }
                    if (sAt.empty() && d.virtualJob && d.virtualJob->is_object()) {
                        sAt = d.virtualJob->value("created_at", std::string());
                    }
                    if (sAt.empty() && d.dirRecord && d.dirRecord->is_object()) {
                        sAt = d.dirRecord->value("createdAt", d.dirRecord->value("created_at", std::string()));
                    }
                    dirEarliestStart = sAt;
                }
            }
            d.startTime = dirEarliestStart;

            // Compute endTime for DirectionHeading: jobs still running mean no end time yet.
            bool dirHasActiveWork = false;
            for (const auto* jp : d.realJobs) {
                if (jp->is_object() && IsActiveTaskState(jp->value("state", std::string()))) {
                    dirHasActiveWork = true;
                    break;
                }
            }
            if (!dirHasActiveWork && d.virtualJob && d.virtualJob->is_object() &&
                IsActiveTaskState(d.virtualJob->value("state", std::string()))) {
                dirHasActiveWork = true;
            }
            const bool dirFinished = !dirHasActiveWork &&
                                     (d.state == "succeeded" || d.state == "failed" ||
                                      d.state == "cancelled" || d.state == "closed");
            if (dirFinished) {
                std::string closedAt;
                if (d.dirRecord && d.dirRecord->is_object() && d.dirRecord->contains("closed") && (*d.dirRecord)["closed"].is_object()) {
                    closedAt = (*d.dirRecord)["closed"].value("at", std::string());
                }
                if (closedAt.empty() && d.virtualJob && d.virtualJob->is_object() && d.virtualJob->contains("closed") && (*d.virtualJob)["closed"].is_object()) {
                    closedAt = (*d.virtualJob)["closed"].value("at", std::string());
                }
                if (!closedAt.empty()) {
                    d.endTime = closedAt;
                } else {
                    std::string dirLatestEnd;
                    auto checkJobEnd = [&](const nlohmann::json& jobObj) {
                        if (!jobObj.is_object()) return;
                        if (jobObj.contains("attempts") && jobObj["attempts"].is_array()) {
                            for (const auto& a : jobObj["attempts"]) {
                                if (!a.is_object()) continue;
                                const std::string e = a.value("end", std::string());
                                if (!e.empty() && (dirLatestEnd.empty() || e > dirLatestEnd)) {
                                    dirLatestEnd = e;
                                }
                            }
                        }
                        const std::string up = jobObj.value("updated_at", jobObj.value("updatedAt", std::string()));
                        if (!up.empty() && (dirLatestEnd.empty() || up > dirLatestEnd)) {
                            dirLatestEnd = up;
                        }
                    };
                    for (const auto* jp : d.realJobs) {
                        checkJobEnd(*jp);
                    }
                    if (d.virtualJob) checkJobEnd(*d.virtualJob);
                    if (dirLatestEnd.empty() && d.dirRecord && d.dirRecord->is_object()) {
                        dirLatestEnd = d.dirRecord->value("updatedAt", d.dirRecord->value("updated_at", std::string()));
                    }
                    d.endTime = dirLatestEnd;
                }
            } else {
                d.endTime = "";
            }

            // Compute runningDetail for DirectionHeading:
            std::vector<std::string> activeJobDescs;
            auto checkActiveJob = [&](const nlohmann::json& jobObj) {
                if (!jobObj.is_object()) return;
                const std::string st = jobObj.value("state", std::string());
                if (st == "running" || (st == "waitingForPermit" || st == "waitingForUser") || IsWaitDecisionState(st)) {
                    std::string jid = jobObj.value("id", std::string());
                    std::string sum = jobObj.value("summary", std::string());
                    if (!sum.empty()) {
                        activeJobDescs.push_back(jid + ": " + sum);
                    } else if (!jid.empty()) {
                        activeJobDescs.push_back(jid);
                    }
                }
            };
            for (const auto* jp : d.realJobs) {
                checkActiveJob(*jp);
            }
            if (activeJobDescs.empty() && d.virtualJob) {
                checkActiveJob(*d.virtualJob);
            }
            std::string dRunningDetail;
            for (size_t ai = 0; ai < activeJobDescs.size(); ++ai) {
                if (ai > 0) dRunningDetail += ", ";
                dRunningDetail += activeJobDescs[ai];
            }
            d.runningDetail = dRunningDetail;
        }

        // Newest directions first: a task's latest attempt sits at the top, including cards.
        auto directionSortKey = [](const DirMeta& d) {
            if (!d.startTime.empty()) return d.startTime;
            if (!d.sortTs.empty()) return d.sortTs;
            if (!d.realJobs.empty()) return d.realJobs.front()->value("created_at", std::string());
            return std::string();
        };
        for (const auto& did : dirOrder) {
            DirMeta& d = dirMap[did];
            d.sortKey = directionSortKey(d);
        }
        std::sort(dirOrder.begin(), dirOrder.end(), [&](const std::string& a, const std::string& b) {
            const DirMeta& da = dirMap[a];
            const DirMeta& db = dirMap[b];
            const std::string& ta = da.sortKey;
            const std::string& tb = db.sortKey;
            if (!ta.empty() || !tb.empty()) {
                if (ta != tb) return ta > tb;
                if (da.cardNumber != db.cardNumber && !da.cardNumber.empty() && !db.cardNumber.empty()) {
                    return CompareCardNumberNatural(db.cardNumber, da.cardNumber);
                }
                return b < a;
            }
            // No time information (e.g. a synthesized row): keep the old card-number order.
            if (da.isCard != db.isCard) return !da.isCard;
            if (da.isCard && db.isCard) {
                if (da.cardNumber != db.cardNumber) return CompareCardNumberNatural(da.cardNumber, db.cardNumber);
                return a < b;
            }
            return a < b;
        });
        dirStatesChrono.clear();
        for (const auto& did : dirOrder) {
            const DirMeta& d = dirMap[did];
            dirStatesChrono.push_back(DirectionCompactState(d.state, d.dirRecord ? *d.dirRecord : nullJson));
        }

        // Implicit single job (or legacy single group:<btId> with 0 jobs) and no task record: render flat.
        if (!m.hasRecord && m.jobs.size() == 1 && !dirMap[dirOrder[0]].hasHeading) {
            const auto& j = *m.jobs[0];
            TaskDisplayRow row;
            row.kind = TaskDisplayRowKind::Job;
            row.taskId = id;
            row.directionId = dirOrder[0];
            row.jobId = j.value("id", std::string());
            row.indent = 0;
            row.hasTaskRecord = false;
            row.taskTitle = m.title;
            row.taskState = m.state;
            row.supersedes = j.value("supersedes", std::string());
            row.supersededBy = j.value("superseded_by", std::string());
            row.isSuperseded = !row.supersededBy.empty();
            row.jobJson = j;
            out.push_back(std::move(row));
            continue;
        }

        // Implicit single direction with heading (e.g., taskqueue add with >= 2 jobs or BT direction without task):
        // omit redundant TaskHeading and render DirectionHeading at indent 0.
        const bool emitTaskHeading = m.hasRecord || dirOrder.size() > 1;
        bool taskExpanded = true;
        if (emitTaskHeading) {
            taskExpanded = DefaultTaskExpanded(m.state);
            auto ovIt = expandedOverrides.find(id);
            if (ovIt != expandedOverrides.end()) taskExpanded = ovIt->second;

            // Compute startTime for TaskHeading:
            std::string taskEarliestStart;
            for (const auto& did : dirOrder) {
                const DirMeta& d = dirMap[did];
                if (!d.startTime.empty() && (taskEarliestStart.empty() || d.startTime < taskEarliestStart)) {
                    taskEarliestStart = d.startTime;
                }
            }
            for (const auto* jp : m.jobs) {
                const auto& j = *jp;
                if (!j.is_object()) continue;
                if (j.contains("attempts") && j["attempts"].is_array()) {
                    for (const auto& a : j["attempts"]) {
                        if (!a.is_object()) continue;
                        const std::string st = a.value("start", std::string());
                        if (!st.empty() && (taskEarliestStart.empty() || st < taskEarliestStart)) {
                            taskEarliestStart = st;
                        }
                    }
                }
            }
            if (taskEarliestStart.empty() && (m.state != "open" || !m.jobs.empty())) {
                if (m.taskRecord && m.taskRecord->is_object()) {
                    taskEarliestStart = m.taskRecord->value("createdAt", m.taskRecord->value("created_at", std::string()));
                }
            }

            // Compute endTime for TaskHeading: a task with work still running has no end time,
            // even when its cached/fallback state says it finished.
            std::string taskLatestEnd;
            bool taskHasActiveWork = false;
            for (const auto& did : dirOrder) {
                if (IsActiveTaskState(dirMap[did].state)) {
                    taskHasActiveWork = true;
                    break;
                }
            }
            if (!taskHasActiveWork) {
                for (const auto* jp : m.jobs) {
                    if (jp->is_object() && IsActiveTaskState(jp->value("state", std::string()))) {
                        taskHasActiveWork = true;
                        break;
                    }
                }
            }
            const bool taskFinished = !taskHasActiveWork &&
                                      (m.state == "succeeded" || m.state == "failed" ||
                                       m.state == "cancelled" || m.state == "closed");
            if (taskFinished) {
                for (const auto& did : dirOrder) {
                    const DirMeta& d = dirMap[did];
                    if (!d.endTime.empty() && (taskLatestEnd.empty() || d.endTime > taskLatestEnd)) {
                        taskLatestEnd = d.endTime;
                    }
                }
                for (const auto* jp : m.jobs) {
                    const auto& j = *jp;
                    if (!j.is_object()) continue;
                    if (j.contains("attempts") && j["attempts"].is_array()) {
                        for (const auto& a : j["attempts"]) {
                            if (!a.is_object()) continue;
                            const std::string e = a.value("end", std::string());
                            if (!e.empty() && (taskLatestEnd.empty() || e > taskLatestEnd)) {
                                taskLatestEnd = e;
                            }
                        }
                    }
                    const std::string up = j.value("updated_at", j.value("updatedAt", std::string()));
                    if (!up.empty() && (taskLatestEnd.empty() || up > taskLatestEnd)) {
                        taskLatestEnd = up;
                    }
                }
                std::string closedAt;
                if (m.taskRecord && m.taskRecord->is_object() && m.taskRecord->contains("closed") && (*m.taskRecord)["closed"].is_object()) {
                    closedAt = (*m.taskRecord)["closed"].value("at", std::string());
                }
                if (!closedAt.empty()) {
                    if (taskLatestEnd.empty() || closedAt > taskLatestEnd) {
                        taskLatestEnd = closedAt;
                    }
                }
                if (taskLatestEnd.empty() && m.taskRecord && m.taskRecord->is_object()) {
                    taskLatestEnd = m.taskRecord->value("updatedAt", m.taskRecord->value("updated_at", std::string()));
                }
            }

            // Compute runningDetail for TaskHeading:
            std::vector<std::string> activeDirDescs;
            for (const auto& did : dirOrder) {
                const DirMeta& d = dirMap[did];
                if (d.state == "running" || d.state == "waiting" || IsWaitDecisionState(d.state) || d.state == "paused") {
                    std::string label = d.cardNumber.empty() ? (d.id.rfind("job:", 0) == 0 ? d.id.substr(4) : d.id) : d.cardNumber;
                    if (!d.title.empty()) label += ": " + d.title;
                    activeDirDescs.push_back(label);
                }
            }
            std::string tRunningDetail;
            for (size_t di = 0; di < activeDirDescs.size(); ++di) {
                if (di > 0) tRunningDetail += ", ";
                tRunningDetail += activeDirDescs[di];
            }

            TaskDisplayRow hdr;
            hdr.kind = TaskDisplayRowKind::TaskHeading;
            hdr.taskId = id;
            hdr.indent = 0;
            hdr.expanded = taskExpanded;
            hdr.hasTaskRecord = m.hasRecord;
            hdr.taskTitle = m.title;
            hdr.taskState = m.state;
            hdr.resultsCompact = FormatTaskResultsCompact(dirStatesChrono);
            hdr.jobCount = totalRealJobs;
            hdr.startTime = taskEarliestStart;
            hdr.endTime = taskLatestEnd;
            hdr.runningDetail = tRunningDetail;
            const RunningTimeLeft taskLeft = ComputeRunningTimeLeftPtr(m.jobs);
            hdr.hasTimeLeft = taskLeft.hasRunning;
            hdr.hasTimeBudget = taskLeft.hasBudget;
            hdr.remainingSec = taskLeft.remainingSec;
            hdr.elapsedSec = taskLeft.elapsedSec;

            if (m.taskRecord && m.taskRecord->is_object()) {
                hdr.jobJson = *m.taskRecord;
            } else {
                hdr.jobJson = nlohmann::json::object();
            }
            if (!hdr.jobJson.contains("origin")) {
                const nlohmann::json* taskOrigin = nullptr;
                if (m.taskRecord && m.taskRecord->is_object() && m.taskRecord->contains("origin")) {
                    taskOrigin = &(*m.taskRecord)["origin"];
                } else {
                    for (const auto* jp : m.jobs) {
                        if (jp->is_object() && jp->contains("origin")) {
                            taskOrigin = &(*jp)["origin"];
                            break;
                        }
                    }
                }
                if (taskOrigin && !taskOrigin->is_null() && !taskOrigin->empty()) {
                    hdr.jobJson["origin"] = *taskOrigin;
                }
            }
            out.push_back(std::move(hdr));

            if (!taskExpanded || (m.jobs.empty() && dirOrder.empty())) continue;
        }

        const int baseIndent = emitTaskHeading ? 1 : 0;
        const bool showAllTask = (maxVisibleJobsPerTask == 0) || (showAllJobsTasks.count(id) > 0);
        size_t emittedSingleDirJobs = 0;
        int hiddenSingleDirJobs = 0;
        // dirOrder is already newest-first (including cards); display it as-is.
        for (const auto& did : dirOrder) {
            const DirMeta& d = dirMap[did];
            if (!d.hasHeading) {
                const std::vector<const nlohmann::json*> displayJobs = DirectionChildrenForDisplayPtr(d.realJobs);
                for (const auto* jp : displayJobs) {
                    const auto& j = *jp;
                    if (!showAllTask && emittedSingleDirJobs >= maxVisibleJobsPerTask) {
                        ++hiddenSingleDirJobs;
                        continue;
                    }
                    ++emittedSingleDirJobs;
                    TaskDisplayRow child;
                    child.kind = TaskDisplayRowKind::Job;
                    child.taskId = id;
                    child.directionId = did;
                    child.jobId = j.value("id", std::string());
                    child.indent = baseIndent;
                    child.hasTaskRecord = m.hasRecord;
                    child.taskTitle = m.title;
                    child.taskState = m.state;
                    child.supersedes = j.value("supersedes", std::string());
                    child.supersededBy = j.value("superseded_by", std::string());
                    child.isSuperseded = !child.supersededBy.empty();
                    child.jobJson = j;
                    out.push_back(std::move(child));
                }
                continue;
            }

            bool dirExpanded = DefaultTaskExpanded(d.state);
            auto dirOvIt = expandedOverrides.find("direction:" + did);
            if (dirOvIt == expandedOverrides.end()) dirOvIt = expandedOverrides.find(did);
            if (dirOvIt != expandedOverrides.end()) dirExpanded = dirOvIt->second;

            int redoDepth = 0;
            {
                std::string curSup = d.supersedes;
                std::unordered_set<std::string> seenSup;
                while (!curSup.empty() && seenSup.insert(curSup).second && redoDepth < 16) {
                    auto sit = dirMap.find(curSup);
                    if (sit == dirMap.end()) break;
                    ++redoDepth;
                    curSup = sit->second.supersedes;
                }
            }
            const int dirIndent = baseIndent + redoDepth;

            TaskDisplayRow dhdr;
            dhdr.kind = TaskDisplayRowKind::DirectionHeading;
            dhdr.taskId = id;
            dhdr.directionId = did;
            dhdr.directionKind = d.kind;
            dhdr.directionTitle = d.title;
            dhdr.directionState = d.state;
            dhdr.directionWaitingReason = d.waitingReason;
            dhdr.directionResult = d.dirRecord && d.dirRecord->is_object()
                ? d.dirRecord->value("result", std::string()) : std::string();
            dhdr.indent = dirIndent;
            dhdr.expanded = dirExpanded;
            dhdr.isSuperseded = !d.supersededBy.empty();
            dhdr.hasTaskRecord = m.hasRecord;
            dhdr.taskTitle = m.title;
            dhdr.taskState = m.state;
            dhdr.resultsCompact = FormatTaskResultsCompact(d.realStates);
            if (d.state == "closed" ||
                (d.dirRecord && d.dirRecord->is_object() && d.dirRecord->contains("forcedState") &&
                 (*d.dirRecord)["forcedState"].is_object())) {
                const std::string finalSymbol = JobStateSymbol(DirectionCompactState(d.state, d.dirRecord ? *d.dirRecord : nullJson));
                if (!finalSymbol.empty()) dhdr.resultsCompact += finalSymbol;
            }
            dhdr.jobCount = static_cast<int>(d.realStates.size());
            dhdr.supersedes = d.supersedes;
            dhdr.supersededBy = d.supersededBy;
            dhdr.isCard = d.isCard;
            dhdr.cardNumber = d.cardNumber;
            dhdr.waitingFor = d.waitingFor;
            dhdr.startTime = d.startTime;
            dhdr.endTime = d.endTime;
            dhdr.runningDetail = d.runningDetail;
            std::vector<const nlohmann::json*> directionJobs = d.realJobs;
            if (d.virtualJob && d.virtualJob->is_object()) directionJobs.push_back(d.virtualJob);
            const RunningTimeLeft directionLeft = ComputeRunningTimeLeftPtr(directionJobs);
            dhdr.hasTimeLeft = directionLeft.hasRunning;
            dhdr.hasTimeBudget = directionLeft.hasBudget;
            dhdr.remainingSec = directionLeft.remainingSec;
            dhdr.elapsedSec = directionLeft.elapsedSec;

            if (d.virtualJob && d.virtualJob->is_object()) {
                dhdr.jobJson = *d.virtualJob;
            } else if (d.dirRecord && d.dirRecord->is_object()) {
                dhdr.jobJson = *d.dirRecord;
            } else {
                dhdr.jobJson = nlohmann::json::object();
            }
            if (!dhdr.jobJson.contains("origin")) {
                const nlohmann::json* dirOrigin = nullptr;
                if (d.virtualJob && d.virtualJob->is_object() && d.virtualJob->contains("origin")) {
                    dirOrigin = &(*d.virtualJob)["origin"];
                } else if (d.dirRecord && d.dirRecord->is_object() && d.dirRecord->contains("origin")) {
                    dirOrigin = &(*d.dirRecord)["origin"];
                } else {
                    for (const auto* jp : d.realJobs) {
                        if (jp->is_object() && jp->contains("origin")) {
                            dirOrigin = &(*jp)["origin"];
                            break;
                        }
                    }
                }
                if (dirOrigin && !dirOrigin->is_null() && !dirOrigin->empty()) {
                    dhdr.jobJson["origin"] = *dirOrigin;
                }
            }
            out.push_back(std::move(dhdr));

            if (!dirExpanded || d.realJobs.empty()) continue;

            std::vector<const nlohmann::json*> descJobs = DirectionChildrenForDisplayPtr(d.realJobs);
            const bool showAll = (maxVisibleJobsPerTask == 0) ||
                                 (descJobs.size() <= maxVisibleJobsPerTask) ||
                                 (showAllJobsTasks.count(id) > 0) ||
                                 (showAllJobsTasks.count("direction:" + did) > 0);
            const size_t visibleCount = showAll ? descJobs.size() : maxVisibleJobsPerTask;
            for (size_t i = 0; i < visibleCount; ++i) {
                const auto& j = *descJobs[i];
                TaskDisplayRow child;
                child.kind = TaskDisplayRowKind::Job;
                child.taskId = id;
                child.directionId = did;
                child.jobId = j.value("id", std::string());
                child.indent = dirIndent + 1;
                child.hasTaskRecord = m.hasRecord;
                child.taskTitle = m.title;
                child.taskState = m.state;
                child.supersedes = j.value("supersedes", std::string());
                child.supersededBy = j.value("superseded_by", std::string());
                child.isSuperseded = !child.supersededBy.empty();
                child.jobJson = j;
                out.push_back(std::move(child));
            }
            if (!showAll && descJobs.size() > visibleCount) {
                TaskDisplayRow more;
                more.kind = TaskDisplayRowKind::MoreJobs;
                more.taskId = id;
                more.directionId = did;
                more.indent = dirIndent + 1;
                more.hasTaskRecord = m.hasRecord;
                more.taskTitle = m.title;
                more.taskState = m.state;
                more.hiddenJobCount = static_cast<int>(descJobs.size() - visibleCount);
                out.push_back(std::move(more));
            }
        }
        if (hiddenSingleDirJobs > 0) {
            TaskDisplayRow more;
            more.kind = TaskDisplayRowKind::MoreJobs;
            more.taskId = id;
            more.indent = baseIndent;
            more.hasTaskRecord = m.hasRecord;
            more.taskTitle = m.title;
            more.taskState = m.state;
            more.hiddenJobCount = hiddenSingleDirJobs;
            out.push_back(std::move(more));
        }
    }
    return out;
}

// 102-6: finished-row limiting and query filtering, independent of Win32 / the GUI.
inline bool IsFinishedTaskState(const std::string& state) {
    return state == "succeeded" || state == "failed" || state == "cancelled" ||
           state == "closed" || state == "takenOver";
}

inline std::string TaskDisplayRowState(const TaskDisplayRow& row) {
    if (row.kind == TaskDisplayRowKind::TaskHeading) return row.taskState;
    if (row.kind == TaskDisplayRowKind::DirectionHeading) return row.directionState;
    if (row.kind == TaskDisplayRowKind::Job) {
        if (row.jobJson.is_object()) return row.jobJson.value("state", row.taskState);
        return row.taskState;
    }
    return std::string();
}

// Display state for a DirectionHeading row. Distinguishes a bt_register-registered BT
// (non-card kind="bt", state="planned") as "standby" from an unstarted task card ("planned"
// or "waiting" when blocked on card dependencies).
inline std::string DirectionDisplayState(const TaskDisplayRow& row) {
    if (row.isSuperseded || !row.supersededBy.empty()) return "continued";
    // A closed direction shows its final result instead of the generic "closed" state, so a BT
    // that failed and was later closed as succeeded reads as succeeded.
    if (row.directionState == "closed" && !row.directionResult.empty()) {
        if (row.directionResult == "succeeded") return "succeeded";
        if (row.directionResult == "failed") return "failed";
        return "cancelled";
    }
    if (!row.isCard && row.directionKind == "bt" && row.directionState == "planned") {
        return "standby";
    }
    if (row.directionState == "planned" && !row.waitingFor.empty()) return "waiting";
    return row.directionState;
}

// Maps a TaskDisplayRow to the row-color kind key consumed by JobKindBaseColor in the GUI.
// Keeps TaskHeading, DirectionHeading and Job rows consistent with Settings -> Color details.
inline std::string TaskListRowKindFor(const TaskDisplayRow& row,
                                      const std::string& lastAttemptReason = "",
                                      bool jobPaused = false) {
    auto mapCommonState = [](const std::string& state, const char* fallback) -> std::string {
        if (state == "running") return "running";
        if (state == "paused") return "paused";
        if (IsWaitForLlmState(state)) return "waitingForLlm";
        if (state == "waitingForUser") return "waitingForUser";
        if (state == "waitingForPermit") return "waitingForPermit";
        if (state == "failed") return "failed";
        if (state == "blocked") return "blocked";
        if (state == "succeeded") return "succeeded";
        if (state == "cancelled") return "cancelled";
        if (state == "closed") return "closed";
        if (state == "takenOver") return "takenOver";
        if (state == "standby") return "standby";
        if (state == "planned" || state == "pending" || state == "waiting") return "planned";
        return fallback;
    };

    if (row.kind == TaskDisplayRowKind::TaskHeading) {
        if (row.taskState == "open") return "taskOpen";
        return mapCommonState(row.taskState, "taskHeading");
    }
    if (row.kind == TaskDisplayRowKind::DirectionHeading) {
        const std::string disp = DirectionDisplayState(row);
        if (disp == "continued") return "taskHeading";
        if (disp == "open") return "taskOpen";
        return mapCommonState(disp, "taskHeading");
    }
    if (row.kind == TaskDisplayRowKind::Job) {
        const std::string state = row.jobJson.is_object()
            ? row.jobJson.value("state", std::string())
            : std::string();
        if (jobPaused || state == "paused") return "paused";
        if (state == "failed") {
            if (lastAttemptReason == "timed_out" || lastAttemptReason == "idle_timed_out" ||
                lastAttemptReason == "startup_timed_out") {
                return "timeout";
            }
            return "failed";
        }
        return mapCommonState(state, "other");
    }
    return "other";
}

// Human-facing UI display terminology for Hancho's work hierarchy (UI only; all internal
// storage, CLI commands, IPC actions and MCP tools stay canonical task/direction/card/job).
enum class UiTermSlot { Task, Direction, Card, Job };

struct UiTerms {
    std::string task = "task";
    std::string direction = "direction";
    std::string card = "card";
    std::string job = "job";
    // "hancho" = always show Hancho canonical terms (task/direction/card/job),
    // "manual" = honor Settings dialog choices (reject LLM overrides),
    // "llm"    = allow Supervisor LLM notifications via the `term` command/tool.
    std::string priority = "llm";
    // Optional explicit UI-only ID prefixes (any valid UTF-8 incl. emojis, e.g. "📋_", "epic_", "🎫-").
    // Empty means: canonical prefix when term is default, or derived from term when customized.
    std::string taskPrefix;
    std::string directionPrefix;
    std::string cardPrefix;
    std::string jobPrefix;
};

inline bool ValidateUtf8JsonSafe(const std::string& s, std::string& outError) {
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x20 || c == 0x7F) {
            outError = "control characters are not allowed in UI terms or prefixes";
            return false;
        }
        if (c < 0x80) {
            ++i;
            continue;
        }
        size_t len = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
        else {
            outError = "invalid UTF-8 sequence in UI term or prefix";
            return false;
        }
        if (i + len > n) {
            outError = "truncated UTF-8 sequence in UI term or prefix";
            return false;
        }
        for (size_t k = 1; k < len; ++k) {
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) {
                outError = "invalid UTF-8 continuation byte in UI term or prefix";
                return false;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
            cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            outError = "invalid Unicode codepoint in UI term or prefix";
            return false;
        }
        i += len;
    }
    return true;
}

inline std::string TruncateUtf8Bytes(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t pos = 0;
    while (pos < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[pos]);
        size_t len = 1;
        if ((c & 0x80) == 0) len = 1;
        else if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (pos + len > maxBytes || pos + len > s.size()) break;
        pos += len;
    }
    return s.substr(0, pos);
}

inline std::string NormalizeUiTermPriority(const std::string& raw) {
    std::string s = raw;
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (s == "hancho" || s == "manual" || s == "llm") return s;
    return "llm";
}

inline std::string NormalizeUiTermToken(const std::string& raw, const char* defaultVal) {
    const size_t s = raw.find_first_not_of(" \t\r\n");
    if (s == std::string::npos) return defaultVal;
    const size_t e = raw.find_last_not_of(" \t\r\n");
    std::string trimmed = TruncateUtf8Bytes(raw.substr(s, e - s + 1), 48);
    std::string lower = trimmed;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lower == "task" || lower == "epic" || lower == "goal" || lower == "project" ||
        lower == "direction" || lower == "workflow" || lower == "plan" || lower == "order" ||
        lower == "card" || lower == "ticket" || lower == "issue" ||
        lower == "job" || lower == "step" || lower == "run" || lower == "work") {
        return lower;
    }
    return trimmed;
}

inline std::string NormalizeUiPrefixToken(const std::string& raw) {
    const size_t s = raw.find_first_not_of(" \t\r\n");
    if (s == std::string::npos) return "";
    const size_t e = raw.find_last_not_of(" \t\r\n");
    return TruncateUtf8Bytes(raw.substr(s, e - s + 1), 32);
}

inline std::string NormalizeCardTerm(const std::string& raw) {
    return NormalizeUiTermToken(raw, "card");
}

inline std::string FormatUiTerm(UiTermSlot slot, const std::string& rawTerm, const std::string& lang,
                                bool capitalized = true) {
    const char* defVal = (slot == UiTermSlot::Task) ? "task"
                       : (slot == UiTermSlot::Direction) ? "direction"
                       : (slot == UiTermSlot::Card) ? "card" : "job";
    const std::string term = NormalizeUiTermToken(rawTerm, defVal);
    // Task presets
    if (term == "task") {
        if (lang == "ja") return "\xE3\x82\xBF\xE3\x82\xB9\xE3\x82\xAF"; // タスク
        if (lang == "es") return capitalized ? "Tarea" : "tarea";
        return capitalized ? "Task" : "task";
    }
    if (term == "epic") {
        if (lang == "ja") return "\xE3\x82\xA8\xE3\x83\x94\xE3\x83\x83\xE3\x82\xAF"; // エピック
        if (lang == "es") return capitalized ? "\xC3\x89pica" : "\xC3\xA9pica"; // Épica / épica
        return capitalized ? "Epic" : "epic";
    }
    if (term == "goal") {
        if (lang == "ja") return "\xE3\x82\xB4\xE3\x83\xBC\xE3\x83\xAB"; // ゴール
        if (lang == "es") return capitalized ? "Objetivo" : "objetivo";
        return capitalized ? "Goal" : "goal";
    }
    if (term == "project") {
        if (lang == "ja") return "\xE3\x83\x97\xE3\x83\xAD\xE3\x82\xB8\xE3\x82\xA7\xE3\x82\xAF\xE3\x83\x88"; // プロジェクト
        if (lang == "es") return capitalized ? "Proyecto" : "proyecto";
        return capitalized ? "Project" : "project";
    }
    // Direction presets
    if (term == "direction") {
        if (lang == "ja") return "\xE6\x8C\x87\xE7\xA4\xBA"; // 指示
        if (lang == "es") return capitalized ? "Direcci\xC3\xB3n" : "direcci\xC3\xB3n"; // Dirección
        return capitalized ? "Direction" : "direction";
    }
    if (term == "workflow") {
        if (lang == "ja") return "\xE3\x83\xAF\xE3\x83\xBC\xE3\x82\xAF\xE3\x83\x95\xE3\x83\xAD\xE3\x83\xBC"; // ワークフロー
        if (lang == "es") return capitalized ? "Flujo" : "flujo";
        return capitalized ? "Workflow" : "workflow";
    }
    if (term == "plan") {
        if (lang == "ja") return "\xE3\x83\x97\xE3\x83\xA9\xE3\x83\xB3"; // プラン
        return capitalized ? "Plan" : "plan";
    }
    if (term == "order") {
        if (lang == "ja") return "\xE3\x82\xAA\xE3\x83\xBC\xE3\x83\x80\xE3\x83\xBC"; // オーダー
        if (lang == "es") return capitalized ? "Orden" : "orden";
        return capitalized ? "Order" : "order";
    }
    // Card presets
    if (term == "card") {
        if (lang == "ja") return "\xE3\x82\xAB\xE3\x83\xBC\xE3\x83\x89"; // カード
        if (lang == "es") return capitalized ? "Tarjeta" : "tarjeta";
        return capitalized ? "Card" : "card";
    }
    if (term == "ticket") {
        if (lang == "ja") return "\xE3\x83\x81\xE3\x82\xB1\xE3\x83\x83\xE3\x83\x88"; // チケット
        return capitalized ? "Ticket" : "ticket";
    }
    if (term == "issue") {
        if (lang == "ja") return "\xE3\x82\xA4\xE3\x82\xB7\xE3\x83\xA5\xE3\x83\xBC"; // イシュー
        if (lang == "es") return capitalized ? "Incidencia" : "incidencia";
        return capitalized ? "Issue" : "issue";
    }
    // Job presets
    if (term == "job") {
        if (lang == "ja") return "\xE3\x82\xB8\xE3\x83\xA7\xE3\x83\x96"; // ジョブ
        if (lang == "es") return capitalized ? "Trabajo" : "trabajo";
        return capitalized ? "Job" : "job";
    }
    if (term == "step") {
        if (lang == "ja") return "\xE3\x82\xB9\xE3\x83\x86\xE3\x83\x83\xE3\x83\x97"; // ステップ
        if (lang == "es") return capitalized ? "Paso" : "paso";
        return capitalized ? "Step" : "step";
    }
    if (term == "run") {
        if (lang == "ja") return "\xE5\xAE\x9F\xE8\xA1\x8C"; // 実行
        if (lang == "es") return capitalized ? "Ejecuci\xC3\xB3n" : "ejecuci\xC3\xB3n"; // Ejecución
        return capitalized ? "Run" : "run";
    }
    if (term == "work") {
        if (lang == "ja") return "\xE4\xBD\x9C\xE6\xA5\xAD"; // 作業
        if (lang == "es") return capitalized ? "Labor" : "labor";
        return capitalized ? "Work" : "work";
    }
    return term;
}

inline std::string FormatCardTerm(const std::string& rawTerm, const std::string& lang,
                                  bool capitalized = true) {
    return FormatUiTerm(UiTermSlot::Card, rawTerm, lang, capitalized);
}

// Validates that UI terms have no contradictory assignments:
// 1. None of Hancho's reserved words (task, direction, card, job and their ja/es equivalents)
//    may override a different slot (e.g. using "task" for "job", or "card" for "direction").
// 2. No two slots may resolve to the same display term.
inline bool ValidateUiTerms(const UiTerms& in, UiTerms& outNormalized, std::string& outError) {
    outError.clear();
    UiTerms norm;
    norm.task = NormalizeUiTermToken(in.task, "task");
    norm.direction = NormalizeUiTermToken(in.direction, "direction");
    norm.card = NormalizeUiTermToken(in.card, "card");
    norm.job = NormalizeUiTermToken(in.job, "job");
    norm.taskPrefix = NormalizeUiPrefixToken(in.taskPrefix);
    norm.directionPrefix = NormalizeUiPrefixToken(in.directionPrefix);
    norm.cardPrefix = NormalizeUiPrefixToken(in.cardPrefix);
    norm.jobPrefix = NormalizeUiPrefixToken(in.jobPrefix);
    norm.priority = NormalizeUiTermPriority(in.priority);

    for (const std::string* s : {&norm.task, &norm.direction, &norm.card, &norm.job,
                                 &norm.taskPrefix, &norm.directionPrefix, &norm.cardPrefix, &norm.jobPrefix}) {
        if (!ValidateUtf8JsonSafe(*s, outError)) return false;
    }

    auto lowerStr = [](const std::string& s) {
        std::string r = s;
        for (char& c : r) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return r;
    };
    auto reservedOwner = [&](const std::string& val) -> std::string {
        const std::string low = lowerStr(val);
        // The 4 replaceable slots (only valid on their own slot):
        if (low == "task" || val == "\xE3\x82\xBF\xE3\x82\xB9\xE3\x82\xAF" || low == "tarea") return "task";
        if (low == "direction" || val == "\xE6\x8C\x87\xE7\xA4\xBA" ||
            low == "direcci\xC3\xB3n" || low == "direccion") return "direction";
        if (low == "card" || val == "\xE3\x82\xAB\xE3\x83\xBC\xE3\x83\x89" || low == "tarjeta") return "card";
        if (low == "job" || val == "\xE3\x82\xB8\xE3\x83\xA7\xE3\x83\x96" || low == "trabajo") return "job";
        // Other Hancho domain terms (doc/terminology.md) — forbidden on all 4 slots:
        if (low == "attempt" || val == "\xE8\xA9\xA6\xE8\xA1\x8C" || low == "intento") return "attempt";
        if (low == "process" || val == "\xE3\x83\x97\xE3\x83\xAD\xE3\x82\xBB\xE3\x82\xB9" || low == "proceso") return "process";
        if (low == "lineage" || val == "\xE7\xB3\xBB\xE8\xAD\x9C" || low == "linaje") return "lineage";
        if (low == "queue" || low == "taskqueue" || val == "\xE3\x82\xAD\xE3\x83\xA5\xE3\x83\xBC" || low == "cola") return "queue";
        if (low == "bt" || low == "behaviortree" || low == "behavior tree" ||
            val == "\xE3\x83\x93\xE3\x83\x98\xE3\x82\xA4\xE3\x83\x93\xE3\x82\xA2\xE3\x83\x84\xE3\x83\xAA\xE3\x83\xBC") return "bt";
        if (low == "routine" || val == "\xE3\x83\xAB\xE3\x83\xBC\xE3\x83\x81\xE3\x83\xB3" || low == "rutina") return "routine";
        if (low == "triage" || val == "\xE3\x83\x88\xE3\x83\xAA\xE3\x82\xA2\xE3\x83\xBC\xE3\x82\xB8" || low == "triaje") return "triage";
        if (low == "memory" || val == "\xE3\x83\xA1\xE3\x83\xA2\xE3\x83\xAA" || low == "memoria") return "memory";
        if (low == "permit" || val == "\xE8\xA8\xB1\xE5\x8F\xAF" || low == "permiso") return "permit";
        if (low == "exec") return "exec";
        if (low == "agent" || val == "\xE3\x82\xA8\xE3\x83\xBC\xE3\x82\xB8\xE3\x82\xA7\xE3\x83\xB3\xE3\x83\x88" || low == "agente") return "agent";
        if (low == "worker" || val == "\xE3\x83\xAF\xE3\x83\xBC\xE3\x82\xAB\xE3\x83\xBC" || low == "trabajador") return "worker";
        if (low == "supervisor" || val == "\xE3\x82\xB9\xE3\x83\xBC\xE3\x83\x91\xE3\x83\xBC\xE3\x83\x90\xE3\x82\xA4\xE3\x82\xB6\xE3\x83\xBC") return "supervisor";
        if (low == "engine" || val == "\xE3\x82\xA8\xE3\x83\xB3\xE3\x82\xB8\xE3\x83\xB3" || low == "motor") return "engine";
        if (low == "model" || val == "\xE3\x83\xA2\xE3\x83\x87\xE3\x83\xAB" || low == "modelo") return "model";
        if (low == "peer" || val == "\xE3\x83\x94\xE3\x82\xA2" || low == "par") return "peer";
        if (low == "host" || val == "\xE3\x83\x9B\xE3\x82\xB9\xE3\x83\x88") return "host";
        return "";
    };

    const std::pair<const char*, std::string> entries[4] = {
        {"task", norm.task},
        {"direction", norm.direction},
        {"card", norm.card},
        {"job", norm.job},
    };
    for (const auto& [slotName, val] : entries) {
        const std::string owner = reservedOwner(val);
        if (!owner.empty() && owner != slotName) {
            outError = "contradictory UI term: '" + val + "' is reserved for Hancho's '" + owner +
                       "' and cannot be used for '" + slotName + "'";
            return false;
        }
    }

    const UiTermSlot slots[4] = {UiTermSlot::Task, UiTermSlot::Direction, UiTermSlot::Card, UiTermSlot::Job};
    for (int i = 0; i < 4; ++i) {
        for (int j = i + 1; j < 4; ++j) {
            const std::string aLow = lowerStr(entries[i].second);
            const std::string bLow = lowerStr(entries[j].second);
            const std::string aJa = FormatUiTerm(slots[i], entries[i].second, "ja", false);
            const std::string bJa = FormatUiTerm(slots[j], entries[j].second, "ja", false);
            const std::string aEn = lowerStr(FormatUiTerm(slots[i], entries[i].second, "en", false));
            const std::string bEn = lowerStr(FormatUiTerm(slots[j], entries[j].second, "en", false));
            if (aLow == bLow || aJa == bJa || aEn == bEn) {
                outError = "contradictory UI terms: '" + std::string(entries[i].first) + "' and '" +
                           std::string(entries[j].first) + "' cannot both use '" + entries[i].second + "'";
                return false;
            }
        }
    }
    outNormalized = std::move(norm);
    return true;
}

inline UiTerms EffectiveUiTerms(const UiTerms& stored, const UiTerms& llmTerms) {
    const std::string prio = NormalizeUiTermPriority(stored.priority);
    if (prio == "hancho") {
        UiTerms def;
        def.priority = "hancho";
        return def;
    }
    if (prio == "llm") {
        UiTerms normLlm;
        std::string err;
        if (ValidateUiTerms(llmTerms, normLlm, err)) {
            normLlm.priority = "llm";
            return normLlm;
        }
    }
    UiTerms norm;
    std::string err;
    if (!ValidateUiTerms(stored, norm, err)) {
        return UiTerms{};
    }
    return norm;
}

inline UiTerms EffectiveUiTerms(const UiTerms& stored) {
    return EffectiveUiTerms(stored, stored);
}

inline UiTerms ParseUiTermsFromConfigJson(const nlohmann::json& cfg) {
    UiTerms t;
    if (!cfg.is_object()) return t;
    if (cfg.contains("ui_term_priority") && cfg["ui_term_priority"].is_string()) {
        t.priority = NormalizeUiTermPriority(cfg["ui_term_priority"].get<std::string>());
    }
    if (cfg.contains("card_term") && cfg["card_term"].is_string()) {
        t.card = cfg["card_term"].get<std::string>();
    }
    if (cfg.contains("ui_terms") && cfg["ui_terms"].is_object()) {
        const auto& u = cfg["ui_terms"];
        if (u.contains("task") && u["task"].is_string()) t.task = u["task"].get<std::string>();
        if (u.contains("direction") && u["direction"].is_string()) t.direction = u["direction"].get<std::string>();
        if (u.contains("card") && u["card"].is_string()) t.card = u["card"].get<std::string>();
        if (u.contains("job") && u["job"].is_string()) t.job = u["job"].get<std::string>();
        if (u.contains("task_prefix") && u["task_prefix"].is_string()) t.taskPrefix = u["task_prefix"].get<std::string>();
        if (u.contains("direction_prefix") && u["direction_prefix"].is_string()) t.directionPrefix = u["direction_prefix"].get<std::string>();
        if (u.contains("card_prefix") && u["card_prefix"].is_string()) t.cardPrefix = u["card_prefix"].get<std::string>();
        if (u.contains("job_prefix") && u["job_prefix"].is_string()) t.jobPrefix = u["job_prefix"].get<std::string>();
    }
    UiTerms norm;
    std::string err;
    return ValidateUiTerms(t, norm, err) ? norm : UiTerms{};
}

inline UiTerms ParseLlmUiTermsFromConfigJson(const nlohmann::json& cfg) {
    UiTerms t;
    if (!cfg.is_object()) return t;
    if (cfg.contains("llm_ui_terms") && cfg["llm_ui_terms"].is_object()) {
        const auto& u = cfg["llm_ui_terms"];
        if (u.contains("task") && u["task"].is_string()) t.task = u["task"].get<std::string>();
        if (u.contains("direction") && u["direction"].is_string()) t.direction = u["direction"].get<std::string>();
        if (u.contains("card") && u["card"].is_string()) t.card = u["card"].get<std::string>();
        if (u.contains("job") && u["job"].is_string()) t.job = u["job"].get<std::string>();
        if (u.contains("task_prefix") && u["task_prefix"].is_string()) t.taskPrefix = u["task_prefix"].get<std::string>();
        if (u.contains("direction_prefix") && u["direction_prefix"].is_string()) t.directionPrefix = u["direction_prefix"].get<std::string>();
        if (u.contains("card_prefix") && u["card_prefix"].is_string()) t.cardPrefix = u["card_prefix"].get<std::string>();
        if (u.contains("job_prefix") && u["job_prefix"].is_string()) t.jobPrefix = u["job_prefix"].get<std::string>();
    } else {
        // Fallback before any explicit llm_ui_terms is recorded: inherit manual ui_terms.
        t = ParseUiTermsFromConfigJson(cfg);
    }
    UiTerms norm;
    std::string err;
    return ValidateUiTerms(t, norm, err) ? norm : UiTerms{};
}

// Display-only ID formatter: rewrites Hancho's automatic canonical prefixes
// (task_, dir_, direction:, card-, cards-, card_, job:, job_, job-) to match
// the active UI technical terms or explicit UTF-8/emoji prefixes without
// changing any stored or API ID.
inline std::string FormatUiId(const std::string& rawId, const UiTerms& terms) {
    if (rawId.empty()) return rawId;
    const std::string taskTok = NormalizeUiTermToken(terms.task, "task");
    const std::string dirTok = NormalizeUiTermToken(terms.direction, "direction");
    const std::string cardTok = NormalizeUiTermToken(terms.card, "card");
    const std::string jobTok = NormalizeUiTermToken(terms.job, "job");
    const std::string taskPref = NormalizeUiPrefixToken(terms.taskPrefix);
    const std::string dirPref = NormalizeUiPrefixToken(terms.directionPrefix);
    const std::string cardPref = NormalizeUiPrefixToken(terms.cardPrefix);
    const std::string jobPref = NormalizeUiPrefixToken(terms.jobPrefix);

    const bool hasCustomTask = !taskPref.empty() || taskTok != "task";
    const bool hasCustomDir = !dirPref.empty() || dirTok != "direction";
    const bool hasCustomCard = !cardPref.empty() || cardTok != "card";
    const bool hasCustomJob = !jobPref.empty() || jobTok != "job";
    if (!hasCustomTask && !hasCustomDir && !hasCustomCard && !hasCustomJob) {
        return rawId;
    }

    auto isAsciiAlpha = [](const std::string& s) {
        if (s.empty()) return false;
        for (unsigned char c : s) {
            if (!std::isalpha(c)) return false;
        }
        return true;
    };
    const std::string effTaskPref = !taskPref.empty() ? taskPref : (taskTok + "_");
    const std::string effDirPref = !dirPref.empty() ? dirPref : (dirTok + "_");
    const std::string effDirColon = !dirPref.empty() ? dirPref : (dirTok + ":");
    const std::string effCardDash = !cardPref.empty() ? cardPref : (cardTok + "-");
    const std::string effCardsDash = !cardPref.empty() ? cardPref
                                   : (isAsciiAlpha(cardTok) ? (cardTok + "s-") : (cardTok + "-"));
    const std::string effCardUnder = !cardPref.empty() ? cardPref : (cardTok + "_");
    const std::string effJobUnder = !jobPref.empty() ? jobPref : (jobTok + "_");
    const std::string effJobDash = !jobPref.empty() ? jobPref : (jobTok + "-");
    const std::string effJobColon = !jobPref.empty() ? jobPref : (jobTok + ":");

    std::string cur = rawId;
    std::string prefixOut;
    if (cur.rfind("direction:", 0) == 0) {
        cur = cur.substr(10);
        if (hasCustomDir) {
            if (cur.rfind("dir_", 0) == 0) {
                // Avoid redundant "🧭_🧭_1" when an explicit direction prefix is set.
                prefixOut = effDirPref;
                cur = cur.substr(4);
            } else {
                prefixOut = effDirColon;
            }
        } else {
            prefixOut = "direction:";
        }
    } else if (cur.rfind("job:", 0) == 0) {
        prefixOut = hasCustomJob ? effJobColon : "job:";
        cur = cur.substr(4);
    } else if (cur.rfind("task:", 0) == 0) {
        prefixOut = hasCustomTask ? (!taskPref.empty() ? taskPref : (taskTok + ":")) : "task:";
        cur = cur.substr(5);
    } else if (cur.rfind("card:", 0) == 0) {
        prefixOut = hasCustomCard ? (!cardPref.empty() ? cardPref : (cardTok + ":")) : "card:";
        cur = cur.substr(5);
    }

    if (hasCustomTask && cur.rfind("task_", 0) == 0) {
        cur = effTaskPref + cur.substr(5);
    } else if (hasCustomDir && cur.rfind("dir_", 0) == 0) {
        cur = effDirPref + cur.substr(4);
    } else if (hasCustomCard && cur.rfind("cards-", 0) == 0) {
        cur = effCardsDash + cur.substr(6);
    } else if (hasCustomCard && cur.rfind("card-", 0) == 0) {
        cur = effCardDash + cur.substr(5);
    } else if (hasCustomCard && cur.rfind("card_", 0) == 0) {
        cur = effCardUnder + cur.substr(5);
    } else if (hasCustomJob && cur.rfind("job_", 0) == 0) {
        cur = effJobUnder + cur.substr(4);
    } else if (hasCustomJob && cur.rfind("job-", 0) == 0) {
        cur = effJobDash + cur.substr(4);
    }

    if (hasCustomTask) {
        const std::string needle = "-task_";
        const std::string repl = "-" + effTaskPref;
        size_t pos = 0;
        while ((pos = cur.find(needle, pos)) != std::string::npos) {
            cur.replace(pos, needle.size(), repl);
            pos += repl.size();
        }
    }
    return prefixOut + cur;
}

// Authoritative (stored) ASCII ID prefixes for newly created work records.
// Unlike UiTerms (display-only, UTF-8 / emoji allowed), these prefixes become
// actual stored IDs, file names, CLI/MCP arguments, and CreateProcessW env vars,
// so they are strictly restricted to safe ASCII identifiers ending in '_' or '-'.
struct IdPrefixes {
    std::string task = "task_";
    std::string direction = "dir_";
    std::string card = "card-";
    std::string job = "job_";
};

inline bool ValidateSingleIdPrefix(const char* slotName, const std::string& raw, const char* defaultVal,
                                   std::string& outClean, std::string& outError) {
    outError.clear();
    const size_t s = raw.find_first_not_of(" \t\r\n");
    if (s == std::string::npos) {
        outClean = defaultVal;
        return true;
    }
    const size_t e = raw.find_last_not_of(" \t\r\n");
    const std::string t = raw.substr(s, e - s + 1);
    if (t.size() < 2 || t.size() > 16) {
        outError = std::string(slotName) + " ID prefix must be 2..16 ASCII characters ending with '_' or '-'";
        return false;
    }
    const unsigned char first = static_cast<unsigned char>(t.front());
    if (!std::isalpha(first)) {
        outError = std::string(slotName) + " ID prefix must start with an ASCII letter (A-Z, a-z)";
        return false;
    }
    const char last = t.back();
    if (last != '_' && last != '-') {
        outError = std::string(slotName) + " ID prefix must end with '_' or '-'";
        return false;
    }
    for (unsigned char c : t) {
        if (!(std::isalnum(c) || c == '_' || c == '-')) {
            outError = std::string(slotName) + " ID prefix may contain only ASCII letters, digits, '_' and '-'";
            return false;
        }
    }
    std::string low = t;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    static const char* const kReservedSys[] = {
        "proc_", "proc-", "triage-", "triage_", "rr_", "nt_", "kn_", "pd-", "pd_",
        "bt-", "bt_", "more_", "more-", "loadmore_", "loadmore-"
    };
    for (const char* r : kReservedSys) {
        if (low == r) {
            outError = std::string(slotName) + " ID prefix '" + t + "' is reserved for Hancho internal IDs";
            return false;
        }
    }
    outClean = t;
    return true;
}

inline bool ValidateIdPrefixes(const IdPrefixes& in, IdPrefixes& outNormalized, std::string& outError) {
    outError.clear();
    IdPrefixes norm;
    if (!ValidateSingleIdPrefix("task", in.task, "task_", norm.task, outError)) return false;
    if (!ValidateSingleIdPrefix("direction", in.direction, "dir_", norm.direction, outError)) return false;
    if (!ValidateSingleIdPrefix("card", in.card, "card-", norm.card, outError)) return false;
    if (!ValidateSingleIdPrefix("job", in.job, "job_", norm.job, outError)) return false;

    auto lowerStr = [](const std::string& s) {
        std::string r = s;
        for (char& c : r) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return r;
    };
    const std::pair<const char*, std::string> items[4] = {
        {"task", norm.task}, {"direction", norm.direction}, {"card", norm.card}, {"job", norm.job}
    };
    for (int i = 0; i < 4; ++i) {
        for (int j = i + 1; j < 4; ++j) {
            if (lowerStr(items[i].second) == lowerStr(items[j].second)) {
                outError = std::string("duplicate ID prefix: '") + items[i].first + "' and '" +
                           items[j].first + "' cannot both use '" + items[i].second + "'";
                return false;
            }
        }
    }
    outNormalized = std::move(norm);
    return true;
}

inline IdPrefixes ParseIdPrefixesFromConfigJson(const nlohmann::json& cfg) {
    IdPrefixes p;
    if (!cfg.is_object()) return p;
    if (cfg.contains("id_prefixes") && cfg["id_prefixes"].is_object()) {
        const auto& u = cfg["id_prefixes"];
        if (u.contains("task") && u["task"].is_string()) p.task = u["task"].get<std::string>();
        if (u.contains("direction") && u["direction"].is_string()) p.direction = u["direction"].get<std::string>();
        if (u.contains("card") && u["card"].is_string()) p.card = u["card"].get<std::string>();
        if (u.contains("job") && u["job"].is_string()) p.job = u["job"].get<std::string>();
    }
    IdPrefixes norm;
    std::string err;
    return ValidateIdPrefixes(p, norm, err) ? norm : IdPrefixes{};
}

inline std::string TaskDisplayRowQueryText(const TaskDisplayRow& row) {
    std::string out;
    auto add = [&](const std::string& value) {
        if (value.empty()) return;
        if (!out.empty()) out += ' ';
        out += value;
    };
    add(row.taskId);
    add(row.taskTitle);
    add(row.taskState);
    add(row.directionId);
    add(row.directionTitle);
    add(row.directionKind);
    add(row.cardNumber);
    add(row.jobId);
    add(row.resultsCompact);
    if (row.jobJson.is_object()) {
        add(row.jobJson.value("summary", std::string()));
        add(row.jobJson.value("state", std::string()));
        add(row.jobJson.value("taskqueue", std::string()));
    }
    return out;
}

inline bool TaskDisplayRowMatchesQueryLower(const TaskDisplayRow& row, const std::string& needleLower) {
    if (needleLower.empty()) return true;
    std::string hay = TaskDisplayRowQueryText(row);
    for (char& c : hay) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return hay.find(needleLower) != std::string::npos;
}

inline bool TaskDisplayRowMatchesQuery(const TaskDisplayRow& row, const std::string& query) {
    if (query.empty()) return true;
    std::string needle = query;
    for (char& c : needle) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return TaskDisplayRowMatchesQueryLower(row, needle);
}

struct TaskDisplayFilterOptions {
    size_t visibleFinishedCount = 30;
    std::string query;
    std::unordered_set<std::string> keepTaskIds;  // tasks kept regardless of the finished limit
};

struct TaskDisplayFilterResult {
    std::vector<TaskDisplayRow> rows;
    size_t totalFinished = 0;
    size_t shownFinished = 0;
    bool queryActive = false;
    bool hasMore = false;
};

inline TaskDisplayFilterResult FilterTaskDisplayRows(
    const std::vector<TaskDisplayRow>& input,
    const TaskDisplayFilterOptions& options) {
    TaskDisplayFilterResult result;
    result.queryActive = !options.query.empty();
    const size_t limit = options.visibleFinishedCount;

    std::vector<TaskDisplayRow> matched;
    matched.reserve(input.size());
    if (!result.queryActive) {
        for (const auto& row : input) matched.push_back(row);
    } else {
        std::string loweredQuery = options.query;
        for (char& c : loweredQuery) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const std::string needleLower = std::move(loweredQuery);
        std::vector<uint8_t> directMatch(input.size(), 0);
        std::unordered_set<std::string> keepTasks;
        for (size_t i = 0; i < input.size(); ++i) {
            const auto& row = input[i];
            if (!TaskDisplayRowMatchesQueryLower(row, needleLower)) continue;
            directMatch[i] = 1;
            if (!row.taskId.empty()) keepTasks.insert(row.taskId);
            if (!row.directionId.empty()) keepTasks.insert("direction:" + row.directionId);
        }
        for (size_t i = 0; i < input.size(); ++i) {
            const auto& row = input[i];
            const bool direct = directMatch[i] != 0;
            const bool sameTask = !row.taskId.empty() && keepTasks.count(row.taskId) > 0;
            const bool sameDir = !row.directionId.empty() && keepTasks.count("direction:" + row.directionId) > 0;
            if (direct || sameTask || sameDir) matched.push_back(row);
        }
    }

    size_t limitedFinishedShown = 0;
    for (const auto& row : matched) {
        const bool finished = IsFinishedTaskState(TaskDisplayRowState(row));
        if (finished) ++result.totalFinished;
        const bool keepForCurrentTask = !row.taskId.empty() && options.keepTaskIds.count(row.taskId) > 0;
        if (finished) {
            ++result.shownFinished;
            // The selected task keeps all of its rows; they do not consume the shared budget.
            if (!keepForCurrentTask) {
                if (limitedFinishedShown >= limit) {
                    --result.shownFinished;
                    result.hasMore = true;
                    continue;
                }
                ++limitedFinishedShown;
            }
        }
        result.rows.push_back(row);
    }
    if (result.hasMore) {
        TaskDisplayRow more;
        more.kind = TaskDisplayRowKind::LoadMoreFinished;
        more.hiddenFinishedCount = static_cast<int>(result.totalFinished - result.shownFinished);
        result.rows.push_back(std::move(more));
    }
    return result;
}

inline TaskDisplayFilterResult FilterTaskDisplayRows(
    const std::vector<TaskDisplayRow>& input,
    size_t visibleFinishedCount,
    const std::string& query) {
    TaskDisplayFilterOptions options;
    options.visibleFinishedCount = visibleFinishedCount;
    options.query = query;
    return FilterTaskDisplayRows(input, options);
}


// Translated display text for the dashboard (card 106-3). The dashboard is a separate process, so
// translations come from the core (translate_get) and are kept here as (lang, field, original) ->
// translation. Drawing never asks for a translation: a text missing from the table is recorded as a
// miss, the caller fetches all misses once per list build, and a change of the core's revision
// drops the table so the next build asks again.
class DisplayTextCache {
public:
    struct Miss {
        std::string lang;
        std::string field;
        std::string text;
    };

    // The text to show. English, an empty text, or a text the config does not translate
    // (translatable false) gives the original. A cached translation gives the translation.
    // Otherwise the original is shown and the text is queued as a miss.
    std::string Display(const std::string& text, const std::string& lang, const std::string& field,
                        bool translatable) {
        if (!translatable || text.empty() || lang.empty() || lang == "en") return text;
        const std::string key = Key(lang, field, text);
        auto it = table_.find(key);
        if (it == table_.end()) {
            misses_.emplace(key, Miss{lang, field, text});
            return text;
        }
        return it->second.state == State::Translated ? it->second.translated : text;
    }

    // The cached translation of text, or "" when there is none. The search box matches these.
    std::string CachedTranslation(const std::string& text, const std::string& lang,
                                  const std::string& field) const {
        auto it = table_.find(Key(lang, field, text));
        if (it == table_.end() || it->second.state != State::Translated) return std::string();
        return it->second.translated;
    }

    // Records the core's answer for one text. waiting: the core has it queued or it failed, so it is
    // not asked again until the revision changes. An empty translation, or one equal to the text,
    // means that no translation applies.
    void Store(const std::string& text, const std::string& lang, const std::string& field,
               const std::string& translated, bool waiting) {
        const std::string key = Key(lang, field, text);
        Entry entry;
        if (waiting) {
            entry.state = State::Waiting;
        } else if (!translated.empty() && translated != text) {
            entry.state = State::Translated;
            entry.translated = translated;
        } else {
            entry.state = State::Original;
        }
        table_[key] = std::move(entry);
        misses_.erase(key);
    }

    // The misses queued since the last call. The caller fetches them.
    std::vector<Miss> TakeMisses() {
        std::vector<Miss> out;
        out.reserve(misses_.size());
        for (auto& item : misses_) out.push_back(std::move(item.second));
        misses_.clear();
        return out;
    }

    // True while some text waits for the core, so the revision is worth checking.
    bool HasWaiting() const {
        for (const auto& item : table_) {
            if (item.second.state == State::Waiting) return true;
        }
        return false;
    }

    // Sets the core's revision. Returns true when it changed from a known revision. The table is
    // dropped then, so every text is asked again.
    bool SetRevision(uint64_t revision) {
        if (known_ && revision == revision_) return false;
        const bool changed = known_;
        known_ = true;
        revision_ = revision;
        table_.clear();
        return changed;
    }

    void Clear() {
        table_.clear();
        misses_.clear();
    }

private:
    enum class State { Waiting, Original, Translated };
    struct Entry {
        State state = State::Original;
        std::string translated;
    };
    static std::string Key(const std::string& lang, const std::string& field, const std::string& text) {
        return lang + '\x1f' + field + '\x1f' + text;
    }
    std::map<std::string, Entry> table_;
    std::map<std::string, Miss> misses_;
    uint64_t revision_ = 0;
    bool known_ = false;
};

} // namespace pc
