#include "wcs_gui.h"
#include "wcs_server.h"
#include "wcsp/endpoint.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "nlohmann/json.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

std::atomic<bool> g_stopRequested{false};
HANDLE g_stopEvent = nullptr;

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    switch (ctrlType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        g_stopRequested = true;
        if (g_stopEvent) SetEvent(g_stopEvent);
        return TRUE;
    default:
        return FALSE;
    }
}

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

std::string ReadFileUtf8(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 1024 * 1024) {
        CloseHandle(h);
        return {};
    }
    std::string out(static_cast<size_t>(sz.QuadPart), '\0');
    DWORD readBytes = 0;
    ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &readBytes, nullptr);
    CloseHandle(h);
    out.resize(readBytes);
    return out;
}

bool WriteFileAtomic(const std::wstring& path, const std::string& body) {
    std::wstring tmp = path + L".tmp." + std::to_wstring(GetCurrentProcessId());
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(h, body.data(), static_cast<DWORD>(body.size()), &written, nullptr);
    FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || written != body.size()) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    wcs::ApplyOwnerOnlyAcl(tmp, nullptr);
    if (!MoveFileExW(tmp.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

void PrintUsage() {
    std::printf(
        "Usage: WinConsoleServer.exe [options]\n"
        "\n"
        "Options:\n"
        "  --port <N>             TCP listen port (default: ephemeral local, 9139 with --remote)\n"
        "  --host <addr>          Bind address (default: 127.0.0.1 local, 0.0.0.0 with --remote)\n"
        "  --token <token>        Authentication token (required; auto-generated if omitted)\n"
        "  --remote               Enable remote TCP listening (requires non-empty token; no TLS)\n"
        "  --config <path>        Path to WCSP config.json\n"
        "  --data-dir <dir>       WCSP data directory (default: %%LOCALAPPDATA%%\\WinConsoleServer)\n"
        "  --endpoint <path>      Path to endpoint.json\n"
        "  --no-single-instance   Disable single-instance mutex check\n"
        "  --gui                  Show the WinConsoleServer window on startup\n"
        "  --headless             Run without system tray icon or GUI window\n"
        "  --version              Print version and exit\n"
        "  --help                 Show this help message\n");
}

} // namespace

int main(int argc, char** argv) {
    bool cliHasPort = false;
    uint16_t cliPort = 0;
    bool cliHasHost = false;
    std::string cliHost;
    bool cliHasToken = false;
    std::string cliToken;
    bool cliHasRemote = false;
    bool cliRemote = false;
    bool cliNoSingleInstance = false;
    bool cliShowGui = false;
    bool cliHeadless = false;
    std::wstring cliDataDir;
    std::wstring cliConfigPath;
    std::wstring cliEndpointPath;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            PrintUsage();
            return 0;
        }
        if (arg == "--version" || arg == "-v") {
#ifdef PC_VERSION
            std::printf("WinConsoleServer %s\n", PC_VERSION);
#else
            std::printf("WinConsoleServer 0.0.0\n");
#endif
            return 0;
        }
        if (arg == "--remote") {
            cliHasRemote = true;
            cliRemote = true;
            continue;
        }
        if (arg == "--no-single-instance") {
            cliNoSingleInstance = true;
            continue;
        }
        if (arg == "--gui") {
            cliShowGui = true;
            continue;
        }
        if (arg == "--headless") {
            cliHeadless = true;
            continue;
        }
        if (arg == "--port" && i + 1 < argc) {
            int p = std::atoi(argv[++i]);
            if (p < 0 || p > 65535) {
                std::fprintf(stderr, "error: invalid --port value\n");
                return 2;
            }
            cliHasPort = true;
            cliPort = static_cast<uint16_t>(p);
            continue;
        }
        if (arg == "--host" && i + 1 < argc) {
            cliHasHost = true;
            cliHost = argv[++i];
            continue;
        }
        if (arg == "--token" && i + 1 < argc) {
            cliHasToken = true;
            cliToken = argv[++i];
            continue;
        }
        if (arg == "--config" && i + 1 < argc) {
            cliConfigPath = Utf8ToWideLocal(argv[++i]);
            continue;
        }
        if (arg == "--data-dir" && i + 1 < argc) {
            cliDataDir = Utf8ToWideLocal(argv[++i]);
            continue;
        }
        if (arg == "--endpoint" && i + 1 < argc) {
            cliEndpointPath = Utf8ToWideLocal(argv[++i]);
            continue;
        }
        std::fprintf(stderr, "error: unknown or incomplete option: %s\n", arg.c_str());
        PrintUsage();
        return 2;
    }

    if (cliHasToken && cliToken.empty()) {
        std::fprintf(stderr, "error: --token cannot be empty\n");
        return 2;
    }

    wcs_server::WcsServerConfig cfg;
    cfg.dataDir = cliDataDir.empty() ? wcs::GetDefaultWcsDir() : cliDataDir;
    cfg.configPath = cliConfigPath.empty() ? (cfg.dataDir + L"\\config.json") : cliConfigPath;
    cfg.endpointPath = cliEndpointPath.empty() ? wcs::GetDefaultEndpointPath(cfg.dataDir) : cliEndpointPath;
    cfg.logPath = cfg.dataDir + L"\\server.log";
    cfg.singleInstance = !cliNoSingleInstance;

    std::string dirErr;
    if (!wcs::EnsureDirectoryExists(cfg.dataDir, &dirErr)) {
        std::fprintf(stderr, "error: %s\n", dirErr.c_str());
        return 1;
    }

    // Load dedicated WCSP config.json (independent of core config.json / hosts.json).
    nlohmann::json j = nlohmann::json::object();
    std::string cfgText = ReadFileUtf8(cfg.configPath);
    if (!cfgText.empty()) {
        nlohmann::json parsed = nlohmann::json::parse(cfgText, nullptr, false);
        if (parsed.is_object()) j = parsed;
    }

    std::string cfgHost = "0.0.0.0";
    uint16_t cfgPort = 9139;
    uint16_t cfgLocalPort = 0;

    if (j.contains("remote") && j["remote"].is_boolean()) cfg.remote = j["remote"].get<bool>();
    if (j.contains("host") && j["host"].is_string()) cfgHost = j["host"].get<std::string>();
    if (j.contains("port") && j["port"].is_number_integer()) {
        int64_t p = j["port"].get<int64_t>();
        if (p >= 0 && p <= 65535) cfgPort = static_cast<uint16_t>(p);
    }
    if (j.contains("local_port") && j["local_port"].is_number_integer()) {
        int64_t p = j["local_port"].get<int64_t>();
        if (p >= 0 && p <= 65535) cfgLocalPort = static_cast<uint16_t>(p);
    }
    if (j.contains("token") && j["token"].is_string()) cfg.token = j["token"].get<std::string>();
    if (j.contains("history_bytes") && j["history_bytes"].is_number_integer()) {
        int64_t hb = j["history_bytes"].get<int64_t>();
        if (hb >= 64 * 1024 && hb <= 64ll * 1024 * 1024) {
            cfg.historyBytes = static_cast<size_t>(hb);
        }
    }

    // Apply CLI overrides.
    if (cliHasRemote) cfg.remote = cliRemote;
    if (cfg.remote) {
        cfg.host = cliHasHost ? cliHost : cfgHost;
        cfg.port = cliHasPort ? cliPort : cfgPort;
    } else {
        cfg.host = cliHasHost ? cliHost : std::string("127.0.0.1");
        cfg.port = cliHasPort ? cliPort : cfgLocalPort;
    }
    if (cliHasToken) cfg.token = cliToken;

    bool configDirty = false;
    if (cfg.token.empty()) {
        cfg.token = wcs_server::GenerateWcsToken();
        j["token"] = cfg.token;
        configDirty = true;
    }
    if (!j.contains("remote")) { j["remote"] = false; configDirty = true; }
    if (!j.contains("host")) { j["host"] = cfgHost; configDirty = true; }
    if (!j.contains("port")) { j["port"] = cfgPort; configDirty = true; }
    if (!j.contains("history_bytes")) { j["history_bytes"] = cfg.historyBytes; configDirty = true; }

    // Only persist defaults when not using explicit CLI-only overrides on an existing file,
    // or when config.json does not exist yet / had no token.
    if (configDirty && !cliHasToken) {
        WriteFileAtomic(cfg.configPath, j.dump(2) + "\n");
    }

    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    wcs_server::WcsServer server;
    std::string startErr;
    if (!server.Start(cfg, startErr)) {
        std::fprintf(stderr, "error: failed to start WinConsoleServer: %s\n", startErr.c_str());
        return 1;
    }

    const std::wstring stopEventName = cfg.singleInstance
                                           ? wcs::BuildStopEventName(cfg.dataDir)
                                           : std::wstring();
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE,
                               stopEventName.empty() ? nullptr : stopEventName.c_str());
    if (g_stopEvent) ResetEvent(g_stopEvent);

    std::printf("WinConsoleServer listening on %s:%u (remote=%s, endpoint=%s)\n",
                server.BindHost().c_str(),
                static_cast<unsigned>(server.Port()),
                server.RemoteEnabled() ? "true" : "false",
                WideToUtf8Local(server.EndpointPath()).c_str());
    std::fflush(stdout);

    // Wait until Ctrl+C / Ctrl+Break / Close / named stop event (or tray Exit).
    if (cliHeadless) {
        while (!g_stopRequested.load()) {
            if (g_stopEvent) {
                if (WaitForSingleObject(g_stopEvent, 500) == WAIT_OBJECT_0) {
                    break;
                }
            } else {
                Sleep(500);
            }
        }
    } else {
        wcs_server::RunWcsGui(server, cfg, g_stopRequested, g_stopEvent, cliShowGui);
    }

    server.Stop();
    if (g_stopEvent) CloseHandle(g_stopEvent);
    return 0;
}
