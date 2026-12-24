#pragma once

#include "primitives/uint256.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>

namespace dinero {

// Why an Orchard block could not be proved.
//   Invalid      the block breaks a rule. Everything that was judged is bound
//                to its header, and the parent state was authenticated, so no
//                other copy of the block can do better.
//   DamagedCopy  this copy cannot be proved because of bytes that the block
//                hash does not cover, first of all the appended proof. This
//                says nothing about the block: another copy may be good.
//   Local        this node could not finish the check (storage, memory,
//                shutdown, clock). Says nothing about the block or the copy.
enum class OrchardRefusal { Local, Invalid, DamagedCopy };

struct OrchardBlockRefusal {
    uint256 hash;
    uint32_t height = 0;
    OrchardRefusal kind = OrchardRefusal::Local;
};

// What a node remembers about Orchard blocks it could not connect. All of it
// lives in memory only and is rebuilt by checking again after a restart.
//
// Refused blocks are deliberately NOT written to the database. The Orchard
// path proves a block before it changes any chain state, so nothing on disk
// depends on the verdict, and a node that is upgraded late must be able to
// judge the same block again under its new rules without an operator command.
//
// Damaged copies are something else: the proof appended to an Orchard block is
// not covered by the block hash, so a peer can deliver a valid block with an
// unusable copy of it. That says nothing about the block. The copy is thrown
// away and the peer that sent it is not listened to again for THIS block for a
// while, so that it cannot keep replacing good copies with bad ones.
//
// The mutex is a leaf lock: it is held only for one operation.
class OrchardRefusedBlocks {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::minutes kSenderPause{2};
    static constexpr size_t kMaximumRecords = 4096;

    // True when the block was not refused before.
    bool Refuse(const uint256& hash) {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool added = refused_.insert(hash).second;
        if (added) ++refusals_;
        return added;
    }
    // How often a block was newly refused; never goes down.
    uint64_t Refusals() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return refusals_;
    }
    // True when the block had been refused. Used by reconsiderblock.
    bool Forget(const uint256& hash) {
        std::lock_guard<std::mutex> lock(mutex_);
        return refused_.erase(hash) != 0;
    }
    bool IsRefused(const uint256& hash) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return refused_.contains(hash);
    }
    bool Any() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return !refused_.empty();
    }

    // The block was checked without the peer's proof and found sound, as far as
    // that is possible: its state commitment is checked when it is connected.
    // Further damaged copies of it then need no second expensive check.
    void RememberSound(const uint256& hash) {
        std::lock_guard<std::mutex> lock(mutex_);
        Bound(sound_);
        sound_.insert(hash);
    }
    bool IsKnownSound(const uint256& hash) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return sound_.contains(hash);
    }

    // `copy` identifies the exact bytes, not the block: two copies of the same
    // block have the same block hash and different copy digests.
    void RecordSender(const std::string& peer, const uint256& copy) {
        std::lock_guard<std::mutex> lock(mutex_);
        Bound(senders_);
        senders_.insert_or_assign(copy, peer);
    }
    void RecordDamagedCopy(const uint256& hash, const uint256& copy, Clock::time_point now) {
        std::lock_guard<std::mutex> lock(mutex_);
        Bound(damaged_copies_);
        damaged_copies_.insert(copy);
        const auto sender = senders_.find(copy);
        if (sender != senders_.end()) Pause(sender->second, hash, now);
    }
    // Should this delivery be ignored? A peer that repeats a copy already
    // known to be damaged is paused as well.
    bool IgnoresDelivery(const std::string& peer, const uint256& hash, const uint256& copy,
                         Clock::time_point now) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (damaged_copies_.contains(copy)) {
            Pause(peer, hash, now);
            return true;
        }
        const auto paused = paused_.find({hash, peer});
        if (paused == paused_.end()) return false;
        if (now < paused->second) return true;
        paused_.erase(paused);
        return false;
    }

private:
    void Pause(const std::string& peer, const uint256& hash, Clock::time_point now) {
        if (paused_.size() >= kMaximumRecords)
            std::erase_if(paused_, [&](const auto& entry) { return entry.second <= now; });
        Bound(paused_);
        paused_.insert_or_assign({hash, peer}, now + kSenderPause);
    }
    // Bounded memory. Forgetting only costs a repeated check.
    template <class Container>
    static void Bound(Container& container) {
        if (container.size() >= kMaximumRecords) container.clear();
    }

    mutable std::mutex mutex_;
    std::unordered_set<uint256> refused_;
    uint64_t refusals_ = 0;
    std::unordered_set<uint256> sound_;
    std::unordered_set<uint256> damaged_copies_;
    std::map<uint256, std::string> senders_;
    std::map<std::pair<uint256, std::string>, Clock::time_point> paused_;
};

} // namespace dinero
