#include "wallet/swap/din_watcher.h"

#include "bech32/bech32.hpp"
#include "primitives/hash_domains.h"
#include "primitives/transaction.h"
#ifdef DINERO_HAS_ORCHARD_SWAP_READER
#include "primitives/transaction_reader.h"
#endif

#include <algorithm>
#include <vector>

namespace dinero::swap {
namespace {

constexpr size_t kBlockHeaderSize = 128;
constexpr size_t kReorgWindow = 288;  // blocks whose hashes are remembered to find a fork point

std::optional<std::vector<uint8_t>> FromHex(const std::string& h) {
    if (h.size() % 2) return std::nullopt;
    std::vector<uint8_t> out;
    out.reserve(h.size() / 2);
    for (size_t i = 0; i < h.size(); i += 2) {
        auto nib = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int hi = nib(h[i]), lo = nib(h[i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out.push_back(static_cast<uint8_t>(hi << 4 | lo));
    }
    return out;
}

uint64_t ReadCompact(const std::vector<uint8_t>& b, size_t& pos, bool& ok) {
    auto le = [&](int n) {
        uint64_t v = 0;
        if (pos + n > b.size()) { ok = false; return v; }
        for (int i = 0; i < n; ++i) v |= uint64_t(b[pos + i]) << (8 * i);
        pos += n;
        return v;
    };
    const uint64_t first = le(1);
    if (!ok || first < 0xfd) return first;
    return le(first == 0xfd ? 2 : first == 0xfe ? 4 : 8);
}

struct BlockTransaction {
    TxId txid;
    Transaction tx;  // of a private payment: its transparent inputs and outputs only
};

// Reads the first transaction of these bytes; returns its size, 0 if it cannot be read.
size_t ReadTransaction(const uint8_t* data, size_t size, BlockTransaction& out) {
#ifdef DINERO_HAS_ORCHARD_SWAP_READER
    if (TransactionSerializer::HasOrchardEnvelopeMarker(data, size)) {
        try {
            const auto [parsed, consumed] =
                ParsedTransaction::DecodePrefix({data, size}, TransactionReadMode::StagedOrchard);
            out.txid = parsed.GetTxid();
            for (const auto& from : parsed.Orchard().Inputs()) {
                TxInput in;
                uint256 txid;
                std::copy(from.txid_wire.begin(), from.txid_wire.end(), txid.begin());
                in.prevout = TxOutPoint(TxId(txid), from.output_index);
                in.sequence = from.sequence;
                in.witness = from.witness;
                out.tx.vin.push_back(std::move(in));
            }
            for (const auto& to : parsed.Orchard().Outputs())
                out.tx.vout.emplace_back(AmountUna::Una(to.amount_una), to.script_pub_key);
            return consumed;
        } catch (const std::exception&) {
            return 0;
        }
    }
#endif
    size_t consumed = 0;
    if (!TransactionSerializer::Deserialize(out.tx, std::vector<uint8_t>(data, data + size), consumed)) return 0;
    out.txid = TxId::Compute(out.tx);
    return consumed;
}

// Transactions of a raw block: 128-byte header, compact count, transactions,
// then the optional Utreexo section.
std::optional<std::vector<BlockTransaction>> ParseBlockTransactions(const std::vector<uint8_t>& block) {
    if (block.size() < kBlockHeaderSize + 1) return std::nullopt;
    size_t pos = kBlockHeaderSize;
    bool ok = true;
    const uint64_t count = ReadCompact(block, pos, ok);
    if (!ok || count == 0 || count > 100'000) return std::nullopt;
    std::vector<BlockTransaction> txs;
    for (uint64_t i = 0; i < count; ++i) {
        BlockTransaction tx;
        const size_t consumed = ReadTransaction(block.data() + pos, block.size() - pos, tx);
        if (consumed == 0) return std::nullopt;
        pos += consumed;
        txs.push_back(std::move(tx));
    }
    // Trailing Utreexo section (Block::Serialize): 0x00 = none, 0x01 = data follows.
    if (pos == block.size()) return txs;
    if (block[pos] == 0x00 && pos + 1 == block.size()) return txs;
    if (block[pos] == 0x01) return txs;
    return std::nullopt;
}

}  // namespace

std::string DinHtlcAddress(const DinHtlcOutput& htlc, const std::string& hrp) {
    return bech32::Encode(hrp, 1, std::vector<uint8_t>(htlc.output_key.begin(), htlc.output_key.end()),
                          bech32::Encoding::BECH32M);
}

DinWatcher::DinWatcher(DinRpc rpc, DinWatchTarget target)
    : rpc_(std::move(rpc)), target_(std::move(target)), htlc_(BuildDinHtlc(target_.terms)) {
    // Never the genesis block: it cannot hold an HTLC, and regtest's canonical
    // genesis is in a format the swap block parser does not read.
    target_.scan_from_height = std::max<uint32_t>(target_.scan_from_height, 1);
    next_height_ = target_.scan_from_height;
}

DinWatcher::DinWatcher(DinRpc rpc, DinHtlcTerms terms, std::string /*hrp*/)
    : DinWatcher(std::move(rpc), DinWatchTarget{terms, 0, 0, ""}) {}

// Blocks are scanned once each, from the swap's start height: no address
// index is needed (an AssumeUTXO node has none, and getaddresshistory only
// returns the newest entries, which spam could fill). A reorg rewinds to the
// fork point (a deeper one than the remembered window: to the start); a failed
// RPC is "not observed", never a reorg.
DinWatchReport DinWatcher::Observe() {
    DinWatchReport report;
    const auto info = rpc_("getblockchaininfo", Json::Value(Json::arrayValue));
    if (!info || !(*info)["blocks"].isNumeric()) return report;
    const uint32_t tip = (*info)["blocks"].asUInt();
    report.mtp_unix = (*info)["mediantime"].asUInt();

    auto hash_at = [&](uint32_t height) -> std::optional<std::string> {
        Json::Value hp(Json::arrayValue);
        hp.append(height);
        const auto hash = rpc_("getblockhash", hp);
        if (!hash || !hash->isString()) return std::nullopt;
        return hash->asString();
    };
    auto block_txs = [&](const std::string& hash) -> std::optional<std::vector<BlockTransaction>> {
        Json::Value bp(Json::arrayValue);
        bp.append(hash);
        bp.append(0);
        const auto raw = rpc_("getblock", bp);
        if (!raw || !raw->isString()) return std::nullopt;
        const auto bytes = FromHex(raw->asString());
        if (!bytes) return std::nullopt;
        return ParseBlockTransactions(*bytes);
    };

    if (next_height_ > target_.scan_from_height) {
        const uint32_t last = next_height_ - 1;
        std::optional<std::string> at_last;
        if (last <= tip && !(at_last = hash_at(last))) return report;
        if (last > tip || recent_.empty() || *at_last != recent_.rbegin()->second) {
            uint32_t resume = target_.scan_from_height;
            for (auto it = recent_.rbegin(); it != recent_.rend(); ++it) {
                if (it->first > tip) continue;
                const auto h = hash_at(it->first);
                if (!h) return report;
                if (*h == it->second) {
                    resume = it->first + 1;
                    break;
                }
            }
            recent_.erase(recent_.lower_bound(resume), recent_.end());
            if (funding_ && funding_height_ >= resume) funding_.reset();
            if (!funding_ || (spend_ && spend_->height >= resume)) spend_.reset();
            next_height_ = resume;
        }
    }

    for (uint32_t h = next_height_; h <= tip; ++h) {
        const auto hash = hash_at(h);
        if (!hash) return report;
        const auto txs = block_txs(*hash);
        if (!txs) return report;
        for (const auto& [txid, tx] : *txs) {
            if (!funding_) {
                if (target_.expected_funding_txid.empty() ||
                    txid.AsUint256().GetHex() == target_.expected_funding_txid) {
                    for (uint32_t n = 0; n < tx.vout.size(); ++n) {
                        const auto& out = tx.vout[n];
                        if (out.scriptPubKey != htlc_.script_pubkey) continue;
                        // Anyone can pay this script: only the exact swap output is the lock.
                        if (target_.expected_amount_una && out.value.GetUna() != target_.expected_amount_una) continue;
                        FundingOutput f;
                        f.txid = txid;
                        f.vout = n;
                        f.value = out.value;
                        f.script_pubkey = htlc_.script_pubkey;
                        funding_ = f;
                        funding_height_ = h;
                        break;
                    }
                    if (funding_) continue;  // a spend comes in a later transaction
                }
            }
            if (funding_ && !spend_) {
                for (const auto& in : tx.vin) {
                    if (!(in.prevout.txid == funding_->txid && in.prevout.vout == funding_->vout)) continue;
                    const auto& w = in.witness;
                    FoundSpend sp;
                    sp.height = h;
                    if (!tx.vout.empty()) {
                        sp.output.txid = txid;
                        sp.output.vout = 0;
                        sp.output.value = tx.vout[0].value;
                        sp.output.script_pubkey = tx.vout[0].scriptPubKey;
                    }
                    sp.by_claim = w.size() == 4 && w[2] == htlc_.claim_script;  // the leaf is committed
                    if (sp.by_claim && w[1].size() == 32) {
                        Bytes32 secret{};
                        std::copy(w[1].begin(), w[1].end(), secret.begin());
                        sp.preimage = secret;
                    }
                    spend_ = sp;
                }
            }
        }
        next_height_ = h + 1;
        recent_[h] = *hash;
        while (recent_.size() > kReorgWindow) recent_.erase(recent_.begin());
    }

    if (funding_) {
        report.funding = funding_;
        report.htlc.output_seen = true;
        report.htlc.output_value = funding_->value.GetUna();
        report.htlc.output_confirmations = tip - funding_height_ + 1;
    }
    if (spend_) {
        report.htlc.spent = true;
        report.htlc.spent_by_claim = spend_->by_claim;
        report.htlc.revealed_preimage = spend_->preimage;
        report.htlc.spend_confirmations = tip - spend_->height + 1;
        if (spend_->by_claim && !spend_->output.script_pubkey.empty()) report.claim_output = spend_->output;
    }
    report.ok = true;
    return report;
}

}  // namespace dinero::swap
