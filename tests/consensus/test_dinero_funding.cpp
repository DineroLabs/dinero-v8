// Public DIN enters the Dinero pool: real wallet plan, proof, input signatures and
// block transition. The wire format's own tests are in rust/shielded_fork.
#include "orchard_state_test_fixture.h"
#include "orchard_wallet.h"

namespace {
constexpr uint32_t kFork = kDineroRegtestHeight;
constexpr uint64_t kFee = 666, kChange = 1000, kCoins = 12345 + 54321, kDeposit = kCoins - kChange - kFee;

template<class F> void Refused(int32_t status, F fn, std::source_location at = std::source_location::current()) {
    int32_t seen = 0;
    try { fn(); } catch (const BackendError& e) { seen = e.Status(); }
    if (seen != status) throw std::runtime_error("line " + std::to_string(at.line()) + ": status " + std::to_string(seen));
}
template<class F> void Throws(F fn, std::source_location at = std::source_location::current()) {
    try { fn(); } catch (const std::exception&) { return; }
    throw std::runtime_error("accepted at line " + std::to_string(at.line()));
}
struct Wallet {
    std::array<uint8_t, 64> seed{};
    WalletKeys keys;
    std::string address;
    explicit Wallet(uint8_t tag) : seed{tag}, keys(WalletKeys::FromSeed(seed, 0)) {
        FullViewingKeyBytes key{};
        char text[91]{};
        Require(!dinero_shielded_v2_viewing_key(seed.data(), seed.size(), 0, key.data()));
        Require(!dinero_shielded_v2_receive_address(key.data(), 2, 0, text));
        address = text;
    }
    WalletReceiver Dinero() const { return WalletReceiver::DecodeAddress(address, WalletNetwork::Regtest); }
};
struct Funding : Fixture {
    Funding(const std::string& base, uint32_t height) : Fixture(base) {
        lock = 0;
        fee = kFee;
        view.height = height - 1;
        Bytes change(34, 0x33);
        change[0] = 0x51; change[1] = 32;
        outputs = {{kChange, change}};
    }
    SigningContext Context(uint64_t extra = 0) const {
        std::vector<ResolvedInput> resolved;
        for (const auto& in : inputs) {
            const auto& coin = view.coins.at(Point(in));
            resolved.push_back({in.txid_wire, in.output_index, in.sequence, coin.value.GetUna(), coin.scriptPubKey});
        }
        resolved.back().amount_una += extra;
        return SigningContext::Create(domain, lock, resolved, outputs, fee);
    }
    void Fund(const Wallet& wallet, uint64_t extra = 0) {
        const std::vector<WalletPayment> payments{{kDeposit + extra, wallet.Dinero()}};
        bundle = WalletBundlePlan::PrepareShield(wallet.keys, payments).Prove(Context(extra)).Bytes();
    }
    VerifiedOrchardAuthorizations Authorize() const {
        return VerifyOrchardAuthorizations(Snapshot(), domain, view.height + 1, {});
    }
};
OrchardStateLookups Lookups(bool anchors_known) {
    OrchardStateLookups view;
    if (anchors_known) view.active_anchor = [](const uint256&) -> StatusOr<bool> { return true; };
    view.spent_nullifier = [](const uint256&) -> StatusOr<bool> { return false; };
    return view;
}
storage::OrchardStoredState Parent(uint64_t balance) {
    const auto empty = OrchardFrontier::Empty();
    uint256 root;
    std::copy(empty.Root().begin(), empty.Root().end(), root.begin());
    return {kFork - 1, H(1), root, balance, 0, std::string(empty.Bytes().begin(), empty.Bytes().end())};
}
} // namespace

int main(int argc, char** argv) {
    try {
        Require(argc == 3);
        g_old_format_fixtures_only = false;
        const std::string base = argv[1], vectors = argv[2];
        const Wallet alice(7), bob(9);

        // Addresses: each kind keeps its own meaning.
        const auto receiver = alice.Dinero();
        const auto old = alice.keys.Receiver(WalletScope::External, {});
        Require(receiver.IsDinero() && !old.IsDinero() && !(receiver == old));
        Require(receiver.EncodeAddress(WalletNetwork::Regtest) == alice.address);
        Require(WalletReceiver::DecodeAddress(old.EncodeAddress(WalletNetwork::Regtest), WalletNetwork::Regtest) == old);
        std::string upper = alice.address;
        for (auto& c : upper) c = static_cast<char>(std::toupper(c));
        Require(WalletReceiver::DecodeAddress(upper, WalletNetwork::Regtest) == receiver);
        Throws([&] { (void)WalletReceiver::DecodeAddress(alice.address, WalletNetwork::Mainnet); });
        for (const auto& text : {std::string("rdinsh1"), std::string("rdinsh"), std::string("1"), std::string(), alice.address + "q"})
            Throws([&] { (void)WalletReceiver::DecodeAddress(text, WalletNetwork::Regtest); });
        const std::vector<WalletPayment> mixed{{1, receiver}, {1, old}};
        Refused(DINERO_ORCHARD_FORMAT, [&] { (void)WalletBundlePlan::PrepareShield(alice.keys, mixed); });

        // A plan survives a restart and belongs to one wallet.
        Funding f(base, kFork);
        const std::vector<WalletPayment> payments{{kDeposit, receiver}};
        auto plan = WalletBundlePlan::PrepareShield(alice.keys, payments);
        Require(plan.IsDinero() && plan.UnprovedFacts().value_balance == -int64_t(kDeposit) && plan.UnprovedFacts().flags == 2);
        const auto intent = plan.Intent(f.Context());
        const auto saved = plan.ExportRecovery();
        Throws([&] { (void)WalletBundlePlan::Restore(bob.keys, saved); });
        auto restored = WalletBundlePlan::Restore(alice.keys, saved);
        Require(restored.Intent(f.Context()).Message() == intent.Message() && restored.Intent(f.Context()).Nullifiers() == intent.Nullifiers());
        Refused(13, [&] { (void)plan.Intent(f.Context(1)); });
        const auto proved = std::move(restored).Prove(f.Context());
        Throws([&] { (void)restored.ExportRecovery(); });
        Throws([&] { (void)std::move(restored).Prove(f.Context()); });
        Require(proved.Authorization().SigningDigest() == intent.Message());

        // The envelope, with the size that the wallet priced beforehand.
        f.bundle = proved.Bytes();
        const auto unsigned_id = f.Build().Txid();
        f.Sign();
        const auto tx = f.Build();
        Require(tx.IsDinero() && tx.IsDineroFunding() && !tx.IsDineroWithdrawal() && !tx.ExitCount());
        Require(tx.HistoricalBundle().empty() && tx.Outputs().size() == 1 && tx.ExplicitFee() == kFee);
        Require(tx.CanonicalBytes().size() == EnvelopeBytesForActions(f.inputs, f.outputs, kFee, tx.UnverifiedFacts().action_count));
        Require(tx.Txid() == unsigned_id && tx.Wtxid() != tx.Txid());
        Require(tx.Nullifiers() == intent.Nullifiers());
        const auto decoded = TransactionEnvelope::DecodeExact(tx.CanonicalBytes());
        Require(decoded.CanonicalBytes() == tx.CanonicalBytes() && decoded.Txid() == tx.Txid() && decoded.IsDineroFunding());
        Throws([&] { (void)tx.SigningDigest(f.domain, {}); });
        Throws([&] { (void)tx.VerifyAuthorization(f.domain, {}); });
        const auto frozen = TransactionEnvelope::DecodeExact(Load(vectors + "/funding.bin"));
        Require(frozen.IsDineroFunding() && frozen.Inputs().size() == 2 && frozen.LockTime() == 0);

        // The fork block itself accepts it, needs no anchor for it, and adds the exact amount.
        const auto funded = f.Authorize();
        const OrchardBlockContext block{kFork, H(2), H(1), 102, f.domain};
        const auto alone = PrepareOrchardStateTransition(block, Parent(5000), {{funded}}, Lookups(false));
        Require(alone.Next().pool_balance == 5000 + kDeposit && alone.Next().tree_size == 2 && alone.Fees() == kFee);
        CheckOrchardAnchorPolicy({{funded}}, Lookups(false));
        View none;
        none.height = kFork - 1;
        const auto migrated = VerifyOrchardAuthorizations(OrchardCoinSnapshot::ResolveUnderChainstateLock(
            TransactionEnvelope::DecodeExact(Load(vectors + "/migration.bin")), none), f.domain, kFork, {});
        const auto both = PrepareOrchardStateTransition(block, Parent(5000), {{funded, migrated}}, Lookups(true));
        Require(both.Next().pool_balance == 5000 + kDeposit - 100 && both.Fees() == kFee + 100);
        StateReject(StateError::DuplicateTransaction, [&] {
            (void)PrepareOrchardStateTransition(block, Parent(5000), {{funded, funded}}, Lookups(false)); });
        StateReject(StateError::PoolBalance, [&] {
            (void)PrepareOrchardStateTransition(block, Parent(kMaxMoneyUna - kDeposit + 1), {{funded}}, Lookups(false)); });
        auto spent = Lookups(false);
        spent.spent_nullifier = [](const uint256&) -> StatusOr<bool> { return true; };
        StateReject(StateError::SpentNullifier, [&] { (void)PrepareOrchardStateTransition(block, Parent(5000), {{funded}}, spent); });

        // One block earlier the format does not exist yet.
        f.view.height = kFork - 2;
        Throws([&] { (void)f.Authorize(); });
        f.view.height = kFork - 1;

        // A network without a start height takes none of it, however high its chain is.
        static_assert(DineroShieldedHeight(0) == 230000 && DineroWithdrawalHeight(0) == 230002, "the owner's decision");
        for (const uint8_t network : {0, 1}) {
            if (DineroShieldedHeight(network) != kDineroUnscheduled) continue;
            auto domain = f.domain;
            domain.network_code = network;
            Throws([&] { (void)tx.SigningDigest(domain, {}); });
            for (const uint32_t height : {kFork, 211658u, uint32_t(INT32_MAX)}) {
                Require(!DineroShieldedActive(network, height) && !DineroWithdrawalActive(network, height));
                View high;
                high.height = height - 1;
                for (const auto* name : {"/funding.bin", "/migration.bin", "/payment.bin"}) {
                    if (name == std::string("/funding.bin")) high.coins = f.view.coins;
                    std::string why;
                    try {
                        (void)VerifyOrchardAuthorizations(OrchardCoinSnapshot::ResolveUnderChainstateLock(
                            name == std::string("/funding.bin") ? f.Build() : TransactionEnvelope::DecodeExact(Load(vectors + name)),
                            high), domain, height, {});
                    } catch (const std::invalid_argument& e) { why = e.what(); }
                    Require(why == "shielded transaction profile inactive at this height");
                }
                auto elsewhere = block;
                elsewhere.domain = domain;
                elsewhere.height = height;
                elsewhere.activation_height = height;
                StateReject(StateError::Inactive, [&] {
                    (void)PrepareOrchardStateTransition(elsewhere, std::nullopt, {{funded}}, Lookups(false)); });
            }
        }

        // A hostile wallet claims one una more than its coins and signs everything for that claim.
        Funding greedy(base, kFork);
        greedy.Fund(alice, 1);
        Refused(13, [&] { greedy.Sign(); });
        Refused(13, [&] { (void)greedy.Build().VerifyAuthorization(greedy.domain, [&] {
            std::vector<PreviousOutput> coins;
            for (const auto& in : greedy.inputs) {
                const auto& coin = greedy.view.coins.at(Point(in));
                coins.push_back({in.txid_wire, in.output_index, coin.value.GetUna(), coin.scriptPubKey});
            }
            return coins; }()); });

        // An output without a script cannot be spent. That is the block's fault, not this node's.
        Refused(DINERO_ORCHARD_FORMAT, [&] {
            std::vector<PreviousOutput> coins;
            for (const auto& in : f.inputs)
                coins.push_back({in.txid_wire, in.output_index, f.view.coins.at(Point(in)).value.GetUna(), {}});
            (void)tx.VerifyAuthorization(f.domain, coins);
        });

        // Any public change needs new owners' signatures, and with those the bundle no longer fits.
        const auto changed = [&](auto edit) {
            auto copy = std::make_unique<Funding>(base, kFork);
            copy->inputs = f.inputs;
            copy->bundle = f.bundle;
            edit(*copy);
            Throws([&] { (void)copy->Authorize(); });
            copy->Sign();
            Throws([&] { (void)copy->Authorize(); });
        };
        changed([](Funding& t) { t.outputs[0].script_pub_key[9] ^= 1; });
        changed([](Funding& t) { t.outputs[0].amount_una--; t.fee++; });
        changed([](Funding& t) { t.lock = 1; });
        changed([](Funding& t) { t.inputs[0].sequence--; });
        changed([](Funding& t) { std::swap(t.inputs[0], t.inputs[1]); });
        auto stolen = std::make_unique<Funding>(base, kFork);
        stolen->inputs = f.inputs;
        stolen->bundle = f.bundle;
        stolen->inputs[0].witness[0][5] ^= 1;
        Reject(Error::InvalidSignature, [&] { (void)stolen->Authorize(); });
        std::cout << "Dinero funding: addresses, saved plan, size, fork block, exact amount and every signed field passed\n";
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
