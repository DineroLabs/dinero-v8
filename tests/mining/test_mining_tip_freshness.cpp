// Tip-freshness rules for handing out mining work. Header-only, links nothing.
#include "mining/mining_tip_freshness.h"

#include <cstdio>

using dinero::mining::EvaluateTipFreshness;
using dinero::mining::TipFreshness;
using dinero::mining::TipFreshnessInputs;

namespace {
int g_failures = 0;
const char* Name(TipFreshness f) {
    switch (f) {
        case TipFreshness::Fresh: return "fresh";
        case TipFreshness::BehindPeerTip: return "behind_peer_tip";
        case TipFreshness::BehindDuringContinuity: return "behind_during_continuity";
    }
    return "?";
}
void Expect(const char* row, const TipFreshnessInputs& in, TipFreshness expected) {
    const auto got = EvaluateTipFreshness(in);
    if (got == expected) {
        std::printf("  ok   %-58s -> %s\n", row, Name(got));
        return;
    }
    std::fprintf(stderr, "  FAIL %-58s -> %s expected=%s\n", row, Name(got), Name(expected));
    ++g_failures;
}
TipFreshnessInputs In(int64_t local, int64_t network, bool continuity, int64_t lag = 10) {
    TipFreshnessInputs in;
    in.local_height = local;
    in.best_known_network_height = network;
    in.serving_active_tip_continuity = continuity;
    in.max_tip_lag = lag;
    return in;
}
}  // namespace

int main() {
    std::printf("Mining tip freshness\n");
    Expect("converged tip", In(100, 100, false), TipFreshness::Fresh);
    Expect("unknown network height", In(100, 0, false), TipFreshness::Fresh);
    Expect("behind within lag", In(100, 110, false), TipFreshness::Fresh);
    Expect("behind beyond lag", In(100, 111, false), TipFreshness::BehindPeerTip);
    Expect("continuity, network one block ahead (header race)", In(100, 101, true), TipFreshness::Fresh);
    // A node serving continuity work on its own tip while the network is two
    // or more blocks ahead can only produce orphans: pause instead.
    Expect("continuity, network two blocks ahead", In(100, 102, true), TipFreshness::BehindDuringContinuity);
    Expect("continuity, network far ahead", In(100, 140, true), TipFreshness::BehindDuringContinuity);
    {
        // Best header known locally counts even when no peer height is known.
        auto in = In(100, 0, true);in.best_header_height = 103;
        Expect("continuity, only best header known, three ahead", in, TipFreshness::BehindDuringContinuity);
        in.best_header_height = 101;
        Expect("continuity, only best header known, one ahead", in, TipFreshness::Fresh);
    }
    {
        auto in = In(100, 104, true);in.max_continuity_lag = 5;
        Expect("continuity lag is configurable", in, TipFreshness::Fresh);
    }
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("all passed\n");
    return 0;
}
