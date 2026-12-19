#pragma once
// Light v2 (docs/design/light-v2-orchard-2026-11-30.md): read-only material a
// phone light client verifies against headers. Nothing here is trusted by the
// phone; the server only refuses to serve a state point that does not hash to
// the block's own consensus-checked DNRS commitment.
#include "common/status.h"
#include "primitives/uint256.h"
#include "storage/orchard_state.h"
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace dinero {
class ChainDB;
class BlockStorage;

struct OrchardStatePoint {
    uint32_t height = 0;
    uint256 block_hash;
    std::vector<uint8_t> coinbase;              // full serialized coinbase transaction
    std::vector<uint256> coinbase_branch;       // merkle siblings, index 0, leaf to root
    std::vector<uint8_t> preimage;              // DNORST01/02 preimage; SHA-256 == DNRS root
    uint256 root;                               // the coinbase DNRS root
};

struct OrchardRangeTransaction {
    uint32_t height = 0;
    uint256 block_hash;
    uint32_t position = 0;                      // index in the block (coinbase = 0)
    std::vector<uint8_t> raw;                   // full serialized transaction
    std::vector<uint256> branch;                // merkle siblings for `position`
};

struct OrchardRangeCursor {
    uint32_t height = 0;
    uint256 block_hash;
    uint32_t position = 0;
};

struct OrchardRangePage {
    std::vector<OrchardRangeTransaction> transactions;
    std::optional<OrchardRangeCursor> next;     // set when the page was cut
    std::optional<OrchardStatePoint> end;       // set on the last page: state at `to`
};

struct OrchardRangeLimits {
    size_t max_bytes = 1024 * 1024;             // a page always holds >= 1 transaction
};

// Orchard state after each stored block, activation or authenticated snapshot..tip, kept by
// the caller and only touched under the selected-chain lock. Refresh walks
// the per-block undo records back from the stored tip only until it reaches a
// block it already holds, so steady-state cost is one record per new block; a
// reorg drops the entries above the common ancestor. The first refresh walks
// the whole history once.
class OrchardLightHistory {
public:
    // Only the startup owner can supply a snapshot boundary. Never infer it
    // from a missing record or from unauthenticated disk metadata.
    Status Refresh(const ChainDB&, const storage::OrchardStoredState* floor = nullptr);
    const std::map<uint32_t, storage::OrchardStoredState>& ByHeight() const noexcept { return by_height_; }
    uint32_t Activation() const noexcept { return activation_; }
private:
    std::map<uint32_t, storage::OrchardStoredState> by_height_;
    uint32_t activation_ = UINT32_MAX;
    bool from_snapshot_ = false;
};
// Undo records read by every OrchardLightHistory::Refresh (cost test only).
uint64_t OrchardLightUndoReads() noexcept;

// Merkle siblings for leaf `index` in the tree ComputeTransactionMerkleRoot
// builds (odd layers duplicate their last node).
std::vector<uint256> ComputeTransactionMerkleBranch(std::vector<uint256> leaves, size_t index);
uint256 FoldTransactionMerkleBranch(uint256 leaf, size_t index, const std::vector<uint256>& branch);

// Caller holds the selected-chain (activation) lock for the whole call and
// keeps Params fixed. `hash` must be the active-chain block at `height`,
// at or above Orchard activation and at or below the stored Orchard tip.
// NotFound: outside that range. Unavailable/Corruption: the rebuilt preimage
// does not match the coinbase DNRS, or stored history is missing. Never a guess.
StatusOr<OrchardStatePoint> ReadOrchardStatePointUnderLock(
    const ChainDB&, const BlockStorage*, OrchardLightHistory&, const uint256& hash, uint32_t height,
    const storage::OrchardStoredState* floor = nullptr);

// One page of Orchard transactions in blocks cursor.height..to_height on the
// active chain ending at `to_hash`, starting at cursor.position in the cursor
// block. Invalid: cursor below activation or above `to`. NotFound: `to_hash`
// or the cursor block is not on the stored Orchard chain (chain_mismatch).
// The last page carries the state point at `to`. History below a snapshot
// is unavailable, never an empty or truncated successful scan.
StatusOr<OrchardRangePage> ReadOrchardRangePageUnderLock(
    const ChainDB&, const BlockStorage*, OrchardLightHistory&, const uint256& to_hash, uint32_t to_height,
    const OrchardRangeCursor& cursor, const OrchardRangeLimits& limits = {},
    const storage::OrchardStoredState* floor = nullptr);
} // namespace dinero
