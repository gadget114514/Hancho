#pragma once

#include <cstdint>
#include <string>

namespace wcs {

struct EndpointInfo {
    uint32_t pid = 0;
    std::string host = "127.0.0.1";      // Connectable host for local clients
    std::string bind_host = "127.0.0.1"; // Actual listener bind address
    uint16_t port = 0;
    bool remote = false;
    std::string token;
    std::string started_at;
    std::string version;
};

enum class EndpointStatus {
    Live,
    Missing,
    Invalid,
    StalePidDead,
    StaleUnreachable,
};

// Returns default WCSP data directory: %LOCALAPPDATA%\WinConsoleServer
// (overridable via WCS_DATA_DIR or HANCHO_WCSP_DIR environment variable).
std::wstring GetDefaultWcsDir();

// Joins <wcspDir>\endpoint.json.
std::wstring GetDefaultEndpointPath(const std::wstring& wcspDir = {});

// Ensures the directory (and parents) exist.
bool EnsureDirectoryExists(const std::wstring& dirPath, std::string* error = nullptr);

// Writes endpoint.json atomically and restricts its DACL to the current user.
bool WriteEndpointFile(const std::wstring& path, const EndpointInfo& info,
                       std::string* error = nullptr);

// Reads endpoint.json without probing liveness.
bool ReadEndpointFile(const std::wstring& path, EndpointInfo& out,
                      std::string* error = nullptr);

// Removes endpoint.json only if its recorded PID matches expectedPid.
bool RemoveEndpointFileIfOwned(const std::wstring& path, uint32_t expectedPid);

// Checks whether a Windows process with the given PID is still running.
bool IsProcessAlive(uint32_t pid);

// Performs a short non-blocking TCP connect probe to host:port.
bool ProbeEndpointTcp(const std::string& host, uint16_t port, int timeoutMs = 400);

// Reads endpoint.json and checks if the server is actually live or stale.
EndpointStatus CheckEndpointStatus(const std::wstring& path, EndpointInfo& out,
                                   std::string* detail = nullptr,
                                   int tcpTimeoutMs = 400);

// Removes a stale endpoint file if its PID is dead or unreachable.
// Returns true if a stale file was removed.
bool CleanupStaleEndpointFile(const std::wstring& path, std::string* reason = nullptr);

// Builds a deterministic single-instance mutex name scoped to wcspDir:
//   Local\HanchoWinConsoleServer_<16-hex-fnv1a64>
std::wstring BuildSingleInstanceMutexName(const std::wstring& wcspDir);

// Builds a deterministic named stop event scoped to wcspDir:
//   Local\HanchoWinConsoleServerStop_<16-hex-fnv1a64>
std::wstring BuildStopEventName(const std::wstring& wcspDir);

// Applies an owner-only protected DACL (current user GENERIC_ALL) to a file.
bool ApplyOwnerOnlyAcl(const std::wstring& filePath, std::string* error = nullptr);

} // namespace wcs
