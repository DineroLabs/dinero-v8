# Option B internal assurance, no external cryptographic review

The owner has said that an independent paid cryptographic review will not be
commissioned. This record separates code observations, adversarial tests, and
cryptographic assumptions. It does not certify the absence of coin creation.
All dynamic testing in this record uses isolated regtest nodes. Option A is in
a different checkout.

## Value-conservation claim

For each accepted migration let `X` be the value of historically spendable
notes consumed, `Y` the value of native notes created, and `f` the public fee.
The desired integer statement is `X = Y + f`, although `X` and `Y` remain
private. The exit and credit circuits expose value commitments with the same
Pallas value and randomness bases `V` and `R`. The verifier forms
`B = sum(exit cv_net) + sum(credit cv_net) - f V` and verifies one RedPallas
binding signature under `B`. If the proofs extract consistent openings, a
signature under the prover-selected `B` extracts its discrete logarithm to
base `R`, and the value commitment is binding, then a nonzero `X-Y-f` would
give two openings of the same commitment. Those are assumptions, not facts
established by regtest. The construction follows the [Orchard balance
argument](https://zips.z.cash/protocol/protocol.pdf#orchardbalance), extended
here to two role-specific proof suites and one joint signature.

The wire caps each leg at eight actions and the fee at 26,542,800,000,000,000
una. Each circuit-constrained note value is an unsigned 64-bit integer.
Thus `|X-Y-f| <= 8(2^64-1)+MAX_MONEY < 2^68`, far below half the Pallas scalar
order. This rules out ordinary modular wraparound **conditional on the
constraints and action-count checks actually being enforced**.

## Code trace and result

| Obligation | Observed path | Assessment |
| --- | --- | --- |
| Role and count | `src/{exit,native}.rs` select distinct leg tags and `FixedPostNu6_2`; `src/leg.rs` decodes 1–8 actions, fixes the role flags in proof instances, and rejects duplicate nullifiers within a leg. | Source path found. Both genuine-proof role-laundering tests now reject with `Status::Proof`. |
| Note values and public commitments | The shared Orchard Action circuit copies `v_old` and `v_new` into both NoteCommit gadgets and the Orchard gate. NoteCommit recomposes a 64-bit value from constrained 8-, 50-, and 6-bit pieces. `ScalarFixedShort` constrains the signed net value; the value-commitment point's coordinates are constrained to the public instance. The gate forces `v_new=0` when outputs are disabled, or `v_old=0` when spends are disabled. | The visible wiring supports the claim. This is code tracing, not an independent constraint-system proof. |
| Shared bases and keys | `migration_binding_key` sums both suites' canonical `cv_net` points and subtracts a zero-blind fee commitment. The wallet adds the two blinding shares. The existing base comparison covers zero, positive, negative and `u64::MAX` samples. Runtime `fingerprint::check()` pins historical, exit and native verifying-key representations before the FFI accepts a private frame. | Cross-suite bytes and build identity are checked. A fingerprint does not prove that a key enforces the intended statement. |
| Authorization transcript | `signing_digest` includes network, genesis, upgrade, kind, fee, payout where present, and ordered role-separated effects. `Transaction::verify_authorizations` checks the joint signature, each spend signature and each leg proof. Core's `VerifyOrchardAuthorizations` reaches `NativeDigest(domain,true)` before it constructs a verified result for block coins and state. | The inspected full-node path verifies the exact frame. Existing direct block and snapshot-started node tests exercise this path. |
| Chain state | Core checks historical and native nullifiers, selected anchors, per-transaction reserve flows and the miner's fee claim. The reserve changes by the public fee for a migration and by payout plus fee for a withdrawal. | Existing regtest blocks reject one excess private credit and one excess miner claim; the balanced controls pass. This is sampled behavior, not a proof of every witness. |

Paths above are relative to `rust/shielded_fork` unless prefixed by `Core`.
The circuit sources are generated under `build/deps/{exit-orchard,orchard}`
from the pinned offline archive. Their exact hashes and the value-base table
hashes are in the original [reproduction report](REPRODUCE.md).

## Open risks and test decision

1. The chosen-key extraction argument for the **joint** signature and two
   correlated Halo 2 statements has not been independently established. An
   AI code review or a passing regtest sample cannot make that claim.
2. The checked verifying-key fingerprints identify this build, but the
   circuits and the complete source-to-binary history of live old-pool
   validators have not been independently derived.
3. The original intermittent first Orchard block failure has no captured
   failing block or log. The cache-lock fix has passing concurrency tests but
   its exact relationship to that observation is unproven.
4. A valid proof under a forbidden role, a one-extra-una block, a miner
   overclaim, and snapshot-started rejection all failed as expected. These
   samples do not establish soundness for arbitrary witnesses, padding or
   unusual keys.
5. The 20-node first-boundary run passed after the RPC backlog adjustment.
   An earlier run lost an eighth simultaneous RPC connection while the daemon
   remained alive. The new run narrows the transport symptom; it does not
   prove the backlog was its sole cause or resolve the old block observation.

## Adversarial test results on this revision

| Check | Observed result | Evidence |
| --- | --- | --- |
| Genuine historical exit proof with a real output, relabelled as `OUTPUTS_DISABLED` | The original proof verifies under `ENABLED`; the migration-role verifier returns `Status::Proof`. | `wallet::tests::genuine_exit_output_proof_cannot_claim_exit_only_role` in [Rust log](evidence/assurance-rust-tests.log). |
| Genuine native payment proof with a real spend, relabelled as `SPENDS_DISABLED` | The original proof verifies under its payment flags; the migration-role verifier returns `Status::Proof`. | `tests::genuine_native_spend_proof_cannot_claim_credit_only_role` in the same log. |
| One extra private una in a direct block | Core rejects `BindingSignature` status 8 at the height-119 parent. The reserve is 50,000 una before rejection, after rejection and after restart; the balanced block at that same parent passes with reserve 31,748 una. | [Final-daemon block replay](evidence/assurance-final-one-extra-block.log) and [frozen block result](evidence/final-one-extra-block/result.json). |
| Miner claims one extra una | Core rejects the overclaim, leaves reserve at 50,000 una and accepts the balanced control at the same parent. | [Final-daemon miner log](evidence/assurance-final-miner-overclaim.log) and [result](evidence/assurance-final-miner-overclaim/result.json). |
| Full and compact snapshot validators | Both independently reject the extra-una block and keep the 50,000 una reserve; each accepts the balanced control and reaches 31,748 una. | [Final-daemon snapshot log](evidence/assurance-final-snapshot.log) and [result](evidence/assurance-final-snapshot.json). |
| Rust, Core component and parent-cache suites | 16 Rust tests pass (2 ignored); 4 selected CTest cases and 12 `OrchardParentService` cases pass. | [Rust](evidence/assurance-rust-tests.log), [Core](evidence/assurance-component-tests.log), [parent cache](evidence/assurance-parent-service.log). |

The direct block check uses the signed one-extra-una packet. It does not try
every way to arrange action padding, commitment trapdoors, note limits or
chosen aggregate keys. In particular, an attacker-controlled statement with
an invalid circuit witness would not be discovered by honest regtest traffic.

## First-boundary and wallet soak

The first 20-round run stopped in round 6 after the eighth concurrent RPC
connection was reset. Seven job requests reached a live daemon; no block was
submitted in that round and no Orchard `unavailable` error was logged. Its
[failure record](evidence/assurance-boundary-pre-backlog/result.json) and
compressed daemon log are preserved. The running binary's hash was not
captured at the start of that run; the earlier frozen daemon is identified in
the release package.

The RPC listener had a five-connection backlog although its explicit
connection limit was 128. After setting the backlog to 128, the first
[20-node run](evidence/assurance-boundary-20/result.json) passed on daemon
SHA-256 `3a5e23df395b158a3ed31234f6a2abccf0421aca92e37854c0d3340077745f4a`.
The clean source-commit rebuild changed the daemon's version metadata and
hash, so a [second 20-node run](evidence/assurance-boundary-final-20/result.json)
used final daemon SHA-256
`ced7065b7d37f8b97067c2941a4f2528428530a4dfbae638b5af9830c759dc18`.
Every node in both runs served eight concurrent height-102 mining jobs and
accepted a height-102 block, with no failed rounds or Orchard `unavailable`
errors. This is consistent with a transport-backlog failure in the earlier
run, but the reset was not captured at the socket layer and causation is not
proven.

The final daemon and desktop harness passed [private migration, shielded
payment, restart, rollback and transparent withdrawal](evidence/assurance-final-desktop-regtest.log).
Two different migration amounts still produced 18,252-byte transactions with
equal public fees. Two fresh [iOS and Android light-mode cycles](evidence/assurance-light-wallet-1.log)
([second run](evidence/assurance-light-wallet-2.log)) passed migration,
shielded payment, transparent withdrawal and recovery after restarting both
wallets and the bridge. Their [first](evidence/assurance-light-runtime-1/)
and [second](evidence/assurance-light-runtime-2/) runtime logs and compact
snapshots are preserved. These are regtest samples, not chain-scale recovery.

The owner has elected to proceed without a paid independent cryptographic
review. This is a recorded waiver of that review, not a proof that the
remaining coin-creation risks are absent. Freeze exact source and executable
hashes with these tests, label the candidate **unaudited**, and require a
separate explicit owner decision before any production activation. No
mainnet activation height follows from this regtest evidence.
