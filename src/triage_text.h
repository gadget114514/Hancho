#pragma once

#include "nlohmann/json.hpp"

#include <string>
#include <vector>

namespace pc {

// Translate fixed triage vocabulary. Unknown values are returned unchanged.
std::string TriageLabel(const std::string& language, const std::string& type,
                        const std::string& value, const std::string& fallback = "");

// Human text for a job's wait reason (JobShownHoldReason in the task queue: "queue paused: <name>",
// "queue <name> is full ...", "engine <e> is at its concurrency limit", "resource <r> is held by
// running job <j>", "waits for <id>", "retry scheduled", ...). The machine value stays English in
// the JSON; this maps the known forms to ja / en / es. Unknown text is returned unchanged.
std::string TriageWaitReasonText(const std::string& language, const std::string& reason);

// Format one structured info item. Evidence/output are split into rows so UIs can
// keep each log line independently readable. Legacy string items are unchanged.
std::vector<std::string> TriageFormatInfoRows(const std::string& language,
                                              const nlohmann::json& item);
std::string TriageFormatInfo(const std::string& language, const nlohmann::json& item);

std::string TriageFormatDuration(const std::string& language, long long seconds);
std::string TriageFormatRationale(const std::string& language, const std::string& key,
                                  const nlohmann::json& params,
                                  const std::string& fallback = "");

std::string TriageCandidateLabel(const std::string& language, const std::string& id,
                                 const std::string& fallback = "");
std::string TriageCandidateEffect(const std::string& language, const std::string& id,
                                  const std::string& fallback = "");

struct TriageActionGuide {
    std::string bucket;        // "action_required" | "in_progress" | "auto_unreviewed" | "done"
    std::string statusBadge;   // 3言語の短い状態名
    std::string whatHappened;  // 何が起きたか（1行）
    std::string nextAction;    // 今あなたがすること（1〜2行）
};

// Deterministic "what happened / what to do now" guide shared by the GUI banner,
// the CLI `triage show` header and the 4 status tabs.
TriageActionGuide BuildTriageActionGuide(const std::string& language, const nlohmann::json& card);

} // namespace pc
