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
#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <functional>
#include <sstream>
#include <string>
#include <utility>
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

void CheckTaskChain() {
    const std::string pass = "cmd.exe /c echo BUILD_OK";
    const std::string first = CreateTask("First", pass);
    const std::string next = CreateTask("Next", pass, {"--after", first});
    const std::string planned = CreateTask("Planned", pass, {"--after-planned", first});
    const std::string broken = CreateTask("Broken", "cmd.exe /c exit 1");
    const std::string held = CreateTask("Held", pass, {"--after", broken});
    Refused({"task", "update", first, "--after", next}, "task: a loop of prerequisites is refused");
    Check(CardState(next) == "planned", "task: a chained card waits for the task before it");

    Ok({"direction", "run", "c1", "--task", first}, "task: run the first card");
    Ok({"direction", "run", "c1", "--task", broken}, "task: run the card that fails");
    WaitUntil(90, [&]() {
        return TaskState(next) == "succeeded" && CardState(broken) == "waitForLLM(SV)";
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
}

// Every element of a behavior tree, alone and combined. The same trees run twice: once with plain
// commands (`exec`) as steps and once with whole tasks (`task`). Every step writes down when it
// starts and ends, so the checks see what really ran, not only how the tree ended.
//
// The name of a step decides what it does: "bad*" fails, "slow*" takes 25 s, "flaky*" fails the
// first time only, "meet1"/"meet2" succeed only while both run at the same time.
struct TreeCase {
    std::string id;
    std::string expected;             // end state of the tree
    std::vector<std::string> ran;     // steps that ran, in order
    std::vector<std::string> unused;  // steps that must never start
    bool ordered = true;              // false: steps may overlap, only the set is compared
    std::vector<std::pair<std::string, std::string>> tasks;  // step -> task id
};

bool StartsWith(const std::string& text, const char* prefix) { return text.rfind(prefix, 0) == 0; }

std::string TreeState(const std::string& id) {
    return Cli({"bt", "get", "--id", id}).body.value("state", std::string());
}

std::string TreeLog(const std::string& id) {
    return ReadFileUtf8Wide(g_proj + L"\\" + Utf8ToWide(id) + L".txt");
}

size_t CountOf(const std::string& text, const std::string& word) {
    size_t count = 0;
    for (size_t at = text.find(word); at != std::string::npos; at = text.find(word, at + word.size())) ++count;
    return count;
}

void WriteStepScript() {
    // Steps of one tree may write at the same time, so a refused write is tried again.
    WriteFileAtomicWide(g_proj + L"\\step.bat",
        "@echo off\r\nset L=%~1\r\nset F=%2\r\nset R=0\r\n"
        "if \"%L:~0,3%\"==\"bad\" set R=1\r\n"
        "if \"%L:~0,5%\"==\"flaky\" (findstr /c:\"%L% end\" %F% >nul 2>nul || set R=1)\r\n"
        ":start\r\n(>>%F% echo %L% start) 2>nul || goto start\r\n"
        "if \"%L:~0,4%\"==\"meet\" goto meet\r\n"
        "if \"%L:~0,4%\"==\"slow\" ping -n 26 127.0.0.1 >nul\r\n"
        "ping -n 2 127.0.0.1 >nul\r\n"
        ":end\r\n(>>%F% echo %L% end) 2>nul || goto end\r\nexit /b %R%\r\n"
        ":meet\r\nset N=0\r\n"
        ":again\r\nfindstr /c:\"meet1 start\" %F% >nul 2>nul && findstr /c:\"meet2 start\" %F% >nul 2>nul && goto end\r\n"
        "set /a N+=1\r\nif %N% geq 60 (set R=1& goto end)\r\nping -n 2 127.0.0.1 >nul\r\ngoto again\r\n");
}

void CheckTrees(const bool whole) {
    const std::string kind = whole ? "task-" : "exec-";
    const std::string failClass = whole ? "task_failed" : "exit_nonzero";
    std::vector<TreeCase> trees;
    TreeCase* current = nullptr;

    const auto step = [&](const std::string& label) {
        const std::string command = "cmd.exe /c step.bat " + label + " " + current->id + ".txt";
        if (!whole) {
            return json{{"type", "exec"}, {"id", label}, {"summary", label}, {"command", command}, {"timeoutSec", 120}};
        }
        const std::string task = CreateTask(current->id + " " + label, command);
        current->tasks.emplace_back(label, task);
        return json{{"type", "task"}, {"id", label}, {"taskId", task}};
    };
    // What a step is made of: the command or the task id. For trees that fill it in later.
    const auto target = [&](const std::string& label) {
        return step(label).value(whole ? "taskId" : "command", std::string());
    };
    const auto stepFrom = [&](const std::string& id, const std::string& value) {
        json node = {{"type", whole ? "task" : "exec"}, {"id", id}, {whole ? "taskId" : "command", value}};
        if (!whole) node.update({{"summary", id}, {"timeoutSec", 120}});
        return node;
    };
    const auto start = [&](const std::string& name, const char* expected, std::vector<std::string> ran,
                           std::vector<std::string> unused, const std::function<json()>& build, bool ordered = true) {
        TreeCase tree{kind + name, expected, std::move(ran), std::move(unused), ordered, {}};
        current = &tree;
        const json root = build();
        const std::string file = WriteJson(L"tree.json", {{"id", tree.id}, {"summary", "Headless tree"},
            {"cwd", WideToUtf8(g_proj)}, {"triage", false}, {"root", root}});
        Ok({"bt", "start", "--file", file}, "tree: start " + tree.id);
        trees.push_back(std::move(tree));
    };
    const auto group = [](const char* type, const char* id, json children, json more = json::object()) {
        json node = {{"type", type}, {"id", id}, {"children", std::move(children)}};
        node.update(more);
        return node;
    };
    const auto wrap = [](const char* type, const char* id, json child, json more = json::object()) {
        json node = {{"type", type}, {"id", id}, {"child", std::move(child)}};
        node.update(more);
        return node;
    };
    const auto handler = [](const std::string& cls, json then, json more = json::object()) {
        json h = {{"class", cls}, {"do", std::move(then)}};
        h.update(more);
        return h;
    };
    const json exists = {{"type", "fileExists"}, {"path", "step.bat"}};
    const json absent = {{"type", "fileExists"}, {"path", "no_such_file"}};

    // --- sequence and selector (fallback) ---
    start("seq-pass", "succeeded", {"a", "b", "c"}, {}, [&]() {
        return group("sequence", "root", json::array({step("a"), step("b"), step("c")}));
    });
    start("seq-fail", "failed", {"a", "bad"}, {"never"}, [&]() {
        return group("sequence", "root", json::array({step("a"), step("bad"), step("never")}));
    });
    start("sel-first", "succeeded", {"a"}, {"never"}, [&]() {
        return group("selector", "root", json::array({step("a"), step("never")}));
    });
    start("sel-next", "succeeded", {"bad", "b"}, {"never"}, [&]() {
        return group("selector", "root", json::array({step("bad"), step("b"), step("never")}));
    });
    start("sel-none", "failed", {"bad1", "bad2"}, {}, [&]() {
        return group("fallback", "root", json::array({step("bad1"), step("bad2")}));
    });
    start("sel-in-seq", "succeeded", {"a", "bad", "b", "c"}, {}, [&]() {
        return group("sequence", "root", json::array({
            step("a"), group("selector", "choose", json::array({step("bad"), step("b")})), step("c")}));
    });
    start("seq-in-sel", "succeeded", {"a", "bad", "rescue"}, {"never"}, [&]() {
        return group("selector", "root", json::array({
            group("sequence", "try", json::array({step("a"), step("bad"), step("never")})), step("rescue")}));
    });

    // --- parallel. "slow" is cut off by the end of the node; see the end of this function. ---
    start("par-all", "succeeded", {"meet1", "meet2"}, {}, [&]() {
        return group("parallel", "root", json::array({step("meet1"), step("meet2")}));
    }, false);
    start("par-fail", "failed", {"bad", "slow"}, {}, [&]() {
        return group("parallel", "root", json::array({step("slow"), step("bad")}));
    }, false);
    start("par-any", "succeeded", {"a", "slow"}, {}, [&]() {
        return group("parallel", "root", json::array({step("slow"), step("a")}), {{"success", "any"}});
    }, false);
    start("par-count", "succeeded", {"a", "b", "slow"}, {}, [&]() {
        return group("parallel", "root", json::array({step("slow"), step("a"), step("b")}), {{"success", 2}});
    }, false);

    // --- if ---
    start("if-then", "succeeded", {"a"}, {"never"}, [&]() {
        return json{{"type", "if"}, {"id", "root"}, {"cond", exists}, {"then", step("a")}, {"else", step("never")}};
    });
    start("if-else", "succeeded", {"a"}, {"never"}, [&]() {
        return json{{"type", "if"}, {"id", "root"}, {"cond", absent}, {"then", step("never")}, {"else", step("a")}};
    });
    start("if-no-else", "succeeded", {}, {"never"}, [&]() {
        return json{{"type", "if"}, {"id", "root"}, {"cond", absent}, {"then", step("never")}};
    });
    start("if-branch-fails", "failed", {"bad"}, {"never"}, [&]() {
        return json{{"type", "if"}, {"id", "root"}, {"cond", exists}, {"then", step("bad")}, {"else", step("never")}};
    });
    start("if-step-as-cond", "succeeded", {"bad", "b"}, {"never"}, [&]() {
        return json{{"type", "if"}, {"id", "root"}, {"cond", step("bad")}, {"then", step("never")}, {"else", step("b")}};
    });

    // --- catch ---
    start("catch-pass", "succeeded", {"a"}, {"never"}, [&]() {
        return wrap("catch", "root", step("a"), {{"handlers", json::array({handler("*", step("never"))})}});
    });
    start("catch-match", "succeeded", {"bad", "rescue"}, {"never1", "never2"}, [&]() {
        return wrap("catch", "root", step("bad"), {{"otherwise", step("never1")}, {"handlers", json::array({
            handler("startup_hang", step("never2")), handler(failClass, step("rescue"))})}});
    });
    start("catch-otherwise", "succeeded", {"bad", "rescue"}, {"never"}, [&]() {
        return wrap("catch", "root", step("bad"), {{"otherwise", step("rescue")}, {"handlers", json::array({
            handler("startup_hang", step("never"))})}});
    });
    start("catch-unhandled", "failed", {"bad"}, {"never"}, [&]() {
        return wrap("catch", "root", step("bad"), {{"handlers", json::array({
            handler("startup_hang", step("never"))})}});
    });

    // --- retry and repeat. A task that has ended is not run again: its result is used. ---
    const auto again = [&](const std::string& label, size_t times) {
        return std::vector<std::string>(whole ? 1 : times, label);
    };
    start("retry-pass", "succeeded", {"a"}, {}, [&]() { return wrap("retry", "root", step("a"), {{"max", 3}}); });
    start("retry-fail", "failed", again("bad", 2), {}, [&]() {
        return wrap("retry", "root", step("bad"), {{"max", 2}, {"delaySec", 1}});
    });
    start("repeat-count", "succeeded", again("a", 3), {}, [&]() {
        return wrap("repeat", "root", step("a"), {{"max", 3}});
    });
    start("repeat-fail", "failed", {"bad"}, {}, [&]() { return wrap("repeat", "root", step("bad"), {{"max", 3}}); });
    start("repeat-until", "succeeded", {"a"}, {}, [&]() {
        return wrap("repeat", "root", step("a"), {{"max", 3}, {"until", exists}});
    });
    start("repeat-until-never", "failed", again("a", 2), {}, [&]() {
        return wrap("repeat", "root", step("a"), {{"max", 2}, {"until", absent}});
    });

    // --- invert, forceSuccess, forceFailure, timeout ---
    start("invert-fail", "succeeded", {"bad"}, {}, [&]() { return wrap("invert", "root", step("bad")); });
    start("invert-pass", "failed", {"a"}, {}, [&]() { return wrap("invert", "root", step("a")); });
    start("force-success", "succeeded", {"bad"}, {}, [&]() { return wrap("forceSuccess", "root", step("bad")); });
    start("force-failure", "failed", {"a"}, {}, [&]() { return wrap("forceFailure", "root", step("a")); });
    start("timeout-pass", "succeeded", {"a"}, {}, [&]() { return wrap("timeout", "root", step("a"), {{"sec", 120}}); });
    start("timeout-hit", "failed", {"slow"}, {}, [&]() {
        return wrap("timeout", "root", step("slow"), {{"sec", 8}});
    }, false);

    // --- foreach ---
    const auto each = [&](std::vector<std::string> labels, json more) {
        json items = json::array();
        for (const std::string& label : labels) items.push_back({{"to", target(label)}});
        json node = {{"type", "foreach"}, {"id", "root"}, {"items", items}, {"itemVar", "it"},
                     {"body", stepFrom("each", "${it.to}")}};
        node.update(more);
        return node;
    };
    start("each-pass", "succeeded", {"a", "b", "c"}, {}, [&]() { return each({"a", "b", "c"}, json::object()); });
    start("each-fail-fast", "failed", {"a", "bad"}, {"never"}, [&]() {
        return each({"a", "bad", "never"}, {{"onItemFailure", "failFast"}});
    });
    start("each-continue", "failed", {"a", "bad", "b"}, {}, [&]() {
        return each({"a", "bad", "b"}, {{"onItemFailure", "continue"}});
    });
    start("each-partial", "succeeded", {"a", "bad", "b"}, {}, [&]() {
        return each({"a", "bad", "b"}, {{"onItemFailure", "allowPartial"}, {"minSuccessRatio", 0.5}});
    });
    start("each-together", "succeeded", {"meet1", "meet2"}, {}, [&]() {
        return each({"meet1", "meet2"}, {{"concurrency", 2}});
    }, false);
    start("each-empty", "succeeded", {}, {}, [&]() { return each({}, json::object()); });
    start("each-file", "succeeded", {"a", "b"}, {}, [&]() {
        // The file name carries what changes: the label of the command, or the task id.
        for (const char* label : {"a", "b"}) {
            const std::string stem = whole ? target(label) : std::string(label);
            WriteFileAtomicWide(g_proj + L"\\" + Utf8ToWide(stem) + L"." + (whole ? L"taskitem" : L"execitem"), "x");
        }
        const std::string value = whole ? "${f.stem}" : "cmd.exe /c step.bat ${f.stem} " + current->id + ".txt";
        return json{{"type", "foreach"}, {"id", "root"}, {"glob", whole ? "*.taskitem" : "*.execitem"}, {"as", "f"},
                    {"mode", "sequence"}, {"do", stepFrom("each-${f.stem}", value)}};
    }, false);

    // --- wait, set, succeed, fail ---
    start("wait-then-step", "succeeded", {"a"}, {}, [&]() {
        return group("sequence", "root", json::array({{{"type", "wait"}, {"id", "w"}, {"sec", 2}}, step("a")}));
    });
    start("wait-is-real", "succeeded", {"a"}, {}, [&]() {  // a 60 s wait does not end within 3 s
        return group("selector", "root", json::array({
            wrap("timeout", "limit", {{"type", "wait"}, {"id", "w"}, {"sec", 60}}, {{"sec", 3}}), step("a")}));
    });
    start("set-then-use", "succeeded", {"a"}, {}, [&]() {
        // A value is quoted when it goes into a command, so it can be one argument but not a whole command.
        const std::string value = whole ? target("a") : std::string("a");
        const std::string use = whole ? "${chosen}" : "cmd.exe /c step.bat ${chosen} " + current->id + ".txt";
        return group("sequence", "root", json::array({
            {{"type", "set"}, {"id", "s"}, {"var", "chosen"}, {"value", value}}, stepFrom("use", use)}));
    });
    start("succeed-then-step", "succeeded", {"a"}, {}, [&]() {
        return group("sequence", "root", json::array({{{"type", "succeed"}, {"id", "s"}}, step("a")}));
    });
    start("step-then-fail", "failed", {"a"}, {"never"}, [&]() {
        return group("sequence", "root", json::array({step("a"), {{"type", "fail"}, {"id", "f"}}, step("never")}));
    });

    // --- conditions. All true ones lead to the last step; so do all false ones in a selector. ---
    WriteFileAtomicWide(g_proj + L"\\value.json", "{\"n\":{\"v\":7}}");
    const auto conditions = [&](bool truth, const std::string& log) {
        json list = json::array({
            {{"type", "fileExists"}, {"path", truth ? log : std::string("no_such_file")}},
            {{"type", "fileNewer"}, {"path", truth ? log : std::string("step.bat")}, {"than", truth ? std::string("step.bat") : log}},
            {{"type", "jsonValue"}, {"file", "value.json"}, {"path", "n.v"}, {"eq", truth ? 7 : 8}},
            {{"type", "exitCode"}, {"node", "say"}, {"eq", truth ? 0 : 5}},
            {{"type", "outputMatches"}, {"node", "say"}, {"regex", truth ? "HELLO" : "NOT_THERE"}},
            {{"type", "var"}, {"name", "mark"}, {"eq", truth ? "yes" : "no"}},
            {{"type", "nodeState"}, {"node", "a"}, {"eq", truth ? "succeeded" : "failed"}},
            {{"type", "failure"}, {"node", truth ? "bad" : "a"}, {"class", failClass}}});
        if (whole) list.push_back({{"type", "var"}, {"name", "a.state"}, {"eq", truth ? "succeeded" : "failed"}});
        return list;
    };
    for (const bool truth : {true, false}) {
        start(truth ? "conditions-true" : "conditions-false", "succeeded", {"a", "bad", "b"}, {}, [&]() {
            json children = json::array({
                step("a"), wrap("forceSuccess", "ignore", step("bad")),
                {{"type", "set"}, {"id", "s"}, {"var", "mark"}, {"value", "yes"}},
                {{"type", "exec"}, {"id", "say"}, {"summary", "say"}, {"command", "cmd.exe /c echo HELLO"}, {"timeoutSec", 60}}});
            json list = conditions(truth, current->id + ".txt");
            list.push_back(step("b"));
            children.push_back(group(truth ? "sequence" : "selector", "conditions", list));
            return group("sequence", "root", children);
        });
    }

    // --- agent and probe, with the two stand-ins for an LLM command ---
    const auto agent = [](const char* engine) {
        return json{{"type", "agent"}, {"id", "llm"}, {"summary", "llm"}, {"prompt", "Do it"}, {"engine", engine},
                    {"model", "test-m1"}, {"timeoutSec", 60}};
    };
    const auto probe = [](const char* engine) {
        return json{{"type", "probe"}, {"id", "p"}, {"engine", engine}, {"model", "test-m1"}, {"timeoutSec", 30}};
    };
    start("agent-pass", "succeeded", {"a"}, {}, [&]() {
        return group("sequence", "root", json::array({agent("test-worker"), step("a")}));
    });
    start("agent-fail", "succeeded", {"a"}, {}, [&]() {
        return group("selector", "root", json::array({agent("broken-agent"), step("a")}));
    });
    start("probe-pass", "succeeded", {"a"}, {}, [&]() {
        return group("sequence", "root", json::array({probe("test-worker"), step("a")}));
    });
    start("probe-fail", "succeeded", {"a"}, {}, [&]() {
        return group("selector", "root", json::array({probe("broken-probe"), step("a")}));
    });

    // --- escalate: nothing after it starts before the answer ---
    const auto ask = [&]() {
        return json{{"type", "escalate"}, {"id", "ask"}, {"question", "Go on?"}, {"expect", json::array({"go", "stop"})},
                    {"fallback", {{"afterSec", 600}, {"engine", "test-worker"}, {"model", "test-m1"}}}};
    };
    start("ask-go", "succeeded", {"a", "b"}, {}, [&]() {
        return group("sequence", "root", json::array({step("a"), ask(), step("b")}));
    });
    start("ask-stop", "failed", {"a"}, {"never"}, [&]() {
        return group("sequence", "root", json::array({step("a"), ask(), step("never")}));
    });

    // --- elements inside each other ---
    start("mix-retry-seq", "succeeded",
          whole ? std::vector<std::string>{"a", "flaky", "flaky"} : std::vector<std::string>{"a", "flaky", "a", "flaky"},
          {}, [&]() {
        // The task that already succeeded is kept; the command after it is tried again.
        const json flaky = {{"type", "exec"}, {"id", "flaky"}, {"summary", "flaky"}, {"timeoutSec", 60},
                            {"command", "cmd.exe /c step.bat flaky " + current->id + ".txt"}};
        return wrap("retry", "root", group("sequence", "both", json::array({step("a"), flaky})), {{"max", 3}});
    });
    start("mix-catch-timeout", "succeeded", {"slow", "rescue"}, {"never"}, [&]() {
        return wrap("catch", "root", wrap("timeout", "limit", step("slow"), {{"sec", 8}}),
                    {{"otherwise", step("never")}, {"handlers", json::array({handler("timed_out", step("rescue"))})}});
    }, false);
    start("mix-catch-retry", "succeeded",
          whole ? std::vector<std::string>{"bad", "rescue", "b"} : std::vector<std::string>{"bad", "bad", "rescue", "b"},
          {}, [&]() {
        return group("sequence", "root", json::array({
            wrap("catch", "guard", wrap("retry", "twice", step("bad"), {{"max", 2}}),
                 {{"handlers", json::array({handler("*", step("rescue"))})}}), step("b")}));
    });
    start("mix-parallel-branches", "succeeded", {"bad", "b", "c", "d", "e"}, {"never"}, [&]() {
        return group("sequence", "root", json::array({
            group("parallel", "both", json::array({
                group("selector", "choose", json::array({step("bad"), step("b")})),
                wrap("timeout", "limit", group("sequence", "line", json::array({step("c"), step("d")})), {{"sec", 120}})})),
            {{"type", "if"}, {"id", "check"}, {"cond", {{"type", "nodeState"}, {"node", "bad"}, {"eq", "failed"}}},
             {"then", step("e")}, {"else", step("never")}}}));
    }, false);
    start("mix-force-in-selector", "succeeded", {"a", "bad", "b"}, {}, [&]() {
        return group("sequence", "root", json::array({
            group("selector", "choose", json::array({wrap("forceFailure", "no", step("a")),
                                                     wrap("invert", "yes", step("bad"))})),
            wrap("repeat", "once", step("b"), {{"max", 1}})}));
    });
    start("mix-each-guarded", "succeeded", {"a", "bad", "rescue"}, {}, [&]() {
        json loop = each({"a", "bad"}, {{"onItemFailure", "failFast"}});
        loop["id"] = "loop";
        return group("selector", "root", json::array({loop, step("rescue")}));
    });
    if (whole) {
        const json missing = {{"type", "task"}, {"id", "x"}, {"taskId", "task_no_such"}};
        start("sel-missing", "succeeded", {"a"}, {}, [&]() {
            return group("selector", "root", json::array({missing, step("a")}));
        });
        start("seq-missing", "failed", {}, {"never"}, [&]() {
            return group("sequence", "root", json::array({missing, step("never")}));
        });
        start("catch-missing", "succeeded", {"a"}, {}, [&]() {
            return wrap("catch", "root", missing, {{"handlers", json::array({handler("task_error", step("a"))})}});
        });
    } else {
        // Refused before anything starts.
        for (const char* type : {"subtree", "no_such_type"}) {
            const std::string file = WriteJson(L"tree.json", {{"id", std::string("refused-") + type},
                {"cwd", WideToUtf8(g_proj)}, {"root", {{"type", type}, {"id", "root"}}}});
            Refused({"bt", "start", "--file", file}, std::string("tree: element ") + type + " is refused");
        }
        start("catch-then-retry", "succeeded", {"flaky", "fix", "flaky"}, {}, [&]() {
            return wrap("catch", "root", step("flaky"), {{"handlers", json::array({
                handler("exit_nonzero", step("fix"), {{"thenRetry", true}, {"maxRetries", 1}})})}});
        });
        start("retry-flaky", "succeeded", {"flaky", "flaky"}, {}, [&]() {
            return wrap("retry", "root", step("flaky"), {{"max", 3}});
        });
    }

    // Answer the questions once both trees wait.
    for (const char* name : {"ask-go", "ask-stop"}) {
        const std::string id = kind + name;
        WaitUntil(120, [&]() { return StartsWith(TreeState(id), "wait"); });
        Check(CountOf(TreeLog(id), "start") == 1, "tree " + id + ": nothing starts before the answer: " + TreeLog(id));
        Ok({"bt", "resume", "--id", id, "--node", "ask", "--answer", name[4] == 'g' ? "go" : "stop",
            "--rationale", "test"}, "tree " + id + ": answer");
    }

    const auto ended = [&](const TreeCase& tree) {
        const std::string now = TreeState(tree.id);
        return now == "succeeded" || now == "failed";
    };
    WaitUntil(240, [&]() { return std::all_of(trees.begin(), trees.end(), ended); });
    // Tasks go on after their tree is done, so wait for the slow ones too.
    WaitUntil(whole ? 90 : 0, [&]() {
        for (const TreeCase& tree : trees) {
            for (const auto& [label, task] : tree.tasks) {
                if (label == "slow" && CardState(task) != "succeeded") return false;
            }
        }
        return true;
    });
    Sleep(3000);  // long enough for a wrong start to show

    for (const TreeCase& tree : trees) {
        const CliResult got = Cli({"bt", "get", "--id", tree.id});
        const std::string now = got.body.value("state", std::string());
        Check(now == tree.expected, "tree " + tree.id + ": ends as " + tree.expected + ": " + now + " " +
                                        (now == tree.expected ? std::string() : got.output.substr(0, 3000)));

        // Each start must be followed by its own end. A failing card runs its build again, so
        // repeated runs of a failing task count once.
        std::vector<std::string> ran, expected = tree.ran;
        bool alone = true;
        std::string open, line;
        const std::string log = TreeLog(tree.id);
        std::istringstream lines(log);
        while (std::getline(lines, line)) {
            std::istringstream words(line);
            std::string label, what;
            words >> label >> what;
            if (what == "start") {
                alone = alone && open.empty();
                open = label;
                const bool repeated = whole && StartsWith(label, "bad") &&
                                      std::find(ran.begin(), ran.end(), label) != ran.end();
                if (!repeated) ran.push_back(label);
            } else {
                alone = alone && open == label;
                open.clear();
            }
        }
        if (!tree.ordered) {
            std::sort(ran.begin(), ran.end());
            std::sort(expected.begin(), expected.end());
        }
        Check(ran == expected && (!tree.ordered || (alone && open.empty())),
              "tree " + tree.id + ": the right steps run: " + json(log).dump());
        // A command is stopped with its node; the cards of a task go on.
        if (std::find(ran.begin(), ran.end(), "slow") != ran.end()) {
            Check((CountOf(log, "slow end") == 1) == whole,
                  "tree " + tree.id + (whole ? ": the task goes on: " : ": the command is stopped: ") + json(log).dump());
        }
        for (const auto& [label, task] : tree.tasks) {
            const bool unused = std::find(tree.unused.begin(), tree.unused.end(), label) != tree.unused.end();
            const std::string card = CardState(task);
            const char* want = unused ? "planned" : StartsWith(label, "bad") ? "failed" : "succeeded";
            Check(card == want, "tree " + tree.id + ": card of " + label + " is " + want + ": " + card);
        }
    }
    const std::string failure = Cli({"bt", "get", "--id", kind + "seq-fail"}).output;
    Check(failure.find(failClass) != std::string::npos,
          "tree: a failed step has the class " + failClass + ": " + failure.substr(0, 400));
    if (whole) {
        Check(CountOf(TreeLog("task-retry-fail"), "start") == CountOf(TreeLog("task-invert-fail"), "start"),
              "tree: retry does not run a failed task again: " + json(TreeLog("task-retry-fail")).dump());
    }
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

// Without an argument everything runs. "features", "exec" or "task" runs one part, each with its own
// core and data directory, so the parts can run at the same time.
int main(int argc, char** argv) {
    const std::string part = argc > 1 ? argv[1] : "";
    if (argc > 2 || (!part.empty() && part != "features" && part != "exec" && part != "task")) {
        std::fprintf(stderr, "Usage: headless_features_smoke [features|exec|task]\n");
        return 2;
    }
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
    const std::wstring broken = g_data + L"\\broken_worker.bat";
    WriteFileAtomicWide(broken, "@echo off\r\necho Worker broke\r\nexit /b 1\r\n");
    const auto engine = [](const std::wstring& script) {
        return json{{"command", platform::QuoteCommandArg(WideToUtf8(script)) + " --model {model} --prompt {prompt}"},
                    {"models", json::array({"test-m1"})}, {"defaultModel", "test-m1"}};
    };
    WriteFileAtomicWide(g_data + L"\\engines.json", json{{"default", "test-worker"}, {"engines", {
        {"test-worker", engine(worker)}, {"broken-agent", engine(broken)}, {"broken-probe", engine(broken)}}}}.dump(2));

    DWORD pid = StartCore();
    if (pid) {
        const bool features = part.empty() || part == "features";
        if (features) {
            PrepareRoutines();
            CheckDependencyConditions();
            CheckResourceLinks(false);
            CheckTaskChain();
        }
        WriteStepScript();
        if (part.empty() || part == "exec") CheckTrees(false);
        if (part.empty() || part == "task") CheckTrees(true);
        if (features) {
            StopCore(pid);
            ShiftSchedules();
            WriteConfig(true);
            pid = StartCore();
            CheckScheduledRuns();
            CheckResourceLinks(true);
        }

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
