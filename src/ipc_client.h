#pragma once

#include <string>
#include <vector>
#include <mutex>

namespace pc {

enum class AutoStartMode {
    Gui,
    Headless,
    Off
};

// Global process-level opt-out for auto-start (--no-autostart).
void SetNoAutoStart(bool noAutoStart);
bool GetNoAutoStart();

// Resolves auto-start mode from --no-autostart and HANCHO_AUTOSTART
// ("gui" / "headless" / "off"). Defaults to Gui when neither is set.
// When envValue is non-null, uses it instead of reading HANCHO_AUTOSTART.
AutoStartMode ResolveAutoStartMode(bool noAutoStartFlag = GetNoAutoStart(),
                                   const char* envValue = nullptr);
bool HasAutoStartEnvVar();
bool ShouldSuppressDialogs();

// Client helper: auto-starts the GUI Dashboard if not running, sends request, returns JSON response
//
// timeoutMs bounds how long the client waits for the answer (0 = wait forever).
// When the wait times out, outTimedOut is set to true so the caller can tell a
// timeout apart from a connection failure and must not repeat the request.
bool SendIpcRequest(const std::string& reqJson, std::string& outRespJson, std::string& outError,
                     bool autoStartGui = true, int timeoutMs = 0, bool* outTimedOut = nullptr);

// Long-lived client that keeps one Named Pipe handle (and reusable overlapped event handles)
// open across requests. A broken pipe is closed and reconnected automatically once; callers
// keep the same request/response contract as SendIpcRequest.
class IpcPersistentClient {
public:
    IpcPersistentClient();
    ~IpcPersistentClient();

    IpcPersistentClient(const IpcPersistentClient&) = delete;
    IpcPersistentClient& operator=(const IpcPersistentClient&) = delete;

    bool Send(const std::string& reqJson, std::string& outRespJson, std::string& outError,
              bool autoStartGui = false, int timeoutMs = 0, bool* outTimedOut = nullptr);
    bool Send(const std::string& reqJson, std::string& outRespJson, std::string& outError,
              int timeoutMs);
    bool SendRequest(const std::string& reqJson, std::string& outRespJson, std::string& outError,
                     bool autoStartGui = false, int timeoutMs = 0, bool* outTimedOut = nullptr);
    bool Request(const std::string& reqJson, std::string& outRespJson, std::string& outError,
                 bool autoStartGui = false, int timeoutMs = 0, bool* outTimedOut = nullptr);
    bool Request(const std::string& reqJson, std::string& outRespJson, std::string& outError,
                 int timeoutMs);
    bool Call(const std::string& reqJson, std::string& outRespJson, std::string& outError,
              bool autoStartGui = false, int timeoutMs = 0, bool* outTimedOut = nullptr);

    bool IsConnected() const;
    void Close();

private:
    bool ConnectLocked(std::string& outError, bool autoStartGui, int timeoutMs, bool recover);
    void CloseLocked();
    bool SendOnPipeLocked(void* hPipe, const std::string& reqJson, std::string& outRespJson,
                          std::string& outError, int timeoutMs, size_t& outWireSent,
                          size_t& outWireRecv, bool* outTimedOut, bool& outBrokenPipe);

    void* pipe_ = nullptr;
    void* ioEvent_ = nullptr;
    std::wstring connectedPipeName_;
    mutable std::mutex mutex_;
};

// Total bytes exchanged with the core over the named pipe since startup (request + response,
// as sent on the wire). The dashboard samples it to show the traffic rate.
unsigned long long IpcTrafficBytes();

// Debug record of recent core traffic, kept in memory by SendIpcRequest. Each entry holds the
// request as the caller built it (before msgpack/deflate) and the response after decoding.
// Bodies longer than kIpcLogBodyMax bytes are cut and marked.
struct IpcLogEntry {
    unsigned long long seq = 0;
    std::string time;      // local time, HH:MM:SS.mmm
    std::string action;
    size_t wireSent = 0;   // bytes written to the pipe
    size_t wireRecv = 0;   // bytes read from the pipe
    unsigned long long elapsedMs = 0;
    bool ok = false;
    std::string request;   // JSON before the msgpack/deflate wrapper
    std::string response;  // JSON after decoding
};
constexpr size_t kIpcLogBodyMax = 32 * 1024;
std::vector<IpcLogEntry> IpcLogSnapshot();  // oldest first
void IpcLogClear();
// Recording is off by default and costs nothing while off. The dashboard's log dialog turns it
// on while it is open; calls that start while it is off are not recorded.
void IpcLogSetRecording(bool on);

} // namespace pc
