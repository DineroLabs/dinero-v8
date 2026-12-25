// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// blockchain.reindextx reads every stored block. One rebuild covers the whole
// index, so a second one at the same time only adds load. Whoever holds the
// slot may rebuild; it is given back when the object goes away.
#pragma once

#include <atomic>

namespace dinero::rpc {

class TxIndexRebuildSlot {
public:
    TxIndexRebuildSlot() : acquired_(!Busy().exchange(true)) {}
    ~TxIndexRebuildSlot() { if (acquired_) Busy().store(false); }
    TxIndexRebuildSlot(const TxIndexRebuildSlot&) = delete;
    TxIndexRebuildSlot& operator=(const TxIndexRebuildSlot&) = delete;
    bool Acquired() const { return acquired_; }

private:
    static std::atomic<bool>& Busy() {
        static std::atomic<bool> busy{false};
        return busy;
    }
    const bool acquired_;
};

}  // namespace dinero::rpc
