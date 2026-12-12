# Option B regtest qualification candidate

Status: **regtest qualification passed; production activation is on hold**.
This is an audit handoff, not an independent cryptographic sign-off. The
candidate has no mainnet or public-testnet Option B activation height. The
regtest migration height is 120 and direct transparent withdrawals activate
at 122. Option A's checkout and build are outside this candidate.

## Checks on the remediation build

| Check | Observed result | Frozen evidence |
| --- | --- | --- |
| First Orchard boundary | Twelve `OrchardParentService` tests passed, including eight threads preparing one uncached parent. Three fresh regtest nodes each served eight concurrent height-102 jobs and mined block 102. Each captured daemon log has one accepted height-102 block and zero `Orchard detached ingress unavailable` messages. | [Result and logs](evidence/first-boundary/result.json) · [parent service log](evidence/final-parent-service.log) |
| Historical component fixtures | `OrchardStateTransition`, `OrchardTransactionContext` and `OrchardStateStorage` passed with the new pre-fork regtest fixtures. All 12 generated fixture files reproduced byte-for-byte. | [CTest result](evidence/final-component-tests.log) · [generator log](evidence/final-prefork-generator.log) |
| Activation fence | `OrchardReleaseProfile` passed on the committed Core build; the source declares Option B active only on regtest. | [CTest result](evidence/final-release-profile.log) |
| Private value conservation | A block with one extra una of native credit failed `BindingSignature` (status 8); height remained 119 and the reserve remained 50,000 una before rejection, after rejection and after restart. The balanced block was accepted on that same parent at height 120, with a 31,748 una reserve. | [Block result](evidence/final-one-extra-block/result.json) |
| Public miner claim | A block claiming one extra una of coinbase reward was rejected; the reserve stayed 50,000 una. The balanced control passed on the same parent. | [Miner result](evidence/final-miner-overclaim/result.json) |
| Snapshot-started validators | Full and stateless compact nodes independently rejected the excess-credit block and accepted the balanced control. | [Snapshot result](evidence/final-snapshot.json) |
| Rust verifier | Fourteen tests passed, including the runtime verifying-key fingerprint; two fixture-only tests are ignored. | [Rust log](evidence/final-rust-tests.log) |
| Core and desktop wallet | Two private migrations had the same 18,252-byte public size and fee. An independent node replayed 120 blocks. The Qt review dialog submitted a migration and transparent withdrawal. Shielded payment, recipient spending, restart, rollback and resubmission passed. | [Desktop log](evidence/final-desktop-regtest.log) |
| iOS and Android light wallets | Both restored from a compact snapshot at height 102, migrated at 120, exchanged shielded payments at 121 and withdrew to spendable transparent DIN outputs at 122. The bridge and both wallet processes restarted and recovered their expected balances. The final run used SDKs built from this remediation checkout. | [Joint run](evidence/final-light-wallet.log) · [runtime logs](evidence/final-light-runtime/) |

The compact snapshot in the final mobile run had SHA-256
`34a84f4a3290b8749f1dcba41661bbe611ee893d8cc6b5587fd8c95d05c4220a`.
The joint run used two unequal migration totals, 430,123 and 731,789 una;
both public migration frames were 18,252 bytes and exposed the same fee of
18,252 una. The tests checked private account balances locally and checked
the transparent withdrawal values and destinations publicly.

The exact executable hashes, client source commits, build inputs and evidence
hashes are in [the candidate manifest](evidence/release-manifest.json). The
unmodified test archive and fixed signed pair are described in
[REPRODUCE.md](REPRODUCE.md).

## Production decision

**No mainnet fork height or rollout is selected.** Before setting one, obtain
an independent cryptographer's signed review of the migration balance proof,
the chosen-key binding-signature composition, all three verifier statements
and keys, and the withdrawal authorization and accounting. Obtain hashes and
build attestations for the programs that validated old-pool deposits on the
live chain. The first-boundary concurrency test exercises the suspected cache
race, but the original intermittent failure had no captured block or log, so
its exact cause remains unknown. Run a longer boundary and recovery soak with
captured logs, plus chain-scale mobile snapshot recovery, before approving a
production rollout.

Once those gates pass, choose a production height with the node and wallet
release operators, publish signed matching Core, desktop, iOS and Android
binaries, and rehearse activation and rollback on a network that cannot carry
production funds. Do not infer proof soundness or the absence of all possible
coin creation from these regtest samples. [REVIEW.md](REVIEW.md) contains the
cryptographic argument and remaining questions.
