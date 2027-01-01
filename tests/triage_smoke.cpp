#include "../src/triage.h"
#include "../src/triage_text.h"
#include "../src/triage_manager.h"
#include "../src/bt_manager.h"
#include "../src/process_manager.h"
#include "../src/taskqueue.h"
#include "../src/common.h"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iterator>
#include <string>

using namespace pc;
using json = nlohmann::json;

static int g_failures = 0;

static void Check(bool condition, const char* label) {
    std::printf("%s %s\n", condition ? "[PASS]" : "[FAIL]", label);
    std::fflush(stdout);
    if (!condition) ++g_failures;
}

static json TimeoutJob(int sinceSec, int attempts = 1) {
    json history = json::array();
    for (int i = 1; i <= attempts; ++i) {
        history.push_back({{"n", i}, {"reason", "timed_out"},
                           {"start", "2026-01-01 10:00:00"}, {"end", "2026-01-01 10:01:00"},
                           {"failure", {{"class", "timeout"}, {"confidence", "high"},
                                        {"summary", "Timed out"},
                                        {"lastActivity", {{"activity", "output"},
                                                           {"target", "worker"},
                                                           {"sinceSec", sinceSec}}}}}});
    }
    const json failure = {{"class", "timeout"}, {"confidence", "high"},
                          {"summary", "Timed out"}, {"suggestedAction", "retry"},
                          {"lastActivity", {{"activity", "output"}, {"target", "worker"},
                                             {"sinceSec", sinceSec}}}};
    return {{"id", "job-timeout"}, {"name", "Build"}, {"summary", "Build project"},
            {"taskqueue", "main"}, {"state", "failed"}, {"timeout_sec", 60},
            {"estimate_sec", 45}, {"max_attempts", 3}, {"attempts", history},
            {"failure", failure}, {"idle", {{"output_sec", 3}, {"cpu_sec", 2}}},
            {"success", json::object()}, {"resources", {{"write", json::array({"out"})},
                                                          {"read", json::array({"src"})}}},
            {"cwd", "C:/work"}, {"host", ""}};
}

static json FindCard(const json& cards, const std::string& key) {
    for (const auto& card : cards)
        if (card.value("key", std::string()) == key) return card;
    return json::object();
}

static json FindInfoItem(const json& card, const char* section, const char* key) {
    const json info = card.value("info", json::object());
    const json items = info.value(section, json::array());
    for (const auto& item : items)
        if (item.is_object() && item.value("k", std::string()) == key) return item;
    return json::object();
}

// Removes a temporary test directory and everything in it (one level of subdirectories is enough here).
static void RemoveDirectoryTreeForTest(const std::wstring& dir) {
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            const std::wstring full = dir + L"\\" + name;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                RemoveDirectoryTreeForTest(full);
            } else {
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

// Reference for CollectTriageSnapshot's btFailures: the state-document walk the snapshot replaced.
// Reads only the state document (no BtNode access), so a difference shows up as a test failure.
static void OldPathEscalations(const json& treeDoc, json& failures) {
    json meta = treeDoc;
    meta.erase("root");
    const std::string btId = meta.value("id", std::string());
    std::function<void(const json&)> walk = [&](const json& node) {
        if (!node.is_object()) return;
        const json status = node.value("status", json::object());
        if (node.value("type", std::string()) == "escalate" && status.value("state", std::string()) == "failed") {
            const std::string nodeId = node.value("id", std::string());
            if (!nodeId.empty()) {
                json jobs = json::array();
                for (const char* source : {"jobs", "jobIds"}) {
                    for (const json* holder : {&node, &status}) {
                        auto it = holder->find(source);
                        if (it == holder->end() || !it->is_array()) continue;
                        for (const auto& v : *it) {
                            if (v.is_string()) jobs.push_back(v);
                            else if (v.is_object() && v.contains("id")) jobs.push_back(v["id"]);
                        }
                    }
                }
                json item = {{"btId", btId}, {"nodeId", nodeId},
                             {"detail", status.value("detail", std::string("escalation failed"))},
                             {"treeName", meta.value("name", std::string())},
                             {"treeIntent", meta.value("intent", std::string())},
                             {"treeState", meta.value("state", std::string())},
                             {"queue", meta.value("queue", std::string())},
                             {"question", node.value("question", std::string())},
                             {"options", node.value("options", node.value("choices", json::array()))},
                             {"guidance", node.value("guidance", std::string())}, {"jobs", jobs}};
                const int timeout = node.value("timeout_sec", node.value("timeoutSec", 0));
                if (timeout > 0) item["timeoutSec"] = timeout;
                const std::string startedAt = status.value("startedAt", std::string());
                if (!startedAt.empty()) item["startedAt"] = startedAt;
                failures.push_back(std::move(item));
            }
        }
        auto children = node.find("children");
        if (children != node.end() && children->is_array())
            for (const auto& child : *children) walk(child);
        for (const char* slot : {"child", "cond", "then", "else", "until"}) {
            auto it = node.find(slot);
            if (it != node.end() && it->is_object()) walk(*it);
        }
    };
    walk(treeDoc.value("root", json::object()));
}

static bool StructuredInfo(const json& card) {
    const json info = card.value("info", json::object());
    for (const char* section : {"cause", "background", "environment", "conditions", "reason"}) {
        const json items = info.value(section, json::array());
        if (!items.is_array()) return false;
        for (const auto& item : items)
            if (!item.is_object() || !item.contains("k") || !item.contains("v") ||
                !item.contains("text") || !item["text"].is_string()) return false;
    }
    return true;
}

int main() {
    SetConsoleOutputCP(CP_UTF8);
    const std::string now = "2026-11-14 12:00:00";

    // 1. Progressing timeout recommends a longer timeout and exposes the expected actions.
    {
        TriageInputs in;
        in.jobs = json::array({TimeoutJob(3)});
        in.now = now;
        const json cards = BuildTriageCandidates(in);
        const json card = FindCard(cards, "job:job-timeout#1");
        bool hasExpected = true;
        bool hasInvestigate = false;
        for (const char* expected : {"retry", "retry_raise_timeout", "cancel", "ignore"}) {
            bool found = false;
            for (const auto& candidate : card.value("candidates", json::array()))
                found = found || candidate.value("id", std::string()) == expected;
            hasExpected = hasExpected && found;
        }
        for (const auto& candidate : card.value("candidates", json::array()))
            hasInvestigate = hasInvestigate || candidate.value("id", std::string()) == "investigate";
        hasExpected = hasExpected && !hasInvestigate;
        const json failureClass = FindInfoItem(card, "cause", "failureClass");
        Check(TriageTimeoutPattern(TimeoutJob(3)) == "progressing" &&
              card.value("recommendation", json::object()).value("candidateId", std::string()) == "retry_raise_timeout" &&
              card.value("recommendation", json::object()).value("confidence", std::string()) == "high" &&
              card["recommendation"].value("rationaleKey", std::string()) == "timeoutProgressing" &&
              failureClass.value("v", json::object()).value("class", std::string()) == "timeout" &&
              failureClass.contains("text") && hasExpected,
              "progressing timeout recommendation and structured information");
    }

    // Structured job details include command, bounded log context, overlapping attempts, and attempt history.
    {
        wchar_t tempDir[MAX_PATH] = {};
        wchar_t logPath[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tempDir);
        GetTempFileNameW(tempDir, L"tri", 0, logPath);
        FILE* log = nullptr;
        _wfopen_s(&log, logPath, L"wb");
        if (log) {
            for (int i = 1; i <= 10; ++i) std::fprintf(log, "line %d\n", i);
            std::fclose(log);
        }
        json job = TimeoutJob(3);
        job["command"] = "build.exe --release";
        job["idle"] = {{"output_sec", 0}, {"cpu_sec", 0}};
        job["success"] = {{"output_regex", ""}, {"files_newer", json::array()}, {"test_report", ""}};
        job["failure"]["evidence"] = json::array({{{"log", WideToUtf8(logPath)}, {"line", 5}}});
        job["attempts"].back()["log_file"] = WideToUtf8(logPath);
        json other = TimeoutJob(3);
        other["id"] = "job-overlap";
        other["attempts"].back()["start"] = "2026-01-01 10:00:30";
        other["attempts"].back()["end"] = "2026-01-01 10:00:45";
        TriageInputs in;
        in.jobs = json::array({job, other});
        in.now = now;
        const json card = BuildTriageCandidates(in).front();
        const json evidence = FindInfoItem(card, "cause", "evidence");
        const json concurrency = FindInfoItem(card, "environment", "concurrencyAtFailure");
        const json history = FindInfoItem(card, "background", "attemptHistory");
        const bool evidenceOk = evidence.value("v", json::object()).value("line", 0) == 5 &&
            evidence.value("v", json::object()).value("lines", json::array()).size() == 7 &&
            evidence.value("v", json::object()).value("lines", json::array())[3] == "line 5";
        const bool unsetOmitted = FindInfoItem(card, "conditions", "successOutputRegex").empty() &&
            FindInfoItem(card, "conditions", "successFilesNewer").empty() &&
            FindInfoItem(card, "conditions", "idle").empty();
        Check(card["info"]["background"].is_array() &&
              FindInfoItem(card, "background", "command").value("v", json()) == "build.exe --release" &&
              evidenceOk && concurrency.value("v", json::object()).value("count", 0) == 1 &&
              concurrency.value("v", json::object()).value("ids", json::array())[0] == "job-overlap" &&
              history.value("v", json::array()).size() == 1 &&
              history.value("v", json::array())[0].value("class", std::string()) == "timeout" &&
              unsetOmitted, "command, evidence context, omitted defaults, concurrency and attempt history");
        DeleteFileW(logPath);
    }

    // Older cards stored plain info strings and remain eligible for uncertain LLM advice.
    {
        const json legacy = {{"kind", "job_failure"},
            {"recommendation", {{"confidence", "medium"}}},
            {"flags", {{"timeoutPattern", "repeated"}}},
            {"info", {{"cause", json::array({"failure class: timeout (high confidence)"})},
                      {"background", json::array({"previous attempt classes: timeout"})},
                      {"reason", json::array({"attempt reason: timed_out"})}}}};
        Check(TriageNeedsLlm(legacy, "semi", "uncertain"), "legacy string-only card still triggers LLM advice");
    }

    // 2. A timeout with no recent activity has no recommendation and points to the log.
    {
        TriageInputs in;
        in.jobs = json::array({TimeoutJob(50)});
        in.now = now;
        const json card = BuildTriageCandidates(in).front();
        Check(TriageTimeoutPattern(TimeoutJob(50)) == "stalled" &&
              card["recommendation"]["candidateId"] == "" &&
              card["recommendation"]["confidence"] == "low" &&
              card["recommendation"]["rationale"] ==
                  "Open the log and inspect the failure before choosing retry or fix.",
              "stalled timeout has no recommendation and asks to inspect the log");
    }

    // 2.5 startup_hang recommendation is not investigate (090-1)
    {
        TriageInputs in;
        json job = TimeoutJob(50);
        job["failure"]["class"] = "startup_hang";
        job["failure"]["suggestedAction"] = "retry_with_change";
        job["failure"]["likelyCauses"] = json::array({
            {{"id", "no_model"}, {"why", "opencode was launched without --model"}}
        });
        job["failure"]["nextSteps"] = json::array({
            {{"action", "retry"}}
        });
        in.jobs = json::array({job});
        in.now = now;
        const json card = BuildTriageCandidates(in).front();
        Check(card["recommendation"]["candidateId"] != "investigate",
              "startup_hang recommendation is not investigate");
        Check(card["recommendation"]["candidateId"] == "retry",
              "startup_hang with retry in nextSteps recommends retry");
        Check(card["recommendation"]["rationale"].get<std::string>().find("no_model") != std::string::npos,
              "startup_hang rationale includes no_model");
    }

    // 2.6 091-7: a permission denial recommends fixing the spec, not a blind retry. A job held
    // in waitingForPermit is not a failure (design 8.8): it is notified on the permits page and
    // auto-resumed on approval, so triage must not create a failure card for it.
    {
        json job = TimeoutJob(50);
        job["failure"]["class"] = "permission_denied";
        job["failure"]["confidence"] = "high";
        job["failure"]["suggestedAction"] = "fix_spec";
        job["failure"]["nextSteps"] = json::array({
            {{"action", "fix_spec"}},
            {{"action", "permit_request"}, {"change", {{"kind", "read_path"}, {"target", "C:/outside"}}}}
        });
        TriageInputs in;
        in.jobs = json::array({job});
        in.now = now;
        const json cards = BuildTriageCandidates(in);
        if (cards.empty()) {
            Check(false, "permission_denied produces a triage card");
        } else {
            const json& card = cards.front();
            Check(card["recommendation"]["candidateId"] == "fix_spec",
                  "permission_denied recommends fix_spec");
            Check(card["recommendation"]["rationaleKey"] == "permissionDenied",
                  "permission_denied has its own rationale key");
            Check(card["recommendation"]["rationale"].get<std::string>().find("permit request") !=
                      std::string::npos,
                  "permission_denied rationale mentions the permit request");
        }

        json held = job;
        held["state"] = "waitingForPermit";
        TriageInputs heldIn;
        heldIn.jobs = json::array({held});
        heldIn.now = now;
        Check(BuildTriageCandidates(heldIn).empty(),
              "waitingForPermit job produces no triage card (held, not failed)");
    }

    // 3. Consecutive timeout attempts are treated as a repeated pattern.
    {
        TriageInputs in;
        in.jobs = json::array({TimeoutJob(50, 2)});
        in.now = now;
        const json card = BuildTriageCandidates(in).front();
        Check(TriageTimeoutPattern(TimeoutJob(50, 2)) == "repeated" &&
              card["recommendation"]["candidateId"] == "" &&
              card["recommendation"]["confidence"] == "low",
              "repeated timeout has no recommendation");
    }

    // 4. Human-required auth failures are never auto-executed.
    {
        json job = TimeoutJob(3);
        job["failure"] = {{"class", "auth_error"}, {"confidence", "high"},
                           {"suggestedAction", "human"}, {"summary", "Authentication required"}};
        TriageInputs in;
        in.jobs = json::array({job});
        in.now = now;
        const json card = BuildTriageCandidates(in).front();
        bool noChoice = true;
        for (const std::string mode : {"manual", "semi", "auto"}) {
            std::string by, why;
            noChoice = noChoice && TriageAutoChoice(json::object(), card, mode, by, why).empty();
        }
        Check(card["flags"]["needsHuman"] == true && noChoice,
              "auth error requires a human in every mode");
    }

    // 5. Internal, virtual, and BT-absorbed failed rows are excluded.
    {
        json internal = TimeoutJob(3); internal["id"] = "internal"; internal["taskqueue"] = "_triage";
        json planned = TimeoutJob(3); planned["id"] = "planned"; planned["virtual"] = true;
        json absorbed = TimeoutJob(3); absorbed["id"] = "absorbed";
        absorbed["bt"] = {{"id", "tree"}, {"node", "job-node"}};
        TriageInputs in;
        in.jobs = json::array({internal, planned, absorbed});
        in.btStates = {{"tree", "running"}};
        in.now = now;
        Check(BuildTriageCandidates(in).empty(), "excluded job rows produce no cards");
    }

    // 6. Merge adds pending cards, resolves vanished pending cards, and preserves acted cards.
    {
        TriageInputs in;
        in.jobs = json::array({TimeoutJob(3)});
        in.now = now;
        const json fresh = BuildTriageCandidates(in);
        json store = {{"schema", "hancho.triage/1"}, {"cards", json::array()},
                      {"autoRetries", json::array()}};
        const auto added = MergeTriageCards(store, fresh, now);
        const bool initiallyPending = added.size() == 1 && store["cards"][0]["state"] == "pending";
        // The LLM summary is lifted into the card's information table as the top section.
        store["cards"][0]["adviceState"] = "done";
        store["cards"][0]["advice"] = {{"summary", "Build timed out while compiling; retry with more time."},
                                       {"candidateId", "retry_raise_timeout"}, {"confidence", "high"}};
        MergeTriageCards(store, fresh, "2026-11-14 12:00:30");
        const bool summaryLifted = store["cards"][0]["info"].contains("summary") &&
            store["cards"][0]["info"]["summary"].size() == 1;
        MergeTriageCards(store, json::array(), "2026-11-14 12:01:00");
        const bool resolved = store["cards"][0]["state"] == "resolved";
        json acted = fresh.front();
        acted["key"] = "job:acted#1";
        acted["id"] = TriageCardIdFromKey("job:acted#1");
        acted["state"] = "acted";
        store["cards"].push_back(acted);
        MergeTriageCards(store, json::array(), "2026-11-14 12:02:00");
        Check(initiallyPending && summaryLifted && resolved && store["cards"].back()["state"] == "acted",
              "merge pending, LLM summary, natural resolution, and acted preservation");
    }

    // Per-kind settings suppress new cards, resolve pending cards with a reason, and preserve decisions.
    {
        json waiting = { {"id", "waiting"}, {"state", "waiting"}, {"taskqueue", "main"},
                         {"name", "Waiting"}, {"resource_wait", "holder: @lock"} };
        TriageInputs in;
        in.jobs = json::array({TimeoutJob(3), waiting});
        in.now = now;
        json fresh = BuildTriageCandidates(in);
        const json jobCard = FindCard(fresh, "job:job-timeout#1");
        json acted = jobCard;
        acted["id"] = "acted-card";
        acted["key"] = "job:acted#1";
        acted["state"] = "acted";
        json store = {{"cards", json::array({jobCard, acted})}};
        ApplyTriageKindSettings(store, fresh, {{"triage_kinds", {{"job_failure", false}}}}, now);
        const bool disabledResolved = store["cards"][0].value("state", std::string()) == "resolved" &&
            store["cards"][0].value("resolvedReason", std::string()) == "kind_disabled";
        const bool actedPreserved = store["cards"][1].value("state", std::string()) == "acted";
        const bool freshDropped = fresh.empty(); // resource_wait defaults off; job_failure is explicitly off.
        fresh = BuildTriageCandidates(in);
        ApplyTriageKindSettings(store, fresh,
            {{"triage_kinds", {{"job_failure", true}, {"resource_wait", true}}}}, now);
        MergeTriageCards(store, fresh, now);
        Check(disabledResolved && actedPreserved && freshDropped &&
              store["cards"][0].value("state", std::string()) == "pending",
              "triage kind settings suppress, resolve, preserve, and re-enable cards");
    }

    // 7. Semi mode uses a high safe Hancho recommendation; manual and repeat retry guards block.
    {
        TriageInputs in;
        in.jobs = json::array({TimeoutJob(3)});
        in.now = now;
        const json card = BuildTriageCandidates(in).front();
        std::string by, why;
        const std::string semi = TriageAutoChoice(json::object(), card, "semi", by, why);
        const bool semiOk = semi == "retry_raise_timeout" && by == "hancho-auto";
        const bool manualBlocked = TriageAutoChoice(json::object(), card, "manual", by, why).empty();
        json store = {{"autoRetries", json::array({"job-timeout|timeout"})}};
        const bool retryBlocked = TriageAutoChoice(store, card, "semi", by, why).empty();
        Check(semiOk && manualBlocked && retryBlocked, "auto-choice mode, safety, and one-retry guards");
    }

    // 8. LLM advice must name a candidate on this card.
    {
        TriageInputs in;
        in.jobs = json::array({TimeoutJob(3)});
        in.now = now;
        const json card = BuildTriageCandidates(in).front();
        json advice;
        std::string err;
        const bool unknownRejected = !ParseTriageAdvice(
            R"({"candidateId":"not-real","confidence":"high","rationale":"No."})", card, advice, err);
        const bool validAccepted = ParseTriageAdvice(
            R"({"summary":"The build timed out while compiling; retry with a longer timeout.","candidateId":"retry_raise_timeout","confidence":"medium","rationale":"The task was progressing.","caution":"Check the timeout cap."})",
            card, advice, err) && advice.value("candidateId", std::string()) == "retry_raise_timeout" &&
            advice.value("summary", std::string()).find("timed out") != std::string::npos;
        Check(unknownRejected && validAccepted, "LLM advice candidate validation");
    }

    // 9. Timing and resource cards use stable keys and the expected kinds.
    {
        json timing = {{"id", "timed-job"}, {"state", "succeeded"}, {"taskqueue", "main"},
                       {"name", "Build"}, {"summary", "Compile"}, {"timing_feedback", {
                           {"accuracy", "diverged_over"}, {"duration_sec", 120},
                           {"estimate_sec", 40}, {"ratio", 3.0}, {"advice", "Increase estimate."}}}};
        json waiting = {{"id", "waiting-job"}, {"state", "waiting"}, {"taskqueue", "main"},
                        {"name", "Test"}, {"resource_wait", "holder: @compiler"}};
        TriageInputs in;
        in.jobs = json::array({timing, waiting});
        in.btFailures = json::array({{{"btId", "tree-1"}, {"nodeId", "ask"},
            {"detail", "answer timed out"}, {"treeName", "Review"}, {"treeState", "failed"},
            {"queue", "main"}, {"question", "Proceed?"}, {"options", json::array({"yes", "no"})},
            {"jobs", json::array({"related-job"})}, {"timeoutSec", 90}}});
        in.now = now;
        const json cards = BuildTriageCandidates(in);
        const json timingCard = FindCard(cards, "timing:timed-job");
        const json resourceCard = FindCard(cards, "res:waiting-job=holder: @compiler");
        const json escalationCard = FindCard(cards, "esc:tree-1/ask");
        bool hasShowHolder = false;
        for (const auto& c : resourceCard.value("candidates", json::array()))
            hasShowHolder = hasShowHolder || c.value("id", std::string()) == "show_holder";
        Check(!timingCard.empty() && timingCard["kind"] == "timing_divergence" &&
              !resourceCard.empty() && resourceCard["kind"] == "resource_wait" &&
              !escalationCard.empty() && escalationCard["kind"] == "bt_escalation_failure" &&
              StructuredInfo(timingCard) && StructuredInfo(resourceCard) && StructuredInfo(escalationCard) &&
              FindInfoItem(escalationCard, "background", "question").value("v", json()) == "Proceed?" &&
              FindInfoItem(escalationCard, "background", "relatedJobs").value("v", json::array()).size() == 1 &&
              !hasShowHolder,
              "timing, resource and BT cards use structured information and resource_wait has no show_holder");
    }

    // 10. Plain process failures become cards, while task-linked and triage LLM processes are excluded.
    {
        const json processes = json::array({
            {{"id", 9}, {"name", "worker"}, {"command", "worker.exe --run"}, {"cwd", "C:/work"},
             {"mode", "pipe"}, {"state", "timed_out"}, {"exit_code", 1460}, {"start_time", "2026-11-14 11:00:00"},
             {"elapsed_ms", 30000}, {"timeout_sec", 30}, {"idle_timeout_sec", 0}, {"job_key", ""},
             {"job_id", 0}, {"attempt", 0}},
            {{"id", 10}, {"name", "task-attempt"}, {"state", "failed"}, {"start_time", "2026-11-14 11:00:00"},
             {"job_key", "job-a"}},
            {{"id", 11}, {"name", "triage-llm-card"}, {"state", "failed"}, {"start_time", "2026-11-14 11:00:00"}},
            // Stopped by a person: not a card.
            {{"id", 12}, {"name", "supervisor"}, {"state", "killed"}, {"start_time", "2026-11-14 11:00:00"}}
        });
        const json cards = BuildProcessTriageCandidates(processes);
        Check(cards.size() == 1 && cards[0]["kind"] == "process_failure" &&
              cards[0]["key"] == "proc:9@2026-11-14 11:00:00" &&
              cards[0]["candidates"][0]["id"] == "restart" &&
              cards[0]["candidates"][0]["safe"] == false,
              "process failure card and exclusions");
        bool hasProcessInvestigate = false;
        for (const auto& candidate : cards[0].value("candidates", json::array()))
            hasProcessInvestigate = hasProcessInvestigate || candidate.value("id", std::string()) == "investigate";
        Check(StructuredInfo(cards[0]) &&
              FindInfoItem(cards[0], "background", "command").value("v", json()) == "worker.exe --run" &&
              !hasProcessInvestigate,
              "process card uses keyed information and has no read-only investigate candidate");
    }

    // 11. Batch supervisor hand-off: the instructions name the card and the exact decide command, and a
    //     refresh with changed information keeps the "with supervisor" mark on the pending card.
    {
        TriageInputs in;
        in.jobs = json::array({TimeoutJob(3)});
        in.now = now;
        const json fresh = BuildTriageCandidates(in);
        const std::string cli = "\"C:/h/hancho-cli.exe\" --data-dir \"C:/d\"";
        const std::string text = BuildTriageHandoffInstructions(fresh, cli, "ja");
        const std::string cardId = fresh[0]["id"].get<std::string>();
        const bool instructionsOk = text.find(cli + " triage decide <id> <candidateId>") != std::string::npos &&
                                    text.find(cardId) != std::string::npos &&
                                    text.find("non-interactively") != std::string::npos;
        json store = {{"schema", "hancho.triage/1"}, {"cards", json::array()}, {"autoRetries", json::array()}};
        MergeTriageCards(store, fresh, now);
        store["cards"][0]["handoff"] = {{"jobId", "supervisor-triage-1"}, {"state", "running"}};
        json changed = fresh;
        changed[0]["info"]["cause"].push_back("extra line");
        MergeTriageCards(store, changed, "2026-11-14 12:05:00");
        Check(instructionsOk && store["cards"][0]["state"] == "pending" &&
              store["cards"][0]["handoff"]["state"] == "running",
              "supervisor hand-off instructions and mark survive refresh");
    }

    // 12. Lifecycle outcomes distinguish a retry success, another failure, and an acted card with no retry.
    {
        const json original = TimeoutJob(3);
        TriageInputs in;
        in.jobs = json::array({original});
        in.now = now;
        json card = BuildTriageCandidates(in).front();
        card["state"] = "acted";
        json retried = original;
        retried["attempts"].push_back({{"n", 2}, {"reason", "completed"}});
        retried["state"] = "succeeded";
        const json success = TriageOutcome(card, json::array({retried}), json::object());

        json failedAgain = original;
        failedAgain["attempts"].push_back({{"n", 2}, {"reason", "failed"}});
        failedAgain["state"] = "failed";
        const json again = TriageOutcome(card, json::array({failedAgain}), json::object());
        const json notRerun = TriageOutcome(card, json::array({original}), json::object());
        Check(success.value("state", std::string()) == "succeeded" && success.value("complete", false) &&
              again.value("state", std::string()) == "failed_again" && again.value("nextKey", std::string()) == "job:job-timeout#2" &&
              notRerun.value("state", std::string()) == "not_rerun",
              "retry success, failed-again link, and not-rerun outcomes");
    }

    // 13. Branch activity prevents completion and failed branch jobs expose their own card key.
    {
        const json original = TimeoutJob(3);
        TriageInputs in;
        in.jobs = json::array({original});
        in.now = now;
        json card = BuildTriageCandidates(in).front();
        card["state"] = "acted";
        json retried = original;
        retried["attempts"].push_back({{"n", 2}, {"reason", "completed"}});
        retried["state"] = "succeeded";
        json blocked = {{"id", "dependent"}, {"state", "blocked"}, {"depends_on", json::array({"job-timeout"})}};
        const json pendingBranch = TriageOutcome(card, json::array({retried, blocked}), json::object());
        json failed = blocked;
        failed["state"] = "failed";
        failed["attempts"] = json::array({{{"n", 1}}});
        const json failedBranch = TriageOutcome(card, json::array({retried, failed}), json::object());
        const auto& branchJobs = failedBranch["branch"]["jobs"];
        Check(pendingBranch.value("state", std::string()) == "succeeded" && !pendingBranch.value("complete", true) &&
              branchJobs.size() == 1 && branchJobs[0].value("key", std::string()) == "job:dependent#1",
              "blocked branch delays completion and failed dependents carry a key");
    }

    // 14. BT escalation outcomes follow the tree, while a manual card remains untracked until a run starts.
    {
        json btCard = {{"id", "bt-card"}, {"key", "esc:tree/node"}, {"kind", "bt_escalation_failure"},
                       {"state", "acted"}, {"target", {{"btId", "tree"}, {"nodeId", "node"}}}};
        const json running = TriageOutcome(btCard, json::array(), json{{"tree", "running"}});
        const json succeeded = TriageOutcome(btCard, json::array(), json{{"tree", "succeeded"}});
        TriageInputs in;
        in.jobs = json::array({TimeoutJob(3)});
        in.now = now;
        json manualCard = BuildTriageCandidates(in).front();
        manualCard["manual"] = {{"state", "working"}};
        const json manualOutcome = TriageOutcome(manualCard, in.jobs, json::object());
        Check(running.value("state", std::string()) == "rerunning" &&
              succeeded.value("state", std::string()) == "succeeded" &&
              manualCard["state"] == "pending" && manualOutcome.is_null(),
              "BT state tracking and untouched manual outcome");
    }

    // 15. The 200-card cap evicts the oldest closed cards but never drops open cards.
    {
        json cards = json::array();
        for (int i = 0; i < 201; ++i) {
            const std::string key = "job:retained-" + std::to_string(i) + "#1";
            cards.push_back({{"id", TriageCardIdFromKey(key)}, {"key", key}, {"kind", "job_failure"},
                             {"state", "pending"}, {"lifecycle", "pending"},
                             {"createdAt", "2026-11-14 10:" + std::to_string(i / 60) + ":" + std::to_string(i % 60)}});
        }
        json store = {{"schema", "hancho.triage/1"}, {"cards", cards}, {"autoRetries", json::array()}};
        MergeTriageCards(store, cards, now);
        const bool openCardsRetained = store["cards"].size() == 201;

        json closed = store["cards"];
        closed.push_back({{"id", "closed-oldest"}, {"key", "job:closed#1"}, {"kind", "job_failure"},
                          {"state", "acted"}, {"lifecycle", "done"},
                          {"createdAt", "2026-11-13 00:00:00"}});
        store["cards"] = closed;
        MergeTriageCards(store, closed, now);
        bool keptEveryOpen = store["cards"].size() == 201;
        bool keptClosed = false;
        for (const auto& card : store["cards"])
            keptClosed = keptClosed || card.value("id", std::string()) == "closed-oldest";
        Check(openCardsRetained && keptEveryOpen && !keptClosed,
              "trim evicts oldest closed cards and retains open cards");
    }

        // 15b. A closed job is a finished job, a running tree keeps the card open, and a failed
    // dependent without a card of its own does not count as a branch Hancho must wait for.
    {
        const json original = TimeoutJob(3);
        TriageInputs in;
        in.jobs = json::array({original});
        in.now = now;
        json card = BuildTriageCandidates(in).front();
        card["state"] = "acted";
        json closedJob = original;
        closedJob["state"] = "closed";
        const json closed = TriageOutcome(card, json::array({closedJob}), json::object());
        json succeeded = original;
        succeeded["attempts"].push_back({{"n", 2}, {"reason", "completed"}});
        succeeded["state"] = "succeeded";
        json inTree = succeeded;
        inTree["bt"] = {{"id", "tree"}, {"node", "node"}};
        const json treeRunning = TriageOutcome(card, json::array({inTree}), json{{"tree", "running"}});
        const json treeDone = TriageOutcome(card, json::array({inTree}), json{{"tree", "succeeded"}});
        json closedDependent = {{"id", "dependent"}, {"state", "closed"}, {"depends_on", json::array({"job-timeout"})}};
        const json closedBranch = TriageOutcome(card, json::array({succeeded, closedDependent}), json::object());
        Check(closed.value("state", std::string()) == "cancelled" && closed.value("complete", false) &&
              !treeRunning.value("complete", true) && treeDone.value("complete", false) &&
              closedBranch.value("complete", false),
              "closed jobs are finished and a running tree keeps the card open");
    }

    // 15c. A BT escalation that fails again after a retry gets its own card: the escalation run is part of
    //      the key, the acted card reports failed_again with the successor's key, and an older card without a
    //      run adopts the first run that fails while it is still pending (no duplicate).
    {
        const std::string run1 = "2026-11-19T10:00:00.000Z";
        const std::string run2 = "2026-11-19T10:05:00.000Z";
        auto failureAt = [](const std::string& run) {
            return json::array({{{"btId", "tree-2"}, {"nodeId", "ask"}, {"detail", "answer timed out"},
                                  {"treeName", "Review"}, {"treeState", "failed"}, {"startedAt", run}}});
        };
        const json states = json{{"tree-2", "failed"}};
        TriageInputs in;
        in.btFailures = failureAt(run1);
        in.now = now;
        const json firstCards = BuildTriageCandidates(in);
        json acted = FindCard(firstCards, "esc:tree-2/ask#" + run1);
        acted["state"] = "acted";
        const json notRerun = TriageOutcome(acted, json::array(), states, failureAt(run1));
        json legacy = acted;
        legacy["key"] = "esc:tree-2/ask";
        legacy["target"].erase("startedAt");
        const json legacyAgain = TriageOutcome(legacy, json::array(), states, failureAt(run2));
        const json again = TriageOutcome(acted, json::array(), states, failureAt(run2));

        in.btFailures = failureAt(run2);
        json store = json::object();
        store["cards"] = json::array({acted});
        MergeTriageCards(store, BuildTriageCandidates(in), now);
        const json successor = FindCard(store["cards"], "esc:tree-2/ask#" + run2);

        json pendingLegacy = legacy;
        pendingLegacy["state"] = "pending";
        pendingLegacy["target"] = {{"btId", "tree-2"}, {"nodeId", "ask"}};
        json adoptStore = json::object();
        adoptStore["cards"] = json::array({pendingLegacy});
        in.btFailures = failureAt(run1);
        MergeTriageCards(adoptStore, BuildTriageCandidates(in), now);
        MergeTriageCards(adoptStore, BuildTriageCandidates(in), now);
        const json adopted = FindCard(adoptStore["cards"], "esc:tree-2/ask");

        Check(!firstCards.empty() && !acted.empty() &&
              notRerun.value("state", std::string()) == "not_rerun" &&
              legacyAgain.value("state", std::string()) == "failed_again" &&
              again.value("state", std::string()) == "failed_again" &&
              again.value("nextKey", std::string()) == "esc:tree-2/ask#" + run2 &&
              store["cards"].size() == 2 && !successor.empty() && successor["state"] == "pending" &&
              successor["id"] == TriageCardIdFromKey("esc:tree-2/ask#" + run2) &&
              adoptStore["cards"].size() == 1 && !adopted.empty() &&
              FindCard(adoptStore["cards"], "esc:tree-2/ask#" + run1).empty() &&
              adopted["target"].value("startedAt", std::string()) == run1,
              "a re-failed BT escalation gets a new card linked by nextKey; a legacy card adopts without duplicating");
    }

    // 16. The shared display catalog localizes keyed values, preserves legacy text, and
    //     keeps evidence and log output in independent rows.
    {
        const json failureClass = {{"k", "failureClass"},
            {"v", {{"class", "timeout"}, {"confidence", "high"}}},
            {"text", "failure class: timeout (high confidence)"}};
        const json evidence = {{"k", "evidence"},
            {"v", {{"file", "C:/logs/job.log"}, {"line", 30}, {"lines", json::array({"before", "matching line", "after"})}}},
            {"text", "legacy evidence sentence"}};
        const auto evidenceRows = TriageFormatInfoRows("ja", evidence);
        Check(TriageFormatInfo("ja", failureClass).find("タイムアウト") != std::string::npos &&
              TriageFormatInfo("ja", failureClass).find("高") != std::string::npos &&
              evidenceRows.size() == 4 && evidenceRows[0].find("C:/logs/job.log:30") != std::string::npos &&
              evidenceRows[1] == "before" && TriageFormatInfo("ja", json("legacy plain text")) == "legacy plain text" &&
              TriageFormatInfo("ja", json{{"k", "futureKey"}, {"v", 1}, {"text", "fallback sentence"}}) == "fallback sentence" &&
              TriageFormatDuration("ja", 90) == "1 分 30 秒" &&
              TriageCandidateLabel("ja", "retry") != "Retry unchanged" &&
              TriageFormatRationale("ja", "timeoutProgressing", json::object()).find("再試行") != std::string::npos,
              "shared triage catalog formatting and fallback behavior");
    }

    // 17. Card 100-8: Repeated failures in one lineage emit one human-escalation card at threshold
    //     (default 3), never at 2, and never duplicate for the same lineage.
    {
        auto makeFailedJob = [](const std::string& id, const std::string& supersedes,
                                const std::string& supersededBy) {
            return json{{"id", id},
                        {"name", "Build"},
                        {"summary", "Build project"},
                        {"taskqueue", "main"},
                        {"state", "failed"},
                        {"task_id", "task_100_8"},
                        {"supersedes", supersedes},
                        {"superseded_by", supersededBy},
                        {"attempts", json::array({{{"n", 1}, {"reason", "exit_code"},
                                                   {"failure", {{"class", "nonzero_exit"},
                                                                {"confidence", "high"},
                                                                {"summary", "Failed"}}}}})},
                        {"failure", {{"class", "nonzero_exit"}, {"confidence", "high"},
                                     {"summary", "Failed"}}}};
        };
        auto countLineageCards = [](const json& cards) {
            int count = 0;
            for (const auto& c : cards)
                if (c.value("kind", std::string()) == "lineage_repeated_failure") ++count;
            return count;
        };

        // 2 failed jobs -> no lineage_repeated_failure card.
        TriageInputs in2;
        in2.jobs = json::array({makeFailedJob("L1", "", "L2"), makeFailedJob("L2", "L1", "")});
        in2.now = now;
        const json cards2 = BuildTriageCandidates(in2);
        Check(countLineageCards(cards2) == 0,
              "100-8: 2 failed jobs in lineage emit no repeated-failure card");

        // With config lineage_repeat_failures = 2, 2 failed jobs emit 1 card.
        in2.config = {{"lineage_repeat_failures", 2}};
        const json cardsCfg2 = BuildTriageCandidates(in2);
        Check(countLineageCards(cardsCfg2) == 1,
              "100-8: lineage_repeat_failures=2 emits card at 2nd failure");

        // 3rd failed job with default threshold 3 -> 1 card, escalate (needsHuman), candidates ignore+cancel.
        TriageInputs in3;
        in3.jobs = json::array({makeFailedJob("L1", "", "L2"),
                                makeFailedJob("L2", "L1", "L3"),
                                makeFailedJob("L3", "L2", "")});
        in3.now = now;
        const json cards3 = BuildTriageCandidates(in3);
        const json linCard = FindCard(cards3, "lineage:L1");
        bool hasIgnore = false, hasCancel = false;
        for (const auto& cand : linCard.value("candidates", json::array())) {
            if (cand.value("id", std::string()) == "ignore") hasIgnore = true;
            if (cand.value("id", std::string()) == "cancel") hasCancel = true;
        }
        std::string by, whyNot;
        const std::string autoChoice = TriageAutoChoice(json::object(), linCard, "auto", by, whyNot);
        Check(countLineageCards(cards3) == 1 &&
              linCard.value("kind", std::string()) == "lineage_repeated_failure" &&
              linCard["recommendation"].value("candidateId", std::string("x")).empty() &&
              linCard["flags"].value("needsHuman", false) &&
              hasIgnore && hasCancel && autoChoice.empty() &&
              TriageLabel("ja", "kind", "lineage_repeated_failure") != "lineage_repeated_failure",
              "100-8: 3rd failure emits 1 escalate card with ignore/cancel candidates");

        // 4th failed job in the same lineage merged into store -> no duplicate card.
        json store = {{"schema", "hancho.triage/1"}, {"cards", json::array()}};
        MergeTriageCards(store, cards3, now);
        TriageInputs in4;
        in4.jobs = json::array({makeFailedJob("L1", "", "L2"),
                                makeFailedJob("L2", "L1", "L3"),
                                makeFailedJob("L3", "L2", "L4"),
                                makeFailedJob("L4", "L3", "")});
        in4.now = now;
        const json cards4 = BuildTriageCandidates(in4);
        MergeTriageCards(store, cards4, now);
        Check(countLineageCards(store["cards"]) == 1,
              "100-8: 4th failure in same lineage does not duplicate card");
    }

    // 18. 102-10: triage cards target failed directions, not individual jobs.
    {
        auto failedInDirection = [](const std::string& id, const std::string& dirId,
                                    const std::string& btId, const std::string& className,
                                    int exitCode, const std::string& summary) {
            json job = TimeoutJob(50);
            job["id"] = id;
            job["summary"] = summary;
            job["direction_id"] = dirId;
            job["taskqueue"] = "main";
            job["task_id"] = "task_dir";
            job["failure"]["class"] = className;
            job["failure"]["summary"] = summary;
            job["attempts"].back()["failure"]["class"] = className;
            job["attempts"].back()["exit_code"] = exitCode;
            if (!btId.empty()) job["bt"] = {{"id", btId}, {"node", "test"}};
            return job;
        };
        auto direction = [](const std::string& id, const std::string& kind,
                            const std::string& btId, bool triage = true) {
            return json{{"id", id}, {"kind", kind}, {"btId", btId}, {"taskId", "task_dir"},
                        {"title", "Build and test"}, {"closed", nullptr}, {"triage", triage}};
        };
        auto countDirectionCards = [](const json& cards) {
            int count = 0;
            for (const auto& card : cards)
                if (card.value("kind", std::string()) == "direction_failure") ++count;
            return count;
        };
        auto hasCandidate = [](const json& card, const char* id) {
            for (const auto& candidate : card.value("candidates", json::array()))
                if (candidate.value("id", std::string()) == id) return true;
            return false;
        };

        // A test that fails inside a fix loop is not a card while the BT keeps running.
        {
            json fixed = failedInDirection("test-1-r1", "dir_bt", "bt1", "nonzero_exit", 0, "Test fixed");
            fixed["state"] = "succeeded";
            TriageInputs in;
            in.jobs = json::array({failedInDirection("test-1", "dir_bt", "bt1", "nonzero_exit", 1, "Test failed"), fixed});
            in.directions = json::array({direction("dir_bt", "bt", "bt1")});
            in.btStates = {{"bt1", "running"}};
            in.now = now;
            Check(BuildTriageCandidates(in).empty(),
                  "102-10: a test fixed inside a running BT creates no triage card");
        }

        // A BT that ends failed creates one card carrying every failed job as evidence.
        {
            json fixed = failedInDirection("test-3", "dir_bt", "bt1", "nonzero_exit", 0, "Test passed");
            fixed["state"] = "succeeded";
            TriageInputs in;
            in.jobs = json::array({
                failedInDirection("test-1", "dir_bt", "bt1", "nonzero_exit", 1, "Test 1 failed"),
                failedInDirection("test-2", "dir_bt", "bt1", "timeout", 1460, "Test 2 timed out"),
                fixed});
            in.directions = json::array({direction("dir_bt", "bt", "bt1")});
            in.btStates = {{"bt1", "failed"}};
            in.now = now;
            const json cards = BuildTriageCandidates(in);
            const json card = FindCard(cards, "dir:dir_bt");
            const json evidence = FindInfoItem(card, "cause", "failedJobs");
            const json failedJobs = evidence.value("v", json::array());
            bool evidenceOk = failedJobs.size() == 2 &&
                failedJobs[0].value("id", std::string()) == "test-1" &&
                failedJobs[0].value("failureClass", std::string()) == "nonzero_exit" &&
                failedJobs[0].value("exitCode", 0) == 1 &&
                failedJobs[1].value("id", std::string()) == "test-2";
            Check(countDirectionCards(cards) == 1 && card.value("id", std::string()) == "dir_bt" &&
                  card.value("target", json::object()).value("btId", std::string()) == "bt1" &&
                  evidenceOk && hasCandidate(card, "retry") && hasCandidate(card, "redo") &&
                  hasCandidate(card, "ignore") && hasCandidate(card, "ack"),
                  "102-10: a failed BT creates one direction card with all failed jobs and direction candidates");
        }

        // A jobs direction is reported once all its jobs have finished and one or more failed.
        {
            json fixed = failedInDirection("j3", "dir_jobs", "", "nonzero_exit", 0, "Build ok");
            fixed["state"] = "succeeded";
            TriageInputs in;
            in.jobs = json::array({
                failedInDirection("j1", "dir_jobs", "", "nonzero_exit", 2, "Build failed"),
                failedInDirection("j2", "dir_jobs", "", "timeout", 1460, "Test timed out"),
                fixed});
            in.directions = json::array({direction("dir_jobs", "jobs", "")});
            in.now = now;
            const json cards = BuildTriageCandidates(in);
            const json card = FindCard(cards, "dir:dir_jobs");
            const json evidence = FindInfoItem(card, "cause", "failedJobs");
            Check(countDirectionCards(cards) == 1 && card.value("id", std::string()) == "dir_jobs" &&
                  evidence.value("v", json::array()).size() == 2,
                  "102-10: a jobs direction with several failures creates one card");

            json stillRunning = failedInDirection("j4", "dir_jobs2", "", "nonzero_exit", 1, "Still running");
            stillRunning["state"] = "running";
            TriageInputs running;
            running.jobs = json::array({failedInDirection("j5", "dir_jobs2", "", "timeout", 1460, "Timed out"), stillRunning});
            running.directions = json::array({direction("dir_jobs2", "jobs", "")});
            running.now = now;
            Check(FindCard(BuildTriageCandidates(running), "dir:dir_jobs2").empty(),
                  "102-10: no card until every job in the direction has finished");
        }

        // triage: false and triage_mode: off suppress direction cards.
        {
            TriageInputs off;
            off.jobs = json::array({failedInDirection("j-off", "dir_off", "", "nonzero_exit", 1, "Skipped")});
            off.directions = json::array({direction("dir_off", "jobs", "", false)});
            off.now = now;
            Check(BuildTriageCandidates(off).empty(),
                  "102-10: triage false on the direction creates no card");

            TriageInputs mode;
            mode.jobs = json::array({failedInDirection("j-mode", "dir_mode", "", "nonzero_exit", 1, "Off")});
            mode.directions = json::array({direction("dir_mode", "jobs", "")});
            mode.config = {{"triage_mode", "off"}};
            mode.now = now;
            Check(BuildTriageCandidates(mode).empty(),
                  "102-10: triage_mode off creates no card");
        }

        // 100-8: repeated lineage failures are a badge on the direction card, not a second card.
        {
            auto lineageJob = [&](const std::string& id, const std::string& prev, const std::string& next) {
                json job = failedInDirection(id, "dir_lineage", "", "nonzero_exit", 1, "Rescue failed");
                job["supersedes"] = prev;
                job["superseded_by"] = next;
                return job;
            };
            TriageInputs in;
            in.jobs = json::array({lineageJob("L1", "", "L2"), lineageJob("L2", "L1", "L3"),
                                   lineageJob("L3", "L2", "")});
            in.directions = json::array({direction("dir_lineage", "jobs", "")});
            in.now = now;
            const json cards = BuildTriageCandidates(in);
            const json card = FindCard(cards, "dir:dir_lineage");
            const json badge = FindInfoItem(card, "cause", "repeatedFailure");
            bool noSeparate = true;
            for (const auto& c : cards)
                noSeparate = noSeparate && c.value("kind", std::string()) != "lineage_repeated_failure";
            Check(countDirectionCards(cards) == 1 && noSeparate &&
                  badge.value("v", json::object()).value("count", 0) == 3 &&
                  card["flags"].value("repeatedFailure", json::object()).value("count", 0) == 3,
                  "100-8: repeated failures badge the direction card instead of adding a card");
        }

        // A standalone process stays a per-process notice, never a direction card.
        {
            const json processes = json::array({
                {{"id", 21}, {"name", "worker"}, {"command", "worker.exe"}, {"cwd", "C:/work"},
                 {"state", "failed"}, {"exit_code", 1}, {"start_time", "2026-11-14 11:00:00"}}});
            const json cards = BuildProcessTriageCandidates(processes);
            Check(cards.size() == 1 && cards[0].value("kind", std::string()) == "process_failure" &&
                  hasCandidate(cards[0], "ack") && countDirectionCards(cards) == 0,
                  "102-10: a standalone process remains a per-process notice with ack");
        }
    }

    // 19. 102-7/102-8: decision semantics used when closing a direction and migrating legacy cards.
    {
        Check(TriageDecisionClosesDirection("ignore") && TriageDecisionClosesDirection("ack") &&
              !TriageDecisionClosesDirection("retry") && !TriageDecisionClosesDirection("redo") &&
              !TriageDecisionClosesDirection("cancel") && !TriageDecisionClosesDirection("investigate"),
              "102-7: only ignore and ack close the direction");
        Check(TriageDecisionCloseResult("ignore") == "ignored" &&
              TriageDecisionCloseResult("ack") == "succeeded",
              "102-7: the decision result is mapped onto the direction close result");
        Check(TriageLegacyDecisionIsClosed("ignored") && TriageLegacyDecisionIsClosed("resolved") &&
              TriageLegacyDecisionIsClosed("acted") && !TriageLegacyDecisionIsClosed("pending") &&
              !TriageLegacyDecisionIsClosed("all"),
              "102-7: an already-decided legacy failure counts as closed");

        json card = TimeoutJob(50);
        card["id"] = "dir-close-target";
        card["direction_id"] = "dir_close_1";
        TriageInputs in;
        in.jobs = json::array({card});
        in.directions = json::array({{{"id", "dir_close_1"}, {"kind", "jobs"},
                                      {"title", "Build and test"}, {"state", "failed"}}});
        in.now = now;
        const json candidate = FindCard(BuildTriageCandidates(in), "dir:dir_close_1");
        bool hasCloseActions = false;
        bool hasNoCloseActions = false;
        for (const auto& c : candidate.value("candidates", json::array())) {
            const std::string id = c.value("id", std::string());
            if (TriageDecisionClosesDirection(id)) hasCloseActions = true;
            if (id == "retry" || id == "redo") hasNoCloseActions = true;
        }
        Check(hasCloseActions && hasNoCloseActions,
              "102-7: a failed direction offers both closing and non-closing decisions");
    }

    // Loop guard: the triage run's own jobs and quickfix jobs never create cards. A failed advice run
    // that created a card would start another advice run, and each attempt gets a new card key.
    {
        json advice = TimeoutJob(3);
        advice["id"] = "j_plain_triage-llm_1_1";
        advice["name"] = "triage-llm";
        advice["taskqueue"] = "plain";
        json advice2 = advice;
        advice2["id"] = "j_plain_triage-llm_2_2";
        json quick = TimeoutJob(3);
        quick["id"] = "quickfix-1";
        quick["name"] = "quickfix: src/a.cpp";
        quick["taskqueue"] = "quickfix";
        TriageInputs in;
        in.jobs = json::array({advice, advice2, quick});
        in.now = now;
        const json cards = BuildTriageCandidates(in);
        bool noLoopCards = true;
        for (const auto& card : cards) {
            const std::string key = card.value("key", std::string());
            noLoopCards = noLoopCards && key.find("triage-llm") == std::string::npos &&
                          key.find("quickfix") == std::string::npos;
        }
        Check(noLoopCards, "triage-llm and quickfix failures never create triage cards");

        // Control: an ordinary failed job still gets a card, so the guard above is not just dropping everything.
        TriageInputs control;
        control.jobs = json::array({TimeoutJob(3)});
        control.now = now;
        Check(!FindCard(BuildTriageCandidates(control), "job:job-timeout#1").empty(),
              "control: an ordinary failed job still creates a card");
    }

    // Phase 1 regression: multiple failed jobs inside a BT forEach aggregate into one bt_foreach_failure card.
    {
        auto makeFeFail = [&](const std::string& jobId, const std::string& nodeKey) {
            json j = TimeoutJob(1);
            j["id"] = jobId;
            j["name"] = jobId;
            j["summary"] = "Item " + nodeKey;
            j["bt"] = {{"id", "bt-fe"}, {"node", nodeKey}, {"run", 1}};
            return j;
        };
        TriageInputs in;
        in.jobs = json::array({makeFeFail("j-fe-1", "batch[k1]"), makeFeFail("j-fe-2", "batch[k2]")});
        in.btStates = {{"bt-fe", "failed"}};
        in.now = now;
        const json cards = BuildTriageCandidates(in);
        const json agg = FindCard(cards, "foreach:bt-fe:batch");
        Check(!agg.empty() && agg.value("kind", std::string()) == "bt_foreach_failure",
              "p1 reg: forEach child failures aggregate into one bt_foreach_failure card");
        Check(FindCard(cards, "job:j-fe-1#1").empty() && FindCard(cards, "job:j-fe-2#1").empty(),
              "p1 reg: individual job cards are suppressed for forEach children");
        bool hasBtRetry = false;
        bool hasBtCancel = false;
        for (const auto& c : agg.value("candidates", json::array())) {
            const std::string id = c.value("id", std::string());
            hasBtRetry = hasBtRetry || id == "bt_retry";
            hasBtCancel = hasBtCancel || id == "bt_cancel";
        }
        Check(hasBtRetry && hasBtCancel &&
              agg.value("target", json::object()).value("nodeId", std::string()) == "batch" &&
              agg.value("target", json::object()).value("node", std::string()) == "batch" &&
              agg.value("recommendation", json::object()).value("candidateId", std::string()) == "bt_retry",
              "TR-02: bt_foreach_failure uses bt_retry/bt_cancel and carries target.nodeId");
    }

    // Phase 3 regression: blockingCount >= 2 highlights highImpactBlocker + recover_workspace,
    // and 2nd failure with same name + failureClass sets promoteToInstructionsHint.
    {
        json failA = TimeoutJob(1);
        failA["id"] = "job-blk-a";
        failA["name"] = "shared-step";
        failA["cwd"] = "D:/repo/wt_a";
        json failA2 = TimeoutJob(1);
        failA2["id"] = "job-blk-a2";
        failA2["name"] = "shared-step";
        json dep1 = {{"id", "dep-1"}, {"state", "pending"}, {"depends_on", json::array({{{"id", "job-blk-a"}, {"on", "success"}}})}};
        json dep2 = {{"id", "dep-2"}, {"state", "pending"}, {"depends_on", json::array({{{"id", "job-blk-a"}, {"on", "success"}}})}};
        TriageInputs in;
        in.jobs = json::array({failA, failA2, dep1, dep2});
        in.now = now;
        const json cards = BuildTriageCandidates(in);
        const json card = FindCard(cards, "job:job-blk-a#1");
        Check(!card.empty() && card["target"].value("blockingCount", 0) == 2 &&
              card["flags"].value("highImpactBlocker", false) &&
              card["flags"].value("promoteToInstructionsHint", false),
              "p3 reg: blockingCount=2 sets highImpactBlocker and 2nd failure sets promoteToInstructionsHint");
        bool hasRecover = false;
        for (const auto& c : card.value("candidates", json::array())) {
            if (c.value("id", std::string()) == "recover_workspace") hasRecover = true;
        }
        Check(hasRecover, "p3 reg: high-impact blocker offers recover_workspace candidate");
    }

    // TR-01: direction_failure recommendations follow the failure cause, and a new failure
    // generation reopens an acted card instead of leaving it stuck.
    {
        auto makeDirJob = [](const std::string& id, const std::string& dirId,
                             const std::string& cls, const std::string& conf,
                             int attemptN, const std::string& endAt) {
            json attempts = json::array();
            for (int i = 1; i <= attemptN; ++i) {
                attempts.push_back({{"n", i}, {"reason", "failed"},
                                    {"start", "2026-12-23 09:59:00"},
                                    {"end", i == attemptN ? endAt : "2026-12-23 09:59:30"},
                                    {"failure", {{"class", cls}, {"confidence", conf}, {"summary", cls}}}});
            }
            return json{{"id", id}, {"name", "build"}, {"summary", "Build " + id},
                        {"taskqueue", "main"}, {"state", "failed"}, {"direction_id", dirId},
                        {"task_id", "task_dir"}, {"attempts", attempts},
                        {"failure", {{"class", cls}, {"confidence", conf}, {"summary", cls},
                                     {"suggestedAction", "retry"}}}};
        };
        auto dirRecord = [](const std::string& id) {
            return json{{"id", id}, {"kind", "jobs"}, {"taskId", "task_dir"},
                        {"title", "Build and test"}, {"closed", nullptr}, {"triage", true}};
        };

        // 1. A nonzero_exit failure is not auto-retried in semi mode.
        {
            TriageInputs in;
            in.jobs = json::array({makeDirJob("j1", "dir_nonzero", "nonzero_exit", "high", 1,
                                              "2026-12-23 10:00:00")});
            in.directions = json::array({dirRecord("dir_nonzero")});
            in.now = "2026-12-23 10:01:00";
            const json card = FindCard(BuildTriageCandidates(in), "dir:dir_nonzero");
            std::string by, whyNot;
            Check(card.value("recommendation", json::object()).value("confidence", std::string()) == "low" &&
                  TriageAutoChoice(json::object(), card, "semi", by, whyNot).empty(),
                  "TR-01: nonzero_exit direction recommends low confidence and is not auto-retried");
        }

        // 2. High-confidence transient crashes may still be retried automatically.
        {
            TriageInputs in;
            in.jobs = json::array({makeDirJob("j1", "dir_crash", "crash", "high", 1,
                                              "2026-12-23 10:00:00")});
            in.directions = json::array({dirRecord("dir_crash")});
            in.now = "2026-12-23 10:01:00";
            const json card = FindCard(BuildTriageCandidates(in), "dir:dir_crash");
            std::string by, whyNot;
            const json rec = card.value("recommendation", json::object());
            Check(rec.value("candidateId", std::string()) == "retry" &&
                  rec.value("confidence", std::string()) == "high" &&
                  TriageAutoChoice(json::object(), card, "semi", by, whyNot) == "retry",
                  "TR-01: high-confidence crash direction recommends retry and is auto-retried");
        }

        // 3. A newer failure stamp reopens an acted direction card and keeps the old decision.
        {
            TriageInputs first;
            first.jobs = json::array({makeDirJob("j1", "dir_reopen", "nonzero_exit", "high", 1,
                                                 "2026-12-23 10:00:00")});
            first.directions = json::array({dirRecord("dir_reopen")});
            first.now = "2026-12-23 10:01:00";
            json card = FindCard(BuildTriageCandidates(first), "dir:dir_reopen");
            card["state"] = "acted";
            card["decision"] = {{"candidateId", "retry"},
                                {"failureStamp", "j1#1@2026-12-23 10:00:00"}};
            json store = {{"schema", "hancho.triage/1"}, {"cards", json::array({card})},
                          {"autoRetries", json::array()}};

            TriageInputs second;
            second.jobs = json::array({makeDirJob("j1", "dir_reopen", "nonzero_exit", "high", 2,
                                                  "2026-12-23 10:05:00")});
            second.directions = json::array({dirRecord("dir_reopen")});
            second.now = "2026-12-23 10:06:00";
            const json fresh = BuildTriageCandidates(second);
            MergeTriageCards(store, fresh, "2026-12-23 10:06:00");
            const json reopened = store["cards"][0];
            Check(card["target"].value("failureStamp", std::string()) ==
                      "j1#1@2026-12-23 10:00:00" &&
                  reopened.value("state", std::string()) == "pending" &&
                  reopened["decision"].is_null() &&
                  reopened.value("decisionHistory", json::array()).size() == 1 &&
                  reopened["decisionHistory"][0].value("candidateId", std::string()) == "retry",
                  "TR-01: newer failure stamp reopens an acted direction card with decision history");
        }

        // 4. Re-merging the same failure stamp leaves an acted card closed.
        {
            TriageInputs in;
            in.jobs = json::array({makeDirJob("j1", "dir_same", "nonzero_exit", "high", 1,
                                              "2026-12-23 10:00:00")});
            in.directions = json::array({dirRecord("dir_same")});
            in.now = "2026-12-23 10:01:00";
            const json fresh = BuildTriageCandidates(in);
            json card = FindCard(fresh, "dir:dir_same");
            card["state"] = "acted";
            card["decision"] = {{"candidateId", "retry"},
                                {"failureStamp", "j1#1@2026-12-23 10:00:00"}};
            json store = {{"schema", "hancho.triage/1"}, {"cards", json::array({card})},
                          {"autoRetries", json::array()}};
            MergeTriageCards(store, fresh, "2026-12-23 10:06:00");
            const json still = store["cards"][0];
            Check(still.value("state", std::string()) == "acted" && !still["decision"].is_null(),
                  "TR-01: same failure stamp does not reopen an acted direction card");
        }
    }

    // TR-03: LLM log digests, process_failure exclusion in uncertain mode, and missing translations.
    {
        wchar_t tempDir[MAX_PATH] = {};
        wchar_t logPath[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tempDir);
        GetTempFileNameW(tempDir, L"trg", 0, logPath);
        FILE* log = nullptr;
        _wfopen_s(&log, logPath, L"wb");
        if (log) {
            for (int i = 0; i < 1200; ++i)
                std::fprintf(log, "line %d: triage log digest test padding text\n", i);
            std::fclose(log);
        }
        const std::string path = WideToUtf8(logPath);
        const json card = {
            {"id", "card_log"}, {"key", "dir:card_log"}, {"kind", "direction_failure"},
            {"target", {{"directionId", "card_log"}, {"failedJobIds", json::array({"j1"})}}},
            {"info", {
                {"summary", json::array()},
                {"cause", json::array({
                    json{{"k", "lastOutput"},
                         {"v", {{"file", path}, {"lines", json::array({"tail line"})}}},
                         {"text", "last output"}},
                    json{{"k", "evidence"},
                         {"v", {{"file", path}, {"line", 1}, {"lines", json::array()}}},
                         {"text", "evidence"}}
                })},
                {"background", json::array()}, {"environment", json::array()},
                {"conditions", json::array()}, {"reason", json::array()}
            }},
            {"recommendation", {{"candidateId", "retry"}, {"confidence", "medium"}}},
            {"candidates", json::array()}
        };
        const std::string packet = BuildTriageAdvicePacket(card, "ja");
        const std::string escapedPath = json(path).dump();
        const json processCard = {{"kind", "process_failure"},
            {"info", {{"cause", json::array()}, {"summary", json::array()}}}};
        Check(packet.find("\"logDigests\"") != std::string::npos &&
              packet.find(escapedPath) != std::string::npos,
              "TR-03: advice packet includes digests for logs larger than the budget");
        Check(!TriageNeedsLlm(processCard, "semi", "uncertain"),
              "TR-03: process_failure is not auto-sent to the LLM in uncertain mode");
        Check(TriageLabel("ja", "kind", "direction_failure") == "指示の失敗" &&
              TriageLabel("ja", "kind", "bt_foreach_failure") == "繰り返し処理の失敗" &&
              TriageLabel("ja", "kind", "routine_stale_failure") == "古いルーチンの失敗" &&
              TriageLabel("es", "kind", "direction_failure") == "Fallo de dirección" &&
              TriageCandidateLabel("ja", "redo") == "変更してやり直し" &&
              TriageCandidateLabel("ja", "retry_with_change") == "設定・モデルを変えて再実行" &&
              TriageCandidateLabel("ja", "recover_workspace") == "既存作業フォルダで修復" &&
              TriageCandidateLabel("ja", "update_routine") == "ルーチン定義を更新" &&
              TriageCandidateLabel("en", "redo") == "Rescue with changes" &&
              TriageFormatRationale("ja", "directionTransientRetry", json::object()).find("一時的") != std::string::npos &&
              TriageFormatRationale("ja", "retryWithChange", json::object()).find("変更") != std::string::npos &&
              TriageFormatInfo("ja", json{{"k", "directionTitle"}, {"v", "Build"}, {"text", "title: Build"}}) == "指示: Build" &&
              TriageFormatInfo("ja", json{{"k", "representativeLog"}, {"v", "C:/x.log"}, {"text", "log"}}) == "代表ログ: C:/x.log",
              "TR-03: kind, candidate, rationale and info translations are complete");
        DeleteFileW(logPath);
    }

    // TR-06: deterministic action guide (bucket, what happened, next action) shared by GUI/CLI.
    {
        const json retryCandidate = json{{"id", "retry"}, {"label", "Retry direction"}};
        const json actionCard = {
            {"id", "g_action"}, {"kind", "job_failure"}, {"state", "pending"},
            {"target", {{"jobId", "j9"}}},
            {"info", {
                {"summary", json::array({json{{"k", "summary"}, {"v", "Build broke. More detail follows."},
                                              {"text", "Build broke. More detail follows."}}})},
                {"cause", json::array()}, {"background", json::array()}
            }},
            {"recommendation", {{"candidateId", "retry"}, {"confidence", "high"}}},
            {"candidates", json::array({retryCandidate})},
            {"flags", {{"needsHuman", false}}}
        };
        const TriageActionGuide actionGuide = BuildTriageActionGuide("ja", actionCard);
        Check(actionGuide.bucket == "action_required" && actionGuide.statusBadge == "要判断" &&
              actionGuide.whatHappened == "Build broke." &&
              actionGuide.nextAction.find("推奨は「そのまま再実行」") != std::string::npos &&
              BuildTriageActionGuide("es", actionCard).statusBadge == "Requiere acción",
              "TR-06: pending card is action_required with first sentence and recommended next action");

        json handoffCard = actionCard;
        handoffCard["handoff"] = {{"state", "queued"}, {"jobId", "sup1"}};
        const TriageActionGuide handoffGuide = BuildTriageActionGuide("ja", handoffCard);
        Check(handoffGuide.bucket == "in_progress" &&
              handoffGuide.nextAction.find("バッチ AI が修正と再実行") != std::string::npos,
              "TR-06: queued handoff card is in_progress waiting for batch AI");

        json waitingCard = actionCard;
        waitingCard["state"] = "acted";
        waitingCard["lifecycle"] = "waiting_branch";
        waitingCard["decision"] = {{"candidateId", "retry"}, {"by", "human"}, {"reviewed", true}};
        const TriageActionGuide waitingGuide = BuildTriageActionGuide("ja", waitingCard);
        Check(waitingGuide.bucket == "in_progress" &&
              waitingGuide.nextAction.find("再実行または後続ジョブの完了待ち") != std::string::npos,
              "TR-06: waiting_branch card is in_progress with no-action next step");

        json autoCard = actionCard;
        autoCard["state"] = "acted";
        autoCard["decision"] = {{"candidateId", "retry"}, {"by", "hancho-auto"}, {"reviewed", false}};
        autoCard["outcome"] = {{"state", "succeeded"}};
        const TriageActionGuide autoGuide = BuildTriageActionGuide("ja", autoCard);
        Check(autoGuide.bucket == "auto_unreviewed" &&
              autoGuide.nextAction.find("Hancho が自動で「そのまま再実行」を実行しました") != std::string::npos &&
              autoGuide.nextAction.find("成功") != std::string::npos &&
              autoGuide.nextAction.find("✓ 確認OK") != std::string::npos,
              "TR-06: unreviewed auto action is auto_unreviewed and asks for review");

        json doneCard = actionCard;
        doneCard["state"] = "resolved";
        const TriageActionGuide doneGuide = BuildTriageActionGuide("ja", doneCard);
        Check(doneGuide.bucket == "done" && doneGuide.statusBadge == "完了" &&
              doneGuide.nextAction.find("このカードの処理は完了しています") != std::string::npos,
              "TR-06: resolved card is done with no action");

        json manualCard = actionCard;
        manualCard["manual"] = {{"state", "working"}};
        const TriageActionGuide manualGuide = BuildTriageActionGuide("ja", manualCard);
        Check(manualGuide.bucket == "action_required" &&
              manualGuide.nextAction.find("手動対応中です") != std::string::npos,
              "TR-06: manual working card asks the user to rerun or close");

        json failedHandoff = actionCard;
        failedHandoff["handoff"] = {{"state", "done_undecided"}};
        const TriageActionGuide failedHandoffGuide = BuildTriageActionGuide("ja", failedHandoff);
        Check(failedHandoffGuide.bucket == "action_required" &&
              failedHandoffGuide.nextAction.find("バッチ AI が自動解決を完了できませんでした") != std::string::npos,
              "TR-06: failed batch handoff is action_required with supervisor note guidance");

        const json dirCard = {
            {"id", "dir_guide"}, {"kind", "direction_failure"}, {"state", "pending"},
            {"target", {{"directionId", "dir_guide"}, {"failedCount", 2},
                        {"failedJobIds", json::array({"j1", "j2"})}}},
            {"info", {
                {"summary", json::array()},
                {"background", json::array({json{{"k", "directionTitle"}, {"v", "Build and test"},
                                                  {"text", "title: Build and test"}}})},
                {"cause", json::array({
                    json{{"k", "failedCount"}, {"v", 2}, {"text", "failed jobs: 2"}},
                    json{{"k", "failedJobs"},
                         {"v", json::array({json{{"failureClass", "nonzero_exit"}, {"summary", "x"}}})},
                         {"text", "failed jobs"}}
                })}
            }},
            {"candidates", json::array()}, {"recommendation", json::object()},
            {"flags", {{"needsHuman", true}}}
        };
        const TriageActionGuide dirGuide = BuildTriageActionGuide("ja", dirCard);
        Check(dirGuide.whatHappened == "Build and test: 失敗ジョブ 2 件 (終了コード異常)" &&
              dirGuide.nextAction.find("自動判断できませんでした") != std::string::npos,
              "TR-06: direction_failure fallback composes title, failed count and failure class");

        const json jobCard = {
            {"id", "job_guide"}, {"kind", "job_failure"}, {"state", "pending"},
            {"target", {{"jobId", "j_guide"}}},
            {"info", {
                {"summary", json::array()},
                {"background", json::array({json{{"k", "jobName"}, {"v", "build"}, {"text", "name: build"}}})},
                {"cause", json::array({
                    json{{"k", "failureClass"},
                         {"v", json{{"class", "timeout"}, {"confidence", "high"}}},
                         {"text", "failure class: timeout"}},
                    json{{"k", "summary"},
                         {"v", json{{"summary", "timed out after 60s"}}},
                         {"text", "timed out after 60s"}}
                })}
            }},
            {"candidates", json::array()}, {"recommendation", json::object()},
            {"flags", {{"needsHuman", false}}}
        };
        const TriageActionGuide jobGuide = BuildTriageActionGuide("ja", jobCard);
        Check(jobGuide.whatHappened == "build: タイムアウト (timed out after 60s)",
              "TR-06: job_failure fallback composes job name, failure class and summary");

        json longCard = actionCard;
        const std::string longText(200, 'a');
        longCard["info"]["summary"] = json::array({longText});
        const TriageActionGuide longGuide = BuildTriageActionGuide("en", longCard);
        Check(longGuide.whatHappened.size() <= 142 &&
              longGuide.whatHappened.find("…") != std::string::npos &&
              longGuide.nextAction.find("Recommended:") != std::string::npos,
              "TR-06: what happened is capped at 140 characters and English labels are localized");
    }

    // PF-13: Idle triage refresh stability (resource_wait card does not dirty store) & 100-card/200-job timing.
    {
        json store = {{"schema", "hancho.triage/1"}, {"cards", json::array()}, {"autoRetries", json::array()}};
        const json holderJob = {
            {"id", "job-holder"}, {"name", "Holder"}, {"summary", "Hold lock"},
            {"taskqueue", "main"}, {"state", "running"},
            {"attempts", json::array({json{{"n", 1}, {"start", "2026-11-14 11:55:00"}}})},
            {"resources", {{"write", json::array({"build_lock"})}}},
            {"cwd", "C:/work"}, {"host", ""}
        };
        const json waiterJob = {
            {"id", "job-waiter"}, {"name", "Waiter"}, {"summary", "Wait for lock"},
            {"taskqueue", "main"}, {"state", "pending"},
            {"created_at", "2026-11-14 11:56:00"},
            {"resource_wait", "job-holder: build_lock"},
            {"resources", {{"write", json::array({"build_lock"})}}},
            {"cwd", "C:/work"}, {"host", ""}
        };
        TriageInputs in1;
        in1.jobs = json::array({holderJob, waiterJob});
        in1.now = "2026-11-14 12:00:00";
        const json fresh1 = BuildTriageCandidates(in1);
        MergeTriageCards(store, fresh1, in1.now);

        bool hasResWait = false;
        for (const auto& c : store["cards"]) {
            if (c.value("kind", "") == "resource_wait" && c.value("state", "") == "pending") {
                hasResWait = true;
            }
        }
        Check(hasResWait, "PF-13: pending resource_wait card is generated");

        const json before = store;
        TriageInputs in2 = in1;
        in2.now = "2026-11-14 12:00:05";
        const json fresh2 = BuildTriageCandidates(in2);
        MergeTriageCards(store, fresh2, in2.now);
        Check(store == before,
              "PF-13: consecutive idle triage merge with pending resource_wait card leaves store unchanged");

        // 100-card / 200-job timing assertion (< 200ms).
        TriageInputs bulkIn;
        bulkIn.now = "2026-11-14 12:00:00";
        bulkIn.jobs = json::array();
        for (int i = 0; i < 100; ++i) {
            json fj = TimeoutJob(3, 1);
            fj["id"] = "job-fail-" + std::to_string(i);
            fj["name"] = "Fail-" + std::to_string(i);
            bulkIn.jobs.push_back(std::move(fj));

            json sj = {
                {"id", "job-ok-" + std::to_string(i)},
                {"name", "Ok-" + std::to_string(i)},
                {"summary", "Succeeded job"},
                {"taskqueue", "main"},
                {"state", "succeeded"},
                {"cwd", "C:/work"},
                {"host", ""}
            };
            bulkIn.jobs.push_back(std::move(sj));
        }

        json bulkStore = {{"schema", "hancho.triage/1"}, {"cards", json::array()}, {"autoRetries", json::array()}};
        const auto t0 = std::chrono::steady_clock::now();
        const json bulkFresh = BuildTriageCandidates(bulkIn);
        MergeTriageCards(bulkStore, bulkFresh, bulkIn.now);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - t0)
                                   .count();
        Check(bulkStore["cards"].size() >= 100,
              ("PF-13: 200-job triage build produces >= 100 cards (got " +
               std::to_string(bulkStore["cards"].size()) + ")").c_str());
        Check(elapsedMs < 200,
              ("PF-13: 100-card / 200-job triage build+merge completes in < 200ms (took " +
               std::to_string(elapsedMs) + "ms)").c_str());
    }

    // PF-13 (TEST-01): TriageManager::Refresh() leaves storeRev_ and cards.json mtime unchanged when nothing changed.
    {
        wchar_t tempBase[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tempBase);
        const std::wstring tempDir =
            std::wstring(tempBase) + L"pc_triage_refresh_smoke_" + std::to_wstring(GetCurrentProcessId());
        auto removeDirRecursive = [](auto& self, const std::wstring& dir) -> void {
            WIN32_FIND_DATAW fd = {};
            HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    const std::wstring name = fd.cFileName;
                    if (name == L"." || name == L"..") continue;
                    const std::wstring full = dir + L"\\" + name;
                    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                        self(self, full);
                    } else {
                        DeleteFileW(full.c_str());
                    }
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
            RemoveDirectoryW(dir.c_str());
        };
        removeDirRecursive(removeDirRecursive, tempDir);
        CreateDirectoryW(tempDir.c_str(), nullptr);
        SetDataDirectoryOverride(tempDir);

        // A tool that writes in the system code page (MSVC on Japanese Windows) leaves output that is not UTF-8.
        // A failed job with such output is loaded from disk here, as on a core start: the refresh once threw
        // and ended the core.
        {
            CreateDirectoryW((tempDir + L"\\taskqueues").c_str(), nullptr);
            const std::wstring tail = tempDir + L"\\cp932.tail.txt";
            {
                std::ofstream out(tail, std::ios::binary);
                out << "probe.exe : fatal error LNK1120: 3 \x8c\x8f\x82\xcc\x96\xa2\x89\xf0\x8c\x88\r\n";
            }
            json attempt = {{"n", 1}, {"process_id", 1}, {"start", "2026-12-31 17:38:47"}, {"end", "2026-12-31 17:40:01"},
                            {"reason", "failed"}, {"exit_code", 2}, {"last_lines_file", WideToUtf8(tail)}};
            json job = {{"id", "cp932-fail"}, {"taskqueue", "cp932"}, {"name", "probe"}, {"summary", "Output is not UTF-8"},
                        {"command", "cmd /c exit 2"}, {"cwd", WideToUtf8(tempDir)}, {"max_attempts", 1}, {"timeout_sec", 30},
                        {"state", "failed"}, {"created_at", "2026-12-31 17:38:47"}, {"updated_at", "2026-12-31 17:40:01"}};
            job["attempts"] = json::array();
            job["attempts"].push_back(attempt);
            json queue = {{"name", "cp932"}, {"concurrency", 1}, {"paused", false}, {"version", 1}};
            queue["jobs"] = json::array();
            queue["jobs"].push_back(job);
            const std::wstring queueFile = tempDir + L"\\taskqueues\\cp932.json";
            {
                std::ofstream out(queueFile, std::ios::binary);
                out << queue.dump(2);
            }
            WriteFileAtomicWide(tempDir + L"\\config.json", R"({"triage_llm_mode":"manual"})");
            {
                ProcessManager pm;
                TaskQueueManager tqm;
                tqm.SetProcessManager(&pm);
                BtManager btm(pm, tqm);
                bool started = true;
                std::string cards;
                try {
                    TriageManager tm(pm, tqm, &btm);
                    tm.Start();
                    cards = tm.List("all", -1, true);
                    tm.Stop();
                } catch (const std::exception& e) {
                    std::printf("  %s\n", e.what());
                    started = false;
                }
                Check(started, "TriageManager starts when the output of a failed job is not UTF-8");
                Check(json::parse(cards, nullptr, false).is_object() &&
                          cards.find("fatal error LNK1120: 3 ") != std::string::npos,
                      "the card of that job shows its last output line");
                btm.Shutdown();
                tqm.ShutdownTaskQueueManager();
            }
            removeDirRecursive(removeDirRecursive, tempDir);
            CreateDirectoryW(tempDir.c_str(), nullptr);
        }

        {
            ProcessManager pm;
            TaskQueueManager tqm;
            tqm.SetProcessManager(&pm);
            BtManager btm(pm, tqm);
            TriageManager tm(pm, tqm, &btm);

            // Seed cards.json via AddCard so the file exists on disk with a measurable mtime.
            const std::string addedId = tm.AddCard({
                {"key", "test:noop-refresh"},
                {"id", "card-noop-refresh"},
                {"kind", "job_failure"},
                {"state", "pending"},
                {"target", {{"jobId", "nonexistent-job"}}},
                {"candidates", json::array()}
            });
            Check(!addedId.empty(), "PF-13: TriageManager::AddCard seeds cards.json");

            // First List() triggers Refresh() and settles any initial state.
            const json firstList = json::parse(tm.List("all", -1, true), nullptr, false);
            const uint64_t rev1 = firstList.value("version", uint64_t{0});
            const std::wstring cardsPath = tempDir + L"\\triage\\cards.json";
            WIN32_FILE_ATTRIBUTE_DATA attr1 = {};
            const bool gotAttr1 = GetFileAttributesExW(cardsPath.c_str(), GetFileExInfoStandard, &attr1) != 0;
            Check(firstList.value("ok", false) && rev1 > 0 && gotAttr1,
                  "PF-13: initial TriageManager::List returns version and writes cards.json");

            // Wait past the 1000ms RefreshIfStale() throttle so the second List() actually runs Refresh().
            Sleep(1100);
            const json secondList = json::parse(tm.List("all", -1, true), nullptr, false);
            const uint64_t rev2 = secondList.value("version", uint64_t{0});
            WIN32_FILE_ATTRIBUTE_DATA attr2 = {};
            const bool gotAttr2 = GetFileAttributesExW(cardsPath.c_str(), GetFileExInfoStandard, &attr2) != 0;
            const bool mtimeUnchanged = gotAttr1 && gotAttr2 &&
                attr1.ftLastWriteTime.dwLowDateTime == attr2.ftLastWriteTime.dwLowDateTime &&
                attr1.ftLastWriteTime.dwHighDateTime == attr2.ftLastWriteTime.dwHighDateTime;
            Check(rev2 == rev1 && mtimeUnchanged,
                  "PF-13: TriageManager::Refresh() leaves storeRev_ and cards.json mtime unchanged when nothing changed");

            const json sinceResp = json::parse(tm.List("all", static_cast<int64_t>(rev1), true), nullptr, false);
            Check(sinceResp.value("ok", false) && sinceResp.value("unchanged", false) &&
                  sinceResp.value("version", uint64_t{0}) == rev1,
                  "PF-13: TriageManager::List(sinceVersion) reports unchanged");

            btm.Shutdown();
            tqm.ShutdownTaskQueueManager();
        }

        SetDataDirectoryOverride(L"");
        removeDirRecursive(removeDirRecursive, tempDir);
    }

    // PF-06a: running times are computed when a card is read, not stored; log reads are bounded; a direction
    // card whose failure stamp is unchanged keeps its log excerpts.
    {
        json store = {{"schema", "hancho.triage/1"}, {"cards", json::array()}, {"autoRetries", json::array()}};
        const json holderJob = {
            {"id", "job-holder"}, {"name", "Holder"}, {"summary", "Hold lock"},
            {"taskqueue", "main"}, {"state", "running"},
            {"attempts", json::array({json{{"n", 1}, {"start", "2026-11-14 11:55:00"}}})},
            {"resources", {{"write", json::array({"build_lock"})}}},
            {"cwd", "C:/work"}, {"host", ""}
        };
        const json waiterJob = {
            {"id", "job-waiter"}, {"name", "Waiter"}, {"summary", "Wait for lock"},
            {"taskqueue", "main"}, {"state", "pending"},
            {"created_at", "2026-11-14 11:56:00"},
            {"resource_wait", "job-holder: build_lock"},
            {"resources", {{"write", json::array({"build_lock"})}}},
            {"cwd", "C:/work"}, {"host", ""}
        };
        TriageInputs in1;
        in1.jobs = json::array({holderJob, waiterJob});
        in1.now = now;
        bool changed1 = false;
        bool changed2 = false;
        MergeTriageCards(store, BuildTriageCandidates(in1), in1.now, &changed1);
        TriageInputs in2 = in1;
        in2.now = "2026-11-14 12:00:05";
        MergeTriageCards(store, BuildTriageCandidates(in2), in2.now, &changed2);
        json waitCard = json::object();
        for (const auto& c : store["cards"]) {
            if (c.value("kind", std::string()) == "resource_wait") waitCard = c;
        }
        const std::string storedText = waitCard.dump();
        Check(changed1 && !changed2 && !waitCard.empty() &&
              storedText.find("elapsedSec") == std::string::npos &&
              storedText.find("runningSec") == std::string::npos &&
              storedText.find("approximately") == std::string::npos && CardHasLiveElapsed(waitCard),
              "PF-06a: resource_wait card stores start times only; an unchanged refresh leaves the store unchanged");

        // Elapsed seconds are computed from the stored start times when the card is read:
        // 12:00:42 - 11:56:00 = 282 s waiting, 12:00:42 - 11:55:00 = 342 s for the holder.
        std::tm readTm = {};
        readTm.tm_year = 126;
        readTm.tm_mon = 10;
        readTm.tm_mday = 14;
        readTm.tm_hour = 12;
        readTm.tm_min = 0;
        readTm.tm_sec = 42;
        readTm.tm_isdst = -1;
        json live = waitCard;
        ApplyLiveElapsed(live, std::mktime(&readTm));
        const json waitingItem = FindInfoItem(live, "conditions", "waitingSince");
        const json holderItem = FindInfoItem(live, "environment", "resourceHolder");
        Check(waitingItem.value("v", json::object()).value("elapsedSec", -1LL) == 282 &&
              holderItem.value("v", json::object()).value("runningSec", -1LL) == 342,
              "PF-06a: ApplyLiveElapsed computes waiting and holder seconds from the stored start times");
    }

    {
        wchar_t tempBase[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tempBase);
        const std::wstring tempDir =
            std::wstring(tempBase) + L"pc_triage_pf06a_" + std::to_wstring(GetCurrentProcessId());
        CreateDirectoryW(tempDir.c_str(), nullptr);
        SetDataDirectoryOverride(tempDir);
        {
            ProcessManager pm;
            TaskQueueManager tqm;
            tqm.SetProcessManager(&pm);
            BtManager btm(pm, tqm);
            TriageManager tm(pm, tqm, &btm);

            // A persistent resource wait that started 100 s ago. List() and Get() show the elapsed seconds,
            // computed at read time, while the store (and so the version) does not move.
            const std::time_t startedAt = std::time(nullptr) - 100;
            std::tm startedTm = {};
            localtime_s(&startedTm, &startedAt);
            char startedText[32] = {};
            std::strftime(startedText, sizeof startedText, "%Y-%m-%d %H:%M:%S", &startedTm);
            const json waitingItem = {{"k", "waitingSince"}, {"v", {{"at", startedText}}},
                                      {"text", std::string("waiting since ") + startedText}};
            const json holderItem = {{"k", "resourceHolder"},
                                     {"v", {{"resource", "build_lock"}, {"lockMode", "write"},
                                            {"holderStartedAt", startedText}}},
                                     {"text", "holder"}};
            tm.AddCard({
                {"key", "test:pf06a-live-wait"},
                {"id", "card-pf06a-live"},
                {"kind", "resource_wait"},
                {"state", "pending"},
                {"persistent", true},
                {"target", {{"jobId", "job-pf06a"}}},
                {"candidates", json::array()},
                {"info", {{"conditions", json::array({waitingItem})},
                          {"environment", json::array({holderItem})}}}
            });
            const json first = json::parse(tm.List("pending", -1, true), nullptr, false);
            const uint64_t rev1 = first.value("version", uint64_t{0});
            const json firstCard = FindCard(first.value("cards", json::array()), "test:pf06a-live-wait");
            const long long waitedFirst = FindInfoItem(firstCard, "conditions", "waitingSince")
                                              .value("v", json::object()).value("elapsedSec", -1LL);
            const long long heldFirst = FindInfoItem(firstCard, "environment", "resourceHolder")
                                            .value("v", json::object()).value("runningSec", -1LL);
            Check(waitedFirst >= 100 && waitedFirst <= 110 && heldFirst >= 100 && heldFirst <= 110,
                  "PF-06a: List() returns the elapsed seconds of a live resource wait");

            Sleep(1100);
            const json second = json::parse(tm.List("pending", static_cast<int64_t>(rev1), true), nullptr, false);
            const json secondCard = FindCard(second.value("cards", json::array()), "test:pf06a-live-wait");
            const long long waitedSecond = FindInfoItem(secondCard, "conditions", "waitingSince")
                                               .value("v", json::object()).value("elapsedSec", -1LL);
            Check(second.value("version", uint64_t{0}) == rev1 && !second.value("unchanged", false) &&
                  waitedSecond > waitedFirst,
                  "PF-06a: a live resource wait keeps the version and reports growing elapsed seconds");

            const json got = json::parse(tm.Get("card-pf06a-live"), nullptr, false);
            Check(FindInfoItem(got.value("card", json::object()), "conditions", "waitingSince")
                      .value("v", json::object()).value("elapsedSec", -1LL) >= waitedSecond,
                  "PF-06a: Get() returns the elapsed seconds of a live resource wait");

            std::string cardsText;
            {
                std::ifstream cardsFile(tempDir + L"\\triage\\cards.json", std::ios::binary);
                cardsText.assign(std::istreambuf_iterator<char>(cardsFile), std::istreambuf_iterator<char>());
            }
            Check(!cardsText.empty() && cardsText.find("elapsedSec") == std::string::npos &&
                  cardsText.find("holderStartedAt") != std::string::npos,
                  "PF-06a: cards.json stores the start time and no elapsed seconds");

            btm.Shutdown();
            tqm.ShutdownTaskQueueManager();
        }
        SetDataDirectoryOverride(L"");
        RemoveDirectoryTreeForTest(tempDir);
    }

    {
        wchar_t tempDir[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tempDir);
        wchar_t bigPath[MAX_PATH] = {};
        wchar_t lastPath[MAX_PATH] = {};
        GetTempFileNameW(tempDir, L"tbg", 0, bigPath);
        GetTempFileNameW(tempDir, L"tlt", 0, lastPath);
        // About 3.6 MB: evidence near the start (inside the read bound) and evidence at line 70000 (beyond it).
        {
            std::ofstream big(bigPath, std::ios::binary);
            for (int i = 1; i <= 80000; ++i) {
                if (i == 10) big << "EARLY MARK\n";
                else big << "filler line " << i << " padding padding padding\n";
            }
            for (int i = 1; i <= 8; ++i) big << "TAIL " << i << "\n";
        }
        {
            std::ofstream last(lastPath, std::ios::binary);
            last << "LAST A\nLAST B\n";
        }
        json bounded = TimeoutJob(3);
        bounded["id"] = "job-bounded";
        bounded["attempts"].back()["log_file"] = WideToUtf8(bigPath);
        bounded["failure"]["evidence"] = json::array({{{"log", WideToUtf8(bigPath)}, {"line", 10}},
                                                      {{"log", WideToUtf8(bigPath)}, {"line", 70000}}});
        json preferred = TimeoutJob(3);
        preferred["id"] = "job-prefers-last";
        preferred["attempts"].back()["log_file"] = WideToUtf8(bigPath);
        preferred["attempts"].back()["last_lines_file"] = WideToUtf8(lastPath);
        TriageInputs in;
        in.jobs = json::array({bounded, preferred});
        in.now = now;
        const json cards = BuildTriageCandidates(in);
        const json card = FindCard(cards, "job:job-bounded#1");
        const json tailLines = FindInfoItem(card, "cause", "lastOutput").value("v", json::object())
                                   .value("lines", json::array());
        int evidenceCount = 0;
        long long evidenceLine = -1;
        for (const auto& item : card.value("info", json::object()).value("cause", json::array())) {
            if (item.value("k", std::string()) != "evidence") continue;
            ++evidenceCount;
            evidenceLine = item.value("v", json::object()).value("line", -1LL);
        }
        Check(tailLines.size() == 8 && tailLines.front() == "TAIL 1" && tailLines.back() == "TAIL 8",
              "PF-06a: a log of several MB yields its last 8 lines from a bounded tail read");
        Check(evidenceCount == 1 && evidenceLine == 10,
              "PF-06a: evidence inside the read bound is kept; evidence beyond it is not read");
        const json preferredCard = FindCard(cards, "job:job-prefers-last#1");
        const json lastOutput = FindInfoItem(preferredCard, "cause", "lastOutput").value("v", json::object());
        Check(lastOutput.value("file", std::string()) == WideToUtf8(lastPath) &&
              lastOutput.value("lines", json::array()) == json::array({"LAST A", "LAST B"}),
              "PF-06a: the last-lines file is read before the full log");
        DeleteFileW(bigPath);
        DeleteFileW(lastPath);
    }

    {
        wchar_t tempDir[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tempDir);
        wchar_t logPath[MAX_PATH] = {};
        GetTempFileNameW(tempDir, L"tdl", 0, logPath);
        {
            std::ofstream out(logPath, std::ios::binary);
            out << "FIRST OUTPUT\n";
        }
        json job = TimeoutJob(3);
        job["id"] = "job-dir-log";
        job["direction_id"] = "dir-log";
        job["attempts"].back()["log_file"] = WideToUtf8(logPath);
        TriageInputs in;
        in.jobs = json::array({job});
        in.now = now;
        const json first = FindCard(BuildTriageCandidates(in), "dir:dir-log");
        Check(FindInfoItem(first, "cause", "failedJob").value("v", json::object())
                  .value("logExcerpt", std::string()).find("FIRST OUTPUT") != std::string::npos,
              "PF-06a: a direction card carries the log excerpt of its failed job");
        {
            std::ofstream out(logPath, std::ios::binary | std::ios::trunc);
            out << "SECOND OUTPUT\n";
        }
        in.existingCards = json::array({first});
        const json second = FindCard(BuildTriageCandidates(in), "dir:dir-log");
        const std::string excerpt = FindInfoItem(second, "cause", "failedJob").value("v", json::object())
                                        .value("logExcerpt", std::string());
        Check(excerpt.find("FIRST OUTPUT") != std::string::npos && excerpt.find("SECOND OUTPUT") == std::string::npos,
              "PF-06a: an unchanged failure stamp reuses the stored log excerpt instead of reading the log again");
        DeleteFileW(logPath);
    }

    // PF-06b: the early exit in Refresh() (no revision or stamp moved) must not hide a config edit, and
    // BtManager::CollectTriageSnapshot must report the same tree states as List().
    {
        wchar_t tempBase[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tempBase);
        const std::wstring tempDir =
            std::wstring(tempBase) + L"pc_triage_pf06b_" + std::to_wstring(GetCurrentProcessId());
        RemoveDirectoryTreeForTest(tempDir);
        CreateDirectoryW(tempDir.c_str(), nullptr);
        SetDataDirectoryOverride(tempDir);
        {
            // triage_llm_mode manual: the seed card must not start an advice process. A running advice keeps every
            // refresh on the full path, which would hide whether the config stamp check works.
            {
                std::ofstream cfg(tempDir + L"\\config.json", std::ios::binary | std::ios::trunc);
                cfg << "{\"triage_llm_mode\":\"manual\"}";
            }
            ProcessManager pm;
            TaskQueueManager tqm;
            tqm.SetProcessManager(&pm);
            BtManager btm(pm, tqm);
            TriageManager tm(pm, tqm, &btm);

            const std::string cardId = tm.AddCard({
                {"key", "test:pf06b-config"},
                {"id", "card-pf06b-config"},
                {"kind", "pf06b_manual_note"},
                {"persistent", true},
                {"state", "pending"},
                {"target", {{"jobId", ""}}},
                {"candidates", json::array()}
            });
            Check(!cardId.empty(), "PF-06b: AddCard seeds a pending card for the config test");

            // The first List() runs a full refresh; the second one, with nothing changed, takes the early exit.
            (void)tm.List("all", -1, true);
            Sleep(1100);
            (void)tm.List("all", -1, true);

            // A config edit changes the file stamp, so the early exit must not apply: triage_mode off
            // closes the still-pending card.
            {
                std::ofstream cfg(tempDir + L"\\config.json", std::ios::binary | std::ios::trunc);
                cfg << "{\"triage_mode\":\"off\",\"triage_llm_mode\":\"manual\"}";
            }
            Sleep(1100);
            const json afterEdit = json::parse(tm.Get(cardId), nullptr, false);
            const json afterEditCard = afterEdit.value("card", json::object());
            Check(afterEditCard.value("state", std::string()) == "resolved" &&
                  afterEditCard.value("resolvedReason", std::string()) == "triage_off",
                  "PF-06b: a config edit (triage_mode off) is applied by the refresh that the early exit would skip");

            // CollectTriageSnapshot: the same state per tree as List(), and no failed escalation on a waiting tree.
            json escBt = {
                {"id", "pf06b-snap"},
                {"intent", "Snapshot escalation"},
                {"cwd", WideToUtf8(tempDir)},
                {"root", {
                    {"type", "sequence"},
                    {"children", json::array({
                        {
                            {"type", "escalate"},
                            {"id", "ask_snap"},
                            {"question", "Continue?"},
                            {"expect", json::array({"continue", "stop"})},
                            {"timeoutSec", 300}
                        }
                    })}
                }}
            };
            (void)btm.Start(escBt.dump());
            json listed = json::parse(btm.List(), nullptr, false);
            json states;
            json failures;
            btm.CollectTriageSnapshot(states, failures);
            std::string listedState;
            for (const auto& tree : listed.value("trees", json::array())) {
                if (tree.value("id", std::string()) == "pf06b-snap") listedState = tree.value("state", std::string());
            }
            Check(!listedState.empty() && states.value("pf06b-snap", std::string()) == listedState,
                  "PF-06b: CollectTriageSnapshot reports the same tree state as List()");
            Check(states.is_object() && failures.is_array() && failures.empty(),
                  "PF-06b: CollectTriageSnapshot reports no failed escalation for a waiting tree");

            btm.Shutdown();
            tqm.ShutdownTaskQueueManager();
        }
        SetDataDirectoryOverride(L"");
        RemoveDirectoryTreeForTest(tempDir);
    }

    // PF-06b (round 2): the early exit must not hide a change. Each case settles the triage state, then makes
    // one change. The full-refresh counter must move for that change and stay still while nothing changes.
    {
        wchar_t tempBase[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tempBase);
        const std::wstring tempDir =
            std::wstring(tempBase) + L"pc_triage_pf06b_gate_" + std::to_wstring(GetCurrentProcessId());
        RemoveDirectoryTreeForTest(tempDir);
        CreateDirectoryW(tempDir.c_str(), nullptr);
        SetDataDirectoryOverride(tempDir);
        {
            // No automatic LLM advice in this block: with triage_llm_mode manual, a pending card does not start
            // an advice process (a running process would keep the refresh time-sensitive and is not under test).
            {
                std::ofstream cfg(tempDir + L"\\config.json", std::ios::binary | std::ios::trunc);
                cfg << "{\"triage_llm_mode\":\"manual\"}";
            }
            ProcessManager pm;
            TaskQueueManager tqm;
            tqm.SetProcessManager(&pm);
            pm.SetProcessFinishedCallback([&tqm](int pid, int exitCode, const std::string& endKind) {
                tqm.OnProcessFinished(pid, exitCode, endKind);
            });
            BtManager btm(pm, tqm);
            TriageManager tm(pm, tqm, &btm);

            // Lets the 1 s RefreshIfStale() throttle pass, then runs one List() (which refreshes when stale).
            auto settle = [&tm]() {
                Sleep(1100);
                return json::parse(tm.List("all", -1, true), nullptr, false);
            };
            auto waitJobTerminal = [&tqm](const std::string& jobId) {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
                while (std::chrono::steady_clock::now() < deadline) {
                    std::string err;
                    const json parsed = json::parse(tqm.TaskQueueGet(jobId, false, 0, err), nullptr, false);
                    if (parsed.is_object() && parsed.contains("job") && parsed["job"].is_object()) {
                        const std::string st = parsed["job"].value("state", std::string());
                        if (st == "succeeded" || st == "failed" || st == "cancelled") return st;
                    }
                    Sleep(50);
                }
                return std::string();
            };

            tm.AddCard({
                {"key", "test:pf06b-gate-seed"}, {"id", "card-pf06b-gate-seed"},
                {"kind", "pf06b_manual_note"}, {"persistent", true}, {"state", "pending"},
                {"target", {{"jobId", ""}}}, {"candidates", json::array()}
            });
            // Settles until the process manager's revision stops moving (its startup can bump it after
            // the first refresh), so the baseline below is a quiet state.
            auto settleQuiet = [&]() {
                for (int i = 0; i < 5; ++i) {
                    const uint64_t before = pm.StateRevision();
                    (void)settle();
                    if (pm.StateRevision() == before) break;
                }
            };
            settleQuiet();
            // Nothing has changed since the settled refresh: the next List() must take the early exit.
            uint64_t base = tm.FullRefreshCountForTest();
            (void)settle();
            Check(tm.FullRefreshCountForTest() == base,
                  "PF-06b gate: an idle List() after a settled refresh takes the early exit");

            // A new failed job: the refresh that follows must run in full and build its card.
            base = tm.FullRefreshCountForTest();
            std::string jobErr;
            tqm.TaskQueueAdd("pf06b-gate", R"([{"id":"pf06b-gate-fail","summary":"Fails on purpose",
                "timeoutSec":30,"maxAttempts":1,"command":"cmd /c exit 2"}])", 1, "", jobErr);
            const std::string jobState = waitJobTerminal("pf06b-gate-fail");
            const json afterJob = settle();
            // The job sits in its own direction, so its card may be keyed by the direction: look for the job id in the card.
            bool jobCard = false;
            for (const auto& card : afterJob.value("cards", json::array())) {
                if (card.is_object() && card.dump().find("pf06b-gate-fail") != std::string::npos) jobCard = true;
            }
            Check(jobErr.empty() && jobState == "failed" && tm.FullRefreshCountForTest() > base,
                  "PF-06b gate: a new failed job makes the next refresh run in full");
            Check(jobCard, "PF-06b gate: the refresh after a new failed job builds its triage card");

            // A finished process: the refresh after it ends must run in full.
            settleQuiet();
            base = tm.FullRefreshCountForTest();
            (void)settle();
            Check(tm.FullRefreshCountForTest() == base,
                  "PF-06b gate: idle after the failed job settles takes the early exit again");
            base = tm.FullRefreshCountForTest();
            StartProcessRequest exitReq;
            exitReq.name = "pf06b-gate-exit";
            exitReq.commandLine = "cmd /c exit 0";
            exitReq.workingDir = WideToUtf8(tempDir);
            std::string procErr;
            const int exitId = pm.StartProcess(exitReq, procErr);
            const bool exited = exitId > 0 && pm.WaitForExit(exitId, 20000);
            (void)settle();
            Check(exited && tm.FullRefreshCountForTest() > base,
                  "PF-06b gate: a finished process makes the next refresh run in full");

            // A running process is time-sensitive: every refresh while it runs must stay on the full path.
            base = tm.FullRefreshCountForTest();
            StartProcessRequest pingReq;
            pingReq.name = "pf06b-gate-ping";
            pingReq.commandLine = "cmd /c ping -n 6 127.0.0.1 >nul";
            pingReq.workingDir = WideToUtf8(tempDir);
            const int pingId = pm.StartProcess(pingReq, procErr);
            (void)settle();
            (void)settle();
            ProcessSnapshot pingSnap;
            const bool stillRunning = pingId > 0 && pm.GetSnapshot(pingId, pingSnap) &&
                                      pingSnap.state == ProcState::Running;
            Check(stillRunning && tm.FullRefreshCountForTest() >= base + 2,
                  "PF-06b gate: a running process keeps the refresh running on every pass");
            if (pingId > 0) pm.WaitForExit(pingId, 20000);
            (void)settle();

            // A direction change: the refresh after it must run in full.
            (void)settle();
            base = tm.FullRefreshCountForTest();
            std::string dirErr;
            tqm.DirectionCreate("", "pf06b gate direction", "jobs", "", "", {}, "", "", false, true, "", dirErr);
            (void)settle();
            Check(dirErr.empty() && tm.FullRefreshCountForTest() > base,
                  "PF-06b gate: a direction change makes the next refresh run in full");

            // A running advice: it keeps the refresh on the full path, and that refresh finishes it
            // (a run with no process and no result is marked failed).
            (void)settle();
            base = tm.FullRefreshCountForTest();
            tm.AddCard({
                {"key", "test:pf06b-gate-advice"}, {"id", "card-pf06b-gate-advice"},
                {"kind", "pf06b_manual_note"}, {"persistent", true}, {"state", "pending"},
                {"adviceState", "running"},
                {"advice", {{"adviceId", "pf06b-gate-none"}, {"processId", 0}}},
                {"target", {{"jobId", ""}}}, {"candidates", json::array()}
            });
            const json afterAdvice = settle();
            std::string adviceState;
            for (const auto& card : afterAdvice.value("cards", json::array())) {
                if (card.is_object() && card.value("id", std::string()) == "card-pf06b-gate-advice")
                    adviceState = card.value("adviceState", std::string());
            }
            Check(tm.FullRefreshCountForTest() > base,
                  "PF-06b gate: an active advice keeps the next refresh on the full path");
            Check(adviceState == "failed",
                  "PF-06b gate: the refresh that runs for an active advice finishes it");

            // A queued supervisor handoff keeps the refresh on the full path too.
            (void)settle();
            base = tm.FullRefreshCountForTest();
            tm.AddCard({
                {"key", "test:pf06b-gate-handoff"}, {"id", "card-pf06b-gate-handoff"},
                {"kind", "pf06b_manual_note"}, {"persistent", true}, {"state", "pending"},
                {"handoff", {{"state", "queued"}, {"jobId", "pf06b-gate-supervisor"}}},
                {"target", {{"jobId", ""}}}, {"candidates", json::array()}
            });
            (void)settle();
            Check(tm.FullRefreshCountForTest() > base,
                  "PF-06b gate: a queued supervisor handoff keeps the next refresh on the full path");

            // A BT that starts to wait: the refresh after the start must run in full.
            (void)settle();
            base = tm.FullRefreshCountForTest();
            json escBt = {
                {"id", "pf06b-gate-esc"},
                {"intent", "Gate escalation"},
                {"cwd", WideToUtf8(tempDir)},
                {"root", {
                    {"type", "sequence"},
                    {"children", json::array({
                        {
                            {"type", "escalate"},
                            {"id", "ask_gate"},
                            {"question", "Continue?"},
                            {"expect", json::array({"continue", "stop"})},
                            {"timeoutSec", 300}
                        }
                    })}
                }}
            };
            const json started = json::parse(btm.Start(escBt.dump()), nullptr, false);
            (void)settle();
            Check(started.value("ok", false) && tm.FullRefreshCountForTest() > base,
                  "PF-06b gate: a BT that starts to wait makes the next refresh run in full");

            // The BT's escalation fails (answer stop): the refresh that follows must run in full, and the
            // snapshot must report the failed escalation exactly as the state-document walk does.
            base = tm.FullRefreshCountForTest();
            (void)btm.Resume("pf06b-gate-esc", "ask_gate", "stop", "pf06b test");
            (void)settle();
            Check(tm.FullRefreshCountForTest() > base,
                  "PF-06b gate: a BT whose escalation fails makes the next refresh run in full");

            json snapStates;
            json snapFailures;
            btm.CollectTriageSnapshot(snapStates, snapFailures);
            const json treeDoc = json::parse(btm.Get("pf06b-gate-esc"), nullptr, false).value("tree", json::object());
            json oldFailures = json::array();
            OldPathEscalations(treeDoc, oldFailures);
            Check(!oldFailures.empty() && snapFailures == oldFailures,
                  "PF-06b gate: CollectTriageSnapshot btFailures equal the state-document walk for a failed escalation");
            Check(snapStates.value("pf06b-gate-esc", std::string()) == treeDoc.value("state", std::string()) &&
                  snapStates.value("pf06b-gate-esc", std::string()) == "failed",
                  "PF-06b gate: CollectTriageSnapshot btStates match the state document for the failed tree");

            btm.Shutdown();
            tqm.ShutdownTaskQueueManager();
        }
        SetDataDirectoryOverride(L"");
        RemoveDirectoryTreeForTest(tempDir);
    }

    return g_failures == 0 ? 0 : 1;
}
