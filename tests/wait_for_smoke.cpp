// Headless smoke test for FS-03: wait_for output matching on long-running processes.
// Covers:
//   1. Delayed "ready" line matching (reason=matched, matchedLine, 1-based lineNumber)
//   2. Ignoring old output by default (reason=timeout) vs --from-start (reason=matched immediately)
//   3. Process exiting before matching (reason=exited, finished=true)
//   4. Invalid regex error handling
//   5. Interactive send + waitFor (baseline captured before SendInput)

#include "common.h"
#include "process_manager.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using namespace pc;

namespace {

int g_pass = 0;
int g_fail = 0;

void Check(bool cond, const std::string& label) {
    if (cond) {
        g_pass++;
        std::cout << "[PASS] " << label << "\n";
    } else {
        g_fail++;
        std::cerr << "[FAIL] " << label << "\n";
    }
}

std::wstring MakeTempDir(const wchar_t* prefix) {
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + prefix +
                       std::to_wstring(GetCurrentProcessId()) + L"_" +
                       std::to_wstring(GetNowTickMs());
    EnsureDirectoryWide(dir);
    return dir;
}

std::string WriteTempPs1(const std::wstring& dir, const std::wstring& name, const std::string& body) {
    std::wstring path = dir + L"\\" + name;
    std::ofstream f(std::filesystem::path(path), std::ios::binary);
    f << body;
    f.close();
    return WideToUtf8(path);
}

std::string GetLine1Based(const std::string& text, int lineNum) {
    if (lineNum <= 0) return "";
    int cur = 1;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        size_t end = (nl == std::string::npos) ? text.size() : nl;
        size_t len = end - pos;
        if (len > 0 && text[pos + len - 1] == '\r') --len;
        if (cur == lineNum) return text.substr(pos, len);
        if (nl == std::string::npos) break;
        pos = nl + 1;
        ++cur;
    }
    return "";
}

} // namespace

int main() {
    std::wstring dataDir = MakeTempDir(L"hancho_wait_for_smoke_");
    SetDataDirectoryOverride(dataDir);

    ProcessManager pm;
    std::string err;

    // -----------------------------------------------------------------------
    // 1. Script that prints "booting", sleeps 400ms, prints "server ready on port 8080",
    //    then stays alive.
    // -----------------------------------------------------------------------
    {
        std::string scriptPath = WriteTempPs1(dataDir, L"delayed_ready.ps1",
            "[Console]::Out.WriteLine('booting')\n"
            "[Console]::Out.Flush()\n"
            "Start-Sleep -Milliseconds 400\n"
            "[Console]::Out.WriteLine('server ready on port 8080')\n"
            "[Console]::Out.Flush()\n"
            "Start-Sleep -Seconds 30\n");

        StartProcessRequest req;
        req.commandLine = "powershell -NoProfile -ExecutionPolicy Bypass -File \"" + scriptPath + "\"";
        req.workingDir = WideToUtf8(dataDir);
        req.name = "delayed-ready";
        req.mode = ExecMode::Pipe;
        req.openStdin = true;

        int pid = pm.StartProcess(req, err);
        Check(pid > 0, "started delayed-ready process (id=" + std::to_string(pid) + ")");

        // Wait for "ready" in new output (using fromStart=false immediately after start;
        // the 400ms sleep ensures "ready" is written after WaitForOutput begins).
        WaitForOutputResult res;
        uint64_t t0 = GetNowTickMs();
        bool ok = pm.WaitForOutput(pid, "ready.*8080", 10000, false, res);
        uint64_t elapsed = GetNowTickMs() - t0;

        Check(ok, "WaitForOutput returned true");
        Check(res.reason == WaitForReason::Matched, "reason == matched");
        Check(res.matched, "matched == true");
        Check(!res.finished, "process is still running (finished == false)");
        Check(res.matchedLine == "server ready on port 8080",
              "matchedLine == 'server ready on port 8080' (got: '" + res.matchedLine + "')");
        Check(res.lineNumber == 2,
              "lineNumber == 2 (got: " + std::to_string(res.lineNumber) + ")");
        Check(elapsed < 8000,
              "returned promptly on match (" + std::to_string(elapsed) + "ms)");

        // -------------------------------------------------------------------
        // 2. Old output must NOT match unless fromStart=true
        // -------------------------------------------------------------------
        WaitForOutputResult resOld;
        bool okOld = pm.WaitForOutput(pid, "ready", 350, false, resOld);
        Check(okOld, "WaitForOutput (old output, fromStart=false) returned true");
        Check(resOld.reason == WaitForReason::Timeout, "old output ignored -> reason == timeout");
        Check(!resOld.matched, "old output ignored -> matched == false");
        Check(!resOld.finished, "still running after timeout");

        WaitForOutputResult resFromStart;
        bool okFromStart = pm.WaitForOutput(pid, "ready", 3000, true, resFromStart);
        Check(okFromStart, "WaitForOutput (fromStart=true) returned true");
        Check(resFromStart.reason == WaitForReason::Matched, "fromStart=true -> reason == matched");
        Check(resFromStart.matched, "fromStart=true -> matched == true");
        Check(resFromStart.lineNumber == 2,
              "fromStart=true -> lineNumber == 2 (got: " + std::to_string(resFromStart.lineNumber) + ")");
        Check(resFromStart.matchedLine == "server ready on port 8080",
              "fromStart=true -> matchedLine matches");

        // Invalid regex returns false with error message
        WaitForOutputResult resBadRe;
        bool okBadRe = pm.WaitForOutput(pid, "[unclosed", 1000, false, resBadRe);
        Check(!okBadRe && !resBadRe.error.empty(),
              "invalid regex returns false with error: " + resBadRe.error);

        pm.KillProcess(pid, err);
        pm.WaitForExit(pid, 3000);
    }

    // -----------------------------------------------------------------------
    // 3. Process exits before matching -> reason == exited
    // -----------------------------------------------------------------------
    {
        StartProcessRequest req;
        req.commandLine = "cmd /c echo hello-and-bye";
        req.workingDir = WideToUtf8(dataDir);
        req.name = "short-exit";
        req.mode = ExecMode::Pipe;
        req.openStdin = false;

        int pid = pm.StartProcess(req, err);
        Check(pid > 0, "started short-exit process");

        WaitForOutputResult res;
        bool ok = pm.WaitForOutput(pid, "this-never-appears", 5000, true, res);
        Check(ok, "WaitForOutput on exiting process returned true");
        Check(res.reason == WaitForReason::Exited, "reason == exited");
        Check(!res.matched, "matched == false");
        Check(res.finished, "finished == true");
    }

    // -----------------------------------------------------------------------
    // 4. Interactive send + waitFor (baseline captured before SendInput)
    // -----------------------------------------------------------------------
    {
        std::string replPath = WriteTempPs1(dataDir, L"mini_repl.ps1",
            "[Console]::Out.WriteLine('REPL_READY')\n"
            "[Console]::Out.Flush()\n"
            "while ($true) {\n"
            "    $line = [Console]::In.ReadLine()\n"
            "    if ($null -eq $line -or $line -eq 'quit') {\n"
            "        [Console]::Out.WriteLine('BYE')\n"
            "        [Console]::Out.Flush()\n"
            "        break\n"
            "    }\n"
            "    [Console]::Out.WriteLine('REPLY:' + $line)\n"
            "    [Console]::Out.Flush()\n"
            "}\n");

        StartProcessRequest req;
        req.commandLine = "powershell -NoProfile -ExecutionPolicy Bypass -File \"" + replPath + "\"";
        req.workingDir = WideToUtf8(dataDir);
        req.name = "mini-repl";
        req.mode = ExecMode::Pipe;
        req.openStdin = true;

        int pid = pm.StartProcess(req, err);
        Check(pid > 0, "started mini-repl process");

        WaitForOutputResult readyRes;
        bool okReady = pm.WaitForOutput(pid, "^REPL_READY$", 10000, true, readyRes);
        Check(okReady && readyRes.reason == WaitForReason::Matched && readyRes.lineNumber == 1,
              "mini-repl printed REPL_READY on line 1");

        // Send "ping" and wait for "REPLY:ping"
        size_t base1 = 0;
        Check(pm.GetCleanOutputLength(pid, base1), "captured baseline before SendInput #1");
        Check(pm.SendInput(pid, "ping", true, err), "SendInput('ping') succeeded");
        WaitForOutputResult r1;
        bool ok1 = pm.WaitForOutput(pid, "^REPLY:ping$", 5000, false, r1, base1);
        Check(ok1 && r1.reason == WaitForReason::Matched, "send+waitFor matched REPLY:ping");
        Check(r1.matchedLine == "REPLY:ping", "matchedLine == 'REPLY:ping'");
        std::string full1;
        pm.GetOutput(pid, true, 0, full1);
        Check(r1.lineNumber > 1 && GetLine1Based(full1, r1.lineNumber) == "REPLY:ping",
              "lineNumber (" + std::to_string(r1.lineNumber) + ") matches actual line in GetOutput");

        // Send "pong" and wait for "REPLY:pong" (must not match old REPLY:ping)
        size_t base2 = 0;
        Check(pm.GetCleanOutputLength(pid, base2), "captured baseline before SendInput #2");
        Check(pm.SendInput(pid, "pong", true, err), "SendInput('pong') succeeded");
        WaitForOutputResult r2;
        bool ok2 = pm.WaitForOutput(pid, "^REPLY:", 5000, false, r2, base2);
        Check(ok2 && r2.reason == WaitForReason::Matched, "send+waitFor matched new REPLY line");
        Check(r2.matchedLine == "REPLY:pong",
              "matchedLine == 'REPLY:pong' (not old ping; got: '" + r2.matchedLine + "')");
        std::string full2;
        pm.GetOutput(pid, true, 0, full2);
        Check(r2.lineNumber > r1.lineNumber && GetLine1Based(full2, r2.lineNumber) == "REPLY:pong",
              "lineNumber (" + std::to_string(r2.lineNumber) + ") > prev and matches actual line in GetOutput");

        // Send "quit" and wait for a pattern that never appears -> reason == Exited
        size_t base3 = 0;
        pm.GetCleanOutputLength(pid, base3);
        Check(pm.SendInput(pid, "quit", true, err), "SendInput('quit') succeeded");
        WaitForOutputResult r3;
        bool ok3 = pm.WaitForOutput(pid, "^NEVER$", 5000, false, r3, base3);
        Check(ok3 && r3.reason == WaitForReason::Exited && r3.finished,
              "after quit, WaitForOutput returns reason == exited");
    }

    // Cleanup temp dir best-effort
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(dataDir), ec);

    std::cout << "\nwait_for_smoke: " << g_pass << " passed, " << g_fail << " failed.\n";
    return g_fail == 0 ? 0 : 1;
}
