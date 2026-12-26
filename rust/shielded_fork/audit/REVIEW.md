# Dinero Option B migration balance review

This is an older record. Start with [EXTERNAL_REVIEW.md](EXTERNAL_REVIEW.md).

The original packet below records the earlier audit target. See
[REMEDIATION.md](REMEDIATION.md) for the later Core fixes, new regtest block
evidence, released-circuit provenance and remaining review obligations.

**Review target** — Dinero Core `546ebdca5e341a846154fc9ff9722750a0a57610`, private regtest upgrade `DN02`, migration transaction kind 1. The accompanying audit revision adds tests and review material. The consensus implementation under review is the target revision. The independent cryptographic assessment is open.

**Question for the reviewer** — Can any accepted migration create spendable Dinero notes whose total value, plus its public fee, exceeds the value of the historically spendable Orchard notes it consumes? A prover can choose its own keys, both sets of actions, witnesses, randomness, public key and transactions. Validators must establish conservation without help from the wallet or disclosure of the transfer total.

**Internal assessment** — The verifier sums the commitments from both verified statements, subtracts the fee once and requires a signature under the resulting key. I found no coin-creation defect in the paths reviewed. The argument below is conditional on knowledge soundness, the binding signature under a prover-selected key, and the generated parameters. The public reserve tracks deposits and withdrawals across both pools. If a flaw created an unbacked private note, that note could compete with legitimate holders for the existing reserve. Keeping activation on regtest is appropriate pending the independent assessment. [Activation gate](../../../include/consensus/dinero_shielded_profile.h)

## One extra una

A real historical deposit created a 50,000 una note on a private chain. A second Core node replayed its history from genesis. The two signed migrations used that same real note, historical nullifier, anchor and 18,252 una fee. Both had two actions per leg and a length of 18,252 bytes. The audit read the amounts using published synthetic fixture keys. The public migration frames omit those amounts.

| Check at the same height-119 parent | Balanced control | One-extra-una case |
| --- | ---: | ---: |
| Private credit decrypted by the fixture | 31,748 | 31,749 |
| Credit plus public fee | 50,000 | 50,001 |
| Exit and credit proofs and all spend signatures | Pass | Pass |
| Joint signature and verifying Core Rust ABI | Pass, status 0 | Rejected, `BindingSignature`, status 8 |
| Core mempool | Admitted | Rejected, RPC −25 |
| On-chain effect | Height 120, reserve 31,748 | Parent unchanged, reserve 50,000, mempool empty |

Core’s public RPC reports `txn-validation-failed: Orchard authorization refused`. The typed error comes from the cryptographic verifier and its verifying C ABI on the same signed bytes. The rejection was tested first. Two nodes subsequently accepted the balanced block and checked the fee in its coinbase. The handoff includes the funding bundle, both signed frames, observed decisions and all public blocks needed for replay. [Paired proof checks](../src/wallet.rs) · [Live Core test](../../../tests/integration/test_dinero_one_extra_una.py)

## Direct block admission at height 120

An offline, enforced-PoW Core node replayed the 119 recorded blocks. Both height-120 candidates extended parent `47319eba90ad768717a3fd119e9817014a269faf486ee8ac09d589ce88c91980`. Each block was 18,687 bytes and contained one coinbase and one of the original signed migrations. Both went directly to `submitblock` with an empty mempool.

| Observation | Selected height | Combined reserve, una |
| --- | ---: | ---: |
| Before the one-extra-una block | 119 | 50,000 |
| After Core rejected that block | 119 | 50,000 |
| After restarting the same node | 119 | 50,000 |
| After Core accepted the balanced block on that parent | 120 | 31,748 |

Core rejected block `47d00c9c5fa5000e45de295ae1c31e08ef41cb44c3de2992a684959c070f1ea4` with JSON-RPC error `-32603` and message `Orchard detached verification unavailable`. The RPC combines several possible validation failures into this message. To identify the failing check, the audit fixture separately passed the identical block and parent catalog to Core’s block-coin verifier. It returned the typed error `BindingSignature`, status 8. The earlier proof checks on the same migration had already verified both leg proofs and their spend signatures. [Direct block test](../../../tests/integration/test_dinero_one_extra_una_block.py) · [Block-coin verifier](../../../src/consensus/orchard_block_coins.cpp) · [Daemon error handling](../../../src/daemon/services/chainstate_service.cpp)

The fixture rebuilt the public commitments, coinbase, accumulator and proof of work from the full parent snapshot. It reproduced the recorded balanced block byte for byte with the same procedure. Core confirmed the control as block `335c49ca543839c3f904fdea6ab1eed5f7e3dedc0a6620cfc5021d4284b60635`. The miner received the 18,252 una fee, exactly matching the reserve decrease. The runner checked the selected tip and the reserve in a checksummed v6 snapshot at every checkpoint. The first extracted-packet replay stopped on an earlier recorded block with `Orchard detached ingress unavailable`. A second complete packet replay passed and three later nodes independently reached the height-119 parent. Its intermittent cause has not been diagnosed. The private debit and credit figures in this report come from the synthetic fixture. [Block fixture](migration_block_fixture.cpp) · [Reproduction instructions](REPRODUCE.md)

This establishes rejection of this signed one-una excess through direct block admission. A soundness argument for all prover-chosen commitments, the proof keys and historical spentness remains open. An unbacked private note accepted through another defect could still claim part of the combined reserve.

## Conservation argument to examine

Let `X` be the sum of old note values spent, `Y` the sum of native note values created, and `f` the public fee, all in una. Let `V` and `R` be the Dinero Pallas value and blinding bases. A valid action statement must bind its public commitment to its private old and new note values and blind `rᵢ`. The exit circuit disables outputs, forcing their values to zero. The credit circuit disables spends, forcing their values to zero. Zero-value padding still contributes its public commitment and blinding.

```text
cvᵢ = (oldᵢ − newᵢ) V + rᵢ R
B   = Σ exit cvᵢ + Σ credit cvᵢ − f V
    = (X − Y − f) V + (Σ rᵢ) R
```

The binding verifier rejects the identity aggregate key. The wallet signs with the sum of the two bundles’ private blinding shares. For a malicious prover, the required statement is stronger than correctness of this wallet. If the two accepted proofs yield consistent openings and an accepted signature yields knowledge of a scalar `b` with `B = b R`, then `(X − Y − f) V = (b − Σ rᵢ) R`. A nonzero residual would yield the discrete-log relation between the two public bases. Pinning different bytes for the bases verifies agreement about their identities. Hardness of computing that relation and extractability for the composed protocol remain assumptions. The upstream Orchard balance argument is the starting point for this review. [Joint key and verifier](../src/lib.rs) · [Signing code](../src/wallet.rs) · [Zcash protocol specification, §4.14 and §4.18.4](https://zips.z.cash/protocol/protocol.pdf#page=60)

The integer bound matters because the group equation is modulo the prime Pallas scalar order `q`. Each role has at most eight actions, each nonzero note value is constrained to 64 bits, and `0 ≤ f ≤ 26,542,800,000,000,000`. Consequently `|X − Y − f| ≤ 8(2^64 − 1) + MAX_MONEY < 2^68 < q`. This bound uses the verifier’s action count and circuit ranges. The wallet’s own input limits play no part. Check the copy constraints from the old and new NoteCommit value cells into the signed-magnitude gate and the bits in the fixed-short multiplication. [Wire bounds](../../orchard_backend/src/wire.rs) · [Leg parser and proof instances](../src/leg.rs)

## Code and parameters to inspect

| Layer | Observed implementation | Independent review obligation |
| --- | --- | --- |
| Note membership and values | Both legs select Orchard V2, `FixedPostNu6_2`. The action gate constrains the signed difference, membership for a nonzero spend, and the enable flags. NoteCommit recomposes the value from 8, 50 and 6 constrained bits. The circuit constrains both coordinates of `cv_net` to public inputs. | Trace the assigned cells, table lookups, public flags, nullifier integrity and output commitment integrity all the way to the exact VK for each leg. Verify that a padded action cannot create a second spendable output. |
| Old and new domains | The hybrid exit retains historical note, tree, nullifier and SpendAuth semantics. Its value-base tables match the native tables byte for byte. Native and exit Halo 2 use the Dinero proof domain. | Re-derive both value bases, fixed-base windows, Sinsemilla tables, IPA parameters and the verification keys independently from the archive and domain register. Check the legacy-to-exit nullifier and root on actual historical note formats. |
| Frame and signing transcript | Strict lengths, ordered role tags, one through eight actions per role, fixed proof length, empty native credit anchor and one joint signature. The SHA-256 signing digest commits to the chain domain, header, kind, fee and ordered leg effects. Each effect includes its role, anchor, count and every ordered action effect including ciphertext. Proof and signature bytes are verified separately. | Verify unique parsing, canonical point/scalar encodings, role and network separation, commitment signs, effect identity and the binding challenge’s inclusion of the verification key. Check exceptional points under the actual verification rules. |
| Consensus and accounting | Core’s authorization path calls `NativeDigest(domain,true)`. The effect/digest-only entry points serve parsing and signing. Block connection and mempool admission require verified authorizations. State checks the selected parent anchor and old/native nullifiers, appends native commitments, and applies each bounded public value flow in order. Validated fees enter the block reward check. | Trace all live full and compact acceptance, cache, restart and undo paths. Check historical spentness, raw historical and tagged native indices, duplicate inputs across transactions, exact payout accounting and coinbase bounds. |
| Composition | RedPallas hashes the encoded nonce, encoded aggregate key and message with the Dinero binding challenge. The key depends on values and randomness chosen by the prover. | Give a reduction or identify a gap for adaptively chosen keys and correlated statements across both Halo 2 proofs and the signature. Ordinary unforgeability for an honestly generated key alone leaves this obligation open. |

The regenerated sources under `rust/shielded_fork/build/deps` make these checks inspectable. Start with `{exit-orchard,orchard}/src/circuit.rs`, `src/circuit/gadget.rs`, `src/circuit/note_commit.rs` inside both crates, and `reddsa/src/verification_key.rs`. The evidence records matching source and fixed-table hashes. The public bases use Pallas hash-to-curve with domain `dinero:v2:value` and messages `v` and `r`. [Domain register](../domains.txt) · [Parameter generator](../params/src/main.rs) · [Source derivation](../prepare.py) · [Action encoding](../../orchard_backend/src/action_wire.rs)

| Reproduction identifier | Bytes in hex |
| --- | --- |
| Compressed value base V | `767f161a36641a4e4f2b1d7848108f57f6bd8280d463d6b1142268ef4e37f037` |
| Compressed blinding base R | `0e232b213dc0391efe6e4210d71055f50a421d39d3ee8b54359918635f1dba88` |
| Historical VK fingerprint | `e51a737b95b741a323c65b94745429f95bbbc13643198a0a7e985573bd7bcf6e` |
| Exit VK fingerprint | `54fda8af4ff49013866794b4772f5ddd806471caaafc5dde8a43524bafdc9894` |
| Native VK fingerprint | `7f57ef289a0d4bba0d2159d3d2f557773976a23a398c797e68b8616240fa12c4` |

The fingerprints are SHA-256 of the pinned Halo 2 debug representation generated by the included version and test. They identify a reproducible build. An independent derivation of the circuit statements and review of the generator code remain necessary. [Fingerprint calculation and controls](../src/tests.rs)

Core decodes each effect from the exact frame, checks the signatures and proofs through the verifying ABI, and resolves membership and spentness against selected chainstate. For migration the reserve falls by the fee. A subsequent withdrawal reduces it by payout plus fee. The state counter alone cannot distinguish valid from inflated private claims. [Rust ABI](../src/consensus.rs) · [C++ bridge](../../orchard_backend/orchard_fork.cpp) · [Envelope authorization](../../orchard_backend/orchard_transaction.cpp) · [Block authorization and reward](../../../src/consensus/orchard_block_coins.cpp) · [State transition](../../../src/consensus/orchard_state_transition.cpp) · [Reserve arithmetic](../../../include/consensus/orchard_pool_balance.h)

## Additional regtest evidence

A separate chain funded every nonzero shielded note in the fixture. The observer held none of the note owners’ keys. At each checkpoint the test compared the sum of all controlled notes, two nodes’ v6 snapshot reserves, and the fee actually claimed in coinbase. Both nodes replayed ordinary blocks. They share the same verifier implementation.

| Height and event | Combined reserve after event, una | Public fee, una | Transparent payout, una |
| --- | ---: | ---: | ---: |
| 119, historical funds | 1,161,912 | 0 | 0 |
| 120, migration of two notes totaling 430,123 | 1,143,660 | 18,252 | 0 |
| 121, migration of one note worth 731,789 | 1,125,408 | 18,252 | 0 |
| 122, shielded payment of 100,000 | 1,116,222 | 9,186 | 0 |
| 123, withdrawal and subsequent daemon restart | 1,046,990 | 9,232 | 60,000 |
| 119, after disconnecting four blocks | 1,161,912 | 0 | 0 |

The two migrations had identical lengths and fees. Their serialized public frames carried no transfer amount. The payment amount and migration totals in the table are synthetic wallet observations. Action counts, transaction timing and fees remain visible. The final reconciliation was `1,046,990 + 60,000 + 18,252 + 18,252 + 9,186 + 9,232 = 1,161,912`. [Conservation test](../../../tests/integration/test_dinero_migration_conservation.py)

Additional controls cover unchanged-message fee offsets of −1 and +1, zero and the maximum fee substituted for a known fee, both signs of maximum 64-bit value commitments, swapped roles, damaged proofs, a damaged binding signature, missing anchors, spent nullifiers, replays, insufficient reserve, rollback and subsequent spends. These keep individual failure modes distinguishable. A live paired test covers exactly one extra una. The runs sample selected witnesses, amounts and one activation schedule. They supply neither an exhaustive constraint audit nor a cryptographic reduction. [Regtest checks](check_regtest.py)

## Requested independent conclusion

Please identify the exact reviewed revision and generated parameter hashes, state which assumptions are required for extracting the witnesses and binding scalar, and report whether the claimed integer conservation follows for every accepted frame. For each gap, give its impact on spendable value, affected acceptance paths and the change or additional evidence needed to close it. Record coverage of the two proof keys, the historical spentness bridge and combined-reserve accounting separately. The release decision remains open until the independent reviewer has addressed these points and any resulting changes have been retested.
