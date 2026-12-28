# Option B on the current Option A head: isolated regtest preview

This is an integration preview, not a release candidate. It layers Option B onto
the current Option A qualification heads in three separate worktrees. It does
not change the active Option A checkouts or their pull requests. The Option A
Core CI was still in progress when this preview was made. If an Option A head
changes, repeat the merge and all checks against the final head.

| Repository | Option A input | Option B input | Integration preview |
| --- | --- | --- | --- |
| Core | `6310c255cd0a97e955e0de2f1a40cc6f9933becc` | `522df42242aefd3fc6c22060033a69b8e9615793` | `729fba73da8f91c3fba4fb48af9e24073c7dc7cd` |
| iOS | `ce62fe0a7cd90ee913e566dca88ccada3f8cb110` | `37a05ded2f1484cd1fc9ad5bb7b8af8b01040ff9` | `c486837d9768afedf3e56095840a062ea537108e` |
| Android | `f9c968273026ca535ef76ba17b5681c61ec408d9` | `c0b4a8428930f6a60cc049e25f46c2fc2d5d15b5` | `25a224c04af1703a93f1e849b8a1367605707ae9` |

The Core merge retained Option A's two Cargo lock files byte for byte. The
only source conflict was the combined fixture generator: Option A's
`upstream`/`vendored` producer modes and Option B's `--pre-fork` mode had both
claimed the second argument. The merged parser keeps all modes mutually
exclusive. [All four generator modes](evidence/option-a-integration-preview/fixture-modes-result.json)
completed with frozen, offline Cargo inputs. The Option B fork used the pinned
source archive with SHA-256
`99724230d5e1d43fe1a5df14f2a5a0258b441daa5a78a33c2e7d2f186e7d7167`.

Android's Gradle conflict combined Option A's
`DINERO_QUALIFIED_NODECORE_DIR` and Option B's
`dineroPrivateNodecoreDir`. The two SDK inputs are exclusive, and the
qualified SDK packaging path remains available. The preview Gradle project
configured offline; its regtest debug app and instrumentation APK built.
The iOS app built with a simulator framework packaged from this Core preview.

## Regtest results from the integrated Core build

All SDK manifests identify clean Core source
`729fba73da8f91c3fba4fb48af9e24073c7dc7cd`. Its compiled source
declaration leaves Option B migration and withdrawal activation at
`4294967295` on mainnet and testnet; regtest uses heights 120 and 122.

| Check | Observed result | Evidence |
| --- | --- | --- |
| Core and Qt wallet | Two private migrations at 18,252 bytes and fee 18,252 una; independent replay, shielded payment, withdrawal to a spendable transparent DIN output, restart, rollback and resubmission passed. | [CTest output](evidence/option-a-integration-preview/core-qt-regtest.log) |
| Direct one-extra-una block | Core rejected the forged block with `BindingSignature` status 8. The reserve remained 50,000 una before rejection, after rejection and after restart. The balanced block passed at the same parent, leaving 31,748 una. | [Result](evidence/option-a-integration-preview/one-extra-block-result.json) |
| iOS and Android light wallets | Different synthetic migration amounts, 430,123 and 731,789 una, produced identical 18,252 byte frames and equal 18,252 una fees. Both wallets completed shielded payment, transparent withdrawal, and bridge and wallet restart recovery. | [Joint mobile output](evidence/option-a-integration-preview/mobile-light-regtest.log) |
| Stale competing migration | A mined competitor cleared the observer's pending reservation; a fresh private transaction was then admitted and mined. | [Result](evidence/option-a-integration-preview/stale-migration-result.json) |
| First Orchard boundary | Three fresh regtest nodes each accepted height 102 once under eight concurrent jobs, with zero `unavailable` errors. | [Result](evidence/option-a-integration-preview/first-boundary-result.json) and [daemon logs](evidence/option-a-integration-preview/boundary-1.log.gz) |
| Rust fork unit suite | 16 passed, zero failed, two ignored. | [Test output](evidence/option-a-integration-preview/rust-tests.log) |

Build artifact SHA-256s: Core `dinerod`
`25e1af73c72968d4e617c311f2e81ea03004de36669948696e9d4a8580650b22`;
iOS simulator SDK `568c3e6df6e63eda255fe33abcf01cf2052813164010e05eeedad3d2a3f22982`;
Android arm64 SDK
`ea7d11f754142c90ec72112230f98abb6de9cd79d92594708eb324a6467b7f42`;
arm64 debug APK
`55f274ada41d44fe546cdf52b4a009df1ebcd72f4e3c87d3956c1a4f4944ff4e`.
These are local qualification artifacts, not signed release artifacts.

## Remaining gate

Finish Option A's own CI and head qualification first. Recreate this preview
against any changed final heads and repeat the Core, Qt and light-wallet
regtest checks. Option B's private-total balance proof is still **unaudited**.
The rejected one-extra-una construction is a useful regression but does not
rule out all malicious witnesses, keys or proof-system faults. No Option B
mainnet or public testnet activation height is set. Do not treat this preview
as approval to schedule a production hard fork.
