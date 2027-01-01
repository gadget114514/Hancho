#pragma once

// TCP (WebSocket) transport for the Hancho IPC protocol (doc/obsoleted/design-v3.md 2.5).
//
// The request shape is unchanged: one JSON object in, one JSON object out. The
// listener binds to loopback by default. Loopback clients need no token; a
// connection from any other address is refused unless a token is configured
// and the request carries it. TLS is deliberately not implemented: use an SSH
// tunnel when the traffic has to leave the machine.

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include "remote_hosts.h"

namespace pc {
namespace remote {

// One request/response over a fresh WebSocket connection.
bool WebSocketRequest(const std::string& address, const std::string& token,
                      const std::string& requestJson, std::string& outResponse,
                      std::string& outError, int timeoutMs = 15000);

// How long to wait for the response to this request. A request that waits on the host (wait_ms,
// timeout_ms, timeoutMs, or the host's own default for a wait action) gets that time plus
// kRemoteResponseMarginMs, so the connection never gives up before the host answers. `start` with
// wait and no time limit waits as long as the connection lives. Never shorter than timeoutMs.
constexpr int kRemoteResponseMarginMs = 15000;
int RemoteResponseTimeoutMs(const std::string& requestJson, int timeoutMs);

// Looks the host up in <data-dir>/hosts.json, resolves its token and calls it. timeoutMs is raised
// for a request that waits (RemoteResponseTimeoutMs).
bool CallHost(const std::string& hostName, const std::string& requestJson,
              std::string& outResponse, std::string& outError, int timeoutMs = 15000);

// Same, with an explicit host entry (its token is still resolved).
bool CallHost(const RemoteHost& host, const std::string& requestJson,
              std::string& outResponse, std::string& outError, int timeoutMs = 15000);

// Local remote listener. Handler receives the request JSON and the peer address.
class RemoteListener {
public:
    using Handler = std::function<std::string(const std::string& requestJson,
                                              const std::string& peerAddress)>;
    using HttpHandler = std::function<bool(const std::string& method,
                                           const std::string& uri,
                                           const std::string& headers,
                                           const std::string& body,
                                           const std::string& peerAddress,
                                           std::string& outResponse)>;
    // Validates the Host / Origin of a WebSocket upgrade. The WebUI supplies its
    // own rules so LAN IP literals and configured hostnames work; when unset the
    // listener keeps the conservative loopback-only check.
    using UpgradeValidator = std::function<bool(const std::string& hostVal,
                                                const std::string& originVal)>;
    // Checks a trusted-peer login: a request that carries trust_name and trust_password.
    // Returns true only for a known, enabled peer with the right password.
    using TrustVerifier = std::function<bool(const std::string& name,
                                             const std::string& password)>;

    RemoteListener();
    ~RemoteListener();

    void SetHandler(Handler handler);
    void SetHttpHandler(HttpHandler httpHandler);
    void SetUpgradeValidator(UpgradeValidator validator);
    // Without a verifier, only the token (or loopback) authenticates a connection.
    void SetTrustVerifier(TrustVerifier verifier);

    // bindHost empty or "*" means 0.0.0.0. token empty means "loopback only".
    bool Start(const std::string& bindHost, uint16_t port, const std::string& token,
               std::string& outError);
    // Stops the listener. With waitForHandlers=false the call returns as soon as
    // the sockets are closed: in-flight handlers are detached instead of waited
    // for. Detached handlers keep the shared state alive, so the listener may be
    // destroyed right after the call; the owner is responsible for giving the
    // detached handlers a chance to finish before it goes away itself.
    void Stop(bool waitForHandlers = true);
    bool Running() const;
    std::string Endpoint() const;

    // Opaque shared state; public so the accept loop in the .cpp can name it.
    struct State;

private:
    std::shared_ptr<State> state_;
    std::thread acceptThread_;
};

} // namespace remote
} // namespace pc
