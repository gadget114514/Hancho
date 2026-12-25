#pragma once

#include "wcsp/protocol.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace wcs_server {

// Session states matching WCSP SessionInfo::state (0=running, 1=completed, 2=failed, 5=killed).
enum class SessionState : uint8_t {
    Running   = 0,
    Completed = 1,
    Failed    = 2,
    Killed    = 5,
};

struct PtySessionSnapshot {
    uint32_t id = 0;
    SessionState state = SessionState::Running;
    int32_t exitCode = 0;
    uint32_t pid = 0;
    uint16_t cols = 80;
    uint16_t rows = 24;
    std::string name;
    std::string command;
    std::string workingDir;
    size_t subscriberCount = 0;
};

struct PtyCreateOptions {
    std::string shell;   // "cmd", "powershell", "bash", "exec:<cmd>", or "" (default powershell)
    std::string name;    // optional display name
    std::string cwd;     // optional working directory (UTF-8; empty = USERPROFILE)
    uint16_t cols = 80;
    uint16_t rows = 24;
    std::vector<std::string> env; // KEY=VALUE
};

// Standalone ConPTY + Job Object + TerminalBuffer/TerminalEmulator session manager.
// Completely independent of Hancho core (ProcessManager / IpcServer / GUI).
class PtySessionManager {
public:
    using OutputCallback = std::function<void(const char* data, size_t len)>;
    using ExitCallback = std::function<void(int32_t exitCode, SessionState state)>;

    explicit PtySessionManager(size_t historyBytes = 32ull * 1024 * 1024);
    ~PtySessionManager();

    PtySessionManager(const PtySessionManager&) = delete;
    PtySessionManager& operator=(const PtySessionManager&) = delete;

    void SetHistoryBytes(size_t bytes);

    // Creates and starts a new ConPTY session assigned to a Job Object.
    bool CreateSession(const PtyCreateOptions& opt,
                       PtySessionSnapshot& outSnap,
                       std::string& outError,
                       wcs::ErrorCode* outErrorCode = nullptr);

    // Lists all sessions (running first, then by ascending ID).
    std::vector<wcs::SessionInfo> ListSessions() const;

    // Gets a point-in-time snapshot of a session.
    bool GetSession(uint32_t sessionId, PtySessionSnapshot& outSnap) const;

    // Atomically captures current replay history and registers output/exit callbacks.
    // answersQueries: this client replies to terminal queries (DA/DSR/CPR) itself, so
    // the headless emulator stays quiet while it is attached.
    // Returns subscriber ID (> 0) on success, or -1 on failure.
    int AttachSubscriber(uint32_t sessionId,
                         OutputCallback onOutput,
                         ExitCallback onExit,
                         bool answersQueries,
                         std::string& outReplay,
                         PtySessionSnapshot& outSnap,
                         std::string& outError);

    void RemoveSubscriber(uint32_t sessionId, int subId);

    bool WriteInput(uint32_t sessionId, const void* data, size_t len,
                    bool priority, std::string& outError);

    bool ResizeSession(uint32_t sessionId, uint16_t cols, uint16_t rows,
                       std::string& outError);

    // Kills the entire process tree (via Job Object + TerminateProcess) and closes ConPTY.
    bool KillSession(uint32_t sessionId, std::string& outError);

    // Terminates all running sessions (used on server shutdown).
    void KillAllSessions();

private:
    struct ManagedSession;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wcs_server
