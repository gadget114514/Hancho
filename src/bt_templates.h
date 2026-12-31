#pragma once

// Embedded behavior-tree templates for `hancho-cli bt template` and MCP `bt_template`
// (doc/obsoleted/HanchoExpectations.md 8.4). No files are looked up at runtime.

#include "common.h"
#include "nlohmann/json.hpp"

#include <cstdlib>
#include <functional>
#include <iostream>
#include <set>
#include <string>
#include <vector>

namespace pc {

struct BtTemplateEntry {
    std::string name;
    std::string description;
};

inline constexpr const char* kBtTemplateNote =
    "Replace every <...> placeholder with a real value (do not use ${...}) before "
    "bt validate / bt start. {engine}, {model}, the foreach expansions "
    "${t.*} / ${foreach:...} and the failure fields ${bt.failedStep}, "
    "${bt.failedExitCode}, ${bt.failedClass}, ${bt.failedDurationSec} and "
    "${bt.failedLogTail} are intentional runtime placeholders.";

inline const char* const kResilientAgentTemplate = R"JSON({
  "id": "resilient-agent",
  "summary": "An agent with hang watch, preflight probe, engine fallback and escalation",
  "intent": "Run one resilient agent; replace <...> placeholders before validation",
  "defaults": {
    "agent": {
      "idle": { "firstEventSec": 180, "outputSec": 600 },
      "probe": true
    }
  },
  "root": {
    "type": "catch",
    "id": "impl_guard",
    "child": {
      "type": "sequence",
      "id": "impl_and_test",
      "children": [
        {
          "type": "agent",
          "id": "impl",
          "summary": "<task summary>",
          "prompt": "Stay inside the project (cwd): do not read or write files outside it. If the task requires one, add it to needs and request a permit instead. If you cannot find the root cause, print 'HANCHO-RESULT: root_cause_not_found' on its own line, write a 'handoff' object ({suspected, tried, ruledOut}) to PC_BT_RESULT_FILE, and exit non-zero. <agent prompt>",
          "timeoutSec": 5400,
          "engines": [
            { "engine": "opencode", "model": "<primary-model>" },
            { "engine": "agy", "model": "<backup-model>" }
          ],
          "switchEngineOn": [
            "startup_hang",
            "auth_error",
            "probe_failed",
            "rate_limited",
            { "class": "fix_no_progress", "after": 1 },
            { "class": "fix_failed", "after": 2 },
            { "class": "root_cause_not_found", "after": 1 }
          ]
        },
        {
          "type": "exec",
          "id": "test",
          "summary": "Run tests",
          "command": "<test command>",
          "timeoutSec": 900,
          "blame": "impl"
        }
      ]
    },
    "handlers": [
      {
        "class": ["startup_hang", "idle_stall"],
        "do": { "type": "sequence", "children": [
          { "type": "set", "var": "hang", "value": "engine-switch-handled" },
          { "type": "fail", "detail": "startup_hang: no engine recovered the step; gate" }
        ] }
      },
       {
         "class": "rate_limited",
         "do": { "type": "wait", "sec": 60 },
         "thenRetry": true,
         "maxRetries": 3
       },
       {
         "class": "permission_denied",
         "do": { "type": "sequence", "children": [
           { "type": "set", "var": "permit", "value": "requested" },
           { "type": "fail", "detail": "permission_denied: permit requested; gate" }
         ] }
       },
       {
         "cause": "fast_exit",
         "do": { "type": "set", "var": "fast_exit_retried", "value": "1" },
         "thenRetry": true,
         "maxRetries": 1
       }
    ],
    "otherwise": {
      "type": "escalate",
      "id": "gate",
      "responder": "llm",
      "timeoutSec": 600,
      "question": "Step ${bt.failedStep} failed (exit=${bt.failedExitCode}, class=${bt.failedClass}, ${bt.failedDurationSec}s). Recent log: ${bt.failedLogTail} Decide: continue, stop, or takeover.",
      "guidance": "A fast exit 1 was already retried once. Decide whether to continue, stop, or take over.",
      "expect": ["continue", "stop", "takeover"],
      "include": { "logs": ["impl"], "logLines": 100 }
    },
    "maxRetries": 4
  }
})JSON";

inline const char* const kCardSequenceTemplate = R"JSON({
  "id": "card-sequence",
  "summary": "Two ww cards in order, each hang-protected, with a build after each card",
  "intent": "Run ww cards with engine switching; replace <...> placeholders before validation",
  "maxConsecutiveSameFailures": 2,
  "defaults": {
    "agent": {
      "idle": { "firstEventSec": 180, "outputSec": 600 },
      "probe": true
    }
  },
  "root": {
    "type": "sequence",
    "children": [
      {
        "type": "catch",
        "id": "card_<card-id-1>_guard",
        "child": {
          "type": "exec",
          "id": "card_<card-id-1>",
          "summary": "Run ww card <card-id-1>",
          "command": "tools\\ww\\ww-run.cmd <card-id-1> -Main -Engine {engine} -Model {model} -Root <root> -JsonStdout",
          "estimateSec": 2700,
          "timeoutSec": 5400,
          "requiredTools": ["bash"],
          "success": {
            "exitCode": 0,
            "contentFile": "<report-path>",
            "contentRegex": "^Status:\\s*DONE[ \\t]*(\\r?\\n|(?![\\s\\S]))[\\s\\S]*<!--\\s*hancho:report-complete\\s*-->\\s*(?![\\s\\S])",
            "engineResult": true
          },
          "engines": [
            { "engine": "opencode", "model": "<primary-model>" },
            { "engine": "agy", "model": "<backup-model>" }
          ],
          "switchEngineOn": [
            "startup_hang",
            "auth_error",
            "probe_failed",
            "rate_limited",
            { "class": "fix_no_progress", "after": 1 },
            { "class": "fix_failed", "after": 2 },
            { "class": "root_cause_not_found", "after": 1 }
          ]
        },
        "handlers": [
          {
            "class": ["startup_hang", "idle_stall"],
            "do": { "type": "sequence", "children": [
              { "type": "set", "var": "hang", "value": "engine-switch-handled" },
              { "type": "fail", "detail": "startup_hang: no engine recovered the card; gate" }
            ] }
          },
          {
            "class": "rate_limited",
            "do": { "type": "wait", "sec": 60 },
            "thenRetry": true,
            "maxRetries": 3
          },
          {
            "cause": "fast_exit",
            "do": { "type": "set", "var": "fast_exit_retried", "value": "1" },
            "thenRetry": true,
            "maxRetries": 1
          }
        ],
        "otherwise": {
          "type": "escalate",
          "id": "gate_1",
          "responder": "llm",
          "timeoutSec": 600,
          "question": "Card <card-id-1>: step ${bt.failedStep} failed (exit=${bt.failedExitCode}, class=${bt.failedClass}, ${bt.failedDurationSec}s). Recent log: ${bt.failedLogTail} Decide: continue, stop, or takeover.",
          "guidance": "A fast exit 1 was already retried once. Decide whether to continue, stop, or take over.",
          "expect": ["continue", "stop", "takeover"],
          "include": { "logs": ["card_<card-id-1>"], "logLines": 100 }
        },
        "maxRetries": 4
      },
      {
        "type": "exec",
        "id": "build_after_<card-id-1>",
        "summary": "Build after card <card-id-1>",
        "command": "cmake --build build --config Release",
        "timeoutSec": 900
      },
      {
        "type": "catch",
        "id": "card_<card-id-2>_guard",
        "child": {
          "type": "exec",
          "id": "card_<card-id-2>",
          "summary": "Run ww card <card-id-2>",
          "command": "tools\\ww\\ww-run.cmd <card-id-2> -Main -Engine {engine} -Model {model} -Root <root> -JsonStdout",
          "estimateSec": 2700,
          "timeoutSec": 5400,
          "requiredTools": ["bash"],
          "success": {
            "exitCode": 0,
            "contentFile": "<report-path>",
            "contentRegex": "^Status:\\s*DONE[ \\t]*(\\r?\\n|(?![\\s\\S]))[\\s\\S]*<!--\\s*hancho:report-complete\\s*-->\\s*(?![\\s\\S])",
            "engineResult": true
          },
          "engines": [
            { "engine": "opencode", "model": "<primary-model>" },
            { "engine": "agy", "model": "<backup-model>" }
          ],
          "switchEngineOn": [
            "startup_hang",
            "auth_error",
            "probe_failed",
            "rate_limited",
            { "class": "fix_no_progress", "after": 1 },
            { "class": "fix_failed", "after": 2 },
            { "class": "root_cause_not_found", "after": 1 }
          ]
        },
        "handlers": [
          {
            "class": ["startup_hang", "idle_stall"],
            "do": { "type": "sequence", "children": [
              { "type": "set", "var": "hang", "value": "engine-switch-handled" },
              { "type": "fail", "detail": "startup_hang: no engine recovered the card; gate" }
            ] }
          },
          {
            "class": "rate_limited",
            "do": { "type": "wait", "sec": 60 },
            "thenRetry": true,
            "maxRetries": 3
          },
          {
            "cause": "fast_exit",
            "do": { "type": "set", "var": "fast_exit_retried", "value": "1" },
            "thenRetry": true,
            "maxRetries": 1
          }
        ],
        "otherwise": {
          "type": "escalate",
          "id": "gate_2",
          "responder": "llm",
          "timeoutSec": 600,
          "question": "Card <card-id-2>: step ${bt.failedStep} failed (exit=${bt.failedExitCode}, class=${bt.failedClass}, ${bt.failedDurationSec}s). Recent log: ${bt.failedLogTail} Decide: continue, stop, or takeover.",
          "guidance": "A fast exit 1 was already retried once. Decide whether to continue, stop, or take over.",
          "expect": ["continue", "stop", "takeover"],
          "include": { "logs": ["card_<card-id-2>"], "logLines": 100 }
        },
        "maxRetries": 4
      },
      {
        "type": "exec",
        "id": "build_after_<card-id-2>",
        "summary": "Build after card <card-id-2>",
        "command": "cmake --build build --config Release",
        "timeoutSec": 900
      }
    ]
  }
})JSON";

inline const char* const kTestSuiteTemplate = R"JSON({
  "id": "test-suite",
  "summary": "Build all targets, then run every smoke test found under tests/",
  "intent": "Build once and run a glob-driven smoke suite; replace <...> placeholders before validation",
  "root": {
    "type": "sequence",
    "children": [
      {
        "type": "exec",
        "id": "build",
        "summary": "Build Hancho and every smoke test",
        "command": "cmake --build build --config Release --target Hancho HanchoChat HanchoTerm wct hancho-cli ${foreach:tests/*_smoke.cpp:stem: }",
        "timeoutSec": 3600
      },
      {
        "type": "foreach",
        "id": "smokes",
        "glob": "tests/*_smoke.cpp",
        "as": "t",
        "mode": "all",
        "do": {
          "type": "exec",
          "id": "test_${t.stem}",
          "command": "build\\Release\\${t.stem}.exe",
          "summary": "Run ${t.stem}",
          "timeoutSec": 900
        }
      }
    ]
  }
})JSON";

inline const char* const kCardTemplate = R"JSON({
  "id": "card",
  "summary": "Run one task card (impl agent -> build -> test) with engine switching and catch",
  "intent": "Run one task card; replace <...> placeholders before validation",
  "defaults": {
    "agent": {
      "idle": { "firstEventSec": 180, "outputSec": 600 },
      "probe": true
    }
  },
  "root": {
    "type": "catch",
    "id": "impl_guard",
    "child": {
      "type": "sequence",
      "id": "impl_build_test",
      "children": [
        {
          "type": "agent",
          "id": "impl",
          "summary": "<card summary>",
          "prompt": "Stay inside the project (cwd): do not read or write files outside it. If the task requires one, add it to needs and request a permit instead. If you cannot find the root cause, print 'HANCHO-RESULT: root_cause_not_found' on its own line, write a 'handoff' object ({suspected, tried, ruledOut}) to PC_BT_RESULT_FILE, and exit non-zero. <card body>",
          "timeoutSec": 5400,
          "engines": [
            { "engine": "opencode", "model": "<primary-model>" },
            { "engine": "agy", "model": "<backup-model>" }
          ],
          "switchEngineOn": [
            "startup_hang",
            "auth_error",
            "probe_failed",
            "rate_limited",
            { "class": "fix_no_progress", "after": 1 },
            { "class": "fix_failed", "after": 2 },
            { "class": "root_cause_not_found", "after": 1 }
          ]
        },
        {
          "type": "catch",
          "id": "build_guard",
          "child": {
            "type": "exec",
            "id": "build",
            "summary": "Build",
            "command": "<build command>",
            "timeoutSec": 900,
            "failLineRegex": ": (fatal )?error [A-Z]+[0-9]+",
            "blame": "impl"
          },
          "handlers": [
            {
              "class": "build_collision",
              "do": { "type": "wait", "sec": 60 },
              "thenRetry": true,
              "maxRetries": 1
            }
          ],
          "otherwise": "fail"
        },
        {
          "type": "exec",
          "id": "test",
          "summary": "Run tests",
          "command": "<test command>",
          "timeoutSec": 900,
          "blame": "impl"
        }
      ]
    },
    "handlers": [
      {
        "class": ["startup_hang", "idle_stall"],
        "do": { "type": "sequence", "children": [
          { "type": "set", "var": "hang", "value": "engine-switch-handled" },
          { "type": "fail", "detail": "startup_hang: no engine recovered the card; gate" }
        ] }
      },
      {
        "class": "rate_limited",
        "do": { "type": "wait", "sec": 60 },
        "thenRetry": true,
        "maxRetries": 3
      },
      {
        "class": "noUsableEngine",
        "do": { "type": "fail", "detail": "noUsableEngine: no engine left; stop and report" }
      },
      {
        "class": "permission_denied",
        "do": { "type": "sequence", "children": [
          { "type": "set", "var": "permit", "value": "requested" },
          { "type": "fail", "detail": "permission_denied: permit requested; gate" }
        ] }
      },
      {
        "cause": "impl_feedback",
        "do": { "type": "set", "var": "impl_feedback", "value": "1" },
        "thenRetry": true,
        "maxRetries": 1
      },
      {
        "cause": "fast_exit",
        "do": { "type": "set", "var": "fast_exit_retried", "value": "1" },
        "thenRetry": true,
        "maxRetries": 1
      }
    ],
    "otherwise": {
      "type": "escalate",
      "id": "gate",
      "responder": "llm",
      "timeoutSec": 600,
      "question": "Step ${bt.failedStep} failed (exit=${bt.failedExitCode}, class=${bt.failedClass}, ${bt.failedDurationSec}s). Recent log: ${bt.failedLogTail} Decide: continue, stop, or takeover.",
      "guidance": "A fast exit 1 was already retried once. If the build or test step timed out, its finished outputs are kept: repeating only that step (not the impl) can continue the card. Decide whether to continue, stop, or take over.",
      "expect": ["continue", "stop", "takeover"],
      "include": { "logs": [], "logLines": 100 }
    },
    "maxRetries": 8
  }
})JSON";

inline const char* const kTaskOrchestratorTemplate = R"JSON({
  "id": "task-orchestrator",
  "summary": "Run several Hancho tasks in order; ask the supervisor when one fails",
  "intent": "Run whole tasks as steps of one tree; replace <...> placeholders before validation",
  "root": {
    "type": "fallback",
    "id": "tasks_guard",
    "children": [
      {
        "type": "sequence",
        "id": "tasks",
        "children": [
          { "type": "task", "id": "first", "taskId": "<task_1>", "timeoutSec": 21600 },
          { "type": "task", "id": "second", "taskId": "<task_2>", "timeoutSec": 21600 }
        ]
      },
      {
        "type": "escalate",
        "id": "gate",
        "question": "Step ${bt.failedStep} failed (${bt.failedClass}): ${bt.failedLogTail}. The tasks after it have not started.",
        "guidance": "Read the task with task show <id> --why. Answer stop, fix or redo the failed card, then run bt retry --from <step> to go on from there. Answer takeover to run the remaining tasks yourself; the tree then ends without them.",
        "expect": ["stop", "takeover"]
      }
    ]
  }
})JSON";

inline std::vector<BtTemplateEntry> BtTemplateEntries() {
    return {
        {"resilient-agent",
         "Agent with idle defaults, probe, two approved engines, catch handlers and takeover-ready escalation."},
        {"card-sequence",
         "ww cards in order, each hang-protected with engines and catch, plus a build exec after each card."},
        {"test-suite",
         "Build targets with ${foreach:...}, then run each tests/*_smoke.cpp via a foreach node (mode all)."},
        {"card",
         "Task card flow: impl agent -> build -> test (both blaming impl), with engine switching and catch."},
        {"task-orchestrator",
         "Run whole Hancho tasks as steps (type task) in order, with a supervisor gate when one fails."}
    };
}

inline nlohmann::json BtTemplateDefinition(const std::string& name) {
    const char* text = nullptr;
    if (name == "resilient-agent" || name == "resilient-worker") text = kResilientAgentTemplate;
    else if (name == "card-sequence") text = kCardSequenceTemplate;
    else if (name == "test-suite") text = kTestSuiteTemplate;
    else if (name == "card") text = kCardTemplate;
    else if (name == "task-orchestrator") text = kTaskOrchestratorTemplate;
    else return nullptr;
    return nlohmann::json::parse(text, nullptr, false);
}

// True when the BT subtree contains at least one escalate node (any child slot).
inline bool BtTreeHasEscalate(const nlohmann::json& node) {
    if (node.is_object()) {
        if (node.value("type", std::string()) == "escalate") return true;
        for (auto it = node.begin(); it != node.end(); ++it) {
            if (BtTreeHasEscalate(it.value())) return true;
        }
    } else if (node.is_array()) {
        for (const auto& c : node) {
            if (BtTreeHasEscalate(c)) return true;
        }
    }
    return false;
}

// Puts fallback on every escalate node that has none. Returns how many nodes were changed.
inline int BtApplyEscalateFallback(nlohmann::json& node, const nlohmann::json& fallback) {
    int changed = 0;
    if (node.is_object()) {
        if (node.value("type", std::string()) == "escalate" && !node.contains("fallback")) {
            node["fallback"] = fallback;
            ++changed;
        }
        for (auto it = node.begin(); it != node.end(); ++it) {
            changed += BtApplyEscalateFallback(it.value(), fallback);
        }
    } else if (node.is_array()) {
        for (auto& c : node) changed += BtApplyEscalateFallback(c, fallback);
    }
    return changed;
}

// First escalate node whose destination would be an LLM (responder != "user") and that has no
// fallback. Walks every object value and array element so children/child/handlers/otherwise and
// any future child slot are covered. Returns nullptr when all escalations are answerable.
inline const nlohmann::json* BtFindAmbiguousEscalate(const nlohmann::json& node) {
    if (node.is_object()) {
        const bool isEscalate = node.value("type", std::string()) == "escalate";
        if (isEscalate) {
            const std::string responder = (node.contains("responder") && node["responder"].is_string())
                ? node["responder"].get<std::string>() : std::string();
            if (responder != "user" && !node.contains("fallback")) return &node;
        }
        for (auto it = node.begin(); it != node.end(); ++it) {
            const nlohmann::json* found = BtFindAmbiguousEscalate(it.value());
            if (found) return found;
        }
    } else if (node.is_array()) {
        for (const auto& c : node) {
            const nlohmann::json* found = BtFindAmbiguousEscalate(c);
            if (found) return found;
        }
    }
    return nullptr;
}

// Card params / cardDefaults key "escalateFallback": {"afterSec": >0, "engine"?: str, "model"?: str}.
inline bool ValidateCardEscalateFallback(const nlohmann::json& params, std::string& err) {
    if (!params.is_object() || !params.contains("escalateFallback")) return true;
    const nlohmann::json& fb = params["escalateFallback"];
    if (!fb.is_object()) { err = "escalateFallback must be an object {afterSec, engine, model}"; return false; }
    if (!fb.contains("afterSec") || !fb["afterSec"].is_number_integer() || fb["afterSec"].get<long long>() <= 0) {
        err = "escalateFallback.afterSec must be a positive integer";
        return false;
    }
    for (const char* k : {"engine", "model", "list"}) {
        if (fb.contains(k) && !fb[k].is_string()) {
            err = std::string("escalateFallback.") + k + " must be a string";
            return false;
        }
    }
    if (fb.contains("command")) { err = "escalateFallback.command is not supported; use engine/model"; return false; }
    for (auto it = fb.begin(); it != fb.end(); ++it) {
        if (it.key() != "afterSec" && it.key() != "engine" && it.key() != "model" && it.key() != "list") {
            err = "escalateFallback has unknown field '" + it.key() + "'";
            return false;
        }
    }
    return true;
}

// Card params / cardDefaults key "buildResource": a string or an array of non-empty strings naming the
// write locks (BT resources.write) that the card's build and test steps take. Unset = no lock.
inline bool ValidateBuildResource(const nlohmann::json& params, std::string& err) {
    if (!params.is_object() || !params.contains("buildResource")) return true;
    const nlohmann::json& br = params["buildResource"];
    if (br.is_string()) {
        if (br.get<std::string>().empty()) { err = "buildResource must not be an empty string"; return false; }
        return true;
    }
    if (br.is_array()) {
        for (const auto& item : br) {
            if (!item.is_string() || item.get<std::string>().empty()) {
                err = "buildResource array must contain only non-empty strings";
                return false;
            }
        }
        return true;
    }
    err = "buildResource must be a string or an array of strings";
    return false;
}

// Card params / cardDefaults keys "buildTimeoutSec" and "testTimeoutSec": positive integers that
// replace the build/test step timeoutSec. Unset keeps the template value (900 s).
inline bool ValidateCardStepTimeouts(const nlohmann::json& params, std::string& err) {
    if (!params.is_object()) return true;
    for (const char* k : {"buildTimeoutSec", "testTimeoutSec"}) {
        if (!params.contains(k)) continue;
        const nlohmann::json& v = params[k];
        if (!v.is_number_integer() || v.get<long long>() <= 0) {
            err = std::string(k) + " must be a positive integer (seconds)";
            return false;
        }
    }
    return true;
}

// Puts the card's build/test time limits on the step. Unset leaves the template timeoutSec as is.
inline void ApplyCardStepTimeout(nlohmann::json& stepNode, const std::string& stepId, const nlohmann::json& params) {
    const char* key = nullptr;
    if (stepId == "build") key = "buildTimeoutSec";
    else if (stepId == "test") key = "testTimeoutSec";
    if (!key || !params.is_object() || !params.contains(key)) return;
    stepNode["timeoutSec"] = params[key];
}

// The write-lock names for a card's build/test steps; a string becomes a one-element list.
inline std::vector<std::string> BuildResourceWriteList(const nlohmann::json& params) {
    std::vector<std::string> out;
    if (!params.is_object() || !params.contains("buildResource")) return out;
    const nlohmann::json& br = params["buildResource"];
    if (br.is_string()) {
        out.push_back(br.get<std::string>());
    } else if (br.is_array()) {
        for (const auto& item : br) {
            if (item.is_string()) out.push_back(item.get<std::string>());
        }
    }
    return out;
}

// Puts the card's buildResource locks on a build/test step as BT resources.write. Unset leaves the
// step untouched, so Hancho does not guess a lock from the command.
inline void ApplyBuildResourceWriteToStep(nlohmann::json& stepNode, const nlohmann::json& params) {
    const std::vector<std::string> locks = BuildResourceWriteList(params);
    if (locks.empty()) return;
    nlohmann::json writeArr = nlohmann::json::array();
    for (const auto& lock : locks) writeArr.push_back(lock);
    stepNode["resources"] = nlohmann::json{{"write", std::move(writeArr)}};
}

// Card effective params: the task's cardDefaults, overridden key by key by the card's params.
inline nlohmann::json MergeCardParams(const nlohmann::json& taskCardDefaults, const nlohmann::json& cardParams) {
    nlohmann::json merged = nlohmann::json::object();
    if (taskCardDefaults.is_object()) {
        for (auto it = taskCardDefaults.begin(); it != taskCardDefaults.end(); ++it) merged[it.key()] = it.value();
    }
    if (cardParams.is_object()) {
        for (auto it = cardParams.begin(); it != cardParams.end(); ++it) merged[it.key()] = it.value();
    }
    return merged;
}

// The task record must carry cardDefaults.escalateFallback before any card can be added or edited.
inline bool RequireTaskEscalateFallback(const std::string& taskId, const nlohmann::json& taskRec,
                                        std::string& err) {
    if (taskRec.is_object() && taskRec.contains("cardDefaults") && taskRec["cardDefaults"].is_object() &&
        taskRec["cardDefaults"].contains("escalateFallback")) {
        return true;
    }
    err = "task '" + taskId + "' must set cardDefaults.escalateFallback {afterSec, engine?, model?, list?} "
          "(hancho-cli task update " + taskId + " --card-defaults ...)";
    return false;
}

// Escalate fallback for a card: the task's cardDefaults.escalateFallback is required; the card's
// own escalateFallback (params) comes first when present and the task's is kept as an alternate,
// so a card/task LLM that is down still leaves the other one (then the system lists) to answer.
inline bool ComposeCardEscalateFallback(const std::string& taskId,
                                        const nlohmann::json& taskCardDefaults,
                                        const nlohmann::json& cardParams,
                                        nlohmann::json& outFallback,
                                        std::string& err) {
    if (!taskCardDefaults.is_object() || !taskCardDefaults.contains("escalateFallback")) {
        err = "task '" + taskId + "' must set cardDefaults.escalateFallback {afterSec, engine?, model?, list?} "
              "(hancho-cli task update " + taskId + " --card-defaults ...)";
        return false;
    }
    if (!ValidateCardEscalateFallback(taskCardDefaults, err)) { err = "task cardDefaults: " + err; return false; }
    if (!ValidateCardEscalateFallback(cardParams, err)) return false;
    const nlohmann::json& taskFb = taskCardDefaults["escalateFallback"];
    if (cardParams.is_object() && cardParams.contains("escalateFallback")) {
        outFallback = cardParams["escalateFallback"];
        nlohmann::json alt = nlohmann::json::object();
        for (const char* k : {"engine", "model", "list"}) {
            if (taskFb.contains(k)) alt[k] = taskFb[k];
        }
        if (!alt.empty()) outFallback["alternates"] = nlohmann::json::array({alt});
    } else {
        outFallback = taskFb;
    }
    return true;
}

// Card format check: the card's template must exist and contain an escalate node, so a failure
// always reaches a decision point instead of ending silently.
inline bool ValidateCardTemplateFormat(const std::string& tmplName, std::string& err) {
    const std::string name = tmplName.empty() ? std::string("card") : tmplName;
    const nlohmann::json def = BtTemplateDefinition(name);
    if (def.is_null() || !def.is_object()) { err = "unknown bt template: " + name; return false; }
    if (!BtTreeHasEscalate(def.value("root", nlohmann::json()))) {
        err = "card template '" + name + "' has no escalate node; a card must reach an escalate when it fails";
        return false;
    }
    return true;
}

// A card whose escalate node has no LLM destination is ambiguous: it would wait for a human
// resume or time out. Reject it unless the node is a human escalation (responder: "user") or an
// effective escalateFallback supplies the LLM to ask.
inline bool ValidateCardEscalateDestination(const std::string& tmplName,
                                            const nlohmann::json& effectiveParams,
                                            std::string& err) {
    const std::string name = tmplName.empty() ? std::string("card") : tmplName;
    nlohmann::json def = BtTemplateDefinition(name);
    if (def.is_null() || !def.is_object()) { err = "unknown bt template: " + name; return false; }
    nlohmann::json root = def.value("root", nlohmann::json());
    if (effectiveParams.is_object() && effectiveParams.contains("escalateFallback")) {
        BtApplyEscalateFallback(root, effectiveParams["escalateFallback"]);
    }
    const nlohmann::json* ambiguous = BtFindAmbiguousEscalate(root);
    if (ambiguous) {
        std::string nodeId = (ambiguous->contains("id") && ambiguous->at("id").is_string())
            ? ambiguous->at("id").get<std::string>() : std::string("escalate");
        err = "card template '" + name + "' escalate node '" + nodeId +
              "' has no LLM destination: set responder: \"user\" on the node or add "
              "escalateFallback {afterSec, engine?, model?, list?}";
        return false;
    }
    return true;
}

inline nlohmann::json BtTemplateListJson() {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& e : BtTemplateEntries()) {
        arr.push_back(nlohmann::json{{"name", e.name}, {"description", e.description}});
    }
    return nlohmann::json{{"ok", true}, {"templates", std::move(arr)}, {"note", kBtTemplateNote}};
}

inline nlohmann::json BtTemplateResult(const std::string& name) {
    if (name.empty()) return BtTemplateListJson();
    nlohmann::json def = BtTemplateDefinition(name);
    if (def.is_null()) {
        return nlohmann::json{{"ok", false}, {"error", "unknown bt template: " + name}};
    }
    const std::string canonicalName = (name == "resilient-worker") ? "resilient-agent" : name;
    std::string description;
    for (const auto& e : BtTemplateEntries()) {
        if (e.name == canonicalName) { description = e.description; break; }
    }
    return nlohmann::json{{"ok", true}, {"name", name}, {"description", description},
                          {"note", kBtTemplateNote}, {"bt", std::move(def)}};
}

inline std::string BtTemplateListText() {
    std::string out = "Behavior tree templates:\n\n";
    for (const auto& e : BtTemplateEntries()) {
        out += "  " + e.name + "  - " + e.description + "\n";
    }
    out += "\nNote: " + std::string(kBtTemplateNote) + "\n";
    return out;
}

inline int RunBtTemplateCommand(const std::vector<std::string>& args, bool jsonOutput) {
    std::string name;
    bool wantsHelp = false;
    for (size_t i = 3; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--json" || a == "-j") continue;
        if (a == "--help" || a == "-h") wantsHelp = true;
        else if (!a.empty() && a[0] != '-' && name.empty()) name = a;
    }
    if (wantsHelp) {
        std::cout << "Usage: hancho-cli bt template [<name>] [--json]\n\n"
                  << BtTemplateListText()
                  << "\nWith a name, prints the full BT JSON (--json: raw JSON, ready to save "
                     "and pass to bt start --file).\n";
        return 0;
    }
    if (name.empty()) {
        if (jsonOutput) std::cout << BtTemplateListJson().dump(2) << "\n";
        else std::cout << BtTemplateListText();
        return 0;
    }
    nlohmann::json def = BtTemplateDefinition(name);
    if (def.is_null()) {
        if (jsonOutput) {
            std::cout << nlohmann::json{{"ok", false}, {"error", "unknown bt template: " + name}}.dump() << "\n";
        } else {
            std::cerr << "Error: unknown bt template: " << name << "\n";
        }
        return 1;
    }
    if (jsonOutput) {
        std::cout << def.dump(2) << "\n";
    } else {
        std::string description;
        for (const auto& e : BtTemplateEntries()) {
            if (e.name == name) { description = e.description; break; }
        }
        std::cout << description << "\nNote: " << kBtTemplateNote << "\n\n"
                  << def.dump(2) << "\n";
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Phase 1: BT Node Macro Templates (`type: "template"`, 1-level expansion)
// ---------------------------------------------------------------------------

inline const char* const kMacroTestFixRetest = R"JSON({
  "schemaVersion": 1,
  "name": "test-fix-retest",
  "description": "Run tests, and on failure repeat fix worker + rebuild + retest up to maxRetries, escalating if still failing.",
  "params": {
    "testCommand": { "type": "string", "required": true },
    "buildCommand": { "type": "string", "default": "" },
    "fixPrompt": { "type": "string", "default": "Fix the test failure using ${test.logFile} without weakening test assertions." },
    "maxRetries": { "type": "integer", "default": 2 }
  },
  "root": {
    "type": "fallback",
    "id": "guard",
    "children": [
      {
        "type": "exec",
        "id": "test",
        "command": "${params.testCommand}",
        "summary": "Run test suite",
        "timeoutSec": 600,
        "maxAttempts": 1
      },
      {
        "type": "sequence",
        "id": "fix_and_retest",
        "children": [
          {
            "type": "agent",
            "id": "fix",
            "prompt": "${params.fixPrompt}",
            "summary": "Fix failing test",
            "timeoutSec": 1800,
            "maxAttempts": 1
          },
          {
            "type": "exec",
            "id": "retest",
            "command": "${params.testCommand}",
            "summary": "Re-run test suite after fix",
            "timeoutSec": 600,
            "maxAttempts": 1
          }
        ]
      },
      {
        "type": "escalate",
        "id": "escalate_test_fail",
        "question": "Test failed even after fix attempt (exit ${test.exitCode}). How should we proceed?",
        "expect": ["retry", "stop"],
        "include": { "logs": ["test", "retest"], "lines": 80 },
        "timeoutSec": 3600
      }
    ]
  }
})JSON";

inline const char* const kMacroImplementReviewVerify = R"JSON({
  "schemaVersion": 1,
  "name": "implement-review-verify",
  "description": "Mode 1 (serial/exclusive): implement worker -> locked verify job -> Fresh-Eyes review worker -> smoke job.",
  "params": {
    "taskPrompt": { "type": "string", "required": true },
    "verifyCommand": { "type": "string", "required": true },
    "smokeCommand": { "type": "string", "required": true },
    "verifyResource": { "type": "string", "default": "unity-editor" }
  },
  "root": {
    "type": "sequence",
    "id": "flow",
    "children": [
      {
        "type": "agent",
        "id": "impl",
        "prompt": "${params.taskPrompt}",
        "summary": "Implement task",
        "timeoutSec": 3600,
        "maxAttempts": 1
      },
      {
        "type": "exec",
        "id": "verify",
        "command": "${params.verifyCommand}",
        "resources": { "write": ["${params.verifyResource}"] },
        "summary": "Verify implementation under exclusive lock",
        "timeoutSec": 1800,
        "maxAttempts": 1
      },
      {
        "type": "agent",
        "id": "review",
        "prompt": "Perform a Fresh-Eyes review of the changes and verification log (${verify.logFile}). Output JSON {approved: boolean, feedback: string} to PC_BT_RESULT_FILE.",
        "summary": "Fresh-Eyes independent review",
        "timeoutSec": 900,
        "maxAttempts": 1
      },
      {
        "type": "exec",
        "id": "smoke",
        "command": "${params.smokeCommand}",
        "summary": "Run regression smoke check",
        "timeoutSec": 600,
        "maxAttempts": 1
      }
    ]
  }
})JSON";

inline const char* const kMacroImplementReviewLand = R"JSON({
  "schemaVersion": 1,
  "name": "implement-review-land",
  "description": "Mode 2 (parallel team): off-lock impl & verify -> Fresh-Eyes review -> short-lock land with off-lock conflict resolution on exit 4 -> post-land verify.",
  "params": {
    "taskPrompt": { "type": "string", "required": true },
    "testCommand": { "type": "string", "required": true },
    "landCommand": { "type": "string", "required": true },
    "postLandCommand": { "type": "string", "required": true }
  },
  "root": {
    "type": "sequence",
    "id": "flow",
    "children": [
      {
        "type": "agent",
        "id": "impl",
        "prompt": "${params.taskPrompt}",
        "summary": "Implement task in isolated workspace",
        "timeoutSec": 3600,
        "maxAttempts": 1
      },
      {
        "type": "exec",
        "id": "verify",
        "command": "${params.testCommand}",
        "summary": "Run off-lock full verification",
        "timeoutSec": 900,
        "maxAttempts": 1
      },
      {
        "type": "agent",
        "id": "review",
        "prompt": "Fresh-Eyes review of changes and test log (${verify.logFile}). Check correctness, regressions, and edge cases.",
        "summary": "Fresh-Eyes independent review",
        "timeoutSec": 900,
        "maxAttempts": 1
      },
      {
        "type": "fallback",
        "id": "land_guard",
        "children": [
          {
            "type": "exec",
            "id": "land",
            "command": "${params.landCommand}",
            "resources": { "write": ["repo:main"] },
            "summary": "Land changes onto main under short lock",
            "timeoutSec": 300,
            "maxAttempts": 1
          },
          {
            "type": "if",
            "id": "on_conflict",
            "cond": { "type": "exitCode", "node": "land", "eq": 4 },
            "then": {
              "type": "sequence",
              "id": "resolve_and_reland",
              "children": [
                {
                  "type": "agent",
                  "id": "resolve_conflict",
                  "prompt": "Rebase conflict occurred during land (exit 4). Rebase onto origin/main off-lock and resolve conflicts. CRITICAL: Preserve the intent of BOTH sides; NEVER overwrite whole files with --ours or --theirs.",
                  "summary": "Resolve rebase conflict off-lock preserving both sides",
                  "timeoutSec": 1800,
                  "maxAttempts": 1
                },
                {
                  "type": "exec",
                  "id": "reverify",
                  "command": "${params.testCommand}",
                  "summary": "Re-verify off-lock after conflict resolution",
                  "timeoutSec": 900,
                  "maxAttempts": 1
                },
                {
                  "type": "exec",
                  "id": "reland",
                  "command": "${params.landCommand}",
                  "resources": { "write": ["repo:main"] },
                  "summary": "Re-land changes onto main under short lock",
                  "timeoutSec": 300,
                  "maxAttempts": 1
                }
              ]
            }
          }
        ]
      },
      {
        "type": "exec",
        "id": "post_land_verify",
        "command": "${params.postLandCommand}",
        "summary": "Post-land full re-verification",
        "timeoutSec": 900,
        "maxAttempts": 1
      }
    ]
  }
})JSON";

inline const char* const kMacroSweepAndReport = R"JSON({
  "schemaVersion": 1,
  "name": "sweep-and-report",
  "description": "Phase 3: Run multi-perspective exploration via forEach with maxItems/concurrency caps and aggregate into a deduplicated report.",
  "params": {
    "prepareCommand": { "type": "string", "required": true },
    "probeCommand": { "type": "string", "required": true },
    "reportPrompt": { "type": "string", "default": "Summarize and deduplicate findings from ${sweep.resultsFile}." },
    "concurrency": { "type": "integer", "default": 2 },
    "maxItems": { "type": "integer", "default": 10 }
  },
  "root": {
    "type": "sequence",
    "id": "flow",
    "children": [
      {
        "type": "exec",
        "id": "prepare",
        "command": "${params.prepareCommand}",
        "outputJsonFile": "sweep-targets.json",
        "summary": "Generate bounded sweep target list",
        "timeoutSec": 120,
        "maxAttempts": 1
      },
      {
        "type": "forEach",
        "id": "sweep",
        "items": "${prepare.output.items}",
        "keyExpr": "${item.id}",
        "concurrency": "${params.concurrency}",
        "maxItems": "${params.maxItems}",
        "onItemFailure": "allowPartial",
        "minSuccessRatio": 0.5,
        "body": {
          "type": "exec",
          "id": "probe",
          "command": "${params.probeCommand}",
          "summary": "Sweep ${item.id}",
          "timeoutSec": 300,
          "maxAttempts": 1
        }
      },
      {
        "type": "agent",
        "id": "report",
        "prompt": "${params.reportPrompt}",
        "summary": "Write deduplicated sweep report",
        "timeoutSec": 600,
        "maxAttempts": 1
      }
    ]
  }
})JSON";

inline const char* const kMacroLiveServiceCheck = R"JSON({
  "schemaVersion": 1,
  "name": "live-service-check",
  "description": "Phase 3: Verify prompt or external API changes across multiple live variations using forEach allowPartial.",
  "params": {
    "casesFile": { "type": "string", "required": true },
    "checkCommand": { "type": "string", "required": true },
    "minSuccessRatio": { "type": "number", "default": 0.8 },
    "concurrency": { "type": "integer", "default": 2 }
  },
  "root": {
    "type": "forEach",
    "id": "live_cases",
    "itemsFile": "${params.casesFile}",
    "keyExpr": "${item.id}",
    "concurrency": "${params.concurrency}",
    "onItemFailure": "allowPartial",
    "minSuccessRatio": "${params.minSuccessRatio}",
    "body": {
      "type": "exec",
      "id": "run_case",
      "command": "${params.checkCommand}",
      "summary": "Live check ${item.id}",
      "timeoutSec": 300,
      "maxAttempts": 1
    }
  }
})JSON";

inline std::vector<std::string> BuiltinMacroTemplateNames() {
    return {"test-fix-retest", "implement-review-verify", "implement-review-land",
            "live-service-check", "sweep-and-report"};
}

inline nlohmann::json BuiltinMacroTemplateDef(const std::string& name) {
    const char* raw = nullptr;
    if (name == "test-fix-retest") raw = kMacroTestFixRetest;
    else if (name == "implement-review-verify") raw = kMacroImplementReviewVerify;
    else if (name == "implement-review-land") raw = kMacroImplementReviewLand;
    else if (name == "live-service-check") raw = kMacroLiveServiceCheck;
    else if (name == "sweep-and-report") raw = kMacroSweepAndReport;
    else return nullptr;
    return nlohmann::json::parse(raw, nullptr, false);
}

inline std::wstring UserConfigBtTemplatesDirWide() {
#ifdef _WIN32
    wchar_t* appData = nullptr;
    size_t len = 0;
    if (_wdupenv_s(&appData, &len, L"APPDATA") == 0 && appData) {
        std::wstring base(appData);
        free(appData);
        return PathJoinWide(PathJoinWide(base, L"hancho"), L"bt-templates");
    }
#else
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) {
        return PathJoinWide(PathJoinWide(Utf8ToWide(xdg), L"hancho"), L"bt-templates");
    }
    const char* home = std::getenv("HOME");
    if (home && *home) {
        return PathJoinWide(PathJoinWide(PathJoinWide(Utf8ToWide(home), L".config"), L"hancho"), L"bt-templates");
    }
#endif
    return L"";
}

inline bool LoadBtMacroTemplate(const std::string& name,
                                const std::wstring& dataDirW,
                                nlohmann::json& outDef,
                                std::string& outErr) {
    outErr.clear();
    if (name.empty()) {
        outErr = "template name must not be empty";
        return false;
    }
    const std::wstring fileName = Utf8ToWide(SanitizeFileNameComponent(name) + ".json");
    std::vector<std::wstring> candidates;
    if (!dataDirW.empty()) {
        candidates.push_back(PathJoinWide(PathJoinWide(dataDirW, L"bt-templates"), fileName));
    }
    const std::wstring userDir = UserConfigBtTemplatesDirWide();
    if (!userDir.empty()) {
        candidates.push_back(PathJoinWide(userDir, fileName));
    }
    for (const auto& p : candidates) {
        if (PathExistsWide(p)) {
            const std::string raw = ReadFileUtf8Wide(p);
            nlohmann::json j = nlohmann::json::parse(raw, nullptr, false);
            if (j.is_discarded() || !j.is_object() || !j.contains("root") || !j["root"].is_object()) {
                outErr = "invalid template file: " + WideToUtf8(p);
                return false;
            }
            outDef = std::move(j);
            return true;
        }
    }
    nlohmann::json builtin = BuiltinMacroTemplateDef(name);
    if (!builtin.is_null()) {
        outDef = std::move(builtin);
        return true;
    }
    outErr = "unknown bt template: " + name;
    return false;
}

inline nlohmann::json BtMacroTemplatesListJson(const std::wstring& dataDirW) {
    nlohmann::json arr = nlohmann::json::array();
    std::set<std::string> seen;
    auto addFromDir = [&](const std::wstring& dir, const std::string& source) {
        if (dir.empty() || !PathExistsWide(dir)) return;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::path(dir), ec)) {
            if (!entry.is_regular_file()) continue;
            if (entry.path().extension() != ".json") continue;
            const std::string raw = ReadFileUtf8Wide(entry.path().wstring());
            nlohmann::json j = nlohmann::json::parse(raw, nullptr, false);
            if (!j.is_object()) continue;
            std::string name = j.value("name", entry.path().stem().string());
            if (!seen.insert(name).second) continue;
            arr.push_back({
                {"name", name},
                {"source", source},
                {"description", j.value("description", std::string())},
                {"params", j.value("params", nlohmann::json::object())}
            });
        }
    };
    if (!dataDirW.empty()) addFromDir(PathJoinWide(dataDirW, L"bt-templates"), "dataDir");
    addFromDir(UserConfigBtTemplatesDirWide(), "userConfig");
    for (const auto& name : BuiltinMacroTemplateNames()) {
        if (!seen.insert(name).second) continue;
        nlohmann::json j = BuiltinMacroTemplateDef(name);
        arr.push_back({
            {"name", name},
            {"source", "builtin"},
            {"description", j.value("description", std::string())},
            {"params", j.value("params", nlohmann::json::object())}
        });
    }
    return nlohmann::json{{"ok", true}, {"templates", std::move(arr)}};
}

inline bool ContainsTemplateNode(const nlohmann::json& node) {
    if (!node.is_object()) return false;
    if (node.value("type", std::string()) == "template") return true;
    for (const char* k : {"children", "handlers"}) {
        if (node.contains(k) && node[k].is_array()) {
            for (const auto& c : node[k]) {
                if (ContainsTemplateNode(c)) return true;
            }
        }
    }
    for (const char* k : {"child", "cond", "then", "else", "until", "otherwise", "do", "body"}) {
        if (node.contains(k) && node[k].is_object() && ContainsTemplateNode(node[k])) return true;
    }
    return false;
}

inline void CollectLocalTemplateIds(const nlohmann::json& node, std::set<std::string>& outIds) {
    if (!node.is_object()) return;
    if (node.contains("id") && node["id"].is_string() && !node["id"].get<std::string>().empty()) {
        outIds.insert(node["id"].get<std::string>());
    }
    for (const char* k : {"children", "handlers"}) {
        if (node.contains(k) && node[k].is_array()) {
            for (const auto& c : node[k]) CollectLocalTemplateIds(c, outIds);
        }
    }
    for (const char* k : {"child", "cond", "then", "else", "until", "otherwise", "do", "body"}) {
        if (node.contains(k) && node[k].is_object()) CollectLocalTemplateIds(node[k], outIds);
    }
}

inline void ReplaceStringAll(std::string& s, const std::string& from, const std::string& to) {
    if (from.empty()) return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

inline bool ExpandSingleTemplateNode(const nlohmann::json& callNode,
                                     const std::string& fallbackNs,
                                     const std::wstring& dataDirW,
                                     nlohmann::json& outNode,
                                     std::string& outErr) {
    const std::string tmplName = callNode.value("template", std::string());
    if (tmplName.empty()) {
        outErr = "template node requires non-empty 'template' name";
        return false;
    }
    nlohmann::json tmplDef;
    if (!LoadBtMacroTemplate(tmplName, dataDirW, tmplDef, outErr)) {
        return false;
    }
    const nlohmann::json tmplRoot = tmplDef.value("root", nlohmann::json());
    if (!tmplRoot.is_object()) {
        outErr = "template '" + tmplName + "' has no 'root' object";
        return false;
    }
    if (ContainsTemplateNode(tmplRoot)) {
        outErr = "nested 'template' inside '" + tmplName + "' is not allowed";
        return false;
    }

    // Resolve parameters
    nlohmann::json resolvedParams = nlohmann::json::object();
    const nlohmann::json withObj = callNode.contains("with") && callNode["with"].is_object()
        ? callNode["with"] : nlohmann::json::object();
    const nlohmann::json paramSchema = tmplDef.contains("params") && tmplDef["params"].is_object()
        ? tmplDef["params"] : nlohmann::json::object();

    for (auto it = paramSchema.begin(); it != paramSchema.end(); ++it) {
        const std::string& pname = it.key();
        const nlohmann::json& pspec = it.value();
        if (withObj.contains(pname)) {
            resolvedParams[pname] = withObj[pname];
        } else if (pspec.is_object() && pspec.contains("default")) {
            resolvedParams[pname] = pspec["default"];
        } else if (pspec.is_object() && pspec.value("required", false)) {
            outErr = "template '" + tmplName + "' missing required parameter '" + pname + "'";
            return false;
        }
    }
    for (auto it = withObj.begin(); it != withObj.end(); ++it) {
        if (!resolvedParams.contains(it.key())) resolvedParams[it.key()] = it.value();
    }

    std::string ns = callNode.value("id", std::string());
    if (ns.empty()) ns = fallbackNs;

    std::set<std::string> localIds;
    CollectLocalTemplateIds(tmplRoot, localIds);

    outNode = tmplRoot;
    std::function<void(nlohmann::json&, bool)> rewrite = [&](nlohmann::json& cur, bool isParentCond) {
        if (cur.is_string()) {
            std::string s = cur.get<std::string>();
            // If the whole string is "${params.<key>}" and the resolved value is non-string (int/number/bool),
            // preserve its JSON type so numeric fields like concurrency / minSuccessRatio stay valid.
            if (s.rfind("${params.", 0) == 0 && s.size() > 10 && s.back() == '}') {
                const std::string pname = s.substr(9, s.size() - 10);
                if (resolvedParams.contains(pname) && !resolvedParams[pname].is_string()) {
                    cur = resolvedParams[pname];
                    return;
                }
            }
            for (auto pit = resolvedParams.begin(); pit != resolvedParams.end(); ++pit) {
                std::string pval = pit.value().is_string() ? pit.value().get<std::string>() : pit.value().dump();
                ReplaceStringAll(s, "${params." + pit.key() + "}", pval);
            }
            for (const auto& lid : localIds) {
                ReplaceStringAll(s, "${" + lid + ".", "${" + ns + "/" + lid + ".");
            }
            cur = s;
            return;
        }
        if (cur.is_array()) {
            for (auto& el : cur) rewrite(el, false);
            return;
        }
        if (!cur.is_object()) return;

        if (cur.contains("id") && cur["id"].is_string() && !cur["id"].get<std::string>().empty()) {
            const std::string oldId = cur["id"].get<std::string>();
            if (localIds.count(oldId)) cur["id"] = ns + "/" + oldId;
        }
        if (cur.contains("blame") && cur["blame"].is_string()) {
            const std::string b = cur["blame"].get<std::string>();
            if (localIds.count(b)) cur["blame"] = ns + "/" + b;
        }
        if (isParentCond) {
            for (const char* refKey : {"node", "source"}) {
                if (cur.contains(refKey) && cur[refKey].is_string()) {
                    const std::string r = cur[refKey].get<std::string>();
                    if (localIds.count(r)) cur[refKey] = ns + "/" + r;
                }
            }
        }
        if (cur.contains("include") && cur["include"].is_object() &&
            cur["include"].contains("logs") && cur["include"]["logs"].is_array()) {
            for (auto& lg : cur["include"]["logs"]) {
                if (lg.is_string() && localIds.count(lg.get<std::string>())) {
                    lg = ns + "/" + lg.get<std::string>();
                }
            }
        }
        for (auto it = cur.begin(); it != cur.end(); ++it) {
            rewrite(it.value(), it.key() == "cond");
        }
    };
    rewrite(outNode, false);

    if (callNode.contains("workspace") && callNode["workspace"].is_object()) {
        outNode["workspace"] = callNode["workspace"];
    }
    return true;
}

inline bool ExpandBtTemplatesInNode(nlohmann::json& node,
                                    const std::string& pathNs,
                                    const std::wstring& dataDirW,
                                    std::string& outErr) {
    if (!node.is_object()) return true;
    if (node.value("type", std::string()) == "template") {
        nlohmann::json expanded;
        if (!ExpandSingleTemplateNode(node, pathNs, dataDirW, expanded, outErr)) {
            return false;
        }
        node = std::move(expanded);
        return true;
    }
    for (const char* k : {"children", "handlers"}) {
        if (node.contains(k) && node[k].is_array()) {
            for (size_t i = 0; i < node[k].size(); ++i) {
                if (!ExpandBtTemplatesInNode(node[k][i], pathNs + "_" + k + "_" + std::to_string(i), dataDirW, outErr)) {
                    return false;
                }
            }
        }
    }
    for (const char* k : {"child", "cond", "then", "else", "until", "otherwise", "do", "body"}) {
        if (node.contains(k) && node[k].is_object()) {
            if (!ExpandBtTemplatesInNode(node[k], pathNs + "_" + k, dataDirW, outErr)) {
                return false;
            }
        }
    }
    return true;
}

inline bool ExpandBtTemplates(const nlohmann::json& btDoc,
                              const std::wstring& dataDirW,
                              nlohmann::json& outExpanded,
                              std::string& outErr) {
    outErr.clear();
    outExpanded = btDoc;
    if (!outExpanded.is_object() || !outExpanded.contains("root") || !outExpanded["root"].is_object()) {
        return true;
    }
    return ExpandBtTemplatesInNode(outExpanded["root"], "tmpl", dataDirW, outErr);
}

} // namespace pc
