/**
 * Phase N.2: Header Sync State Machine
 *
 * Manages header-only network synchronization with explicit state tracking.
 *
 * Responsibilities:
 * - Track local best header vs peer-claimed best headers
 * - Request headers from peers when behind
 * - Process incoming headers via HeaderChainSelector
 * - Persist accepted headers via HeaderStore
 * - Handle peer timeouts and invalid headers
 *
 * NOT responsible for:
 * - Block body download (Phase N.3+)
 * - UTXO validation
 * - ChainDB activation
 * - Mempool updates
 */

#pragma once

#include "primitives/uint256.h"
#include "primitives/block.h"
#include <cstdint>
#include <string>
#include <map>
#include <vector>
#include <chrono>
#include <functional>
#include <mutex>
#include <optional>

namespace dinero {
namespace consensus {

// Forward declarations
class HeaderChainSelector;
class HeaderStore;

// ============================================================================
// Header Sync State
// ============================================================================

enum class HeaderSyncState {
    IDLE,                   // Not syncing, up to date
    REQUESTING_HEADERS,     // Waiting for headers response from peer
    PROCESSING_HEADERS,     // Validating and storing received headers
    STALLED,               // Active sync peer has stalled (timeout exceeded)
    CAUGHT_UP              // Downloaded all known headers, waiting for new announcements
};

// ============================================================================
// Peer Switch Reason
// ============================================================================

enum class PeerSwitchReason {
    STALL_TIMEOUT,         // Peer exceeded header download timeout
    INVALID_HEADERS,       // Peer sent headers that failed validation
    PEER_DISCONNECT,       // Peer disconnected voluntarily
    SYNC_COMPLETE,         // Received <2000 headers, caught up with peer
    NO_PROGRESS           // Peer not making progress on sync
};

// A request's purpose controls both eligibility and timeout policy. Refreshes
// may query an equal-height peer but retain the normal download timeout. Only
// stale-tip recovery is expected to fail fast so another peer can be tried.
enum class HeaderRequestMode : uint8_t {
    SYNCHRONIZATION,
    REFRESH,
    STALE_TIP_RECOVERY
};

// ============================================================================
// Peer Header State
// ============================================================================

struct PeerHeaderInfo {
    // Validated response frontier, which may still be on a lower-work fork.
    std::optional<uint256> continuation_hash;
    uint256 best_hash;              // Hash peer claims as their best
    uint32_t best_height;           // Height peer claims as their best
    uint64_t last_request_time;     // Timestamp of last getheaders sent (ms)
    uint64_t last_response_time;    // Timestamp of last headers received (ms)
    uint64_t sync_start_time;       // Timestamp when sync started with this peer (ms)
    uint64_t timeout_deadline;      // Timestamp when peer will be considered stalled (ms)
    uint32_t expected_headers_remaining; // Estimated headers remaining to download
    bool is_stalled;                // True if peer stopped responding
    bool is_misbehaving;            // True if peer sent invalid headers
    bool is_outbound;               // True if outbound connection (prefer for sync)
    // #738 follow-up (audit 2026-09-14, MEDIUM-1): when is_stalled /
    // is_misbehaving lapse (ms, manager clock); 0 = no penalty armed.
    uint64_t penalty_expires_at_ms;
    // Time the last full batch took to arrive after its request (ms). 0 = not
    // measured; UINT64_MAX = took the download over and has not answered.
    uint64_t batch_reply_ms;

    PeerHeaderInfo()
        : best_height(0)
        , last_request_time(0)
        , last_response_time(0)
        , sync_start_time(0)
        , timeout_deadline(0)
        , expected_headers_remaining(0)
        , is_stalled(false)
        , is_misbehaving(false)
        , is_outbound(false)
        , penalty_expires_at_ms(0)
        , batch_reply_ms(0)
    {
        best_hash.SetNull();
    }
};

// ============================================================================
// Header Sync Manager
// ============================================================================

class HeaderSyncManager {
public:
    struct ProcessResult {
        bool accepted{false};
        size_t inserted{0};
        size_t duplicates{0};
        bool request_more{false};
        // With request_more: the peer to ask instead of the sender, because
        // the sender is slow and this one is ahead. 0 = ask the sender.
        uint64_t request_from{0};
        // Highest exact header accepted from this complete batch, including duplicates.
        // Empty/rejected batches do not authorize a peer-height update.
        std::optional<uint32_t> accepted_height;
    };

    explicit HeaderSyncManager(
        HeaderChainSelector* chain_selector,
        HeaderStore* header_store = nullptr
    );
    ~HeaderSyncManager();

    // ========================================================================
    // State Machine Control
    // ========================================================================

    /**
     * Main sync tick - called periodically to drive state machine.
     * Decides when to request headers, check timeouts, etc.
     *
     * @param now_ms Optional current time in milliseconds (for testing).
     *               If 0, uses system clock.
     */
    void Tick(uint64_t now_ms = 0);

    /**
     * Get current sync state.
     */
    HeaderSyncState GetState() const;

    /**
     * Check if we're synchronized (caught up with all known headers).
     */
    bool IsSynchronized() const;

    // ========================================================================
    // Peer Management
    // ========================================================================

    /**
     * Register a peer and their claimed best header.
     * Called when peer sends VERSION message with start_height.
     */
    void AddPeer(uint64_t peer_id, uint32_t claimed_height, const uint256& claimed_best_hash);

    /**
     * Remove peer (disconnected).
     */
    void RemovePeer(uint64_t peer_id);

    /**
     * Update peer's claimed best header (from INV or HEADERS).
     */
    void UpdatePeerBest(uint64_t peer_id, uint32_t height, const uint256& hash);

    // Raise (never lower) what we know a peer has. A peer that sends or
    // announces a header we already hold still holds it; crediting only new
    // headers left every peer but the first announcer looking behind.
    void NotePeerHasHeader(uint64_t peer_id, uint32_t height, const uint256& hash);

    // A peer announced a block whose header we do not have, so it is ahead of
    // our best header even though its height is not known yet.
    void NotePeerAnnouncedUnknownBlock(uint64_t peer_id);

    // Best height we know the peer has, or 0 for an unknown peer.
    uint32_t PeerBestHeight(uint64_t peer_id) const;

    /**
     * Mark peer as stalled (timeout waiting for headers).
     */
    void MarkPeerStalled(uint64_t peer_id);

    /**
     * Mark peer as misbehaving (sent invalid headers).
     */
    void MarkPeerMisbehaving(uint64_t peer_id);

    /**
     * Mark peer as outbound connection (prefer for sync).
     */
    void MarkPeerOutbound(uint64_t peer_id, bool is_outbound);

    /**
     * Get best peer to request headers from (highest claimed height, not stalled).
     */
    uint64_t SelectBestPeer() const;

    // ========================================================================
    // Header Download
    // ========================================================================

    /**
     * Process received headers from a peer.
     * Returns true if headers were valid and accepted.
     * Returns false if headers were invalid (caller should punish peer).
     */
    bool ProcessHeaders(uint64_t peer_id, const std::vector<BlockHeader>& headers);

    /** Process headers and report actual insertions separately from duplicates. */
    ProcessResult ProcessHeadersWithResult(
        uint64_t peer_id, const std::vector<BlockHeader>& headers);

    /**
     * Generate block locator for getheaders request.
     * Returns list of hashes starting from our best header, walking back exponentially.
     */
    std::vector<uint256> GetHeaderLocator() const;

    /**
     * Check if we should request headers from a peer.
     * Returns true if peer has better headers and we're not already waiting.
     */
    bool ShouldRequestHeaders(uint64_t peer_id) const;

    /**
     * Atomically reserve the single header-request flight and capture a locator
     * from the current best-header chain. A synchronization request requires
     * the peer to be ahead; refresh and stale-tip recovery requests may query
     * an equal-height peer but still cannot overlap another request. Only
     * stale-tip recovery uses the short timeout.
     */
    std::optional<std::vector<uint256>> BeginHeadersRequest(
        uint64_t peer_id,
        HeaderRequestMode mode = HeaderRequestMode::SYNCHRONIZATION);

    /** Release a reserved request when transport send fails. */
    bool MarkHeadersRequestFailed(uint64_t peer_id);

    // ========================================================================
    // Statistics and Diagnostics
    // ========================================================================

    struct SyncStats {
        uint32_t local_best_height;
        uint32_t peer_best_height;
        uint32_t headers_behind;
        uint32_t active_peers;
        uint32_t stalled_peers;
        uint64_t current_sync_peer;
        // #738 follow-up (audit 2026-09-14, HIGH-2): age of the outstanding
        // request flight in ms (0 when none), so a refusal can name how long the
        // owner has held it.
        uint64_t current_sync_age_ms;
        HeaderSyncState state;
    };

    SyncStats GetStats() const;

    // #738 follow-up (audit 2026-09-14, HIGH-2): stale-tip recovery expects an
    // immediate `headers` reply, empty or not, so a silent peer must not pin
    // the single flight for the 15-minute download timeout. Ordinary refreshes
    // retain the normal timeout because a healthy peer can be busy syncing.
    // Override is for tests/regtest only.
    static constexpr uint64_t HEADERS_STALE_TIP_PROBE_TIMEOUT_MS = 60 * 1000;
    // A flight owner silent this long yields to a peer that is ahead, even if
    // the owner is credited as ahead (SJ fork, 2026-10-25).
    static constexpr uint64_t HEADERS_SILENT_FLIGHT_TAKEOVER_MS = 60 * 1000;
    // A peer that needs longer than this for a full batch hands the download
    // to a connected peer that is ahead and was faster or has not been tried.
    // A fresh node stayed on a relayed link that needed seconds per batch
    // while four direct peers were refused (2026-12-26).
    static constexpr uint64_t HEADERS_SLOW_BATCH_MS = 1000;
    // The peer that takes over must answer within this time, or the download
    // goes back (Tick) and the peer is not chosen this way again.
    static constexpr uint64_t HEADERS_HANDOVER_REPLY_TIMEOUT_MS = 30 * 1000;
    void SetStaleTipProbeTimeoutMs(uint64_t timeout_ms);

    // #738 follow-up (audit 2026-09-14, MEDIUM-1): how long a MarkPeerStalled /
    // MarkPeerMisbehaving penalty excludes a still-connected peer from
    // getheaders. Previously the flags were cleared only in AddPeer (reconnect),
    // so a peer that hit the header-gap recovery cap stayed connected but was
    // blacklisted from every getheaders — recovery probes included — for the
    // life of the connection. A repeat offence re-arms a full window.
    static constexpr uint64_t PEER_PENALTY_EXPIRY_MS = 10 * 60 * 1000;  // 10 minutes

    // ========================================================================
    // Peer Switch Callback
    // ========================================================================

    /**
     * Callback type for peer switch requests.
     * Called when HeaderSyncManager decides to switch peers.
     *
     * Parameters:
     *   - old_peer_id: Peer being abandoned (0 if none)
     *   - reason: Why the switch is happening
     */
    using PeerSwitchCallback = std::function<void(uint64_t old_peer_id, PeerSwitchReason reason)>;

    /**
     * Set callback for peer switch events.
     * P2P layer registers this to handle actual peer switching.
     */
    void SetPeerSwitchCallback(PeerSwitchCallback callback) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        peer_switch_callback_ = std::move(callback);
    }

    // ========================================================================
    // Testing Support
    // ========================================================================

    /**
     * Set custom time source for testing.
     * If set, GetCurrentTimeMs() will use this instead of system clock.
     */
    void SetTimeSource(std::function<uint64_t()> time_source) {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        time_source_ = std::move(time_source);
    }

private:
    // P2P callbacks run on peer threads. Keep peer state, request ownership,
    // and transitions serialized. Recursive use is intentional: callbacks may
    // synchronously re-enter request planning during a state transition.
    mutable std::recursive_mutex mutex_;

    // State machine state
    HeaderSyncState state_;

    // Chain state
    HeaderChainSelector* chain_selector_;  // Not owned
    [[maybe_unused]] HeaderStore* header_store_;  // Not owned, optional

    // Peer tracking
    std::map<uint64_t, PeerHeaderInfo> peers_;

    // Active sync peer (who we're currently requesting from)
    uint64_t active_sync_peer_;
    // Locator of the request in flight; meaningful while active_sync_peer_ != 0.
    std::vector<uint256> active_request_locator_;
    // Peer chosen to take the download over from a slow one, until its request
    // starts; and when that request must be answered (0 = no such request).
    uint64_t handover_peer_{0};
    uint64_t handover_deadline_ms_{0};

    // Peer switch callback (signals to P2P layer)
    PeerSwitchCallback peer_switch_callback_;

    // Custom time source for testing (if null, uses system clock)
    std::function<uint64_t()> time_source_;

    // #738 follow-up (audit 2026-09-14, HIGH-2): see
    // HEADERS_STALE_TIP_PROBE_TIMEOUT_MS.
    uint64_t stale_tip_probe_timeout_ms_{HEADERS_STALE_TIP_PROBE_TIMEOUT_MS};

    // Bitcoin Core timeout constants (from net_processing.cpp)
    static constexpr uint64_t HEADERS_DOWNLOAD_TIMEOUT_BASE_MS = 15 * 60 * 1000;  // 15 minutes
    static constexpr uint64_t HEADERS_DOWNLOAD_TIMEOUT_PER_HEADER_MS = 1;        // 1ms per header

    // Bitcoin protocol constant
    static constexpr size_t MAX_HEADERS_PER_MSG = 2000;

    // ========================================================================
    // Private Helpers
    // ========================================================================

    /**
     * Transition to new state (with logging for debugging).
     */
    void TransitionTo(HeaderSyncState new_state);

    /**
     * Get current time in milliseconds since epoch.
     */
    uint64_t GetCurrentTimeMs() const;

    /**
     * Check if we're behind any peer (peer has better headers than us).
     */
    bool IsBehindPeers() const;

    /**
     * Get highest claimed height among all non-misbehaving peers.
     */
    uint32_t GetPeerBestHeight() const;

    /**
     * Calculate timeout deadline for header download.
     * Formula: 15min + (expected_headers * 1ms)
     * Bitcoin Core pattern from net_processing.cpp
     */
    uint64_t CalculateTimeout(uint32_t expected_headers) const;

    /**
     * Update timeout deadline for active sync peer.
     * Called when starting sync or receiving headers.
     */
    void UpdateSyncTimeout(uint64_t peer_id);

    /**
     * Check if active sync peer has stalled (timeout exceeded).
     * Returns true if peer should be marked as stalled.
     */
    bool CheckForStall(uint64_t now_ms);

    /**
     * #738 follow-up (audit 2026-09-14, MEDIUM-1): clear is_stalled /
     * is_misbehaving on peers whose penalty window has lapsed. Caller holds
     * mutex_. Run from Tick() and BeginHeadersRequest().
     */
    void ExpirePeerPenalties(uint64_t now_ms);

    /**
     * True if `headers` can be the reply to the request in flight: they start
     * right after a hash of its locator. Caller holds mutex_.
     */
    bool AnswersActiveRequest(const std::vector<BlockHeader>& headers) const;

    /**
     * Peer to hand the download to when the peer in flight took
     * `slow_reply_ms` for a full batch: ahead of us, and never asked for a
     * full batch or measured faster. 0 if there is none. Caller holds mutex_.
     */
    uint64_t FasterPeer(uint64_t slow_reply_ms) const;

    /**
     * Request peer switch (signals to P2P layer via callback).
     * This is intent only - actual peer switch happens in P2P code.
     */
    void RequestPeerSwitch(PeerSwitchReason reason);

    /**
     * Count available alternative peers for sync.
     * Bitcoin Core pattern: don't disconnect last peer.
     */
    size_t CountAvailablePeers() const;
};

} // namespace consensus
} // namespace dinero
