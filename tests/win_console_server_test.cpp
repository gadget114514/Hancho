// Comprehensive standalone test suite for WinConsoleServer.exe.
// Tests:
//   1. WCSP v1.3 protocol codec round-trips (KillSession, CreateSession)
//   2. Stale endpoint.json detection & auto-recovery on server startup
//   3. Single-instance mutex enforcement
//   4. Token authentication (empty / wrong / valid)
//   5. Control session: CreateSession -> ListSessions -> Attach -> Input/Output
//      -> Detach -> Reattach (replay) -> FeatureSizeSync -> KillSession
//   6. Job Object process-tree kill (verifies grandchild process termination)
//   7. Remote listen mode (--remote --token) + graceful shutdown endpoint cleanup

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "wcsp/endpoint.h"
#include "wcsp/frame_reader.h"
#include "wcsp/protocol.h"
#include "wcsp/remote_session.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_passes = 0;
int g_failures = 0;

void Check(bool ok, const std::string& msg) {
    if (ok) {
        ++g_passes;
        std::printf("PASS: %s\n", msg.c_str());
    } else {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", msg.c_str());
    }
    std::fflush(stdout);
}

std::wstring GetExeDir() {
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    std::wstring path(buf, n);
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : path.substr(0, slash);
}

std::wstring MakeTempDir(const std::wstring& suffix) {
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"hancho_wcs_test_" +
                       std::to_wstring(GetCurrentProcessId()) + L"_" + suffix;
    wcs::EnsureDirectoryExists(dir);
    return dir;
}

void RemoveDirectoryRecursive(const std::wstring& dir) {
    std::wstring pattern = dir + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            std::wstring full = dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                RemoveDirectoryRecursive(full);
            } else {
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

struct ServerProcess {
    HANDLE hProcess = nullptr;
    HANDLE hThread = nullptr;
    DWORD pid = 0;

    bool Start(const std::wstring& exePath, const std::wstring& args) {
        std::wstring cmd = L"\"" + exePath + L"\" " + args;
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        // CREATE_NEW_PROCESS_GROUP allows GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pid).
        BOOL ok = CreateProcessW(
            nullptr, cmd.data(), nullptr, nullptr, FALSE,
            CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW,
            nullptr, nullptr, &si, &pi);
        if (!ok) return false;
        hProcess = pi.hProcess;
        hThread = pi.hThread;
        pid = pi.dwProcessId;
        return true;
    }

    bool WaitExit(DWORD timeoutMs, DWORD* outCode = nullptr) {
        if (!hProcess) return true;
        DWORD r = WaitForSingleObject(hProcess, timeoutMs);
        if (r == WAIT_OBJECT_0) {
            if (outCode) GetExitCodeProcess(hProcess, outCode);
            return true;
        }
        return false;
    }

    void StopGracefulOrKill(const std::wstring& dataDir = {}) {
        if (!hProcess) return;
        if (!dataDir.empty()) {
            const std::wstring evName = wcs::BuildStopEventName(dataDir);
            HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, evName.c_str());
            if (ev) {
                SetEvent(ev);
                CloseHandle(ev);
            }
        }
        GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pid);
        if (WaitForSingleObject(hProcess, 4000) == WAIT_TIMEOUT) {
            TerminateProcess(hProcess, 1);
            WaitForSingleObject(hProcess, 2000);
        }
        CloseHandle(hProcess);
        hProcess = nullptr;
        if (hThread) {
            CloseHandle(hThread);
            hThread = nullptr;
        }
        pid = 0;
    }

    ~ServerProcess() {
        StopGracefulOrKill();
    }
};

bool WaitForLiveEndpoint(const std::wstring& endpointPath,
                         wcs::EndpointInfo& out,
                         uint32_t expectedPid,
                         int timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        std::string detail;
        if (wcs::CheckEndpointStatus(endpointPath, out, &detail, 250) == wcs::EndpointStatus::Live) {
            if (expectedPid == 0 || out.pid == expectedPid) return true;
        }
        Sleep(100);
    }
    return false;
}

void TestProtocolCodecs() {
    // KillSession
    {
        wcs::KillSessionRequest req;
        req.session_id = 42;
        auto bytes = wcs::EncodeKillSession(req);
        wcs::KillSessionRequest dec;
        std::string err;
        Check(wcs::DecodeKillSession(bytes.data(), bytes.size(), dec, &err) &&
                  dec.session_id == 42,
              "codec: KillSession round-trip");
    }

    // KillSessionAck
    {
        wcs::KillSessionResult res;
        res.session_id = 42;
        res.ok = true;
        res.message = "killed";
        auto bytes = wcs::EncodeKillSessionAck(res);
        wcs::KillSessionResult dec;
        std::string err;
        Check(wcs::DecodeKillSessionAck(bytes.data(), bytes.size(), dec, &err) &&
                  dec.session_id == 42 && dec.ok && dec.message == "killed",
              "codec: KillSessionAck round-trip");
    }

    // CreateSession
    {
        wcs::CreateSessionRequest req;
        req.cols = 100;
        req.rows = 30;
        req.shell = "cmd";
        req.name = "build-shell";
        req.cwd = "C:\\Temp";
        req.env = {"FOO=bar", "BAZ=qux"};
        auto bytes = wcs::EncodeCreateSession(req);
        wcs::CreateSessionRequest dec;
        std::string err;
        Check(wcs::DecodeCreateSession(bytes.data(), bytes.size(), dec, &err) &&
                  dec.cols == 100 && dec.rows == 30 && dec.shell == "cmd" &&
                  dec.name == "build-shell" && dec.cwd == "C:\\Temp" &&
                  dec.env.size() == 2 && dec.env[0] == "FOO=bar" && dec.env[1] == "BAZ=qux",
              "codec: CreateSession round-trip");
    }

    // CreateSessionAck
    {
        wcs::CreateSessionResult res;
        res.ok = true;
        res.session_id = 7;
        res.cols = 100;
        res.rows = 30;
        res.name = "build-shell";
        res.command = "cmd.exe";
        auto bytes = wcs::EncodeCreateSessionAck(res);
        wcs::CreateSessionResult dec;
        std::string err;
        Check(wcs::DecodeCreateSessionAck(bytes.data(), bytes.size(), dec, &err) &&
                  dec.ok && dec.session_id == 7 && dec.cols == 100 && dec.rows == 30 &&
                  dec.name == "build-shell" && dec.command == "cmd.exe",
              "codec: CreateSessionAck round-trip");
    }
}

} // namespace

int main() {
    TestProtocolCodecs();

    const std::wstring serverExe = GetExeDir() + L"\\WinConsoleServer.exe";
    Check(GetFileAttributesW(serverExe.c_str()) != INVALID_FILE_ATTRIBUTES,
          "WinConsoleServer.exe exists next to test binary");
    if (g_failures > 0) return 1;

    const std::wstring dataDir1 = MakeTempDir(L"local");
    const std::wstring epPath1 = wcs::GetDefaultEndpointPath(dataDir1);

    // -------------------------------------------------------------------------
    // 1. Stale endpoint.json detection & auto-recovery on startup
    // -------------------------------------------------------------------------
    {
        wcs::EndpointInfo stale;
        stale.pid = 999999; // non-existent PID
        stale.host = "127.0.0.1";
        stale.bind_host = "127.0.0.1";
        stale.port = 1;
        stale.remote = false;
        stale.token = "stale-token";
        std::string err;
        Check(wcs::WriteEndpointFile(epPath1, stale, &err), "wrote synthetic stale endpoint.json");

        wcs::EndpointInfo readBack;
        std::string detail;
        auto status = wcs::CheckEndpointStatus(epPath1, readBack, &detail, 200);
        Check(status == wcs::EndpointStatus::StalePidDead,
              "CheckEndpointStatus detects StalePidDead (" + detail + ")");
    }

    // Start local WinConsoleServer.exe (should clean up stale endpoint.json).
    ServerProcess srv1;
    Check(srv1.Start(serverExe, L"--data-dir \"" + dataDir1 + L"\""),
          "WinConsoleServer.exe launches standalone");

    wcs::EndpointInfo ep1;
    Check(WaitForLiveEndpoint(epPath1, ep1, srv1.pid, 8000),
          "WinConsoleServer recovers stale endpoint.json and publishes live endpoint");
    Check(ep1.pid == srv1.pid && ep1.port > 0 && !ep1.token.empty() && !ep1.remote,
          "endpoint.json has valid pid, port, token, remote=false");

    if (ep1.port == 0) {
        srv1.StopGracefulOrKill();
        RemoveDirectoryRecursive(dataDir1);
        return 1;
    }

    // -------------------------------------------------------------------------
    // 2. Single-instance enforcement
    // -------------------------------------------------------------------------
    {
        ServerProcess dup;
        Check(dup.Start(serverExe, L"--data-dir \"" + dataDir1 + L"\""),
              "spawned second WinConsoleServer.exe on same data-dir");
        DWORD exitCode = 0;
        Check(dup.WaitExit(5000, &exitCode) && exitCode != 0,
              "second instance exits non-zero due to single-instance mutex");

        wcs::EndpointInfo stillLive;
        Check(wcs::CheckEndpointStatus(epPath1, stillLive, nullptr, 300) == wcs::EndpointStatus::Live &&
                  stillLive.pid == srv1.pid,
              "first instance remains live after duplicate exit");
    }

    // -------------------------------------------------------------------------
    // 3. Token authentication enforcement
    // -------------------------------------------------------------------------
    {
        RemoteConfig badCfg;
        badCfg.host = ep1.host;
        badCfg.port = ep1.port;
        badCfg.token = "";
        RemoteSession noTok(badCfg);
        TerminalStartOptions opt;
        opt.shell = L"list";
        std::wstring err;
        Check(!noTok.Start(opt, &err), "empty token is rejected");

        badCfg.token = "wrong-token-value";
        RemoteSession wrongTok(badCfg);
        err.clear();
        Check(!wrongTok.Start(opt, &err), "wrong token is rejected");
    }

    // -------------------------------------------------------------------------
    // 4. Control session: CreateSession / ListSessions / Attach / Detach /
    //    Reattach (replay) / FeatureSizeSync / KillSession
    // -------------------------------------------------------------------------
    RemoteConfig cfg1;
    cfg1.host = ep1.host;
    cfg1.port = ep1.port;
    cfg1.token = ep1.token;

    RemoteSession control(cfg1);
    std::mutex ctrlMutex;
    std::condition_variable ctrlCv;
    bool listReady = false;
    std::vector<wcs::SessionInfo> lastList;
    bool createReady = false;
    wcs::CreateSessionResult lastCreate;
    bool killReady = false;
    wcs::KillSessionResult lastKill;

    control.onSessionList = [&](const std::vector<wcs::SessionInfo>& list) {
        std::lock_guard<std::mutex> lock(ctrlMutex);
        lastList = list;
        listReady = true;
        ctrlCv.notify_all();
    };
    control.onCreateSessionResult = [&](const wcs::CreateSessionResult& res) {
        std::lock_guard<std::mutex> lock(ctrlMutex);
        lastCreate = res;
        createReady = true;
        ctrlCv.notify_all();
    };
    control.onKillSessionResult = [&](const wcs::KillSessionResult& res) {
        std::lock_guard<std::mutex> lock(ctrlMutex);
        lastKill = res;
        killReady = true;
        ctrlCv.notify_all();
    };

    auto requestList = [&](std::vector<wcs::SessionInfo>& out) -> bool {
        {
            std::lock_guard<std::mutex> lock(ctrlMutex);
            listReady = false;
        }
        control.RequestSessionList();
        std::unique_lock<std::mutex> lock(ctrlMutex);
        if (!ctrlCv.wait_for(lock, std::chrono::seconds(5), [&] { return listReady; })) {
            return false;
        }
        out = lastList;
        return true;
    };

    auto requestCreate = [&](const wcs::CreateSessionRequest& req,
                             wcs::CreateSessionResult& out) -> bool {
        {
            std::lock_guard<std::mutex> lock(ctrlMutex);
            createReady = false;
        }
        control.RequestCreateSession(req);
        std::unique_lock<std::mutex> lock(ctrlMutex);
        if (!ctrlCv.wait_for(lock, std::chrono::seconds(8), [&] { return createReady; })) {
            return false;
        }
        out = lastCreate;
        return true;
    };

    auto requestKill = [&](uint32_t sid, wcs::KillSessionResult& out) -> bool {
        {
            std::lock_guard<std::mutex> lock(ctrlMutex);
            killReady = false;
        }
        control.RequestKillSession(sid);
        std::unique_lock<std::mutex> lock(ctrlMutex);
        if (!ctrlCv.wait_for(lock, std::chrono::seconds(8), [&] { return killReady; })) {
            return false;
        }
        out = lastKill;
        return true;
    };

    {
        TerminalStartOptions ctrlOpt;
        ctrlOpt.shell = L"list";
        std::wstring err;
        Check(control.Start(ctrlOpt, &err), "control session connects with valid token");
        Check((control.NegotiatedFeatures() & wcs::FeatureSessionControl) != 0,
              "control session negotiates FeatureSessionControl");
    }

    uint32_t createdId = 0;
    {
        wcs::CreateSessionRequest req;
        req.shell = "cmd";
        req.name = "test-cmd";
        req.cols = 90;
        req.rows = 28;
        wcs::CreateSessionResult res;
        Check(requestCreate(req, res) && res.ok && res.session_id > 0,
              "CreateSession creates a cmd session and returns its ID");
        createdId = res.session_id;

        std::vector<wcs::SessionInfo> list;
        Check(requestList(list), "ListSessions succeeds");
        bool foundRunning = false;
        for (const auto& s : list) {
            if (s.id == createdId && s.state == 0 && s.name == "test-cmd") {
                foundRunning = true;
            }
        }
        Check(foundRunning, "ListSessions includes created running session");
    }

    if (createdId > 0) {
        // Attach client 1, send command, verify output.
        std::mutex out1Mutex;
        std::string out1;
        RemoteSession client1(cfg1);
        client1.SetOutputSink([&](const char* data, size_t len) {
            std::lock_guard<std::mutex> lock(out1Mutex);
            out1.append(data, len);
        });

        auto waitFor = [](std::mutex& m, const std::string& buf,
                          const std::string& needle, int timeoutMs) -> bool {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(timeoutMs);
            while (std::chrono::steady_clock::now() < deadline) {
                {
                    std::lock_guard<std::mutex> lock(m);
                    if (buf.find(needle) != std::string::npos) return true;
                }
                Sleep(50);
            }
            return false;
        };

        TerminalStartOptions attOpt;
        attOpt.shell = L"attach:" + std::to_wstring(createdId);
        attOpt.cols = 90;
        attOpt.rows = 28;
        std::wstring err;
        Check(client1.Start(attOpt, &err) && client1.JobId() == createdId,
              "client1 attaches to created session");

        const std::string cmd1 = "echo WCS_REPLAY_TOKEN_9876\r";
        client1.Write(cmd1.data(), cmd1.size());
        Check(waitFor(out1Mutex, out1, "WCS_REPLAY_TOKEN_9876", 10000),
              "client1 receives live ConPTY output");

        // Detach client 1 (Close without TerminateSession).
        client1.Close();
        Sleep(400);

        std::vector<wcs::SessionInfo> listAfterDetach;
        Check(requestList(listAfterDetach), "ListSessions after detach");
        bool stillRunning = false;
        for (const auto& s : listAfterDetach) {
            if (s.id == createdId && s.state == 0) stillRunning = true;
        }
        Check(stillRunning, "session remains running after client detach");

        // Reattach client 2 -> verify replay + live I/O.
        std::mutex out2Mutex;
        std::string out2;
        RemoteSession client2(cfg1);
        client2.SetOutputSink([&](const char* data, size_t len) {
            std::lock_guard<std::mutex> lock(out2Mutex);
            out2.append(data, len);
        });
        std::mutex resizeMutex;
        std::condition_variable resizeCv;
        std::vector<wcs::ResizedInfo> resizeEvents;
        client2.SetResizedHandler([&](const wcs::ResizedInfo& info) {
            std::lock_guard<std::mutex> lock(resizeMutex);
            resizeEvents.push_back(info);
            resizeCv.notify_all();
        });

        Check(client2.Start(attOpt, &err), "client2 reattaches to retained session");
        Check(waitFor(out2Mutex, out2, "WCS_REPLAY_TOKEN_9876", 10000),
              "reattached client2 receives buffered replay");

        const std::string cmd2 = "echo WCS_LIVE_AFTER_REATTACH\r";
        client2.Write(cmd2.data(), cmd2.size());
        Check(waitFor(out2Mutex, out2, "WCS_LIVE_AFTER_REATTACH", 10000),
              "reattached client2 receives live output");

        // After a resize ConPTY sends CPR queries and stalls ~500 ms on each until
        // someone answers. client2 never answers, so the server must. PowerShell
        // triggers one per line (cmd's echo does not): unanswered, 40 lines take 20 s.
        client2.Resize(100, 30);
        Sleep(300);
        const std::string cmdLoop =
            "powershell -NoProfile -Command \"1..40 | % { 'WCS_FAST_' + $_ + '_' }\"\r";
        client2.Write(cmdLoop.data(), cmdLoop.size());
        Check(waitFor(out2Mutex, out2, "WCS_FAST_40_", 10000),
              "output after a resize is not stalled by unanswered CPR queries");

        // A client that announces FeatureAnswersQueries replies itself, so the server
        // must not: the query reaches the client and the shell stays blocked on it.
        {
            RemoteConfig cfgAns = cfg1;
            cfgAns.features |= wcs::FeatureAnswersQueries;
            std::mutex outAMutex;
            std::string outA;
            RemoteSession answering(cfgAns);
            answering.SetOutputSink([&](const char* data, size_t len) {
                std::lock_guard<std::mutex> lock(outAMutex);
                outA.append(data, len);
            });
            TerminalStartOptions ansOpt;
            ansOpt.shell = L"cmd";
            ansOpt.cols = 90;
            ansOpt.rows = 28;
            Check(answering.Start(ansOpt, &err) &&
                      (answering.NegotiatedFeatures() & wcs::FeatureAnswersQueries) != 0,
                  "FeatureAnswersQueries is negotiated");
            Check(waitFor(outAMutex, outA, "\x1b[c", 5000), "answering client receives DA1 query");
            Check(!waitFor(outAMutex, outA, ">", 1000),
                  "server leaves queries to the answering client");
            const std::string da1 = "\x1b[?1;2c";
            answering.WriteFront(da1.data(), da1.size());
            Check(waitFor(outAMutex, outA, ">", 1500), "client's own DA1 reply unblocks the shell");
            answering.TerminateSession();
        }

        // FeatureSizeSync: client3 resizes -> client2 receives Peer RESIZED.
        RemoteSession client3(cfg1);
        Check(client3.Start(attOpt, &err), "client3 attaches to same session");
        Sleep(200);
        client3.Resize(112, 34);
        bool gotPeerResize = false;
        {
            std::unique_lock<std::mutex> lock(resizeMutex);
            gotPeerResize = resizeCv.wait_for(lock, std::chrono::seconds(4), [&] {
                for (const auto& e : resizeEvents) {
                    if (e.reason == wcs::ResizeReason::Peer && e.cols == 112 && e.rows == 34)
                        return true;
                }
                return false;
            });
        }
        Check(gotPeerResize, "FeatureSizeSync delivers RESIZED(Peer) to attached peer");
        client3.Close();
        client2.Close();

        // KillSession via control session.
        wcs::KillSessionResult killRes;
        Check(requestKill(createdId, killRes) && killRes.ok,
              "KillSession succeeds via control session");
        Sleep(300);
        std::vector<wcs::SessionInfo> listAfterKill;
        Check(requestList(listAfterKill), "ListSessions after KillSession");
        bool markedKilled = false;
        for (const auto& s : listAfterKill) {
            if (s.id == createdId && s.state == 5) markedKilled = true;
        }
        Check(markedKilled, "killed session state transitions to Killed (5)");
    }

    // -------------------------------------------------------------------------
    // 5. Job Object process-tree kill verification
    // -------------------------------------------------------------------------
    {
        wcs::CreateSessionRequest req;
        req.shell = "exec:cmd.exe /c powershell.exe -NoProfile -Command \"Write-Output ('GRANDCHILD_PID=' + $PID); Start-Sleep -Seconds 60\"";
        req.name = "tree-kill-test";
        req.cols = 100;
        req.rows = 24;
        wcs::CreateSessionResult res;
        Check(requestCreate(req, res) && res.ok && res.session_id > 0,
              "tree-kill: created session with grandchild powershell");

        if (res.ok && res.session_id > 0) {
            std::mutex outMutex;
            std::string out;
            RemoteSession att(cfg1);
            att.SetOutputSink([&](const char* data, size_t len) {
                std::lock_guard<std::mutex> lock(outMutex);
                out.append(data, len);
            });
            TerminalStartOptions opt;
            opt.shell = L"attach:" + std::to_wstring(res.session_id);
            opt.cols = 100;
            opt.rows = 24;
            std::wstring err;
            Check(att.Start(opt, &err), "tree-kill: attached to session");

            uint32_t grandchildPid = 0;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
            while (std::chrono::steady_clock::now() < deadline && grandchildPid == 0) {
                {
                    std::lock_guard<std::mutex> lock(outMutex);
                    size_t pos = out.find("GRANDCHILD_PID=");
                    if (pos != std::string::npos) {
                        size_t start = pos + std::strlen("GRANDCHILD_PID=");
                        std::string digits;
                        while (start < out.size() && out[start] >= '0' && out[start] <= '9') {
                            digits.push_back(out[start++]);
                        }
                        if (!digits.empty() && start < out.size()) {
                            grandchildPid = static_cast<uint32_t>(std::strtoul(digits.c_str(), nullptr, 10));
                        }
                    }
                }
                if (grandchildPid == 0) Sleep(100);
            }

            Check(grandchildPid > 0, "tree-kill: observed grandchild PID=" + std::to_string(grandchildPid));
            if (grandchildPid > 0) {
                Check(wcs::IsProcessAlive(grandchildPid), "tree-kill: grandchild process is alive before kill");

                wcs::KillSessionResult killRes;
                Check(requestKill(res.session_id, killRes) && killRes.ok,
                      "tree-kill: KillSession returned ok");

                bool dead = false;
                for (int i = 0; i < 40; ++i) {
                    if (!wcs::IsProcessAlive(grandchildPid)) {
                        dead = true;
                        break;
                    }
                    Sleep(100);
                }
                Check(dead, "tree-kill: Job Object terminated grandchild process");
            }
            att.Close();
        }
    }

    // -------------------------------------------------------------------------
    // 4b. Pipelined Hello (Open) + ListSessions in one packet (NET-01)
    // -------------------------------------------------------------------------
    {
        WSADATA wsaData{};
        WSAStartup(MAKEWORD(2, 2), &wsaData);
        SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        bool gotSessionList = false;
        if (sock != INVALID_SOCKET) {
            DWORD rcvTimeout = 3000;
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO,
                       reinterpret_cast<const char*>(&rcvTimeout), sizeof(rcvTimeout));

            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(ep1.port);
            inet_pton(AF_INET, ep1.host.c_str(), &addr.sin_addr);

            if (connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
                wcs::Hello hello;
                hello.major = wcs::kProtocolMajor;
                hello.minor = wcs::kProtocolMinor;
                hello.features = wcs::kDefaultFeatures;
                hello.cols = 80;
                hello.rows = 24;
                hello.token = ep1.token;
                hello.shell = "list";

                wcs::Frame helloFrame;
                helloFrame.type = wcs::FrameType::Hello;
                helloFrame.payload = wcs::EncodeHello(hello);

                wcs::Frame listFrame;
                listFrame.type = wcs::FrameType::ListSessions;

                std::vector<uint8_t> packet = wcs::EncodeFrame(helloFrame);
                std::vector<uint8_t> listBytes = wcs::EncodeFrame(listFrame);
                packet.insert(packet.end(), listBytes.begin(), listBytes.end());

                const int sent = send(sock, reinterpret_cast<const char*>(packet.data()),
                                      static_cast<int>(packet.size()), 0);
                if (sent == static_cast<int>(packet.size())) {
                    wcs::FrameReader reader;
                    bool gotAck = false;
                    char buf[8192];
                    for (int iter = 0; iter < 16 && !gotSessionList; ++iter) {
                        for (;;) {
                            wcs::Frame resp;
                            std::string parseErr;
                            wcs::ReadResult rr = reader.Next(resp, &parseErr);
                            if (rr == wcs::ReadResult::NeedMore) break;
                            if (rr == wcs::ReadResult::Error) {
                                iter = 16;
                                break;
                            }
                            if (resp.type == wcs::FrameType::HelloAck) {
                                gotAck = true;
                            } else if (resp.type == wcs::FrameType::SessionList && gotAck) {
                                gotSessionList = true;
                                break;
                            }
                        }
                        if (gotSessionList) break;
                        int n = recv(sock, buf, static_cast<int>(sizeof(buf)), 0);
                        if (n <= 0) break;
                        reader.Append(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(n));
                    }
                }

                wcs::Frame closeFrame;
                closeFrame.type = wcs::FrameType::Close;
                std::vector<uint8_t> closeBytes = wcs::EncodeFrame(closeFrame);
                send(sock, reinterpret_cast<const char*>(closeBytes.data()),
                     static_cast<int>(closeBytes.size()), 0);
            }
            closesocket(sock);
        }
        WSACleanup();
        Check(gotSessionList, "NET-01: pipelined Hello + ListSessions in one packet returns SessionList");
    }

    control.Close();
    srv1.StopGracefulOrKill(dataDir1);
    Sleep(200);
    Check(GetFileAttributesW(epPath1.c_str()) == INVALID_FILE_ATTRIBUTES,
          "graceful shutdown removes endpoint.json");

    // -------------------------------------------------------------------------
    // 6. Remote listen mode + explicit token
    // -------------------------------------------------------------------------
    const std::wstring dataDir2 = MakeTempDir(L"remote");
    const std::wstring epPath2 = wcs::GetDefaultEndpointPath(dataDir2);
    {
        const std::string remoteToken = "remote-test-token-0123456789abcdef";
        ServerProcess srv2;
        Check(srv2.Start(serverExe,
                         L"--data-dir \"" + dataDir2 +
                             L"\" --remote --host 127.0.0.1 --port 0 --token " +
                             std::wstring(remoteToken.begin(), remoteToken.end())),
              "WinConsoleServer launches in --remote mode with explicit token");

        wcs::EndpointInfo ep2;
        Check(WaitForLiveEndpoint(epPath2, ep2, srv2.pid, 8000),
              "remote server publishes live endpoint.json");
        Check(ep2.remote && ep2.token == remoteToken && ep2.port > 0,
              "remote endpoint.json records remote=true and configured token");

        // Wrong token rejected.
        RemoteConfig badRemote;
        badRemote.host = "127.0.0.1";
        badRemote.port = ep2.port;
        badRemote.token = "bad-remote-token";
        RemoteSession badSess(badRemote);
        TerminalStartOptions opt;
        opt.shell = L"list";
        std::wstring err;
        Check(!badSess.Start(opt, &err), "remote listener rejects invalid token");

        // Valid token accepted and can create/list/kill.
        RemoteConfig goodRemote;
        goodRemote.host = "127.0.0.1";
        goodRemote.port = ep2.port;
        goodRemote.token = remoteToken;
        RemoteSession remoteCtrl(goodRemote);
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        wcs::CreateSessionResult cres;
        remoteCtrl.onCreateSessionResult = [&](const wcs::CreateSessionResult& r) {
            std::lock_guard<std::mutex> lock(m);
            cres = r;
            done = true;
            cv.notify_all();
        };
        Check(remoteCtrl.Start(opt, &err), "remote listener accepts valid token");

        wcs::CreateSessionRequest creq;
        creq.shell = "cmd";
        creq.name = "remote-cmd";
        remoteCtrl.RequestCreateSession(creq);
        {
            std::unique_lock<std::mutex> lock(m);
            done = cv.wait_for(lock, std::chrono::seconds(8), [&] { return done; });
        }
        Check(done && cres.ok && cres.session_id > 0,
              "remote listener creates session via WCSP CreateSession");

        if (done && cres.ok) {
            bool kdone = false;
            wcs::KillSessionResult kres;
            remoteCtrl.onKillSessionResult = [&](const wcs::KillSessionResult& r) {
                std::lock_guard<std::mutex> lock(m);
                kres = r;
                kdone = true;
                cv.notify_all();
            };
            remoteCtrl.RequestKillSession(cres.session_id);
            {
                std::unique_lock<std::mutex> lock(m);
                kdone = cv.wait_for(lock, std::chrono::seconds(8), [&] { return kdone; });
            }
            Check(kdone && kres.ok, "remote listener kills session via WCSP KillSession");
        }

        remoteCtrl.Close();
        srv2.StopGracefulOrKill(dataDir2);
    }

    // -------------------------------------------------------------------------
    // 7. PF-13: PtySessionManager chunked history buffer preserves trailing history
    //    and completes rapidly when output exceeds history_bytes cap.
    // -------------------------------------------------------------------------
    const std::wstring dataDir3 = MakeTempDir(L"history_cap");
    const std::wstring epPath3 = wcs::GetDefaultEndpointPath(dataDir3);
    {
        // Configure 64 KiB history_bytes cap in config.json.
        {
            const std::wstring cfgPath = dataDir3 + L"\\config.json";
            HANDLE hf = CreateFileW(cfgPath.c_str(), GENERIC_WRITE, 0, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf != INVALID_HANDLE_VALUE) {
                const char* body = "{\"history_bytes\":65536}\n";
                DWORD written = 0;
                WriteFile(hf, body, static_cast<DWORD>(std::strlen(body)), &written, nullptr);
                CloseHandle(hf);
            }
        }

        ServerProcess srv3;
        Check(srv3.Start(serverExe,
                         L"--data-dir \"" + dataDir3 + L"\" --headless --no-single-instance"),
              "PF-13: WinConsoleServer launches with 64 KiB history_bytes");

        wcs::EndpointInfo ep3;
        Check(WaitForLiveEndpoint(epPath3, ep3, srv3.pid, 8000),
              "PF-13: server publishes endpoint.json for history_cap test");

        RemoteConfig cfg3;
        cfg3.host = "127.0.0.1";
        cfg3.port = ep3.port;
        cfg3.token = ep3.token;

        std::mutex m3;
        std::condition_variable cv3;
        bool createDone = false;
        wcs::CreateSessionResult cres3;
        RemoteSession ctrl3(cfg3);
        ctrl3.onCreateSessionResult = [&](const wcs::CreateSessionResult& r) {
            std::lock_guard<std::mutex> lock(m3);
            cres3 = r;
            createDone = true;
            cv3.notify_all();
        };

        TerminalStartOptions opt3;
        opt3.shell = L"list";
        std::wstring err3;
        Check(ctrl3.Start(opt3, &err3), "PF-13: control session connects");

        wcs::CreateSessionRequest creq3;
        creq3.shell = "cmd";
        creq3.name = "hist-cap";
        ctrl3.RequestCreateSession(creq3);
        {
            std::unique_lock<std::mutex> lock(m3);
            createDone = cv3.wait_for(lock, std::chrono::seconds(8), [&] { return createDone; });
        }
        Check(createDone && cres3.ok && cres3.session_id > 0,
              "PF-13: CreateSession succeeds for history_cap test");

        if (createDone && cres3.ok) {
            std::mutex outAMutex;
            std::string outA;
            RemoteSession clientA(cfg3);
            clientA.SetOutputSink([&](const char* data, size_t len) {
                std::lock_guard<std::mutex> lock(outAMutex);
                outA.append(data, len);
            });
            TerminalStartOptions attA;
            attA.shell = L"attach:" + std::to_wstring(cres3.session_id);
            Check(clientA.Start(attA, &err3), "PF-13: clientA attaches");

            const auto tStart = std::chrono::steady_clock::now();
            // Markers are split so the echoed command line cannot match them.
            const std::string cmd =
                "powershell -NoProfile -Command \"Write-Output ('HEAD_CAP_' + 'MARKER_0'); "
                "1..4000 | ForEach-Object { Write-Output ('LINE_' + $_ + '_' + ('X' * 50)) }; "
                "Write-Output ('TAIL_CAP_' + 'MARKER_END')\"\r\n";
            clientA.Write(cmd.data(), cmd.size());

            bool sawTail = false;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
            while (std::chrono::steady_clock::now() < deadline) {
                {
                    std::lock_guard<std::mutex> lock(outAMutex);
                    if (outA.find("TAIL_CAP_MARKER_END") != std::string::npos) {
                        sawTail = true;
                        break;
                    }
                }
                Sleep(50);
            }
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - tStart)
                                       .count();
            Check(sawTail && elapsedMs < 15000,
                  "PF-13: >250 KiB output exceeding 64 KiB cap completed rapidly");
            clientA.Close();

            // Reattach clientB and verify bounded trailing replay.
            std::mutex outBMutex;
            std::string outB;
            RemoteSession clientB(cfg3);
            clientB.SetOutputSink([&](const char* data, size_t len) {
                std::lock_guard<std::mutex> lock(outBMutex);
                outB.append(data, len);
            });
            TerminalStartOptions attB;
            attB.shell = L"attach:" + std::to_wstring(cres3.session_id);
            Check(clientB.Start(attB, &err3), "PF-13: clientB reattaches for replay");

            bool replayTail = false;
            const auto bDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            while (std::chrono::steady_clock::now() < bDeadline) {
                {
                    std::lock_guard<std::mutex> lock(outBMutex);
                    if (outB.find("TAIL_CAP_MARKER_END") != std::string::npos) {
                        replayTail = true;
                        break;
                    }
                }
                Sleep(50);
            }
            Sleep(150);
            std::string replaySnapshot;
            {
                std::lock_guard<std::mutex> lock(outBMutex);
                replaySnapshot = outB;
            }
            Check(replayTail, "PF-13: reattach replay preserves exact trailing TAIL_CAP_MARKER_END");
            Check(replaySnapshot.find("HEAD_CAP_MARKER_0") == std::string::npos,
                  "PF-13: reattach replay evicted earliest HEAD_CAP_MARKER_0 beyond 64 KiB cap");
            Check(replaySnapshot.size() <= 65536 + 4096,
                  "PF-13: reattach replay size is bounded by 64 KiB history cap");
            clientB.Close();
        }

        ctrl3.Close();
        srv3.StopGracefulOrKill(dataDir3);
    }

    RemoveDirectoryRecursive(dataDir1);
    RemoveDirectoryRecursive(dataDir2);
    RemoveDirectoryRecursive(dataDir3);

    std::printf("\nWinConsoleServer tests: %d passed, %d failed\n", g_passes, g_failures);
    return g_failures == 0 ? 0 : 1;
}
