#pragma once

// Product version; CMake passes PROJECT_VERSION. The fallback is deliberately not a
// real version so a non-CMake build never reports a stale number.
#ifndef PC_VERSION
#define PC_VERSION "unknown"
#endif

#ifdef _WIN32
#include <windows.h>
#else
// Minimal type aliases for the remaining shared declarations. The POSIX
// implementations do not call Win32; these only keep the public structs in
// process_manager.h / ipc_server.h source-compatible.
#include <cstddef>
#include <cstdint>
using DWORD = uint32_t;
using BOOL = int;
using HANDLE = void*;
using HWND = void*;
using WPARAM = uintptr_t;
using UINT = unsigned int;
#ifndef WM_APP
#define WM_APP 0x8000
#endif
template <typename A, typename B>
inline void PostMessageW(HWND, unsigned int, A, B) {}
#ifndef STILL_ACTIVE
#define STILL_ACTIVE 259
#endif
#ifndef MAX_PATH
#define MAX_PATH 260
#endif
#endif

#include <string>
#include <string_view>
#include <vector>
#include <map>
#include <cstdint>
#include <ctime>
#include <chrono>
#include <functional>
#include <mutex>
#include <utility>

namespace pc {

#ifdef _WIN32
constexpr const wchar_t* kPipeName = L"\\\\.\\pipe\\Hancho_IPC_v1";
constexpr const wchar_t* kMutexName = L"Local\\Hancho_GUI_Mutex_v1";
#else
constexpr const wchar_t* kPipeName = L"/tmp/Hancho_IPC_v1.sock";
constexpr const wchar_t* kMutexName = L"Hancho_GUI_Mutex_v1";
#endif

enum class ExecMode {
    Pipe = 0,     // Anonymous pipes (non-interactive / standard CLI)
    Console = 2   // Separate visible console window (CREATE_NEW_CONSOLE)
};

inline constexpr const char* kPtyRemovedError =
    "pty mode was removed; use WinConsoleServer (HanchoTerm or wct)";

enum class ProcState {
    Running = 0,
    Completed = 1,
    Failed = 2,
    TimedOut = 3,
    IdleTimedOut = 4,
    Killed = 5,
    StartupTimedOut = 6
};

std::wstring Utf8ToWide(const std::string& utf8);
std::string WideToUtf8(const std::wstring& wide);
// Command output as valid UTF-8. Valid lines are unchanged; a line that is not UTF-8 is read in the
// system code page (Japanese Windows tools write Shift-JIS). JSON dump() throws on invalid UTF-8.
std::string ToValidUtf8(const std::string& text);

// Absolute path / current-directory helpers
std::wstring GetCurrentDirectoryWide();
std::wstring ResolveAbsolutePathWide(const std::wstring& path);
std::string ResolveAbsolutePathUtf8(const std::string& path);
// The real path of an existing file or directory: junctions and symlinks are followed, so two
// names of the same folder compare equal. A path that cannot be opened is only made absolute.
std::wstring ResolveFinalPathWide(const std::wstring& path);

// Portable filesystem helpers. Windows keeps its Win32 semantics; POSIX maps
// backslashes to the native separator before touching the filesystem.
#ifdef _WIN32
inline void SleepMs(uint32_t ms) { ::Sleep(ms); }
#else
void SleepMs(uint32_t ms);
#endif
void EnsureDirectoryWide(const std::wstring& dir);
bool PathExistsWide(const std::wstring& path);
bool IsDirectoryWide(const std::wstring& path);
bool RemoveFileWide(const std::wstring& path);
std::vector<std::wstring> ListDirectoryWide(const std::wstring& dir,
                                            const std::wstring& pattern = L"*");
// File stamp (mtime + size + existence) fetched in a single stat syscall.
struct FileStamp {
    uint64_t mtime100ns = 0;
    uint64_t sizeBytes = 0;
    bool exists = false;
    bool operator==(const FileStamp& o) const {
        return exists == o.exists && mtime100ns == o.mtime100ns && sizeBytes == o.sizeBytes;
    }
    bool operator!=(const FileStamp& o) const { return !(*this == o); }
};
FileStamp GetFileStampWide(const std::wstring& path);
// File mtime in 100 ns units since 1601-01-01, the same clock the behaviour
// tree uses for filesNewer comparisons.
bool GetFileMtimeWide(const std::wstring& path, uint64_t& outFiletime);
uint64_t GetSystemTimeAsFiletime100ns();
std::string GetTempDirectoryUtf8();
std::string GetExecutablePathUtf8();
uint32_t GetCurrentProcessIdPortable();
// Unix domain socket on POSIX, Named Pipe name on Windows.
std::string GetIpcEndpointUtf8();
bool WideEqualsIgnoreCase(const std::wstring& a, const std::wstring& b);
std::wstring ToNativePathWide(const std::wstring& path);
std::wstring PathJoinWide(const std::wstring& left, const std::wstring& right);

// Write one hancho.event/1 line to HANCHO_EVENT_PIPE. The endpoint is a
// Named Pipe on Windows and a Unix domain socket on POSIX.
bool WriteHanchoEventLine(const std::string& endpoint, const std::string& line,
                          std::string& outError);

// Environment variables Hancho sets for a single job process. They must never outlive
// that job: when a core is restarted from inside a worker shell (for example
// `hancho-cli core restart` run by an LLM worker), the core would inherit the worker's
// job id, event pipe, permits and engine permission block, and pass them on to every
// later job. ClearJobEnvironment() removes them from this process at startup, and
// IsJobEnvironmentName() lets the child environment builder drop any that still leak in.
void ClearJobEnvironment();
bool IsJobEnvironmentName(const std::string& name);

std::string ExecModeToString(ExecMode mode);
ExecMode StringToExecMode(const std::string& s);
bool TryParseExecMode(const std::string& s, ExecMode& outMode, std::string& outError);
bool IsPtyModeString(const std::string& s);
std::string ProcStateToString(ProcState state);
ProcState StringToProcState(const std::string& s);
std::wstring ProcStateToDisplayWide(ProcState state, bool isIdleWarning);

// Strip ANSI/VT100 escape codes from ConPTY output for clean display & LLM reading
std::string StripAnsiCodes(const std::string& input);

// Trims leading and trailing whitespace characters (space, tab, cr, lf)
std::string Trim(const std::string& s);

// Lowercase hex SHA-256 digest. Used for instructions_file versioning and routine inputs snapshots.
std::string Sha256Hex(const std::string& input);

inline bool LocalTimeFromSec(const time_t* t, std::tm* out) {
#ifdef _WIN32
    return localtime_s(out, t) == 0;
#else
    return localtime_r(t, out) != nullptr;
#endif
}

// Normalize line endings (\r\n) for Win32 Edit control display
std::wstring NormalizeCrLfWide(const std::string& utf8Clean);

// Extract last meaningful non-empty line for dashboard preview
std::string GetLastNonEmptyLine(const std::string& text, size_t maxLen = 120);

// Tail helper: return last N lines of text
std::string GetTailLines(const std::string& text, int maxLines);

// Simple JSON escaping and lightweight key-value extraction for IPC & MCP
std::string JsonEscape(const std::string& s);
std::string JsonGetString(const std::string& json, const std::string& key, const std::string& defaultVal = "");
int64_t JsonGetInt(const std::string& json, const std::string& key, int64_t defaultVal = 0);
bool JsonGetBool(const std::string& json, const std::string& key, bool defaultVal = false);

// True when text has kana, kanji or hangul (the summary and title are stored in English).
bool IsNonEnglishText(const std::string& text);
// Adds "warnings" to a JSON object response for each summary/title in argsJson (top level, or in
// the "jobs" array) that is not English. Nothing is rejected. Returns responseJson unchanged when
// there is nothing to warn about or it is not a JSON object.
std::string AppendNonEnglishWarnings(const std::string& responseJson, const std::string& argsJson);

uint64_t GetNowTickMs();

#ifdef HANCHO_DEMO_BUILD
bool IsDemoMode();
void SetDemoMode(bool enabled, int64_t fixedNowSec = 0);
void EnableDemoModeFromArgs(int64_t fixedNowSec = 0);
std::string GetDummyLlmExecutableUtf8();
// --dummy-llm <path>: command used for dummy jobs instead of hancho-dummy.exe. Call once at startup.
void SetDummyLlmOverride(const std::string& path);
int64_t GetNowEpochSec();
int64_t GetNowEpochMs();
#else
inline bool IsDemoMode() { return false; }
inline void SetDemoMode(bool, int64_t = 0) {}
inline void EnableDemoModeFromArgs(int64_t = 0) {}
inline int64_t GetNowEpochSec() { return static_cast<int64_t>(::time(nullptr)); }
inline int64_t GetNowEpochMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}
#endif

std::string GetCurrentTimestampStr();
int64_t ParseTimestampStrToEpoch(const std::string& s);
// Parses a relative duration such as "30m", "6h" or "2d" into seconds.
// Returns false for empty, malformed, or negative input.
bool ParseDurationToSec(const std::string& s, int64_t& outSec);
std::string GetFileTimestampStr();
std::string FormatDurationSec(uint64_t ms);
std::string FormatUptimeHMS(uint64_t ms);
std::string FormatBytes(uint64_t bytes);

// Persistent logging helpers (used by MCP, CLI, IPC, and ProcessManager)
std::wstring GetDefaultLogsDirectoryWide();
std::wstring GetLogsDirectoryWide();
std::string GetLogsDirectoryUtf8();

// Data directory override: logs, state, task queues and config all live here.
// Set from --data-dir (or HANCHO_LOG_DIR) before starting IPC/GUI.
// A custom data directory gets its own Named Pipe and GUI mutex, so several
// projects can run independent dashboards at the same time.
void SetDataDirectoryOverride(const std::wstring& dir);
std::wstring GetDataDirectoryOverride();
bool HasCustomDataDirectory();
std::wstring GetEffectiveDataDirectoryWide();
// "explicit" (--data-dir), "env" (HANCHO_LOG_DIR), "project" (auto-detected .hancho)
// or "default" (<exe folder>\logs). Call GetEffectiveDataDirectoryWide first.
const char* GetDataDirSourceName();

// IPC response codec. encodings: "json" | "msgpack"; compressions: "" | "lznt1" | "deflate".
// A plain JSON response without compression is returned unchanged (backward compatible).
// The "HPC2" envelope carries encoding and compression flags for the other combinations.
std::string IpcEncodeResponse(const std::string& jsonText, const std::string& encoding,
                              const std::string& compression);
bool IpcDecodeResponse(const std::string& wire, std::string& outJson);

// Active core registry: a running core publishes its effective data directory so a later
// CLI or dashboard launched without an explicit --data-dir can join the same instance.
void RegisterActiveCore();
void UnregisterActiveCore();
// Reads the live PID recorded in active-cores/core-<tag>.json for the effective data directory.
// Returns 0 if missing, malformed, or the recorded process is no longer alive.
DWORD ReadActiveCorePidForDataDir();
// Returns true when a single live core's data dir was adopted. With several live cores a
// warning is returned and the caller must pass --data-dir explicitly.
bool AdoptActiveCoreDataDir(std::string& outWarning);

// Formats a data directory path as a safely quoted `--data-dir "<dir>"` CLI argument,
// handling trailing backslashes (e.g. drive roots like D:\ -> D:\.) so the closing quote
// is never escaped on Windows.
std::wstring FormatDataDirCliArgWide(const std::wstring& dir);

// Dashboard window title. It always carries the effective data directory, including
// the default one, so a title alone identifies the instance. Matching is tolerant of
// case, / vs \ and a trailing separator, and accepts the legacy plain "Hancho" title
// only for the default data directory.
std::wstring DashboardWindowTitle(const std::wstring& dataDir);
bool DashboardTitleMatches(const std::wstring& title, const std::wstring& dataDir);

std::wstring GetPipeNameWide();
std::wstring GetGuiMutexNameWide();
std::string SanitizeFileNameComponent(const std::string& s);
void AppendToLogFileWide(const std::wstring& filePath, const std::string& data);
void WriteFileAtomicWide(const std::wstring& filePath, const std::string& data, bool durable = false);
std::string ReadFileUtf8Wide(const std::wstring& filePath);
// Reads the last maxLines lines by seeking backwards from EOF in 64 KB chunks.
// Reads at most maxBytes and returns the tail lines in forward order.
std::string ReadFileTailLinesWide(const std::wstring& filePath, size_t maxLines,
                                  size_t maxBytes = 256 * 1024);
void WriteAuditLog(const std::string& category, const std::string& message);

// Thread-safe cache keyed by file path, validated by FileStamp (mtime + size +
// existence). Unchanged files return the cached value without opening or
// parsing the file; missing files are negatively cached.
template <typename T>
class CachedJsonFile {
public:
    using Parser = std::function<bool(const std::string& content, T& outValue, std::string& outErr)>;

    bool GetOrLoad(const std::wstring& path, const Parser& parseFn, T& outValue, std::string& outErr) {
        const FileStamp stamp = GetFileStampWide(path);
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = entries_.find(path);
        if (it != entries_.end() && it->second.valid && it->second.stamp == stamp) {
            outValue = it->second.value;
            outErr = it->second.err;
            return it->second.ok;
        }

        std::string content;
        if (stamp.exists) content = ReadFileUtf8Wide(path);
        T value{};
        std::string err;
        bool ok = false;
        if (parseFn) ok = parseFn(content, value, err);

        Entry& entry = entries_[path];
        entry.stamp = stamp;
        entry.value = value;
        entry.valid = true;
        entry.ok = ok;
        entry.err = err;

        outValue = std::move(value);
        outErr = std::move(err);
        return ok;
    }

    void Update(const std::wstring& path, const T& value) {
        const FileStamp stamp = GetFileStampWide(path);
        std::lock_guard<std::mutex> lock(mutex_);
        Entry& entry = entries_[path];
        entry.stamp = stamp;
        entry.value = value;
        entry.valid = true;
        entry.ok = true;
        entry.err.clear();
    }

    void Invalidate(const std::wstring& path) {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.erase(path);
    }

private:
    struct Entry {
        FileStamp stamp;
        T value{};
        bool valid = false;
        bool ok = false;
        std::string err;
    };

    std::mutex mutex_;
    std::map<std::wstring, Entry> entries_;
};

// Persistent append handle for log / JSONL files. Keeps the handle open across
// appends; movable and non-copyable, closes on destruction.
class BufferedLogAppender {
public:
    BufferedLogAppender() = default;
    ~BufferedLogAppender();
    BufferedLogAppender(BufferedLogAppender&& other) noexcept;
    BufferedLogAppender& operator=(BufferedLogAppender&& other) noexcept;
    BufferedLogAppender(const BufferedLogAppender&) = delete;
    BufferedLogAppender& operator=(const BufferedLogAppender&) = delete;

    bool Open(const std::wstring& filePath);
    bool Append(std::string_view data);
    void Flush();
    void Close();
    bool IsOpen() const { return nativeHandle_ != nullptr; }
    const std::wstring& Path() const { return path_; }

private:
    void* nativeHandle_ = nullptr;
    std::wstring path_;
};

// App configuration loaded from <data-dir>/config.json.
constexpr int64_t kDefaultTaskListRecentCount = 30;
// When an escalate node has no fallback and this many seconds pass, an LLM from
// escalate_fallback_list answers instead of leaving the tree waiting for bt_resume.
// 0 disables the default fallback.
constexpr int kDefaultEscalateFallbackAfterSec = 60;
struct AppConfig {
    int64_t taskListRecentCount = kDefaultTaskListRecentCount;
    int escalateFallbackAfterSec = kDefaultEscalateFallbackAfterSec;
    std::string escalateFallbackList = "supervisor";
    std::string theme;
    bool autoFallbackAgentList = true;
};
AppConfig LoadAppConfig();
int64_t GetTaskListRecentCount();

// Project data reset (hancho-cli reset). The targets are every entry directly under the
// effective data directory (taskqueues/, logs, proc_* files, config.json, ...).
std::vector<std::wstring> ListProjectDataEntriesWide();
// True while a Hancho GUI/IPC instance holds this data directory's mutex.
bool IsHanchoRunningForDataDirWide();
// Removes all entries under the data directory; the directory itself is kept.
// Returns the number of top-level entries removed; outError is set if any removal failed.
size_t ResetProjectDataWide(std::string& outError);

// Who is calling hancho-cli, for task queue job origins: a JSON object with label, client,
// session (PC_ORIGIN_SESSION or CLAUDE_CODE_SESSION_ID), host_session
// (CLAUDE_CODE_HOST_SESSION_ID), cwd and pid (CLAUDE_PID, else the parent process).
std::string BuildCallerOriginJson(const std::string& client, const std::string& label);
// The filter that means "jobs this caller added": its session id, or "pid:<n>" without one.
std::string CallerSelfOriginFilter();

// A deterministic one-file edit for tiny fixes: no LLM, no full test suite. Hancho runs the
// generated PowerShell script as a task-queue job with maxAttempts=1 and a short timeout.
struct QuickFixSpec {
    std::string file;
    std::string find;
    std::string replace;
    std::string check;      // optional regex that must match after the edit
    bool all = false;       // replace every occurrence instead of the first
    bool checkLiteral = false; // treat `check` as a literal string, not a regex
};
std::string BuildQuickFixPowerShell(const QuickFixSpec& spec);
// Command line for a written .ps1 (UTF-8 with BOM); the caller writes the script.
std::string BuildQuickFixCommandLine(const std::wstring& scriptPath);

} // namespace pc
