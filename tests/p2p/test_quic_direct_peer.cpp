// Direct-QUIC peers: a normal P2P peer whose transport is a QuicSession on a
// real UDP path instead of a TCP socket. These cases drive two real
// P2PManagers through the full version/verack + dineroid handshake over QUIC.

#include "p2p_manager.h"
#include "daemon/node_identity.h"
#include "network/quic_endpoint.h"
#include "network/quic_session.h"
#include "network/relay_tls_keypair.h"
#include "network/types.h"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>

#ifndef _WIN32
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using dinero::network::QuicSession;
using dinero::network::QuicSessionOptions;
using dinero::network::UdpAddr;

QuicSessionOptions P2pOpts() {
    static std::string cert, key;
    static std::once_flag once;
    std::call_once(once, [] { ASSERT_TRUE(dinero::network::GenerateRelayTlsKeypair(&cert, &key, nullptr)); });
    QuicSessionOptions o;
    o.alpn = "dinero-p2p/1";
    o.certificate_pem = cert;
    o.private_key_pem = key;
    return o;
}

UdpAddr Loopback(uint16_t port) {
    const uint8_t ip[4] = {127, 0, 0, 1};
    return UdpAddr::FromIPv4(ip, port);
}

// Two shared sessions whose writers feed each other (no sockets).
struct SharedLoopback {
    struct Route { std::mutex mu; QuicSession* a{nullptr}; QuicSession* b{nullptr}; };
    std::shared_ptr<Route> route = std::make_shared<Route>();
    std::shared_ptr<QuicSession> client, server;
    SharedLoopback() {
        client = std::make_shared<QuicSession>([r = route](std::vector<uint8_t> x) {
            std::lock_guard<std::mutex> l(r->mu); if (r->b) r->b->EnqueueIncomingPacket(std::move(x)); });
        server = std::make_shared<QuicSession>([r = route](std::vector<uint8_t> x) {
            std::lock_guard<std::mutex> l(r->mu); if (r->a) r->a->EnqueueIncomingPacket(std::move(x)); });
        std::lock_guard<std::mutex> l(route->mu);
        route->a = client.get();
        route->b = server.get();
    }
    void Disconnect() { std::lock_guard<std::mutex> l(route->mu); route->a = route->b = nullptr; }
};

struct Node {
    std::filesystem::path dir;
    std::unique_ptr<P2PManager> mgr;
    explicit Node(const char* name) {
        dir = std::filesystem::temp_directory_path() / ("quic-direct-" + std::string(name) + "-" +
              std::to_string(::getpid()));
        std::filesystem::create_directories(dir);
        mgr = std::make_unique<P2PManager>(0);
        auto id = std::make_shared<dinero::daemon::NodeIdentity>();
        EXPECT_TRUE(id->initialize(dir.string()));
        mgr->set_node_identity(id);
        mgr->set_service_flags_provider([] {
            return dinero::ServiceFlags::NODE_NETWORK | dinero::ServiceFlags::NODE_DINERO_V2 |
                   dinero::ServiceFlags::NODE_COMPACT_TIMING_V1;
        });
        mgr->set_height_provider([] { return 10u; });
    }
    ~Node() {
        mgr->test_set_running(true);
        mgr->stop();
        mgr.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

// This regression stages a real accepted POSIX socket at the handler-start
// fence. Windows QUIC builds still compile the rest of this test target.
#ifndef _WIN32
class PausedAcceptedTcp {
public:
    explicit PausedAcceptedTcp(P2PManager& manager) : manager_(manager) {
        int fds[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
            throw std::runtime_error("socketpair failed");
        }
        remote_fd_ = fds[1];
        manager_.test_set_before_peer_handler_start([this](int) {
            std::unique_lock<std::mutex> lock(mutex_);
            entered_ = true;
            cv_.notify_all();
            cv_.wait(lock, [this] { return released_; });
        });
        worker_ = std::thread([this, fd = fds[0]] {
            manager_.test_handle_incoming_connection(fd, "198.51.100.1");
        });
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, std::chrono::seconds(2), [this] { return entered_; });
    }

    PausedAcceptedTcp(const PausedAcceptedTcp&) = delete;
    PausedAcceptedTcp& operator=(const PausedAcceptedTcp&) = delete;

    ~PausedAcceptedTcp() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            released_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
        manager_.test_set_before_peer_handler_start({});
        ::close(remote_fd_);
    }

    bool entered() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return entered_;
    }

private:
    P2PManager& manager_;
    int remote_fd_{-1};
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool entered_{false};
    bool released_{false};
    std::thread worker_;
};
#endif

std::string Hex(const std::array<uint8_t, 20>& id) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (auto b : id) { s += d[b >> 4]; s += d[b & 15]; }
    return s;
}

bool WaitConnected(P2PManager& m, const std::string& key, int seconds = 10) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < deadline) {
        if (auto* p = m.get_peer_info(key); p && p->is_connected && p->identity_proven) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

}  // namespace

TEST(QuicDirectPeer, TwoManagersHandshakeOverQuicPair) {
    Node a("a"), b("b");
    SharedLoopback link;
    const auto a_addr = Loopback(23001), b_addr = Loopback(23002);
    ASSERT_TRUE(link.server->StartServer(b_addr, a_addr, P2pOpts()));
    ASSERT_TRUE(link.client->StartClient(a_addr, b_addr, P2pOpts()));

    const auto key_on_a = a.mgr->install_direct_quic_peer(link.client, b_addr, /*outbound=*/true);
    const auto key_on_b = b.mgr->install_direct_quic_peer(link.server, a_addr, /*outbound=*/false);
    EXPECT_EQ(key_on_a, "127.0.0.1:23002");
    EXPECT_EQ(key_on_b, "127.0.0.1:23001");

    ASSERT_TRUE(WaitConnected(*a.mgr, key_on_a)) << "A never completed the QUIC peer handshake";
    ASSERT_TRUE(WaitConnected(*b.mgr, key_on_b)) << "B never completed the QUIC peer handshake";
    EXPECT_EQ(Hex(a.mgr->get_peer_info(key_on_a)->their_node_id), b.mgr->get_local_node_id_hex());
    EXPECT_EQ(Hex(b.mgr->get_peer_info(key_on_b)->their_node_id), a.mgr->get_local_node_id_hex());
    EXPECT_TRUE(a.mgr->get_peer_info(key_on_a)->quic_direct);
    EXPECT_TRUE(a.mgr->get_peer_info(key_on_a)->is_outbound);
    EXPECT_FALSE(b.mgr->get_peer_info(key_on_b)->is_outbound);

    // After the handshake, ordinary messages flow through send_to_peer: an
    // unknown command reaches B's pass-through handler.
    std::mutex mu;
    std::string got_from;
    b.mgr->set_message_handler([&](const std::string& peer, const P2PMessage& m) {
        if (m.command == "quictest") { std::lock_guard<std::mutex> l(mu); got_from = peer; }
    });
    P2PMessage probe;
    probe.command = "quictest";
    probe.payload = {1, 2, 3};
    ASSERT_TRUE(a.mgr->send_to_peer(key_on_a, probe));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        { std::lock_guard<std::mutex> l(mu); if (!got_from.empty()) break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::lock_guard<std::mutex> l(mu);
    EXPECT_EQ(got_from, key_on_b);
    link.Disconnect();
}

// stop() must wake a QUIC peer's handler, which sleeps on its inbox (not a
// socket), or daemon shutdown waits out the 10 s idle receive per QUIC peer.
TEST(QuicDirectPeer, StopDoesNotWaitOnIdleQuicPeer) {
    Node a("stop-a"), b("stop-b");
    SharedLoopback link;
    const auto a_addr = Loopback(23011), b_addr = Loopback(23012);
    ASSERT_TRUE(link.server->StartServer(b_addr, a_addr, P2pOpts()));
    ASSERT_TRUE(link.client->StartClient(a_addr, b_addr, P2pOpts()));
    const auto key_on_a = a.mgr->install_direct_quic_peer(link.client, b_addr, true);
    const auto key_on_b = b.mgr->install_direct_quic_peer(link.server, a_addr, false);
    ASSERT_TRUE(WaitConnected(*a.mgr, key_on_a));
    ASSERT_TRUE(WaitConnected(*b.mgr, key_on_b));

    a.mgr->test_set_running(true);
    const auto start = std::chrono::steady_clock::now();
    a.mgr->stop();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, std::chrono::seconds(3))
        << "stop() took " << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
        << " ms with one idle QUIC peer";
    link.Disconnect();
}

// ---- Task 4: real UDP dial/accept through each manager's QuicEndpoint ----

namespace {

std::string LoopKey(uint16_t port) { return "127.0.0.1:" + std::to_string(port); }

size_t PeerCount(P2PManager& m) {
    size_t n = 0;
    for (const auto& p : m.get_connected_peers()) if (p.is_connected) ++n;
    return n;
}

}  // namespace

TEST(QuicPeer, DialOverRealUdpReachesConnected) {
    Node a("dial-a"), b("dial-b");
    ASSERT_TRUE(a.mgr->start_quic_endpoint(0));
    ASSERT_TRUE(b.mgr->start_quic_endpoint(0));
    const uint16_t ap = a.mgr->quic_endpoint()->Port(), bp = b.mgr->quic_endpoint()->Port();
    ASSERT_TRUE(a.mgr->connect_to_peer_quic("127.0.0.1", bp));
    ASSERT_TRUE(WaitConnected(*a.mgr, LoopKey(bp)));
    ASSERT_TRUE(WaitConnected(*b.mgr, LoopKey(ap)));
    EXPECT_TRUE(a.mgr->get_peer_info(LoopKey(bp))->is_outbound);
    EXPECT_FALSE(b.mgr->get_peer_info(LoopKey(ap))->is_outbound);
    EXPECT_TRUE(b.mgr->get_peer_info(LoopKey(ap))->quic_direct);
}

TEST(QuicPeer, DuplicateTransportToSameAddressIsRejected) {
    Node a("dup-a"), b("dup-b");
    ASSERT_TRUE(a.mgr->start_quic_endpoint(0));
    ASSERT_TRUE(b.mgr->start_quic_endpoint(0));
    const uint16_t ap = a.mgr->quic_endpoint()->Port(), bp = b.mgr->quic_endpoint()->Port();

    // Dial side: an existing (TCP) peer at ip:port means no second session.
    a.mgr->test_install_connected_direct_peer(LoopKey(bp), -1, true, false, {});
    EXPECT_FALSE(a.mgr->connect_to_peer_quic("127.0.0.1", bp));
    a.mgr->test_cleanup_peer(LoopKey(bp));

    // Accept side: B already has a peer at A's address, so B refuses A's Initial.
    b.mgr->test_install_connected_direct_peer(LoopKey(ap), -1, false, false, {});
    ASSERT_TRUE(a.mgr->connect_to_peer_quic("127.0.0.1", bp));
    EXPECT_FALSE(WaitConnected(*a.mgr, LoopKey(bp), 5));
    EXPECT_EQ(b.mgr->quic_endpoint()->SessionCount(), 0u);
}

TEST(QuicPeer, InboundLimitAppliesToQuic) {
    Node a1("lim-a1"), a2("lim-a2"), b("lim-b");
    b.mgr->test_set_inbound_limits(/*total=*/1, /*per_ip=*/12);
    ASSERT_TRUE(a1.mgr->start_quic_endpoint(0));
    ASSERT_TRUE(a2.mgr->start_quic_endpoint(0));
    ASSERT_TRUE(b.mgr->start_quic_endpoint(0));
    const uint16_t bp = b.mgr->quic_endpoint()->Port();
    ASSERT_TRUE(a1.mgr->connect_to_peer_quic("127.0.0.1", bp));
    ASSERT_TRUE(WaitConnected(*a1.mgr, LoopKey(bp)));
    ASSERT_TRUE(a2.mgr->connect_to_peer_quic("127.0.0.1", bp));
    EXPECT_FALSE(WaitConnected(*a2.mgr, LoopKey(bp), 5)) << "second inbound QUIC peer exceeded cap 1";
    EXPECT_EQ(PeerCount(*b.mgr), 1u);
}

#ifndef _WIN32
TEST(QuicPeer, PendingTcpAcceptBlocksDirectQuicInstall) {
    Node node("pending-tcp");
    node.mgr->set_max_total_connections(1);
    {
        PausedAcceptedTcp pending(*node.mgr);
        ASSERT_TRUE(pending.entered());
        EXPECT_FALSE(node.mgr->test_inbound_slot_available("203.0.113.8"));
        auto session = std::make_shared<QuicSession>([](std::vector<uint8_t>) {});
        EXPECT_TRUE(node.mgr->install_direct_quic_peer(
            session, Loopback(23042), /*outbound=*/false).empty());
        EXPECT_EQ(node.mgr->get_peer_info("127.0.0.1:23042"), nullptr);
    }
}
#endif

// A direct peer keeps its address when it comes back. Its earlier connection
// ends with a clean-up by address, so that has to be over first.
TEST(QuicPeer, AddressIsFreeOnlyWhenThePreviousConnectionIsOver) {
    std::mutex mutex;
    std::condition_variable changed;
    bool held = false, released = false;
    Node a("again-a"), b("again-b");
    const auto ending = std::this_thread::get_id();
    a.mgr->set_peer_disconnected_handler([&](const std::string&) {
        if (std::this_thread::get_id() == ending) return;
        std::unique_lock<std::mutex> lock(mutex);
        held = true;
        changed.notify_all();
        changed.wait_for(lock, std::chrono::seconds(20), [&] { return released; });
    });
    ASSERT_TRUE(a.mgr->start_quic_endpoint(0));
    ASSERT_TRUE(b.mgr->start_quic_endpoint(0));
    const uint16_t ap = a.mgr->quic_endpoint()->Port(), bp = b.mgr->quic_endpoint()->Port();
    ASSERT_TRUE(a.mgr->connect_to_peer_quic("127.0.0.1", bp));
    ASSERT_TRUE(WaitConnected(*a.mgr, LoopKey(bp)));
    ASSERT_TRUE(WaitConnected(*b.mgr, LoopKey(ap)));

    a.mgr->disconnect_peer(LoopKey(bp));
    {
        std::unique_lock<std::mutex> lock(mutex);
        ASSERT_TRUE(changed.wait_for(lock, std::chrono::seconds(12), [&] { return held; }));
    }
    EXPECT_FALSE(a.mgr->connect_to_peer_quic("127.0.0.1", bp))
        << "a new connection was started before the old one was over";
    {
        std::lock_guard<std::mutex> lock(mutex);
        released = true;
        changed.notify_all();
    }

    bool again = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!again && std::chrono::steady_clock::now() < deadline) {
        a.mgr->connect_to_peer_quic("127.0.0.1", bp);
        again = WaitConnected(*a.mgr, LoopKey(bp), 1);
    }
    ASSERT_TRUE(again) << "the peer could not be connected again";
    std::this_thread::sleep_for(std::chrono::seconds(1));
    EXPECT_TRUE(WaitConnected(*a.mgr, LoopKey(bp), 1));
    EXPECT_TRUE(WaitConnected(*b.mgr, LoopKey(ap), 1));
}

TEST(QuicPeer, BannedIpCannotConnectOverQuic) {
    Node a("ban-a"), b("ban-b");
    ASSERT_TRUE(a.mgr->start_quic_endpoint(0));
    ASSERT_TRUE(b.mgr->start_quic_endpoint(0));
    ASSERT_TRUE(b.mgr->ban_peer("127.0.0.1", std::chrono::seconds(600)));
    const uint16_t bp = b.mgr->quic_endpoint()->Port();
    ASSERT_TRUE(a.mgr->connect_to_peer_quic("127.0.0.1", bp));
    EXPECT_FALSE(WaitConnected(*a.mgr, LoopKey(bp), 5));
    EXPECT_EQ(b.mgr->quic_endpoint()->SessionCount(), 0u);
}

// A peer that vanishes without a CONNECTION_CLOSE (sleep, NAT drop) must be
// noticed by QUIC's idle timeout and cleaned up, freeing its slot.
TEST(QuicPeer, SilentRemoteIsReapedAndSlotFreed) {
    Node a("silent-a"), b("silent-b");
    ASSERT_TRUE(a.mgr->start_quic_endpoint(0));
    ASSERT_TRUE(b.mgr->start_quic_endpoint(0));
    const uint16_t ap = a.mgr->quic_endpoint()->Port(), bp = b.mgr->quic_endpoint()->Port();
    ASSERT_TRUE(a.mgr->connect_to_peer_quic("127.0.0.1", bp));
    ASSERT_TRUE(WaitConnected(*b.mgr, LoopKey(ap)));

    a.mgr->quic_endpoint()->SilenceForTest();  // drop everything A sends: B hears nothing more

    // Worst case is keep-alive (20 s) + idle timeout (60 s): QUIC restarts the
    // idle timer on the first ack-eliciting packet sent after the last receipt.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
    while (std::chrono::steady_clock::now() < deadline) {
        auto* p = b.mgr->get_peer_info(LoopKey(ap));
        if ((!p || !p->is_connected) && b.mgr->quic_endpoint()->SessionCount() == 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    auto* p = b.mgr->get_peer_info(LoopKey(ap));
    std::string state = "peer gone";
    if (p && p->relay_quic_session) {
        state = std::string("session active=") + (p->relay_quic_session->active() ? "1" : "0") +
                " ready=" + (p->relay_quic_session->handshake_ready() ? "1" : "0") +
                " err=" + p->relay_quic_session->last_error();
    }
    EXPECT_TRUE(!p || !p->is_connected) << "vanished QUIC peer still connected after 90 s; " << state;
    EXPECT_EQ(b.mgr->quic_endpoint()->SessionCount(), 0u) << "endpoint still routes to the dead session";
}

// ---- Task 5: transport visibility, service bit, config ----

#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>

namespace {
uint16_t FreeTcpUdpPort() {
    for (int attempt = 0; attempt < 20; ++attempt) {
        int t = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(t, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        socklen_t len = sizeof(a); ::getsockname(t, reinterpret_cast<sockaddr*>(&a), &len);
        const uint16_t port = ntohs(a.sin_port);
        ::close(t);
        int u = ::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in b{}; b.sin_family = AF_INET; b.sin_port = htons(port); b.sin_addr.s_addr = htonl(INADDR_ANY);
        const bool udp_free = ::bind(u, reinterpret_cast<sockaddr*>(&b), sizeof(b)) == 0;
        ::close(u);
        if (udp_free) return port;
    }
    return 0;
}
bool UdpPortFree(uint16_t port) {
    int u = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in b{}; b.sin_family = AF_INET; b.sin_port = htons(port); b.sin_addr.s_addr = htonl(INADDR_ANY);
    const bool ok = ::bind(u, reinterpret_cast<sockaddr*>(&b), sizeof(b)) == 0;
    ::close(u);
    return ok;
}
}  // namespace

TEST(PeerJson, TransportFieldReflectsPeerKind) {
    PeerInfo tcp; tcp.socket_fd = 5;
    EXPECT_STREQ(tcp.transport_name(), "tcp");
    PeerInfo relay; relay.via_relay = PeerInfo::ViaRelayInfo{1, "1.2.3.4:20999", 0};
    EXPECT_STREQ(relay.transport_name(), "relay");
    PeerInfo quic; quic.quic_direct = true;
    EXPECT_STREQ(quic.transport_name(), "quic");
}

TEST(PeerJson, PathFieldReflectsPunchedRelayedDirect) {
    PeerInfo tcp; tcp.socket_fd = 5;
    EXPECT_STREQ(tcp.path_name(), "direct");
    PeerInfo quic; quic.quic_direct = true;
    EXPECT_STREQ(quic.path_name(), "direct");
    PeerInfo relay; relay.via_relay = PeerInfo::ViaRelayInfo{1, "1.2.3.4:20999", 0};
    EXPECT_STREQ(relay.path_name(), "relayed");
    PeerInfo punched; punched.quic_direct = true; punched.punched = true;
    EXPECT_STREQ(punched.path_name(), "punched");
    EXPECT_STREQ(punched.transport_name(), "quic");  // transport is unchanged
}

TEST(QuicPeer, ConnectedPeersSnapshotKeepsQuicTransport) {
    Node a("snap-a"), b("snap-b");
    ASSERT_TRUE(a.mgr->start_quic_endpoint(0));
    ASSERT_TRUE(b.mgr->start_quic_endpoint(0));
    const uint16_t bp = b.mgr->quic_endpoint()->Port();
    ASSERT_TRUE(a.mgr->connect_to_peer_quic("127.0.0.1", bp));
    ASSERT_TRUE(WaitConnected(*a.mgr, LoopKey(bp)));
    bool found = false;
    for (const auto& p : a.mgr->get_connected_peers()) {
        if (p.to_string() == LoopKey(bp)) { found = true; EXPECT_STREQ(p.transport_name(), "quic"); }
    }
    EXPECT_TRUE(found);
}

TEST(QuicPeerConfig, DisabledEndpointDoesNotAdvertiseOrBind) {
    const uint16_t port = FreeTcpUdpPort();
    ASSERT_NE(port, 0);
    P2PManager mgr(port);
    mgr.set_quic_enabled(false);
    mgr.set_quic_connect_targets({"127.0.0.1:1"});
    ASSERT_TRUE(mgr.start());
    EXPECT_EQ(mgr.quic_endpoint(), nullptr);
    EXPECT_EQ(mgr.local_quic_service_bits(), 0u);
    EXPECT_TRUE(UdpPortFree(port)) << "UDP " << port << " bound although p2p.quic=0";
    mgr.dial_quic_connect_targets();  // must warn and do nothing, not crash
    EXPECT_EQ(mgr.quic_endpoint(), nullptr);
    mgr.stop();
}

TEST(QuicPeerConfig, EnabledEndpointAdvertisesServiceBit) {
    Node a("bit-a");
    EXPECT_EQ(a.mgr->local_quic_service_bits(), 0u);
    ASSERT_TRUE(a.mgr->start_quic_endpoint(0));
    EXPECT_EQ(a.mgr->local_quic_service_bits(),
              dinero::ServiceFlags::NODE_P2P_QUIC | dinero::ServiceFlags::NODE_HOLEPUNCH);
}

TEST(QuicPeerConfig, QuicConnectTargetsAreDialed) {
    Node a("tgt-a"), b("tgt-b");
    ASSERT_TRUE(a.mgr->start_quic_endpoint(0));
    ASSERT_TRUE(b.mgr->start_quic_endpoint(0));
    const uint16_t bp = b.mgr->quic_endpoint()->Port();
    a.mgr->set_quic_connect_targets({LoopKey(bp)});
    a.mgr->dial_quic_connect_targets();
    EXPECT_TRUE(WaitConnected(*a.mgr, LoopKey(bp)));
    a.mgr->dial_quic_connect_targets();  // already connected: no second session
    EXPECT_EQ(a.mgr->quic_endpoint()->SessionCount(), 1u);
}

// ---- final-review fixes ----

// A QUIC dial must reserve its ip:port until the handshake finishes, or a TCP
// dial to the same address in the same connection-loop pass replaces the
// still-handshaking QUIC peer (two handlers on one key).
TEST(QuicPeer, HandshakingQuicPeerReservesItsAddress) {
    Node a("resv-a"), b("resv-b");
    ASSERT_TRUE(a.mgr->start_quic_endpoint(0));
    ASSERT_TRUE(b.mgr->start_quic_endpoint(0));
    const uint16_t bp = b.mgr->quic_endpoint()->Port();
    ASSERT_TRUE(a.mgr->connect_to_peer_quic("127.0.0.1", bp));
    EXPECT_TRUE(a.mgr->test_is_connecting_peer("127.0.0.1", bp))
        << "QUIC dial did not reserve its address in connecting_peers_";
    ASSERT_TRUE(WaitConnected(*a.mgr, LoopKey(bp)));
    EXPECT_FALSE(a.mgr->test_is_connecting_peer("127.0.0.1", bp));
}

// A node shutting down tells its QUIC peers (CONNECTION_CLOSE) instead of
// leaving them to the 60-80 s idle timeout.
TEST(QuicPeer, ShutdownTellsPeersPromptly) {
    Node b("shut-b");
    auto a = std::make_unique<Node>("shut-a");
    ASSERT_TRUE(a->mgr->start_quic_endpoint(0));
    ASSERT_TRUE(b.mgr->start_quic_endpoint(0));
    const uint16_t ap = a->mgr->quic_endpoint()->Port(), bp = b.mgr->quic_endpoint()->Port();
    ASSERT_TRUE(a->mgr->connect_to_peer_quic("127.0.0.1", bp));
    ASSERT_TRUE(WaitConnected(*b.mgr, LoopKey(ap)));

    a.reset();  // A's manager stops

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        auto* p = b.mgr->get_peer_info(LoopKey(ap));
        if (!p || !p->is_connected) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    auto* p = b.mgr->get_peer_info(LoopKey(ap));
    EXPECT_TRUE(!p || !p->is_connected) << "B still connected 3 s after A shut down";
}

// The reader loop disconnects a peer whose QUIC session ended. For a relay
// circuit that must also count against the relay, or health scoring never
// learns the circuit died (it used to learn from the idle reaper, which the
// disconnect now pre-empts).
TEST(QuicPeer, DeadRelayCircuitCountsAgainstItsRelay) {
    P2PManager mgr(0);
    const std::string relay = "203.0.113.9:20999";
    const double before = mgr.relay_health_score(relay);
    const std::string key = mgr.test_install_dead_quic_relay_peer(relay);
    mgr.test_run_quic_reader_loop(key);  // returns once it sees the dead session
    EXPECT_LT(mgr.relay_health_score(relay), before)
        << "dead encrypted relay circuit did not lower its relay's health score";
    auto* p = mgr.get_peer_info(key);
    EXPECT_TRUE(!p || !p->is_connected);
}

// Handler threads of peers that are gone must be reaped, not kept until
// stop(): otherwise every failed inbound handshake (cheap to forge over QUIC)
// leaks a thread until std::thread creation fails and the daemon aborts.
TEST(PeerThreads, FinishedHandlerThreadsAreReaped) {
    P2PManager mgr(0);
    for (int i = 0; i < 30; ++i) {
        int fds[2];
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        ::close(fds[1]);  // remote hangs up: the handshake fails at once
        mgr.test_handle_incoming_connection(fds[0], "198.51.100." + std::to_string(i + 1));
    }
    std::this_thread::sleep_for(std::chrono::seconds(2));  // let the handlers fail and exit
    int fds[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    ::close(fds[1]);
    mgr.test_handle_incoming_connection(fds[0], "198.51.100.200");  // spawning reaps finished ones
    EXPECT_LE(mgr.test_peer_thread_count(), 3u) << "finished handler threads were not reaped";
    mgr.test_set_running(true);
    mgr.stop();
}

// Inbound caps must count peers still in their handshake, or a burst of
// unfinished handshakes (cheap to forge over QUIC) bypasses the 125 / 12 caps.
TEST(PeerThreads, HandshakingInboundPeersCountTowardTheCap) {
    P2PManager mgr(0);
    mgr.test_set_inbound_limits(/*total=*/1, /*per_ip=*/12);
    int a[2], b[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, a), 0);  // a[1] stays open: handshake pending
    mgr.test_handle_incoming_connection(a[0], "198.51.100.1");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, b), 0);
    const size_t before = mgr.test_peer_thread_count();
    mgr.test_handle_incoming_connection(b[0], "198.51.100.2");
    EXPECT_EQ(mgr.test_peer_thread_count(), before)
        << "a second inbound peer was accepted while the first was still handshaking (cap 1)";
    ::close(a[1]);
    ::close(b[1]);
    mgr.test_set_running(true);
    mgr.stop();
}
