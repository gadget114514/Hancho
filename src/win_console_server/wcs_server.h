#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "wcsp/protocol.h"

namespace wcs_server {

struct WcsServerConfig {
    std::wstring dataDir;       // Default: %LOCALAPPDATA%\WinConsoleServer
    std::wstring configPath;    // Default: <dataDir>\config.json
    std::wstring endpointPath;  // Default: <dataDir>\endpoint.json
    std::wstring logPath;       // Default: <dataDir>\server.log

    bool remote = false;
    std::string host;           // Default: "127.0.0.1" (local) or "0.0.0.0" (remote)
    uint16_t port = 0;          // Default: 0 (ephemeral local) or 9139 (remote)
    std::string token;          // Auto-generated if empty
    size_t historyBytes = 32ull * 1024 * 1024;
    bool singleInstance = true;
};

// Standalone WCSP terminal server (no dependency on Hancho core).
class WcsServer {
public:
    WcsServer();
    ~WcsServer();

    WcsServer(const WcsServer&) = delete;
    WcsServer& operator=(const WcsServer&) = delete;

    bool Start(const WcsServerConfig& config, std::string& outError);
    void Stop();

    bool IsRunning() const;
    uint16_t Port() const;
    std::string BindHost() const;
    bool RemoteEnabled() const;
    std::string Token() const;
    std::wstring EndpointPath() const;

    std::vector<wcs::SessionInfo> ListSessions() const;
    bool KillSession(uint32_t sessionId, std::string& outError);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Generates a 32-character random hex token via BCryptGenRandom.
std::string GenerateWcsToken();

} // namespace wcs_server
