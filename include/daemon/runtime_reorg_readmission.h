#pragma once
#include "daemon/runtime_outbox_cursor.h"
#include <cstddef>
#include <optional>
#include <vector>
#include "daemon/mempool_transaction.h"
#include "daemon/interfaces/ingress_types.h"

namespace dinero {
// A report about one retained intent at one checked canonical head. Neither
// this cursor nor any successful admission is a durable consumer checkpoint.
struct RuntimeReorgReadmission {
    std::optional<RuntimeOutboxCursor> intent;
    RuntimeOutboxCursor observed_head;
    size_t planned_disconnects = 0;
    size_t matched_disconnects = 0;
    // Selected tip above the highest block of the plan that was to be undone.
    uint32_t blocks_above_plan = 0;
    // Mining rewards of the blocks it undid that are not on the chain now.
    std::vector<uint256> dropped_rewards;
    // Payments of those blocks that no block can take any more: another one
    // spent their coin or note, or the tree root that they prove a note from is
    // gone with the replaced blocks. Named only once the plan and that other
    // payment are as deep as the caller asked for.
    std::vector<uint256> lost_payments;
    // Such another payment is not that deep yet. Read this plan again.
    bool undecided = false;
    struct Entry {
        MempoolTransaction body;
        TxAcceptResult result;
        bool present_after_attempt = false;
    };
    // Parent blocks first, original transaction order within each block.
    std::vector<Entry> entries;
};
} // namespace dinero
