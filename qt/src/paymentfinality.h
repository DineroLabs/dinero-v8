#pragma once

#include <QtGlobal>
#include <cmath>
#include <optional>

// How many confirmations make a payment final. A larger amount waits for more
// blocks, as in the DineroDPI phone apps:
//   up to 10 DIN 1, up to 50 DIN 2, up to 100 DIN 3, up to 1,000 DIN 4, above 5.
namespace PaymentFinality {
constexpr qint64 kDin = 100'000'000;
constexpr int kMostConfirmations = 5;
// A block can still be replaced after a payment is final: it is watched on.
constexpr int kWatchedBlocks = 10;
// Block rewards keep their own number: a fresh block is what gets replaced.
constexpr int kRewardConfirmations = 6;

// An amount that is not known waits as long as the largest.
constexpr int confirmationsNeeded(std::optional<qint64> amountUna) {
    if (!amountUna) return kMostConfirmations;
    const qint64 una = *amountUna;
    return una <= 10 * kDin ? 1 : una <= 50 * kDin ? 2 : una <= 100 * kDin ? 3 : una <= 1'000 * kDin ? 4 : kMostConfirmations;
}

// The same for an amount from the wallet's lists. What was sent is negative
// there and includes the network fee, which must not lift 10 DIN above 10. The
// lists don't say how much the fee was: 0.0000015 DIN as a rule, and below this
// room even for a payment put together from 1,000 coins.
inline int confirmationsNeededForListed(double din) {
    constexpr qint64 kFeeRoom = kDin / 1'000;
    const qint64 una = std::llround(std::abs(din) * double(kDin));
    return confirmationsNeeded(din < 0 ? una - kFeeRoom : una);
}
}  // namespace PaymentFinality
