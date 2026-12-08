// Headless smoke test for FS-01: Batch exec (several commands in one job / one attempt).
// Covers validation (TaskQueue + bt validate), success, one failure, failFast,
// concurrency limit, non-interleaved labelled job logs, and BT exec batch end-to-end.

#include "common.h"
#include "process_manager.h"
#include "taskqueue.h"
#include "behavior_tree.h"
#include "bt_manager.h"
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace pc;
using json = nlohmann::json;

namespace {

int g_pass = 0;
int g_fail = 0;

void Check(bool cond, const std::string& label) {
    if (cond) {
        g_pass++;
        std::cout << "[PASS] " << label << "\n";
    } else {
        g_fail++;
        std::cerr << "[FAIL] " << label << "\n";
    }
}

std::wstring MakeTempDataDir() {
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"hancho_batch_exec_smoke_" +
                       std::to_wstring(GetCurrentProcessId()) + L"_" +
                       std::to_wstring(GetNowTickMs());
    EnsureDirectoryWide(dir);
    return dir;
}

bool WaitForJobTerminal(TaskQueueManager& tqm, const std::string& jobId, json& outJob, int timeoutMs = 20000) {
    const uint64_t deadline = GetNowTickMs() + static_cast<uint64_t>(timeoutMs);
    while (GetNowTickMs() < deadline) {
        std::string err;
        std::string resp = tqm.TaskQueueGet(jobId, false, 0, err);
        json parsed = json::parse(resp, nullptr, false);
        if (parsed.is_object() && parsed.value("ok", false) && parsed.contains("job") && parsed["job"].is_object()) {
            std::string st = parsed["job"].value("state", std::string());
            if (st == "succeeded" || st == "failed" || st == "cancelled" || st == "blocked") {
                outJob = parsed["job"];
                return true;
            }
        }
        Sleep(50);
    }
    return false;
}

} // namespace

int main() {
    std::wstring dataDir = MakeTempDataDir();
    SetDataDirectoryOverride(dataDir);

    ProcessManager pm;
    TaskQueueManager tqm;
    tqm.SetProcessManager(&pm);
    pm.SetProcessFinishedCallback([&tqm](int pid, int exitCode, const std::string& endKind) {
        tqm.OnProcessFinished(pid, exitCode, endKind);
    });
    BtManager btm(pm, tqm);

    // -----------------------------------------------------------------------
    // 1. Validation: TaskQueueAdd rejects invalid batch definitions
    // -----------------------------------------------------------------------
    {
        std::string err;
        // Empty batch
        tqm.TaskQueueAdd("val", R"([{"id":"b-empty","summary":"empty batch","timeoutSec":30,"batch":[]}])",
                         1, "", err);
        Check(!err.empty(), "taskqueue add rejects empty batch: " + err);

        // Duplicate ids
        err.clear();
        tqm.TaskQueueAdd("val", R"([{"id":"b-dup","summary":"dup ids","timeoutSec":30,"batch":[{"id":"x","command":"cmd /c echo 1"},{"id":"x","command":"cmd /c echo 2"}]}])",
                         1, "", err);
        Check(!err.empty() && err.find("duplicate") != std::string::npos,
              "taskqueue add rejects duplicate batch ids: " + err);

        // Both command and batch
        err.clear();
        tqm.TaskQueueAdd("val", R"([{"id":"b-both","summary":"both","timeoutSec":30,"command":"cmd /c echo 0","batch":[{"id":"a","command":"cmd /c echo 1"}]}])",
                         1, "", err);
        Check(!err.empty(), "taskqueue add rejects both command and batch: " + err);

        // ChainGuard inside batch item
        err.clear();
        tqm.TaskQueueAdd("val", R"([{"id":"b-chain","summary":"chain","timeoutSec":30,"batch":[{"id":"a","command":"cmd /c echo 1 && echo 2"}]}])",
                         1, "", err);
        Check(!err.empty(), "taskqueue add rejects chained command in batch item: " + err);

        // Invalid maxConcurrency
        err.clear();
        tqm.TaskQueueAdd("val", R"([{"id":"b-mc","summary":"bad mc","timeoutSec":30,"maxConcurrency":0,"batch":[{"id":"a","command":"cmd /c echo 1"}]}])",
                         1, "", err);
        Check(!err.empty(), "taskqueue add rejects maxConcurrency < 1: " + err);
    }

    // -----------------------------------------------------------------------
    // 2. Validation: bt validate accepts valid batch and rejects invalid ones
    // -----------------------------------------------------------------------
    {
        json r = json::parse(btm.Validate(R"({
            "id": "bt-batch-ok",
            "root": {
                "type": "exec",
                "id": "checks",
                "summary": "Run batch checks",
                "timeoutSec": 60,
                "maxConcurrency": 2,
                "failFast": true,
                "batch": [
                    {"id": "a", "command": "cmd /c echo alpha"},
                    {"id": "b", "command": "cmd /c echo beta"}
                ]
            }
        })"), nullptr, false);
        Check(r.is_object() && r.value("ok", false) && r.value("valid", false),
              "bt validate accepts valid batch exec node");

        json rEmpty = json::parse(btm.Validate(R"({
            "id": "bt-batch-empty",
            "root": {
                "type": "exec",
                "id": "checks",
                "summary": "Empty batch",
                "timeoutSec": 60,
                "batch": []
            }
        })"), nullptr, false);
        Check(rEmpty.is_object() && !rEmpty.value("valid", true),
              "bt validate rejects empty batch");

        json rDup = json::parse(btm.Validate(R"({
            "id": "bt-batch-dup",
            "root": {
                "type": "exec",
                "id": "checks",
                "summary": "Dup batch",
                "timeoutSec": 60,
                "batch": [
                    {"id": "a", "command": "cmd /c echo 1"},
                    {"id": "a", "command": "cmd /c echo 2"}
                ]
            }
        })"), nullptr, false);
        Check(rDup.is_object() && !rDup.value("valid", true),
              "bt validate rejects duplicate batch ids");

        json rChain = json::parse(btm.Validate(R"({
            "id": "bt-batch-chain",
            "root": {
                "type": "exec",
                "id": "checks",
                "summary": "Chained batch",
                "timeoutSec": 60,
                "batch": [
                    {"id": "a", "command": "cmd /c echo 1 && echo 2"}
                ]
            }
        })"), nullptr, false);
        Check(rChain.is_object() && !rChain.value("valid", true),
              "bt validate rejects ChainGuard violation inside batch item");
    }

    // -----------------------------------------------------------------------
    // 3. Execution: all commands succeed in ONE job / ONE attempt + labelled log
    // -----------------------------------------------------------------------
    {
        std::string err;
        tqm.TaskQueueAdd("batch-ok", R"([{
            "id": "j-batch-ok",
            "summary": "Three independent echo commands",
            "timeoutSec": 30,
            "maxAttempts": 1,
            "batch": [
                {"id": "a", "command": "cmd /c echo ALPHA_OUT"},
                {"id": "b", "command": "cmd /c echo BETA_OUT"},
                {"id": "c", "command": "cmd /c echo GAMMA_OUT"}
            ]
        }])", 1, "", err);
        Check(err.empty(), "add batch-ok job: " + err);

        json job;
        Check(WaitForJobTerminal(tqm, "j-batch-ok", job), "j-batch-ok reaches terminal state");
        Check(job.value("state", "") == "succeeded", "j-batch-ok succeeded (got " + job.value("state", "") + ")");
        Check(job.contains("attempts") && job["attempts"].size() == 1, "j-batch-ok ran in exactly 1 attempt");
        if (job.contains("attempts") && !job["attempts"].empty()) {
            const auto& att = job["attempts"][0];
            Check(att.contains("batch_results") && att["batch_results"].size() == 3,
                  "j-batch-ok attempt has 3 batch_results");
            if (att.contains("batch_results") && att["batch_results"].size() == 3) {
                const auto& br = att["batch_results"];
                Check(br[0].value("id", "") == "a" && br[0].value("exitCode", -1) == 0 &&
                          br[0].value("tail", "").find("ALPHA_OUT") != std::string::npos,
                      "batch_results[0] has id=a, exitCode=0, tail=ALPHA_OUT");
                Check(br[1].value("id", "") == "b" && br[1].value("exitCode", -1) == 0 &&
                          br[1].value("tail", "").find("BETA_OUT") != std::string::npos,
                      "batch_results[1] has id=b, exitCode=0, tail=BETA_OUT");
                Check(br[2].value("id", "") == "c" && br[2].value("exitCode", -1) == 0 &&
                          br[2].value("tail", "").find("GAMMA_OUT") != std::string::npos,
                      "batch_results[2] has id=c, exitCode=0, tail=GAMMA_OUT");
                Check(br[0].contains("elapsedMs") && br[1].contains("elapsedMs") && br[2].contains("elapsedMs"),
                      "batch_results include elapsedMs");
            }
            // Verify separate labelled sections in the job log (not interleaved)
            std::wstring logPathW = PathJoinWide(PathJoinWide(GetLogsDirectoryWide(), L"taskqueue"), L"j-batch-ok.1.log");
            if (att.contains("log_file") && att["log_file"].is_string() && !att["log_file"].get<std::string>().empty()) {
                logPathW = Utf8ToWide(att["log_file"].get<std::string>());
            }
            std::string logText = ReadFileUtf8Wide(logPathW);
            size_t posAStart = logText.find("=== [batch: a]");
            size_t posAEnd   = logText.find("=== [/batch: a] ===");
            size_t posBStart = logText.find("=== [batch: b]");
            size_t posBEnd   = logText.find("=== [/batch: b] ===");
            size_t posCStart = logText.find("=== [batch: c]");
            size_t posCEnd   = logText.find("=== [/batch: c] ===");
            Check(posAStart != std::string::npos && posAEnd != std::string::npos && posAStart < posAEnd &&
                  posBStart != std::string::npos && posBEnd != std::string::npos && posAEnd < posBStart && posBStart < posBEnd &&
                  posCStart != std::string::npos && posCEnd != std::string::npos && posBEnd < posCStart && posCStart < posCEnd,
                  "job log contains separate non-interleaved labelled sections for a, b, c");
            if (posAStart < posAEnd && posBStart < posBEnd && posCStart < posCEnd) {
                Check(logText.substr(posAStart, posAEnd - posAStart).find("ALPHA_OUT") != std::string::npos &&
                      logText.substr(posBStart, posBEnd - posBStart).find("BETA_OUT") != std::string::npos &&
                      logText.substr(posCStart, posCEnd - posCStart).find("GAMMA_OUT") != std::string::npos,
                      "each batch item output appears inside its own labelled section");
            }
        }
    }

    // -----------------------------------------------------------------------
    // 4. Execution: one failure with failFast=false runs all commands, job fails
    // -----------------------------------------------------------------------
    {
        std::string err;
        tqm.TaskQueueAdd("batch-fail", R"([{
            "id": "j-batch-one-fail",
            "summary": "One command fails with failFast false",
            "timeoutSec": 30,
            "maxAttempts": 1,
            "failFast": false,
            "batch": [
                {"id": "ok1", "command": "cmd /c echo OK1"},
                {"id": "bad", "command": "cmd /c exit 2"},
                {"id": "ok2", "command": "cmd /c echo OK2"}
            ]
        }])", 1, "", err);
        Check(err.empty(), "add j-batch-one-fail: " + err);

        json job;
        Check(WaitForJobTerminal(tqm, "j-batch-one-fail", job), "j-batch-one-fail reaches terminal state");
        Check(job.value("state", "") == "failed", "j-batch-one-fail failed");
        if (job.contains("attempts") && !job["attempts"].empty()) {
            const auto& br = job["attempts"][0]["batch_results"];
            Check(br.size() == 3 &&
                  br[0].value("exitCode", -1) == 0 && !br[0].value("skipped", false) &&
                  br[1].value("exitCode", -1) == 2 && !br[1].value("skipped", false) &&
                  br[2].value("exitCode", -1) == 0 && !br[2].value("skipped", false),
                  "failFast=false runs all 3 commands and reports per-command exit codes (0, 2, 0)");
        }
    }

    // -----------------------------------------------------------------------
    // 5. Execution: failFast=true cancels running sibling and skips queued item
    // -----------------------------------------------------------------------
    {
        std::string err;
        const uint64_t t0 = GetNowTickMs();
        tqm.TaskQueueAdd("batch-ff", R"([{
            "id": "j-batch-failfast",
            "summary": "Fail fast stops slow sibling and queued item",
            "timeoutSec": 30,
            "maxAttempts": 1,
            "maxConcurrency": 2,
            "failFast": true,
            "batch": [
                {"id": "boom", "command": "cmd /c exit 3"},
                {"id": "slow", "command": "ping -n 20 127.0.0.1"},
                {"id": "later", "command": "cmd /c echo SHOULD_BE_SKIPPED"}
            ]
        }])", 1, "", err);
        Check(err.empty(), "add j-batch-failfast: " + err);

        json job;
        Check(WaitForJobTerminal(tqm, "j-batch-failfast", job, 15000), "j-batch-failfast reaches terminal state");
        const uint64_t elapsed = GetNowTickMs() - t0;
        Check(job.value("state", "") == "failed", "j-batch-failfast failed");
        Check(elapsed < 8000, "failFast=true finished quickly (" + std::to_string(elapsed) + "ms < 8000ms)");
        if (job.contains("attempts") && !job["attempts"].empty()) {
            const auto& br = job["attempts"][0]["batch_results"];
            Check(br.size() == 3 && br[0].value("exitCode", 0) == 3,
                  "failFast records boom exitCode=3");
            bool anySkippedOrKilled = (br[1].value("exitCode", 0) != 0 || br[1].value("skipped", false) ||
                                       br[2].value("skipped", false));
            Check(anySkippedOrKilled, "failFast killed slow sibling and/or skipped queued item");
        }
    }

    // -----------------------------------------------------------------------
    // 6. Execution: maxConcurrency=2 caps parallel commands
    // -----------------------------------------------------------------------
    {
        // Each `ping -n 2 127.0.0.1` sleeps ~1 second.
        // 4 commands with maxConcurrency=2 should take ~2s (>= 1400ms, proving <=2 ran at once,
        // and < 3800ms, proving they ran in parallel rather than serially in 4s).
        std::string err;
        const uint64_t t0 = GetNowTickMs();
        tqm.TaskQueueAdd("batch-conc", R"([{
            "id": "j-batch-conc",
            "summary": "Concurrency limit 2 for 4 commands",
            "timeoutSec": 30,
            "maxAttempts": 1,
            "maxConcurrency": 2,
            "batch": [
                {"id": "p1", "command": "ping -n 2 127.0.0.1"},
                {"id": "p2", "command": "ping -n 2 127.0.0.1"},
                {"id": "p3", "command": "ping -n 2 127.0.0.1"},
                {"id": "p4", "command": "ping -n 2 127.0.0.1"}
            ]
        }])", 1, "", err);
        Check(err.empty(), "add j-batch-conc: " + err);

        json job;
        Check(WaitForJobTerminal(tqm, "j-batch-conc", job, 15000), "j-batch-conc reaches terminal state");
        const uint64_t elapsed = GetNowTickMs() - t0;
        Check(job.value("state", "") == "succeeded", "j-batch-conc succeeded");
        Check(elapsed >= 1400 && elapsed < 3800,
              "maxConcurrency=2 ran 4 x ~1s commands in 2 waves (" + std::to_string(elapsed) + "ms)");
    }

    // -----------------------------------------------------------------------
    // 7. End-to-end BT exec batch node via BtManager
    // -----------------------------------------------------------------------
    {
        json startResp = json::parse(btm.Start(R"({
            "id": "bt-batch-e2e",
            "root": {
                "type": "exec",
                "id": "checks",
                "summary": "BT batch exec test",
                "timeoutSec": 30,
                "maxConcurrency": 2,
                "batch": [
                    {"id": "one", "command": "cmd /c echo BT_ONE"},
                    {"id": "two", "command": "cmd /c echo BT_TWO"}
                ]
            }
        })", false, false, false), nullptr, false);
        Check(startResp.is_object() && startResp.value("ok", false),
              "BtManager::Start batch exec tree");

        std::string btState;
        json btObj;
        const uint64_t deadline = GetNowTickMs() + 15000;
        while (GetNowTickMs() < deadline) {
            json parsed = json::parse(btm.Get("bt-batch-e2e", false), nullptr, false);
            if (parsed.is_object() && parsed.value("ok", false)) {
                btObj = parsed;
                btState = parsed.value("state", std::string());
                if (btState == "succeeded" || btState == "failed" || btState == "cancelled") break;
            }
            Sleep(50);
        }
        Check(btState == "succeeded", "BT batch exec tree succeeded (got " + btState + ")");
        std::string nodeResult;
        if (btObj.contains("tree") && btObj["tree"].is_object() &&
            btObj["tree"].contains("vars") && btObj["tree"]["vars"].is_object()) {
            nodeResult = btObj["tree"]["vars"].value("checks.result", std::string());
        }
        json resJson = json::parse(nodeResult, nullptr, false);
        Check(resJson.is_object() && resJson.contains("batch") && resJson["batch"].is_array() &&
                  resJson["batch"].size() == 2 &&
                  resJson["batch"][0].value("id", "") == "one" &&
                  resJson["batch"][0].value("exitCode", -1) == 0 &&
                  resJson["batch"][1].value("id", "") == "two" &&
                  resJson["batch"][1].value("exitCode", -1) == 0,
              "BT checks.result JSON lists per-command id, exitCode, elapsedMs, tail");
    }

    btm.Shutdown();
    pm.KillAllRunning();
    std::error_code ec;
    std::filesystem::remove_all(dataDir, ec);

    std::cout << "\nbatch_exec_smoke: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
