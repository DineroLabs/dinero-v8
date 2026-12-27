#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

// What "Max" on the Send page offers: the coins that can be sent now, less the
// fee of one payment that takes them all. When they are too many for one
// payment, it is the coins with the highest total that fit. Sizes and choice
// are the node's own (CoinSelector), with the two outputs that its coin
// selection always asks for. Free of Qt, so a node test compares the two.
namespace SendMaxPolicy {
struct Coins {
    std::vector<int64_t> taproot;
    std::vector<int64_t> quantumSafe; // P2MR coins, with a much larger signature.
};
struct Offer {
    int64_t una = 0;
    bool all = true; // False: one payment cannot take all coins.
};
// The rate is the one of the payment, in una/vB. Zero: the node will choose it.
inline Offer offer(Coins coins, double feeRate) {
    constexpr size_t kPaymentBytes = 99000, kOutputs = 2 * 43;
    const auto fits = [](size_t taproot, size_t safe) {
        return 16 + kOutputs + taproot * (41 + 66) + safe * (41 + 5274) <= kPaymentBytes;
    };
    std::sort(coins.taproot.begin(), coins.taproot.end(), std::greater<>());
    std::sort(coins.quantumSafe.begin(), coins.quantumSafe.end(), std::greater<>());
    int64_t taprootTotal = 0, safeTotal = 0, total = 0;
    size_t count = 0, taproot = 0, safe = 0;
    while (count < coins.taproot.size() && fits(count + 1, 0)) taprootTotal += coins.taproot[count++];
    // A quantum-safe coin takes the room of about 50 others: try every number of them.
    for (size_t n = 0; n <= coins.quantumSafe.size(); ++n) {
        if (n > 0) safeTotal += coins.quantumSafe[n - 1];
        while (count > 0 && !fits(count, n)) taprootTotal -= coins.taproot[--count];
        if (!fits(count, n)) break;
        if (taprootTotal + safeTotal > total) {
            total = taprootTotal + safeTotal;
            taproot = count;
            safe = n;
        }
    }
    const size_t base = 10 + (taproot + safe > 252 ? 2 : 0) + (taproot + safe) * 41 + kOutputs;
    const size_t witness = 2 + taproot * 66 + safe * 5274;
    const auto size = static_cast<int64_t>((base * 4 + witness + 3) / 4);
    const double rate = std::isfinite(feeRate) && feeRate > 0.0 ? std::ceil(std::max(1.0, feeRate)) : 4.0;
    const double fee = static_cast<double>(size) * rate;
    return {fee < static_cast<double>(total) ? total - static_cast<int64_t>(fee) : 0,
            taproot == coins.taproot.size() && safe == coins.quantumSafe.size()};
}
} // namespace SendMaxPolicy
