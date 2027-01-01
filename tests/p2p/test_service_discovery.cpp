// Copyright (c) 2026 The Dinero Developers. Distributed under the MIT license.
#include "consensus/chainparams.h"
#include "daemon/node_identity.h"
#include "p2p/service_directory.h"
#include "p2p_manager.h"
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
using namespace dinero::p2p;
class ServiceDiscovery : public testing::Test {
  protected:
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("dinero-discovery-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const uint32_t now = static_cast<uint32_t>(std::time(nullptr));
    const uint32_t magic = dinero::Params().magic;
    ServiceSpec pool{ServiceKind::Pool, 4444, 150, std::string(64, 'a')};
    ServiceSpec tower{ServiceKind::Tower, 443, 0, std::string(64, 'b')};
    dinero::daemon::NodeIdentity id;
    void SetUp() override {
        std::filesystem::create_directories(path);
        ASSERT_TRUE(id.initialize(path.string()));
    }
    void TearDown() override {
        std::filesystem::remove_all(path);
    }
};
TEST_F(ServiceDiscovery, SignedFieldsDomainExpiryAndInvalidAddresses) {
    const auto packet = SignService(id, magic, pool, "8.8.4.4", now);
    ASSERT_FALSE(packet.empty());
    const auto ad = VerifyService(packet, magic, now);
    ASSERT_TRUE(ad);
    EXPECT_EQ(ad->node, id.get_node_id());
    EXPECT_EQ(ad->service.fee_bps, 150);
    EXPECT_EQ(ad->endpoint(), "8.8.4.4:4444");
    EXPECT_EQ(ad->service.key, pool.key);
    EXPECT_FALSE(VerifyService(packet, magic + 1, now));
    EXPECT_TRUE(VerifyService(packet, magic, now - 600));
    EXPECT_FALSE(VerifyService(packet, magic, now - 601));
    EXPECT_FALSE(VerifyService(packet, magic, now + kServiceTTL));
    for (size_t i = 0; i < packet.size(); ++i) {
        auto bad = packet;
        bad[i] ^= 1;
        EXPECT_FALSE(VerifyService(bad, magic, now)) << i;
        EXPECT_FALSE(VerifyService(std::span(packet).first(i), magic, now)) << i;
    }
    for (const auto ip :
         {"host.example", "192.168.4.1", "10.0.0.1", "172.23.1.1", "192.0.2.1", "127.0.0.1",
          "100.64.0.1", "0.0.0.0", "169.254.1.1", "198.18.0.2", "239.0.1.2", "::", "::1",
          "::ffff:8.8.8.8", "2001:db8::1", "fc00::1", "fe80::3", "2002:1122::3"}) {
        EXPECT_TRUE(SignService(id, magic, pool, ip, now).empty()) << ip;
    }
    tower.fee_bps = 1;
    EXPECT_FALSE(ValidService(tower));
    pool.fee_bps = 10001;
    EXPECT_FALSE(ValidService(pool));
    pool.fee_bps = 0;
    pool.port = 0;
    EXPECT_FALSE(ValidService(pool));
    EXPECT_FALSE(ServiceApproval::Parse(id.get_node_id() + ":" + std::string(64, '0')));
    EXPECT_FALSE(ServiceApproval::Parse(id.get_node_id() + ":" + std::string(64, 'Q')));
}
TEST_F(ServiceDiscovery, ConsistentListingTimes) {
    ServiceDirectory cache;
    const ServiceApproval approval{id.get_node_id(), pool.key};
    const auto packet = SignService(id, magic, pool, "8.8.4.4", now);
    ASSERT_TRUE(cache.Accept(packet, magic, now - 600));
    for (const auto t : {now - 601, now - 600, now, now + kServiceTTL - 1, now + kServiceTTL}) {
        const bool live = t >= now - 600 && t < now + kServiceTTL;
        EXPECT_EQ(cache.Resolve(pool.kind, approval, t).has_value(), live);
        EXPECT_EQ(!cache.List(t).empty(), live);
        EXPECT_EQ(!cache.Updates(0, t).empty(), live);
    }
}
TEST_F(ServiceDiscovery, RotateRemoteListingsWhileKeepingLocalRoles) {
    ServiceDirectory cache(5);
    dinero::daemon::NodeIdentity a, b, c;
    for (const auto name : {"a", "b", "c"}) std::filesystem::create_directories(path / name);
    ASSERT_TRUE(a.initialize((path / "a").string()));
    ASSERT_TRUE(b.initialize((path / "b").string()));
    ASSERT_TRUE(c.initialize((path / "c").string()));
    auto accept = [&](const auto &signer, const auto &service, const std::string &peer) {
        return cache.Accept(SignService(signer, magic, service, "8.8.4.4", now), magic, now,
                            peer.empty(), peer);
    };
    auto found = [&](const auto &signer, const auto &service) {
        return cache.Resolve(service.kind, {signer.get_node_id(), service.key}, now).has_value();
    };
    ASSERT_TRUE(accept(b, tower, "two"));
    ASSERT_TRUE(accept(a, pool, "one"));
    ASSERT_TRUE(accept(a, tower, "one"));
    ASSERT_TRUE(accept(b, pool, "two"));
    EXPECT_FALSE(found(a, pool));
    EXPECT_TRUE(found(b, tower));
    ASSERT_TRUE(accept(id, tower, ""));
    ASSERT_TRUE(accept(id, pool, ""));
    const auto cursor = cache.Updates(0, now).back().serial;
    ASSERT_TRUE(accept(c, tower, "three"));
    EXPECT_EQ(cache.List(now).size(), 5u);
    EXPECT_EQ(cache.Updates(cursor, now).size(), 1u);
    EXPECT_FALSE(found(b, tower));
    EXPECT_TRUE(found(a, tower));
    EXPECT_TRUE(found(b, pool));
    EXPECT_TRUE(found(c, tower));
    EXPECT_TRUE(found(id, tower));
    EXPECT_TRUE(found(id, pool));
}
TEST_F(ServiceDiscovery, TwoRolesMoveReplayAndReapproval) {
    ServiceDirectory cache;
    const auto first = SignService(id, magic, pool, "8.8.4.4", now);
    ASSERT_TRUE(cache.Accept(first, magic, now));
    EXPECT_FALSE(cache.Accept(first, magic, now));
    const auto approval = ServiceApproval::Parse(id.get_node_id() + ":" + pool.key);
    ASSERT_TRUE(approval);
    EXPECT_FALSE(cache.Resolve(ServiceKind::Tower, *approval, now));
    ASSERT_TRUE(cache.Accept(SignService(id, magic, tower, "8.8.4.4", now), magic, now));
    const auto entries = cache.Updates(0, now);
    ASSERT_EQ(entries.size(), 2u);
    ASSERT_TRUE(cache.Accept(SignService(id, magic, pool, "2606:4700::1", now + 1), magic, now + 1));
    EXPECT_FALSE(cache.Accept(first, magic, now + 1));
    auto moved = cache.Resolve(ServiceKind::Pool, *approval, now + 1);
    ASSERT_TRUE(moved);
    EXPECT_EQ(moved->endpoint(), "[2606:4700::1]:4444");
    EXPECT_EQ(cache.Updates(entries.back().serial, now + 1).size(), 1u);
    pool.key = std::string(64, 'c');
    ASSERT_TRUE(cache.Accept(SignService(id, magic, pool, "8.8.4.4", now + 2), magic, now + 2));
    EXPECT_FALSE(cache.Resolve(ServiceKind::Pool, *approval, now + 2));
    EXPECT_TRUE(cache.List(now + kServiceTTL + 2).empty());
    EXPECT_TRUE(cache.Updates(0, now + kServiceTTL + 2).empty());
    EXPECT_EQ(cache.Snapshot(now + kServiceTTL + 2, true),
              "{\"version\":1,\"network\":\"mainnet\",\"services\":[]}\n");
}
#ifndef _WIN32
TEST_F(ServiceDiscovery, CatchUpResumesWhenTheConnectionIsReady) {
    using namespace std::chrono_literals;
    const std::string key = "8.8.4.4:20999";
    const auto directory = std::make_shared<ServiceDirectory>();
    const auto packet = SignService(id, magic, tower, "8.8.4.4", now);
    ASSERT_TRUE(directory->Accept(packet, magic, now));
    int fd[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fd), 0);
    ASSERT_EQ(::fcntl(fd[0], F_SETFL, ::fcntl(fd[0], F_GETFL) | O_NONBLOCK), 0);
    P2PManager sender(20999), receiver(20999);
    sender.configure_service_discovery(directory, {}, "");
    sender.test_install_connected_direct_peer(key, fd[0], true, true, id.get_node_id_bytes());
    receiver.test_install_connected_direct_peer(key, fd[1], true, true, id.get_node_id_bytes());
    sender.test_set_release_capability(key, true, true);
    sender.test_set_peer_services(key, dinero::ServiceFlags::NODE_SERVICE_ADS);
    sender.test_set_send_limits(150ms, 1s);
    std::array<char, 8192> buffer{};
    while (::send(fd[0], buffer.data(), buffer.size(), 0) > 0) {}
    while (::send(fd[0], buffer.data(), 1, 0) > 0) {}
    sender.test_service_tick();
    EXPECT_FALSE(sender.send_would_wait(key));
    P2PMessage control{};
    control.command = "control";
    EXPECT_FALSE(sender.send_to_peer(key, control));
    EXPECT_TRUE(sender.send_would_wait(key));
    sender.test_set_send_limits(2500ms, 3s);
    const auto start = std::chrono::steady_clock::now();
    sender.test_service_tick();
    EXPECT_LT(std::chrono::steady_clock::now() - start, 1500ms);
    while (::recv(fd[1], buffer.data(), buffer.size(), MSG_DONTWAIT) > 0) {}
    ASSERT_TRUE(sender.send_to_peer(key, control));
    sender.test_service_tick();
    for (const auto expected : {"control", "control", "svcann"}) {
        const auto msg = receiver.test_receive_peer_message(key, 500ms);
        ASSERT_TRUE(msg);
        EXPECT_EQ(msg->command, expected);
        if (msg->command == "svcann") EXPECT_EQ(msg->payload, packet);
    }
    sender.test_service_tick();
    EXPECT_LT(::recv(fd[1], buffer.data(), 1, MSG_DONTWAIT | MSG_PEEK), 0);
    sender.test_cleanup_peer(key);
    receiver.test_cleanup_peer(key);
}
TEST_F(ServiceDiscovery, AuthenticatedNegotiationGossipOnceAndPrivateSnapshot) {
    const std::string key = "8.8.4.4:20999";
    auto relay = std::make_shared<ServiceDirectory>(), receiver = std::make_shared<ServiceDirectory>();
    const auto file = (path / "directory.json").string();
    int fds[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    P2PManager middle(20999), end(20999);
    middle.configure_service_discovery(relay, {}, file);
    end.configure_service_discovery(receiver, {}, "");
    const auto install = [&](P2PManager &m, int fd, bool proven, bool capable) {
        m.test_install_connected_direct_peer(key, fd, true, proven, id.get_node_id_bytes());
        m.test_set_release_capability(key, true, true);
        m.test_set_peer_services(key, capable ? dinero::ServiceFlags::NODE_SERVICE_ADS : 0);
    };
    P2PMessage msg{};
    msg.command = "svcann";
    msg.payload = SignService(id, magic, pool, "8.8.4.4", now);
    install(middle, -1, true, false);
    middle.test_process_message(key, msg);
    install(middle, -1, false, true);
    middle.test_process_message(key, msg);
    EXPECT_TRUE(relay->List(now).empty());
    install(middle, fds[0], true, true);
    install(end, fds[1], true, true);
    middle.test_process_message(key, msg);
    middle.test_process_message(key, msg);
    ASSERT_EQ(relay->List(now).size(), 1u);
    middle.test_set_peer_services(key, 0);
    middle.test_service_tick();
    char byte;
    EXPECT_LT(::recv(fds[1], &byte, 1, MSG_DONTWAIT | MSG_PEEK), 0);
    middle.test_set_peer_services(key, dinero::ServiceFlags::NODE_SERVICE_ADS);
    middle.test_service_tick();
    auto packet = end.test_receive_peer_message(key, std::chrono::milliseconds(300));
    ASSERT_TRUE(packet);
    ASSERT_EQ(packet->command, "svcann");
    EXPECT_EQ(packet->payload, msg.payload);
    end.test_process_message(key, *packet);
    EXPECT_EQ(receiver->List(now).size(), 1u);
    middle.test_service_tick();
    EXPECT_LT(::recv(fds[1], &byte, 1, MSG_DONTWAIT | MSG_PEEK), 0);
    struct stat metadata{};
    ASSERT_EQ(::stat(file.c_str(), &metadata), 0);
    EXPECT_EQ(metadata.st_mode & 0077, 0);
    std::ifstream in(file);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}),
              receiver->Snapshot(now, dinero::Params().name == "mainnet"));
    middle.test_cleanup_peer(key);
    end.test_cleanup_peer(key);
}
#endif
} // namespace
