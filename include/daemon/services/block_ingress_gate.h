#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dinero {

// Gives one handler ownership of a block payload at a time.  A peer can send
// the same block repeatedly (or several peers can announce it together), but
// chainstate/scheduler ingestion is not an idempotent concurrent operation.
// The key is the canonical 128-byte Dinero header (which commits to the body),
// bounded independently of block size. Short malformed payloads use all bytes.
// Different blocks remain parallel.
class BlockIngressGate {
public:
    class Lease {
    public:
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;

        Lease(Lease&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr)),
              key_(std::move(other.key_)) {}

        Lease& operator=(Lease&& other) noexcept {
            if (this != &other) {
                release();
                owner_ = std::exchange(other.owner_, nullptr);
                key_ = std::move(other.key_);
            }
            return *this;
        }

        ~Lease() { release(); }

    private:
        friend class BlockIngressGate;
        Lease(BlockIngressGate* owner, std::string key)
            : owner_(owner), key_(std::move(key)) {}

        void release() noexcept {
            if (!owner_) return;
            std::lock_guard<std::mutex> lock(owner_->mutex_);
            owner_->active_.erase(key_);
            owner_ = nullptr;
        }

        BlockIngressGate* owner_{nullptr};
        std::string key_;
    };

    std::optional<Lease> try_enter(const std::vector<uint8_t>& payload) {
        constexpr size_t kHeaderBytes = 128;
        std::string key;
        if (!payload.empty()) {
            key.assign(reinterpret_cast<const char*>(payload.data()),
                       std::min(payload.size(), kHeaderBytes));
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_.insert(key).second) return std::nullopt;
        return Lease(this, std::move(key));
    }

    size_t active() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return active_.size();
    }

private:
    mutable std::mutex mutex_;
    std::unordered_set<std::string> active_;
};

}  // namespace dinero
