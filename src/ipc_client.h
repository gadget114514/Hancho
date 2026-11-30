#pragma once

#include <string>
#include <vector>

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
