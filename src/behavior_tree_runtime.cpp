#include "behavior_tree_internal.h"
#include "common.h"
#include "output_digest.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <regex>
#include <sstream>

namespace pc {

namespace {

std::string TruncateUtf8Bytes(std::string s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t n = maxBytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
    s.resize(n);
    return s;
}

// Lines that Hancho appends after a process ends (process_manager*.cpp): the "=" rule, the
// "[Hancho] Process Exited" banner and its key/value lines. They are not command output.
bool IsExitBannerLine(const std::string& rawLine) {
    size_t b = 0;
    while (b < rawLine.size() && std::isspace(static_cast<unsigned char>(rawLine[b]))) ++b;
    const std::string line = rawLine.substr(b);
    if (line.empty()) return true;
    if (line.find_first_not_of('=') == std::string::npos) return true;
    static const char* const kBannerPrefixes[] = {
        "[Hancho] Process Exited", "Exit Code", "End Time", "Uptime", "Done File"};
    for (const char* prefix : kBannerPrefixes) {
        if (line.compare(0, std::strlen(prefix), prefix) == 0) return true;
    }
    return false;
}

// The last 8 non-blank output lines before Hancho's exit banner. Falls back to the raw last 8
// lines when the log holds nothing but the banner.
std::string BuildFailedLogTail(const std::string& logTail) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= logTail.size()) {
        size_t end = logTail.find('\n', start);
        std::string line = end == std::string::npos ? logTail.substr(start)
                                                    : logTail.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    size_t last = lines.size();
    while (last > 0 && IsExitBannerLine(lines[last - 1])) --last;

    std::vector<std::string> picked;
    for (size_t i = last; i > 0 && picked.size() < 8; --i) {
        const std::string& line = lines[i - 1];
        if (line.find_first_not_of(" \t") == std::string::npos) continue;
        picked.push_back(line);
    }
    if (picked.empty()) return GetTailLines(logTail, 8);

    std::string out;
    for (size_t i = picked.size(); i > 0; --i) {
        out += picked[i - 1];
        if (i > 1) out += '\n';
    }
    return out;
}

std::string XmlAttrValue(const std::string& tag, const std::string& name) {
    size_t pos = 0;
    while ((pos = tag.find(name, pos)) != std::string::npos) {
        const bool startOk = pos > 0 && std::isspace(static_cast<unsigned char>(tag[pos - 1]));
        size_t eq = pos + name.size();
        while (eq < tag.size() && std::isspace(static_cast<unsigned char>(tag[eq]))) ++eq;
        if (!startOk || eq >= tag.size() || tag[eq] != '=') { pos += name.size(); continue; }
        size_t q = eq + 1;
        while (q < tag.size() && std::isspace(static_cast<unsigned char>(tag[q]))) ++q;
        if (q >= tag.size() || (tag[q] != '"' && tag[q] != '\'')) return "";
        size_t end = tag.find(tag[q], q + 1);
        if (end == std::string::npos) return "";
        std::string v = tag.substr(q + 1, end - q - 1);
        auto replaceAll = [&](const std::string& from, const std::string& to) {
            size_t p = 0;
            while ((p = v.find(from, p)) != std::string::npos) {
                v.replace(p, from.size(), to);
                p += to.size();
            }
        };
        replaceAll("&lt;", "<");
        replaceAll("&gt;", ">");
        replaceAll("&quot;", "\"");
        replaceAll("&apos;", "'");
        replaceAll("&amp;", "&");
        return v;
    }
    return "";
}

std::vector<std::string> ExtractFailedTestNamesFromXml(const std::string& xml) {
    std::vector<std::string> out;
    size_t pos = 0;
    bool inCase = false;
    bool caseFailed = false;
    std::string caseName;
    auto closeCase = [&]() {
        if (!inCase) return;
        if (caseFailed) out.push_back(caseName.empty() ? "(unnamed)" : caseName);
        inCase = false;
    };
    while ((pos = xml.find('<', pos)) != std::string::npos) {
        size_t end = xml.find('>', pos);
        if (end == std::string::npos) break;
        std::string tag = xml.substr(pos + 1, end - pos - 1);
        pos = end + 1;
        if (tag.empty() || tag[0] == '?' || tag[0] == '!') continue;
        size_t n = 0;
        while (n < tag.size() && !std::isspace(static_cast<unsigned char>(tag[n])) && tag[n] != '/') ++n;
        std::string name = tag.substr(0, n);
        const bool selfClosing = !tag.empty() && tag.back() == '/';
        if (name == "testcase") {
            closeCase();
            std::string cls = XmlAttrValue(tag, "classname");
            std::string nm = XmlAttrValue(tag, "name");
            caseName = cls.empty() ? nm : (cls + "." + nm);
            inCase = true;
            caseFailed = false;
            if (selfClosing) closeCase();
        } else if (name == "/testcase") {
            closeCase();
        } else if (inCase && (name == "failure" || name == "error")) {
            caseFailed = true;
        } else if (name == "test-case") {
            std::string full = XmlAttrValue(tag, "fullname");
            if (full.empty()) full = XmlAttrValue(tag, "name");
            std::string res = XmlAttrValue(tag, "result");
            for (char& c : res) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (res == "failed" || res == "failure" || res == "error") {
                out.push_back(full.empty() ? "(unnamed)" : full);
            }
        }
    }
    closeCase();
    return out;
}

std::vector<std::string> BuildJobFailSignature(const BtNode& node,
                                               const RunningJobInfo& info,
                                               const std::string& btCwd,
                                               const std::string& logFile,
                                               const std::string& logTail) {
    const std::string effCwd = !info.effectiveCwd.empty()
        ? info.effectiveCwd
        : (!node.cwd.empty() ? node.cwd : btCwd);
    const std::string testReport = !info.expandedTestReport.empty()
        ? info.expandedTestReport
        : node.success.testReport;
    const std::string contentFile = !info.expandedContentFile.empty()
        ? info.expandedContentFile
        : node.success.contentFile;

    std::vector<std::string> sig;
    if (!testReport.empty()) {
        std::string xml = ReadFileUtf8Wide(ResolveBtPathWide(effCwd, testReport));
        if (!xml.empty()) sig = ExtractFailedTestNamesFromXml(xml);
    } else {
        std::string text;
        if (!contentFile.empty()) {
            text = ReadFileUtf8Wide(ResolveBtPathWide(effCwd, contentFile));
        } else {
            if (!logFile.empty()) text = ToValidUtf8(ReadFileUtf8Wide(Utf8ToWide(logFile)));
            if (text.empty()) text = logTail;
        }
        if (!text.empty()) {
            const std::string pattern = node.failLineRegex.empty()
                ? std::string("^\\[FAIL\\].*")
                : node.failLineRegex;
            try {
                std::regex re(pattern);
                std::istringstream iss(text);
                std::string line;
                while (std::getline(iss, line)) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (std::regex_search(line, re)) {
                        sig.push_back(TruncateUtf8Bytes(std::move(line), 300));
                        if (sig.size() >= 200) break;
                    }
                }
            } catch (const std::regex_error&) {
            }
        }
    }
    std::sort(sig.begin(), sig.end());
    sig.erase(std::unique(sig.begin(), sig.end()), sig.end());
    return sig;
}

bool IsEnvFailureClass(const std::string& cls) {
    return cls == "resource_conflict" || cls == "permission_denied" ||
           cls == "rate_limited" || cls == "provider_down" || cls == "auth_error";
}

// A blamed job failure that the blamed agent can fix by changing code: the step ran to the end
// and reported a failure (compile error or failed test). Environment classes and build_collision
// are excluded; the card template retries those through their own handlers.
bool IsAgentFixableFailureClass(const std::string& cls) {
    return cls == "exit_nonzero" || cls == "success_check_failed";
}

// Prompt section sent to the blamed agent on its next run. The excerpt is at most 4000 bytes.
std::string BuildBlameFeedbackText(const std::string& step, int exitCode,
                                   const std::string& logFile, const std::string& logTail) {
    constexpr size_t kExcerptBytes = 4000;
    std::string text;
    if (!logFile.empty()) text = ToValidUtf8(ReadFileUtf8Wide(Utf8ToWide(logFile)));
    if (text.empty()) text = logTail;
    pc::OutputDigestOptions opts;
    opts.budgetBytes = kExcerptBytes;
    std::string excerpt = TruncateUtf8Bytes(pc::BuildOutputDigest(text, opts).text, kExcerptBytes);

    std::string out = "## Previous attempt failed\n";
    out += "The step \"" + step + "\" failed after your last change (exit " + std::to_string(exitCode) + ").\n";
    if (!logFile.empty()) out += "Log: " + logFile + "\n";
    out += "\nError excerpt:\n```\n" + excerpt + "\n```\n";
    out += "\nFix these errors in the code. Do not report that the work is already present or already "
           "applied: the \"" + step + "\" step still fails.\n";
    return out;
}

json ExtractWorkerHandoff(const std::string& resultJson) {
    if (resultJson.empty()) return json();
    json resParsed = json::parse(resultJson, nullptr, false);
    if (!resParsed.is_object() || !resParsed.contains("handoff") || !resParsed["handoff"].is_object()) {
        return json();
    }
    json out = json::object();
    for (auto hit = resParsed["handoff"].begin(); hit != resParsed["handoff"].end(); ++hit) {
        std::string val;
        if (hit.value().is_string()) {
            val = hit.value().get<std::string>();
        } else if (!hit.value().is_null()) {
            val = hit.value().dump();
        } else {
            continue;
        }
        if (val.size() > 2000) {
            size_t n = 2000;
            while (n > 0 && (static_cast<unsigned char>(val[n]) & 0xC0) == 0x80) n--;
            val.resize(n);
        }
        out[hit.key()] = std::move(val);
    }
    return out.empty() ? json() : out;
}

void RecordWorkerAttempt(BtNode& node, const std::string& result,
                         const std::string& failureClass, const std::string& detail,
                         const json& handoff) {
    if (node.engineCandidates.empty() && (!handoff.is_object() || handoff.empty())) return;
    BtEngineAttempt attempt;
    attempt.engine = node.lastEngine;
    attempt.model = node.lastModel;
    attempt.result = result;
    attempt.failureClass = failureClass;
    attempt.detail = detail;
    if (!node.engineCandidates.empty() &&
        node.engineCandidateIndex < static_cast<int>(node.engineCandidates.size())) {
        const auto& c = node.engineCandidates[node.engineCandidateIndex];
        attempt.list = c.list;
        attempt.entry = c.entry;
    }
    if (handoff.is_object() && !handoff.empty()) attempt.handoff = handoff;
    node.engineAttempts.push_back(std::move(attempt));
}

BtNode* FindDeepestFailedNode(BtNode* cur) {
    if (!cur || cur->state != "failed") return nullptr;
    for (auto it = cur->children.rbegin(); it != cur->children.rend(); ++it) {
        if (BtNode* f = FindDeepestFailedNode(it->get())) return f;
    }
    if (BtNode* f = FindDeepestFailedNode(cur->elseChild.get())) return f;
    if (BtNode* f = FindDeepestFailedNode(cur->thenChild.get())) return f;
    if (BtNode* f = FindDeepestFailedNode(cur->condChild.get())) return f;
    if (BtNode* f = FindDeepestFailedNode(cur->untilChild.get())) return f;
    if (BtNode* f = FindDeepestFailedNode(cur->singleChild.get())) return f;
    if (BtNode* f = FindDeepestFailedNode(cur->otherwiseChild.get())) return f;
    for (const auto& h : cur->catchHandlers) {
        if (h.doNode) {
            if (BtNode* f = FindDeepestFailedNode(h.doNode.get())) return f;
        }
    }
    return cur;
}

// Lists a node's children in the order they are actually ticked. This is the order used to
// decide which children are "after" the one containing a retry target: their results must be
// discarded so the branch is re-evaluated from the target onwards.
void CollectExecOrderChildren(BtNode& node, std::vector<BtNode*>& out) {
    const std::string& t = node.type;
    if (t == "sequence" || t == "fallback" || t == "parallel" || t == "taskgraph" || t == "foreach") {
        for (const auto& c : node.children) if (c) out.push_back(c.get());
        return;
    }
    if (t == "if") {
        if (node.condChild) out.push_back(node.condChild.get());
        if (node.thenChild) out.push_back(node.thenChild.get());
        if (node.elseChild) out.push_back(node.elseChild.get());
        return;
    }
    if (t == "catch") {
        if (node.singleChild) out.push_back(node.singleChild.get());
        for (const auto& h : node.catchHandlers) if (h.doNode) out.push_back(h.doNode.get());
        if (node.otherwiseChild) out.push_back(node.otherwiseChild.get());
        return;
    }
    if (t == "repeat") {
        if (node.singleChild) out.push_back(node.singleChild.get());
        if (node.untilChild) out.push_back(node.untilChild.get());
        return;
    }
    // retry, invert, forceSuccess, forceFailure, timeout, and any other single-child node.
    if (node.singleChild) out.push_back(node.singleChild.get());
    for (const auto& c : node.children) if (c) out.push_back(c.get());
    if (node.condChild) out.push_back(node.condChild.get());
    if (node.thenChild) out.push_back(node.thenChild.get());
    if (node.elseChild) out.push_back(node.elseChild.get());
    if (node.untilChild) out.push_back(node.untilChild.get());
    if (node.otherwiseChild) out.push_back(node.otherwiseChild.get());
    for (const auto& h : node.catchHandlers) if (h.doNode) out.push_back(h.doNode.get());
}

// Restores the role-specific state of an ancestor so ticking resumes at the child holding
// the target rather than replaying a decision made in the previous run.
void SetReopenRoleState(BtNode& node, BtNode* matched) {
    if (node.type == "if") {
        if (matched == node.condChild.get()) node.ifBranch = 0;
        else if (matched == node.thenChild.get()) node.ifBranch = 1;
        else node.ifBranch = 2;
    } else if (node.type == "catch") {
        if (matched == node.otherwiseChild.get()) {
            node.catchPhase = 3;
        } else if (matched == node.singleChild.get()) {
            node.catchPhase = 0;
            node.catchHandler.clear();
            node.catchHandlerIndex = -1;
        } else {
            node.catchPhase = 1;
            for (size_t i = 0; i < node.catchHandlers.size(); ++i) {
                if (node.catchHandlers[i].doNode.get() == matched) {
                    node.catchHandlerIndex = static_cast<int>(i);
                    break;
                }
            }
        }
    } else if (node.type == "repeat") {
        node.repeatWaitingUntil = (matched == node.untilChild.get());
    }
}

// `bt retry` starts a new run, so the time before it must not use up switchLimits.maxSec.
// Loops inside a run keep the first start: their attempts share the limit.
void ClearFirstStart(BtNode& node) {
    node.firstStartMs = 0;
    std::vector<BtNode*> ordered;
    CollectExecOrderChildren(node, ordered);
    for (BtNode* c : ordered) ClearFirstStart(*c);
}

} // namespace

void BehaviorTree::Impl::ReopenCancelled(BehaviorTree& bt, BtNode& node, bool resetHistory) {
    if (node.state != "skipped") return;
    // A cancelled node gave its own workspace back, and a new one has none of the finished work.
    if (node.type != "sequence" || node.workspace.configured) {
        ResetSubtreeForRun(bt, node, resetHistory);
        ClearFirstStart(node);
        return;
    }
    node.state = "running";
    node.detail.clear();
    for (const auto& c : node.children) ReopenCancelled(bt, *c, resetHistory);
}

bool BehaviorTree::Impl::ReopenAncestorsToTarget(BehaviorTree& bt, BtNode* cur,
                                                 BtNode* target, bool resetCounters) {
    if (!cur) return false;
    if (cur == target) return true;

    std::vector<BtNode*> ordered;
    CollectExecOrderChildren(*cur, ordered);

    int targetIdx = -1;
    for (size_t i = 0; i < ordered.size(); ++i) {
        if (ReopenAncestorsToTarget(bt, ordered[i], target, resetCounters)) {
            targetIdx = static_cast<int>(i);
            break;
        }
    }
    if (targetIdx < 0) return false;

    // Everything after the target's child must be re-evaluated: later sequence/fallback/
    // parallel siblings, an if's other branch, a catch handler/otherwise, a repeat's until,
    // and — crucially — an escalate gate that ran only because an earlier branch failed.
    for (size_t i = static_cast<size_t>(targetIdx) + 1; i < ordered.size(); ++i) {
        ResetSubtreeForRun(bt, *ordered[i], resetCounters);
        ClearFirstStart(*ordered[i]);
    }
    // A step before the target that was cancelled while it ran never finished. The target needs
    // its result, so it runs again first, like a step that never started.
    if (cur->type == "sequence" || cur->type == "parallel" || cur->type == "taskgraph" ||
        cur->type == "foreach") {
        for (size_t i = 0; i < static_cast<size_t>(targetIdx); ++i) {
            ReopenCancelled(bt, *ordered[i], resetCounters);
        }
    }

    cur->state = "running";
    cur->detail.clear();
    if (resetCounters && (cur->type == "retry" || cur->type == "repeat")) {
        cur->runs = 1;
    }
    SetReopenRoleState(*cur, ordered[static_cast<size_t>(targetIdx)]);
    return true;
}

void BehaviorTree::Impl::CollectNextWakeMs(const BtNode& node, int64_t& minWakeMs, bool scheduledOnly) const {
    auto consider = [&](int64_t t) {
        if (t > 0 && (minWakeMs == 0 || t < minWakeMs)) minWakeMs = t;
    };

    if (node.waitingForEngine) consider(node.engineWaitUntilMs);

    if (node.state == "running") {
        consider(node.waitDeadlineMs);
        if (!scheduledOnly) consider(node.timeoutDeadlineMs);  // a time limit, not work
        consider(node.retryDeadlineMs);
        consider(node.escalateDeadlineMs);
        if (!node.fallbackLaunched) consider(node.fallbackDeadlineMs);
    }

    for (const auto& c : node.children) CollectNextWakeMs(*c, minWakeMs, scheduledOnly);
    if (node.condChild) CollectNextWakeMs(*node.condChild, minWakeMs, scheduledOnly);
    if (node.thenChild) CollectNextWakeMs(*node.thenChild, minWakeMs, scheduledOnly);
    if (node.elseChild) CollectNextWakeMs(*node.elseChild, minWakeMs, scheduledOnly);
    if (node.singleChild) CollectNextWakeMs(*node.singleChild, minWakeMs, scheduledOnly);
    if (node.untilChild) CollectNextWakeMs(*node.untilChild, minWakeMs, scheduledOnly);
    if (node.otherwiseChild) CollectNextWakeMs(*node.otherwiseChild, minWakeMs, scheduledOnly);
    for (const auto& h : node.catchHandlers) {
        if (h.doNode) CollectNextWakeMs(*h.doNode, minWakeMs, scheduledOnly);
    }
}

void BehaviorTree::Impl::CheckTimers(BehaviorTree& bt, BtNode& node, int64_t nowMs, bool& anyFired) {
    if (node.state != "running") return;

    // 091-6: a held leaf wakes when its engine may have recovered. All candidates restart
    // from the original one, so a node that had switched away returns to its first choice.
    if (node.waitingForEngine) {
        BtEngineHealthInfo healthInfo = bt.health_
            ? bt.health_->GetEngineHealthInfo(node.lastEngine, node.lastModel)
            : BtEngineHealthInfo{};
        bool stillDown = healthInfo.isDown;
        if (!stillDown || nowMs >= node.engineWaitUntilMs) {
            if (stillDown && TryRecoverDownEngine(bt, node, node.lastEngine, node.lastModel, nowMs)) {
                stillDown = false;
            }
            if (stillDown) {
                healthInfo = bt.health_->GetEngineHealthInfo(node.lastEngine, node.lastModel);
                const int64_t next = std::max(healthInfo.nextProbeAtMs, healthInfo.retryAtMs);
                const int64_t cap = nowMs + 2000;
                node.engineWaitUntilMs = (next > nowMs) ? (next < cap ? next : cap) : (nowMs + 1000);
            } else {
                node.waitingForEngine = false;
                node.engineWaitUntilMs = 0;
                node.state = "idle";
                node.detail.clear();
                if (!node.engineCandidates.empty()) {
                    node.engineCandidateIndex = 0;
                    node.switchFailCounts.clear();
                    node.recentFailSignatures.clear();
                }
                bt.EmitEvent(nowMs, "engineRecovered", node.nodeKey, node.state,
                             "engine recovered: " + node.lastEngine + "/" + node.lastModel, node.runs);
                anyFired = true;
            }
        }
        return;
    }

    if (node.type == "wait" && node.waitDeadlineMs > 0 && nowMs >= node.waitDeadlineMs) {
        node.waitDeadlineMs = 0;
        node.state = "succeeded";
        node.detail.clear();
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, "", node.runs);
        anyFired = true;
        return;
    }

    if (node.type == "timeout" && node.timeoutDeadlineMs > 0 && nowMs >= node.timeoutDeadlineMs) {
        node.timeoutDeadlineMs = 0;
        if (node.singleChild) {
            CancelSubtreeJobs(bt, *node.singleChild, true);
            node.singleChild->state = "failed";
            node.singleChild->detail = "timeout";
        }
        node.state = "failed";
        node.detail = "timeout";
        // The same class as a `task` node past its limit, so a catch handler can match it.
        ApplyFailureDiagnostic(bt, node,
            json{{"class", "timed_out"},
                 {"summary", "did not finish within " + std::to_string(node.sec) + " s"}}.dump(),
            false, nowMs);
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
        anyFired = true;
        return;
    }

    if (node.type == "retry" && node.retryDeadlineMs > 0 && nowMs >= node.retryDeadlineMs) {
        node.retryDeadlineMs = 0;
        anyFired = true;
    }

    if (node.type == "escalate") {
        if (node.escalateDeadlineMs > 0 && nowMs >= node.escalateDeadlineMs) {
            node.escalateDeadlineMs = 0;
            const bool waitingOnAuto = node.fallbackLaunched || !node.fallbackJobId.empty();
            CancelSubtreeJobs(bt, node, false);
            if (waitingOnAuto && !node.responderUser) {
                FallbackToSupervisorOrFail(bt, node, nowMs,
                                           "escalationAutoTimeout: proxy LLM timed out",
                                           "escalationFallbackFailed");
                anyFired = true;
                return;
            }
            // A supervisor answer must not be the only way out of an escalation. When the
            // deadline passes, default to "stop" when the node allows that answer; a proxy
            // fallback (when configured) may still answer earlier via fallback.afterSec.
            const bool allowsStop = node.expect.empty() ||
                std::find(node.expect.begin(), node.expect.end(), "stop") != node.expect.end();
            const std::string detail = "escalationTimeout: no answer within " +
                std::to_string(node.escalateTimeoutSec) + " sec; defaulted to stop";
            std::string err;
            const bool stopped = allowsStop &&
                ApplyEscalateAnswer(bt, node, "stop", detail, {}, nowMs, err);
            if (stopped) {
                bt.EmitEvent(nowMs, "escalationTimeout", node.nodeKey, "stop", detail, node.runs);
            } else {
                node.state = "failed";
                node.detail = "escalationTimeout";
                bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
            }
            anyFired = true;
            return;
        }
        if (!node.fallbackLaunched && node.fallbackDeadlineMs > 0 && nowMs >= node.fallbackDeadlineMs) {
            LaunchEscalateFallback(bt, node, nowMs);
            anyFired = true;
        }
    }

    for (const auto& c : node.children) CheckTimers(bt, *c, nowMs, anyFired);
    if (node.condChild) CheckTimers(bt, *node.condChild, nowMs, anyFired);
    if (node.thenChild) CheckTimers(bt, *node.thenChild, nowMs, anyFired);
    if (node.elseChild) CheckTimers(bt, *node.elseChild, nowMs, anyFired);
    if (node.singleChild) CheckTimers(bt, *node.singleChild, nowMs, anyFired);
    if (node.untilChild) CheckTimers(bt, *node.untilChild, nowMs, anyFired);
    if (node.otherwiseChild) CheckTimers(bt, *node.otherwiseChild, nowMs, anyFired);
    for (const auto& h : node.catchHandlers) {
        if (h.doNode) CheckTimers(bt, *h.doNode, nowMs, anyFired);
    }
}

void BehaviorTree::Tick(int64_t nowMs) {
    if (!impl_ || !impl_->root) return;
    if (state_ == "succeeded" || state_ == "failed" || state_ == "cancelled" || state_ == "paused") return;

    const uint64_t versionBefore = version_;
    const std::string stateBefore = state_;
    impl_->TickNode(*this, *impl_->root, nowMs);
    impl_->ReleaseCompletedWorkspaces(*this, *impl_->root, nowMs);
    if (state_ == "failed" || state_ == "cancelled" || state_ == "succeeded") return;

    if (impl_->root->state == "succeeded") {
        state_ = "succeeded";
        detail_.clear();
        EmitEvent(nowMs, "btSucceeded", id_, state_, "", nodeRuns_);
    } else if (impl_->root->state == "failed") {
        state_ = "failed";
        detail_ = impl_->root->detail;
        EmitEvent(nowMs, "btFailed", id_, state_, detail_, nodeRuns_);
    } else {
        const std::string newState = impl_->WaitingTreeState();
        const bool stateChanged = newState != stateBefore;
        state_ = newState;
        // No state change and no event emitted means nothing changed at all: do not bump the
        // version, or every persisted tree would be rewritten on startup.
        if (stateChanged || version_ != versionBefore) BumpVersion(nowMs);
    }
}

void BehaviorTree::Start(int64_t nowMs, bool paused) {
    if (!impl_ || !impl_->root) return;
    startMs_ = nowMs > 0 ? nowMs : 1000;
    if (createdAt_.empty()) createdAt_ = FormatEpochMsIso(startMs_);
    updatedAt_ = FormatEpochMsIso(startMs_);
    state_ = paused ? "paused" : "running";
    detail_.clear();
    EmitEvent(nowMs, "btStarted", id_, state_, "", nodeRuns_);
    if (!paused) Tick(nowMs);
}

void BehaviorTree::OnJobFinished(const std::string& jobId,
                                 bool succeeded,
                                 int exitCode,
                                 const std::string& logFile,
                                 const std::string& logTail,
                                 int64_t nowMs) {
    OnJobFinished(jobId, succeeded, exitCode, logFile, logTail, nowMs, "", "", "");
}

void BehaviorTree::OnJobFinished(const std::string& jobId,
                                 bool succeeded,
                                 int exitCode,
                                 const std::string& logFile,
                                 const std::string& logTail,
                                 const std::string& finalResponse,
                                 const std::string& resultFileJson,
                                 int64_t nowMs,
                                 const std::string& failDetail) {
    OnJobFinished(jobId, succeeded, exitCode, logFile, logTail, nowMs, finalResponse, resultFileJson, failDetail);
}

void BehaviorTree::OnJobFinished(const std::string& jobId,
                                 bool succeeded,
                                 int exitCode,
                                 const std::string& logFile,
                                 const std::string& logTail,
                                 int64_t nowMs,
                                 const std::string& finalResponse,
                                 const std::string& resultFileJson,
                                 const std::string& failDetail) {
    OnJobFinished(jobId, succeeded, exitCode, logFile, logTail, nowMs,
                  finalResponse, resultFileJson, failDetail, "");
}

void BehaviorTree::OnJobFinished(const std::string& jobId,
                                 bool succeeded,
                                 int exitCode,
                                 const std::string& logFile,
                                 const std::string& rawLogTail,
                                 int64_t nowMs,
                                 const std::string& finalResponse,
                                 const std::string& resultFileJson,
                                 const std::string& rawFailDetail,
                                 const std::string& failureDiagnosticJson) {
    if (!impl_ || !impl_->root) return;
    // The one entry for command output: from here on it goes to variables, events, prompts and JSON.
    const std::string logTail = ToValidUtf8(rawLogTail);
    const std::string failDetail = ToValidUtf8(rawFailDetail);
    auto it = impl_->runningJobs.find(jobId);
    if (it == impl_->runningJobs.end()) return;

    RunningJobInfo info = it->second;
    impl_->runningJobs.erase(it);
    BtNode& node = *info.node;

    std::string resolvedResultJson = resultFileJson;
    if (!resultFileJson.empty()) {
        size_t firstNonWs = resultFileJson.find_first_not_of(" \t\r\n");
        if (firstNonWs != std::string::npos &&
            resultFileJson[firstNonWs] != '{' &&
            resultFileJson[firstNonWs] != '[') {
            std::string prefix = !node.id.empty() ? node.id : node.nodeKey;
            vars_[prefix + ".resultFile"] = resultFileJson;
            resolvedResultJson = ReadFileUtf8Wide(Utf8ToWide(resultFileJson));
        }
    }

    if (info.isFallback) {
        node.fallbackJobId.clear();
        if (node.state != "running") return;
        if (succeeded) {
            std::string payload = !resolvedResultJson.empty()
                ? resolvedResultJson
                : (!finalResponse.empty() ? finalResponse : logTail);
            json j = json::parse(payload, nullptr, false);
            if (!j.is_discarded() && j.is_object()) {
                std::string ans = j.value("answer", std::string());
                std::string rat = j.value("rationale", std::string());
                std::map<std::string, std::string> extraVars;
                if (j.contains("vars") && j["vars"].is_object()) {
                    for (auto vit = j["vars"].begin(); vit != j["vars"].end(); ++vit) {
                        if (vit.value().is_string()) extraVars[vit.key()] = vit.value().get<std::string>();
                        else extraVars[vit.key()] = vit.value().dump();
                    }
                }
                std::string err;
                if (ans == "takeover") {
                    // A proxy LLM only answers; it cannot do the work. Let the supervisor decide,
                    // instead of ending the step as if somebody had taken it over.
                    impl_->FallbackToSupervisorOrFail(*this, node, nowMs,
                                                      "the automatic answer was takeover: " + rat,
                                                      "escalationFallbackFailed");
                } else if (!impl_->ApplyEscalateAnswer(*this, node, ans, rat, extraVars, nowMs, err)) {
                    impl_->FallbackToSupervisorOrFail(*this, node, nowMs,
                                                      err.empty() ? "outputInvalid" : err,
                                                      "escalationFallbackFailed");
                }
            } else {
                impl_->FallbackToSupervisorOrFail(*this, node, nowMs,
                                                  "outputInvalid",
                                                  "escalationFallbackFailed");
            }
        } else {
            // 091-6: a down proxy worker is recorded and the next approved consult row is tried.
            std::string proxyClass;
            json proxyDiag = json::parse(failureDiagnosticJson, nullptr, false);
            if (proxyDiag.is_object()) proxyClass = proxyDiag.value("class", std::string());
            if (!node.lastEngine.empty() && health_ && health_->IsDownWorthy(proxyClass)) {
                health_->MarkDown(node.lastEngine, node.lastModel, proxyClass, failDetail, nowMs);
            }
            if (!node.fallbackCandidates.empty() &&
                node.fallbackCandidateIndex + 1 < node.fallbackCandidates.size()) {
                node.fallbackCandidateIndex++;
                node.fallbackLaunched = false;
                node.fallbackDeadlineMs = nowMs + 1000;
                EmitEvent(nowMs, "engineSwitched", node.nodeKey, kBtWaitLlmAuto,
                          "consult fallback: " + proxyClass + ", next candidate", node.runs);
                return;  // escalation stays active while another proxy answer is tried
            }
            impl_->FallbackToSupervisorOrFail(*this, node, nowMs,
                                              !failDetail.empty() ? failDetail : "fallbackFailed",
                                              "escalationFallbackFailed");
        }
        if (IsWaitDecisionState(state_)) state_ = "running";
        Tick(nowMs);
        return;
    }

    node.activeJobId.clear();
    node.hasExitCode = true;
    node.lastExitCode = exitCode;
    node.lastLogFile = logFile;
    node.lastLogTail = logTail;

    impl_->ApplyCaptures(*this, node, logTail, nowMs);

    // Only worker nodes have a final response and a result file. For a plain job the runner's
    // fallback text is the process log, which must not become ${<id>.result}.
    json workerHandoff;
    if (info.isWorker) {
        workerHandoff = ExtractWorkerHandoff(resolvedResultJson);
        if (workerHandoff.is_object() && !workerHandoff.empty()) {
            node.lastHandoff = workerHandoff;
        } else if (succeeded) {
            node.lastHandoff = json();
        }
        impl_->StoreWorkerOutputs(*this, node, finalResponse, resolvedResultJson, nowMs);
        if (info.isWorker && succeeded && !node.outputSchema.empty()) {
            std::string schemaErr;
            if (!ValidateOutput(resolvedResultJson, node.outputSchema, schemaErr)) {
                node.state = "failed";
                // Keep the reason: without it the supervisor has to dig through the result file.
                node.detail = schemaErr.empty() ? "outputInvalid"
                                                : "outputInvalid: " + BtVarPreview(schemaErr);
                impl_->ApplyFailureDiagnostic(*this, node, "", false, nowMs);
                RecordWorkerAttempt(node, "failed", "outputInvalid", node.detail, workerHandoff);
                EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
                Tick(nowMs);
                return;
            }
        }
    } else if (!node.batch.empty() && !finalResponse.empty()) {
        const std::string prefix = !node.id.empty() ? node.id : node.nodeKey;
        vars_[prefix + ".result"] = finalResponse;
        EmitEvent(nowMs, "varSet", node.nodeKey, node.state, "", node.runs, prefix + ".result", finalResponse);
    }

    if (!info.isWorker && succeeded && !info.expandedOutputJsonFile.empty()) {
        const std::wstring outW = Utf8ToWide(info.expandedOutputJsonFile);
        if (!PathExistsWide(outW)) {
            node.state = "failed";
            node.detail = "outputInvalid: outputJsonFile not found: " + info.expandedOutputJsonFile;
            impl_->ApplyFailureDiagnostic(*this, node, "", false, nowMs);
            EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
            Tick(nowMs);
            return;
        }
        const std::string rawJson = ReadFileUtf8Wide(outW);
        if (rawJson.size() > 4 * 1024 * 1024) {
            node.state = "failed";
            node.detail = "outputInvalid: outputJsonFile exceeds 4 MB limit";
            impl_->ApplyFailureDiagnostic(*this, node, "", false, nowMs);
            EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
            Tick(nowMs);
            return;
        }
        json parsed = json::parse(rawJson, nullptr, false);
        if (parsed.is_discarded()) {
            node.state = "failed";
            node.detail = "outputInvalid: invalid JSON in outputJsonFile";
            impl_->ApplyFailureDiagnostic(*this, node, "", false, nowMs);
            EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
            Tick(nowMs);
            return;
        }
        impl_->StoreJsonOutputVars(*this, node, parsed, nowMs);
    }

    if (succeeded) {
        node.state = "succeeded";
        node.detail.clear();
    } else {
        node.state = "failed";
        node.detail = !failDetail.empty() ? failDetail : ("exit " + std::to_string(exitCode));
    }
    impl_->ApplyFailureDiagnostic(*this, node, failureDiagnosticJson, succeeded, nowMs);
    if (!succeeded) {
        const int64_t elapsedMs = node.startEpochMs > 0 && nowMs >= node.startEpochMs
            ? nowMs - node.startEpochMs : 0;
        const std::string prefix = node.id.empty() ? node.nodeKey : node.id;
        vars_["bt.failedStep"] = prefix;
        vars_["bt.failedExitCode"] = std::to_string(exitCode);
        vars_["bt.failedClass"] = node.hasFailureDiagnostic
            ? node.failureDiagnostic.value("class", std::string()) : std::string();
        vars_["bt.failedDurationSec"] = std::to_string(elapsedMs / 1000);
        vars_["bt.failedLogTail"] = TruncateUtf8Bytes(BuildFailedLogTail(logTail), 2000);

        // A build/test that exits 1 within 30 seconds is almost always a transient state
        // (stale build output, a missing tool) rather than a code defect. Tag it so a catch
        // handler can retry once before the escalation asks a human.
        if (!info.isWorker && node.type == "exec" && exitCode == 1 &&
            elapsedMs > 0 && elapsedMs <= 30000 && node.hasFailureDiagnostic) {
            json causes = node.failureDiagnostic.value("likelyCauses", json::array());
            bool hasFastExit = false;
            for (const auto& c : causes) {
                if (c.is_object() && c.value("id", std::string()) == "fast_exit") hasFastExit = true;
            }
            if (!hasFastExit) {
                causes.push_back(json{{"id", "fast_exit"}, {"why", "exited 1 within 30 seconds"}});
                node.failureDiagnostic["likelyCauses"] = std::move(causes);
                std::string ids;
                for (const auto& c : node.failureDiagnostic["likelyCauses"]) {
                    const std::string id = c.is_object() ? c.value("id", std::string()) : std::string();
                    if (id.empty()) continue;
                    if (!ids.empty()) ids += ",";
                    ids += id;
                }
                vars_[prefix + ".likelyCauses"] = ids;
            }
        }
    }
    EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);

    std::string failureClass;
    if (!succeeded && node.hasFailureDiagnostic && node.failureDiagnostic.is_object()) {
        failureClass = node.failureDiagnostic.value("class", std::string());
    }

    // The feedback for a blamed agent is cleared once the step that produced it succeeds.
    if (succeeded && !info.isWorker && !node.blame.empty()) {
        BtNode* blamed = impl_->FindNode(node.blame, id_);
        const std::string stepName = !node.id.empty() ? node.id : node.nodeKey;
        if (blamed && blamed->type == "agent" && !blamed->feedbackStep.empty() &&
            blamed->feedbackStep == stepName) {
            blamed->feedbackStep.clear();
            blamed->feedbackText.clear();
        }
    }

    // 101-3: a job node with `blame: "<worker id>"` attributes its non-environmental failure
    // to the blamed worker node, classifies progress vs stall/oscillation, and advances the
    // worker's engine candidate for its next run when `switchEngineOn` threshold is met.
    if (!succeeded && !info.isWorker && !node.blame.empty() && !IsEnvFailureClass(failureClass)) {
        BtNode* blamed = impl_->FindNode(node.blame, id_);
        if (blamed && blamed->type == "agent") {
            std::vector<std::string> sig = BuildJobFailSignature(node, info, cwd_, logFile, logTail);
            std::string fixClass = "fix_failed";
            if (!sig.empty() && !blamed->recentFailSignatures.empty()) {
                if (blamed->recentFailSignatures.back() == sig) {
                    fixClass = "fix_no_progress";
                } else {
                    for (const auto& prev : blamed->recentFailSignatures) {
                        if (prev == sig) {
                            fixClass = "fix_oscillating";
                            break;
                        }
                    }
                }
            }
            blamed->switchFailCounts[fixClass]++;
            if (!sig.empty()) {
                blamed->recentFailSignatures.push_back(sig);
                if (blamed->recentFailSignatures.size() > 3) {
                    blamed->recentFailSignatures.erase(blamed->recentFailSignatures.begin());
                }
            }
            if (IsAgentFixableFailureClass(failureClass)) {
                const std::string stepName = !node.id.empty() ? node.id : node.nodeKey;
                if (fixClass == "fix_no_progress") {
                    // Same signature as the previous failure: the feedback run did not change it.
                    // Fail the step without another agent run; opted-in catch nodes skip `otherwise`.
                    node.detail = "repeatedFailure: " + stepName;
                } else {
                    // Feed the error back to the agent: its next run gets this section in the prompt.
                    blamed->feedbackStep = stepName;
                    blamed->feedbackText = BuildBlameFeedbackText(stepName, exitCode, logFile, logTail);
                    // Mark the failure so a catch handler with `cause: "impl_feedback"` can retry the
                    // sequence (and so the agent runs again with the feedback).
                    json causes = node.failureDiagnostic.value("likelyCauses", json::array());
                    causes.push_back(json{{"id", "impl_feedback"},
                                          {"why", "compile or test failure is fed back to the blamed agent"}});
                    node.failureDiagnostic["likelyCauses"] = std::move(causes);
                }
            }
            if (!blamed->engineAttempts.empty()) {
                std::string curEng = blamed->lastEngine;
                std::string curMod = blamed->lastModel;
                if (!blamed->engineCandidates.empty() &&
                    blamed->engineCandidateIndex < static_cast<int>(blamed->engineCandidates.size())) {
                    curEng = blamed->engineCandidates[blamed->engineCandidateIndex].engine;
                    curMod = blamed->engineCandidates[blamed->engineCandidateIndex].model;
                }
                auto& lastAtt = blamed->engineAttempts.back();
                if (lastAtt.engine == curEng && lastAtt.model == curMod) {
                    lastAtt.failSignature = sig;
                }
            }
            if (!impl_->AdvanceEngineCandidate(*this, *blamed, fixClass, node.detail, nowMs,
                                               json(), sig, false)) {
                if (!blamed->switchStoppedReason.empty() &&
                    node.detail.find(blamed->switchStoppedReason) == std::string::npos) {
                    if (node.detail.empty()) {
                        node.detail = "engineSwitchStopped: " + blamed->switchStoppedReason;
                    } else {
                        node.detail += " (engineSwitchStopped: " + blamed->switchStoppedReason + ")";
                    }
                }
            }
        }
    }

    // 091-6: share the failure with the rest of Hancho so other jobs on this engine wait
    // instead of failing too, and the core can probe for recovery.
    // Rate limits (doc/bt-spec.md "Rate limits"): a known reset at most kBtShortRateLimitWaitSec
    // away is waited out on the same engine by a catch handler, at most
    // kBtShortRateLimitMaxRetries times (counted here). Such an engine is not marked down. Any
    // other rate limit, or one that no handler waits out, switches engine at once.
    const bool rateLimited = !succeeded && failureClass == "rate_limited";
    bool shortRateWait = false;
    if (rateLimited &&
        IsShortRateLimitReset(BtRateLimitResetEpochSec(node.failureDiagnostic), BtWallClockEpochMs()) &&
        impl_->HasShortRateWaitHandler(node)) {
        int& shortWaits = node.switchFailCounts["rate_limited_short"];
        if (shortWaits < kBtShortRateLimitMaxRetries) {
            shortWaits++;
            shortRateWait = true;
        }
    }
    if (!succeeded && !node.lastEngine.empty() && health_ && health_->IsDownWorthy(failureClass) &&
        !shortRateWait) {
        if (health_) health_->MarkDown(node.lastEngine, node.lastModel, failureClass,
                                       node.detail, nowMs);
    }

    // Engine switching (091-3): a switchable failure on a worker with more approved
    // candidates is not terminal. Record the attempt, emit `engineSwitched`, and relaunch
    // the same node with the next candidate.
    bool switched = false;
    if (!succeeded && !node.engineCandidates.empty()) {
        if (rateLimited) {
            switched = !shortRateWait &&
                       impl_->TrySwitchRateLimited(*this, node, node.detail, nowMs, workerHandoff);
        } else {
            switched = impl_->TrySwitchEngine(*this, node, failureClass, node.detail, nowMs, workerHandoff) ||
                       impl_->TrySwitchFromDownEngine(*this, node, failureClass, node.detail, nowMs,
                                                      workerHandoff);
        }
    }
    if (!switched && info.isWorker) {
        RecordWorkerAttempt(node, succeeded ? "succeeded" : "failed",
                            succeeded ? "" : failureClass,
                            succeeded ? "" : node.detail,
                            workerHandoff);
    }
    if (switched) {
        Tick(nowMs);
        return;
    }

    // No usable candidate left: keep the node waiting while the engine is down. The task
    // queue retries within maxAttempts; after that this node resumes once recovery probes OK.
    if (!succeeded && impl_->HoldForEngine(*this, node, node.lastEngine, node.lastModel, nowMs)) {
        return;
    }

    if (succeeded) {
        consecutiveSameFailures_ = 0;
        lastFailureReason_.clear();
    } else if (maxConsecutiveSameFailures_ > 0) {
        std::string reasonKey = !failureClass.empty() ? failureClass : node.detail;
        if (reasonKey.empty()) reasonKey = "failed";
        if (reasonKey == lastFailureReason_) consecutiveSameFailures_++;
        else {
            consecutiveSameFailures_ = 1;
            lastFailureReason_ = reasonKey;
        }
        if (consecutiveSameFailures_ >= maxConsecutiveSameFailures_) {
            impl_->CancelSubtreeJobs(*this, *impl_->root, true);
            state_ = "failed";
            detail_ = "stopped after " + std::to_string(consecutiveSameFailures_) +
                      " consecutive failures (" + reasonKey + ")";
            EmitEvent(nowMs, "btFinished", "", state_, detail_, nodeRuns_);
            return;
        }
    }
    Tick(nowMs);
}

void BehaviorTree::OnTimer(int64_t nowMs) {
    if (!impl_ || !impl_->root) return;
    if (state_ == "succeeded" || state_ == "failed" || state_ == "cancelled" || state_ == "paused") return;

    if (limits_.maxWallSec > 0 && startMs_ > 0 &&
        (nowMs - startMs_) >= static_cast<int64_t>(limits_.maxWallSec) * 1000) {
        impl_->CancelSubtreeJobs(*this, *impl_->root, true);
    impl_->ReleaseCompletedWorkspaces(*this, *impl_->root, nowMs);
        state_ = "failed";
        detail_ = "limitExceeded";
        EmitEvent(nowMs, "btFailed", id_, state_, detail_, nodeRuns_);
        return;
    }

    bool anyFired = false;
    impl_->CheckTimers(*this, *impl_->root, nowMs, anyFired);
    if (anyFired) {
        if (IsWaitDecisionState(state_)) state_ = "running";
        Tick(nowMs);
    }
}

int64_t BehaviorTree::NextWakeMs() const {
    if (!impl_ || !impl_->root) return 0;
    if (state_ != "running" && !IsWaitDecisionState(state_)) return 0;
    int64_t minWake = 0;
    impl_->CollectNextWakeMs(*impl_->root, minWake);
    if (limits_.maxWallSec > 0 && startMs_ > 0) {
        int64_t wallDeadline = startMs_ + static_cast<int64_t>(limits_.maxWallSec) * 1000;
        if (minWake == 0 || wallDeadline < minWake) minWake = wallDeadline;
    }
    return minWake;
}

int64_t BehaviorTree::StallWakeMs() const {
    if (!impl_ || !impl_->root) return 0;
    if (state_ != "running" && !IsWaitDecisionState(state_)) return 0;
    int64_t minWake = 0;
    impl_->CollectNextWakeMs(*impl_->root, minWake, true);
    return minWake;
}

namespace {

bool HasWaitingForEngineNode(const BtNode& node) {
    if (node.state == "running" && node.waitingForEngine) return true;
    for (const auto& c : node.children) if (c && HasWaitingForEngineNode(*c)) return true;
    if (node.condChild && HasWaitingForEngineNode(*node.condChild)) return true;
    if (node.thenChild && HasWaitingForEngineNode(*node.thenChild)) return true;
    if (node.elseChild && HasWaitingForEngineNode(*node.elseChild)) return true;
    if (node.singleChild && HasWaitingForEngineNode(*node.singleChild)) return true;
    if (node.untilChild && HasWaitingForEngineNode(*node.untilChild)) return true;
    if (node.otherwiseChild && HasWaitingForEngineNode(*node.otherwiseChild)) return true;
    for (const auto& h : node.catchHandlers) {
        if (h.doNode && HasWaitingForEngineNode(*h.doNode)) return true;
    }
    return false;
}

} // namespace

void BehaviorTree::Impl::WakeEngineNodes(BehaviorTree& bt, BtNode& node, const std::string& engine,
                                         const std::string& model, int64_t nowMs, int& wokenCount) {
    if (node.state != "running") return;

    if (node.waitingForEngine) {
        const bool engineMatch = engine.empty() ||
            (node.lastEngine == engine && (model.empty() || node.lastModel == model));
        const bool stillDown = bt.health_ &&
            bt.health_->GetEngineHealthInfo(node.lastEngine, node.lastModel).isDown;
        if (engineMatch && !stillDown) {
            node.waitingForEngine = false;
            node.engineWaitUntilMs = 0;
            node.state = "idle";
            node.detail.clear();
            if (!node.engineCandidates.empty()) {
                node.engineCandidateIndex = 0;
                node.switchFailCounts.clear();
                node.recentFailSignatures.clear();
            }
            bt.EmitEvent(nowMs, "engineRecovered", node.nodeKey, node.state,
                         "engine recovered: " + node.lastEngine + "/" + node.lastModel, node.runs);
            wokenCount++;
        }
        return;
    }

    for (const auto& c : node.children) if (c) WakeEngineNodes(bt, *c, engine, model, nowMs, wokenCount);
    if (node.condChild) WakeEngineNodes(bt, *node.condChild, engine, model, nowMs, wokenCount);
    if (node.thenChild) WakeEngineNodes(bt, *node.thenChild, engine, model, nowMs, wokenCount);
    if (node.elseChild) WakeEngineNodes(bt, *node.elseChild, engine, model, nowMs, wokenCount);
    if (node.singleChild) WakeEngineNodes(bt, *node.singleChild, engine, model, nowMs, wokenCount);
    if (node.untilChild) WakeEngineNodes(bt, *node.untilChild, engine, model, nowMs, wokenCount);
    if (node.otherwiseChild) WakeEngineNodes(bt, *node.otherwiseChild, engine, model, nowMs, wokenCount);
    for (const auto& h : node.catchHandlers) {
        if (h.doNode) WakeEngineNodes(bt, *h.doNode, engine, model, nowMs, wokenCount);
    }
}

void BehaviorTree::Impl::WakeWaitingNodes(BehaviorTree& bt, BtNode& node, int64_t nowMs, int& wokenCount) {
    if (node.state != "running") return;

    if (node.waitingForEngine) {
        if (bt.health_ && !node.lastEngine.empty() && bt.health_->IsDown(node.lastEngine, node.lastModel)) {
            bt.health_->MarkHealthy(node.lastEngine, node.lastModel, "manual wake", nowMs);
        }
        node.waitingForEngine = false;
        node.engineWaitUntilMs = 0;
        node.state = "idle";
        node.detail.clear();
        if (!node.engineCandidates.empty()) {
            node.engineCandidateIndex = 0;
            node.switchFailCounts.clear();
            node.recentFailSignatures.clear();
        }
        bt.EmitEvent(nowMs, "engineRecovered", node.nodeKey, node.state,
                     "manual wake: " + node.lastEngine + "/" + node.lastModel, node.runs);
        wokenCount++;
        return;
    }

    if (node.type == "wait" && node.waitDeadlineMs > 0) {
        node.waitDeadlineMs = 0;
        node.state = "succeeded";
        node.detail.clear();
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, "woken", node.runs);
        wokenCount++;
        return;
    }

    if (node.type == "retry" && node.retryDeadlineMs > 0) {
        node.retryDeadlineMs = 0;
        bt.EmitEvent(nowMs, "nodeWoken", node.nodeKey, node.state, "manual wake", node.runs);
        wokenCount++;
    }

    for (const auto& c : node.children) if (c) WakeWaitingNodes(bt, *c, nowMs, wokenCount);
    if (node.condChild) WakeWaitingNodes(bt, *node.condChild, nowMs, wokenCount);
    if (node.thenChild) WakeWaitingNodes(bt, *node.thenChild, nowMs, wokenCount);
    if (node.elseChild) WakeWaitingNodes(bt, *node.elseChild, nowMs, wokenCount);
    if (node.singleChild) WakeWaitingNodes(bt, *node.singleChild, nowMs, wokenCount);
    if (node.untilChild) WakeWaitingNodes(bt, *node.untilChild, nowMs, wokenCount);
    if (node.otherwiseChild) WakeWaitingNodes(bt, *node.otherwiseChild, nowMs, wokenCount);
    for (const auto& h : node.catchHandlers) {
        if (h.doNode) WakeWaitingNodes(bt, *h.doNode, nowMs, wokenCount);
    }
}

bool BehaviorTree::HasWaitingForEngine() const {
    if (!impl_ || !impl_->root) return false;
    if (state_ != "running" && !IsWaitDecisionState(state_)) return false;
    return HasWaitingForEngineNode(*impl_->root);
}

int BehaviorTree::OnEngineRecovered(const std::string& engine, const std::string& model, int64_t nowMs) {
    if (!impl_ || !impl_->root) return 0;
    if (state_ != "running" && !IsWaitDecisionState(state_)) return 0;
    int woken = 0;
    impl_->WakeEngineNodes(*this, *impl_->root, engine, model, nowMs, woken);
    if (woken > 0) {
        if (IsWaitDecisionState(state_)) state_ = "running";
        Tick(nowMs);
    }
    return woken;
}

bool BehaviorTree::Wake(const std::string& nodeKey, int64_t nowMs, int& outWoken, std::string& err) {
    err.clear();
    outWoken = 0;
    if (!impl_ || !impl_->root) {
        err = "behavior tree is not loaded";
        return false;
    }
    if (state_ == "succeeded" || state_ == "failed" || state_ == "cancelled") {
        err = "cannot wake a finished behavior tree";
        return false;
    }
    if (state_ == "paused") {
        err = "cannot wake a paused behavior tree";
        return false;
    }
    BtNode* target = impl_->root.get();
    if (!nodeKey.empty()) {
        target = impl_->FindNode(nodeKey, id_);
        if (!target) {
            err = "node not found: " + nodeKey;
            return false;
        }
    }
    impl_->WakeWaitingNodes(*this, *target, nowMs, outWoken);
    if (outWoken > 0) {
        if (IsWaitDecisionState(state_)) state_ = "running";
        Tick(nowMs);
    }
    return true;
}

void BehaviorTree::Cancel(int64_t nowMs) {
    if (!impl_ || !impl_->root) return;
    // A failed tree can still be closed: it stays listed until it is retried or closed.
    if (state_ == "succeeded" || state_ == "cancelled") return;
    impl_->CancelSubtreeJobs(*this, *impl_->root, true);
    impl_->ReleaseCompletedWorkspaces(*this, *impl_->root, nowMs);
    state_ = "cancelled";
    detail_ = "cancelled";
    EmitEvent(nowMs, "btCancelled", id_, state_, detail_, nodeRuns_);
}

namespace {

// True when `target` lies under a retry node whose attempt budget is already spent
// (runs >= maxCount). Such a node has no attempt left to give the target without a counter reset.
bool FindUnderSpentRetry(BtNode& cur, const BtNode* target, bool spentAbove, bool& spent) {
    if (&cur == target) {
        spent = spentAbove;
        return true;
    }
    const bool spentHere = spentAbove || (cur.type == "retry" && cur.runs >= cur.maxCount);
    std::vector<BtNode*> kids;
    CollectExecOrderChildren(cur, kids);
    for (BtNode* k : kids) {
        if (k && FindUnderSpentRetry(*k, target, spentHere, spent)) return true;
    }
    return false;
}

bool SubtreeContains(BtNode& cur, const BtNode* target) {
    if (&cur == target) return true;
    std::vector<BtNode*> kids;
    CollectExecOrderChildren(cur, kids);
    for (BtNode* k : kids) {
        if (k && SubtreeContains(*k, target)) return true;
    }
    return false;
}

// The failed step that blocks a retry of `target`: the first failed child, in execution order,
// of a sequence (or a sequence-mode foreach, or a taskgraph, which needs every task) that runs before the branch holding `target`. A failed
// branch is named by its failed step inside it. Returns nullptr when nothing before the target failed.
BtNode* FindFailedStepBeforeTarget(BtNode& cur, const BtNode* target) {
    if (&cur == target) return nullptr;
    std::vector<BtNode*> ordered;
    CollectExecOrderChildren(cur, ordered);
    size_t targetIdx = ordered.size();
    for (size_t i = 0; i < ordered.size(); ++i) {
        if (ordered[i] && SubtreeContains(*ordered[i], target)) {
            targetIdx = i;
            break;
        }
    }
    if (targetIdx == ordered.size()) return nullptr;

    const bool sequential = cur.type == "sequence" || cur.type == "taskgraph" ||
                            (cur.type == "foreach" && cur.foreachMode == "sequence");
    if (sequential) {
        for (size_t i = 0; i < targetIdx; ++i) {
            if (ordered[i] && ordered[i]->state == "failed") {
                return FindDeepestFailedNode(ordered[i]);
            }
        }
    }
    return FindFailedStepBeforeTarget(*ordered[targetIdx], target);
}

} // namespace

bool BehaviorTree::CheckRetryFrom(const std::string& fromNodeKey, bool resetCounters, std::string& err) const {
    err.clear();
    if (!impl_ || !impl_->root) {
        err = "behavior tree is not loaded";
        return false;
    }
    if (state_ == "running" || IsWaitDecisionState(state_)) {
        err = "cannot retry while behavior tree is running";
        return false;
    }

    BtNode* target = nullptr;
    if (fromNodeKey.empty()) {
        target = FindDeepestFailedNode(impl_->root.get());
        if (!target) target = impl_->root.get();
    } else {
        target = impl_->FindNode(fromNodeKey, id_);
        if (!target) {
            err = "node not found: " + fromNodeKey;
            return false;
        }
    }

    // A step before the target that failed would stop the sequence again at once, so the retry
    // would do nothing. The user must retry that step first.
    if (BtNode* failed = FindFailedStepBeforeTarget(*impl_->root, target)) {
        const std::string failedName = failed->id.empty() ? failed->nodeKey : failed->id;
        const std::string targetName = target->id.empty() ? target->nodeKey : target->id;
        err = "step '" + failedName + "' before '" + targetName + "' failed; use: bt retry --id " +
              id_ + " --from " + failedName;
        return false;
    }

    // Without a counter reset, a retry whose attempts are all spent must not start another
    // attempt of its child: that would run past max.
    if (!resetCounters) {
        bool spent = false;
        if (FindUnderSpentRetry(*impl_->root, target, false, spent) && spent) {
            err = "retry budget is spent; retry with resetCounters=true to start new attempts";
            return false;
        }
    }
    return true;
}

bool BehaviorTree::Retry(const std::string& fromNodeKey,
                         bool resetCounters,
                         int64_t nowMs,
                         std::string& err) {
    // Every rejection happens here, before any state changes.
    if (!CheckRetryFrom(fromNodeKey, resetCounters, err)) return false;

    BtNode* target = nullptr;
    if (fromNodeKey.empty()) {
        target = FindDeepestFailedNode(impl_->root.get());
        if (!target) target = impl_->root.get();
    } else {
        target = impl_->FindNode(fromNodeKey, id_);
    }

    impl_->ResetSubtreeForRun(*this, *target, resetCounters);
    ClearFirstStart(*target);
    impl_->ReopenAncestorsToTarget(*this, impl_->root.get(), target, resetCounters);
    if (resetCounters) {
        nodeRuns_ = 0;
    }
    startMs_ = nowMs > 0 ? nowMs : 1000;
    state_ = "running";
    detail_.clear();
    // Tick sees no change when a step is still running: without this the new state is not saved.
    BumpVersion(nowMs);
    Tick(nowMs);
    return true;
}

bool BehaviorTree::SetPaused(bool paused, int64_t nowMs, std::string& err) {
    err.clear();
    if (!impl_ || !impl_->root) {
        err = "behavior tree is not loaded";
        return false;
    }
    if (state_ == "succeeded" || state_ == "failed" || state_ == "cancelled") {
        err = "cannot pause or resume a finished behavior tree";
        return false;
    }
    if (paused) {
        if (state_ != "paused") {
            state_ = "paused";
            BumpVersion(nowMs);
        }
    } else {
        if (state_ == "paused") {
            state_ = impl_->WaitingTreeState();
            // Tick sees no change when a step is still running: without this the tree would be
            // saved and shown as paused until its next step.
            BumpVersion(nowMs);
            Tick(nowMs);
        }
    }
    return true;
}

std::vector<std::string> BehaviorTree::RunningJobIds() const {
    std::vector<std::string> out;
    if (!impl_) return out;
    for (const auto& [jobId, info] : impl_->runningJobs) {
        (void)info;
        out.push_back(jobId);
    }
    return out;
}

bool BehaviorTree::IsJobRunning(const std::string& jobId) const {
    return impl_ && impl_->runningJobs.find(jobId) != impl_->runningJobs.end();
}

namespace {

// The deepest running node: a running node with no running child (the root when nothing below runs).
BtNode* DeepestRunningNode(BtNode& node) {
    if (node.state != "running") return nullptr;
    BtNode* found = nullptr;
    auto visit = [&found](BtNode* child) {
        if (!found && child) found = DeepestRunningNode(*child);
    };
    for (auto& c : node.children) visit(c.get());
    visit(node.condChild.get());
    visit(node.thenChild.get());
    visit(node.elseChild.get());
    visit(node.singleChild.get());
    visit(node.untilChild.get());
    visit(node.otherwiseChild.get());
    for (auto& h : node.catchHandlers) visit(h.doNode.get());
    return found ? found : &node;
}

} // namespace

bool BehaviorTree::FailStalled(const std::string& jobId, const std::string& detail, int64_t nowMs) {
    if (!impl_ || !impl_->root || state_ != "running") return false;
    const json diag = {
        {"class", "stalled"},
        {"summary", detail},
        {"likelyCauses", json::array({json{{"id", "stalled"}, {"why", detail}}})},
        {"suggestedAction", "retry the step, cancel the tree, or resume the queue named in the detail"}};
    const std::string diagText = diag.dump();
    if (!jobId.empty()) {
        if (!IsJobRunning(jobId)) return false;
        OnJobFinished(jobId, false, -1, "", "", nowMs, "", "", detail, diagText);
        return true;
    }
    // No job to fail: the deepest running node gets the same failure through a placeholder job
    // entry, so the catch and gate code path is the one that handles every other failure.
    BtNode* leaf = DeepestRunningNode(*impl_->root);
    if (!leaf) return false;
    const std::string placeholder = "stalled:" + (leaf->id.empty() ? leaf->nodeKey : leaf->id) + ":" +
                                    std::to_string(nowMs);
    RunningJobInfo info;
    info.node = leaf;
    info.isWorker = leaf->type == "agent";
    impl_->runningJobs[placeholder] = info;
    OnJobFinished(placeholder, false, -1, "", "", nowMs, "", "", detail, diagText);
    return true;
}

namespace {

void CollectTaskWaits(BtNode& node, std::vector<BtTaskWait>& out) {
    if (node.state != "running") return;  // a running leaf has only running ancestors
    if (node.type == "task" && !node.waitingTaskId.empty()) {
        out.push_back(BtTaskWait{node.nodeKey, node.runs, node.waitingTaskId, node.taskStartCards,
                                 node.taskForce, node.timeoutSec, node.taskDeadlineMs});
        return;
    }
    std::vector<BtNode*> kids;
    CollectExecOrderChildren(node, kids);
    for (BtNode* k : kids) if (k) CollectTaskWaits(*k, out);
}

BtNode* RunningTaskNode(BtNode* node, int run) {
    return node && node->type == "task" && node->state == "running" && node->runs == run &&
                   !node->waitingTaskId.empty()
               ? node : nullptr;
}

} // namespace

std::vector<BtTaskWait> BehaviorTree::TaskWaits() const {
    std::vector<BtTaskWait> out;
    if (impl_ && impl_->root) CollectTaskWaits(*impl_->root, out);
    return out;
}

bool BehaviorTree::NoteTaskWait(const std::string& nodeKey, int run, const std::string& detail,
                                int64_t nowMs) {
    BtNode* node = impl_ ? RunningTaskNode(impl_->FindNode(nodeKey, id_), run) : nullptr;
    if (!node || node->detail == detail) return false;
    node->detail = detail;
    BumpVersion(nowMs);
    return true;
}

bool BehaviorTree::FinishTaskWait(const std::string& nodeKey, int run, bool succeeded,
                                  const std::string& taskState, const std::string& failureClass,
                                  const std::string& detail, int64_t nowMs) {
    if (state_ != "running" && !IsWaitDecisionState(state_)) return false;
    BtNode* node = impl_ ? RunningTaskNode(impl_->FindNode(nodeKey, id_), run) : nullptr;
    if (!node) return false;
    const std::string prefix = node->id.empty() ? node->nodeKey : node->id;
    vars_[prefix + ".state"] = taskState;
    node->waitingTaskId.clear();
    node->taskDeadlineMs = 0;
    std::string diagText;
    if (!succeeded) {
        diagText = json{{"class", failureClass}, {"summary", detail},
                        {"suggestedAction", "read the task with task show --why, fix it, then bt retry"}}.dump();
    }
    // Through a placeholder job entry, so a task ends a node the same way a job does.
    const std::string placeholder = "task:" + prefix + ":" + std::to_string(run);
    RunningJobInfo info;
    info.node = node;
    impl_->runningJobs[placeholder] = info;
    OnJobFinished(placeholder, succeeded, succeeded ? 0 : -1, "", succeeded ? "" : detail, nowMs,
                  "", "", detail, diagText);
    return true;
}

} // namespace pc
