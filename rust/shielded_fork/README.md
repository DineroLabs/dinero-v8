# Dinero shielded protocol fork

Dinero's own shielded pool, built on the open-source Orchard and Halo 2 technology. See [Credits](#credits) for the original authors.

This is the implementation of Dinero's Option B. New keys, note commitments, nullifiers, tree roots, encrypted notes, transaction commitments, signatures and proving parameters use Dinero domains. A holder can spend a historical Orchard note into the new pool and spend the resulting note under the new rules. The migration amount is private. The fee is public.

Every Core build with the Orchard backend contains this pool. A test build (`DINERO_SHIELDED_REGTEST_FORK=ON`) uses historical Orchard starting at regtest height 102. From height 120 it accepts version 7 profile 3 for shielded migrations and payments. Height 122 adds direct withdrawals to transparent DIN addresses. The same verifier runs in dinerod, the Qt wallet's daemon and both mobile NodeCore libraries. Only a regtest test build gives the pool a first block today.

## Cryptographic suites

| Suite | Function | Verification key fingerprint (SHA-256) |
| --- | --- | --- |
| Historical Orchard | Verify old blocks, scan old notes and read their witnesses | `e51a737b95b741a323c65b94745429f95bbbc13643198a0a7e985573bd7bcf6e` |
| Migration exit | Prove ownership of old notes and expose their original nullifiers to the historical spent set | `54fda8af4ff49013866794b4772f5ddd806471caaafc5dde8a43524bafdc9894` |
| Dinero shielded | Create, receive and spend new notes | `7f57ef289a0d4bba0d2159d3d2f557773976a23a398c797e68b8616240fa12c4` |

The domain register lists the exact ASCII bytes. It covers the Orchard group hashes, Sinsemilla Q and S, HD derivation, seed expansion, note encryption and recovery, bundle commitments, RedPallas and the Halo 2 transcript, verification key and IPA parameter domains. The Pasta curve arithmetic and the Poseidon permutation are shared. The generator rebuilds the six fixed bases, their full or short window tables, three Q points and 1,024 S points. It checks both square-root conditions for every window. The pinned z-values accelerate reconstruction. The generator's `--search` mode can recover them from the domain register. [Domain register](domains.txt) · [Parameter generator](params/src/main.rs)

The exit circuit retains historical note commitments, witnesses, spend keys, nullifiers and spend signatures. It uses the new value-commitment bases and Dinero Halo 2 transcript. Both migration circuits therefore commit amounts with the same generators. Each circuit has its own verifying key. The tests derive all three fingerprints with the representation used by the maintained Orchard rehearsal. [Qualification workflow at the pinned revision](https://github.com/DineroLabs/orchard/blob/592c2d60f8a4ddf234ec314af52616999917d3c3/.github/workflows/dinero-shielded-qualification.yml)

## Private migration

The exit proof enforces spends with only dummy outputs. The credit proof enforces outputs with only dummy spends. Each action publishes a blinded commitment `cv = (spent − created) V + r R`. The signer adds the commitment trapdoors from both legs and signs the common transaction digest once. The verifier derives the joint RedPallas key as `sum(cv) − fee V` and verifies the binding signature, both Halo 2 proofs and every action's spend signature. Action note values are range-constrained to 64 bits and each leg is limited to eight actions. Their net sum cannot wrap around the scalar field. This is a new composition of Orchard's binding-signature construction and requires independent cryptographic review. [Underlying commitment and binding construction, §4.14](https://zips.z.cash/protocol/protocol.pdf#orchardbalance)

The public transaction contains neither leg's amount, amount-bearing effect hash or individual binding signature. Publishing an individual binding signature would let an observer test guesses for that leg's amount. The state exposes a combined shielded reserve, which decreases by the public fee for a migration or shielded payment. A direct withdrawal debits its public payout plus its fee. Observers can see that a migration occurred, its fee, action counts and timing. A recipient's viewing key can recover its own notes locally. Wallet construction requests containing private amounts stay inside the wallet process.

Migration is owner-authorized. An old seed or spending key and a historical witness are required. A restored wallet derives a distinct new receiver from the same seed. The candidate gives historical notes no expiry. A watch-only wallet can scan and needs its signer to move funds. A node cannot rewrite an owner's note on activation.

## Wire contract

Integers are little endian. The header is a four-byte numeric version 7, two zero marker bytes, eight ASCII bytes `DNORCHTX`, profile byte 3, and a four-byte payload length. The payload starts with a one-byte kind and an eight-byte fee. A blob has a four-byte length prefix. The frame limit is 100,000 bytes, the bundle limit is 65,536 bytes, and the decoder requires exact consumption.

| Kind | Remaining payload |
| --- | --- |
| 1, migration | Exit blob, credit blob, 64-byte joint binding signature |
| 2, private payment | One native `DNORCH02` profile-2 bundle. Its net public value equals the fee |
| 3, transparent withdrawal | u64 payout, script blob, native bundle blob. Its net public value must equal the payout plus the fee |
| 4, transparent funding | Transparent inputs, at most one transparent change output, u32 lock time, native bundle blob. What the bundle creates must equal the inputs less the change and the fee |

A migration blob contains its eight-byte role tag (`DNMEXIT1` or `DNMCRED1`), a u32 action count, a 32-byte anchor, the signed actions, and a Halo 2 proof. The role fixes the flags. The credit anchor must be the new empty root. Each action contains five 32-byte fields (value commitment, nullifier, randomized key, note commitment, ephemeral key), 580 and 80 bytes of ciphertext and a 64-byte spend signature. The proof length is exactly `2720 + 2272 × action_count`. The public reference migration is 18,252 bytes.

Each leg effect hashes its domain, role, anchor, count and the ordered action fields through their ciphertexts. The common digest binds the signing domain, network byte, genesis in wire order, upgrade identifier, frame prefix through the profile, kind, fee and both ordered effects. A payment binds its native bundle effect in the same context. A withdrawal binds the payout amount, script length and exact script bytes between the fee and the native effect. The native proof, spend signatures and binding signature authorize this debit. The output becomes an ordinary UTXO at index zero. The destination script can be P2PKH, P2SH, P2WPKH, P2WSH, P2TR or P2MR. Any change stays in encrypted native notes. The transaction ID is double SHA-256 of the entire canonical frame in raw wire order. A funding is the exception: its transaction ID leaves out the input witnesses, so a public signature cannot change it.

A funding turns transparent DIN into private notes. The amount that enters is public, as it was for historical shields. Its inputs and outputs use the historical envelope's layout, so the same coins and action count give the same size. The bundle must disable spends, use the new empty root as its anchor and have a negative value balance. The digest binds the inputs in order with their outpoint, sequence, amount and script, then the change, the lock time and the native effect. It exists only when these amounts balance, and it is also the message that the owners of the transparent coins sign. A node resolves the coins from its own chain state. The calls that take a frame without coins refuse this kind. [Funding format](src/funding.rs) · [Tests](src/funding_tests.rs)

The independent Python decoder reconstructs the migration and funding digests and transaction IDs from the public bytes. [Wire vector checker](tests/check_wire.py)

## State and clients

The activation parent supplies authenticated historical roots, spent nullifiers and shielded supply. The old tree freezes for exit witnesses. Exit nullifiers enter the historical spent set. New commitments, including padding, enter a new frontier in action order. Spend anchors must belong to the active parent. Block connection stages all changes until the entire block verifies. Disconnect restores the tip, root, nullifier sets and aggregate supply together. [Reference block evaluator](src/state.rs)

The shared wallet ABI derives viewing keys and receivers, constructs migrations, payments and withdrawals from authenticated witnesses, verifies frames, and scans received notes. Core binds each reviewed migration to the unlocked wallet, account, chosen old nullifiers and relay fee. It saves the signed transaction in encrypted wallet storage before admission so a retry can return the same transaction ID. The regtest wallet reads new outputs and reconstructs native payment witnesses from selected, validated block bodies. [Wallet ABI](include/dinero_shielded_v2.h) · [Wallet implementation](../../src/wallet/dinero_private_wallet.cpp)

The Qt, iOS and Android development wallets offer a private migration after the node reaches the activation parent. The wallet displays the amount it will receive and the public fee for approval. It migrates up to eight historical notes at a time into the same account's new receiver. A wallet-held note that costs more to migrate than its value can be combined with other notes. The wallet-bound methods are `wallet.orchard.migrationinfo` and `wallet.orchard.migrate`. After confirmation, `wallet.orchard.dineropaymentinfo` and `wallet.orchard.senddinero` support private payments with shielded change. For a withdrawal, `wallet.orchard.withdrawalinfo` takes the account, transparent address and payout in base units. `wallet.orchard.withdraw` signs the reviewed quote for that exact destination and amount. All six methods require the current named wallet binding. [Core RPC](../../src/rpc/orchard_account_rpc.cpp) · [Qt wallet](../../qt/src/orchardwidget.cpp)

## Baseline and modifications

The published `dinero-rust-sources.tar.gz` from release v8.2.10 is the baseline and is never edited. Option B's changes to it are derived at build time and pinned in [modifications.json](modifications.json): the baseline checksum, the checksum of every input that shapes the changes, and each changed file with its checksum in the bundle and in Option B. Preparation stops if any of them differ. After an intended change, run `python3 prepare.py /path/to/dinero-rust-sources.tar.gz --record` and review the new record with the change.

## Reproduce

From this directory, use Python 3.12 or newer and the repository-pinned Rust 1.91.1 toolchain. Supply the original archive from the pinned Orchard rehearsal. Its SHA-256 is `99724230d5e1d43fe1a5df14f2a5a0258b441daa5a78a33c2e7d2f186e7d7167`. Preparation verifies the archive and derives private path packages under the ignored build directory. Cargo runs frozen from the offline source. [Archived input in DineroLabs/orchard](https://github.com/DineroLabs/orchard/blob/592c2d60f8a4ddf234ec314af52616999917d3c3/dinero-qualification/dinero-rust-sources.tar.gz)

```sh
python3 ../owned_sources/materialize.py
python3 prepare.py /path/to/dinero-rust-sources.tar.gz --test
bash tests/build_client.sh macos
build/client-macos tests/vectors/migration.bin tests/vectors/payment.bin \
  tests/vectors/hd-funding.bin tests/vectors/hd-funding.witness tests/vectors/migration.witness
```

The client builder also accepts `ios-sim` and `android`. Set `ANDROID_NDK_HOME` for Android. Run the resulting client and the same five vector files on the target. All amounts in these fixtures are base units. The private fixtures use the regtest genesis and the experimental upgrade identifier `DN02` in wire order.

## Run Core, desktop and mobile qualification

In a separate Core checkout, configure Qt and the platform's usual Core dependencies. The build option below starts both pools early on regtest; ordinary builds contain the pool without a regtest height. From the repository root run the following commands.

```sh
cmake -S . -B ../build-core -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DDINERO_SHIELDED_REGTEST_FORK=ON \
  -DDIN_ENABLE_ORCHARD_UI=ON -DBUILD_TESTING=ON
cmake --build ../build-core --target dinerod migrate_shielded_datadir dinero-qt qt_private_migration_regtest
ctest --test-dir ../build-core -R '^DineroPrivateMigration$' --output-on-failure
```

The test creates two historical accounts, funds them with different values and migrates them across the boundary. The Qt harness operates the actual review dialog over authenticated loopback RPC. A second node starts at genesis, accepts all 120 blocks independently and parses both complete public transactions without the owners' keys. The test also checks wallet restart, block invalidation, resubmission, and spending migrated value with change. At height 122 the Qt wallet withdraws to an independent recipient wallet. That node checks a one-unit overclaim and the original payout against the same parent. The recipient signs a spend of output zero, which is mined at height 123. Disconnecting both blocks restores the source shielded balance and removes the payout. [Daemon and observer test](../../tests/integration/test_dinero_private_migration.py)

To generate a stopped height-119 wallet for the mobile tests, run the Python test directly and add `--save-upgrade-fixture /absolute/path/upgrade-fixture` after the daemon and storage migrator executable paths. It writes a separate `upgrade-fixture.receiver` containing the test wallet's public identity. Each platform test operates on a fresh copy of this synthetic wallet.

Build each SDK from this same Core revision using `scripts/mobile/build_nodecore_slice.py` with `--dinero-shielded-regtest`, a fresh `--build` directory, `--openssl` for that target and one of `--platform ios-device`, `ios-simulator`, or `android-arm64`. Android also takes an NDK prefix with `--ndk`. The Apple packager links the combined archive into a target executable as a check. The Android output is the shared JNI library. The manifest records the Core revision and fork heights. [SDK builder](../../scripts/mobile/build_nodecore_slice.py)

## Private regtest light wallets

A fresh regtest bridge using the Option B build and the flags below commits its Orchard catalog from block 102. The wallet verifies the exported compact snapshot against its own selected proof-of-work headers after eight further blocks. It requests the authenticated Orchard history over P2P, scans notes locally and sends signed transactions to the bridge.

```sh
dinerod --regtest --regtest-enforce-pow --consensus-sixty-second-height=1 \
  --dinero-light-regtest --datadir=/path/to/fresh/bridge --utreexo-bridge=1
```

Use `blockchain.dumptxoutset ["/path/to/compact.snapshot","compact"]` at the desired post-activation base. The phone uses `ios_utreexo` with that file and a private P2P peer. The PoW profile binds its catalog schedule into the network magic and datadir marker. The original Option B full-block regtest fixture uses a different marker. A restored mobile seed can recover historical account 0. The migration screen also lists accounts already enrolled in the wallet.

The joint mobile test creates a new bridge and snapshot, restores two distinct test seeds on-device, funds each historical account, crosses the migration boundary, exchanges shielded payments and verifies the recipient's spendable transparent outputs. Install the private Android debug and test APKs on a dedicated emulator and build the iOS simulator test executable with `DineroDPI/tools/build_light_wallet_test.sh` in the iOS checkout. Start both simulators and run from the Core checkout.

```sh
python3 -B tests/integration/test_dinero_light_wallet.py /path/to/dinerod /path/to/migrate_shielded_datadir \
  --ios-driver /path/to/ios-light-wallet-test --simulator SIMULATOR_UUID \
  --adb /path/to/adb --android-serial emulator-5554
```

Optional `--sim-set` and `--adb-port` select isolated simulator and adb services. The runner prints both evidence directories and each transaction ID.

Outside reviewers start with [the review package](audit/EXTERNAL_REVIEW.md).

The independent review handoff includes the conservation argument, open soundness questions and an exact one-extra-una regression against the same funded note as a balanced control. [Migration balance review](audit/REVIEW.md) · [Reproduction instructions](audit/REPRODUCE.md)

## Credits

The protocol design, the Action circuit and the proving system come from Orchard and Halo 2. Dinero changed the domain strings, the constants computed from them and one wallet accessor, and added the migration between the two pools. We thank the original authors. They have not reviewed or endorsed this fork.

| Component | Authors named in the package |
| --- | --- |
| [Orchard](https://github.com/zcash/orchard) | Sean Bowe, Jack Grigg, Daira-Emma Hopwood, Ying Tong Lai, Kris Nuttycombe |
| [Halo 2](https://github.com/zcash/halo2) (`halo2_proofs`, `halo2_gadgets`, `halo2_poseidon`) | Sean Bowe, Jack Grigg, Daira-Emma Hopwood, Ying Tong Lai, Kris Nuttycombe |
| [Pasta curves](https://github.com/zcash/pasta_curves) | Sean Bowe, Ying Tong Lai, Daira-Emma Hopwood, Jack Grigg, Kris Nuttycombe, Danny Willems |
| [Sinsemilla](https://github.com/zcash/sinsemilla) | Jack Grigg, Kris Nuttycombe, Ying Tong Lai |
| [RedDSA](https://github.com/ZcashFoundation/reddsa) | Henry de Valence, Deirdre Connolly, Chelsea Komlo, Jack Grigg, Conrado Gouvea |
| [ZIP 32](https://github.com/zcash/zip32), [note encryption](https://github.com/zcash/zcash_note_encryption) | Jack Grigg, Kris Nuttycombe |
| [Zcash specification types](https://github.com/zcash/zcash_spec) | Jack Grigg |

These packages are licensed under MIT or Apache-2.0. Their copyright notices name the Electric Coin Company, the Zcash Open Development Lab, the Zcash Foundation, the Halo 2 developers, the pasta_curves contributors, Isis Agora Lovecruft and Henry de Valence. Keep the authors, copyright and licence files when copying or changing this code.

## Production qualification

Mainnet and public testnet have no activation height for the Dinero protocol. The new two-circuit composition needs independent cryptographic review. Production work includes independent review of withdrawal authorization and accounting, historical witness and mobile compact-sync recovery at chain scale, watch-only and external signers, authenticated snapshot qualification, and coordinated signed wallet releases. The regtest mobile wallets use the full-block profile and local selected-chain data.
