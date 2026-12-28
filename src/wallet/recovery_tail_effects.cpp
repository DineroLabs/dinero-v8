#include "wallet/recovery_tail_effects.h"
#include "primitives/orchard_block_reader.h"
#include <stdexcept>
#include <string>

namespace dinero {
namespace {
// The event walk may traverse reorg churn that nets away. The selected tail
// itself shares the v6 activation-parent bound with chainstate recovery.
constexpr size_t kMaxTailBlocks = kMaxV5ParentRecoveryBlocks;
constexpr uint64_t kMaxTailEvents = 65536;
constexpr size_t kMaxTailOutputs = size_t(1) << 21;
constexpr size_t kMaxTailSpends = size_t(1) << 21;
constexpr size_t kMaxTailScriptBytes = 10000;
constexpr size_t kMaxTailMaterial = size_t(256) * 1024 * 1024;

[[noreturn]] void FailTail(const char* what) {
    throw std::runtime_error(std::string("Recovery tail ") + what);
}
}  // namespace

RecoveryTailBlock ReadTailBlockEffects(uint32_t height, const OrchardBlockCandidate& body) {
    const auto& header = body.Header();
    RecoveryTailBlock block;
    block.hash = header.GetHash();
    block.parent = header.prev_block_hash;
    block.height = height;
    block.timestamp = header.timestamp;
    const auto& transactions = body.Transactions();
    if (transactions.empty()) FailTail("block body empty");
    const auto output = [](RecoveryTailTransaction& effect, uint64_t value, const std::vector<uint8_t>& script,
                           bool confidential) {
        if (script.size() > kMaxTailScriptBytes) FailTail("output inventory over capacity");
        effect.outputs.push_back({value, script, confidential});
    };
    for (size_t index = 0; index < transactions.size(); ++index) {
        const auto& tx = transactions[index];
        RecoveryTailTransaction effect;
        effect.txid = tx.GetTxid();
        if (tx.IsOrchard()) {
            if (index == 0) FailTail("coinbase must be historical");
            for (const auto& input : tx.Orchard().Inputs()) {
                uint256 hash;
                std::copy(input.txid_wire.begin(), input.txid_wire.end(), hash.begin());
                effect.spends.emplace_back(TxId(hash), input.output_index);
            }
            for (const auto& coin : tx.Orchard().Outputs())
                output(effect, coin.amount_una, coin.script_pub_key, false);
        } else {
            const auto& historical = tx.Historical();
            if ((index == 0) != historical.IsCoinbase()) FailTail("coinbase position invalid");
            if (!historical.IsCoinbase())
                for (const auto& input : historical.vin)
                    effect.spends.emplace_back(input.prevout.txid, input.prevout.vout);
            for (const auto& coin : historical.vout)
                output(effect, coin.value.GetUna(), coin.scriptPubKey, coin.is_confidential);
        }
        block.transactions.push_back(std::move(effect));
    }
    return block;
}

RecoveryTailEffects ReadRecoveryTailEffects(const RuntimeAccountReplay& replay) {
    const auto facts = replay.Profile();
    const auto origin = replay.ActivationOrigin().checkpoint;
    if (!facts.activation_height || uint64_t(origin.height) + 1 != facts.activation_height)
        FailTail("requires the activation parent as base");
    RecoveryTailEffects result;
    result.base_height = origin.height;
    result.base_hash = origin.block_hash;
    size_t outputs = 0, spends = 0, material = 0;
    const auto top_hash = [&] { return result.blocks.empty() ? result.base_hash : result.blocks.back().hash; };
    const auto top_height = [&] { return result.blocks.empty() ? result.base_height : result.blocks.back().height; };
    const auto extract = [&](uint32_t height, const OrchardBlockCandidate& body) {
        if (result.blocks.size() >= kMaxTailBlocks) FailTail("window over capacity");
        if (body.WireBytes().size() > kMaxTailMaterial - material) FailTail("material over capacity");
        material += body.WireBytes().size();
        auto block = ReadTailBlockEffects(height, body);
        for (const auto& tx : block.transactions) {
            if (tx.spends.size() > kMaxTailSpends - spends) FailTail("spend inventory over capacity");
            if (tx.outputs.size() > kMaxTailOutputs - outputs) FailTail("output inventory over capacity");
            spends += tx.spends.size(); outputs += tx.outputs.size();
        }
        result.blocks.push_back(std::move(block));
    };
    // Verified activation prefix (late-v6 composition); absent, the walk is
    // empty because ActivationPrefixHeight() reports the activation parent.
    const auto prefix_end = replay.ActivationPrefixHeight();
    for (uint32_t height = facts.activation_height; height <= prefix_end; ++height) {
        const auto step = replay.PrefixStep(height);  // refuses absent prefix material
        if (!step.block || step.context.height != height || step.context.parent_hash != top_hash() ||
            step.block->Header().GetHash() != step.context.block_hash ||
            step.block->Header().prev_block_hash != step.context.parent_hash)
            FailTail("prefix linkage invalid");
        extract(height, *step.block);
    }
    const auto head = replay.Head();
    if (head.sequence > kMaxTailEvents) FailTail("event walk over capacity");
    for (uint64_t sequence = 1; sequence <= head.sequence; ++sequence) {
        const auto event = replay.Event(sequence);
        if (!event || event->cursor.sequence != sequence) FailTail("event sequence invalid");
        const auto& context = event->context;
        if (event->direction == RuntimeBlockDirection::Connect) {
            const auto block = replay.Block(sequence);
            if (!block || uint64_t(context.height) != uint64_t(top_height()) + 1 ||
                context.parent_hash != top_hash() || block->Header().GetHash() != context.block_hash ||
                block->Header().prev_block_hash != context.parent_hash)
                FailTail("connect linkage invalid");
            extract(context.height, *block);
        } else if (event->direction == RuntimeBlockDirection::Disconnect) {
            if (result.blocks.empty()) FailTail("disconnect below the recovery base");
            if (context.block_hash != result.blocks.back().hash || context.height != result.blocks.back().height)
                FailTail("disconnect order invalid");
            result.blocks.pop_back();
        } else {
            FailTail("event direction unsupported");
        }
    }
    const auto tip = replay.Point(head).checkpoint;
    if (tip.height != top_height() || tip.block_hash != top_hash()) FailTail("selected head mismatch");
    return result;
}
}  // namespace dinero
