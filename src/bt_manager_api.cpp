#include "bt_manager.h"
#include "bt_templates.h"
#include "task_lineage_view.h"
#include "common.h"
#include "engine_health.h"
#include "llm_config.h"
#include "nlohmann/json.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <sstream>
#include <utility>

namespace pc {

namespace {

using json = nlohmann::json;

std::string MakeErrorJson(const std::string& msg) {
    json j;
    j["ok"] = false;
    j["error"] = msg;
    return j.dump();
}

std::string StrField(const json& j, const char* key) {
    auto it = j.find(key);
    if (it == j.end() || it->is_null()) return "";
    if (it->is_string()) return it->get<std::string>();
    return it->dump();
}

std::string CompactOneLine(std::string s, size_t maxLen = 80) {
    for (char& c : s) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    }
    if (s.size() > maxLen) {
        size_t cut = maxLen - 3;
        while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) cut--;
        s = s.substr(0, cut) + "...";
    }
    return s;
}

std::string CompactConditionText(const json& n) {
    std::ostringstream ss;
    for (const char* k : {"file", "path", "node", "name", "var", "than", "regex", "class", "cause"}) {
        std::string v = StrField(n, k);
        if (!v.empty()) ss << ' ' << v;
    }
    for (const char* op : {"eq", "ne", "in", "gt", "lt", "exists", "state"}) {
        auto it = n.find(op);
        if (it != n.end()) ss << ' ' << op << ' ' << (it->is_string() ? it->get<std::string>() : it->dump());
    }
    return ss.str();
}

std::string FormatCompactNodeLine(const json& n, const std::string& role) {
    if (!n.is_object()) return "[?] (not an object)";
    std::string type = StrField(n, "type");
    if (type.empty()) type = "?";
    json status = n.value("status", json());
    std::string state = status.is_object() ? StrField(status, "state") : "";
    if (state.empty()) state = "idle";

    std::ostringstream ss;
    ss << '[' << state << "] ";
    if (!role.empty() && role != "child") ss << role << ": ";
    ss << type;
    std::string id = StrField(n, "id");
    if (!id.empty()) ss << ' ' << id;

    int runs = status.is_object() ? status.value("runs", 0) : 0;
    if (type == "retry" || type == "repeat") {
        ss << " (" << runs << '/' << n.value("max", 0) << ')';
    } else if (type == "job" || type == "worker" || type == "exec" || type == "agent") {
        if (type == "worker" || type == "agent") {
            std::string engine = StrField(n, "engine");
            std::string model = StrField(n, "model");
            if (!engine.empty() || !model.empty()) {
                ss << " [" << (engine.empty() ? "default" : engine);
                if (!model.empty()) ss << ' ' << model;
                ss << ']';
            }
        }
        std::string summary = StrField(n, "summary");
        if (!summary.empty()) ss << " \"" << CompactOneLine(summary, 60) << '"';
        if (runs > 1) ss << " x" << runs;
    } else if (type == "escalate") {
        std::string q = StrField(n, "question");
        if (!q.empty()) ss << " \"" << CompactOneLine(q, 60) << '"';
        std::string answer = status.is_object() ? StrField(status, "answer") : "";
        if (!answer.empty()) ss << " -> " << CompactOneLine(answer, 30);
        if (status.is_object() && status.value("takenOver", false)) ss << " [takenOver]";
    } else if (type == "wait" || type == "timeout") {
        ss << ' ' << n.value("sec", 0) << 's';
    } else if (type == "parallel") {
        auto it = n.find("success");
        if (it != n.end()) ss << " success=" << (it->is_string() ? it->get<std::string>() : it->dump());
    } else if (type == "catch") {
        auto hs = n.find("handlers");
        ss << " handlers=" << (hs != n.end() && hs->is_array() ? hs->size() : 0)
           << " maxRetries=" << n.value("maxRetries", 1);
        std::string handler = status.is_object() ? StrField(status, "catchHandler") : "";
        if (!handler.empty()) ss << " -> " << CompactOneLine(handler, 50);
    } else if (type == "set") {
        std::string var = StrField(n, "var");
        if (var.empty()) var = StrField(n, "name");
        if (!var.empty()) ss << ' ' << var << " = " << CompactOneLine(StrField(n, "value"), 40);
    } else if (!n.contains("children") && !n.contains("child") && !n.contains("cond")) {
        std::string c = CompactConditionText(n);
        if (!c.empty()) ss << CompactOneLine(c, 70);
    }

    if (status.is_object()) {
        auto jobs = status.find("jobs");
        if (jobs != status.end() && jobs->is_array() && !jobs->empty() && jobs->back().is_string()) {
            ss << "  job " << jobs->back().get<std::string>();
        }
        std::string detail = StrField(status, "detail");
        if (!detail.empty()) ss << "  - " << CompactOneLine(detail, 60);
    }
    return ss.str();
}

void AppendCompactNodeLines(const json& n, const std::string& role, int depth, std::ostringstream& out) {
    if (!n.is_object() || depth > 64) return;
    out << std::string(static_cast<size_t>(depth) * 2, ' ') << FormatCompactNodeLine(n, role) << '\n';
    for (const char* slot : {"cond", "then", "else", "child", "until", "otherwise"}) {
        auto it = n.find(slot);
        if (it != n.end() && it->is_object() && it->contains("type")) {
            AppendCompactNodeLines(*it, slot, depth + 1, out);
        }
    }
    auto hs = n.find("handlers");
    if (hs != n.end() && hs->is_array()) {
        for (const auto& h : *hs) {
            if (h.is_object() && h.contains("do") && h["do"].is_object() && h["do"].contains("type")) {
                AppendCompactNodeLines(h["do"], "do", depth + 1, out);
            }
        }
    }
    auto kids = n.find("children");
    if (kids != n.end() && kids->is_array()) {
        for (const auto& c : *kids) {
            AppendCompactNodeLines(c, "", depth + 1, out);
        }
    }
}

std::string FormatCompactTreeText(const json& bt) {
    if (!bt.is_object()) return "";
    std::ostringstream ss;
    std::string state = StrField(bt, "state");
    if (state.empty()) state = "idle";
    ss << '[' << state << "] " << StrField(bt, "id");
    std::string summary = StrField(bt, "summary");
    if (!summary.empty()) ss << " \"" << CompactOneLine(summary, 70) << '"';
    if (bt.contains("nodeRuns")) {
        ss << "  runs " << bt.value("nodeRuns", 0);
        auto limits = bt.find("limits");
        if (limits != bt.end() && limits->is_object() && limits->contains("maxNodeRuns")) {
            ss << '/' << limits->value("maxNodeRuns", 0);
        }
    }
    std::string updated = StrField(bt, "updatedAt");
    if (!updated.empty()) ss << "  " << updated;
    ss << '\n';
    auto root = bt.find("root");
    if (root != bt.end() && root->is_object()) {
        AppendCompactNodeLines(*root, "", 1, ss);
    }
    std::string res = ss.str();
    if (!res.empty() && res.back() == '\n') res.pop_back();
    return res;
}

void CollectRunningNodeKeys(const json& n, int depth, std::string& current, int& bestDepth,
                            std::vector<std::string>& running) {
    if (!n.is_object() || depth > 64) return;
    const json status = n.value("status", json());
    const std::string state = status.is_object() ? StrField(status, "state") : "";
    if (state == "running") {
        const std::string id = StrField(n, "id");
        if (!id.empty()) {
            running.push_back(id);
            if (depth >= bestDepth) {
                bestDepth = depth;
                current = id;
            }
        }
    }
    for (const char* slot : {"cond", "then", "else", "child", "until", "otherwise"}) {
        auto it = n.find(slot);
        if (it != n.end() && it->is_object()) CollectRunningNodeKeys(*it, depth + 1, current, bestDepth, running);
    }
    auto hs = n.find("handlers");
    if (hs != n.end() && hs->is_array()) {
        for (const auto& h : *hs) {
            if (h.is_object() && h.contains("do") && h["do"].is_object())
                CollectRunningNodeKeys(h["do"], depth + 1, current, bestDepth, running);
        }
    }
    auto kids = n.find("children");
    if (kids != n.end() && kids->is_array()) {
        for (const auto& c : *kids) CollectRunningNodeKeys(c, depth + 1, current, bestDepth, running);
    }
}

json BtEventToJson(const BtEvent& e) {
    json item;
    item["seq"] = e.seq;
    item["type"] = e.type;
    if (!e.nodeKey.empty()) item["node"] = e.nodeKey;
    if (!e.state.empty()) item["state"] = e.state;
    if (!e.detail.empty()) item["detail"] = CompactOneLine(e.detail, 200);
    if (e.run > 0) item["run"] = e.run;
    if (!e.varName.empty()) item["var"] = e.varName;
    if (!e.varValue.empty()) item["value"] = CompactOneLine(e.varValue, 120);
    item["at_ms"] = e.timestampMs;
    return item;
}

void FindWaitingEscalationNodeKey(const json& node, const std::string& btId, std::string& outKey) {
    if (!outKey.empty() || !node.is_object()) return;
    if (node.value("type", "") == "escalate" &&
        node.contains("status") && node["status"].is_object() &&
        node["status"].value("state", "") == "running") {
        std::string id = node.value("id", "");
        if (!id.empty()) {
            outKey = btId + "/" + id;
            return;
        }
    }
    if (node.contains("children") && node["children"].is_array()) {
        for (const auto& c : node["children"]) {
            FindWaitingEscalationNodeKey(c, btId, outKey);
            if (!outKey.empty()) return;
        }
    }
    for (const char* k : {"cond", "then", "else", "child", "until", "otherwise"}) {
        if (node.contains(k) && node[k].is_object()) {
            FindWaitingEscalationNodeKey(node[k], btId, outKey);
            if (!outKey.empty()) return;
        }
    }
    if (node.contains("handlers") && node["handlers"].is_array()) {
        for (const auto& h : node["handlers"]) {
            if (h.is_object() && h.contains("do") && h["do"].is_object()) {
                FindWaitingEscalationNodeKey(h["do"], btId, outKey);
                if (!outKey.empty()) return;
            }
        }
    }
}

void TrimNodeDefinition(json& n) {
    if (!n.is_object()) return;
    for (const char* k : {"prompt", "instructionsText"}) {
        auto it = n.find(k);
        if (it != n.end() && it->is_string()) {
            *it = BtVarPreview(it->get<std::string>());
        }
    }
    for (const char* slot : {"cond", "then", "else", "child", "until", "otherwise"}) {
        auto it = n.find(slot);
        if (it != n.end() && it->is_object()) {
            TrimNodeDefinition(*it);
        }
    }
    auto hs = n.find("handlers");
    if (hs != n.end() && hs->is_array()) {
        for (auto& h : *hs) {
            if (h.is_object() && h.contains("do") && h["do"].is_object()) {
                TrimNodeDefinition(h["do"]);
            }
        }
    }
    auto kids = n.find("children");
    if (kids != n.end() && kids->is_array()) {
        for (auto& c : *kids) {
            TrimNodeDefinition(c);
        }
    }
}

// How much of the tree a reply carries. Every reply is read by an LLM, so only bt_get
// (without compact) pays for the whole state document.
enum class TreeView {
    Summary,        // id/state/version/nodeRuns, the compact text and any escalation; no "tree"
    TrimmedVars,    // plus "tree", with long variable values and prompts cut to kBtVarPreviewBytes
    Full,           // plus "tree", with every variable in full
};

json BuildTreeResponseJson(const BehaviorTree& tree, TreeView view, const TaskQueueManager& tqm) {
    json out;
    out["ok"] = true;
    out["id"] = tree.Id();
    if (!tree.DirectionId().empty()) out["directionId"] = tree.DirectionId();
    out["state"] = tree.State();  // the machine-readable state; a held tree keeps "running"
    if (!tree.Detail().empty()) out["detail"] = tree.Detail();
    out["version"] = tree.Version();
    out["nodeRuns"] = tree.NodeRuns();
    out["taskqueue"] = tree.TaskQueueName();
    out["pendingEstimateSec"] = tree.PendingEstimateSec();
    out["compact"] = tree.FormatCompactText();
    // A running tree whose only active job is held shows as waiting, with the reason (the state
    // above is unchanged). Shown in the compact text too, so `bt get --compact` carries it.
    if (tree.State() == "running") {
        const std::string held = tqm.BtHeldReason(tree.Id());
        if (!held.empty()) {
            out["waitingReason"] = held;
            out["displayState"] = "waiting";
            out["compact"] = out["compact"].get<std::string>() + "\nwaiting: " + held;
        }
    }

    bool stateDocBuilt = false;
    json stateDoc;
    auto ensureStateDoc = [&]() -> json& {
        if (!stateDocBuilt) {
            stateDoc = tree.ToStateJsonObject();
            stateDocBuilt = true;
        }
        return stateDoc;
    };

    if (IsWaitDecisionState(tree.State())) {
        std::string escNode;
        const auto& events = tree.Events();
        for (auto it = events.rbegin(); it != events.rend(); ++it) {
            if (it->type == "escalated" && !it->nodeKey.empty()) {
                escNode = it->nodeKey;
                break;
            }
        }
        if (escNode.empty()) {
            json& doc = ensureStateDoc();
            if (doc.contains("root")) {
                FindWaitingEscalationNodeKey(doc["root"], tree.Id(), escNode);
            }
        }
        if (!escNode.empty()) {
            std::string pktStr = tree.GetEscalationPacketJson(escNode);
            json pkt = json::parse(pktStr, nullptr, false);
            if (!pkt.is_discarded()) {
                out["escalation"] = std::move(pkt);
            }
        }
    }

    if (view != TreeView::Summary) {
        json& doc = ensureStateDoc();
        if (view == TreeView::TrimmedVars) {
            auto vars = doc.find("vars");
            if (vars != doc.end() && vars->is_object()) {
                for (auto& v : *vars) {
                    if (v.is_string()) v = BtVarPreview(v.get<std::string>());
                }
            }
            auto rootIt = doc.find("root");
            if (rootIt != doc.end() && rootIt->is_object()) {
                TrimNodeDefinition(*rootIt);
            }
        }
        out["tree"] = std::move(doc);
    }

    json planned = json::array();
    for (const auto& task : tree.PlannedTasks()) {
        json item;
        item["node"] = task.nodeKey;
        item["type"] = task.type;
        item["summary"] = task.summary;
        item["taskqueue"] = task.queueName;
        item["jobId"] = task.proposedJobId;
        item["estimateSec"] = task.estimateSec;
        planned.push_back(std::move(item));
    }
    out["plannedTasks"] = std::move(planned);
    return out;
}

} // namespace

// A taskgraph must name existing tasks. The tree itself cannot know them, and without this check a
// wrong id would only show when its turn came, after the tasks before it had already run.
std::string BtManager::UnknownTaskGraphTasks(const json& node) const {
    std::string unknown;
    const auto add = [&unknown](const std::string& ids) {
        if (!ids.empty()) unknown += (unknown.empty() ? "" : ", ") + ids;
    };
    if (node.is_array()) {
        for (const auto& item : node) add(UnknownTaskGraphTasks(item));
        return unknown;
    }
    if (!node.is_object()) return unknown;
    const auto type = node.find("type");
    if (type != node.end() && type->is_string() && type->get<std::string>() == "taskgraph") {
        const auto tasks = node.find("tasks");
        if (tasks == node.end() || !tasks->is_array()) return unknown;
        for (const auto& t : *tasks) {
            if (!t.is_object() || !t.contains("taskId") || !t["taskId"].is_string()) continue;
            const std::string id = t["taskId"].get<std::string>();
            json rec;
            if (id.find("${") == std::string::npos && !tqm_.TaskGet(id, rec)) add(id);
        }
        return unknown;
    }
    for (const auto& item : node.items()) {
        if (item.value().is_structured()) add(UnknownTaskGraphTasks(item.value()));
    }
    return unknown;
}

std::string BtManager::Validate(const std::string& jsonText, bool strict) {
    std::lock_guard<std::mutex> lock(mutex_);
    json doc = json::parse(jsonText, nullptr, false);
    if (doc.is_object()) {
        json expanded;
        std::string expErr;
        if (!ExpandBtTemplates(doc, GetEffectiveDataDirectoryWide(), expanded, expErr)) {
            return json{{"ok", false}, {"valid", false}, {"error", expErr}, {"errors", json::array({expErr})}, {"warnings", json::array()}}.dump();
        }
        const std::string response = BehaviorTree::ValidateResponse(expanded.dump(), this, strict);
        const std::string unknown = UnknownTaskGraphTasks(expanded.value("root", json()));
        json result = json::parse(response, nullptr, false);
        if (unknown.empty() || !result.is_object() || !result.value("ok", false)) return response;
        const std::string unknownErr = "taskgraph names tasks that do not exist: " + unknown;
        result["ok"] = false;
        result["valid"] = false;
        result["error"] = unknownErr;
        result["errors"] = json::array({unknownErr});
        return result.dump();
    }
    return BehaviorTree::ValidateResponse(jsonText, this, strict);
}

std::string BtManager::Start(const std::string& jsonTextIn, bool paused, bool triage,
                             bool replace) {
    if (!paused) {
        engine_health::RunDueHealthProbes(engine_health::DefaultPath(),
                                          engine_health::NowEpochMs(),
                                          engine_health::LoadSettings());
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return StartLocked(jsonTextIn, paused, triage, replace);
}

std::string BtManager::StartLocked(const std::string& jsonTextIn, bool paused, bool triage,
                                   bool replace) {
    std::string err;

    // A tree with no "cwd" runs its exec/agent nodes in the working directory of whoever started it
    // (the origin recorded with SetBtOrigin). Without this, jobs inherited the core's own directory
    // (C:\WINDOWS\system32 when the core runs as a service-like process), and scripts that use
    // relative paths or git failed there.
    json expandedDoc;
    bool hasExpandedDoc = false;
    bool hasTriageOverride = false;
    bool triageOverrideValue = true;
    json def = json::parse(jsonTextIn, nullptr, false);
    {
        if (def.is_object()) {
            if (def.contains("id") && def["id"].is_string() &&
                !(def.contains("cwd") && def["cwd"].is_string() && !def["cwd"].get<std::string>().empty())) {
                json origin = json::parse(tqm_.BtOriginJson(def["id"].get<std::string>()), nullptr, false);
                if (origin.is_object() && origin.contains("cwd") && origin["cwd"].is_string() &&
                    !origin["cwd"].get<std::string>().empty()) {
                    def["cwd"] = origin["cwd"];
                }
            }
            std::string expErr;
            if (!ExpandBtTemplates(def, GetEffectiveDataDirectoryWide(), expandedDoc, expErr)) {
                return MakeErrorJson(expErr);
            }
            hasExpandedDoc = true;
        }
        const json& triageDoc = hasExpandedDoc ? expandedDoc : def;
        if (triageDoc.is_object() && triageDoc.contains("triage") &&
            triageDoc["triage"].is_boolean()) {
            hasTriageOverride = true;
            triageOverrideValue = triageDoc["triage"].get<bool>();
        }
    }

    std::vector<BtWarning> warnings;
    auto tree = std::make_unique<BehaviorTree>();
    const json& defDoc = hasExpandedDoc ? expandedDoc : def;
    if (!tree->LoadDefinitionJson(defDoc, this, err, &warnings)) {
        return MakeErrorJson(err);
    }

    if (defDoc.is_object()) {
        const std::string unknown = UnknownTaskGraphTasks(defDoc.value("root", json()));
        if (!unknown.empty()) return MakeErrorJson("taskgraph names tasks that do not exist: " + unknown);
    }

    const std::string btId = tree->Id();
    // A tree registered earlier with bt_register already owns a direction. Starting it must
    // promote that planned direction instead of creating a second one.
    std::string registeredDirectionId;
    // A planned card whose own `bt pause` held its queue: the queue is resumed here and reported.
    // It is paused again if the card cannot be started after all.
    bool cardResumedQueue = false;
    std::string cardQueueName;
    auto existing = trees_.find(btId);
    if (existing != trees_.end() && existing->second && existing->second->tree) {
        const std::string st = existing->second->tree->State();
        if (st == "running" || IsWaitDecisionState(st) || st == "paused") {
            return MakeErrorJson("behavior tree '" + btId + "' is already active");
        }
        if (std::string refusal = RestartRefusalLocked(*existing->second); !refusal.empty()) return refusal;
        if (st == "planned" && !existing->second->tree->DirectionId().empty()) {
            // Promoting a planned card starts its work: refuse before anything changes when its
            // queue is paused by someone else, and resume it when this tree's own pause holds it.
            if (std::string refusal = PrepareTreeQueueForRestartLocked(*existing->second, cardResumedQueue);
                !refusal.empty()) {
                return refusal;
            }
            if (cardResumedQueue) cardQueueName = existing->second->tree->TaskQueueName();
            registeredDirectionId = existing->second->tree->DirectionId();
        } else if (replace) {
            CancelQueuedJobsForTree(btId);
            std::string tqErr;
            tqm_.RemoveJobsForTree(btId, tqErr);
            if (!tqErr.empty()) {
                WriteAuditLog("BT_REPLACE_ERR", "remove jobs for '" + btId + "' failed: " + tqErr);
            }
            trees_.erase(existing);
            RemoveFileWide(GetBtStateFileWide(btId));
            RemoveFileWide(GetBtEventsFileWide(btId));
        }
    }

    bool effTriage = triage;
    if (effTriage && hasTriageOverride) effTriage = triageOverrideValue;

    std::string dirId;
    std::string dirErr;
    const std::string btTitle = tree->Summary().empty() ? btId : tree->Summary();
    const std::string dirToReuse =
        registeredDirectionId.empty() ? tree->DirectionId() : registeredDirectionId;
    if (!tqm_.EnsureBtDirection(btId, dirToReuse, tree->TaskId(), btTitle,
                                tqm_.BtOriginJson(btId), dirId, dirErr, effTriage)) {
        if (cardResumedQueue) {  // the queue was resumed for this card; the card did not start
            std::string tqErr;
            tqm_.TaskQueuePauseBy(cardQueueName, true, "bt:" + btId, tqErr);
        }
        return MakeErrorJson(dirErr);
    }
    tree->SetDirectionId(dirId);
    tree->SetTriage(effTriage);

    tree->SetJobRunner(this);
    tree->SetProber(this);
    tree->SetEngineHealth(this);
    {
        std::wstring btDir = PathJoinWide(GetBtDirectoryWide(), Utf8ToWide(SanitizeFileNameComponent(btId)));
        EnsureDirectoryWide(btDir);
        tree->SetResultsDir(WideToUtf8(btDir));
        tree->SetDataDir(WideToUtf8(GetEffectiveDataDirectoryWide()));
        if (hasExpandedDoc) {
            WriteFileAtomicWide(PathJoinWide(btDir, L"expanded.json"), expandedDoc.dump(2) + "\n");
        }
    }
    auto entry = std::make_unique<TreeEntry>();
    entry->tree = std::move(tree);
    TreeEntry* entryPtr = entry.get();
    trees_[btId] = std::move(entry);

    RemoveFileWide(GetBtEventsFileWide(btId));

    activeLaunchingQueueName_ = entryPtr->tree->TaskQueueName();
    entryPtr->tree->Start(NowEpochMs(), paused);
    activeLaunchingQueueName_.clear();
    if (paused) {
        // As Pause does: a queue that someone else already paused keeps its owner.
        if (!tqm_.TaskQueueIsPaused(entryPtr->tree->TaskQueueName())) {
            std::string tqErr;
            tqm_.TaskQueuePauseBy(entryPtr->tree->TaskQueueName(), true, "bt:" + btId, tqErr);
        }
    }

    PersistEntryLocked(*entryPtr);
    BumpStateRev();
    json resp = BuildTreeResponseJson(*entryPtr->tree, TreeView::Summary, tqm_);
    if (cardResumedQueue && resp.is_object()) {
        resp["resumedQueue"] = cardQueueName;
        resp["note"] = "task queue '" + cardQueueName + "' was paused by bt pause; resumed by this card run";
    }
    json warningArray = json::array();
    for (const auto& w : warnings) {
        json wj{{"path", w.path}, {"code", w.code},
                {"message", w.message}, {"suggestion", w.suggestion}};
        if (!w.alias.empty()) wj["alias"] = w.alias;
        warningArray.push_back(std::move(wj));
    }
    resp["warnings"] = std::move(warningArray);
    return resp.dump();
}

std::string BtManager::Restart(const std::string& id, bool paused) {
    if (!paused) {
        engine_health::RunDueHealthProbes(engine_health::DefaultPath(),
                                          engine_health::NowEpochMs(),
                                          engine_health::LoadSettings());
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        return MakeErrorJson("behavior tree not found: " + id);
    }
    const std::string st = it->second->tree->State();
    if (st == "running" || IsWaitDecisionState(st) || st == "paused") {
        return MakeErrorJson("behavior tree '" + id + "' is already active; cancel it before restarting");
    }

    const std::string defJson = it->second->tree->DefinitionJson();
    json def = json::parse(defJson, nullptr, false);
    if (def.is_discarded() || !def.is_object() || !def.contains("id") || !def.contains("root")) {
        return MakeErrorJson("failed to read behavior tree definition for restart: " + id);
    }
    const bool triage = it->second->tree->Triage();
    return StartLocked(defJson, paused, triage, true);
}

std::string BtManager::Wake(const std::string& id, const std::string& node) {
    engine_health::RunDueHealthProbes(engine_health::DefaultPath(),
                                      engine_health::NowEpochMs(),
                                      engine_health::LoadSettings());
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        return MakeErrorJson("behavior tree not found: " + id);
    }
    TreeEntry& entry = *it->second;
    int woken = 0;
    std::string err;
    activeLaunchingQueueName_ = entry.tree->TaskQueueName();
    bool ok = entry.tree->Wake(node, NowEpochMs(), woken, err);
    activeLaunchingQueueName_.clear();
    if (!ok) {
        return MakeErrorJson(err);
    }
    PersistEntryLocked(entry);
    BumpStateRev();
    timerCv_.notify_all();
    waitCv_.notify_all();
    json resp = BuildTreeResponseJson(*entry.tree, TreeView::Summary, tqm_);
    resp["woken"] = woken;
    return resp.dump();
}

int BtManager::WakeForEngine(const std::string& engine, const std::string& model) {
    std::lock_guard<std::mutex> lock(mutex_);
    int totalWoken = 0;
    const int64_t nowMs = NowEpochMs();
    for (auto& [id, entry] : trees_) {
        (void)id;
        if (!entry || !entry->tree || !entry->tree->HasWaitingForEngine()) continue;
        activeLaunchingQueueName_ = entry->tree->TaskQueueName();
        const int woken = entry->tree->OnEngineRecovered(engine, model, nowMs);
        activeLaunchingQueueName_.clear();
        if (woken > 0) {
            totalWoken += woken;
            PersistEntryLocked(*entry);
            BumpStateRev();
        }
    }
    timerCv_.notify_all();
    return totalWoken;
}

std::string BtManager::Register(const std::string& jsonTextIn, const std::string& taskId,
                                bool triage) {
    std::string err;
    std::lock_guard<std::mutex> lock(mutex_);

    if (taskId.empty()) {
        return MakeErrorJson("bt_register requires a task id");
    }
    nlohmann::json taskRec;
    if (!tqm_.TaskGet(taskId, taskRec)) {
        return MakeErrorJson("task not found: " + taskId);
    }
    if (tqm_.TaskState(taskId).value("state", std::string()) == "closed") {
        return MakeErrorJson("task '" + taskId + "' is closed");
    }
    if (!tqm_.ValidateTaskActive(taskId, err)) {
        return MakeErrorJson(err);
    }

    json def = json::parse(jsonTextIn, nullptr, false);
    if (!def.is_object()) {
        return MakeErrorJson("BT definition must be a JSON object");
    }
    def["taskId"] = taskId;
    const std::string jsonText = def.dump();

    std::vector<std::string> lintErrors;
    std::vector<BtWarning> warnings;
    BehaviorTree::ValidateJson(jsonText, this, lintErrors, warnings);
    if (!lintErrors.empty()) {
        return MakeErrorJson(lintErrors.front());
    }

    auto tree = std::make_unique<BehaviorTree>();
    if (!tree->LoadDefinition(jsonText, this, err)) {
        return MakeErrorJson(err);
    }

    const std::string btId = tree->Id();
    auto existing = trees_.find(btId);
    if (existing != trees_.end() && existing->second && existing->second->tree) {
        const std::string st = existing->second->tree->State();
        if (st == "running" || IsWaitDecisionState(st) || st == "paused") {
            return MakeErrorJson("behavior tree '" + btId + "' is already active");
        }
    }

    bool effTriage = triage;
    if (effTriage && def.contains("triage") && def["triage"].is_boolean()) {
        effTriage = def["triage"].get<bool>();
    }

    std::string dirId;
    std::string dirErr;
    const std::string btTitle = tree->Summary().empty() ? btId : tree->Summary();
    if (!tqm_.EnsureBtDirection(btId, tree->DirectionId(), taskId, btTitle,
                                tqm_.BtOriginJson(btId), dirId, dirErr, effTriage)) {
        return MakeErrorJson(dirErr);
    }
    tree->SetDirectionId(dirId);
    tree->SetTriage(effTriage);

    tree->SetJobRunner(this);
    tree->SetProber(this);
    tree->SetEngineHealth(this);
    {
        std::wstring btDir = PathJoinWide(GetBtDirectoryWide(), Utf8ToWide(SanitizeFileNameComponent(btId)));
        EnsureDirectoryWide(btDir);
        tree->SetResultsDir(WideToUtf8(btDir));
    }
    tree->MarkPlanned(NowEpochMs());

    RemoveFileWide(GetBtEventsFileWide(btId));
    auto entry = std::make_unique<TreeEntry>();
    entry->tree = std::move(tree);
    TreeEntry* entryPtr = entry.get();
    trees_[btId] = std::move(entry);

    // Persist a planned state (no Start/Tick, no jobs) and make the direction reflect it.
    tqm_.SetDirectionBtState(btId, "planned", "", dirId);
    PersistEntryLocked(*entryPtr);
    BumpStateRev();

    json resp = {
        {"ok", true},
        {"id", btId},
        {"directionId", dirId},
        {"taskId", taskId},
        {"state", "planned"}
    };
    json warningArray = json::array();
    for (const auto& w : warnings) {
        json wj{{"path", w.path}, {"code", w.code},
                {"message", w.message}, {"suggestion", w.suggestion}};
        if (!w.alias.empty()) wj["alias"] = w.alias;
        warningArray.push_back(std::move(wj));
    }
    resp["warnings"] = std::move(warningArray);
    return resp.dump();
}

std::string BtManager::Get(const std::string& id, bool compact) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        return MakeErrorJson("behavior tree not found: " + id);
    }
    return BuildTreeResponseJson(*it->second->tree, compact ? TreeView::Summary : TreeView::Full, tqm_).dump();
}

std::string BtManager::List() {
    std::lock_guard<std::mutex> lock(mutex_);
    json arr = json::array();
    for (const auto& [id, entry] : trees_) {
        (void)id;
        if (!entry || !entry->tree) continue;
        const BehaviorTree& t = *entry->tree;
        json item;
        item["id"] = t.Id();
        if (!t.DirectionId().empty()) item["directionId"] = t.DirectionId();
        item["summary"] = t.Summary();
        item["intent"] = t.Intent();
        item["state"] = t.State();
        if (!t.Detail().empty()) item["detail"] = t.Detail();
        item["version"] = t.Version();
        item["nodeRuns"] = t.NodeRuns();
        item["taskqueue"] = t.TaskQueueName();
        item["pendingEstimateSec"] = t.PendingEstimateSec();
        item["createdAt"] = t.CreatedAt();
        item["updatedAt"] = t.UpdatedAt();
        arr.push_back(std::move(item));
    }
    json out;
    out["ok"] = true;
    out["trees"] = std::move(arr);
    return out.dump();
}

void BtManager::CollectTriageSnapshot(json& outBtStates, json& outBtFailures) const {
    outBtStates = json::object();
    outBtFailures = json::array();
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [key, entry] : trees_) {
        (void)key;
        if (!entry || !entry->tree) continue;
        const BehaviorTree& tree = *entry->tree;
        const std::string btId = tree.Id();
        if (btId.empty()) continue;
        const std::string state = tree.State();
        outBtStates[btId] = state;
        // A succeeded tree has no escalation left to report, so its nodes are not walked.
        if (state == "succeeded") continue;
        // Walks the in-memory nodes; no state document is built or parsed.
        tree.CollectFailedEscalations(outBtFailures);
    }
}

std::string BtManager::StatusDigest(bool brief, int maxItems) {
    if (maxItems < 1) maxItems = 1;
    if (maxItems > 100) maxItems = 100;
    std::lock_guard<std::mutex> lock(mutex_);
    json rows = json::array();
    std::vector<std::pair<std::string, json>> ordered;
    int active = 0;
    int waiting = 0;
    int running = 0;
    int planned = 0;
    for (const auto& [id, entry] : trees_) {
        (void)id;
        if (!entry || !entry->tree) continue;
        const BehaviorTree& tree = *entry->tree;
        const std::string state = tree.State();
        if (state == "planned") ++planned;
        if (state == "succeeded" || state == "failed" || state == "cancelled") continue;
        ++active;
        if (IsWaitDecisionState(state)) ++waiting;
        if (state == "running") ++running;

        json item;
        item["id"] = tree.Id();
        if (!tree.TaskId().empty()) item["task_id"] = tree.TaskId();
        if (!tree.DirectionId().empty()) item["direction_id"] = tree.DirectionId();
        item["state"] = state;
        item["summary"] = brief ? CompactOneLine(tree.Summary(), 120) : tree.Summary();
        if (!tree.Detail().empty())
            item["detail"] = brief ? CompactOneLine(tree.Detail(), 160) : tree.Detail();
        item["version"] = tree.Version();
        item["node_runs"] = tree.NodeRuns();
        item["updated_at"] = tree.UpdatedAt();
        if (!brief) item["pending_estimate_sec"] = tree.PendingEstimateSec();

        std::string currentNode;
        std::vector<std::string> runningNodes;
        tree.RunningNodeKeys(currentNode, runningNodes);
        if (!currentNode.empty()) item["current_node"] = currentNode;
        if (!runningNodes.empty()) {
            json nodes = json::array();
            for (size_t i = 0; i < runningNodes.size() && i < 5; ++i) nodes.push_back(runningNodes[i]);
            item["running_nodes"] = std::move(nodes);
        }
        ordered.emplace_back(tree.UpdatedAt(), std::move(item));
    }
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first > b.first;
        return a.second.value("id", std::string()) > b.second.value("id", std::string());
    });
    int truncated = 0;
    for (size_t i = 0; i < ordered.size(); ++i) {
        if (i < static_cast<size_t>(maxItems)) rows.push_back(ordered[i].second);
        else ++truncated;
    }
    json out;
    out["ok"] = true;
    out["brief"] = brief;
    out["trees"] = std::move(rows);
    out["counts"] = {{"active", active}, {"running", running}, {"waiting", waiting},
                     {"planned", planned}};
    out["truncated"] = truncated;
    return out.dump();
}

std::string BtManager::Wait(const std::string& id, uint64_t sinceVersion, int timeoutMs, bool compact,
                            int64_t sinceEventSeq) {
    uint64_t startTick = GetNowTickMs();
    bool timedOut = false;
    uint64_t startEventSeq = 0;
    bool capturedEventSeq = false;
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopped_.load()) {
        auto it = trees_.find(id);
        if (it == trees_.end() || !it->second || !it->second->tree) {
            return MakeErrorJson("behavior tree not found: " + id);
        }
        const BehaviorTree& tree = *it->second->tree;
        if (!capturedEventSeq) {
            startEventSeq = tree.LastEventSeq();
            capturedEventSeq = true;
        }
        const std::string st = tree.State();
        const uint64_t ver = tree.Version();

        const bool isTerminal = (st == "succeeded" || st == "failed" || st == "cancelled");
        const bool isWaiting = (IsWaitDecisionState(st) || st == "paused");
        if (isTerminal) break;
        if (isWaiting && ver != sinceVersion) break;

        if (timeoutMs >= 0) {
            int64_t elapsed = static_cast<int64_t>(GetNowTickMs() - startTick);
            if (elapsed >= timeoutMs) { timedOut = true; break; }
            const int64_t remain = timeoutMs - elapsed;
            waitCv_.wait_for(lock, std::chrono::milliseconds(remain));
        } else {
            waitCv_.wait(lock);
        }
    }

    auto it = trees_.find(id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        return MakeErrorJson("behavior tree not found: " + id);
    }
    const BehaviorTree& tree = *it->second->tree;
    const uint64_t baseSeq = sinceEventSeq >= 0 ? static_cast<uint64_t>(sinceEventSeq)
                                                : startEventSeq;
    const std::vector<BtEvent> changes = tree.GetEventsSince(baseSeq);
    const size_t limit = 50;
    const size_t first = changes.size() > limit ? changes.size() - limit : 0;
    json events = json::array();
    for (size_t i = first; i < changes.size(); ++i) events.push_back(BtEventToJson(changes[i]));

    if (timedOut) {
        // Nothing for the caller to act on: keep the reply small so a supervisor
        // LLM that loops on bt_wait does not pay for the whole tree every poll.
        // bt_get returns the full tree when it is actually needed.
        json out;
        out["ok"] = true;
        out["id"] = tree.Id();
        out["state"] = tree.State();
        if (!tree.Detail().empty()) out["detail"] = tree.Detail();
        out["version"] = tree.Version();
        out["nodeRuns"] = tree.NodeRuns();
        out["eventSeq"] = tree.LastEventSeq();
        out["changes"] = std::move(events);
        out["timedOut"] = true;
        out["hint"] = "Still running; call bt_wait again with this version. Use bt_get for node details.";
        return out.dump();
    }
    json out = BuildTreeResponseJson(tree, compact ? TreeView::Summary : TreeView::TrimmedVars, tqm_);
    out["eventSeq"] = tree.LastEventSeq();
    out["changes"] = std::move(events);
    if (first > 0) out["changesTruncated"] = first;
    return out.dump();
}

std::string BtManager::WaitMany(const std::vector<std::string>& idsIn, const std::string& taskqueue,
                                const std::map<std::string, uint64_t>& since, int timeoutMs,
                                bool compact) {
    auto isTerminalState = [](const std::string& st) {
        return st == "succeeded" || st == "failed" || st == "cancelled";
    };
    auto isWaitingState = [](const std::string& st) {
        return IsWaitDecisionState(st) || st == "paused";
    };
    auto sinceOf = [&since](const std::string& id) -> std::pair<bool, uint64_t> {
        auto it = since.find(id);
        if (it == since.end()) return {false, 0};
        return {true, it->second};
    };
    auto isReady = [&](const BehaviorTree& tree) {
        const std::string st = tree.State();
        const auto [seen, ver] = sinceOf(tree.Id());
        if (isTerminalState(st)) return !seen || ver != tree.Version();
        if (isWaitingState(st)) return tree.Version() != ver;
        return false;
    };

    const uint64_t startTick = GetNowTickMs();
    std::unique_lock<std::mutex> lock(mutex_);

    // Fix the set of trees before waiting; trees started later are left to the next call.
    std::vector<std::string> ids;
    if (idsIn.empty()) {
        for (const auto& [id, entry] : trees_) {
            if (!entry || !entry->tree) continue;
            const BehaviorTree& t = *entry->tree;
            if (!taskqueue.empty() && t.TaskQueueName() != taskqueue) continue;
            // A tree already finished is left out unless the caller saw it before it finished
            // (it is in since at another version): that finish is news and must be reported.
            if (isTerminalState(t.State()) && !(sinceOf(id).first && isReady(t))) continue;
            ids.push_back(id);
        }
    } else {
        for (const auto& id : idsIn) {
            if (id.empty()) continue;
            if (!taskqueue.empty()) {
                auto it = trees_.find(id);
                if (it != trees_.end() && it->second && it->second->tree &&
                    it->second->tree->TaskQueueName() != taskqueue) continue;
            }
            ids.push_back(id);
        }
    }

    bool timedOut = false;
    while (!stopped_.load()) {
        bool anyReady = false;
        bool anyAlive = false;
        for (const auto& id : ids) {
            auto it = trees_.find(id);
            if (it == trees_.end() || !it->second || !it->second->tree) continue;
            anyAlive = true;
            if (isReady(*it->second->tree)) { anyReady = true; break; }
        }
        if (anyReady || !anyAlive) break;
        if (timeoutMs >= 0) {
            const int64_t elapsed = static_cast<int64_t>(GetNowTickMs() - startTick);
            if (elapsed >= timeoutMs) { timedOut = true; break; }
            waitCv_.wait_for(lock, std::chrono::milliseconds(timeoutMs - elapsed));
        } else {
            waitCv_.wait(lock);
        }
    }

    json ready = json::array();
    json others = json::array();
    json missing = json::array();
    for (const auto& id : ids) {
        auto it = trees_.find(id);
        if (it == trees_.end() || !it->second || !it->second->tree) {
            missing.push_back(id);
            continue;
        }
        const BehaviorTree& tree = *it->second->tree;
        if (isReady(tree)) {
            json item = BuildTreeResponseJson(tree, compact ? TreeView::Summary : TreeView::TrimmedVars, tqm_);
            item.erase("ok");
            item["reason"] = tree.State();
            item["eventSeq"] = tree.LastEventSeq();
            ready.push_back(std::move(item));
        } else {
            json item;
            item["id"] = tree.Id();
            item["state"] = tree.State();
            item["version"] = tree.Version();
            others.push_back(std::move(item));
        }
    }

    json out;
    out["ok"] = true;
    out["timedOut"] = timedOut;
    out["ready"] = std::move(ready);
    out["others"] = std::move(others);
    out["missing"] = std::move(missing);
    if (ids.empty()) out["hint"] = "No behavior trees to wait on.";
    else if (timedOut) out["hint"] = "Nothing changed; call bt_wait_many again with since built from others.";
    return out.dump();
}

std::string BtManager::Resume(const std::string& id,
                              const std::string& node,
                              const std::string& answer,
                              const std::string& rationale,
                              const std::string& varsJson) {
    engine_health::RunDueHealthProbes(engine_health::DefaultPath(),
                                      engine_health::NowEpochMs(),
                                      engine_health::LoadSettings());
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        return MakeErrorJson("behavior tree not found: " + id);
    }

    std::map<std::string, std::string> extraVars;
    if (!varsJson.empty()) {
        json vj = json::parse(varsJson, nullptr, false);
        if (vj.is_discarded() || !vj.is_object()) {
            return MakeErrorJson("varsJson must be a JSON object");
        }
        for (auto vit = vj.begin(); vit != vj.end(); ++vit) {
            if (vit.value().is_string()) extraVars[vit.key()] = vit.value().get<std::string>();
            else extraVars[vit.key()] = vit.value().dump();
        }
    }

    TreeEntry& entry = *it->second;
    std::string err;
    if (answer == "takeover") {
        json taken;
        if (TakeOverCardLocked(entry, node, rationale, extraVars, taken)) return taken.dump();
    }
    // Same guard as Retry/CardRun: a queue paused by someone else must not hold the answer job.
    bool resumedQueue = false;
    const std::string queue = entry.tree->TaskQueueName();
    if (std::string refusal = PrepareTreeQueueForRestartLocked(entry, resumedQueue); !refusal.empty()) {
        return refusal;
    }
    activeLaunchingQueueName_ = queue;
    bool ok = entry.tree->Resume(node, answer, rationale, extraVars, NowEpochMs(), err);
    activeLaunchingQueueName_.clear();
    if (!ok) {
        if (resumedQueue) {
            std::string tqErr;
            tqm_.TaskQueuePauseBy(queue, true, "bt:" + entry.tree->Id(), tqErr);
        }
        return MakeErrorJson(err);
    }

    PersistEntryLocked(entry);
    BumpStateRev();
    // Task log (100-3): record escalation answer on the BT's task if it has a record.
    if (!entry.tree->TaskId().empty()) {
        std::string text = answer;
        if (!rationale.empty()) {
            text += (text.empty() ? "" : ": ") + rationale;
        }
        tqm_.TaskLog(entry.tree->TaskId(), "escalate_answered", "", entry.tree->Id(), text, "");
    }
    json resp = json::parse(BuildTreeResponseJson(*entry.tree, TreeView::Summary, tqm_).dump(), nullptr, false);
    if (resumedQueue && resp.is_object()) {
        resp["resumedQueue"] = queue;
        resp["note"] = "task queue '" + queue + "' was paused by bt pause; resumed by this resume";
        return resp.dump();
    }
    return BuildTreeResponseJson(*entry.tree, TreeView::Summary, tqm_).dump();
}

bool BtManager::TakeOverCardLocked(TreeEntry& entry, const std::string& node, const std::string& rationale,
                                   const std::map<std::string, std::string>& extraVars, json& out) {
    BehaviorTree& tree = *entry.tree;
    json record;
    if (tree.DirectionId().empty() || !tqm_.DirectionGet(tree.DirectionId(), record) ||
        !record.contains("card") || !record["card"].is_object() ||
        (record.contains("closed") && record["closed"].is_object())) {
        return false;
    }
    std::string err;
    // Checked first: after TakeOver the tree has ended, so nothing may refuse the answer any more.
    if (!DirectionStore::ValidateSize("rationale", rationale, DirectionStore::kReasonMaxBytes, err) ||
        !tree.TakeOver(node, rationale, extraVars, NowEpochMs(), err)) {
        out = json{{"ok", false}, {"error", err}};
        return true;
    }
    // The card is marked before the ended tree is saved, so nobody sees it as cancelled in between.
    bool isCard = false;
    tqm_.DirectionTakeOverStarted(tree.DirectionId(), rationale, "supervisor", isCard, err);
    PersistEntryLocked(entry);
    BumpStateRev();
    CancelQueuedJobsForTree(tree.Id());
    if (!tree.TaskId().empty()) {
        tqm_.TaskLog(tree.TaskId(), "escalate_answered", "", tree.Id(), "takeover: " + rationale, "");
    }
    if (!isCard || !err.empty()) {
        out = json{{"ok", false},
                   {"error", "the tree is cancelled, but the card could not be marked as taken over" +
                                 (err.empty() ? std::string() : ": " + err)}};
        return true;
    }
    out = BuildTreeResponseJson(tree, TreeView::Summary, tqm_);
    out["takenOver"] = true;
    out["note"] = "The card is yours and shows running. When the work is done: hancho-cli direction close " +
                  tree.DirectionId() + " --result succeeded|failed --reason \"...\"";
    return true;
}

bool BtManager::IsClosedCard(const std::string& directionId) const {
    json record;
    return !directionId.empty() && tqm_.DirectionGet(directionId, record) && record.is_object() &&
           record.contains("card") && record["card"].is_object() &&
           record.contains("closed") && record["closed"].is_object();
}

void BtManager::EndTreeOfClosedCard(const std::string& directionId) {
    if (!IsClosedCard(directionId)) return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [id, entry] : trees_) {
        (void)id;
        if (!entry || !entry->tree || entry->tree->DirectionId() != directionId) continue;
        const std::string& state = entry->tree->State();
        if (IsTerminalTreeState(state) || state == "planned") continue;
        const std::string before = state;  // a copy: the cancel changes the state
        CancelTreeLocked(*entry);
        LogClosedCardLocked(*entry, "closed_card_tree_ended", "ended the tree on card close; it was " + before);
    }
}

void BtManager::LogClosedCardLocked(const TreeEntry& entry, const std::string& kind,
                                    const std::string& what) const {
    const std::string dirId = entry.tree->DirectionId();
    json record;
    tqm_.DirectionGet(dirId, record);
    const json closed = record.is_object() && record.contains("closed") && record["closed"].is_object()
                            ? record["closed"] : json::object();
    const std::string result = closed.value("result", std::string());
    const std::string at = closed.value("at", std::string());
    std::string category = kind;
    std::transform(category.begin(), category.end(), category.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    WriteAuditLog(category, "bt=" + entry.tree->Id() + " direction=" + dirId +
                                " task=" + (entry.tree->TaskId().empty() ? "-" : entry.tree->TaskId()) +
                                " closed_result=" + result + " closed_at=\"" + at + "\" detail=\"" +
                                JsonEscape(what) + "\"");
    const json extra = {{"directionId", dirId}, {"closedResult", result}, {"closedAt", at}};
    tqm_.TaskLog(entry.tree->TaskId(), kind, "", entry.tree->Id(), what, "", &extra);
}

std::string BtManager::RestartRefusalLocked(const TreeEntry& entry) const {
    const std::string dirId = entry.tree->DirectionId();
    if (IsClosedCard(dirId)) {
        LogClosedCardLocked(entry, "closed_card_restart_refused",
                            "refused to start work again; the tree is " + entry.tree->State());
        return MakeErrorJson("restart refused: the card is closed. Reopen it first: hancho-cli direction reopen " +
                             dirId + " --reason \"...\"");
    }
    const std::string by = tqm_.DirectionTakenOverBy(dirId);
    if (by.empty()) return "";
    return MakeErrorJson("restart refused: the card is taken over by " + by +
                         ". Close it first: hancho-cli direction close " + dirId +
                         " --result failed --reason \"...\"");
}

std::string BtManager::PrepareTreeQueueForRestartLocked(TreeEntry& entry, bool& resumed) {
    resumed = false;
    // The worker must not start again on what the supervisor is working on.
    if (std::string refusal = RestartRefusalLocked(entry); !refusal.empty()) return refusal;
    const std::string queue = entry.tree->TaskQueueName();
    if (!tqm_.TaskQueueIsPaused(queue)) return "";
    const std::string pausedBy = tqm_.TaskQueuePausedBy(queue);
    const std::string ownBy = "bt:" + entry.tree->Id();
    if (pausedBy != ownBy) {
        const std::string who = pausedBy.empty() ? std::string("someone else") : pausedBy;
        return MakeErrorJson("restart refused: task queue '" + queue + "' is paused by " + who +
                             ". Resume it first: hancho-cli taskqueue resume " + queue);
    }
    std::string tqErr;
    tqm_.TaskQueuePause(queue, false, tqErr);
    if (!tqErr.empty() || tqm_.TaskQueueIsPaused(queue)) {
        return MakeErrorJson("restart refused: task queue '" + queue +
                             "' could not be resumed. Resume it with: hancho-cli taskqueue resume " + queue);
    }
    resumed = true;
    return "";
}

std::string BtManager::Retry(const std::string& id,
                             const std::string& fromNode,
                             bool resetCounters) {
    engine_health::RunDueHealthProbes(engine_health::DefaultPath(),
                                      engine_health::NowEpochMs(),
                                      engine_health::LoadSettings());
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        return MakeErrorJson("behavior tree not found: " + id);
    }

    TreeEntry& entry = *it->second;
    std::string err;
    // Refuse before the queue is touched: resuming a queue starts work, and a refused retry must
    // leave a queue that `bt pause` stopped paused.
    if (!entry.tree->CheckRetryFrom(fromNode, resetCounters, err)) {
        return MakeErrorJson(err);
    }
    const std::string queue = entry.tree->TaskQueueName();
    // A paused queue would hold the retried job as "pending" with no visible cause.
    // The shared guard resumes it only when this tree's own `bt pause` paused it.
    bool resumedQueue = false;
    if (std::string refusal = PrepareTreeQueueForRestartLocked(entry, resumedQueue); !refusal.empty()) {
        return refusal;
    }
    activeLaunchingQueueName_ = queue;
    bool ok = entry.tree->Retry(fromNode, resetCounters, NowEpochMs(), err);
    activeLaunchingQueueName_.clear();
    if (!ok) {
        if (resumedQueue) {
            // Retry failed after the queue was resumed: restore the pause this tree owns.
            std::string tqErr;
            tqm_.TaskQueuePauseBy(queue, true, "bt:" + entry.tree->Id(), tqErr);
        }
        return MakeErrorJson(err);
    }

    PersistEntryLocked(entry);
    BumpStateRev();
    json resp = json::parse(BuildTreeResponseJson(*entry.tree, TreeView::Summary, tqm_).dump(), nullptr, false);
    if (resumedQueue && resp.is_object()) {
        resp["resumedQueue"] = queue;
        resp["note"] = "task queue '" + queue + "' was paused by bt pause; resumed by this retry";
    }
    return resp.is_object() ? resp.dump() : BuildTreeResponseJson(*entry.tree, TreeView::Summary, tqm_).dump();
}

std::string BtManager::Update(const std::string& id,
                              const std::string& node,
                              const std::string& jsonText) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        return MakeErrorJson("behavior tree not found: " + id);
    }

    TreeEntry& entry = *it->second;
    std::string err;
    if (!entry.tree->UpdateDefinition(jsonText, node, NowEpochMs(), err)) {
        return MakeErrorJson(err);
    }

    PersistEntryLocked(entry);
    BumpStateRev();
    return BuildTreeResponseJson(*entry.tree, TreeView::Summary, tqm_).dump();
}

std::string BtManager::Update(const std::string& id,
                              const std::string& jsonText) {
    return Update(id, "", jsonText);
}

std::string BtManager::Append(const std::string& id,
                              const std::string& parentNode,
                              const std::string& nodeJsonText) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        return MakeErrorJson("behavior tree not found: " + id);
    }
    TreeEntry& entry = *it->second;
    std::string err;
    if (!entry.tree->AppendNode(parentNode, nodeJsonText, NowEpochMs(), err)) {
        return MakeErrorJson(err);
    }
    PersistEntryLocked(entry);
    BumpStateRev();
    return BuildTreeResponseJson(*entry.tree, TreeView::Summary, tqm_).dump();
}

std::string BtManager::InsertAfter(const std::string& id,
                                   const std::string& afterNode,
                                   const std::string& nodeJsonText) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        return MakeErrorJson("behavior tree not found: " + id);
    }
    TreeEntry& entry = *it->second;
    std::string err;
    if (!entry.tree->InsertNodeAfter(afterNode, nodeJsonText, NowEpochMs(), err)) {
        return MakeErrorJson(err);
    }
    PersistEntryLocked(entry);
    BumpStateRev();
    return BuildTreeResponseJson(*entry.tree, TreeView::Summary, tqm_).dump();
}

std::string BtManager::ReplaceNode(const std::string& id,
                                   const std::string& node,
                                   const std::string& nodeJsonText) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        return MakeErrorJson("behavior tree not found: " + id);
    }
    TreeEntry& entry = *it->second;
    std::string err;
    if (!entry.tree->ReplaceNode(node, nodeJsonText, NowEpochMs(), err)) {
        return MakeErrorJson(err);
    }
    PersistEntryLocked(entry);
    BumpStateRev();
    return BuildTreeResponseJson(*entry.tree, TreeView::Summary, tqm_).dump();
}

std::string BtManager::Prune(const std::string& id,
                             const std::string& node) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        return MakeErrorJson("behavior tree not found: " + id);
    }
    TreeEntry& entry = *it->second;
    std::string err;
    if (!entry.tree->PruneNode(node, NowEpochMs(), err)) {
        return MakeErrorJson(err);
    }
    PersistEntryLocked(entry);
    BumpStateRev();
    return BuildTreeResponseJson(*entry.tree, TreeView::Summary, tqm_).dump();
}

std::string BtManager::Cancel(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        return MakeErrorJson("behavior tree not found: " + id);
    }

    TreeEntry& entry = *it->second;
    CancelTreeLocked(entry);
    return BuildTreeResponseJson(*entry.tree, TreeView::Summary, tqm_).dump();
}

void BtManager::CancelTreeLocked(TreeEntry& entry) {
    entry.tree->Cancel(NowEpochMs());
    PersistEntryLocked(entry);
    BumpStateRev();
    // The tree drops its active jobs itself; any other queued/provisional jobs that still
    // point at this tree have to be cancelled here or they would stay pending forever.
    CancelQueuedJobsForTree(entry.tree->Id());
}

std::string BtManager::Remove(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        return MakeErrorJson("behavior tree not found: " + id);
    }
    const std::string btId = it->second->tree->Id();
    // Stop any running work first so no process is left untracked.
    it->second->tree->Cancel(NowEpochMs());
    // The direction caches the tree's state, and that cache outlives the state file removed below.
    // Record the cancellation now, or the direction would stay "running" after the tree is gone.
    tqm_.SetDirectionBtState(btId, it->second->tree->State(), it->second->tree->Detail(),
                             it->second->tree->DirectionId());
    CancelQueuedJobsForTree(btId);
    // Drop the tree's jobs from the queues too, so its rows leave the task list.
    std::string tqErr;
    tqm_.RemoveJobsForTree(btId, tqErr);
    if (!tqErr.empty()) {
        WriteAuditLog("BT_REMOVE_ERR", "remove jobs for '" + btId + "' failed: " + tqErr);
    }
    trees_.erase(it);
    activeTreeIds_.erase(btId);
    RemoveFileWide(GetBtStateFileWide(btId));
    RemoveFileWide(GetBtEventsFileWide(btId));
    BumpStateRev();
    waitCv_.notify_all();
    timerCv_.notify_all();
    return "{\"ok\":true,\"id\":\"" + JsonEscape(btId) + "\"}";
}

std::string BtManager::Pause(const std::string& id, bool paused) {
    if (!paused) {
        engine_health::RunDueHealthProbes(engine_health::DefaultPath(),
                                          engine_health::NowEpochMs(),
                                          engine_health::LoadSettings());
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = trees_.find(id);
    if (it == trees_.end() || !it->second || !it->second->tree) {
        return MakeErrorJson("behavior tree not found: " + id);
    }

    TreeEntry& entry = *it->second;
    std::string err;
    activeLaunchingQueueName_ = entry.tree->TaskQueueName();
    bool ok = entry.tree->SetPaused(paused, NowEpochMs(), err);
    activeLaunchingQueueName_.clear();
    if (!ok) {
        return MakeErrorJson(err);
    }

    std::string tqErr;
    const std::string queue = entry.tree->TaskQueueName();
    if (paused) {
        // Record "bt:<id>" only for a queue that was running before this pause: a queue that
        // someone else had already paused keeps its owner and stays theirs to resume.
        if (!tqm_.TaskQueueIsPaused(queue)) {
            tqm_.TaskQueuePauseBy(queue, true, "bt:" + entry.tree->Id(), tqErr);
        }
    } else {
        // Resume only a queue that this tree's own pause stopped.
        const std::string pausedBy = tqm_.TaskQueuePausedBy(queue);
        if (pausedBy.empty() || pausedBy == "bt:" + entry.tree->Id()) {
            tqm_.TaskQueuePause(queue, false, tqErr);
        }
    }

    PersistEntryLocked(entry);
    BumpStateRev();
    return BuildTreeResponseJson(*entry.tree, TreeView::Summary, tqm_).dump();
}

namespace {

void ReplaceAllInString(std::string& s, const std::string& from, const std::string& to) {
    if (from.empty()) return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

// Returns false when the node must be dropped from the card BT (a build/test step whose
// parameter is empty). The caller drops a wrapper (e.g. a catch) whose child is dropped too.
bool ApplyCardParamsToNode(nlohmann::json& node,
                           const std::string& cardNumber,
                           const std::string& cardTitle,
                           const std::string& cardBody,
                           const nlohmann::json& effectiveParams) {
    if (!node.is_object()) return true;
    const std::string type = node.value("type", std::string());
    const std::string id = node.value("id", std::string());

    if ((type == "exec" || type == "job") && id == "build") {
        const std::string buildCmd = effectiveParams.value("build", std::string());
        if (buildCmd.empty()) return false;
        node["command"] = buildCmd;
        ApplyBuildResourceWriteToStep(node, effectiveParams);
        ApplyCardStepTimeout(node, "build", effectiveParams);
        return true;
    }
    if ((type == "exec" || type == "job") && id == "test") {
        const std::string testCmd = effectiveParams.value("test", std::string());
        if (testCmd.empty()) return false;
        node["command"] = testCmd;
        ApplyBuildResourceWriteToStep(node, effectiveParams);
        ApplyCardStepTimeout(node, "test", effectiveParams);
        return true;
    }

    if (node.contains("summary") && node["summary"].is_string()) {
        std::string s = node["summary"].get<std::string>();
        ReplaceAllInString(s, "<card summary>", cardTitle);
        ReplaceAllInString(s, "<task summary>", cardTitle);
        node["summary"] = s;
    }

    if ((type == "agent" || type == "worker") && id == "impl") {
        std::string prompt = node.value("prompt", std::string());
        if (prompt.find("<card body>") != std::string::npos) {
            ReplaceAllInString(prompt, "<card body>", cardBody);
        } else if (prompt.find("<agent prompt>") != std::string::npos) {
            ReplaceAllInString(prompt, "<agent prompt>", cardBody);
        } else if (prompt.find("<worker prompt>") != std::string::npos) {
            ReplaceAllInString(prompt, "<worker prompt>", cardBody);
        } else {
            prompt = cardBody;
        }
        node["prompt"] = prompt;

        bool fallbackToList = LoadAppConfig().autoFallbackAgentList;
        if (effectiveParams.contains("fallbackToAgentList") &&
            effectiveParams["fallbackToAgentList"].is_boolean()) {
            fallbackToList = effectiveParams["fallbackToAgentList"].get<bool>();
        }

        nlohmann::json resolvedEngines = nlohmann::json::array();
        std::set<std::pair<std::string, std::string>> seenEngines;

        if (effectiveParams.contains("engines") && effectiveParams["engines"].is_array()) {
            for (const auto& item : effectiveParams["engines"]) {
                if (!item.is_object()) continue;
                if (!item.contains("engine") || !item["engine"].is_string() ||
                    !item.contains("model") || !item["model"].is_string()) {
                    continue;
                }
                const std::string eng = item["engine"].get<std::string>();
                const std::string mod = item["model"].get<std::string>();
                if (eng.empty() || mod.empty()) continue;
                if (seenEngines.insert({eng, mod}).second) {
                    resolvedEngines.push_back(item);
                }
            }
        }

        if (resolvedEngines.empty() || fallbackToList) {
            llm::Config llmCfg;
            std::string llmErr;
            if (llm::Load(llm::DefaultPath(), llmCfg, llmErr)) {
                for (const auto& e : llm::Usable(llmCfg, llm::kWorker)) {
                    if (e.engine.empty() || e.model.empty()) continue;
                    if (seenEngines.insert({e.engine, e.model}).second) {
                        resolvedEngines.push_back({{"engine", e.engine}, {"model", e.model}});
                    }
                }
            }
        }

        const size_t engineCount = resolvedEngines.size();
        if (engineCount > 0) {
            node["engines"] = std::move(resolvedEngines);
        } else {
            node.erase("engines");
        }
        node["fallbackToAgentList"] = fallbackToList;

        if (!fallbackToList && engineCount < 2) {
            node.erase("switchEngineOn");
        }
    }

    if (type == "escalate") {
        node["question"] = "Card " + cardNumber + " (" + cardTitle + ") failed. What should the supervisor decide?";
    }

    if (node.contains("child") && node["child"].is_object()) {
        if (!ApplyCardParamsToNode(node["child"], cardNumber, cardTitle, cardBody, effectiveParams)) {
            // The wrapped step was dropped, so this wrapper has nothing to run.
            return false;
        }
    }

    if (node.contains("children") && node["children"].is_array()) {
        nlohmann::json filtered = nlohmann::json::array();
        for (auto& ch : node["children"]) {
            if (!ch.is_object()) continue;
            if (!ApplyCardParamsToNode(ch, cardNumber, cardTitle, cardBody, effectiveParams)) continue;
            filtered.push_back(std::move(ch));
        }
        node["children"] = std::move(filtered);
    }
    return true;
}

// Returns the first exec/job command that still holds a placeholder, or empty when none does.
std::string FindUnfilledBuildOrTestCommand(const nlohmann::json& node) {
    if (!node.is_object()) return std::string();
    const std::string type = node.value("type", std::string());
    if (type == "exec" || type == "job") {
        const std::string cmd = node.value("command", std::string());
        if (cmd == "<build command>" || cmd == "<test command>") return cmd;
    }
    if (node.contains("child")) {
        std::string found = FindUnfilledBuildOrTestCommand(node["child"]);
        if (!found.empty()) return found;
    }
    if (node.contains("children") && node["children"].is_array()) {
        for (const auto& ch : node["children"]) {
            std::string found = FindUnfilledBuildOrTestCommand(ch);
            if (!found.empty()) return found;
        }
    }
    return std::string();
}

} // namespace

bool BuildCardBtDefinition(const std::string& taskId,
                           const nlohmann::json& taskCardDefaults,
                           const nlohmann::json& showDoc,
                           nlohmann::json& outBtDef,
                           std::string& outBtId,
                           std::string& outDirId,
                           std::string& outError) {
    outError.clear();
    const nlohmann::json dir = showDoc.value("direction", nlohmann::json::object());
    const nlohmann::json card = showDoc.value("card", nlohmann::json::object());
    outDirId = dir.value("id", std::string());
    const std::string number = card.value("number", std::string());
    const std::string title = card.value("title", dir.value("title", std::string()));
    const std::string body = card.value("body", std::string());
    std::string tmplName = card.value("template", std::string("card"));
    if (tmplName.empty()) tmplName = "card";

    nlohmann::json btDef = BtTemplateDefinition(tmplName);
    if (btDef.is_null() || !btDef.is_object()) {
        outError = "unknown bt template: " + tmplName;
        return false;
    }

    nlohmann::json effectiveParams = MergeCardParams(
        taskCardDefaults, (card.contains("params") && card["params"].is_object()) ? card["params"] : nlohmann::json::object());
    if (!ValidateBuildResource(effectiveParams, outError)) {
        outError = "card '" + number + "' was sent back: " + outError;
        return false;
    }
    if (!ValidateCardStepTimeouts(effectiveParams, outError)) {
        outError = "card '" + number + "' was sent back: " + outError;
        return false;
    }

    std::string cardBtPrefix = "card-";
    {
        const std::string cfgRaw = ReadFileUtf8Wide(PathJoinWide(GetEffectiveDataDirectoryWide(), L"config.json"));
        if (!cfgRaw.empty()) {
            const nlohmann::json cfg = nlohmann::json::parse(cfgRaw, nullptr, false);
            cardBtPrefix = ParseIdPrefixesFromConfigJson(cfg).card;
        }
    }
    outBtId = cardBtPrefix + taskId + "-" + number;
    btDef["id"] = outBtId;
    btDef["taskId"] = taskId;
    btDef["directionId"] = outDirId;
    btDef["summary"] = number + ": " + title;
    btDef["intent"] = title;
    if (effectiveParams.contains("cwd") && effectiveParams["cwd"].is_string() &&
        !effectiveParams["cwd"].get<std::string>().empty()) {
        btDef["cwd"] = effectiveParams["cwd"];
    }
    if (btDef.contains("root") && btDef["root"].is_object()) {
        ApplyCardParamsToNode(btDef["root"], number, title, body, effectiveParams);
    }
    const std::string unfilled = FindUnfilledBuildOrTestCommand(btDef.value("root", nlohmann::json()));
    if (!unfilled.empty()) {
        outError = "card '" + number + "' was sent back: its BT still has a step with command '" +
                   unfilled + "' (build/test parameter not filled in)";
        return false;
    }
    // Card format check (run-time guard; add/edit check the same): the card BT must reach an
    // escalate when it fails, and escalateFallback must be well formed.
    if (!BtTreeHasEscalate(btDef.value("root", nlohmann::json()))) {
        outError = "card '" + number + "' was sent back: its BT (template '" + tmplName +
                   "') has no escalate node";
        return false;
    }
    nlohmann::json composedFb;
    const nlohmann::json cardParams = (card.contains("params") && card["params"].is_object())
        ? card["params"] : nlohmann::json::object();
    if (!ComposeCardEscalateFallback(taskId, taskCardDefaults, cardParams, composedFb, outError)) {
        outError = "card '" + number + "' was sent back: " + outError;
        return false;
    }
    effectiveParams["escalateFallback"] = composedFb;
    BtApplyEscalateFallback(btDef["root"], composedFb);
    if (!ValidateCardEscalateDestination(tmplName, effectiveParams, outError)) {
        outError = "card '" + number + "' was sent back: " + outError;
        return false;
    }
    outBtDef = std::move(btDef);
    return true;
}

std::string BtManager::CardRun(const std::string& taskId,
                               const std::string& number,
                               bool ready,
                               int maxConcurrent,
                               bool force,
                               const std::string& originJson,
                               bool autoRun) {
    std::string err;
    if (!tqm_.ValidateTaskActive(taskId, err)) {
        return MakeErrorJson(err);
    }
    nlohmann::json taskRec;
    if (!tqm_.TaskGet(taskId, taskRec)) {
        return MakeErrorJson("task not found: " + taskId);
    }
    if (!force) {
        const auto waiting = tqm_.GetTaskWaitingFor(taskId);
        if (!waiting.empty()) {
            std::string deps;
            for (size_t i = 0; i < waiting.size(); ++i) {
                if (i > 0) deps += ", ";
                deps += waiting[i];
            }
            return MakeErrorJson("task '" + taskId + "' is waiting for prerequisite task(s): " + deps +
                                 " (pass --force to run anyway)");
        }
    }
    const nlohmann::json cardDefaults =
        (taskRec.contains("cardDefaults") && taskRec["cardDefaults"].is_object())
            ? taskRec["cardDefaults"]
            : nlohmann::json::object();

    auto startOneCard = [&](const nlohmann::json& showDoc, nlohmann::json& outStarted,
                            std::string& outErr) -> bool {
        nlohmann::json btDef;
        std::string btId;
        std::string dirId;
        if (!BuildCardBtDefinition(taskId, cardDefaults, showDoc, btDef, btId, dirId, outErr)) {
            return false;
        }
        // Auto-run (--after) and triage redo start cards with no caller origin. Fall back to the
        // origin recorded when the card was added, so the BT gets that cwd instead of the core's
        // own directory (C:\WINDOWS\system32).
        std::string effectiveOrigin = originJson;
        if (effectiveOrigin.empty() && showDoc.contains("direction") && showDoc["direction"].is_object()) {
            const json& dirDoc = showDoc["direction"];
            if (dirDoc.contains("origin") && dirDoc["origin"].is_object() && !dirDoc["origin"].empty()) {
                effectiveOrigin = dirDoc["origin"].dump();
            }
        }
        if (!effectiveOrigin.empty()) {
            tqm_.SetBtOrigin(btId, effectiveOrigin);
        }
        // Auto-run starts the card after its dependencies succeed, with no supervisor polling
        // bt_wait: mark the tree so an LLM escalation without a fallback fails at once
        // instead of waiting for the timeout. Human (responder "user") escalates still wait.
        if (autoRun) {
            if (!btDef.contains("vars") || !btDef["vars"].is_object()) {
                btDef["vars"] = json::object();
            }
            btDef["vars"]["bt.unattended"] = "1";
        }
        const json startResp = json::parse(Start(btDef.dump(), false), nullptr, false);
        if (!startResp.is_object() || !startResp.value("ok", false)) {
            outErr = startResp.is_object() ? startResp.value("error", std::string("failed to start card BT"))
                                           : std::string("failed to start card BT");
            return false;
        }
        const std::string num = showDoc["card"].value("number", std::string());
        outStarted = {
            {"number", num},
            {"directionId", dirId},
            {"btId", btId},
            {"state", startResp.value("state", std::string("running"))}
        };
        // The card's planned queue was paused by its own bt pause and resumed for this start:
        // report it, as Resume and Retry do.
        if (startResp.contains("resumedQueue")) outStarted["resumedQueue"] = startResp["resumedQueue"];
        return true;
    };

    if (!ready) {
        if (number.empty()) {
            return MakeErrorJson("card number or --ready is required");
        }
        const std::string showRaw = tqm_.CardShow(number, taskId, err);
        const json showDoc = json::parse(showRaw, nullptr, false);
        if (!showDoc.is_object() || !showDoc.value("ok", false)) {
            return showRaw.empty() ? MakeErrorJson(err) : showRaw;
        }
        const json dir = showDoc.value("direction", json::object());
        const json status = showDoc.value("status", json::object());
        const std::string state = status.value("state", std::string());
        if (dir.value("kind", std::string()) != "card" || state != "planned") {
            return MakeErrorJson("card '" + number + "' can only be run while planned (current state: " + state + ")");
        }
        const json waiting = showDoc.value("waitingFor", json::array());
        if (!force && waiting.is_array() && !waiting.empty()) {
            std::string deps;
            for (size_t i = 0; i < waiting.size(); ++i) {
                if (i > 0) deps += ", ";
                deps += waiting[i].get<std::string>();
            }
            return MakeErrorJson("card '" + number + "' is waiting on dependencies: " + deps);
        }
        json startedItem;
        if (!startOneCard(showDoc, startedItem, err)) {
            return MakeErrorJson(err);
        }
        startedItem["ok"] = true;
        startedItem["taskId"] = taskId;
        return startedItem.dump();
    }

    if (!number.empty()) {
        return MakeErrorJson("cannot specify both card number and --ready");
    }
    if (maxConcurrent < 1) {
        return MakeErrorJson("max must be >= 1");
    }
    const std::string listRaw = tqm_.CardList(taskId, err);
    const json listDoc = json::parse(listRaw, nullptr, false);
    if (!listDoc.is_object() || !listDoc.value("ok", false)) {
        return listRaw.empty() ? MakeErrorJson(err) : listRaw;
    }
    const json cards = listDoc.value("cards", json::array());
    int activeCount = 0;
    for (const auto& c : cards) {
        const std::string st = c.value("state", std::string());
        if (st == "running" || IsWaitDecisionState(st) || st == "paused") {
            ++activeCount;
        }
    }

    json started = json::array();
    for (const auto& c : cards) {
        if (activeCount + static_cast<int>(started.size()) >= maxConcurrent) break;
        if (c.value("state", std::string()) != "planned") continue;
        const json waiting = c.value("waitingFor", json::array());
        if (!force && waiting.is_array() && !waiting.empty()) continue;

        const std::string num = c.value("number", std::string());
        const json showDoc = json::parse(tqm_.CardShow(num, taskId, err), nullptr, false);
        if (!showDoc.is_object() || !showDoc.value("ok", false)) {
            return MakeErrorJson(err.empty() ? ("failed to load card " + num) : err);
        }
        json startedItem;
        if (!startOneCard(showDoc, startedItem, err)) {
            return MakeErrorJson(err);
        }
        started.push_back(std::move(startedItem));
    }

    return json{
        {"ok", true},
        {"taskId", taskId},
        {"started", started},
        {"activeCount", activeCount + static_cast<int>(started.size())},
        {"max", maxConcurrent}
    }.dump();
}

} // namespace pc
