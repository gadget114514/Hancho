#include "trusted_peers.h"

#include <cstddef>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#endif

namespace pc {
namespace {

constexpr uint32_t kIterations = 200000;
constexpr size_t kSaltBytes = 16;
constexpr size_t kHashBytes = 32;
constexpr size_t kMinPasswordBytes = 4;
constexpr size_t kMaxPasswordBytes = 256;
constexpr size_t kMaxNameBytes = 64;
constexpr size_t kMaxAddressBytes = 256;

std::string Trim(const std::string& s) {
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    const size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

bool HasControlChar(const std::string& s) {
    for (unsigned char c : s) {
        if (c < 0x20 || c == 0x7f) return true;
    }
    return false;
}

std::string ToHex(const std::vector<uint8_t>& bytes) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 0x0f]);
    }
    return out;
}

int HexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool FromHex(const std::string& hex, std::vector<uint8_t>& out) {
    if (hex.empty() || hex.size() % 2 != 0) return false;
    out.clear();
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = HexDigit(hex[i]);
        const int lo = HexDigit(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return true;
}

#ifdef _WIN32
bool RandomBytes(std::vector<uint8_t>& out, size_t count) {
    out.assign(count, 0);
    return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(out.size()),
                                          BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

bool DerivePbkdf2(const std::string& password, const std::vector<uint8_t>& salt,
                  uint32_t iterations, std::vector<uint8_t>& out) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr,
                                                    BCRYPT_ALG_HANDLE_HMAC_FLAG))) {
        return false;
    }
    out.assign(kHashBytes, 0);
    const NTSTATUS status = BCryptDeriveKeyPBKDF2(
        alg,
        reinterpret_cast<PUCHAR>(const_cast<char*>(password.data())),
        static_cast<ULONG>(password.size()),
        const_cast<PUCHAR>(salt.data()), static_cast<ULONG>(salt.size()),
        iterations, out.data(), static_cast<ULONG>(out.size()), 0);
    BCryptCloseAlgorithmProvider(alg, 0);
    return BCRYPT_SUCCESS(status);
}
#else
// Trusted-peer passwords are only supported on Windows (bcrypt). Elsewhere no
// hash can be made or checked, so trust login always fails closed.
bool RandomBytes(std::vector<uint8_t>&, size_t) { return false; }
bool DerivePbkdf2(const std::string&, const std::vector<uint8_t>&, uint32_t,
                  std::vector<uint8_t>&) {
    return false;
}
#endif

} // namespace

std::vector<TrustedPeer> TrustedPeersFromJson(const nlohmann::json& chat) {
    std::vector<TrustedPeer> peers;
    if (!chat.is_object() || !chat.contains("trusted_peers") || !chat["trusted_peers"].is_array()) {
        return peers;
    }
    for (const auto& item : chat["trusted_peers"]) {
        if (!item.is_object()) continue;
        TrustedPeer p;
        p.name = item.value("name", std::string());
        p.address = item.value("address", std::string());
        p.enabled = item.value("enabled", true);
        p.iterations = item.value("iterations", 0u);
        p.saltHex = item.value("salt", std::string());
        p.hashHex = item.value("hash", std::string());
        if (p.name.empty() || p.iterations == 0 || p.saltHex.empty() || p.hashHex.empty()) continue;
        peers.push_back(p);
    }
    return peers;
}

nlohmann::json TrustedPeersToJson(const std::vector<TrustedPeer>& peers) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& p : peers) {
        out.push_back({
            {"name", p.name},
            {"address", p.address},
            {"enabled", p.enabled},
            {"iterations", p.iterations},
            {"salt", p.saltHex},
            {"hash", p.hashHex},
        });
    }
    return out;
}

bool MakeTrustedPeer(const std::string& rawName, const std::string& rawAddress,
                     const std::string& password, TrustedPeer& outPeer, std::string& outError) {
    outError.clear();
    const std::string name = Trim(rawName);
    const std::string address = Trim(rawAddress);
    if (name.empty()) {
        outError = "name is required";
        return false;
    }
    if (name.size() > kMaxNameBytes || HasControlChar(name)) {
        outError = "name must be at most 64 bytes without control characters";
        return false;
    }
    if (address.size() > kMaxAddressBytes || HasControlChar(address)) {
        outError = "address must be at most 256 bytes without control characters";
        return false;
    }
    if (password.size() < kMinPasswordBytes || password.size() > kMaxPasswordBytes) {
        outError = "password must be 4 to 256 bytes";
        return false;
    }

    std::vector<uint8_t> salt;
    std::vector<uint8_t> hash;
    if (!RandomBytes(salt, kSaltBytes) ||
        !DerivePbkdf2(password, salt, kIterations, hash)) {
        outError = "could not derive the password hash";
        return false;
    }

    outPeer = TrustedPeer{};
    outPeer.name = name;
    outPeer.address = address;
    outPeer.enabled = true;
    outPeer.iterations = kIterations;
    outPeer.saltHex = ToHex(salt);
    outPeer.hashHex = ToHex(hash);
    return true;
}

void UpsertTrustedPeer(std::vector<TrustedPeer>& peers, const TrustedPeer& peer) {
    for (auto& existing : peers) {
        if (existing.name == peer.name) {
            existing = peer;
            return;
        }
    }
    peers.push_back(peer);
}

bool VerifyTrustedPassword(const TrustedPeer& peer, const std::string& password) {
    if (!peer.enabled || peer.iterations == 0) return false;
    if (password.size() < kMinPasswordBytes || password.size() > kMaxPasswordBytes) return false;

    std::vector<uint8_t> salt;
    std::vector<uint8_t> expected;
    if (!FromHex(peer.saltHex, salt) || !FromHex(peer.hashHex, expected)) return false;
    if (expected.size() != kHashBytes) return false;

    std::vector<uint8_t> actual;
    if (!DerivePbkdf2(password, salt, peer.iterations, actual)) return false;

    // Constant-time comparison: no early exit on the first differing byte.
    uint8_t diff = 0;
    for (size_t i = 0; i < kHashBytes; ++i) diff |= static_cast<uint8_t>(actual[i] ^ expected[i]);
    return diff == 0;
}

} // namespace pc
