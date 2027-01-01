#include "behavior_tree_internal.h"
#include "common.h"

#ifdef _WIN32
#include <windows.h>
#endif
#include <algorithm>
#include <cstdio>
#include <functional>
#include <set>

namespace pc {

namespace {

void ReplaceAll(std::string& s, const std::string& from, const std::string& to) {
    if (from.empty()) return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

std::string TruncateUtf8Bytes(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t n = maxBytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
    return s.substr(0, n);
}

// 101-4: Append prior-attempt handoff context to the worker prompt.
// After a candidate switch (engineCandidateIndex > 0), summarize failed attempts by
// previous candidates up to 6000 bytes (dropping oldest first). When re-running the
// same candidate, attach its own `lastHandoff` if present.
std::string BuildWorkerHandoffPromptSuffix(const BtNode& node) {
    if (!node.engineCandidates.empty() && node.engineCandidateIndex > 0) {
        std::vector<std::string> items;
        for (const auto& a : node.engineAttempts) {
            if (a.result != "failed") continue;
            std::string item = "- " + a.engine;
            if (!a.model.empty()) item += "/" + a.model;
            if (!a.failureClass.empty()) item += " [" + a.failureClass + "]";
            item += "\n";
            if (!a.failSignature.empty()) {
                item += "  failed tests:";
                const size_t limit = std::min<size_t>(a.failSignature.size(), 10);
                for (size_t i = 0; i < limit; ++i) {
                    item += (i == 0 ? " " : ", ") + a.failSignature[i];
                }
                item += "\n";
            }
            if (a.handoff.is_object()) {
                for (const char* key : {"suspected", "tried", "ruledOut"}) {
                    if (a.handoff.contains(key) && a.handoff[key].is_string()) {
                        std::string val = a.handoff[key].get<std::string>();
                        if (!val.empty()) {
                            item += std::string("  ") + key + ": " + val + "\n";
                        }
                    }
                }
            }
            items.push_back(std::move(item));
        }
        if (items.empty()) return "";

        const std::string header =
            "Previous attempts by other models (do not repeat what did not work):\n";
        constexpr size_t kMaxHandoffBytes = 6000;

        size_t totalBytes = header.size();
        for (const auto& it : items) totalBytes += it.size();

        size_t startIdx = 0;
        while (startIdx + 1 < items.size() && totalBytes > kMaxHandoffBytes) {
            totalBytes -= items[startIdx].size();
            startIdx++;
        }

        std::string out = header;
        for (size_t i = startIdx; i < items.size(); ++i) {
            out += items[i];
        }
        if (out.size() > kMaxHandoffBytes) {
            out = TruncateUtf8Bytes(out, kMaxHandoffBytes);
        }
        return out;
    }

    if (node.lastHandoff.is_object() && !node.lastHandoff.empty()) {
        std::string body;
        for (const char* key : {"suspected", "tried", "ruledOut"}) {
            if (node.lastHandoff.contains(key) && node.lastHandoff[key].is_string()) {
                std::string val = node.lastHandoff[key].get<std::string>();
                if (!val.empty()) {
                    body += std::string("- ") + key + ": " + val + "\n";
                }
            }
        }
        if (!body.empty()) {
            return "Your previous attempt noted:\n" + body;
        }
    }
    return "";
}


uint64_t CaptureStartFiletimeWithGuard(bool usesFileNewer) {
    // The double sleep widens the timestamp guard for filesNewer/fileNewer comparisons.
    // Trees without any such node pay nothing (and never sleep while BtManager::mutex_ is held).
    if (!usesFileNewer) return GetSystemTimeAsFiletime100ns();
    SleepMs(2);
    uint64_t value = GetSystemTimeAsFiletime100ns();
    SleepMs(2);
    return value;
}

bool IsConditionType(const std::string& t) {
    return t == "fileExists" || t == "fileNewer" || t == "outputMatches" ||
           t == "exitCode" || t == "jsonValue" || t == "var" || t == "nodeState" ||
           t == "failure";
}

void CollectFailedLeaves(const BtNode& node, std::vector<const BtNode*>& out, int depth) {
    if (depth > 64) return;
    // An expired time limit is the failure itself; a step that failed under it earlier is not.
    if (node.type == "timeout" && node.state == "failed" && node.hasFailureDiagnostic) {
        out.push_back(&node);
        return;
    }
    bool leaf = node.children.empty() && !node.condChild && !node.thenChild && !node.elseChild &&
                !node.singleChild && !node.untilChild && !node.otherwiseChild && node.catchHandlers.empty();
    if (leaf && node.state == "failed") out.push_back(&node);
    for (const auto& c : node.children) CollectFailedLeaves(*c, out, depth + 1);
    if (node.condChild) CollectFailedLeaves(*node.condChild, out, depth + 1);
    if (node.thenChild) CollectFailedLeaves(*node.thenChild, out, depth + 1);
    if (node.elseChild) CollectFailedLeaves(*node.elseChild, out, depth + 1);
    if (node.singleChild) CollectFailedLeaves(*node.singleChild, out, depth + 1);
    if (node.untilChild) CollectFailedLeaves(*node.untilChild, out, depth + 1);
    if (node.otherwiseChild) CollectFailedLeaves(*node.otherwiseChild, out, depth + 1);
    for (const auto& h : node.catchHandlers) {
        if (h.doNode) CollectFailedLeaves(*h.doNode, out, depth + 1);
    }
}

// The failure a catch handler inspects: the last failed job/worker leaf or expired time limit
// under the child.
const BtNode* CatchFailureLeaf(const BtNode& child) {
    std::vector<const BtNode*> leaves;
    CollectFailedLeaves(child, leaves, 0);
    for (auto it = leaves.rbegin(); it != leaves.rend(); ++it) {
        if ((*it)->hasFailureDiagnostic &&
            ((*it)->type == "exec" || (*it)->type == "agent" || (*it)->type == "timeout")) return *it;
    }
    for (auto it = leaves.rbegin(); it != leaves.rend(); ++it) {
        if ((*it)->type == "exec" || (*it)->type == "agent") return *it;
    }
    return leaves.empty() ? nullptr : leaves.back();
}

bool HandlerClassMatches(const BtCatchHandler& h, const std::string& failureClass) {
    if (h.classes.empty()) return true;
    for (const auto& c : h.classes) {
        if (c == "*" || c == failureClass) return true;
    }
    return false;
}

bool HandlerCauseMatches(const BtCatchHandler& h, const json& diag) {
    if (h.cause.empty()) return true;
    if (!diag.is_object()) return false;
    auto it = diag.find("likelyCauses");
    if (it == diag.end() || !it->is_array()) return false;
    for (const auto& c : *it) {
        if (c.is_object() && c.value("id", std::string()) == h.cause) return true;
    }
    return false;
}

// True when the catch declares a handler for cause "impl_feedback" (the card template does). Only
// such catch nodes stop at a repeated failure instead of running `otherwise`.
bool CatchOptsIntoImplFeedback(const BtNode& node) {
    for (const auto& h : node.catchHandlers) {
        if (h.cause == "impl_feedback") return true;
    }
    return false;
}

int MatchCatchHandler(const BtNode& node, const BtNode* failedLeaf) {
    std::string failureClass;
    json diag = json::object();
    if (failedLeaf) {
        if (failedLeaf->hasFailureDiagnostic) diag = failedLeaf->failureDiagnostic;
        if (diag.is_object()) failureClass = diag.value("class", std::string());
        // noUsableEngine is set as the node detail when no engine candidate is left; it is not a
        // job failure, so it is matched by that detail and can be handled like a class.
        if (failedLeaf->detail == "noUsableEngine") failureClass = "noUsableEngine";
    }
    for (size_t i = 0; i < node.catchHandlers.size(); ++i) {
        const BtCatchHandler& h = node.catchHandlers[i];
        if (HandlerClassMatches(h, failureClass) && HandlerCauseMatches(h, diag)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

std::string CatchHandlerLabel(const BtCatchHandler& h, int index) {
    std::string out = "handler[" + std::to_string(index) + "]";
    if (!h.classes.empty()) {
        out += " class=";
        for (size_t i = 0; i < h.classes.size(); ++i) {
            if (i > 0) out += ",";
            out += h.classes[i];
        }
    }
    if (!h.cause.empty()) out += " cause=" + h.cause;
    return out;
}

// Replaces ${<as>.<field>} in every string of a foreach child definition. Field values are
// computed from the matched relative path; `index` is the 0-based position in the sorted result.
json SubstituteForeachFields(json j, const std::string& alias, const std::string& path,
                             size_t index) {
    auto fieldValue = [&](const std::string& f) -> std::string {
        if (f == "stem") return BtPathStem(path);
        if (f == "name") return BtPathName(path);
        if (f == "path") return path;
        if (f == "index") return std::to_string(index);
        return "";
    };
    std::function<void(json&)> walk = [&](json& cur) {
        if (cur.is_string()) {
            std::string s = cur.get<std::string>();
            for (const char* f : {"stem", "name", "path", "index"}) {
                ReplaceAll(s, "${" + alias + "." + f + "}", fieldValue(f));
            }
            cur = s;
        } else if (cur.is_object() || cur.is_array()) {
            for (auto it = cur.begin(); it != cur.end(); ++it) walk(it.value());
        }
    };
    walk(j);
    return j;
}

// Ids of every real node in the tree. The foreach being expanded and its `do` template are
// excluded: neither is a concrete child, so neither can collide with a generated child id.
void CollectRealNodeIds(const BtNode& cur, const BtNode* skip, std::set<std::string>& out) {
    if (&cur == skip) return;
    if (!cur.id.empty()) out.insert(cur.id);
    for (const auto& c : cur.children) CollectRealNodeIds(*c, skip, out);
    if (cur.condChild) CollectRealNodeIds(*cur.condChild, skip, out);
    if (cur.thenChild) CollectRealNodeIds(*cur.thenChild, skip, out);
    if (cur.elseChild) CollectRealNodeIds(*cur.elseChild, skip, out);
    if (cur.singleChild) CollectRealNodeIds(*cur.singleChild, skip, out);
    if (cur.untilChild) CollectRealNodeIds(*cur.untilChild, skip, out);
    if (cur.otherwiseChild) CollectRealNodeIds(*cur.otherwiseChild, skip, out);
    for (const auto& h : cur.catchHandlers) {
        if (h.doNode) CollectRealNodeIds(*h.doNode, skip, out);
    }
}

std::string ForeachQueueHash(const std::string& s) {
    uint32_t h = 2166136261u;
    for (unsigned char c : s) {
        h ^= c;
        h *= 16777619u;
    }
    char buf[9] = {};
    std::snprintf(buf, sizeof(buf), "%08x", h);
    return buf;
}

std::string SanitizeForeachKey(const std::string& raw, size_t index) {
    std::string out;
    out.reserve(48);
    for (unsigned char c : raw) {
        if (std::isalnum(c) || c == '_' || c == '-') out.push_back(static_cast<char>(c));
        else out.push_back('_');
        if (out.size() >= 48) break;
    }
    if (out.empty()) out = std::to_string(index);
    return out;
}

std::string JsonValToString(const json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
    if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
    if (v.is_null()) return "";
    return v.dump();
}

std::string LookupJsonDotPath(const json& rootVal, const std::string& dotPath) {
    if (dotPath.empty()) return JsonValToString(rootVal);
    const json* cur = &rootVal;
    size_t pos = 0;
    while (pos < dotPath.size()) {
        size_t dot = dotPath.find('.', pos);
        std::string seg = (dot == std::string::npos) ? dotPath.substr(pos) : dotPath.substr(pos, dot - pos);
        if (cur->is_object() && cur->contains(seg)) {
            cur = &(*cur)[seg];
        } else if (cur->is_array()) {
            char* endp = nullptr;
            unsigned long idx = std::strtoul(seg.c_str(), &endp, 10);
            if (endp && *endp == '\0' && idx < cur->size()) cur = &(*cur)[idx];
            else return "";
        } else {
            return "";
        }
        if (dot == std::string::npos) break;
        pos = dot + 1;
    }
    return JsonValToString(*cur);
}

std::string SubstituteArrayForeachText(const std::string& input,
                                       const std::string& itemVar,
                                       const std::string& indexVar,
                                       const json& itemVal,
                                       size_t index) {
    std::string s = input;
    ReplaceAll(s, "${" + indexVar + "}", std::to_string(index));
    const std::string itemPrefix = "${" + itemVar + ".";
    size_t pos = 0;
    while ((pos = s.find(itemPrefix, pos)) != std::string::npos) {
        size_t end = s.find('}', pos + itemPrefix.size());
        if (end == std::string::npos) break;
        std::string field = s.substr(pos + itemPrefix.size(), end - (pos + itemPrefix.size()));
        std::string val = LookupJsonDotPath(itemVal, field);
        s.replace(pos, end - pos + 1, val);
        pos += val.size();
    }
    ReplaceAll(s, "${" + itemVar + "}", JsonValToString(itemVal));
    return s;
}

json SubstituteArrayForeachFields(json j,
                                  const std::string& itemVar,
                                  const std::string& indexVar,
                                  const json& itemVal,
                                  size_t index) {
    std::function<void(json&)> walk = [&](json& cur) {
        if (cur.is_string()) {
            cur = SubstituteArrayForeachText(cur.get<std::string>(), itemVar, indexVar, itemVal, index);
        } else if (cur.is_object() || cur.is_array()) {
            for (auto it = cur.begin(); it != cur.end(); ++it) walk(it.value());
        }
    };
    walk(j);
    return j;
}

void MarkForeachSubtree(BtNode& node) {
    node.isForeachChild = true;
    for (auto& c : node.children) if (c) MarkForeachSubtree(*c);
    if (node.condChild) MarkForeachSubtree(*node.condChild);
    if (node.thenChild) MarkForeachSubtree(*node.thenChild);
    if (node.elseChild) MarkForeachSubtree(*node.elseChild);
    if (node.singleChild) MarkForeachSubtree(*node.singleChild);
    if (node.untilChild) MarkForeachSubtree(*node.untilChild);
    if (node.otherwiseChild) MarkForeachSubtree(*node.otherwiseChild);
    for (auto& h : node.catchHandlers) if (h.doNode) MarkForeachSubtree(*h.doNode);
}

} // namespace

void BehaviorTree::Impl::WriteArrayForeachResults(BehaviorTree& bt, BtNode& node, int64_t nowMs) {
    int succ = 0;
    int fail = 0;
    json itemsArr = json::array();
    for (size_t i = 0; i < node.children.size(); ++i) {
        const auto& c = node.children[i];
        if (!c) continue;
        if (c->state == "succeeded") succ++;
        else if (c->state == "failed") fail++;
        const std::string k = (i < node.foreachItemKeys.size()) ? node.foreachItemKeys[i] : std::to_string(i);
        itemsArr.push_back({
            {"index", static_cast<int>(i)},
            {"key", k},
            {"state", c->state},
            {"nodeKey", c->nodeKey},
            {"detail", c->detail}
        });
    }
    node.foreachTotalCount = static_cast<int>(node.children.size());
    node.foreachSucceededCount = succ;
    node.foreachFailedCount = fail;

    std::string baseDir = !bt.ResultsDir().empty()
        ? bt.ResultsDir()
        : (bt.Cwd() + "/.hancho-bt/" + bt.Id());
    std::wstring dirW = Utf8ToWide(baseDir);
    EnsureDirectoryWide(dirW);
    std::string safeKey = SanitizeForeachKey(node.nodeKey, 0);
    std::wstring fileW = PathJoinWide(dirW, Utf8ToWide(safeKey + ".results.json"));
    node.foreachResultsFile = WideToUtf8(fileW);

    json doc = {
        {"nodeId", node.nodeKey},
        {"totalCount", node.foreachTotalCount},
        {"succeededCount", node.foreachSucceededCount},
        {"failedCount", node.foreachFailedCount},
        {"items", std::move(itemsArr)}
    };
    WriteFileAtomicWide(fileW, doc.dump(2) + "\n");

    const std::string prefix = !node.id.empty() ? node.id : node.nodeKey;
    bt.vars_[prefix + ".resultsFile"] = node.foreachResultsFile;
    bt.vars_[prefix + ".totalCount"] = std::to_string(node.foreachTotalCount);
    bt.vars_[prefix + ".succeededCount"] = std::to_string(node.foreachSucceededCount);
    bt.vars_[prefix + ".failedCount"] = std::to_string(node.foreachFailedCount);
    bt.EmitEvent(nowMs, "varSet", node.nodeKey, node.state, "", node.runs, prefix + ".resultsFile", node.foreachResultsFile);
}

static void PropagateWorkspaceCwd(BtNode& node, const std::string& wsCwd) {
    if (node.inheritedWorkspaceCwd.empty()) node.inheritedWorkspaceCwd = wsCwd;
    for (auto& c : node.children) if (c && !c->workspace.configured) PropagateWorkspaceCwd(*c, wsCwd);
    if (node.condChild && !node.condChild->workspace.configured) PropagateWorkspaceCwd(*node.condChild, wsCwd);
    if (node.thenChild && !node.thenChild->workspace.configured) PropagateWorkspaceCwd(*node.thenChild, wsCwd);
    if (node.elseChild && !node.elseChild->workspace.configured) PropagateWorkspaceCwd(*node.elseChild, wsCwd);
    if (node.singleChild && !node.singleChild->workspace.configured) PropagateWorkspaceCwd(*node.singleChild, wsCwd);
    if (node.untilChild && !node.untilChild->workspace.configured) PropagateWorkspaceCwd(*node.untilChild, wsCwd);
    if (node.otherwiseChild && !node.otherwiseChild->workspace.configured) PropagateWorkspaceCwd(*node.otherwiseChild, wsCwd);
    for (auto& h : node.catchHandlers) {
        if (h.doNode && !h.doNode->workspace.configured) PropagateWorkspaceCwd(*h.doNode, wsCwd);
    }
}

void BehaviorTree::Impl::ReleaseCompletedWorkspaces(BehaviorTree& bt, BtNode& node, int64_t nowMs) {
    if (node.workspaceAcquired &&
        (node.state == "succeeded" || node.state == "failed" || node.state == "skipped")) {
        const bool ok = (node.state == "succeeded");
        std::string relStatus, relWarn;
        ReleaseWorkspace(node.activeWorkspace, node.workspace.cleanup, ok,
                         bt.Id(), node.nodeKey, bt.DataDir(), relStatus, relWarn);
        node.workspaceAcquired = false;
        if (!relWarn.empty()) {
            bt.EmitEvent(nowMs, "workspacePendingPrune", node.nodeKey, node.state, relWarn, node.runs);
        }
    }
    for (auto& c : node.children) if (c) ReleaseCompletedWorkspaces(bt, *c, nowMs);
    if (node.condChild) ReleaseCompletedWorkspaces(bt, *node.condChild, nowMs);
    if (node.thenChild) ReleaseCompletedWorkspaces(bt, *node.thenChild, nowMs);
    if (node.elseChild) ReleaseCompletedWorkspaces(bt, *node.elseChild, nowMs);
    if (node.singleChild) ReleaseCompletedWorkspaces(bt, *node.singleChild, nowMs);
    if (node.untilChild) ReleaseCompletedWorkspaces(bt, *node.untilChild, nowMs);
    if (node.otherwiseChild) ReleaseCompletedWorkspaces(bt, *node.otherwiseChild, nowMs);
    for (auto& h : node.catchHandlers) {
        if (h.doNode) ReleaseCompletedWorkspaces(bt, *h.doNode, nowMs);
    }
}

bool BehaviorTree::Impl::ExpandForeachNode(BehaviorTree& bt, BtNode& node, int64_t nowMs) {
    auto fail = [&](const std::string& detail) {
        node.state = "failed";
        node.detail = detail;
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
    };

    if (node.foreachExpanded) return true;
    if (!node.doChild) {
        fail("foreach: missing 'do' template");
        return false;
    }

    if (node.foreachIsArrayMode) {
        std::string rawItems;
        std::string undefVar;
        if (!node.foreachItemsExpr.empty()) {
            if (!ExpandString(bt, node.foreachItemsExpr, false, rawItems, undefVar)) {
                fail("foreach: undefined variable '" + undefVar + "' in items");
                return false;
            }
        } else if (!node.foreachItemsFile.empty()) {
            std::string relPath;
            if (!ExpandString(bt, node.foreachItemsFile, false, relPath, undefVar)) {
                fail("foreach: undefined variable '" + undefVar + "' in itemsFile");
                return false;
            }
            std::wstring fW = ResolveBtPathWide(bt.cwd_, relPath);
            if (!PathExistsWide(fW)) {
                fail("foreach: itemsFile not found: " + relPath);
                return false;
            }
            rawItems = ReadFileUtf8Wide(fW);
        }

        json arr = json::parse(rawItems, nullptr, false);
        if (arr.is_discarded() || !arr.is_array()) {
            fail("foreach: items must resolve to a valid JSON array");
            return false;
        }
        if (static_cast<int>(arr.size()) > node.foreachMaxItems) {
            fail("foreach: items count (" + std::to_string(arr.size()) + ") exceeds maxItems (" +
                 std::to_string(node.foreachMaxItems) + ")");
            return false;
        }
        if (arr.empty() && node.foreachEmptyBehavior == "fail") {
            fail("foreach: items array is empty (emptyBehavior=fail)");
            return false;
        }

        node.children.clear();
        node.foreachItemKeys.clear();
        std::set<std::string> seenKeys;
        const std::string queueBase = bt.taskqueue_.empty() ? node.queueName : bt.taskqueue_;
        for (size_t i = 0; i < arr.size(); ++i) {
            std::string rawKey = SubstituteArrayForeachText(
                node.foreachKeyExpr, node.foreachItemVar, node.foreachIndexVar, arr[i], i);
            std::string key = SanitizeForeachKey(rawKey, i);
            if (!seenKeys.insert(key).second) {
                key = SanitizeForeachKey(key + "_" + std::to_string(i), i);
                seenKeys.insert(key);
            }
            node.foreachItemKeys.push_back(key);

            json def = SubstituteArrayForeachFields(
                node.doChild->rawDef, node.foreachItemVar, node.foreachIndexVar, arr[i], i);
            const std::string childKey = node.nodeKey + "[" + key + "]";
            def["id"] = childKey;
            std::string childPath = node.pathKey + ".children[" + std::to_string(i) + "]";
            std::string childQueue = queueBase + ".f" + ForeachQueueHash(node.pathKey) + "." + std::to_string(i);

            std::string err;
            auto child = ParseSingleNodeJson(def, childPath, "", node.depth + 1, nullptr,
                                             bt.defaults_, bt.cwd_, {}, 0, queueBase, childQueue, err);
            if (!child) {
                node.children.clear();
                node.foreachItemKeys.clear();
                fail("foreach: invalid expanded child at index " + std::to_string(i) + ": " + err);
                return false;
            }
            MarkForeachSubtree(*child);
            node.children.push_back(std::move(child));
        }
        node.foreachExpanded = true;
        if (arr.empty()) node.detail = "foreach: 0 items";
        return true;
    }

    std::vector<std::string> matches;
    if (!ExpandBtGlob(bt.cwd_, node.foreachGlob, node.foreachExclude, matches)) {
        fail("foreach: cannot enumerate glob '" + node.foreachGlob + "'");
        return false;
    }
    if (static_cast<int>(matches.size()) < node.foreachMinMatches) {
        fail("foreach: minMatches not met (" + std::to_string(matches.size()) + " < " +
             std::to_string(node.foreachMinMatches) + ")");
        return false;
    }

    std::set<std::string> usedIds;
    CollectRealNodeIds(*root, &node, usedIds);
    bool collision = false;
    std::string collidingId;
    for (size_t i = 0; i < matches.size() && !collision; ++i) {
        json def = SubstituteForeachFields(node.doChild->rawDef, node.foreachAs, matches[i], i);
        std::string id = def.value("id", std::string());
        if (!id.empty() && !usedIds.insert(id).second) {
            collision = true;
            collidingId = id;
        }
    }
    if (collision) {
        fail("foreach: duplicate expanded child id '" + collidingId + "'");
        return false;
    }

    node.children.clear();
    const std::string queueBase = bt.taskqueue_.empty() ? node.queueName : bt.taskqueue_;
    for (size_t i = 0; i < matches.size(); ++i) {
        json def = SubstituteForeachFields(node.doChild->rawDef, node.foreachAs, matches[i], i);
        std::string childPath = node.pathKey + ".children[" + std::to_string(i) + "]";
        std::string childQueue = node.queueName;
        if (node.foreachMode == "parallel") {
            childQueue = queueBase + ".f" + ForeachQueueHash(node.pathKey) + "." + std::to_string(i);
        }
        std::string err;
        auto child = ParseSingleNodeJson(def, childPath, "", node.depth + 1, nullptr,
                                         bt.defaults_, bt.cwd_, {}, 0, queueBase, childQueue, err);
        if (!child) {
            node.children.clear();
            fail("foreach: invalid expanded child at index " + std::to_string(i) + ": " + err);
            return false;
        }
        child->isForeachChild = true;
        node.children.push_back(std::move(child));
    }
    node.foreachExpanded = true;
    if (matches.empty()) node.detail = "foreach: 0 matches from " + node.foreachGlob;
    return true;
}

// 091-6: if a down engine's probe is due (nextProbeAt <= now && retryAt <= now), probe it
// immediately instead of deferring and mark it healthy when the probe succeeds.
bool BehaviorTree::Impl::TryRecoverDownEngine(BehaviorTree& bt, const BtNode& node,
                                              const std::string& engine,
                                              const std::string& model, int64_t nowMs) {
    if (!bt.health_ || !bt.prober_ || engine.empty()) return false;
    const BtEngineHealthInfo info = bt.health_->GetEngineHealthInfo(engine, model);
    if (!info.isDown) return false;
    if (info.nextProbeAtMs > nowMs || info.retryAtMs > nowMs) return false;
    const int timeoutSec = node.probeTimeoutSec > 0 ? node.probeTimeoutSec : 0;
    BtProbeResult pr = bt.prober_->ProbeUncached(engine, model, timeoutSec);
    if (pr.ok) {
        bt.health_->MarkHealthy(engine, model, "probe succeeded", nowMs);
        return true;
    }
    // Another thread is already probing this engine/model or just completed a probe;
    // do not double-count probeCount or overwrite the fresher backoff state.
    if (pr.failureClass == "probe_in_flight" || pr.failureClass == "probe_not_due") {
        return false;
    }
    const std::string cls = pr.failureClass.empty() ? "probe_failed" : pr.failureClass;
    bt.health_->RecordFailedProbe(engine, model, cls, pr.detail, nowMs);
    return false;
}

// 091-6: keep a leaf waiting (never failed) while its engine is down.
bool BehaviorTree::Impl::HoldForEngine(BehaviorTree& bt, BtNode& node,
                                       const std::string& engine,
                                       const std::string& model, int64_t nowMs) {
    if (!bt.health_ || engine.empty()) return false;
    BtEngineHealthInfo info = bt.health_->GetEngineHealthInfo(engine, model);
    if (!info.isDown) return false;
    // A due probe may recover the engine immediately instead of holding the node.
    if (bt.prober_ && info.nextProbeAtMs <= nowMs && info.retryAtMs <= nowMs) {
        const int timeoutSec = node.probeTimeoutSec > 0 ? node.probeTimeoutSec : 0;
        BtProbeResult pr = bt.prober_->ProbeUncached(engine, model, timeoutSec);
        if (pr.ok) {
            bt.health_->MarkHealthy(engine, model, "probe succeeded", nowMs);
            return false;
        }
        if (pr.failureClass != "probe_in_flight" && pr.failureClass != "probe_not_due") {
            const std::string cls = pr.failureClass.empty() ? "probe_failed" : pr.failureClass;
            bt.health_->RecordFailedProbe(engine, model, cls, pr.detail, nowMs);
            info = bt.health_->GetEngineHealthInfo(engine, model);
        }
    }
    node.waitingForEngine = true;
    node.state = "running";
    node.lastEngine = engine;
    node.lastModel = model;
    node.detail = "engine down: " + engine + "/" + model;
    const int64_t next = std::max(info.nextProbeAtMs, info.retryAtMs);
    const int64_t cap = nowMs + 2000;
    node.engineWaitUntilMs = (next > nowMs) ? (next < cap ? next : cap) : (nowMs + 1000);
    bt.EmitEvent(nowMs, "nodeHeldForEngine", node.nodeKey, node.state, node.detail, node.runs);
    return true;
}

bool BehaviorTree::Impl::ShouldSwitchEngine(const BtNode& node, const std::string& failureClass) const {
    if (node.engineCandidates.empty()) return false;
    if (node.engineCandidateIndex + 1 >= static_cast<int>(node.engineCandidates.size())) return false;
    auto it = node.switchFailCounts.find(failureClass);
    const int count = (it != node.switchFailCounts.end()) ? it->second : 0;
    for (const auto& rule : node.switchEngineOn) {
        if (rule.failureClass == failureClass && count >= rule.after) return true;
    }
    return false;
}

bool BehaviorTree::Impl::AdvanceEngineCandidate(BehaviorTree& bt, BtNode& node,
                                                const std::string& failureClass,
                                                const std::string& detail, int64_t nowMs,
                                                const json& handoff,
                                                const std::vector<std::string>& failSignature,
                                                bool relaunch, const std::string& why,
                                                bool ignoreSwitchEngineOn) {
    if (ignoreSwitchEngineOn) {
        if (node.engineCandidates.empty() ||
            node.engineCandidateIndex + 1 >= static_cast<int>(node.engineCandidates.size())) return false;
    } else if (!ShouldSwitchEngine(node, failureClass)) {
        return false;
    }
    const BtEngineChoice& from = node.engineCandidates[node.engineCandidateIndex];

    // 101-5: check switchLimits before advancing to the next candidate.
    std::string stopReason;
    if (node.switchLimits.maxCandidates > 0) {
        std::vector<std::pair<std::string, std::string>> tried;
        auto addTried = [&](const std::string& eng, const std::string& mod) {
            for (const auto& p : tried) {
                if (p.first == eng && p.second == mod) return;
            }
            tried.emplace_back(eng, mod);
        };
        for (const auto& att : node.engineAttempts) {
            if (att.result != "skipped") addTried(att.engine, att.model);
        }
        addTried(from.engine, from.model);
        if (static_cast<int>(tried.size()) >= node.switchLimits.maxCandidates) {
            stopReason = "max_candidates";
        }
    }
    if (stopReason.empty() && node.switchLimits.maxSec > 0 && node.firstStartMs > 0) {
        const int64_t elapsedMs = nowMs - node.firstStartMs;
        if (elapsedMs >= static_cast<int64_t>(node.switchLimits.maxSec) * 1000) {
            stopReason = "max_sec";
        }
    }
    if (stopReason.empty() && node.switchLimits.stopOnSameSymptom && !failSignature.empty()) {
        for (auto it = node.engineAttempts.rbegin(); it != node.engineAttempts.rend(); ++it) {
            if (it->result == "skipped") continue;
            if (it->engine == from.engine && it->model == from.model) continue;
            if (it->failSignature == failSignature) {
                stopReason = "same_symptom";
            }
            break;
        }
    }
    if (!stopReason.empty()) {
        node.switchStoppedReason = stopReason;
        if (node.detail.empty()) {
            node.detail = "engineSwitchStopped: " + stopReason;
        } else if (node.detail.find(stopReason) == std::string::npos) {
            node.detail += " (engineSwitchStopped: " + stopReason + ")";
        }
        bt.EmitEvent(nowMs, "engineSwitchStopped", node.nodeKey, "failed", stopReason, node.runs);
        return false;
    }

    BtEngineAttempt attempt;
    attempt.engine = from.engine;
    attempt.model = from.model;
    attempt.result = "failed";
    attempt.failureClass = failureClass;
    attempt.detail = detail;
    attempt.list = from.list;
    attempt.entry = from.entry;
    if (handoff.is_object() && !handoff.empty()) {
        attempt.handoff = handoff;
    }
    if (!failSignature.empty()) {
        attempt.failSignature = failSignature;
    }
    node.engineAttempts.push_back(std::move(attempt));

    node.engineCandidateIndex++;
    node.switchFailCounts.clear();
    node.recentFailSignatures.clear();
    node.lastHandoff = json();
    const BtEngineChoice& to = node.engineCandidates[node.engineCandidateIndex];
    node.lastEngine = to.engine;
    node.lastModel = to.model;
    if (relaunch) {
        node.state = "idle";
        node.activeJobId.clear();
        node.detail.clear();
    }

    std::string reason = from.engine + "/" + from.model + " -> " + to.engine + "/" + to.model;
    if (!failureClass.empty()) reason += " (" + failureClass + ")";
    if (!why.empty()) reason += " " + why;
    if (!to.list.empty()) reason += " [" + to.list + "]";
    if (!to.entry.empty()) reason += " " + to.entry;
    if (!detail.empty()) reason += " " + BtVarPreview(detail, 120);
    bt.EmitEvent(nowMs, "engineSwitched", node.nodeKey, "running", reason, node.runs,
                 "engine", to.engine);
    const std::string prefix = !node.id.empty() ? node.id : node.nodeKey;
    bt.vars_[prefix + ".engine"] = to.engine;
    bt.vars_[prefix + ".model"] = to.model;
    bt.EmitEvent(nowMs, "varSet", node.nodeKey, "running", "", node.runs,
                 "engine", to.engine);
    bt.EmitEvent(nowMs, "varSet", node.nodeKey, "running", "", node.runs,
                 "model", to.model);
    return true;
}

bool BehaviorTree::Impl::TrySwitchEngine(BehaviorTree& bt, BtNode& node,
                                         const std::string& failureClass,
                                         const std::string& detail, int64_t nowMs,
                                         const json& handoff) {
    if (!failureClass.empty()) node.switchFailCounts[failureClass]++;
    return AdvanceEngineCandidate(bt, node, failureClass, detail, nowMs, handoff, {}, true);
}

// A failed attempt left its engine marked down. Waiting for that engine to recover while
// another approved candidate is up only stalls the tree, so move on regardless of
// switchEngineOn. The relaunch skips any further candidate that is down or not approved.
bool BehaviorTree::Impl::TrySwitchFromDownEngine(BehaviorTree& bt, BtNode& node,
                                                 const std::string& failureClass,
                                                 const std::string& detail, int64_t nowMs,
                                                 const json& handoff) {
    if (!bt.health_ || node.engineCandidates.empty()) return false;
    const int cur = node.engineCandidateIndex;
    if (cur < 0 || cur >= static_cast<int>(node.engineCandidates.size())) return false;
    const BtEngineChoice& from = node.engineCandidates[cur];
    if (!bt.health_->IsDown(from.engine, from.model)) return false;
    bool usable = false;
    for (size_t i = static_cast<size_t>(cur) + 1; i < node.engineCandidates.size() && !usable; ++i) {
        const BtEngineChoice& c = node.engineCandidates[i];
        if (bt.catalog_ && !bt.catalog_->IsApprovedForList("worker", c.engine, c.model)) continue;
        if (bt.health_->IsDown(c.engine, c.model) &&
            !TryRecoverDownEngine(bt, node, c.engine, c.model, nowMs)) continue;
        usable = true;
    }
    if (!usable) return false;
    return AdvanceEngineCandidate(bt, node, failureClass, detail, nowMs, handoff, {}, true,
                                  "engine down", true);
}

bool BehaviorTree::Impl::HasShortRateWaitHandler(const BtNode& node) const {
    // Returns 0 = `node` is not under `cur`, 1 = found without a waiting handler, 2 = found with one.
    std::function<int(const BtNode*)> find = [&](const BtNode* cur) -> int {
        if (!cur) return 0;
        if (cur == &node) return 1;
        if (int r = find(cur->singleChild.get())) {
            if (r == 2 || cur->type != "catch") return r;
            const int idx = MatchCatchHandler(*cur, &node);
            if (idx < 0) return 1;
            const size_t i = static_cast<size_t>(idx);
            const BtCatchHandler& h = cur->catchHandlers[i];
            const bool shortWait = h.doNode && h.doNode->type == "wait" &&
                                   h.doNode->sec <= kBtShortRateLimitWaitSec && h.thenRetry;
            const int used = i < cur->catchHandlerRetries.size() ? cur->catchHandlerRetries[i] : 0;
            const bool left = (h.maxRetries <= 0 || used < h.maxRetries) &&
                              cur->catchRetries < cur->catchMaxRetries;
            return shortWait && left ? 2 : 1;
        }
        for (const auto& c : cur->children) if (int r = find(c.get())) return r;
        for (const BtNode* c : {cur->condChild.get(), cur->thenChild.get(), cur->elseChild.get(),
                                cur->untilChild.get(), cur->otherwiseChild.get()}) {
            if (int r = find(c)) return r;
        }
        for (const auto& h : cur->catchHandlers) if (int r = find(h.doNode.get())) return r;
        return 0;
    };
    return find(root.get()) == 2;
}

// Rate limit that is not a short wait (doc/bt-spec.md "Rate limits"). A plan limit can cover a
// whole engine family, so another engine is tried before a candidate of the same engine, and
// those are tried last. Engines marked down or not approved are skipped. The picked candidate
// is moved to the slot right after the current one so AdvanceEngineCandidate takes it; the
// order of the remaining candidates is kept.
bool BehaviorTree::Impl::TrySwitchRateLimited(BehaviorTree& bt, BtNode& node, const std::string& detail,
                                              int64_t nowMs, const json& handoff) {
    const int cur = node.engineCandidateIndex;
    const int n = static_cast<int>(node.engineCandidates.size());
    if (cur < 0 || cur >= n) return false;
    const std::string curEngine = node.engineCandidates[static_cast<size_t>(cur)].engine;
    auto usable = [&](const BtEngineChoice& c) {
        if (bt.catalog_ && !bt.catalog_->IsApprovedForList("worker", c.engine, c.model)) return false;
        if (bt.health_ && bt.health_->IsDown(c.engine, c.model)) return false;
        return true;
    };
    int pick = -1;
    for (int i = cur + 1; i < n && pick < 0; ++i) {
        const auto& c = node.engineCandidates[static_cast<size_t>(i)];
        if (c.engine != curEngine && usable(c)) pick = i;
    }
    for (int i = cur + 1; i < n && pick < 0; ++i) {
        if (usable(node.engineCandidates[static_cast<size_t>(i)])) pick = i;
    }
    if (pick < 0) return false;
    if (pick != cur + 1) {
        BtEngineChoice chosen = node.engineCandidates[static_cast<size_t>(pick)];
        node.engineCandidates.erase(node.engineCandidates.begin() + pick);
        node.engineCandidates.insert(node.engineCandidates.begin() + cur + 1, chosen);
    }
    return AdvanceEngineCandidate(bt, node, "rate_limited", detail, nowMs, handoff, {}, true,
                                  "rate limit", true);
}

void BehaviorTree::Impl::RunProbeLeaf(BehaviorTree& bt, BtNode& node, int64_t nowMs) {
    node.hasStatus = true;
    node.runs++;
    bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, "running", "", node.runs);

    std::string eng = !node.engine.empty()
        ? node.engine
        : (!bt.workerDefaults_.engine.empty() ? bt.workerDefaults_.engine
                                              : (bt.catalog_ ? bt.catalog_->DefaultEngine() : "agy"));
    std::string mod = node.model;
    node.lastEngine = eng;
    node.lastModel = mod;

    bool ok = false;
    std::string classOut = "probe_failed";
    std::string detail = "no prober configured";
    int elapsed = 0;
    bool cached = false;
    if (bt.prober_) {
        BtProbeResult pr = bt.prober_->Probe(eng, mod, node.timeoutSec > 0 ? node.timeoutSec : 60);
        ok = pr.ok;
        elapsed = pr.elapsedMs;
        cached = pr.cached;
        if (!pr.failureClass.empty()) classOut = pr.failureClass;
        detail = pr.detail;
    }
    if (ok) {
        node.state = "succeeded";
        node.detail = detail.empty() ? ("probe ok " + eng + "/" + mod) : detail;
        ApplyFailureDiagnostic(bt, node, "", true, nowMs);
    } else {
        node.state = "failed";
        // Always surface `probe_failed` as the BT failure class; keep the engine's own
        // classification (startup_hang / auth_error / ...) in the diagnostic detail.
        std::string inner = classOut;
        json diag = json{{"class", "probe_failed"},
                         {"summary", "probe failed for " + eng + "/" + mod},
                         {"detail", inner + (detail.empty() ? "" : (": " + detail))}};
        node.detail = "probe_failed: " + inner + (detail.empty() ? "" : (": " + detail));
        ApplyFailureDiagnostic(bt, node, diag.dump(), false, nowMs);
    }
    (void)elapsed;
    (void)cached;
    bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
}


void BehaviorTree::Impl::TickNode(BehaviorTree& bt, BtNode& node, int64_t nowMs) {
    if (bt.state_ == "failed" || bt.state_ == "cancelled" || bt.state_ == "succeeded") return;

    if (bt.limits_.maxWallSec > 0 && bt.startMs_ > 0 &&
        (nowMs - bt.startMs_) >= static_cast<int64_t>(bt.limits_.maxWallSec) * 1000) {
        CancelSubtreeJobs(bt, *root, true);
        bt.state_ = "failed";
        bt.detail_ = "limitExceeded";
        bt.EmitEvent(nowMs, "btFailed", bt.id_, bt.state_, bt.detail_, bt.nodeRuns_);
        return;
    }

    if (node.state == "succeeded" || node.state == "failed" || node.state == "skipped") return;
    if (node.waitingForEngine) return;

    if (node.workspace.configured && !node.workspaceAcquired && node.state == "idle" &&
        node.workspace.mode != "inherit" && !node.workspace.mode.empty()) {
        BtWorkspacePolicy pol = node.workspace;
        std::string undef;
        if (!pol.branch.empty()) {
            std::string expBr;
            if (!ExpandString(bt, pol.branch, false, expBr, undef)) {
                node.hasStatus = true;
                node.state = "failed";
                node.detail = "undefinedVar: " + undef;
                bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
                return;
            }
            pol.branch = expBr;
        }
        std::string baseCwd = !node.cwd.empty() ? node.cwd
            : (!node.inheritedWorkspaceCwd.empty() ? node.inheritedWorkspaceCwd : bt.cwd_);
        std::string wsErr;
        if (!AcquireWorkspace(pol, baseCwd, bt.Id(), node.nodeKey, bt.DataDir(), node.activeWorkspace, wsErr)) {
            node.hasStatus = true;
            node.state = "failed";
            node.detail = "workspaceFailed: " + wsErr;
            bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
            return;
        }
        node.workspaceAcquired = true;
        PropagateWorkspaceCwd(node, node.activeWorkspace.worktreePath);
        const std::string prefix = !node.id.empty() ? node.id : node.nodeKey;
        bt.vars_[prefix + ".workspacePath"] = node.activeWorkspace.worktreePath;
        bt.vars_[prefix + ".workspaceBranch"] = node.activeWorkspace.branch;
        bt.EmitEvent(nowMs, "varSet", node.nodeKey, "running", "", node.runs,
                     prefix + ".workspacePath", node.activeWorkspace.worktreePath);
    }

    const std::string& t = node.type;
    if (IsConditionType(t)) {
        EvaluateCondition(bt, node, nowMs);
        return;
    }

    auto checkNodeRunLimit = [&]() -> bool {
        if (bt.nodeRuns_ + 1 > bt.limits_.maxNodeRuns) {
            node.hasStatus = true;
            node.state = "failed";
            node.detail = "limitExceeded";
            CancelSubtreeJobs(bt, *root, true);
            bt.state_ = "failed";
            bt.detail_ = "limitExceeded";
            bt.EmitEvent(nowMs, "btFailed", bt.id_, bt.state_, bt.detail_, bt.nodeRuns_);
            return false;
        }
        bt.nodeRuns_++;
        return true;
    };

    auto failNodeUndef = [&](const std::string& undefVar) {
        node.state = "failed";
        node.detail = "undefinedVar: " + undefVar;
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
    };

    if (t == "succeed" || t == "fail") {
        if (!checkNodeRunLimit()) return;
        node.hasStatus = true;
        node.runs++;
        node.state = (t == "succeed") ? "succeeded" : "failed";
        node.detail = (t == "succeed") ? "" : (node.failDetail.empty() ? "fail node" : node.failDetail);
        bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, "running", "", node.runs);
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
        return;
    }

    if (t == "set") {
        if (!checkNodeRunLimit()) return;
        node.hasStatus = true;
        node.runs++;
        std::string expandedVal, undefVar;
        if (!ExpandString(bt, node.setValue, false, expandedVal, undefVar)) {
            failNodeUndef(undefVar);
            return;
        }
        bt.vars_[node.setVar] = expandedVal;
        node.state = "succeeded";
        node.detail.clear();
        bt.EmitEvent(nowMs, "varSet", node.nodeKey, node.state, "", node.runs, node.setVar, expandedVal);
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, "", node.runs);
        return;
    }

    if (t == "wait") {
        if (node.state == "idle") {
            if (!checkNodeRunLimit()) return;
            node.hasStatus = true;
            node.runs++;
            if (node.sec <= 0) {
                node.state = "succeeded";
                bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, "running", "", node.runs);
                bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, "", node.runs);
                return;
            }
            node.state = "running";
            node.waitDeadlineMs = nowMs + static_cast<int64_t>(node.sec) * 1000;
            bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, node.state, "", node.runs);
        }
        return;
    }

    if (t == "task") {
        if (node.state == "idle") {
            if (!checkNodeRunLimit()) return;
            node.hasStatus = true;
            node.runs++;
            node.detail.clear();
            std::string taskId, undefVar;
            if (!ExpandString(bt, node.targetTask, false, taskId, undefVar)) {
                failNodeUndef(undefVar);
                return;
            }
            // Only the wait is recorded here. BtManager looks at the task (outside its lock, since it
            // may start cards) and ends the node with FinishTaskWait.
            node.state = "running";
            node.waitingTaskId = taskId;
            node.startEpochMs = nowMs;
            node.taskDeadlineMs = node.timeoutSec > 0
                ? nowMs + static_cast<int64_t>(node.timeoutSec) * 1000 : 0;
            node.detail = "waiting for task " + taskId;
            bt.vars_[(node.id.empty() ? node.nodeKey : node.id) + ".taskId"] = taskId;
            bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, node.state, node.detail, node.runs);
        }
        return;
    }

    if (t == "probe") {
        if (node.state == "idle") {
            if (!checkNodeRunLimit()) return;
            RunProbeLeaf(bt, node, nowMs);
        }
        return;
    }

    if (t == "escalate") {
        if (node.state == "idle") StartEscalateNode(bt, node, nowMs);
        return;
    }

    if (t == "exec" || t == "agent") {
        if (node.state == "running") return;
        if (!checkNodeRunLimit()) return;

        node.hasStatus = true;
        node.runs++;
        node.detail.clear();

        std::string expSummary, expCwd, undefVar;
        const std::string rawCwd = !node.cwd.empty() ? node.cwd
            : (!node.inheritedWorkspaceCwd.empty() ? node.inheritedWorkspaceCwd : bt.cwd_);
        if (!ExpandString(bt, node.summary, false, expSummary, undefVar) ||
            !ExpandString(bt, rawCwd, false, expCwd, undefVar)) {
            failNodeUndef(undefVar);
            return;
        }

        std::map<std::string, std::string> expEnv;
        for (const auto& [ek, ev] : node.env) {
            std::string xv;
            if (!ExpandString(bt, ev, false, xv, undefVar)) { failNodeUndef(undefVar); return; }
            expEnv[ek] = xv;
        }

        BtJobResources expRes;
        for (const auto& w : node.resources.write) {
            std::string xw;
            if (!ExpandString(bt, w, false, xw, undefVar)) { failNodeUndef(undefVar); return; }
            expRes.write.push_back(xw);
        }
        for (const auto& r : node.resources.read) {
            std::string xr;
            if (!ExpandString(bt, r, false, xr, undefVar)) { failNodeUndef(undefVar); return; }
            expRes.read.push_back(xr);
        }

        // 093-2: success predicates may contain ${foreach:...} / variable expansions too.
        BtJobSuccess expSuccess = node.success;
        auto expandSuccessField = [&](std::string& s) -> bool {
            std::string out, u;
            if (!ExpandString(bt, s, false, out, u)) { failNodeUndef(u); return false; }
            s = out;
            return true;
        };
        if (!expandSuccessField(expSuccess.outputRegex) ||
            !expandSuccessField(expSuccess.testReport) ||
            !expandSuccessField(expSuccess.contentFile) ||
            !expandSuccessField(expSuccess.contentRegex)) return;
        for (auto& f : expSuccess.filesNewer) if (!expandSuccessField(f)) return;

        node.launchSeq++;
        std::string proposedId = bt.id_ + "-" + node.nodeKey + "-" + std::to_string(node.launchSeq);
        node.lastStartMs = static_cast<int64_t>(CaptureStartFiletimeWithGuard(bt.UsesFileNewer()));
        node.startEpochMs = nowMs;
        node.lastStartTimestamp = FormatEpochMsIso(nowMs);

        std::string jobId;
        std::string expOutputJsonFile;
        if (t == "exec") {
            if (!node.outputJsonFile.empty()) {
                std::string relOut;
                if (!ExpandString(bt, node.outputJsonFile, false, relOut, undefVar)) { failNodeUndef(undefVar); return; }
                expOutputJsonFile = WideToUtf8(ResolveBtPathWide(expCwd, relOut));
            }
            std::string rawInstr = node.instructionsText;
            if (rawInstr.empty() && !node.instructionsFile.empty()) {
                std::string relF;
                if (!ExpandString(bt, node.instructionsFile, false, relF, undefVar)) { failNodeUndef(undefVar); return; }
                rawInstr = ReadFileUtf8Wide(ResolveBtPathWide(expCwd, relF));
            }
            std::string expCmd, expInstr;
            if (!ExpandString(bt, rawInstr, false, expInstr, undefVar)) {
                failNodeUndef(undefVar);
                return;
            }
            std::vector<BtBatchItem> expBatch;
            if (!node.batch.empty()) {
                expBatch.reserve(node.batch.size());
                for (const auto& item : node.batch) {
                    std::string xcmd;
                    if (!ExpandString(bt, item.command, true, xcmd, undefVar)) {
                        failNodeUndef(undefVar);
                        return;
                    }
                    expBatch.push_back({item.id, std::move(xcmd)});
                }
            } else {
                if (!ExpandString(bt, node.command, true, expCmd, undefVar)) {
                    failNodeUndef(undefVar);
                    return;
                }
            }

            node.isWorkerJob = false;
            node.lastEngine.clear();
            node.lastModel.clear();
            // `{engine}` / `{model}` placeholders let wrapper commands (e.g. ww-run) be
            // switched by the same approved candidate list as worker nodes. A command with
            // no placeholders is simply left unchanged.
            std::string jobEngine = node.engine;
            std::string jobModel = node.model;
            if (!node.engineCandidates.empty()) {
                if (node.engineCandidateIndex >= static_cast<int>(node.engineCandidates.size())) {
                    node.state = "failed";
                    node.detail = "noUsableEngine";
                    bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
                    return;
                }
                const BtEngineChoice& choice = node.engineCandidates[node.engineCandidateIndex];
                if (bt.catalog_ && !bt.catalog_->IsApprovedForList("worker", choice.engine, choice.model)) {
                    node.state = "failed";
                    node.detail = "engineNotApproved";
                    bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
                    return;
                }
                jobEngine = choice.engine;
                jobModel = choice.model;
            }
            if (!jobEngine.empty()) {
                ReplaceAll(expCmd, "{engine}", jobEngine);
                for (auto& item : expBatch) ReplaceAll(item.command, "{engine}", jobEngine);
            }
            if (!jobModel.empty()) {
                ReplaceAll(expCmd, "{model}", jobModel);
                for (auto& item : expBatch) ReplaceAll(item.command, "{model}", jobModel);
            }
            node.lastEngine = jobEngine;
            node.lastModel = jobModel;
            if (HoldForEngine(bt, node, jobEngine, jobModel, nowMs)) return;

            BtJobSpec spec{bt.id_, node.id, node.nodeKey, node.runs, proposedId, node.queueName,
                           expCmd, expSummary,
                           expCwd, node.timeoutSec, node.estimateSec, std::move(expEnv), expSuccess, node.idle,
                           std::move(expRes), expInstr, node.maxAttempts, node.requiredTools,
                           std::move(expBatch), node.batchMaxConcurrency, node.batchFailFast};
            if (bt.runner_) jobId = bt.runner_->StartJob(spec);
        } else {
            std::string rawPrompt = node.prompt;
            if (rawPrompt.empty() && !node.promptFile.empty()) {
                std::string relF;
                if (!ExpandString(bt, node.promptFile, false, relF, undefVar)) { failNodeUndef(undefVar); return; }
                rawPrompt = ReadFileUtf8Wide(ResolveBtPathWide(expCwd, relF));
            }
            std::string expPrompt;
            if (!ExpandString(bt, rawPrompt, false, expPrompt, undefVar)) { failNodeUndef(undefVar); return; }

            std::string effEng;
            std::string effMod;
            if (!node.engineCandidates.empty()) {
                bool resolved = false;
                while (node.engineCandidateIndex < static_cast<int>(node.engineCandidates.size())) {
                    const BtEngineChoice& choice = node.engineCandidates[node.engineCandidateIndex];
                    // Re-check the approved list immediately before use: a candidate removed,
                    // disabled or returned to proposed while the tree was running is never used.
                    if (bt.catalog_ && !bt.catalog_->IsApprovedForList("worker", choice.engine, choice.model)) {
                        node.engineAttempts.push_back({choice.engine, choice.model, "skipped",
                                                       "notApproved", "candidate is not approved and enabled"});
                        node.engineCandidateIndex++;
                        node.switchFailCounts.clear();
                        node.recentFailSignatures.clear();
                        continue;
                    }
                    // 091-6: skip a down engine and start from the next approved candidate,
                    // unless its probe is already due and succeeds immediately.
                    bool recoveredByProbe = false;
                    if (bt.health_ && bt.health_->IsDown(choice.engine, choice.model)) {
                        if (TryRecoverDownEngine(bt, node, choice.engine, choice.model, nowMs)) {
                            recoveredByProbe = true;
                        } else {
                            node.engineAttempts.push_back({choice.engine, choice.model, "skipped",
                                                           "engineDown", "engine is down; waiting for recovery"});
                            node.engineCandidateIndex++;
                            node.switchFailCounts.clear();
                            node.recentFailSignatures.clear();
                            continue;
                        }
                    }
                    if (!recoveredByProbe && node.probe && bt.prober_) {
                        BtProbeResult pr = bt.prober_->Probe(choice.engine, choice.model,
                                                            node.probeTimeoutSec > 0 ? node.probeTimeoutSec : 60);
                        if (!pr.ok) {
                            std::string inner = pr.failureClass.empty() ? "probe_failed" : pr.failureClass;
                            if (TrySwitchEngine(bt, node, "probe_failed", inner, nowMs)) continue;
                            node.state = "failed";
                            node.lastEngine = choice.engine;
                            node.lastModel = choice.model;
                            node.detail = "probe_failed: " + inner +
                                          (pr.detail.empty() ? "" : (": " + pr.detail));
                            if (!node.switchStoppedReason.empty()) {
                                node.detail += " (engineSwitchStopped: " + node.switchStoppedReason + ")";
                            }
                            json diag = json{{"class", "probe_failed"},
                                             {"summary", "preflight probe failed"},
                                             {"detail", inner}};
                            ApplyFailureDiagnostic(bt, node, diag.dump(), false, nowMs);
                            bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
                            return;
                        }
                    }
                    effEng = choice.engine;
                    effMod = choice.model;
                    resolved = true;
                    break;
                }
                if (!resolved) {
                    node.state = "failed";
                    node.detail = "noUsableEngine";
                    bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
                    return;
                }
            } else {
                effEng = !node.engine.empty()
                    ? node.engine
                    : (!bt.workerDefaults_.engine.empty() ? bt.workerDefaults_.engine
                                                          : (bt.catalog_ ? bt.catalog_->DefaultEngine() : "agy"));
                effMod = !node.model.empty()
                    ? node.model
                    : ((node.engine.empty() || node.engine == bt.workerDefaults_.engine) ? bt.workerDefaults_.model : "");
            }

            if (HoldForEngine(bt, node, effEng, effMod, nowMs)) return;

            std::string handoffSuffix = BuildWorkerHandoffPromptSuffix(node);
            if (!handoffSuffix.empty()) {
                if (!expPrompt.empty() && expPrompt.back() != '\n') expPrompt += "\n";
                expPrompt += "\n" + handoffSuffix;
            }
            // Error feedback from a failed blamed job. Appended after expansion so log text that
            // contains "${...}" is sent as is.
            if (!node.feedbackText.empty()) {
                if (!expPrompt.empty() && expPrompt.back() != '\n') expPrompt += "\n";
                expPrompt += "\n" + node.feedbackText;
            }

            BtWorkerSpec wspec{bt.id_, node.id, node.nodeKey, node.runs, proposedId, node.queueName,
                               effEng, effMod,
                                expPrompt, expSummary, expCwd, node.timeoutSec, node.estimateSec, std::move(expEnv),
                                expSuccess, node.idle, std::move(expRes), node.outputSchema,
                                node.maxAttempts, node.requiredTools};
            wspec.role = "agent";
            node.isWorkerJob = true;
            node.lastEngine = effEng;
            node.lastModel = effMod;
            if (node.firstStartMs == 0) node.firstStartMs = nowMs;
            if (bt.runner_) jobId = bt.runner_->StartWorker(wspec);
        }

        if (jobId.empty()) {
            node.state = "failed";
            node.detail = "launchFailed";
            bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
            return;
        }
        node.state = "running";
        node.activeJobId = jobId;
        node.jobs.push_back(jobId);
        runningJobs[jobId] = RunningJobInfo{&node, false, node.isWorkerJob, expCwd,
                                            expSuccess.testReport, expSuccess.contentFile,
                                            expOutputJsonFile};
        bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, node.state, jobId, node.runs);
        return;
    }

    if (t == "foreach") {
        if (node.state == "idle") {
            if (!ExpandForeachNode(bt, node, nowMs)) return;
            node.hasStatus = true;
            node.state = "running";
            node.runs++;
            bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, node.state, "", node.runs);
            if (node.children.empty()) {
                node.state = "succeeded";
                if (node.foreachIsArrayMode) WriteArrayForeachResults(bt, node, nowMs);
                bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
                return;
            }
        }
        if (node.foreachIsArrayMode) {
            int runningCount = 0;
            for (const auto& c : node.children) {
                if (c && c->state == "running") runningCount++;
            }
            bool anyRunningOrIdle = false;
            std::string firstFailDetail;
            for (const auto& child : node.children) {
                if (!child) continue;
                if (child->state == "running") {
                    TickNode(bt, *child, nowMs);
                    if (bt.state_ == "failed" || bt.state_ == "cancelled") return;
                } else if (child->state == "idle" && runningCount < node.foreachConcurrency) {
                    const bool rampBlocked = node.foreachRampUpSec > 0 && node.foreachLastLaunchMs > 0 &&
                        (nowMs - node.foreachLastLaunchMs) < static_cast<int64_t>(node.foreachRampUpSec) * 1000;
                    if (!rampBlocked) {
                        TickNode(bt, *child, nowMs);
                        if (bt.state_ == "failed" || bt.state_ == "cancelled") return;
                        if (child->state == "running") {
                            runningCount++;
                            node.foreachLastLaunchMs = nowMs;
                        }
                    }
                }
                if (child->state == "running" || child->state == "idle") anyRunningOrIdle = true;
                if (child->state == "failed") {
                    if (firstFailDetail.empty()) firstFailDetail = child->detail;
                    if (node.foreachOnItemFailure == "failFast") {
                        for (auto& other : node.children) {
                            if (!other || other.get() == child.get()) continue;
                            if (other->state == "idle" || other->state == "running") {
                                CancelSubtreeJobs(bt, *other, true);
                            }
                        }
                        node.state = "failed";
                        node.detail = firstFailDetail;
                        WriteArrayForeachResults(bt, node, nowMs);
                        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
                        return;
                    }
                }
            }
            if (anyRunningOrIdle) return;
            if (!firstFailDetail.empty()) {
                if (node.foreachOnItemFailure == "allowPartial") {
                    int succ = 0;
                    int total = 0;
                    for (const auto& c : node.children) {
                        if (!c) continue;
                        total++;
                        if (c->state == "succeeded") succ++;
                    }
                    const double ratio = total > 0 ? static_cast<double>(succ) / static_cast<double>(total) : 1.0;
                    if (ratio >= node.foreachMinSuccessRatio) {
                        node.state = "succeeded";
                        node.detail = "partial success (" + std::to_string(succ) + "/" + std::to_string(total) + ")";
                    } else {
                        node.state = "failed";
                        node.detail = "success ratio " + std::to_string(succ) + "/" + std::to_string(total) + " below minSuccessRatio";
                    }
                } else {
                    node.state = "failed";
                    node.detail = firstFailDetail;
                }
            } else {
                node.state = "succeeded";
                node.detail.clear();
            }
            WriteArrayForeachResults(bt, node, nowMs);
            bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
            return;
        }
        const bool serial = (node.foreachMode == "sequence");
        bool anyRunning = false;
        std::string firstFailDetail;
        for (const auto& child : node.children) {
            if (serial && child->state == "succeeded") continue;
            if (child->state == "idle" || child->state == "running") {
                TickNode(bt, *child, nowMs);
                if (bt.state_ == "failed" || bt.state_ == "cancelled") return;
            }
            if (serial && child->state == "running") {
                return;  // sequence semantics: only one child runs at a time
            }
            if (child->state == "running" || child->state == "idle") anyRunning = true;
            if (child->state == "failed") {
                if (firstFailDetail.empty()) firstFailDetail = child->detail;
                if (serial) {
                    node.state = "failed";
                    node.detail = child->detail;
                    bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
                    return;
                }
            }
        }
        if (anyRunning) return;
        if (!firstFailDetail.empty()) {
            node.state = "failed";
            node.detail = firstFailDetail;
        } else {
            node.state = "succeeded";
            node.detail.clear();
        }
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
        return;
    }

    if (t == "sequence" || t == "fallback") {
        bool isSeq = (t == "sequence");
        if (node.state == "idle") {
            node.hasStatus = true;
            node.state = "running";
            if (!isSeq || node.pathKey != "root") node.runs++;
            bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, node.state, "", node.runs);
        }
        for (const auto& child : node.children) {
            if (isSeq && child->state == "succeeded") continue;
            if (!isSeq && child->state == "failed") continue;
            if (child->state == "idle" || child->state == "running") {
                TickNode(bt, *child, nowMs);
                if (bt.state_ == "failed" || bt.state_ == "cancelled") return;
            }
            if (child->state == "running") return;
            // A skipped step was cancelled before it finished, so the sequence cannot succeed.
            if (isSeq && (child->state == "failed" || child->state == "skipped")) {
                node.state = "failed";
                node.detail = child->detail;
                bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
                return;
            }
            if (!isSeq && child->state == "succeeded") {
                node.state = "succeeded";
                node.detail.clear();
                bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, "", node.runs);
                return;
            }
        }
        node.state = isSeq ? "succeeded" : "failed";
        node.detail = isSeq ? "" : (node.children.empty() ? "" : node.children.back()->detail);
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
        return;
    }

    if (t == "parallel" || t == "taskgraph") {
        if (node.state == "idle") {
            node.hasStatus = true;
            node.state = "running";
            node.runs++;
            bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, node.state, "", node.runs);
        }
        // In a taskgraph a child waits for the siblings it depends on. They come before it, so one
        // pass starts everything that can start. Nothing new starts once a task has failed.
        bool graphFailed = false;
        for (const auto& child : node.children) {
            if (t == "taskgraph" && (child->state == "failed" || child->state == "skipped")) graphFailed = true;
        }
        for (const auto& child : node.children) {
            if (child->state == "idle") {
                bool ready = !graphFailed;
                for (size_t i : child->graphAfter) ready = ready && node.children[i]->state == "succeeded";
                if (!ready) continue;
            }
            if (child->state == "idle" || child->state == "running") {
                TickNode(bt, *child, nowMs);
                if (bt.state_ == "failed" || bt.state_ == "cancelled") return;
                if (t == "taskgraph" && child->state == "failed") graphFailed = true;
            }
        }
        int total = static_cast<int>(node.children.size());
        int reqSuccess = (node.parallelSuccessMode == "any") ? 1
                       : ((node.parallelSuccessMode == "count") ? node.parallelSuccessCount : total);

        int succ = 0, running = 0;
        std::string firstFailDetail;
        for (const auto& child : node.children) {
            if (child->state == "succeeded") succ++;
            else if (child->state == "failed" && firstFailDetail.empty()) firstFailDetail = child->detail;
            else if (child->state == "running" || child->state == "idle") running++;
        }
        if (succ >= reqSuccess || succ + running < reqSuccess) {
            for (const auto& child : node.children) {
                if (child->state == "running") CancelSubtreeJobs(bt, *child, true);
            }
            node.state = (succ >= reqSuccess) ? "succeeded" : "failed";
            node.detail = (succ >= reqSuccess) ? "" : firstFailDetail;
            bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
        }
        return;
    }

    if (t == "if") {
        if (node.state == "idle") {
            node.hasStatus = true;
            node.state = "running";
            node.ifBranch = 0;
            bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, node.state, "", node.runs);
        }
        if (node.ifBranch == 0) {
            TickNode(bt, *node.condChild, nowMs);
            if (bt.state_ == "failed" || bt.state_ == "cancelled" || node.condChild->state == "running") return;
            if (node.condChild->state == "succeeded") {
                node.ifBranch = 1;
            } else if (!node.elseChild) {
                node.state = "succeeded";
                node.detail.clear();
                bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, "", node.runs);
                return;
            } else {
                node.ifBranch = 2;
            }
        }
        BtNode* branch = (node.ifBranch == 1) ? node.thenChild.get() : node.elseChild.get();
        TickNode(bt, *branch, nowMs);
        if (bt.state_ == "failed" || bt.state_ == "cancelled" || branch->state == "running") return;
        node.state = branch->state;
        node.detail = branch->detail;
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
        return;
    }

    if (t == "catch") {
        if (node.state == "idle") {
            node.hasStatus = true;
            node.state = "running";
            node.catchPhase = 0;
            node.catchRetries = 0;
            node.catchHandlerIndex = -1;
            node.catchHandlerRetries.assign(node.catchHandlers.size(), 0);
            node.catchHandler.clear();
            node.runs++;
            bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, node.state, "", node.runs);
        }
        auto finishCatch = [&](bool ok, const std::string& detail) {
            node.state = ok ? "succeeded" : "failed";
            node.detail = detail;
            bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
        };
        auto startOtherwise = [&](bool maxRetriesExceeded, const std::string& directReason = "") -> bool {
            if (!node.otherwiseChild) return false;
            node.catchPhase = 3;
            ResetSubtreeForRun(bt, *node.otherwiseChild, false);
            if (maxRetriesExceeded && node.otherwiseChild->type == "escalate" &&
                !node.otherwiseChild->responderUser) {
                node.otherwiseChild->escalateDirectToSv = true;
                node.otherwiseChild->escalateDirectReason = directReason;
            }
            return true;
        };
        // The one place that decides a handler's own maxRetries is used up. Checked before the
        // handler's `do` runs (phase 0), and again before a retry is counted (phase 1).
        auto handlerExhausted = [&](size_t idx) -> bool {
            const BtCatchHandler& hh = node.catchHandlers[idx];
            if (!hh.thenRetry || hh.maxRetries <= 0) return false;
            if (node.catchHandlerRetries.size() < node.catchHandlers.size()) {
                node.catchHandlerRetries.assign(node.catchHandlers.size(), 0);
            }
            return node.catchHandlerRetries[idx] >= hh.maxRetries;
        };
        // Ends the catch for an exhausted handler: onExhausted "fail" stops here, the default runs `otherwise`.
        auto finishExhausted = [&](const BtCatchHandler& hh) {
            if (hh.failOnExhausted) {
                std::string engines;
                const BtNode* leaf = CatchFailureLeaf(*node.singleChild);
                if (leaf) {
                    for (const auto& c : leaf->engineCandidates) {
                        if (!engines.empty()) engines += ", ";
                        engines += c.engine + "/" + c.model;
                    }
                }
                finishCatch(false, node.catchHandler + " exhausted after " +
                                       std::to_string(hh.maxRetries) + " retries; engines: " +
                                       (engines.empty() ? std::string("none") : engines));
                return;
            }
            if (startOtherwise(true)) return;
            finishCatch(false, node.catchHandler + " handler maxRetries exceeded");
        };
        while (node.state == "running") {
            if (node.catchPhase == 0) {
                if (!node.singleChild) { finishCatch(false, "missing child"); return; }
                TickNode(bt, *node.singleChild, nowMs);
                if (bt.state_ == "failed" || bt.state_ == "cancelled" ||
                    node.singleChild->state == "running") return;
                if (node.singleChild->state == "succeeded") {
                    finishCatch(true, node.catchHandler);
                    return;
                }
                const BtNode* failedLeaf = CatchFailureLeaf(*node.singleChild);
                // A stalled step (doc/bt-spec.md) is never retried by a handler, not even `*`: the
                // gate takes it straight to the supervisor (or fails it when unattended).
                if (failedLeaf && failedLeaf->hasFailureDiagnostic && failedLeaf->failureDiagnostic.is_object() &&
                    failedLeaf->failureDiagnostic.value("class", std::string()) == "stalled") {
                    if (startOtherwise(true, failedLeaf->detail)) continue;
                    finishCatch(false, failedLeaf->detail);
                    return;
                }
                if (failedLeaf && CatchOptsIntoImplFeedback(node) &&
                    failedLeaf->detail.rfind("repeatedFailure:", 0) == 0) {
                    finishCatch(false, failedLeaf->detail);
                    return;
                }
                int idx = MatchCatchHandler(node, failedLeaf);
                // A rate limit whose reset is not short (doc/bt-spec.md "Rate limits") is never
                // waited out by a handler's short `wait`: the engine switch already ran, so no
                // candidate is left and the step stops with a report. A short reset keeps the handler's
                // wait, and so does a longer `wait`, which a user wrote on purpose.
                if (idx >= 0 && failedLeaf && failedLeaf->hasFailureDiagnostic &&
                    failedLeaf->failureDiagnostic.value("class", std::string()) == "rate_limited" &&
                    !IsShortRateLimitReset(BtRateLimitResetEpochSec(failedLeaf->failureDiagnostic),
                                           BtWallClockEpochMs())) {
                    const BtNode* handlerDo = node.catchHandlers[static_cast<size_t>(idx)].doNode.get();
                    if (handlerDo && handlerDo->type == "wait" && handlerDo->sec <= kBtShortRateLimitWaitSec) {
                        std::string engines;
                        const BtNode* leaf = CatchFailureLeaf(*node.singleChild);
                        if (leaf) {
                            for (const auto& c : leaf->engineCandidates) {
                                if (!engines.empty()) engines += ", ";
                                engines += c.engine + "/" + c.model;
                            }
                        }
                        const int64_t resetSec = BtRateLimitResetEpochSec(failedLeaf->failureDiagnostic);
                        finishCatch(false, "rate_limited: reset is not short and no engine is left; stop and report. engines: " +
                                               (engines.empty() ? std::string("none") : engines) +
                                               (resetSec > 0 ? ", resetsAtEpochSec: " + std::to_string(resetSec)
                                                             : std::string(", reset unknown")));
                        return;
                    }
                }
                if (idx >= 0 && node.catchHandlers[static_cast<size_t>(idx)].doNode) {
                    node.catchHandlerIndex = idx;
                    node.catchHandler = CatchHandlerLabel(node.catchHandlers[static_cast<size_t>(idx)], idx);
                    node.detail = node.catchHandler;
                    if (handlerExhausted(static_cast<size_t>(idx))) {
                        // Used up: go straight to the exhausted path without running the handler's `do`.
                        finishExhausted(node.catchHandlers[static_cast<size_t>(idx)]);
                        if (node.state != "running") return;
                        continue;
                    }
                    node.catchPhase = 1;
                    ResetSubtreeForRun(bt, *node.catchHandlers[static_cast<size_t>(idx)].doNode, false);
                    continue;
                }
                if (startOtherwise(false)) continue;
                finishCatch(false, node.singleChild->detail);
                return;
            }
            if (node.catchPhase == 1) {
                size_t idx = static_cast<size_t>(node.catchHandlerIndex);
                if (node.catchHandlerIndex < 0 || idx >= node.catchHandlers.size() ||
                    !node.catchHandlers[idx].doNode) {
                    finishCatch(false, "invalid catch handler");
                    return;
                }
                const BtCatchHandler& h = node.catchHandlers[idx];
                TickNode(bt, *h.doNode, nowMs);
                if (bt.state_ == "failed" || bt.state_ == "cancelled" || h.doNode->state == "running") return;
                if (h.doNode->state == "failed") {
                    if (startOtherwise(true)) continue;
                    finishCatch(false, node.catchHandler + " do failed: " + h.doNode->detail);
                    return;
                }
                if (!h.thenRetry) {
                    finishCatch(true, node.catchHandler);
                    return;
                }
                if (h.maxRetries > 0) {
                    // Per-handler limit (counted for this catch run only). Phase 0 already checked it
                    // before `do` ran; this is the same check, so it only ends the catch if it is used up.
                    if (handlerExhausted(idx)) {
                        finishExhausted(h);
                        if (node.state != "running") return;
                        continue;
                    }
                    node.catchHandlerRetries[idx]++;
                }
                if (node.catchRetries >= node.catchMaxRetries) {
                    if (startOtherwise(true)) continue;
                    finishCatch(false, node.catchHandler + " maxRetries exceeded");
                    return;
                }
                node.catchRetries++;
                node.catchPhase = 0;
                ResetSubtreeForRun(bt, *node.singleChild, false);
                continue;
            }
            if (node.catchPhase == 3 && node.otherwiseChild) {
                TickNode(bt, *node.otherwiseChild, nowMs);
                if (bt.state_ == "failed" || bt.state_ == "cancelled" ||
                    node.otherwiseChild->state == "running") return;
                bool ok = node.otherwiseChild->state == "succeeded";
                std::string detail = node.otherwiseChild->detail.empty()
                    ? node.catchHandler
                    : (node.catchHandler.empty() ? node.otherwiseChild->detail
                                                 : node.catchHandler + ": " + node.otherwiseChild->detail);
                finishCatch(ok, detail);
                return;
            }
            finishCatch(false, "invalid catch phase");
            return;
        }
        return;
    }

    if (t == "retry") {
        if (node.state == "idle") {
            node.hasStatus = true;
            node.state = "running";
            node.runs = 1;
            bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, node.state, "", node.runs);
        }
        while (node.state == "running") {
            if (node.retryDeadlineMs > nowMs) return;
            node.retryDeadlineMs = 0;
            TickNode(bt, *node.singleChild, nowMs);
            if (bt.state_ == "failed" || bt.state_ == "cancelled" || node.singleChild->state == "running") return;
            if (node.singleChild->state == "succeeded") {
                node.state = "succeeded";
                node.detail.clear();
                bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, "", node.runs);
                return;
            }
            if (node.runs < node.maxCount) {
                node.runs++;
                ResetSubtreeForRun(bt, *node.singleChild, false);
                if (node.delaySec > 0) {
                    node.retryDeadlineMs = nowMs + static_cast<int64_t>(node.delaySec) * 1000;
                    return;
                }
            } else {
                node.state = "failed";
                node.detail = node.singleChild->detail;
                bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
                return;
            }
        }
        return;
    }

    if (t == "repeat") {
        if (node.state == "idle") {
            node.hasStatus = true;
            node.state = "running";
            node.runs = 1;
            node.repeatWaitingUntil = false;
            bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, node.state, "", node.runs);
        }
        while (node.state == "running") {
            if (!node.repeatWaitingUntil) {
                TickNode(bt, *node.singleChild, nowMs);
                if (bt.state_ == "failed" || bt.state_ == "cancelled" || node.singleChild->state == "running") return;
                if (node.singleChild->state == "failed") {
                    node.state = "failed";
                    node.detail = node.singleChild->detail;
                    bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
                    return;
                }
                if (node.untilChild) {
                    node.repeatWaitingUntil = true;
                    ResetSubtreeForRun(bt, *node.untilChild, false);
                }
            }
            if (node.repeatWaitingUntil && node.untilChild) {
                TickNode(bt, *node.untilChild, nowMs);
                if (bt.state_ == "failed" || bt.state_ == "cancelled" || node.untilChild->state == "running") return;
                node.repeatWaitingUntil = false;
                if (node.untilChild->state == "succeeded") {
                    node.state = "succeeded";
                    node.detail.clear();
                    bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, "", node.runs);
                    return;
                }
            }
            if (node.runs < node.maxCount) {
                node.runs++;
                ResetSubtreeForRun(bt, *node.singleChild, false);
            } else {
                node.state = node.untilChild ? "failed" : "succeeded";
                node.detail = node.untilChild ? "until condition not satisfied after max repeats" : "";
                bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
                return;
            }
        }
        return;
    }

    if (t == "invert" || t == "forceSuccess" || t == "forceFailure") {
        if (node.state == "idle") {
            node.hasStatus = true;
            node.state = "running";
            node.runs++;
            bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, node.state, "", node.runs);
        }
        TickNode(bt, *node.singleChild, nowMs);
        if (bt.state_ == "failed" || bt.state_ == "cancelled" || node.singleChild->state == "running") return;

        if (t == "invert") {
            node.state = (node.singleChild->state == "succeeded") ? "failed" : "succeeded";
            node.detail = (node.state == "failed") ? node.singleChild->detail : "";
        } else if (t == "forceSuccess") {
            node.state = "succeeded";
            node.detail.clear();
        } else {
            node.state = "failed";
            node.detail = node.singleChild->detail.empty() ? "forceFailure" : node.singleChild->detail;
        }
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
        return;
    }

    if (t == "timeout") {
        if (node.state == "idle") {
            node.hasStatus = true;
            node.state = "running";
            node.runs++;
            node.timeoutDeadlineMs = nowMs + static_cast<int64_t>(node.sec) * 1000;
            bt.EmitEvent(nowMs, "nodeStarted", node.nodeKey, node.state, "", node.runs);
        }
        TickNode(bt, *node.singleChild, nowMs);
        if (bt.state_ == "failed" || bt.state_ == "cancelled" || node.singleChild->state == "running") return;
        node.timeoutDeadlineMs = 0;
        // Left from an expiry before `bt retry` started again inside this node.
        if (node.hasFailureDiagnostic) ApplyFailureDiagnostic(bt, node, "", true, nowMs);
        node.state = node.singleChild->state;
        node.detail = node.singleChild->detail;
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
        return;
    }
}

} // namespace pc
