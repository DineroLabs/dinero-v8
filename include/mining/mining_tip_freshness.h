#pragma once

#include <cstdint>

namespace dinero::mining {

// Whether a node's validated tip is fresh enough to hand out mining work,
// given what it knows about the network. Pure; no service state.
enum class TipFreshness {
    Fresh,
    BehindPeerTip,  // further behind than max_tip_lag
};

struct TipFreshnessInputs {
    int64_t local_height = 0;               // validated active tip
    int64_t best_known_network_height = 0;  // max(estimate, peer best)
    bool serving_active_tip_continuity = false;
    int64_t max_tip_lag = 0;
};

inline TipFreshness EvaluateTipFreshness(const TipFreshnessInputs& in) {
    if (in.serving_active_tip_continuity || in.best_known_network_height <= 0) return TipFreshness::Fresh;
    if (in.best_known_network_height > in.local_height + in.max_tip_lag) return TipFreshness::BehindPeerTip;
    return TipFreshness::Fresh;
}

}  // namespace dinero::mining
