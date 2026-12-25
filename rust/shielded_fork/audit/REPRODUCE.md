# Reproduce the Option B migration audit

This is an older record. Start with [EXTERNAL_REVIEW.md](EXTERNAL_REVIEW.md).

This file reproduces the original audit packet. The later remediation checkout
and its additional running-node tests are described in
[REMEDIATION.md](REMEDIATION.md).

The packet contains the reviewed Rust and C++ sources, the pinned Rust dependency archive, the Option B Git series, recorded public regtest blocks, and the two signed migration candidates. Start in the extracted packet directory. The working directory can be anywhere writable. The examples use Python with assertions enabled. The Rust toolchain is 1.91.1. The recorded runs used Python 3.14.7 and an Apple arm64 Release build.

## Verify the files and the saved proof statements

```sh
packet_dir="$(pwd -P)"
shasum -a 256 -c SHA256SUMS
python3 -B source/rust/shielded_fork/audit/check_regtest.py dinero-rust-sources.tar.gz \
  --pair evidence/one-extra-una --report /tmp/dinero-audit-crypto.json
```

This rebuilds the suites with frozen Cargo lockfiles from the local 19 MB dependency archive, verifies the wire vector, runs eleven named controls, and verifies the archived signed pair directly. The last check decrypts the historical note and each native credit using the published fixture keys. It matches the real input nullifier and anchor, verifies both leg proofs and all their spend signatures, then calls the joint verifier and its verifying C ABI on those exact bytes. The packet contains sufficient source to run these checks offline with the indicated toolchain installed. The report lists SHA-256s for both frames, the funding bundle, shared circuit sources and generated fixed-base tables. [Rust runner](check_regtest.py)

For an independent implementation, take the value base from Pallas hash-to-curve of `v` under `dinero:v2:value`, and derive the blinding base with `r` under the same domain. Parse the leg roles and counts using the wire vector, reconstruct their effects, subtract the fee commitment, and verify the native RedPallas binding signature. Generate the exit and native verification keys from the exact frozen sources. Record dependencies or code shared with this implementation when describing the independence of a reproduction. [Wire reference](../tests/check_wire.py) · [Protocol argument and expected parameters](REVIEW.md)

## Obtain the full Core tree

`source/` contains the complete Rust review target and selected Core consensus, wallet and test sources. The Git bundle contains the exact series from base `9c9a3ba9bde48818aa641f2e7b98db5d4fce4a7d` through the audit commit. For a full Core build use a clone that contains that base. An existing local mirror also works. Work in a separate checkout. The following commands use a new directory and fetch the local bundle into it.

```sh
git clone --no-checkout https://github.com/DineroLabs/dinero-v8.git full-core
git -C full-core cat-file -e '9c9a3ba9bde48818aa641f2e7b98db5d4fce4a7d^{commit}'
git -C full-core bundle verify "$packet_dir/option-b.bundle"
git -C full-core fetch "$packet_dir/option-b.bundle" refs/heads/codex/option-b-migration-audit
git -C full-core checkout --detach FETCH_HEAD
git -C full-core submodule update --init --recursive
```

Use the project's ordinary C++ prerequisites and pinned submodules. The audit revision changes tests and documentation. The audited consensus code corresponds to `546ebdca5e341a846154fc9ff9722750a0a57610`. The packet's `SOURCE.json` identifies the audit revision, exact binaries used and historical base.

```sh
cmake -S full-core -B audit-build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=ON -DDINERO_ENABLE_COMPACT_REGTEST=ON -DDINERO_SHIELDED_SOURCE_ARCHIVE="$packet_dir/dinero-rust-sources.tar.gz"
cmake --build audit-build --target dinerod migrate_shielded_datadir dinero_migration_block_fixture
```

## Replay the captured histories on fresh regtest nodes

```sh
python3 -Bu source/tests/integration/replay_dinero_migration_audit.py \
  audit-build/dinerod audit-build/migrate_shielded_datadir evidence
```

The replay starts offline, enforced-PoW regtest daemons with the authenticated Orchard catalog profile. Each accepts its own history from genesis. The 123-block history checks reserve changes across two migrations, a payment and a withdrawal. In the 120-block history the replay submits the saved excess candidate first at height 119, checks Core’s refusal and the unchanged reserve, admits the saved balanced candidate, and validates the recorded block. Neither replay requires the original wallet or a running peer. [Replay code](../../../tests/integration/replay_dinero_migration_audit.py)

## Submit the recorded one-extra-una block directly

From the packet root, run the following command with the three executables from the full Core build.

```sh
python3 -Bu source/tests/integration/test_dinero_one_extra_una_block.py \
  audit-build/dinerod audit-build/migrate_shielded_datadir audit-build/dinero_migration_block_fixture \
  evidence/one-extra-una --check-evidence evidence/one-extra-una/block
```

The runner starts a fresh, isolated regtest daemon with enforced proof of work, replays the recorded parent, and obtains its full state snapshot. The fixture rebuilds both blocks and checks the original signed frames with Core’s block-coin verifier. The runner submits the excess block first and compares the rejected bytes and the observed outcomes to the files in `evidence/one-extra-una/block/`. It requires the exact RPC error, a 50,000 una reserve before rejection, after rejection and after restarting the node, and acceptance of the original balanced block on the same parent. It checks the final 31,748 una reserve and the miner’s 18,252 una fee. One extracted-packet replay stopped while submitting a recorded historical block with `Orchard detached ingress unavailable`, before it reached the migration parent. A subsequent complete packet replay passed, and three additional isolated nodes each replayed all 119 parent blocks. The trigger of the earlier admission error remains undetermined. Preserve the daemon log and failing height if it recurs. The two migrations enter through direct block submission. [Direct submission test](../../../tests/integration/test_dinero_one_extra_una_block.py) · [Block fixture](migration_block_fixture.cpp)

## Generate fresh money flows and a fresh paired test

```sh
python3 -Bu source/tests/integration/test_dinero_migration_conservation.py \
  audit-build/dinerod audit-build/migrate_shielded_datadir \
  --report fresh-conservation.json --public-blocks fresh-conservation-blocks.jsonl
python3 -Bu source/tests/integration/test_dinero_one_extra_una.py \
  audit-build/dinerod audit-build/migrate_shielded_datadir --evidence-dir fresh-one-extra-una
```

Run the Rust preparation above first so the paired test can use the frozen path dependencies in `source/`. These runs create fresh temporary wallets and PoW histories. Funding randomness and block hashes will differ. The assertions require the exact values, failure layer, fee, real nullifier, parent and confirmed control. The exported files contain public blocks, synthetic transaction bytes and measured results. The wallet databases, RPC credentials and funding-wallet seed are excluded. [Conservation test](../../../tests/integration/test_dinero_migration_conservation.py) · [Paired test](../../../tests/integration/test_dinero_one_extra_una.py)
