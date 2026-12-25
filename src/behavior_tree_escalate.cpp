#include "behavior_tree_internal.h"
#include "common.h"
#include "output_digest.h"

#include <algorithm>
#include <iterator>
#include <sstream>

namespace pc {

namespace {

std::string TruncateUtf8Bytes(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t n = maxBytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
    return s.substr(0, n) + " ...[truncated, " + std::to_string(s.size()) + " bytes]";
}

bool FindPathToNode(const BtNode* cur, const BtNode* target, std::vector<const BtNode*>& path) {
    if (!cur) return false;
    path.push_back(cur);
    if (cur == target) return true;
    for (const auto& c : cur->children) {
        if (FindPathToNode(c.get(), target, path)) return true;
    }
    if (FindPathToNode(cur->condChild.get(), target, path)) return true;
    if (FindPathToNode(cur->thenChild.get(), target, path)) return true;
    if (FindPathToNode(cur->elseChild.get(), target, path)) return true;
    if (FindPathToNode(cur->singleChild.get(), target, path)) return true;
    if (FindPathToNode(cur->untilChild.get(), target, path)) return true;
    if (FindPathToNode(cur->otherwiseChild.get(), target, path)) return true;
    for (const auto& h : cur->catchHandlers) {
        if (FindPathToNode(h.doNode.get(), target, path)) return true;
    }
    path.pop_back();
    return false;
}

void CollectVisitedNodes(const BtNode* cur, std::vector<const BtNode*>& out) {
    if (!cur) return;
    if (cur->hasStatus) out.push_back(cur);
    for (const auto& c : cur->children) CollectVisitedNodes(c.get(), out);
    CollectVisitedNodes(cur->condChild.get(), out);
    CollectVisitedNodes(cur->thenChild.get(), out);
    CollectVisitedNodes(cur->elseChild.get(), out);
    CollectVisitedNodes(cur->singleChild.get(), out);
    CollectVisitedNodes(cur->untilChild.get(), out);
    CollectVisitedNodes(cur->otherwiseChild.get(), out);
    for (const auto& h : cur->catchHandlers) {
        CollectVisitedNodes(h.doNode.get(), out);
    }
}

const BtNode* FindActiveEscalation(const BtNode* cur, const std::string& nodeKey, const std::string& btId) {
    if (!cur) return nullptr;
    if (cur->type == "escalate" && cur->state == "running") {
        if (nodeKey.empty() ||
            cur->id == nodeKey || cur->pathKey == nodeKey || cur->nodeKey == nodeKey ||
            btId + "/" + cur->id == nodeKey || btId + "/" + cur->pathKey == nodeKey ||
            btId + "/" + cur->nodeKey == nodeKey) {
            return cur;
        }
    }
    for (const auto& c : cur->children) {
        if (const BtNode* f = FindActiveEscalation(c.get(), nodeKey, btId)) return f;
    }
    if (const BtNode* f = FindActiveEscalation(cur->condChild.get(), nodeKey, btId)) return f;
    if (const BtNode* f = FindActiveEscalation(cur->thenChild.get(), nodeKey, btId)) return f;
    if (const BtNode* f = FindActiveEscalation(cur->elseChild.get(), nodeKey, btId)) return f;
    if (const BtNode* f = FindActiveEscalation(cur->singleChild.get(), nodeKey, btId)) return f;
    if (const BtNode* f = FindActiveEscalation(cur->untilChild.get(), nodeKey, btId)) return f;
    if (const BtNode* f = FindActiveEscalation(cur->otherwiseChild.get(), nodeKey, btId)) return f;
    for (const auto& h : cur->catchHandlers) {
        if (const BtNode* f = FindActiveEscalation(h.doNode.get(), nodeKey, btId)) return f;
    }
    return nullptr;
}

} // namespace

bool BehaviorTree::Impl::FailIfUnattended(BehaviorTree& bt, BtNode& node, int64_t nowMs,
                                          const std::string& detail) {
    auto unattended = bt.vars_.find("bt.unattended");
    if (unattended == bt.vars_.end() || unattended->second != "1") return false;
    node.escalateDeadlineMs = 0;
    node.fallbackDeadlineMs = 0;
    node.state = "failed";
    node.detail = detail;
    bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
    return true;
}

void BehaviorTree::Impl::FallbackToSupervisorOrFail(BehaviorTree& bt, BtNode& node, int64_t nowMs,
                                                    const std::string& reason,
                                                    const std::string& eventName) {
    node.fallbackJobId.clear();
    node.fallbackLaunched = false;
    node.fallbackDeadlineMs = 0;
    node.fallbackCandidates.clear();
    node.fallbackCandidateIndex = 0;
    if (FailIfUnattended(bt, node, nowMs, "escalationUnattended: " + reason)) {
        return;
    }
    node.escalateDeadlineMs = 0;
    // Persisted, so a core restart keeps waiting for the supervisor instead of reviving the
    // finished Auto job or re-arming the Auto and timeout deadlines.
    node.escalateDirectToSv = true;
    bt.EmitEvent(nowMs, eventName, node.nodeKey, kBtWaitLlmSupervisor, reason, node.runs);
    bt.BumpVersion(nowMs);
}

void BehaviorTree::Impl::StartEscalateNode(BehaviorTree& bt, BtNode& node, int64_t nowMs) {
    std::string expandedQuestion, expandedGuidance, expandedIntent, undefVar;
    if (!ExpandString(bt, node.question, false, expandedQuestion, undefVar) ||
        !ExpandString(bt, node.guidance, false, expandedGuidance, undefVar) ||
        !ExpandString(bt, bt.intent_, false, expandedIntent, undefVar)) {
        node.hasStatus = true;
        node.state = "failed";
        node.detail = "undefinedVar: " + undefVar;
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
        return;
    }

    node.hasStatus = true;
    node.state = "running";
    node.runs++;
    node.detail.clear();
    node.answer.clear();
    node.rationale.clear();
    node.lastStartMs = nowMs;
    node.lastStartTimestamp = FormatEpochMsIso(nowMs);
    node.escalateDeadlineMs = nowMs + static_cast<int64_t>(node.escalateTimeoutSec) * 1000;
    node.fallbackLaunched = false;
    if (node.escalateDirectToSv) {
        // When catch exceeds maxRetries and enters otherwise(escalate), skip Auto fallback
        // and wait directly for the supervisor (or fail if unattended).
        // A stalled step passes its own reason on, so an unattended tree fails with that reason.
        const std::string directWhy = node.escalateDirectReason.empty()
            ? std::string("escalationUnattended: catch maxRetries exceeded")
            : node.escalateDirectReason;
        if (FailIfUnattended(bt, node, nowMs, directWhy)) {
            return;
        }
        node.fallbackDeadlineMs = 0;
        node.escalateDeadlineMs = 0;
    } else {
        // If the definition did not name a fallback, use the configured supervisor LLM list
        // (escalate_fallback_list / escalate_fallback_after_sec in config.json) so an LLM can
        // answer instead of leaving the tree parked until someone calls bt_resume.
        ApplyDefaultEscalateFallback(bt, node, nowMs);
        if (node.fallback.enabled && node.fallback.afterSec > 0) {
            node.fallbackDeadlineMs = nowMs + static_cast<int64_t>(node.fallback.afterSec) * 1000;
        } else {
            node.fallbackDeadlineMs = 0;
        }
    }

    // Build decision packet (section 5.6)
    BtEscalationPacket pkt;
    pkt.btId = bt.id_;
    pkt.nodeKey = node.nodeKey;
    pkt.run = node.runs;
    pkt.intent = expandedIntent;
    pkt.question = expandedQuestion;
    pkt.guidance = expandedGuidance;
    pkt.expect = node.expect;

    std::vector<const BtNode*> pathNodes;
    FindPathToNode(root.get(), &node, pathNodes);
    std::vector<const BtNode*> visitedNodes;
    CollectVisitedNodes(root.get(), visitedNodes);

    json pathArr = json::array();
    for (const BtNode* pn : visitedNodes) {
        json entry;
        entry["node"] = pn->nodeKey;
        entry["path"] = pn->pathKey;
        entry["type"] = pn->type;
        entry["state"] = pn->state;
        entry["runs"] = pn->runs;
        if (pn->maxCount > 0) entry["max"] = pn->maxCount;
        if (!pn->detail.empty()) entry["detail"] = pn->detail;
        pathArr.push_back(std::move(entry));
    }

    // The step that just failed (bt.failedStep) always goes first, even when include.logs does
    // not name it. Each node appears once.
    std::vector<std::string> logRefs;
    {
        std::string failedStep;
        LookupVar(bt, "bt.failedStep", failedStep);
        const BtNode* failedNode = failedStep.empty() ? nullptr : FindNodeConst(failedStep, bt.id_);
        if (failedNode && failedNode->state == "failed") logRefs.push_back(failedStep);
        for (const std::string& ref : node.include.logs) {
            if (std::find(logRefs.begin(), logRefs.end(), ref) == logRefs.end()) logRefs.push_back(ref);
        }
    }

    json logsObj = json::object();
    int logLines = node.include.logLines > 0 ? node.include.logLines : 100;
    for (const std::string& logNodeRef : logRefs) {
        const BtNode* ln = FindNodeConst(logNodeRef, bt.id_);
        std::string tail;
        if (ln) {
            if (!ln->lastLogFile.empty()) {
                const size_t tailLines = static_cast<size_t>(std::max(logLines, 200));
                tail = StripAnsiCodes(ToValidUtf8(ReadFileTailLinesWide(Utf8ToWide(ln->lastLogFile), tailLines)));
            }
            if (tail.empty()) {
                tail = ln->lastLogTail;
            }
            if (tail.size() > kDefaultOutputDigestBudget) {
                OutputDigestOptions opts;
                opts.budgetBytes = kDefaultOutputDigestBudget;
                if (!ln->lastLogFile.empty()) {
                    opts.hintCommand = "hancho-cli logs --id <id> --lines A-B (file: " + ln->lastLogFile + ")";
                }
                tail = BuildOutputDigest(tail, opts).text;
            } else {
                tail = GetTailLines(tail, logLines);
            }
        }
        logsObj[logNodeRef] = tail;
    }

    // A failed node named in include.logs carries its taskqueue diagnosis with it. The
    // supervisor needs the reason (not just the log tail) to decide how to answer.
    json diagnosticsObj = json::object();
    for (const std::string& logNodeRef : logRefs) {
        const BtNode* ln = FindNodeConst(logNodeRef, bt.id_);
        if (ln && ln->state == "failed" && ln->hasFailureDiagnostic) {
            diagnosticsObj[logNodeRef] = ln->failureDiagnostic;
        }
    }

    json incVarsObj = json::object();
    for (const std::string& vn : node.include.vars) {
        std::string v;
        if (LookupVar(bt, vn, v)) incVarsObj[vn] = v;
    }

    json filesObj = json::object();
    size_t fileMaxBytes = node.include.fileMaxBytes > 0 ? node.include.fileMaxBytes : 16384;
    for (const std::string& relFile : node.include.files) {
        std::string expandedRel, u;
        if (!ExpandString(bt, relFile, false, expandedRel, u)) expandedRel = relFile;
        std::wstring fp = ResolveBtPathWide(bt.cwd_, expandedRel);
        filesObj[relFile] = TruncateUtf8Bytes(ReadFileUtf8Wide(fp), fileMaxBytes);
    }

    // Every variable, cut short: a worker's ${<id>.result} can be 64 KB and the packet is
    // read by an LLM. Values the decision really needs go in include.vars, in full.
    json allVarsObj = json::object();
    for (const auto& [k, v] : bt.vars_) allVarsObj[k] = BtVarPreview(v);

    // 101-5: attach the immediately preceding failed worker's engineAttempts, common failed
    // tests (intersection of non-empty failSignatures across candidates), and likelyNotModel.
    const BtNode* failedWorker = nullptr;
    for (auto it = visitedNodes.rbegin(); it != visitedNodes.rend(); ++it) {
        const BtNode* pn = *it;
        if (pn->type == "agent" && pn->state == "failed" &&
            (!pn->engineAttempts.empty() || !pn->switchStoppedReason.empty())) {
            failedWorker = pn;
            break;
        }
        if (pn->type == "exec" && pn->state == "failed" && !pn->blame.empty()) {
            const BtNode* blamed = FindNodeConst(pn->blame, bt.id_);
            if (blamed && blamed->type == "agent" &&
                (!blamed->engineAttempts.empty() || !blamed->switchStoppedReason.empty())) {
                failedWorker = blamed;
                break;
            }
        }
    }
    if (!failedWorker) {
        for (auto it = visitedNodes.rbegin(); it != visitedNodes.rend(); ++it) {
            const BtNode* pn = *it;
            if (pn->type == "agent" &&
                (!pn->engineAttempts.empty() || !pn->switchStoppedReason.empty())) {
                failedWorker = pn;
                break;
            }
        }
    }

    json engineAttemptsObj;
    if (failedWorker) {
        json attArr = json::array();
        std::map<std::string, std::vector<std::string>> candSigs;
        for (const auto& a : failedWorker->engineAttempts) {
            json aj{{"engine", a.engine}, {"model", a.model}, {"result", a.result}};
            if (!a.failureClass.empty()) aj["failureClass"] = a.failureClass;
            if (!a.detail.empty()) aj["detail"] = a.detail;
            if (a.handoff.is_object() && !a.handoff.empty()) aj["handoff"] = a.handoff;
            if (!a.failSignature.empty()) {
                aj["failSignature"] = a.failSignature;
                if (a.result != "skipped") {
                    candSigs[a.engine + "/" + a.model] = a.failSignature;
                }
            }
            attArr.push_back(std::move(aj));
        }
        std::vector<std::string> commonTests;
        if (!candSigs.empty()) {
            auto cit = candSigs.begin();
            commonTests = cit->second;
            std::sort(commonTests.begin(), commonTests.end());
            commonTests.erase(std::unique(commonTests.begin(), commonTests.end()), commonTests.end());
            for (++cit; cit != candSigs.end() && !commonTests.empty(); ++cit) {
                std::vector<std::string> rhs = cit->second;
                std::sort(rhs.begin(), rhs.end());
                rhs.erase(std::unique(rhs.begin(), rhs.end()), rhs.end());
                std::vector<std::string> inter;
                std::set_intersection(commonTests.begin(), commonTests.end(),
                                      rhs.begin(), rhs.end(),
                                      std::back_inserter(inter));
                commonTests = std::move(inter);
            }
        }
        engineAttemptsObj = json{
            {"node", failedWorker->nodeKey},
            {"attempts", std::move(attArr)},
            {"commonFailedTests", commonTests}
        };
        if (!failedWorker->switchStoppedReason.empty()) {
            engineAttemptsObj["stoppedReason"] = failedWorker->switchStoppedReason;
        }
        if (failedWorker->switchStoppedReason == "same_symptom") {
            engineAttemptsObj["likelyNotModel"] = true;
        }
    }

    json pktJson;
    pktJson["btId"] = pkt.btId;
    pktJson["node"] = pkt.nodeKey;
    pktJson["run"] = pkt.run;
    pktJson["intent"] = pkt.intent;
    pktJson["question"] = pkt.question;
    pktJson["guidance"] = pkt.guidance;
    pktJson["expect"] = pkt.expect;
    pktJson["path"] = pathArr;
    pktJson["include"] = {
        {"logs", logsObj},
        {"diagnostics", diagnosticsObj},
        {"vars", incVarsObj},
        {"files", filesObj}
    };
    pktJson["vars"] = allVarsObj;
    if (engineAttemptsObj.is_object()) {
        pktJson["engineAttempts"] = engineAttemptsObj;
    }
    pktJson["howToAnswer"] = {
        {"tool", "bt_resume"},
        {"bt", pkt.btId},
        {"node", pkt.nodeKey},
        {"required", json::array({"answer", "rationale"})}
    };
    pkt.json = pktJson.dump(2, ' ', false, json::error_handler_t::replace);

    std::ostringstream md;
    md << "# Escalation Decision Packet: " << pkt.btId << " / " << pkt.nodeKey << "\n\n";
    if (!pkt.intent.empty()) md << "## Intent\n" << pkt.intent << "\n\n";
    md << "## Question\n" << pkt.question << "\n\n";
    if (!pkt.guidance.empty()) md << "## Guidance\n" << pkt.guidance << "\n\n";
    if (!pkt.expect.empty()) {
        md << "## Allowed Answers (`expect`)\n";
        for (const auto& ex : pkt.expect) md << "- `" << ex << "`\n";
        md << "\n";
    }
    md << "## Execution Path & Node History\n";
    for (const BtNode* pn : visitedNodes) {
        md << "- `" << pn->nodeKey << "` (" << pn->type << "): " << pn->state;
        if (pn->maxCount > 0) md << " " << pn->runs << "/" << pn->maxCount;
        else if (pn->runs > 0) md << " (" << pn->runs << " runs)";
        if (!pn->detail.empty()) md << " - " << pn->detail;
        md << "\n";
    }
    md << "\n";
    if (!logsObj.empty()) {
        md << "## Included Logs\n";
        for (auto it = logsObj.begin(); it != logsObj.end(); ++it) {
            md << "### " << it.key() << "\n```\n" << it.value().get<std::string>() << "\n```\n\n";
        }
    }
    if (!diagnosticsObj.empty()) {
        md << "## Included Failure Diagnostics\n";
        for (auto it = diagnosticsObj.begin(); it != diagnosticsObj.end(); ++it) {
            md << "### " << it.key() << "\n```json\n"
               << it.value().dump(2, ' ', false, json::error_handler_t::replace) << "\n```\n\n";
        }
    }
    if (!filesObj.empty()) {
        md << "## Included Files\n";
        for (auto it = filesObj.begin(); it != filesObj.end(); ++it) {
            md << "### " << it.key() << "\n```\n" << it.value().get<std::string>() << "\n```\n\n";
        }
    }
    if (!allVarsObj.empty()) {
        md << "## Variables\n";
        for (auto it = allVarsObj.begin(); it != allVarsObj.end(); ++it) {
            md << "- `" << it.key() << "` = `" << it.value().get<std::string>() << "`\n";
        }
        md << "\n";
    }
    if (engineAttemptsObj.is_object()) {
        md << "## Engine Attempts (`" << failedWorker->nodeKey << "`)\n";
        if (engineAttemptsObj.contains("stoppedReason")) {
            md << "- Stopped reason: `" << engineAttemptsObj["stoppedReason"].get<std::string>() << "`\n";
        }
        if (engineAttemptsObj.value("likelyNotModel", false)) {
            md << "- `likelyNotModel`: `true`\n";
        }
        if (engineAttemptsObj.contains("commonFailedTests") && !engineAttemptsObj["commonFailedTests"].empty()) {
            md << "- Common failed tests:";
            for (const auto& t : engineAttemptsObj["commonFailedTests"]) {
                md << " `" << t.get<std::string>() << "`";
            }
            md << "\n";
        }
        for (const auto& aj : engineAttemptsObj["attempts"]) {
            md << "- `" << aj.value("engine", "") << "/" << aj.value("model", "") << "` ("
               << aj.value("result", "") << ")";
            if (aj.contains("failureClass")) md << " [" << aj["failureClass"].get<std::string>() << "]";
            if (aj.contains("handoff")) md << " handoff=" << aj["handoff"].dump();
            md << "\n";
        }
        md << "\n";
    }
    md << "## How to Answer\n";
    md << "Call `bt_resume` with `bt=\"" << pkt.btId << "\"`, `node=\"" << pkt.nodeKey
       << "\"`, `answer`, and a non-empty `rationale` (or write `{\"answer\":...,\"rationale\":...}` to `PC_BT_RESULT_FILE`).\n";
    pkt.markdown = md.str();

    node.currentPacket = std::move(pkt);
    bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, node.state, "", node.runs);
    bt.EmitEvent(nowMs, "escalated", node.nodeKey,
                 node.responderUser ? "waitingForUser" : kBtWaitLlmSupervisor, expandedQuestion, node.runs);

    // An auto-run card has no supervisor polling bt_wait, so an LLM escalation would only
    // sit until the timeout. Fail at once (the packet is still written for inspection)
    // unless a fallback LLM is configured to answer it. A human (responder "user") escalate
    // is left waiting: a person answers it from the dashboard.
    if (!node.responderUser && !node.fallback.enabled) {
        FailIfUnattended(bt, node, nowMs,
                         "escalationUnattended: auto-run card has no supervisor to answer");
    }
}

void BehaviorTree::Impl::ApplyDefaultEscalateFallback(BehaviorTree& bt, BtNode& node, int64_t nowMs) {
    // A human answers a responder "user" escalate; never hand it to an LLM.
    if (node.fallback.enabled || node.responderUser) return;
    AppConfig cfg = LoadAppConfig();
    if (cfg.escalateFallbackAfterSec <= 0) return;
    if (!bt.health_) return;
    // Only opt in when the configured list has a healthy candidate; otherwise keep the
    // existing behaviour (wait for bt_resume, then the escalation timeout).
    bool healthy = false;
    for (const auto& c : bt.health_->Candidates(cfg.escalateFallbackList)) {
        if (!bt.health_->IsDown(c.first, c.second)) {
            healthy = true;
            break;
        }
    }
    if (!healthy) return;

    node.fallback.enabled = true;
    node.fallback.afterSec = cfg.escalateFallbackAfterSec;
    node.fallback.list = cfg.escalateFallbackList;
    node.fallbackDeadlineMs = nowMs + static_cast<int64_t>(node.fallback.afterSec) * 1000;
    // Keep the decision in the definition so a core restart restores the same fallback.
    if (node.rawDef.is_object()) {
        node.rawDef["fallback"] = {
            {"afterSec", node.fallback.afterSec},
            {"list", node.fallback.list}
        };
    }
}

void BehaviorTree::Impl::LaunchEscalateFallback(BehaviorTree& bt, BtNode& node, int64_t nowMs) {
    node.fallbackLaunched = true;
    node.fallbackDeadlineMs = 0;
    if (!bt.runner_) {
        FallbackToSupervisorOrFail(bt, node, nowMs,
                                   "auto-run card has no runner for fallback LLM",
                                   "escalationNoFallback");
        return;
    }

    node.launchSeq++;
    std::string proposedId = bt.id_ + "-" + node.nodeKey + "-" + std::to_string(node.launchSeq);
    BtWorkerSpec wspec;
    wspec.btId = bt.id_;
    wspec.nodeId = node.id;
    wspec.nodeKey = node.nodeKey;
    wspec.run = node.runs;
    wspec.proposedJobId = proposedId;
    wspec.role = "consult";
    // Proxy-answer candidates, in order, skipping engines marked down and duplicates:
    //   1. the node's own fallback (for a card: the card's escalateFallback, else the task's)
    //      - its engine/model, then its list;
    //   2. its alternates (for a card: the task's escalateFallback after the card's);
    //   3. the system list (config.json escalate_fallback_list), then the consult list.
    // With no usable candidate the escalate keeps waiting for an LLM (bt_resume) and does not
    // time out to a default answer.
    if (node.fallbackCandidates.empty()) {
        std::vector<BtEngineChoice> usable;
        auto have = [&usable](const std::string& e, const std::string& m) {
            for (const auto& u : usable) if (u.engine == e && u.model == m) return true;
            return false;
        };
        auto addPair = [&](const std::string& engine, const std::string& model, const std::string& source) {
            if (engine.empty() && model.empty()) return;
            const std::string e = !engine.empty()
                ? engine
                : (!bt.workerDefaults_.engine.empty() ? bt.workerDefaults_.engine
                                                      : (bt.catalog_ ? bt.catalog_->DefaultEngine() : "agy"));
            const std::string m = !model.empty()
                ? model
                : ((engine.empty() || engine == bt.workerDefaults_.engine) ? bt.workerDefaults_.model : "");
            if (bt.health_ && bt.health_->IsDown(e, m)) return;
            if (!have(e, m)) usable.push_back({e, m, "", source});
        };
        auto addList = [&](const std::string& list) {
            if (list.empty() || !bt.health_) return;
            for (const auto& c : bt.health_->Candidates(list)) {
                if (bt.health_->IsDown(c.first, c.second)) continue;
                if (!have(c.first, c.second)) usable.push_back({c.first, c.second, list, list + " list"});
            }
        };
        addPair(node.fallback.engine, node.fallback.model, "authored fallback");
        addList(node.fallback.list);
        for (const auto& a : node.fallback.alternates) {
            addPair(a.engine, a.model, "alternate fallback");
            addList(a.list);
        }
        addList(LoadAppConfig().escalateFallbackList);
        addList("consult");
        if (usable.empty()) {
            // Nothing can answer: fail immediately if unattended, else wait for the supervisor.
            FallbackToSupervisorOrFail(bt, node, nowMs,
                                       "no proxy LLM available (card, task, system lists); waiting for an answer",
                                       "escalationNoFallback");
            return;
        }
        node.fallbackCandidates = std::move(usable);
        node.fallbackCandidateIndex = 0;
    }
    if (node.fallbackCandidateIndex >= node.fallbackCandidates.size()) {
        // Every candidate was tried: fail immediately if unattended, else wait for the supervisor.
        FallbackToSupervisorOrFail(bt, node, nowMs,
                                   "no fallback LLM candidate available",
                                   "escalationNoFallback");
        return;
    }
    const BtEngineChoice& cand = node.fallbackCandidates[node.fallbackCandidateIndex];
    wspec.engine = cand.engine;
    wspec.model = cand.model;
    node.lastEngine = cand.engine;
    node.lastModel = cand.model;
    wspec.prompt = node.currentPacket.markdown;
    wspec.summary = "Fallback escalation for " + node.nodeKey;
    wspec.cwd = bt.cwd_;
    wspec.timeoutSec = node.escalateTimeoutSec > 0 ? node.escalateTimeoutSec : 1200;
    wspec.outputSchema = R"({"type":"object","required":["answer","rationale"],"properties":{"answer":{"type":"string"},"rationale":{"type":"string"}}})";
    std::string jobId = bt.runner_->StartWorker(wspec);

    if (!jobId.empty()) {
        node.fallbackJobId = jobId;
        node.jobs.push_back(jobId);
        runningJobs[jobId] = RunningJobInfo{&node, true, true};
        bt.BumpVersion(nowMs);
    } else {
        // The runner refused to launch the fallback worker: fall back to SV (or fail if unattended).
        FallbackToSupervisorOrFail(bt, node, nowMs,
                                   "fallback worker launch refused",
                                   "escalationFallbackFailed");
    }
}

bool BehaviorTree::Impl::ApplyEscalateAnswer(BehaviorTree& bt,
                                             BtNode& node,
                                             const std::string& answer,
                                             const std::string& rationale,
                                             const std::map<std::string, std::string>& extraVars,
                                             int64_t nowMs,
                                             std::string& err) {
    // Check non-empty rationale (trim whitespace)
    bool rationaleNonEmpty = false;
    for (unsigned char c : rationale) {
        if (!std::isspace(c)) { rationaleNonEmpty = true; break; }
    }
    if (!rationaleNonEmpty) {
        err = "rationale must not be empty";
        return false;
    }
    if (answer.empty()) {
        err = "answer must not be empty";
        return false;
    }
    // "takeover" is always a legal answer, even when expect does not list it (task 090-3).
    const bool isTakeover = (answer == "takeover");
    // "stop" means the tree must stop: the escalate node has to fail so the catch/otherwise
    // chain does not turn it into a success (which used to advance dependent cards).
    const bool isStop = (answer == "stop");
    if (!isTakeover && !node.expect.empty()) {
        if (std::find(node.expect.begin(), node.expect.end(), answer) == node.expect.end()) {
            err = "answer '" + answer + "' is not in allowed expect list";
            return false;
        }
    }

    // Cancel fallback job if still running
    if (!node.fallbackJobId.empty()) {
        std::string fbId = node.fallbackJobId;
        node.fallbackJobId.clear();
        runningJobs.erase(fbId);
        if (bt.runner_) bt.runner_->CancelJob(fbId);
    }

    node.escalateDeadlineMs = 0;
    node.fallbackDeadlineMs = 0;
    node.answer = answer;
    node.rationale = rationale;
    node.state = isStop ? "failed" : "succeeded";
    node.detail = isStop ? "stop" : "";
    if (isTakeover) {
        node.takenOver = true;
        node.takeover = json::object();
        node.takeover["by"] = "mcp";
        node.takeover["reason"] = rationale;
        node.takeover["at"] = GetCurrentTimestampStr();
    }

    std::string ansVar = (!node.id.empty() ? node.id : node.nodeKey) + ".answer";
    bt.vars_[ansVar] = answer;
    bt.EmitEvent(nowMs, "varSet", node.nodeKey, node.state, "", node.runs, ansVar, answer);

    for (const auto& [k, v] : extraVars) {
        bt.vars_[k] = v;
        bt.EmitEvent(nowMs, "varSet", node.nodeKey, node.state, "", node.runs, k, v);
    }

    bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
    return true;
}

namespace {

// The escalate node an answer is for, or nullptr with `err` set when it is not waiting for one.
BtNode* FindAnswerTarget(BtNode* named, bool byName, const BtNode* active, const std::string& nodeKey,
                         std::string& err) {
    BtNode* target = byName ? named : const_cast<BtNode*>(active);
    if (!target || target->type != "escalate") {
        err = "escalate node not found: " + nodeKey;
        return nullptr;
    }
    if (target->state != "running") {
        err = "escalate node '" + target->nodeKey + "' is not waiting for an answer";
        return nullptr;
    }
    return target;
}

} // namespace

bool BehaviorTree::Resume(const std::string& nodeKey,
                          const std::string& answer,
                          const std::string& rationale,
                          const std::map<std::string, std::string>& vars,
                          int64_t nowMs,
                          std::string& err) {
    err.clear();
    if (!impl_ || !impl_->root) {
        err = "behavior tree is not loaded";
        return false;
    }
    const bool byName = !nodeKey.empty();
    BtNode* target = FindAnswerTarget(byName ? impl_->FindNode(nodeKey, id_) : nullptr, byName,
                                      byName ? nullptr : FindActiveEscalation(impl_->root.get(), "", id_),
                                      nodeKey, err);
    if (!target) return false;

    if (!impl_->ApplyEscalateAnswer(*this, *target, answer, rationale, vars, nowMs, err)) {
        return false;
    }

    if (IsWaitDecisionState(state_)) state_ = "running";
    Tick(nowMs);
    return true;
}

bool BehaviorTree::TakeOver(const std::string& nodeKey, const std::string& rationale,
                            const std::map<std::string, std::string>& vars, int64_t nowMs,
                            std::string& err) {
    err.clear();
    if (!impl_ || !impl_->root) {
        err = "behavior tree is not loaded";
        return false;
    }
    const bool byName = !nodeKey.empty();
    BtNode* target = FindAnswerTarget(byName ? impl_->FindNode(nodeKey, id_) : nullptr, byName,
                                      byName ? nullptr : FindActiveEscalation(impl_->root.get(), "", id_),
                                      nodeKey, err);
    if (!target) return false;
    if (state_ == "succeeded" || state_ == "failed" || state_ == "cancelled") {
        err = "behavior tree has already ended (" + state_ + ")";
        return false;
    }
    if (!impl_->ApplyEscalateAnswer(*this, *target, "takeover", rationale, vars, nowMs, err)) {
        return false;
    }
    // No Tick: the tree must not go on, not even to its own end as succeeded.
    Cancel(nowMs);
    detail_ = "taken over by the supervisor";
    return true;
}

bool BehaviorTree::GetEscalationPacket(const std::string& nodeKey, BtEscalationPacket& out) const {
    if (!impl_ || !impl_->root) return false;
    const BtNode* n = FindActiveEscalation(impl_->root.get(), nodeKey, id_);
    if (!n && !nodeKey.empty()) {
        n = impl_->FindNodeConst(nodeKey, id_);
    }
    if (!n || n->type != "escalate" || n->currentPacket.json.empty()) return false;
    out = n->currentPacket;
    return true;
}

BtEscalationPacket BehaviorTree::GetCurrentEscalationPacket() const {
    BtEscalationPacket out;
    GetEscalationPacket("", out);
    return out;
}

std::string BehaviorTree::GetEscalationPacketJson(const std::string& nodeKey) const {
    BtEscalationPacket out;
    return GetEscalationPacket(nodeKey, out) ? out.json : "";
}

std::string BehaviorTree::GetEscalationPacketMarkdown(const std::string& nodeKey) const {
    BtEscalationPacket out;
    return GetEscalationPacket(nodeKey, out) ? out.markdown : "";
}

} // namespace pc
