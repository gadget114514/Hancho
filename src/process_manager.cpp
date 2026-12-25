#include "process_manager.h"
#include "nlohmann/json.hpp"
#include "win_command.h"
#include <sstream>
#include <algorithm>
#include <chrono>
#include <regex>

namespace pc {

// CreateProcessW resolves a relative program path such as build\Release\app.exe against the
// current directory of *this* process, not lpCurrentDirectory. Rewrite such a path to an
// absolute one under the job's working directory when the file exists there.
static std::wstring AnchorRelativeProgram(const std::wstring& cmd, const std::wstring& cwd) {
    if (cwd.empty() || cmd.empty()) return cmd;
    const bool quoted = cmd[0] == L'"';
    size_t progEnd = std::wstring::npos;
    std::wstring prog;
    if (quoted) {
        progEnd = cmd.find(L'"', 1);
        if (progEnd == std::wstring::npos) return cmd;
        prog = cmd.substr(1, progEnd - 1);
        ++progEnd;  // past the closing quote
    } else {
        progEnd = cmd.find_first_of(L" \t");
        prog = (progEnd == std::wstring::npos) ? cmd : cmd.substr(0, progEnd);
    }
    if (prog.find_first_of(L"\\/") == std::wstring::npos) return cmd;  // bare name: PATH search
    if (prog.size() >= 2 && prog[1] == L':') return cmd;                // drive-qualified
    if (prog[0] == L'\\' || prog[0] == L'/') return cmd;                // rooted / UNC
    std::wstring candidate = cwd;
    if (candidate.back() != L'\\' && candidate.back() != L'/') candidate += L'\\';
    candidate += prog;
    for (wchar_t& ch : candidate) {
        if (ch == L'/') ch = L'\\';
    }
    DWORD attrs = GetFileAttributesW(candidate.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        const std::wstring withExe = candidate + L".exe";
        attrs = GetFileAttributesW(withExe.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) return cmd;
        candidate = withExe;
    }
    const std::wstring rest = (progEnd == std::wstring::npos) ? L"" : cmd.substr(progEnd);
    return L"\"" + candidate + L"\"" + rest;
}

static std::wstring ResolveCommandLineForWin32(const std::string& rawCmdUtf8, const std::wstring& cwd) {
    std::wstring cmd = Utf8ToWide(rawCmdUtf8);
    size_t start = cmd.find_first_not_of(L" \t");
    if (start == std::wstring::npos) return L"";
    cmd = AnchorRelativeProgram(cmd.substr(start), cwd);
    // npm shims (claude.cmd, opencode.cmd) cannot be started by CreateProcess directly.
    cmd = WinCommandLineForCreate(cmd);

    std::wstring prog;
    if (cmd[0] == L'"') {
        size_t endQuote = cmd.find(L'"', 1);
        if (endQuote != std::wstring::npos) {
            prog = cmd.substr(1, endQuote - 1);
        } else {
            prog = cmd.substr(1);
        }
    } else {
        size_t space = cmd.find_first_of(L" \t");
        prog = (space == std::wstring::npos) ? cmd : cmd.substr(0, space);
    }

    auto endsWithCI = [](const std::wstring& s, const std::wstring& suffix) {
        if (s.size() < suffix.size()) return false;
        return _wcsicmp(s.c_str() + s.size() - suffix.size(), suffix.c_str()) == 0;
    };

    auto getCmdExePath = []() -> std::wstring {
        wchar_t path[MAX_PATH] = {};
        ExpandEnvironmentStringsW(L"%SystemRoot%\\System32\\cmd.exe", path, MAX_PATH);
        return path;
    };

    if (endsWithCI(prog, L".cmd") || endsWithCI(prog, L".bat")) {
        return getCmdExePath() + L" /d /s /c \"" + cmd + L"\"";
    }

    if (!endsWithCI(prog, L".exe")) {
        wchar_t foundBuf[MAX_PATH] = {};
        if (SearchPathW(nullptr, prog.c_str(), L".exe", MAX_PATH, foundBuf, nullptr) == 0) {
            if (SearchPathW(nullptr, prog.c_str(), L".cmd", MAX_PATH, foundBuf, nullptr) > 0 ||
                SearchPathW(nullptr, prog.c_str(), L".bat", MAX_PATH, foundBuf, nullptr) > 0) {
                return getCmdExePath() + L" /d /s /c \"" + cmd + L"\"";
            }
        }
    }

    return cmd;
}

static std::vector<wchar_t> BuildChildEnvironment(const std::wstring& cwd, const std::map<std::string, std::string>& extra) {    std::vector<wchar_t> block;
    auto append = [&block](const std::wstring& entry) {
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back(L'\0');
    };

    auto isOverridden = [&extra](const std::wstring& key) {
        std::string k = WideToUtf8(key);
        for (const auto& kv : extra) {
            if (_stricmp(kv.first.c_str(), k.c_str()) == 0) return true;
        }
        return false;
    };

    LPWCH env = GetEnvironmentStringsW();
    if (env) {
        for (LPWCH p = env; *p; ) {
            std::wstring entry(p);
            p += entry.size() + 1;
            if (entry[0] != L'=') {
                size_t eq = entry.find(L'=');
                std::wstring key = (eq == std::wstring::npos) ? entry : entry.substr(0, eq);
                if (_wcsicmp(key.c_str(), L"PWD") == 0 ||
                    _wcsicmp(key.c_str(), L"OLDPWD") == 0 ||
                    _wcsicmp(key.c_str(), L"INIT_CWD") == 0) {
                    continue;
                }
                if (isOverridden(key)) {
                    continue;
                }
                // Job-only variables belong to the job that owns this child. If one is still in
                // the core's own environment (a core started from a worker shell, or a build that
                // predates ClearJobEnvironment), never pass it down: the profiles below add the
                // values this child actually needs.
                if (IsJobEnvironmentName(WideToUtf8(key))) {
                    continue;
                }
            }
            append(entry);
        }
        FreeEnvironmentStringsW(env);
    }

    if (!cwd.empty()) {
        append(L"PWD=" + cwd);
        append(L"INIT_CWD=" + cwd);
    }

    for (const auto& kv : extra) {
        append(Utf8ToWide(kv.first) + L"=" + Utf8ToWide(kv.second));
    }

    block.push_back(L'\0');
    return block;
}

static std::wstring MakeEventPipeName() {
    static std::atomic<uint64_t> counter{0};
    return L"\\\\.\\pipe\\HanchoEvent_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
           std::to_wstring(GetNowTickMs()) + L"_" + std::to_wstring(counter.fetch_add(1));
}

static HANDLE CreateEventPipeServer(const std::wstring& name) {
    return CreateNamedPipeW(name.c_str(),
                            PIPE_ACCESS_INBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
                            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                            1, 64 * 1024, 64 * 1024, 0, nullptr);
}

// Each worker thread holds a reference to its process, so the last one to finish runs the destructor
// itself. A thread that joins itself throws "resource deadlock would occur" and aborts the program;
// it is about to end anyway, so let it go instead.
static void EndProcessThread(std::thread& thread, bool cancelIo) {
    if (!thread.joinable()) return;
    if (thread.get_id() == std::this_thread::get_id()) {
        thread.detach();
        return;
    }
    if (cancelIo) CancelSynchronousIo(thread.native_handle());
    thread.join();
}

ProcessManager::ManagedProcess::~ManagedProcess() {
    if (hStdinWrite) {
        CloseHandle(hStdinWrite);
        hStdinWrite = nullptr;
    }
    eventPipeStop = true;
    EndProcessThread(eventPipeThread, true);
    eventTracker.store(nullptr);
    if (hEventPipe) {
        CloseHandle(hEventPipe);
        hEventPipe = nullptr;
    }
    // A read blocked on a pipe whose write end escaped the Job (breakaway or a
    // concurrent process) never sees EOF. Cancel it before joining so removal and
    // shutdown do not hang on that unrelated process.
    EndProcessThread(readerThread, true);
    if (hStdoutRead) {
        CloseHandle(hStdoutRead);
        hStdoutRead = nullptr;
    }
    if (isBatch) {
        batchCancelRequested.store(true);
        {
            std::lock_guard<std::mutex> lock(batchChildrenMutex);
            for (auto& t : batchActiveTrees) {
                if (t) t->Kill(1);
            }
            batchActiveTrees.clear();
        }
        EndProcessThread(batchThread, false);
    }
    if (hThread) {
        CloseHandle(hThread);
        hThread = nullptr;
    }
    if (tree) {
        // Closing a job with KILL_ON_JOB_CLOSE terminates the tree; keep that
        // behaviour by killing explicitly before releasing the boundary object.
        tree->Kill(1);
        tree.reset();
    }
    if (hProcess) {
        CloseHandle(hProcess);
        hProcess = nullptr;
    }
}

ProcessManager::ProcessManager() {
    LoadState();
    {
        std::string content = ReadFileUtf8Wide(PathJoinWide(GetEffectiveDataDirectoryWide(), L"config.json"));
        nlohmann::json cfg = nlohmann::json::parse(content, nullptr, false);
        if (cfg.is_object() && cfg.contains("process_metrics_interval_ms") &&
            cfg["process_metrics_interval_ms"].is_number_integer()) {
            SetMetricsIntervalMs(static_cast<int>(cfg["process_metrics_interval_ms"].get<int64_t>()));
        }
    }
    // If the monitor loop throws, log it and restart it: exit detection and timeouts must keep working.
    monitorThread_ = std::thread([this] {
        while (!stopMonitor_) {
            try {
                MonitorThreadFunc();
                return;
            } catch (const std::exception& e) {
                WriteAuditLog("CRASH_GUARD", std::string("Monitor thread exception: ") + e.what());
            } catch (...) {
                WriteAuditLog("CRASH_GUARD", "Monitor thread exception: unknown");
            }
            Sleep(200);
        }
    });
}

ProcessManager::~ProcessManager() {
    stopMonitor_ = true;
    monitorCv_.notify_all();
    if (monitorThread_.joinable()) {
        monitorThread_.join();
    }
    KillAllRunning();
    SaveState();
    std::lock_guard<std::mutex> lock(mutex_);
    processes_.clear();
}

int ProcessManager::StartProcess(const StartProcessRequest& req, std::string& outError) {
    const bool isBatch = !req.batch.empty();
    if (!isBatch && req.commandLine.empty()) {
        outError = "Command line cannot be empty.";
        return -1;
    }

    std::wstring cwdWide = ResolveAbsolutePathWide(Utf8ToWide(req.workingDir));
    const wchar_t* cwdPtr = cwdWide.c_str();

    std::wstring resolvedCmd;
    if (!isBatch) {
        resolvedCmd = ResolveCommandLineForWin32(req.commandLine, cwdWide);
        if (resolvedCmd.empty()) {
            outError = "Failed to resolve command line.";
            return -1;
        }
    }

    // HANCHO_EVENT_PIPE: a per-process named pipe that the CLI (or a wrapper) can write
    // hancho.event/1 lines to. Only pipe-mode workers with streaming get one.
    std::map<std::string, std::string> childEnvVars = req.env;
    childEnvVars["HANCHO_ACTIVE"] = "1";
    std::wstring eventPipeName;
    HANDLE hEventPipe = nullptr;
    if (!isBatch && req.mode == ExecMode::Pipe && (req.jsonStream || !req.agentType.empty()) &&
        req.env.find("HANCHO_EVENT_PIPE") == req.env.end()) {
        eventPipeName = MakeEventPipeName();
        hEventPipe = CreateEventPipeServer(eventPipeName);
        if (hEventPipe) {
            childEnvVars["HANCHO_EVENT_PIPE"] = WideToUtf8(eventPipeName);
        } else {
            eventPipeName.clear();
        }
    }
    std::vector<wchar_t> childEnv;
    if (!isBatch) {
        childEnv = BuildChildEnvironment(cwdWide, childEnvVars);
    }

    auto proc = std::make_shared<ManagedProcess>();
    if (!isBatch) {
        proc->tree = platform::CreateProcessTree();
        if (!proc->tree) {
            if (hEventPipe) CloseHandle(hEventPipe);
            outError = "Failed to create the process tree boundary.";
            return -1;
        }
    }
    proc->isBatch = isBatch;
    if (isBatch) {
        proc->batchItems = req.batch;
        proc->batchMaxConcurrency = req.batchMaxConcurrency > 0 ? req.batchMaxConcurrency : 4;
        proc->batchFailFast = req.batchFailFast;
        proc->batchEnv = childEnvVars;
    }
    proc->hEventPipe = hEventPipe;
    proc->eventPipeName = eventPipeName;
    if (proc->hEventPipe) {
        proc->eventPipeThread = std::thread([proc] { EventPipeThreadFunc(proc); });
    }
    proc->commandLine = !req.commandLine.empty()
        ? req.commandLine
        : ("batch(" + std::to_string(req.batch.size()) + " commands)");
    proc->workingDir = WideToUtf8(cwdWide);
    proc->mode = req.mode;
    proc->timeoutSec = req.timeoutSec;
    proc->idleTimeoutSec = req.idleTimeoutSec;
    proc->idleCpuSec = req.idleCpuSec;
    proc->idleFirstEventSec = req.idleFirstEventSec;
    proc->jobKey = req.jobKey;
    proc->jobId = req.jobId;
    proc->attemptN = req.attemptN;
    proc->estimatedEndTimeStr = req.estimatedEndTimeStr;

    uint64_t now = GetNowTickMs();
     proc->startTimeStr = GetCurrentTimestampStr();
     proc->startEpochSec = GetNowEpochSec();
    proc->startTickMs = now;
    proc->lastOutputTickMs = now;
    proc->lastCpuActivityTickMs = now;

    if (isBatch) {
        // Batch children are launched by BatchThreadFunc after proc->id and log paths are assigned.
    } else {
        PROCESS_INFORMATION pi = {};
        BOOL created = FALSE;
        DWORD lastErr = 0;

        std::vector<wchar_t> cmdMutable(resolvedCmd.begin(), resolvedCmd.end());
        cmdMutable.push_back(L'\0');

        if (req.mode == ExecMode::Pipe) {
            SECURITY_ATTRIBUTES sa = {};
            sa.nLength = sizeof(SECURITY_ATTRIBUTES);
            sa.bInheritHandle = TRUE;

            HANDLE hChildStdinRead = nullptr;
            HANDLE hChildStdoutWrite = nullptr;

            if (!CreatePipe(&hChildStdinRead, &proc->hStdinWrite, &sa, 0) ||
                !CreatePipe(&proc->hStdoutRead, &hChildStdoutWrite, &sa, 0)) {
                outError = "Failed to create anonymous pipes.";
                return -1;
            }

            SetHandleInformation(proc->hStdinWrite, HANDLE_FLAG_INHERIT, 0);
            SetHandleInformation(proc->hStdoutRead, HANDLE_FLAG_INHERIT, 0);

            // Restrict inheritance to the two pipe ends the child needs. CreateProcessW
            // without a handle list hands every inheritable handle in this process to the
            // child; a concurrent StartProcess call can then inherit another process's
            // stdout write end, which blocks that process's reader until the unrelated
            // child exits.
            HANDLE inheritHandles[2] = { hChildStdinRead, hChildStdoutWrite };
            SIZE_T attributeBytes = 0;
            InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
            PPROC_THREAD_ATTRIBUTE_LIST attributes = nullptr;
            if (attributeBytes > 0) {
                attributes = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(
                    HeapAlloc(GetProcessHeap(), 0, attributeBytes));
            }
            bool attributesInitialized = false;
            DWORD attributeError = 0;
            if (!attributes) {
                attributeError = GetLastError();
                if (attributeError == 0) attributeError = ERROR_NOT_ENOUGH_MEMORY;
            } else if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributeBytes)) {
                attributeError = GetLastError();
            } else {
                attributesInitialized = true;
                if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                               inheritHandles, sizeof(inheritHandles),
                                               nullptr, nullptr)) {
                    attributeError = GetLastError();
                }
            }
            if (attributeError != 0) {
                if (attributesInitialized) DeleteProcThreadAttributeList(attributes);
                if (attributes) HeapFree(GetProcessHeap(), 0, attributes);
                CloseHandle(hChildStdinRead);
                CloseHandle(hChildStdoutWrite);
                outError = "Failed to restrict inherited handles (Win32 error " +
                           std::to_string(attributeError) + ")";
                return -1;
            }

            STARTUPINFOEXW siEx = {};
            siEx.StartupInfo.cb = sizeof(STARTUPINFOEXW);
            siEx.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
            siEx.StartupInfo.wShowWindow = SW_HIDE;
            siEx.StartupInfo.hStdInput = hChildStdinRead;
            siEx.StartupInfo.hStdOutput = hChildStdoutWrite;
            siEx.StartupInfo.hStdError = hChildStdoutWrite;
            siEx.lpAttributeList = attributes;

            created = CreateProcessW(
                nullptr,
                cmdMutable.data(),
                nullptr,
                nullptr,
                TRUE,
                CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT |
                    EXTENDED_STARTUPINFO_PRESENT,
                childEnv.data(),
                cwdPtr,
                &siEx.StartupInfo,
                &pi
            );
            lastErr = GetLastError();

            DeleteProcThreadAttributeList(attributes);
            HeapFree(GetProcessHeap(), 0, attributes);
            CloseHandle(hChildStdinRead);
            CloseHandle(hChildStdoutWrite);

        } else { // ExecMode::Console
            STARTUPINFOW si = {};
            si.cb = sizeof(STARTUPINFOW);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_SHOW;

            created = CreateProcessW(
                nullptr,
                cmdMutable.data(),
                nullptr,
                nullptr,
                FALSE,
                CREATE_NEW_CONSOLE | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                childEnv.data(),
                cwdPtr,
                &si,
                &pi
            );
            lastErr = GetLastError();
        }

        if (!created) {
            outError = "CreateProcessW failed (Win32 error " + std::to_string(lastErr) + ") for command: " + req.commandLine;
            return -1;
        }

        if (req.mode == ExecMode::Pipe && !req.openStdin && proc->hStdinWrite) {
            CloseHandle(proc->hStdinWrite);
            proc->hStdinWrite = nullptr;
        }

        if (proc->tree) {
            std::string attachError;
            proc->tree->Attach(pi.dwProcessId, attachError);
        }
        ResumeThread(pi.hThread);

        proc->hProcess = pi.hProcess;
        proc->hThread = pi.hThread;
        proc->rootPid = pi.dwProcessId;
        proc->treeProcessCount = 1;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        proc->id = nextId_++;
        if (req.name.empty()) {
            proc->name = "proc-" + std::to_string(proc->id);
        } else {
            proc->name = req.name;
        }

        std::string safeName = SanitizeFileNameComponent(proc->name);
        std::string fileTs = GetFileTimestampStr();
        std::wstring logsDirW = GetLogsDirectoryWide();

        if (!req.logFile.empty()) {
            proc->logFilePathWide = Utf8ToWide(req.logFile);
            proc->logFilePath = req.logFile;
        } else {
            proc->logFilePathWide = logsDirW + L"\\proc_" + std::to_wstring(proc->id) + L"_" + Utf8ToWide(safeName) + L"_" + Utf8ToWide(fileTs) + L".log";
            proc->logFilePath = WideToUtf8(proc->logFilePathWide);
        }

        proc->defaultDoneFilePathWide = logsDirW + L"\\proc_" + std::to_wstring(proc->id) + L".done";
        if (!req.doneFile.empty()) {
            proc->doneFilePathWide = Utf8ToWide(req.doneFile);
            proc->doneFilePath = req.doneFile;
        } else {
            proc->doneFilePathWide = proc->defaultDoneFilePathWide;
            proc->doneFilePath = WideToUtf8(proc->doneFilePathWide);
        }

        // Ensure any stale completion marker files do NOT exist while the process is running
        DeleteFileW(proc->defaultDoneFilePathWide.c_str());
        if (proc->doneFilePathWide != proc->defaultDoneFilePathWide) {
            DeleteFileW(proc->doneFilePathWide.c_str());
        }

        std::string detectedAgent = req.agentType;
        if (detectedAgent.empty() || detectedAgent == "auto") {
            detectedAgent = DetectAgentType(proc->commandLine, proc->name);
        }
        proc->agentType = detectedAgent;
        proc->jsonStream = req.jsonStream || (!detectedAgent.empty()) || (proc->idleFirstEventSec > 0);
        proc->supervisorNotes = req.supervisorNotes;
        proc->supervisorGoal = req.supervisorGoal;

        if (proc->jsonStream) {
            std::wstring streamPathW = logsDirW + L"\\proc_" + std::to_wstring(proc->id) + L"_" + Utf8ToWide(safeName) + L"_stream.jsonl";
            proc->streamTracker = std::make_unique<LlmStreamTracker>();
            std::string defaultModel;
            {
                const std::string& cl = proc->commandLine;
                size_t pos = std::string::npos;
                size_t optLen = 0;
                pos = cl.find("--model");
                if (pos != std::string::npos) {
                    optLen = 7;
                } else {
                    size_t p = 0;
                    while (true) {
                        size_t found = cl.find("-m", p);
                        if (found == std::string::npos) break;
                        bool boundaryBefore = (found == 0) || std::isspace(static_cast<unsigned char>(cl[found - 1])) ||
                                             cl[found - 1] == '"' || cl[found - 1] == '\'';
                        size_t afterOpt = found + 2;
                        bool boundaryAfter = (afterOpt >= cl.size()) || std::isspace(static_cast<unsigned char>(cl[afterOpt])) ||
                                            cl[afterOpt] == '=' || cl[afterOpt] == '"' || cl[afterOpt] == '\'';
                        if (boundaryBefore && boundaryAfter) {
                            pos = found;
                            optLen = 2;
                            break;
                        }
                        p = found + 2;
                    }
                }
                if (pos != std::string::npos) {
                    size_t after = pos + optLen;
                    while (after < cl.size() && (cl[after] == ' ' || cl[after] == '=' || cl[after] == '"' || cl[after] == '\'')) after++;
                    size_t end = after;
                    while (end < cl.size() && cl[end] != ' ' && cl[end] != '"' && cl[end] != '\'') end++;
                    if (end > after) defaultModel = cl.substr(after, end - after);
                }
            }
            proc->streamTracker->Init(proc->id, proc->agentType, WideToUtf8(streamPathW), proc->supervisorNotes,
                                      proc->supervisorGoal, defaultModel,
                                      proc->jobId > 0 ? std::to_string(proc->jobId) : std::string(),
                                      proc->attemptN);
            proc->streamTracker->SetUsageContext(req.usageRole, req.usageCardId);
            std::weak_ptr<ManagedProcess> weakProc = proc;
            proc->streamTracker->SetOnNormalizedEventCallback([weakProc]() {
                auto sp = weakProc.lock();
                if (sp) {
                    sp->firstEventReceived.store(true);
                    sp->lastOutputTickMs = GetNowTickMs();
                }
            });
            proc->eventTracker.store(proc->streamTracker.get());
        }

        {
            std::ostringstream hdr;
            hdr << "================================================================================\r\n"
                << "Hancho Process Log\r\n"
                << "ID          : #" << proc->id << "\r\n"
                << "Name        : " << proc->name << "\r\n"
                << "Command     : " << proc->commandLine << "\r\n"
                << "Working Dir : " << (proc->workingDir.empty() ? "(default)" : proc->workingDir) << "\r\n"
                << "Mode        : " << ExecModeToString(proc->mode) << "\r\n"
                << "Root PID    : " << proc->rootPid << "\r\n"
                << "Start Time  : " << proc->startTimeStr << "\r\n"
                << "Log File    : " << proc->logFilePath << "\r\n"
                << "Done File   : " << proc->doneFilePath << "\r\n"
                << "================================================================================\r\n\r\n";

            std::string earlyClean;
            {
                std::lock_guard<std::mutex> outLock(proc->outputMutex);
                earlyClean = proc->cleanOutput;
            }
            AppendToLogFileWide(proc->logFilePathWide, hdr.str() + earlyClean);
        }

        WriteAuditLog("PROCESS_START",
                      "Started #" + std::to_string(proc->id) + " [" + proc->name + "] PID=" + std::to_string(proc->rootPid) +
                      " Mode=" + ExecModeToString(proc->mode) + " Cmd=\"" + proc->commandLine +
                      "\" Log=\"" + proc->logFilePath + "\" DoneFile=\"" + proc->doneFilePath + "\"");

        if (proc->isBatch) {
            proc->batchThread = std::thread([this, proc] {
                try {
                    BatchThreadFunc(proc);
                } catch (const std::exception& e) {
                    WriteAuditLog("CRASH_GUARD", "Batch thread exception (#" + std::to_string(proc->id) + "): " + e.what());
                } catch (...) {
                    WriteAuditLog("CRASH_GUARD", "Batch thread exception (#" + std::to_string(proc->id) + "): unknown");
                }
            });
        } else if (proc->mode == ExecMode::Console) {
            std::lock_guard<std::mutex> outLock(proc->outputMutex);
            std::string msg = "[Hancho] Started in separate Console Window (PID " + std::to_string(proc->rootPid) + ")\n"
                              "Command: " + proc->commandLine + "\n";
            proc->rawOutput = msg;
            proc->cleanOutput = msg;
            proc->lastLinePreview = "Running in separate Console window (PID " + std::to_string(proc->rootPid) + ")";
            proc->outputVersion++;
            proc->stateCv.notify_all();
            AppendToLogFileWide(proc->logFilePathWide, msg);
        } else if (proc->mode == ExecMode::Pipe && proc->hStdoutRead) {
            proc->readerThread = std::thread([this, proc] {
                try {
                    ReaderThreadFunc(proc);
                } catch (const std::exception& e) {
                    WriteAuditLog("CRASH_GUARD", "Reader thread exception (#" + std::to_string(proc->id) + "): " + e.what());
                } catch (...) {
                    WriteAuditLog("CRASH_GUARD", "Reader thread exception (#" + std::to_string(proc->id) + "): unknown");
                }
                proc->readerFinished.store(true);
                {
                    std::lock_guard<std::mutex> outLock(proc->outputMutex);
                    proc->stateCv.notify_all();
                }
            });
        }

        processes_.push_back(proc);
        activeProcessIds_.insert(proc->id);
        stateRev_.fetch_add(1);
    }
    monitorCv_.notify_all();
    SaveState();
    return proc->id;
}

void ProcessManager::EventPipeThreadFunc(std::shared_ptr<ManagedProcess> proc) {
    if (!proc || !proc->hEventPipe) return;
    std::string buffer;
    std::vector<std::string> backlog;

    auto flushBacklog = [&](LlmStreamTracker* tracker) {
        if (!tracker || backlog.empty()) return;
        for (const auto& line : backlog) tracker->IngestExternalEventLine(line);
        backlog.clear();
    };

    while (!proc->eventPipeStop.load()) {
        LlmStreamTracker* tracker = proc->eventTracker.load();
        flushBacklog(tracker);

        if (!proc->eventPipeConnected) {
            BOOL ok = ConnectNamedPipe(proc->hEventPipe, nullptr);
            DWORD err = ok ? ERROR_SUCCESS : GetLastError();
            if (ok || err == ERROR_PIPE_CONNECTED) {
                proc->eventPipeConnected = true;
            } else {
                if (proc->eventPipeStop.load()) break;
                Sleep(20);
                continue;
            }
        }

        char chunk[4096];
        DWORD bytesRead = 0;
        if (!ReadFile(proc->hEventPipe, chunk, sizeof(chunk), &bytesRead, nullptr) || bytesRead == 0) {
            DisconnectNamedPipe(proc->hEventPipe);
            proc->eventPipeConnected = false;
            if (proc->eventPipeStop.load()) break;
            continue;
        }
        buffer.append(chunk, bytesRead);
        size_t pos;
        while ((pos = buffer.find('\n')) != std::string::npos) {
            std::string line = buffer.substr(0, pos);
            buffer.erase(0, pos + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            tracker = proc->eventTracker.load();
            if (tracker) {
                flushBacklog(tracker);
                tracker->IngestExternalEventLine(line);
            } else if (backlog.size() < 1000) {
                backlog.push_back(std::move(line));
            }
        }
        constexpr size_t kMaxEventPipeBuffer = 1024 * 1024;
        if (buffer.size() > kMaxEventPipeBuffer) buffer.clear();
    }
}

void ProcessManager::ReaderThreadFunc(std::shared_ptr<ManagedProcess> proc) {
    char buffer[4096];
    DWORD bytesRead = 0;
    if (!proc->logFilePathWide.empty()) {
        proc->logAppender.Open(proc->logFilePathWide);
    }
    while (proc->hStdoutRead) {
        BOOL ok = ReadFile(proc->hStdoutRead, buffer, sizeof(buffer), &bytesRead, nullptr);
        if (!ok || bytesRead == 0) {
            break;
        }
        uint64_t now = GetNowTickMs();
        if (!proc->jsonStream) {
            proc->lastOutputTickMs = now;
        }

        std::string chunk(buffer, bytesRead);
        std::string cleanChunk = StripAnsiCodes(chunk);

        {
            std::lock_guard<std::mutex> outLock(proc->outputMutex);
            proc->rawOutput.append(chunk);
            proc->cleanOutput.append(cleanChunk);
            proc->totalBytesRead += bytesRead;
            proc->outputVersion++;

            // Trim with hysteresis: allow 512 KiB of growth past the cap before shifting once.
            constexpr size_t kMaxLogBytes = 2 * 1024 * 1024;
            constexpr size_t kTrimHighWater = kMaxLogBytes + 512 * 1024;
            if (proc->cleanOutput.size() > kTrimHighWater) {
                const size_t drop = proc->cleanOutput.size() - kMaxLogBytes;
                proc->cleanOutput.erase(0, drop);
                proc->cleanOutputDroppedBytes += drop;
                proc->cleanOutputGeneration++;
            }
            if (proc->rawOutput.size() > kTrimHighWater) {
                proc->rawOutput.erase(0, proc->rawOutput.size() - kMaxLogBytes);
            }

            std::string preview = GetLastNonEmptyLine(proc->cleanOutput);
            if (!preview.empty()) {
                proc->lastLinePreview = preview;
            }
            proc->stateCv.notify_all();
        }
        if (!proc->logFilePathWide.empty() && !cleanChunk.empty()) {
            if (!proc->logAppender.IsOpen()) proc->logAppender.Open(proc->logFilePathWide);
            if (!proc->logAppender.Append(cleanChunk)) {
                AppendToLogFileWide(proc->logFilePathWide, cleanChunk);
            }
        }
        if (proc->streamTracker && !cleanChunk.empty()) {
            proc->streamTracker->IngestChunk(cleanChunk.data(), cleanChunk.size());
        }
    }
    proc->logAppender.Close();
}

namespace {

std::string BuildBatchOutputTail(const std::string& text) {
    std::string trimmed = text;
    while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r')) {
        trimmed.pop_back();
    }
    if (trimmed.empty()) return "";
    // Keep at most the last 10 lines and at most 1024 bytes.
    constexpr int kMaxLines = 10;
    constexpr size_t kMaxBytes = 1024;
    int lines = 0;
    size_t pos = trimmed.size();
    while (pos > 0) {
        if (trimmed[pos - 1] == '\n') {
            lines++;
            if (lines >= kMaxLines) break;
        }
        pos--;
    }
    std::string tail = trimmed.substr(pos);
    if (tail.size() > kMaxBytes) {
        tail = tail.substr(tail.size() - kMaxBytes);
    }
    return tail;
}

} // namespace

void ProcessManager::BatchThreadFunc(std::shared_ptr<ManagedProcess> proc) {
    const size_t total = proc->batchItems.size();
    std::vector<BatchCommandResult> results(total);
    std::vector<std::string> outputs(total);
    for (size_t i = 0; i < total; ++i) {
        results[i].id = proc->batchItems[i].id;
    }

    const std::wstring cwdWide = ResolveAbsolutePathWide(Utf8ToWide(proc->workingDir));
    const wchar_t* cwdPtr = cwdWide.c_str();
    const size_t workerCount = (std::min)(total, static_cast<size_t>((std::max)(1, proc->batchMaxConcurrency)));

    std::atomic<size_t> nextIndex{0};
    std::atomic<bool> failFastStop{false};

    auto killActiveBatchTrees = [&proc]() {
        std::lock_guard<std::mutex> lock(proc->batchChildrenMutex);
        for (auto& t : proc->batchActiveTrees) {
            if (t) t->Kill(1);
        }
    };

    auto runOne = [&](size_t idx) {
        const BatchCommandSpec& item = proc->batchItems[idx];
        auto shouldSkip = [&]() {
            return proc->batchCancelRequested.load() || failFastStop.load();
        };

        while (proc->suspended.load() && !shouldSkip()) {
            Sleep(20);
        }
        if (shouldSkip()) {
            results[idx].skipped = true;
            results[idx].exitCode = -1;
            results[idx].elapsedMs = 0;
            return;
        }

        const uint64_t t0 = GetNowTickMs();
        std::wstring resolvedCmd = ResolveCommandLineForWin32(item.command, cwdWide);
        if (resolvedCmd.empty()) {
            results[idx].exitCode = -1;
            results[idx].elapsedMs = GetNowTickMs() - t0;
            outputs[idx] = "[Hancho] Failed to resolve command line: " + item.command + "\n";
            results[idx].tail = BuildBatchOutputTail(outputs[idx]);
            if (proc->batchFailFast) {
                failFastStop.store(true);
                killActiveBatchTrees();
            }
            return;
        }

        std::map<std::string, std::string> itemEnvVars = proc->batchEnv;
        itemEnvVars["PC_BATCH_ITEM_ID"] = item.id;
        std::vector<wchar_t> childEnv = BuildChildEnvironment(cwdWide, itemEnvVars);

        SECURITY_ATTRIBUTES sa = {};
        sa.nLength = sizeof(SECURITY_ATTRIBUTES);
        sa.bInheritHandle = TRUE;

        HANDLE hChildStdinRead = nullptr;
        HANDLE hStdinWrite = nullptr;
        HANDLE hStdoutRead = nullptr;
        HANDLE hChildStdoutWrite = nullptr;

        if (!CreatePipe(&hChildStdinRead, &hStdinWrite, &sa, 0) ||
            !CreatePipe(&hStdoutRead, &hChildStdoutWrite, &sa, 0)) {
            if (hChildStdinRead) CloseHandle(hChildStdinRead);
            if (hStdinWrite) CloseHandle(hStdinWrite);
            if (hStdoutRead) CloseHandle(hStdoutRead);
            if (hChildStdoutWrite) CloseHandle(hChildStdoutWrite);
            results[idx].exitCode = -1;
            results[idx].elapsedMs = GetNowTickMs() - t0;
            outputs[idx] = "[Hancho] Failed to create anonymous pipes.\n";
            results[idx].tail = BuildBatchOutputTail(outputs[idx]);
            if (proc->batchFailFast) {
                failFastStop.store(true);
                killActiveBatchTrees();
            }
            return;
        }

        SetHandleInformation(hStdinWrite, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(hStdoutRead, HANDLE_FLAG_INHERIT, 0);

        HANDLE inheritHandles[2] = { hChildStdinRead, hChildStdoutWrite };
        SIZE_T attributeBytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
        PPROC_THREAD_ATTRIBUTE_LIST attributes = nullptr;
        if (attributeBytes > 0) {
            attributes = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(
                HeapAlloc(GetProcessHeap(), 0, attributeBytes));
        }
        bool attributesInitialized = false;
        DWORD attributeError = 0;
        if (!attributes) {
            attributeError = GetLastError();
            if (attributeError == 0) attributeError = ERROR_NOT_ENOUGH_MEMORY;
        } else if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributeBytes)) {
            attributeError = GetLastError();
        } else {
            attributesInitialized = true;
            if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                           inheritHandles, sizeof(inheritHandles),
                                           nullptr, nullptr)) {
                attributeError = GetLastError();
            }
        }
        if (attributeError != 0) {
            if (attributesInitialized) DeleteProcThreadAttributeList(attributes);
            if (attributes) HeapFree(GetProcessHeap(), 0, attributes);
            CloseHandle(hChildStdinRead);
            CloseHandle(hStdinWrite);
            CloseHandle(hStdoutRead);
            CloseHandle(hChildStdoutWrite);
            results[idx].exitCode = -1;
            results[idx].elapsedMs = GetNowTickMs() - t0;
            outputs[idx] = "[Hancho] Failed to restrict inherited handles.\n";
            results[idx].tail = BuildBatchOutputTail(outputs[idx]);
            if (proc->batchFailFast) {
                failFastStop.store(true);
                killActiveBatchTrees();
            }
            return;
        }

        STARTUPINFOEXW siEx = {};
        siEx.StartupInfo.cb = sizeof(STARTUPINFOEXW);
        siEx.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        siEx.StartupInfo.wShowWindow = SW_HIDE;
        siEx.StartupInfo.hStdInput = hChildStdinRead;
        siEx.StartupInfo.hStdOutput = hChildStdoutWrite;
        siEx.StartupInfo.hStdError = hChildStdoutWrite;
        siEx.lpAttributeList = attributes;

        std::vector<wchar_t> cmdMutable(resolvedCmd.begin(), resolvedCmd.end());
        cmdMutable.push_back(L'\0');

        PROCESS_INFORMATION pi = {};
        BOOL created = CreateProcessW(
            nullptr,
            cmdMutable.data(),
            nullptr,
            nullptr,
            TRUE,
            CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT |
                EXTENDED_STARTUPINFO_PRESENT,
            childEnv.data(),
            cwdPtr,
            &siEx.StartupInfo,
            &pi
        );
        DWORD lastErr = GetLastError();

        DeleteProcThreadAttributeList(attributes);
        HeapFree(GetProcessHeap(), 0, attributes);
        CloseHandle(hChildStdinRead);
        CloseHandle(hChildStdoutWrite);
        CloseHandle(hStdinWrite);

        if (!created) {
            CloseHandle(hStdoutRead);
            results[idx].exitCode = -1;
            results[idx].elapsedMs = GetNowTickMs() - t0;
            outputs[idx] = "[Hancho] CreateProcessW failed (Win32 error " + std::to_string(lastErr) +
                           ") for command: " + item.command + "\n";
            results[idx].tail = BuildBatchOutputTail(outputs[idx]);
            if (proc->batchFailFast) {
                failFastStop.store(true);
                killActiveBatchTrees();
            }
            return;
        }

        std::shared_ptr<platform::IProcessTree> childTree(platform::CreateProcessTree().release());
        if (childTree) {
            std::string attachErr;
            childTree->Attach(pi.dwProcessId, attachErr);
            {
                std::lock_guard<std::mutex> lock(proc->batchChildrenMutex);
                proc->batchActiveTrees.push_back(childTree);
            }
            if (shouldSkip()) {
                childTree->Kill(1);
            } else if (proc->suspended.load()) {
                std::string suspErr;
                childTree->Suspend(suspErr);
            }
        }

        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);

        std::atomic<bool> readerDone{false};
        std::string captured;
        constexpr size_t kMaxCaptureBytes = 4 * 1024 * 1024;
        std::thread reader([hStdoutRead, &captured, &readerDone, &proc]() {
            char buf[4096];
            DWORD bytesRead = 0;
            while (ReadFile(hStdoutRead, buf, sizeof(buf), &bytesRead, nullptr) && bytesRead > 0) {
                proc->lastOutputTickMs = GetNowTickMs();
                if (captured.size() < kMaxCaptureBytes) {
                    const size_t avail = kMaxCaptureBytes - captured.size();
                    const size_t take = (std::min)(avail, static_cast<size_t>(bytesRead));
                    captured.append(buf, take);
                }
            }
            readerDone.store(true);
        });

        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);

        if (childTree) {
            childTree->Kill(0);
            std::lock_guard<std::mutex> lock(proc->batchChildrenMutex);
            auto& v = proc->batchActiveTrees;
            v.erase(std::remove(v.begin(), v.end(), childTree), v.end());
        }

        constexpr uint64_t kFinalDrainMs = 200;
        const uint64_t drainDeadline = GetNowTickMs() + kFinalDrainMs;
        while (!readerDone.load() && GetNowTickMs() < drainDeadline) {
            Sleep(5);
        }
        if (!readerDone.load()) {
            CancelSynchronousIo(reader.native_handle());
        }
        if (reader.joinable()) reader.join();
        CloseHandle(hStdoutRead);

        outputs[idx] = StripAnsiCodes(captured);
        results[idx].exitCode = static_cast<int>(code);
        results[idx].elapsedMs = GetNowTickMs() - t0;
        results[idx].tail = BuildBatchOutputTail(outputs[idx]);

        if (code != 0 && proc->batchFailFast) {
            failFastStop.store(true);
            killActiveBatchTrees();
        }
    };

    auto workerLoop = [&]() {
        while (true) {
            size_t idx = nextIndex.fetch_add(1);
            if (idx >= total) break;
            runOne(idx);
        }
    };

    if (workerCount <= 1) {
        workerLoop();
    } else {
        std::vector<std::thread> threads;
        threads.reserve(workerCount);
        for (size_t w = 0; w < workerCount; ++w) {
            threads.emplace_back(workerLoop);
        }
        for (auto& th : threads) {
            if (th.joinable()) th.join();
        }
    }

    // Assemble labelled, non-interleaved sections in original batch order.
    std::ostringstream logSections;
    bool allOk = true;
    int aggCode = 0;
    for (size_t i = 0; i < total; ++i) {
        const auto& r = results[i];
        if (r.skipped) {
            allOk = false;
            if (aggCode == 0) aggCode = 1;
            logSections << "=== [batch: " << r.id << "] skipped ===\r\n"
                        << "=== [/batch: " << r.id << "] ===\r\n\r\n";
        } else {
            if (r.exitCode != 0) {
                allOk = false;
                if (aggCode == 0) aggCode = (r.exitCode > 0 ? r.exitCode : 1);
            }
            logSections << "=== [batch: " << r.id << "] exit=" << r.exitCode
                        << " elapsed=" << r.elapsedMs << "ms ===\r\n";
            if (!outputs[i].empty()) {
                logSections << outputs[i];
                if (outputs[i].back() != '\n') logSections << "\r\n";
            }
            logSections << "=== [/batch: " << r.id << "] ===\r\n\r\n";
        }
    }

    const std::string assembledLog = logSections.str();
    {
        std::lock_guard<std::mutex> outLock(proc->outputMutex);
        proc->batchResults = results;
        proc->rawOutput += assembledLog;
        proc->cleanOutput += assembledLog;
        proc->totalBytesRead += assembledLog.size();
        proc->lastLinePreview = allOk
            ? ("Batch completed (" + std::to_string(total) + " commands ok)")
            : ("Batch failed (exit " + std::to_string(aggCode) + ")");
        proc->outputVersion++;
        proc->stateCv.notify_all();
    }
    if (!proc->logFilePathWide.empty() && !assembledLog.empty()) {
        AppendToLogFileWide(proc->logFilePathWide, assembledLog);
    }

    const ProcState finalSt = allOk ? ProcState::Completed : ProcState::Failed;
    ProcState expected = ProcState::Running;
    if (!proc->state.compare_exchange_strong(expected, finalSt)) {
        // Already terminated by KillProcess / TimedOut / IdleTimedOut.
        return;
    }

    const uint64_t now = GetNowTickMs();
    proc->exitCode = static_cast<DWORD>(aggCode);
    proc->endTickMs = now;
    proc->treeProcessCount = 0;
    proc->treeMemoryBytes = 0;

    uint64_t elapsedMs = (now >= proc->startTickMs) ? (now - proc->startTickMs) : 0;
    uint64_t pausedMs = proc->suspendedTotalMs.load();
    if (proc->suspended.load()) {
        const uint64_t suspendStart = proc->suspendStartTickMs.load();
        if (suspendStart > 0 && now > suspendStart) pausedMs += now - suspendStart;
    }
    if (elapsedMs > pausedMs) elapsedMs -= pausedMs; else elapsedMs = 0;
    const std::string endTimeStr = GetCurrentTimestampStr();
    proc->endTimeStr = endTimeStr;
    proc->endEpochSec = GetNowEpochSec();
    proc->restoredElapsedMs = elapsedMs;

    if (!proc->logFilePathWide.empty()) {
        std::ostringstream ftr;
        ftr << "\r\n================================================================================\r\n"
            << "[Hancho] Process Exited (" << ProcStateToString(finalSt) << ")\r\n"
            << "Exit Code   : " << aggCode << "\r\n"
            << "End Time    : " << endTimeStr << "\r\n"
            << "Uptime      : " << FormatUptimeHMS(elapsedMs) << " (" << FormatDurationSec(elapsedMs) << ")\r\n"
            << "Done File   : " << proc->doneFilePath << "\r\n"
            << "================================================================================\r\n";
        AppendToLogFileWide(proc->logFilePathWide, ftr.str());
    }

    WriteDoneFile(*proc, finalSt, static_cast<DWORD>(aggCode), endTimeStr, elapsedMs, "Batch completed");
    WriteAuditLog("PROCESS_EXIT",
                  "Process #" + std::to_string(proc->id) + " [" + proc->name + "] batch exited with code " +
                  std::to_string(aggCode) + " Uptime=" + FormatUptimeHMS(elapsedMs) +
                  " DoneFile=\"" + proc->doneFilePath + "\"");
    NotifyProcessFinished(*proc, aggCode, ProcStateToString(finalSt));
    SaveState();
}

void ProcessManager::UpdateJobMetrics(ManagedProcess& proc) {
    if (!proc.tree) return;

    platform::ProcessMetrics metrics;
    if (!proc.tree->Query(metrics)) return;

    uint64_t total100ns = metrics.cpuTimeMs * 10000ull;
    uint64_t prev = proc.cpuTime100ns.exchange(total100ns);
    if (total100ns > prev) {
        proc.lastCpuActivityTickMs = GetNowTickMs();
    }
    proc.treeProcessCount = metrics.processCount;
    proc.treeMemoryBytes = metrics.memoryBytes;
}

void ProcessManager::WriteDoneFile(ManagedProcess& proc, ProcState finalState, DWORD exitCode,
                                   const std::string& endTimeStr, uint64_t elapsedMs, const std::string& reasonMsg) {
    std::ostringstream oss;
    oss << "{\r\n"
        << "  \"id\": " << proc.id << ",\r\n"
        << "  \"name\": \"" << JsonEscape(proc.name) << "\",\r\n"
        << "  \"command\": \"" << JsonEscape(proc.commandLine) << "\",\r\n"
        << "  \"state\": \"" << ProcStateToString(finalState) << "\",\r\n"
        << "  \"exit_code\": " << exitCode << ",\r\n"
        << "  \"pid\": " << proc.rootPid << ",\r\n"
        << "  \"start_time\": \"" << JsonEscape(proc.startTimeStr) << "\",\r\n"
        << "  \"end_time\": \"" << JsonEscape(endTimeStr) << "\",\r\n"
        << "  \"estimated_end_time\": \"" << JsonEscape(proc.estimatedEndTimeStr) << "\",\r\n"
        << "  \"elapsed_ms\": " << elapsedMs << ",\r\n"
        << "  \"cpu_time_ms\": " << (proc.cpuTime100ns.load() / 10000) << ",\r\n"
        << "  \"uptime_str\": \"" << JsonEscape(FormatUptimeHMS(elapsedMs)) << "\",\r\n"
        << "  \"reason\": \"" << JsonEscape(reasonMsg) << "\",\r\n"
        << "  \"log_file\": \"" << JsonEscape(proc.logFilePath) << "\",\r\n"
        << "  \"done_file\": \"" << JsonEscape(proc.doneFilePath) << "\"";
    if (proc.isBatch) {
        std::vector<BatchCommandResult> batchCopy;
        {
            std::lock_guard<std::mutex> outLock(proc.outputMutex);
            batchCopy = proc.batchResults;
        }
        oss << ",\r\n  \"batch_results\": [";
        for (size_t i = 0; i < batchCopy.size(); ++i) {
            if (i > 0) oss << ",";
            const auto& r = batchCopy[i];
            oss << "\r\n    {\"id\": \"" << JsonEscape(r.id)
                << "\", \"exitCode\": " << r.exitCode
                << ", \"elapsedMs\": " << r.elapsedMs
                << ", \"tail\": \"" << JsonEscape(r.tail) << "\"";
            if (r.skipped) oss << ", \"skipped\": true";
            oss << "}";
        }
        if (!batchCopy.empty()) oss << "\r\n  ";
        oss << "]";
    }
    oss << "\r\n}\r\n";

    std::string payload = oss.str();
    if (!proc.defaultDoneFilePathWide.empty()) {
        WriteFileAtomicWide(proc.defaultDoneFilePathWide, payload);
    }
    if (!proc.doneFilePathWide.empty() && proc.doneFilePathWide != proc.defaultDoneFilePathWide) {
        WriteFileAtomicWide(proc.doneFilePathWide, payload);
    }
}

void ProcessManager::TerminateJobInternal(ManagedProcess& proc, ProcState finalState, const std::string& reasonMsg) {
    if (proc.isBatch) {
        proc.batchCancelRequested.store(true);
        {
            std::lock_guard<std::mutex> lock(proc.batchChildrenMutex);
            for (auto& t : proc.batchActiveTrees) {
                if (t) t->Kill(1);
            }
        }
        ProcState expected = ProcState::Running;
        if (!proc.state.compare_exchange_strong(expected, finalState)) {
            return;
        }
    } else {
        if (finalState == ProcState::TimedOut || finalState == ProcState::IdleTimedOut || finalState == ProcState::StartupTimedOut) {
            if (proc.tree) {
                try {
                    proc.processTreeSnapshot = proc.tree->SnapshotProcesses();
                } catch (...) {}
            }
        }

        const bool treeKilled = proc.tree && proc.tree->Kill(1);
        if (!treeKilled && proc.hProcess) {
            TerminateProcess(proc.hProcess, 1);
        }
    }

    if (proc.hStdinWrite) {
        CloseHandle(proc.hStdinWrite);
        proc.hStdinWrite = nullptr;
    }

    uint64_t endNow = GetNowTickMs();
    proc.endTickMs = endNow;
    proc.exitCode = 1;
    proc.state = finalState;
    stateRev_.fetch_add(1);
    NotifyStateCv(proc);
    proc.treeProcessCount = 0;
    proc.treeMemoryBytes = 0;

    uint64_t elapsedMs = (endNow >= proc.startTickMs) ? (endNow - proc.startTickMs) : 0;
    uint64_t pausedMs = proc.suspendedTotalMs.load();
    if (proc.suspended.load()) {
        const uint64_t suspendStart = proc.suspendStartTickMs.load();
        if (suspendStart > 0 && endNow > suspendStart) pausedMs += endNow - suspendStart;
    }
    if (elapsedMs > pausedMs) elapsedMs -= pausedMs; else elapsedMs = 0;
    std::string endTimeStr = GetCurrentTimestampStr();
     proc.endTimeStr = endTimeStr;
     proc.endEpochSec = GetNowEpochSec();
    proc.restoredElapsedMs = elapsedMs;

    if (!reasonMsg.empty()) {
        std::lock_guard<std::mutex> outLock(proc.outputMutex);
        std::string line = "\n[Hancho] " + reasonMsg + "\n";
        proc.rawOutput += line;
        proc.cleanOutput += line;
        proc.lastLinePreview = reasonMsg;
        proc.outputVersion++;
        proc.stateCv.notify_all();
    }

    if (!proc.logFilePathWide.empty()) {
        std::ostringstream ftr;
        ftr << "\r\n================================================================================\r\n"
            << "[Hancho] Process Terminated (" << ProcStateToString(finalState) << ")\r\n"
            << "Reason      : " << reasonMsg << "\r\n"
            << "End Time    : " << endTimeStr << "\r\n"
            << "Uptime      : " << FormatUptimeHMS(elapsedMs) << " (" << FormatDurationSec(elapsedMs) << ")\r\n"
            << "Done File   : " << proc.doneFilePath << "\r\n";
        ftr << "================================================================================\r\n";
        AppendToLogFileWide(proc.logFilePathWide, ftr.str());
    }

    WriteDoneFile(proc, finalState, 1, endTimeStr, elapsedMs, reasonMsg);

    WriteAuditLog("PROCESS_TERMINATED",
                  "Process #" + std::to_string(proc.id) + " [" + proc.name + "] State=" + ProcStateToString(finalState) +
                  " Uptime=" + FormatUptimeHMS(elapsedMs) + " Reason=\"" + reasonMsg + "\" DoneFile=\"" + proc.doneFilePath + "\"");

    NotifyProcessFinished(proc, 1, ProcStateToString(finalState));
}

void ProcessManager::NotifyStateCv(ManagedProcess& proc) {
    std::lock_guard<std::mutex> outLock(proc.outputMutex);
    proc.stateCv.notify_all();
}

void ProcessManager::NotifyProcessFinished(ManagedProcess& proc, int exitCode, const std::string& endKind) {
    NotifyStateCv(proc);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        activeProcessIds_.erase(proc.id);
        stateRev_.fetch_add(1);
    }
    monitorCv_.notify_all();
    ProcessFinishedCallback cb;
    {
        std::lock_guard<std::mutex> lock(cbMutex_);
        cb = finishedCb_;
    }
    if (cb) {
        cb(proc.id, exitCode, endKind);
    }
}

void ProcessManager::MonitorThreadFunc() {
    constexpr auto kPollInterval = std::chrono::milliseconds(200);
    while (!stopMonitor_) {
        std::vector<std::shared_ptr<ManagedProcess>> copy;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            // With no running process there is nothing to do: sleep until a start or stop.
            monitorCv_.wait(lock, [this] { return stopMonitor_.load() || !activeProcessIds_.empty(); });
            if (stopMonitor_) break;
            copy.reserve(processes_.size());
            for (auto& p : processes_) {
                if (p->state == ProcState::Running) copy.push_back(p);
            }
        }
        if (copy.empty()) {
            // An id stays in activeProcessIds_ until NotifyProcessFinished, after the state has
            // already changed. Do not wake on a non-empty set here: that is the case we are in,
            // and it would turn this loop into a busy spin.
            std::unique_lock<std::mutex> lock(mutex_);
            monitorCv_.wait_for(lock, kPollInterval, [this] { return stopMonitor_.load(); });
            continue;
        }

        uint64_t now = GetNowTickMs();
        for (auto& proc : copy) {
            if (proc->state != ProcState::Running) continue;

            if (proc->hProcess) {
                DWORD waitRes = WaitForSingleObject(proc->hProcess, 0);
                if (waitRes == WAIT_OBJECT_0) {
                    DWORD code = 0;
                    GetExitCodeProcess(proc->hProcess, &code);
                    // The root exited, but it may have left descendants (python, cmd, ...) running.
                    // Kill whatever is still in the job so nothing is orphaned.
                    if (proc->tree) {
                        proc->tree->Kill(0);
                    }
                    // Let the reader drain the final bytes before announcing completion.
                    // A process that writes a large result just before exiting would otherwise
                    // be reported complete while success checks and summaries miss the tail.
                    if (proc->mode == ExecMode::Pipe && proc->readerThread.joinable()) {
                        constexpr uint64_t kFinalDrainMs = 250;
                        const uint64_t drainDeadline = GetNowTickMs() + kFinalDrainMs;
                        std::unique_lock<std::mutex> outLock(proc->outputMutex);
                        while (!proc->readerFinished.load()) {
                            const uint64_t nowTick = GetNowTickMs();
                            if (nowTick >= drainDeadline) break;
                            proc->stateCv.wait_for(outLock, std::chrono::milliseconds(drainDeadline - nowTick),
                                                   [&] { return proc->readerFinished.load(); });
                        }
                    }
                    proc->exitCode = code;
                    proc->endTickMs = now;
                    ProcState finalSt = (code == 0) ? ProcState::Completed : ProcState::Failed;
                    proc->state = finalSt;
                    NotifyStateCv(*proc);
                    stateRev_.fetch_add(1);

                    if (proc->hStdinWrite) {
                        CloseHandle(proc->hStdinWrite);
                        proc->hStdinWrite = nullptr;
                    }
                    proc->treeProcessCount = 0;
                    proc->treeMemoryBytes = 0;

                    if (proc->mode == ExecMode::Console) {
                        std::lock_guard<std::mutex> outLock(proc->outputMutex);
                        std::string msg = "[Hancho] Console process exited with code " + std::to_string(code) + "\n";
                        proc->cleanOutput += msg;
                        proc->rawOutput += msg;
                        proc->lastLinePreview = "Exited (code " + std::to_string(code) + ")";
                        proc->outputVersion++;
                        proc->stateCv.notify_all();
                    }

                    uint64_t elapsedMs = (now >= proc->startTickMs) ? (now - proc->startTickMs) : 0;
                    uint64_t pausedMs = proc->suspendedTotalMs.load();
                    if (proc->suspended.load()) {
                        const uint64_t suspendStart = proc->suspendStartTickMs.load();
                        if (suspendStart > 0 && now > suspendStart) pausedMs += now - suspendStart;
                    }
                    if (elapsedMs > pausedMs) elapsedMs -= pausedMs; else elapsedMs = 0;
                    std::string endTimeStr = GetCurrentTimestampStr();
                    proc->endTimeStr = endTimeStr;
     proc->endEpochSec = GetNowEpochSec();
                    proc->restoredElapsedMs = elapsedMs;
                    if (!proc->logFilePathWide.empty()) {
                        std::ostringstream ftr;
                        ftr << "\r\n================================================================================\r\n"
                            << "[Hancho] Process Exited (" << ProcStateToString(finalSt) << ")\r\n"
                            << "Exit Code   : " << code << "\r\n"
                            << "End Time    : " << endTimeStr << "\r\n"
                            << "Uptime      : " << FormatUptimeHMS(elapsedMs) << " (" << FormatDurationSec(elapsedMs) << ")\r\n"
                            << "Done File   : " << proc->doneFilePath << "\r\n";
                        ftr << "================================================================================\r\n";
                        AppendToLogFileWide(proc->logFilePathWide, ftr.str());
                    }

                    WriteDoneFile(*proc, finalSt, code, endTimeStr, elapsedMs, "Exited normally");

                    WriteAuditLog("PROCESS_EXIT",
                                  "Process #" + std::to_string(proc->id) + " [" + proc->name + "] exited with code " +
                                  std::to_string(code) + " Uptime=" + FormatUptimeHMS(elapsedMs) +
                                  " DoneFile=\"" + proc->doneFilePath + "\"");
                    NotifyProcessFinished(*proc, static_cast<int>(code), ProcStateToString(finalSt));
                    SaveState();
                    continue;
                }
            }

            const uint64_t metricsIntervalMs = static_cast<uint64_t>(GetMetricsIntervalMs());
            if (now - proc->lastMetricsTickMs >= metricsIntervalMs) {
                proc->lastMetricsTickMs = now;
                UpdateJobMetrics(*proc);
            }

            // A suspended tree cannot make progress; freeze both timeout clocks
            // until ProcessManager::SuspendProcess(..., false) resumes it.
            if (proc->suspended.load()) continue;

            if (proc->idleFirstEventSec > 0 && !proc->firstEventReceived.load()) {
                uint64_t activeMs = (now >= proc->startTickMs) ? (now - proc->startTickMs) : 0;
                const uint64_t pausedMs = proc->suspendedTotalMs.load();
                if (activeMs > pausedMs) activeMs -= pausedMs; else activeMs = 0;
                uint64_t elapsedSec = activeMs / 1000;
                if (elapsedSec >= static_cast<uint64_t>(proc->idleFirstEventSec)) {
                    TerminateJobInternal(*proc, ProcState::StartupTimedOut,
                        "Process tree terminated: Exceeded first event timeout (" + std::to_string(proc->idleFirstEventSec) + "s without any normalized event)");
                    SaveState();
                    continue;
                }
            }

            if (proc->timeoutSec > 0) {
                uint64_t activeMs = (now >= proc->startTickMs) ? (now - proc->startTickMs) : 0;
                const uint64_t pausedMs = proc->suspendedTotalMs.load();
                if (activeMs > pausedMs) activeMs -= pausedMs; else activeMs = 0;
                uint64_t elapsedSec = activeMs / 1000;
                if (elapsedSec >= static_cast<uint64_t>(proc->timeoutSec)) {
                    TerminateJobInternal(*proc, ProcState::TimedOut,
                        "Process tree terminated: Exceeded runtime timeout (" + std::to_string(proc->timeoutSec) + "s)");
                    SaveState();
                    continue;
                }
            }

            if (proc->idleTimeoutSec > 0) {
                uint64_t lastOutput = proc->lastOutputTickMs.load();
                uint64_t lastCpu = proc->lastCpuActivityTickMs.load();
                uint64_t outputIdleSec = (now >= lastOutput) ? (now - lastOutput) / 1000 : 0;
                uint64_t cpuIdleSec = (now >= lastCpu) ? (now - lastCpu) / 1000 : 0;
                bool hung = false;
                if (proc->idleCpuSec > 0) {
                    hung = outputIdleSec >= static_cast<uint64_t>(proc->idleTimeoutSec) &&
                           cpuIdleSec >= static_cast<uint64_t>(proc->idleCpuSec);
                } else {
                    uint64_t lastActivity = (std::max)(lastOutput, lastCpu);
                    hung = (now >= lastActivity) &&
                           ((now - lastActivity) / 1000 >= static_cast<uint64_t>(proc->idleTimeoutSec));
                }
                if (hung) {
                    TerminateJobInternal(*proc, ProcState::IdleTimedOut,
                        "Process tree terminated: Exceeded idle/hang timeout (" + std::to_string(proc->idleTimeoutSec) + "s without output or CPU activity)");
                    SaveState();
                    continue;
                }
            }
        }

        {
            std::unique_lock<std::mutex> lock(mutex_);
            monitorCv_.wait_for(lock, kPollInterval, [this] {
                return stopMonitor_.load() || activeProcessIds_.empty();
            });
        }
    }
}

bool ProcessManager::SendInput(int id, const std::string& text, bool appendNewline, std::string& outError) {
    std::shared_ptr<ManagedProcess> proc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& p : processes_) {
            if (p->id == id) {
                proc = p;
                break;
            }
        }
    }
    if (!proc) {
        outError = "Process ID " + std::to_string(id) + " not found.";
        return false;
    }
    if (proc->state != ProcState::Running) {
        outError = "Process ID " + std::to_string(id) + " is not running.";
        return false;
    }
    if (proc->suspended.load()) {
        outError = "Process ID " + std::to_string(id) + " is paused.";
        return false;
    }

    if (!proc->hStdinWrite) {
        outError = "Process ID " + std::to_string(id) + " does not have a writable stdin pipe.";
        return false;
    }

    std::string payload = text;
    if (appendNewline) payload += "\n";

    DWORD written = 0;
    if (!WriteFile(proc->hStdinWrite, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr)) {
        outError = "WriteFile to process stdin failed (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    FlushFileBuffers(proc->hStdinWrite);

    {
        std::lock_guard<std::mutex> outLock(proc->outputMutex);
        std::string echo = "\n> " + text + "\n";
        proc->cleanOutput += echo;
        proc->rawOutput += echo;
        proc->outputVersion++;
        proc->stateCv.notify_all();
    }
    if (!proc->logFilePathWide.empty()) {
        std::string inputLog = "\r\n[Input @ " + GetCurrentTimestampStr() + "] > " + text + "\r\n";
        AppendToLogFileWide(proc->logFilePathWide, inputLog);
    }
    WriteAuditLog("PROCESS_INPUT", "Sent input to #" + std::to_string(id) + " [" + proc->name + "]: \"" + JsonEscape(text) + "\"");
    proc->lastOutputTickMs = GetNowTickMs();
    return true;
}

bool ProcessManager::KillProcess(int id, std::string& outError) {
    std::shared_ptr<ManagedProcess> proc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& p : processes_) {
            if (p->id == id) {
                proc = p;
                break;
            }
        }
    }
    if (!proc) {
        outError = "Process ID " + std::to_string(id) + " not found.";
        return false;
    }
    if (proc->state != ProcState::Running) {
        return true;
    }
    TerminateJobInternal(*proc, ProcState::Killed, "Process tree killed via Job Object.");
    SaveState();
    return true;
}

bool ProcessManager::SuspendProcess(int id, bool suspend, std::string& outError) {
    outError.clear();
    std::shared_ptr<ManagedProcess> proc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& p : processes_) {
            if (p->id == id) {
                proc = p;
                break;
            }
        }
    }
    if (!proc) {
        outError = "Process ID " + std::to_string(id) + " not found.";
        return false;
    }
    if (proc->state != ProcState::Running) {
        outError = "Process ID " + std::to_string(id) + " is not running.";
        return false;
    }
    if (proc->suspended.load() == suspend) return true;
    if (proc->isBatch) {
        const uint64_t now = GetNowTickMs();
        std::lock_guard<std::mutex> lock(proc->batchChildrenMutex);
        for (auto& t : proc->batchActiveTrees) {
            if (!t) continue;
            std::string subErr;
            if (suspend) t->Suspend(subErr);
            else t->Resume(subErr);
        }
        if (suspend) {
            proc->suspendStartTickMs = now;
            proc->suspended = true;
            proc->lastOutputTickMs = now;
            proc->lastCpuActivityTickMs = now;
            stateRev_.fetch_add(1);
            WriteAuditLog("PROCESS_SUSPENDED", "Process #" + std::to_string(id) + " [" + proc->name + "] suspended");
        } else {
            const uint64_t start = proc->suspendStartTickMs.load();
            if (start > 0 && now > start) {
                proc->suspendedTotalMs = proc->suspendedTotalMs.load() + (now - start);
            }
            proc->suspendStartTickMs = 0;
            proc->suspended = false;
            proc->lastOutputTickMs = now;
            proc->lastCpuActivityTickMs = now;
            stateRev_.fetch_add(1);
            WriteAuditLog("PROCESS_RESUMED", "Process #" + std::to_string(id) + " [" + proc->name + "] resumed");
        }
        return true;
    }
    if (!proc->tree) {
        outError = "Process ID " + std::to_string(id) + " has no process tree.";
        return false;
    }

    const uint64_t now = GetNowTickMs();
    if (suspend) {
        if (!proc->tree->Suspend(outError)) return false;
        proc->suspendStartTickMs = now;
        proc->suspended = true;
        proc->lastOutputTickMs = now;
        proc->lastCpuActivityTickMs = now;
        stateRev_.fetch_add(1);
        WriteAuditLog("PROCESS_SUSPENDED", "Process #" + std::to_string(id) + " [" + proc->name + "] suspended");
    } else {
        if (!proc->tree->Resume(outError)) return false;
        const uint64_t start = proc->suspendStartTickMs.load();
        if (start > 0 && now > start) {
            proc->suspendedTotalMs = proc->suspendedTotalMs.load() + (now - start);
        }
        proc->suspendStartTickMs = 0;
        proc->suspended = false;
        proc->lastOutputTickMs = now;
        proc->lastCpuActivityTickMs = now;
        stateRev_.fetch_add(1);
        WriteAuditLog("PROCESS_RESUMED", "Process #" + std::to_string(id) + " [" + proc->name + "] resumed");
    }
    return true;
}

int ProcessManager::KillAllRunning() {
    std::vector<std::shared_ptr<ManagedProcess>> copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        copy = processes_;
    }
    int count = 0;
    for (auto& proc : copy) {
        if (proc->state == ProcState::Running) {
            TerminateJobInternal(*proc, ProcState::Killed, "Process tree killed (Kill All).");
            count++;
        }
    }
    if (count > 0) SaveState();
    return count;
}

int ProcessManager::ClearFinished() {
    std::vector<std::shared_ptr<ManagedProcess>> toDestroy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = processes_.begin();
        while (it != processes_.end()) {
            if ((*it)->state != ProcState::Running) {
                toDestroy.push_back(std::move(*it));
                it = processes_.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (!toDestroy.empty()) stateRev_.fetch_add(1);
    SaveState();
    return static_cast<int>(toDestroy.size());
}

bool ProcessManager::RemoveProcess(int id) {
    std::shared_ptr<ManagedProcess> removed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = processes_.begin(); it != processes_.end(); ++it) {
            if ((*it)->id == id && (*it)->state != ProcState::Running) {
                removed = std::move(*it);
                processes_.erase(it);
                break;
            }
        }
    }
    if (removed) {
        stateRev_.fetch_add(1);
        SaveState();
        return true;
    }
    return false;
}

int ProcessManager::ResetProcessIds(std::string& outError) {
    int count = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& proc : processes_) {
            if (proc->state == ProcState::Running) {
                outError = "Cannot reset process IDs while processes are running. Stop them first.";
                return -1;
            }
        }

        std::vector<std::shared_ptr<ManagedProcess>> ordered = processes_;
        std::sort(ordered.begin(), ordered.end(),
                  [](const std::shared_ptr<ManagedProcess>& a, const std::shared_ptr<ManagedProcess>& b) {
                      return a->id < b->id;
                  });

        int newId = 1;
        for (const auto& proc : ordered) {
            proc->id = newId++;
        }
        nextId_ = newId;
        count = static_cast<int>(ordered.size());
    }
    if (count > 0) stateRev_.fetch_add(1);

    SaveState();
    return count;
}

struct FindWindowByPidData {
    DWORD targetPid;
    HWND foundHwnd;
};

static BOOL CALLBACK EnumWindowsByPidProc(HWND hwnd, LPARAM lParam) {
    auto* data = reinterpret_cast<FindWindowByPidData*>(lParam);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == data->targetPid && IsWindowVisible(hwnd)) {
        data->foundHwnd = hwnd;
        return FALSE;
    }
    return TRUE;
}

bool ProcessManager::FocusProcessWindow(int id) {
    std::shared_ptr<ManagedProcess> proc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& p : processes_) {
            if (p->id == id) {
                proc = p;
                break;
            }
        }
    }
    if (!proc) return false;
    if (proc->state != ProcState::Running) return false;

    FindWindowByPidData data{proc->rootPid, nullptr};
    EnumWindows(EnumWindowsByPidProc, reinterpret_cast<LPARAM>(&data));
    if (data.foundHwnd) {
        if (IsIconic(data.foundHwnd)) ShowWindow(data.foundHwnd, SW_RESTORE);
        SetForegroundWindow(data.foundHwnd);
        return true;
    }
    return false;
}

ProcessSnapshot ProcessManager::BuildSnapshot(ProcessManager::ManagedProcess& p, uint64_t now) {
    ProcessSnapshot snap;
    snap.id = p.id;
    snap.name = p.name;
    snap.commandLine = p.commandLine;
    snap.workingDir = p.workingDir;
    snap.mode = p.mode;
    snap.state = p.state.load();
    snap.suspended = p.suspended.load();
    snap.rootPid = p.rootPid;
    snap.exitCode = p.exitCode.load();
     snap.startTimeStr = p.startTimeStr;
     snap.endTimeStr = p.endTimeStr;
     snap.startEpochSec = p.startEpochSec;
     snap.endEpochSec = p.endEpochSec;
    snap.estimatedEndTimeStr = p.estimatedEndTimeStr;
    snap.startTickMs = p.startTickMs;
    snap.endTickMs = p.endTickMs.load();
    snap.lastOutputTickMs = p.lastOutputTickMs.load();
    snap.lastCpuActivityTickMs = p.lastCpuActivityTickMs.load();
    snap.cpuTimeMs = p.cpuTime100ns.load() / 10000;
    if (snap.state == ProcState::Running) {
        uint64_t effectiveNow = now;
        const uint64_t pausedMs = p.suspendedTotalMs.load();
        if (snap.suspended) {
            const uint64_t suspendStart = p.suspendStartTickMs.load();
            if (suspendStart > 0 && now > suspendStart) effectiveNow = suspendStart;
        }
        if (p.startTickMs > 0 && effectiveNow >= p.startTickMs) {
            const uint64_t ran = effectiveNow - p.startTickMs;
            snap.elapsedMs = ran > pausedMs ? ran - pausedMs : 0;
        } else {
            snap.elapsedMs = p.restoredElapsedMs;
        }
        uint64_t lastActivity = (std::max)(snap.lastOutputTickMs, snap.lastCpuActivityTickMs);
        if (lastActivity > 0 && effectiveNow >= lastActivity) {
            const uint64_t idle = effectiveNow - lastActivity;
            snap.idleMs = idle > pausedMs ? idle - pausedMs : 0;
        } else {
            snap.idleMs = 0;
        }
    } else {
        if (p.startTickMs > 0 && snap.endTickMs >= p.startTickMs) {
            snap.elapsedMs = snap.endTickMs - p.startTickMs;
        } else {
            snap.elapsedMs = p.restoredElapsedMs;
        }
        snap.idleMs = 0;
    }
    snap.timeoutSec = p.timeoutSec;
    snap.idleTimeoutSec = p.idleTimeoutSec;
    snap.idleFirstEventSec = p.idleFirstEventSec;
    snap.processTreeSnapshot = p.processTreeSnapshot;
    snap.treeProcessCount = p.treeProcessCount.load();
    snap.treeMemoryBytes = p.treeMemoryBytes.load();
    snap.terminalHwnd = nullptr;
    snap.jobKey = p.jobKey;
    snap.jobId = p.jobId;
    snap.attemptN = p.attemptN;

    {
        std::lock_guard<std::mutex> outLock(p.outputMutex);
        snap.totalBytesRead = p.totalBytesRead;
        snap.outputVersion = p.outputVersion;
        snap.lastLinePreview = p.lastLinePreview;
        snap.logFilePath = p.logFilePath;
        snap.doneFilePath = p.doneFilePath;
    }

    snap.agentType = p.agentType;
    snap.supervisorNotes = p.supervisorNotes;
    snap.supervisorGoal = p.supervisorGoal;
    snap.agentStatus = "idle";
    if (p.streamTracker) {
        LlmAgentState ast = p.streamTracker->GetState();
        snap.agentStatus = ast.status;
        snap.currentTool = ast.currentTool;
        snap.currentToolAction = ast.currentToolAction;
        snap.lastThought = ast.lastThought;
        snap.lastMessage = ast.lastMessage;
        snap.activity = ast.activity;
        snap.activityTarget = ast.activityTarget;
        snap.activitySinceEpochMs = ast.activitySinceEpochMs;
        snap.stepCount = ast.stepCount;
        snap.streamEventCount = ast.eventCount;
        snap.streamFilePath = ast.streamFilePath;
        if (!snap.currentTool.empty()) {
            std::string toolDesc = "Tool: " + snap.currentTool;
            if (!snap.currentToolAction.empty()) {
                toolDesc += " (" + snap.currentToolAction + ")";
            }
            snap.lastLinePreview = toolDesc;
        } else if (!snap.lastMessage.empty()) {
            snap.lastLinePreview = snap.lastMessage;
        } else if (!snap.lastThought.empty()) {
            snap.lastLinePreview = "Thinking: " + snap.lastThought;
        }
    }

    return snap;
}

bool ProcessManager::GetSnapshot(int id, ProcessSnapshot& outSnap) {
    std::shared_ptr<ManagedProcess> proc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& p : processes_) {
            if (p->id == id) {
                proc = p;
                break;
            }
        }
    }
    if (!proc) return false;
    outSnap = BuildSnapshot(*proc, GetNowTickMs());
    return true;
}

std::vector<ProcessSnapshot> ProcessManager::GetAllSnapshots() {
    std::vector<std::shared_ptr<ManagedProcess>> copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        copy = processes_;
    }
    uint64_t now = GetNowTickMs();
    std::vector<ProcessSnapshot> result;
    result.reserve(copy.size());
    for (auto& p : copy) {
        result.push_back(BuildSnapshot(*p, now));
    }
    return result;
}

bool ProcessManager::GetOutput(int id, bool stripAnsi, int tailLines, std::string& outText, uint64_t* outVersion) {
    std::shared_ptr<ManagedProcess> proc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& p : processes_) {
            if (p->id == id) {
                proc = p;
                break;
            }
        }
    }
    if (!proc) return false;

    {
        std::lock_guard<std::mutex> outLock(proc->outputMutex);
        if (outVersion) *outVersion = proc->outputVersion;
        if (!stripAnsi) {
            outText = (tailLines > 0) ? GetTailLines(proc->rawOutput, tailLines) : proc->rawOutput;
            return true;
        }
    }

    {
        std::lock_guard<std::mutex> outLock(proc->outputMutex);
        outText = (tailLines > 0) ? GetTailLines(proc->cleanOutput, tailLines) : proc->cleanOutput;
    }
    if (outText.empty() && !proc->logFilePathWide.empty()) {
        if (tailLines > 0) {
            outText = ReadFileTailLinesWide(proc->logFilePathWide, static_cast<size_t>(tailLines));
        } else {
            std::string diskLog = ReadFileUtf8Wide(proc->logFilePathWide);
            if (!diskLog.empty()) outText = std::move(diskLog);
        }
    }
    return true;
}

bool ProcessManager::GetAgentStream(int id, int tail, const std::string& typeFilter, uint64_t sinceSeq,
                                    std::vector<LlmStreamEvent>& outEvents, LlmAgentState& outState) {
    std::shared_ptr<ManagedProcess> proc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& p : processes_) {
            if (p->id == id) {
                proc = p;
                break;
            }
        }
    }
    if (!proc) return false;

    if (proc->streamTracker) {
        outEvents = proc->streamTracker->GetEvents(tail, typeFilter, sinceSeq);
        outState = proc->streamTracker->GetState();
        return true;
    }

    std::wstring logsDirW = GetLogsDirectoryWide();
    std::string safeName = SanitizeFileNameComponent(proc->name);
    std::wstring streamPathW = logsDirW + L"\\proc_" + std::to_wstring(proc->id) + L"_" + Utf8ToWide(safeName) + L"_stream.jsonl";
    const FileStamp stamp = GetFileStampWide(streamPathW);
    if (!stamp.exists) return false;

    struct StreamCacheEntry {
        FileStamp stamp;
        std::string agentType;
        std::vector<LlmStreamEvent> events;
    };
    static std::mutex streamCacheMutex;
    static std::map<std::wstring, StreamCacheEntry> streamCache;
    const std::string cacheKeyAgent = proc->agentType;

    std::vector<LlmStreamEvent> allEvents;
    bool cacheHit = false;
    {
        std::lock_guard<std::mutex> lock(streamCacheMutex);
        auto it = streamCache.find(streamPathW);
        if (it != streamCache.end() && it->second.stamp == stamp &&
            it->second.agentType == cacheKeyAgent) {
            allEvents = it->second.events;
            cacheHit = true;
        }
    }
    if (!cacheHit) {
        std::string content;
        if (tail > 0 && sinceSeq == 0) {
            const size_t maxLines = std::min<size_t>(static_cast<size_t>(tail) * 8 + 64, 100000);
            content = ReadFileTailLinesWide(streamPathW, maxLines, 1024 * 1024);
        } else {
            content = ReadFileUtf8Wide(streamPathW);
        }
        if (!content.empty()) {
            std::istringstream iss(content);
            std::string line;
            uint64_t seq = 1;
            while (std::getline(iss, line)) {
                if (line.empty()) continue;
                std::vector<LlmStreamEvent> parsed;
                if (ParseLlmStreamLines(line, cacheKeyAgent, parsed)) {
                    for (auto& ev : parsed) {
                        ev.seq = seq++;
                        allEvents.push_back(std::move(ev));
                    }
                }
            }
        }
        if (tail == 0 || sinceSeq != 0) {
            StreamCacheEntry entry;
            entry.stamp = stamp;
            entry.agentType = cacheKeyAgent;
            entry.events = allEvents;
            std::lock_guard<std::mutex> lock(streamCacheMutex);
            if (streamCache.size() >= 16) streamCache.erase(streamCache.begin());
            streamCache[streamPathW] = std::move(entry);
        }
    }

    for (const auto& ev : allEvents) {
        if (ev.seq <= sinceSeq) continue;
        if (!typeFilter.empty() && ev.type != typeFilter) continue;
        outEvents.push_back(ev);
    }
    if (tail > 0 && outEvents.size() > static_cast<size_t>(tail)) {
        outEvents.erase(outEvents.begin(), outEvents.end() - tail);
    }
    outState.agentType = proc->agentType;
    outState.streamFilePath = WideToUtf8(streamPathW);
    outState.eventCount = static_cast<int>(allEvents.size());
    outState.status = (proc->state.load() == ProcState::Running) ? "idle" : "completed";
    return true;
}

bool ProcessManager::UpdateAgentInfo(int id, const std::string& notes, const std::string& goal) {
    std::shared_ptr<ManagedProcess> proc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& p : processes_) {
            if (p->id == id) {
                proc = p;
                break;
            }
        }
    }
    if (!proc) return false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!notes.empty()) proc->supervisorNotes = notes;
        if (!goal.empty()) proc->supervisorGoal = goal;
    }
    if (proc->streamTracker) {
        proc->streamTracker->UpdateSupervisorInfo(notes, goal);
    }
    return true;
}

bool ProcessManager::WaitForExit(int id, uint32_t maxWaitMs) {
    std::shared_ptr<ManagedProcess> proc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& p : processes_) {
            if (p->id == id) {
                proc = p;
                break;
            }
        }
    }
    if (!proc) return true;
    std::unique_lock<std::mutex> outLock(proc->outputMutex);
    auto exited = [&] { return proc->state.load() != ProcState::Running; };
    if (exited()) return true;
    if (maxWaitMs == 0) {
        proc->stateCv.wait(outLock, exited);
        return true;
    }
    return proc->stateCv.wait_for(outLock, std::chrono::milliseconds(maxWaitMs), exited);
}

bool ProcessManager::WaitForReaderFinished(int id, uint32_t maxWaitMs) {
    std::shared_ptr<ManagedProcess> proc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& p : processes_) {
            if (p->id == id) {
                proc = p;
                break;
            }
        }
    }
    if (!proc) return false;
    std::unique_lock<std::mutex> outLock(proc->outputMutex);
    auto done = [&] { return proc->readerFinished.load() || stopMonitor_.load(); };
    if (proc->readerFinished.load()) return true;
    if (maxWaitMs == 0) {
        proc->stateCv.wait(outLock, done);
        return proc->readerFinished.load();
    }
    proc->stateCv.wait_for(outLock, std::chrono::milliseconds(maxWaitMs), done);
    return proc->readerFinished.load();
}

bool ProcessManager::GetCleanOutputLength(int id, size_t& outLen) {
    std::shared_ptr<ManagedProcess> proc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& p : processes_) {
            if (p->id == id) {
                proc = p;
                break;
            }
        }
    }
    if (!proc) return false;
    std::lock_guard<std::mutex> outLock(proc->outputMutex);
    outLen = proc->cleanOutput.size();
    return true;
}

bool ProcessManager::WaitForOutput(int id, const std::string& pattern, uint32_t maxWaitMs,
                                   bool fromStart, WaitForOutputResult& outResult,
                                   size_t baselineOffset) {
    outResult = WaitForOutputResult{};
    if (pattern.empty()) {
        outResult.error = "wait_for regex must not be empty.";
        return false;
    }

    std::regex re;
    try {
        re.assign(pattern, std::regex_constants::ECMAScript);
    } catch (const std::regex_error& e) {
        outResult.error = std::string("Invalid wait_for regex: ") + e.what();
        return false;
    }

    std::shared_ptr<ManagedProcess> proc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& p : processes_) {
            if (p->id == id) {
                proc = p;
                break;
            }
        }
    }
    if (!proc) {
        outResult.error = "Process ID not found.";
        return false;
    }

    std::unique_lock<std::mutex> outLock(proc->outputMutex);
    size_t effectiveBaseline = 0;
    if (!fromStart) {
        if (baselineOffset != static_cast<size_t>(-1)) {
            effectiveBaseline = baselineOffset;
        } else {
            effectiveBaseline = proc->cleanOutput.size();
        }
    }

    // Cursor into cleanOutput: each completed line is checked at most once.
    size_t scanPos = 0;
    int scanLineNum = 1;
    bool cursorInit = false;
    uint64_t seenGeneration = proc->cleanOutputGeneration;
    uint64_t seenDropped = proc->cleanOutputDroppedBytes;
    std::string fallbackText;
    bool fallbackLoaded = false;
    auto currentText = [&]() -> const std::string& {
        if (!proc->cleanOutput.empty()) return proc->cleanOutput;
        if (!fallbackLoaded && !proc->logFilePathWide.empty()) {
            fallbackText = ReadFileUtf8Wide(proc->logFilePathWide);
            fallbackLoaded = true;
        }
        return proc->cleanOutput.empty() ? fallbackText : proc->cleanOutput;
    };

    auto adjustCursorForTrim = [&]() {
        if (proc->cleanOutputGeneration == seenGeneration) return;
        const uint64_t delta = proc->cleanOutputDroppedBytes - seenDropped;
        if (delta >= effectiveBaseline) effectiveBaseline = 0;
        else effectiveBaseline -= static_cast<size_t>(delta);
        if (cursorInit) {
            if (delta >= scanPos) scanPos = 0;
            else scanPos -= static_cast<size_t>(delta);
            const std::string& text = currentText();
            const size_t upto = (std::min)(scanPos, text.size());
            scanLineNum = 1;
            for (size_t i = 0; i < upto; ++i) {
                if (text[i] == '\n') ++scanLineNum;
            }
        }
        seenGeneration = proc->cleanOutputGeneration;
        seenDropped = proc->cleanOutputDroppedBytes;
    };

    auto checkNow = [&]() -> bool {
        adjustCursorForTrim();
        const std::string& text = currentText();
        const size_t off = (effectiveBaseline <= text.size()) ? effectiveBaseline : 0;
        if (!cursorInit) {
            scanPos = off;
            scanLineNum = 1;
            for (size_t i = 0; i < scanPos; ++i) {
                if (text[i] == '\n') ++scanLineNum;
            }
            cursorInit = true;
        } else if (scanPos > text.size()) {
            scanPos = off;
            scanLineNum = 1;
            for (size_t i = 0; i < scanPos; ++i) {
                if (text[i] == '\n') ++scanLineNum;
            }
        }

        size_t pos = scanPos;
        int lineNum = scanLineNum;
        size_t completedPos = pos;
        int completedLine = lineNum;
        while (pos < text.size()) {
            size_t nl = text.find('\n', pos);
            size_t end = (nl == std::string::npos) ? text.size() : nl;
            size_t len = end - pos;
            if (len > 0 && text[pos + len - 1] == '\r') --len;
            std::cmatch match;
            if (std::regex_search(text.c_str() + pos, text.c_str() + pos + len, match, re)) {
                outResult.reason = WaitForReason::Matched;
                outResult.matched = true;
                outResult.finished = (proc->state.load() != ProcState::Running);
                outResult.matchedLine = text.substr(pos, len);
                outResult.lineNumber = lineNum;
                outResult.newOutput = text.substr(off);
                return true;
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
            ++lineNum;
            completedPos = pos;
            completedLine = lineNum;
        }
        scanPos = completedPos;
        scanLineNum = completedLine;
        return false;
    };

    auto buildNoMatch = [&](WaitForReason reason, bool finished) {
        const std::string& text = currentText();
        const size_t off = (effectiveBaseline <= text.size()) ? effectiveBaseline : 0;
        outResult.reason = reason;
        outResult.matched = false;
        outResult.finished = finished;
        outResult.newOutput = text.substr(off);
    };

    // Initial check (immediately matches when fromStart=true or output arrived after baseline).
    if (checkNow()) {
        return true;
    }

    const uint64_t startTick = GetNowTickMs();
    while (true) {
        if (proc->state.load() != ProcState::Running) {
            // Give the reader thread a brief window to flush any final bytes written right before exit.
            if (proc->mode == ExecMode::Pipe && !proc->readerFinished.load()) {
                const uint64_t deadline = GetNowTickMs() + 50;
                while (!proc->readerFinished.load()) {
                    const uint64_t nowTick = GetNowTickMs();
                    if (nowTick >= deadline) break;
                    proc->stateCv.wait_for(outLock, std::chrono::milliseconds(deadline - nowTick),
                                           [&] { return proc->readerFinished.load(); });
                }
            }
            if (checkNow()) {
                return true;
            }
            buildNoMatch(WaitForReason::Exited, true);
            return true;
        }

        if (maxWaitMs > 0 && (GetNowTickMs() - startTick) >= maxWaitMs) {
            if (checkNow()) {
                return true;
            }
            buildNoMatch(WaitForReason::Timeout, proc->state.load() != ProcState::Running);
            return true;
        }

        const uint64_t seenVersion = proc->outputVersion;
        auto changed = [&] {
            return proc->outputVersion != seenVersion || proc->state.load() != ProcState::Running ||
                   stopMonitor_.load();
        };
        if (maxWaitMs > 0) {
            const uint64_t elapsed = GetNowTickMs() - startTick;
            const uint64_t remaining = (elapsed < maxWaitMs) ? (maxWaitMs - elapsed) : 0;
            proc->stateCv.wait_for(outLock, std::chrono::milliseconds(remaining), changed);
        } else {
            proc->stateCv.wait(outLock, changed);
        }
        if (checkNow()) {
            return true;
        }
    }
}

bool ProcessManager::GetBatchResults(int id, std::vector<BatchCommandResult>& outResults) {
    outResults.clear();
    std::shared_ptr<ManagedProcess> proc;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& p : processes_) {
            if (p->id == id) {
                proc = p;
                break;
            }
        }
    }
    if (!proc || !proc->isBatch) return false;
    std::lock_guard<std::mutex> outLock(proc->outputMutex);
    outResults = proc->batchResults;
    return true;
}

void ProcessManager::SaveState() {
    std::vector<ProcessSnapshot> snaps = GetAllSnapshots();
    int curNextId = 1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        curNextId = nextId_;
    }

    std::ostringstream oss;
    oss << "{\r\n"
        << "  \"next_id\": " << curNextId << ",\r\n"
        << "  \"processes\": [\r\n";

    for (size_t i = 0; i < snaps.size(); ++i) {
        const auto& s = snaps[i];
        oss << "    {"
            << "\"id\":" << s.id << ","
            << "\"name\":\"" << JsonEscape(s.name) << "\","
            << "\"command\":\"" << JsonEscape(s.commandLine) << "\","
            << "\"cwd\":\"" << JsonEscape(s.workingDir) << "\","
            << "\"mode\":\"" << ExecModeToString(s.mode) << "\","
            << "\"state\":\"" << ProcStateToString(s.state) << "\","
            << "\"pid\":" << s.rootPid << ","
            << "\"exit_code\":" << s.exitCode << ","
            << "\"start_time\":\"" << JsonEscape(s.startTimeStr) << "\","
            << "\"end_time\":\"" << JsonEscape(s.endTimeStr) << "\","
            << "\"estimated_end_time\":\"" << JsonEscape(s.estimatedEndTimeStr) << "\","
            << "\"elapsed_ms\":" << s.elapsedMs << ","
            << "\"cpu_time_ms\":" << s.cpuTimeMs << ","
            << "\"timeout_sec\":" << s.timeoutSec << ","
            << "\"idle_timeout_sec\":" << s.idleTimeoutSec << ","
            << "\"total_bytes_read\":" << s.totalBytesRead << ","
            << "\"log_file\":\"" << JsonEscape(s.logFilePath) << "\","
            << "\"done_file\":\"" << JsonEscape(s.doneFilePath) << "\","
            << "\"last_line\":\"" << JsonEscape(s.lastLinePreview) << "\","
            << "\"job_key\":\"" << JsonEscape(s.jobKey) << "\","
            << "\"job_id\":" << s.jobId << ","
            << "\"attempt_n\":" << s.attemptN << ","
            << "\"agent_type\":\"" << JsonEscape(s.agentType) << "\","
            << "\"supervisor_notes\":\"" << JsonEscape(s.supervisorNotes) << "\","
            << "\"supervisor_goal\":\"" << JsonEscape(s.supervisorGoal) << "\""
            << "}" << (i + 1 < snaps.size() ? "," : "") << "\r\n";
    }
    oss << "  ]\r\n}\r\n";

    std::wstring statePath = GetLogsDirectoryWide() + L"\\processes_state.json";
    WriteFileAtomicWide(statePath, oss.str());
}

void ProcessManager::LoadState() {
    std::wstring statePath = GetLogsDirectoryWide() + L"\\processes_state.json";
    std::string content = ReadFileUtf8Wide(statePath);
    if (content.empty()) return;

    std::lock_guard<std::mutex> lock(mutex_);
    int64_t savedNextId = JsonGetInt(content, "next_id", 1);
    if (savedNextId > nextId_) {
        nextId_ = static_cast<int>(savedNextId);
    }

    size_t arrPos = content.find("\"processes\"");
    if (arrPos == std::string::npos) return;
    arrPos = content.find('[', arrPos);
    if (arrPos == std::string::npos) return;

    size_t pos = arrPos + 1;
    while (pos < content.size()) {
        size_t objStart = content.find('{', pos);
        if (objStart == std::string::npos) break;
        int depth = 0;
        bool inStr = false;
        size_t objEnd = std::string::npos;
        for (size_t i = objStart; i < content.size(); ++i) {
            char c = content[i];
            if (c == '"' && (i == 0 || content[i - 1] != '\\')) {
                inStr = !inStr;
            } else if (!inStr) {
                if (c == '{') depth++;
                else if (c == '}') {
                    depth--;
                    if (depth == 0) {
                        objEnd = i;
                        break;
                    }
                }
            }
        }
        if (objEnd == std::string::npos) break;

        std::string itemJson = content.substr(objStart, objEnd - objStart + 1);
        pos = objEnd + 1;

        int id = static_cast<int>(JsonGetInt(itemJson, "id", 0));
        if (id <= 0) continue;
        if (id >= nextId_) nextId_ = id + 1;

        auto proc = std::make_shared<ManagedProcess>();
        proc->id = id;
        proc->name = JsonGetString(itemJson, "name", "proc-" + std::to_string(id));
        proc->commandLine = JsonGetString(itemJson, "command", "");
        proc->workingDir = JsonGetString(itemJson, "cwd", "");
        proc->mode = StringToExecMode(JsonGetString(itemJson, "mode", "pty"));
        ProcState st = StringToProcState(JsonGetString(itemJson, "state", "completed"));
        if (st == ProcState::Running) {
            // Previous Hancho instance exited; Job Object closed and terminated child tree
            st = ProcState::Killed;
        }
        proc->state = st;
        proc->rootPid = static_cast<DWORD>(JsonGetInt(itemJson, "pid", 0));
        DWORD ec = static_cast<DWORD>(JsonGetInt(itemJson, "exit_code", 0));
        if (ec == STILL_ACTIVE) ec = 1;
        proc->exitCode = ec;
     proc->startTimeStr = JsonGetString(itemJson, "start_time", "");
     proc->startEpochSec = ParseTimestampStrToEpoch(proc->startTimeStr);
     proc->endTimeStr = JsonGetString(itemJson, "end_time", "");
     proc->endEpochSec = ParseTimestampStrToEpoch(proc->endTimeStr);
        proc->estimatedEndTimeStr = JsonGetString(itemJson, "estimated_end_time", "");
        proc->restoredElapsedMs = static_cast<uint64_t>(JsonGetInt(itemJson, "elapsed_ms", 0));
        proc->cpuTime100ns = static_cast<uint64_t>(JsonGetInt(itemJson, "cpu_time_ms", 0)) * 10000;
        proc->timeoutSec = static_cast<int>(JsonGetInt(itemJson, "timeout_sec", 0));
        proc->idleTimeoutSec = static_cast<int>(JsonGetInt(itemJson, "idle_timeout_sec", 0));
        proc->totalBytesRead = static_cast<uint64_t>(JsonGetInt(itemJson, "total_bytes_read", 0));
        proc->logFilePath = JsonGetString(itemJson, "log_file", "");
        proc->logFilePathWide = Utf8ToWide(proc->logFilePath);
        proc->doneFilePath = JsonGetString(itemJson, "done_file", "");
        proc->doneFilePathWide = Utf8ToWide(proc->doneFilePath);
        proc->lastLinePreview = JsonGetString(itemJson, "last_line", "");
        proc->jobKey = JsonGetString(itemJson, "job_key", "");
        proc->jobId = static_cast<int>(JsonGetInt(itemJson, "job_id", 0));
        proc->attemptN = static_cast<int>(JsonGetInt(itemJson, "attempt_n", 0));
        proc->agentType = JsonGetString(itemJson, "agent_type", "");
        proc->supervisorNotes = JsonGetString(itemJson, "supervisor_notes", "");
        proc->supervisorGoal = JsonGetString(itemJson, "supervisor_goal", "");

        processes_.push_back(proc);
    }
}

AgentExtractedResult ExtractAgentResult(ProcessManager& pm, int id, bool finished, int settleWaitMs) {
    constexpr size_t kMaxResultBytes = 64 * 1024;
    constexpr int kOutputFallbackLines = 50;

    AgentExtractedResult out;
    if (!pm.GetSnapshot(id, out.snap)) {
        return out;
    }
    out.found = true;

    // The monitor marks the process finished as soon as it exits, which can be before the reader
    // thread has ingested the last lines, and the last line is the one holding the result.
    if (finished && settleWaitMs > 0) {
        const uint32_t waitCap = static_cast<uint32_t>(std::max(settleWaitMs * 3, 50));
        pm.WaitForReaderFinished(id, waitCap);
        pm.GetSnapshot(id, out.snap);
    }

    std::vector<LlmStreamEvent> events;
    // The result is at the tail; avoid copying every historical event.
    pm.GetAgentStream(id, 64, "", 0, events, out.agentState);

    if (finished) {
        for (auto it = events.rbegin(); it != events.rend(); ++it) {
            if (it->type != "result" && it->type != "error" && it->type != "message") continue;
            out.result = it->content;
            out.source = it->type;
            out.isError = it->type == "error";
            // Claude's result line can carry a short "summary" as content; the report is in "result".
            // agy wraps the final text in result.response instead of a plain string.
            auto raw = nlohmann::json::parse(it->rawJson, nullptr, false);
            if (it->type != "message" && raw.is_object() && raw.contains("result")) {
                const auto& result = raw["result"];
                if (result.is_string()) {
                    out.result = result.get<std::string>();
                } else if (result.is_object() && result.contains("response") && result["response"].is_string()) {
                    out.result = result["response"].get<std::string>();
                }
            }
            break;
        }
        if (out.result.empty()) {
            pm.GetOutput(id, true, kOutputFallbackLines, out.result);
            out.source = "output";
        }
    }

    out.truncated = out.result.size() > kMaxResultBytes;
    if (out.truncated) {
        size_t cut = kMaxResultBytes;
        while (cut > 0 && (static_cast<unsigned char>(out.result[cut]) & 0xC0) == 0x80) cut--;
        out.result.resize(cut);
    }
    return out;
}

} // namespace pc
