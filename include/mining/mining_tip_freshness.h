#pragma once

#include <algorithm>
#include <cstdint>

namespace dinero::mining {

// Whether a node's validated tip is fresh enough to hand out mining work,
// given what it knows about the network. Pure; no service state.
enum class TipFreshness {
    Fresh,
    BehindPeerTip,           // further behind than max_tip_lag
    BehindDuringContinuity,  // continuity work while the network is out of reach
};

struct TipFreshnessInputs {
    int64_t local_height = 0;               // validated active tip
    int64_t best_known_network_height = 0;  // max(estimate, peer best)
    int64_t best_header_height = 0;         // best header known locally (0 = unknown)
    bool serving_active_tip_continuity = false;
    int64_t max_tip_lag = 0;
    // Continuity work rooted at the validated tip can still win only while the
    // network is at most this many blocks ahead (a one-block header race).
    // Further behind, every block found is an orphan, so mining pauses until
    // the node catches up.
    int64_t max_continuity_lag = 1;
};

inline TipFreshness EvaluateTipFreshness(const TipFreshnessInputs& in) {
    if (in.serving_active_tip_continuity) {
        const int64_t ahead = std::max(in.best_known_network_height, in.best_header_height);
        if (ahead > in.local_height + std::max<int64_t>(in.max_continuity_lag, 0))
            return TipFreshness::BehindDuringContinuity;
        return TipFreshness::Fresh;
    }
    if (in.best_known_network_height <= 0) return TipFreshness::Fresh;
    if (in.best_known_network_height > in.local_height + in.max_tip_lag) return TipFreshness::BehindPeerTip;
    return TipFreshness::Fresh;
}

}  // namespace dinero::mining
