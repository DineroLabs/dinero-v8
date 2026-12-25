# Dinero pool (Option B): package for an outside cryptography review

Start here. This file says what to review, at which revision, what is already
known and what is not. No independent cryptographer has reviewed this protocol.
The code was written with AI assistants, and so were the internal reviews in this
folder. Every build with the Orchard backend contains the pool. A network uses it only
from the block that `DineroShieldedHeight` names: 230,000 on mainnet, none on public
testnet. A separate test build starts it on regtest.

## 1. What is being asked

Dinero has a live shielded pool that runs the unmodified Orchard protocol (crate
`orchard` 0.16.0, circuit version `FixedPostNu6_2`). Option B adds a second pool.
It is the same protocol with Dinero's own domain strings, so it has different
bases, tables, keys and proving parameters. Holders move notes from the old pool
to the new one with a **migration**, a transaction whose amount stays private.
Public DIN enters the new pool with a **funding**, whose amount is public.

The migration is the new cryptography. It joins two Halo 2 proofs from two
different circuits with one RedPallas binding signature.

> **Main question.** Can any accepted transaction create spendable notes worth
> more than the notes it consumes, less the public fee?

A wrong answer hurts everybody. Both pools share one public reserve counter, so
an unbacked note could be withdrawn against coins that belong to other holders,
and the counter alone would not show it.

## 2. Exact revision

| Item | Value |
| --- | --- |
| Repository | `https://github.com/DineroLabs/dinero-v8`, branch `claude/option-b-v830` (draft PR #1107) |
| Code revision under review | `287156a4da6218bdc404a37a807fc779e1aad573` |
| Published crate archive | `dinero-rust-sources.tar.gz` from release v8.2.10, also inside `rust/owned_sources/dinero-shielded-stack.tar`, SHA-256 `99724230d5e1d43fe1a5df14f2a5a0258b441daa5a78a33c2e7d2f186e7d7167` |
| Rust toolchain | 1.91.1 (`rust/orchard_backend/rust-toolchain.toml`) |

Later commits on the branch may change documents and tests. This must print
nothing. If it prints a file, ask for a new revision before you continue.

```sh
git diff --stat 287156a4da6218bdc404a37a807fc779e1aad573 HEAD -- \
  rust src include ':!*.md' ':!rust/shielded_fork/audit' ':!rust/shielded_fork/tests'
```

Not part of this review: the research branch `claude/shielded-v2` (September 2026).
Despite the name it is a different, unused design with its own review document.
The iOS and Android wallets are in separate repositories and are also outside it.

## 3. What differs from upstream Orchard

`prepare.py` derives ten private crates from the published archive. It refuses to
build if any input or any derived file differs from `modifications.json`, which
lists every changed file with both hashes. The complete set of changes is:

| Change | Where |
| --- | --- |
| Domain strings, 32 replacements | `domains.txt` |
| Constants computed from those strings: fixed bases, window tables, Sinsemilla `Q` and `S`, RedPallas base points | `params/src/main.rs`, checked against `window-hints.txt` |
| One accessor that hands the wallet its bundle's binding key share (`migration_binding_share`) | `prepare.py`, in the `builder.rs` of the exit and native crates |
| Crate names and path dependencies | `Cargo.toml` files |

No circuit logic is changed. `circuit.rs`, `circuit/gadget.rs` and
`circuit/note_commit.rs` are byte-identical to upstream in both new suites, and
`check_regtest.py` checks that.

| Suite | Note and tree rules | Value bases `V`, `R` | Proof domain | Verifying key fingerprint |
| --- | --- | --- | --- | --- |
| Historical | Orchard | Orchard | Orchard | `e51a737b95b741a323c65b94745429f95bbbc13643198a0a7e985573bd7bcf6e` |
| Exit | Orchard | Dinero | Dinero | `54fda8af4ff49013866794b4772f5ddd806471caaafc5dde8a43524bafdc9894` |
| Native | Dinero | Dinero | Dinero | `7f57ef289a0d4bba0d2159d3d2f557773976a23a398c797e68b8616240fa12c4` |

`V` is `767f161a36641a4e4f2b1d7848108f57f6bd8280d463d6b1142268ef4e37f037` and `R` is
`0e232b213dc0391efe6e4210d71055f50a421d39d3ee8b54359918635f1dba88`, both compressed
Pallas points: hash-to-curve of `v` and `r` under `dinero:v2:value`.

On 2026-12-24 all 112 registry packages in `rust/shielded_fork/Cargo.lock` were
downloaded from crates.io and compared with the archive. Every download matched its
lock checksum and no archived file was changed or added. Only `.gitignore` and
`.gitattributes` files are missing from the archive. Please repeat this yourself.

## 4. The claim

For an accepted migration let `X` be the value of the old notes spent, `Y` the
value of the new notes created and `f` the public fee. The claim is `X = Y + f`.

```text
cv_i = (old_i - new_i) V + r_i R                       each action, either leg
B    = sum(exit cv) + sum(credit cv) - f V
     = (X - Y - f) V + (sum r) R
```

The exit leg is verified with outputs disabled and the credit leg with spends
disabled. The verifier computes `B`, rejects the identity, checks one binding
signature under `B`, then checks every spend signature and both proofs over the
same digest. Each leg has 1 to 8 actions, values are 64-bit and
`f <= 26,542,800,000,000,000`, so `|X - Y - f| < 2^68`, far below the scalar order.

If both proofs yield openings and the signature yields `b` with `B = b R`, then
`X - Y - f != 0` gives a discrete-log relation between `V` and `R`.
[REVIEW.md](REVIEW.md) has the longer argument.

A funding has one native bundle with spends disabled and upstream's own balance
check. Its value balance must be exactly `-(inputs - change - f)`, computed from
coins that the node looked up itself. [`funding.rs`](../src/funding.rs) refuses to
compute a digest for any other amount.

## 5. Questions, in priority order

1. **Joint extraction.** Does the argument above hold for one adversary that picks
   both statements, both proofs and the signing key together? We know of no written
   reduction for two Halo 2 proofs plus one signature under a key the prover chose.
   A reduction, a counterexample or a stated extra assumption would each settle it.
2. **Parameters and keys.** Derive `V`, `R`, the other bases, the window tables,
   `Q`, `S`, the IPA generators and the three verifying keys independently of
   `params/` and `prepare.py`. One detail to confirm: `fingerprint.rs` hashes a key
   it generates from a circuit with witnesses, while `leg.rs` and `bundle_codec.rs`
   verify with a key generated from `Circuit::empty`. They should be the same key.
3. **Circuit statement for each role.** Confirm that disabled outputs and disabled
   spends force value zero for a malicious witness, that a padded action cannot
   carry value or create a second spendable note, and that the public `cv` is bound
   to the same value cells as the note commitments.
4. **Old notes are really spent.** The exit proof must expose the note's original
   nullifier, and its anchor must be a real old-pool root. Raw historical entries
   and SHA-256-tagged native entries share one nullifier index and one anchor index.
   Is that separation sufficient?
5. **Transcript and encoding.** Does the digest bind network, genesis, upgrade,
   kind, fee, payout and every action field of both legs? Is there exactly one
   accepted encoding? The proofs and signatures are outside the digest, so the
   signer can change the transaction ID of the same effect. Payments and withdrawals
   use upstream's binding check without the explicit identity rejection that
   migrations have. Is that harmless? A funding's digest is also the message that the
   owners of the public coins sign, and its transaction ID leaves the input witnesses
   out. Does the digest cover every spent coin with its amount and script?
6. **Privacy.** Does publishing only the joint signature hide the migration amount,
   apart from fee, action counts and timing?
7. **Reserve accounting.** A migration and a payment lower the reserve by the fee, a
   withdrawal by payout plus fee. A funding raises it by inputs less change and fee. Check order within a block, underflow, the coinbase
   bound, and that disconnecting a block restores everything.
8. **Value already in the old pool.** Notes migrate at face value, so an old
   counterfeit would migrate too. The node's source has selected `FixedPostNu6_2`
   since the first backend commit (`7f5c0bc91`, 2026-09-24), before Orchard was
   active. That is evidence from source history, not from every deployed binary.

## 6. Code to read

| Tier | Files | Lines |
| --- | --- | ---: |
| 1. Verifier | `rust/shielded_fork/src/{lib,leg,exit,native,consensus,fingerprint,funding}.rs`, `rust/orchard_backend/src/{wire,action_wire,bundle_codec}.rs` | 1,473 |
| 1. Derivation | `prepare.py`, `params/src/main.rs`, `domains.txt`, `window-hints.txt` | 534 |
| 2a. Node rules | `rust/orchard_backend/orchard_{fork,transaction}.cpp`, `src/consensus/orchard_{authorization,transparent,block_coins,state_transition,state_root}.cpp`, `include/consensus/{orchard_pool_balance,dinero_shielded_profile}.h` | 1,402 |
| 2b. Stored state | The functions listed below | |
| 3. Prover and wallet | `rust/shielded_fork/src/{wallet,ffi,funding_plan}.rs`, `src/wallet/dinero_private_wallet.cpp` | 2,157 |
| Upstream circuit, unchanged | `circuit.rs`, `circuit/{gadget,note_commit,commit_ivk}.rs` | 5,638 |

Tiers 1 and 2 decide what is accepted. Tier 3 matters for privacy and for the safety
of the user's own coins.

- The accepting call is `VerifyOrchardAuthorizations`, then
  `TransactionEnvelope::NativeDigest(domain, true)`, then
  `dinero_shielded_v2_authorize` with `verify = 1`, then
  `Transaction::verify_authorizations`. A funding goes through
  `dinero_shielded_v2_funding_authorize` instead, with the coins it spends.
- The same C functions with `verify = 0` only compute the digest and also return
  success. Today only signing and context checks use that. Please confirm that.
- `include/wallet/runtime_replay_authorization_retention.h` (146 lines) is a friend
  class that rebuilds already verified objects in memory during wallet replay. It
  belongs in tier 2a.
- `ShieldedFormatRule` in `dinero_shielded_profile.h` decides which format a block may
  hold. `Recorded` lets a node read blocks that an older version connected after the
  switch, so that it can undo them. Please confirm that no path accepts with it.
- `src/state.rs` is a **reference model for tests**. The node never runs it. The live
  rules are the C++ files in tiers 2a and 2b. Five of the named Rust tests cover the model.

**Tier 2b.** The rules in tier 2a ask two questions through callbacks: is this anchor
known, and is this nullifier spent? Questions 4 and 7 depend on who answers and on
how the answers are stored and undone. These files are large, so read the functions.

| Job | File | Functions |
| --- | --- | --- |
| Record and undo a block's nullifiers, anchor and reserve in one batch | `src/storage/orchard_state.cpp` | `stageOrchardConnect`, `stageOrchardDisconnect`, `getOrchardNullifierOwner`, `getOrchardAnchorReferences` |
| Answer from the database, and check that a block verified earlier still fits its parent | `src/consensus/orchard_block_staging.cpp` | `StageOrchardBlockUnderChainstateLock`, `StageOrchardCoinsAndStateImpl`, `CheckValidatedOrchardParentImpl`, `StageOrchardChainstateDisconnectImpl` |
| Verify a new block without holding the chain lock, using answers captured first | `src/daemon/services/chainstate_service.cpp` | `CaptureOrchardExtensionUnderLock`, `CompleteOrchardExtension`, `BindOrchardExtensionUnderLock` |
| Admit a transaction to the pool, and prepare a mined block | same file | `ValidateOrchardPoolProofsUnderLock`, `AuthorizeOrchardMiningDetached`, `CompleteOrchardMiningDetached` |
| Replay another branch | `include/daemon/services/orchard_{branch,boundary}_replay.h` | the `OrchardStateLookups` each one builds |
| Start from a snapshot instead of from genesis | `src/daemon/orchard_snapshot_store.cpp`, `src/consensus/orchard_snapshot.cpp` | `Authenticate`, `Install`, `VerifyOrchardSnapshotSection` |

## 7. Reproduce

You need Python 3.12 or newer, Rust 1.91.1 and about 2 GB of disk. No network is
used after the downloads, and no node has to be built. These commands were run from a
clean copy of the code revision on 2026-12-24 (macOS, arm64). Together they take a
few minutes.

```sh
git clone --filter=blob:none -b claude/option-b-v830 https://github.com/DineroLabs/dinero-v8.git
cd dinero-v8
export RUSTUP_TOOLCHAIN=1.91.1
curl -LO https://github.com/DineroLabs/dinero-v8/releases/download/v8.2.10/dinero-rust-sources.tar.gz
shasum -a 256 dinero-rust-sources.tar.gz

python3 rust/owned_sources/materialize.py
python3 rust/shielded_fork/prepare.py dinero-rust-sources.tar.gz --test
python3 -B rust/shielded_fork/audit/check_regtest.py dinero-rust-sources.tar.gz \
  --pair rust/shielded_fork/audit/evidence/one-extra-una --report crypto-report.json
```

| Step | Result to expect |
| --- | --- |
| `materialize.py` | `Owned Rust source: OK`. It unpacks a second archive, kept in the repository, that the historical backend's own tests use |
| `prepare.py --test`, `shielded_fork` | 24 passed, 3 ignored. Two ignored tests need saved or live regtest data, and the next command runs one of them. The third writes a test vector |
| `prepare.py --test`, `orchard_backend` | 33 passed, 1 ignored (it only writes fixture files) |
| `check_regtest.py --pair` | 11 named tests pass, then `verify_archived_migration_pair` passes |

The saved pair is the most direct test of the main question. Two signed migrations
spend the same real 50,000 una note with an 18,252 una fee. One creates 31,748 una
and is accepted. The other creates 31,749 una: both proofs and all spend signatures
verify, and the joint signature fails with `BindingSignature` (status 8).

Derived sources appear under `rust/shielded_fork/build/deps`, and the originals under
`rust/shielded_fork/build/dinero-rust-sources/vendor`. Compare them with `diff -r`.

## 8. What has been tested, and what has not

| Evidence | Revision and date |
| --- | --- |
| Rust steps in section 7 | `e5bc14fda`, 2026-12-24 |
| Linux suite, run 51437696468, built with and without Option B. No test fails only with Option B | `2a0297c58`, 2026-12-23 |
| Nine node tests listed below, all passed | `cb6cbddb2`, 2026-12-23 |
| macOS, test build that starts the pool on regtest: 419 selected node and wallet tests, all passed | `c62b94ef1`, 2026-12-25 |
| macOS, the ordinary build that is released: 421 selected node and wallet tests, all passed | `8b5dc339c`, 2026-12-25 |
| macOS, the ordinary build with block 230,000: 422 selected node and wallet tests. One needed a second run on its own | `ae7d66300`, 2026-12-25 |
| Linux and Windows build and tests at the code revision | See the checks of pull request #1107 |

In that Linux run 1303 of 1308 tests passed with Option B and 1302 of 1304 without
it. `ReleaseSuite` and `RelayNatNetnsHarness` cannot run in that setup and fail in both
builds. Three more are switched off with Option B because they need an ordinary
regtest: `LegacyRelayWalletReadiness`, `NodeCoreSdkPendingReopen` and
`NodeCoreSnapshotConsumers`. "With Option B" means the test build that starts the pool
on regtest.

The nine node tests are `tests/integration/test_dinero_*.py`: `one_extra_una`,
`one_extra_una_block`, `miner_overclaim`, `snapshot_block_admission`,
`migration_conservation`, `stale_migration_mempool`, `fork_pending_orchard`,
`first_boundary_race` and `unupgraded_miner`. `one_extra_una` is run by hand because it
makes a new pair of proofs with the test-only prover. The test build registers the others
and the later tests of wallets, late updates and network splits with `ctest`
(`ctest -N -R '^Dinero'`). The Rust tests run there as `DineroPoolRust`.

The check "K5 consensus source freeze" lists the approved consensus files. The project
owner approved the pool's changes to them on 2026-12-25. That approval is a release
decision and not a cryptographic review.

Tests with chosen inputs cannot show soundness. We know of these gaps:

- No node test has a valid proof with a debit larger than a genuine reserve.
- One replay of the saved blocks stopped early in December and passed when repeated.
  A likely cause, a race at the first Orchard block, was fixed. The log was not kept.
- Recovery has been sampled on small regtest chains only.

## 9. What starts the pool on a network

`DineroShieldedHeight` in `include/consensus/dinero_shielded_profile.h` is the only
source of the first block, and withdrawals start two blocks later. It returns 230,000
for mainnet. The start follows from the height, not from a build option, so every
program with the pool changes over at the same block.

- The upgrade identifier `DN02` stays. The digest also binds the network and the genesis
  block, so a regtest transaction is not valid on mainnet.
- `DINERO_SHIELDED_REGTEST_FORK` stays for test builds. It adds the regtest heights and
  the test-only switch `g_old_format_fixtures_only`.
- `src/state.rs`, the reference model for tests, keeps accepting only regtest.

## 10. What we would like back

For the revision in section 2, please state:

1. whether `X = Y + f` follows for every accepted migration, and under which
   assumptions;
2. the same for payments and withdrawals (`fee`, and `payout + fee`);
3. which parameters, tables and verifying keys you derived yourself, with hashes;
4. separate conclusions for the exit key, the native key, the historical spentness
   bridge and the shared reserve;
5. for each problem: the effect on spendable value or privacy, the affected path, and
   the change or evidence that would close it;
6. what you did not look at.

Please report problems privately before publishing them, because the old pool is
live. Write to <security@dinerolabs.org> or use GitHub's private reporting, as
described in [SECURITY.md](../../../SECURITY.md).

## 11. Older documents in this folder

They are kept as a record. Where they differ from this file, this file is right.

| File | Status |
| --- | --- |
| [REVIEW.md](REVIEW.md) | Good for the balance argument. Its target `546ebdca5` is older than the code revision, and it quotes an old error text |
| [REMEDIATION.md](REMEDIATION.md) | Fixes made after the first internal review |
| [REPRODUCE.md](REPRODUCE.md) | Describes a separate packet from December 11. Use section 7 instead |
| [AI_ASSURANCE.md](AI_ASSURANCE.md), [RELEASE_CANDIDATE.md](RELEASE_CANDIDATE.md), [UNAUDITED_CANDIDATE.md](UNAUDITED_CANDIDATE.md), [OPTION_A_INTEGRATION_PREVIEW.md](OPTION_A_INTEGRATION_PREVIEW.md) | Internal test records from December 12 |
