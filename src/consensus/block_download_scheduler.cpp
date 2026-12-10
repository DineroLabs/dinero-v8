/**
 * Phase N.4: Blocks-after-Headers Download Scheduler Implementation
 */

#include "consensus/block_download_scheduler.h"
#include "consensus/header_chain.h"
#include "consensus/merkle_root.h"
#include "consensus/witness_commitment.h"
#include "consensus/utreexo_activation.h"
#include "consensus/orchard_profile.h"
#ifdef DINERO_HAS_ORCHARD_DOWNLOAD_READER
#include "primitives/orchard_block_reader.h"
#endif
#include "storage/block_storage.h"
#include "common/logger.h"
#include "daemon/block_write_metrics.h"  // g_durable_body_writes
#include <algorithm>

namespace dinero {
namespace consensus {

// ============================================================================
// Constructor / Destructor
// ============================================================================

BlockDownloadScheduler::BlockDownloadScheduler(HeaderChainSelector* header_chain,
                                               dinero::BlockStorage* block_storage)
    : header_chain_(header_chain)
    , block_storage_(block_storage)
    , backfill_last_progress_(std::chrono::steady_clock::now()) {  // #298 diag seed

    if (!header_chain_) {
        g_logger.error("BlockDownloadScheduler: header_chain is null");
        return;
    }

    if (!block_storage_) {
        g_logger.warning("[BlockDownloadScheduler] block_storage is null - blocks will not be persisted");
    }

    g_logger.info("[BlockDownloadScheduler] Initialized");
}

BlockDownloadScheduler::~BlockDownloadScheduler() {
    StopConvergenceDriver();
    g_logger.info("[BlockDownloadScheduler] Shutdown");
}

void BlockDownloadScheduler::StartConvergenceDriver() {
    bool expected = false;
    if (!driver_running_.compare_exchange_strong(expected, true)) return;
    driver_stop_.store(false);
    driver_thread_ = std::thread([this] {
        g_logger.info("[BlockDownloadScheduler] convergence driver started");
        while (!driver_stop_.load()) {
            Tick();
            const bool pending = HasPendingTipWork() || !IsFullySynchronized();
            std::unique_lock<std::mutex> lock(driver_mutex_);
            driver_cv_.wait_for(lock, pending ? std::chrono::milliseconds(150)
                                              : std::chrono::seconds(2));
        }
        driver_running_.store(false);
        g_logger.info("[BlockDownloadScheduler] convergence driver stopped");
    });
}

void BlockDownloadScheduler::StopConvergenceDriver() {
    driver_stop_.store(true);
    driver_cv_.notify_all();
    if (driver_thread_.joinable() &&
        driver_thread_.get_id() != std::this_thread::get_id()) {
        driver_thread_.join();
    }
    driver_running_.store(false);
}

void BlockDownloadScheduler::NotifyBestHeaderAccepted(
    const uint256& hash, uint32_t height, const std::string& announcing_peer) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        (void)hash;
        (void)height;
        // A newly-best header is the activation frontier. Keep the cursor on it
        // even if a bulk header window was queued previously.
        for (size_t i = 0; i < missing_blocks_.size(); ++i) {
            if (missing_blocks_[i].height == local_tip_height_ + 1) {
                next_missing_idx_ = i;
                if (!announcing_peer.empty()) {
                    constexpr size_t kMaxAnnouncingPeers = 131072;
                    if (announcing_peers_.size() >= kMaxAnnouncingPeers &&
                        announcing_peers_.count(missing_blocks_[i].block_hash) == 0) {
                        announcing_peers_.clear();
                    }
                    announcing_peers_[missing_blocks_[i].block_hash] = announcing_peer;
                }
                break;
            }
        }
    }
    driver_cv_.notify_all();
}

// ============================================================================
// Core Methods
// ============================================================================

void BlockDownloadScheduler::OnHeadersProcessed() {
    std::lock_guard<std::mutex> lock(mutex_);

    // Mark headers as processed (unblocks the IBD guard in OnInv).
    // No call-once guard: ScanForMissingBlocks must re-run whenever new
    // headers arrive (e.g., peer A sends empty headers at same tip, then
    // peer B sends 291 real headers — the second call MUST populate
    // missing_blocks_ for the new headers).
    headers_processed_.store(true);
    g_logger.info("[BlockDownloadScheduler] OnHeadersProcessed called");

    // Scan header chain for missing blocks
    if (header_chain_) {
        const auto generation = header_chain_->GetEligibilityGeneration();
        if (generation != observed_eligibility_generation_) {
            for (auto& fs : missing_blocks_) {
                if (fs.status == FetchStatus::INVALID) fs.status = FetchStatus::MISSING;
            }
            observed_eligibility_generation_ = generation;
        }
    }
    ScanForMissingBlocks();

    // Log status
    g_logger.info("[BlockDownloadScheduler] Missing blocks: " +
                 std::to_string(missing_blocks_.size()));
}

void BlockDownloadScheduler::OnBlockNotFound(const uint256& hash) {
    // Delegate without acquiring the lock here (the 2-arg form locks).
    OnBlockNotFound(hash, std::string());
}

void BlockDownloadScheduler::OnBlockNotFound(const uint256& hash,
                                             const std::string& peer_key) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Clear from in-flight so Tick() doesn't count this toward the window
    // and so the stale-request timeout doesn't reset it to MISSING.
    in_flight_blocks_.erase(hash);

    g_logger.info("[BlockDownloadScheduler] NOTFOUND for " +
                 hash.GetHex().substr(0, 16) + "..." +
                 (peer_key.empty() ? std::string() : (" from " + peer_key)));

    // issue #241 / bug #4: record that this peer lacks the body for this block's
    // height — but ONLY within the queue the request came from. One NOTFOUND
    // marks the peer body-incapable at that height and below for THAT queue, so
    // subsequent getdata for those heights skip it instead of re-poisoning the
    // in-flight request (the catch-up wedge #241 guards against).
    //
    // Bug #4: the demotion must NOT span both queues. A tip-sync NOTFOUND means
    // the peer lacks a post-snapshot body; it says nothing about the pre-snapshot
    // (pre-base) bodies backfill needs. Sharing one map let a tip NOTFOUND at a
    // height >= the snapshot base demote a full archival peer out of the entire
    // backfill range — the exact starvation bug #4 describes. So route the
    // demotion by which queue owns the hash: missing_blocks_ → tip map,
    // backfill_blocks_ → backfill map.
    if (!peer_key.empty()) {
        uint32_t notfound_height = 0;
        bool height_known = false;
        bool from_backfill = false;
        for (const auto& fs : missing_blocks_) {
            if (fs.block_hash == hash) {
                notfound_height = fs.height;
                height_known = true;
                break;
            }
        }
        if (!height_known) {
            for (const auto& fs : backfill_blocks_) {
                if (fs.block_hash == hash) {
                    notfound_height = fs.height;
                    height_known = true;
                    from_backfill = true;
                    break;
                }
            }
        }
        if (height_known) {
            auto& demotions = from_backfill ? backfill_peer_lacks_body_at_or_below_
                                            : tip_peer_lacks_body_at_or_below_;
            uint32_t& gap = demotions[peer_key];
            if (notfound_height > gap) gap = notfound_height;
        }
    }

    // Backfill NOTFOUND: flip the entry back to MISSING so the next service
    // pass retries it via another (non-demoted) peer, and release the
    // in-flight accounting. Mirrors the tip path's NOTFOUND handling: the
    // shared in_flight_blocks_ entry was already erased above; tip entries
    // are re-queued by the rescan below / the stale sweep, while backfill
    // entries are owned here.
    for (auto& fs : backfill_blocks_) {
        if (fs.block_hash == hash) {
            if (fs.status == FetchStatus::REQUESTED) {
                fs.status = FetchStatus::MISSING;
                if (backfill_progress_.in_flight > 0) {
                    backfill_progress_.in_flight--;
                }
            }
            break;
        }
    }

    // Rate-limited rescan: rebuild missing_blocks_ from the current header
    // chain.  Stale-branch hashes won't appear in the rebuilt list, so they
    // are permanently dropped.  If the hash IS still on the header chain
    // (peer was just behind), it reappears as MISSING and gets re-requested.
    auto now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        now - last_notfound_rescan_).count();
    if (elapsed >= notfound_rescan_cooldown_seconds_ && get_tip_height_callback_) {
        uint32_t actual_tip = get_tip_height_callback_();
        g_logger.info("[BlockDownloadScheduler] NOTFOUND rescan from tip " +
                     std::to_string(actual_tip));
        RescanFromActualTip(actual_tip);
        last_notfound_rescan_ = now;
    }
}

// issue #241/#214: per-thread handoff slot for the skip-set of the getdata
// currently being dispatched (read by the daemon send callback on the same
// thread). thread_local because sends are dispatched outside mutex_.
thread_local std::unordered_set<std::string>
    BlockDownloadScheduler::current_request_skip_peers_;
thread_local std::string BlockDownloadScheduler::current_request_preferred_peer_;

// Companion handoff slot: whether the getdata being dispatched right now is a
// backfill request (lets the send callback pick MSG_BLOCK vs MSG_UTREEXO_BLOCK).
thread_local bool BlockDownloadScheduler::current_request_is_backfill_ = false;

// issue #241: stage a getdata with its skip-set snapshot — every peer known
// to lack bodies at or above this height. Caller MUST hold mutex_. The send
// itself happens in DispatchDeferredSends(), after the lock is released
// (issue #241/#214: a blocking peer-socket send under mutex_ wedged every
// scheduler entry point — peer handler threads, the tick loop — freezing
// block ingest while the process looked healthy).
void BlockDownloadScheduler::StageGetdataLocked(const uint256& block_hash,
                                                uint32_t block_height,
                                                bool for_backfill) {
    DeferredGetdata deferred;
    deferred.block_hash = block_hash;
    deferred.height = block_height;
    deferred.for_backfill = for_backfill;
    auto announcing = announcing_peers_.find(block_hash);
    if (!for_backfill && announcing != announcing_peers_.end()) {
        deferred.preferred_peer = announcing->second;
    }
    if (block_height > 0) {
        // bug #4: consult ONLY the skip-set for this request's queue. A backfill
        // request ignores tip-queue demotions (and vice versa), so a peer that
        // NOTFOUND'd a tip body is still eligible to serve pre-base backfill.
        const auto& demotions = for_backfill ? backfill_peer_lacks_body_at_or_below_
                                              : tip_peer_lacks_body_at_or_below_;
        for (const auto& kv : demotions) {
            if (kv.second >= block_height) {
                deferred.skip_peers.insert(kv.first);
            }
        }
    }
    if (!for_backfill) {
        const auto now = std::chrono::steady_clock::now();
        for (const auto& [peer, slow] : slow_peers_) {
            if (slow.missed >= kSlowPeerTimeouts &&
                now - slow.demoted_at < slow_peer_cooldown_) {
                deferred.skip_peers.insert(peer);
            }
        }
    }
    deferred_sends_.push_back(std::move(deferred));
}

// issue #241/#214: drain staged getdata sends and invoke the network callback
// WITHOUT holding mutex_, so a peer socket that stops draining (full send
// buffer, half-dead connection) can only block this one dispatching thread —
// never the scheduler itself. Caller MUST NOT hold mutex_.
void BlockDownloadScheduler::DispatchDeferredSends() {
    std::vector<DeferredGetdata> sends;
    SendGetDataCallback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sends.swap(deferred_sends_);
        callback = send_getdata_callback_;
    }
    if (!callback) {
        return;
    }
    for (auto& deferred : sends) {
        // Same-thread handoff to the callback (see CurrentRequestSkipPeers).
        current_request_skip_peers_ = std::move(deferred.skip_peers);
        current_request_preferred_peer_ = std::move(deferred.preferred_peer);
        current_request_is_backfill_ = deferred.for_backfill;
        callback(deferred.block_hash, deferred.height);
    }
    current_request_skip_peers_.clear();
    current_request_preferred_peer_.clear();
    current_request_is_backfill_ = false;
}

void BlockDownloadScheduler::NotifyGetDataDispatched(const uint256& block_hash,
                                                     size_t recipient_count,
                                                     const std::string& chosen_peer) {
    if (recipient_count > 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& fs : missing_blocks_) {
            if (fs.block_hash == block_hash) {
                fs.chosen_peer = chosen_peer;
                break;
            }
        }
        return;
    }
    // Zero-recipient send: the staged getdata was dispatched but the daemon's
    // per-block peer selection filtered out EVERY peer (CSN bridge filter +
    // body-incapable skip-set leaving no eligible recipient). RequestNextBlock()
    // already marked this block REQUESTED and inserted it into in_flight_blocks_,
    // so it counts against max_in_flight_ — yet no peer will respond. The stale
    // sweep only reclaims it after a full timeout, then it is re-sent to zero
    // peers again; max_in_flight_ such phantoms pin the entire window with the
    // tip frozen (observed live: scheduler in_flight=16, per-peer inflight=0,
    // height stuck). Revert to MISSING now so the slot frees and the next Tick()
    // retries it (against a hopefully-eligible peer).
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& fs : missing_blocks_) {
        if (fs.block_hash == block_hash && fs.status == FetchStatus::REQUESTED) {
            fs.status = FetchStatus::MISSING;
            in_flight_blocks_.erase(block_hash);
            g_logger.warning("[BlockDownloadScheduler] getdata reached 0 peers; "
                             "released phantom in-flight (height " +
                             std::to_string(fs.height) + "): " +
                             block_hash.GetHex().substr(0, 16) + "...");
            return;
        }
    }
    for (auto& fs : backfill_blocks_) {
        if (fs.block_hash == block_hash && fs.status == FetchStatus::REQUESTED) {
            fs.status = FetchStatus::MISSING;
            in_flight_blocks_.erase(block_hash);
            if (backfill_progress_.in_flight > 0) {
                backfill_progress_.in_flight--;
            }
            return;
        }
    }
}

// #375: shared consume path for an EXPECTED AssumeUTXO backfill body.
// Caller must hold mutex_ via `lock` and have verified membership in
// backfill_expected_. Store-only: never enters tip-connect bookkeeping.
// Unlocks `lock` before invoking foreign callbacks (persist/wake), so the
// caller must not touch locked state afterwards.
bool BlockDownloadScheduler::ConsumeExpectedBackfillLocked(
    const Block& block, const uint256& block_hash,
    std::unique_lock<std::mutex>& lock) {

        FilePosition stored_pos;
        if (!StoreVerifiedBlockLocked(block, stored_pos, /*track_received=*/false)) {
            return false;
        }
        for (auto& fs : backfill_blocks_) {
            if (fs.block_hash == block_hash) {
                if (fs.status == FetchStatus::REQUESTED &&
                    backfill_progress_.in_flight > 0) {
                    backfill_progress_.in_flight--;
                }
                fs.status = FetchStatus::RECEIVED;
                fs.stored_pos = stored_pos;
                break;
            }
        }
        backfill_progress_.completed++;
        backfill_last_progress_ = std::chrono::steady_clock::now();  // #298 diag
        in_flight_blocks_.erase(block_hash);
        backfill_expected_.erase(block_hash);
        if (backfill_validation_frontier_idx_ &&
            *backfill_validation_frontier_idx_ < backfill_blocks_.size() &&
            backfill_blocks_[*backfill_validation_frontier_idx_].block_hash == block_hash) {
            backfill_validation_frontier_idx_.reset();
        }
        g_logger.info("[BlockDownloadScheduler] Backfill body stored: " +
                      block_hash.GetHex().substr(0, 16) + "... (" +
                      std::to_string(backfill_progress_.completed) + "/" +
                      std::to_string(backfill_progress_.total) + ")");

        // #298: backfill window just reached completed==total → log a one-line
        // snapshot of the idle transition (helps post-mortem a stalled backfill).
        if (backfill_progress_.total > 0 &&
            backfill_progress_.completed == backfill_progress_.total) {
            LogBackfillDiagLocked();
        }

        // #353 bug-2 companion: persist the backfilled body's position to
        // ChainDB (mirror the tip path's #309 persist below). Safety note: this
        // makes a pre-base body readable but does NOT enqueue it as a reorg
        // candidate (this path never calls AddCandidate); pre-base blocks are
        // additionally excluded from activation by the below-base floor guard in
        // ActivateBestChain, which relies on active_tip_ being pinned at the
        // snapshot base — keep that invariant if the alignment logic changes.
        // The background
        // validation worker reads pre-base bodies via RequireFlatfiles, which
        // needs getHeaderMetadata(hash).data_size > 0 — i.e. the persisted
        // body position. A body that arrives ONLY via backfill and is never
        // tip-connected (e.g. while the AssumeUTXO promotion hold keeps the
        // canonical tip at the snapshot base) is stored in the flatfile but
        // otherwise unreadable, so genesis->base replay livelocks. Persisting
        // here makes backfilled bodies readable regardless of whether anything
        // connects the pre-base range. Invoked OUTSIDE mutex_, like the wake
        // and tip paths.
        //
        // #298 wake-on-store: notify the background validation worker that a
        // pre-base body landed so it can re-attempt its read without polling.
        // Copy the std::functions and invoke them AFTER releasing mutex_ — the
        // callbacks touch their own mutex/condvar / write ChainDB, and we must
        // never hold the scheduler lock across a foreign callback (re-entrancy /
        // lock-order deadlock guard, same discipline as the #241 send path).
        std::function<void()> wake = on_backfill_body_stored_;
        auto persist = persist_body_position_callback_;
        lock.unlock();
        if (persist) {
            persist(block_hash, stored_pos);
        }
        if (wake) {
            wake();
        }
        return true;
    }

bool BlockDownloadScheduler::OnBackfillBodyReceived(const Block& block) {
    std::unique_lock<std::mutex> lock(mutex_);
    const uint256 block_hash = block.GetHash();
    // #375: consume-if-expected only. NOT expected → return false with ZERO
    // side effects (caller treats it as a stale duplicate and drops it).
    if (backfill_expected_.count(block_hash) == 0) {
        return false;
    }
    return ConsumeExpectedBackfillLocked(block, block_hash, lock);
}

// Called with mutex_ held only after a requested tip body has passed receipt
// checks and its storage write succeeded. This credits request progress for the
// chosen recipient; it is not peer authentication or canonical acceptance.
// Both legacy and Orchard callers exclude repeated RECEIVED messages.
void BlockDownloadScheduler::CreditTipBodyReceiptLocked(const std::string& peer) {
    auto slow = slow_peers_.find(peer);
    if (slow == slow_peers_.end()) return;
    if (slow->second.missed > 0) --slow->second.missed;
    if (slow->second.missed == 0) slow_peers_.erase(slow);
}

bool BlockDownloadScheduler::OnBlockReceived(const Block& block, FilePosition* stored_pos_out) {
    std::unique_lock<std::mutex> lock(mutex_);
    const uint256 block_hash = block.GetHash();
    g_logger.info("[BlockDownloadScheduler] OnBlockReceived: " + block_hash.GetHex());

    // AssumeUTXO backfill routing (Task 2): a pre-base body is verified and
    // stored EXACTLY like a tip block (same helper), but is store-only — it
    // never enters tip-connect bookkeeping (received_blocks_, expected_blocks_,
    // TryConnectStoredBlocksLocked inputs). The background validation worker reads
    // it back from flat-file storage via the canonical header chain.
    if (backfill_expected_.count(block_hash) > 0) {
        return ConsumeExpectedBackfillLocked(block, block_hash, lock);
    }

    // Tip path: validate + store, then enter connect bookkeeping.
    FilePosition stored_pos;
    if (!StoreVerifiedBlockLocked(block, stored_pos, /*track_received=*/true)) {
        return false;
    }
    if (stored_pos_out) {
        *stored_pos_out = stored_pos;
    }

    // Mark block as received and record its storage position
    for (auto& fetch_state : missing_blocks_) {
        if (fetch_state.block_hash == block_hash) {
            // Duplicates must not keep postponing recovery of a stalled proof.
            if (fetch_state.status != FetchStatus::RECEIVED) {
                fetch_state.received_time = std::chrono::steady_clock::now();
                CreditTipBodyReceiptLocked(fetch_state.chosen_peer);
            }
            fetch_state.status = FetchStatus::RECEIVED;
            fetch_state.stored_pos = stored_pos;
            g_logger.info("[BlockDownloadScheduler] Block marked RECEIVED: " +
                         block_hash.GetHex());
            break;
        }
    }

    // Remove from in-flight and expected sets
    in_flight_blocks_.erase(block_hash);
    expected_blocks_.erase(block_hash);
    announcing_peers_.erase(block_hash);

    // #309: persist the stored body's position metadata so a not-yet-connected
    // block (a competing side-branch above the active tip) is recognized by
    // HasArchivalBlockBody / the import loop and its branch tip can become a
    // reorg candidate. Invoked OUTSIDE the scheduler mutex (the callback writes
    // ChainDB / may take application locks), mirroring the wake-on-store path.
    auto persist = persist_body_position_callback_;
    lock.unlock();
    if (persist) {
        persist(block_hash, stored_pos);
    }

    return true;
}

bool BlockDownloadScheduler::OnOrchardBlockReceived(std::span<const uint8_t> bytes) {
#ifdef DINERO_HAS_ORCHARD_DOWNLOAD_READER
    if (bytes.size() < 128 || bytes.size() > OrchardBlockCandidate::MaxWireSize()) return false;
    try {
        const auto wire_header=BlockHeader::Deserialize(std::vector<uint8_t>(bytes.begin(),bytes.begin()+128));
        if (!wire_header) return false;
        const auto hash=wire_header->GetHash();
        std::unique_lock<std::mutex> lock(mutex_);
        HeaderIndexEntry header;
        if ((stateless_mode_ && !compact_orchard_connect_callback_) || !block_storage_ || !header_chain_ ||
            backfill_expected_.count(hash) || !OrchardProfileConfigurationValid(Params()) ||
            !header_chain_->GetHeaderCopy(hash, header) ||
            !OrchardActiveForHeight(Params(), header.height) || header.hash != hash)
            return false;
        auto fetch = std::find_if(missing_blocks_.begin(), missing_blocks_.end(),
            [&](const BlockFetchState& v) { return v.block_hash == hash && v.height == header.height; });
        if (fetch == missing_blocks_.end() || fetch->status == FetchStatus::INVALID ||
            fetch->status == FetchStatus::CONNECTED || fetch->status == FetchStatus::CONNECTING)
            return false;
        const auto body=OrchardBlockCandidate::DecodeExact(bytes);
        std::string error;
        const bool witness = Params().enforce_witness_commitment &&
            header.height >= Params().witness_commitment_enforcement_height;
        if (body.Header().GetHash()!=hash || !body.Header().IsReservedValid() || !body.CheckSizeLimits(error) ||
            !body.CheckCoinbaseHeight(header.height,error) || !body.CheckIdentityCommitments(witness,error))
            return false;
        const std::string raw(reinterpret_cast<const char*>(bytes.data()),bytes.size());
        const auto stored = block_storage_->writeBlockBytes(hash,raw);
        if (!stored.ok()) return false;
        ++dinero::daemon::g_durable_body_writes;
        if (fetch->status != FetchStatus::RECEIVED) {
            fetch->received_time = std::chrono::steady_clock::now();
            CreditTipBodyReceiptLocked(fetch->chosen_peer);
        }
        fetch->status = FetchStatus::RECEIVED;
        fetch->stored_pos = *stored;
        received_blocks_.insert(hash);
        in_flight_blocks_.erase(hash);
        expected_blocks_.erase(hash);
        announcing_peers_.erase(hash);
        auto persist = persist_body_position_callback_;
        lock.unlock();
        if (persist) persist(hash,*stored);
        return true;
    } catch (...) {
        return false;
    }
#else
    (void)bytes;
    return false;
#endif
}

void BlockDownloadScheduler::Tick() {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        TickLocked(lock);
    }
    // issue #241/#214: getdata sends staged by TickLocked() go out here, after
    // mutex_ release. A peer socket that stops draining (blocking send) can
    // then only park THIS caller thread — other peer handler threads, the
    // tick loop, and status probes still enter the scheduler freely.
    DispatchDeferredSends();
}

void BlockDownloadScheduler::MaybeRunStallWatchdogLocked(
    std::chrono::steady_clock::time_point now) {
    // Initialize progress tracking on first run (don't fire before any work has
    // had a chance to make progress).
    if (watchdog_last_progress_time_.time_since_epoch().count() == 0) {
        watchdog_last_progress_time_ = now;
        watchdog_last_progress_height_ = local_tip_height_;
        return;
    }
    // Tip advanced since last check? Healthy — reset the stall timer.
    if (local_tip_height_ > watchdog_last_progress_height_) {
        watchdog_last_progress_height_ = local_tip_height_;
        watchdog_last_progress_time_ = now;
        return;
    }
    // A DELIBERATELY held tip is not a stall.
    //
    // In deferred AssumeUTXO mode the drain stops at the snapshot base on
    // purpose: the active chain cannot advance past it until background replay
    // completes, which takes hours. The watchdog is designed to fire on a tip
    // frozen with work queued -- exactly that shape -- so it fired every
    // stall_watchdog_seconds_ for the whole replay and "recovered" a condition
    // that was correct: clearing the body-incapable skip-set re-enabled peers
    // for the very backfill the ceiling protects, and resetting REQUESTED to
    // MISSING produced duplicate getdata rounds as steady state.
    //
    // Only the tip work ABOVE the ceiling is being deliberately withheld;
    // backfill below it must still be watched, or a genuine backfill stall
    // during replay would go undetected.
    if (deferred_drain_ceiling_active_) {
        watchdog_last_progress_time_ = now;
        watchdog_last_progress_height_ = local_tip_height_;
        return;
    }

    // Only a stall if there is still tip work queued (MISSING or REQUESTED).
    bool pending = false;
    for (const auto& fs : missing_blocks_) {
        if (fs.status == FetchStatus::MISSING || fs.status == FetchStatus::REQUESTED) {
            pending = true;
            break;
        }
    }
    if (!pending) {
        watchdog_last_progress_time_ = now;  // nothing queued → not stalled
        return;
    }
    const int64_t stall_elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        now - watchdog_last_progress_time_).count();
    const int64_t since_fire = std::chrono::duration_cast<std::chrono::seconds>(
        now - watchdog_last_fire_).count();
    if (stall_elapsed < static_cast<int64_t>(stall_watchdog_seconds_) ||
        since_fire < static_cast<int64_t>(stall_watchdog_seconds_)) {
        return;  // not stalled long enough, or fired too recently (rate-limit)
    }
    // STALL: tip frozen with blocks queued for stall_watchdog_seconds_, despite
    // the per-block retry/stale-sweep machinery. Force-recover regardless of the
    // specific cause (phantom in-flight, skip-set poisoning, peer-selection
    // wedge): drop the body-incapable skip-set so every peer is eligible again,
    // and reset all REQUESTED entries to MISSING so the next request round goes
    // out UNFILTERED. This is the "shouldn't depend on a human noticing" net.
    g_logger.warning("[BlockDownloadScheduler] stall watchdog: no tip progress for " +
                     std::to_string(stall_elapsed) + "s with blocks queued — clearing "
                     "skip-sets (" +
                     std::to_string(tip_peer_lacks_body_at_or_below_.size()) + " tip + " +
                     std::to_string(backfill_peer_lacks_body_at_or_below_.size()) +
                     " backfill demoted peers) and resetting in-flight for unfiltered retry");
    tip_peer_lacks_body_at_or_below_.clear();
    backfill_peer_lacks_body_at_or_below_.clear();
    for (auto& fs : missing_blocks_) {
        if (fs.status == FetchStatus::REQUESTED) {
            fs.status = FetchStatus::MISSING;
            in_flight_blocks_.erase(fs.block_hash);
        }
    }
    next_missing_idx_ = 0;
    watchdog_last_fire_ = now;
    watchdog_last_progress_time_ = now;  // give recovery a full window before re-firing
}

void BlockDownloadScheduler::TickLocked(std::unique_lock<std::mutex>& lock) {
    // FIX 2 (issue #186): central deferral. While a snapshot bootstrap is
    // pending, request no new blocks regardless of which call site invoked
    // Tick() — this keeps the UTXO set empty so the snapshot can load. The
    // predicate resolves to false once the snapshot loads or the bootstrap is
    // abandoned (→ full IBD resumes).
    if (defer_check_ && defer_check_()) {
        return;
    }

    // ChainDB failure decisions are published into the selector without
    // taking the scheduler mutex (the chainstate holds activation_mutex_).
    // Rebuild here after that lock is released, including after a real tip
    // rollback. A later Tick repeats the scan if eligibility changes during it.
    bool tip_regressed = rescan_after_tip_regression_.exchange(false);
    // Refresh from the canonical tip on every driver tick. A callback that
    // read the old tip just before an operator rollback may race an atomic
    // SetLocalTipHeight; the next tick must still overwrite that stale result.
    if (get_tip_height_callback_) {
        const uint32_t actual_tip = get_tip_height_callback_();
        const uint32_t cached_tip = local_tip_height_.exchange(actual_tip);
        tip_regressed = tip_regressed || actual_tip != cached_tip;
    }
    const uint64_t eligibility_generation = header_chain_ ?
        header_chain_->GetEligibilityGeneration() : 0;
    if (tip_regressed || eligibility_generation != observed_eligibility_generation_) {
        // Reconsider may make an old, locally INVALID queue entry eligible
        // again. Preserve received/connected bodies across rescans, but not a
        // scheduler rejection from the superseded invalidity generation.
        if (eligibility_generation != observed_eligibility_generation_) {
            for (auto& fs : missing_blocks_) {
                if (fs.status == FetchStatus::INVALID) fs.status = FetchStatus::MISSING;
            }
        }
        observed_eligibility_generation_ = eligibility_generation;
        headers_processed_.store(true);
        ScanForMissingBlocks();
    }

    // Defense-in-depth stall net: recover if the tip has been frozen with work
    // queued for too long, regardless of the underlying cause.
    if (stall_watchdog_seconds_ > 0) {
        MaybeRunStallWatchdogLocked(std::chrono::steady_clock::now());
    }

    // Restart bootstrap: HeaderChainSelector may already contain a persisted
    // best chain from HeaderStore before any fresh headers message arrives.
    // If we only ever set headers_processed_ from OnHeadersProcessed(), the
    // scheduler can remain permanently inert after restart with a preloaded
    // header backlog. Prime the queue from the existing selector view here.
    if (!headers_processed_.load() && header_chain_) {
        // #441: copy under the selector's lock.
        HeaderIndexEntry best_copy{};
        if (header_chain_->GetBestEligibleHeaderCopy(best_copy)) {
            headers_processed_.store(true);
            g_logger.info("[BlockDownloadScheduler] Bootstrap scan from persisted headers: best=" +
                          std::to_string(best_copy.height) + " local=" +
                          std::to_string(local_tip_height_));
            ScanForMissingBlocks();
            g_logger.info("[BlockDownloadScheduler] Missing blocks: " +
                          std::to_string(missing_blocks_.size()));
        }
    }

    auto request_stateless_frontier = [&](size_t gap_idx,
                                          std::chrono::steady_clock::time_point request_now) -> bool {
        if (gap_idx >= missing_blocks_.size()) {
            return false;
        }
        auto& gap_state = missing_blocks_[gap_idx];
        if (gap_state.status != FetchStatus::MISSING) {
            return false;
        }

        gap_state.status = FetchStatus::REQUESTED;
        gap_state.request_time = request_now;
        in_flight_blocks_.insert(gap_state.block_hash);
        next_missing_idx_ = (gap_idx + 1) % missing_blocks_.size();

        if (send_getdata_callback_) {
            StageGetdataLocked(gap_state.block_hash, gap_state.height);  // #241/#214
            g_logger.info("[BlockDownloadScheduler] Requested stateless frontier block: " +
                          gap_state.block_hash.GetHex() +
                          " (height " + std::to_string(gap_state.height) + ")");
        } else {
            g_logger.warning("[BlockDownloadScheduler] send_getdata_callback not set");
        }

        return true;
    };

    // Expire stale in-flight requests: if a block has been REQUESTED for longer
    // than the timeout, reset it to MISSING so it gets re-requested (potentially
    // to different peers that actually have the block).
    const auto now = std::chrono::steady_clock::now();

    // One bounded operational snapshot while a canonical gap exists. This is
    // deliberately rate-limited: the 150ms driver must not become a log storm.
    if (!missing_blocks_.empty() &&
        (last_convergence_diag_.time_since_epoch().count() == 0 ||
         now - last_convergence_diag_ >= std::chrono::seconds(10))) {
        const auto first = std::find_if(missing_blocks_.begin(), missing_blocks_.end(),
            [](const BlockFetchState& fs) {
                return fs.status != FetchStatus::CONNECTED;
            });
        HeaderIndexEntry best{};
        const bool have_best = header_chain_ && header_chain_->GetBestEligibleHeaderCopy(best);
        if (first != missing_blocks_.end()) {
            const auto age_ms = first->status == FetchStatus::REQUESTED
                ? std::chrono::duration_cast<std::chrono::milliseconds>(now - first->request_time).count()
                : 0;
            g_logger.warning("[BlockDownloadScheduler] convergence: active_height=" +
                std::to_string(local_tip_height_) + " best_header_height=" +
                std::to_string(have_best ? best.height : 0) + " best_header_hash=" +
                (have_best ? best.hash.GetHex().substr(0, 16) : std::string("unknown")) +
                " first_missing_height=" + std::to_string(first->height) +
                " first_missing_hash=" + first->block_hash.GetHex().substr(0, 16) +
                " state=" + std::to_string(static_cast<int>(first->status)) +
                " age_ms=" + std::to_string(age_ms) + " peer=" + first->chosen_peer +
                " retries=" + std::to_string(first->retry_count) +
                " last_progress_height=" + std::to_string(watchdog_last_progress_height_) +
                " continuity_candidate=true");
        }
        last_convergence_diag_ = now;
    }
    for (auto& fetch_state : missing_blocks_) {
        if (fetch_state.status == FetchStatus::REQUESTED) {
            // A relay or acceptance worker may have persisted this exact body
            // without routing the receipt through OnBlockReceived(). Adopt its
            // position before considering the network request stale. This is
            // the stored-and-connecting variant of #216: validation latency is
            // not evidence that the body is missing.
            if (AdoptStoredTipBodyLocked(fetch_state)) {
                continue;
            }
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - fetch_state.request_time);
            const bool activation_frontier = fetch_state.height == local_tip_height_ + 1;
            const auto retry_deadline = activation_frontier
                ? tip_retry_timeout_
                : std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::seconds(stale_request_timeout_seconds_));
            if (elapsed_ms >= retry_deadline) {
                // issue #216: before re-requesting, check we don't ALREADY have
                // the block. A block we requested can be received AND connected
                // via a parallel path (BlockRelayManager -> chainstate) without
                // OnBlockReceived() ever marking it RECEIVED here — e.g. the
                // block's bytes arrived after this stale timeout had already
                // flipped it out of in_flight_blocks_, so the OnNewBlock router
                // took the relay path and skipped our OnBlockReceived(); or its
                // redundant StoreBlock raced the relay path. Left unchecked, the
                // block sits REQUESTED below our own advancing tip and we
                // re-request it every timeout — the catch-up re-request
                // amplification (observed ~7x on a slow node).
                //
                // HASH-PRECISE check: a bare "height <= local_tip_height_" is NOT
                // safe — on a reorg, ScanForMissingBlocks queues new-fork blocks
                // below the old tip that we genuinely don't have. We only "have
                // it" if we recorded the receipt, OR the ACTIVE chain holds THIS
                // exact block hash at its height (a different hash on a fork →
                // re-request, which is correct).
                bool already_have =
                    received_blocks_.count(fetch_state.block_hash) > 0;
                if (!already_have && fetch_state.height <= local_tip_height_ &&
                    get_block_hash_at_height_callback_) {
                    uint256 chain_hash;
                    if (get_block_hash_at_height_callback_(fetch_state.height, chain_hash) &&
                        chain_hash == fetch_state.block_hash) {
                        already_have = true;
                    }
                }
                if (already_have) {
                    g_logger.info("[BlockDownloadScheduler] Stale REQUESTED block already present "
                                  "(height " + std::to_string(fetch_state.height) + " <= tip " +
                                  std::to_string(local_tip_height_) + ") — marking RECEIVED, not "
                                  "re-requesting: " + fetch_state.block_hash.GetHex().substr(0, 16) + "...");
                    fetch_state.status = FetchStatus::RECEIVED;
                    fetch_state.received_time = now;
                    in_flight_blocks_.erase(fetch_state.block_hash);
                    received_blocks_.insert(fetch_state.block_hash);
                    continue;
                }
                ++fetch_state.retry_count;
                g_logger.warning("[BlockDownloadScheduler] Request deadline expired: " +
                             fetch_state.block_hash.GetHex().substr(0, 16) +
                             "... (height " + std::to_string(fetch_state.height) +
                             ", waited_ms " + std::to_string(elapsed_ms.count()) +
                             ", peer=" + fetch_state.chosen_peer +
                             ", retry=" + std::to_string(fetch_state.retry_count) + ")");
                if (!fetch_state.chosen_peer.empty()) {
                    auto& slow = slow_peers_[fetch_state.chosen_peer];
                    if (++slow.missed >= kSlowPeerTimeouts) {
                        slow.demoted_at = now;
                    }
                }
                fetch_state.status = FetchStatus::MISSING;
                fetch_state.chosen_peer.clear();
                in_flight_blocks_.erase(fetch_state.block_hash);
            }
        }
    }

    // Same #216-lineage stale sweep for the backfill queue: a REQUESTED
    // backfill body that never arrived must return to MISSING so another peer
    // is tried, and must release its slot in the SHARED in-flight window —
    // otherwise stale backfill requests would silently shrink the tip-sync
    // window. Lives here (not in ServiceBackfillLocked) so slots are released
    // even on ticks where backfill yields to tip work. No #216 "already have"
    // guard: backfill bodies are store-only and never connect, so the
    // parallel-connect race that guard covers cannot occur.
    for (auto& fs : backfill_blocks_) {
        if (fs.status == FetchStatus::REQUESTED) {
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                now - fs.request_time).count();
            if (elapsed >= stale_request_timeout_seconds_) {
                g_logger.info("[BlockDownloadScheduler] Stale backfill request expired: " +
                              fs.block_hash.GetHex().substr(0, 16) +
                              "... (height " + std::to_string(fs.height) +
                              ", waited " + std::to_string(elapsed) + "s)");
                fs.status = FetchStatus::MISSING;
                in_flight_blocks_.erase(fs.block_hash);
                if (backfill_progress_.in_flight > 0) {
                    backfill_progress_.in_flight--;
                }
            }
        }
    }

    std::optional<size_t> stateless_gap_idx;
    bool stateless_reorg_barrier = false;
    // In stateless CSN mode, proof validation is strictly ordered outside the
    // scheduler. The flat-file drainer never runs there, so it cannot repair
    // drift back to the true frontier gap. Treat the active-chain tip as the
    // only source of truth and keep retrying that frontier block until the tip
    // advances.
    if (stateless_mode_ && get_tip_height_callback_ && !missing_blocks_.empty()) {
        const uint32_t actual_tip = get_tip_height_callback_();
        if (local_tip_height_ != actual_tip) {
            g_logger.info("[BlockDownloadScheduler] Stateless active-tip sync: local=" +
                          std::to_string(local_tip_height_) + " -> active=" +
                          std::to_string(actual_tip));
            local_tip_height_ = actual_tip;
            // ActivateBestChain can replace the branch without delivering a
            // fresh headers message. Rebuild from the newly published tip so
            // old-branch frontier hashes cannot remain queued after a reorg.
            ScanForMissingBlocks();
        }

        if (auto frontier = FindStatelessFrontierLocked(actual_tip)) {
            auto& gap_state = missing_blocks_[frontier->idx];
            stateless_gap_idx = frontier->idx;
            stateless_reorg_barrier = frontier->reorg_barrier;
            const uint32_t want = gap_state.height;
            const bool gap_in_flight = in_flight_blocks_.count(gap_state.block_hash) > 0;
            if (gap_state.status == FetchStatus::INVALID) {
                // #579: an INVALID frontier is only terminal if the best header
                // chain still expects THIS block here. When a reorg invalidates the
                // block that was at the frontier height, the best header chain now
                // holds a DIFFERENT block there, but the stale old-branch entry
                // (marked INVALID after MAX_RETRIES proof failures) survives in the
                // TIP queue and — because FindStatelessFrontierLocked returns it as
                // the frontier — its halt below stops ALL tip requests, including
                // the new-branch block that is legitimately queued/needed. The
                // scheduler wedges: ABC sees the better header chain but defers body
                // fetches to this scheduler, which never issues them. Re-seat the
                // entry to the new-branch hash so requests resume from the fork
                // point; the old INVALID mark stays correct for its (now dead) hash.
                uint256 header_hash;
                const bool superseded_by_reorg =
                    GetExpectedHashAtHeight(want, header_hash) &&
                    header_hash != gap_state.block_hash;
                if (superseded_by_reorg) {
                    if (last_reseated_invalid_frontier_ != gap_state.block_hash) {
                        g_logger.warning(
                            "[BlockDownloadScheduler] Stateless frontier INVALID at height " +
                            std::to_string(want) + " hash=" +
                            gap_state.block_hash.GetHex().substr(0, 16) +
                            "... was superseded by a reorg (best header now " +
                            header_hash.GetHex().substr(0, 16) +
                            "...) — re-seating the frontier to the new branch and "
                            "resuming TIP block requests");
                        last_reseated_invalid_frontier_ = gap_state.block_hash;
                    }
                    in_flight_blocks_.erase(gap_state.block_hash);
                    received_blocks_.erase(gap_state.block_hash);
                    expected_blocks_.erase(gap_state.block_hash);
                    gap_state.block_hash = header_hash;
                    gap_state.status = FetchStatus::MISSING;
                    gap_state.side_accepted = false;
                    gap_state.stateless_proof_staged = false;
                    gap_state.stored_pos = FilePosition();
                    expected_blocks_.insert(header_hash);
                    // Point the request cursor at the re-seated frontier so
                    // RequestNextBlock issues its getdata on THIS tick (Tick() is
                    // arrival-driven; deferring to a later tick could re-wedge).
                    next_missing_idx_ = frontier->idx;
                    // Fall through to the request loop (do NOT halt).
                } else {
                    if (last_halted_invalid_frontier_ != gap_state.block_hash) {
                        g_logger.error(
                            "[BlockDownloadScheduler] Stateless frontier is INVALID at height " +
                            std::to_string(want) + " hash=" +
                            gap_state.block_hash.GetHex().substr(0, 16) +
                            "... — halting further TIP block requests"
                            " (backfill continues)");
                        last_halted_invalid_frontier_ = gap_state.block_hash;
                    }
                    // #378: halt TIP requests only. The pre-base backfill queue is
                    // independent of the forward frontier; returning out of the
                    // whole tick here wedged a healthy backfill at 34,630/52,287
                    // on the DineroTX e2e run when the forward frontier failed.
                    ServiceBackfillLocked();
                    return;
                }
            }
            bool retry_gap = false;
            std::string retry_reason;
            if (gap_state.status == FetchStatus::REQUESTED && !gap_in_flight) {
                retry_gap = true;
                retry_reason = "request lost";
            } else if (gap_state.status == FetchStatus::RECEIVED &&
                       (!stateless_reorg_barrier || !gap_state.stateless_proof_staged) &&
                       now - gap_state.received_time >= tip_retry_timeout_) {
                // Receipt precedes ordered proof validation. Give the worker
                // the existing frontier retry interval before treating lack of
                // tip progress as a lost proof. Retrying on every incoming
                // message creates a getdata/response feedback loop that can
                // trigger the bridge's rate limit and disconnect our peer.
                // Explicit ReRequestBlock() still retries rejected proofs
                // immediately; a stalled receipt still expires here.
                retry_gap = true;
                retry_reason = "received proof deadline expired without completed ordered validation";
            } else if (gap_state.status == FetchStatus::CONNECTED) {
                bool active_chain_matches = false;
                if (get_block_hash_at_height_callback_ && want > 0) {
                    uint256 chain_hash;
                    if (get_block_hash_at_height_callback_(want, chain_hash) &&
                        chain_hash == gap_state.block_hash) {
                        active_chain_matches = true;
                    }
                }
                if (!active_chain_matches) {
                    retry_gap = true;
                    retry_reason = "connected state ahead of active chain";
                }
            }

            if (retry_gap) {
                g_logger.warning("[BlockDownloadScheduler] Stateless frontier retry at height " +
                                 std::to_string(want) + " (" + retry_reason + ")");
                gap_state.status = FetchStatus::MISSING;
                gap_state.stored_pos = FilePosition();
                in_flight_blocks_.erase(gap_state.block_hash);
                received_blocks_.erase(gap_state.block_hash);
            }

            if (next_missing_idx_ != frontier->idx) {
                g_logger.info("[BlockDownloadScheduler] Stateless gap: resetting cursor from " +
                              std::to_string(next_missing_idx_) + " to " +
                              std::to_string(frontier->idx) + " (height " +
                              std::to_string(want) + ")");
                next_missing_idx_ = frontier->idx;
            }
        }
    }

    // Request blocks until window is full or no more MISSING blocks.
    // External backpressure (e.g., CSN pending reorder buffer) is included so
    // all Tick() call sites respect the same effective outstanding window.
    while (true) {
        size_t external_backpressure = 0;
        if (external_backpressure_callback_) {
            external_backpressure = external_backpressure_callback_();
        }

        const size_t max_window = static_cast<size_t>(max_in_flight_);
        if (stateless_mode_ && stateless_gap_idx.has_value() && max_window > 0 &&
            external_backpressure >= max_window) {
            request_stateless_frontier(*stateless_gap_idx, now);
            break;
        }

        // Liveness guard: keep one scheduler request slot available even when
        // external backpressure is saturated, so gap blocks can still be fetched.
        const size_t clamped_backpressure =
            (max_window > 0) ? std::min(external_backpressure, max_window - 1) : 0;

        if (stateless_mode_ && stateless_gap_idx.has_value() && max_window > 0) {
            auto& gap_state = missing_blocks_[*stateless_gap_idx];
            if (gap_state.status == FetchStatus::MISSING &&
                in_flight_blocks_.size() + clamped_backpressure >= max_window) {
                auto reclaim_it = std::find_if(
                    missing_blocks_.rbegin(),
                    missing_blocks_.rend(),
                    [&](const BlockFetchState& fs) {
                        return fs.height > gap_state.height &&
                               fs.status == FetchStatus::REQUESTED &&
                               in_flight_blocks_.count(fs.block_hash) > 0;
                    });
                if (reclaim_it != missing_blocks_.rend()) {
                    g_logger.warning("[BlockDownloadScheduler] Reclaiming stateless in-flight slot at height " +
                                     std::to_string(reclaim_it->height) +
                                     " to prioritize frontier height " +
                                     std::to_string(gap_state.height));
                    in_flight_blocks_.erase(reclaim_it->block_hash);
                    reclaim_it->status = FetchStatus::MISSING;
                }

                if (in_flight_blocks_.size() + clamped_backpressure < max_window) {
                    request_stateless_frontier(*stateless_gap_idx, now);
                    break;
                }
            }

            // ASSEMBLY BARRIER (CSN reorg, docs/design/csn-stateless-reorg-
            // convergence.md): on a competing branch the whole branch must be
            // downloaded before it can win — a single fork-point block below
            // the active tip cannot advance the tip on its own. So request the
            // frontier AND keep downloading its descendants (fall through to
            // the normal window-filling loop) instead of stopping here. A
            // RECEIVED competing block with acknowledged durable proof staging
            // stays RECEIVED awaiting ActivateBestChain's canonical reorg.
            // An unacknowledged receipt still expires above: queue/cursor changes
            // may discard its pending proof before the ordered worker sees it.
            // ActivateBestChain owns the forest rewind + replay; the scheduler
            // only assembles.
            if (stateless_reorg_barrier &&
                gap_state.status == FetchStatus::MISSING &&
                in_flight_blocks_.size() + clamped_backpressure < max_window) {
                request_stateless_frontier(*stateless_gap_idx, now);
            }
        }

        if (in_flight_blocks_.size() + clamped_backpressure >= max_window) {
            g_logger.debug("[Tick] Window full: inflight=" +
                           std::to_string(in_flight_blocks_.size()) +
                           " backpressure=" + std::to_string(external_backpressure) +
                           " clamped_backpressure=" + std::to_string(clamped_backpressure) +
                           " max=" + std::to_string(max_in_flight_));
            break;
        }
        if (!RequestNextBlock()) {
            // Count MISSING blocks to diagnose stall
            size_t missing_count = 0;
            for (const auto& fs : missing_blocks_) {
                if (fs.status == FetchStatus::MISSING) missing_count++;
            }
            g_logger.debug("[Tick] RequestNextBlock=false: missing_blocks=" +
                           std::to_string(missing_blocks_.size()) +
                           " MISSING_status=" + std::to_string(missing_count) +
                           " cursor=" + std::to_string(next_missing_idx_));
            break;
        }
    }

    // Try to connect stored blocks to chainstate in height order.
    // This is the primary block connection mechanism during IBD —
    // blocks are stored out-of-order by the scheduler, then connected
    // sequentially here as contiguous runs become available.
    TryConnectStoredBlocksLocked(lock);

    // Backfill runs on a reserved window share (half when tip sync is busy,
    // full when idle — see ServiceBackfillLocked). Its sends are staged into
    // deferred_sends_ and ride the same post-lock dispatch in Tick() as tip
    // getdata (#241/#214).
    ServiceBackfillLocked();
}

// AssumeUTXO backfill servicing (Task 2). Caller MUST hold mutex_. See the
// header declaration for the priority/cap/staging contract.
void BlockDownloadScheduler::ServiceBackfillLocked() {
    if (!backfill_progress_.enabled || backfill_blocks_.empty()) {
        return;
    }
    // Honor the central deferral (issue #186) even if a future call site
    // reaches here without TickLocked()'s early return.
    if (defer_check_ && defer_check_()) {
        return;
    }

    // AssumeUTXO bootstrap priority (#360 follow-up): while history validation is
    // the gating operation, the pre-base bodies ARE the critical path — post-base
    // tip blocks cannot be connected until promotion, so letting them consume the
    // whole window starves the bodies validation needs (backfill sits at 0 while
    // the tip drains thousands of unconnectable post-base blocks). Rather than
    // yield the entire pipeline to tip sync on ANY outstanding tip block, reserve
    // a share of the window for backfill. When tip sync is idle, backfill may use
    // the full window.
    bool tip_busy = false;
    for (const auto& fs : missing_blocks_) {
        if (fs.status == FetchStatus::MISSING ||
            fs.status == FetchStatus::REQUESTED) {
            tip_busy = true;
            break;
        }
    }

    const size_t max_window = static_cast<size_t>(max_in_flight_);
    // Slots backfill may hold in flight: half the window when tip sync is busy
    // (reserved critical-path share), the whole window when idle. Gating on
    // backfill's OWN in-flight against this quota means tip filling the shared
    // window can no longer starve it; total stays bounded by max_window +
    // backfill_quota (a small, transient oversubscription during validation).
    const size_t backfill_quota = tip_busy
        ? std::max<size_t>(1, max_window / 2)
        : max_window;
    const auto now = std::chrono::steady_clock::now();
    const size_t n = backfill_blocks_.size();
    // The initial cursor starts at the lowest height, so a fresh window is
    // ascending (#300). After a timeout it advances, allowing later bodies and
    // late replies to make progress instead of immediately re-clogging every
    // slot with the same slow-peer batch. The dedicated validation-frontier
    // lane below independently keeps the earliest contiguous replay gap first.
    const size_t start = next_backfill_idx_;
    size_t staged = 0;
    auto stage_one = [&](BlockFetchState& fs) {
        fs.status = FetchStatus::REQUESTED;
        fs.request_time = now;  // re-armed by the stale sweep in TickLocked()
        in_flight_blocks_.insert(fs.block_hash);
        backfill_progress_.in_flight++;

        if (send_getdata_callback_) {
            // #241 reuse: StageGetdataLocked snapshots the skip-set (every
            // peer known to lack bodies at/above this height) and defers the
            // send; Tick() dispatches after mutex_ release. bug #4: for_backfill
            // → consult the BACKFILL skip-set only, so a peer demoted by a tip
            // NOTFOUND is still asked for pre-base bodies it holds.
            StageGetdataLocked(fs.block_hash, fs.height, /*for_backfill=*/true);
            staged++;
        } else {
            g_logger.warning("[BlockDownloadScheduler] send_getdata_callback not set (backfill)");
        }
    };

    // The background validator's earliest gap owns one lane inside the existing
    // quota. A stale timeout turns it MISSING above, so it is retried here on the
    // same Tick instead of waiting for a ~50k-entry cursor wrap. We deliberately
    // do not advance the bulk cursor; the remaining quota continues round-robin.
    if (backfill_validation_frontier_idx_ &&
        *backfill_validation_frontier_idx_ < backfill_blocks_.size() &&
        backfill_progress_.in_flight < backfill_quota &&
        in_flight_blocks_.size() < max_window + backfill_quota) {
        auto& frontier = backfill_blocks_[*backfill_validation_frontier_idx_];
        if (frontier.status == FetchStatus::MISSING) {
            stage_one(frontier);
        }
    }

    for (size_t i = 0;
         i < n
         && backfill_progress_.in_flight < backfill_quota
         && in_flight_blocks_.size() < max_window + backfill_quota;
         ++i) {
        const size_t idx = (start + i) % n;
        auto& fs = backfill_blocks_[idx];
        if (fs.status != FetchStatus::MISSING) {
            continue;
        }

        stage_one(fs);
        next_backfill_idx_ = (idx + 1) % n;
    }

    if (staged > 0) {
        g_logger.info("[BlockDownloadScheduler] Backfill: staged " +
                      std::to_string(staged) + " getdata (in_flight=" +
                      std::to_string(backfill_progress_.in_flight) +
                      ", completed=" + std::to_string(backfill_progress_.completed) +
                      "/" + std::to_string(backfill_progress_.total) + ")");
    }
}

// ============================================================================
// Status Queries
// ============================================================================

bool BlockDownloadScheduler::IsFullySynchronized() const {
    std::lock_guard<std::mutex> lock(mutex_);

    // Before OnHeadersProcessed() is called, we haven't even scanned — not synced.
    if (!headers_processed_) {
        return false;
    }

    // A stored body is not an active block. In particular, a complete
    // replacement branch can remain RECEIVED while chain activation is
    // deferred. Keep the node in sync mode until every queued tip block has
    // actually connected, then check the active height against the headers.
    if (!missing_blocks_.empty()) {
        for (const auto& fetch_state : missing_blocks_) {
            if (fetch_state.status != FetchStatus::CONNECTED) {
                return false;
            }
        }
    }

    // Check whether headers indicate more active-chain work even if the queue
    // contains only CONNECTED entries.
    // Refresh local_tip_height_ from callback to prevent stale-tip false negatives.
    // Without this, blocks connected through the post-IBD ProcessIncomingBlock path
    // advance the chainstate tip but leave local_tip_height_ behind, causing this
    // gate to permanently return false and drop all subsequent INV blocks.
    if (get_tip_height_callback_) {
        uint32_t actual_tip = get_tip_height_callback_();
        const uint32_t cached_tip = local_tip_height_.exchange(actual_tip);
        if (actual_tip < cached_tip) {
            rescan_after_tip_regression_.store(true);
            driver_cv_.notify_all();
            return false;
        }
    }
    if (header_chain_) {
        // #441: copy under the selector's lock.
        HeaderIndexEntry best_copy{};
        if (header_chain_->GetBestEligibleHeaderCopy(best_copy) &&
            best_copy.height > local_tip_height_) {
            return false;  // Headers ahead of our validated tip
        }
    }
    return true;
}

bool BlockDownloadScheduler::HasPendingTipWork() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::any_of(missing_blocks_.begin(), missing_blocks_.end(),
        [](const BlockFetchState& fs) {
            return fs.status != FetchStatus::CONNECTED &&
                   fs.status != FetchStatus::INVALID;
        });
}

bool BlockDownloadScheduler::IsBlockExpected(const uint256& hash) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return expected_blocks_.count(hash) > 0;
}

bool BlockDownloadScheduler::IsBlockInFlight(const uint256& hash) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return in_flight_blocks_.count(hash) > 0;
}

bool BlockDownloadScheduler::IsBlockKnown(const uint256& hash) const {
    std::lock_guard<std::mutex> lock(mutex_);
    // A backfill body remains expected until it is durably consumed, even after
    // its 30s network request ages out of the shared in-flight window. Omitting
    // backfill_expected_ here made the daemon's unsolicited-block gate discard
    // valid late replies before OnBlockReceived could route them to the
    // store-only backfill path. The cursor then moved on, leaving a permanent
    // validation hole (live failure: height 1275 timed out, arrived late, and was
    // dropped while completed stayed at 474/51378).
    return in_flight_blocks_.count(hash) > 0 ||
           expected_blocks_.count(hash) > 0 ||
           backfill_expected_.count(hash) > 0;
}

bool BlockDownloadScheduler::HasReceivedBlock(const uint256& hash) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return received_blocks_.count(hash) > 0;
}

bool BlockDownloadScheduler::IsBlockConnected(const uint256& hash) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& fetch_state : missing_blocks_) {
        if (fetch_state.block_hash == hash) {
            return fetch_state.status == FetchStatus::CONNECTED;
        }
    }
    return false;
}

size_t BlockDownloadScheduler::GetMissingBlockCount() const {
    std::lock_guard<std::mutex> lock(mutex_);

    size_t count = 0;
    for (const auto& fetch_state : missing_blocks_) {
        if (fetch_state.status == FetchStatus::MISSING) {
            count++;
        }
    }
    return count;
}

size_t BlockDownloadScheduler::GetInFlightCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return in_flight_blocks_.size();
}

size_t BlockDownloadScheduler::GetQueuedBlockCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return expected_blocks_.size();
}

// ============================================================================
// Phase W.2.6 Enhancement #3: Sync Phase Detection
// ============================================================================

dinero::SyncPhase BlockDownloadScheduler::GetCurrentPhase() const {
    // Fully synchronized - no missing blocks
    if (IsFullySynchronized()) {
        return dinero::SyncPhase::STEADY_STATE;
    }

    // Calculate percentage of missing blocks
    size_t total_blocks = missing_blocks_.size();
    size_t missing_count = GetMissingBlockCount();

    if (total_blocks == 0) {
        return dinero::SyncPhase::STEADY_STATE;
    }

    double missing_percentage = static_cast<double>(missing_count) / total_blocks;

    // IBD: More than 5% missing
    if (missing_percentage > 0.05) {
        return dinero::SyncPhase::IBD;
    }

    // CATCHING_UP: 1-5% missing
    if (missing_percentage > 0.01) {
        return dinero::SyncPhase::CATCHING_UP;
    }

    // Nearly synchronized
    return dinero::SyncPhase::STEADY_STATE;
}

// ============================================================================
// Private Helpers
// ============================================================================

// ============================================================================
// AssumeUTXO pre-base body backfill — queue population + accounting (Task 1)
// ============================================================================

void BlockDownloadScheduler::SetHasBlockBodyCallback(
        std::function<bool(const uint256&, uint32_t)> cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    has_block_body_ = std::move(cb);
}

void BlockDownloadScheduler::SetGetBlockBodyPositionCallback(
        std::function<std::optional<FilePosition>(const uint256&, uint32_t)> cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    get_block_body_position_callback_ = std::move(cb);
}

bool BlockDownloadScheduler::AdoptStoredTipBodyLocked(
        BlockFetchState& fetch_state) {
    // A CSN persists the raw body before its ordered worker validates the
    // separately delivered proof. Disk presence cannot stand in for that
    // receipt, especially after a proof retry or restart. Only full nodes can
    // recover pending validation from the stored body alone.
    if (stateless_mode_ || !get_block_body_position_callback_) {
        return false;
    }
    const auto stored = get_block_body_position_callback_(
        fetch_state.block_hash, fetch_state.height);
    if (!stored || stored->isNull()) {
        return false;
    }

    fetch_state.received_time = std::chrono::steady_clock::now();
    fetch_state.status = FetchStatus::RECEIVED;
    fetch_state.stored_pos = *stored;
    in_flight_blocks_.erase(fetch_state.block_hash);
    received_blocks_.insert(fetch_state.block_hash);
    g_logger.info("[BlockDownloadScheduler] Adopted durably stored body at height " +
                  std::to_string(fetch_state.height) + ": " +
                  fetch_state.block_hash.GetHex().substr(0, 16) +
                  "... (parallel ingress; suppressing duplicate getdata)");
    return true;
}

void BlockDownloadScheduler::EnableBackfill(uint32_t start_height,
                                             uint32_t end_height,
                                             const uint256& end_anchor_hash) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Idempotent: same (range, anchor) while already enabled → preserve
    // in-progress state.
    if (backfill_progress_.enabled &&
        backfill_progress_.start_height == start_height &&
        backfill_progress_.end_height == end_height &&
        backfill_anchor_hash_ == end_anchor_hash) {
        return;
    }

    // (range, anchor) DIFFERS from the active state (or backfill is off):
    // perform the full DisableBackfill cleanup FIRST. Two contracts hang on
    // this ordering:
    //   1. No in-flight leak on a direct base change: the old queue's
    //      REQUESTED hashes are erased from in_flight_blocks_ before the new
    //      queue is populated — re-Enable with requests on the wire cannot
    //      strand slots in the shared window (the wiring's Disable-on-every-
    //      non-validating-tick covers fatal/reset/retire, but a reset + new
    //      snapshot between two ticks would re-Enable directly).
    //   2. A REFUSED Enable (anchor not yet known) leaves enabled == false,
    //      so the caller's periodic re-arm genuinely retries instead of
    //      being swallowed by the idempotency check against stale state.
    DisableBackfillLocked();

    // Resolve the anchor BY HASH, never by height. end_anchor_hash is the
    // AssumeUTXO snapshot base block hash — the trust root. The snapshot
    // load gate is existence-only (any known header passes, side branches
    // included), so the BEST header chain may diverge below the base; a
    // GetHeaderAtHeight(end_height) anchor would then walk the FORK and
    // queue the fork's bodies for download — feeding the validation worker a
    // complete fork replay and a persisted false fatal_mismatch. Anchoring
    // on the hash pins the walk to the snapshot's own chain regardless of
    // what the best chain does. The height check is explicit: a wired-up
    // mismatch is a caller bug we want loud.
    //
    // The resolve + walk + copy happen atomically under the HEADER CHAIN's
    // own mutex (CollectAncestorsByHash), not just ours: the base may be a
    // childless side-branch tip, which EvictBranch (running under the header
    // chain's lock on another thread) can free mid-walk if we held only the
    // scheduler mutex_ — raw GetHeader() pointers don't survive that.
    uint32_t anchor_height = 0;
    std::vector<std::pair<uint256, uint32_t>> window;
    const bool anchor_known =
        header_chain_ && header_chain_->CollectAncestorsByHash(
                             end_anchor_hash, start_height, anchor_height, window);
    if (!anchor_known || anchor_height != end_height) {
        // Do NOT enable: the caller's periodic re-arm retries once headers
        // for the snapshot branch arrive.
        g_logger.warning("[BlockDownloadScheduler] EnableBackfill: anchor " +
                         end_anchor_hash.GetHex().substr(0, 16) +
                         "... not found at height " + std::to_string(end_height) +
                         (anchor_known ? " (header exists at height " +
                                             std::to_string(anchor_height) + ")"
                                       : " (header unknown)") +
                         " — backfill not enabled");
        return;
    }
    if (window.empty()) {
        // Degenerate range — refuse, queue stays empty.
        g_logger.warning("[BlockDownloadScheduler] EnableBackfill: no canonical headers for "
                         "range " + std::to_string(start_height) + ".." +
                         std::to_string(end_height));
        return;
    }

    backfill_progress_.enabled = true;
    backfill_progress_.start_height = start_height;
    backfill_progress_.end_height = end_height;
    backfill_anchor_hash_ = end_anchor_hash;

    for (const auto& [hash, height] : window) {
        if (has_block_body_ && has_block_body_(hash, height)) {
            continue;  // body already present; skip
        }
        backfill_blocks_.emplace_back(hash, height);
        backfill_expected_.insert(hash);
    }
    backfill_progress_.total = backfill_blocks_.size();

    g_logger.info("[BlockDownloadScheduler] EnableBackfill: range=" +
                  std::to_string(start_height) + ".." + std::to_string(end_height) +
                  " missing=" + std::to_string(backfill_progress_.total));
}

void BlockDownloadScheduler::DisableBackfill() {
    std::lock_guard<std::mutex> lock(mutex_);

    // Already disabled and empty → silent no-op. The daemon disarms on every
    // periodic tick while not validating (covers retirement, fatal AND reset
    // with zero extra plumbing), so this must not log every 5 seconds on
    // every non-assumeutxo node.
    if (!backfill_progress_.enabled && backfill_blocks_.empty()) {
        return;
    }

    DisableBackfillLocked();
    g_logger.info("[BlockDownloadScheduler] DisableBackfill");
}

void BlockDownloadScheduler::DisableBackfillLocked() {
    // Release any in-flight accounting so the main window stays consistent.
    for (const auto& fs : backfill_blocks_) {
        in_flight_blocks_.erase(fs.block_hash);
    }
    backfill_blocks_.clear();
    backfill_expected_.clear();
    next_backfill_idx_ = 0;
    backfill_validation_frontier_idx_.reset();
    backfill_progress_ = BackfillProgress{};
    backfill_anchor_hash_ = uint256();
}

BlockDownloadScheduler::BackfillProgress
BlockDownloadScheduler::GetBackfillProgress() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return backfill_progress_;
}

void BlockDownloadScheduler::SetOnBackfillBodyStored(std::function<void()> cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    on_backfill_body_stored_ = std::move(cb);
}

// #298 diag: one-line backfill state snapshot. Caller MUST hold mutex_.
void BlockDownloadScheduler::LogBackfillDiagLocked() const {
    size_t missing = 0;
    for (const auto& fs : backfill_blocks_) {
        if (fs.status == FetchStatus::MISSING) ++missing;
    }
    const auto since = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - backfill_last_progress_).count();
    g_logger.info(std::string("[BlockDownloadScheduler] #298 backfill-diag:") +
                  " enabled=" + (backfill_progress_.enabled ? "1" : "0") +
                  " window=[" + std::to_string(backfill_progress_.start_height) +
                  "," + std::to_string(backfill_progress_.end_height) + "]" +
                  " completed=" + std::to_string(backfill_progress_.completed) +
                  "/" + std::to_string(backfill_progress_.total) +
                  " in_flight=" + std::to_string(backfill_progress_.in_flight) +
                  " missing=" + std::to_string(missing) +
                  " since_progress=" + std::to_string(since) + "s");
}

// #298: backfill-aware targeted re-request. See the header for the contract.
// The backfill drain (ServiceBackfillLocked) gates ONLY on enabled + a non-empty
// queue + no pending tip work + the shared in-flight cap + entry status==MISSING
// — it has NO completed<total / "window done" gate — so a re-queued MISSING entry
// is drained on the next Tick with no change to the drain itself. The only thing
// that could strand a re-queue is `enabled==false` after a one-shot window went
// idle/disabled, which is why we (re)assert enabled below.
size_t BlockDownloadScheduler::RequestMissingBackfillBodies(
        const std::vector<std::pair<uint256, uint32_t>>& want) {
    std::lock_guard<std::mutex> lock(mutex_);

    // #298 diag: snapshot state at the top of every reconciliation call.
    LogBackfillDiagLocked();

    size_t requeued = 0;
    for (const auto& [hash, height] : want) {
        // Already durably stored? Validation can read it → nothing to do.
        if (has_block_body_ && has_block_body_(hash, height)) {
            continue;
        }

        // Find the existing entry: the window may still hold it as RECEIVED
        // after reporting itself complete (the #298 false-complete scenario).
        bool found = false;
        for (auto& fs : backfill_blocks_) {
            if (fs.block_hash == hash) {
                if (fs.status == FetchStatus::REQUESTED &&
                    backfill_progress_.in_flight > 0) {
                    backfill_progress_.in_flight--;  // mirror in_flight bookkeeping
                }
                // A RECEIVED entry already counted toward completed; it is no
                // longer durable, so uncount it — keeps the completed==total
                // idle signal honest (the false-complete is exactly #298).
                if (fs.status == FetchStatus::RECEIVED &&
                    backfill_progress_.completed > 0) {
                    backfill_progress_.completed--;
                }
                fs.status = FetchStatus::MISSING;
                fs.stored_pos = FilePosition();
                found = true;
                break;
            }
        }

        if (!found) {
            // Window already cleared: re-create a fresh MISSING entry so the
            // next service pass fetches it, and grow total to match.
            backfill_blocks_.emplace_back(hash, height);
            backfill_progress_.total++;
        }

        // CRITICAL (both paths): re-arm OnBlockReceived routing. A RECEIVED body
        // erased itself from backfill_expected_ on store (OnBlockReceived), so
        // without this the re-delivered block would fall through to the TIP path
        // — never re-counted, polluting received_blocks_, and looping forever as
        // ServiceBackfillLocked re-requests a never-completing entry. Inserting
        // is a no-op for MISSING/REQUESTED entries (still in the set).
        backfill_expected_.insert(hash);
        in_flight_blocks_.erase(hash);  // release any stale shared-window slot

        ++requeued;
        g_logger.info("[BlockDownloadScheduler] #298 re-request backfill body height=" +
                      std::to_string(height) + " hash=" +
                      hash.GetHex().substr(0, 16) + " (reason=validation-gap)");
    }

    // A one-shot window may have gone idle (or been disabled). Re-arming a fetch
    // means backfill is live again, so ServiceBackfillLocked won't early-return.
    if (requeued > 0) {
        backfill_progress_.enabled = true;
    }

    return requeued;
}

void BlockDownloadScheduler::SetBackfillValidationFrontier(
        const uint256& hash, uint32_t height) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (hash.IsNull()) {
        backfill_validation_frontier_idx_.reset();
        return;
    }

    size_t idx = backfill_blocks_.size();
    for (size_t i = 0; i < backfill_blocks_.size(); ++i) {
        if (backfill_blocks_[i].block_hash == hash) {
            idx = i;
            break;
        }
    }

    if (idx == backfill_blocks_.size()) {
        // The bulk window may have been rebuilt/cleared while validation was
        // scanning. Re-create just this canonical entry; the worker supplied a
        // snapshot-base-anchored hash, so never substitute a best-chain hash.
        backfill_blocks_.emplace_back(hash, height);
        idx = backfill_blocks_.size() - 1;
        backfill_progress_.total++;
        backfill_expected_.insert(hash);
    } else {
        auto& fs = backfill_blocks_[idx];
        // REQUESTED stays REQUESTED: resetting it every 30s recreates the
        // reconciliation churn this lane is designed to avoid. A RECEIVED
        // entry is also left alone here. ConsumeExpectedBackfillLocked marks it
        // RECEIVED immediately before releasing the scheduler lock and then
        // persists its ChainDB locator outside the lock; a validation scan that
        // began in that narrow interval can report a stale "missing" result
        // after the store has completed. Demoting here would undercount
        // completed and fetch a duplicate. Complete-window #298 reconciliation
        // remains the deliberate repair path for a body that is still strictly
        // unreadable after persistence has settled.
        if (fs.status == FetchStatus::RECEIVED ||
            fs.status == FetchStatus::CONNECTING) {
            return;
        } else if (fs.status != FetchStatus::REQUESTED &&
                   fs.status != FetchStatus::MISSING) {
            fs.status = FetchStatus::MISSING;
            fs.stored_pos = FilePosition();
            in_flight_blocks_.erase(hash);
        }
        backfill_expected_.insert(hash);
    }

    const bool changed = !backfill_validation_frontier_idx_ ||
                         *backfill_validation_frontier_idx_ != idx;
    backfill_validation_frontier_idx_ = idx;
    backfill_progress_.enabled = true;
    if (changed) {
        g_logger.info("[BlockDownloadScheduler] Validation frontier set: height=" +
                      std::to_string(height) + " hash=" +
                      hash.GetHex().substr(0, 16) + "...");
    }
}

void BlockDownloadScheduler::ScanForMissingBlocks() {
    if (!header_chain_) {
        return;
    }

    // Refresh local_tip_height_ from the actual chainstate tip.
    // This is critical after local mining (generatetoaddress), which updates
    // the chainstate but does NOT call SetLocalTipHeight on the scheduler.
    // Without this, the scheduler would queue already-synced blocks as MISSING.
    if (get_tip_height_callback_) {
        uint32_t actual_tip = get_tip_height_callback_();
        const uint32_t cached_tip = local_tip_height_.exchange(actual_tip);
        if (actual_tip != cached_tip) {
            g_logger.info("[BlockDownloadScheduler] Refreshed local tip: " +
                         std::to_string(cached_tip) + " -> " +
                         std::to_string(actual_tip));
        }
    }

    // Snapshot existing non-MISSING blocks so rescan preserves scheduler state.
    // This allows repeated OnHeadersProcessed calls (during multi-batch headers sync)
    // without dropping REQUESTED/RECEIVED/CONNECTED progress.
    std::unordered_map<uint256, BlockFetchState> preserved;
    for (const auto& fs : missing_blocks_) {
        if (fs.status != FetchStatus::MISSING) {
            preserved.emplace(fs.block_hash, fs);
        }
    }

    // Commit helper: do not destroy the live TIP queue until a complete,
    // coherent header snapshot has been copied. If a copied tip is concurrently
    // demoted and evicted before its hash-anchored walk, the retry path below
    // leaves current requests intact instead of turning a safe retry into a
    // liveness stall.
    auto reset_tip_queue = [this]() {
        missing_blocks_.clear();
        expected_blocks_.clear();
        in_flight_blocks_.clear();
        next_missing_idx_ = 0;

        // Backfill in-flight hashes share the window: preserve them across
        // rescans (the rescan only restructures TIP work; backfill requests stay
        // on the wire). This re-add must happen on every committed reset,
        // including the normal "already synchronized" result.
        for (const auto& fs : backfill_blocks_) {
            if (fs.status == FetchStatus::REQUESTED) {
                in_flight_blocks_.insert(fs.block_hash);
            }
        }
    };

    // Anchor this complete scan to one copied tip identity. Every ancestry
    // collection below resolves by this hash under HeaderChainSelector's lock,
    // so a concurrent reorg can make the snapshot stale but cannot make it
    // internally inconsistent or leave us dereferencing an evicted entry.
    HeaderIndexEntry best_header{};
    if (!header_chain_->GetBestEligibleHeaderCopy(best_header)) {
        reset_tip_queue();
        g_logger.info("[BlockDownloadScheduler] No headers available");
        return;
    }

    const uint32_t best_height = best_header.height;
    g_logger.info("[BlockDownloadScheduler] Scanning for missing blocks: best header height = " +
                 std::to_string(best_height) + ", local tip height = " +
                 std::to_string(local_tip_height_));

    // Walk header chain from local_tip + 1 to best_header
    // Blocks at or below local_tip_height_ are already in chainstate
    uint32_t start_height = local_tip_height_ + 1;

    // Fork detection: if the best header chain diverges from our local chain,
    // we need to download blocks from the fork point, not from local_tip+1.
    // Without this, reorg blocks below our tip would never be queued.
    //
    // Compare at the lower of the two tips, not only when our chain is the
    // shorter one: a lighter local branch can be TALLER than the heavier best
    // header (its difficulty adjusted down). SJ, 2026-10-25, mined 43 blocks
    // on such a branch while every scan said "already synchronized".
    std::vector<std::pair<uint256, uint32_t>> header_window;
    const uint32_t compare_height = std::min(local_tip_height_.load(), best_height);
    if (get_block_hash_at_height_callback_ && compare_height > 0) {
        uint32_t anchor_height = 0;
        if (!header_chain_->CollectAncestorsByHash(
                best_header.hash, compare_height, anchor_height, header_window) ||
            anchor_height != best_height || header_window.empty() ||
            header_window.front().second != compare_height) {
            // The copied tip may have been demoted and evicted before the
            // hash-anchored collection. A later scheduler tick/headers event
            // retries from the then-current best tip; never mix snapshots.
            g_logger.info("[BlockDownloadScheduler] Header snapshot changed during scan; retrying later");
            return;
        }

        uint256 local_hash;
        if (get_block_hash_at_height_callback_(compare_height, local_hash) &&
            local_hash != header_window.front().first) {
            // Fork detected. Expand the SAME hash-anchored branch snapshot to
            // genesis once, then compare it to the active-chain oracle while
            // holding no selector pointers or locks. This is O(n), not the old
            // O(n²) sequence of per-height GetHeaderAtHeight walks.
            if (!header_chain_->CollectAncestorsByHash(
                    best_header.hash, 0, anchor_height, header_window) ||
                anchor_height != best_height || header_window.empty() ||
                header_window.front().second != 0 ||
                header_window.back().second != best_height ||
                header_window.size() != static_cast<size_t>(best_height) + 1) {
                g_logger.info("[BlockDownloadScheduler] Fork snapshot changed during scan; retrying later");
                return;
            }

            uint32_t fork_height = compare_height;
            while (fork_height > 0) {
                fork_height--;
                uint256 chain_hash;
                if (fork_height >= header_window.size() ||
                    header_window[fork_height].second != fork_height ||
                    !get_block_hash_at_height_callback_(fork_height, chain_hash)) {
                    break;
                }
                if (chain_hash == header_window[fork_height].first) {
                    break;  // Found the common ancestor.
                }
            }

            g_logger.info("[BlockDownloadScheduler] Fork detected: local tip=" +
                         std::to_string(local_tip_height_) +
                         " fork point=" + std::to_string(fork_height) +
                         " best header=" + std::to_string(best_height));
            start_height = fork_height + 1;
        }
    }

    if (start_height > best_height) {
        reset_tip_queue();
        g_logger.info("[BlockDownloadScheduler] Already synchronized (local tip >= header tip)");
        return;
    }

    // If fork detection did not already collect a window containing
    // start_height, collect exactly the missing range now. Resolve by the copied
    // best hash so every entry belongs to one coherent branch even if fork
    // choice changes concurrently.
    if (header_window.empty() ||
        header_window.front().second > start_height ||
        header_window.back().second != best_height) {
        uint32_t anchor_height = 0;
        if (!header_chain_->CollectAncestorsByHash(
                best_header.hash, start_height, anchor_height, header_window) ||
            anchor_height != best_height || header_window.empty() ||
            header_window.front().second != start_height ||
            header_window.back().second != best_height) {
            g_logger.info("[BlockDownloadScheduler] Header window changed during scan; retrying later");
            return;
        }
    }

    // The snapshot is complete. Only now replace the live queue/cursors.
    reset_tip_queue();

    size_t preserved_count = 0;
    for (const auto& [hash, height] : header_window) {
        if (height < start_height) {
            continue;
        }
        // Restore preserved status from previous scan.
        auto it = preserved.find(hash);
        if (it != preserved.end()) {
            missing_blocks_.push_back(it->second);
            if (it->second.status == FetchStatus::REQUESTED) {
                in_flight_blocks_.insert(hash);
            }
            preserved_count++;
        } else {
            missing_blocks_.emplace_back(hash, height);
            AdoptStoredTipBodyLocked(missing_blocks_.back());
        }
        expected_blocks_.insert(hash);
    }

    // #579 pass 2b (unified root fix): when a fork below our tip was queued
    // (start_height was pulled down to fork_point+1), the overlap heights
    // [fork_point+1 .. old local tip] can still carry STALE OLD-BRANCH hashes.
    // The REQUEST side resolves which block to fetch from the header chain (the
    // truth), but the RECEIPT side matches arriving blocks BY HASH against these
    // queue entries — so a correctly-requested new-branch block whose entry still
    // holds the old hash is received, indexed, and silently dropped (no
    // OnBlockReceived match), leaving the frontier pinned forever (the mode-2
    // stall). Align every overlap entry's hash with the header chain so receipts
    // match and the cursor advances. Heights above the old tip are freshly built
    // from the header window and already correct, so they are skipped. This is the
    // same entry/header hash-divergence defect the INVALID-frontier re-seat (pass
    // 1) handled as its special case (a stale entry additionally marked INVALID).
    if (start_height <= local_tip_height_) {
        for (auto& fs : missing_blocks_) {
            if (fs.height > local_tip_height_) {
                continue;  // above the old tip: fresh header-window entry, already correct
            }
            uint256 header_hash;
            if (GetExpectedHashAtHeight(fs.height, header_hash) &&
                header_hash != fs.block_hash) {
                in_flight_blocks_.erase(fs.block_hash);
                received_blocks_.erase(fs.block_hash);
                expected_blocks_.erase(fs.block_hash);
                g_logger.info("[BlockDownloadScheduler] Fork re-seat at height " +
                              std::to_string(fs.height) + ": " +
                              fs.block_hash.GetHex().substr(0, 16) + "... -> " +
                              header_hash.GetHex().substr(0, 16) +
                              "... (stale old-branch entry aligned to the header chain)");
                fs.block_hash = header_hash;
                fs.status = FetchStatus::MISSING;
                fs.stored_pos = FilePosition();
                fs.side_accepted = false;
                fs.stateless_proof_staged = false;
                expected_blocks_.insert(header_hash);
            }
        }
    }

    g_logger.info("[BlockDownloadScheduler] Queued " + std::to_string(missing_blocks_.size()) +
                 " blocks for download (" + std::to_string(preserved_count) + " preserved states)");
}

std::optional<BlockDownloadScheduler::StatelessFrontier>
BlockDownloadScheduler::FindStatelessFrontierLocked(uint32_t actual_tip) {
    for (size_t idx = 0; idx < missing_blocks_.size(); ++idx) {
        auto& fetch_state = missing_blocks_[idx];

        bool active_chain_matches = false;
        if (fetch_state.height <= actual_tip &&
            get_block_hash_at_height_callback_ &&
            fetch_state.height > 0) {
            uint256 chain_hash;
            if (get_block_hash_at_height_callback_(fetch_state.height, chain_hash) &&
                chain_hash == fetch_state.block_hash) {
                active_chain_matches = true;
            }
        }

        if (active_chain_matches) {
            if (fetch_state.status != FetchStatus::CONNECTED) {
                g_logger.info("[BlockDownloadScheduler] Stateless active-chain match at height " +
                              std::to_string(fetch_state.height) + ": " +
                              fetch_state.block_hash.GetHex().substr(0, 16) +
                              "... -> marking CONNECTED");
                fetch_state.status = FetchStatus::CONNECTED;
                in_flight_blocks_.erase(fetch_state.block_hash);
            }
            continue;
        }

        if (fetch_state.status == FetchStatus::CONNECTED ||
            (fetch_state.status == FetchStatus::RECEIVED &&
             fetch_state.stateless_proof_staged)) {
            // Staged competing ancestors still await ABC, but must not hide a
            // later receipt whose ordered proof work was lost. This skips only
            // retry selection; it never changes canonical connection status.
            continue;
        }

        return StatelessFrontier{idx, fetch_state.height <= actual_tip};
    }

    return std::nullopt;
}

bool BlockDownloadScheduler::RequestNextBlock() {
    // Cursor-based scan: start from next_missing_idx_ to avoid O(window*n) per Tick()
    size_t n = missing_blocks_.size();
    if (n == 0) return false;

    for (size_t i = 0; i < n; ++i) {
        size_t idx = (next_missing_idx_ + i) % n;
        auto& fetch_state = missing_blocks_[idx];

        if (fetch_state.status == FetchStatus::MISSING) {
            // Mark as REQUESTED with timestamp for stale detection
            fetch_state.status = FetchStatus::REQUESTED;
            fetch_state.request_time = std::chrono::steady_clock::now();
            in_flight_blocks_.insert(fetch_state.block_hash);

            // Advance cursor past this entry
            next_missing_idx_ = (idx + 1) % n;

            // Stage getdata for dispatch after mutex_ release (#241/#214)
            if (send_getdata_callback_) {
                StageGetdataLocked(fetch_state.block_hash, fetch_state.height);  // #241
                g_logger.info("[BlockDownloadScheduler] Requested block: " +
                             fetch_state.block_hash.GetHex() +
                             " (height " + std::to_string(fetch_state.height) + ")");
            } else {
                g_logger.warning("[BlockDownloadScheduler] send_getdata_callback not set");
            }

            return true;
        }
    }
    return false;
}

bool BlockDownloadScheduler::ReRequestBlock(const uint256& block_hash) {
    // Lock, matching MarkBlockInvalid/MarkBlockConnected. This was the only
    // one of the three mutators that iterated missing_blocks_ unlocked — an
    // oversight rather than a contract (nothing documents a lock-held
    // precondition, and there are no internal callers, so no self-deadlock).
    // It mattered less while the sole caller was the CSN path; ConnectTip now
    // calls it from the activation thread while p2p threads mutate the same
    // vector.
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& fetch_state : missing_blocks_) {
        if (fetch_state.block_hash == block_hash) {
            fetch_state.status = FetchStatus::MISSING;
            fetch_state.stateless_proof_staged = false;
            // The caller no longer has a usable body/proof receipt. Retaining
            // the old receipt would let the stale-request sweep cancel this
            // explicit retry as "already present" without delivering a reply.
            received_blocks_.erase(block_hash);
            in_flight_blocks_.erase(block_hash);
            g_logger.info("[BlockDownloadScheduler] Re-requesting block: " +
                         block_hash.GetHex() +
                         " (height " + std::to_string(fetch_state.height) + ")");
            return true;
        }
    }
    return false;
}

bool BlockDownloadScheduler::MarkBlockInvalid(const uint256& block_hash) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& fetch_state : missing_blocks_) {
        if (fetch_state.block_hash == block_hash) {
            fetch_state.status = FetchStatus::INVALID;
            fetch_state.stateless_proof_staged = false;
            fetch_state.stored_pos = FilePosition();
            in_flight_blocks_.erase(block_hash);
            received_blocks_.erase(block_hash);
            g_logger.error("[BlockDownloadScheduler] Marked block INVALID: " +
                           block_hash.GetHex() +
                           " (height " + std::to_string(fetch_state.height) + ")");
            return true;
        }
    }
    return false;
}

bool BlockDownloadScheduler::AcknowledgeStatelessProofStaged(const uint256& block_hash) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!stateless_mode_) return false;
    for (auto& state : missing_blocks_) {
        if (state.block_hash == block_hash) {
            if (state.status != FetchStatus::RECEIVED) return false;
            state.stateless_proof_staged = true;
            return true;
        }
    }
    return false;
}

bool BlockDownloadScheduler::MarkBlockConnected(const uint256& block_hash) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& fetch_state : missing_blocks_) {
        if (fetch_state.block_hash == block_hash) {
            if (fetch_state.status != FetchStatus::INVALID) {
                fetch_state.status = FetchStatus::CONNECTED;
                in_flight_blocks_.erase(block_hash);
                g_logger.info("[BlockDownloadScheduler] Block marked CONNECTED: " +
                              block_hash.GetHex());
            }
            return true;
        }
    }
    return false;
}

bool BlockDownloadScheduler::GetExpectedHashAtHeight(uint32_t height, uint256& out_hash) const {
    if (!header_chain_) return false;
    // #441: copy under the selector's lock.
    HeaderIndexEntry entry{};
    if (!header_chain_->GetEligibleHeaderAtHeightCopy(height, entry)) return false;
    out_hash = entry.hash;
    return true;
}

bool BlockDownloadScheduler::ValidateBlockAgainstHeader(const Block& block) {
    if (!header_chain_) {
        return false;
    }

    // Get block hash
    uint256 block_hash = block.GetHash();

    // Find corresponding header. COPY the entry out under the header chain's
    // lock: backfill routes side-branch snapshot-chain hashes through here,
    // and EvictBranch (which runs under the header chain's mutex, NOT this
    // class's mutex_) can free a raw GetHeader() pointer concurrently —
    // same use-after-free class as the EnableBackfill anchor walk (C4).
    HeaderIndexEntry header;
    if (!header_chain_->GetHeaderCopy(block_hash, header)) {
        g_logger.warning("[BlockDownloadScheduler] No header found for block: " +
                        block_hash.GetHex());
        return false;
    }

    // Validate hash matches (redundant but explicit)
    if (block_hash != header.hash) {
        g_logger.error("[BlockDownloadScheduler] Block hash mismatch!");
        return false;
    }

    // A header match alone does not bind the received transactions to that
    // header. A body stored here can later enter candidate selection before
    // ordinary ingress validates it. Never persist an unbound body under an
    // honest hash: reject this peer's body and leave the header requestable.
    if (block.vtx.empty()) {
        g_logger.warning("[BlockDownloadScheduler] Empty body for header: " +
                         block_hash.GetHex());
        return false;
    }
    bool merkle_mutated = false;
    const uint256 body_merkle = ComputeMerkleRoot(block.vtx, &merkle_mutated);
    if (merkle_mutated || body_merkle != header.header.merkle_root) {
        g_logger.warning("[BlockDownloadScheduler] Unbound body for header: " +
                         block_hash.GetHex());
        return false;
    }

    // Witness bytes do not affect txids or the header Merkle root. Bind them
    // to the coinbase commitment before this body receives a flat-file
    // position: otherwise a peer can poison an honest header's stored body.
    std::string witness_error;
    const bool witness_bound = FullRulesActive(header.height)
        ? EnforceWitnessCommitment(block.vtx, header.height,
                                   Params().enforce_witness_commitment,
                                   Params().witness_commitment_enforcement_height,
                                   witness_error)
        : !FindWitnessCommitmentIndex(block.vtx[0]).has_value();
    if (!witness_bound) {
        g_logger.warning("[BlockDownloadScheduler] Unbound witness body for header " +
                         block_hash.GetHex() + ": " + witness_error);
        return false;
    }

    // Header linkage already trusted by HeaderChainSelector
    // No need to re-validate previous block hash, timestamp, PoW, etc.

    g_logger.info("[BlockDownloadScheduler] Block validated successfully: " +
                 block_hash.GetHex());
    return true;
}

// Shared verify+persist core for the tip and backfill receive paths (Task 2
// DRY): header-match validation, then flat-file write. Caller MUST hold
// mutex_. track_received=false for backfill bodies (store-only — they must
// never enter received_blocks_ / connect bookkeeping).
bool BlockDownloadScheduler::StoreVerifiedBlockLocked(const Block& block,
                                                      FilePosition& out_pos,
                                                      bool track_received) {
    if (!ValidateBlockAgainstHeader(block)) {
        g_logger.warning("[BlockDownloadScheduler] Block validation failed: " +
                        block.GetHash().GetHex());
        return false;
    }

    // Store block (but do NOT activate chainstate)
    if (!StoreBlock(block, out_pos, track_received)) {
        g_logger.error("[BlockDownloadScheduler] Failed to store block: " +
                      block.GetHash().GetHex());
        return false;
    }

    return true;
}

bool BlockDownloadScheduler::StoreBlock(const Block& block, FilePosition& out_pos,
                                        bool track_received) {
    // Phase N.4.4: Store block to flat file storage
    //
    // This writes the block to blk*.dat files via BlockStorage.
    // IMPORTANT: This does NOT activate chainstate or update UTXO set.
    // Block connection is done by TryConnectStoredBlocksLocked() in height order.

    uint256 block_hash = block.GetHash();

    if (!block_storage_) {
        // No storage configured - log and skip
        g_logger.warning("[BlockDownloadScheduler] StoreBlock: no block_storage configured, skipping: " +
                        block_hash.GetHex());
        return true;  // Return true to allow continued sync without storage
    }

    // Write block to flat file storage
    auto result = block_storage_->writeBlock(block_hash, block);
    if (!result.ok()) {
        g_logger.error("[BlockDownloadScheduler] StoreBlock failed: " +
                      block_hash.GetHex() + " - " + dinero::StatusToString(result.status()));
        return false;
    }

    out_pos = result.value();

    // Count it. writeBlock is APPEND-ONLY: a duplicate delivery of a body
    // already on disk appends a fresh copy rather than reusing the stored
    // position. This site was not instrumented, so g_durable_body_writes --
    // the counter that is supposed to answer "how much did we actually write
    // to disk" -- reported only the BlockAcceptor's writes. The flatfile grew
    // while the proof counter read low, which is the wrong direction for a
    // durability metric to be wrong in.
    //
    // Deliberately NOT adding a known-body dedup here. A guard of exactly that
    // shape was added and then REMOVED on this branch (see the final commit of
    // da8428d29) because it broke CsnEpochResetCrashAtomicity: skipping the
    // write left a crash window in which the body was believed durable and was
    // not. Re-adding it needs a durable known-body check, not a cheaper one,
    // and that is not this commit. Measuring the cost honestly comes first.
    ++dinero::daemon::g_durable_body_writes;

    g_logger.info("[BlockDownloadScheduler] StoreBlock success: " +
                 block_hash.GetHex() +
                 " (file=" + std::to_string(out_pos.file_number) +
                 ", offset=" + std::to_string(out_pos.offset) +
                 ", size=" + std::to_string(out_pos.size) + ")");

    // Track that we've received this block (for parent-known checks).
    // Backfill bodies pass track_received=false: they are store-only and must
    // not enter the tip path's connect bookkeeping (received_blocks_ also
    // feeds the #216 stale-timeout "already have" guard).
    if (track_received) {
        received_blocks_.insert(block_hash);
    }

    return true;
}

// ============================================================================
// Block Connection Drainer
// ============================================================================

size_t BlockDownloadScheduler::TryConnectStoredBlocksLocked(std::unique_lock<std::mutex>& lock, size_t max_blocks) {
    if (canonical_drain_active_ || (!connect_block_callback_ && !connect_block_bytes_callback_ &&
        !compact_orchard_connect_callback_) || !block_storage_) {
        return 0;
    }

    // Historical CSN activation remains exclusively with its ordered proof
    // worker. The distinct compact callback can consume only Orchard-family
    // exact bytes; the per-offer guard below never lets historical raw bodies
    // fall through to the full-node callback in stateless mode.
    if (stateless_mode_ && !compact_orchard_connect_callback_) {
        return 0;
    }

    size_t connected = 0;

    while (true) {
        if (max_blocks > 0 && connected >= max_blocks) {
            break;
        }

        // Determine which block to connect next.
        // Normal case: chainstate tip + 1.
        // Fork/reorg case: missing_blocks_ may contain blocks below the tip
        // that are on a better fork — connect them first to trigger the reorg.
        uint32_t actual_tip = get_tip_height_callback_
                                  ? get_tip_height_callback_()
                                  : local_tip_height_.load();
        if (actual_tip < local_tip_height_) {
            actual_tip = local_tip_height_;
        }
        uint32_t want = actual_tip + 1;

        // Check for fork blocks below the current tip. If missing_blocks_
        // starts below actual_tip, we're in a reorg scenario and need to
        // connect fork blocks first (they'll be accepted into the block
        // index and eventually trigger ActivateBestChain reorg).
        //
        // However, in CSN mode blocks are connected via OnUtxoBlock (bypassing
        // the scheduler), so blocks below the tip may still appear as MISSING/
        // REQUESTED even though the chainstate already has them. Auto-mark
        // these CONNECTED if the chainstate hash matches the expected hash.
        if (!missing_blocks_.empty()) {
            for (auto& fs : missing_blocks_) {
                if (fs.status != FetchStatus::CONNECTED &&
                    fs.status != FetchStatus::CONNECTING &&
                    fs.status != FetchStatus::INVALID &&
                    fs.height <= actual_tip) {
                    // Check if chainstate already has this block at this height.
                    // If hash matches, the block was connected via an external
                    // path (e.g., CSN OnUtxoBlock) — mark it CONNECTED.
                    if (get_block_hash_at_height_callback_ && fs.height > 0) {
                        uint256 chain_hash;
                        const bool resolved = get_block_hash_at_height_callback_(fs.height, chain_hash);
                        if (resolved && chain_hash == fs.block_hash) {
                            fs.status = FetchStatus::CONNECTED;
                            // External canonical activation completed this exact
                            // queued block. Publish the same cached-height progress
                            // as the direct CONNECTED callback path below.
                            if (fs.height > local_tip_height_) {
                                local_tip_height_ = fs.height;
                            }
                            in_flight_blocks_.erase(fs.block_hash);
                            continue;  // Already in chainstate, skip
                        }
                        if (!resolved) {
                            // Ancestry not yet resolvable at this height. On a
                            // cold start the active tip can publish near the
                            // real height (startup-load / self-heal-realign)
                            // before the slower background reconstruction has
                            // linked its pprev chain back this far — the
                            // lookup legitimately cannot answer yet, it is not
                            // "no match" (issue #751). Treating unresolved the
                            // same as a genuine fork below tip selected this
                            // height as `want` and drove a connect attempt
                            // that can never succeed (the chainstate has long
                            // since moved past it): TEMPORARY_FAIL forever,
                            // escalating a false "#371 storage wedge" alarm.
                            // Defer instead — re-evaluated every tick, so this
                            // self-heals the moment ancestry catches up (field-
                            // measured: ~60s), with no persisted state and no
                            // assumption about a single contiguous gap.
                            continue;
                        }
                    }
                    if (fs.side_accepted) {
                        // Already indexed on the side branch (see
                        // BlockFetchState::side_accepted); nothing to offer.
                        continue;
                    }
                    want = fs.height;
                    break;
                }
            }
        }

        auto want_it = std::find_if(
            missing_blocks_.begin(),
            missing_blocks_.end(),
            [want](const BlockFetchState& fs) { return fs.height == want; });

        // A body the chainstate already indexed on a side branch needs no second
        // offer (SJ 2026-09-21: the same fork block was re-accepted every tick,
        // ~3.5 s of ingress-lock time each, while the bodies that would have
        // let the branch win sat unread in peer sockets). Move on to the next
        // height; the below-tip loop above promotes it to CONNECTED once the
        // active chain carries it.
        while (want_it != missing_blocks_.end() && want_it->side_accepted &&
               want_it->status == FetchStatus::RECEIVED) {
            ++want;
            want_it = std::find_if(
                missing_blocks_.begin(),
                missing_blocks_.end(),
                [want](const BlockFetchState& fs) { return fs.height == want; });
        }

        if (want_it == missing_blocks_.end()) {
            // Gap between chainstate tip and queued range; rescan from actual tip.
            uint32_t first_unconnected_height = 0;
            bool found_unconnected = false;
            for (const auto& fs : missing_blocks_) {
                if (fs.status != FetchStatus::CONNECTED) {
                    first_unconnected_height = fs.height;
                    found_unconnected = true;
                    break;
                }
            }
            if (found_unconnected && first_unconnected_height > want) {
                g_logger.warning("[BlockDownloadScheduler] Gap detected: tip=" +
                                std::to_string(actual_tip) +
                                " want=" + std::to_string(want) +
                                " first_unconnected=" +
                                std::to_string(first_unconnected_height) +
                                " -> rescanning from tip");
                RescanFromActualTip(actual_tip);
            }
            break;
        }

        auto* fetch_state = &*want_it;

        // Concurrent-in-flight backoff: this height lost a race recently and
        // the winner has not resolved yet. Stop the drain pass rather than
        // spin; the next Tick retries once the backoff expires.
        {
            const auto bo = concurrent_backoff_.find(want);
            if (bo != concurrent_backoff_.end() &&
                std::chrono::steady_clock::now() < bo->second.retry_after) {
                break;
            }
        }

        // Deferred-AssumeUTXO ceiling. MUST precede the CONNECTED branch
        // below: that branch downgrades CONNECTED -> RECEIVED whenever the
        // active chain does not carry this hash, and in deferred mode the
        // active chain cannot carry base+1 until promotion. The downgrade is
        // the engine of the livelock, so checking after it would only move
        // the spin one frame earlier.
        if (deferred_drain_ceiling_active_ && want > deferred_drain_ceiling_height_) {
            ++deferred_ceiling_stops_;
            const auto now = std::chrono::steady_clock::now();
            if (last_ceiling_log_.time_since_epoch().count() == 0 ||
                now - last_ceiling_log_ >= std::chrono::seconds(60)) {
                last_ceiling_log_ = now;
                g_logger.info(
                    "[BlockDownloadScheduler] Drain stopped at deferred snapshot "
                    "ceiling: want_height=" + std::to_string(want) +
                    " base=" + std::to_string(deferred_drain_ceiling_height_) +
                    " (the active chain cannot advance past the base until "
                    "background replay completes; backfill continues). "
                    "Total stops since start: " +
                    std::to_string(deferred_ceiling_stops_));
            }
            break;
        }

        if (fetch_state->status == FetchStatus::CONNECTED) {
            // Only trust CONNECTED when the active chain actually has this
            // hash at this height. Older queue state can be polluted by
            // blocks that were accepted into the block index but never
            // activated, especially during CSN fork catch-up.
            bool active_chain_matches = false;
            if (get_block_hash_at_height_callback_ && want > 0) {
                uint256 chain_hash;
                if (get_block_hash_at_height_callback_(want, chain_hash) &&
                    chain_hash == fetch_state->block_hash) {
                    active_chain_matches = true;
                }
            }

            if (active_chain_matches) {
                local_tip_height_ = want;
            } else {
                g_logger.warning("[BlockDownloadScheduler] CONNECTED state mismatch at height " +
                                std::to_string(want) + " hash=" +
                                fetch_state->block_hash.GetHex().substr(0, 16) +
                                "... — downgrading to RECEIVED until active chain catches up");
                fetch_state->status = FetchStatus::RECEIVED;
            }
            break;
        }

        if (fetch_state->status == FetchStatus::INVALID) {
            g_logger.error("[BlockDownloadScheduler] Drain halted at invalid block height " +
                          std::to_string(fetch_state->height) + " hash=" +
                          fetch_state->block_hash.GetHex().substr(0, 16) + "...");
            break;
        }

        bool have_stored = (fetch_state->status == FetchStatus::RECEIVED ||
                            fetch_state->status == FetchStatus::CONNECTING);
        g_logger.info("[BlockDownloadScheduler] Drain want_height=" +
                     std::to_string(want) +
                     " status=" + std::to_string(static_cast<int>(fetch_state->status)) +
                     " have_stored=" + std::to_string(have_stored));

        // Block must be downloaded before it can be connected.
        // Priority cursor reset: steer next Tick()'s RequestNextBlock() to
        // this exact gap block instead of letting the cursor advance far
        // ahead. Without this, the cursor could be thousands of entries past
        // the gap and would take hours to wrap back at 1 slot per Tick.
        if (!have_stored) {
            auto gap_idx = static_cast<size_t>(
                std::distance(missing_blocks_.begin(), want_it));
            if (next_missing_idx_ != gap_idx) {
                g_logger.info("[BlockDownloadScheduler] Drain gap: resetting cursor from " +
                             std::to_string(next_missing_idx_) + " to " +
                             std::to_string(gap_idx) + " (height " +
                             std::to_string(want) + ")");
                next_missing_idx_ = gap_idx;
            }
            break;
        }

        // Capture the complete read/callback identity before releasing mutex_.
        // No iterator/reference survives external canonical validation.
        const uint256 offered_hash = fetch_state->block_hash;
        const uint32_t offered_height = fetch_state->height;
        const FilePosition offered_pos = fetch_state->stored_pos;
        const bool orchard = OrchardActiveForHeight(Params(),offered_height);
        auto typed_apply = stateless_mode_ ? compact_orchard_connect_callback_
                                          : connect_block_bytes_callback_;
        if (!OrchardProfileConfigurationValid(Params()) ||
            (stateless_mode_ && !orchard) ||
            (orchard ? !typed_apply : !connect_block_callback_)) break;
        std::optional<Block> historical;
        std::vector<uint8_t> wire;
        uint256 parent_hash;
        bool readable = false;
        if (orchard) {
#ifdef DINERO_HAS_ORCHARD_DOWNLOAD_READER
            const auto raw = block_storage_->readBlockBytes(offered_pos);
            if (raw.ok()) {
                try {
                    const auto body = OrchardBlockCandidate::DecodeExact(std::span(
                        reinterpret_cast<const uint8_t*>(raw->data()),raw->size()));
                    std::string error;
                    const bool witness = Params().enforce_witness_commitment &&
                        offered_height >= Params().witness_commitment_enforcement_height;
                    readable = body.Header().GetHash() == offered_hash && body.Header().IsReservedValid() &&
                        body.CheckSizeLimits(error) && body.CheckCoinbaseHeight(offered_height,error) &&
                        body.CheckIdentityCommitments(witness,error);
                    if (readable) { wire=body.WireBytes();parent_hash=body.Header().prev_block_hash; }
                } catch (...) { readable=false; }
            }
#else
            break; // Backend absent: retain the pending body without acknowledgment.
#endif
        } else {
            auto raw = block_storage_->readBlock(offered_pos);
            if (raw.ok() && raw->GetHash() == offered_hash) {
                historical=std::move(*raw);parent_hash=historical->header.prev_block_hash;readable=true;
            }
        }
        if (!readable) {
            fetch_state->status=FetchStatus::MISSING;
            fetch_state->stored_pos=FilePosition();
            received_blocks_.erase(offered_hash);
            break;
        }
        auto old_apply=connect_block_callback_;
        fetch_state->status=FetchStatus::CONNECTING;
        canonical_drain_active_=true;
        fetch_state=nullptr;
        lock.unlock();
        ConnectBlockResult connect_result=ConnectBlockResult::TEMPORARY_FAIL;
        try {
            connect_result=orchard ? typed_apply(wire,offered_hash,offered_height,"scheduler-drain")
                                   : old_apply(*historical,"scheduler-drain");
        } catch (...) { /* Retain the body for a later current-state retry. */ }
        lock.lock();
        canonical_drain_active_=false;
        want_it=std::find_if(missing_blocks_.begin(),missing_blocks_.end(),
            [&](const BlockFetchState& v) {
                return v.block_hash==offered_hash && v.height==offered_height &&
                    v.status==FetchStatus::CONNECTING && v.stored_pos.file_number==offered_pos.file_number &&
                    v.stored_pos.offset==offered_pos.offset && v.stored_pos.size==offered_pos.size;
            });
        if (want_it==missing_blocks_.end()) break; // Changed inventory is not this callback's acknowledgement.
        fetch_state=&*want_it;
        // DELIBERATELY no `default:` label. Every enumerator is handled
        // explicitly, so adding a new ConnectBlockResult without deciding what
        // the drain does with it is a -Wswitch warning rather than a silent
        // fall-through. CONCURRENT_IN_FLIGHT is exactly the kind of state that
        // a default case would have swallowed into "treat like the others".
        switch (connect_result) {
            case ConnectBlockResult::CONNECTED:
            case ConnectBlockResult::DUPLICATE: {
                fetch_state->status = FetchStatus::CONNECTED;
                // Only advance local_tip if this extends the chain (not a fork
                // block stored as side-chain below the current active tip).
                if (want > local_tip_height_) {
                    local_tip_height_ = want;
                }
                connected++;
                concurrent_backoff_.erase(want);  // resolved; forget the race
                drain_failure_streak_.RecordProgress();  // #371

                g_logger.info("[BlockDownloadScheduler] Connected block at height " +
                             std::to_string(fetch_state->height) + ": " +
                             fetch_state->block_hash.GetHex().substr(0, 16) + "...");
                break;
            }
            case ConnectBlockResult::ACCEPTED_NOT_ACTIVE:
                // The block is stored/indexed, but not on the active chain at
                // this height yet. Keep it in RECEIVED so the drainer does not
                // advance its local tip or skip earlier heights, and remember
                // that the chainstate has it so it is not offered again.
                fetch_state->status = FetchStatus::RECEIVED;
                fetch_state->side_accepted = true;
                drain_failure_streak_.RecordProgress();
                g_logger.info("[BlockDownloadScheduler] Stored block accepted but not active at height " +
                             std::to_string(want) + ": " +
                             fetch_state->block_hash.GetHex().substr(0, 16) + "...");
                return connected;
            case ConnectBlockResult::MISSING_PARENT: {
                fetch_state->status = FetchStatus::RECEIVED;
                uint256 expected_parent;
                if (want > 0 && GetExpectedHashAtHeight(want - 1, expected_parent)) {
                    parent_hash = expected_parent;
                }

                // Use non-locking helper — mutex_ is already held by Tick().
                bool parent_in_flight = isBlockInFlightLocked(parent_hash);
                const auto now = std::chrono::steady_clock::now();
                bool cooldown_active = false;
                auto req_it = parent_request_times_.find(parent_hash);
                if (req_it != parent_request_times_.end()) {
                    cooldown_active =
                        (now - req_it->second) <
                        std::chrono::seconds(parent_request_cooldown_seconds_);
                }

                bool requested_parent = false;
                if (!parent_in_flight && !cooldown_active && send_getdata_callback_) {
                    // Parent sits one height below the block we're trying to connect.
                    // Staged for dispatch after mutex_ release (#241/#214).
                    // bug #4: for_backfill stays false (tip map) on purpose. This
                    // path drains received_blocks_, which holds ONLY tip-connect
                    // blocks — AssumeUTXO backfill bodies bypass it entirely (they
                    // store to flatfile and return, never entering received_blocks_).
                    // So `want-1` here is always a tip-regime (>= base) height; a
                    // pre-base parent request is unreachable from this path. If that
                    // ever changes, this must become height-aware / for_backfill.
                    StageGetdataLocked(parent_hash, want > 0 ? want - 1 : 0);  // #241
                    parent_request_times_[parent_hash] = now;
                    requested_parent = true;
                }

                g_logger.warning("[BlockDownloadScheduler] Drain blocked at height " +
                                std::to_string(want) +
                                " missing parent " + parent_hash.GetHex().substr(0, 16) +
                                "... requested_parent=" + std::to_string(requested_parent) +
                                " inflight_parent=" + std::to_string(parent_in_flight) +
                                " cooldown_active=" + std::to_string(cooldown_active));
                return connected;
            }
            case ConnectBlockResult::WAITING_PARENT:
                fetch_state->status = FetchStatus::RECEIVED;
                g_logger.debug("[BlockDownloadScheduler] Drain waiting on parent for height " +
                              std::to_string(want));
                return connected;
            case ConnectBlockResult::UNREADABLE_BODY:
                // Chainstate's second read failed after the scheduler's own
                // read succeeded. Recover in this lock domain instead of
                // re-entering ReRequestBlock from the connect callback (which
                // may have changed the captured inventory while unlocked).
                fetch_state->status = FetchStatus::MISSING;
                fetch_state->stored_pos = FilePosition();
                received_blocks_.erase(fetch_state->block_hash);
                in_flight_blocks_.erase(fetch_state->block_hash);
                expected_blocks_.erase(fetch_state->block_hash);
                g_logger.error("[BlockDownloadScheduler] Chainstate could not read stored body at height " +
                               std::to_string(want) + ": " +
                               fetch_state->block_hash.GetHex().substr(0, 16) +
                               "... reset to MISSING for re-download");
                return connected;
            case ConnectBlockResult::TEMPORARY_FAIL:
                fetch_state->status = FetchStatus::RECEIVED;
                // #371: a "temporary" failure that never clears is how a
                // latched storage error zombies the node (EU1 2026-07-04:
                // 17,979+ silent retries). Escalate once per stuck height.
                if (drain_failure_streak_.RecordFailure(want)) {
                    g_logger.error("[BlockDownloadScheduler] Drain has failed " +
                                  std::to_string(consensus::DrainFailureStreak::kEscalationThreshold) +
                                  " consecutive ticks at height " + std::to_string(want) +
                                  " — storage layer may be wedged (see issue #371); " +
                                  "check ChainDB/rocksdb logs. Retries continue.");
                } else {
                    g_logger.warning("[BlockDownloadScheduler] Drain temporary failure at height " +
                                    std::to_string(want) + ", will retry next tick");
                }
                return connected;
            case ConnectBlockResult::CONCURRENT_IN_FLIGHT: {
                // Another thread is mid-acceptance of this hash. The outcome is
                // UNKNOWN, so this must be neither of the two things the old
                // code did: it must not mark CONNECTED and advance
                // local_tip_height_ (that published a tip for a block that may
                // never connect), and it must not be recorded as a failure
                // (nothing failed, and the losing side is not at fault).
                //
                // Leave it RECEIVED so the next pass asks again, by which time
                // the winner has produced a real terminal answer.
                //
                // Deliberately NOT calling drain_failure_streak_.RecordProgress()
                // either: no progress occurred. The old DUPLICATE-as-success
                // path did call it, which is part of why the generic breaker
                // could not see a drain that was looping without advancing.
                fetch_state->status = FetchStatus::RECEIVED;

                auto& bo = concurrent_backoff_[want];
                bo.attempts = std::min<uint32_t>(bo.attempts + 1, 24);
                uint64_t delay_ms = kConcurrentBackoffBaseMs;
                for (uint32_t i = 1; i < bo.attempts && delay_ms < kConcurrentBackoffCapMs; ++i) {
                    delay_ms *= 2;
                }
                delay_ms = std::min<uint64_t>(delay_ms, kConcurrentBackoffCapMs);
                // Jitter: several racers backing off in lockstep would just
                // re-collide. Full jitter over [delay/2, delay].
                static thread_local std::mt19937 jitter_rng{std::random_device{}()};
                std::uniform_int_distribution<uint64_t> jitter(delay_ms / 2, delay_ms);
                const uint64_t sleep_ms = jitter(jitter_rng);
                bo.retry_after = std::chrono::steady_clock::now() +
                                 std::chrono::milliseconds(sleep_ms);

                g_logger.info("[BlockDownloadScheduler] Concurrent acceptance in flight at height " +
                              std::to_string(want) + " — not counted as connected or failed; "
                              "retrying in " + std::to_string(sleep_ms) + "ms (attempt " +
                              std::to_string(bo.attempts) + ")");
                return connected;
            }
            case ConnectBlockResult::INVALID:
                fetch_state->status = FetchStatus::INVALID;
                in_flight_blocks_.erase(fetch_state->block_hash);
                expected_blocks_.erase(fetch_state->block_hash);
                g_logger.error("[BlockDownloadScheduler] Drain marked invalid at height " +
                              std::to_string(want) + " hash=" +
                              fetch_state->block_hash.GetHex().substr(0, 16) + "...");
                return connected;
        }
    }

    if (connected > 0) {
        g_logger.info("[BlockDownloadScheduler] Drain: connected " +
                     std::to_string(connected) + " blocks, tip now at height " +
                     std::to_string(local_tip_height_));
    }

    return connected;
}

// ============================================================================
// Gap Recovery: Rescan from actual chainstate tip
// ============================================================================

void BlockDownloadScheduler::RescanFromActualTip(uint32_t actual_tip) {
    if (!header_chain_) return;

    // Never regress below our known local tip (chainstate may report a lower
    // height during startup while replaying blocks from RocksDB).
    if (actual_tip < local_tip_height_) {
        g_logger.debug("[BlockDownloadScheduler] RescanFromActualTip: ignoring regression " +
                      std::to_string(actual_tip) + " < local_tip " +
                      std::to_string(local_tip_height_));
        return;
    }

    // Preserve local status for blocks we already have.
    std::unordered_map<uint256, std::pair<FetchStatus, FilePosition>> preserved;
    for (const auto& fs : missing_blocks_) {
        if (fs.status == FetchStatus::RECEIVED ||
            fs.status == FetchStatus::CONNECTING ||
            fs.status == FetchStatus::CONNECTED ||
            fs.status == FetchStatus::INVALID) {
            preserved[fs.block_hash] = {fs.status, fs.stored_pos};
        }
    }

    // Update tip and rescan
    local_tip_height_ = actual_tip;
    ScanForMissingBlocks();  // Clears and rebuilds missing_blocks_ from actual_tip + 1

    // Restore preserved status
    for (auto& fs : missing_blocks_) {
        auto it = preserved.find(fs.block_hash);
        if (it != preserved.end()) {
            fs.status = it->second.first;
            fs.stored_pos = it->second.second;
        }
    }

    g_logger.info("[BlockDownloadScheduler] Rescanned from tip " +
                 std::to_string(actual_tip) + ": " +
                 std::to_string(missing_blocks_.size()) + " blocks queued, " +
                 std::to_string(preserved.size()) + " already downloaded");
}

} // namespace consensus
} // namespace dinero
