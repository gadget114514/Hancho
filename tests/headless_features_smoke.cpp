// End-to-end checks of queue, task, tree and routine features on a real headless core.
//
// Starts `Hancho.exe --headless` on its own data directory and drives it only through
// hancho-cli.exe, the way a supervisor LLM or a CI job does. The core is stopped and started
// again in the middle, because schedules and settings must survive that.
//
// Build: cmake --build build --config Release --target headless_features_smoke
// Run:   build\Release\headless_features_smoke.exe   (about one minute, opens no window)

#include "common.h"
#include "ipc_client.h"
#include "nlohmann/json.hpp"
#include "platform/platform.h"

#include <windows.h>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

using namespace pc;
using json = nlohmann::json;

namespace {

int g_failures = 0;
int g_passes = 0;
std::wstring g_root, g_data, g_proj;

void Check(bool ok, const std::string& msg) {
    if (ok) {
        ++g_passes;
    } else {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", msg.c_str());
    }
}

std::wstring SiblingExe(const wchar_t* name) {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return (std::filesystem::path(buf).parent_path() / name).wstring();
}

struct CliResult {
    int exitCode = -1;
    std::string output;
    json body;  // the JSON object in the output, or discarded
};

CliResult Cli(std::vector<std::string> args) {
    args.push_back("--json");
    std::wstring cmd = L"\"" + SiblingExe(L"hancho-cli.exe") + L"\" --data-dir \"" + g_data + L"\"";
    for (const auto& arg : args) cmd += L" " + Utf8ToWide(platform::QuoteCommandArg(arg));

    CliResult result;
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    HANDLE hRead = nullptr, hWrite = nullptr;
    CreatePipe(&hRead, &hWrite, &sa, 0);
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;
    PROCESS_INFORMATION pi = {};
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                   g_proj.c_str(), &si, &pi);
    CloseHandle(hWrite);
    if (ok) {
        CloseHandle(pi.hThread);
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(hRead, buf, sizeof(buf), &n, nullptr) && n > 0) result.output.append(buf, n);
        WaitForSingleObject(pi.hProcess, 60000);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        result.exitCode = static_cast<int>(code);
    }
    CloseHandle(hRead);
    const size_t begin = result.output.find('{');
    const size_t end = result.output.rfind('}');
    result.body = begin == std::string::npos || end == std::string::npos || end < begin
                      ? json(json::value_t::discarded)
                      : json::parse(result.output.substr(begin, end - begin + 1), nullptr, false);
    if (!result.body.is_object()) result.body = json::object();
    return result;
}

// Runs a command that must succeed and returns its JSON.
json Ok(const std::vector<std::string>& args, const std::string& what) {
    const CliResult r = Cli(args);
    Check(r.exitCode == 0 && r.body.value("ok", false),
          what + ": exit=" + std::to_string(r.exitCode) + " " + r.output.substr(0, 600));
    return r.body;
}

void Refused(const std::vector<std::string>& args, const std::string& what) {
    const CliResult r = Cli(args);
    Check(r.exitCode != 0 && !r.body.value("ok", false), what + ": " + r.output.substr(0, 300));
}

bool WaitUntil(int seconds, const std::function<bool()>& done) {
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(seconds) * 1000;
    for (;;) {
        if (done()) return true;
        if (GetTickCount64() >= deadline) return false;
        Sleep(500);
    }
}

std::string WriteJson(const std::wstring& name, const json& value) {
    const std::wstring path = g_root + L"\\" + name;
    WriteFileAtomicWide(path, value.dump(2));
    return WideToUtf8(path);
}

json Ping() {
    std::string resp, err;
    if (!SendIpcRequest("{\"action\":\"ping\"}", resp, err, false, 5000)) return json::object();
    const json j = json::parse(resp, nullptr, false);
    return j.is_object() ? j : json::object();
}

DWORD StartCore() {
    std::wstring cmd = L"\"" + SiblingExe(L"Hancho.exe") + L"\" --headless --data-dir \"" + g_data + L"\"";
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        g_proj.c_str(), &si, &pi)) return 0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    json ping;
    WaitUntil(30, [&]() { ping = Ping(); return ping.value("ok", false); });
    Check(ping.value("headless", false), "core runs headless: " + ping.dump());
    return static_cast<DWORD>(ping.value("pid", 0));
}

// Stops the core of this test. It is killed only when it does not leave by itself.
void StopCore(DWORD pid) {
    HANDLE process = pid ? OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, pid) : nullptr;
    std::string resp, err;
    SendIpcRequest("{\"action\":\"quit\"}", resp, err, false, 5000);
    if (!process) return;
    const bool stopped = WaitForSingleObject(process, 20000) == WAIT_OBJECT_0;
    Check(stopped, "headless core stops after quit");
    if (!stopped) TerminateProcess(process, 1);
    CloseHandle(process);
}

json Job(const std::string& id) {
    return Cli({"taskqueue", "get", id}).body.value("job", json::object());
}

std::string JobState(const std::string& id) {
    return Job(id).value("state", std::string());
}

json MakeJob(const std::string& id, const std::string& command) {
    return {{"id", id}, {"summary", "Headless job " + id}, {"command", command},
            {"timeoutSec", 60}, {"maxAttempts", 1}};
}

// ---------------------------------------------------------------------------------------------

void CheckDependencyConditions() {
    const auto after = [](json job, const char* dependency, const char* on) {
        job["dependsOn"] = json::array({{{"id", dependency}, {"on", on}}});
        return job;
    };
    const std::string ok = "cmd /c exit 0";
    const std::string file = WriteJson(L"deps.json", {{"jobs", json::array({
        MakeJob("dep_good", ok), MakeJob("dep_bad", "cmd /c exit 3"),
        after(MakeJob("good_passed", ok), "dep_good", "checkPassed"),
        after(MakeJob("good_failed", ok), "dep_good", "checkFailed"),
        after(MakeJob("bad_passed", ok), "dep_bad", "checkPassed"),
        after(MakeJob("bad_failed", ok), "dep_bad", "checkFailed"),
        after(MakeJob("bad_done", ok), "dep_bad", "done")})}});
    Ok({"taskqueue", "add", "--file", file, "--taskqueue", "deps", "--concurrency", "4"}, "deps: jobs accepted");
    WaitUntil(40, []() {
        return JobState("good_passed") == "succeeded" && JobState("good_failed") == "closed" &&
               JobState("bad_failed") == "succeeded" && JobState("bad_done") == "succeeded" &&
               JobState("bad_passed") == "blocked";
    });
    Check(JobState("good_passed") == "succeeded", "deps: checkPassed starts after a pass");
    const json skipped = Job("good_failed");
    Check(skipped.value("state", std::string()) == "closed" &&
              skipped.value("skipped_by", std::string()) == "dep_good" &&
              skipped.value("attempts", json::array()).empty(),
          "deps: checkFailed is skipped after a pass and never runs: " + skipped.dump().substr(0, 400));
    Check(JobState("bad_failed") == "succeeded", "deps: checkFailed starts after a failure");
    Check(JobState("bad_done") == "succeeded", "deps: done starts after a failure");
    Check(JobState("bad_passed") == "blocked", "deps: checkPassed is blocked by a failure");
}

// Two jobs write the same file through two names of one folder (a junction).
void CheckResourceLinks(bool resolve) {
    const std::string tag = resolve ? "on" : "off";
    const auto writer = [&](const std::string& id, const wchar_t* folder) {
        json job = MakeJob(id, "ping -n 7 127.0.0.1");
        job["cwd"] = WideToUtf8(g_root + folder);
        job["resources"] = {{"write", json::array({"shared.txt"})}};
        return job;
    };
    const std::string a = "link_real_" + tag, b = "link_name_" + tag;
    const std::string file = WriteJson(L"links.json",
                                       {{"jobs", json::array({writer(a, L"\\real"), writer(b, L"\\link")})}});
    Ok({"taskqueue", "add", "--file", file, "--taskqueue", "links_" + tag, "--concurrency", "2"},
       "links " + tag + ": jobs accepted");
    WaitUntil(60, [&]() { return JobState(a) == "succeeded" && JobState(b) == "succeeded"; });
    const auto attempt = [](const std::string& id) {
        const json attempts = Job(id).value("attempts", json::array());
        return attempts.empty() ? json::object() : attempts.back();
    };
    json first = attempt(a), second = attempt(b);
    const auto text = [](const json& j, const char* key) { return j.value(key, std::string()); };
    if (text(second, "start") < text(first, "start")) std::swap(first, second);
    const bool complete = !text(first, "end").empty() && !text(second, "start").empty();
    const bool apart = text(second, "start") >= text(first, "end");
    Check(complete && apart == resolve,
          "links " + tag + (resolve ? ": the two names wait for each other: " : ": the two names run together: ") +
              first.dump().substr(0, 300) + " / " + second.dump().substr(0, 300));
}

std::string CreateTask(const std::string& title, const std::string& build,
                       const std::vector<std::string>& extra = {}) {
    const json defaults = {
        {"build", build}, {"test", "cmd.exe /c echo TEST_OK"}, {"cwd", WideToUtf8(g_proj)},
        {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
        {"escalateFallback", {{"afterSec", 300}}}};
    std::vector<std::string> args = {"task", "create", "--title", title, "--card-defaults", defaults.dump()};
    args.insert(args.end(), extra.begin(), extra.end());
    const std::string id = Ok(args, "task: create " + title).value("id", std::string());
    Ok({"direction", "add", "--task", id, "--number", "c1", "--title", "Card of " + title, "--body", "Body"},
       "task: card for " + title);
    return id;
}

std::string TaskState(const std::string& id) {
    const json body = Cli({"task", "show", id}).body;
    return body.value("task", body).value("state", std::string());
}

// `direction list` is used because `direction show` has no state for a card that was not started.
std::string CardState(const std::string& task) {
    const json body = Cli({"direction", "list", "--task", task}).body;
    const json cards = body.value("directions", json::array());
    return cards.size() == 1 ? cards[0].value("state", std::string()) : "cards=" + std::to_string(cards.size());
}

void CheckTaskChainAndTree() {
    const std::string pass = "cmd.exe /c echo BUILD_OK";
    const std::string first = CreateTask("First", pass);
    const std::string next = CreateTask("Next", pass, {"--after", first});
    const std::string planned = CreateTask("Planned", pass, {"--after-planned", first});
    const std::string broken = CreateTask("Broken", "cmd.exe /c exit 1");
    const std::string held = CreateTask("Held", pass, {"--after", broken});
    Refused({"task", "update", first, "--after", next}, "task: a loop of prerequisites is refused");
    Check(CardState(next) == "planned", "task: a chained card waits for the task before it");

    // Whole tasks as steps of one tree, run next to the chain.
    const std::string stepA = CreateTask("Step A", pass), stepB = CreateTask("Step B", pass);
    const auto node = [](const char* id, const std::string& task) {
        return json{{"type", "task"}, {"id", id}, {"taskId", task}};
    };
    const auto startTree = [&](const char* id, const json& children) {
        const std::string file = WriteJson(L"tree.json", {{"id", id}, {"summary", "Headless task tree"},
            {"cwd", WideToUtf8(g_proj)}, {"triage", false},
            {"root", {{"type", "sequence"}, {"id", "root"}, {"children", children}}}});
        Ok({"bt", "start", "--file", file}, std::string("tree: start ") + id);
    };
    const auto treeState = [](const char* id) {
        return Cli({"bt", "get", "--id", id}).body.value("state", std::string());
    };
    startTree("task-steps", json::array({node("a", stepA), node("b", stepB)}));
    startTree("task-missing", json::array({node("x", "task_no_such")}));
    const std::string bad = CreateTask("Bad step", "cmd.exe /c exit 1"), never = CreateTask("Never", pass);
    startTree("task-fails", json::array({node("bad", bad), node("never", never)}));

    Ok({"direction", "run", "c1", "--task", first}, "task: run the first card");
    Ok({"direction", "run", "c1", "--task", broken}, "task: run the card that fails");
    WaitUntil(90, [&]() {
        return TaskState(next) == "succeeded" && CardState(broken) == "waitForLLM(SV)" &&
               treeState("task-fails") == "failed" && treeState("task-steps") == "succeeded" && treeState("task-missing") == "failed";
    });
    Check(TaskState(first) == "succeeded", "task: the first task succeeds: " + TaskState(first));
    Check(TaskState(next) == "succeeded", "task: --after starts the next task by itself: " + TaskState(next));
    Check(CardState(planned) == "planned", "task: --after-planned waits for direction run: " + CardState(planned));
    // A card started by hand asks the supervisor when it fails; one started by a tree just fails.
    Check(CardState(broken) == "waitForLLM(SV)", "task: a failed card waits for the supervisor: " + CardState(broken));
    Ok({"bt", "cancel", "--id", "card-" + broken + "-c1"}, "task: give up the failed card");
    Ok({"task", "close", broken, "--result", "failed", "--reason", "test"}, "task: close the task as failed");
    Sleep(3000);  // long enough for a wrong start to show
    Check(CardState(held) == "planned", "task: a failed prerequisite holds the next task: " + CardState(held));
    Check(treeState("task-steps") == "succeeded" && TaskState(stepA) == "succeeded" &&
              TaskState(stepB) == "succeeded", "tree: task nodes run whole tasks: " + treeState("task-steps"));
    Check(treeState("task-missing") == "failed", "tree: an unknown task fails the node");
    const std::string failure = Cli({"bt", "get", "--id", "task-fails"}).output;
    Check(treeState("task-fails") == "failed" && failure.find("task_failed") != std::string::npos,
          "tree: a failed task fails the tree with class task_failed: " + failure.substr(0, 400));
    Check(CardState(never) == "planned", "tree: the step after a failed task never starts: " + CardState(never));
}

json Schedule(const std::string& name) {
    const json body = Cli({"routine", "schedules"}).body;
    for (const auto& row : body.value("schedules", json::array())) {
        if (row.value("name", std::string()) == name) return row;
    }
    return json::object();
}

json History(const std::string& name) {
    return Cli({"routine", "history", name}).body.value("runs", json::array());
}

const char* const kRoutines[] = {"hl-due", "hl-late", "hl-late-catchup"};

void PrepareRoutines() {
    const std::string file = WriteJson(L"routine.json", {{"id", "hl"}, {"triage", false},
        {"root", {{"type", "exec"}, {"id", "hello"}, {"summary", "Say hello"},
                  {"command", "cmd /c echo HEADLESS_ROUTINE_OK"}, {"timeoutSec", 30}}}});
    for (const char* name : kRoutines) {
        Ok({"routine", "save", "--name", name, "--file", file, "--summary", "Headless routine", "--reason", "test"},
           std::string("routine: save ") + name);
    }
    Refused({"routine", "schedule", "hl-none", "--daily", "09:00"}, "routine: an unknown routine cannot be scheduled");
    Refused({"routine", "schedule", "hl-due", "--daily", "25:00"}, "routine: a bad time is refused");
    Refused({"routine", "schedule", "hl-due", "--on"}, "routine: a new schedule needs a time");
    Check(Schedule("hl-due").empty(), "routine: refused schedules are not stored");

    Ok({"routine", "schedule", "hl-due", "--weekly", "mon,fri", "--at", "09:30"}, "routine: weekly schedule");
    const json weekly = Schedule("hl-due");
    Check(weekly.value("mode", std::string()) == "weekly" && weekly.value("time", std::string()) == "09:30" &&
              weekly.value("days", json::array()) == json::array({"mon", "fri"}) &&
              weekly.value("nextRunAt", int64_t{0}) > static_cast<int64_t>(std::time(nullptr)),
          "routine: weekly schedule is listed with its next start: " + weekly.dump());
    for (const char* name : kRoutines) {
        Ok({"routine", "schedule", name, "--every", "60", "--catch-up",
            std::string(name) == "hl-late-catchup" ? "on" : "off"}, std::string("routine: hourly ") + name);
    }
    Ok({"routine", "run", "hl-due", "--wait"}, "routine: manual run");
}

// Moves the next starts while the core is stopped, as if it had been off at that time.
void ShiftSchedules() {
    const std::wstring store = g_data + L"\\routine-schedules.json";
    json doc = json::parse(ReadFileUtf8Wide(store), nullptr, false);
    const bool readable = doc.is_object() && doc["schedules"].is_array() && doc["schedules"].size() == 3;
    Check(readable, "routine: schedules are stored on disk");
    if (!readable) return;
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    for (auto& s : doc["schedules"]) s["nextRunAt"] = s["name"] == "hl-due" ? now + 5 : now - 1800;
    WriteFileAtomicWide(store, doc.dump(2));
}

void CheckScheduledRuns() {
    WaitUntil(60, []() {
        const json due = History("hl-due"), late = History("hl-late-catchup");
        return due.size() == 2 && due[0]["state"] == "succeeded" && late.size() == 1 &&
               late[0]["state"] == "succeeded" && Schedule("hl-late").value("lastResult", std::string()) == "missed";
    });
    const json due = History("hl-due");
    Check(due.size() == 2 && due[0]["trigger"] == "schedule" && due[0]["state"] == "succeeded" &&
              due[1]["trigger"] == "manual", "routine: starts by itself after a core restart: " + due.dump());
    const json late = History("hl-late-catchup");
    Check(late.size() == 1 && late[0]["trigger"] == "schedule" && late[0]["state"] == "succeeded",
          "routine: catch-up runs a missed start once: " + late.dump());
    const json missed = Schedule("hl-late");
    Check(missed.value("lastResult", std::string()) == "missed" && History("hl-late").empty(),
          "routine: a missed start without catch-up is only recorded: " + missed.dump());
    for (const char* name : kRoutines) {
        Check(Schedule(name).value("nextRunAt", int64_t{0}) > static_cast<int64_t>(std::time(nullptr)),
              std::string("routine: next start is in the future: ") + name);
    }

    const json log = Ok({"routine", "log", "hl-due", "--lines", "50"}, "routine: log of the newest run");
    Check(!due.empty() && log.value("runId", std::string()) == due[0].value("runId", std::string("?")) &&
              log.dump().find("HEADLESS_ROUTINE_OK") != std::string::npos,
          "routine: the log shows the job output: " + log.dump().substr(0, 600));

    Ok({"routine", "schedule", "hl-due", "--off"}, "routine: switch the schedule off");
    Check(!Schedule("hl-due").value("enabled", true), "routine: the schedule is off but kept");
    Ok({"routine", "unschedule", "hl-late"}, "routine: remove a schedule");
    Check(Schedule("hl-late").empty(), "routine: the removed schedule is gone");
    Ok({"routine", "show", "hl-late"}, "routine: the routine itself stays");

    const json deleted = Ok({"routine", "delete", "hl-due"}, "routine: delete");
    const json moved = deleted.value("movedTo", json::array());
    Check(deleted.value("scheduleRemoved", false) && !moved.empty() &&
              PathExistsWide(Utf8ToWide(moved[0].get<std::string>())) && Schedule("hl-due").empty(),
          "routine: delete keeps a copy and removes the schedule: " + deleted.dump());
    Refused({"routine", "show", "hl-due"}, "routine: a deleted routine is not found");
    Check(History("hl-due").size() == 2, "routine: the history stays after deletion");
}

void WriteConfig(bool resolveLinks) {
    WriteFileAtomicWide(g_data + L"\\config.json",
                        json{{"triage_mode", "off"}, {"triage_llm_mode", "manual"},
                             {"resource_resolve_links", resolveLinks},
                             {"chat", {{"enabled", false}}}, {"webui", {{"enabled", false}}}}.dump(2));
}

}  // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    // The CLI must never open a dashboard or start another core, and no job may look like a
    // part of the session that runs this test.
    SetEnvironmentVariableW(L"HANCHO_AUTOSTART", L"off");
    SetEnvironmentVariableW(L"HANCHO_NO_DIALOGS", L"1");
    for (const wchar_t* name : {L"HANCHO_LOG_DIR", L"HANCHO_DEMO", L"PC_ORIGIN_SESSION",
                                L"CLAUDE_CODE_SESSION_ID", L"CLAUDE_CODE_HOST_SESSION_ID"}) {
        SetEnvironmentVariableW(name, nullptr);
    }

    g_root = (std::filesystem::temp_directory_path() /
              (L"pc_headless_features_" + std::to_wstring(GetCurrentProcessId()))).wstring();
    g_data = g_root + L"\\data";
    g_proj = g_root + L"\\proj";
    std::error_code ec;
    for (const std::wstring& dir : {g_data, g_proj, g_root + L"\\real"}) std::filesystem::create_directories(dir, ec);
    const bool linked =
        _wsystem((L"mklink /J \"" + g_root + L"\\link\" \"" + g_root + L"\\real\" >nul").c_str()) == 0;
    Check(linked, "links: junction created");
    SetDataDirectoryOverride(g_data);

    WriteConfig(false);
    const std::wstring worker = g_data + L"\\mock_worker.bat";
    WriteFileAtomicWide(worker, "@echo off\r\necho Worker finished\r\nexit /b 0\r\n");
    WriteFileAtomicWide(g_data + L"\\engines.json", json{{"default", "test-worker"}, {"engines", {{"test-worker", {
        {"command", platform::QuoteCommandArg(WideToUtf8(worker)) + " --model {model} --prompt {prompt}"},
        {"models", json::array({"test-m1"})}, {"defaultModel", "test-m1"}}}}}}.dump(2));

    DWORD pid = StartCore();
    if (pid) {
        PrepareRoutines();
        CheckDependencyConditions();
        CheckResourceLinks(false);
        CheckTaskChainAndTree();
        StopCore(pid);

        ShiftSchedules();
        WriteConfig(true);
        pid = StartCore();
        CheckScheduledRuns();
        CheckResourceLinks(true);

        HWND window = nullptr;
        bool dashboard = false;
        while ((window = FindWindowExW(nullptr, window, L"HanchoDashboardWnd", nullptr)) != nullptr) {
            wchar_t title[1024] = {};
            GetWindowTextW(window, title, 1024);
            if (DashboardTitleMatches(title, g_data)) dashboard = true;
        }
        Check(!dashboard, "no dashboard was opened for this data directory");
        StopCore(pid);
    } else {
        Check(false, "headless core starts");
    }

    if (g_failures == 0) {
        std::filesystem::remove(g_root + L"\\link", ec);  // the junction only, not its target
        std::filesystem::remove_all(g_root, ec);
    } else {
        std::fprintf(stderr, "Kept for diagnosis: %s\n", WideToUtf8(g_root).c_str());
    }
    std::printf("%s (%d passed, %d failures)\n", g_failures ? "FAILED" : "ALL PASSED", g_passes, g_failures);
    return g_failures ? 1 : 0;
}
