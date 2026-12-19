# Shielded stack release qualification

The release workflow becomes eligible after GitHub publishes the stable Core v8.2.9 release. Core qualifies descendants of that release. One tag workflow admits the peeled commit before Linux, macOS and Windows package it. Manual packaging uses the same gate and builds the commit it returns. Divergent histories fail admission. Mobile callers supply the Core commit recorded in the candidate SDK and the one recorded in the previous published app. A previous app that predates Orchard cannot supply a funded shielded wallet.

On publication of v8.2.9 and later stable releases, the Rust source archive workflow attaches the archive that passed its offline build and the matching SHA-256 file. Rerunning it on the published tag with `attach_to_published_tag` completes a partial upload after checking any assets already present. The qualification workflow checks those release asset digests when building the previous version.

## Initial mobile release after the Core floor

The last published iOS v1.3.6 and Android android-v0.4.3 SDKs use Core v8.1.9.
The first mobile release built at the exact published v8.2.9 commit runs the
full suite with an independently built v8.2.9 funding control. Its evidence
records the actual previous app and SDK and is labelled `initial-mobile-control`.
It demonstrates reopening and spending on the first Orchard SDK. It cannot
establish a shielded upgrade from a pre-Orchard app. Core releases and owned
candidates cannot use that path. Publish the tested upstream apps first.
The next app release requires an actual Orchard-capable predecessor and
a rollback to that predecessor's SDK.

## Hosted development wallet rehearsal

Relevant same-repository Core PRs run the same offline build and funded-wallet jobs used by release CI on GitHub-hosted Linux, macOS, iOS simulator and Android emulator runners. The rehearsal tests the pushed Core revision against both candidate stacks. The funding SDK uses the v8.2.9 tag commit and published Rust archive. Both the GitHub asset digest and the checked-in archive pin must agree. Each rollback reuses the exact funding binary or SDK and spends from the reopened wallet. These SDK rehearsals do not establish which build a mobile store shipped. Each platform uploads wallet receipts and signed transaction bytes. The rehearsal has read permissions and only the separately gated release workflow can publish qualification evidence.

## Source custody

`stack.json` pins the DineroLabs/orchard revision, both source archives, both backend locks and the verifying-key fingerprint for Dinero's selected circuit. The fork holds the complete versioned Cargo registry used by the three release manifests, including Halo 2, note encryption and ZIP32. Its `dinero-qualification/pack.py` makes a deterministic standalone tar containing the registry, patched lock and both patches. An extracted tar plus the Core source suffices to reproduce the selected graph offline. Each build checks Cargo's resolved paths and versions. Updating any release lock requires refreshing and reviewing the pins.

The Orchard fix preserves the source of nested proving errors. The Halo 2 fix corrects the suggested ConstraintSystem method in a diagnostic. Both leave proof and wallet operations intact. Each single-fix control builds successfully and must return the expected regression exit code for exactly one probe.

The Orchard #1 release receipt requires the merged fork PR, Claude’s pinned AI review and the owner’s hardware signature. Both GitHub comments use the owner’s account. The independently verifiable owner action is a PIV P-256 signature from the enrolled YubiKey, which requires a PIN and physical touch for each signature. Enrollment verified the manufacturer attestation, the per-use policies and the SHA-256 of the DER-encoded public key, `55f4b9c724ca2940b2c9ac31691c7fc9e078d155b83f2b9080ded3e5a57fca5e`. CI uses the checked-in public key. The signed bytes identify the repository, pull request, base, reviewed head, patch revision, owner, AI report ID and digest, archive and lock. [Recorded review](https://github.com/DineroLabs/orchard/pull/1#issuecomment-7598098694)

Before merging, the owner reads the report and inspects the payload from the reviewed Core checkout. The following commands create a signed comment locally. The owner then posts the exact contents of `orchard-approval.txt` as a new standalone comment on Orchard #1.

```sh
python3 scripts/ci/shielded_stack/review.py --owner-payload
uv run --with yubikey-manager python scripts/ci/shielded_stack/review.py --sign-with-yubikey > orchard-approval.txt
```

The hosted premerge check runs `--require-owner-approval` and fails if the pinned owner’s signature is missing or invalid. The pinned numeric GitHub account ID and hardware key work with a read-only cross-repository token even when GitHub hides organization membership. `--owner-status` remains available to inspect a pending review locally. Sealing release evidence also requires a merged PR, an unedited owner comment posted after the recorded review and before merge, and resolution of trusted change requests. A new Orchard head or edited report requires a fresh review, updated pins and a new hardware signature. CI retains the review and signed comment in `fork-review.json`.

## Wallet and consensus evidence

Both positive jobs build all three release Rust projects from the archive. The separate Zcash swap library links the same Orchard revision as the DIN backend in the vendored job. Its own Cargo.lock is checked and retained. The legacy Bulletproofs library builds with its recorded dependency lock.

Core builds the prior release and both candidate graphs. The wallet cycle uses an isolated, enforced-PoW regtest and retains the exact signed bytes, parent and accepted block for each spend. The recorded viewing key and external and internal index-zero addresses belong to the public BIP39 test phrase. Mobile seed recovery checks the authenticated checkpoint against the reference validator before spending the old note and again after receiving change. The iOS simulator launches a regtest executable linked to each NodeCore build. Android instrumentation loads a JNI driver and that build’s NodeCore shared library in the app process under its normal sandbox. Both platforms reopen one persistent wallet directory across binary replacements. Each job saves the release-profile SDK separately before building its regtest driver. On Android the prior SDK creates and enrolls the wallet at the activation parent. The candidate publishes and archives the activation journal inside the app sandbox on Android APIs 28, 29 and 35. The seal requires separate receipts from each runtime. The prior SDK then reopens the same directory and confirms the funded balance before the in-place upgrade. The funding transaction also pays the separate recovery wallet. The receipt records the funding SDK and the two journal hashes.

The historical suites replay committed mainnet headers and exercise Orchard state-transition and block-staging decisions. The live upgrade test also reindexes the prior-release history on both full nodes. Proof producers use distinct deterministic public inputs. Each verifier checks the opposite producer's proof, signatures, note value and complete memo. Both derive the selected circuit's pinned Halo 2 verifying key and compare its SHA-256 with the committed reference.

Successful candidates retain a checksummed evidence image in the calling repository's GitHub Container Registry package ending in `-shielded-qualification`. The workflow summary records the image digest. The image includes source, immutable input identities, binaries and test results. GitHub Actions artifacts also expose the intermediate results of individual jobs.

Failed candidates retain the available binaries, source archives and test results under an `incomplete-` image tag. The checksummed `unqualified.json` records which jobs failed. The failed checks continue to block qualification.

## Production selection

The Option A release source now carries the SHA-256-pinned Dinero-owned source bundle. The shipping Orchard backend and swap manifests select the owned Orchard; the backend also selects the owned Halo 2. Their committed locks match the qualified owned graph. Cargo resolves the rest of the Rust graph only from the bundled registry and runs offline. `check_owned_rust_sources.py` checks all resolved package paths with an empty Cargo home. CMake verifies and materializes the bundle before building Core or the mobile SDK. Qualification still compares the stock and owned graphs in disposable checkouts. Core v8.2.9 supplies the baseline archive. Mobile signing additionally requires an Orchard-capable build in the history of the published app. An owned-source release tag must descend from the baseline and pass the full qualification and package gates before it can ship. Rollback uses the previous signed release only after the reverse wallet test for that release pair.


The owned SDK qualification builds the committed production manifests in a
clean checkout. Only comparison builds replace the source graph. The Android
packager strips symbols from a copy with the pinned NDK and checks its ELF
alignment and exports before recording the delivery digest. The manifest
retains the original library digest. Gradle must preserve the qualified
delivery bytes in both APK and AAB.

## Manual package recovery

A stable Core release uses `vX.Y.Z` or `vX.Y.Z-rN` with a positive numeric revision. The first published stable member of the 8.2.9 version line establishes the floor. A draft, prerelease, RC, or a tag without a published release cannot activate it. A candidate must strictly descend from that floor. Prior-release selection orders revisions numerically and checks the candidate’s own history.

After the gate activates, run the standalone **Shielded stack qualification** workflow once from the Core default branch for the selected candidate, or use the qualification jobs of its **Qualify and package Core release tags** run. Enter the same `RUN_ID/ATTEMPT` in each manual packager and dispatch it at the same tooling revision. The packager verifies the producer, successful jobs, immutable artifact digest, exact source, prior release, tooling and stack pins, and the retained registry digest. A tag run can supply the receipt even if a subsequent packaging job failed. If its small GitHub artifact has expired, rerun standalone qualification once. Packaging a candidate before the floor uses the existing ancestry gate.
