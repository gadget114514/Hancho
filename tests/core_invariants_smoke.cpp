// Checks the rules in doc/core-invariants.md (R1..R11) against the real managers.
//
// The step commands write what really happened to truth.txt, so the rules compare Hancho's
// view with the facts instead of comparing one Hancho view with another.

#include "bt_integration_smoke_common.h"
#include "bt_stall.h"
#include "behavior_tree_smoke_common.h"
#include "engine_health.h"
#include "llm_config.h"

#include <algorithm>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <vector>

using namespace bt_int_test;

namespace bt_test {
int g_failures = 0;
int g_passes = 0;
}  // namespace bt_test

namespace {

int64_t NowMs() { return static_cast<int64_t>(GetTickCount64()); }

// ---- Checks for the CR scenarios (CR-12, CR-14..CR-19) -----------------------------------------
// Each raw scenario sets its own data directory and uses CrCheck; failures are counted in
// g_failures, so a scenario fails when any of its checks fail.
bool CrCheck(bool cond, const std::string& msg) {
    if (cond) {
        ++g_passes;
        return true;
    }
    ++g_failures;
    std::printf("FAIL: %s\n", msg.c_str());
    std::fflush(stdout);
    return false;
}

int CountSub(const std::string& s, const std::string& needle) {
    if (needle.empty()) return 0;
    int n = 0;
    for (size_t p = s.find(needle); p != std::string::npos; p = s.find(needle, p + needle.size())) ++n;
    return n;
}

// Copies a directory tree (for a disk snapshot taken while a job is running).
bool CopyTree(const std::wstring& src, const std::wstring& dst) {
    CreateDirectoryW(dst.c_str(), nullptr);
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW((src + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return true;
    bool ok = true;
    do {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        const std::wstring s = src + L"\\" + name;
        const std::wstring d = dst + L"\\" + name;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) ok = CopyTree(s, d) && ok;
        else ok = (CopyFileW(s.c_str(), d.c_str(), FALSE) != 0) && ok;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

std::string JobStateOf(TaskQueueManager& tqm, const std::string& id) {
    std::string err;
    const json doc = json::parse(tqm.TaskQueueGet(id, false, 0, err), nullptr, false);
    if (!doc.is_object() || !doc.value("ok", false) || !doc.contains("job") || !doc["job"].is_object())
        return "";
    return doc["job"].value("state", std::string());
}

json JobDocOf(TaskQueueManager& tqm, const std::string& id) {
    std::string err;
    const json doc = json::parse(tqm.TaskQueueGet(id, false, 0, err), nullptr, false);
    if (!doc.is_object() || !doc.value("ok", false) || !doc.contains("job") || !doc["job"].is_object())
        return json::object();
    return doc["job"];
}

bool WaitJob(TaskQueueManager& tqm, const std::string& id, const std::string& want, int ms) {
    const int64_t end = NowMs() + ms;
    while (NowMs() < end) {
        if (JobStateOf(tqm, id) == want) return true;
        Sleep(100);
    }
    return JobStateOf(tqm, id) == want;
}

bool WaitJobTerminal(TaskQueueManager& tqm, const std::string& id, int ms) {
    const int64_t end = NowMs() + ms;
    while (NowMs() < end) {
        const std::string s = JobStateOf(tqm, id);
        if (s == "succeeded" || s == "failed" || s == "cancelled") return true;
        Sleep(100);
    }
    const std::string s = JobStateOf(tqm, id);
    return s == "succeeded" || s == "failed" || s == "cancelled";
}

bool WaitFileHas(const std::wstring& path, const std::string& needle, int ms) {
    const int64_t end = NowMs() + ms;
    while (NowMs() < end) {
        if (ReadFileUtf8Wide(path).find(needle) != std::string::npos) return true;
        Sleep(100);
    }
    return ReadFileUtf8Wide(path).find(needle) != std::string::npos;
}

bool WaitDirState(TaskQueueManager& tqm, const std::string& dirId, const std::string& want, int ms) {
    const int64_t end = NowMs() + ms;
    while (NowMs() < end) {
        if (tqm.DirectionState(dirId).value("state", std::string()) == want) return true;
        Sleep(100);
    }
    return tqm.DirectionState(dirId).value("state", std::string()) == want;
}

std::string DirStateOf(TaskQueueManager& tqm, const std::string& dirId) {
    return tqm.DirectionState(dirId).value("state", std::string());
}

// CR-12: Core is forced to stop while a job runs. The snapshot on disk is loaded by a new core:
// the interrupted attempt must not stay running, it runs again once, the old process must not keep
// working, and unreadable record files must be skipped without losing the other records.
void RawCr12(const std::wstring& dir) {
    const std::wstring a = dir + L"\\a";
    const std::wstring b = dir + L"\\b";
    const std::wstring work = a + L"\\work";
    CreateDirectoryW(dir.c_str(), nullptr);
    CreateDirectoryW(a.c_str(), nullptr);
    CreateDirectoryW(work.c_str(), nullptr);
    const std::wstring bat = dir + L"\\step.bat";
    WriteFileAtomicWide(bat,
        "@echo off\r\n"
        "echo start %1 >>truth.txt\r\n"
        "ping -n 4 127.0.0.1 >nul\r\n"
        "echo ok %1 >>truth.txt\r\n"
        "exit /b 0\r\n");
    const std::string cmd = QuoteCommandArg(WideToUtf8(bat)) + " CR12";
    SetDataDirectoryOverride(a);
    std::string taskId, dirId;
    {
        TestHarness h;
        std::string err;
        const json t = json::parse(h.tqm.TaskCreate("CR12", "crash", "", "", err,
                                                     json{{"escalateFallback", {{"afterSec", 300}}}}.dump()),
                                   nullptr, false);
        taskId = t.value("id", std::string());
        err.clear();
        const json c = json::parse(h.tqm.CardAdd(taskId, "a", "A", "body", {}, "card", "{}", "", err),
                                   nullptr, false);
        dirId = c.value("directionId", std::string());
        CrCheck(!taskId.empty() && !dirId.empty(), "CR-12: task and card created: " + err);
        const std::string jobs =
            "[{\"id\":\"CR12-J\",\"summary\":\"slow\",\"command\":\"" + JsonEscape(cmd) +
            "\",\"cwd\":\"" + JsonEscape(WideToUtf8(work)) +
            "\",\"timeout_sec\":30,\"max_attempts\":2}]";
        const json add = json::parse(h.tqm.TaskQueueAdd("cr12q", jobs, 1, "", err), nullptr, false);
        CrCheck(add.value("ok", false), "CR-12: slow job added: " + err);
        CrCheck(WaitJob(h.tqm, "CR12-J", "running", 10000), "CR-12: slow job started");
        CrCheck(WaitFileHas(work + L"\\truth.txt", "start CR12", 5000), "CR-12: the step wrote its start line");
        CrCheck(CopyTree(a, b), "CR-12: disk snapshot taken while the job runs");
    }
    // The old core and its child are gone now. Corrupt files in the snapshot must be skipped.
    WriteFileAtomicWide(b + L"\\directions\\dir_999998.json", "{ not json");
    WriteFileAtomicWide(b + L"\\directions\\dir_999997.json", "");
    WriteFileAtomicWide(b + L"\\tasks\\task_999998.json", "");
    SetDataDirectoryOverride(b);
    {
        TestHarness h2;
        std::string err;
        const json ts = json::parse(h2.tqm.TaskShow(taskId, 0, err), nullptr, false);
        CrCheck(ts.value("ok", false), "CR-12: the task loads despite corrupt files in the snapshot");
        const json ds = json::parse(h2.tqm.DirectionShow(dirId, err), nullptr, false);
        CrCheck(ds.value("ok", false), "CR-12: the card/direction loads despite corrupt files");
        CrCheck(WaitJob(h2.tqm, "CR12-J", "succeeded", 20000),
                "CR-12: the interrupted job runs again and succeeds after restart (state=" +
                    JobStateOf(h2.tqm, "CR12-J") + ")");
        const json jd = JobDocOf(h2.tqm, "CR12-J");
        bool firstInterrupted = false;
        if (jd.contains("attempts") && jd["attempts"].is_array() && !jd["attempts"].empty())
            firstInterrupted = jd["attempts"][0].value("reason", std::string()) == "interrupted";
        CrCheck(firstInterrupted, "CR-12: the attempt that was running at the stop is recorded as interrupted");
        const std::string truth = ReadFileUtf8Wide(work + L"\\truth.txt");
        CrCheck(CountSub(truth, "start CR12") == 2,
                "CR-12: the killed step and its one retry each started once (" + truth + ")");
        CrCheck(CountSub(truth, "ok CR12") == 1,
                "CR-12: only the retry finished; the old process did not keep working (" + truth + ")");
    }
}

class CrFakeHealth : public IBtEngineHealth {
public:
    std::set<std::string> down;
    std::vector<std::pair<std::string, std::string>> consult;
    bool IsDown(const std::string& engine, const std::string& model) const override {
        return down.count(engine + "/" + model) > 0;
    }
    void MarkDown(const std::string& engine, const std::string& model, const std::string&,
                  const std::string&, int64_t) override {
        down.insert(engine + "/" + model);
    }
    std::vector<std::pair<std::string, std::string>> Candidates(const std::string& list) const override {
        return list == "consult" ? consult : std::vector<std::pair<std::string, std::string>>{};
    }
};

std::string CrEscalateDef(const std::string& id, const std::string& expect = R"(["approve","reject"])",
                          int timeoutSec = 500, bool fallback = true, const std::string& responder = "") {
    std::string s = "{\"id\":\"" + id + "\",\"root\":{\"type\":\"sequence\",\"children\":["
        "{\"type\":\"job\",\"id\":\"prep\",\"summary\":\"prep\",\"command\":\"prep\",\"timeoutSec\":30},"
        "{\"type\":\"escalate\",\"id\":\"ask\",\"question\":\"Ship?\",\"expect\":" + expect + ","
        "\"timeoutSec\":" + std::to_string(timeoutSec);
    if (!responder.empty()) s += ",\"responder\":\"" + responder + "\"";
    if (fallback) s += ",\"fallback\":{\"afterSec\":10}";
    s += "}]}}";
    return s;
}

// CR-14: waiting on a supervisor LLM, an automatic LLM, or a person.
void RawCr14(const std::wstring& dir) {
    CreateDirectoryW(dir.c_str(), nullptr);
    SetDataDirectoryOverride(dir);
    bt_test::FakeEngineCatalog catalog;
    std::string err;

    // 1. The wait survives a restart with the same responder; the answer is accepted once and a
    //    duplicate answer is refused with a reason.
    {
        bt_test::FakeJobRunner runner;
        BehaviorTree bt;
        CrCheck(bt.LoadDefinition(CrEscalateDef("cr14-a"), &catalog, err), "CR-14: load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("cr14-a-prep-1", true, 0, "", "ok", 1100);
        CrCheck(bt.State() == "waitForLLM(SV)", "CR-14: escalate waits in waitForLLM(SV)");
        const std::string saved = bt.ToStateJson();
        bt_test::FakeJobRunner runner2;
        BehaviorTree restored;
        CrCheck(restored.LoadFromStateJson(saved, &catalog, 1500, err), "CR-14: restore: " + err);
        restored.SetJobRunner(&runner2);
        CrCheck(restored.State() == "waitForLLM(SV)" && restored.NodeState("ask") == "running",
                "CR-14: after restart the same gate still waits for the supervisor");
        CrCheck(restored.Resume("ask", "approve", "checked", {}, 2000, err),
                "CR-14: the answer is accepted after restart: " + err);
        const std::string stateAfter = restored.State();
        CrCheck(!restored.Resume("ask", "approve", "again", {}, 2100, err) && !err.empty(),
                "CR-14: a second identical answer is refused with a reason (" + err + ")");
        CrCheck(restored.State() == stateAfter, "CR-14: the refused duplicate does not change the tree state");
    }
    // 2. A person's wait (responder user) keeps its responder across restart too.
    {
        const std::string userDef =
            R"({"id":"cr14-user","root":{"type":"sequence","children":[)"
            R"({"type":"job","id":"prep","summary":"prep","command":"prep","timeoutSec":30},)"
            R"({"type":"escalate","id":"ask","question":"Q?","responder":"user"}]}})";
        bt_test::FakeJobRunner runner;
        BehaviorTree bt;
        CrCheck(bt.LoadDefinition(userDef, &catalog, err), "CR-14 user: load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("cr14-user-prep-1", true, 0, "", "ok", 1100);
        CrCheck(bt.State() == "waitingForUser", "CR-14 user: waits for a person, got " + bt.State());
        BehaviorTree restored;
        bt_test::FakeJobRunner runner2;
        CrCheck(restored.LoadFromStateJson(bt.ToStateJson(), &catalog, 1500, err), "CR-14 user: restore: " + err);
        restored.SetJobRunner(&runner2);
        CrCheck(restored.State() == "waitingForUser",
                "CR-14 user: after restart it still waits for a person, got " + restored.State());
        CrCheck(restored.Resume("ask", "approve", "person answered", {}, 2000, err),
                "CR-14 user: a person's answer is accepted after restart: " + err);
    }
    // 3. A responder that never appears must not leave the tree waiting silently forever: the
    //    timeout fails the gate with a reason (or defaults to stop when stop is allowed).
    {
        bt_test::FakeJobRunner runner;
        BehaviorTree bt;
        CrCheck(bt.LoadDefinition(CrEscalateDef("cr14-to", R"(["approve"])", 5, false), &catalog, err),
                "CR-14 timeout: load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("cr14-to-prep-1", true, 0, "", "ok", 1100);
        bt.OnTimer(7000);
        CrCheck(bt.State() == "failed" && bt.NodeDetail("ask") == "escalationTimeout",
                "CR-14 timeout: an unanswered gate fails with a reason (state=" + bt.State() +
                    ", detail=" + bt.NodeDetail("ask") + ")");
    }
    {
        bt_test::FakeJobRunner runner;
        BehaviorTree bt;
        CrCheck(bt.LoadDefinition(CrEscalateDef("cr14-tostop", R"(["approve","stop"])", 5, false), &catalog, err),
                "CR-14 stop: load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("cr14-tostop-prep-1", true, 0, "", "ok", 1100);
        bt.OnTimer(7000);
        bool hasTimeoutEvent = false;
        for (const auto& e : bt.Events())
            if (e.type == "escalationTimeout" && e.detail.find("no answer") != std::string::npos) hasTimeoutEvent = true;
        CrCheck(bt.State() == "failed" && hasTimeoutEvent,
                "CR-14 stop: an unanswered gate defaults to stop with a recorded reason");
    }
    // 4. Cancel and answer in both orders give a consistent result.
    {
        bt_test::FakeJobRunner runner;
        BehaviorTree bt;
        CrCheck(bt.LoadDefinition(CrEscalateDef("cr14-cancel"), &catalog, err), "CR-14 cancel: load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("cr14-cancel-prep-1", true, 0, "", "ok", 1100);
        bt.Cancel(1500);
        CrCheck(bt.State() == "cancelled", "CR-14 cancel: cancel wins while waiting");
        CrCheck(!bt.Resume("ask", "approve", "late answer", {}, 1600, err) && !err.empty(),
                "CR-14 cancel: a late answer after cancel is refused with a reason");
        CrCheck(bt.State() == "cancelled", "CR-14 cancel: the refused answer leaves the tree cancelled");
    }
    {
        bt_test::FakeJobRunner runner;
        BehaviorTree bt;
        CrCheck(bt.LoadDefinition(CrEscalateDef("cr14-answer-then-cancel"), &catalog, err),
                "CR-14 answer+cancel: load: " + err);
        bt.SetJobRunner(&runner);
        bt.Start(1000);
        bt.OnJobFinished("cr14-answer-then-cancel-prep-1", true, 0, "", "ok", 1100);
        CrCheck(bt.Resume("ask", "approve", "answer first", {}, 1500, err),
                "CR-14 answer+cancel: answer accepted first: " + err);
        const std::string afterAnswer = bt.State();
        bt.Cancel(1600);
        CrCheck(bt.State() == afterAnswer,
                "CR-14 answer+cancel: cancel after the answer does not overwrite the finished state");
    }
    // 5. A failed automatic LLM's failure reason reaches the supervisor in the tree events.
    {
        CrFakeHealth health;
        health.consult = {{"claude", "opus"}};
        bt_test::FakeJobRunner runner;
        BehaviorTree bt;
        CrCheck(bt.LoadDefinition(CrEscalateDef("cr14-auto"), &catalog, err), "CR-14 auto: load: " + err);
        bt.SetJobRunner(&runner);
        bt.SetEngineHealth(&health);
        bt.Start(1000);
        bt.OnJobFinished("cr14-auto-prep-1", true, 0, "", "ok", 1100);
        bt.OnTimer(11100);
        CrCheck(runner.startedWorkers.size() == 1, "CR-14 auto: the fallback LLM worker was launched");
        if (!runner.startedWorkers.empty()) {
            bt.OnJobFinished(runner.startedWorkers[0].proposedJobId, false, 1, "", "", 11200, "", "",
                             "boom-from-auto");
        }
        bool sawFailure = false;
        for (const auto& e : bt.Events()) {
            if (e.type == "escalationFallbackFailed" && e.detail.find("boom-from-auto") != std::string::npos)
                sawFailure = true;
        }
        CrCheck(bt.State() == "waitForLLM(SV)", "CR-14 auto: after the proxy LLM fails, it waits for the supervisor");
        CrCheck(sawFailure, "CR-14 auto: the automatic LLM's failure reason is kept in the tree events");
        CrCheck(!bt.GetEscalationPacketJson("ask").empty(),
                "CR-14 auto: the escalation packet is present for the supervisor");
    }
}

// CR-15: engine limits and stops (classification, retry decision, switch candidates, restore).
void RawCr15(const std::wstring& dir) {
    CreateDirectoryW(dir.c_str(), nullptr);
    SetDataDirectoryOverride(dir);
    namespace eh = engine_health;

    // 1. Log wording alone classifies a failure only for LLM worker jobs.
    {
        TaskQueueFailureInput in;
        in.jobId = "J";
        in.jobName = "j";
        in.taskqueue = "q";
        in.attempt = 1;
        in.maxAttempts = 1;
        in.endKind = "failed";
        in.exitCode = 1;
        in.expectedExitCode = 0;
        in.logFile = "C:/logs/J.log";
        in.logText = "[PASS] halves to 2 on rate_limit\nError: 429 rate limit exceeded\n";
        in.logFirstLine = 1;
        in.logLastLine = 2;
        in.command = "cmd /c test.exe";
        CrCheck(ClassifyTaskQueueFailure(in).failureClass == "exit_nonzero",
                "CR-15: a plain job's log wording is not classified as rate_limited");
        in.logText = "Error: rate limit exceeded (429)\n";
        in.engine = "claude";
        CrCheck(ClassifyTaskQueueFailure(in).failureClass == "rate_limited",
                "CR-15: a worker job's rate-limit log line is still classified as rate_limited");
        in.engine.clear();
        in.logText = "Error: authentication failed\n";
        CrCheck(ClassifyTaskQueueFailure(in).failureClass == "exit_nonzero",
                "CR-15: a plain job's auth wording is not classified as auth_error");
    }
    // 2. Retry decision: rate-limit wait does not use an attempt; never/max attempts stop the job.
    {
        TaskQueueJob j;
        j.maxAttempts = 3;
        j.retry.configured = true;
        j.retry.waitForRateLimit = true;
        TaskQueueRetryDecision d = DecideTaskQueueRetry(j, "rate_limited", 1, true);
        CrCheck(d.action == TaskQueueRetryAction::WaitForRateLimit && !d.consumesAttempt,
                "CR-15: rate_limited waits for the reset without using up an attempt");
        d = DecideTaskQueueRetry(j, "exit_nonzero", 3, true);
        CrCheck(d.action == TaskQueueRetryAction::GiveUp, "CR-15: attempts at max stop the job");
        j.retry.never = {"rate_limited"};
        d = DecideTaskQueueRetry(j, "rate_limited", 1, true);
        CrCheck(d.action == TaskQueueRetryAction::GiveUp, "CR-15: retry.never stops at once");
    }
    // 3. Engine switch: approved worker-list candidate replaces both engine and model, and the
    //    original engine recovering does not rewrite a job that is already running.
    WriteFileAtomicWide(dir + L"\\config.json",
        R"({"engine_health":{"probe_initial_sec":1,"probe_max_sec":2,"probe_timeout_sec":3}})");
    WriteFileAtomicWide(dir + L"\\engines.json",
        R"({"engines":{"okdummy":{"command":"cmd /c echo OK","stream":"dummy","models":["m1"]}},"default":"okdummy"})");
    const std::wstring healthPath = eh::DefaultPath();
    RemoveFileWide(healthPath);
    RemoveFileWide(eh::EventsPath());
    const std::wstring llmPath = llm::DefaultPath();
    RemoveFileWide(llmPath);
    llm::Add(llmPath, "worker", "swA", "mA", "", 1, true, "", "dashboard", "");
    llm::Add(llmPath, "worker", "swB", "mB", "", 2, true, "", "dashboard", "");
    const eh::Settings settings = eh::LoadSettings();
    {
        TestHarness h;
        std::string err;
        eh::MarkDown(healthPath, "swA", "mA", "startup_hang", "no events", eh::NowEpochMs(), 0, settings);
        const json add = json::parse(h.tqm.TaskQueueAdd("cr15q",
            R"([{"id":"CR15-SW","summary":"switch","command":"cmd /c echo OK -Engine swA -Model mA","timeout_sec":10,"max_attempts":1}])",
            1, "", err), nullptr, false);
        CrCheck(add.value("ok", false), "CR-15: switch job added: " + err);
        CrCheck(WaitJob(h.tqm, "CR15-SW", "succeeded", 12000), "CR-15: job runs on the switch candidate");
        const json sw = JobDocOf(h.tqm, "CR15-SW");
        const std::string swCmd = sw.value("command", std::string());
        CrCheck(swCmd.find("-Engine swB") != std::string::npos && swCmd.find("-Model mB") != std::string::npos,
                "CR-15: the switched command replaces both engine and model: " + swCmd);
        CrCheck(sw.value("notes", std::string()).find("worker list #2") != std::string::npos,
                "CR-15: the switch records the approving list row in notes");

        // A running job is not rewritten when the original engine recovers.
        const std::wstring slowBat = dir + L"\\slow.bat";
        WriteFileAtomicWide(slowBat,
            "@echo off\r\nping -n 3 127.0.0.1 >nul\r\nexit /b 0\r\n");
        const std::string slowCmd = QuoteCommandArg(WideToUtf8(slowBat)) + " -Engine swA -Model mA";
        eh::MarkDown(healthPath, "swA", "mA", "startup_hang", "no events", eh::NowEpochMs(), 0, settings);
        const json addRun = json::parse(h.tqm.TaskQueueAdd("cr15q",
            "[{\"id\":\"CR15-RUN\",\"summary\":\"run\",\"command\":\"" + JsonEscape(slowCmd) +
            "\",\"cwd\":\"" + JsonEscape(WideToUtf8(dir)) + "\",\"timeout_sec\":30,\"max_attempts\":1}]",
            1, "", err), nullptr, false);
        CrCheck(addRun.value("ok", false), "CR-15: running job added: " + err);
        CrCheck(WaitJob(h.tqm, "CR15-RUN", "running", 12000), "CR-15: the switched job starts running");
        eh::SyncManualProbe(healthPath, "swA", "mA", true, "", "ok", eh::NowEpochMs(), settings);
        Sleep(1200);
        const json runDoc = JobDocOf(h.tqm, "CR15-RUN");
        const std::string runCmd = runDoc.value("command", std::string());
        CrCheck(runCmd.find("-Engine swB") != std::string::npos && runCmd.find("-Model mB") != std::string::npos,
                "CR-15: recovery of the original engine does not rewrite a running job: " + runCmd);
        CrCheck(WaitJob(h.tqm, "CR15-RUN", "succeeded", 12000), "CR-15: the switched running job finishes");
    }
    // 4. With no usable candidate left the job stays pending with a reason, not spinning.
    {
        TestHarness h;
        std::string err;
        eh::MarkDown(healthPath, "swA", "mA", "startup_hang", "no events", eh::NowEpochMs(), 0, settings);
        eh::MarkDown(healthPath, "swB", "mB", "startup_hang", "no events", eh::NowEpochMs(), 0, settings);
        const json addNone = json::parse(h.tqm.TaskQueueAdd("cr15n",
            R"([{"id":"CR15-NONE","summary":"none","command":"cmd /c echo OK -Engine swA -Model mA","timeout_sec":10,"max_attempts":1}])",
            1, "", err), nullptr, false);
        CrCheck(addNone.value("ok", false), "CR-15: job with no usable candidate added: " + err);
        bool heldWithReason = false;
        const int64_t end = NowMs() + 5000;
        while (NowMs() < end) {
            const json jd = JobDocOf(h.tqm, "CR15-NONE");
            const std::string hr = jd.value("hold_reason", std::string());
            if (jd.value("state", std::string()) == "pending" && hr.find("engine down") != std::string::npos) {
                heldWithReason = true;
                break;
            }
            Sleep(100);
        }
        CrCheck(heldWithReason, "CR-15: with every candidate down the job stays pending and shows engine down");
        h.tqm.TaskQueueCancel("CR15-NONE", err);
    }
}

// CR-16: stalled work detection (pure decision and tracker, from doc/core-invariants.md / bt_stall.h).
void RawCr16(const std::wstring& dir) {
    CreateDirectoryW(dir.c_str(), nullptr);
    SetDataDirectoryOverride(dir);
    using M = std::map<std::string, TaskQueueStallJob>;
    auto job = [](const std::string& id, const std::string& state) {
        TaskQueueStallJob j;
        j.found = true;
        j.id = id;
        j.state = state;
        j.taskqueue = "q";
        j.updatedAt = "2026-12-25T10:00:00";
        return j;
    };
    auto dep = [](const std::string& id, bool satisfied) {
        TaskQueueStallDep d;
        d.id = id;
        d.found = true;
        d.satisfied = satisfied;
        return d;
    };
    auto tree = [](const std::string& id, const std::vector<std::string>& jobIds) {
        BtStallTree t;
        t.id = id;
        t.state = "running";
        t.queueName = "q";
        t.queue.found = true;
        t.jobIds = jobIds;
        return t;
    };
    const int64_t now = 100000;
    // Progress and waits are recognized (a normal wait is not a stall).
    {
        M jobs = {{"j1", job("j1", "running")}};
        CrCheck(ClassifyBtProgress(tree("bt1", {"j1"}), jobs, now).kind == BtProgressKind::Progressing,
                "CR-16: a running job is progressing");
    }
    {
        BtStallTree t = tree("bt1", {});
        t.nextWakeMs = now + 5000;
        CrCheck(ClassifyBtProgress(t, {}, now).kind == BtProgressKind::Progressing,
                "CR-16: a timer in the future is progressing");
        t.nextWakeMs = now - 1;
        CrCheck(ClassifyBtProgress(t, {}, now).kind == BtProgressKind::Stuck,
                "CR-16: a timer already past is not progress");
    }
    {
        M jobs = {{"j1", job("j1", "pending")}};
        jobs["j1"].holdReason = "engine down: agy/m1";
        BtStallTree t = tree("bt1", {"j1"});
        t.waitingForEngine = true;
        CrCheck(ClassifyBtProgress(t, jobs, now).kind == BtProgressKind::Progressing,
                "CR-16: a job held by an engine is progressing");
    }
    {
        M jobs = {{"j1", job("j1", "pending")}, {"d1", job("d1", "running")}};
        jobs["j1"].dependsOn = {dep("d1", false)};
        CrCheck(ClassifyBtProgress(tree("bt1", {"j1"}), jobs, now).kind == BtProgressKind::Waiting,
                "CR-16: waiting on a running dependency is waiting, not stuck");
    }
    {
        M jobs = {{"j1", job("j1", "pending")}, {"h1", job("h1", "running")}};
        jobs["j1"].blockedBy = "h1";
        CrCheck(ClassifyBtProgress(tree("bt1", {"j1"}), jobs, now).kind == BtProgressKind::Waiting,
                "CR-16: waiting for a lock held by a running job is waiting");
    }
    {
        M jobs = {{"j1", job("j1", "pending")}};
        jobs["j1"].retryScheduled = true;
        CrCheck(ClassifyBtProgress(tree("bt1", {"j1"}), jobs, now).kind == BtProgressKind::Progressing,
                "CR-16: a job scheduled to retry is progressing");
        jobs["j1"].state = "waitingForPermit";
        CrCheck(ClassifyBtProgress(tree("bt1", {"j1"}), jobs, now).kind == BtProgressKind::Waiting,
                "CR-16: waiting for a permit is waiting");
        jobs["j1"].state = "waitingForUser";
        CrCheck(ClassifyBtProgress(tree("bt1", {"j1"}), jobs, now).kind == BtProgressKind::Waiting,
                "CR-16: waiting for a person is waiting");
    }
    // A job with no reason is stuck (and the tree's own job is named).
    {
        M jobs = {{"j1", job("j1", "pending")}};
        const BtStallVerdict v = ClassifyBtProgress(tree("bt1", {"j1"}), jobs, now);
        CrCheck(v.kind == BtProgressKind::Stuck && v.jobId == "j1",
                "CR-16: a pending job with no reason is stuck and names the job");
        const BtStallVerdict v2 = ClassifyBtProgress(tree("bt1", {"j1"}), jobs, now + 5000);
        CrCheck(v2.reason == v.reason, "CR-16: the stuck reason does not change with the observation time");
    }
    // A person stopping work is not a stall.
    {
        M jobs = {{"j1", job("j1", "pending")}};
        jobs["j1"].jobPaused = true;
        CrCheck(ClassifyBtProgress(tree("bt1", {"j1"}), jobs, now).kind == BtProgressKind::StoppedOnPurpose,
                "CR-16: a paused job is stopped on purpose");
        jobs["j1"].jobPaused = false;
        jobs["j1"].queue.paused = true;
        jobs["j1"].queue.pausedBy = "user";
        jobs["j1"].queue.pausedAtMs = 1000;
        const BtStallVerdict v = ClassifyBtProgress(tree("bt1", {"j1"}), jobs, now);
        CrCheck(v.kind == BtProgressKind::StoppedOnPurpose && v.stoppedBy == "user",
                "CR-16: a paused queue is stopped on purpose and names the person");
    }
    {
        BtStallTree t = tree("bt1", {});
        t.state = "paused";
        t.updatedAt = "2026-12-25T10:00:00";
        CrCheck(ClassifyBtProgress(t, {}, now).kind == BtProgressKind::StoppedOnPurpose,
                "CR-16: a paused tree is stopped on purpose");
    }
    // The tracker handles one stop once, at 60 s, and never handles a stop on purpose.
    {
        BtStallVerdict stuck;
        stuck.kind = BtProgressKind::Stuck;
        stuck.reason = "x";
        BtStallTracker t;
        int handled = 0;
        int64_t handledAt = -1;
        for (int64_t ms = 1000; ms <= 120000; ms += 1000) {
            if (t.Observe("bt1", stuck, ms)) { ++handled; handledAt = ms; }
        }
        CrCheck(handled == 1 && handledAt == 61000,
                "CR-16: a stop is handled once, 60 s after it is first seen (handled=" + std::to_string(handled) +
                    " at " + std::to_string(handledAt) + ")");
        BtStallVerdict progressing;
        progressing.kind = BtProgressKind::Progressing;
        CrCheck(!t.Observe("bt1", progressing, 130000), "CR-16: progress is never handled as a stall");
        BtStallTracker paused;
        BtStallVerdict stopped;
        stopped.kind = BtProgressKind::StoppedOnPurpose;
        bool any = false;
        for (int64_t ms : {0LL, 60000LL, 600000LL, 3600000LL}) any = any || paused.Observe("bt2", stopped, ms);
        CrCheck(!any, "CR-16: a stop on purpose never escalates as a stall");
        M jobs = {{"j1", job("j1", "pending")}};
        jobs["j1"].queue.paused = true;
        jobs["j1"].queue.pausedBy = "user";
        jobs["j1"].queue.pausedAtMs = 1000;
        const BtStallVerdict pv = ClassifyBtProgress(tree("bt4", {"j1"}), jobs, 1000);
        BtStallTracker pqt;
        bool pqAny = false;
        for (int64_t ms : {1000LL, 61000LL, 600000LL}) pqAny = pqAny || pqt.Observe("bt4", pv, ms);
        CrCheck(pv.kind == BtProgressKind::StoppedOnPurpose && !pqAny,
                "CR-16: a paused queue's wait never escalates as a stall");
    }
}

// CR-17: resource contention (locks released on every ending, queued-but-not-ready jobs do not
// block later jobs, no wait cycles, priority does not starve low jobs, cwd/host normalization).
void RawCr17(const std::wstring& dir) {
    CreateDirectoryW(dir.c_str(), nullptr);
    SetDataDirectoryOverride(dir);
    const std::wstring work = dir + L"\\work";
    CreateDirectoryW(work.c_str(), nullptr);
    const std::string cwd = JsonEscape(WideToUtf8(work));

    // Pure checks: path normalization and host separation.
    {
        TaskQueueResources a, b;
        a.write = {"res.txt"};
        b.write = {"res.txt"};
        std::string res;
        CrCheck(FindResourceConflict(a, "C:\\Work\\Prj", b, "c:/work/prj/", res),
                "CR-17: cwd case, slash and trailing separator do not make the same resource different");
        CrCheck(!FindResourceConflict(a, "C:/w", "hostA", b, "C:/w", "hostB", res),
                "CR-17: the same path on different hosts is not a conflict");
        TaskQueueResources r1, r2;
        r1.read = {"res.txt"};
        r2.read = {"res.txt"};
        CrCheck(!FindResourceConflict(r1, "C:/w", r2, "C:/w", res),
                "CR-17: two readers do not conflict");
        CrCheck(FindResourceConflict(r1, "C:/w", b, "C:/w", res),
                "CR-17: a reader conflicts with a writer");
        CrCheck(ResourcesOverlap(NormalizeResource("Foo.cs", "C:/w"), NormalizeResource("src/foo.cs", "C:/w")),
                "CR-17: a bare file name matches a path below cwd");
    }
    auto jobsJson = [&](const std::vector<std::string>& entries) {
        std::string s = "[";
        for (size_t i = 0; i < entries.size(); ++i) {
            if (i) s += ",";
            s += entries[i];
        }
        return s + "]";
    };
    auto entry = [&](const std::string& id, const std::string& cmd, const std::string& res,
                     const std::string& extra = "", int timeoutSec = 30) {
        return "{\"id\":\"" + id + "\",\"summary\":\"" + id + "\",\"command\":\"" + cmd +
               "\",\"cwd\":\"" + cwd + "\",\"timeout_sec\":" + std::to_string(timeoutSec) +
               ",\"max_attempts\":1" + (res.empty() ? "" : ",\"resources\":{\"write\":[\"" + res + "\"]}") +
               extra + "}";
    };
    TestHarness h;
    std::string err;
    auto add = [&](const std::string& tq, const std::vector<std::string>& entries, int conc) {
        const json r = json::parse(h.tqm.TaskQueueAdd(tq, jobsJson(entries), conc, "", err), nullptr, false);
        return r.value("ok", false);
    };
    // Holder succeeds -> waiter runs.
    CrCheck(add("cr17q1", {entry("S-H", "ping -n 3 127.0.0.1", "cr17s.txt"),
                           entry("S-W", "cmd /c exit 0", "cr17s.txt")}, 2), "CR-17: success pair added: " + err);
    CrCheck(WaitJob(h.tqm, "S-H", "running", 5000), "CR-17: holder starts");
    Sleep(400);
    CrCheck(JobStateOf(h.tqm, "S-W") == "pending", "CR-17: waiter waits while the holder runs");
    CrCheck(WaitJob(h.tqm, "S-W", "succeeded", 15000), "CR-17: waiter runs after the holder succeeds");
    // Holder fails -> waiter runs.
    CrCheck(add("cr17q2", {entry("F-H", "cmd /c exit 1", "cr17f.txt"),
                           entry("F-W", "cmd /c exit 0", "cr17f.txt")}, 2), "CR-17: failure pair added: " + err);
    CrCheck(WaitJob(h.tqm, "F-H", "failed", 8000) && WaitJob(h.tqm, "F-W", "succeeded", 8000),
            "CR-17: waiter runs after the holder fails");
    // Holder cancelled -> waiter runs.
    CrCheck(add("cr17q3", {entry("C-H", "ping -n 30 127.0.0.1", "cr17c.txt"),
                           entry("C-W", "cmd /c exit 0", "cr17c.txt")}, 2), "CR-17: cancel pair added: " + err);
    CrCheck(WaitJob(h.tqm, "C-H", "running", 5000), "CR-17: cancel holder starts");
    Sleep(400);
    CrCheck(JobStateOf(h.tqm, "C-W") == "pending", "CR-17: waiter waits for the cancel holder");
    CrCheck(json::parse(h.tqm.TaskQueueCancel("C-H", err), nullptr, false).value("ok", false),
            "CR-17: holder cancelled: " + err);
    CrCheck(WaitJob(h.tqm, "C-H", "cancelled", 5000) && WaitJob(h.tqm, "C-W", "succeeded", 8000),
            "CR-17: waiter runs after the holder is cancelled");
    // Holder times out -> waiter runs.
    CrCheck(add("cr17q4", {entry("T-H", "ping -n 20 127.0.0.1", "cr17t.txt", "", 1),
                           entry("T-W", "cmd /c exit 0", "cr17t.txt")}, 2), "CR-17: timeout pair added: " + err);
    CrCheck(WaitJob(h.tqm, "T-H", "failed", 10000) && WaitJob(h.tqm, "T-W", "succeeded", 10000),
            "CR-17: waiter runs after the holder times out");
    // A job that cannot start (paused queue / dependency wait) does not block later jobs.
    CrCheck(add("cr17p", {entry("P-Q", "cmd /c exit 0", "cr17x.txt")}, 1), "CR-17: paused-queue job added: " + err);
    CrCheck(json::parse(h.tqm.TaskQueuePause("cr17p", true, err), nullptr, false).value("ok", false),
            "CR-17: cr17p paused: " + err);
    CrCheck(add("cr17q5", {entry("Q-A", "cmd /c exit 0", "cr17x.txt")}, 1), "CR-17: free writer added: " + err);
    CrCheck(WaitJob(h.tqm, "Q-A", "succeeded", 8000),
            "CR-17: a writer in a paused queue does not block another writer");
    CrCheck(add("cr17q6", {entry("R-H", "ping -n 8 127.0.0.1", ""),
                           entry("D-W", "cmd /c exit 0", "cr17z.txt", ",\"depends_on\":[\"R-H\"]")}, 2),
            "CR-17: dependency-waiting writer added: " + err);
    CrCheck(WaitJob(h.tqm, "R-H", "running", 5000), "CR-17: dependency holder starts");
    Sleep(300);
    CrCheck(JobStateOf(h.tqm, "D-W") == "pending", "CR-17: writer waits on its unfinished dependency");
    CrCheck(add("cr17q7", {entry("Q-B", "cmd /c exit 0", "cr17z.txt")}, 1), "CR-17: second free writer added: " + err);
    CrCheck(WaitJob(h.tqm, "Q-B", "succeeded", 8000),
            "CR-17: a writer waiting on a dependency does not block another writer");
    h.tqm.TaskQueueCancel("R-H", err);
    // Dependency wait + resource conflict in the same pair does not deadlock.
    CrCheck(add("cr17q8", {entry("M-A", "cmd /c exit 0", "cr17m.txt",
                                 ",\"depends_on\":[{\"id\":\"M-B\",\"on\":\"success\"}]"),
                           entry("M-B", "cmd /c exit 0", "cr17m.txt")}, 2),
            "CR-17: mixed dependency+resource pair added: " + err);
    CrCheck(WaitJob(h.tqm, "M-A", "succeeded", 10000) && WaitJob(h.tqm, "M-B", "succeeded", 10000),
            "CR-17: dependency wait and resource wait together do not deadlock");
    // High-priority jobs behind a low-priority job: the low-priority job still runs eventually.
    CrCheck(add("cr17pr", {entry("PRI-HOLD", "ping -n 3 127.0.0.1", "")}, 1), "CR-17: priority holder added: " + err);
    CrCheck(WaitJob(h.tqm, "PRI-HOLD", "running", 5000), "CR-17: priority holder starts");
    CrCheck(add("cr17pr", {entry("PRI-LOW", "cmd /c exit 0", "", ",\"priority\":0")}, 1),
            "CR-17: low-priority job added: " + err);
    std::vector<std::string> highs;
    for (int i = 0; i < 6; ++i) highs.push_back(entry("PRI-H" + std::to_string(i), "cmd /c exit 0", "", ",\"priority\":5"));
    CrCheck(add("cr17pr", highs, 1), "CR-17: high-priority jobs added: " + err);
    CrCheck(WaitJob(h.tqm, "PRI-LOW", "succeeded", 25000),
            "CR-17: the low-priority job runs after the high-priority stream");
}



struct CardCtx {
    std::string number;
    std::string dirId;
    std::string btId;
    std::wstring cwd;
    bool closedByHand = false;
    bool paused = false;       // the last pause/unpause that returned ok
    int startsAtPause = 0;     // starts seen shortly after the pause
    int64_t pausedAt = 0;
    int64_t effectSince = 0;   // R5: a retry/resume returned ok at this time
    int effectStarts = 0;
    std::string effectOp;
    int64_t endedSince = 0;    // R4: the card has been shown as ended since this time
    int linesAtEnd = -1;       // R4: lines in truth.txt shortly after the end
};

bool IsTerminal(const std::string& s) {
    return s == "succeeded" || s == "failed" || s == "cancelled" || s == "closed";
}

class World {
public:
    World(const std::wstring& root, const std::string& name) : name_(name), root_(root) {
        CreateDirectoryW(root_.c_str(), nullptr);
        SetDataDirectoryOverride(root_);
        const std::wstring bat = root_ + L"\\step.bat";
        WriteFileAtomicWide(bat,
            "@echo off\r\n"
            "echo start %1 >>truth.txt\r\n"
            // The step and its children hold this file open, so a second copy of the same step
            // cannot open it while the first one is alive.
            "set RC=\r\n"
            "9>run_%1.lock (call :main %1)\r\n"
            "if not defined RC echo %1 >>twice.txt\r\n"
            "if not defined RC exit /b 1\r\n"
            "exit /b %RC%\r\n"
            ":main\r\n"
            "set P=ok\r\n"
            "if exist plan_%1.txt set /p P=<plan_%1.txt\r\n"
            "if \"%P%\"==\"slow\" ping -n 3 127.0.0.1 >nul\r\n"
            "if \"%P%\"==\"late\" ping -n 6 127.0.0.1 >nul\r\n"
            "if \"%P%\"==\"hang\" ping -n 60 127.0.0.1 >nul\r\n"
            "if \"%P%\"==\"fail\" goto bad\r\n"
            "echo ok %1 >>truth.txt\r\n"
            "echo step %1 done\r\n"
            "set RC=0\r\n"
            "exit /b 0\r\n"
            ":bad\r\n"
            "echo fail %1 >>truth.txt\r\n"
            "echo step %1 failed\r\n"
            "set RC=1\r\n"
            "exit /b 0\r\n");
        step_ = QuoteCommandArg(WideToUtf8(bat));
        const json engines = {
            {"default", "test-worker"},
            {"engines", {{"test-worker", {
                {"command", step_ + " impl --model {model} --prompt {prompt}"},
                {"models", json::array({"test-m1"})},
                {"defaultModel", "test-m1"}}}}}};
        WriteFileAtomicWide(root_ + L"\\engines.json", engines.dump(2));
        h_ = std::make_unique<TestHarness>();
    }

    ~World() {
        for (auto& c : cards_) h_->btm->Cancel(c.btId);
        h_.reset();
    }

    void Setup() {
        std::string err;
        const json t = json::parse(h_->tqm.TaskCreate("Invariants " + name_, "check", "", "", err,
                                                      json{{"escalateFallback", {{"afterSec", 300}}}}.dump()),
                                   nullptr, false);
        taskId_ = t.value("id", std::string());
        AddCard("a", {});
        AddCard("b", {"a"});
        if (taskId_.empty() || cards_[0].dirId.empty() || cards_[1].dirId.empty())
            Violation("SETUP", "could not create the task and cards: " + err);
    }

    void Plan(int card, const std::string& step, const std::string& what) {
        Log("plan " + cards_[card].number + "." + step + "=" + what);
        WriteFileAtomicWide(cards_[card].cwd + L"\\plan_" + Utf8ToWide(step) + L".txt", what + "\r\n");
    }

    // Shortens one step's limit, as a supervisor does with `bt update`.
    void Limit(int card, const std::string& step, int sec) {
        const bool ok = Ok(h_->btm->Update(cards_[card].btId, step, json{{"timeoutSec", sec}}.dump()));
        Log("limit " + cards_[card].number + "." + step + "=" + std::to_string(sec) + (ok ? "" : " (refused)"));
    }

    void Run(int card) {
        ForgetEnd(cards_[card]);
        const std::string r = h_->btm->CardRun(taskId_, cards_[card].number, false, 1, false);
        Log("run " + cards_[card].number + Result(r));
    }

    void Pause(int card, bool on) {
        CardCtx& c = cards_[card];
        NoteFirstDone();
        ForgetEnd(c);
        const std::string r = h_->btm->Pause(c.btId, on);
        Log(std::string(on ? "pause " : "unpause ") + c.number + Result(r));
        if (!Ok(r)) return;
        const bool wasPaused = c.paused;
        c.paused = on;
        c.pausedAt = NowMs();
        c.startsAtPause = -1;
        if (on) c.effectSince = 0;
        else if (wasPaused) Expect(c, "unpause");  // on a card that was not paused it changes nothing
    }

    void Retry(int card, const std::string& from) {
        CardCtx& c = cards_[card];
        NoteFirstDone();
        ForgetEnd(c);
        const std::string r = h_->btm->Retry(c.btId, from);
        Log("retry " + c.number + " from " + from + Result(r));
        if (!Ok(r)) return;
        c.paused = false;
        Expect(c, "retry");
    }

    void PauseQueue(int card, bool on) {
        std::string err;
        const std::string q = QueueName(cards_[card]);
        const std::string r = q.empty() ? "" : h_->tqm.TaskQueuePause(q, on, err);
        Log(std::string(on ? "queue-pause " : "queue-resume ") + cards_[card].number + Result(r));
    }

    void Cancel(int card) {
        NoteFirstDone();
        const std::string r = h_->btm->Cancel(cards_[card].btId);
        Log("cancel " + cards_[card].number + Result(r));
        if (Ok(r)) { cards_[card].paused = false; cards_[card].effectSince = 0; }
    }

    // `direction close`: the IPC server calls BtManager::CloseDirection, so this does the same.
    void Close(int card) {
        std::string err;
        const std::string r = h_->btm->CloseDirection(cards_[card].dirId, "succeeded", "checked by hand", err,
                                                      taskId_);
        Log("close " + cards_[card].number + Result(r));
        if (Ok(r)) { cards_[card].closedByHand = true; firstDone_ = firstDone_ || card == 0; }
    }

    void Restart() {
        std::vector<std::string> before;
        for (auto& c : cards_) before.push_back(CardState(c));
        Log("restart");
        h_.reset();
        h_ = std::make_unique<TestHarness>();
        for (size_t i = 0; i < cards_.size(); ++i) {
            const std::string after = CardState(cards_[i]);
            if ((before[i] == "paused" || IsTerminal(before[i])) && after != before[i])
                Violation("R8", "card " + cards_[i].number + " was " + before[i] + ", is " + after +
                                    " after the restart");
            // A job lost with the core is not a step the pause let through.
            cards_[i].startsAtPause = -1;
            cards_[i].pausedAt = NowMs();
            cards_[i].effectSince = 0;
        }
        since_.clear();
    }

    // Lets time pass while every rule is checked. Stops at the first violation.
    void Watch(int ms) {
        const int64_t end = NowMs() + ms;
        while (NowMs() < end && !failed_) {
            CheckRules();
            Sleep(200);
        }
    }

    // Watches until the card reaches the state, or the time is over.
    bool WaitFor(int card, const std::function<bool(const std::string&)>& want, int ms) {
        const int64_t end = NowMs() + ms;
        while (NowMs() < end && !failed_) {
            if (want(CardState(cards_[card]))) return true;
            CheckRules();
            Sleep(100);
        }
        return want(CardState(cards_[card]));
    }

    bool WaitStep(int card, const std::string& line, int ms, int times = 1) {
        const int64_t end = NowMs() + ms;
        while (NowMs() < end && !failed_) {
            if (Count(cards_[card], line) >= times) return true;
            CheckRules();
            Sleep(100);
        }
        return false;
    }

    // The scenario only checks something when this point is reached.
    void Need(bool reached, const std::string& what) {
        if (!reached) Violation("SETUP", "the scenario did not reach: " + what);
    }

    int Lines(int card, const std::string& line) const { return Count(cards_[card], line); }

    bool failed() const { return failed_; }
    std::string StateOf(int card) { return CardState(cards_[card]); }
    void Violation(const std::string& rule, const std::string& what) {
        if (failed_) return;
        failed_ = true;
        ++g_failures;
        std::printf("VIOLATION %s [%s]: %s\n  operations:", rule.c_str(), name_.c_str(), what.c_str());
        for (const auto& l : log_) std::printf(" | %s", l.c_str());
        std::printf("\n");
        for (auto& c : cards_) {
            std::printf("  card %s: state=%s tree=%s truth=[%s]\n", c.number.c_str(), CardState(c).c_str(),
                        TreeState(c).c_str(), Truth(c).c_str());
            for (const auto& j : Jobs(c))
                std::printf("    job %s state=%s reason=%s\n", j.value("id", std::string()).c_str(),
                            j.value("state", std::string()).c_str(), HoldReason(j).c_str());
        }
        std::fflush(stdout);
    }

    // Helpers for the CR card scenarios (CR-18, CR-19).
    TestHarness& Harness() { return *h_; }
    const std::string& TaskId() const { return taskId_; }
    int NewCard(const std::string& number, const std::vector<std::string>& after) {
        AddCard(number, after);
        return static_cast<int>(cards_.size()) - 1;
    }
    void PlanNew(const std::string& number, const std::string& step, const std::string& what) {
        for (auto& c : cards_) {
            if (c.number == number) {
                WriteFileAtomicWide(c.cwd + L"\\plan_" + Utf8ToWide(step) + L".txt", what + "\r\n");
                return;
            }
        }
    }
    std::string DirIdOf(const std::string& number) const {
        for (const auto& c : cards_) if (c.number == number) return c.dirId;
        return "";
    }
    std::string BtIdOf(const std::string& number) const {
        for (const auto& c : cards_) if (c.number == number) return c.btId;
        return "";
    }
    int CardIndexOf(const std::string& number) const {
        for (size_t i = 0; i < cards_.size(); ++i) if (cards_[i].number == number) return static_cast<int>(i);
        return -1;
    }

private:
    void AddCard(const std::string& number, const std::vector<std::string>& after) {
        CardCtx c;
        c.number = number;
        c.cwd = root_ + L"\\work_" + Utf8ToWide(number);
        CreateDirectoryW(c.cwd.c_str(), nullptr);
        const json params = {{"build", step_ + " build"},
                             {"test", step_ + " test"},
                             {"cwd", WideToUtf8(c.cwd)},
                             {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})}};
        std::string err;
        const json r = json::parse(h_->tqm.CardAdd(taskId_, number, "Card " + number, "Do " + number, after,
                                                   "card", params.dump(), "", err),
                                   nullptr, false);
        if (r.is_object()) c.dirId = r.value("directionId", std::string());
        c.btId = "card-" + taskId_ + "-" + number;
        cards_.push_back(c);
    }

    static bool Ok(const std::string& r) {
        const json j = json::parse(r, nullptr, false);
        return j.is_object() && j.value("ok", false);
    }
    static std::string Result(const std::string& r) { return Ok(r) ? " ok" : " refused"; }
    void Log(const std::string& s) { log_.push_back(s); }

    void Expect(CardCtx& c, const char* op) {
        c.effectSince = NowMs();
        c.effectStarts = Count(c, "start");
        c.effectOp = op;
    }

    static void ForgetEnd(CardCtx& c) { c.endedSince = 0; c.linesAtEnd = -1; }

    static bool DoneAsSuccess(const CardCtx& c, const std::string& state) {
        return state == "succeeded" || (state == "closed" && c.closedByHand);
    }
    void NoteFirstDone() {
        firstDone_ = firstDone_ || DoneAsSuccess(cards_[0], CardState(cards_[0]));
    }

    std::string Truth(const CardCtx& c) const { return ReadLines(c.cwd + L"\\truth.txt"); }
    static std::string ReadLines(const std::wstring& path) {
        std::ifstream f(path);
        std::string line, out;
        while (std::getline(f, line)) {
            while (!line.empty() && (line.back() == ' ' || line.back() == '\r')) line.pop_back();
            out += (out.empty() ? "" : ",") + line;
        }
        return out;
    }
    int Count(const CardCtx& c, const std::string& prefix) const {
        std::istringstream in(Truth(c));
        std::string item;
        int n = 0;
        while (std::getline(in, item, ',')) n += item.rfind(prefix, 0) == 0 ? 1 : 0;
        return n;
    }
    std::string CardState(const CardCtx& c) const {
        return h_->tqm.DirectionState(c.dirId).value("state", std::string());
    }
    std::string TreeState(const CardCtx& c) const {
        const json j = json::parse(h_->btm->Get(c.btId), nullptr, false);
        return j.is_object() && j.value("ok", false) ? j.value("state", std::string()) : std::string();
    }
    std::string QueueName(const CardCtx& c) const {
        const json j = json::parse(h_->btm->Get(c.btId), nullptr, false);
        return j.is_object() ? j.value("taskqueue", std::string()) : std::string();
    }
    json Jobs(const CardCtx& c) const {
        std::string err;
        const json j = json::parse(h_->tqm.TaskQueueList("", "", 0, err, "", c.btId, true), nullptr, false);
        return j.is_object() && j.contains("jobs") && j["jobs"].is_array() ? j["jobs"] : json::array();
    }
    static std::string HoldReason(const json& j) {
        for (const char* k : {"hold_reason", "blocked_by"})
            if (j.contains(k) && j[k].is_string() && !j[k].get<std::string>().empty())
                return j[k].get<std::string>();
        return "";
    }

    // The rule is broken only when `bad` stays true for `ms`.
    void Rule(const std::string& rule, const CardCtx& c, bool bad, int ms, const std::string& what) {
        const std::string key = rule + c.number;
        if (!bad) { since_.erase(key); return; }
        const auto it = since_.emplace(key, NowMs()).first;
        if (NowMs() - it->second >= ms) Violation(rule, "card " + c.number + ": " + what);
    }

    void CheckRules() {
        // Read b's steps before a's state: a must already have succeeded when b starts.
        const int startsOfNext = Count(cards_[1], "start");
        NoteFirstDone();
        if (startsOfNext > 0 && !firstDone_)
            Violation("R10", "card b started, but card a has not succeeded (" + CardState(cards_[0]) + ")");
        for (auto& c : cards_) {
            const std::string state = CardState(c);
            const std::string tree = TreeState(c);
            const json jobs = Jobs(c);
            int live = 0, running = 0;
            std::string silent;
            bool reasonShown = false;
            for (const auto& j : jobs) {
                const std::string js = j.value("state", std::string());
                if (js == "running") { ++live; ++running; }
                if (js == "pending" || js == "waiting") {
                    ++live;
                    if (HoldReason(j).empty()) silent = j.value("id", std::string());
                    else reasonShown = true;
                }
            }
            Rule("R1", c, state == "succeeded" && !c.closedByHand &&
                              (Count(c, "ok build") == 0 || Count(c, "ok test") == 0),
                 1000, "shown as succeeded, but the build or the test never succeeded");
            Rule("R2", c, state == "running" && running == 0, 5000, "shown as running, but no job is running");
            Rule("R3", c, !silent.empty() && running == 0 && !c.paused, 5000,
                 "job " + silent + " does not start and gives no reason");
            Rule("R4", c, IsTerminal(state) && live > 0, 3000, "ended as " + state + ", but a job is still alive");
            if (!IsTerminal(state)) {
                ForgetEnd(c);
            } else {
                const int lines = Count(c, "");
                if (c.endedSince == 0) c.endedSince = NowMs();
                // A step that is being stopped may still write a line.
                if (c.linesAtEnd < 0 && NowMs() - c.endedSince >= 1000) c.linesAtEnd = lines;
                if (c.linesAtEnd >= 0 && lines > c.linesAtEnd)
                    Violation("R4", "card " + c.number + ": ended as " + state + ", but a step went on working");
            }
            const std::string twice = ReadLines(c.cwd + L"\\twice.txt");
            if (!twice.empty())
                Violation("R11", "card " + c.number + ": the same step ran twice at once (" + twice + ")");
            Rule("R9", c, !c.closedByHand && IsTerminal(tree) && state != tree, 3000,
                 "the tree is " + tree + ", but the card is shown as " + state);
            if (c.effectSince > 0) {
                if (Count(c, "start") > c.effectStarts || IsTerminal(state) || reasonShown ||
                    state.rfind("waiting", 0) == 0) {
                    c.effectSince = 0;
                } else if (NowMs() - c.effectSince >= 5000) {
                    Violation("R5", "card " + c.number + ": " + c.effectOp + " returned ok, but nothing started");
                }
            }
            if (c.paused) {
                // A step that was being launched when the pause arrived may still write its line.
                if (c.startsAtPause < 0 && NowMs() - c.pausedAt >= 700) c.startsAtPause = Count(c, "start");
                if (c.startsAtPause >= 0 && Count(c, "start") > c.startsAtPause)
                    Violation("R6", "card " + c.number + ": a step started while the card was paused");
            }
            if (failed_) return;
        }
        const CardCtx& a = cards_[0];
        const std::string sa = CardState(a);
        const bool aDone = DoneAsSuccess(a, sa);
        const std::string sb = CardState(cards_[1]);
        Rule("R7", cards_[1], aDone && (sb == "planned" || sb == "waiting"), 5000,
             "card a ended successfully (" + sa + "), but this card did not start");
    }

    std::string name_;
    std::wstring root_;
    std::string step_;
    std::string taskId_;
    std::unique_ptr<TestHarness> h_;
    std::vector<CardCtx> cards_;
    std::vector<std::string> log_;
    std::map<std::string, int64_t> since_;
    bool firstDone_ = false;   // R10: card a has succeeded, or was closed as a success, at least once
    bool failed_ = false;
};

// CR-18: cards joining (A and B -> C), waiting reasons, cards added after the predecessor ended,
// manual run vs auto start, rejected bad dependencies, and manually closed / taken-over cards.
void WorldCr18(World& w) {
    auto& tqm = w.Harness().tqm;
    auto& btm = *w.Harness().btm;
    const std::string taskId = w.TaskId();
    std::string err;
    auto waitState = [&](int card, const std::string& want, int ms) {
        const int64_t end = NowMs() + ms;
        while (NowMs() < end) {
            if (w.StateOf(card) == want) return true;
            Sleep(100);
        }
        return w.StateOf(card) == want;
    };

    // 1. C waits for A and B, and starts once when both succeeded.
    const int c1 = w.NewCard("c1", {"a", "b"});
    w.Run(0);  // a -> b (after a) -> c1 (after a,b)
    CrCheck(waitState(c1, "succeeded", 45000),
            "CR-18: C starts and succeeds after both A and B succeeded (state=" + w.StateOf(c1) + ")");
    CrCheck(w.StateOf(1) == "succeeded", "CR-18: B succeeded before C");
    CrCheck(w.Lines(c1, "start build") == 1 && w.Lines(c1, "start test") == 1,
            "CR-18: C ran each step exactly once (build=" + std::to_string(w.Lines(c1, "start build")) +
                ", test=" + std::to_string(w.Lines(c1, "start test")) + ")");

    // A card bound to its tree has no tree state until the start is saved. It must not borrow the
    // task's state then: every other card has succeeded, so it would look succeeded before it ran.
    const int s1 = w.NewCard("s1", {});
    std::string boundDir;
    CrCheck(tqm.EnsureBtDirection(w.BtIdOf("s1"), w.DirIdOf("s1"), taskId, "Card s1", "{}", boundDir, err),
            "CR-18: s1 is bound to its tree: " + err);
    CrCheck(w.StateOf(s1) == "planned", "CR-18: a card that is being started is not shown as succeeded (state=" +
                                            w.StateOf(s1) + ")");

    // 2. One predecessor failing keeps C from starting, and its waiting reason is shown.
    const int d1 = w.NewCard("d1", {});
    const int d2 = w.NewCard("d2", {});
    const int d4 = w.NewCard("d4", {"d1", "d2"});
    auto waitTreeGate = [&](const std::string& num, int ms) {
        const int64_t end = NowMs() + ms;
        while (NowMs() < end) {
            const json t = json::parse(btm.Get(w.BtIdOf(num)), nullptr, false);
            if (t.is_object() && t.value("state", std::string()) == "waitForLLM(SV)") return true;
            Sleep(100);
        }
        return false;
    };
    w.PlanNew("d1", "build", "fail");
    w.Run(d1);
    CrCheck(waitTreeGate("d1", 20000), "CR-18: d1 failed its build and waits at the gate");
    {
        const json stop = json::parse(btm.Resume(w.BtIdOf("d1"), "gate", "stop", "test stop"), nullptr, false);
        CrCheck(stop.value("ok", false), "CR-18: the gate of d1 is answered stop: " + stop.dump());
    }
    CrCheck(waitState(d1, "failed", 20000), "CR-18: d1 ended as failed");
    w.Run(d2);
    CrCheck(waitState(d2, "succeeded", 20000), "CR-18: d2 succeeded");
    Sleep(1500);
    CrCheck(w.StateOf(d4) == "planned", "CR-18: C does not start when one predecessor failed");
    bool d4Listed = false, d4WaitingOnD1 = false;
    {
        const json cl = json::parse(tqm.CardList(taskId, err), nullptr, false);
        for (const auto& card : cl.value("cards", json::array())) {
            if (card.value("number", std::string()) != "d4") continue;
            d4Listed = true;
            for (const auto& wf : card.value("waitingFor", json::array()))
                if (wf == "d1") d4WaitingOnD1 = true;
        }
    }
    CrCheck(d4Listed && d4WaitingOnD1, "CR-18: CardList shows d4 waiting for the failed predecessor d1");
    // 3. A card added after its predecessor already ended becomes ready and starts.
    const int e1 = w.NewCard("e1", {});
    w.Run(e1);
    CrCheck(waitState(e1, "succeeded", 20000), "CR-18: e1 succeeded");
    const int e2 = w.NewCard("e2", {"e1"});
    bool e2Ready = false;
    for (const auto& num : tqm.GetAutoRunReadyCards(taskId)) if (num == "e2") e2Ready = true;
    CrCheck(e2Ready, "CR-18: a card added after its predecessor ended is ready to auto-run");
    btm.TriggerAutoRun(taskId);
    CrCheck(waitState(e2, "succeeded", 25000),
            "CR-18: the late-added card e2 starts and succeeds");
    // 4. A manual card run while the card was auto-started does not start it a second time.
    const int f1 = w.NewCard("f1", {});
    const int f2 = w.NewCard("f2", {"f1"});
    w.Run(f1);
    bool f2Started = false;
    {
        const int64_t end = NowMs() + 20000;
        while (NowMs() < end) {
            const std::string s = w.StateOf(f2);
            if (s == "running" || s == "succeeded") { f2Started = true; break; }
            Sleep(20);
        }
    }
    CrCheck(f2Started, "CR-18: f2 auto-started after f1 succeeded");
    (void)btm.CardRun(taskId, "f2", false, 1, false);
    CrCheck(waitState(f2, "succeeded", 25000), "CR-18: f2 succeeds");
    CrCheck(w.Lines(f2, "start build") == 1,
            "CR-18: a manual run racing with auto start did not run f2 twice (start build=" +
                std::to_string(w.Lines(f2, "start build")) + ")");
    // 5. Unknown, self, and cyclic card dependencies are rejected with a reason.
    {
        const json bad = json::parse(tqm.CardAdd(taskId, "g1", "T", "B", {"NOPE"}, "card", "{}", "", err), nullptr, false);
        CrCheck(!bad.value("ok", true) && !err.empty(), "CR-18: an unknown dependency number is rejected with a reason");
        err.clear();
        const json self = json::parse(tqm.CardAdd(taskId, "g2", "T", "B", {"g2"}, "card", "{}", "", err), nullptr, false);
        CrCheck(!self.value("ok", true) && !err.empty(), "CR-18: a self dependency is rejected with a reason");
        err.clear();
        w.NewCard("g3", {});
        w.NewCard("g4", {"g3"});
        const json cyc = json::parse(tqm.CardEdit(taskId, "g3", false, "", false, "", true, {"g4"}, false, "",
                                                   false, "", "", err), nullptr, false);
        CrCheck(!cyc.value("ok", true) && !err.empty(), "CR-18: a dependency cycle is rejected with a reason");
    }
    // 6. A manually taken-over card closed as succeeded lets the next card start.
    (void)w.NewCard("h1", {});
    const int h2 = w.NewCard("h2", {"h1"});
    {
        err.clear();
        const json tk = json::parse(tqm.DirectionTakeover(w.DirIdOf("h1"), "supervisor", "test", err, taskId),
                                    nullptr, false);
        CrCheck(tk.value("ok", false), "CR-18: takeover of h1 starts: " + err);
        err.clear();
        const json cl = json::parse(btm.CloseDirection(w.DirIdOf("h1"), "succeeded", "closed by hand", err, taskId),
                                    nullptr, false);
        CrCheck(cl.value("ok", false), "CR-18: taken-over h1 is closed as succeeded: " + err);
    }
    CrCheck(waitState(h2, "succeeded", 25000),
            "CR-18: a card after a manually closed/taken-over card starts and succeeds (state=" + w.StateOf(h2) + ")");
}

// CR-19: redoing a card and the cards behind it.
void WorldCr19(World& w) {
    auto& tqm = w.Harness().tqm;
    auto& btm = *w.Harness().btm;
    const std::string taskId = w.TaskId();
    std::string err;
    auto waitDir = [&](const std::string& dirId, const std::string& want, int ms) {
        return WaitDirState(tqm, dirId, want, ms);
    };

    // 1. A fails, B waits. Redo A -> A-r1; B starts only after A-r1 succeeds.
    w.PlanNew("a", "build", "fail");
    w.Run(0);
    {
        const int64_t end = NowMs() + 20000;
        bool atGate = false;
        while (NowMs() < end) {
            const json t = json::parse(btm.Get(w.BtIdOf("a")), nullptr, false);
            if (t.is_object() && t.value("state", std::string()) == "waitForLLM(SV)") { atGate = true; break; }
            Sleep(100);
        }
        CrCheck(atGate, "CR-19: card A failed its build and waits at the gate");
        if (atGate) {
            const json stop = json::parse(btm.Resume(w.BtIdOf("a"), "gate", "stop", "test stop"), nullptr, false);
            CrCheck(stop.value("ok", false), "CR-19: the gate of A is answered stop: " + stop.dump());
        }
    }
    CrCheck(waitDir(w.DirIdOf("a"), "failed", 20000), "CR-19: card A failed");
    Sleep(500);
    CrCheck(w.StateOf(1) == "planned", "CR-19: card B does not start while A is failed");
    {
        err.clear();
        const json rr = json::parse(tqm.CardRedo(taskId, "a", false, "", false, "", "retry a", false, "", err),
                                    nullptr, false);
        CrCheck(rr.value("ok", false), "CR-19: a failed card can be redone: " + err);
        const std::string r1Num = rr.value("number", std::string());
        const std::string r1Dir = rr.value("id", rr.value("directionId", std::string()));
        CrCheck(r1Num == "a-r1" && !r1Dir.empty(), "CR-19: redo creates A-r1 superseding A (got " + r1Num + ")");
        w.PlanNew("a", "build", "ok");
        const json runR1 = json::parse(btm.CardRun(taskId, r1Num, false, 1, false), nullptr, false);
        CrCheck(runR1.value("ok", false), "CR-19: the redo card runs: " + runR1.dump());
        CrCheck(waitDir(r1Dir, "succeeded", 30000), "CR-19: A-r1 succeeds");
        CrCheck(waitDir(w.DirIdOf("b"), "succeeded", 30000),
                "CR-19: B follows the redo card A-r1 and succeeds (state=" + w.StateOf(1) + ")");
        bool bRan = false;
        for (int i = 0; i < 30 && !bRan; ++i) {
            bRan = w.Lines(1, "start build") > 0 && w.Lines(1, "ok test") > 0;
            if (!bRan) Sleep(100);
        }
        CrCheck(bRan, "CR-19: B actually ran its steps");
        err.clear();
        const json again = json::parse(tqm.CardRedo(taskId, r1Num, false, "", false, "", "again", false, "", err),
                                       nullptr, false);
        CrCheck(!again.value("ok", true) && !err.empty(), "CR-19: a succeeded card cannot be redone");
    }
    // 2. A card closed by hand can be redone while the next card has already finished: the next
    //    card is left alone (current behaviour, not changed here), and the list shows only the head.
    {
        (void)w.NewCard("c1", {});
        const int c2 = w.NewCard("c2", {"c1"});
        err.clear();
        const json tk = json::parse(tqm.DirectionTakeover(w.DirIdOf("c1"), "supervisor", "test", err, taskId),
                                    nullptr, false);
        CrCheck(tk.value("ok", false), "CR-19: takeover of c1 starts: " + err);
        err.clear();
        const json cl = json::parse(btm.CloseDirection(w.DirIdOf("c1"), "succeeded", "closed by hand", err, taskId),
                                    nullptr, false);
        CrCheck(cl.value("ok", false), "CR-19: c1 is closed as succeeded: " + err);
        CrCheck(waitDir(w.DirIdOf("c2"), "succeeded", 30000), "CR-19: c2 runs after c1 is closed as succeeded");
        err.clear();
        const json rc = json::parse(tqm.CardRedo(taskId, "c1", false, "", false, "", "recheck", false, "", err),
                                    nullptr, false);
        CrCheck(rc.value("ok", false), "CR-19: a card closed by hand can be redone: " + err);
        const std::string c1rNum = rc.value("number", std::string());
        CrCheck(c1rNum == "c1-r1", "CR-19: redo of c1 creates c1-r1 (got " + c1rNum + ")");
        Sleep(600);
        CrCheck(w.StateOf(c2) == "succeeded", "CR-19: redoing c1 does not stop or rerun the already finished c2");
        const json clist = json::parse(tqm.CardList(taskId, err), nullptr, false);
        int c1Entries = 0;
        std::string c1ShownState;
        for (const auto& card : clist.value("cards", json::array())) {
            const std::string num = card.value("number", std::string());
            if (num == "c1" || num == "c1-r1") {
                ++c1Entries;
                c1ShownState = card.value("state", std::string());
            }
        }
        CrCheck(c1Entries == 1 && c1ShownState == "planned",
                "CR-19: CardList shows only the latest redo once, not both cards (entries=" +
                    std::to_string(c1Entries) + ", state=" + c1ShownState + ")");
    }
}

const auto kEnded = [](const std::string& s) { return IsTerminal(s); };

struct Scenario {
    const char* name;
    std::function<void(World&)> body;
    std::function<void(const std::wstring&)> raw = nullptr;
};

// Every scenario is a sequence that a user or supervisor really does.
const std::vector<Scenario>& Scenarios() {
    static const std::vector<Scenario> list = {
        {"1 normal run", [](World& w) {
            w.Run(0);
            if (!w.WaitFor(1, kEnded, 60000) && !w.failed()) w.Violation("R7", "card b did not end");
            if (w.StateOf(1) != "succeeded") w.Violation("R1", "a normal run must succeed, got " + w.StateOf(1));
            w.Watch(3500);
        }},
        {"2 build times out", [](World& w) {
            w.Plan(0, "impl", "slow"); w.Plan(0, "build", "hang");
            w.Run(0); w.Limit(0, "build", 2);
            w.WaitFor(0, kEnded, 12000);
            w.Watch(3500);
        }},
        {"3 pause, then retry", [](World& w) {
            w.Plan(0, "impl", "slow");
            w.Run(0); w.WaitStep(0, "start impl", 8000);
            w.Pause(0, true); w.Watch(3500);
            w.Retry(0, "impl"); w.Watch(9000);
        }},
        {"4 pause, then resume", [](World& w) {
            w.Plan(0, "impl", "slow");
            w.Run(0); w.WaitStep(0, "start impl", 8000);
            // The running step goes on, so nothing new starts, but the card must not stay shown as paused.
            w.Pause(0, true); w.Pause(0, false);
            w.Need(w.StateOf(0) != "paused", "an unpaused card is not shown as paused");
            w.Pause(0, true); w.Watch(4000);
            w.Pause(0, false);
            w.WaitFor(1, kEnded, 15000); w.Watch(1000);
        }},
        {"5 failed card closed by hand", [](World& w) {
            w.Plan(0, "build", "fail");
            w.Run(0);
            // Closing is refused while the tree still runs (it repeats the work once): wait for the gate.
            w.Need(w.WaitFor(0, [](const std::string& s) { return s.rfind("waitFor", 0) == 0; }, 25000),
                   "card a waits at its gate");
            w.Close(0);
            w.Need(w.StateOf(0) == "closed", "card a is closed");
            // No work starts again on a closed card, whichever way it is asked for (R4).
            BtManager& btm = *w.Harness().btm;
            const std::string btId = w.BtIdOf("a");
            const auto refused = [](const std::string& r) {
                const json j = json::parse(r, nullptr, false);
                return !j.value("ok", true) && j.value("error", std::string()).find("card is closed") != std::string::npos;
            };
            const auto treeState = [&w, &btId]() {
                return json::parse(w.Harness().btm->Get(btId), nullptr, false).value("state", std::string());
            };
            w.Need(treeState() == "cancelled", "closing the card ends the tree that waited at its gate");
            const int starts = w.Lines(0, "start");
            w.Need(refused(btm.Resume(btId, "gate", "continue", "go on", "")), "an answer at a closed card is refused");
            w.Need(refused(btm.Retry(btId, "build")), "a retry of a closed card is refused");
            w.Need(refused(btm.Restart(btId)), "a restart of a closed card is refused");
            w.WaitFor(1, kEnded, 20000);
            w.Need(w.StateOf(1) == "succeeded", "card b runs to its end");
            w.Need(w.Lines(0, "start") == starts, "no step of the closed card started");
            std::string err;
            w.Harness().tqm.DirectionReopen(w.DirIdOf("a"), "look again", err);
            w.Need(err.empty() && json::parse(btm.Retry(btId, "build"), nullptr, false).value("ok", false),
                   "a reopened card can be retried");
            w.Need(w.WaitStep(0, "start", 10000, starts + 1), "the retried step starts");
            // A core that stops between the close and the end of the tree ends the tree on its next start.
            w.Need(w.WaitFor(0, [](const std::string& s) { return s.rfind("waitFor", 0) == 0; }, 25000),
                   "card a waits at its gate again");
            w.Harness().tqm.DirectionClose(w.DirIdOf("a"), "failed", "stop", err);
            w.Need(err.empty() && treeState().rfind("waitFor", 0) == 0, "only the direction is closed");
            w.Restart();
            w.Need(treeState() == "cancelled", "the tree of a closed card ends when the core loads it");
            // What Hancho did by itself can be audited later, in the task's log and in the audit log.
            const std::string taskLog = w.Harness().tqm.TaskShow(w.TaskId(), 500, err);
            const std::string auditLog = ReadFileUtf8Wide(GetLogsDirectoryWide() + L"\\hancho_" +
                                                          Utf8ToWide(GetCurrentTimestampStr().substr(0, 10)) + L".log");
            for (const char* what : {"ended the tree on card close; it was waitFor",
                                     "ended the tree when the core loaded it; it was waitFor",
                                     "refused to start work again"}) {
                w.Need(CountSub(taskLog, what) > 0, std::string("the task log records: ") + what);
                w.Need(CountSub(auditLog, what) > 0, std::string("the audit log records: ") + what);
            }
        }},
        {"6 restart while paused", [](World& w) {
            w.Plan(0, "impl", "slow");
            w.Run(0); w.WaitStep(0, "start impl", 8000);
            w.Pause(0, true); w.Watch(3500);
            w.Restart(); w.Watch(2500);
            w.Pause(0, false); w.Watch(8000);
        }},
        {"7 queue paused by hand", [](World& w) {
            w.Plan(0, "impl", "slow");
            w.Run(0); w.WaitStep(0, "start impl", 8000);
            w.PauseQueue(0, true); w.Watch(9000);
            w.PauseQueue(0, false); w.Watch(5000);
        }},
        {"8 cancel while a step runs", [](World& w) {
            w.Plan(0, "build", "slow");
            w.Run(0); w.WaitStep(0, "start build", 10000);
            w.Cancel(0); w.Watch(6000);
        }},
        {"9 cancel the build, then retry from the test", [](World& w) {
            w.Plan(0, "build", "slow");
            w.Run(0); w.WaitStep(0, "start build", 10000);
            w.Cancel(0); w.Watch(1000);
            w.Retry(0, "test"); w.Watch(9000);
        }},
        {"10 failed build left alone, then retried", [](World& w) {
            w.Plan(0, "build", "fail");
            w.Run(0);
            w.Need(w.WaitStep(0, "fail build", 15000), "the build fails");
            w.Watch(12000);
            // A retry from the step after the failed one is refused; from the failed one it runs (R5).
            w.Cancel(0); w.Plan(0, "build", "ok");
            const int builds = w.Lines(0, "start build");
            const std::string r = w.Harness().btm->Retry(w.BtIdOf("a"), "test");
            w.Need(r.find("step 'build' before 'test' failed") != std::string::npos,
                   "the refusal names the failed step");
            w.Retry(0, "build");
            w.Need(w.WaitFor(1, kEnded, 25000), "both cards end after the retry");
            w.Need(w.Lines(0, "start build") == builds + 1 && w.Lines(0, "ok test") == 1,
                   "the build ran again before the test");
        }},
        {"11 stopped steps do no more work", [](World& w) {
            // A "late" step would write its result about 5 s after the start.
            w.Plan(0, "build", "late");
            w.Run(0); w.Limit(0, "build", 2);
            w.Need(w.WaitStep(0, "start build", 10000), "the build starts");
            w.Watch(8000);
            if (w.Lines(0, "ok build") > 0) w.Violation("R4", "the build went on working after its time limit");
            const int before = w.Lines(0, "start build");
            w.Cancel(0); w.Limit(0, "build", 60);
            w.Retry(0, "build");
            w.Need(w.WaitStep(0, "start build", 10000, before + 1), "the build starts again");
            w.Watch(500);
            w.Cancel(0); w.Watch(8000);
            if (w.Lines(0, "ok build") > 0) w.Violation("R4", "the build went on working after the cancel");
        }},
        {"12 CR-12 core killed mid-run", nullptr, RawCr12},
        {"13 repeated operations", [](World& w) {
            w.Plan(0, "impl", "slow"); w.Plan(0, "build", "slow"); w.Plan(0, "test", "slow");
            w.Run(0);
            w.Need(w.WaitStep(0, "start impl", 8000), "the first step starts");
            for (int i = 0; i < 3; ++i) w.Retry(0, "impl");  // refused, or no second copy
            // A pause lets the running step go on, so these retries meet a live step.
            for (int i = 0; i < 3; ++i) { w.Pause(0, true); w.Retry(0, "impl"); }
            w.Pause(0, true);
            for (int i = 0; i < 3; ++i) w.Pause(0, false);
            // A slow step takes about 2 s: cancel and retry just before, at and after its end.
            int starts = w.Lines(0, "start build");
            for (int delay : {1700, 1900, 2000, 2100, 2300}) {
                w.Need(w.WaitStep(0, "start build", 30000, starts + 1), "the build starts");
                if (w.failed()) return;
                Sleep(delay);
                starts = w.Lines(0, "start build");
                w.Cancel(0);
                w.Retry(0, "build"); w.Retry(0, "build");
            }
            w.Need(w.WaitFor(1, kEnded, 25000), "both cards end");
            w.Watch(2000);
        }},
        {"14 CR-14 response waits", nullptr, RawCr14},
        {"15 CR-15 engine limits and stops", nullptr, RawCr15},
        {"16 CR-16 stalled work detection", nullptr, RawCr16},
        {"17 CR-17 resource contention", nullptr, RawCr17},
        {"18 CR-18 card join and branch", WorldCr18, nullptr},
        {"19 CR-19 redo and following cards", WorldCr19, nullptr},
    };
    return list;
}

void RandomRun(World& w, unsigned seed) {
    std::mt19937 rng(seed);
    const auto pick = [&](unsigned n) { return static_cast<int>(rng() % n); };
    const char* plans[] = {"ok", "slow", "slow", "fail"};
    const char* steps[] = {"impl", "build", "test"};
    for (const char* s : steps) w.Plan(0, s, plans[pick(4)]);
    w.Run(0);
    for (int i = 0; i < 6 && !w.failed(); ++i) {
        w.Watch(300 + pick(1700));
        switch (pick(8)) {
            case 0: case 1: w.Pause(0, true); break;
            case 2: w.Pause(0, false); break;
            case 3: case 4: w.Plan(0, steps[pick(3)], plans[pick(3)]); w.Retry(0, steps[pick(3)]); break;
            case 5: w.Restart(); break;
            case 6: w.Close(0); break;
            case 7: w.Cancel(0); break;
        }
    }
    w.Watch(7000);
}

} // namespace

int main(int argc, char** argv) {
    std::set<int> only;  // empty: every scenario
    long seed = -1;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string a = argv[i];
        if (a == "--scenario") {
            std::istringstream in(argv[i + 1]);
            std::string n;
            while (std::getline(in, n, ',')) only.insert(std::atoi(n.c_str()));
        }
        else if (a == "--seed") seed = std::atol(argv[i + 1]);
    }
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring base = std::wstring(temp) + L"hancho_inv_" + std::to_wstring(GetCurrentProcessId());
    RemoveDirRecursive(base);
    CreateDirectoryW(base.c_str(), nullptr);
    // Engine probes run in the current directory: keep their files out of the source tree.
    SetCurrentDirectoryW(base.c_str());

    const auto run = [&](const std::string& name, const std::wstring& dir, const std::function<void(World&)>& body) {
        const int64_t t0 = NowMs();
        World w(base + L"\\" + dir, name);
        w.Setup();
        if (!w.failed()) body(w);
        std::printf("%s %s (%lld ms)\n", w.failed() ? "FAIL" : "ok  ", name.c_str(),
                    static_cast<long long>(NowMs() - t0));
        std::fflush(stdout);
        if (!w.failed()) ++g_passes;
    };
    const auto runRaw = [&](const std::string& name, const std::wstring& dir,
                            const std::function<void(const std::wstring&)>& body) {
        const int64_t t0 = NowMs();
        const int failuresBefore = g_failures;
        const std::wstring full = base + L"\\" + dir;
        CreateDirectoryW(full.c_str(), nullptr);
        body(full);
        SetDataDirectoryOverride(base);
        const bool ok = g_failures == failuresBefore;
        std::printf("%s %s (%lld ms)\n", ok ? "ok  " : "FAIL", name.c_str(),
                    static_cast<long long>(NowMs() - t0));
        std::fflush(stdout);
        if (ok) ++g_passes;
    };
    if (seed >= 0) {
        run("seed " + std::to_string(seed), L"seed",
            [&](World& w) { RandomRun(w, static_cast<unsigned>(seed)); });
    } else {
        for (size_t i = 0; i < Scenarios().size(); ++i) {
            const int num = static_cast<int>(i) + 1;
            if (!only.empty() && only.count(num) == 0) continue;
            if (Scenarios()[i].raw) runRaw(Scenarios()[i].name, L"s" + std::to_wstring(num), Scenarios()[i].raw);
            else if (Scenarios()[i].body)
                run(Scenarios()[i].name, L"s" + std::to_wstring(num), Scenarios()[i].body);
        }
    }
    SetCurrentDirectoryW(temp);
    RemoveDirRecursive(base);
    std::printf("core_invariants_smoke: %d passed, %d failed\n", g_passes, g_failures);
    return g_failures == 0 && g_passes > 0 ? 0 : 1;
}
