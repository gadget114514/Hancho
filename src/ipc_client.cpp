#include "ipc_client.h"
#include "ipc_framing.h"
#include "common.h"
#include <wincrypt.h>
#include <atomic>
#include <deque>
#include <fstream>
#include <mutex>
#include <cstdlib>
#include <cctype>

namespace pc {

static std::atomic<bool> g_noAutoStart{false};

void SetNoAutoStart(bool noAutoStart) {
    g_noAutoStart.store(noAutoStart);
}

bool GetNoAutoStart() {
    return g_noAutoStart.load();
}

static std::string ReadEnvUtf8(const wchar_t* name) {
    wchar_t buf[512] = {};
    DWORD len = GetEnvironmentVariableW(name, buf, 512);
    if (len == 0 || len >= 512) return "";
    return WideToUtf8(std::wstring(buf, len));
}

bool HasAutoStartEnvVar() {
    return !Trim(ReadEnvUtf8(L"HANCHO_AUTOSTART")).empty();
}

bool ShouldSuppressDialogs() {
    if (HasAutoStartEnvVar()) return true;
    return Trim(ReadEnvUtf8(L"HANCHO_NO_DIALOGS")) == "1";
}

AutoStartMode ResolveAutoStartMode(bool noAutoStartFlag, const char* envValue) {
    if (noAutoStartFlag) return AutoStartMode::Off;
    std::string val = envValue ? std::string(envValue) : ReadEnvUtf8(L"HANCHO_AUTOSTART");
    val = Trim(val);
    for (char& ch : val) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (val == "headless") return AutoStartMode::Headless;
    if (val == "off") return AutoStartMode::Off;
    return AutoStartMode::Gui;
}

// How long a client waits for a starting core's pipe. A core restoring many jobs can
// take well over the old 4 seconds, and giving up early made every caller spawn yet
// another `Hancho.exe gui`, which piled up processes until the machine hung.
static const int kCoreStartWaitMs = 120000;
// After an auto-start fails, further auto-starts are refused for this long so that
// callers that retry (MCP clients, hooks, scripts) cannot turn it into a spawn storm.
static const ULONGLONG kAutoStartCooldownMs = 60000;

static bool TryConnectPipe(HANDLE& outPipe, DWORD openFlags) {
    const std::wstring pipeName = GetPipeNameWide();
    // Bounded: a pipe that stays busy must not spin this caller forever.
    for (int busyTries = 0; busyTries < 20; ++busyTries) {
        HANDLE hPipe = CreateFileW(
            pipeName.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            openFlags,
            nullptr
        );
        if (hPipe != INVALID_HANDLE_VALUE) {
            DWORD mode = PIPE_READMODE_MESSAGE;
            SetNamedPipeHandleState(hPipe, &mode, nullptr, nullptr);
            outPipe = hPipe;
            return true;
        }
        if (GetLastError() != ERROR_PIPE_BUSY) {
            return false;
        }
        if (!WaitNamedPipeW(pipeName.c_str(), 500)) {
            return false;
        }
    }
    return false;
}

static bool WaitForPipe(HANDLE& outPipe, int timeoutMs, DWORD openFlags) {
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    while (true) {
        if (TryConnectPipe(outPipe, openFlags)) return true;
        if (GetTickCount64() >= deadline) return false;
        Sleep(100);
    }
}

static std::wstring AutoStartFailureMarkerPath() {
    return GetLogsDirectoryWide() + L"\\core-autostart-failed.marker";
}

// True when an auto-start failed less than kAutoStartCooldownMs ago; outRemainingMs
// is how long the cooldown still lasts.
static bool RecentAutoStartFailure(ULONGLONG& outRemainingMs) {
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    if (!GetFileAttributesExW(AutoStartFailureMarkerPath().c_str(), GetFileExInfoStandard, &fa)) {
        return false;
    }
    FILETIME nowFt = {};
    GetSystemTimeAsFileTime(&nowFt);
    ULARGE_INTEGER then, now;
    then.LowPart = fa.ftLastWriteTime.dwLowDateTime;
    then.HighPart = fa.ftLastWriteTime.dwHighDateTime;
    now.LowPart = nowFt.dwLowDateTime;
    now.HighPart = nowFt.dwHighDateTime;
    if (now.QuadPart < then.QuadPart) return false;  // clock moved back
    const ULONGLONG ageMs = (now.QuadPart - then.QuadPart) / 10000ULL;
    if (ageMs >= kAutoStartCooldownMs) return false;
    outRemainingMs = kAutoStartCooldownMs - ageMs;
    return true;
}

static void MarkAutoStartFailed() {
    HANDLE h = CreateFileW(AutoStartFailureMarkerPath().c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    FILETIME nowFt = {};
    GetSystemTimeAsFileTime(&nowFt);
    SetFileTime(h, nullptr, nullptr, &nowFt);
    CloseHandle(h);
}

static void ClearAutoStartFailure() {
    DeleteFileW(AutoStartFailureMarkerPath().c_str());
}

static void LaunchOutsideCallerTree(const std::wstring& targetCmdLine);
static void LaunchGuiOutsideCallerTree();
static void LaunchHeadlessOutsideCallerTree();

// Resolve the GUI daemon executable. hancho-cli.exe (console edition) lives next to
// Hancho.exe, so prefer the sibling GUI binary when present.
static std::wstring ResolveGuiExePath() {
    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);

    std::wstring current = exePath;
    auto slash = current.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        std::wstring candidate = current.substr(0, slash + 1) + L"Hancho.exe";
        if (_wcsicmp(candidate.c_str(), current.c_str()) == 0) {
            return current;
        }
        DWORD attr = GetFileAttributesW(candidate.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            return candidate;
        }
    }
    return current;
}

static std::wstring ResolveCoreExePath() {
    const std::wstring hanchoExe = ResolveGuiExePath();
    auto slash = hanchoExe.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return hanchoExe;
    const std::wstring coreExe = hanchoExe.substr(0, slash + 1) + L"HanchoCore.exe";
    WIN32_FILE_ATTRIBUTE_DATA a = {}, b = {};
    const bool haveCore = GetFileAttributesExW(coreExe.c_str(), GetFileExInfoStandard, &a) != FALSE;
    const bool haveHancho = GetFileAttributesExW(hanchoExe.c_str(), GetFileExInfoStandard, &b) != FALSE;
    if (haveCore && haveHancho &&
        a.nFileSizeHigh == b.nFileSizeHigh && a.nFileSizeLow == b.nFileSizeLow &&
        a.ftLastWriteTime.dwHighDateTime == b.ftLastWriteTime.dwHighDateTime &&
        a.ftLastWriteTime.dwLowDateTime == b.ftLastWriteTime.dwLowDateTime) {
        return coreExe;
    }
    if (haveHancho) {
        DeleteFileW(coreExe.c_str());
        if (CopyFileW(hanchoExe.c_str(), coreExe.c_str(), FALSE)) {
            return coreExe;
        }
    }
    if (haveCore) return coreExe;
    return hanchoExe;
}

// Starts a command via WMI Win32_Process.Create so that it is created by
// WmiPrvSE.exe completely outside the CLI caller's process tree, Job Object, and
// stdout/stderr pipes (preventing Claude's Bash tool from blocking).
static void LaunchOutsideCallerTree(const std::wstring& targetCmdLine) {
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};

    auto Base64Encode = [](const std::wstring& in) -> std::wstring {
        DWORD base64Len = 0;
        CryptBinaryToStringW(
            reinterpret_cast<const BYTE*>(in.data()),
            static_cast<DWORD>(in.size() * sizeof(wchar_t)),
            CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
            nullptr,
            &base64Len
        );
        if (base64Len == 0) return L"";
        std::wstring out(base64Len, L'\0');
        CryptBinaryToStringW(
            reinterpret_cast<const BYTE*>(in.data()),
            static_cast<DWORD>(in.size() * sizeof(wchar_t)),
            CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
            &out[0],
            &base64Len
        );
        // CryptBinaryToStringW includes the null terminator in base64Len when writing to buffer
        if (base64Len > 0 && out[base64Len - 1] == L'\0') {
            out.resize(base64Len - 1);
        }
        // However, the returned base64Len from the second call doesn't include the null terminator
        // on some Windows versions, so we use string's c_str() to find the real length.
        out.resize(wcslen(out.c_str()));
        return out;
    };

    std::wstring b64CmdLine = Base64Encode(targetCmdLine);

    // Win32_Process.Create gives a console-subsystem GUI a new console window when no
    // startup information is supplied, so a grandchild `Hancho.exe gui` flashes a
    // terminal at the user. Create that console hidden instead (SW_HIDE).
    std::wstring psScript = L"$cmd = [System.Text.Encoding]::Unicode.GetString([System.Convert]::FromBase64String('";
    psScript += b64CmdLine;
    psScript += L"')); "
                L"try { "
                L"$si = New-CimInstance -ClassName Win32_ProcessStartup -ClientOnly "
                L"-Property @{CreateFlags=[uint32]0x10; ShowWindow=[uint16]0}; "
                L"$r = Invoke-CimMethod -ClassName Win32_Process -MethodName Create "
                L"-Arguments @{CommandLine=$cmd; ProcessStartupInformation=$si}; "
                L"if ($r.ReturnValue -ne 0) { "
                L"Invoke-CimMethod -ClassName Win32_Process -MethodName Create "
                L"-Arguments @{CommandLine=$cmd} | Out-Null } "
                L"} catch { "
                L"Invoke-CimMethod -ClassName Win32_Process -MethodName Create "
                L"-Arguments @{CommandLine=$cmd} | Out-Null }";

    std::wstring b64Script = Base64Encode(psScript);

    wchar_t psPath[MAX_PATH] = {};
    ExpandEnvironmentStringsW(L"%SystemRoot%\\System32\\WindowsPowerShell\\v1.0\\powershell.exe",
                              psPath, MAX_PATH);

    std::wstring wmiCmd = psPath;
    wmiCmd += L" -NoLogo -NoProfile -NonInteractive -WindowStyle Hidden -EncodedCommand ";
    wmiCmd += b64Script;

    std::vector<wchar_t> wmiBuf(wmiCmd.begin(), wmiCmd.end());
    wmiBuf.push_back(L'\0');

    if (CreateProcessW(nullptr, wmiBuf.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 4000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

static void LaunchGuiOutsideCallerTree() {
    std::wstring guiExePath = ResolveGuiExePath();
    std::wstring guiCmdLine = L"\"" + guiExePath + L"\" gui";
    if (HasCustomDataDirectory()) {
        guiCmdLine += L" --data-dir \"" + GetEffectiveDataDirectoryWide() + L"\"";
    }
    LaunchOutsideCallerTree(guiCmdLine);
}

static void LaunchHeadlessOutsideCallerTree() {
    std::wstring coreExePath = ResolveCoreExePath();
    std::wstring coreCmdLine = L"\"" + coreExePath + L"\" --headless";
    if (HasCustomDataDirectory()) {
        coreCmdLine += L" --data-dir \"" + GetEffectiveDataDirectoryWide() + L"\"";
    }
    LaunchOutsideCallerTree(coreCmdLine);
}

// Connects to the core, starting it at most once across all concurrent callers.
static bool ConnectOrAutoStart(HANDLE& hPipe, std::string& outError, DWORD openFlags,
                               bool& outAutoStarted) {
    outAutoStarted = false;
    // A core that already holds the instance mutex is still starting: wait for its
    // pipe and never launch a second one.
    if (IsHanchoRunningForDataDirWide()) {
        if (WaitForPipe(hPipe, kCoreStartWaitMs, openFlags)) return true;
        outError = "Hancho core is running but did not open its IPC pipe within " +
                   std::to_string(kCoreStartWaitMs / 1000) + " seconds (still starting or stuck).";
        return false;
    }

    const AutoStartMode mode = ResolveAutoStartMode();
    if (mode == AutoStartMode::Off) {
        outError = "Hancho core is not running (auto-start disabled). Start it with: Hancho.exe --headless";
        if (HasCustomDataDirectory()) {
            outError += " --data-dir \"" + WideToUtf8(GetEffectiveDataDirectoryWide()) + "\"";
        }
        return false;
    }

    if (!HasAutoStartEnvVar()) {
        ULONGLONG remainingMs = 0;
        if (RecentAutoStartFailure(remainingMs)) {
            outError = "Hancho core failed to start recently; not starting it again for " +
                       std::to_string((remainingMs + 999) / 1000) +
                       " seconds. Start it manually with: Hancho.exe --headless";
            return false;
        }
    }

    // Only one client launches the core; the others wait for the pipe it opens.
    const std::wstring startMutexName = GetGuiMutexNameWide() + L"_autostart";
    HANDLE startMutex = CreateMutexW(nullptr, FALSE, startMutexName.c_str());
    DWORD waitResult = startMutex ? WaitForSingleObject(startMutex, 0) : WAIT_FAILED;
    const bool owner = (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_ABANDONED);

    bool connected = false;
    if (!owner) {
        connected = WaitForPipe(hPipe, kCoreStartWaitMs + 10000, openFlags);
    } else {
        // Someone may have finished starting it while we took the mutex.
        if (TryConnectPipe(hPipe, openFlags)) {
            connected = true;
        } else if (IsHanchoRunningForDataDirWide()) {
            connected = WaitForPipe(hPipe, kCoreStartWaitMs, openFlags);
        } else {
            outAutoStarted = true;
            if (mode == AutoStartMode::Headless) {
                LaunchHeadlessOutsideCallerTree();
            } else {
                LaunchGuiOutsideCallerTree();
            }
            connected = WaitForPipe(hPipe, kCoreStartWaitMs + 5000, openFlags);
            if (connected) ClearAutoStartFailure();
            else MarkAutoStartFailed();
        }
        ReleaseMutex(startMutex);
    }
    if (startMutex) CloseHandle(startMutex);

    if (!connected) {
        outError = (mode == AutoStartMode::Headless)
            ? "Failed to connect to Hancho Named Pipe server after auto-starting headless core."
            : "Failed to connect to Hancho Named Pipe server after auto-starting GUI.";
    }
    return connected;
}

static std::atomic<unsigned long long> g_ipcTrafficBytes{0};

// Extracts the string value of "action" from a request body. Returns "?" when it is missing or
// malformed. Every find() result is checked before it is used as a position (npos + 1 wraps to 0).
static std::string IpcActionNameOf(const std::string& reqJson) {
    const size_t key = reqJson.find("\"action\"");
    if (key == std::string::npos) return "?";
    const size_t colon = reqJson.find(':', key + 8);
    if (colon == std::string::npos) return "?";
    const size_t q1 = reqJson.find('"', colon + 1);
    if (q1 == std::string::npos) return "?";
    const size_t q2 = reqJson.find('"', q1 + 1);
    if (q2 == std::string::npos) return "?";
    return reqJson.substr(q1 + 1, q2 - q1 - 1);
}

// Measurement aid: when HANCHO_IPC_TRAFFIC_LOG names a file, each request appends one line
// "<action> sent=<bytes> received=<bytes>" to it. Unset = no file is touched.
static void AppendIpcTrafficLog(const std::string& reqJson, size_t sent, size_t received) {
    // The variable is read once per process: it is a launch-time setting, and this runs per request.
    static const std::string file = [] {
        char* path = nullptr;
        size_t len = 0;
        std::string value;
        if (_dupenv_s(&path, &len, "HANCHO_IPC_TRAFFIC_LOG") == 0 && path != nullptr) value = path;
        free(path);
        return value;
    }();
    if (file.empty()) return;
    const std::string action = IpcActionNameOf(reqJson);
    std::ofstream out(file, std::ios::app);
    out << action << " sent=" << sent << " received=" << received << "\n";
}

unsigned long long IpcTrafficBytes() {
    return g_ipcTrafficBytes.load();
}

// ---------------------------------------------------------------------------
// Debug traffic record (see IpcLogEntry in ipc_client.h). Kept in memory only.
namespace {
constexpr size_t kIpcLogCapacity = 300;
std::mutex g_ipcLogMutex;
std::atomic<bool> g_ipcLogRecording{false};  // see IpcLogSetRecording
std::deque<IpcLogEntry> g_ipcLog;
unsigned long long g_ipcLogSeq = 0;

std::string IpcLogCut(const std::string& s) {
    if (s.size() <= kIpcLogBodyMax) return s;
    return s.substr(0, kIpcLogBodyMax) + "\n...[truncated " + std::to_string(s.size() - kIpcLogBodyMax) + " bytes]";
}

std::string IpcLogActionOf(const std::string& reqJson) {
    return IpcActionNameOf(reqJson);
}

// Records one finished call. Called from the destructor of IpcLogGuard, so every return path logs.
void IpcLogRecord(const std::string& request, const std::string& response, size_t wireSent, size_t wireRecv,
                  bool ok, unsigned long long startMs) {
    IpcLogEntry e;
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    char timeBuf[32] = {};
    snprintf(timeBuf, sizeof(timeBuf), "%02u:%02u:%02u.%03u", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    e.time = timeBuf;
    e.action = IpcLogActionOf(request);
    e.wireSent = wireSent;
    e.wireRecv = wireRecv;
    const unsigned long long now = GetTickCount64();
    e.elapsedMs = now >= startMs ? now - startMs : 0;
    e.ok = ok;
    e.request = IpcLogCut(request);
    e.response = IpcLogCut(response);
    std::lock_guard<std::mutex> lock(g_ipcLogMutex);
    e.seq = ++g_ipcLogSeq;
    g_ipcLog.push_back(std::move(e));
    while (g_ipcLog.size() > kIpcLogCapacity) g_ipcLog.pop_front();
}

// Records the call when the enclosing SendIpcRequest returns, whichever path it takes.
struct IpcLogGuard {
    const std::string& request;
    const std::string& response;
    const bool recording;  // decided once at the start of the call
    unsigned long long startMs = 0;
    size_t wireSent = 0;
    size_t wireRecv = 0;
    bool ok = false;
    IpcLogGuard(const std::string& req, const std::string& resp)
        : request(req), response(resp), recording(g_ipcLogRecording.load()) {
        if (recording) startMs = GetTickCount64();
    }
    ~IpcLogGuard() {
        if (recording) IpcLogRecord(request, response, wireSent, wireRecv, ok, startMs);
    }
};
} // namespace

void IpcLogSetRecording(bool on) {
    g_ipcLogRecording.store(on);
}

std::vector<IpcLogEntry> IpcLogSnapshot() {
    std::lock_guard<std::mutex> lock(g_ipcLogMutex);
    return std::vector<IpcLogEntry>(g_ipcLog.begin(), g_ipcLog.end());
}

void IpcLogClear() {
    std::lock_guard<std::mutex> lock(g_ipcLogMutex);
    g_ipcLog.clear();
}

static bool SendIpcRequestOnPipe(HANDLE hPipe, const std::string& reqJson,
                                 std::string& outRespJson, std::string& outError,
                                 int timeoutMs, size_t& outWireSent, size_t& outWireRecv,
                                 bool* outTimedOut) {
    outWireSent = 0;
    outWireRecv = 0;
    if (outTimedOut) *outTimedOut = false;

    OVERLAPPED writeOv = {};
    writeOv.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (writeOv.hEvent == nullptr) {
        CloseHandle(hPipe);
        outError = "CreateEventW for overlapped pipe write failed.";
        return false;
    }
    // Ask for a compact msgpack + deflate response. Old cores ignore the unknown fields
    // and answer with plain JSON, which the caller also accepts after IpcDecodeResponse.
    // An empty object gets no trailing comma, which would make the request invalid JSON.
    std::string wireReq = ToSingleLineRequest(reqJson);
    const size_t open = reqJson.find_first_not_of(" \t\r\n");
    if (open != std::string::npos && reqJson[open] == '{') {
        const size_t next = reqJson.find_first_not_of(" \t\r\n", open + 1);
        const bool emptyObject = next == std::string::npos || reqJson[next] == '}';
        wireReq = "{\"encoding\":\"msgpack\",\"compression\":\"deflate\"" +
                  std::string(emptyObject ? "" : ",") + wireReq.substr(open + 1);
    }
    DWORD written = 0;
    BOOL writeOk = WriteFile(hPipe, wireReq.data(), static_cast<DWORD>(wireReq.size()), &written, &writeOv);
    if (!writeOk && GetLastError() == ERROR_IO_PENDING) {
        writeOk = GetOverlappedResult(hPipe, &writeOv, &written, TRUE);
    }
    CloseHandle(writeOv.hEvent);
    if (!writeOk) {
        CloseHandle(hPipe);
        outError = "WriteFile to Named Pipe failed.";
        return false;
    }

    g_ipcTrafficBytes += wireReq.size();
    outWireSent = wireReq.size();

    OVERLAPPED readOv = {};
    readOv.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (readOv.hEvent == nullptr) {
        CloseHandle(hPipe);
        outError = "CreateEventW for overlapped pipe read failed.";
        return false;
    }

    outRespJson.clear();
    char buf[16384];
    bool firstRead = true;
    while (true) {
        OVERLAPPED ov = {};
        ov.hEvent = readOv.hEvent;
        ResetEvent(readOv.hEvent);
        DWORD bytesRead = 0;
        BOOL ok = ReadFile(hPipe, buf, sizeof(buf), &bytesRead, &ov);
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        if (!ok && err == ERROR_IO_PENDING) {
            // Only the first read is bounded: a slow core must not hold the
            // caller forever, but once it answered, later chunks can wait.
            const DWORD waitMs = (firstRead && timeoutMs > 0)
                ? static_cast<DWORD>(timeoutMs) : INFINITE;
            const DWORD waitResult = WaitForSingleObject(ov.hEvent, waitMs);
            if (waitResult == WAIT_TIMEOUT) {
                CancelIoEx(hPipe, &ov);
                // Drain the cancelled operation before its OVERLAPPED dies.
                GetOverlappedResult(hPipe, &ov, &bytesRead, TRUE);
                CloseHandle(readOv.hEvent);
                CloseHandle(hPipe);
                g_ipcTrafficBytes += outRespJson.size();  // partial reply still crossed the pipe
                outError = "The core did not answer within " + std::to_string(timeoutMs) + " ms.";
                if (outTimedOut) *outTimedOut = true;
                return false;
            }
            ok = GetOverlappedResult(hPipe, &ov, &bytesRead, FALSE);
            err = ok ? ERROR_SUCCESS : GetLastError();
        } else if (!ok && err == ERROR_MORE_DATA) {
            // An overlapped read that completes immediately with more data pending still
            // carries its byte count in the OVERLAPPED result. Skipping this call silently
            // drops the chunk (typically the head of a large response).
            ok = GetOverlappedResult(hPipe, &ov, &bytesRead, FALSE);
            err = ok ? ERROR_SUCCESS : GetLastError();
        } else if (!ok && err != ERROR_BROKEN_PIPE) {
            CloseHandle(readOv.hEvent);
            CloseHandle(hPipe);
            g_ipcTrafficBytes += outRespJson.size();  // partial reply still crossed the pipe
            outError = "ReadFile from Named Pipe failed (GetLastError=" + std::to_string(err) + ")";
            return false;
        }
        firstRead = false;
        if (bytesRead > 0) outRespJson.append(buf, bytesRead);
        if (err == ERROR_MORE_DATA) continue;
        if (ok || err == ERROR_BROKEN_PIPE) break;
        if (!ok) break;
    }
    CloseHandle(readOv.hEvent);
    CloseHandle(hPipe);
    g_ipcTrafficBytes += outRespJson.size();
    outWireRecv = outRespJson.size();

    if (outRespJson.empty()) {
        outError = "Named Pipe read returned empty response (GetLastError=" + std::to_string(GetLastError()) + ")";
        return false;
    }
    if (!IpcDecodeResponse(outRespJson, outRespJson)) {
        outError = "IPC response could not be decoded.";
        return false;
    }
    return true;
}

static bool IsCoreStartingResponse(const std::string& respJson) {
    return JsonGetString(respJson, "status", "") == "starting";
}

// Polls ping until the core leaves the "starting" phase, exits, or deadline is reached.
static bool WaitForCoreReady(ULONGLONG deadline, std::string& lastPhase,
                             std::string& outError, bool* outTimedOut) {
    while (true) {
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) {
            outError = "Hancho core is still starting";
            if (!lastPhase.empty()) outError += " (phase: " + lastPhase + ")";
            outError += ".";
            if (outTimedOut) *outTimedOut = true;
            return false;
        }
        const ULONGLONG remaining = deadline - now;
        Sleep(static_cast<DWORD>(remaining < 100 ? remaining : 100));

        const ULONGLONG probeNow = GetTickCount64();
        if (probeNow >= deadline) continue;
        const ULONGLONG probeRem = deadline - probeNow;
        const int probeTimeoutMs = static_cast<int>(probeRem < 1500 ? probeRem : 1500);

        HANDLE hProbe = INVALID_HANDLE_VALUE;
        if (!TryConnectPipe(hProbe, FILE_FLAG_OVERLAPPED)) {
            if (!IsHanchoRunningForDataDirWide()) {
                outError = "Hancho core exited while starting.";
                return false;
            }
            continue;
        }
        std::string probeResp, probeErr;
        size_t sent = 0, recv = 0;
        bool probeTimedOut = false;
        if (!SendIpcRequestOnPipe(hProbe, "{\"action\":\"ping\"}", probeResp, probeErr,
                                  probeTimeoutMs, sent, recv, &probeTimedOut)) {
            if (!IsHanchoRunningForDataDirWide()) {
                outError = "Hancho core exited while starting.";
                return false;
            }
            continue;
        }
        if (IsCoreStartingResponse(probeResp)) {
            const std::string phase = JsonGetString(probeResp, "phase", "");
            if (!phase.empty()) lastPhase = phase;
            continue;
        }
        return true;
    }
}

bool SendIpcRequest(const std::string& reqJson, std::string& outRespJson, std::string& outError,
                    bool autoStartGui, int timeoutMs, bool* outTimedOut) {
    if (outTimedOut) *outTimedOut = false;
    IpcLogGuard logGuard(reqJson, outRespJson);
    const bool isPing = (IpcActionNameOf(reqJson) == "ping");
    // Bounded calls open the pipe in overlapped mode so the answer is awaited on
    // an event instead of polling PeekNamedPipe with Sleep(10).
    const DWORD openFlags = (timeoutMs > 0) ? FILE_FLAG_OVERLAPPED : 0;
    HANDLE hPipe = INVALID_HANDLE_VALUE;
    bool didAutoStart = false;
    if (!TryConnectPipe(hPipe, openFlags)) {
        if (!autoStartGui) {
            outError = "Hancho GUI daemon is not running.";
            return false;
        }
        if (!ConnectOrAutoStart(hPipe, outError, openFlags, didAutoStart)) return false;
    }

    const ULONGLONG waitBudgetMs = (timeoutMs > 0)
        ? static_cast<ULONGLONG>(timeoutMs)
        : static_cast<ULONGLONG>(kCoreStartWaitMs);
    const ULONGLONG deadline = GetTickCount64() + waitBudgetMs;

    while (true) {
        int callTimeoutMs = timeoutMs;
        if (timeoutMs > 0) {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                CloseHandle(hPipe);
                outRespJson.clear();
                outError = "The core did not answer within " + std::to_string(timeoutMs) + " ms.";
                if (outTimedOut) *outTimedOut = true;
                return false;
            }
            const ULONGLONG rem = deadline - now;
            callTimeoutMs = static_cast<int>(rem > 0 ? rem : 1);
        }

        size_t wireSent = 0, wireRecv = 0;
        if (!SendIpcRequestOnPipe(hPipe, reqJson, outRespJson, outError,
                                  callTimeoutMs, wireSent, wireRecv, outTimedOut)) {
            return false;
        }
        hPipe = INVALID_HANDLE_VALUE;
        logGuard.wireSent = wireSent;
        logGuard.wireRecv = wireRecv;

        // Keep CLI / MCP / GUI non-ping requests waiting cleanly while the core loads
        // TaskQueueManager / BtManager; ping callers receive the starting status directly.
        if (!isPing && IsCoreStartingResponse(outRespJson)) {
            std::string lastPhase = JsonGetString(outRespJson, "phase", "");
            outRespJson.clear();
            if (!WaitForCoreReady(deadline, lastPhase, outError, outTimedOut)) {
                if (didAutoStart) MarkAutoStartFailed();
                return false;
            }
            const ULONGLONG now = GetTickCount64();
            const int reconnBudget = (now < deadline)
                ? static_cast<int>((deadline - now) < 5000 ? (deadline - now) : 5000)
                : 0;
            if (reconnBudget <= 0 || !WaitForPipe(hPipe, reconnBudget, openFlags)) {
                if (didAutoStart) MarkAutoStartFailed();
                outError = "Failed to reconnect to Hancho Named Pipe after core startup.";
                if (reconnBudget <= 0 && outTimedOut) *outTimedOut = true;
                return false;
            }
            continue;
        }

        AppendIpcTrafficLog(reqJson, wireSent, wireRecv);
        logGuard.ok = true;
        return true;
    }
}

IpcPersistentClient::IpcPersistentClient() {
    ioEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

IpcPersistentClient::~IpcPersistentClient() {
    CloseLocked();
    if (ioEvent_) {
        CloseHandle(static_cast<HANDLE>(ioEvent_));
        ioEvent_ = nullptr;
    }
}

void IpcPersistentClient::CloseLocked() {
    if (pipe_) {
        HANDLE hPipe = static_cast<HANDLE>(pipe_);
        pipe_ = nullptr;
        CloseHandle(hPipe);
    }
    connectedPipeName_.clear();
}

void IpcPersistentClient::Close() {
    std::lock_guard<std::mutex> lock(mutex_);
    CloseLocked();
}

bool IpcPersistentClient::IsConnected() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pipe_) return false;
    DWORD available = 0;
    return PeekNamedPipe(static_cast<HANDLE>(pipe_), nullptr, 0, nullptr, &available, nullptr) != FALSE;
}

bool IpcPersistentClient::ConnectLocked(std::string& outError, bool autoStartGui, int timeoutMs, bool recover) {
    const std::wstring pipeName = GetPipeNameWide();
    HANDLE hPipe = INVALID_HANDLE_VALUE;
    const DWORD openFlags = FILE_FLAG_OVERLAPPED;
    bool connected = TryConnectPipe(hPipe, openFlags);
    if (!connected) {
        if (autoStartGui) {
            bool didAutoStart = false;
            if (!ConnectOrAutoStart(hPipe, outError, openFlags, didAutoStart)) return false;
            connected = true;
        } else if (recover) {
            const ULONGLONG budget = timeoutMs > 0 ? static_cast<ULONGLONG>(timeoutMs) : 2000ULL;
            const ULONGLONG deadline = GetTickCount64() + budget;
            while (!connected && GetTickCount64() < deadline) {
                Sleep(25);
                connected = TryConnectPipe(hPipe, openFlags);
            }
        }
    }
    if (!connected) {
        if (outError.empty()) outError = "Hancho Named Pipe is not available.";
        return false;
    }
    pipe_ = static_cast<void*>(hPipe);
    connectedPipeName_ = pipeName;
    return true;
}

bool IpcPersistentClient::SendOnPipeLocked(void* hPipePtr, const std::string& reqJson,
                                           std::string& outRespJson, std::string& outError,
                                           int timeoutMs, size_t& outWireSent, size_t& outWireRecv,
                                           bool* outTimedOut, bool& outBrokenPipe) {
    outWireSent = 0;
    outWireRecv = 0;
    outBrokenPipe = false;
    if (outTimedOut) *outTimedOut = false;
    HANDLE hPipe = static_cast<HANDLE>(hPipePtr);
    HANDLE ioEvent = static_cast<HANDLE>(ioEvent_);
    if (hPipe == nullptr || hPipe == INVALID_HANDLE_VALUE || ioEvent == nullptr) {
        outBrokenPipe = true;
        outError = "Persistent Named Pipe handle is not open.";
        return false;
    }

    // Plain newline-delimited JSON keeps the stream line-oriented; responses are read as
    // message-mode chunks and the trailing newline is stripped before decoding.
    std::string wireReq = ToSingleLineRequest(reqJson);
    if (wireReq.empty() || wireReq.back() != '\n') wireReq.push_back('\n');
    ResetEvent(ioEvent);
    OVERLAPPED writeOv = {};
    writeOv.hEvent = ioEvent;
    DWORD written = 0;
    BOOL writeOk = WriteFile(hPipe, wireReq.data(), static_cast<DWORD>(wireReq.size()), &written, &writeOv);
    DWORD writeErr = writeOk ? ERROR_SUCCESS : GetLastError();
    if (!writeOk && writeErr == ERROR_IO_PENDING) {
        const DWORD waitMs = timeoutMs > 0 ? static_cast<DWORD>(timeoutMs) : INFINITE;
        if (WaitForSingleObject(ioEvent, waitMs) != WAIT_OBJECT_0) {
            CancelIoEx(hPipe, &writeOv);
            GetOverlappedResult(hPipe, &writeOv, &written, TRUE);
            if (outTimedOut) *outTimedOut = true;
            outError = "The core did not answer within " + std::to_string(timeoutMs) + " ms.";
            return false;
        }
        writeOk = GetOverlappedResult(hPipe, &writeOv, &written, FALSE);
        writeErr = writeOk ? ERROR_SUCCESS : GetLastError();
    }
    if (!writeOk) {
        outBrokenPipe = true;
        outError = "WriteFile to Named Pipe failed (GetLastError=" + std::to_string(writeErr) + ").";
        return false;
    }
    g_ipcTrafficBytes += wireReq.size();
    outWireSent = wireReq.size();

    outRespJson.clear();
    char buf[16384];
    bool firstRead = true;
    bool readFailed = false;
    while (true) {
        ResetEvent(ioEvent);
        OVERLAPPED ov = {};
        ov.hEvent = ioEvent;
        DWORD bytesRead = 0;
        BOOL ok = ReadFile(hPipe, buf, sizeof(buf), &bytesRead, &ov);
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        if (!ok && err == ERROR_IO_PENDING) {
            const DWORD waitMs = (firstRead && timeoutMs > 0)
                ? static_cast<DWORD>(timeoutMs) : INFINITE;
            if (WaitForSingleObject(ioEvent, waitMs) != WAIT_OBJECT_0) {
                CancelIoEx(hPipe, &ov);
                GetOverlappedResult(hPipe, &ov, &bytesRead, TRUE);
                g_ipcTrafficBytes += outRespJson.size();
                if (outTimedOut) *outTimedOut = true;
                outError = "The core did not answer within " + std::to_string(timeoutMs) + " ms.";
                return false;
            }
            ok = GetOverlappedResult(hPipe, &ov, &bytesRead, FALSE);
            err = ok ? ERROR_SUCCESS : GetLastError();
        } else if (!ok && err == ERROR_MORE_DATA) {
            ok = GetOverlappedResult(hPipe, &ov, &bytesRead, FALSE);
            err = ok ? ERROR_SUCCESS : GetLastError();
        }
        firstRead = false;
        if (bytesRead > 0) outRespJson.append(buf, bytesRead);
        if (err == ERROR_MORE_DATA) continue;
        if (ok) break;
        readFailed = true;
        break;
    }
    g_ipcTrafficBytes += outRespJson.size();
    outWireRecv = outRespJson.size();

    if (readFailed || outRespJson.empty()) {
        outBrokenPipe = true;
        outError = "ReadFile from Named Pipe failed (GetLastError=" + std::to_string(GetLastError()) + ")";
        return false;
    }
    while (!outRespJson.empty() &&
           (outRespJson.back() == '\n' || outRespJson.back() == '\r')) {
        outRespJson.pop_back();
    }
    if (outRespJson.empty() || !IpcDecodeResponse(outRespJson, outRespJson)) {
        outError = "IPC response could not be decoded.";
        return false;
    }
    return true;
}

bool IpcPersistentClient::Send(const std::string& reqJson, std::string& outRespJson,
                               std::string& outError, bool autoStartGui, int timeoutMs,
                               bool* outTimedOut) {
    if (outTimedOut) *outTimedOut = false;
    IpcLogGuard logGuard(reqJson, outRespJson);
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ioEvent_) {
        outError = "CreateEventW for persistent Named Pipe failed.";
        return false;
    }
    const std::wstring pipeName = GetPipeNameWide();
    if (pipe_ && connectedPipeName_ != pipeName) {
        CloseLocked();
    }
    if (!pipe_) {
        if (!ConnectLocked(outError, autoStartGui, timeoutMs, false)) return false;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        bool broken = false;
        size_t wireSent = 0;
        size_t wireRecv = 0;
        if (SendOnPipeLocked(pipe_, reqJson, outRespJson, outError, timeoutMs,
                             wireSent, wireRecv, outTimedOut, broken)) {
            logGuard.wireSent = wireSent;
            logGuard.wireRecv = wireRecv;
            logGuard.ok = true;
            AppendIpcTrafficLog(reqJson, wireSent, wireRecv);
            return true;
        }
        const bool timedOut = outTimedOut && *outTimedOut;
        CloseLocked();
        if (timedOut || !broken) return false;
        if (attempt == 0) {
            std::string reconnectError;
            if (!ConnectLocked(reconnectError, autoStartGui, timeoutMs, true)) {
                outError = reconnectError;
                return false;
            }
            outRespJson.clear();
            outError.clear();
            continue;
        }
        return false;
    }
    return false;
}

bool IpcPersistentClient::Send(const std::string& reqJson, std::string& outRespJson,
                               std::string& outError, int timeoutMs) {
    return Send(reqJson, outRespJson, outError, false, timeoutMs, nullptr);
}

bool IpcPersistentClient::SendRequest(const std::string& reqJson, std::string& outRespJson,
                                      std::string& outError, bool autoStartGui, int timeoutMs,
                                      bool* outTimedOut) {
    return Send(reqJson, outRespJson, outError, autoStartGui, timeoutMs, outTimedOut);
}

bool IpcPersistentClient::Request(const std::string& reqJson, std::string& outRespJson,
                                  std::string& outError, bool autoStartGui, int timeoutMs,
                                  bool* outTimedOut) {
    return Send(reqJson, outRespJson, outError, autoStartGui, timeoutMs, outTimedOut);
}

bool IpcPersistentClient::Request(const std::string& reqJson, std::string& outRespJson,
                                  std::string& outError, int timeoutMs) {
    return Send(reqJson, outRespJson, outError, false, timeoutMs, nullptr);
}

bool IpcPersistentClient::Call(const std::string& reqJson, std::string& outRespJson,
                               std::string& outError, bool autoStartGui, int timeoutMs,
                               bool* outTimedOut) {
    return Send(reqJson, outRespJson, outError, autoStartGui, timeoutMs, outTimedOut);
}

} // namespace pc
