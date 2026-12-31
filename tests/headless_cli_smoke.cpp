// Runs every hancho-cli command against a real headless core and checks what each one did.
//
// The commands come from the CLI itself: `hancho-cli --list --json` is the catalog, and the test
// fails when a command or subcommand in it was not run here. Commands that worked but were missing
// from the catalog once are listed in kMustBeListed. So a new command needs a check in this file.
//
// Everything stays inside a temporary folder: own data directory, a script instead of an LLM, Chat
// bound to 127.0.0.1, and only --dry-run for `power suspend` and `power shutdown`.
// Not run, because they open a window or a browser: `dashboard show` and `web` without --json.
//
// Build: cmake --build build --config Release --target headless_cli_smoke
// Run:   build\Release\headless_cli_smoke.exe

#include "common.h"
#include "ipc_client.h"
#include "nlohmann/json.hpp"
#include "platform/platform.h"

#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace pc;
using json = nlohmann::json;

namespace {

using Args = std::vector<std::string>;

int g_failures = 0;
int g_passes = 0;
std::wstring g_root, g_data, g_proj;
std::set<std::string> g_covered;  // "task", "task create", ...

constexpr int kChatPort = 52426;

// Commands that RunCli accepted while `--list --json` did not name them.
const char* const kMustBeListed[] = {
    "run", "web", "reset", "quit", "hosts add", "hosts list", "hosts ping", "hosts remove",
    "translate get", "translate status", "translate clear", "workspace list", "workspace prune",
    "task delete", "taskqueue close", "taskqueue remove", "chat peers",
    "bt expand", "bt restart", "bt templates", "bt wake",
};

void Check(bool ok, const std::string& msg) {
    if (ok) {
        ++g_passes;
    } else {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", msg.c_str());
    }
}

std::string Join(const Args& args) {
    std::string out;
    for (const auto& arg : args) out += (out.empty() ? "" : " ") + arg.substr(0, 80);
    return out;
}

std::string Text(const json& j, const char* key) {
    const auto it = j.is_object() ? j.find(key) : j.end();
    return j.is_object() && it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

json Items(const json& j, const char* key) {
    const auto it = j.is_object() ? j.find(key) : j.end();
    return j.is_object() && it != j.end() && it->is_array() ? *it : json::array();
}

bool Contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

std::wstring SiblingExe(const wchar_t* name) {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return (std::filesystem::path(buf).parent_path() / name).wstring();
}

struct CliResult {
    int exitCode = -1;
    std::string output;
    json body = json::object();  // the JSON object in the output, or an empty object
};

CliResult Cli(Args args, bool asJson = true) {
    if (asJson) args.insert(args.begin(), "--json");
    std::wstring cmd = L"\"" + SiblingExe(L"hancho-cli.exe") + L"\" --data-dir \"" + g_data + L"\"";
    for (const auto& arg : args) cmd += L" " + Utf8ToWide(platform::QuoteCommandArg(arg));

    CliResult result;
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) return result;
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);
    HANDLE hNull = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = hNull;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;
    PROCESS_INFORMATION pi = {};
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                   g_proj.c_str(), &si, &pi);
    CloseHandle(hWrite);
    if (hNull != INVALID_HANDLE_VALUE) CloseHandle(hNull);
    if (ok) {
        CloseHandle(pi.hThread);
        // Kills a command that hangs, so that one bad command cannot stop the whole test.
        std::thread guard([process = pi.hProcess]() {
            if (WaitForSingleObject(process, 120000) == WAIT_TIMEOUT) TerminateProcess(process, 9999);
        });
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(hRead, buf, sizeof(buf), &n, nullptr) && n > 0) result.output.append(buf, n);
        guard.join();
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        result.exitCode = static_cast<int>(code);
    }
    CloseHandle(hRead);
    const size_t begin = result.output.find('{');
    const size_t end = result.output.rfind('}');
    if (begin != std::string::npos && end != std::string::npos && end > begin) {
        const json parsed = json::parse(result.output.substr(begin, end - begin + 1), nullptr, false);
        if (parsed.is_object()) result.body = parsed;
    }
    return result;
}

void Cover(const Args& args) {
    if (args.empty()) return;
    g_covered.insert(args[0]);
    if (args.size() > 1 && !args[1].empty() && args[1][0] != '-') g_covered.insert(args[0] + " " + args[1]);
    if (args[0] == "bt" && args.size() > 2 && args[1] == "wait" && args[2] == "--all") g_covered.insert("bt wait --all");
}

// The command must succeed. Some answers have no "ok" field; an "ok": false is always an error.
json Ok(const Args& args) {
    const CliResult r = Cli(args);
    const bool ok = r.exitCode == 0 && !r.body.empty() && r.body.value("ok", true);
    Check(ok, Join(args) + ": exit=" + std::to_string(r.exitCode) + " " + r.output.substr(0, 700));
    if (ok) Cover(args);
    return r.body;
}

// For commands that only read: also checks the text a person sees. Returns the JSON.
json Shows(const Args& args, const std::string& expected = "") {
    const CliResult text = Cli(args, false);
    Check(text.exitCode == 0 && !text.output.empty() && Contains(text.output, expected),
          Join(args) + " (text): exit=" + std::to_string(text.exitCode) + " wanted '" + expected + "' in " +
              text.output.substr(0, 700));
    return Ok(args);
}

// The command must fail, say why in JSON, and mention `expected`.
void Refused(const Args& args, const std::string& expected = "") {
    const CliResult r = Cli(args);
    Check(r.exitCode != 0 && !r.body.value("ok", true) && !Text(r.body, "error").empty() &&
              Contains(r.output, expected),
          Join(args) + " must be refused: exit=" + std::to_string(r.exitCode) + " " + r.output.substr(0, 500));
}

bool WaitUntil(int seconds, const std::function<bool()>& done) {
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(seconds) * 1000;
    for (;;) {
        if (done()) return true;
        if (GetTickCount64() >= deadline) return false;
        Sleep(300);
    }
}

std::string Utf8Path(const std::wstring& path) { return WideToUtf8(path); }

std::string WriteText(const std::wstring& path, const std::string& text) {
    WriteFileAtomicWide(path, text);
    return Utf8Path(path);
}

std::string WriteJson(const std::wstring& name, const json& value) {
    return WriteText(g_root + L"\\" + name, value.dump(2));
}

bool Exists(const std::wstring& path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

json Ping() {
    std::string resp, err;
    if (!SendIpcRequest("{\"action\":\"ping\"}", resp, err, false, 5000)) return json::object();
    const json j = json::parse(resp, nullptr, false);
    return j.is_object() ? j : json::object();
}

DWORD CorePid() { return static_cast<DWORD>(Ping().value("pid", 0)); }

DWORD StartCore() {
    std::wstring cmd = L"\"" + SiblingExe(L"Hancho.exe") + L"\" --headless --data-dir \"" + g_data + L"\"";
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        g_proj.c_str(), &si, &pi)) return 0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    WaitUntil(30, []() { return Ping().value("ok", false); });
    return CorePid();
}

// Stops the core with `hancho-cli quit`. It is killed only when it does not leave by itself.
void QuitCore() {
    const DWORD pid = CorePid();
    HANDLE process = pid ? OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, pid) : nullptr;
    Check(process != nullptr, "quit: the core is running");
    Ok({"quit", "--cancel-jobs"});
    if (!process) return;
    const bool stopped = WaitForSingleObject(process, 20000) == WAIT_OBJECT_0;
    Check(stopped, "quit: the core stops");
    if (!stopped) TerminateProcess(process, 1);
    CloseHandle(process);
}

void UseDataDirectory(const std::wstring& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    g_data = dir;
    SetDataDirectoryOverride(dir);
}

void WriteSettings(int chatPort) {
    WriteFileAtomicWide(g_data + L"\\config.json",
        json{{"triage_mode", "semi"}, {"triage_llm_mode", "manual"}, {"triage_llm_engine", "test-worker"},
             {"triage_supervisor_engine", "test-worker"}, {"translate_mode", "off"}, {"webui", {{"enabled", false}}},
             {"chat", {{"enabled", false}, {"bind", "127.0.0.1"}, {"port", chatPort}}}}.dump(2));
    // Stands in for every LLM. It answers with mock_answer.json when a result file is asked for.
    const std::wstring worker = g_data + L"\\mock_worker.bat";
    WriteFileAtomicWide(worker,
        "@echo off\r\necho OK\r\nif not defined PC_BT_RESULT_FILE exit /b 0\r\n"
        "if exist \"%~dp0mock_answer.json\" copy /y \"%~dp0mock_answer.json\" \"%PC_BT_RESULT_FILE%\" >nul\r\nexit /b 0\r\n");
    const json engine = {{"command", platform::QuoteCommandArg(Utf8Path(worker)) + " --model {model} --prompt {prompt}"},
                         {"models", json::array({"test-m1", "test-m2"})}, {"defaultModel", "test-m1"}};
    WriteFileAtomicWide(g_data + L"\\engines.json",
                        json{{"default", "test-worker"}, {"engines", {{"test-worker", engine}}}}.dump(2));
}

// --- Process commands ------------------------------------------------------------------------

std::string ProcessState(const std::string& id) {
    const json body = Cli({"list", "--id", id}).body;
    const json processes = Items(body, "processes");
    return processes.empty() ? Text(body.value("process", json::object()), "state") : Text(processes[0], "state");
}

std::string StartedId(const json& started) {
    return std::to_string(started.value("process", json::object()).value("id", started.value("id", 0)));
}

void CheckProcesses() {
    const json done = Ok({"start", "--name", "cov-echo", "--wait", "--", "cmd", "/c", "echo", "COV_ECHO"});
    const std::string echoId = StartedId(done);
    const CliResult failed = Cli({"start", "--wait", "--", "cmd", "/c", "exit", "7"});
    Check(failed.exitCode == 7, "start --wait returns the exit code of the program: " + std::to_string(failed.exitCode));
    Refused({"start"}, "Missing --cmd");
    Refused({"start", "--pty", "--", "cmd", "/c", "ver"});

    Shows({"logs", "--id", echoId}, "COV_ECHO");
    Shows({"logs", "--id", echoId, "--digest"}, "COV_ECHO");
    Shows({"list"}, "cov-echo");
    Shows({"status"});
    Ok({"status", "--brief"});
    Ok({"wait", "--id", echoId});

    const std::string script = WriteText(g_proj + L"\\ask.bat",
        "@echo off\r\necho COV_READY\r\nset /p X=\r\necho GOT_%X%\r\nping -n 60 127.0.0.1 >nul\r\n");
    const std::string askId = StartedId(Ok({"start", "--name", "cov-ask", "--", "cmd", "/c", script}));
    Ok({"wait", "--id", askId, "--wait-for", "COV_READY", "--from-start", "--wait-ms", "15000"});
    Ok({"send", "--id", askId, "--input", "hello", "--wait-for", "GOT_hello", "--wait-ms", "15000"});
    const CliResult timeout = Cli({"wait", "--id", askId, "--wait-ms", "300"});
    Check(timeout.exitCode == 124, "wait: exit code 124 on a timeout: " + std::to_string(timeout.exitCode));
    Ok({"kill", "--id", askId});
    Check(WaitUntil(15, [&]() { return ProcessState(askId) != "running"; }), "kill: the process ends");
    Refused({"kill", "--id", "999999"});

    // Worker details of a process whose output is read as an LLM stream.
    const std::string worker = Utf8Path(g_data + L"\\mock_worker.bat");
    const std::string workerId = StartedId(Ok({"start", "--name", "cov-worker", "--engine", "claude", "--stream",
                                               "--wait", "--", "cmd", "/c", worker}));
    Shows({"worker", "status", workerId});
    Shows({"worker", "stream", workerId});
    Ok({"worker", "info", workerId, "--goal", "Cover the CLI", "--notes", "Noted by the test"});
    Check(Contains(Cli({"list", "--id", workerId, "--full"}).output, "Cover the CLI"), "worker info: the goal is stored");

    // Asking for help must not do the work.
    const std::string slowId = StartedId(Ok({"start", "--name", "cov-slow", "--", "ping", "-n", "60", "127.0.0.1"}));
    for (const Args& help : {Args{"kill-all", "--help"}, Args{"kill-all", "-h"}, Args{"help", "kill-all"},
                             Args{"clear", "--help"}, Args{"clear", "-h"}, Args{"help", "clear"}}) {
        const CliResult r = Cli(help, false);
        Check(r.exitCode == 0 && Contains(r.output, "Usage: hancho-cli"), Join(help) + " prints help: " + r.output.substr(0, 200));
    }
    Check(ProcessState(slowId) == "running", "help for kill-all kills nothing: " + ProcessState(slowId));
    Check(Contains(Cli({"list"}).output, "cov-echo"), "help for clear removes nothing");
    Ok({"kill-all"});
    Check(WaitUntil(15, [&]() { return ProcessState(slowId) != "running"; }), "kill-all: the process ends");
    Ok({"clear"});
    Check(!Contains(Cli({"list"}).output, "cov-slow"), "clear: finished processes leave the list");
}

// --- Task queue ------------------------------------------------------------------------------

json Job(const std::string& id) { return Cli({"taskqueue", "get", id}).body.value("job", json::object()); }
std::string JobState(const std::string& id) { return Text(Job(id), "state"); }

bool WaitJob(const std::string& id, const std::string& state) {
    const bool ok = WaitUntil(40, [&]() { return JobState(id) == state; });
    Check(ok, "job " + id + " becomes " + state + ": " + Job(id).dump().substr(0, 500));
    return ok;
}

json MakeJob(const std::string& id, const std::string& command) {
    return {{"id", id}, {"summary", "Coverage job " + id}, {"command", command}, {"timeoutSec", 60}, {"maxAttempts", 1}};
}

std::string QueueFile(const std::string& queue, const std::vector<json>& jobs, bool triage = false) {
    return WriteJson(Utf8ToWide(queue) + L".json",
                     {{"taskqueue", queue}, {"concurrency", 2}, {"triage", triage}, {"jobs", jobs}});
}

void CheckTaskQueue() {
    const std::string pass = "cmd /c echo COV_JOB_OK", fail = "cmd /c exit 3";
    const std::string flag = Utf8Path(g_proj + L"\\flag.txt");
    const std::string file = QueueFile("cov", {MakeJob("q_pass", pass), MakeJob("q_bad", fail),
                                               MakeJob("q_flaky", "cmd /c type " + flag), MakeJob("q_close", fail)});
    Ok({"taskqueue", "add", "--file", file, "--dry-run"});
    Check(JobState("q_pass").empty(), "taskqueue add --dry-run registers nothing");
    Refused({"taskqueue", "add"}, "--file is required");
    Ok({"taskqueue", "add", "--file", file});
    WaitJob("q_pass", "succeeded");
    WaitJob("q_bad", "failed");
    WaitJob("q_flaky", "failed");
    WaitJob("q_close", "failed");

    Shows({"taskqueue", "list", "cov"}, "q_pass");
    Shows({"taskqueue", "get", "q_pass", "--digest"}, "q_pass");
    Shows({"taskqueue", "why", "q_bad"}, "q_bad");
    Shows({"taskqueue", "graph", "cov"}, "q_pass");
    Check(Items(Ok({"taskqueue", "wait", "cov", "--timeout-ms", "1000"}), "jobs").size() == 4, "taskqueue wait returns the jobs");

    WriteText(g_proj + L"\\flag.txt", "here\r\n");
    Ok({"taskqueue", "retry", "q_flaky"});
    WaitJob("q_flaky", "succeeded");
    Refused({"taskqueue", "supersede", "q_bad"}, "--reason");
    Ok({"taskqueue", "supersede", "q_bad", "--id", "q_bad2", "--command", pass, "--reason", "test"});
    WaitJob("q_bad2", "succeeded");
    Ok({"taskqueue", "close", "q_close"});
    Check(JobState("q_close") == "closed", "taskqueue close: " + JobState("q_close"));

    // A paused queue keeps the next jobs pending, so they can be changed.
    Ok({"taskqueue", "pause", "cov"});
    Ok({"taskqueue", "add", "--file", QueueFile("cov", {MakeJob("p_one", pass), MakeJob("p_two", pass),
                                                       MakeJob("p_three", pass), MakeJob("p_four", pass)})});
    Ok({"taskqueue", "link", "--job", "p_two", "--depends-on", "p_one"});
    Check(Contains(Job("p_two").value("depends_on", json::array()).dump(), "p_one"), "taskqueue link stores the dependency");
    Ok({"taskqueue", "unlink", "--job", "p_two", "--depends-on", "p_one"});
    Check(Job("p_two").value("depends_on", json::array()).empty(), "taskqueue unlink removes the dependency");
    Ok({"taskqueue", "update", "--id", "p_one", "--patch", json{{"summary", "Changed by update"}}.dump()});
    Check(Text(Job("p_one"), "summary") == "Changed by update", "taskqueue update changes the summary");
    Ok({"taskqueue", "pause-job", "p_one"});
    Check(Job("p_one").value("paused", false), "taskqueue pause-job pauses the job");
    Ok({"taskqueue", "cancel", "p_two"});
    Check(JobState("p_two") == "cancelled", "taskqueue cancel: " + JobState("p_two"));
    Refused({"taskqueue", "takeover", "p_three"}, "--reason");
    Ok({"taskqueue", "takeover", "p_three", "--reason", "test"});
    Check(JobState("p_three") == "takenOver", "taskqueue takeover: " + JobState("p_three"));
    Ok({"taskqueue", "complete", "p_three", "--reason", "test", "--report", "Done by hand"});
    Check(Text(Job("p_three").value("takeover", json::object()), "result") == "succeeded",
          "taskqueue complete stores the result: " + Job("p_three").value("takeover", json::object()).dump());
    Check(JobState("p_four") == "pending", "taskqueue pause holds new jobs: " + JobState("p_four"));

    Ok({"taskqueue", "resume", "cov"});
    WaitJob("p_four", "succeeded");
    Check(JobState("p_one") == "pending", "taskqueue pause-job holds the job after the queue resumed: " + JobState("p_one"));
    Ok({"taskqueue", "resume-job", "p_one"});
    WaitJob("p_one", "succeeded");
    Ok({"taskqueue", "remove", "p_one"});
    Check(JobState("p_one").empty(), "taskqueue remove deletes the job");
    Refused({"taskqueue", "move", "p_four", "--to", "task_none"});
    Refused({"taskqueue", "get", "no_such_job"});

    // The running core must know the record; the restart section checks that it is also on disk.
    WriteText(g_proj + L"\\plain.log", "COV_PLAIN_LOG\r\n");
    Ok({"taskqueue", "record-plain", "--job-id", "plain_live", "--cmd", "cmd /c ver", "--exit-code", "0"});
    Check(JobState("plain_live") == "succeeded", "record-plain reaches the running core: " + JobState("plain_live"));
    // Relative to the caller's folder, not the core's.
    Ok({"taskqueue", "record-plain", "--job-id", "plain_failed", "--cmd", "x", "--exit-code", "5", "--log", "plain.log"});
    Check(JobState("plain_failed") == "failed" && Contains(Job("plain_failed").dump(), "plain.log"),
          "record-plain stores a failure with its log: " + Job("plain_failed").dump().substr(0, 500));
    const std::string first = Text(Ok({"taskqueue", "record-plain", "--cmd", "cmd /c ver"}), "job_id");
    const std::string second = Text(Ok({"taskqueue", "record-plain", "--cmd", "cmd /c ver"}), "job_id");
    Check(first != second && JobState(first) == "succeeded" && JobState(second) == "succeeded",
          "record-plain prints the stored id, a new one each time: " + first + " " + second);

    Ok({"taskqueue", "purge", "cov"});
    Check(JobState("p_four").empty(), "taskqueue purge removes finished jobs");

    WriteText(g_proj + L"\\fix.txt", "colour\r\n");
    Ok({"quickfix", "--file", Utf8Path(g_proj + L"\\fix.txt"), "--find", "colour", "--replace", "color", "--id", "q_fix"});
    WaitJob("q_fix", "succeeded");
    Check(Contains(ReadFileUtf8Wide(g_proj + L"\\fix.txt"), "color"), "quickfix changes the file");
    Refused({"quickfix", "--file", "x"}, "--find");

    const std::wstring report = g_root + L"\\report.xml";
    Ok({"run", "--file", QueueFile("cov_run", {MakeJob("r_ok", pass)}), "--report", Utf8Path(report)});
    Check(Contains(ReadFileUtf8Wide(report), "r_ok"), "run --report writes the report");
    const CliResult bad = Cli({"run", "--file", QueueFile("cov_run_bad", {MakeJob("r_bad", fail)}), "--exit-on-drain"});
    Check(bad.exitCode == 1, "run --exit-on-drain returns 1 for a failed job: " + std::to_string(bad.exitCode));
}

// --- Tasks and cards -------------------------------------------------------------------------

json TaskRecord(const std::string& id) {
    const json body = Cli({"task", "show", id}).body;
    return body.value("task", body);
}

// The state in the record of a closed task stays as it was, so this reads the shown status.
std::string TaskState(const std::string& id) {
    return Text(Cli({"task", "show", id}).body.value("status", json::object()), "state");
}

std::string CreateTask(const std::string& title, const std::string& build = "cmd.exe /c echo BUILD_OK") {
    const json defaults = {
        {"build", build}, {"test", "cmd.exe /c echo TEST_OK"}, {"cwd", Utf8Path(g_proj)},
        {"engines", json::array({{{"engine", "test-worker"}, {"model", "test-m1"}}})},
        {"escalateFallback", {{"afterSec", 300}}}};
    return Text(Ok({"task", "create", "--title", title, "--intent", "Coverage", "--card-defaults", defaults.dump()}), "id");
}

void CheckTasks() {
    const std::string id = CreateTask("Coverage task");
    Shows({"task", "show", id, "--why"}, "Coverage task");
    Shows({"task", "list"}, id);
    Ok({"task", "update", id, "--title", "Renamed task"});
    Check(Text(TaskRecord(id), "title") == "Renamed task", "task update changes the title");
    Ok({"task", "note", id, "--text", "COV_NOTE"});
    Check(Contains(Cli({"task", "show", id}).output, "COV_NOTE"), "task note is in the log");

    Ok({"taskqueue", "add", "--file", QueueFile("cov_task", {MakeJob("t_job", "cmd /c echo ok")}), "--task", id});
    WaitJob("t_job", "succeeded");
    Ok({"task", "wait", id, "--timeout-ms", "20000"});
    Check(TaskState(id) == "succeeded", "task wait: the task succeeded: " + TaskState(id));
    Ok({"taskqueue", "move", "plain_cov", "--to", id});
    Check(Text(Job("plain_cov"), "task_id") == id, "taskqueue move changes the task");

    Refused({"task", "close", id, "--result", "maybe", "--reason", "x"}, "--result");
    Ok({"task", "close", id, "--result", "succeeded", "--reason", "test"});
    Check(TaskState(id) == "closed", "task close: " + TaskState(id));
    Ok({"task", "reopen", id, "--reason", "test"});
    Check(TaskState(id) != "closed", "task reopen: " + TaskState(id));
    Refused({"task", "show", "task_none"}, "not found");

    const std::string gone = CreateTask("Deleted task");
    Ok({"task", "delete", gone});
    Refused({"task", "show", gone});
}

json Card(const std::string& task, const std::string& number) {
    for (const auto& row : Items(Cli({"direction", "list", "--task", task}).body, "directions")) {
        const json card = row.value("card", json::object());
        if (Text(row, "number") == number || Text(card, "number") == number) return row;
    }
    return json::object();
}

std::string CardState(const std::string& task, const std::string& number) { return Text(Card(task, number), "state"); }

void CheckDirections() {
    const std::string task = CreateTask("Cards"), other = CreateTask("Other cards");
    const auto add = [&](const char* number, const char* title) {
        Ok({"direction", "add", "--task", task, "--number", number, "--title", title, "--body", "Body"});
    };
    add("c1", "First card");
    add("c2", "Second card");
    add("c3", "Third card");
    Ok({"direction", "add", "--task", task, "--number", "c4", "--title", "Fourth card", "--after-planned", "c1"});
    Shows({"direction", "list", "--task", task}, "First card");
    Shows({"direction", "show", "c1", "--task", task}, "First card");
    Ok({"direction", "edit", "c2", "--task", task, "--title", "Edited card"});
    Check(Text(Card(task, "c2"), "title") == "Edited card", "direction edit changes the title");
    Ok({"direction", "remove", "c4", "--task", task});
    Check(Card(task, "c4").empty(), "direction remove deletes the card");

    const json created = Ok({"direction", "create", "--task", task, "--title", "Loose direction"});
    std::string loose = Text(created, "id");
    if (loose.empty()) loose = Text(created, "directionId");
    Ok({"direction", "update", loose, "--title", "Updated direction"});
    Check(Contains(Cli({"direction", "show", loose}).output, "Updated direction"), "direction update changes the title");
    Ok({"direction", "move", loose, "--to", other});
    Check(Contains(Cli({"direction", "list", "--task", other}).output, "Updated direction"), "direction move changes the task");
    Ok({"direction", "delete", loose});
    Check(!Contains(Cli({"direction", "list", "--task", other}).output, "Updated direction"), "direction delete removes it");

    Ok({"direction", "force-state", "c3", "--task", task, "--state", "waiting", "--reason", "test"});
    Check(CardState(task, "c3") == "waiting", "direction force-state: " + CardState(task, "c3"));
    Ok({"direction", "force-state", "c3", "--task", task, "--clear"});
    Check(CardState(task, "c3") == "planned", "direction force-state --clear: " + CardState(task, "c3"));

    Refused({"direction", "takeover", "c2", "--task", task}, "--reason");
    Ok({"direction", "takeover", "c2", "--task", task, "--reason", "test"});
    Check(CardState(task, "c2") == "running", "direction takeover: " + CardState(task, "c2"));
    const std::string c2 = Text(Card(task, "c2"), "id");
    Ok({"direction", "close", "c2", "--task", task, "--result", "failed", "--reason", "test"});
    Check(CardState(task, "c2") == "closed", "direction close: " + CardState(task, "c2"));
    Ok({"direction", "reopen", c2, "--reason", "test"});
    Check(CardState(task, "c2") != "closed", "direction reopen: " + CardState(task, "c2"));
    Ok({"direction", "close", "c2", "--task", task, "--result", "failed", "--reason", "test"});
    const std::string redone = Text(Ok({"direction", "redo", "c2", "--task", task, "--reason", "test"}), "number");
    Check(!redone.empty() && CardState(task, redone) == "planned", "direction redo plans a new card: " + redone);

    Ok({"direction", "run", "c1", "--task", task});
    Check(WaitUntil(60, [&]() { return CardState(task, "c1") == "succeeded"; }),
          "direction run: the card succeeds: " + CardState(task, "c1"));
    Refused({"direction", "run", "none", "--task", task});

    const std::wstring exported = g_root + L"\\cards.md";
    Ok({"direction", "export", "--task", task, "--file", Utf8Path(exported)});
    const std::string document = ReadFileUtf8Wide(exported);
    Check(Contains(document, "## c1: First card [succeeded]") && Contains(document, "Body"),
          "direction export writes title, state and body: " + document.substr(0, 400));
    Check(Contains(Text(Ok({"direction", "export", "--task", task}), "markdown"), "First card"), "direction export prints the cards");
    const std::string imported = WriteText(g_root + L"\\import.md", "## 900-1: Imported card\n\nBody of the imported card.\n");
    Ok({"direction", "import", "--task", other, "--file", imported, "--dry-run"});
    Check(Card(other, "900-1").empty(), "direction import --dry-run writes nothing");
    Ok({"direction", "import", "--task", other, "--file", imported});
    Check(Text(Card(other, "900-1"), "title") == "Imported card", "direction import adds the card");
    WriteText(g_root + L"\\import.md", "## 900-1: Changed card\n\nBody of the imported card.\n");
    Check(Ok({"direction", "import", "--task", other, "--file", imported}).value("updated", 0) == 1, "direction import reports the update");
    Check(Text(Card(other, "900-1"), "title") == "Changed card", "direction import updates a planned card");
    size_t copies = 0;
    for (const auto& row : Items(Cli({"direction", "list", "--task", other}).body, "directions")) {
        copies += Contains(row.dump(), "\"900-1\"") ? 1 : 0;
    }
    Check(copies == 1, "direction import does not add the card twice: " + std::to_string(copies));

    // An exported document can be imported into another task: same cards, and no state in the titles.
    Ok({"direction", "force-state", "900-1", "--task", other, "--state", "waiting", "--reason", "test"});
    const std::wstring copied = g_root + L"\\copy.md";
    Ok({"direction", "export", "--task", other, "--file", Utf8Path(copied)});
    Check(Contains(ReadFileUtf8Wide(copied), "[waiting]"), "direction export writes the state of a held card");
    const std::string third = CreateTask("Copied cards");
    Ok({"direction", "import", "--task", third, "--file", Utf8Path(copied)});
    Check(Text(Card(third, "900-1"), "title") == "Changed card", "direction import reads an exported document: " + Card(third, "900-1").dump());
    // A card that is not planned is left alone.
    Check(Cli({"direction", "import", "--task", other, "--file", Utf8Path(copied)}).body.value("skipped", 0) == 1,
          "direction import skips a card that is not planned");
    Ok({"direction", "translate", "--task", other, "--translate-cards", "off"});
    // With translation on, the Japanese title is sent to the (mock) engine and is pending at first.
    Ok({"direction", "add", "--task", other, "--number", "900-2", "--title", "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"});
    const std::wstring config = g_data + L"\\config.json";
    const std::string before = ReadFileUtf8Wide(config);
    json translating = json::parse(before);
    translating["translate_mode"] = "auto";
    translating["translate_cards"] = "all";
    translating["translate_engine"] = "test-worker";
    WriteFileAtomicWide(config, translating.dump(2));
    const json translated = Ok({"direction", "translate", "--task", other});
    Check(translated.value("pending", 0) == 1, "direction translate asks for the Japanese title only: " + translated.dump());
    WriteFileAtomicWide(config, before);
}

// Purging removes what the other checks look at, so it runs after them.
void CheckPurge() {
    const std::string task = CreateTask("Purged task");
    Ok({"direction", "add", "--task", task, "--number", "x1", "--title", "Purged card"});
    Ok({"direction", "close", "x1", "--task", task, "--result", "ignored", "--reason", "test"});
    Ok({"task", "close", task, "--result", "succeeded", "--reason", "test"});
    Sleep(1500);  // older than 0 seconds
    Ok({"direction", "purge", "--older-than", "0"});
    Check(Card(task, "x1").empty(), "direction purge removes a closed card");
    Ok({"task", "purge", "--older-than", "0"});
    Refused({"task", "show", task});
}

// --- Behavior trees --------------------------------------------------------------------------

json Step(const std::string& id, const std::string& command) {
    return {{"type", "exec"}, {"id", id}, {"summary", "Step " + id}, {"command", command}, {"timeoutSec", 60}};
}

std::string TreeText(const std::string& id, const json& root) {
    return json{{"id", id}, {"summary", "Coverage tree"}, {"cwd", Utf8Path(g_proj)}, {"triage", false}, {"root", root}}.dump();
}

std::string TreeState(const std::string& id) { return Text(Cli({"bt", "get", "--id", id}).body, "state"); }

void WaitTree(const std::string& id, const std::string& state) {
    Check(WaitUntil(60, [&]() { return TreeState(id) == state; }), "tree " + id + " becomes " + state + ": " + TreeState(id));
}

void CheckTrees() {
    const std::string echo = "cmd /c echo ";
    const json two = {{"type", "sequence"}, {"id", "all"}, {"children", {Step("one", echo + "1"), Step("two", echo + "2")}}};
    const std::string file = WriteText(g_root + L"\\tree.json", TreeText("cov-edit", two));
    Shows({"bt", "validate", "--file", file});
    const CliResult invalid = Cli({"bt", "validate", "--bt", "{\"id\":\"x\",\"root\":{\"type\":\"nonsense\"}}"});
    Check(invalid.exitCode != 0 || !invalid.body.value("valid", true), "bt validate finds the error: " + invalid.output.substr(0, 300));
    Shows({"bt", "template"}, "card-sequence");
    Shows({"bt", "template", "card-sequence"}, "root");
    Shows({"bt", "templates"});
    Ok({"bt", "expand", "--file", file});

    // A paused tree has not started its steps, so every part of it can be edited.
    Ok({"bt", "start", "--file", file, "--paused", "true"});
    Ok({"bt", "append", "--id", "cov-edit", "--bt", Step("three", echo + "3").dump()});
    Ok({"bt", "insert", "--id", "cov-edit", "--after", "one", "--bt", Step("extra", echo + "extra").dump()});
    Ok({"bt", "replace", "--id", "cov-edit", "--node", "extra", "--bt", Step("swapped", echo + "COV_SWAPPED").dump()});
    Ok({"bt", "update", "--id", "cov-edit", "--node", "three", "--patch", json{{"command", echo + "COV_PATCHED"}}.dump()});
    Ok({"bt", "prune", "--id", "cov-edit", "--node", "two"});
    const std::string edited = Shows({"bt", "get", "--id", "cov-edit"}, "cov-edit").dump();
    Check(Contains(edited, "COV_SWAPPED") && Contains(edited, "COV_PATCHED") && !Contains(edited, "Step two") &&
              !Contains(edited, "echo extra"),
          "bt append, insert, replace, update and prune change the tree: " + edited.substr(0, 1500));
    Shows({"bt", "list"}, "cov-edit");
    Ok({"bt", "pause", "--id", "cov-edit", "--paused", "false"});
    WaitTree("cov-edit", "succeeded");
    Ok({"bt", "wait", "--id", "cov-edit", "--timeout-ms", "1000"});
    Check(Items(Shows({"bt", "tasks", "--id", "cov-edit"}), "jobs").size() == 3, "bt tasks lists the three jobs");
    const int runs = Cli({"bt", "get", "--id", "cov-edit"}).body.value("version", 0);
    Ok({"bt", "restart", "--id", "cov-edit"});
    Check(WaitUntil(60, [&]() {
              const json body = Cli({"bt", "get", "--id", "cov-edit"}).body;
              return Text(body, "state") == "succeeded" && body.value("version", 0) != runs;
          }), "bt restart runs the tree again");

    std::error_code ec;
    const std::wstring flag = g_proj + L"\\tree-flag.txt";
    std::filesystem::remove(flag, ec);
    Ok({"bt", "start", "--bt", TreeText("cov-retry", Step("needs", "cmd /c type tree-flag.txt"))});
    WaitTree("cov-retry", "failed");
    WriteText(flag, "here\r\n");
    Ok({"bt", "retry", "--id", "cov-retry"});
    WaitTree("cov-retry", "succeeded");

    const json gate = {{"type", "escalate"}, {"id", "gate"}, {"question", "Go on?"}, {"expect", {"go", "stop"}}, {"timeoutSec", 600}};
    Ok({"bt", "start", "--bt", TreeText("cov-gate", gate)});
    WaitTree("cov-gate", "waitForLLM(SV)");
    Refused({"bt", "resume", "--id", "cov-gate", "--node", "gate", "--answer", "go"}, "--rationale");
    Ok({"bt", "resume", "--id", "cov-gate", "--node", "gate", "--answer", "go", "--rationale", "test"});
    WaitTree("cov-gate", "succeeded");

    const json nap = {{"type", "wait"}, {"id", "nap"}, {"sec", 600}};
    Ok({"bt", "start", "--bt", TreeText("cov-wake", nap)});
    Ok({"bt", "start", "--bt", TreeText("cov-cancel", nap)});
    Ok({"bt", "wake", "--id", "cov-wake"});
    WaitTree("cov-wake", "succeeded");
    Ok({"bt", "wait", "--all", "--timeout-ms", "1000"});
    Ok({"bt", "cancel", "--id", "cov-cancel"});
    WaitTree("cov-cancel", "cancelled");
    Ok({"bt", "remove", "--id", "cov-cancel"});
    Refused({"bt", "get", "--id", "cov-cancel"}, "not found");

    const std::string task = CreateTask("Registered tree");
    Ok({"bt", "register", "--bt", TreeText("cov-registered", two), "--task", task});
    Check(Contains(Cli({"direction", "list", "--task", task}).output, "planned"), "bt register plans a direction");
}

// --- Routines --------------------------------------------------------------------------------

void CheckRoutines() {
    const json tree = {{"id", "r"}, {"triage", false}, {"root", Step("hello", "cmd /c echo COV_ROUTINE")}};
    const std::string file = WriteJson(L"routine.json", tree);
    Ok({"routine", "save", "--name", "cov-r", "--file", file, "--summary", "Coverage routine", "--reason", "test"});
    Ok({"routine", "save", "--name", "cov-from", "--from-bt", "cov-retry", "--reason", "test"});
    Shows({"routine", "list"}, "cov-r");
    Shows({"routine", "show", "cov-r"}, "cov-r");
    Ok({"routine", "run", "cov-r", "--wait"});
    Shows({"routine", "check", "cov-r"});
    Shows({"routine", "history", "cov-r"});
    Shows({"routine", "log", "cov-r"}, "COV_ROUTINE");
    Ok({"routine", "schedule", "cov-r", "--daily", "09:00"});
    Shows({"routine", "schedules"}, "cov-r");
    Ok({"routine", "unschedule", "cov-r"});
    Check(!Contains(Cli({"routine", "schedules"}).output, "cov-r"), "routine unschedule removes the schedule");
    Ok({"routine", "delete", "cov-from"});
    Refused({"routine", "show", "cov-from"}, "not found");

    // The mock worker answers with this file; a proposal must be approved before it can run.
    const std::wstring answer = g_data + L"\\mock_answer.json";
    const json proposal = {{"name", "cov-asked"}, {"summary", "Asked routine"}, {"bt", tree},
                           {"inputs", json::array()}, {"notes", ""}, {"rationale", "test"}};
    for (const char* name : {"cov-asked", "cov-rejected"}) {
        json named = proposal;
        named["name"] = name;
        WriteText(answer, named.dump());
        Ok({"routine", "ask", "Say hello", "--name", name, "--wait", "--timeout-ms", "60000"});
        const CliResult run = Cli({"routine", "run", name, "--wait"});
        Check(run.exitCode != 0, std::string("routine run refuses the proposal ") + name);
    }
    std::error_code ec;
    std::filesystem::remove(answer, ec);
    Refused({"routine", "approve", "cov-asked"}, "--user-said");
    Ok({"routine", "approve", "cov-asked", "--user-said", "yes, use it"});
    Ok({"routine", "run", "cov-asked", "--wait"});
    Ok({"routine", "reject", "cov-rejected", "--reason", "test"});
    Refused({"routine", "approve", "cov-rejected", "--user-said", "yes"}, "no pending proposal");
}

// --- Triage ----------------------------------------------------------------------------------

std::string TriageCard(const std::string& job) {
    for (const auto& card : Items(Cli({"triage", "list", "--all"}).body, "cards")) {
        if (Contains(card.dump(), job)) return Text(card, "id");
    }
    return "";
}

std::string CheckTriage() {
    const char* const jobs[] = {"tri_decide", "tri_manual", "tri_advise", "tri_handoff"};
    for (const char* job : jobs) {
        Ok({"taskqueue", "add", "--file", QueueFile(std::string("q_") + job, {MakeJob(job, "cmd /c exit 4")}, true)});
    }
    std::vector<std::string> ids;
    for (const char* job : jobs) {
        WaitUntil(40, [&]() { return !TriageCard(job).empty(); });
        ids.push_back(TriageCard(job));
        Check(!ids.back().empty(), std::string("triage: a card for ") + job);
    }
    Shows({"triage", "list"}, ids[0]);
    Shows({"triage", "show", ids[0]}, ids[0]);
    Refused({"triage", "decide", ids[0], "ignore"}, "reason");
    Ok({"triage", "decide", ids[0], "ignore", "--reason", "test"});
    Refused({"triage", "decide", ids[0], "ignore", "--reason", "again"}, "not pending");
    Ok({"triage", "manual", ids[1]});
    Ok({"triage", "advise", ids[2]});
    Check(!Text(Ok({"triage", "handoff", ids[3]}), "jobId").empty(), "triage handoff starts a supervisor job");
    Refused({"triage", "show", "no_card"}, "not found");
    Refused({"triage", "ack", ids[0]}, "no automatic decision");
    return ids[0];
}

// `ack` is for decisions that Hancho made alone. Real ones depend on the failure, so the stored
// decision of one card is changed while the core is stopped.
bool MakeDecisionAutomatic(const std::string& id) {
    std::error_code ec;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(g_data, ec)) {
        if (!entry.is_regular_file(ec) || entry.path().extension() != L".json") continue;
        json doc = json::parse(ReadFileUtf8Wide(entry.path().wstring()), nullptr, false);
        if (!doc.is_object() || !doc.contains("cards") || !doc["cards"].is_array()) continue;
        for (auto& card : doc["cards"]) {
            if (Text(card, "id") != id || !card.contains("decision") || !card["decision"].is_object()) continue;
            card["decision"]["by"] = "hancho-auto";
            card["decision"]["reviewed"] = false;
            card["state"] = "acted";
            WriteFileAtomicWide(entry.path().wstring(), doc.dump(2));
            return true;
        }
    }
    return false;
}

// --- Settings kept in the data directory -----------------------------------------------------

void CheckModelsAndPermits() {
    const auto llm = [](const char* op, const char* model, Args extra) {
        Args args = {"llm", op, "--list", "agent", "--engine", "test-worker", "--model", model};
        args.insert(args.end(), extra.begin(), extra.end());
        return Ok(args);
    };
    const auto row = [](const std::string& model) {
        for (const auto& item : Items(Cli({"llm", "list", "--list", "agent"}).body, "agent")) {
            if (Text(item, "model") == model) return item;
        }
        return json::object();
    };
    llm("add", "test-m1", {"--rank", "1", "--reason", "test"});
    Check(Text(row("test-m1"), "status") == "proposed", "llm add only proposes: " + row("test-m1").dump());
    Refused({"llm", "approve", "--list", "agent", "--engine", "test-worker", "--model", "test-m1"});
    llm("approve", "test-m1", {"--user-said", "yes"});
    Check(Text(row("test-m1"), "status") == "approved", "llm approve: " + row("test-m1").dump());
    Shows({"llm", "list"}, "test-m1");
    llm("disable", "test-m1", {"--reason", "test"});
    Check(!row("test-m1").value("enabled", true), "llm disable: " + row("test-m1").dump());
    llm("enable", "test-m1", {"--reason", "test"});
    Check(row("test-m1").value("enabled", false), "llm enable: " + row("test-m1").dump());
    llm("edit", "test-m1", {"--new-model", "test-m2", "--reason", "test"});
    Check(!row("test-m2").empty() && row("test-m1").empty(), "llm edit changes the model");
    llm("remove", "test-m2", {"--reason", "test"});
    Check(row("test-m2").empty(), "llm remove deletes the row");

    const auto permit = [](const std::string& target) {
        for (const auto& item : Items(Cli({"permit", "list"}).body, "permits")) {
            if (Text(item, "target") == target) return item;
        }
        return json::object();
    };
    Ok({"permit", "request", "--kind", "read_path", "--target", "C:/cov/a", "--reason", "test"});
    Ok({"permit", "request", "--kind", "command", "--target", "cov-b", "--reason", "test"});
    Refused({"permit", "request", "--kind", "anything", "--target", "x"}, "invalid permit kind");
    Shows({"permit", "list"}, "cov-b");
    const std::string first = Text(permit("C:/cov/a"), "id");
    Refused({"permit", "approve", first});
    Ok({"permit", "approve", first, "--user-said", "yes"});
    Check(permit("C:/cov/a").value("usable", false), "permit approve makes it usable: " + permit("C:/cov/a").dump());
    Ok({"permit", "revoke", first, "--reason", "test"});
    Check(!permit("C:/cov/a").value("usable", false), "permit revoke: " + permit("C:/cov/a").dump());
    Ok({"permit", "reject", Text(permit("cov-b"), "id"), "--reason", "test"});
    Check(!permit("cov-b").value("usable", false), "permit reject: " + permit("cov-b").dump());

    Shows({"worker", "health"});
    Ok({"worker", "probe", "--engine", "test-worker", "--model", "test-m1", "--no-cache", "--timeout", "30"});
    Ok({"worker", "health", "--reset", "test-worker/test-m1"});
    Refused({"worker", "probe"}, "--engine");

    Shows({"term", "show"});
    Ok({"term", "set", "--task", "epic"});
    Check(Contains(Cli({"term", "show"}).output, "epic"), "term set changes the word");
    Ok({"term", "reset"});
    Check(!Contains(Cli({"term", "show"}).output, "epic"), "term reset restores the word");

    Ok({"translate", "status"});
    Ok({"translate", "get", "--lang", "ja", "Hello"});
    Ok({"translate", "clear", "--lang", "ja"});
    Refused({"translate", "get", "Hello"}, "--lang");

    Ok({"hosts", "add", "cov-host", "127.0.0.1:1"});
    Shows({"hosts", "list"}, "cov-host");
    // Nothing listens on that port: the command must reach the host and report the failure.
    const CliResult ping = Cli({"hosts", "ping", "cov-host"});
    Check(ping.exitCode == 1 && Text(ping.body, "host") == "cov-host" && !Text(ping.body, "error").empty(),
          "hosts ping reports an unreachable host: " + ping.output.substr(0, 300));
    Cover({"hosts", "ping"});
    Ok({"hosts", "remove", "cov-host"});
    Refused({"hosts", "remove", "cov-host"});
}

void CheckMemoryAndUsage() {
    const std::string note = Text(Ok({"memory", "note", "--text", "COV_MEMORY uses a mock worker"}), "id");
    const std::string second = Text(Ok({"memory", "note", "--text", "COV_WRONG note"}), "id");
    Ok({"memory", "rebuild"});
    Shows({"memory", "search", "COV_MEMORY"}, "COV_MEMORY");
    Shows({"memory", "get", note}, "COV_MEMORY");
    Shows({"memory", "brief"});
    Shows({"memory", "stats"});
    Ok({"memory", "stats", "--compare-inject"});
    Ok({"memory", "approve", note});
    Ok({"memory", "retract", second, "--reason", "test"});
    Shows({"memory", "prune", "--dry-run"});

    Shows({"usage", "stats"});
    const std::wstring csv = g_root + L"\\usage.csv";
    Check(Cli({"usage", "export", "--out", Utf8Path(csv)}, false).exitCode == 0 && Exists(csv), "usage export writes a file");
    Ok({"usage", "export", "--format", "json"});
    Ok({"usage", "compact"});
    Refused({"usage", "nonsense"}, "unknown usage subcommand");

    Shows({"export", "list"}, "cov-retry");
    Ok({"export", "queues", "cov_run", "--format", "bash"});
    Ok({"export", "bt", "cov-retry"});
    Ok({"export", "knowledge"});
    Ok({"export", "all", "--out", Utf8Path(g_root + L"\\export")});
    Check(Exists(g_root + L"\\export\\knowledge.md") && Exists(g_root + L"\\export\\queues") &&
              Exists(g_root + L"\\export\\behavior-trees"),
          "export all writes queues, trees and knowledge");
    Refused({"export", "queues", "no_queue"}, "not found");
}

// --- Chat ------------------------------------------------------------------------------------

void CheckChat() {
    Refused({"chat", "send", "local", "hello"}, "disabled");
    Ok({"chat", "on"});
    const json status = Shows({"chat", "status"});
    Check(status.value("running", false) && Text(status.value("config", json::object()), "bind") == "127.0.0.1",
          "chat on starts the node on 127.0.0.1 only: " + status.dump().substr(0, 400));
    Shows({"chat", "hosts"});
    Shows({"chat", "peers"});
    Ok({"chat", "refresh"});

    const json sent = Ok({"chat", "send", "local", "COV_CHAT", "--from-peer", "a", "--to-peer", "b"});
    const json sentIds = Items(sent, "ids");
    const std::string id = sentIds.empty() ? "0" : std::to_string(sentIds[0].get<uint64_t>());
    Shows({"chat", "inbox", "--all"}, "COV_CHAT");
    Shows({"chat", "get", id}, "COV_CHAT");
    Check(Contains(Ok({"chat", "wait", "--since", "0", "--timeout", "5"}).dump(), "COV_CHAT"), "chat wait returns the message");
    Ok({"chat", "read", id});
    Shows({"chat", "log"}, "COV_CHAT");

    // A node ignores its own packets, so a second core on another data directory sends the file.
    const std::string file = WriteText(g_proj + L"\\chat.txt", "COV_FILE\r\n");
    const std::wstring receiver = g_data;
    UseDataDirectory(g_root + L"\\data2");
    WriteSettings(kChatPort + 1);
    Check(StartCore() != 0, "chat: a second core starts");
    Ok({"chat", "on"});
    Ok({"chat", "send", "127.0.0.1:" + std::to_string(kChatPort), "COV_WITH_FILE", "--file", file});
    UseDataDirectory(receiver);
    std::string incoming;
    WaitUntil(10, [&]() {
        for (const auto& message : Items(Cli({"chat", "inbox"}).body, "messages")) {
            if (Contains(Text(message, "text"), "COV_WITH_FILE")) incoming = std::to_string(message.value("id", uint64_t{0}));
        }
        return !incoming.empty();
    });
    Check(!incoming.empty(), "chat: the file message arrives: " + Cli({"chat", "inbox", "--all"}).output.substr(0, 900));
    if (!incoming.empty()) {
        const std::wstring dir = g_root + L"\\downloads";
        Ok({"chat", "download", incoming, "--dir", Utf8Path(dir), "--wait", "--timeout", "15"});
        Check(Contains(ReadFileUtf8Wide(dir + L"\\chat.txt"), "COV_FILE"), "chat download writes the file");
    }
    UseDataDirectory(g_root + L"\\data2");
    QuitCore();
    UseDataDirectory(receiver);
    Refused({"chat", "get", "999999"});

    Ok({"chat", "clear"});
    Check(Items(Cli({"chat", "inbox", "--all"}).body, "messages").empty(), "chat clear empties the inbox");
    Ok({"chat", "handler", "--max-hops", "3"});
    Check(WaitUntil(15, []() { return Cli({"chat", "handler"}).body.value("max_hops", 0) == 3; }), "chat handler stores the setting");
    Ok({"chat", "off"});
    Check(!Cli({"chat", "status"}).body.value("running", true), "chat off stops the node");
}

// --- Commands that need no core --------------------------------------------------------------

void CheckLocalCommands() {
    Shows({"version"}, "hancho-cli");
    Shows({"help"}, "taskqueue");
    Check(Cli({}).exitCode == 1, "no command: exit code 1");
    Refused({"no-such-command"}, "Unknown command");

    // Recorded before the core starts. It belongs to no direction, so CheckTasks can move it to a task.
    Ok({"taskqueue", "record-plain", "--job-id", "plain_cov", "--cmd", "cmd /c ver", "--exit-code", "0"});

    const std::wstring mcp = g_root + L"\\mcp.json";
    Ok({"mcp", "install", "--path", Utf8Path(mcp), "--dry-run"});
    Check(!Exists(mcp), "mcp install --dry-run writes nothing");
    Ok({"mcp", "install", "--path", Utf8Path(mcp)});
    Check(Contains(ReadFileUtf8Wide(mcp), "\"hancho\""), "mcp install registers the server");
    Ok({"mcp", "uninstall", "--path", Utf8Path(mcp)});
    Check(!Contains(ReadFileUtf8Wide(mcp), "\"hancho\""), "mcp uninstall removes the server");
    Refused({"mcp", "install", "--client", "other", "--path", Utf8Path(mcp)}, "unknown client");

    const std::wstring agent = g_proj + L"\\.claude\\agents\\hancho-runner.md";
    Ok({"worker", "install-template", "--path", Utf8Path(g_proj)});
    Check(Exists(agent), "worker install-template writes the file");
    Refused({"worker", "install-template", "--path", Utf8Path(g_proj)}, "already exists");
    Ok({"worker", "uninstall-template", "--path", Utf8Path(g_proj)});
    Check(!Exists(agent), "worker uninstall-template removes the file");

    const std::string fixtures = std::string(PC_REPO_DIR) + "/tests/adapters/mycli";
    Shows({"adapter", "test", "mycli", "--file", fixtures + "/adapter.json", "--dir", fixtures}, "ALL PASS");
    Refused({"adapter", "test", "mycli", "--file", fixtures + "/none.json", "--dir", fixtures});

    // One event goes to a pipe owned by this test, as it would go to the core from a worker.
    const std::string pipeName = "hancho-cli-smoke-" + std::to_string(GetCurrentProcessId());
    HANDLE pipe = CreateNamedPipeW(Utf8ToWide("\\\\.\\pipe\\" + pipeName).c_str(),
                                   PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, nullptr);
    Check(pipe != INVALID_HANDLE_VALUE, "event: pipe created");
    if (pipe != INVALID_HANDLE_VALUE) {
        // The data stays in the pipe buffer after the client has left.
        OVERLAPPED connect = {}, read = {};
        connect.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        read.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ConnectNamedPipe(pipe, &connect);
        Ok({"event", "emit", "--kind", "progress", "--text", "COV_EVENT", "--pipe", pipeName});
        char buf[4096] = {};
        DWORD n = 0;
        if (!ReadFile(pipe, buf, sizeof(buf), nullptr, &read) && GetLastError() == ERROR_IO_PENDING &&
            WaitForSingleObject(read.hEvent, 5000) != WAIT_OBJECT_0) CancelIo(pipe);
        GetOverlappedResult(pipe, &read, &n, TRUE);
        const std::string line(buf, n);
        Check(Contains(line, "hancho.event/1") && Contains(line, "COV_EVENT"), "event emit writes the event: " + line);
        CloseHandle(connect.hEvent);
        CloseHandle(read.hEvent);
        CloseHandle(pipe);
    }
    Refused({"event", "emit"}, "--kind");
}

// Every group must answer an unknown subcommand with an error, not do something else.
void CheckUnknownSubcommands() {
    for (const char* group : {"taskqueue", "triage", "task", "direction", "term", "bt", "routine", "llm", "power",
                              "chat", "usage", "core", "export", "hosts", "translate", "dashboard", "mcp",
                              "event", "adapter"}) {
        Args args = {group, "nonsense"};
        if (std::string(group) == "llm") args.insert(args.end(), {"--list", "agent"});
        Refused(args);
    }
    Refused({"permit", "nonsense", "some-id"}, "unknown permit command");
    Refused({"worker", "nonsense", "1"}, "Unknown worker command");
}

void CheckHelp() {
    for (const char* command : {"kill-all", "clear", "start", "run", "status", "list", "logs", "send", "wait", "kill", "top", "dashboard", "mcp",
                                "export", "taskqueue", "triage", "task", "direction", "term", "bt", "routine", "adapter",
                                "event", "worker", "llm", "permit", "power", "chat", "memory", "usage", "core", "hosts",
                                "translate", "workspace", "web", "reset", "quit"}) {
        const CliResult r = Cli({command, "--help"}, false);
        Check(r.exitCode == 0 && r.output.size() > 40, std::string(command) + " --help: exit=" +
                                                           std::to_string(r.exitCode) + " " + r.output.substr(0, 200));
    }
}

void CheckCoreCommands() {
    const json status = Shows({"core", "status"}, "running");
    Check(status.value("headless", false) && Text(status, "status") == "running", "core status: " + status.dump());
    const json gui = Ok({"dashboard", "status"});
    Check(gui.value("headless", false), "dashboard status: " + gui.dump());
    Check(Cli({"top", "--once"}, false).exitCode == 0, "top --once shows one frame");
    Ok({"top", "--once"});
    Check(Contains(Text(Ok({"web"}), "url"), "http://127.0.0.1:"), "web --json returns the address");
    Ok({"workspace", "list"});
    Ok({"workspace", "prune", "--older-than", "24h"});

    Shows({"power", "status"});
    // Never without --dry-run: it would suspend or shut down this PC.
    Check(Ok({"power", "suspend", "--dry-run"}).value("dry_run", false), "power suspend --dry-run");
    Check(Ok({"power", "shutdown", "--dry-run"}).value("dry_run", false), "power shutdown --dry-run");
    Ok({"power", "cancel"});

    Refused({"reset"}, "running");
    const DWORD before = CorePid();
    Ok({"core", "restart", "--timeout", "60"});
    const DWORD after = CorePid();
    Check(before != 0 && after != 0 && after != before, "core restart starts a new core");
}

void CheckCatalogCoverage() {
    const CliResult listed = Cli({"--list"});
    std::vector<std::string> wanted;
    const json commands = Items(listed.body, "commands");
    Check(commands.size() > 20, "--list --json returns the command catalog");
    for (const auto& command : commands) {
        const std::string name = Text(command, "name");
        const json subcommands = Items(command, "subcommands");
        if (subcommands.empty()) wanted.push_back(name);
        for (const auto& sub : subcommands) {
            wanted.push_back(name + " " + (sub.is_string() ? sub.get<std::string>() : Text(sub, "name")));
        }
    }
    for (const char* name : kMustBeListed) {
        Check(std::find(wanted.begin(), wanted.end(), name) != wanted.end(), std::string("--list --json names `") + name + "`");
    }
    size_t covered = 0;
    for (const auto& name : wanted) {
        const bool ok = g_covered.count(name) != 0;
        covered += ok ? 1 : 0;
        Check(ok, "coverage: `hancho-cli " + name + "` never succeeded in this test");
    }
    std::printf("Commands covered: %zu of %zu\n", covered, wanted.size());
}

// A supervisor or a Hancho job may have started this test. Its settings must not reach the CLI.
void ClearHanchoEnvironment() {
    std::vector<std::wstring> names;
    LPWCH block = GetEnvironmentStringsW();
    for (const wchar_t* p = block; p && *p; p += wcslen(p) + 1) {
        const std::wstring entry = p;
        if (entry.rfind(L"HANCHO_", 0) == 0 || entry.rfind(L"PC_", 0) == 0) names.push_back(entry.substr(0, entry.find(L'=')));
    }
    if (block) FreeEnvironmentStringsW(block);
    for (const auto& name : names) SetEnvironmentVariableW(name.c_str(), nullptr);
}

}  // namespace

int main() {
    ClearHanchoEnvironment();
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    g_root = std::filesystem::path(temp).wstring() + L"hancho_cli_" + std::to_wstring(GetCurrentProcessId());
    g_data = g_root + L"\\data";
    g_proj = g_root + L"\\proj";
    std::error_code ec;
    std::filesystem::create_directories(g_proj, ec);
    UseDataDirectory(g_data);
    WriteSettings(kChatPort);

    const auto section = [](const char* name, const std::function<void()>& run) {
        const ULONGLONG started = GetTickCount64();
        const int failures = g_failures;
        run();
        std::printf("%-12s %s (%llu s)\n", name, g_failures == failures ? "ok" : "FAILED", (GetTickCount64() - started) / 1000);
        std::fflush(stdout);
    };
    section("local", CheckLocalCommands);
    if (StartCore()) {
        std::string automatic;
        section("help", CheckHelp);
        section("unknown", CheckUnknownSubcommands);
        section("process", CheckProcesses);
        section("taskqueue", CheckTaskQueue);
        section("task", CheckTasks);
        section("direction", CheckDirections);
        section("bt", CheckTrees);
        section("routine", CheckRoutines);
        section("triage", [&]() { automatic = CheckTriage(); });
        section("settings", CheckModelsAndPermits);
        section("memory", CheckMemoryAndUsage);
        section("chat", CheckChat);
        section("core", CheckCoreCommands);
        section("restart", [&]() {
            QuitCore();
            Check(MakeDecisionAutomatic(automatic), "triage: the stored decision was found");
            Check(StartCore() != 0, "the core starts again");
            Check(JobState("plain_live") == "succeeded", "record-plain survives a restart of the core");
            Ok({"triage", "ack", automatic});
            CheckPurge();
            QuitCore();
            const json plan = Ok({"reset"});
            Check(!plan.value("executed", true) && !Items(plan, "targets").empty(), "reset without --yes only lists: " + plan.dump().substr(0, 300));
            Ok({"reset", "--yes"});
            Check(!Exists(g_data + L"\\tasks") || std::filesystem::is_empty(g_data + L"\\tasks", ec), "reset --yes deletes the data");
        });
        section("coverage", CheckCatalogCoverage);
    } else {
        Check(false, "headless core starts");
    }

    if (g_failures == 0) {
        std::filesystem::remove_all(g_root, ec);
    } else {
        std::fprintf(stderr, "Kept for diagnosis: %s\n", Utf8Path(g_root).c_str());
    }
    std::printf("%s (%d passed, %d failures)\n", g_failures ? "FAILED" : "ALL PASSED", g_passes, g_failures);
    return g_failures ? 1 : 0;
}
