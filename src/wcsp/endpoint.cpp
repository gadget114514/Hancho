#include "endpoint.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <aclapi.h>
#include <shlobj.h>

#include "nlohmann/json.hpp"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <fstream>
#include <sstream>
#include <vector>

namespace wcs {
namespace {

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

std::wstring GetParentDir(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return {};
    return path.substr(0, pos);
}

std::wstring CanonicalizePathForHash(const std::wstring& path) {
    if (path.empty()) return {};
    wchar_t full[MAX_PATH * 4] = {};
    DWORD n = GetFullPathNameW(path.c_str(), static_cast<DWORD>(std::size(full)), full, nullptr);
    std::wstring s = (n > 0 && n < std::size(full)) ? std::wstring(full, n) : path;
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) {
        s.pop_back();
    }
    for (wchar_t& ch : s) {
        if (ch == L'/') ch = L'\\';
        ch = static_cast<wchar_t>(towlower(ch));
    }
    return s;
}

uint64_t Fnv1a64(const std::wstring& s) {
    uint64_t h = 14695981039346656037ull;
    for (wchar_t ch : s) {
        h ^= static_cast<uint64_t>(ch & 0xFF);
        h *= 1099511628211ull;
        h ^= static_cast<uint64_t>((ch >> 8) & 0xFF);
        h *= 1099511628211ull;
    }
    return h;
}

} // namespace

std::wstring GetDefaultWcsDir() {
    wchar_t envBuf[MAX_PATH * 2] = {};
    DWORD envLen = GetEnvironmentVariableW(L"WCS_DATA_DIR", envBuf,
                                           static_cast<DWORD>(std::size(envBuf)));
    if (envLen > 0 && envLen < std::size(envBuf)) {
        return std::wstring(envBuf, envLen);
    }
    envLen = GetEnvironmentVariableW(L"HANCHO_WCSP_DIR", envBuf,
                                     static_cast<DWORD>(std::size(envBuf)));
    if (envLen > 0 && envLen < std::size(envBuf)) {
        return std::wstring(envBuf, envLen);
    }

    PWSTR localAppData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) &&
        localAppData) {
        std::wstring base(localAppData);
        CoTaskMemFree(localAppData);
        return base + L"\\WinConsoleServer";
    }

    wchar_t buf[MAX_PATH * 2] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf,
                                      static_cast<DWORD>(std::size(buf)));
    if (n > 0 && n < std::size(buf)) {
        return std::wstring(buf, n) + L"\\WinConsoleServer";
    }

    return L".\\WinConsoleServer";
}

std::wstring GetDefaultEndpointPath(const std::wstring& wcspDir) {
    std::wstring dir = wcspDir.empty() ? GetDefaultWcsDir() : wcspDir;
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) {
        dir.pop_back();
    }
    return dir + L"\\endpoint.json";
}

bool EnsureDirectoryExists(const std::wstring& dirPath, std::string* error) {
    if (dirPath.empty()) return true;
    std::wstring current;
    size_t i = 0;
    // Preserve drive prefix (e.g. "C:\") or UNC prefix ("\\server\share\")
    if (dirPath.size() >= 2 && dirPath[1] == L':') {
        current = dirPath.substr(0, 2);
        i = 2;
        if (i < dirPath.size() && (dirPath[i] == L'\\' || dirPath[i] == L'/')) {
            current.push_back(L'\\');
            ++i;
        }
    }
    while (i < dirPath.size()) {
        size_t next = dirPath.find_first_of(L"\\/", i);
        std::wstring part = (next == std::wstring::npos)
                                ? dirPath.substr(i)
                                : dirPath.substr(i, next - i);
        if (!part.empty()) {
            if (!current.empty() && current.back() != L'\\') current.push_back(L'\\');
            current += part;
            if (!CreateDirectoryW(current.c_str(), nullptr)) {
                DWORD err = GetLastError();
                if (err != ERROR_ALREADY_EXISTS) {
                    if (error) {
                        *error = "CreateDirectoryW failed for " + WideToUtf8Local(current) +
                                 " (err=" + std::to_string(err) + ")";
                    }
                    return false;
                }
            }
        }
        if (next == std::wstring::npos) break;
        i = next + 1;
    }
    return true;
}

bool ApplyOwnerOnlyAcl(const std::wstring& filePath, std::string* error) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        if (error) *error = "OpenProcessToken failed";
        return false;
    }

    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        CloseHandle(token);
        if (error) *error = "GetTokenInformation size failed";
        return false;
    }

    std::vector<BYTE> userBuf(needed);
    if (!GetTokenInformation(token, TokenUser, userBuf.data(), needed, &needed)) {
        CloseHandle(token);
        if (error) *error = "GetTokenInformation failed";
        return false;
    }
    CloseHandle(token);

    auto* tokenUser = reinterpret_cast<TOKEN_USER*>(userBuf.data());

    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = GENERIC_ALL;
    ea.grfAccessMode = SET_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(tokenUser->User.Sid);

    PACL newDacl = nullptr;
    DWORD rc = SetEntriesInAclW(1, &ea, nullptr, &newDacl);
    if (rc != ERROR_SUCCESS || !newDacl) {
        if (error) *error = "SetEntriesInAclW failed (err=" + std::to_string(rc) + ")";
        return false;
    }

    std::wstring mutablePath = filePath;
    rc = SetNamedSecurityInfoW(
        mutablePath.data(),
        SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
        nullptr, nullptr, newDacl, nullptr);
    LocalFree(newDacl);

    if (rc != ERROR_SUCCESS) {
        if (error) *error = "SetNamedSecurityInfoW failed (err=" + std::to_string(rc) + ")";
        return false;
    }
    return true;
}

bool WriteEndpointFile(const std::wstring& path, const EndpointInfo& info,
                       std::string* error) {
    std::wstring parent = GetParentDir(path);
    if (!parent.empty() && !EnsureDirectoryExists(parent, error)) {
        return false;
    }

    nlohmann::json j = {
        {"pid", info.pid},
        {"host", info.host},
        {"bind_host", info.bind_host},
        {"port", info.port},
        {"remote", info.remote},
        {"token", info.token},
        {"started_at", info.started_at},
        {"version", info.version},
    };
    const std::string body = j.dump(2) + "\n";

    std::wstring tmpPath = path + L".tmp." + std::to_wstring(GetCurrentProcessId());
    HANDLE h = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (error) *error = "CreateFileW failed for endpoint temp file";
        return false;
    }

    DWORD written = 0;
    BOOL ok = WriteFile(h, body.data(), static_cast<DWORD>(body.size()), &written, nullptr);
    FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || written != body.size()) {
        DeleteFileW(tmpPath.c_str());
        if (error) *error = "WriteFile failed for endpoint temp file";
        return false;
    }

    // Restrict ACL before moving into place (best-effort on filesystems without ACLs).
    std::string aclErr;
    ApplyOwnerOnlyAcl(tmpPath, &aclErr);

    if (!MoveFileExW(tmpPath.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD err = GetLastError();
        DeleteFileW(tmpPath.c_str());
        if (error) {
            *error = "MoveFileExW failed for endpoint file (err=" + std::to_string(err) + ")";
        }
        return false;
    }
    return true;
}

bool ReadEndpointFile(const std::wstring& path, EndpointInfo& out,
                      std::string* error) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (error) *error = "endpoint file not found";
        return false;
    }

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0 || size.QuadPart > 1024 * 1024) {
        CloseHandle(h);
        if (error) *error = "endpoint file is empty or too large";
        return false;
    }

    std::string content(static_cast<size_t>(size.QuadPart), '\0');
    DWORD readBytes = 0;
    BOOL ok = ReadFile(h, content.data(), static_cast<DWORD>(content.size()), &readBytes, nullptr);
    CloseHandle(h);
    if (!ok) {
        if (error) *error = "failed to read endpoint file";
        return false;
    }
    content.resize(readBytes);

    nlohmann::json j = nlohmann::json::parse(content, nullptr, false);
    if (!j.is_object()) {
        if (error) *error = "endpoint file contains invalid JSON";
        return false;
    }

    out = EndpointInfo{};
    out.pid = j.value("pid", 0u);
    out.host = j.value("host", std::string("127.0.0.1"));
    out.bind_host = j.value("bind_host", out.host);
    int port = j.value("port", 0);
    if (port <= 0 || port > 65535) {
        if (error) *error = "endpoint file has invalid port";
        return false;
    }
    out.port = static_cast<uint16_t>(port);
    out.remote = j.value("remote", false);
    out.token = j.value("token", std::string());
    out.started_at = j.value("started_at", std::string());
    out.version = j.value("version", std::string());
    if (out.token.empty()) {
        if (error) *error = "endpoint file is missing token";
        return false;
    }
    return true;
}

bool RemoveEndpointFileIfOwned(const std::wstring& path, uint32_t expectedPid) {
    EndpointInfo current;
    if (ReadEndpointFile(path, current, nullptr)) {
        if (current.pid != 0 && current.pid != expectedPid) {
            return false;
        }
    }
    return DeleteFileW(path.c_str()) != FALSE;
}

bool IsProcessAlive(uint32_t pid) {
    if (pid == 0) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!h) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    DWORD exitCode = 0;
    BOOL ok = GetExitCodeProcess(h, &exitCode);
    CloseHandle(h);
    return ok && exitCode == STILL_ACTIVE;
}

bool ProbeEndpointTcp(const std::string& host, uint16_t port, int timeoutMs) {
    if (host.empty() || port == 0) return false;

    WSADATA wsa{};
    bool wsaOk = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    if (!wsaOk) return false;

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* result = nullptr;
    int rc = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &result);
    if (rc != 0 || !result) {
        WSACleanup();
        return false;
    }

    bool reachable = false;
    for (addrinfo* ai = result; ai && !reachable; ai = ai->ai_next) {
        SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET) continue;

        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        int cr = connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
        if (cr == 0) {
            reachable = true;
        } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
            fd_set writeSet;
            FD_ZERO(&writeSet);
            FD_SET(s, &writeSet);
            timeval tv{};
            tv.tv_sec = timeoutMs / 1000;
            tv.tv_usec = (timeoutMs % 1000) * 1000;
            if (select(0, nullptr, &writeSet, nullptr, &tv) > 0) {
                int soErr = 0;
                int soLen = sizeof(soErr);
                if (getsockopt(s, SOL_SOCKET, SO_ERROR,
                               reinterpret_cast<char*>(&soErr), &soLen) == 0 &&
                    soErr == 0) {
                    reachable = true;
                }
            }
        }
        closesocket(s);
    }

    freeaddrinfo(result);
    WSACleanup();
    return reachable;
}

EndpointStatus CheckEndpointStatus(const std::wstring& path, EndpointInfo& out,
                                   std::string* detail, int tcpTimeoutMs) {
    DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        if (detail) *detail = "WinConsoleServer endpoint file does not exist (start WinConsoleServer.exe first)";
        return EndpointStatus::Missing;
    }

    std::string readErr;
    if (!ReadEndpointFile(path, out, &readErr)) {
        if (detail) *detail = "Invalid WinConsoleServer endpoint file: " + readErr;
        return EndpointStatus::Invalid;
    }

    if (out.pid != 0 && !IsProcessAlive(out.pid)) {
        if (detail) {
            *detail = "Stale endpoint.json: PID " + std::to_string(out.pid) +
                      " is no longer running";
        }
        return EndpointStatus::StalePidDead;
    }

    const std::string probeHost =
        (out.host.empty() || out.host == "0.0.0.0" || out.host == "::")
            ? std::string("127.0.0.1")
            : out.host;
    if (!ProbeEndpointTcp(probeHost, out.port, tcpTimeoutMs)) {
        if (detail) {
            *detail = "Stale endpoint.json: " + probeHost + ":" + std::to_string(out.port) +
                      " is not accepting connections";
        }
        return EndpointStatus::StaleUnreachable;
    }

    if (detail) *detail = "live";
    return EndpointStatus::Live;
}

bool CleanupStaleEndpointFile(const std::wstring& path, std::string* reason) {
    EndpointInfo info;
    std::string detail;
    EndpointStatus st = CheckEndpointStatus(path, info, &detail);
    if (st == EndpointStatus::StalePidDead ||
        st == EndpointStatus::StaleUnreachable ||
        st == EndpointStatus::Invalid) {
        if (reason) *reason = detail;
        return DeleteFileW(path.c_str()) != FALSE;
    }
    return false;
}

std::wstring BuildSingleInstanceMutexName(const std::wstring& wcspDir) {
    std::wstring canon = CanonicalizePathForHash(wcspDir.empty() ? GetDefaultWcsDir() : wcspDir);
    uint64_t h = Fnv1a64(canon);
    wchar_t buf[64] = {};
    swprintf_s(buf, L"Local\\HanchoWinConsoleServer_%016llx",
               static_cast<unsigned long long>(h));
    return std::wstring(buf);
}

std::wstring BuildStopEventName(const std::wstring& wcspDir) {
    std::wstring canon = CanonicalizePathForHash(wcspDir.empty() ? GetDefaultWcsDir() : wcspDir);
    uint64_t h = Fnv1a64(canon);
    wchar_t buf[64] = {};
    swprintf_s(buf, L"Local\\HanchoWinConsoleServerStop_%016llx",
               static_cast<unsigned long long>(h));
    return std::wstring(buf);
}

} // namespace wcs
