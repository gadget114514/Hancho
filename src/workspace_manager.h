#pragma once

#include "common.h"
#include "nlohmann/json.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace pc {

struct BtWorkspacePolicy {
    std::string mode = "inherit";        // "inherit" | "worktree" | "copy"
    std::string baseRef = "HEAD";        // worktree base ref
    std::string branch;                  // optional branch template
    std::string cleanup = "onSuccess";   // "onSuccess" | "always" | "never"
    std::vector<std::string> sharedLinks;
    bool configured = false;
};

namespace workspace_detail {

inline std::mutex& RegistryMutex() {
    static std::mutex m;
    return m;
}

inline int64_t NowEpochMsWs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

inline std::string QuoteArgWs(const std::string& s) {
    if (s.find_first_of(" \t\"&|^<>()") == std::string::npos) return s;
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += "\\\"";
        else out.push_back(c);
    }
    out += "\"";
    return out;
}

inline int RunCommandSyncWs(const std::string& cmd, std::string& outOutput) {
    outOutput.clear();
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE readPipe = nullptr, writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) return -1;
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = writePipe;
    si.hStdError = writePipe;
    si.hStdInput = nullptr;

    std::wstring cmdW = Utf8ToWide(cmd);
    std::vector<wchar_t> cmdBuf(cmdW.begin(), cmdW.end());
    cmdBuf.push_back(L'\0');

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(writePipe);
    if (!ok) {
        CloseHandle(readPipe);
        return -1;
    }

    char buf[4096];
    DWORD bytesRead = 0;
    while (ReadFile(readPipe, buf, sizeof(buf), &bytesRead, nullptr) && bytesRead > 0) {
        outOutput.append(buf, bytesRead);
    }
    CloseHandle(readPipe);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return static_cast<int>(exitCode);
#else
    FILE* pipe = popen((cmd + " 2>&1").c_str(), "r");
    if (!pipe) return -1;
    char buf[4096];
    while (fgets(buf, sizeof(buf), pipe) != nullptr) {
        outOutput += buf;
    }
    int status = pclose(pipe);
    return status;
#endif
}

inline std::wstring WorktreesRootWide(const std::string& dataDirUtf8, const std::string& fallbackCwd) {
    if (!dataDirUtf8.empty()) {
        return PathJoinWide(Utf8ToWide(dataDirUtf8), L"worktrees");
    }
    return PathJoinWide(Utf8ToWide(fallbackCwd.empty() ? "." : fallbackCwd), L".hancho-worktrees");
}

inline nlohmann::json LoadJsonArrayFile(const std::wstring& pathW) {
    if (!PathExistsWide(pathW)) return nlohmann::json::array();
    nlohmann::json j = nlohmann::json::parse(ReadFileUtf8Wide(pathW), nullptr, false);
    return j.is_array() ? j : nlohmann::json::array();
}

inline void SaveJsonArrayFile(const std::wstring& pathW, const nlohmann::json& arr) {
    std::filesystem::path p(pathW);
    if (p.has_parent_path()) EnsureDirectoryWide(p.parent_path().wstring());
    WriteFileAtomicWide(pathW, arr.dump(2) + "\n");
}

inline void UpsertWorkspaceRecord(const std::string& dataDirUtf8,
                                  const std::string& fallbackCwd,
                                  const nlohmann::json& rec) {
    std::lock_guard<std::mutex> lock(RegistryMutex());
    std::wstring regPath = PathJoinWide(WorktreesRootWide(dataDirUtf8, fallbackCwd), L".workspaces.json");
    nlohmann::json arr = LoadJsonArrayFile(regPath);
    const std::string wtPath = rec.value("worktreePath", std::string());
    bool replaced = false;
    for (auto& el : arr) {
        if (el.is_object() && el.value("worktreePath", std::string()) == wtPath) {
            el = rec;
            replaced = true;
            break;
        }
    }
    if (!replaced) arr.push_back(rec);
    SaveJsonArrayFile(regPath, arr);
}

inline void RemoveWorkspaceRecord(const std::string& dataDirUtf8,
                                  const std::string& fallbackCwd,
                                  const std::string& wtPath) {
    std::lock_guard<std::mutex> lock(RegistryMutex());
    std::wstring regPath = PathJoinWide(WorktreesRootWide(dataDirUtf8, fallbackCwd), L".workspaces.json");
    nlohmann::json arr = LoadJsonArrayFile(regPath);
    nlohmann::json next = nlohmann::json::array();
    for (const auto& el : arr) {
        if (el.is_object() && el.value("worktreePath", std::string()) == wtPath) continue;
        next.push_back(el);
    }
    SaveJsonArrayFile(regPath, next);
}

inline void AppendPendingPrune(const std::string& dataDirUtf8,
                               const std::string& fallbackCwd,
                               const nlohmann::json& rec) {
    std::lock_guard<std::mutex> lock(RegistryMutex());
    std::wstring ppPath = PathJoinWide(WorktreesRootWide(dataDirUtf8, fallbackCwd), L".pending-prune.json");
    nlohmann::json arr = LoadJsonArrayFile(ppPath);
    const std::string wtPath = rec.value("worktreePath", std::string());
    bool exists = false;
    for (auto& el : arr) {
        if (el.is_object() && el.value("worktreePath", std::string()) == wtPath) {
            el = rec;
            exists = true;
            break;
        }
    }
    if (!exists) arr.push_back(rec);
    SaveJsonArrayFile(ppPath, arr);
}

inline std::string TrimWsOutput(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    return s;
}

inline bool TryRemoveSingleWorktree(const std::string& mode,
                                    const std::string& repoRoot,
                                    const std::string& wtPath,
                                    const std::string& branch,
                                    std::string& outErr) {
    outErr.clear();
    std::wstring wtW = Utf8ToWide(wtPath);
    std::error_code ec;

    if (mode == "worktree" && !repoRoot.empty()) {
        std::string gitOut;
        const std::string rmCmd = "git -C " + QuoteArgWs(repoRoot) + " worktree remove --force " + QuoteArgWs(wtPath);
        int rc = RunCommandSyncWs(rmCmd, gitOut);
        if (rc != 0) outErr = TrimWsOutput(gitOut);
    }

    // Phase 0 finding: if git worktree remove fails due to file lock, it still deletes
    // .git/worktrees/<name>, causing subsequent git worktree remove calls to fail with
    // exit 128 ("is not a working tree"). Always fall back to direct recursive delete + prune.
    if (std::filesystem::exists(std::filesystem::path(wtW), ec)) {
        std::filesystem::remove_all(std::filesystem::path(wtW), ec);
        if (ec && outErr.empty()) {
            outErr = ec.message();
        }
    }

    if (std::filesystem::exists(std::filesystem::path(wtW), ec)) {
        if (outErr.empty()) outErr = "directory still exists after remove_all";
        return false;
    }

    if (mode == "worktree" && !repoRoot.empty()) {
        std::string pruneOut;
        RunCommandSyncWs("git -C " + QuoteArgWs(repoRoot) + " worktree prune", pruneOut);
        if (!branch.empty()) {
            std::string brOut;
            RunCommandSyncWs("git -C " + QuoteArgWs(repoRoot) + " branch -D " + QuoteArgWs(branch), brOut);
        }
    }
    return true;
}

} // namespace workspace_detail

struct AcquiredWorkspace {
    std::string mode;
    std::string repoRoot;
    std::string worktreePath;
    std::string branch;
};

inline bool AcquireWorkspace(const BtWorkspacePolicy& policy,
                             const std::string& baseCwd,
                             const std::string& btId,
                             const std::string& nodeKey,
                             const std::string& dataDirUtf8,
                             AcquiredWorkspace& out,
                             std::string& outErr) {
    outErr.clear();
    out = AcquiredWorkspace{};
    out.mode = policy.mode;
    if (policy.mode.empty() || policy.mode == "inherit") {
        out.worktreePath = baseCwd;
        return true;
    }

    const std::wstring rootBaseW = workspace_detail::WorktreesRootWide(dataDirUtf8, baseCwd);
    const std::wstring btFolderW = PathJoinWide(rootBaseW, Utf8ToWide(SanitizeFileNameComponent(btId)));
    EnsureDirectoryWide(btFolderW);
    const std::wstring wtW = PathJoinWide(btFolderW, Utf8ToWide(SanitizeFileNameComponent(nodeKey)));
    const std::string wtPath = WideToUtf8(wtW);

    if (policy.mode == "worktree") {
        std::string topOut;
        if (workspace_detail::RunCommandSyncWs(
                "git -C " + workspace_detail::QuoteArgWs(baseCwd) + " rev-parse --show-toplevel",
                topOut) != 0) {
            outErr = "workspace mode 'worktree' requires a git repository at '" + baseCwd + "': " +
                     workspace_detail::TrimWsOutput(topOut);
            return false;
        }
        out.repoRoot = workspace_detail::TrimWsOutput(topOut);
        out.branch = !policy.branch.empty()
            ? policy.branch
            : ("hancho/" + SanitizeFileNameComponent(btId) + "/" + SanitizeFileNameComponent(nodeKey));
        const std::string baseRef = policy.baseRef.empty() ? "HEAD" : policy.baseRef;

        // Clean up stale directory if left from an earlier aborted run
        std::error_code ec;
        if (std::filesystem::exists(std::filesystem::path(wtW), ec)) {
            std::string dummyErr;
            workspace_detail::TryRemoveSingleWorktree("worktree", out.repoRoot, wtPath, "", dummyErr);
        }

        std::string addOut;
        const std::string addCmd = "git -C " + workspace_detail::QuoteArgWs(out.repoRoot) +
                                   " worktree add -B " + workspace_detail::QuoteArgWs(out.branch) + " " +
                                   workspace_detail::QuoteArgWs(wtPath) + " " +
                                   workspace_detail::QuoteArgWs(baseRef);
        if (workspace_detail::RunCommandSyncWs(addCmd, addOut) != 0) {
            outErr = "git worktree add failed: " + workspace_detail::TrimWsOutput(addOut);
            return false;
        }
    } else if (policy.mode == "copy") {
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(wtW), ec);
        std::filesystem::create_directories(std::filesystem::path(wtW), ec);
        std::filesystem::copy(std::filesystem::path(Utf8ToWide(baseCwd)),
                              std::filesystem::path(wtW),
                              std::filesystem::copy_options::recursive |
                                  std::filesystem::copy_options::overwrite_existing,
                              ec);
        if (ec) {
            outErr = "workspace copy failed: " + ec.message();
            return false;
        }
        out.repoRoot = baseCwd;
    } else {
        outErr = "unknown workspace mode: " + policy.mode;
        return false;
    }

    // Create sharedLinks junctions / symlinks for read-only caches
    for (const auto& rel : policy.sharedLinks) {
        if (rel.empty()) continue;
        std::filesystem::path src = std::filesystem::path(Utf8ToWide(out.repoRoot)) / Utf8ToWide(rel);
        std::filesystem::path dst = std::filesystem::path(wtW) / Utf8ToWide(rel);
        std::error_code ec;
        if (!std::filesystem::exists(src, ec)) continue;
        if (dst.has_parent_path()) std::filesystem::create_directories(dst.parent_path(), ec);
        if (std::filesystem::exists(dst, ec)) std::filesystem::remove_all(dst, ec);
#ifdef _WIN32
        if (std::filesystem::is_directory(src, ec)) {
            std::string mkOut;
            workspace_detail::RunCommandSyncWs(
                "cmd /c mklink /J " + workspace_detail::QuoteArgWs(WideToUtf8(dst.wstring())) + " " +
                    workspace_detail::QuoteArgWs(WideToUtf8(src.wstring())),
                mkOut);
        } else {
            std::filesystem::create_symlink(src, dst, ec);
        }
#else
        std::filesystem::create_symlink(src, dst, ec);
#endif
    }

    out.worktreePath = wtPath;
    workspace_detail::UpsertWorkspaceRecord(dataDirUtf8, baseCwd, {
        {"btId", btId},
        {"nodeKey", nodeKey},
        {"mode", out.mode},
        {"repoRoot", out.repoRoot},
        {"worktreePath", out.worktreePath},
        {"branch", out.branch},
        {"status", "active"},
        {"createdAtMs", workspace_detail::NowEpochMsWs()}
    });
    return true;
}

inline bool ReleaseWorkspace(const AcquiredWorkspace& ws,
                             const std::string& cleanup,
                             bool succeeded,
                             const std::string& btId,
                             const std::string& nodeKey,
                             const std::string& dataDirUtf8,
                             std::string& outStatus,
                             std::string& outWarning,
                             const std::vector<int>& retryDelaysMs = {1000, 3000, 5000}) {
    outWarning.clear();
    if (ws.mode.empty() || ws.mode == "inherit" || ws.worktreePath.empty()) {
        outStatus = "inherit";
        return true;
    }
    const bool shouldRemove = (cleanup == "always") || (cleanup != "never" && succeeded);
    if (!shouldRemove) {
        outStatus = "retained";
        workspace_detail::UpsertWorkspaceRecord(dataDirUtf8, ws.repoRoot, {
            {"btId", btId},
            {"nodeKey", nodeKey},
            {"mode", ws.mode},
            {"repoRoot", ws.repoRoot},
            {"worktreePath", ws.worktreePath},
            {"branch", ws.branch},
            {"status", "retained"},
            {"updatedAtMs", workspace_detail::NowEpochMsWs()}
        });
        return true;
    }

    std::string lastErr;
    const size_t maxAttempts = 3;
    for (size_t attempt = 0; attempt < maxAttempts; ++attempt) {
        if (workspace_detail::TryRemoveSingleWorktree(ws.mode, ws.repoRoot, ws.worktreePath, ws.branch, lastErr)) {
            workspace_detail::RemoveWorkspaceRecord(dataDirUtf8, ws.repoRoot, ws.worktreePath);
            outStatus = "removed";
            return true;
        }
        if (attempt + 1 < maxAttempts && attempt < retryDelaysMs.size() && retryDelaysMs[attempt] > 0) {
            SleepMs(static_cast<uint32_t>(retryDelaysMs[attempt]));
        }
    }

    // Windows file lock resilience: move to .pending-prune instead of failing a succeeded job.
    outStatus = "pending-prune";
    outWarning = "workspace locked; queued in .pending-prune: " + lastErr;
    const int64_t nowMs = workspace_detail::NowEpochMsWs();
    nlohmann::json rec = {
        {"btId", btId},
        {"nodeKey", nodeKey},
        {"mode", ws.mode},
        {"repoRoot", ws.repoRoot},
        {"worktreePath", ws.worktreePath},
        {"branch", ws.branch},
        {"status", "pending-prune"},
        {"lastError", lastErr},
        {"failedAtMs", nowMs}
    };
    workspace_detail::UpsertWorkspaceRecord(dataDirUtf8, ws.repoRoot, rec);
    workspace_detail::AppendPendingPrune(dataDirUtf8, ws.repoRoot, rec);
    return true;
}

inline nlohmann::json ListWorkspacesJson(const std::string& dataDirUtf8, const std::string& fallbackCwd = ".") {
    std::lock_guard<std::mutex> lock(workspace_detail::RegistryMutex());
    std::wstring rootW = workspace_detail::WorktreesRootWide(dataDirUtf8, fallbackCwd);
    nlohmann::json wsArr = workspace_detail::LoadJsonArrayFile(PathJoinWide(rootW, L".workspaces.json"));
    nlohmann::json ppArr = workspace_detail::LoadJsonArrayFile(PathJoinWide(rootW, L".pending-prune.json"));
    return {
        {"ok", true},
        {"worktreesDir", WideToUtf8(rootW)},
        {"workspaces", std::move(wsArr)},
        {"pendingPrune", std::move(ppArr)}
    };
}

inline nlohmann::json PruneWorkspacesJson(const std::string& dataDirUtf8,
                                          int64_t olderThanSec = 0,
                                          bool force = false,
                                          const std::string& fallbackCwd = ".") {
    const int64_t nowMs = workspace_detail::NowEpochMsWs();
    std::wstring rootW = workspace_detail::WorktreesRootWide(dataDirUtf8, fallbackCwd);
    nlohmann::json ppArr;
    nlohmann::json wsArr;
    {
        std::lock_guard<std::mutex> lock(workspace_detail::RegistryMutex());
        ppArr = workspace_detail::LoadJsonArrayFile(PathJoinWide(rootW, L".pending-prune.json"));
        wsArr = workspace_detail::LoadJsonArrayFile(PathJoinWide(rootW, L".workspaces.json"));
    }

    int pruned = 0;
    int failed = 0;
    nlohmann::json remainingPp = nlohmann::json::array();
    nlohmann::json remainingWs = nlohmann::json::array();
    std::vector<std::string> removedPaths;

    auto tryPrune = [&](const nlohmann::json& item) -> bool {
        const std::string mode = item.value("mode", std::string("worktree"));
        const std::string repo = item.value("repoRoot", std::string());
        const std::string wt = item.value("worktreePath", std::string());
        const std::string br = item.value("branch", std::string());
        std::string err;
        if (workspace_detail::TryRemoveSingleWorktree(mode, repo, wt, br, err)) {
            pruned++;
            removedPaths.push_back(wt);
            return true;
        }
        failed++;
        return false;
    };

    for (const auto& item : ppArr) {
        if (!item.is_object()) continue;
        if (!tryPrune(item)) remainingPp.push_back(item);
    }

    for (const auto& item : wsArr) {
        if (!item.is_object()) continue;
        const std::string wt = item.value("worktreePath", std::string());
        bool alreadyRemoved = false;
        for (const auto& rp : removedPaths) {
            if (rp == wt) { alreadyRemoved = true; break; }
        }
        if (alreadyRemoved) continue;

        const std::string st = item.value("status", std::string());
        const int64_t ts = item.value("updatedAtMs", item.value("createdAtMs", nowMs));
        const bool oldEnough = (olderThanSec <= 0) || ((nowMs - ts) >= olderThanSec * 1000);
        if ((st == "pending-prune") || (force && oldEnough) || (st == "retained" && olderThanSec > 0 && oldEnough)) {
            if (!tryPrune(item)) remainingWs.push_back(item);
        } else {
            remainingWs.push_back(item);
        }
    }

    {
        std::lock_guard<std::mutex> lock(workspace_detail::RegistryMutex());
        workspace_detail::SaveJsonArrayFile(PathJoinWide(rootW, L".pending-prune.json"), remainingPp);
        workspace_detail::SaveJsonArrayFile(PathJoinWide(rootW, L".workspaces.json"), remainingWs);
    }

    return {
        {"ok", true},
        {"pruned", pruned},
        {"failed", failed},
        {"removedPaths", std::move(removedPaths)},
        {"remainingPendingPrune", remainingPp.size()}
    };
}

} // namespace pc
