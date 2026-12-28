# Option B audit remediation handoff

This addendum covers the `codex/option-b-audit-remediation` checkout, based on
the Option B audit revision `c4b01e3b5b7c7d8f56be5766ee7cd2804329bb1c`.
It does not change Option A. The protocol remains enabled only on regtest by
`include/consensus/dinero_shielded_profile.h`. The original cryptographic
argument and its independent-review obligation remain in [REVIEW.md](REVIEW.md).

## Findings and observed outcomes

| Finding | Change or check | Evidence and limit |
| --- | --- | --- |
| Competing migrations leave a stale pending reservation | Block connection now carries both historical exit and new-pool nullifiers into mempool conflict removal. | Two valid migrations of the same old note were placed on separate nodes. After one was mined at height 120, the observer removed the other and admitted and mined an independent private migration at 121. [Running-node result](evidence/stale-migration.json) · [test](../../../tests/integration/test_dinero_stale_migration_mempool.py). |
| An old Orchard transaction waits at the Option B fork | Connecting block 119, the last before the fork, now evicts pending old Orchard bodies and descendants, because no later block can take them, while keeping new-format bodies eligible. The pre-Orchard height-102 retirement remains covered. | `OrchardPoolConflicts` has eight passing cases, including both boundaries. The running-node test reproduced the old behavior against the prior daemon, then passed with the fix: the old transaction remained at 119, left at 120, and a new migration was mined at 121. Since v8.3.0's final form it already leaves at 119, and both tests check that; the saved result is from the earlier form. [Result](evidence/fork-pending-orchard.json) · [test](../../../tests/integration/test_dinero_fork_pending_orchard.py). |
| Valid blocks can be reported as unavailable | Detached verification now distinguishes failed authorization and coin rules from selected-state and lookup faults. Direct RPC and queued ingress retry local connection failures after a fresh capture, up to three attempts. | The one-extra-una block returns `Orchard authorization refused`; a miner overclaim returns `Orchard block coin rules refused`. Both are terminal, and the balanced block is accepted. The earlier intermittent local failure was not deterministically reproduced. Persistent local faults can still exhaust the bounded retry and require recovery or resubmission. |
| First Orchard block preparation may lose a race | Concurrent preparation now waits for the boundary-parent cache instead of returning unavailable on lock contention. | Twelve `OrchardParentService` cases pass, including an eight-thread first-cache build. Three fresh regtest nodes each served eight concurrent height-102 mining jobs and accepted the first Orchard block; their [result](evidence/first-boundary/result.json) and compressed daemon logs are saved. The original intermittent failure and its original log were not captured, so its exact cause remains unconfirmed. |
| Verifying keys were checked only in tests | Runtime verification computes the historical, exit and native pinned VK fingerprints once before accepting a private frame. A mismatch is a local verifier fault. | `cargo test --release --frozen --lib` passed 14 tests, including the fingerprint check. This pins the build's keys; it does not independently prove the circuits implement the intended statements. |
| Some named reserve controls were a model | The five Rust cases for historical spentness, funded replay/undo, equal public fields, post-migration spend and withdrawal are still model tests. The handoff labels them accordingly. | Node-level evidence now covers two migration conflicts, one-extra-una direct block rejection, miner overclaim and snapshot-started full and stateless rejection. These are samples of real node paths, not an exhaustive cryptographic proof. |
| Missing value-conservation and bootstrap cases | Added an excessive coinbase block, a storage-stage underflow with a later compensating deposit, and full and compact snapshot-started block replays. Python audit runners fail fast under `python -O`. | Core rejected the one-una miner overclaim at the same height-119 parent; reserve stayed 50,000 una and the balanced control ended at 31,748. A full snapshot node and a root-only stateless compact node independently rejected the one-extra-una block with the same reserve outcome. `OrchardStateStorage` passed. No node-level block with a valid proof and a debit exceeding a genuinely conserved reserve was constructed. [Miner result](evidence/miner-overclaim.json) · [snapshot result](evidence/snapshot-block-admission.json). |

The two signed migration candidates in the original packet have different
transaction IDs but spend the same historical nullifier. For the direct block
check, both candidates extend parent
`47319eba90ad768717a3fd119e9817014a269faf486ee8ac09d589ce88c91980`.
Core rejects the one-extra-una block
`47d00c9c5fa5000e45de295ae1c31e08ef41cb44c3de2992a684959c070f1ea4`.
The balanced block
`335c49ca543839c3f904fdea6ab1eed5f7e3dedc0a6620cfc5021d4284b60635`
passes on that same parent. The negative migration produces Rust ABI status 8,
`BindingSignature`; the excessive coinbase produces Core's `Reward` error.
These are separate checks of private value conservation and public miner fees.
The [direct block result](evidence/one-extra-una-block.json) records the precise
RPC outcome and reserve checkpoints.

## Released historical circuit provenance

The first backend commit, `7f5c0bc9116d50640f69b91a0118383fa3d1a3df`
on 24 September 2026, explicitly built the `FixedPostNu6_2` verifying key.
The backend source in every local `v8.2.0` through `v8.2.8` tag also selects
`FixedPostNu6_2` and does not select `InsecurePreNu6_2`. The published
[`v8.2.0` Linux Core package](https://github.com/DineroLabs/dinero-v8/releases/tag/v8.2.0)
was downloaded and matched GitHub's asset SHA-256:
`044cbbf0a00f69c7ec2758275112296badff8ff4d8a1c6750eb143a40adfb79f`.
Its package metadata identifies Core 8.2.0. The release's macOS arm64
provenance names source commit `249b5604def52ff6e1eb42ba265d60f98e7600e6`,
the commit to which the `v8.2.0` tag resolves. This verifies the published
artifact hash and declared source lineage. It does not attest to every
deployed node binary or independently recover the circuit key from those
binaries; obtain hashes and build attestations from live operators before
closing the historical-counterfeit question.

## Coverage and remaining coin-creation risk

The five model cases are
`migration_requires_unspent_historical_notes_and_a_funded_parent`,
`funded_blocks_reject_replays_and_disconnect_atomically`,
`different_migration_amounts_have_the_same_public_fields_and_reserve_delta`,
`migrate_existing_note_and_spend_restored_credit`, and
`entire_note_withdrawal_binds_the_destination_and_debits_the_reserve`.
They exercise Rust rules with controlled state, not a running node. The node
tests use actual block admission and stored reserve state. Their owners share
the implementation under audit and therefore are not an independent verifier.

No tested migration created value. That observation does not rule out a
malicious witness exploiting an unsound exit or credit circuit, a weakness in
the composed binding signature under a chosen aggregate key, a stale or
incorrect verifier build, or an old note counterfeit under a previously
deployed insecure historical verifier. The new runtime fingerprint rejects a
key mismatch in this build, but the proof-to-value argument and released
binary provenance still need independent review. The combined reserve bounds
public withdrawals; it cannot identify an unbacked private note if one is
accepted. Keep Option B at regtest until the cryptographic and release review
is complete.

Before any production decision, the external reviewer should independently
derive all three verifier statements and keys, assess the chosen-key balance
signature composition, and obtain the hashes of the binaries that validated
historical deposits on the live chain. A captured-log replay of the original
intermittent failure is still needed to prove its exact cause. The concurrent
cache regression and three live boundary logs narrow the known race. The final
light-wallet regression and artifact hashes are recorded in
[RELEASE_CANDIDATE.md](RELEASE_CANDIDATE.md).

The older C++ component suites `OrchardStateTransition` and
`OrchardTransactionContext` now use independently signed lock-time-zero
regtest fixtures at pre-fork heights 111 and 112. Both pass on the remediation
build, together with `OrchardStateStorage`. The original fixtures remain in
place for the other component tests.

## Reproduction on the remediation checkout

The later [internal assurance record](AI_ASSURANCE.md) traces the joint
balance proof, adds genuine-proof role-laundering tests, records a 20-node
regtest boundary run and preserves the preceding RPC reset. The owner has
waived a paid independent cryptographic review; the waiver does not close
the cryptographic coin-creation risk described above.

Use an offline Release build with `DINERO_SHIELDED_REGTEST_FORK=1`, the pinned
Rust source archive and `DINERO_ENABLE_COMPACT_REGTEST=ON`. The scripts use
isolated datadirs and enforced-PoW regtest. From the checkout root:

```sh
CARGO_NET_OFFLINE=true CARGO_HOME="$PWD/rust/shielded_fork/build/cargo-home" \
  CARGO_TARGET_DIR="$PWD/rust/shielded_fork/build/target" \
  cargo test --release --frozen --lib --manifest-path rust/shielded_fork/Cargo.toml
ctest --test-dir build -R '^Orchard(StateTransition|TransactionContext|StateStorage)$' --output-on-failure
build/test_assumeutxo_replay --gtest_filter='OrchardParentService.*'
python3 -B tests/integration/test_dinero_first_boundary_race.py build/dinerod build/migrate_shielded_datadir first-boundary --rounds 3
build/test_mempool_typed_package --gtest_filter='OrchardPoolConflicts.*'
python3 -B tests/integration/test_dinero_stale_migration_mempool.py build/dinerod build/migrate_shielded_datadir
python3 -B tests/integration/test_dinero_fork_pending_orchard.py build/dinerod build/migrate_shielded_datadir
python3 -B tests/integration/test_dinero_one_extra_una_block.py build/dinerod build/migrate_shielded_datadir build/dinero_migration_block_fixture evidence/one-extra-una --write-evidence fresh-block
python3 -B tests/integration/test_dinero_miner_overclaim.py build/dinerod build/migrate_shielded_datadir build/dinero_migration_block_fixture evidence/one-extra-una
python3 -B tests/integration/test_dinero_snapshot_block_admission.py build/dinerod build/migrate_shielded_datadir build/dinero_migration_block_fixture evidence/one-extra-una
```

The final three scripts use the original packet's `evidence/one-extra-una`
directory. The existing [REPRODUCE.md](REPRODUCE.md) explains how to recover
that packet and its frozen source archive. None of these tests runs on
mainnet or changes Option A.
