#pragma once

#include "daemon/mempool.h"
#include <limits>
#include <stdexcept>

namespace din {

// One signed public effect per transaction. Using the captured input coins
// also accounts for change and spends of unconfirmed parent outputs.
inline void addPendingAmount(int64_t& total, uint64_t amount, bool subtract) {
    if (amount > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
        throw std::runtime_error("Pending address amount out of range");
    const auto value = static_cast<int64_t>(amount);
    if ((!subtract && total > std::numeric_limits<int64_t>::max() - value) ||
        (subtract && total < std::numeric_limits<int64_t>::min() + value))
        throw std::runtime_error("Pending address total out of range");
    total += subtract ? -value : value;
}

struct PendingAddressEffect {
    int64_t net = 0;
    bool input = false;
    bool output = false;
};
template<class Matches>
PendingAddressEffect pendingEffectWhere(
    const dinero::Mempool::EntryWithInputCoins& captured, Matches matches) {
    PendingAddressEffect effect;
    const auto& body = captured.entry.tx;
    if (captured.input_coins.size() != body.Inputs().size())
        throw std::runtime_error("Pending address input inventory mismatch");
    const auto apply = [&](const dinero::consensus::UTXOEntry& coin, bool input) {
        if (!matches(coin.scriptPubKey)) return;
        if (coin.is_confidential)
            throw std::runtime_error("Pending confidential address amount unavailable");
        addPendingAmount(effect.net, coin.value.GetUna(), input);
        if (input) effect.input = true; else effect.output = true;
    };
    for (size_t i = 0; i < body.OutputCount(); ++i)
        apply(body.OutputCoin(i, captured.entry.height), false);
    for (const auto& coin : captured.input_coins) apply(coin, true);
    return effect;
}

} // namespace din
