#pragma once

#include <string>

namespace pc {

// Short BT states for the two kinds of LLM wait:
// - waitForLLM(SV): waiting for the external supervisor LLM (or its patrol turn).
// - waitForLLM(Auto): Hancho launched an escalation fallback LLM and waits for its answer.
constexpr const char* kBtWaitLlmSupervisor = "waitForLLM(SV)";
constexpr const char* kBtWaitLlmAuto = "waitForLLM(Auto)";

inline bool IsWaitForLlmState(const std::string& s) {
    return s == kBtWaitLlmSupervisor || s == kBtWaitLlmAuto || s == "waitingForLlm";
}

inline bool IsWaitDecisionState(const std::string& s) {
    return s == "waitingForUser" || IsWaitForLlmState(s);
}

} // namespace pc
