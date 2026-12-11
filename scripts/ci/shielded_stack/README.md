# Shielded stack release qualification

The release workflow becomes eligible after GitHub publishes the stable Core v8.2.9 release. Core qualifies descendants of that release. One tag workflow admits the peeled commit before Linux, macOS and Windows package it. Manual packaging uses the same gate and builds the commit it returns. Divergent histories fail admission. Mobile callers supply the Core commit recorded in the candidate SDK and the one recorded in the previous published app. A previous app that predates Orchard cannot supply a funded shielded wallet.

On publication of v8.2.9 and later stable releases, the Rust source archive workflow attaches the archive that passed its offline build and the matching SHA-256 file. Rerunning it on the published tag with `attach_to_published_tag` completes a partial upload after checking any assets already present. The qualification workflow checks those release asset digests when building the previous version.

## Hosted development wallet rehearsal

The Core qualification draft PR runs the same offline build and funded-wallet jobs used by release CI on GitHub-hosted Linux, macOS, iOS simulator and Android emulator runners. It tests the pushed Core revision against both candidate stacks. The development funding SDK uses the v8.2.8 source and its verified CI Rust archive. If GitHub expires that artifact, the runner rebuilds it from the pinned source and requires the same SHA-256. Each platform uploads wallet receipts and signed transaction bytes. The rehearsal has read permissions and only the separately gated release workflow can publish qualification evidence.

## Source custody

`stack.json` pins the DineroLabs/orchard revision, both source archives, both backend locks and the verifying-key fingerprint for Dinero's selected circuit. The fork holds the complete versioned Cargo registry used by the three release manifests, including Halo 2, note encryption and ZIP32. Its `dinero-qualification/pack.py` makes a deterministic standalone tar containing the registry, patched lock and both patches. An extracted tar plus the Core source suffices to reproduce the selected graph offline. Each build checks Cargo's resolved paths and versions. Updating any release lock requires refreshing and reviewing the pins.

The Orchard fix preserves the source of nested proving errors. The Halo 2 fix corrects the suggested ConstraintSystem method in a diagnostic. Both leave proof and wallet operations intact. Each single-fix control builds successfully and must return the expected regression exit code for exactly one probe.

The release receipt requires a merged fork PR. It accepts an independent trusted GitHub review approving the exact PR head. For Orchard #1, the owner can also personally attest to that head after reading Claude's recorded independent AI review. The report was posted through the owner's account. Its comment ID, exact body SHA-256, and full reviewed commit are pinned together in `stack.json`. The pinned source commit must be the reviewed head or its ancestor with identical `src` and `dinero-qualification` trees. [Recorded review](https://github.com/DineroLabs/orchard/pull/1#issuecomment-7598098694)

Before merging Orchard #1 into `maint/0.16.x`, Trucker2827 personally posts the following line as a new standalone comment.

```text
I personally approve Orchard and Halo 2 at 592c2d60f8a4ddf234ec314af52616999917d3c3 for qualification after review 7598098694.
```

`python3 scripts/ci/shielded_stack/review.py --owner-status` checks the live review and reports whether the owner's comment is present. The release invocation checks the merged PR, the owner's GitHub user ID, the unedited statement, and the order of the review, attestation, and merge. It retains both comment bodies and permalinks in `fork-review.json`. A new head or a changed review requires fresh evidence.

## Wallet and consensus evidence

Both positive jobs build all three release Rust projects from the archive. The separate Zcash swap library links the same Orchard revision as the DIN backend in the vendored job. Its own Cargo.lock is checked and retained. The legacy Bulletproofs library builds with its recorded dependency lock.

Core builds the prior release and both candidate graphs. The wallet cycle uses an isolated, enforced-PoW regtest and retains the exact signed bytes, parent and accepted block for each spend. The recorded viewing key and external and internal index-zero addresses belong to the public BIP39 test phrase. The device tests use a dedicated regtest executable linked with each target NodeCore implementation. They launch inside the iOS simulator and Android emulator and reopen one persistent wallet directory across binary replacements. Each job saves the release-profile SDK separately before building its regtest driver. On Android the prior SDK creates and enrolls the wallet at the activation parent. The candidate publishes and archives the activation journal inside the app sandbox. The prior SDK then reopens the same directory and confirms the funded balance before the in-place upgrade. The funding transaction also pays the separate recovery wallet. The receipt records the funding SDK and the two journal hashes.

The historical suites replay committed mainnet headers and exercise Orchard state-transition and block-staging decisions. The live upgrade test also reindexes the prior-release history on both full nodes. Proof producers use distinct deterministic public inputs. Each verifier checks the opposite producer's proof, signatures, note value and complete memo. Both derive the selected circuit's pinned Halo 2 verifying key and compare its SHA-256 with the committed reference.

Successful candidates retain a checksummed evidence image in the calling repository's GitHub Container Registry package ending in `-shielded-qualification`. The workflow summary records the image digest. The image includes source, immutable input identities, binaries and test results. GitHub Actions artifacts also expose the intermediate results of individual jobs.

Failed candidates retain the available binaries, source archives and test results under an `incomplete-` image tag. The checksummed `unqualified.json` records which jobs failed. The failed checks continue to block qualification.

## Production selection

The shipping Cargo manifest and its upstream-only dependency check continue to select the published crates. Qualification and the evidence image grant no release authority. A future switch requires a signed release that records the exact qualified fork commit, vendored Cargo.lock and SHA-256 of the standalone source tar, and binds the Core and mobile build inputs to that evidence. Rollback uses the upstream graph from a signed release after verifying the reverse wallet test for that release pair.
