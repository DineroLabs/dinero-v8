#pragma once
#include "p2p/start_once_due.h"
#include "common/stoppable_wait.h"
#include "daemon/iservice.h"
#include "p2p/self_reachability.h"
#include "daemon/p2p_manager.h"
#include "daemon/services/prune_service.h"
#include "daemon/services/header_refresh_coalescer.h"
#include "daemon/services/headers_receive_limit.h"
#include "daemon/services/stale_tip_recovery.h"  // issue #214: StaleTipState + decision
#include "daemon/services/anchor_reconnect_policy.h"  // 2026-09-16: connect-only gap fix
#include "daemon/services/block_ingress_gate.h"
#include "primitives/uint256.h"
#include "network/bounded_worker.h"
#include "network/port_mapper.h"
#include "network/stun_client.h"      // NAT traversal Phase C1 (unique_ptr<StunClient> member)
#include "network/tor_control.h"
#include "network/embedded_tor_process.h"
#include "network/tor_runtime_controller.h"
#include "version.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <memory>
#include <string>
#include <functional>
#include <cstdint>
#include <utility>
#include <vector>
#include <unordered_map>
#include <mutex>

namespace dinero {
namespace daemon {class DatadirGuard;}
namespace p2p {class OrchardCatalogServer;class OrchardCatalogDownload;class OrchardPhoneHistoryDownload;class OrchardHistoryCache;class WalletFundingDownload;class WalletInputProofDownload;class WalletInputProofServer;}

// Forward declarations
class ILogger;
namespace consensus {
enum class HeaderRequestMode : uint8_t;
struct OrchardSnapshotSection;
}
namespace daemon {
class AddressManagerService;
}

/**
 * P2PService - IService wrapper for P2PManager
 *
 * Wraps the P2P networking layer into IService lifecycle:
 * - Init() wires dependencies from DaemonContext
 * - Start() starts P2P networking (listening + seed connections)
 * - Stop() cleanly disconnects all peers and stops threads
 *
 * Dependencies: Logger, Config, Chainstate, Mempool
 *
 * The P2PManager provides:
 * - Peer discovery and connection management
 * - Bitcoin-like P2P protocol (version, verack, ping/pong, addr, inv, getdata)
 * - Message broadcasting and routing
 * - Persistent peer database
 * - Adaptive keepalive
 * - Thread-safe async message sending
 */
class P2PService : public IService {
#ifdef DINERO_TEST_ORCHARD_ORIGIN
    friend struct SnapshotImportedKeyHistoryTestAccess;
#endif
public:
    struct NetworkTotals {
        uint64_t bytes_recv{0};
        uint64_t bytes_sent{0};
    };
    // Same defaults as ::P2PManager::RelayServiceLimits (the owner's caps).
    struct RelayServiceLimits {
        size_t max_circuits{8};
        uint64_t bandwidth_bytes_per_second{200ULL * 1024};
        size_t max_circuits_per_peer{2};
        uint32_t circuit_lifetime_seconds{1800};
        uint32_t requests_per_peer_per_minute{6};
    };
    struct RelayServiceStatus {
        std::string mode{"automatic"};
        bool enabled{false};
        RelayServiceLimits limits{};
        std::string message;
    };
    struct NetworkStatus {
        struct AddrmanSnapshot {
            bool available{false};
            size_t total_addresses{0};
            size_t new_addresses{0};
            size_t tried_addresses{0};
            size_t terrible_addresses{0};
            size_t banned_addresses{0};
            size_t relay_candidates{0};
            double avg_success_rate{0.0};
        };

        struct DynamicP2PGovernorSnapshot {
            bool available{false};
            std::string mode{"dry_run"};
            std::string candidate_source{"connected_peers"};
            size_t connected_outbound{0};
            size_t configured_seed_hot{0};
            size_t relay_capable_seen{0};
            std::vector<std::string> hot_peers;
            std::vector<std::string> warm_candidates;
            std::vector<std::string> relay_registration_candidates;
            std::vector<std::string> demote_candidates;
        };

        bool network_active{false};
        bool listening{false};
        uint16_t listen_port{0};
        size_t connections{0};
        size_t inbound{0};
        size_t outbound{0};
        size_t configured_seed_peers{0};
        size_t configured_seed_connections{0};
        size_t discovered_connections{0};
        size_t relay_peer_connections{0};
        std::vector<std::pair<std::string, uint16_t>> advertised_addresses;
        // True iff an EXPLICIT/confirmed reachable address (operator externalip
        // or port-mapping) is advertised — not merely a Gap-1-learned one. Used
        // by the relay-fallback gate so NAT'd nodes stay eligible.
        bool has_explicit_advertised{false};
        AddrmanSnapshot addrman;
        bool dynamic_p2p_enabled{true};
        std::string dynamic_p2p_mode{"active_slow_churn"};
        DynamicP2PGovernorSnapshot dynamic_p2p_governor;
        bool port_mapping_requested{false};
        bool port_mapping_active{false};
        bool port_mapping_upnp_compiled{false};
        bool port_mapping_natpmp_compiled{false};
        uint64_t port_mapping_attempts{0};
        uint64_t port_mapping_renewals{0};
        std::string port_mapping_mode{"disabled"};
        std::string port_mapping_protocol;
        std::string port_mapping_external_address;
        uint16_t port_mapping_external_port{0};
        std::string port_mapping_message;
        bool onion_transport_configured{false};
        bool onion_transport_enabled{false};
        bool onion_transport_reachable{false};
        bool onion_transport_auto_detected{false};
        std::string onion_proxy;
        std::string onion_transport_message;
        bool onion_service_requested{false};
        bool onion_service_active{false};
        std::string onion_service_address;
        std::string onion_service_authentication;
        std::string onion_service_message;
        std::string onion_service_mode{"off"};
        bool onion_service_embedded{false};

        // NAT traversal Phase C1: STUN-discovered public IP+port. Empty
        // when discovery hasn't completed or failed. Independent of
        // port_mapping_external_address (that one comes from UPnP/NAT-PMP);
        // surfacing both lets operators see whether UPnP-discovered and
        // STUN-discovered agree (they usually do; disagreement = double NAT).
        std::string stun_discovered_address;
        std::string stun_server_used;
        std::string stun_message;
        // NAT mapping measured by STUN on the P2P UDP port (RFC 4787):
        // "endpoint_independent", "endpoint_dependent" or "unknown" (fewer
        // than two servers answered, or QUIC is off so STUN used its own
        // ephemeral socket and says nothing about the P2P port).
        std::string nat_mapping{"unknown"};
        bool nat_port_preserving{false};
        std::vector<std::string> nat_reflexive;  // distinct addresses servers saw
        uint32_t nat_servers{0};                 // servers that answered
        int64_t nat_measured_at{0};              // unix seconds; 0 = never
        // Relay-coordinated hole punching outcomes (getnetworkinfo "hole_punch").
        ::P2PManager::PunchStats hole_punch;
        ::P2PManager::BroadcastStats broadcasts;
        // Direct QUIC peers on UDP at the P2P port.
        // Inbound peers on a real socket or direct QUIC (relay circuits are
        // not evidence that our own address is dialable).
        size_t direct_inbound{0};
        // Dial-back verification state of our own candidate addresses.
        std::vector<dinero::p2p::CandidateStatus> self_reachability;
        bool quic_listening{false};
        uint16_t quic_listen_port{0};
        size_t quic_sessions{0};
        bool local_relay{false};
        uint64_t relay_quota_month_bytes{0};
        uint64_t relay_quota_month_limit{0};
        std::string relay_paused_reason;
        std::vector<std::string> relay_registered;  // relays that confirmed us
        bool relay_active{false};
        std::string relay_mode{"auto"};
        size_t relay_hints_received_self{0};
        size_t relay_hints_received_relay{0};
        size_t relay_hints_evicted_expired{0};
        size_t relay_hints_evicted_failure{0};
        size_t relay_directory_entries{0};
        size_t relay_directory_grace_pending{0};
    };

    P2PService() = default;
    ~P2PService() override;

    std::string Name() const override { return "P2PManager"; }

    /**
     * Initialize P2P service with dependencies from context
     * - Stores logger, config, chainstate, mempool references
     * - Configures listen port and external IP from config
     * - Creates P2PManager instance
     */
    bool Init(DaemonContext& ctx) override;

    /**
     * Start P2P networking
     * - Loads persistent peer database
     * - Starts listening on configured port
     * - Connects to seed nodes
     * - Starts peer connection manager
     * - Wires message handlers to chainstate/mempool
     */
    bool Start() override;

    /**
     * Stop P2P networking
     * - Saves persistent peer database
     * - Disconnects all peers cleanly
     * - Stops all networking threads
     */
    void Stop() override;

    /**
     * Get reference to wrapped P2PManager
     * Use this to access P2P functionality
     */
    std::shared_ptr<p2p::ServiceDirectory> service_directory() const { return service_directory_; }
    ::P2PManager& get() { return *p2p_mgr_; }
    const ::P2PManager& get() const { return *p2p_mgr_; }
    // Unpublished downloaded proof data only. The closed-store handoff must
    // reauthenticate independently under its retained root/selected ownership.
    std::shared_ptr<const consensus::OrchardSnapshotSection> ReadyActivationCatalog() const;
    uint64_t OrchardCatalogExpectedBytes() const;
    std::shared_ptr<p2p::OrchardPhoneHistoryDownload> PhoneHistoryDownload() const;
    std::shared_ptr<p2p::WalletFundingDownload> WalletFundingBodies() const;
    // Explicit wallet history acquisition, PUBLIC DATA only. Existing cache
    // records are immutable and strictly rechecked, never repaired on failure.
    // A null result means a bounded network request is pending; unsupported
    // root retention and corrupt records throw rather than falling back.
    std::shared_ptr<const std::vector<uint8_t>> WalletHistoricalBody(const uint256&,bool acquire = true) const;
    std::shared_ptr<p2p::WalletInputProofDownload> WalletInputProofs() const;
    // Borrow only the App's actual root guard; Stop joins all users before
    // App releases it. Never acquire a second operator-root lock for a cache.
    void SetPhoneHistoryRoot(const daemon::DatadirGuard* guard){phone_history_root_=guard;}

    /**
     * Event hooks for block/tx relay
     * These are set by DaemonApp to wire P2P → Chainstate/Mempool
     */
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnNewBlock;
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnNewTx;
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnInv;
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnGetData;

    // Phase C.3: Headers-first sync hooks
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnGetHeaders;
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnHeaders;
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnCompactBlock;
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnGetBlockTxn;
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnBlockTxn;

    // Phase P.3: Utreexo block relay (CSN receives block + proof)
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnUtxoBlock;

    // Phase #4: Utreexo tx relay (CSN receives tx + per-input proofs)
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnUtxoTx;

    // Phase 7.4: Utreexo proof serving protocol (bridge nodes)
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnGetUtreexoProof;
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnGetUtreexoHeaders;

    // Phase 9.3: Proof gossip protocol (best-effort proof availability)
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnInvProof;
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnGetProof;
    std::function<void(const std::string& peer_addr, const ::P2PMessage& msg)> OnProofData;

    // Forward commonly used methods for convenience
    size_t GetPeerCount() const { return p2p_mgr_ ? p2p_mgr_->get_peer_count() : 0; }
    std::vector<::PeerInfo> GetConnectedPeers() const {
        return p2p_mgr_ ? p2p_mgr_->get_connected_peers() : std::vector<::PeerInfo>{};
    }

    // Canonical getheaders ingress. Every trigger (connect, announcement,
    // continuation, recovery) reserves HeaderSyncManager's single flight and
    // therefore starts from the best-header chain rather than the active tip.
    bool RequestHeaders(const std::string& peer_addr,
                        consensus::HeaderRequestMode mode,
                        const char* reason);
    // Called for every getheaders sent to `peer_addr`: its reply is let through
    // the headers receive limit uncounted.
    void NoteHeadersRequested(const std::string& peer_addr);
    // #738 follow-up (audit 2026-09-14, HIGH-1): peer evidence for the stale-tip
    // clock. Called by the OnHeaders handler only when a `headers` message
    // inserted new headers (headersMessageResetsStaleClock), never for the
    // empty/duplicate reply to our own probe. Thread-safe (atomic).
    void NotePeerHeadersLearned() {
        peer_header_events_.fetch_add(1, std::memory_order_relaxed);
    }
    bool ConnectToPeer(const std::string& address, uint16_t port) {
        return p2p_mgr_ ? p2p_mgr_->connect_to_peer(address, port) : false;
    }
    bool DisconnectPeer(const std::string& peer_address) {
        if (!p2p_mgr_) return false;
        p2p_mgr_->disconnect_peer(peer_address);
        return true;
    }
    bool BanPeer(const std::string& target, std::chrono::seconds duration) {
        return p2p_mgr_ ? p2p_mgr_->ban_peer(target, duration) : false;
    }
    bool UnbanPeer(const std::string& target) {
        return p2p_mgr_ ? p2p_mgr_->unban_peer(target) : false;
    }
    void ClearBannedPeers() {
        if (p2p_mgr_) p2p_mgr_->clear_banned_peers();
    }
    std::vector<::P2PManager::BanEntry> ListBannedPeers() const {
        return p2p_mgr_ ? p2p_mgr_->list_banned_peers() : std::vector<::P2PManager::BanEntry>{};
    }
    bool IsPeerBanned(const std::string& address, uint16_t port = 0) const {
        return p2p_mgr_ ? p2p_mgr_->is_peer_banned(address, port) : false;
    }
    bool AddSeedNode(const std::string& address, uint16_t port) {
        if (!p2p_mgr_) return false;
        p2p_mgr_->add_seed_node(address, port);
        return true;
    }
    bool RemoveSeedNode(const std::string& address, uint16_t port) {
        return p2p_mgr_ ? p2p_mgr_->remove_seed_node(address, port) : false;
    }
    std::vector<std::pair<std::string, uint16_t>> GetAddedNodes() const {
        return p2p_mgr_ ? p2p_mgr_->get_seed_nodes() : std::vector<std::pair<std::string, uint16_t>>{};
    }
    bool SetNetworkActive(bool active);
    bool IsNetworkActive() const { return p2p_mgr_ ? p2p_mgr_->is_network_active() : false; }
    size_t SendPingToAll();
    NetworkTotals GetNetworkTotals() const;
    NetworkStatus GetNetworkStatus() const;
    network::TorRuntimeStatus SetOnionServiceEnabled(bool enabled);
    network::TorRuntimeStatus SetOnionServiceMode(const std::string& mode);
    // Setter for the auto-mode relay-active toggle. Today mining.start /
    // mining.stop are the canonical callers (mining → carry more value →
    // worth running as a public relay), but any subsystem with a reason
    // to engage the auto relay role can call this — the lever isn't
    // exclusively a mining concern. See docs/network-participation.md.
    void SetRelayActive(bool active);
    bool IsRelayRoleEnabled() const;
    std::string RelayMode() const;
    RelayServiceStatus GetRelayServiceStatus() const;
    RelayServiceStatus SetRelayService(const std::string& mode,
                                       const RelayServiceLimits& limits);
    void BroadcastMessage(const ::P2PMessage& msg) {
        if (p2p_mgr_) p2p_mgr_->broadcast_message(msg);
    }

    // Headers-first block announcements may arrive hundreds of times during a
    // fast regtest/mining burst.  Coalesce those hints so our own getheaders
    // requests cannot make an honest peer exceed the inbound headers limiter.
    void RequestHeadersRefreshForBlockAnnouncement(const std::string& peer_addr);

    // Credit a peer for a block it announced: its height when we hold the
    // header, otherwise "ahead of us". Peer heights otherwise only moved when a
    // peer sent headers that were new to us, so every peer but the first
    // announcer looked behind (stale eligibility and header-flight takeover).
    void NoteBlockAnnouncement(const std::string& peer_addr, const uint256& block_hash);
    
    // Protocol constants (Dinero-specific)
    static constexpr uint32_t GetProtocolVersion() { return 70016; }
    static std::string GetUserAgent() { return DineroUserAgent(); }
    const std::string& AdvertisedUserAgent() const { return advertised_user_agent_; }

private:
    // Allows the lifecycle regression to install a real manager and a
    // deliberately blocked logger without initializing unrelated services.
    friend struct P2PServiceStopTestAccess;
    friend struct P2PServiceRateTestAccess;
    // Only after scheduler/network workers have joined. Break callback and
    // dependency cycles so a stopped service graph can actually be destroyed.
    void ReleaseStoppedDependencies();
    const std::shared_ptr<p2p::ServiceDirectory> service_directory_ =
        std::make_shared<p2p::ServiceDirectory>();
    std::unique_ptr<::P2PManager> p2p_mgr_;
    // P2P peer handlers are concurrent. Only one handler may ingest a given
    // block payload until its callback returns; different blocks stay parallel.
    BlockIngressGate block_ingress_gate_;

    // Logger dependencies (dual pattern during migration):
    // - logger_: Legacy LoggerService (keep for compatibility during migration)
    // - logger_interface_: New ILogger dependency injection (actively used)
    std::shared_ptr<class LoggerService> logger_;
    ILogger* logger_interface_ = nullptr;

    std::shared_ptr<class ConfigService> config_;
    std::shared_ptr<class ChainstateService> chainstate_;
    std::shared_ptr<class MempoolService> mempool_;
    std::shared_ptr<daemon::PruneService> prune_;
    std::shared_ptr<daemon::AddressManagerService> address_manager_;

    // P2P configuration
    uint16_t listen_port_ = 20999;
    std::string advertised_user_agent_ = DineroUserAgent();
    std::string external_ip_;
    std::string peers_file_path_;
    std::string relay_hints_file_path_;
    std::unique_ptr<network::TorRuntimeController> onion_runtime_;
    std::unique_ptr<network::EmbeddedTorProcess> embedded_tor_;
    network::TorOnionServiceConfig tor_onion_config_{};
    network::TorOnionServiceConfig external_tor_onion_config_{};
    std::string tor_mode_{"automatic"};
    std::string embedded_tor_path_;
    std::atomic<bool> onion_service_requested_{false};
    std::vector<std::string> seed_nodes_;
    std::vector<std::pair<std::string, uint16_t>> reconnect_targets_;
    bool offline_mode_{false};
    std::string onion_proxy_;
    // Preserve the operator's configured endpoint while automatic mode
    // temporarily points P2PManager at the embedded Tor child.
    std::string external_onion_proxy_;
    bool onion_proxy_configured_{false};
    bool onion_proxy_auto_detected_{false};
    bool onion_proxy_reachable_{false};
    std::string onion_proxy_message_{"disabled"};
    mutable std::mutex port_mapping_status_mutex_;
    bool port_mapping_requested_{false};
    bool port_mapping_active_{false};
    std::string port_mapping_mode_{"disabled"};
    std::string port_mapping_protocol_;
    std::string port_mapping_external_address_;
    uint16_t port_mapping_external_port_{0};
    std::string port_mapping_message_{"not requested"};
    uint64_t port_mapping_attempts_{0};
    uint64_t port_mapping_renewals_{0};
    // Port-mapping discovery (UPnP SSDP + IGD SOAP, NAT-PMP) is synchronous
    // and can stall for tens of seconds on routers that respond to SSDP but
    // hang on SOAP. Running it on P2PService::Start() froze dinero-qt at
    // launch. Move the discovery off the init thread. StopPortMapping waits a
    // bounded time; a worker still blocked in a router call is abandoned.
    network::BoundedWorker port_mapping_worker_;

    // NAT traversal Phase C1: STUN client + mirror of last result. Shared
    // so the QuicEndpoint's STUN handler can hold it weakly: a datagram
    // arriving during teardown then finds no client instead of a dead one.
    std::shared_ptr<network::StunClient> stun_client_;
    bool stun_on_p2p_port_{false};  // sends through the QuicEndpoint socket
    mutable std::mutex stun_status_mutex_;
    std::string stun_discovered_address_;
    std::string stun_server_used_;
    std::string stun_message_{"not run"};
    std::string nat_mapping_{"unknown"};
    bool nat_port_preserving_{false};
    std::vector<std::string> nat_reflexive_;
    uint32_t nat_servers_{0};
    int64_t nat_measured_at_{0};
    std::chrono::steady_clock::time_point stun_next_round_{};

    // Public relay role policy (Tier 3 of the three-tier model — see
    // docs/network-participation.md). Tier 1 (be a full P2P node) and
    // Tier 2 (try to be reachable, register through a relay if direct
    // inbound fails) are unconditionally on for every dinero-qt /
    // dinerod instance — neither depends on this flag or on mining.
    //
    // This flag governs only Tier 3: do we ADVERTISE NODE_RELAY and
    // accept dial-throughs from OTHER NAT'd peers? That tier carries a
    // real bandwidth/resource cost so it stays opt-in.
    //
    // Modes:
    //   p2p.relay=1/on/true  -> Tier 3 on, always.
    //   p2p.relay=0/off/no   -> Tier 3 off, always.
    //   p2p.relay=auto/unset -> Tier 3 on while this flag is set. Today
    //                          mining.start / mining.stop are the only
    //                          callers that flip the flag (mining moves
    //                          more value through the node, so the
    //                          incremental relay cost pays for itself);
    //                          future triggers — operator dashboard
    //                          opt-in toggle, spare-bandwidth heuristic,
    //                          etc. — can flip the same lever via
    //                          SetRelayActive() without protocol change.
    std::atomic<bool> relay_active_{false};
    std::atomic<bool> relay_verified_{false};  // dial-back verified reachable
    mutable std::mutex relay_service_mutex_;
    RelayServiceStatus relay_service_status_{};
    std::string relay_service_policy_path_;
    std::string relay_quota_path_;

    // Periodic sync loop for headers-first + block scheduler in P2PService mode.
    std::atomic<bool> scheduler_tick_running_{false};
    StoppableWait scheduler_tick_pause_;
    std::thread scheduler_tick_thread_;
    std::chrono::milliseconds scheduler_tick_interval_{std::chrono::seconds(5)};
    std::chrono::steady_clock::time_point last_reconnect_probe_{};
    std::chrono::steady_clock::time_point dynamic_p2p_started_at_{};
    std::chrono::steady_clock::time_point last_dynamic_p2p_churn_{};
    std::chrono::seconds reconnect_probe_interval_{std::chrono::seconds(15)};

    std::mutex header_refresh_mutex_;
    std::unordered_map<std::string, daemon::HeaderRefreshState> header_refresh_states_;
    // The last block a peer announced before we had its header. The peer was
    // credited with a guessed height; the header tells the real one.
    struct AnnouncedBlock { uint256 hash; uint32_t guessed_height = 0; };
    std::unordered_map<std::string, AnnouncedBlock> announced_blocks_;
    void SettleAnnouncedHeights();
    std::chrono::milliseconds header_refresh_minimum_interval_{std::chrono::seconds(1)};
    bool SendHeadersRefreshNow(const std::string& peer_addr);

    void FlushTrailingHeaderRefreshes(std::chrono::steady_clock::time_point now);

    // ── In-daemon staleness recovery (issue #214) ────────────────────────────
    // A node that has finished syncing relies on inv/headers announcements to
    // learn about new blocks. If those stop arriving on long-lived connections
    // (stale peer state), the best header freezes and the node silently falls
    // behind — it thinks it is "Synced" while the network moves on. The
    // BlockDownloadScheduler only acts on MISSING blocks below the known header
    // tip, so a frozen header tip leaves it idle. We detect a stalled best
    // header here and recover by re-issuing getheaders (pulling what the stale
    // connections stopped pushing). The external fleet height-watchdog stays as
    // a backstop until this is confirmed against a live stall; a peer-rotation
    // tier is deferred (see #214).
    //
    // The WHEN-to-act decision lives in DecideStaleTipAction (stale_tip_recovery.h)
    // so it can be unit-tested without sockets/singletons; this struct holds the
    // mutable stall-tracking state it advances. MaybeRecoverStaleTip() reads the
    // live height/peer-count, calls the decision, and does the getheaders I/O.
    daemon::StaleTipState stale_tip_state_;
    // #738: count of `headers` messages processed from peers (bumped in
    // HandleP2PMessage on the network thread, read by the scheduler tick). The
    // stall clock is keyed to THIS, not to our best-header height, so our own
    // mined blocks cannot mask a silent peer that sits on a heavier chain.
    std::atomic<uint64_t> peer_header_events_{0};
    // #738: HeaderSyncManager grants a single request flight, so each recovery
    // attempt reaches only the first eligible peer. Rotate the starting peer
    // across attempts so a multi-peer node eventually probes every peer.
    // Scheduler-tick thread only.
    std::size_t stale_probe_cursor_{0};
    // #738 follow-up (audit 2026-09-14, HIGH-2): rate limit (steady seconds of
    // the last warning) for the "getheaders not sent: flight already owned"
    // warning in RequestHeaders(). Any thread may call RequestHeaders().
    std::atomic<int64_t> inflight_refusal_warning_last_s_{0};
    // Tunables. The threshold MUST sit several block-times above the normal
    // inter-block gap, NOT at it: TARGET_SPACING_SEC is 120s and block arrival is
    // Poisson, so ~37% of healthy gaps already exceed 120s. A 120s threshold
    // would therefore fire getheaders on roughly a third of all normal blocks —
    // log spam, and worse, it destroys the stall signal (you could no longer
    // tell a real stall from a routine quiet gap). 600s = 5× spacing puts the
    // false-fire rate at e^-5 (~0.7%), while staying below the external
    // height-watchdog's 900s so in-daemon recovery remains the first responder.
    std::chrono::seconds staleness_threshold_{std::chrono::seconds(600)};
    std::chrono::seconds staleness_getheaders_interval_{std::chrono::seconds(60)};
    void MaybeRecoverStaleTip(std::chrono::steady_clock::time_point now);
    // Offers the waiting payments to all peers again, and saves them.
    void MaybeRepeatWaitingPayments(std::chrono::steady_clock::time_point now);
    std::chrono::steady_clock::time_point last_payment_repeat_{std::chrono::steady_clock::now()};

    // Event-driven catch-up: if a peer later advertises or validates to a
    // height above our current header view, ask that peer immediately instead
    // of waiting for the stale-tip timer. Throttled by peer+height.
    std::mutex peer_tip_getheaders_mutex_;
    std::unordered_map<std::string, uint32_t> last_peer_tip_getheaders_height_;
    void MaybeRequestHeadersForPeerTip(const std::string& peer_addr,
                                       uint32_t peer_height,
                                       const char* reason);

    // Internal message handler
    void HandleP2PMessage(const std::string& peer_addr, const ::P2PMessage& msg);
    std::shared_ptr<p2p::OrchardCatalogServer> orchard_catalog_server_;
    mutable std::mutex orchard_catalog_download_mutex_;
    std::shared_ptr<p2p::OrchardCatalogDownload> orchard_catalog_download_;
    std::shared_ptr<p2p::OrchardPhoneHistoryDownload> orchard_phone_history_;
    std::shared_ptr<p2p::WalletFundingDownload> wallet_funding_bodies_;
    std::shared_ptr<p2p::OrchardHistoryCache> wallet_history_cache_;
    std::shared_ptr<p2p::WalletInputProofDownload> wallet_input_proofs_;
    std::shared_ptr<p2p::WalletInputProofServer> wallet_input_server_;
    const daemon::DatadirGuard* phone_history_root_=nullptr;
    std::shared_ptr<p2p::OrchardCatalogDownload> CatalogDownload() const;
    void StopCatalogWorkers();
    void StartOrchardHistoryWorkers();
    // Starts the snapshot-history workers the first time they are needed;
    // safe to call again and again (see the definition).
    void EnsureSnapshotHistoryWorkers();
    std::mutex snapshot_history_start_mutex_;
    p2p::StartOnceDue snapshot_history_start_;
    void StartSchedulerTickLoop();
    void StopSchedulerTickLoop();
    bool IsDynamicP2PActive() const;
    std::string DynamicP2PMode() const;
    void MaybeRunDynamicP2PActiveChurn(std::chrono::steady_clock::time_point now);
    void StartPortMappingIfEnabled();

    // NAT traversal Phase C1: launch a STUN discovery round on a fresh
    // ephemeral UDP socket. Asynchronous — result is mirrored into
    // stun_discovered_address_ / stun_message_ under stun_status_mutex_,
    // and on success calls p2p_mgr_->add_advertised_address().
    void StartStunDiscoveryIfEnabled();
    void RunStunRound();
    // Scheduler tick: re-measure once stun_next_round_ passes.
    void MaybeRemeasureStun();
    void StopPortMapping();

    // Peer handlers run concurrently, including insertions for different peers.
    // Guard both maps and each complete window/count update.
    std::mutex rate_tracker_mutex_;

    // Per-peer headers rate limiting (eclipse/DoS protection)
    // Tracks timestamps of recent headers messages per peer
    struct HeadersRateState {
        int64_t last_headers_time{0};   // Unix ms of last headers message
        uint32_t headers_count{0};       // Headers messages in current window
        int64_t window_start{0};         // Start of current 1-second window
    };
    // Replies to our own getheaders are not counted (headers_receive_limit.h).
    std::unordered_map<std::string, daemon::HeadersReceiveState> headers_rate_tracker_;
    static constexpr uint32_t MAX_HEADERS_PER_SECOND = 32;  // Max headers msgs/sec/peer

    /**
     * Check if peer is allowed to send another headers message
     * Returns false if rate exceeded — caller should score the peer
     */
    bool checkHeadersRate(const std::string& peer_addr);

    // Per-peer tx rate limiting (RBF flood protection)
    // Limits total tx messages per peer to prevent RBF churn DoS
    std::unordered_map<std::string, HeadersRateState> tx_rate_tracker_;
    static constexpr uint32_t MAX_TX_PER_SECOND = 10;  // Max tx msgs/sec/peer
    bool checkTxRate(const std::string& peer_addr);
};

} // namespace dinero
