// Headless test for the Chat trust list (src/trusted_peers.cpp).
// Checks password hashing, verification, disabled entries, the JSON round trip,
// replacement by name and rejection of malformed entries.

#include "trusted_peers.h"

#include <cstdio>
#include <string>
#include <vector>

using pc::MakeTrustedPeer;
using pc::TrustedPeer;
using pc::TrustedPeersFromJson;
using pc::TrustedPeersToJson;
using pc::UpsertTrustedPeer;
using pc::VerifyTrustedPassword;

static int g_failures = 0;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
            ++g_failures;                                                             \
        }                                                                             \
    } while (0)

int main() {
    std::string err;
    TrustedPeer peer;

    // Validation: empty name, too-short password.
    CHECK(!MakeTrustedPeer("", "", "secret1", peer, err));
    CHECK(!MakeTrustedPeer("buildbox", "", "abc", peer, err));

    // Creation: name trimmed, hash and salt stored as hex, plaintext absent.
    CHECK(MakeTrustedPeer("  buildbox  ", "192.168.1.20", "secret1", peer, err));
    CHECK(peer.name == "buildbox");
    CHECK(peer.address == "192.168.1.20");
    CHECK(peer.enabled);
    CHECK(peer.hashHex.size() == 64);
    CHECK(peer.saltHex.size() == 32);
    CHECK(peer.hashHex.find("secret1") == std::string::npos);

    // Verification: right password passes, wrong one fails.
    CHECK(VerifyTrustedPassword(peer, "secret1"));
    CHECK(!VerifyTrustedPassword(peer, "secret2"));
    CHECK(!VerifyTrustedPassword(peer, ""));

    // A disabled entry never verifies.
    TrustedPeer disabled = peer;
    disabled.enabled = false;
    CHECK(!VerifyTrustedPassword(disabled, "secret1"));

    // Same password, new salt: different hash.
    TrustedPeer a, b;
    CHECK(MakeTrustedPeer("a", "", "samepass", a, err));
    CHECK(MakeTrustedPeer("b", "", "samepass", b, err));
    CHECK(a.hashHex != b.hashHex);

    // JSON round trip keeps verification working.
    nlohmann::json chat = nlohmann::json::object();
    chat["trusted_peers"] = TrustedPeersToJson({peer, disabled});
    const std::vector<TrustedPeer> back = TrustedPeersFromJson(chat);
    CHECK(back.size() == 2);
    CHECK(!back.empty() && back[0].name == "buildbox");
    CHECK(!back.empty() && VerifyTrustedPassword(back[0], "secret1"));
    CHECK(back.size() == 2 && !back[1].enabled);

    // Upsert: the same name is replaced, not duplicated.
    std::vector<TrustedPeer> list;
    UpsertTrustedPeer(list, peer);
    TrustedPeer replacement;
    CHECK(MakeTrustedPeer("buildbox", "10.0.0.1", "newpass", replacement, err));
    UpsertTrustedPeer(list, replacement);
    CHECK(list.size() == 1);
    CHECK(list.size() == 1 && list[0].address == "10.0.0.1");
    CHECK(list.size() == 1 && VerifyTrustedPassword(list[0], "newpass"));
    CHECK(list.size() == 1 && !VerifyTrustedPassword(list[0], "secret1"));

    // Malformed entries are skipped, not fatal.
    nlohmann::json bad = nlohmann::json::object();
    bad["trusted_peers"] = nlohmann::json::array();
    bad["trusted_peers"].push_back({{"name", "no-salt"}});
    bad["trusted_peers"].push_back(5);
    CHECK(TrustedPeersFromJson(bad).empty());
    CHECK(TrustedPeersFromJson(nlohmann::json::object()).empty());

    if (g_failures == 0) {
        std::printf("trusted_peers_smoke: OK\n");
        return 0;
    }
    std::printf("trusted_peers_smoke: %d failure(s)\n", g_failures);
    return 1;
}
