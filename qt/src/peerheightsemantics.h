// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license.
#pragma once

#include <algorithm>
#include <functional>
#include <vector>

namespace dinero::qt {

// P2P telemetry cannot prove a remote node's active validated tip. Keep block
// and header observations separate so header progress cannot masquerade as
// remote block validation in the UI.
inline int peerBlocksSeen(int start_height, int synced_blocks) {
    return std::max(start_height, synced_blocks);
}

inline int peerHeadersSeen(int start_height, int synced_headers, int best_known) {
    return std::max({start_height, synced_headers, best_known});
}

// A peer reports its height with its pings, so it is always a few blocks late.
// More than this is a peer that does not keep up.
inline constexpr int kPeerBehindBlocks = 12;

// The last block that at least half of the peers have, or -1. One peer that
// names a height nobody else has does not change it. A light wallet names none.
inline int heightMostPeersHave(std::vector<int> heights) {
    std::erase_if(heights, [](int height) { return height <= 0; });
    if (heights.empty()) return -1;
    std::sort(heights.begin(), heights.end(), std::greater<>());
    return heights[heights.size() / 2];
}

} // namespace dinero::qt
