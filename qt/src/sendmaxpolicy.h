#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

// What "Max" on the Send page offers: the coins that can be sent now, less the
// fee of one payment that takes them all. A coin that is worth less than the fee
// for its own bytes stays where it is. When the coins are too many for one
// payment, it is those that fit and leave the most. Sizes and choice are the
// node's own (CoinSelector), with the two outputs that its coin selection always
// asks for. Free of Qt, so a node test compares the two.
namespace SendMaxPolicy {
struct Coins {
    std::vector<int64_t> taproot;
    std::vector<int64_t> quantumSafe; // P2MR coins, with a much larger signature.
};
struct Offer {
    int64_t una = 0;
    bool all = true; // False: one payment cannot take all coins that are worth their fee.
};
// The rate is the one of the payment, in una/vB. Zero: the node will choose it.
inline Offer offer(Coins coins, double feeRate) {
    constexpr size_t kPaymentBytes = 99000, kOutputs = 2 * 43;
    const auto fits = [](size_t taproot, size_t safe) {
        return 16 + kOutputs + taproot * (41 + 66) + safe * (41 + 5274) <= kPaymentBytes;
    };
    const double rate = std::isfinite(feeRate) && feeRate > 0.0 ? std::ceil(std::max(1.0, feeRate)) : 4.0;
    // What a coin adds after the fee for its own bytes, in quarters of a una.
    const auto net = [rate](int64_t value, int witness) {
        return static_cast<double>(value) * 4 - (41 * 4 + witness) * rate;
    };
    const auto keepUseful = [&net](std::vector<int64_t>& values, int witness) {
        values.erase(std::remove_if(values.begin(), values.end(),
                                    [&](int64_t value) { return net(value, witness) <= 0; }), values.end());
        std::sort(values.begin(), values.end(), std::greater<>());
    };
    keepUseful(coins.taproot, 66);
    keepUseful(coins.quantumSafe, 5274);
    double taprootNet = 0, safeNet = 0, best = 0;
    size_t count = 0, taproot = 0, safe = 0;
    while (count < coins.taproot.size() && fits(count + 1, 0)) taprootNet += net(coins.taproot[count++], 66);
    // A quantum-safe coin takes the room of about 50 others: try every number of them.
    for (size_t n = 0; n <= coins.quantumSafe.size(); ++n) {
        if (n > 0) safeNet += net(coins.quantumSafe[n - 1], 5274);
        while (count > 0 && !fits(count, n)) taprootNet -= net(coins.taproot[--count], 66);
        if (!fits(count, n)) break;
        if (taprootNet + safeNet > best) {
            best = taprootNet + safeNet;
            taproot = count;
            safe = n;
        }
    }
    int64_t total = 0;
    for (size_t n = 0; n < taproot; ++n) total += coins.taproot[n];
    for (size_t n = 0; n < safe; ++n) total += coins.quantumSafe[n];
    const size_t base = 10 + (taproot + safe > 252 ? 2 : 0) + (taproot + safe) * 41 + kOutputs;
    const size_t witness = 2 + taproot * 66 + safe * 5274;
    const auto size = static_cast<int64_t>((base * 4 + witness + 3) / 4);
    const double fee = static_cast<double>(size) * rate;
    return {fee < static_cast<double>(total) ? total - static_cast<int64_t>(fee) : 0,
            taproot == coins.taproot.size() && safe == coins.quantumSafe.size()};
}
} // namespace SendMaxPolicy
