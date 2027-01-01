#include "p2p_manager.h"
#include "consensus/chainparamsseeds.h"  // fleet = relay list + fixed seeds
#include "daemon/p2p_message.h"
#include "secure_random.h"
#include "crypto/sha256.h"
#include "common/sha256d.h"  // For Bitcoin-compatible double-SHA256 checksum
#include "consensus/chainparams.h"  // Canonical source of the P2P network magic
#include "network/local_interfaces.h"      // Self-loop filter at dial time
#include "network/quic_transport.h"        // Mainnet relay safety gate for encrypted QUIC transport
#include "network/quic_endpoint.h"         // Direct QUIC peers on the P2P UDP port
#include "network/relay_hints_eviction.h"  // ShouldEvictByTtl / ShouldEvictByFailure
#include "daemon/peer_send_health.h"       // issue #241/#214: stalled-peer eviction on send failures
#include "network/relay_tls_keypair.h"     // Self-signed cert+key for the QUIC relay TLS layer
#include "network/types.h"                 // Canonical P2P service flag assignments
#include "daemon/node_identity.h"      // NAT traversal Phase 1A: dineroid signing
#include "dinero/core/crypto/dinero_crypto_minimal.h"  // HASH160 3-arg form for node_id derivation
#include <iomanip>                     // std::setw / std::setfill for node_id hex log
#include <iostream>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cstring>
#include <cerrno>
#include <cassert>  // Ring 3 Phase 4c: TS1 invariant assertions
#include <cctype>
#include <cstdio>
#include <ctime>
#include <deque>
#include <optional>  // Ring 3 Phase 4d: TS2 lock-free pattern
#include <random>    // Phase B (v8 peer discovery): mt19937 for addr-relay peer selection
#include <filesystem> // Phase C (v8 peer discovery): atomic peers.dat rename
#include <system_error>
#include <unordered_set>
#include <unordered_map>
#include <array>

// Platform-specific includes
#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
    #pragma comment(lib, "ws2_32.lib")
    // POSIX compatibility
    #ifndef _SSIZE_T_DEFINED
      #define _SSIZE_T_DEFINED
      typedef ptrdiff_t ssize_t;
    #endif
    #ifndef MSG_NOSIGNAL
      #define MSG_NOSIGNAL 0
    #endif
    // POSIX shutdown(2) -> Winsock equivalents. The dead-orphan-sweep added
    // shutdown(fd, SHUT_RDWR) on the graceful-stop path; on POSIX SHUT_RDWR
    // is in <sys/socket.h>, on Winsock the equivalent is SD_BOTH.
    #ifndef SHUT_RD
      #define SHUT_RD   SD_RECEIVE
    #endif
    #ifndef SHUT_WR
      #define SHUT_WR   SD_SEND
    #endif
    #ifndef SHUT_RDWR
      #define SHUT_RDWR SD_BOTH
    #endif
#else
    #include <sys/socket.h>
    #include <sys/stat.h>
    #include <netinet/in.h>
    #include <netinet/tcp.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <netdb.h>
#endif

#include "compat/net_compat.h"  // compat_set_cloexec (#295)

// P2P Protocol constants
static const uint32_t PROTOCOL_VERSION = 70016;  // Utreexo support

#ifndef DINERO_CLI_GIT_SHA
#define DINERO_CLI_GIT_SHA "unknown"
#endif
static const std::string USER_AGENT = std::string("/dinerod:") + DINERO_CLI_GIT_SHA + "/";

// Network magic bytes — now read from chainparams at call time. The
// canonical per-chain values live in src/consensus/chainparams_impl.cpp;
// SelectParams(chain) at daemon startup makes the right one active and
// dinero::Params().magic returns it. The drift test in
// tests/integration/test_network_magic_sync.sh fails the build if any
// non-canonical literal copies sneak back in.
//
// The NetworkMagic namespace + static MAGIC_BYTES constants that used
// to live here have been removed. The serialize() / parse() paths
// below now call MagicBytes() which forwards to chainparams.
namespace {
inline uint32_t MagicBytes() { return dinero::Params().magic; }
}  // namespace

// Keep service-bit assignments centralized. The NAT traversal flags are shared
// with addrv2 / relay planning, so p2p_manager must not carry a drift-prone copy.
namespace ServiceFlags = dinero::ServiceFlags;

namespace {

constexpr uint32_t kInvMsgTx = 1;
constexpr uint32_t kInvMsgBlock = 2;
constexpr uint32_t kInvMsgUtreexoTx = 0x50000001u;
constexpr uint32_t kInvMsgUtreexoBlock = 0x50000002u;

uint32_t ResolveInventoryType(const std::string& type) {
    if (type == "tx") {
        return kInvMsgTx;
    }
    if (type == "utreexo_tx") {
        return kInvMsgUtreexoTx;
    }
    if (type == "utreexo_block") {
        return kInvMsgUtreexoBlock;
    }
    return kInvMsgBlock;
}

uint32_t ReadLE32(const std::vector<uint8_t>& data, size_t offset) {
    if (offset + 4 > data.size()) {
        return 0;
    }
    return static_cast<uint32_t>(data[offset]) |
           (static_cast<uint32_t>(data[offset + 1]) << 8) |
           (static_cast<uint32_t>(data[offset + 2]) << 16) |
           (static_cast<uint32_t>(data[offset + 3]) << 24);
}

uint64_t ReadLE64(const std::vector<uint8_t>& data, size_t offset) {
    if (offset + 8 > data.size()) {
        return 0;
    }
    uint64_t value = 0;
    for (size_t i = 0; i < 8; ++i) {
        value |= static_cast<uint64_t>(data[offset + i]) << (8 * i);
    }
    return value;
}

std::vector<uint8_t> CreateSendCmpctPayload(bool announce, uint64_t version) {
    std::vector<uint8_t> payload;
    payload.reserve(9);
    payload.push_back(announce ? 1 : 0);
    for (int i = 0; i < 8; ++i) {
        payload.push_back(static_cast<uint8_t>((version >> (8 * i)) & 0xFF));
    }
    return payload;
}

bool ReadVarInt(const std::vector<uint8_t>& data, size_t& offset, uint64_t* out_value) {
    if (!out_value || offset >= data.size()) {
        return false;
    }

    const uint8_t marker = data[offset++];
    if (marker < 0xFD) {
        *out_value = marker;
        return true;
    }

    if (marker == 0xFD) {
        if (offset + 2 > data.size()) {
            return false;
        }
        *out_value = static_cast<uint64_t>(data[offset]) |
                     (static_cast<uint64_t>(data[offset + 1]) << 8);
        offset += 2;
        return true;
    }

    if (marker == 0xFE) {
        if (offset + 4 > data.size()) {
            return false;
        }
        *out_value = static_cast<uint64_t>(ReadLE32(data, offset));
        offset += 4;
        return true;
    }

    if (offset + 8 > data.size()) {
        return false;
    }
    *out_value = ReadLE64(data, offset);
    offset += 8;
    return true;
}

bool PeekVarInt(const std::vector<uint8_t>& data,
                size_t offset,
                uint64_t* out_value,
                size_t* encoded_size) {
    if (!out_value || !encoded_size || offset >= data.size()) {
        return false;
    }

    const uint8_t marker = data[offset];
    if (marker < 0xFD) {
        *out_value = marker;
        *encoded_size = 1;
        return true;
    }

    if (marker == 0xFD) {
        if (offset + 3 > data.size()) {
            return false;
        }
        *out_value = static_cast<uint64_t>(data[offset + 1]) |
                     (static_cast<uint64_t>(data[offset + 2]) << 8);
        *encoded_size = 3;
        return true;
    }

    if (marker == 0xFE) {
        if (offset + 5 > data.size()) {
            return false;
        }
        *out_value = static_cast<uint64_t>(ReadLE32(data, offset + 1));
        *encoded_size = 5;
        return true;
    }

    if (offset + 9 > data.size()) {
        return false;
    }
    *out_value = ReadLE64(data, offset + 1);
    *encoded_size = 9;
    return true;
}

dinero::network::UdpAddr RelayQuicAddress(uint64_t circuit_id, bool client_side) {
    const uint8_t ip[4] = {127, 0, 0, 1};
    const auto slot = static_cast<uint16_t>(circuit_id & 0x0fff);
    const auto base = static_cast<uint16_t>(22000 + slot * 2);
    return dinero::network::UdpAddr::FromIPv4(
        ip,
        static_cast<uint16_t>(base + (client_side ? 1 : 2)));
}

std::string AddressKey(const std::string& address, uint16_t port) {
    return dinero::network::FormatEndpoint(address, port);
}

bool IsLocalOrWildcardAddress(const std::string& address) {
    return address.empty() ||
           address == "127.0.0.1" ||
           address == "0.0.0.0" ||
           address == "::1" ||
           address == "::";
}

std::string ToLowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

bool IsRetiredBootstrapPeer(const std::string& address, uint16_t port) {
    if (port != 0 && port != 20999) {
        return false;
    }

    const std::string host = ToLowerAscii(address);
    return host == "172.93.160.131" ||      // retired LA
           host == "173.249.195.59" ||      // retired VA
           host == "96.9.226.98" ||         // retired CN
           host == "72.18.214.120" ||       // retired MO
           host == "seed1.dinerolabs.org" ||
           host == "seed1.dinero-coin.com" ||
           host == "seed2.dinero-coin.com" ||
           host == "seed3.dinero-coin.com" ||
           host == "seed4.dinero-coin.com";
}

std::string NodeIdHex(const std::array<uint8_t, 20>& node_id) {
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (auto b : node_id) {
        out << std::setw(2) << static_cast<unsigned int>(b);
    }
    return out.str();
}

std::string CircuitHex(uint64_t circuit_id) {
    std::ostringstream out;
    out << std::hex << std::setfill('0') << std::setw(16) << circuit_id;
    return out.str();
}

bool DecodeNodeIdHex(const std::string& hex, std::array<uint8_t, 20>* out) {
    if (!out || hex.size() != 40) {
        return false;
    }
    std::array<uint8_t, 20> decoded{};
    for (size_t i = 0; i < decoded.size(); ++i) {
        const unsigned char hi = static_cast<unsigned char>(hex[i * 2]);
        const unsigned char lo = static_cast<unsigned char>(hex[i * 2 + 1]);
        if (!std::isxdigit(hi) || !std::isxdigit(lo)) {
            return false;
        }
        unsigned int byte = 0;
        if (std::sscanf(hex.c_str() + (i * 2), "%2x", &byte) != 1) {
            return false;
        }
        decoded[i] = static_cast<uint8_t>(byte);
    }
    *out = decoded;
    return true;
}

bool EndsWith(const std::string& value, const std::string& suffix) {
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool IsOnionAddress(const std::string& address) {
    const std::string lower = ToLowerAscii(address);
    return EndsWith(lower, ".onion");
}

dinero::p2p::NetworkAddress NetworkAddressForPeer(const std::string& address,
                                                  uint16_t port,
                                                  uint64_t services);

// A local port override must not suppress other nodes on the chain's
// standard service port. Keep random inbound source ports out of addrman.
bool IsPeerServicePort(uint16_t port, uint16_t local_port) {
    return port != 0 && (port == local_port || port == dinero::Params().p2p_port);
}

bool IsAdvertisableAddress(const std::string& address, uint16_t port) {
    if (IsLocalOrWildcardAddress(address) || port == 0) {
        return false;
    }
    if (IsOnionAddress(address)) {
        return true;
    }
    auto network_addr = NetworkAddressForPeer(address, port, 0);
    return network_addr.isValid() && network_addr.isRoutable();
}

// One host's identity for per-host limits (inbound slots, dial-back budget):
// its IPv4 address, or its IPv6 /64 -- every home or VPS gets a whole /64, so
// a per-address limit would not limit anyone.
std::string AddressLimitKey(const std::string& ip) {
    struct in6_addr v6 {};
    if (inet_pton(AF_INET6, ip.c_str(), &v6) != 1) return ip;
    char buf[24];
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&v6);
    std::snprintf(buf, sizeof(buf), "v6:%02x%02x%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2], b[3],
                  b[4], b[5], b[6], b[7]);
    return buf;
}

std::string TrimAscii(std::string value) {
    auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(),
                                            [&](unsigned char c) { return !is_space(c); }));
    value.erase(std::find_if(value.rbegin(), value.rend(),
                             [&](unsigned char c) { return !is_space(c); }).base(),
                value.end());
    return value;
}

bool SplitHostPort(const std::string& target,
                   std::string* out_host,
                   uint16_t* out_port,
                   bool* out_has_port) {
    return dinero::network::SplitEndpoint(target, out_host, out_port, out_has_port);
}

bool Ipv4ToHostOrder(const std::string& value, uint32_t* out) {
    if (!out) {
        return false;
    }
    struct in_addr addr {};
    if (inet_pton(AF_INET, value.c_str(), &addr) != 1) {
        return false;
    }
    *out = ntohl(addr.s_addr);
    return true;
}

bool Cidr6Matches(const std::string& base_text, int prefix, const std::string& address) {
    in6_addr base{}, cand{};
    if (inet_pton(AF_INET6, base_text.c_str(), &base) != 1 ||
        inet_pton(AF_INET6, address.c_str(), &cand) != 1) {
        return false;
    }
    for (int i = 0; i < 16 && prefix > 0; ++i, prefix -= 8) {
        const uint8_t mask = prefix >= 8 ? 0xff : static_cast<uint8_t>(0xff << (8 - prefix));
        if ((base.s6_addr[i] & mask) != (cand.s6_addr[i] & mask)) return false;
    }
    return true;
}

bool CidrMatches(const std::string& cidr, const std::string& address) {
    const size_t slash = cidr.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= cidr.size()) {
        return false;
    }
    if (cidr.substr(0, slash).find(':') != std::string::npos) {
        int prefix6 = -1;
        try {
            size_t consumed = 0;
            prefix6 = std::stoi(cidr.substr(slash + 1), &consumed);
            if (consumed != cidr.size() - slash - 1 || prefix6 < 0 || prefix6 > 128) return false;
        } catch (...) {
            return false;
        }
        return Cidr6Matches(cidr.substr(0, slash), prefix6, address);
    }

    int prefix = -1;
    try {
        size_t consumed = 0;
        prefix = std::stoi(cidr.substr(slash + 1), &consumed);
        if (consumed != cidr.size() - slash - 1 || prefix < 0 || prefix > 32) {
            return false;
        }
    } catch (...) {
        return false;
    }

    uint32_t base = 0;
    uint32_t candidate = 0;
    if (!Ipv4ToHostOrder(cidr.substr(0, slash), &base) ||
        !Ipv4ToHostOrder(address, &candidate)) {
        return false;
    }

    const uint32_t mask = (prefix == 0) ? 0u : (0xffffffffu << (32 - prefix));
    return (base & mask) == (candidate & mask);
}

bool BanTargetMatches(const std::string& target,
                      const std::string& address,
                      uint16_t port) {
    const std::string normalized = TrimAscii(target);
    if (normalized.empty()) {
        return false;
    }

    if (normalized.find('/') != std::string::npos) {
        return CidrMatches(normalized, address);
    }

    if (port != 0 && normalized == AddressKey(address, port)) {
        return true;
    }

    std::string host;
    uint16_t target_port = 0;
    bool has_port = false;
    if (!SplitHostPort(normalized, &host, &target_port, &has_port)) {
        return false;
    }

    if (has_port) {
        return port != 0 && target_port == port && host == address;
    }

    return host == address;
}

// Canonical host text of a hint's relay ("1.2.3.4" or inet_ntop IPv6), or
// empty when the hint names no dialable IP relay (TORV3/I2P, bad length).
std::string HintRelayHost(dinero::p2p::NetworkType net, const std::vector<uint8_t>& addr) {
    char buf[INET6_ADDRSTRLEN] = {0};
    if (net == dinero::p2p::NetworkType::IPV4 && addr.size() == 4) {
        return inet_ntop(AF_INET, addr.data(), buf, sizeof(buf)) ? buf : "";
    }
    if (net == dinero::p2p::NetworkType::IPV6 && addr.size() == 16) {
        return inet_ntop(AF_INET6, addr.data(), buf, sizeof(buf)) ? buf : "";
    }
    return {};
}

PeerInfo PeerInfoForAddress(const std::string& address, uint16_t port) {
    PeerInfo info;
    info.address = address;
    info.port = port;
    info.is_outbound = false;
    info.is_connected = false;
    info.socket_fd = -1;
    return info;
}

dinero::p2p::NetworkAddress NetworkAddressForPeer(const std::string& address,
                                                  uint16_t port,
                                                  uint64_t services = 0) {
    dinero::p2p::NetworkAddress peer_addr;
    peer_addr.ip = address;
    peer_addr.port = port;
    peer_addr.services = services;
    peer_addr.timestamp = std::chrono::system_clock::now();
    return peer_addr;
}

std::optional<std::string> ResolveIpv4System(const std::string& host) {
    struct addrinfo hints {}, *result = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 || !result) {
        if (result) freeaddrinfo(result);
        return std::nullopt;
    }
    char ip[INET_ADDRSTRLEN] {};
    const bool ok = result->ai_addr && result->ai_addrlen >= sizeof(struct sockaddr_in) &&
        inet_ntop(AF_INET,
            &reinterpret_cast<struct sockaddr_in*>(result->ai_addr)->sin_addr,
            ip, sizeof(ip)) != nullptr;
    freeaddrinfo(result);
    if (!ok) return std::nullopt;
    return std::string(ip);
}

// After a failed send() or recv(): nothing is wrong, it only cannot be done now.
bool SocketWouldBlock() {
#ifdef _WIN32
    const int error = WSAGetLastError();
    return error == WSAEWOULDBLOCK || error == WSAEINTR;
#else
    return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR;
#endif
}

bool SetSocketNonblockingMode(int socket_fd, bool nonblocking) {
#ifdef _WIN32
    unsigned long mode = nonblocking ? 1 : 0;
    return ioctlsocket(socket_fd, FIONBIO, &mode) == 0;
#else
    const int flags = fcntl(socket_fd, F_GETFL, 0);
    if (flags < 0) return false;
    const int next = nonblocking ? flags | O_NONBLOCK : flags & ~O_NONBLOCK;
    return fcntl(socket_fd, F_SETFL, next) == 0;
#endif
}

// getaddrinfo has no portable cancellation API. The waiter is cancellable;
// each worker owns only its hostname and result state, never P2PManager. A
// process-wide cap prevents permanently stalled resolver calls from creating
// an unbounded number of threads. Shared ownership keeps the counter alive
// even if a detached lookup finishes during process teardown.
std::shared_ptr<std::atomic<unsigned>> ResolverInFlightBudget() {
    static const auto budget = std::make_shared<std::atomic<unsigned>>(0);
    return budget;
}

std::optional<std::string> ResolveIpv4Bounded(
    std::string host,
    std::function<std::optional<std::string>(const std::string&)> resolver,
    const std::function<bool()>& cancelled,
    std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    struct Result {
        std::mutex mutex;
        std::condition_variable cv;
        bool done{false};
        std::optional<std::string> ip;
    };
    auto budget = ResolverInFlightBudget();
    unsigned count = budget->load(std::memory_order_acquire);
    do {
        if (count >= 4 || cancelled()) return std::nullopt;
    } while (!budget->compare_exchange_weak(count, count + 1,
                                             std::memory_order_acq_rel));

    auto state = std::make_shared<Result>();
    try {
        std::thread([state, budget, host = std::move(host),
                     resolver = std::move(resolver)]() mutable {
            std::optional<std::string> ip;
            try {
                ip = resolver(host);
            } catch (...) {
                // A failed lookup is indistinguishable from no IPv4 result.
            }
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->ip = std::move(ip);
                state->done = true;
            }
            budget->fetch_sub(1, std::memory_order_acq_rel);
            state->cv.notify_all();
        }).detach();
    } catch (...) {
        budget->fetch_sub(1, std::memory_order_acq_rel);
        return std::nullopt;
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock<std::mutex> lock(state->mutex);
    while (!state->done && !cancelled()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return std::nullopt;
        state->cv.wait_for(lock, std::min(std::chrono::microseconds(100000),
            std::chrono::duration_cast<std::chrono::microseconds>(deadline - now)));
    }
    return cancelled() ? std::nullopt : state->ip;
}

}  // namespace

// Message creation functions
P2PMessage P2PMessage::create_version(uint32_t protocol_version, uint32_t best_height,
                                      uint64_t services,
                                      const std::string& user_agent,
                                      uint64_t explicit_nonce,
                                      const std::string& addr_recv_ip,
                                      uint16_t addr_recv_port,
                                      uint16_t addr_from_port) {
    P2PMessage msg;
    msg.command = "version";

    // Bitcoin wire format version message
    std::vector<uint8_t> payload;

    // Protocol version (4 bytes, little-endian)
    for (int i = 0; i < 4; i++) {
        payload.push_back((protocol_version >> (i * 8)) & 0xFF);
    }

    // Services (8 bytes) - caller provides flags (prune-aware)
    // Default: full node with Utreexo support (bridge bit is opt-in via provider/config).
    // NODE_DINERO_V2 announces post-verack `dineroid` capability — older peers
    // ignore unknown service bits, so this is fully backward-compatible.
    if (services == 0) {
        services = ServiceFlags::NODE_NETWORK
                 | ServiceFlags::NODE_UTREEXO
                 | ServiceFlags::NODE_DINERO_V2
                 | ServiceFlags::NODE_COMPACT_TIMING_V1;
    }
    for (int i = 0; i < 8; i++) {
        payload.push_back((services >> (i * 8)) & 0xFF);
    }

    // Timestamp (8 bytes)
    uint64_t timestamp = static_cast<uint64_t>(time(nullptr));
    for (int i = 0; i < 8; i++) {
        payload.push_back((timestamp >> (i * 8)) & 0xFF);
    }

    // addrRecv (26 bytes): services(8) + IPv6(16) + port(2).
    // Fill the IPv4 octets with the RECIPIENT's address (addr_recv_ip) so the
    // peer can learn its own external IP from us (Bitcoin addrRecv semantics).
    // An IPv6 recipient gets its address in plain v6 form.
    // Empty / unparseable => 0.0.0.0 (legacy behavior, harmless).
    for (int i = 0; i < 8; i++) payload.push_back((services >> (i * 8)) & 0xFF);  // services
    {
        struct in6_addr v6 {};
        struct in_addr v4 {};
        if (!addr_recv_ip.empty() && inet_pton(AF_INET6, addr_recv_ip.c_str(), &v6) == 1) {
            const uint8_t* b = reinterpret_cast<const uint8_t*>(&v6);
            payload.insert(payload.end(), b, b + 16);
        } else {
            for (int i = 0; i < 10; i++) payload.push_back(0);  // IPv6 prefix zeros
            payload.push_back(0xff); payload.push_back(0xff);  // IPv4-mapped marker
            if (!addr_recv_ip.empty() && inet_pton(AF_INET, addr_recv_ip.c_str(), &v4) == 1) {
                const uint8_t* b = reinterpret_cast<const uint8_t*>(&v4.s_addr);  // network byte order
                payload.insert(payload.end(), b, b + 4);
            } else {
                payload.push_back(0); payload.push_back(0); payload.push_back(0); payload.push_back(0);
            }
        }
    }
    payload.push_back((addr_recv_port >> 8) & 0xFF);  // Port (big-endian)
    payload.push_back(addr_recv_port & 0xFF);

    // addrFrom (26 bytes): same structure
    for (int i = 0; i < 8; i++) payload.push_back((services >> (i * 8)) & 0xFF);
    for (int i = 0; i < 10; i++) payload.push_back(0);
    payload.push_back(0xff); payload.push_back(0xff);
    payload.push_back(0); payload.push_back(0); payload.push_back(0); payload.push_back(0);
    payload.push_back((addr_from_port >> 8) & 0xFF);
    payload.push_back(addr_from_port & 0xFF);

    // Nonce (8 bytes). Caller may supply an explicit nonce (e.g. so the
    // `dineroid` post-verack identity exchange can sign exactly the value
    // that ends up on the wire). 0 means "auto-generate", preserving prior
    // call sites that don't track nonces.
    uint64_t nonce = explicit_nonce != 0 ? explicit_nonce : SecureRandom::GetUInt64();
    for (int i = 0; i < 8; i++) {
        payload.push_back((nonce >> (i * 8)) & 0xFF);
    }

    // User agent (var_str)
    std::string ua = user_agent.empty() ? USER_AGENT : user_agent;
    payload.push_back(static_cast<uint8_t>(ua.length()));
    for (char c : ua) {
        payload.push_back(static_cast<uint8_t>(c));
    }

    // Start height (4 bytes)
    for (int i = 0; i < 4; i++) {
        payload.push_back((best_height >> (i * 8)) & 0xFF);
    }

    // Relay (1 byte)
    payload.push_back(1);

    msg.payload = payload;
    return msg;
}

P2PMessage P2PMessage::create_verack() {
    P2PMessage msg;
    msg.command = "verack";
    msg.payload.clear();
    return msg;
}

// NAT traversal Phase 1A: post-verack node-identity exchange.
// Wire format of payload:
//   [0..33)  : pubkey (33 bytes, secp256k1 compressed)
//   [33]     : sig_len (1 byte, 1..72 for DER-encoded ECDSA)
//   [34..)   : sig (sig_len bytes)
// `nonce_to_sign` is the REMOTE peer's version nonce (8 bytes, little-endian).
// Signing that value binds this dineroid to the specific handshake; replaying
// it against any other connection fails because the other side's nonce differs.
// ─── NAT Phase C3 slice 1: circuit relay wire format ────────────────
//
// Each builder produces ONLY the payload bytes; the outer P2P frame
// (magic + command + length + checksum) is added by serialize() in
// p2p_message.cpp. All multi-byte integers are little-endian for
// consistency with the rest of Dinero's P2P protocol EXCEPT the port
// fields in RELAY_HINTS, which match BIP155 (BE) so addrv2-derived
// codepaths can share format helpers later.

namespace {

// Local CompactSize writer mirroring dinero::p2p::WriteCompactSize but
// kept private to this TU since the call sites are local. Splitting
// later if a third helper needs it.
void WriteCompactSizeLocal(std::vector<uint8_t>* out, uint64_t v) {
    if (v < 253) {
        out->push_back(static_cast<uint8_t>(v));
    } else if (v <= 0xFFFFu) {
        out->push_back(253);
        out->push_back(static_cast<uint8_t>(v & 0xFF));
        out->push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    } else if (v <= 0xFFFFFFFFu) {
        out->push_back(254);
        for (int i = 0; i < 4; i++) out->push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
    } else {
        out->push_back(255);
        for (int i = 0; i < 8; i++) out->push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
    }
}

std::vector<uint8_t> FrameRelayQuicStreamPayload(const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out;
    out.reserve(payload.size() + 9);
    WriteCompactSizeLocal(&out, payload.size());
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

void WriteLE32Local(std::vector<uint8_t>* out, uint32_t v) {
    for (int i = 0; i < 4; i++) out->push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
}
void WriteLE64Local(std::vector<uint8_t>* out, uint64_t v) {
    for (int i = 0; i < 8; i++) out->push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
}
void WriteBE16Local(std::vector<uint8_t>* out, uint16_t v) {
    out->push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out->push_back(static_cast<uint8_t>(v & 0xFF));
}

}  // namespace

P2PMessage P2PMessage::create_relay_register(
    const dinero::daemon::NodeIdentity& identity,
    uint64_t nonce_to_sign,
    uint32_t ttl_seconds) {
    P2PMessage msg;
    msg.command = "relayreg";

    const auto node_id = identity.get_node_id_bytes();
    // Build the message that the registrant signs:
    // SHA256(nonce_8LE || node_id_20 || ttl_4LE). The receiving relay
    // re-derives this same byte sequence and verifies against the
    // registrant's proven pubkey.
    std::vector<uint8_t> to_sign;
    to_sign.reserve(8 + 20 + 4);
    WriteLE64Local(&to_sign, nonce_to_sign);
    to_sign.insert(to_sign.end(), node_id.begin(), node_id.end());
    WriteLE32Local(&to_sign, ttl_seconds);

    auto sig = identity.sign_bytes(to_sign.data(), to_sign.size());
    if (sig.empty() || sig.size() > 72) return msg;  // empty payload signals error

    msg.payload.reserve(20 + 4 + 8 + 1 + sig.size());
    msg.payload.insert(msg.payload.end(), node_id.begin(), node_id.end());
    WriteLE32Local(&msg.payload, ttl_seconds);
    WriteLE64Local(&msg.payload, nonce_to_sign);
    msg.payload.push_back(static_cast<uint8_t>(sig.size()));
    msg.payload.insert(msg.payload.end(), sig.begin(), sig.end());
    return msg;
}

P2PMessage P2PMessage::create_relay_connect(
    const std::array<uint8_t, 20>& target_node_id,
    uint64_t request_id) {
    P2PMessage msg;
    msg.command = "relaycon";
    msg.payload.reserve(20 + 8);
    msg.payload.insert(msg.payload.end(), target_node_id.begin(), target_node_id.end());
    WriteLE64Local(&msg.payload, request_id);
    return msg;
}

P2PMessage P2PMessage::create_relay_connect_ack(
    uint64_t request_id,
    uint64_t circuit_id,
    RelayConnectStatus status,
    const std::string& message) {
    P2PMessage msg;
    msg.command = "relayack";
    const auto msg_len = std::min<size_t>(message.size(), 255);
    msg.payload.reserve(8 + 8 + 1 + 1 + msg_len);
    WriteLE64Local(&msg.payload, request_id);
    WriteLE64Local(&msg.payload, circuit_id);
    msg.payload.push_back(static_cast<uint8_t>(status));
    msg.payload.push_back(static_cast<uint8_t>(msg_len));
    msg.payload.insert(msg.payload.end(),
                       message.begin(),
                       message.begin() + static_cast<std::ptrdiff_t>(msg_len));
    return msg;
}

P2PMessage P2PMessage::create_relay_data(
    uint64_t circuit_id,
    RelayDirection direction,
    const std::vector<uint8_t>& payload) {
    P2PMessage msg;
    msg.command = "relaydat";
    msg.payload.reserve(8 + 1 + 9 + payload.size());
    WriteLE64Local(&msg.payload, circuit_id);
    msg.payload.push_back(static_cast<uint8_t>(direction));
    WriteCompactSizeLocal(&msg.payload, payload.size());
    msg.payload.insert(msg.payload.end(), payload.begin(), payload.end());
    return msg;
}

P2PMessage P2PMessage::create_relay_ping(uint64_t circuit_id, uint64_t nonce) {
    P2PMessage msg;
    msg.command = "relaypng";
    msg.payload.reserve(16);
    WriteLE64Local(&msg.payload, circuit_id);
    WriteLE64Local(&msg.payload, nonce);
    return msg;
}

P2PMessage P2PMessage::create_relay_pong(uint64_t nonce) {
    P2PMessage msg = create_relay_ping(0, nonce);
    msg.payload.push_back(kRelayPongFlag);
    return msg;
}

P2PMessage P2PMessage::create_relay_register_ok(uint32_t ttl_seconds) {
    P2PMessage msg;
    msg.command = "relayrok";
    for (int i = 0; i < 4; i++) msg.payload.push_back(static_cast<uint8_t>(ttl_seconds >> (i * 8)));
    return msg;
}

P2PMessage P2PMessage::create_relay_hints(const std::vector<RelayHint>& hints) {
    P2PMessage msg;
    msg.command = "relayhnt";

    // Pre-filter to entries whose addr length matches the per-network
    // expectation (same defensive check as EncodeAddrV2).
    std::vector<const RelayHint*> valid;
    valid.reserve(hints.size());
    for (const auto& h : hints) {
        size_t expected = 0;
        if (!dinero::p2p::NetworkTypeExpectedLength(h.relay_net, &expected)) continue;
        if (h.relay_addr.size() != expected) continue;
        valid.push_back(&h);
    }

    WriteCompactSizeLocal(&msg.payload, valid.size());
    for (const auto* h : valid) {
        msg.payload.insert(msg.payload.end(),
                           h->target_node_id.begin(),
                           h->target_node_id.end());
        msg.payload.push_back(static_cast<uint8_t>(h->relay_net));
        msg.payload.push_back(static_cast<uint8_t>(h->relay_addr.size()));
        msg.payload.insert(msg.payload.end(),
                           h->relay_addr.begin(), h->relay_addr.end());
        WriteBE16Local(&msg.payload, h->relay_port);
    }
    return msg;
}

P2PMessage P2PMessage::create_punch_offer(uint64_t nonce, const dinero::p2p::PunchCandidates& c) {
    P2PMessage msg;
    msg.command = "punchoff";
    msg.payload = dinero::p2p::EncodePunchCandidates(nonce, c);
    return msg;
}

P2PMessage P2PMessage::create_punch_answer(uint64_t nonce, const dinero::p2p::PunchCandidates& c) {
    P2PMessage msg;
    msg.command = "punchans";
    msg.payload = dinero::p2p::EncodePunchCandidates(nonce, c);
    return msg;
}

P2PMessage P2PMessage::create_punch_go(uint64_t nonce) {
    P2PMessage msg;
    msg.command = "punchgo";
    for (int i = 0; i < 8; i++) msg.payload.push_back(static_cast<uint8_t>(nonce >> (i * 8)));
    return msg;
}

std::string P2PManager::RelayVirtualPeerAddress(
    const std::array<uint8_t, 20>& target_node_id,
    uint64_t circuit_id) const {
    return "relay:" + NodeIdHex(target_node_id) + ":" + CircuitHex(circuit_id);
}

// NAT traversal Phase C3 slice 2: validate + ingest a RELAY_REGISTER.
//
// Validation rules (each must hold or we log + drop):
//   1. Peer's dineroid identity is proven (we have their pubkey).
//   2. Payload is well-formed: 20 + 4 + 8 + 1 + sig_len bytes.
//   3. Claimed node_id matches the dineroid-proven node_id (you can
//      only register YOUR OWN identity — not someone else's).
//   4. Nonce in the payload equals peer->our_nonce — the nonce WE
//      sent in OUR version message to THIS peer. Binds the
//      registration to this specific connection so an attacker who
//      captures the relayreg on the wire can't replay it elsewhere.
//   5. TTL clamped to RelayRegistry::kMaxTtlSeconds (2h).
//   6. SHA256(nonce_LE || node_id || ttl_LE) verifies against the
//      proven pubkey using NodeIdentity::verify_bytes.
//   7. Registry has capacity (refuses new entries when full, but
//      always lets existing registrants refresh).
void P2PManager::handle_relay_register(const std::string& peer_address,
                                       const P2PMessage& message) {
    // Not serving (role off, syncing, monthly quota used): stay silent so
    // the registrant picks a relay that can actually carry it.
    if (!relay_serving()) return;
    // (2) Wire-format length check.
    constexpr size_t kFixedPrefix = 20 + 4 + 8 + 1;
    if (message.payload.size() < kFixedPrefix) {
        std::cout << "[P2P] relayreg: short payload (" << message.payload.size()
                  << " bytes) from " << peer_address << std::endl;
        return;
    }
    const uint8_t sig_len = message.payload[20 + 4 + 8];
    if (sig_len == 0 || sig_len > 72 ||
        message.payload.size() != kFixedPrefix + sig_len) {
        std::cout << "[P2P] relayreg: bad sig_len " << static_cast<int>(sig_len)
                  << " from " << peer_address << std::endl;
        return;
    }

    std::array<uint8_t, 20> claimed_node_id{};
    std::copy_n(message.payload.begin(), 20, claimed_node_id.begin());

    const uint32_t ttl = ReadLE32(message.payload, 20);
    const uint64_t payload_nonce = ReadLE64(message.payload, 20 + 4);
    const uint8_t* sig_ptr = message.payload.data() + kFixedPrefix;

    // (1) Look up the peer; require proven identity.
    std::shared_ptr<PeerInfo> peer;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(peer_address);
        if (it != connected_peers_.end()) peer = it->second;
    }
    if (!peer) {
        std::cout << "[P2P] relayreg: unknown peer " << peer_address << std::endl;
        return;
    }
    if (!peer->identity_proven) {
        std::cout << "[P2P] relayreg: rejected from " << peer_address
                  << " — dineroid identity not proven on this connection" << std::endl;
        return;
    }

    // (3) Claimed node_id MUST match the proven one.
    if (claimed_node_id != peer->their_node_id) {
        std::cout << "[P2P] relayreg: claimed node_id doesn't match proven identity from "
                  << peer_address << " — refused" << std::endl;
        return;
    }

    // (4) Nonce binding to THIS connection.
    if (payload_nonce != peer->our_nonce) {
        std::cout << "[P2P] relayreg: nonce mismatch from " << peer_address
                  << " (replay attempt or stale message)" << std::endl;
        return;
    }

    // (5) Clamp TTL.
    const uint32_t effective_ttl =
        std::min<uint32_t>(ttl, dinero::network::RelayRegistry::kMaxTtlSeconds);
    if (effective_ttl == 0) {
        std::cout << "[P2P] relayreg: zero TTL from " << peer_address
                  << " — refused" << std::endl;
        return;
    }

    // (6) Reconstruct the signed message and verify.
    std::vector<uint8_t> signed_msg;
    signed_msg.reserve(8 + 20 + 4);
    for (int i = 0; i < 8; i++) {
        signed_msg.push_back(static_cast<uint8_t>((payload_nonce >> (i * 8)) & 0xFF));
    }
    signed_msg.insert(signed_msg.end(), claimed_node_id.begin(), claimed_node_id.end());
    for (int i = 0; i < 4; i++) {
        signed_msg.push_back(static_cast<uint8_t>((ttl >> (i * 8)) & 0xFF));
    }
    if (!dinero::daemon::NodeIdentity::verify_bytes(
            signed_msg.data(), signed_msg.size(),
            sig_ptr, sig_len, peer->their_pubkey.data())) {
        std::cout << "[P2P] relayreg: signature verification FAILED from "
                  << peer_address << std::endl;
        return;
    }

    // (7) Register.
    dinero::network::RelayRegistration reg;
    reg.node_id = claimed_node_id;
    reg.pubkey = peer->their_pubkey;
    reg.peer_address = peer_address;
    reg.expires_at = std::chrono::steady_clock::now() +
                     std::chrono::seconds(effective_ttl);
    const bool was_registered =
        relay_registry_.Lookup(claimed_node_id).has_value();
    const bool inserted = relay_registry_.Register(reg);
    if (!inserted) {
        std::cout << "[P2P] relayreg: refused from " << peer_address
                  << " — registry at capacity (" << relay_registry_.size() << ")"
                  << std::endl;
        return;
    }
    // Tell the registrant it counts: without this ack it keeps looking for
    // another relay (an old build or a relay with the role off stays silent).
    send_to_peer(peer_address, P2PMessage::create_relay_register_ok(effective_ttl));

    std::ostringstream id_hex;
    id_hex << std::hex << std::setfill('0');
    for (auto b : claimed_node_id) id_hex << std::setw(2) << static_cast<unsigned int>(b);
    std::cout << "[P2P] relayreg: registered " << id_hex.str() << " from "
              << peer_address << " for " << effective_ttl
              << "s (registry size now " << relay_registry_.size() << ")"
              << std::endl;

    // Advertise only a genuinely new registration. A refresh of a
    // still-valid entry was already advertised when it first landed;
    // peers that connected since are caught up by SendRelayRegistryToNewPeer
    // on their handshake instead of by re-broadcasting every refresh.
    if (!was_registered) {
        AdvertiseRegisteredRelayTarget(claimed_node_id, peer_address);
    }
}

// NAT traversal Phase C3 slice 3: handle a RELAY_CONNECT request from
// an external peer that wants to dial a NAT'd peer through us.
//
// Validation:
//   1. Payload is exactly 20 (target_node_id) + 8 (request_id) bytes.
//   2. Target is registered (Lookup succeeds) — otherwise reply
//      NoSuchPeer and don't allocate a circuit.
//   3. Concurrent-circuit cap (kMaxConcurrentCircuits = 25) — otherwise
//      reply RelayFull.
// On success: allocate a fresh 64-bit circuit_id, insert into
// circuits_, and reply Ok with the circuit_id.
//
// The target peer is NOT notified yet — they only learn about the
// circuit when the first RELAY_DATA arrives on it from the requester
// (or from us, when we forward it). Slice 4's client-side dispatch
// uses circuit_id from the first RELAY_DATA to register the inbound
// "virtual peer" on the target side.
namespace {
// Netgroup of a circuit requester ("host:port" key); empty for loopback.
std::string RequesterNetGroup(const std::string& peer_address) {
    std::string host;
    uint16_t port = 0;
    bool has_port = false;
    if (!dinero::network::SplitEndpoint(peer_address, &host, &port, &has_port)) return {};
    if (host.rfind("127.", 0) == 0 || host == "::1") return {};
    return dinero::p2p::AddrManNetGroup(host);
}
}  // namespace

void P2PManager::refuse_relay_connect(const std::string& peer_address, uint64_t request_id,
                                      P2PMessage::RelayConnectStatus status,
                                      const std::string& why) {
    std::cout << "[P2P] relaycon: refused request " << std::hex << request_id << std::dec
              << " from " << peer_address << " (status " << static_cast<int>(status) << "): " << why
              << std::endl;
    send_to_peer(peer_address, P2PMessage::create_relay_connect_ack(request_id, 0, status, why));
}

void P2PManager::handle_relay_connect(const std::string& peer_address,
                                      const P2PMessage& message) {
    if (message.payload.size() != 28) {
        std::cout << "[P2P] relaycon: bad payload size " << message.payload.size()
                  << " from " << peer_address << std::endl;
        return;
    }
    std::array<uint8_t, 20> target_node_id{};
    std::copy_n(message.payload.begin(), 20, target_node_id.begin());
    const uint64_t request_id = ReadLE64(message.payload, 20);
    if (!relay_service_enabled_.load(std::memory_order_acquire)) {
        refuse_relay_connect(peer_address, request_id, P2PMessage::RelayConnectStatus::RateLimited,
                             "relay service is disabled");
        return;
    }

    // Shed load before opening new circuits while this relay is far behind.
    // Established circuits are still honored in handle_relay_data; refusing
    // setup is visible to the originator, while dropping data mid-circuit just
    // black-holes the tunneled QUIC handshake until it idle-closes.
    if (relay_behind_throttle_.load(std::memory_order_relaxed)) {
        refuse_relay_connect(peer_address, request_id, P2PMessage::RelayConnectStatus::RateLimited,
                             "relay is syncing; try another relay");
        return;
    }
    if (relay_paused_reason() == "quota") {
        refuse_relay_connect(peer_address, request_id, P2PMessage::RelayConnectStatus::RateLimited,
                             "relay used its monthly quota; try another relay");
        return;
    }

    // Pre-b79fde09 this site refused to forward connects on mainnet because
    // the resulting RELAY_DATA would be plaintext. Now that the install
    // paths set encrypted_quic=true and wire a QuicSession on both ends,
    // the data plane is encrypted end-to-end regardless of network — the
    // relay never sees the inner P2P frames in cleartext, so there's no
    // privacy reason to refuse the forward.

    // Lookup the target's registration.
    auto reg = relay_registry_.Lookup(target_node_id);
    if (!reg.has_value()) {
        refuse_relay_connect(peer_address, request_id, P2PMessage::RelayConnectStatus::NoSuchPeer,
                             "target node_id is not registered with this relay");
        return;
    }
    // Don't bridge a circuit back to its own initiator (self-relay)
    // and don't bridge a circuit through a peer-not-connected target.
    if (reg->peer_address == peer_address) {
        refuse_relay_connect(peer_address, request_id, P2PMessage::RelayConnectStatus::NoSuchPeer,
                             "cannot relay a connection back to its initiator");
        return;
    }

    // Allocate circuit_id and insert. Cap check + insert under one lock.
    uint64_t circuit_id = 0;
    {
        std::lock_guard<std::mutex> lock(circuits_mutex_);
        const auto now = std::chrono::steady_clock::now();
        auto& window = relay_request_windows_[peer_address];
        if (window.started.time_since_epoch().count() == 0 ||
            now - window.started >= std::chrono::minutes(1)) {
            window = {now, 0};
        }
        const size_t peer_circuits = std::count_if(
            circuits_.begin(), circuits_.end(), [&](const auto& entry) {
                return entry.second.requester_addr == peer_address;
            });
        // One network may hold only half the slots, so a few connections from
        // one place can't take them all. Loopback is exempt: every Tor peer
        // arrives as 127.0.0.1.
        const std::string group = RequesterNetGroup(peer_address);
        const size_t group_circuits = group.empty() ? 0 : std::count_if(
            circuits_.begin(), circuits_.end(), [&](const auto& entry) {
                return RequesterNetGroup(entry.second.requester_addr) == group;
            });
        if (++window.requests > relay_service_limits_.requests_per_peer_per_minute ||
            peer_circuits >= relay_service_limits_.max_circuits_per_peer ||
            (!group.empty() && group_circuits >= kRelayMaxCircuitsPerNetGroup) ||
            circuits_.size() >= relay_service_limits_.max_circuits) {
            // Drop the lock before sending to avoid holding it across IO.
        } else {
            // Generate a non-zero circuit_id; retry once on the
            // exceedingly-unlikely collision.
            for (int attempt = 0; attempt < 2; attempt++) {
                circuit_id = SecureRandom::GetUInt64();
                if (circuit_id == 0) continue;
                if (circuits_.find(circuit_id) == circuits_.end()) break;
                circuit_id = 0;
            }
            if (circuit_id != 0) {
                circuits_[circuit_id] = CircuitInfo{
                    peer_address, reg->peer_address, now, now};
            }
        }
    }
    if (circuit_id == 0) {
        refuse_relay_connect(peer_address, request_id, P2PMessage::RelayConnectStatus::RelayFull,
                             "relay is at its configured circuit or request limit (" +
                                 std::to_string(relay_service_limits_.max_circuits) +
                                 " concurrent circuits");
        return;
    }

    auto ack = P2PMessage::create_relay_connect_ack(
        request_id, circuit_id, P2PMessage::RelayConnectStatus::Ok,
        "circuit opened to " + reg->peer_address);
    send_to_peer(peer_address, ack);

    std::cout << "[P2P] relaycon: opened circuit "
              << std::hex << circuit_id << std::dec
              << " from " << peer_address << " to " << reg->peer_address
              << " (circuits now " << circuits_.size() << "/"
              << kMaxConcurrentCircuits << ")" << std::endl;
}

// NAT traversal Phase C3 slice 3: forward RELAY_DATA bytes between
// the two endpoints of an established circuit. The relay is a pure
// byte pipe — direction byte is preserved (endpoints use it for
// their own accounting), payload is opaque to us.
//
// "Pure byte pipe" matters for the threat model: when QUIC TLS-1.3
// is layered inside the relay tunnel (Phase B2), the relay sees only
// ciphertext. Until then, RELAY_DATA payload is plaintext P2P
// frames — same plaintext exposure as a direct connection over
// today's TCP. The relay is no worse than a passive observer on
// the path.
void P2PManager::handle_relay_data(const std::string& peer_address,
                                   const P2PMessage& message) {
    if (connect_only_) return;
    if (message.payload.size() < 9) {
        return;  // need at least circuit_id_8 + direction_1
    }
    const uint64_t circuit_id = ReadLE64(message.payload, 0);
    if (unwrap_relay_data_endpoint(peer_address, message)) {
        return;
    }
    // direction byte at offset 8 — preserved but not consulted by the
    // relay; endpoints set it on send, read it on receive.

    // NOTE: the behind-tip auto-suspend is enforced at CIRCUIT SETUP
    // (handle_relay_connect refuses new RELAY_CONNECTs while we're behind),
    // NOT here on the data path. Silently dropping RELAY_DATA mid-circuit
    // black-holes the tunneled QUIC handshake/keepalive of ALREADY-ESTABLISHED
    // circuits — the endpoints can't tell, so the session just idle-closes
    // (ERR_IDLE_CLOSE). Once we've committed to a circuit we honour it; we
    // shed load by declining NEW circuits, not by breaking live ones. Steady-
    // state bandwidth on established circuits is still bounded by the per-
    // circuit/global/quota buckets below.

    const size_t frame_bytes = message.payload.size();
    std::string dest;
    enum class Verdict { kOk, kCircuitCap, kGlobalCap, kQuotaCap };
    Verdict verdict = Verdict::kOk;
    {
        std::lock_guard<std::mutex> lock(circuits_mutex_);
        auto it = circuits_.find(circuit_id);
        if (it == circuits_.end()) {
            return;  // unknown circuit; drop silently to avoid amplification
        }
        if (peer_address == it->second.requester_addr) {
            dest = it->second.target_addr;
        } else if (peer_address == it->second.target_addr) {
            dest = it->second.requester_addr;
        } else {
            // Peer not part of this circuit — possible spoofing or stale
            // state. Drop without ack.
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        it->second.last_data_at = now;

        // Relay bandwidth caps: per-circuit bucket, then the shared
        // egress bucket, then the daily quota. A per-circuit bucket that
        // consumes for a frame later dropped on the global/quota cap is
        // acceptable — that over-consumption is itself bounded by the
        // global rate.
        if (!it->second.circuit_bucket.TryConsume(frame_bytes, now)) {
            verdict = Verdict::kCircuitCap;
        } else if (!relay_global_bucket_.TryConsume(frame_bytes, now)) {
            verdict = Verdict::kGlobalCap;
        } else if (!RelayQuotaAllows(frame_bytes)) {
            verdict = Verdict::kQuotaCap;
        }
    }
    switch (verdict) {
        case Verdict::kCircuitCap:
            relay_drops_circuit_.fetch_add(1, std::memory_order_relaxed);
            return;
        case Verdict::kGlobalCap:
            relay_drops_global_.fetch_add(1, std::memory_order_relaxed);
            return;
        case Verdict::kQuotaCap:
            relay_drops_quota_.fetch_add(1, std::memory_order_relaxed);
            return;
        case Verdict::kOk:
            break;
    }
    // Forward the EXACT same frame (preserving direction + payload).
    if (!send_to_peer(dest, message)) {
        std::cout << "[P2P] relaydat: forward on circuit " << std::hex << circuit_id << std::dec
                  << " to " << dest << " failed (send)" << std::endl;
    }
}

namespace {
// Below this much quota left, new circuits are refused: one could not carry
// even a single burst.
constexpr uint64_t kRelayQuotaHeadroomBytes = 256 * 1024;
}  // namespace

std::string P2PManager::RelayQuotaMonthNow() const {
    const auto now = clock_ ? clock_->SystemNow() : std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%04d-%02d", tm.tm_year + 1900, tm.tm_mon + 1);
    return buf;
}

// Calendar-month (UTC) relay quota. Caller holds circuits_mutex_. The byte
// counter resets when the month changes; returns false — consuming nothing —
// once the month's quota is used up.
bool P2PManager::RelayQuotaAllows(size_t bytes) {
    const std::string month = RelayQuotaMonthNow();
    if (month != relay_quota_month_) {
        relay_quota_month_ = month;
        relay_quota_bytes_ = 0;
        relay_quota_dirty_ = true;
    }
    if (relay_quota_bytes_ + bytes > relay_service_limits_.monthly_quota_bytes) {
        return false;
    }
    relay_quota_bytes_ += bytes;
    relay_quota_dirty_ = true;
    return true;
}

void P2PManager::set_relay_quota_path(const std::string& path) {
    const std::string month = RelayQuotaMonthNow();
    uint64_t bytes = 0;
    std::ifstream in(path);
    std::string line;
    if (in && std::getline(in, line)) {
        // {"month":"YYYY-MM","bytes":N}
        char file_month[8] = {};
        unsigned long long file_bytes = 0;
        if (std::sscanf(line.c_str(), "{\"month\":\"%7[0-9-]\",\"bytes\":%llu}", file_month,
                        &file_bytes) == 2 &&
            month == file_month) {
            bytes = file_bytes;
        }
    }
    std::lock_guard<std::mutex> lock(circuits_mutex_);
    relay_quota_path_ = path;
    relay_quota_month_ = month;
    relay_quota_bytes_ = bytes;
    relay_quota_dirty_ = false;
    relay_quota_saved_at_ = clock_ ? clock_->SteadyNow() : std::chrono::steady_clock::now();
}

void P2PManager::save_relay_quota(bool force) {
    std::string path, month;
    uint64_t bytes = 0;
    {
        std::lock_guard<std::mutex> lock(circuits_mutex_);
        const auto now = clock_ ? clock_->SteadyNow() : std::chrono::steady_clock::now();
        if (relay_quota_path_.empty() || !relay_quota_dirty_) return;
        if (!force && now - relay_quota_saved_at_ < std::chrono::minutes(1)) return;
        path = relay_quota_path_;
        month = relay_quota_month_;
        bytes = relay_quota_bytes_;
        relay_quota_dirty_ = false;
        relay_quota_saved_at_ = now;
    }
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << "{\"month\":\"" << month << "\",\"bytes\":" << bytes << "}\n";
        if (!out) return;
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
#ifdef _WIN32
    if (ec) {
        std::filesystem::remove(path, ec);
        std::filesystem::rename(tmp, path, ec);
    }
#endif
}

uint64_t P2PManager::relay_quota_month_bytes() const {
    std::lock_guard<std::mutex> lock(circuits_mutex_);
    return relay_quota_month_ == RelayQuotaMonthNow() ? relay_quota_bytes_ : 0;
}

uint64_t P2PManager::relay_quota_month_limit() const {
    std::lock_guard<std::mutex> lock(circuits_mutex_);
    return relay_service_limits_.monthly_quota_bytes;
}

std::string P2PManager::relay_paused_reason() const {
    if (relay_behind_throttle_.load(std::memory_order_relaxed)) return "syncing";
    const uint64_t used = relay_quota_month_bytes();
    const uint64_t limit = relay_quota_month_limit();
    if (used + std::min(limit, kRelayQuotaHeadroomBytes) >= limit && used > 0) return "quota";
    return "";
}

// Recompute the cached relay auto-suspend flag: are we more than
// kRelayMaxBlocksBehind blocks behind the best height any connected peer
// has advertised? Runs on the keepalive tick so handle_relay_data reads
// only an atomic — iterating peers per RELAY_DATA frame would add lock
// contention to the relay data plane.
namespace {
std::string LowerEndpoint(const std::string& s) {
    std::string k = s;
    std::transform(k.begin(), k.end(), k.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return k;
}
}  // namespace

// Relay health scoring (auto-registration set). EWMA in [0,1]: each success
// nudges the score toward 1.0, each failure toward 0.0, so recent outcomes
// dominate (failure decay). Used by MaybeAutoRegisterWithRelays.
void P2PManager::note_relay_outcome(const std::string& relay_endpoint, bool success) {
    const std::string key = LowerEndpoint(relay_endpoint);
    if (key.empty()) return;
    const auto now = clock_ ? clock_->SteadyNow() : std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(relay_health_mutex_);
    auto& h = relay_health_[key];
    h.score = h.score * (1.0 - kRelayHealthAlpha) +
              (success ? 1.0 : 0.0) * kRelayHealthAlpha;
    h.last_update = now;
    if (success) {
        h.successes++;
        h.consecutive_failures = 0;
        h.last_success = now;
    } else {
        h.failures++;
        h.consecutive_failures++;
    }
}

double P2PManager::relay_health_score(const std::string& relay_endpoint) const {
    const std::string key = LowerEndpoint(relay_endpoint);
    std::lock_guard<std::mutex> lock(relay_health_mutex_);
    auto it = relay_health_.find(key);
    return it == relay_health_.end() ? 0.5 : it->second.score;
}

bool P2PManager::relay_health_replace_eligible(const std::string& relay_endpoint) const {
    const std::string key = LowerEndpoint(relay_endpoint);
    std::lock_guard<std::mutex> lock(relay_health_mutex_);
    auto it = relay_health_.find(key);
    if (it == relay_health_.end()) return false;  // unknown → give it a chance
    const auto& h = it->second;
    if (h.consecutive_failures >= kRelayMaxConsecutiveFailures) return true;
    return (h.successes + h.failures) >= kRelayHealthMinSamples &&
           h.score < kRelayHealthReplaceFloor;
}

void P2PManager::RecomputeRelayBehindThrottle() {
    const uint32_t our_height = height_provider_ ? height_provider_() : 0;
    uint32_t tip = our_height;
    if (best_header_height_provider_) {
        // Validated (proof-of-work) headers: a peer cannot pause our relay by
        // claiming a height it doesn't have.
        tip = std::max(tip, best_header_height_provider_());
    } else {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& pair : connected_peers_) {
            const auto& peer = pair.second;
            if (peer && peer->best_height > tip) {
                tip = peer->best_height;
            }
        }
    }
    // Not a peer-fed IBD estimate (a peer's claimed height could pause us
    // forever): a node still at genesis has nothing to serve yet.
    const bool at_genesis = height_provider_ && our_height == 0;
    const bool behind = at_genesis || (tip > our_height &&
                                       (tip - our_height) > kRelayMaxBlocksBehind);
    relay_behind_throttle_.store(behind, std::memory_order_relaxed);
}

bool P2PManager::unwrap_relay_data_endpoint(const std::string& relay_peer_address,
                                            const P2PMessage& message) {
    if (connect_only_) return false;
    if (message.payload.size() < 9) {
        return false;
    }
    const uint64_t circuit_id = ReadLE64(message.payload, 0);
    const uint8_t direction = message.payload[8];

    size_t offset = 9;
    uint64_t inner_len = 0;
    if (!ReadVarInt(message.payload, offset, &inner_len)) {
        return false;
    }
    if (inner_len > 4ULL * 1024 * 1024 ||
        offset + static_cast<size_t>(inner_len) > message.payload.size()) {
        return false;
    }

    std::string virtual_peer_key;
    bool is_local_endpoint = false;

    {
        std::lock_guard<std::mutex> lock(originator_mutex_);
        auto it = originated_circuits_.find(circuit_id);
        if (it != originated_circuits_.end() &&
            it->second.relay_peer_address == relay_peer_address &&
            direction == static_cast<uint8_t>(P2PMessage::RelayDirection::TargetToClient)) {
            virtual_peer_key = RelayVirtualPeerAddress(it->second.target_node_id, circuit_id);
            is_local_endpoint = true;
        }
    }

    if (!is_local_endpoint) {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [key, peer] : connected_peers_) {
            if (!peer || !peer->via_relay) continue;
            const auto& via = *peer->via_relay;
            if (via.circuit_id == circuit_id &&
                via.relay_peer_address == relay_peer_address &&
                direction != via.outbound_direction) {
                virtual_peer_key = key;
                is_local_endpoint = true;
                break;
            }
        }
    }

    if (!is_local_endpoint) {
        // A relay is another inbound transport. Outbound-only nodes may
        // originate circuits, but must not accept a new target-side peer.
        if (!listen_enabled_) return true;
        std::shared_ptr<PeerInfo> relay_peer;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            auto it = connected_peers_.find(relay_peer_address);
            if (it != connected_peers_.end()) {
                relay_peer = it->second;
            }
        }
        if (!relay_peer || !relay_peer->is_our_relay ||
            direction != static_cast<uint8_t>(P2PMessage::RelayDirection::ClientToTarget)) {
            return false;
        }
        // On mainnet the relay TLS keypair must be ready or we have no way
        // to terminate the QUIC session; refuse to create the virtual peer
        // rather than fall into the plaintext path that mainnet rejects
        // anyway. On regtest/testnet either transport is allowed; the
        // plaintext path stays available there for harness use.
        if (!relay_tls_ready_ && !plaintext_relay_transport_allowed()) {
            std::cout << "[P2P] relay-data: refused inbound virtual peer on "
                      << "mainnet — relay TLS keypair not ready for circuit "
                      << std::hex << circuit_id << std::dec << std::endl;
            return true;
        }

        auto virtual_peer = std::make_shared<PeerInfo>();
        virtual_peer_key = "relay:in:" + relay_peer_address + ":" + CircuitHex(circuit_id);
        virtual_peer->address = virtual_peer_key;
        virtual_peer->port = 0;
        virtual_peer->is_outbound = false;
        virtual_peer->is_connected = false;
        virtual_peer->socket_fd = -1;
        virtual_peer->connected_since = std::chrono::system_clock::now();
        virtual_peer->last_message_at = virtual_peer->connected_since;
        virtual_peer->last_seen = virtual_peer->connected_since;
        virtual_peer->via_relay = PeerInfo::ViaRelayInfo{
            circuit_id,
            relay_peer_address,
            static_cast<uint8_t>(P2PMessage::RelayDirection::TargetToClient)};

        // Wire the QUIC server session for this inbound circuit.  The
        // OutboundWriter fires from the session's owning thread whenever
        // ngtcp2 has QUIC wire bytes to send; it must not block.
        // StartServer primes the session for the server role; ngtcp2
        // initializes lazily on the first EnqueueIncomingPacket call.
        if (relay_tls_ready_) {
            virtual_peer->via_relay->encrypted_quic = true;
            virtual_peer->relay_quic_options = relay_tls_options_;
            virtual_peer->relay_quic_session =
                std::make_shared<dinero::network::QuicSession>(
                    [this, peer_weak = std::weak_ptr<PeerInfo>(virtual_peer)]
                    (std::vector<uint8_t> bytes) {
                        auto peer_locked = peer_weak.lock();
                        if (!peer_locked) return;  // peer torn down — drop the packet
                        send_relay_payload_to_virtual_peer(*peer_locked, bytes);
                    });
            const auto local_addr =
                RelayQuicAddress(circuit_id, /*client_side=*/false);
            const auto remote_addr =
                RelayQuicAddress(circuit_id, /*client_side=*/true);
            if (!virtual_peer->relay_quic_session->StartServer(
                    local_addr, remote_addr, relay_tls_options_)) {
                std::cout << "[P2P] relay-transport: failed to start QUIC server for "
                          << virtual_peer_key << ": "
                          << virtual_peer->relay_quic_session->last_error() << std::endl;
                virtual_peer->via_relay->encrypted_quic = false;
                virtual_peer->relay_quic_session.reset();
                virtual_peer->relay_quic_options.reset();
            }
        }

        bool admitted = false;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            if (inbound_total_slot_available_locked()) {
                admitted = connected_peers_.emplace(virtual_peer_key, virtual_peer).second;
            }
        }
        if (!admitted) {
            if (virtual_peer->relay_quic_session) virtual_peer->relay_quic_session->Close();
            return true;
        }
        is_local_endpoint = true;
        std::cout << "[P2P] relay-data: created inbound virtual peer "
                  << virtual_peer_key
                  << (relay_tls_ready_ ? " (QUIC-encrypted)" : " (plaintext)")
                  << std::endl;

        // Spawn the peer_handler thread now — regardless of whether the
        // first inner frame takes the QUIC path (which returns at the
        // unwrap_relay_quic_packet site below) or the plaintext path
        // (which falls through to the bottom of this function). Without
        // this, QUIC-encrypted inbound circuits never get a handler
        // thread, the dineroid identity exchange never starts, and the
        // virtual peer sits empty forever — even after the QUIC handshake
        // completes. The QH wait inside peer_handler_loop will block
        // until handshake_ready (or 10s timeout) before kicking dineroid.
        {
            std::shared_ptr<PeerInfo> handler_peer;
            {
                std::lock_guard<std::mutex> lock(peers_mutex_);
                auto it = connected_peers_.find(virtual_peer_key);
                if (it != connected_peers_.end()) {
                    handler_peer = it->second;
                }
            }
            if (handler_peer) {
                if (!start_peer_handler_thread(std::move(handler_peer))) {
                    cleanup_peer(virtual_peer_key);
                    return true;
                }
            }
        }
    }

    std::vector<uint8_t> inner(message.payload.begin() + static_cast<std::ptrdiff_t>(offset),
                               message.payload.begin() + static_cast<std::ptrdiff_t>(offset + inner_len));
    std::shared_ptr<PeerInfo> virtual_peer;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(virtual_peer_key);
        if (it != connected_peers_.end()) {
            virtual_peer = it->second;
        }
    }
    if (!virtual_peer || !virtual_peer->via_relay) {
        return false;
    }

    if (virtual_peer->via_relay->encrypted_quic) {
        if (!encrypted_relay_transport_allowed()) {
            std::cout << "[P2P] relay-data: encrypted relay packet refused until "
                      << "QUIC relay is enabled for this network on circuit "
                      << std::hex << circuit_id << std::dec << std::endl;
            return true;
        }
        return unwrap_relay_quic_packet(virtual_peer_key, *virtual_peer, inner);
    }

    if (!plaintext_relay_transport_allowed()) {
        std::cout << "[P2P] relay-data: plaintext inner frame refused on mainnet for circuit "
                  << std::hex << circuit_id << std::dec << std::endl;
        return true;
    }

    if (!P2PMessage::deserialize(inner)) {
        std::cout << "[P2P] relay-data: dropped malformed inner frame on circuit "
                  << std::hex << circuit_id << std::dec << std::endl;
        return true;
    }

    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(virtual_peer_key);
        if (it != connected_peers_.end() && it->second) {
            it->second->bytes_recv += inner.size();
            it->second->last_message_at = std::chrono::system_clock::now();
            it->second->last_seen = it->second->last_message_at;
        }
    }
    // Phase 2b: count inner bytes received on this relay-virtual circuit (plaintext path).
    RecordRelayBytes(static_cast<uint64_t>(inner.size()));

    if (!enqueue_relay_frame(virtual_peer_key, inner)) {
        std::cout << "[P2P] relay-data: failed to queue inner frame for "
                  << virtual_peer_key << std::endl;
        return true;
    }

    // Note: the peer_handler thread is spawned inside the inline creation
    // block above (right after the peer is added to connected_peers_).
    // Keeping it there ensures the thread starts for both QUIC and
    // plaintext paths — the QUIC branch returns at unwrap_relay_quic_packet
    // earlier in this function and never reaches this point. Spawning here
    // would only ever fire for the plaintext path, which is exactly the
    // regression that left QUIC-encrypted inbound circuits without a handler.
    return true;
}

bool P2PManager::unwrap_relay_quic_packet(const std::string& virtual_peer_key,
                                          PeerInfo& peer,
                                          const std::vector<uint8_t>& packet) {
    if (!peer.via_relay || !peer.via_relay->encrypted_quic) {
        return false;
    }

    // The session thread owns all ngtcp2 state.  Just hand the packet to
    // its inbox; StartServer (primed at virtual-peer creation time),
    // ReceivePacket, HandleExpiry, and drain (via the OutboundWriter) all
    // run on that thread.  Decrypted application bytes are read by
    // run_relay_quic_reader_loop (spawned from start_peer_handler_thread
    // for QUIC virtual peers — Task 6).
    if (!peer.relay_quic_session) {
        std::cout << "[P2P] relay-transport: no QUIC session for "
                  << peer.to_string() << std::endl;
        return true;
    }
    peer.relay_quic_session->EnqueueIncomingPacket(packet);

    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(virtual_peer_key);
        if (it != connected_peers_.end() && it->second) {
            it->second->bytes_recv += packet.size();
            it->second->last_message_at = std::chrono::system_clock::now();
            it->second->last_seen = it->second->last_message_at;
        }
    }
    // Phase 2b: count QUIC wire bytes received on this relay-virtual circuit.
    // Note: these are outer QUIC packet bytes (ciphertext); the plaintext path
    // counts inner payload bytes. The asymmetry mirrors established bytes_recv
    // practice in both code paths.
    RecordRelayBytes(static_cast<uint64_t>(packet.size()));
    return true;
}

// NAT traversal Phase C3 slice 3: RELAY_PING keepalive. Doesn't
// produce a reply; just refreshes the circuit's last_data_at so
// SweepIdleCircuits doesn't reap it. Endpoints send these every
// ~30s to refresh NAT mappings on the path between the relay and
// the registered peer (the NAT'd one would otherwise see its
// inbound mapping expire mid-flow).
void P2PManager::handle_relay_ping(const std::string& peer_address,
                                   const P2PMessage& message) {
    if (message.payload.size() < 8) return;
    const uint64_t circuit_id = ReadLE64(message.payload, 0);
    if (circuit_id == 0) {
        // Registration liveness (no circuit): a registrant pings its relay
        // (16 bytes) and the relay answers with a pong (the same plus a flag
        // byte). A pong is never answered, so two nodes registered with each
        // other cannot bounce a late one back and forth.
        if (message.payload.size() < 16) return;
        const uint64_t nonce = ReadLE64(message.payload, 8);
        const bool is_pong = message.payload.size() == 17 &&
                             message.payload[16] == P2PMessage::kRelayPongFlag;
        std::shared_ptr<PeerInfo> peer;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            auto it = connected_peers_.find(peer_address);
            if (it != connected_peers_.end()) peer = it->second;
        }
        if (!peer || nonce == 0) return;
        if (is_pong) {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            if (peer->is_our_relay && nonce == peer->relay_ping_nonce) {
                peer->relay_ping_nonce = 0;  // answered
                peer->relay_pings_missed = 0;
            }
            return;
        }
        if (message.payload.size() != 16) return;
        if (!relay_serving()) return;  // let registrants notice and move on
        const auto reg = relay_registry_.Lookup(peer->their_node_id);
        if (reg && reg->peer_address == peer_address) {
            send_to_peer(peer_address, P2PMessage::create_relay_pong(nonce));
        }
        return;
    }
    std::lock_guard<std::mutex> lock(circuits_mutex_);
    auto it = circuits_.find(circuit_id);
    if (it == circuits_.end()) return;
    // Only let circuit endpoints refresh the timer — prevents an
    // unrelated peer from keeping an idle circuit alive (very minor
    // DoS but worth the cycle).
    if (peer_address != it->second.requester_addr &&
        peer_address != it->second.target_addr) {
        return;
    }
    it->second.last_data_at = std::chrono::steady_clock::now();
}

namespace {  // defined with the relayhn2 handling below
uint32_t UnixSeconds(std::chrono::system_clock::time_point t);
bool HostToAddrV2(const std::string& host, dinero::p2p::NetworkType* net,
                  std::vector<uint8_t>* bytes);
}  // namespace

void P2PManager::handle_relay_register_ok(const std::string& peer_address,
                                          const P2PMessage& message) {
    if (message.payload.size() != 4) return;
    std::string key, relay_host;
    uint16_t relay_port = 0;
    bool newly_confirmed = false;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(peer_address);
        if (it == connected_peers_.end() || !it->second) return;
        auto& peer = *it->second;
        if (!peer.relay_register_pending && !peer.is_our_relay) return;  // unsolicited
        newly_confirmed = !peer.is_our_relay;
        if (!peer.is_our_relay) {
            peer.is_our_relay = true;
            peer.relay_pings_missed = 0;
            peer.relay_ping_nonce = 0;
            peer.last_relay_ping_at = clock_->SteadyNow();
        }
        peer.relay_register_pending = false;
        key = LowerEndpoint(peer.to_string());
        relay_host = peer.address;
        relay_port = peer.port;
    }
    note_relay_outcome(key, true);  // the relay confirmed it carries us
    // Tell the network right away (the periodic re-sign follows every 10 min);
    // a refresh ack is not news, and must not let a relay make us broadcast.
    dinero::p2p::HintFields fields;
    if (newly_confirmed && node_identity_ &&
        HostToAddrV2(relay_host, &fields.relay_net, &fields.relay_addr)) {
        fields.relay_port = relay_port;
        fields.expiry = UnixSeconds(clock_->SystemNow()) + kSignedHintLifetimeSeconds;
        const auto payload = dinero::p2p::SignHint(*node_identity_, fields);
        if (!payload.empty()) {
            RecordBroadcast(&BroadcastStats::signed_relay_messages, SendSignedRelayHint(payload, {}));
        }
    }
    std::cout << "[P2P] relay-register: confirmed by " << key << std::endl;
}

#ifdef DINERO_TEST_BUILD
void P2PManager::test_set_peer_endpoint(const std::string& peer_key, const std::string& host,
                                        uint16_t port) {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    auto it = connected_peers_.find(peer_key);
    if (it == connected_peers_.end()) return;
    it->second->address = host;
    it->second->port = port;
}

void P2PManager::test_set_peer_proven_identity(const std::string& peer_key,
                                               const std::array<uint8_t, 20>& node_id,
                                               const std::array<uint8_t, 33>& pubkey,
                                               uint64_t our_nonce) {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    auto it = connected_peers_.find(peer_key);
    if (it == connected_peers_.end()) return;
    it->second->identity_proven = true;
    it->second->their_node_id = node_id;
    it->second->their_pubkey = pubkey;
    it->second->our_nonce = our_nonce;
}
#endif

#ifdef DINERO_TEST_BUILD
size_t P2PManager::test_confirmed_relay_count() const {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    return static_cast<size_t>(std::count_if(
        connected_peers_.begin(), connected_peers_.end(),
        [](const auto& kv) { return kv.second && kv.second->is_our_relay; }));
}
#endif

void P2PManager::RelayRegistrationTick() {
    const auto now = clock_->SteadyNow();
    std::vector<std::string> failed;
    std::vector<std::pair<std::shared_ptr<PeerInfo>, uint64_t>> to_ping;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [_, peer] : connected_peers_) {
            if (!peer || !peer->is_connected) continue;
            if (peer->relay_register_pending &&
                now - peer->relay_register_pending_since >= kRelayAckTimeout) {
                peer->relay_register_pending = false;
                peer->is_our_relay = false;  // also a refresh nobody acked
                peer->relay_ping_nonce = 0;
                failed.push_back(LowerEndpoint(peer->to_string()));
                continue;
            }
            if (!peer->is_our_relay || now - peer->last_relay_ping_at < kRelayPingInterval) continue;
            if (peer->relay_ping_nonce != 0 && ++peer->relay_pings_missed >= kRelayMaxMissedPings) {
                peer->is_our_relay = false;
                peer->relay_ping_nonce = 0;
                failed.push_back(LowerEndpoint(peer->to_string()));
                continue;
            }
            uint64_t nonce = 0;
            while (nonce == 0) nonce = SecureRandom::GetUInt64();
            peer->relay_ping_nonce = nonce;
            peer->last_relay_ping_at = now;
            to_ping.emplace_back(peer, nonce);
        }
    }
    if (!failed.empty()) {
        std::lock_guard<std::mutex> lock(relay_endpoints_mutex_);
        for (const auto& key : failed) relay_skip_until_[key] = now + kRelaySkipAfterFailure;
    }
    for (const auto& key : failed) {
        note_relay_outcome(key, false);
        std::cout << "[P2P] relay-register: " << key
                  << " did not confirm or stopped answering; picking another relay" << std::endl;
    }
    for (const auto& [peer, nonce] : to_ping) {
        send_peer_message(peer.get(), P2PMessage::create_relay_ping(0, nonce));
    }
}

// NAT traversal Phase C3 slice 3: periodic cleanup of stalled
// circuits. Called from keepalive_loop on its existing wake-up
// cadence. O(circuits_.size()) per call, bounded at 25 entries.
void P2PManager::SweepIdleCircuits() {
    const auto now = std::chrono::steady_clock::now();
    std::vector<uint64_t> dropped;
    {
        std::lock_guard<std::mutex> lock(circuits_mutex_);
        for (auto it = circuits_.begin(); it != circuits_.end();) {
            if (now - it->second.last_data_at >= kCircuitIdleTimeout ||
                now - it->second.created_at >= std::chrono::seconds(
                    relay_service_limits_.circuit_lifetime_seconds)) {
                dropped.push_back(it->first);
                it = circuits_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto cid : dropped) {
        std::cout << "[P2P] relay-circuit " << std::hex << cid << std::dec
                  << " idle-timed-out after " << kCircuitIdleTimeout.count()
                  << "s" << std::endl;
    }
}

bool P2PManager::relay_serving() const {
    return relay_service_enabled_.load(std::memory_order_acquire) &&
           relay_paused_reason().empty();
}

void P2PManager::set_relay_service_enabled(bool enabled) {
    if (connect_only_ || !listen_enabled_) enabled = false;
    const bool was = relay_service_enabled_.exchange(enabled, std::memory_order_acq_rel);
    if (was && !enabled) {
        // Our registrants must not keep counting on a relay that left.
        for (const auto& reg : relay_registry_.SnapshotValid()) {
            relay_registry_.UnregisterByPeerAddress(reg.peer_address);
        }
    }
}

void P2PManager::set_relay_service_limits(const RelayServiceLimits& limits) {
    std::lock_guard<std::mutex> lock(circuits_mutex_);
    relay_service_limits_ = limits;
    relay_global_bucket_ = dinero::network::TokenBucket(
        static_cast<double>(limits.bandwidth_bytes_per_second),
        static_cast<double>(limits.bandwidth_bytes_per_second));
}

// NAT traversal Phase D-1: kick off a RELAY_CONNECT request through an
// existing TCP connection to a relay. The relay must currently be in
// our connected_peers_ — if it isn't, return 0 and skip the callback
// (caller's invariant: "you asked us to send on a connection that
// doesn't exist; nothing to do"). Otherwise: allocate a fresh
// request_id, register the pending entry + callback, fire the message.
uint64_t P2PManager::SendRelayConnect(
    const std::string& relay_peer_address,
    const std::array<uint8_t, 20>& target_node_id,
    std::function<void(bool ok, uint64_t circuit_id,
                       const std::string& msg)> callback) {
    if (connect_only_) return 0;
    // Origin-side mainnet gate removed: the orchestrator's install path now
    // wires a QUIC client session on the resulting circuit, so the data
    // plane is encrypted end-to-end. RELAY_CONNECT itself rides the existing
    // TCP connection to the relay — it carries no inner payload, only the
    // target_node_id + request_id metadata the relay needs to dispatch the
    // dial. There is no privacy gain from refusing it.

    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(relay_peer_address);
        if (it == connected_peers_.end() || !it->second || !it->second->is_connected) {
            return 0;
        }
    }

    // Allocate a non-zero request_id. Collisions are astronomically
    // unlikely with a 64-bit space and at most ~25 in flight, but
    // a one-retry loop is cheap insurance.
    uint64_t request_id = 0;
    {
        std::lock_guard<std::mutex> lock(originator_mutex_);
        for (int attempt = 0; attempt < 2; attempt++) {
            request_id = SecureRandom::GetUInt64();
            if (request_id == 0) continue;
            if (pending_connects_.find(request_id) == pending_connects_.end()) break;
            request_id = 0;
        }
        if (request_id != 0) {
            pending_connects_[request_id] = PendingConnect{
                target_node_id, relay_peer_address,
                std::chrono::steady_clock::now(), std::move(callback)};
        }
    }
    if (request_id == 0) {
        return 0;  // pending table is somehow full of collisions; refuse
    }

    auto msg = P2PMessage::create_relay_connect(target_node_id, request_id);
    if (!send_to_peer(relay_peer_address, msg)) {
        // Send failed — clean up the pending entry and fire callback.
        std::function<void(bool, uint64_t, const std::string&)> cb_to_fire;
        {
            std::lock_guard<std::mutex> lock(originator_mutex_);
            auto it = pending_connects_.find(request_id);
            if (it != pending_connects_.end()) {
                cb_to_fire = std::move(it->second.callback);
                pending_connects_.erase(it);
            }
        }
        if (cb_to_fire) cb_to_fire(false, 0, "send to relay failed");
        return 0;
    }
    return request_id;
}

// NAT traversal Phase D-1: pair an incoming RELAY_CONNECT_ACK with the
// pending request it answers. Wire format from slice 1:
//   request_id_8LE | circuit_id_8LE (0 if rejected) | status_1 |
//   msg_len_1 | msg_chars (msg_len bytes).
void P2PManager::handle_relay_connect_ack(const std::string& peer_address,
                                          const P2PMessage& message) {
    if (message.payload.size() < 18) {
        // 8 + 8 + 1 + 1 minimum (empty msg)
        std::cout << "[P2P] relayack: dropped short ack (" << message.payload.size()
                  << " bytes) from " << peer_address << std::endl;
        return;
    }
    const uint64_t request_id = ReadLE64(message.payload, 0);
    const uint64_t circuit_id = ReadLE64(message.payload, 8);
    const uint8_t status_byte = message.payload[16];
    const uint8_t msg_len = message.payload[17];
    if (message.payload.size() < static_cast<size_t>(18) + msg_len) {
        std::cout << "[P2P] relayack: dropped ack for request " << std::hex << request_id
                  << std::dec << " from " << peer_address << ": message length "
                  << static_cast<int>(msg_len) << " overruns payload" << std::endl;
        return;
    }
    std::string err_msg(message.payload.begin() + 18,
                        message.payload.begin() + 18 + msg_len);

    PendingConnect pc;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(originator_mutex_);
        auto it = pending_connects_.find(request_id);
        if (it != pending_connects_.end()) {
            // Belt-and-suspenders: the ack MUST come from the relay we
            // sent the RELAY_CONNECT to. Drop otherwise — defends against
            // a malicious peer trying to inject acks for other peers'
            // pending requests.
            if (it->second.relay_peer_address == peer_address) {
                pc = std::move(it->second);
                pending_connects_.erase(it);
                found = true;
            }
        }
    }
    if (!found) {
        // Unknown (already timed out / failed) or from a peer other than the
        // relay we asked: drop, but say so — a lost ack looks like a timeout.
        std::cout << "[P2P] relayack: dropped ack for request " << std::hex << request_id
                  << std::dec << " from " << peer_address
                  << " (no pending request from that relay)" << std::endl;
        return;
    }

    bool ok = (status_byte == static_cast<uint8_t>(
               P2PMessage::RelayConnectStatus::Ok)) && circuit_id != 0;
    // Origin-side mainnet ack gate removed: data plane is QUIC-encrypted via
    // the install_outbound_virtual_relay_peer wiring.
    if (ok) {
        {
            std::lock_guard<std::mutex> lock(originator_mutex_);
            originated_circuits_[circuit_id] = OriginatedCircuit{
                pc.target_node_id, pc.relay_peer_address,
                std::chrono::steady_clock::now()};
        }
    }

    std::ostringstream id_hex;
    id_hex << std::hex << std::setfill('0');
    for (auto b : pc.target_node_id) id_hex << std::setw(2) << static_cast<unsigned int>(b);
    std::cout << "[P2P] relay-connect-ack: target=" << id_hex.str()
              << " via " << peer_address
              << " status=" << static_cast<int>(status_byte)
              << " circuit=" << std::hex << circuit_id << std::dec
              << " msg=\"" << err_msg << "\"" << std::endl;

    // Fire the caller's completion callback OUTSIDE the lock (callbacks
    // may take other locks; we mustn't compose ours).
    if (pc.callback) {
        pc.callback(ok, circuit_id, err_msg);
    }
}

// NAT traversal Phase D-2: install an outbound virtual peer for a freshly-
// opened circuit. Mirrors the inbound auto-creation path in handle_relay_data
// (line ~1090+) but with is_outbound=true and outbound_direction=ClientToTarget
// so send_peer_message wraps with the correct direction byte. Synthetic key
// "relay:<target_node_id_hex>:<circuit_id_hex>" matches the inbound naming so
// log lines from either side are consistent.
std::string P2PManager::install_outbound_virtual_relay_peer(
    const std::array<uint8_t, 20>& target_node_id,
    const std::string& relay_peer_address,
    uint64_t circuit_id) {
    if (connect_only_) return {};
    // Reply demultiplexing reconstructs this name from the acknowledged
    // numeric circuit ID. Use its canonical, fixed-width representation so
    // circuits with leading zero hex digits remain addressable.
    const std::string virtual_peer_key = RelayVirtualPeerAddress(target_node_id, circuit_id);

    auto peer = std::make_shared<PeerInfo>();
    peer->address = virtual_peer_key;
    peer->port = 0;
    peer->user_agent = user_agent_;
    peer->is_outbound = true;
    peer->is_connected = false;  // handshake will flip this when complete
    peer->socket_fd = -1;
    peer->connected_since = std::chrono::system_clock::now();
    peer->last_message_at = peer->connected_since;
    peer->last_seen = peer->connected_since;
    peer->lifetime_state.store(PeerLifetimeState::RUNNING);
    peer->via_relay = PeerInfo::ViaRelayInfo{
        circuit_id,
        relay_peer_address,
        static_cast<uint8_t>(P2PMessage::RelayDirection::ClientToTarget)};

    // Pre-fill their_node_id from the orchestrator's known target so any
    // downstream code that checks node-id matches against dineroid (slice
    // 1A) won't have to wait for the inner handshake to populate it.
    peer->their_node_id = target_node_id;

    // Wire the QUIC client session for this circuit. The OutboundWriter
    // fires from the session's owning thread whenever ngtcp2 has QUIC wire
    // bytes to send (including the initial INIT packet that StartClient
    // enqueues). No manual drain is needed — the session thread handles it.
    // The dineroid identity exchange runs inside the encrypted stream, NOT
    // at the TLS layer — that's why verify_peer is false on the options.
    if (relay_tls_ready_) {
        peer->via_relay->encrypted_quic = true;
        peer->relay_quic_options = relay_tls_options_;
        peer->relay_quic_session =
            std::make_shared<dinero::network::QuicSession>(
                [this, peer_weak = std::weak_ptr<PeerInfo>(peer)]
                (std::vector<uint8_t> bytes) {
                    auto peer_locked = peer_weak.lock();
                    if (!peer_locked) return;  // peer torn down — drop the packet
                    send_relay_payload_to_virtual_peer(*peer_locked, bytes);
                });
        const auto local_addr =
            RelayQuicAddress(circuit_id, /*client_side=*/true);
        const auto remote_addr =
            RelayQuicAddress(circuit_id, /*client_side=*/false);
        if (!peer->relay_quic_session->StartClient(
                local_addr, remote_addr, relay_tls_options_)) {
            std::cout << "[P2P] relay-transport: StartClient failed for "
                      << virtual_peer_key << ": "
                      << peer->relay_quic_session->last_error() << std::endl;
            // Tear the QUIC plumbing back down — caller and downstream will
            // see encrypted_quic=false and refuse to engage on mainnet,
            // which is the correct visibility for a broken circuit.
            peer->via_relay->encrypted_quic = false;
            peer->relay_quic_session.reset();
            peer->relay_quic_options.reset();
        }
    }

    bool admitted = false;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        if (reserved_peer_slots_locked() < max_total_connections_) {
            connected_peers_[virtual_peer_key] = peer;
            admitted = true;
        }
    }
    if (!admitted) {
        if (peer->relay_quic_session) peer->relay_quic_session->Close();
        return {};
    }
    return virtual_peer_key;
}

// Phase 1a: sweep stale relay-hint records from relay_hints_by_target_.
// Called from keepalive_loop on its existing 30s cadence; no new thread.
void P2PManager::SweepRelayHintsCache() {
    const auto now = clock_->SteadyNow();
    const dinero::network::HintEvictionPolicy policy{
        .ttl = kHintTtl,
        .max_failures = kHintMaxFailures,
    };

    size_t evicted_expired = 0;
    size_t evicted_failure = 0;

    std::lock_guard<std::mutex> lock(relay_hints_mutex_);
    for (auto it = relay_hints_by_target_.begin();
         it != relay_hints_by_target_.end();) {
        auto& records = it->second;
        records.erase(
            std::remove_if(records.begin(), records.end(),
                [&](const RelayHintRecord& r) {
                    if (dinero::network::ShouldEvictByTtl(
                            r.learned_at, now, policy)) {
                        ++evicted_expired;
                        std::cout << "[hint] evicted target=" << it->first
                                  << " reason=expired" << std::endl;
                        return true;
                    }
                    if (dinero::network::ShouldEvictByFailure(
                            r.consecutive_dial_failures, policy)) {
                        ++evicted_failure;
                        std::cout << "[hint] evicted target=" << it->first
                                  << " reason=failures count="
                                  << r.consecutive_dial_failures << std::endl;
                        return true;
                    }
                    return false;
                }),
            records.end());
        if (records.empty()) {
            it = relay_hints_by_target_.erase(it);
        } else {
            ++it;
        }
    }
    hints_evicted_expired_.fetch_add(evicted_expired);
    hints_evicted_failure_.fetch_add(evicted_failure);
}

// Phase 1a: Re-send our own RELAY_HINTS(target=self) to every NODE_DINERO_V2
// peer that isn't one of our configured relayregister= endpoints. Gated by
// kHintResendPeriod (5min) so it fires at most once per 5min keepalive ticks.
void P2PManager::MaybeReSendRelayHints() {
    const auto now = clock_->SteadyNow();
    if (now - last_relay_hints_resend_ < kHintResendPeriod) {
        return;
    }
    last_relay_hints_resend_ = now;

    std::vector<std::shared_ptr<PeerInfo>> targets;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [peer_key, peer] : connected_peers_) {
            if (!peer || !peer->is_connected) continue;
            if (peer->is_our_relay) continue;
            if (!(peer->service_flags & ServiceFlags::NODE_DINERO_V2)) continue;
            targets.push_back(peer);
        }
    }

    // Compute our advertised services the same way the handshake path does.
    const uint64_t our_services = service_flags_provider_ ? service_flags_provider_() : 0;

    for (const auto& peer : targets) {
        SendRelayHintsIfApplicable(peer.get(), our_services);
    }
    if (!targets.empty()) {
        std::cout << "[hint] re-sent RELAY_HINTS to "
                  << targets.size() << " peer(s)" << std::endl;
    }
}

P2PManager::ManualRelayDialResult P2PManager::TryDialRelayHint(
    const std::string& target_node_id_hex,
    const std::optional<std::string>& relay_endpoint,
    bool dry_run) {
    ManualRelayDialResult result;
    result.target_node_id_hex = target_node_id_hex;

    std::array<uint8_t, 20> target_node_id{};
    if (!DecodeNodeIdHex(target_node_id_hex, &target_node_id)) {
        result.status = ManualRelayDialResult::Status::InvalidTarget;
        return result;
    }
    const std::string target_hex = NodeIdHex(target_node_id);
    result.target_node_id_hex = target_hex;

    if (node_identity_ &&
        target_hex == NodeIdHex(node_identity_->get_node_id_bytes())) {
        result.status = ManualRelayDialResult::Status::AlreadyConnected;
        return result;
    }

    std::unordered_set<std::string> connected_peer_addresses;
    bool already_connected = false;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [peer_key, peer] : connected_peers_) {
            if (!peer) continue;
            if (peer->is_connected) {
                connected_peer_addresses.insert(peer_key);
            } else {
                continue;
            }
            if (peer->identity_proven && NodeIdHex(peer->their_node_id) == target_hex) {
                already_connected = true;
            }
            if (peer_key.rfind("relay:" + target_hex + ":", 0) == 0) {
                already_connected = true;
            }
        }
    }
    if (already_connected) {
        result.status = ManualRelayDialResult::Status::AlreadyConnected;
        return result;
    }

    struct DialableHint {
        std::string endpoint;
        std::chrono::steady_clock::time_point learned_at;
        bool relay_connected{false};
    };

    auto endpoint_for = [](const RelayHintRecord& h) -> std::optional<std::string> {
        if (h.net != dinero::p2p::NetworkType::IPV4 ||
            h.relay_addr.size() != 4 || h.relay_port == 0) {
            return std::nullopt;
        }
        char relay_buf[24];
        std::snprintf(relay_buf, sizeof(relay_buf), "%u.%u.%u.%u:%u",
                      h.relay_addr[0], h.relay_addr[1],
                      h.relay_addr[2], h.relay_addr[3], h.relay_port);
        return std::string(relay_buf);
    };

    std::optional<DialableHint> freshest_any;
    std::optional<DialableHint> freshest_connected;
    bool exact_endpoint_seen = false;
    {
        std::lock_guard<std::mutex> hints_lock(relay_hints_mutex_);
        auto it = relay_hints_by_target_.find(target_hex);
        if (it != relay_hints_by_target_.end()) {
            for (const auto& hint : it->second) {
                auto ep = endpoint_for(hint);
                if (!ep) continue;
                if (relay_endpoint && *relay_endpoint != *ep) {
                    continue;
                }
                exact_endpoint_seen = true;
                DialableHint candidate{
                    *ep,
                    hint.learned_at,
                    connected_peer_addresses.count(*ep) != 0,
                };
                if (!freshest_any || candidate.learned_at > freshest_any->learned_at) {
                    freshest_any = candidate;
                }
                if (candidate.relay_connected &&
                    (!freshest_connected ||
                     candidate.learned_at > freshest_connected->learned_at)) {
                    freshest_connected = candidate;
                }
            }
        }
    }

    if ((relay_endpoint && !exact_endpoint_seen) ||
        (!relay_endpoint && !freshest_any)) {
        result.status = ManualRelayDialResult::Status::NoHint;
        if (relay_endpoint) result.relay_endpoint = *relay_endpoint;
        return result;
    }

    const DialableHint chosen =
        freshest_connected ? *freshest_connected : *freshest_any;
    result.relay_endpoint = chosen.endpoint;

    if (!chosen.relay_connected) {
        result.status = ManualRelayDialResult::Status::RelayNotConnected;
        return result;
    }

    if (dry_run) {
        result.status = ManualRelayDialResult::Status::DryRunOk;
        return result;
    }

    const std::string relay_peer_address = chosen.endpoint;
    auto callback =
        [this, target_node_id, relay_peer_address, target_hex](
            bool ok, uint64_t circuit_id, const std::string& msg) {
            if (!ok || circuit_id == 0) {
                std::cout << "[P2P] relayhints.dial: dial via "
                          << relay_peer_address << " to " << target_hex
                          << " failed: " << msg << std::endl;
                {
                    std::lock_guard<std::mutex> hints_lock(relay_hints_mutex_);
                    auto hit = relay_hints_by_target_.find(target_hex);
                    if (hit != relay_hints_by_target_.end()) {
                        for (auto& r : hit->second) {
                            r.consecutive_dial_failures++;
                        }
                    }
                }
                return;
            }

            const std::string virtual_peer_key =
                install_outbound_virtual_relay_peer(
                    target_node_id, relay_peer_address, circuit_id);
            std::shared_ptr<PeerInfo> virtual_peer;
            {
                std::lock_guard<std::mutex> lock(peers_mutex_);
                auto it = connected_peers_.find(virtual_peer_key);
                if (it != connected_peers_.end()) {
                    virtual_peer = it->second;
                }
            }
            if (!virtual_peer) return;
            std::cout << "[P2P] relayhints.dial: opened circuit "
                      << std::hex << circuit_id << std::dec
                      << " to " << target_hex << " via "
                      << relay_peer_address << std::endl;
            if (!start_peer_handler_thread(std::move(virtual_peer))) {
                cleanup_peer(virtual_peer_key);
                return;
            }
            {
                std::lock_guard<std::mutex> hints_lock(relay_hints_mutex_);
                auto hit = relay_hints_by_target_.find(target_hex);
                if (hit != relay_hints_by_target_.end()) {
                    for (auto& r : hit->second) {
                        r.consecutive_dial_failures = 0;
                    }
                }
            }
        };

    const uint64_t request_id = SendRelayConnect(
        relay_peer_address, target_node_id, std::move(callback));
    if (request_id == 0) {
        result.status = ManualRelayDialResult::Status::RelayNotConnected;
        return result;
    }

    result.status = ManualRelayDialResult::Status::Submitted;
    result.request_id = request_id;
    return result;
}

// NAT traversal Phase D-2: relay-aware outbound dialing orchestrator.
// See header comment for the full contract; implementation walks
// relay_hints_by_target_, picks targets that aren't already a connected
// peer (direct or virtual) and aren't in the kRelayDialBackoff window,
// then issues SendRelayConnect for each. The completion callback
// installs the outbound virtual peer and kicks the handshake.
namespace {
uint32_t UnixSeconds(std::chrono::system_clock::time_point t) {
    return static_cast<uint32_t>(std::chrono::system_clock::to_time_t(t));
}
// IPv4/IPv6 literal -> addrv2 network type + bytes.
std::string BytesToHex(const std::vector<uint8_t>& bytes);  // defined with the hints file
bool HostToAddrV2(const std::string& host, dinero::p2p::NetworkType* net,
                  std::vector<uint8_t>* bytes) {
    in_addr v4{};
    if (inet_pton(AF_INET, host.c_str(), &v4) == 1) {
        *net = dinero::p2p::NetworkType::IPV4;
        const auto* b = reinterpret_cast<const uint8_t*>(&v4);
        bytes->assign(b, b + 4);
        return true;
    }
    in6_addr v6{};
    if (inet_pton(AF_INET6, host.c_str(), &v6) == 1) {
        *net = dinero::p2p::NetworkType::IPV6;
        const auto* b = reinterpret_cast<const uint8_t*>(&v6);
        bytes->assign(b, b + 16);
        return true;
    }
    return false;
}
}  // namespace

void P2PManager::EnforceHintTargetCap() {
    while (relay_hints_by_target_.size() > kMaxHintTargets) {
        // Evict the stalest target, preferring ones with no signed hint.
        auto victim = relay_hints_by_target_.end();
        bool victim_signed = true;
        std::chrono::steady_clock::time_point victim_seen{};
        for (auto it = relay_hints_by_target_.begin(); it != relay_hints_by_target_.end(); ++it) {
            bool any_signed = false;
            std::chrono::steady_clock::time_point newest{};
            for (const auto& r : it->second) {
                any_signed = any_signed || !r.v2_payload.empty();
                newest = std::max(newest, r.learned_at);
            }
            if (victim == relay_hints_by_target_.end() || (victim_signed && !any_signed) ||
                (victim_signed == any_signed && newest < victim_seen)) {
                victim = it;
                victim_signed = any_signed;
                victim_seen = newest;
            }
        }
        relay_hints_by_target_.erase(victim);
    }
}

bool P2PManager::MakeRoomForHint(std::vector<RelayHintRecord>& bucket, bool incoming_signed) {
    if (bucket.size() < kMaxHintsPerTarget) return true;
    // Oldest unsigned hint goes first; an unsigned hint never evicts the
    // target's own signed one (anyone can send unsigned hints).
    auto victim = std::find_if(bucket.begin(), bucket.end(),
                               [](const RelayHintRecord& r) { return r.v2_payload.empty(); });
    if (victim == bucket.end()) {
        if (!incoming_signed) return false;
        victim = bucket.begin();
    }
    bucket.erase(victim);
    return true;
}

void P2PManager::handle_relay_hint_v2(const std::string& peer_address,
                                      const P2PMessage& message) {
    const uint32_t now_unix = UnixSeconds(clock_->SystemNow());
    {
        // Per-peer budget before any signature work: a flood of fresh
        // identities from one peer must not cost us unbounded CPU.
        std::lock_guard<std::mutex> lock(hint_forwarder_mutex_);
        auto& w = hint_ingest_windows_[peer_address];
        const auto now = clock_->SteadyNow();
        if (w.first.time_since_epoch().count() == 0 || now - w.first >= std::chrono::minutes(1)) {
            w = {now, 0};
        }
        if (++w.second > kHintIngestPerPeerPerMinute) return;
    }
    const auto hint = dinero::p2p::VerifyHint(message.payload, now_unix,
                                              dialback_private_targets_.load());
    if (!hint) {
        hints_v2_rejected_.fetch_add(1, std::memory_order_relaxed);
        std::cout << "[P2P] relayhn2: rejected a hint from " << peer_address
                  << " (bad signature, key or expiry)" << std::endl;
        return;  // forged, tampered or stale: not stored, not forwarded
    }
    if (node_identity_ && hint->node_id == node_identity_->get_node_id_bytes()) return;

    const std::string key = NodeIdHex(hint->node_id);
    {
        std::lock_guard<std::mutex> lock(relay_hints_mutex_);
        auto& bucket = relay_hints_by_target_[key];
        bool refreshed = false;
        for (auto& existing : bucket) {
            if (existing.net == hint->relay_net && existing.relay_addr == hint->relay_addr &&
                existing.relay_port == hint->relay_port) {
                existing.learned_at = clock_->SteadyNow();
                existing.consecutive_dial_failures = 0;
                if (hint->expiry >= existing.v2_expiry) {
                    existing.v2_expiry = hint->expiry;
                    existing.v2_payload = dinero::p2p::WithHop(message.payload, 0);
                }
                refreshed = true;
                break;
            }
        }
        if (!refreshed) {
            RelayHintRecord rec;
            rec.net = hint->relay_net;
            rec.relay_addr = hint->relay_addr;
            rec.relay_port = hint->relay_port;
            rec.learned_at = clock_->SteadyNow();
            rec.v2_expiry = hint->expiry;
            rec.v2_payload = dinero::p2p::WithHop(message.payload, 0);
            if (MakeRoomForHint(bucket, /*incoming_signed=*/true)) bucket.push_back(std::move(rec));
        }
        EnforceHintTargetCap();
    }
    relay_hints_dirty_.store(true, std::memory_order_release);

    bool forward = false;
    {
        std::lock_guard<std::mutex> lock(hint_forwarder_mutex_);
        forward = hint_forwarder_.ShouldForward(*hint, now_unix, clock_->SteadyNow());
    }
    std::cout << "[P2P] relayhn2: stored signed hint for " << key << " via relay "
              << static_cast<int>(hint->relay_net) << ":" << BytesToHex(hint->relay_addr) << ":"
              << hint->relay_port << " from " << peer_address << " (hop " << static_cast<int>(hint->hop)
              << (forward ? ", forwarded" : "") << ")" << std::endl;
    if (forward) {
        SendSignedRelayHint(dinero::p2p::WithHop(message.payload, hint->hop + 1), peer_address);
    }
}

P2PManager::BroadcastStats P2PManager::broadcast_stats() const {
    std::lock_guard<std::mutex> lock(broadcast_mutex_);
    return broadcasts_;
}

void P2PManager::RecordBroadcast(uint64_t BroadcastStats::*field, size_t messages) {
    if (!messages) return;
    const auto now = clock_ ? clock_->SystemNow() : std::chrono::system_clock::now();
    const auto sent = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    std::lock_guard<std::mutex> lock(broadcast_mutex_);
    broadcasts_.*field += messages;
    broadcasts_.last_sent_at = std::max<int64_t>(broadcasts_.last_sent_at, sent);
}

size_t P2PManager::SendSignedRelayHint(const std::vector<uint8_t>& payload,
                                      const std::string& except_peer) {
    P2PMessage msg;
    msg.command = "relayhn2";
    msg.payload = payload;
    std::vector<std::shared_ptr<PeerInfo>> recipients;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [key, peer] : connected_peers_) {
            if (!peer || !peer->is_connected || key == except_peer) continue;
            // NODE_DIALBACK is the v8.2.0 bit: those peers understand relayhn2.
            if (!(peer->service_flags & ServiceFlags::NODE_DIALBACK)) continue;
            recipients.push_back(peer);
        }
    }
    size_t sent = 0;
    for (const auto& peer : recipients) {
        if (send_peer_message(peer.get(), msg)) ++sent;
    }
    return sent;
}

std::string P2PManager::resolve_service_ipv4(const std::string& host) {
    return ResolveIpv4Bounded(host, ResolveIpv4System, [] { return false; },
                              std::chrono::seconds(2)).value_or("");
}

void P2PManager::configure_service_discovery(
    std::shared_ptr<dinero::p2p::ServiceDirectory> directory,
    std::vector<dinero::p2p::ServiceSpec> services, const std::string& snapshot_path) {
    // Called before any network threads start. The local file is an output,
    // never a source of P2P messages or wallet approvals.
    service_directory_ = std::move(directory);
    local_services_ = std::move(services);
    service_snapshot_path_ = snapshot_path;
    if (!service_directory_ && !snapshot_path.empty()) {
        // Never leave a prior mainnet snapshot active after opting out.
        std::error_code ec;
        if (std::filesystem::is_regular_file(snapshot_path, ec)) {
            write_peers_file_atomic(snapshot_path, dinero::p2p::ServiceDirectory{}.Snapshot(0, false), true);
        }
    }
}

void P2PManager::ReceiveService(const std::string& address, const P2PMessage& message) {
    if (!service_directory_ || message.payload.size() > dinero::p2p::kMaxServiceWire) return;
    std::string source;
    const auto now = clock_->SteadyNow();
    {
        std::lock_guard lock(peers_mutex_);
        const auto it = connected_peers_.find(address);
        if (it == connected_peers_.end()) return;
        auto& peer = *it->second;
        if (!peer.is_connected || !peer.release_handshake_complete.load(std::memory_order_acquire) ||
            !peer.identity_proven || !(peer.service_flags & ServiceFlags::NODE_SERVICE_ADS) ||
            !peer.service_budget.TryConsume(1, now) || !service_verify_budget_.TryConsume(1, now)) return;
        source = NodeIdHex(peer.their_node_id);
    }
    service_directory_->Accept(message.payload, MagicBytes(), UnixSeconds(clock_->SystemNow()),
                               false, source);
}

void P2PManager::ServiceDiscoveryTick() {
    if (!service_directory_) return;
    std::lock_guard tick_lock(service_tick_mutex_);
    const auto now = UnixSeconds(clock_->SystemNow());
    if (node_identity_ && !local_services_.empty()) {
        std::string ip;
        for (const auto& [host, port] : get_local_advertised_addresses()) {
            if (!dinero::p2p::PublicServiceIP(host)) continue;
            // Explicit externalip alone is insufficient for automatic publication.
            std::lock_guard lock(reach_mutex_);
            if (!self_reach_->IsVerified({host, port, dinero::p2p::Transport::Tcp,
                                          dinero::p2p::CandidateSource::PeerVote})) continue;
            ip = host;
            if (host.find(':') == std::string::npos) break;
        }
        if (!ip.empty() && (published_service_ip_ != ip || now >= last_service_publication_ + 300)) {
            for (const auto& service : local_services_) {
                const auto packet = dinero::p2p::SignService(*node_identity_, MagicBytes(), service, ip, now);
                service_directory_->Accept(packet, MagicBytes(), now, true);
            }
            published_service_ip_ = ip;
            last_service_publication_ = now;
        }
    }

    if (!service_snapshot_path_.empty()) {
        const auto json = service_directory_->Snapshot(now, dinero::Params().name == "mainnet");
        std::error_code ec;
        if (json != last_service_snapshot_ || !std::filesystem::is_regular_file(service_snapshot_path_, ec)) {
            if (write_peers_file_atomic(service_snapshot_path_, json, /*owner_only=*/true))
                last_service_snapshot_ = json;
        }
    }

    // Each new session receives a bounded catch-up. Every hop re-verifies
    // the original signature. Forwarding does not extend the expiration.
    auto updates = service_directory_->Updates(0, now);
    if (updates.empty()) return;
    struct Recipient { std::string key; std::shared_ptr<PeerInfo> peer; uint64_t cursor; };
    std::vector<Recipient> peers;
    {
        std::lock_guard lock(peers_mutex_);
        for (const auto& [key, peer] : connected_peers_) {
            if (peer->is_connected && peer->release_handshake_complete.load(std::memory_order_acquire) &&
                peer->identity_proven && (peer->service_flags & ServiceFlags::NODE_SERVICE_ADS) &&
                !peer->is_feeler && peer->service_cursor < updates.back().serial) {
                peers.push_back({key, peer, peer->service_cursor});
            }
        }
    }
    const auto try_send = [this](const Recipient& dest, const P2PMessage& message) {
        if (send_would_wait(dest.key)) return false;
        if (dest.peer->quic_direct || dest.peer->via_relay)
            return send_peer_message(dest.peer.get(), message);
        if (!release_peer_allowed(*dest.peer)) return false;
        const auto [fd, socket] = peer_socket(*dest.peer);
        if (fd < 0) return false;
        const auto sender = get_socket_sender(fd);
        SendStep step;
        size_t bytes = 0;
        {
            std::unique_lock lock(sender->mutex, std::try_to_lock);
            if (!lock || sender->message) return false;
            sender->message = std::make_shared<const std::vector<uint8_t>>(message.serialize());
            step = send_some(fd, *sender, bytes);
            if (bytes == 0) {
                sender->message.reset();
                sender->blocked_since.reset();
                return false;
            }
        }
        {
            std::lock_guard lock(peers_mutex_);
            dest.peer->bytes_sent += bytes;
        }
        if (step == SendStep::Blocked) {
            // A frame has already begun. The outbox finishes it on this
            // session only, using the same writer as normal broadcasts.
            OutMsg continuation;
            continuation.peer_id = dest.key;
            continuation.peer = dest.peer;
            continuation.queued_at = std::chrono::steady_clock::now();
            std::lock_guard lock(outbox_mutex_);
            outbox_queue_.push_back(std::move(continuation));
            outbox_cv_.notify_one();
        }
        return step != SendStep::Failed;
    };
    for (const auto& dest : peers) {
        uint64_t sent = dest.cursor;
        size_t budget = 16;
        for (const auto& item : updates) {
            if (item.serial <= dest.cursor) continue;
            if (shutdown_requested_ || !network_active_) return;
            P2PMessage msg{};
            msg.command = "svcann";
            msg.payload = item.wire;
            if (!try_send(dest, msg)) break;
            sent = item.serial;
            if (--budget == 0) break;
        }
        std::lock_guard lock(peers_mutex_);
        dest.peer->service_cursor = sent;
    }
}

void P2PManager::SignedRelayHintsTick(bool force) {
    const auto now = clock_->SteadyNow();
    if (!force && last_signed_hint_round_.time_since_epoch().count() != 0 &&
        now - last_signed_hint_round_ < kSignedHintPeriod) {
        return;
    }
    last_signed_hint_round_ = now;
    const uint32_t now_unix = UnixSeconds(clock_->SystemNow());

    // As a NAT'd target: one freshly signed hint per confirmed relay.
    std::vector<std::vector<uint8_t>> ours;
    if (node_identity_ && listen_enabled_ && !connect_only_) {
        std::vector<std::pair<std::string, uint16_t>> relays;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            for (const auto& [_, peer] : connected_peers_) {
                if (peer && peer->is_connected && peer->is_our_relay && !peer->via_relay) {
                    relays.emplace_back(peer->address, peer->port);
                }
            }
        }
        for (const auto& [host, port] : relays) {
            dinero::p2p::HintFields fields;
            if (!HostToAddrV2(host, &fields.relay_net, &fields.relay_addr)) continue;
            fields.relay_port = port;
            fields.expiry = now_unix + kSignedHintLifetimeSeconds;
            auto payload = dinero::p2p::SignHint(*node_identity_, fields);
            if (!payload.empty()) ours.push_back(std::move(payload));
        }
    }
    // As a relay: re-advertise the signed hints of targets registered here.
    std::vector<std::vector<uint8_t>> registrants;
    {
        std::lock_guard<std::mutex> lock(relay_hints_mutex_);
        for (const auto& [target_hex, hints] : relay_hints_by_target_) {
            std::array<uint8_t, 20> target{};
            if (!DecodeNodeIdHex(target_hex, &target) || !relay_registry_.Lookup(target)) continue;
            for (const auto& h : hints) {
                if (!h.v2_payload.empty() && h.v2_expiry > now_unix) registrants.push_back(h.v2_payload);
            }
        }
    }
    if (!ours.empty() || !registrants.empty()) {
        std::cout << "[P2P] relayhn2: advertising " << ours.size() << " own and "
                  << registrants.size() << " registrant signed hint(s)" << std::endl;
    }
    for (const auto& p : ours) {
        RecordBroadcast(&BroadcastStats::signed_relay_messages, SendSignedRelayHint(p, {}));
    }
    // Forwarded signatures describe other nodes, never our own reachability.
    for (const auto& p : registrants) SendSignedRelayHint(p, {});
}

#ifdef DINERO_TEST_BUILD
size_t P2PManager::test_relay_circuit_count() const {
    std::lock_guard<std::mutex> lock(circuits_mutex_);
    return circuits_.size();
}

size_t P2PManager::test_relay_hint_target_count() const {
    std::lock_guard<std::mutex> lock(relay_hints_mutex_);
    return relay_hints_by_target_.size();
}

size_t P2PManager::test_signed_relay_hint_count(const std::array<uint8_t, 20>& target) const {
    std::lock_guard<std::mutex> lock(relay_hints_mutex_);
    auto it = relay_hints_by_target_.find(NodeIdHex(target));
    if (it == relay_hints_by_target_.end()) return 0;
    return static_cast<size_t>(std::count_if(it->second.begin(), it->second.end(),
                                             [](const auto& r) { return !r.v2_payload.empty(); }));
}

size_t P2PManager::test_relay_hint_count(const std::array<uint8_t, 20>& target) const {
    std::lock_guard<std::mutex> lock(relay_hints_mutex_);
    auto it = relay_hints_by_target_.find(NodeIdHex(target));
    return it == relay_hints_by_target_.end() ? 0 : it->second.size();
}

std::string P2PManager::test_install_quic_relay_peer(
    std::shared_ptr<dinero::network::QuicSession> session, const std::string& relay_address,
    uint64_t circuit_id, std::optional<std::array<uint8_t, 20>> expected_target) {
    auto peer = std::make_shared<PeerInfo>();
    std::ostringstream key;
    key << "relay:" << NodeIdHex(expected_target.value_or(std::array<uint8_t, 20>{})) << ":"
        << std::hex << circuit_id;
    peer->address = key.str();
    peer->user_agent = user_agent_;
    peer->is_outbound = expected_target.has_value();
    peer->socket_fd = -1;
    peer->connected_since = std::chrono::system_clock::now();
    peer->last_message_at = peer->connected_since;
    peer->last_seen = peer->connected_since;
    peer->lifetime_state.store(PeerLifetimeState::RUNNING);
    peer->via_relay = PeerInfo::ViaRelayInfo{
        circuit_id, relay_address,
        static_cast<uint8_t>(expected_target ? P2PMessage::RelayDirection::ClientToTarget
                                             : P2PMessage::RelayDirection::TargetToClient)};
    peer->via_relay->encrypted_quic = true;
    if (expected_target) peer->their_node_id = *expected_target;
    peer->relay_quic_session = std::move(session);
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        connected_peers_[peer->address] = peer;
    }
    if (!start_peer_handler_thread(peer)) return {};
    return peer->address;
}

void P2PManager::test_set_peer_best_height(const std::string& peer_key, uint32_t height) {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    auto it = connected_peers_.find(peer_key);
    if (it != connected_peers_.end()) it->second->best_height = height;
}

void P2PManager::test_set_peer_services(const std::string& peer_key, uint64_t services) {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    auto it = connected_peers_.find(peer_key);
    if (it != connected_peers_.end()) it->second->service_flags = services;
}
#endif

void P2PManager::OrchestrateRelayDials() {
    if (connect_only_) return;
    if (!node_identity_) return;  // can't drive dineroid for the inner handshake

    // Snapshot the side-table + already-connected key set so the rest
    // of the orchestrator runs without holding peers_mutex_ / relay_hints_mutex_.
    std::vector<std::pair<std::string /*hex*/, RelayHintRecord>> candidates;
    std::vector<std::pair<std::string, uint16_t>> relays_to_dial;
    const uint32_t now_unix = UnixSeconds(clock_->SystemNow());
    std::unordered_set<std::string> already_connected_targets_hex;
    std::unordered_set<std::string> connected_peer_addresses;
    size_t current_outbound = 0;  // direct outbound peers
    size_t home_peers = 0;        // relayed/punched outbound peers (kHomePeerSlots)
    const auto now = std::chrono::steady_clock::now();

    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [peer_key, peer] : connected_peers_) {
            if (!peer) continue;
            if (peer->is_outbound) {
                if (peer->is_home_peer()) {
                    home_peers++;
                } else {
                    current_outbound++;
                }
            }
            if (peer->is_connected) {
                connected_peer_addresses.insert(peer_key);
            }
            if (peer->identity_proven) {
                std::ostringstream id_oss;
                id_oss << std::hex << std::setfill('0');
                for (auto b : peer->their_node_id) {
                    id_oss << std::setw(2) << static_cast<unsigned int>(b);
                }
                already_connected_targets_hex.insert(id_oss.str());
            }
        }
    }

    // Relayed dials draw on the home-peer budget, not the direct one: a node
    // with every direct slot full still needs a relayed link to hole-punch
    // from. The cold dials below are ordinary direct peers and stay on the
    // direct budget.
    if (current_outbound >= MAX_OUTBOUND_CONNECTIONS && home_peers >= kHomePeerSlots) {
        return;
    }

    std::string own_node_id_hex;
    {
        const auto own_bytes = node_identity_->get_node_id_bytes();
        std::ostringstream oss;
        oss << std::hex << std::setfill('0');
        for (auto b : own_bytes) {
            oss << std::setw(2) << static_cast<unsigned int>(b);
        }
        own_node_id_hex = oss.str();
    }

    {
        std::lock_guard<std::mutex> hints_lock(relay_hints_mutex_);
        for (const auto& [target_hex, hints] : relay_hints_by_target_) {
            if (hints.empty()) continue;
            if (target_hex == own_node_id_hex) continue;
            if (already_connected_targets_hex.count(target_hex)) continue;
            // Backoff per target — applies even if last attempt succeeded
            // (handshake might have died right after install) or failed.
            auto bo_it = last_relay_dial_attempt_.find(target_hex);
            if (bo_it != last_relay_dial_attempt_.end() &&
                now - bo_it->second < kRelayDialBackoff) {
                continue;
            }
            // Pick the freshest currently usable relay hint. A relay can
            // advertise multiple addresses (for example configured P2P
            // endpoint plus STUN-discovered endpoint); the orchestrator can
            // only send RELAY_CONNECT through a relay peer we are already
            // connected to.
            const RelayHintRecord* best = nullptr;
            const RelayHintRecord* best_signed = nullptr;
            const RelayHintRecord* signed_unconnected = nullptr;
            for (const auto& h : hints) {
                // Only IP hints are dialable (slice 4b ingest accepts all
                // four BIP155 types but TORV3/I2P aren't routable yet).
                const std::string relay_host = HintRelayHost(h.net, h.relay_addr);
                if (relay_host.empty() || h.relay_port == 0) continue;
                const std::string relay_buf =
                    dinero::network::FormatEndpoint(relay_host, h.relay_port);
                const bool is_signed = !h.v2_payload.empty() && h.v2_expiry > now_unix;
                if (connected_peer_addresses.count(relay_buf) == 0) {
                    // Only a target-signed hint may make us dial a relay we
                    // aren't connected to: a legacy hint could name anything.
                    if (is_signed &&
                        (dialback_private_targets_.load() ||
                         dinero::p2p::IsPublicRelayAddress(h.net, h.relay_addr))) {
                        signed_unconnected = &h;
                    }
                    continue;
                }
                if (!best || h.learned_at > best->learned_at) best = &h;
                if (is_signed && (!best_signed || h.learned_at > best_signed->learned_at)) {
                    best_signed = &h;
                }
            }
            // The target signs a hint for every relay that confirmed it, so
            // a connected signed relay beats any legacy hint (stale or
            // forged). An unconnected one is dialed, and the legacy route
            // stays in use until it connects: the dial may never stick.
            if (best_signed) {
                best = best_signed;
            } else if (signed_unconnected) {
                relays_to_dial.emplace_back(
                    HintRelayHost(signed_unconnected->net, signed_unconnected->relay_addr),
                    signed_unconnected->relay_port);
            }
            if (!best) continue;
            candidates.emplace_back(target_hex, *best);
        }
    }

    // For each candidate, verify the relay peer is currently connected
    // (we need an open TCP connection to send RELAY_CONNECT through), then
    // fire SendRelayConnect.
    for (const auto& [target_hex, hint] : candidates) {
        if (home_peers >= kHomePeerSlots) break;

        const std::string relay_peer_address = dinero::network::FormatEndpoint(
            HintRelayHost(hint.net, hint.relay_addr), hint.relay_port);

        bool relay_connected = false;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            auto it = connected_peers_.find(relay_peer_address);
            relay_connected = (it != connected_peers_.end() &&
                               it->second && it->second->is_connected);
        }
        if (!relay_connected) continue;

        // Reconstruct target_node_id from hex for the API + later install.
        std::array<uint8_t, 20> target_node_id{};
        if (target_hex.size() != 40) continue;
        bool decode_ok = true;
        for (size_t i = 0; i < 20; i++) {
            unsigned int byte = 0;
            if (std::sscanf(target_hex.c_str() + (i * 2), "%2x", &byte) != 1) {
                decode_ok = false; break;
            }
            target_node_id[i] = static_cast<uint8_t>(byte);
        }
        if (!decode_ok) continue;

        // Record the attempt BEFORE dispatching so callback failure doesn't
        // open a retry storm window. (Backoff is symmetric on success/failure.)
        last_relay_dial_attempt_[target_hex] = now;

        // SendRelayConnect's completion callback runs on the relay TCP
        // peer's reader thread (when relayack arrives) or on keepalive_loop's
        // thread (when the timeout sweep fires). Both are safe for our
        // install + start_peer_handler_thread sequence.
        auto callback =
            [this, target_node_id, relay_peer_address, target_hex](
                bool ok, uint64_t circuit_id, const std::string& msg) {
                if (!ok || circuit_id == 0) {
                    std::cout << "[P2P] relay-orchestrator: dial via "
                              << relay_peer_address << " to " << target_hex
                              << " failed: " << msg << std::endl;
                    {
                        std::lock_guard<std::mutex> hints_lock(relay_hints_mutex_);
                        auto hit = relay_hints_by_target_.find(target_hex);
                        if (hit != relay_hints_by_target_.end()) {
                            for (auto& r : hit->second) {
                                r.consecutive_dial_failures++;
                            }
                        }
                    }
                    return;
                }
                const std::string virtual_peer_key =
                    install_outbound_virtual_relay_peer(
                        target_node_id, relay_peer_address, circuit_id);
                std::shared_ptr<PeerInfo> virtual_peer;
                {
                    std::lock_guard<std::mutex> lock(peers_mutex_);
                    auto it = connected_peers_.find(virtual_peer_key);
                    if (it != connected_peers_.end()) {
                        virtual_peer = it->second;
                    }
                }
                if (!virtual_peer) return;
                std::cout << "[P2P] relay-orchestrator: opened circuit "
                          << std::hex << circuit_id << std::dec
                          << " to " << target_hex << " via "
                          << relay_peer_address << std::endl;
                if (!start_peer_handler_thread(std::move(virtual_peer))) {
                    cleanup_peer(virtual_peer_key);
                    return;
                }
                {
                    std::lock_guard<std::mutex> hints_lock(relay_hints_mutex_);
                    auto hit = relay_hints_by_target_.find(target_hex);
                    if (hit != relay_hints_by_target_.end()) {
                        for (auto& r : hit->second) {
                            r.consecutive_dial_failures = 0;
                        }
                    }
                }
            };

        uint64_t request_id = SendRelayConnect(
            relay_peer_address, target_node_id, std::move(callback));
        if (request_id != 0) {
            home_peers++;  // optimistically reserve a home-peer slot
        }
    }

    // Connect to relays we only know from signed hints; RELAY_CONNECT
    // follows on a later pass once the connection is up. These run after
    // the RELAY_CONNECTs above: connect_to_peer counts once TCP is accepted,
    // so a speculative dial must not take the slot a working route needs.
    // A hint can name any public address, so these cold dials have a small
    // global budget, and a relay that can't be reached loses every hint
    // naming it for hours.
    for (const auto& [host, port] : relays_to_dial) {
        if (current_outbound >= MAX_OUTBOUND_CONNECTIONS) break;
        const std::string relay_key = dinero::network::FormatEndpoint(host, port);
        auto it = last_hint_relay_dial_.find(relay_key);
        if (it != last_hint_relay_dial_.end() && now < it->second) continue;
        if (!hint_cold_dial_budget_.TryConsume(1, now)) break;
        last_hint_relay_dial_[relay_key] = now + kRelayDialBackoff;
        bool connected = false;
#ifdef DINERO_TEST_BUILD
        if (test_connection_manager_dial_) {
            connected = test_connection_manager_dial_(host, port);
        } else
#endif
        connected = connect_to_peer(host, port);
        if (!connected) {
            last_hint_relay_dial_[relay_key] = now + kHintRelaySkipAfterFailure;
            drop_all_relay_hints_via(relay_key);
            continue;
        }
        current_outbound++;
    }
}

// NAT traversal Phase D-1: kRelayConnectTimeout sweep — fire failure
// callbacks for any pending RELAY_CONNECT that hasn't been ack'd. Called
// from keepalive_loop on its 30s cadence; bounded by pending count.
void P2PManager::SweepRelayConnectTimeouts() {
    const auto now = std::chrono::steady_clock::now();
    std::vector<PendingConnect> timed_out;
    {
        std::lock_guard<std::mutex> lock(originator_mutex_);
        for (auto it = pending_connects_.begin(); it != pending_connects_.end();) {
            if (now - it->second.sent_at >= kRelayConnectTimeout) {
                timed_out.push_back(std::move(it->second));
                it = pending_connects_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& pc : timed_out) {
        if (pc.callback) {
            pc.callback(false, 0,
                        "RELAY_CONNECT timed out after " +
                            std::to_string(kRelayConnectTimeout.count()) + "s");
        }
    }
}

// NAT traversal Phase C3 slice 4b: advertise our active relay
// registrations to peers via the RELAY_HINTS message.
//
// When to send:
//   - We have at least one is_our_relay PeerInfo (i.e., we successfully
//     registered with at least one relay).
//   - The peer we just handshook is NOT one of our own relays (no point
//     telling a relay about itself).
//   - Both sides advertise NODE_DINERO_V2 (slice 1+ protocol).
//
// What goes into the hint:
//   - target_node_id is OUR own node_id (the registrant's identity).
//   - One entry per registered relay, with relay address resolved out
//     of the configured `relayregister=host:port` string. We currently
//     support IPV4 endpoints only — hostnames + IPv6 + TORV3 land in
//     a follow-up alongside the dialer that uses them.
namespace {
// Parse a single "1.2.3.4:port" into a RelayHint.relay_addr + port.
// Returns false on malformed input or non-IPv4 host. Hostnames are
// not resolved here; that needs blocking DNS and is deferred to a
// follow-up alongside slice D.
bool ParseIPv4HostPort(const std::string& hostport,
                       std::array<uint8_t, 4>* out_ip,
                       uint16_t* out_port) {
    std::string host;
    uint16_t parsed_port = 0;
    bool has_port = false;
    if (!dinero::network::SplitEndpoint(hostport, &host, &parsed_port, &has_port) || !has_port) {
        return false;  // also rejects "[v6]:port": this parser is IPv4-only
    }
    int a, b, c, d;
    if (std::sscanf(host.c_str(), "%d.%d.%d.%d", &a, &b, &c, &d) != 4) return false;
    if (a < 0 || a > 255 || b < 0 || b > 255 || c < 0 || c > 255 || d < 0 || d > 255) return false;
    const int port_int = parsed_port;
    (*out_ip)[0] = static_cast<uint8_t>(a);
    (*out_ip)[1] = static_cast<uint8_t>(b);
    (*out_ip)[2] = static_cast<uint8_t>(c);
    (*out_ip)[3] = static_cast<uint8_t>(d);
    *out_port = static_cast<uint16_t>(port_int);
    return true;
}

// Classify an IP-literal host string into its BIP155 network type and
// raw address bytes. Handles IPv4 and IPv6 literals (with or without
// surrounding brackets); returns false for hostnames and onion/i2p names.
bool ClassifyHostLiteral(const std::string& host,
                         dinero::p2p::NetworkType* out_net,
                         std::vector<uint8_t>* out_addr) {
    std::string h = host;
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']') {
        h = h.substr(1, h.size() - 2);
    }
    struct in_addr v4 {};
    if (inet_pton(AF_INET, h.c_str(), &v4) == 1) {
        const auto* b = reinterpret_cast<const uint8_t*>(&v4);
        out_addr->assign(b, b + 4);
        *out_net = dinero::p2p::NetworkType::IPV4;
        return true;
    }
    struct in6_addr v6 {};
    if (inet_pton(AF_INET6, h.c_str(), &v6) == 1) {
        const auto* b = reinterpret_cast<const uint8_t*>(&v6);
        out_addr->assign(b, b + 16);
        *out_net = dinero::p2p::NetworkType::IPV6;
        return true;
    }
    return false;
}

// Split an endpoint string into host + port. Handles bracketed IPv6
// ([::1]:8333 or [::1]), IPv4 (1.2.3.4:8333 or bare), and bare IPv6
// (::1 — no port). port is set to 0 when no valid port is present.
void SplitHostPort(const std::string& s, std::string* host, uint16_t* port) {
    *host = s;
    *port = 0;
    if (s.empty()) return;
    if (s.front() == '[') {
        const auto rb = s.find(']');
        if (rb == std::string::npos) return;  // malformed
        *host = s.substr(1, rb - 1);
        if (rb + 2 < s.size() && s[rb + 1] == ':') {
            int p = 0;
            if (std::sscanf(s.c_str() + rb + 2, "%d", &p) == 1 &&
                p > 0 && p <= 65535) {
                *port = static_cast<uint16_t>(p);
            }
        }
        return;
    }
    const auto first = s.find(':');
    if (first != std::string::npos && first == s.rfind(':')) {
        // Exactly one colon — host:port.
        *host = s.substr(0, first);
        int p = 0;
        if (std::sscanf(s.c_str() + first + 1, "%d", &p) == 1 &&
            p > 0 && p <= 65535) {
            *port = static_cast<uint16_t>(p);
        }
    }
    // 0 colons (bare IPv4/hostname) or >=2 (bare IPv6): host = whole string.
}
}  // namespace

void P2PManager::SendRelayHintsIfApplicable(PeerInfo* peer, uint64_t our_services) {
    if (!peer || !node_identity_) return;
    if (!(peer->service_flags & ServiceFlags::NODE_DINERO_V2) ||
        !(our_services & ServiceFlags::NODE_DINERO_V2)) {
        return;
    }
    // Don't advertise to a peer that IS one of our relays — they
    // already know our registration directly.
    if (peer->is_our_relay) return;

    // Build hints from our currently-registered relays.
    std::vector<P2PMessage::RelayHint> hints;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [_, p] : connected_peers_) {
            if (!p || !p->is_our_relay || !p->is_connected) continue;
            P2PMessage::RelayHint h;
            h.target_node_id = node_identity_->get_node_id_bytes();
            std::array<uint8_t, 4> ip{};
            uint16_t port = 0;
            // Reverse-lookup the relay's host:port string. Use the
            // PeerInfo's to_string() — it's already in canonical
            // "host:port" form.
            if (!ParseIPv4HostPort(p->to_string(), &ip, &port)) {
                continue;  // hostnames / IPv6 deferred
            }
            h.relay_net = dinero::p2p::NetworkType::IPV4;
            h.relay_addr.assign(ip.begin(), ip.end());
            h.relay_port = port;
            hints.push_back(std::move(h));
        }
    }
    if (hints.empty()) return;

    auto msg = P2PMessage::create_relay_hints(hints);
    if (!send_peer_message(peer, msg)) {
        std::cout << "[P2P] relay-hints: send failed to " << peer->to_string() << std::endl;
        return;
    }
    RecordBroadcast(&BroadcastStats::relay_messages);
    std::cout << "[P2P] relay-hints: sent " << hints.size() << " hint(s) to "
              << peer->to_string() << std::endl;
}

std::vector<P2PMessage::RelayHint>
P2PManager::CollectLocalRelayEndpointHints() {
    // Collect (host, port) endpoints we can be reached at as a relay.
    std::vector<std::pair<std::string, uint16_t>> endpoints;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        endpoints = advertised_addresses_;
    }

    // In regtest-only netns harnesses the relay endpoint is intentionally a
    // private namespace address. add_advertised_address() correctly rejects it
    // as non-routable, so fall back to the configured externalip only there.
    const auto& params = dinero::Params();
    const bool regtest =
        params.name == "regtest" || params.network_id == "regtest";
    if (endpoints.empty() && regtest && !external_ip_.empty()) {
        std::string host;
        uint16_t port = 0;
        SplitHostPort(external_ip_, &host, &port);
        if (port == 0) port = listen_port_;
        endpoints.emplace_back(std::move(host), port);
    }

    // Build BIP155-typed hint address fields. IPv4 and IPv6 literals are
    // both emitted; hostnames and onion/i2p hosts are skipped —
    // advertised_addresses_ only ever carries routable IP literals.
    // target_node_id is left unset for the caller to fill in.
    std::vector<P2PMessage::RelayHint> hints;
    hints.reserve(endpoints.size());
    for (const auto& [host, port] : endpoints) {
        if (port == 0) continue;
        dinero::p2p::NetworkType net = dinero::p2p::NetworkType::Unknown;
        std::vector<uint8_t> addr;
        if (!ClassifyHostLiteral(host, &net, &addr)) {
            continue;
        }
        P2PMessage::RelayHint hint;
        hint.relay_net = net;
        hint.relay_addr = std::move(addr);
        hint.relay_port = port;
        hints.push_back(std::move(hint));
    }
    return hints;
}

void P2PManager::AdvertiseRegisteredRelayTarget(
    const std::array<uint8_t, 20>& target_node_id,
    const std::string& registrant_peer_address) {
    std::vector<P2PMessage::RelayHint> hints = CollectLocalRelayEndpointHints();
    for (auto& hint : hints) {
        hint.target_node_id = target_node_id;
    }
    if (hints.empty()) {
        std::cout << "[P2P] relay-hints: no usable local relay endpoint to "
                  << "advertise for registered target "
                  << NodeIdHex(target_node_id) << std::endl;
        return;
    }

    std::vector<std::shared_ptr<PeerInfo>> recipients;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [key, peer] : connected_peers_) {
            if (!peer || !peer->is_connected) continue;
            if (key == registrant_peer_address) continue;
            if (!(peer->service_flags & ServiceFlags::NODE_DINERO_V2)) continue;
            recipients.push_back(peer);
        }
    }
    if (recipients.empty()) return;

    auto msg = P2PMessage::create_relay_hints(hints);
    size_t sent = 0;
    for (const auto& recipient : recipients) {
        if (send_peer_message(recipient.get(), msg)) {
            sent++;
        }
    }
    if (sent > 0) {
        std::cout << "[P2P] relay-hints: advertised registered target "
                  << NodeIdHex(target_node_id) << " to " << sent
                  << " peer(s)" << std::endl;
    }
}

void P2PManager::SendRelayRegistryToNewPeer(PeerInfo* peer) {
    if (!peer) return;
    if (!(peer->service_flags & ServiceFlags::NODE_DINERO_V2)) return;

    // Not a relay, or nothing registered with us yet — nothing to catch up.
    const auto registrations = relay_registry_.SnapshotValid();
    if (registrations.empty()) return;

    const std::vector<P2PMessage::RelayHint> endpoints =
        CollectLocalRelayEndpointHints();
    if (endpoints.empty()) return;  // no routable relay endpoint of our own

    std::vector<P2PMessage::RelayHint> hints;
    hints.reserve(registrations.size() * endpoints.size());
    for (const auto& reg : registrations) {
        for (const auto& endpoint : endpoints) {
            P2PMessage::RelayHint hint = endpoint;
            hint.target_node_id = reg.node_id;
            hints.push_back(std::move(hint));
        }
    }
    if (hints.empty()) return;

    auto msg = P2PMessage::create_relay_hints(hints);
    if (send_peer_message(peer, msg)) {
        std::cout << "[P2P] relay-hints: sent registry catch-up ("
                  << registrations.size() << " target(s)) to "
                  << peer->to_string() << std::endl;
    }
}

// Phase 2b: snapshot the relay-hint table for the relay_hints.list RPC.
// Acquires relay_hints_mutex_ once to copy the map into value types, then
// releases before any JSON construction happens.
P2PManager::RelayHintRpcSnapshot
P2PManager::SnapshotRelayHintsForRpc() const {
    RelayHintRpcSnapshot out;
    out.ttl_seconds =
        static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(kHintTtl).count());
    out.max_failures = kHintMaxFailures;
    const auto now = clock_->SteadyNow();
    std::lock_guard<std::mutex> lock(relay_hints_mutex_);
    out.entries.reserve(relay_hints_by_target_.size());
    for (const auto& [target_hex, records] : relay_hints_by_target_) {
        RelayHintRpcTarget t;
        t.target_hex = target_hex;
        t.endpoints.reserve(records.size());
        for (const auto& r : records) {
            RelayHintRpcEndpoint ep;
            ep.net  = r.net;
            ep.addr = r.relay_addr;
            ep.port = r.relay_port;
            const auto age_raw = std::chrono::duration_cast<std::chrono::seconds>(
                now - r.learned_at).count();
            ep.age_seconds = age_raw < 0 ? 0 : static_cast<uint64_t>(age_raw);
            ep.dial_failures = r.consecutive_dial_failures;
            const bool age_critical =
                ep.age_seconds * 10 >= out.ttl_seconds * 8;  // age >= 0.8 * TTL
            const bool fail_critical =
                r.consecutive_dial_failures >= kHintMaxFailures - 1;
            ep.near_eviction = age_critical || fail_critical;
            t.endpoints.push_back(std::move(ep));
        }
        out.entries.push_back(std::move(t));
    }
    return out;
}

void P2PManager::handle_relay_hints(const std::string& peer_address,
                                    const P2PMessage& message) {
    const auto& payload = message.payload;
    if (payload.empty()) return;

    // Wire format (matches create_relay_hints):
    //   count_compact | { target_node_id_20 | net_type_1 | addr_len_1
    //                     | addr_bytes | port_2BE } × count
    size_t offset = 0;
    // CompactSize varint decode (same shape as addr_v2's WriteCompactSize).
    uint64_t count = 0;
    if (offset >= payload.size()) return;
    {
        uint8_t marker = payload[offset++];
        if (marker < 253) {
            count = marker;
        } else if (marker == 253) {
            if (offset + 2 > payload.size()) return;
            count = static_cast<uint64_t>(payload[offset]) |
                    (static_cast<uint64_t>(payload[offset + 1]) << 8);
            offset += 2;
        } else if (marker == 254) {
            if (offset + 4 > payload.size()) return;
            count = 0;
            for (int i = 0; i < 4; i++) {
                count |= static_cast<uint64_t>(payload[offset + i]) << (i * 8);
            }
            offset += 4;
        } else {
            if (offset + 8 > payload.size()) return;
            count = 0;
            for (int i = 0; i < 8; i++) {
                count |= static_cast<uint64_t>(payload[offset + i]) << (i * 8);
            }
            offset += 8;
        }
    }
    if (count > 100) return;  // sanity cap on hint count per message

    // Determine source category once for the whole message (all hints share
    // the same sender). Safe to read is_our_relay outside the hint loop.
    bool sender_is_relay = false;
    {
        std::lock_guard<std::mutex> plk(peers_mutex_);
        auto pit = connected_peers_.find(peer_address);
        if (pit != connected_peers_.end() && pit->second) {
            sender_is_relay = pit->second->is_our_relay;
        }
    }

    int ingested = 0;
    for (uint64_t i = 0; i < count; i++) {
        if (offset + 20 + 1 + 1 > payload.size()) return;
        std::array<uint8_t, 20> target_node_id{};
        std::copy_n(payload.begin() + offset, 20, target_node_id.begin());
        offset += 20;
        const uint8_t net_byte = payload[offset++];
        const uint8_t addr_len = payload[offset++];
        if (offset + addr_len + 2 > payload.size()) return;

        // Validate per-network expected length; skip malformed entries
        // but DON'T fail the rest of the payload.
        dinero::p2p::NetworkType net = dinero::p2p::NetworkType::Unknown;
        switch (net_byte) {
            case static_cast<uint8_t>(dinero::p2p::NetworkType::IPV4):  net = dinero::p2p::NetworkType::IPV4;  break;
            case static_cast<uint8_t>(dinero::p2p::NetworkType::IPV6):  net = dinero::p2p::NetworkType::IPV6;  break;
            case static_cast<uint8_t>(dinero::p2p::NetworkType::TORV3): net = dinero::p2p::NetworkType::TORV3; break;
            case static_cast<uint8_t>(dinero::p2p::NetworkType::I2P):   net = dinero::p2p::NetworkType::I2P;   break;
            default: break;
        }
        size_t expected = 0;
        const bool len_ok = dinero::p2p::NetworkTypeExpectedLength(net, &expected) && addr_len == expected;

        if (len_ok) {
            RelayHintRecord rec;
            rec.net = net;
            rec.relay_addr.assign(payload.begin() + offset,
                                  payload.begin() + offset + addr_len);
            // Port is BE per BIP155 convention; matches create_relay_hints.
            rec.relay_port = (static_cast<uint16_t>(payload[offset + addr_len]) << 8) |
                             static_cast<uint16_t>(payload[offset + addr_len + 1]);
            std::ostringstream id_hex;
            id_hex << std::hex << std::setfill('0');
            for (auto b : target_node_id) {
                id_hex << std::setw(2) << static_cast<unsigned int>(b);
            }
            const std::string key = id_hex.str();

            {
                std::lock_guard<std::mutex> lock(relay_hints_mutex_);
                auto& bucket = relay_hints_by_target_[key];
                // Dedup by (net, relay_addr, relay_port): refresh learned_at
                // and reset the failure counter on duplicate; otherwise append.
                // Cap to kMaxHintsPerTarget (oldest evicted on overflow).
                bool refreshed = false;
                for (auto& existing : bucket) {
                    if (existing.net == rec.net &&
                        existing.relay_addr == rec.relay_addr &&
                        existing.relay_port == rec.relay_port) {
                        existing.learned_at = clock_->SteadyNow();
                        existing.consecutive_dial_failures = 0;
                        refreshed = true;
                        break;
                    }
                }
                if (!refreshed && MakeRoomForHint(bucket, /*incoming_signed=*/false)) {
                    rec.learned_at = clock_->SteadyNow();
                    rec.consecutive_dial_failures = 0;
                    bucket.push_back(std::move(rec));
                }
                if (bucket.empty()) relay_hints_by_target_.erase(key);
                EnforceHintTargetCap();
            }
            // Source-tag counter: RelayPush if the sender is a configured
            // relay (is_our_relay), Self otherwise (Phase 1a heuristic).
            if (sender_is_relay) {
                hints_received_relay_.fetch_add(1);
            } else {
                hints_received_self_.fetch_add(1);
            }
            ingested++;
        }
        offset += addr_len + 2;  // skip addr + port even on malformed
    }

    if (ingested > 0) {
        relay_hints_dirty_.store(true, std::memory_order_release);
        std::cout << "[P2P] relay-hints: ingested " << ingested << " hint(s) from "
                  << peer_address << " (side-table now covers "
                  << relay_hints_by_target_.size() << " target(s))"
                  << std::endl;
    }
}

// NAT traversal Phase C3 slice 4a: outbound RELAY_REGISTER on a freshly-
// handshaked peer if (and only if) that peer is in our configured-relays
// list AND dineroid succeeded (identity_proven=true). We sign over the
// remote peer's version nonce — which we captured as peer->their_nonce —
// so the relay can verify against the nonce IT sent. Signing failures
// are non-fatal: peer stays connected as a regular peer, we just won't
// be reachable via this relay until the next reconnect.
//
// Lookup is O(N) over configured_relay_endpoints_ (capped at ~3 entries
// in practice). Per-handshake cost is negligible.
void P2PManager::SendRelayRegisterIfConfigured(PeerInfo* peer) {
    if (connect_only_ || !listen_enabled_) return;
    if (!peer || !node_identity_) return;
    if (!peer->identity_proven) return;       // need dineroid to have run

    std::vector<std::string> endpoints;
    {
        std::lock_guard<std::mutex> lock(relay_endpoints_mutex_);
        endpoints = configured_relay_endpoints_;
    }
    if (endpoints.empty()) return;

    // Match peer->to_string() (e.g. "173.249.200.59:20999") against the
    // designated relay list (already lowercased). Both lowercased.
    std::string key = peer->to_string();
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    bool matched = false;
    for (const auto& ep : endpoints) {
        if (ep == key) { matched = true; break; }
    }
    if (!matched) return;

    auto msg = P2PMessage::create_relay_register(
        *node_identity_, peer->their_nonce, kRelayRegisterTtlSeconds);
    if (msg.payload.empty()) {
        std::cout << "[P2P] relay-register: signing failed for " << key
                  << " — will retry next handshake" << std::endl;
        return;
    }
    if (!SendRelayRegister(peer, msg)) {
        std::cout << "[P2P] relay-register: send failed to " << key << std::endl;
        return;
    }
    std::cout << "[P2P] relay-register: sent to " << key << " (ttl="
              << kRelayRegisterTtlSeconds << "s)" << std::endl;
}

bool P2PManager::SendRelayRegister(PeerInfo* peer, const P2PMessage& message) {
    // Counted only once the relay acks (relayrok); see RelayRegistrationTick.
    // Waiting for the ack starts before the send: it can be here before the
    // send returns, and one that nobody waits for is ignored.
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        peer->relay_register_pending = true;
        peer->relay_register_pending_since = clock_->SteadyNow();
    }
    if (!send_peer_message(peer, message)) {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        peer->relay_register_pending = false;
        return false;
    }
    peer->last_register_sent_at = clock_->SteadyNow();
    return true;
}

// NAT traversal Phase C3 slice 4a: walk connected peers and re-send
// RELAY_REGISTER on every is_our_relay connection whose last register
// is older than kRelayRegisterRefreshInterval. Called from
// keepalive_loop on its 30s tick — refresh interval is 1h, so most
// ticks no-op. Sign-and-send work is bounded by configured-relay count.
//
// Per the relay-side validation in handle_relay_register, the nonce
// MUST equal the relay's their_nonce-as-seen-by-us (i.e. peer->their_nonce
// from our local PeerInfo). Reusing the same nonce across refreshes is
// fine — slice 2 doesn't reject duplicates, and the connection is
// still the same (replay-binding is per-connection).
void P2PManager::RefreshRelayRegistrations() {
    if (connect_only_ || !listen_enabled_) return;
    if (!node_identity_) return;
    {
        std::lock_guard<std::mutex> lock(relay_endpoints_mutex_);
        if (configured_relay_endpoints_.empty()) return;
    }

    const auto now = clock_->SteadyNow();
    std::vector<std::shared_ptr<PeerInfo>> due;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [_, peer] : connected_peers_) {
            if (!peer || !peer->is_our_relay || !peer->is_connected) continue;
            if (now - peer->last_register_sent_at >= kRelayRegisterRefreshInterval) {
                due.push_back(peer);
            }
        }
    }
    for (const auto& peer : due) {
        auto msg = P2PMessage::create_relay_register(
            *node_identity_, peer->their_nonce, kRelayRegisterTtlSeconds);
        if (msg.payload.empty()) continue;
        // A relay that stopped serving won't ack; RelayRegistrationTick
        // then drops it like an unconfirmed one.
        if (SendRelayRegister(peer.get(), msg)) {
            std::cout << "[P2P] relay-register: refreshed " << peer->to_string()
                      << " (ttl=" << kRelayRegisterTtlSeconds << "s)" << std::endl;
        }
    }
}

// NAT traversal Phase 1A.2 / BIP155: sendaddrv2 has empty payload — its
// mere presence is the negotiation that both peers speak addrv2.
P2PMessage P2PMessage::create_sendaddrv2() {
    P2PMessage msg;
    msg.command = "sendaddrv2";
    msg.payload.clear();
    return msg;
}

// NAT traversal Phase 1A.2 / BIP155: typed addr-v2 message body. Delegates
// the wire format to dinero::p2p::EncodeAddrV2 so the encoder is shared
// with any unit tests that might need it independently of the P2P frame.
P2PMessage P2PMessage::create_addrv2(const std::vector<dinero::p2p::AddrV2Entry>& entries) {
    P2PMessage msg;
    msg.command = "addrv2";
    msg.payload = dinero::p2p::EncodeAddrV2(entries);
    return msg;
}

P2PMessage P2PMessage::create_dineroid(const dinero::daemon::NodeIdentity& identity,
                                       uint64_t nonce_to_sign,
                                       const std::array<uint8_t, 32>* binding) {
    P2PMessage msg;
    msg.command = "dineroid";

    const auto& pubkey = identity.get_pubkey_bytes();
    // The identity is uninitialized if get_pubkey_bytes returns all zeros —
    // the daemon would have failed earlier on missing keys, but stay defensive.
    bool pubkey_is_zero = true;
    for (auto b : pubkey) { if (b != 0) { pubkey_is_zero = false; break; } }
    if (pubkey_is_zero) {
        return msg;  // empty payload; caller must check and skip
    }

    std::vector<uint8_t> signed_bytes(8);
    for (int i = 0; i < 8; i++) {
        signed_bytes[i] = static_cast<uint8_t>((nonce_to_sign >> (i * 8)) & 0xFF);
    }
    if (binding) signed_bytes.insert(signed_bytes.end(), binding->begin(), binding->end());
    auto sig = identity.sign_bytes(signed_bytes.data(), signed_bytes.size());
    if (sig.empty() || sig.size() > 72) {
        return msg;  // signing failure; caller must check and skip
    }

    msg.payload.reserve(33 + 1 + sig.size() + 1);
    msg.payload.insert(msg.payload.end(), pubkey.begin(), pubkey.end());
    msg.payload.push_back(static_cast<uint8_t>(sig.size()));
    msg.payload.insert(msg.payload.end(), sig.begin(), sig.end());
    if (binding) msg.payload.push_back(kDineroIdV2);
    return msg;
}

P2PMessage P2PMessage::create_ping(uint64_t nonce) {
    P2PMessage msg;
    msg.command = "ping";

    // 8-byte nonce
    for (int i = 0; i < 8; i++) {
        msg.payload.push_back((nonce >> (i * 8)) & 0xFF);
    }

    return msg;
}

P2PMessage P2PMessage::create_ping(uint64_t nonce, uint32_t validated_height) {
    P2PMessage msg = create_ping(nonce);

    // Extended field: sender's validated chain height (4 bytes LE). Legacy
    // peers parse only the leading 8-byte nonce and ignore the extra bytes.
    for (int i = 0; i < 4; i++) {
        msg.payload.push_back((validated_height >> (i * 8)) & 0xFF);
    }

    return msg;
}

P2PMessage P2PMessage::create_pong(uint64_t nonce) {
    P2PMessage msg;
    msg.command = "pong";
    
    // 8-byte nonce
    for (int i = 0; i < 8; i++) {
        msg.payload.push_back((nonce >> (i * 8)) & 0xFF);
    }
    
    return msg;
}

P2PMessage P2PMessage::create_getaddr() {
    P2PMessage msg;
    msg.command = "getaddr";
    msg.payload.clear();
    return msg;
}

P2PMessage P2PMessage::create_addr(const std::vector<PeerInfo>& peers) {
    P2PMessage msg;
    msg.command = "addr";
    
    // Count (1 byte for simplicity)
    msg.payload.push_back(static_cast<uint8_t>(std::min(peers.size(), size_t(255))));
    
    // Peer addresses
    for (size_t i = 0; i < std::min(peers.size(), size_t(255)); i++) {
        const auto& peer = peers[i];
        
        // IP address (simplified - just store as string length + string)
        msg.payload.push_back(static_cast<uint8_t>(peer.address.length()));
        for (char c : peer.address) {
            msg.payload.push_back(static_cast<uint8_t>(c));
        }
        
        // Port (2 bytes)
        msg.payload.push_back(peer.port & 0xFF);
        msg.payload.push_back((peer.port >> 8) & 0xFF);
    }
    
    return msg;
}

P2PMessage P2PMessage::create_inv(const std::vector<std::string>& hashes, const std::string& type) {
    P2PMessage msg;
    msg.command = "inv";

    // Binary format: count(1) + [type(4) + hash(32)]*count.
    // Supports: tx, block, utreexo_tx, utreexo_block.
    uint32_t inv_type = ResolveInventoryType(type);

    msg.payload.reserve(1 + hashes.size() * 36);
    msg.payload.push_back(static_cast<uint8_t>(hashes.size()));

    for (const auto& hex_hash : hashes) {
        // Append type (4 bytes, little-endian)
        msg.payload.push_back(inv_type & 0xFF);
        msg.payload.push_back((inv_type >> 8) & 0xFF);
        msg.payload.push_back((inv_type >> 16) & 0xFF);
        msg.payload.push_back((inv_type >> 24) & 0xFF);

        // Convert hex to binary (32 bytes)
        for (size_t i = 0; i < 64 && i < hex_hash.size(); i += 2) {
            uint8_t byte = 0;
            char c1 = hex_hash[i];
            char c2 = (i + 1 < hex_hash.size()) ? hex_hash[i + 1] : '0';
            byte = ((c1 >= 'a' ? c1 - 'a' + 10 : c1 >= 'A' ? c1 - 'A' + 10 : c1 - '0') << 4) |
                   (c2 >= 'a' ? c2 - 'a' + 10 : c2 >= 'A' ? c2 - 'A' + 10 : c2 - '0');
            msg.payload.push_back(byte);
        }
        // Pad if hash was shorter than 64 hex chars
        while (msg.payload.size() < 1 + (static_cast<size_t>(&hex_hash - &hashes[0]) + 1) * 36) {
            msg.payload.push_back(0);
        }
    }

    return msg;
}

P2PMessage P2PMessage::create_getdata(const std::vector<std::string>& hashes, const std::string& type) {
    P2PMessage msg;
    msg.command = "getdata";

    // Binary format: count(1) + [type(4) + hash(32)]*count.
    // Supports: tx, block, utreexo_tx, utreexo_block.
    uint32_t inv_type = ResolveInventoryType(type);

    msg.payload.reserve(1 + hashes.size() * 36);
    msg.payload.push_back(static_cast<uint8_t>(hashes.size()));

    for (const auto& hex_hash : hashes) {
        // Append type (4 bytes, little-endian)
        msg.payload.push_back(inv_type & 0xFF);
        msg.payload.push_back((inv_type >> 8) & 0xFF);
        msg.payload.push_back((inv_type >> 16) & 0xFF);
        msg.payload.push_back((inv_type >> 24) & 0xFF);

        // Convert hex to binary (32 bytes)
        for (size_t i = 0; i < 64 && i < hex_hash.size(); i += 2) {
            uint8_t byte = 0;
            char c1 = hex_hash[i];
            char c2 = (i + 1 < hex_hash.size()) ? hex_hash[i + 1] : '0';
            byte = ((c1 >= 'a' ? c1 - 'a' + 10 : c1 >= 'A' ? c1 - 'A' + 10 : c1 - '0') << 4) |
                   (c2 >= 'a' ? c2 - 'a' + 10 : c2 >= 'A' ? c2 - 'A' + 10 : c2 - '0');
            msg.payload.push_back(byte);
        }
        // Pad if hash was shorter than 64 hex chars
        while (msg.payload.size() < 1 + (static_cast<size_t>(&hex_hash - &hashes[0]) + 1) * 36) {
            msg.payload.push_back(0);
        }
    }

    return msg;
}

// Binary INV: takes raw hash bytes directly (no hex conversion)
P2PMessage P2PMessage::create_inv_binary(const uint8_t* hash, size_t hash_len, uint32_t inv_type) {
    P2PMessage msg;
    msg.command = "inv";

    // Binary format: count(1) + type(4) + hash(32)
    msg.payload.reserve(37);
    msg.payload.push_back(1);  // count = 1

    // Type (4 bytes, little-endian)
    msg.payload.push_back(inv_type & 0xFF);
    msg.payload.push_back((inv_type >> 8) & 0xFF);
    msg.payload.push_back((inv_type >> 16) & 0xFF);
    msg.payload.push_back((inv_type >> 24) & 0xFF);

    // Hash (32 bytes, raw)
    for (size_t i = 0; i < 32 && i < hash_len; ++i) {
        msg.payload.push_back(hash[i]);
    }
    // Pad if needed
    for (size_t i = hash_len; i < 32; ++i) {
        msg.payload.push_back(0);
    }

    return msg;
}

// Binary GETDATA: takes raw hash bytes directly
P2PMessage P2PMessage::create_getdata_binary(const uint8_t* hash, size_t hash_len, uint32_t inv_type) {
    P2PMessage msg;
    msg.command = "getdata";

    // Binary format: count(1) + type(4) + hash(32)
    msg.payload.reserve(37);
    msg.payload.push_back(1);  // count = 1

    // Type (4 bytes, little-endian)
    msg.payload.push_back(inv_type & 0xFF);
    msg.payload.push_back((inv_type >> 8) & 0xFF);
    msg.payload.push_back((inv_type >> 16) & 0xFF);
    msg.payload.push_back((inv_type >> 24) & 0xFF);

    // Hash (32 bytes, raw)
    for (size_t i = 0; i < 32 && i < hash_len; ++i) {
        msg.payload.push_back(hash[i]);
    }
    // Pad if needed
    for (size_t i = hash_len; i < 32; ++i) {
        msg.payload.push_back(0);
    }

    return msg;
}

// Phase C.2: Block transmission
P2PMessage P2PMessage::create_block(const std::string& block_hex) {
    P2PMessage msg;
    msg.command = "block";

    // Convert hex string to bytes
    msg.payload.reserve(block_hex.size() / 2);
    for (size_t i = 0; i < block_hex.size(); i += 2) {
        if (i + 1 < block_hex.size()) {
            std::string byte_str = block_hex.substr(i, 2);
            try {
                // Use strtol for safer conversion
                char* end_ptr = nullptr;
                long val = std::strtol(byte_str.c_str(), &end_ptr, 16);
                if (end_ptr != byte_str.c_str() + 2) {
                    std::cerr << "[P2P] Invalid hex byte in block: '" << byte_str << "' at position " << i << std::endl;
                    continue;
                }
                msg.payload.push_back(static_cast<uint8_t>(val));
            } catch (const std::exception& e) {
                std::cerr << "[P2P] Hex conversion error at position " << i << ": " << e.what() << std::endl;
            }
        }
    }

    return msg;
}

// Phase C.3: Headers-first sync
P2PMessage P2PMessage::create_getheaders(const std::vector<std::string>& locator) {
    P2PMessage msg;
    msg.command = "getheaders";

    // Bitcoin wire format: version(4) + varint(count) + hashes(32*count) + stophash(32)

    // Helper to encode varint
    auto encode_varint = [](std::vector<uint8_t>& out, uint64_t value) {
        if (value < 0xFD) {
            out.push_back(static_cast<uint8_t>(value));
        } else if (value <= 0xFFFF) {
            out.push_back(0xFD);
            out.push_back(static_cast<uint8_t>(value & 0xFF));
            out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
        } else {
            out.push_back(0xFE);
            for (int i = 0; i < 4; i++) {
                out.push_back(static_cast<uint8_t>((value >> (i * 8)) & 0xFF));
            }
        }
    };

    // Helper to convert hex string to bytes
    auto hex_to_bytes = [](const std::string& hex) -> std::vector<uint8_t> {
        std::vector<uint8_t> bytes;
        for (size_t i = 0; i + 1 < hex.size(); i += 2) {
            uint8_t byte = 0;
            char c1 = hex[i], c2 = hex[i + 1];
            if (c1 >= '0' && c1 <= '9') byte = (c1 - '0') << 4;
            else if (c1 >= 'a' && c1 <= 'f') byte = (c1 - 'a' + 10) << 4;
            else if (c1 >= 'A' && c1 <= 'F') byte = (c1 - 'A' + 10) << 4;
            if (c2 >= '0' && c2 <= '9') byte |= (c2 - '0');
            else if (c2 >= 'a' && c2 <= 'f') byte |= (c2 - 'a' + 10);
            else if (c2 >= 'A' && c2 <= 'F') byte |= (c2 - 'A' + 10);
            bytes.push_back(byte);
        }
        return bytes;
    };

    // Version (4 bytes, little-endian) - use protocol version 70016
    uint32_t version = 70016;
    for (int i = 0; i < 4; i++) {
        msg.payload.push_back(static_cast<uint8_t>((version >> (i * 8)) & 0xFF));
    }

    // Hash count (varint)
    encode_varint(msg.payload, locator.size());

    // Locator hashes (32 bytes each, in wire order)
    for (const auto& hash_hex : locator) {
        auto hash_bytes = hex_to_bytes(hash_hex);
        if (hash_bytes.size() == 32) {
            msg.payload.insert(msg.payload.end(), hash_bytes.begin(), hash_bytes.end());
        } else {
            // Pad with zeros if hash is wrong size
            msg.payload.insert(msg.payload.end(), 32, 0);
        }
    }

    // Stop hash (32 bytes of zeros = get all headers)
    msg.payload.insert(msg.payload.end(), 32, 0);

    return msg;
}

P2PMessage P2PMessage::create_headers(const std::vector<std::string>& header_hexes) {
    P2PMessage msg;
    msg.command = "headers";

    // Bitcoin wire format: varint(count) + (header_bytes + varint(0))*N
    // Each header is followed by a tx_count varint (always 0 for headers message)
    // Max 2000 headers per message (Bitcoin standard)

    size_t count = std::min(header_hexes.size(), size_t(2000));

    // Helper to encode varint
    auto encode_varint = [](std::vector<uint8_t>& out, uint64_t value) {
        if (value < 0xFD) {
            out.push_back(static_cast<uint8_t>(value));
        } else if (value <= 0xFFFF) {
            out.push_back(0xFD);
            out.push_back(static_cast<uint8_t>(value & 0xFF));
            out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
        } else if (value <= 0xFFFFFFFF) {
            out.push_back(0xFE);
            for (int i = 0; i < 4; i++) {
                out.push_back(static_cast<uint8_t>((value >> (i * 8)) & 0xFF));
            }
        } else {
            out.push_back(0xFF);
            for (int i = 0; i < 8; i++) {
                out.push_back(static_cast<uint8_t>((value >> (i * 8)) & 0xFF));
            }
        }
    };

    // Helper to decode hex string to bytes
    auto hex_to_bytes = [](const std::string& hex) -> std::vector<uint8_t> {
        std::vector<uint8_t> bytes;
        for (size_t i = 0; i + 1 < hex.size(); i += 2) {
            uint8_t byte = 0;
            for (int j = 0; j < 2; j++) {
                char c = hex[i + j];
                byte <<= 4;
                if (c >= '0' && c <= '9') byte |= (c - '0');
                else if (c >= 'a' && c <= 'f') byte |= (c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') byte |= (c - 'A' + 10);
            }
            bytes.push_back(byte);
        }
        return bytes;
    };

    // Build payload
    std::vector<uint8_t> payload;

    // Header count (varint)
    encode_varint(payload, count);

    // Each header followed by tx_count = 0
    for (size_t i = 0; i < count; i++) {
        std::vector<uint8_t> header_bytes = hex_to_bytes(header_hexes[i]);
        payload.insert(payload.end(), header_bytes.begin(), header_bytes.end());

        // tx_count = 0 (varint)
        payload.push_back(0x00);
    }

    msg.payload = payload;
    return msg;
}

std::vector<uint8_t> P2PMessage::serialize() const {
    std::vector<uint8_t> result;

    // Magic bytes (4 bytes) — read from chainparams via MagicBytes() so
    // the wire format always matches what consensus / SelectParams set.
    const uint32_t magic = MagicBytes();
    for (int i = 0; i < 4; i++) {
        result.push_back((magic >> (i * 8)) & 0xFF);
    }
    
    // Command (12 bytes, null-padded)
    for (size_t i = 0; i < 12; i++) {
        if (i < command.length()) {
            result.push_back(static_cast<uint8_t>(command[i]));
        } else {
            result.push_back(0);
        }
    }
    
    // Payload length (4 bytes)
    uint32_t payload_len = static_cast<uint32_t>(payload.size());
    for (int i = 0; i < 4; i++) {
        result.push_back((payload_len >> (i * 8)) & 0xFF);
    }
    
    // Checksum (4 bytes) - first 4 bytes of double-SHA256 (Bitcoin protocol)
    std::vector<uint8_t> hash = Dinero::Common::double_sha256_raw(payload.data(), payload.size());
    // Bitcoin checksum is first 4 bytes of double-SHA256, little-endian
    for (int i = 0; i < 4; i++) {
        result.push_back(hash[i]);
    }
    
    // Payload
    result.insert(result.end(), payload.begin(), payload.end());
    
    return result;
}

std::unique_ptr<P2PMessage> P2PMessage::deserialize(const std::vector<uint8_t>& data) {
    if (data.size() < 24) return nullptr; // Minimum header size
    
    // Check magic bytes
    uint32_t magic = 0;
    for (int i = 0; i < 4; i++) {
        magic |= (static_cast<uint32_t>(data[i]) << (i * 8));
    }
    if (magic != MagicBytes()) return nullptr;
    
    auto msg = std::make_unique<P2PMessage>();
    
    // Extract command (12 bytes)
    msg->command.clear();
    for (size_t i = 4; i < 16; i++) {
        if (data[i] != 0) {
            msg->command += static_cast<char>(data[i]);
        }
    }
    
    // Extract payload length
    uint32_t payload_len = 0;
    for (int i = 0; i < 4; i++) {
        payload_len |= (static_cast<uint32_t>(data[16 + i]) << (i * 8));
    }
    
    // Extract checksum
    uint32_t checksum = 0;
    for (int i = 0; i < 4; i++) {
        checksum |= (static_cast<uint32_t>(data[20 + i]) << (i * 8));
    }
    msg->checksum = checksum;
    
    // Extract payload
    // SECURITY (OOB-read fix): compute the bound in 64-bit and cap payload_len.
    // Previously `24 + payload_len` was evaluated in 32-bit and could wrap (e.g.
    // payload_len ~= 0xFFFFFFF0), passing the check and then slicing ~4 GB out of
    // bounds. Reject oversized / truncated messages before touching the buffer.
    if (payload_len > dinero::MAX_MESSAGE_SIZE ||
        data.size() < size_t{24} + size_t{payload_len}) return nullptr;

    msg->payload.assign(data.begin() + 24, data.begin() + 24 + payload_len);
    
    // Verify checksum (first 4 bytes of double-SHA256)
    std::vector<uint8_t> hash = Dinero::Common::double_sha256_raw(msg->payload.data(), msg->payload.size());
    uint32_t calculated_checksum = hash[0] | (static_cast<uint32_t>(hash[1]) << 8) |
                                   (static_cast<uint32_t>(hash[2]) << 16) | (static_cast<uint32_t>(hash[3]) << 24);
    if (calculated_checksum != checksum) return nullptr;
    
    return msg;
}

P2PManager::P2PManager(uint16_t listen_port, const std::string& external_ip)
    : listen_port_(listen_port), user_agent_(USER_AGENT), external_ip_(external_ip), protocol_version_(PROTOCOL_VERSION) {

    if (!external_ip_.empty()) {
        std::cout << "[P2P] External IP configured: " << external_ip_ << " (will reject self-connections)" << std::endl;
    }

#ifdef _WIN32
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);
#endif

    if (!clock_) {
        clock_ = std::make_unique<dinero::network::SystemClockSource>();
    }
    // Phase 2b: clock_ is now live — safe to construct bytes_relayed_24h_.
    bytes_relayed_24h_.emplace(clock_.get());
    punch_scheduler_.emplace([this] { return PunchNow(); });
}

// Test-only constructor: inject a custom ClockSource (e.g., FakeClockSource)
// for deterministic TTL tests. Delegates all other init to the default ctor,
// then overrides clock_. Existing default ctor stays untouched.
P2PManager::P2PManager(uint16_t listen_port,
                       const std::string& external_ip,
                       std::unique_ptr<dinero::network::ClockSource> clock)
    : P2PManager(listen_port, external_ip) {
    clock_ = std::move(clock);
    if (!clock_) {
        clock_ = std::make_unique<dinero::network::SystemClockSource>();
    }
    // Phase 2b: re-emplace with the overridden clock source so the counter
    // uses the injected FakeClockSource (important for deterministic tests).
    bytes_relayed_24h_.emplace(clock_.get());
}

P2PManager::~P2PManager() {
    stop();
    
#ifdef _WIN32
    WSACleanup();
#endif
}

void P2PManager::set_user_agent(const std::string& user_agent) {
    user_agent_ = user_agent.empty() ? USER_AGENT : user_agent;
}

void P2PManager::set_address_manager(dinero::p2p::AddressManager* address_manager) {
    address_manager_ = address_manager;
    std::cout << "[P2P] Address manager bridge "
              << (address_manager_ ? "enabled" : "disabled") << std::endl;
}

bool P2PManager::plaintext_relay_transport_allowed() const {
#ifdef DINERO_TEST_BUILD
    if (plaintext_relay_dev_override_for_tests_.load(std::memory_order_acquire)) {
        return true;
    }
#endif
    const auto& params = dinero::Params();
    return params.name == "testnet" || params.name == "regtest" ||
           params.network_id == "testnet" || params.network_id == "regtest";
}

bool P2PManager::encrypted_relay_transport_allowed() const {
#ifdef DINERO_TEST_BUILD
    if (encrypted_relay_dev_override_for_tests_.load(std::memory_order_acquire)) {
        return true;
    }
#endif
    if (dinero::network::QuicTransport::MainnetRelayReady()) {
        return true;
    }
    return plaintext_relay_transport_allowed();
}

bool P2PManager::send_peer_message(PeerInfo* peer, const P2PMessage& message) {
    if (!peer) {
        return false;
    }
    // Maintenance/control sends can bypass send_to_peer(). Handshake traffic
    // is checked at the version/completion gates; established sessions must
    // obey the current policy here too. The periodic sweep closes idle peers.
    if (peer->release_handshake_complete.load(std::memory_order_acquire) &&
        !release_peer_allowed(*peer)) return false;
    if (peer->quic_direct) {
        return send_quic_stream_message(*peer, message);
    }
    if (peer->via_relay) {
        if (peer->via_relay->encrypted_quic) {
            if (!encrypted_relay_transport_allowed()) {
                std::cout << "[P2P] relay-transport: encrypted virtual peer send refused until "
                          << "QUIC relay is enabled for this network for "
                          << peer->to_string() << std::endl;
                return false;
            }
        } else if (!plaintext_relay_transport_allowed()) {
            std::cout << "[P2P] relay-transport: plaintext virtual peer send refused on mainnet for "
                      << peer->to_string() << std::endl;
            return false;
        }
        return send_relay_data_to_virtual_peer(*peer, message);
    }
    const auto [socket_fd, socket] = peer_socket(*peer);
    return socket_fd >= 0 && send_message(socket_fd, message);
}

std::unique_ptr<P2PMessage> P2PManager::receive_peer_message(
    PeerInfo* peer,
    std::chrono::milliseconds timeout) {
    if (!peer) {
        return nullptr;
    }
    if (!peer->via_relay && !peer->quic_direct) {
        const int socket_fd = peer_socket(*peer).first;
        return socket_fd >= 0 ? receive_message(socket_fd, *peer) : nullptr;
    }
    if (peer->quic_direct) {
        // Direct QUIC is not a relay transport; no relay policy applies.
    } else if (peer->via_relay->encrypted_quic) {
        if (!encrypted_relay_transport_allowed()) {
            std::cout << "[P2P] relay-transport: encrypted virtual peer receive refused until "
                      << "QUIC relay is enabled for this network for "
                      << peer->to_string() << std::endl;
            return nullptr;
        }
    } else if (!plaintext_relay_transport_allowed()) {
        std::cout << "[P2P] relay-transport: plaintext virtual peer receive refused on mainnet for "
                  << peer->to_string() << std::endl;
        return nullptr;
    }

    std::vector<uint8_t> frame;
    {
        std::unique_lock<std::mutex> lock(peer->relay_inbox_mutex);
        // Production virtual peers should idle like TCP peers: no inbound
        // message right now is not a disconnect. Tests pass explicit short
        // timeouts when they want a bounded receive.
        const bool idle_like_socket = (timeout == std::chrono::seconds(10));
        auto deadline = std::chrono::steady_clock::now() + timeout;
        while (peer->relay_inbox_frames.empty()) {
            if (shutdown_requested_.load(std::memory_order_acquire)) {
                return nullptr;
            }
            if (peer->lifetime_state.load(std::memory_order_acquire) == PeerLifetimeState::STOPPING) {
                return nullptr;
            }
            if (peer->relay_inbox_cv.wait_until(lock, deadline) == std::cv_status::timeout &&
                peer->relay_inbox_frames.empty()) {
                if (idle_like_socket) {
                    deadline = std::chrono::steady_clock::now() + timeout;
                    continue;
                }
                return nullptr;
            }
        }
        frame = std::move(peer->relay_inbox_frames.front());
        peer->relay_inbox_frames.pop_front();
    }

    auto message = P2PMessage::deserialize(frame);
    if (!message) {
        std::cout << "[P2P] relay-transport: dropped malformed queued frame for "
                  << peer->to_string() << std::endl;
    }
    return message;
}

bool P2PManager::enqueue_relay_frame(const std::string& virtual_peer_key,
                                     const std::vector<uint8_t>& frame) {
    std::shared_ptr<PeerInfo> peer;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(virtual_peer_key);
        if (it != connected_peers_.end()) {
            peer = it->second;
        }
    }
    if (!peer || !(peer->via_relay || peer->quic_direct)) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(peer->relay_inbox_mutex);
        if (peer->relay_inbox_frames.size() >= 1024) {
            std::cout << "[P2P] relay-transport: inbound queue full for "
                      << virtual_peer_key << "; dropping frame" << std::endl;
            return false;
        }
        peer->relay_inbox_frames.push_back(frame);
    }
    peer->relay_inbox_cv.notify_one();
    return true;
}

#ifdef DINERO_TEST_BUILD
std::string P2PManager::test_install_dead_quic_relay_peer(const std::string& relay_endpoint) {
    auto peer = std::make_shared<PeerInfo>();
    peer->address = "relay:dead";
    peer->port = 0;
    peer->socket_fd = -1;
    peer->is_connected = true;
    peer->lifetime_state.store(PeerLifetimeState::RUNNING);
    peer->via_relay = PeerInfo::ViaRelayInfo{1, relay_endpoint, 0};
    peer->via_relay->encrypted_quic = true;
    peer->relay_quic_session =
        std::make_shared<dinero::network::QuicSession>([](std::vector<uint8_t>) {});
    const std::string key = peer->to_string();
    std::lock_guard<std::mutex> lock(peers_mutex_);
    connected_peers_[key] = peer;
    return key;
}

void P2PManager::test_run_quic_reader_loop(const std::string& key) {
    std::shared_ptr<PeerInfo> peer;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(key);
        if (it != connected_peers_.end()) peer = it->second;
    }
    if (peer) run_relay_quic_reader_loop(peer);
}

void P2PManager::test_set_release_capability(const std::string& key, bool capable, bool complete) {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    auto peer = connected_peers_.at(key);
    peer->compact_timing_capable.store(capable);
    peer->release_handshake_complete.store(complete);
}
void P2PManager::test_set_orchard_capability(const std::string& key, bool capable) {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    connected_peers_.at(key)->orchard_capable.store(capable);
}
void P2PManager::test_set_dinero_shielded_capability(const std::string& key, bool capable) {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    connected_peers_.at(key)->dinero_shielded_capable.store(capable);
}
void P2PManager::test_cleanup_peer(const std::string& peer_address) {
    cleanup_peer(peer_address);
}

int P2PManager::test_peer_socket_fd(const std::string& peer_address) const {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    auto it = connected_peers_.find(peer_address);
    if (it == connected_peers_.end() || !it->second) return -2;
    return it->second->socket_fd;
}

void P2PManager::test_set_running(bool running) {
    running_.store(running);
}

void P2PManager::set_plaintext_relay_dev_override_for_tests(bool allowed) {
    plaintext_relay_dev_override_for_tests_.store(allowed, std::memory_order_release);
}

void P2PManager::set_encrypted_relay_dev_override_for_tests(bool allowed) {
    encrypted_relay_dev_override_for_tests_.store(allowed, std::memory_order_release);
}

bool P2PManager::test_plaintext_relay_transport_allowed() const {
    return plaintext_relay_transport_allowed();
}

void P2PManager::test_set_relay_behind_throttle(bool behind) {
    relay_behind_throttle_.store(behind, std::memory_order_relaxed);
}

uint64_t P2PManager::test_relay_drops_behind_count() const {
    return relay_drops_behind_.load(std::memory_order_relaxed);
}

void P2PManager::test_install_relay_circuit(uint64_t circuit_id,
                                            const std::string& requester_addr,
                                            const std::string& target_addr) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(circuits_mutex_);
    circuits_[circuit_id] = CircuitInfo{requester_addr, target_addr, now, now};
}

void P2PManager::test_register_relay_target(const std::array<uint8_t, 20>& node_id,
                                            const std::string& peer_address) {
    dinero::network::RelayRegistration reg;
    reg.node_id = node_id;
    reg.peer_address = peer_address;
    reg.expires_at = std::chrono::steady_clock::now() + std::chrono::hours(1);
    relay_registry_.Register(reg);
}

uint64_t P2PManager::test_relay_cap_drop_frames() const {
    return relay_drops_circuit_.load() + relay_drops_global_.load() + relay_drops_quota_.load();
}

void P2PManager::test_install_connected_direct_peer(
    const std::string& peer_address,
    int socket_fd,
    bool is_outbound,
    bool identity_proven,
    const std::array<uint8_t, 20>& node_id) {
    auto peer = std::make_shared<PeerInfo>();
    peer->address = peer_address;
    peer->port = 0;
    peer->user_agent = user_agent_;
    peer->is_outbound = is_outbound;
    peer->is_connected = true;
    peer->socket_fd = socket_fd;
    peer->connected_since = std::chrono::system_clock::now();
    peer->last_message_at = peer->connected_since;
    peer->last_seen = peer->connected_since;
    peer->lifetime_state.store(PeerLifetimeState::RUNNING);
    peer->identity_proven = identity_proven;
    peer->their_node_id = node_id;

    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        connected_peers_[peer_address] = std::move(peer);
    }
}

void P2PManager::test_set_peer_connected(const std::string& peer_address,
                                         bool connected) {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    auto it = connected_peers_.find(peer_address);
    if (it == connected_peers_.end() || !it->second) return;
    it->second->is_connected = connected;
    it->second->lifetime_state.store(
        connected ? PeerLifetimeState::RUNNING : PeerLifetimeState::JOINED);
}

void P2PManager::test_maybe_auto_register_with_relays() {
    MaybeAutoRegisterWithRelays();
}

std::vector<std::string> P2PManager::test_configured_relay_endpoints() const {
    std::lock_guard<std::mutex> lock(relay_endpoints_mutex_);
    return configured_relay_endpoints_;
}

void P2PManager::test_insert_pending_relay_connect(
    uint64_t request_id,
    const std::array<uint8_t, 20>& target_node_id,
    const std::string& relay_peer_address,
    std::function<void(bool ok, uint64_t circuit_id,
                       const std::string& msg)> callback) {
    std::lock_guard<std::mutex> lock(originator_mutex_);
    pending_connects_[request_id] = PendingConnect{
        target_node_id,
        relay_peer_address,
        std::chrono::steady_clock::now(),
        std::move(callback)};
}

size_t P2PManager::test_pending_relay_connect_count() const {
    std::lock_guard<std::mutex> lock(originator_mutex_);
    return pending_connects_.size();
}

size_t P2PManager::test_originated_circuit_count() const {
    std::lock_guard<std::mutex> lock(originator_mutex_);
    return originated_circuits_.size();
}

std::string P2PManager::test_install_virtual_relay_peer(
    const std::string& virtual_peer_key,
    const std::string& relay_peer_address,
    uint64_t circuit_id,
    P2PMessage::RelayDirection outbound_direction,
    bool is_outbound) {
    auto peer = std::make_shared<PeerInfo>();
    peer->address = virtual_peer_key;
    peer->port = 0;
    peer->user_agent = user_agent_;
    peer->is_outbound = is_outbound;
    peer->is_connected = true;
    peer->socket_fd = -1;
    peer->connected_since = std::chrono::system_clock::now();
    peer->last_message_at = peer->connected_since;
    peer->last_seen = peer->connected_since;
    peer->lifetime_state.store(PeerLifetimeState::RUNNING);
    peer->via_relay = PeerInfo::ViaRelayInfo{
        circuit_id,
        relay_peer_address,
        static_cast<uint8_t>(outbound_direction)};

    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        connected_peers_[virtual_peer_key] = std::move(peer);
    }
    return virtual_peer_key;
}

bool P2PManager::test_enqueue_relay_frame(const std::string& virtual_peer_key,
                                          const std::vector<uint8_t>& frame) {
    return enqueue_relay_frame(virtual_peer_key, frame);
}

std::unique_ptr<P2PMessage> P2PManager::test_receive_peer_message(
    const std::string& peer_key,
    std::chrono::milliseconds timeout) {
    std::shared_ptr<PeerInfo> peer;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(peer_key);
        if (it != connected_peers_.end()) {
            peer = it->second;
        }
    }
    return receive_peer_message(peer.get(), timeout);
}
#endif

// NAT traversal Phase 1A: symmetric post-version, pre-verack identity
// exchange. Caller MUST have:
//   - already exchanged version messages (so peer->their_nonce and our own
//     peer->our_nonce are populated)
//   - verified both sides advertise NODE_DINERO_V2
//   - confirmed node_identity_ is non-null
// Both sides reach this function simultaneously (after sending their own
// version + parsing the remote one), so the send-then-receive ordering is
// deadlock-free: each side's ~107-byte dineroid fits the kernel send buffer.
//
// Failure modes are all non-fatal: send fails / receive times out /
// payload malformed / signature invalid → log and return. The peer stays
// connected (identity_proven=false), the relay subsystem in later phases
// just refuses to advertise that peer's reachability.
bool P2PManager::ExchangeDineroId(PeerInfo* peer) {
    if (!peer || !node_identity_) return true;

    // QUIC peers (relayed or direct) must bind the proof to this session:
    // the relay TLS has no certificate check, so without the binding a relay
    // that terminates both legs could forward each side's proof unchanged.
    const bool bound = peer->uses_quic_stream();
    std::optional<std::array<uint8_t, 32>> binding;
    if (bound && peer->relay_quic_session) binding = peer->relay_quic_session->ExportBinding();
    auto fail = [&](const std::string& why) {
        std::cout << "[Handshake] dineroid: " << why << " for " << peer->to_string()
                  << (bound ? "; identity binding failed, disconnecting" : "; continuing legacy")
                  << std::endl;
        if (bound && peer->punched && peer->punch_expected_id) {
            EndPunchOnFailedProof(*peer->punch_expected_id, peer->to_string(), /*mismatch=*/false);
        }
        return !bound;
    };
    if (bound && !binding) return fail("no TLS exporter value on this QUIC session");

    // Send our dineroid first. Sign over peer->their_nonce so the receiver
    // can verify against the nonce they themselves embedded in their version.
    const std::array<uint8_t, 32>* sign_binding = binding ? &*binding : nullptr;
#ifdef DINERO_TEST_BUILD
    if (test_dineroid_v1_only_) sign_binding = nullptr;
#endif
    auto msg = P2PMessage::create_dineroid(*node_identity_, peer->their_nonce, sign_binding);
    if (msg.payload.empty()) return fail("failed to construct outgoing message");
    if (!send_peer_message(peer, msg)) return fail("send failed");

    // Receive remote dineroid. receive_message blocks with its existing
    // socket-level timeout; if the remote peer is on rc8 or older they
    // simply won't send and we'll time out → log and continue.
    auto remote = receive_peer_message(peer);
    if (!remote) return fail("no response (likely older peer)");
    if (remote->command != "dineroid") {
        return fail("expected 'dineroid' but got '" + remote->command + "'");
    }
    // Wire format: pubkey(33) | sig_len(1) | sig(sig_len) [| 0x02 for v2]
    if (remote->payload.size() < 34) return fail("short payload");
    const uint8_t sig_len = remote->payload[33];
    const size_t v1_size = 34u + sig_len;
    const bool is_v2 = remote->payload.size() == v1_size + 1 &&
                       remote->payload.back() == P2PMessage::kDineroIdV2;
    if (sig_len == 0 || sig_len > 72 || (remote->payload.size() != v1_size && !is_v2)) {
        return fail("invalid sig_len " + std::to_string(sig_len));
    }
    if (bound && !is_v2) return fail("no session-bound (v2) proof");

    // Verify the signature is over OUR own version nonce (and, bound, over
    // OUR view of this session's exporter value).
    std::vector<uint8_t> expected(8);
    for (int i = 0; i < 8; i++) {
        expected[i] = static_cast<uint8_t>((peer->our_nonce >> (i * 8)) & 0xFF);
    }
    if (is_v2) {
        if (!binding) return fail("v2 proof on a session without an exporter value");
        expected.insert(expected.end(), binding->begin(), binding->end());
    }
    const uint8_t* pubkey = remote->payload.data();
    const uint8_t* sig = remote->payload.data() + 34;
    if (!dinero::daemon::NodeIdentity::verify_bytes(expected.data(), expected.size(),
                                                    sig, sig_len, pubkey)) {
        return fail("signature verification FAILED");
    }

    // Success — derive node_id = HASH160(pubkey).
    std::array<uint8_t, 20> derived{};
    ::HASH160(pubkey, 33, derived.data());
    if (peer->via_relay && peer->is_outbound && derived != peer->their_node_id) {
        // We asked the relay for target X and someone else answered.
        const auto dialed = peer->their_node_id;
        std::cout << "[Handshake] dineroid: relayed peer " << peer->to_string() << " is "
                  << NodeIdHex(derived) << ", not the dialed " << NodeIdHex(dialed)
                  << "; disconnecting and dropping that hint" << std::endl;
        drop_relay_hints_via(dialed, peer->via_relay->relay_peer_address);
        return false;
    }
    if (peer->punched && peer->is_outbound && peer->punch_expected_id &&
        derived != *peer->punch_expected_id) {
        // We punched toward X and someone else answered at that address.
        std::cout << "[Handshake] dineroid: punched peer " << peer->to_string() << " is "
                  << NodeIdHex(derived) << ", not the expected "
                  << NodeIdHex(*peer->punch_expected_id) << "; disconnecting, staying relayed"
                  << std::endl;
        EndPunchOnFailedProof(*peer->punch_expected_id, peer->to_string(), /*mismatch=*/true);
        return false;
    }
    std::copy(pubkey, pubkey + 33, peer->their_pubkey.begin());
    peer->their_node_id = derived;
    peer->identity_proven = true;

    std::cout << "[Handshake] dineroid: identity proven for " << peer->to_string()
              << " (node_id=" << NodeIdHex(derived) << (is_v2 ? ", session-bound" : "") << ")"
              << std::endl;
    return true;
}

void P2PManager::drop_all_relay_hints_via(const std::string& relay_address) {
    std::string host;
    uint16_t port = 0;
    bool has_port = false;
    if (!dinero::network::SplitEndpoint(relay_address, &host, &port, &has_port) || !has_port) return;
    dinero::p2p::NetworkType net{};
    std::vector<uint8_t> bytes;
    if (!HostToAddrV2(host, &net, &bytes)) return;
    std::lock_guard<std::mutex> lock(relay_hints_mutex_);
    for (auto it = relay_hints_by_target_.begin(); it != relay_hints_by_target_.end();) {
        auto& hints = it->second;
        hints.erase(std::remove_if(hints.begin(), hints.end(),
                                   [&](const RelayHintRecord& h) {
                                       return h.net == net && h.relay_addr == bytes &&
                                              h.relay_port == port;
                                   }),
                    hints.end());
        it = hints.empty() ? relay_hints_by_target_.erase(it) : std::next(it);
    }
    relay_hints_dirty_.store(true, std::memory_order_release);
}

void P2PManager::drop_relay_hints_via(const std::array<uint8_t, 20>& target,
                                      const std::string& relay_address) {
    std::string host;
    uint16_t port = 0;
    bool has_port = false;
    if (!dinero::network::SplitEndpoint(relay_address, &host, &port, &has_port) || !has_port) return;
    dinero::p2p::NetworkType net{};
    std::vector<uint8_t> bytes;
    if (!HostToAddrV2(host, &net, &bytes)) return;
    std::lock_guard<std::mutex> lock(relay_hints_mutex_);
    auto it = relay_hints_by_target_.find(NodeIdHex(target));
    if (it == relay_hints_by_target_.end()) return;
    auto& hints = it->second;
    hints.erase(std::remove_if(hints.begin(), hints.end(),
                               [&](const RelayHintRecord& h) {
                                   return h.net == net && h.relay_addr == bytes &&
                                          h.relay_port == port;
                               }),
                hints.end());
    if (hints.empty()) relay_hints_by_target_.erase(it);
    relay_hints_dirty_.store(true, std::memory_order_release);
}

// NAT traversal Phase 1A.2 / BIP155: symmetric sendaddrv2 negotiation.
// Called from perform_handshake right after ExchangeDineroId so it inherits
// the same NODE_DINERO_V2 gate. Both peers send their (empty-payload)
// sendaddrv2 in parallel — like dineroid the send-then-receive ordering is
// deadlock-free at this fragment size.
//
// Failure modes are all non-fatal: rc7- peers won't send sendaddrv2, the
// receive will time out (or the message will be a different command if a
// post-verack message races us); either way the peer flag stays false and
// legacy `addr` continues to flow. Only effect of failure is "we'll send
// legacy addr to this peer instead of addrv2."
void P2PManager::ExchangeSendAddrV2(PeerInfo* peer) {
    if (!peer) return;

    auto out = P2PMessage::create_sendaddrv2();
    if (!send_peer_message(peer, out)) {
        std::cout << "[Handshake] sendaddrv2: send failed to " << peer->to_string()
                  << "; legacy addr still works" << std::endl;
        return;
    }

    auto remote = receive_peer_message(peer);
    if (!remote) {
        std::cout << "[Handshake] sendaddrv2: no response from " << peer->to_string()
                  << " (older peer?); falling back to legacy addr" << std::endl;
        return;
    }
    if (remote->command != "sendaddrv2") {
        std::cout << "[Handshake] sendaddrv2: expected 'sendaddrv2' but got '"
                  << remote->command << "' from " << peer->to_string()
                  << "; falling back to legacy addr" << std::endl;
        return;
    }
    peer->peer_wants_addrv2 = true;
    std::cout << "[Handshake] sendaddrv2: peer " << peer->to_string()
              << " supports addrv2 (BIP155 typed addr gossip enabled)" << std::endl;
}

// BIP155 addrv2 ingestion path. Decodes via dinero::p2p::DecodeAddrV2,
// then funnels IPV4 and TORV3 entries into the same remember_peer_address()
// pipe that legacy handle_addr uses. Onion peers remain outside the IP-shaped
// AddrMan but are persisted in peers.dat and dialed only through SOCKS5.
void P2PManager::handle_addrv2(const std::string& peer_address, const P2PMessage& message) {
    std::vector<dinero::p2p::AddrV2Entry> entries;
    std::string err;
    if (!dinero::p2p::DecodeAddrV2(message.payload, &entries, &err)) {
        std::cout << "[P2P] handle_addrv2: malformed payload from " << peer_address
                  << ": " << err << std::endl;
        return;
    }

    int ipv4_added = 0;
    int torv3_added = 0;
    int ipv6_seen = 0;
    int ipv6_added = 0;
    int torv3_skipped = 0;
    int i2p_skipped = 0;
    std::vector<std::pair<std::string, uint16_t>> new_for_relay;

    for (const auto& e : entries) {
        switch (e.net) {
            case dinero::p2p::NetworkType::IPV4: {
                // addr is exactly 4 bytes per network type validation.
                char buf[16];
                std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                              e.addr[0], e.addr[1], e.addr[2], e.addr[3]);
                std::string addr(buf);
                if (e.port == 0) continue;
                if (addr == "127.0.0.1" || addr == "0.0.0.0") continue;
                if (!external_ip_.empty() && addr == external_ip_ && e.port == listen_port_) continue;
                if (!IsPeerServicePort(e.port, listen_port_)) continue;
                if (remember_peer_address(addr, e.port, peer_address, e.services)) {
                    ipv4_added++;
                    new_for_relay.emplace_back(addr, e.port);
                }
                break;
            }
            case dinero::p2p::NetworkType::IPV6: {
                ipv6_seen++;
                // Canonical inet_ntop text (addrman is string-keyed), then the
                // same filters and path as IPv4. Routability is checked by
                // remember_peer_address via NetworkAddress::isRoutable.
                char buf[INET6_ADDRSTRLEN] = {0};
                if (!inet_ntop(AF_INET6, e.addr.data(), buf, sizeof(buf))) continue;
                std::string addr(buf);
                if (!IsPeerServicePort(e.port, listen_port_)) continue;
                if (!external_ip_.empty() && addr == external_ip_) continue;
                if (remember_peer_address(addr, e.port, peer_address, e.services)) {
                    ipv6_added++;
                    new_for_relay.emplace_back(addr, e.port);
                }
                break;
            }
            case dinero::p2p::NetworkType::TORV3:
                {
                    std::string onion;
                    if (dinero::p2p::EncodeTorV3Address(e.addr, &onion) &&
                        remember_peer_address(onion, e.port, peer_address, e.services)) {
                        ++torv3_added;
                        new_for_relay.emplace_back(std::move(onion), e.port);
                    } else {
                        ++torv3_skipped;
                    }
                }
                break;
            case dinero::p2p::NetworkType::I2P:
                i2p_skipped++;
                break;
            case dinero::p2p::NetworkType::Unknown:
                break;
        }
    }

    if (ipv4_added > 0 || torv3_added > 0 || ipv6_seen > 0 ||
        torv3_skipped > 0 || i2p_skipped > 0) {
        std::cout << "[P2P] addrv2 from " << peer_address
                  << ": ipv4_added=" << ipv4_added
                  << " torv3_added=" << torv3_added
                  << " ipv6_seen=" << ipv6_seen << " ipv6_added=" << ipv6_added
                  << " torv3_skipped=" << torv3_skipped
                  << " i2p_skipped=" << i2p_skipped
                  << " (I2P/IPv6 ingestion is a Phase A2 follow-up)"
                  << std::endl;
        if ((ipv4_added > 0 || torv3_added > 0) && !peers_file_path_.empty()) {
            save_peers_with_seeds(peers_file_path_, /*save_history=*/false);
        }
        if (!new_for_relay.empty()) {
            relay_addresses_to_peers(peer_address, new_for_relay);
        }
    }
}

// NAT traversal Phase C3 slice 4a: caller declares which peers we want
// to act as relays for us. Strings are normalized to lowercase here so
// the per-handshake lookup is straight string compare.
void P2PManager::set_configured_relay_endpoints(std::vector<std::string> endpoints) {
    for (auto& s : endpoints) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    }
    // Mark config-managed BEFORE publishing the list, so the keepalive
    // thread's auto-register sees the flag and never fights an operator.
    relay_endpoints_from_config_.store(true, std::memory_order_release);
    size_t n = 0;
    {
        std::lock_guard<std::mutex> lock(relay_endpoints_mutex_);
        configured_relay_endpoints_ = std::move(endpoints);
        n = configured_relay_endpoints_.size();
    }
    if (n != 0) {
        std::cout << "[P2P] configured " << n
                  << " relay endpoint(s) for outbound RELAY_REGISTER" << std::endl;
    }
}

namespace {
// Fleet relay endpoints: the fallback when no community relay is known.
constexpr std::pair<const char*, uint16_t> kMainnetRelayPeers[] = {
    {"173.249.200.59", 20999},   // SJ / us-west
    {"172.93.167.32", 20999},    // NA / us-east
    {"92.118.190.62", 20999},    // EU1 / europe
};
}  // namespace

void P2PManager::MaybeAutoRegisterWithRelays() {
    if (connect_only_ || !listen_enabled_) return;
    // An operator pinned relays via relayregister= — never override them.
    if (relay_endpoints_from_config_.load(std::memory_order_acquire)) return;

    // Issue #470: kMainnetRelayPeers and the fixed seeds are MAINNET fleet
    // addresses. A regtest/testnet node must never dial them (observed: a
    // regtest node in zero-peer recovery spent its recovery on three mainnet
    // handshakes that could not succeed). Off mainnet only gossiped
    // community relays are candidates.
    const bool on_mainnet = dinero::Params().name == "mainnet";

    // Relay path not enabled yet. NOTE: this gate is currently unconditional
    // (`return true`); the network check above is what actually protects the
    // dials below.
    if (!dinero::network::QuicTransport::MainnetRelayReady()) return;

    // Collect live relay connections and count observed inbound peers.
    std::vector<std::string> live_relays;
    std::unordered_set<std::string> confirmed_keys;
    std::unordered_set<std::string> connected_keys;
    // Outbound peers whose own version advertises NODE_RELAY. addrman's
    // draw below is capped and in map order, so it can leave them out.
    std::vector<std::string> connected_relay_keys;
    auto is_ipv4 = [](const std::string& host) {
        dinero::p2p::NetworkType net = dinero::p2p::NetworkType::Unknown;
        std::vector<uint8_t> bytes;
        return HostToAddrV2(host, &net, &bytes) && net == dinero::p2p::NetworkType::IPV4;
    };
    // A direct IPv4 connection within kDualStackMemory: IPv4-only origins
    // must be able to reach us. Remembered so that losing it (or the IPv4
    // relay itself) neither drops IPv4 coverage nor churns the relay set.
    bool has_ipv4 = false;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& kv : connected_peers_) {
            const auto& peer = kv.second;
            if (!peer || !peer->is_connected) continue;
            // Inbound connections are no longer reachability evidence (only
            // dial-back is), so they are not counted here.
            std::string pk = peer->to_string();
            std::transform(pk.begin(), pk.end(), pk.begin(),
                           [](unsigned char c) {
                               return static_cast<char>(std::tolower(c));
                           });
            connected_keys.insert(pk);
            // Confirmed, or registered and still inside the ack window.
            if (peer->is_our_relay || peer->relay_register_pending) live_relays.push_back(pk);
            if (peer->is_our_relay) confirmed_keys.insert(pk);
            if (peer->is_outbound && !peer->via_relay && peer->identity_proven &&
                (peer->service_flags & ServiceFlags::NODE_RELAY)) {
                connected_relay_keys.push_back(pk);
            }
            if (peer->is_outbound && !peer->via_relay && is_ipv4(peer->address)) has_ipv4 = true;
        }
        const auto steady_now = clock_->SteadyNow();
        if (has_ipv4) {
            last_direct_ipv4_at_ = steady_now;
        } else {
            has_ipv4 = last_direct_ipv4_at_.time_since_epoch().count() != 0 &&
                       steady_now - last_direct_ipv4_at_ < kDualStackMemory;
        }
    }
    // Gap 2 Stage A.1: skip relay auto-registration ONLY when this node is
    // genuinely directly reachable — the SAME predicate getnetworkinfo uses.
    // The prior gate `!advertised_addresses_.empty()` wrongly treated a
    // Gap-1-LEARNED address (the NAT gateway's public IP, not necessarily
    // dialable) as proof of reachability, so a NAT'd node never registered
    // with a relay (Stage A fixed the RPC report but left this behavioral
    // gate on the old assumption). IsDirectlyReachable keeps a learned-only
    // NAT'd node eligible so it actually sends RELAYREG.
    if (IsDirectlyReachable(has_proven_reachable())) {
        return;
    }

    auto endpoint_key = [](std::string host, uint16_t port) {
        std::string key = dinero::network::FormatEndpoint(host, port);
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) {
                           return static_cast<char>(std::tolower(c));
                       });
        return key;
    };

    // Fleet = the hardcoded relay list plus the fixed seeds; every other
    // relay is a community relay, and those come first.
    std::unordered_set<std::string> fleet_keys;
    for (const auto& bp : kMainnetRelayPeers) {
        fleet_keys.insert(endpoint_key(bp.first, bp.second));
    }
    for (const auto& seed : dinero::consensus::kFixedSeedsMainnet) {
        fleet_keys.insert(LowerEndpoint(seed));
    }

    auto is_self = [&](const std::string& host, uint16_t port) {
        return !external_ip_.empty() && host == external_ip_ &&
               port == listen_port_;
    };

    std::unordered_map<std::string, std::chrono::steady_clock::time_point> skip;
    const auto now = clock_->SteadyNow();
    {
        std::lock_guard<std::mutex> lock(relay_endpoints_mutex_);
        // A candidate we dialed that is still not connected after the ack
        // window is down (or refuses us): skip it like an unacked relay.
        for (auto it = relay_dialed_at_.begin(); it != relay_dialed_at_.end();) {
            if (connected_keys.count(it->first)) {
                it = relay_dialed_at_.erase(it);
            } else if (now - it->second >= kRelayAckTimeout) {
                relay_skip_until_[it->first] = now + kRelaySkipAfterFailure;
                it = relay_dialed_at_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = relay_skip_until_.begin(); it != relay_skip_until_.end();) {
            it = it->second <= now ? relay_skip_until_.erase(it) : std::next(it);
        }
        skip = relay_skip_until_;
    }

    std::vector<std::pair<std::string, uint16_t>> dynamic_candidates;
    for (const auto& key : connected_relay_keys) {
        std::string host;
        uint16_t port = 0;
        bool has_port = false;
        if (dinero::network::SplitEndpoint(key, &host, &port, &has_port) && has_port) {
            dynamic_candidates.emplace_back(host, port);
        }
    }
    if (address_manager_) {
        for (const auto& a : address_manager_->getAddressesByService(
                 ServiceFlags::NODE_RELAY, 16)) {
            dynamic_candidates.emplace_back(a.ip, a.port);
        }
    }

    // Relay health scoring (#3): prefer healthy relays and let bad ones be
    // replaced. Sort live relays + dynamic candidates by EWMA health score
    // (best first); replace-eligible live relays are not kept.
    std::sort(live_relays.begin(), live_relays.end(),
              [&](const std::string& a, const std::string& b) {
                  return relay_health_score(a) > relay_health_score(b);
              });
    // Stable: on equal scores connected relays stay ahead of addrman's.
    std::stable_sort(dynamic_candidates.begin(), dynamic_candidates.end(),
              [&](const std::pair<std::string, uint16_t>& a,
                  const std::pair<std::string, uint16_t>& b) {
                  return relay_health_score(endpoint_key(a.first, a.second)) >
                         relay_health_score(endpoint_key(b.first, b.second));
              });

    // At most one relay per netgroup. Confirmed community relays first;
    // until kAutoRelayTargetCount of them are confirmed, the free slots are
    // tried with community candidates and, on mainnet, also held by fleet
    // relays: gossip (whose NODE_RELAY bits anyone can forge) must never be
    // able to leave us with no working relay.
    std::vector<std::string> desired;
    std::unordered_set<std::string> groups;
    std::vector<std::pair<std::string, uint16_t>> to_connect;
    auto add_endpoint = [&](const std::string& host, uint16_t port) -> bool {
        if (port == 0 || is_self(host, port)) return false;  // never relay through ourselves
        const std::string key = endpoint_key(host, port);
        if (skip.count(key)) return false;  // never acked or went silent recently
        if (std::find(desired.begin(), desired.end(), key) != desired.end()) return false;
        const std::string group = dinero::p2p::AddrManNetGroup(host);
        if (!groups.insert(group).second) return false;  // one relay per network
        desired.push_back(key);
        if (connected_keys.find(key) == connected_keys.end()) {
            to_connect.emplace_back(host, port);
        }
        return true;
    };
    // Adds live relays of the given kind until `room` is used up.
    auto add_live = [&](bool fleet, bool confirmed, size_t room) {
        size_t added = 0;
        for (const auto& key : live_relays) {
            if (added >= room) break;
            if (fleet_keys.count(key) != (fleet ? 1u : 0u)) continue;
            if (confirmed_keys.count(key) != (confirmed ? 1u : 0u)) continue;
            if (relay_health_replace_eligible(key)) continue;
            std::string host;
            uint16_t port = 0;
            bool has_port = false;
            if (dinero::network::SplitEndpoint(key, &host, &port, &has_port) && has_port &&
                add_endpoint(host, port)) {
                ++added;
            }
        }
        return added;
    };
    // Live relays (best first) as endpoints, for the IPv4 rule below.
    auto live_endpoints = [&](bool fleet, bool confirmed) {
        std::vector<std::pair<std::string, uint16_t>> out;
        for (const auto& key : live_relays) {
            if (fleet_keys.count(key) != (fleet ? 1u : 0u)) continue;
            if (confirmed_keys.count(key) != (confirmed ? 1u : 0u)) continue;
            if (relay_health_replace_eligible(key)) continue;
            std::string host;
            uint16_t port = 0;
            bool has_port = false;
            if (dinero::network::SplitEndpoint(key, &host, &port, &has_port) && has_port) {
                out.emplace_back(std::move(host), port);
            }
        }
        return out;
    };
    // Owner ruling: a dual-stack node keeps at least one IPv4 relay whenever
    // one is available, so IPv4-only origins can reach it. The signed hint
    // names the address we registered over, so that is what must be IPv4;
    // a dual-stack relay registered over IPv4 counts. A confirmed one holds
    // a slot (community first) ahead of the IPv6 relays.
    size_t pinned = 0;
    if (has_ipv4) {
        for (const bool fleet : {false, true}) {
            if (pinned > 0 || (fleet && !on_mainnet)) break;
            for (const auto& [host, port] : live_endpoints(fleet, /*confirmed=*/true)) {
                if (is_ipv4(host) && add_endpoint(host, port)) {
                    pinned = 1;
                    break;
                }
            }
        }
    }
    const size_t confirmed_community =
        pinned + add_live(/*fleet=*/false, /*confirmed=*/true, kAutoRelayTargetCount - pinned);
    const size_t open_slots = kAutoRelayTargetCount - confirmed_community;
    size_t probes = add_live(/*fleet=*/false, /*confirmed=*/false, open_slots);
    for (const auto& [host, port] : dynamic_candidates) {
        if (probes >= open_slots) break;
        if (!fleet_keys.count(endpoint_key(host, port)) && add_endpoint(host, port)) ++probes;
    }
    if (on_mainnet && open_slots > 0) {
        size_t fleet = add_live(/*fleet=*/true, /*confirmed=*/true, open_slots);
        fleet += add_live(/*fleet=*/true, /*confirmed=*/false, open_slots - fleet);
        for (const auto& bp : kMainnetRelayPeers) {
            if (fleet >= open_slots) break;
            if (add_endpoint(bp.first, bp.second)) ++fleet;
        }
    }
    // Still no IPv4 relay: try one beside the others, never in place of a
    // working one. Once it confirms it takes a slot above.
    const bool desired_has_ipv4 =
        std::any_of(desired.begin(), desired.end(), [&](const std::string& key) {
            std::string host;
            uint16_t port = 0;
            bool has_port = false;
            return dinero::network::SplitEndpoint(key, &host, &port, &has_port) && is_ipv4(host);
        });
    if (has_ipv4 && !desired_has_ipv4) {
        std::vector<std::pair<std::string, uint16_t>> v4_candidates =
            live_endpoints(/*fleet=*/false, /*confirmed=*/false);
        for (const auto& c : dynamic_candidates) {
            if (!fleet_keys.count(endpoint_key(c.first, c.second))) v4_candidates.push_back(c);
        }
        if (on_mainnet) {
            for (const bool confirmed : {true, false}) {
                for (auto& c : live_endpoints(/*fleet=*/true, confirmed)) v4_candidates.push_back(c);
            }
            for (const auto& bp : kMainnetRelayPeers) v4_candidates.emplace_back(bp.first, bp.second);
        }
        for (const auto& [host, port] : v4_candidates) {
            if (is_ipv4(host) && add_endpoint(host, port)) break;
        }
    }

    // Relays we no longer want: stop counting, refreshing, pinging and
    // advertising them (their registration expires on its own).
    {
        const std::unordered_set<std::string> keep(desired.begin(), desired.end());
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [_, peer] : connected_peers_) {
            if (!peer || !(peer->is_our_relay || peer->relay_register_pending)) continue;
            std::string pk = peer->to_string();
            std::transform(pk.begin(), pk.end(), pk.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (keep.count(pk)) continue;
            peer->is_our_relay = false;
            peer->relay_register_pending = false;
            peer->relay_ping_nonce = 0;
        }
    }

    {
        std::lock_guard<std::mutex> lock(relay_endpoints_mutex_);
        configured_relay_endpoints_ = desired;
    }
    {
        std::lock_guard<std::mutex> lock(relay_endpoints_mutex_);
        for (const auto& [host, port] : to_connect) {
            relay_dialed_at_.emplace(endpoint_key(host, port), now);
        }
    }
    // connect_to_peer does I/O — call it outside every lock.
    for (const auto& [host, port] : to_connect) {
#ifdef DINERO_TEST_BUILD
        if (test_connection_manager_dial_) {
            test_connection_manager_dial_(host, port);
            continue;
        }
#endif
        connect_to_peer(host, port);
    }
    if (!to_connect.empty()) {
        std::cout << "[P2P] relay auto-register: dialing " << to_connect.size()
                  << " relay candidate(s) (" << live_relays.size() << "/"
                  << kAutoRelayTargetCount << " live)" << std::endl;
    }

    // Send the INITIAL RELAY_REGISTER to relays we're ALREADY connected to.
    // SendRelayRegisterIfConfigured otherwise only fires post-verack at
    // handshake time — so a relay designated AFTER its connection was already
    // established (the common case for a NAT'd node that's already peered with
    // the fleet from syncing) would never receive its first registration until
    // the connection happened to re-handshake. Collect those peers under the
    // lock, then send outside it (send_peer_message does socket I/O). The
    // is_our_relay guard makes this a one-shot per connection; ongoing refresh
    // is handled by RefreshRelayRegistrations.
    std::vector<std::shared_ptr<PeerInfo>> initial_register;
    {
        std::unordered_set<std::string> desired_set(desired.begin(), desired.end());
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& kv : connected_peers_) {
            const auto& peer = kv.second;
            if (!peer || !peer->is_connected || peer->is_our_relay ||
                peer->relay_register_pending) {
                continue;
            }
            std::string pk = peer->to_string();
            std::transform(pk.begin(), pk.end(), pk.begin(),
                           [](unsigned char c) {
                               return static_cast<char>(std::tolower(c));
                           });
            if (desired_set.count(pk)) initial_register.push_back(peer);
        }
    }
    for (const auto& peer : initial_register) {
        SendRelayRegisterIfConfigured(peer.get());
    }
}

void P2PManager::set_node_identity(std::shared_ptr<dinero::daemon::NodeIdentity> identity) {
    node_identity_ = std::move(identity);
    if (node_identity_) {
        std::cout << "[P2P] Node identity wired (node_id=" << node_identity_->get_node_id()
                  << ") — `dineroid` handshake enabled with NODE_DINERO_V2 peers" << std::endl;
    } else {
        std::cout << "[P2P] Node identity cleared — `dineroid` handshake disabled" << std::endl;
    }
}

std::string P2PManager::get_local_node_id_hex() const {
    if (!node_identity_) return std::string();
    const auto bytes = node_identity_->get_node_id_bytes();
    static const char kHexChars[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out.push_back(kHexChars[b >> 4]);
        out.push_back(kHexChars[b & 0x0F]);
    }
    return out;
}

void P2PManager::set_onion_proxy(const std::string& proxy_host, uint16_t proxy_port, bool log_change) {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    onion_proxy_host_ = proxy_host;
    onion_proxy_port_ = proxy_port;
    if (!log_change) {
        return;
    }
    if (!onion_proxy_host_.empty() && onion_proxy_port_ != 0) {
        std::cout << "[P2P] Onion transport enabled via SOCKS5 proxy "
                  << onion_proxy_host_ << ":" << onion_proxy_port_ << std::endl;
    } else {
        std::cout << "[P2P] Onion transport disabled" << std::endl;
    }
}

bool P2PManager::onion_proxy_enabled() const {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    return !onion_proxy_host_.empty() && onion_proxy_port_ != 0;
}

std::string P2PManager::onion_proxy_endpoint() const {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    if (onion_proxy_host_.empty() || onion_proxy_port_ == 0) {
        return "";
    }
    return onion_proxy_host_ + ":" + std::to_string(onion_proxy_port_);
}

bool P2PManager::probe_onion_proxy(std::string* message) {
    std::string proxy_host;
    uint16_t proxy_port = 0;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        proxy_host = onion_proxy_host_;
        proxy_port = onion_proxy_port_;
    }

    if (proxy_host.empty() || proxy_port == 0) {
        if (message) {
            *message = "onion proxy not configured";
        }
        return false;
    }
    if (IsOnionAddress(proxy_host)) {
        if (message) {
            *message = "onion proxy endpoint cannot itself be an onion address";
        }
        return false;
    }

    const int socket_fd = create_client_socket(proxy_host, proxy_port);
    if (socket_fd < 0) {
        if (message) {
            *message = "SOCKS5 proxy not reachable at " + proxy_host + ":" +
                       std::to_string(proxy_port);
        }
        return false;
    }

    uint8_t greeting[] = {0x05, 0x01, 0x00};
    uint8_t greeting_reply[2] = {};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    const bool ok = SetSocketNonblockingMode(socket_fd, true) &&
                    socks5_transfer_all(socket_fd, greeting, sizeof(greeting), true, deadline) &&
                    socks5_transfer_all(socket_fd, greeting_reply, sizeof(greeting_reply), false, deadline) &&
                    greeting_reply[0] == 0x05 && greeting_reply[1] == 0x00;
    close_socket(socket_fd);

    if (message) {
        *message = ok
            ? "SOCKS5 proxy reachable at " + proxy_host + ":" + std::to_string(proxy_port)
            : "SOCKS5 proxy reachable but rejected no-auth handshake at " +
              proxy_host + ":" + std::to_string(proxy_port);
    }
    return ok;
}

void P2PManager::add_advertised_address(const std::string& address, uint16_t port, bool learned,
                                        dinero::p2p::CandidateSource source) {
    if (!listen_enabled_) return;
    if (IsLocalOrWildcardAddress(address) || port == 0) {
        std::cout << "[P2P] Skipping unroutable advertised address: "
                  << address << ":" << port << std::endl;
        return;
    }

    if (!IsAdvertisableAddress(address, port)) {
        std::cout << "[P2P] Skipping non-routable advertised address: "
                  << address << ":" << port << std::endl;
        return;
    }

    // Gap 2 / reachability classification: an address from an EXPLICIT source
    // (operator externalip config or a successful UPnP/NAT-PMP mapping) is a
    // trusted assertion of direct inbound reachability. A peer-vote-LEARNED
    // address (Gap 1) is only the IP peers see us from — for a NAT'd node that's
    // the gateway's public IP, which is NOT actually dialable. So learned
    // addresses must NOT mark us "directly reachable" (else they'd suppress the
    // relay fallback). Direct reachability is instead proven by an observed
    // inbound connection, port-mapping, or explicit operator config.
    std::lock_guard<std::mutex> lock(peers_mutex_);
    const std::string key = AddressKey(address, port);
    if (!learned) {
        explicit_advertised_addresses_.insert(key);
        has_explicit_advertised_.store(true, std::memory_order_release);
        if (source == dinero::p2p::CandidateSource::ExternalIp) {
            operator_addresses_.insert(key);
            has_operator_address_.store(true, std::memory_order_release);
        }
        if (!IsOnionAddress(address)) {
            // Checked and reported like any other candidate (lock order:
            // peers_mutex_ before reach_mutex_).
            std::lock_guard<std::mutex> reach_lock(reach_mutex_);
            self_reach_->AddCandidate(
                dinero::p2p::Candidate{address, port, dinero::p2p::Transport::Tcp, source});
        }
    }
    for (const auto& existing : advertised_addresses_) {
        if (AddressKey(existing.first, existing.second) == key) {
            return;
        }
    }
    advertised_addresses_.emplace_back(address, port);
    std::cout << "[P2P] Advertising " << (learned ? "learned" : "reachable")
              << " address: " << key << std::endl;
}

void P2PManager::remove_explicit_advertised_address(const std::string& address,
                                                    uint16_t port) {
    const std::string key = AddressKey(address, port);
    std::lock_guard<std::mutex> lock(peers_mutex_);
    if (explicit_advertised_addresses_.erase(key) == 0) return;
    {
        std::lock_guard<std::mutex> reach_lock(reach_mutex_);
        self_reach_->RemoveCandidate(dinero::p2p::Candidate{address, port, dinero::p2p::Transport::Tcp,
                                                            dinero::p2p::CandidateSource::PortMapping});
    }
    advertised_addresses_.erase(
        std::remove_if(advertised_addresses_.begin(), advertised_addresses_.end(),
                       [&](const auto& endpoint) {
                           return AddressKey(endpoint.first, endpoint.second) == key;
                       }),
        advertised_addresses_.end());
    has_explicit_advertised_.store(!explicit_advertised_addresses_.empty(),
                                   std::memory_order_release);
    std::cout << "[P2P] Withdrew expired/unavailable mapped address: " << key << std::endl;
}

std::vector<std::pair<std::string, uint16_t>> P2PManager::get_advertised_addresses() const {
    return get_local_advertised_addresses();  // localaddresses shows what we gossip
}

void P2PManager::record_self_address_report(const std::string& reported_addr,
                                            const std::string& reporter_ip) {
    if (reported_addr.empty() || reporter_ip.empty()) {
        return;
    }
    // Cheap early-out for obviously-useless reports; add_advertised_address still
    // enforces the full routability gate before anything is actually advertised.
    if (IsLocalOrWildcardAddress(reported_addr)) {
        return;
    }

    // Anti-spoof: require agreement from this many DISTINCT reporter peers before
    // trusting a self-address, so a single (possibly malicious) peer can't
    // promote a bogus address on its own.
    static constexpr size_t kSelfAddrVoteThreshold = 3;

    bool promote = false;
    size_t votes = 0;
    {
        std::lock_guard<std::mutex> lock(self_addr_mutex_);
        auto& reporters = self_addr_votes_[reported_addr];
        // Distinct reporter NETWORKS (/16, v6 /32): one host or one /64 is
        // one voice, however many addresses it reports from.
        reporters.insert(dinero::p2p::AddrManNetGroup(reporter_ip));
        votes = reporters.size();
        promote = votes >= kSelfAddrVoteThreshold;
    }

    if (promote) {
        // Use OUR listen port — the port the peer saw is our ephemeral outbound
        // port, not our inbound listener. add_advertised_address de-dups and
        // gates on routability, so repeated promotions are harmless no-ops.
        std::cout << "[P2P] Self-address learned from peers (" << votes
                  << " distinct reporters): " << reported_addr << ":" << listen_port_
                  << " — advertising" << std::endl;
        add_advertised_address(reported_addr, listen_port_, /*learned=*/true);
        // Learned addresses are gossiped only once dial-back verifies them.
        // An address nobody could dial (private, link-local) is not even a
        // candidate: it would only spend verifier budget.
        if (!dialback_private_targets_.load() && !IsAdvertisableAddress(reported_addr, listen_port_)) {
            return;
        }
        std::lock_guard<std::mutex> lock(reach_mutex_);
        self_reach_->AddCandidate(dinero::p2p::Candidate{
            reported_addr, listen_port_, dinero::p2p::Transport::Tcp,
            dinero::p2p::CandidateSource::PeerVote});
    }
}

bool P2PManager::start() {
    if (running_) {
        std::cout << "P2P manager already running" << std::endl;
        return true;
    }

    // QUIC relay TLS material. Generated once per daemon run; never persisted.
    // Without this, encrypted relay circuits cannot engage and the daemon
    // falls back to the plaintext path (refused on mainnet by design).
    if (!relay_tls_ready_) {
        std::string err;
        std::string cert_pem;
        std::string key_pem;
        if (dinero::network::GenerateRelayTlsKeypair(&cert_pem, &key_pem, &err)) {
            relay_tls_options_.alpn = "dinero-relay/1";
            relay_tls_options_.server_name = "localhost";
            relay_tls_options_.certificate_pem = std::move(cert_pem);
            relay_tls_options_.private_key_pem = std::move(key_pem);
            relay_tls_options_.verify_peer = false;
            relay_tls_ready_ = true;
            std::cout << "[P2P] relay-tls: generated ephemeral QUIC keypair "
                         "(self-signed P-256, 1y validity)" << std::endl;
        } else {
            std::cout << "[P2P] relay-tls: keypair generation failed: " << err
                      << " — encrypted relay circuits will not engage"
                      << std::endl;
        }
    }

    shutdown_requested_ = false;
    network_active_.store(true, std::memory_order_release);

    // Outbound direct QUIC still needs a local UDP socket when listen=0.
    // Use an ephemeral port and refuse inbound sessions in AcceptFn below.
    if (quic_enabled_ && relay_tls_ready_ &&
        !start_quic_endpoint(listen_enabled_ ? listen_port_ : 0)) {
        std::cout << "[P2P] quic: direct QUIC peers unavailable (UDP " << listen_port_
                  << " not bound or QUIC not compiled in)" << std::endl;
    }
    
    // Start listen thread
    if (listen_enabled_) {
        listen_thread_ = std::make_unique<std::thread>(&P2PManager::listen_loop, this);
    }

    // Start connection manager thread
    connection_manager_thread_ = std::make_unique<std::thread>(&P2PManager::connection_manager_loop, this);

    // Start async outbox thread
    outbox_thread_ = std::make_unique<std::thread>(&P2PManager::outbox_loop, this);

    // Phase C: Start adaptive keepalive thread
    keepalive_thread_ = std::make_unique<std::thread>(&P2PManager::keepalive_loop, this);
    punch_thread_ = std::make_unique<std::thread>(&P2PManager::punch_loop, this);

    running_ = true;

    std::cout << "P2P manager started "
              << (listen_enabled_ ? "on port " + std::to_string(listen_port_) : "outbound-only")
              << " (async outbox + keepalive enabled)" << std::endl;
    return true;
}

// Ring 3 Phase 4c: TS1-compliant stop()
// ======================================
// TS1 Property: Join-before-erase
// All peer threads MUST be joined before erasing peers from map.
// This prevents use-after-free by ensuring threads have exited before destruction.
//
void P2PManager::begin_shutdown() {
    // Serialize the shutdown transition with handler registration. Once this
    // returns, no new peer handler can be added to the join set.
    {
        std::lock_guard<std::mutex> lock(peer_threads_mutex_);
        shutdown_requested_.store(true, std::memory_order_release);
    }
    outbox_cv_.notify_all();
    keepalive_cv_.notify_all();
    connection_manager_cv_.notify_all();
    {
        std::lock_guard<std::mutex> lock(punch_mutex_);
        punch_wake_ = true;
    }
    punch_cv_.notify_all();
}

// THREAD-SAFE: Multiple concurrent calls to stop() are safe (idempotent)
void P2PManager::stop() {
    std::cout << "[P2P] shutdown phase=relay_quota" << std::endl;
    save_relay_quota(/*force=*/true);  // also when start() never ran
    // Atomically check and transition to shutdown state
    bool expected = true;
    if (!running_.compare_exchange_strong(expected, false)) {
        // Already stopped or stopping
        return;
    }

    // Signal cancellation before the final save. Disk or resolver latency in
    // persistence must never allow an already-queued outbound dial to start.
    begin_shutdown();
    std::cout << "[P2P] shutdown phase=peers_save" << std::endl;
#ifdef DINERO_TEST_BUILD
    if (test_before_final_peers_save_) test_before_final_peers_save_();
#endif

    // Phase C (v8 peer discovery): final save BEFORE threads shut down.
    // connected_peers_ and seed_nodes_ are still populated here; doing
    // this after cleanup would persist an empty set. Captures any
    // last_seen_unix / new-address state accumulated since the last
    // periodic keepalive_loop save.
    if (!peers_file_path_.empty()) {
        save_peers_with_seeds(peers_file_path_);
    }
    std::cout << "[P2P] shutdown phase=peer_sockets" << std::endl;

    // Interrupt all peer sockets BEFORE joining threads.
    // Peer threads block on select(1s) — closing sockets makes select() return
    // immediately with an error, so threads exit without waiting for the timeout.
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (auto& pair : connected_peers_) {
            if (pair.second->socket_fd >= 0) {
                ::shutdown(pair.second->socket_fd, SHUT_RDWR);
            }
            // QUIC peers (relay circuit or direct) block on their inbox, not
            // a socket: wake them or each one costs its 10 s idle receive.
            if (pair.second->via_relay || pair.second->quic_direct) {
                pair.second->relay_inbox_cv.notify_all();
            }
        }
    }
    if (quic_endpoint_) {
        std::cout << "[P2P] shutdown phase=quic_endpoint" << std::endl;
        quic_endpoint_->Stop();  // outside peers_mutex_ (see lock-order note)
    }

    // Wait for management threads to finish
    std::cout << "[P2P] shutdown phase=management_threads" << std::endl;
    if (listen_thread_ && listen_thread_->joinable()) {
        listen_thread_->join();
    }

    if (connection_manager_thread_ && connection_manager_thread_->joinable()) {
        connection_manager_thread_->join();
    }

    if (outbox_thread_ && outbox_thread_->joinable()) {
        outbox_thread_->join();
    }

    // Phase C: Stop keepalive thread
    if (keepalive_thread_ && keepalive_thread_->joinable()) {
        keepalive_thread_->join();
    }
    if (punch_thread_ && punch_thread_->joinable()) {
        punch_thread_->join();
    }
    std::cout << "[P2P] shutdown phase=peer_threads" << std::endl;

    // TS1 CRITICAL SECTION: Join all peer threads BEFORE erasing peers
    // =================================================================
    // This is the core TS1 invariant: join-before-erase

    // Step 1: Join all peer threads (blocks until all peer_handler_loop exit)
    std::vector<PeerThread> peer_threads_to_join;
    {
        std::lock_guard<std::mutex> lock(peer_threads_mutex_);
        peer_threads_to_join.swap(peer_threads_);
    }
    for (auto& entry : peer_threads_to_join) {
        if (entry.thread && entry.thread->joinable()) {
            entry.thread->join();
        }
    }
    std::cout << "[P2P] shutdown phase=peer_cleanup" << std::endl;

    // Step 2: Now that all threads are joined, transition peers to JOINED state
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (auto& pair : connected_peers_) {
            // TS1 ASSERTION A3: Before transitioning to JOINED, peer must be in STOPPING state
            // (or RUNNING if thread exited without reaching cleanup)
            auto state = pair.second->lifetime_state.load();
            assert(state == PeerLifetimeState::RUNNING ||
                   state == PeerLifetimeState::STOPPING ||
                   state == PeerLifetimeState::ALLOCATED);
            (void)state;

            // TS1 Invariant L3: Transition to JOINED state after thread join
            pair.second->lifetime_state.store(PeerLifetimeState::JOINED);

            // #373: close only if still owned. cleanup_peer invalidates the
            // stored fd after closing; re-closing a stale number here is NOT
            // idempotent once the kernel reuses it for another file.
            const int fd = pair.second->socket_fd;
            pair.second->socket_fd = -1;
            if (pair.second->socket) {
                pair.second->socket.reset();
            } else if (fd >= 0) {
                close_socket(fd);
            }
        }
    }

    // Step 3: Only NOW is it safe to erase peers (all threads exited)
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        connected_peers_.clear();  // shared_ptr destroyed → DESTROYED state
    }
    {
        std::lock_guard<std::mutex> lock(socket_senders_guard_);
        socket_senders_.clear();
    }

    // NOTE: running_ was already set to false atomically at the beginning
    std::cout << "P2P manager stopped" << std::endl;
}

void P2PManager::add_seed_node(const std::string& address, uint16_t port) {
    if (IsRetiredBootstrapPeer(address, port)) {
        std::cout << "[P2P] Skipping retired bootstrap peer: "
                  << address << ":" << port << std::endl;
        return;
    }

    bool inserted = false;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        // Deduplicate — same seed can come from CLI, hardcoded list, and peers.dat
        for (const auto& s : seed_nodes_) {
            if (s.first == address && s.second == port) return;
        }
        seed_nodes_.emplace_back(address, port);
        inserted = true;
    }

    if (inserted && address_manager_) {
        auto network_addr = NetworkAddressForPeer(address, port);
        if (network_addr.isValid() && network_addr.isRoutable()) {
            address_manager_->addAddress(network_addr, "seed");
        }
    }

    std::cout << "Added seed node: " << address << ":" << port << std::endl;
}

void P2PManager::add_anchor_node(const std::string& address, uint16_t port) {
    add_seed_node(address, port);
    std::lock_guard<std::mutex> lock(peers_mutex_);
    const auto endpoint = std::make_pair(address, port);
    if (std::find(anchor_nodes_.begin(), anchor_nodes_.end(), endpoint) ==
        anchor_nodes_.end()) {
        anchor_nodes_.push_back(endpoint);
    }
}

bool P2PManager::remove_seed_node(const std::string& address, uint16_t port) {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    const auto before = seed_nodes_.size();
    seed_nodes_.erase(
        std::remove_if(seed_nodes_.begin(), seed_nodes_.end(),
                       [&](const auto& seed) { return seed.first == address && seed.second == port; }),
        seed_nodes_.end());
    return seed_nodes_.size() != before;
}

std::vector<std::pair<std::string, uint16_t>> P2PManager::get_seed_nodes() const {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    return seed_nodes_;
}

std::vector<std::pair<std::string, uint16_t>> P2PManager::get_anchor_nodes() const {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    return anchor_nodes_;
}

bool P2PManager::remember_peer_address(const std::string& address,
                                       uint16_t port,
                                       const std::string& source_peer,
                                       uint64_t services) {
    if (IsRetiredBootstrapPeer(address, port)) {
        return false;
    }
    if (IsLocalOrWildcardAddress(address) || port == 0) {
        return false;
    }
    if (!external_ip_.empty() && address == external_ip_ && port == listen_port_) {
        return false;
    }
    if (!IsPeerServicePort(port, listen_port_)) {
        return false;
    }
    if (is_peer_banned(address, port)) {
        return false;
    }

    if (!IsAdvertisableAddress(address, port)) {
        return false;
    }

    bool is_new = false;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        const std::string candidate_key = AddressKey(address, port);
        for (const auto& advertised : advertised_addresses_) {
            if (AddressKey(advertised.first, advertised.second) == candidate_key) {
                return false;
            }
        }
        const auto endpoint = std::make_pair(address, port);
        if (std::find(discovered_nodes_.begin(), discovered_nodes_.end(), endpoint) ==
            discovered_nodes_.end()) {
            discovered_nodes_.push_back(endpoint);
            is_new = true;
        }
    }

    if (address_manager_ && !IsOnionAddress(address)) {
        auto network_addr = NetworkAddressForPeer(address, port, services);
        address_manager_->addAddress(network_addr, source_peer);
    }
    // Only a new address is saved and relayed by the callers. Reporting a known
    // one as new made fleet nodes bounce the same addresses forever, and that
    // gossip queued ahead of block replies on every peer thread.
    return is_new;
}

void P2PManager::mark_peer_address_attempt(const std::string& address,
                                           uint16_t port,
                                           bool success,
                                           const std::string& proven_identity) {
    if (!address_manager_ || IsLocalOrWildcardAddress(address) || port == 0) {
        return;
    }
    if (!IsAdvertisableAddress(address, port)) {
        return;
    }

    if (IsOnionAddress(address)) {
        return;
    }

    auto network_addr = NetworkAddressForPeer(address, port);
    address_manager_->addAddress(network_addr, success ? "connect-success" : "connect-failure");
    if (success) {
        address_manager_->markGood(network_addr, proven_identity);
    } else {
        address_manager_->markAttempt(network_addr, false);
    }
}

std::vector<std::pair<std::string, uint16_t>> P2PManager::get_local_advertised_addresses() const {
    // What we tell peers about ourselves: explicit addresses, plus learned ones
    // only once peers have dialed them back successfully.
    std::lock_guard<std::mutex> lock(peers_mutex_);
    std::vector<std::pair<std::string, uint16_t>> out;
    for (const auto& [address, port] : advertised_addresses_) {
        if (gossipable_locked(address, port)) out.emplace_back(address, port);
    }
    return out;
}

std::vector<std::pair<std::string, uint16_t>> P2PManager::collect_advertisable_addresses(
    size_t max_count) const {
    std::vector<std::pair<std::string, uint16_t>> result;
    std::unordered_set<std::string> seen;

    auto add_address = [&](const std::string& address, uint16_t port) {
        if (result.size() >= max_count || IsLocalOrWildcardAddress(address) || port == 0) {
            return;
        }
        if (!IsAdvertisableAddress(address, port)) {
            return;
        }
        const std::string key = AddressKey(address, port);
        if (seen.insert(key).second) {
            result.emplace_back(address, port);
        }
    };

    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& advertised : advertised_addresses_) {
            // Our own addresses: explicit, or verified by dial-back.
            if (gossipable_locked(advertised.first, advertised.second)) {
                add_address(advertised.first, advertised.second);
            }
        }
        for (const auto& pair : connected_peers_) {
            const auto& peer = pair.second;
            if (!peer->is_connected || !peer->is_outbound) {
                continue;
            }
            add_address(peer->address, peer->port);
        }
    }

    if (address_manager_ && result.size() < max_count) {
        const auto addrman_addresses = address_manager_->getAdvertisableAddresses(max_count - result.size());
        for (const auto& addr : addrman_addresses) {
            add_address(addr.ip, addr.port);
        }
    }

    return result;
}

bool P2PManager::send_addr_list_to_peer(
    PeerInfo* peer,
    const std::vector<std::pair<std::string, uint16_t>>& addresses) {
    if (addresses.empty()) {
        return false;  // no message queued
    }

    // NAT traversal: peers that speak NODE_DINERO_V2 understand BIP155
    // addrv2, which carries service flags. The legacy `addr` message has
    // no services field, so a relay's NODE_RELAY bit would be lost in
    // gossip — sending self-advertisement over addrv2 to v2 peers is how
    // NODE_RELAY propagates so NAT'd nodes can discover relays via
    // addrman. Non-v2 peers still get the (serviceless) legacy form.
    if (peer && (peer->service_flags & ServiceFlags::NODE_DINERO_V2)) {
        const uint64_t our_services =
            service_flags_provider_ ? service_flags_provider_() : 0;
        const uint32_t now_secs = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
        // Our own addresses carry our service flags; anyone else's carry
        // what addrman recorded for them, never ours (a relay answering
        // getaddr must not label every address it knows NODE_RELAY).
        std::unordered_set<std::string> own;
        for (const auto& [a, p] : get_local_advertised_addresses()) own.insert(AddressKey(a, p));
        std::vector<dinero::p2p::AddrV2Entry> entries;
        entries.reserve(addresses.size());
        for (const auto& [address, port] : addresses) {
            dinero::p2p::AddrV2Entry e;
            std::vector<uint8_t> addr_bytes;
            if (IsOnionAddress(address)) {
                if (!dinero::p2p::DecodeTorV3Address(address, &addr_bytes)) {
                    continue;
                }
                e.net = dinero::p2p::NetworkType::TORV3;
            } else if (!ClassifyHostLiteral(address, &e.net, &addr_bytes)) {
                continue;  // not an IPv4/IPv6/Tor v3 literal — skip
            }
            e.addr = std::move(addr_bytes);
            e.port = port;
            if (own.count(AddressKey(address, port))) {
                e.services = our_services;  // NODE_RELAY included when relay-role is on
            } else {
                std::optional<uint64_t> known;
                if (address_manager_) known = address_manager_->getServices(address, port);
                e.services = known.value_or(ServiceFlags::NODE_NETWORK);
            }
            e.time = now_secs;
            entries.push_back(std::move(e));
        }
        if (entries.empty()) {
            return false;  // nothing addrv2-encodable in the list
        }
        auto addr_msg = P2PMessage::create_addrv2(entries);
        return send_peer_message(peer, addr_msg);
    }

    std::vector<PeerInfo> peer_infos;
    peer_infos.reserve(addresses.size());
    for (const auto& [address, port] : addresses) {
        peer_infos.push_back(PeerInfoForAddress(address, port));
    }
    auto addr_msg = P2PMessage::create_addr(peer_infos);
    return send_peer_message(peer, addr_msg);
}

bool P2PManager::connect_to_peer(const std::string& address, uint16_t port) {
    return connect_to_peer_impl(address, port, false);
}

void P2PManager::set_connect_only_targets(
    bool enabled, std::vector<std::pair<std::string, uint16_t>> targets) {
    connect_only_targets_.clear();
    for (const auto& [host, port] : targets) {
        std::string endpoint = dinero::network::FormatEndpoint(host, port);
        std::transform(endpoint.begin(), endpoint.end(), endpoint.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        connect_only_targets_.insert(std::move(endpoint));
    }
    connect_only_ = enabled;
    if (enabled) set_relay_service_enabled(false);
}

bool P2PManager::connect_only_allows(const std::string& address, uint16_t port) const {
    if (!connect_only_) return true;
    std::string endpoint = dinero::network::FormatEndpoint(address, port);
    std::transform(endpoint.begin(), endpoint.end(), endpoint.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return connect_only_targets_.count(endpoint) != 0;
}

std::optional<std::string> P2PManager::resolve_ipv4_for_dial(
    const std::string& host, std::chrono::milliseconds timeout) const {
    struct in_addr ipv4 {};
    struct in6_addr ipv6 {};
    // Literals need no lookup; IPv6 ones dial as-is (only names are v4-only).
    if (inet_pton(AF_INET, host.c_str(), &ipv4) == 1) return host;
    if (inet_pton(AF_INET6, host.c_str(), &ipv6) == 1) return host;
#ifdef DINERO_TEST_BUILD
    auto resolver = test_ipv4_resolver_ ? test_ipv4_resolver_ : ResolveIpv4System;
#else
    auto resolver = ResolveIpv4System;
#endif
    const auto result = ResolveIpv4Bounded(host, std::move(resolver), [this] {
        return shutdown_requested_.load(std::memory_order_acquire) ||
               !network_active_.load(std::memory_order_acquire);
    }, timeout);
    if (!result || inet_pton(AF_INET, result->c_str(), &ipv4) != 1) {
        return std::nullopt;
    }
    return result;
}

#ifdef DINERO_TEST_BUILD
unsigned P2PManager::test_resolver_in_flight() {
    return ResolverInFlightBudget()->load(std::memory_order_acquire);
}
#endif

bool P2PManager::connect_to_peer_impl(const std::string& address, uint16_t port,
                                      bool is_feeler,
                                      const std::optional<std::string>& pre_resolved_ip) {
    if (!connect_only_allows(address, port)) return false;
    if (shutdown_requested_.load(std::memory_order_acquire) ||
        !network_active_.load(std::memory_order_acquire)) {
        return false;
    }

    if (is_feeler) {
        bool expected = false;
        if (!feeler_in_progress_.compare_exchange_strong(expected, true)) {
            return false;
        }
    }
    const auto release_feeler = [this, is_feeler]() {
        if (is_feeler) feeler_in_progress_.store(false);
    };

    // 🚫 SELF-LOOP PREVENTION: Reject connections to self
    // NOTE: Localhost check relaxed to allow SSH tunnel testing (regtest)
    if (port == listen_port_) {
        // Check localhost addresses - WARN but allow for tunnel testing
        if (address == "127.0.0.1" || address == "localhost" ||
            address == "::1" || address == "0.0.0.0" || address == "::") {
            std::cout << "[P2P] ⚠️  Warning: localhost connection to own port (tunnel mode): " << address << ":" << port << std::endl;
            // Allow for SSH tunnel testing - true self-connections will fail at TCP level anyway
        }
        // Check configured external IP (still reject - this is a true self-connection)
        if (!external_ip_.empty() && address == external_ip_) {
            std::cout << "[P2P] ⚠️  Rejected self-connection to external IP: " << address << ":" << port << std::endl;
            release_feeler();
            return false;
        }
        // Check every IP bound to a local interface. This catches the case where
        // `external_ip_` was not configured but the dial target is one of our own
        // NICs (the v5-reset bug — see include/network/local_interfaces.h).
        // Without this guard, MAINNET_SEED_IPS / addrman / peers.dat replay all
        // dial the local node which then poisons the BlockDownloadScheduler with
        // a peer slot frozen at our own chain tip.
        if (dinero::network::IsLocalInterfaceIp(address)) {
            std::cout << "[P2P] ⚠️  Rejected self-connection to local interface IP: "
                      << address << ":" << port << std::endl;
            release_feeler();
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            const std::string endpoint = AddressKey(address, port);
            for (const auto& advertised : advertised_addresses_) {
                if (AddressKey(advertised.first, advertised.second) == endpoint) {
                    std::cout << "[P2P] Rejected self-connection to advertised address: "
                              << endpoint << std::endl;
                    release_feeler();
                    return false;
                }
            }
        }
    }

    // Resolve DNS to IP for dedup check (prevents duplicate connections to same IP
    // when seed list contains both raw IP and DNS name for the same server)
    std::string resolved_ip = address;
    if (!IsOnionAddress(address)) {
        const auto ip = pre_resolved_ip ? pre_resolved_ip : resolve_ipv4_for_dial(address);
        if (!ip) {
            release_feeler();
            return false;
        }
        resolved_ip = *ip;
    }

    if (is_peer_banned(address, port) || is_peer_banned(resolved_ip, port)) {
        std::cout << "[P2P] Skipping banned peer: " << address << ":" << port
                  << " (resolved " << resolved_ip << ")" << std::endl;
        release_feeler();
        return false;
    }

    // Check if already connected or connection in progress
    // The handler keys the peer by its resolved address. Reserve that same
    // key so a DNS seed cannot leave a stale connecting slot after handshake.
    std::string peer_key = dinero::network::FormatEndpoint(resolved_ip, port);
    {
        std::unique_lock<std::mutex> lock(peers_mutex_);
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (true) {
            auto it = connected_peers_.find(peer_key);
            if (it != connected_peers_.end() && it->second->is_connected) {
                release_feeler();
                return true; // Already connected
            }
            // Prevent duplicate connection attempts (race between loop iterations)
            if (connecting_peers_.count(peer_key) > 0) {
                release_feeler();
                return true; // Connection already in progress
            }
            // The previous connection to this address may still be ending, and
            // that includes clean-ups by address: let them come first.
            if (it == connected_peers_.end() ||
                it->second->address_users.load(std::memory_order_acquire) == 0) {
                break;
            }
            if (shutdown_requested_.load(std::memory_order_acquire) ||
                std::chrono::steady_clock::now() >= give_up) {
                std::cout << "[P2P] Not dialling " << peer_key
                          << " yet: its previous connection is still ending" << std::endl;
                release_feeler();
                return false;
            }
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            lock.lock();
        }
        // Check if already connected to the same resolved IP (different seed entry)
        for (const auto& [key, peer] : connected_peers_) {
            if (peer->is_connected && peer->address == resolved_ip && peer->port == port) {
                std::cout << "[P2P] Skipping " << peer_key << " — already connected to "
                          << resolved_ip << ":" << port << std::endl;
                release_feeler();
                return true;
            }
        }
        if (reserved_peer_slots_locked() >= max_total_connections_) {
            release_feeler();
            return false;
        }
        connecting_peers_.insert(peer_key);
    }

    // Create outbound connection
    // The dedup lookup already resolved this hostname. Dial the same numeric
    // address instead of doing another potentially blocking DNS lookup.
    int socket_fd = create_client_socket(resolved_ip, port);
    if (socket_fd < 0) {
        if (!shutdown_requested_.load(std::memory_order_acquire) &&
            network_active_.load(std::memory_order_acquire)) {
            std::cerr << "Failed to connect to " << peer_key << std::endl;
            mark_peer_address_attempt(resolved_ip, port, false);
        }
        // Remove from connecting set on failure
        std::lock_guard<std::mutex> lock(peers_mutex_);
        connecting_peers_.erase(peer_key);
        release_feeler();
        return false;
    }
    if (shutdown_requested_.load(std::memory_order_acquire) ||
        !network_active_.load(std::memory_order_acquire)) {
        close_socket(socket_fd);
        std::lock_guard<std::mutex> lock(peers_mutex_);
        connecting_peers_.erase(peer_key);
        release_feeler();
        return false;
    }

    // Create peer info
    // Ring 3 Phase 4c: Use shared_ptr for TS1 compliance
    auto peer = std::make_shared<PeerInfo>();
    peer->address = resolved_ip;  // Store resolved IP for dedup (not DNS name)
    peer->port = port;
    peer->is_outbound = true;
    peer->is_feeler = is_feeler;
    peer->is_connected = false;
    peer->socket_fd = socket_fd;
    peer->socket = own_socket(socket_fd);
    peer->connected_since = std::chrono::system_clock::now();
    peer->last_message_at = peer->connected_since;
    peer->last_seen = std::chrono::system_clock::now();

    // No send or receive waits for this peer in the system (see send_some).
    set_socket_nonblocking(socket_fd);

    std::cout << (is_feeler ? "Connected feeler to peer: " : "Connected to peer: ")
              << peer_key << std::endl;

    // Start peer handler thread
    // Ring 3 Phase 4c: Pass shared_ptr (copied, not moved) for TS1 compliance
#ifdef DINERO_TEST_BUILD
    if (test_before_peer_handler_start_) test_before_peer_handler_start_(socket_fd);
#endif
    if (!start_peer_handler_thread(peer)) {
        peer->socket.reset();
        std::lock_guard<std::mutex> lock(peers_mutex_);
        connecting_peers_.erase(peer_key);
        release_feeler();
        return false;
    }

    return true;
}

void P2PManager::listen_loop() {
    int listen_socket = create_listen_socket();
    if (listen_socket < 0) {
        std::cerr << "Failed to create listen socket" << std::endl;
        return;
    }
    // Same port as the v4 listener (create_listen_socket settled listen_port_).
    const int listen_socket_v6 = create_listen_socket_v6();

    while (!shutdown_requested_) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(listen_socket, &read_fds);
        if (listen_socket_v6 >= 0) FD_SET(listen_socket_v6, &read_fds);

        struct timeval timeout;
        timeout.tv_sec = 1;
        timeout.tv_usec = 0;

        const int max_fd = std::max(listen_socket, listen_socket_v6);
        int activity = select(max_fd + 1, &read_fds, nullptr, nullptr, &timeout);

        if (activity < 0 && !shutdown_requested_) {
            std::cerr << "Select error in P2P listen loop" << std::endl;
            break;
        }

        for (const int fd : {listen_socket, listen_socket_v6}) {
            if (activity <= 0 || fd < 0 || !FD_ISSET(fd, &read_fds)) continue;
            struct sockaddr_storage client_addr {};
            socklen_t client_len = sizeof(client_addr);

            int client_socket = accept(fd, (struct sockaddr*)&client_addr, &client_len);
            if (client_socket < 0) continue;
            if (!network_active_.load(std::memory_order_acquire)) {
                close_socket(client_socket);
                continue;
            }
            char buf[INET6_ADDRSTRLEN] = {};
            const bool v6 = client_addr.ss_family == AF_INET6;
            const void* ip = v6
                ? static_cast<const void*>(&reinterpret_cast<struct sockaddr_in6*>(&client_addr)->sin6_addr)
                : static_cast<const void*>(&reinterpret_cast<struct sockaddr_in*>(&client_addr)->sin_addr);
            if (inet_ntop(v6 ? AF_INET6 : AF_INET, ip, buf, sizeof(buf)) == nullptr) {
                close_socket(client_socket);
                continue;
            }
            handle_incoming_connection(client_socket, buf);
        }
    }

    // Clear listening state on shutdown
    socket_listening_.store(false, std::memory_order_release);

    close_socket(listen_socket);
    if (listen_socket_v6 >= 0) close_socket(listen_socket_v6);
}

void P2PManager::connection_manager_loop() {
    size_t connect_only_seed_offset = 0;
    while (!shutdown_requested_) {
        if (!network_active_.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lock(connection_manager_mutex_);
            connection_manager_cv_.wait_for(lock, std::chrono::seconds(1), [this] {
                return shutdown_requested_.load() || network_active_.load(std::memory_order_acquire);
            });
            continue;
        }

        // Configured direct-QUIC peers (p2p.quic_connect) stay connected.
        dial_quic_connect_targets();

        // Try to connect to bootstrap/discovered peers. Seed nodes are the
        // bootstrap surface; addrman is the Bitcoin-style rolling address book
        // fed by addr/getaddr relay.
        // TS2 COMPLIANT: Collect connection targets inside lock, connect outside lock
        std::vector<dinero::p2p::NetworkAddress> addrman_candidates;
        bool durable_outbound_full = false;
        if (address_manager_ && !connect_only_) {
            // AddrMan also contains bootstrap endpoints. Draw an extra margin
            // so those duplicates cannot crowd learned community candidates
            // out of the randomized sample.
            addrman_candidates = address_manager_->getAddresses(
                MAX_OUTBOUND_CONNECTIONS + dinero::p2p::kBootstrapRecoveryOutbound);
        }
        std::vector<std::pair<std::string, uint16_t>> anchors;
        std::vector<std::pair<std::string, uint16_t>> seeds;
        bool has_durable_capacity = true;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            anchors = anchor_nodes_;
            seeds = seed_nodes_;
            size_t active_outbound = 0;
            for (const auto& pair : connected_peers_) {
                const auto& peer = pair.second;
                // Relayed/punched peers have their own kHomePeerSlots budget.
                if (peer->is_connected && peer->is_outbound && !peer->is_feeler &&
                    !peer->is_home_peer()) {
                    ++active_outbound;
                }
            }
            has_durable_capacity = active_outbound < MAX_OUTBOUND_CONNECTIONS;
        }
        // Every configured connect= endpoint is an operator-selected target,
        // not a bootstrap introduction. Rotate the first choice so targets
        // beyond the available outbound slots get a turn after failed dials.
        if (connect_only_ && !seeds.empty()) {
            std::rotate(seeds.begin(),
                        seeds.begin() + (connect_only_seed_offset % seeds.size()),
                        seeds.end());
            ++connect_only_seed_offset;
        }

        // Dial already-known numeric/onion peers before entering any DNS
        // waiter. A slow seed name must not starve a ready community or
        // bootstrap IP. Resolve names only while a durable slot remains,
        // outside peers_mutex_, and offer each result immediately.
        std::unordered_map<std::string, std::string> resolved_candidates;
        std::vector<std::string> names_to_resolve;
        std::unordered_set<std::string> queued_names;
        const auto queue_candidate = [&](const std::string& address) {
            if (address.empty()) return;
            if (IsOnionAddress(address)) {
                resolved_candidates.emplace(address, address);
                return;
            }
            struct in_addr ipv4 {};
            if (inet_pton(AF_INET, address.c_str(), &ipv4) == 1) {
                resolved_candidates.emplace(address, address);
            } else if (queued_names.insert(address).second) {
                names_to_resolve.push_back(address);
            }
        };
        if (has_durable_capacity) {
            for (const auto& candidate : addrman_candidates) {
                queue_candidate(candidate.ip);
            }
            if (!connect_only_) {
                for (const auto& anchor : anchors) queue_candidate(anchor.first);
            }
            for (const auto& seed : seeds) queue_candidate(seed.first);
        }
        if (shutdown_requested_.load(std::memory_order_acquire)) break;
        if (!network_active_.load(std::memory_order_acquire)) continue;
        std::unordered_set<std::string> attempted_in_pass;
        std::unordered_set<std::string> successful_in_pass;
        std::unordered_set<std::string> successful_bootstrap_in_pass;
        std::unordered_set<std::string> bootstrap_endpoints;
        for (const auto& anchor : anchors) {
            bootstrap_endpoints.insert(AddressKey(anchor.first, anchor.second));
        }
        for (const auto& seed : seeds) {
            bootstrap_endpoints.insert(AddressKey(seed.first, seed.second));
        }
        const auto is_bootstrap = [&](const std::string& address, uint16_t port) {
            return bootstrap_endpoints.count(AddressKey(address, port)) > 0;
        };
        const auto dial_available_candidates = [&] {
            std::vector<std::pair<std::string, uint16_t>> seeds_to_connect;
            size_t active_peer_count = 0;
            std::unordered_set<std::string> connected_endpoints;
            {
                std::lock_guard<std::mutex> lock(peers_mutex_);

                // Deduplicate by resolved endpoint, not IP alone. Multiple valid
                // nodes can share an address while listening on different ports
                // (common in regtest and behind port-forwarding gateways).
                for (const auto& pair : connected_peers_) {
                    if (pair.second->is_connected && pair.second->is_outbound &&
                        !pair.second->is_feeler) {
                        if (!pair.second->is_home_peer()) active_peer_count++;
                        connected_endpoints.insert(
                            AddressKey(pair.second->address, pair.second->port));
                    }
                }

                // Include candidates selected in this pass. Without this set a
                // hardcoded IP and a DNS name resolving to that IP can consume two
                // outbound slots before either socket finishes connecting.
                std::unordered_set<std::string> scheduled_endpoints = connected_endpoints;
                scheduled_endpoints.insert(attempted_in_pass.begin(), attempted_in_pass.end());
                size_t successful_pending = 0;
                for (const auto& endpoint : successful_in_pass) {
                    if (connected_endpoints.count(endpoint) == 0) ++successful_pending;
                }

                auto consider_candidate = [&](const std::string& address, uint16_t port) {
                    if (active_peer_count + successful_pending +
                        seeds_to_connect.size() >= MAX_OUTBOUND_CONNECTIONS) {
                        return;
                    }
                    if (address.empty() || port == 0) {
                        return;
                    }
                    if (IsRetiredBootstrapPeer(address, port)) {
                        return;
                    }

                    std::string peer_key = dinero::network::FormatEndpoint(address, port);

                    // Skip if already connected (by peer key)
                    auto it = connected_peers_.find(peer_key);
                    if (it != connected_peers_.end() && it->second->is_connected) {
                        return;
                    }

                    // Skip if connection already in progress (prevents duplicate handlers)
                    if (connecting_peers_.count(peer_key) > 0) {
                        return;
                    }

                    const auto resolved = resolved_candidates.find(address);
                    if (resolved == resolved_candidates.end()) return;
                    const std::string& resolved_ip = resolved->second;
                    const std::string resolved_endpoint = AddressKey(resolved_ip, port);
                    if (port == listen_port_) {
                        if ((!external_ip_.empty() && resolved_ip == external_ip_) ||
                            dinero::network::IsLocalInterfaceIp(resolved_ip)) {
                            return;
                        }
                        for (const auto& advertised : advertised_addresses_) {
                            if (AddressKey(advertised.first, advertised.second) ==
                                resolved_endpoint) {
                                return;
                            }
                        }
                    }
                    if (scheduled_endpoints.count(resolved_endpoint) > 0) {
                        return;  // Same endpoint already connected or scheduled via an alias
                    }

                    seeds_to_connect.emplace_back(address, port);
                    scheduled_endpoints.insert(resolved_endpoint);
                    attempted_in_pass.insert(resolved_endpoint);
                };

                // Bootstrap nodes introduce us to the network; they do not own
                // permanent slots. Split the AddrMan draw by source, prefer
                // learned peers, and use at most a small bootstrap recovery set
                // until enough community candidates exist.
                size_t connected_community = 0;
                size_t connected_bootstrap = 0;
                for (const auto& pair : connected_peers_) {
                    const auto& peer = pair.second;
                    if (!peer->is_connected || !peer->is_outbound || peer->is_feeler) continue;
                    if (is_bootstrap(peer->address, peer->port)) {
                        ++connected_bootstrap;
                    } else {
                        ++connected_community;
                    }
                }

                std::vector<dinero::p2p::NetworkAddress> community_candidates;
                community_candidates.reserve(addrman_candidates.size());
                for (const auto& candidate : addrman_candidates) {
                    if (!is_bootstrap(candidate.ip, candidate.port)) {
                        community_candidates.push_back(candidate);
                    }
                }
                const auto autonomy = dinero::p2p::EvaluateBootstrapAutonomy(
                    connected_community);

                for (const auto& candidate : community_candidates) {
                    consider_candidate(candidate.ip, candidate.port);
                }

                if (connect_only_) {
                    for (const auto& seed : seeds) {
                        consider_candidate(seed.first, seed.second);
                    }
                } else {
                    size_t bootstrap_pending = 0;
                    for (const auto& endpoint : successful_bootstrap_in_pass) {
                        if (connected_endpoints.count(endpoint) == 0) ++bootstrap_pending;
                    }
                    size_t bootstrap_budget = autonomy.max_bootstrap_hot >
                            connected_bootstrap + bootstrap_pending
                        ? autonomy.max_bootstrap_hot - connected_bootstrap - bootstrap_pending
                        : 0;
                    const auto consider_bootstrap = [&](const std::string& address, uint16_t port) {
                        if (bootstrap_budget == 0) return;
                        const size_t before = seeds_to_connect.size();
                        consider_candidate(address, port);
                        if (seeds_to_connect.size() != before) {
                            --bootstrap_budget;
                        }
                    };
                    for (const auto& anchor : anchors) {
                        consider_bootstrap(anchor.first, anchor.second);
                    }
                    for (const auto& seed : seeds) {
                        consider_bootstrap(seed.first, seed.second);
                    }
                }
            }

            // TS2 COMPLIANT: Perform blocking connect operations outside lock.
            for (const auto& seed : seeds_to_connect) {
                if (shutdown_requested_.load(std::memory_order_acquire)) break;
                if (!network_active_.load(std::memory_order_acquire)) break;
#ifdef DINERO_TEST_BUILD
                if (test_connection_manager_dial_) {
                    if (test_connection_manager_dial_(seed.first, seed.second)) {
                        const auto endpoint =
                            AddressKey(resolved_candidates.at(seed.first), seed.second);
                        successful_in_pass.insert(endpoint);
                        if (is_bootstrap(seed.first, seed.second)) {
                            successful_bootstrap_in_pass.insert(endpoint);
                        }
                    }
                    continue;
                }
#endif
                const auto resolved = resolved_candidates.find(seed.first);
                if (resolved == resolved_candidates.end()) continue;
                if (connect_to_peer_impl(seed.first, seed.second, false, resolved->second)) {
                    const auto endpoint = AddressKey(resolved->second, seed.second);
                    successful_in_pass.insert(endpoint);
                    if (is_bootstrap(seed.first, seed.second)) {
                        successful_bootstrap_in_pass.insert(endpoint);
                    }
                }
            }
            size_t successful_pending = 0;
            for (const auto& endpoint : successful_in_pass) {
                if (connected_endpoints.count(endpoint) == 0) ++successful_pending;
            }
            durable_outbound_full =
                active_peer_count + successful_pending >= MAX_OUTBOUND_CONNECTIONS;
        };
        dial_available_candidates();
        for (const auto& name : names_to_resolve) {
            if (durable_outbound_full || shutdown_requested_.load(std::memory_order_acquire) ||
                !network_active_.load(std::memory_order_acquire)) break;
            if (const auto ip = resolve_ipv4_for_dial(name)) {
                resolved_candidates.emplace(name, *ip);
                dial_available_candidates();
            }
        }
        if (shutdown_requested_.load(std::memory_order_acquire)) break;
        if (!network_active_.load(std::memory_order_acquire)) continue;

        // Bitcoin-style feeler: once durable outbound capacity is full, use
        // one extra short-lived connection every two minutes to test a NEW
        // AddrMan entry. A successful handshake promotes the address to TRIED;
        // the connection is then closed without displacing any durable peer.
        const auto feeler_now = std::chrono::steady_clock::now();
        if (durable_outbound_full && address_manager_ &&
            !feeler_in_progress_.load(std::memory_order_acquire) &&
            feeler_now - last_feeler_attempt_ >= FEELER_INTERVAL) {
            last_feeler_attempt_ = feeler_now;
            const auto candidates = address_manager_->getNewAddressesForFeeler(1);
            if (!candidates.empty()) {
                connect_to_peer_impl(candidates.front().ip,
                                     candidates.front().port, true);
            }
        }

        // NAT traversal Phase D-2: after the direct-dial pass, look at
        // relay hints we've ingested via slice 4b and dial-via-relay any
        // target_node_ids we don't currently have a peer for. Bounded by
        // MAX_OUTBOUND_CONNECTIONS; per-target backoff prevents thrashing
        // on stale hints; SendRelayConnect's own 10s timeout (D-1) handles
        // unresponsive relays. No-op when relay_hints_by_target_ is empty
        // (the default for nodes that haven't been gossiped any hints).
        OrchestrateRelayDials();

        // ✅ LIGHTWEIGHT KEEPALIVE: Send PING every 30s to prevent NAT timeout
        {
            std::vector<std::string> peers_to_ping;
            auto now = std::chrono::steady_clock::now();

            // Collect peers that need pings (avoiding nested locks)
            {
                std::lock_guard<std::mutex> lock(peers_mutex_);
                for (auto& [peer_key, peer] : connected_peers_) {
                    if (!peer->is_connected) continue;

                    auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - peer->last_ping_sent);
                    if (elapsed.count() >= 30) {
                        peers_to_ping.push_back(peer_key);
                        peer->last_ping_sent = now;
                    }
                }
            }

            // Send pings outside the lock to avoid deadlock
            const uint32_t our_validated_height =
                height_provider_ ? height_provider_() : 0;
            for (const auto& peer_key : peers_to_ping) {
                uint64_t nonce = SecureRandom::GetUInt64();
                auto ping_msg = P2PMessage::create_ping(nonce, our_validated_height);
                send_to_peer(peer_key, ping_msg);
            }
        }

        // Ring 3 Phase 4e: TS3 Fix - Interruptible wait instead of sleep_for
        // Allows immediate wakeup on shutdown, achieving full TS3.4 compliance
        {
            std::unique_lock<std::mutex> lock(connection_manager_mutex_);
            connection_manager_cv_.wait_for(lock, std::chrono::seconds(10),
                [this]{ return shutdown_requested_.load(); });
        }
    }
}

void P2PManager::handle_incoming_connection(int client_socket, const std::string& client_address) {
    if (!network_active_.load(std::memory_order_acquire)) {
        close_socket(client_socket);
        return;
    }

    // SELF-LOOP PREVENTION: Only reject true self-connections
    // Note: For incoming connections, we cannot know the peer's listening port
    // (only their ephemeral source port). Self-connection prevention is primarily
    // handled in the outbound connect_to_peer() logic which checks both IP and port.
    //
    // For incoming: Only reject if from our configured external IP (true self-connection)
    if (!external_ip_.empty() && client_address == external_ip_) {
        std::cout << "[P2P] 🚫 Rejected incoming self-connection from external IP: " << client_address << std::endl;
        close_socket(client_socket);
        return;
    }
    // Localhost connections are allowed (enables multi-node local testing)

    // No send or receive waits for this peer in the system (see send_some).
    set_socket_nonblocking(client_socket);

    // ✅ TCP KEEPALIVE: without this, an inbound peer whose connection goes
    // silently dead (no FIN/RST) is invisible until the OS's own default
    // keepalive interval elapses — hours, not the ~150s this configures. If
    // that peer happened to own HeaderSync's single in-flight request, header
    // sync stays wedged for the entire window. create_client_socket already
    // does this for outbound connections; this accepted socket needs its own
    // call — keepalive set on the listening socket does not inherit to it.
    set_socket_keepalive(client_socket);

    // Extract actual source port from socket (fixes peer key collision bug)
    struct sockaddr_storage peer_addr {};
    socklen_t addr_len = sizeof(peer_addr);
    uint16_t source_port = 0;

    if (getpeername(client_socket, (struct sockaddr*)&peer_addr, &addr_len) == 0) {
        source_port = peer_addr.ss_family == AF_INET6
                          ? ntohs(reinterpret_cast<struct sockaddr_in6*>(&peer_addr)->sin6_port)
                          : ntohs(reinterpret_cast<struct sockaddr_in*>(&peer_addr)->sin_port);
    } else {
        std::cerr << "[P2P] Warning: Failed to get peer source port: " << strerror(errno) << std::endl;
        // Fallback: Use socket FD as unique identifier
        source_port = static_cast<uint16_t>(client_socket & 0xFFFF);
    }

    if (is_peer_banned(client_address, source_port) || is_peer_banned(client_address, 0)) {
        std::cout << "[P2P] Rejected banned inbound peer: "
                  << client_address << ":" << source_port << std::endl;
        close_socket(client_socket);
        return;
    }

    // Reserve the socket before spawning its handshake thread. Otherwise two
    // accepts in the same listen-loop pass can both pass the cap check while
    // neither handler has inserted its peer yet.
    const std::string peer_key = dinero::network::FormatEndpoint(client_address, source_port);
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        std::string why;
        if (!inbound_slot_available_locked(client_address, &why) ||
            connecting_peers_.count(peer_key) || address_in_use_locked(peer_key)) {
            std::cout << "[P2P] " << (why.empty() ? "Duplicate inbound peer" : why)
                      << ", rejecting " << peer_key << std::endl;
            close_socket(client_socket);
            return;
        }
        connecting_peers_.insert(peer_key);
    }

    // Ring 3 Phase 4c: Create peer with shared_ptr for TS1 compliance
    auto peer = std::make_shared<PeerInfo>();
    peer->address = client_address;
    peer->port = source_port;  // Use actual source port for unique peer key
    peer->is_outbound = false;
    peer->is_connected = false;
    peer->socket_fd = client_socket;
    peer->socket = own_socket(client_socket);
    peer->connected_since = std::chrono::system_clock::now();
    peer->last_message_at = peer->connected_since;
    peer->last_seen = std::chrono::system_clock::now();
    // lifetime_state initialized to ALLOCATED by default

    std::cout << "Incoming connection from: " << client_address << ":" << source_port << std::endl;

    // Start peer handler thread
#ifdef DINERO_TEST_BUILD
    if (test_before_peer_handler_start_) test_before_peer_handler_start_(client_socket);
#endif
    if (!start_peer_handler_thread(peer)) {
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            connecting_peers_.erase(peer_key);
        }
        peer->socket.reset();
    }
}

// Task 5: Decrypted-frame extraction loop for QUIC relay virtual peers.
// Runs on its own thread (spawned by start_peer_handler_thread — Task 6).
// Blocks on ReadDecryptedStream up to 200 ms per call so it does not spin,
// reassembles the varint-framed application stream, deserialises each frame
// and enqueues it to the virtual peer's relay_inbox (same path as
// enqueue_relay_frame used by the plaintext path).
void P2PManager::run_relay_quic_reader_loop(std::shared_ptr<PeerInfo> peer) {
    std::vector<uint8_t> stream_buffer;
    const auto virtual_peer_key = peer->to_string();
    // Gate on lifetime_state, not is_connected. is_connected is only set AFTER
    // perform_handshake completes — but the inbound side of perform_handshake
    // blocks on receive_peer_message waiting for the version message, which is
    // delivered BY this reader loop. Gating on is_connected was a chicken-and-egg
    // that made the loop exit immediately on inbound relay circuits, never
    // feeding relay_inbox_frames, leaving perform_handshake blocked forever.
    // lifetime_state is set to RUNNING at peer_handler_loop entry — BEFORE this
    // reader loop is spawned — so it's the correct lifecycle anchor.
    while (!shutdown_requested_.load()) {
        const auto state = peer->lifetime_state.load(std::memory_order_acquire);
        if (state != PeerLifetimeState::RUNNING && state != PeerLifetimeState::ALLOCATED) {
            break;
        }
        if (!peer->relay_quic_session) break;
        auto chunk = peer->relay_quic_session->ReadDecryptedStream(
            std::chrono::milliseconds(200));
        if (chunk.empty()) {
            // A session that died (idle timeout, peer close, fatal error)
            // returns immediately with nothing: without this the loop spins
            // and the peer is never cleaned up.
            if (!peer->relay_quic_session->active()) {
                std::cout << "[P2P] quic-transport: session ended for " << virtual_peer_key
                          << " (" << peer->relay_quic_session->last_error()
                          << ") — disconnecting" << std::endl;
                // A circuit that died counts against its relay; this disconnect
                // pre-empts the idle reaper that used to report it.
                if (peer->via_relay) {
                    note_relay_outcome(peer->via_relay->relay_peer_address, false);
                }
                disconnect_peer(virtual_peer_key);
                break;
            }
            continue;
        }
        stream_buffer.insert(stream_buffer.end(), chunk.begin(), chunk.end());

        while (!stream_buffer.empty()) {
            uint64_t frame_len = 0;
            size_t prefix_len = 0;
            if (!PeekVarInt(stream_buffer, 0, &frame_len, &prefix_len)) break;
            if (frame_len > 4ULL * 1024 * 1024) {
                std::cout << "[P2P] relay-transport: QUIC stream frame too large for "
                          << virtual_peer_key << std::endl;
                stream_buffer.clear();
                break;
            }
            const auto total_len = prefix_len + static_cast<size_t>(frame_len);
            if (stream_buffer.size() < total_len) break;
            std::vector<uint8_t> frame(
                stream_buffer.begin() + static_cast<std::ptrdiff_t>(prefix_len),
                stream_buffer.begin() + static_cast<std::ptrdiff_t>(total_len));
            stream_buffer.erase(
                stream_buffer.begin(),
                stream_buffer.begin() + static_cast<std::ptrdiff_t>(total_len));
            if (!P2PMessage::deserialize(frame)) {
                std::cout << "[P2P] relay-transport: dropped malformed decrypted QUIC frame for "
                          << virtual_peer_key << std::endl;
                continue;
            }
            if (!enqueue_relay_frame(virtual_peer_key, frame)) {
                std::cout << "[P2P] relay-transport: failed to queue decrypted QUIC frame for "
                          << virtual_peer_key << std::endl;
            }
        }
    }
}

bool P2PManager::start_peer_handler_thread(std::shared_ptr<PeerInfo> peer) {
    if (!peer || shutdown_requested_.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(peer_threads_mutex_);
    if (shutdown_requested_.load(std::memory_order_acquire)) {
        return false;
    }
    return spawn_peer_thread_locked(
        [this, peer, socket = peer->socket, address = use_address(peer)]() mutable {
            peer_handler_loop(peer);
            socket.reset();
            address.reset();
        });
}

bool P2PManager::spawn_peer_thread_locked(std::function<void()> fn) {
    // Reap threads whose function already returned: join() is immediate.
    // Without this every peer that ever connected (or failed to) kept its
    // thread until stop().
    for (auto it = peer_threads_.begin(); it != peer_threads_.end();) {
        if (it->done && it->done->load(std::memory_order_acquire)) {
            if (it->thread && it->thread->joinable()) it->thread->join();
            it = peer_threads_.erase(it);
        } else {
            ++it;
        }
    }
    auto done = std::make_shared<std::atomic<bool>>(false);
    try {
        auto thread = std::make_unique<std::thread>([fn = std::move(fn), done]() {
            fn();
            done->store(true, std::memory_order_release);
        });
        peer_threads_.push_back(PeerThread{std::move(thread), done});
    } catch (const std::system_error& e) {
        std::cerr << "[P2P] could not start peer thread: " << e.what() << std::endl;
        return false;
    }
    return true;
}

// Ring 3 Phase 4c: TS1-compliant peer_handler_loop
// ==================================================
// CRITICAL FIX: No raw pointers across lock boundaries
// Uses weak_ptr to prevent use-after-free when peer is erased by another thread
void P2PManager::peer_handler_loop(std::shared_ptr<PeerInfo> peer) {
    std::string peer_key = peer->to_string();

    // TS1 Invariant L1: Transition to RUNNING state
    peer->lifetime_state.store(PeerLifetimeState::RUNNING);

    // Add to connected peers (manager takes ownership via shared_ptr)
    std::weak_ptr<PeerInfo> peer_weak;  // TS1 Invariant O1: Worker holds weak_ptr only
    bool capacity_refused = false;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        const auto existing = connected_peers_.find(peer_key);
        const bool already_reserved = existing != connected_peers_.end() &&
                                      existing->second == peer;
        if (!already_reserved && active_peer_count_locked() >= max_total_connections_) {
            connecting_peers_.erase(peer_key);
            capacity_refused = true;
        } else {
            connected_peers_[peer_key] = peer;  // shared_ptr copied (not moved)
            peer_weak = peer;  // Create weak_ptr for thread-safe access
        }
    }
    if (capacity_refused) {
        peer->lifetime_state.store(PeerLifetimeState::STOPPING, std::memory_order_release);
        peer->socket_fd = -1;
        peer->socket.reset();
        if (peer->relay_quic_session) peer->relay_quic_session->Close();
        std::cout << "[P2P] Total connection limit reached ("
                  << max_total_connections_ << "), rejecting " << peer_key << std::endl;
        return;
    }

    // Perform handshake
    // TS1 CRITICAL: Lock weak_ptr before access, proving peer is still alive
    auto peer_locked = peer_weak.lock();
    if (!peer_locked) {
        std::cerr << "Handshake failed with " << peer_key << std::endl;
        // Clear connecting guard on handshake failure
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            connecting_peers_.erase(peer_key);
        }
        cleanup_peer(peer_key);
        return;
    }

    // For QUIC-encrypted virtual peers, wait for the QUIC handshake to complete
    // before invoking the dineroid app-layer handshake. perform_handshake() sends
    // bytes via send_relay_data_to_virtual_peer which requires handshake_ready().
    if (peer_locked->uses_quic_stream()) {
        // Relay outcomes feed relay health scoring; a direct peer has no relay.
        const std::string circuit_relay =
            peer_locked->via_relay ? peer_locked->via_relay->relay_peer_address : std::string();
        if (!peer_locked->relay_quic_session) {
            std::cerr << "[P2P] relay-handshake: QUIC virtual peer has no session for "
                      << peer_key << std::endl;
            if (!circuit_relay.empty()) note_relay_outcome(circuit_relay, false);
            cleanup_peer(peer_key);
            return;
        }
        auto ready = peer_locked->relay_quic_session->WaitHandshakeReady();
        if (ready.wait_for(std::chrono::seconds(10)) != std::future_status::ready ||
            !ready.get()) {
            std::cout << "[P2P] relay-transport: QUIC handshake did not become ready "
                      << "within 10s for " << peer_key << std::endl;
            if (!circuit_relay.empty()) note_relay_outcome(circuit_relay, false);
            cleanup_peer(peer_key);
            return;
        }
        if (!circuit_relay.empty()) note_relay_outcome(circuit_relay, true);
        std::cout << "[P2P] relay-handshake: QUIC handshake ready for "
                  << peer_key << " — starting dineroid" << std::endl;

        // Spawn the decrypted-stream reader thread. It pumps decrypted bytes
        // from the QuicSession outbox into enqueue_relay_frame.
        {
            std::lock_guard<std::mutex> lock(peer_threads_mutex_);
            if (!shutdown_requested_.load(std::memory_order_acquire)) {
                spawn_peer_thread_locked(
                    [this, peer_locked, address = use_address(peer_locked)]() mutable {
                        run_relay_quic_reader_loop(peer_locked);
                        address.reset();
                    });
            }
        }
    }

    if (!perform_handshake(peer_locked.get())) {
        std::cerr << "Handshake failed with " << peer_key << std::endl;
        // Clear connecting guard on handshake failure
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            connecting_peers_.erase(peer_key);
        }
        cleanup_peer(peer_key);
        return;
    }

    // Handshake succeeded — clear connecting guard
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        connecting_peers_.erase(peer_key);
    }

    if (peer_locked->is_feeler) {
        std::cout << "[P2P] Feeler handshake succeeded for " << peer_key
                  << "; address promoted and transient connection closed"
                  << std::endl;
        cleanup_peer(peer_key);
        return;
    }

    // TS1 ASSERTION A1: Peer accessed only in valid states (RUNNING or STOPPING)
    auto state = peer_locked->lifetime_state.load();
    assert(state == PeerLifetimeState::RUNNING || state == PeerLifetimeState::STOPPING);
    (void)state;  // Suppress unused variable warning in release builds

    // Notify connection
    if (peer_connected_handler_) {
        peer_connected_handler_(peer_key);
    }

    // Message loop
    // TS1 CRITICAL: Lock weak_ptr on EACH iteration (prevents use-after-free)
    while (!shutdown_requested_) {
        // TS1 CHECK: Lock weak_ptr → proves peer not destroyed
        auto peer_locked = peer_weak.lock();
        if (!peer_locked || !peer_locked->is_connected) {
            // Peer was destroyed by another thread, or disconnected
            std::cout << "Connection lost with " << peer_key << std::endl;
            break;
        }

        // TS1 ASSERTION A2: Peer accessed only in valid states during message loop
        auto state = peer_locked->lifetime_state.load();
        assert(state == PeerLifetimeState::RUNNING || state == PeerLifetimeState::STOPPING);
        (void)state;

        auto message = receive_peer_message(peer_locked.get());
        if (!message) {
            std::cout << "Connection lost with " << peer_key << std::endl;
            break;
        }

        // Update last_seen (lock weak_ptr again)
        peer_locked = peer_weak.lock();
        if (peer_locked) {
            // The keepalive reaper reads last_message_at under peers_mutex_.
            // Use the same lock for direct-peer receive updates as relay peers.
            std::lock_guard<std::mutex> lock(peers_mutex_);
            message->source_session = peer_locked->our_nonce;
            peer_locked->last_message_at = std::chrono::system_clock::now();
            peer_locked->last_seen = std::chrono::system_clock::now();
        }

        process_message(peer_key, *message);
    }

    // TS1 Invariant L2: Transition to STOPPING state
    {
        auto peer_locked = peer_weak.lock();
        if (peer_locked) {
            peer_locked->lifetime_state.store(PeerLifetimeState::STOPPING);
        }
    }

    // Notify disconnection
    if (peer_disconnected_handler_) {
        peer_disconnected_handler_(peer_key);
    }

    // TS1 Note: cleanup_peer will enforce join-before-erase in Phase 4c
    cleanup_peer(peer_key);

    // TS1 Invariant L3: Thread exits, ready for JOINED state
    // (cleanup_peer will transition to JOINED after this thread is joined)
}

// P2P sync fix: Helper to parse version message and extract peer info
// Bitcoin version message format:
//   version:     4 bytes  (offset 0)
//   services:    8 bytes  (offset 4)
//   timestamp:   8 bytes  (offset 12)
//   addr_recv:  26 bytes  (offset 20)
//   addr_from:  26 bytes  (offset 46)
//   nonce:       8 bytes  (offset 72)
//   user_agent:  var_str  (offset 80) - varint length + string
//   start_height: 4 bytes (after user_agent)
//   relay:       1 byte   (optional, after start_height)
static void parse_version_payload(const std::vector<uint8_t>& payload, PeerInfo* peer) {
    if (!peer || payload.size() < 12) {
        return;
    }

    // Parse protocol version + advertised service flags.
    peer->protocol_version = ReadLE32(payload, 0);
    peer->service_flags = ReadLE64(payload, 4);
    peer->compact_timing_capable.store(
        (peer->service_flags & ServiceFlags::NODE_COMPACT_TIMING_V1) != 0,
        std::memory_order_release);
    peer->orchard_capable.store(
        (peer->service_flags & ServiceFlags::NODE_ORCHARD_V1) != 0,
        std::memory_order_release);
    peer->dinero_shielded_capable.store(
        (peer->service_flags & ServiceFlags::NODE_DINERO_SHIELDED_V1) != 0,
        std::memory_order_release);

    // NAT traversal Phase 1A: capture the remote nonce so we can sign it
    // back in our `dineroid` message. Layout is fixed by the Bitcoin version
    // message: services(8) + timestamp(8) + addrRecv(26) + addrFrom(26) +
    // nonce(8), so nonce begins at offset 72.
    if (payload.size() >= 80) {
        peer->their_nonce = ReadLE64(payload, 72);
    }

    // Gap 1 (peer-reported external-IP learning): extract the IPv4 in addrRecv —
    // the address this peer reports as OURS. addrRecv starts at offset 20
    // (services[8]@20, IP[16]@28, port[2]@44); an IPv4-mapped IPv6 carries the
    // 4 IPv4 octets at offset 40-43. 0.0.0.0 means a legacy peer that zero-fills
    // addrRecv — ignore those. The caller (which holds the P2PManager) feeds a
    // non-empty reported_local_addr into self-address vote scoring.
    // Anything not in the ::ffff:0:0/96 form is a plain IPv6 address.
    if (payload.size() >= 46) {
        static const uint8_t kMapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        static const uint8_t kZero[16] = {};
        if (std::memcmp(payload.data() + 28, kMapped, 12) != 0) {
            char buf[INET6_ADDRSTRLEN] = {};
            if (std::memcmp(payload.data() + 28, kZero, 16) != 0 &&
                inet_ntop(AF_INET6, payload.data() + 28, buf, sizeof(buf)) != nullptr) {
                peer->reported_local_addr = buf;
            }
        } else {
            const uint8_t a = payload[40], b = payload[41], c = payload[42], d = payload[43];
            if (!(a == 0 && b == 0 && c == 0 && d == 0)) {
                peer->reported_local_addr = std::to_string(a) + "." + std::to_string(b) +
                                            "." + std::to_string(c) + "." + std::to_string(d);
            }
        }
    }

    // User agent and start_height are optional for malformed/minimal payloads.
    if (payload.size() <= 80) {
        return;
    }

    // Parse user_agent at offset 80 (variable length varint + bytes).
    size_t offset = 80;
    uint64_t ua_len = 0;
    if (!ReadVarInt(payload, offset, &ua_len)) {
        return;
    }

    if (ua_len > payload.size() - offset) {
        return;
    }
    // Cap user-agent to 256 bytes to prevent memory abuse
    size_t safe_ua_len = std::min(static_cast<size_t>(ua_len), size_t{256});
    peer->user_agent.assign(payload.begin() + offset, payload.begin() + offset + safe_ua_len);
    offset += static_cast<size_t>(ua_len);

    // Parse start_height (4 bytes, little-endian) after user_agent.
    if (payload.size() >= offset + 4) {
        const uint32_t start_height = ReadLE32(payload, offset);
        peer->start_height = start_height;
        peer->best_known_height = start_height;
        peer->best_height = start_height;  // Transitional mirror for legacy callers.
    }
}

static uint32_t advertised_peer_height(const PeerInfo& peer) {
    return std::max(peer.best_known_height, peer.start_height);
}

static void seed_peer_sync_telemetry(PeerInfo* peer, uint32_t local_height) {
    if (!peer || local_height == 0) {
        return;
    }

    const uint32_t advertised_height = advertised_peer_height(*peer);
    if (advertised_height == 0) {
        return;
    }

    // Snapshot/bootstrap restores can legitimately advance our validated tip
    // before we exchange fresh headers or blocks with a peer. Clamp telemetry
    // to the lower of our local height and the peer's advertised best height.
    const uint32_t effective_height = std::min(local_height, advertised_height);
    peer->synced_headers = std::max(peer->synced_headers, effective_height);
    peer->synced_blocks = std::max(peer->synced_blocks, effective_height);
}

namespace {
bool SupportsReleaseServices(const PeerInfo& peer, uint64_t required) {
    uint64_t supported = 0;
    if (peer.compact_timing_capable.load(std::memory_order_acquire))
        supported |= ServiceFlags::NODE_COMPACT_TIMING_V1;
    if (peer.orchard_capable.load(std::memory_order_acquire))
        supported |= ServiceFlags::NODE_ORCHARD_V1;
    if (peer.dinero_shielded_capable.load(std::memory_order_acquire))
        supported |= ServiceFlags::NODE_DINERO_SHIELDED_V1;
    return (supported & required) == required;
}
const char* ReleaseUpgradeReason(uint64_t required) {
    // The newest rule names the release that a refused peer needs.
    if (required & ServiceFlags::NODE_DINERO_SHIELDED_V1)
        return "upgrade-required: dinero-shielded-v1";
    if (required & ServiceFlags::NODE_ORCHARD_V1)
        return (required & ServiceFlags::NODE_COMPACT_TIMING_V1)
            ? "upgrade-required: compact-v1-60s-v1 orchard-v1"
            : "upgrade-required: orchard-v1";
    return "upgrade-required: compact-v1-60s-v1";
}
} // namespace

uint64_t P2PManager::required_release_services() const {
    return release_services_provider_ ? release_services_provider_() : 0;
}

bool P2PManager::release_peer_allowed(const PeerInfo& peer) const {
    return SupportsReleaseServices(peer, required_release_services());
}

bool P2PManager::check_release_handshake(PeerInfo* peer) {
    const auto required = required_release_services();
    if (SupportsReleaseServices(*peer, required)) return true;
    const std::string reason = ReleaseUpgradeReason(required);
    std::cout << "[Handshake] " << reason << std::endl;
    // Standard reject framing (short CompactSize strings), best effort. Old
    // clients may display the reason; the server cannot change their UI.
    P2PMessage reject;
    reject.command = "reject";
    reject.payload = {7, 'v', 'e', 'r', 's', 'i', 'o', 'n', 0x11}; // REJECT_OBSOLETE
    reject.payload.push_back(static_cast<uint8_t>(reason.size()));
    reject.payload.insert(reject.payload.end(), reason.begin(), reason.end());
    send_peer_message(peer, reject);
    return false;
}

bool P2PManager::enforce_release_compatibility(const std::string& key) {
    // Query outside peers_mutex_: never acquire a chain lock under a peer lock.
    const auto required = required_release_services();
    if (required == 0) return true;
    std::shared_ptr<PeerInfo> peer;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        const auto it = connected_peers_.find(key);
        if (it != connected_peers_.end()) peer = it->second;
    }
    if (!peer) return false;
    if (SupportsReleaseServices(*peer, required)) return true;
    std::cout << "[P2P] " << ReleaseUpgradeReason(required) << " peer=" << key << std::endl;
    disconnect_peer(key);
    return false;
}

void P2PManager::sweep_release_compatibility() {
    // Capture the complete selected-chain policy before peers_mutex_.
    const auto required = required_release_services();
    if (required == 0) return;
    std::vector<std::string> peers;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [key, peer] : connected_peers_) {
            // Handshakes enforce their own policy. Do not evict an upgraded
            // peer while its version has not yet been read/published.
            if (peer && peer->is_connected &&
                peer->release_handshake_complete.load(std::memory_order_acquire) &&
                !SupportsReleaseServices(*peer, required))
                peers.push_back(key);
        }
    }
    for (const auto& key : peers) enforce_release_compatibility(key);
}

bool P2PManager::perform_handshake(PeerInfo* peer) {
    // P2P sync fix: Get actual chain height instead of hardcoded 0
    uint32_t our_height = height_provider_ ? height_provider_() : 0;

    // Get service flags (prune-aware: NODE_NETWORK_LIMITED if pruned/snapshot)
    uint64_t our_services = service_flags_provider_ ? service_flags_provider_() : 0;

    // NAT traversal Phase 1A: pre-generate the version nonce so it can be
    // tracked on PeerInfo and later compared against the signature in the
    // remote peer's `dineroid` message. SecureRandom guarantees 0 is never
    // returned for any practical run, but the explicit_nonce=0 sentinel
    // means "auto-gen", so re-roll defensively.
    peer->our_nonce = SecureRandom::GetUInt64();
    if (peer->our_nonce == 0) peer->our_nonce = 1;
    version_nonces_.Remember(peer->our_nonce);

    std::cout << "[Handshake DEBUG] Starting handshake with " << peer->to_string()
              << " (outbound=" << peer->is_outbound << ")" << std::endl;

    if (peer->is_outbound) {
        // Send version message with actual chain height and service flags.
        // Pass peer->address as addrRecv so the peer can learn its own IP from us.
        auto version_msg = P2PMessage::create_version(protocol_version_, our_height, our_services,
                                                     user_agent_, peer->our_nonce, peer->address,
                                                     peer->port, listen_port_);
        if (!send_peer_message(peer, version_msg)) {
            return false;
        }

        // Wait for version response
        auto response = receive_peer_message(peer);
        if (!response || response->command != "version") {
            return false;
        }

        // P2P sync fix: Parse peer's version info (including their chain height)
        parse_version_payload(response->payload, peer);
        if (!check_release_handshake(peer)) return false;
        if (version_nonces_.Contains(peer->their_nonce)) {
            std::cout << "[Handshake] Rejected self-connection by version nonce from "
                      << peer->to_string() << std::endl;
            return false;
        }
        // Gap 1: feed the address this peer reported as ours into vote scoring.
        record_self_address_report(peer->reported_local_addr, peer->address);
        seed_peer_sync_telemetry(peer, our_height);

        // NAT traversal Phase 1A: optional post-version, pre-verack identity
        // exchange. Both sides must advertise NODE_DINERO_V2 AND we must have
        // a local identity wired. Either side missing => skip silently and
        // continue legacy verack flow (backward compatibility).
        const bool both_v2 = (peer->service_flags & ServiceFlags::NODE_DINERO_V2) &&
                             (our_services & ServiceFlags::NODE_DINERO_V2);
        if (both_v2 && node_identity_) {
            if (!ExchangeDineroId(peer)) return false;
        } else if (node_identity_ && peer->uses_quic_stream()) {
            // A QUIC peer must prove its identity: a relay stripping the
            // NODE_DINERO_V2 bit must not skip the check.
            std::cout << "[Handshake] QUIC peer " << peer->to_string()
                      << " did not offer dineroid; disconnecting" << std::endl;
            return false;
        }
        // NAT traversal Phase 1A.2: BIP155 sendaddrv2 negotiation. Gated on
        // the same NODE_DINERO_V2 capability (no separate flag — addrv2 is
        // tied to v2 protocol). Identity is NOT a prereq here — addrv2
        // works fine without proven identity.
        if (both_v2) {
            ExchangeSendAddrV2(peer);
        }

        // Send verack
        auto verack_msg = P2PMessage::create_verack();
        if (!send_peer_message(peer, verack_msg)) {
            return false;
        }

        // Wait for verack
        response = receive_peer_message(peer);
        if (!response || response->command != "verack") {
            return false;
        }

        // NAT traversal Phase C3 slice 4a: post-verack on the outbound side,
        // if this peer is in our configured relay list, ask it to advertise
        // us. Sending here (rather than inside dineroid) keeps the handshake
        // ordering BIP155-clean and avoids any chance of the relay holding
        // up verack while it validates the registration.
        if (!peer->is_feeler) {
            SendRelayRegisterIfConfigured(peer);
            // NAT traversal Phase C3 slice 4b: also tell non-relay peers about
            // our existing relay registrations so they can dial us via relay.
            SendRelayHintsIfApplicable(peer, our_services);
            // On-connect catch-up: tell this peer about every target currently
            // registered with us.
            SendRelayRegistryToNewPeer(peer);
        }

    } else {
        // Wait for version message
        std::cout << "[Handshake DEBUG] Waiting for version message from inbound peer..." << std::endl;
        auto version_msg = receive_peer_message(peer);
        if (!version_msg) {
            std::cout << "[Handshake DEBUG] receive_message returned nullptr (timeout/disconnect/parse error)" << std::endl;
            return false;
        }
        if (version_msg->command != "version") {
            std::cout << "[Handshake DEBUG] Expected 'version' but got '" << version_msg->command << "'" << std::endl;
            return false;
        }
        std::cout << "[Handshake DEBUG] Got version message, command='" << version_msg->command << "'" << std::endl;

        // P2P sync fix: Parse peer's version info (including their chain height)
        parse_version_payload(version_msg->payload, peer);
        if (!check_release_handshake(peer)) return false;
        if (version_nonces_.Contains(peer->their_nonce)) {
            std::cout << "[Handshake] Rejected self-connection by version nonce from "
                      << peer->to_string() << std::endl;
            return false;
        }
        // Gap 1: feed the address this peer reported as ours into vote scoring.
        record_self_address_report(peer->reported_local_addr, peer->address);
        seed_peer_sync_telemetry(peer, our_height);

        // Send version response with actual chain height and service flags.
        // Pass peer->address as addrRecv so the peer can learn its own IP from us.
        auto response = P2PMessage::create_version(protocol_version_, our_height, our_services,
                                                  user_agent_, peer->our_nonce, peer->address,
                                                  peer->port, listen_port_);
        if (!send_peer_message(peer, response)) {
            return false;
        }

        // NAT traversal Phase 1A: see outbound branch above. Same gating
        // logic; this is symmetric so both sides reach this point with the
        // same view of NODE_DINERO_V2 + identity availability.
        const bool both_v2 = (peer->service_flags & ServiceFlags::NODE_DINERO_V2) &&
                             (our_services & ServiceFlags::NODE_DINERO_V2);
        if (both_v2 && node_identity_) {
            if (!ExchangeDineroId(peer)) return false;
        } else if (node_identity_ && peer->uses_quic_stream()) {
            // A QUIC peer must prove its identity: a relay stripping the
            // NODE_DINERO_V2 bit must not skip the check.
            std::cout << "[Handshake] QUIC peer " << peer->to_string()
                      << " did not offer dineroid; disconnecting" << std::endl;
            return false;
        }
        // NAT traversal Phase 1A.2: BIP155 sendaddrv2 negotiation. Gated on
        // the same NODE_DINERO_V2 capability (no separate flag — addrv2 is
        // tied to v2 protocol). Identity is NOT a prereq here — addrv2
        // works fine without proven identity.
        if (both_v2) {
            ExchangeSendAddrV2(peer);
        }

        // Wait for verack
        auto verack = receive_peer_message(peer);
        if (!verack || verack->command != "verack") {
            return false;
        }

        // Send verack
        auto verack_response = P2PMessage::create_verack();
        if (!send_peer_message(peer, verack_response)) {
            return false;
        }

        // NAT traversal Phase C3 slice 4b: tell the inbound peer about
        // our existing relay registrations (same call as on the outbound
        // path). is_our_relay peers won't get hints — see the helper.
        SendRelayHintsIfApplicable(peer, our_services);
        // On-connect catch-up: tell this peer about every target currently
        // registered with us, so it can dial them even though it joined
        // after they registered (dedup means refreshes won't re-broadcast).
        SendRelayRegistryToNewPeer(peer);
    }

    // Re-evaluate after waits: activation may have changed during handshake.
    if (!check_release_handshake(peer)) return false;
    peer->release_handshake_complete.store(true, std::memory_order_release);

    P2PMessage sendcmpct_msg;
    sendcmpct_msg.command = "sendcmpct";
    sendcmpct_msg.payload = CreateSendCmpctPayload(true, 1);
    if (!send_peer_message(peer, sendcmpct_msg)) {
        return false;
    }

    {
        // set_network_active(false) closes only peers already marked connected.
        // Mark this one under the same lock, so a handshake that ends around
        // the switch is either closed by it or refused here.
        std::lock_guard<std::mutex> lock(peers_mutex_);
        if (!network_active_.load(std::memory_order_acquire)) return false;
        peer->is_connected = true;
    }
    std::cout << "Handshake completed with " << peer->to_string()
              << " (our_height=" << our_height << ", peer_height=" << peer->best_height << ")" << std::endl;

    if (peer->is_outbound) {
        mark_peer_address_attempt(peer->address, peer->port, true,
                                  peer->identity_proven ? NodeIdHex(peer->their_node_id) : "");
    }

    if (peer->is_feeler) {
        return true;
    }

    // Request peer's known addresses for network discovery
    // Only on outbound connections to avoid addr storms
    if (peer->is_outbound) {
        auto getaddr_msg = P2PMessage::create_getaddr();
        send_peer_message(peer, getaddr_msg);
        std::cout << "[P2P] Sent getaddr to " << peer->to_string() << std::endl;
        // Phase B (v8 peer discovery): record initial send so keepalive_loop
        // re-sends getaddr after the configured interval. Without this
        // timestamp, every keepalive tick would re-send and the network
        // would carry pointless addr-storm traffic.
        peer->last_getaddr_sent = std::chrono::steady_clock::now();
    }

    // Bitcoin-shaped self-advertisement: if this node knows a reachable public
    // address (manual externalip or successful UPnP), announce it after
    // handshake so servers and other peers can add it to addrman and relay it.
    const auto local_addresses = get_local_advertised_addresses();
    if (!local_addresses.empty() && send_addr_list_to_peer(peer, local_addresses)) {
        RecordBroadcast(&BroadcastStats::direct_messages);
        std::cout << "[P2P] Advertised " << local_addresses.size()
                  << " reachable address(es) to " << peer->to_string() << std::endl;
    }

    return true;
}

void P2PManager::disconnect_peer(const std::string& peer_address) {
    std::cout << "Disconnecting peer: " << peer_address << std::endl;
    std::shared_ptr<PeerInfo> address;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        const auto it = connected_peers_.find(peer_address);
        if (it != connected_peers_.end()) address = use_address(it->second);
    }
    cleanup_peer(peer_address);
    
    // Trigger disconnected handler
    if (peer_disconnected_handler_) {
        peer_disconnected_handler_(peer_address);
    }
}

bool P2PManager::ban_peer(const std::string& target, std::chrono::seconds duration) {
    const std::string normalized = TrimAscii(target);
    if (normalized.empty() || duration.count() <= 0) {
        return false;
    }

    const auto now = std::chrono::system_clock::now();
    const auto created = std::chrono::system_clock::to_time_t(now);
    const auto banned_until = std::chrono::system_clock::to_time_t(now + duration);

    {
        std::lock_guard<std::mutex> lock(bans_mutex_);
        banned_peers_[normalized] = BanEntry{
            normalized,
            static_cast<int64_t>(created),
            static_cast<int64_t>(banned_until),
        };
    }

    std::vector<std::string> peers_to_disconnect;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [peer_key, peer] : connected_peers_) {
            if (peer && peer->is_connected &&
                BanTargetMatches(normalized, peer->address, peer->port)) {
                peers_to_disconnect.push_back(peer_key);
            }
        }
    }

    for (const auto& peer_key : peers_to_disconnect) {
        disconnect_peer(peer_key);
    }

    std::cout << "[P2P] Banned peer target " << normalized
              << " for " << duration.count() << " seconds"
              << " (disconnected " << peers_to_disconnect.size() << " peer(s))" << std::endl;
    return true;
}

bool P2PManager::unban_peer(const std::string& target) {
    const std::string normalized = TrimAscii(target);
    if (normalized.empty()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(bans_mutex_);
    return banned_peers_.erase(normalized) > 0;
}

void P2PManager::clear_banned_peers() {
    std::lock_guard<std::mutex> lock(bans_mutex_);
    banned_peers_.clear();
}

std::vector<P2PManager::BanEntry> P2PManager::list_banned_peers() const {
    const auto now = static_cast<int64_t>(std::time(nullptr));
    std::vector<BanEntry> entries;

    std::lock_guard<std::mutex> lock(bans_mutex_);
    entries.reserve(banned_peers_.size());
    for (const auto& [target, entry] : banned_peers_) {
        if (entry.banned_until > now) {
            entries.push_back(entry);
        }
    }
    std::sort(entries.begin(), entries.end(), [](const BanEntry& a, const BanEntry& b) {
        return a.target < b.target;
    });
    return entries;
}

bool P2PManager::is_peer_banned(const std::string& address, uint16_t port) const {
    if (address.empty()) {
        return false;
    }

    const auto now = static_cast<int64_t>(std::time(nullptr));
    std::lock_guard<std::mutex> lock(bans_mutex_);
    for (const auto& [target, entry] : banned_peers_) {
        if (entry.banned_until <= now) {
            continue;
        }
        if (BanTargetMatches(target, address, port)) {
            return true;
        }
    }
    return false;
}

void P2PManager::set_network_active(bool active) {
    const bool previous = network_active_.exchange(active, std::memory_order_acq_rel);
    if (previous == active) {
        return;
    }

    if (!active) {
        std::vector<std::pair<std::string, std::shared_ptr<PeerInfo>>> peers_to_disconnect;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            peers_to_disconnect.reserve(connected_peers_.size());
            for (const auto& [peer_address, peer] : connected_peers_) {
                if (peer->is_connected) {
                    peers_to_disconnect.emplace_back(peer_address, peer);
                }
            }
        }
        for (const auto& [peer_address, peer] : peers_to_disconnect) {
            disconnect_peer(peer_address);
        }
        // Wait until these connections are over, so that the same peers can be
        // connected to as soon as the network is on again. One that is busy
        // with a long message is not waited for.
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (const auto& [peer_address, peer] : peers_to_disconnect) {
            while (peer->address_users.load(std::memory_order_acquire) > 0 &&
                   std::chrono::steady_clock::now() < give_up) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
    }

    keepalive_cv_.notify_all();
    connection_manager_cv_.notify_all();
}

std::pair<int, std::shared_ptr<const int>> P2PManager::peer_socket(const PeerInfo& peer) const {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    return {peer.socket_fd, peer.socket};
}

bool P2PManager::address_in_use_locked(const std::string& peer_address) const {
    const auto it = connected_peers_.find(peer_address);
    return it != connected_peers_.end() &&
           (it->second->lifetime_state.load(std::memory_order_acquire) != PeerLifetimeState::STOPPING ||
            it->second->address_users.load(std::memory_order_acquire) > 0);
}

std::shared_ptr<PeerInfo> P2PManager::use_address(const std::shared_ptr<PeerInfo>& peer) {
    peer->address_users.fetch_add(1, std::memory_order_acq_rel);
    return {peer.get(), [peer](PeerInfo*) {
        peer->address_users.fetch_sub(1, std::memory_order_acq_rel);
    }};
}

// Ring 3 Phase 4c: TS1-compliant cleanup_peer
// =============================================
// CRITICAL: This function is called FROM WITHIN peer_handler_loop,
// so it CANNOT join the thread (a thread can't join itself).
//
// TS1 Solution: cleanup_peer only marks peer as disconnected and closes socket.
// The actual erase-from-map happens in stop() AFTER all threads are joined.
void P2PManager::cleanup_peer(const std::string& peer_address) {
    {
        std::lock_guard<std::mutex> lock(hint_forwarder_mutex_);
        hint_ingest_windows_.erase(peer_address);
    }
    // RELAY_CONNECTs waiting on this relay can no longer be answered: fail
    // them now instead of after the timeout.
    std::vector<PendingConnect> orphaned;
    {
        std::lock_guard<std::mutex> lock(originator_mutex_);
        for (auto it = pending_connects_.begin(); it != pending_connects_.end();) {
            if (it->second.relay_peer_address == peer_address) {
                orphaned.push_back(std::move(it->second));
                it = pending_connects_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& pc : orphaned) {
        std::cout << "[P2P] relay-connect: to " << NodeIdHex(pc.target_node_id) << " via "
                  << peer_address << " failed: relay_disconnected" << std::endl;
        if (pc.callback) pc.callback(false, 0, "relay_disconnected");
    }
    {
        // A circuit with a departed endpoint can carry nothing: free its slot
        // now rather than holding it until it idles out.
        std::lock_guard<std::mutex> lock(circuits_mutex_);
        for (auto it = circuits_.begin(); it != circuits_.end();) {
            if (it->second.requester_addr == peer_address || it->second.target_addr == peer_address) {
                std::cout << "[P2P] relay: circuit " << std::hex << it->first << std::dec
                          << " closed, endpoint " << peer_address << " disconnected" << std::endl;
                it = circuits_.erase(it);
            } else {
                ++it;
            }
        }
    }
    int fd_to_clean = -1;
    std::shared_ptr<const int> socket;
    bool cleaned_feeler = false;
    std::shared_ptr<dinero::network::QuicSession> quic_to_close;
    std::optional<dinero::network::UdpAddr> quic_to_forget;
    const size_t grace_marked = relay_registry_.MarkGracePendingByPeerAddress(
        peer_address,
        std::chrono::steady_clock::now() + kRelayDirectoryGracePeriod);
    if (grace_marked > 0) {
        std::cout << "[P2P] relayreg: marked " << grace_marked
                  << " registration(s) from " << peer_address
                  << " grace-pending for "
                  << kRelayDirectoryGracePeriod.count() << "s" << std::endl;
    }
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        connecting_peers_.erase(peer_address);  // Clear connecting guard
        auto it = connected_peers_.find(peer_address);
        if (it != connected_peers_.end()) {
            cleaned_feeler = it->second->is_feeler;
            // #373: take the fd and invalidate the stored copy BEFORE closing.
            // The peer object stays in the map until stop() joins its thread,
            // so a stale socket_fd here means any later closer (a second
            // cleanup_peer, stop()'s loop) re-closes a number the kernel may
            // have already reused — on EU1 that killed rocksdb's sst fd
            // mid-flush and zombied the node (#371).
            fd_to_clean = it->second->socket_fd;
            it->second->socket_fd = -1;
            socket = std::move(it->second->socket);
            // End the connection now to unblock any pending I/O. The number is
            // given back when the last thread using it is done.
            if (socket) {
                ::shutdown(*socket, SHUT_RDWR);
            } else if (fd_to_clean >= 0) {
                close_socket(fd_to_clean);
            }

            // Mark peer as disconnected (but keep in map until threads are joined)
            it->second->is_connected = false;
            it->second->lifetime_state.store(PeerLifetimeState::STOPPING);
            if (it->second->via_relay || it->second->quic_direct) {
                it->second->relay_inbox_cv.notify_all();
            }
            if (it->second->quic_direct) {
                quic_to_close = it->second->relay_quic_session;
                quic_to_forget = it->second->quic_remote;
            }

            // TS1 Note: We do NOT erase here because the peer thread may still
            // be running. The erase will happen in stop() after join.
        }
    }
    if (cleaned_feeler) {
        feeler_in_progress_.store(false, std::memory_order_release);
    }
    // Clean up the socket's sender (outside peers_mutex_ to avoid nesting)
    if (fd_to_clean >= 0 && !socket) {
        erase_socket_sender(fd_to_clean);
    }
    socket.reset();
    // Endpoint calls happen outside peers_mutex_ (lock-order note in header).
    if (quic_to_close) quic_to_close->Close();
    if (quic_to_forget && quic_endpoint_) quic_endpoint_->Forget(*quic_to_forget);
}

std::vector<PeerInfo> P2PManager::get_connected_peers() const {
    const uint32_t local_height = height_provider_ ? height_provider_() : 0;

    std::lock_guard<std::mutex> lock(peers_mutex_);
    std::vector<PeerInfo> result;
    result.reserve(connected_peers_.size());

    for (const auto& pair : connected_peers_) {
        if (pair.second->is_connected) {
            // Snapshot = one memberwise copy of the shared state: a field
            // added to PeerSharedState is carried automatically, so the
            // snapshot can never silently drop one. Connection-local
            // machinery (atomics, mutexes, inbox, QUIC session) is not part
            // of the base and stays at defaults — lifetime_state in
            // particular remains ALLOCATED (internal detail, not exposed).
            PeerInfo info;
            static_cast<PeerSharedState&>(info) = *pair.second;
            seed_peer_sync_telemetry(&info, local_height);

            result.emplace_back(std::move(info));
        }
    }
    return result;
}

size_t P2PManager::get_peer_count() const {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    size_t connected = 0;
    for (const auto& pair : connected_peers_) {
        if (pair.second->is_connected) {
            ++connected;
        }
    }
    return connected;
}

void P2PManager::update_peer_height(const std::string& peer_address, uint32_t height) {
    uint32_t notify_height = 0;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(peer_address);
        if (it != connected_peers_.end()) {
            const uint32_t before = std::max({
                it->second->best_known_height,
                it->second->best_height,
                it->second->start_height,
                it->second->synced_headers,
                it->second->synced_blocks
            });

            // best_known_height tracks the remote peer's advertised best height.
            // Never let local sync bookkeeping push it backwards.
            if (height > it->second->best_known_height) {
                it->second->best_known_height = height;
                it->second->best_height = height;
            }

            const uint32_t after = std::max({
                it->second->best_known_height,
                it->second->best_height,
                it->second->start_height,
                it->second->synced_headers,
                it->second->synced_blocks
            });
            if (after > before) {
                notify_height = after;
            }
        }
    }
    if (notify_height > 0 && peer_height_updated_handler_) {
        peer_height_updated_handler_(peer_address, notify_height);
    }
}

void P2PManager::update_peer_synced_headers(const std::string& peer_address, uint32_t height) {
    uint32_t notify_height = 0;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(peer_address);
        if (it != connected_peers_.end()) {
            const uint32_t before = std::max({
                it->second->best_known_height,
                it->second->best_height,
                it->second->start_height,
                it->second->synced_headers,
                it->second->synced_blocks
            });

            if (height > it->second->best_known_height) {
                it->second->best_known_height = height;
                it->second->best_height = height;
            }
            it->second->synced_headers = std::max(it->second->synced_headers, height);

            const uint32_t after = std::max({
                it->second->best_known_height,
                it->second->best_height,
                it->second->start_height,
                it->second->synced_headers,
                it->second->synced_blocks
            });
            if (after > before) {
                notify_height = after;
            }
        }
    }
    if (notify_height > 0 && peer_height_updated_handler_) {
        peer_height_updated_handler_(peer_address, notify_height);
    }
}

void P2PManager::update_peer_synced_blocks(const std::string& peer_address, uint32_t height) {
    uint32_t notify_height = 0;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(peer_address);
        if (it != connected_peers_.end()) {
            const uint32_t before = std::max({
                it->second->best_known_height,
                it->second->best_height,
                it->second->start_height,
                it->second->synced_headers,
                it->second->synced_blocks
            });

            if (height > it->second->best_known_height) {
                it->second->best_known_height = height;
                it->second->best_height = height;
            }
            it->second->synced_blocks = std::max(it->second->synced_blocks, height);
            it->second->synced_headers = std::max(it->second->synced_headers, height);

            const uint32_t after = std::max({
                it->second->best_known_height,
                it->second->best_height,
                it->second->start_height,
                it->second->synced_headers,
                it->second->synced_blocks
            });
            if (after > before) {
                notify_height = after;
            }
        }
    }
    if (notify_height > 0 && peer_height_updated_handler_) {
        peer_height_updated_handler_(peer_address, notify_height);
    }
}

PeerInfo* P2PManager::get_peer_info(const std::string& peer_address) {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    auto it = connected_peers_.find(peer_address);
    if (it != connected_peers_.end()) {
        return it->second.get();
    }
    return nullptr;
}

bool P2PManager::peer_has_service_flags(const std::string& peer_address, uint64_t required_flags) const {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    auto it = connected_peers_.find(peer_address);
    if (it == connected_peers_.end()) {
        return false;
    }
    return (it->second->service_flags & required_flags) == required_flags;
}

bool P2PManager::peer_prefers_compact_blocks(const std::string& peer_address) const {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    auto it = connected_peers_.find(peer_address);
    if (it == connected_peers_.end()) {
        return false;
    }
    return it->second->compact_blocks_enabled &&
           it->second->compact_blocks_announce &&
           it->second->compact_blocks_version >= 1;
}

std::shared_ptr<P2PManager::SocketSender> P2PManager::get_socket_sender(int socket_fd) {
    std::lock_guard<std::mutex> guard(socket_senders_guard_);
    auto& sender = socket_senders_[socket_fd];
    if (!sender) sender = std::make_shared<SocketSender>();
    return sender;
}

void P2PManager::erase_socket_sender(int socket_fd) {
    std::lock_guard<std::mutex> guard(socket_senders_guard_);
    socket_senders_.erase(socket_fd);
}

P2PManager::SendStep P2PManager::send_some(int socket_fd, SocketSender& sender, size_t& bytes) {
    // A peer's socket is non-blocking. A flag for this one call would not do:
    // macOS ignores MSG_DONTWAIT when sending, and Windows has nothing like it.
    while (sender.sent < sender.message->size()) {
        const auto sent = ::send(socket_fd,
                                 reinterpret_cast<const char*>(sender.message->data() + sender.sent),
                                 sender.message->size() - sender.sent,
                                 MSG_NOSIGNAL);
        if (sent > 0) {
            sender.sent += static_cast<size_t>(sent);
            bytes += static_cast<size_t>(sent);
            sender.blocked_since.reset();
        } else if (sent < 0 && SocketWouldBlock()) {
            if (!sender.blocked_since) sender.blocked_since = std::chrono::steady_clock::now();
            return SendStep::Blocked;
        } else {
            return SendStep::Failed;
        }
    }
    sender.message.reset();
    sender.sent = 0;
    return SendStep::Sent;
}

bool P2PManager::send_all_of_it(int socket_fd, SocketSender& sender, size_t& bytes) {
    auto waiting_since = std::chrono::steady_clock::now();
    for (;;) {
        const size_t before = bytes;
        const auto step = send_some(socket_fd, sender, bytes);
        if (step != SendStep::Blocked) return step == SendStep::Sent;
        const auto now = std::chrono::steady_clock::now();
        if (bytes != before) waiting_since = now;
        if (now - waiting_since >= send_timeout_) return false;

        // Until there is room. Not for long at a time: select() may sleep
        // through a shutdown by another thread on some systems.
        fd_set write_fds;
        FD_ZERO(&write_fds);
        FD_SET(socket_fd, &write_fds);
        struct timeval timeout;
        timeout.tv_sec = 0;
        timeout.tv_usec = 100000;
        select(socket_fd + 1, nullptr, &write_fds, nullptr, &timeout);
    }
}

bool P2PManager::send_message(int socket_fd, const P2PMessage& message) {
    const auto sender = get_socket_sender(socket_fd);
    std::lock_guard<std::mutex> send_lock(sender->mutex);
    size_t bytes = 0;
    // First what another thread has begun.
    bool ok = !sender->message || send_all_of_it(socket_fd, *sender, bytes);
    if (ok) {
        sender->message = std::make_shared<const std::vector<uint8_t>>(message.serialize());
        // If this is given up, the next send to the peer finishes it.
        ok = send_all_of_it(socket_fd, *sender, bytes);
    }

    // Update bytes_sent for this peer
    std::lock_guard<std::mutex> lock(peers_mutex_);
    for (auto& pair : connected_peers_) {
        if (pair.second->socket_fd == socket_fd) {
            pair.second->bytes_sent += bytes;
            break;
        }
    }

    return ok;
}

std::unique_ptr<P2PMessage> P2PManager::receive_message(int socket_fd, const PeerInfo& peer) {
    // Ring 3 Phase 4e: TS3 Fix - Use select() with timeout to make recv() interruptible
    // This fixes TS3.1, TS3.3, and TS3.4 violations in peer_handler_loop

    // select() may sleep through a shutdown by another thread on some systems,
    // so look for that at every timeout.
    const auto ended = [&] {
        return shutdown_requested_.load() ||
               peer.lifetime_state.load(std::memory_order_acquire) == PeerLifetimeState::STOPPING;
    };

    // Read header first (24 bytes)
    std::vector<uint8_t> header(24);
    size_t total_received = 0;
    size_t total_bytes_received = 0;  // Track total for peer stats

    while (total_received < 24) {
        // TS3 FIX: Check for data availability with timeout before blocking recv
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(socket_fd, &read_fds);

        struct timeval timeout;
        timeout.tv_sec = 1;   // 1 second timeout (TS3.3 compliance)
        timeout.tv_usec = 0;

        int activity = select(socket_fd + 1, &read_fds, nullptr, nullptr, &timeout);

        if (activity < 0) {
            // Select error
            return nullptr;
        }

        if (activity == 0) {
            // Timeout - check shutdown signal (TS3.1 compliance)
            if (ended()) {
                return nullptr;
            }
            continue;  // Retry select
        }

        // Data available, safe to recv without indefinite blocking
        int received = recv(socket_fd,
                           reinterpret_cast<char*>(header.data() + total_received),
                           24 - total_received, 0);

        if (received < 0 && SocketWouldBlock()) continue;
        if (received <= 0) {
            return nullptr;
        }

        total_received += received;
    }

    // Extract payload length
    uint32_t payload_len = 0;
    for (int i = 0; i < 4; i++) {
        payload_len |= (static_cast<uint32_t>(header[16 + i]) << (i * 8));
    }

    // Sanity check. The previous cap here was a hardcoded 1 MB, which is
    // correct for a pre-SegWit chain but *too small* for Dinero: a full
    // witness block can reach MAX_BLOCK_WEIGHT = 4 MB (see
    // include/consensus/limits.h), and with ring-covenant ZK proofs
    // (~6.9 KB measured per input, consensus cap 25 per block) plus CT
    // rangeproofs, real blocks on this chain would be silently dropped.
    //
    // 4 MB is the right value, derived from three aligned sources:
    //   1. consensus MAX_BLOCK_WEIGHT = 4 MB (include/consensus/limits.h),
    //      the hard ceiling for any legitimate serialized block.
    //   2. include/daemon/p2p_message.h: MAX_MESSAGE_SIZE = 4 MB, the
    //      canonical constant used by peer_connection.cpp in this same stack.
    //   3. primitives/block.cpp:312 enforces the same cap at deserialize.
    //
    // ZK headroom check: 25 ring-covenant inputs × ~6.9 KB proof ≈ 172 KB
    // measured; 25 × 50 KB (pessimistic fee-reserve budget) = 1.25 MB. Even
    // the pessimistic case leaves 2.75 MB for CT rangeproofs + base tx data,
    // so 4 MB has ~20× headroom on today's measured proof sizes and ~3× on
    // the pessimistic budget.
    //
    // If MAX_RING_COVENANT_INPUTS_PER_BLOCK is ever raised, or if per-input
    // proof size grows beyond ~120 KB, revisit this cap *together* with
    // MAX_BLOCK_WEIGHT — they need to stay consistent.
    //
    // Not using dinero::MAX_MESSAGE_SIZE from daemon/p2p_message.h directly
    // because including that header here broke the transitive
    // <netdb.h>/<fcntl.h> include chain. The value below must stay in sync
    // with include/daemon/p2p_message.h.
    static constexpr size_t kMaxP2PMessageSize = 4ULL * 1024 * 1024;  // 4 MB
    if (payload_len > kMaxP2PMessageSize) {
        return nullptr;
    }

    // Read payload
    std::vector<uint8_t> full_message = header;
    if (payload_len > 0) {
        std::vector<uint8_t> payload(payload_len);
        total_received = 0;
        auto payload_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);

        while (total_received < payload_len) {
            // TS3 FIX: Check for data availability with timeout (same pattern as header)
            fd_set read_fds;
            FD_ZERO(&read_fds);
            FD_SET(socket_fd, &read_fds);

            struct timeval timeout;
            timeout.tv_sec = 1;
            timeout.tv_usec = 0;

            int activity = select(socket_fd + 1, &read_fds, nullptr, nullptr, &timeout);

            if (activity < 0) {
                return nullptr;
            }

            if (activity == 0) {
                // Timeout - check shutdown signal
                if (ended()) {
                    return nullptr;
                }
                if (std::chrono::steady_clock::now() >= payload_deadline) {
                    std::cerr << "[P2P] Payload receive timeout (" << payload_len
                              << " bytes, received " << total_received
                              << ") on socket " << socket_fd << std::endl;
                    return nullptr;
                }
                continue;  // Retry select
            }

            int received = recv(socket_fd,
                               reinterpret_cast<char*>(payload.data() + total_received),
                               payload_len - total_received, 0);

            if (received < 0 && SocketWouldBlock()) continue;
            if (received <= 0) {
                return nullptr;
            }

            total_received += received;
            // Any progress extends the deadline.
            payload_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        }

        full_message.insert(full_message.end(), payload.begin(), payload.end());
    }

    // Update bytes_recv for this peer
    total_bytes_received = full_message.size();
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (auto& pair : connected_peers_) {
            if (pair.second->socket_fd == socket_fd) {
                pair.second->bytes_recv += total_bytes_received;
                break;
            }
        }
    }  // Release peers_mutex_ BEFORE deserialize to avoid blocking all peer threads

    auto msg = P2PMessage::deserialize(full_message);
    if (!msg) {
        std::cout << "[receive_message DEBUG] deserialize returned nullptr for "
                  << full_message.size() << " bytes" << std::endl;
        // Print first 24 bytes (header) for debugging
        std::cout << "[receive_message DEBUG] Header bytes: ";
        for (size_t i = 0; i < std::min<size_t>(24, full_message.size()); i++) {
            printf("%02x ", full_message[i]);
        }
        std::cout << std::endl;
    }
    return msg;
}

void P2PManager::process_message(const std::string& peer_address, const P2PMessage& message) {
    if (!enforce_release_compatibility(peer_address)) return;
    // Handle built-in messages
    if (message.command == "ping") {
        handle_ping(peer_address, message);
    } else if (message.command == "pong") {
        handle_pong(peer_address, message);
    } else if (message.command == "sendcmpct") {
        handle_sendcmpct(peer_address, message);
    } else if (message.command == "getaddr") {
        handle_getaddr(peer_address, message);
    } else if (message.command == "addr") {
        handle_addr(peer_address, message);
    } else if (message.command == "sendaddrv2") {
        // BIP155 allows late `sendaddrv2` too; pick up the flag whenever it
        // arrives. (Handshake path also sets it; this just keeps state in
        // sync when the message comes outside the negotiation window.)
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(peer_address);
        if (it != connected_peers_.end() && it->second) {
            it->second->peer_wants_addrv2 = true;
        }
    } else if (message.command == "addrv2") {
        handle_addrv2(peer_address, message);
    } else if (message.command == "relayreg") {
        // NAT Phase C3 slice 2: validate sig + insert into registry.
        handle_relay_register(peer_address, message);
    } else if (message.command == "relaycon") {
        // NAT Phase C3 slice 3: allocate circuit, ack.
        handle_relay_connect(peer_address, message);
    } else if (message.command == "relaydat") {
        // NAT Phase C3 slice 3: shovel bytes between circuit endpoints.
        handle_relay_data(peer_address, message);
    } else if (message.command == "relaypng") {
        // NAT Phase C3 slice 3: keepalive — refresh circuit last_data_at.
        handle_relay_ping(peer_address, message);
    } else if (message.command == "relayrok") {
        handle_relay_register_ok(peer_address, message);
    } else if (message.command == "svcann") {
        ReceiveService(peer_address, message);
    } else if (message.command == "relayhn2") {
        handle_relay_hint_v2(peer_address, message);
    } else if (message.command == "punchoff") {
        handle_punch_offer(peer_address, message);
    } else if (message.command == "punchans") {
        handle_punch_answer(peer_address, message);
    } else if (message.command == "punchgo") {
        handle_punch_go(peer_address, message);
    } else if (message.command == "relayhnt") {
        // NAT Phase C3 slice 4b: ingest into relay_hints_by_target_.
        handle_relay_hints(peer_address, message);
    } else if (message.command == "relayack") {
        // NAT Phase D-1: match against pending RELAY_CONNECT requests.
        handle_relay_connect_ack(peer_address, message);
    } else if (message.command == dinero::MessageCommands::REACH_CHECK) {
        handle_reach_check(peer_address, message);
    } else if (message.command == dinero::MessageCommands::REACH_RESULT) {
        handle_reach_result(peer_address, message);
    } else {
        // Forward to application handler
        if (message_handler_) {
            message_handler_(peer_address, message);
        }
    }
}

void P2PManager::handle_ping(const std::string& peer_address, const P2PMessage& message) {
    // Extract nonce and send pong
    if (message.payload.size() >= 8) {
        uint64_t nonce = 0;
        for (int i = 0; i < 8; i++) {
            nonce |= (static_cast<uint64_t>(message.payload[i]) << (i * 8));
        }

        auto pong = P2PMessage::create_pong(nonce);
        send_to_peer(peer_address, pong);
    }

    // Extended ping: bytes 8..11 carry the sender's self-reported VALIDATED
    // chain height (LE). Legacy 8-byte pings never set it, so the peer's
    // validated height stays "unreported" rather than guessed from the
    // announce tip.
    if (message.payload.size() >= 12) {
        const uint32_t reported_validated =
            static_cast<uint32_t>(message.payload[8]) |
            (static_cast<uint32_t>(message.payload[9]) << 8) |
            (static_cast<uint32_t>(message.payload[10]) << 16) |
            (static_cast<uint32_t>(message.payload[11]) << 24);

        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(peer_address);
        if (it != connected_peers_.end()) {
            it->second->validated_height = reported_validated;
            it->second->validated_height_reported = true;
        }
    }
}

void P2PManager::handle_pong(const std::string& peer_address, const P2PMessage& message) {
    (void)peer_address;
    (void)message;
    // Keepalive acknowledgement handled implicitly by connection liveness.
}

void P2PManager::handle_sendcmpct(const std::string& peer_address, const P2PMessage& message) {
    if (message.payload.size() < 9) {
        std::cerr << "[P2P] Invalid sendcmpct from " << peer_address
                  << " (payload=" << message.payload.size() << " bytes)" << std::endl;
        return;
    }

    const bool announce = message.payload[0] != 0;
    const uint64_t version = ReadLE64(message.payload, 1);

    std::lock_guard<std::mutex> lock(peers_mutex_);
    auto it = connected_peers_.find(peer_address);
    if (it == connected_peers_.end()) {
        return;
    }

    it->second->compact_blocks_enabled = true;
    it->second->compact_blocks_announce = announce;
    it->second->compact_blocks_version = version;

    std::cout << "[P2P] Received sendcmpct from " << peer_address
              << " (announce=" << (announce ? "1" : "0")
              << ", version=" << version << ")" << std::endl;
}

void P2PManager::handle_getaddr(const std::string& peer_address, const P2PMessage& message) {
    (void)message;

    // Reply from the address book, not merely the current socket list. This is
    // what lets a reachable community node propagate beyond the bootstrap
    // servers: one node learns it, addrman stores it, getaddr shares it.
    const auto relayable = collect_advertisable_addresses(1000);
    if (!relayable.empty()) {
        std::shared_ptr<PeerInfo> peer;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            auto it = connected_peers_.find(peer_address);
            if (it != connected_peers_.end()) peer = it->second;
        }
        send_addr_list_to_peer(peer.get(), relayable);
    }
}

void P2PManager::handle_addr(const std::string& peer_address, const P2PMessage& message) {
    const auto& payload = message.payload;
    if (payload.empty()) return;

    uint8_t count = payload[0];
    size_t offset = 1;
    int added = 0;

    // Phase B (v8 peer discovery): collect the validated addresses so we
    // can relay them to other peers after the loop. Without relay, addrs
    // learned by one node stay local — community-hosted nodes can't
    // propagate through the network even when they're reachable.
    std::vector<std::pair<std::string, uint16_t>> new_for_relay;

    for (uint8_t i = 0; i < count && offset < payload.size(); i++) {
        // Read address string length
        if (offset >= payload.size()) break;
        uint8_t addr_len = payload[offset++];
        if (offset + addr_len + 2 > payload.size()) break;

        // Read address string
        std::string addr(payload.begin() + offset, payload.begin() + offset + addr_len);
        offset += addr_len;

        // Read port (2 bytes, little-endian)
        uint16_t port = payload[offset] | (payload[offset + 1] << 8);
        offset += 2;

        // Validate: skip empty, localhost, self, or ephemeral ports
        if (addr.empty() || port == 0) continue;
        if (addr == "127.0.0.1" || addr == "0.0.0.0" || addr == "::1") continue;
        if (!external_ip_.empty() && addr == external_ip_ && port == listen_port_) continue;
        // Reject addresses with non-standard ports — these are almost certainly
        // ephemeral source ports from inbound connections, not real listening ports.
        if (!IsPeerServicePort(port, listen_port_)) continue;

        // Add as a connect candidate and feed addrman. Inbound socket source
        // ports are still rejected above; only explicit listening addresses
        // survive into the address book.
        if (remember_peer_address(addr, port, peer_address)) {
            added++;
            new_for_relay.emplace_back(addr, port);
        }
    }

    if (added > 0) {
        std::cout << "[P2P] Received " << added << " new peer address(es) from "
                  << peer_address << std::endl;
        // Persist discovered peers so they survive restart
        if (!peers_file_path_.empty()) {
            save_peers_with_seeds(peers_file_path_, /*save_history=*/false);
        }

        // Phase B (v8 peer discovery): relay to 2 random outbound peers
        // (excluding the sender). Forwarding is what makes the network
        // grow — without it, a new peer's address only reaches its
        // immediate neighbor. Bitcoin Core relays to 2 randomly-selected
        // peers per inbound addr message; same shape here.
        relay_addresses_to_peers(peer_address, new_for_relay);
    }
}

void P2PManager::relay_addresses_to_peers(
    const std::string& source_peer,
    const std::vector<std::pair<std::string, uint16_t>>& addresses) {
    if (addresses.empty()) return;

    // Collect candidate outbound peers (excluding the sender).
    std::vector<std::shared_ptr<PeerInfo>> candidates;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& pair : connected_peers_) {
            const auto& peer = pair.second;
            if (!peer->is_connected) continue;
            if (!peer->is_outbound) continue;          // only outbound (known listening port)
            if (pair.first == source_peer) continue;   // don't echo back to sender
            candidates.push_back(peer);
        }
    }
    if (candidates.empty()) return;

    // Shuffle and pick the first 2 (Bitcoin Core's relay fanout). Using
    // mt19937 seeded from steady_clock — sufficient for fanout selection;
    // not security-critical (the addresses themselves are public).
    std::mt19937 rng{static_cast<uint32_t>(
        std::chrono::steady_clock::now().time_since_epoch().count())};
    std::shuffle(candidates.begin(), candidates.end(), rng);
    const size_t fanout = std::min<size_t>(2, candidates.size());

    for (size_t i = 0; i < fanout; ++i) {
        send_addr_list_to_peer(candidates[i].get(), addresses);
    }
    std::cout << "[P2P] Relayed " << addresses.size()
              << " address(es) to " << fanout << " peer(s)" << std::endl;
}

bool P2PManager::record_verified_proof(const std::string& address, uint64_t session,
                                       uint32_t height) {
    if (!address_manager_ || !session || !height) return false;
    std::string ip, identity;
    uint16_t port;
    {
        std::lock_guard lock(peers_mutex_);
        const auto it = connected_peers_.find(address);
        if (it == connected_peers_.end()) return false;
        const auto& peer = *it->second;
        // Proof validation may have been queued. A replacement connection at
        // the same endpoint must not get credit for the previous session.
        if (!peer.is_connected || !peer.release_handshake_complete.load(std::memory_order_acquire) ||
            !peer.is_outbound || peer.is_feeler || peer.is_home_peer() ||
            !peer.identity_proven || peer.our_nonce != session) return false;
        ip = peer.address;
        port = peer.port;
        identity = NodeIdHex(peer.their_node_id);
    }
    return address_manager_->recordVerifiedProof(NetworkAddressForPeer(ip, port), identity, height);
}

double P2PManager::proof_preference(const std::string& address) const {
    if (!address_manager_) return 1.0;
    std::string ip;
    uint16_t port;
    {
        std::lock_guard lock(peers_mutex_);
        const auto it = connected_peers_.find(address);
        if (it == connected_peers_.end()) return 1.0;
        const auto& peer = *it->second;
        if (!peer.is_connected || !peer.release_handshake_complete.load(std::memory_order_acquire) ||
            !peer.is_outbound || !peer.identity_proven || peer.is_home_peer() || peer.is_feeler) {
            return 1.0;
        }
        ip = peer.address;
        port = peer.port;
    }
    return address_manager_->proofPreference(NetworkAddressForPeer(ip, port));
}

std::optional<uint64_t> P2PManager::peer_session_nonce(const std::string& peer_address) const {
    std::lock_guard lock(peers_mutex_);const auto it=connected_peers_.find(peer_address);
    // The acquire pairs with handshake publication; our_nonce is immutable
    // afterwards. Do not read partially initialized handshake fields.
    if(it==connected_peers_.end()||!it->second->release_handshake_complete.load(std::memory_order_acquire)||
        !it->second->our_nonce)return {};
    return it->second->our_nonce;
}
std::vector<P2PManager::PeerSession> P2PManager::connected_peer_sessions() const {
    std::lock_guard lock(peers_mutex_);std::vector<PeerSession> result;
    for(const auto& [address,peer]:connected_peers_)
        if(peer->is_connected&&peer->release_handshake_complete.load(std::memory_order_acquire)&&peer->our_nonce)
            result.push_back({address,peer->our_nonce,peer->service_flags});
    return result;
}
bool P2PManager::send_to_peer(const std::string& peer_address, const P2PMessage& message,uint64_t expected_session) {
    if (!enforce_release_compatibility(peer_address)) return false;
    if (!network_active_.load(std::memory_order_acquire)) {
        return false;
    }

    // Get socket FD while holding lock, then release before sending
    int socket_fd = -1;
    std::shared_ptr<const int> socket;
    std::shared_ptr<PeerInfo> peer_info;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(peer_address);
        if (it != connected_peers_.end() && it->second->is_connected &&
            (!expected_session||(it->second->release_handshake_complete.load(std::memory_order_acquire)&&
                                  it->second->our_nonce==expected_session))) {
            peer_info = use_address(it->second);
            socket_fd = it->second->socket_fd;
            socket = it->second->socket;
        }
    }

    if (peer_info && (peer_info->via_relay || peer_info->quic_direct)) {
        const bool sent = peer_info->quic_direct
            ? send_quic_stream_message(*peer_info, message)
            : send_relay_data_to_virtual_peer(*peer_info, message);
        // Zombie-circuit eviction (parity with the socket path below): a relay
        // virtual peer whose transport can never deliver — QUIC session never
        // handshake-ready, transport policy refusal, relay connection gone —
        // stays is_connected, advertises heights, passes every block-download
        // eligibility filter, and fails every send. Without eviction the
        // scheduler loops on it forever ("Sent getdata ... to 0/N eligible
        // peers", phantom in-flight re-request cycle) and the node wedges
        // while looking healthy. Evict after the same consecutive-failure
        // streak the socket path uses; cleanup_peer clears is_connected so
        // the slot frees and the connection maintenance loop can dial a
        // working path (direct outbound usually succeeds even behind NAT).
        if (dinero::RecordSendOutcomeShouldDisconnect(
                peer_info->consecutive_send_failures, sent)) {
            std::cout << "[P2P] Evicting relay virtual peer " << peer_address
                      << " after " << dinero::kMaxConsecutiveSendFailures
                      << " consecutive relay send failures (transport undeliverable)"
                      << std::endl;
            disconnect_peer(peer_address);
        }
        return sent;
    }

    // Send outside peers_mutex_ to avoid blocking other threads.
    // send_message() acquires per-socket mutex internally to prevent
    // interleaved writes without blocking sends to OTHER peers.
    if (socket_fd >= 0) {
        const bool sent = send_message(socket_fd, message);
        // issue #241/#214: a peer whose socket stops draining makes every
        // send burn the send timeout, and senders convoy on this
        // socket's send mutex (two such nodes can gridlock each other
        // mutually). Evict after a streak of failed sends: cleanup_peer
        // closes the fd, queued senders fail fast, and the connection slot
        // is recycled. A successful send resets the streak.
        if (peer_info && dinero::RecordSendOutcomeShouldDisconnect(
                             peer_info->consecutive_send_failures, sent)) {
            std::cout << "[P2P] Evicting stalled peer " << peer_address
                      << " after " << dinero::kMaxConsecutiveSendFailures
                      << " consecutive send failures (socket not draining)"
                      << std::endl;
            disconnect_peer(peer_address);
        }
        return sent;
    }
    return false;
}

bool P2PManager::send_would_wait(const std::string& peer_address) {
    int socket_fd = -1;
    std::shared_ptr<const int> socket;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        const auto it = connected_peers_.find(peer_address);
        if (it == connected_peers_.end() || !it->second->is_connected) return false;
        socket_fd = it->second->socket_fd;
        socket = it->second->socket;
    }
    if (socket_fd < 0) return false;
    const auto sender = get_socket_sender(socket_fd);
    const std::unique_lock<std::mutex> send_lock(sender->mutex, std::try_to_lock);
    return !send_lock || sender->message;
}

int P2PManager::send_to_each(std::vector<std::string> peers, const P2PMessage& message) {
    std::stable_partition(peers.begin(), peers.end(),
                          [this](const std::string& peer) { return !send_would_wait(peer); });
    return static_cast<int>(std::count_if(peers.begin(), peers.end(), [&](const std::string& peer) {
        return send_to_peer(peer, message);
    }));
}

bool P2PManager::send_relay_payload_to_virtual_peer(PeerInfo& peer,
                                                    const std::vector<uint8_t>& payload) {
    if (!peer.via_relay) {
        return false;
    }
    const auto via = *peer.via_relay;

    int relay_fd = -1;
    std::shared_ptr<const int> relay_socket;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(via.relay_peer_address);
        if (it != connected_peers_.end() && it->second && it->second->is_connected) {
            relay_fd = it->second->socket_fd;
            relay_socket = it->second->socket;
        }
    }
    if (relay_fd < 0) {
        return false;
    }

    const auto direction =
        via.outbound_direction == static_cast<uint8_t>(P2PMessage::RelayDirection::TargetToClient)
            ? P2PMessage::RelayDirection::TargetToClient
            : P2PMessage::RelayDirection::ClientToTarget;
    auto relay_msg = P2PMessage::create_relay_data(via.circuit_id, direction, payload);
    const bool ok = send_message(relay_fd, relay_msg);
    if (ok) {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(peer.to_string());
        if (it != connected_peers_.end() && it->second) {
            it->second->bytes_sent += payload.size();
        }
        // Phase 2b: count inner payload bytes actually sent over a relay-virtual circuit.
        RecordRelayBytes(static_cast<uint64_t>(payload.size()));
    }
    return ok;
}

bool P2PManager::send_quic_stream_message(PeerInfo& peer, const P2PMessage& message) {
    const bool have_session = static_cast<bool>(peer.relay_quic_session);
    const bool is_active = have_session && peer.relay_quic_session->active();
    const bool is_ready = is_active && peer.relay_quic_session->handshake_ready();
    if (!have_session || !is_active || !is_ready) {
        std::string last_err;
        if (have_session) {
            last_err = peer.relay_quic_session->last_error();
        }
        std::cout << "[P2P] quic-transport: QUIC peer is not handshake-ready for "
                  << peer.to_string()
                  << " (session=" << have_session
                  << " active=" << is_active
                  << " ready=" << is_ready
                  << " err=\"" << last_err << "\")" << std::endl;
        return false;
    }
    const auto inner_data = message.serialize();
    const auto framed = FrameRelayQuicStreamPayload(inner_data);
    peer.relay_quic_session->EnqueueOutgoingStream(framed, false);
    return true;
}

namespace {
std::string QuicRemoteHost(const dinero::network::UdpAddr& remote) {
    char host[INET6_ADDRSTRLEN] = {0};
    inet_ntop(remote.family == dinero::network::UdpAddr::Family::V4 ? AF_INET : AF_INET6,
              remote.ip.data(), host, sizeof(host));
    return host;
}
}  // namespace

size_t P2PManager::active_peer_count_locked() const {
    size_t active = 0;
    for (const auto& [_, peer] : connected_peers_) {
        if (!peer) continue;
        const auto state = peer->lifetime_state.load(std::memory_order_acquire);
        if (state != PeerLifetimeState::STOPPING && state != PeerLifetimeState::JOINED) ++active;
    }
    return active;
}

size_t P2PManager::reserved_peer_slots_locked() const {
    size_t slots = active_peer_count_locked();
    for (const auto& key : connecting_peers_) {
        const auto it = connected_peers_.find(key);
        if (it == connected_peers_.end() || !it->second ||
            it->second->lifetime_state.load(std::memory_order_acquire) == PeerLifetimeState::STOPPING ||
            it->second->lifetime_state.load(std::memory_order_acquire) == PeerLifetimeState::JOINED) {
            ++slots;
        }
    }
    return slots;
}

bool P2PManager::inbound_total_slot_available_locked(std::string* why) const {
    const size_t occupied = reserved_peer_slots_locked();
    if (occupied >= max_total_connections_) {
        if (why) *why = "Total connection limit reached (" +
                        std::to_string(max_total_connections_) + ")";
        return false;
    }

    // Keep small peer budgets (including maxconnections=1 and the mobile
    // four-peer profile) fully usable in either direction. Beyond the eight
    // durable-outbound target, reserve the excess capacity for outbound sync,
    // up to that target. Established durable outbound peers fill the reserve;
    // feelers and relayed/punched home peers do not.
    const size_t outbound_reserve = std::min(
        MAX_OUTBOUND_CONNECTIONS,
        max_total_connections_ > MAX_OUTBOUND_CONNECTIONS
            ? max_total_connections_ - MAX_OUTBOUND_CONNECTIONS : size_t{0});
    size_t durable_outbound = 0;
    for (const auto& [_, peer] : connected_peers_) {
        if (!peer || !peer->is_outbound || peer->is_feeler || peer->is_home_peer()) continue;
        const auto state = peer->lifetime_state.load(std::memory_order_acquire);
        if (state != PeerLifetimeState::STOPPING && state != PeerLifetimeState::JOINED) {
            ++durable_outbound;
        }
    }
    const size_t unfilled_reserve = outbound_reserve > durable_outbound
        ? outbound_reserve - durable_outbound : 0;
    if (unfilled_reserve >= max_total_connections_ - occupied) {
        if (why) *why = "Connection slots reserved for durable outbound peers (" +
                        std::to_string(unfilled_reserve) + ")";
        return false;
    }
    return true;
}

bool P2PManager::inbound_slot_available_locked(const std::string& ip, std::string* why) const {
    if (!inbound_total_slot_available_locked(why)) return false;
    size_t inbound_count = 0;
    size_t same_ip_count = 0;  // same IPv4 address or same IPv6 /64
    const std::string host_key = AddressLimitKey(ip);
    for (const auto& [key, peer] : connected_peers_) {
        // Count inbound peers still handshaking too (not only is_connected),
        // or a burst of unfinished handshakes walks straight past the caps.
        const bool live = peer->is_connected ||
            peer->lifetime_state.load(std::memory_order_acquire) == PeerLifetimeState::RUNNING;
        if (!peer->is_outbound && live) {
            ++inbound_count;
            if (AddressLimitKey(peer->address) == host_key) ++same_ip_count;
        }
    }
    if (inbound_count >= max_inbound_) {
        if (why) *why = "Inbound connection limit reached (" + std::to_string(max_inbound_) + ")";
        return false;
    }
    if (same_ip_count >= max_inbound_per_ip_) {
        if (why) *why = "Per-IP inbound limit reached (" + std::to_string(max_inbound_per_ip_) + ")";
        return false;
    }
    return true;
}

bool P2PManager::start_quic_endpoint(uint16_t port) {
    if (quic_endpoint_ && quic_endpoint_->Listening()) return true;
    if (!relay_tls_ready_) {
        std::string err, cert, key;
        if (!dinero::network::GenerateRelayTlsKeypair(&cert, &key, &err)) return false;
        relay_tls_options_.alpn = "dinero-relay/1";
        relay_tls_options_.server_name = "localhost";
        relay_tls_options_.certificate_pem = std::move(cert);
        relay_tls_options_.private_key_pem = std::move(key);
        relay_tls_options_.verify_peer = false;
        relay_tls_ready_ = true;
    }
    quic_p2p_options_ = relay_tls_options_;
    quic_p2p_options_.alpn = "dinero-p2p/1";
    auto endpoint = std::make_unique<dinero::network::QuicEndpoint>();
    const bool ok = endpoint->Start(
        port, quic_p2p_options_,
        // Runs on the endpoint's socket thread under its mutex: no endpoint
        // calls from here, and is_peer_banned before taking peers_mutex_.
        [this](const dinero::network::UdpAddr& remote) {
            if (!listen_enabled_ || shutdown_requested_.load(std::memory_order_acquire) ||
                !network_active_.load(std::memory_order_acquire)) {
                return false;
            }
            const std::string host = QuicRemoteHost(remote);
            if (is_peer_banned(host, remote.port)) return false;
            const std::string key = dinero::network::FormatEndpoint(host, remote.port);
            std::lock_guard<std::mutex> lock(peers_mutex_);
            auto it = connected_peers_.find(key);
            if (it != connected_peers_.end() && it->second->is_connected) return false;
            if (connecting_peers_.count(key)) return false;
            std::string why;
            if (!inbound_slot_available_locked(host, &why)) {
                std::cout << "[P2P] quic: " << why << ", rejecting " << key << std::endl;
                return false;
            }
            return true;
        },
        [this](std::shared_ptr<dinero::network::QuicSession> session,
               const dinero::network::UdpAddr& remote) {
            install_direct_quic_peer(std::move(session), remote, /*outbound=*/false);
        });
    if (!ok) return false;
    quic_endpoint_ = std::move(endpoint);
    std::cout << "[P2P] quic: direct QUIC "
              << (listen_enabled_ ? "listening" : "outbound-only")
              << " on UDP " << quic_endpoint_->Port()
              << std::endl;
    return true;
}

// ============================================================================
// Dial-back verification (reachchk / reachres)
// ============================================================================

namespace {

constexpr size_t kReachCheckMinPayload = 8 + 2 + 1;  // nonce, port, transport
constexpr auto kReachPerPeerWindow = std::chrono::minutes(10);
constexpr size_t kReachPerPeerMax = 2;
constexpr auto kReachGlobalWindow = std::chrono::minutes(1);
constexpr size_t kReachGlobalMax = 30;
constexpr size_t kReachMaxInFlight = 4;
constexpr auto kReachPendingTimeout = std::chrono::seconds(60);
// Whole dial-back probe (connect + handshake); well under kReachPendingTimeout.
constexpr auto kDialbackProbeDeadline = std::chrono::seconds(10);

enum ReachResultCode : uint8_t {
    kReachOk = 0,
    kReachRefusedRate = 1,
    kReachConnectFailed = 2,
    kReachIdentityMismatch = 3,
    kReachUnsupportedTransport = 4,
};

void PutLE(std::vector<uint8_t>& out, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

uint64_t GetLE(const std::vector<uint8_t>& in, size_t at, int bytes) {
    uint64_t v = 0;
    for (int i = 0; i < bytes; ++i) v |= static_cast<uint64_t>(in[at + i]) << (8 * i);
    return v;
}

uint64_t RandomNonce() {
    uint64_t n = 0;
    std::random_device rd;
    for (int i = 0; i < 4; ++i) n = (n << 16) ^ (rd() & 0xffff);
    return n ? n : 1;
}

}  // namespace

void P2PManager::set_dialback_min_groups(uint32_t min_groups) {
    dinero::p2p::SelfReachability::Params params;
    params.min_groups = std::max<uint32_t>(1, min_groups);
    std::lock_guard<std::mutex> lock(reach_mutex_);
    self_reach_ = std::make_unique<dinero::p2p::SelfReachability>(
        params, [] { return std::chrono::steady_clock::now(); });
}

std::vector<dinero::p2p::CandidateStatus> P2PManager::self_reachability_status() const {
    std::lock_guard<std::mutex> lock(reach_mutex_);
    return self_reach_->Status();
}

void P2PManager::update_stun_candidates(
    const std::vector<std::pair<std::string, uint16_t>>& reflexive) {
    std::set<std::pair<std::string, uint16_t>> now(reflexive.begin(), reflexive.end());
    {
        std::lock_guard<std::mutex> lock(reach_mutex_);
        if (now == stun_reflexive_) return;
        auto stun = [](const std::pair<std::string, uint16_t>& r) {
            return dinero::p2p::Candidate{r.first, r.second, dinero::p2p::Transport::Quic,
                                          dinero::p2p::CandidateSource::Stun};
        };
        for (const auto& r : stun_reflexive_) {
            if (!now.count(r)) self_reach_->RemoveCandidate(stun(r));
        }
        // Only a new public IP is a network change; a new port alone is the NAT
        // re-mapping an expired UDP binding.
        std::set<std::string> old_ips, new_ips;
        for (const auto& r : stun_reflexive_) old_ips.insert(r.first);
        for (const auto& r : now) new_ips.insert(r.first);
        if (!old_ips.empty() && old_ips != new_ips) self_reach_->OnNetworkChange();
        for (const auto& r : now) self_reach_->AddCandidate(stun(r));
        stun_reflexive_ = std::move(now);
    }
    notify_reachability_if_changed();
}

void P2PManager::set_nat_mapping(dinero::p2p::NatMappingType mapping) {
    std::lock_guard<std::mutex> lock(reach_mutex_);
    nat_mapping_type_ = mapping;
}

dinero::p2p::PunchCandidates P2PManager::LocalPunchCandidates() const {
    dinero::p2p::PunchCandidates out;
#ifdef DINERO_TEST_BUILD
    {
        std::lock_guard<std::mutex> lock(reach_mutex_);
        if (test_local_punch_candidates_) return *test_local_punch_candidates_;
    }
#endif
    uint16_t quic_port = 0;
    if (quic_endpoint_ && quic_endpoint_->Listening()) quic_port = quic_endpoint_->Port();
#ifdef DINERO_TEST_BUILD
    if (quic_port == 0) quic_port = test_quic_port_;
#endif
    if (quic_port == 0) return out;

    std::vector<std::string> iface_ips;
    std::set<std::pair<std::string, uint16_t>> reflexive;
    {
        std::lock_guard<std::mutex> lock(reach_mutex_);
        reflexive = stun_reflexive_;
        out.v4_mapping = nat_mapping_type_;
#ifdef DINERO_TEST_BUILD
#endif
    }
    // Fresh read every call (outside the lock): IPv6 prefixes and privacy
    // addresses rotate.
    {
        const auto ips = dinero::network::EnumerateLocalInterfaceIps();
        iface_ips.assign(ips.begin(), ips.end());
    }
    auto routable = [](const std::string& ip, uint16_t port) {
        dinero::p2p::NetworkAddress a;
        a.ip = ip;
        a.port = port;
        a.services = 0;
        return a.isRoutable();
    };
    std::sort(iface_ips.begin(), iface_ips.end());
    for (const auto& ip : iface_ips) {
        in6_addr a6{};
        if (inet_pton(AF_INET6, ip.c_str(), &a6) != 1) continue;
        if ((a6.s6_addr[0] & 0xe0) != 0x20) continue;  // global unicast 2000::/3 only
        if (!routable(ip, quic_port)) continue;
        out.v6.push_back(dinero::network::UdpAddr::FromIPv6(a6.s6_addr, quic_port));
    }
    for (const auto& r : reflexive) {
        in_addr a4{};
        if (inet_pton(AF_INET, r.first.c_str(), &a4) != 1) continue;
        if (!routable(r.first, r.second)) continue;
        out.v4 = dinero::network::UdpAddr::FromIPv4(reinterpret_cast<const uint8_t*>(&a4), r.second);
        break;
    }
    return out;
}

#ifdef DINERO_TEST_BUILD
void P2PManager::test_set_quic_port(uint16_t port) { test_quic_port_ = port; }

void P2PManager::test_set_punch_clock(std::function<std::chrono::steady_clock::time_point()> clock) {
    std::lock_guard<std::mutex> lock(punch_mutex_);
    punch_clock_ = std::move(clock);
}

void P2PManager::test_set_local_punch_candidates(std::optional<dinero::p2p::PunchCandidates> c) {
    std::lock_guard<std::mutex> lock(reach_mutex_);
    test_local_punch_candidates_ = std::move(c);
}

P2PManager::PunchStats P2PManager::test_punch_stats() const { return punch_stats(); }
#endif

P2PManager::PunchStats P2PManager::punch_stats() const {
    std::lock_guard<std::mutex> lock(punch_mutex_);
    return punch_stats_;
}

// ============================================================================
// Relay-coordinated hole punching (punchoff / punchans / punchgo)
// ============================================================================

namespace {

using PunchPeerId = std::array<uint8_t, 20>;

// Live, identity-proven links to one remote node, as the punch logic sees them.
struct PunchLinks {
    std::string out_key;  // a relayed peer we dialed
    bool out_bit{false};  // ... advertising NODE_HOLEPUNCH
    std::string in_key;   // a relayed peer that dialed us
    bool in_bit{false};
    bool direct{false};   // a non-relayed peer (punched or otherwise)
};

// Caller holds peers_mutex_.
std::map<PunchPeerId, PunchLinks> CollectPunchLinks(
    const std::unordered_map<std::string, std::shared_ptr<PeerInfo>>& peers) {
    std::map<PunchPeerId, PunchLinks> out;
    for (const auto& [key, p] : peers) {
        if (!p || !p->is_connected || !p->identity_proven ||
            p->lifetime_state.load(std::memory_order_acquire) == PeerLifetimeState::STOPPING) {
            continue;
        }
        auto& l = out[p->their_node_id];
        const bool bit = (p->service_flags & ServiceFlags::NODE_HOLEPUNCH) != 0;
        if (!p->via_relay) {
            l.direct = true;
        } else if (p->is_outbound) {
            l.out_key = key;
            l.out_bit = bit;
        } else {
            l.in_key = key;
            l.in_bit = bit;
        }
    }
    return out;
}

dinero::p2p::PunchRole PunchRoleOf(const PunchLinks& l, const PunchPeerId& ours,
                                   const PunchPeerId& theirs) {
    return dinero::p2p::RoleFor(!l.out_key.empty(), !l.in_key.empty(), ours, theirs);
}

// The parser accepts port 0; such a target is never probed or dialed.
std::vector<dinero::network::UdpAddr> UsablePunchTargets(const dinero::p2p::PunchCandidates& local,
                                                         dinero::p2p::PunchCandidates remote) {
    remote.v6.erase(std::remove_if(remote.v6.begin(), remote.v6.end(),
                                   [](const dinero::network::UdpAddr& a) { return a.port == 0; }),
                    remote.v6.end());
    if (remote.v4 && remote.v4->port == 0) remote.v4.reset();
    return dinero::p2p::ChoosePunchTargets(local, remote);
}

bool HasPunchCandidates(const dinero::p2p::PunchCandidates& c) { return !c.v6.empty() || c.v4; }

// Only called after target selection returned no usable pair.
const char* PunchSkipReason(const dinero::p2p::PunchCandidates& local,
                            const dinero::p2p::PunchCandidates& remote) {
    if (!HasPunchCandidates(local) || !HasPunchCandidates(remote)) return "missing_candidate";
    if (!local.v4 || !remote.v4) return "no_common_family";
    if (!local.v4->port || !remote.v4->port) return "missing_candidate";
    using dinero::p2p::NatMappingType;
    if (local.v4_mapping == NatMappingType::EndpointDependent ||
        remote.v4_mapping == NatMappingType::EndpointDependent) return "endpoint_dependent";
    return "same_public_ipv4";
}

// IPv6 unless IPv4 or IPv4-mapped (::ffff:a.b.c.d).
bool PunchAddrIsV6(const dinero::network::UdpAddr& a) {
    if (a.family != dinero::network::UdpAddr::Family::V6) return false;
    static constexpr uint8_t kMapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    return !std::equal(std::begin(kMapped), std::end(kMapped), a.ip.begin());
}

// Caller holds punch_mutex_: one attempt per family its targets include.
void CountPunchFamilies(P2PManager::PunchStats& s, const std::vector<dinero::network::UdpAddr>& targets) {
    bool v4 = false, v6 = false;
    for (const auto& t : targets) (PunchAddrIsV6(t) ? v6 : v4) = true;
    if (v4) ++s.ipv4.attempts;
    if (v6) ++s.ipv6.attempts;
}

// One probe round per interval until the deadline: 40 rounds at most.
constexpr size_t kPunchMaxProbeRounds =
    static_cast<size_t>(dinero::p2p::kPunchAttemptTimeout / dinero::p2p::kPunchProbeInterval);

}  // namespace

// Caller holds punch_mutex_ (or is the constructor).
std::chrono::steady_clock::time_point P2PManager::PunchNow() const {
    if (punch_clock_) return punch_clock_();
    return clock_ ? clock_->SteadyNow() : std::chrono::steady_clock::now();
}

std::vector<dinero::network::UdpAddr> P2PManager::TakeProbeRoundLocked(
    PunchAttempt& a, std::chrono::steady_clock::time_point now) {
    if (a.role != dinero::p2p::PunchRole::Acceptor || a.phase != PunchAttempt::Phase::Probing ||
        now >= a.deadline || now < a.next_probe_at || a.probe_rounds >= kPunchMaxProbeRounds) {
        return {};
    }
    ++a.probe_rounds;
    a.next_probe_at = now + dinero::p2p::kPunchProbeInterval;
    punch_stats_.max_probe_targets = std::max(punch_stats_.max_probe_targets, a.targets.size());
    return a.targets;
}

// 8 bytes from the P2P port, first byte 0: shorter than a STUN header and not a
// QUIC long header, so the far endpoint drops it (or its session discards it).
// It only opens our own router toward the initiator.
void P2PManager::SendPunchProbes(const std::vector<dinero::network::UdpAddr>& targets) {
    if (targets.empty() || !quic_endpoint_) return;
    uint64_t sent = 0;
    for (const auto& t : targets) {
        uint8_t probe[8];
        const uint64_t r = RandomNonce();
        probe[0] = 0x00;
        for (int i = 1; i < 8; ++i) probe[i] = static_cast<uint8_t>(r >> (8 * i));
        if (quic_endpoint_->SendDatagram(t, probe, sizeof(probe))) ++sent;
    }
    std::lock_guard<std::mutex> lock(punch_mutex_);
    punch_stats_.probes_sent += sent;
}

void P2PManager::PunchTick() {
    if (connect_only_ || !listen_enabled_) return;
    std::lock_guard<std::mutex> tick_lock(punch_tick_mutex_);
    if (!node_identity_ || shutdown_requested_.load(std::memory_order_acquire)) return;
    const PunchPeerId ours = node_identity_->get_node_id_bytes();

    std::vector<std::string> dialed_keys;
    {
        std::lock_guard<std::mutex> lock(punch_mutex_);
        for (const auto& [_, a] : punch_attempts_) {
            if (!a.dialed_key.empty()) dialed_keys.push_back(a.dialed_key);
        }
    }
    std::map<PunchPeerId, PunchLinks> links;
    // A connected, session-bound direct peer for a node id: for the initiator
    // its punched dial (dineroid matched punch_expected_id), for the acceptor
    // any inbound direct QUIC peer. And every relayed peer per node id.
    struct DirectUp { std::string key; bool v6{false}; };
    std::map<PunchPeerId, DirectUp> initiator_done, acceptor_done;
    std::map<PunchPeerId, std::vector<std::string>> relayed_keys;
    std::unordered_map<std::string, bool> dial_live;  // dialed key -> still alive
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        links = CollectPunchLinks(connected_peers_);
        for (const auto& [key, p] : connected_peers_) {
            if (!p || !p->is_connected || !p->identity_proven ||
                p->lifetime_state.load(std::memory_order_acquire) == PeerLifetimeState::STOPPING) {
                continue;
            }
            if (p->punched && p->is_outbound && p->punch_expected_id &&
                p->their_node_id == *p->punch_expected_id) {
                initiator_done[p->their_node_id] = {key, PunchAddrIsV6(p->quic_remote)};
            }
            if (p->quic_direct && !p->is_outbound) {
                acceptor_done[p->their_node_id] = {key, PunchAddrIsV6(p->quic_remote)};
            }
            if (p->via_relay) relayed_keys[p->their_node_id].push_back(key);
        }
        for (const auto& k : dialed_keys) {
            auto it = connected_peers_.find(k);
            dial_live[k] = it != connected_peers_.end() && it->second &&
                           it->second->lifetime_state.load(std::memory_order_acquire) !=
                               PeerLifetimeState::STOPPING;
        }
    }

    bool want_offer = false;
    for (const auto& [id, l] : links) {
        if (l.out_bit && !l.direct &&
            PunchRoleOf(l, ours, id) == dinero::p2p::PunchRole::Initiator) {
            want_offer = true;
        }
    }
    dinero::p2p::PunchCandidates local;
    if (want_offer) local = LocalPunchCandidates();  // takes reach_mutex_: no punch lock held

    struct Offer { std::string key; uint64_t nonce; };
    struct Dial { PunchPeerId id; uint64_t nonce; size_t from; std::vector<dinero::network::UdpAddr> targets; };
    std::vector<Offer> offers;
    std::vector<Dial> dials;
    std::vector<dinero::network::UdpAddr> probes;
    std::vector<std::string> teardown;
    std::vector<std::string> mark_punched, replaced;  // acceptor's direct peers; relayed peers to drop
    {
        std::lock_guard<std::mutex> lock(punch_mutex_);
        const auto now = PunchNow();
        if (want_offer && HasPunchCandidates(local)) {
            for (const auto& [id, l] : links) {
                if (!l.out_bit || l.direct || punch_attempts_.count(id) ||
                    PunchRoleOf(l, ours, id) != dinero::p2p::PunchRole::Initiator ||
                    !punch_scheduler_->MayStart(id)) {
                    continue;
                }
                PunchAttempt a;
                a.role = dinero::p2p::PunchRole::Initiator;
                a.phase = PunchAttempt::Phase::Offered;
                a.nonce = RandomNonce();
                a.relay_key = l.out_key;
                a.local = local;
                a.offer_sent_at = now;
                a.deadline = now + dinero::p2p::kPunchAttemptTimeout;  // for an unanswered offer
                offers.push_back({a.relay_key, a.nonce});
                punch_attempts_[id] = std::move(a);
                punch_scheduler_->Started(id);
                ++punch_stats_.attempts;
                ++punch_stats_.offers_sent;
            }
        }
        for (auto it = punch_attempts_.begin(); it != punch_attempts_.end();) {
            const PunchPeerId& id = it->first;
            PunchAttempt& a = it->second;
            const bool initiator = a.role == dinero::p2p::PunchRole::Initiator;
            const auto& done = initiator ? initiator_done : acceptor_done;
            if (auto up = done.find(id); up != done.end()) {
                std::cout << "[P2P] punch: direct link to " << NodeIdHex(id) << " is up at "
                          << up->second.key << "; replacing the relayed peer" << std::endl;
                if (!initiator) mark_punched.push_back(up->second.key);
                if (auto r = relayed_keys.find(id); r != relayed_keys.end()) {
                    replaced.insert(replaced.end(), r->second.begin(), r->second.end());
                }
                punch_scheduler_->Succeeded(id);
                ++punch_stats_.succeeded;
                ++(up->second.v6 ? punch_stats_.ipv6 : punch_stats_.ipv4).succeeded;
                it = punch_attempts_.erase(it);
                continue;
            }
            if (now >= a.deadline) {
                std::cout << "[P2P] punch: attempt with " << NodeIdHex(id)
                          << " timed out; staying relayed" << std::endl;
                if (!a.dialed_key.empty()) teardown.push_back(a.dialed_key);
                punch_scheduler_->Failed(id);
                ++punch_stats_.timeout;
                it = punch_attempts_.erase(it);
                continue;
            }
            if (initiator && a.phase == PunchAttempt::Phase::Dialing && now >= a.dial_at &&
                a.next_target < a.targets.size()) {
                // A target that silently drops the Initial keeps its dial
                // handshaking past the deadline; once its share is used up,
                // drop it and try the next one.
                const bool expired = !a.dialed_key.empty() && now >= a.dial_expires;
                if (expired) teardown.push_back(a.dialed_key);
                if (a.dialed_key.empty() || !dial_live[a.dialed_key] || expired) {
                    dials.push_back({id, a.nonce, a.next_target, a.targets});
                }
            }
            if (!initiator) {
                auto round = TakeProbeRoundLocked(a, now);
                probes.insert(probes.end(), round.begin(), round.end());
            }
            ++it;
        }
    }

    for (const auto& o : offers) {
        std::cout << "[P2P] punch: offering a hole punch to " << o.key << std::endl;
        send_to_peer(o.key, P2PMessage::create_punch_offer(o.nonce, local));
    }
    SendPunchProbes(probes);
    for (const auto& d : dials) {
        // First target first; on an immediate failure the next, while any remain.
        size_t idx = d.from;
        std::string key;
        for (; idx < d.targets.size(); ++idx) {
            const auto& t = d.targets[idx];
            const std::string host = QuicRemoteHost(t);
            if (connect_to_peer_quic(host, t.port, d.id)) {
                key = dinero::network::FormatEndpoint(host, t.port);
                std::cout << "[P2P] punch: dialing " << key << " for " << NodeIdHex(d.id) << std::endl;
                break;
            }
        }
        std::lock_guard<std::mutex> lock(punch_mutex_);
        auto it = punch_attempts_.find(d.id);
        if (key.empty()) idx = d.targets.size();
        if (it != punch_attempts_.end() && it->second.nonce == d.nonce) {
            PunchAttempt& a = it->second;
            a.next_target = idx + 1;
            a.dialed_key = key;
            const auto now = PunchNow();
            const size_t remaining = d.targets.size() - std::min(idx, d.targets.size());
            a.dial_expires = remaining > 0 && a.deadline > now
                                 ? now + (a.deadline - now) / static_cast<long>(remaining)
                                 : a.deadline;
        } else if (!key.empty()) {
            teardown.push_back(key);  // the attempt ended meanwhile
        }
        if (!key.empty()) ++punch_stats_.dials;
    }
    // A punched dial still handshaking when its attempt failed goes too; the
    // relayed peer is never touched.
    for (const auto& key : teardown) {
        bool stale = false;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            auto it = connected_peers_.find(key);
            stale = it != connected_peers_.end() && it->second && it->second->punched &&
                    !(it->second->is_connected && it->second->identity_proven);
        }
        if (stale) disconnect_peer(key);
    }
    // A punch that succeeded replaces the relayed peer; the relay's circuit
    // then idle-closes on its own.
    if (!mark_punched.empty()) {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& key : mark_punched) {
            if (auto it = connected_peers_.find(key); it != connected_peers_.end() && it->second) {
                it->second->punched = true;
            }
        }
    }
    for (const auto& key : replaced) disconnect_peer(key);
}

void P2PManager::EndPunchOnFailedProof(const std::array<uint8_t, 20>& expected_id,
                                       const std::string& peer_key, bool mismatch) {
    std::lock_guard<std::mutex> lock(punch_mutex_);
    ++(mismatch ? punch_stats_.mismatch : punch_stats_.refused);
    auto it = punch_attempts_.find(expected_id);
    // Only the attempt's current dial ends it; an earlier target torn down
    // mid-handshake must not cut short the one being tried now.
    if (it == punch_attempts_.end() || it->second.role != dinero::p2p::PunchRole::Initiator ||
        it->second.phase != PunchAttempt::Phase::Dialing ||
        (!it->second.dialed_key.empty() && it->second.dialed_key != peer_key)) {
        return;
    }
    std::cout << "[P2P] punch: attempt with " << NodeIdHex(expected_id) << " failed ("
              << (mismatch ? "identity mismatch" : "identity proof refused") << "); staying relayed"
              << std::endl;
    punch_scheduler_->Failed(expected_id);
    punch_attempts_.erase(it);
}

void P2PManager::punch_loop() {
    while (!shutdown_requested_.load(std::memory_order_acquire)) {
        bool active = false;
        {
            std::unique_lock<std::mutex> lock(punch_mutex_);
            // Idle: sleep until an exchange starts. Active: wake for the next
            // dial or probe round, at least every kPunchProbeInterval.
            auto wait = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::seconds(30));
            if (!punch_attempts_.empty()) {
                wait = dinero::p2p::kPunchProbeInterval;
                const auto now = PunchNow();
                for (const auto& [_, a] : punch_attempts_) {
                    if (a.phase == PunchAttempt::Phase::Dialing && a.dialed_key.empty()) {
                        wait = std::min(wait, std::max(a.dial_at - now,
                                                       std::chrono::steady_clock::duration::zero()));
                    }
                }
            }
            punch_cv_.wait_for(lock, wait, [this] {
                return shutdown_requested_.load(std::memory_order_acquire) || punch_wake_;
            });
            punch_wake_ = false;
            active = !punch_attempts_.empty();
        }
        if (shutdown_requested_.load(std::memory_order_acquire)) break;
        if (active) PunchTick();
    }
}

namespace {
// A punch message's sender, read under peers_mutex_.
struct PunchSender {
    bool ok{false};  // relayed, connected, identity-proven, NODE_HOLEPUNCH
    PunchPeerId id{};
    PunchLinks links;
};
}  // namespace

void P2PManager::handle_punch_offer(const std::string& peer_address, const P2PMessage& message) {
    PunchSender from;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(peer_address);
        if (it != connected_peers_.end() && it->second) {
            const auto& p = *it->second;
            from.ok = p.via_relay && p.is_connected && p.identity_proven &&
                      (p.service_flags & ServiceFlags::NODE_HOLEPUNCH) != 0;
            from.id = p.their_node_id;
        }
        if (from.ok) from.links = CollectPunchLinks(connected_peers_)[from.id];
    }
    const auto parsed = dinero::p2p::ParsePunchCandidates(message.payload);
    std::string why;
    if (!node_identity_) {
        why = "no node identity";
    } else if (!from.ok) {
        why = "not a proven relayed peer with NODE_HOLEPUNCH";
    } else if (!parsed) {
        why = "malformed payload";
    } else if (from.links.direct) {
        why = "already connected directly";
    } else if (PunchRoleOf(from.links, node_identity_->get_node_id_bytes(), from.id) !=
               dinero::p2p::PunchRole::Acceptor) {
        why = "we are not the acceptor";
    }
    dinero::p2p::PunchCandidates local;
    if (why.empty()) {
        local = LocalPunchCandidates();
        if (!HasPunchCandidates(local) && !accepts_inbound_quic()) why = "no local candidates";
    }
    std::string skip_reason;
    {
        std::lock_guard<std::mutex> lock(punch_mutex_);
        ++punch_stats_.received;
        if (why.empty() && punch_attempts_.count(from.id)) why = "an attempt is already in flight";
        if (why.empty() && !punch_scheduler_->MayStart(from.id)) why = "backing off (or too many in flight)";
        if (!why.empty()) {
            ++punch_stats_.ignored;
        } else {
            const auto now = PunchNow();
            PunchAttempt a;
            a.role = dinero::p2p::PunchRole::Acceptor;
            a.phase = PunchAttempt::Phase::AwaitGo;
            a.nonce = parsed->first;
            a.relay_key = peer_address;
            a.local = local;
            a.offer_sent_at = now;
            a.deadline = now + dinero::p2p::kPunchAttemptTimeout;  // for a punchgo that never comes
            a.targets = UsablePunchTargets(local, parsed->second);
            if (a.targets.empty()) {
                // Still answer so the initiator can finish too. There can
                // be no GO for this pair. Waiting would occupy a slot and
                // start our retry backoff later than the initiator's.
                skip_reason = PunchSkipReason(local, parsed->second);
                ++punch_stats_.skipped;
                punch_stats_.last_skip_reason = skip_reason;
                punch_scheduler_->Failed(from.id);
            } else {
                CountPunchFamilies(punch_stats_, a.targets);
                punch_attempts_[from.id] = std::move(a);
                punch_scheduler_->Started(from.id);
            }
            ++punch_stats_.attempts;
            ++punch_stats_.answers_sent;
        }
    }
    if (!why.empty()) {
        std::cout << "[P2P] punch: ignoring punchoff from " << peer_address << ": " << why << std::endl;
        return;
    }
    std::cout << "[P2P] punch: answering punchoff from " << peer_address << std::endl;
    if (!skip_reason.empty()) {
        std::cout << "[P2P] punch: no usable address pair with " << peer_address
                  << "; skipping (" << skip_reason << ")" << std::endl;
    }
    send_to_peer(peer_address, P2PMessage::create_punch_answer(parsed->first, local));
}

void P2PManager::handle_punch_answer(const std::string& peer_address, const P2PMessage& message) {
    PunchSender from;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(peer_address);
        if (it != connected_peers_.end() && it->second) {
            const auto& p = *it->second;
            from.ok = p.via_relay && p.is_connected && p.identity_proven &&
                      (p.service_flags & ServiceFlags::NODE_HOLEPUNCH) != 0;
            from.id = p.their_node_id;
        }
    }
    const auto parsed = dinero::p2p::ParsePunchCandidates(message.payload);
    std::string why;
    std::string skip_reason;
    uint64_t nonce = 0;
    {
        std::lock_guard<std::mutex> lock(punch_mutex_);
        ++punch_stats_.received;
        auto it = from.ok ? punch_attempts_.find(from.id) : punch_attempts_.end();
        if (!from.ok) {
            why = "not a proven relayed peer with NODE_HOLEPUNCH";
        } else if (!parsed) {
            why = "malformed payload";
        } else if (it == punch_attempts_.end() || it->second.role != dinero::p2p::PunchRole::Initiator ||
                   it->second.phase != PunchAttempt::Phase::Offered) {
            why = "no offer outstanding";
        } else if (it->second.nonce != parsed->first) {
            why = "wrong nonce";
        }
        if (!why.empty()) {
            ++punch_stats_.ignored;
        } else {
            PunchAttempt& a = it->second;
            a.targets = UsablePunchTargets(a.local, parsed->second);
            if (a.targets.empty()) {
                // Nothing to try (symmetric NAT on IPv4, no IPv6): back off as
                // after a failure, or every tick would offer again.
                skip_reason = PunchSkipReason(a.local, parsed->second);
                punch_stats_.last_skip_reason = skip_reason;
                ++punch_stats_.skipped;
                punch_scheduler_->Failed(from.id);
                punch_attempts_.erase(it);
            } else {
                CountPunchFamilies(punch_stats_, a.targets);
                const auto now = PunchNow();
                const auto rtt = now - a.offer_sent_at;
                a.phase = PunchAttempt::Phase::Dialing;
                a.deadline = now + dinero::p2p::kPunchAttemptTimeout;
                a.dial_at = now + rtt / 2;
                nonce = a.nonce;
                ++punch_stats_.gos_sent;
                punch_wake_ = true;
            }
        }
    }
    if (!why.empty()) {
        std::cout << "[P2P] punch: ignoring punchans from " << peer_address << ": " << why << std::endl;
        return;
    }
    if (!skip_reason.empty()) {
        std::cout << "[P2P] punch: no usable address pair with " << peer_address
                  << "; skipping (" << skip_reason << ")" << std::endl;
        return;
    }
    send_to_peer(peer_address, P2PMessage::create_punch_go(nonce));
    punch_cv_.notify_all();
}

void P2PManager::handle_punch_go(const std::string& peer_address, const P2PMessage& message) {
    PunchSender from;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(peer_address);
        if (it != connected_peers_.end() && it->second) {
            const auto& p = *it->second;
            from.ok = p.via_relay && p.is_connected && p.identity_proven &&
                      (p.service_flags & ServiceFlags::NODE_HOLEPUNCH) != 0;
            from.id = p.their_node_id;
        }
    }
    uint64_t nonce = 0;
    for (size_t i = 0; i < 8 && i < message.payload.size(); ++i) {
        nonce |= static_cast<uint64_t>(message.payload[i]) << (8 * i);
    }
    std::string why;
    std::vector<dinero::network::UdpAddr> probes;
    {
        std::lock_guard<std::mutex> lock(punch_mutex_);
        ++punch_stats_.received;
        auto it = from.ok ? punch_attempts_.find(from.id) : punch_attempts_.end();
        if (!from.ok) {
            why = "not a proven relayed peer with NODE_HOLEPUNCH";
        } else if (message.payload.size() != 8) {
            why = "malformed payload";
        } else if (it == punch_attempts_.end() || it->second.role != dinero::p2p::PunchRole::Acceptor ||
                   it->second.phase != PunchAttempt::Phase::AwaitGo) {
            why = "no answer outstanding";
        } else if (it->second.nonce != nonce) {
            why = "wrong nonce";
        }
        if (!why.empty()) {
            ++punch_stats_.ignored;
        } else {
            const auto now = PunchNow();
            PunchAttempt& a = it->second;
            a.phase = PunchAttempt::Phase::Probing;
            a.deadline = now + dinero::p2p::kPunchAttemptTimeout;
            a.next_probe_at = now;
            probes = TakeProbeRoundLocked(a, now);
            punch_wake_ = true;
        }
    }
    if (!why.empty()) {
        std::cout << "[P2P] punch: ignoring punchgo from " << peer_address << ": " << why << std::endl;
        return;
    }
    SendPunchProbes(probes);  // the first round at once, so it meets the initiator's Initial
    punch_cv_.notify_all();
}

bool P2PManager::has_proven_reachable() const {
    // An operator's externalip is an assertion we honour; everything else
    // (port mapping, peer votes, STUN) has to be dialed back first.
    if (has_operator_address_.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(reach_mutex_);
    return self_reach_->AnyVerified(dinero::p2p::Transport::Tcp) ||
           self_reach_->AnyVerified(dinero::p2p::Transport::Quic);
}

std::vector<std::string> P2PManager::confirmed_relay_endpoints() const {
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lock(peers_mutex_);
    for (const auto& [_, peer] : connected_peers_) {
        if (peer && peer->is_connected && peer->is_our_relay) out.push_back(peer->to_string());
    }
    std::sort(out.begin(), out.end());
    return out;
}

void P2PManager::set_reachability_changed_handler(std::function<void(bool)> handler) {
    std::lock_guard<std::mutex> lock(reachability_handler_mutex_);
    reachability_changed_handler_ = std::move(handler);
}

void P2PManager::notify_reachability_if_changed() {
    const bool now = has_proven_reachable();
    std::function<void(bool)> handler;
    {
        std::lock_guard<std::mutex> lock(reachability_handler_mutex_);
        if (now == last_reported_reachable_) return;
        last_reported_reachable_ = now;
        handler = reachability_changed_handler_;
    }
    if (handler) handler(now);
    // Our services just changed (NODE_RELAY follows verification); peers
    // already connected only learn that from a fresh self-advertisement.
    const auto local = get_local_advertised_addresses();
    if (local.empty()) return;
    std::vector<std::shared_ptr<PeerInfo>> peers;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [_, peer] : connected_peers_) {
            if (peer && peer->is_connected && !peer->via_relay) peers.push_back(peer);
        }
    }
    for (const auto& peer : peers) {
        if (send_addr_list_to_peer(peer.get(), local)) RecordBroadcast(&BroadcastStats::direct_messages);
    }
}

bool P2PManager::gossipable_locked(const std::string& address, uint16_t port) const {
    if (operator_addresses_.count(AddressKey(address, port))) return true;
    // Our own hidden service: published by Tor, not dialable back over clearnet.
    if (IsOnionAddress(address)) return true;
    std::lock_guard<std::mutex> lock(reach_mutex_);
    return self_reach_->IsVerified(dinero::p2p::Candidate{
        address, port, dinero::p2p::Transport::Tcp, dinero::p2p::CandidateSource::PeerVote});
}

uint64_t P2PManager::send_reach_check(const std::string& peer_key,
                                      const dinero::p2p::Candidate& c,
                                      const dinero::p2p::Verifier& v,
                                      const std::vector<uint8_t>& trailing) {
    const uint64_t nonce = RandomNonce();
    P2PMessage msg;
    msg.command = dinero::MessageCommands::REACH_CHECK;
    PutLE(msg.payload, nonce, 8);
    PutLE(msg.payload, c.port, 2);
    msg.payload.push_back(static_cast<uint8_t>(c.transport));
    msg.payload.insert(msg.payload.end(), trailing.begin(), trailing.end());
    {
        std::lock_guard<std::mutex> lock(reach_mutex_);
        pending_reach_[nonce] = PendingReach{c, v, std::chrono::steady_clock::now()};
        ++reach_checks_sent_;
    }
    if (!send_to_peer(peer_key, msg)) {
        std::lock_guard<std::mutex> lock(reach_mutex_);
        pending_reach_.erase(nonce);
        --reach_checks_sent_;
        // PlanChecks counted this verifier in the round; without a result
        // the round never closes. An unsent check says nothing about us, so
        // it is neutral, like a busy verifier.
        self_reach_->OnResult(c, v, kReachRefusedRate);
        return 0;
    }
    return nonce;
}

void P2PManager::run_reachability_tick() {
    if (connect_only_ || !listen_enabled_) return;
    const auto now = std::chrono::steady_clock::now();
    // Requests that never got an answer count as failures.
    {
        std::lock_guard<std::mutex> lock(reach_mutex_);
        for (auto it = pending_reach_.begin(); it != pending_reach_.end();) {
            if (now - it->second.sent_at > kReachPendingTimeout) {
                self_reach_->OnResult(it->second.candidate, it->second.verifier,
                                      kReachConnectFailed);
                it = pending_reach_.erase(it);
            } else {
                ++it;
            }
        }
    }
    notify_reachability_if_changed();  // verification also lapses by time
    // Verifiers: identity-proven direct peers that advertise NODE_DIALBACK.
    std::vector<dinero::p2p::Verifier> verifiers;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& [key, peer] : connected_peers_) {
            if (!peer->is_connected || !peer->identity_proven || peer->via_relay) continue;
            if ((peer->service_flags & ServiceFlags::NODE_DIALBACK) == 0) continue;
            // The proven node id: one node is one witness across v4 and v6.
            std::string node_id;
            for (uint8_t b : peer->their_node_id) {
                static const char* kHex = "0123456789abcdef";
                node_id.push_back(kHex[b >> 4]);
                node_id.push_back(kHex[b & 0xF]);
            }
            verifiers.push_back(dinero::p2p::Verifier{key, peer->address, node_id});
        }
    }
    if (verifiers.empty()) return;
    std::vector<std::pair<dinero::p2p::Candidate, dinero::p2p::Verifier>> plan;
    {
        std::lock_guard<std::mutex> lock(reach_mutex_);
        // TCP only: verifiers cannot dial QUIC back yet (Plan 4), so a
        // QUIC candidate would only spend their rate budget.
        plan = self_reach_->PlanChecks(verifiers, dinero::p2p::Transport::Tcp);
    }
    for (const auto& [candidate, verifier] : plan) {
        send_reach_check(verifier.peer_key, candidate, verifier, {});
    }
}

uint8_t P2PManager::dialback_probe(const std::string& ip, uint16_t port,
                                   const std::array<uint8_t, 20>& expected) {
    if (connect_only_) return kReachRefusedRate;
    const int fd = create_client_socket(ip, port);
    if (fd < 0) return kReachConnectFailed;
    // Transient, never in connected_peers_: a feeler-style handshake that
    // skips relay registration, getaddr and self-advertisement.
    PeerInfo probe;
    probe.address = ip;
    probe.port = port;
    probe.socket_fd = fd;
    probe.is_outbound = true;
    probe.is_feeler = true;
    // The requester picks the port: a listener that accepts and never speaks
    // would hold this thread (and an in-flight slot) forever. Past the
    // deadline, shutting the socket down makes the pending read fail.
    std::mutex wd_mu;
    std::condition_variable wd_cv;
    bool done = false;
    std::thread watchdog([&] {
        std::unique_lock<std::mutex> l(wd_mu);
        if (!wd_cv.wait_for(l, kDialbackProbeDeadline, [&] { return done; })) {
            ::shutdown(fd, SHUT_RDWR);
        }
    });
    const bool ok = perform_handshake(&probe);
    {
        std::lock_guard<std::mutex> l(wd_mu);
        done = true;
    }
    wd_cv.notify_all();
    watchdog.join();
    erase_socket_sender(fd);  // before the number can be used again
    close_socket(fd);
    if (!ok) return kReachConnectFailed;
    if (!probe.identity_proven || probe.their_node_id != expected) return kReachIdentityMismatch;
    return kReachOk;
}

void P2PManager::handle_reach_check(const std::string& peer_address, const P2PMessage& message) {
    if (message.payload.size() < kReachCheckMinPayload) return;
    const uint64_t nonce = GetLE(message.payload, 0, 8);
    const uint16_t port = static_cast<uint16_t>(GetLE(message.payload, 8, 2));
    const uint8_t transport = message.payload[10];
    // Trailing bytes are ignored: nothing in the request names a target IP.

    std::string target_ip;
    std::array<uint8_t, 20> expected{};
    bool via_relay = false;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(peer_address);
        if (it == connected_peers_.end() || !it->second->is_connected ||
            !it->second->identity_proven) {
            return;  // only identity-proven peers can be checked
        }
        via_relay = it->second->via_relay.has_value();
        target_ip = it->second->address;  // the requester's socket source IP
        expected = it->second->their_node_id;
    }

    // reachres: nonce, result, then "dialed" as one addrv2 entry (empty when
    // nothing was dialed).
    auto reply = [this, peer_address, nonce, target_ip](uint8_t code, uint16_t dialed_port) {
        P2PMessage res;
        res.command = dinero::MessageCommands::REACH_RESULT;
        PutLE(res.payload, nonce, 8);
        res.payload.push_back(code);
        if (dialed_port != 0) {
            const auto dialed = dinero::p2p::EncodeAddrV2Endpoint(target_ip, dialed_port);
            res.payload.insert(res.payload.end(), dialed.begin(), dialed.end());
        }
        send_to_peer(peer_address, res);
    };

    if (connect_only_) {
        reply(kReachRefusedRate, 0);
        return;
    }

    if (transport != static_cast<uint8_t>(dinero::p2p::Transport::Tcp) || via_relay || port == 0 ||
        (!dialback_private_targets_.load() && !IsAdvertisableAddress(target_ip, port))) {
        reply(kReachUnsupportedTransport, 0);
        return;
    }
    const std::string dialed = dinero::network::FormatEndpoint(target_ip, port);
    // reply() takes peers_mutex_, so it never runs under reach_mutex_ (the
    // gossip paths take reach_mutex_ under peers_mutex_).
    bool refused = false;
    {
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(reach_mutex_);
        // Drop requesters whose window has emptied, so the map stays bounded.
        for (auto it = reach_window_by_peer_.begin(); it != reach_window_by_peer_.end();) {
            auto& q = it->second;
            while (!q.empty() && now - q.front() > kReachPerPeerWindow) q.pop_front();
            it = q.empty() ? reach_window_by_peer_.erase(it) : std::next(it);
        }
        auto& mine = reach_window_by_peer_[AddressLimitKey(target_ip)];
        while (!reach_window_global_.empty() && now - reach_window_global_.front() > kReachGlobalWindow) {
            reach_window_global_.pop_front();
        }
        if (mine.size() >= kReachPerPeerMax || reach_window_global_.size() >= kReachGlobalMax ||
            dialbacks_in_flight_ >= kReachMaxInFlight) {
            refused = true;
        } else {
            mine.push_back(now);
            reach_window_global_.push_back(now);
            ++dialbacks_in_flight_;
            dialback_targets_.push_back(dialed);
            if (dialback_targets_.size() > 64) dialback_targets_.pop_front();
        }
    }
    if (refused) {
        reply(kReachRefusedRate, 0);
        return;
    }
    std::lock_guard<std::mutex> lock(peer_threads_mutex_);
    if (shutdown_requested_.load(std::memory_order_acquire) ||
        !spawn_peer_thread_locked([this, target_ip, port, expected, reply] {
            const uint8_t code = dialback_probe(target_ip, port, expected);
            {
                std::lock_guard<std::mutex> l(reach_mutex_);
                --dialbacks_in_flight_;
            }
            reply(code, port);
        })) {
        std::lock_guard<std::mutex> l(reach_mutex_);
        --dialbacks_in_flight_;
    }
}

void P2PManager::handle_reach_result(const std::string& peer_address, const P2PMessage& message) {
    if (message.payload.size() < 9) return;
    const uint64_t nonce = GetLE(message.payload, 0, 8);
    const uint8_t code = message.payload[8];
    std::string dialed_host;
    uint16_t dialed_port = 0;
    const bool have_dialed = dinero::p2p::DecodeAddrV2Endpoint(
        std::vector<uint8_t>(message.payload.begin() + 9, message.payload.end()), &dialed_host,
        &dialed_port);
    {
        std::lock_guard<std::mutex> lock(reach_mutex_);
        auto it = pending_reach_.find(nonce);
        if (it == pending_reach_.end() || it->second.verifier.peer_key != peer_address) return;
        uint8_t effective = code;
        if (code == kReachOk) {
            // Credit only the address the verifier actually dialed.
            if (!have_dialed ||
                (!it->second.candidate.ip.empty() && dialed_host != it->second.candidate.ip) ||
                dialed_port != it->second.candidate.port) {
                effective = kReachConnectFailed;
            }
        }
        self_reach_->OnResult(it->second.candidate, it->second.verifier, effective);
        reach_results_[nonce] = effective;
        if (reach_results_.size() > 256) reach_results_.erase(reach_results_.begin());
        pending_reach_.erase(it);
    }
    notify_reachability_if_changed();
}

#ifdef DINERO_TEST_BUILD
void P2PManager::test_add_self_candidate(const std::string& ip, uint16_t port) {
    std::lock_guard<std::mutex> lock(reach_mutex_);
    self_reach_->AddCandidate(dinero::p2p::Candidate{
        ip, port, dinero::p2p::Transport::Tcp, dinero::p2p::CandidateSource::PeerVote});
}

uint64_t P2PManager::test_send_reachchk(const std::string& peer_key, uint16_t port,
                                        const std::vector<uint8_t>& trailing) {
    // Candidate ip left empty: the result is recorded but credits nothing.
    return send_reach_check(peer_key,
                            dinero::p2p::Candidate{"", port, dinero::p2p::Transport::Tcp,
                                                   dinero::p2p::CandidateSource::PeerVote},
                            dinero::p2p::Verifier{peer_key, ""}, trailing);
}

std::optional<uint8_t> P2PManager::test_reach_result(uint64_t nonce) const {
    std::lock_guard<std::mutex> lock(reach_mutex_);
    auto it = reach_results_.find(nonce);
    if (it == reach_results_.end()) return std::nullopt;
    return it->second;
}

std::vector<std::string> P2PManager::test_dialback_targets() const {
    std::lock_guard<std::mutex> lock(reach_mutex_);
    return {dialback_targets_.begin(), dialback_targets_.end()};
}

void P2PManager::test_mark_self_verified(const std::string& ip, uint16_t port) {
    std::lock_guard<std::mutex> lock(reach_mutex_);
    const dinero::p2p::Candidate c{ip, port, dinero::p2p::Transport::Tcp,
                                   dinero::p2p::CandidateSource::PeerVote};
    self_reach_->AddCandidate(c);
    for (const char* group_ip : {"198.51.100.1", "203.0.113.1", "192.0.2.1"}) {
        self_reach_->OnResult(c, dinero::p2p::Verifier{group_ip, group_ip}, 0);
    }
}

size_t P2PManager::test_reach_checks_sent() const {
    std::lock_guard<std::mutex> lock(reach_mutex_);
    return reach_checks_sent_;
}
#endif

uint64_t P2PManager::local_quic_service_bits() const {
    return accepts_inbound_quic()
               ? (ServiceFlags::NODE_P2P_QUIC | ServiceFlags::NODE_HOLEPUNCH)
               : 0;
}

bool P2PManager::accepts_inbound_quic() const noexcept {
    return listen_enabled_ && quic_endpoint_ && quic_endpoint_->Listening();
}

void P2PManager::set_quic_connect_targets(std::vector<std::string> targets) {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    quic_connect_targets_ = std::move(targets);
}

void P2PManager::dial_quic_connect_targets() {
    std::vector<std::string> targets;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        targets = quic_connect_targets_;
    }
    if (targets.empty()) return;
    if (!quic_endpoint_ || !quic_endpoint_->Listening()) {
        if (!quic_connect_warned_.exchange(true)) {
            std::cout << "[P2P] quic: p2p.quic_connect has " << targets.size()
                      << " target(s) but direct QUIC is disabled or not listening; skipping"
                      << std::endl;
        }
        return;
    }
    for (const auto& target : targets) {
        std::string host;
        uint16_t port = 0;
        bool has_port = false;
        if (!SplitHostPort(target, &host, &port, &has_port) || !has_port || port == 0) {
            std::cout << "[P2P] quic: ignoring malformed p2p.quic_connect entry '" << target
                      << "'" << std::endl;
            continue;
        }
        connect_to_peer_quic(host, port);  // no-op when already connected/connecting
    }
}

bool P2PManager::connect_to_peer_quic(
    const std::string& ip, uint16_t port,
    std::optional<std::array<uint8_t, 20>> punch_expected_id) {
    // Authorize the operator's configured name before resolving it. DNS must
    // never turn an ambient target into an allowed connect-only dial.
    if (!connect_only_allows(ip, port)) return false;
    if (shutdown_requested_.load(std::memory_order_acquire) ||
        !network_active_.load(std::memory_order_acquire) ||
        !quic_endpoint_ || !quic_endpoint_->Listening()) {
        return false;
    }
    const auto resolved_ip = resolve_ipv4_for_dial(ip);
    if (!resolved_ip) return false;
    dinero::network::UdpAddr remote;
    uint8_t buf[16];
    if (inet_pton(AF_INET, resolved_ip->c_str(), buf) == 1) {
        remote = dinero::network::UdpAddr::FromIPv4(buf, port);
    } else if (inet_pton(AF_INET6, resolved_ip->c_str(), buf) == 1) {
        remote = dinero::network::UdpAddr::FromIPv6(buf, port);
    } else {
        return false;
    }
    if (port == quic_endpoint_->Port() &&
        ((!external_ip_.empty() && *resolved_ip == external_ip_) ||
         dinero::network::IsLocalInterfaceIp(*resolved_ip))) {
        return false;  // ourselves
    }
    if (is_peer_banned(ip, port) || is_peer_banned(*resolved_ip, port)) return false;
    const std::string key = dinero::network::FormatEndpoint(QuicRemoteHost(remote), port);
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        auto it = connected_peers_.find(key);
        if (it != connected_peers_.end() && it->second->is_connected) return false;
        if (connecting_peers_.count(key) || address_in_use_locked(key)) return false;
        if (reserved_peer_slots_locked() >= max_total_connections_) return false;
    }
    auto session = quic_endpoint_->Connect(remote, quic_p2p_options_);
    if (!session) return false;
    return !install_direct_quic_peer(std::move(session), remote, /*outbound=*/true,
                                     std::move(punch_expected_id)).empty();
}

std::string P2PManager::install_direct_quic_peer(
    std::shared_ptr<dinero::network::QuicSession> session,
    const dinero::network::UdpAddr& remote,
    bool outbound,
    std::optional<std::array<uint8_t, 20>> punch_expected_id) {
    auto peer = std::make_shared<PeerInfo>();
    peer->address = QuicRemoteHost(remote);
    peer->port = remote.port;
    peer->user_agent = user_agent_;
    peer->is_outbound = outbound;
    peer->is_connected = false;  // the handshake flips this
    peer->socket_fd = -1;
    peer->connected_since = std::chrono::system_clock::now();
    peer->last_message_at = peer->connected_since;
    peer->last_seen = peer->connected_since;
    peer->lifetime_state.store(PeerLifetimeState::RUNNING);
    peer->quic_direct = true;
    peer->quic_remote = remote;
    if (punch_expected_id) {
        // A punched dial counts against the home-peer budget. The expected
        // id is only recorded here; the identity check comes later.
        peer->punched = true;
        peer->punch_expected_id = punch_expected_id;
    }
    peer->relay_quic_session = session;
    const std::string key = peer->to_string();
    bool refused = false;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        // One live peer per ip:port across transports.
        if (address_in_use_locked(key) || connecting_peers_.count(key) ||
            (outbound ? reserved_peer_slots_locked() >= max_total_connections_
                      : !inbound_total_slot_available_locked())) {
            refused = true;
        } else {
            // Reserve the address until the handshake ends (the handler or
            // cleanup_peer clears it), so a TCP dial in the same pass cannot
            // replace this still-handshaking peer.
            connecting_peers_.insert(key);
            connected_peers_[key] = peer;
        }
    }
    if (refused) {
        session->Close();
        if (quic_endpoint_) quic_endpoint_->Forget(remote);  // outside peers_mutex_
        return std::string();
    }
    if (!start_peer_handler_thread(peer)) {
        cleanup_peer(key);  // closes the session and releases the endpoint route
        return std::string();
    }
    return key;
}

bool P2PManager::send_relay_data_to_virtual_peer(PeerInfo& peer,
                                                 const P2PMessage& message) {
    if (!peer.via_relay) {
        return false;
    }
    if (peer.via_relay->encrypted_quic) {
        if (!encrypted_relay_transport_allowed()) {
            std::cout << "[P2P] relay-transport: encrypted RELAY_DATA send refused until "
                      << "QUIC relay is enabled for this network for "
                      << peer.to_string() << std::endl;
            return false;
        }
        return send_quic_stream_message(peer, message);
    }

    if (!plaintext_relay_transport_allowed()) {
        std::cout << "[P2P] relay-transport: plaintext RELAY_DATA send refused on mainnet for "
                  << peer.to_string() << std::endl;
        return false;
    }
    const auto inner_data = message.serialize();
    return send_relay_payload_to_virtual_peer(peer, inner_data);
}

void P2PManager::broadcast_message(const P2PMessage& message) {
    // DEPRECATED: Use broadcast_message_async() instead to avoid blocking
    std::cout << "[WARN] Using deprecated synchronous broadcast_message(). Use broadcast_message_async() instead." << std::endl;
    broadcast_message_async(message);
}

void P2PManager::broadcast_message_async(const P2PMessage& message) {
    if (!network_active_.load(std::memory_order_acquire)) {
        return;
    }

    // Serialize once for all peers
    auto data = std::make_shared<std::vector<uint8_t>>(message.serialize());
    
    std::lock_guard<std::mutex> lock(outbox_mutex_);
    
    // Check queue size limit
    if (outbox_queue_.size() >= MAX_OUTBOX_SIZE) {
        // WARNING: This drops block announcements silently — can cause sync stalls.
        // Log to both stderr and stdout so it's visible in log files.
        std::cerr << "[P2P] ERROR: Outbox queue full (" << MAX_OUTBOX_SIZE
                  << ", current=" << outbox_queue_.size() << "), dropping broadcast!" << std::endl;
        std::cout << "[P2P] ERROR: Outbox queue full (" << MAX_OUTBOX_SIZE
                  << ", current=" << outbox_queue_.size() << "), dropping broadcast!" << std::endl;
        return;
    }
    
    // Queue message for each connected peer
    std::lock_guard<std::mutex> peers_lock(peers_mutex_);
    for (const auto& pair : connected_peers_) {
        if (pair.second->is_connected) {
            OutMsg msg;
            msg.peer_id = pair.first;
            msg.peer = pair.second;
            msg.data = data;
            msg.queued_at = std::chrono::steady_clock::now();
            outbox_queue_.push_back(std::move(msg));
        }
    }
    
    // Wake up outbox thread
    outbox_cv_.notify_one();
}

int P2PManager::create_listen_socket() {
    int socket_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (socket_fd < 0) {
        std::cerr << "socket() failed: " << strerror(errno) << std::endl;
        return -1;
    }

    // #295: don't let spawned children (e.g. dinero-seeder) inherit the P2P
    // listen socket — an orphaned child would keep port 20999 bound after the
    // daemon exits and block the next daemon from binding.
    compat_set_cloexec(socket_fd);

    // Enable socket reuse
    int opt = 1;
    if (setsockopt(socket_fd, SOL_SOCKET, SO_REUSEADDR, (char*)&opt, sizeof(opt)) < 0) {
        std::cerr << "setsockopt(SO_REUSEADDR) failed: " << strerror(errno) << std::endl;
    }

    // Do not set SO_REUSEPORT on a TCP listener. It permits two independent
    // Dinero processes to bind the same address/port and lets the kernel send
    // a connection to either one, which can make a test (or operator) perform
    // a valid TCP connect followed by a handshake with the wrong node.

    // ✅ TCP KEEPALIVE: Keep sockets alive through NAT/firewalls
    // NOTE: options set on a LISTENING socket are NOT inherited by sockets
    // returned from accept() — this only affects the listen_socket itself,
    // never the accepted per-peer connections. See handle_incoming_connection
    // for the call that actually matters for inbound peers.
    set_socket_keepalive(socket_fd);

    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(listen_port_);
    
    // Try to bind to requested port
    if (bind(socket_fd, (struct sockaddr*)&server_addr, sizeof(server_addr)) < 0) {
        std::cerr << "bind() failed on port " << listen_port_ << ": " << strerror(errno) << std::endl;
        
        // If requested port is not 0, try ephemeral port as fallback
        if (listen_port_ != 0) {
            std::cout << "Falling back to ephemeral port..." << std::endl;
            server_addr.sin_port = htons(0); // Let OS choose
            
            if (bind(socket_fd, (struct sockaddr*)&server_addr, sizeof(server_addr)) < 0) {
                std::cerr << "bind() failed for ephemeral port: " << strerror(errno) << std::endl;
                close_socket(socket_fd);
                return -1;
            }
        } else {
            close_socket(socket_fd);
            return -1;
        }
    }
    
    // Get the actual bound port (important for ephemeral ports)
    socklen_t addr_len = sizeof(server_addr);
    if (getsockname(socket_fd, (struct sockaddr*)&server_addr, &addr_len) == 0) {
        uint16_t actual_port = ntohs(server_addr.sin_port);
        if (actual_port != listen_port_) {
            std::cout << "P2P server bound to port " << actual_port << " (requested: " << listen_port_ << ")" << std::endl;
            listen_port_ = actual_port; // Update our stored port
        }
    }
    
    if (listen(socket_fd, 128) < 0) { // Increased backlog
        std::cerr << "listen() failed: " << strerror(errno) << std::endl;
        close_socket(socket_fd);
        return -1;
    }

    // Signal socket is ready (deterministic, no races)
    socket_listening_.store(true, std::memory_order_release);
    ready_cv_.notify_all();

    std::cout << "P2P server successfully listening on *:" << listen_port_ << std::endl;
    return socket_fd;
}

int P2PManager::create_listen_socket_v6() {
    const int socket_fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (socket_fd < 0) {
        std::cout << "P2P: no IPv6 listener (socket: " << strerror(errno) << "), IPv4 only" << std::endl;
        return -1;
    }
    compat_set_cloexec(socket_fd);
    int opt = 1;
    setsockopt(socket_fd, SOL_SOCKET, SO_REUSEADDR, (char*)&opt, sizeof(opt));
    // v6 only on every platform: Windows defaults to it, Linux does not, and a
    // dual-stack socket here would collide with the v4 listener's port.
    if (setsockopt(socket_fd, IPPROTO_IPV6, IPV6_V6ONLY, (char*)&opt, sizeof(opt)) < 0) {
        std::cout << "P2P: no IPv6 listener (IPV6_V6ONLY: " << strerror(errno) << "), IPv4 only" << std::endl;
        close_socket(socket_fd);
        return -1;
    }
    set_socket_keepalive(socket_fd);
    struct sockaddr_in6 addr {};
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_any;
    addr.sin6_port = htons(listen_port_);
    if (bind(socket_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 || listen(socket_fd, 128) < 0) {
        std::cout << "P2P: no IPv6 listener on port " << listen_port_ << " (" << strerror(errno)
                  << "), IPv4 only" << std::endl;
        close_socket(socket_fd);
        return -1;
    }
    std::cout << "P2P server also listening on [::]:" << listen_port_ << std::endl;
    return socket_fd;
}

int P2PManager::wait_for_outbound_connect(int socket_fd) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!shutdown_requested_.load(std::memory_order_acquire) &&
           network_active_.load(std::memory_order_acquire)) {
        const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(
            deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) return 0;
        const auto slice = std::min(remaining, std::chrono::microseconds(100000));
        int result = 0;
#ifdef DINERO_TEST_BUILD
        if (test_outbound_connect_poll_) {
            result = test_outbound_connect_poll_(
                socket_fd, std::chrono::duration_cast<std::chrono::milliseconds>(slice));
        } else
#endif
        {
            fd_set write_fds;
            FD_ZERO(&write_fds);
            FD_SET(socket_fd, &write_fds);
            struct timeval timeout;
            timeout.tv_sec = static_cast<long>(slice.count() / 1000000);
            timeout.tv_usec = static_cast<long>(slice.count() % 1000000);
            result = select(socket_fd + 1, nullptr, &write_fds, nullptr, &timeout);
        }
        if (result != 0) return result;
    }
    return -1;
}

int P2PManager::create_client_socket(const std::string& address, uint16_t port) {
    if (shutdown_requested_.load(std::memory_order_acquire) ||
        !network_active_.load(std::memory_order_acquire)) return -1;
    if (IsOnionAddress(address)) {
        std::string proxy_host;
        uint16_t proxy_port = 0;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            proxy_host = onion_proxy_host_;
            proxy_port = onion_proxy_port_;
        }
        if (proxy_host.empty() || proxy_port == 0) {
            std::cerr << "[P2P] Refusing to dial onion peer without SOCKS5 proxy: "
                      << address << ":" << port << std::endl;
            return -1;
        }
        return create_socks5_client_socket(proxy_host, proxy_port, address, port);
    }

    std::string numeric_address = address;
    struct in_addr numeric_ipv4 {};
    struct in6_addr numeric_ipv6 {};
    // IPv6 literals (addrman, gossip, config) dial as-is; hostnames still
    // resolve to IPv4 (every seed and DNS seed is v4 today).
    const bool v6 = inet_pton(AF_INET6, address.c_str(), &numeric_ipv6) == 1;
    if (!v6 && inet_pton(AF_INET, address.c_str(), &numeric_ipv4) != 1) {
        const auto resolved = resolve_ipv4_for_dial(address);
        if (!resolved) return -1;
        numeric_address = *resolved;
    }
    if (shutdown_requested_.load(std::memory_order_acquire) ||
        !network_active_.load(std::memory_order_acquire)) return -1;

    int socket_fd = socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
    if (socket_fd < 0) {
        return -1;
    }

    // #295: keep outbound peer sockets out of spawned children too.
    compat_set_cloexec(socket_fd);

    // ✅ TCP KEEPALIVE: Keep sockets alive through NAT/firewalls
    set_socket_keepalive(socket_fd);

    // A blocking connect would bypass both the timeout and stop cancellation.
    if (!SetSocketNonblockingMode(socket_fd, true)) {
        close_socket(socket_fd);
        return -1;
    }
    
    struct sockaddr_storage server_addr {};
    socklen_t server_len = 0;
    if (v6) {
        auto* sa6 = reinterpret_cast<struct sockaddr_in6*>(&server_addr);
        sa6->sin6_family = AF_INET6;
        sa6->sin6_port = htons(port);
        sa6->sin6_addr = numeric_ipv6;
        server_len = sizeof(struct sockaddr_in6);
    } else {
        auto* sa4 = reinterpret_cast<struct sockaddr_in*>(&server_addr);
        sa4->sin_family = AF_INET;
        sa4->sin_port = htons(port);
        if (inet_pton(AF_INET, numeric_address.c_str(), &sa4->sin_addr) != 1) {
            close_socket(socket_fd);
            return -1;
        }
        server_len = sizeof(struct sockaddr_in);
    }

    // Non-blocking connect
    int result = connect(socket_fd, (struct sockaddr*)&server_addr, server_len);
    if (result < 0) {
        #ifdef _WIN32
            if (WSAGetLastError() != WSAEWOULDBLOCK) {
                close_socket(socket_fd);
                return -1;
            }
        #else
            if (errno != EINPROGRESS) {
                close_socket(socket_fd);
                return -1;
            }
        #endif
        
        // Wait for connection with 5 second timeout
        result = wait_for_outbound_connect(socket_fd);
        if (result <= 0) {
            if (!shutdown_requested_.load(std::memory_order_acquire) &&
                network_active_.load(std::memory_order_acquire)) {
                std::cerr << "Connection timeout to " << address << ":" << port << std::endl;
            }
            close_socket(socket_fd);
            return -1;
        }

        if (shutdown_requested_.load(std::memory_order_acquire) ||
            !network_active_.load(std::memory_order_acquire)) {
            close_socket(socket_fd);
            return -1;
        }
        
        // Check if connection succeeded
        int error = 0;
        socklen_t len = sizeof(error);
        if (getsockopt(socket_fd, SOL_SOCKET, SO_ERROR, (char*)&error, &len) < 0 || error != 0) {
            close_socket(socket_fd);
            return -1;
        }
    }
    
    // The peer handler expects a blocking socket. Do not hand it an
    // accidentally nonblocking descriptor if this mode change fails.
    if (!SetSocketNonblockingMode(socket_fd, false)) {
        close_socket(socket_fd);
        return -1;
    }

    if (shutdown_requested_.load(std::memory_order_acquire) ||
        !network_active_.load(std::memory_order_acquire)) {
        close_socket(socket_fd);
        return -1;
    }
    
    return socket_fd;
}

bool P2PManager::socks5_transfer_all(
    int socket_fd, uint8_t* data, size_t len, bool sending,
    std::chrono::steady_clock::time_point deadline) {
    size_t offset = 0;
    while (offset < len) {
        if (shutdown_requested_.load(std::memory_order_acquire) ||
            !network_active_.load(std::memory_order_acquire)) return false;
        const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(
            deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) return false;
        const auto slice = std::min(remaining, std::chrono::microseconds(100000));
        struct timeval timeout;
        timeout.tv_sec = static_cast<long>(slice.count() / 1000000);
        timeout.tv_usec = static_cast<long>(slice.count() % 1000000);
        fd_set ready;
        FD_ZERO(&ready);
        FD_SET(socket_fd, &ready);
        const int selected = sending
            ? select(socket_fd + 1, nullptr, &ready, nullptr, &timeout)
            : select(socket_fd + 1, &ready, nullptr, nullptr, &timeout);
        if (selected < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEINTR) continue;
#else
            if (errno == EINTR) continue;
#endif
            return false;
        }
        if (selected == 0) continue;
#ifdef _WIN32
        const int transferred = sending
            ? send(socket_fd, reinterpret_cast<const char*>(data + offset),
                   static_cast<int>(len - offset), 0)
            : recv(socket_fd, reinterpret_cast<char*>(data + offset),
                   static_cast<int>(len - offset), 0);
        if (transferred < 0) {
            const int error = WSAGetLastError();
            if (error == WSAEWOULDBLOCK || error == WSAEINTR) continue;
            return false;
        }
#else
        const ssize_t transferred = sending
            ? send(socket_fd, data + offset, len - offset, MSG_NOSIGNAL)
            : recv(socket_fd, data + offset, len - offset, 0);
        if (transferred < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            return false;
        }
#endif
        if (transferred == 0) return false;
        offset += static_cast<size_t>(transferred);
    }
    return true;
}

int P2PManager::create_socks5_client_socket(const std::string& proxy_host,
                                            uint16_t proxy_port,
                                            const std::string& target_host,
                                            uint16_t target_port) {
    if (target_host.empty() || target_host.size() > 255 || target_port == 0) {
        return -1;
    }
    if (IsOnionAddress(proxy_host)) {
        std::cerr << "[P2P] Onion proxy itself cannot be an onion address: "
                  << proxy_host << ":" << proxy_port << std::endl;
        return -1;
    }

    const int socket_fd = create_client_socket(proxy_host, proxy_port);
    if (socket_fd < 0) {
        std::cerr << "[P2P] SOCKS5 proxy connection failed: "
                  << proxy_host << ":" << proxy_port << std::endl;
        return -1;
    }

    if (!SetSocketNonblockingMode(socket_fd, true)) {
        close_socket(socket_fd);
        return -1;
    }
    // One absolute budget covers the entire proxy greeting and CONNECT reply.
    // Each select slice is at most 100ms so stop/setnetworkactive interrupts it.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);

    uint8_t greeting[] = {0x05, 0x01, 0x00};  // SOCKS5, one method, no auth.
    uint8_t greeting_reply[2] = {};
    if (!socks5_transfer_all(socket_fd, greeting, sizeof(greeting), true, deadline) ||
        !socks5_transfer_all(socket_fd, greeting_reply, sizeof(greeting_reply), false, deadline) ||
        greeting_reply[0] != 0x05 || greeting_reply[1] != 0x00) {
        std::cerr << "[P2P] SOCKS5 proxy rejected no-auth handshake for "
                  << target_host << ":" << target_port << std::endl;
        close_socket(socket_fd);
        return -1;
    }

    std::vector<uint8_t> request;
    request.reserve(7 + target_host.size());
    request.push_back(0x05);  // version
    request.push_back(0x01);  // CONNECT
    request.push_back(0x00);  // reserved
    request.push_back(0x03);  // domain name; lets Tor resolve .onion internally.
    request.push_back(static_cast<uint8_t>(target_host.size()));
    request.insert(request.end(), target_host.begin(), target_host.end());
    request.push_back(static_cast<uint8_t>((target_port >> 8) & 0xff));
    request.push_back(static_cast<uint8_t>(target_port & 0xff));

    uint8_t reply_header[4] = {};
    if (!socks5_transfer_all(socket_fd, request.data(), request.size(), true, deadline) ||
        !socks5_transfer_all(socket_fd, reply_header, sizeof(reply_header), false, deadline) ||
        reply_header[0] != 0x05 || reply_header[1] != 0x00) {
        std::cerr << "[P2P] SOCKS5 CONNECT failed for "
                  << target_host << ":" << target_port;
        if (reply_header[0] == 0x05) {
            std::cerr << " (reply=" << static_cast<int>(reply_header[1]) << ")";
        }
        std::cerr << std::endl;
        close_socket(socket_fd);
        return -1;
    }

    size_t bind_len = 0;
    if (reply_header[3] == 0x01) {
        bind_len = 4;       // IPv4
    } else if (reply_header[3] == 0x03) {
        uint8_t domain_len = 0;
        if (!socks5_transfer_all(socket_fd, &domain_len, 1, false, deadline)) {
            close_socket(socket_fd);
            return -1;
        }
        bind_len = domain_len;
    } else if (reply_header[3] == 0x04) {
        bind_len = 16;      // IPv6
    } else {
        close_socket(socket_fd);
        return -1;
    }

    std::array<uint8_t, 256> discard {};
    if (bind_len > discard.size() ||
        !socks5_transfer_all(socket_fd, discard.data(), bind_len, false, deadline) ||
        !socks5_transfer_all(socket_fd, discard.data(), 2, false, deadline)) {
        close_socket(socket_fd);
        return -1;
    }

    if (!SetSocketNonblockingMode(socket_fd, false) ||
        shutdown_requested_.load(std::memory_order_acquire) ||
        !network_active_.load(std::memory_order_acquire)) {
        close_socket(socket_fd);
        return -1;
    }
    std::cout << "[P2P] Connected to onion peer via SOCKS5 proxy: "
              << target_host << ":" << target_port << std::endl;
    return socket_fd;
}

void P2PManager::close_socket(int socket_fd) {
#ifdef _WIN32
    closesocket(socket_fd);
#else
    close(socket_fd);
#endif
}

std::shared_ptr<const int> P2PManager::own_socket(int socket_fd) {
    return std::shared_ptr<const int>(new int(socket_fd), [this](const int* fd) {
        erase_socket_sender(*fd);  // before the number can be used again
        close_socket(*fd);
        delete fd;
    });
}

void P2PManager::set_socket_nonblocking(int socket_fd) {
#ifdef _WIN32
    unsigned long mode = 1;
    ioctlsocket(socket_fd, FIONBIO, &mode);
#else
    int flags = fcntl(socket_fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(socket_fd, F_SETFL, flags | O_NONBLOCK);
    }
#endif
}

// A peer connection with no application-level idle-timeout of its own relies
// entirely on TCP keepalive to notice a silently-dead remote (network drop,
// sleep/wake, crash without FIN/RST) — receive_message()'s select() loop just
// keeps timing out and retrying forever otherwise. Without this, a dead
// connection is only reaped once the OS's own default keepalive interval
// elapses (~2+ hours on Linux), and if that peer happened to own the single
// HeaderSync in-flight request, header sync stays wedged for the whole
// window. Aggressive custom timing here bounds detection to ~150s instead.
void P2PManager::set_socket_keepalive(int socket_fd) {
    int keepalive = 1;
    if (setsockopt(socket_fd, SOL_SOCKET, SO_KEEPALIVE, (char*)&keepalive, sizeof(keepalive)) < 0) {
        std::cerr << "setsockopt(SO_KEEPALIVE) failed: " << strerror(errno) << std::endl;
    }
#ifdef __linux__
    // Send keepalive probes after 60s idle, every 30s, 3 probes max.
    int keepidle = 60;
    int keepintvl = 30;
    int keepcnt = 3;
    setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPIDLE, &keepidle, sizeof(keepidle));
    setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepintvl, sizeof(keepintvl));
    setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPCNT, &keepcnt, sizeof(keepcnt));
#endif
}

void P2PManager::outbox_loop() {
    std::cout << "[P2P] Async outbox thread started" << std::endl;
    
    while (!shutdown_requested_) {
        OutMsg msg;
        
        // Wait for a message whose turn it is. Those for a peer that takes
        // nothing now are tried again later and hold up no others.
        {
            std::unique_lock<std::mutex> lock(outbox_mutex_);
            const auto now = std::chrono::steady_clock::now();
            const auto next = std::find_if(outbox_queue_.begin(), outbox_queue_.end(),
                [now](const OutMsg& waiting) { return waiting.next_try <= now; });
            if (next == outbox_queue_.end()) {
                outbox_cv_.wait_for(lock, std::chrono::milliseconds(outbox_queue_.empty() ? 100 : 10));
                continue;
            }
            msg = std::move(*next);
            outbox_queue_.erase(next);
        }
        
        // Recheck queued traffic at dispatch, not only when enqueued.
        if (!enforce_release_compatibility(msg.peer_id)) continue;

        // Find peer + classify as direct or relay-virtual.
        // Relay-virtual peers have no real TCP socket_fd; they route bytes
        // through QuicSession::EnqueueOutgoingStream instead.
        std::shared_ptr<PeerInfo> peer_ptr;
        bool is_relay_virtual = false;
        int socket_fd = -1;
        std::shared_ptr<const int> socket;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            auto it = connected_peers_.find(msg.peer_id);
            if (it != connected_peers_.end() && it->second->is_connected &&
                it->second == msg.peer.lock()) {
                peer_ptr = use_address(it->second);
                is_relay_virtual = peer_ptr->uses_quic_stream();
                if (!is_relay_virtual) {
                    socket_fd = peer_ptr->socket_fd;
                    socket = peer_ptr->socket;
                }
            }
        }

        if (!peer_ptr) {
            // Peer disconnected, drop message
            continue;
        }

        if (is_relay_virtual) {
            // Route through QuicSession outgoing stream (non-blocking enqueue).
            // The session thread encrypts and ships via OutboundWriter →
            // send_relay_payload_to_virtual_peer → RELAY_DATA on the relay
            // socket. Bypasses the TCP socket_fd path entirely.
            if (peer_ptr->relay_quic_session &&
                peer_ptr->relay_quic_session->active() &&
                peer_ptr->relay_quic_session->handshake_ready()) {
                const auto framed = FrameRelayQuicStreamPayload(*msg.data);
                peer_ptr->relay_quic_session->EnqueueOutgoingStream(framed, false);
                std::lock_guard<std::mutex> lock(peers_mutex_);
                peer_ptr->bytes_sent += msg.data->size();
            }
            // Whether or not the relay-virtual send succeeded, the broadcast
            // message is consumed (no socket-level partial sends or backoff
            // mechanism applies to QUIC-stream enqueues).
            continue;
        }

        if (socket_fd < 0) {
            // Direct peer without a valid socket — drop.
            continue;
        }
        
        auto step = SendStep::Blocked;
        bool stalled = false;
        size_t bytes = 0;
        {
            const auto sender = get_socket_sender(socket_fd);
            // Another thread may be sending to this peer, and may have to wait
            // for it. This one does not.
            std::unique_lock<std::mutex> send_lock(sender->mutex, std::try_to_lock);
            if (send_lock) {
                do {
                    // First what was begun, then this message.
                    if (!sender->message) sender->message = std::move(msg.data);
                    step = sender->message ? send_some(socket_fd, *sender, bytes) : SendStep::Sent;
                } while (step == SendStep::Sent && msg.data);
                stalled = step == SendStep::Blocked &&
                    std::chrono::steady_clock::now() - *sender->blocked_since >= send_timeout_;
            }
        }
        if (bytes > 0) {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            peer_ptr->bytes_sent += bytes;
        }

        if (step == SendStep::Failed) {
            std::cerr << "[P2P] Send error to peer " << msg.peer_id << ": " << strerror(errno) << std::endl;
            cleanup_peer(msg.peer_id);
        } else if (stalled) {
            std::cerr << "[P2P] Peer " << msg.peer_id << " stalled on send (disconnecting)" << std::endl;
            cleanup_peer(msg.peer_id);
        } else if (step == SendStep::Blocked) {
            const auto now = std::chrono::steady_clock::now();
            // One that was begun is not dropped: the rest of it has to follow.
            if (msg.data && now - msg.queued_at >= outbox_max_wait_) continue;
            msg.tries = bytes > 0 ? 1 : std::min(msg.tries + 1, 10);
            msg.next_try = now + std::chrono::milliseconds(10 * msg.tries);
            std::lock_guard<std::mutex> lock(outbox_mutex_);
            outbox_queue_.push_back(std::move(msg));
        }
    }

    std::cout << "[P2P] Async outbox thread stopped" << std::endl;
}

// ============================================================================
// PHASE C: Persistent Peer Database & Adaptive Keepalive
// ============================================================================

// Phase C (v8 peer discovery): file format constants.
// Header line lets future readers detect/migrate format changes
// without crashing on unknown trailing fields. Loaders skip any line
// starting with '#'.
namespace {
constexpr const char* PEERS_FILE_HEADER = "# DINERO_PEERS_V1";
constexpr size_t PEERS_FILE_MAX_ENTRIES = 5000;  // Bitcoin Core uses ~5000 (new+tried buckets)
constexpr const char* RELAY_HINTS_FILE_HEADER = "# DINERO_RELAY_HINTS_V1";

std::string BytesToHex(const std::vector<uint8_t>& bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t byte : bytes) {
        out.push_back(kHex[byte >> 4]);
        out.push_back(kHex[byte & 0x0f]);
    }
    return out;
}

bool HexToBytes(const std::string& hex, std::vector<uint8_t>* out) {
    if (!out || hex.empty() || (hex.size() & 1U) != 0) return false;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<uint8_t> decoded;
    decoded.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = nibble(hex[i]);
        const int lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        decoded.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    *out = std::move(decoded);
    return true;
}
}  // namespace

bool P2PManager::write_peers_file_atomic(const std::string& peers_file_path,
                                          const std::string& content, bool owner_only) {
    // Multiple save triggers exist (periodic maintenance, peer events and
    // shutdown). They all use the same .tmp name, so serialize the complete
    // write/flush/replace transaction rather than merely individual streams.
    std::lock_guard<std::mutex> save_lock(peers_file_mutex_);
    // Atomic-write pattern: write to peers.dat.tmp, then rename in place.
    // Rename is atomic at the filesystem layer on POSIX (rename(2)) and
    // semi-atomic on Windows (MoveFileEx with MOVEFILE_REPLACE_EXISTING).
    // Either way, mid-write crashes leave the prior peers.dat intact —
    // the half-written .tmp is collateral but never observable as
    // peers.dat.
    //
    // On POSIX we additionally fsync() the temp file before rename for
    // power-loss durability (the data is guaranteed on disk before the
    // rename commits). On Windows this fsync step is best-effort via
    // FlushFileBuffers and skipped here; atomicity at the FS layer is
    // sufficient for the integrity invariant.
    const std::string tmp_path = peers_file_path + ".tmp";

    {
        std::ofstream tmp(tmp_path, std::ios::binary | std::ios::trunc);
        if (!tmp.is_open()) {
            std::cerr << "[P2P] Failed to open " << tmp_path
                      << " for atomic peers save" << std::endl;
            return false;
        }
#ifndef _WIN32
        if (owner_only && ::chmod(tmp_path.c_str(), S_IRUSR | S_IWUSR) != 0) {
            tmp.close();
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
            std::cerr << "[P2P] Could not secure local peer history" << std::endl;
            return false;
        }
#else
        (void)owner_only;  // The data directory's ACL applies.
#endif
        tmp.write(content.data(), static_cast<std::streamsize>(content.size()));
        tmp.flush();
        if (!tmp) {
            std::cerr << "[P2P] write() failed for " << tmp_path << std::endl;
            tmp.close();
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
        // ofstream destructor closes the fd.
    }

#ifndef _WIN32
    // POSIX best-effort fsync. Open the path read-only just to call
    // fsync on the fd; ofstream's underlying fd isn't reachable from
    // the std API. This second open is cheap (path is in dentry cache).
    int fd = ::open(tmp_path.c_str(), O_RDONLY);
    if (fd >= 0) {
        if (::fsync(fd) < 0) {
            std::cerr << "[P2P] fsync() warning for " << tmp_path << ": "
                      << strerror(errno) << std::endl;
        }
        ::close(fd);
    }
#endif

    std::error_code ec;
#ifdef _WIN32
    // std::filesystem::rename does not portably replace an existing file on
    // Windows. peers.dat normally exists after the first save, so subsequent
    // shutdowns could silently retain stale peers forever. MoveFileEx supplies
    // the replace-existing and write-through semantics required here.
    const std::wstring tmp_path_w = std::filesystem::path(tmp_path).wstring();
    const std::wstring peers_file_path_w =
        std::filesystem::path(peers_file_path).wstring();
    DWORD move_error = ERROR_SUCCESS;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        if (::MoveFileExW(tmp_path_w.c_str(), peers_file_path_w.c_str(),
                          MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            move_error = ERROR_SUCCESS;
            break;
        }
        move_error = ::GetLastError();
        if ((move_error != ERROR_SHARING_VIOLATION &&
             move_error != ERROR_LOCK_VIOLATION) || attempt == 2) {
            break;
        }
        ::Sleep(25U * (attempt + 1));
    }
    if (move_error != ERROR_SUCCESS) {
        ec = std::error_code(static_cast<int>(move_error), std::system_category());
    }
#else
    std::filesystem::rename(tmp_path, peers_file_path, ec);
    if (!ec) {
        // Make the directory entry durable too. fsync(temp) protects contents;
        // fsync(parent) protects the rename across sudden power loss.
        const auto parent = std::filesystem::path(peers_file_path).parent_path();
        const std::string parent_path = parent.empty() ? "." : parent.string();
        const int dir_fd = ::open(parent_path.c_str(), O_RDONLY);
        if (dir_fd >= 0) {
            if (::fsync(dir_fd) < 0) {
                std::cerr << "[P2P] directory fsync() warning for "
                          << parent_path << ": " << strerror(errno) << std::endl;
            }
            ::close(dir_fd);
        }
    }
#endif
    if (ec) {
        std::cerr << "[P2P] rename() failed: " << tmp_path << " -> "
                  << peers_file_path << ": " << ec.message() << std::endl;
        std::filesystem::remove(tmp_path, ec);
        return false;
    }
    return true;
}

void P2PManager::load_peers(const std::string& peers_file_path) {
    peers_file_path_ = peers_file_path;

    std::ifstream file(peers_file_path);
    if (!file.is_open()) {
        std::cout << "[P2P] No peers.dat found - starting fresh" << std::endl;
        return;
    }

    std::string line;
    int loaded = 0;
    int skipped = 0;
    while (std::getline(file, line)) {
        // Skip blank lines and comment/header lines (the PEERS_FILE_HEADER
        // sentinel lives in this comment space — older builds without
        // header support silently skipped # lines too, so the format is
        // forward-compatible by construction).
        if (line.empty() || line[0] == '#') continue;

        std::istringstream iss(line);
        std::string addr;
        uint16_t port = 0;
        int64_t last_seen = 0;

        if (iss >> addr >> port >> last_seen) {
            // Skip stale entries with ephemeral ports (not real listening ports)
            if (!IsPeerServicePort(port, listen_port_)) {
                skipped++;
                continue;
            }
            if (remember_peer_address(addr, port, "peers.dat")) {
                loaded++;
            } else {
                skipped++;
            }
        } else {
            skipped++;
        }
    }

    // A copied peers.dat carries contacts only. A separate, local history
    // may promote existing contacts within the ordinary tried pool limits.
    if (address_manager_) {
        const std::string path = peers_file_path + ".history";
        std::error_code ec;
        if (std::filesystem::is_regular_file(path, ec) &&
            std::filesystem::file_size(path, ec) <= 1024 * 1024 && !ec) {
            std::ifstream history(path);
            if (history) address_manager_->restoreLocalHistory(history);
        }
    }

    std::cout << "[P2P] Loaded " << loaded << " peers from " << peers_file_path
              << (skipped > 0 ? " (" + std::to_string(skipped) + " entries skipped)" : "")
              << std::endl;
}

void P2PManager::save_peers(const std::string& peers_file_path) {
    std::ostringstream buf;
    buf << PEERS_FILE_HEADER << "\n";

    size_t total = 0;
    {
        std::lock_guard<std::mutex> lock(peers_mutex_);
        for (const auto& pair : connected_peers_) {
            if (total >= PEERS_FILE_MAX_ENTRIES) break;
            const auto& peer = pair.second;
            buf << peer->address << " " << peer->port << " "
                << peer->last_seen_unix << "\n";
            ++total;
        }
    }

    write_peers_file_atomic(peers_file_path, buf.str());
    std::cout << "[P2P] Saved " << total << " peers to " << peers_file_path << std::endl;
}

void P2PManager::save_peers_with_seeds(const std::string& peers_file_path, bool save_history) {
    std::ostringstream buf;
    buf << PEERS_FILE_HEADER << "\n";

    auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::unordered_set<std::string> written;
    std::vector<std::pair<std::string, std::chrono::system_clock::time_point>> active;
    size_t total = 0;

    {
        std::lock_guard<std::mutex> lock(peers_mutex_);

        // Mandatory anchors are written first and unconditionally. They are
        // authoritative because they came from the compiled anchor set, not
        // because they appear in peers.dat; load_peers() still imports every
        // record as an ordinary learned address. This guarantees that even a
        // node whose anchors are temporarily offline retains all recovery
        // endpoints on disk without granting protection to arbitrary records.
        for (const auto& anchor : anchor_nodes_) {
            if (total >= PEERS_FILE_MAX_ENTRIES) break;
            const std::string key =
                dinero::network::FormatEndpoint(anchor.first, anchor.second);
            if (written.insert(key).second) {
                buf << anchor.first << " " << anchor.second << " " << now << "\n";
                ++total;
            }
        }

        // Save only outbound peers (we know their real listening port).
        // Inbound peers have ephemeral source ports that can't be connected to.
        for (const auto& pair : connected_peers_) {
            if (total >= PEERS_FILE_MAX_ENTRIES) break;
            const auto& peer = pair.second;
            if (!peer->is_outbound) continue;
            std::string key = dinero::network::FormatEndpoint(peer->address, peer->port);
            if (save_history && peer->is_connected && !peer->is_feeler && !peer->is_home_peer() &&
                peer->release_handshake_complete.load(std::memory_order_acquire)) {
                active.emplace_back(key, peer->last_message_at);
            }
            if (written.insert(key).second) {
                buf << peer->address << " " << peer->port << " "
                    << (peer->last_seen_unix > 0 ? peer->last_seen_unix : now) << "\n";
                ++total;
            }
        }

        // Persist learned peers separately from configured bootstrap seeds.
        // Keeping these populations distinct is required by the dynamic peer
        // governor: a gossiped community node must not become a protected
        // configured seed merely because it survived a restart.
        for (const auto& seed : discovered_nodes_) {
            if (total >= PEERS_FILE_MAX_ENTRIES) break;
            // Preserve the accepted address bytes. DNS here could block
            // shutdown under peers_mutex_ and could reinterpret a peer's
            // advertised address during persistence.
            const std::string key = dinero::network::FormatEndpoint(seed.first, seed.second);
            if (written.count(key) == 0) {
                buf << seed.first << " " << seed.second << " " << now << "\n";
                written.insert(key);
                ++total;
            }
        }
    }

    write_peers_file_atomic(peers_file_path, buf.str());
    // Only periodic and shutdown saves flush local observations. Receiving
    // addresses must not trigger extra writes or alter another peer's rating.
    if (address_manager_ && save_history) {
        // Never nest the address manager lock inside the peer list lock.
        for (const auto& [key, last_message] : active) {
            address_manager_->recordConnectedActivity(key, last_message);
        }
        write_peers_file_atomic(peers_file_path + ".history",
                                address_manager_->localHistory(), /*owner_only=*/true);
    }
    std::cout << "[P2P] Saved " << total
              << " peers (bootstrap + connected + discovered) to "
              << peers_file_path << std::endl;
}

void P2PManager::load_relay_hints(const std::string& relay_hints_file_path) {
    relay_hints_file_path_ = relay_hints_file_path;
    std::ifstream file(relay_hints_file_path);
    if (!file.is_open()) {
        std::cout << "[P2P] No relay_hints.dat found - starting fresh" << std::endl;
        return;
    }

    const auto now_system = clock_->SystemNow();
    const auto now_steady = clock_->SteadyNow();
    const auto ttl_seconds =
        std::chrono::duration_cast<std::chrono::seconds>(kHintTtl).count();
    size_t loaded = 0;
    size_t skipped = 0;
    std::unordered_map<std::string, std::vector<RelayHintRecord>> restored;
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream input(line);
        std::string target_hex;
        unsigned int net_value = 0;
        std::string address_hex;
        unsigned int port_value = 0;
        int64_t learned_unix = 0;
        int failures = 0;
        if (!(input >> target_hex >> net_value >> address_hex >> port_value >>
              learned_unix >> failures) ||
            target_hex.size() != 40 || port_value == 0 || port_value > 65535 ||
            failures < 0 || failures >= kHintMaxFailures) {
            ++skipped;
            continue;
        }

        const auto learned_system = std::chrono::system_clock::time_point{
            std::chrono::seconds{learned_unix}};
        auto age = now_system - learned_system;
        if (age < std::chrono::system_clock::duration::zero()) {
            age = std::chrono::system_clock::duration::zero();
        }
        if (std::chrono::duration_cast<std::chrono::seconds>(age).count() >=
            ttl_seconds) {
            ++skipped;
            continue;
        }

        RelayHintRecord record;
        record.net = static_cast<dinero::p2p::NetworkType>(net_value);
        size_t expected_length = 0;
        if (!HexToBytes(address_hex, &record.relay_addr) ||
            !dinero::p2p::NetworkTypeExpectedLength(record.net, &expected_length) ||
            record.relay_addr.size() != expected_length) {
            ++skipped;
            continue;
        }
        record.relay_port = static_cast<uint16_t>(port_value);
        std::string v2_hex;
        std::vector<uint8_t> v2_bytes;
        if (input >> v2_hex && HexToBytes(v2_hex, &v2_bytes)) {
            const auto h = dinero::p2p::VerifyHint(
                v2_bytes, static_cast<uint32_t>(std::chrono::system_clock::to_time_t(now_system)),
                dialback_private_targets_.load());
            if (h && NodeIdHex(h->node_id) == target_hex && h->relay_net == record.net &&
                h->relay_addr == record.relay_addr && h->relay_port == record.relay_port) {
                record.v2_payload = std::move(v2_bytes);
                record.v2_expiry = h->expiry;
            }
        }
        record.learned_at = now_steady -
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(age);
        record.consecutive_dial_failures = failures;
        auto& bucket = restored[target_hex];
        if (bucket.size() >= kMaxHintsPerTarget) {
            ++skipped;
            continue;
        }
        bucket.push_back(std::move(record));
        ++loaded;
    }

    {
        std::lock_guard<std::mutex> lock(relay_hints_mutex_);
        relay_hints_by_target_ = std::move(restored);
    }
    relay_hints_dirty_.store(false, std::memory_order_release);
    std::cout << "[P2P] Loaded " << loaded << " durable relay hint(s) from "
              << relay_hints_file_path
              << (skipped ? " (" + std::to_string(skipped) + " stale/invalid skipped)" : "")
              << std::endl;
}

void P2PManager::save_relay_hints(const std::string& relay_hints_file_path) {
    // Clear before taking the snapshot. A concurrent ingest after this point
    // sets dirty=true again and will trigger another save; clearing at the end
    // would lose that notification.
    relay_hints_dirty_.store(false, std::memory_order_release);
    const auto now_system = clock_->SystemNow();
    const auto now_steady = clock_->SteadyNow();
    std::ostringstream output;
    output << RELAY_HINTS_FILE_HEADER << "\n";
    size_t saved = 0;
    {
        std::lock_guard<std::mutex> lock(relay_hints_mutex_);
        for (const auto& [target_hex, records] : relay_hints_by_target_) {
            for (const auto& record : records) {
                if (now_steady - record.learned_at >= kHintTtl ||
                    record.consecutive_dial_failures >= kHintMaxFailures) {
                    continue;
                }
                const auto learned_system = now_system -
                    std::chrono::duration_cast<std::chrono::system_clock::duration>(
                        now_steady - record.learned_at);
                const auto learned_unix =
                    std::chrono::duration_cast<std::chrono::seconds>(
                        learned_system.time_since_epoch()).count();
                output << target_hex << ' '
                       << static_cast<unsigned int>(record.net) << ' '
                       << BytesToHex(record.relay_addr) << ' '
                       << record.relay_port << ' ' << learned_unix << ' '
                       << record.consecutive_dial_failures;
                // relayhn2: the target's signed hint, re-verified on load.
                if (!record.v2_payload.empty()) output << ' ' << BytesToHex(record.v2_payload);
                output << '\n';
                ++saved;
            }
        }
    }
    write_peers_file_atomic(relay_hints_file_path, output.str());
    std::cout << "[P2P] Saved " << saved << " durable relay hint(s) to "
              << relay_hints_file_path << std::endl;
}

void P2PManager::mark_peer_seen(const std::string& peer_address) {
    std::lock_guard<std::mutex> lock(peers_mutex_);
    auto it = connected_peers_.find(peer_address);
    if (it != connected_peers_.end()) {
        it->second->last_seen_unix = std::chrono::system_clock::to_time_t(
            std::chrono::system_clock::now());
    }
}

P2PManager::IdlePeerAction P2PManager::classify_idle_peer(
    bool is_connected,
    bool is_relay_virtual,
    bool is_outbound,
    std::chrono::system_clock::time_point last_message_at,
    std::chrono::system_clock::time_point now,
    std::chrono::seconds idle_timeout) {
    if (!is_connected) return IdlePeerAction::kKeep;

    // Exclusive boundary: idle == idle_timeout exactly is retained; the peer
    // must be STRICTLY past the threshold to be reaped. last_message_at
    // refreshes on ANY received message (p2p_manager.cpp receive path), so a
    // single PONG resets this window.
    const auto idle = now - last_message_at;
    if (idle <= idle_timeout) return IdlePeerAction::kKeep;

    if (is_relay_virtual) return IdlePeerAction::kReapRelayZombie;
    if (!is_outbound) return IdlePeerAction::kReapDirectInbound;

    // Silent direct OUTBOUND peers are deliberately exempt under current
    // policy: we selected them (addrman quality), and reaping would just
    // redial the same address. If outbound liveness becomes a problem it
    // should get its own policy — widening this reap silently is how a
    // network partitions itself.
    return IdlePeerAction::kKeep;
}

void P2PManager::keepalive_loop() {
    std::cout << "[P2P] Keepalive thread started (30s PING interval)" << std::endl;

    // Phase C (v8 peer discovery): periodic peers.dat save cadence.
    // Without periodic save, last_seen_unix updates accumulated during
    // an uptime are lost on ungraceful exit. 10 ticks × 30s = 5 minutes
    // is the same order as Bitcoin Core's DUMP_PEERS_INTERVAL (15 min);
    // shorter here because Dinero's peer churn is higher per fewer
    // operators in the early network.
    constexpr int save_every_n_ticks = 10;
    int ticks_since_save = 0;
    uint64_t prev_relay_drops_total = 0;

    while (!shutdown_requested_) {
        // Dial-back verification of our own addresses (30 s cadence).
        run_reachability_tick();
        if (network_active_.load(std::memory_order_acquire)) ServiceDiscoveryTick();
        // Ring 3 Phase 4e: TS3 Fix - Interruptible wait instead of sleep_for
        // Allows immediate wakeup on shutdown, fixing TS3.1 and TS3.4 violations
        // 30 s keepalive cadence, but RELAY_CONNECT timeouts are swept every
        // 2 s so the 10 s timeout fires within 12 s.
        for (int slice = 0; slice < 15 && !shutdown_requested_; ++slice) {
            {
                std::unique_lock<std::mutex> lock(keepalive_mutex_);
                keepalive_cv_.wait_for(lock, kRelayConnectSweepPeriod,
                    [this]{ return shutdown_requested_.load(); });
            }
            SweepRelayConnectTimeouts();
        }

        if (shutdown_requested_) break;
        if (!network_active_.load(std::memory_order_acquire)) {
            continue;
        }

        sweep_release_compatibility();

        // NAT Phase C3 slice 3: piggyback circuit sweep on the 30s
        // keepalive tick. O(25) work; sweeps idle circuits + lets the
        // relay registry reap expired registrations.
        SweepIdleCircuits();
        PunchTick();  // offers to relayed peers we initiate for; punch_loop drives the rest
        relay_registry_.Sweep();
        SweepRelayHintsCache();
        MaybeReSendRelayHints();
        if (relay_hints_dirty_.load(std::memory_order_acquire) &&
            !relay_hints_file_path_.empty()) {
            save_relay_hints(relay_hints_file_path_);
        }
        // NAT Phase C3 slice 4a: refresh outbound RELAY_REGISTER on
        // peers we've designated as our relays. No-op most ticks (1h
        // refresh cadence vs 30s wake-up); only fires for is_our_relay
        // peers whose last register is older than the refresh interval.
        RefreshRelayRegistrations();
        RelayRegistrationTick();
        SignedRelayHintsTick(/*force=*/false);
        // NAT traversal: keep relay registrations topped up when this
        // node has no confirmed inbound path. No-op when relays are
        // operator-configured or the MainnetRelayReady() gate is closed.
        MaybeAutoRegisterWithRelays();
        // (RELAY_CONNECT timeouts are swept every 2 s in the wait above.)
        // NAT: refresh the cached relay auto-suspend flag, and surface
        // relay bandwidth-cap drops to the operator when new ones occur.
        RecomputeRelayBehindThrottle();
        save_relay_quota(/*force=*/false);
        {
            const uint64_t relay_drops_total =
                relay_drops_circuit_.load(std::memory_order_relaxed) +
                relay_drops_global_.load(std::memory_order_relaxed) +
                relay_drops_quota_.load(std::memory_order_relaxed) +
                relay_drops_behind_.load(std::memory_order_relaxed);
            if (relay_drops_total > prev_relay_drops_total) {
                std::cout << "[P2P] relay bandwidth-cap drops — circuit="
                          << relay_drops_circuit_.load(std::memory_order_relaxed)
                          << " global="
                          << relay_drops_global_.load(std::memory_order_relaxed)
                          << " quota="
                          << relay_drops_quota_.load(std::memory_order_relaxed)
                          << " behind="
                          << relay_drops_behind_.load(std::memory_order_relaxed)
                          << std::endl;
                prev_relay_drops_total = relay_drops_total;
            }
        }

        // Reap zombie peers. TCP keepalive alone is insufficient here because
        // this loop writes an application PING every 30 seconds. A suspended
        // mobile client can therefore keep the server-side TCP socket writable
        // without ever reading the PING or returning a PONG. Those half-dead
        // inbound entries used to remain in connected_peers_ indefinitely and
        // consume MAX_INBOUND_PER_IP, eventually rejecting every fresh client
        // behind the same NAT.
        //
        // Relay-virtual peers need the same application-level liveness rule
        // because their relay sockets can remain open after the endpoint dies.
        //
        // Threshold: 90 seconds. PINGs go every 30s, so 90s = 3 missed
        // PING/PONG round-trips. Real low-traffic peers still produce PINGs
        // so they won't trip this; only genuinely-silent (= dead) peers do.
        // Decision logic lives in classify_idle_peer() so the boundary is
        // pinned by the fake-clock regression test.
        std::vector<std::pair<std::string /*key*/, std::string /*relay*/>> relay_zombies;
        std::vector<std::string> direct_inbound_zombies;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            const auto now = clock_ ? clock_->SystemNow()
                                    : std::chrono::system_clock::now();
            for (const auto& pair : connected_peers_) {
                const auto& peer = pair.second;
                switch (classify_idle_peer(peer->is_connected,
                                           peer->via_relay.has_value(),
                                           peer->is_outbound,
                                           peer->last_message_at, now)) {
                    case IdlePeerAction::kKeep:
                        break;
                    case IdlePeerAction::kReapRelayZombie:
                        relay_zombies.emplace_back(pair.first,
                                                   peer->via_relay->relay_peer_address);
                        break;
                    case IdlePeerAction::kReapDirectInbound:
                        direct_inbound_zombies.push_back(pair.first);
                        break;
                }
            }
        }
        for (const auto& [key, relay_ep] : relay_zombies) {
            std::cout << "[P2P] relay-virtual: reaping zombie peer " << key
                      << " (no inbound message in 90s+)" << std::endl;
            // A circuit that went silent → the relay path degraded. Penalize
            // the relay's health so a persistently-bad relay gets replaced.
            note_relay_outcome(relay_ep, false);
            cleanup_peer(key);
        }
        for (const auto& key : direct_inbound_zombies) {
            std::cout << "[P2P] direct-inbound: reaping zombie peer " << key
                      << " (no inbound message in 90s+)" << std::endl;
            cleanup_peer(key);
        }

        // Send PING to all connected peers
        std::vector<std::string> peer_addresses;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            for (const auto& pair : connected_peers_) {
                if (pair.second->is_connected) {
                    peer_addresses.push_back(pair.first);
                }
            }
        }

        const uint32_t our_validated_height =
            height_provider_ ? height_provider_() : 0;
        for (const auto& peer_addr : peer_addresses) {
            uint64_t nonce = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
            auto ping_msg = P2PMessage::create_ping(nonce, our_validated_height);
            send_to_peer(peer_addr, ping_msg);

            // Update last_ping_sent timestamp
            {
                std::lock_guard<std::mutex> lock(peers_mutex_);
                auto it = connected_peers_.find(peer_addr);
                if (it != connected_peers_.end()) {
                    it->second->last_ping_sent = std::chrono::steady_clock::now();
                }
            }
        }

        // Phase B (v8 peer discovery): periodic getaddr cadence. Bitcoin
        // Core sends getaddr at handshake and re-requests every 24 hours
        // (see node/net_processing.cpp). Same shape here: refresh peer
        // knowledge so the addrman / seed_nodes_ store doesn't stagnate
        // at whatever the original handshake learned. Only sent to
        // outbound peers (inbound peers have ephemeral source ports that
        // are useless for relay; getaddr replies would be wasted).
        constexpr auto getaddr_interval = std::chrono::hours(24);
        const auto now = std::chrono::steady_clock::now();
        std::vector<std::string> due_for_getaddr;
        {
            std::lock_guard<std::mutex> lock(peers_mutex_);
            for (const auto& pair : connected_peers_) {
                const auto& peer = pair.second;
                if (!peer->is_connected) continue;
                if (!peer->is_outbound) continue;
                // last_getaddr_sent == time_point{} means we never sent
                // (peer connected before this code shipped, or initial
                // send at complete_handshake failed). Either way, send
                // now and start the clock.
                const auto since = now - peer->last_getaddr_sent;
                if (peer->last_getaddr_sent == std::chrono::steady_clock::time_point{} ||
                    since >= getaddr_interval) {
                    due_for_getaddr.push_back(pair.first);
                }
            }
        }
        if (!due_for_getaddr.empty()) {
            auto getaddr_msg = P2PMessage::create_getaddr();
            for (const auto& peer_addr : due_for_getaddr) {
                send_to_peer(peer_addr, getaddr_msg);
                std::lock_guard<std::mutex> lock(peers_mutex_);
                auto it = connected_peers_.find(peer_addr);
                if (it != connected_peers_.end()) {
                    it->second->last_getaddr_sent = now;
                }
            }
            std::cout << "[P2P] Sent periodic getaddr to "
                      << due_for_getaddr.size() << " peer(s)" << std::endl;
        }

        // Phase C (v8 peer discovery): periodic peers.dat save. Captures
        // last_seen_unix updates and any seed_nodes_ additions that
        // happened outside the handle_addr save trigger (e.g., DNS-seed
        // resolution, manual addnode RPC).
        if (++ticks_since_save >= save_every_n_ticks && !peers_file_path_.empty()) {
            save_peers_with_seeds(peers_file_path_);
            ticks_since_save = 0;
        }
    }

    std::cout << "[P2P] Keepalive thread stopped" << std::endl;
}
