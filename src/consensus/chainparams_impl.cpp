#include "consensus/orchard_profile.h"
#include "consensus/dinero_shielded_release.h"
#include "consensus/release_profile.h"
// Canonical ChainParams implementation
// This is the ONLY file that defines g_chainParams and implements Params()
// All other chainparams*.cpp files MUST be deleted to prevent ODR violations

#include "consensus/chainparams.h"
#include "consensus/shielded/compact.h"
#include "consensus/chain_identity.h"
#include "consensus/chainparamsseeds.h"  // Phase D: generated fixed-seed list
#include "crypto/sha256.h"
#include <stdexcept>
#include <sstream>
#include <iomanip>

namespace dinero {

// ============================================================================
// LINK-TIME SENTINEL
// If this symbol is missing at link-time, the build MUST fail.
// If a duplicate implementation sneaks in, you'll get a duplicate symbol error.
// ============================================================================
extern "C" const char* kChainParamsImplTag =
    "chainparams_impl: src/consensus/chainparams_impl.cpp";

// ============================================================================
// MOTTO VERIFICATION (Proof-of-Authenticity)
// ============================================================================
// Official Dinero motto — v7 restart (April 17 2026)
// SHA256 hash for tamper-proof verification
static constexpr const char* DINERO_MOTTO = dinero::chain_bundle::GENESIS_MOTTO;
static constexpr const char* DINERO_MOTTO_SHA256 = "[compute at runtime]";

// ============================================================================
// COMPILE-TIME GENESIS VERIFICATION
// Prevents accidental genesis constant corruption at build time
// ============================================================================
static constexpr const char* EXPECTED_GENESIS_HASH =
    dinero::consensus::kMainnetGenesisHash.data();  // v7 genesis (from chain_bundle)
static constexpr const char* EXPECTED_MERKLE_ROOT =
    dinero::chain_bundle::GENESIS_MERKLE_ROOT;       // v7 merkle (from chain_bundle)

// CTV and CCV are one reviewed mainnet profile. A single constant prevents a
// partial-activation window from being introduced by changing only one field.
//
// AUTHORIZED 2026-08-30: CTV and CCV activate together at block 100,000 after
// the restarted review, exact-release mutation/resource gates, and physical
// three-host restart/reorg rehearsal. Keeping this as one constant prevents a
// partial-activation window from being introduced by changing only one field.
static constexpr uint32_t MAINNET_COVENANT_PROFILE_V1_HEIGHT = 100000;

// Operator-selected joint v8.2.0 boundary. All four consensus rules and the
// service cutoff must use this one height. The branch ID was generated from a
// cryptographic random source and is distinct from the isolated regtest ID 1.
static constexpr uint32_t MAINNET_V8113_HEIGHT = 150000;
static constexpr uint32_t MAINNET_ORCHARD_BRANCH_ID = 0x04b4ca97u;

// ============================================================================
// MAINNET PARAMETERS - Dinero Official Mainnet
// ============================================================================
static ChainParams g_mainnet = {
    .name = "mainnet",
    .hrp = "din",
    .magic = 0xD1A0C0DEu,  // Dinero mainnet P2P magic — v7 restart. CANONICAL SOURCE; all callers read via dinero::Params().magic.
    .rpc_port = 20998,     // Dinero mainnet RPC
    .http_port = 8080,
    .ws_port = 21001,
    .p2p_port = 20999,     // Dinero mainnet P2P
    .genesis_hash = std::string(dinero::consensus::kMainnetGenesisHash),  // v7 restart genesis
    .network_id = "main",
    .pow_limit_bits = 0x1d31ffce,  // 50× easier than Bitcoin genesis (CPU-friendly bootstrap)
    .target_spacing = 120,  // 2 minutes (Post-Utreexo ASERT)
    .retarget_interval = 720,   // ~1 day (720 blocks × 2 min) - matches bootstrapWindow
    .dust_threshold = 546,
    .min_relay_fee = 1000,  // 1000 una/kb
    .max_block_size = 1000000,  // 1MB
    .coinbase_maturity = 100,  // Standard Bitcoin maturity (100 confirmations)
    .pubkey_address_prefix = 0x00,
    .script_address_prefix = 0x05,
    .allow_min_difficulty = false,  // Production: Full difficulty enforcement
    .require_standard_txs = true,
    .mine_blocks_on_demand = false,

    // Deployed validator boundary; keep historical acceptance unchanged.
    .enforce_witness_commitment = true,
    .witness_commitment_enforcement_height = 10670,

    // Phase 11e: Bitcoin magic translation (OFF by default - safe)
    .enable_witness_magic_translation = false,       // NOT translated on mainnet
    .witness_magic_translation_height = UINT32_MAX,  // Never triggers

    // Confidential transaction activation (after genesis)
    .confidential_activation_height = 1,

    // BIP341 script paths retain their deployed height-1 behavior. The
    // transparent CTV/CCV profile activates atomically at block 100,000.
    // CSFS and TXHASH remain deliberately dormant pending separate
    // specifications, resource analysis, vectors, and assurance records.
    .taproot_scriptpath_activation_height = 1,
    .ctv_activation_height = MAINNET_COVENANT_PROFILE_V1_HEIGHT,
    .csfs_activation_height = UINT32_MAX,
    .txhash_activation_height = UINT32_MAX,
    .ccv_activation_height = MAINNET_COVENANT_PROFILE_V1_HEIGHT,

    // Shielded pool activation on mainnet — set 2026-04-27.
    // Direct mainnet activation; testnet phase skipped per
    // shielded_activation_plan.md (solo operator + 25/25 ctest
    // suite as soak proxy + fix-forward policy on the live chain).
    // Buffer: tip at decision time was 8602 → activation +48 blocks
    // ≈ ~8 hrs at typical 10-min mainnet cadence, enough to deploy
    // the binary across all 4 servers and watch a few blocks land
    // before the gate flips.
    .shielded_activation_height = 8650,

    // CONFIRMED-CRIT-05: public-input-bound shielded proof rule activates at 32300
    // (chosen as current_tip+1 at deploy time, 2026-05-30). Upgrade all fleet nodes
    // before this height; blocks < 32300 validate under the pre-fix rule (no real
    // shielded value existed under it), blocks >= 32300 require the bound rule.
    .shielded_input_binding_activation_height = 32300,

    // Shielded cv-binding activation + shielded epoch reset (hard-fork cutover),
    // MAINNET. Both MUST be equal (SelectParams invariant) and >= the input-
    // binding activation (32300). At height 61000 the shielded pool is discarded
    // to a fresh empty epoch (pre-cutover notes become unspendable) and cv-binding
    // is enforced from block 1 of the new epoch — closing the [input_binding, cv)
    // mint window by discarding the pre-cv-binding weak pool rather than carrying
    // it forward. The fork-aware binary MUST be deployed to every fleet node
    // BEFORE height 61000; a node still on an older binary at the cutover splits.
    .shielded_cv_binding_activation_height = 61000,
    // Operator-selected mainnet Auth cutover, 2026-09-09. This is a hard fork:
    // upgrade all validating nodes before 110000. Historical rules stay intact.
    .shielded_spend_auth_activation_height = 110000,
    .shielded_compact_activation_height = MAINNET_V8113_HEIGHT,
    .shielded_private_covenant_activation_height = 110000,
    .shielded_outgoing_recovery_activation_height = 110000,
    .shielded_spend_auth_epoch_reset_height = 110000,
    .shielded_epoch_reset_height = 61000,

    // Reject shielded coinbase bundles at the Auth cutover; coinbase funds
    // continue to use transparent outputs and their existing maturity rules.
    .shielded_coinbase_reject_activation_height = 110000,
    // Candidate-only F-C3 repair: all post-genesis blocks use one canonical
    // first-transaction shape, including newly presented historical forks.
    // Canonical history must be scanned through the deploy tip and existing
    // snapshot/journal profile compatibility resolved before deployment.
    .coinbase_structure_activation_height = 1,

    // Operator-selected DNRS cutover, 2026-09-09: mandatory coinbase
    // commitment and v5 snapshot authentication from block 111000.
    // Deliberately separate from the Auth epoch reset at 110000.
    // Upgrade validators, miners and snapshot consumers before this height.
    .state_commitment_activation_height = 111000,
    .contextual_locks_activation_height = 111000,
    .sixty_second_activation_height = MAINNET_V8113_HEIGHT,
    // Local snapshot acceptance policy, not a consensus finality guarantee.
    // A base needs 288 descendant headers on the selected best-work chain.
    .state_commitment_burial_depth = 288,

    .genesis = {
        .nVersion = 1,
        .nTime = 1776384000,  // 2026-04-17 00:00:00 UTC — v7 Genesis Restart
        .nBits = 0x1d31ffce,  // 50x easier than Bitcoin (reused from v5)
        .nNonce = 813915426,
        .genesisHashHex =
            std::string(EXPECTED_GENESIS_HASH),
        .merkleRootHex =
            std::string(EXPECTED_MERKLE_ROOT),
        .genesisCoinbaseHex =
            // 100 DIN burned via OP_RETURN (genesis), double commitment
            // Motto: "Dinero: Real Money For Free People - Post-Quantum Native. April 17 2026"
            "01000000010000000000000000000000000000000000000000000000000000000000000000"
            "ffffffff480044696e65726f3a205265616c204d6f6e657920466f7220467265652050"
            "656f706c65202d20506f73742d5175616e74756d204e61746976652e20417072696c20"
            "31372032303236ffffffff0100e40b5402000000496a4744696e65726f3a205265616c"
            "204d6f6e657920466f7220467265652050656f706c65202d20506f73742d5175616e74"
            "756d204e61746976652e20417072696c203137203230323600000000"
    },

    // ===========================================================================
    // ANTI-SELF-CHAIN SAFEGUARDS FOR MAINNET
    // ===========================================================================

    // ───────────────────────────────────────────────────────────────────────────
    // F.10.10: Minimum Chainwork Enforcement (Eclipse Attack Protection)
    // ───────────────────────────────────────────────────────────────────────────
    // WHAT: Reject chains that don't meet this cumulative proof-of-work threshold
    // WHY:  Prevents eclipse attacks during Initial Block Download (IBD)
    //       Attackers can't isolate a node and feed it a low-work fake chain
    //
    // UPDATE POLICY (Bitcoin Core standard):
    //   1. Update before EACH RELEASE (monthly/quarterly)
    //   2. Set to chainwork of block ~2 weeks before release date
    //   3. Verify against block explorer: cumulative_work(height - 4032)
    //   4. Format: 64-character hex string with 0x prefix
    //   5. NEVER set to 0 in production (disables protection entirely)
    //
    // CURRENT VALUE: Chainwork at block 1000 (set 2026-03-04 at height 1297)
    //   - Measured via getblockheader chainwork at height 1000
    //   - Update before each release to chainwork ~2 weeks behind tip
    //
    // ENFORCEMENT: See src/daemon/block_acceptor.cpp:1048-1061
    // ───────────────────────────────────────────────────────────────────────────
    // Set to the cumulative chainwork at height 210111, block
    // 0000001509aec43c7d13a2db60c9089fac31c2f3ce34c3e944083068b89691da (the base
    // of the published snapshot), well behind the live tip. Gated on the best HEADER
    // chain's total work (header-sync download/activation trigger), NOT per-block,
    // so the real chain's early sub-threshold blocks still connect. A snapshot is
    // loaded only once that chain reaches it. Also satisfies
    // the AssumeValid safety precondition (assumeValidHeight=13000).
    //
    // FORMAT: bare 64-char hex, NO "0x" prefix. CompareChainwork() requires exactly
    // 64 chars and compares against arith_uint256::GetHex() (which is bare-64); a
    // "0x"-prefixed value is 66 chars and makes CompareChainwork return 0 (invalid),
    // silently disabling the gate. (This was the prior latent bug — the value was
    // both zero AND 0x-prefixed.)
    .nMinimumChainWork = "0000000000000000000000000000000000000000000000000001c687584dfd0e",  // chainwork@210111 (bare 64-hex)

    // ───────────────────────────────────────────────────────────────────────────
    // F.10.9: AssumeValid Optimization (IBD Performance)
    // ───────────────────────────────────────────────────────────────────────────
    // WHAT: Nodes skip script verification for blocks below this height during IBD
    // WHY:  5-10x faster sync without sacrificing security
    //       Still validates: PoW, merkle roots, UTXOs, structure, chainwork
    //
    // SAFETY GUARANTEE: AssumeValid is ONLY safe because minimum chainwork (F.10.10)
    // prevents eclipse attacks. The combination is critical:
    //   1. Minimum chainwork ensures we're on the real chain (hard gate)
    //   2. AssumeValid skips expensive signatures (performance optimization)
    //   3. Without F.10.10, AssumeValid would be dangerous
    //
    // UPDATE POLICY (Bitcoin Core standard):
    //   1. Update before EACH RELEASE (monthly/quarterly)
    //   2. Set to block hash ~2 weeks before release date
    //   3. Set assumeValidHeight to match the block height
    //   4. Verify against block explorer (e.g., block 10000 → hash from explorer)
    //   5. Both defaultAssumeValid (hash) and assumeValidHeight (height) must match
    //   6. Use `-assumevalid=0` CLI flag to disable (for testing/auditing)
    //
    // CURRENT VALUE: Block 1200 (set 2026-03-04 at height 1292)
    //   - Nodes skip script verification for blocks 0-1200 during IBD
    //   - Update before each release to block ~2 weeks behind tip
    //
    // ENFORCEMENT: See src/daemon/block_acceptor.cpp:1063-1086
    //              See src/consensus/tx_validation.cpp:126-140
    // ───────────────────────────────────────────────────────────────────────────
    .defaultAssumeValid = "0000006f34bdfd52f0d61556175a3ccec56fc57428a1b04f7e012ee7e245c8a3",
    .assumeValidHeight = 13000,

    // DNS Seeds: Domain names that return IP addresses of active seed nodes.
    // DEPLOYMENT NOTE: Configure DNS A records:
    //   seed.dinerolabs.org  -> 92.118.190.62   (EU1, archival)
    //   seed2.dinerolabs.org -> 173.249.200.59  (SJ, archival)
    //   seed3.dinerolabs.org -> 172.93.167.32   (NA, archival)
    //
    // seed1.dinerolabs.org and the legacy dinero-coin.com seeds are omitted from
    // new binaries because the LA/VA/CN-era endpoints were retired in June 2026.
    .vSeeds = {
        "seed.dinerolabs.org",
        "seed2.dinerolabs.org",
        "seed3.dinerolabs.org",
    },

    // Fixed Seeds: hardcoded fallback IP:port combinations. Last-resort
    // when peers.dat is empty AND DNS seeds are unreachable AND no
    // -addnode is set. Generated by contrib/seeds/generate-seeds.py
    // from contrib/seeds/seeds_main.txt (Phase D of v8 peer-discovery).
    // Edit seeds_main.txt, re-run the generator, commit both files.
    .vFixedSeeds = dinero::consensus::kFixedSeedsMainnet,

    // ═══════════════════════════════════════════════════════════════════════════
    // CHECKPOINTS: Anti-Reorg & Fake Chain Protection
    // ═══════════════════════════════════════════════════════════════════════════
    // Checkpoints prevent reorgs past these blocks and reject chains that don't
    // match these hashes. This protects against 51% attacks and fake chains.
    //
    // HOW TO ADD CHECKPOINTS:
    //   1. Run: ./tools/get_checkpoint_hashes.sh
    //   2. Copy the output hashes to this list
    //   3. Rebuild binaries: cd build && make -j8
    //   4. Deploy to all nodes (Mac + Linux)
    //
    // WHEN TO ADD CHECKPOINTS:
    //   - Add checkpoint every ~1000 blocks for mature chains
    //   - Add after major milestones (10k, 20k, 50k blocks)
    //   - Update before major releases
    // ═══════════════════════════════════════════════════════════════════════════
    .vCheckpoints = {
        // v7 restart genesis (April 17 2026)
        {0,    std::string(dinero::consensus::kMainnetGenesisHash)},  // Genesis (v7 restart)
        // Dinero v1 trust anchor. Verified across CN/LA/VA/MO/Dell/Mac on 2026-05-03.
        // Utreexo root at this height:
        //   eca67bc825cadefab2561f48e82a00342016d1f3ad905bb277283d38de0bd54c
        // Chainwork at this height:
        //   0x000000000000000000000000000000000000000000000000000001198ed06efa
        {13000, "0000006f34bdfd52f0d61556175a3ccec56fc57428a1b04f7e012ee7e245c8a3"},
    },
    .release_v8113_activation_height = MAINNET_V8113_HEIGHT,
    .orchard_activation_height = MAINNET_V8113_HEIGHT,
    .orchard_branch_id = MAINNET_ORCHARD_BRANCH_ID,
    // Owner-selected v8.2.0 fork: authenticate the parent catalog from the
    // first Orchard block. Testnet cutover remains separately coordinated.
    .orchard_catalog_commitment_activation_height = MAINNET_V8113_HEIGHT,
};

// ============================================================================
// TESTNET PARAMETERS
// ============================================================================
static ChainParams g_testnet = {
    .name = "testnet",
    .hrp = "tdin",
    .magic = 0xDAB5BFFAu,  // Dinero testnet P2P magic. CANONICAL SOURCE; all callers read via dinero::Params().magic.
    .rpc_port = 20998,     // Dinero testnet RPC
    .http_port = 18080,
    .ws_port = 18081,
    .p2p_port = 21000,     // Dinero testnet P2P
    .genesis_hash = std::string(dinero::consensus::kTestnetGenesisHash),  // Phase M.0: updated with corrected merkle
    .network_id = "test",
    .pow_limit_bits = 0x1d31ffce,  // 50× easier than Bitcoin genesis (matches mainnet)
    .target_spacing = 120,  // 2 minutes (ASERT optimized)
    .retarget_interval = 720,   // ~1 day (720 blocks × 2 min) - matches bootstrapWindow
    .dust_threshold = 546,
    .min_relay_fee = 1000,  // 1000 una/kb
    .max_block_size = 1000000,  // 1MB
    .coinbase_maturity = 100,  // Standard Bitcoin maturity (100 confirmations)
    .pubkey_address_prefix = 0x6f,
    .script_address_prefix = 0xc4,
    .allow_min_difficulty = true,
    .require_standard_txs = true,
    .mine_blocks_on_demand = false,

    // Deployed validator boundary; keep historical acceptance unchanged.
    .enforce_witness_commitment = true,
    .witness_commitment_enforcement_height = 10670,

    // Phase 11e: Bitcoin magic translation (OFF by default - safe)
    .enable_witness_magic_translation = false,       // NOT translated on testnet
    .witness_magic_translation_height = UINT32_MAX,  // Never triggers

    // Confidential transaction activation (immediately on testnet)
    .confidential_activation_height = 0,

    .taproot_scriptpath_activation_height = 200,
    .ctv_activation_height = UINT32_MAX,
    .csfs_activation_height = UINT32_MAX,
    .txhash_activation_height = UINT32_MAX,
    .ccv_activation_height = UINT32_MAX,

    // Shielded pool — testnet phase parked.
    // Solo operator + fix-forward-on-mainnet policy made the
    // testnet → soak → mainnet pipeline obsolete. Testnet stays
    // gated indefinitely; if testnet is ever brought up again
    // (cross-impl parity, third-party testers), pick a real height
    // here. See docs/specs/shielded_activation_plan.md.
    .shielded_activation_height = UINT32_MAX,

    // Reject a coinbase carrying a shielded bundle, TESTNET: active from
    // genesis. Deliberately NOT left dormant like the gates above. Those may
    // stay inert here because shielded itself is parked on testnet; this rule
    // constrains coinbase SHAPE and is independent of shielded activation, so
    // leaving it at UINT32_MAX would mean testnet never exercises it at all.
    .shielded_coinbase_reject_activation_height = 0,
    .coinbase_structure_activation_height = UINT32_MAX,

    // state_commitment_v1, TESTNET: DORMANT — snapshot-trust activation is a
    // separate policy from shielded-transaction activation, and neither
    // testnet height may be selected before the mainnet governance gates
    // close (a testnet dry-run would come first, but picking its height is
    // part of that same reviewed change, not this dormant wiring).
    .state_commitment_activation_height = UINT32_MAX,
    // PROVISIONAL test value — see the mainnet comment.
    .state_commitment_burial_depth = 48,

    .genesis = {
        .nVersion = 1,
        .nTime = 1296688602,
        .nBits = 0x1d00ffff,
        .nNonce = 0,
        .genesisHashHex = std::string(dinero::consensus::kTestnetGenesisHash),  // Phase M.0: recomputed with correct merkle
        .merkleRootHex = "31557821c35a8c6d91fba33f422d3fdce9a12d0aaf348c23e2990d837c6e6827",  // Phase M.0 fix: byte order corrected (testnet)
        .genesisCoinbaseHex =
            // Testnet genesis coinbase tx
            // Message: "Dinero Testnet Genesis - Testing Network 2025"
            "01000000010000000000000000000000000000000000000000000000000000000000000000"
            "ffffffff2f002d44696e65726f20546573746e65742047656e65736973202d2054657374"
            "696e67204e6574776f726b2032303235ffffffff030000000000000000156a1344696e65"
            "726f2047656e65736973204275726e0003164e020000000200ac00407a10f35a00001600"
            "147e0027e0e55eaacd520b5792d6dc61a10464939300000000"
    }
};

// ============================================================================
// REGTEST PARAMETERS - EASY DIFFICULTY FOR INSTANT TESTING
// ============================================================================
// Helper function to initialize regtest genesis params (workaround for std::string in static init)
static GenesisParams CreateRegtestGenesis() {
    GenesisParams g;
    g.nVersion = 1;
    // Regtest uses SAME canonical genesis as mainnet for consistency
    g.nTime = 1776384000;  // 2026-04-17 00:00:00 UTC — v7 Genesis Restart
    g.nBits = 0x1d31ffce;
    g.nNonce = 813915426;
    g.genesisHashHex = std::string(EXPECTED_GENESIS_HASH);
    g.merkleRootHex = std::string(EXPECTED_MERKLE_ROOT);
    g.genesisCoinbaseHex = std::string(
        "01000000010000000000000000000000000000000000000000000000000000000000000000"
        "ffffffff480044696e65726f3a205265616c204d6f6e657920466f7220467265652050"
        "656f706c65202d20506f73742d5175616e74756d204e61746976652e20417072696c20"
        "31372032303236ffffffff0100e40b5402000000496a4744696e65726f3a205265616c"
        "204d6f6e657920466f7220467265652050656f706c65202d20506f73742d5175616e74"
        "756d204e61746976652e20417072696c203137203230323600000000"
    );
    return g;
}

static ChainParams g_regtest = {
    .name = "regtest",
    .hrp = "rdin",                    // DIFFERENT from mainnet (rdin vs din) - prevents address confusion
    .magic = 0xFABFB5DAu,             // Dinero regtest P2P magic. CANONICAL SOURCE; all callers read via dinero::Params().magic.
    .rpc_port = 20996,                // DIFFERENT RPC port (20996 vs 20998)
    .http_port = 18880,               // DIFFERENT HTTP port
    .ws_port = 18881,                 // DIFFERENT WebSocket port
    .p2p_port = 21001,                // DIFFERENT P2P port (21001 vs 20999)
    .genesis_hash = std::string(dinero::consensus::kRegtestGenesisHash),  // Same canonical genesis as mainnet (v4)
    .network_id = "regtest",          // DIFFERENT network ID
    .pow_limit_bits = 0x207fffff,     // VERY EASY difficulty for instant mining
    .target_spacing = 120,            // 2 minutes (same as mainnet for ASERT testing)
    .retarget_interval = 144,         // Shorter for testing
    .dust_threshold = 546,
    .min_relay_fee = 1000,            // 1000 una/kb
    .max_block_size = 1000000,        // 1MB
    .coinbase_maturity = 10,          // Regtest: Faster maturity for testing (vs 100 for mainnet)
    .pubkey_address_prefix = 0x6f,    // Same as testnet (prevents mainnet address confusion)
    .script_address_prefix = 0xc4,    // Same as testnet (prevents mainnet address confusion)
    .allow_min_difficulty = true,     // Allow instant mining
    .require_standard_txs = false,    // Allow non-standard txs for testing
    .mine_blocks_on_demand = true,    // Enable instant block generation

    // Deployed validator boundary; tests may override through MutableParams().
    .enforce_witness_commitment = true,
    .witness_commitment_enforcement_height = 10670,

    // Phase 11e: Bitcoin magic translation (OFF by default, configurable for tests)
    .enable_witness_magic_translation = false,       // NOT translated by default
    .witness_magic_translation_height = UINT32_MAX,  // Never triggers (tests override)

    // Confidential transaction activation (immediately on regtest)
    .confidential_activation_height = 0,

    // Regtest activates reviewed primitives early so boundary and end-to-end
    // tests can exercise them. Unspecified CSFS/TXHASH stay dormant.
    .taproot_scriptpath_activation_height = 20,
    .ctv_activation_height = 20,
    .csfs_activation_height = UINT32_MAX,
    .txhash_activation_height = UINT32_MAX,
    .ccv_activation_height = 20,

    // Shielded pool: active from genesis on regtest so unit tests
    // exercise the full pipeline without needing to override.
    .shielded_activation_height = 0,

    // CONFIRMED-CRIT-05: bound shielded-proof rule active from genesis on regtest, so
    // tests exercise the secure rule end-to-end.
    .shielded_input_binding_activation_height = 0,

    // Audit Critical #1: cv-binding left inert (UINT32_MAX) on regtest so the
    // existing shielded test corpus, which produces legacy (non-cv) proofs,
    // keeps validating. The cv-binding boundary is exercised directly by
    // test_shielded_cv_binding via a hand-built ValidationContext.
    .shielded_cv_binding_activation_height = UINT32_MAX,

    // Reject a coinbase carrying a shielded bundle, REGTEST: active from
    // genesis so the rule is exercised end-to-end by tests.
    .shielded_coinbase_reject_activation_height = 0,
    .coinbase_structure_activation_height = 1,

    // state_commitment_v1, REGTEST: active from height 1 — NOT 0, because the
    // genesis coinbase carries no DNRS commitment; activating at 0 would make
    // genesis invalid (or demand an exemption nobody has tested). Height 1
    // lets tests exercise enforcement end-to-end from the first mined block.
    .state_commitment_activation_height = 1,
    .contextual_locks_activation_height = 111000,
    // PROVISIONAL test value — small enough for integration tests to mine past.
    .state_commitment_burial_depth = 8,

    .genesis = CreateRegtestGenesis(),
#ifdef DINERO_SHIELDED_REGTEST_FORK
    .orchard_activation_height = 102,
    .orchard_branch_id = 1,
#endif
};

// ============================================================================
// RUNTIME GENESIS INTEGRITY VERIFICATION
// Verify genesis constants match expected values at initialization
// Note: C++ static_assert cannot work with ChainParams struct initialization
// because std::string is not a constexpr type. Runtime validation in main() provides
// equivalent protection and catches mismatches before chain operations begin.
// ============================================================================

// ============================================================================
// CONSENSUS CHECKSUM FUNCTION
// Compute a deterministic hash of critical consensus parameters
// ============================================================================

static std::string Checksum(const ChainParams& params, bool with_dinero_pool) {
    std::ostringstream ss;
    // Field names and separators prevent ambiguous concatenation. This checksum
    // is an operator drift detector, so newly-authoritative activation heights
    // must be represented explicitly.
    ss << "consensus-checksum-v2\n"
       << "target_spacing=" << params.target_spacing << '\n'
       << "sixty_second_activation_height=" << params.sixty_second_activation_height << '\n'
       << "retarget_interval=" << params.retarget_interval << '\n'
       << "pow_limit_bits=" << params.pow_limit_bits << '\n'
       << "genesis_time=" << params.genesis.nTime << '\n'
       << "genesis_bits=" << params.genesis.nBits << '\n'
       << "genesis_nonce=" << params.genesis.nNonce << '\n'
       << "genesis_hash=" << params.genesis.genesisHashHex << '\n'
       << "genesis_merkle=" << params.genesis.merkleRootHex << '\n'
       << "taproot_scriptpath_height="
       << params.taproot_scriptpath_activation_height << '\n'
       << "ctv_height=" << params.ctv_activation_height << '\n'
       << "csfs_height=" << params.csfs_activation_height << '\n'
       << "txhash_height=" << params.txhash_activation_height << '\n'
       << "ccv_height=" << params.ccv_activation_height << '\n'
       // Consensus-authoritative once set; represented while dormant so the
       // checksum changes LOUDLY the moment any fleet member runs a binary
       // that selects a height. Burial depth is deliberately absent: it is
       // node-local acceptance policy, not block validity.
       << "state_commitment_height="
       << params.state_commitment_activation_height << '\n'
       << "contextual_locks_height=" << params.contextual_locks_activation_height << '\n'
       // Fleet drift detection must cover the shielded cutovers as well.
       << "shielded_activation_height=" << params.shielded_activation_height << '\n'
       << "shielded_input_binding_activation_height=" << params.shielded_input_binding_activation_height << '\n'
       << "shielded_cv_binding_activation_height=" << params.shielded_cv_binding_activation_height << '\n'
       << "shielded_epoch_reset_height=" << params.shielded_epoch_reset_height << '\n'
       << "shielded_spend_auth_activation_height=" << params.shielded_spend_auth_activation_height << '\n'
       << "shielded_spend_auth_epoch_reset_height=" << params.shielded_spend_auth_epoch_reset_height << '\n'
       << "shielded_private_covenant_activation_height=" << params.shielded_private_covenant_activation_height << '\n'
       << "shielded_outgoing_recovery_activation_height=" << params.shielded_outgoing_recovery_activation_height << '\n'
       << "shielded_coinbase_reject_activation_height=" << params.shielded_coinbase_reject_activation_height << '\n'
       << "enforce_witness_commitment="
       << params.enforce_witness_commitment << '\n'
       << "witness_commitment_height="
       << params.witness_commitment_enforcement_height << '\n';

    // Preserve dormant network fingerprints. Once scheduled, compact v1 and
    // its height must participate in drift detection on every network.
    if (params.shielded_compact_activation_height != UINT32_MAX) {
        ss << "compact-shielded-v1\n"
           << "shielded_compact_activation_height="
           << params.shielded_compact_activation_height << '\n';
    }

    // A dormant mainnet/testnet value must preserve the existing handshake
    // fingerprint. Once scheduled, a different validity boundary is visible
    // to fleet peers and operator drift checks.
    if (params.coinbase_structure_activation_height != UINT32_MAX) {
        ss << "coinbase_structure_height="
           << params.coinbase_structure_activation_height << '\n';
    }

    if (params.release_v8113_activation_height != UINT32_MAX) {
        ss << "release_profile=" << consensus::kReleaseProfileV8113 << '\n'
           << "release_activation_height=" << params.release_v8113_activation_height << '\n';
    }

    // Orchard's signing domain is consensus-authoritative at a scheduled
    // boundary. Include both values in fleet drift detection while retaining
    // the exact historical checksum of dormant profiles.
    if (const auto network = consensus::ShieldedNetworkCode(params);
        with_dinero_pool && consensus::DineroShieldedHeight(network) != consensus::kDineroUnscheduled)
        ss << "dinero_shielded_private_height=" << consensus::DineroShieldedHeight(network) << '\n'
           << "dinero_shielded_withdrawal_height=" << consensus::DineroWithdrawalHeight(network) << '\n'
           << "dinero_shielded_private_upgrade=" << consensus::kDineroShieldedUpgrade << '\n';
    if (params.orchard_activation_height != UINT32_MAX) {
        ss << "orchard_profile=v1\n"
           << "orchard_activation_height=" << params.orchard_activation_height << '\n'
           << "orchard_branch_id=" << params.orchard_branch_id << '\n';
    }
    if (params.orchard_catalog_commitment_activation_height != UINT32_MAX) {
        ss << "orchard_catalog_commitment_profile=DNORST02\n"
           << "orchard_catalog_commitment_activation_height="
           << params.orchard_catalog_commitment_activation_height << '\n';
    }

    // Preserve all existing network fingerprints when the mode is disabled.
    // Include compact activation and maturity in the isolated profile identity.
    if (params.regtest_enforce_pow) {
        ss << "regtest-pow-profile-v1\n"
           << "compact_height=" << params.shielded_compact_activation_height << '\n'
           << "coinbase_maturity=" << params.coinbase_maturity << '\n';
    }
    auto str = ss.str();
    std::vector<uint8_t> data(str.begin(), str.end());

    crypto::CSHA256 hash;
    hash.Write(data.data(), data.size());
    auto result = hash.Finalize();

    // Convert to hex string
    std::ostringstream hexStream;
    hexStream << std::hex << std::setfill('0');
    for (auto byte : result) {
        hexStream << std::setw(2) << static_cast<int>(byte);
    }
    return hexStream.str();
}

std::string ConsensusChecksum(const ChainParams& params) { return Checksum(params, true); }
std::string consensus::StoredDataChecksum(const ChainParams& params) { return Checksum(params, false); }

// ============================================================================
// ACTIVE CHAIN STATE
// ============================================================================
static const ChainParams* g_active = &g_mainnet;  // Default to mainnet
static bool g_paramsSelected = false;

// ============================================================================
// PUBLIC API IMPLEMENTATION
// ============================================================================

namespace detail {

const ChainParams& ParamsImpl() {
    // Lazy init regtest genesis if selected (workaround for std::string in static init)
    if (g_active == &g_regtest && g_regtest.genesis.merkleRootHex.empty()) {
        auto g = CreateRegtestGenesis();
        g_regtest.genesis.nVersion = g.nVersion;
        g_regtest.genesis.nTime = g.nTime;
        g_regtest.genesis.nBits = g.nBits;
        g_regtest.genesis.nNonce = g.nNonce;
        g_regtest.genesis.genesisHashHex = g.genesisHashHex;
        g_regtest.genesis.merkleRootHex = g.merkleRootHex;
        g_regtest.genesis.genesisCoinbaseHex = g.genesisCoinbaseHex;
    }
    return *g_active;
}

} // namespace detail

// Chain-parameter preconditions, checked against a CANDIDATE rather than the
// active globals.
//
// These must run before SelectParams() publishes anything. g_active and
// g_paramsSelected are process-wide, so committing them and then throwing would
// leave Params(), GetActiveChain(), MutableParams(), and IsChainSelected() all
// reporting a chain that consensus had just rejected. Taking
// `const ChainParams&` rather than reading the globals is what makes that
// mistake impossible to reintroduce -- there is no global here to read.
static void ValidateChainParams(const ChainParams& params) {
    if (!consensus::OrchardProfileConfigurationValid(params))
        throw std::runtime_error("invalid chainparams: Orchard height/branch must be explicit and coupled to the public release");
    if (!consensus::ReleaseProfileConfigurationValid(params))
        throw std::runtime_error("invalid chainparams: joint release requires matching compact, timing and service heights");
    if (!consensus::shielded::CompactActivationConfigurationValid(params)) {
        throw std::runtime_error(
            "invalid chainparams: compact shielded activation must follow "
            "the bound recipient-authority profile and its existing resets");
    }
    // An activated covenant opcode is only meaningful inside an active BIP341
    // script path. Fail startup if a future chain edit would create a covenant
    // boundary before (or without) script-path activation.
    const auto covenant_precedes_script_path = [&](uint32_t height) {
        return height != UINT32_MAX &&
               (params.taproot_scriptpath_activation_height == UINT32_MAX ||
                height < params.taproot_scriptpath_activation_height);
    };
    if (covenant_precedes_script_path(params.ctv_activation_height) ||
        covenant_precedes_script_path(params.csfs_activation_height) ||
        covenant_precedes_script_path(params.txhash_activation_height) ||
        covenant_precedes_script_path(params.ccv_activation_height)) {
        throw std::logic_error(
            "covenant activation cannot precede Taproot script-path activation");
    }

    // cv-binding audit invariant (NECESSARY, not sufficient): cv-binding must
    // not activate before input-binding. The cv circuit is only meaningful when
    // public-input binding is on (VerifySpendProof passes `bind` and `cv_bound`
    // separately; if cv activated first, the cv circuit would run with
    // bind_public_inputs=false and a prover could present an arbitrary cv,
    // defeating cv-binding entirely). So enforce cv_bound => bind.
    //
    // ACTIVATION-WINDOW GAP — how it was closed, and the rule for any new chain.
    // Because input-binding is fixed historically (mainnet 32300), any cv height
    // is > input height, leaving the window [input_height, cv_height) where
    // balance is enforced over cv but cv is NOT yet bound to the note value. In
    // that window an output can commit cm(val=X) while cv=Commit(0) — the binding
    // sig balances it at zero cost and the note stays spendable after activation
    // (mint-from-nothing across the transition). Activating cv-binding does NOT
    // retroactively close this. The ONLY full closures are cv_height==input_height
    // or a coordinated cutover / shielded-pool reset at activation that treats
    // pre-activation shielded value as suspect.
    //
    // MAINNET took the second route and the window is CLOSED: [32300, 61000)
    // existed, and at height 61000 the shielded epoch reset discarded the entire
    // pre-cutover pool (those notes are unspendable) while cv-binding began at
    // block 1 of the fresh epoch. The reset == cv-binding invariant enforced just
    // below is what makes that structural rather than a matter of timing.
    // TESTNET leaves input-binding dormant (UINT32_MAX), so no
    // balance-enforced-over-unbound-cv regime exists there at all. REGTEST runs
    // input=0 with cv/reset dormant by default and drives the cutover through the
    // REGTEST-only --consensus-shielded-epoch-reset-height override; it carries no
    // real value.
    //
    // ⚠️ Any NEW chain that sets a cv height above its input height MUST pair it
    // with a pool reset at the same height. Do that in the activation plan, not
    // here — this check only enforces the ordering, never the closure.
    if (params.shielded_cv_binding_activation_height <
        params.shielded_input_binding_activation_height) {
        throw std::runtime_error(
            "invalid chainparams: shielded_cv_binding_activation_height must be >= "
            "shielded_input_binding_activation_height");
    }

    // The shielded epoch reset must coincide with cv-binding activation: the pool
    // is discarded and cv-binding is enforced from block 1 of the new epoch, so no
    // window can exist where balance is enforced over cv while cv is still unbound.
    if (params.shielded_epoch_reset_height !=
        params.shielded_cv_binding_activation_height) {
        throw std::runtime_error(
            "invalid chainparams: shielded_epoch_reset_height must equal "
            "shielded_cv_binding_activation_height");
    }

    // The spend-authority circuit is a STRICT SUPERSET of the cv-bound one: it
    // adds the pk_d = s·G ownership proof on top of every cv-bound constraint.
    // An auth-without-cv variant would prove ownership while leaving value
    // unbound, reopening the mint-from-nothing hole cv-binding closed. Enforce
    // the ordering here so no chain can be configured into that combination.
    if (params.shielded_spend_auth_activation_height <
        params.shielded_cv_binding_activation_height) {
        throw std::runtime_error(
            "invalid chainparams: shielded_spend_auth_activation_height must be "
            ">= shielded_cv_binding_activation_height");
    }

    if (params.shielded_spend_auth_epoch_reset_height !=
        params.shielded_spend_auth_activation_height) {
        throw std::runtime_error(
            "invalid chainparams: shielded_spend_auth_epoch_reset_height must "
            "equal shielded_spend_auth_activation_height");
    }

    if (params.shielded_private_covenant_activation_height != UINT32_MAX &&
        (params.shielded_spend_auth_activation_height == UINT32_MAX ||
         params.shielded_private_covenant_activation_height < params.shielded_spend_auth_activation_height)) {
        throw std::runtime_error("private covenants require spend authority at or before activation");
    }

    if (params.shielded_outgoing_recovery_activation_height != UINT32_MAX &&
        (params.shielded_spend_auth_activation_height == UINT32_MAX ||
         params.shielded_outgoing_recovery_activation_height <
             params.shielded_spend_auth_activation_height)) {
        throw std::runtime_error(
            "invalid chainparams: shielded_outgoing_recovery_activation_height "
            "must be dormant or >= shielded_spend_auth_activation_height");
    }

    if (params.shielded_spend_auth_epoch_reset_height != UINT32_MAX &&
        params.shielded_spend_auth_epoch_reset_height ==
            params.shielded_epoch_reset_height) {
        throw std::runtime_error(
            "invalid chainparams: spend-auth and cv-binding epoch resets must "
            "be distinct");
    }
}

void SelectParams(Chain chain) {
    // Resolve the candidate WITHOUT touching the published globals.
    const ChainParams* candidate = nullptr;
    switch (chain) {
        case Chain::MAINNET:
            candidate = &g_mainnet;
            break;
        case Chain::TESTNET:
            candidate = &g_testnet;
            break;
        case Chain::REGTEST:
            // Lazy initialize regtest genesis (workaround for std::string in static init).
            // This initializes the CANDIDATE, it does not select it: the genesis
            // fields are idempotent and independent of the checks below, so a
            // later rejection still leaves no chain published.
            if (g_regtest.genesis.merkleRootHex.empty()) {
                g_regtest.genesis = CreateRegtestGenesis();
            }
            candidate = &g_regtest;
            break;
        default:
            throw std::invalid_argument("Unknown chain");
    }

    // Throws on any violated precondition. Runs BEFORE the commit below, so a
    // rejected chain never becomes observable through Params(), GetActiveChain(),
    // MutableParams(), or IsChainSelected().
    ValidateChainParams(*candidate);

    // Commit. Nothing above this line mutates g_active or g_paramsSelected.
    g_active = candidate;
    g_paramsSelected = true;
}

Chain GetActiveChain() {
    if (!g_paramsSelected) {
        throw std::runtime_error("Chain parameters not selected. Call SelectParams() first.");
    }
    if (g_active == &g_mainnet) return Chain::MAINNET;
    if (g_active == &g_testnet) return Chain::TESTNET;
    if (g_active == &g_regtest) return Chain::REGTEST;
    throw std::runtime_error("Internal error: unknown active chain");
}

std::string ChainToString(Chain chain) {
    switch (chain) {
        case Chain::MAINNET: return "mainnet";
        case Chain::TESTNET: return "testnet";
        case Chain::REGTEST: return "regtest";
        default: throw std::invalid_argument("Unknown chain");
    }
}

Chain StringToChain(const std::string& chain_str) {
    if (chain_str == "mainnet" || chain_str == "main") return Chain::MAINNET;
    if (chain_str == "testnet" || chain_str == "test") return Chain::TESTNET;
    if (chain_str == "regtest") return Chain::REGTEST;
    throw std::invalid_argument("Unknown chain: " + chain_str);
}

bool IsChainSelected() {
    return g_paramsSelected;
}

// ============================================================================
// TEST-ONLY MUTABLE ACCESSOR
// ============================================================================
// WARNING: This function is for testing ONLY. Do not use in production code.
// It allows tests to modify chain parameters like the ZK kill-switch.
// Note: Always compiled, but only called by test code.

ChainParams& MutableParams() {
    if (!g_paramsSelected) {
        throw std::runtime_error("Chain parameters not selected. Call SelectParams() first.");
    }
    return *const_cast<ChainParams*>(g_active);
}

const std::string& HrpForActiveNetworkRef() {
    return g_active->hrp;
}

} // namespace dinero
