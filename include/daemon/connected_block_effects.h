#pragma once

#include "consensus/outpoint.h"
#include <array>
#include <vector>

namespace dinero {

// Mempool conflict identities of an already validated block. This type does
// not assert that a parsed body has passed consensus checks.
struct ConnectedBlockEffects {
    std::vector<uint256> confirmed_txids;
    std::vector<OutPoint> spent_transparent_inputs;
    // All Orchard-family action nullifiers, including migration exits.
    std::vector<std::array<uint8_t, 32>> orchard_nullifiers;
};

} // namespace dinero
