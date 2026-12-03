#pragma once

#include <cstdint>

namespace dinero {
// The preserved V5 wallet source is fixed at the Orchard activation parent.
// Keep the v6 composition bounded while allowing current phones to recover.
inline constexpr uint32_t kMaxV5ParentRecoveryBlocks = 40000;
}  // namespace dinero
