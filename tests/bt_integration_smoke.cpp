// Headless integration smoke test for BtManager + TaskQueueManager + ProcessManager (Part 1).

#include "bt_integration_smoke_common.h"
#include "bt_templates.h"
#include <functional>

using namespace bt_int_test;

static const std::string kCardFallbackParams = R"({"escalateFallback":{"afterSec":300}})";

int main() {
    wchar_t tempBase[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempBase);
    std::wstring tempDirW = std::wstring(tempBase) + L"pc_bt_int_smoke_" + std::to_wstring(GetCurrentProcessId());
    RemoveDirRecursive(tempDirW);
    CreateDirectoryW(tempDirW.c_str(), nullptr);
    SetDataDirectoryOverride(tempDirW);
    std::string tempDirUtf8 = WideToUtf8(tempDirW);

    // Prepare custom worker script and engines.json in the data directory.
    std::wstring workerBatW = tempDirW + L"\\mock_worker.bat";
    std::string workerBatContent =
        "@echo off\r\n"
        "if \"%MOCK_WORKER_BAD_SCHEMA%\"==\"1\" (\r\n"
        "    echo {\"wrong_key\":\"nope\"} > \"%PC_BT_RESULT_FILE%\"\r\n"
        "    echo Worker produced invalid schema\r\n"
        "    exit /b 0\r\n"
        ")\r\n"
        "echo {\"target\":\"module_alpha\",\"count\":7} > \"%PC_BT_RESULT_FILE%\"\r\n"
        "echo Worker analyzed module_alpha\r\n"
        "exit /b 0\r\n";
    WriteFileAtomicWide(workerBatW, workerBatContent);

    std::string workerCmd = QuoteCommandArg(WideToUtf8(workerBatW)) + " --model {model} --prompt {prompt}";
    json enginesJson = {
        {"default", "test-worker"},
        {"engines", {
            {"test-worker", {
                {"command", workerCmd},
                {"models", json::array({"test-m1"})},
                {"defaultModel", "test-m1"}
            }}
        }}
    };
    WriteFileAtomicWide(tempDirW + L"\\engines.json", enginesJson.dump(2));

    {
        TestHarness h;

        // 1. Action happy path: sequence of two cmd /c jobs + fileNewer condition
        {
            std::wstring step1OutW = tempDirW + L"\\step1_out.txt";
            std::wstring step2OutW = tempDirW + L"\\step2_out.txt";
            DeleteFileW(step1OutW.c_str());
            DeleteFileW(step2OutW.c_str());

            json btDef = {
                {"id", "bt-action-happy"},
                {"summary", "Action happy path"},
                {"cwd", tempDirUtf8},
                {"notifyFile", "notify_happy.json"},
                {"root", {
                    {"type", "sequence"},
                    {"children", json::array({
                        {
                            {"type", "job"},
                            {"id", "step1"},
                            {"summary", "Create step1_out.txt"},
                            {"command", "cmd.exe /c echo HELLO_STEP1 > step1_out.txt"},
                            {"timeoutSec", 30}
                        },
                        {
                            {"type", "fileNewer"},
                            {"id", "check_step1"},
                            {"path", "step1_out.txt"},
                            {"than", "${step1.start}"}
                        },
                        {
                            {"type", "job"},
                            {"id", "step2"},
                            {"summary", "Create step2_out.txt"},
                            {"command", "cmd.exe /c echo HELLO_STEP2 > step2_out.txt"},
                            {"timeoutSec", 30}
                        }
                    })}
                }}
            };

            json valResp = json::parse(h.btm->Validate(btDef.dump()), nullptr, false);
            Check(valResp.value("ok", false) && valResp.value("valid", false),
                  "Validate accepts bt-action-happy");

            json startResp = json::parse(h.btm->Start(btDef.dump()), nullptr, false);
            Check(startResp.value("ok", false), "Start bt-action-happy ok");

            json waitShort = json::parse(h.btm->Wait("bt-action-happy", 0, 0), nullptr, false);
            if (waitShort.value("state", "") == "running") {
                Check(waitShort.value("timedOut", false) && !waitShort.contains("tree") &&
                          !waitShort.contains("compact") && waitShort.contains("version"),
                      "Wait timeout while running returns a light reply: " + waitShort.dump());
            }

            json waitResp = json::parse(h.btm->Wait("bt-action-happy", 0, 15000), nullptr, false);
            Check(waitResp.value("ok", false) && waitResp.value("state", "") == "succeeded",
                  "Wait bt-action-happy reached succeeded (got " + waitResp.value("state", "") + ")");

            Check(FileExistsW(step1OutW) && FileExistsW(step2OutW),
                  "both step1_out.txt and step2_out.txt created");
            Check(FileExistsW(BtManager::GetBtStateFileWide("bt-action-happy")),
                  "state file exists on disk for bt-action-happy");
            Check(FileExistsW(BtManager::GetBtEventsFileWide("bt-action-happy")),
                  "events jsonl exists on disk for bt-action-happy");
            std::string eventsContent = ReadFileUtf8Wide(BtManager::GetBtEventsFileWide("bt-action-happy"));
            Check(eventsContent.find("btSucceeded") != std::string::npos,
                  "bt-action-happy events file contains btSucceeded");
            Check(FileExistsW(tempDirW + L"\\notify_happy.json"),
                  "notifyFile written on btSucceeded");
        }

        // 2. Failure + Retry: job exits non-zero, fix file created, Retry(id, fromNode) re-runs only failed node
        {
            std::wstring count1FileW = tempDirW + L"\\run_first.txt";
            std::wstring fixFileW = tempDirW + L"\\fix_ready.flag";
            DeleteFileW(count1FileW.c_str());
            DeleteFileW(fixFileW.c_str());

            json btDef = {
                {"id", "bt-fail-retry"},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "sequence"},
                    {"children", json::array({
                        {
                            {"type", "job"},
                            {"id", "first"},
                            {"summary", "First step"},
                            {"command", "cmd.exe /c echo FIRST >> run_first.txt"},
                            {"timeoutSec", 30}
                        },
                        {
                            {"type", "job"},
                            {"id", "flaky"},
                            {"summary", "Needs fix_ready.flag"},
                            {"command", "cmd.exe /c if exist fix_ready.flag (exit 0) else (exit 1)"},
                            {"timeoutSec", 30}
                        }
                    })}
                }}
            };

            h.btm->Start(btDef.dump());
            json waitFail = json::parse(h.btm->Wait("bt-fail-retry", 0, 15000), nullptr, false);
            Check(waitFail.value("state", "") == "failed",
                  "bt-fail-retry failed when fix_ready.flag missing");

            // Create the fix file and retry from 'flaky'
            WriteFileAtomicWide(fixFileW, "fixed");
            json retryResp = json::parse(h.btm->Retry("bt-fail-retry", "flaky", false), nullptr, false);
            Check(retryResp.value("ok", false), "Retry bt-fail-retry from flaky ok");

            json waitOk = json::parse(h.btm->Wait("bt-fail-retry", 0, 15000), nullptr, false);
            Check(waitOk.value("state", "") == "succeeded",
                  "bt-fail-retry reached succeeded after Retry");

            // Verify 'first' only ran once
            int firstRuns = waitOk["tree"]["root"]["children"][0]["status"].value("runs", 0);
            int flakyRuns = waitOk["tree"]["root"]["children"][1]["status"].value("runs", 0);
            Check(firstRuns == 1 && flakyRuns == 2,
                  "first ran once (1) and flaky ran twice (2) after Retry");
        }

        // 3. Worker node with custom engine: outputSchema passes, <node>.output.* and <node>.result populated
        {
            std::wstring verifyOutW = tempDirW + L"\\worker_verify.txt";
            DeleteFileW(verifyOutW.c_str());

            json btDef = {
                {"id", "bt-worker-ok"},
                {"cwd", tempDirUtf8},
                {"vars", {{"long_note", std::string(300, 'x')}}},
                {"root", {
                    {"type", "sequence"},
                    {"children", json::array({
                        {
                            {"type", "worker"},
                            {"id", "w1"},
                            {"engine", "test-worker"},
                            {"model", "test-m1"},
                            {"summary", "Analyze target"},
                            {"prompt", "Analyze the codebase and write structured output."},
                            {"timeoutSec", 60},
                            {"outputSchema", {
                                {"type", "object"},
                                {"required", json::array({"target", "count"})},
                                {"properties", {
                                    {"target", {{"type", "string"}}},
                                    {"count", {{"type", "integer"}}}
                                }}
                            }}
                        },
                        {
                            {"type", "job"},
                            {"id", "use_out"},
                            {"summary", "Use ${w1.output.target}:${w1.output.count}"},
                            {"command", "cmd.exe /c echo TARGET=${w1.output.target} COUNT=${w1.output.count} > worker_verify.txt"},
                            {"timeoutSec", 30}
                        }
                    })}
                }}
            };

            json startW = json::parse(h.btm->Start(btDef.dump()), nullptr, false);
            Check(startW.value("ok", false), "Start bt-worker-ok ok");

            json waitW = json::parse(h.btm->Wait("bt-worker-ok", 0, 15000), nullptr, false);
            Check(waitW.value("state", "") == "succeeded",
                  "bt-worker-ok succeeded (got " + waitW.value("state", "") + ", detail=" + waitW.value("detail", "") + ")");

            const json& vars = waitW["tree"]["vars"];
            Check(vars.value("w1.output.target", "") == "module_alpha" &&
                  vars.value("w1.output.count", "") == "7",
                  "w1.output.target and w1.output.count populated in vars");
            Check(vars.value("w1.result", "").find("Worker analyzed module_alpha") != std::string::npos,
                  "w1.result populated from worker output");

            // bt_wait cuts long variable values; bt_get returns them in full.
            const std::string trimmed = vars.value("long_note", "");
            Check(trimmed.size() < 300 && trimmed.find("truncated, 300 bytes") != std::string::npos,
                  "bt_wait trims long variable values: " + trimmed);
            json getW = json::parse(h.btm->Get("bt-worker-ok", false), nullptr, false);
            Check(getW["tree"]["vars"].value("long_note", "") == std::string(300, 'x'),
                  "bt_get returns full variable values");

            // The worker sees the node's outputSchema in its instructions file.
            std::string w1Job;
            const json& w1Jobs = getW["tree"]["root"]["children"][0]["status"]["jobs"];
            if (w1Jobs.is_array() && !w1Jobs.empty()) w1Job = w1Jobs.back().get<std::string>();
            std::string instr = ReadFileUtf8Wide(
                TaskQueueManager::GetInstructionsFileWide(getW.value("taskqueue", ""), w1Job, 1));
            Check(instr.find("Required result file") != std::string::npos &&
                      instr.find("PC_BT_RESULT_FILE") != std::string::npos &&
                      instr.find("\"count\"") != std::string::npos,
                  "worker instructions include the outputSchema: " + instr);
            std::string verifyContent = ReadFileUtf8Wide(verifyOutW);
            Check(verifyContent.find("module_alpha") != std::string::npos &&
                  verifyContent.find("7") != std::string::npos,
                  "next node expanded ${w1.output.target} and ${w1.output.count}");
        }

        // 4. Worker outputSchema failure: worker exits 0 with missing required fields -> outputInvalid
        {
            json btDef = {
                {"id", "bt-worker-bad-schema"},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "worker"},
                    {"id", "wbad"},
                    {"engine", "test-worker"},
                    {"model", "test-m1"},
                    {"summary", "Bad schema worker"},
                    {"prompt", "Produce bad schema."},
                    {"timeoutSec", 60},
                    {"env", {{"MOCK_WORKER_BAD_SCHEMA", "1"}}},
                    {"outputSchema", {
                        {"type", "object"},
                        {"required", json::array({"target", "count"})},
                        {"properties", {
                            {"target", {{"type", "string"}}},
                            {"count", {{"type", "integer"}}}
                        }}
                    }}
                }}
            };

            h.btm->Start(btDef.dump());
            json waitBad = json::parse(h.btm->Wait("bt-worker-bad-schema", 0, 15000), nullptr, false);
            Check(waitBad.value("state", "") == "failed" && waitBad.value("detail", "").rfind("outputInvalid: ", 0) == 0,
                  "worker with invalid schema fails with outputInvalid (got state=" +
                  waitBad.value("state", "") + ", detail=" + waitBad.value("detail", "") + ")");
        }

        // 5. Escalation round-trip: writes <node>.1.json and <node>.1.md, Wait returns immediately, Resume completes
        {
            json btDef = {
                {"id", "bt-esc-roundtrip"},
                {"intent", "Test escalation lifecycle"},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "sequence"},
                    {"children", json::array({
                        {
                            {"type", "escalate"},
                            {"id", "gate"},
                            {"question", "Proceed with deployment?"},
                            {"guidance", "Choose ship or abort"},
                            {"expect", json::array({"ship", "abort"})},
                            {"timeoutSec", 300}
                        },
                        {
                            {"type", "job"},
                            {"id", "after_gate"},
                            {"summary", "Decision was ${gate.answer} via ${chosen_env}"},
                            {"command", "cmd.exe /c echo DECIDED_${gate.answer}_${chosen_env}"},
                            {"timeoutSec", 30}
                        }
                    })}
                }}
            };

            h.btm->Start(btDef.dump());
            json waitEsc = json::parse(h.btm->Wait("bt-esc-roundtrip", 0, 5000), nullptr, false);
            Check(waitEsc.value("state", "") == "waitForLLM(SV)",
                  "Wait returned immediately with state waitForLLM(SV)");
            Check(waitEsc.contains("escalation") &&
                  waitEsc["escalation"].value("question", "") == "Proceed with deployment?",
                  "Wait response includes escalation packet");

            std::wstring escJsonW = BtManager::GetBtEscalationFileWide("bt-esc-roundtrip", "gate", 1, L".json");
            std::wstring escMdW = BtManager::GetBtEscalationFileWide("bt-esc-roundtrip", "gate", 1, L".md");
            Check(FileExistsW(escJsonW) && FileExistsW(escMdW),
                  "escalation packet files gate.1.json and gate.1.md written to disk");

            json resumeResp = json::parse(
                h.btm->Resume("bt-esc-roundtrip", "gate", "ship", "All checks green", R"({"chosen_env":"prod"})"),
                nullptr, false);
            Check(resumeResp.value("ok", false), "Resume bt-esc-roundtrip ok");

            json waitDone = json::parse(h.btm->Wait("bt-esc-roundtrip", 0, 15000), nullptr, false);
            Check(waitDone.value("state", "") == "succeeded",
                  "bt-esc-roundtrip reached succeeded after Resume");
            Check(waitDone["tree"]["vars"].value("gate.answer", "") == "ship" &&
                  waitDone["tree"]["vars"].value("chosen_env", "") == "prod",
                  "gate.answer and extra vars set by Resume");
        }

        // 6. WaitMany: one call reports every ready tree; seen versions do not return again.
        {
            auto escTree = [&](const std::string& id) {
                return json{
                    {"id", id},
                    {"intent", "WaitMany test"},
                    {"cwd", tempDirUtf8},
                    {"root", {
                        {"type", "sequence"},
                        {"children", json::array({
                            {{"type", "escalate"}, {"id", "gate"}, {"question", "Go?"},
                             {"expect", json::array({"go"})}, {"timeoutSec", 300}},
                            {{"type", "job"}, {"id", "after"}, {"summary", "after gate"},
                             {"command", "cmd.exe /c echo WM_DONE"}, {"timeoutSec", 30}}
                        })}
                    }}
                };
            };
            h.btm->Start(escTree("bt-wm-a").dump());
            h.btm->Start(escTree("bt-wm-b").dump());
            const std::vector<std::string> ids = {"bt-wm-a", "bt-wm-b", "bt-wm-missing"};

            // Both trees escalate; one call must list both (polling until both have reached it).
            json r1;
            for (int i = 0; i < 50; ++i) {
                r1 = json::parse(h.btm->WaitMany(ids, "", {}, 5000), nullptr, false);
                if (r1.value("ready", json::array()).size() == 2) break;
                Sleep(100);
            }
            Check(r1.value("ok", false) && r1["ready"].size() == 2,
                  "WaitMany lists both escalated trees in ready");
            Check(r1["ready"].size() == 2 && r1["ready"][0].contains("escalation") &&
                  r1["ready"][0].value("reason", "") == "waitForLLM(SV)",
                  "WaitMany ready entries carry reason and escalation packet");
            Check(r1["missing"].size() == 1 && r1["missing"][0] == "bt-wm-missing",
                  "WaitMany reports unknown ids in missing");

            std::map<std::string, uint64_t> since;
            for (const auto& e : r1["ready"]) since[e.value("id", "")] = e.value("version", 0ull);

            // Nothing changed: times out with a small reply.
            json r2 = json::parse(h.btm->WaitMany(ids, "", since, 200), nullptr, false);
            Check(r2.value("timedOut", false) && r2["ready"].empty() && r2["others"].size() == 2,
                  "WaitMany times out when every tree is at a seen version");

            // Resume a; it finishes and is reported once.
            h.btm->Resume("bt-wm-a", "gate", "go", "test", "");
            bool aDone = false;
            bool bReturned = false;
            for (int i = 0; i < 50 && !aDone; ++i) {
                json r3 = json::parse(h.btm->WaitMany(ids, "", since, 15000), nullptr, false);
                for (const auto& e : r3.value("ready", json::array())) {
                    const std::string rid = e.value("id", "");
                    if (rid == "bt-wm-b") bReturned = true;
                    if (rid != "bt-wm-a") continue;
                    since["bt-wm-a"] = e.value("version", 0ull);
                    if (e.value("state", "") == "succeeded") aDone = true;
                }
            }
            Check(aDone, "WaitMany returns the resumed tree once it succeeds");
            Check(!bReturned, "WaitMany does not return the still-waiting tree at a seen version");

            json r4 = json::parse(h.btm->WaitMany(ids, "", since, 200), nullptr, false);
            Check(r4.value("timedOut", false) && r4["ready"].empty(),
                  "WaitMany does not return a finished tree whose version was seen");

            // ids omitted: only trees not yet finished (b) are waited on, a is not reported.
            json r5 = json::parse(h.btm->WaitMany({}, "", since, 200), nullptr, false);
            bool hasA = false, hasB = false;
            for (const auto& k : {"ready", "others"}) {
                for (const auto& e : r5.value(k, json::array())) {
                    if (e.value("id", "") == "bt-wm-a") hasA = true;
                    if (e.value("id", "") == "bt-wm-b") hasB = true;
                }
            }
            Check(hasB && !hasA, "WaitMany without ids waits on live trees only");
        }
    }

    // 091-1: a timed-out dummy job with no events yields startup_hang and its diagnostic is
    // exposed as ${<node>.failureClass} and the other variables.
    {
        struct SimpleRunner : IBtJobRunner {
            std::string StartJob(const BtJobSpec& spec) override { return spec.proposedJobId; }
            void CancelJob(const std::string&) override {}
        } runner;

        TaskQueueFailureInput in;
        in.jobId = "hang-job";
        in.endKind = "timed_out";
        in.timeoutSec = 3600;
        in.elapsedSec = 3600;
        in.attempt = 1;
        in.maxAttempts = 3;
        in.command = "mock_worker";
        in.engine = "opencode";
        in.nowEpochSec = 1000;
        // events intentionally left empty: 0 events -> startup_hang
        TaskQueueFailureDiagnostic diag = ClassifyTaskQueueFailure(in);
        Check(diag.failureClass == "startup_hang", "091-1: 0-event timeout classifies as startup_hang");
        std::string diagJson = TaskQueueFailureDiagnosticToJson(diag);

        std::string def = R"({
            "id": "bt-fail-vars",
            "root": { "type": "job", "id": "x", "summary": "hang", "command": "hang", "timeoutSec": 3600 }
        })";
        BehaviorTree bt;
        std::string err;
        Check(bt.LoadDefinition(def, nullptr, err), "091-1: load BT: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("bt-fail-vars-x-1", false, -1, "", "", 2000, "", "", "timedOut", diagJson);

        Check(bt.GetVar("x.failureClass") == "startup_hang", "091-1: ${x.failureClass} is startup_hang");
        Check(bt.GetVar("x.failureSummary") == diag.summary, "091-1: ${x.failureSummary} from diagnostic");
        Check(bt.GetVar("x.likelyCauses") == "no_model,waiting_for_input",
              "091-1: ${x.likelyCauses} is the comma-separated cause ids");
        Check(bt.GetVar("x.suggestedAction") == diag.suggestedAction, "091-1: ${x.suggestedAction} from diagnostic");
        Check(bt.GetVar("x.engine").empty() && bt.GetVar("x.model").empty(),
              "091-1: plain job leaves ${x.engine}/${x.model} empty");

        // bt_get's compact tree text renders a failure condition's node/class/cause.
        TestHarness displayHarness;
        json dispDef = {
            {"id", "bt-fail-display"},
            {"root", {{"type", "sequence"}, {"children", json::array({
                {{"type", "failure"}, {"id", "fc"}, {"node", "never"},
                 {"class", "startup_hang"}, {"cause", "no_model"}},
                {{"type", "job"}, {"id", "never"}, {"summary", "n"},
                 {"command", "cmd.exe /c echo hi"}, {"timeoutSec", 30}}
            })}}}
        };
        displayHarness.btm->Start(dispDef.dump());
        json getResp = json::parse(displayHarness.btm->Get("bt-fail-display", false), nullptr, false);
        std::string compact = getResp.value("compact", "");
        Check(compact.find("startup_hang") != std::string::npos &&
              compact.find("no_model") != std::string::npos,
              "091-1: bt_get compact text shows failure class/cause");
    }

    // 103-1: BT direction record, job direction_id, and reuse of existing directionId.
    {
        TestHarness h;
        json btDef = {
            {"id", "bt-dir-103"},
            {"summary", "BT direction test"},
            {"root", {
                {"type", "job"},
                {"id", "step1"},
                {"summary", "echo step1"},
                {"command", "cmd.exe /c echo ok"},
                {"timeoutSec", 30}
            }}
        };
        json startResp = json::parse(h.btm->Start(btDef.dump()), nullptr, false);
        Check(startResp.value("ok", false), "103-1: BT starts");
        const std::string btDirId = startResp.value("directionId", std::string());
        Check(!btDirId.empty() && btDirId.rfind("dir_", 0) == 0,
              "103-1: BT gets a dir_ directionId");

        nlohmann::json dirRec;
        Check(h.tqm.DirectionGet(btDirId, dirRec) &&
                  dirRec.value("kind", std::string()) == "bt" &&
                  dirRec.value("btId", std::string()) == "bt-dir-103",
              "103-1: BT direction record stored with kind=bt and btId");

        json waitResp1 = json::parse(h.btm->Wait("bt-dir-103", 0, 8000), nullptr, false);
        Check(waitResp1.value("ok", false) && waitResp1.value("state", "") == "succeeded",
              "103-1: bt-dir-103 succeeds");
        std::string qErr;
        json listResp = json::parse(h.tqm.TaskQueueList("", "", 0, qErr, "", "bt-dir-103", true),
                                    nullptr, false);
        Check(listResp.value("ok", false) && listResp["jobs"].size() == 1 &&
                  listResp["jobs"][0].value("direction_id", std::string()) == btDirId,
              "103-1: BT job carries BT's direction_id");

        nlohmann::json dirWithBtState;
        Check(h.tqm.DirectionGet(btDirId, dirWithBtState) &&
                  dirWithBtState.value("btState", std::string()) == "succeeded" &&
                  dirWithBtState.value("state", std::string()) == "succeeded",
              "BT state is cached and the recomputed direction state is stored");
        Check(h.tqm.DirectionState(btDirId).value("state", std::string()) == "succeeded",
              "direction state reflects the BT state");
        DeleteFileW(BtManager::GetBtStateFileWide("bt-dir-103").c_str());
        Check(h.tqm.DirectionState(btDirId).value("state", std::string()) == "succeeded",
              "direction keeps the BT state after the state file is removed");

        // Reusing an explicit directionId in BT definition preserves it.
        json btDef2 = {
            {"id", "bt-dir-103-reuse"},
            {"directionId", btDirId},
            {"summary", "reused dir"},
            {"root", {
                {"type", "job"},
                {"id", "step2"},
                {"summary", "echo step2"},
                {"command", "cmd.exe /c echo ok"},
                {"timeoutSec", 30}
            }}
        };
        json startResp2 = json::parse(h.btm->Start(btDef2.dump()), nullptr, false);
        Check(startResp2.value("ok", false) &&
                  startResp2.value("directionId", std::string()) == btDirId,
              "103-1: BT reuses existing directionId");
        json waitResp2 = json::parse(h.btm->Wait("bt-dir-103-reuse", 0, 8000), nullptr, false);
        Check(waitResp2.value("ok", false) && waitResp2.value("state", "") == "succeeded",
              "103-1: bt-dir-103-reuse succeeds");
    }

    // 104-2: direction run, --ready, --max, dependency check, and task cardDefaults
    {
        TestHarness h;
        std::string tErr;
        const json initDefaults = {
            {"build", "cmd.exe /c echo BUILD_OLD"},
            {"test", "cmd.exe /c echo TEST_OLD"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };
        const json tcResp = json::parse(
            h.tqm.TaskCreate("Card run task", "Test 104-2", "", "", tErr, initDefaults.dump()),
            nullptr, false);
        Check(tcResp.value("ok", false), "104-2: TaskCreate with cardDefaults succeeds");
        const std::string taskId = tcResp.value("id", std::string());

        const json newDefaults = {
            {"build", "cmd.exe /c echo BUILD_OK > card_build_ok.flag"},
            {"test", "cmd.exe /c echo TEST_OK > card_test_ok.flag"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };
        const json tuResp = json::parse(
            h.tqm.TaskUpdate(taskId, true, "Card run task updated", false, "",
                             true, newDefaults.dump(), "", tErr),
            nullptr, false);
        Check(tuResp.value("ok", false) && tuResp["task"]["cardDefaults"]["build"].get<std::string>().find("BUILD_OK") != std::string::npos,
              "104-2: TaskUpdate updates cardDefaults");

        const json caResp = json::parse(
            h.tqm.CardAdd(taskId, "104-a", "Card A", "Implement A", {}, "card", "", "", tErr),
            nullptr, false);
        const json cbResp = json::parse(
            h.tqm.CardAdd(taskId, "104-b", "Card B", "Implement B", {"104-a"}, "card", "", "", tErr, false),
            nullptr, false);
        const json ccResp = json::parse(
            h.tqm.CardAdd(taskId, "104-c", "Card C", "Implement C", {}, "card", "", "", tErr),
            nullptr, false);
        Check(caResp.value("ok", false) && cbResp.value("ok", false) && ccResp.value("ok", false),
              "104-2: added 3 cards (104-b depends on 104-a)");
        const std::string dirA = caResp.value("directionId", std::string());

        // Waiting dependency must fail without --force
        const json blockedRun = json::parse(
            h.btm->CardRun(taskId, "104-b", false, 1, false), nullptr, false);
        Check(!blockedRun.value("ok", true) &&
                  blockedRun.value("error", std::string()).find("waiting") != std::string::npos,
              "104-2: running card with unsatisfied dependency fails");

        // --ready with default max=1 starts only 104-a
        const json ready1 = json::parse(
            h.btm->CardRun(taskId, "", true, 1, false), nullptr, false);
        Check(ready1.value("ok", false) && ready1["started"].is_array() &&
                  ready1["started"].size() == 1 &&
                  ready1["started"][0].value("number", std::string()) == "104-a" &&
                  ready1["started"][0].value("directionId", std::string()) == dirA,
              "104-2: direction run --ready --max 1 starts only 104-a");

        const std::string btA = ready1["started"][0].value("btId", std::string());
        nlohmann::json dirARec;
        Check(h.tqm.DirectionGet(dirA, dirARec) &&
                  dirARec.value("kind", std::string()) == "bt" &&
                  dirARec.value("btId", std::string()) == btA,
              "104-2: planned direction promoted to kind=bt with btId");

        const json dirAState = h.tqm.DirectionState(dirA);
        const std::string stA = dirAState.value("state", std::string());
        Check(stA == "running" || stA == "succeeded",
              "104-2: direction state after CardRun is running/succeeded (got " + stA + ")");

        const json waitA = json::parse(h.btm->Wait(btA, 0, 15000), nullptr, false);
        Check(waitA.value("ok", false) && waitA.value("state", std::string()) == "succeeded",
              "104-2: 104-a BT succeeds");
        Check(FileExistsW(tempDirW + L"\\card_build_ok.flag") &&
                  FileExistsW(tempDirW + L"\\card_test_ok.flag"),
              "104-2: task cardDefaults build & test commands executed");

        std::string qErr;
        const json qList = json::parse(
            h.tqm.TaskQueueList("", "", 0, qErr, "", btA, true), nullptr, false);
        Check(qList.value("ok", false) && qList["jobs"].is_array() && !qList["jobs"].empty(),
              "104-2: 104-a BT spawned jobs");
        bool allJobsHaveDirA = true;
        for (const auto& j : qList["jobs"]) {
            if (j.value("direction_id", std::string()) != dirA) allJobsHaveDirA = false;
        }
        Check(allJobsHaveDirA, "104-2: all jobs of 104-a BT belong to dirA");

        // Now 104-b and 104-c are both ready; --ready --max 2 starts both
        const json ready2 = json::parse(
            h.btm->CardRun(taskId, "", true, 2, false), nullptr, false);
        Check(ready2.value("ok", false) && ready2["started"].is_array() &&
                  ready2["started"].size() == 2,
              "104-2: direction run --ready --max 2 starts remaining 2 ready cards");
        for (const auto& s : ready2["started"]) {
            const std::string btId = s.value("btId", std::string());
            const json w = json::parse(h.btm->Wait(btId, 0, 15000), nullptr, false);
            Check(w.value("ok", false) && w.value("state", std::string()) == "succeeded",
                  "104-2: ready card " + s.value("number", std::string()) + " succeeds");
        }
    }

    // 104-3 (GC-05): a card whose build parameter is empty drops the build step (and its
    // catch wrapper), so only impl and test run and the card still succeeds. The literal
    // "<build command>" placeholder must never reach a process.
    {
        TestHarness h;
        std::string tErr;
        const json nbDefaults = {
            {"build", ""},
            {"test", "cmd.exe /c echo TEST_NOBUILD > card_nobuild_test.flag"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };
        const json tcResp = json::parse(
            h.tqm.TaskCreate("Card no-build task", "Test 104-3", "", "", tErr, nbDefaults.dump()),
            nullptr, false);
        Check(tcResp.value("ok", false), "104-3: TaskCreate with empty build parameter succeeds");
        const std::string taskId = tcResp.value("id", std::string());

        const json cResp = json::parse(
            h.tqm.CardAdd(taskId, "104-n", "Card N", "Implement N", {}, "card", "", "", tErr),
            nullptr, false);
        Check(cResp.value("ok", false), "104-3: added the card");

        const json readyResp = json::parse(
            h.btm->CardRun(taskId, "", true, 1, false), nullptr, false);
        Check(readyResp.value("ok", false) && readyResp["started"].is_array() &&
                  readyResp["started"].size() == 1,
              "104-3: the no-build card starts");
        const std::string btId = readyResp["started"][0].value("btId", std::string());

        const json w = json::parse(h.btm->Wait(btId, 0, 15000), nullptr, false);
        Check(w.value("ok", false) && w.value("state", std::string()) == "succeeded",
              "104-3: the card with an empty build parameter succeeds");
        Check(FileExistsW(tempDirW + L"\\card_nobuild_test.flag"),
              "104-3: the test step runs when build is empty");

        std::string qErr;
        const json qList = json::parse(
            h.tqm.TaskQueueList("", "", 0, qErr, "", btId, true), nullptr, false);
        bool sawPlaceholder = false;
        if (qList.value("ok", false) && qList["jobs"].is_array()) {
            for (const auto& j : qList["jobs"]) {
                const std::string cmd = j.value("command", std::string());
                if (cmd.find("<build command>") != std::string::npos ||
                    cmd.find("<test command>") != std::string::npos) {
                    sawPlaceholder = true;
                }
            }
        }
        Check(!sawPlaceholder, "104-3: no job runs a literal <build command>/<test command> placeholder");
    }

    // 104-5 (task_39 review 2): card time limits (buildTimeoutSec / testTimeoutSec) are validated
    // at every API entry point, and a valid value ends up as timeoutSec of the started card's step.
    {
        TestHarness h;
        std::string tErr;
        const json badTaskDefaults = json::parse(
            h.tqm.TaskCreate("Bad limit task", "Test 104-5", "", "", tErr, json{{"testTimeoutSec", "900"}}.dump()),
            nullptr, false);
        Check(!badTaskDefaults.value("ok", true),
              "104-5: TaskCreate rejects a string testTimeoutSec in cardDefaults");

        const json taskDefaults = {
            {"build", "cmd.exe /c echo BUILD_T > card_timeout_build.flag"},
            {"test", "cmd.exe /c echo TEST_T > card_timeout_test.flag"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };
        const json tcResp = json::parse(
            h.tqm.TaskCreate("Limit task", "Test 104-5", "", "", tErr, taskDefaults.dump()),
            nullptr, false);
        Check(tcResp.value("ok", false), "104-5: TaskCreate with valid cardDefaults succeeds");
        const std::string taskId = tcResp.value("id", std::string());

        const json tuBad = json::parse(
            h.tqm.TaskUpdate(taskId, false, "", false, "", true, json{{"buildTimeoutSec", 0}}.dump(), "", tErr),
            nullptr, false);
        Check(!tuBad.value("ok", true), "104-5: TaskUpdate rejects buildTimeoutSec 0 in cardDefaults");

        const json badCard = json::parse(
            h.tqm.CardAdd(taskId, "104-t0", "Bad card", "Body", {}, "card", R"({"buildTimeoutSec":0})", "", tErr),
            nullptr, false);
        Check(!badCard.value("ok", true), "104-5: CardAdd rejects buildTimeoutSec 0");

        const json goodCard = json::parse(
            h.tqm.CardAdd(taskId, "104-t1", "Good card", "Body", {}, "card",
                          R"({"buildTimeoutSec":1234,"testTimeoutSec":567})", "", tErr),
            nullptr, false);
        Check(goodCard.value("ok", false), "104-5: CardAdd accepts valid time limits");

        const json readyResp = json::parse(
            h.btm->CardRun(taskId, "", true, 1, false), nullptr, false);
        Check(readyResp.value("ok", false) && readyResp["started"].is_array() &&
                  readyResp["started"].size() == 1,
              "104-5: the card with time limits starts");
        const std::string btId = readyResp["started"][0].value("btId", std::string());

        // Finds the first object with the given id anywhere in the tree JSON.
        std::function<const json*(const json&, const std::string&)> findNode =
            [&](const json& n, const std::string& id) -> const json* {
            if (n.is_object()) {
                if (n.value("id", std::string()) == id) return &n;
                for (auto it = n.begin(); it != n.end(); ++it) {
                    if (const json* f = findNode(*it, id)) return f;
                }
            } else if (n.is_array()) {
                for (const auto& c : n) {
                    if (const json* f = findNode(c, id)) return f;
                }
            }
            return nullptr;
        };
        const json treeResp = json::parse(h.btm->Get(btId, false), nullptr, false);
        const json* buildNode = findNode(treeResp, "build");
        const json* testNode = findNode(treeResp, "test");
        Check(buildNode && buildNode->value("timeoutSec", 0) == 1234,
              "104-5: build step timeoutSec is the card's buildTimeoutSec");
        Check(testNode && testNode->value("timeoutSec", 0) == 567,
              "104-5: test step timeoutSec is the card's testTimeoutSec");

        const json w = json::parse(h.btm->Wait(btId, 0, 15000), nullptr, false);
        (void)w;
    }

    // 104-4 (GC-06): a card run stamps role=agent and card_id=<taskId>/<number> on its agent jobs
    // (read back from the job itself), while a job of a plain tree (no card) has no card_id.
    {
        TestHarness h;
        std::string tErr;
        const json cdDefaults = {
            {"build", ""},
            {"test", "cmd.exe /c echo TEST_CARDID > card_id_test.flag"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };
        const json tcResp = json::parse(
            h.tqm.TaskCreate("Card id task", "Test 104-4", "", "", tErr, cdDefaults.dump()),
            nullptr, false);
        Check(tcResp.value("ok", false), "104-4: TaskCreate succeeds");
        const std::string taskId = tcResp.value("id", std::string());

        const json cResp = json::parse(
            h.tqm.CardAdd(taskId, "GC-06", "Card G", "Implement G", {}, "card", "", "", tErr),
            nullptr, false);
        Check(cResp.value("ok", false), "104-4: added card GC-06");

        const json readyResp = json::parse(
            h.btm->CardRun(taskId, "", true, 1, false), nullptr, false);
        Check(readyResp.value("ok", false) && readyResp["started"].is_array() &&
                  readyResp["started"].size() == 1,
              "104-4: the card starts");
        const std::string cardBtId = readyResp["started"][0].value("btId", std::string());

        const json cw = json::parse(h.btm->Wait(cardBtId, 0, 15000), nullptr, false);
        Check(cw.value("ok", false) && cw.value("state", std::string()) == "succeeded",
              "104-4: the card BT succeeds");

        const std::string expectedCardId = taskId + "/GC-06";
        std::string qErr;
        const json cardJobs = json::parse(
            h.tqm.TaskQueueList("", "", 0, qErr, "", cardBtId, true), nullptr, false);
        int agentJobs = 0;
        int agentJobsWithCardId = 0;
        bool sawImplAgent = false;
        if (cardJobs.value("ok", false) && cardJobs["jobs"].is_array()) {
            for (const auto& j : cardJobs["jobs"]) {
                TaskQueueJob job;
                if (!h.tqm.GetJobSnapshot(j.value("id", std::string()), job)) continue;
                if (job.role != "agent") continue;
                ++agentJobs;
                if (job.cardId == expectedCardId) ++agentJobsWithCardId;
                if (j.contains("bt") && j["bt"].value("node", std::string()) == "impl") sawImplAgent = true;
            }
        }
        Check(agentJobs > 0 && agentJobsWithCardId == agentJobs,
              "104-4: every agent job of a card has card_id " + expectedCardId +
              " (agent jobs " + std::to_string(agentJobs) + ", with card_id " +
              std::to_string(agentJobsWithCardId) + ")");
        Check(sawImplAgent, "104-4: the impl job has role=agent");

        // A plain tree (no direction card) keeps card_id empty on its agent job.
        const json plainDef = {
            {"id", "bt-plain-worker"},
            {"cwd", tempDirUtf8},
            {"root", {
                {"type", "worker"},
                {"id", "pw1"},
                {"engine", "test-worker"},
                {"model", "test-m1"},
                {"summary", "Plain analyze"},
                {"prompt", "Analyze the codebase."},
                {"timeoutSec", 60}
            }}
        };
        const json plainStart = json::parse(h.btm->Start(plainDef.dump()), nullptr, false);
        Check(plainStart.value("ok", false), "104-4: plain tree starts");
        const json pw = json::parse(h.btm->Wait("bt-plain-worker", 0, 15000), nullptr, false);
        Check(pw.value("state", std::string()) == "succeeded",
              "104-4: plain tree succeeds (got " + pw.value("state", std::string()) + ")");

        const json plainJobs = json::parse(
            h.tqm.TaskQueueList("", "", 0, qErr, "", "bt-plain-worker", true), nullptr, false);
        int plainAgentJobs = 0;
        bool plainHasCardId = false;
        if (plainJobs.value("ok", false) && plainJobs["jobs"].is_array()) {
            for (const auto& j : plainJobs["jobs"]) {
                TaskQueueJob job;
                if (!h.tqm.GetJobSnapshot(j.value("id", std::string()), job)) continue;
                if (job.role != "agent") continue;
                ++plainAgentJobs;
                if (!job.cardId.empty()) plainHasCardId = true;
            }
        }
        Check(plainAgentJobs > 0 && !plainHasCardId,
              "104-4: a plain tree's agent job has no card_id (agent jobs " +
              std::to_string(plainAgentJobs) + ")");
    }

    RunPart2IntegrationTests(tempDirW, tempDirUtf8);

    // Card 105-4: BT direction cancelled when watched client process exits.
    {
        TestHarness h;
        const json btDef = {
            {"id", "bt-watch-cancel"},
            {"taskqueue", "main"},
            {"root", {
                {"type", "exec"},
                {"id", "sleep_step"},
                {"command", "cmd /c ping -n 30 127.0.0.1 >nul"},
                {"summary", "long step"},
                {"timeoutSec", 60}
            }}
        };
        const json started = json::parse(h.btm->Start(btDef.dump(), false), nullptr, false);
        Check(started.value("ok", false), "105-4 BT: started bt-watch-cancel");
        const std::string dirId = started.value("directionId", std::string());
        Check(!dirId.empty(), "105-4 BT: bt_start returned directionId");

#ifdef _WIN32
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"cmd.exe /c ping -n 30 127.0.0.1 >nul";
        BOOL spawned = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE,
                                      CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        Check(spawned != FALSE, "105-4 BT: spawned dummy client process");
        if (spawned) {
            CloseHandle(pi.hThread);
            std::string wErr;
            Check(h.tqm.WatchDirectionClient(dirId, static_cast<uint32_t>(pi.dwProcessId), wErr),
                  "105-4 BT: WatchDirectionClient registered");
            Sleep(150);
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 3000);
            CloseHandle(pi.hProcess);

            const json waited = json::parse(h.btm->Wait("bt-watch-cancel", 0, 10000), nullptr, false);
            Check(waited.value("ok", false) && waited.value("state", std::string()) == "cancelled",
                  "105-4 BT: BT cancelled when watched client exited (got " +
                  waited.value("state", std::string()) + ")");
        }
#endif

        // Card 103-8: Verify exec/agent BT example validates cleanly with no deprecation warnings.
        const json newNamesBt = {
            {"id", "skill-example-bt"},
            {"taskqueue", "main"},
            {"root", {
                {"type", "sequence"},
                {"children", {
                    {{"type", "exec"}, {"id", "build"}, {"command", "cmake --build build"},
                     {"summary", "Build"}, {"timeoutSec", 1800}},
                    {{"type", "agent"}, {"id", "fix"}, {"engine", "claude"}, {"model", "sonnet"},
                     {"prompt", "Fix errors"}, {"summary", "Fix"}, {"timeoutSec", 900}}
                }}
            }}
        };
        const json val = json::parse(h.btm->Validate(newNamesBt.dump(), false), nullptr, false);
        Check(val.value("ok", false) && val.value("valid", false),
              "103-8: exec+agent BT example passes bt validate");

        // Card 103-8: resilient-agent template validates cleanly under strict=true.
        const json tplRes = BtTemplateResult("resilient-agent");
        Check(tplRes.value("ok", false) && tplRes.contains("bt"),
              "103-8: bt template resilient-agent returns template");
        if (tplRes.contains("bt")) {
            const json tplVal = json::parse(h.btm->Validate(tplRes["bt"].dump(), true), nullptr, false);
            Check(tplVal.value("ok", false) && tplVal.value("valid", false) &&
                      (!tplVal.contains("warnings") || tplVal["warnings"].empty()),
                  "103-8: resilient-agent template passes bt validate --strict with zero warnings");
        }
    }

    // Card 105-3: run --bt flow (start, wait, direction-filtered jobs, JUnit outcome for success & failure).
    {
        TestHarness h;
        const json okBt = {
            {"id", "bt-ci-ok"},
            {"taskqueue", "main"},
            {"root", {
                {"type", "exec"},
                {"id", "ok_step"},
                {"command", "cmd /c echo CI_OK"},
                {"summary", "ok step"},
                {"timeoutSec", 30}
            }}
        };
        const json okStart = json::parse(h.btm->Start(okBt.dump(), false), nullptr, false);
        Check(okStart.value("ok", false) && !okStart.value("directionId", std::string()).empty(),
              "105-3: bt-ci-ok started with directionId");
        const json okWait = json::parse(h.btm->Wait("bt-ci-ok", 0, 10000), nullptr, false);
        Check(okWait.value("ok", false) && okWait.value("state", std::string()) == "succeeded",
              "105-3: bt-ci-ok succeeded");
        std::string lErr;
        const json okList = json::parse(h.tqm.TaskQueueList("main", "", 0, lErr, "", "bt-ci-ok", true),
                                        nullptr, false);
        std::vector<TaskQueueRunJob> okJobs;
        if (okList.contains("jobs") && okList["jobs"].is_array()) {
            for (const auto& j : okList["jobs"]) okJobs.push_back(TaskQueueRunJobFromJson(j));
        }
        TaskQueueRunJob okOutcome;
        okOutcome.id = "bt-ci-ok";
        okOutcome.name = "bt-ci-ok";
        okOutcome.state = okWait.value("state", std::string());
        const std::string okXml = TaskQueueRunJUnitXml("main", okJobs, false, false, &okOutcome);
        Check(okXml.find("tests=\"2\"") != std::string::npos &&
                  okXml.find("failures=\"0\"") != std::string::npos,
              "105-3: succeeded --bt JUnit report has job testcase + BT outcome testcase");

        const json failBt = {
            {"id", "bt-ci-fail"},
            {"taskqueue", "main"},
            {"root", {
                {"type", "exec"},
                {"id", "fail_step"},
                {"command", "cmd /c exit 3"},
                {"summary", "fail step"},
                {"timeoutSec", 30}
            }}
        };
        const json failStart = json::parse(h.btm->Start(failBt.dump(), false), nullptr, false);
        Check(failStart.value("ok", false), "105-3: bt-ci-fail started");
        const json failWait = json::parse(h.btm->Wait("bt-ci-fail", 0, 10000), nullptr, false);
        Check(failWait.value("ok", false) && failWait.value("state", std::string()) == "failed",
              "105-3: bt-ci-fail failed");
        const json failList = json::parse(h.tqm.TaskQueueList("main", "", 0, lErr, "", "bt-ci-fail", true),
                                          nullptr, false);
        std::vector<TaskQueueRunJob> failJobs;
        if (failList.contains("jobs") && failList["jobs"].is_array()) {
            for (const auto& j : failList["jobs"]) failJobs.push_back(TaskQueueRunJobFromJson(j));
        }
        TaskQueueRunJob failOutcome;
        failOutcome.id = "bt-ci-fail";
        failOutcome.name = "bt-ci-fail";
        failOutcome.state = failWait.value("state", std::string());
        const std::string failXml = TaskQueueRunJUnitXml("main", failJobs, false, false, &failOutcome);
        Check(failXml.find("tests=\"2\"") != std::string::npos &&
                  failXml.find("failures=\"2\"") != std::string::npos,
              "105-3: failed --bt JUnit report records both failed job and failed BT outcome");
    }

    // Direction state follows the direction that replaced it, not the cancelled/failed run it
    // superseded (the task state must not be dragged down by an older direction).
    {
        TestHarness h;
        std::string err;
        const json tc = json::parse(h.tqm.TaskCreate("lineage task", "", "", "", err, kCardFallbackParams), nullptr, false);
        const std::string taskId = tc.value("id", std::string());
        const json a = json::parse(h.tqm.CardAdd(taskId, "st-a", "A", "body", {}, "", kCardFallbackParams, "", err), nullptr, false);
        const json b = json::parse(h.tqm.CardAdd(taskId, "st-b", "B", "body", {}, "", kCardFallbackParams, "", err), nullptr, false);
        const std::string aId = a.value("directionId", std::string());
        const std::string bId = b.value("directionId", std::string());
        Check(!aId.empty() && !bId.empty(), "lineage: two card directions created");
        Check(h.tqm.DirectionSetRedo(aId, bId, "retry with another model", err),
              "lineage: redo link created");
        Check(h.tqm.DirectionState(aId).value("state", std::string()) ==
                  h.tqm.DirectionState(bId).value("state", std::string()),
              "lineage: superseded direction follows its replacement's state");
        Check(h.tqm.TaskState(taskId).value("state", std::string()) == "open",
              "lineage: task state follows the planned head direction (open)");
    }

    // bt_register: a standalone BT becomes a planned direction of an open task; nothing runs.
    {
        TestHarness h;
        std::string err;
        const json tc = json::parse(h.tqm.TaskCreate("register task", "", "", "", err, "{}"), nullptr, false);
        Check(tc.value("ok", false), "register: TaskCreate succeeds");
        const std::string taskId = tc.value("id", std::string());

        json btDef = {
            {"id", "bt-register-smoke"},
            {"summary", "Register smoke"},
            {"root", {
                {"type", "job"},
                {"id", "step1"},
                {"summary", "echo step1"},
                {"command", "cmd.exe /c echo REGISTER_SMOKE"},
                {"timeoutSec", 30}
            }}
        };

        const json reg = json::parse(h.btm->Register(btDef.dump(), taskId), nullptr, false);
        Check(reg.value("ok", false) && reg.value("state", std::string()) == "planned" &&
                  reg.value("taskId", std::string()) == taskId,
              "register: returns ok with state=planned and the requested task id: " + reg.dump());
        const std::string regDirId = reg.value("directionId", std::string());
        Check(!regDirId.empty(), "register: returns a direction id");

        nlohmann::json dirRec;
        Check(h.tqm.DirectionGet(regDirId, dirRec) && dirRec.value("kind", std::string()) == "bt" &&
                  dirRec.value("btId", std::string()) == "bt-register-smoke" &&
                  dirRec.value("taskId", std::string()) == taskId,
              "register: direction record carries btId and the task's id");
        Check(h.tqm.DirectionState(regDirId).value("state", std::string()) == "planned",
              "register: direction state is planned");
        json persisted = json::parse(
            ReadFileUtf8Wide(BtManager::GetBtStateFileWide("bt-register-smoke")), nullptr, false);
        Check(!persisted.is_discarded() && persisted.value("state", std::string()) == "planned",
              "register: persisted BT state file says planned");
        json listed = json::parse(
            h.tqm.TaskQueueList("", "", 0, err, "", "bt-register-smoke", true), nullptr, false);
        Check(listed.value("ok", false) && listed.value("jobs", json::array()).empty(),
              "register: no jobs were created");
        Check(json::parse(h.btm->Get("bt-register-smoke"), nullptr, false)
                  .value("state", std::string()) == "planned",
              "register: bt_get reports the tree as planned");

        json started = json::parse(h.btm->Start(btDef.dump()), nullptr, false);
        Check(started.value("ok", false) && started.value("directionId", std::string()) == regDirId,
              "register: starting the same tree reuses the planned direction");
        Check(nlohmann::json::parse(h.btm->Wait("bt-register-smoke", 0, 15000), nullptr, false)
                  .value("state", std::string()) == "succeeded",
              "register: the reused direction runs to success");
    }

    // Cross-task auto-chaining: taskB(after=[taskA], afterAutoRun=true) is blocked while taskA is open,
    // and automatically launches and succeeds via BtManager::TriggerAutoRun when taskA succeeds.
    {
        TestHarness h;
        std::string err;
        const json cardDefaults = {
            {"build", "cmd.exe /c echo BUILD_OK"},
            {"test", "cmd.exe /c echo TEST_OK"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };

        const json tcA = json::parse(
            h.tqm.TaskCreate("Cross-task A", "Task A", "", "", err, cardDefaults.dump()),
            nullptr, false);
        Check(tcA.value("ok", false), "cross-task auto-chain: TaskCreate A succeeds");
        const std::string taskA = tcA.value("id", std::string());

        const json tcB = json::parse(
            h.tqm.TaskCreate("Cross-task B", "Task B", "", "", err, cardDefaults.dump(), {taskA}, true),
            nullptr, false);
        Check(tcB.value("ok", false), "cross-task auto-chain: TaskCreate B with after=[taskA] succeeds");
        const std::string taskB = tcB.value("id", std::string());

        const json ca = json::parse(
            h.tqm.CardAdd(taskA, "a1", "Card A1", "Body A1", {}, "card", "", "", err),
            nullptr, false);
        const json cb = json::parse(
            h.tqm.CardAdd(taskB, "b1", "Card B1", "Body B1", {}, "card", "", "", err),
            nullptr, false);
        Check(ca.value("ok", false) && cb.value("ok", false), "cross-task auto-chain: cards added");

        // CardRun on taskB while taskA is open must be refused when force=false.
        const json blockedB = json::parse(
            h.btm->CardRun(taskB, "", true, 1, false), nullptr, false);
        Check(!blockedB.value("ok", true) &&
                  blockedB.value("error", std::string()).find("waiting for prerequisite task(s)") != std::string::npos,
              "cross-task auto-chain: CardRun(taskB, ready=true, force=false) refused while taskA is open: " +
                  blockedB.dump());

        // Run taskA's card; when taskA succeeds, taskB's card must be auto-launched.
        const json runA = json::parse(
            h.btm->CardRun(taskA, "a1", false, 1, false), nullptr, false);
        Check(runA.value("ok", false), "cross-task auto-chain: taskA card started: " + runA.dump());
        const std::string btA = runA.value("btId", std::string());

        const json waitA = json::parse(h.btm->Wait(btA, 0, 15000), nullptr, false);
        Check(waitA.value("ok", false) && waitA.value("state", std::string()) == "succeeded",
              "cross-task auto-chain: taskA card succeeded: " + waitA.dump());

        const std::string btB = "card-" + taskB + "-b1";
        bool bLaunched = false;
        for (int i = 0; i < 250; ++i) {
            const json getB = json::parse(h.btm->Get(btB), nullptr, false);
            if (getB.value("ok", false)) {
                bLaunched = true;
                break;
            }
            Sleep(20);
        }
        Check(bLaunched, "cross-task auto-chain: taskB card automatically launched via TriggerAutoRun");
        if (bLaunched) {
            const json waitB = json::parse(h.btm->Wait(btB, 0, 15000), nullptr, false);
            Check(waitB.value("ok", false) && waitB.value("state", std::string()) == "succeeded",
                  "cross-task auto-chain: taskB card succeeded: " + waitB.dump());
        }
    }

    // Cross-task failure isolation: when taskA fails, taskB(after=[taskA], afterAutoRun=true) is NOT started.
    {
        TestHarness h;
        std::string err;
        const json failDefaults = {
            {"build", "cmd.exe /c exit 1"},
            {"test", "cmd.exe /c echo TEST_OK"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };
        const json okDefaults = {
            {"build", "cmd.exe /c echo BUILD_OK"},
            {"test", "cmd.exe /c echo TEST_OK"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };

        const json tcA = json::parse(
            h.tqm.TaskCreate("Fail A", "Task A fails", "", "", err, failDefaults.dump()),
            nullptr, false);
        const std::string taskA = tcA.value("id", std::string());
        const json tcB = json::parse(
            h.tqm.TaskCreate("Wait B", "Task B waits", "", "", err, okDefaults.dump(), {taskA}, true),
            nullptr, false);
        const std::string taskB = tcB.value("id", std::string());

        const json ca = json::parse(
            h.tqm.CardAdd(taskA, "a1", "Card A1", "Body A1", {}, "card", "", "", err),
            nullptr, false);
        const json cb = json::parse(
            h.tqm.CardAdd(taskB, "b1", "Card B1", "Body B1", {}, "card", "", "", err),
            nullptr, false);
        Check(ca.value("ok", false) && cb.value("ok", false), "cross-task failure isolation: cards added");
        const std::string dirB = cb.value("directionId", std::string());

        const json runA = json::parse(
            h.btm->CardRun(taskA, "a1", false, 1, false), nullptr, false);
        Check(runA.value("ok", false), "cross-task failure isolation: taskA card started");
        const std::string btA = runA.value("btId", std::string());

        // The failed build reaches the card's gate; the supervisor answers stop, which fails the card.
        const json gateA = json::parse(h.btm->Wait(btA, 0, 15000), nullptr, false);
        Check(gateA.value("ok", false) && gateA.contains("escalation") &&
                  gateA["escalation"].is_object(),
              "cross-task failure isolation: taskA card waits at its gate: " + gateA.dump());
        const json stopA = json::parse(
            h.btm->Resume(btA, "gate", "stop", "The build failed", ""), nullptr, false);
        Check(stopA.value("ok", false),
              "cross-task failure isolation: stop is accepted at the gate: " + stopA.dump());
        const json waitA = json::parse(h.btm->Wait(btA, 0, 15000), nullptr, false);
        Check(waitA.value("ok", false) && waitA.value("state", std::string()) == "failed",
              "cross-task failure isolation: taskA card failed: " + waitA.dump());

        Sleep(200);
        Check(h.tqm.DirectionState(dirB).value("state", std::string()) == "planned",
              "cross-task failure isolation: taskB direction remains planned");
        Check(!json::parse(h.btm->Get("card-" + taskB + "-b1"), nullptr, false).value("ok", false),
              "cross-task failure isolation: taskB BT was never started");
    }

    // Cross-task afterAutoRun=false (--after-planned): taskB is NOT auto-started when taskA succeeds,
    // and CardRun(taskB, ready=true) succeeds manually afterwards.
    {
        TestHarness h;
        std::string err;
        const json cardDefaults = {
            {"build", "cmd.exe /c echo BUILD_OK"},
            {"test", "cmd.exe /c echo TEST_OK"},
            {"cwd", tempDirUtf8},
            {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
            {"escalateFallback", {{"afterSec", 300}}}
        };

        const json tcA = json::parse(
            h.tqm.TaskCreate("Planned A", "Task A", "", "", err, cardDefaults.dump()),
            nullptr, false);
        const std::string taskA = tcA.value("id", std::string());
        const json tcB = json::parse(
            h.tqm.TaskCreate("Planned B", "Task B", "", "", err, cardDefaults.dump(), {taskA}, false),
            nullptr, false);
        const std::string taskB = tcB.value("id", std::string());

        const json ca = json::parse(
            h.tqm.CardAdd(taskA, "a1", "Card A1", "Body A1", {}, "card", "", "", err),
            nullptr, false);
        const json cb = json::parse(
            h.tqm.CardAdd(taskB, "b1", "Card B1", "Body B1", {}, "card", "", "", err),
            nullptr, false);
        Check(ca.value("ok", false) && cb.value("ok", false), "cross-task after-planned: cards added");
        const std::string dirB = cb.value("directionId", std::string());

        const json runA = json::parse(
            h.btm->CardRun(taskA, "a1", false, 1, false), nullptr, false);
        Check(runA.value("ok", false), "cross-task after-planned: taskA card started");
        const json waitA = json::parse(h.btm->Wait(runA.value("btId", std::string()), 0, 15000), nullptr, false);
        Check(waitA.value("ok", false) && waitA.value("state", std::string()) == "succeeded",
              "cross-task after-planned: taskA card succeeded");

        Sleep(200);
        Check(h.tqm.DirectionState(dirB).value("state", std::string()) == "planned",
              "cross-task after-planned: taskB direction stays planned (not auto-started)");

        const json manualB = json::parse(
            h.btm->CardRun(taskB, "", true, 1, false), nullptr, false);
        Check(manualB.value("ok", false) && manualB["started"].is_array() && manualB["started"].size() == 1,
              "cross-task after-planned: manual CardRun(taskB, ready=true) succeeds: " + manualB.dump());
        if (manualB.value("ok", false) && manualB["started"].is_array() && !manualB["started"].empty()) {
            const std::string btB = manualB["started"][0].value("btId", std::string());
            const json waitB = json::parse(h.btm->Wait(btB, 0, 15000), nullptr, false);
            Check(waitB.value("ok", false) && waitB.value("state", std::string()) == "succeeded",
                  "cross-task after-planned: manually started taskB card succeeded");
        }
    }

    RemoveDirRecursive(tempDirW);
    std::printf("%s (%d passed, %d failures)\n", g_failures ? "FAILED" : "ALL PASSED", g_passes, g_failures);
    return g_failures ? 1 : 0;
}
