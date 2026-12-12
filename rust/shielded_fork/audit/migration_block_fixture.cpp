// Rebuild both height-120 public regtest blocks and check their real block-coin authorizations.
#include "consensus/block_filter.h"
#include "consensus/chainparams.h"
#include "consensus/filter_commitment.h"
#include "consensus/merkle_root.h"
#include "consensus/orchard_block_coins.h"
#include "consensus/orchard_catalog_coin_view.h"
#include "consensus/orchard_forest_transition.h"
#include "consensus/orchard_header.h"
#include "consensus/orchard_snapshot.h"
#include "consensus/orchard_state_root.h"
#include "consensus/pow.h"
#include "consensus/state_commitment.h"
#include "consensus/witness_commitment.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace dinero;
using namespace dinero::consensus;
using Bytes = std::vector<uint8_t>;
constexpr uint32_t height = 120;
constexpr uint64_t fee = 18252;

void Check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

Bytes Read(const std::filesystem::path& file) {
    std::ifstream stream(file, std::ios::binary);
    Check(stream.good(), "cannot open fixture");
    return Bytes(std::istreambuf_iterator<char>(stream), {});
}

uint256 Hash(std::span<const uint8_t> bytes) {
    Check(bytes.size() == 32, "invalid hash size");
    uint256 hash;
    std::copy(bytes.begin(), bytes.end(), hash.begin());
    return hash;
}

// The commitment in a proposed block is a claim about the public effects. This
// fixture computes that claim independently of authorization. Core verifies the
// complete signed block using its ordinary validation path.
uint256 MigrationStateRoot(const OrchardSnapshotSection& parent, const OrchardBlockContext& context,
                           const orchard::TransactionEnvelope& migration) {
    const auto& facts = migration.UnverifiedFacts();
    Check(migration.IsDinero() && migration.ExitCount() == 2 && facts.action_count == 2 &&
          migration.ExplicitFee() == fee && migration.Inputs().empty() && migration.Outputs().empty(),
          "expected paired private migration");
    Check(Hash(facts.anchor) == parent.state.anchor, "wrong historical funding anchor");
    std::array<orchard::Hash, 2> commitments;
    for (size_t i = 0; i < commitments.size(); ++i)
        std::copy_n(facts.commitments[i], 32, commitments[i].begin());
    const auto& old = parent.state.frontier;
    const auto frontier = orchard::OrchardFrontier::Decode(
        {reinterpret_cast<const uint8_t*>(old.data()), old.size()}).AppendNative(commitments, migration.ExitCount());
    auto next = parent.state;
    next.height = context.height;
    next.tree_size = frontier.Size();
    next.anchor = Hash(frontier.Root());
    next.frontier.assign(frontier.Bytes().begin(), frontier.Bytes().end());
    next.pool_balance -= fee; // checked fixture balance is 50,000, with no transparent outputs
    OrchardSnapshotSection inventory;
    inventory.nullifiers = parent.nullifiers;
    for (const auto& nf : migration.Nullifiers()) inventory.nullifiers.push_back(Hash(nf));
    std::sort(inventory.nullifiers.begin(), inventory.nullifiers.end(), OrchardSnapshotRawLess{});
    inventory.anchors = parent.anchors;
    inventory.anchors.push_back({next.anchor, 1}); // first native root in this history
    std::sort(inventory.anchors.begin(), inventory.anchors.end(), [](const auto& a, const auto& b) {
        return OrchardSnapshotRawLess{}(a.anchor, b.anchor);
    });
    return ComputeOrchardCatalogStateRoot(
        {context.domain, context.activation_height, context.height, context.parent_hash},
        parent.retirement.record, next, ComputeOrchardSnapshotSets(inventory), parent.base_catalog);
}

OrchardBlockCandidate Assemble(const OrchardSnapshotSection& parent, const OrchardBlockCandidate& control,
                               const Bytes& frame, uint64_t coinbase_bonus = 0) {
    auto header = control.Header();
    const auto context = SelectedOrchardBlockContext(header, height).value();
    const auto tx = ParsedTransaction::DecodeExact(frame, TransactionReadMode::StagedOrchard);
    auto coinbase = control.Transactions().front().Historical();
    Check(coinbase.IsCoinbase() && coinbase.vout.size() == 4 && control.Utreexo().has_value(),
          "unexpected control block shape");
    if (coinbase_bonus) {
        coinbase.vout.front().value = AmountUna::Una(
            coinbase.vout.front().value.GetUna() + coinbase_bonus);
    }

    const auto state = MigrationStateRoot(parent, context, tx.Orchard());
    const std::array<WTxId, 2> witnesses{WTxId(uint256{}), tx.GetWtxid()};
    coinbase.vout.at(1).scriptPubKey = BuildWitnessCommitmentFromRoot(ComputeWitnessMerkleRootFromIds(witnesses));
    coinbase.vout.at(3).scriptPubKey = BuildStateCommitmentScript(state, StateCommitmentEncoding::Orchard);
    // The filter has one spendable coinbase script and no migration scripts, for both blocks.
    const auto filter = GCSFilter::Build({coinbase.vout.front().scriptPubKey}, context.parent_hash);
    std::string error;
    Check(ValidateFilterCommitment(coinbase, filter.GetHash(), height, Params().coinbase_structure_activation_height, error),
          "filter commitment mismatch");

    const auto id = coinbase.GetTxid();
    auto forest = DecodeOrchardSnapshotForest(parent.accumulator).cloneForHeight(height);
    Check(Hash(forest.getCommitment()) == OrchardBlockCandidate::DecodeExact(parent.base_body).Header().utreexo_root,
          "wrong parent forest");
    // The migration creates no transparent outputs and consumes no forest leaves.
    for (uint32_t i = 0; i < coinbase.vout.size(); ++i) {
        const auto& out = coinbase.vout[i];
        const auto leaf = HashUTXOForCreationHeight(id.AsUint256(), i, out.value.GetUna(), out.scriptPubKey, height, true);
        Check(forest.add(leaf) != UINT64_MAX, "forest insertion failed");
    }
    header.utreexo_root = Hash(forest.getCommitment());
    const std::array<TxId, 2> ids{id, tx.GetTxid()};
    header.merkle_root = ComputeTransactionMerkleRoot(ids);
    Check(header.difficulty == 0x207fffff, "expected the fixture's regtest target");
    for (unsigned tries = 0; !CheckProofOfWork(header, false); ++tries) {
        Check(tries < 1000000, "regtest nonce search exhausted");
        ++header.nonce;
    }
    const auto head = header.SerializeForHash();
    Bytes wire(head.begin(), head.end());
    wire.push_back(2);
    const auto cb = coinbase.Serialize(TxSerializationMode::WithWitness);
    wire.insert(wire.end(), cb.begin(), cb.end());
    wire.insert(wire.end(), frame.begin(), frame.end());
    wire.push_back(1);
    // Both proofs refer to the same parent and have no transparent spends.
    const auto proof = control.Utreexo()->serialize();
    wire.insert(wire.end(), proof.begin(), proof.end());
    auto block = OrchardBlockCandidate::DecodeExact(wire);
    Check(block.CheckSizeLimits(error) && block.CheckIdentityCommitments(true, error) &&
          block.CheckCoinbaseHeight(height, error), "rebuilt body or witness commitment invalid");
    return block;
}

void CheckAuthorization(const OrchardSnapshotSection& snapshot, const OrchardBlockCandidate& block, bool excess) {
    const auto parent = OrchardBlockCandidate::DecodeExact(snapshot.base_body).Header();
    const auto context = SelectedOrchardBlockContext(block.Header(), height).value();
    const auto view = CaptureOrchardCatalogCoins(block, context, parent, snapshot.base_catalog,
        [&](const uint256& key) { return ReadOrchardSnapshotNode(snapshot, key); });
    try {
        const auto coins = PrepareOrchardBlockCoinsUnderChainstateLock(block, context, view, {}, true);
        Check(!excess && coins.TotalFees() == fee, "unexpected block-coin authorization");
    } catch (const orchard::BackendError& e) {
        if (!excess || e.Status() != DINERO_ORCHARD_BINDING_SIGNATURE) throw;
        std::cout << "block_coin_binding_status=" << e.Status() << '\n';
    }
}
void CheckRewardOverclaim(const OrchardSnapshotSection& snapshot, const OrchardBlockCandidate& block) {
    const auto parent = OrchardBlockCandidate::DecodeExact(snapshot.base_body).Header();
    const auto context = SelectedOrchardBlockContext(block.Header(), height).value();
    const auto view = CaptureOrchardCatalogCoins(block, context, parent, snapshot.base_catalog,
        [&](const uint256& key) { return ReadOrchardSnapshotNode(snapshot, key); });
    try {
        (void)PrepareOrchardBlockCoinsUnderChainstateLock(block, context, view, {}, true);
        throw std::runtime_error("Core block coins accepted an excessive miner reward");
    } catch (const OrchardBlockCoinError& error) {
        Check(error.Code() == OrchardBlockCoinErrorCode::Reward, "unexpected excessive-reward failure");
        std::cout << "block_coin_reward_status=Reward\n";
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        Check(argc == 6 || argc == 7,
              "usage: dinero_migration_block_fixture parent.snapshot balanced-block.bin balanced.bin extra-una.bin output.bin [overclaim-output.bin]");
        SelectParams(Chain::REGTEST);
        auto& params = MutableParams();
        params.regtest_enforce_pow = true;
        params.sixty_second_activation_height = 1;
        params.orchard_catalog_commitment_activation_height = params.orchard_activation_height;
        std::ifstream stream(argv[1], std::ios::binary);
        const auto source = ReadOrchardSnapshotFile(stream, std::filesystem::file_size(argv[1]), OrchardSnapshotProfile::Full);
        const auto& parent = source.orchard;
        const auto recorded = OrchardBlockCandidate::DecodeExact(Read(argv[2]));
        Check(parent.state.height == height - 1 && parent.state.pool_balance == 50000 &&
              parent.state.block_hash == recorded.Header().prev_block_hash && recorded.Transactions().size() == 2 &&
              parent.retirement.record.network_code == 2 && params.orchard_activation_height == 102,
              "wrong regtest parent");
        Check(parent.state.block_hash.GetHex() == "47319eba90ad768717a3fd119e9817014a269faf486ee8ac09d589ce88c91980" &&
              recorded.Header().GetHash().GetHex() == "335c49ca543839c3f904fdea6ab1eed5f7e3dedc0a6620cfc5021d4284b60635",
              "unexpected recorded parent or control");
        const auto balanced_frame = Read(argv[3]);
        const auto balanced = Assemble(parent, recorded, balanced_frame);
        Check(balanced.WireBytes() == recorded.WireBytes(), "balanced block did not reproduce byte for byte");
        CheckAuthorization(parent, balanced, false);
        const auto extra_frame = Read(argv[4]);
        const auto signed_frame = ParsedTransaction::DecodeExact(extra_frame, TransactionReadMode::StagedOrchard);
        Check(signed_frame.GetTxid().AsUint256().GetHex() == "8541b1e4668eeab06868a42d0d4f411a1ecdb964f00b738e96a05baea1b165b5",
              "expected the audit packet's signed one-extra-una frame");
        const auto excess = Assemble(parent, recorded, extra_frame);
        CheckAuthorization(parent, excess, true);
        std::ofstream output(argv[5], std::ios::binary);
        const auto& bytes = excess.WireBytes();
        output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        output.close();
        Check(output.good(), "cannot write excess block");
        if (argc == 7) {
            const auto overclaim = Assemble(parent, recorded, balanced_frame, 1);
            CheckRewardOverclaim(parent, overclaim);
            std::ofstream extra_output(argv[6], std::ios::binary);
            const auto& extra_bytes = overclaim.WireBytes();
            extra_output.write(reinterpret_cast<const char*>(extra_bytes.data()), extra_bytes.size());
            extra_output.close();
            Check(extra_output.good(), "cannot write overclaim block");
            std::cout << "overclaim_block=" << overclaim.Header().GetHash().GetHex() << '\n';
        }
        std::cout << "balanced_block_reproduced=" << balanced.Header().GetHash().GetHex()
                  << "\nexcess_block=" << excess.Header().GetHash().GetHex() << '\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
