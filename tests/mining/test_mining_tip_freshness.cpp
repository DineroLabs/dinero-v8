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
    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("all passed\n");
    return 0;
}
