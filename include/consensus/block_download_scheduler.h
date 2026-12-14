/**
 * Phase N.4: Blocks-after-Headers Download Scheduler
 *
 * Purpose: Download block bodies for validated headers.
 *
 * Responsibilities:
 * - Identify missing blocks (headers without bodies)
 * - Schedule sequential block downloads (one at a time)
 * - Validate blocks against headers
 * - Store blocks (but NOT activate chainstate)
 *
 * Constraints (Locked):
 * ❌ NO ActivateBestChain
 * ❌ NO UTXO mutation
 * ❌ NO parallelism (one at a time)
 * ❌ NO reorg logic
 * ✅ Download + verify only
 * ✅ Single-threaded, deterministic order
 *
 * Architecture:
 * - Scheduler decides intent (which blocks to fetch)
 * - P2P layer executes (sends getdata messages)
 * - Callbacks translate intent → action (like Phase N.3)
 */

#pragma once

#include "primitives/uint256.h"
#include "primitives/block.h"
#include "consensus/drain_failure_streak.h"  // #371 persistent-drain escalation
#include "storage/block_storage.h"         // For FilePosition
#include "p2p/block_download_scheduler.h"  // For SyncPhase enum (Phase W.2.6 Enhancement #3)
#include <atomic>
#include <chrono>
#include <random>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <string>
#include <thread>
#include <cstdint>
#include <span>

namespace dinero {

// Forward declaration for block storage
class BlockStorage;

namespace consensus {

// Forward declarations
class HeaderChainSelector;
struct HeaderIndexEntry;

// ============================================================================
// Block Fetch State
// ============================================================================

enum class FetchStatus {
    MISSING,     // Header exists, body not downloaded
    REQUESTED,   // getdata sent, waiting for response
    RECEIVED,    // Block downloaded and verified (stored to flat file)
    CONNECTING,  // Stored body is currently being offered to chainstate
    CONNECTED,   // Block connected to chainstate (chain tip advanced)
    INVALID      // Block failed connection validation (permanent stop)
};

struct BlockFetchState {
    uint256 block_hash;
    uint32_t height;
    FetchStatus status;
    FilePosition stored_pos;  // Set when status becomes RECEIVED
    std::chrono::steady_clock::time_point request_time;  // When REQUESTED was set
    std::chrono::steady_clock::time_point received_time; // First receipt in this retry cycle
    uint32_t retry_count = 0;
    std::string chosen_peer;
    // The stored body was offered to the chainstate and came back
    // ACCEPTED_NOT_ACTIVE: it is indexed on a side branch and ActivateBestChain
    // owns it from here. The drain must not offer it again (each offer is a
    // full acceptance pass under the block-ingress lock); it is promoted to
    // CONNECTED once the active chain carries this hash at this height.
    bool side_accepted = false;
    // Ordered CSN proof validation and replay/delta persistence completed for
    // this exact hash. Receipt alone is not this acknowledgment or activation.
    bool stateless_proof_staged = false;

    BlockFetchState(const uint256& hash, uint32_t h)
        : block_hash(hash), height(h), status(FetchStatus::MISSING) {}
};

// Result classification for scheduler-driven chainstate connection.
// This is richer than a bool so TryConnectStoredBlocksLocked can make deterministic
// recovery decisions without re-request loops.
enum class ConnectBlockResult {
    CONNECTED,           // Block is now on the active chain
    ACCEPTED_NOT_ACTIVE, // Block accepted/indexed but not active at this height yet
    INVALID,             // Invalid block (do not re-request this child)
    MISSING_PARENT,      // Parent block/header not present yet
    WAITING_PARENT,      // Parent is known/queued but not connected yet
    DUPLICATE,           // Already connected/known
    UNREADABLE_BODY,     // Stored body became unreadable; discard position and download again
    TEMPORARY_FAIL,      // Retry same child later

    // NON-TERMINAL: another thread is mid-acceptance of this hash. Not
    // success, not failure, not the peer's fault. See BlockRejectCode::
    // CONCURRENT_IN_FLIGHT for why no terminal code can express it.
    CONCURRENT_IN_FLIGHT
};

// ============================================================================
// Block Download Scheduler
// ============================================================================

class BlockDownloadScheduler {
public:
    /**
     * Construct block download scheduler.
     *
     * @param header_chain Header chain to observe for missing blocks
     * @param block_storage Block storage for persisting downloaded blocks (optional)
     */
    explicit BlockDownloadScheduler(HeaderChainSelector* header_chain,
                                    dinero::BlockStorage* block_storage = nullptr);

    ~BlockDownloadScheduler();

    // ========================================================================
    // Core Methods
    // ========================================================================

    /**
     * Called when headers are processed.
     * Identifies new headers without bodies and queues them for download.
     */
    void OnHeadersProcessed();

    /** True after OnHeadersProcessed() has been called at least once. */
    bool HeadersSynced() const { return headers_processed_.load(); }

    /**
     * Called when a peer returns NOTFOUND for a block we requested.
     * Clears the hash from in-flight tracking and triggers a rate-limited
     * rescan from the actual chainstate tip, dropping stale-branch entries
     * that will never be served.
     *
     * @param hash Hash of the block the peer doesn't have
     */
    void OnBlockNotFound(const uint256& hash);

    /**
     * Same as above, but records WHICH peer returned NOTFOUND (issue #241).
     * A peer that NOTFOUNDs a block at height H is treated as lacking block
     * *bodies* at all heights <= H — e.g. AssumeUTXO snapshot peers advertise
     * the full chain tip yet lack pre-snapshot bodies — and is excluded from
     * subsequent getdata for those heights, so a from-genesis catch-up no
     * longer wedges when the peer set includes such peers.
     */
    void OnBlockNotFound(const uint256& hash, const std::string& peer_key);

    /**
     * Peers excluded from the *current* in-flight getdata (body-incapable for
     * that block's height). DispatchDeferredSends() sets this immediately
     * before invoking the send_getdata callback; the callback reads it
     * synchronously on the same thread. thread_local (issue #241/#214: sends
     * are dispatched outside mutex_, so concurrent dispatching threads each
     * carry their own handoff slot). Only meaningful inside the callback.
     */
    const std::unordered_set<std::string>& CurrentRequestSkipPeers() const {
        return current_request_skip_peers_;
    }

    const std::string& CurrentRequestPreferredPeer() const {
        return current_request_preferred_peer_;
    }

    /**
     * True iff the getdata currently being dispatched to the send callback is an
     * AssumeUTXO history-backfill request. Set by DispatchDeferredSends just
     * before each callback, read synchronously by that callback on the same
     * thread. The wiring uses it to request a raw MSG_BLOCK for backfill (archival
     * bridges can't serve historical utreexo proofs, so MSG_UTREEXO_BLOCK goes
     * unserved and wedges the backfill) instead of MSG_UTREEXO_BLOCK. Only
     * meaningful inside the callback.
     */
    bool CurrentRequestIsBackfill() const {
        return current_request_is_backfill_;
    }

    /**
     * Called when a block is received from a peer.
     * Validates block against header and stores if valid.
     *
     * @param block The received block
     * @return true if block is valid and stored
     */
    bool OnBlockReceived(const Block& block, FilePosition* stored_pos_out = nullptr);

    // Header-selected Orchard body storage only: exact framing/identity/size
    // checks, never proof or canonical acceptance. An expected archival
    // backfill goes to storage only. Stateless mode supports tip downloads
    // only, and requires the explicit compact typed callback.
    bool OnOrchardBlockReceived(std::span<const uint8_t> bytes);

    /**
     * #375: consume a block ONLY if it is an expected AssumeUTXO backfill
     * body (store-only path — never enters tip-connect bookkeeping and never
     * touches the forward-validation cursor). Returns false with ZERO side
     * effects otherwise — safe to call for any below-cursor utxoblk before
     * the CSN stale-duplicate drop. (OnBlockReceived cannot be used for this:
     * its non-backfill path stores unconditionally into the tip queue.)
     */
    bool OnBackfillBodyReceived(const Block& block);

    /**
     * Main tick - drives download scheduler.
     * Should be called periodically (e.g., every second).
     *
     * Decides when to request the next block.
     */
    void Tick();

    void StartConvergenceDriver();
    void StopConvergenceDriver();
    bool IsConvergenceDriverRunning() const { return driver_running_.load(); }
    void NotifyBestHeaderAccepted(const uint256& hash, uint32_t height,
                                  const std::string& announcing_peer);

    /**
     * FIX 2 (issue #186): central block-download deferral. If set, Tick() calls
     * this predicate and requests NO new blocks while it returns true —
     * regardless of which call site invoked Tick(). This is the single choke
     * point that lets a pending AssumeUTXO snapshot bootstrap keep the UTXO set
     * empty until the snapshot loads. The predicate must be cheap + non-blocking
     * (it runs under the scheduler mutex); wire it to
     * ChainstateService::IsSnapshotBootstrapPending().
     */
    void SetDeferCheck(std::function<bool()> defer_check) {
        defer_check_ = std::move(defer_check);
    }

    // ========================================================================
    // Status Queries
    // ========================================================================

    /**
     * Check if queued tip blocks are connected and the active height has
     * caught up with the best eligible header. Downloaded bodies alone do not
     * make the active chain synchronized.
     */
    bool IsFullySynchronized() const;

    /** True while canonical tip work still needs download or activation service. */
    bool HasPendingTipWork() const;

    /**
     * Check if a block hash is in the scheduler queue (missing/requested/received).
     * This spans the full queued range and is broader than in-flight.
     */
    bool IsBlockExpected(const uint256& hash) const;

    /**
     * Check if a block hash was explicitly requested and is currently in-flight.
     * Use this for strict unsolicited-block gating during IBD.
     */
    bool IsBlockInFlight(const uint256& hash) const;

    /**
     * Check if a block is either in-flight or expected (atomic query).
     * Thread-safe: holds mutex for the entire check, avoiding TOCTOU races
     * when ScanForMissingBlocks clears and rebuilds in_flight_blocks_.
     */
    bool IsBlockKnown(const uint256& hash) const;

    /**
     * Check if a block was received and stored by this scheduler.
     */
    bool HasReceivedBlock(const uint256& hash) const;

    /**
     * Get number of blocks still missing.
     */
    size_t GetMissingBlockCount() const;

    /**
     * Get number of blocks currently in flight.
     */
    size_t GetInFlightCount() const;

    /**
     * Get number of queued blocks not yet marked as received.
     * Includes both MISSING and REQUESTED states.
     */
    size_t GetQueuedBlockCount() const;

    /**
     * Get maximum window size (for buffer capacity checks).
     */
    uint32_t GetMaxInFlight() const { return max_in_flight_; }

    /**
     * True once the P2P send callback is wired and the scheduler can issue
     * real getdata requests instead of queueing inert in-flight entries.
     */
    bool HasSendGetDataCallback() const { return static_cast<bool>(send_getdata_callback_); }

    /**
     * Daemon hook: report how many peers a staged getdata was actually sent to.
     * Called right after the send_getdata_callback_ dispatch (which runs outside
     * mutex_). recipient_count == 0 means the request reached NO peer — e.g. the
     * daemon's per-block peer selection (CSN bridge filter + body-incapable
     * skip-set) filtered out every capable peer. RequestNextBlock() had already
     * marked the block REQUESTED and inserted it into in_flight_blocks_ (counting
     * against max_in_flight_), but no peer will respond, so the entry would pin a
     * phantom in-flight slot. max_in_flight_ such phantoms wedge the whole
     * download window with the tip frozen (observed: scheduler in_flight=16,
     * per-peer inflight=0). On 0 recipients this reverts the block to MISSING so
     * the slot frees and the next Tick() retries it. No-op when recipient_count>0.
     */
    void NotifyGetDataDispatched(const uint256& block_hash, size_t recipient_count,
                                 const std::string& chosen_peer = {});

    /**
     * Re-request a block that failed validation.
     * Resets the block's status from REQUESTED/RECEIVED back to MISSING
     * so the next Tick() will request it again.
     *
     * @param block_hash Hash of the block to re-request
     * @return true if the block was found and reset
     */
    bool ReRequestBlock(const uint256& block_hash);

    /**
     * Mark a queued block permanently invalid.
     * Clears any in-flight/received bookkeeping so Tick() stops re-requesting it.
     *
     * @param block_hash Hash of the block to mark invalid
     * @return true if the block was found and marked invalid
     */
    bool MarkBlockInvalid(const uint256& block_hash);

    // Called by the ordered CSN worker only after successful proof validation
    // and durable replay/delta staging. Acknowledges a current RECEIVED hash;
    // never changes canonical membership or turns missing/invalid data valid.
    bool AcknowledgeStatelessProofStaged(const uint256& block_hash);


    /**
     * Mark a queued block as consumed by the ordered validation path.
     *
     * In stateless CSN mode, proof validation happens outside the scheduler,
     * so a block can be fully validated before the active chain switches to it.
     * Marking it CONNECTED here prevents duplicate frontier retries and allows
     * the scheduler to advance to the next competing-branch block.
     *
     * @param block_hash Hash of the block to mark connected/consumed
     * @return true if the block was found and updated
     */
    bool MarkBlockConnected(const uint256& block_hash);

    /**
     * Check whether a queued block has already been marked CONNECTED.
     */
    bool IsBlockConnected(const uint256& hash) const;

    // ========================================================================
    // Phase W.2.6 Enhancement #3: Sync Phase Detection
    // ========================================================================

    /**
     * Get current sync phase (Phase W.2.6 RPC integration)
     *
     * Determines sync phase based on download state:
     * - IBD: Significant number of blocks missing (> 5% of chain)
     * - CATCHING_UP: Some blocks missing (1-5% of chain)
     * - STEADY_STATE: Fully synchronized (no missing blocks)
     *
     * @return Current sync phase
     */
    dinero::SyncPhase GetCurrentPhase() const;

    // ========================================================================
    // Callbacks (P2P Layer Registers These)
    // ========================================================================

    /**
     * Callback type for sending getdata message.
     *
     * Parameters:
     *   - block_hash: Hash of block to request
     *   - block_height: header-chain height of the block. The wiring layer uses
     *     it to send the getdata only to peers whose advertised height covers
     *     the block. Peers that can't have it would otherwise reply NOTFOUND and
     *     cancel the in-flight request (see OnBlockNotFound), which is what
     *     stalls a far-behind node whose peer set includes other lagging peers.
     */
    using SendGetDataCallback = std::function<void(const uint256& block_hash, uint32_t block_height)>;

    /**
     * Callback type for disconnecting peer (on invalid block).
     *
     * Parameters:
     *   - peer_id: Peer that sent invalid block
     *   - reason: Why we're disconnecting
     */
    using DisconnectPeerCallback = std::function<void(uint64_t peer_id, const std::string& reason)>;

    /**
     * Set callback for sending getdata.
     */
    void SetSendGetDataCallback(SendGetDataCallback callback) {
        send_getdata_callback_ = callback;
    }

    /**
     * Callback type for connecting a stored block to chainstate.
     *
     * Parameters:
     *   - block: The block to connect
     *   - source: Source identifier for logging
     * Returns: classified result used by the drain policy
     */
    using ConnectBlockCallback = std::function<ConnectBlockResult(const Block& block, const std::string& source)>;

    // Exact mixed bodies have no implicit historical Block conversion.
    using ConnectBlockBytesCallback = std::function<ConnectBlockResult(
        const std::vector<uint8_t>&, const uint256&, uint32_t, const std::string&)>;

    // Set before dispatch begins. Called outside the scheduler mutex with
    // owned exact bytes and the captured header-selected identity.
    void SetConnectBlockBytesCallback(ConnectBlockBytesCallback callback) {
        connect_block_bytes_callback_ = std::move(callback);
    }

    // Explicit compact Orchard path, configured before dispatch. Historical
    // stateless bodies still require their separate ordered proof worker.
    // Invoked outside mutex_; the callback must authenticate the live compact
    // storage owner and perform canonical validation before CONNECTED.
    void SetCompactOrchardConnectCallback(ConnectBlockBytesCallback callback) {
        std::lock_guard<std::mutex> lock(mutex_);
        compact_orchard_connect_callback_ = std::move(callback);
    }

    /** Callback for the actual chainstate tip, used for tip+1 ordering. */
    using GetTipHeightCallback = std::function<uint32_t()>;

    /**
     * Callback type for querying the chainstate block hash at a given height.
     * Used by ScanForMissingBlocks to detect chain forks and find the
     * divergence point so that reorg blocks are correctly queued.
     *
     * @param height  Block height to query
     * @param out_hash  Output: block hash at that height in the active chain
     * @return true if the chainstate has a block at that height
     */
    using GetBlockHashAtHeightCallback = std::function<bool(uint32_t height, uint256& out_hash)>;

    /**
     * Callback type for external backpressure (e.g., CSN pending reorder buffer).
     *
     * Return value should represent the number of additional outstanding blocks
     * currently held outside scheduler in-flight tracking. Tick() will account
     * for this when deciding whether to request more blocks.
     */
    using ExternalBackpressureCallback = std::function<size_t()>;

    /**
     * Set callback for connecting stored blocks to chainstate.
     * Called by TryConnectStoredBlocksLocked() for each block in height order.
     */
    void SetConnectBlockCallback(ConnectBlockCallback callback) {
        connect_block_callback_ = callback;
    }

    /**
     * Set callback for querying the actual chainstate tip height.
     */
    void SetGetTipHeightCallback(GetTipHeightCallback callback) {
        get_tip_height_callback_ = callback;
    }

    /**
     * Set callback for querying the chainstate block hash at a given height.
     */
    void SetGetBlockHashAtHeightCallback(GetBlockHashAtHeightCallback callback) {
        get_block_hash_at_height_callback_ = callback;
    }

    /**
     * Set callback for external backpressure accounting.
     * Pass empty/null callback to disable.
     */
    void SetExternalBackpressureCallback(ExternalBackpressureCallback callback) {
        external_backpressure_callback_ = callback;
    }

    /**
     * Enable/disable stateless CSN mode.
     * In stateless mode, ordered proof validation drives activation and the
     * scheduler must not connect flat-file blocks directly.
     */
    void SetStatelessMode(bool enabled) {
        stateless_mode_ = enabled;
    }


    /**
     * Set callback for disconnecting peer.
     */
    void SetDisconnectPeerCallback(DisconnectPeerCallback callback) {
        disconnect_peer_callback_ = callback;
    }

    /**
     * Get the expected block hash at a given height from the header chain.
     * Used by reorder buffer to reject poisoned blocks.
     *
     * @param height Block height to query
     * @param out_hash Output: expected hash at that height
     * @return true if header exists at that height
     */
    bool GetExpectedHashAtHeight(uint32_t height, uint256& out_hash) const;

    /**
     * Set the local chainstate tip height.
     * Blocks at or below this height are considered already synced.
     * @param height The current local tip height
     */
    void SetLocalTipHeight(uint32_t height) {
        const uint32_t prior = local_tip_height_.exchange(height);
        if (height < prior) rescan_after_tip_regression_.store(true);
        driver_cv_.notify_all();
    }

    // Safe while the chainstate's activation lock is held: this only sets an
    // atomic flag. Tick performs the actual rescan after that lock is released.
    void RequestTipRescan() {
        rescan_after_tip_regression_.store(true);
        driver_cv_.notify_all();
    }

    /**
     * Deferred-AssumeUTXO drain ceiling.
     *
     * In classic deferred mode the active chain deliberately does NOT advance
     * past the snapshot base until background replay finishes. The drain's
     * "is this block on the active chain?" check therefore can never succeed
     * for base+1, and its CONNECTED -> RECEIVED downgrade re-reads and
     * re-connects the same body forever. Measured on a live node: 83,738
     * re-connections of one height, each paying an fsync, with zero pre-base
     * bodies fetched -- the replay it was waiting for starved.
     *
     * Draining above the ceiling is futile work by construction, so stop
     * there and let backfill use the pipeline. Set active=false in
     * forward-connect mode, where the tip legitimately passes the base.
     *
     * @param active  whether a deferred ceiling applies at all
     * @param ceiling_height  the snapshot base height
     */
    void SetDeferredDrainCeiling(bool active, uint32_t ceiling_height) {
        std::lock_guard<std::mutex> lock(mutex_);
        deferred_drain_ceiling_active_ = active;
        deferred_drain_ceiling_height_ = ceiling_height;
    }

    /** Test seam: how many drains stopped at the ceiling. */
    uint64_t GetDeferredCeilingStopsForTest() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return deferred_ceiling_stops_;
    }

    // issue #216: override the stale-request timeout. Primarily a test seam (the
    // default 30s can't be exercised deterministically otherwise); also usable
    // to tune re-request aggressiveness.
    void SetStaleRequestTimeoutSeconds(uint32_t secs) {
        std::lock_guard<std::mutex> lock(mutex_);
        stale_request_timeout_seconds_ = secs;
        if (secs == 0) tip_retry_timeout_ = std::chrono::milliseconds(0);
    }

    void SetTipRetryTimeout(std::chrono::milliseconds timeout) {
        std::lock_guard<std::mutex> lock(mutex_);
        tip_retry_timeout_ = timeout;
    }

    // How long a peer whose tip requests keep timing out is left out of
    // getdata (see slow_peers_).
    void SetSlowPeerCooldown(std::chrono::milliseconds cooldown) {
        std::lock_guard<std::mutex> lock(mutex_);
        slow_peer_cooldown_ = cooldown;
    }

    // Stall watchdog (defense-in-depth net): if the tip makes no progress for
    // this many seconds while blocks are still queued, Tick() force-recovers —
    // clears the per-peer body-incapable skip-set and resets all in-flight
    // requests to MISSING for an unfiltered retry. Catches any download-stall
    // class (phantom in-flight, skip-set poisoning, peer-selection wedge) without
    // a human noticing. Default well above the 30s stale-request timeout so it is
    // a true last resort, not a competitor to normal retry. 0 disables it. Also a
    // test seam (set small to exercise deterministically).
    void SetStallWatchdogSeconds(uint32_t secs) {
        std::lock_guard<std::mutex> lock(mutex_);
        stall_watchdog_seconds_ = secs;
    }

    // Test accessor: number of peer demotions across BOTH per-queue skip-sets
    // (tip + backfill). Used to assert watchdog recovery and #241 poisoning.
    size_t GetSkipSetSizeForTest() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return tip_peer_lacks_body_at_or_below_.size() +
               backfill_peer_lacks_body_at_or_below_.size();
    }

    // Test accessor: demotions in the backfill (pre-base) skip-set only. Bug #4
    // regression: a tip-queue NOTFOUND must leave this at 0.
    size_t GetBackfillSkipSetSizeForTest() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return backfill_peer_lacks_body_at_or_below_.size();
    }

    // ========================================================================
    // AssumeUTXO pre-base body backfill (spec Release Gate item 2)
    // ========================================================================
    //
    // Separate low-priority queue: never touches missing_blocks_ or
    // IsFullySynchronized (fast-bootstrap nodes stay "synced" while history
    // backfills). Serviced by Tick() only when tip sync has no pending work
    // (Task 2). Queue population + accounting live here (Task 1).

    /** Progress snapshot returned by GetBackfillProgress(). */
    struct BackfillProgress {
        bool enabled = false;
        uint32_t start_height = 0;
        uint32_t end_height = 0;
        uint64_t total = 0;        ///< bodies missing at Enable time
        uint64_t completed = 0;    ///< bodies received+stored since Enable
        uint64_t in_flight = 0;    ///< bodies currently in-flight
    };

    /**
     * Register a predicate that answers "does this node already have the body
     * for (hash, height)?" — used by EnableBackfill to skip existing bodies.
     * The callback is invoked under mutex_ during EnableBackfill only.
     *
     * Lock-order contract: the callback is invoked under the scheduler
     * mutex_; the callback must not re-enter the scheduler nor acquire any
     * lock that is ever held while calling scheduler methods. The daemon
     * wires a pure metadata probe (ChainDB point lookup + flat-file stat,
     * no application lock) which trivially satisfies this.
     */
    void SetHasBlockBodyCallback(std::function<bool(const uint256&, uint32_t)> cb);

    /**
     * Register a hash-precise lookup for a durably stored tip body. Blocks may
     * arrive through the relay/acceptance path while this scheduler still owns
     * a REQUESTED entry. Adopting the persisted FilePosition lets the drainer
     * consume that body instead of timing out and downloading it again.
     * Invoked under mutex_; the callback must obey the same lock-order contract
     * as SetHasBlockBodyCallback.
     */
    void SetGetBlockBodyPositionCallback(
        std::function<std::optional<FilePosition>(const uint256&, uint32_t)> cb);

    /**
     * #309: persist body-position metadata for a stored-but-not-yet-connected
     * block (e.g. a competing side-branch above the active tip) so
     * HasArchivalBlockBody / the import loop recognize the stored body and the
     * branch tip can become a reorg candidate. Unlike the probe above, this is
     * invoked OUTSIDE the scheduler mutex (after unlock in OnBlockReceived), so
     * the callback MAY take application locks and write ChainDB. Return true
     * once the locator is recorded or a readable copy was already present.
     * A failed publication leaves the background request outstanding.
     */
    void SetPersistBodyPositionCallback(
        std::function<bool(const uint256&, const FilePosition&)> cb) {
        persist_body_position_callback_ = std::move(cb);
    }

    /**
     * Queue canonical heights [start_height, end_height] whose bodies are
     * missing, for low-priority backfill.  Idempotent: re-calling with the
     * same (range, anchor) is a no-op (progress is preserved).  Calling with
     * a DIFFERENT (range, anchor) while enabled first performs the full
     * DisableBackfill cleanup — old queue entries are erased from
     * in_flight_blocks_ before repopulating, so a direct base change with
     * requests on the wire cannot leak in-flight slots.  A refused call
     * (anchor not known / height mismatch) therefore also leaves backfill
     * DISABLED, so the caller's periodic re-arm genuinely retries.
     *
     * end_anchor_hash is the trust root (the AssumeUTXO snapshot base block
     * hash): the walk anchors on THAT header by hash and follows parent
     * links, never on the best chain by height. The snapshot load gate is
     * existence-only — the best header chain may diverge below the base
     * (side-branch snapshot, or a majority-work header fork during the
     * validation window), and a height-anchored walk would queue the FORK's
     * bodies. If no header with end_anchor_hash exists at end_height,
     * backfill is NOT enabled (caller re-arms periodically).
     *
     * Population uses a single backward walk over parent pointers rather than
     * per-height GetHeaderAtHeight() calls (avoids O(n²) on a 33k-range).
     */
    void EnableBackfill(uint32_t start_height, uint32_t end_height,
                        const uint256& end_anchor_hash);

    /**
     * Clear the backfill queue and reset all backfill accounting.
     * In-flight entries are removed from in_flight_blocks_ so the main
     * window accounting stays correct (no orphaned in-flight counts).
     */
    void DisableBackfill();

    /** Return a snapshot of current backfill progress (thread-safe). */
    BackfillProgress GetBackfillProgress() const;

    // #298: validation discovered pre-base heights with no readable body. For
    // each (hash,height): if the body is already durably stored (HasBlockBody
    // callback) skip it; otherwise (re)insert it into the backfill fetch set as
    // MISSING so the next Tick()/drain re-issues a getdata — even when the
    // original backfill window already reported itself complete. Returns the
    // number actually re-queued. This is the reconciliation edge that stops the
    // one-shot window from stranding heights validation later reports unreadable.
    size_t RequestMissingBackfillBodies(
        const std::vector<std::pair<uint256, uint32_t>>& want);

    /**
     * Give the validation worker one priority backfill lane for its earliest
     * unreadable canonical body. Unlike RequestMissingBackfillBodies, this is
     * safe while the bulk window is still active: an already-REQUESTED entry is
     * left untouched, while a timed-out MISSING entry is serviced before the
     * round-robin cursor on the next Tick. The remaining backfill slots keep
     * bulk traversal moving, so an unavailable frontier cannot starve the rest
     * of the window. A null hash clears the lane.
     */
    void SetBackfillValidationFrontier(const uint256& hash, uint32_t height);

    // #298 wake-on-store: invoked (outside mutex_) immediately after a backfill
    // body is verified, stored, and counted. Lets the background validation
    // worker re-attempt reads on delivery instead of polling. The callback must
    // NOT re-enter the scheduler; it is fired after the scheduler mutex_ is
    // released so it may safely touch its own mutex/condvar.
    void SetOnBackfillBodyStored(std::function<void()> cb);

    /**
     * Get the local chainstate tip height.
     */
    uint32_t GetLocalTipHeight() const {
        return local_tip_height_.load();
    }

private:
    struct StatelessFrontier {
        size_t idx;
        bool reorg_barrier;
    };

    // #375: shared consume path for an expected backfill body (see .cpp).
    bool ConsumeExpectedBackfillLocked(const Block& block, const uint256& block_hash,
                                       std::unique_lock<std::mutex>& lock);

    bool CompleteBackfillStoreLocked(const uint256& hash, const FilePosition& pos,
                                     std::unique_lock<std::mutex>& lock);
    size_t FindBackfillIndexLocked(const uint256& hash) const;

    // #371: escalates persistent drain TEMPORARY_FAIL at one height to an
    // ERROR log (once per stuck height) instead of infinite silent retries.
    DrainFailureStreak drain_failure_streak_;

    // Header chain to observe
    HeaderChainSelector* header_chain_;

    // Block storage for persisting downloaded blocks (Phase N.4.4)
    dinero::BlockStorage* block_storage_;

    // Queue of blocks to fetch (ordered by height)
    std::vector<BlockFetchState> missing_blocks_;

    // Currently in-flight blocks (windowed download)
    std::unordered_set<uint256> in_flight_blocks_;

    // O(1) lookup for expected blocks (mirrors missing_blocks_ hashes)
    std::unordered_set<uint256> expected_blocks_;

    // Maximum blocks in flight simultaneously (window size)
    uint32_t max_in_flight_ = 16;

    // Cursor: index into missing_blocks_ for next MISSING scan (amortized O(n))
    size_t next_missing_idx_ = 0;

    // Local chainstate tip height (blocks at or below are already synced).
    // Mutable: IsFullySynchronized() refreshes from callback to prevent stale-tip stalls.
    mutable std::atomic<uint32_t> local_tip_height_{0};
    // Operator invalidation/reorg can lower the active tip while the download
    // driver is running. The setter is lock-free; Tick rebuilds under mutex_.
    mutable std::atomic<bool> rescan_after_tip_regression_{false};
    uint64_t observed_eligibility_generation_{0};  // guarded by mutex_

    // True after OnHeadersProcessed() has been called at least once.
    // Before this, the scheduler hasn't populated missing_blocks_ yet,
    // so empty missing_blocks_ does NOT mean "synced".
    std::atomic<bool> headers_processed_{false};

    // FIX 2 (issue #186): when set + returns true, Tick() requests no new blocks
    // (central deferral for a pending AssumeUTXO snapshot bootstrap; keeps the
    // UTXO set empty so the snapshot can load).
    std::function<bool()> defer_check_;

    // CSN/stateless mode uses the ordered OnUtxoBlock path for activation.
    bool stateless_mode_ = false;

    // Guards all mutable scheduler state (missing_blocks_, in_flight_blocks_,
    // expected_blocks_, etc.) against concurrent access from P2P handler
    // threads calling OnHeadersProcessed/OnBlockReceived/Tick simultaneously.
    // Deferred-AssumeUTXO drain ceiling; see SetDeferredDrainCeiling.
    // Bounded, jittered backoff for concurrent-in-flight collisions.
    //
    // A losing racer must retry -- the winner's outcome is unknown, so the
    // height still needs a terminal answer -- but retrying every tick against
    // a slow winner is a hot loop. Backoff is per height, doubles, and is
    // capped; jitter keeps several racers from re-colliding in lockstep.
    struct ConcurrentBackoff {
        uint32_t attempts = 0;
        std::chrono::steady_clock::time_point retry_after{};
    };
    std::unordered_map<uint32_t, ConcurrentBackoff> concurrent_backoff_;
    static constexpr uint32_t kConcurrentBackoffBaseMs = 50;
    static constexpr uint32_t kConcurrentBackoffCapMs  = 2000;

    bool deferred_drain_ceiling_active_{false};
    uint32_t deferred_drain_ceiling_height_{0};
    uint64_t deferred_ceiling_stops_{0};
    // Aggregate counter + rate limiter for the ceiling log (it would otherwise
    // be one line per drain pass, which is how we got 9.3 MB/min of logging).
    std::chrono::steady_clock::time_point last_ceiling_log_{};

    mutable std::mutex mutex_;

    // Blocks that have been received and stored (for parent-known checks).
    // Allows BlockAcceptor to distinguish "parent received but not connected"
    // from "parent truly unknown".
    std::unordered_set<uint256> received_blocks_;

    // P2P callbacks
    SendGetDataCallback send_getdata_callback_;
    // #309: invoked outside mutex_ to persist a stored body's position metadata.
    std::function<bool(const uint256&, const FilePosition&)> persist_body_position_callback_;
    DisconnectPeerCallback disconnect_peer_callback_;
    ConnectBlockCallback connect_block_callback_;
    ConnectBlockBytesCallback connect_block_bytes_callback_;
    ConnectBlockBytesCallback compact_orchard_connect_callback_;
    bool canonical_drain_active_ = false; // guarded by mutex_, includes unlocked callback
    GetTipHeightCallback get_tip_height_callback_;
    GetBlockHashAtHeightCallback get_block_hash_at_height_callback_;
    ExternalBackpressureCallback external_backpressure_callback_;
    std::function<std::optional<FilePosition>(const uint256&, uint32_t)>
        get_block_body_position_callback_;

    // #579: the last stale INVALID stateless frontier we re-seated to a new-branch
    // hash / halted on. Used only to log each distinct event once — the pre-fix
    // halt spammed ~265 identical lines per reorg. Not consensus state.
    uint256 last_reseated_invalid_frontier_;
    uint256 last_halted_invalid_frontier_;

    // Parent request throttling to avoid spamming repeated getdata for the same
    // missing parent while waiting for network delivery.
    std::unordered_map<uint256, std::chrono::steady_clock::time_point> parent_request_times_;
    static constexpr uint32_t parent_request_cooldown_seconds_ = 2;

    // Stale in-flight timeout: if a REQUESTED block hasn't been received after
    // this many seconds, reset it to MISSING so the next Tick() re-requests it
    // (potentially to different/newer peers that actually have the block).
    // Non-const so tests can force the timeout to fire (see SetStaleRequestTimeoutSeconds).
    uint32_t stale_request_timeout_seconds_ = 30;

    // Stall watchdog (see SetStallWatchdogSeconds). Tracks tip progress; when no
    // progress occurs for stall_watchdog_seconds_ while work is still queued,
    // Tick() force-recovers (clear skip-set + reset in-flight to MISSING). All
    // guarded by mutex_ (only touched inside TickLocked).
    uint32_t stall_watchdog_seconds_ = 90;
    uint32_t watchdog_last_progress_height_ = 0;
    std::chrono::steady_clock::time_point watchdog_last_progress_time_{};
    std::chrono::steady_clock::time_point watchdog_last_fire_{};
    std::chrono::steady_clock::time_point last_convergence_diag_{};

    // NOTFOUND rescan rate-limit: at most one RescanFromActualTip per this
    // many seconds when NOTFOUND responses arrive in bursts.
    std::chrono::steady_clock::time_point last_notfound_rescan_{};
    static constexpr uint32_t notfound_rescan_cooldown_seconds_ = 5;

    // Per-peer body-availability hint (issue #241), SEPARATED PER QUEUE (bug #4):
    // peer_key -> highest block height that peer returned NOTFOUND for, tracked
    // independently for the tip-sync queue and the AssumeUTXO backfill queue. A
    // peer is treated as lacking bodies at all heights <= its value FOR THAT
    // QUEUE ONLY, and is excluded from getdata for those heights on that queue.
    //
    // Keeping them separate is the bug #4 fix: a tip-sync NOTFOUND means the peer
    // lacks a post-snapshot body, which says NOTHING about whether it holds the
    // pre-snapshot (pre-base) bodies backfill needs. Sharing one map let a single
    // tip NOTFOUND at a height >= the snapshot base demote a peer out of the
    // ENTIRE backfill range — starving backfill of full archival peers that
    // actually hold every pre-base body. Guarded by mutex_.
    std::unordered_map<std::string, uint32_t> tip_peer_lacks_body_at_or_below_;
    std::unordered_map<std::string, uint32_t> backfill_peer_lacks_body_at_or_below_;

    // Skip-set for the current in-flight getdata, set by DispatchDeferredSends
    // immediately before each send_getdata callback and read synchronously by
    // that callback on the same thread (see CurrentRequestSkipPeers).
    // thread_local because sends are dispatched OUTSIDE mutex_ (issue
    // #241/#214) and concurrent Tick() callers must not race on it.
    static thread_local std::unordered_set<std::string> current_request_skip_peers_;
    static thread_local std::string current_request_preferred_peer_;

    // Companion to current_request_skip_peers_: true iff the getdata being
    // dispatched to the callback right now is an AssumeUTXO backfill request.
    // Set/cleared alongside the skip-set in DispatchDeferredSends. thread_local
    // for the same reason (sends dispatched OUTSIDE mutex_, issue #241/#214).
    static thread_local bool current_request_is_backfill_;

    // issue #241/#214: a getdata staged under mutex_ for dispatch after the
    // lock is released. Invoking the send callback under mutex_ let one
    // blocked peer-socket send() wedge every scheduler entry point (peer
    // handler threads via OnNewBlock -> Tick, the tick loop, status probes)
    // — the silent-stall / frozen-tip signature. The skip-set is snapshotted
    // at staging time so the daemon wiring sees the same exclusions it would
    // have seen under the lock.
    struct DeferredGetdata {
        uint256 block_hash;
        uint32_t height = 0;
        std::unordered_set<std::string> skip_peers;
        std::string preferred_peer;
        bool for_backfill = false;
    };
    std::vector<DeferredGetdata> deferred_sends_;  // guarded by mutex_

    std::unordered_map<uint256, std::string> announcing_peers_;
    std::chrono::milliseconds tip_retry_timeout_{750};

    // Peers whose tip-sync getdata keep expiring unanswered. Each expiry adds a
    // miss and each block the peer delivers cancels one; at kSlowPeerTimeouts
    // net misses the peer is staged into the request skip-set for
    // slow_peer_cooldown_. The daemon callback's liveness guard still never
    // drops to zero recipients.
    struct SlowPeer {
        uint32_t missed = 0;
        std::chrono::steady_clock::time_point demoted_at{};
    };
    static constexpr uint32_t kSlowPeerTimeouts = 2;
    std::unordered_map<std::string, SlowPeer> slow_peers_;  // guarded by mutex_
    std::chrono::milliseconds slow_peer_cooldown_{std::chrono::seconds(60)};
    std::atomic<bool> driver_running_{false};
    std::atomic<bool> driver_stop_{false};
    std::thread driver_thread_;
    mutable std::mutex driver_mutex_;
    mutable std::condition_variable driver_cv_;

    // ── AssumeUTXO backfill private state ────────────────────────────────────
    // Backfill queue entries reuse BlockFetchState (hash, height, status,
    // request_time) but live in their own vector with their own cursor so they
    // never pollute missing_blocks_, in_flight_blocks_, or expected_blocks_.
    std::vector<BlockFetchState> backfill_blocks_;
    size_t next_backfill_idx_ = 0;
    // Pending hash -> stable window index. Completion and frontier updates
    // must not scan the entire snapshot range for every delivered body.
    std::unordered_map<uint256, size_t> backfill_expected_;
    // Position publication drops mutex_. Reserve the hash across that call
    // and never credit a different window if the snapshot changes meanwhile.
    std::unordered_set<uint256> backfill_publishing_;
    uint64_t backfill_generation_ = 0;
    // Index into backfill_blocks_ for the background validator's earliest
    // unreadable body. Vector entries are never erased while a window is live,
    // so the index is stable until DisableBackfillLocked resets it.
    std::optional<size_t> backfill_validation_frontier_idx_;
    BackfillProgress backfill_progress_;
    uint256 backfill_anchor_hash_;  // trust root the active queue was walked from
    std::function<bool(const uint256&, uint32_t)> has_block_body_;

    // #298: fired (outside mutex_) after each successful backfill body store so
    // the validation worker can re-read on delivery instead of polling.
    std::function<void()> on_backfill_body_stored_;
    // #298 diag: timestamp of the most recent successful backfill store. Seeded
    // at construction so the "since_progress" diag never prints a bogus age.
    std::chrono::steady_clock::time_point backfill_last_progress_;

    // ========================================================================
    // Private Helpers
    // ========================================================================

    // Try to connect stored blocks to chainstate in strict height order.
    // Queries actual chainstate tip, then only connects block at tip+1.
    // If missing_blocks_ has a gap (doesn't cover tip+1), rescans the
    // header chain from the actual tip to fill the gap.
    // On connection failure (missing parent), requests the PARENT hash
    // via SendGetData — never re-requests the same child block.
    // Caller MUST hold mutex_.
    size_t TryConnectStoredBlocksLocked(std::unique_lock<std::mutex>& lock, size_t max_blocks = 32);

    // Stage a getdata for block_hash/block_height into deferred_sends_ with
    // its skip-set snapshot (from the per-queue *_peer_lacks_body_at_or_below_
    // maps, selected by StageGetdataLocked's for_backfill arg). Caller MUST
    // hold mutex_. The actual send happens in DispatchDeferredSends().
    // for_backfill selects which per-queue skip-set to apply (bug #4): backfill
    // requests must ignore tip-queue demotions and vice versa.
    void CreditTipBodyReceiptLocked(const std::string& peer);
    void StageGetdataLocked(const uint256& block_hash, uint32_t block_height,
                            bool for_backfill = false);

    // Drain deferred_sends_ (briefly re-acquiring mutex_ to swap it out) and
    // invoke send_getdata_callback_ for each entry WITHOUT holding mutex_.
    // Caller MUST NOT hold mutex_.
    void DispatchDeferredSends();

    // Tick() body. Caller MUST hold mutex_. Network sends are staged via
    // StageGetdataLocked and dispatched by Tick() after the lock is released.
    void TickLocked(std::unique_lock<std::mutex>& lock);

    // Stall watchdog, run at the top of TickLocked(). Tracks tip progress and,
    // on no-progress-with-work-queued for stall_watchdog_seconds_, force-recovers
    // (clear skip-set + reset in-flight to MISSING). Rate-limited. Caller MUST
    // hold mutex_.
    void MaybeRunStallWatchdogLocked(std::chrono::steady_clock::time_point now);

    // #298 diag: log a one-line snapshot of backfill state (enabled, window,
    // completed/total, in_flight, count of MISSING entries, seconds since the
    // last successful store). Caller MUST hold mutex_.
    void LogBackfillDiagLocked() const;

    // AssumeUTXO backfill servicing (Task 2). Caller MUST hold mutex_.
    // Holds a RESERVED share of the request window (#360 follow-up): half of
    // max_in_flight_ while any tip-queue entry is MISSING or REQUESTED, the
    // full window when tip sync is idle — so tip work can never starve the
    // pre-base bodies background validation is gated on. Backfill hashes
    // still live in in_flight_blocks_; total in-flight is bounded by
    // max_in_flight_ + quota. Sends are staged through the same #241
    // deferred-dispatch path (StageGetdataLocked → DispatchDeferredSends
    // after mutex_ release) — the send callback is NEVER invoked under
    // mutex_.
    void ServiceBackfillLocked();

    // DisableBackfill's body: erase the active backfill queue's hashes from
    // in_flight_blocks_ (so the shared window stays truthful) and reset all
    // backfill state/accounting. Caller MUST hold mutex_. Shared by
    // DisableBackfill and by EnableBackfill's (range, anchor)-change path so
    // a re-Enable with requests on the wire never leaks in-flight slots.
    void DisableBackfillLocked();

    // Shared verify+persist core for the tip and backfill receive paths
    // (Task 2 DRY): header-match validation, then flat-file write. Caller
    // MUST hold mutex_. track_received: the tip path records the hash in
    // received_blocks_ (parent-known checks + the #216 stale-timeout guard);
    // backfill bodies pass false — they are store-only and must never enter
    // connect bookkeeping.
    bool StoreVerifiedBlockLocked(const Block& block, FilePosition& out_pos,
                                  bool track_received);

    // Adopt a body stored by a parallel ingress path. Caller holds mutex_.
    bool AdoptStoredTipBodyLocked(BlockFetchState& fetch_state);

    /**
     * Scan header chain for missing blocks.
     * Updates missing_blocks_ queue.
     */
    void ScanForMissingBlocks();

    /**
     * Request next block from queue.
     * @return true if a block was requested, false if no MISSING blocks remain
     */
    bool RequestNextBlock();

    /**
     * Validate block against header.
     *
     * @param block Block to validate
     * @return true if block matches header
     */
    bool ValidateBlockAgainstHeader(const Block& block);

    /**
     * Store block to disk.
     * Does NOT activate chainstate.
     *
     * @param block Block to store
     * @param out_pos Output: file position where block was stored
     * @param track_received Record the hash in received_blocks_ (tip path
     *        only; backfill bodies are store-only and pass false)
     * @return true if stored successfully
     */
    bool StoreBlock(const Block& block, FilePosition& out_pos, bool track_received);

    /**
     * Rescan header chain from the actual chainstate tip.
     * Preserves RECEIVED/CONNECTED status for already-downloaded blocks.
     * Called when the drain detects a gap between chainstate tip and
     * the first block in missing_blocks_.
     */
    void RescanFromActualTip(uint32_t actual_tip);

    /**
     * In stateless mode, find the earliest queued block that must be
     * validated against the current active-chain pre-state before any later
     * descendants can safely be requested.
     *
     * Blocks below or at the current tip that already match the active chain
     * are auto-marked CONNECTED and skipped. If the first unresolved block is
     * at or below the tip, it becomes a reorg barrier and descendants must
     * wait for it to activate before more requests are issued.
     */
    std::optional<StatelessFrontier> FindStatelessFrontierLocked(uint32_t actual_tip);

    // Non-locking helpers for use within methods that already hold mutex_.
    // The public IsBlockInFlight/IsBlockExpected/etc. acquire mutex_ and
    // must NOT be called from Tick() or TryConnectStoredBlocksLocked() which
    // already hold it (std::mutex is non-recursive → deadlock).
    bool isBlockInFlightLocked(const uint256& hash) const {
        return in_flight_blocks_.count(hash) > 0;
    }
    bool isBlockExpectedLocked(const uint256& hash) const {
        return expected_blocks_.count(hash) > 0;
    }
};

} // namespace consensus
} // namespace dinero
