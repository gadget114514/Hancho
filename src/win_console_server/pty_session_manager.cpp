#include "pty_session_manager.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "ConPtySession.h"
#include "TerminalBuffer.h"
#include "TerminalEmulator.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

namespace wcs_server {
namespace {

std::wstring Utf8ToWideLocal(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string WideToUtf8Local(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), n, nullptr, nullptr);
    return out;
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string GetUserProfileDir() {
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buf, static_cast<DWORD>(std::size(buf)));
    if (n > 0 && n < std::size(buf)) {
        return WideToUtf8Local(std::wstring(buf, n));
    }
    return {};
}

std::string DefaultBashCommand() {
    const wchar_t* gitBash = L"C:\\Program Files\\Git\\bin\\bash.exe";
    DWORD attr = GetFileAttributesW(gitBash);
    if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        return "\"C:\\Program Files\\Git\\bin\\bash.exe\" --login -i";
    }
    return "bash.exe";
}

bool ResolveShellCommand(const std::string& requested,
                         std::string& outCommand,
                         std::string& outDefaultName,
                         std::string& outError) {
    if (requested.empty()) {
        outCommand = "powershell.exe";
        outDefaultName = "wcsp-powershell";
        return true;
    }

    const std::string lower = ToLowerAscii(requested);
    if (lower == "cmd") {
        outCommand = "cmd.exe";
        outDefaultName = "wcsp-cmd";
        return true;
    }
    if (lower == "powershell") {
        outCommand = "powershell.exe";
        outDefaultName = "wcsp-powershell";
        return true;
    }
    if (lower == "bash") {
        outCommand = DefaultBashCommand();
        outDefaultName = "wcsp-bash";
        return true;
    }
    const std::string execPrefix = "exec:";
    if (requested.size() > execPrefix.size() &&
        ToLowerAscii(requested.substr(0, execPrefix.size())) == execPrefix) {
        outCommand = requested.substr(execPrefix.size());
        if (outCommand.empty()) {
            outError = "empty exec command";
            return false;
        }
        outDefaultName = "wcsp-exec";
        return true;
    }

    outError = "shell not allowed: " + requested;
    return false;
}

std::vector<std::pair<std::wstring, std::wstring>> ParseEnvList(
    const std::vector<std::string>& env) {
    std::vector<std::pair<std::wstring, std::wstring>> result;
    for (const auto& entry : env) {
        size_t eq = entry.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        result.emplace_back(Utf8ToWideLocal(entry.substr(0, eq)),
                            Utf8ToWideLocal(entry.substr(eq + 1)));
    }
    return result;
}

} // namespace

struct PtySessionManager::ManagedSession {
    struct Subscriber {
        OutputCallback onOutput;
        ExitCallback onExit;
        bool answersQueries = false;
    };

    uint32_t id = 0;
    std::string name;
    std::string command;
    std::string workingDir;

    std::atomic<uint8_t> state{static_cast<uint8_t>(SessionState::Running)};
    std::atomic<int32_t> exitCode{0};
    std::atomic<uint32_t> pid{0};
    std::atomic<uint16_t> cols{80};
    std::atomic<uint16_t> rows{24};
    std::atomic<bool> killRequested{false};
    std::atomic<bool> closed{false};

    // Process & Job Object handles (owned by ManagedSession).
    std::mutex handleMutex;
    HANDLE jobHandle = nullptr;
    HANDLE dupProcessHandle = nullptr;

    // ConPTY & headless emulator.
    std::unique_ptr<ConPtySession> pty;
    std::unique_ptr<TerminalBuffer> buffer;
    std::unique_ptr<TerminalEmulator> emulator;

    // Output history + subscribers.
    std::mutex outputMutex;
    std::deque<std::string> rawChunks;
    size_t rawTotalBytes = 0;
    size_t maxHistoryBytes = 32ull * 1024 * 1024;
    int nextSubId = 0;
    std::unordered_map<int, Subscriber> subscribers;
    std::atomic<size_t> subscriberCount{0};

    std::thread waitThread;

    ~ManagedSession() {
        Shutdown(false);
    }

    void Shutdown(bool markKilled) {
        if (closed.exchange(true)) {
            if (waitThread.joinable() && waitThread.get_id() != std::this_thread::get_id()) {
                waitThread.join();
            }
            return;
        }

        if (markKilled) {
            killRequested = true;
            state = static_cast<uint8_t>(SessionState::Killed);
        }

        HANDLE jobToTerminate = nullptr;
        HANDLE procToTerminate = nullptr;
        {
            std::lock_guard<std::mutex> lock(handleMutex);
            jobToTerminate = jobHandle;
            procToTerminate = dupProcessHandle;
        }

        if (jobToTerminate) {
            TerminateJobObject(jobToTerminate, 1);
        }
        if (procToTerminate) {
            TerminateProcess(procToTerminate, 1);
        }

        if (pty) {
            pty->Close();
        }

        if (waitThread.joinable() && waitThread.get_id() != std::this_thread::get_id()) {
            waitThread.join();
        }

        {
            std::lock_guard<std::mutex> lock(handleMutex);
            if (jobHandle) {
                CloseHandle(jobHandle);
                jobHandle = nullptr;
            }
            if (dupProcessHandle) {
                CloseHandle(dupProcessHandle);
                dupProcessHandle = nullptr;
            }
        }
    }

    PtySessionSnapshot Snapshot() const {
        PtySessionSnapshot s;
        s.id = id;
        s.state = static_cast<SessionState>(state.load());
        s.exitCode = exitCode.load();
        s.pid = pid.load();
        s.cols = cols.load();
        s.rows = rows.load();
        s.name = name;
        s.command = command;
        s.workingDir = workingDir;
        s.subscriberCount = subscriberCount.load();
        return s;
    }
};

struct PtySessionManager::Impl {
    explicit Impl(size_t histBytes) : historyBytes(histBytes) {}

    mutable std::mutex mutex;
    std::unordered_map<uint32_t, std::shared_ptr<ManagedSession>> sessions;
    std::atomic<uint32_t> nextId{1};
    std::atomic<size_t> historyBytes;

    std::shared_ptr<ManagedSession> Find(uint32_t id) const {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = sessions.find(id);
        return it == sessions.end() ? nullptr : it->second;
    }
};

PtySessionManager::PtySessionManager(size_t historyBytes)
    : impl_(std::make_unique<Impl>(historyBytes)) {}

PtySessionManager::~PtySessionManager() {
    KillAllSessions();
}

void PtySessionManager::SetHistoryBytes(size_t bytes) {
    if (bytes < 64 * 1024) bytes = 64 * 1024;
    if (bytes > 64ull * 1024 * 1024) bytes = 64ull * 1024 * 1024;
    impl_->historyBytes = bytes;
}

bool PtySessionManager::CreateSession(const PtyCreateOptions& opt,
                                      PtySessionSnapshot& outSnap,
                                      std::string& outError,
                                      wcs::ErrorCode* outErrorCode) {
    std::string commandLine;
    std::string defaultName;
    if (!ResolveShellCommand(opt.shell, commandLine, defaultName, outError)) {
        if (outErrorCode) *outErrorCode = wcs::ErrorCode::ShellNotAllowed;
        return false;
    }

    const uint16_t cols = static_cast<uint16_t>(
        std::clamp<int>(opt.cols, wcs::kMinColumns, wcs::kMaxDimension));
    const uint16_t rows = static_cast<uint16_t>(
        std::clamp<int>(opt.rows, wcs::kMinRows, wcs::kMaxDimension));

    auto sess = std::make_shared<ManagedSession>();
    sess->id = impl_->nextId.fetch_add(1);
    sess->name = opt.name.empty() ? defaultName : opt.name;
    sess->command = commandLine;
    sess->workingDir = opt.cwd.empty() ? GetUserProfileDir() : opt.cwd;
    sess->cols = cols;
    sess->rows = rows;
    sess->maxHistoryBytes = impl_->historyBytes.load();

    sess->buffer = std::make_unique<TerminalBuffer>(cols, rows);
    sess->emulator = std::make_unique<TerminalEmulator>();
    sess->emulator->reset(sess->buffer.get());
    sess->pty = std::make_unique<ConPtySession>();
    if (!sess->workingDir.empty()) {
        sess->pty->SetWorkingDirectory(Utf8ToWideLocal(sess->workingDir));
    }

    std::weak_ptr<ManagedSession> weakSess = sess;
    sess->emulator->setResponseCallback([weakSess](const std::wstring& resp) {
        if (auto sp = weakSess.lock()) {
            // Runs inside emulator->process(), i.e. with outputMutex held.
            // Someone must answer: ConPTY waits ~3 s for DA1 at startup and, after a
            // resize, ~500 ms for each CPR. It keeps asking until it gets a reply, which
            // PowerShell triggers on every output line.
            for (const auto& kv : sp->subscribers) {
                if (kv.second.answersQueries) return;
            }
            if (sp->pty) sp->pty->WriteFront(resp);
        }
    });

    sess->pty->SetOutputCallback([weakSess](const char* data, size_t len) {
        if (!data || len == 0) return;
        auto sp = weakSess.lock();
        if (!sp) return;

        std::lock_guard<std::mutex> lock(sp->outputMutex);
        // Append to bounded raw history buffer (O(1) per chunk, no 32 MiB shifts).
        const size_t limit = sp->maxHistoryBytes;
        if (len >= limit) {
            sp->rawChunks.clear();
            sp->rawChunks.emplace_back(data + (len - limit), limit);
            sp->rawTotalBytes = limit;
        } else {
            sp->rawChunks.emplace_back(data, len);
            sp->rawTotalBytes += len;
            if (sp->rawTotalBytes > limit) {
                size_t drop = sp->rawTotalBytes - limit;
                while (drop > 0 && !sp->rawChunks.empty()) {
                    std::string& front = sp->rawChunks.front();
                    if (front.size() <= drop) {
                        drop -= front.size();
                        sp->rawTotalBytes -= front.size();
                        sp->rawChunks.pop_front();
                    } else {
                        front.erase(0, drop);
                        sp->rawTotalBytes -= drop;
                        drop = 0;
                    }
                }
            }
        }

        // Keep headless emulator updated.
        if (sp->emulator) {
            std::wstring ws = Utf8ToWideLocal(std::string(data, len));
            if (!ws.empty()) {
                sp->emulator->process(ws);
            }
        }

        // Fan out to live subscribers while holding outputMutex so replay+live ordering is exact.
        for (auto& kv : sp->subscribers) {
            if (kv.second.onOutput) {
                kv.second.onOutput(data, len);
            }
        }
    });

    auto extraEnv = ParseEnvList(opt.env);
    if (!sess->pty->Start(Utf8ToWideLocal(commandLine), cols, rows, extraEnv)) {
        outError = "ConPtySession::Start failed: " + WideToUtf8Local(sess->pty->LastError());
        if (outErrorCode) *outErrorCode = wcs::ErrorCode::ShellStartFailed;
        return false;
    }

    sess->pid = sess->pty->ProcessId();
    HANDLE rawProc = sess->pty->GetProcessHandle();
    if (rawProc) {
        HANDLE dupProc = nullptr;
        if (DuplicateHandle(GetCurrentProcess(), rawProc,
                            GetCurrentProcess(), &dupProc,
                            SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE,
                            FALSE, 0)) {
            sess->dupProcessHandle = dupProc;
        }

        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        if (job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
            jeli.BasicLimitInformation.LimitFlags =
                JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
                JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
            SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
            if (AssignProcessToJobObject(job, rawProc)) {
                sess->jobHandle = job;
            } else {
                CloseHandle(job);
            }
        }
    }

    // Register in map before launching wait thread.
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->sessions[sess->id] = sess;
    }

    // Wait thread monitors process exit and notifies subscribers.
    HANDLE waitHandle = sess->dupProcessHandle;
    if (waitHandle) {
        sess->waitThread = std::thread([sess, waitHandle]() {
            WaitForSingleObject(waitHandle, INFINITE);
            DWORD code = 0;
            GetExitCodeProcess(waitHandle, &code);
            sess->exitCode = static_cast<int32_t>(code);

            SessionState finalState = SessionState::Completed;
            if (sess->killRequested.load()) {
                finalState = SessionState::Killed;
            } else if (code != 0) {
                finalState = SessionState::Failed;
            }
            sess->state = static_cast<uint8_t>(finalState);

            // Snapshot exit callbacks and invoke outside outputMutex.
            std::vector<ExitCallback> callbacks;
            {
                std::lock_guard<std::mutex> lock(sess->outputMutex);
                for (auto& kv : sess->subscribers) {
                    if (kv.second.onExit) callbacks.push_back(kv.second.onExit);
                }
            }
            for (auto& cb : callbacks) {
                cb(static_cast<int32_t>(code), finalState);
            }
        });
    }

    outSnap = sess->Snapshot();
    return true;
}

std::vector<wcs::SessionInfo> PtySessionManager::ListSessions() const {
    std::vector<wcs::SessionInfo> result;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        result.reserve(impl_->sessions.size());
        for (const auto& kv : impl_->sessions) {
            const auto& sess = kv.second;
            if (!sess) continue;
            wcs::SessionInfo info;
            info.id = sess->id;
            info.state = sess->state.load();
            info.name = sess->name;
            info.command = sess->command;
            result.push_back(std::move(info));
        }
    }
    std::stable_sort(result.begin(), result.end(),
                     [](const wcs::SessionInfo& a, const wcs::SessionInfo& b) {
                         const bool ar = (a.state == 0);
                         const bool br = (b.state == 0);
                         if (ar != br) return ar;
                         return a.id < b.id;
                     });
    return result;
}

bool PtySessionManager::GetSession(uint32_t sessionId, PtySessionSnapshot& outSnap) const {
    auto sess = impl_->Find(sessionId);
    if (!sess) return false;
    outSnap = sess->Snapshot();
    return true;
}

int PtySessionManager::AttachSubscriber(uint32_t sessionId,
                                        OutputCallback onOutput,
                                        ExitCallback onExit,
                                        bool answersQueries,
                                        std::string& outReplay,
                                        PtySessionSnapshot& outSnap,
                                        std::string& outError) {
    auto sess = impl_->Find(sessionId);
    if (!sess) {
        outError = "session not found: " + std::to_string(sessionId);
        return -1;
    }

    int subId = 0;
    {
        std::lock_guard<std::mutex> lock(sess->outputMutex);
        outReplay.clear();
        outReplay.reserve(sess->rawTotalBytes);
        for (const auto& chunk : sess->rawChunks) outReplay.append(chunk);
        subId = ++sess->nextSubId;
        sess->subscribers[subId] = ManagedSession::Subscriber{
            std::move(onOutput), std::move(onExit), answersQueries
        };
        sess->subscriberCount = sess->subscribers.size();
    }
    outSnap = sess->Snapshot();
    return subId;
}

void PtySessionManager::RemoveSubscriber(uint32_t sessionId, int subId) {
    auto sess = impl_->Find(sessionId);
    if (!sess) return;
    std::lock_guard<std::mutex> lock(sess->outputMutex);
    sess->subscribers.erase(subId);
    sess->subscriberCount = sess->subscribers.size();
}

bool PtySessionManager::WriteInput(uint32_t sessionId, const void* data, size_t len,
                                   bool priority, std::string& outError) {
    auto sess = impl_->Find(sessionId);
    if (!sess) {
        outError = "session not found: " + std::to_string(sessionId);
        return false;
    }
    if (!sess->pty || !sess->pty->IsRunning()) {
        outError = "session is not running";
        return false;
    }
    bool ok = priority ? sess->pty->WriteFront(data, len)
                       : sess->pty->Write(data, len);
    if (!ok) outError = "failed to write to ConPTY";
    return ok;
}

bool PtySessionManager::ResizeSession(uint32_t sessionId, uint16_t cols, uint16_t rows,
                                      std::string& outError) {
    auto sess = impl_->Find(sessionId);
    if (!sess) {
        outError = "session not found: " + std::to_string(sessionId);
        return false;
    }
    const uint16_t clampedCols = static_cast<uint16_t>(
        std::clamp<int>(cols, wcs::kMinColumns, wcs::kMaxDimension));
    const uint16_t clampedRows = static_cast<uint16_t>(
        std::clamp<int>(rows, wcs::kMinRows, wcs::kMaxDimension));

    sess->cols = clampedCols;
    sess->rows = clampedRows;

    // Resize the headless buffer first: ConPTY asks for the cursor position right
    // after a resize and the reply must use the new size.
    {
        std::lock_guard<std::mutex> lock(sess->outputMutex);
        if (sess->buffer) {
            sess->buffer->resize(clampedCols, clampedRows);
        }
    }
    if (sess->pty && sess->pty->IsRunning()) {
        sess->pty->Resize(clampedCols, clampedRows);
    }
    return true;
}

bool PtySessionManager::KillSession(uint32_t sessionId, std::string& outError) {
    auto sess = impl_->Find(sessionId);
    if (!sess) {
        outError = "session not found: " + std::to_string(sessionId);
        return false;
    }
    sess->Shutdown(true);
    return true;
}

void PtySessionManager::KillAllSessions() {
    std::vector<std::shared_ptr<ManagedSession>> all;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        for (auto& kv : impl_->sessions) {
            all.push_back(kv.second);
        }
    }
    for (auto& sess : all) {
        if (sess) sess->Shutdown(true);
    }
}

} // namespace wcs_server
