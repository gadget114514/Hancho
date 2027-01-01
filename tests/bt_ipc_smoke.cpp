// Headless smoke test for BT IPC actions (src/ipc_server.cpp + BtManager + TaskQueueManager + ProcessManager).
// Build: cmake --build build --config Release --target bt_ipc_smoke
// Run:   build\Release\bt_ipc_smoke.exe

#include "bt_manager.h"
#include "common.h"
#include "engine_health.h"
#include "event_schema.h"
#include "ipc_server.h"
#include "ipmsg.h"
#include "ipmsg_handler.h"
#include "worker_engines.h"
#include "llm_stream.h"
#include "nlohmann/json.hpp"
#include "process_manager.h"
#include "remote_client.h"
#include "remote_hosts.h"
#include "remote_ws_test.h"
#include "taskqueue.h"

#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <future>
#include <string>
#include <thread>
#include <vector>

using namespace pc;
using json = nlohmann::json;

namespace {

int g_failures = 0;
int g_passes = 0;

void Check(bool ok, const std::string& msg) {
    if (ok) {
        ++g_passes;
    } else {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", msg.c_str());
    }
}

void RemoveDirRecursive(const std::wstring& dir) {
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            std::wstring full = dir + L"\\" + name;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                RemoveDirRecursive(full);
            } else {
                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

// Stream messages carry the normalized event under "data"; direct callbacks may carry it at top level.
std::string StreamEventKind(const json& doc) {
    if (doc.contains("data") && doc["data"].is_object()) {
        return doc["data"].value("kind", "");
    }
    return doc.value("kind", "");
}

struct IpcTestHarness {
    ProcessManager pm;
    TaskQueueManager tqm;
    std::unique_ptr<BtManager> btm;
    std::unique_ptr<IpcServer> ipc;

    IpcTestHarness() {
        tqm.SetProcessManager(&pm);
        pm.SetProcessFinishedCallback([this](int pid, int exitCode, const std::string& kind) {
            tqm.OnProcessFinished(pid, exitCode, kind);
        });
        btm = std::make_unique<BtManager>(pm, tqm);
        ipc = std::make_unique<IpcServer>(pm, tqm, btm.get());
    }

    ~IpcTestHarness() {
        ipc.reset();
        pm.SetProcessFinishedCallback(nullptr);
        if (btm) {
            btm->Shutdown();
            btm.reset();
        }
        tqm.ShutdownTaskQueueManager();
    }

    json Call(const json& req) {
        std::string raw = ipc->HandleRequestJson(req.dump());
        json parsed = json::parse(raw, nullptr, false);
        if (parsed.is_discarded()) {
            return json{{"ok", false}, {"error", "discarded JSON: " + raw}};
        }
        return parsed;
    }
};

bool WaitForJobState(IpcTestHarness& h, const std::string& jobId, const std::string& targetState, int timeoutMs) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        json rGet = h.Call({{"action", "taskqueue_get"}, {"id", jobId}});
        if (rGet.value("ok", false)) {
            json job = rGet.contains("job") ? rGet["job"] : rGet;
            if (job.value("state", "") == targetState) {
                return true;
            }
        }
        Sleep(25);
    }
    return false;
}

} // namespace

int main() {
    wchar_t tempBase[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempBase);
    std::wstring tempDirW = std::wstring(tempBase) + L"pc_bt_ipc_smoke_" + std::to_wstring(GetCurrentProcessId());
    RemoveDirRecursive(tempDirW);
    CreateDirectoryW(tempDirW.c_str(), nullptr);
    SetDataDirectoryOverride(tempDirW);
    std::string tempDirUtf8 = WideToUtf8(tempDirW);

    {
        IpcTestHarness h;

        // 0. Null BtManager guard on a separate IpcServer without BtManager
        {
            IpcServer noBtIpc(h.pm, h.tqm);
            json r = json::parse(noBtIpc.HandleRequestJson(R"({"action":"bt_list"})"), nullptr, false);
            Check(!r.value("ok", true) && r.value("error", "") == "behavior trees are not available",
                  "IpcServer with null BtManager returns 'behavior trees are not available'");
        }

        // Chat handler jobs: listed by default, never triaged, and run in the folder as named.
        {
            WorkerEngineRegistry engines;
            std::string engineErr;
            Check(engines.LoadFromJson(
                      R"({"engines":{"echo-test":{"command":"cmd /c exit 0"}}})", engineErr),
                  "chat handler: test engine loads: " + engineErr);
            const std::wstring realDir = tempDirW + L"\\ChatReal";
            const std::wstring linkDir = tempDirW + L"\\chat-link";
            CreateDirectoryW(realDir.c_str(), nullptr);
            const std::wstring mk = L"mklink /J \"" + linkDir + L"\" \"" + realDir + L"\" >nul";
            Check(_wsystem(mk.c_str()) == 0, "chat handler: junction created");

            Check(!IpmsgHandlerConfig::FromJson(json::object()).hiddenJobs,
                  "chat handler: hidden_jobs is off by default");
            IpmsgHandlerConfig cfg = IpmsgHandlerConfig::FromJson(
                {{"enabled", true}, {"engine", "echo-test"}, {"cwd", WideToUtf8(linkDir)}});
            IpmsgHandler handler(h.tqm, h.pm, nullptr);
            auto runMessage = [&](uint64_t id, TaskQueueJob& out) {
                handler.Configure(cfg, tempDirUtf8, &engines);
                handler.OnMessage({{"id", id}, {"flow", "in"}, {"audience", "agent"}, {"text", "hi"}});
                const std::string jobId = "chat-" + std::to_string(id);
                for (int i = 0; i < 200; ++i) {
                    if (h.tqm.GetJobSnapshot(jobId, out)) return true;
                    Sleep(25);
                }
                return false;
            };
            TaskQueueJob job;
            Check(runMessage(910001, job), "chat handler: a message becomes a job");
            Check(!job.hidden && !job.directionId.empty(), "chat handler: the job is visible by default");
            Check(job.cwd == WideToUtf8(linkDir),
                  "chat handler: a junction cwd keeps the name it was given: " + job.cwd);
            json dir;
            Check(h.tqm.DirectionGet(job.directionId, dir) && !dir.value("triage", true),
                  "chat handler: the direction is not triaged");

            cfg.hiddenJobs = true;
            TaskQueueJob hiddenJob;
            Check(runMessage(910002, hiddenJob) && hiddenJob.hidden && hiddenJob.directionId.empty(),
                  "chat handler: hidden_jobs hides the job");
            WaitForJobState(h, "chat-910001", "succeeded", 10000);
            WaitForJobState(h, "chat-910002", "succeeded", 10000);
            handler.Stop();
            RemoveDirectoryW(linkDir.c_str());
        }

        // 1. bt_validate (good + bad)
        {
            json goodBt = {
                {"id", "ipc-val-good"},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "job"},
                    {"id", "j1"},
                    {"summary", "Good job"},
                    {"command", "cmd /c exit 0"},
                    {"timeoutSec", 10}
                }}
            };
            json rGood = h.Call({{"action", "bt_validate"}, {"bt", goodBt}});
            Check(rGood.value("ok", false) && rGood.value("valid", false),
                  "bt_validate accepts valid BT definition");

            json badBt = {
                {"id", "ipc-val-bad"},
                {"root", {
                    {"type", "retry"},
                    {"max", 999},
                    {"child", {{"type", "succeed"}}}
                }}
            };
            json rBad = h.Call({{"action", "bt_validate"}, {"bt", badBt}});
            Check(!rBad.value("ok", true) && !rBad.value("valid", true) && !rBad.value("error", "").empty(),
                  "bt_validate rejects invalid retry.max=999");

            json warnBt = {
                {"id", "ipc-val-warn"},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "worker"},
                    {"id", "w"},
                    {"summary", "Warning worker"},
                    {"prompt", "p"},
                    {"timeoutSec", 60}
                }}
            };
            json rWarn = h.Call({{"action", "bt_validate"}, {"bt", warnBt}});
            Check(rWarn.value("ok", false) && rWarn.value("valid", false) &&
                  rWarn.contains("warnings") && rWarn["warnings"].is_array() &&
                  !rWarn["warnings"].empty() &&
                  rWarn["warnings"][0].value("code", "") == "no_hang_watch",
                  "bt_validate returns warnings without failing strict=false");
            json rStrict = h.Call({{"action", "bt_validate"}, {"bt", warnBt}, {"strict", true}});
            Check(!rStrict.value("ok", true) && !rStrict.value("valid", true) &&
                  rStrict.value("error", "").find("no_hang_watch") != std::string::npos,
                  "bt_validate strict=true turns warnings into errors");
        }

        // 1b. bt_start starts even with warnings and reports them; paused so no job is launched.
        {
            json warnBt = {
                {"id", "ipc-warn-start"},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "worker"},
                    {"id", "w"},
                    {"summary", "Warning worker"},
                    {"prompt", "p"},
                    {"timeoutSec", 60}
                }}
            };
            json rStart = h.Call({{"action", "bt_start"}, {"bt", warnBt}, {"paused", true}});
            Check(rStart.value("ok", false) && rStart.contains("warnings") &&
                  rStart["warnings"].is_array() && !rStart["warnings"].empty(),
                  "bt_start succeeds and includes warnings in its response");
            json rCancel = h.Call({{"action", "bt_cancel"}, {"id", "ipc-warn-start"}});
            Check(rCancel.value("ok", false), "bt_cancel cleans up the warning-start tree");
        }

        // 2. bt_start of a two-job BT (cmd /c exit 0), bt_wait until finished, bt_get compact, bt_list
        {
            json twoJobBt = {
                {"id", "ipc-two-jobs"},
                {"summary", "Two job IPC test"},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "sequence"},
                    {"children", json::array({
                        {
                            {"type", "job"},
                            {"id", "job_a"},
                            {"summary", "First job"},
                            {"command", "cmd /c ping -n 3 127.0.0.1 >nul"},
                            {"timeoutSec", 30}
                        },
                        {
                            {"type", "job"},
                            {"id", "job_b"},
                            {"summary", "Second job"},
                            {"command", "cmd /c exit 0"},
                            {"timeoutSec", 30}
                        }
                    })}
                }}
            };

            json rStart = h.Call({{"action", "bt_start"}, {"bt", twoJobBt}});
            Check(rStart.value("ok", false) && rStart.value("id", "") == "ipc-two-jobs" &&
                      !rStart.contains("tree") && rStart.contains("compact") && rStart.contains("version"),
                  "bt_start registers and starts ipc-two-jobs");

            // While job_a runs, job_b is an idle BT leaf: it must appear as a provisional row
            // and its estimate must count toward the remaining time.
            json rPlanned = h.Call({{"action", "taskqueue_list"}, {"include_planned", true}});
            bool foundPlanned = false, plannedIsVirtual = false;
            if (rPlanned["jobs"].is_array()) {
                for (const auto& job : rPlanned["jobs"]) {
                    if (job.value("id", "") == "btplan:ipc-two-jobs-job_b-1") {
                        foundPlanned = true;
                        plannedIsVirtual = job.value("virtual", false) && job.value("state", "") == "planned";
                    }
                }
            }
            Check(foundPlanned, "taskqueue_list include_planned shows the idle BT job");
            Check(plannedIsVirtual, "planned BT row is marked virtual/planned");

            json rPlanCounts = h.Call({{"action", "taskqueue_counts"}});
            Check(rPlanCounts.value("bt_planned", 0) >= 1, "taskqueue_counts includes planned BT rows");
            Check(rPlanCounts.value("sum_remaining_sec", -1) >= 30,
                  "taskqueue_counts adds BT estimates to the remaining time");

            json rWait = h.Call({{"action", "bt_wait"}, {"id", "ipc-two-jobs"}, {"sinceVersion", 0}, {"timeoutMs", 15000}});
            Check(rWait.value("ok", false) && rWait.value("state", "") == "succeeded",
                  "bt_wait finishes ipc-two-jobs with state=succeeded (got " + rWait.value("state", "") + ")");

            json rWaitCompact = h.Call({{"action", "bt_wait"}, {"id", "ipc-two-jobs"}, {"sinceVersion", 0}, {"timeoutMs", 1000}, {"compact", true}});
            Check(rWaitCompact.value("ok", false) && !rWaitCompact.contains("tree") && rWaitCompact.contains("compact"),
                  "bt_wait with compact:true omits tree and includes compact summary");

            json rGetCompact = h.Call({{"action", "bt_get"}, {"id", "ipc-two-jobs"}, {"compact", true}});
            std::string compactStr = rGetCompact.value("compact", "");
            Check(rGetCompact.value("ok", false) && !rGetCompact.contains("tree") &&
                  compactStr.find("[succeeded] ipc-two-jobs") != std::string::npos &&
                  compactStr.find("[succeeded] exec job_a") != std::string::npos &&
                  compactStr.find("[succeeded] exec job_b") != std::string::npos,
                  "bt_get compact includes one-line-per-node compact representation");

            json rList = h.Call({{"action", "bt_list"}});
            bool foundInList = false;
            if (rList.value("ok", false) && rList["trees"].is_array()) {
                for (const auto& item : rList["trees"]) {
                    if (item.value("id", "") == "ipc-two-jobs" && item.value("state", "") == "succeeded") {
                        foundInList = true;
                    }
                }
            }
            Check(foundInList, "bt_list includes ipc-two-jobs with state=succeeded");

            json rDoneCounts = h.Call({{"action", "taskqueue_counts"}});
            Check(rDoneCounts.value("bt_planned", -1) == 0,
                  "planned BT rows disappear when the tree finishes");
        }

        // 3. escalate answered with bt_resume (and missing rationale rejected)
        {
            json escBt = {
                {"id", "ipc-escalate"},
                {"intent", "Verify escalation over IPC"},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "sequence"},
                    {"children", json::array({
                        {
                            {"type", "escalate"},
                            {"id", "ask_llm"},
                            {"question", "Continue or stop?"},
                            {"expect", json::array({"continue", "stop"})},
                            {"timeoutSec", 300}
                        },
                        {
                            {"type", "if"},
                            {"cond", {{"type", "var"}, {"name", "ask_llm.answer"}, {"eq", "continue"}}},
                            {"then", {
                                {"type", "job"},
                                {"id", "post_esc"},
                                {"summary", "Post escalation job"},
                                {"command", "cmd /c exit 0"},
                                {"timeoutSec", 30}
                            }},
                            {"else", {{"type", "fail"}, {"detail", "stopped"}}}
                        }
                    })}
                }}
            };

            h.Call({{"action", "bt_start"}, {"bt", escBt}});
            json rWaitEsc = h.Call({{"action", "bt_wait"}, {"id", "ipc-escalate"}, {"sinceVersion", 0}, {"timeoutMs", 5000}});
            Check(rWaitEsc.value("ok", false) && rWaitEsc.value("state", "") == "waitForLLM(SV)" &&
                  rWaitEsc.contains("escalation"),
                  "bt_wait returns waitingForLlm and escalation packet");

            // A waitingForLlm tree must stay visible in the task list, including when the
            // caller asks for the colloquial "waiting" state rather than the exact state name.
            auto hasWaitingGroup = [&](const char* stateFilter) {
                json req = {{"action", "taskqueue_list"}, {"include_planned", true}};
                if (stateFilter && *stateFilter) req["state"] = stateFilter;
                json resp = h.Call(req);
                if (!resp.value("ok", false) || !resp.contains("jobs") || !resp["jobs"].is_array()) return false;
                for (const auto& job : resp["jobs"]) {
                    if (job.value("id", "").rfind("direction:", 0) == 0 &&
                        job.contains("group") && job["group"].is_object() &&
                        job["group"].value("id", "") == "ipc-escalate" &&
                        job.value("state", "") == "waitForLLM(SV)" && job.value("virtual", false)) return true;
                }
                return false;
            };
            Check(hasWaitingGroup(nullptr),
                  "taskqueue_list shows the waitingForLlm direction row without a state filter");
            Check(hasWaitingGroup("waitingForLlm"),
                  "taskqueue_list shows the waitingForLlm direction row with state=waitingForLlm");
            Check(hasWaitingGroup("waiting"),
                  "taskqueue_list shows the waitingForLlm direction row with the state=waiting alias");

            {
                json resp = h.Call({{"action", "taskqueue_list"}, {"include_planned", true}});
                bool foundStart = false;
                if (resp.value("ok", false) && resp.contains("jobs") && resp["jobs"].is_array()) {
                    for (const auto& job : resp["jobs"]) {
                        if (job.value("id", "").rfind("direction:", 0) != 0) continue;
                        if (!job.contains("group") || !job["group"].is_object() ||
                            job["group"].value("id", "") != "ipc-escalate") continue;
                        const std::string start = job.value("start_time", "");
                        foundStart = !start.empty() && start != "1970-01-01 00:00:00";
                    }
                }
                Check(foundStart, "taskqueue_list direction row carries the BT start time");
            }

            // Missing rationale must be rejected
            json rNoRat = h.Call({
                {"action", "bt_resume"},
                {"id", "ipc-escalate"},
                {"node", "ask_llm"},
                {"answer", "continue"},
                {"rationale", ""}
            });
            Check(!rNoRat.value("ok", true),
                  "bt_resume with empty rationale is rejected");

            // Valid resume with rationale
            json rResume = h.Call({
                {"action", "bt_resume"},
                {"id", "ipc-escalate"},
                {"node", "ask_llm"},
                {"answer", "continue"},
                {"rationale", "Checks passed, continuing"},
                {"vars", {{"reviewer", "smoke"}}}
            });
            Check(rResume.value("ok", false),
                  "bt_resume with valid answer and rationale succeeds");

            json rWaitDone = h.Call({{"action", "bt_wait"}, {"id", "ipc-escalate"}, {"sinceVersion", 0}, {"timeoutMs", 15000}});
            Check(rWaitDone.value("ok", false) && rWaitDone.value("state", "") == "succeeded",
                  "ipc-escalate completes with state=succeeded after bt_resume");
        }

        // 4, 7, & 8. Failure -> taskqueue_retry routes to bt_retry -> bt_update of non-running node -> bt_retry succeeds
        {
            json failUpdateBt = {
                {"id", "ipc-fail-update-retry"},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "sequence"},
                    {"children", json::array({
                        {
                            {"type", "job"},
                            {"id", "step_ok"},
                            {"summary", "Initial ok step"},
                            {"command", "cmd /c exit 0"},
                            {"timeoutSec", 30}
                        },
                        {
                            {"type", "job"},
                            {"id", "step_broken"},
                            {"summary", "Initially broken step"},
                            {"command", "cmd /c exit 1"},
                            {"timeoutSec", 30}
                        }
                    })}
                }}
            };

            h.Call({{"action", "bt_start"}, {"bt", failUpdateBt}});
            json rFail = h.Call({{"action", "bt_wait"}, {"id", "ipc-fail-update-retry"}, {"sinceVersion", 0}, {"timeoutMs", 15000}});
            Check(rFail.value("ok", false) && rFail.value("state", "") == "failed",
                  "ipc-fail-update-retry fails on step_broken");

            // External taskqueue_retry on a BT job now routes to the tree (bt_retry) instead of
            // rejecting it, so the caller does not have to know it is tree-owned.
            json rTqRetry = h.Call({
                {"action", "taskqueue_retry"},
                {"id", "ipc-fail-update-retry-step_broken-1"}
            });
            Check(rTqRetry.value("ok", false),
                  "taskqueue_retry of a BT job routes to bt_retry");
            std::string retryState;
            for (int i = 0; i < 200; ++i) {
                json g = h.Call({{"action", "bt_get"}, {"id", "ipc-fail-update-retry"}, {"compact", true}});
                retryState = g.value("state", "");
                if (retryState == "succeeded" || retryState == "failed" || retryState == "cancelled") break;
                Sleep(50);
            }
            Check(retryState == "failed", "the auto-routed retry fails again on the broken step");

            // Shape-changing bt_update (changing type) must be rejected
            json rBadShape = h.Call({
                {"action", "bt_update"},
                {"id", "ipc-fail-update-retry"},
                {"node", "step_broken"},
                {"bt", {{"id", "step_broken"}, {"type", "succeed"}}}
            });
            Check(!rBadShape.value("ok", true),
                  "bt_update changing node type is rejected");

            // Valid bt_update of non-running node step_broken to exit 0
            json rUpdate = h.Call({
                {"action", "bt_update"},
                {"id", "ipc-fail-update-retry"},
                {"node", "step_broken"},
                {"bt", {
                    {"id", "step_broken"},
                    {"type", "job"},
                    {"summary", "Fixed step"},
                    {"command", "cmd /c exit 0"},
                    {"timeoutSec", 30}
                }}
            });
            json gUpdated = h.Call({{"action", "bt_get"}, {"id", "ipc-fail-update-retry"}});
            Check(rUpdate.value("ok", false) && !rUpdate.contains("tree") &&
                  gUpdated["tree"]["root"]["children"][1].value("command", "") == "cmd /c exit 0",
                  "bt_update replaces command of non-running node step_broken");

            // Now bt_retry from step_broken
            json rRetry = h.Call({
                {"action", "bt_retry"},
                {"id", "ipc-fail-update-retry"},
                {"from", "step_broken"},
                {"resetCounters", false}
            });
            Check(rRetry.value("ok", false),
                  "bt_retry from step_broken succeeds");

            json rRetryDone = h.Call({{"action", "bt_wait"}, {"id", "ipc-fail-update-retry"}, {"sinceVersion", 0}, {"timeoutMs", 15000}});
            Check(rRetryDone.value("ok", false) && rRetryDone.value("state", "") == "succeeded",
                  "ipc-fail-update-retry succeeds after bt_update + bt_retry");
        }

        // 5 & 6. bt_pause and bt_cancel (plus rejecting bt_update on a running node)
        {
            json longBt = {
                {"id", "ipc-pause-cancel"},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "wait"},
                    {"id", "hold_wait"},
                    {"sec", 60}
                }}
            };

            h.Call({{"action", "bt_start"}, {"bt", longBt}});

            // Updating a running node must be rejected
            json rUpdRunning = h.Call({
                {"action", "bt_update"},
                {"id", "ipc-pause-cancel"},
                {"node", "hold_wait"},
                {"bt", {{"id", "hold_wait"}, {"type", "wait"}, {"sec", 5}}}
            });
            Check(!rUpdRunning.value("ok", true),
                  "bt_update on a running node is rejected");

            json rPause = h.Call({{"action", "bt_pause"}, {"id", "ipc-pause-cancel"}, {"paused", true}});
            Check(rPause.value("ok", false) && rPause.value("state", "") == "paused",
                  "bt_pause(paused=true) sets state to paused");

            json rUnpause = h.Call({{"action", "bt_pause"}, {"id", "ipc-pause-cancel"}, {"paused", false}});
            Check(rUnpause.value("ok", false) && rUnpause.value("state", "") == "running",
                  "bt_pause(paused=false) resumes state to running");

            json rCancel = h.Call({{"action", "bt_cancel"}, {"id", "ipc-pause-cancel"}});
            Check(rCancel.value("ok", false) && rCancel.value("state", "") == "cancelled",
                  "bt_cancel sets state to cancelled");
        }

        // 6b. taskqueue_changes virtual rows are cached by BT state revision: repeated polls
        //     with virtual_since return an empty delta when unchanged, and a BT state change
        //     (pause/cancel) is reflected immediately.
        {
            const std::string virtBtId = "ipc-virtual-cache";
            json virtBt = {
                {"id", virtBtId},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "wait"},
                    {"id", "hold"},
                    {"sec", 120}
                }}
            };
            json rStart = h.Call({{"action", "bt_start"}, {"bt", virtBt}});
            Check(rStart.value("ok", false), "virtual cache: bt_start ok");
            const std::string dirId = rStart.value("directionId", "");

            json first = h.Call({{"action", "taskqueue_changes"}, {"since", 0}, {"virtual_since", 0}});
            const uint64_t tqRev = first.value("rev", uint64_t(0));
            uint64_t vRev = 0;
            bool hasRow = false;
            if (first.value("ok", false) && first.contains("virtual") && first["virtual"].is_object()) {
                vRev = first["virtual"].value("rev", uint64_t(0));
                for (const auto& row : first["virtual"]["rows"]) {
                    if (!row.is_object()) continue;
                    if (!dirId.empty() && row.value("direction_id", "") == dirId) hasRow = true;
                    if (row.contains("group") && row["group"].is_object() &&
                        row["group"].value("id", "") == virtBtId) hasRow = true;
                }
            }
            Check(first.value("ok", false) && first.contains("virtual") && vRev > 0 && hasRow,
                  "virtual cache: initial taskqueue_changes returns the BT virtual row");

            json unchanged = h.Call({{"action", "taskqueue_changes"}, {"since", tqRev},
                                     {"virtual_since", vRev}});
            bool unchangedEmpty = false;
            if (unchanged.value("ok", false) && unchanged.contains("virtual") &&
                unchanged["virtual"].is_object()) {
                unchangedEmpty = unchanged["virtual"].value("rev", uint64_t(0)) == vRev &&
                                 unchanged["virtual"]["rows"].empty() &&
                                 unchanged["virtual"]["removed"].empty();
            }
            Check(unchangedEmpty,
                  "virtual cache: unchanged poll returns empty virtual.rows and same rev");

            json rPause = h.Call({{"action", "bt_pause"}, {"id", virtBtId}, {"paused", true}});
            Check(rPause.value("ok", false), "virtual cache: bt_pause ok");
            json afterPause = h.Call({{"action", "taskqueue_changes"}, {"since", tqRev},
                                      {"virtual_since", vRev}});
            uint64_t vRevPaused = 0;
            bool pausedRow = false;
            if (afterPause.value("ok", false) && afterPause.contains("virtual") &&
                afterPause["virtual"].is_object()) {
                vRevPaused = afterPause["virtual"].value("rev", uint64_t(0));
                for (const auto& row : afterPause["virtual"]["rows"]) {
                    if (!row.is_object()) continue;
                    const bool ours = (!dirId.empty() && row.value("direction_id", "") == dirId) ||
                                      (row.contains("group") && row["group"].is_object() &&
                                       row["group"].value("id", "") == virtBtId);
                    if (ours && row.value("state", "") == "paused") pausedRow = true;
                }
            }
            Check(afterPause.value("ok", false) && vRevPaused > vRev && pausedRow,
                  "virtual cache: pause immediately emits the updated virtual row");

            json unchangedPaused = h.Call({{"action", "taskqueue_changes"}, {"since", tqRev},
                                           {"virtual_since", vRevPaused}});
            bool unchangedPausedEmpty = unchangedPaused.value("ok", false) &&
                                        unchangedPaused.contains("virtual") &&
                                        unchangedPaused["virtual"].is_object() &&
                                        unchangedPaused["virtual"]["rows"].empty() &&
                                        unchangedPaused["virtual"]["removed"].empty();
            Check(unchangedPausedEmpty,
                  "virtual cache: repeated poll after pause returns empty virtual delta");

            json rCancel = h.Call({{"action", "bt_cancel"}, {"id", virtBtId}});
            Check(rCancel.value("ok", false), "virtual cache: bt_cancel ok");
            json afterCancel = h.Call({{"action", "taskqueue_changes"}, {"since", tqRev},
                                       {"virtual_since", vRevPaused}});
            uint64_t vRevCancelled = 0;
            bool cancelEmittedChange = false;
            if (afterCancel.value("ok", false) && afterCancel.contains("virtual") &&
                afterCancel["virtual"].is_object()) {
                vRevCancelled = afterCancel["virtual"].value("rev", uint64_t(0));
                cancelEmittedChange = !afterCancel["virtual"]["rows"].empty() ||
                                      !afterCancel["virtual"]["removed"].empty();
            }
            Check(afterCancel.value("ok", false) && vRevCancelled > vRevPaused && cancelEmittedChange,
                  "virtual cache: cancel immediately emits a virtual row update or removal");
        }

        // 7. A finished BT started again under the same id gets fresh job ids (the old jobs are
        //    still in the queue), and a plain job does not set ${<id>.result}.
        {
            json reuseBt = {
                {"id", "ipc-reuse"},
                {"cwd", tempDirUtf8},
                {"root", {
                    {"type", "job"},
                    {"id", "only"},
                    {"summary", "Reused job"},
                    {"command", "cmd /c echo hello"},
                    {"timeoutSec", 30}
                }}
            };
            auto runToEnd = [&](const char* label) {
                json r = h.Call({{"action", "bt_start"}, {"bt", reuseBt}});
                Check(r.value("ok", false), std::string(label) + ": bt_start ok");
                std::string state;
                int64_t since = 0;
                DWORD deadline = GetTickCount() + 15000;
                while (GetTickCount() < deadline) {
                    json w = h.Call({{"action", "bt_wait"}, {"id", "ipc-reuse"}, {"sinceVersion", since}, {"timeoutMs", 3000}});
                    state = w.value("state", "");
                    since = w.value("version", since);
                    if (state == "succeeded" || state == "failed" || state == "cancelled") break;
                }
                return state;
            };

            Check(runToEnd("first run") == "succeeded", "first run of ipc-reuse succeeds");
            json g1 = h.Call({{"action", "bt_get"}, {"id", "ipc-reuse"}});
            json vars1 = g1.contains("tree") ? g1["tree"].value("vars", json::object()) : json::object();
            Check(!vars1.contains("only.result"), "a plain job does not set ${only.result}: " + vars1.dump());

            Check(runToEnd("second run") == "succeeded",
                  "second run of ipc-reuse succeeds even though job ipc-reuse-only-1 is still queued");
            TaskQueueJob reused;
            Check(h.tqm.GetJobSnapshot("ipc-reuse-only-1-r2", reused) && reused.bt.id == "ipc-reuse" &&
                      reused.state == "succeeded",
                  "second run's job got the id ipc-reuse-only-1-r2");
        }

        // 12. get_agent_stream returns hancho.event/1 for schema=v1 (the MCP default) and the legacy
        // shape when asked explicitly, so both stay available during the migration.
        {
            std::wstring batW = tempDirW + L"\\v1_stream.bat";
            WriteFileAtomicWide(batW,
                "@echo off\r\n"
                "echo {\"type\":\"assistant\",\"message\":{\"id\":\"m1\",\"model\":\"claude-test\","
                "\"content\":[{\"type\":\"text\",\"text\":\"hello v1\"}]}}\r\n");
            json start = h.Call({{"action", "start"},
                                 {"cmd", QuoteCommandArg(WideToUtf8(batW))},
                                 {"name", "v1_stream"},
                                 {"agent_type", "claude"},
                                 {"json_stream", true},
                                 {"wait", true},
                                 {"wait_ms", 15000}});
            Check(start.value("ok", false), "start a json-stream process for the v1 IPC test");
            int id = start.value("id", 0);
            if (id > 0) {
                json v1 = h.Call({{"action", "get_agent_stream"}, {"id", id}, {"schema", "v1"}, {"tail", 0}});
                Check(v1.value("ok", false) && v1.value("schema", "") == "hancho.event/1" &&
                          v1.value("engine", "") == "claude" && v1.value("agent_type", "") == "claude" &&
                          v1.contains("events") && v1["events"].is_array() && !v1["events"].empty() &&
                          v1["events"][0].value("kind", "") == "message",
                      "IPC get_agent_stream schema=v1 returns hancho.event/1 events and engine/agent_type");

                json st = h.Call({{"action", "get_agent_state"}, {"id", id}});
                Check(st.value("ok", false) && st.value("engine", "") == "claude" &&
                          st.value("agent_type", "") == "claude",
                      "IPC get_agent_state returns both engine and agent_type");

                json legacy = h.Call({{"action", "get_agent_stream"}, {"id", id}, {"schema", "legacy"}, {"tail", 0}});
                Check(legacy.value("ok", false) && legacy.value("schema", "") != "hancho.event/1",
                      "IPC get_agent_stream schema=legacy still returns the old shape");
            }

            // 103-7: starting with "engine" parameter works identically to "agent_type".
            json startEng = h.Call({{"action", "start"},
                                    {"cmd", QuoteCommandArg(WideToUtf8(batW))},
                                    {"name", "v1_stream_engine"},
                                    {"engine", "claude"},
                                    {"json_stream", true},
                                    {"wait", true},
                                    {"wait_ms", 15000}});
            Check(startEng.value("ok", false), "start with engine parameter succeeds");
            int engId = startEng.value("id", 0);
            if (engId > 0) {
                json stEng = h.Call({{"action", "get_agent_state"}, {"id", engId}});
                Check(stEng.value("ok", false) && stEng.value("engine", "") == "claude" &&
                          stEng.value("agent_type", "") == "claude",
                      "103-7: get_agent_state returns engine=claude when started with engine param");
            }
        }

        // 13. get_usage_daily (U1) and get_usage_history (U0)
        {
            SetDailyUsagePersistence(true);
            SetUsageHistoryPersistence(true);

            std::tm tmNov10 = {};
            tmNov10.tm_year = 2026 - 1900;
            tmNov10.tm_mon = 10; // November (0-based)
            tmNov10.tm_mday = 10;
            tmNov10.tm_hour = 12;
            int64_t epochNov10 = static_cast<int64_t>(std::mktime(&tmNov10));

            // Record Point 1: Nov 10, claude, opus
            LlmUsagePoint ptClaude1;
            ptClaude1.agentType = "claude";
            ptClaude1.model = "claude-opus-5-5";
            ptClaude1.inputTokens = 1000;
            ptClaude1.outputTokens = 200;
            ptClaude1.thinkingTokens = 150;
            ptClaude1.cacheReadTokens = 500;
            ptClaude1.totalTokens = 1850;
            ptClaude1.costUsd = 0.04;
            RecordLlmUsagePoint(epochNov10, ptClaude1);

            // Record Point 2: Nov 10 (+1h), claude, opus (same day, same engine, same model -> sums deltas)
            LlmUsagePoint ptClaude2;
            ptClaude2.agentType = "claude";
            ptClaude2.model = "claude-opus-5-5";
            ptClaude2.inputTokens = 500;
            ptClaude2.totalTokens = 500;
            ptClaude2.costUsd = 0.01;
            RecordLlmUsagePoint(epochNov10 + 3600, ptClaude2);

            // Record Point 3: Nov 10 (+2h), agy, gemini (same day, different engine)
            LlmUsagePoint ptAgy;
            ptAgy.agentType = "agy";
            ptAgy.model = "gemini-1.5-pro";
            ptAgy.inputTokens = 2000;
            ptAgy.outputTokens = 1000;
            ptAgy.totalTokens = 3000;
            ptAgy.costUsd = 0.0;
            RecordLlmUsagePoint(epochNov10 + 7200, ptAgy);

            // Record Point 4: Nov 11, claude, sonnet (next day)
            int64_t epochNov11 = epochNov10 + 86400;
            LlmUsagePoint ptNov11;
            ptNov11.agentType = "claude";
            ptNov11.model = "claude-3-7-sonnet";
            ptNov11.inputTokens = 800;
            ptNov11.outputTokens = 200;
            ptNov11.totalTokens = 1000;
            ptNov11.costUsd = 0.02;
            RecordLlmUsagePoint(epochNov11, ptNov11);

            // 13a: IPC get_usage_history (U0 raw points) still works alongside U1
            json histResp = h.Call({{"action", "get_usage_history"}, {"since_sec", 7 * 86400}});
            Check(histResp.value("ok", false), "IPC get_usage_history returns ok == true");
            Check(histResp.contains("points") && histResp["points"].is_array(), "IPC get_usage_history returns points array");

            // 13b: IPC get_usage_daily (default / all records)
            json dailyAll = h.Call({{"action", "get_usage_daily"}});
            Check(dailyAll.value("ok", false), "IPC get_usage_daily default returns ok == true");
            Check(dailyAll.contains("records") && dailyAll["records"].is_array(), "IPC get_usage_daily returns records array");
            Check(dailyAll["records"].size() == 3, "IPC get_usage_daily records size is 3 (2 on Nov 10, 1 on Nov 11)");
            Check(dailyAll.contains("totals"), "IPC get_usage_daily returns totals");
            Check(dailyAll["totals"].value("totalTokens", (uint64_t)0) == 6350, "IPC get_usage_daily totals.totalTokens is 6350 (2350 + 3000 + 1000)");
            Check(dailyAll["totals"].value("runs", (uint64_t)0) == 4, "IPC get_usage_daily totals.runs is 4");

            // 13c: IPC get_usage_daily - 当日の内訳 (breakdown for a single date)
            json dailyNov10 = h.Call({{"action", "get_usage_daily"}, {"date", "2026-11-10"}});
            Check(dailyNov10.value("ok", false), "IPC get_usage_daily for date 2026-11-10 returns ok == true");
            Check(dailyNov10["records"].size() == 2, "IPC get_usage_daily for 2026-11-10 has exactly 2 breakdown records (claude and agy)");
            Check(dailyNov10["totals"].value("totalTokens", (uint64_t)0) == 5350, "IPC get_usage_daily Nov 10 total tokens is 5350 (2350 + 3000)");
            Check(dailyNov10["totals"].value("runs", (uint64_t)0) == 3, "IPC get_usage_daily Nov 10 runs is 3");

            // 13d: IPC get_usage_daily - 月内の合計 (month total via groupBy: "month" or date range)
            json dailyMonth = h.Call({{"action", "get_usage_daily"}, {"since", "2026-11"}, {"until", "2026-11"}, {"groupBy", "month"}});
            Check(dailyMonth.value("ok", false), "IPC get_usage_daily groupBy month returns ok == true");
            Check(dailyMonth.contains("groups") && dailyMonth["groups"].size() == 1, "IPC get_usage_daily groupBy month returns 1 group for 2026-11");
            if (dailyMonth["groups"].size() == 1) {
                Check(dailyMonth["groups"][0].value("key", "") == "2026-11", "month group key is 2026-11");
                Check(dailyMonth["groups"][0].value("totalTokens", (uint64_t)0) == 6350, "month group totalTokens is 6350");
                Check(dailyMonth["groups"][0].value("runs", (uint64_t)0) == 4, "month group runs is 4");
            }
            Check(dailyMonth["totals"].value("totalTokens", (uint64_t)0) == 6350, "IPC get_usage_daily month query totals match");

            // 13e: IPC get_usage_daily groupBy engine
            json dailyEngine = h.Call({{"action", "get_usage_daily"}, {"groupBy", "engine"}});
            Check(dailyEngine.value("ok", false), "IPC get_usage_daily groupBy engine returns ok == true");
            Check(dailyEngine["groups"].size() == 2, "IPC get_usage_daily groupBy engine has 2 groups (agy and claude)");

            // 13f: IPC get_usage_daily invalid groupBy
            json dailyBad = h.Call({{"action", "get_usage_daily"}, {"groupBy", "invalid_dimension"}});
            Check(!dailyBad.value("ok", true), "IPC get_usage_daily invalid groupBy returns ok == false");
            Check(!dailyBad.value("error", "").empty(), "IPC get_usage_daily invalid groupBy returns error string");

            SetDailyUsagePersistence(false);
            SetUsageHistoryPersistence(false);
        }

        // 14. WebSocket 1 本での複数要求と要求 id 照合 (058-1-ws-multiplex)
        {
            remote::RemoteListener listener;
            listener.SetHandler([&h](const std::string& reqJson, const std::string& /*peer*/) {
                return h.ipc->HandleRequestJson(reqJson);
            });

            std::string startErr;
            bool started = listener.Start("127.0.0.1", 0, "", startErr);
            Check(started, "RemoteListener dynamic port start: " + startErr);
            Check(listener.Running(), "RemoteListener is running");
            std::string endpoint = listener.Endpoint();
            Check(!endpoint.empty(), "RemoteListener endpoint is non-empty (" + endpoint + ")");

            if (started) {
                // 14a. 1 接続で順次複数の要求を送り、要求 id が正しく照合されることを確認
                remote::WebSocketClient client;
                std::string connectErr;
                bool connected = client.Connect(endpoint, "", 5000, &connectErr);
                Check(connected, "WebSocketClient connected: " + connectErr);
                Check(client.IsConnected(), "WebSocketClient reports connected");

                // Request 1: string req_id
                std::string resp1, err1;
                bool ok1 = client.SendRequest("{\"action\":\"ping\",\"req_id\":\"seq-alpha\"}", resp1, err1, 5000);
                Check(ok1, "SendRequest 1 succeeded: " + err1);
                json doc1 = json::parse(resp1, nullptr, false);
                Check(doc1.is_object() && doc1.value("ok", false), "Response 1 ok is true");
                Check(doc1.value("req_id", "") == "seq-alpha", "Response 1 req_id matches 'seq-alpha'");

                // Request 2: integer req_id
                std::string resp2, err2;
                bool ok2 = client.SendRequest("{\"action\":\"gui_status\",\"req_id\":8888}", resp2, err2, 5000);
                Check(ok2, "SendRequest 2 succeeded: " + err2);
                json doc2 = json::parse(resp2, nullptr, false);
                Check(doc2.is_object() && doc2.value("ok", false), "Response 2 ok is true");
                Check(doc2.value("req_id", 0) == 8888, "Response 2 req_id matches 8888");

                // Request 3: requestId (camelCase)
                std::string resp3, err3;
                bool ok3 = client.SendRequest("{\"action\":\"ping\",\"requestId\":\"camel-req-3\"}", resp3, err3, 5000);
                Check(ok3, "SendRequest 3 succeeded: " + err3);
                json doc3 = json::parse(resp3, nullptr, false);
                Check(doc3.is_object() && doc3.value("requestId", "") == "camel-req-3", "Response 3 requestId matches");

                // Request 4: request_id (snake_case)
                std::string resp4, err4;
                bool ok4 = client.SendRequest("{\"action\":\"ping\",\"request_id\":\"snake_req_4\"}", resp4, err4, 5000);
                Check(ok4, "SendRequest 4 succeeded: " + err4);
                json doc4 = json::parse(resp4, nullptr, false);
                Check(doc4.is_object() && doc4.value("request_id", "") == "snake_req_4", "Response 4 request_id matches");

                // Request 5: id (string field)
                std::string resp5, err5;
                bool ok5 = client.SendRequest("{\"action\":\"ping\",\"id\":\"str-id-5\"}", resp5, err5, 5000);
                Check(ok5, "SendRequest 5 succeeded: " + err5);
                json doc5 = json::parse(resp5, nullptr, false);
                Check(doc5.is_object() && doc5.value("id", "") == "str-id-5", "Response 5 id matches");

                // Request 6: auto-assigned req_id
                std::string resp6, err6;
                bool ok6 = client.SendRequest("{\"action\":\"ping\"}", resp6, err6, 5000);
                Check(ok6, "SendRequest 6 succeeded (auto-assigned req_id): " + err6);
                json doc6 = json::parse(resp6, nullptr, false);
                Check(doc6.is_object() && doc6.value("ok", false), "Response 6 ok is true");
                Check(doc6.contains("req_id") && !doc6.value("req_id", "").empty(), "Response 6 has auto-assigned req_id");

                // All sequential requests were sent over the same connection
                Check(client.IsConnected(), "WebSocket connection remained open across all requests");

                // 14b. 1 接続で同時に複数の要求を出し、応答を要求 id で突き合わせられる（並行要求）
                constexpr int kConcurrentThreads = 8;
                std::vector<std::thread> threads;
                std::vector<std::string> responses(kConcurrentThreads);
                std::vector<std::string> errors(kConcurrentThreads);
                std::vector<bool> successes(kConcurrentThreads, false);

                for (int i = 0; i < kConcurrentThreads; ++i) {
                    threads.emplace_back([&client, &responses, &errors, &successes, i]() {
                        std::string reqId = "concurrent-" + std::to_string(i);
                        json req = {{"action", "ping"}, {"req_id", reqId}};
                        successes[i] = client.SendRequest(req.dump(), responses[i], errors[i], 10000);
                    });
                }

                for (auto& t : threads) {
                    if (t.joinable()) t.join();
                }

                bool allConcurrentOk = true;
                for (int i = 0; i < kConcurrentThreads; ++i) {
                    if (!successes[i]) {
                        allConcurrentOk = false;
                        Check(false, "Concurrent thread " + std::to_string(i) + " failed: " + errors[i]);
                    } else {
                        json respDoc = json::parse(responses[i], nullptr, false);
                        std::string expectedId = "concurrent-" + std::to_string(i);
                        if (!respDoc.is_object() || !respDoc.value("ok", false) || respDoc.value("req_id", "") != expectedId) {
                            allConcurrentOk = false;
                            Check(false, "Concurrent response mismatch for thread " + std::to_string(i));
                        }
                    }
                }
                Check(allConcurrentOk, "All " + std::to_string(kConcurrentThreads) + " simultaneous requests matched by req_id");

                // 14c. Pipelined / pooled multiplexed requests through WebSocketRequest / CallHost
                std::string poolResp1, poolErr1;
                bool pOk1 = remote::WebSocketRequest(endpoint, "", "{\"action\":\"ping\",\"req_id\":\"pool-1\"}", poolResp1, poolErr1, 5000);
                Check(pOk1, "Pooled WebSocketRequest 1 succeeded: " + poolErr1);
                json pDoc1 = json::parse(poolResp1, nullptr, false);
                Check(pDoc1.is_object() && pDoc1.value("req_id", "") == "pool-1", "Pooled request 1 matched req_id");

                std::string poolResp2, poolErr2;
                bool pOk2 = remote::WebSocketRequest(endpoint, "", "{\"action\":\"gui_status\",\"req_id\":\"pool-2\"}", poolResp2, poolErr2, 5000);
                Check(pOk2, "Pooled WebSocketRequest 2 succeeded: " + poolErr2);
                json pDoc2 = json::parse(poolResp2, nullptr, false);
                Check(pDoc2.is_object() && pDoc2.value("req_id", "") == "pool-2", "Pooled request 2 matched req_id");

                // Cleanup client
                client.Close();
                Check(!client.IsConnected(), "WebSocketClient is closed");

                // 14d. A request that waits on the host is not cut off by a shorter response timeout.
                auto responseMs = [](const json& q) { return remote::RemoteResponseTimeoutMs(q.dump(), 15000); };
                Check(responseMs({{"action", "ping"}}) == 15000, "14d: a plain request keeps the default timeout");
                Check(responseMs({{"action", "wait"}, {"id", 1}, {"wait_ms", 30000}}) == 45000,
                      "14d: wait gets its wait time plus the margin");
                Check(responseMs({{"action", "taskqueue_wait"}, {"timeout_ms", 120000}}) == 135000 &&
                          responseMs({{"action", "bt_wait"}, {"timeoutMs", 120000}}) == 135000,
                      "14d: taskqueue_wait and bt_wait get their wait time plus the margin");
                Check(responseMs({{"action", "bt_wait"}}) == 75000 && responseMs({{"action", "taskqueue_wait"}}) == 45000,
                      "14d: a wait without a time uses the host's default");
                Check(responseMs({{"action", "start"}, {"wait", true}, {"wait_ms", 0}}) > 24 * 3600 * 1000 &&
                          responseMs({{"action", "start"}, {"wait", false}, {"wait_ms", 0}}) == 15000,
                      "14d: only start --wait without a limit waits without a limit");
                Check(remote::RemoteResponseTimeoutMs("{\"action\":\"wait\",\"wait_ms\":99999999999}", 15000) > 0,
                      "14d: a huge wait time does not overflow");

                remote::RemoteListener slow;
                slow.SetHandler([](const std::string&, const std::string&) {
                    Sleep(900);
                    return std::string("{\"ok\":true,\"slow\":true}");
                });
                std::string slowErr;
                Check(slow.Start("127.0.0.1", 0, "", slowErr), "14d: slow listener starts: " + slowErr);
                RemoteHost slowHost;
                slowHost.name = "slow";
                slowHost.address = slow.Endpoint();
                std::string slowResp;
                Check(remote::CallHost(slowHost, "{\"action\":\"wait\",\"id\":1,\"wait_ms\":800}", slowResp, slowErr, 200),
                      "14d: CallHost waits for a host that waits: " + slowErr);
                Check(!remote::CallHost(slowHost, "{\"action\":\"list\"}", slowResp, slowErr, 200),
                      "14d: CallHost still gives up on a request that does not wait");
                slow.Stop();

                // 14e. A silent connection survives longer than the 15 s limit for a stalled message,
                // on both ends, and a request that was sent is not sent again after a lost answer.
                std::atomic<int> startCount{0};
                remote::RemoteListener quiet;
                quiet.SetHandler([&startCount](const std::string& q, const std::string&) {
                    if (q.find("\"start\"") != std::string::npos) startCount.fetch_add(1);
                    Sleep(17000);
                    return std::string("{\"ok\":true}");
                });
                Check(quiet.Start("127.0.0.1", 0, "", slowErr), "14e: quiet listener starts: " + slowErr);
                slowHost.address = quiet.Endpoint();
                Check(remote::CallHost(slowHost, "{\"action\":\"start\",\"wait\":true,\"wait_ms\":0}", slowResp, slowErr),
                      "14e: start --wait longer than 15 s gets its answer: " + slowErr);
                Check(startCount.load() == 1, "14e: the start request was carried out once");
                quiet.Stop();
            }

            listener.Stop();
            Check(!listener.Running(), "RemoteListener stopped cleanly");
            remote::ResetWebSocketPool();
        }

        // 15. WebSocket 購読アクションと seq による再開 (058-2-ws-subscribe)
        {
            remote::RemoteListener listener;
            listener.SetHandler([&h](const std::string& reqJson, const std::string& /*peer*/) {
                return h.ipc->HandleRequestJson(reqJson);
            });

            std::string startErr;
            bool started = listener.Start("127.0.0.1", 0, "", startErr);
            Check(started, "RemoteListener start for subscribe: " + startErr);
            std::string endpoint = listener.Endpoint();

            if (started) {
                std::wstring testDirW = PathJoinWide(tempDirW, L"ws_sub_test");
                EnsureDirectoryWide(testDirW);

                // 15a. 購読のアクション (.events.jsonl) と順序通りの受信
                std::wstring evPathW = PathJoinWide(testDirW, L"job.1.events.jsonl");
                std::string evPath = WideToUtf8(evPathW);

                // Write 3 initial events
                AppendToLogFileWide(evPathW,
                    "{\"schema\":\"hancho.event/1\",\"seq\":1,\"kind\":\"tool.call\",\"data\":{\"tool\":\"read_file\"}}\n"
                    "{\"schema\":\"hancho.event/1\",\"seq\":2,\"kind\":\"tool.result\",\"data\":{\"ok\":true}}\n"
                    "{\"schema\":\"hancho.event/1\",\"seq\":3,\"kind\":\"message\",\"data\":{\"text\":\"init done\"}}\n");

                remote::WebSocketClient client1;
                std::string connErr;
                bool cOk = client1.Connect(endpoint, "", 5000, &connErr);
                Check(cOk, "client1 connected for subscribe test: " + connErr);

                struct ReceivedEvent {
                    std::string subId;
                    uint64_t seq = 0;
                    std::string line;
                    json doc;
                };
                std::mutex recvMutex;
                std::vector<ReceivedEvent> received1;

                client1.SetStreamCallback([&recvMutex, &received1](const std::string& subId, uint64_t seq,
                                                                   const std::string& line, const json& doc) {
                    std::lock_guard<std::mutex> lock(recvMutex);
                    received1.push_back({subId, seq, line, doc});
                });

                std::string subId1, subErr1;
                bool subOk1 = client1.SubscribeFile(evPath, 0, subId1, subErr1, 5000);
                Check(subOk1, "SubscribeFile .events.jsonl succeeded: " + subErr1);
                Check(!subId1.empty(), "Received non-empty sub_id: " + subId1);

                // Wait for initial events 1, 2, 3
                for (int i = 0; i < 50; ++i) {
                    {
                        std::lock_guard<std::mutex> lock(recvMutex);
                        if (received1.size() >= 3) break;
                    }
                    SleepMs(20);
                }

                {
                    std::lock_guard<std::mutex> lock(recvMutex);
                    Check(received1.size() >= 3, "Received initial 3 events via subscription (got " + std::to_string(received1.size()) + ")");
                    if (received1.size() >= 3) {
                        Check(received1[0].seq == 1 && received1[1].seq == 2 && received1[2].seq == 3,
                              "Events received strictly in seq order 1, 2, 3");
                        Check(received1[0].doc.value("stream", "") == "file" || received1[0].doc.value("stream", "") == "events",
                              "Stream field present in event message");
                    }
                }

                // Append event 4 and check live streaming arrival
                AppendToLogFileWide(evPathW, "{\"schema\":\"hancho.event/1\",\"seq\":4,\"kind\":\"tool.call\",\"data\":{\"tool\":\"write_file\"}}\n");
                for (int i = 0; i < 50; ++i) {
                    {
                        std::lock_guard<std::mutex> lock(recvMutex);
                        if (received1.size() >= 4) break;
                    }
                    SleepMs(20);
                }

                {
                    std::lock_guard<std::mutex> lock(recvMutex);
                    Check(received1.size() >= 4 && received1[3].seq == 4,
                          "Live appended event 4 received without loss");
                }

                // 15b. 購読の切断と再開 (seq による再開、欠落・重複なし)
                client1.Close();
                Check(!client1.IsConnected(), "client1 closed cleanly");

                // In the disconnected state, events 5 and 6 are appended
                AppendToLogFileWide(evPathW,
                    "{\"schema\":\"hancho.event/1\",\"seq\":5,\"kind\":\"tool.result\",\"data\":{\"ok\":true}}\n"
                    "{\"schema\":\"hancho.event/1\",\"seq\":6,\"kind\":\"message\",\"data\":{\"text\":\"all done\"}}\n");

                // Reconnect as client2 and subscribe from seq 4
                remote::WebSocketClient client2;
                bool cOk2 = client2.Connect(endpoint, "", 5000, &connErr);
                Check(cOk2, "client2 connected for resubscribe test: " + connErr);

                std::vector<ReceivedEvent> received2;
                std::mutex recvMutex2;
                client2.SetStreamCallback([&recvMutex2, &received2](const std::string& subId, uint64_t seq,
                                                                   const std::string& line, const json& doc) {
                    std::lock_guard<std::mutex> lock(recvMutex2);
                    received2.push_back({subId, seq, line, doc});
                });

                std::string subId2, subErr2;
                bool subOk2 = client2.SubscribeFile(evPath, 4, subId2, subErr2, 5000);
                Check(subOk2, "client2 resubscribe from seq 4 succeeded: " + subErr2);

                for (int i = 0; i < 50; ++i) {
                    {
                        std::lock_guard<std::mutex> lock(recvMutex2);
                        if (received2.size() >= 2) break;
                    }
                    SleepMs(20);
                }

                {
                    std::lock_guard<std::mutex> lock(recvMutex2);
                    Check(received2.size() == 2,
                          "Resubscribed client received exactly 2 events (no duplicates of 1..4, got " + std::to_string(received2.size()) + ")");
                    if (received2.size() >= 2) {
                        Check(received2[0].seq == 5 && received2[1].seq == 6,
                              "Resumed events are strictly seq 5 and 6 without loss or duplication");
                    }
                }

                // Append event 7 while connected
                AppendToLogFileWide(evPathW, "{\"schema\":\"hancho.event/1\",\"seq\":7,\"kind\":\"run.ended\",\"data\":{\"status\":\"success\"}}\n");
                for (int i = 0; i < 50; ++i) {
                    {
                        std::lock_guard<std::mutex> lock(recvMutex2);
                        if (received2.size() >= 3) break;
                    }
                    SleepMs(20);
                }

                {
                    std::lock_guard<std::mutex> lock(recvMutex2);
                    Check(received2.size() == 3 && received2[2].seq == 7,
                          "Appended event 7 received in order");
                }

                // 15c. 購読解除 (unsubscribe)
                std::string unsubErr;
                bool unsubOk = client2.Unsubscribe(subId2, unsubErr, 5000);
                Check(unsubOk, "Unsubscribe succeeded: " + unsubErr);

                AppendToLogFileWide(evPathW, "{\"schema\":\"hancho.event/1\",\"seq\":8,\"kind\":\"message\",\"data\":{\"text\":\"after unsub\"}}\n");
                SleepMs(100);
                {
                    std::lock_guard<std::mutex> lock(recvMutex2);
                    Check(received2.size() == 3,
                          "No events delivered after unsubscribe (count remained 3)");
                }

                client2.Close();

                // 15d. .tail.txt と .stream.jsonl のストリーミングおよび seq 再開
                std::wstring tailPathW = PathJoinWide(testDirW, L"job.1.tail.txt");
                std::string tailPath = WideToUtf8(tailPathW);
                AppendToLogFileWide(tailPathW, "line 1 of tail\nline 2 of tail\nline 3 of tail\n");

                remote::WebSocketClient client3;
                client3.Connect(endpoint, "", 5000, nullptr);

                std::vector<ReceivedEvent> receivedTail;
                std::mutex recvTailMutex;
                client3.SetStreamCallback([&recvTailMutex, &receivedTail](const std::string& subId, uint64_t seq,
                                                                         const std::string& line, const json& doc) {
                    std::lock_guard<std::mutex> lock(recvTailMutex);
                    receivedTail.push_back({subId, seq, line, doc});
                });

                std::string subId3;
                bool subOk3 = client3.SubscribeFile(tailPath, 0, subId3, subErr1, 5000);
                Check(subOk3, "SubscribeFile .tail.txt succeeded: " + subErr1);

                for (int i = 0; i < 50; ++i) {
                    {
                        std::lock_guard<std::mutex> lock(recvTailMutex);
                        if (receivedTail.size() >= 3) break;
                    }
                    SleepMs(20);
                }

                {
                    std::lock_guard<std::mutex> lock(recvTailMutex);
                    Check(receivedTail.size() == 3,
                          "Received 3 lines of tail.txt (got " + std::to_string(receivedTail.size()) + ")");
                    if (receivedTail.size() >= 3) {
                        Check(receivedTail[0].seq == 1 && receivedTail[2].seq == 3,
                              "Tail seq ordered 1 to 3");
                        Check(receivedTail[0].line == "line 1 of tail", "Tail line content preserved");
                    }
                }

                // Append line 4 to tail
                AppendToLogFileWide(tailPathW, "line 4 of tail\n");
                for (int i = 0; i < 50; ++i) {
                    {
                        std::lock_guard<std::mutex> lock(recvTailMutex);
                        if (receivedTail.size() >= 4) break;
                    }
                    SleepMs(20);
                }

                {
                    std::lock_guard<std::mutex> lock(recvTailMutex);
                    Check(receivedTail.size() == 4 && receivedTail[3].seq == 4,
                          "Appended tail line 4 streamed live");
                }

                // Disconnect and resubscribe tail from seq 3
                client3.Close();
                AppendToLogFileWide(tailPathW, "line 5 of tail\n");

                remote::WebSocketClient client4;
                client4.Connect(endpoint, "", 5000, nullptr);
                std::vector<ReceivedEvent> receivedTail2;
                std::mutex recvTailMutex2;
                client4.SetStreamCallback([&recvTailMutex2, &receivedTail2](const std::string& subId, uint64_t seq,
                                                                           const std::string& line, const json& doc) {
                    std::lock_guard<std::mutex> lock(recvTailMutex2);
                    receivedTail2.push_back({subId, seq, line, doc});
                });

                std::string subId4;
                bool subOk4 = client4.SubscribeFile(tailPath, 3, subId4, subErr1, 5000);
                Check(subOk4, "client4 resubscribe tail from seq 3 succeeded");

                for (int i = 0; i < 50; ++i) {
                    {
                        std::lock_guard<std::mutex> lock(recvTailMutex2);
                        if (receivedTail2.size() >= 2) break;
                    }
                    SleepMs(20);
                }

                {
                    std::lock_guard<std::mutex> lock(recvTailMutex2);
                    Check(receivedTail2.size() == 2,
                          "Tail resubscribe got exactly 2 lines (seq 4 and 5, got " + std::to_string(receivedTail2.size()) + ")");
                    if (receivedTail2.size() >= 2) {
                        Check(receivedTail2[0].seq == 4 && receivedTail2[1].seq == 5,
                              "Tail seq resumed from 4 to 5 without duplication");
                    }
                }
                client4.Close();
            }

            listener.Stop();
        }

        // 16. リモートジョブの監視ペインへのストリーミング反映テスト (058c)
        {
            remote::RemoteListener listener;
            std::string listenErr;
            Check(listener.Start("127.0.0.1", 0, "", listenErr),
                  "Remote listener for monitor pane test started: " + listenErr);
            const std::string endpoint = listener.Endpoint();

            std::wstring hostDirW = PathJoinWide(tempDirW, L"remote_host_pane");
            EnsureDirectoryWide(hostDirW);
            std::wstring tqDirW = PathJoinWide(hostDirW, L"taskqueue");
            EnsureDirectoryWide(tqDirW);

            // A remote job with events
            std::wstring jobEventsW = PathJoinWide(tqDirW, L"build-linux.1.events.jsonl");
            std::string initialEvent = "{\"schema\":\"hancho.event/1\",\"seq\":1,\"kind\":\"plan\",\"data\":{\"items\":[{\"content\":\"build binary\",\"status\":\"in_progress\"},{\"content\":\"run tests\",\"status\":\"pending\"}]}}\n";
            AppendToLogFileWide(jobEventsW, initialEvent);

            listener.SetHandler([jobEventsW](const std::string& requestJson, const std::string& peer) -> std::string {
                json req = json::parse(requestJson, nullptr, false);
                std::string action = req.value("action", "");
                if (action == "subscribe") {
                    std::string stream = req.value("stream", "events");
                    std::string jobId = req.value("job_id", "");
                    int attempt = req.value("attempt", 1);
                    json resp;
                    resp["ok"] = true;
                    resp["action"] = "subscribe";
                    resp["stream"] = stream;
                    resp["job_id"] = jobId;
                    resp["attempt"] = attempt;
                    resp["file"] = WideToUtf8(jobEventsW);
                    resp["seq"] = req.value("seq", uint64_t{0});
                    return resp.dump();
                }
                return "{\"ok\":false,\"error\":\"unhandled\"}";
            });

            remote::WebSocketClient wsClient;
            Check(wsClient.Connect(endpoint, "", 5000, nullptr), "Connect to remote host succeeded");

            std::vector<json> streamedDocs;
            std::mutex streamMtx;
            std::wstring localJobEventsW = PathJoinWide(tempDirW, L"local.build-linux.1.events.jsonl");

            wsClient.SetStreamCallback([&streamMtx, &streamedDocs, localJobEventsW](
                const std::string& subId, uint64_t seq, const std::string& line, const json& doc) {
                std::lock_guard<std::mutex> lock(streamMtx);
                streamedDocs.push_back(doc);
                AppendToLogFileWide(localJobEventsW, line + "\n");
            });

            std::string subId;
            std::string subErr;
            bool subOk = wsClient.SubscribeFile(WideToUtf8(jobEventsW), 0, subId, subErr, 5000);
            Check(subOk, "Subscribe to remote job events succeeded: " + subErr);

            // Wait for initial event
            for (int i = 0; i < 50; ++i) {
                {
                    std::lock_guard<std::mutex> lock(streamMtx);
                    if (!streamedDocs.empty()) break;
                }
                SleepMs(20);
            }

            {
                std::lock_guard<std::mutex> lock(streamMtx);
                Check(streamedDocs.size() == 1, "Initial plan event received over stream");
                if (!streamedDocs.empty()) {
                    Check(StreamEventKind(streamedDocs[0]) == "plan", "Streamed event 1 kind is plan");
                }
            }

            // Simulate remote job emitting tool call, thought, and usage events
            std::string ev2 = "{\"schema\":\"hancho.event/1\",\"seq\":2,\"kind\":\"thought\",\"data\":{\"text\":\"compiling sources...\"}}\n";
            std::string ev3 = "{\"schema\":\"hancho.event/1\",\"seq\":3,\"kind\":\"tool.call\",\"agent\":{\"type\":\"claude\",\"model\":\"claude-3-7-sonnet\"},\"data\":{\"tool\":\"Bash\",\"activity\":\"Compiling\",\"target\":\"src/main.cpp\",\"inputTokens\":500,\"outputTokens\":100,\"totalTokens\":600}}\n";
            std::string ev4 = "{\"schema\":\"hancho.event/1\",\"seq\":4,\"kind\":\"run.ended\",\"data\":{\"status\":\"success\"}}\n";
            AppendToLogFileWide(jobEventsW, ev2 + ev3 + ev4);

            for (int i = 0; i < 50; ++i) {
                {
                    std::lock_guard<std::mutex> lock(streamMtx);
                    if (streamedDocs.size() >= 4) break;
                }
                SleepMs(20);
            }

            {
                std::lock_guard<std::mutex> lock(streamMtx);
                Check(streamedDocs.size() == 4, "All 4 streamed events received live without polling (got " + std::to_string(streamedDocs.size()) + ")");
                if (streamedDocs.size() >= 4) {
                    Check(StreamEventKind(streamedDocs[1]) == "thought", "Event 2 is thought");
                    Check(StreamEventKind(streamedDocs[2]) == "tool.call", "Event 3 is tool.call");
                    Check(StreamEventKind(streamedDocs[3]) == "run.ended", "Event 4 is run.ended");
                }
            }

            // Verify local mirrored events file
            auto localEvents = ReadHanchoEventsFile(WideToUtf8(localJobEventsW), 0, "", 0);
            Check(localEvents.size() == 4, "Local mirrored events file has 4 events");

            wsClient.Close();
            listener.Stop();
        }

        // -------------------------------------------------------------------
        // GUI IPC Requests Smoke Test (card 060a)
        // Verify all new IPC requests needed by GUI client:
        // process remove & reset_ids, taskqueue_counts, taskqueue_resource_locks,
        // taskqueue_diagnose / failure_diagnose, memory_* actions, config_get & config_set.
        // Use an isolated data directory so the harness does not pick up jobs
        // created by the harness that is still alive above.
        // -------------------------------------------------------------------
        {
            std::wstring guiIpcDirW = PathJoinWide(tempDirW, L"gui_ipc");
            RemoveDirRecursive(guiIpcDirW);
            EnsureDirectoryWide(guiIpcDirW);
            SetDataDirectoryOverride(guiIpcDirW);
            {
            IpcTestHarness h;

            // 1. taskqueue_counts
            json countsResp = h.Call({{"action", "taskqueue_counts"}});
            Check(countsResp.value("ok", false), "taskqueue_counts ok");
            Check(countsResp.contains("counts") && countsResp["counts"].is_object(), "taskqueue_counts contains counts");
            Check(countsResp.value("total", -1) == 0, "taskqueue_counts total is 0 initially");

            // 2. taskqueue_resource_locks
            json rlGet = h.Call({{"action", "taskqueue_resource_locks"}});
            Check(rlGet.value("ok", false), "taskqueue_resource_locks get ok");
            json rlSet = h.Call({{"action", "taskqueue_resource_locks"}, {"enabled", false}});
            Check(rlSet.value("ok", false) && !rlSet.value("enabled", true), "taskqueue_resource_locks set false");
            json rlReset = h.Call({{"action", "taskqueue_resource_locks"}, {"enabled", true}});
            Check(rlReset.value("ok", false) && rlReset.value("enabled", false), "taskqueue_resource_locks restore true");

            // 3. process remove and reset_ids
            json resetResp = h.Call({{"action", "reset_ids"}});
            Check(resetResp.value("ok", false), "reset_ids ok");
            json remErr = h.Call({{"action", "remove"}, {"id", 0}});
            Check(!remErr.value("ok", true), "remove with id 0 returns error");
            json remOk = h.Call({{"action", "remove"}, {"id", 9999}});
            Check(remOk.value("ok", false) && remOk.value("removed_id", 0) == 9999, "remove with valid id accepted");

            // 4. taskqueue_diagnose / failure_diagnose
            json diagEmpty = h.Call({{"action", "taskqueue_diagnose"}});
            Check(!diagEmpty.value("ok", true), "taskqueue_diagnose without params returns error");
            json diagProc = h.Call({{"action", "taskqueue_diagnose"}, {"process_id", 9999}});
            Check(!diagProc.value("ok", true), "taskqueue_diagnose non-existent proc returns error");
            json diagBreakdown = h.Call({{"action", "failure_diagnose"}, {"taskqueue", "test-q"}, {"breakdown", true}});
            Check(diagBreakdown.value("ok", false) && diagBreakdown.contains("classes"), "failure_diagnose breakdown ok");

            // 5. memory actions
            json memStorage = h.Call({{"action", "memory_storage_stats"}});
            Check(memStorage.value("ok", false) && memStorage.contains("total_bytes"), "memory_storage_stats returns storage stats");
            json memSearch = h.Call({{"action", "memory_search"}, {"query", "test"}});
            Check(memSearch.is_object(), "memory_search returns valid object");
            json memStats = h.Call({{"action", "memory_stats"}, {"job_name", "test"}});
            Check(memStats.is_object(), "memory_stats returns valid object");
            json memGetErr = h.Call({{"action", "memory_get"}});
            Check(!memGetErr.value("ok", true), "memory_get requires id");
            json memCompare = h.Call({{"action", "memory_compare"}, {"job", "jobA"}});
            Check(memCompare.is_object(), "memory_compare returns valid object");

            // 6. config_get and config_set
            json cfgGet = h.Call({{"action", "config_get"}});
            Check(cfgGet.value("ok", false) && cfgGet.contains("config"), "config_get ok");
            Check(cfgGet["config"].contains("webui") &&
                  cfgGet["config"]["webui"].value("scope", "") == "loopback",
                  "config_get includes webui exposure defaults");
            json cfgSet = h.Call({{"action", "config_set"}, {"patch", {{"default_shell", "powershell"}, {"test_setting", 42}}}});
            Check(cfgSet.value("ok", false) && cfgSet["config"].value("test_setting", 0) == 42, "config_set patch ok");
            json cfgGetAfter = h.Call({{"action", "config_get"}});
            Check(cfgGetAfter.value("ok", false) && cfgGetAfter["config"].value("test_setting", 0) == 42, "config_get reflects updated setting");

            // -------------------------------------------------------------------
            // GUI IPC Replacement Smoke Test (card 060b)
            // Verify that GUI's 5 replaced functional areas operate over IPC:
            // 1. Process list / details
            // 2. Task queue counts / list / get
            // 3. Monitor pane agent state & agent stream
            // 4. Failure diagnosis (by process_id, by job_id, breakdown by taskqueue)
            // 5. Memory list search / get / storage stats / compare
            // -------------------------------------------------------------------
            // 1. Process list & details
            json listResp = h.Call({{"action", "list"}});
            Check(listResp.value("ok", false) && listResp.contains("processes") && listResp["processes"].is_array(),
                  "GUI IPC: list returns processes array");
            json listFilter = h.Call({{"action", "list"}, {"id", 1}});
            Check(listFilter.value("ok", false) && listFilter["processes"].is_array(),
                  "GUI IPC: list with id returns filtered array");

            // 2. Task queue
            json tqCounts = h.Call({{"action", "taskqueue_counts"}});
            Check(tqCounts.value("ok", false) && tqCounts.contains("counts"),
                  "GUI IPC: taskqueue_counts returns counts object");
            json tqList = h.Call({{"action", "taskqueue_list"}, {"taskqueue", ""}, {"state", ""}});
            Check(tqList.value("ok", false) && tqList.contains("jobs"),
                  "GUI IPC: taskqueue_list returns jobs array");

            // 3. Monitor pane / agent stream
            json agentState = h.Call({{"action", "get_agent_state"}, {"id", 1}});
            Check(agentState.is_object(), "GUI IPC: get_agent_state returns object");
            json agentStream = h.Call({{"action", "get_agent_stream"}, {"id", 1}, {"schema", "v1"}});
            Check(agentStream.is_object(), "GUI IPC: get_agent_stream returns object");

            // 4. Failure diagnosis
            json diagProcGui = h.Call({{"action", "taskqueue_diagnose"}, {"process_id", 1}});
            Check(diagProcGui.is_object(), "GUI IPC: taskqueue_diagnose by process_id returns object");
            json diagBreakdownGui = h.Call({{"action", "taskqueue_diagnose"}, {"taskqueue", "default"}, {"breakdown", true}});
            Check(diagBreakdownGui.value("ok", false) && diagBreakdownGui.contains("classes"),
                  "GUI IPC: taskqueue_diagnose breakdown returns classes");

            // 5. Memory list
            json memStats2 = h.Call({{"action", "memory_storage_stats"}});
            Check(memStats2.value("ok", false) && memStats2.contains("total_bytes"),
                  "GUI IPC: memory_storage_stats returns storage stats");
            json memSearch2 = h.Call({{"action", "memory_search"}, {"text", ""}, {"limit", 10}});
            Check(memSearch2.is_object(), "GUI IPC: memory_search returns object");
            }
            SetDataDirectoryOverride(tempDirW);
            RemoveDirRecursive(guiIpcDirW);
        }

        // 17. taskqueue_close forces a terminal "closed" state.
        {
            json closeBt = {
                {"id", "ipc-close"},
                {"cwd", tempDirUtf8},
                {"root", {{"type", "job"}, {"id", "only"}, {"summary", "Close me"},
                          {"command", "cmd /c exit 0"}, {"timeoutSec", 30}}}
            };
            h.Call({{"action", "bt_start"}, {"bt", closeBt}});
            const std::string closeJobId = "ipc-close-only-1";
            bool closeFound = false;
            for (int i = 0; i < 100 && !closeFound; ++i) {
                json l = h.Call({{"action", "taskqueue_list"}, {"bt", "ipc-close"}, {"include_planned", true}});
                if (l["jobs"].is_array()) {
                    for (const auto& j : l["jobs"]) {
                        if (j.value("id", "") == closeJobId) { closeFound = true; break; }
                    }
                }
                if (!closeFound) Sleep(50);
            }
            Check(closeFound, "ipc-close job appears in the task queue");
            json rClose = h.Call({{"action", "taskqueue_close"}, {"id", closeJobId}});
            Check(rClose.value("ok", false), "taskqueue_close ok");
            json rGet = h.Call({{"action", "taskqueue_get"}, {"id", closeJobId}});
            json closeJob = rGet.contains("job") ? rGet["job"] : rGet;
            Check(closeJob.value("state", "") == "closed", "taskqueue_close sets state=closed");
            json rCounts = h.Call({{"action", "taskqueue_counts"}});
            Check(rCounts.value("closed", 0) >= 1, "taskqueue_counts reports closed jobs");
        }

        // 18. taskqueue commands accept a task-group id and route to the tree.
        {
            json tgBt = {
                {"id", "ipc-tg-fallback"},
                {"cwd", tempDirUtf8},
                {"root", {{"type", "job"}, {"id", "only"}, {"summary", "Fallback"},
                          {"command", "cmd /c exit 0"}, {"timeoutSec", 30}}}
            };
            h.Call({{"action", "bt_start"}, {"bt", tgBt}});
            for (int i = 0; i < 100; ++i) {
                json g = h.Call({{"action", "bt_get"}, {"id", "ipc-tg-fallback"}, {"compact", true}});
                std::string s = g.value("state", "");
                if (s == "succeeded" || s == "failed" || s == "cancelled") break;
                Sleep(50);
            }
            json rGetTg = h.Call({{"action", "taskqueue_get"}, {"id", "ipc-tg-fallback"}});
            Check(rGetTg.value("ok", false) && rGetTg.value("kind", "") == "taskGroup",
                  "taskqueue_get falls back to bt_get for a task-group id");
            json rCloseTg = h.Call({{"action", "taskqueue_close"}, {"id", "ipc-tg-fallback"}});
            Check(rCloseTg.value("ok", false), "taskqueue_close accepts a task-group id");
            json rBtStill = h.Call({{"action", "bt_get"}, {"id", "ipc-tg-fallback"}});
            Check(rBtStill.value("ok", false), "taskqueue_close keeps the tree (stops it)");
            json rRemoveTg = h.Call({{"action", "taskqueue_remove"}, {"id", "ipc-tg-fallback"}, {"force", true}});
            Check(rRemoveTg.value("ok", false), "taskqueue_remove accepts a task-group id");
            json rBtGone = h.Call({{"action", "bt_get"}, {"id", "ipc-tg-fallback"}});
            Check(!rBtGone.value("ok", true), "taskqueue_remove removed the tree");
            json rJobGone = h.Call({{"action", "taskqueue_get"}, {"id", "ipc-tg-fallback-only-1"}});
            Check(!rJobGone.value("ok", true), "taskqueue_remove removed the tree's jobs");

            // 18b. 103-3: direction:<id> and group:<btId> alias both work on BT and jobs directions.
            json dirBt = {
                {"id", "ipc-dir-bt"},
                {"cwd", tempDirUtf8},
                {"root", {{"type", "job"}, {"id", "step1"}, {"summary", "DirBT"},
                          {"command", "cmd /c exit 0"}, {"timeoutSec", 30}}}
            };
            json rDirStart = h.Call({{"action", "bt_start"}, {"bt", dirBt}});
            for (int i = 0; i < 100; ++i) {
                json g = h.Call({{"action", "bt_get"}, {"id", "ipc-dir-bt"}, {"compact", true}});
                std::string s = g.value("state", "");
                if (s == "succeeded" || s == "failed" || s == "cancelled") break;
                Sleep(50);
            }
            const std::string btDirId = rDirStart.value("directionId", "");
            Check(!btDirId.empty(), "103-3: bt_start returns directionId");
            if (!btDirId.empty()) {
                json rGetDir = h.Call({{"action", "taskqueue_get"}, {"id", "direction:" + btDirId}});
                Check(rGetDir.value("ok", false) && rGetDir.value("direction_id", "") == btDirId,
                      "103-3: taskqueue_get accepts direction:<id> for BT");
                json rGetAlias = h.Call({{"action", "taskqueue_get"}, {"id", "group:ipc-dir-bt"}});
                Check(rGetAlias.value("ok", false) && rGetAlias.value("kind", "") == "taskGroup",
                      "103-3: taskqueue_get still accepts group:<btId> alias");
                json rCloseDir = h.Call({{"action", "taskqueue_close"}, {"id", "direction:" + btDirId}});
                Check(rCloseDir.value("ok", false), "103-3: taskqueue_close accepts direction:<id>");
                json rRemDir = h.Call({{"action", "taskqueue_remove"}, {"id", "direction:" + btDirId}, {"force", true}});
                Check(rRemDir.value("ok", false), "103-3: taskqueue_remove accepts direction:<id>");
            }

            // 18c. 103-3: kind="jobs" direction bulk cancel / retry / remove via direction:<id>.
            json addJobs = {
                {"action", "taskqueue_add"},
                {"taskqueue", "default"},
                {"jobs", json::array({
                    {{"id", "ipc-jdir-1"}, {"command", "cmd /c exit 1"}, {"summary", "JDir 1"}, {"timeoutSec", 30}},
                    {{"id", "ipc-jdir-2"}, {"command", "cmd /c exit 1"}, {"summary", "JDir 2"}, {"timeoutSec", 30}, {"dependsOn", json::array({"ipc-jdir-1"})}}
                })}
            };
            json rAddJ = h.Call(addJobs);
            const std::string jDirId = rAddJ.value("direction_id", "");
            Check(!jDirId.empty(), "103-3: taskqueue_add returns direction_id");
            if (!jDirId.empty()) {
                json rCancelJ = h.Call({{"action", "taskqueue_cancel"}, {"id", "direction:" + jDirId}});
                Check(rCancelJ.value("ok", false) && rCancelJ.value("cancelled", 0) >= 1,
                      "103-3: taskqueue_cancel on direction:<id> cancels jobs in direction");
                json rRetryJ = h.Call({{"action", "taskqueue_retry"}, {"id", "direction:" + jDirId}});
                Check(rRetryJ.value("ok", false) && rRetryJ.value("retried", 0) >= 1,
                      "103-3: taskqueue_retry on direction:<id> retries jobs in direction");
                json rRemJ = h.Call({{"action", "taskqueue_remove"}, {"id", "direction:" + jDirId}, {"force", true}});
                Check(rRemJ.value("ok", false) && rRemJ.value("removed", 0) == 2,
                      "103-3: taskqueue_remove on direction:<id> removes jobs in direction");
            }
        }

        // 19. 100-2c: task_* IPC actions, taskqueue_add --task, bt_start --task, and task_wait.
        {
            json rCreate = h.Call({{"action", "task_create"},
                                   {"title", "IPC Task"},
                                   {"intent", "Verify 100-2c IPC endpoints"},
                                   {"origin", {{"session", "sess-ipc-1"}, {"client", "test"}}}});
            Check(rCreate.value("ok", false), "task_create ok: " + rCreate.dump());
            const std::string taskId = rCreate.value("id", "");
            Check(taskId.rfind("task_", 0) == 0, "task_create returns task_ id");

            json rList = h.Call({{"action", "task_list"}, {"state", "open"}});
            Check(rList.value("ok", false), "task_list ok");
            bool listed = false;
            for (const auto& t : rList.value("tasks", json::array())) {
                if (t.value("id", "") == taskId) listed = true;
            }
            Check(listed, "task_list includes newly created task");

            json rNote = h.Call({{"action", "task_note"},
                                 {"id", taskId},
                                 {"text", "ipc note"},
                                 {"origin", {{"session", "sess-ipc-2"}}}});
            Check(rNote.value("ok", false), "task_note ok");

            json rAdd = h.Call({{"action", "taskqueue_add"},
                                {"taskqueue", "ipc-task-q"},
                                {"task", taskId},
                                {"jobs", json::array({{{"id", "ipc-tq-job-1"},
                                                       {"command", "cmd /c exit 0"},
                                                       {"summary", "Task job"},
                                                       {"timeoutSec", 30}}})}});
            Check(rAdd.value("ok", false), "taskqueue_add with task ok: " + rAdd.dump());

            json rBtBad = h.Call({{"action", "bt_start"},
                                  {"task", "task_does_not_exist"},
                                  {"bt", {{"id", "ipc-task-bt-bad"},
                                          {"cwd", tempDirUtf8},
                                          {"root", {{"type", "job"}, {"id", "x"}, {"summary", "x"},
                                                    {"command", "cmd /c exit 0"}, {"timeoutSec", 30}}}}}});
            Check(!rBtBad.value("ok", true), "bt_start rejects unknown task");

            json rBt = h.Call({{"action", "bt_start"},
                               {"task", taskId},
                               {"bt", {{"id", "ipc-task-bt"},
                                       {"cwd", tempDirUtf8},
                                       {"root", {{"type", "job"}, {"id", "leaf"}, {"summary", "BT task job"},
                                                 {"command", "cmd /c exit 0"}, {"timeoutSec", 30}}}}}});
            Check(rBt.value("ok", false), "bt_start with task ok: " + rBt.dump());

            json rWait = h.Call({{"action", "task_wait"}, {"id", taskId}, {"timeout_ms", 10000}});
            Check(rWait.value("ok", false) && !rWait.value("timedOut", true),
                  "task_wait finishes and returns task_show shape: " + rWait.dump());
            Check(rWait.contains("task") && rWait.contains("status") &&
                      rWait.contains("jobs") && rWait.contains("log"),
                  "task_wait returns task/status/jobs/log");
            Check(rWait["jobs"].size() >= 2, "task_wait sees both taskqueue_add and bt_start jobs");

            json rShow = h.Call({{"action", "task_show"}, {"id", taskId}, {"logLimit", 50}});
            Check(rShow.value("ok", false), "task_show ok");
            bool hasNote = false;
            for (const auto& entry : rShow.value("log", json::array())) {
                if (entry.value("kind", "") == "note" && entry.value("text", "") == "ipc note" &&
                    entry.value("session", "") == "sess-ipc-2") {
                    hasNote = true;
                }
            }
            Check(hasNote, "task_show log includes note with session from origin");

            json rTqListByTask = h.Call({{"action", "taskqueue_list"}, {"task", taskId}});
            Check(rTqListByTask.value("ok", false) && rTqListByTask.contains("jobs") &&
                      rTqListByTask["jobs"].size() >= 2,
                  "100-4: taskqueue_list --task returns jobs for task");
            bool taskFieldOk = true;
            for (const auto& j : rTqListByTask.value("jobs", json::array())) {
                if (!j.contains("task") || j["task"].value("id", "") != taskId ||
                    j["task"].value("title", "") != "IPC Task" ||
                    j["task"].value("state", "").empty()) {
                    taskFieldOk = false;
                }
            }
            Check(taskFieldOk, "100-4: IPC taskqueue_list jobs carry task{id,title,state}");

            // 100-7: taskqueue_supersede over IPC (before task_close).
            json rAddFail = h.Call({{"action", "taskqueue_add"},
                                    {"taskqueue", "ipc-task-q"},
                                    {"task", taskId},
                                    {"jobs", json::array({{{"id", "ipc-sup-orig"},
                                                           {"command", "cmd /c exit 1"},
                                                           {"summary", "Failing job for supersede"},
                                                           {"timeoutSec", 30},
                                                           {"maxAttempts", 1}}})}});
            Check(rAddFail.value("ok", false), "100-7: taskqueue_add failing job ok");
            Check(WaitForJobState(h, "ipc-sup-orig", "failed", 10000), "100-7: ipc-sup-orig reaches failed");

            json rSup = h.Call({{"action", "taskqueue_supersede"},
                                {"id", "ipc-sup-orig"},
                                {"reason", "fix exit code"},
                                {"patch", {{"command", "cmd /c exit 0"}}}});
            Check(rSup.value("ok", false) && rSup.value("id", "") == "ipc-sup-orig-s1" &&
                      rSup.value("task_id", "") == taskId &&
                      rSup.value("supersedes", "") == "ipc-sup-orig",
                  "100-7: IPC taskqueue_supersede clones and links job on same task: " + rSup.dump());
            Check(WaitForJobState(h, "ipc-sup-orig-s1", "succeeded", 10000),
                  "100-7: ipc-sup-orig-s1 succeeds");

            json rClose = h.Call({{"action", "task_close"},
                                  {"id", taskId},
                                  {"result", "succeeded"},
                                  {"reason", "done"}});
            Check(rClose.value("ok", false) && rClose.value("state", "") == "closed",
                  "task_close ok");

            json rBtClosed = h.Call({{"action", "bt_start"},
                                     {"task", taskId},
                                     {"bt", {{"id", "ipc-task-bt-closed"},
                                             {"cwd", tempDirUtf8},
                                             {"root", {{"type", "job"}, {"id", "y"}, {"summary", "y"},
                                                       {"command", "cmd /c exit 0"}, {"timeoutSec", 30}}}}}});
            Check(!rBtClosed.value("ok", true), "bt_start rejects closed task");

            json rReopen = h.Call({{"action", "task_reopen"}, {"id", taskId}, {"reason", "more work"}});
            Check(rReopen.value("ok", false), "task_reopen ok");

            json rPurgeBad = h.Call({{"action", "task_purge"}, {"older_than_sec", -1}});
            Check(!rPurgeBad.value("ok", true), "task_purge rejects negative older_than_sec");

            json rPurge = h.Call({{"action", "task_purge"}, {"older_than_sec", 0}});
            Check(rPurge.value("ok", false) && rPurge.contains("purged"), "task_purge ok");
        }

        // TD-03: task-to-task dependencies over IPC, and the start of the next task on task_close.
        {
            auto idOf = [](const json& r) { return r.value("id", std::string()); };
            const std::string a = idOf(h.Call({{"action", "task_create"}, {"title", "TD-03 A"}}));
            const json defaults = {{"build", "cmd /c echo B"}, {"test", "cmd /c echo T"}, {"cwd", tempDirUtf8},
                                   {"escalateFallback", {{"afterSec", 300}}}};
            json rb = h.Call({{"action", "task_create"}, {"title", "TD-03 B"}, {"after", json::array({a})},
                              {"cardDefaults", defaults}});
            const std::string b = idOf(rb);
            const std::string c = idOf(h.Call({{"action", "task_create"}, {"title", "TD-03 C"}, {"after", a},
                                               {"afterAutoRun", false}, {"cardDefaults", defaults}}));
            json shown = h.Call({{"action", "task_show"}, {"id", b}});
            Check(rb.value("ok", false) && shown.value("after", json()) == json::array({a}) &&
                      shown.value("waitingFor", json()) == json::array({a}),
                  "TD-03: task_create stores after and shows what it waits for");
            Check(!h.Call({{"action", "task_create"}, {"title", "x"}, {"after", json::array({"task_none"})}}).value("ok", true),
                  "TD-03: an unknown prerequisite is refused");
            Check(!h.Call({{"action", "task_create"}, {"title", "x"}, {"after", 5}}).value("ok", true),
                  "TD-03: after of another type is refused, not ignored");
            Check(!h.Call({{"action", "task_update"}, {"id", a}, {"after", json::array({b})}}).value("ok", true),
                  "TD-03: a loop is refused");
            for (const std::string& t : {b, c}) {
                h.Call({{"action", "direction_add"}, {"taskId", t}, {"number", "1"}, {"title", "Card"}, {"body", "b"}});
            }
            auto cardState = [&](const std::string& t) {
                const json s = h.Call({{"action", "task_show"}, {"id", t}});
                const json cards = s.value("cards", json::array());
                return cards.empty() ? std::string("none") : cards[0].value("state", std::string());
            };
            Check(cardState(b) == "planned" && cardState(c) == "planned", "TD-03: cards wait while A is open");
            Check(h.Call({{"action", "task_close"}, {"id", a}, {"result", "succeeded"}, {"reason", "done"}}).value("ok", false),
                  "TD-03: close A");
            Check(cardState(b) != "planned", "TD-03: closing A starts B's card: " + cardState(b));
            Check(cardState(c) == "planned", "TD-03: afterAutoRun=false waits for direction_run");
            Check(h.Call({{"action", "task_update"}, {"id", c}, {"clearAfter", true}}).value("ok", false) &&
                      h.Call({{"action", "task_show"}, {"id", c}}).value("after", json()) == json::array(),
                  "TD-03: clearAfter removes the prerequisites");
            // Adding an already finished prerequisite starts the task at once.
            Check(h.Call({{"action", "task_update"}, {"id", c}, {"after", json::array({a})}, {"afterAutoRun", true}}).value("ok", false) &&
                      cardState(c) != "planned", "TD-03: an already succeeded prerequisite starts the task");
            h.Call({{"action", "bt_cancel"}, {"id", "card-" + b + "-1"}});
            h.Call({{"action", "bt_cancel"}, {"id", "card-" + c + "-1"}});

            // The last plain job of a task (no tree) also starts the next task.
            const std::string j = idOf(h.Call({{"action", "task_create"}, {"title", "TD-03 J"}}));
            const std::string k = idOf(h.Call({{"action", "task_create"}, {"title", "TD-03 K"}, {"after", json::array({j})},
                                               {"cardDefaults", defaults}}));
            h.Call({{"action", "direction_add"}, {"taskId", k}, {"number", "1"}, {"title", "Card"}, {"body", "b"}});
            h.Call({{"action", "taskqueue_add"}, {"taskqueue", "td03"}, {"task", j},
                    {"jobs", json::array({{{"id", "td03-job"}, {"summary", "s"}, {"command", "cmd /c exit 0"}, {"timeoutSec", 30}}})}});
            Check(WaitForJobState(h, "td03-job", "succeeded", 10000), "TD-03: plain job succeeds");
            std::string ks;
            for (int i = 0; i < 100 && (ks = cardState(k)) == "planned"; ++i) Sleep(50);
            Check(ks != "planned" && ks != "none", "TD-03: a finished plain job starts the next task: " + ks);
            h.Call({{"action", "bt_cancel"}, {"id", "card-" + k + "-1"}});
        }

        // 17. 100-3: automatic task log entries for bt_resume (escalate_answered) and triage_decide (triage_decided).
        {
            auto countKind = [](const json& shown, const std::string& kind) {
                int n = 0;
                for (const auto& entry : shown.value("log", json::array())) {
                    if (entry.value("kind", "") == kind) ++n;
                }
                return n;
            };

            json rTask = h.Call({{"action", "task_create"}, {"title", "100-3 auto log"}});
            Check(rTask.value("ok", false), "100-3: task_create ok");
            const std::string taskId = rTask.value("id", "");

            json rBtEsc = h.Call({
                {"action", "bt_start"},
                {"task", taskId},
                {"bt", {
                    {"id", "ipc-task-esc-1003"},
                    {"cwd", tempDirUtf8},
                    {"root", {
                        {"type", "escalate"},
                        {"id", "gate"},
                        {"summary", "Need decision"},
                        {"question", "Ship it?"},
                        {"options", {"ship", "abort"}},
                        {"onAnswer", {{"ship", {{"type", "succeed"}, {"id", "ok"}}},
                                      {"abort", {{"type", "fail"}, {"id", "no"}}}}}
                    }}
                }}
            });
            Check(rBtEsc.value("ok", false), "100-3: bt_start escalate with task ok");

            json rWaitEsc = h.Call({{"action", "bt_wait"}, {"id", "ipc-task-esc-1003"}, {"timeout_ms", 5000}});
            Check(rWaitEsc.value("state", "") == "waitForLLM(SV)", "100-3: BT reached waitingForLlm");

            json rBeforeRes = h.Call({{"action", "task_show"}, {"id", taskId}, {"logLimit", 50}});
            Check(countKind(rBeforeRes, "escalate_answered") == 0, "100-3: no escalate_answered before bt_resume");

            json rRes = h.Call({
                {"action", "bt_resume"},
                {"id", "ipc-task-esc-1003"},
                {"node", "gate"},
                {"answer", "ship"},
                {"rationale", "tests green"}
            });
            Check(rRes.value("ok", false), "100-3: bt_resume ok");

            json rAfterRes = h.Call({{"action", "task_show"}, {"id", taskId}, {"logLimit", 50}});
            bool hasEscLog = false;
            for (const auto& entry : rAfterRes.value("log", json::array())) {
                if (entry.value("kind", "") == "escalate_answered" &&
                    entry.value("bt", "") == "ipc-task-esc-1003" &&
                    entry.value("text", "").find("ship") != std::string::npos &&
                    entry.value("text", "").find("tests green") != std::string::npos) {
                    hasEscLog = true;
                }
            }
            Check(countKind(rAfterRes, "escalate_answered") == 1 && hasEscLog,
                  "100-3: bt_resume logs 1 escalate_answered entry with answer and rationale");

            // Failing job -> triage_list -> triage_decide -> triage_decided in task log.
            h.Call({{"action", "config_set"}, {"patch", {{"triage_mode", "manual"}}}});
            json rFailJob = h.Call({
                {"action", "taskqueue_add"},
                {"taskqueue", "ipc-triage-1003"},
                {"task", taskId},
                {"jobs", json::array({{{"id", "ipc-fail-1003"},
                                       {"command", "cmd /c exit 1"},
                                       {"summary", "Fail for triage"},
                                       {"timeoutSec", 30},
                                       {"maxAttempts", 1}}})}
            });
            Check(rFailJob.value("ok", false), "100-3: failing job added to task");

            json rWaitTask = h.Call({{"action", "task_wait"}, {"id", taskId}, {"timeout_ms", 10000}});
            Check(rWaitTask.value("ok", false) && !rWaitTask.value("timedOut", true), "100-3: failing job finished");

            json rTriageList = h.Call({{"action", "triage_list"}, {"state", "pending"}});
            std::string cardId;
            std::string cardDump;
            for (const auto& card : rTriageList.value("cards", json::array())) {
                const json tgt = card.value("target", json::object());
                bool match = tgt.value("jobId", "") == "ipc-fail-1003";
                if (!match && tgt.contains("failedJobIds") && tgt["failedJobIds"].is_array()) {
                    for (const auto& fid : tgt["failedJobIds"]) {
                        if (fid.is_string() && fid.get<std::string>() == "ipc-fail-1003") {
                            match = true;
                            break;
                        }
                    }
                }
                if (match) {
                    cardId = card.value("id", "");
                    cardDump = card.dump();
                    break;
                }
            }
            Check(!cardId.empty(), "100-3: triage_list found card for failing job");
            if (!cardId.empty()) {
                json rDecide = h.Call({
                    {"action", "triage_decide"},
                    {"id", cardId},
                    {"candidateId", "ignore"},
                    {"reason", "expected failure"},
                    {"by", "human"}
                });
                Check(rDecide.value("ok", false), "100-3: triage_decide ok: " + rDecide.dump() + " card=" + cardDump);
                json rAfterDecide = h.Call({{"action", "task_show"}, {"id", taskId}, {"logLimit", 50}});
                bool hasTriageLog = false;
                for (const auto& entry : rAfterDecide.value("log", json::array())) {
                    if (entry.value("kind", "") == "triage_decided" &&
                        (entry.value("job", "") == "ipc-fail-1003" || entry.value("job", "").empty()) &&
                        entry.value("text", "").find("ignore") != std::string::npos &&
                        entry.value("text", "").find("expected failure") != std::string::npos) {
                        hasTriageLog = true;
                    }
                }
                Check(countKind(rAfterDecide, "triage_decided") == 1 && hasTriageLog,
                      "100-3: triage_decide logs 1 triage_decided entry with candidate and reason");
            }
        }
    }

    // 14. 103-6: Chat peer / host / flow fields and aliases
    {
        IpmsgNode node;
        IpmsgConfig cfg;
        cfg.enabled = true;
        cfg.bind = "127.0.0.1";
        cfg.port = 24291;
        cfg.nickname = "test-node";
        std::string err;
        if (node.Start(cfg, &err)) {
            json peers = node.Peers();
            Check(peers.value("ok", false) && peers.contains("hosts") && peers["hosts"].is_array() &&
                      peers.contains("peers") && peers["peers"].is_array(),
                  "103-6: Peers() returns both hosts and peers arrays");

            json s1 = node.Send("local", "hello peer", "a1", "a2", 0, {}, "peer", 0);
            json s2 = node.Send("local", "hello agent", "a1", "a2", 0, {}, "agent", 0);
            Check(s1.value("ok", false) && s2.value("ok", false), "103-6: local sends with peer/agent audience ok");
            if (s1.contains("ids") && !s1["ids"].empty() && s2.contains("ids") && !s2["ids"].empty()) {
                json g1 = node.Get(s1["ids"][0].get<uint64_t>());
                json g2 = node.Get(s2["ids"][0].get<uint64_t>());
                const json m1 = g1.value("message", json::object());
                const json m2 = g2.value("message", json::object());
                Check(m1.value("flow", "") == "local" && m1.value("direction", "") == "local",
                      "103-6: message writes both flow and direction");
                Check(m1.value("from_peer", "") == "a1" && m1.value("from_agent", "") == "a1" &&
                          m1.value("to_peer", "") == "a2" && m1.value("to_agent", "") == "a2",
                      "103-6: message writes both from_peer/from_agent and to_peer/to_agent");
                Check(m1.value("audience", "") == m2.value("audience", ""),
                      "103-6: audience=peer and audience=agent produce the same message audience");
            }
            node.Stop();
        }
    }

    // 15. direction_* IPC actions replace the former card_* tool names.
    {
        IpcTestHarness h;
        json rCreate = h.Call({{"action", "task_create"}, {"title", "Direction IPC cards"},
                               {"cardDefaults", {{"escalateFallback", {{"afterSec", 300}}}}}});
        Check(rCreate.value("ok", false), "direction IPC: task_create ok");
        const std::string taskId = rCreate.value("id", "");
        if (!taskId.empty()) {
            json rAdd = h.Call({{"action", "direction_add"}, {"taskId", taskId},
                                {"number", "108-1"}, {"title", "First direction card"},
                                {"body", "## Body\n"},
                                {"params", {{"escalateFallback", {{"afterSec", 300}}}}}});
            Check(rAdd.value("ok", false) && rAdd.value("number", "") == "108-1",
                  "direction_add creates a card: " + rAdd.dump());
            const std::string dirId = rAdd.value("directionId", "");
            Check(!dirId.empty(), "direction_add returns directionId");

            json rShowNum = h.Call({{"action", "direction_show"}, {"number", "108-1"},
                                    {"taskId", taskId}});
            Check(rShowNum.value("ok", false) && rShowNum.contains("card") &&
                      rShowNum["direction"].value("id", "") == dirId,
                  "direction_show accepts a card number: " + rShowNum.dump());
            json rShowId = h.Call({{"action", "direction_show"}, {"id", dirId}});
            Check(rShowId.value("ok", false) &&
                      rShowId["direction"].value("id", "") == dirId,
                  "direction_show accepts dir_<id>");
            json rList = h.Call({{"action", "direction_list"}, {"taskId", taskId}});
            Check(rList.value("ok", false) && !rList.value("directions", json::array()).empty(),
                  "direction_list returns the task's directions");
            json rEdit = h.Call({{"action", "direction_edit"}, {"taskId", taskId},
                                 {"number", "108-1"}, {"title", "Renamed direction card"}});
            Check(rEdit.value("ok", false), "direction_edit updates a planned card");
            json rRemove = h.Call({{"action", "direction_remove"}, {"taskId", taskId},
                                   {"number", "108-1"}});
            Check(rRemove.value("ok", false), "direction_remove deletes a planned card");
        }
    }

    // 16. PF-13: TryFastUnchangedVirtual hits on 2nd consecutive taskqueue_changes even with 0 BTs,
    //     and high-frequency polling actions do not grow the audit log per call.
    {
        IpcTestHarness h;

        json r1 = h.Call({{"action", "taskqueue_changes"}, {"since", 0}, {"virtual_since", 0}});
        Check(r1.value("ok", false) && r1.contains("virtual") && r1["virtual"].is_object(),
              "PF-13: 1st taskqueue_changes with virtual_since returns virtual block (0 BTs)");
        const uint64_t rev1 = r1.value("rev", uint64_t{0});
        const uint64_t vRev1 = r1["virtual"].value("rev", uint64_t{0});
        Check(vRev1 >= 1, "PF-13: virtual rev is >= 1 even when 0 BTs exist");

        json r2 = h.Call({{"action", "taskqueue_changes"}, {"since", rev1}, {"virtual_since", vRev1}});
        Check(r2.value("ok", false) && r2.contains("virtual") &&
                  r2["virtual"].value("rev", uint64_t{0}) == vRev1 &&
                  !r2["virtual"].value("reset", true) &&
                  r2["virtual"].value("rows", json::array()).empty() &&
                  r2["virtual"].value("removed", json::array()).empty(),
              "PF-13: 2nd consecutive taskqueue_changes hits TryFastUnchangedVirtual fast path with 0 BTs");

        json r3 = h.Call({{"action", "taskqueue_changes"}, {"since", rev1}, {"virtual_since", vRev1}});
        Check(r3.value("ok", false) && r3["virtual"].value("rev", uint64_t{0}) == vRev1 &&
                  !r3["virtual"].value("reset", true),
              "PF-13: 3rd consecutive taskqueue_changes stays on virtual fast path");

        // Audit log growth check for high-frequency polling actions.
        SYSTEMTIME st = {};
        GetLocalTime(&st);
        char dateBuf[32] = {};
        std::snprintf(dateBuf, sizeof(dateBuf), "%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
        const std::wstring auditPath = GetLogsDirectoryWide() + L"\\hancho_" + Utf8ToWide(dateBuf) + L".log";

        // Warm up once so any one-time initialization or periodic summary is settled.
        Check(h.Call({{"action", "get_usage_history"}}).value("ok", false), "PF-13: get_usage_history ok");
        Check(h.Call({{"action", "get_usage_daily"}}).value("ok", false), "PF-13: get_usage_daily ok");
        Check(h.Call({{"action", "config_get"}}).value("ok", false), "PF-13: config_get ok");

        const FileStamp auditBefore = GetFileStampWide(auditPath);
        const uint64_t sizeBefore = auditBefore.exists ? auditBefore.sizeBytes : 0;

        for (int i = 0; i < 20; ++i) {
            (void)h.Call({{"action", "get_usage_history"}});
            (void)h.Call({{"action", "get_usage_daily"}});
            (void)h.Call({{"action", "config_get"}});
        }

        const FileStamp auditAfter = GetFileStampWide(auditPath);
        const uint64_t sizeAfter = auditAfter.exists ? auditAfter.sizeBytes : 0;
        Check(sizeAfter == sizeBefore,
              "PF-13: high-freq polling (get_usage_history, get_usage_daily, config_get) does not grow audit log");
    }

    // 17. PF-13 (TEST-01): BtManager::TimerLoop does not keep reading/probing from disk when only finished BTs exist.
    {
        IpcTestHarness h;

        json quickBt = {
            {"id", "ipc-timerloop-finished"},
            {"summary", "Quick finished BT for TimerLoop idle check"},
            {"cwd", tempDirUtf8},
            {"root", {
                {"type", "job"},
                {"id", "done_job"},
                {"summary", "Exit 0"},
                {"command", "cmd /c exit 0"},
                {"timeoutSec", 30}
            }}
        };
        Check(h.Call({{"action", "bt_start"}, {"bt", quickBt}}).value("ok", false),
              "PF-13: bt_start quick finished BT ok");
        json rWait = h.Call({{"action", "bt_wait"}, {"id", "ipc-timerloop-finished"},
                             {"sinceVersion", 0}, {"timeoutMs", 15000}});
        Check(rWait.value("ok", false) && rWait.value("state", "") == "succeeded",
              "PF-13: quick BT finishes with state=succeeded");

        // Mark an engine down with an immediately-due probe deadline (probeInitialSec=0).
        // If TimerLoop were scanning disk when only finished BTs exist, it would call
        // RunDueHealthProbes and rewrite engine-health.json.
        const std::wstring ehPath = engine_health::DefaultPath();
        engine_health::Settings probeDueSettings;
        probeDueSettings.probeInitialSec = 0;
        const int64_t nowMs = engine_health::NowEpochMs();
        Check(engine_health::MarkDown(ehPath, "claude", "", "rate_limit", "synthetic down",
                                      nowMs - 5000, 0, probeDueSettings),
              "PF-13: engine_health::MarkDown seeds engine-health.json");

        const FileStamp ehBefore = GetFileStampWide(ehPath);
        const std::wstring btFile =
            PathJoinWide(GetLogsDirectoryWide(), L"behaviortrees\\ipc-timerloop-finished.json");
        const FileStamp btBefore = GetFileStampWide(btFile);

        Sleep(400);

        const FileStamp ehAfter = GetFileStampWide(ehPath);
        const FileStamp btAfter = GetFileStampWide(btFile);
        Check(ehBefore.exists && ehAfter.exists &&
                  ehBefore.mtime100ns == ehAfter.mtime100ns &&
                  ehBefore.sizeBytes == ehAfter.sizeBytes,
              "PF-13: TimerLoop does not read/probe engine-health.json when only finished BTs exist");
        Check(btBefore.exists && btAfter.exists &&
                  btBefore.mtime100ns == btAfter.mtime100ns &&
                  btBefore.sizeBytes == btAfter.sizeBytes,
              "PF-13: TimerLoop does not rewrite finished BT file on disk while idle");

        engine_health::MarkHealthy(ehPath, "claude", "", "test cleanup", engine_health::NowEpochMs());

        // resource_resolve_links is off by default and takes effect through config_set.
        {
            json cfg0 = h.Call({{"action", "config_get"}});
            Check(cfg0.contains("config") && !cfg0["config"].value("resource_resolve_links", true) &&
                      !h.tqm.GetResourceResolveLinks(),
                  "resource_resolve_links is off by default");
            h.Call({{"action", "config_set"}, {"patch", {{"resource_resolve_links", true}}}});
            Check(h.tqm.GetResourceResolveLinks(), "config_set turns resource_resolve_links on");
            h.Call({{"action", "config_set"}, {"patch", {{"resource_resolve_links", false}}}});
            Check(!h.tqm.GetResourceResolveLinks(), "config_set turns resource_resolve_links off");
        }

        // GUI-01 (TEST-01): config_set persists window_placement and *_column_widths through Core IPC.
        json layoutCfg = {
            {"window_placement", {
                {"flags", 0}, {"show_cmd", 1},
                {"min_x", -1}, {"min_y", -1},
                {"max_x", -1}, {"max_y", -1},
                {"left", 150}, {"top", 90}, {"right", 1450}, {"bottom", 950}
            }},
            {"process_list_column_widths", {60, 140, 90, 85, 110, 95, 70, 75, 80, 100, 130, 150, 170, 210}},
            {"task_list_column_widths", {155, 325, 108, 102, 152, 107, 118, 195, 112, 84, 154, 245, 185, 165}}
        };
        json setResp = h.Call({{"action", "config_set"}, {"config", layoutCfg}});
        Check(setResp.value("ok", false), "GUI-01: config_set with window_placement and *_column_widths ok");
        json getResp = h.Call({{"action", "config_get"}});
        Check(getResp.value("ok", false) && getResp.contains("config") &&
                  getResp["config"].contains("window_placement") &&
                  getResp["config"]["window_placement"].value("left", 0) == 150 &&
                  getResp["config"].contains("process_list_column_widths") &&
                  getResp["config"]["process_list_column_widths"].size() == 14 &&
                  getResp["config"].contains("task_list_column_widths") &&
                  getResp["config"]["task_list_column_widths"].size() == 14,
              "GUI-01: config_get returns persisted window_placement and *_column_widths");
    }

    RemoveDirRecursive(tempDirW);
    std::printf("%s (%d passed, %d failures)\n", g_failures ? "FAILED" : "ALL PASSED", g_passes, g_failures);
    return g_failures ? 1 : 0;
}
