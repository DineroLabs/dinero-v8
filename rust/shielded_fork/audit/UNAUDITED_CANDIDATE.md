# Option B unaudited qualification candidate

Status: **regtest qualified, mainnet no-go, unaudited**. This candidate does
not select a public-chain fork height or alter Option A. Private migration
totals remain a requirement. The owner has chosen not to commission a paid
independent cryptographic review; that decision waives the review, not the
underlying coin-creation risk.

## Frozen source and tests

Core code revision: `429565bace0f683538ae33b17b8f929468ff8b2d` on
`codex/option-b-audit-remediation`. The separate iOS revision is
`37a05ded2f1484cd1fc9ad5bb7b8af8b01040ff9`; Android is
`c0b4a8428930f6a60cc049e25f46c2fc2d5d15b5`. All three wallet SDK
receipts report the clean Core revision. The exact executables, source
bundles, build logs, SHA-256 values and evidence are in the accompanying
qualification package and its `evidence/release-manifest.json`.

| Regtest check | Result |
| --- | --- |
| Joint migration balance | A signed block with one extra private una was rejected; reserve remained 50,000 una before rejection, after rejection and after restart. The balanced block passed at the same height-119 parent, leaving 31,748 una. |
| Public miner fee | One extra una of coinbase reward was rejected at that parent; the balanced control passed. |
| Snapshot admission | Full and root-only compact snapshot validators independently rejected the inflated block and accepted the balanced control. |
| Genuine-proof role misuse | An exit proof with a real output and a native proof with a real spend each failed when relabelled into the migration's disabled role. Sixteen Rust tests passed; two remain ignored. |
| First Orchard boundary | Two separate 20-node runs passed, with eight concurrent mining jobs per fresh node and no `unavailable` errors. The second run used the clean, frozen daemon. An earlier six-round run recorded an RPC reset; its log remains in the packet. |
| Core and desktop | The Qt review harness migrated two different amounts, made a shielded payment, recovered after restart and rollback, and withdrew to a spendable transparent DIN address. |
| iOS and Android light mode | Two fresh joint cycles migrated, paid privately, withdrew to transparent DIN addresses, and recovered after bridge and both wallet restarts. Both used matching SDKs built from the clean Core revision. |

The two migration amounts were 430,123 and 731,789 una. Both transactions
were 18,252 bytes and exposed the same 18,252 una fee. No migration total
appeared in their public fields. See [internal assurance](AI_ASSURANCE.md)
for the exact balance argument, test links and limitations.

## Risk carried forward

The joint binding signature and the two proof circuits are a new composition.
The code trace and adversarial samples found no accepted excess credit, but
they do not establish soundness for arbitrary malicious witnesses, padding,
value-limit edges, or adversarially chosen commitments and keys. The runtime
verifying-key fingerprint pins this build's bytes; it does not prove the key
enforces the intended statement. Hashes and build attestations for every
live historical validator that accepted old-pool deposits are still missing.
The old intermittent first-block observation has no captured failing block,
and the later RPC reset's exact socket-layer cause was not proven. Recovery
was sampled on small regtest chains, not at production scale.

Any production activation needs a separate, explicit owner decision accepting
these unaudited risks, a coordinated build and wallet rollout, live historical
binary provenance, and a selected fork height. None of those decisions or
rollout actions is included in this candidate.
