#pragma once

#include "nlohmann/json.hpp"

#include <ctime>
#include <string>
#include <unordered_map>
#include <vector>

namespace pc {

struct TriageInputs {
    nlohmann::json jobs;
    nlohmann::json btFailures;
    nlohmann::json btStates;
    nlohmann::json config;
    std::string now;
    // 102-10: direction records (id, kind, btId, taskId, title, closed, supersededBy, triage).
    // May be empty: directions are then inferred from the jobs' directionId.
    nlohmann::json directions;
    // The cards already in the store (may be empty). A direction card whose failureStamp is unchanged
    // keeps the log excerpts it already has instead of reading the logs again.
    nlohmann::json existingCards;
};

// Hash lookups over one job list (ids, depends_on edges). Built once per list so that checks which
// need the other jobs do not rescan the list for every job.
struct TriageJobIndex {
    std::unordered_map<std::string, const nlohmann::json*> byId;                        // first job per id
    std::unordered_map<std::string, std::vector<const nlohmann::json*>> dependents;    // id -> jobs whose depends_on names it
};
// The index keeps pointers into `jobs`: it must not outlive that array.
TriageJobIndex BuildTriageJobIndex(const nlohmann::json& jobs);

nlohmann::json BuildTriageCandidates(const TriageInputs& in);
nlohmann::json BuildProcessTriageCandidates(const nlohmann::json& processes);
// 093-3: card created when a stale routine fails. `diff` is the routine_check payload,
// `failedNodes` an array of node ids that did not succeed.
nlohmann::json BuildRoutineStaleFailureCard(const std::string& name, const std::string& runId,
                                            const nlohmann::json& diff,
                                            const nlohmann::json& failedNodes,
                                            const std::string& now);
std::string TriageCardIdFromKey(const std::string& key);
std::string TriageTimeoutPattern(const nlohmann::json& job);
// Sets *changed to true when the store was modified (nullptr: not reported).
std::vector<std::string> MergeTriageCards(nlohmann::json& store,
                                          nlohmann::json fresh,
                                          const std::string& now,
                                          bool* changed = nullptr);
// Returns true when the store was modified.
bool ApplyTriageKindSettings(nlohmann::json& store, nlohmann::json& fresh,
                             const nlohmann::json& config, const std::string& now);
// Running times on a card (a resource wait's elapsed seconds, a resource holder's running seconds) are
// not stored: the card keeps the start time and these values are computed when the card is read.
bool CardHasLiveElapsed(const nlohmann::json& card);
void ApplyLiveElapsed(nlohmann::json& card, std::time_t now);
bool TriageNeedsLlm(const nlohmann::json& card,
                    const std::string& mode,
                    const std::string& llmMode);
std::string TriageAutoChoice(const nlohmann::json& store,
                             const nlohmann::json& card,
                             const std::string& mode,
                             std::string& outBy,
                             std::string& outWhyNot);
std::string BuildTriageAdvicePacket(const nlohmann::json& card,
                                    const std::string& language);
const char* TriageAdviceOutputSchema();
bool ParseTriageAdvice(const std::string& resultJson,
                       const nlohmann::json& card,
                       nlohmann::json& outAdvice,
                       std::string& err);

// Instructions for a non-interactive supervisor worker that handles the given pending cards and
// records each decision with `<cli> triage decide`. cli is the full hancho-cli invocation including
// --data-dir, so the worker talks to the same core.
// Follows a handled card to the end of its lifecycle, including the branches it leads to.
// jobs is the full taskqueue list ("jobs" array), btStates maps BT id -> tree state.
// Returns {"state": "rerunning" | "succeeded" | "failed_again" | "cancelled" | "not_rerun" | "gone",
//          "detail", "nextKey" (failed again: the key of the card that follows),
//          "branch": {"total", "succeeded", "running", "failed", "blocked", "cancelled",
//                     "jobs": [{"id","state","key"}], "done"},   (jobs that depend on this one)
//          "bt": {"id", "state"},                              (the tree the job or node belongs to)
//          "direction": {"id", "kind", "state"},               (the direction a direction_failure card tracks)
//          "complete": true when the job / direction and every branch reached a final state}
// or null when there is nothing to follow (still pending and untouched, ignored, no target).
// btFailures is the escalation list from TriageInputs: a BT card whose escalation fails again under a new run
// is failed_again, with nextKey naming the card for that run.
nlohmann::json TriageOutcome(const nlohmann::json& card, const nlohmann::json& jobs,
                             const nlohmann::json& btStates, const nlohmann::json& btFailures = nlohmann::json());
// Same result, for callers that check many cards against one job list (build the index once).
nlohmann::json TriageOutcome(const nlohmann::json& card, const TriageJobIndex& index,
                             const nlohmann::json& btStates, const nlohmann::json& btFailures = nlohmann::json());

// interactive = true builds the prompt a person pastes into a conversation (the Claude desktop app):
// no result file, no "exit when done", and it may ask the person before acting.
std::string BuildTriageHandoffInstructions(const nlohmann::json& cards,
                                           const std::string& cli,
                                           const std::string& language,
                                           bool interactive = false);

} // namespace pc
