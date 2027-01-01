#include "behavior_tree_internal.h"
#include "common.h"

#include <algorithm>
#include <sstream>

namespace pc {

namespace {

bool SubtreeUsesFileNewer(const BtNode& node) {
    if (!node.success.filesNewer.empty() || node.type == "fileNewer") return true;
    for (const auto& c : node.children) {
        if (c && SubtreeUsesFileNewer(*c)) return true;
    }
    if (node.condChild && SubtreeUsesFileNewer(*node.condChild)) return true;
    if (node.thenChild && SubtreeUsesFileNewer(*node.thenChild)) return true;
    if (node.elseChild && SubtreeUsesFileNewer(*node.elseChild)) return true;
    if (node.singleChild && SubtreeUsesFileNewer(*node.singleChild)) return true;
    if (node.untilChild && SubtreeUsesFileNewer(*node.untilChild)) return true;
    if (node.otherwiseChild && SubtreeUsesFileNewer(*node.otherwiseChild)) return true;
    if (node.doChild && SubtreeUsesFileNewer(*node.doChild)) return true;
    for (const auto& h : node.catchHandlers) {
        if (h.doNode && SubtreeUsesFileNewer(*h.doNode)) return true;
    }
    return false;
}

json NodeToJson(const BtNode& node, bool forceQueue = false) {
    json j = node.rawDef;
    if (node.type == "exec" || node.type == "agent") {
        j["type"] = node.type;
    }

    if (node.hasStatus || node.state != "idle" || node.runs > 0 || node.launchSeq > 0 || !node.jobs.empty()) {
        json st = json::object();
        st["state"] = node.state;
        if (node.runs > 0) st["runs"] = node.runs;
        if (node.launchSeq > 0) st["launchSeq"] = node.launchSeq;
        // A retry with reset counters restarts runs at 1, so an escalation names each failed run by its start time.
        if (node.type == "escalate" && !node.lastStartTimestamp.empty()) st["startedAt"] = node.lastStartTimestamp;
        if (!node.jobs.empty()) st["jobs"] = node.jobs;
        if (!node.detail.empty()) st["detail"] = node.detail;
        if (!node.answer.empty()) st["answer"] = node.answer;
        if (!node.rationale.empty()) st["rationale"] = node.rationale;
        if (node.hasFailureDiagnostic) st["failure"] = node.failureDiagnostic;
        if (!node.lastEngine.empty()) st["engine"] = node.lastEngine;
        if (!node.lastModel.empty()) st["model"] = node.lastModel;
        if (!node.engineCandidates.empty() || !node.engineAttempts.empty()) {
            if (!node.engineCandidates.empty()) {
                st["engineCandidateIndex"] = node.engineCandidateIndex;
            }
            json attempts = json::array();
            for (const auto& a : node.engineAttempts) {
                json aj{{"engine", a.engine}, {"model", a.model},
                        {"result", a.result}, {"failureClass", a.failureClass},
                        {"detail", a.detail}, {"list", a.list}, {"entry", a.entry}};
                if (a.handoff.is_object() && !a.handoff.empty()) {
                    aj["handoff"] = a.handoff;
                }
                if (!a.failSignature.empty()) {
                    aj["failSignature"] = a.failSignature;
                }
                attempts.push_back(std::move(aj));
            }
            st["engineAttempts"] = std::move(attempts);
        }
        if (!node.switchFailCounts.empty()) {
            st["switchFailCounts"] = node.switchFailCounts;
        }
        if (node.lastHandoff.is_object() && !node.lastHandoff.empty()) {
            st["lastHandoff"] = node.lastHandoff;
        }
        if (!node.recentFailSignatures.empty()) {
            st["recentFailSignatures"] = node.recentFailSignatures;
        }
        if (!node.feedbackText.empty()) {
            st["feedbackStep"] = node.feedbackStep;
            st["feedbackText"] = node.feedbackText;
        }
        if (node.firstStartMs > 0) {
            st["firstStartMs"] = node.firstStartMs;
        }
        if (!node.switchStoppedReason.empty()) {
            st["switchStoppedReason"] = node.switchStoppedReason;
        }
        if (node.waitingForEngine) {
            st["waitingForEngine"] = true;
            st["engineWaitUntilMs"] = node.engineWaitUntilMs;
        }
        if (node.takenOver) {
            st["takenOver"] = true;
            st["takeover"] = node.takeover.is_object() ? node.takeover : json::object();
        }
        if (node.type == "task" && !node.waitingTaskId.empty()) {
            st["waitingTaskId"] = node.waitingTaskId;
            if (node.taskDeadlineMs > 0) st["taskDeadlineMs"] = node.taskDeadlineMs;
        }
        if (node.type == "catch") {
            st["catchPhase"] = node.catchPhase;
            st["catchRetries"] = node.catchRetries;
            st["catchHandlerIndex"] = node.catchHandlerIndex;
            if (!node.catchHandlerRetries.empty()) st["catchHandlerRetries"] = node.catchHandlerRetries;
            if (!node.catchHandler.empty()) st["catchHandler"] = node.catchHandler;
        }
        if (node.type == "escalate" && node.escalateDirectToSv) {
            st["escalateDirectToSv"] = true;
            if (!node.escalateDirectReason.empty()) st["escalateDirectReason"] = node.escalateDirectReason;
        }
        if (node.type == "foreach" && node.foreachExpanded) st["foreachExpanded"] = true;
        if (forceQueue && !node.queueName.empty()) st["queueName"] = node.queueName;
        j["status"] = std::move(st);
    } else {
        j.erase("status");
    }

    if (!node.children.empty()) {
        json kids = json::array();
        for (const auto& c : node.children) {
            kids.push_back(NodeToJson(*c, node.type == "foreach"));
        }
        j["children"] = std::move(kids);
    }
    if (node.condChild) j["cond"] = NodeToJson(*node.condChild);
    if (node.thenChild) j["then"] = NodeToJson(*node.thenChild);
    if (node.elseChild) j["else"] = NodeToJson(*node.elseChild);
    if (node.singleChild) j["child"] = NodeToJson(*node.singleChild);
    if (node.untilChild) j["until"] = NodeToJson(*node.untilChild);
    if (!node.catchHandlers.empty() && j.contains("handlers") && j["handlers"].is_array()) {
        json handlers = json::array();
        for (size_t i = 0; i < node.catchHandlers.size() && i < j["handlers"].size(); ++i) {
            const BtCatchHandler& h = node.catchHandlers[i];
            json hj = h.rawDef;
            if (hj.is_object() && h.doNode) hj["do"] = NodeToJson(*h.doNode);
            handlers.push_back(std::move(hj));
        }
        j["handlers"] = std::move(handlers);
    }
    if (node.otherwiseChild && j.contains("otherwise") && j["otherwise"].is_object()) {
        j["otherwise"] = NodeToJson(*node.otherwiseChild);
    }

    return j;
}

void UpdateNextJobSeqFromId(const std::string& btId, const std::string& jobId, int& nextJobSeq) {
    std::string prefix = btId + "-";
    if (jobId.rfind(prefix, 0) == 0) {
        std::string tail = jobId.substr(prefix.size());
        try {
            size_t used = 0;
            int n = std::stoi(tail, &used);
            if (used == tail.size() && n >= nextJobSeq) {
                nextJobSeq = n + 1;
            }
        } catch (...) {
        }
    }
}

json IdleToJson(const BtJobIdle& idle) {
    return {
        {"outputSec", idle.outputSec},
        {"cpuSec", idle.cpuSec},
        {"firstEventSec", idle.firstEventSec}
    };
}

json DefaultsToJson(const BtDefaults& d) {
    json out = json::object();
    json worker = json::object();
    if (d.hasWorkerIdle()) worker["idle"] = IdleToJson(d.workerIdle);
    if (d.workerMaxAttempts > 0) worker["maxAttempts"] = d.workerMaxAttempts;
    if (d.hasWorkerProbe) worker["probe"] = d.workerProbe;
    if (d.workerSwitchLimits.configured) {
        worker["switchLimits"] = {
            {"maxCandidates", d.workerSwitchLimits.maxCandidates},
            {"maxSec", d.workerSwitchLimits.maxSec},
            {"stopOnSameSymptom", d.workerSwitchLimits.stopOnSameSymptom}
        };
    }
    if (!worker.empty()) out["agent"] = std::move(worker);
    if (d.hasJobIdle()) out["exec"] = {{"idle", IdleToJson(d.jobIdle)}};
    return out;
}

void StripRuntimeFieldsFromNode(json& node) {
    if (!node.is_object()) return;
    node.erase("status");
    if (node.value("type", std::string()) == "foreach" && node.contains("do") && node["do"].is_object()) {
        node.erase("children");
        StripRuntimeFieldsFromNode(node["do"]);
    }
    for (const char* slot : {"cond", "then", "else", "child", "until", "otherwise"}) {
        auto it = node.find(slot);
        if (it != node.end() && it->is_object()) {
            StripRuntimeFieldsFromNode(*it);
        }
    }
    auto hs = node.find("handlers");
    if (hs != node.end() && hs->is_array()) {
        for (auto& h : *hs) {
            if (h.is_object() && h.contains("do") && h["do"].is_object()) {
                StripRuntimeFieldsFromNode(h["do"]);
            }
        }
    }
    auto kids = node.find("children");
    if (kids != node.end() && kids->is_array()) {
        for (auto& c : *kids) {
            StripRuntimeFieldsFromNode(c);
        }
    }
}

} // namespace

void BehaviorTree::Impl::RestoreNodeStatus(BehaviorTree& bt,
                                           BtNode& node,
                                           const json& jNode,
                                           int64_t baseMs,
                                           int& nextJobSeq,
                                           std::map<std::string, std::string>& vars) {
    if (!jNode.is_object()) return;
    bool foreachExpanded = false;

    if (jNode.contains("status") && jNode["status"].is_object()) {
        const json& st = jNode["status"];
        foreachExpanded = st.value("foreachExpanded", false);
        node.hasStatus = true;
        node.state = st.value("state", "idle");
        node.runs = st.value("runs", 0);
        // Older saves have no launchSeq; fall back to runs so new IDs still don't collide with them.
        node.launchSeq = st.value("launchSeq", node.runs);
        if (st.contains("startedAt")) node.lastStartTimestamp = st.value("startedAt", std::string());
        node.detail = st.value("detail", std::string());
        node.answer = st.value("answer", std::string());
        node.rationale = st.value("rationale", std::string());
        if (st.contains("failure") && st["failure"].is_object()) {
            node.hasFailureDiagnostic = true;
            node.failureDiagnostic = st["failure"];
        }
        node.lastEngine = st.value("engine", std::string());
        node.lastModel = st.value("model", std::string());
        node.engineCandidateIndex = st.value("engineCandidateIndex", 0);
        if (st.contains("switchFailCounts") && st["switchFailCounts"].is_object()) {
            for (auto it = st["switchFailCounts"].begin(); it != st["switchFailCounts"].end(); ++it) {
                if (it.value().is_number_integer()) {
                    node.switchFailCounts[it.key()] = it.value().get<int>();
                }
            }
        }
        node.waitingForEngine = st.value("waitingForEngine", false);
        node.engineWaitUntilMs = st.value("engineWaitUntilMs", static_cast<int64_t>(0));
        if (st.contains("engineAttempts") && st["engineAttempts"].is_array()) {
            for (const auto& a : st["engineAttempts"]) {
                if (!a.is_object()) continue;
                BtEngineAttempt att;
                att.engine = a.value("engine", std::string());
                att.model = a.value("model", std::string());
                att.result = a.value("result", std::string());
                att.failureClass = a.value("failureClass", std::string());
                att.detail = a.value("detail", std::string());
                att.list = a.value("list", std::string());
                att.entry = a.value("entry", std::string());
                if (a.contains("handoff") && a["handoff"].is_object()) {
                    att.handoff = a["handoff"];
                }
                if (a.contains("failSignature") && a["failSignature"].is_array()) {
                    for (const auto& sig : a["failSignature"]) {
                        if (sig.is_string()) att.failSignature.push_back(sig.get<std::string>());
                    }
                }
                node.engineAttempts.push_back(std::move(att));
            }
        }
        if (st.contains("lastHandoff") && st["lastHandoff"].is_object()) {
            node.lastHandoff = st["lastHandoff"];
        }
        if (st.contains("recentFailSignatures") && st["recentFailSignatures"].is_array()) {
            for (const auto& sig : st["recentFailSignatures"]) {
                if (!sig.is_array()) continue;
                std::vector<std::string> vec;
                for (const auto& item : sig) {
                    if (item.is_string()) vec.push_back(item.get<std::string>());
                }
                node.recentFailSignatures.push_back(std::move(vec));
            }
        }
        node.feedbackStep = st.value("feedbackStep", std::string());
        node.feedbackText = st.value("feedbackText", std::string());
        node.firstStartMs = st.value("firstStartMs", static_cast<int64_t>(0));
        node.switchStoppedReason = st.value("switchStoppedReason", std::string());
        node.takenOver = st.value("takenOver", false);
        if (st.contains("takeover") && st["takeover"].is_object()) node.takeover = st["takeover"];
        if (node.type == "task") {
            node.waitingTaskId = st.value("waitingTaskId", std::string());
            node.taskDeadlineMs = st.value("taskDeadlineMs", static_cast<int64_t>(0));
        }
        if (node.type == "catch") {
            node.catchPhase = st.value("catchPhase", 0);
            node.catchRetries = st.value("catchRetries", 0);
            node.catchHandlerIndex = st.value("catchHandlerIndex", -1);
            node.catchHandlerRetries.clear();
            if (st.contains("catchHandlerRetries") && st["catchHandlerRetries"].is_array()) {
                for (const auto& v : st["catchHandlerRetries"]) {
                    node.catchHandlerRetries.push_back(v.is_number_integer() ? v.get<int>() : 0);
                }
            }
            node.catchHandler = st.value("catchHandler", std::string());
        }
        if (node.type == "escalate") {
            node.escalateDirectToSv = st.value("escalateDirectToSv", false);
            node.escalateDirectReason = st.value("escalateDirectReason", std::string());
        }
        if (!node.answer.empty()) {
            std::string ansKey = (!node.id.empty() ? node.id : node.nodeKey) + ".answer";
            vars[ansKey] = node.answer;
        }
        if (st.contains("jobs") && st["jobs"].is_array()) {
            for (const auto& jId : st["jobs"]) {
                if (jId.is_string()) {
                    std::string s = jId.get<std::string>();
                    node.jobs.push_back(s);
                    UpdateNextJobSeqFromId(bt.Id(), s, nextJobSeq);
                }
            }
        }
    }

    if (!node.children.empty() && jNode.contains("children") && jNode["children"].is_array()) {
        size_t cnt = std::min(node.children.size(), jNode["children"].size());
        for (size_t i = 0; i < cnt; ++i) {
            RestoreNodeStatus(bt, *node.children[i], jNode["children"][i], baseMs, nextJobSeq, vars);
        }
    }
    // A foreach node parses from its authored definition without children; rebuild the
    // concrete children from the saved expanded state so bt get / retry keep working.
    if (node.type == "foreach" && foreachExpanded && jNode.contains("children") &&
        jNode["children"].is_array()) {
        node.foreachExpanded = true;
        node.children.clear();
        size_t i = 0;
        for (const auto& childJson : jNode["children"]) {
            std::string childPath = node.pathKey + ".children[" + std::to_string(i) + "]";
            std::string err;
            auto child = ParseSingleNodeJson(childJson, childPath, "", node.depth + 1, nullptr,
                                             bt.defaults_, bt.cwd_, {}, 0, bt.taskqueue_,
                                             node.queueName, err);
            if (child) {
                child->isForeachChild = true;
                if (childJson.is_object() && childJson.contains("status") &&
                    childJson["status"].is_object()) {
                    const json& cs = childJson["status"];
                    if (cs.contains("queueName") && cs["queueName"].is_string()) {
                        child->queueName = cs["queueName"].get<std::string>();
                    }
                }
                RestoreNodeStatus(bt, *child, childJson, baseMs, nextJobSeq, vars);
                node.children.push_back(std::move(child));
            }
            ++i;
        }
    }
    if (node.condChild && jNode.contains("cond")) {
        RestoreNodeStatus(bt, *node.condChild, jNode["cond"], baseMs, nextJobSeq, vars);
    }
    if (node.thenChild && jNode.contains("then")) {
        RestoreNodeStatus(bt, *node.thenChild, jNode["then"], baseMs, nextJobSeq, vars);
    }
    if (node.elseChild && jNode.contains("else")) {
        RestoreNodeStatus(bt, *node.elseChild, jNode["else"], baseMs, nextJobSeq, vars);
    }
    if (node.singleChild && jNode.contains("child")) {
        RestoreNodeStatus(bt, *node.singleChild, jNode["child"], baseMs, nextJobSeq, vars);
    }
    if (node.untilChild && jNode.contains("until")) {
        RestoreNodeStatus(bt, *node.untilChild, jNode["until"], baseMs, nextJobSeq, vars);
    }
    if (node.otherwiseChild && jNode.contains("otherwise") && jNode["otherwise"].is_object()) {
        RestoreNodeStatus(bt, *node.otherwiseChild, jNode["otherwise"], baseMs, nextJobSeq, vars);
    }
    if (jNode.contains("handlers") && jNode["handlers"].is_array()) {
        for (size_t i = 0; i < node.catchHandlers.size() && i < jNode["handlers"].size(); ++i) {
            const BtCatchHandler& h = node.catchHandlers[i];
            const json& hj = jNode["handlers"][i];
            if (h.doNode && hj.is_object() && hj.contains("do")) {
                RestoreNodeStatus(bt, *h.doNode, hj["do"], baseMs, nextJobSeq, vars);
            }
        }
    }

    if (node.state == "running") {
        if ((node.type == "exec" || node.type == "agent") && !node.jobs.empty()) {
            node.activeJobId = node.jobs.back();
            node.isWorkerJob = (node.type == "agent");
            runningJobs[node.activeJobId] = RunningJobInfo{&node, false, node.isWorkerJob};
        } else if (node.type == "wait") {
            node.waitDeadlineMs = baseMs + static_cast<int64_t>(node.sec) * 1000;
        } else if (node.type == "timeout") {
            node.timeoutDeadlineMs = baseMs + static_cast<int64_t>(node.sec) * 1000;
        } else if (node.type == "if") {
            if (node.thenChild && node.thenChild->hasStatus) node.ifBranch = 1;
            else if (node.elseChild && node.elseChild->hasStatus) node.ifBranch = 2;
        } else if (node.type == "escalate") {
            if (node.escalateDirectToSv) {
                node.escalateDeadlineMs = 0;
                node.fallbackDeadlineMs = 0;
            } else {
                node.escalateDeadlineMs = baseMs + static_cast<int64_t>(node.escalateTimeoutSec) * 1000;
                if (!node.jobs.empty()) {
                    node.fallbackJobId = node.jobs.back();
                    node.fallbackLaunched = true;
                    runningJobs[node.fallbackJobId] = RunningJobInfo{&node, true, true};
                } else if (node.fallback.enabled && node.fallback.afterSec > 0) {
                    node.fallbackDeadlineMs = baseMs + static_cast<int64_t>(node.fallback.afterSec) * 1000;
                }
            }
            // Populate packet so GetEscalationPacket works after reload
            BtEscalationPacket pkt;
            pkt.btId = bt.Id();
            pkt.nodeKey = node.nodeKey;
            pkt.run = node.runs > 0 ? node.runs : 1;
            pkt.intent = bt.Intent();
            pkt.question = node.question;
            pkt.guidance = node.guidance;
            pkt.expect = node.expect;
            json pj;
            pj["btId"] = pkt.btId;
            pj["node"] = pkt.nodeKey;
            pj["run"] = pkt.run;
            pj["intent"] = pkt.intent;
            pj["question"] = pkt.question;
            pj["guidance"] = pkt.guidance;
            pj["expect"] = pkt.expect;
            pkt.json = pj.dump(2, ' ', false, json::error_handler_t::replace);
            pkt.markdown = "# Escalation Decision Packet: " + pkt.btId + " / " + pkt.nodeKey + "\n\n## Question\n" + pkt.question + "\n";
            node.currentPacket = std::move(pkt);
        }
    }
}

json BehaviorTree::ToStateJsonObject() const {
    if (!impl_ || !impl_->root) return json::object();

    json out = impl_->rawRootDoc;
    out["id"] = id_;
    if (!summary_.empty()) out["summary"] = summary_;
    if (!intent_.empty()) out["intent"] = intent_;
    if (!taskId_.empty()) out["taskId"] = taskId_;
    if (!directionId_.empty()) out["directionId"] = directionId_;
    if (!taskqueue_.empty()) out["taskqueue"] = taskqueue_;
    if (!cwd_.empty()) out["cwd"] = cwd_;
    out["state"] = state_;
    if (!detail_.empty()) out["detail"] = detail_;
    else out.erase("detail");
    out["nodeRuns"] = nodeRuns_;
    out["limits"] = {
        {"maxNodeRuns", limits_.maxNodeRuns},
        {"maxWallSec", limits_.maxWallSec}
    };
    if (!workerDefaults_.engine.empty() || !workerDefaults_.model.empty()) {
        json w = json::object();
        if (!workerDefaults_.engine.empty()) w["engine"] = workerDefaults_.engine;
        if (!workerDefaults_.model.empty()) w["model"] = workerDefaults_.model;
        out["worker"] = std::move(w);
    }
    json defaults = DefaultsToJson(defaults_);
    if (!defaults.empty()) out["defaults"] = std::move(defaults);

    if (impl_->rawRootDoc.contains("vars") && impl_->rawRootDoc["vars"].is_object()) {
        out["initialVars"] = impl_->rawRootDoc["vars"];
    } else if (!vars_.empty()) {
        out["initialVars"] = json::object();
    } else {
        out.erase("initialVars");
    }
    if (hasTriage_ && (!triage_ || out.contains("triage"))) {
        out["triage"] = triage_;
    }

    json varsJson = json::object();
    for (const auto& [k, v] : vars_) {
        varsJson[k] = v;
    }
    out["vars"] = std::move(varsJson);

    out["createdAt"] = createdAt_.empty() ? "1970-01-01T00:00:00" : createdAt_;
    out["updatedAt"] = updatedAt_.empty() ? out["createdAt"].get<std::string>() : updatedAt_;
    out["root"] = NodeToJson(*impl_->root);
    return out;
}

std::string BehaviorTree::ToStateJson() const {
    if (!impl_ || !impl_->root) return "{}";
    return ToStateJsonObject().dump(2, ' ', false, json::error_handler_t::replace);
}

namespace {

std::string CompactStrField(const json& j, const char* key) {
    if (!j.is_object()) return "";
    auto it = j.find(key);
    if (it == j.end() || it->is_null()) return "";
    if (it->is_string()) return it->get<std::string>();
    return it->dump();
}

std::string CompactOneLineState(std::string s, size_t maxLen = 80) {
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

std::string CompactConditionTextState(const json& n) {
    if (!n.is_object()) return "";
    std::ostringstream ss;
    for (const char* k : {"file", "path", "node", "name", "var", "than", "regex", "class", "cause"}) {
        std::string v = CompactStrField(n, k);
        if (!v.empty()) ss << ' ' << v;
    }
    for (const char* op : {"eq", "ne", "in", "gt", "lt", "exists", "state"}) {
        auto it = n.find(op);
        if (it != n.end()) ss << ' ' << op << ' ' << (it->is_string() ? it->get<std::string>() : it->dump());
    }
    return ss.str();
}

std::string FormatCompactNodeLineState(const BtNode& node, const std::string& role) {
    const json& raw = node.rawDef;
    std::string type = CompactStrField(raw, "type");
    if (node.type == "exec" || node.type == "agent") type = node.type;
    if (type.empty()) type = "?";
    std::string state = node.state.empty() ? "idle" : node.state;

    std::ostringstream ss;
    ss << '[' << state << "] ";
    if (!role.empty() && role != "child") ss << role << ": ";
    ss << type;
    if (!node.id.empty()) ss << ' ' << node.id;

    const int runs = node.runs;
    if (type == "retry" || type == "repeat") {
        const int maxVal = raw.is_object() ? raw.value("max", 0) : 0;
        ss << " (" << runs << '/' << maxVal << ')';
    } else if (type == "job" || type == "worker" || type == "exec" || type == "agent") {
        if (type == "worker" || type == "agent") {
            std::string engine = CompactStrField(raw, "engine");
            std::string model = CompactStrField(raw, "model");
            if (!engine.empty() || !model.empty()) {
                ss << " [" << (engine.empty() ? "default" : engine);
                if (!model.empty()) ss << ' ' << model;
                ss << ']';
            }
        }
        std::string summary = CompactStrField(raw, "summary");
        if (!summary.empty()) ss << " \"" << CompactOneLineState(summary, 60) << '"';
        if (runs > 1) ss << " x" << runs;
    } else if (type == "escalate") {
        std::string q = CompactStrField(raw, "question");
        if (!q.empty()) ss << " \"" << CompactOneLineState(q, 60) << '"';
        if (!node.answer.empty()) ss << " -> " << CompactOneLineState(node.answer, 30);
        if (node.takenOver) ss << " [takenOver]";
    } else if (type == "wait" || type == "timeout") {
        ss << ' ' << (raw.is_object() ? raw.value("sec", 0) : 0) << 's';
    } else if (type == "task") {
        std::string target = !node.waitingTaskId.empty() ? node.waitingTaskId : node.targetTask;
        ss << ' ' << target;
        if (!node.taskStartCards) ss << " (wait)";
    } else if (type == "parallel") {
        if (raw.is_object() && raw.contains("success")) {
            const auto& it = raw["success"];
            ss << " success=" << (it.is_string() ? it.get<std::string>() : it.dump());
        }
    } else if (type == "catch") {
        size_t handlerCount = 0;
        if (raw.is_object() && raw.contains("handlers") && raw["handlers"].is_array()) {
            handlerCount = raw["handlers"].size();
        }
        const int maxRetries = raw.is_object() ? raw.value("maxRetries", 1) : 1;
        ss << " handlers=" << handlerCount << " maxRetries=" << maxRetries;
        if (!node.catchHandler.empty()) ss << " -> " << CompactOneLineState(node.catchHandler, 50);
    } else if (type == "set") {
        std::string var = CompactStrField(raw, "var");
        if (var.empty()) var = CompactStrField(raw, "name");
        if (!var.empty()) ss << ' ' << var << " = " << CompactOneLineState(CompactStrField(raw, "value"), 40);
    } else if (raw.is_object() && !raw.contains("children") && !raw.contains("child") && !raw.contains("cond")) {
        std::string c = CompactConditionTextState(raw);
        if (!c.empty()) ss << CompactOneLineState(c, 70);
    }

    if (!node.jobs.empty()) ss << "  job " << node.jobs.back();
    if (!node.detail.empty()) ss << "  - " << CompactOneLineState(node.detail, 60);
    return ss.str();
}

void AppendCompactNodeLinesState(const BtNode& n, const std::string& role, int depth,
                                 std::ostringstream& out) {
    if (depth > 64) return;
    out << std::string(static_cast<size_t>(depth) * 2, ' ') << FormatCompactNodeLineState(n, role) << '\n';
    if (n.condChild) AppendCompactNodeLinesState(*n.condChild, "cond", depth + 1, out);
    if (n.thenChild) AppendCompactNodeLinesState(*n.thenChild, "then", depth + 1, out);
    if (n.elseChild) AppendCompactNodeLinesState(*n.elseChild, "else", depth + 1, out);
    if (n.singleChild) AppendCompactNodeLinesState(*n.singleChild, "child", depth + 1, out);
    if (n.untilChild) AppendCompactNodeLinesState(*n.untilChild, "until", depth + 1, out);
    if (n.otherwiseChild) AppendCompactNodeLinesState(*n.otherwiseChild, "otherwise", depth + 1, out);
    for (const auto& h : n.catchHandlers) {
        if (h.doNode) AppendCompactNodeLinesState(*h.doNode, "do", depth + 1, out);
    }
    for (const auto& c : n.children) {
        if (c) AppendCompactNodeLinesState(*c, "", depth + 1, out);
    }
}

void CollectRunningNodeKeysState(const BtNode& n, int depth, std::string& current, int& bestDepth,
                                 std::vector<std::string>& running) {
    if (depth > 64) return;
    if (n.state == "running" && !n.id.empty()) {
        running.push_back(n.id);
        if (depth >= bestDepth) {
            bestDepth = depth;
            current = n.id;
        }
    }
    if (n.condChild) CollectRunningNodeKeysState(*n.condChild, depth + 1, current, bestDepth, running);
    if (n.thenChild) CollectRunningNodeKeysState(*n.thenChild, depth + 1, current, bestDepth, running);
    if (n.elseChild) CollectRunningNodeKeysState(*n.elseChild, depth + 1, current, bestDepth, running);
    if (n.singleChild) CollectRunningNodeKeysState(*n.singleChild, depth + 1, current, bestDepth, running);
    if (n.untilChild) CollectRunningNodeKeysState(*n.untilChild, depth + 1, current, bestDepth, running);
    if (n.otherwiseChild) CollectRunningNodeKeysState(*n.otherwiseChild, depth + 1, current, bestDepth, running);
    for (const auto& h : n.catchHandlers) {
        if (h.doNode) CollectRunningNodeKeysState(*h.doNode, depth + 1, current, bestDepth, running);
    }
    for (const auto& c : n.children) {
        if (c) CollectRunningNodeKeysState(*c, depth + 1, current, bestDepth, running);
    }
}

} // namespace

std::string BehaviorTree::FormatCompactText() const {
    if (!impl_ || !impl_->root) return "";
    std::ostringstream ss;
    std::string state = state_.empty() ? "idle" : state_;
    ss << '[' << state << "] " << id_;
    if (!summary_.empty()) ss << " \"" << CompactOneLineState(summary_, 70) << '"';
    ss << "  runs " << nodeRuns_ << '/' << limits_.maxNodeRuns;
    const std::string updated = !updatedAt_.empty() ? updatedAt_
        : (!createdAt_.empty() ? createdAt_ : std::string("1970-01-01T00:00:00"));
    if (!updated.empty()) ss << "  " << updated;
    ss << '\n';
    AppendCompactNodeLinesState(*impl_->root, "", 1, ss);
    std::string res = ss.str();
    if (!res.empty() && res.back() == '\n') res.pop_back();
    return res;
}

void BehaviorTree::RunningNodeKeys(std::string& outCurrentNode,
                                   std::vector<std::string>& outRunningNodes) const {
    outCurrentNode.clear();
    outRunningNodes.clear();
    if (!impl_ || !impl_->root) return;
    int bestDepth = -1;
    CollectRunningNodeKeysState(*impl_->root, 0, outCurrentNode, bestDepth, outRunningNodes);
}

std::string BehaviorTree::DefinitionJson() const {
    if (!impl_ || !impl_->rawRootDoc.is_object()) return "{}";

    json out = impl_->rawRootDoc;
    out.erase("state");
    out.erase("detail");
    out.erase("nodeRuns");
    out.erase("createdAt");
    out.erase("updatedAt");
    out.erase("directionId");
    out.erase("initialVars");
    if (hasTriage_ && (!triage_ || out.contains("triage"))) {
        out["triage"] = triage_;
    }
    if (out.contains("root") && out["root"].is_object()) {
        StripRuntimeFieldsFromNode(out["root"]);
    }
    return out.dump(2, ' ', false, json::error_handler_t::replace);
}

bool BehaviorTree::LoadFromStateJson(const std::string& jsonText,
                                     const IBtEngineCatalog* catalog,
                                     int64_t nowMs,
                                     std::string& err) {
    if (!LoadDefinition(jsonText, catalog, err)) return false;
    if (!impl_) return false;

    const json& doc = impl_->rawRootDoc;
    state_ = doc.value("state", "idle");
    detail_ = doc.value("detail", std::string());
    nodeRuns_ = doc.value("nodeRuns", 0);
    createdAt_ = doc.value("createdAt", std::string());
    updatedAt_ = doc.value("updatedAt", std::string());
    int64_t baseMs = nowMs > 0 ? nowMs : 1000;
    startMs_ = baseMs;

    if (doc.contains("triage") && doc["triage"].is_boolean()) {
        triage_ = doc["triage"].get<bool>();
        hasTriage_ = true;
    }
    if (impl_ && doc.contains("initialVars")) {
        if (doc["initialVars"].is_object() && !doc["initialVars"].empty()) {
            impl_->rawRootDoc["vars"] = doc["initialVars"];
        } else {
            impl_->rawRootDoc.erase("vars");
        }
        impl_->rawRootDoc.erase("initialVars");
    }

    if (doc.contains("vars") && doc["vars"].is_object()) {
        vars_.clear();
        for (auto it = doc["vars"].begin(); it != doc["vars"].end(); ++it) {
            if (it.value().is_string()) vars_[it.key()] = it.value().get<std::string>();
            else vars_[it.key()] = it.value().dump();
        }
    }

    if (doc.contains("root") && doc["root"].is_object() && impl_ && impl_->root) {
        impl_->RestoreNodeStatus(*this, *impl_->root, doc["root"], baseMs, nextJobSeq_, vars_);
    }
    // Backward compatibility: old saved trees used "waitingForLlm". Re-derive the new short
    // state now that fallback jobs and responder flags have been restored.
    if (state_ == "waitingForLlm" && impl_ && impl_->root) {
        state_ = impl_->WaitingTreeState();
    }

    version_ = 1;
    return true;
}

bool BehaviorTree::LoadFromStateJson(const std::string& jsonText,
                                     const IBtEngineCatalog* catalog,
                                     std::string& err) {
    return LoadFromStateJson(jsonText, catalog, 1000, err);
}

namespace {

void CollectOutsideTarget(const BtNode& cur,
                          const BtNode* target,
                          std::vector<std::string>& outIds,
                          int& outCount) {
    if (&cur == target) return;
    outCount++;
    if (!cur.id.empty()) outIds.push_back(cur.id);
    for (const auto& c : cur.children) {
        if (c) CollectOutsideTarget(*c, target, outIds, outCount);
    }
    if (cur.condChild) CollectOutsideTarget(*cur.condChild, target, outIds, outCount);
    if (cur.thenChild) CollectOutsideTarget(*cur.thenChild, target, outIds, outCount);
    if (cur.elseChild) CollectOutsideTarget(*cur.elseChild, target, outIds, outCount);
    if (cur.singleChild) CollectOutsideTarget(*cur.singleChild, target, outIds, outCount);
    if (cur.untilChild) CollectOutsideTarget(*cur.untilChild, target, outIds, outCount);
    if (cur.otherwiseChild) CollectOutsideTarget(*cur.otherwiseChild, target, outIds, outCount);
    for (const auto& h : cur.catchHandlers) {
        if (h.doNode) CollectOutsideTarget(*h.doNode, target, outIds, outCount);
    }
}

bool FindJsonNodeByIdOrPath(const json& cur,
                            const std::string& curPath,
                            const std::string& targetId,
                            const std::string& targetPath,
                            json& outJson) {
    if (!cur.is_object()) return false;
    std::string id = cur.value("id", "");
    if ((!targetId.empty() && id == targetId) || curPath == targetPath) {
        outJson = cur;
        return true;
    }
    if (cur.contains("children") && cur["children"].is_array()) {
        for (size_t i = 0; i < cur["children"].size(); ++i) {
            if (FindJsonNodeByIdOrPath(cur["children"][i],
                                       curPath + ".children[" + std::to_string(i) + "]",
                                       targetId, targetPath, outJson)) {
                return true;
            }
        }
    }
    for (const char* slot : {"cond", "then", "else", "child", "until", "otherwise"}) {
        if (cur.contains(slot) && cur[slot].is_object()) {
            if (FindJsonNodeByIdOrPath(cur[slot], curPath + "." + slot, targetId, targetPath, outJson)) {
                return true;
            }
        }
    }
    if (cur.contains("handlers") && cur["handlers"].is_array()) {
        size_t i = 0;
        for (const auto& h : cur["handlers"]) {
            if (h.is_object() && h.contains("do") && h["do"].is_object()) {
                if (FindJsonNodeByIdOrPath(h["do"], curPath + ".handlers[" + std::to_string(i) + "].do",
                                           targetId, targetPath, outJson)) return true;
            }
            ++i;
        }
    }
    return false;
}

bool CheckJsonShapeMatchesNode(const BtNode& oldNode,
                               const json& jNew,
                               bool isExplicitTargetRoot,
                               std::string& err) {
    if (!jNew.is_object()) {
        err = oldNode.pathKey + ": node must be a JSON object";
        return false;
    }
    std::string rawType = jNew.value("type", "");
    std::string normType = rawType;
    if (rawType == "selector") normType = "fallback";
    else if (rawType == "job") normType = "exec";
    else if (rawType == "worker") normType = "agent";
    if (normType != oldNode.type) {
        err = oldNode.pathKey + ": cannot change node type from '" + oldNode.type + "' to '" + rawType + "'";
        return false;
    }
    std::string newId = jNew.value("id", "");
    if (isExplicitTargetRoot && ! jNew.contains("id")) {
        newId = oldNode.id;
    }
    if (newId != oldNode.id) {
        err = oldNode.pathKey + ": cannot change node id from '" + oldNode.id + "' to '" + newId + "'";
        return false;
    }

    // The children of a taskgraph are made from `tasks`, and their results belong to that order.
    if (oldNode.type == "taskgraph") {
        for (const char* key : {"tasks", "goal"}) {
            if (jNew.value(key, json()) != oldNode.rawDef.value(key, json())) {
                err = oldNode.pathKey + ": cannot change '" + key + "' of a taskgraph that was started; start a new tree";
                return false;
            }
        }
        return true;
    }

    // A foreach node's children are runtime-expanded copies, not authored shape: updates may
    // change the glob/do definition and the children are rebuilt on the next expansion.
    if (oldNode.type != "foreach" &&
        (!oldNode.children.empty() || jNew.contains("children"))) {
        if (!jNew.contains("children") || !jNew["children"].is_array() ||
            jNew["children"].size() != oldNode.children.size()) {
            err = oldNode.pathKey + ": cannot change children count (tree shape must remain identical)";
            return false;
        }
        for (size_t i = 0; i < oldNode.children.size(); ++i) {
            if (!CheckJsonShapeMatchesNode(*oldNode.children[i], jNew["children"][i], false, err)) {
                return false;
            }
        }
    }

    auto checkSlot = [&](const char* slot, const std::unique_ptr<BtNode>& oldSlot) -> bool {
        bool hasOld = (oldSlot != nullptr);
        bool hasNew = (jNew.contains(slot) && jNew[slot].is_object());
        if (hasOld != hasNew) {
            err = oldNode.pathKey + ": cannot add or remove '" + slot + "' child (tree shape must remain identical)";
            return false;
        }
        if (hasOld) {
            return CheckJsonShapeMatchesNode(*oldSlot, jNew[slot], false, err);
        }
        return true;
    };

    if (!checkSlot("cond", oldNode.condChild)) return false;
    if (!checkSlot("then", oldNode.thenChild)) return false;
    if (!checkSlot("else", oldNode.elseChild)) return false;
    if (!checkSlot("child", oldNode.singleChild)) return false;
    if (!checkSlot("until", oldNode.untilChild)) return false;
    if (oldNode.type == "catch") {
        if (!checkSlot("otherwise", oldNode.otherwiseChild)) return false;
        bool hasHandlers = jNew.contains("handlers") && jNew["handlers"].is_array();
        if (!oldNode.catchHandlers.empty() || hasHandlers) {
            if (!hasHandlers || jNew["handlers"].size() != oldNode.catchHandlers.size()) {
                err = oldNode.pathKey + ": cannot change handlers count (tree shape must remain identical)";
                return false;
            }
            for (size_t i = 0; i < oldNode.catchHandlers.size(); ++i) {
                const BtCatchHandler& oldH = oldNode.catchHandlers[i];
                const json& jh = jNew["handlers"][i];
                bool hasDo = jh.is_object() && jh.contains("do") && jh["do"].is_object();
                if (static_cast<bool>(oldH.doNode) != hasDo) {
                    err = oldNode.pathKey + ": cannot add or remove a handler's 'do' child";
                    return false;
                }
                if (hasDo && !CheckJsonShapeMatchesNode(*oldH.doNode, jh["do"], false, err)) return false;
            }
        }
    }
    return true;
}

json StripChildrenAndStatus(json j) {
    if (!j.is_object()) return j;
    j.erase("status");
    j.erase("children");
    for (const char* slot : {"cond", "then", "else", "child", "until", "otherwise", "handlers"}) {
        j.erase(slot);
    }
    return j;
}

bool CheckNotRunningForUpdate(const BtNode& oldNode,
                              const BtNode& newNode,
                              bool rejectAnyRunningInSubtree,
                              bool& outAnyChanged,
                              std::string& err) {
    bool selfChanged = (StripChildrenAndStatus(oldNode.rawDef) != StripChildrenAndStatus(newNode.rawDef));
    if (oldNode.type == "catch" && newNode.type == "catch") {
        auto handlerMeta = [](const BtNode& n) {
            json arr = json::array();
            for (const auto& h : n.catchHandlers) {
                json hj = json::object();
                if (!h.classes.empty()) hj["class"] = h.classes;
                if (!h.cause.empty()) hj["cause"] = h.cause;
                if (h.thenRetry) hj["thenRetry"] = true;
                arr.push_back(std::move(hj));
            }
            return arr;
        };
        if (handlerMeta(oldNode) != handlerMeta(newNode)) selfChanged = true;
    }
    if (selfChanged) outAnyChanged = true;

    if (oldNode.state == "running" && (rejectAnyRunningInSubtree || selfChanged)) {
        err = "cannot update running node: " + oldNode.nodeKey;
        return false;
    }

    for (size_t i = 0; i < oldNode.children.size(); ++i) {
        if (!CheckNotRunningForUpdate(*oldNode.children[i], *newNode.children[i],
                                      rejectAnyRunningInSubtree, outAnyChanged, err)) {
            return false;
        }
    }
    if (oldNode.condChild &&
        !CheckNotRunningForUpdate(*oldNode.condChild, *newNode.condChild,
                                  rejectAnyRunningInSubtree, outAnyChanged, err)) return false;
    if (oldNode.thenChild &&
        !CheckNotRunningForUpdate(*oldNode.thenChild, *newNode.thenChild,
                                  rejectAnyRunningInSubtree, outAnyChanged, err)) return false;
    if (oldNode.elseChild &&
        !CheckNotRunningForUpdate(*oldNode.elseChild, *newNode.elseChild,
                                  rejectAnyRunningInSubtree, outAnyChanged, err)) return false;
    if (oldNode.singleChild &&
        !CheckNotRunningForUpdate(*oldNode.singleChild, *newNode.singleChild,
                                  rejectAnyRunningInSubtree, outAnyChanged, err)) return false;
    if (oldNode.untilChild &&
        !CheckNotRunningForUpdate(*oldNode.untilChild, *newNode.untilChild,
                                  rejectAnyRunningInSubtree, outAnyChanged, err)) return false;
    if (oldNode.otherwiseChild && newNode.otherwiseChild &&
        !CheckNotRunningForUpdate(*oldNode.otherwiseChild, *newNode.otherwiseChild,
                                  rejectAnyRunningInSubtree, outAnyChanged, err)) return false;
    for (size_t i = 0; i < oldNode.catchHandlers.size() && i < newNode.catchHandlers.size(); ++i) {
        const auto& oh = oldNode.catchHandlers[i];
        const auto& nh = newNode.catchHandlers[i];
        if (oh.doNode && nh.doNode &&
            !CheckNotRunningForUpdate(*oh.doNode, *nh.doNode,
                                      rejectAnyRunningInSubtree, outAnyChanged, err)) return false;
    }
    return true;
}

void CopyNodeDefinitionRecursive(BtNode& dst, const BtNode& src) {
    dst.rawDef = src.rawDef;
    dst.queueName = src.queueName;
    dst.parallelSuccessMode = src.parallelSuccessMode;
    dst.parallelSuccessCount = src.parallelSuccessCount;
    dst.maxCount = src.maxCount;
    dst.delaySec = src.delaySec;
    dst.sec = src.sec;

    dst.summary = src.summary;
    dst.command = src.command;
    dst.batch = src.batch;
    dst.batchMaxConcurrency = src.batchMaxConcurrency;
    dst.batchFailFast = src.batchFailFast;
    dst.cwd = src.cwd;
    dst.timeoutSec = src.timeoutSec;
    dst.env = src.env;
    dst.success = src.success;
    dst.idle = src.idle;
    dst.resources = src.resources;
    dst.instructionsText = src.instructionsText;
    dst.instructionsFile = src.instructionsFile;
    dst.maxAttempts = src.maxAttempts;
    dst.maxAttemptsConfigured = src.maxAttemptsConfigured;
    dst.probe = src.probe;
    dst.probeConfigured = src.probeConfigured;
    dst.engine = src.engine;
    dst.model = src.model;
    dst.engineCandidates = src.engineCandidates;
    dst.switchEngineOn = src.switchEngineOn;
    dst.switchLimits = src.switchLimits;
    dst.switchFailCounts = src.switchFailCounts;
    dst.engineCandidateIndex = src.engineCandidateIndex;
    dst.engineAttempts = src.engineAttempts;
    dst.lastHandoff = src.lastHandoff;
    dst.onSwitch = src.onSwitch;
    dst.blame = src.blame;
    dst.failLineRegex = src.failLineRegex;
    dst.recentFailSignatures = src.recentFailSignatures;
    dst.feedbackStep = src.feedbackStep;
    dst.feedbackText = src.feedbackText;
    dst.firstStartMs = src.firstStartMs;
    dst.switchStoppedReason = src.switchStoppedReason;
    dst.probeTimeoutSec = src.probeTimeoutSec;
    dst.prompt = src.prompt;
    dst.promptFile = src.promptFile;
    dst.outputSchema = src.outputSchema;
    dst.capture = src.capture;

    dst.setVar = src.setVar;
    dst.setValue = src.setValue;
    dst.failDetail = src.failDetail;

    dst.question = src.question;
    dst.guidance = src.guidance;
    dst.expect = src.expect;
    dst.include = src.include;
    dst.escalateTimeoutSec = src.escalateTimeoutSec;
    dst.responderUser = src.responderUser;
    dst.fallback = src.fallback;

    dst.condFile = src.condFile;
    dst.condPath = src.condPath;
    dst.condThan = src.condThan;
    dst.condNode = src.condNode;
    dst.condRegex = src.condRegex;
    dst.condLines = src.condLines;
    dst.condVarName = src.condVarName;
    dst.hasEq = src.hasEq;
    dst.condEq = src.condEq;
    dst.hasNe = src.hasNe;
    dst.condNe = src.condNe;
    dst.hasIn = src.hasIn;
    dst.condIn = src.condIn;
    dst.hasGt = src.hasGt;
    dst.condGt = src.condGt;
    dst.hasLt = src.hasLt;
    dst.condLt = src.condLt;
    dst.hasExists = src.hasExists;
    dst.condExists = src.condExists;
    dst.condFailureClasses = src.condFailureClasses;
    dst.condFailureCause = src.condFailureCause;

    dst.outputJsonFile = src.outputJsonFile;
    dst.workspace = src.workspace;

    dst.foreachGlob = src.foreachGlob;
    dst.foreachAs = src.foreachAs;
    dst.foreachMode = src.foreachMode;
    dst.foreachExclude = src.foreachExclude;
    dst.foreachMinMatches = src.foreachMinMatches;
    dst.foreachIsArrayMode = src.foreachIsArrayMode;
    dst.foreachItemsExpr = src.foreachItemsExpr;
    dst.foreachItemsFile = src.foreachItemsFile;
    dst.foreachItemVar = src.foreachItemVar;
    dst.foreachIndexVar = src.foreachIndexVar;
    dst.foreachKeyExpr = src.foreachKeyExpr;
    dst.foreachConcurrency = src.foreachConcurrency;
    dst.foreachMaxItems = src.foreachMaxItems;
    dst.foreachEmptyBehavior = src.foreachEmptyBehavior;
    dst.foreachOnItemFailure = src.foreachOnItemFailure;
    dst.foreachMinSuccessRatio = src.foreachMinSuccessRatio;
    dst.foreachRampUpSec = src.foreachRampUpSec;
    dst.foreachExpanded = false;
    dst.children.clear();
    if (dst.type == "foreach" && (src.rawDef.contains("body") || src.rawDef.contains("do"))) {
        const char* bkey = src.rawDef.contains("body") ? "body" : "do";
        std::string err;
        dst.doChild = ParseSingleNodeJson(src.rawDef[bkey], dst.pathKey + "." + bkey, "do", dst.depth + 1,
                                          nullptr, BtDefaults{}, std::string(), {}, 0,
                                          std::string(), dst.queueName, err);
    }

    dst.catchMaxRetries = src.catchMaxRetries;
    for (size_t i = 0; i < dst.catchHandlers.size() && i < src.catchHandlers.size(); ++i) {
        BtCatchHandler& dh = dst.catchHandlers[i];
        const BtCatchHandler& sh = src.catchHandlers[i];
        dh.rawDef = sh.rawDef;
        dh.classes = sh.classes;
        dh.cause = sh.cause;
        dh.thenRetry = sh.thenRetry;
        dh.maxRetries = sh.maxRetries;
        dh.failOnExhausted = sh.failOnExhausted;
        if (dh.doNode && sh.doNode) CopyNodeDefinitionRecursive(*dh.doNode, *sh.doNode);
    }

    for (size_t i = 0; i < dst.children.size() && i < src.children.size(); ++i) {
        CopyNodeDefinitionRecursive(*dst.children[i], *src.children[i]);
    }
    if (dst.condChild && src.condChild) CopyNodeDefinitionRecursive(*dst.condChild, *src.condChild);
    if (dst.thenChild && src.thenChild) CopyNodeDefinitionRecursive(*dst.thenChild, *src.thenChild);
    if (dst.elseChild && src.elseChild) CopyNodeDefinitionRecursive(*dst.elseChild, *src.elseChild);
    if (dst.singleChild && src.singleChild) CopyNodeDefinitionRecursive(*dst.singleChild, *src.singleChild);
    if (dst.untilChild && src.untilChild) CopyNodeDefinitionRecursive(*dst.untilChild, *src.untilChild);
    if (dst.otherwiseChild && src.otherwiseChild) {
        CopyNodeDefinitionRecursive(*dst.otherwiseChild, *src.otherwiseChild);
    }
}

} // namespace

bool BehaviorTree::UpdateDefinition(const std::string& jsonText,
                                    const std::string& targetNodeKey,
                                    int64_t nowMs,
                                    std::string& err) {
    if (!impl_ || !impl_->root) {
        err = "behavior tree is not initialized";
        return false;
    }

    json doc = json::parse(jsonText, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        err = "invalid JSON object";
        return false;
    }

    BtNode* target = nullptr;
    bool explicitNodeTarget = !targetNodeKey.empty();
    if (!explicitNodeTarget) {
        target = impl_->root.get();
    } else {
        target = impl_->FindNode(targetNodeKey, id_);
        if (!target) {
            err = "node not found: " + targetNodeKey;
            return false;
        }
        if (target->inTaskGraph) {
            err = "cannot change task '" + target->nodeKey + "' inside a taskgraph; start a new tree";
            return false;
        }
    }

    json nodeJson;
    if (!explicitNodeTarget) {
        if (doc.contains("root") && doc["root"].is_object()) {
            if (doc.contains("id") && (!doc["id"].is_string() || doc["id"].get<std::string>() != id_)) {
                err = "cannot change behavior tree id";
                return false;
            }
            nodeJson = doc["root"];
        } else {
            nodeJson = doc;
        }
    } else {
        if (doc.contains("root") && doc["root"].is_object() && !doc.contains("type")) {
            if (target == impl_->root.get()) {
                nodeJson = doc["root"];
            } else if (!FindJsonNodeByIdOrPath(doc["root"], "root", target->id, target->pathKey, nodeJson)) {
                err = "node '" + targetNodeKey + "' not found in provided tree JSON";
                return false;
            }
        } else if (!doc.contains("type")) {
            nodeJson = target->rawDef;
            for (auto it = doc.begin(); it != doc.end(); ++it) {
                nodeJson[it.key()] = it.value();
            }
        } else {
            nodeJson = doc;
            if (!nodeJson.contains("id") && !target->id.empty()) {
                nodeJson["id"] = target->id;
            }
        }
    }

    if (!CheckJsonShapeMatchesNode(*target, nodeJson, explicitNodeTarget, err)) {
        return false;
    }

    std::vector<std::string> outsideIds;
    int outsideCount = 0;
    CollectOutsideTarget(*impl_->root, target, outsideIds, outsideCount);

    auto parsedNode = ParseSingleNodeJson(
        nodeJson, target->pathKey, target->role, target->depth,
        catalog_, defaults_, cwd_, outsideIds, outsideCount,
        taskqueue_, target->queueName, err);
    if (!parsedNode) {
        return false;
    }
    if (!ValidateSubtreeNodeReferences(*parsedNode, *impl_->root, target, err)) {
        return false;
    }

    bool anyChanged = false;
    if (!CheckNotRunningForUpdate(*target, *parsedNode, explicitNodeTarget, anyChanged, err)) {
        return false;
    }
    if (!explicitNodeTarget && !anyChanged && target->state == "running") {
        err = "cannot update running node: " + target->nodeKey;
        return false;
    }

    CopyNodeDefinitionRecursive(*target, *parsedNode);
    usesFileNewer_ = SubtreeUsesFileNewer(*impl_->root);
    BumpVersion(nowMs);
    return true;
}

bool BehaviorTree::UpdateNode(const std::string& nodeKey,
                              const std::string& nodeJsonText,
                              int64_t nowMs,
                              std::string& err) {
    return UpdateDefinition(nodeJsonText, nodeKey, nowMs, err);
}

bool BehaviorTree::UpdateDefinition(const std::string& jsonText,
                                    int64_t nowMs,
                                    std::string& err) {
    return UpdateDefinition(jsonText, "", nowMs, err);
}

namespace {

bool IsCompositeChildrenType(const std::string& type) {
    return type == "sequence" || type == "fallback" || type == "parallel" || type == "and";
}

bool HasActiveSubtreeState(const BtNode& n) {
    if (n.state == "running" || IsWaitDecisionState(n.state)) {
        return true;
    }
    for (const auto& c : n.children) {
        if (c && HasActiveSubtreeState(*c)) return true;
    }
    if (n.condChild && HasActiveSubtreeState(*n.condChild)) return true;
    if (n.thenChild && HasActiveSubtreeState(*n.thenChild)) return true;
    if (n.elseChild && HasActiveSubtreeState(*n.elseChild)) return true;
    if (n.singleChild && HasActiveSubtreeState(*n.singleChild)) return true;
    if (n.untilChild && HasActiveSubtreeState(*n.untilChild)) return true;
    if (n.doChild && HasActiveSubtreeState(*n.doChild)) return true;
    if (n.otherwiseChild && HasActiveSubtreeState(*n.otherwiseChild)) return true;
    for (const auto& h : n.catchHandlers) {
        if (h.doNode && HasActiveSubtreeState(*h.doNode)) return true;
    }
    return false;
}

void RefreshPathKeys(BtNode& n, const std::string& pathKey) {
    n.pathKey = pathKey;
    n.nodeKey = n.id.empty() ? n.pathKey : n.id;
    for (size_t i = 0; i < n.children.size(); ++i) {
        if (n.children[i]) {
            RefreshPathKeys(*n.children[i], pathKey + ".children[" + std::to_string(i) + "]");
        }
    }
    if (n.condChild) RefreshPathKeys(*n.condChild, pathKey + ".cond");
    if (n.thenChild) RefreshPathKeys(*n.thenChild, pathKey + ".then");
    if (n.elseChild) RefreshPathKeys(*n.elseChild, pathKey + ".else");
    if (n.singleChild) RefreshPathKeys(*n.singleChild, pathKey + ".child");
    if (n.untilChild) RefreshPathKeys(*n.untilChild, pathKey + ".until");
    if (n.doChild) RefreshPathKeys(*n.doChild, pathKey + ".do");
    if (n.otherwiseChild) RefreshPathKeys(*n.otherwiseChild, pathKey + ".otherwise");
    for (size_t i = 0; i < n.catchHandlers.size(); ++i) {
        if (n.catchHandlers[i].doNode) {
            RefreshPathKeys(*n.catchHandlers[i].doNode,
                            pathKey + ".handlers[" + std::to_string(i) + "].do");
        }
    }
}

json RebuildRawDef(const BtNode& n) {
    json j = n.rawDef.is_object() ? n.rawDef : json::object();
    if (IsCompositeChildrenType(n.type)) {
        json arr = json::array();
        for (const auto& c : n.children) {
            if (c) arr.push_back(RebuildRawDef(*c));
        }
        j["children"] = std::move(arr);
    }
    if (n.condChild) j["cond"] = RebuildRawDef(*n.condChild);
    if (n.thenChild) j["then"] = RebuildRawDef(*n.thenChild);
    if (n.elseChild) j["else"] = RebuildRawDef(*n.elseChild);
    if (n.singleChild) j["child"] = RebuildRawDef(*n.singleChild);
    if (n.untilChild) j["until"] = RebuildRawDef(*n.untilChild);
    if (n.doChild) j["do"] = RebuildRawDef(*n.doChild);
    if (n.otherwiseChild) j["otherwise"] = RebuildRawDef(*n.otherwiseChild);
    if (!n.catchHandlers.empty() && j.contains("handlers") && j["handlers"].is_array()) {
        for (size_t i = 0; i < n.catchHandlers.size() && i < j["handlers"].size(); ++i) {
            if (n.catchHandlers[i].doNode && j["handlers"][i].is_object()) {
                j["handlers"][i]["do"] = RebuildRawDef(*n.catchHandlers[i].doNode);
            }
        }
    }
    return j;
}

std::unique_ptr<BtNode>* FindNodeSlot(std::unique_ptr<BtNode>& cur,
                                      const BtNode* target,
                                      BtNode** outParent,
                                      size_t* outChildIndex) {
    if (!cur) return nullptr;
    if (cur.get() == target) return &cur;
    for (size_t i = 0; i < cur->children.size(); ++i) {
        if (auto* found = FindNodeSlot(cur->children[i], target, outParent, outChildIndex)) {
            if (cur->children[i].get() == target) {
                if (outParent) *outParent = cur.get();
                if (outChildIndex) *outChildIndex = i;
            }
            return found;
        }
    }
    auto checkSlot = [&](std::unique_ptr<BtNode>& childSlot) -> std::unique_ptr<BtNode>* {
        if (auto* found = FindNodeSlot(childSlot, target, outParent, outChildIndex)) {
            if (childSlot.get() == target && outParent) {
                *outParent = nullptr;
            }
            return found;
        }
        return nullptr;
    };
    if (auto* f = checkSlot(cur->condChild)) return f;
    if (auto* f = checkSlot(cur->thenChild)) return f;
    if (auto* f = checkSlot(cur->elseChild)) return f;
    if (auto* f = checkSlot(cur->singleChild)) return f;
    if (auto* f = checkSlot(cur->untilChild)) return f;
    if (auto* f = checkSlot(cur->doChild)) return f;
    if (auto* f = checkSlot(cur->otherwiseChild)) return f;
    for (auto& h : cur->catchHandlers) {
        if (auto* f = checkSlot(h.doNode)) return f;
    }
    return nullptr;
}

} // namespace

bool BehaviorTree::AppendNode(const std::string& parentNodeKey,
                              const std::string& nodeJsonText,
                              int64_t nowMs,
                              std::string& err) {
    if (!impl_ || !impl_->root) {
        err = "behavior tree is not initialized";
        return false;
    }
    json nodeJson = json::parse(nodeJsonText, nullptr, false);
    if (nodeJson.is_discarded() || !nodeJson.is_object()) {
        err = "invalid JSON object";
        return false;
    }
    BtNode* parent = parentNodeKey.empty()
        ? impl_->root.get()
        : impl_->FindNode(parentNodeKey, id_);
    if (!parent) {
        err = "node not found: " + parentNodeKey;
        return false;
    }
    if (!IsCompositeChildrenType(parent->type)) {
        err = "node '" + parent->nodeKey + "' (type: " + parent->type + ") does not accept appended children";
        return false;
    }
    if (parent->state == "running" && parent->type != "sequence") {
        err = "cannot append to running " + parent->type + " node: " + parent->nodeKey;
        return false;
    }

    std::vector<std::string> usedIds;
    int totalCount = 0;
    CollectOutsideTarget(*impl_->root, nullptr, usedIds, totalCount);

    const std::string childPath = parent->pathKey + ".children[" + std::to_string(parent->children.size()) + "]";
    auto parsed = ParseSingleNodeJson(
        nodeJson, childPath, "child", parent->depth + 1,
        catalog_, defaults_, cwd_, usedIds, totalCount,
        taskqueue_, parent->queueName, err);
    if (!parsed) return false;
    if (!ValidateSubtreeNodeReferences(*parsed, *impl_->root, nullptr, err)) {
        return false;
    }

    parent->children.push_back(std::move(parsed));
    RefreshPathKeys(*impl_->root, "root");
    impl_->rawRootDoc["root"] = RebuildRawDef(*impl_->root);
    usesFileNewer_ = SubtreeUsesFileNewer(*impl_->root);
    BumpVersion(nowMs);
    return true;
}

bool BehaviorTree::InsertNodeAfter(const std::string& afterNodeKey,
                                   const std::string& nodeJsonText,
                                   int64_t nowMs,
                                   std::string& err) {
    if (!impl_ || !impl_->root) {
        err = "behavior tree is not initialized";
        return false;
    }
    if (afterNodeKey.empty()) {
        err = "after node key is required";
        return false;
    }
    json nodeJson = json::parse(nodeJsonText, nullptr, false);
    if (nodeJson.is_discarded() || !nodeJson.is_object()) {
        err = "invalid JSON object";
        return false;
    }
    BtNode* anchor = impl_->FindNode(afterNodeKey, id_);
    if (!anchor) {
        err = "node not found: " + afterNodeKey;
        return false;
    }
    BtNode* parent = nullptr;
    size_t anchorIdx = 0;
    if (!FindNodeSlot(impl_->root, anchor, &parent, &anchorIdx) || !parent ||
        !IsCompositeChildrenType(parent->type)) {
        err = "node '" + anchor->nodeKey + "' is not a child of a composite node";
        return false;
    }
    for (size_t i = anchorIdx + 1; i < parent->children.size(); ++i) {
        if (parent->children[i] && HasActiveSubtreeState(*parent->children[i])) {
            err = "cannot insert before running sibling: " + parent->children[i]->nodeKey;
            return false;
        }
    }

    std::vector<std::string> usedIds;
    int totalCount = 0;
    CollectOutsideTarget(*impl_->root, nullptr, usedIds, totalCount);

    const std::string childPath = parent->pathKey + ".children[" + std::to_string(anchorIdx + 1) + "]";
    auto parsed = ParseSingleNodeJson(
        nodeJson, childPath, "child", parent->depth + 1,
        catalog_, defaults_, cwd_, usedIds, totalCount,
        taskqueue_, parent->queueName, err);
    if (!parsed) return false;
    if (!ValidateSubtreeNodeReferences(*parsed, *impl_->root, nullptr, err)) {
        return false;
    }

    parent->children.insert(parent->children.begin() + static_cast<ptrdiff_t>(anchorIdx + 1), std::move(parsed));
    RefreshPathKeys(*impl_->root, "root");
    impl_->rawRootDoc["root"] = RebuildRawDef(*impl_->root);
    usesFileNewer_ = SubtreeUsesFileNewer(*impl_->root);
    BumpVersion(nowMs);
    return true;
}

bool BehaviorTree::ReplaceNode(const std::string& targetNodeKey,
                               const std::string& nodeJsonText,
                               int64_t nowMs,
                               std::string& err) {
    if (!impl_ || !impl_->root) {
        err = "behavior tree is not initialized";
        return false;
    }
    if (targetNodeKey.empty()) {
        err = "target node key is required";
        return false;
    }
    json nodeJson = json::parse(nodeJsonText, nullptr, false);
    if (nodeJson.is_discarded() || !nodeJson.is_object()) {
        err = "invalid JSON object";
        return false;
    }
    BtNode* target = impl_->FindNode(targetNodeKey, id_);
    if (!target) {
        err = "node not found: " + targetNodeKey;
        return false;
    }
    if (target->inTaskGraph) {
        err = "cannot change task '" + target->nodeKey + "' inside a taskgraph; start a new tree";
        return false;
    }
    if (HasActiveSubtreeState(*target)) {
        err = "cannot replace running node: " + target->nodeKey;
        return false;
    }
    if (!nodeJson.contains("id") && !target->id.empty()) {
        nodeJson["id"] = target->id;
    }

    std::vector<std::string> outsideIds;
    int outsideCount = 0;
    CollectOutsideTarget(*impl_->root, target, outsideIds, outsideCount);

    auto parsed = ParseSingleNodeJson(
        nodeJson, target->pathKey, target->role, target->depth,
        catalog_, defaults_, cwd_, outsideIds, outsideCount,
        taskqueue_, target->queueName, err);
    if (!parsed) return false;
    if (!ValidateSubtreeNodeReferences(*parsed, *impl_->root, target, err)) {
        return false;
    }

    auto* slot = FindNodeSlot(impl_->root, target, nullptr, nullptr);
    if (!slot) {
        err = "internal error locating node slot: " + targetNodeKey;
        return false;
    }
    *slot = std::move(parsed);
    RefreshPathKeys(*impl_->root, "root");
    impl_->rawRootDoc["root"] = RebuildRawDef(*impl_->root);
    usesFileNewer_ = SubtreeUsesFileNewer(*impl_->root);
    BumpVersion(nowMs);
    return true;
}

bool BehaviorTree::PruneNode(const std::string& targetNodeKey,
                             int64_t nowMs,
                             std::string& err) {
    if (!impl_ || !impl_->root) {
        err = "behavior tree is not initialized";
        return false;
    }
    if (targetNodeKey.empty()) {
        err = "target node key is required";
        return false;
    }
    BtNode* target = impl_->FindNode(targetNodeKey, id_);
    if (!target) {
        err = "node not found: " + targetNodeKey;
        return false;
    }
    BtNode* parent = nullptr;
    size_t idx = 0;
    if (!FindNodeSlot(impl_->root, target, &parent, &idx) || !parent ||
        !IsCompositeChildrenType(parent->type)) {
        err = "node '" + target->nodeKey + "' cannot be pruned (only composite children can be pruned)";
        return false;
    }
    if (HasActiveSubtreeState(*target)) {
        err = "cannot prune running node: " + target->nodeKey;
        return false;
    }
    for (size_t i = idx + 1; i < parent->children.size(); ++i) {
        if (parent->children[i] && HasActiveSubtreeState(*parent->children[i])) {
            err = "cannot prune node before running sibling: " + parent->children[i]->nodeKey;
            return false;
        }
    }
    parent->children.erase(parent->children.begin() + static_cast<ptrdiff_t>(idx));
    RefreshPathKeys(*impl_->root, "root");
    impl_->rawRootDoc["root"] = RebuildRawDef(*impl_->root);
    usesFileNewer_ = SubtreeUsesFileNewer(*impl_->root);
    BumpVersion(nowMs);
    return true;
}

} // namespace pc
