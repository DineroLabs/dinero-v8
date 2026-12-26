#include "wallet/dinero_private_wallet.h"
#include "consensus/dinero_shielded_profile.h"
#include "crypto/sha256.h"
#include <sqlite3.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <openssl/crypto.h>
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
    } else {
        digest.Write(payment.memo.data(), payment.memo.size());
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
DineroViewingKey::DineroViewingKey(std::span<const uint8_t> seed, uint32_t account) {
    Check(dinero_shielded_v2_viewing_key(seed.data(), seed.size(), account, bytes.data()) == 0,
          "Invalid wallet key");
}
DineroViewingKey::~DineroViewingKey() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
std::string DineroViewingKey::ReceiveAddress(uint8_t network, uint32_t index) const {
    char address[91]{};
    Check(dinero_shielded_v2_receive_address(bytes.data(), network, index, address) == 0,
          "Cannot derive Dinero address");
    return address;
}
std::string DineroViewingKey::Text(uint8_t network) const {
    char text[192]{};
    Check(dinero_shielded_v2_viewing_key_text(bytes.data(), network, text) == 0, "Cannot write Dinero viewing key");
    return text;
}
namespace {
struct Opened {
    std::array<dinero_shielded_v2_note, 8> notes{};
    uint32_t count = 0;
    Opened(const orchard::TransactionEnvelope &envelope, std::span<const uint8_t> key) {
        Check(key.size() == 96, "Invalid Dinero viewing key");
        const auto &raw = envelope.CanonicalBytes();
        Check(dinero_shielded_v2_notes(raw.data(), raw.size(), key.data(), notes.data(), &count) == 0 &&
                  count <= notes.size(),
              "Cannot scan validated Dinero transaction");
    }
    std::span<const dinero_shielded_v2_note> Rows() const { return {notes.data(), count}; }
};
// What the account did in a transaction, given what its own notes in it were worth.
std::optional<DineroOwnTransaction> Describe(const orchard::TransactionEnvelope &envelope,
                                             const Opened &opened, uint64_t spent, uint32_t height) {
    using Kind = DineroOwnTransaction::Kind;
    uint64_t received = 0;
    bool internal = false;
    for (const auto &note : opened.Rows()) {
        Check(note.amount <= orchard::kMaxMoneyUna - received, "Invalid Dinero note value");
        received += note.amount;
        internal = internal || !note.external;
    }
    const auto fee = envelope.ExplicitFee();
    if (spent) {
        const bool complete = spent >= received && spent - received >= fee;
        // While it waits, it can also spend a coin that no longer exists.
        if (!complete && !height)
            return std::nullopt;
        Check(complete, "Invalid Dinero spend value");
        return DineroOwnTransaction{envelope.Txid(), height,
                                    envelope.IsDineroWithdrawal() ? Kind::Withdrawal : Kind::Payment,
                                    spent - received - fee, fee};
    }
    // The wallet moves old notes to its own change address, which nobody else knows.
    if (envelope.ExitCount() && internal)
        return DineroOwnTransaction{envelope.Txid(), height, Kind::Update, received, fee};
    return std::nullopt;
}
}
void DineroPoolScan::Connect(const OrchardBlockCandidate &block,
                             const RuntimeAccountReplay::DineroBlock &place, std::span<const uint8_t> key) {
    blocks.emplace_back(place.height, leaves.size());
    for (const auto &tx : block.Transactions()) {
        if (!tx.IsOrchard() || !tx.Orchard().IsDinero())
            continue;
        const auto &envelope = tx.Orchard();
        uint64_t spent = 0;
        for (const auto &nullifier : envelope.Nullifiers()) {
            const auto found = by_nullifier.find(nullifier);
            if (found == by_nullifier.end())
                continue;
            auto &note = notes[found->second];
            Check(!note.spent_height, "Dinero note spent twice");
            note.spent_height = place.height;
            spent += note.amount;
        }
        const Opened opened(envelope, key);
        const auto &facts = envelope.UnverifiedFacts();
        const auto first = leaves.size();
        for (uint32_t i = 0; i < facts.action_count; ++i)
            leaves.push_back(Key(facts.commitments[i]));
        for (const auto &row : opened.Rows()) {
            Check(row.index < facts.action_count && first + row.index <= UINT32_MAX,
                  "Invalid Dinero note position");
            auto &note = notes.emplace_back(DineroOwnedNote{row.amount, row.index, uint32_t(first + row.index),
                place.height, row.external != 0, envelope.Txid(), Key(row.nullifier),
                block.Header().GetHash(), {}, {}, place});
            std::copy(std::begin(row.recipient), std::end(row.recipient), note.recipient.begin());
            std::copy(std::begin(row.memo), std::end(row.memo), note.memo.begin());
            Check(by_nullifier.emplace(note.nullifier, notes.size() - 1).second,
                  "Duplicate owned Dinero note");
        }
        if (auto own = Describe(envelope, opened, spent, place.height))
            transactions.push_back(std::move(*own));
    }
}
void DineroPoolScan::Disconnect(uint32_t height) {
    Check(!blocks.empty() && blocks.back().first == height, "Dinero wallet scan lost its place");
    leaves.resize(blocks.back().second);
    blocks.pop_back();
    while (!notes.empty() && notes.back().height == height) {
        by_nullifier.erase(notes.back().nullifier);
        notes.pop_back();
    }
    for (auto &note : notes)
        if (note.spent_height == height)
            note.spent_height = 0;
    while (!transactions.empty() && transactions.back().height == height)
        transactions.pop_back();
}
uint64_t DineroPoolScan::BalanceUna() const {
    uint64_t total = 0;
    for (const auto &note : notes) {
        if (note.spent_height)
            continue;
        Check(note.amount <= orchard::kMaxMoneyUna - total, "Invalid Dinero wallet balance");
        total += note.amount;
    }
    return total;
}
std::vector<DineroOwnTransaction>
DineroPoolScan::Pending(std::span<const uint8_t> key,
                        std::span<const orchard::TransactionEnvelope> pending) const {
    std::vector<std::pair<const orchard::TransactionEnvelope *, Opened>> waiting;
    // After a chain switch one payment can wait for the change of another.
    std::map<Hash, uint64_t> coming;
    for (const auto &envelope : pending) {
        if (!envelope.IsDinero())
            continue;
        // Already in a block of this scan: not waiting any more.
        const auto id = envelope.Txid();
        if (std::any_of(transactions.begin(), transactions.end(), [&](const auto &own) { return own.txid == id; }))
            continue;
        for (const auto &row : waiting.emplace_back(&envelope, Opened(envelope, key)).second.Rows())
            coming.emplace(Key(row.nullifier), row.amount);
    }
    std::vector<DineroOwnTransaction> result;
    for (const auto &[envelope, opened] : waiting) {
        uint64_t spent = 0;
        for (const auto &nullifier : envelope->Nullifiers()) {
            if (const auto found = by_nullifier.find(nullifier); found != by_nullifier.end())
                spent += notes[found->second].amount;
            else if (const auto change = coming.find(nullifier); change != coming.end())
                spent += change->second;
        }
        if (auto own = Describe(*envelope, opened, spent, 0))
            result.push_back(std::move(*own));
    }
    return result;
}
namespace {
struct RememberedScans {
    struct Entry {
        Hash key;
        uint256 origin;
        std::shared_ptr<DineroPoolScan> scan;
    };
    std::mutex mutex; // Never held while scanning.
    const WalletManager *wallet = nullptr;
    uint64_t session = 0;
    std::map<uint32_t, Entry> accounts;
    // Moves on every forget. A scan that began before one must not be kept after it.
    uint64_t generation = 0;
};
RememberedScans &Remembered() {
    static RememberedScans value;
    return value;
}
}
void ForgetDineroPoolScans() {
    auto &kept = Remembered();
    std::lock_guard lock(kept.mutex);
    ++kept.generation;
    kept.wallet = nullptr;
    kept.session = 0;
    kept.accounts.clear();
}
std::shared_ptr<const DineroPoolScan> ScanDineroPool(const WalletManager &wallet, uint64_t session,
                                                     uint32_t account, std::span<const uint8_t> key,
                                                     const RuntimeAccountReplay &replay, RuntimeOutboxCursor at) {
    Check(at.sequence <= replay.Head().sequence, "Wallet is still synchronizing");
    const auto origin = replay.Point({}).checkpoint.block_hash;
    Hash id{};
    crypto::CSHA256().Write(key.data(), key.size()).Finalize(id.data());
    auto &kept = Remembered();
    std::shared_ptr<DineroPoolScan> scan;
    uint64_t generation;
    {
        std::lock_guard lock(kept.mutex);
        generation = kept.generation;
        if (kept.wallet != &wallet || kept.session != session)
            kept.accounts.clear();
        else if (const auto found = kept.accounts.find(account); found != kept.accounts.end()) {
            if (found->second.key == id && found->second.origin == origin)
                scan = std::move(found->second.scan);
            kept.accounts.erase(found);
        }
    }
    const auto blocks = replay.DineroBlocks();
    std::atomic_thread_fence(std::memory_order_acquire); // Pairs with a reader letting go of `scan`.
    const auto from = scan ? scan->cursor : RuntimeOutboxCursor{};
    if (scan && (scan->applied > blocks.size() || from.sequence > replay.Head().sequence ||
                 (from.sequence && replay.Event(from.sequence)->cursor != from)))
        scan.reset(); // The node's record is not the one that this scan followed.
    if (!scan)
        scan = std::make_shared<DineroPoolScan>();
    else if (scan.use_count() != 1 && scan->cursor != at)
        scan = std::make_shared<DineroPoolScan>(*scan); // An earlier caller still reads it.
    const size_t target = std::partition_point(blocks.begin(), blocks.end(), [&](const auto &block) {
                              return block.sequence <= at.sequence;
                          }) - blocks.begin();
    const auto step = [&](const RuntimeAccountReplay::DineroBlock &place, bool connect) {
        if (!connect)
            return scan->Disconnect(place.height);
        const auto block = replay.Block(place);
        Check(bool(block), "Selected block body unavailable");
        scan->Connect(*block, place, key);
    };
    while (scan->applied < target) {
        step(blocks[scan->applied], blocks[scan->applied].connect);
        ++scan->applied;
    }
    while (scan->applied > target) {
        --scan->applied;
        step(blocks[scan->applied], !blocks[scan->applied].connect);
    }
    if (scan->cursor != at)
        scan->cursor = at;
    std::lock_guard lock(kept.mutex);
    if (kept.generation == generation) {
        kept.wallet = &wallet;
        kept.session = session;
        kept.accounts.insert_or_assign(account, RememberedScans::Entry{id, origin, scan});
    }
    return scan;
}
namespace {
struct Update {
    std::vector<ScannedOrchardNote> inputs;
    uint64_t selected = 0, fee = 0;
};
// Takes the next notes to move out of `eligible`, which is sorted by falling amount:
// as many as can cover their own proof fee. Small notes are paired with larger ones
// so that affordable notes cannot get stuck behind dust. Empty when none can.
Update TakeUpdate(std::vector<ScannedOrchardNote> &eligible, double rate) {
    Update result;
    for (size_t count = std::min<size_t>(8, eligible.size()); count > 0; --count) {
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
            eligible.erase(eligible.end() - small, eligible.end());
            eligible.erase(eligible.begin(), eligible.begin() + large);
            result.selected = value;
            result.fee = fee;
            return result;
        }
    }
    return result;
}
}
DineroUpdatePlan PlanDineroUpdates(const OrchardAccountState &account, uint8_t network, uint32_t next,
                                   double rate, const std::set<Hash> &pending) {
    // Ignore reservations that the wallet already observed on the selected chain,
    // and those of old payments that the next block can no longer take.
    const bool open = consensus::DineroShieldedActive(network, next);
    std::set<Hash> reserved;
    for (const auto &[id, entry] : account.Operations().Entries())
        if (!account.Observations().contains(id) && !(open && OrchardOperationQueue::IsOldFormat(entry)))
            reserved.insert(entry.nullifiers.begin(), entry.nullifiers.end());
    auto eligible = account.Scan().Notes();
    std::erase_if(eligible, [&](const auto &item) {
        const auto nullifier = Key(item.note->Facts().nullifier);
        return reserved.contains(nullifier) || pending.contains(nullifier);
    });
    std::sort(eligible.begin(), eligible.end(), [](const auto &left, const auto &right) {
        const auto &a = left.note->Facts();
        const auto &b = right.note->Facts();
        if (a.amount != b.amount)
            return a.amount > b.amount;
        return Key(a.nullifier) < Key(b.nullifier);
    });
    DineroUpdatePlan plan;
    for (auto update = TakeUpdate(eligible, rate); !update.inputs.empty(); update = TakeUpdate(eligible, rate)) {
        plan.receiving += update.selected - update.fee;
        plan.fees += update.fee;
        if (++plan.count == 1) {
            plan.inputs = std::move(update.inputs);
            plan.selected = update.selected;
            plan.fee = update.fee;
        }
    }
    for (const auto &item : eligible)
        plan.too_small += item.note->Facts().amount;
    return plan;
}
DineroWalletView ReadDineroWallet(const RuntimeAccountReplay &replay, const OrchardAccountState &account,
                                  std::shared_ptr<const DineroPoolScan> pool, const DineroViewingKey &key,
                                  double rate, const std::set<Hash> &pending,
                                  std::optional<DineroPayment> payment) {
    DineroWalletView result;
    const auto domain = replay.Profile().domain;
    Check(consensus::DineroShieldedHeight(domain.network_code) != consensus::kDineroUnscheduled,
          "The Dinero shielded pool has no start height on this network");
    const auto point = replay.Point(replay.Head());
    Check(account.Scan().Checkpoint() == point.checkpoint && pool && pool->cursor == replay.Head(),
          "Wallet is still synchronizing");
    result.pool = std::move(pool);
    result.height = point.checkpoint.height;
    result.address = key.ReceiveAddress(domain.network_code);
    char change[91]{};
    Check(dinero_shielded_v2_change_address(key.bytes.data(), domain.network_code, change) == 0,
          "Cannot derive Dinero address");
    result.change = change;
    result.payment = std::move(payment);
    if (result.payment) {
        const auto &pay = *result.payment;
        Check(
            pay.amount && pay.amount <= orchard::kMaxMoneyUna &&
                (!pay.payout_script.empty() || dinero_shielded_v2_check_receiver(reinterpret_cast<const uint8_t *>(pay.address.data()),
                                                  pay.address.size(), domain.network_code) == 0),
            "Invalid Dinero shielded destination or amount");
    }
    std::vector<DineroOwnedNote> available;
    for (const auto &note : result.pool->notes) {
        if (note.spent_height)
            continue;
        if (pending.contains(note.nullifier)) {
            result.pending += note.amount;
            continue;
        }
        result.available += note.amount;
        available.push_back(note);
    }
    std::stable_sort(available.begin(), available.end(),
                     [](const auto &a, const auto &b) { return a.amount > b.amount; });
    const auto spend_fee = [&](size_t inputs, size_t script) {
        const auto payout = script ? 12 + script : 0;
        return FeeAtRate(rate, 19 + 9 + payout + 4 + orchard::BundleBytesForActions(std::max<size_t>(2, inputs)));
    };
    {
        uint64_t most = 0;
        const auto script = result.payment ? result.payment->payout_script.size() : 0;
        for (size_t i = 0; i < std::min<size_t>(8, available.size()); ++i) {
            most += available[i].amount;
            if (const auto fee = spend_fee(i + 1, script); most > fee)
                result.largest_payment = std::max(result.largest_payment, most - fee);
        }
    }
    result.updates = PlanDineroUpdates(account, domain.network_code, result.height + 1, rate, pending);
    if (result.payment) {
        for (const auto &n : available) {
            result.native_inputs.push_back(n);
            result.selected += n.amount;
            result.fee = spend_fee(result.native_inputs.size(), result.payment->payout_script.size());
            if (result.selected >= result.payment->amount &&
                result.selected - result.payment->amount >= result.fee)
                break;
            if (result.native_inputs.size() == 8)
                break;
        }
        if (result.selected < result.payment->amount ||
            result.selected - result.payment->amount < result.fee)
            return result;
        for (const auto &n : result.native_inputs) {
            const auto block = replay.Block(n.place);
            Check(bool(block), "Selected block body unavailable");
            for (const auto &tx : block->Transactions())
                if (tx.IsOrchard() && tx.Orchard().Txid() == n.txid)
                    result.sources.push_back(
                        std::make_shared<const std::vector<uint8_t>>(tx.Orchard().CanonicalBytes()));
        }
        Check(result.sources.size() == result.native_inputs.size(), "Owned Dinero transaction unavailable");
        crypto::CSHA256 digest;
        const std::string_view label = result.payment->payout_script.empty() ? "DIN/wallet/payment-quote/v1" : "DIN/wallet/withdrawal-quote/v1";
        digest.Write(reinterpret_cast<const uint8_t *>(label.data()), label.size())
            .Write(domain.genesis_wire.data(), 32)
            .Write(key.bytes.data(), key.bytes.size());
        digest.Write(point.checkpoint.anchor.begin(), 32);
        BindDestination(digest, *result.payment);
        AmountHash(digest, result.fee);
        for (const auto &n : result.native_inputs)
            digest.Write(n.nullifier.data(), 32);
        digest.Finalize(result.quote.data());
        return result;
    }
    const auto &inputs = result.updates.inputs;
    if (inputs.empty())
        return result;
    result.selected = result.updates.selected;
    result.fee = result.updates.fee;
    crypto::CSHA256 digest;
    constexpr std::string_view label = "DIN/wallet/migration-quote/v1";
    digest.Write(reinterpret_cast<const uint8_t *>(label.data()), label.size())
        .Write(domain.genesis_wire.data(), 32)
        .Write(key.bytes.data(), key.bytes.size());
    digest.Write(inputs.front().witness->Facts().root, 32);
    AmountHash(digest, result.fee);
    for (const auto &item : inputs)
        digest.Write(item.note->Facts().nullifier, 32);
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
                {static_cast<orchard::WalletNetwork>(domain.network_code), domain.genesis_wire, storage_id, number}, seed,
                Store::Scope::DineroTransactions);
    if (auto previous = store.Read()) {
        const auto bytes = previous->state.Bytes();
        std::vector<uint8_t> saved(bytes.begin(), bytes.end());
        transaction.Commit();
        return saved;
    }
    if (requested != view.quote || view.selected <= view.fee)
        throw DineroQuoteChanged("The reviewed notes or fee changed, or funds are insufficient");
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
    // Old notes that still wait for their update are no part of a payment.
    for (const auto &item : view.payment ? std::vector<ScannedOrchardNote>{} : view.updates.inputs) {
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
    auto add_output = [&](const std::string &address, uint64_t amount, const std::array<uint8_t, 512> &memo) {
        dinero_shielded_v2_payment p{};
        std::copy(memo.begin(), memo.end(), p.memo);
        Check(address.size() < sizeof(p.address), "Invalid Dinero receiver");
        std::copy(address.begin(), address.end(), p.address);
        p.amount = amount;
        payments.push_back(p);
    };
    if (view.payment) {
        const auto &leaves = view.pool->leaves;
        for (size_t i = 0; i < view.native_inputs.size(); ++i) {
            const auto &n = view.native_inputs[i];
            dinero_shielded_v2_witness input{};
            input.source = view.sources.at(i)->data();
            input.source_len = view.sources[i]->size();
            input.index = n.index;
            input.position = n.position;
            Hash root{};
            Check(dinero_shielded_v2_path(leaves.front().data(), leaves.size(), n.position,
                                          root.data(), input.siblings) == 0,
                  "Cannot reconstruct Dinero witness");
            if (witnesses.empty())
                std::copy(root.begin(), root.end(), request.anchor);
            Check(std::equal(root.begin(), root.end(), request.anchor), "Dinero witnesses disagree");
            witnesses.push_back(input);
        }
        if (!withdraw)
            add_output(view.payment->address, view.payment->amount, view.payment->memo);
        const auto change = view.selected - view.fee - view.payment->amount;
        if (change)
            add_output(view.change, change, {});
    } else {
        add_output(view.change, view.selected - view.fee, {});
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
