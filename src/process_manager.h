#pragma once

#include "common.h"
#include "llm_stream.h"
#include "platform/platform.h"
#ifdef _WIN32
#include "TerminalView.h"
#endif
#include <mutex>
#include <thread>
#include <memory>
#include <atomic>
#include <functional>

#ifndef _WIN32
class TerminalView;
#endif

namespace pc {

struct BatchCommandSpec {
    std::string id;
    std::string command;
};

struct BatchCommandResult {
    std::string id;
    int exitCode = -1;
    uint64_t elapsedMs = 0;
    std::string tail;
    bool skipped = false;
};

struct StartProcessRequest {
    std::string name;
    std::string commandLine;
    std::vector<BatchCommandSpec> batch;
    int batchMaxConcurrency = 4;
    bool batchFailFast = false;
    std::string workingDir;
    std::string logFile;     // optional custom log file path
    std::string doneFile;    // optional custom completion marker file path
    ExecMode mode = ExecMode::Pipe;
    bool openStdin = true;   // pipe mode: keep stdin writable; false closes it after launch so children see EOF
    int timeoutSec = 0;      // 0 = no limit
    int idleTimeoutSec = 0;  // 0 = no limit (output idle)
    int idleCpuSec = 0;      // if > 0, require CPU idle too (AND with output idle)
    int idleFirstEventSec = 0; // 0 = no limit (first normalized event idle)
    std::string estimatedEndTimeStr;  // optional estimated end time for display
    std::map<std::string, std::string> env;  // extra environment variables (UTF-8)
    std::vector<std::string> killExclude;    // image names excluded from tree kill (reserved)
    std::string jobKey;      // taskqueue job id (display / callback correlation)
    int jobId = 0;           // taskqueue numeric job id
    int attemptN = 0;        // taskqueue attempt number
    // Remote dispatch only: the instruction text travels with the request so the
    // remote host can write it under its own data directory.
    std::string instructionsText;
    int instructionsRev = 0;
    std::string agentType;   // "claude", "agy", "opencode", "auto", or ""
    bool jsonStream = false; // enable real-time JSONL stream parsing & logging
    std::string supervisorNotes; // context/instructions provided by supervisor LLM
    std::string supervisorGoal;  // high-level objective provided by supervisor LLM
};

struct ProcessSnapshot {
    int id = 0;
    std::string name;
    std::string commandLine;
    std::string workingDir;
    ExecMode mode = ExecMode::Pipe;
    ProcState state = ProcState::Running;
    bool suspended = false;
    DWORD rootPid = 0;
    DWORD exitCode = STILL_ACTIVE;
    std::string startTimeStr;
    std::string endTimeStr;
    int64_t startEpochSec = 0;
    int64_t endEpochSec = 0;
    std::string estimatedEndTimeStr;
    uint64_t startTickMs = 0;
    uint64_t endTickMs = 0;
    uint64_t lastOutputTickMs = 0;
    uint64_t elapsedMs = 0;
    uint64_t idleMs = 0;
    uint64_t cpuTimeMs = 0;
    uint64_t lastCpuActivityTickMs = 0;
    int timeoutSec = 0;
    int idleTimeoutSec = 0;
    int idleFirstEventSec = 0;
    std::vector<platform::ProcessTreeItem> processTreeSnapshot;
    uint32_t treeProcessCount = 0;
    uint64_t treeMemoryBytes = 0;
    uint64_t totalBytesRead = 0;
    uint64_t outputVersion = 0;
    std::string lastLinePreview;
    std::string logFilePath;
    std::string doneFilePath;
    HWND terminalHwnd = nullptr;
    std::string jobKey;
    int jobId = 0;
    int attemptN = 0;
    std::string agentType;
    bool jsonStream = false;
    std::string supervisorNotes;
    std::string supervisorGoal;
    std::string agentStatus;
    std::string currentTool;
    std::string currentToolAction;
    std::string lastThought;
    std::string lastMessage;
    std::string activity;          // LlmAgentState::activity
    std::string activityTarget;
    int64_t activitySinceEpochMs = 0;
    int stepCount = 0;
    int streamEventCount = 0;
    std::string streamFilePath;
};

class ProcessManager;

struct AgentExtractedResult {
    bool found = false;
    std::string result;
    std::string source;
    bool isError = false;
    bool truncated = false;
    ProcessSnapshot snap;
    LlmAgentState agentState;
};

// Shared helper to extract a worker's final response from its LLM stream (or fallback output),
// used by IPC run_agent/wait_agent (aliases run_worker/wait_worker) and by Behavior Tree agent nodes (${<id>.result}).
AgentExtractedResult ExtractAgentResult(ProcessManager& pm, int id, bool finished, int settleWaitMs = 100);

enum class WaitForReason {
    Matched,
    Exited,
    Timeout,
};

inline const char* WaitForReasonToString(WaitForReason r) {
    switch (r) {
        case WaitForReason::Matched: return "matched";
        case WaitForReason::Exited:  return "exited";
        case WaitForReason::Timeout: return "timeout";
    }
    return "timeout";
}

struct WaitForOutputResult {
    WaitForReason reason = WaitForReason::Timeout;
    bool matched = false;
    bool finished = false;
    std::string matchedLine;
    int lineNumber = 0;       // 1-based line number in clean output
    std::string newOutput;    // output written since baseline (or from start if fromStart=true)
    std::string error;        // non-empty on invalid regex or unknown process
};

class ProcessManager {
public:
    using CreateTerminalCallback = std::function<TerminalView*(
        const std::wstring& resolvedCmd,
        const std::wstring& cwd,
        std::function<void(const char*, size_t)> onOutput,
        std::wstring& outError)>;
    using DestroyTerminalCallback = std::function<void(TerminalView*)>;
    // Invoked on the monitor thread when a managed process reaches a terminal
    // state. endKind is one of: completed, failed, timed_out, idle_timed_out, killed.
    using ProcessFinishedCallback = std::function<void(int processId, int exitCode, const std::string& endKind)>;

    ProcessManager();
    ~ProcessManager();

    void SetProcessFinishedCallback(ProcessFinishedCallback cb) {
        std::lock_guard<std::mutex> lock(cbMutex_);
        finishedCb_ = std::move(cb);
    }

    // How often per-process CPU/memory metrics are sampled. 5 s is the default;
    // it is user-configurable from the dashboard's Performance settings.
    void SetMetricsIntervalMs(int ms) {
        if (ms < 1000) ms = 1000;
        if (ms > 60000) ms = 60000;
        metricsIntervalMs_.store(ms);
    }
    int GetMetricsIntervalMs() const { return metricsIntervalMs_.load(); }

    void SetTerminalCallbacks(CreateTerminalCallback createCb, DestroyTerminalCallback destroyCb) {
        createTerminalCb_ = std::move(createCb);
        destroyTerminalCb_ = std::move(destroyCb);
    }

    // Start a new managed process. Returns assigned process ID (>0) or -1 on error.
    int StartProcess(const StartProcessRequest& req, std::string& outError);

    // Send input string to stdin / ConPTY of process
    bool SendInput(int id, const std::string& text, bool appendNewline, std::string& outError);

    // Terminate process tree via Job Object
    bool KillProcess(int id, std::string& outError);

    // Stop/resume the process tree without killing it. Timeout and idle clocks
    // are frozen while suspended, so a paused job can be resumed later.
    bool SuspendProcess(int id, bool suspend, std::string& outError);

    // Terminate all running processes
    int KillAllRunning();

    // Remove finished processes from list
    int ClearFinished();
    bool RemoveProcess(int id);

    // Renumber all processes sequentially from #1 (requires no running processes).
    // Returns the number of renumbered processes, or -1 on error.
    int ResetProcessIds(std::string& outError);

    // Bring separate console window to foreground
    bool FocusProcessWindow(int id);

    // Get TerminalView* for a process ID (returns nullptr if not a ConPTY process)
    TerminalView* GetTerminalView(int id);

    // Terminal attachment (WCSP). Subscribers receive raw ConPTY bytes; only the
    // headless ConPTY path is supported for the server-side sessions.
    // AddTerminalSubscriber returns a subscription id (>0) or -1; `replay` receives
    // the tail of the raw output captured up to the moment the subscriber was added.
    int AddTerminalSubscriber(int id, std::function<void(const char*, size_t)> sink,
                              std::string& replay, std::string& err);
    void RemoveTerminalSubscriber(int id, int subId);
    // Raw ConPTY history kept per job and the maximum replay sent to a new
    // WCSP subscriber. Byte-based so deep scrollback costs a bounded amount of
    // memory (config.json "terminal.history_bytes").
    void SetTerminalHistoryBytes(size_t bytes) {
        terminalHistoryBytes_ = bytes;
        terminalReplayBytes_ = bytes;
    }
    size_t terminalHistoryBytes() const { return terminalHistoryBytes_; }
    bool WriteTerminalRaw(int id, const void* data, size_t len, bool front, std::string& err);
    bool ResizeTerminal(int id, int cols, int rows, std::string& err);

    // Get snapshot of a single process
    bool GetSnapshot(int id, ProcessSnapshot& outSnap);

    // Get snapshots of all managed processes
    std::vector<ProcessSnapshot> GetAllSnapshots();

    // Get process output log (reads from TerminalBuffer for ConPTY processes)
    bool GetOutput(int id, bool stripAnsi, int tailLines, std::string& outText, uint64_t* outVersion = nullptr);

    // LLM stream inspection and supervisor context
    bool GetAgentStream(int id, int tail, const std::string& typeFilter, uint64_t sinceSeq,
                        std::vector<LlmStreamEvent>& outEvents, LlmAgentState& outState);
    bool UpdateAgentInfo(int id, const std::string& notes, const std::string& goal);

    // Wait until a process finishes or maxWaitMs elapses (returns true if finished)
    bool WaitForExit(int id, uint32_t maxWaitMs);

    // Current byte length of clean output (used as baseline before SendInput + WaitForOutput).
    bool GetCleanOutputLength(int id, size_t& outLen);

    // Wait until new output matches `pattern` (ECMAScript regex), the process exits, or
    // `maxWaitMs` elapses (0 = unlimited). Only output written after the call starts counts
    // unless `fromStart` is true (or an explicit `baselineOffset` captured earlier is given).
    // Returns false if the process is not found or `pattern` is not a valid regex.
    bool WaitForOutput(int id, const std::string& pattern, uint32_t maxWaitMs, bool fromStart,
                       WaitForOutputResult& outResult, size_t baselineOffset = static_cast<size_t>(-1));

    // Get per-command results for a batch process (returns false if not found or not a batch)
    bool GetBatchResults(int id, std::vector<BatchCommandResult>& outResults);

private:
    struct ManagedProcess {
        int id = 0;
        std::string name;
        std::string commandLine;
        std::string workingDir;
        ExecMode mode = ExecMode::Pipe;
        std::atomic<ProcState> state{ProcState::Running};

        DWORD rootPid = 0;
        std::atomic<DWORD> exitCode{STILL_ACTIVE};

#ifdef _WIN32
        HANDLE hProcess = nullptr;
        HANDLE hThread = nullptr;
        std::unique_ptr<platform::IProcessTree> tree;
        HANDLE hStdinWrite = nullptr;
        HANDLE hStdoutRead = nullptr;
        HANDLE hEventPipe = nullptr;   // HANCHO_EVENT_PIPE server, one per process
        std::wstring eventPipeName;
        std::atomic<bool> eventPipeStop{false};
        bool eventPipeConnected = false;
        std::atomic<LlmStreamTracker*> eventTracker{nullptr};

        // Pseudo-PTY Terminal (src/Terminal + include)
        TerminalView* terminalView = nullptr;
        DestroyTerminalCallback destroyTerminalCb;

        // Headless ConPTY fallback when GUI callbacks are not registered
        std::unique_ptr<ConPtySession> headlessPty;
        std::unique_ptr<TerminalBuffer> headlessBuffer;
        std::unique_ptr<TerminalEmulator> headlessEmulator;
#else
        int stdinFd = -1;
        int stdoutFd = -1;
        int ptyFd = -1;
        bool ptyMode = false;
        std::unique_ptr<platform::IPty> pty;
        std::unique_ptr<platform::IProcessTree> tree;
        std::string eventEndpoint;
        std::shared_ptr<platform::IIpcServer> eventServer;
        std::atomic<bool> eventPipeStop{false};
        std::atomic<LlmStreamTracker*> eventTracker{nullptr};
        long exitStatus = -1;
        bool reaped = false;
#endif

        std::string startTimeStr;
        std::string endTimeStr;
        int64_t startEpochSec = 0;
        int64_t endEpochSec = 0;
        std::string estimatedEndTimeStr;
        uint64_t startTickMs = 0;
        uint64_t restoredElapsedMs = 0;
        std::atomic<uint64_t> endTickMs{0};
        std::atomic<uint64_t> lastOutputTickMs{0};
        std::atomic<uint64_t> cpuTime100ns{0};
        std::atomic<uint64_t> lastCpuActivityTickMs{0};
        uint64_t lastMetricsTickMs = 0;
        std::atomic<bool> suspended{false};
        std::atomic<uint64_t> suspendStartTickMs{0};
        std::atomic<uint64_t> suspendedTotalMs{0};
        int timeoutSec = 0;
        int idleTimeoutSec = 0;
        int idleCpuSec = 0;
        int idleFirstEventSec = 0;
        std::atomic<bool> firstEventReceived{false};
        std::vector<platform::ProcessTreeItem> processTreeSnapshot;
        std::string jobKey;
        int jobId = 0;
        int attemptN = 0;

        std::atomic<uint32_t> treeProcessCount{0};
        std::atomic<uint64_t> treeMemoryBytes{0};

        std::mutex outputMutex;
        std::map<int, std::function<void(const char*, size_t)>> terminalSubscribers;
        int nextTerminalSubId = 0;
        std::string rawOutput;
        std::string cleanOutput;
        std::string lastLinePreview;
        std::string logFilePath;
        std::wstring logFilePathWide;
        std::string doneFilePath;
        std::wstring doneFilePathWide;
        std::wstring defaultDoneFilePathWide;
        uint64_t totalBytesRead = 0;
        uint64_t outputVersion = 0;

        std::thread readerThread;
        std::atomic<bool> readerFinished{false};
        std::thread eventPipeThread;

        // Batch execution state (when !req.batch.empty())
        bool isBatch = false;
        std::vector<BatchCommandSpec> batchItems;
        int batchMaxConcurrency = 4;
        bool batchFailFast = false;
        std::map<std::string, std::string> batchEnv;
        std::vector<BatchCommandResult> batchResults;
        std::atomic<bool> batchCancelRequested{false};
        std::mutex batchChildrenMutex;
        std::vector<std::shared_ptr<platform::IProcessTree>> batchActiveTrees;
        std::thread batchThread;

        // LLM JSON output streaming tracker
        std::unique_ptr<LlmStreamTracker> streamTracker;
        std::string agentType;
        std::string supervisorNotes;
        std::string supervisorGoal;
        bool jsonStream = false;

        ~ManagedProcess();
    };

    void ReaderThreadFunc(std::shared_ptr<ManagedProcess> proc);
    void BatchThreadFunc(std::shared_ptr<ManagedProcess> proc);
    static void EventPipeThreadFunc(std::shared_ptr<ManagedProcess> proc);
    void MonitorThreadFunc();
    void UpdateJobMetrics(ManagedProcess& proc);
    void TerminateJobInternal(ManagedProcess& proc, ProcState finalState, const std::string& reasonMsg);
    void NotifyProcessFinished(ManagedProcess& proc, int exitCode, const std::string& endKind);
#ifdef _WIN32
    static void WriteDoneFile(ManagedProcess& proc, ProcState finalState, DWORD exitCode, const std::string& endTimeStr, uint64_t elapsedMs, const std::string& reasonMsg);
#else
    static void WriteDoneFile(ManagedProcess& proc, ProcState finalState, int exitCode, const std::string& endTimeStr, uint64_t elapsedMs, const std::string& reasonMsg);
#endif
    static ProcessSnapshot BuildSnapshot(ManagedProcess& p, uint64_t now);
    void SaveState();
    void LoadState();

    std::mutex mutex_;
    std::vector<std::shared_ptr<ManagedProcess>> processes_;
    int nextId_ = 1;
    std::atomic<bool> stopMonitor_{false};
    std::thread monitorThread_;
    std::atomic<int> metricsIntervalMs_{5000};
    CreateTerminalCallback createTerminalCb_;
    DestroyTerminalCallback destroyTerminalCb_;
    ProcessFinishedCallback finishedCb_;
    size_t terminalHistoryBytes_ = 2 * 1024 * 1024;
    size_t terminalReplayBytes_ = 512 * 1024;
    std::mutex cbMutex_;
};

} // namespace pc
