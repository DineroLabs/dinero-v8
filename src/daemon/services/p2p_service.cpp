#include "consensus/release_profile.h"
#include "consensus/dinero_shielded_release.h"
#include "consensus/orchard_profile.h"
#include "daemon/services/p2p_service.h"
#include "p2p/start_once_due.h"
#include "p2p/cached_source.h"
#include "daemon/services/relay_role_policy.h"
#include "daemon/services/logger_service.h"
#include "daemon/services/config_service.h"
#include "daemon/services/chainstate_service.h"
#include "daemon/services/mempool_service.h"
#include "daemon/tx_relay_manager.h"
#include "daemon/services/address_manager_service.h"
#include "daemon/services/peer_scoring_service.h"
#include "daemon/daemon_context.h"
#include "daemon/header_peer_id.h"
#include "consensus/header_sync_p2p.h"
#include "util/thread_util.h"  // #298: SetThreadName for gdb backtraces
#include "config/seed_nodes.h"
#include "consensus/chainparams.h"
#include "consensus/block_download_scheduler.h"
#include "dinero/network/network_invariants.h"
#include "consensus/header_chain.h"  // HeaderChainSelector value snapshots
#include "network/local_interfaces.h"  // Self-loop filter (shared with P2PManager)
#include "network/endpoint_format.h"
#include "network/quic_endpoint.h"
#include "network/port_mapper.h"
#include "network/stun_client.h"       // NAT traversal Phase C1: public-IP discovery
#include "p2p/nat_classifier.h"
#include "network/quic_transport.h"    // Stage B: log QUIC relay-transport readiness at startup
#include "daemon/node_identity.h"      // NAT traversal Phase 1A: keypair for dineroid handshake
#include "p2p/block_download_scheduler.h"
#include "p2p/peer_governor.h"
#include "p2p/peer_quality.h"
#include "p2p/peer_quality_derivation.h"
#include "p2p/peer_name.h"
#include "storage/chain_db.h"
#include "common/ilogger.h"  // For ILogger interface dependency injection
#include "network/types.h"   // For dinero::ServiceFlags
#include "daemon/config.h"            // GetConfig: sync profile for the backfill gate
#include "nodecore/sync_profile_policy.h"
#ifdef DINERO_HAS_ORCHARD_P2P
#include "p2p/orchard_catalog_server.h"
#include "p2p/orchard_catalog_download.h"
#include "p2p/orchard_phone_history.h"
#include "p2p/wallet_funding_download.h"
#include "daemon/wallet_input_proof_source.h"
#include "daemon/config.h"
#endif
#include <iostream>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <sstream>
#include <thread>
#include <unordered_set>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace dinero {

namespace {

std::string LowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

using dinero::daemon::RelayRoleEnabled;

bool ValidRelayServiceLimits(const P2PService::RelayServiceLimits& limits) {
    return limits.max_circuits >= 1 && limits.max_circuits <= 25 &&
           limits.max_circuits_per_peer >= 1 &&
           limits.max_circuits_per_peer <= limits.max_circuits &&
           limits.bandwidth_bytes_per_second >= 64 * 1024 &&
           limits.bandwidth_bytes_per_second <= 20ULL * 1024 * 1024 &&
           limits.circuit_lifetime_seconds >= 60 &&
           limits.circuit_lifetime_seconds <= 24 * 60 * 60 &&
           limits.requests_per_peer_per_minute >= 1 &&
           limits.requests_per_peer_per_minute <= 60;
}

bool WriteRelayPolicy(const std::string& path,
                      const P2PService::RelayServiceStatus& status) {
    if (path.empty()) return false;
    const std::string temp = path + ".tmp";
    std::ostringstream serialized;
    serialized << status.mode << ' ' << status.limits.max_circuits << ' '
               << status.limits.bandwidth_bytes_per_second << ' '
               << status.limits.max_circuits_per_peer << ' '
               << status.limits.circuit_lifetime_seconds << ' '
               << status.limits.requests_per_peer_per_minute << '\n';
#ifndef _WIN32
    std::error_code cleanup;
    std::filesystem::remove(temp, cleanup);
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
                          S_IRUSR | S_IWUSR);
    if (fd < 0) return false;
    const std::string bytes = serialized.str();
    const bool ok = ::write(fd, bytes.data(), bytes.size()) ==
                        static_cast<ssize_t>(bytes.size()) && ::fsync(fd) == 0;
    ::close(fd);
    if (!ok) {
        std::filesystem::remove(temp, cleanup);
        return false;
    }
#else
    std::ofstream out(temp, std::ios::trunc);
    out << serialized.str();
    out.flush();
    if (!out) return false;
#endif
    std::error_code ec;
    std::filesystem::rename(temp, path, ec);
#ifdef _WIN32
    if (ec) {
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(temp, path, ec);
    }
#endif
    return !ec;
}

std::optional<P2PService::RelayServiceStatus> ReadRelayPolicy(
    const std::string& path) {
#ifndef _WIN32
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
        ::chmod(path.c_str(), S_IRUSR | S_IWUSR) != 0) return std::nullopt;
#endif
    std::ifstream in(path);
    P2PService::RelayServiceStatus status;
    if (!(in >> status.mode >> status.limits.max_circuits >>
          status.limits.bandwidth_bytes_per_second >>
          status.limits.max_circuits_per_peer >>
          status.limits.circuit_lifetime_seconds >>
          status.limits.requests_per_peer_per_minute) ||
        !ValidRelayServiceLimits(status.limits)) return std::nullopt;
    if (status.mode != "off" && status.mode != "automatic" &&
        status.mode != "custom") return std::nullopt;
    // Only custom keeps its own numbers; automatic always follows the
    // current defaults (older builds persisted their defaults here too).
    if (status.mode != "custom") status.limits = P2PService::RelayServiceLimits{};
    return status;
}

bool IsDynamicP2PActiveMode(const std::string& mode) {
    const std::string value = LowerAscii(mode);
    return value == "1" || value == "true" || value == "yes" ||
           value == "on" || value == "active" || value == "active_slow_churn";
}

bool ParseEndpoint(const std::string& endpoint,
                   uint16_t default_port,
                   std::string* out_host,
                   uint16_t* out_port) {
    if (!out_host || !out_port) {
        return false;
    }
    bool has_port = false;
    if (!dinero::network::SplitEndpoint(endpoint, out_host, out_port, &has_port) ||
        out_host->empty()) {
        return false;
    }
    if (!has_port) {
        *out_port = default_port;
    }
    return true;
}

std::string ToLowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

bool EndsWith(const std::string& value, const std::string& suffix) {
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool IsOnionAddress(const std::string& address) {
    return EndsWith(ToLowerAscii(address), ".onion");
}

bool IsOnionAutoValue(const std::string& value) {
    const std::string lower = ToLowerAscii(value);
    return lower == "auto" || lower == "detect" || lower == "1" ||
           lower == "true" || lower == "yes";
}

void AddReconnectTarget(std::vector<std::pair<std::string, uint16_t>>& targets,
                        std::unordered_set<std::string>& seen,
                        const std::string& host,
                        uint16_t port) {
    if (host.empty() || port == 0) {
        return;
    }
    const std::string key = host + ":" + std::to_string(port);
    if (seen.insert(key).second) {
        targets.emplace_back(host, port);
    }
}

std::string BytesToHex(const std::string& bytes) {
    static const char kHexChars[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (unsigned char c : bytes) {
        out.push_back(kHexChars[c >> 4]);
        out.push_back(kHexChars[c & 0x0F]);
    }
    return out;
}


// Self-loop filtering helpers (LocalInterfaceIps + IsLocalInterfaceIp) live
// in include/network/local_interfaces.h so P2PManager::connect_to_peer can
// share the same definition. See that header for the v5-reset incident notes.
using dinero::network::IsLocalInterfaceIp;

bool BuildProactiveHeaderBurst(ChainDB* chain_db,
                               uint32_t peer_height,
                               std::vector<std::string>* out_header_hexes,
                               int* out_start_height,
                               int* out_end_height) {
    if (!chain_db || !out_header_hexes || !out_start_height || !out_end_height) {
        return false;
    }
    out_header_hexes->clear();

    auto tip_result = chain_db->getTip();
    if (tip_result.status() != Status::Ok) {
        return false;
    }

    const int tip_height = tip_result.value().height;
    if (tip_height <= static_cast<int>(peer_height)) {
        return false;
    }

    // Include overlap so peers with a slightly stale locator can still connect
    // this header batch without waiting for another request round.
    constexpr int kMaxHeadersPerMessage = 2000;
    constexpr int kOverlap = 128;
    int start_height = static_cast<int>(peer_height) - kOverlap + 1;
    start_height = std::max(1, start_height);
    const int end_height = std::min(tip_height, start_height + kMaxHeadersPerMessage - 1);

    out_header_hexes->reserve(static_cast<size_t>(std::max(0, end_height - start_height + 1)));
    for (int h = start_height; h <= end_height; ++h) {
        auto hash_result = chain_db->getBlockHashByHeight(h);
        if (hash_result.status() != Status::Ok) {
            break;
        }
        auto header_result = chain_db->getHeader(hash_result.value());
        if (header_result.status() != Status::Ok) {
            break;
        }
        out_header_hexes->push_back(BytesToHex(header_result.value().Serialize()));
    }

    if (out_header_hexes->empty()) {
        return false;
    }

    *out_start_height = start_height;
    *out_end_height = start_height + static_cast<int>(out_header_hexes->size()) - 1;
    return true;
}

}  // namespace

P2PService::~P2PService() {
    StopSchedulerTickLoop();
    StopCatalogWorkers();
    StopPortMapping();
}

void P2PService::StopCatalogWorkers() {
#ifdef DINERO_HAS_ORCHARD_P2P
    if(const auto inputs=WalletInputProofs())inputs->Stop();
    if(wallet_input_server_)wallet_input_server_->Stop();
    if(const auto funding=WalletFundingBodies())funding->Stop();
    if(const auto history=PhoneHistoryDownload())history->Stop();
    if(const auto client=CatalogDownload())client->Stop();
    if(orchard_catalog_server_)orchard_catalog_server_->Stop();
#endif
}

std::shared_ptr<p2p::OrchardCatalogDownload> P2PService::CatalogDownload() const {
    std::lock_guard lock(orchard_catalog_download_mutex_);return orchard_catalog_download_;
}
std::shared_ptr<p2p::OrchardPhoneHistoryDownload> P2PService::PhoneHistoryDownload() const {
    std::lock_guard lock(orchard_catalog_download_mutex_);return orchard_phone_history_;
}
std::shared_ptr<p2p::WalletFundingDownload> P2PService::WalletFundingBodies() const {
    std::lock_guard lock(orchard_catalog_download_mutex_);return wallet_funding_bodies_;
}
std::shared_ptr<const std::vector<uint8_t>> P2PService::WalletHistoricalBody(const uint256& hash,bool acquire) const {
#ifdef DINERO_HAS_ORCHARD_P2P
    std::shared_ptr<p2p::OrchardHistoryCache> cache;std::shared_ptr<p2p::WalletFundingDownload> funding;
    {std::lock_guard lock(orchard_catalog_download_mutex_);cache=wallet_history_cache_;funding=wallet_funding_bodies_;}
    if(!cache||!funding)throw std::runtime_error("Wallet historical body retention unavailable");
    if(cache->Has('b',hash)){
        std::vector<uint8_t> bytes;
        cache->Read('b',hash,p2p::WalletFundingDownload::MaximumBody,[&](uint64_t size,const auto& read){
            bytes.resize(size);read(bytes);
        });
        return std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
    }
    // A normal balance read may consume retained DATA, never start/resume a
    // historical download or publish another cache record.
    if(!acquire)return {};
    const auto bytes=funding->Request(hash);if(!bytes)return {};
    cache->Put('b',hash,bytes->size(),p2p::WalletFundingDownload::MaximumBody,[&](const auto& write){write(*bytes);});
    return bytes;
#else
    (void)hash;(void)acquire;throw std::runtime_error("Wallet historical body retention unavailable");
#endif
}
std::shared_ptr<p2p::WalletInputProofDownload> P2PService::WalletInputProofs() const {
    std::lock_guard lock(orchard_catalog_download_mutex_);return wallet_input_proofs_;
}

std::shared_ptr<const consensus::OrchardSnapshotSection> P2PService::ReadyActivationCatalog() const {
#ifdef DINERO_HAS_ORCHARD_P2P
    if(const auto client=CatalogDownload())return client->ReadyProof();
#endif
    return {};
}
uint64_t P2PService::OrchardCatalogExpectedBytes() const {
#ifdef DINERO_HAS_ORCHARD_P2P
    if(const auto client=CatalogDownload())return client->ExpectedBytes();
#endif
    return 0;
}

bool P2PService::SetNetworkActive(bool active) {
    if (!p2p_mgr_) {
        return false;
    }

    if (offline_mode_) {
        p2p_mgr_->set_network_active(false);
        if (logger_interface_ && active) {
            logger_interface_->warning(
                "[P2PService] Ignoring setnetworkactive(true) while p2p.offline=1");
        }
        return !active;
    }

    p2p_mgr_->set_network_active(active);
#ifdef DINERO_HAS_ORCHARD_P2P
    if(const auto client=CatalogDownload())client->Wake();
#endif
    if (active) {
        StartSchedulerTickLoop();
    } else {
        StopSchedulerTickLoop();
    }
    return true;
}

size_t P2PService::SendPingToAll() {
    if (!p2p_mgr_ || !p2p_mgr_->is_network_active()) {
        return 0;
    }

    static std::atomic<uint64_t> nonce_counter{1};
    size_t pinged = 0;
    const auto peers = p2p_mgr_->get_connected_peers();
    for (const auto& peer : peers) {
        if (!peer.is_connected) {
            continue;
        }
        const auto ping = ::P2PMessage::create_ping(
            nonce_counter.fetch_add(1, std::memory_order_relaxed));
        if (p2p_mgr_->send_to_peer(peer.to_string(), ping)) {
            ++pinged;
        }
    }
    return pinged;
}

P2PService::NetworkTotals P2PService::GetNetworkTotals() const {
    NetworkTotals totals;
    if (!p2p_mgr_) {
        return totals;
    }

    const auto peers = p2p_mgr_->get_connected_peers();
    for (const auto& peer : peers) {
        totals.bytes_recv += peer.bytes_recv;
        totals.bytes_sent += peer.bytes_sent;
    }
    return totals;
}

P2PService::NetworkStatus P2PService::GetNetworkStatus() const {
    NetworkStatus status;
    status.relay_mode = RelayMode();
    status.relay_active = relay_active_.load(std::memory_order_acquire);
    status.local_relay = IsRelayRoleEnabled();
    if (p2p_mgr_) {
        status.relay_quota_month_bytes = p2p_mgr_->relay_quota_month_bytes();
        status.relay_quota_month_limit = p2p_mgr_->relay_quota_month_limit();
        status.relay_paused_reason = p2p_mgr_->relay_paused_reason();
        status.relay_registered = p2p_mgr_->confirmed_relay_endpoints();
    }
    status.dynamic_p2p_enabled = IsDynamicP2PActive();
    status.dynamic_p2p_mode = DynamicP2PMode();
    if (!p2p_mgr_) {
        std::lock_guard<std::mutex> lock(port_mapping_status_mutex_);
        status.port_mapping_requested = port_mapping_requested_;
        status.port_mapping_active = port_mapping_active_;
        const auto compile_info = network::GetPortMappingCompileInfo();
        status.port_mapping_upnp_compiled = compile_info.upnp;
        status.port_mapping_natpmp_compiled = compile_info.natpmp;
        status.port_mapping_attempts = port_mapping_attempts_;
        status.port_mapping_renewals = port_mapping_renewals_;
        status.port_mapping_mode = port_mapping_mode_;
        status.port_mapping_protocol = port_mapping_protocol_;
        status.port_mapping_external_address = port_mapping_external_address_;
        status.port_mapping_external_port = port_mapping_external_port_;
        status.port_mapping_message = port_mapping_message_;
        return status;
    }

    status.network_active = p2p_mgr_->is_network_active();
    status.listening = p2p_mgr_->IsListening();
    status.listen_port = status.listening ? p2p_mgr_->get_listen_port() : 0;
    status.advertised_addresses = p2p_mgr_->get_advertised_addresses();
    // Explicit address or dial-back verified: what peers can actually dial.
    status.has_explicit_advertised = p2p_mgr_->has_proven_reachable();
    status.self_reachability = p2p_mgr_->self_reachability_status();
    status.onion_transport_configured = onion_proxy_configured_;
    status.onion_transport_enabled = p2p_mgr_->onion_proxy_enabled();
    status.onion_transport_reachable = onion_proxy_reachable_;
    status.onion_transport_auto_detected = onion_proxy_auto_detected_;
    status.onion_proxy = p2p_mgr_->onion_proxy_endpoint();
    status.onion_transport_message = onion_proxy_message_;
    status.onion_service_requested = onion_service_requested_;
    if (onion_runtime_) {
        const auto onion_status = onion_runtime_->Status();
        status.onion_service_requested = onion_status.requested;
        status.onion_service_active = onion_status.active;
        status.onion_service_address = onion_status.onion_address;
        status.onion_service_authentication.clear();
        status.onion_service_message = onion_status.message;
        status.onion_service_mode = onion_status.requested ? tor_mode_ : "off";
        status.onion_service_embedded = embedded_tor_ && embedded_tor_->status().running;
    }
    status.relay_hints_received_self = p2p_mgr_->relay_hints_received_self_count();
    status.relay_hints_received_relay = p2p_mgr_->relay_hints_received_relay_count();
    status.relay_hints_evicted_expired = p2p_mgr_->relay_hints_evicted_expired_count();
    status.relay_hints_evicted_failure = p2p_mgr_->relay_hints_evicted_failure_count();
    status.relay_directory_entries = p2p_mgr_->relay_registry_entry_count();
    status.relay_directory_grace_pending = p2p_mgr_->relay_registry_grace_pending_count();

    if (address_manager_ && address_manager_->getManager()) {
        auto* manager = address_manager_->getManager();
        const auto stats = manager->getStats();
        status.addrman.available = true;
        status.addrman.total_addresses = stats.total_addresses;
        status.addrman.new_addresses = stats.new_addresses;
        status.addrman.tried_addresses = stats.tried_addresses;
        status.addrman.terrible_addresses = stats.terrible_addresses;
        status.addrman.banned_addresses = stats.banned_addresses;
        status.addrman.avg_success_rate = stats.avg_success_rate;
        status.addrman.relay_candidates =
            manager->countAddressesByService(dinero::ServiceFlags::NODE_RELAY);
    }

    const auto configured_seeds = p2p_mgr_->get_seed_nodes();
    const auto mandatory_anchors = p2p_mgr_->get_anchor_nodes();
    status.configured_seed_peers = configured_seeds.size();
    auto is_configured_seed = [&](const PeerInfo& peer) {
        return std::any_of(configured_seeds.begin(), configured_seeds.end(),
                           [&](const auto& seed) {
                               return seed.first == peer.address && seed.second == peer.port;
                           });
    };
    auto is_mandatory_anchor = [&](const PeerInfo& peer) {
        return std::any_of(mandatory_anchors.begin(), mandatory_anchors.end(),
                           [&](const auto& anchor) {
                               return anchor.first == peer.address && anchor.second == peer.port;
                           });
    };

    std::vector<dinero::p2p::PeerGovernorCandidate> governor_candidates;
    const auto peers = p2p_mgr_->get_connected_peers();
    governor_candidates.reserve(peers.size());
    size_t connected_community_outbound = 0;
    for (const auto& peer : peers) {
        if (!peer.is_connected) {
            continue;
        }
        const bool configured_seed = is_configured_seed(peer) || is_mandatory_anchor(peer);
        const bool relay_capable =
            (peer.service_flags & dinero::ServiceFlags::NODE_RELAY) != 0;
        ++status.connections;
        if (peer.is_outbound) {
            ++status.outbound;
        } else {
            ++status.inbound;
            if (!peer.via_relay) ++status.direct_inbound;
        }
        if (configured_seed) {
            ++status.configured_seed_connections;
        } else {
            ++status.discovered_connections;
            if (peer.is_outbound) ++connected_community_outbound;
        }
        if (relay_capable) {
            ++status.relay_peer_connections;
        }

        dinero::p2p::PeerGovernorCandidate candidate;
        candidate.endpoint = peer.address + ":" + std::to_string(peer.port);
        candidate.quality = dinero::p2p::BuildDynamicP2PQualitySnapshot(peer);
        candidate.connected = true;
        candidate.outbound = peer.is_outbound;
        candidate.configured_seed = configured_seed;
        candidate.protected_anchor = false; // assigned after autonomy is known
        candidate.relay_capable = relay_capable;
        governor_candidates.push_back(std::move(candidate));
    }
    {
        const auto autonomy = dinero::p2p::EvaluateBootstrapAutonomy(
            connected_community_outbound);
        dinero::p2p::PeerGovernorConfig governor_config;
        governor_config.max_configured_seed_hot = autonomy.max_bootstrap_hot;
        for (auto& candidate : governor_candidates) {
            candidate.protected_anchor = candidate.configured_seed && !autonomy.autonomous;
        }
        const dinero::p2p::PeerGovernor governor(governor_config);
        const auto decision = governor.Evaluate(governor_candidates);
        status.dynamic_p2p_governor.available = true;
        status.dynamic_p2p_governor.mode = autonomy.autonomous
            ? (status.dynamic_p2p_enabled ? "autonomous_slow_churn" : "autonomous_dry_run")
            : "bootstrap_recovery";
        status.dynamic_p2p_governor.connected_outbound = decision.connected_outbound;
        status.dynamic_p2p_governor.configured_seed_hot = decision.configured_seed_hot;
        status.dynamic_p2p_governor.relay_capable_seen = decision.relay_capable_seen;
        status.dynamic_p2p_governor.hot_peers = decision.hot_peers;
        status.dynamic_p2p_governor.warm_candidates = decision.warm_candidates;
        status.dynamic_p2p_governor.relay_registration_candidates =
            decision.relay_registration_candidates;
        status.dynamic_p2p_governor.demote_candidates = decision.demote_candidates;
    }

    {
        std::lock_guard<std::mutex> lock(port_mapping_status_mutex_);
        status.port_mapping_requested = port_mapping_requested_;
        status.port_mapping_active = port_mapping_active_;
        const auto compile_info = network::GetPortMappingCompileInfo();
        status.port_mapping_upnp_compiled = compile_info.upnp;
        status.port_mapping_natpmp_compiled = compile_info.natpmp;
        status.port_mapping_attempts = port_mapping_attempts_;
        status.port_mapping_renewals = port_mapping_renewals_;
        status.port_mapping_mode = port_mapping_mode_;
        status.port_mapping_protocol = port_mapping_protocol_;
        status.port_mapping_external_address = port_mapping_external_address_;
        status.port_mapping_external_port = port_mapping_external_port_;
        status.port_mapping_message = port_mapping_message_;
    }
    {
        // NAT traversal Phase C1: mirror STUN result into NetworkStatus.
        std::lock_guard<std::mutex> lock(stun_status_mutex_);
        status.stun_discovered_address = stun_discovered_address_;
        status.stun_server_used = stun_server_used_;
        status.stun_message = stun_message_;
        status.nat_mapping = nat_mapping_;
        status.nat_port_preserving = nat_port_preserving_;
        status.nat_reflexive = nat_reflexive_;
        status.nat_servers = nat_servers_;
        status.nat_measured_at = nat_measured_at_;
    }
    if (p2p_mgr_) {
        status.hole_punch = p2p_mgr_->punch_stats();
        status.broadcasts = p2p_mgr_->broadcast_stats();
    }
    if (p2p_mgr_ && p2p_mgr_->quic_endpoint()) {
        const auto* ep = p2p_mgr_->quic_endpoint();
        status.quic_listening = p2p_mgr_->accepts_inbound_quic();
        status.quic_listen_port = status.quic_listening ? ep->Port() : 0;
        status.quic_sessions = ep->SessionCount();
    }
    return status;
}

network::TorRuntimeStatus P2PService::SetOnionServiceEnabled(bool enabled) {
    if (!onion_runtime_) {
        network::TorRuntimeStatus status;
        status.message = "Tor onion runtime is unavailable";
        return status;
    }
    if (enabled && tor_mode_ == "automatic" && embedded_tor_ &&
        !embedded_tor_->status().running) {
        const auto embedded = embedded_tor_->Start();
        if (embedded.running) {
            tor_onion_config_.control_host = "127.0.0.1";
            tor_onion_config_.control_port = embedded.control_port;
            if (p2p_mgr_) {
                p2p_mgr_->set_onion_proxy("127.0.0.1", embedded.socks_port, false);
                onion_proxy_reachable_ = true;
                onion_proxy_message_ = "embedded Tor active";
            }
        }
    }
    auto status = onion_runtime_->SetEnabled(enabled);
    if (!status.requested && embedded_tor_) {
        embedded_tor_->Stop();
        if (p2p_mgr_) p2p_mgr_->set_onion_proxy("", 0, false);
        onion_proxy_reachable_ = false;
        onion_proxy_message_ = "embedded Tor off";
    }
    onion_service_requested_ = status.requested;
    if (logger_interface_) {
        if (status.active || !status.requested) {
            logger_interface_->info("[P2PService] " + status.message);
        } else {
            logger_interface_->warning("[P2PService] " + status.message);
        }
    }
    return status;
}

network::TorRuntimeStatus P2PService::SetOnionServiceMode(const std::string& requested) {
    const std::string mode = LowerAscii(requested);
    if (mode == "off") return SetOnionServiceEnabled(false);
    if (mode != "automatic" && mode != "external") {
        network::TorRuntimeStatus status;
        status.message = "invalid Tor connectivity mode";
        return status;
    }
    if (mode == "external") {
        if (embedded_tor_) embedded_tor_->Stop();
        tor_onion_config_ = external_tor_onion_config_;
        onion_proxy_reachable_ = false;
        onion_proxy_auto_detected_ = false;
        onion_proxy_ = external_onion_proxy_;
        if (p2p_mgr_) {
            std::string proxy_host;
            uint16_t proxy_port = 0;
            if (IsOnionAutoValue(onion_proxy_)) {
                for (const uint16_t candidate_port : {uint16_t{9050}, uint16_t{9150}}) {
                    p2p_mgr_->set_onion_proxy("127.0.0.1", candidate_port, false);
                    std::string probe_message;
                    if (p2p_mgr_->probe_onion_proxy(&probe_message)) {
                        onion_proxy_ = "127.0.0.1:" + std::to_string(candidate_port);
                        onion_proxy_auto_detected_ = true;
                        onion_proxy_reachable_ = true;
                        onion_proxy_message_ = "auto-detected " + probe_message;
                        break;
                    }
                    onion_proxy_message_ = probe_message;
                }
                if (!onion_proxy_reachable_) {
                    p2p_mgr_->set_onion_proxy("", 0, false);
                    onion_proxy_message_ =
                        "external Tor was not found on localhost ports 9050 or 9150";
                }
            } else if (ParseEndpoint(onion_proxy_, 9050, &proxy_host, &proxy_port)) {
                p2p_mgr_->set_onion_proxy(proxy_host, proxy_port,
                                          false);
                std::string probe_message;
                onion_proxy_reachable_ = p2p_mgr_->probe_onion_proxy(&probe_message);
                onion_proxy_message_ = probe_message;
            } else {
                p2p_mgr_->set_onion_proxy("", 0, false);
                onion_proxy_message_ = onion_proxy_.empty()
                    ? "external Tor endpoint is not configured"
                    : "invalid onion proxy endpoint: " + onion_proxy_;
            }
        }
    }
    tor_mode_ = mode;
    return SetOnionServiceEnabled(true);
}

std::string P2PService::RelayMode() const {
    return config_ ? LowerAscii(config_->GetString("p2p.relay", "auto")) : "auto";
}

bool P2PService::IsRelayRoleEnabled() const {
    if (config_ && !config_->GetString("p2p.connect", "").empty()) return false;
    if (config_ && !config_->GetBool("p2p.listen", true)) return false;
    std::string operator_mode;
    {
        std::lock_guard<std::mutex> lock(relay_service_mutex_);
        operator_mode = relay_service_status_.mode;
    }
    return RelayRoleEnabled(operator_mode, RelayMode(),
                            relay_active_.load(std::memory_order_acquire),
                            relay_verified_.load(std::memory_order_acquire));
}

P2PService::RelayServiceStatus P2PService::GetRelayServiceStatus() const {
    std::lock_guard<std::mutex> lock(relay_service_mutex_);
    auto status = relay_service_status_;
    const std::string configured = RelayMode();
    status.enabled = RelayRoleEnabled(status.mode, configured, relay_active_.load(),
                                      relay_verified_.load());
    if (config_ && !config_->GetString("p2p.connect", "").empty()) status.enabled = false;
    if (config_ && !config_->GetBool("p2p.listen", true)) status.enabled = false;
    return status;
}

P2PService::RelayServiceStatus P2PService::SetRelayService(
    const std::string& requested, const RelayServiceLimits& limits) {
    const std::string mode = LowerAscii(requested);
    std::lock_guard<std::mutex> lock(relay_service_mutex_);
    if ((mode != "off" && mode != "automatic" && mode != "custom") ||
        !ValidRelayServiceLimits(limits)) {
        auto status = relay_service_status_;
        status.message = "invalid relay-service mode or limits";
        return status;
    }
    RelayServiceStatus candidate{mode, false,
                                 mode == "custom" ? limits : RelayServiceLimits{}, {}};
    if (!WriteRelayPolicy(relay_service_policy_path_, candidate)) {
        auto status = relay_service_status_;
        status.message = "relay-service preference could not be saved";
        return status;
    }
    const std::string configured = RelayMode();
    candidate.enabled = RelayRoleEnabled(mode, configured, relay_active_.load(),
                                         relay_verified_.load());
    candidate.message = "relay-service preference applied";
    relay_service_status_ = candidate;
    if (p2p_mgr_) {
        ::P2PManager::RelayServiceLimits applied;
        applied.max_circuits = candidate.limits.max_circuits;
        applied.bandwidth_bytes_per_second = candidate.limits.bandwidth_bytes_per_second;
        applied.max_circuits_per_peer = candidate.limits.max_circuits_per_peer;
        applied.circuit_lifetime_seconds = candidate.limits.circuit_lifetime_seconds;
        applied.requests_per_peer_per_minute = candidate.limits.requests_per_peer_per_minute;
        p2p_mgr_->set_relay_service_limits(applied);
        p2p_mgr_->set_relay_service_enabled(candidate.enabled);
    }
    return relay_service_status_;
}

std::string P2PService::DynamicP2PMode() const {
    if (!config_) {
        return "active_slow_churn";
    }
    const std::string mode =
        LowerAscii(config_->GetString("p2p.dynamic_p2p", "active_slow_churn"));
    return IsDynamicP2PActiveMode(mode) ? "active_slow_churn" : "observe";
}

bool P2PService::IsDynamicP2PActive() const {
    if (!config_) {
        return true;
    }
    if (config_->GetBool("p2p.dynamic_p2p.enabled", false)) {
        return true;
    }
    return DynamicP2PMode() == "active_slow_churn";
}

void P2PService::SetRelayActive(bool active) {
    const bool previous = relay_active_.exchange(active, std::memory_order_acq_rel);
    if (previous == active) {
        return;
    }
    if (p2p_mgr_) p2p_mgr_->set_relay_service_enabled(IsRelayRoleEnabled());
    if (logger_interface_) {
        logger_interface_->info(std::string("[P2PService] Relay role auto-mode ") +
                                (active ? "engaged" : "disengaged") +
                                " (p2p.relay=" + RelayMode() + ")");
    }
}

void P2PService::MaybeRunDynamicP2PActiveChurn(std::chrono::steady_clock::time_point now) {
    if (!p2p_mgr_ || !IsDynamicP2PActive()) {
        return;
    }

    const auto read_seconds = [this](const std::string& key, int fallback, int minimum) {
        const int value = config_ ? config_->GetInt(key, fallback) : fallback;
        return std::chrono::seconds(std::max(value, minimum));
    };

    const auto startup_grace =
        read_seconds("p2p.dynamic_p2p.startup_grace_seconds", 300, 60);
    const auto churn_interval =
        read_seconds("p2p.dynamic_p2p.churn_interval_seconds", 600, 60);
    // The legacy key name is retained for configuration compatibility, but the
    // floor is deliberately applied to outbound peers. With an eight-peer
    // target, one community slot may rotate while the configured floor remains.
    const size_t min_outbound = static_cast<size_t>(
        config_ ? std::max(config_->GetInt("p2p.dynamic_p2p.min_peers", 5), 1) : 5);

    if (dynamic_p2p_started_at_ == std::chrono::steady_clock::time_point{}) {
        dynamic_p2p_started_at_ = now;
        last_dynamic_p2p_churn_ = now;
        return;
    }
    if (now - dynamic_p2p_started_at_ < startup_grace) {
        return;
    }
    if (now - last_dynamic_p2p_churn_ < churn_interval) {
        return;
    }
    last_dynamic_p2p_churn_ = now;

    const auto mandatory_anchors = p2p_mgr_->get_anchor_nodes();
    const auto configured_seeds = p2p_mgr_->get_seed_nodes();
    const auto is_mandatory_anchor = [&](const PeerInfo& peer) {
        return std::any_of(mandatory_anchors.begin(), mandatory_anchors.end(),
                           [&](const auto& anchor) {
                               return anchor.first == peer.address && anchor.second == peer.port;
                           });
    };
    const auto is_bootstrap_peer = [&](const PeerInfo& peer) {
        if (is_mandatory_anchor(peer)) return true;
        return std::any_of(configured_seeds.begin(), configured_seeds.end(),
                           [&](const auto& seed) {
                               return seed.first == peer.address && seed.second == peer.port;
                           });
    };

    const auto peers = p2p_mgr_->get_connected_peers();
    std::vector<dinero::p2p::PeerGovernorCandidate> candidates;
    candidates.reserve(peers.size());
    size_t connected_community_outbound = 0;
    for (const auto& peer : peers) {
        if (!peer.is_connected) {
            continue;
        }
        const bool bootstrap_peer = is_bootstrap_peer(peer);
        const bool relay_capable =
            (peer.service_flags & dinero::ServiceFlags::NODE_RELAY) != 0;
        const std::string endpoint = peer.address + ":" + std::to_string(peer.port);
        if (peer.is_outbound && !bootstrap_peer) ++connected_community_outbound;

        dinero::p2p::PeerGovernorCandidate candidate;
        candidate.endpoint = endpoint;
        candidate.quality = dinero::p2p::BuildDynamicP2PQualitySnapshot(peer);
        candidate.connected = true;
        candidate.outbound = peer.is_outbound;
        candidate.configured_seed = bootstrap_peer;
        candidate.protected_anchor = false; // assigned after autonomy is known
        candidate.relay_capable = relay_capable;
        candidates.push_back(std::move(candidate));
    }

    const auto autonomy = dinero::p2p::EvaluateBootstrapAutonomy(
        connected_community_outbound);
    dinero::p2p::PeerGovernorConfig governor_config;
    governor_config.max_configured_seed_hot = autonomy.max_bootstrap_hot;
    std::unordered_set<std::string> protected_anchors;
    for (auto& candidate : candidates) {
        candidate.protected_anchor = candidate.configured_seed && !autonomy.autonomous;
        if (candidate.protected_anchor) protected_anchors.insert(candidate.endpoint);
    }
    const dinero::p2p::PeerGovernor governor(governor_config);
    const auto decision = governor.Evaluate(candidates);
    if (decision.connected_outbound <= min_outbound) {
        if (logger_interface_) {
            logger_interface_->info("[DynamicP2P] active slow-churn skipped: outbound floor " +
                                    std::to_string(decision.connected_outbound) + "/" +
                                    std::to_string(min_outbound));
        }
        return;
    }

    for (const auto& endpoint : decision.demote_candidates) {
        // Defense in depth: PeerGovernor already excludes protected bootstrap peers,
        // but retain the execution-side guard so a future governor change
        // cannot disconnect the recovery topology while it is still needed.
        if (protected_anchors.count(endpoint) > 0) {
            continue;
        }
        auto it = std::find_if(peers.begin(), peers.end(), [&](const PeerInfo& peer) {
            return peer.is_connected && peer.is_outbound &&
                   peer.address + ":" + std::to_string(peer.port) == endpoint;
        });
        if (it == peers.end()) {
            continue;
        }
        if (decision.connected_outbound - 1 < min_outbound) {
            break;
        }
        if (logger_interface_) {
            logger_interface_->warning("[DynamicP2P] active slow-churn disconnecting weak outbound peer " +
                                       endpoint + " (one-peer canary action)");
        }
        p2p_mgr_->disconnect_peer(endpoint);
        return;
    }

    if (logger_interface_) {
        logger_interface_->info("[DynamicP2P] active slow-churn evaluated: no eligible peer to rotate");
    }
}

// NAT traversal Phase C1: spin up a STUN client and fire off a discovery
// round. Hardcoded server list: DineroLabs-operated primaries (placeholder
// hostnames until ops brings them up) plus two well-known public fallbacks.
// DineroLabs servers go FIRST so a node never leaks its IP to a third party
// when our own infrastructure is healthy.
//
// Failure modes are all non-fatal:
//   - getaddrinfo fails for every server → "STUN: all server resolutions
//     failed", logged, status mirrors the error, no advertised address
//     mutation.
//   - All servers time out within 8 seconds → "STUN: all servers timed
//     out", same handling.
//   - Single server succeeds → status records discovered_address + server
//     used, and add_advertised_address gets the result.
void P2PService::StartStunDiscoveryIfEnabled() {
    if (!p2p_mgr_) return;
    // STUN contacts servers outside the configured peer list. A connect-only
    // node must not make those ambient UDP requests. Without an inbound
    // listener the discovered mapping cannot serve incoming peers either.
    if (config_ && !config_->GetString("p2p.connect", "").empty()) {
        std::lock_guard<std::mutex> lock(stun_status_mutex_);
        stun_message_ = "disabled by connect-only";
        return;
    }
    if (config_ && !config_->GetBool("p2p.listen", true)) {
        std::lock_guard<std::mutex> lock(stun_status_mutex_);
        stun_message_ = "disabled by listen=0";
        return;
    }
    const bool enabled = config_ ? config_->GetBool("p2p.stun.enabled", true) : true;
    if (!enabled) {
        std::lock_guard<std::mutex> lock(stun_status_mutex_);
        stun_message_ = "disabled";
        return;
    }

    // On the P2P UDP port when the QuicEndpoint is up: the reflexive address
    // is then the one QUIC peers can dial and the NAT mapping is the one hole
    // punching meets. Otherwise an ephemeral socket of its own (diagnostic
    // public IP only; the mapping stays "unknown").
    auto* ep = p2p_mgr_->quic_endpoint();
    stun_on_p2p_port_ = ep && ep->Listening();
    if (stun_on_p2p_port_) {
        stun_client_ = std::make_shared<dinero::network::StunClient>(
            [ep](const dinero::network::UdpAddr& dst, const uint8_t* d, size_t n) {
                return ep->SendDatagram(dst, d, n);
            });
        std::weak_ptr<dinero::network::StunClient> weak = stun_client_;
        ep->SetStunHandler([weak](const dinero::network::UdpAddr& src, const uint8_t* d, size_t n) {
            if (auto c = weak.lock()) c->HandleDatagram(src, d, n);
        });
    } else {
        stun_client_ = std::make_shared<dinero::network::StunClient>();
    }
    std::vector<std::pair<std::string, uint16_t>> servers = {
        // DineroLabs primaries (TODO ops: bring these up before rc cut)
        {"stun1.dinerolabs.org", 3478},
        {"stun2.dinerolabs.org", 3478},
        {"stun3.dinerolabs.org", 3478},
        // Public fallbacks — last in the list so we only hit them when
        // DineroLabs servers are unreachable.
        {"stun.l.google.com", 19302},
        {"stun.cloudflare.com", 3478},
    };
    // p2p.stun.servers=host:port,host:port replaces the list (private
    // networks, test topologies, operators running their own STUN).
    const std::string custom = config_ ? config_->GetString("p2p.stun.servers", "") : "";
    if (!custom.empty()) {
        servers.clear();
        size_t pos = 0;
        while (pos <= custom.size()) {
            const size_t comma = std::min(custom.find(',', pos), custom.size());
            std::string host;
            uint16_t port = 0;
            bool has_port = false;
            if (dinero::network::SplitEndpoint(custom.substr(pos, comma - pos), &host, &port, &has_port)) {
                servers.emplace_back(host, has_port ? port : 3478);
            }
            pos = comma + 1;
        }
    }
    stun_client_->SetServers(std::move(servers));
    RunStunRound();
}

void P2PService::MaybeRemeasureStun() {
    if (!stun_client_ || stun_client_->busy()) return;
    {
        std::lock_guard<std::mutex> lock(stun_status_mutex_);
        if (std::chrono::steady_clock::now() < stun_next_round_) return;
    }
    RunStunRound();
}

void P2PService::RunStunRound() {
    // Re-measured every 30 min: a lease change or a move to another network
    // shows up as a new reflexive address, which un-verifies our candidates.
    constexpr auto kStunRemeasure = std::chrono::minutes(30);
    {
        std::lock_guard<std::mutex> lock(stun_status_mutex_);
        stun_message_ = "discovering (background)";
        stun_next_round_ = std::chrono::steady_clock::now() + kStunRemeasure;
    }
    if (logger_interface_) {
        logger_interface_->info(std::string("[P2PService] STUN discovery dispatched (8s deadline, ") +
                                (stun_on_p2p_port_ ? "P2P UDP port)" : "ephemeral socket)"));
    }

    const uint16_t local_port = stun_on_p2p_port_ ? p2p_mgr_->quic_endpoint()->Port() : 0;
    stun_client_->Discover(std::chrono::seconds(8),
                           [this, local_port](const dinero::network::StunResult& r) {
        if (!r.public_addr.empty()) {
            const std::string addr_str = r.public_addr.to_string();
            std::vector<std::pair<std::string, uint16_t>> reflexive;
            std::vector<std::string> reflexive_str;
            for (const auto& [server, refl] : r.responses) {
                const std::string rs = refl.to_string();
                if (std::find(reflexive_str.begin(), reflexive_str.end(), rs) != reflexive_str.end()) {
                    continue;
                }
                reflexive_str.push_back(rs);
                std::string host;
                uint16_t port = 0;
                bool has_port = false;
                if (dinero::network::SplitEndpoint(rs, &host, &port, &has_port) && has_port) {
                    reflexive.emplace_back(host, port);
                }
            }
            const auto nat = stun_on_p2p_port_
                                 ? dinero::p2p::Classify(local_port, r.responses)
                                 : dinero::p2p::NatMapping{};
            {
                std::lock_guard<std::mutex> lock(stun_status_mutex_);
                stun_discovered_address_ = addr_str;
                stun_server_used_ = r.server_endpoint;
                stun_message_ = "ok";
                nat_mapping_ = dinero::p2p::NatMappingName(nat.mapping);
                nat_port_preserving_ = nat.port_preserving;
                nat_reflexive_ = reflexive_str;
                nat_servers_ = static_cast<uint32_t>(r.responses.size());
                nat_measured_at_ = std::chrono::duration_cast<std::chrono::seconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count();
            }
            // The reflexive address is a QUIC candidate only, and only when it
            // was measured on the P2P port. It is never advertised until
            // dial-back verifies it, so the old concern (relay auto-register
            // treating STUN output as proven inbound) no longer applies.
            if (p2p_mgr_) p2p_mgr_->set_nat_mapping(nat.mapping);
            if (stun_on_p2p_port_ && p2p_mgr_) p2p_mgr_->update_stun_candidates(reflexive);
            if (logger_interface_) {
                logger_interface_->info(
                    "[P2PService] STUN discovered public address " + addr_str +
                    " via " + r.server_endpoint + " (" + std::to_string(r.responses.size()) +
                    " servers, mapping " + dinero::p2p::NatMappingName(nat.mapping) +
                    (nat.port_preserving ? ", port-preserving" : "") + ")");
            }
        } else {
            std::lock_guard<std::mutex> lock(stun_status_mutex_);
            stun_message_ = r.error_message.empty() ? "no response" : r.error_message;
            if (logger_interface_) {
                logger_interface_->warning("[P2PService] STUN discovery: " + stun_message_ +
                                           " — outbound P2P still works");
            }
        }
    });
}

void P2PService::StartSchedulerTickLoop() {
    if (scheduler_tick_running_.exchange(true)) {
        return;
    }

    scheduler_tick_pause_.Start();
    scheduler_tick_thread_ = std::thread([this]() {
        util::SetThreadName("din-sched");  // #298: readable gdb backtraces
        if (logger_interface_) {
            logger_interface_->info("[P2PService] Scheduler tick loop started (interval=" +
                                    std::to_string(scheduler_tick_interval_.count()) + "ms)");
        }

        int activate_tick_counter = 0;
        size_t reconnect_cursor = 0;
        auto last_invariant_check = std::chrono::steady_clock::now();
#ifdef DINERO_HAS_ORCHARD_P2P
        std::optional<std::chrono::steady_clock::time_point> orchard_history_priority_since;
#endif

        while (scheduler_tick_running_.load(std::memory_order_relaxed)) {
            bool more_to_connect = false;
            MaybeRemeasureStun();
            if (auto* ctx = DaemonContext::instance()) {
                if (ctx->header_sync) {
                    ctx->header_sync->Tick();
                }
                // AssumeUTXO body backfill: while the lifecycle is validating
                // history, keep the backfill queue armed for heights 1..base,
                // anchored on the snapshot base HASH (the trust root — the
                // best header chain may diverge below the base, so a height
                // anchor could walk a fork). Disarm on every non-validating
                // tick: covers retirement (FullyValidated), fatal AND
                // operator reset with zero extra plumbing. EnableBackfill is
                // idempotent for the same (range, anchor) so this 5s re-arm
                // is cheap; it is also the RETRY for an Enable the scheduler
                // refused while the base header was not yet known (a refused
                // Enable leaves backfill disabled by contract). This loop —
                // not the OnHeaders handler — is the arm site because it
                // keeps firing after header traffic stops, which is exactly
                // when a snapshot-loaded node sits validating history.
                if (ctx->block_download && ctx->chainstate) {
                    if (auto* lc = ctx->chainstate->GetAssumeUtxoLifecycle()) {
                        const auto st = lc->GetStatus(std::chrono::steady_clock::now());
                        const bool validating =
                            st.assumeutxo_active && !st.history_fully_validated && !st.fatal;
                        // Pre-base bodies exist only to feed background
                        // validation, which a profile without historical
                        // bodies (ios_utreexo phones) never runs.
                        const auto& config = GetConfig();
                        const bool wants_history = dinero::nodecore::RuntimeRetainsHistoricalBodies(
                            config.sync_profile, config.utreexo_stateless);
                        bool prioritize_orchard_history = false;
#ifdef DINERO_HAS_ORCHARD_P2P
                        // A snapshot imported after P2P start (every first run)
                        // makes the history workers due only now.
                        if (st.assumeutxo_active) EnsureSnapshotHistoryWorkers();
                        // Snapshot-born wallets need the independently verified
                        // Orchard activation prefix before they can issue an
                        // account. The peer receive loop also handles backfill
                        // bodies, so continuous backfill can starve the catalog
                        // transfer before the history worker can request its
                        // first body. Give either active transfer one bounded
                        // window long enough for the catalog and verified
                        // history on slower Windows disks, then resume
                        // validation if it cannot finish. The local
                        // history cache can be reverified after restart without
                        // receiving a new catalog manifest in this process.
                        if (validating && wants_history) {
                            const auto catalog = CatalogDownload();
                            const auto history = PhoneHistoryDownload();
                            const auto progress = history ? history->Observe() :
                                p2p::OrchardPhoneHistoryDownload::Progress{};
                            if ((catalog && catalog->InFlight()) ||
                                (progress.requested && !progress.ready)) {
                                    const auto now = std::chrono::steady_clock::now();
                                    if (!orchard_history_priority_since) {
                                        orchard_history_priority_since = now;
                                        if (logger_interface_) logger_interface_->info(
                                            "[P2PService] Prioritizing Orchard wallet history over snapshot body backfill for up to 45 minutes");
                                    }
                                    prioritize_orchard_history =
                                        now - *orchard_history_priority_since < std::chrono::minutes(45);
                            }
                        }
#endif
                        // Local file errors stop replay without declaring the snapshot
                        // invalid. Do not re-arm downloads for a stopped worker.
                        if (validating && wants_history && st.snapshot_base_height > 0 &&
                            !prioritize_orchard_history &&
                            ctx->chainstate->GetBackgroundValidationProgress().status !=
                                ChainstateService::BackgroundValidationStatus::Failed) {
                            ctx->block_download->EnableBackfill(
                                1, st.snapshot_base_height, st.snapshot_base_block);
                        } else {
                            ctx->block_download->DisableBackfill();
                        }
                    }
                }
                if (ctx->block_download) {
                    ctx->block_download->Tick();
                }
                if (ctx->parallel_block_download) {
                    ctx->parallel_block_download->processQueue();
                }

                // #298 no-progress hang watchdog. Hosted HERE, in the
                // always-running scheduler tick loop, on purpose: it is
                // INDEPENDENT of the bg-validation thread, so it still fires
                // when that thread is the one parked (the incident). The
                // lifecycle stall watchdog is driven only from inside the
                // bg-validation worker's Tick(), so it goes silent if that
                // worker wedges; this one does not. Diagnose only — it never
                // restarts anything.
                if (ctx->chainstate) {
                    ctx->chainstate->CheckHangWatchdog();
                    more_to_connect = ctx->chainstate->PumpReplayMetadataRecovery();
                }

                // P1 reorg fix: Periodic ActivateBestChain safety net (every 30s).
                // Only fires when header chain is ahead of active tip (fork detected).
                if (++activate_tick_counter >= 6) {  // 5s × 6 = 30s
                    activate_tick_counter = 0;
                    if (ctx->chainstate && ctx->header_chain) {
                        // #441: copy under the selector's lock.
                        consensus::HeaderIndexEntry best_copy{};
                        const bool have_best = ctx->header_chain->GetBestHeaderCopy(best_copy);
                        const auto active_height = ctx->chainstate->GetPublishedTipHeight();
                        if (have_best && active_height && best_copy.height > *active_height) {
                            if (logger_interface_) {
                                logger_interface_->info("[P1] Periodic reorg check: header=" +
                                    std::to_string(best_copy.height) + " > active=" +
                                    std::to_string(*active_height) + " — triggering ActivateBestChain");
                            }
                            ctx->chainstate->ActivateBestChain();
                        }
                    }
                }
                if (ctx->chainstate) ctx->chainstate->AnnounceNewTip();
            }

            if (p2p_mgr_) {
                auto now = std::chrono::steady_clock::now();

                if (now - last_invariant_check >= std::chrono::seconds(60)) {
                    last_invariant_check = now;
                    network::NetworkInvariants checker(p2p_mgr_.get());
                    const auto violations = checker.checkAll();
                    for (const auto& violation : violations) {
                        const std::string message =
                            "[P2P_INVARIANT] " + violation.invariant_name + ": " + violation.description;
                        if (!logger_interface_) {
                            continue;
                        }
                        if (violation.severity == "CRITICAL") {
                            logger_interface_->error(message);
                        } else if (violation.severity == "WARNING") {
                            logger_interface_->warning(message);
                        } else {
                            logger_interface_->info(message);
                        }
                    }
                }

                // Anchor peer auto-reconnect: ensure anchor peers stay connected.
                // 2026-09-16: must never fire in connect-only mode (-connect=<peer>)
                // — that flag is documented to make outbound connections
                // exclusively to the specified peer(s). Start() already skips the
                // hardcoded/DNS-seed/peers.dat bootstrap for connect-only; this
                // periodic probe is a separate path that was dialing the compiled-in
                // anchor list unconditionally, silently violating that guarantee a
                // few minutes after startup on any network with a non-empty anchor
                // list (mainnet/testnet — regtest's anchor list is empty, which is
                // why no existing regtest test caught this).
                if (now - last_reconnect_probe_ >= reconnect_probe_interval_ &&
                    dinero::daemon::shouldRunAnchorAutoReconnect(
                        config_ ? config_->GetString("p2p.connect", "") : "")) {
                    auto anchors = dinero::config::getAnchorPeers(Params().name);
                    uint16_t anchor_port = Params().p2p_port;
                    auto connected_peers = p2p_mgr_->get_connected_peers();
                    for (const auto& anchor : anchors) {
                        // Never reconnect to an anchor that resolves to a local interface —
                        // self-loops poison the BlockDownloadScheduler (see LocalInterfaceIps).
                        if (IsLocalInterfaceIp(anchor.hostname)) {
                            continue;
                        }
                        uint16_t port = (anchor.port != 0) ? anchor.port : anchor_port;
                        if (!dinero::daemon::hasConnectedOutboundAnchor(
                                connected_peers, anchor.hostname, port)) {
                            if (p2p_mgr_->connect_to_peer(anchor.hostname, port)) {
                                if (logger_interface_) {
                                    logger_interface_->info("[P2PService] Reconnecting anchor peer: " +
                                                            anchor.hostname + ":" + std::to_string(port));
                                }
                            }
                        }
                    }
                }

                if (now - last_reconnect_probe_ >= reconnect_probe_interval_) {
                    last_reconnect_probe_ = now;

                    const size_t peer_count = p2p_mgr_->get_peer_count();
                    if (peer_count == 0 && !reconnect_targets_.empty()) {
                        const size_t attempts = std::min<size_t>(3, reconnect_targets_.size());
                        size_t kick_count = 0;

                        for (size_t i = 0; i < attempts; ++i) {
                            const size_t idx = (reconnect_cursor + i) % reconnect_targets_.size();
                            const auto& target = reconnect_targets_[idx];
                            if (p2p_mgr_->connect_to_peer(target.first, target.second)) {
                                ++kick_count;
                            }
                        }

                        reconnect_cursor = (reconnect_cursor + attempts) % reconnect_targets_.size();
                        if (logger_interface_) {
                            logger_interface_->info("[P2PService] Zero-peer reconnect kick: attempts=" +
                                                    std::to_string(attempts) + ", accepted=" +
                                                    std::to_string(kick_count));
                        }
                    }
                }

                MaybeRunDynamicP2PActiveChurn(now);

                // A burst's final INV may have been coalesced inside the
                // minimum interval.  Always issue that trailing refresh; an
                // immediate-only throttle can permanently miss the last tip.
                FlushTrailingHeaderRefreshes(now);

                // issue #214: detect a frozen best-header (lost announcements on
                // stale connections) and recover in-daemon (re-getheaders /
                // rotate stalest peer) instead of relying on an external restart.
                MaybeRecoverStaleTip(now);

                MaybeRepeatWaitingPayments(now);
            }
            // Stored blocks of a better branch are waiting: come back soon.
            scheduler_tick_pause_.For(more_to_connect ? std::chrono::milliseconds(250)
                                                      : scheduler_tick_interval_);
        }

        if (logger_interface_) {
            logger_interface_->info("[P2PService] Scheduler tick loop stopped");
        }
    });
}

bool P2PService::SendHeadersRefreshNow(const std::string& peer_addr) {
    return RequestHeaders(peer_addr, consensus::HeaderRequestMode::REFRESH,
                          "announcement-refresh");
}

bool P2PService::RequestHeaders(const std::string& peer_addr,
                                consensus::HeaderRequestMode mode,
                                const char* reason) {
    if (!p2p_mgr_) {
        return false;
    }

    auto* ctx = DaemonContext::instance();
    if (!ctx || !ctx->header_sync) {
        return false;
    }

    const uint64_t peer_id = daemon::HeaderPeerId(peer_addr);
    const bool sent = ctx->header_sync->RequestHeadersFromPeer(peer_id, mode);
    if (logger_interface_) {
        const auto stats = ctx->header_sync->GetStats();
        const std::string why = reason ? reason : "unspecified";
        if (sent) {
            logger_interface_->info(
                "[HeaderSync] getheaders sent peer=" + peer_addr +
                " reason=" + why +
                " best_header=" + std::to_string(stats.local_best_height) +
                " peer_best=" + std::to_string(stats.peer_best_height));
        } else if (stats.current_sync_peer != 0) {
            // #738 follow-up (audit 2026-09-14, HIGH-2): a refusal because
            // another request owns the single flight used to be DEBUG-only,
            // which hid a silent peer pinning the flight (and every recovery
            // probe with it). Warn with the owner and the flight age, at most
            // once per minute so a wedged flight cannot flood the log.
            const int64_t now_s = std::chrono::duration_cast<std::chrono::seconds>(
                                      std::chrono::steady_clock::now().time_since_epoch()).count();
            int64_t last_s = inflight_refusal_warning_last_s_.load(std::memory_order_relaxed);
            const bool warn_now = (now_s - last_s >= 60) &&
                inflight_refusal_warning_last_s_.compare_exchange_strong(
                    last_s, now_s, std::memory_order_relaxed);
            std::string owner_addr = "?";
            if (p2p_mgr_) {
                for (const auto& peer : p2p_mgr_->get_connected_peers()) {
                    if (daemon::HeaderPeerId(peer.to_string()) == stats.current_sync_peer) {
                        owner_addr = peer.to_string();
                        break;
                    }
                }
            }
            const std::string line =
                "[HeaderSync] getheaders not sent peer=" + peer_addr +
                " reason=" + why + ": request flight already owned by " + owner_addr +
                " (peer_id=" + std::to_string(stats.current_sync_peer) + ") for " +
                std::to_string(stats.current_sync_age_ms / 1000) + "s state=" +
                std::to_string(static_cast<int>(stats.state));
            if (warn_now) {
                logger_interface_->warning(line);
            } else {
                logger_interface_->debug(line);
            }
        } else {
            logger_interface_->debug(
                "[HeaderSync] getheaders not sent peer=" + peer_addr +
                " reason=" + why + " state=" +
                std::to_string(static_cast<int>(stats.state)) +
                " (ineligible or transport failure)");
        }
    }
    return sent;
}

void P2PService::NoteBlockAnnouncement(const std::string& peer_addr,
                                       const uint256& block_hash) {
    auto* ctx = DaemonContext::instance();
    if (!ctx || !ctx->header_chain || !ctx->header_sync) {
        return;
    }
    auto* sync = ctx->header_sync->GetSyncManager();
    if (!sync) {
        return;
    }
    const uint64_t peer_id = daemon::HeaderPeerId(peer_addr);
    consensus::HeaderIndexEntry entry{};
    if (ctx->header_chain->GetHeaderCopy(block_hash, entry)) {
        sync->NotePeerHasHeader(peer_id, entry.height, block_hash);
        if (p2p_mgr_) {
            p2p_mgr_->update_peer_height(peer_addr, entry.height);
            p2p_mgr_->update_peer_synced_headers(peer_addr, entry.height);
        }
        return;
    }
    const uint32_t known_height = sync->PeerBestHeight(peer_id);
    sync->NotePeerAnnouncedUnknownBlock(peer_id);
    const uint32_t height = sync->PeerBestHeight(peer_id);
    std::lock_guard<std::mutex> lock(header_refresh_mutex_);
    auto& announced = announced_blocks_[peer_addr];
    // A height that was known before is no guess and is never taken back.
    if (height > known_height) announced.guessed_height = height;
    announced.hash = block_hash;
}

void P2PService::SettleAnnouncedHeights() {
    auto* ctx = DaemonContext::instance();
    auto* sync = ctx && ctx->header_chain && ctx->header_sync
        ? ctx->header_sync->GetSyncManager() : nullptr;
    if (!sync) return;
    std::vector<std::pair<std::string, AnnouncedBlock>> waiting;
    {
        std::lock_guard<std::mutex> lock(header_refresh_mutex_);
        waiting.assign(announced_blocks_.begin(), announced_blocks_.end());
    }
    for (const auto& [peer_addr, block] : waiting) {
        consensus::HeaderIndexEntry entry{};
        if (!ctx->header_chain->GetHeaderCopy(block.hash, entry)) continue;
        const uint64_t peer_id = daemon::HeaderPeerId(peer_addr);
        // Left at the guess, a peer whose block is only beside ours looks as
        // if it withheld a header, and is not asked for the next one for 30 s.
        if (entry.height < block.guessed_height &&
            sync->PeerBestHeight(peer_id) == block.guessed_height) {
            sync->UpdatePeerBest(peer_id, entry.height, block.hash);
        }
        std::lock_guard<std::mutex> lock(header_refresh_mutex_);
        const auto it = announced_blocks_.find(peer_addr);
        if (it != announced_blocks_.end() && it->second.hash == block.hash) announced_blocks_.erase(it);
    }
}

void P2PService::RequestHeadersRefreshForBlockAnnouncement(
        const std::string& peer_addr) {
    const auto now = std::chrono::steady_clock::now();
    daemon::HeaderRefreshAction action;
    {
        std::lock_guard<std::mutex> lock(header_refresh_mutex_);
        action = daemon::noteHeaderAnnouncement(
            now, header_refresh_minimum_interval_, header_refresh_states_[peer_addr]);
    }

    if (action == daemon::HeaderRefreshAction::QUEUE_TRAILING) {
        if (logger_interface_) {
            logger_interface_->debug(
                "[P2PService] Coalesced block announcement into trailing getheaders for " +
                peer_addr);
        }
        return;
    }

    if (!SendHeadersRefreshNow(peer_addr)) {
        // A failed immediate send must not consume the only refresh hint.
        std::lock_guard<std::mutex> lock(header_refresh_mutex_);
        header_refresh_states_[peer_addr].trailing_request_pending = true;
    }
}

void P2PService::FlushTrailingHeaderRefreshes(
        std::chrono::steady_clock::time_point now) {
    std::vector<std::string> peers;
    {
        std::lock_guard<std::mutex> lock(header_refresh_mutex_);
        for (auto& [peer_addr, state] : header_refresh_states_) {
            if (daemon::takeTrailingHeaderRefresh(
                    now, header_refresh_minimum_interval_, state)) {
                peers.push_back(peer_addr);
            }
        }
    }

    for (const auto& peer_addr : peers) {
        if (SendHeadersRefreshNow(peer_addr)) {
            if (logger_interface_) {
                logger_interface_->info(
                    "[P2PService] Sent trailing getheaders for coalesced block announcements to " +
                    peer_addr);
            }
            continue;
        }

        std::lock_guard<std::mutex> lock(header_refresh_mutex_);
        header_refresh_states_[peer_addr].trailing_request_pending = true;
    }
}

void P2PService::MaybeRepeatWaitingPayments(std::chrono::steady_clock::time_point now) {
    // Slow on a real network: every peer answers for every payment it lacks.
    const std::chrono::seconds every(Params().name == "regtest" ? 60 : 600);
    if (now - last_payment_repeat_ < every) return;
    last_payment_repeat_ = now;
    try {
        auto* ctx = DaemonContext::instance();
        if (!ctx || !ctx->mempool) return;
        MempoolService::AcquirePoolUse(ctx->mempool)->Pool().refreshSaved();
        if (ctx->tx_relay) ctx->tx_relay->OfferWaitingTxs("");
    } catch (const std::exception& error) { // For example while the node stops.
        if (logger_interface_)
            logger_interface_->warning(std::string("[P2PService] Waiting payments not repeated: ") + error.what());
    }
}

void P2PService::MaybeRecoverStaleTip(std::chrono::steady_clock::time_point now) {
    // issue #214: detect a frozen best-header (the node stopped LEARNING about
    // new blocks — lost inv/headers announcements on stale long-lived
    // connections) and recover without an external restart.
    if (!p2p_mgr_) {
        return;
    }
    auto* ctx = DaemonContext::instance();
    if (!ctx || !ctx->chainstate || !ctx->header_chain) {
        return;
    }

    // #441: copy under the selector's lock.
    consensus::HeaderIndexEntry best_copy{};
    const uint32_t best_h =
        ctx->header_chain->GetBestHeaderCopy(best_copy) ? best_copy.height : 0;
    const size_t peer_count = p2p_mgr_->get_peer_count();

    // The WHEN-to-act decision is a pure state machine (unit-tested in
    // test_stale_tip_recovery.cpp). Everything below only runs when it says the
    // tip is stale enough to re-probe.
    // #738: the clock is keyed to headers learned FROM PEERS, not to best_h;
    // a pool extending its own minority branch must still probe on schedule.
    const uint64_t peer_header_events = peer_header_events_.load(std::memory_order_relaxed);
    if (daemon::decideStaleTipAction(best_h, peer_header_events, peer_count, now,
                                     staleness_threshold_, staleness_getheaders_interval_,
                                     stale_tip_state_) !=
        daemon::StaleTipAction::SEND_GETHEADERS) {
        return;
    }

    const auto stale_secs = std::chrono::duration_cast<std::chrono::seconds>(
        now - stale_tip_state_.last_header_advance_time).count();

    // Recovery: probe connected peers. The manager permits only one request
    // flight, so the first eligible peer wins and late responses cannot reset
    // its continuation.
    // peers answer it even when their announcement (push) path to us has gone
    // quiet — this recovers the common "lost announcements" stall without
    // dropping any connection.
    //
    // Send per-peer with the SYNCHRONOUS send_to_peer(), NOT broadcast_message():
    // the async broadcast outbox can silently drop messages under congestion,
    // and a recovery probe must actually reach peers precisely when the node is
    // wedged. Mirrors the block-getdata callback in daemon_app.cpp.
    //
    // #738: only the first eligible peer wins the single flight, so rotate the
    // starting index per attempt; otherwise a multi-peer node re-asks the same
    // peer forever and never reaches the one holding the heavier branch.
    int sent = 0;
    const auto peers = p2p_mgr_->get_connected_peers();
    if (!peers.empty()) {
        const std::size_t start = stale_probe_cursor_++ % peers.size();
        for (std::size_t i = 0; i < peers.size(); ++i) {
            const auto& peer = peers[(start + i) % peers.size()];
            if (RequestHeaders(
                    peer.to_string(),
                    consensus::HeaderRequestMode::STALE_TIP_RECOVERY,
                    "stale-tip-recovery")) {
                ++sent;
            }
        }
    }
    if (logger_interface_) {
        logger_interface_->warning(
            "[P2PService] Stale tip: no headers learned from any peer for " +
            std::to_string(stale_secs) + "s (best header " + std::to_string(best_h) +
            ") — re-issued getheaders to " +
            std::to_string(sent) + "/" + std::to_string(peer_count) +
            " peers (attempt " + std::to_string(stale_tip_state_.staleness_getheaders_count) + ")");
    }

    // NOTE: a stalest-peer rotation tier (disconnect the longest-silent peer to
    // force a fresh connection) is deliberately deferred — getheaders-refresh is
    // the safe v1, and the external height-watchdog backstops the rare case of a
    // genuinely dead connection that won't answer getheaders. Revisit rotation
    // once this is confirmed against a real stall (issue #214).
}

void P2PService::MaybeRequestHeadersForPeerTip(const std::string& peer_addr,
                                               uint32_t peer_height,
                                               const char* reason) {
    if (!p2p_mgr_ || !chainstate_ || peer_height == 0) {
        return;
    }

    auto* ctx = DaemonContext::instance();
    if (!ctx || !ctx->chainstate) {
        return;
    }

    // #441: copy under the selector's lock.
    consensus::HeaderIndexEntry best_header_copy{};
    const bool have_best_header =
        ctx->header_chain && ctx->header_chain->GetBestHeaderCopy(best_header_copy);
    const auto active_height = ctx->chainstate->GetPublishedTipHeight();
    const uint32_t best_header_height = have_best_header ? best_header_copy.height : 0;
    const uint32_t known_height = std::max(best_header_height,
        active_height ? *active_height : chainstate_->getBlockHeight());

    chainstate_->UpdateNetworkHeight(peer_height);

    if (peer_height <= known_height) {
        if (ctx->block_download && ctx->header_chain && have_best_header && active_height &&
            best_header_copy.height > *active_height &&
            ctx->block_download->HasSendGetDataCallback()) {
            ctx->block_download->OnHeadersProcessed();
            ctx->block_download->Tick();
        }
        return;
    }

    {
        std::lock_guard<std::mutex> lock(peer_tip_getheaders_mutex_);
        const auto last_it = last_peer_tip_getheaders_height_.find(peer_addr);
        if (last_it != last_peer_tip_getheaders_height_.end() &&
            peer_height <= last_it->second) {
            return;
        }
    }

    if (ctx->header_sync) {
        uint256 peer_best_hash;
        peer_best_hash.SetNull();
        ctx->header_sync->GetSyncManager()->UpdatePeerBest(
            daemon::HeaderPeerId(peer_addr), peer_height, peer_best_hash);
    }

    const bool sent = RequestHeaders(
        peer_addr, consensus::HeaderRequestMode::SYNCHRONIZATION, reason);
    if (sent) {
        {
            std::lock_guard<std::mutex> lock(peer_tip_getheaders_mutex_);
            last_peer_tip_getheaders_height_[peer_addr] = peer_height;
        }
        if (logger_interface_) {
            logger_interface_->info(
                "[P2PService] Peer " + peer_addr + " reports higher tip " +
                std::to_string(peer_height) + " (" + std::string(reason ? reason : "height-update") +
                ", known=" + std::to_string(known_height) + ") — requested headers");
        }
    } else if (logger_interface_) {
        logger_interface_->debug(
            "[P2PService] Peer " + peer_addr + " reports higher tip " +
            std::to_string(peer_height) +
            " but no getheaders was sent (another request may own the flight)");
    }
}

void P2PService::StopSchedulerTickLoop() {
    scheduler_tick_running_.store(false, std::memory_order_relaxed);
    scheduler_tick_pause_.Stop();
    if (scheduler_tick_thread_.joinable()) {
        scheduler_tick_thread_.join();
    }
}

void P2PService::StartPortMappingIfEnabled() {
    if (!config_ || !p2p_mgr_) {
        return;
    }

    const std::string mode_value = config_->GetString("p2p.portmap", "");
    const bool upnp_enabled = config_->GetBool("p2p.upnp", false);
    const bool natpmp_enabled = config_->GetBool("p2p.natpmp", false);
    auto mode = network::ParsePortMappingMode(mode_value, upnp_enabled, natpmp_enabled);
    {
        std::lock_guard<std::mutex> lock(port_mapping_status_mutex_);
        port_mapping_requested_ = !mode_value.empty() || upnp_enabled || natpmp_enabled;
        port_mapping_active_ = false;
        if (p2p_mgr_) p2p_mgr_->set_port_mapping_active(false);  // Gap 2 A.1 mirror
        port_mapping_mode_ = network::PortMappingModeName(mode);
        port_mapping_protocol_.clear();
        port_mapping_external_address_.clear();
        port_mapping_external_port_ = 0;
        port_mapping_message_ = port_mapping_requested_ ? "pending" : "not requested";
    }

    if (mode_value.empty() && !upnp_enabled && !natpmp_enabled) {
        return;
    }

    if (mode == network::PortMappingMode::Disabled) {
        {
            std::lock_guard<std::mutex> lock(port_mapping_status_mutex_);
            port_mapping_message_ = "disabled";
        }
        if (logger_interface_) {
            logger_interface_->info("[P2PService] P2P port mapping disabled");
        }
        return;
    }

    const bool listen_enabled = config_->GetBool("p2p.listen", true);
    if (!listen_enabled) {
        {
            std::lock_guard<std::mutex> lock(port_mapping_status_mutex_);
            port_mapping_message_ = "requested but listen=0";
        }
        if (logger_interface_) {
            logger_interface_->warning("[P2PService] P2P port mapping requested but listen=0; skipping");
        }
        return;
    }

    if (!p2p_mgr_->WaitUntilListening(std::chrono::seconds(5))) {
        {
            std::lock_guard<std::mutex> lock(port_mapping_status_mutex_);
            port_mapping_message_ = "requested but listener was not ready";
        }
        if (logger_interface_) {
            logger_interface_->warning("[P2PService] P2P port mapping requested but listener is not ready; skipping");
        }
        return;
    }

    network::PortMappingConfig portmap_config;
    portmap_config.mode = mode;
    portmap_config.internal_port = p2p_mgr_->get_listen_port();
    portmap_config.external_port = static_cast<uint16_t>(
        config_->GetInt("p2p.external_port", portmap_config.internal_port));
    portmap_config.lifetime_seconds = config_->GetInt("p2p.portmap_lifetime", 7200);
    const int discovery_timeout_seconds = std::max(
        5, config_->GetInt("p2p.portmap_discovery_timeout", 45));
    {
        std::lock_guard<std::mutex> lock(port_mapping_status_mutex_);
        port_mapping_external_port_ = portmap_config.external_port;
        port_mapping_message_ = "discovering (background)";
    }

    if (logger_interface_) {
        logger_interface_->info("[P2PService] P2P port mapping discovery dispatched in background (" +
                                network::PortMappingModeName(mode) + ", timeout " +
                                std::to_string(discovery_timeout_seconds) + "s)");
    }

    const int retry_seconds = std::max(
        30, config_->GetInt("p2p.portmap_retry_seconds", 300));

    // Start() stops any previous worker first, bounded. The worker reaches
    // this service only inside state->WithOwner(), and does all router I/O
    // outside it, so StopPortMapping can abandon a worker stuck in a router
    // call without the worker ever touching this service afterwards.
    port_mapping_worker_.Start([this, portmap_config, mode,
                                discovery_timeout_seconds,
                                retry_seconds](
                                   const std::shared_ptr<network::BoundedWorker::State>& state) mutable {
        network::PortMappingSession session;
        std::string advertised_host;
        uint16_t advertised_port = 0;
        bool mapped_once = false;

        while (!state->Cancelled()) {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::seconds(discovery_timeout_seconds);
            portmap_config.should_abort = [state, deadline]() {
                return state->Cancelled() ||
                       std::chrono::steady_clock::now() >= deadline;
            };

            const auto result = session.Start(portmap_config);
            if (state->Cancelled()) break;

            const bool timed_out = std::chrono::steady_clock::now() >= deadline;
            if (timed_out) session.Stop();
            std::string next_host;
            uint16_t next_port = 0;
            const bool have_advertise = result.success &&
                !result.external_address.empty() &&
                ParseEndpoint(result.external_address, portmap_config.external_port,
                              &next_host, &next_port);

            // Publish under WithOwner only: no router I/O in here.
            const bool owner_present = state->WithOwner([&] {
                {
                    std::lock_guard<std::mutex> lock(port_mapping_status_mutex_);
                    ++port_mapping_attempts_;
                    port_mapping_active_ = result.success && !timed_out;
                    if (port_mapping_active_ && mapped_once) ++port_mapping_renewals_;
                    if (p2p_mgr_) p2p_mgr_->set_port_mapping_active(port_mapping_active_);
                    port_mapping_protocol_ = port_mapping_active_ ? result.protocol : "";
                    port_mapping_external_address_ = port_mapping_active_
                        ? result.external_address : "";
                    if (timed_out) {
                        port_mapping_message_ = "discovery timed out after " +
                            std::to_string(discovery_timeout_seconds) + "s; retry scheduled";
                    } else if (port_mapping_active_) {
                        port_mapping_message_ = result.message + "; automatic renewal armed";
                    } else {
                        port_mapping_message_ =
                            (result.message.empty() ? "unavailable" : result.message) +
                            "; retry scheduled";
                    }
                }

                if (!advertised_host.empty() &&
                    (!have_advertise || advertised_host != next_host || advertised_port != next_port) &&
                    p2p_mgr_) {
                    p2p_mgr_->remove_explicit_advertised_address(advertised_host,
                                                                 advertised_port);
                    advertised_host.clear();
                    advertised_port = 0;
                }
                if (have_advertise && !timed_out && p2p_mgr_) {
                    p2p_mgr_->add_advertised_address(next_host, next_port, /*learned=*/false,
                                                     dinero::p2p::CandidateSource::PortMapping);
                    advertised_host = next_host;
                    advertised_port = next_port;
                }

                if (logger_interface_) {
                    if (result.success && !timed_out) {
                        logger_interface_->info(
                            "[P2PService] P2P port mapping " +
                            std::string(mapped_once ? "renewed" : "established") + " via " +
                            result.protocol + ": " + result.message);
                    } else {
                        logger_interface_->warning(
                            "[P2PService] P2P port mapping unavailable (" +
                            network::PortMappingModeName(mode) + "): " +
                            (timed_out ? "discovery timeout" : result.message) +
                            "; retrying in " + std::to_string(retry_seconds) + "s");
                    }
                }
            });
            if (!owner_present) break;
            mapped_once = mapped_once || (result.success && !timed_out);

            const auto delay = network::PortMappingNextActionDelay(
                result.success && !timed_out,
                portmap_config.lifetime_seconds,
                retry_seconds);
            state->WaitCancelled(std::chrono::duration_cast<std::chrono::milliseconds>(delay));
        }

        session.Stop();
        if (!advertised_host.empty()) {
            state->WithOwner([&] {
                if (p2p_mgr_) {
                    p2p_mgr_->remove_explicit_advertised_address(advertised_host,
                                                                 advertised_port);
                }
            });
        }
    });
}

void P2PService::StopPortMapping() {
    // Cancel, then wait a bounded time. miniupnpc and libnatpmp calls cannot
    // be interrupted, and a router that never answers must not hold up
    // shutdown past the watchdog. A worker still blocked is abandoned: it
    // can no longer reach this service, and its mapping lease expires.
    if (port_mapping_worker_.Stop() == network::BoundedWorker::StopResult::Abandoned &&
        logger_interface_) {
        logger_interface_->warning(
            "[P2PService] Port mapping worker still waiting on the router; leaving it behind");
    }

    {
        std::lock_guard<std::mutex> lock(port_mapping_status_mutex_);
        port_mapping_active_ = false;
        if (p2p_mgr_) p2p_mgr_->set_port_mapping_active(false);  // Gap 2 A.1 mirror
        port_mapping_protocol_.clear();
        if (port_mapping_requested_) {
            port_mapping_message_ = "stopped";
        }
    }
}

bool P2PService::Init(DaemonContext& ctx) {
    // Wire dependencies from context
    logger_ = std::dynamic_pointer_cast<LoggerService>(ctx.logger);
    // Use dedicated p2p logger if available, fallback to shared logger
    logger_interface_ = ctx.p2p_logger ? ctx.p2p_logger : ctx.logger_interface;
    config_ = std::dynamic_pointer_cast<ConfigService>(ctx.config);
    chainstate_ = std::dynamic_pointer_cast<ChainstateService>(ctx.chainstate);
    mempool_ = std::dynamic_pointer_cast<MempoolService>(ctx.mempool);
    prune_ = ctx.prune;
    address_manager_ = ctx.address_manager;

    if (!logger_interface_) {
        throw std::runtime_error("[P2PService] Logger interface dependency missing");
    }
    if (!config_) {
        logger_interface_->error("[P2PService] Config dependency missing");
        return false;
    }

    // Note: Chainstate and Mempool are optional during Init
    // They will be wired in Start() when available

    // Get P2P configuration from config
    listen_port_ = static_cast<uint16_t>(config_->P2PPort());
    external_ip_ = config_->GetString("externalip", "");
    onion_proxy_ = config_->GetString("p2p.onion", "");
    external_onion_proxy_ = onion_proxy_;
    onion_proxy_configured_ = !onion_proxy_.empty();
    onion_proxy_auto_detected_ = false;
    onion_proxy_reachable_ = false;
    onion_proxy_message_ = onion_proxy_configured_ ? "configured, not probed yet" : "disabled";
    offline_mode_ = config_->GetBool("p2p.offline", false);

    // issue #214: regtest-only overrides for the in-daemon staleness-recovery
    // clock, so an integration test can exercise the 600s default in seconds.
    // Gated to regtest (like the announce-suppression hook) so these test-only
    // env vars can never alter staleness behavior on a real mainnet/testnet node.
    // A real ops tuning knob, if ever wanted, belongs in a proper config option.
    if (Params().name == "regtest") {
    if (const char* env = std::getenv("DINERO_TEST_STALENESS_THRESHOLD_SECS")) {
        try {
            staleness_threshold_ = std::chrono::seconds(std::max(1, std::stoi(env)));
            if (logger_interface_) {
                logger_interface_->warning("[P2PService] Override: staleness_threshold=" +
                                           std::to_string(staleness_threshold_.count()) + "s");
            }
        } catch (const std::exception& e) {
            if (logger_interface_) {
                logger_interface_->warning(
                    "[P2PService] Ignoring malformed DINERO_TEST_STALENESS_THRESHOLD_SECS: " +
                    std::string(e.what()));
            }
        }
    }
    if (const char* env = std::getenv("DINERO_TEST_STALENESS_GETHEADERS_INTERVAL_SECS")) {
        try {
            staleness_getheaders_interval_ = std::chrono::seconds(std::max(1, std::stoi(env)));
            if (logger_interface_) {
                logger_interface_->warning("[P2PService] Override: staleness_getheaders_interval=" +
                                           std::to_string(staleness_getheaders_interval_.count()) + "s");
            }
        } catch (const std::exception& e) {
            if (logger_interface_) {
                logger_interface_->warning(
                    "[P2PService] Ignoring malformed DINERO_TEST_STALENESS_GETHEADERS_INTERVAL_SECS: " +
                    std::string(e.what()));
            }
        }
    }
    }  // regtest-only staleness overrides

    // Get datadir for peers.dat persistence
    std::string datadir = config_->DataDir();
    peers_file_path_ = datadir + "/peers.dat";
    relay_hints_file_path_ = datadir + "/relay_hints.dat";
    relay_service_policy_path_ = datadir + "/relay_service_policy";
    if (const auto persisted = ReadRelayPolicy(relay_service_policy_path_)) {
        relay_service_status_ = *persisted;
    }
    relay_quota_path_ = datadir + "/relay_quota";

    // Parse seed nodes from config (support both addnode and connect)
    std::string addnode = config_->GetString("addnode", "");
    std::string connect = config_->GetString("p2p.connect", "");

    // Parse addnode addresses
    if (!addnode.empty()) {
        // Support comma-separated seed nodes
        std::istringstream ss(addnode);
        std::string node;
        while (std::getline(ss, node, ',')) {
            if (!node.empty()) {
                seed_nodes_.push_back(node);
            }
        }
    }

    // Parse connect addresses (--connect flag)
    if (!connect.empty()) {
        // Support comma-separated seed nodes
        std::istringstream ss(connect);
        std::string node;
        while (std::getline(ss, node, ',')) {
            if (!node.empty()) {
                seed_nodes_.push_back(node);
                logger_interface_->info("[P2PService] Will connect to: " + node);
            }
        }
    }

    logger_interface_->info("[P2PService] Initializing P2P networking...");
    logger_interface_->info("[P2PService]   Listen port: " + std::to_string(listen_port_));
    logger_interface_->info("[P2PService]   External IP: " + (external_ip_.empty() ? "(auto-detect)" : external_ip_));
    logger_interface_->info("[P2PService]   Onion proxy: " + (onion_proxy_.empty() ? "(disabled)" : onion_proxy_));
    logger_interface_->info("[P2PService]   Peers database: " + peers_file_path_);
    logger_interface_->info("[P2PService]   Seed nodes: " + std::to_string(seed_nodes_.size()));
    logger_interface_->info("[P2PService]   Offline mode: " + std::string(offline_mode_ ? "true" : "false"));

    try {
        tor_mode_ = LowerAscii(config_->GetString("p2p.tor_mode", "automatic"));
        embedded_tor_path_ = config_->GetString("p2p.embedded_tor_path", "");
        if (tor_mode_ == "automatic" && !embedded_tor_path_.empty()) {
            embedded_tor_ = std::make_unique<network::EmbeddedTorProcess>(
                embedded_tor_path_, datadir + "/tor");
            const bool requested = network::TorOptInStore(
                datadir + "/onion_service_enabled").Read().value_or(
                    config_->GetBool("p2p.listen_onion", false));
            if (requested && config_->GetBool("p2p.listen", true)) {
                const auto embedded = embedded_tor_->Start();
                if (embedded.running) {
                    onion_proxy_ = "127.0.0.1:" + std::to_string(embedded.socks_port);
                } else {
                    logger_interface_->warning("[P2PService] " + embedded.message);
                }
            }
        }
        // Create P2PManager instance
        p2p_mgr_ = std::make_unique<::P2PManager>(listen_port_, external_ip_);
        // Configure the version string once, before connections or RPC readers start.
        const auto profile = LowerAscii(config_->GetString("sync-profile", ""));
        advertised_user_agent_ = p2p_mgr_->get_user_agent();
        if (profile == "ios_utreexo") {
            advertised_user_agent_ = "/dinerod-ios-utreexo/";
        } else if (profile == "mac_fullblock") {
            advertised_user_agent_ = "/dinerod-mac-fullblock/";
        }
        const auto name = config_->GetString("p2p.name", "");
        if (!name.empty()) {
            if (!p2p::ValidPeerName(name)) {
                logger_interface_->error("[P2PService] Invalid p2p.name. Use up to 24 ASCII letters, "
                                         "digits, hyphens, underscores or single interior spaces.");
                return false;
            }
            advertised_user_agent_.insert(advertised_user_agent_.size() - 1, " (" + name + ")");
        }
        p2p_mgr_->set_user_agent(advertised_user_agent_);
        logger_interface_->info("[P2PService] User agent set to " + advertised_user_agent_);
        p2p_mgr_->set_listen_enabled(config_->GetBool("p2p.listen", true));
        const int max_connections = config_->GetInt("p2p.maxconnections", 125);
        if (max_connections < 1 || max_connections > 10000) {
            logger_interface_->error("[P2PService] maxconnections must be between 1 and 10000");
            return false;
        }
        p2p_mgr_->set_max_total_connections(static_cast<size_t>(max_connections));
        {
            ::P2PManager::RelayServiceLimits limits;
            limits.max_circuits = relay_service_status_.limits.max_circuits;
            limits.bandwidth_bytes_per_second =
                relay_service_status_.limits.bandwidth_bytes_per_second;
            limits.max_circuits_per_peer =
                relay_service_status_.limits.max_circuits_per_peer;
            limits.circuit_lifetime_seconds =
                relay_service_status_.limits.circuit_lifetime_seconds;
            limits.requests_per_peer_per_minute =
                relay_service_status_.limits.requests_per_peer_per_minute;
            p2p_mgr_->set_relay_service_limits(limits);
            p2p_mgr_->set_relay_service_enabled(IsRelayRoleEnabled());
            if (!relay_quota_path_.empty()) p2p_mgr_->set_relay_quota_path(relay_quota_path_);
        }
        // Verified reachable (dial-back) turns the relay role on in auto. The
        // service-flags provider reads IsRelayRoleEnabled() on every version,
        // so NODE_RELAY follows without a separate push.
        p2p_mgr_->set_reachability_changed_handler([this](bool reachable) {
            relay_verified_.store(reachable, std::memory_order_release);
            if (p2p_mgr_) p2p_mgr_->set_relay_service_enabled(IsRelayRoleEnabled());
            if (logger_interface_) {
                logger_interface_->info(std::string("[P2PService] Verified reachability ") +
                                        (reachable ? "gained" : "lost") + "; relay role " +
                                        (IsRelayRoleEnabled() ? "on" : "off"));
            }
        });
        p2p_mgr_->set_peer_height_updated_handler(
            [this](const std::string& peer_addr, uint32_t height) {
                MaybeRequestHeadersForPeerTip(peer_addr, height, "peer-height-update");
            });
        if (!onion_proxy_.empty()) {
            if (IsOnionAutoValue(onion_proxy_)) {
                const std::vector<std::pair<std::string, uint16_t>> candidates = {
                    {"127.0.0.1", 9050},
                    {"127.0.0.1", 9150}
                };
                std::vector<std::string> probe_messages;
                for (const auto& [candidate_host, candidate_port] : candidates) {
                    p2p_mgr_->set_onion_proxy(candidate_host, candidate_port, false);
                    std::string probe_message;
                    if (p2p_mgr_->probe_onion_proxy(&probe_message)) {
                        onion_proxy_auto_detected_ = true;
                        onion_proxy_reachable_ = true;
                        onion_proxy_message_ = "auto-detected " + probe_message;
                        onion_proxy_ = candidate_host + ":" + std::to_string(candidate_port);
                        logger_interface_->info("[P2PService] Onion transport " + onion_proxy_message_);
                        break;
                    }
                    probe_messages.push_back(probe_message);
                }
                if (!onion_proxy_reachable_) {
                    p2p_mgr_->set_onion_proxy("", 0, false);
                    onion_proxy_message_ =
                        "auto-detect did not find Tor SOCKS5 on 127.0.0.1:9050 or 127.0.0.1:9150";
                    if (!probe_messages.empty()) {
                        onion_proxy_message_ += " (" + probe_messages.front() + ")";
                    }
                    logger_interface_->warning("[P2PService] Onion transport " + onion_proxy_message_);
                }
            } else {
                std::string proxy_host;
                uint16_t proxy_port = 0;
                if (ParseEndpoint(onion_proxy_, 9050, &proxy_host, &proxy_port)) {
                    p2p_mgr_->set_onion_proxy(proxy_host, proxy_port);
                    std::string probe_message;
                    onion_proxy_reachable_ = p2p_mgr_->probe_onion_proxy(&probe_message);
                    onion_proxy_message_ = probe_message;
                    if (onion_proxy_reachable_) {
                        logger_interface_->info("[P2PService] Onion transport " + onion_proxy_message_);
                    } else {
                        logger_interface_->warning("[P2PService] Onion transport configured but unavailable: " +
                                                   onion_proxy_message_ +
                                                   "; onion peers will stay unreachable until Tor/SOCKS5 is available");
                    }
                } else {
                    onion_proxy_message_ = "invalid onion proxy endpoint: " + onion_proxy_;
                    logger_interface_->warning("[P2PService] Ignoring " + onion_proxy_message_);
                }
            }
        }

        // NAT traversal Phase 1A: load (or generate) the daemon's node-identity
        // keypair and hand it to P2PManager. Once present, perform_handshake
        // will exchange the proven `dineroid` message with NODE_DINERO_V2 peers.
        // Identity is stored in <datadir>/node_identity.dat. Failure is
        // tolerated — legacy handshake still works without identity, and the
        // relay subsystem in later phases is gated on identity_proven so it
        // simply won't engage on this node.
        {
            onion_service_requested_ =
                config_ && config_->GetBool("p2p.listen_onion", false) &&
                config_->GetBool("p2p.listen", true);
            std::string control_host;
            uint16_t control_port = 0;
            const std::string control = config_->GetString(
                "p2p.tor_control", "127.0.0.1:9051");
            const bool valid_control = ParseEndpoint(
                control, 9051, &control_host, &control_port);
            if (!valid_control) {
                logger_interface_->warning(
                    "[P2PService] Invalid torcontrol endpoint");
            }
            tor_onion_config_.control_host = control_host;
            tor_onion_config_.control_port = valid_control ? control_port : 0;
            tor_onion_config_.virtual_port = listen_port_;
            tor_onion_config_.target_port = listen_port_;
            tor_onion_config_.private_key_path = datadir + "/onion_service_key";
            tor_onion_config_.control_password = config_->GetString(
                "p2p.tor_control_password", "");
            external_tor_onion_config_ = tor_onion_config_;
            if (embedded_tor_ && embedded_tor_->status().running) {
                tor_onion_config_.control_host = "127.0.0.1";
                tor_onion_config_.control_port = embedded_tor_->status().control_port;
            }
            if (config_->GetBool("p2p.listen", true)) {
                onion_runtime_ = std::make_unique<network::TorRuntimeController>(
                    network::TorOptInStore(datadir + "/onion_service_enabled"),
                    [this]() {
                        return std::make_unique<network::TorOnionService>(tor_onion_config_);
                    },
                    [this](const std::string& address) {
                        if (p2p_mgr_) p2p_mgr_->add_advertised_address(
                            address, listen_port_, /*learned=*/true);
                    },
                    [this](const std::string& address) {
                        if (p2p_mgr_) p2p_mgr_->remove_explicit_advertised_address(
                            address, listen_port_);
                    });
                const auto onion_status = onion_runtime_->Initialize(
                    onion_service_requested_);
                onion_service_requested_ = onion_status.requested;
                if (onion_status.requested && !onion_status.active) {
                    logger_interface_->warning("[P2PService] " + onion_status.message);
                }
            }

            auto node_identity = std::make_shared<dinero::daemon::NodeIdentity>();
            const std::string datadir = config_ ? config_->DataDir() : std::string{};
            if (datadir.empty() || !node_identity->initialize(datadir)) {
                logger_interface_->warning(
                    "[P2PService] Could not load/generate node identity at " + datadir +
                    "; dineroid handshake will be skipped, relay subsystem disabled");
            } else {
                p2p_mgr_->set_node_identity(node_identity);
            }
        }

        // NAT traversal Phase C3 slice 4a: parse comma-separated relay
        // endpoints out of `relayregister` config and hand them to the
        // P2PManager. Format: "host:port,host:port,...". Whitespace is
        // tolerated. Empty (the default) means "no client-side
        // registration"; daemon still accepts inbound registrations
        // if NODE_RELAY is advertised.
        {
            const std::string raw = config_ ? config_->GetString("relayregister", "") : "";
            std::vector<std::string> endpoints;
            std::string cur;
            for (char c : raw) {
                if (c == ',') {
                    if (!cur.empty()) endpoints.push_back(cur);
                    cur.clear();
                } else if (!std::isspace(static_cast<unsigned char>(c))) {
                    cur.push_back(c);
                }
            }
            if (!cur.empty()) endpoints.push_back(cur);
            if (!endpoints.empty()) {
                p2p_mgr_->set_configured_relay_endpoints(endpoints);
                logger_interface_->info(
                    "[P2PService] Configured " + std::to_string(endpoints.size()) +
                    " relay endpoint(s) via relayregister=");
            }
        }

        // Week 4: Bridge pattern removed - all code now uses ctx_->p2p->get()
        // Legacy global dinero::legacy::g_peer_manager() is no longer set here
        logger_interface_->info("[P2PService] P2PManager created successfully");
        return true;

    } catch (const std::exception& e) {
        logger_interface_->error("[P2PService] Failed to create P2PManager: " + std::string(e.what()));
        return false;
    }
}

// The workers that fetch and verify the Orchard history a snapshot-born node
// lacks (a new wallet cannot be created without it). Whether they are needed
// is only known once the snapshot is in: on a first run that is minutes after
// P2P has started, so this is asked again from the scheduler tick loop until
// it has started them, not decided once at start-up. Before, a first run never
// requested the history at all and only a restart of the node did.
void P2PService::EnsureSnapshotHistoryWorkers() {
#ifdef DINERO_HAS_ORCHARD_P2P
        if(snapshot_history_start_.Started())return;
        std::lock_guard start(snapshot_history_start_mutex_);
        const bool needs_snapshot_history=GetConfig().utreexo_stateless ||
            (chainstate_ && chainstate_->HasOrchardSnapshotHistorySource());
        const bool can_start=chainstate_&&
           consensus::OrchardProfileConfigurationValid(Params())&&Params().orchard_activation_height!=UINT32_MAX&&
           Params().orchard_catalog_commitment_activation_height==Params().orchard_activation_height;
        auto* context=DaemonContext::instance();const auto headers=context?context->header_chain:nullptr;
        if(!snapshot_history_start_.Due(needs_snapshot_history&&can_start&&headers))return;
        {
            {
                if(GetConfig().utreexo_stateless){
                    auto funding=std::make_shared<p2p::WalletFundingDownload>([this]{
                        std::vector<p2p::OrchardCatalogClient::Peer> peers;
                        if(p2p_mgr_&&p2p_mgr_->is_network_active())
                            for(const auto& p:p2p_mgr_->connected_peer_sessions())
                                peers.push_back({p.address,p.nonce,p.services});
                        return peers;
                    },[this](const auto& peer,const auto& command,const auto& bytes){
                        ::P2PMessage message{};message.command=command;message.payload=bytes;
                        return p2p_mgr_&&p2p_mgr_->is_network_active()&&p2p_mgr_->send_to_peer(peer.address,message,peer.session);
                    });
                    {std::lock_guard lock(orchard_catalog_download_mutex_);wallet_funding_bodies_=std::move(funding);}
                }else{
                    // A full-v6 snapshot has authenticated current state but
                    // lacks the pre-base Orchard receipt history. Request the
                    // same verified history that compact nodes use before a
                    // newly created wallet is allowed to issue account 0.
                    chainstate_->RequestRetainedPhoneHistoryData();
                }
                const auto cache=phone_history_root_?std::make_shared<p2p::OrchardHistoryCache>(*phone_history_root_):nullptr;
                {std::lock_guard lock(orchard_catalog_download_mutex_);wallet_history_cache_=cache;}
                // A refused cached activation proof retires the proof cache for
                // this process: the catalog is then fetched from peers instead
                // of retrying the same refused record forever.
                const auto proof_cache_retired=std::make_shared<std::atomic<bool>>(false);
                const auto cached_proof=[cache,headers,proof_cache_retired]()->std::optional<uint256>{
                    consensus::HeaderIndexEntry first;
                    if(!cache||proof_cache_retired->load())return {};
                    try{
                        if(headers->GetHeaderAtHeightCopy(Params().orchard_activation_height,first)&&cache->Has('p',first.hash))return first.hash;
                    }catch(...){cache->Check();proof_cache_retired->store(true);}
                    return {};
                };
                auto download=std::make_shared<p2p::OrchardCatalogDownload>(
                // ConfigService owns the canonical --datadir binding. The
                // legacy global datadir can be empty in embedded startup.
                headers,std::filesystem::path(config_->DataDir()),
                [this,source=chainstate_,cached_proof,
                 next_check=std::chrono::steady_clock::time_point{},needed=false]() mutable {
                    if(!p2p_mgr_||!p2p_mgr_->is_network_active())return false;
                    // Catalog transfer is DATA only. During snapshot backfill
                    // the selected lock can be occupied for a long stretch;
                    // recheck the source at a bounded interval instead of
                    // blocking every received page behind that lock. The
                    // selected proof and final wallet adoption are fenced
                    // independently before they gain authority.
                    const auto now=std::chrono::steady_clock::now();
                    if(now<next_check)return needed;
                    needed=(GetConfig().utreexo_stateless&&source->NeedsOrchardActivationCatalog())||
                        (source->PhoneHistoryTarget().has_value()&&!cached_proof());
                    next_check=now+std::chrono::seconds(5);
                    return needed;
                },[this]{
                    std::vector<p2p::OrchardCatalogDownload::Peer> peers;
                    if(p2p_mgr_)for(const auto& p:p2p_mgr_->connected_peer_sessions())
                        peers.push_back({p.address,p.nonce,p.services});
                    return peers;
                },[this](const auto& peer,const auto& command,const auto& bytes){
                    ::P2PMessage message{};message.command=command;message.payload=bytes;
                    return p2p_mgr_&&p2p_mgr_->send_to_peer(peer.address,message,peer.session);
                });
                {std::lock_guard lock(orchard_catalog_download_mutex_);orchard_catalog_download_=std::move(download);}
                // The selected target is read at most every 5 s (it takes the
                // selected lock). This source is called from the download's
                // worker AND from every wallet thread that asks Ready(): the
                // cache is therefore a locked one, not lambda state. A torn
                // target matches nothing and reads as "history not ready".
                const auto selected_target=std::make_shared<p2p::CachedSource<p2p::OrchardPhoneHistoryTarget>>(
                    [source=chainstate_]{return source->PhoneHistoryTarget();},std::chrono::seconds(5));
                // The worker asks for its target twice per block. A proof file
                // that was found is not looked for again for 5 s; whoever reads
                // it still checks the file itself. "Not found" is never kept.
                const auto proof_found_until=std::make_shared<std::atomic<std::chrono::steady_clock::rep>>(0);
                auto history=std::make_shared<p2p::OrchardPhoneHistoryDownload>(headers,
                    std::filesystem::path(config_->DataDir()),[this,source=chainstate_,cached_proof,selected_target,proof_found_until]()
                            ->std::optional<p2p::OrchardPhoneHistoryTarget> {
                        const auto now=std::chrono::steady_clock::now().time_since_epoch();
                        bool retained=now.count()<proof_found_until->load();
                        if(!retained&&cached_proof()){
                            retained=true;proof_found_until->store((now+std::chrono::seconds(5)).count());
                        }
                        if(retained)source->RequestRetainedPhoneHistoryData(); // PUBLIC DATA scheduling only.
                        if(!retained&&(!p2p_mgr_||!p2p_mgr_->is_network_active()))return std::nullopt;
                        return selected_target->Get();
                    },[this,cache,cached_proof,proof_cache_retired]{
                        if(const auto first=cached_proof()){
                            std::shared_ptr<const consensus::OrchardSnapshotSection> proof;
                            try{
                                cache->Read('p',*first,consensus::ORCHARD_SNAPSHOT_MAX_SECTION_BYTES,[&](uint64_t size,const auto& read){
                                    proof=std::make_shared<const consensus::OrchardSnapshotSection>(
                                        consensus::ReadOrchardSnapshotSection(size,read,std::filesystem::path(config_->DataDir())));});
                                return proof; // Untrusted until PreparePhoneHistoryVerifier reauthenticates.
                            }catch(...){cache->Check();proof_cache_retired->store(true);}
                        }
                        return ReadyActivationCatalog();
                    },
                    [source=chainstate_](auto proof,const auto& target){return source->PreparePhoneHistoryVerifier(std::move(proof),target);},
                    [this]{std::vector<p2p::OrchardCatalogClient::Peer> peers;
                        if(p2p_mgr_)for(const auto& p:p2p_mgr_->connected_peer_sessions())peers.push_back({p.address,p.nonce,p.services});
                        return peers;},[this](const auto& peer,const auto& command,const auto& bytes){
                        ::P2PMessage message{};message.command=command;message.payload=bytes;
                        return p2p_mgr_&&p2p_mgr_->is_network_active()&&p2p_mgr_->send_to_peer(peer.address,message,peer.session);
                    },cache,
                    // Undocumented field fallback: support can set
                    // orchard.history_window=1 (the previous one-request
                    // behaviour) without a new build. Clamped to 1..16.
                    size_t(std::max(1,config_?config_->GetInt("orchard.history_window",
                        int(p2p::OrchardPhoneHistoryDownload::kDefaultWindow)):
                        int(p2p::OrchardPhoneHistoryDownload::kDefaultWindow))));
                // On stderr, with the other [OrchardHistory] lines: a
                // capture of the node's stderr (a phone) must show it too.
                std::cerr<<"[OrchardHistory] body window "<<history->Window()<<std::endl;
                {std::lock_guard lock(orchard_catalog_download_mutex_);orchard_phone_history_=std::move(history);}
            }
        }
#endif
}

void P2PService::StartOrchardHistoryWorkers() {
        // Only a full archival profile serves activation catalogs. The local
        // load/export switch does not gate this consensus-state transport.
#ifdef DINERO_HAS_ORCHARD_P2P
        if(!offline_mode_&&chainstate_&&consensus::OrchardProfileConfigurationValid(Params())&&
           Params().orchard_activation_height!=UINT32_MAX){
            const auto send=[this](const auto& peer,const auto& command,const auto& bytes){
                ::P2PMessage message{};message.command=command;message.payload=bytes;
                return p2p_mgr_&&p2p_mgr_->is_network_active()&&p2p_mgr_->send_to_peer(peer.address,message,peer.session);
            };
            if(GetConfig().utreexo_stateless){
                auto inputs=std::make_shared<p2p::WalletInputProofDownload>([this]{
                    std::vector<p2p::OrchardCatalogClient::Peer> peers;
                    if(p2p_mgr_&&p2p_mgr_->is_network_active())for(const auto& p:p2p_mgr_->connected_peer_sessions())
                        peers.push_back({p.address,p.nonce,p.services});return peers;
                },send);
                std::lock_guard lock(orchard_catalog_download_mutex_);wallet_input_proofs_=std::move(inputs);
            }else wallet_input_server_=std::make_shared<p2p::WalletInputProofServer>(
                [source=chainstate_](const auto& request){return ServeWalletInputProof(*source,request);},send);
        }
        EnsureSnapshotHistoryWorkers();
        if(!offline_mode_&&chainstate_&&!GetConfig().utreexo_stateless&&(!prune_||!prune_->isEnabled())&&
           consensus::OrchardProfileConfigurationValid(Params())&&Params().orchard_activation_height!=UINT32_MAX&&
           Params().orchard_catalog_commitment_activation_height==Params().orchard_activation_height){
            auto* context=DaemonContext::instance();const auto headers=context?context->header_chain:nullptr;
            if(headers)orchard_catalog_server_=std::make_shared<p2p::OrchardCatalogServer>(
                [headers](const auto& request){request.CheckSelected(*headers);},
                [source=chainstate_](const auto& cancelled)->std::shared_ptr<const consensus::OrchardSnapshotSection>{
                    const auto proof=source->captureOrchardActivationProof(cancelled);return proof.ok()?*proof:nullptr;
                },[this](const auto& peer,const auto& command,const auto& bytes){
                    ::P2PMessage message{};message.command=command;message.payload=bytes;
                    return p2p_mgr_&&p2p_mgr_->send_to_peer(peer.address,message,peer.session);
                });
        }
#endif
}

bool P2PService::Start() {
    if (!p2p_mgr_) {
        logger_interface_->error("[P2PService] Cannot start - P2P manager not initialized");
        return false;
    }

    logger_interface_->info("[P2PService] Starting P2P networking...");

    try {
        if (offline_mode_) {
            reconnect_targets_.clear();
            p2p_mgr_->set_network_active(false);
            // Retained PUBLIC history can be reauthenticated without opening
            // sockets, bootstrapping peers or enabling network sends.
            StartOrchardHistoryWorkers();
            logger_interface_->info(
                "[P2PService] Offline mode enabled (p2p.offline=1) - "
                "skipping peer bootstrap, listeners, and networking threads");
            return true;
        }

        const std::string connect_config = config_ ? config_->GetString("p2p.connect", "") : "";
        const bool connect_only = !connect_config.empty();
        // Discovery is passive by default. Publishing requires an explicit
        // public service key, and an explicit fee declaration for a pool.
        const bool discovery = config_->GetBool("p2p.service_discovery", true);
        const std::string pool_key = config_->GetString("p2p.pool_key", "");
        const std::string tower_key = config_->GetString("p2p.tower_key", "");
        if (!discovery && (!pool_key.empty() || !tower_key.empty())) {
            logger_interface_->error("Cannot publish services with p2p.service_discovery disabled");
            return false;
        }
        if (discovery) {
            std::vector<p2p::ServiceSpec> services;
            const auto number = [this](const char* key, int fallback) {
                const auto text = config_->GetString(key, std::to_string(fallback));
                if (text.empty() || text.size() > 5 || text.find_first_not_of("0123456789") != std::string::npos)
                    return -1;
                return std::stoi(text);
            };
            const auto offer = [&](p2p::ServiceKind kind, const std::string& key, int port, int fee) {
                if (port <= 0 || port > 65535 || fee < 0 || fee > 10000) return false;
                services.push_back({kind, static_cast<uint16_t>(port), static_cast<uint16_t>(fee), key});
                return p2p::ValidService(services.back());
            };
            if ((!pool_key.empty() && !offer(p2p::ServiceKind::Pool, pool_key, number("p2p.pool_port", 4444),
                                             number("p2p.pool_fee_bps", -1))) ||
                (!tower_key.empty() && !offer(p2p::ServiceKind::Tower, tower_key, number("p2p.tower_port", 443), 0))) {
                logger_interface_->error("Invalid service public key, port or missing p2p.pool_fee_bps");
                return false;
            }
            if (!services.empty() && p2p_mgr_->get_local_node_id_hex().empty()) {
                logger_interface_->error("Service publication requires a persistent node identity");
                return false;
            }
            p2p_mgr_->configure_service_discovery(service_directory_, std::move(services),
                config_->DataDir() + "/p2p-services-v1.json");
        } else {
            p2p_mgr_->configure_service_discovery(nullptr, {}, config_->DataDir() + "/p2p-services-v1.json");
        }
        std::vector<std::string> configured_connect_nodes;
        std::vector<std::pair<std::string, uint16_t>> allowed_dials;
        if (connect_only) {
            const uint16_t default_port = Params().p2p_port;
            std::istringstream ss(connect_config);
            std::string entry;
            while (std::getline(ss, entry, ',')) {
                // connect=0 is used by offline diagnostic harnesses.
                if (entry.empty() || entry == "0") continue;
                configured_connect_nodes.push_back(entry);
                std::string host;
                uint16_t port = 0;
                if (ParseEndpoint(entry, default_port, &host, &port)) {
                    allowed_dials.emplace_back(host, port);
                }
            }
            // An explicitly configured direct QUIC target is also an
            // operator-selected peer, even when TCP connect= is active.
            std::istringstream quic(config_->GetString("p2p.quic_connect", ""));
            while (std::getline(quic, entry, ',')) {
                std::string host;
                uint16_t port = 0;
                if (ParseEndpoint(entry, default_port, &host, &port)) {
                    allowed_dials.emplace_back(host, port);
                }
            }
        }
        p2p_mgr_->set_connect_only_targets(connect_only, std::move(allowed_dials));

        if (address_manager_) {
            p2p_mgr_->set_address_manager(address_manager_->getManager());
        } else {
            logger_interface_->warning("[P2PService] Address manager service unavailable; addr relay will use seeds only");
        }

        // Load persistent peer database
        if (!connect_only && !peers_file_path_.empty()) {
            try {
                p2p_mgr_->load_peers(peers_file_path_);
                logger_interface_->info("[P2PService] Loaded peers from: " + peers_file_path_);
            } catch (const std::exception& e) {
                logger_interface_->warning("[P2PService] Could not load peers database: " +
                               std::string(e.what()));
                logger_interface_->info("[P2PService] Starting with empty peer list");
            }
        } else if (connect_only) {
            logger_interface_->info("[P2PService] Connect-only mode: skipping peers.dat bootstrap");
        }
        if (!connect_only && !relay_hints_file_path_.empty()) {
            try {
                // Restored signed hints are re-verified; local test networks
                // may name private relays, so set that before loading.
                if (Params().name == "regtest") p2p_mgr_->set_dialback_private_targets(true);
                p2p_mgr_->load_relay_hints(relay_hints_file_path_);
            } catch (const std::exception& e) {
                logger_interface_->warning(
                    "[P2PService] Could not load durable relay hints: " +
                    std::string(e.what()));
            }
        }

        if (auto* ctx = DaemonContext::instance(); ctx && ctx->peer_scoring) {
            size_t restored_bans = 0;
            const auto now = std::chrono::system_clock::now();
            for (const auto& banned_peer : ctx->peer_scoring->getBannedPeers()) {
                const auto score = ctx->peer_scoring->getPeerScore(banned_peer);
                const auto remaining =
                    std::chrono::duration_cast<std::chrono::seconds>(score.ban_until - now);
                if (remaining.count() > 0 && p2p_mgr_->ban_peer(banned_peer, remaining)) {
                    ++restored_bans;
                }
            }
            if (restored_bans > 0) {
                logger_interface_->info("[P2PService] Restored " + std::to_string(restored_bans) +
                                        " peer ban(s) into P2P enforcement");
            }
        }

        // Add user-configured seed nodes FIRST (from --connect or --addnode)
        // Priority: User seeds are tried before hardcoded seeds
        reconnect_targets_.clear();
        std::unordered_set<std::string> reconnect_seen;
        std::string network = Params().name;  // "mainnet" | "testnet" | "regtest"
        uint16_t p2p_port = Params().p2p_port;  // Default P2P port for this network

        if (!external_ip_.empty()) {
            std::string advertise_host;
            uint16_t advertise_port = 0;
            if (ParseEndpoint(external_ip_, p2p_port, &advertise_host, &advertise_port)) {
                p2p_mgr_->add_advertised_address(advertise_host, advertise_port);
                const std::string overlay_note = IsOnionAddress(advertise_host)
                    ? " (onion overlay endpoint; clearnet identity remains separate)"
                    : "";
                logger_interface_->info("[P2PService] Advertising configured external address: " +
                                        advertise_host + ":" + std::to_string(advertise_port) +
                                        overlay_note);
            } else {
                logger_interface_->warning("[P2PService] Ignoring invalid externalip for addr relay: " +
                                           external_ip_);
            }
        }

        for (const auto& seed : connect_only ? configured_connect_nodes : seed_nodes_) {
            std::string host;
            uint16_t port = 0;
            if (ParseEndpoint(seed, p2p_port, &host, &port)) {
                p2p_mgr_->add_seed_node(host, port);
                AddReconnectTarget(reconnect_targets_, reconnect_seen, host, port);
                logger_interface_->info("[P2PService] Added user seed node (priority): " + seed);
            } else {
                logger_interface_->warning("[P2PService] Invalid seed node format: " + seed +
                               " (expected host[:port])");
            }
        }

        // Register anchor peers for eclipse attack recovery
        // Anchor peers are added FIRST as priority connections and tracked for auto-reconnect
        // A fleet node's own external IP may appear in MAINNET_ANCHOR_PEERS.
        // Register every compiled anchor so peers.dat retains the complete
        // recovery set, but omit the local endpoint from reconnect targets.
        // P2PManager's candidate filter independently rejects local dials.
        if (!connect_only) {
            auto anchor_peers = dinero::config::getAnchorPeers(network);
            size_t remote_anchors = 0;
            for (const auto& anchor : anchor_peers) {
                uint16_t port = (anchor.port != 0) ? anchor.port : p2p_port;
                p2p_mgr_->add_anchor_node(anchor.hostname, port);
                if (IsLocalInterfaceIp(anchor.hostname)) {
                    logger_interface_->info(
                        "[P2PService] Registered local anchor for peers.dat; "
                        "dial suppressed: " + anchor.hostname + ":" +
                        std::to_string(port));
                    continue;
                }
                AddReconnectTarget(reconnect_targets_, reconnect_seen, anchor.hostname, port);
                logger_interface_->info("[P2PService] Added anchor peer: " + anchor.hostname + ":" +
                                        std::to_string(port) + " (" + anchor.region + ")");
                ++remote_anchors;
            }
            logger_interface_->info(
                "[P2PService] Registered " + std::to_string(anchor_peers.size()) +
                " bootstrap peers for recovery (" +
                std::to_string(remote_anchors) + " remote dial targets)");
        }

        if (!connect_only) {
            // Add hardcoded seed nodes for the active network (tried after user seeds)
            // Same self-loop guard as anchors above.
            auto hardcoded_seeds = dinero::config::getSeedNodes(network);

            logger_interface_->info("[P2PService] Loading " + std::to_string(hardcoded_seeds.size()) +
                         " hardcoded seed nodes for " + network);

            for (const auto& seed : hardcoded_seeds) {
                if (IsLocalInterfaceIp(seed.hostname)) {
                    logger_interface_->info("[P2PService] Skipping hardcoded seed (matches local interface): " +
                                            seed.hostname);
                    continue;
                }
                uint16_t port = (seed.port != 0) ? seed.port : p2p_port;
                p2p_mgr_->add_seed_node(seed.hostname, port);
                AddReconnectTarget(reconnect_targets_, reconnect_seen, seed.hostname, port);
                logger_interface_->info("[P2PService] Added hardcoded seed: " + seed.hostname + ":" +
                             std::to_string(port) + " (" + seed.region + ")");
            }

            // Resolve DNS seeds for additional peer discovery.
            // Resolve first, then drop any A records that point at our own interfaces. Only
            // register the hostname if at least one non-local A record remains — otherwise the
            // hostname resolves entirely to us and would create a self-loop on every reconnect.
            const auto dns_seeds = config_->GetBool("p2p.dnsseed", true)
                ? dinero::config::getDnsSeeds(network) : std::vector<std::string>{};
            for (const auto& dns_seed : dns_seeds) {
                struct addrinfo hints{}, *result = nullptr;
                hints.ai_family = AF_INET;
                hints.ai_socktype = SOCK_STREAM;
                int err = getaddrinfo(dns_seed.c_str(), nullptr, &hints, &result);

                std::vector<std::string> non_self_ips;
                if (err == 0 && result) {
                    for (struct addrinfo* rp = result; rp != nullptr; rp = rp->ai_next) {
                        char ip[INET_ADDRSTRLEN];
                        inet_ntop(AF_INET,
                                  &reinterpret_cast<struct sockaddr_in*>(rp->ai_addr)->sin_addr,
                                  ip, sizeof(ip));
                        if (IsLocalInterfaceIp(ip)) {
                            logger_interface_->info("[P2PService] Skipping DNS seed " + dns_seed +
                                                    " -> " + ip + " (matches local interface)");
                            continue;
                        }
                        non_self_ips.emplace_back(ip);
                    }
                    freeaddrinfo(result);
                } else {
                    logger_interface_->warning("[P2PService] DNS seed resolution failed for " +
                                     dns_seed + ": " + gai_strerror(err));
                }

                if (non_self_ips.empty()) {
                    logger_interface_->info("[P2PService] DNS seed " + dns_seed +
                                            " resolved only to local interfaces — not registering");
                    continue;
                }

                // Keep hostname in seed list so reconnect attempts can re-resolve later.
                p2p_mgr_->add_seed_node(dns_seed, p2p_port);
                AddReconnectTarget(reconnect_targets_, reconnect_seen, dns_seed, p2p_port);
                for (const auto& ip : non_self_ips) {
                    p2p_mgr_->add_seed_node(ip, p2p_port);
                    AddReconnectTarget(reconnect_targets_, reconnect_seen, ip, p2p_port);
                    logger_interface_->info("[P2PService] DNS seed " + dns_seed + " -> " +
                                 ip + ":" + std::to_string(p2p_port));
                }
            }
        } else {
            logger_interface_->info("[P2PService] Connect-only mode: skipping hardcoded and DNS seeds");
        }

        last_reconnect_probe_ = std::chrono::steady_clock::now();
        logger_interface_->info("[P2PService] Reconnect targets armed: " +
                                std::to_string(reconnect_targets_.size()));

        // Wire message handler
        p2p_mgr_->set_message_handler([this](const std::string& peer_addr,
                                             const ::P2PMessage& msg) {
            HandleP2PMessage(peer_addr, msg);
        });

        // Wire peer connection handlers
        // P2P sync fix: Trigger header sync when peer with higher height connects
        p2p_mgr_->set_peer_connected_handler([this](const std::string& peer_addr) {
            logger_interface_->info("[P2PService] Peer connected: " + peer_addr);

            // It was not there when the waiting payments were announced.
            if (auto* ctx = DaemonContext::instance(); ctx && ctx->tx_relay) {
                try { ctx->tx_relay->OfferWaitingTxs(peer_addr); }
                catch (const std::exception& error) {
                    logger_interface_->warning(std::string("[P2PService] Waiting payments not offered: ") + error.what());
                }
            }

            if (auto* ctx = DaemonContext::instance(); ctx && ctx->parallel_block_download) {
                ctx->parallel_block_download->registerPeers({peer_addr});
            }

            // Phase N.3 Fix: Always request headers from connected peers
            // Bitcoin protocol standard: getheaders on every new connection
            // This ensures header sync initiates even when peer starts at height 0 (genesis)
            if (chainstate_ && p2p_mgr_) {
                auto* peer_info = p2p_mgr_->get_peer_info(peer_addr);
                if (peer_info) {
                    uint32_t our_height = chainstate_->getBlockHeight();
                    uint32_t peer_height = std::max(peer_info->best_known_height,
                                                    peer_info->start_height);

                    if (auto* ctx = DaemonContext::instance(); ctx && ctx->header_sync) {
                        uint256 peer_best_hash;
                        peer_best_hash.SetNull();
                        ctx->header_sync->OnPeerConnected(
                            daemon::HeaderPeerId(peer_addr), peer_height,
                            peer_best_hash, peer_info->is_outbound);
                    }

                    // Update network height estimate for IBD detection
                    chainstate_->UpdateNetworkHeight(peer_height);

                    logger_interface_->info("[P2PService] Peer " + peer_addr +
                        " height=" + std::to_string(peer_height) +
                        ", our height=" + std::to_string(our_height));

                    // Always request headers from new peers (Bitcoin protocol standard)
                    // HeaderSyncManager will compare chain work and decide if we need to sync
                    // This handles: divergent chains at same height, genesis sync, and rare
                    // cases where peer has lower height but more cumulative work
                    logger_interface_->info("[P2PService] Requesting headers from peer " + peer_addr);

                    RequestHeaders(peer_addr, consensus::HeaderRequestMode::REFRESH,
                                   "peer-connect");

                    if (auto* ctx = DaemonContext::instance();
                        ctx && ctx->block_download && ctx->header_chain && ctx->chainstate &&
                        ctx->block_download->HasSendGetDataCallback()) {
                        // #441: copy under the selector's lock.
                        consensus::HeaderIndexEntry best_copy{};
                        const bool have_best = ctx->header_chain->GetBestHeaderCopy(best_copy);
                        const auto active_height = ctx->chainstate->GetPublishedTipHeight();
                        if (have_best && active_height && best_copy.height > *active_height) {
                            logger_interface_->info("[P2PService] Peer available for persisted header backlog "
                                                   "(header=" + std::to_string(best_copy.height) +
                                                   ", active=" + std::to_string(*active_height) +
                                                   ") — bootstrapping block download");
                            ctx->block_download->OnHeadersProcessed();
                            ctx->block_download->Tick();
                        }
                    }

                    if (our_height > peer_height) {
                        ChainDB* chain_db = chainstate_->GetChainDB();
                        std::vector<std::string> proactive_headers;
                        int burst_start_height = 0;
                        int burst_end_height = 0;
                        if (BuildProactiveHeaderBurst(chain_db,
                                                      peer_height,
                                                      &proactive_headers,
                                                      &burst_start_height,
                                                      &burst_end_height)) {
                            auto headers_msg = ::P2PMessage::create_headers(proactive_headers);
                            if (p2p_mgr_->send_to_peer(peer_addr, headers_msg)) {
                                logger_interface_->info("[P2PService] Proactive headers push to " + peer_addr +
                                                        " (" + std::to_string(proactive_headers.size()) +
                                                        " headers, heights " + std::to_string(burst_start_height) +
                                                        "-" + std::to_string(burst_end_height) + ")");
                            }
                        }
                    }
                }
            }
        });

        p2p_mgr_->set_peer_disconnected_handler([this](const std::string& peer_addr) {
            logger_interface_->info("[P2PService] Peer disconnected: " + peer_addr);
            {
                std::lock_guard<std::mutex> lock(header_refresh_mutex_);
                header_refresh_states_.erase(peer_addr);
                announced_blocks_.erase(peer_addr);
            }
            if (auto* ctx = DaemonContext::instance(); ctx && ctx->parallel_block_download) {
                ctx->parallel_block_download->notifyPeerDisconnected(peer_addr);
                ctx->parallel_block_download->unregisterPeer(peer_addr);
            }
            if (auto* ctx = DaemonContext::instance(); ctx && ctx->header_sync) {
                ctx->header_sync->OnPeerDisconnected(daemon::HeaderPeerId(peer_addr));
            }
        });

        // P2P sync fix: Wire height provider for version handshake
        // This ensures peers receive our actual chain height instead of 0
        if (chainstate_) {
            p2p_mgr_->set_height_provider([this]() -> uint32_t {
                return chainstate_->getBlockHeight();
            });
            // A relay more than 6 blocks behind its best validated header
            // stops taking new circuits (validated headers only: peers'
            // claimed heights must not be able to pause it).
            p2p_mgr_->set_best_header_height_provider([]() -> uint32_t {
                auto* ctx = DaemonContext::instance();
                consensus::HeaderIndexEntry best{};
                if (ctx && ctx->header_chain && ctx->header_chain->GetBestHeaderCopy(best)) {
                    return best.height;
                }
                return 0;
            });
            logger_interface_->info("[P2PService] Height provider wired to chainstate");
        } else {
            logger_interface_->warning("[P2PService] Chainstate not available - height will be 0 in handshakes");
        }

        p2p_mgr_->set_release_services_provider([this]() -> uint64_t {
            const auto& params = Params();
            const bool compact_scheduled = params.release_v8113_activation_height != UINT32_MAX;
            const bool orchard_scheduled = params.orchard_activation_height != UINT32_MAX;
            if (!compact_scheduled && !orchard_scheduled) return 0;
            // The Dinero pool is left out here: a node that does not know its
            // own height yet must not refuse peers that are fine until the switch.
            uint64_t scheduled = (compact_scheduled ? ServiceFlags::NODE_COMPACT_TIMING_V1 : 0) |
                                 (orchard_scheduled ? ServiceFlags::NODE_ORCHARD_V1 : 0);
            if (!consensus::ReleaseProfileConfigurationValid(params) ||
                !consensus::OrchardProfileConfigurationValid(params) || !chainstate_)
                return scheduled;
            // One published-tip snapshot determines both requirements.
            const auto height = chainstate_->GetPublishedTipHeight();
            if (!height) return scheduled;
            return (consensus::ReleaseServiceCutoffActive(params, *height)
                        ? ServiceFlags::NODE_COMPACT_TIMING_V1 : 0) |
                   (consensus::OrchardServiceCutoffActive(params, *height)
                        ? ServiceFlags::NODE_ORCHARD_V1 : 0) |
                   (consensus::DineroServiceCutoffActive(params, *height)
                        ? ServiceFlags::NODE_DINERO_SHIELDED_V1 : 0);
        });

        // Wire service flags provider (prune-aware: NODE_NETWORK_LIMITED after snapshot)
        // Peers see our actual capability and won't request blocks we can't serve.
        {
            auto prune_svc = prune_;  // capture shared_ptr by value for lambda safety
            const bool bridge_enabled = config_->GetBool("utreexo-bridge", true);
            // NAT traversal: p2p.relay is tri-state. Explicit on/off wins;
            // auto (the default) advertises NODE_RELAY while mining or while
            // dial-back verified reachable.
            // Relay data is still guarded by the P2PManager caps: 64 KB/s per
            // circuit, 5 MB/s global, and 50 GB/day.
            p2p_mgr_->set_service_flags_provider([this, prune_svc,
                                                  bridge_enabled, connect_only]() -> uint64_t {
                uint64_t flags = ServiceFlags::NODE_UTREEXO | ServiceFlags::NODE_COMPACT_TIMING_V1;
#ifdef DINERO_HAS_ORCHARD_P2P
                flags |= ServiceFlags::NODE_ORCHARD_V1;
                // Only a build that knows the height for this network may claim it.
                if (consensus::DineroShieldedHeight(Params()) != consensus::kDineroUnscheduled)
                    flags |= ServiceFlags::NODE_DINERO_SHIELDED_V1;
                if(orchard_catalog_server_)flags |= ServiceFlags::NODE_ORCHARD_CATALOG_V1;
#endif
                if (bridge_enabled) {
                    flags |= ServiceFlags::NODE_UTREEXO_BRIDGE;
                }
                if (prune_svc && prune_svc->isEnabled()) {
                    flags |= ServiceFlags::NODE_NETWORK_LIMITED;
                } else {
                    flags |= ServiceFlags::NODE_NETWORK;
                }
                // NAT traversal Phase 1A: announce post-verack dineroid capability.
                flags |= ServiceFlags::NODE_DINERO_V2;
                if (p2p_mgr_->service_discovery_enabled()) flags |= ServiceFlags::NODE_SERVICE_ADS;
                if (IsRelayRoleEnabled()) {
                    flags |= ServiceFlags::NODE_RELAY;
                }
                flags |= p2p_mgr_->local_quic_service_bits();
                if (!connect_only) {
                    flags |= ServiceFlags::NODE_DIALBACK;  // we answer reachchk
                }
                return flags;
            });
            bool pruned = prune_svc && prune_svc->isEnabled();
            logger_interface_->info("[P2PService] Service flags provider wired (pruned=" +
                         std::string(pruned ? "true" : "false") +
                         ", bridge=" + std::string(bridge_enabled ? "true" : "false") +
                         ", relay_mode=" + RelayMode() +
                         ", relay=" + std::string(IsRelayRoleEnabled() ? "true" : "false") + ")");
        }

        StartOrchardHistoryWorkers();
        // Start P2P networking (spawns threads)
        // Direct QUIC peers on UDP at the P2P port (p2p.quic, default on) and
        // the peers to keep connected over it (p2p.quic_connect, ip:port list).
        p2p_mgr_->set_quic_enabled(config_->GetBool("p2p.quic", true));
        // Dial-back needs verifiers in 2 network groups; a single-host regtest
        // setup can lower it to 1. Ignored on any other network.
        if (Params().name == "regtest") {
            const int groups = config_->GetInt("p2p.dialback_min_groups", 2);
            if (groups >= 1) p2p_mgr_->set_dialback_min_groups(static_cast<uint32_t>(groups));
            p2p_mgr_->set_dialback_private_targets(true);  // local test networks
        }
        {
            std::vector<std::string> quic_targets;
            std::istringstream ss(config_->GetString("p2p.quic_connect", ""));
            std::string node;
            while (std::getline(ss, node, ',')) {
                if (!node.empty()) quic_targets.push_back(node);
            }
            p2p_mgr_->set_quic_connect_targets(std::move(quic_targets));
        }
        if (!p2p_mgr_->start()) {
            StopCatalogWorkers();
            logger_interface_->error("[P2PService] Failed to start P2P manager");
            return false;
        }

        logger_interface_->info("[P2PService] P2P networking started successfully");
        if (config_->GetBool("p2p.listen", true)) {
            logger_interface_->info("[P2PService] Listening on port " + std::to_string(listen_port_));
        } else {
            logger_interface_->info("[P2PService] Inbound listeners disabled (listen=0)");
        }

        // Stage B: surface QUIC relay-transport readiness at startup so the
        // operator can see whether encrypted relay DATA can flow on this binary
        // (relay registration rides TCP regardless; relay data on mainnet needs
        // the QUIC crypto bridge). Mirrors the getnetworkinfo.quic_transport field.
        {
            const auto quic = dinero::network::QuicTransport::CompileInfo();
            const bool relay_data_ready =
                quic.ngtcp2_available && quic.crypto_available && quic.mainnet_relay_ready;
            logger_interface_->info(
                "[P2PService] QUIC relay-transport: ngtcp2=" +
                std::string(quic.ngtcp2_available ? "yes" : "no") +
                " crypto=" + std::string(quic.crypto_available ? "yes" : "no") +
                " backend=" + quic.crypto_backend +
                " mainnet_ready=" + std::string(quic.mainnet_relay_ready ? "yes" : "no") +
                " => relay_data_ready=" + std::string(relay_data_ready ? "YES" : "NO") +
                (quic.disabled_reason.empty() ? "" : " (" + quic.disabled_reason + ")"));
        }

        StartPortMappingIfEnabled();

        // NAT traversal Phase C1: launch async STUN discovery. Independent
        // of UPnP/NAT-PMP — STUN works even on routers that don't speak
        // IGD/PCP, as long as outbound UDP is allowed. Result lands on the
        // StunClient internal reader thread, takes the stun_status_mutex_,
        // and (on success) calls add_advertised_address. Surface in
        // NetworkStatus.stun_discovered_address for the qt UI.
        StartStunDiscoveryIfEnabled();

        // Phase N hotfix: keep headers/block schedulers moving in P2PService mode.
        StartSchedulerTickLoop();

        // Log initial peer count
        size_t peer_count = p2p_mgr_->get_peer_count();
        logger_interface_->info("[P2PService] Connected peers: " + std::to_string(peer_count));

        return true;

    } catch (const std::exception& e) {
        StopSchedulerTickLoop();
        StopCatalogWorkers();
        StopPortMapping();
        logger_interface_->error("[P2PService] Failed to start: " + std::string(e.what()));
        return false;
    }
}

void P2PService::ReleaseStoppedDependencies() {
    // Never destroy/join an actor under the getter mutex: its proof callback
    // may be finishing a ReadyActivationCatalog lookup under that same mutex.
    std::shared_ptr<p2p::OrchardPhoneHistoryDownload> history;
    std::shared_ptr<p2p::OrchardCatalogDownload> download;
    std::shared_ptr<p2p::WalletFundingDownload> funding;
    std::shared_ptr<p2p::WalletInputProofDownload> inputs;
    {std::lock_guard lock(orchard_catalog_download_mutex_);inputs=std::move(wallet_input_proofs_);}
    {std::lock_guard lock(orchard_catalog_download_mutex_);funding=std::move(wallet_funding_bodies_);history=std::move(orchard_phone_history_);download=std::move(orchard_catalog_download_);}
    inputs.reset();wallet_input_server_.reset();funding.reset();history.reset();download.reset();
    {std::lock_guard lock(orchard_catalog_download_mutex_);wallet_history_cache_.reset();}
    {std::lock_guard start(snapshot_history_start_mutex_);snapshot_history_start_.Reset();}
    orchard_catalog_server_.reset();
    OnNewBlock = {};
    OnNewTx = {};
    OnInv = {};
    OnGetData = {};
    OnGetHeaders = {};
    OnHeaders = {};
    OnCompactBlock = {};
    OnGetBlockTxn = {};
    OnBlockTxn = {};
    OnUtxoBlock = {};
    OnUtxoTx = {};
    OnGetUtreexoProof = {};
    OnGetUtreexoHeaders = {};
    OnInvProof = {};
    OnGetProof = {};
    OnProofData = {};
    chainstate_.reset();
    mempool_.reset();
    prune_.reset();
    address_manager_.reset();
}

void P2PService::Stop() {
    // The scheduler, Tor and port-mapping teardown below can take time. Do
    // not allow an in-flight outbound DNS/connect/SOCKS operation or the next
    // queued seed to continue throughout that interval. Full socket/peer
    // cleanup and final persistence still happen in P2PManager::stop().
    if (p2p_mgr_) p2p_mgr_->begin_shutdown();
    StopSchedulerTickLoop();
    StopCatalogWorkers();

    if (!p2p_mgr_) {
        if (logger_interface_) {
            logger_interface_->info("[P2PService] Already stopped");
        }
        ReleaseStoppedDependencies();
        return;
    }

    logger_interface_->info("[P2PService] Stopping P2P networking...");

    try {
        // Get final peer count before shutdown
        size_t peer_count = p2p_mgr_->get_peer_count();
        logger_interface_->info("[P2PService] Disconnecting " + std::to_string(peer_count) + " peer(s)...");

        // Save persistent peer database
        if (!offline_mode_ && !peers_file_path_.empty()) {
            try {
                p2p_mgr_->save_peers_with_seeds(peers_file_path_);
                logger_interface_->info("[P2PService] Saved peers to: " + peers_file_path_);
            } catch (const std::exception& e) {
                logger_interface_->warning("[P2PService] Could not save peers database: " +
                               std::string(e.what()));
            }
        }
        if (!offline_mode_ && !relay_hints_file_path_.empty()) {
            try {
                p2p_mgr_->save_relay_hints(relay_hints_file_path_);
            } catch (const std::exception& e) {
                logger_interface_->warning(
                    "[P2PService] Could not save durable relay hints: " +
                    std::string(e.what()));
            }
        }

        if (onion_runtime_) onion_runtime_->Shutdown();
        if (embedded_tor_) embedded_tor_->Stop();

        logger_interface_->info("[P2PService] Stopping port mapping...");
        StopPortMapping();
        logger_interface_->info("[P2PService] Port mapping stopped");

        // NAT traversal Phase C1: tear down the STUN client (closes the
        // ephemeral UDP socket + joins the reader thread). Idempotent. The
        // endpoint outlives it, so unhook its STUN handler first.
        if (auto* ep = p2p_mgr_->quic_endpoint()) ep->SetStunHandler(nullptr);
        logger_interface_->info("[P2PService] Stopping STUN client...");
        stun_client_.reset();
        logger_interface_->info("[P2PService] STUN client stopped");

        // Stop P2P manager (disconnects all peers, stops threads)
        logger_interface_->info("[P2PService] Stopping P2P manager...");
        p2p_mgr_->stop();
        logger_interface_->info("[P2PService] P2P manager stopped");

        logger_interface_->info("[P2PService] P2P networking stopped cleanly");

        // Week 4: Bridge pattern removed - no need to clear legacy global
        // Reset the unique_ptr
        p2p_mgr_.reset();

    } catch (const std::exception& e) {
        logger_interface_->error("[P2PService] Error during shutdown: " + std::string(e.what()));
        StopPortMapping();
        // Still reset to avoid dangling pointer
        p2p_mgr_.reset();
    }
    // P2P handlers capture relay/sync services whose callbacks retain P2P.
    // Their workers have joined above; clearing them while dispatch was live
    // would race std::function invocation.
    ReleaseStoppedDependencies();
}

void P2PService::HandleP2PMessage(const std::string& peer_addr, const ::P2PMessage& msg) {
#ifdef DINERO_HAS_ORCHARD_P2P
    if(msg.command==p2p::WalletInputProof::RequestCommand||msg.command==p2p::WalletInputProof::ReplyCommand){
        if(p2p_mgr_){const auto session=p2p_mgr_->peer_session_nonce(peer_addr);
            if(session){const p2p::OrchardCatalogClient::Peer peer{peer_addr,*session,0};
                if(msg.command==p2p::WalletInputProof::ReplyCommand){if(const auto client=WalletInputProofs())client->Enqueue(peer,msg.payload);}
                else if(wallet_input_server_)wallet_input_server_->Enqueue(peer,msg.payload);
            }}return;
    }
    if(msg.command=="block")if(const auto funding=WalletFundingBodies();funding&&p2p_mgr_){
        const auto session=p2p_mgr_->peer_session_nonce(peer_addr);
        if(session&&funding->Enqueue({peer_addr,*session,0},msg.payload))return;
    }
    if(msg.command=="block")if(const auto history=PhoneHistoryDownload();history&&p2p_mgr_){
        const auto session=p2p_mgr_->peer_session_nonce(peer_addr);
        if(session&&history->Enqueue({peer_addr,*session,0},msg.payload))return;
    }
    if(msg.command==p2p::OrchardCatalogTransfer::ManifestCommand||msg.command==p2p::OrchardCatalogTransfer::PageCommand){
        if(const auto client=CatalogDownload();client&&p2p_mgr_){
            const auto session=p2p_mgr_->peer_session_nonce(peer_addr);
            if(session)client->Enqueue({peer_addr,*session,0},msg.command,msg.payload);
        }
        return;
    }
    if(msg.command==p2p::OrchardCatalogTransfer::RequestCommand||msg.command==p2p::OrchardCatalogTransfer::PageRequestCommand){
        if(orchard_catalog_server_&&p2p_mgr_){
            const auto session=p2p_mgr_->peer_session_nonce(peer_addr);
            if(session)orchard_catalog_server_->Enqueue({peer_addr,*session},msg.command,msg.payload);
        }
        return;
    }
#endif
    // Route messages to appropriate handlers
    // Debug: Log all messages for relay debugging
    logger_interface_->info("[P2PService] HandleP2PMessage: cmd='" + msg.command + "' from " + peer_addr);

    if (msg.command == "block" && OnNewBlock) {
        // #738: a full block from a peer carries its header — peer evidence.
        peer_header_events_.fetch_add(1, std::memory_order_relaxed);
        auto ingress = block_ingress_gate_.try_enter(msg.payload);
        if (!ingress) {
            logger_interface_->info("[P2PService] Ignoring concurrent duplicate block from " + peer_addr);
            return;
        }
        OnNewBlock(peer_addr, msg);
    }
    else if (msg.command == "tx" && OnNewTx) {
        if (!checkTxRate(peer_addr)) {
            logger_interface_->warning("[P2PService] TX rate limit exceeded for " + peer_addr +
                                       " — dropping message (RBF flood protection)");
            return;
        }
        OnNewTx(peer_addr, msg);
    }
    else if (msg.command == "inv" && OnInv) {
        OnInv(peer_addr, msg);
    }
    else if (msg.command == "getdata" && OnGetData) {
        logger_interface_->info("[P2PService] Routing getdata to OnGetData handler");
        OnGetData(peer_addr, msg);
    }
    // Phase C.3: Headers-first sync messages
    else if (msg.command == "getheaders" && OnGetHeaders) {
        OnGetHeaders(peer_addr, msg);
    }
    else if (msg.command == "headers" && OnHeaders) {
        if (!checkHeadersRate(peer_addr)) {
            logger_interface_->warning("[P2PService] Headers rate limit exceeded for " + peer_addr +
                                       " — dropping message (DoS protection)");
            // CsnBridgeAssistedSpendFlow exposed a requested reply dropped here
            // while its global flight remained reserved for the 15-minute
            // timeout. Release only this peer's flight, then retry after the
            // receive window; unsolicited floods cannot cancel another owner.
            if (auto* ctx = DaemonContext::instance();
                ctx && ctx->header_sync &&
                ctx->header_sync->OnHeadersRateLimited(daemon::HeaderPeerId(peer_addr))) {
                std::lock_guard<std::mutex> lock(header_refresh_mutex_);
                daemon::deferHeaderRefreshAfterRateLimit(
                    std::chrono::steady_clock::now(), header_refresh_states_[peer_addr]);
            }
            return;
        }
        // #738 follow-up (audit 2026-09-14, HIGH-1): the stale-tip clock is NOT
        // bumped here any more. Counting every processed `headers` message
        // meant the empty reply to our own recovery probe reset the clock, so
        // probes fired every threshold (600 s) instead of every interval
        // (60 s). The OnHeaders handler calls NotePeerHeadersLearned() only
        // when the message inserted headers (headersMessageResetsStaleClock);
        // block/cmpctblock/utxoblk below still count as unsolicited evidence.
        SettleAnnouncedHeights();  // another peer may have sent the header already
        OnHeaders(peer_addr, msg);
        SettleAnnouncedHeights();
    }
    else if (msg.command == "cmpctblock" && OnCompactBlock) {
        // #738: compact-block announcements are how healthy peers deliver new
        // headers on mainnet; count them so the stale clock does not fire (and
        // warn) every threshold on a perfectly healthy node.
        peer_header_events_.fetch_add(1, std::memory_order_relaxed);
        OnCompactBlock(peer_addr, msg);
    }
    else if (msg.command == "getblocktxn" && OnGetBlockTxn) {
        OnGetBlockTxn(peer_addr, msg);
    }
    else if (msg.command == "blocktxn" && OnBlockTxn) {
        OnBlockTxn(peer_addr, msg);
    }
    // Phase P.3: Utreexo block relay (block + proof combined)
    else if (msg.command == "utxoblk" && OnUtxoBlock) {
        peer_header_events_.fetch_add(1, std::memory_order_relaxed);  // #738
        logger_interface_->info("[P2PService] Routing utxoblk to OnUtxoBlock handler");
        OnUtxoBlock(peer_addr, msg);
    }
    // Phase #4: Utreexo tx relay (tx + per-input proofs)
    else if (msg.command == "utxotx" && OnUtxoTx) {
        logger_interface_->info("[P2PService] Routing utxotx to OnUtxoTx handler");
        OnUtxoTx(peer_addr, msg);
    }
    // Phase 7.4: Utreexo proof serving protocol (bridge node mode)
    else if ((msg.command == MessageCommands::GETUTREEXOPROOF ||
              msg.command == MessageCommands::GETUTREEXOPROOFS) &&
             OnGetUtreexoProof) {
        logger_interface_->info("[P2PService] Routing " + msg.command +
                                " to OnGetUtreexoProof handler");
        OnGetUtreexoProof(peer_addr, msg);
    }
    else if (msg.command == MessageCommands::GETUTREEXOHDRS && OnGetUtreexoHeaders) {
        logger_interface_->info("[P2PService] Routing " + msg.command +
                                " to OnGetUtreexoHeaders handler");
        OnGetUtreexoHeaders(peer_addr, msg);
    }
    // Phase 9.3: Proof gossip protocol (invproof/getproof/proofdata)
    else if (msg.command == MessageCommands::INVPROOF && OnInvProof) {
        logger_interface_->info("[P2PService] Routing invproof to OnInvProof handler");
        OnInvProof(peer_addr, msg);
    }
    else if (msg.command == MessageCommands::GETPROOF && OnGetProof) {
        logger_interface_->info("[P2PService] Routing getproof to OnGetProof handler");
        OnGetProof(peer_addr, msg);
    }
    else if (msg.command == MessageCommands::PROOFDATA && OnProofData) {
        logger_interface_->info("[P2PService] Routing proofdata to OnProofData handler");
        OnProofData(peer_addr, msg);
    }
    // Handle NOTFOUND via chainstate so only matching block requests are cleared.
    else if (msg.command == "notfound") {
        if (chainstate_) {
            chainstate_->HandleNotFoundFromPeer(peer_addr, msg.payload);
        }
    }
    else {
        // Log unknown messages for debugging
        logger_interface_->debug("[P2PService] Received message '" + msg.command +
                      "' from " + peer_addr + " (" +
                      std::to_string(msg.payload.size()) + " bytes)");
    }
}

bool P2PService::checkTxRate(const std::string& peer_addr) {
    std::lock_guard<std::mutex> lock(rate_tracker_mutex_);
    auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();

    auto& state = tx_rate_tracker_[peer_addr];

    if (now_ms - state.window_start > 1000) {
        state.window_start = now_ms;
        state.headers_count = 0;  // reusing struct field for tx count
    }

    state.headers_count++;
    state.last_headers_time = now_ms;

    return state.headers_count <= MAX_TX_PER_SECOND;
}

bool P2PService::checkHeadersRate(const std::string& peer_addr) {
    std::lock_guard<std::mutex> lock(rate_tracker_mutex_);
    auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();

    return daemon::admitHeadersMessage(now_ms, MAX_HEADERS_PER_SECOND,
                                       headers_rate_tracker_[peer_addr]);
}

void P2PService::NoteHeadersRequested(const std::string& peer_addr) {
    std::lock_guard<std::mutex> lock(rate_tracker_mutex_);
    daemon::noteHeadersRequested(headers_rate_tracker_[peer_addr]);
}

} // namespace dinero
