#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "common.h"
#include "process_manager.h"
#include "ipc_server.h"
#include "taskqueue.h"
#include "bt_manager.h"
#include "translation_store.h"
#include "engine_health.h"
#ifndef HANCHO_CORE_ONLY
#include "mcp_server.h"
#include "gui_dashboard.h"
#include "gui_ipmsg.h"
#include "gui_theme.h"
#include "cli.h"
#endif
#include "ipc_client.h"
#include "power.h"
#include "platform/platform.h"
#ifdef HANCHO_DEMO_BUILD
#include "demo.h"
#endif
#include <shellapi.h>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <exception>
#include <functional>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

using namespace pc;

static void PrintUsage() {
    std::cout <<
"Hancho " PC_VERSION R"( - Native Win32 Multi-LLM Process & Task Orchestrator + Live GUI Dashboard

USAGE:
  Hancho.exe [gui] [--data-dir <path>] [--no-prompt] [--reset-config]
      Launch the Win32 Dashboard GUI as an independent IPC client.
      Connects to the running core over Named Pipe. If the core is not running,
      starts it in headless mode automatically (no confirmation prompt).
      --no-prompt fails instead of starting the core (for scripts).
      Closing the GUI leaves jobs running; reopening the GUI reconnects and
      restores all state.

  Hancho.exe --headless [--data-dir <path>]
      Run the core (process manager, task queue, behavior trees) and the Named
      Pipe server without a window or tray icon. Jobs keep running after the
      dashboard is closed; `Hancho.exe gui` attaches again later.

  Hancho.exe quit
      Quit the running core, including a headless one or one hidden in the
      system tray (its tray icon is removed).

  Hancho.exe mcp [--data-dir <path>]
      Run as a Model Context Protocol (MCP) stdio server for Claude.
      Automatically connects to (or launches) the Win32 GUI Dashboard.

  Hancho.exe chat [--data-dir <path>]   (alias: ipmsg)
      Run the Chat dialog only (IPMsg compatible protocol; no main dashboard).
      Connects to the running core, or starts the headless core first.
      One dialog per data dir; a second launch brings the existing one forward.
      Chat has no tray icon. Close (X) ends it. Open it from the Hancho tray menu.

  Hancho.exe --help
      Show this help.

  Hancho.exe --version
      Show the version.

OPTIONS (per launch):
  --reset-config            (GUI) Delete <data-dir>\config.json before opening the
                            dashboard, so window placement and column widths return
                            to their defaults. A running dashboard is closed first;
                            the core and its jobs keep running. Alias: --reset-settings.
  --webui-host <host>       WebUI bind address: 127.0.0.1 (default) or 0.0.0.0 for LAN.
  --webui-scope <scope>     loopback (default), lan, or custom. Also config.json "webui.scope".
  --webui-allowed-hosts <csv>    Extra hostnames allowed in Host/Origin (LAN scope).
  --webui-allowed-origins <csv>  Extra exact origins allowed (LAN scope).
  --webui-port <port>       WebUI port (default 9138).
  --webui-disable           Do not start the browser UI.
  --data-dir <path>   Store logs, state, task queues and config in <path>.
                      Use a project-local directory to git-manage them. Each
                      data dir gets its own dashboard instance (separate pipe).
                      Equivalent environment variable: HANCHO_LOG_DIR.
                      Consistency: pass the same --data-dir on every call, or embed
                      it once with `hancho-cli.exe mcp install --data-dir <path>`.
                      Without --data-dir/env, .hancho in the current folder is used, then a
                      running core's data dir is adopted. `hancho-cli dashboard`
                      asks that core to show its own dashboard.
                       Different data dirs are isolated dashboard instances.


WORKING MODEL (LLM orchestration):
  Hancho is the execution layer for a supervising LLM.

    Supervisor LLM (Claude Code, opencode, ...)
      |  start_process   -> one long-running worker command
      |  taskqueue_add   -> ordered/dependent worker jobs
      |  bt_start        -> a behavior tree: steps, branches, retries, checks
      v
    Hancho
      |  owns processes, timeouts, logs, retries, state
      v
    Worker LLM / build command
      -> one job command; writes artifacts and logs

  IMPORTANT: start_process / `hancho-cli start` only manages a process. It is
  NOT a task: no job id, task history, success checks, retries or per-model
  usage. Register work with taskqueue_add (ordered/dependent jobs), run
  (add + wait + report) or bt_start (behavior tree) to make it a task. Only
  those jobs appear in task lists and count toward per-engine/model usage.

  Assumed structure:
    1. The supervisor plans and declares jobs. It does not run the work itself,
       does not chain commands, and does not fabricate success.
    2. Each unit of work is one job with a one-line summary, its own timeoutSec,
       and an optional success check (filesNewer / outputRegex). Steps or
       dependencies become separate jobs linked with dependsOn.
    3. Workers are ordinary processes and may themselves be LLM CLIs. Pass
       detailed instructions via instructionsFile/instructionsText; workers read
       {instructions} / PC_JOB_INSTRUCTIONS and write artifacts.
       Role clarity: when supervisor and worker share the same engine
       (Claude/Claude, opencode/opencode), roles can blur; prefer a different
       worker engine or a clearly distinct worker role/prompt.
    4. The supervisor observes with taskqueue_wait / taskqueue_list /
       taskqueue_graph and reads logs; it never polls .done files.
    5. On failure, fix the cause and call taskqueue_retry. Blocked dependents
       resume automatically.
    5b. To stop work temporarily use taskqueue_pause_job / taskqueue_pause /
       bt_pause; resume with the matching resume. A paused running local job is
       suspended and its timeout/idle clocks freeze. Pause does not fix an LLM
       wait: answer an escalate (bt_resume), retry the LLM-side failure after
       fixing the cause, or cancel it. Resuming the same stuck request does not
       make the LLM respond.
    6. Keep the supervisor context small: read artifacts, not raw transcripts.
    7. When the next step depends on results (build -> fix -> rebuild loops,
       test -> fix -> retest, "if this file says X then ..."), do not watch and
       add jobs by hand: write the whole plan as a behavior tree (BT) and submit
       it once with bt_start. Hancho runs it, adding each step as an
       ordinary job, and returns to you only when a decision is needed
       (escalate) or the tree finishes. See BEHAVIOR TREES below.

CONSOLE CLIENT / CLI SETUP:
  Use hancho-cli.exe for CLI commands (start, list, logs, send, wait, kill, kill-all, clear).
  It auto-starts the GUI dashboard and locates Hancho.exe in its folder.
  Run `hancho-cli.exe help` for human-readable usage, or `hancho-cli.exe help --json` for
  machine-readable commands and setup instructions for LLMs.

COMPLETION NOTIFICATION / BACKGROUND TASKS:
  `hancho-cli.exe start ... --wait --wait-ms 0 --json` keeps hancho-cli.exe alive until the
  managed process exits. `--wait-ms 0` means unlimited wait. Exit code is 0 on
  completion, the child exit code on failure, and 124 if the wait times out.
  For an existing process: `hancho-cli.exe wait --id <id> --wait-ms 0 --json`.
  Hancho also writes a .done JSON file on exit.

MCP SERVER SETUP:
  Register this executable in .mcp.json (Claude Code) or claude_desktop_config.json:
    {
      "mcpServers": {
        "hancho": {
          "command": "<absolute path to Hancho.exe>",
          "args": ["mcp"]
        }
      }
    }
  Auto-register (recommended for LLM agents):
    hancho-cli.exe mcp install                    (writes .mcp.json in the current directory)
    hancho-cli.exe mcp install --client opencode  (writes/updates opencode.json)

  PRECONDITIONS (LLM agents):
    - Windows 10/11 x64, same user session as the dashboard; no admin required.
    - The dashboard auto-starts on first use and owns the Named Pipe server.
    - Logs, state and task queues live under logs/ (override: HANCHO_LOG_DIR).

  MCP tools (57):
    Process (6):
      start_process, list_processes, get_process_output, send_process_input,
      wait_process, kill_process
    Worker (5):
      run_worker, wait_worker, get_worker_stream, get_worker_state, update_worker_info
    Task queue (15):
      taskqueue_add, taskqueue_list, taskqueue_get, taskqueue_retry,
      taskqueue_update, taskqueue_cancel, taskqueue_pause, taskqueue_resume,
      taskqueue_pause_job, taskqueue_resume_job, taskqueue_wait,
      taskqueue_purge, taskqueue_link, taskqueue_unlink, taskqueue_graph
    Task & Direction:
      task_create, task_update, task_show, task_list, task_note, task_close,
      task_reopen, task_purge, task_wait,
      direction_create, direction_show, direction_list, direction_update,
      direction_delete, direction_close, direction_reopen, direction_purge,
      direction_add, direction_edit, direction_remove, direction_run,
      direction_redo, direction_move, direction_import, direction_export,
      direction_translate
    UI technical terms (display-only; APIs stay canonical task/direction/card/job):
      term
    Behavior tree (11):
      bt_validate, bt_start, bt_get, bt_list, bt_wait, bt_wait_many, bt_resume,
      bt_retry, bt_update, bt_cancel, bt_pause
    Power (4):
      power_suspend, power_shutdown, power_cancel, power_status
    Chat (11):
      chat_status, chat_peers, chat_refresh, chat_send, chat_get, chat_inbox,
      chat_wait, chat_read, chat_download, chat_log, chat_handler
    Memory (7):
      memory_search, memory_get, memory_brief, memory_stats, memory_note,
      memory_retract, memory_approve
    Usage (2):
      usage_stats, usage_export

  HOW TO USE (decision guide):
    - One command, e.g. a build script, CLI worker or shell -> start_process
    - One task for a worker LLM, final result only         -> run_worker
      Harnesses do not see this as a native sub-agent; a thin custom agent that
      calls run_worker makes it one, at the cost of the wrapper's tokens.
    - Multiple steps, fixed order or dependencies         -> taskqueue_add + dependsOn
    - Steps whose next step depends on results: branches,
      fix loops, checks, worker LLM steps, your decisions -> bt_start + bt_wait
    - Never write &&, ||, a single &, PowerShell ';', newline chains or polling
      loops. ChainGuard rejects them: one job = one command with its own timeoutSec.
    - Required taskqueue job fields: id, command, summary, timeoutSec.
      Optional: cwd, env, dependsOn, idle, maxAttempts, retryDelaySec, success,
      killExclude, resources {write,read}, priority, instructionsFile / instructionsText.
    - resources: jobs whose write/read sets overlap never run together (read/read is
      fine). Paths/globs resolve against cwd; "@name" is a named lock.
    - Success is verified: exit code AND optional filesNewer / outputRegex.
      This does not prove the work is right; you decide whether to look closer.
    - dependsOn: ["id"] or [{id, on}]. on: checkPassed (default, older name success),
      checkFailed (only when the checks did not pass) or done (either way).
    - States: waiting = queued and ready; pending = dependencies not satisfied;
      blocked = a dependency failed; running; succeeded; failed; cancelled;
      closed with skipped_by = skipped, its start condition was not met.
    - Observe with taskqueue_wait / taskqueue_list / taskqueue_graph; after fixing
      the cause use taskqueue_retry (blocked dependents resume automatically).

  BEHAVIOR TREES (bt_*):
    A behavior tree is one JSON document describing the whole workflow. Leaves run
    work (job = one command, worker = one task for a worker LLM); composites decide
    what runs next (sequence, fallback, parallel, if, retry, repeat, timeout);
    conditions check results (fileExists, fileNewer, outputMatches, exitCode,
    jsonValue, var, nodeState); escalate hands a decision back to you.
    Flow:
      1. bt_validate (optional), then bt_start {bt: {...}} or {file: "plan.json"}.
      2. Loop on bt_wait {id, sinceVersion, timeoutMs}. It returns when the tree
         finishes or waits for you (state waitForLLM(SV), waitForLLM(Auto) or waitingForUser + a decision packet).
         Running several trees? Use one bt_wait_many {ids?, since: {id: version}}
         instead of one bt_wait per tree; it lists every ready tree at once.
      3. Answer with bt_resume {id, node, answer, rationale}. The packet holds the
         question, guidance, allowed answers and the logs/files/vars you asked to
         include, so you can decide even after your context was compacted.
      4. On failure read bt_get {id, compact: true}; fix the cause (bt_update for
         a non-running node's definition) and call bt_retry {id, from}.
    Rules:
      - retry / repeat need "max". Jobs need command, summary, timeoutSec; workers
        need prompt, summary, timeoutSec and optionally engine / model (claude,
        agy, opencode, codex or ones defined in <data dir>\engines.json).
      - Write "intent" (the goal) and, on escalate, "question" + "guidance" for
        your future self. ${name} expands variables; in command it is quoted as
        one argument. Do not retry BT jobs with taskqueue_retry; use bt_retry.
    Minimal example (build, and on failure let a worker fix it, up to 3 times):
      {"id": "fix-build", "summary": "Build and fix", "intent": "Release build passes",
       "cwd": "D:/repo",
       "root": {"type": "retry", "max": 3, "child": {"type": "fallback", "children": [
         {"type": "job", "id": "build", "summary": "Build", "timeoutSec": 1800,
          "command": "cmake --build build --config Release"},
         {"type": "sequence", "children": [
           {"type": "worker", "id": "fix", "engine": "claude", "summary": "Fix build",
            "timeoutSec": 3600, "prompt": "Fix the build errors in ${build.logFile}."},
           {"type": "fail"}]}]}}}
    Full format, every node type and three complete examples:
      doc\obsoleted\behavior-tree.md (English), doc\obsoleted\behavior-tree-ja.md (Japanese), in the
      Hancho installation folder. `hancho-cli.exe bt --help` lists the CLI.

  For the full machine-readable guide (agent.quick_start, decision, states):
    hancho-cli.exe help --json
)";
#ifdef HANCHO_DEMO_BUILD
    std::cout << "  --demo              Demo build only: use a fixed demo time and expand demo data.\n"
              << "  --demo-now <time>   Demo build only: local time YYYY-MM-DD HH:MM:SS to use as now.\n"
              << "  --dummy-llm <path>  Demo only: command used for dummy jobs instead of hancho-dummy.exe.\n";
#endif
}

// ---------------------------------------------------------------------------
// Core host
//
// The core (ProcessManager / TaskQueueManager / BtManager / IpcServer) owns the
// jobs. A --headless host runs it with a hidden message window and no dashboard;
// the dashboard can be attached later by any process. In the normal `gui` mode
// the dashboard runs on the main thread and the core is still independent of
// the window: closing the window hides the dashboard (tray) without stopping
// jobs, and `Hancho.exe gui` restores it.
// ---------------------------------------------------------------------------

static const wchar_t* kCoreHostClass = L"HanchoCoreHostWnd";
static const wchar_t* kDashboardClass = L"HanchoDashboardWnd";
static const UINT WM_PC_HOST_SHOW_GUI = WM_APP + 201;
static const UINT WM_PC_HOST_GUI_CLOSED = WM_APP + 202;
static const UINT WM_PC_HOST_QUIT = WM_APP + 203;

static HWND g_coreHostHwnd = nullptr;

// Window classes are process-global, so two Hancho data directories can each own
// a dashboard. Only ever treat a window from this process as ours.
static HWND FindOwnWindow(const wchar_t* cls) {
    HWND h = FindWindowW(cls, nullptr);
    while (h) {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid == GetCurrentProcessId()) return h;
        h = FindWindowExW(nullptr, h, cls, nullptr);
    }
    return nullptr;
}

// Dashboards always title themselves "Hancho - <effective data dir>" (the legacy plain
// "Hancho" title is still accepted for the default dir). Match on that title so the core
// only reuses a dashboard that shows its own data dir.
static bool DashboardTitleMatchesDataDir(HWND h) {
    wchar_t buf[1024] = {};
    GetWindowTextW(h, buf, 1024);
    return DashboardTitleMatches(buf, GetEffectiveDataDirectoryWide());
}

static HWND FindDashboardForDataDir() {
    HWND h = nullptr;
    while ((h = FindWindowExW(nullptr, h, kDashboardClass, nullptr)) != nullptr) {
        if (DashboardTitleMatchesDataDir(h)) return h;
    }
    return nullptr;
}

struct CoreHostContext {
    ProcessManager* pm = nullptr;
    TaskQueueManager* tqm = nullptr;
    BtManager* btm = nullptr;
    IpcServer* ipc = nullptr;
    HWND hwnd = nullptr;
    std::thread guiThread;
    bool guiRunning = false;
    bool guiShowPending = false;
    bool quit = false;
    bool cancelJobsOnQuit = false;
};

static std::wstring FileNameOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

static bool SameFileName(const std::wstring& path, const wchar_t* name) {
    return _wcsicmp(FileNameOf(path).c_str(), name) == 0;
}

static bool SameFileVersion(const std::wstring& path, const std::wstring& reference) {
    WIN32_FILE_ATTRIBUTE_DATA a = {}, b = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return false;
    if (!GetFileAttributesExW(reference.c_str(), GetFileExInfoStandard, &b)) return false;
    return a.nFileSizeHigh == b.nFileSizeHigh && a.nFileSizeLow == b.nFileSizeLow &&
           a.ftLastWriteTime.dwHighDateTime == b.ftLastWriteTime.dwHighDateTime &&
           a.ftLastWriteTime.dwLowDateTime == b.ftLastWriteTime.dwLowDateTime;
}

// Task Manager shows the image file name, so the core, dashboard and chat get their own
// names instead of three identical Hancho.exe rows. A copy is created next to the
// executable; a stale one is replaced when the app is updated. Copies are used instead of
// hard links so a running alias does not keep the installed Hancho.exe locked during an
// update. If the directory is not writable we fall back to the current executable.
static std::wstring EnsureRoleExecutable(const wchar_t* roleName) {
    wchar_t exeBuf[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, exeBuf, MAX_PATH)) return L"";
    const std::wstring exe = exeBuf;
    if (SameFileName(exe, roleName)) return exe;
    const size_t slash = exe.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return exe;
    const std::wstring alias = exe.substr(0, slash + 1) + roleName;
    if (SameFileVersion(alias, exe)) return alias;
    // HanchoChat.exe and HanchoCore.exe are built as their own binaries. Never replace
    // them with a copy of Hancho.exe.
    if ((SameFileName(alias, L"HanchoChat.exe") || SameFileName(alias, L"HanchoCore.exe")) &&
        GetFileAttributesW(alias.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return alias;
    }
    DeleteFileW(alias.c_str());
    if (!CopyFileW(exe.c_str(), alias.c_str(), FALSE)) return exe;
    return alias;
}

static std::wstring QuoteArg(const std::wstring& arg) {
    if (arg.empty()) return L"\"\"";
    if (arg.find_first_of(L" \t") == std::wstring::npos && arg.find(L'"') == std::wstring::npos)
        return arg;
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out += L'"';
            backslashes = 0;
            continue;
        }
        out.append(backslashes, L'\\');
        backslashes = 0;
        out += ch;
    }
    out.append(backslashes * 2, L'\\');
    out += L'"';
    return out;
}

// Deletes <data-dir>/config.json (dashboard window placement, column widths and other
// shell settings). A missing file is not an error.
static bool DeleteDashboardConfigFile(std::wstring& outPath) {
    outPath = GetLogsDirectoryWide() + L"\\config.json";
    if (DeleteFileW(outPath.c_str())) return true;
    const DWORD err = GetLastError();
    return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
}

// Relaunches the current command under the role-named executable. Returns true when a
// new process was started (the caller exits), false when we are already the role binary.
static bool RelaunchAsRole(const wchar_t* roleName, const std::vector<std::string>& args,
                           const std::string& dataDirArg) {
    wchar_t exeBuf[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, exeBuf, MAX_PATH)) return false;
    if (SameFileName(exeBuf, roleName)) return false;
    const std::wstring alias = EnsureRoleExecutable(roleName);
    if (!SameFileName(alias, roleName)) return false;

    std::wstring cmd = QuoteArg(alias);
    if (!dataDirArg.empty()) cmd += L" --data-dir " + QuoteArg(Utf8ToWide(dataDirArg));
    for (size_t i = 1; i < args.size(); ++i) cmd += L" " + QuoteArg(Utf8ToWide(args[i]));

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    if (!CreateProcessW(alias.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                        0, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

static void CoreHostShowGui(CoreHostContext* ctx) {
    if (!ctx) return;
    HWND dash = FindDashboardForDataDir();
    if (dash) {
        if (IsIconic(dash)) ShowWindow(dash, SW_RESTORE);
        else ShowWindow(dash, SW_SHOW);
        SetForegroundWindow(dash);
        return;
    }
    // Launch standalone GUI as a separate process
    const std::wstring guiExe = EnsureRoleExecutable(L"HanchoDashboard.exe");
    std::wstring cmd = L"\"";
    cmd += guiExe;
    cmd += L"\" gui";
    if (HasCustomDataDirectory()) {
        cmd += L" --data-dir \"";
        cmd += GetEffectiveDataDirectoryWide();
        cmd += L"\"";
    }
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    if (CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                       0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

constexpr UINT kCoreHeartbeatTimerId = 101;
constexpr UINT kCoreHeartbeatIntervalMs = 5 * 60 * 1000;
static ULONGLONG g_coreHostStartTick = 0;
static wchar_t g_coreCrashLogPath[MAX_PATH] = {};

static void WriteHex64(char* dst, uint64_t val, int digits) {
    static const char kHex[] = "0123456789ABCDEF";
    for (int i = digits - 1; i >= 0; --i) {
        dst[i] = kHex[val & 0xF];
        val >>= 4;
    }
}

static void WriteDecFixed(char* dst, uint32_t val, int digits) {
    for (int i = digits - 1; i >= 0; --i) {
        dst[i] = static_cast<char>('0' + (val % 10));
        val /= 10;
    }
}

static size_t WriteDecVar(char* dst, uint32_t val) {
    char tmp[16];
    size_t n = 0;
    do {
        tmp[n++] = static_cast<char>('0' + (val % 10));
        val /= 10;
    } while (val != 0);
    for (size_t i = 0; i < n; ++i) {
        dst[i] = tmp[n - 1 - i];
    }
    return n;
}

static size_t AppendAscii(char* dst, size_t pos, size_t cap, const char* src) {
    while (*src && pos < cap) {
        dst[pos++] = *src++;
    }
    return pos;
}

static LONG WINAPI CoreUnhandledExceptionFilter(EXCEPTION_POINTERS* ep) {
    if (g_coreCrashLogPath[0] != L'\0') {
        HANDLE h = CreateFileW(g_coreCrashLogPath, FILE_APPEND_DATA,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            SYSTEMTIME st = {};
            GetLocalTime(&st);
            const DWORD pid = GetCurrentProcessId();
            const DWORD code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0;
            const uintptr_t addr = (ep && ep->ExceptionRecord)
                ? reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress) : 0;

            char line[160];
            size_t pos = 0;
            constexpr size_t kCap = sizeof(line);

            line[pos++] = '[';
            WriteDecFixed(line + pos, st.wYear, 4); pos += 4;
            line[pos++] = '-';
            WriteDecFixed(line + pos, st.wMonth, 2); pos += 2;
            line[pos++] = '-';
            WriteDecFixed(line + pos, st.wDay, 2); pos += 2;
            line[pos++] = ' ';
            WriteDecFixed(line + pos, st.wHour, 2); pos += 2;
            line[pos++] = ':';
            WriteDecFixed(line + pos, st.wMinute, 2); pos += 2;
            line[pos++] = ':';
            WriteDecFixed(line + pos, st.wSecond, 2); pos += 2;
            pos = AppendAscii(line, pos, kCap, "] [PID:");
            pos += WriteDecVar(line + pos, pid);
            pos = AppendAscii(line, pos, kCap, "] [CORE_CRASH] SEH code=0x");
            WriteHex64(line + pos, code, 8); pos += 8;
            pos = AppendAscii(line, pos, kCap, " addr=0x");
            WriteHex64(line + pos, static_cast<uint64_t>(addr), 16); pos += 16;
            pos = AppendAscii(line, pos, kCap, "\r\n");

            DWORD written = 0;
            WriteFile(h, line, static_cast<DWORD>(pos), &written, nullptr);
            CloseHandle(h);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static LRESULT CALLBACK CoreHostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    CoreHostContext* ctx =
        reinterpret_cast<CoreHostContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    static const UINT quitMessage = RegisterWindowMessageW(L"HanchoQuit");
    if (msg == quitMessage) {
        PostMessageW(hwnd, WM_PC_HOST_QUIT, 0, 0);
        return 0;
    }

    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            ctx = reinterpret_cast<CoreHostContext*>(cs ? cs->lpCreateParams : nullptr);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(ctx));
            if (ctx) ctx->hwnd = hwnd;
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
        case WM_PC_HOST_SHOW_GUI:
            CoreHostShowGui(ctx);
            return 0;
        case WM_PC_HOST_GUI_CLOSED:
            if (ctx) {
                if (ctx->guiThread.joinable()) ctx->guiThread.join();
                ctx->guiRunning = false;
                if (ctx->guiShowPending) {
                    ctx->guiShowPending = false;
                    CoreHostShowGui(ctx);
                }
            }
            return 0;
        case WM_PC_HOST_QUIT:
            if (ctx) {
                if (wParam != 0) ctx->cancelJobsOnQuit = true;
                ctx->quit = true;
            }
            PostQuitMessage(0);
            return 0;
        case WM_TIMER:
            if (wParam == kCoreHeartbeatTimerId) {
                const ULONGLONG uptimeSec = (GetTickCount64() - g_coreHostStartTick) / 1000;
                int activeJobs = 0;
                if (ctx && ctx->tqm) {
                    const TaskQueueCounts counts = ctx->tqm->GetJobCounts();
                    activeJobs = counts.running + counts.waiting +
                                 (counts.pending - counts.neverRunnablePending);
                    if (activeJobs < 0) activeJobs = 0;
                }
                int runningBts = 0;
                if (ctx && ctx->btm) {
                    const BtRemainingInfo info = ctx->btm->GetRemainingInfo();
                    for (const auto& g : info.groups) {
                        if (g.state == "running") ++runningBts;
                    }
                }
                WriteAuditLog("CORE_HEARTBEAT", "uptimeSec=" + std::to_string(uptimeSec) +
                              " pid=" + std::to_string(GetCurrentProcessId()) +
                              " jobs=" + std::to_string(activeJobs) +
                              " bts=" + std::to_string(runningBts));
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        case WM_DESTROY:
            KillTimer(hwnd, kCoreHeartbeatTimerId);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static BOOL WINAPI CoreHostCtrlHandler(DWORD type) {
    switch (type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            if (g_coreHostHwnd) {
                PostMessageW(g_coreHostHwnd, WM_PC_HOST_QUIT, 0, 0);
                Sleep(500);
            }
            return TRUE;
    }
    return FALSE;
}

static int RunCoreHost(platform::IInstanceLock* instanceLock, bool showGuiAtStart) {
    g_coreHostStartTick = GetTickCount64();
    {
        const std::wstring crashPath = PathJoinWide(GetEffectiveDataDirectoryWide(), L"core-crash.log");
        wcsncpy_s(g_coreCrashLogPath, MAX_PATH, crashPath.c_str(), _TRUNCATE);
    }
    SetUnhandledExceptionFilter(CoreUnhandledExceptionFilter);
    std::set_terminate([] {
        std::string reason = "unhandled exception";
        try {
            if (std::current_exception()) std::rethrow_exception(std::current_exception());
        } catch (const std::exception& ex) {
            reason = std::string("std::exception: ") + ex.what();
        } catch (...) {
            reason = "unknown C++ exception";
        }
        WriteAuditLog("CORE_CRASH", "std::terminate called: " + reason);
        std::abort();
    });

    int exitCode = 0;
    {
        auto logPhase = [](const char* phase, ULONGLONG t0) {
            const ULONGLONG ms = GetTickCount64() - t0;
            WriteAuditLog("CORE_STARTUP", std::string("phase=") + phase + " ms=" + std::to_string(ms));
        };

        StartupIpcPipe startupPipe;
        startupPipe.Start("process_manager", g_coreHostStartTick);
        RegisterActiveCore();

        ULONGLONG t0 = GetTickCount64();
        ProcessManager pm;
        logPhase("process_manager", t0);

        startupPipe.SetPhase("taskqueue_manager");
        t0 = GetTickCount64();
        TaskQueueManager tqm;
        logPhase("taskqueue_manager", t0);

        tqm.SetProcessManager(&pm);
        pm.SetProcessFinishedCallback([&tqm](int pid, int ec, const std::string& kind) {
            tqm.OnProcessFinished(pid, ec, kind);
        });

        startupPipe.SetPhase("bt_manager");
        t0 = GetTickCount64();
        BtManager btm(pm, tqm);
        logPhase("bt_manager", t0);

        // Translation cache and translate-llm worker (card 106-2). Started before IPC so the
        // translate_* actions always find a running store.
        startupPipe.SetPhase("translation_store");
        t0 = GetTickCount64();
        TranslationStore translations(&pm, [&btm]() { return &btm.Engines(); });
        SetActiveTranslationStore(&translations);
        logPhase("translation_store", t0);
        tqm.SetSuspendCallback([](const std::string& jobId, const std::string& state,
                                  const std::string& action) {
            (void)jobId;
            (void)state;
            SleepMs(500);
            std::string err;
            const bool ok = action == "shutdown" ? pc::ShutdownSystem(err)
                                                 : pc::SuspendSystem(action == "hibernate", err);
            if (!ok) WriteAuditLog("POWER_FAILED", err);
        });

        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = CoreHostWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kCoreHostClass;
        RegisterClassExW(&wc);

        CoreHostContext ctx;
        ctx.pm = &pm;
        ctx.tqm = &tqm;
        ctx.btm = &btm;

        startupPipe.SetPhase("ipc_server");
        IpcServer ipc(pm, tqm, &btm);
        ctx.ipc = &ipc;
        ipc.SetHeadless(true);

        HWND hwnd = CreateWindowExW(0, kCoreHostClass, L"Hancho Core", WS_POPUP,
                                    0, 0, 0, 0, nullptr, nullptr, wc.hInstance, &ctx);
        if (!hwnd) {
            startupPipe.Stop();
            UnregisterActiveCore();
            exitCode = 1;
        } else {
            g_coreHostHwnd = hwnd;
            SetTimer(hwnd, kCoreHeartbeatTimerId, kCoreHeartbeatIntervalMs, nullptr);
            SetConsoleCtrlHandler(CoreHostCtrlHandler, TRUE);

            ipc.SetGuiShowCallback([hwnd] {
                PostMessageW(hwnd, WM_PC_HOST_SHOW_GUI, 0, 0);
            });
            ipc.SetShutdownCallback([hwnd](bool cancelJobs) {
                PostMessageW(hwnd, WM_PC_HOST_QUIT, cancelJobs ? 1 : 0, 0);
            });
            ipc.SetPowerCallback([](const std::string& action, std::string& outError) {
                return action == "shutdown" ? pc::ShutdownSystem(outError)
                                            : pc::SuspendSystem(action == "hibernate", outError);
            });

            t0 = GetTickCount64();
            translations.Start();
            ipc.Start();
            startupPipe.Stop();
            logPhase("ipc_and_register", t0);
            WriteAuditLog("CORE_STARTUP", "ready totalMs=" +
                          std::to_string(GetTickCount64() - g_coreHostStartTick));
            if (showGuiAtStart) CoreHostShowGui(&ctx);

            MSG msg;
            while (!ctx.quit && GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }

            // Ask an attached dashboard to close and wait for its thread.
            if (ctx.guiRunning) {
                if (HWND dash = FindOwnWindow(kDashboardClass)) {
                    PostMessageW(dash, RegisterWindowMessageW(L"HanchoQuit"), 0, 0);
                }
            }
            if (ctx.guiThread.joinable()) ctx.guiThread.join();

            // A shutdown that waits forever looks like "Hancho never exits". The components stop
            // in an order that cannot deadlock, but a stuck web/chat/terminal worker or job tree
            // must not keep the process alive: terminate it (job objects kill the children) after
            // a bounded grace period.
            std::atomic<bool> shutdownFinished{false};
            std::thread watchdog([&shutdownFinished] {
                for (int i = 0; i < 100; ++i) {
                    Sleep(100);
                    if (shutdownFinished.load()) return;
                }
                WriteAuditLog("SHUTDOWN_HANG", "core did not finish shutting down in 10 s");
                TerminateProcess(GetCurrentProcess(), 1);
            });

            if (ctx.cancelJobsOnQuit) {
                tqm.CancelAllActiveJobs("ephemeral core quit");
            }
            ipc.SetGuiShowCallback(nullptr);
            ipc.SetShutdownCallback(nullptr);
            ipc.SetPowerCallback(nullptr);
            ipc.Stop();
            UnregisterActiveCore();
            SetActiveTranslationStore(nullptr);
            translations.Stop();
            pm.SetProcessFinishedCallback(nullptr);
            tqm.SetSuspendCallback(nullptr);
            btm.Shutdown();
            tqm.ShutdownTaskQueueManager();
            pm.KillAllRunning();

            shutdownFinished = true;
            if (watchdog.joinable()) watchdog.join();
            g_coreHostHwnd = nullptr;
        }
    }
    // Keep the instance lock until the process managers have killed the jobs and saved
    // their state. A dashboard waiting for this mutex then knows the core is really gone.
    WriteAuditLog("CORE_EXIT", "exitCode=" + std::to_string(exitCode) +
                  " uptimeSec=" + std::to_string((GetTickCount64() - g_coreHostStartTick) / 1000));
    if (instanceLock) instanceLock->Release();
    return exitCode;
}

// Asks the running core (headless host or dashboard) to exit and waits for it to go.
static DWORD CorePidFromPing() {
    std::string resp, err;
    if (!SendIpcRequest("{\"action\":\"ping\"}", resp, err, false, 2000)) return 0;
    return static_cast<DWORD>(JsonGetInt(resp, "pid", 0));
}

// Waits for the core process to exit and terminates it when it is still alive after the
// grace period. Returns false when the process handle could not be opened.
static bool WaitForCoreExitOrKill(DWORD pid, int timeoutMs, bool& killed) {
    killed = false;
    if (pid == 0) return false;
    HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, pid);
    if (!process) return false;
    if (WaitForSingleObject(process, static_cast<DWORD>(timeoutMs)) != WAIT_OBJECT_0) {
        killed = TerminateProcess(process, 1) != FALSE;
        WaitForSingleObject(process, 3000);
    }
    CloseHandle(process);
    return true;
}

static int RunQuitCommand() {
    if (HasCustomDataDirectory()) {
        const DWORD pid = CorePidFromPing();
        std::string resp, err;
        const bool sent = SendIpcRequest("{\"action\":\"quit\"}", resp, err, false, 5000);
        if (!sent && pid == 0 && !IsHanchoRunningForDataDirWide()) {
            std::cout << "Hancho is not running" << std::endl;
            return 1;
        }
        bool killed = false;
        if (!WaitForCoreExitOrKill(pid, 10000, killed)) {
            for (int i = 0; i < 100 && IsHanchoRunningForDataDirWide(); ++i) Sleep(100);
        }
        if (IsHanchoRunningForDataDirWide()) {
            std::cout << "Hancho did not exit within 10 seconds" << std::endl;
            return 1;
        }
        std::cout << (killed ? "Hancho quit (forced)" : "Hancho quit") << std::endl;
        return 0;
    }
    HWND coreTarget = FindWindowW(kCoreHostClass, nullptr);
    HWND dashTarget = FindWindowW(kDashboardClass, nullptr);
    if (!coreTarget && !dashTarget) {
        std::cout << "Hancho is not running" << std::endl;
        return 1;
    }
    DWORD pid = 0;
    if (coreTarget) GetWindowThreadProcessId(coreTarget, &pid);
    else GetWindowThreadProcessId(dashTarget, &pid);
    UINT quitMessage = RegisterWindowMessageW(L"HanchoQuit");
    if (coreTarget) PostMessageW(coreTarget, quitMessage, 0, 0);
    if (dashTarget) PostMessageW(dashTarget, quitMessage, 0, 0);
    bool killed = false;
    if (!WaitForCoreExitOrKill(pid, 10000, killed)) {
        for (int i = 0; i < 100 && (FindWindowW(kCoreHostClass, nullptr) ||
                                    FindWindowW(kDashboardClass, nullptr)); ++i) {
            Sleep(100);
        }
    }
    if (FindWindowW(kCoreHostClass, nullptr) || FindWindowW(kDashboardClass, nullptr)) {
        std::cout << "Hancho did not exit within 10 seconds" << std::endl;
        return 1;
    }
    std::cout << (killed ? "Hancho quit (forced)" : "Hancho quit") << std::endl;
    return 0;
}

namespace pc {
int RunStandaloneGuiDashboard();
}

static const wchar_t* TrMain(const wchar_t* ja, const wchar_t* en) {
    LANGID lang = GetUserDefaultUILanguage();
    if (PRIMARYLANGID(lang) == LANG_JAPANESE) return ja;
    return en;
}

static void HideOwnConsoleWindow() {
    HWND hConsole = GetConsoleWindow();
    if (!hConsole) return;
    DWORD procList[2] = {};
    DWORD count = GetConsoleProcessList(procList, 2);
    // When count == 1, this Hancho process is the only process attached to the console
    // (e.g. launched from Explorer, desktop shortcut), so we hide it immediately.
    // If count > 1, it was launched from an existing cmd/PowerShell prompt, so do not hide it.
    if (count == 1) {
        ShowWindow(hConsole, SW_HIDE);
    }
}

// Hancho.exe is a GUI-subsystem binary, so Windows never creates a console window for
// it (shortcut, Run key, WMI auto-start and MCP clients used to flash one). Console
// modes still need somewhere to print: attach to the caller's console when one exists
// and the standard handles are console handles. Redirections (files, pipes, MCP stdio)
// are left untouched.
static void AttachParentConsoleForCli() {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE hErr = GetStdHandle(STD_ERROR_HANDLE);
    if ((hOut && GetFileType(hOut) != FILE_TYPE_CHAR) ||
        (hErr && GetFileType(hErr) != FILE_TYPE_CHAR)) {
        return;
    }
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;
    FILE* f = nullptr;
    freopen_s(&f, "CONOUT$", "w", stdout);
    freopen_s(&f, "CONOUT$", "w", stderr);
    freopen_s(&f, "CONIN$", "r", stdin);
}

// Starts the background core without asking. The dashboard cannot work without a core, so the
// old yes/no prompt only added a click to every launch. --no-prompt keeps the script-friendly
// "fail instead of launching" behavior.
static bool WaitForCorePing(HANDLE coreProcess, int timeoutMs,
                            const std::atomic<bool>* cancelFlag = nullptr,
                            std::function<void(const std::string& phase)> onStartingPhase = nullptr,
                            DWORD* outPid = nullptr,
                            std::string* outLastPhase = nullptr) {
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    while (GetTickCount64() < deadline) {
        if (cancelFlag && cancelFlag->load()) return false;
        Sleep(100);
        if (cancelFlag && cancelFlag->load()) return false;
        std::string resp, err;
        if (SendIpcRequest("{\"action\":\"ping\"}", resp, err, false, 1500)) {
            const DWORD pid = static_cast<DWORD>(JsonGetInt(resp, "pid", 0));
            if (pid != 0 && outPid) *outPid = pid;
            const std::string status = JsonGetString(resp, "status", "");
            if (status == "starting") {
                const std::string phase = JsonGetString(resp, "phase", "");
                if (!phase.empty() && outLastPhase) *outLastPhase = phase;
                if (onStartingPhase) onStartingPhase(phase);
            } else if (JsonGetBool(resp, "ok", false)) {
                return true;
            }
        }
        // The core we launched exited (crash, or it lost the instance lock to another
        // core) and nobody holds the lock now: waiting longer cannot succeed.
        if (coreProcess && WaitForSingleObject(coreProcess, 0) == WAIT_OBJECT_0 &&
            !IsHanchoRunningForDataDirWide()) {
            return false;
        }
    }
    return false;
}

static void ReportCoreStartError(const wchar_t* title, const wchar_t* message) {
    if (ShouldSuppressDialogs()) {
        std::cerr << WideToUtf8(message) << std::endl;
        WriteAuditLog("CORE_START_ERROR", WideToUtf8(message));
    } else {
        WriteAuditLog("CORE_START_ERROR", WideToUtf8(message));
        MessageBoxW(nullptr, message, title, MB_ICONERROR);
    }
}

enum class CoreStartOutcome {
    Ready,
    Cancelled,
    AlreadyRunningNoResponse,
    LaunchFailed,
    WaitTimeout,
};

struct CoreStartResult {
    CoreStartOutcome outcome = CoreStartOutcome::WaitTimeout;
    DWORD corePid = 0;
    ULONGLONG elapsedMs = 0;
    std::string lastPhase;
    DWORD launchWinError = 0;
};

constexpr int kCoreStartWaitMs = 120000;
constexpr int kCoreStartWaitSec = kCoreStartWaitMs / 1000;

static void ClearAutoStartFailureMarkerFile() {
    const std::wstring markerPath = GetLogsDirectoryWide() + L"\\core-autostart-failed.marker";
    DeleteFileW(markerPath.c_str());
}

static CoreStartResult StartCoreHeadlessCore(
    const std::atomic<bool>* cancelFlag,
    std::function<void(const std::string& phase)> onStartingPhase = nullptr) {
    CoreStartResult result;
    const ULONGLONG startTick = GetTickCount64();

    // Restoring many jobs can make the core slow to open its pipe.
    // A core is already starting (it holds the instance lock): wait for it instead of
    // launching another one.
    if (IsHanchoRunningForDataDirWide()) {
        if (WaitForCorePing(nullptr, kCoreStartWaitMs, cancelFlag, std::move(onStartingPhase),
                            &result.corePid, &result.lastPhase)) {
            result.elapsedMs = GetTickCount64() - startTick;
            result.outcome = CoreStartOutcome::Ready;
            ClearAutoStartFailureMarkerFile();
            return result;
        }
        result.elapsedMs = GetTickCount64() - startTick;
        if (cancelFlag && cancelFlag->load()) {
            result.outcome = CoreStartOutcome::Cancelled;
            return result;
        }
        result.outcome = CoreStartOutcome::AlreadyRunningNoResponse;
        return result;
    }

    const std::wstring coreExe = EnsureRoleExecutable(L"HanchoCore.exe");
    std::wstring cmd = L"\"";
    cmd += coreExe;
    cmd += L"\" --headless";
    if (HasCustomDataDirectory()) {
        cmd += L" --data-dir \"";
        cmd += GetEffectiveDataDirectoryWide();
        cmd += L"\"";
    }

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};

    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
        result.launchWinError = GetLastError();
        result.elapsedMs = GetTickCount64() - startTick;
        result.outcome = CoreStartOutcome::LaunchFailed;
        return result;
    }
    result.corePid = pi.dwProcessId;
    CloseHandle(pi.hThread);
    const bool ready = WaitForCorePing(pi.hProcess, kCoreStartWaitMs, cancelFlag, std::move(onStartingPhase),
                                       &result.corePid, &result.lastPhase);
    CloseHandle(pi.hProcess);
    result.elapsedMs = GetTickCount64() - startTick;
    if (ready) {
        result.outcome = CoreStartOutcome::Ready;
        ClearAutoStartFailureMarkerFile();
        return result;
    }
    if (cancelFlag && cancelFlag->load()) {
        result.outcome = CoreStartOutcome::Cancelled;
        return result;
    }
    result.outcome = CoreStartOutcome::WaitTimeout;
    return result;
}

namespace {

#ifndef HANCHO_CORE_ONLY
constexpr UINT kCoreLoadingTimerId = 1;
constexpr UINT kCoreLoadingTimerMs = 33; // ~30 fps
constexpr UINT WM_APP_CORE_DONE = WM_APP + 1;

struct CoreLoadingWindowState {
    DashboardPalette palette;
    HFONT titleFont = nullptr;
    HFONT subFont = nullptr;
    ULONGLONG startTick = 0;
    double dpiScale = 1.0;
    std::atomic<bool>* cancelFlag = nullptr;
    mutable std::mutex phaseMutex;
    std::string startupPhase;
};

std::wstring DescribeStartupPhase(const std::string& phase) {
    if (phase == "process_manager") {
        return TrMain(L"プロセスマネージャーを初期化しています", L"Initializing process manager...");
    }
    if (phase == "taskqueue_manager") {
        return TrMain(L"タスクキューを読み込んでいます", L"Loading task queues...");
    }
    if (phase == "bt_manager") {
        return TrMain(L"ビヘイビアツリーを読み込んでいます", L"Loading behavior trees...");
    }
    if (phase == "translation_store") {
        return TrMain(L"翻訳キャッシュを準備しています", L"Preparing translation store...");
    }
    if (phase == "ipc_server") {
        return TrMain(L"IPC サーバーを起動しています", L"Starting IPC server...");
    }
    return TrMain(L"コアサービスの起動を待機しています", L"Waiting for core service...");
}

int ScaleLoadingPx(double scale, int px) {
    return static_cast<int>(std::round(px * scale));
}

COLORREF LerpColor(COLORREF a, COLORREF b, double t) {
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    const int r = static_cast<int>(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * t);
    const int g = static_cast<int>(GetGValue(a) + (GetGValue(b) - GetGValue(a)) * t);
    const int bl = static_cast<int>(GetBValue(a) + (GetBValue(b) - GetBValue(a)) * t);
    return RGB(r, g, bl);
}

void PaintCoreLoadingWindow(HWND hwnd, const CoreLoadingWindowState* state) {
    PAINTSTRUCT ps = {};
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc = {};
    GetClientRect(hwnd, &rc);
    const int width = rc.right - rc.left;
    const int height = rc.bottom - rc.top;
    if (width <= 0 || height <= 0 || !state) {
        EndPaint(hwnd, &ps);
        return;
    }

    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, width, height);
    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);

    HBRUSH bgBrush = CreateSolidBrush(state->palette.windowBg);
    FillRect(memDc, &rc, bgBrush);
    DeleteObject(bgBrush);

    const ULONGLONG elapsed = GetTickCount64() - state->startTick;
    const double phase = static_cast<double>(elapsed % 1000) / 1000.0;

    const double scale = state->dpiScale;
    auto S = [scale](int px) { return ScaleLoadingPx(scale, px); };

    // Animated dot-ring spinner on the left.
    const int cx = S(52);
    const int cy = (height - S(14)) / 2;
    const double ringRadius = 15.0 * scale;
    const int dotCount = 10;
    constexpr double kTwoPi = 6.283185307179586;
    HGDIOBJ oldPen = SelectObject(memDc, GetStockObject(NULL_PEN));
    for (int i = 0; i < dotCount; ++i) {
        const double normPos = static_cast<double>(i) / dotCount;
        double dist = phase - normPos;
        if (dist < 0.0) dist += 1.0;
        // Trailing fade behind the active dot.
        const double intensity = (dist < 0.65) ? (1.0 - dist / 0.65) : 0.0;
        const double angle = normPos * kTwoPi - 1.57079632679;
        const int dx = cx + static_cast<int>(std::round(std::cos(angle) * ringRadius));
        const int dy = cy + static_cast<int>(std::round(std::sin(angle) * ringRadius));
        const int r = S((intensity > 0.5) ? 4 : 3);
        HBRUSH dotBrush = CreateSolidBrush(
            LerpColor(state->palette.border, state->palette.accent, intensity));
        HGDIOBJ oldBrush = SelectObject(memDc, dotBrush);
        Ellipse(memDc, dx - r, dy - r, dx + r + 1, dy + r + 1);
        SelectObject(memDc, oldBrush);
        DeleteObject(dotBrush);
    }
    SelectObject(memDc, oldPen);

    // Status text on the right.
    SetBkMode(memDc, TRANSPARENT);
    const int dotStep = static_cast<int>((elapsed / 400) % 4);
    std::wstring titleText = TrMain(L"Hancho 初期化中", L"Initializing Hancho");
    titleText.append(static_cast<size_t>(dotStep), L'.');

    const int textLeft = S(88);
    const int textRight = width - S(20);
    HGDIOBJ oldFont = SelectObject(memDc, state->titleFont ? state->titleFont : GetStockObject(DEFAULT_GUI_FONT));
    SetTextColor(memDc, state->palette.text);
    RECT titleRc = { textLeft, cy - S(22), textRight, cy + S(2) };
    DrawTextW(memDc, titleText.c_str(), -1, &titleRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(memDc, state->subFont ? state->subFont : GetStockObject(DEFAULT_GUI_FONT));
    SetTextColor(memDc, state->palette.muted);
    std::string phaseCopy;
    {
        std::lock_guard<std::mutex> lock(state->phaseMutex);
        phaseCopy = state->startupPhase;
    }
    const int elapsedSec = static_cast<int>(elapsed / 1000);
    const std::wstring subText = DescribeStartupPhase(phaseCopy) + L" (" + std::to_wstring(elapsedSec) +
        TrMain(L"秒 / ", L"s / ") + std::to_wstring(kCoreStartWaitSec) +
        TrMain(L"秒)", L"s)");
    RECT subRc = { textLeft, cy + S(4), textRight, cy + S(24) };
    DrawTextW(memDc, subText.c_str(), -1, &subRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(memDc, oldFont);

    // Bottom indeterminate marquee bar.
    const int barMargin = S(24);
    const int barW = width - barMargin * 2;
    const int barH = std::max(2, S(4));
    const int barY = height - S(16);
    if (barW > 40) {
        RECT trackRc = { barMargin, barY, barMargin + barW, barY + barH };
        HBRUSH trackBrush = CreateSolidBrush(state->palette.border);
        FillRect(memDc, &trackRc, trackBrush);
        DeleteObject(trackBrush);

        const double t = static_cast<double>(elapsed % 1600) / 1600.0;
        const double eased = 0.5 - 0.5 * std::cos(t * kTwoPi);
        const int thumbW = (barW * 3) / 10;
        const int thumbX = barMargin + static_cast<int>(std::round((barW - thumbW) * eased));
        RECT thumbRc = { thumbX, barY, thumbX + thumbW, barY + barH };
        HBRUSH thumbBrush = CreateSolidBrush(state->palette.accent);
        FillRect(memDc, &thumbRc, thumbBrush);
        DeleteObject(thumbBrush);
    }

    BitBlt(hdc, 0, 0, width, height, memDc, 0, 0, SRCCOPY);
    SelectObject(memDc, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDc);
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK CoreLoadingWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<CoreLoadingWindowState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        state = reinterpret_cast<CoreLoadingWindowState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
        SetTimer(hwnd, kCoreLoadingTimerId, kCoreLoadingTimerMs, nullptr);
        return 0;
    }
    case WM_TIMER:
        if (wParam == kCoreLoadingTimerId) {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        PaintCoreLoadingWindow(hwnd, state);
        return 0;
    case WM_APP_CORE_DONE:
        DestroyWindow(hwnd);
        return 0;
    case WM_CLOSE:
        if (state && state->cancelFlag) state->cancelFlag->store(true);
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, kCoreLoadingTimerId);
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

CoreStartResult RunStartCoreWithLoadingDialog() {
    CoreLoadingWindowState state;
    state.palette = GetDashboardPalette();
    InitDashboardDarkMode(state.palette.dark);
    state.startTick = GetTickCount64();

    std::atomic<bool> cancelFlag{false};
    state.cancelFlag = &cancelFlag;

    const HINSTANCE hInst = GetModuleHandleW(nullptr);
    HICON bigIcon = static_cast<HICON>(LoadImageW(
        hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED));
    if (!bigIcon) bigIcon = LoadIconW(nullptr, IDI_APPLICATION);
    HICON smallIcon = static_cast<HICON>(LoadImageW(
        hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    if (!smallIcon) smallIcon = bigIcon;

    const wchar_t* kClassName = L"HanchoCoreLoadingWindow";
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = CoreLoadingWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_APPSTARTING);
    wc.hIcon = bigIcon;
    wc.hIconSm = smallIcon;
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);

    double dpiScale = 1.0;
    if (HDC screenDc = GetDC(nullptr)) {
        const int dpi = GetDeviceCaps(screenDc, LOGPIXELSX);
        ReleaseDC(nullptr, screenDc);
        if (dpi > 0) dpiScale = static_cast<double>(dpi) / 96.0;
    }
    state.dpiScale = dpiScale;

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    const DWORD exStyle = WS_EX_APPWINDOW;
    RECT winRc = { 0, 0, ScaleLoadingPx(dpiScale, 410), ScaleLoadingPx(dpiScale, 120) };
    AdjustWindowRectEx(&winRc, style, FALSE, exStyle);
    const int winW = winRc.right - winRc.left;
    const int winH = winRc.bottom - winRc.top;

    RECT workArea = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    const int posX = workArea.left + ((workArea.right - workArea.left) - winW) / 2;
    const int posY = workArea.top + ((workArea.bottom - workArea.top) - winH) / 2;

    const wchar_t* fontName = TrMain(L"Yu Gothic UI", L"Segoe UI");
    state.titleFont = CreateFontW(-ScaleLoadingPx(dpiScale, 16), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, fontName);
    state.subFont = CreateFontW(-ScaleLoadingPx(dpiScale, 12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, fontName);

    HWND hwnd = CreateWindowExW(
        exStyle, kClassName, L"Hancho", style,
        posX, posY, winW, winH,
        nullptr, nullptr, hInst, &state);
    if (!hwnd) {
        if (state.titleFont) DeleteObject(state.titleFont);
        if (state.subFont) DeleteObject(state.subFont);
        return StartCoreHeadlessCore(nullptr);
    }

    ApplyDashboardNativeTheme(hwnd);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    CoreStartResult result;
    std::thread worker([&result, &cancelFlag, &state, hwnd] {
        result = StartCoreHeadlessCore(&cancelFlag, [&state](const std::string& phase) {
            std::lock_guard<std::mutex> lock(state.phaseMutex);
            state.startupPhase = phase;
        });
        PostMessageW(hwnd, WM_APP_CORE_DONE, 0, 0);
    });

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (worker.joinable()) worker.join();
    if (state.titleFont) DeleteObject(state.titleFont);
    if (state.subFont) DeleteObject(state.subFont);
    return result;
}

#else
CoreStartResult RunStartCoreWithLoadingDialog() {
    return StartCoreHeadlessCore(nullptr);
}
#endif

} // namespace

static std::wstring FormatCoreStartDetails(const CoreStartResult& res) {
    std::wstring details = L"\n";
    if (res.corePid != 0) {
        details += L"PID: " + std::to_wstring(res.corePid) + L", ";
    }
    const ULONGLONG elapsedSec = (res.elapsedMs + 500) / 1000;
    details += TrMain(L"経過時間: ", L"Elapsed: ") + std::to_wstring(elapsedSec) +
               TrMain(L"秒", L"s");
    if (!res.lastPhase.empty()) {
        details += TrMain(L", フェーズ: ", L", Phase: ") + Utf8ToWide(res.lastPhase);
    }
    if (res.launchWinError != 0) {
        details += L", WinError: " + std::to_wstring(res.launchWinError);
    }
    details += TrMain(
        L"\n対処法: 'hancho-cli core status' で状態を確認するか、'hancho-cli core restart' でコアを再起動してください。",
        L"\nHint: Run 'hancho-cli core status' to inspect or 'hancho-cli core restart' to restart the core."
    );
    return details;
}

static bool StartCoreHeadless() {
    const CoreStartResult res = ShouldSuppressDialogs()
        ? StartCoreHeadlessCore(nullptr)
        : RunStartCoreWithLoadingDialog();

    switch (res.outcome) {
    case CoreStartOutcome::Ready:
        return true;
    case CoreStartOutcome::Cancelled:
        return false;
    case CoreStartOutcome::AlreadyRunningNoResponse: {
        const std::wstring msg = std::wstring(TrMain(
            L"Hancho コアは起動していますが、応答がありません。",
            L"Hancho core is running but does not respond."
        )) + FormatCoreStartDetails(res);
        ReportCoreStartError(TrMain(L"Hanchoのエラー", L"Hancho Error"), msg.c_str());
        return false;
    }
    case CoreStartOutcome::LaunchFailed: {
        const std::wstring msg = std::wstring(TrMain(
            L"Hancho コアの起動に失敗しました。",
            L"Failed to launch Hancho headless core."
        )) + FormatCoreStartDetails(res);
        ReportCoreStartError(TrMain(L"Hanchoのエラー", L"Hancho Error"), msg.c_str());
        return false;
    }
    case CoreStartOutcome::WaitTimeout:
    default: {
        const std::wstring msg = std::wstring(TrMain(
            L"Hancho コアの起動待機中にタイムアウトしました。",
            L"Timed out waiting for Hancho headless core to start."
        )) + FormatCoreStartDetails(res);
        ReportCoreStartError(TrMain(L"Hanchoのエラー", L"Hancho Error"), msg.c_str());
        return false;
    }
    }
}

int main() {
    // A core (or dashboard) may be started from a shell that is itself a Hancho worker
    // (`hancho-cli core restart` run by an LLM). Job-only variables inherited that way
    // would leak into every process this core launches later.
    ClearJobEnvironment();
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    int argc = 0;
    LPWSTR* argvW = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        args.push_back(WideToUtf8(argvW[i]));
    }
    LocalFree(argvW);

    std::vector<std::string> filtered;
    filtered.push_back(args.empty() ? "Hancho.exe" : args[0]);
    std::string dataDirArg;
#ifdef HANCHO_DEMO_BUILD
    bool demoEnabled = false;
    int64_t demoNowSec = 0;
#endif
    for (size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--data-dir" && i + 1 < args.size()) {
            dataDirArg = args[++i];
#ifdef HANCHO_DEMO_BUILD
        } else if (args[i] == "--demo") {
            demoEnabled = true;
        } else if (args[i] == "--demo-now" && i + 1 < args.size()) {
            demoNowSec = ParseTimestampStrToEpoch(args[++i]);
        } else if (args[i] == "--dummy-llm" && i + 1 < args.size()) {
            SetDummyLlmOverride(args[++i]);
#endif
        } else if (args[i].rfind("--data-dir=", 0) == 0) {
            dataDirArg = args[i].substr(11);
        } else {
            filtered.push_back(args[i]);
        }
    }
    args.swap(filtered);
    if (!dataDirArg.empty()) {
        SetDataDirectoryOverride(Utf8ToWide(dataDirArg));
    } else {
        std::string adoptWarning;
        AdoptActiveCoreDataDir(adoptWarning);
        if (!adoptWarning.empty()) std::cerr << "[Hancho] " << adoptWarning << "\n";
    }
#ifdef HANCHO_DEMO_BUILD
    if (demoEnabled || IsDemoMode()) {
        EnableDemoModeFromArgs(demoNowSec);
        std::string demoErr;
        if (!pc::demo::Prepare(demoErr)) {
            fprintf(stderr, "demo setup failed: %s\n", demoErr.c_str());
        }
    }
#endif

    std::string subcmd = (args.size() >= 2) ? args[1] : "gui";
    // `Hancho.exe --reset-config` (without the explicit "gui" word) still opens the GUI.
    if (subcmd == "--reset-config" || subcmd == "--reset-settings") subcmd = "gui";

    const bool isGuiOrHeadless = (subcmd == "gui" || subcmd == "--gui" ||
                                  subcmd == "chat" || subcmd == "ipmsg" ||
                                  subcmd == "headless" || subcmd == "--headless");
    if (isGuiOrHeadless) {
        HideOwnConsoleWindow();
    } else {
        AttachParentConsoleForCli();
    }

    if (subcmd == "--help" || subcmd == "-h" || subcmd == "help") {
        for (size_t i = 2; i < args.size(); ++i) {
            if (args[i] == "--json" || args[i] == "-j") {
#ifdef HANCHO_CORE_ONLY
                std::cerr << "HanchoCore.exe is headless core only; use hancho-cli.exe or Hancho.exe." << std::endl;
                return 1;
#else
                return RunCli(args);
#endif
            }
        }
        PrintUsage();
        return 0;
    }

    // Like hancho-cli, --json may come before or after the command.
    bool jsonOutput = false;
    bool noPrompt = false;
    bool resetConfig = false;
    std::string firstCmd;
    for (size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--json" || args[i] == "-j") jsonOutput = true;
        else if (args[i] == "--no-prompt" || args[i] == "--no-start-core") noPrompt = true;
        else if (args[i] == "--reset-config" || args[i] == "--reset-settings") resetConfig = true;
        else if (args[i] == "--no-autostart") SetNoAutoStart(true);
        // Starting is now the default; keep the old flag accepted so existing shortcuts still work.
        else if (args[i] == "--auto-start-core" || args[i] == "--start-core") {}
        else if (args[i] == "--webui-port" && i + 1 < args.size()) {
            _putenv_s("HANCHO_WEBUI_PORT", args[++i].c_str());
        } else if (args[i].rfind("--webui-port=", 0) == 0) {
            _putenv_s("HANCHO_WEBUI_PORT", args[i].substr(13).c_str());
        } else if (args[i] == "--webui-dir" && i + 1 < args.size()) {
            _putenv_s("HANCHO_WEBUI_DIR", args[++i].c_str());
        } else if (args[i].rfind("--webui-dir=", 0) == 0) {
            _putenv_s("HANCHO_WEBUI_DIR", args[i].substr(12).c_str());
        } else if (args[i] == "--webui-host" && i + 1 < args.size()) {
            _putenv_s("HANCHO_WEBUI_HOST", args[++i].c_str());
        } else if (args[i].rfind("--webui-host=", 0) == 0) {
            _putenv_s("HANCHO_WEBUI_HOST", args[i].substr(13).c_str());
        } else if (args[i] == "--webui-scope" && i + 1 < args.size()) {
            _putenv_s("HANCHO_WEBUI_SCOPE", args[++i].c_str());
        } else if (args[i].rfind("--webui-scope=", 0) == 0) {
            _putenv_s("HANCHO_WEBUI_SCOPE", args[i].substr(14).c_str());
        } else if (args[i] == "--webui-allowed-hosts" && i + 1 < args.size()) {
            _putenv_s("HANCHO_WEBUI_ALLOWED_HOSTS", args[++i].c_str());
        } else if (args[i].rfind("--webui-allowed-hosts=", 0) == 0) {
            _putenv_s("HANCHO_WEBUI_ALLOWED_HOSTS", args[i].substr(23).c_str());
        } else if (args[i] == "--webui-allowed-origins" && i + 1 < args.size()) {
            _putenv_s("HANCHO_WEBUI_ALLOWED_ORIGINS", args[++i].c_str());
        } else if (args[i].rfind("--webui-allowed-origins=", 0) == 0) {
            _putenv_s("HANCHO_WEBUI_ALLOWED_ORIGINS", args[i].substr(25).c_str());
        } else if (args[i] == "--webui-disable") {
            _putenv_s("HANCHO_WEBUI_DISABLE", "1");
        } else if (args[i] == "--webui-enable") {
            _putenv_s("HANCHO_WEBUI_DISABLE", "0");
        } else if (firstCmd.empty()) firstCmd = args[i];
    }
    if (firstCmd == "--version" || firstCmd == "-V" || firstCmd == "version") {
        if (jsonOutput) std::cout << "{\"ok\":true,\"program\":\"Hancho\",\"version\":\"" PC_VERSION "\"}" << std::endl;
        else std::cout << "Hancho " PC_VERSION << std::endl;
        return 0;
    }

    // Give each role its own image name so Task Manager shows which process is which.
    // The short-lived original process exits as soon as the role-named one has started.
    const wchar_t* roleName = nullptr;
    if (subcmd == "chat" || subcmd == "ipmsg") roleName = L"HanchoChat.exe";
    else if (subcmd == "headless" || subcmd == "--headless") roleName = L"HanchoCore.exe";
    else if (subcmd == "gui" || subcmd == "--gui") roleName = L"HanchoDashboard.exe";
    if (roleName && RelaunchAsRole(roleName, args, dataDirArg)) return 0;

    if (subcmd == "mcp") {
#ifdef HANCHO_CORE_ONLY
        std::cerr << "HanchoCore.exe is headless core only; use Hancho.exe mcp." << std::endl;
        return 1;
#else
        return RunMcpServer();
#endif
    }

    if (subcmd == "chat" || subcmd == "ipmsg") {
#ifdef HANCHO_CORE_ONLY
        std::cerr << "HanchoCore.exe is headless core only; use HanchoChat.exe or Hancho.exe chat." << std::endl;
        return 1;
#else
        // IPC client only: no main dashboard. Start the headless core if it is
        // not running (same behavior as `Hancho.exe gui`).
        std::string pingResp, pingErr;
        const bool pingOk = SendIpcRequest("{\"action\":\"ping\"}", pingResp, pingErr, false);
        const bool coreStarting = pingOk && JsonGetString(pingResp, "status", "") == "starting";
        const bool coreReady = pingOk && !coreStarting && JsonGetBool(pingResp, "ok", false);
        if (!coreReady) {
            if (!coreStarting && !IsHanchoRunningForDataDirWide() &&
                (noPrompt || ResolveAutoStartMode() == AutoStartMode::Off)) {
                std::cerr << "Hancho core is not running. Please start it with: Hancho.exe --headless";
                if (HasCustomDataDirectory()) {
                    std::cerr << " --data-dir \"" << WideToUtf8(GetEffectiveDataDirectoryWide()) << "\"";
                }
                std::cerr << std::endl;
                return 1;
            }
            if (!StartCoreHeadless()) return 1;
        }
        // Hide the console window of the GUI client process if present.
        HideOwnConsoleWindow();
        return RunIpmsgDialog();
#endif
    }

    if (subcmd == "quit" || subcmd == "--quit") {
        return RunQuitCommand();
    }

    if (subcmd == "terminal" || subcmd == "--terminal" || subcmd == "term-client") {
        std::cerr << "The WCSP terminal client is now HanchoTerm.exe (next to Hancho.exe)."
                  << std::endl;
        return 1;
    }

    const bool headlessRequested = (subcmd == "headless" || subcmd == "--headless");
    if (subcmd == "gui" || subcmd == "--gui" || headlessRequested) {
        if (headlessRequested) {
            auto instanceLock = platform::CreateInstanceLock(WideToUtf8(GetGuiMutexNameWide()));
            std::string lockError;
            if (!instanceLock || !instanceLock->Acquire(lockError)) {
                std::cout << "Hancho core is already running" << std::endl;
                return 0;
            }
            std::cout << "Hancho headless core started (pipe: "
                      << WideToUtf8(GetPipeNameWide()) << ")" << std::endl;
            return RunCoreHost(instanceLock.get(), false);
        }

        // GUI standalone client launch (doc/obsoleted/design-v3.md §2.3 段階 A, Card 060c):
        // 1. If a dashboard window is already open, bring it to front and exit.
        HWND existingDash = FindDashboardForDataDir();
        if (existingDash && resetConfig) {
            // Close the running dashboard (the core and its jobs keep running), let it
            // write its last config, then delete that config and start a fresh dashboard.
            SendMessageW(existingDash, WM_CLOSE, 1, 0);
            for (int i = 0; i < 100 && IsWindow(existingDash); ++i) Sleep(30);
            if (IsWindow(existingDash)) {
                std::cerr << "Could not close the running dashboard to reset its settings."
                          << std::endl;
                return 1;
            }
            existingDash = nullptr;
        }
        if (existingDash) {
            if (IsIconic(existingDash)) ShowWindow(existingDash, SW_RESTORE);
            else ShowWindow(existingDash, SW_SHOW);
            SetForegroundWindow(existingDash);
            return 0;
        }
        if (resetConfig) {
            std::wstring cfgPath;
            if (!DeleteDashboardConfigFile(cfgPath)) {
                std::cerr << "Could not delete " << WideToUtf8(cfgPath) << std::endl;
                return 1;
            }
            std::cout << "Deleted " << WideToUtf8(cfgPath) << std::endl;
        }

        // 2. Check if the Hancho core is running and ready.
        std::string pingResp, pingErr;
        const bool pingOk = SendIpcRequest("{\"action\":\"ping\"}", pingResp, pingErr, false);
        const bool coreStarting = pingOk && JsonGetString(pingResp, "status", "") == "starting";
        const bool coreReady = pingOk && !coreStarting && JsonGetBool(pingResp, "ok", false);

        // 3. If not ready (not running or still starting), start/wait for the headless core.
        if (!coreReady) {
            if (!coreStarting && !IsHanchoRunningForDataDirWide() &&
                (noPrompt || ResolveAutoStartMode() == AutoStartMode::Off)) {
                std::cerr << "Hancho core is not running. Please start it with: Hancho.exe --headless";
                if (HasCustomDataDirectory()) {
                    std::cerr << " --data-dir \"" << WideToUtf8(GetEffectiveDataDirectoryWide()) << "\"";
                }
                std::cerr << std::endl;
                return 1;
            }
            if (!StartCoreHeadless()) {
                return 1;
            }
        }

        // 4. Hide the console window of the GUI client process if present.
        HideOwnConsoleWindow();

        // 5. Run the Win32 GUI Dashboard as an independent IPC client.
        // Jobs continue running in the core when the dashboard window is closed.
#ifdef HANCHO_CORE_ONLY
        std::cerr << "HanchoCore.exe is headless core only; use Hancho.exe gui." << std::endl;
        return 1;
#else
        return RunStandaloneGuiDashboard();
#endif
    }

    // Backward-compatible console commands (prefer hancho-cli.exe)
#ifdef HANCHO_CORE_ONLY
    std::cerr << "HanchoCore.exe is headless core only; use hancho-cli.exe or Hancho.exe." << std::endl;
    return 1;
#else
    return RunCli(args);
#endif
}
