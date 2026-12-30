// Headless regression test for default vs custom data directory pipe/mutex naming
// and AdoptActiveCoreDataDir (src/common.cpp).
//
// Build: cmake --build build --config Release --target data_dir_smoke
// Run:   build\Release\data_dir_smoke.exe

#include "common.h"
#include "nlohmann/json.hpp"

#include <windows.h>
#include <cstdio>
#include <filesystem>
#include <string>

using namespace pc;

namespace {

int g_failures = 0;

void Check(bool cond, const char* label) {
    std::printf("%s %s\n", cond ? "[PASS]" : "[FAIL]", label);
    std::fflush(stdout);
    if (!cond) ++g_failures;
}

void RemoveDirBestEffort(const std::wstring& dir) {
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(dir), ec);
}

} // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);

    wchar_t tempBase[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempBase);
    const std::wstring testRoot = std::wstring(tempBase) + L"hancho_data_dir_smoke_" +
                                  std::to_wstring(GetCurrentProcessId());
    RemoveDirBestEffort(testRoot);

    const std::wstring emptyCwd = testRoot + L"\\cwd";
    const std::wstring fakeLocalAppData = testRoot + L"\\localappdata";
    const std::wstring customDir = testRoot + L"\\custom_data";
    const std::wstring otherInstallDefault = testRoot + L"\\other_install\\logs";
    EnsureDirectoryWide(emptyCwd);
    EnsureDirectoryWide(fakeLocalAppData);
    EnsureDirectoryWide(customDir);
    EnsureDirectoryWide(otherInstallDefault);

    // Isolate cwd (no .hancho), HANCHO_LOG_DIR, and LOCALAPPDATA (active-cores registry).
    SetCurrentDirectoryW(emptyCwd.c_str());
    SetEnvironmentVariableW(L"HANCHO_LOG_DIR", nullptr);
    SetEnvironmentVariableW(L"LOCALAPPDATA", fakeLocalAppData.c_str());

    const std::wstring defaultDir = GetDefaultLogsDirectoryWide();

    // 1. Default state: unhashed pipe and mutex.
    SetDataDirectoryOverride(L"");
    Check(!HasCustomDataDirectory(), "default: HasCustomDataDirectory is false");
    Check(GetPipeNameWide() == kPipeName, "default: pipe is unhashed kPipeName");
    Check(GetGuiMutexNameWide() == kMutexName, "default: mutex is unhashed kMutexName");

    // 2. Explicit override equal to default dir (exact, trailing slash, case-variant).
    SetDataDirectoryOverride(defaultDir);
    Check(!HasCustomDataDirectory(), "explicit default dir: HasCustomDataDirectory is false");
    Check(GetPipeNameWide() == kPipeName, "explicit default dir: pipe is unhashed kPipeName");
    Check(GetGuiMutexNameWide() == kMutexName, "explicit default dir: mutex is unhashed kMutexName");

    SetDataDirectoryOverride(defaultDir + L"\\");
    Check(!HasCustomDataDirectory(), "explicit default dir with trailing slash: HasCustomDataDirectory is false");
    Check(GetPipeNameWide() == kPipeName, "explicit default dir with trailing slash: pipe is unhashed kPipeName");

    std::wstring upperDefault = defaultDir;
    for (wchar_t& ch : upperDefault) ch = static_cast<wchar_t>(towupper(ch));
    SetDataDirectoryOverride(upperDefault);
    Check(!HasCustomDataDirectory(), "explicit default dir upper-case: HasCustomDataDirectory is false");
    Check(GetPipeNameWide() == kPipeName, "explicit default dir upper-case: pipe is unhashed kPipeName");

    // 3. HANCHO_LOG_DIR pointing to default dir.
    SetDataDirectoryOverride(L"");
    SetEnvironmentVariableW(L"HANCHO_LOG_DIR", defaultDir.c_str());
    Check(!HasCustomDataDirectory(), "HANCHO_LOG_DIR=default: HasCustomDataDirectory is false");
    Check(GetPipeNameWide() == kPipeName, "HANCHO_LOG_DIR=default: pipe is unhashed kPipeName");
    Check(GetGuiMutexNameWide() == kMutexName, "HANCHO_LOG_DIR=default: mutex is unhashed kMutexName");
    SetEnvironmentVariableW(L"HANCHO_LOG_DIR", nullptr);

    // 4. RegisterActiveCore for default core, then AdoptActiveCoreDataDir from CLI.
    SetDataDirectoryOverride(L"");
    RegisterActiveCore();
    {
        std::string warn;
        Check(AdoptActiveCoreDataDir(warn), "adopt default active core: returns true");
        Check(warn.empty(), "adopt default active core: no warning");
        Check(!HasCustomDataDirectory(), "adopt default active core: HasCustomDataDirectory is false");
        Check(GetPipeNameWide() == kPipeName, "adopt default active core: pipe matches unhashed kPipeName");
        Check(GetGuiMutexNameWide() == kMutexName, "adopt default active core: mutex matches unhashed kMutexName");
        Check(std::string(GetDataDirSourceName()) == "default",
              "adopt default active core: source name remains default");
    }
    UnregisterActiveCore();
    SetDataDirectoryOverride(L"");

    // 5. Cross-install default core (different logs path, but unhashed default pipe in core-*.json).
    const std::wstring activeDir = fakeLocalAppData + L"\\Hancho\\active-cores";
    EnsureDirectoryWide(activeDir);
    const std::wstring otherCoreFile = activeDir + L"\\core-11223344.json";
    {
        const nlohmann::json rec = {
            {"dataDir", WideToUtf8(otherInstallDefault)},
            {"pid", static_cast<uint64_t>(GetCurrentProcessId())},
            {"pipe", WideToUtf8(kPipeName)},
            {"source", "default"},
            {"startedAt", GetCurrentTimestampStr()}
        };
        WriteFileAtomicWide(otherCoreFile, rec.dump(2));

        std::string warn;
        Check(AdoptActiveCoreDataDir(warn), "adopt cross-install default core: returns true");
        Check(warn.empty(), "adopt cross-install default core: no warning");
        Check(WideEqualsIgnoreCase(GetEffectiveDataDirectoryWide(), otherInstallDefault),
              "adopt cross-install default core: effective dir matches registered core");
        Check(!HasCustomDataDirectory(), "adopt cross-install default core: HasCustomDataDirectory is false");
        Check(GetPipeNameWide() == kPipeName, "adopt cross-install default core: pipe matches unhashed kPipeName");
        Check(GetGuiMutexNameWide() == kMutexName, "adopt cross-install default core: mutex matches unhashed kMutexName");
    }
    RemoveFileWide(otherCoreFile);

    // Setting a real custom override afterwards resets the adopted-default state.
    SetDataDirectoryOverride(customDir);
    const std::wstring expectedCustomPipe = GetPipeNameWide();
    const std::wstring expectedCustomMutex = GetGuiMutexNameWide();
    Check(HasCustomDataDirectory(), "custom dir: HasCustomDataDirectory is true");
    Check(expectedCustomPipe != kPipeName &&
              expectedCustomPipe.rfind(L"\\\\.\\pipe\\Hancho_IPC_v1_", 0) == 0,
          "custom dir: pipe has hash suffix");
    Check(expectedCustomMutex != kMutexName &&
              expectedCustomMutex.rfind(L"Local\\Hancho_GUI_Mutex_v1_", 0) == 0,
          "custom dir: mutex has hash suffix");

    // 6. RegisterActiveCore for custom core, then AdoptActiveCoreDataDir from CLI.
    RegisterActiveCore();
    SetDataDirectoryOverride(L"");
    {
        std::string warn;
        Check(AdoptActiveCoreDataDir(warn), "adopt custom active core: returns true");
        Check(warn.empty(), "adopt custom active core: no warning");
        Check(HasCustomDataDirectory(), "adopt custom active core: HasCustomDataDirectory is true");
        Check(GetPipeNameWide() == expectedCustomPipe, "adopt custom active core: pipe matches hashed core pipe");
        Check(GetGuiMutexNameWide() == expectedCustomMutex, "adopt custom active core: mutex matches hashed core mutex");
    }

    // 7. Multiple live cores (default + custom): returns false with warning and keeps default.
    SetDataDirectoryOverride(L"");
    RegisterActiveCore(); // default core alongside custom core
    {
        std::string warn;
        Check(!AdoptActiveCoreDataDir(warn), "multiple cores: returns false");
        Check(!warn.empty(), "multiple cores: returns warning");
        Check(GetDataDirectoryOverride().empty(), "multiple cores: leaves override empty");
        Check(!HasCustomDataDirectory(), "multiple cores: stays on default");
    }
    UnregisterActiveCore();
    SetDataDirectoryOverride(customDir);
    UnregisterActiveCore();

    // 8. PID reuse: a stale active-core record with a mismatched processStartTicks is ignored.
    {
        SetDataDirectoryOverride(customDir);
        RegisterActiveCore();
        const auto files = ListDirectoryWide(activeDir, L"core-*.json");
        Check(files.size() == 1, "pid reuse: registered one core-*.json file");
        if (!files.empty()) {
            nlohmann::json rec = nlohmann::json::parse(ReadFileUtf8Wide(files[0]), nullptr, false);
            rec["processStartTicks"] = static_cast<uint64_t>(1);
            WriteFileAtomicWide(files[0], rec.dump(2));
            Check(ReadActiveCorePidForDataDir() == 0,
                  "pid reuse: ReadActiveCorePidForDataDir ignores mismatched processStartTicks");
            SetDataDirectoryOverride(L"");
            std::string warn;
            Check(!AdoptActiveCoreDataDir(warn),
                  "pid reuse: AdoptActiveCoreDataDir ignores mismatched processStartTicks");
        }
        SetDataDirectoryOverride(customDir);
        UnregisterActiveCore();
    }

    SetDataDirectoryOverride(L"");

    // 9. Job-only environment variables must not survive a core restart from a worker shell.
    {
        SetEnvironmentVariableW(L"OPENCODE_PERMISSION", L"{\"bash\":{\"*\":\"deny\"}}");
        SetEnvironmentVariableW(L"HANCHO_ACTIVE", L"1");
        SetEnvironmentVariableW(L"HANCHO_EVENT_PIPE", L"\\\\.\\pipe\\hancho_stale_event");
        SetEnvironmentVariableW(L"HANCHO_JOB_ID", L"cards-1");
        SetEnvironmentVariableW(L"HANCHO_WORKER_PERMITS", L"{\"permits\":[]}");
        SetEnvironmentVariableW(L"PC_JOB_ID", L"job-1");
        Check(IsJobEnvironmentName("opencode_permission"),
              "job env: names are matched case-insensitively");
        Check(!IsJobEnvironmentName("PATH"), "job env: unrelated variables are left alone");
        ClearJobEnvironment();
        wchar_t buf[64] = {};
        Check(GetEnvironmentVariableW(L"OPENCODE_PERMISSION", buf, 64) == 0,
              "job env: ClearJobEnvironment removes OPENCODE_PERMISSION");
        Check(GetEnvironmentVariableW(L"HANCHO_ACTIVE", buf, 64) == 0,
              "job env: ClearJobEnvironment removes HANCHO_ACTIVE");
        Check(GetEnvironmentVariableW(L"HANCHO_EVENT_PIPE", buf, 64) == 0,
              "job env: ClearJobEnvironment removes HANCHO_EVENT_PIPE");
        Check(GetEnvironmentVariableW(L"HANCHO_JOB_ID", buf, 64) == 0,
              "job env: ClearJobEnvironment removes HANCHO_JOB_ID");
        Check(GetEnvironmentVariableW(L"HANCHO_WORKER_PERMITS", buf, 64) == 0,
              "job env: ClearJobEnvironment removes HANCHO_WORKER_PERMITS");
        Check(GetEnvironmentVariableW(L"PC_JOB_ID", buf, 64) == 0,
              "job env: ClearJobEnvironment removes PC_JOB_ID");
    }

    // 10. ResolveFinalPathWide follows junctions, so two names of one folder give the same path.
    {
        const std::wstring real = testRoot + L"\\RealFolder";
        const std::wstring link = testRoot + L"\\other-name";
        EnsureDirectoryWide(real + L"\\sub");
        const std::wstring cmd = L"mklink /J \"" + link + L"\" \"" + real + L"\" >nul";
        Check(_wsystem(cmd.c_str()) == 0, "final path: junction created");
        const std::wstring want = ResolveFinalPathWide(real);
        Check(want.size() > 11 && want.substr(want.size() - 11) == L"\\RealFolder" && want[1] == L':',
              "final path: a real folder keeps its drive path");
        Check(ResolveFinalPathWide(link) == want, "final path: a junction resolves to its target");
        Check(ResolveFinalPathWide(link + L"\\sub") == want + L"\\sub",
              "final path: a folder below a junction resolves too");
        const std::wstring missing = testRoot + L"\\missing";
        Check(ResolveFinalPathWide(missing) == ResolveAbsolutePathWide(missing),
              "final path: a missing path is only made absolute");
        RemoveDirectoryW(link.c_str());
    }

    RemoveDirBestEffort(testRoot);

    std::printf("%d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
