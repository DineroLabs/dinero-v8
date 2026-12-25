#include "wallet/dinero_private_wallet.h"
#include "consensus/dinero_shielded_profile.h"
#include "crypto/sha256.h"
#include <sqlite3.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
namespace dinero::wallet {
namespace {
using Hash = orchard::Hash;
void Check(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}
Hash Key(const uint8_t *p) {
    Hash h;
    std::copy_n(p, h.size(), h.begin());
    return h;
}
void AmountHash(crypto::CSHA256 &hash, uint64_t amount) {
    uint8_t bytes[8];
    for (unsigned i = 0; i < 8; ++i)
        bytes[i] = uint8_t(amount >> (8 * i));
    hash.Write(bytes, sizeof(bytes));
}
uint64_t FeeAtRate(double rate, uint64_t bytes) {
    Check(std::isfinite(rate) && rate >= 0 && rate <= double(orchard::kMaxMoneyUna) / bytes,
          "Invalid relay fee");
    return std::max<uint64_t>(1, static_cast<uint64_t>(std::ceil(rate * bytes)));
}
void BindDestination(crypto::CSHA256 &digest, const DineroPayment &payment) {
    if (!payment.payout_script.empty()) {
        AmountHash(digest, payment.payout_script.size());
        digest.Write(payment.payout_script.data(), payment.payout_script.size());
    }
    AmountHash(digest, payment.amount);
    digest.Write(reinterpret_cast<const uint8_t *>(payment.address.data()), payment.address.size());
}
struct Transaction {
    sqlite3 *db;
    explicit Transaction(sqlite3 *connection) : db(connection) {
        Check(sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK,
              "Cannot lock wallet transaction");
    }
    ~Transaction() {
        if (db)
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    void Commit() {
        Check(sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK,
              "Cannot commit signed migration");
        db = nullptr;
    }
};
}
DineroWalletView ReadDineroWallet(const RuntimeAccountReplay &replay, const OrchardAccountState &account,
                                  uint32_t number, std::span<const uint8_t> seed, double rate,
                                  std::optional<DineroPayment> payment) {
    DineroWalletView result;
    const auto domain = replay.Profile().domain;
    Check(domain.network_code == 2, "Dinero shielded migration is enabled on regtest");
    const auto head = replay.Head();
    const auto point = replay.Point(head);
    Check(account.Scan().Checkpoint() == point.checkpoint, "Wallet is still synchronizing");
    result.height = point.checkpoint.height;
    orchard::FullViewingKeyBytes key{};
    Check(dinero_shielded_v2_viewing_key(seed.data(), seed.size(), number, key.data()) == 0,
          "Invalid wallet key");
    char address[91]{};
    Check(dinero_shielded_v2_receive_address(key.data(), 2, 0, address) == 0,
          "Cannot derive Dinero address");
    result.address = address;
    result.payment = std::move(payment);
    if (result.payment) {
        const auto &pay = *result.payment;
        Check(
            pay.amount && pay.amount <= orchard::kMaxMoneyUna &&
                (!pay.payout_script.empty() || dinero_shielded_v2_check_receiver(reinterpret_cast<const uint8_t *>(pay.address.data()),
                                                  pay.address.size(), domain.network_code) == 0),
            "Invalid Dinero shielded destination or amount");
    }
    const auto hashes = replay.SelectedHashes(head);
    std::map<Hash, DineroOwnedNote> owned;
    for (uint64_t height = consensus::kDineroRegtestHeight; height <= result.height; ++height) {
        const uint32_t h = static_cast<uint32_t>(height);
        const auto hash = hashes(h);
        Check(hash.ok(), "Selected block hash unavailable");
        auto block = point.lookups.selected_block(h, *hash);
        Check(block && block->Header().GetHash() == *hash, "Selected block body unavailable");
        for (const auto &tx : block->Transactions()) {
            if (!tx.IsOrchard() || !tx.Orchard().IsDinero())
                continue;
            const auto &envelope = tx.Orchard();
            result.confirmed.insert(envelope.Txid());
            for (const auto &nf : envelope.Nullifiers())
                owned.erase(nf);
            dinero_shielded_v2_note notes[8]{};
            uint32_t count = 0;
            const auto &raw = envelope.CanonicalBytes();
            Check(dinero_shielded_v2_notes(raw.data(), raw.size(), key.data(), notes, &count) == 0 &&
                      count <= 8,
                  "Cannot scan validated Dinero transaction");
            const auto &facts = envelope.UnverifiedFacts();
            const auto first = result.leaves.size();
            std::shared_ptr<const std::vector<uint8_t>> source;
            if (result.payment) {
                for (uint32_t i = 0; i < facts.action_count; ++i)
                    result.leaves.push_back(Key(facts.commitments[i]));
                if (count)
                    source = std::make_shared<const std::vector<uint8_t>>(raw);
            }
            for (uint32_t i = 0; i < count; ++i) {
                const auto &n = notes[i];
                Check(n.index < facts.action_count && first + n.index <= UINT32_MAX,
                      "Invalid Dinero note position");
                const auto id = Key(n.nullifier);
                Check(owned
                          .emplace(id, DineroOwnedNote{n.amount, n.index, uint32_t(first + n.index), id,
                                                       source})
                          .second,
                      "Duplicate owned Dinero note");
            }
        }
    }
    for (const auto &[id, note] : owned) {
        Check(note.amount <= orchard::kMaxMoneyUna - result.balance, "Invalid Dinero wallet balance");
        result.balance += note.amount;
    }
    if (result.payment) {
        std::vector<DineroOwnedNote> available;
        for (const auto &[id, note] : owned)
            available.push_back(note);
        std::stable_sort(available.begin(), available.end(),
                         [](const auto &a, const auto &b) { return a.amount > b.amount; });
        for (const auto &n : available) {
            result.native_inputs.push_back(n);
            result.selected += n.amount;
            const auto actions = std::max<size_t>(2, result.native_inputs.size());
            const auto &script = result.payment->payout_script;
            const auto payout_bytes = script.empty() ? 0 : 12 + script.size();
            result.fee = FeeAtRate(rate, 19 + 9 + payout_bytes + 4 + orchard::BundleBytesForActions(actions));
            if (result.selected >= result.payment->amount &&
                result.selected - result.payment->amount >= result.fee)
                break;
            if (result.native_inputs.size() == 8)
                break;
        }
        if (result.selected < result.payment->amount ||
            result.selected - result.payment->amount < result.fee)
            return result;
        crypto::CSHA256 digest;
        const std::string_view label = result.payment->payout_script.empty() ? "DIN/wallet/payment-quote/v1" : "DIN/wallet/withdrawal-quote/v1";
        digest.Write(reinterpret_cast<const uint8_t *>(label.data()), label.size())
            .Write(domain.genesis_wire.data(), 32)
            .Write(key.data(), key.size());
        digest.Write(point.checkpoint.anchor.begin(), 32);
        BindDestination(digest, *result.payment);
        AmountHash(digest, result.fee);
        for (const auto &n : result.native_inputs)
            digest.Write(n.nullifier.data(), 32);
        digest.Finalize(result.quote.data());
        return result;
    }
    // Ignore reservations that the wallet already observed on the selected chain,
    // and those of old payments that the next block can no longer take.
    const bool open = consensus::DineroShieldedActive(domain.network_code, result.height + 1);
    std::set<Hash> reserved;
    for (const auto &[id, entry] : account.Operations().Entries())
        if (!account.Observations().contains(id) && !(open && OrchardOperationQueue::IsOldFormat(entry)))
            reserved.insert(entry.nullifiers.begin(), entry.nullifiers.end());
    auto eligible = account.Scan().Notes();
    std::erase_if(eligible, [&](const auto &item) {
        return reserved.contains(Key(item.note->Facts().nullifier));
    });
    std::sort(eligible.begin(), eligible.end(), [](const auto &left, const auto &right) {
        const auto &a = left.note->Facts();
        const auto &b = right.note->Facts();
        if (a.amount != b.amount)
            return a.amount > b.amount;
        return Key(a.nullifier) < Key(b.nullifier);
    });
    // Sweep as many notes as can cover their own proof fee. Pair small notes
    // with larger ones so affordable notes cannot get stuck behind dust.
    for (size_t count = std::min<size_t>(8, eligible.size()); count > 0 && result.inputs.empty();
         --count) {
        const uint64_t actions = std::max<size_t>(2, count);
        const uint64_t bytes = 19 + 9 + 8 + 64 + 2 * (8 + 4 + 32 + 2720) + (actions + 2) * (884 + 2272);
        const auto fee = FeeAtRate(rate, bytes);
        for (size_t large = 0; large <= count; ++large) {
            const auto small = count - large;
            uint64_t value = 0;
            const auto add = [&](const auto &note) {
                const auto amount = note.note->Facts().amount;
                Check(amount <= orchard::kMaxMoneyUna - value, "Invalid historical note value");
                value += amount;
            };
            std::for_each(eligible.begin(), eligible.begin() + large, add);
            std::for_each(eligible.end() - small, eligible.end(), add);
            if (value <= fee)
                continue;
            result.inputs.assign(eligible.begin(), eligible.begin() + large);
            result.inputs.insert(result.inputs.end(), eligible.end() - small, eligible.end());
            result.fee = fee;
            break;
        }
    }
    if (result.inputs.empty())
        return result;
    crypto::CSHA256 digest;
    constexpr std::string_view label = "DIN/wallet/migration-quote/v1";
    digest.Write(reinterpret_cast<const uint8_t *>(label.data()), label.size())
        .Write(domain.genesis_wire.data(), 32)
        .Write(key.data(), key.size());
    digest.Write(result.inputs.front().witness->Facts().root, 32);
    AmountHash(digest, result.fee);
    for (const auto &item : result.inputs) {
        const auto &facts = item.note->Facts();
        Check(facts.amount <= orchard::kMaxMoneyUna - result.selected, "Invalid historical note value");
        result.selected += facts.amount;
        digest.Write(facts.nullifier, 32);
    }
    digest.Finalize(result.quote.data());
    return result;
}
std::vector<uint8_t> SignDineroWalletTransaction(WalletManager::DatabaseLease &lease,
                                                 std::span<const uint8_t> seed,
                                                 orchard::SigningDomain domain, uint32_t number,
                                                 const Hash &requested, const DineroWalletView &view) {
    Check(consensus::DineroShieldedActive(domain.network_code, view.height + 1),
          "Dinero shielded migration is not active");
    const bool withdraw = view.payment && !view.payment->payout_script.empty();
    Check(!withdraw || consensus::DineroWithdrawalActive(domain.network_code, view.height + 1),
          "Dinero withdrawals are not active at this height");
    Check(requested != Hash{}, "Invalid migration quote");
    using Store = orchard::WalletSnapshotStore;
    Transaction transaction(lease.Database());
    Store::InitializeSchemaUnderTransaction(lease.Database(), Store::Scope::DineroTransactions);
    Hash storage_id = requested;
    if (view.payment) {
        // A retry must match its reviewed recipient/amount even after its inputs are spent.
        crypto::CSHA256 digest;
        digest.Write(requested.data(), 32);
        BindDestination(digest, *view.payment);
        digest.Finalize(storage_id.data());
    }
    Store store(lease.Database(),
                {orchard::WalletNetwork::Regtest, domain.genesis_wire, storage_id, number}, seed,
                Store::Scope::DineroTransactions);
    if (auto previous = store.Read()) {
        const auto bytes = previous->state.Bytes();
        std::vector<uint8_t> saved(bytes.begin(), bytes.end());
        transaction.Commit();
        return saved;
    }
    Check(requested == view.quote && view.selected > view.fee,
          "The reviewed notes or fee changed, or funds are insufficient");
    dinero_shielded_v2_build_request request{};
    request.seed = seed.data();
    request.seed_len = seed.size();
    request.account = number;
    request.network = domain.network_code;
    request.kind = withdraw ? 3 : view.payment ? 2 : 1;
    request.upgrade = consensus::kDineroShieldedUpgrade;
    std::copy(domain.genesis_wire.begin(), domain.genesis_wire.end(), request.genesis);
    request.fee = view.fee;
    std::vector<dinero_shielded_v2_witness> witnesses;
    for (const auto &item : view.inputs) {
        const auto raw = item.origin->Transaction().HistoricalBundle();
        const auto &witness = item.witness->Facts();
        dinero_shielded_v2_witness input{};
        input.source = raw.data();
        input.source_len = raw.size();
        input.index = item.action_index;
        input.position = witness.position;
        std::memcpy(input.siblings, witness.path, sizeof(input.siblings));
        if (witnesses.empty())
            std::copy_n(witness.root, 32, request.anchor);
        Check(std::equal(std::begin(witness.root), std::end(witness.root), request.anchor),
              "Historical witnesses disagree");
        witnesses.push_back(input);
    }
    std::vector<dinero_shielded_v2_payment> payments;
    auto add_output = [&](const std::string &address, uint64_t amount) {
        dinero_shielded_v2_payment p{};
        Check(address.size() < sizeof(p.address), "Invalid Dinero receiver");
        std::copy(address.begin(), address.end(), p.address);
        p.amount = amount;
        payments.push_back(p);
    };
    if (view.payment) {
        for (const auto &n : view.native_inputs) {
            dinero_shielded_v2_witness input{};
            input.source = n.source->data();
            input.source_len = n.source->size();
            input.index = n.index;
            input.position = n.position;
            Hash root{};
            Check(dinero_shielded_v2_path(view.leaves.front().data(), view.leaves.size(), n.position,
                                          root.data(), input.siblings) == 0,
                  "Cannot reconstruct Dinero witness");
            if (witnesses.empty())
                std::copy(root.begin(), root.end(), request.anchor);
            Check(std::equal(root.begin(), root.end(), request.anchor), "Dinero witnesses disagree");
            witnesses.push_back(input);
        }
        if (!withdraw)
            add_output(view.payment->address, view.payment->amount);
        const auto change = view.selected - view.fee - view.payment->amount;
        if (change)
            add_output(view.address, change);
    } else {
        add_output(view.address, view.selected - view.fee);
    }
    request.inputs = witnesses.data();
    request.input_count = witnesses.size();
    request.outputs = payments.data();
    request.output_count = payments.size();
    auto built = std::make_unique<dinero_shielded_v2_transaction>();
    const auto status = withdraw ? dinero_shielded_v2_withdraw(&request, view.payment->payout_script.data(),
        view.payment->payout_script.size(), view.payment->amount, built.get()) : dinero_shielded_v2_build(&request, built.get());
    Check(status == 0, "Cannot prove Dinero shielded transaction");
    Check(built->len <= sizeof(built->bytes), "Invalid migration encoding");
    std::vector<uint8_t> bytes(built->bytes, built->bytes + built->len);
    (void)store.StageReplace(0, orchard::WalletStateBytes(bytes));
    transaction.Commit();
    return bytes;
}
}
