#pragma once

// Trust list for Chat peers (Windows only).
//
// Each entry is a name, an optional address (display / later matching), and a
// password. The password is never stored: only a PBKDF2-SHA256 hash and its
// random salt are kept, in the "chat.trusted_peers" array of the config.
//
//   "trusted_peers": [ { "name": "buildbox", "address": "192.168.1.20",
//                        "enabled": true, "iterations": 200000,
//                        "salt": "<hex>", "hash": "<hex>" } ]
//
// This is only the registry and the password check. Nothing on the network
// challenges a peer with it yet.

#include <cstdint>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace pc {

struct TrustedPeer {
    std::string name;
    std::string address;   // optional; empty = any address
    bool enabled = true;
    uint32_t iterations = 0;
    std::string saltHex;
    std::string hashHex;
};

// Reads chat["trusted_peers"]. Entries that are malformed are skipped.
std::vector<TrustedPeer> TrustedPeersFromJson(const nlohmann::json& chat);
nlohmann::json TrustedPeersToJson(const std::vector<TrustedPeer>& peers);

// Validates name / address / password and builds an entry with a fresh salt.
// The name is trimmed; it must be non-empty, at most 64 characters, with no control characters.
// The password must be 4 to 256 bytes (UTF-8).
bool MakeTrustedPeer(const std::string& name, const std::string& address,
                     const std::string& password, TrustedPeer& outPeer,
                     std::string& outError);

// Replaces the entry with the same name, or appends it.
void UpsertTrustedPeer(std::vector<TrustedPeer>& peers, const TrustedPeer& peer);

// True only when the entry is enabled and the password matches. Constant-time comparison.
bool VerifyTrustedPassword(const TrustedPeer& peer, const std::string& password);

} // namespace pc
