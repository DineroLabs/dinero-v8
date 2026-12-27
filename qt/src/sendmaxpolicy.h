#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

// What "Max" on the Send page offers: all coins that can be sent now, less the
// fee of one payment that takes them all. The size is the node's own estimate
// (CoinSelector::EstimateTransactionSize), with the two outputs that its coin
// selection always asks for. Free of Qt, so a node test compares the two.
namespace SendMaxPolicy {
struct Coins {
    int64_t totalUna = 0;
    size_t count = 0;
    size_t quantumSafe = 0; // How many of them are P2MR coins, with a much larger signature.
};
// The rate is the one of the payment, in una/vB. Zero: the node will choose it.
inline int64_t amountUna(const Coins& coins, double feeRate) {
    if (coins.count == 0) return 0;
    const size_t base = 10 + coins.count * 41 + 2 * 43;
    const size_t witness = 2 + (coins.count - coins.quantumSafe) * 66 + coins.quantumSafe * 5274;
    const auto size = static_cast<int64_t>((base * 4 + witness + 3) / 4);
    const double rate = std::isfinite(feeRate) && feeRate > 0.0 ? std::ceil(std::max(1.0, feeRate)) : 4.0;
    const double fee = static_cast<double>(size) * rate;
    return fee < static_cast<double>(coins.totalUna) ? coins.totalUna - static_cast<int64_t>(fee) : 0;
}
} // namespace SendMaxPolicy
