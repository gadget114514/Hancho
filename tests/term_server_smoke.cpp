// Functional test for WinConsoleServer (WCSP) without Core IPC.
//
// Usage:
//   term_server_smoke [--wcsp-dir <dir>] [--id <session-id>]
//
// Reads endpoint.json from <wcsp-dir> (or %LOCALAPPDATA%\Hancho\wcsp),
// attaches to or creates a WCSP session, checks replay, multi-session I/O,
// SESSION_LIST, detach/reattach, CLOSE, and FeatureSizeSync.

#include "common.h"
#include "wcsp/endpoint.h"
#include "wcsp/remote_session.h"

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace pc;

namespace {

int g_failures = 0;
int g_passes = 0;

void Check(bool ok, const std::string& msg) {
    if (ok) {
        ++g_passes;
        std::printf("PASS: %s\n", msg.c_str());
    } else {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", msg.c_str());
    }
}

bool QueryWcsSessions(const RemoteConfig& cfg,
                      std::vector<wcs::SessionInfo>& outSessions) {
    std::mutex listMutex;
    std::condition_variable listCv;
    bool listDone = false;
    bool ok = false;

    RemoteSession control(cfg);
    control.onSessionList = [&](const std::vector<wcs::SessionInfo>& list) {
        std::lock_guard<std::mutex> lock(listMutex);
        outSessions = list;
        ok = true;
        listDone = true;
        listCv.notify_all();
    };
    control.onError = [&](const wcs::ErrorInfo&) {
        std::lock_guard<std::mutex> lock(listMutex);
        listDone = true;
        listCv.notify_all();
    };

    TerminalStartOptions controlOpt;
    controlOpt.shell = L"list";
    controlOpt.cols = 80;
    controlOpt.rows = 25;
    std::wstring err;
    if (!control.Start(controlOpt, &err)) return false;
    control.RequestSessionList();
    {
        std::unique_lock<std::mutex> lock(listMutex);
        listCv.wait_for(lock, std::chrono::seconds(3), [&] { return listDone; });
    }
    control.Close();
    return ok;
}

bool FindRunningSession(const RemoteConfig& cfg, uint32_t sessionId) {
    std::vector<wcs::SessionInfo> sessions;
    if (!QueryWcsSessions(cfg, sessions)) return false;
    for (const auto& s : sessions) {
        if (s.id == sessionId && s.state == 0) return true;
    }
    return false;
}

uint32_t CreateWcsSession(const RemoteConfig& cfg, const std::string& shell,
                          const std::string& name) {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    uint32_t createdId = 0;

    RemoteSession control(cfg);
    control.onCreateSessionResult = [&](const wcs::CreateSessionResult& res) {
        std::lock_guard<std::mutex> lock(mu);
        if (res.ok) createdId = res.session_id;
        done = true;
        cv.notify_all();
    };
    control.onError = [&](const wcs::ErrorInfo&) {
        std::lock_guard<std::mutex> lock(mu);
        done = true;
        cv.notify_all();
    };

    TerminalStartOptions controlOpt;
    controlOpt.shell = L"list";
    controlOpt.cols = 80;
    controlOpt.rows = 25;
    std::wstring err;
    if (!control.Start(controlOpt, &err)) return 0;

    wcs::CreateSessionRequest req;
    req.cols = 80;
    req.rows = 25;
    req.shell = shell;
    req.name = name;
    control.RequestCreateSession(req);
    {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait_for(lock, std::chrono::seconds(5), [&] { return done; });
    }
    control.Close();
    return createdId;
}

} // namespace

int main(int argc, char** argv) {
    std::wstring wcspDir;
    uint32_t forcedId = 0;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "--wcsp-dir" || arg == "--data-dir") && i + 1 < argc) {
            wcspDir = Utf8ToWide(argv[++i]);
        } else if (arg == "--id" && i + 1 < argc) {
            forcedId = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        }
    }

    const std::wstring endpointPath = wcs::GetDefaultEndpointPath(wcspDir);
    wcs::EndpointInfo endpoint;
    std::string detail;
    const wcs::EndpointStatus status =
        wcs::CheckEndpointStatus(endpointPath, endpoint, &detail);
    Check(status == wcs::EndpointStatus::Live,
          "WinConsoleServer endpoint.json is live (" + detail + ")");
    if (status != wcs::EndpointStatus::Live) {
        std::fprintf(stderr, "endpoint check failed: %s\n", detail.c_str());
        return 1;
    }

    const std::string host = endpoint.host.empty() ? "127.0.0.1" : endpoint.host;
    const uint16_t port = endpoint.port;
    const std::string token = endpoint.token;
    Check(port > 0, "endpoint port is valid");
    Check(!token.empty(), "endpoint has a token");

    RemoteConfig cfg;
    cfg.host = host;
    cfg.port = port;
    cfg.token = token;

    bool createdInitialSession = false;
    uint32_t sessionId = forcedId;
    if (sessionId == 0) {
        sessionId = CreateWcsSession(cfg, "cmd", "smoke-t1");
        createdInitialSession = (sessionId > 0);
    }
    Check(sessionId > 0, "obtained a running WCSP session");
    if (sessionId == 0) return 1;

    std::mutex outputMutex;
    std::string output;
    RemoteSession session(cfg);
    session.SetOutputSink([&](const char* data, size_t len) {
        std::lock_guard<std::mutex> lock(outputMutex);
        output.append(data, len);
    });

    TerminalStartOptions opt;
    opt.shell = L"attach:" + std::to_wstring(sessionId);
    opt.cols = 80;
    opt.rows = 25;

    std::wstring error;
    Check(session.Start(opt, &error),
          "RemoteSession attaches to attach:" + std::to_string(sessionId));
    Check(session.JobId() == sessionId,
          "HELLO_ACK reports the attached session id");

    auto waitFor = [&](const std::string& needle, int timeoutMs) {
        const DWORD deadline = GetTickCount() + static_cast<DWORD>(timeoutMs);
        while (GetTickCount() < deadline) {
            {
                std::lock_guard<std::mutex> lock(outputMutex);
                if (output.find(needle) != std::string::npos) return true;
            }
            Sleep(50);
        }
        return false;
    };

    if (createdInitialSession) {
        const std::string helloCmd = "echo hello-wcsp\r";
        session.Write(helloCmd.data(), helloCmd.size());
    }
    const bool gotHello = waitFor("hello-wcsp", 10000);
    {
        std::lock_guard<std::mutex> lock(outputMutex);
        std::printf("first replay bytes=%zu\n", output.size());
    }
    Check(gotHello, "replay contains hello-wcsp");

    {
        std::vector<wcs::SessionInfo> sessions;
        Check(QueryWcsSessions(cfg, sessions), "SESSION_LIST answers");
        bool listed = false;
        for (const auto& s : sessions) {
            if (s.id == sessionId) listed = true;
        }
        Check(listed, "SESSION_LIST contains the active session");
    }

    // Multi-session: a second client attaches to the same session and both receive
    // the live output.
    std::mutex output2Mutex;
    std::string output2;
    RemoteSession session2(cfg);
    session2.SetOutputSink([&](const char* data, size_t len) {
        std::lock_guard<std::mutex> lock(output2Mutex);
        output2.append(data, len);
    });
    Check(session2.Start(opt, &error), "a second client attaches to the same session");

    auto waitFor2 = [&](const std::string& needle, int timeoutMs) {
        const DWORD deadline = GetTickCount() + static_cast<DWORD>(timeoutMs);
        while (GetTickCount() < deadline) {
            {
                std::lock_guard<std::mutex> lock(output2Mutex);
                if (output2.find(needle) != std::string::npos) return true;
            }
            Sleep(50);
        }
        return false;
    };

    Check(waitFor2("hello-wcsp", 10000), "second session replay contains hello-wcsp");

    const std::string command2 = "echo second-session\r";
    session2.Write(command2.data(), command2.size());
    Check(waitFor("second-session", 10000), "first session sees input from the second");
    Check(waitFor2("second-session", 10000), "second session sees its own echo");

    session2.Close();
    Sleep(300);

    const std::string command = "echo second\r";
    session.Write(command.data(), command.size());
    Check(waitFor("second", 10000), "first session keeps working after the second closes");

    session.Close();

    Sleep(700);
    Check(FindRunningSession(cfg, sessionId),
          "disconnecting an attach session does not kill the session");

    // A server-spawned shell survives a disconnect, is listed, can be
    // reattached, and CLOSE terminates it.
    RemoteSession spawned(cfg);
    TerminalStartOptions spawnOpt;
    spawnOpt.shell = L"cmd";
    spawnOpt.cols = 80;
    spawnOpt.rows = 25;
    Check(spawned.Start(spawnOpt, &error), "spawned cmd session starts");
    const uint32_t spawnedId = spawned.JobId();
    Check(spawnedId > 0, "HELLO_ACK reports the spawned session id");
    spawned.Close();
    Sleep(700);
    Check(FindRunningSession(cfg, spawnedId),
          "spawned session is retained after disconnect");

    RemoteSession reattached(cfg);
    TerminalStartOptions reattachOpt;
    reattachOpt.shell = L"attach:" + std::to_wstring(spawnedId);
    reattachOpt.cols = 80;
    reattachOpt.rows = 25;
    Check(reattached.Start(reattachOpt, &error),
          "retained spawned session can be reattached");
    Check(reattached.JobId() == spawnedId,
          "HELLO_ACK reports the reattached session id");
    reattached.TerminateSession();
    Sleep(700);
    Check(!FindRunningSession(cfg, spawnedId),
          "CLOSE terminates a retained spawned session");

    // WCSP 1.2 FeatureSizeSync
    {
        struct ResizeSink {
            std::mutex mutex;
            std::condition_variable cv;
            std::vector<wcs::ResizedInfo> events;

            void Add(const wcs::ResizedInfo& info) {
                std::lock_guard<std::mutex> lock(mutex);
                events.push_back(info);
                cv.notify_all();
            }
            bool WaitFor(wcs::ResizeReason reason, uint16_t cols, uint16_t rows,
                         int timeoutMs) {
                std::unique_lock<std::mutex> lock(mutex);
                return cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] {
                    for (const auto& e : events) {
                        if (e.reason == reason && e.cols == cols && e.rows == rows)
                            return true;
                    }
                    return false;
                });
            }
            bool HasReason(wcs::ResizeReason reason) {
                std::lock_guard<std::mutex> lock(mutex);
                for (const auto& e : events) {
                    if (e.reason == reason) return true;
                }
                return false;
            }
        };

        ResizeSink sinkA;
        ResizeSink sinkB;
        ResizeSink sinkLegacy;

        RemoteConfig syncCfg = cfg;
        syncCfg.features = wcs::kDefaultFeatures;
        RemoteSession syncA(syncCfg);
        RemoteSession syncB(syncCfg);
        syncA.SetResizedHandler([&](const wcs::ResizedInfo& info) { sinkA.Add(info); });
        syncB.SetResizedHandler([&](const wcs::ResizedInfo& info) { sinkB.Add(info); });

        RemoteConfig legacyCfg = cfg;
        legacyCfg.features = wcs::kDefaultFeatures & ~wcs::FeatureSizeSync;
        RemoteSession legacy(legacyCfg);
        legacy.SetResizedHandler([&](const wcs::ResizedInfo& info) { sinkLegacy.Add(info); });

        TerminalStartOptions sizeOpt;
        sizeOpt.shell = L"attach:" + std::to_wstring(sessionId);
        sizeOpt.cols = 80;
        sizeOpt.rows = 25;

        Check(syncA.Start(sizeOpt, &error), "SizeSync client A attaches");
        Check(syncB.Start(sizeOpt, &error), "SizeSync client B attaches");
        Check(legacy.Start(sizeOpt, &error), "legacy client attaches without SizeSync");

        Sleep(200);
        syncB.Resize(100, 30);
        Check(sinkA.WaitFor(wcs::ResizeReason::Peer, 100, 30, 3000),
              "SizeSync peer A receives RESIZED(Peer) from B's resize");

        syncA.Resize(90, 20);
        Check(sinkB.WaitFor(wcs::ResizeReason::Peer, 90, 20, 3000),
              "SizeSync peer B receives RESIZED(Peer) from A's resize");

        Sleep(300);
        Check(!sinkLegacy.HasReason(wcs::ResizeReason::Peer),
              "a client without FeatureSizeSync receives no Peer RESIZED");

        syncA.Close();
        syncB.Close();
        legacy.Close();
    }

    if (createdInitialSession) {
        RemoteSession cleanup(cfg);
        TerminalStartOptions cleanOpt;
        cleanOpt.shell = L"attach:" + std::to_wstring(sessionId);
        cleanOpt.cols = 80;
        cleanOpt.rows = 25;
        if (cleanup.Start(cleanOpt, &error)) {
            cleanup.TerminateSession();
        }
    }

    std::printf("\n%d passed, %d failed\n", g_passes, g_failures);
    return g_failures == 0 ? 0 : 1;
}
