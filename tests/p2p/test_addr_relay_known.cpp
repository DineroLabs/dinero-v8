// An address the node already knows must not be saved or relayed again.
//
// remember_peer_address() reported every address as new, so each addr/addrv2
// message rewrote peers.dat and was relayed to two outbound peers. Fleet nodes
// bounced the same few addresses back and forth (~65 addrv2/s observed on TX,
// 2026-10-03); the queued gossip held up block replies on every peer thread.
#include "p2p_manager.h"
#include "p2p/addr_v2.h"
#include "p2p/addrman.h"
#include <sstream>
#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <unistd.h>

namespace {
P2PMessage AddrFor(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    dinero::p2p::AddrV2Entry entry{};
    entry.net = dinero::p2p::NetworkType::IPV4;
    entry.addr = {a, b, c, d};
    entry.port = 20999;
    return P2PMessage::create_addrv2({entry});
}

std::filesystem::path FreshPeersFile() {
    auto path = std::filesystem::temp_directory_path() /
                ("addr-relay-known-" + std::to_string(::getpid()) + ".dat");
    std::filesystem::remove(path);
    return path;
}
}  // namespace

TEST(AddrRelayKnown, KnownAddressIsNotSavedAgain) {
    const auto peers_file = FreshPeersFile();
    P2PManager manager(20999);
    manager.load_peers(peers_file.string());  // no file yet: just sets the path

    manager.handle_addrv2("198.51.100.7:40000", AddrFor(8, 8, 4, 4));
    ASSERT_TRUE(std::filesystem::exists(peers_file)) << "a new address must be saved";

    std::filesystem::remove(peers_file);
    manager.handle_addrv2("198.51.100.7:40000", AddrFor(8, 8, 4, 4));
    EXPECT_FALSE(std::filesystem::exists(peers_file))
        << "the same address again must not count as new";

    manager.handle_addrv2("198.51.100.7:40000", AddrFor(1, 1, 1, 1));
    EXPECT_TRUE(std::filesystem::exists(peers_file)) << "a different address is still new";
    std::filesystem::remove(peers_file);
}

TEST(AddrRelayKnown, LocalPortOverrideKeepsCanonicalPeersAfterRestart) {
    const auto path = FreshPeersFile();
    P2PManager first(39869);
    first.load_peers(path.string());
    first.handle_addrv2("198.51.100.7:40000", AddrFor(8, 8, 4, 4));
    ASSERT_TRUE(std::filesystem::exists(path));
    {
        std::ofstream out(path, std::ios::app);
        out << "9.9.9.9 54321 1\n";
    }
    P2PManager second(39870);
    second.load_peers(path.string());
    EXPECT_TRUE(second.get_anchor_nodes().empty());
    EXPECT_TRUE(second.get_seed_nodes().empty());
    second.save_peers_with_seeds(path.string());
    std::ifstream in(path);
    const std::string saved((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_NE(saved.find("8.8.4.4 20999 "), std::string::npos);
    EXPECT_EQ(saved.find("9.9.9.9"), std::string::npos);
    std::filesystem::remove(path);
}

namespace {
using dinero::p2p::AddressManager;
using dinero::p2p::NetworkAddress;
using Clock = std::chrono::system_clock;

class LocalPeerHistory : public testing::Test {
protected:
    const std::filesystem::path path = FreshPeersFile();
    const std::string history = path.string() + ".history";
    const NetworkAddress addr{"8.8.4.4", 20999, 1, Clock::now()};
    const std::string key = addr.toString();
    const std::string identity = std::string(40, '1');

    void SetUp() override {
        std::filesystem::remove(history);
        std::ofstream(path) << "# DINERO_PEERS_V1\n8.8.4.4 20999 1\n";
    }
    void TearDown() override {
        std::filesystem::remove(path);
        std::filesystem::remove(history);
    }
    void install(P2PManager& p2p, bool outbound, uint64_t session, bool proven = true) {
        std::array<uint8_t,20> id{};
        id.fill(0x11);
        p2p.test_install_connected_direct_peer(key, -1, outbound, proven, id);
        p2p.test_set_peer_endpoint(key, addr.ip, addr.port);
        if (proven) p2p.test_set_peer_proven_identity(key, id, {}, session);
        p2p.test_set_release_capability(key, true, true);
    }
};

TEST_F(LocalPeerHistory, RestartKeepsSuccessAndLocalProofWithoutCreatingSeed) {
    {
        AddressManager book;
        P2PManager p2p(20999);
        p2p.set_address_manager(&book);
        p2p.load_peers(path.string());
        book.markAttempt(addr, false);
        book.markGood(addr, identity);
        install(p2p, true, 42);
        ASSERT_TRUE(p2p.record_verified_proof(key, 42, 600));
        EXPECT_GT(p2p.proof_preference(key), 1.24);
        EXPECT_LE(p2p.proof_preference(key), 1.25);
        p2p.save_peers_with_seeds(path.string());
    }
    ASSERT_TRUE(std::filesystem::exists(history));
    const auto perms = std::filesystem::status(history).permissions();
    EXPECT_EQ(perms & (std::filesystem::perms::group_all | std::filesystem::perms::others_all),
              std::filesystem::perms::none);
    std::ifstream portable(path);
    const std::string contents((std::istreambuf_iterator<char>(portable)), {});
    EXPECT_EQ(contents.find(identity), std::string::npos);
    EXPECT_EQ(contents.find("LOCAL_PEER_HISTORY"), std::string::npos);

    AddressManager restored;
    P2PManager second(20999);
    second.set_address_manager(&restored);
    second.load_peers(path.string());
    EXPECT_TRUE(second.get_anchor_nodes().empty());
    EXPECT_TRUE(second.get_seed_nodes().empty());
    EXPECT_EQ(restored.getStats().tried_addresses, 1u);
    EXPECT_DOUBLE_EQ(restored.getStats().avg_success_rate, 0.5);
    EXPECT_GT(restored.proofPreference(addr), 1.24);
    const auto picked = restored.getAddresses(1);
    ASSERT_EQ(picked.size(), 1u);
    EXPECT_EQ(picked[0].toString(), key);
    restored.markGood(addr, identity);
    EXPECT_FALSE(restored.recordVerifiedProof(addr, identity, 600));
    EXPECT_TRUE(restored.recordVerifiedProof(addr, identity, 601));
    EXPECT_NEAR(restored.getStats().avg_success_rate, 2.0 / 3.0, 1e-9);

    std::filesystem::remove(history);
    AddressManager imported;
    P2PManager third(20999);
    third.set_address_manager(&imported);
    third.load_peers(path.string());
    EXPECT_EQ(imported.getStats().new_addresses, 1u);
    EXPECT_EQ(imported.getStats().tried_addresses, 0u);
    EXPECT_EQ(imported.proofPreference(addr), 1.0);
}

TEST_F(LocalPeerHistory, OnlyMatchingDirectProvenSessionCanEarnCredit) {
    AddressManager book;
    P2PManager p2p(20999);
    p2p.set_address_manager(&book);
    p2p.load_peers(path.string());
    book.markGood(addr, identity);
    install(p2p, false, 42);
    EXPECT_FALSE(p2p.record_verified_proof(key, 42, 1));
    install(p2p, true, 42, false);
    EXPECT_FALSE(p2p.record_verified_proof(key, 42, 1));
    install(p2p, true, 43);
    EXPECT_FALSE(p2p.record_verified_proof(key, 42, 1));
    EXPECT_FALSE(p2p.record_verified_proof(key, 0, 1));
    EXPECT_FALSE(p2p.record_verified_proof(key, 43, 0));
    p2p.test_set_release_capability(key, true, false);
    EXPECT_FALSE(p2p.record_verified_proof(key, 43, 5));
    p2p.test_set_release_capability(key, true, true);
    EXPECT_EQ(p2p.proof_preference(key), 1.0);
    ASSERT_TRUE(p2p.record_verified_proof(key, 43, 5));
    EXPECT_FALSE(p2p.record_verified_proof(key, 43, 5));
    EXPECT_FALSE(p2p.record_verified_proof(key, 43, 4));
    EXPECT_LE(p2p.proof_preference(key), 1.25);
    p2p.test_set_peer_connected(key, false);
    EXPECT_FALSE(p2p.record_verified_proof(key, 43, 6));
    book.addAddress(addr, "gossip");
    EXPECT_GT(book.proofPreference(addr), 1.24);
    book.markGood(addr, std::string(40, '2'));
    EXPECT_EQ(book.proofPreference(addr), 1.0);
    EXPECT_FALSE(book.recordVerifiedProof(addr, identity, 6));
    book.markGood(addr);
    EXPECT_FALSE(book.recordVerifiedProof(addr, "", 6));
}

TEST_F(LocalPeerHistory, BadOrStaleRecordsCannotIntroduceOrPromoteContacts) {
    const auto now = Clock::to_time_t(Clock::now());
    const std::string stamp = std::to_string(now);
    const std::string valid = key + " 1 1 " + stamp + " - 0 0\n";
    const std::string header = "# DINERO_LOCAL_PEER_HISTORY_V1\n";
    const std::vector<std::string> bad{
        "# OTHER_FORMAT\n" + valid,
        header + "1.1.1.1:20999 1 1 " + stamp + " - 0 0\n",
        header + key + " 1 1 " + std::to_string(now - 31 * 86400) + " - 0 0\n",
        header + key + " 1 1 " + std::to_string(now + 3600) + " - 0 0\n",
        header + key + " 1 2 " + stamp + " - 0 0\n",
        header + key + " 1 1 " + stamp + " - 1 " + stamp + "\n",
        header + key + " 1 1 " + stamp + " " + identity + " -1 " + stamp + "\n",
        header + key + " 1 1 " + stamp + " - 0 0 extra\n",
        header + key + " 1 1",
        header + valid + std::string(1024 * 1024, 'a')
    };
    for (const auto& record : bad) {
        std::ofstream(history) << record;
        AddressManager book;
        P2PManager p2p(20999);
        p2p.set_address_manager(&book);
        p2p.load_peers(path.string());
        EXPECT_EQ(book.getStats().new_addresses, 1u);
        EXPECT_EQ(book.getStats().tried_addresses, 0u);
        EXPECT_DOUBLE_EQ(book.proofPreference(addr), 1.0);
    }
}

TEST_F(LocalPeerHistory, ProofPreferenceFadesAndDoesNotStackOrOverrideBans) {
    const auto now = Clock::now();
    dinero::p2p::AddressEntry entry;
    entry.last_proof_height = 12;
    entry.last_proof = now;
    EXPECT_DOUBLE_EQ(entry.proofPreference(now), 1.25);
    EXPECT_DOUBLE_EQ(entry.proofPreference(now + std::chrono::hours(84)), 1.125);
    EXPECT_DOUBLE_EQ(entry.proofPreference(now + std::chrono::hours(168)), 1.0);
    EXPECT_DOUBLE_EQ(entry.proofPreference(now - std::chrono::seconds(1)), 1.0);
    AddressManager book;
    book.addAddress(addr);
    book.markGood(addr, identity);
    ASSERT_TRUE(book.recordVerifiedProof(addr, identity, 12));
    ASSERT_TRUE(book.recordVerifiedProof(addr, identity, 13));
    EXPECT_LE(book.proofPreference(addr), 1.25);
    book.banAddress(addr, std::chrono::hours(1));
    EXPECT_FALSE(book.recordVerifiedProof(addr, identity, 14));
    EXPECT_DOUBLE_EQ(book.proofPreference(addr), 1.0);
    EXPECT_TRUE(book.getAddresses(1).empty());
    EXPECT_TRUE(book.getAdvertisableAddresses().empty());
    EXPECT_EQ(book.localHistory().find(key), std::string::npos);
}

TEST_F(LocalPeerHistory, RestoreRespectsSubnetLimitAndDropsExpiredProofOnly) {
    AddressManager book;
    std::stringstream saved;
    saved << "# DINERO_LOCAL_PEER_HISTORY_V1\n";
    const auto now = Clock::to_time_t(Clock::now());
    for (int i = 1; i <= 12; ++i) {
        auto candidate = addr;
        candidate.ip = "8.8.4." + std::to_string(i);
        book.addAddress(candidate);
        saved << candidate.toString() << " 4 3 " << now << ' ' << identity
              << " 5 " << (now - 8 * 86400) << '\n';
    }
    book.restoreLocalHistory(saved);
    EXPECT_EQ(book.getStats().tried_addresses, 8u);
    EXPECT_EQ(book.getStats().new_addresses, 4u);
    EXPECT_DOUBLE_EQ(book.getStats().avg_success_rate, 0.75);
    EXPECT_DOUBLE_EQ(book.proofPreference(addr), 1.0);
    EXPECT_EQ(book.getAddresses(10).size(), 1u);
    EXPECT_EQ(book.localHistory().find(identity), std::string::npos);
}

TEST_F(LocalPeerHistory, LongSessionStaysFreshWithoutInventingSuccesses) {
    const auto now = Clock::now();
    const auto old = Clock::to_time_t(now - std::chrono::hours(29 * 24));
    AddressManager book;
    book.addAddress(addr);
    book.recordConnectedActivity(key, now);
    EXPECT_EQ(book.getStats().tried_addresses, 0u);
    std::stringstream input;
    input << "# DINERO_LOCAL_PEER_HISTORY_V1\n" << key << " 4 3 " << old << " - 0 0\n";
    book.restoreLocalHistory(input);
    book.addAddress(addr, "re-advertised");
    EXPECT_NE(book.localHistory().find(std::to_string(old)), std::string::npos);
    book.recordConnectedActivity(key, now);
    book.recordConnectedActivity(key, now + std::chrono::hours(1));
    EXPECT_NE(book.localHistory().find(" 4 3 " + std::to_string(Clock::to_time_t(now)) + " - 0 0"),
              std::string::npos);
    EXPECT_DOUBLE_EQ(book.getStats().avg_success_rate, 0.75);
    EXPECT_DOUBLE_EQ(book.proofPreference(addr), 1.0);
}
}  // namespace
