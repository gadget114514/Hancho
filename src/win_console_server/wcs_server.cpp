#include "wcs_server.h"
#include "pty_session_manager.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>

#include "wcsp/endpoint.h"
#include "wcsp/frame_reader.h"
#include "wcsp/protocol.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace wcs_server {
namespace {

constexpr size_t kMaxQueueBytes = 8 * 1024 * 1024;
constexpr int kHandshakeTimeoutMs = 5000;
constexpr int kPollTimeoutMs = 200;

std::string CurrentUtcIso8601() {
    SYSTEMTIME st{};
    GetSystemTime(&st);
    char buf[64] = {};
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return std::string(buf);
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

bool ConstantTimeEqual(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

bool ParseAttachId(const std::string& shell, uint32_t& id) {
    const std::string prefix = "attach:";
    if (shell.size() <= prefix.size()) return false;
    if (ToLowerAscii(shell.substr(0, prefix.size())) != prefix) return false;
    const std::string num = shell.substr(prefix.size());
    if (num.empty()) return false;
    char* end = nullptr;
    unsigned long value = std::strtoul(num.c_str(), &end, 10);
    if (!end || *end != '\0' || value == 0) return false;
    id = static_cast<uint32_t>(value);
    return true;
}

bool SendAll(SOCKET socket, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(socket, reinterpret_cast<const char*>(data) + sent,
                     static_cast<int>(len - sent), 0);
        if (n == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAEWOULDBLOCK) {
                fd_set wfds;
                FD_ZERO(&wfds);
                FD_SET(socket, &wfds);
                timeval tv{5, 0};
                if (select(0, nullptr, &wfds, nullptr, &tv) > 0) continue;
            }
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

std::string ServerVersionString() {
#ifdef PC_VERSION
    return PC_VERSION;
#else
    return "0.0.0";
#endif
}

std::string ServerNameString() {
#ifdef PC_VERSION
    return "WinConsoleServer/" PC_VERSION;
#else
    return "WinConsoleServer";
#endif
}

class ServerLogger {
public:
    void SetPath(const std::wstring& path) {
        std::lock_guard<std::mutex> lock(mutex_);
        path_ = path;
    }

    void Log(const std::string& tag, const std::string& msg) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (path_.empty()) return;
        HANDLE h = CreateFileW(path_.c_str(), FILE_APPEND_DATA,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        std::string line = CurrentUtcIso8601() + " [" + tag + "] " + msg + "\n";
        DWORD written = 0;
        WriteFile(h, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        CloseHandle(h);
    }

private:
    std::mutex mutex_;
    std::wstring path_;
};

class WcsConnection;

struct ServerShared {
    PtySessionManager* manager = nullptr;
    ServerLogger* logger = nullptr;
    std::string token;

    std::mutex mutex;
    std::condition_variable cv;
    int activeConnections = 0;
    bool stopping = false;

    std::mutex registryMutex;
    std::unordered_map<uint32_t, std::weak_ptr<WcsConnection>> registry;

    void NotifyPeers(uint32_t sessionId, uint32_t fromConnId,
                     uint16_t cols, uint16_t rows);
};

class WcsConnection {
public:
    WcsConnection(SOCKET socket, std::shared_ptr<ServerShared> shared, uint32_t connId)
        : socket_(socket), shared_(std::move(shared)), connId_(connId) {
        sockaddr_storage ss{};
        int len = sizeof(ss);
        if (getpeername(socket_, reinterpret_cast<sockaddr*>(&ss), &len) == 0) {
            char host[NI_MAXHOST] = {};
            char port[NI_MAXSERV] = {};
            if (getnameinfo(reinterpret_cast<sockaddr*>(&ss), len,
                            host, sizeof(host), port, sizeof(port),
                            NI_NUMERICHOST | NI_NUMERICSERV) == 0) {
                remoteAddr_ = std::string(host) + ":" + port;
            }
        }
        if (remoteAddr_.empty()) remoteAddr_ = "unknown";
        wakeEvent_ = WSACreateEvent();
    }

    ~WcsConnection() {
        JoinWriter();
        if (wakeEvent_ != WSA_INVALID_EVENT) {
            WSACloseEvent(wakeEvent_);
            wakeEvent_ = WSA_INVALID_EVENT;
        }
        if (socket_ != INVALID_SOCKET) {
            shutdown(socket_, SD_BOTH);
            closesocket(socket_);
            socket_ = INVALID_SOCKET;
        }
    }

    WcsConnection(const WcsConnection&) = delete;
    WcsConnection& operator=(const WcsConnection&) = delete;

    void Run();

    void RequestStop() {
        stopping_ = true;
        if (wakeEvent_ != WSA_INVALID_EVENT) WSASetEvent(wakeEvent_);
        ShutdownSocket();
        queueCv_.notify_all();
    }

    uint32_t ConnId() const { return connId_; }
    uint32_t AttachedSessionId() const { return attachedSessionId_.load(); }

    void NotifyPeerResize(uint16_t cols, uint16_t rows) {
        if (!sizeSync_.load()) return;
        wcs::ResizedInfo info;
        info.cols = cols;
        info.rows = rows;
        info.reason = wcs::ResizeReason::Peer;
        wcs::Frame out;
        out.type = wcs::FrameType::Resized;
        out.payload = wcs::EncodeResized(info);
        EnqueueFrame(std::move(out), true);
    }

private:
    bool ReadFrame(wcs::Frame& frame, int timeoutMs, std::string* error);
    bool SendFrameDirect(const wcs::Frame& frame);
    bool SendErrorDirect(wcs::ErrorCode code, const std::string& message);
    void EnqueueFrame(wcs::Frame frame, bool priority);
    void QueueReplay(const std::string& replay);
    void WriterLoop();
    void StartWriter();
    void JoinWriter();
    void ShutdownSocket();

    bool HandleControlFrame(const wcs::Frame& frame, bool useWriterQueue);
    bool HandleSessionFrame(const wcs::Frame& frame, wcs::ExitReason& exitReason);
    void OnSessionOutput(const char* data, size_t len);
    void FinishSession(wcs::ExitReason reason, int32_t exitCode, bool ended);
    void RunControlSession();

    SOCKET socket_ = INVALID_SOCKET;
    WSAEVENT wakeEvent_ = WSA_INVALID_EVENT;
    std::shared_ptr<ServerShared> shared_;
    uint32_t connId_ = 0;

    wcs::FrameReader reader_;

    std::atomic<uint32_t> attachedSessionId_{0};
    int subId_ = 0;
    bool terminateRequested_ = false;
    std::atomic<bool> sizeSync_{false};

    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::deque<wcs::Frame> queue_;
    size_t queueBytes_ = 0;
    size_t queueLimit_ = kMaxQueueBytes;
    std::vector<uint8_t> pendingLive_;
    bool replayPending_ = false;
    bool stopAfterDrain_ = false;

    std::thread writer_;
    bool writerStarted_ = false;

    std::atomic<bool> stopping_{false};
    std::atomic<bool> sessionExited_{false};
    std::atomic<int32_t> sessionExitCode_{0};
    std::atomic<uint8_t> sessionExitState_{0};
    std::string remoteAddr_;
};

void ServerShared::NotifyPeers(uint32_t sessionId, uint32_t fromConnId,
                               uint16_t cols, uint16_t rows) {
    if (sessionId == 0) return;
    std::vector<std::shared_ptr<WcsConnection>> targets;
    {
        std::lock_guard<std::mutex> lock(registryMutex);
        for (const auto& kv : registry) {
            auto conn = kv.second.lock();
            if (conn && conn->ConnId() != fromConnId &&
                conn->AttachedSessionId() == sessionId) {
                targets.push_back(std::move(conn));
            }
        }
    }
    for (const auto& conn : targets) {
        conn->NotifyPeerResize(cols, rows);
    }
}

void WcsConnection::ShutdownSocket() {
    if (socket_ != INVALID_SOCKET) {
        shutdown(socket_, SD_BOTH);
    }
}

bool WcsConnection::ReadFrame(wcs::Frame& frame, int timeoutMs, std::string* error) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeoutMs);
    std::vector<uint8_t> buf(8192);

    for (;;) {
        std::string parseError;
        wcs::ReadResult rr = reader_.Next(frame, &parseError);
        if (rr == wcs::ReadResult::Frame) return true;
        if (rr == wcs::ReadResult::Error) {
            if (error) *error = parseError;
            return false;
        }

        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) {
            if (error) *error = "timeout";
            return false;
        }

        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(socket_, &readSet);
        timeval tv{};
        tv.tv_sec = static_cast<long>(remaining / 1000);
        tv.tv_usec = static_cast<long>((remaining % 1000) * 1000);
        int sel = select(0, &readSet, nullptr, nullptr, &tv);
        if (sel == 0) {
            if (error) *error = "timeout";
            return false;
        }
        if (sel == SOCKET_ERROR) {
            if (error) *error = "select failed";
            return false;
        }

        int n = recv(socket_, reinterpret_cast<char*>(buf.data()),
                     static_cast<int>(buf.size()), 0);
        if (n <= 0) {
            if (error) *error = "connection closed";
            return false;
        }
        reader_.Append(buf.data(), static_cast<size_t>(n));
    }
}

bool WcsConnection::SendFrameDirect(const wcs::Frame& frame) {
    std::vector<uint8_t> bytes = wcs::EncodeFrame(frame);
    return SendAll(socket_, bytes.data(), bytes.size());
}

bool WcsConnection::SendErrorDirect(wcs::ErrorCode code, const std::string& message) {
    wcs::ErrorInfo info;
    info.code = code;
    info.message = message;
    wcs::Frame frame;
    frame.type = wcs::FrameType::Error;
    frame.payload = wcs::EncodeError(info);
    return SendFrameDirect(frame);
}

void WcsConnection::OnSessionOutput(const char* data, size_t len) {
    if (!data || len == 0 || stopping_) return;

    bool overflow = false;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (replayPending_) {
            pendingLive_.insert(pendingLive_.end(),
                                reinterpret_cast<const uint8_t*>(data),
                                reinterpret_cast<const uint8_t*>(data) + len);
        } else {
            constexpr size_t kLiveChunk = 256 * 1024;
            for (size_t offset = 0; offset < len; offset += kLiveChunk) {
                const size_t chunk = (std::min)(kLiveChunk, len - offset);
                wcs::Frame frame;
                frame.type = wcs::FrameType::Output;
                frame.payload.assign(reinterpret_cast<const uint8_t*>(data) + offset,
                                     reinterpret_cast<const uint8_t*>(data) + offset + chunk);
                queueBytes_ += chunk;
                queue_.push_back(std::move(frame));
            }
        }
        if (queueBytes_ + pendingLive_.size() > queueLimit_) overflow = true;
    }
    queueCv_.notify_one();
    if (overflow) {
        stopping_ = true;
        ShutdownSocket();
    }
}

void WcsConnection::QueueReplay(const std::string& replay) {
    std::lock_guard<std::mutex> lock(queueMutex_);
    constexpr size_t kReplayChunk = 256 * 1024;
    auto pushOutput = [this](const uint8_t* data, size_t len) {
        for (size_t offset = 0; offset < len; offset += kReplayChunk) {
            const size_t chunk = (std::min)(kReplayChunk, len - offset);
            wcs::Frame frame;
            frame.type = wcs::FrameType::Output;
            frame.payload.assign(data + offset, data + offset + chunk);
            queueBytes_ += chunk;
            queue_.push_back(std::move(frame));
        }
    };
    if (!replay.empty()) {
        pushOutput(reinterpret_cast<const uint8_t*>(replay.data()), replay.size());
    }
    if (!pendingLive_.empty()) {
        pushOutput(pendingLive_.data(), pendingLive_.size());
        pendingLive_.clear();
    }
    if (queueBytes_ + kMaxQueueBytes > queueLimit_) {
        queueLimit_ = queueBytes_ + kMaxQueueBytes;
    }
    replayPending_ = false;
}

void WcsConnection::EnqueueFrame(wcs::Frame frame, bool priority) {
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (frame.type == wcs::FrameType::Output) {
            queueBytes_ += frame.payload.size();
        }
        if (priority) {
            queue_.push_front(std::move(frame));
        } else {
            queue_.push_back(std::move(frame));
        }
    }
    queueCv_.notify_one();
}

void WcsConnection::StartWriter() {
    writerStarted_ = true;
    writer_ = std::thread(&WcsConnection::WriterLoop, this);
}

void WcsConnection::JoinWriter() {
    if (writerStarted_ && writer_.joinable()) {
        writer_.join();
        writerStarted_ = false;
    }
}

void WcsConnection::WriterLoop() {
    for (;;) {
        wcs::Frame frame;
        bool haveFrame = false;
        {
            std::unique_lock<std::mutex> lock(queueMutex_);
            queueCv_.wait(lock, [this] {
                return stopping_ || stopAfterDrain_ || !queue_.empty();
            });
            if (!queue_.empty()) {
                frame = std::move(queue_.front());
                queue_.pop_front();
                haveFrame = true;
            } else if (stopAfterDrain_ || stopping_) {
                break;
            }
        }

        if (!haveFrame) continue;

        if (!SendFrameDirect(frame)) {
            stopping_ = true;
            ShutdownSocket();
            break;
        }

        if (frame.type == wcs::FrameType::Output) {
            std::lock_guard<std::mutex> lock(queueMutex_);
            if (queueBytes_ >= frame.payload.size()) {
                queueBytes_ -= frame.payload.size();
            } else {
                queueBytes_ = 0;
            }
            if (queueBytes_ < kMaxQueueBytes) queueLimit_ = kMaxQueueBytes;
        }
    }
}

bool WcsConnection::HandleControlFrame(const wcs::Frame& frame, bool useWriterQueue) {
    auto emit = [this, useWriterQueue](wcs::Frame out) -> bool {
        if (useWriterQueue) {
            EnqueueFrame(std::move(out), true);
            return true;
        }
        return SendFrameDirect(out);
    };

    if (frame.type == wcs::FrameType::ListSessions) {
        wcs::Frame out;
        out.type = wcs::FrameType::SessionList;
        out.payload = wcs::EncodeSessionList(shared_->manager->ListSessions());
        return emit(std::move(out));
    }

    if (frame.type == wcs::FrameType::KillSession) {
        wcs::KillSessionRequest req;
        std::string decErr;
        wcs::KillSessionResult res;
        if (!wcs::DecodeKillSession(frame.payload.data(), frame.payload.size(), req, &decErr)) {
            res.ok = false;
            res.message = "bad KILL_SESSION: " + decErr;
        } else {
            res.session_id = req.session_id;
            std::string killErr;
            res.ok = shared_->manager->KillSession(req.session_id, killErr);
            res.message = res.ok ? "killed" : killErr;
            if (shared_->logger) {
                shared_->logger->Log("KILL_SESSION",
                                     "conn=" + std::to_string(connId_) +
                                     " session=" + std::to_string(req.session_id) +
                                     " ok=" + (res.ok ? "true" : "false"));
            }
        }
        wcs::Frame out;
        out.type = wcs::FrameType::KillSessionAck;
        out.payload = wcs::EncodeKillSessionAck(res);
        return emit(std::move(out));
    }

    if (frame.type == wcs::FrameType::CreateSession) {
        wcs::CreateSessionRequest req;
        std::string decErr;
        wcs::CreateSessionResult res;
        if (!wcs::DecodeCreateSession(frame.payload.data(), frame.payload.size(), req, &decErr)) {
            res.ok = false;
            res.error = "bad CREATE_SESSION: " + decErr;
        } else {
            PtyCreateOptions opt;
            opt.shell = req.shell;
            opt.name = req.name;
            opt.cwd = req.cwd;
            opt.cols = req.cols;
            opt.rows = req.rows;
            opt.env = req.env;

            PtySessionSnapshot snap;
            std::string createErr;
            if (shared_->manager->CreateSession(opt, snap, createErr)) {
                res.ok = true;
                res.session_id = snap.id;
                res.cols = snap.cols;
                res.rows = snap.rows;
                res.name = snap.name;
                res.command = snap.command;
                if (shared_->logger) {
                    shared_->logger->Log("CREATE_SESSION",
                                         "conn=" + std::to_string(connId_) +
                                         " session=" + std::to_string(snap.id) +
                                         " cmd=" + snap.command);
                }
            } else {
                res.ok = false;
                res.error = createErr;
            }
        }
        wcs::Frame out;
        out.type = wcs::FrameType::CreateSessionAck;
        out.payload = wcs::EncodeCreateSessionAck(res);
        return emit(std::move(out));
    }

    if (frame.type == wcs::FrameType::Ping) {
        wcs::Frame pong;
        pong.type = wcs::FrameType::Pong;
        pong.payload = frame.payload;
        return emit(std::move(pong));
    }

    return true;
}

bool WcsConnection::HandleSessionFrame(const wcs::Frame& frame, wcs::ExitReason& exitReason) {
    const uint32_t sid = attachedSessionId_.load();
    switch (frame.type) {
    case wcs::FrameType::Input:
        if (!frame.payload.empty()) {
            std::string err;
            shared_->manager->WriteInput(sid, frame.payload.data(), frame.payload.size(),
                                         (frame.flags & wcs::FlagPriority) != 0, err);
        }
        return false;

    case wcs::FrameType::Resize: {
        wcs::ResizeInfo info;
        if (!wcs::DecodeResize(frame.payload.data(), frame.payload.size(), info)) {
            return false;
        }
        const uint16_t cols = static_cast<uint16_t>(
            std::clamp<int>(info.cols, wcs::kMinColumns, wcs::kMaxDimension));
        const uint16_t rows = static_cast<uint16_t>(
            std::clamp<int>(info.rows, wcs::kMinRows, wcs::kMaxDimension));
        std::string err;
        const bool resizedOk = shared_->manager->ResizeSession(sid, cols, rows, err);

        wcs::ResizedInfo resized;
        resized.cols = cols;
        resized.rows = rows;
        resized.reason = (cols != info.cols || rows != info.rows)
                             ? wcs::ResizeReason::Clamped
                             : wcs::ResizeReason::Applied;
        wcs::Frame out;
        out.type = wcs::FrameType::Resized;
        out.payload = wcs::EncodeResized(resized);
        EnqueueFrame(std::move(out), true);

        if (resizedOk) {
            shared_->NotifyPeers(sid, connId_, cols, rows);
        }
        return false;
    }

    case wcs::FrameType::ListSessions:
    case wcs::FrameType::KillSession:
    case wcs::FrameType::CreateSession:
    case wcs::FrameType::Ping:
        HandleControlFrame(frame, true);
        return false;

    case wcs::FrameType::Close:
        terminateRequested_ = true;
        exitReason = wcs::ExitReason::ClientClose;
        return true;

    default:
        return false;
    }
}

void WcsConnection::FinishSession(wcs::ExitReason reason, int32_t exitCode, bool ended) {
    const uint32_t sid = attachedSessionId_.load();

    // Disconnect without CLOSE frame is a detach: session stays alive.
    // Explicit CLOSE frame terminates the session process tree.
    if (!ended && sid > 0 && terminateRequested_) {
        std::string err;
        shared_->manager->KillSession(sid, err);
    }
    if (subId_ > 0 && sid > 0) {
        shared_->manager->RemoveSubscriber(sid, subId_);
        subId_ = 0;
    }

    if (writerStarted_) {
        wcs::ExitInfo info;
        info.reason = reason;
        info.exit_code = exitCode;
        wcs::Frame frame;
        frame.type = wcs::FrameType::Exit;
        frame.payload = wcs::EncodeExit(info);
        EnqueueFrame(std::move(frame), false);
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            stopAfterDrain_ = true;
        }
        queueCv_.notify_all();
        JoinWriter();
    }
    ShutdownSocket();
}

void WcsConnection::RunControlSession() {
    DWORD sendTimeout = 5000;
    setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&sendTimeout), sizeof(sendTimeout));

    WSAEVENT sockEvent = WSACreateEvent();
    if (sockEvent != WSA_INVALID_EVENT) {
        WSAEventSelect(socket_, sockEvent, FD_READ | FD_CLOSE);
    }
    auto cleanup = [&]() {
        if (sockEvent != WSA_INVALID_EVENT) {
            WSAEventSelect(socket_, nullptr, 0);
            u_long nonBlocking = 0;
            ioctlsocket(socket_, FIONBIO, &nonBlocking);
            WSACloseEvent(sockEvent);
        }
    };

    auto drainReader = [&]() -> bool {
        for (;;) {
            wcs::Frame frame;
            std::string parseError;
            wcs::ReadResult rr = reader_.Next(frame, &parseError);
            if (rr == wcs::ReadResult::NeedMore) return true;
            if (rr == wcs::ReadResult::Error) return false;

            if (frame.type == wcs::FrameType::Close) return false;
            if (!HandleControlFrame(frame, false)) return false;
        }
    };

    while (!stopping_) {
        if (!drainReader()) break;

        char buf[16384];
        bool needBreak = false;
        for (;;) {
            int n = recv(socket_, buf, static_cast<int>(sizeof(buf)), 0);
            if (n > 0) {
                reader_.Append(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(n));
                if (!drainReader()) {
                    needBreak = true;
                    break;
                }
            } else if (n == 0) {
                needBreak = true;
                break;
            } else {
                int err = WSAGetLastError();
                if (err == WSAEWOULDBLOCK) break;
                needBreak = true;
                break;
            }
        }
        if (needBreak || stopping_) break;

        if (sockEvent != WSA_INVALID_EVENT) {
            WSAEVENT events[2] = {sockEvent, wakeEvent_};
            DWORD count = (wakeEvent_ != WSA_INVALID_EVENT) ? 2 : 1;
            DWORD wr = WSAWaitForMultipleEvents(count, events, FALSE, WSA_INFINITE, FALSE);
            if (wr == WSA_WAIT_FAILED) break;
            if (wr == WSA_WAIT_EVENT_0) {
                WSANETWORKEVENTS ne{};
                WSAEnumNetworkEvents(socket_, sockEvent, &ne);
            } else if (wr == WSA_WAIT_EVENT_0 + 1 && wakeEvent_ != WSA_INVALID_EVENT) {
                WSAResetEvent(wakeEvent_);
            }
        } else {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(socket_, &rfds);
            timeval tv{0, 200 * 1000};
            int sel = select(0, &rfds, nullptr, nullptr, &tv);
            if (sel == SOCKET_ERROR && WSAGetLastError() != WSAEINTR) break;
        }
    }
    cleanup();
}

void WcsConnection::Run() {
    wcs::Frame helloFrame;
    std::string readError;
    if (!ReadFrame(helloFrame, kHandshakeTimeoutMs, &readError)) {
        if (shared_->logger) {
            shared_->logger->Log("HANDSHAKE_ERR",
                                 "conn=" + std::to_string(connId_) + " addr=" + remoteAddr_ +
                                 " err=" + readError);
        }
        return;
    }
    if (helloFrame.type != wcs::FrameType::Hello) {
        SendErrorDirect(wcs::ErrorCode::InvalidHello, "expected HELLO");
        return;
    }

    wcs::Hello hello;
    std::string decodeError;
    if (!wcs::DecodeHello(helloFrame.payload.data(), helloFrame.payload.size(),
                          hello, &decodeError)) {
        SendErrorDirect(wcs::ErrorCode::InvalidHello, "bad HELLO: " + decodeError);
        return;
    }
    if (hello.major != wcs::kProtocolMajor) {
        SendErrorDirect(wcs::ErrorCode::VersionMismatch, "protocol version mismatch");
        return;
    }

    // Token is always required, even on loopback.
    if (hello.token.empty()) {
        SendErrorDirect(wcs::ErrorCode::AuthRequired, "token required");
        return;
    }
    if (!ConstantTimeEqual(hello.token, shared_->token)) {
        if (shared_->logger) {
            shared_->logger->Log("AUTH_FAIL",
                                 "conn=" + std::to_string(connId_) + " addr=" + remoteAddr_);
        }
        SendErrorDirect(wcs::ErrorCode::AuthFailed, "invalid token");
        return;
    }

    const uint16_t cols = static_cast<uint16_t>(
        std::clamp<int>(hello.cols, wcs::kMinColumns, wcs::kMaxDimension));
    const uint16_t rows = static_cast<uint16_t>(
        std::clamp<int>(hello.rows, wcs::kMinRows, wcs::kMaxDimension));
    const uint32_t negotiatedFeatures =
        hello.features & (wcs::kDefaultFeatures | wcs::FeatureAnswersQueries);
    sizeSync_ = (negotiatedFeatures & wcs::FeatureSizeSync) != 0;

    const std::string lowerShell = ToLowerAscii(hello.shell);
    if (lowerShell == "list" || lowerShell == "sessions" || lowerShell == "control") {
        wcs::HelloAck ack;
        ack.major = wcs::kProtocolMajor;
        ack.minor = wcs::kProtocolMinor;
        ack.features = negotiatedFeatures;
        ack.cols = cols;
        ack.rows = rows;
        ack.session_id = connId_;
        ack.job_id = 0;
        ack.name = ServerNameString();
        ack.shell = "sessions";

        wcs::Frame ackFrame;
        ackFrame.type = wcs::FrameType::HelloAck;
        ackFrame.payload = wcs::EncodeHelloAck(ack);
        if (!SendFrameDirect(ackFrame)) return;
        RunControlSession();
        return;
    }

    uint32_t targetId = 0;
    const bool isAttach = ParseAttachId(hello.shell, targetId);
    PtySessionSnapshot snap;
    bool spawnedHere = false;

    if (isAttach) {
        if (!shared_->manager->GetSession(targetId, snap)) {
            SendErrorDirect(wcs::ErrorCode::SessionNotFound,
                            "session not found: " + std::to_string(targetId));
            return;
        }
        attachedSessionId_ = targetId;
    } else {
        PtyCreateOptions createOpt;
        createOpt.shell = hello.shell;
        createOpt.cols = cols;
        createOpt.rows = rows;
        createOpt.env = hello.env;

        std::string createErr;
        wcs::ErrorCode errCode = wcs::ErrorCode::ShellStartFailed;
        if (!shared_->manager->CreateSession(createOpt, snap, createErr, &errCode)) {
            SendErrorDirect(errCode, createErr);
            return;
        }
        spawnedHere = true;
        attachedSessionId_ = snap.id;
    }

    // Resize existing session to attaching client's dimensions and notify SizeSync peers.
    {
        std::string resizeErr;
        if (shared_->manager->ResizeSession(attachedSessionId_.load(), cols, rows, resizeErr)) {
            shared_->NotifyPeers(attachedSessionId_.load(), connId_, cols, rows);
        }
    }

    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        replayPending_ = true;
    }

    std::string replay;
    std::string subErr;
    subId_ = shared_->manager->AttachSubscriber(
        attachedSessionId_.load(),
        [this](const char* data, size_t len) { OnSessionOutput(data, len); },
        [this](int32_t code, SessionState st) {
            sessionExitCode_ = code;
            sessionExitState_ = static_cast<uint8_t>(st);
            sessionExited_ = true;
            if (wakeEvent_ != WSA_INVALID_EVENT) WSASetEvent(wakeEvent_);
        },
        (negotiatedFeatures & wcs::FeatureAnswersQueries) != 0,
        replay, snap, subErr);

    if (subId_ <= 0) {
        if (spawnedHere && attachedSessionId_.load() > 0) {
            std::string killErr;
            shared_->manager->KillSession(attachedSessionId_.load(), killErr);
        }
        SendErrorDirect(wcs::ErrorCode::SessionNotFound, subErr);
        return;
    }

    bool ended = (snap.state != SessionState::Running);

    wcs::HelloAck ack;
    ack.major = wcs::kProtocolMajor;
    ack.minor = wcs::kProtocolMinor;
    ack.features = negotiatedFeatures;
    ack.cols = cols;
    ack.rows = rows;
    ack.session_id = connId_;
    ack.job_id = snap.id;
    ack.name = ServerNameString();
    ack.shell = snap.name;

    wcs::Frame ackFrame;
    ackFrame.type = wcs::FrameType::HelloAck;
    ackFrame.payload = wcs::EncodeHelloAck(ack);
    if (!SendFrameDirect(ackFrame)) {
        shared_->manager->RemoveSubscriber(attachedSessionId_.load(), subId_);
        subId_ = 0;
        if (spawnedHere && attachedSessionId_.load() > 0) {
            std::string killErr;
            shared_->manager->KillSession(attachedSessionId_.load(), killErr);
        }
        return;
    }

    QueueReplay(replay);
    StartWriter();

    if (ended) {
        wcs::ExitReason r = (snap.state == SessionState::Killed)
                                ? wcs::ExitReason::Killed
                                : wcs::ExitReason::ChildExited;
        FinishSession(r, snap.exitCode, true);
        return;
    }

    DWORD sendTimeout = 5000;
    setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&sendTimeout), sizeof(sendTimeout));

    WSAEVENT sockEvent = WSACreateEvent();
    if (sockEvent != WSA_INVALID_EVENT) {
        WSAEventSelect(socket_, sockEvent, FD_READ | FD_CLOSE);
    }

    wcs::ExitReason exitReason = wcs::ExitReason::ChildExited;
    bool clientClosed = false;
    int32_t exitCode = 0;
    bool jobEnded = false;

    auto drainReader = [&]() -> bool {
        for (;;) {
            wcs::Frame frame;
            std::string parseError;
            wcs::ReadResult rr = reader_.Next(frame, &parseError);
            if (rr == wcs::ReadResult::NeedMore) return true;
            if (rr == wcs::ReadResult::Error) {
                clientClosed = true;
                exitReason = wcs::ExitReason::Killed;
                stopping_ = true;
                return false;
            }
            if (HandleSessionFrame(frame, exitReason)) {
                clientClosed = true;
                stopping_ = true;
                return false;
            }
        }
    };

    while (!stopping_) {
        if (!drainReader()) break;

        char buf[16384];
        bool needBreak = false;
        for (;;) {
            int n = recv(socket_, buf, static_cast<int>(sizeof(buf)), 0);
            if (n > 0) {
                reader_.Append(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(n));
                if (!drainReader()) {
                    needBreak = true;
                    break;
                }
            } else if (n == 0) {
                clientClosed = true;
                exitReason = wcs::ExitReason::ClientClose;
                needBreak = true;
                break;
            } else {
                int err = WSAGetLastError();
                if (err == WSAEWOULDBLOCK) break;
                clientClosed = true;
                exitReason = wcs::ExitReason::ClientClose;
                needBreak = true;
                break;
            }
        }
        if (needBreak) break;

        if (sessionExited_.load()) {
            jobEnded = true;
            exitCode = sessionExitCode_.load();
            break;
        }
        PtySessionSnapshot current;
        if (!shared_->manager->GetSession(attachedSessionId_.load(), current) ||
            current.state != SessionState::Running) {
            jobEnded = true;
            exitCode = current.exitCode;
            sessionExitState_ = static_cast<uint8_t>(current.state);
            break;
        }

        if (sockEvent != WSA_INVALID_EVENT) {
            WSAEVENT events[2] = {sockEvent, wakeEvent_};
            DWORD count = (wakeEvent_ != WSA_INVALID_EVENT) ? 2 : 1;
            DWORD wr = WSAWaitForMultipleEvents(count, events, FALSE, WSA_INFINITE, FALSE);
            if (wr == WSA_WAIT_FAILED) break;
            if (wr == WSA_WAIT_EVENT_0) {
                WSANETWORKEVENTS ne{};
                WSAEnumNetworkEvents(socket_, sockEvent, &ne);
            } else if (wr == WSA_WAIT_EVENT_0 + 1 && wakeEvent_ != WSA_INVALID_EVENT) {
                WSAResetEvent(wakeEvent_);
            }
        } else {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(socket_, &rfds);
            timeval tv{0, 200 * 1000};
            int sel = select(0, &rfds, nullptr, nullptr, &tv);
            if (sel == SOCKET_ERROR && WSAGetLastError() != WSAEINTR) break;
        }
    }

    if (sockEvent != WSA_INVALID_EVENT) {
        WSAEventSelect(socket_, nullptr, 0);
        u_long nonBlocking = 0;
        ioctlsocket(socket_, FIONBIO, &nonBlocking);
        WSACloseEvent(sockEvent);
    }

    if (!jobEnded) {
        PtySessionSnapshot current;
        if (shared_->manager->GetSession(attachedSessionId_.load(), current) &&
            current.state != SessionState::Running) {
            jobEnded = true;
            exitCode = current.exitCode;
            sessionExitState_ = static_cast<uint8_t>(current.state);
        }
    }

    if (clientClosed && !jobEnded) {
        exitReason = wcs::ExitReason::ClientClose;
    } else if (jobEnded) {
        exitReason = (static_cast<SessionState>(sessionExitState_.load()) == SessionState::Killed)
                         ? wcs::ExitReason::Killed
                         : wcs::ExitReason::ChildExited;
    }
    FinishSession(exitReason, exitCode, jobEnded);
}

} // namespace

std::string GenerateWcsToken() {
    unsigned char buf[16] = {};
    if (BCryptGenRandom(nullptr, buf, static_cast<ULONG>(sizeof(buf)),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        for (size_t i = 0; i < sizeof(buf); ++i) {
            buf[i] = static_cast<unsigned char>(std::rand() & 0xFF);
        }
    }
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(sizeof(buf) * 2);
    for (unsigned char b : buf) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 0x0F]);
    }
    return out;
}

struct WcsServer::Impl {
    PtySessionManager sessionManager;
    ServerLogger logger;
    std::shared_ptr<ServerShared> shared = std::make_shared<ServerShared>();

    HANDLE singleInstanceMutex = nullptr;
    std::wstring endpointPath;
    uint32_t pid = 0;

    std::thread acceptThread;
    std::atomic<bool> running{false};
    std::atomic<bool> wsaStarted{false};
    SOCKET listenSocket = INVALID_SOCKET;

    std::atomic<uint16_t> port{0};
    std::string bindHost;
    std::atomic<bool> remote{false};

    std::mutex connectionsMutex;
    std::unordered_map<uint32_t, std::shared_ptr<WcsConnection>> connections;
    std::atomic<uint32_t> nextConnId{1};

    void AcceptLoop();
    void StopConnections();
};

void WcsServer::Impl::AcceptLoop() {
    while (running) {
        SOCKET client = accept(listenSocket, nullptr, nullptr);
        if (client == INVALID_SOCKET) {
            if (!running) break;
            continue;
        }

        int one = 1;
        setsockopt(client, IPPROTO_TCP, TCP_NODELAY,
                   reinterpret_cast<const char*>(&one), sizeof(one));
        setsockopt(client, SOL_SOCKET, SO_KEEPALIVE,
                   reinterpret_cast<const char*>(&one), sizeof(one));

        uint32_t id = nextConnId.fetch_add(1);
        auto conn = std::make_shared<WcsConnection>(client, shared, id);
        {
            std::lock_guard<std::mutex> lock(connectionsMutex);
            connections[id] = conn;
        }
        {
            std::lock_guard<std::mutex> lock(shared->registryMutex);
            shared->registry[id] = conn;
        }
        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            shared->activeConnections++;
        }

        auto sharedState = shared;
        std::thread([this, conn, sharedState, id]() {
            conn->Run();
            {
                std::lock_guard<std::mutex> lock(connectionsMutex);
                connections.erase(id);
            }
            {
                std::lock_guard<std::mutex> lock(sharedState->registryMutex);
                sharedState->registry.erase(id);
            }
            {
                std::lock_guard<std::mutex> lock(sharedState->mutex);
                sharedState->activeConnections--;
            }
            sharedState->cv.notify_all();
        }).detach();
    }
}

void WcsServer::Impl::StopConnections() {
    std::vector<std::shared_ptr<WcsConnection>> copy;
    {
        std::lock_guard<std::mutex> lock(connectionsMutex);
        for (auto& kv : connections) copy.push_back(kv.second);
    }
    for (auto& conn : copy) {
        if (conn) conn->RequestStop();
    }
}

WcsServer::WcsServer() : impl_(std::make_unique<Impl>()) {}

WcsServer::~WcsServer() {
    Stop();
}

bool WcsServer::Start(const WcsServerConfig& config, std::string& outError) {
    Stop();

    const std::wstring dataDir = config.dataDir.empty() ? wcs::GetDefaultWcsDir() : config.dataDir;
    if (!wcs::EnsureDirectoryExists(dataDir, &outError)) {
        return false;
    }

    const std::wstring endpointPath = config.endpointPath.empty()
                                          ? wcs::GetDefaultEndpointPath(dataDir)
                                          : config.endpointPath;
    const std::wstring logPath = config.logPath.empty()
                                     ? (dataDir + L"\\server.log")
                                     : config.logPath;

    impl_->logger.SetPath(logPath);

    // 1. Single-instance guard.
    if (config.singleInstance) {
        const std::wstring mutexName = wcs::BuildSingleInstanceMutexName(dataDir);
        HANDLE mtx = CreateMutexW(nullptr, FALSE, mutexName.c_str());
        if (!mtx) {
            outError = "CreateMutexW failed (err=" + std::to_string(GetLastError()) + ")";
            return false;
        }
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(mtx);
            wcs::EndpointInfo existing;
            if (wcs::ReadEndpointFile(endpointPath, existing, nullptr)) {
                outError = "WinConsoleServer is already running (pid=" +
                           std::to_string(existing.pid) + ", port=" +
                           std::to_string(existing.port) + ")";
            } else {
                outError = "WinConsoleServer is already running for this data directory";
            }
            return false;
        }
        impl_->singleInstanceMutex = mtx;
    }

    // 2. Stale endpoint.json detection & cleanup.
    if (GetFileAttributesW(endpointPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        wcs::EndpointInfo stale;
        std::string readErr;
        if (wcs::ReadEndpointFile(endpointPath, stale, &readErr)) {
            impl_->logger.Log("STALE_CLEANUP",
                              "Removing stale endpoint.json (prev pid=" +
                              std::to_string(stale.pid) + ", port=" +
                              std::to_string(stale.port) + ")");
        } else {
            impl_->logger.Log("STALE_CLEANUP",
                              "Removing invalid/stale endpoint.json (" + readErr + ")");
        }
        DeleteFileW(endpointPath.c_str());
    }

    // 3. Configure session manager & token.
    impl_->sessionManager.SetHistoryBytes(config.historyBytes);
    std::string token = config.token.empty() ? GenerateWcsToken() : config.token;

    impl_->shared = std::make_shared<ServerShared>();
    impl_->shared->manager = &impl_->sessionManager;
    impl_->shared->logger = &impl_->logger;
    impl_->shared->token = token;
    impl_->remote = config.remote;

    const std::string bindHost = !config.host.empty()
                                     ? config.host
                                     : (config.remote ? std::string("0.0.0.0") : std::string("127.0.0.1"));
    const uint16_t bindPort = (config.port != 0)
                                  ? config.port
                                  : (config.remote ? static_cast<uint16_t>(9139) : static_cast<uint16_t>(0));

    // 4. Bind TCP listener.
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        outError = "WSAStartup failed";
        Stop();
        return false;
    }
    impl_->wsaStarted = true;

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_PASSIVE;

    addrinfo* result = nullptr;
    int rc = getaddrinfo(bindHost.c_str(), std::to_string(bindPort).c_str(), &hints, &result);
    if (rc != 0 || !result) {
        outError = "getaddrinfo failed for " + bindHost + ":" + std::to_string(bindPort);
        Stop();
        return false;
    }

    SOCKET listenSock = INVALID_SOCKET;
    for (addrinfo* ai = result; ai; ai = ai->ai_next) {
        if (ai->ai_family != AF_INET && ai->ai_family != AF_INET6) continue;
        SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET) continue;

        int one = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&one), sizeof(one));

        if (bind(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen)) == 0 &&
            listen(s, SOMAXCONN) == 0) {
            listenSock = s;
            break;
        }
        closesocket(s);
    }
    freeaddrinfo(result);

    if (listenSock == INVALID_SOCKET) {
        outError = "bind/listen failed on " + bindHost + ":" + std::to_string(bindPort);
        Stop();
        return false;
    }

    sockaddr_storage bound{};
    int boundLen = sizeof(bound);
    uint16_t actualPort = bindPort;
    if (getsockname(listenSock, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0) {
        if (bound.ss_family == AF_INET) {
            actualPort = ntohs(reinterpret_cast<sockaddr_in*>(&bound)->sin_port);
        } else if (bound.ss_family == AF_INET6) {
            actualPort = ntohs(reinterpret_cast<sockaddr_in6*>(&bound)->sin6_port);
        }
    }

    impl_->listenSocket = listenSock;
    impl_->port = actualPort;
    impl_->bindHost = bindHost;
    impl_->endpointPath = endpointPath;
    impl_->pid = GetCurrentProcessId();

    // 5. Publish endpoint.json with owner-only ACL.
    wcs::EndpointInfo ep;
    ep.pid = impl_->pid;
    ep.bind_host = bindHost;
    ep.host = (bindHost == "0.0.0.0" || bindHost == "::") ? std::string("127.0.0.1") : bindHost;
    ep.port = actualPort;
    ep.remote = config.remote;
    ep.token = token;
    ep.started_at = CurrentUtcIso8601();
    ep.version = ServerVersionString();

    if (!wcs::WriteEndpointFile(endpointPath, ep, &outError)) {
        Stop();
        return false;
    }

    impl_->running = true;
    impl_->acceptThread = std::thread([this]() { impl_->AcceptLoop(); });

    impl_->logger.Log("LISTEN",
                      bindHost + ":" + std::to_string(actualPort) +
                      (config.remote ? " remote=true" : " remote=false") +
                      " pid=" + std::to_string(impl_->pid));
    return true;
}

void WcsServer::Stop() {
    if (!impl_) return;

    impl_->running = false;
    if (impl_->shared) {
        std::lock_guard<std::mutex> lock(impl_->shared->mutex);
        impl_->shared->stopping = true;
    }

    if (impl_->listenSocket != INVALID_SOCKET) {
        shutdown(impl_->listenSocket, SD_BOTH);
        closesocket(impl_->listenSocket);
        impl_->listenSocket = INVALID_SOCKET;
    }
    if (impl_->acceptThread.joinable()) {
        impl_->acceptThread.join();
    }

    impl_->StopConnections();

    if (impl_->shared) {
        std::unique_lock<std::mutex> lock(impl_->shared->mutex);
        impl_->shared->cv.wait_for(lock, std::chrono::seconds(3), [this]() {
            return impl_->shared->activeConnections == 0;
        });
    }

    {
        std::lock_guard<std::mutex> lock(impl_->connectionsMutex);
        impl_->connections.clear();
    }

    // Kill all managed PTY process trees on server shutdown.
    impl_->sessionManager.KillAllSessions();

    if (!impl_->endpointPath.empty() && impl_->pid != 0) {
        wcs::RemoveEndpointFileIfOwned(impl_->endpointPath, impl_->pid);
        impl_->endpointPath.clear();
    }

    impl_->port = 0;

    if (impl_->wsaStarted.exchange(false)) {
        WSACleanup();
    }
    if (impl_->singleInstanceMutex) {
        CloseHandle(impl_->singleInstanceMutex);
        impl_->singleInstanceMutex = nullptr;
    }
}

bool WcsServer::IsRunning() const {
    return impl_ && impl_->running.load();
}

uint16_t WcsServer::Port() const {
    return impl_ ? impl_->port.load() : 0;
}

std::string WcsServer::BindHost() const {
    return impl_ ? impl_->bindHost : std::string();
}

bool WcsServer::RemoteEnabled() const {
    return impl_ && impl_->remote.load();
}

std::string WcsServer::Token() const {
    if (!impl_ || !impl_->shared) return {};
    return impl_->shared->token;
}

std::wstring WcsServer::EndpointPath() const {
    return impl_ ? impl_->endpointPath : std::wstring();
}

std::vector<wcs::SessionInfo> WcsServer::ListSessions() const {
    if (!impl_ || !impl_->running.load()) return {};
    return impl_->sessionManager.ListSessions();
}

bool WcsServer::KillSession(uint32_t sessionId, std::string& outError) {
    if (!impl_ || !impl_->running.load()) {
        outError = "WinConsoleServer is not running";
        return false;
    }
    return impl_->sessionManager.KillSession(sessionId, outError);
}

} // namespace wcs_server
